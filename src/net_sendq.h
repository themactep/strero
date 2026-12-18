/*
 * net_sendq.h - Bounded non-blocking stream send queue
 *
 * Original MIT-licensed code for Thingino/strero. Queues stream bytes per
 * client and flushes them with sendmsg()/writev() so a partial write resumes
 * instead of tearing a framing boundary, and so a stalled peer cannot block
 * the caller. MSG_ZEROCOPY and memfd_create are intentionally not used.
 *
 * Copyright (C) 2026 Paul Philippov, Thingino Project
 */

#ifndef NET_SENDQ_H
#define NET_SENDQ_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <sys/uio.h>

#define NET_SENDQ_DEFAULT_MSGS 256
#define NET_SENDQ_DEFAULT_BYTES (384u * 1024u)
#define NET_SENDQ_STALL_US (8ull * 1000ull * 1000ull)
#define NET_SENDQ_KEYFRAME_REJECTS 3

enum {
    NET_SENDQ_OK = 0,
    NET_SENDQ_DROPPED = 1,
    NET_SENDQ_DISCONNECT = -1
};

typedef struct net_buf {
    uint8_t *data;
    size_t len;
    int refcount;
} net_buf_t;

typedef struct net_sendq net_sendq_t;

typedef struct net_sendq_stats {
    size_t queued_bytes;
    size_t reserved;
    int depth;
    int dropping;
    int fatal;
    int keyframe_rejects;
    uint64_t dropped_frames;
    uint64_t partial_writes;
    uint64_t bytes_sent;
} net_sendq_stats_t;

/* Optional replacement for sendmsg(), used by tests. Return the byte count
 * accepted, 0 for no progress, or -1 with errno set (EAGAIN/EPIPE/...). */
typedef ssize_t (*net_sendq_sendmsg_fn)(int fd, const struct iovec *iov, int iovcnt,
                                        void *user);

/* Linear writer for stacks that cannot take an iovec (for example TLS).
 * Return bytes written, 0 for no progress, or -1 with errno set. */
typedef ssize_t (*net_write_fn)(void *ctx, const void *buf, size_t len);

net_buf_t *net_buf_create(const void *src, size_t len);
void net_buf_ref(net_buf_t *buf);
void net_buf_unref(net_buf_t *buf);
int net_buf_outstanding(void);

net_sendq_t *net_sendq_create(int max_msgs, size_t max_bytes);
void net_sendq_reset(net_sendq_t *q);
void net_sendq_destroy(net_sendq_t *q);

void net_sendq_set_send_hook(net_sendq_t *q, net_sendq_sendmsg_fn fn, void *user);

/* Reserve room for one frame. keyframe != 0 may discard queued non-critical
 * media so a decoder can resync. A frame that cannot be admitted is dropped
 * until a later keyframe fits. Sustained failure marks the queue fatal. */
int net_sendq_begin_frame(net_sendq_t *q, size_t bytes, int slots, int keyframe);
void net_sendq_end_frame(net_sendq_t *q);

/* Copy bytes into the queue. critical messages are kept when media is dropped. */
int net_sendq_enqueue_copy(net_sendq_t *q, const void *data, size_t len, int critical);

/* Prefix is copied (inline when small). Payload is a slice of a shared buffer. */
int net_sendq_enqueue_ref(net_sendq_t *q, const void *prefix, size_t prefix_len,
                          net_buf_t *shared, size_t pay_off, size_t pay_len,
                          int critical);

/* Drop queued media, keeping an in-flight partial message and critical bytes. */
void net_sendq_drop_media(net_sendq_t *q);

/* Non-blocking flush. Returns bytes written this call, 0 if the socket would
 * block or the queue is empty, -1 if the peer is gone (queue marked fatal). */
ssize_t net_sendq_flush(net_sendq_t *q, int fd);
ssize_t net_sendq_flush_linear(net_sendq_t *q, net_write_fn fn, void *ctx);

int net_sendq_pending(const net_sendq_t *q);
int net_sendq_is_fatal(const net_sendq_t *q);
int net_sendq_is_dropping(const net_sendq_t *q);
void net_sendq_get_stats(const net_sendq_t *q, net_sendq_stats_t *out);

#endif /* NET_SENDQ_H */
