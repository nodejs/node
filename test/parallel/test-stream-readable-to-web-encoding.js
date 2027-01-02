'use strict';

// The chunks of a stream with an encoding are strings. Readable.toWeb() has to
// queue them if the consumer does not wait for a chunk already.

const common = require('../common');
const assert = require('assert');
const http = require('http');
const { Duplex, PassThrough, Readable } = require('stream');
const { setImmediate } = require('timers/promises');

// The incomplete character at the end is emitted as a chunk of its own.
const data = Buffer.from('6162e282', 'hex');

function createSource() {
  return new PassThrough({ encoding: 'utf8' }).end(data);
}

async function readSlowly(readable) {
  let text = '';
  await setImmediate();
  for await (const chunk of readable) {
    text += chunk;
    await setImmediate();
  }
  return text;
}

for (const readable of [
  Readable.toWeb(createSource()),
  Duplex.toWeb(createSource()).readable,
]) {
  readSlowly(readable).then(common.mustCall((text) => {
    assert.strictEqual(text, 'ab\ufffd');
  }));
}

// The encoding is set after the stream was converted.
{
  const source = new PassThrough();
  const readable = Readable.toWeb(source);
  source.setEncoding('hex');
  source.end(data);
  readSlowly(readable).then(common.mustCall((text) => {
    assert.strictEqual(text, '6162e282');
  }));
}

{
  const server = http.createServer(common.mustCall(async (req, res) => {
    req.setEncoding('utf8');
    res.end(await readSlowly(Readable.toWeb(req)));
  }));

  server.listen(0, common.mustCall(() => {
    http.request({
      port: server.address().port,
      method: 'POST',
    }, common.mustCall(async (res) => {
      assert.strictEqual(Buffer.concat(await res.toArray()).toString(), 'ab\ufffd');
      server.close();
    })).end(data);
  }));
}

// The source is paused once the queue has reached the highWaterMark.
for (const encoding of ['utf8', undefined]) {
  (async () => {
    const source = new PassThrough({ encoding, highWaterMark: 4 });
    Readable.toWeb(source);
    source.write('abc');
    await setImmediate();
    assert.strictEqual(source.isPaused(), false);
    source.write('d');
    await setImmediate();
    assert.strictEqual(source.isPaused(), true);
  })().then(common.mustCall());
}

// If the options do not allow strings, both streams are errored.
for (const [options, code] of [
  [{ type: 'bytes' }, 'ERR_INVALID_ARG_TYPE'],
  [{ strategy: new ByteLengthQueuingStrategy({ highWaterMark: 16 }) }, 'ERR_INVALID_ARG_VALUE'],
]) {
  const source = createSource();
  assert.rejects(readSlowly(Readable.toWeb(source, options)), { code })
    .then(common.mustCall(() => {
      assert.strictEqual(source.errored.code, code);
    }));
}
