/*
 * ngtcp2
 *
 * Copyright (c) 2017 ngtcp2 contributors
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
#ifndef NGTCP2_STR_H
#define NGTCP2_STR_H

#ifdef HAVE_CONFIG_H
#  include <config.h>
#endif /* defined(HAVE_CONFIG_H) */

#include <ngtcp2/ngtcp2.h>

void *ngtcp2_cpymem(void *dest, const void *src, size_t n);

/*
 * ngtcp2_setmem writes a string of length |n| consisting only |b| to
 * the buffer pointed by |dest|.  It returns dest + n;
 */
uint8_t *ngtcp2_setmem(uint8_t *dest, uint8_t b, size_t n);

/*
 * ngtcp2_get_bytes copies |n| bytes from |src| to |dest|, and returns
 * |src| + |n|.
 */
const void *ngtcp2_get_bytes(void *dest, const void *src, size_t n);

/*
 * ngtcp2_encode_hex encodes |data| of length |len| in hex string.
 * The buffer pointed by |dest| must have at least |len| * 2 bytes
 * space.  This function returns |dest| + |len| * 2.
 */
uint8_t *ngtcp2_encode_hex(uint8_t *dest, const uint8_t *data, size_t len);

/*
 * ngtcp2_encode_hex_byte encodes |byte| in hex string.  The buffer
 * pointed by |dest| must have at least 2 byte space.  This function
 * returns |dest| + 2.
 */
uint8_t *ngtcp2_encode_hex_byte(uint8_t *dest, uint8_t b);

/*
 * ngtcp2_encode_uint_hexlen returns the number of bytes
 * ngtcp2_encode_uint_hex produces when |n| is given.
 */
size_t ngtcp2_encode_uint_hexlen(uint64_t n);

/*
 * ngtcp2_encode_uint_hex encodes |n| in hex string.  It omits the
 * leading zeros (e.g., 1fb).  The buffer pointed by |dest| must have
 * at least ngtcp2_encode_uint_hexlen(|n|) bytes.  This function
 * returns |dest| + the number of bytes written.
 */
uint8_t *ngtcp2_encode_uint_hex(uint8_t *dest, uint64_t n);

/*
 * ngtcp2_encode_ipv4 encodes binary form IPv4 address stored in
 * |addr| to human readable text form in the buffer pointed by |dest|.
 * The capacity of buffer must have enough length to store a text
 * form.  The function returns |dest| + the number of bytes written.
 */
uint8_t *ngtcp2_encode_ipv4(uint8_t *dest, const ngtcp2_in_addr *addr);

/*
 * ngtcp2_encode_ipv6 encodes binary form IPv6 address stored in
 * |addr| to human readable text form in the buffer pointed by |dest|.
 * The capacity of buffer must have enough length to store a text
 * form.  The function produces the canonical form of IPv6 text
 * representation described in
 * https://tools.ietf.org/html/rfc5952#section-4.  The function
 * returns |dest| + the number of bytes written.
 */
uint8_t *ngtcp2_encode_ipv6(uint8_t *dest, const ngtcp2_in6_addr *addr);

/*
 * ngtcp2_encode_printable_ascii encodes |data| of length |len| in
 * |dest| in the following manner: printable ascii characters are
 * copied as is.  The other characters are converted to ".".  |dest|
 * must have at least |len|.  This function returns |dest| + the
 * number of bytes written.
 */
uint8_t *ngtcp2_encode_printable_ascii(uint8_t *dest, const uint8_t *data,
                                       size_t len);

/*
 * ngtcp2_cmemeq returns nonzero if the first |n| bytes of the buffers
 * pointed by |a| and |b| are equal.  The comparison is done in a
 * constant time manner.
 */
int ngtcp2_cmemeq(const uint8_t *a, const uint8_t *b, size_t n);

/*
 * ngtcp2_encode_uintlen returns the number of bytes
 * ngtcp2_encode_uint produces when |n| is given.
 */
size_t ngtcp2_encode_uintlen(uint64_t n);

/*
 * ngtcp2_encode_uint encodes |n| as a decimal integer to the buffer
 * pointed by |dest|.  This function assumes that the buffer contains
 * the sufficient capacity to write the number.  This function returns
 * the pointer to the buffer past the last byte written.
 */
uint8_t *ngtcp2_encode_uint(uint8_t *dest, uint64_t n);

/*
 * ngtcp2_encode_duration_msf encodes |d| as fractional millisecond
 * with nanosecond precision.  Its fractional part always consists of
 * 6 digits.  This function returns the pointer to the buffer past the
 * last byte written.
 */
uint8_t *ngtcp2_encode_duration_msf(uint8_t *dest, ngtcp2_duration d);

#endif /* !defined(NGTCP2_STR_H) */
