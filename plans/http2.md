# HTTP — đợt 2: server HTTP/2

**Trạng thái (2026-12-22): XONG** M1, M2, M3. Còn mở một mục đo đạc không chặn: đuôi trễ churn TLS
của em-uring (xem M3), chờ máy có CPU cách ly.

Đợt 1 (`plans/http.md`) đã xong: server HTTP/1.0 và 1.1, plain và TLS. Đợt này thêm HTTP/2 cho cùng
handler. Mục tiêu đặt lúc khởi động (2026-11-15): **web trước, gRPC sau**. Body stream hai chiều và
trailers để sang đợt sau, khi đã có số đo của đợt này.

## Cổng chặn

1. **Không làm thì hỏng ở đâu?**
   - Trình duyệt và CDN nói chuyện thẳng với em qua TLS sẽ bị hạ xuống HTTP/1.1. Một trang có
     nhiều tài nguyên phải mở 6 kết nối, mỗi kết nối một lần bắt tay TLS. Bắt tay chính là chỗ đắt
     nhất của em: ô TLS churn tốn khoảng 100–190 µs mỗi kết nối, trong khi một request keep-alive
     chỉ tốn vài µs.
   - Proxy phía trước (Envoy, nginx `grpc_pass`, các load balancer của cloud) muốn nói h2 với
     upstream thì không dùng em được.
   - gRPC bắt buộc h2. Đợt này chưa làm gRPC, nhưng chọn sai dạng dữ liệu bây giờ thì đợt sau
     phải viết lại.
2. **Chỗ nào đã làm gần giống?**
   - `em_http`: handler, `em_http_req`, `em_http_respond`/`em_http_read_body`, cấu hình giới hạn
     và timeout. Handler của người dùng phải chạy nguyên trạng trên h2; đây là người dùng thứ hai
     có thật của API đó, không phải người dùng giả định.
   - `em_tls`: đã chạy song công (một fiber đọc, một fiber ghi). ALPN do người dùng tự cấu hình
     trên `SSL_CTX`.
   - `em_park`/`em_unpark`: đủ để một fiber chờ fiber khác trên cùng worker. Không cần primitive mới.
   - nghttp2 (thư viện của curl, nginx cũ, h2o, Apache): framing, HPACK, flow control, trạng thái
     stream, có sẵn các biện pháp chống Rapid Reset và CONTINUATION flood. Nó không tự làm I/O:
     ta đưa byte vào (`nghttp2_session_mem_recv2`) và lấy byte ra (`nghttp2_session_mem_send2`)
     trên buffer của em.
3. **Phiên bản nhỏ nhất:**
   - `em_http_serve` tự nhận ra h2: TLS mà ALPN chọn "h2", hoặc plain mà 24 byte đầu là preface h2
     (h2c prior-knowledge).
   - Mỗi stream chạy handler hiện có trên một fiber riêng.
   - Response trọn gói như đợt 1.
   - Người dùng chỉ cần thêm "h2" vào ALPN của `SSL_CTX`. Code handler không đổi.

## Quyết định

**Code nằm trong `src/http2.c` và build thành `libem_http2.a`, tách khỏi `libem_http`.**
- `em_http_serve` tham chiếu điểm vào h2 bằng weak symbol, đúng cách đợt 1 làm với em_tls.
  Chương trình chỉ dùng h1 không phải link nghttp2.
- Khi thiếu nghttp2, ALPN không chọn được "h2". Preface h2c thì nhận 400 rồi đóng kết nối.

**nghttp2 lấy từ hệ thống**, tìm bằng `pkg-config libnghttp2`. Có thêm `NGHTTP2_PREFIX=dir`, giống
`TLS_PREFIX`.
- Bắt buộc phiên bản ≥ 1.57 (có chống Rapid Reset, CVE-2023-44487), kiểm lúc compile.
- Chống CONTINUATION flood (CVE-2024-27983/28182) có từ 1.61. Ubuntu 24.04 đóng gói 1.59.
  **Giữ sàn 1.57, không nâng lên 1.61 và không kiểm phiên bản cho lỗi này**: distro backport bản
  vá mà không đổi số phiên bản, nên số phiên bản không trả lời được câu hỏi. Câu trả lời là test
  `CONTINUATION flood` riêng (xem mục Kiểm thử), chạy trên CI Ubuntu với gói hệ thống. Bản 1.59
  của Ubuntu chưa được backport thì test đó đỏ và ta biết ngay; lúc đó mới quyết giữa nâng sàn
  hay tự chặn ở fiber đọc.
- Đã cân nhắc và loại:
  - Vendor nghttp2: khoảng 30 file C, phải theo dõi CVE thay cho distro.
  - Tự viết h2 và HPACK: sai thì thành lỗ bảo mật, đúng y lý do đợt 1 không tự viết parser.

**Mô hình fiber cho mỗi kết nối h2:**
- **Fiber đọc** (fiber của `em_http_serve`): recv, đưa byte vào nghttp2. Các callback của nghttp2
  chỉ ghi vào trạng thái của stream và unpark, không bao giờ park.
- **Fiber ghi:** park cho đến khi có việc cần ghi, rồi gọi `mem_send2` và gửi, cho đến khi
  nghttp2 không còn gì.
  - em_tls cho phép một fiber đọc và một fiber ghi chạy cùng lúc.
  - Trên plain socket, em đã cho recv và send chạy song song trên cùng fd.
- **Mỗi stream một fiber**, spawn trong scope của kết nối khi header đã đủ. Số stream đồng thời
  bị chặn bởi `SETTINGS_MAX_CONCURRENT_STREAMS` (mặc định 100).
- Cả ba fiber chạy trên cùng một worker và nhường nhau theo kiểu cooperative. Session nghttp2
  không có khoá, và không gọi nghttp2 khi đang dở một lời gọi khác.
- Đã cân nhắc và loại: chạy các handler lần lượt trên fiber đọc. Cách đó gây head-of-line
  blocking, mất lý do tồn tại của h2.

**Đường đi của dữ liệu:**
- **Nhận:** socket → buffer đọc của kết nối (hoặc em_tls) → nghttp2.
  - nghttp2 trả payload DATA bằng con trỏ vào buffer đó.
  - Ta copy một lần vào buffer của stream; `em_http_read_body` copy ra buffer của người dùng.
  - Buffer stream bị chặn bởi flow-control window: chỉ gửi WINDOW_UPDATE khi handler đã đọc. Nhờ
    vậy bộ nhớ có trần và backpressure tự có, không cần cơ chế riêng.
- **Gửi:**
  - `em_http_respond` nộp response cho nghttp2, đánh thức fiber ghi, rồi park cho đến khi body đã
    gửi xong hoặc stream bị huỷ. Ngữ nghĩa "body phải còn sống đến khi respond trả về" giữ nguyên
    như đợt 1.
  - Body lớn đi thẳng từ con trỏ của người dùng (`NGHTTP2_DATA_FLAG_NO_COPY`, frame header và
    payload trong một lần gửi). Body nhỏ đi qua buffer của `mem_send2`.

**Ánh xạ cấu hình và ngữ nghĩa** (dùng chung `em_http_cfg`, không thêm cấu trúc mới):

| `em_http_cfg` | h2 |
|---|---|
| `max_header_bytes` | `SETTINGS_MAX_HEADER_LIST_SIZE`. Vượt thì RST_STREAM (không trả 431: nghttp2 báo trong callback header, khi đó chưa trả response được) |
| `max_headers` | đếm trong callback header. Vượt thì RST_STREAM, cùng lý do |
| `max_body_bytes` | Content-Length vượt thì 413 trước handler. Body DATA vượt thì `read_body` trả `-EMSGSIZE`, như chunked ở đợt 1 |
| `max_requests_per_conn` | tổng số stream. Đạt ngưỡng thì gửi GOAWAY, các stream đang chạy vẫn hoàn tất |
| `header_timeout_ns` | từ lúc mở kết nối đến khi xong preface và SETTINGS; với mỗi stream, từ HEADERS đầu đến END_HEADERS |
| `idle_timeout_ns` | không có stream nào đang chạy và không có frame nào trong khoảng này thì GOAWAY rồi đóng. Mỗi lần `read_body` chờ cũng tính khoảng này, hết hạn thì RST_STREAM |
| `send_timeout_ns` | áp cho từng lần send của fiber ghi, hết hạn thì đóng kết nối |

- `em_http_req` cho h2:
  - `:method` → `method`, `:path` → `path`.
  - `:authority` được đưa vào danh sách header dưới tên `host`, để handler viết cho h1 vẫn chạy
    được.
  - Thêm trường `int version` (11 hoặc 20). Trước 1.0 đổi struct công khai vẫn chấp nhận được.
- Response h2 không có `Connection` hay `Keep-Alive`. `Date` và `content-length` do em thêm, như
  đợt 1.
- HEAD giữ nguyên ngữ nghĩa.

**Trade-off đã biết:**
- Mỗi stream tốn một fiber và một buffer stream. Không còn "không cấp phát gì cho mỗi request" như
  h1: stack fiber lấy từ free list của worker, buffer lấy từ pool của kết nối.
- Mỗi DATA nhận được copy thêm một lần (vào buffer stream).
- Xét lại cả hai nếu bench cho thấy chi phí mỗi stream > 1.2x chi phí mỗi request h1
  keep-alive.
- Đo (callgrind, epoll, h2c GET / 13 B, 16 conn x 10 stream): h2 8249 Ir/request, h1 1806 Ir/request,
  user-space. Phần của em (http2.c, fiber, ctx, scope) khoảng 600 Ir (7%); phần còn lại là nghttp2
  (HPACK, kiểm tra header, tra map stream, mem_send) và malloc của nó. Fiber mỗi stream không phải chỗ
  tốn: spawn + switch < 1%. Vì vậy không đổi kiến trúc; ngưỡng 1.2x không đạt được chừng nào còn dùng
  nghttp2 (riêng nó đã > 3x h1). h2s dùng lại qua freelist của kết nối (malloc 9 KB không vào tcache).
- Kết quả M1 (bench 44459030422, h2load -m10, AES-256 cho mọi server): bảng (k) GET nhỏ 1.6–2.2x,
  GET 4 KiB 0.85–1.5x. CPU em-h2 so với h2o 1.4–2x ở GET nhỏ, thắng nginx mọi ô. Freelist h2s giảm
  3–15% µs/request trên arm (x86 đổi máy giữa hai run, không so được).
- **Quyết định (2026-11-19):** chấp nhận tạm. Ngưỡng xét lại đổi thành: chi phí mỗi stream > 2.5x
  mỗi request h1 cho GET nhỏ, hoặc > 1.5x cho 4 KiB (tức là phần của em, không phải nghttp2, phình ra).
  Khoảng cách tới h2o là chi phí của nghttp2; trả bằng HPACK và framing tự viết, xếp **sau khi xong
  các đợt HTTP** (mục KHÔNG làm bên dưới chỉ áp cho đợt 2).

## API (bản nháp, chốt khi implement)

```c
/* em_http.h: không thêm hàm mới. em_http_serve tự chuyển sang h2 khi ALPN = "h2"
 * hoặc khi gặp preface h2c, nếu libem_http2.a đã được link. */
typedef struct em_http_req { /* ... như đợt 1 ... */ int version; /* 11 hoặc 20 */ } em_http_req;

/* em_http_cfg thêm đúng một trường: */
unsigned max_concurrent_streams; /* SETTINGS_MAX_CONCURRENT_STREAMS; mặc định 100 */
```

Người dùng TLS tự thêm "h2" vào ALPN bằng `SSL_CTX_set_alpn_select_cb`. README có sẵn một
callback 6 dòng. Không có helper trong libem_http, vì helper đó buộc libem_http phải tham chiếu
OpenSSL.

## Ngữ nghĩa phải đúng (đều có test)

- Handler h1 chạy không đổi trên h2: cùng một test, chạy qua h1, h2 qua TLS và h2c.
- Nhiều stream đồng thời: một handler chậm không chặn các stream khác.
- Flow control:
  - Client có window nhỏ thì response lớn vẫn đi hết.
  - Body request lớn hơn window thì `read_body` vẫn đọc đủ.
  - Bộ nhớ của mỗi stream không vượt window.
- RST_STREAM từ client trong lúc handler chạy:
  - `read_body` và `respond` của stream đó trả `-ECANCELED`.
  - Fiber kết thúc, không rò rỉ.
- GOAWAY:
  - Khi đạt `max_requests_per_conn` hoặc idle, stream đang chạy vẫn hoàn tất.
  - Khi peer gửi GOAWAY, serve kết thúc sau khi xong các stream.
- Các giới hạn và timeout ở bảng trên, mỗi dòng một test.
- Scope huỷ hoặc deadline của caller: mọi fiber stream đều dừng và serve trả về.
- Tấn công:
  - Rapid Reset: mở rồi huỷ stream liên tục mà số fiber và RSS vẫn có trần.
  - CONTINUATION flood: header chia nhỏ vô hạn (test riêng, xem mục Kiểm thử).
  - HPACK bomb: header nén nhỏ, giải nén ra lớn.
  - SETTINGS flood và PING flood.

## Kiểm thử

- Test `t6x` trong `make test`/`make test-asan`, trên cả hai backend, mỗi test chạy cả h2c lẫn h2
  qua TLS. Client test là nghttp2 phía client, đã có sẵn trong cùng thư viện, không cần thêm
  dependency.
- **h2spec** (bộ kiểm conformance chuẩn, binary Go, tải cố định một phiên bản trên CI): chạy
  toàn bộ, mọi mục phải pass. Mục nào bỏ qua phải ghi lý do trong plan. Hai mục bỏ qua
  (`KNOWN` trong `tests/h2spec.sh`):
  - 3.5.2 (chỉ h2c): cổng cũng nói HTTP/1, preface rác là request h1 và nhận 400 h1, h2spec
    muốn GOAWAY hoặc đóng.
  - 5.1.1.2: nghttp2 không theo dõi id stream đã đóng nên không GOAWAY; sửa được chỉ khi tự
    viết framing.
- **Test CONTINUATION flood**, tách riêng, tên nói rõ CVE-2024-27983/28182:
  - Client là byte thô, không phải nghttp2 client (client đúng chuẩn không sinh được frame này):
    preface, SETTINGS, rồi HEADERS không có END_HEADERS, theo sau là 10.000 frame CONTINUATION
    nhỏ không bao giờ có END_HEADERS. Gửi ở cả h2c lẫn h2 qua TLS.
  - Pass khi: server gửi GOAWAY hoặc đóng kết nối trước khi client gửi hết; handler không bao
    giờ được gọi; RSS của server tăng dưới một trần cố định ghi trong test.
  - Không skip, không điều kiện theo phiên bản. Chạy trong `make test` trên mọi job CI, nên job
    Ubuntu kiểm đúng gói 1.59 mà người dùng Ubuntu sẽ link.
- `curl --http2` và `--http2-prior-knowledge` trong `tests/http_curl.sh`.
- Fuzz: harness libFuzzer gửi byte thô vào serve qua h2c (preface + frame). Corpus mồi lấy từ
  output của h2spec.

## Bench

- Client: **h2load** (gói `nghttp2-client`). CPU server đo như cũ (`/proc/stat` của CPU server).
- Ô: h2 qua TLS và h2c, 16 và 256 kết nối × 10 stream mỗi kết nối, GET 13 B và 4 KiB; thêm churn
  h2 qua TLS (mỗi kết nối một vài request).
- Đối thủ: nginx (`http2 on`), h2o, haproxy, hyper (h2), Go net/http (h2 qua TLS). Cấu hình TLS
  cố định như đợt 1. Luật THUA áp cho mọi đối thủ.
- Thêm một ô đối chiếu: em h1 keep-alive với cùng số request. Ô này để đo chi phí mỗi stream so
  với mỗi request h1 (điều kiện xét lại trade-off ở trên).

## Thứ tự làm

1. **M1:** build `libem_http2.a`, phát hiện ALPN và h2c, mô hình ba loại fiber, GET không body,
   response trọn gói. Có test, chạy một phần h2spec, bench GET so với nginx và h2o. Test
   CONTINUATION flood làm ngay ở M1, không đợi M2: kết quả của nó quyết định sàn phiên bản. **Dừng xem số**
   trước khi làm tiếp: nếu chi phí mỗi stream đứng sai chỗ thì sửa kiến trúc trước.
2. **M2:** body và flow control, giới hạn, timeout, GOAWAY, RST, test tấn công, h2spec đầy đủ,
   fuzz.
   - **M2 core: XONG** (`src/http2.c`, test `t64_h2_body`, `t65_h2_timeout`, `t66_h2_lifecycle`).
   - Test tấn công (t70 Rapid Reset, t71 HPACK bomb, t72 SETTINGS/PING flood) và fuzz libFuzzer
     (CI, ASan + UBSan, 60 s): XONG (`30d0b42`). h2spec đầy đủ: XONG, trừ 3.5.2 và 5.1.1.2 (lý do ở
     mục Kiểm thử).
3. **M3:** các đối thủ còn lại, ô churn, README, doc trong `em_http.h`.
   - README và doc `em_http.h`: XONG.
   - Đối thủ haproxy, hyper (h2c và TLS), Go (TLS) và ô `h2churntls` (bắt tay đầy đủ + 4 GET + đóng,
     64 kết nối, h2load chạy lặp): XONG. Bench CI run 47477994472 (`e8369cc`, awslc, 9 vòng):
     - Keep-alive: em thứ 2 sau h2o ở cả h2c và TLS, trên cả x86 và arm (thang 10, tổng x86 h2c:
       h2o 9.02, em 6.3, haproxy 5.38, hyper 4.51, nginx 3.51; TLS: h2o 9.21, em 6.9/6.7, hyper
       5.64, haproxy 5.08, nginx 4.64, Go 1.27). THUA CPU chỉ trước h2o (chi phí nghttp2, đã chấp
       nhận ở M1), cộng một ô sát ngưỡng trước haproxy (h2tls4k c16 uring x86, 1.06).
     - Churn: CPU mỗi kết nối 0.55–0.70x nginx/h2o/haproxy nhưng **THUA hyper 1.08–1.09** (uring
       cả hai arch, epoll trên arm). em-uring có đuôi trễ churn (p99 10.5 ms x86, p999 16 ms arm)
       trong khi em-epoll và hyper giữ 1–2 ms. Điều tra (local, 2026-12-05):
       - CPU churn thua hyper: không do h2. Callgrind mỗi kết nối em-h2 1.360M Ir, hyper-h2 1.368M;
         libcrypto chiếm 86%, nghttp2 43k, code em ~1%. `instructions:u`/`cycles:u` bằng hyper.
         h1 cũng thua hyper ở `httpchurntls` (run 43468314581). Cùng gốc với mục "TLS churn trên
         uring" trong `plans/http.md` (cycles kernel/IPC trên VM CI), đã chấp nhận ở đó; điều kiện
         xét lại giữ nguyên. Không sửa.
       - Đuôi trễ churn em-uring: không tái hiện local (máy bị tải nặng). Giả thuyết "artifact của
         client h2load 2 thread" đã BÁC BỎ (bench run 47539903223, nhánh `exp/h2churn-t4`, 9 vòng):
         với `-t 4` plateau 7–21 ms của nginx/h2o/haproxy/Go vẫn còn, em-epoll và hyper xấu đi
         (1–1.5 → 2.5–3 ms, 4 thread trên 3 CPU client); em-uring `-t 2` tái lập (p99 7.7 ms x86,
         p999 14.9 ms arm). Ô chính giữ `-t 2`. Suy luận (chưa đo phía server): server làm cả loạt
         handshake (64 × ~200 µs ≈ 13 ms) trước request của kết nối đã bắt tay xong; em-uring làm
         vậy một phần, em-epoll và hyper xen kẽ. Đo phía server (local, 1280 kết nối/backend, đếm
         số dispatch handshake chen trước fiber serving từ lúc được đánh thức tới lúc chạy) BÁC BỎ
         phần này: uring trung bình 0.51 (p99 12), epoll 2.17 (p99 40); `send` phản hồi trên uring
         chịu 0.02 dispatch chen trước. Không dùng accept multishot (`ur_accept` single-shot).
         Thứ tự hàng đợi và thời điểm submit/gặt đã loại trừ. Còn nghi tầng kernel/TCP (send qua
         ring so với `send()` tức thì: ACK, wake-up client, `COOP_TASKRUN`), chỉ đo được trên máy
         có CPU cách ly. Không sửa; điều kiện xét lại: có máy yên để đo `recv`/gói tin cả hai backend.
     - Trục p99/p50 phạt server có p50 thấp: em thua nginx/hyper trên trục này nhưng p99 tuyệt đối
       tốt hơn.
     - Go thương lượng AES-256 với h2load (client chỉ chào AES-256), nên lý do để Go chỉ làm tham
       chiếu không còn với h2; không đổi kết luận nên chưa sửa `REF_SERVERS`.

## KHÔNG làm (đợt 2)

- **Body stream và trailers.** Đây là gRPC, làm ở đợt sau khi đã có số đo của đợt này. Dạng dữ
  liệu đợt này đã chừa chỗ: mỗi stream một fiber, nên stream hai chiều chỉ là thêm hàm, không
  phải đổi mô hình.
- **Server push:** trình duyệt đã bỏ, RFC 9113 không khuyến khích.
- **h2c qua `Upgrade: h2c`:** RFC 9113 đã bỏ. Chỉ hỗ trợ prior-knowledge.
- **Priority:** cả scheme cũ của RFC 7540 lẫn RFC 9218. Gửi theo thứ tự sẵn sàng.
- HTTP/2 client, HTTP/3.
- Tự viết HPACK hay framing, vendor nghttp2. HPACK và framing tự viết đã xếp lịch: sau các đợt HTTP
  (xem quyết định ở mục trade-off mỗi stream).
- Helper ALPN trong libem_http.
- Rust binding cho em_http.

## Trade-off và nợ

Trade-off: xem các mục ở trên (fiber và buffer cho mỗi stream, copy DATA một lần, nghttp2 lấy từ
hệ thống).

M2 core, các quyết định đã chốt:

- **Window: 256 KiB mỗi stream, 1 MiB cả connection** (`STREAM_WIN`, `CONN_WIN`). Bộ nhớ body chưa
  đọc của một connection không vượt 1 MiB (cộng phần nghttp2 giữ), mỗi stream không vượt 256 KiB;
  buffer của stream lớn dần từ 16 KiB tới đúng mức data đã tới, GET không cấp buffer. Giá: một
  stream đơn lẻ có BDP lớn hơn 256 KiB (RTT lớn, băng thông cao) bị chặn throughput upload; tăng
  `STREAM_WIN` khi có số đo cho thấy upload chậm vì window. Với 4 stream cùng upload thì connection
  window 1 MiB là trần chung.
- **WINDOW_UPDATE chỉ khi handler đã đọc** (`no_auto_window_update` + `nghttp2_session_consume`).
  Byte chưa đọc khi stream đóng được trả lại connection window để không làm nghẹt stream khác.
- **Handler không đọc body:** response xong khi request chưa hết thì gửi RST_STREAM(NO_ERROR)
  (RFC 9113 mục 8.1) rồi bỏ phần body còn lại, thay vì giữ stream mở chờ. Giá: client cứ gửi tiếp
  sẽ bị cắt; chấp nhận vì handler đã quyết không cần body.
- **Timeout:** timer duy nhất là deadline của lần recv của reader (min của boot, header block,
  idle, và các `read_body` đang chờ); hết hạn thì `expire()` quét. Header block không bỏ dở được
  (trạng thái HPACK): hết `header_timeout_ns` thì RST stream đó, thêm một lần `header_timeout_ns`
  nữa mà block chưa xong thì GOAWAY và đóng.
- `Expect: 100-continue` trên h2: chưa làm.

Nợ: không có.
