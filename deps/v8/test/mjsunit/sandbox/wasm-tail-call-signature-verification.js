// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --sandbox-testing --allow-natives-syntax

globalThis.kTierUp = true;
globalThis.kUseTailCall = true;
d8.file.execute('test/mjsunit/sandbox/wasm-signature-verification.js');
