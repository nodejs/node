/*
 * nghttp3
 *
 * Copyright (c) 2019 nghttp3 contributors
 * Copyright (c) 2017 ngtcp2 contributors
 * Copyright (c) 2012 nghttp2 contributors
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
#include "nghttp3_pq.h"

#include <assert.h>

#include "nghttp3_macro.h"

void nghttp3_pq_init(nghttp3_pq *pq, nghttp3_pq_less less,
                     const nghttp3_mem *mem) {
  *pq = (nghttp3_pq){
    .mem = mem,
    .less = less,
  };
}

void nghttp3_pq_free(nghttp3_pq *pq) {
  if (!pq) {
    return;
  }

  nghttp3_mem_free(pq->mem, pq->q);
}

void nghttp3_pq_sift_up(nghttp3_pq *pq, nghttp3_pq_entry *item) {
  nghttp3_pq_entry **q = pq->q;
  nghttp3_pq_less less = pq->less;
  size_t index = item->index;
  size_t parent;

  while (index) {
    parent = (index - 1) / 2;
    if (!less(item, q[parent])) {
      break;
    }

    q[index] = q[parent];
    q[index]->index = index;
    index = parent;
  }

  q[index] = item;
  item->index = index;
}

void nghttp3_pq_sift_down(nghttp3_pq *pq, nghttp3_pq_entry *item) {
  nghttp3_pq_entry **q = pq->q;
  nghttp3_pq_less less = pq->less;
  size_t index = item->index;
  size_t length = pq->length;
  size_t child;

  for (; index < length / 2;) {
    child = index * 2 + 1;
    if (child + 1 < length && less(q[child + 1], q[child])) {
      ++child;
    }

    if (!less(q[child], item)) {
      break;
    }

    q[index] = q[child];
    q[index]->index = index;
    index = child;
  }

  q[index] = item;
  item->index = index;
}

int nghttp3_pq_push(nghttp3_pq *pq, nghttp3_pq_entry *item) {
  if (pq->capacity <= pq->length) {
    void *nq;
    size_t ncapacity;

    ncapacity = nghttp3_max(4, pq->capacity * 2);

    nq = nghttp3_mem_realloc(pq->mem, pq->q,
                             ncapacity * sizeof(nghttp3_pq_entry *));
    if (nq == NULL) {
      return NGHTTP3_ERR_NOMEM;
    }

    pq->capacity = ncapacity;
    pq->q = nq;
  }

  item->index = pq->length;
  ++pq->length;
  nghttp3_pq_sift_up(pq, item);

  return 0;
}

nghttp3_pq_entry *nghttp3_pq_top(const nghttp3_pq *pq) {
  assert(pq->length);
  return pq->q[0];
}

void nghttp3_pq_pop(nghttp3_pq *pq) {
  nghttp3_pq_entry *item;

  assert(pq->length);

  if (--pq->length == 0) {
    return;
  }

  item = pq->q[pq->length];
  item->index = 0;

  nghttp3_pq_sift_down(pq, item);
}

void nghttp3_pq_remove(nghttp3_pq *pq, nghttp3_pq_entry *item) {
  nghttp3_pq_entry *last;

  assert(pq->q[item->index] == item);

  if (item->index == 0) {
    nghttp3_pq_pop(pq);
    return;
  }

  --pq->length;

  if (item->index == pq->length) {
    return;
  }

  last = pq->q[pq->length];
  last->index = item->index;

  if (pq->less(item, last)) {
    nghttp3_pq_sift_down(pq, last);
  } else {
    nghttp3_pq_sift_up(pq, last);
  }
}

int nghttp3_pq_empty(const nghttp3_pq *pq) { return pq->length == 0; }

size_t nghttp3_pq_size(const nghttp3_pq *pq) { return pq->length; }

void nghttp3_pq_clear(nghttp3_pq *pq) { pq->length = 0; }
