// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

// Without --dump-counters, the wasm_compiled_export_wrapper StatsCounter is
// disabled and backed by the shared unused_counter_dump. Reading it must
// return 0 rather than unrelated counter values (which can exceed Smi range).
assertEquals(0, %WasmCompiledExportWrappersCount());
