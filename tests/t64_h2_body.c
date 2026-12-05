/* HTTP/2 request bodies and flow control: a body bigger than the stream window is read in full, what the
 * server buffers stays within the window, a small-window client still gets a big response, Content-Length
 * over max_body_bytes is 413 before the handler, DATA over it is -EMSGSIZE, and a body nobody reads is
 * discarded (RST_STREAM NO_ERROR) without closing the window for the next request on the connection. */
#include "h2_util.h"

#define MS        1000000ll
#define STREAM_WIN (256u << 10) /* src/http2.c */

static uint32_t sum_of(const char *b, size_t n)
{
    uint32_t s = 0;
    for (size_t i = 0; i < n; i++) s = s * 131 + (unsigned char)b[i];
    return s;
}

static void expect_sum(const h2resp *p, const char *body, size_t n)
{
    char w[64];
    snprintf(w, sizeof w, "n=%zu sum=%u", n, sum_of(body, n));
    h2_expect(p, 200, w);
}

/* Sends what nghttp2 has and receives until nothing arrives for `ms`. */
static void settle(h2cl *c, int64_t ms)
{
    for (;;) {
        for (;;) {
            const uint8_t *d;
            ssize_t n = nghttp2_session_mem_send(c->ses, &d);
            assert(n >= 0);
            if (!n) break;
            assert(rd_send(c->r, d, (size_t)n) == 0);
        }
        em_scope s;
        em_scope_open(&s, em_now() + ms * MS);
        char buf[16384];
        ssize_t n = rd_recv(c->r, buf, sizeof buf);
        em_scope_close(&s);
        if (n == -ETIMEDOUT) return;
        assert(n > 0);
        assert(nghttp2_session_mem_recv(c->ses, (uint8_t *)buf, (size_t)n) == n);
    }
}

#define BIG 700000u /* more than the stream window (256 KiB), less than the default max_body_bytes */

static int main_fn(void *arg)
{
    (void)arg;
    em_scope dl, sc;
    struct hsrv s;
    uint16_t port;
    em_scope_open(&dl, em_now() + 30000 * MS);
    char *body = malloc(1u << 20);
    for (size_t i = 0; i < 1u << 20; i++) body[i] = (char)body_byte(i);

    http_start(&s, &sc, &port);
    h2cl *c = h2_open(port);

    /* a body bigger than the window, read in full; and 4 of them at once, which together are more than the
     * connection window: they share it, the handlers' reads reopen it */
    h2resp *a = h2_req(c, "POST", "/sum", body, BIG);
    h2_run(c);
    expect_sum(a, body, BIG);
    h2resp *q[4];
    for (int i = 0; i < 4; i++) q[i] = h2_req(c, "POST", "/sum", body + i * 1000, 400000);
    h2resp *g = h2_req(c, "GET", "/4k", NULL, 0); /* a stream without a body beside them */
    h2_run(c);
    for (int i = 0; i < 4; i++) expect_sum(q[i], body + i * 1000, 400000);
    h2_expect(g, 200, k4_body);
    /* sizes around the buffer's growth steps, and an empty body */
    static const size_t sizes[] = { 0, 1, 16383, 16384, 16385, 65536, STREAM_WIN - 1, STREAM_WIN, STREAM_WIN + 1 };
    for (size_t i = 0; i < sizeof sizes / sizeof *sizes; i++) {
        h2resp *p = h2_req(c, "POST", "/sum", body, sizes[i]);
        h2_run(c);
        expect_sum(p, body, sizes[i]);
    }
    /* the handler sees Content-Length, or -1 when the request has none */
    h2resp *c1 = h2_req(c, "POST", "/cl", body, 5);
    h2resp *c2 = h2_req_ex(c, "POST", "/cl", body, 5, H2_NOCL);
    h2resp *c3 = h2_req(c, "GET", "/cl", NULL, 0);
    h2_run(c);
    h2_expect(c1, 200, "cl=5");
    h2_expect(c2, 200, "cl=-1");
    h2_expect(c3, 200, "cl=0");

    /* the server buffers at most the stream window while its handler is not reading: the client can send
     * no more than that before the handler starts (it sleeps 200 ms) */
    h2resp *hold = h2_req(c, "POST", "/slowsum", body, BIG);
    settle(c, 100);
    assert(!hold->closed && hold->req_off == STREAM_WIN);
    h2_run(c);
    expect_sum(hold, body, BIG);
    h2_close(c);

    /* a client with a small window gets a big response, in pieces */
    nghttp2_settings_entry small = { NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE, 1000 };
    c = h2_open_ex(port, &small, 1, 0);
    h2resp *big = h2_req(c, "GET", "/big", NULL, 0);
    h2resp *k4 = h2_req(c, "GET", "/4k", NULL, 0);
    h2_run(c);
    h2_expect(big, 200, big_body);
    h2_expect(k4, 200, k4_body);
    h2_close(c);
    assert(http_stop(&s) == 0);

    /* limits: Content-Length over max_body_bytes is 413 before the handler, every time, and the
     * connection window survives the dropped bodies (6 x 256 KiB > its 1 MiB) */
    http_cfg.max_body_bytes = 800000;
    atomic_store(&handler_calls, 0);
    http_start(&s, &sc, &port);
    c = h2_open(port);
    for (int i = 0; i < 6; i++) {
        h2resp *p = h2_req(c, "POST", "/sum", body, 900000);
        h2_run(c);
        assert(p->closed && !p->err && p->status == 413 && p->clen == 0 && p->blen == 0);
        assert(p->req_off <= STREAM_WIN); /* the window held it back, and the RST stopped it */
    }
    assert(atomic_load(&handler_calls) == 0);
    h2resp *ok = h2_req(c, "POST", "/sum", body, 800000); /* exactly the limit passes */
    h2_run(c);
    expect_sum(ok, body, 800000);

    /* DATA over the limit without a Content-Length: read_body gets -EMSGSIZE (after the bytes within it) */
    atomic_store(&http_read_rc, 0);
    h2resp *ov = h2_req_ex(c, "POST", "/sum", body, 900000, H2_NOCL);
    h2_run(c);
    assert(ov->closed && !ov->err && ov->status == 200 && !strncmp(ov->body, "err=-90 after ", 14));
    assert(atomic_load(&http_read_rc) == -EMSGSIZE);
    /* the handler that gives up unanswered: 413, as h1 */
    h2resp *ov2 = h2_req_ex(c, "POST", "/rdfail", body, 900000, H2_NOCL);
    h2_run(c);
    assert(ov2->closed && !ov2->err && ov2->status == 413);
    assert(atomic_load(&http_read_rc) == -EMSGSIZE);

    /* a handler that answers without reading: the answer arrives, the upload is cut, the window is intact */
    for (int i = 0; i < 6; i++) {
        h2resp *nr = h2_req(c, "POST", "/noread", body, 700000);
        h2_run(c);
        h2_expect(nr, 200, "noread");
        assert(nr->req_off < nr->req_len);
    }
    h2resp *after = h2_req(c, "POST", "/sum", body, 500000);
    h2_run(c);
    expect_sum(after, body, 500000);
    h2_close(c);
    int r1 = http_stop(&s);
    assert(r1 == 0);
    free(body);
    int r2 = em_scope_close(&dl);
    return r1 ? r1 : r2;
}

int main(void)
{
    assert(em_run(1, main_fn, NULL) == 0);
    puts("http2 body: flow control, window-bounded buffer, 413, -EMSGSIZE, unread body discarded");
    return 0;
}
