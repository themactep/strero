/*
 * test_net_sendq.c - Partial writes, interleaved framing, slow-client drop
 *
 * Copyright (C) 2026 Paul Philippov, Thingino Project
 */

#include "net_sendq.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <fcntl.h>
#include <sys/socket.h>

static int g_failed;

static void expect_true(int cond, const char *msg)
{
    if (!cond) {
        fprintf(stderr, "FAIL: %s\n", msg);
        g_failed++;
    }
}

struct memsink {
    uint8_t *buf;
    size_t len;
    size_t cap;
    size_t max_per_call;
    int fail_with;
};

static ssize_t mem_send(int fd, const struct iovec *iov, int niov, void *user)
{
    struct memsink *m = (struct memsink *)user;
    size_t budget;
    size_t wrote = 0;
    int i;

    (void)fd;
    if (m->fail_with) {
        errno = m->fail_with;
        return -1;
    }
    budget = m->max_per_call;
    if (budget == 0) {
        errno = EAGAIN;
        return -1;
    }
    for (i = 0; i < niov && budget > 0; i++) {
        size_t n = iov[i].iov_len;
        if (n > budget)
            n = budget;
        if (m->len + n > m->cap)
            n = m->cap - m->len;
        if (n == 0)
            break;
        memcpy(m->buf + m->len, iov[i].iov_base, n);
        m->len += n;
        wrote += n;
        budget -= n;
    }
    if (wrote == 0) {
        errno = EAGAIN;
        return -1;
    }
    return (ssize_t)wrote;
}

static int parse_frames(const uint8_t *buf, size_t len, uint8_t expect_ch[],
                        const uint8_t *expect_pay[], const size_t *expect_len, int nframes)
{
    size_t off = 0;
    int i;

    for (i = 0; i < nframes; i++) {
        size_t plen;
        if (off + 4 > len)
            return 0;
        if (buf[off] != '$')
            return 0;
        if (buf[off + 1] != expect_ch[i])
            return 0;
        plen = ((size_t)buf[off + 2] << 8) | buf[off + 3];
        if (plen != expect_len[i])
            return 0;
        if (off + 4 + plen > len)
            return 0;
        if (memcmp(buf + off + 4, expect_pay[i], plen) != 0)
            return 0;
        off += 4 + plen;
    }
    return off == len;
}

static void enqueue_frame(net_sendq_t *q, uint8_t ch, const uint8_t *pay, size_t plen)
{
    uint8_t *msg = (uint8_t *)malloc(4 + plen);
    int rc;
    expect_true(msg != NULL, "alloc frame");
    if (!msg)
        return;
    msg[0] = '$';
    msg[1] = ch;
    msg[2] = (uint8_t)((plen >> 8) & 0xff);
    msg[3] = (uint8_t)(plen & 0xff);
    memcpy(msg + 4, pay, plen);
    rc = net_sendq_enqueue_copy(q, msg, 4 + plen, 0);
    expect_true(rc == NET_SENDQ_OK, "enqueue interleaved frame");
    free(msg);
}

static void drain_hook(net_sendq_t *q, struct memsink *sink)
{
    int guard = 0;
    while (net_sendq_pending(q) && guard++ < 100000) {
        ssize_t n = net_sendq_flush(q, -1);
        expect_true(n > 0, "hook flush makes progress");
        if (n <= 0)
            break;
    }
    expect_true(!net_sendq_pending(q), "queue drained");
    (void)sink;
}

static void test_partial_framing(size_t step)
{
    net_sendq_t *q = net_sendq_create(32, 64 * 1024);
    struct memsink sink;
    uint8_t storage[1024];
    uint8_t pay0[] = {1, 2, 3, 4, 5};
    uint8_t pay1[] = {9, 8, 7, 6, 5, 4, 3, 2, 1, 0, 11, 12};
    uint8_t pay2[] = {0xab};
    uint8_t ch[3] = {0, 1, 2};
    const uint8_t *pays[3];
    size_t lens[3];
    net_sendq_stats_t st;

    memset(&sink, 0, sizeof(sink));
    sink.buf = storage;
    sink.cap = sizeof(storage);
    sink.max_per_call = step;
    net_sendq_set_send_hook(q, mem_send, &sink);

    pays[0] = pay0;
    pays[1] = pay1;
    pays[2] = pay2;
    lens[0] = sizeof(pay0);
    lens[1] = sizeof(pay1);
    lens[2] = sizeof(pay2);
    enqueue_frame(q, 0, pay0, sizeof(pay0));
    enqueue_frame(q, 1, pay1, sizeof(pay1));
    enqueue_frame(q, 2, pay2, sizeof(pay2));
    drain_hook(q, &sink);
    expect_true(parse_frames(storage, sink.len, ch, pays, lens, 3),
                "interleaved frames survive partial writes");
    net_sendq_get_stats(q, &st);
    expect_true(st.partial_writes > 0 || step >= sink.len, "partial write accounted");
    net_sendq_destroy(q);
}

static void test_shared_slice_and_refcount(void)
{
    net_sendq_t *q = net_sendq_create(8, 4096);
    struct memsink sink;
    uint8_t storage[256];
    uint8_t raw[32];
    net_buf_t *buf;
    uint8_t prefix_a[4] = {'$', 0, 0, 4};
    uint8_t prefix_b[4] = {'$', 1, 0, 4};
    int before;
    size_t i;

    for (i = 0; i < sizeof(raw); i++)
        raw[i] = (uint8_t)(0x40 + i);
    buf = net_buf_create(raw, sizeof(raw));
    before = net_buf_outstanding();
    expect_true(before >= 1, "buffer tracked");
    expect_true(net_sendq_enqueue_ref(q, prefix_a, 4, buf, 0, 4, 0) == NET_SENDQ_OK,
                "ref enqueue a");
    expect_true(net_sendq_enqueue_ref(q, prefix_b, 4, buf, 8, 4, 0) == NET_SENDQ_OK,
                "ref enqueue b");
    expect_true(net_buf_outstanding() == before, "payload not copied per client message");
    net_buf_unref(buf);

    memset(&sink, 0, sizeof(sink));
    sink.buf = storage;
    sink.cap = sizeof(storage);
    sink.max_per_call = 3; /* splits the 4-byte header, then the payload */
    net_sendq_set_send_hook(q, mem_send, &sink);
    drain_hook(q, &sink);
    expect_true(sink.len == 16, "two short frames written");
    expect_true(storage[0] == '$' && storage[1] == 0 && storage[2] == 0 && storage[3] == 4,
                "first header intact");
    expect_true(memcmp(storage + 4, raw, 4) == 0, "first slice");
    expect_true(storage[8] == '$' && storage[9] == 1, "second header intact");
    expect_true(memcmp(storage + 12, raw + 8, 4) == 0, "second slice");
    expect_true(net_buf_outstanding() == before - 1, "shared buffer released");
    net_sendq_destroy(q);
}

static void test_backpressure(void)
{
    net_sendq_t *slow = net_sendq_create(8, 1000);
    net_sendq_t *fast = net_sendq_create(8, 1000);
    uint8_t blob[400];
    net_sendq_stats_t st;
    int rc;

    memset(blob, 0x11, sizeof(blob));
    rc = net_sendq_begin_frame(slow, 400, 1, 1);
    expect_true(rc == NET_SENDQ_OK, "keyframe fits");
    expect_true(net_sendq_enqueue_copy(slow, blob, 400, 0) == NET_SENDQ_OK, "queue key");
    net_sendq_end_frame(slow);

    rc = net_sendq_begin_frame(slow, 400, 1, 0);
    expect_true(rc == NET_SENDQ_OK, "p-frame fits");
    expect_true(net_sendq_enqueue_copy(slow, blob, 400, 0) == NET_SENDQ_OK, "queue p");
    net_sendq_end_frame(slow);

    rc = net_sendq_begin_frame(slow, 400, 1, 0);
    expect_true(rc == NET_SENDQ_DROPPED, "over-budget p-frame dropped");
    expect_true(net_sendq_is_dropping(slow), "dropping until keyframe");
    rc = net_sendq_begin_frame(slow, 100, 1, 0);
    expect_true(rc == NET_SENDQ_DROPPED, "later p-frames stay dropped");

    /* An independent queue is unaffected. */
    rc = net_sendq_begin_frame(fast, 400, 1, 0);
    expect_true(rc == NET_SENDQ_OK, "other client still accepts");
    expect_true(net_sendq_enqueue_copy(fast, blob, 200, 0) == NET_SENDQ_OK, "other client queues");

    rc = net_sendq_begin_frame(slow, 400, 1, 1);
    expect_true(rc == NET_SENDQ_OK, "keyframe clears backlog");
    expect_true(!net_sendq_is_dropping(slow), "dropping cleared");
    net_sendq_get_stats(slow, &st);
    expect_true(st.queued_bytes == 0, "stale media discarded for keyframe");
    expect_true(st.dropped_frames >= 2, "drops counted");
    expect_true(net_sendq_enqueue_copy(slow, blob, 400, 0) == NET_SENDQ_OK, "keyframe queued");

    /* Critical control bytes survive a media drop. */
    {
        net_sendq_t *q = net_sendq_create(8, 500);
        char ctrl[] = "RTSP/1.0 200 OK\r\n";
        expect_true(net_sendq_enqueue_copy(q, ctrl, sizeof(ctrl) - 1, 1) == NET_SENDQ_OK,
                    "control queued");
        expect_true(net_sendq_enqueue_copy(q, blob, 400, 0) == NET_SENDQ_OK, "media queued");
        rc = net_sendq_begin_frame(q, 200, 1, 1);
        expect_true(rc == NET_SENDQ_OK, "keyframe makes room");
        net_sendq_get_stats(q, &st);
        expect_true(st.depth == 1, "control message kept");
        expect_true(st.queued_bytes == sizeof(ctrl) - 1, "only control bytes remain");
        net_sendq_destroy(q);
    }

    /* A frame that can never fit disconnects after repeated keyframes. */
    rc = net_sendq_begin_frame(slow, 5000, 1, 1);
    expect_true(rc == NET_SENDQ_DROPPED, "oversized key 1");
    rc = net_sendq_begin_frame(slow, 5000, 1, 1);
    expect_true(rc == NET_SENDQ_DROPPED, "oversized key 2");
    rc = net_sendq_begin_frame(slow, 5000, 1, 1);
    expect_true(rc == NET_SENDQ_DISCONNECT, "sustained backpressure disconnects");
    expect_true(net_sendq_is_fatal(slow), "queue marked fatal");

    net_sendq_destroy(slow);
    net_sendq_destroy(fast);
}

static int set_nonblock(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0)
        return -1;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

static void test_socketpair_slow_client(void)
{
    int slow[2] = {-1, -1};
    int fast[2] = {-1, -1};
    net_sendq_t *qs;
    net_sendq_t *qf;
    uint8_t junk[4096];
    uint8_t frame[64];
    uint8_t got[128];
    size_t got_len = 0;
    struct timespec t0, t1;
    uint64_t us;
    ssize_t n;
    int i;

    expect_true(socketpair(AF_UNIX, SOCK_STREAM, 0, slow) == 0, "slow socketpair");
    expect_true(socketpair(AF_UNIX, SOCK_STREAM, 0, fast) == 0, "fast socketpair");
    set_nonblock(slow[0]);
    set_nonblock(slow[1]);
    set_nonblock(fast[0]);
    set_nonblock(fast[1]);

    memset(junk, 0x5a, sizeof(junk));
    for (;;) {
        ssize_t s = send(slow[0], junk, sizeof(junk), MSG_DONTWAIT | MSG_NOSIGNAL);
        if (s < 0)
            break;
        if ((size_t)s < sizeof(junk)) {
            char one = 1;
            while (send(slow[0], &one, 1, MSG_DONTWAIT | MSG_NOSIGNAL) > 0)
                ;
            break;
        }
    }

    qs = net_sendq_create(8, 8192);
    qf = net_sendq_create(8, 8192);
    memset(frame, 0x22, sizeof(frame));
    frame[0] = '$';
    frame[1] = 0;
    frame[2] = 0;
    frame[3] = 60;

    expect_true(net_sendq_enqueue_copy(qs, frame, sizeof(frame), 0) == NET_SENDQ_OK,
                "queue toward full socket");
    clock_gettime(CLOCK_MONOTONIC, &t0);
    n = net_sendq_flush(qs, slow[0]);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    us = (uint64_t)(t1.tv_sec - t0.tv_sec) * 1000000ull +
         (uint64_t)(t1.tv_nsec - t0.tv_nsec) / 1000ull;
    expect_true(n >= 0, "flush does not fail hard on a full socket");
    expect_true(us < 250000ull, "flush returns without blocking the caller");
    expect_true(net_sendq_pending(qs), "slow client still owes bytes");

    expect_true(net_sendq_enqueue_copy(qf, frame, sizeof(frame), 0) == NET_SENDQ_OK,
                "fast client queues while slow is stalled");
    n = net_sendq_flush(qf, fast[0]);
    expect_true(n == (ssize_t)sizeof(frame), "fast client fully written");
    expect_true(!net_sendq_pending(qf), "fast queue empty");
    while (got_len < sizeof(frame)) {
        ssize_t r = recv(fast[1], got + got_len, sizeof(got) - got_len, 0);
        if (r <= 0)
            break;
        got_len += (size_t)r;
    }
    expect_true(got_len == sizeof(frame) && memcmp(got, frame, sizeof(frame)) == 0,
                "fast client received intact frame");

    /* Drain the kernel buffer and finish the slow queue. */
    for (i = 0; i < 10000 && net_sendq_pending(qs); i++) {
        uint8_t trash[2048];
        recv(slow[1], trash, sizeof(trash), MSG_DONTWAIT);
        n = net_sendq_flush(qs, slow[0]);
        if (n < 0)
            break;
    }
    expect_true(!net_sendq_pending(qs), "slow queue completes after the peer reads");
    expect_true(!net_sendq_is_fatal(qs), "full socket is backpressure, not a hard error");

    net_sendq_destroy(qs);
    net_sendq_destroy(qf);
    close(slow[0]);
    close(slow[1]);
    close(fast[0]);
    close(fast[1]);
}

static void test_hard_error(void)
{
    net_sendq_t *q = net_sendq_create(4, 1024);
    struct memsink sink;
    uint8_t storage[64];
    uint8_t b[] = {'$', 0, 0, 1, 0x7e};

    memset(&sink, 0, sizeof(sink));
    sink.buf = storage;
    sink.cap = sizeof(storage);
    sink.fail_with = EPIPE;
    net_sendq_set_send_hook(q, mem_send, &sink);
    expect_true(net_sendq_enqueue_copy(q, b, sizeof(b), 0) == NET_SENDQ_OK, "enqueue before epipe");
    expect_true(net_sendq_flush(q, -1) < 0, "epipe fails the flush");
    expect_true(net_sendq_is_fatal(q), "epipe is fatal");
    net_sendq_destroy(q);
    expect_true(net_buf_outstanding() == 0, "no buffer leak at end");
}

int main(void)
{
    int start_bufs = net_buf_outstanding();
    test_partial_framing(1);
    test_partial_framing(3);
    test_partial_framing(7);
    test_shared_slice_and_refcount();
    test_backpressure();
    test_socketpair_slow_client();
    test_hard_error();
    expect_true(net_buf_outstanding() == start_bufs, "buffers balanced");
    if (g_failed) {
        fprintf(stderr, "%d check(s) failed\n", g_failed);
        return 1;
    }
    printf("net_sendq tests passed\n");
    return 0;
}
