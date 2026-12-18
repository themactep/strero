/*
 * net_sendq.c - Bounded non-blocking stream send queue
 *
 * Original implementation. A stalled write returns EAGAIN and stays queued
 * so the caller can serve other clients. Interleaved framing stays intact
 * because each message resumes at its own byte offset across partial writes.
 *
 * Copyright (C) 2026 Paul Philippov, Thingino Project
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "net_sendq.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <pthread.h>

#define NET_SENDQ_INLINE 32
#define NET_SENDQ_IOV_BATCH 16
#define NET_SENDQ_LINEAR_CHUNK 16384u

struct net_msg {
    uint8_t inline_buf[NET_SENDQ_INLINE];
    uint8_t *owned;
    size_t prefix_len;
    size_t prefix_off;
    net_buf_t *shared;
    size_t pay_off;
    size_t pay_len;
    size_t pay_sent;
    size_t bytes_total;
    size_t bytes_left;
    int critical;
};

struct net_sendq {
    pthread_mutex_t lock;
    int ready;
    struct net_msg *msgs;
    int max_msgs;
    size_t max_bytes;
    int head;
    int tail;
    int count;
    size_t queued_bytes;
    size_t reserved;
    int dropping;
    int fatal;
    int keyframe_rejects;
    uint64_t drop_since_us;
    uint64_t dropped_frames;
    uint64_t partial_writes;
    uint64_t bytes_sent;
    net_sendq_sendmsg_fn send_hook;
    void *send_hook_user;
};

static int g_net_bufs;

static uint64_t net_now_us(void)
{
    struct timeval tv;

    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000000ull + (uint64_t)tv.tv_usec;
}

static int would_block(int err)
{
    return err == EAGAIN || err == EWOULDBLOCK || err == EINTR;
}

net_buf_t *net_buf_create(const void *src, size_t len)
{
    net_buf_t *buf;

    if (!src && len > 0)
        return NULL;
    buf = (net_buf_t *)calloc(1, sizeof(*buf));
    if (!buf)
        return NULL;
    if (len > 0) {
        buf->data = (uint8_t *)malloc(len);
        if (!buf->data) {
            free(buf);
            return NULL;
        }
        memcpy(buf->data, src, len);
    }
    buf->len = len;
    buf->refcount = 1;
    __sync_add_and_fetch(&g_net_bufs, 1);
    return buf;
}

void net_buf_ref(net_buf_t *buf)
{
    if (buf)
        __sync_add_and_fetch(&buf->refcount, 1);
}

void net_buf_unref(net_buf_t *buf)
{
    if (!buf)
        return;
    if (__sync_sub_and_fetch(&buf->refcount, 1) == 0) {
        free(buf->data);
        free(buf);
        __sync_sub_and_fetch(&g_net_bufs, 1);
    }
}

int net_buf_outstanding(void)
{
    return __sync_add_and_fetch(&g_net_bufs, 0);
}

static void release_msg(net_sendq_t *q, struct net_msg *m)
{
    if (q->queued_bytes >= m->bytes_left)
        q->queued_bytes -= m->bytes_left;
    else
        q->queued_bytes = 0;
    free(m->owned);
    net_buf_unref(m->shared);
    memset(m, 0, sizeof(*m));
}

static void reset_locked(net_sendq_t *q)
{
    int i;

    if (!q->msgs) {
        q->count = 0;
        q->queued_bytes = 0;
        q->reserved = 0;
        return;
    }
    for (i = 0; i < q->count; i++) {
        int idx = (q->head + i) % q->max_msgs;
        struct net_msg *m = &q->msgs[idx];
        free(m->owned);
        m->owned = NULL;
        net_buf_unref(m->shared);
        m->shared = NULL;
        memset(m, 0, sizeof(*m));
    }
    q->head = 0;
    q->tail = 0;
    q->count = 0;
    q->queued_bytes = 0;
    q->reserved = 0;
    q->dropping = 0;
    q->fatal = 0;
    q->keyframe_rejects = 0;
    q->drop_since_us = 0;
    q->dropped_frames = 0;
    q->partial_writes = 0;
    q->bytes_sent = 0;
}

static void drop_unsent_media_locked(net_sendq_t *q)
{
    struct net_msg *keep;
    int nkeep = 0;
    int i;

    if (q->count <= 0 || !q->msgs)
        return;

    keep = (struct net_msg *)malloc((size_t)q->count * sizeof(*keep));
    if (!keep) {
        while (q->count > 0) {
            int idx = (q->tail - 1 + q->max_msgs) % q->max_msgs;
            struct net_msg *m = &q->msgs[idx];
            int partial = (m->bytes_left != m->bytes_total);
            if (partial || m->critical)
                break;
            release_msg(q, m);
            q->tail = idx;
            q->count--;
        }
        return;
    }

    for (i = 0; i < q->count; i++) {
        int idx = (q->head + i) % q->max_msgs;
        struct net_msg *m = &q->msgs[idx];
        int partial = (i == 0 && m->bytes_left != m->bytes_total);
        if (partial || m->critical) {
            keep[nkeep++] = *m;
            memset(m, 0, sizeof(*m));
        } else {
            release_msg(q, m);
        }
    }

    memset(q->msgs, 0, (size_t)q->max_msgs * sizeof(*q->msgs));
    for (i = 0; i < nkeep; i++)
        q->msgs[i] = keep[i];
    q->head = 0;
    q->count = nkeep;
    q->tail = nkeep % q->max_msgs;
    free(keep);
}

net_sendq_t *net_sendq_create(int max_msgs, size_t max_bytes)
{
    net_sendq_t *q;

    if (max_msgs < 1 || max_bytes < 1)
        return NULL;
    q = (net_sendq_t *)calloc(1, sizeof(*q));
    if (!q)
        return NULL;
    q->msgs = (struct net_msg *)calloc((size_t)max_msgs, sizeof(struct net_msg));
    if (!q->msgs) {
        free(q);
        return NULL;
    }
    if (pthread_mutex_init(&q->lock, NULL) != 0) {
        free(q->msgs);
        free(q);
        return NULL;
    }
    q->max_msgs = max_msgs;
    q->max_bytes = max_bytes;
    q->ready = 1;
    return q;
}

void net_sendq_reset(net_sendq_t *q)
{
    if (!q || !q->ready)
        return;
    pthread_mutex_lock(&q->lock);
    reset_locked(q);
    pthread_mutex_unlock(&q->lock);
}

void net_sendq_destroy(net_sendq_t *q)
{
    if (!q)
        return;
    if (q->ready) {
        pthread_mutex_lock(&q->lock);
        reset_locked(q);
        free(q->msgs);
        q->msgs = NULL;
        q->ready = 0;
        pthread_mutex_unlock(&q->lock);
        pthread_mutex_destroy(&q->lock);
    }
    free(q);
}

void net_sendq_set_send_hook(net_sendq_t *q, net_sendq_sendmsg_fn fn, void *user)
{
    if (!q || !q->ready)
        return;
    pthread_mutex_lock(&q->lock);
    q->send_hook = fn;
    q->send_hook_user = user;
    pthread_mutex_unlock(&q->lock);
}

static int room_for_locked(const net_sendq_t *q, size_t bytes, int slots)
{
    if (slots < 1)
        slots = 1;
    if (q->count > q->max_msgs - slots)
        return 0;
    if (bytes > q->max_bytes || q->queued_bytes > q->max_bytes - bytes)
        return 0;
    return 1;
}

int net_sendq_begin_frame(net_sendq_t *q, size_t bytes, int slots, int keyframe)
{
    uint64_t now;
    int rc = NET_SENDQ_OK;

    if (!q || !q->ready)
        return NET_SENDQ_DISCONNECT;
    if (slots < 1)
        slots = 1;
    if (bytes == 0)
        return NET_SENDQ_OK;

    now = net_now_us();
    pthread_mutex_lock(&q->lock);
    q->reserved = 0;

    if (q->fatal) {
        rc = NET_SENDQ_DISCONNECT;
        goto out;
    }

    if (q->dropping && q->drop_since_us != 0 &&
        now - q->drop_since_us > NET_SENDQ_STALL_US) {
        q->fatal = 1;
        q->dropped_frames++;
        rc = NET_SENDQ_DISCONNECT;
        goto out;
    }

    if (bytes > q->max_bytes || slots > q->max_msgs) {
        q->dropping = 1;
        if (q->drop_since_us == 0)
            q->drop_since_us = now;
        if (keyframe)
            q->keyframe_rejects++;
        q->dropped_frames++;
        if (q->keyframe_rejects >= NET_SENDQ_KEYFRAME_REJECTS) {
            q->fatal = 1;
            rc = NET_SENDQ_DISCONNECT;
        } else {
            rc = NET_SENDQ_DROPPED;
        }
        goto out;
    }

    if (q->dropping && !keyframe) {
        q->dropped_frames++;
        rc = NET_SENDQ_DROPPED;
        goto out;
    }

    if (!room_for_locked(q, bytes, slots) && keyframe)
        drop_unsent_media_locked(q);

    if (!room_for_locked(q, bytes, slots)) {
        q->dropping = 1;
        if (q->drop_since_us == 0)
            q->drop_since_us = now;
        if (keyframe)
            q->keyframe_rejects++;
        q->dropped_frames++;
        if (q->keyframe_rejects >= NET_SENDQ_KEYFRAME_REJECTS) {
            q->fatal = 1;
            rc = NET_SENDQ_DISCONNECT;
        } else {
            rc = NET_SENDQ_DROPPED;
        }
        goto out;
    }

    q->dropping = 0;
    q->drop_since_us = 0;
    q->keyframe_rejects = 0;
    q->reserved = bytes;
    rc = NET_SENDQ_OK;
out:
    pthread_mutex_unlock(&q->lock);
    return rc;
}

void net_sendq_end_frame(net_sendq_t *q)
{
    if (!q || !q->ready)
        return;
    pthread_mutex_lock(&q->lock);
    q->reserved = 0;
    pthread_mutex_unlock(&q->lock);
}

static int ensure_room_locked(net_sendq_t *q, size_t total, int critical)
{
    if (q->fatal || !q->ready)
        return NET_SENDQ_DISCONNECT;

    for (;;) {
        int slots_full = (q->count >= q->max_msgs);
        int bytes_full = (total > q->max_bytes) ||
                         (q->queued_bytes > q->max_bytes - total);
        if (!slots_full && !bytes_full)
            return NET_SENDQ_OK;
        if (!critical) {
            if (!q->dropping) {
                q->dropping = 1;
                if (q->drop_since_us == 0)
                    q->drop_since_us = net_now_us();
            }
            q->dropped_frames++;
            return NET_SENDQ_DROPPED;
        }
        {
            int before = q->count;
            size_t before_bytes = q->queued_bytes;
            drop_unsent_media_locked(q);
            if (q->count == before && q->queued_bytes == before_bytes)
                return NET_SENDQ_DISCONNECT;
        }
    }
}

static int commit_locked(net_sendq_t *q, const uint8_t *prefix, size_t prefix_len,
                         uint8_t *owned, net_buf_t *shared, size_t pay_off,
                         size_t pay_len, int critical)
{
    struct net_msg *m;
    size_t total;
    int rc;

    total = prefix_len + pay_len;
    if (total == 0)
        return NET_SENDQ_OK;
    if (shared && (pay_off > shared->len || pay_len > shared->len - pay_off))
        return NET_SENDQ_DISCONNECT;

    rc = ensure_room_locked(q, total, critical);
    if (rc != NET_SENDQ_OK)
        return rc;

    m = &q->msgs[q->tail];
    memset(m, 0, sizeof(*m));
    if (prefix_len > NET_SENDQ_INLINE) {
        m->owned = owned;
    } else if (prefix_len > 0) {
        memcpy(m->inline_buf, prefix, prefix_len);
        m->owned = NULL;
    }
    m->prefix_len = prefix_len;
    m->shared = shared;
    m->pay_off = pay_off;
    m->pay_len = pay_len;
    m->bytes_total = total;
    m->bytes_left = total;
    m->critical = critical ? 1 : 0;
    if (shared)
        net_buf_ref(shared);

    if (q->reserved >= total)
        q->reserved -= total;
    else
        q->reserved = 0;
    q->queued_bytes += total;
    q->tail = (q->tail + 1) % q->max_msgs;
    q->count++;
    return NET_SENDQ_OK;
}

int net_sendq_enqueue_copy(net_sendq_t *q, const void *data, size_t len, int critical)
{
    uint8_t stackbuf[NET_SENDQ_INLINE];
    uint8_t *owned = NULL;
    const uint8_t *prefix;
    int rc;

    if (!q || !q->ready)
        return NET_SENDQ_DISCONNECT;
    if (len == 0)
        return NET_SENDQ_OK;
    if (!data)
        return NET_SENDQ_DISCONNECT;

    if (len > NET_SENDQ_INLINE) {
        owned = (uint8_t *)malloc(len);
        if (!owned)
            return NET_SENDQ_DISCONNECT;
        memcpy(owned, data, len);
        prefix = owned;
    } else {
        memcpy(stackbuf, data, len);
        prefix = stackbuf;
    }

    pthread_mutex_lock(&q->lock);
    rc = commit_locked(q, prefix, len, owned, NULL, 0, 0, critical);
    pthread_mutex_unlock(&q->lock);
    if (rc != NET_SENDQ_OK)
        free(owned);
    return rc;
}

int net_sendq_enqueue_ref(net_sendq_t *q, const void *prefix, size_t prefix_len,
                          net_buf_t *shared, size_t pay_off, size_t pay_len,
                          int critical)
{
    uint8_t stackbuf[NET_SENDQ_INLINE];
    uint8_t *owned = NULL;
    const uint8_t *pref = (const uint8_t *)prefix;
    int rc;

    if (!q || !q->ready)
        return NET_SENDQ_DISCONNECT;
    if (prefix_len > 0 && !prefix)
        return NET_SENDQ_DISCONNECT;
    if (pay_len > 0 && !shared)
        return NET_SENDQ_DISCONNECT;

    if (prefix_len > NET_SENDQ_INLINE) {
        owned = (uint8_t *)malloc(prefix_len);
        if (!owned)
            return NET_SENDQ_DISCONNECT;
        memcpy(owned, prefix, prefix_len);
        pref = owned;
    } else if (prefix_len > 0) {
        memcpy(stackbuf, prefix, prefix_len);
        pref = stackbuf;
    }

    pthread_mutex_lock(&q->lock);
    rc = commit_locked(q, pref, prefix_len, owned, shared, pay_off, pay_len, critical);
    pthread_mutex_unlock(&q->lock);
    if (rc != NET_SENDQ_OK)
        free(owned);
    return rc;
}

void net_sendq_drop_media(net_sendq_t *q)
{
    if (!q || !q->ready)
        return;
    pthread_mutex_lock(&q->lock);
    drop_unsent_media_locked(q);
    pthread_mutex_unlock(&q->lock);
}

struct span_ref {
    int msg_index;
    int which; /* 0 = prefix, 1 = payload */
    size_t len;
};

static uint8_t *prefix_ptr(struct net_msg *m)
{
    if (m->prefix_len > NET_SENDQ_INLINE)
        return m->owned;
    return m->inline_buf;
}

static int collect_spans(net_sendq_t *q, struct iovec *iov, struct span_ref *refs, int max_spans)
{
    int produced = 0;
    int left = q->count;
    int idx = q->head;

    while (left > 0 && produced < max_spans) {
        struct net_msg *m = &q->msgs[idx];
        size_t pref_left = (m->prefix_off < m->prefix_len) ? (m->prefix_len - m->prefix_off) : 0;
        size_t pay_left = (m->pay_sent < m->pay_len) ? (m->pay_len - m->pay_sent) : 0;

        if (pref_left > 0 && produced < max_spans) {
            iov[produced].iov_base = prefix_ptr(m) + m->prefix_off;
            iov[produced].iov_len = pref_left;
            refs[produced].msg_index = idx;
            refs[produced].which = 0;
            refs[produced].len = pref_left;
            produced++;
        }
        if (pay_left > 0 && produced < max_spans && m->shared && m->shared->data) {
            iov[produced].iov_base = m->shared->data + m->pay_off + m->pay_sent;
            iov[produced].iov_len = pay_left;
            refs[produced].msg_index = idx;
            refs[produced].which = 1;
            refs[produced].len = pay_left;
            produced++;
        }
        idx = (idx + 1) % q->max_msgs;
        left--;
    }
    return produced;
}

static void advance_bytes(net_sendq_t *q, const struct span_ref *refs, int nspans, size_t n)
{
    int s;
    size_t left = n;

    for (s = 0; s < nspans && left > 0; s++) {
        struct net_msg *m = &q->msgs[refs[s].msg_index];
        size_t d = refs[s].len < left ? refs[s].len : left;
        if (d > m->bytes_left)
            d = m->bytes_left;
        if (refs[s].which == 0) {
            if (m->prefix_off + d > m->prefix_len)
                d = m->prefix_len - m->prefix_off;
            m->prefix_off += d;
        } else {
            if (m->pay_sent + d > m->pay_len)
                d = m->pay_len - m->pay_sent;
            m->pay_sent += d;
        }
        m->bytes_left -= d;
        if (q->queued_bytes >= d)
            q->queued_bytes -= d;
        else
            q->queued_bytes = 0;
        q->bytes_sent += d;
        left -= d;
    }

    while (q->count > 0 && q->msgs[q->head].bytes_left == 0) {
        struct net_msg *m = &q->msgs[q->head];
        free(m->owned);
        net_buf_unref(m->shared);
        memset(m, 0, sizeof(*m));
        q->head = (q->head + 1) % q->max_msgs;
        q->count--;
    }
}

static ssize_t write_spans(net_sendq_t *q, int fd, const struct iovec *iov, int niov)
{
    ssize_t n;
    size_t offered = 0;
    int i;
    int flags = 0;

    for (i = 0; i < niov; i++)
        offered += iov[i].iov_len;

#ifdef MSG_DONTWAIT
    flags |= MSG_DONTWAIT;
#endif
#ifdef MSG_NOSIGNAL
    flags |= MSG_NOSIGNAL;
#endif

    if (q->send_hook) {
        n = q->send_hook(fd, iov, niov, q->send_hook_user);
    } else {
        struct msghdr mh;
        memset(&mh, 0, sizeof(mh));
        mh.msg_iov = (struct iovec *)iov;
        mh.msg_iovlen = (size_t)niov;
        n = sendmsg(fd, &mh, flags);
    }

    if (n < 0)
        return -1;
    if (n == 0)
        return 0;
    if ((size_t)n < offered)
        q->partial_writes++;
    return n;
}

ssize_t net_sendq_flush(net_sendq_t *q, int fd)
{
    struct iovec iov[NET_SENDQ_IOV_BATCH];
    struct span_ref refs[NET_SENDQ_IOV_BATCH];
    int niov;
    ssize_t n;

    if (!q || !q->ready)
        return -1;

    pthread_mutex_lock(&q->lock);
    if (q->fatal) {
        pthread_mutex_unlock(&q->lock);
        return -1;
    }
    if (q->count == 0) {
        pthread_mutex_unlock(&q->lock);
        return 0;
    }

    niov = collect_spans(q, iov, refs, NET_SENDQ_IOV_BATCH);
    if (niov == 0) {
        pthread_mutex_unlock(&q->lock);
        return 0;
    }

    n = write_spans(q, fd, iov, niov);
    if (n < 0) {
        int err = errno;
        if (would_block(err)) {
            pthread_mutex_unlock(&q->lock);
            return 0;
        }
        q->fatal = 1;
        pthread_mutex_unlock(&q->lock);
        return -1;
    }
    if (n > 0)
        advance_bytes(q, refs, niov, (size_t)n);
    pthread_mutex_unlock(&q->lock);
    return n;
}

ssize_t net_sendq_flush_linear(net_sendq_t *q, net_write_fn fn, void *ctx)
{
    size_t total = 0;

    if (!q || !q->ready || !fn)
        return -1;

    pthread_mutex_lock(&q->lock);
    if (q->fatal) {
        pthread_mutex_unlock(&q->lock);
        return -1;
    }

    while (q->count > 0) {
        struct iovec iov[2];
        struct span_ref refs[2];
        int niov;
        size_t chunk;
        ssize_t n;

        niov = collect_spans(q, iov, refs, 1);
        if (niov == 0)
            break;
        chunk = iov[0].iov_len;
        if (chunk > NET_SENDQ_LINEAR_CHUNK)
            chunk = NET_SENDQ_LINEAR_CHUNK;
        refs[0].len = chunk;

        n = fn(ctx, iov[0].iov_base, chunk);
        if (n < 0) {
            int err = errno;
            if (would_block(err))
                break;
            q->fatal = 1;
            pthread_mutex_unlock(&q->lock);
            return -1;
        }
        if (n == 0)
            break;
        if ((size_t)n < chunk)
            q->partial_writes++;
        advance_bytes(q, refs, 1, (size_t)n);
        total += (size_t)n;
        if ((size_t)n < chunk)
            break;
    }

    pthread_mutex_unlock(&q->lock);
    return (ssize_t)total;
}

static int flag_locked(const net_sendq_t *q, int (*pick)(const net_sendq_t *))
{
    int v;
    net_sendq_t *mut;

    if (!q || !q->ready)
        return 0;
    mut = (net_sendq_t *)q;
    pthread_mutex_lock(&mut->lock);
    v = pick(q);
    pthread_mutex_unlock(&mut->lock);
    return v;
}

static int pick_pending(const net_sendq_t *q)
{
    return q->count > 0;
}

static int pick_fatal(const net_sendq_t *q)
{
    return q->fatal;
}

static int pick_dropping(const net_sendq_t *q)
{
    return q->dropping;
}

int net_sendq_pending(const net_sendq_t *q)
{
    return flag_locked(q, pick_pending);
}

int net_sendq_is_fatal(const net_sendq_t *q)
{
    return flag_locked(q, pick_fatal);
}

int net_sendq_is_dropping(const net_sendq_t *q)
{
    return flag_locked(q, pick_dropping);
}

void net_sendq_get_stats(const net_sendq_t *q, net_sendq_stats_t *out)
{
    net_sendq_t *mut;

    if (!out)
        return;
    memset(out, 0, sizeof(*out));
    if (!q || !q->ready)
        return;
    mut = (net_sendq_t *)q;
    pthread_mutex_lock(&mut->lock);
    out->queued_bytes = q->queued_bytes;
    out->reserved = q->reserved;
    out->depth = q->count;
    out->dropping = q->dropping;
    out->fatal = q->fatal;
    out->keyframe_rejects = q->keyframe_rejects;
    out->dropped_frames = q->dropped_frames;
    out->partial_writes = q->partial_writes;
    out->bytes_sent = q->bytes_sent;
    pthread_mutex_unlock(&mut->lock);
}
