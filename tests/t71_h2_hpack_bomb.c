/* HPACK bomb: a header block of ~16 KB that decodes to tens of MB, sent 20 times per connection.
 * The block puts one entry in the dynamic table and then refers to it 12000+ times (one byte each):
 *   bytes  a 4000-byte value, over max_header_bytes at the first header
 *   count  a 1-byte value, over max_headers at the ninth
 * The server keeps max_header_bytes = 1024 and max_headers = 8. Passes when the handler is never
 * given a request over those limits (atk_over) and never runs for a bomb (only the one normal GET at
 * the end), the server answers the bombs (RST_STREAM, a 4xx, GOAWAY or close) and, if the connection
 * is still up, serves that GET; the process grows less than RSS_CAP. */
#include "h2_attack.h"

#define BOMBS    20
#define HDR_CAP  1024u
#define HDRS_CAP 8u
#define RSS_CAP  (16u << 20) /* seen: 0.2 MB; one bomb decoded in memory is already 48 MB */

/* HEADERS payload: :method :scheme :path :authority, then x-bomb: <vlen bytes> added to the dynamic
 * table (index 62), then refs one-byte references to it. Returns its length (<= 16384). */
static size_t bomb_block(uint8_t *o, const char *name, size_t vlen, size_t refs)
{
    size_t n = 0;
    memcpy(o, atk_get, sizeof atk_get);
    n += sizeof atk_get;
    o[n++] = 0x40;                      /* literal, incremental indexing, new name */
    o[n++] = (uint8_t)strlen(name);
    memcpy(o + n, name, strlen(name));
    n += strlen(name);
    if (vlen < 127) o[n++] = (uint8_t)vlen;
    else {                              /* 7-bit prefix integer */
        o[n++] = 127;
        for (size_t v = vlen - 127; ; v >>= 7) {
            o[n++] = (uint8_t)(v & 127) | (v > 127 ? 0x80 : 0);
            if (v <= 127) break;
        }
    }
    memset(o + n, 'a', vlen);
    n += vlen;
    memset(o + n, 0xBE, refs);          /* indexed, 62 */
    n += refs;
    assert(n <= 16384);
    return n;
}

static void bomb(uint16_t port, const char *what, size_t vlen, size_t refs)
{
    atk_t *a = atk_open(port);
    static uint8_t blk[16384], msg[9 + 16384];
    size_t bl = bomb_block(blk, "x-bomb", vlen, refs);
    size_t before = rss();
    int calls0 = atk_calls, sent = 0;
    uint32_t sid = 1;
    for (int i = 0; i < BOMBS; i++, sid += 2, sent++) {
        size_t n = frame(msg, NGHTTP2_HEADERS, NGHTTP2_FLAG_END_HEADERS | NGHTTP2_FLAG_END_STREAM, sid, blk, bl);
        if (atk_send(a, msg, n) < 0) break;
        atk_poll(a, 1000000);
    }
    int ended = a->closed || a->goaway;
    if (!ended) { /* still up: a normal request must be answered */
        atk_expect(a, sid);
        size_t n = frame(msg, NGHTTP2_HEADERS, NGHTTP2_FLAG_END_HEADERS | NGHTTP2_FLAG_END_STREAM, sid, atk_get, sizeof atk_get);
        if (atk_send(a, msg, n) == 0) atk_wait(a, 5000000000ll);
    }
    size_t after = rss();
    fprintf(stderr, "hpack bomb (%s): %d blocks of %zu B (%zu B decoded each) sent, %zu RST, %zu HEADERS, goaway %d closed %d, "
            "handler calls %d, RSS %zu -> %zu\n", what, sent, bl, refs * vlen, a->n_rst, a->n_hdr, a->goaway, a->closed,
            atk_calls - calls0, before, after);
    assert(atk_over == 0);
    assert(atk_calls - calls0 <= 1);                       /* at most the normal GET */
    assert(a->n_rst || a->goaway || a->closed || a->n_hdr > 1); /* the bombs were answered, not swallowed */
    if (!ended && !a->goaway && !a->closed) assert(a->got_hdr);
    assert(after < before + RSS_CAP);
    atk_close(a);
}

static int main_fn(void *arg)
{
    (void)arg;
    em_scope dl, sc;
    struct hsrv s;
    uint16_t port;
    em_scope_open(&dl, em_now() + 60000000000ll);
    http_cfg.max_header_bytes = HDR_CAP;
    http_cfg.max_headers = HDRS_CAP;
    atk_start(&s, &sc, &port);
    bomb(port, "bytes", 4000, 12000);
    bomb(port, "count", 1, 16000);
    int r1 = http_stop(&s);
    assert(r1 == 0);
    int r2 = em_scope_close(&dl);
    return r1 ? r1 : r2;
}

int main(void)
{
    assert(em_run(1, main_fn, NULL) == 0);
    puts("http2 hpack bomb: refused, handler never over the limits, memory bounded");
    return 0;
}
