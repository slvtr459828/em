/* HTTP/2 timeouts: header_timeout_ns (preface + SETTINGS; a header block that stalls), idle_timeout_ns
 * (the connection with nothing running, a read_body wait), send_timeout_ns. Each in h2c and, with
 * -DHTTP_TLS, h2 over TLS. The raw-frame clients are what a conforming client cannot be: one that stops. */
#include "h2_util.h"

#define MS 1000000ll

static int64_t since(int64_t t0) { return (em_now() - t0) / MS; }

static size_t frame(uint8_t *o, uint8_t type, uint8_t flags, uint32_t sid, const void *pl, size_t n)
{
    o[0] = (uint8_t)(n >> 16); o[1] = (uint8_t)(n >> 8); o[2] = (uint8_t)n; o[3] = type; o[4] = flags;
    o[5] = (uint8_t)(sid >> 24); o[6] = (uint8_t)(sid >> 16); o[7] = (uint8_t)(sid >> 8); o[8] = (uint8_t)sid;
    if (n) memcpy(o + 9, pl, n);
    return 9 + n;
}

typedef struct { rd_t *r; uint8_t b[16384]; size_t n; } fr_t;

/* The next frame by `ms` from now: 0 = got it, 1 = the connection ended, -ETIMEDOUT = nothing came. */
static int fr_next(fr_t *f, int64_t ms, uint8_t *type, uint32_t *sid, uint8_t *pl, size_t *pn)
{
    int64_t dl = em_now() + ms * MS;
    for (;;) {
        if (f->n >= 9) {
            size_t len = (size_t)f->b[0] << 16 | (size_t)f->b[1] << 8 | f->b[2];
            if (f->n >= 9 + len) {
                *type = f->b[3];
                *sid = ((uint32_t)f->b[5] << 24 | (uint32_t)f->b[6] << 16 | (uint32_t)f->b[7] << 8 | f->b[8]) & 0x7fffffffu;
                *pn = len < 64 ? len : 64;
                memcpy(pl, f->b + 9, *pn);
                memmove(f->b, f->b + 9 + len, f->n - 9 - len);
                f->n -= 9 + len;
                return 0;
            }
        }
        em_scope s;
        em_scope_open(&s, dl);
        ssize_t k = rd_recv(f->r, f->b + f->n, sizeof f->b - f->n);
        em_scope_close(&s);
        if (k == -ETIMEDOUT) return -ETIMEDOUT;
        if (k <= 0) return 1;
        f->n += (size_t)k;
    }
}

/* Skips frames until one of `type` (on stream sid, or any if sid < 0): 0, 1 = ended first, -ETIMEDOUT. */
static int fr_want(fr_t *f, int64_t ms, uint8_t want, int64_t sid, uint8_t *pl, size_t *pn)
{
    int64_t dl = em_now() + ms * MS;
    for (;;) {
        uint8_t t;
        uint32_t id;
        int r = fr_next(f, (dl - em_now()) / MS + 1, &t, &id, pl, pn);
        if (r) return r;
        if (t == want && (sid < 0 || (uint32_t)sid == id)) return 0;
    }
}

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

static const char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
static const uint8_t hpack[] = { 0x82, 0x86, 0x84, 0x41, 0x01, 'x' }; /* GET http / authority x */

/* the client's side of the start: preface (and SETTINGS) */
static void start(fr_t *f, uint16_t port, int settings)
{
    f->r = h2_connect(port);
    f->n = 0;
    uint8_t out[sizeof preface + 9];
    size_t n = sizeof preface - 1;
    memcpy(out, preface, n);
    if (settings) n += frame(out + n, 4, 0, 0, NULL, 0);
    assert(rd_send(f->r, out, n) == 0);
}

/* nothing but the server's GOAWAY(NO_ERROR) and then the end, `lo`..`hi` ms from t0 */
static void expect_goaway_end(fr_t *f, int64_t t0, int64_t lo, int64_t hi)
{
    uint8_t pl[64];
    size_t pn;
    assert(fr_want(f, hi, 7, -1, pl, &pn) == 0);
    assert(pn >= 8 && be32(pl + 4) == 0); /* NO_ERROR */
    assert(since(t0) >= lo);
    uint8_t t;
    uint32_t id;
    while (1) { /* what follows is the end */
        int r = fr_next(f, 2000, &t, &id, pl, &pn);
        assert(r != -ETIMEDOUT);
        if (r) break;
    }
}

/* receives into the client until the connection ends */
static void h2_wait_end(h2cl *c)
{
    for (;;) {
        char buf[4096];
        ssize_t n = rd_recv(c->r, buf, sizeof buf);
        if (n <= 0) return;
        assert(nghttp2_session_mem_recv(c->ses, (uint8_t *)buf, (size_t)n) == n);
    }
}

static void flush_send(h2cl *c)
{
    for (;;) {
        const uint8_t *d;
        ssize_t n = nghttp2_session_mem_send(c->ses, &d);
        assert(n >= 0);
        if (!n) return;
        assert(rd_send(c->r, d, (size_t)n) == 0);
    }
}

static int main_fn(void *arg)
{
    (void)arg;
    em_scope dl, sc;
    struct hsrv s;
    uint16_t port;
    em_scope_open(&dl, em_now() + 30000 * MS);
    fr_t *f = calloc(1, sizeof *f);
    int64_t t0;
    uint8_t pl[64];
    size_t pn;

    /* ---- header_timeout_ns: from the start to preface + SETTINGS ---- */
    http_cfg.header_timeout_ns = 100 * MS;
    http_cfg.idle_timeout_ns = 10000 * MS;
    http_start(&s, &sc, &port);
    t0 = em_now();
    start(f, port, 0); /* the preface, and never the SETTINGS */
    expect_goaway_end(f, t0, 90, 2000);
    rd_close(f->r);

    /* the clock stops at the peer's SETTINGS: a client that is slow afterwards is not cut by it */
    h2cl *c = h2_open(port);
    assert(em_sleep_until(em_now() + 250 * MS) == 0);
    h2resp *x = h2_req(c, "GET", "/x", NULL, 0);
    h2_run(c);
    h2_expect(x, 200, "GET /x");
    assert(!c->goaway);
    h2_close(c);

    /* a header block that stalls: its stream is reset after header_timeout (the block cannot be dropped, the
     * peer gets one more to finish it), then the connection goes */
    atomic_store(&handler_calls, 0);
    for (int finish = 0; finish < 2; finish++) {
        start(f, port, 1);
        uint8_t out[9 + sizeof hpack];
        frame(out, 1, 0, 1, hpack, sizeof hpack); /* HEADERS, stream 1, no END_HEADERS */
        assert(rd_send(f->r, out, 9 + sizeof hpack) == 0);
        t0 = em_now();
        assert(fr_want(f, 2000, 3, 1, pl, &pn) == 0); /* RST_STREAM on stream 1 */
        assert(pn == 4 && be32(pl) == NGHTTP2_CANCEL && since(t0) >= 90);
        if (!finish) { /* the peer never finishes: GOAWAY one header_timeout after the reset */
            expect_goaway_end(f, t0, 190, 2000);
        } else { /* it finishes late, then asks again: the decoder state is intact, the request is served */
            uint8_t o2[9 + 9 + sizeof hpack];
            size_t n = frame(o2, 9, 0x4, 1, NULL, 0); /* CONTINUATION, END_HEADERS */
            n += frame(o2 + n, 1, 0x5, 3, hpack, sizeof hpack); /* HEADERS, stream 3, END_STREAM | END_HEADERS */
            assert(rd_send(f->r, o2, n) == 0);
            assert(fr_want(f, 2000, 1, 3, pl, &pn) == 0 && pn > 0 && pl[0] == 0x88); /* :status 200 */
            assert(fr_want(f, 2000, 0, 3, pl, &pn) == 0);                           /* its DATA */
            /* and no clock runs any more: nothing comes for 300 ms */
            uint8_t t;
            uint32_t id;
            assert(fr_next(f, 300, &t, &id, pl, &pn) == -ETIMEDOUT);
        }
        rd_close(f->r);
    }
    assert(atomic_load(&handler_calls) == 1); /* only the request that was whole */
    assert(http_stop(&s) == 0);

    /* ---- idle_timeout_ns ---- */
    http_cfg.header_timeout_ns = 10000 * MS;
    http_cfg.idle_timeout_ns = 100 * MS;
    http_start(&s, &sc, &port);
    c = h2_open(port);
    x = h2_req(c, "GET", "/x", NULL, 0);
    h2_run(c);
    h2_expect(x, 200, "GET /x");
    t0 = em_now(); /* nothing running, nothing coming */
    h2_wait_end(c);
    assert(c->goaway && c->goaway_err == 0 && c->goaway_last == 1);
    assert(since(t0) >= 90 && since(t0) < 2000);
    h2_close(c);

    /* a stream that runs longer than idle_timeout is not idle: its response arrives, and the connection goes
     * idle_timeout after it */
    c = h2_open(port);
    h2resp *slow = h2_req(c, "GET", "/slow", NULL, 0); /* 300 ms */
    h2_run(c);
    h2_expect(slow, 200, "slow");
    assert(!c->goaway);
    t0 = em_now();
    h2_wait_end(c);
    assert(c->goaway && since(t0) >= 90 && since(t0) < 2000);
    h2_close(c);

    /* read_body: a wait with no byte for idle_timeout ends -ETIMEDOUT and resets the stream; the
     * connection is fine. The wait is per read_body, not per body: a slow but steady one passes. */
    c = h2_open(port);
    atomic_store(&http_read_rc, 0);
    t0 = em_now();
    h2resp *st = h2_req_ex(c, "POST", "/sum", "0123456789", 10, H2_STALL);
    h2_run(c);
    assert(st->closed && st->err == NGHTTP2_CANCEL && st->status == 0);
    assert(atomic_load(&http_read_rc) == -ETIMEDOUT && since(t0) >= 90 && since(t0) < 2000);
    x = h2_req(c, "GET", "/x", NULL, 0);
    h2_run(c);
    h2_expect(x, 200, "GET /x");
    static char steady[] = "abcdef";
    h2resp *sd = h2_req_ex(c, "POST", "/sum", steady, 0, H2_STALL);
    for (int i = 0; i < 6; i++) { /* 240 ms in all, no gap near 100 ms */
        flush_send(c);
        assert(em_sleep_until(em_now() + 40 * MS) == 0);
        h2_more_body(c, sd, 1);
    }
    h2_end_body(c, sd);
    h2_run(c);
    char w[64];
    snprintf(w, sizeof w, "n=6 sum=%u", ({ uint32_t sm = 0; for (int i = 0; i < 6; i++) sm = sm * 131 + (unsigned char)steady[i]; sm; }));
    h2_expect(sd, 200, w);
    h2_close(c);
    assert(http_stop(&s) == 0);

    /* ---- send_timeout_ns: a client that takes no byte of a big response (its window is huge, its socket
     * buffer tiny): serve returns -ETIMEDOUT, which is the connection ending, not the stream waiting ---- */
    http_cfg.idle_timeout_ns = 10000 * MS;
    http_cfg.send_timeout_ns = 100 * MS;
    atomic_store(&http_done, 0);
    http_start(&s, &sc, &port);
    nghttp2_settings_entry big = { NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE, 1 << 30 };
    c = h2_open_ex(port, &big, 1, 4096);
    assert(nghttp2_submit_window_update(c->ses, NGHTTP2_FLAG_NONE, 0, 1 << 30) == 0);
    h2_req(c, "GET", "/huge", NULL, 0);
    flush_send(c);
    for (int i = 0; i < 100 && !atomic_load(&http_done); i++) assert(em_sleep_until(em_now() + 20 * MS) == 0);
    assert(atomic_load(&http_done) == 1 && atomic_load(&http_rc) == -ETIMEDOUT);
    h2_close(c);
    int r1 = http_stop(&s);
    assert(r1 == 0);
    free(f);
    int r2 = em_scope_close(&dl);
    return r1 ? r1 : r2;
}

int main(void)
{
    assert(em_run(1, main_fn, NULL) == 0);
    puts("http2 timeout: preface and header block, idle, read_body wait, send");
    return 0;
}
