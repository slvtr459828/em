#ifndef EM_TEST_H2_ATTACK_H
#define EM_TEST_H2_ATTACK_H
/* Raw-byte HTTP/2 attacker for t70..t72 (same idea as t63: a conforming client cannot produce these
 * frames, so the client is bytes). Over h2c, or over TLS with -DHTTP_TLS (ALPN h2). Server side: the
 * test's own acceptor with a handler that gauges itself (calls, how many run at once, whether it was
 * ever handed a request over the configured header limits) and can hold a slot for atk_hold_ns.
 * Client and server share one process and one worker, so RSS is measured for both together. */
#include <unistd.h>
#include "h2_util.h"

/* helpers of this file that one test or another does not call */
#pragma GCC diagnostic ignored "-Wunused-function"
/* http_util.h's http_start (atk_start is its twin) is defined above this line, out of the pragma's reach */
static void (*const atk_http_start)(struct hsrv *, em_scope *, uint16_t *) __attribute__((unused)) = http_start;

/* ASan's quarantine keeps freed blocks (and their pages) for a while: with a 256 MiB default an RSS
 * ceiling would measure the quarantine, not the server. */
#ifdef __SANITIZE_ADDRESS__
const char *__asan_default_options(void) { return "quarantine_size_mb=1"; }
#endif

static size_t rss(void)
{
    long pages = 0;
    FILE *f = fopen("/proc/self/statm", "r");
    assert(f && fscanf(f, "%*s %ld", &pages) == 1);
    fclose(f);
    return (size_t)pages * (size_t)sysconf(_SC_PAGESIZE);
}

static const char atk_preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";

static size_t frame(uint8_t *o, uint8_t type, uint8_t flags, uint32_t sid, const void *pl, size_t n)
{
    o[0] = (uint8_t)(n >> 16); o[1] = (uint8_t)(n >> 8); o[2] = (uint8_t)n; o[3] = type; o[4] = flags;
    o[5] = (uint8_t)(sid >> 24); o[6] = (uint8_t)(sid >> 16); o[7] = (uint8_t)(sid >> 8); o[8] = (uint8_t)sid;
    if (n) memcpy(o + 9, pl, n);
    return 9 + n;
}

/* HPACK: :method GET, :scheme http, :path /, :authority x */
static const uint8_t atk_get[] = { 0x82, 0x86, 0x84, 0x41, 0x01, 'x' };

/* ---- server: handler with a gauge ---- */

static int atk_calls, atk_live, atk_peak, atk_over; /* one worker: plain ints */
static int64_t atk_hold_ns;                         /* a handler sleeps this long before it answers */

static int atk_handler(em_http_conn *c, const em_http_req *r, void *arg)
{
    (void)arg;
    static const em_http_header ct = { "Content-Type", 12, "text/plain", 10 };
    atk_calls++;
    size_t bytes = r->method_len + r->path_len;
    for (size_t i = 0; i < r->nheaders; i++) bytes += r->headers[i].name_len + r->headers[i].value_len;
    if ((http_cfg.max_header_bytes && bytes > http_cfg.max_header_bytes) ||
        (http_cfg.max_headers && r->nheaders > http_cfg.max_headers))
        atk_over++;
    if (++atk_live > atk_peak) atk_peak = atk_live;
    if (atk_hold_ns) em_sleep_until(em_now() + atk_hold_ns); /* an RST does not wake this: a slow handler is the attack */
    atk_live--;
    return em_http_respond(c, 200, &ct, 1, "ok", 2); /* -ECANCELED if the stream was reset meanwhile */
}

static int atk_conn(void *arg)
{
    int fd = (int)(intptr_t)arg;
    em_tls *t = NULL;
#ifdef HTTP_TLS
    if (em_tls_accept(&t, http_sctx, fd) < 0) { em_close(fd); return 0; }
#endif
    em_http_serve(fd, t, &http_cfg, atk_handler, NULL);
#ifdef HTTP_TLS
    em_tls_shutdown(t);
    em_tls_free(t);
#endif
    em_close(fd);
    return 0;
}

static int atk_acceptor(void *arg)
{
    struct hsrv *s = arg;
    for (;;) {
        int fd = em_accept(s->lfd);
        if (fd == -ECANCELED) return 0;
        if (fd < 0) return fd;
        if (em_spawn(s->sc, atk_conn, (void *)(intptr_t)fd) != 0) return -ENOMEM;
    }
}

/* Like http_start, with atk_handler. Stop it with http_stop after the client is closed. */
static void atk_start(struct hsrv *s, em_scope *sc, uint16_t *port)
{
#ifdef HTTP_TLS
    pthread_once(&http_once, http_tls_init);
#endif
    atk_calls = atk_live = atk_peak = atk_over = 0;
    em_scope_open(sc, 0);
    s->sc = sc;
    s->lfd = listen_local(port);
    assert(em_spawn(sc, atk_acceptor, s) == 0);
}

/* ---- client: send bytes, watch what the server says ---- */

typedef struct {
    rd_t    *r;
    int      closed;            /* the server ended the connection (or reset it) */
    int      goaway;            /* GOAWAY seen */
    uint32_t goaway_code;
    uint32_t want;              /* stream id atk_poll looks for */
    int      got_hdr, got_rst;  /* HEADERS / RST_STREAM seen on `want` */
    size_t   n_hdr, n_rst, n_set_ack, n_ping_ack, n_frames;
    size_t   alen;
    uint8_t  acc[1 << 16];
} atk_t;

static atk_t *atk_open(uint16_t port)
{
    atk_t *a = calloc(1, sizeof *a);
    a->r = h2_connect(port);
    uint8_t out[sizeof atk_preface + 9];
    size_t n = sizeof atk_preface - 1;
    memcpy(out, atk_preface, n);
    n += frame(out + n, NGHTTP2_SETTINGS, 0, 0, NULL, 0);
    assert(rd_send(a->r, out, n) == 0);
    return a;
}

static void atk_close(atk_t *a) { rd_close(a->r); free(a); }

/* One receive, waiting at most `ns` (the server runs on our worker while we wait), then every whole
 * frame in the buffer is accounted for. The server's SETTINGS are not acked: its own limits must
 * hold without the peer's cooperation. */
static void atk_poll(atk_t *a, int64_t ns)
{
    if (a->closed) return;
    em_scope s;
    em_scope_open(&s, em_now() + ns);
    ssize_t n = rd_recv(a->r, a->acc + a->alen, sizeof a->acc - a->alen);
    em_scope_close(&s);
    if (n == -ETIMEDOUT) return;
    if (n <= 0) { a->closed = 1; return; }
    a->alen += (size_t)n;
    size_t p = 0;
    while (a->alen - p >= 9) {
        const uint8_t *f = a->acc + p;
        size_t len = (size_t)f[0] << 16 | (size_t)f[1] << 8 | f[2];
        assert(len + 9 <= sizeof a->acc); /* the server never sends a frame this big in these tests */
        if (a->alen - p < 9 + len) break;
        uint32_t sid = (uint32_t)(f[5] & 0x7f) << 24 | (uint32_t)f[6] << 16 | (uint32_t)f[7] << 8 | f[8];
        a->n_frames++;
        switch (f[3]) {
        case NGHTTP2_HEADERS: a->n_hdr++; if (sid == a->want) a->got_hdr = 1; break;
        case NGHTTP2_RST_STREAM: a->n_rst++; if (sid == a->want) a->got_rst = 1; break;
        case NGHTTP2_SETTINGS: if (f[4] & NGHTTP2_FLAG_ACK) a->n_set_ack++; break;
        case NGHTTP2_PING: if (f[4] & NGHTTP2_FLAG_ACK) a->n_ping_ack++; break;
        case NGHTTP2_GOAWAY:
            a->goaway = 1;
            if (len >= 8) a->goaway_code = (uint32_t)f[9 + 4] << 24 | (uint32_t)f[9 + 5] << 16 | (uint32_t)f[9 + 6] << 8 | f[9 + 7];
            break;
        }
        p += 9 + len;
    }
    memmove(a->acc, a->acc + p, a->alen - p);
    a->alen -= p;
}

/* A send failure is the server's end of the connection. */
static int atk_send(atk_t *a, const void *b, size_t n)
{
    if (a->closed) return -1;
    if (rd_send(a->r, b, n) < 0) { a->closed = 1; return -1; }
    return 0;
}

/* Call before sending the request on stream `sid`: later frames on it are noted in got_hdr / got_rst. */
static void atk_expect(atk_t *a, uint32_t sid) { a->want = sid; a->got_hdr = a->got_rst = 0; }

/* Polls until the server reacts to the stream of atk_expect (HEADERS or RST_STREAM on it) or ends the
 * connection (GOAWAY or close), or `ns` pass. 0 = nothing happened. */
static int atk_wait(atk_t *a, int64_t ns)
{
    int64_t end = em_now() + ns;
    while (em_now() < end) {
        if (a->got_hdr || a->got_rst || a->goaway || a->closed) return 1;
        atk_poll(a, 5000000);
    }
    return a->got_hdr || a->got_rst || a->goaway || a->closed;
}
#endif
