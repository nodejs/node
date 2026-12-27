/*
 * ngtcp2
 *
 * Copyright (c) 2018 ngtcp2 contributors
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
#include "ngtcp2_cc.h"

#include <assert.h>
#include <string.h>

#include "ngtcp2_log.h"
#include "ngtcp2_macro.h"
#include "ngtcp2_mem.h"
#include "ngtcp2_rcvry.h"
#include "ngtcp2_conn_stat.h"
#include "ngtcp2_rst.h"
#include "ngtcp2_unreachable.h"

uint64_t ngtcp2_cc_compute_initcwnd(size_t max_udp_payload_size) {
  size_t n = ngtcp2_max(2 * max_udp_payload_size, 14720);
  return ngtcp2_min(10 * max_udp_payload_size, n);
}

/* NGTCP2_CC_SLOW_START_PACING_GAIN_H is the pacing rate for slow
   start phase. */
#define NGTCP2_CC_SLOW_START_PACING_GAIN_H 200
/* 1.25 is the under-utilization avoidance factor described in
   https://datatracker.ietf.org/doc/html/rfc9002#section-7.7 */
#define NGTCP2_CC_PACING_GAIN_H 125

static void init_pacing_rate(ngtcp2_conn_stat *cstat) {
  assert(cstat->cwnd);

  cstat->pacing_interval_m =
    ngtcp2_max((NGTCP2_MILLISECONDS << 10) * 100 /
                 NGTCP2_CC_SLOW_START_PACING_GAIN_H / cstat->cwnd,
               1);
  cstat->send_quantum = 10 * cstat->max_tx_udp_payload_size;
}

static void set_pacing_rate(ngtcp2_conn_stat *cstat) {
  size_t send_quantum = 64 * 1024;
  uint64_t pacing_gain_h;

  assert(cstat->cwnd);

  if (cstat->cwnd < cstat->ssthresh) {
    pacing_gain_h = NGTCP2_CC_SLOW_START_PACING_GAIN_H;
  } else {
    pacing_gain_h = NGTCP2_CC_PACING_GAIN_H;
  }

  cstat->pacing_interval_m =
    ((cstat->first_rtt_sample_ts == UINT64_MAX ? NGTCP2_MILLISECONDS
                                               : cstat->smoothed_rtt)
     << 10) *
    100 / pacing_gain_h / cstat->cwnd;

  cstat->pacing_interval_m = ngtcp2_max(cstat->pacing_interval_m, 1);

  send_quantum = ngtcp2_min(send_quantum, (size_t)((NGTCP2_MILLISECONDS << 10) /
                                                   cstat->pacing_interval_m));

  cstat->send_quantum =
    ngtcp2_max(send_quantum, 10 * cstat->max_tx_udp_payload_size);
}

ngtcp2_cc_pkt *ngtcp2_cc_pkt_init(ngtcp2_cc_pkt *pkt, int64_t pkt_num,
                                  size_t pktlen, ngtcp2_pktns_id pktns_id,
                                  ngtcp2_tstamp sent_ts, uint64_t lost,
                                  uint64_t tx_in_flight, int is_app_limited) {
  pkt->pkt_num = pkt_num;
  pkt->pktlen = pktlen;
  pkt->pktns_id = pktns_id;
  pkt->sent_ts = sent_ts;
  pkt->lost = lost;
  pkt->tx_in_flight = tx_in_flight;
  pkt->is_app_limited = is_app_limited;

  return pkt;
}

static void reno_cc_reset(ngtcp2_cc_reno *reno, ngtcp2_conn_stat *cstat) {
  reno->pending_add = 0;

  init_pacing_rate(cstat);
}

void ngtcp2_cc_reno_init(ngtcp2_cc_reno *reno, ngtcp2_log *log,
                         ngtcp2_conn_stat *cstat) {
  *reno = (ngtcp2_cc_reno){
    .cc =
      {
        .log = log,
        .on_pkt_acked = ngtcp2_cc_reno_cc_on_pkt_acked,
        .congestion_event = ngtcp2_cc_reno_cc_congestion_event,
        .on_ecn_ce = ngtcp2_cc_reno_cc_congestion_event,
        .on_persistent_congestion = ngtcp2_cc_reno_cc_on_persistent_congestion,
        .reset = ngtcp2_cc_reno_cc_reset,
      },
  };

  reno_cc_reset(reno, cstat);
}

static int in_congestion_recovery(const ngtcp2_conn_stat *cstat,
                                  ngtcp2_tstamp sent_time) {
  return sent_time != UINT64_MAX &&
         cstat->congestion_recovery_start_ts != UINT64_MAX &&
         sent_time <= cstat->congestion_recovery_start_ts;
}

void ngtcp2_cc_reno_cc_on_pkt_acked(ngtcp2_cc *cc, ngtcp2_conn_stat *cstat,
                                    const ngtcp2_cc_pkt *pkt,
                                    ngtcp2_tstamp ts) {
  ngtcp2_cc_reno *reno = ngtcp2_struct_of(cc, ngtcp2_cc_reno, cc);
  uint64_t m;
  (void)ts;

  if (in_congestion_recovery(cstat, pkt->sent_ts) || pkt->is_app_limited) {
    return;
  }

  if (cstat->cwnd < cstat->ssthresh) {
    cstat->cwnd += pkt->pktlen;

    set_pacing_rate(cstat);

    ngtcp2_log_infof(reno->cc.log, NGTCP2_LOG_EVENT_CCA, "pkn=", pkt->pkt_num,
                     " acked, slow start cwnd=", cstat->cwnd);
    return;
  }

  m = cstat->max_tx_udp_payload_size * pkt->pktlen + reno->pending_add;
  reno->pending_add = m % cstat->cwnd;

  cstat->cwnd += m / cstat->cwnd;

  set_pacing_rate(cstat);
}

void ngtcp2_cc_reno_cc_congestion_event(ngtcp2_cc *cc, ngtcp2_conn_stat *cstat,
                                        ngtcp2_tstamp sent_ts,
                                        const ngtcp2_cc_ack *ack,
                                        ngtcp2_tstamp ts) {
  ngtcp2_cc_reno *reno = ngtcp2_struct_of(cc, ngtcp2_cc_reno, cc);
  uint64_t min_cwnd;
  (void)ack;

  if (in_congestion_recovery(cstat, sent_ts)) {
    return;
  }

  cstat->congestion_recovery_start_ts = ts;
  cstat->cwnd >>= NGTCP2_LOSS_REDUCTION_FACTOR_BITS;
  min_cwnd = 2 * cstat->max_tx_udp_payload_size;
  cstat->cwnd = ngtcp2_max(cstat->cwnd, min_cwnd);
  cstat->ssthresh = cstat->cwnd;

  reno->pending_add = 0;

  set_pacing_rate(cstat);

  ngtcp2_log_infof(reno->cc.log, NGTCP2_LOG_EVENT_CCA,
                   "reduce cwnd because of packet loss cwnd=", cstat->cwnd);
}

void ngtcp2_cc_reno_cc_on_persistent_congestion(ngtcp2_cc *cc,
                                                ngtcp2_conn_stat *cstat,
                                                ngtcp2_tstamp ts) {
  (void)cc;
  (void)ts;

  cstat->cwnd = 2 * cstat->max_tx_udp_payload_size;
  cstat->congestion_recovery_start_ts = UINT64_MAX;

  set_pacing_rate(cstat);
}

void ngtcp2_cc_reno_cc_reset(ngtcp2_cc *cc, ngtcp2_conn_stat *cstat,
                             ngtcp2_tstamp ts) {
  ngtcp2_cc_reno *reno = ngtcp2_struct_of(cc, ngtcp2_cc_reno, cc);
  (void)ts;

  reno_cc_reset(reno, cstat);
}

static void cubic_vars_reset(ngtcp2_cubic_vars *v) {
  v->cwnd_prior = 0;
  v->w_max = 0;
  v->k_m = 0;
  v->epoch_start = UINT64_MAX;
  v->w_est = 0;

  v->app_limited_start_ts = UINT64_MAX;
  v->app_limited_duration = 0;
  v->pending_bytes_acked = 0;
  v->pending_est_bytes_acked = 0;
}

static void cubic_cc_reset(ngtcp2_cc_cubic *cubic, ngtcp2_conn_stat *cstat) {
  cubic_vars_reset(&cubic->current);
  cubic_vars_reset(&cubic->undo.v);
  cubic->undo.cwnd = 0;
  cubic->undo.ssthresh = 0;

  cubic->hs.current_round_min_rtt = UINT64_MAX;
  cubic->hs.last_round_min_rtt = UINT64_MAX;
  cubic->hs.curr_rtt = UINT64_MAX;
  cubic->hs.rtt_sample_count = 0;
  cubic->hs.css_baseline_min_rtt = UINT64_MAX;
  cubic->hs.css_round = 0;

  cubic->next_round_delivered = 0;

  init_pacing_rate(cstat);
}

static void cubic_cc_end_app_limited(ngtcp2_cubic_vars *v, ngtcp2_tstamp ts) {
  if (v->app_limited_start_ts == UINT64_MAX) {
    return;
  }

  v->app_limited_duration += ts - v->app_limited_start_ts;
  v->app_limited_start_ts = UINT64_MAX;
}

static void cubic_cc_on_pkt_sent(ngtcp2_cc *cc, ngtcp2_conn_stat *cstat,
                                 const ngtcp2_cc_pkt *pkt) {
  ngtcp2_cc_cubic *cubic = ngtcp2_struct_of(cc, ngtcp2_cc_cubic, cc);
  ngtcp2_cubic_vars *v = &cubic->current;
  ngtcp2_tstamp idle_start_ts;
  size_t i;

  if (cstat->bytes_in_flight || v->epoch_start == UINT64_MAX) {
    return;
  }

  /* This send ends a gap with no packets in flight.  Start at the
     last delivery or send, whichever is later, and merge any pause
     already observed while processing ACKs. */
  idle_start_ts = ngtcp2_max(cubic->rst->delivered_ts, v->epoch_start);
  for (i = NGTCP2_PKTNS_ID_INITIAL; i < NGTCP2_PKTNS_ID_MAX; ++i) {
    if (cstat->last_tx_pkt_ts[i] != UINT64_MAX) {
      idle_start_ts = ngtcp2_max(idle_start_ts, cstat->last_tx_pkt_ts[i]);
    }
  }

  v->app_limited_start_ts = ngtcp2_min(v->app_limited_start_ts, idle_start_ts);
  cubic_cc_end_app_limited(v, pkt->sent_ts);
}

static int cubic_cc_on_loss_recovery_start(ngtcp2_cc *cc,
                                           ngtcp2_conn_stat *cstat,
                                           ngtcp2_tstamp sent_ts) {
  ngtcp2_cc_cubic *cubic = ngtcp2_struct_of(cc, ngtcp2_cc_cubic, cc);

  if (in_congestion_recovery(cstat, sent_ts)) {
    return 0;
  }

  cubic->undo.v = cubic->current;
  cubic->undo.cwnd = cstat->cwnd;
  cubic->undo.ssthresh = cstat->ssthresh;

  return 1;
}

void ngtcp2_cc_cubic_init(ngtcp2_cc_cubic *cubic, ngtcp2_log *log,
                          ngtcp2_conn_stat *cstat, ngtcp2_rst *rst) {
  *cubic = (ngtcp2_cc_cubic){
    .cc =
      {
        .log = log,
        .on_ack_recv = ngtcp2_cc_cubic_cc_on_ack_recv,
        .on_pkt_sent = cubic_cc_on_pkt_sent,
        .on_loss_recovery_start = cubic_cc_on_loss_recovery_start,
        .congestion_event = ngtcp2_cc_cubic_cc_congestion_event,
        .on_ecn_ce = ngtcp2_cc_cubic_cc_congestion_event,
        .on_spurious_congestion = ngtcp2_cc_cubic_cc_on_spurious_congestion,
        .on_persistent_congestion = ngtcp2_cc_cubic_cc_on_persistent_congestion,
        .reset = ngtcp2_cc_cubic_cc_reset,
      },
    .rst = rst,
  };

  cubic_cc_reset(cubic, cstat);
}

uint64_t ngtcp2_cbrt(uint64_t n) {
  size_t s;
  uint64_t y = 0;
  uint64_t b;

  for (s = 63; s > 0; s -= 3) {
    y <<= 1;
    b = 3 * y * (y + 1) + 1;
    if ((n >> s) >= b) {
      n -= b << s;
      y++;
    }
  }

  y <<= 1;
  b = 3 * y * (y + 1) + 1;
  if (n >= b) {
    y++;
  }

  return y;
}

/* RFC 9406 HyStart++ constants */
#define NGTCP2_HS_MIN_RTT_THRESH (4 * NGTCP2_MILLISECONDS)
#define NGTCP2_HS_MAX_RTT_THRESH (16 * NGTCP2_MILLISECONDS)
#define NGTCP2_HS_MIN_RTT_DIVISOR 8
#define NGTCP2_HS_N_RTT_SAMPLE 8
#define NGTCP2_HS_CSS_GROWTH_DIVISOR 4
#define NGTCP2_HS_CSS_ROUNDS 5

static uint64_t cubic_cc_compute_w_cubic(ngtcp2_cc_cubic *cubic,
                                         const ngtcp2_conn_stat *cstat,
                                         ngtcp2_tstamp ts) {
  ngtcp2_duration t = ts - cubic->current.epoch_start;
  uint64_t tx_m = (t << 10) / NGTCP2_SECONDS;
  int neg = tx_m < cubic->current.k_m;
  uint64_t time_delta_m;
  uint64_t delta;

  /* Avoid signed bit-shift */
  if (neg) {
    time_delta_m = cubic->current.k_m - tx_m;
  } else {
    time_delta_m = tx_m - cubic->current.k_m;
  }

  time_delta_m = ngtcp2_min(time_delta_m, 3600 << 10);

  delta = ((((time_delta_m * time_delta_m) >> 10) * time_delta_m) >> 10) *
          cstat->max_tx_udp_payload_size * 4 / 10;
  delta >>= 10;

  if (neg) {
    if (cubic->current.w_max < delta) {
      /* Negative w_cubic is not interesting. */
      return 0;
    }

    return cubic->current.w_max - delta;
  }

  return cubic->current.w_max + delta;
}

void ngtcp2_cc_cubic_cc_on_ack_recv(ngtcp2_cc *cc, ngtcp2_conn_stat *cstat,
                                    const ngtcp2_cc_ack *ack,
                                    ngtcp2_tstamp ts) {
  ngtcp2_cc_cubic *cubic = ngtcp2_struct_of(cc, ngtcp2_cc_cubic, cc);
  uint64_t w_cubic, w_cubic_next;
  uint64_t target, m;
  uint64_t bytes_acked;
  ngtcp2_duration rtt_thresh;
  int round_start;
  int is_app_limited =
    cubic->rst->rs.is_app_limited && !cubic->rst->is_cwnd_limited;
  uint64_t weight;

  if (ack->bytes_delivered == 0 ||
      in_congestion_recovery(cstat, ack->latest_acked_pkt_sent_ts)) {
    return;
  }

  round_start = ack->pkt_delivered >= cubic->next_round_delivered;
  if (round_start) {
    cubic->next_round_delivered = cubic->rst->delivered;

    cubic->rst->is_cwnd_limited = 0;
  }

  if (cstat->cwnd < cstat->ssthresh) {
    /* slow-start */
    if (!is_app_limited) {
      if (cubic->hs.css_round && cstat->ssthresh == UINT64_MAX) {
        cstat->cwnd += ack->bytes_delivered / NGTCP2_HS_CSS_GROWTH_DIVISOR;
      } else {
        cstat->cwnd += ack->bytes_delivered;
      }

      set_pacing_rate(cstat);

      ngtcp2_log_infof(cubic->cc.log, NGTCP2_LOG_EVENT_CCA,
                       ack->bytes_delivered,
                       " bytes acked, slow start cwnd=", cstat->cwnd);
    }

    if (cstat->ssthresh != UINT64_MAX) {
      return;
    }

    if (round_start) {
      cubic->hs.last_round_min_rtt = cubic->hs.current_round_min_rtt;
      cubic->hs.current_round_min_rtt = UINT64_MAX;
      cubic->hs.rtt_sample_count = 0;

      if (cubic->hs.css_round) {
        ++cubic->hs.css_round;
      }
    }

    if (ack->rtt != UINT64_MAX) {
      cubic->hs.current_round_min_rtt =
        ngtcp2_min(cubic->hs.current_round_min_rtt, ack->rtt);
      ++cubic->hs.rtt_sample_count;
    }

    if (cubic->hs.css_round) {
      if (cubic->hs.rtt_sample_count >= NGTCP2_HS_N_RTT_SAMPLE &&
          cubic->hs.current_round_min_rtt < cubic->hs.css_baseline_min_rtt) {
        cubic->hs.css_baseline_min_rtt = UINT64_MAX;
        cubic->hs.css_round = 0;
        return;
      }

      /* css_round includes the round currently in progress. */
      if (cubic->hs.css_round > NGTCP2_HS_CSS_ROUNDS) {
        ngtcp2_log_info(cubic->cc.log, NGTCP2_LOG_EVENT_CCA,
                        "HyStart++ exit slow start");

        cubic->current.epoch_start = ts;
        cubic->current.w_max = cstat->cwnd;
        cstat->ssthresh = cstat->cwnd;
        cubic->current.cwnd_prior = cstat->cwnd;
        cubic->current.w_est = cstat->cwnd;

        set_pacing_rate(cstat);
      }

      return;
    }

    if (cubic->hs.rtt_sample_count >= NGTCP2_HS_N_RTT_SAMPLE &&
        cubic->hs.current_round_min_rtt != UINT64_MAX &&
        cubic->hs.last_round_min_rtt != UINT64_MAX) {
      rtt_thresh = ngtcp2_max(
        NGTCP2_HS_MIN_RTT_THRESH,
        ngtcp2_min(cubic->hs.last_round_min_rtt / NGTCP2_HS_MIN_RTT_DIVISOR,
                   NGTCP2_HS_MAX_RTT_THRESH));

      if (cubic->hs.current_round_min_rtt >=
          cubic->hs.last_round_min_rtt + rtt_thresh) {
        cubic->hs.css_baseline_min_rtt = cubic->hs.current_round_min_rtt;
        cubic->hs.css_round = 1;
      }
    }

    return;
  }

  /* congestion avoidance */
  if (cubic->current.epoch_start == UINT64_MAX) {
    cubic->current.epoch_start = ts;

    if (cubic->current.w_max == 0) {
      /* Persistent congestion resets these values except for ssthresh.
         Do the same like when exiting slow start with HyStart++. */
      cubic->current.epoch_start = ts;
      cubic->current.w_max = cstat->cwnd;
      cubic->current.k_m = 0;

      if (cubic->current.cwnd_prior == 0) {
        cubic->current.cwnd_prior = cstat->cwnd;
      }

      cubic->current.w_est = cstat->cwnd;
    }
  }

  if (is_app_limited) {
    if (cubic->current.app_limited_start_ts == UINT64_MAX) {
      cubic->current.app_limited_start_ts = ts;
    }

    return;
  }

  cubic_cc_end_app_limited(&cubic->current, ts);

  w_cubic = cubic_cc_compute_w_cubic(cubic, cstat,
                                     ts - cubic->current.app_limited_duration);
  w_cubic_next = cubic_cc_compute_w_cubic(
    cubic, cstat,
    ts - cubic->current.app_limited_duration + cstat->smoothed_rtt);

  if (w_cubic_next < cstat->cwnd) {
    target = cstat->cwnd;
  } else if (2 * w_cubic_next > 3 * cstat->cwnd) {
    target = cstat->cwnd * 3 / 2;
  } else {
    target = w_cubic_next;
  }

  weight = cubic->current.w_est < cubic->current.cwnd_prior ? 9 : 17;
  m = cubic->current.pending_est_bytes_acked +
      weight * ack->bytes_delivered * cstat->max_tx_udp_payload_size;

  cubic->current.pending_est_bytes_acked = m % (17 * cstat->cwnd);
  cubic->current.w_est += m / (17 * cstat->cwnd);

  if (cubic->current.w_est > w_cubic) {
    cstat->cwnd = ngtcp2_max(cstat->cwnd, cubic->current.w_est);
  } else {
    bytes_acked = (target - cstat->cwnd) * ack->bytes_delivered;
    m = (bytes_acked + cubic->current.pending_bytes_acked) / cstat->cwnd;

    cubic->current.pending_bytes_acked += bytes_acked;
    cubic->current.pending_bytes_acked -= m * cstat->cwnd;

    assert(cubic->current.pending_bytes_acked < cstat->cwnd);

    cstat->cwnd += m;
  }

  set_pacing_rate(cstat);

  ngtcp2_log_infof(cubic->cc.log, NGTCP2_LOG_EVENT_CCA, ack->bytes_delivered,
                   " bytes acked, cubic-ca cwnd=", cstat->cwnd,
                   " k_m=", cubic->current.k_m, " target=", target,
                   " w_est=", cubic->current.w_est);
}

static uint64_t compute_k_radicand(uint64_t cwnd_delta,
                                   size_t max_udp_payload_size) {
  const uint64_t scale = 5ULL << 29;
  uint64_t q = cwnd_delta / max_udp_payload_size;
  uint64_t r = cwnd_delta % max_udp_payload_size;

  return q * scale + r * scale / max_udp_payload_size;
}

void ngtcp2_cc_cubic_cc_congestion_event(ngtcp2_cc *cc, ngtcp2_conn_stat *cstat,
                                         ngtcp2_tstamp sent_ts,
                                         const ngtcp2_cc_ack *ack,
                                         ngtcp2_tstamp ts) {
  ngtcp2_cc_cubic *cubic = ngtcp2_struct_of(cc, ngtcp2_cc_cubic, cc);
  uint64_t flight_size;
  uint64_t cwnd_delta;

  if (in_congestion_recovery(cstat, sent_ts)) {
    return;
  }

  cstat->congestion_recovery_start_ts = ts;

  cubic->current.epoch_start = UINT64_MAX;
  cubic->current.app_limited_start_ts = UINT64_MAX;
  cubic->current.app_limited_duration = 0;
  cubic->current.pending_bytes_acked = 0;
  cubic->current.pending_est_bytes_acked = 0;

  if (cstat->cwnd < cubic->current.w_max) {
    cubic->current.w_max = cstat->cwnd * 17 / 20;
  } else {
    cubic->current.w_max = cstat->cwnd;
  }

  cubic->current.w_max =
    ngtcp2_max(cubic->current.w_max, 2 * cstat->max_tx_udp_payload_size);

  cstat->ssthresh = cstat->cwnd * 7 / 10;

  if (cubic->rst->rs.delivered * 2 < cstat->cwnd) {
    flight_size = cstat->bytes_in_flight + ack->bytes_lost;
    cstat->ssthresh = ngtcp2_min(
      cstat->ssthresh, ngtcp2_max(cubic->rst->rs.delivered, flight_size));
  }

  cstat->ssthresh =
    ngtcp2_max(cstat->ssthresh, 2 * cstat->max_tx_udp_payload_size);

  cubic->current.cwnd_prior = cstat->cwnd;
  cstat->cwnd = cstat->ssthresh;

  cubic->current.w_est = cstat->cwnd;

  assert(cubic->current.w_max >= cstat->cwnd);

  cwnd_delta = cubic->current.w_max - cstat->cwnd;

  cubic->current.k_m =
    ngtcp2_cbrt(compute_k_radicand(cwnd_delta, cstat->max_tx_udp_payload_size));

  set_pacing_rate(cstat);

  ngtcp2_log_infof(cubic->cc.log, NGTCP2_LOG_EVENT_CCA,
                   "reduce cwnd because of packet loss cwnd=", cstat->cwnd);
}

void ngtcp2_cc_cubic_cc_on_spurious_congestion(ngtcp2_cc *cc,
                                               ngtcp2_conn_stat *cstat,
                                               ngtcp2_tstamp ts) {
  ngtcp2_cc_cubic *cubic = ngtcp2_struct_of(cc, ngtcp2_cc_cubic, cc);
  (void)ts;

  cstat->congestion_recovery_start_ts = UINT64_MAX;

  if (cstat->cwnd < cubic->undo.cwnd) {
    cubic->current = cubic->undo.v;
    cstat->cwnd = cubic->undo.cwnd;
    cstat->ssthresh = cubic->undo.ssthresh;

    set_pacing_rate(cstat);

    ngtcp2_log_infof(cubic->cc.log, NGTCP2_LOG_EVENT_CCA,
                     "spurious congestion is detected and congestion state is "
                     "restored cwnd=",
                     cstat->cwnd);
  }

  cubic_vars_reset(&cubic->undo.v);
  cubic->undo.cwnd = 0;
  cubic->undo.ssthresh = 0;
}

void ngtcp2_cc_cubic_cc_on_persistent_congestion(ngtcp2_cc *cc,
                                                 ngtcp2_conn_stat *cstat,
                                                 ngtcp2_tstamp ts) {
  ngtcp2_cc_cubic *cubic = ngtcp2_struct_of(cc, ngtcp2_cc_cubic, cc);
  uint64_t cwnd_prior = cubic->current.cwnd_prior;
  (void)ts;

  cubic_cc_reset(cubic, cstat);
  cubic->current.cwnd_prior = cwnd_prior;

  cstat->cwnd = 2 * cstat->max_tx_udp_payload_size;
  cstat->congestion_recovery_start_ts = UINT64_MAX;

  set_pacing_rate(cstat);
}

void ngtcp2_cc_cubic_cc_reset(ngtcp2_cc *cc, ngtcp2_conn_stat *cstat,
                              ngtcp2_tstamp ts) {
  ngtcp2_cc_cubic *cubic = ngtcp2_struct_of(cc, ngtcp2_cc_cubic, cc);
  (void)ts;

  cubic_cc_reset(cubic, cstat);
}
