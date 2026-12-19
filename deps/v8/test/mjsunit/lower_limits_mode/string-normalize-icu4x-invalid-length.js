// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --use-icu4x-normalizer

const maxLen = %StringMaxLength();

// U+FDFA expands to 18 UTF-16 code units under NFKD and NFKC.
const overflowInput = '\ufdfa'.repeat(Math.floor(maxLen / 18) + 1);
assertThrows(() => overflowInput.normalize('NFKD'), RangeError);
assertThrows(() => overflowInput.normalize('NFKC'), RangeError);

// Exact boundary: output length == maxLen succeeds, maxLen + 1 throws.
// U+00E9 (one-byte) expands to 2 UTF-16 code units under NFD.
const exactHalf = Math.floor(maxLen / 2);
const exactInput = '\u00e9'.repeat(exactHalf) + (maxLen % 2 ? 'a' : '');
assertEquals(maxLen, exactInput.normalize('NFD').length);
assertThrows(() => '\u00e9'.repeat(exactHalf + 1).normalize('NFD'), RangeError);

// Normalized prefix close to maxLen where the unnormalized suffix pushes the
// output 1 code unit over maxLen.
const prefixOverflow = '\u4e2d'.repeat(maxLen - 1) + '\u00e9';
assertThrows(() => prefixOverflow.normalize('NFD'), RangeError);
