'use strict';

const common = require('../common');
const assert = require('assert');
const { spawnSync } = require('child_process');
const { kMaxLength } = require('buffer');
const test = require('node:test');
const { Readable, Writable } = require('stream');
const { finished, pipeline } = require('stream/promises');
const zlib = require('zlib');

const {
  Z_MIN_CHUNK,
  Z_SYNC_FLUSH,
  BROTLI_PARAM_QUALITY,
} = zlib.constants;

function expectTooLarge(maxOutputLength) {
  return {
    name: 'RangeError',
    code: 'ERR_BUFFER_TOO_LARGE',
    message: `Cannot create a Buffer larger than ${maxOutputLength} bytes`,
  };
}

async function collectStream(stream, chunks) {
  const output = [];
  let totalBytes = 0;
  let ended = false;

  stream.on('data', (chunk) => {
    totalBytes += chunk.length;
    output.push(chunk);
  });
  stream.on('end', () => {
    ended = true;
  });

  for (let i = 0; i < chunks.length - 1; i++) {
    if (stream.destroyed) break;
    stream.write(chunks[i]);
  }
  if (!stream.destroyed) {
    stream.end(chunks[chunks.length - 1]);
  }

  try {
    await finished(stream);
    return { buffer: Buffer.concat(output), totalBytes, ended };
  } catch (err) {
    err.emittedBytes = totalBytes;
    err.ended = ended;
    throw err;
  }
}

const decompressCases = [
  {
    label: 'gunzip',
    compress: zlib.gzipSync,
    createDecompress: zlib.createGunzip,
  },
  {
    label: 'inflate',
    compress: zlib.deflateSync,
    createDecompress: zlib.createInflate,
  },
  {
    label: 'inflateRaw',
    compress: zlib.deflateRawSync,
    createDecompress: zlib.createInflateRaw,
  },
  {
    label: 'unzip (gzip)',
    compress: zlib.gzipSync,
    createDecompress: zlib.createUnzip,
  },
  {
    label: 'unzip (deflate)',
    compress: zlib.deflateSync,
    createDecompress: zlib.createUnzip,
  },
  {
    label: 'brotliDecompress',
    compress: (buf) => zlib.brotliCompressSync(buf, {
      params: { [BROTLI_PARAM_QUALITY]: 4 },
    }),
    createDecompress: zlib.createBrotliDecompress,
  },
  {
    label: 'zstdDecompress',
    compress: zlib.zstdCompressSync,
    createDecompress: zlib.createZstdDecompress,
  },
];

const compressCases = [
  {
    label: 'gzip',
    createCompress: zlib.createGzip,
    decompress: zlib.gunzipSync,
  },
  {
    label: 'deflate',
    createCompress: zlib.createDeflate,
    decompress: zlib.inflateSync,
  },
  {
    label: 'deflateRaw',
    createCompress: zlib.createDeflateRaw,
    decompress: zlib.inflateRawSync,
  },
  {
    label: 'brotliCompress',
    createCompress: (opts) => zlib.createBrotliCompress({
      params: { [BROTLI_PARAM_QUALITY]: 4 },
      ...opts,
    }),
    decompress: zlib.brotliDecompressSync,
  },
  {
    label: 'zstdCompress',
    createCompress: zlib.createZstdCompress,
    decompress: zlib.zstdDecompressSync,
  },
];

// Pseudo-random data mixed with text so output spans multiple chunks.
const payload = Buffer.alloc(40 * 1024);
{
  let seed = 0x12345678;
  for (let i = 0; i < payload.length; i++) {
    seed ^= seed << 13;
    seed ^= seed >>> 17;
    seed ^= seed << 5;
    payload[i] = seed & 0xff;
  }
}

test('option validation for maxOutputLength on streaming constructors', () => {
  const factories = [
    zlib.createGunzip,
    zlib.createGzip,
    zlib.createInflate,
    zlib.createDeflate,
    zlib.createInflateRaw,
    zlib.createDeflateRaw,
    zlib.createUnzip,
    zlib.createBrotliDecompress,
    zlib.createBrotliCompress,
    zlib.createZstdDecompress,
    zlib.createZstdCompress,
  ];

  for (const factory of factories) {
    for (const badType of ['64', null, {}, true]) {
      assert.throws(() => factory({ maxOutputLength: badType }), {
        name: 'TypeError',
        code: 'ERR_INVALID_ARG_TYPE',
      });
    }

    for (const outOfRange of [0, -1, -Infinity, Infinity, kMaxLength + 1]) {
      assert.throws(() => factory({ maxOutputLength: outOfRange }), {
        name: 'RangeError',
        code: 'ERR_OUT_OF_RANGE',
      });
    }

    // Values undefined and NaN are accepted as default (unlimited for streams).
    factory({ maxOutputLength: undefined }).close();
    factory({ maxOutputLength: NaN }).close();
    // Explicit kMaxLength is accepted.
    factory({ maxOutputLength: kMaxLength }).close();
  }
});

test('fractional chunkSize tracks actual output byte length', async () => {
  const compressed = zlib.gzipSync(Buffer.from('a'));
  const { buffer, ended } = await collectStream(
    zlib.createGunzip({ chunkSize: 64.5, maxOutputLength: 1 }),
    [compressed],
  );
  assert.strictEqual(ended, true);
  assert.deepStrictEqual(buffer, Buffer.from('a'));
});

test('chunk crossing maxOutputLength is dropped whole without partial emission',
     async () => {
       const input = Buffer.alloc(200, 0x61);
       const compressed = zlib.gzipSync(input);
       const stream = zlib.createGunzip({ chunkSize: 64, maxOutputLength: 100 });
       await assert.rejects(
         collectStream(stream, [compressed]),
         (err) => {
           assert.strictEqual(err.name, 'RangeError');
           assert.strictEqual(err.code, 'ERR_BUFFER_TOO_LARGE');
           // First 64-byte chunk is emitted; second 64-byte chunk crosses 100
           // and is discarded before pushing.
           assert.strictEqual(err.emittedBytes, 64);
           assert.strictEqual(err.ended, false);
           return true;
         },
       );
     });

for (const { label, compress, createDecompress } of decompressCases) {
  test(`decompression maxOutputLength boundaries for ${label}`, async () => {
    const compressed = compress(payload);

    // Under limit succeeds.
    {
      const { buffer, ended } = await collectStream(
        createDecompress({ maxOutputLength: payload.length + 100 }),
        [compressed],
      );
      assert.strictEqual(ended, true);
      assert.deepStrictEqual(buffer, payload);
    }

    // Exact limit succeeds (default chunkSize and minimal chunkSize).
    for (const chunkSize of [undefined, Z_MIN_CHUNK]) {
      const opts = { maxOutputLength: payload.length };
      if (chunkSize !== undefined) opts.chunkSize = chunkSize;
      const { buffer, ended } = await collectStream(
        createDecompress(opts),
        [compressed],
      );
      assert.strictEqual(ended, true);
      assert.deepStrictEqual(buffer, payload);
    }

    // Exceeding limit by 1 byte fails without emitting > maxOutputLength bytes.
    for (const chunkSize of [undefined, Z_MIN_CHUNK]) {
      const maxOutputLength = payload.length - 1;
      const opts = { maxOutputLength };
      if (chunkSize !== undefined) opts.chunkSize = chunkSize;
      const stream = createDecompress(opts);
      await assert.rejects(
        collectStream(stream, [compressed]),
        (err) => {
          assert.strictEqual(err.name, 'RangeError');
          assert.strictEqual(err.code, 'ERR_BUFFER_TOO_LARGE');
          assert.strictEqual(
            err.message,
            `Cannot create a Buffer larger than ${maxOutputLength} bytes`,
          );
          assert.ok(err.emittedBytes <= maxOutputLength);
          assert.strictEqual(err.ended, false);
          assert.strictEqual(stream.destroyed, true);
          return true;
        },
      );
    }

    // Limit smaller than a single output chunk emits 0 bytes and errors.
    {
      const stream = createDecompress({ maxOutputLength: 64 });
      await assert.rejects(
        collectStream(stream, [compressed]),
        (err) => {
          assert.strictEqual(err.name, 'RangeError');
          assert.strictEqual(err.code, 'ERR_BUFFER_TOO_LARGE');
          assert.strictEqual(err.emittedBytes, 0);
          assert.strictEqual(err.ended, false);
          assert.strictEqual(stream.destroyed, true);
          return true;
        },
      );
    }

    // Cumulative tracking across multiple input chunks.
    {
      const inputChunks = [];
      for (let i = 0; i < compressed.length; i += 512) {
        inputChunks.push(compressed.subarray(i, i + 512));
      }

      const ok = await collectStream(
        createDecompress({ maxOutputLength: payload.length }),
        inputChunks,
      );
      assert.deepStrictEqual(ok.buffer, payload);

      const maxOutputLength = payload.length - 1;
      const stream = createDecompress({ maxOutputLength });
      await assert.rejects(
        collectStream(stream, inputChunks),
        (err) => {
          assert.strictEqual(err.name, 'RangeError');
          assert.strictEqual(err.code, 'ERR_BUFFER_TOO_LARGE');
          assert.ok(err.emittedBytes <= maxOutputLength);
          assert.strictEqual(err.ended, false);
          return true;
        },
      );
    }

    // Empty output succeeds with maxOutputLength: 1.
    {
      const emptyCompressed = compress(Buffer.alloc(0));
      const { buffer, ended } = await collectStream(
        createDecompress({ maxOutputLength: 1 }),
        [emptyCompressed],
      );
      assert.strictEqual(ended, true);
      assert.strictEqual(buffer.length, 0);
    }
  });
}

for (const { label, createCompress, decompress } of compressCases) {
  test(`compression maxOutputLength boundaries for ${label}`, async () => {
    const baseline = await collectStream(createCompress(), [payload]);
    const expectedLen = baseline.buffer.length;
    assert.deepStrictEqual(decompress(baseline.buffer), payload);

    // Exact limit succeeds.
    const exact = await collectStream(
      createCompress({ maxOutputLength: expectedLen }),
      [payload],
    );
    assert.deepStrictEqual(exact.buffer, baseline.buffer);

    // Exceeding limit by 1 byte fails.
    const maxOutputLength = expectedLen - 1;
    const stream = createCompress({ maxOutputLength });
    await assert.rejects(
      collectStream(stream, [payload]),
      (err) => {
        assert.strictEqual(err.name, 'RangeError');
        assert.strictEqual(err.code, 'ERR_BUFFER_TOO_LARGE');
        assert.ok(err.emittedBytes <= maxOutputLength);
        assert.strictEqual(err.ended, false);
        assert.strictEqual(stream.destroyed, true);
        return true;
      },
    );
  });
}

test('decompression bombs are aborted promptly via pipeline and async iteration',
     async () => {
       const bombPlaintext = Buffer.alloc(10 * 1024 * 1024);
       const maxOutputLength = 64 * 1024;

       for (const { label, compress, createDecompress } of decompressCases) {
         const bomb = compress(bombPlaintext);

         // Via pipeline().
         let received = 0;
         const sink = new Writable({
           write(chunk, _enc, cb) {
             received += chunk.length;
             cb();
           },
         });

         await assert.rejects(
           pipeline(
             Readable.from([bomb]),
             createDecompress({ maxOutputLength }),
             sink,
           ),
           expectTooLarge(maxOutputLength),
           `${label} pipeline bomb`,
         );
         assert.ok(
           received <= maxOutputLength,
           `${label} pipeline received ${received} > ${maxOutputLength}`,
         );

         // Via async iteration (pull / backpressure mode).
         const stream = createDecompress({ maxOutputLength });
         stream.end(bomb);
         let iterated = 0;
         await assert.rejects(async () => {
           for await (const chunk of stream) {
             iterated += chunk.length;
           }
         }, expectTooLarge(maxOutputLength), `${label} async iteration bomb`);
         assert.ok(
           iterated <= maxOutputLength,
           `${label} async iteration received ${iterated} > ${maxOutputLength}`,
         );
       }
     });

test('streaming transforms are unlimited when maxOutputLength is omitted', () => {
  // Verify that omitting maxOutputLength on a streaming transform does not cap
  // cumulative output at buffer.kMaxLength (unlike one-shot methods).
  const script = `
    'use strict';
    const assert = require('assert');
    const buffer = require('buffer');
    const oldkMaxLength = buffer.kMaxLength;
    buffer.kMaxLength = 64;
    const zlib = require('zlib');
    buffer.kMaxLength = oldkMaxLength;

    const encoded = Buffer.from('H4sIAAAAAAAAA0tMHFgAAIw2K/GAAAAA', 'base64');

    let unlimitedEnded = false;
    const unlimited = zlib.createGunzip();
    const chunks = [];
    unlimited.on('data', (c) => chunks.push(c));
    unlimited.on('error', (err) => { throw err; });
    unlimited.on('end', () => {
      assert.strictEqual(Buffer.concat(chunks).length, 128);
      unlimitedEnded = true;
    });
    unlimited.end(encoded);

    let gotError = false;
    let limitedClosed = false;
    const limited = zlib.createGunzip({ maxOutputLength: 64 });
    limited.on('error', (err) => {
      assert.strictEqual(err.name, 'RangeError');
      assert.strictEqual(err.code, 'ERR_BUFFER_TOO_LARGE');
      gotError = true;
    });
    limited.on('close', () => {
      assert.strictEqual(gotError, true);
      limitedClosed = true;
    });
    limited.end(encoded);

    process.on('exit', () => {
      assert.strictEqual(unlimitedEnded, true);
      assert.strictEqual(gotError, true);
      assert.strictEqual(limitedClosed, true);
    });
  `;
  const result = spawnSync(process.execPath, ['-e', script], {
    encoding: 'utf8',
  });
  assert.strictEqual(result.status, 0, result.stderr);
});

test('concatenated gzip members enforce cumulative maxOutputLength', async () => {
  const part = Buffer.alloc(1024, 0x61);
  const member = zlib.gzipSync(part);
  const combined = Buffer.concat([member, member, member]);

  const ok = await collectStream(
    zlib.createGunzip({ maxOutputLength: 3 * 1024 }),
    [combined],
  );
  assert.strictEqual(ok.buffer.length, 3 * 1024);

  await assert.rejects(
    collectStream(
      zlib.createGunzip({ maxOutputLength: 2 * 1024 + 512 }),
      [member, member, member],
    ),
    expectTooLarge(2 * 1024 + 512),
  );
});

test('backpressure deferral resumes and enforces maxOutputLength', async () => {
  const bomb = zlib.gzipSync(Buffer.alloc(1024 * 1024));
  const stream = zlib.createGunzip({
    chunkSize: 64,
    readableHighWaterMark: 64,
    maxOutputLength: 192,
  });

  stream.end(bomb);

  // Wait until the readable buffer fills and defers via _read().
  await new Promise((resolve) => {
    function waitPaused() {
      if (stream.readableLength >= 64) {
        resolve();
      } else {
        setImmediate(waitPaused);
      }
    }
    waitPaused();
  });

  let received = 0;
  await assert.rejects(async () => {
    for await (const chunk of stream) {
      received += chunk.length;
    }
  }, expectTooLarge(192));
  assert.strictEqual(received, 192);
});

test('stream lifecycle callbacks receive ERR_BUFFER_TOO_LARGE once', async () => {
  // Single 'error' event and write() callback error.
  {
    const compressed = zlib.gzipSync(Buffer.alloc(1024, 0x61));
    const stream = zlib.createGunzip({ maxOutputLength: 64 });
    const onError = common.mustCall((err) => {
      assert.strictEqual(err.name, 'RangeError');
      assert.strictEqual(err.code, 'ERR_BUFFER_TOO_LARGE');
    }, 1);
    stream.on('error', onError);

    await new Promise((resolve) => {
      stream.write(compressed, common.mustCall((err) => {
        assert.strictEqual(err.name, 'RangeError');
        assert.strictEqual(err.code, 'ERR_BUFFER_TOO_LARGE');
        resolve();
      }, 1));
    });
    await assert.rejects(finished(stream), expectTooLarge(64));
  }

  // Overflow during flush().
  {
    const stream = zlib.createDeflate({ maxOutputLength: 10 });
    stream.on('error', common.mustCall((err) => {
      assert.strictEqual(err.code, 'ERR_BUFFER_TOO_LARGE');
    }, 1));
    stream.write(payload);
    await new Promise((resolve) => {
      stream.flush(common.mustCall((err) => {
        assert.strictEqual(err.code, 'ERR_BUFFER_TOO_LARGE');
        resolve();
      }, 1));
    });
    await assert.rejects(finished(stream), expectTooLarge(10));
  }

  // Overflow during params() implicit sync flush.
  {
    const stream = zlib.createDeflate({ maxOutputLength: 10 });
    stream.on('error', common.mustCall((err) => {
      assert.strictEqual(err.code, 'ERR_BUFFER_TOO_LARGE');
    }, 1));
    stream.write(payload);
    await new Promise((resolve) => {
      stream.params(1, zlib.constants.Z_DEFAULT_STRATEGY, common.mustCall((err) => {
        assert.strictEqual(err.code, 'ERR_BUFFER_TOO_LARGE');
        resolve();
      }, 1));
    });
    await assert.rejects(finished(stream), expectTooLarge(10));
  }

  // Overflow during _flush() on end().
  {
    const stream = zlib.createGzip({ maxOutputLength: 15 });
    stream.on('error', common.mustCall((err) => {
      assert.strictEqual(err.code, 'ERR_BUFFER_TOO_LARGE');
    }, 1));
    stream.write(Buffer.from('hello world'));
    stream.end();
    await assert.rejects(finished(stream), expectTooLarge(15));
  }

  // Cumulative count persists across reset().
  {
    const chunk = payload.subarray(0, 60);
    const compressed = zlib.deflateSync(chunk);
    // Single pass output (~70 bytes) fits under 100, while two passes (~140)
    // exceed 100 only if the counter is retained across reset().
    assert.ok(compressed.length > 50 && compressed.length < 100);
    const stream = zlib.createDeflate({ maxOutputLength: 100 });
    const chunks = [];
    stream.on('data', (c) => chunks.push(c));
    stream.write(chunk);
    await new Promise((resolve, reject) => {
      stream.flush((err) => (err ? reject(err) : resolve()));
    });
    const firstBytes = Buffer.concat(chunks).length;
    assert.ok(firstBytes > 50 && firstBytes <= 100);

    stream.reset();
    stream.end(chunk);
    await assert.rejects(finished(stream), expectTooLarge(100));
  }
});

test('one-shot fallback paths report ERR_BUFFER_TOO_LARGE once', async () => {
  const compressed = zlib.gzipSync(payload);

  // Guard against double-callback errors on the stream-based fallback path.
  await new Promise((resolve) => {
    zlib.gunzip(
      compressed,
      { info: true, maxOutputLength: 64 },
      common.mustCall((err) => {
        assert.strictEqual(err.name, 'RangeError');
        assert.strictEqual(err.code, 'ERR_BUFFER_TOO_LARGE');
        assert.strictEqual(err.message, 'Cannot create a Buffer larger than 64 bytes');
        resolve();
      }),
    );
  });

  await new Promise((resolve) => {
    zlib.deflate(
      payload,
      { flush: Z_SYNC_FLUSH, maxOutputLength: 64 },
      common.mustCall((err) => {
        assert.strictEqual(err.name, 'RangeError');
        assert.strictEqual(err.code, 'ERR_BUFFER_TOO_LARGE');
        assert.strictEqual(err.message, 'Cannot create a Buffer larger than 64 bytes');
        resolve();
      }),
    );
  });
});
