# HTTP — đợt 1: server HTTP/1.0 và HTTP/1.1

Các đợt sau (chưa nằm trong plan này): đợt 2 là HTTP/2 (nghttp2 + ALPN, xong, `plans/http2.md`); đợt 3 là HTTP/3, chỉ
làm nếu em nhắm tới edge/CDN, và sẽ quyết sau khi có số của đợt 1 và 2.

## Cổng chặn

1. **Không làm thì hỏng ở đâu?** Người dùng C/C++ chỉ có TCP và TLS. Muốn phục vụ HTTP, họ phải
   tự ghép parser, keep-alive, chunked, giới hạn, timeout. Phần dễ sai nhất lại là phần bảo mật:
   request smuggling khi gặp cùng lúc Content-Length và Transfer-Encoding, slowloris, header quá
   lớn. HTTP cũng là workload mà người ta thực sự so runtime với nhau; bench echo không thuyết
   phục được ai đổi runtime.
2. **Chỗ nào đã làm gần giống?** Không có gì trong em. Ở ngoài:
   - picohttpparser (h2o) chỉ parse request line, header và chunked; không có I/O, không có
     state.
   - Phần còn lại (vòng keep-alive, body, giới hạn, response) phải viết, nhưng chỉ dùng API công
     khai của em và em_tls.
3. **Phiên bản nhỏ nhất:** một hàm phục vụ một kết nối (plain hoặc TLS). Hàm đó parse request,
   gọi handler của người dùng, ghi response, rồi lặp keep-alive. Handler là code đồng bộ chạy
   trên fiber, đúng thế mạnh của em.

## Quyết định

**`libem_http.a` nằm trong repo nhưng tách khỏi `libem`**, giống em_tls.
- Gồm `src/http.c` và `include/em_http.h`.
- Không có OpenSSL thì vẫn build được bản chỉ có plain. Phần TLS chỉ được bật khi em_tls có mặt.

**picohttpparser được vendor tại `third_party/picohttpparser/`**, ghim một commit, kèm LICENSE
(MIT). Nó gồm 2 file và được thiết kế để copy vào dự án; h2o, Fluent Bit và các dự án khác đều làm
vậy. Lý do chọn nó:
- Không cấp phát bộ nhớ và không callback: parse thẳng trên buffer em sở hữu.
- Header trả về dưới dạng con trỏ vào buffer đó, không copy.
- Có đường SSE4.2 và AVX2.

Đã cân nhắc và loại:
- llhttp: dùng callback, nặng hơn, phải sinh mã bằng TypeScript.
- Tự viết parser: vô ích, và sai thì thành lỗ bảo mật.

**Transport là plain hoặc em_tls, một con trỏ `em_tls *` có thể NULL.** Hai người dùng thật có từ
ngày đầu (http và https), nhưng chỉ khác nhau ở hai lời gọi recv/send, nên chỉ cần một nhánh `if`,
không cần vtable.

**Buffer.** Mỗi kết nối có một buffer đọc, mặc định 8 KiB và tối đa bằng `max_header_bytes`.
Request line và header nằm trọn trong đó; struct request trỏ vào buffer này nên chỉ sống trong
lúc handler chạy.
- Response được gom vào một buffer ghi (header + body nhỏ) rồi gửi bằng một lần send, chấp nhận
  copy một lần. Body lớn thì gửi thẳng từ con trỏ của người dùng, không copy.
- Pipelining: phần byte còn thừa sau một request được giữ lại cho vòng sau.
- Không cấp phát gì cho mỗi request.

## API (bản nháp, sẽ chốt khi implement)

```c
typedef struct em_http_req {
    const char *method, *path;  size_t method_len, path_len;
    int minor_version;                       /* 0 = HTTP/1.0, 1 = HTTP/1.1 */
    const struct em_http_header *headers;    /* name/value: pointers into the conn buffer */
    size_t nheaders;
    int64_t content_length;                  /* -1: chunked or none */
} em_http_req;

typedef struct em_http_conn em_http_conn;   /* opaque: buffers, keep-alive state, transport */

/* Body: reads (content-length or chunked, decoded) until 0 = end. Unread body is drained before
 * the next request (bounded by max_body_bytes, else the connection closes). */
ssize_t em_http_read_body(em_http_conn *c, void *buf, size_t len);

/* Response: one call, or a streamed form with chunked encoding. */
int em_http_respond(em_http_conn *c, int status, const struct em_http_header *h, size_t nh,
                    const void *body, size_t len);
int em_http_start(em_http_conn *c, int status, const struct em_http_header *h, size_t nh); /* chunked */
int em_http_write(em_http_conn *c, const void *buf, size_t len);
int em_http_end(em_http_conn *c);

typedef int (*em_http_handler)(em_http_conn *c, const em_http_req *r, void *arg);

/* Serves one connection until close/error; does not close fd. tls may be NULL. */
int em_http_serve(int fd, em_tls *tls, const em_http_cfg *cfg, em_http_handler h, void *arg);
```

`em_http_cfg` gồm: `max_header_bytes` (8 KiB), `max_headers` (64), `max_body_bytes`,
`header_timeout_ns` (slowloris), `idle_timeout_ns` (keep-alive), `max_requests_per_conn`.

## Ngữ nghĩa phải đúng (đều có test)

- **Phiên bản.** HTTP/1.0 mặc định đóng kết nối, trừ khi client gửi `Connection: keep-alive`.
  HTTP/1.1 mặc định giữ kết nối, trừ khi gặp `Connection: close`. Response trả về cùng
  minor_version với request.
- **Request smuggling** (RFC 9112 §6.3). Có cả `Transfer-Encoding` lẫn `Content-Length` thì trả 400
  và đóng. Content-Length lặp lại với giá trị khác nhau, hoặc không hợp lệ, cũng trả 400.
  Transfer-Encoding khác `chunked` thì trả 501.
- **Giới hạn.**
  - Header quá lớn: 431. Body vượt giới hạn: 413.
  - Hết `header_timeout`: đóng kết nối, có thể kèm 408.
  - Idle quá lâu giữa hai request: đóng im lặng.
  - Mọi timeout dùng deadline của scope em, không dùng timer riêng.
- **`Expect: 100-continue`.** Server chỉ gửi `100 Continue` khi handler bắt đầu đọc body. Nếu
  handler trả lời mà không đọc body thì body được drain có giới hạn, hoặc kết nối bị đóng.
- **Request HEAD.** Response không có body nhưng vẫn giữ Content-Length.
- **Pipelining.** Response trả về đúng thứ tự request.
- **Handler trả lỗi hoặc không gọi respond:** server trả 500 và đóng kết nối. Handler đã ghi được
  một phần response mà gặp lỗi: đóng kết nối.
- **Header `Date`:** chỉ tính lại mỗi giây một lần cho mỗi worker.

## Kiểm thử

- Test `t5x_http_*` trong `tests/`. Mỗi mục ở phần ngữ nghĩa có ít nhất một test, cho cả plain và
  TLS. Client trong test viết bằng em và gửi byte thô, để kiểm được cả input sai.
- Fuzz phần quanh parser (vòng request, chunked, drain body) bằng libFuzzer, có ASan. Chạy ngắn
  trên CI và chạy dài ở local trước khi merge.
- Chạy được với curl (`--http1.0`, `--http1.1`, keep-alive, chunked upload) như một bước smoke test
  trên CI.

## Bench

- **Các ô đo:**
  - GET nhỏ, keep-alive, body 13 B kiểu "Hello, World!" của TechEmpower plaintext; có và không có
    pipelining (độ sâu 16).
  - Response 4 KiB.
  - Churn: mỗi kết nối chỉ một request.
  - Bản TLS của ô keep-alive và ô churn.
- **Client:** mở rộng client hiện có (chế độ `http`) để giữ nguyên cách đo CPU, ghim CPU và
  histogram. Client parse response bằng crate httparse. Không dùng wrk, vì nó sẽ đổi cách đo.
- **Đối thủ:**
  - **nginx** (`return 200`): làm mốc.
  - **h2o:** chính là người dùng picohttpparser.
  - **hyper** (tokio).
  - **Go net/http:** goroutine, tức mô hình "code đồng bộ trên luồng nhẹ" gần em nhất.
  - **ASP.NET Core Kestrel:** luôn ở top TechEmpower plaintext.
  - **Photon HTTP** và **Boost.Beast:** nếu bench C/C++ (plans/bench-cpp.md) đã có runtime của
    hai đối thủ này.
  - Tất cả chạy 1 worker, ghim 1 CPU, giống bench echo.

## Thứ tự làm

1. Vendor picohttpparser. Viết `http.c`: chỉ GET và keep-alive, chưa có body. Test và bench ô
   GET nhỏ so với nginx và h2o, để biết sớm đường nóng đứng ở đâu.
2. Thêm body (Content-Length, chunked, 100-continue), các giới hạn, timeout, HEAD, pipelining.
   Kèm đủ test ngữ nghĩa và fuzz.
3. TLS (`em_tls`), các ô TLS, rồi lần lượt thêm các đối thủ còn lại.
4. README, `include/em_http.h` có tài liệu đầy đủ, ví dụ.

## Quyết định lúc khởi động (2026-11-12)

- **Dừng sau bước 1 (M1).** Làm xong GET + keep-alive, bench so với nginx, h2o và haproxy, rồi xem
  số trước khi làm bước 2–4. Nếu đường nóng đứng sai chỗ thì sửa kiến trúc trước khi thêm body/TLS.
- **Đối thủ.**
  - Thêm **haproxy** (`http-request return status 200 ... string "Hello, World!"`, `nbthread 1`).
  - **Kestrel hoãn** sang sau đợt 1 (phải cài .NET SDK trên CI bench; Go + hyper + h2o đã đại diện
    đủ các mô hình).
  - **Photon HTTP và Boost.Beast là tuỳ chọn:** chỉ làm nếu dựng rẻ từ bench/cpp, và không chặn
    việc xong đợt 1.
- **Phán định.** Luật THUA (trung vị > 1.05 và mọi vòng > 1) áp cho **mọi** đối thủ HTTP, kể cả
  nginx và haproxy. Không còn đối thủ nào chỉ được in để tham khảo.
- **SIMD.** picohttpparser chọn SSE4.2 lúc compile, không có dispatch lúc chạy.
  - Makefile mặc định portable (không `-msse4.2`); `HTTP_SSE42=1` bật nó.
  - Bench luôn bật `HTTP_SSE42=1`. README nói rõ người dùng phải tự bật.
  - Trade-off: bản build mặc định chậm hơn ở parse. Xét lại khi baseline của các distro là
    x86-64-v2.
- `max_requests_per_conn` giữ nguyên như plan.

## Quyết định M3 (2026-11-13)

Trước M3 trả hai nợ của M2.

- **Send timeout.** Thêm `send_timeout_ns`, mặc định 60 s, `-1` là tắt.
  - Ngữ nghĩa giống `send_timeout` của nginx: chỉ đóng khi một lần send không đi được byte nào trong khoảng đó. Reader chậm mà vẫn nhận thì không bị cắt.
  - Mỗi `em_send` mở một scope deadline riêng. TLS gửi từng mảnh 64 KiB, vì `em_tls_send_all` không trả kết quả từng phần, nên mỗi mảnh có deadline riêng.
  - Hết hạn thì serve trả `-ETIMEDOUT` và không gửi thêm gì sau một response dở.
  - Trade-off: thêm một scope cho mỗi lần send. A/B ở local là 1.005x, nằm trong nhiễu.
- **Lingering close.** Khi serve đóng kết nối mà peer có thể còn đang gửi, close() sẽ sinh RST và client mất response. Các trường hợp:
  - 413 trước handler;
  - 400/431/501/417 khi request còn đang tới;
  - 500 hoặc `Connection: close` trên body chưa đọc;
  - request pipeline nằm sau request cuối mà `max_requests_per_conn` cho phép.

  Khi đó serve gọi `shutdown(SHUT_WR)` rồi bỏ byte thô cho đến EOF, tối đa 2 s hoặc 1 MiB. Không linger khi đóng bình thường, khi hết idle/header timeout, hay khi peer EOF/lỗi.
  - Trade-off: một fiber bị giữ tối đa 2 s cho mỗi kết nối đóng kiểu này.
- **TLS trong `em_http_serve`.**
  - Caller tự `em_tls_accept`. Serve đọc/ghi qua `em_tls_recv`/`em_tls_send_all` và không bao giờ shutdown, free hay close tls.
  - `libem_http` tham chiếu hai hàm đó bằng weak symbol, nên chương trình chỉ dùng plain không phải link OpenSSL.
  - Peer đóng TCP không kèm close_notify giữa hai request thì serve trả 0.
  - Các test `t5x` chạy cả bản plain lẫn bản `*_tls` (`-DHTTP_TLS`). curl smoke có thêm https.
- **Bench M3.**
  - Thêm ô `httptls 16/256` và `httpchurntls 64`.
  - Cấu hình TLS cố định cho mọi server: TLS 1.3, AES_256_GCM_SHA384, X25519, cert ECDSA P-256.
  - Đối thủ mới: hyper (tokio, rustls ở bản TLS) và Go net/http (bản plain). Cả hai đều chịu luật THUA.
  - **Go TLS chỉ để tham khảo**: crypto/tls không cho ghim cipher suite của TLS 1.3, nên không cùng điều kiện.
  - `make bench-em-http` giờ link libem_tls, vì binary bench có cả chế độ TLS. Vì thế bench và curl smoke cần OpenSSL hoặc AWS-LC.

## KHÔNG làm (đợt 1)

- HTTP client. Sẽ làm khi có nhu cầu proxy hoặc gọi API.
- HTTP/2, HTTP/3, WebSocket, upgrade nói chung.
- Router, middleware, URL decode, query parse, cookie, nén. Đó là việc của framework phía trên.
- Phục vụ file tĩnh, sendfile, kTLS.
- Binding Rust hay ngôn ngữ khác cho em_http.
- Nhiều worker trong bench (giữ 1 CPU như bench hiện tại).
- Viết lại hay tối ưu picohttpparser.

## Kết quả

### M1 trên CI (run 43186875512, commit 4c42b54, 9 vòng, x86 + arm64, `HTTP_SSE42=1` trên x86)

Server ghim 1 CPU. So em-http (uring và epoll) với nginx, haproxy, h2o (cả ba chạy epoll).

- **CPU mỗi request (us/rt):** không có ô THUA nào trên cả hai kiến trúc.
  - Keep-alive và 4k: em dùng 0.63–0.95x CPU của đối thủ. NGANG với h2o ở 3 ô: x86 epoll 256 conns, arm epoll 4k/256, x86 uring churn (1.02).
  - Churn: em-epoll THẮNG mọi đối thủ. Lo ngại từ local (malloc 16 KiB mỗi kết nối) không thành hiện thực trên CI.
  - Pipeline 16: em 15–22x thông lượng so với nginx/haproxy, 12–15x so với h2o. Nguyên nhân là em gom response vào wbuf và flush một lần trước recv, còn đối thủ ghi từng response. Đây đúng là quyết định kiến trúc, không phải trick riêng của bench.
- **THUA theo luật, chỉ ở trục p99/p50 và chỉ so với h2o:**
  - x86, pipeline 16 / 16 conns: uring 1.06, epoll 1.05.
  - arm, pipeline 16 / 16 conns: uring 1.10, epoll 1.25.
  - arm, keep-alive 1024 conns, epoll: 1.12.
  - Ở cả 5 ô này, p99 tuyệt đối của em thấp hơn h2o:
    - pipeline: 131–274 us so với 1,278–3,047 us;
    - arm 1024 epoll: 7,766 us so với 10,944 us.
  - THUA ở đây đến từ độ trải: p50 của em quá nhỏ nên jitter cố định của scheduler làm tỉ số phình lên, không phải em chậm hơn.
- Bytes mỗi response (`/`): haproxy 78, em 115, nginx/h2o 170. haproxy gửi ít byte nhất mà vẫn thua về CPU.

### M2 trên CI (run 43361502819, commit 2dd7422, 9 vòng, x86 + arm64, `HTTP_SSE42=1` trên x86)

Cùng bố cục với M1. em-http lần này bật timeout mặc định: header 30 s, idle 60 s. Trên uring, deadline đi qua heap của worker, mỗi worker giữ đúng 1 kernel timeout (2dd7422).

- **CPU mỗi request (us/rt):** vẫn không có ô THUA nào, trên mọi đối thủ và cả hai kiến trúc.
- **Tỉ lệ em/nginx so với M1:**
  - **uring:** trong khoảng nhiễu giữa hai run, ±0.03 ở x86 và +0.02–0.08 ở arm.
  - **epoll:** đắt hơn ở các ô nhiều kết nối:
    - keep-alive 1024: x86 0.73 → 0.81, arm 0.72 → 0.81;
    - churn arm: 0.86 → 0.94.
  - Nguyên nhân là timeout mới: mỗi lần recv phải chờ thì push/remove vào heap có tới 1024 phần tử. Đây là trade-off của việc bật timeout mặc định, không phải nợ. Xét lại nếu epoll ở ≥1k kết nối trở thành mục tiêu.
- **THUA theo luật, chỉ ở trục p99/p50:**
  - **x86:** pipeline 16 / 16 conns so với h2o, uring 1.09 và epoll 1.08. M1 cũng có ô này (1.06 / 1.05).
  - **arm:**
    - pipeline 16 / 256 conns: uring so với haproxy 1.06, so với h2o 1.15; epoll so với h2o 1.14.
    - churn epoll: so với nginx 1.06, so với haproxy 1.05.
  - **p99 tuyệt đối của em vẫn thấp nhất ở mọi ô THUA:**
    - pipeline arm 256: em 2,310–2,638 us; đối thủ 20,578–48,759 us.
    - churn arm epoll: em 1,212 us; nginx 1,221 us; haproxy 1,475 us.
  - Như M1, các ô này THUA vì p50 của em quá nhỏ nên tỉ số p99/p50 phình ra.
  - Ô M1 "arm keep-alive 1024 epoll" giờ không còn THUA.
- **Thông lượng pipeline 16:** gấp 16–20x nginx, 9–13x h2o.

### M3 trên CI (run 43468314581, commit 5f5de70, 9 vòng, x86 + arm64, AWS-LC)

Thêm hyper và Go net/http. Các ô TLS chạy TLS 1.3, AES-256-GCM, X25519, ECDSA P-256. Riêng Go dùng AES-128 nên chỉ để tham khảo.

- **Plain, CPU mỗi request:** không có ô THUA nào. em thắng hyper ở mọi ô:
  - keep-alive: 0.80–0.93x;
  - pipeline: em tốn 0.41–0.50x CPU mỗi request của hyper;
  - churn arm: 0.65–0.78x.

  Go tốn 1.6–2.5x CPU của nginx; em thắng Go mọi ô.
- **TLS, CPU mỗi request:**
  - Keep-alive: em-uring thắng mọi đối thủ (0.43–0.61x nginx). em-epoll thắng nginx, haproxy, h2o và ngang hyper, trừ một ô.
  - Churn (bắt tay đầy đủ): em tốn khoảng 0.5x CPU của nginx, haproxy, h2o.
  - **THUA hyper (rustls), 3 ô:**
    - TLS churn em-uring: x86 1.11, arm 1.26. Cùng ô đó em-epoll chỉ NGANG (1.04).
      - Phần chênh nằm ở em_tls trên uring, không ở HTTP. Bench echo cũ (run 43040445180) đã có đúng khoảng cách em-tls-uring/em-tls-epoll ở churntls: x86 265/243, arm 173/145.
      - Ô này lộ ra vì luật mới so em-uring với mọi đối thủ, kể cả đối thủ chạy epoll.
    - TLS keep-alive 16 conns em-epoll trên arm: 1.08 [1.00–1.13]. Khoảng này đã biết từ trước: libssl tốn nhiều lệnh hơn rustls mỗi record (plans/bench-cpp.md).
- **THUA ở trục p99/p50:**
  - Gồm các ô pipeline, 4k/16 x86, TLS keep-alive trên epoll, keep-alive 1024 epoll arm so với h2o.
  - p99 tuyệt đối của em vẫn thấp nhất, trừ một ô: TLS 256 conns epoll trên arm, em 3,392 us so với hyper 3,097 us. Ô này cùng gốc với ô CPU THUA ở trên.
- **x86 epoll đắt hơn M2 khi tính theo tỉ lệ so với nginx:** +0.05–0.11; churn 0.67 → 0.78.
  - Không kết luận được, vì máy x86 của CI đã đổi: mọi server nhanh hơn 25–35% ở số tuyệt đối. Arm không đổi.
  - A/B M2 so với M3 ở local quá nhiễu: http 16 epoll 1.12 [1.04–1.23], còn các ô khác < 1.
  - Thứ M3 thêm vào mỗi request: một `em_now()` và một scope trong `send_all`, cộng thêm lần kiểm deadline trước op.
  - Cách đo dứt khoát: chạy A/B cả hai binary trong cùng một job CI.


### A/B M2 / M3 trong cùng job (run 43551619641, `bench/http_ab.sh`, base 160066d, 9 vòng)

new/base CPU server mỗi request, trung vị [min–max]:

- x86: mọi ô SAME, trung vị 1.000–1.030. Ô epoll cao nhất 1.016 (http4k 16). Vậy độ lệch +0.05–0.11 so với nginx giữa M2 và M3 đến từ việc CI đổi máy x86, không phải từ code M3.
- arm: 15/16 ô SAME (trung vị 1.012–1.065). Một ô WORSE: http4k 16 uring 1.057 [1.032–1.090].
- Mọi trung vị đều ≥ 1. Đó là giá của timeout M3 (một `em_now()` và một scope mỗi lần send, cộng lần kiểm deadline trước op), khoảng 1–3% trên x86 và 2–6% trên arm. Đây là trade-off đã chọn ở M3: không có timeout gửi thì một peer không đọc giữ kết nối mãi.
  - Xét lại nếu một ô plain vs đối thủ chuyển sang THUA vì phần này.

### TLS churn trên uring (profile 43550719695, AWS-LC; chẩn đoán local)

- Số lệnh mỗi kết nối bằng nhau giữa hai backend.
  - x86: `instructions:u` 1.077M / 1.084M, `cycles:u` và `cycles:k` cũng bằng nhau (443k / 448k, 76.6k / 76.6k). Trong profile, rps uring chỉ thấp hơn 1.6%.
  - arm: `instructions:u` 835k / 842k, `instructions:k` 97k / 96k, nhưng `cycles:k` 160k / 109k (+46%), `cycles:u` 414k / 375k (+10%), `branch-misses:u` 888 / 559.
- Theo profile arm, phần dư mỗi kết nối nằm chủ yếu trong libcrypto (+5 µs, cùng số lệnh) và `_raw_spin_unlock_irqrestore` (+3 µs). Không có symbol mới nào của io_uring.
- Syscall mỗi kết nối: uring 4, epoll 11. Không có io-wq, context switch không đáng kể.
- Local x86 (máy dùng chung, nhiễu 5–10%): uring và epoll hoà.
  - Thử bỏ lần `recv` luôn EAGAIN ngay sau `flush()` trong `fill()` (~0.93 syscall/kết nối): không đo được lợi ích, đã bỏ.
- Kết luận: cùng hiện tượng `plans/tls-fix.md` Phần 2 đã ghi, IPC thấp hơn trên VM arm khi chạy uring. Không phải việc thừa trong em_tls hay em_http.
  - Không sửa. Điều kiện xét lại giữ nguyên: uring churn trên arm thật (không phải VM) vẫn > 1.1x epoll.
  - THUA hyper ở ô TLS churn em-uring do gốc này. x86 1.11 nằm trong nhiễu giữa các run: profile cho thấy chi phí server process bằng nhau.

### Nợ: fuzz http flake trên CI x86 (ci 43551227180, 43352616779)

- Kịch bản lỗi: `em_run` trả `-ENOMEM` (-12) giữa chừng một lượt fuzz, tại input thứ ~2.6k (lần trước sau ~17 s). Chỉ gặp trên CI x86 (kernel 7.0.0-aws), chưa gặp trên arm.
- Đã loại:
  - Không phụ thuộc input: input crash chạy lại 200 lần không lỗi.
  - Không do memlock: ép uring với memlock 16 KB, `em_run` lặp liên tục không lỗi.
  - Không tái hiện local: kernel 7.2, 606k input / 4 phút; `em_run` rỗng lặp 200k lần trên cả hai backend đều không lỗi.
- Nguồn -ENOMEM khả dĩ trong `em_run`:
  - `io_uring_queue_init` của worker; probe 2 entry đã qua nên không có fallback sang epoll;
  - `mmap` stack fiber gốc;
  - `eventfd`.
  Harness không phân biệt được ba nguồn này.
- Điều kiện xoá: biết được bước nào trả -ENOMEM (in thêm chẩn đoán khi lỗi), rồi sửa hoặc chứng minh là lỗi môi trường của runner.

### Nợ fuzz http flake: đã trả (ci 43619224492, 43714647516)

Diag cho thấy `io_uring_queue_init(256/1024) = -ENOMEM`, trong khi ring probe 2 entry, `mmap` và
`eventfd` đều tạo được. VmLck của process bằng 0, RLIMIT_MEMLOCK là 8 MiB.
- io_uring tính ring vào `locked_vm` của cả user, không phải của process.
- Kernel giải phóng ring bất đồng bộ.
- Fuzzer gọi một `em_run` cho mỗi input, và bước test ngay trước đó tạo hàng nghìn ring cùng user.
- Kết quả: hạn mức memlock bị dùng hết trước khi kernel kịp trả lại.

Sửa: harness chạy epoll (`setenv("EM_BACKEND", "epoll", 0)` trong `LLVMFuzzerInitialize`).
`src/http.c` chỉ thấy `em_recv`/`em_send`, nên backend không ảnh hưởng tới thứ đang fuzz. Đã bỏ
phần diag.

Không đổi em: chương trình gọi `em_run` liên tục theo kiểu fuzzer không phải cách dùng thật.
Giới hạn memlock của io_uring đã được ghi trong README.
