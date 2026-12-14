// Copyright 2025 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --sandbox-testing
let global = new WebAssembly.Global({value: 'i32'}, 0);
Sandbox.corruptObjectField(global, 'raw_type', 0xcd);
let crash = global.valueOf();
