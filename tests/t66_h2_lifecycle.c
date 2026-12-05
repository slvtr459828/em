/* HTTP/2 connection lifecycle: max_requests_per_conn (GOAWAY naming the last stream served, the running
 * streams finish), a GOAWAY from the peer, RST_STREAM from the peer while the handler runs (respond and
 * read_body return -ECANCELED, nothing leaks: this is an ASan test too), the caller's scope cancel and
 * deadline. h2c, and h2 over TLS with -DHTTP_TLS. */
#include "h2_util.h"

#define MS 1000000ll

static int64_t since(int64_t t0) { return (em_now() - t0) / MS; }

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

/* serve has returned (the client has closed: a lingering close ends with it) */
static void wait_done(int n)
{
    int64_t end = em_now() + 2000 * MS;
    while (atomic_load(&http_done) < n && em_now() < end)
        if (em_sleep_until(em_now() + 10 * MS)) em_yield(); /* a cancelled scope (the owner's own) cannot sleep */
    assert(atomic_load(&http_done) == n);
}

/* accepts one connection, serves it in the scope */
static int one_acceptor(void *arg)
{
    struct hsrv *s = arg;
    int fd = em_accept(s->lfd);
    if (fd < 0) return 0;
    return em_spawn(s->sc, http_conn, (void *)(intptr_t)fd) ? -ENOMEM : 0;
}

static int main_fn(void *arg)
{
    (void)arg;
    em_scope dl, sc;
    struct hsrv s;
    uint16_t port;
    em_scope_open(&dl, em_now() + 30000 * MS);
    int64_t t0;

    /* ---- max_requests_per_conn = 3: four requests at once; the third is the last served, the fourth is
     * refused (the client may retry it elsewhere), the slow first one finishes ---- */
    http_cfg.max_requests_per_conn = 3;
    http_start(&s, &sc, &port);
    h2cl *c = h2_open(port);
    t0 = em_now();
    h2resp *slow = h2_req(c, "GET", "/slow", NULL, 0);
    h2resp *y1 = h2_req(c, "GET", "/y1", NULL, 0);
    h2resp *y2 = h2_req(c, "GET", "/y2", NULL, 0);
    h2resp *y3 = h2_req(c, "GET", "/y3", NULL, 0);
    h2_run(c);
    h2_expect(slow, 200, "slow");
    h2_expect(y1, 200, "GET /y1");
    h2_expect(y2, 200, "GET /y2");
    assert(y3->closed && y3->err == NGHTTP2_REFUSED_STREAM && y3->status == 0);
    assert(since(t0) >= 250); /* the GOAWAY did not end the stream that was running */
    h2_wait_end(c);
    assert(c->goaway && c->goaway_err == 0 && c->goaway_last == 5);
    h2_close(c);
    wait_done(1);
    assert(atomic_load(&http_rc) == 0);
    /* a limit of 1: the answer, the GOAWAY, the end */
    http_cfg.max_requests_per_conn = 1;
    c = h2_open(port); /* the acceptor is still there: the config is read per connection, single worker */
    h2resp *one = h2_req(c, "GET", "/one", NULL, 0);
    h2_run(c);
    h2_expect(one, 200, "GET /one");
    h2_wait_end(c);
    assert(c->goaway && c->goaway_last == 1);
    h2_close(c);
    wait_done(2);
    assert(atomic_load(&http_rc) == 0);
    http_cfg.max_requests_per_conn = 0;

    /* ---- GOAWAY from the peer: the running stream finishes, then serve returns ---- */
    c = h2_open(port);
    t0 = em_now();
    slow = h2_req(c, "GET", "/slow", NULL, 0);
    flush_send(c);
    assert(nghttp2_submit_goaway(c->ses, NGHTTP2_FLAG_NONE, 0, NGHTTP2_NO_ERROR, NULL, 0) == 0);
    h2_run(c);
    h2_expect(slow, 200, "slow");
    assert(since(t0) >= 250);
    h2_wait_end(c); /* the server ends the connection by itself */
    h2_close(c);
    wait_done(3);
    assert(atomic_load(&http_rc) == 0);
    c = h2_open(port); /* with nothing running: at once */
    t0 = em_now();
    assert(nghttp2_submit_goaway(c->ses, NGHTTP2_FLAG_NONE, 0, NGHTTP2_NO_ERROR, NULL, 0) == 0);
    flush_send(c);
    h2_wait_end(c);
    assert(since(t0) < 1000);
    h2_close(c);
    wait_done(4);
    assert(atomic_load(&http_rc) == 0);

    /* ---- RST_STREAM from the peer while the handler runs ---- */
    c = h2_open(port);
    atomic_store(&http_respond_rc, 1);
    h2resp *w = h2_req(c, "GET", "/waitresp", NULL, 0); /* sleeps 150 ms, then answers */
    flush_send(c);
    assert(em_sleep_until(em_now() + 40 * MS) == 0);
    assert(nghttp2_submit_rst_stream(c->ses, NGHTTP2_FLAG_NONE, w->id, NGHTTP2_CANCEL) == 0);
    flush_send(c);
    assert(em_sleep_until(em_now() + 250 * MS) == 0);
    assert(atomic_load(&http_respond_rc) == -ECANCELED);
    /* read_body parked on a body that stops */
    atomic_store(&http_read_rc, 1);
    h2resp *rb = h2_req_ex(c, "POST", "/sum", "0123456789", 10, H2_STALL);
    flush_send(c);
    assert(em_sleep_until(em_now() + 40 * MS) == 0);
    assert(nghttp2_submit_rst_stream(c->ses, NGHTTP2_FLAG_NONE, rb->id, NGHTTP2_CANCEL) == 0);
    flush_send(c);
    assert(em_sleep_until(em_now() + 100 * MS) == 0);
    assert(atomic_load(&http_read_rc) == -ECANCELED);
    /* with part of the body unread in the server's buffer: the connection window gets it back (6 x 256 KiB
     * would stall the connection otherwise) */
    static char junk[200000];
    for (int i = 0; i < 6; i++) {
        h2resp *r = h2_req_ex(c, "POST", "/sum", junk, sizeof junk, H2_STALL);
        flush_send(c);
        assert(em_sleep_until(em_now() + 20 * MS) == 0);
        assert(nghttp2_submit_rst_stream(c->ses, NGHTTP2_FLAG_NONE, r->id, NGHTTP2_CANCEL) == 0);
        flush_send(c);
        assert(em_sleep_until(em_now() + 20 * MS) == 0);
    }
    h2resp *x = h2_req(c, "POST", "/sum", junk, sizeof junk); /* 200000 bytes of window needed again */
    h2_run(c);
    assert(x->closed && !x->err && x->status == 200 && x->blen > 0 && !strncmp(x->body, "n=200000 ", 9));
    h2_close(c);
    wait_done(5);
    assert(atomic_load(&http_rc) == 0);

    /* ---- the caller's scope is cancelled while a stream waits for its body: everything stops, serve says so ---- */
    c = h2_open(port);
    h2_req_ex(c, "POST", "/sum", "0123456789", 10, H2_STALL);
    flush_send(c);
    assert(em_sleep_until(em_now() + 40 * MS) == 0);
    atomic_store(&http_read_rc, 1);
    t0 = em_now();
    em_scope_cancel(&sc);
    wait_done(6);
    assert(atomic_load(&http_rc) == -ECANCELED && atomic_load(&http_read_rc) == -ECANCELED);
    assert(since(t0) < 500);
    h2_close(c);
    (void)http_stop(&s); /* a cancelled scope reports it: nothing to check here */

    /* ... and its deadline passes (a scope of its own around one connection) */
    uint16_t p2;
    struct hsrv s2;
    s2.lfd = listen_local(&p2);
    em_scope sv;
    t0 = em_now();
    em_scope_open(&sv, t0 + 300 * MS);
    s2.sc = &sv;
    assert(em_spawn(&sv, one_acceptor, &s2) == 0);
    c = h2_open(p2);
    h2_req_ex(c, "POST", "/sum", "0123456789", 10, H2_STALL);
    flush_send(c);
    atomic_store(&http_read_rc, 1);
    em_sleep_until(em_now() + 5000 * MS); /* this fiber is in sv too: its own deadline ends the sleep */
    assert(em_scope_close(&sv) == 0);
    assert(since(t0) >= 290 && since(t0) < 1000);
    assert(atomic_load(&http_done) == 7);
    assert(atomic_load(&http_rc) == -ETIMEDOUT && atomic_load(&http_read_rc) == -ECANCELED);
    h2_close(c);
    em_close(s2.lfd);
    return em_scope_close(&dl);
}

int main(void)
{
    assert(em_run(1, main_fn, NULL) == 0);
    puts("http2 lifecycle: max requests, GOAWAY, RST from the peer, scope cancel and deadline");
    return 0;
}
