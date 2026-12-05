/* SETTINGS flood and PING flood. Raw bytes: preface, then FRAMES empty SETTINGS (or PING) frames,
 * and the client never reads while it sends. Each one needs an ACK from the server; once the socket
 * buffers are full the ACKs pile up in nghttp2's queue, whose limit (max_outbound_ack, 1000) ends the
 * connection. Passes when the server ends it (GOAWAY or close) after fewer ACKs than frames sent, and
 * the process grows less than RSS_CAP. The client reads only after it has sent everything (or
 * the server has cut the connection under it). */
#include "h2_attack.h"

#define FRAMES   4000000u /* 36 MB of SETTINGS, 68 MB of PING: more than loopback buffers (plain or TLS) absorb as ACKs */
#define BATCH    10000u
#define RSS_CAP  (16u << 20) /* seen: 0.2 MB (3 MB under ASan) */

static void flood(uint16_t port, uint8_t type)
{
    const char *what = type == NGHTTP2_SETTINGS ? "SETTINGS" : "PING";
    size_t fl = 9 + (type == NGHTTP2_PING ? 8 : 0);
    atk_t *a = atk_open(port); /* its SETTINGS is the first of the frames; the ACK to it counts below */
    static uint8_t batch[BATCH * 17];
    for (size_t i = 0; i < BATCH; i++) frame(batch + i * fl, type, 0, 0, "\0\0\0\0\0\0\0\0", type == NGHTTP2_PING ? 8 : 0);
    size_t before = rss(), sent = 0;
    while (sent < FRAMES) {
        if (rd_send(a->r, batch, BATCH * fl) < 0) break; /* the server shut its side: go and read what it said */
        sent += BATCH;
        /* no atk_poll here: not reading is the attack. A yield lets the server run on our worker. */
        em_sleep_until(em_now() + 100000);
    }
    /* now read what it sent until it ends the connection */
    int64_t end = em_now() + 30000000000ll;
    while (!a->closed && !a->goaway && em_now() < end) atk_poll(a, 10000000);
    size_t acks = type == NGHTTP2_SETTINGS ? a->n_set_ack : a->n_ping_ack;
    size_t after = rss();
    fprintf(stderr, "%s flood: %zu frames sent (of %u), %zu ACKs read, goaway %d (code %u) closed %d, RSS %zu -> %zu\n",
            what, sent, FRAMES, acks, a->goaway, a->goaway_code, a->closed, before, after);
    assert(a->goaway || a->closed);
    assert(acks < FRAMES); /* it did not answer them all */
    assert(after < before + RSS_CAP);
    atk_close(a);
}

static int main_fn(void *arg)
{
    (void)arg;
    em_scope dl, sc;
    struct hsrv s;
    uint16_t port;
    em_scope_open(&dl, em_now() + 120000000000ll);
    /* a peer that does not read holds the connection until the send timeout (default 60 s) */
    http_cfg.send_timeout_ns = 500000000;
    atk_start(&s, &sc, &port);
    flood(port, NGHTTP2_SETTINGS);
    flood(port, NGHTTP2_PING);
    int r1 = http_stop(&s);
    assert(r1 == 0);
    int r2 = em_scope_close(&dl);
    return r1 ? r1 : r2;
}

int main(void)
{
    assert(em_run(1, main_fn, NULL) == 0);
    puts("http2 control flood: SETTINGS and PING floods cut off, memory bounded");
    return 0;
}
