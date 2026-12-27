'use strict';

// Strings in headers that are split over many reads are put together again,
// no matter whether they fit in the parser's own storage or not.

const common = require('../common');
const assert = require('assert');
const { HTTPParser } = require('_http_common');

function string(length) {
  let result = '';
  for (let i = 0; result.length < length; i++) result += `${i}_`;
  return result.slice(0, length);
}

function parse(input, fragmentSize, maxHeaderSize) {
  const parser = new HTTPParser();
  parser.initialize(HTTPParser.REQUEST, {}, maxHeaderSize);

  let url = '';
  const headers = [];
  let trailers;
  parser[HTTPParser.kOnHeaders] = (moreHeaders, moreUrl) => {
    if (trailers !== undefined) {
      trailers.push(...moreHeaders);
    } else {
      headers.push(...moreHeaders);
      url += moreUrl;
    }
  };
  parser[HTTPParser.kOnHeadersComplete] =
    common.mustCall((major, minor, moreHeaders, method, moreUrl) => {
      if (moreHeaders !== undefined) headers.push(...moreHeaders);
      if (moreUrl !== undefined) url += moreUrl;
      trailers = [];
    });
  parser[HTTPParser.kOnMessageComplete] = common.mustCall();

  // Use the same memory for all reads, like for sockets.
  const buffer = Buffer.alloc(fragmentSize);
  for (let i = 0; i < input.length; i += fragmentSize) {
    const size = buffer.latin1Write(input.slice(i, i + fragmentSize));
    assert.strictEqual(parser.execute(buffer.subarray(0, size)), size);
  }
  parser.close();
  return { url, headers, trailers };
}

for (const fragmentSize of [1, 2, 7, 1000, 5000]) {
  // The storage in the parser has 8192 bytes.
  for (const length of [1, 100, 4096, 8191, 8192, 8193, 50_000]) {
    const url = `/${string(length)}`;
    const headers = [
      'Host', 'a',
      'Transfer-Encoding', 'chunked',
      // Trailing whitespace is removed.
      'First', `${string(length)}  \t `,
      `Name-${string(length)}`, 'b',
      'Empty', '',
      'Second', string(length),
      'Third', string(10),
    ];
    // More than the parser stores before it passes them to JS.
    for (let i = 0; i < 70; i++) headers.push(`X-${i}`, string(i * 3));

    let block = '';
    for (let i = 0; i < headers.length; i += 2)
      block += `${headers[i]}: ${headers[i + 1]}\r\n`;

    const input = `POST ${url} HTTP/1.1\r\n${block}\r\n1\r\na\r\n0\r\n` +
                  `Trailer: ${string(length)}\r\n\r\n`;
    // The limit is larger than what fits in 32 bits.
    const result = parse(input, fragmentSize, 2 ** 33);
    assert.strictEqual(result.url, url);
    assert.deepStrictEqual(result.headers,
                           headers.map((value) => value.trimEnd()));
    assert.deepStrictEqual(result.trailers, ['Trailer', string(length)]);
  }
}
