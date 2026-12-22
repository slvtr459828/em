# em

Runtime concurrency viết bằng C cho tầng mạng của backend đa ngôn ngữ.
Một I/O engine dùng chung, code của người gọi trông như blocking, bên dưới là io_uring.

```c
static int echo(void *arg) {
    int fd = (int)(intptr_t)arg;
    char buf[4096];
    ssize_t n;
    while ((n = em_recv(fd, buf, sizeof buf)) > 0)   // trông blocking, thực ra fiber tạm dừng
        if (em_send_all(fd, buf, n) < 0) break;
    em_close(fd);
    return 0;
}
```

## Vì sao

Backend nhiều ngôn ngữ hiện phải sống chung với nhiều runtime (tokio, goroutine, Netty/Loom,
libuv, asyncio). Mỗi runtime có cách hủy, timeout, backpressure và quản lý buffer riêng.
`em` gom những thứ đó về **một I/O engine và một bộ ngữ nghĩa**, còn binding cho từng
ngôn ngữ thì mỏng và theo đúng idiom của ngôn ngữ đó:

| Ngôn ngữ | Cách viết |
|---|---|
| C, C++, Rust, Python | Fiber stackful của em, code đồng bộ, không `async` |
| Java | Virtual thread (park/unpark), code đồng bộ |
| JS/TS | `await`, Promise resolve thẳng từ io_uring |

Java và JS không dùng fiber của em vì JVM và V8 không cho đổi stack bên dưới code của chúng.
Lý do đầy đủ nằm trong [DESIGN.md](DESIGN.md).

## Nguyên tắc thiết kế

- **Chỉ Linux**, backend chính io_uring (kernel ≥ 6.1). Backend epoll (M3.5) cho môi trường
  chặn io_uring như seccomp mặc định của Docker/k8s. Chọn tường minh, không fallback lặng lẽ.
- **Mỗi core một worker, fiber không bao giờ di chuyển giữa các core.** Rust không cần
  `Send`, TLS an toàn, cache tốt.
- **Lệnh I/O nằm trên stack của fiber**, không cấp phát cho mỗi lệnh. Fiber chỉ chạy tiếp
  khi kernel đã trả kết quả của chính lệnh đó, nên buffer có thể cho kernel mượn thẳng một
  cách an toàn, kể cả khi hủy giữa chừng.
- **Structured concurrency**: mọi fiber thuộc một scope. Scope có deadline, hủy lan xuống
  fiber con, một fiber con lỗi thì anh em bị hủy (giống errgroup).

## Trạng thái

| Mốc | Nội dung | Trạng thái |
|---|---|---|
| M1 | Fiber, context switch x86_64 + aarch64, scheduler một worker | Xong |
| M2 | io_uring, TCP, scope, deadline, hủy | Xong |
| M3 | Nhiều worker, `SO_REUSEPORT`, UDP | Xong |
| M3.5 | Backend epoll (chọn tường minh auto/uring/epoll) | Xong |
| M4 | Crate Rust `em` (`std::io::Read`/`Write`, không `async`) | Xong |
| M5 | Đo sâu: syscall/round-trip và `perf`, khoảng nhiễu qua 5 vòng, latency p99, churn connection, soak 600 s với RSS phẳng | Xong |
| v0.1 | offload + DNS | Xong |
| v0.2 | TLS: `em_tls` (OpenSSL/AWS-LC qua BIO tự viết, ngoài `libem`); Rust dùng rustls trên `em::TcpStream` | Xong (CI [42615977691](https://github.com/slvtr459828/em/actions/runs/42615977691)) |
| HTTP đợt 1 | Server HTTP/1.0 và 1.1: `em_http` (picohttpparser, ngoài `libem`), keep-alive, pipelining, body, giới hạn, timeout, lingering close, plain và TLS | Xong (bench [43468314581](https://github.com/slvtr459828/em/actions/runs/43468314581)) |
| HTTP đợt 2 | Server HTTP/2: `libem_http2` (nghttp2), ALPN "h2" và h2c prior-knowledge, cùng handler `em_http`, body và flow control, giới hạn, timeout, GOAWAY/RST, h2spec, test tấn công, fuzz | Xong (bench [47477994472](https://github.com/slvtr459828/em/actions/runs/47477994472)) |

Tiếp theo: chưa chốt. Ứng viên: body stream hai chiều và trailers trên h2 (gRPC), binding Java/JS/Python; HPACK và framing tự viết đã xếp sau các đợt HTTP.

## Build và test

Cần: Linux ≥ 6.1, gcc, make, liburing-devel. Test ASan cần thêm libasan và libubsan. `libem_http` (test t50–t59) không cần gì thêm; bản TLS của các test đó và TLS
(`libem_tls`, test t40–t46) cần thêm OpenSSL ≥ 3.0 (`libssl-dev`/`openssl-devel`, tìm bằng `pkg-config openssl`; hoặc `make TLS_PREFIX=dir` với một prefix OpenSSL/AWS-LC tự build, xem đầu `include/em_tls.h`); thiếu thì `libem` và test của nó vẫn build, còn `make test` in dòng `SKIPPED: TLS tests ...` (không bỏ qua âm thầm).

```bash
make test         # -O2
make test-asan    # AddressSanitizer + UBSan
make test-rust    # crate Rust, cargo test trên cả hai backend
```

Mỗi lệnh chạy toàn bộ test hai lần, một lần với `EM_BACKEND=uring`, một lần với
`EM_BACKEND=epoll`. Muốn chạy một backend thôi: `make test BACKENDS=epoll`.

CI chạy cả ba lệnh trên x86_64 và arm64 (runner ARM thật của GitHub) mỗi lần push.
qemu-user không giả lập io_uring nên không dùng được để test.

Nếu `vm.max_map_count` thấp (mặc định 65530 trên Debian/Ubuntu), mỗi fiber tốn 2 vùng nhớ
nên trần là khoảng 32 nghìn fiber. Muốn nhiều hơn thì tăng sysctl này.

Trên một số kernel, bộ nhớ ring io_uring tính vào `RLIMIT_MEMLOCK` (theo UID, mặc định
8 MiB). Mỗi worker tốn khoảng 40 KiB nên 8 MiB đủ cho khoảng 200 worker. Thiếu thì `em_run`
trả `-ENOMEM`, khi đó tăng `ulimit -l`.

## Rust

Crate `rust/em` bọc API C thành kiểu an toàn: `TcpStream` implement `std::io::Read + Write`
nên code sync có sẵn chạy nguyên trạng. Không `async`. Socket là `!Send + !Sync` (fiber không
rời worker), `scope` giống `std::thread::scope` (con được mượn biến, lỗi/panic đầu tiên hủy
anh em và được trả lên).

```rust
fn main() -> std::io::Result<()> {
    em::run(0, || {                                   // chạy trên mọi worker
        let l = em::TcpListener::bind("0.0.0.0:8080".parse().unwrap())?;
        em::scope(|s| loop {
            let mut c = l.accept()?;
            s.spawn(move || {
                let mut buf = [0u8; 4096];
                loop {
                    let n = c.read(&mut buf)?;
                    if n == 0 { return Ok(()); }
                    c.write_all(&buf[..n])?;
                }
            })?;
        })
    })
}
```

Cần `cargo` và liburing-devel; `build.rs` tự biên dịch phần C. Test: `make test-rust`
(chạy cả hai backend). Gọi thư viện chặn của std trong fiber sẽ đứng cả worker, xem phần tài
liệu đầu của crate. Mọi lệnh em gọi ngoài fiber trả `-EPERM`.

## Kết quả đo (M5)

Echo ping-pong, server 1 CPU, client 3 CPU, runner GitHub 4 vCPU, 5 vòng. Tỉ lệ so với
tokio-epoll, kèm `[min–max]` theo từng vòng; ô nào khoảng chứa 1.00 thì đọc là ngang
(quy tắc trong `plans/bench.md`). Run: bench [42572531707](https://github.com/slvtr459828/em/actions/runs/42572531707),
soak [42574922764](https://github.com/slvtr459828/em/actions/runs/42574922764).

| | x86_64 | arm64 |
|---|---|---|
| em-uring, round-trip/s | 1.07–1.22x (ngang ở 1024 × 128) | 1.19–1.21x ở 16–256 conn; ngang ở 1024 |
| em-epoll, round-trip/s | 1.09–1.13x ở 16 và 1024 × 128; ngang ở 256 và 1024 × 4 KiB | 1.03–1.07x; ngang ở 1024 × 4 KiB |
| p99/p50 ở 1024 conn | em 1.0–1.2; tokio 59–67 | em 1.2–1.3; tokio 102–118 |
| churn, connection/s | em-epoll 1.18x, em-uring 0.97x | em-uring 1.51x, em-epoll 1.30x |
| soak 600 s churn (33–53 triệu connection) | RSS và số vùng map phẳng, cả uring và epoll | như x86 |

- **em-epoll** trước M5 chậm hơn tokio 1–14% khi nhiều connection. Nguyên nhân đo được: mỗi
  round-trip tốn thêm một `recv` trả `EAGAIN` (3.02 syscall so với 2.03 của tokio). Sau khi sửa
  (một `recv` ngắn trên stream thì đợi edge trước lần đọc sau), em-epoll tốn 2.03, bằng tokio.
  Profile cho thấy phần userspace của cả hai chỉ 1–4% CPU; còn lại là stack TCP của kernel.
- **Câu hỏi arm64 ở 1024 × 4 KiB:** em-uring 1.18x `[0.96–1.23]`, là ngang theo quy tắc, không thua.
- **Đuôi latency của tokio** ở 1024 conn (p99 gấp 60–120 lần p50) là của tokio: các server
  khác, gồm monoio-epoll dùng cùng client, đều ở 1.0–1.3.
- **binding Rust:** `emrs-*` nằm trong khoảng nhiễu của `em-*` ở mọi ô, kể cả churn (một
  `Box` mỗi lần spawn không hiện ra). `em_spawn_copy` vẫn hoãn.

## Backend: io_uring hay epoll

em có hai backend I/O với cùng API và cùng ngữ nghĩa (hủy, deadline, scope). Chọn bằng biến
môi trường, đọc một lần trong `em_run`:

| `EM_BACKEND` | Hành vi |
|---|---|
| `auto` (mặc định) | Dùng io_uring; nếu `io_uring_setup` bị chặn hoặc không có (`EPERM`/`ENOSYS`/`EACCES`/`ENOMEM`) thì cả process dùng epoll |
| `uring` | Ép io_uring. Không tạo được thì `em_run` trả lỗi, không fallback |
| `epoll` | Ép epoll |
| giá trị khác | `em_run` trả `-EINVAL` |

Backend được chọn **một lần lúc khởi động** và không đổi nữa. `em_backend()` trả `"uring"` hoặc
`"epoll"` để app log ra.

**Docker/k8s:** profile seccomp mặc định của Docker và containerd gần đây chặn `io_uring_setup`,
nên trong container thường thì `em_run` với io_uring trả `-EPERM`. Với `auto`, em tự chạy bằng
epoll trong trường hợp đó, không cần cấu hình gì. Muốn io_uring trong container thì phải nới
seccomp (và chấp nhận bề mặt tấn công lớn hơn của kernel); muốn chắc chắn dùng epoll thì đặt
`EM_BACKEND=epoll` trong manifest, không cần build lại. CI có một job chạy `make test` trong
container `ubuntu:24.04` với seccomp mặc định để giữ kịch bản này luôn xanh.

Khác biệt của epoll cần biết:

- Mỗi lệnh I/O thử syscall nonblocking trước, chỉ đợi khi `EAGAIN`. Socket do em tạo
  (`listen`, `accept`, `connect`, `udp_bind`) là nonblocking; `recv/send` luôn kèm `MSG_DONTWAIT`.
- `em_read` bật `O_NONBLOCK` trên fd ở lần đầu (cờ nằm trên file description nên các bản dup
  cũng thấy). Đọc file thường đi qua pool offload (xem dưới), nên không chặn worker; trên
  io_uring vẫn là `IORING_OP_READ`.
- Timer có độ phân giải 1 ms (không bao giờ nổ sớm).
- fd do em tạo thì đóng cách nào cũng được. fd tạo ngoài em (signalfd, pipe...) mà đã dùng
  với em thì phải đóng bằng `em_close` trên worker đang dùng nó; `close()` thẳng để lại trạng
  thái đăng ký cũ mà fd ngoài em tiếp theo cùng số sẽ thừa hưởng (lần đợi đầu không bao giờ thức).
- Một fiber luôn có dữ liệu sẵn sẽ nhường sau mỗi 128 lệnh xong ngay, để fiber khác và timer
  không bị đói. Cả hai backend: vòng lặp `em_yield()` thuần cũng poll không chặn mỗi 128 lần
  gọi, nên hủy từ worker khác, kết quả pool và timer vẫn tới.

## Code chặn và DNS

em không hook syscall (D6): gọi `getaddrinfo`, đọc file, hay một thư viện chặn ngay trên fiber
là đứng cả worker. Hai hàm thay thế, cùng chạy trên một pool thread chung cho cả process (tạo
khi cần, tối đa 64, sống từ `em_run` tới hết `em_run`):

- `em_offload(fn, arg, &res)` chạy `fn` trên pool (trả 0 và ghi kết quả của `fn` vào `*res`; `-EPERM`/`-EAGAIN` nghĩa là `fn` không chạy), fiber park tới khi xong, worker chạy fiber khác.
  **Không ngắt được**: `fn` có thể dùng buffer trên stack fiber nên luôn được đợi tới cùng, kể
  cả khi scope bị hủy hay quá deadline (lệnh chặn kế tiếp mới báo). Trong `fn`, mọi hàm em trả
  `-EPERM`. Rust: `em::offload(|| ...)`, mượn biến cục bộ được, panic được ném lại trên fiber.
- `em_resolve(host, port, family, out, max)` là `getaddrinfo` qua pool, **tôn trọng deadline và
  hủy**: trả về ngay, lần tra cứu chạy nốt trên pool và bị bỏ kết quả; `em_run` đợi nó xong
  trước khi trả về. Host dạng số được parse tại chỗ, không qua pool. Rust: `em::resolve`.

Trên epoll, `em_read` trên file thường cũng đi qua pool.

## TLS

**C/C++:** `include/em_tls.h` + `libem_tls.a`, dùng OpenSSL (hoặc AWS-LC) qua một BIO tự viết trên buffer của em; mọi lần chờ đi qua
`em_recv`/`em_send`. Người dùng tự cấu hình `SSL_CTX` (cert, ALPN, verify...) bằng API OpenSSL;
em không có lớp cấu hình riêng. `libem.a` không phụ thuộc OpenSSL.

```c
em_tls *t;
if (em_tls_accept(&t, ctx, fd) == 0) {            // hoặc em_tls_connect(&t, ctx, fd, "host")
    char buf[4096];
    ssize_t n;
    while ((n = em_tls_recv(t, buf, sizeof buf)) > 0)   // 0 = close_notify; cắt ngang = -ECONNRESET
        if (em_tls_send_all(t, buf, n) < 0) break;
    em_tls_shutdown(t);
    em_tls_free(t);
}
em_close(fd);
```

Đọc bị hủy lúc chờ byte thì gọi lại được (deadline đọc dùng kiểu này); hủy lúc đang gửi làm hỏng
luồng (mọi lệnh sau trả `-EPIPE`). Một kết nối cho một fiber đọc và một fiber ghi cùng lúc
(song công), fiber thứ hai cùng chiều nhận `-EBUSY`. Chi tiết ở `em_tls.h`.

**Rust:** không có `em::tls`. `rustls::StreamOwned` chạy nguyên trạng trên `em::TcpStream`
(`Read + Write`, fiber park bên trong), test ở `rust/em/tests/tls.rs`:

```rust
let tcp = em::TcpStream::connect(addr)?;
let mut tls = rustls::StreamOwned::new(rustls::ClientConnection::new(config, name)?, tcp);
tls.write_all(b"hello")?;           // dev-dependency rustls, crate em không đổi
```

**Chi phí.** Bộ nhớ (RSS của `bench/em_tls_echo` với 1000 kết nối idle sau một echo 16 KiB, đo bằng
`bench/rss_tls.sh`): **~30 KiB mỗi kết nối TLS idle trên AWS-LC, ~86 KiB trên OpenSSL** (OpenSSL giữ
thêm cặp buffer record 2 x 16 KiB của nó; `SSL_MODE_RELEASE_BUFFERS` đưa về ~53 KiB nhưng tốn 4-12% CPU
ở echo 128 B nên em_tls không bật). Kết nối idle không giữ buffer lớn: buffer đọc/ghi của em được cấp khi cần
và trả khi hết byte, lần `em_recv` đang đỗ đọc vào 512 B nằm trong `em_tls`, và stack fiber được trả
lại sau handshake. CPU: bench có thêm
em-tls-uring/em-tls-epoll/tokio-rustls ở echo 256 × 128, 256 × 4096 và churn 64 × 128, và bảng
(h) trong `bench/table.py` tính chi phí TLS = µs/round-trip của em-tls trừ của em thường cùng
ô (chạy bằng workflow `bench`, chưa có số chính thức; số kTLS dựa vào ô 4096, xem `plans/v0.2.md`).

## HTTP

**C/C++:** `include/em_http.h` + `libem_http.a`, server HTTP/1.0 và HTTP/1.1. Parse bằng
picohttpparser (vendor ở `third_party/`), không cấp phát gì cho mỗi request. Một lời gọi
`em_http_serve` phục vụ một kết nối trên fiber của nó: parse, gọi handler, ghi response, lặp
keep-alive. Handler là code đồng bộ.

```c
static int hello(em_http_conn *c, const em_http_req *r, void *arg)
{
    static const em_http_header h[] = { { "Content-Type", 12, "text/plain", 10 } };
    return em_http_respond(c, 200, h, 1, "Hello, World!", 13);   // body: em_http_read_body trước đó
}

static int conn(void *arg)                       // một fiber cho mỗi kết nối đã accept
{
    int fd = (int)(intptr_t)arg;
    em_http_serve(fd, NULL, NULL, hello, NULL);  // NULL tls = plain; NULL cfg = mặc định
    em_close(fd);
    return 0;
}
```

- **Có sẵn:** keep-alive, pipelining (các response gom lại một lần send), body Content-Length và
  chunked, `Expect: 100-continue`, HEAD. Request bị từ chối được trả lời rồi đóng kết nối:
  400 (smuggling CL+TE, obs-fold...), 413, 417, 431, 501.
- **Mặc định an toàn:** header 8 KiB, body 1 MiB, header timeout 30 s, idle 60 s, send timeout
  60 s (giống `send_timeout` của nginx). Đóng kết nối khi peer còn đang gửi thì linger tối đa
  2 s / 1 MiB để client không mất response vì RST. Mọi giới hạn nằm trong `em_http_cfg`.
- **TLS:** caller tự `em_tls_accept` rồi truyền `em_tls *` vào serve. Serve không bao giờ
  shutdown, free hay close nó. `libem_http` không tham chiếu OpenSSL, nên chương trình chỉ
  dùng plain không phải link nó.
- **SIMD:** mặc định build portable. `make HTTP_SSE42=1` bật đường SSE4.2 của picohttpparser
  trên x86, và bench luôn bật nó.
- **Không có:** HTTP client, WebSocket, router, nén, sendfile. Router và
  middleware là việc của framework phía trên.

Ví dụ chạy được, gồm plain, TLS, đọc body và nhiều worker: `bench/em_http.c` (`make
bench-em-http`), được `tests/http_curl.sh` kiểm bằng curl trên CI.

**Đo** (workflow `bench`, `httponly=true`, server 1 CPU, 9 vòng, x86 và arm64; chi tiết ở
`plans/http.md`):
- Plain: không ô nào thua nginx, haproxy, h2o, hyper hay Go net/http về CPU mỗi request.
  Keep-alive tốn 0.63–0.95x CPU của đối thủ. Pipeline 16 cho thông lượng gấp 9–22x.
- TLS keep-alive: em-uring tốn 0.43–0.61x CPU của nginx. TLS churn (bắt tay đầy đủ) tốn
  khoảng 0.5x nginx/haproxy/h2o.
- Ô em thua, đều so với hyper/rustls:
  - TLS churn trên uring: x86 1.11, arm 1.26; trên epoll thì ngang. Đó là IPC thấp hơn trên VM arm, cùng số lệnh với epoll (`plans/tls-fix.md`).
  - TLS keep-alive 16 conns trên epoll ở arm: 1.08. libssl tốn nhiều lệnh hơn rustls cho mỗi record (`plans/bench-cpp.md`).

## HTTP/2

`libem_http2.a` (nghttp2 lo framing, HPACK, flow control; em lo I/O) làm `em_http_serve` nói h2 với
cùng `em_http_handler`, mỗi stream một fiber, nên một handler chậm không chặn stream khác. Handler
viết cho h1 chạy nguyên trạng (`:authority` thành header `host`; `em_http_req.version` = 20).

- **Có sẵn:** h2 qua `em_tls` khi ALPN chọn "h2"; h2c prior-knowledge ngay trên cổng plain, chung
  cổng với h1. Body request qua `em_http_read_body` có flow control: chỉ gửi WINDOW_UPDATE khi
  handler đã đọc (window 256 KiB mỗi stream, 1 MiB mỗi connection), nên bộ nhớ có trần. Giới hạn và
  timeout lấy từ `em_http_cfg` như h1 (ánh xạ từng trường ghi ở `include/em_http.h`);
  `max_requests_per_conn` đạt thì GOAWAY, `max_concurrent_streams` mặc định 100. Peer RST_STREAM
  thì `em_http_read_body`/`em_http_respond` của stream đó trả `-ECANCELED`.
- **Không có:** server push, priority, `Upgrade: h2c` (RFC 9113 đã bỏ), trailers và body stream hai
  chiều (gRPC, đợt sau), `Expect: 100-continue` trên h2.
- **Build:** cần nghttp2 ≥ 1.57 (tìm bằng `pkg-config libnghttp2`, hoặc `make NGHTTP2_PREFIX=dir`).
  Link `libem_http2.a` và `-lnghttp2` kèm `-Wl,-u,em_http2_serve`: `libem_http` tham chiếu điểm vào h2
  bằng weak symbol, mà weak symbol không kéo member nào ra khỏi archive, nên không có `-u` thì
  `http2.o` không được link và h2 bị từ chối (ALPN không chọn được "h2", preface h2c nhận 400).
  Chương trình chỉ dùng h1 không phải link nghttp2.
- **ALPN:** em không đụng `SSL_CTX`, người dùng tự thêm "h2" (không có helper, vì helper buộc
  `libem_http` tham chiếu OpenSSL). Ưu tiên h2, sau đó http/1.1:

```c
static int alpn(SSL *s, const unsigned char **out, unsigned char *outlen,
                const unsigned char *in, unsigned inlen, void *arg)
{
    static const unsigned char srv[] = "\x02h2\x08http/1.1";
    return SSL_select_next_proto((unsigned char **)out, outlen, srv, sizeof srv - 1, in, inlen) ==
           OPENSSL_NPN_NEGOTIATED ? SSL_TLSEXT_ERR_OK : SSL_TLSEXT_ERR_NOACK;
}                                                // SSL_CTX_set_alpn_select_cb(ctx, alpn, NULL);
```

- **Kiểm:** h2spec (`tests/h2spec.sh`, h2c và TLS) pass hết trừ hai ca không thể pass ở đây: 3.5.2
  (cổng cũng nói h1 nên rác thay preface nhận h1 400, h2spec đòi GOAWAY) và 5.1.1.2 (nghttp2 không
  nhớ id stream đã đóng nên không GOAWAY). Có test tấn công (Rapid Reset, CONTINUATION flood...) và
  fuzz.
- **Chi phí:** mỗi stream h2 tốn khoảng 4.6x Ir của một request h1 keep-alive (8249 so với 1806,
  callgrind), phần của em chỉ khoảng 7%, còn lại là nghttp2 (`plans/http2.md`).
- **Đo** (workflow `bench`, `h2only=true`, server 1 CPU, 9 vòng, x86 và arm64): keep-alive em đứng
  thứ 2 sau h2o ở cả h2c và TLS, trước haproxy, hyper, nginx và Go; thua CPU h2o ở các ô keep-alive
  (chi phí nghttp2, đã chấp nhận). Churn TLS (bắt tay + 4 GET + đóng): CPU mỗi kết nối 0.55–0.70x
  nginx/h2o/haproxy, thua hyper 1.08–1.09 (cùng số lệnh, IPC trên VM như h1); em-uring có đuôi trễ
  churn p99 7–10 ms so với 1–1.5 ms của em-epoll, nguyên nhân chưa rõ, đã loại trừ client và
  scheduler (`plans/http2.md`).

## Tài liệu

- [DESIGN.md](DESIGN.md): các quyết định đã chốt, cái giá và điều kiện xét lại.
- [plans/](plans/): kế hoạch chi tiết từng mốc.
