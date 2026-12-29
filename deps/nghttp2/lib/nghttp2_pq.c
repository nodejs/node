/*
 * nghttp2 - HTTP/2 C Library
 *
 * Copyright (c) 2012 Tatsuhiro Tsujikawa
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
#include "nghttp2_pq.h"

#include <assert.h>

#include "nghttp2_helper.h"

void nghttp2_pq_init(nghttp2_pq *pq, nghttp2_pq_less less, nghttp2_mem *mem) {
  *pq = (nghttp2_pq){
    .mem = mem,
    .less = less,
  };
}

void nghttp2_pq_free(nghttp2_pq *pq) {
  if (!pq) {
    return;
  }

  nghttp2_mem_free(pq->mem, pq->q);
}

void nghttp2_pq_sift_up(nghttp2_pq *pq, nghttp2_pq_entry *item) {
  nghttp2_pq_entry **q = pq->q;
  nghttp2_pq_less less = pq->less;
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

void nghttp2_pq_sift_down(nghttp2_pq *pq, nghttp2_pq_entry *item) {
  nghttp2_pq_entry **q = pq->q;
  nghttp2_pq_less less = pq->less;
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

int nghttp2_pq_push(nghttp2_pq *pq, nghttp2_pq_entry *item) {
  if (pq->capacity <= pq->length) {
    void *nq;
    size_t ncapacity;

    ncapacity = nghttp2_max_size(4, pq->capacity * 2);

    nq = nghttp2_mem_realloc(pq->mem, pq->q,
                             ncapacity * sizeof(nghttp2_pq_entry *));
    if (nq == NULL) {
      return NGHTTP2_ERR_NOMEM;
    }

    pq->capacity = ncapacity;
    pq->q = nq;
  }

  item->index = pq->length;
  ++pq->length;
  nghttp2_pq_sift_up(pq, item);

  return 0;
}

nghttp2_pq_entry *nghttp2_pq_top(const nghttp2_pq *pq) {
  assert(pq->length);
  return pq->q[0];
}

void nghttp2_pq_pop(nghttp2_pq *pq) {
  nghttp2_pq_entry *item;

  assert(pq->length);

  if (--pq->length == 0) {
    return;
  }

  item = pq->q[pq->length];
  item->index = 0;

  nghttp2_pq_sift_down(pq, item);
}

void nghttp2_pq_remove(nghttp2_pq *pq, nghttp2_pq_entry *item) {
  nghttp2_pq_entry *last;

  assert(pq->q[item->index] == item);

  if (item->index == 0) {
    nghttp2_pq_pop(pq);
    return;
  }

  --pq->length;

  if (item->index == pq->length) {
    return;
  }

  last = pq->q[pq->length];
  last->index = item->index;

  if (pq->less(item, last)) {
    nghttp2_pq_sift_down(pq, last);
  } else {
    nghttp2_pq_sift_up(pq, last);
  }
}

int nghttp2_pq_empty(const nghttp2_pq *pq) { return pq->length == 0; }

size_t nghttp2_pq_size(const nghttp2_pq *pq) { return pq->length; }

void nghttp2_pq_clear(nghttp2_pq *pq) { pq->length = 0; }
