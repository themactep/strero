/*
 * rtsp_tx.c - Per-client non-blocking RTSP/TCP transmit queue
 *
 * Copyright (C) 2026 Paul Philippov, Thingino Project
 */

#include "rtsp_tx.h"

#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>

static int flush_pending_locked(rtsp_client_t *client, net_write_fn tls_write)
{
    for (;;) {
        ssize_t n;

        if (client->socket_fd < 0)
            return -1;
        if (client->use_tls && tls_write)
            n = net_sendq_flush_linear(client->tx, tls_write, client);
        else
            n = net_sendq_flush(client->tx, client->socket_fd);
        if (n < 0)
            return -1;
        if (n == 0)
            return 0;
    }
}

int rtsp_tx_init(rtsp_client_t *client)
{
    if (!client)
        return -1;
    if (!client->tx_lock_ready) {
        if (pthread_mutex_init(&client->tx_lock, NULL) != 0)
            return -1;
        client->tx_lock_ready = 1;
    }
    if (client->tx)
        return 0;
    client->tx = net_sendq_create(NET_SENDQ_DEFAULT_MSGS, NET_SENDQ_DEFAULT_BYTES);
    if (!client->tx)
        return -1;
    return 0;
}

void rtsp_tx_reset(rtsp_client_t *client)
{
    if (!client || !client->tx_lock_ready)
        return;
    pthread_mutex_lock(&client->tx_lock);
    client->tx_frame = NULL;
    client->tx_frame_base = NULL;
    net_sendq_reset(client->tx);
    pthread_mutex_unlock(&client->tx_lock);
}

void rtsp_tx_destroy(rtsp_client_t *client)
{
    if (!client || !client->tx_lock_ready)
        return;
    pthread_mutex_lock(&client->tx_lock);
    client->tx_frame = NULL;
    client->tx_frame_base = NULL;
    pthread_mutex_unlock(&client->tx_lock);
    net_sendq_destroy(client->tx);
    client->tx = NULL;
    pthread_mutex_destroy(&client->tx_lock);
    client->tx_lock_ready = 0;
}

int rtsp_tx_pending(rtsp_client_t *client)
{
    if (!client || !client->tx)
        return 0;
    return net_sendq_pending(client->tx);
}

int rtsp_tx_is_fatal(rtsp_client_t *client)
{
    if (!client || !client->tx)
        return 0;
    return net_sendq_is_fatal(client->tx);
}

int rtsp_tx_begin_frame(rtsp_client_t *client, size_t frame_bytes, int keyframe)
{
    size_t packets;
    size_t need;

    if (!client || !client->tx)
        return NET_SENDQ_DISCONNECT;
    if (client->transport_mode != RTSP_TRANSPORT_TCP)
        return NET_SENDQ_OK;

    packets = frame_bytes / 1200u + 8u;
    if (packets > NET_SENDQ_DEFAULT_MSGS)
        packets = NET_SENDQ_DEFAULT_MSGS;
    need = frame_bytes + packets * 20u;
    return net_sendq_begin_frame(client->tx, need, (int)packets, keyframe);
}

void rtsp_tx_end_frame(rtsp_client_t *client)
{
    if (!client || !client->tx)
        return;
    if (client->transport_mode != RTSP_TRANSPORT_TCP)
        return;
    net_sendq_end_frame(client->tx);
}

int rtsp_tx_enqueue_packet(rtsp_client_t *client, const uint8_t *prefix, size_t prefix_len,
                           const uint8_t *payload, size_t payload_len)
{
    int rc;

    if (!client || !client->tx_lock_ready || !client->tx)
        return NET_SENDQ_DISCONNECT;

    pthread_mutex_lock(&client->tx_lock);
    if (!client->active || client->socket_fd < 0 || client->close_requested) {
        pthread_mutex_unlock(&client->tx_lock);
        return NET_SENDQ_DISCONNECT;
    }

    if (client->tx_frame && client->tx_frame_base && payload && payload_len > 0 &&
        payload >= client->tx_frame_base &&
        (size_t)(payload - client->tx_frame_base) + payload_len <= client->tx_frame->len) {
        size_t off = (size_t)(payload - client->tx_frame_base);
        rc = net_sendq_enqueue_ref(client->tx, prefix, prefix_len, client->tx_frame, off,
                                   payload_len, 0);
    } else {
        size_t total = prefix_len + payload_len;
        uint8_t stackbuf[1500];
        uint8_t *tmp = stackbuf;
        uint8_t *heap = NULL;

        if (total > sizeof(stackbuf)) {
            heap = (uint8_t *)malloc(total);
            if (!heap) {
                pthread_mutex_unlock(&client->tx_lock);
                return NET_SENDQ_DISCONNECT;
            }
            tmp = heap;
        }
        if (prefix_len && prefix)
            memcpy(tmp, prefix, prefix_len);
        if (payload_len && payload)
            memcpy(tmp + prefix_len, payload, payload_len);
        rc = net_sendq_enqueue_copy(client->tx, tmp, total, 0);
        free(heap);
    }
    pthread_mutex_unlock(&client->tx_lock);
    return rc;
}

int rtsp_tx_send_control(rtsp_client_t *client, const void *data, size_t len,
                         net_write_fn tls_write)
{
    int rc;

    if (!client || !client->tx_lock_ready || !client->tx)
        return NET_SENDQ_DISCONNECT;
    if (!data || len == 0)
        return NET_SENDQ_OK;

    pthread_mutex_lock(&client->tx_lock);
    if (client->socket_fd < 0) {
        pthread_mutex_unlock(&client->tx_lock);
        return NET_SENDQ_DISCONNECT;
    }
    rc = net_sendq_enqueue_copy(client->tx, data, len, 1);
    if (rc == NET_SENDQ_OK && flush_pending_locked(client, tls_write) < 0)
        rc = NET_SENDQ_DISCONNECT;
    pthread_mutex_unlock(&client->tx_lock);
    return rc;
}

void rtsp_tx_drop_media(rtsp_client_t *client)
{
    if (!client || !client->tx)
        return;
    net_sendq_drop_media(client->tx);
}

int rtsp_tx_flush(rtsp_client_t *client, net_write_fn tls_write)
{
    int rc;

    if (!client || !client->tx_lock_ready || !client->tx)
        return -1;
    pthread_mutex_lock(&client->tx_lock);
    rc = flush_pending_locked(client, tls_write);
    pthread_mutex_unlock(&client->tx_lock);
    return rc;
}

int rtsp_tx_flush_wait(rtsp_client_t *client, net_write_fn tls_write, int timeout_ms)
{
    int waited = 0;

    if (!client || !client->tx_lock_ready || !client->tx)
        return -1;
    if (timeout_ms < 0)
        timeout_ms = 0;

    while (waited <= timeout_ms) {
        int pending;
        int fd;
        int rc;

        pthread_mutex_lock(&client->tx_lock);
        fd = client->socket_fd;
        rc = 0;
        if (net_sendq_pending(client->tx) && fd >= 0)
            rc = flush_pending_locked(client, tls_write);
        pending = (rc == 0) && net_sendq_pending(client->tx);
        pthread_mutex_unlock(&client->tx_lock);

        if (rc < 0)
            return -1;
        if (!pending)
            return 0;

        {
            struct pollfd pfd;
            int pr;
            pfd.fd = fd;
            pfd.events = POLLOUT;
            pr = poll(&pfd, 1, 5);
            if (pr < 0 && errno != EINTR)
                return -1;
        }
        waited += 5;
    }
    return 0;
}
