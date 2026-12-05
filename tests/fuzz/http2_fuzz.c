/* libFuzzer harness for em_http2_serve (make fuzz-http2). Each input is what an h2c client sends after
 * the connection preface (which is prepended, so every input reaches frame parsing): written to a
 * socketpair, shutdown(SHUT_WR), the output discarded until EOF. The handler touches the request and
 * picks, from the second path byte, to answer, read the body first, or fail, so respond, read_body
 * and the error paths are reached. Same structure as http_fuzz.c: one em_run per input, epoll
 * forced, an unexpected em_run error traps. Timeouts are off: the clock is the peer closing. */
#include <errno.h>
#include <stdio.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>
#include "../../include/em.h"
#include "../../include/em_http.h"

#define MAX_IN 4096

static const char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
static const uint8_t *in_data;
static size_t in_len;
static volatile unsigned touched; /* keeps the loops over the request alive */

static int handler(em_http_conn *c, const em_http_req *r, void *arg)
{
    (void)arg;
    static const em_http_header h = { "Content-Type", 12, "text/plain", 10 };
    unsigned sum = (unsigned)r->version + (unsigned)r->content_length;
    for (size_t i = 0; i < r->method_len; i++) sum += (unsigned char)r->method[i];
    for (size_t i = 0; i < r->path_len; i++) sum += (unsigned char)r->path[i];
    for (size_t i = 0; i < r->nheaders; i++) {
        const em_http_header *x = &r->headers[i];
        if (x->name_len) sum += (unsigned char)x->name[x->name_len - 1];
        if (x->value_len) sum += (unsigned char)x->value[x->value_len - 1];
    }
    touched = sum;
    unsigned char sel = r->path_len > 1 ? (unsigned char)r->path[1] : 0;
    char buf[300];
    size_t total = 0;
    if (sel % 3 == 1) {
        for (;;) {
            ssize_t k = em_http_read_body(c, buf, sizeof buf);
            if (k < 0) return (int)k;
            if (k == 0) break;
            total += (size_t)k;
        }
    }
    if (sel % 3 == 2) return -EIO; /* serve answers 500 itself */
    return em_http_respond(c, 200, &h, 1, buf, total % sizeof buf);
}

static int conn(void *arg)
{
    int fd = (int)(intptr_t)arg;
    static const em_http_cfg cfg = { .max_header_bytes = 256, .max_headers = 8,
                                     .max_body_bytes = 1024, .header_timeout_ns = -1,
                                     .idle_timeout_ns = -1, .send_timeout_ns = -1,
                                     .max_concurrent_streams = 8 };
    em_http_serve(fd, NULL, &cfg, handler, NULL);
    em_close(fd);
    return 0;
}

static int run(void *arg)
{
    (void)arg;
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) __builtin_trap();
    em_scope sc;
    em_scope_open(&sc, 0);
    if (em_spawn(&sc, conn, (void *)(intptr_t)sv[1]) != 0) __builtin_trap();
    /* preface and input fit the socket buffer, so this cannot block on the server */
    if (em_send_all(sv[0], preface, sizeof preface - 1) != 0) __builtin_trap();
    if (in_len && em_send_all(sv[0], in_data, in_len) != 0) __builtin_trap();
    em_shutdown(sv[0], SHUT_WR);
    char sink[4096];
    while (em_recv(sv[0], sink, sizeof sink) > 0) {}
    em_close(sv[0]);
    return em_scope_close(&sc);
}

/* epoll unless EM_BACKEND says otherwise: one em_run per input creates and drops an io_uring ring
 * each time, and on CI the rings exhaust RLIMIT_MEMLOCK (see http_fuzz.c). Nothing under test
 * depends on the backend: src/http2.c only sees em_recv/em_send. */
int LLVMFuzzerInitialize(int *argc, char ***argv)
{
    (void)argc;
    (void)argv;
    setenv("EM_BACKEND", "epoll", 0);
    return 0;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size > MAX_IN) return 0;
    in_data = data;
    in_len = size;
    int rc = em_run(1, run, NULL);
    if (rc != 0) { fprintf(stderr, "em_run = %d (backend %s)\n", rc, em_backend()); __builtin_trap(); }
    return 0;
}
