/* CVE-2023-44487 (Rapid Reset). Raw bytes: preface, SETTINGS (never acked), then 100000 times a
 * HEADERS (GET, END_STREAM) immediately followed by RST_STREAM(CANCEL) on one connection. The handler
 * holds its slot for 2 ms and an RST does not wake it, so unless the server counts a reset stream
 * against max_concurrent_streams until its fiber is gone, fibers pile up. Passes when
 *   - never more than max_concurrent_streams handlers run at once,
 *   - the process grows less than RSS_CAP,
 *   - the server ends the connection (GOAWAY, or close: nghttp2 >= 1.57 rate-limits resets) or, if it
 *     does not, a normal request afterwards is still answered. Which one it was is printed. */
#include "h2_attack.h"

#define PAIRS    100000
#define BATCH    100
#define MAXSTR   100u
#define RSS_CAP  (16u << 20) /* seen: 1.3 MB (8 MB under ASan + TLS); 100 streams are ~1 MiB of h2s plus fibers */

static int main_fn(void *arg)
{
    (void)arg;
    em_scope dl, sc;
    struct hsrv s;
    uint16_t port;
    em_scope_open(&dl, em_now() + 120000000000ll);
    http_cfg.max_concurrent_streams = MAXSTR;
    atk_hold_ns = 2000000;
    atk_start(&s, &sc, &port);

    atk_t *a = atk_open(port);
    size_t before = rss();
    static uint8_t batch[BATCH * (9 + sizeof atk_get + 9 + 4)];
    uint32_t sid = 1;
    int sent = 0;
    while (sent < PAIRS && !a->closed && !a->goaway) {
        size_t n = 0;
        for (int i = 0; i < BATCH; i++, sid += 2) {
            n += frame(batch + n, NGHTTP2_HEADERS, NGHTTP2_FLAG_END_HEADERS | NGHTTP2_FLAG_END_STREAM, sid, atk_get, sizeof atk_get);
            uint8_t code[4] = { 0, 0, 0, NGHTTP2_CANCEL };
            n += frame(batch + n, NGHTTP2_RST_STREAM, 0, sid, code, 4);
        }
        if (atk_send(a, batch, n) < 0) break;
        sent += BATCH;
        atk_poll(a, 1000000); /* also lets the server run */
    }

    /* afterwards: either it is ending the connection, or it still serves */
    if (!a->closed && !a->goaway) {
        atk_expect(a, sid);
        uint8_t req[9 + sizeof atk_get];
        size_t n = frame(req, NGHTTP2_HEADERS, NGHTTP2_FLAG_END_HEADERS | NGHTTP2_FLAG_END_STREAM, sid, atk_get, sizeof atk_get);
        if (atk_send(a, req, n) == 0) atk_wait(a, 5000000000ll);
    }
    const char *how = NULL;
    if (a->goaway) how = a->goaway_code == NGHTTP2_ENHANCE_YOUR_CALM ? "GOAWAY(ENHANCE_YOUR_CALM)" : "GOAWAY";
    else if (a->closed) how = "closed";
    else if (a->got_hdr) how = "served a normal request";
    size_t after = rss();
    fprintf(stderr, "rapid reset: %d pairs sent, %s, peak %d handlers at once (limit %u), %d handler calls, RSS %zu -> %zu\n",
            sent, how ? how : "NOTHING", atk_peak, MAXSTR, atk_calls, before, after);
    assert(how);
    assert(atk_peak <= (int)MAXSTR);
    assert(after < before + RSS_CAP);
    atk_close(a);

    int r1 = http_stop(&s);
    assert(r1 == 0);
    int r2 = em_scope_close(&dl);
    return r1 ? r1 : r2;
}

int main(void)
{
    assert(em_run(1, main_fn, NULL) == 0);
    puts("http2 rapid reset: handlers and memory bounded, connection cut or still serving");
    return 0;
}
