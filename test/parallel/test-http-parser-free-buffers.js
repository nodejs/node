// Flags: --expose-internals --no-warnings
'use strict';

// Returning an HTTP parser to the pool releases the memory that it allocated
// for header strings. The buffer for joining body chunks is shared by all
// parsers, so running a parser in a callback of another must not corrupt it.

const common = require('../common');
const assert = require('assert');
const { internalBinding } = require('internal/test/binding');
const { buildEmbedderGraph } = internalBinding('heap_utils');
const { freeParser, HTTPParser, parsers } = require('internal/http/common');

const kOnHeaders = HTTPParser.kOnHeaders | 0;
const kOnHeadersComplete = HTTPParser.kOnHeadersComplete | 0;
const kOnBody = HTTPParser.kOnBody | 0;
const kOnMessageComplete = HTTPParser.kOnMessageComplete | 0;

// Total size of the buffers of all parsers.
function bufferSize(name) {
  let size = 0;
  for (const node of buildEmbedderGraph()) {
    if (!/\bParser$/.test(node.name)) continue;
    for (const edge of node.edges) {
      if (edge.name === name) size += edge.to.size;
    }
  }
  return size;
}

function createParser() {
  const parser = parsers.ctor();
  parser[kOnHeadersComplete] = () => 0;
  parser[kOnBody] = () => {};
  parser[kOnMessageComplete] = () => {};
  parser.initialize(HTTPParser.REQUEST, {});
  return parser;
}

{
  // Nothing is copied for requests that arrive in one piece.
  const parser = createParser();
  parser.execute(Buffer.from('GET /path HTTP/1.1\r\nA: b\r\n\r\n'));
  parser.execute(Buffer.from('POST /path HTTP/1.1\r\n' +
    'Transfer-Encoding: chunked\r\n\r\n0\r\nA: b\r\n\r\n'));
  assert.strictEqual(bufferSize('strings'), 0);
  freeParser(parser);
}

{
  // Strings that are split over multiple reads, for multiple requests.
  const parser = createParser();
  const results = [];
  parser[kOnHeadersComplete] = (major, minor, headers, method, url) => {
    results.push([url, ...headers]);
    return 0;
  };
  for (const char of ['a', 'b']) {
    const request = `GET /${char.repeat(50)} HTTP/1.1\r\n` +
                    `${char.repeat(30)}: ${char.repeat(40)}\r\n\r\n`;
    for (const byte of Buffer.from(request))
      parser.execute(Buffer.of(byte));
  }
  assert.deepStrictEqual(results, [
    [`/${'a'.repeat(50)}`, 'a'.repeat(30), 'a'.repeat(40)],
    [`/${'b'.repeat(50)}`, 'b'.repeat(30), 'b'.repeat(40)],
  ]);
  assert(bufferSize('strings') > 0);
  freeParser(parser);
  assert.strictEqual(bufferSize('strings'), 0);
}

{
  // A header value that is too large for the string storage of the parser.
  const parser = createParser();
  parser.execute(Buffer.from(`GET / HTTP/1.1\r\nX: ${'a'.repeat(5000)}`));
  parser.execute(Buffer.from('b'.repeat(5000)));
  assert(bufferSize('strings') >= 10000);
  freeParser(parser);
  assert.strictEqual(bufferSize('strings'), 0);
}

{
  // Header size limits that do not fit in 32 bits are supported.
  for (const maxHeaderSize of [2 ** 32, 2 ** 32 + 10, Number.MAX_SAFE_INTEGER]) {
    const parser = parsers.ctor();
    parser[kOnHeadersComplete] = common.mustCall((major, minor, headers) => {
      assert.deepStrictEqual(headers, ['X', 'a'.repeat(100_000)]);
      return 0;
    });
    parser[kOnMessageComplete] = common.mustCall();
    parser.initialize(HTTPParser.REQUEST, {}, maxHeaderSize);
    parser.execute(Buffer.from(`GET / HTTP/1.1\r\nX: ${'a'.repeat(50_000)}`));
    parser.execute(Buffer.from(`${'a'.repeat(50_000)}\r\n\r\n`));
    freeParser(parser);
  }
}

const head = 'POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n';

function chunkedRequest(char, count, trailers = '') {
  const chunk = `400\r\n${char.repeat(1024)}\r\n`;
  return Buffer.from(`${head}${chunk.repeat(count)}0\r\n${trailers}\r\n`);
}

{
  // Execute a parser in each body callback of another one. 200 KiB does not fit
  // in the buffer, so it is delivered in multiple parts.
  const outer = createParser();
  let outerBody = '';
  outer[kOnBody] = common.mustCallAtLeast((chunk) => {
    outerBody += chunk.latin1Slice();
    const inner = createParser();
    let innerBody = '';
    inner[kOnBody] = (chunk) => { innerBody += chunk.latin1Slice(); };
    inner.execute(chunkedRequest('i', 3));
    freeParser(inner);
    assert.strictEqual(innerBody, 'i'.repeat(3 * 1024));
  }, 2);
  outer.execute(chunkedRequest('o', 200));
  freeParser(outer);
  assert.strictEqual(outerBody, 'o'.repeat(200 * 1024));
}

const manyTrailers = 'a: b\r\n'.repeat(40);

{
  // Flushing a large number of trailers runs JS before the message is complete.
  // The body is delivered before that.
  const parser = createParser();
  const events = [];
  parser[kOnBody] = (chunk) => events.push(chunk.latin1Slice());
  parser[kOnHeaders] = () => events.push('trailers');
  parser[kOnMessageComplete] = () => events.push('complete');
  parser.execute(chunkedRequest('t', 2, manyTrailers));
  freeParser(parser);
  assert.deepStrictEqual(
    events, ['t'.repeat(2048), 'trailers', 'trailers', 'complete']);
}

{
  // No callbacks run after the parser is freed while delivering the body.
  for (const trailers of ['', 'a: b\r\n', manyTrailers]) {
    const parser = createParser();
    parser[kOnBody] = common.mustCall(() => freeParser(parser));
    parser[kOnHeaders] = common.mustNotCall();
    parser[kOnMessageComplete] = common.mustNotCall();
    parser.execute(chunkedRequest('f', 2, trailers));
  }
}

{
  // The same when it is freed while delivering the trailers.
  for (const trailers of ['a: b\r\n', manyTrailers]) {
    const parser = createParser();
    parser[kOnHeaders] = common.mustCall(() => freeParser(parser));
    parser[kOnMessageComplete] = common.mustNotCall();
    parser.execute(chunkedRequest('g', 2, trailers));
    assert.strictEqual(bufferSize('strings'), 0);
  }
}

{
  // An exception while delivering the body before the trailers is propagated.
  const parser = createParser();
  parser[kOnBody] = common.mustCall(() => { throw new Error('body'); });
  parser[kOnHeaders] = common.mustNotCall();
  parser[kOnMessageComplete] = common.mustNotCall();
  assert.throws(() => parser.execute(chunkedRequest('e', 2, manyTrailers)),
                { message: 'body' });
  freeParser(parser);
}
