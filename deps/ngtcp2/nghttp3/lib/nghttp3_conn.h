/*
 * nghttp3
 *
 * Copyright (c) 2019 nghttp3 contributors
 *
 * Permission is hereby granted, free of charge, to any person obtaining
 * a copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sublicense, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice shall be
 * included in all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE
 * LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION
 * OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION
 * WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */
#ifndef NGHTTP3_CONN_H
#define NGHTTP3_CONN_H

#ifdef HAVE_CONFIG_H
#  include <config.h>
#endif /* defined(HAVE_CONFIG_H) */

#include <nghttp3/nghttp3.h>

#include "nghttp3_stream.h"
#include "nghttp3_map.h"
#include "nghttp3_qpack.h"
#include "nghttp3_tnode.h"
#include "nghttp3_idtr.h"
#include "nghttp3_gaptr.h"
#include "nghttp3_ratelim.h"

/* NGHTTP3_QPACK_ENCODER_MAX_TABLE_CAPACITY is the maximum dynamic
   table size for QPACK encoder. */
#define NGHTTP3_QPACK_ENCODER_MAX_TABLE_CAPACITY 16384

/* NGHTTP3_QPACK_ENCODER_MAX_BLOCK_STREAMS is the maximum number of
   blocked streams for QPACK encoder. */
#define NGHTTP3_QPACK_ENCODER_MAX_BLOCK_STREAMS 100

/* NGHTTP3_CONN_FLAG_NONE indicates that no flag is set. */
#define NGHTTP3_CONN_FLAG_NONE 0x0000U
/* NGHTTP3_CONN_FLAG_SETTINGS_RECVED is set when SETTINGS frame has
   been received. */
#define NGHTTP3_CONN_FLAG_SETTINGS_RECVED 0x0001U
/* NGHTTP3_CONN_FLAG_CONTROL_OPENED is set when a control stream has
   opened. */
#define NGHTTP3_CONN_FLAG_CONTROL_OPENED 0x0002U
/* NGHTTP3_CONN_FLAG_QPACK_ENCODER_OPENED is set when a QPACK encoder
   stream has opened. */
#define NGHTTP3_CONN_FLAG_QPACK_ENCODER_OPENED 0x0004U
/* NGHTTP3_CONN_FLAG_QPACK_DECODER_OPENED is set when a QPACK decoder
   stream has opened. */
#define NGHTTP3_CONN_FLAG_QPACK_DECODER_OPENED 0x0008U
/* NGHTTP3_CONN_FLAG_SHUTDOWN_COMMENCED is set when graceful shutdown
   has started. */
#define NGHTTP3_CONN_FLAG_SHUTDOWN_COMMENCED 0x0010U
/* NGHTTP3_CONN_FLAG_GOAWAY_RECVED indicates that GOAWAY frame has
   received. */
#define NGHTTP3_CONN_FLAG_GOAWAY_RECVED 0x0020U
/* NGHTTP3_CONN_FLAG_GOAWAY_QUEUED indicates that GOAWAY frame has
   been submitted for transmission. */
#define NGHTTP3_CONN_FLAG_GOAWAY_QUEUED 0x0040U

typedef struct nghttp3_chunk {
  nghttp3_opl_entry oplent;
} nghttp3_chunk;

nghttp3_objalloc_decl(chunk, nghttp3_chunk, oplent)

struct nghttp3_conn {
  nghttp3_objalloc out_chunk_objalloc;
  nghttp3_objalloc stream_objalloc;
  nghttp3_callbacks callbacks;
  nghttp3_map streams;
  nghttp3_qpack_decoder qdec;
  nghttp3_qpack_encoder qenc;
  nghttp3_pq qpack_blocked_streams;
  /* qpack_blocked_streams_cancelled is the number of streams in
     qpack_blocked_streams for which QPACK Stream Cancellation has
     been sent.  A remote endpoint no longer counts them as blocked
     streams. */
  size_t qpack_blocked_streams_cancelled;
  nghttp3_ratelim glitch_rlim;
  nghttp3_sched sched[NGHTTP3_URGENCY_LEVELS];
  const nghttp3_mem *mem;
  void *user_data;
  int server;
  uint16_t flags;

  struct {
    /* origin_list contains the shallow copy of
       nghttp3_settings.origin_list passed from an application if this
       object is initialized as server.  settings.origin_list may
       point to the address of this field. */
    nghttp3_vec origin_list;
    nghttp3_settings settings;
    struct {
      /* max_pushes is the number of push IDs that local endpoint can
         issue.  This field is used by server only and used just for
         validation */
      uint64_t max_pushes;
    } uni;
  } local;

  struct {
    struct {
      nghttp3_idtr idtr;
      /* max_client_streams is the cumulative number of client
         initiated bidirectional stream ID the remote endpoint can
         issue.  This field is used on server side only. */
      uint64_t max_client_streams;
      /* num_streams is the number of client initiated bidirectional
         streams that are currently open.  This field is for server
         use only. */
      size_t num_streams;
      /* max_concurrent_streams is the maximum number of bidirectional
         streams that the remote endpoint can create concurrently. */
      size_t max_concurrent_streams;
    } bidi;
    nghttp3_proto_settings settings;
  } remote;

  struct {
    /* goaway_id is the latest ID received in GOAWAY frame. */
    int64_t goaway_id;

    int64_t max_stream_id_bidi;

    union {
      struct {
        /* pri_fieldbuf is a buffer to store incoming Priority Field Value
           in PRIORITY_UPDATE frame. */
        uint8_t pri_fieldbuf[8];
        /* pri_fieldlen is the number of bytes written into
           pri_fieldbuf. */
        size_t pri_fieldbuflen;
      };
      /* ORIGIN frame */
      struct {
        /* originlen_offset is the offset to Origin-Len that is going
           to be added to originlen.  If this value equals
           sizeof(originlen), Origin-Len is fully read, and the length
           of ASCII-Origin is determined. */
        size_t originlen_offset;
        /* originlen is Origin-Len of ASCII-Origin currently read. */
        uint16_t originlen;
      };
    };

    /* originbuf points to the buffer that contains ASCII-Origin that
       is not fully available in a single input buffer.  If it is
       fully available in the input buffer, it is emitted to an
       application without using this field.  Otherwise, partial
       ASCII-Origin is copied to this field, and the complete
       ASCII-Origin is emitted when the assembly finishes. */
    uint8_t *originbuf;
    /* originbuflen is the length of bytes written to originbuf. */
    size_t originbuflen;
  } rx;

  struct {
    struct {
      nghttp3_buf rbuf;
      nghttp3_buf ebuf;
      /* blocked_streams contains the streams that are blocked by
         QPACK encoder stream.  To avoid the deadlock due to the
         connection flow control if the remote endpoint does not
         extend it while buffering stream data, we need to send QPACK
         encoder stream before stream data. */
      nghttp3_pq blocked_streams;
    } qpack;
    nghttp3_stream *ctrl;
    nghttp3_stream *qenc;
    nghttp3_stream *qdec;
    nghttp3_stream *strmq_head;
    nghttp3_stream **strmq_tail;
    /* goaway_id is the latest ID sent in GOAWAY frame. */
    int64_t goaway_id;
  } tx;
};

nghttp3_stream *nghttp3_conn_find_stream(const nghttp3_conn *conn,
                                         int64_t stream_id);

int nghttp3_conn_create_stream(nghttp3_conn *conn, nghttp3_stream **pstream,
                               int64_t stream_id);

nghttp3_ssize nghttp3_conn_read_bidi(nghttp3_conn *conn, size_t *pnproc,
                                     nghttp3_stream *stream, const uint8_t *src,
                                     size_t srclen, int fin, nghttp3_tstamp ts);

nghttp3_ssize nghttp3_conn_read_uni(nghttp3_conn *conn, nghttp3_stream *stream,
                                    const uint8_t *src, size_t srclen, int fin,
                                    nghttp3_tstamp ts);

nghttp3_ssize nghttp3_conn_read_control(nghttp3_conn *conn,
                                        nghttp3_stream *stream,
                                        const uint8_t *src, size_t srclen,
                                        nghttp3_tstamp ts);

nghttp3_ssize nghttp3_conn_read_qpack_encoder(nghttp3_conn *conn,
                                              const uint8_t *src, size_t srclen,
                                              nghttp3_tstamp ts);

nghttp3_ssize nghttp3_conn_read_qpack_decoder(nghttp3_conn *conn,
                                              const uint8_t *src,
                                              size_t srclen);

nghttp3_ssize nghttp3_conn_on_data(nghttp3_conn *conn, nghttp3_stream *stream,
                                   const uint8_t *data, size_t datalen);

int nghttp3_conn_on_priority_update(nghttp3_conn *conn,
                                    const nghttp3_frame_priority_update *fr);

nghttp3_ssize nghttp3_conn_on_headers(nghttp3_conn *conn,
                                      nghttp3_stream *stream,
                                      const uint8_t *data, size_t datalen,
                                      int fin, nghttp3_tstamp ts);

int nghttp3_conn_on_settings_entry_received(nghttp3_conn *conn,
                                            const nghttp3_frame_settings *fr);

int nghttp3_conn_on_settings_received(nghttp3_conn *conn);

int nghttp3_conn_qpack_blocked_streams_push(nghttp3_conn *conn,
                                            nghttp3_stream *stream);

void nghttp3_conn_qpack_blocked_streams_pop(nghttp3_conn *conn);

void nghttp3_conn_qpack_blocked_streams_remove(nghttp3_conn *conn,
                                               nghttp3_stream *stream);

int nghttp3_conn_qenc_blocked_streams_push(nghttp3_conn *conn,
                                           nghttp3_stream *stream);

void nghttp3_conn_qenc_blocked_streams_pop(nghttp3_conn *conn);

void nghttp3_conn_qenc_blocked_streams_remove(nghttp3_conn *conn,
                                              nghttp3_stream *stream);

int nghttp3_conn_unblock_qenc_blocked_streams(nghttp3_conn *conn);

int nghttp3_conn_schedule_stream(nghttp3_conn *conn, nghttp3_stream *stream);

int nghttp3_conn_ensure_stream_scheduled(nghttp3_conn *conn,
                                         nghttp3_stream *stream);

void nghttp3_conn_unschedule_stream(nghttp3_conn *conn, nghttp3_stream *stream);

int nghttp3_conn_reject_stream(nghttp3_conn *conn, nghttp3_stream *stream);

int nghttp3_conn_abort_stream(nghttp3_conn *conn, nghttp3_stream *stream,
                              uint64_t error_code);

/*
 * nghttp3_conn_get_next_tx_stream returns next stream to send.  It
 * returns NULL if there is no such stream.
 */
nghttp3_stream *nghttp3_conn_get_next_tx_stream(nghttp3_conn *conn);

void nghttp3_conn_strmq_push(nghttp3_conn *conn, nghttp3_stream *stream);

void nghttp3_conn_strmq_remove(nghttp3_conn *conn, nghttp3_stream *stream);

int nghttp3_conn_open_wt_session(nghttp3_conn *conn, nghttp3_stream *stream);

int nghttp3_conn_on_wt_stream(nghttp3_conn *conn, nghttp3_stream *stream,
                              int64_t session_id);

nghttp3_ssize nghttp3_conn_read_wt_stream_uni(nghttp3_conn *conn,
                                              nghttp3_stream *stream,
                                              const uint8_t *src, size_t srclen,
                                              int fin, nghttp3_tstamp ts);

int nghttp3_conn_on_wt_session_confirmed(nghttp3_conn *conn,
                                         nghttp3_stream *wt_ctrl_stream,
                                         nghttp3_tstamp ts);

int nghttp3_conn_process_blocked_wt_stream_data(nghttp3_conn *conn,
                                                nghttp3_stream *stream,
                                                nghttp3_tstamp ts);

int nghttp3_conn_shutdown_wt_session(nghttp3_conn *conn,
                                     nghttp3_stream *wt_ctrl_stream,
                                     uint64_t error_code);

int nghttp3_conn_shutdown_all_wt_data_streams(nghttp3_conn *conn,
                                              nghttp3_stream *wt_ctrl_stream,
                                              uint64_t error_code);

int nghttp3_conn_shutdown_wt_data_stream(nghttp3_conn *conn,
                                         nghttp3_stream *stream,
                                         uint64_t error_code);

int nghttp3_conn_read_wt_ctrl_stream(nghttp3_conn *conn,
                                     const nghttp3_stream *stream,
                                     const uint8_t *src, size_t srclen);

#endif /* !defined(NGHTTP3_CONN_H) */
