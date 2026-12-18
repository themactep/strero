/*
 * rtsp_tx.h - Per-client non-blocking RTSP/TCP transmit queue
 *
 * Media and RTSP control bytes are queued and flushed without blocking the
 * frame distributor. Slow clients drop until the next keyframe or disconnect.
 *
 * Copyright (C) 2026 Paul Philippov, Thingino Project
 */

#ifndef RTSP_TX_H
#define RTSP_TX_H

#include "rtsp_server.h"

int rtsp_tx_init(rtsp_client_t *client);
void rtsp_tx_reset(rtsp_client_t *client);
void rtsp_tx_destroy(rtsp_client_t *client);

int rtsp_tx_pending(rtsp_client_t *client);
int rtsp_tx_is_fatal(rtsp_client_t *client);

/* TCP clients reserve queue space for the frame. UDP clients are admitted. */
int rtsp_tx_begin_frame(rtsp_client_t *client, size_t frame_bytes, int keyframe);
void rtsp_tx_end_frame(rtsp_client_t *client);

/* Queue one interleaved RTP packet. Payload may point into client->tx_frame. */
int rtsp_tx_enqueue_packet(rtsp_client_t *client, const uint8_t *prefix, size_t prefix_len,
                           const uint8_t *payload, size_t payload_len);

int rtsp_tx_send_control(rtsp_client_t *client, const void *data, size_t len,
                         net_write_fn tls_write);
void rtsp_tx_drop_media(rtsp_client_t *client);

/* Flush until the socket would block. 0 = ok (maybe still pending), -1 = fatal. */
int rtsp_tx_flush(rtsp_client_t *client, net_write_fn tls_write);

/* Bounded wait used when a small control response must leave before close. */
int rtsp_tx_flush_wait(rtsp_client_t *client, net_write_fn tls_write, int timeout_ms);

#endif /* RTSP_TX_H */
