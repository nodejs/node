// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --fuzzing --wasm-memory-control

assertEquals('undefined', typeof d8.file.create_wasm_memory_map_descriptor);
