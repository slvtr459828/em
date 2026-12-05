/* HTTP/2 server (libem_http2.a): nghttp2 does framing, HPACK, flow control and stream state; em does
 * the I/O. See plans/http2.md. em_http_serve calls em_http2_serve (weak, http.c) when the connection
 * speaks h2: TLS with ALPN "h2", or the h2c client preface on a plain one.
 *
 * Three kinds of fiber per connection, all in one scope and all on one worker (nghttp2 is never
 * entered from two fibers at once: none of them parks inside a call):
 *   reader  recv, nghttp2_session_mem_recv. The callbacks only fill in stream state and spawn.
 *   writer  parks until there is output, drains nghttp2_session_mem_send into one buffer, sends.
 *   stream  one per request, runs the user's handler. em_http_respond hands the response to nghttp2,
 *           wakes the writer and parks until the stream closes (done, or reset).
 * The reader is a child fiber (not the caller's) so that the writer can end it: a scope owner is
 * not interrupted by its own scope's cancel. nghttp2 >= 1.57 only has the non-"2" mem_recv/mem_send,
 * which newer versions keep.
 *
 * Request body: a DATA payload is copied once into the stream's buffer (allocated at the first DATA,
 * so a GET never has one) and nghttp2 is told it was consumed (nghttp2_session_consume, option
 * no_auto_window_update) only when the handler copies it out, so what is buffered never exceeds
 * the windows below. Timeouts all hang on the reader's one recv deadline: it is the earliest of the
 * connection's (preface + SETTINGS, header block, idle) and of the streams waiting in read_body. */
#include <errno.h>
#include <nghttp2/nghttp2.h>
#include <stdlib.h>
#include <string.h>
#include "em.h"
#include "http_priv.h"

#if NGHTTP2_VERSION_NUM < 0x013900
#error "libem_http2 needs nghttp2 >= 1.57 (Rapid Reset, CVE-2023-44487)"
#endif

#define RBUF        16384u
#define WBUF        32768u
#define DEF_HCAP    8192u
#define DEF_HDRS    64u
#define DEF_STREAMS 100u
#define DEF_SEND    60000000000ll
#define MAX_RESP_HDRS 64  /* user headers in one response */
#define LC_BYTES    1024  /* their lower-cased names (h2 names are lower case) */
#define DATE_VAL    29u   /* "Thu, 12 Nov 2026 12:00:00 GMT" */
/* CONTINUATION frames in one header block (CVE-2024-27983/28182: nghttp2 < 1.62 does not count them,
 * and a distro may or may not have backported the fix). A block of max_header_bytes needs one. */
#define MAX_CONT    16u
/* Flow control windows (RFC 9113 6.9). A stream may have STREAM_WIN bytes of request body in flight: at
 * 100 Mbit/s that is the bandwidth-delay product of 20 ms, and the 64 KiB default would cap one upload at
 * 5 Mbit/s over a 100 ms path. The connection window is what bounds memory: a connection holds at most
 * CONN_WIN bytes of unread request body in all its streams together (<= 1 MiB however many streams,
 * the buffers grow with what arrives and are freed when the stream ends), and one stream that never
 * reads can hold at most STREAM_WIN of it. */
#define STREAM_WIN  (256u << 10)
#define CONN_WIN    (1u << 20)
#define RB_MIN      16384u     /* first size of a stream's body buffer */
#define DEF_BODY    (1ull << 20)
#define DEF_HDR_TO  30000000000ll
#define DEF_IDLE    60000000000ll
/* Finished streams a connection keeps for reuse: an h2s is max_header_bytes + max_headers entries, too big
 * for malloc's thread cache, so malloc/free of one per request cost more than the rest of the callbacks. */
#define KEEP_STREAMS 16u

struct h2c;
typedef struct h2s {
    int     h2;                 /* 1: what http.c tests in an em_http_conn */
    uint8_t closed;             /* nghttp2 closed the stream: it no longer points here */
    uint8_t done;               /* no fiber points here (none yet, or it returned) */
    uint8_t responded, dead, head;
    uint8_t rend;               /* the request is complete: END_STREAM seen */
    uint8_t rst;                /* we submitted RST_STREAM */
    uint8_t rto;                /* read_body wait ended by our idle timeout */
    uint8_t has_cl;
    uint32_t err;               /* RST/close error code */
    int32_t id;
    struct h2c *c;
    struct h2s *prev, *next;
    em_fiber *waiter;           /* the handler, parked in respond */
    const char *body;           /* the response body: nghttp2 copies from it while it sends */
    size_t  blen, boff;
    char   *rb;                 /* request body received and not read: rb[roff, rlen) */
    size_t  rcap, roff, rlen;
    uint64_t rcv, cl;           /* body bytes received; Content-Length */
    int     rerr;               /* -EMSGSIZE: the body went over max_body_bytes */
    int64_t rdl;                /* read_body is waiting: its idle deadline (0 = none) */
    size_t  nh, hn;             /* request headers so far, bytes used in hb */
    em_http_req req;
    em_http_header *hv;         /* max_headers entries, then hb: one malloc with the struct */
    char   *hb;                 /* max_header_bytes: method, path, header names and values */
} h2s;

struct h2c {
    int     fd;
    em_tls *tls;
    int64_t send_ns;            /* 0 = none */
    nghttp2_session *ses;
    em_http_handler h;
    void   *arg;
    em_scope *sc;
    em_fiber *wf;               /* writer, while parked */
    h2s    *streams;            /* every stream still pointed to by nghttp2 or by a fiber */
    h2s    *cur;                /* the request whose header block is being received (on_header: no map lookup) */
    h2s    *spare;              /* released streams, linked by next, at most KEEP_STREAMS */
    h2s    *hst;                /* the request whose header block is incomplete */
    unsigned nstreams, nspare, maxstreams, cont, running, nreq, maxreq, nwait;
    uint64_t maxbody;
    int64_t hto, idle_ns;       /* 0 = none */
    int64_t boot_dl, hdl, last; /* preface + SETTINGS due; header block due (0 = none); last sign of life */
    int     ready, hpend;       /* the peer's SETTINGS is in; a header block is incomplete */
    int     hard;               /* the connection ends now: the writer sends what is queued and stops */
    size_t  maxh, hcap;
    const void *pre;            /* bytes the h1 side already read */
    size_t  prelen;
    int     ret;                /* what serve returns */
    int     closing;            /* the connection is ending: later errors are consequences */
    int     lng;                /* it ends on our decision, not the peer's: it may still be sending */
    char    buf[];              /* RBUF read, then WBUF write */
};

static void wake_writer(struct h2c *c)
{
    if (c->wf) em_unpark(c->wf);
}

static void fail(struct h2c *c, int e)
{
    if (!c->closing && !c->ret) c->ret = e;
}

/* Reader or writer is done: end the connection (the other fiber and every stream fiber are cancelled). */
static void end(struct h2c *c)
{
    c->closing = 1;
    em_scope_cancel(c->sc);
}

static void release(h2s *st)
{
    struct h2c *c = st->c;
    if (st->prev) st->prev->next = st->next; else c->streams = st->next;
    if (st->next) st->next->prev = st->prev;
    c->nstreams--;
    if (c->cur == st) c->cur = NULL;
    if (c->hst == st) c->hst = NULL;
    free(st->rb);
    st->rb = NULL;
    if (c->nspare < KEEP_STREAMS) {
        st->next = c->spare;
        c->spare = st;
        c->nspare++;
    } else free(st);
}

/* ---- nghttp2 callbacks: never park ---- */

static h2s *stream_of(nghttp2_session *ses, int32_t id)
{
    return nghttp2_session_get_stream_user_data(ses, id);
}

static int is_request(const nghttp2_frame *f)
{
    return f->hd.type == NGHTTP2_HEADERS && f->headers.cat == NGHTTP2_HCAT_REQUEST;
}

static int on_begin_frame(nghttp2_session *ses, const nghttp2_frame_hd *hd, void *ud)
{
    (void)ses;
    struct h2c *c = ud;
    if (hd->type != NGHTTP2_CONTINUATION) {
        c->cont = 0;
        c->hpend = 0; /* a header block is contiguous: another frame means it ended (a HEADERS sets it again) */
    } else {
        if (++c->cont > MAX_CONT) return NGHTTP2_ERR_CALLBACK_FAILURE; /* fatal: serve closes */
        /* on_frame_recv does not come for a block whose stream we reset meanwhile */
        if (hd->flags & NGHTTP2_FLAG_END_HEADERS) c->hpend = 0;
    }
    return 0;
}

static int on_begin_headers(nghttp2_session *ses, const nghttp2_frame *f, void *ud)
{
    struct h2c *c = ud;
    c->hpend = 1;
    if (!is_request(f)) return 0;
    if (c->nstreams >= c->maxstreams || (c->maxreq && c->nreq >= c->maxreq)) {
        /* nghttp2 enforces the first too, but only once the peer acked our SETTINGS; the second: the GOAWAY
         * for max_requests_per_conn names the last stream served, this one is past it */
        nghttp2_submit_rst_stream(ses, NGHTTP2_FLAG_NONE, f->hd.stream_id, NGHTTP2_REFUSED_STREAM);
        return 0;
    }
    h2s *st = c->spare;
    if (st) {
        c->spare = st->next;
        c->nspare--;
    } else if (!(st = malloc(sizeof *st + c->maxh * sizeof *st->hv + c->hcap))) {
        return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
    }
    *st = (h2s){ .h2 = 1, .done = 1, .id = f->hd.stream_id, .c = c, .next = c->streams };
    st->hv = (em_http_header *)(st + 1);
    st->hb = (char *)(st->hv + c->maxh);
    if (c->streams) c->streams->prev = st;
    c->streams = st;
    c->nstreams++;
    nghttp2_session_set_stream_user_data(ses, st->id, st);
    c->cur = c->hst = st;
    if (c->maxreq && ++c->nreq == c->maxreq) /* the last one: GOAWAY names it, the running streams finish */
        nghttp2_submit_goaway(ses, NGHTTP2_FLAG_NONE, st->id, NGHTTP2_NO_ERROR, NULL, 0);
    return 0;
}

static int on_header(nghttp2_session *ses, const nghttp2_frame *f, const uint8_t *name, size_t nl,
                     const uint8_t *val, size_t vl, uint8_t flags, void *ud)
{
    (void)flags; (void)ses;
    if (!is_request(f)) return 0;
    struct h2c *c = ud;
    h2s *st = c->cur; /* a request's header block is contiguous, and on_begin_headers set cur for it */
    if (!st || st->id != f->hd.stream_id) return 0; /* refused */
    const char *k = (const char *)name;
    if (nl == 14 && !memcmp(k, "content-length", 14)) { /* nghttp2 checked it, and that it matches the DATA total */
        uint64_t v = 0;
        for (size_t i = 0; i < vl; i++) {
            unsigned d = val[i] - '0';
            if (d > 9) return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
            if (v < (1ull << 56)) v = v * 10 + d; /* saturates, still over any max_body_bytes */
        }
        st->cl = v;
        st->has_cl = 1;
    }
    size_t room = c->hcap - st->hn;
    if (vl > room || (name[0] != ':' && nl > room - vl)) return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE; /* RST_STREAM */
    char *v = st->hb + st->hn;
    if (name[0] == ':') {
        if (nl == 7 && !memcmp(k, ":method", 7)) { st->req.method = v; st->req.method_len = vl; }
        else if (nl == 5 && !memcmp(k, ":path", 5)) { st->req.path = v; st->req.path_len = vl; }
        else if (nl == 10 && !memcmp(k, ":authority", 10)) { k = "host"; nl = 4; } /* so an h1 handler finds it */
        else return 0; /* :scheme */
    } else {
        memcpy(v, k, nl);
        k = v;
        v += nl;
        st->hn += nl;
    }
    memcpy(v, val, vl);
    st->hn += vl;
    if (k != (const char *)name) { /* a header, not :method / :path */
        if (st->nh == c->maxh) return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
        st->hv[st->nh++] = (em_http_header){ k, nl, v, vl };
    }
    return 0;
}

#define NV_STATIC(n, v) { (uint8_t *)(n), (uint8_t *)(v), sizeof n - 1, sizeof v - 1, \
                          NGHTTP2_NV_FLAG_NO_COPY_NAME | NGHTTP2_NV_FLAG_NO_COPY_VALUE }

static int stream_fn(void *arg);

static void wake_stream(h2s *st)
{
    if (st->waiter) em_unpark(st->waiter);
}

static int on_frame_recv(nghttp2_session *ses, const nghttp2_frame *f, void *ud)
{
    struct h2c *c = ud;
    int end = f->hd.flags & NGHTTP2_FLAG_END_STREAM;
    switch (f->hd.type) {
    case NGHTTP2_SETTINGS:
        if (!(f->hd.flags & NGHTTP2_FLAG_ACK)) c->ready = 1;
        return 0;
    case NGHTTP2_DATA: {
        h2s *st = stream_of(ses, f->hd.stream_id);
        if (st && end) { st->rend = 1; wake_stream(st); }
        return 0;
    }
    case NGHTTP2_HEADERS:
        break;
    default:
        return 0;
    }
    c->hpend = 0;
    c->hst = NULL;
    h2s *st = stream_of(ses, f->hd.stream_id);
    if (!st) return 0;
    if (!is_request(f)) { /* trailers: not served, they only end the body */
        if (end) { st->rend = 1; wake_stream(st); }
        return 0;
    }
    st->rend = end != 0;
    if (!st->req.method || !st->req.path) {
        /* CONNECT is not served. The response ends the stream; DATA that still arrives is dropped. */
        static const nghttp2_nv nv[] = { NV_STATIC(":status", "501"), NV_STATIC("content-length", "0") };
        nghttp2_submit_response(ses, st->id, nv, 2, NULL);
        return 0;
    }
    if (st->has_cl && st->cl > c->maxbody) { /* before the handler, as h1 */
        static const nghttp2_nv nv[] = { NV_STATIC(":status", "413"), NV_STATIC("content-length", "0") };
        nghttp2_submit_response(ses, st->id, nv, 2, NULL);
        return 0;
    }
    st->req.headers = st->hv;
    st->req.nheaders = st->nh;
    st->req.minor_version = 1;
    st->req.version = 20;
    st->req.content_length = st->has_cl ? (int64_t)st->cl : end ? 0 : -1;
    st->head = st->req.method_len == 4 && !memcmp(st->req.method, "HEAD", 4);
    st->done = 0;
    if (em_spawn(c->sc, stream_fn, st) != 0) {
        st->done = 1;
        nghttp2_submit_rst_stream(ses, NGHTTP2_FLAG_NONE, st->id, NGHTTP2_REFUSED_STREAM);
        return 0;
    }
    c->running++;
    return 0;
}

/* A response that ends while the request has not (the handler never read the body, 413, 501, or it
 * answered early) is followed by RST_STREAM(NO_ERROR) (RFC 9113 8.1): the peer stops sending. Waiting
 * for the peer to finish instead would keep the stream, and the handler's respond, at its mercy. */
static int on_frame_send(nghttp2_session *ses, const nghttp2_frame *f, void *ud)
{
    (void)ud;
    if ((f->hd.type != NGHTTP2_HEADERS && f->hd.type != NGHTTP2_DATA) || !(f->hd.flags & NGHTTP2_FLAG_END_STREAM))
        return 0;
    h2s *st = stream_of(ses, f->hd.stream_id);
    if (st && !st->rend && !st->rst) {
        st->rst = 1;
        nghttp2_submit_rst_stream(ses, NGHTTP2_FLAG_NONE, st->id, NGHTTP2_NO_ERROR);
    }
    return 0;
}

/* Body bytes nobody will read: consumed at once, or the windows would never reopen. */
static int drop(struct h2c *c, int32_t id, size_t n, int ret)
{
    nghttp2_session_consume(c->ses, id, n);
    return ret;
}

static int on_data(nghttp2_session *ses, uint8_t flags, int32_t id, const uint8_t *d, size_t n, void *ud)
{
    (void)flags;
    struct h2c *c = ud;
    h2s *st = stream_of(ses, id);
    if (!st || st->done || st->responded || st->closed || st->rerr) return drop(c, id, n, 0);
    st->rcv += n;
    if (st->rcv > c->maxbody) {
        st->rerr = -EMSGSIZE;
        wake_stream(st);
        return drop(c, id, n, 0);
    }
    size_t used = st->rlen - st->roff;
    if (used + n > STREAM_WIN) return drop(c, id, n, NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE); /* RST_STREAM */
    if (st->rlen + n > st->rcap) {
        if (st->roff) { /* compact first: the handler is partway through the last chunk */
            memmove(st->rb, st->rb + st->roff, used);
            st->rlen = used;
            st->roff = 0;
        }
        if (st->rlen + n > st->rcap) {
            size_t cap = st->rcap ? st->rcap : RB_MIN;
            while (cap < st->rlen + n) cap *= 2;
            if (cap > STREAM_WIN) cap = STREAM_WIN;
            char *p = realloc(st->rb, cap);
            if (!p) return drop(c, id, n, NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE);
            st->rb = p;
            st->rcap = cap;
        }
    }
    memcpy(st->rb + st->rlen, d, n);
    st->rlen += n;
    wake_stream(st);
    return 0;
}

static int on_stream_close(nghttp2_session *ses, int32_t id, uint32_t code, void *ud)
{
    h2s *st = stream_of(ses, id);
    if (!st) return 0;
    st->closed = 1;
    st->err = code;
    if (st->rlen > st->roff) { /* unread body: its share of the connection window goes back */
        nghttp2_session_consume_connection(ses, st->rlen - st->roff);
        wake_writer(ud);
    }
    free(st->rb);
    st->rb = NULL;
    st->rlen = st->roff = st->rcap = 0;
    wake_stream(st);
    if (st->done) release(st);
    return 0;
}

/* ---- the handler side ---- */

static ssize_t body_cb(nghttp2_session *ses, int32_t id, uint8_t *buf, size_t len, uint32_t *flags,
                       nghttp2_data_source *src, void *ud)
{
    (void)ses; (void)id; (void)ud;
    h2s *st = src->ptr;
    if (st->dead) return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE; /* the handler is gone: its body may be too */
    size_t n = st->blen - st->boff;
    if (n > len) n = len;
    memcpy(buf, st->body + st->boff, n);
    st->boff += n;
    if (st->boff == st->blen) *flags |= NGHTTP2_DATA_FLAG_EOF;
    return (ssize_t)n;
}

static void nv_set(nghttp2_nv *nv, const void *n, size_t nl, const void *v, size_t vl)
{
    *nv = (nghttp2_nv){ (uint8_t *)n, (uint8_t *)v, nl, vl, NGHTTP2_NV_FLAG_NONE };
}

int em_http2_respond(em_http_conn *hc, int status, const em_http_header *h, size_t nh,
                     const void *body, size_t len)
{
    h2s *st = (h2s *)hc;
    struct h2c *c = st->c;
    if (st->responded) return -EALREADY;
    if (st->closed || st->dead || st->rst) return -ECANCELED;
    if (status < 200 || status > 999) return -EINVAL; /* h2 has no interim responses here */
    if (nh > MAX_RESP_HDRS) return -EMSGSIZE;
    char code[3] = { (char)('0' + status / 100), (char)('0' + status / 10 % 10), (char)('0' + status % 10) };
    char cl[20], lc[LC_BYTES];
    size_t cll = (size_t)(em_http_put_u64(cl, len) - cl), ln = 0;
    nghttp2_nv nv[MAX_RESP_HDRS + 3];
    nv_set(&nv[0], ":status", 7, code, 3);
    nv_set(&nv[1], "date", 4, em_http_date_line() + 6, DATE_VAL);
    nv_set(&nv[2], "content-length", 14, cl, cll);
    for (size_t i = 0; i < nh; i++) {
        if (h[i].name_len > LC_BYTES - ln) return -EMSGSIZE;
        for (size_t k = 0; k < h[i].name_len; k++) {
            char ch = h[i].name[k];
            lc[ln + k] = ch >= 'A' && ch <= 'Z' ? (char)(ch | 0x20) : ch;
        }
        nv_set(&nv[3 + i], lc + ln, h[i].name_len, h[i].value, h[i].value_len);
        ln += h[i].name_len;
    }
    st->body = body; st->blen = len; st->boff = 0;
    nghttp2_data_provider prd = { .source.ptr = st, .read_callback = body_cb };
    int rc = nghttp2_submit_response(c->ses, st->id, nv, 3 + nh, len && !st->head ? &prd : NULL);
    if (rc) return rc == NGHTTP2_ERR_NOMEM ? -ENOMEM : -EINVAL;
    st->responded = 1;
    wake_writer(c);
    while (!st->closed) { /* body and nv are copied out as the writer goes: wait for the end */
        st->waiter = em_self();
        int r = em_park();
        st->waiter = NULL;
        if (r) { st->dead = 1; return r; }
    }
    return st->err ? -ECANCELED : 0;
}

/* A request without a body is complete from the start: 0 at once. Waits are bounded by idle_timeout_ns
 * (the reader's deadline scan, see expire): -ETIMEDOUT, and the stream is reset. */
ssize_t em_http2_read_body(em_http_conn *hc, void *buf, size_t len)
{
    h2s *st = (h2s *)hc;
    struct h2c *c = st->c;
    if (st->responded) return -EALREADY;
    if (!len) return -EINVAL;
    for (;;) {
        if (st->closed || st->dead || st->rst) return -ECANCELED; /* before the response: the peer reset it */
        size_t avail = st->rlen - st->roff;
        if (avail) {
            size_t n = avail < len ? avail : len;
            memcpy(buf, st->rb + st->roff, n);
            st->roff += n;
            if (st->roff == st->rlen) st->roff = st->rlen = 0;
            nghttp2_session_consume(c->ses, st->id, n); /* the windows reopen as the handler reads */
            wake_writer(c);
            return (ssize_t)n;
        }
        if (st->rerr) return st->rerr; /* before rend: the bytes over the limit were dropped, the body is not whole */
        if (st->rend) return 0;
        st->waiter = em_self();
        if (c->idle_ns) {
            st->rdl = em_now() + c->idle_ns;
            c->nwait++;
        }
        int r = em_park();
        st->waiter = NULL;
        if (st->rdl) { st->rdl = 0; c->nwait--; }
        if (st->rto) {
            st->rto = 0;
            st->rst = 1;
            nghttp2_submit_rst_stream(c->ses, NGHTTP2_FLAG_NONE, st->id, NGHTTP2_CANCEL);
            wake_writer(c);
            return -ETIMEDOUT;
        }
        if (r) { st->dead = 1; return r; }
    }
}

static int stream_fn(void *arg)
{
    h2s *st = arg;
    struct h2c *c = st->c;
    c->h((em_http_conn *)st, &st->req, c->arg);
    if (!st->responded) em_http2_respond((em_http_conn *)st, st->rerr == -EMSGSIZE ? 413 : 500, NULL, 0, NULL, 0);
    st->done = 1;
    if (st->closed) release(st);
    if (!--c->running) { /* idle counts from here */
        c->last = em_now();
        wake_writer(c); /* it may have been waiting for the streams to finish */
    }
    return 0; /* a nonzero return would cancel the connection's scope */
}

/* ---- the connection ---- */

static int xsend(struct h2c *c, const char *p, size_t len)
{
    return em_http_send_all(c->fd, c->tls, c->send_ns, p, len);
}

/* Everything nghttp2 has to say, as one send when it fits. >= 0: bytes sent; -errno. */
static ssize_t drain(struct h2c *c)
{
    char *wb = c->buf + RBUF;
    size_t wl = 0, total = 0;
    for (;;) {
        const uint8_t *p;
        ssize_t n = nghttp2_session_mem_send(c->ses, &p);
        if (n < 0) return -EPROTO;
        if (!n) break;
        total += (size_t)n;
        if ((size_t)n > WBUF - wl) { /* p is only valid until the next mem_send: use or copy it now */
            int r = wl ? xsend(c, wb, wl) : 0;
            wl = 0;
            if (!r && (size_t)n > WBUF) { r = xsend(c, (const char *)p, (size_t)n); n = 0; }
            if (r) return r;
        }
        memcpy(wb + wl, p, (size_t)n);
        wl += (size_t)n;
    }
    if (wl) {
        int r = xsend(c, wb, wl);
        if (r) return r;
    }
    return (ssize_t)total;
}

static int writer(void *arg)
{
    struct h2c *c = arg;
    for (;;) {
        ssize_t n = drain(c);
        if (n < 0) { fail(c, (int)n); break; }
        if (n) continue; /* sending yielded: more may have been queued meanwhile; ask again before parking */
        if (!nghttp2_session_want_read(c->ses) && !nghttp2_session_want_write(c->ses) && (!c->running || c->hard)) {
            c->lng = !c->hard;
            break;
        }
        c->wf = em_self();
        int r = em_park();
        c->wf = NULL;
        if (r) { fail(c, r); break; } /* cancelled: by the caller's scope (we ended it ourselves: closing is set) */
    }
    end(c);
    return 0;
}

/* 1 = stop reading and let the streams finish (GOAWAY sent or received and none left), 2 = stop and end. */
static int feed(struct h2c *c, const void *p, size_t n)
{
    ssize_t r = nghttp2_session_mem_recv(c->ses, p, n);
    wake_writer(c); /* acks, window updates, a response */
    if (!c->hpend) c->hdl = 0;
    else if (!c->hdl && c->hto) c->hdl = em_now() + c->hto; /* a header block is still open: its clock starts */
    if (r != (ssize_t)n) return 2;
    return !nghttp2_session_want_read(c->ses);
}

/* GOAWAY and close, without a linger: the peer is idle or slow, not sending bytes it expects us to read. */
static void goaway(struct h2c *c)
{
    c->hard = 1;
    nghttp2_session_terminate_session(c->ses, NGHTTP2_NO_ERROR);
    wake_writer(c);
}

/* The reader's wait ended at our own deadline. 1 = the connection is ending (the writer finishes it). */
static int expire(struct h2c *c)
{
    int64_t now = em_now();
    if (!c->ready && c->boot_dl && now >= c->boot_dl) { goaway(c); return 1; }
    if (c->hdl && now >= c->hdl) {
        h2s *st = c->hst;
        if (!st) { goaway(c); return 1; }
        /* the header block cannot be dropped (HPACK state is the connection's): reset the stream, nghttp2
         * keeps decoding what follows, and the peer gets one more header_timeout to finish it */
        c->hst = NULL;
        st->rst = 1;
        nghttp2_submit_rst_stream(c->ses, NGHTTP2_FLAG_NONE, st->id, NGHTTP2_CANCEL);
        wake_writer(c);
        c->hdl = now + c->hto;
    }
    if (c->idle_ns && now - c->last >= c->idle_ns) {
        if (!c->running) { goaway(c); return 1; }
        c->last = now; /* a stream is running: not idle, look again in idle_ns */
    }
    if (c->nwait) {
        for (h2s *st = c->streams; st; st = st->next)
            if (st->rdl && !st->rto && now >= st->rdl) {
                st->rto = 1;
                wake_stream(st);
            }
    }
    return 0;
}

static int64_t next_deadline(const struct h2c *c)
{
    int64_t dl = !c->ready ? c->boot_dl : 0;
    if (c->hdl && (!dl || c->hdl < dl)) dl = c->hdl;
    if (c->idle_ns && (!dl || c->last + c->idle_ns < dl)) dl = c->last + c->idle_ns;
    if (c->nwait)
        for (const h2s *st = c->streams; st; st = st->next)
            if (st->rdl && !st->rto && (!dl || st->rdl < dl)) dl = st->rdl;
    return dl;
}

static int reader(void *arg)
{
    struct h2c *c = arg;
    int stop = c->prelen ? feed(c, c->pre, c->prelen) : 0;
    int fresh = 1; /* bytes arrived since the last timer: the idle clock restarts */
    while (!stop) {
        if (fresh) c->last = em_now();
        fresh = 0;
        int own;
        ssize_t n = em_http_wait_recv(c->fd, c->tls, c->buf, RBUF, next_deadline(c), &own);
        if (n == -ETIMEDOUT && own) {
            if (expire(c)) return 0; /* GOAWAY queued: the writer sends it and ends the connection */
            continue;
        }
        if (c->tls && n == -ECONNRESET) n = 0; /* TCP closed without close_notify: harmless, as in h1 */
        if (n <= 0) {
            if (n) fail(c, (int)n);
            break;
        }
        fresh = 1;
        stop = feed(c, c->buf, (size_t)n);
    }
    c->lng |= stop != 0;
    if (stop != 1) end(c); /* 1: the streams still running finish, then the writer ends it */
    return 0;
}

int em_http2_serve(int fd, em_tls *tls, const em_http_cfg *cfg, em_http_handler h, void *arg,
                   const void *pre, size_t prelen)
{
    int64_t sto = !cfg || !cfg->send_timeout_ns ? DEF_SEND : cfg->send_timeout_ns;
    struct h2c *c = malloc(sizeof *c + RBUF + WBUF);
    if (!c) return -ENOMEM;
    memset(c, 0, sizeof *c);
    c->fd = fd; c->tls = tls; c->send_ns = sto > 0 ? sto : 0; c->h = h; c->arg = arg;
    c->pre = pre; c->prelen = prelen;
    c->hcap = cfg && cfg->max_header_bytes ? cfg->max_header_bytes : DEF_HCAP;
    c->maxh = cfg && cfg->max_headers ? cfg->max_headers : DEF_HDRS;
    c->maxstreams = cfg && cfg->max_concurrent_streams ? cfg->max_concurrent_streams : DEF_STREAMS;
    c->maxreq = cfg ? cfg->max_requests_per_conn : 0;
    c->maxbody = cfg && cfg->max_body_bytes ? cfg->max_body_bytes : DEF_BODY;
    int64_t hto = !cfg || !cfg->header_timeout_ns ? DEF_HDR_TO : cfg->header_timeout_ns;
    int64_t ito = !cfg || !cfg->idle_timeout_ns ? DEF_IDLE : cfg->idle_timeout_ns;
    c->hto = hto > 0 ? hto : 0;
    c->idle_ns = ito > 0 ? ito : 0;
    c->boot_dl = c->hto ? em_now() + c->hto : 0;

    nghttp2_session_callbacks *cb;
    if (nghttp2_session_callbacks_new(&cb)) { free(c); return -ENOMEM; }
    nghttp2_session_callbacks_set_on_begin_frame_callback(cb, on_begin_frame);
    nghttp2_session_callbacks_set_on_begin_headers_callback(cb, on_begin_headers);
    nghttp2_session_callbacks_set_on_header_callback(cb, on_header);
    nghttp2_session_callbacks_set_on_frame_recv_callback(cb, on_frame_recv);
    nghttp2_session_callbacks_set_on_frame_send_callback(cb, on_frame_send);
    nghttp2_session_callbacks_set_on_data_chunk_recv_callback(cb, on_data);
    nghttp2_session_callbacks_set_on_stream_close_callback(cb, on_stream_close);
    nghttp2_option *opt;
    if (nghttp2_option_new(&opt)) { nghttp2_session_callbacks_del(cb); free(c); return -ENOMEM; }
    nghttp2_option_set_no_auto_window_update(opt, 1); /* WINDOW_UPDATE only as the handler consumes */
    int rc = nghttp2_session_server_new2(&c->ses, cb, c, opt);
    nghttp2_option_del(opt);
    nghttp2_session_callbacks_del(cb);
    if (rc) { free(c); return -ENOMEM; }
    nghttp2_settings_entry iv[] = { { NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, c->maxstreams },
                                    { NGHTTP2_SETTINGS_MAX_HEADER_LIST_SIZE, (uint32_t)c->hcap },
                                    { NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE, STREAM_WIN } };
    nghttp2_submit_settings(c->ses, NGHTTP2_FLAG_NONE, iv, 3);
    nghttp2_submit_window_update(c->ses, NGHTTP2_FLAG_NONE, 0, CONN_WIN - NGHTTP2_INITIAL_CONNECTION_WINDOW_SIZE);

    em_scope sc;
    em_scope_open(&sc, 0);
    c->sc = &sc;
    if (em_spawn(&sc, writer, c) || em_spawn(&sc, reader, c)) { c->ret = -ENOMEM; em_scope_cancel(&sc); }
    em_scope_close(&sc);
    /* a GOAWAY queued by nghttp2 before the connection ended goes out; close() over bytes the peer is
     * still sending would RST and could destroy it, so linger as http.c does */
    if (!c->ret && drain(c) >= 0 && c->lng) em_http_linger(fd, c->buf, RBUF);
    nghttp2_session_del(c->ses);
    while (c->streams) release(c->streams);
    while (c->spare) { h2s *st = c->spare; c->spare = st->next; free(st); }
    rc = c->ret;
    free(c);
    return rc;
}
