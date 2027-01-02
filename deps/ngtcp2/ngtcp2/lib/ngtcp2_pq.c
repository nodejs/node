/*
 * ngtcp2
 *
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
#include "ngtcp2_pq.h"

#include <assert.h>

#include "ngtcp2_macro.h"

void ngtcp2_pq_init(ngtcp2_pq *pq, ngtcp2_pq_less less, const ngtcp2_mem *mem) {
  *pq = (ngtcp2_pq){
    .mem = mem,
    .less = less,
  };
}

void ngtcp2_pq_free(ngtcp2_pq *pq) {
  if (!pq) {
    return;
  }

  ngtcp2_mem_free(pq->mem, pq->q);
}

void ngtcp2_pq_sift_up(ngtcp2_pq *pq, ngtcp2_pq_entry *item) {
  ngtcp2_pq_entry **q = pq->q;
  ngtcp2_pq_less less = pq->less;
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

void ngtcp2_pq_sift_down(ngtcp2_pq *pq, ngtcp2_pq_entry *item) {
  ngtcp2_pq_entry **q = pq->q;
  ngtcp2_pq_less less = pq->less;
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

int ngtcp2_pq_push(ngtcp2_pq *pq, ngtcp2_pq_entry *item) {
  if (pq->capacity <= pq->length) {
    void *nq;
    size_t ncapacity;

    ncapacity = ngtcp2_max(4, pq->capacity * 2);

    nq =
      ngtcp2_mem_realloc(pq->mem, pq->q, ncapacity * sizeof(ngtcp2_pq_entry *));
    if (nq == NULL) {
      return NGTCP2_ERR_NOMEM;
    }

    pq->capacity = ncapacity;
    pq->q = nq;
  }

  item->index = pq->length;
  ++pq->length;
  ngtcp2_pq_sift_up(pq, item);

  return 0;
}

ngtcp2_pq_entry *ngtcp2_pq_top(const ngtcp2_pq *pq) {
  assert(pq->length);
  return pq->q[0];
}

void ngtcp2_pq_pop(ngtcp2_pq *pq) {
  ngtcp2_pq_entry *item;

  assert(pq->length);

  if (--pq->length == 0) {
    return;
  }

  item = pq->q[pq->length];
  item->index = 0;

  ngtcp2_pq_sift_down(pq, item);
}

void ngtcp2_pq_remove(ngtcp2_pq *pq, ngtcp2_pq_entry *item) {
  ngtcp2_pq_entry *last;

  assert(pq->q[item->index] == item);

  if (item->index == 0) {
    ngtcp2_pq_pop(pq);
    return;
  }

  --pq->length;

  if (item->index == pq->length) {
    return;
  }

  last = pq->q[pq->length];
  last->index = item->index;

  if (pq->less(item, last)) {
    ngtcp2_pq_sift_down(pq, last);
  } else {
    ngtcp2_pq_sift_up(pq, last);
  }
}

int ngtcp2_pq_empty(const ngtcp2_pq *pq) { return pq->length == 0; }

size_t ngtcp2_pq_size(const ngtcp2_pq *pq) { return pq->length; }

void ngtcp2_pq_clear(ngtcp2_pq *pq) { pq->length = 0; }
