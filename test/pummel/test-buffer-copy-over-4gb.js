// Flags: --expose-gc --max-old-space-size=8192
'use strict';

// Regression test for https://github.com/nodejs/node/issues/55422:
// Buffer.copy and Buffer.concat must not silently truncate offsets or
// lengths at or above 2^32. All four cases below fail on v24.x-staging
// before the accompanying src/node_buffer.cc + lib/buffer.js changes
// land, and pass after them.

const common = require('../common');

if (!common.enoughTestMem)
  common.skip('not enough memory for 4 GiB buffer');

const assert = require('assert');

// Ported from the matrix in
// https://github.com/nodejs/node/issues/55422#issuecomment-2419617213
// and the follow-up @aron-intframe posted on 2026-09-16.

const big = Buffer.alloc(2 ** 32 + 16, 111);
for (let i = 0; i < 16; i++)
  big[2 ** 32 + i] = i + 1;

// Case D: partial copy whose source window lives entirely past 4 GiB.
{
  const dst = Buffer.alloc(10, 0);
  const n = big.copy(dst, 0, 2 ** 32 + 1, 2 ** 32 + 11);
  assert.strictEqual(n, 10);
  assert.deepStrictEqual(
    [...dst],
    [0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b],
  );
}

// Case E: copy whose length spans the 4 GiB boundary. The returned
// byte count must reflect what was actually written, not a 32-bit wrap.
{
  const dst = Buffer.alloc(32, 0);
  const n = big.copy(dst, 0, 1, 2 ** 32 + 16);
  assert.strictEqual(n, 32);
}

// Case F2: destination offset past 4 GiB must land at the right byte.
{
  const dst = Buffer.alloc(2 ** 32 + 8, 0);
  const src = Buffer.from([0xaa, 0xbb, 0xcc]);
  const n = src.copy(dst, 2 ** 32 + 2, 1);
  assert.strictEqual(n, 2);
  assert.strictEqual(dst[2 ** 32 + 2], 0xbb);
  assert.strictEqual(dst[2 ** 32 + 3], 0xcc);
  assert.strictEqual(dst[2 ** 32 + 1], 0);
}

// Case G: Buffer.concat across a buffer whose length exceeds 4 GiB.
// From @ChALkeR's 2025-10-31 three-buffer testcase; the trailing 's'
// bytes must survive the copy.
{
  const out = Buffer.concat([
    Buffer.alloc(2, 112),
    Buffer.alloc(2 ** 32 + 5, 111),
    Buffer.alloc(2, 115),
  ]).slice(-12);
  assert.deepStrictEqual(
    [...out],
    [0x6f, 0x6f, 0x6f, 0x6f, 0x6f,
     0x6f, 0x6f, 0x6f, 0x6f, 0x6f, 0x73, 0x73],
  );
}

if (typeof global.gc === 'function') global.gc();
