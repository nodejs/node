// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax --hole-fuzzing

// CHECK: Caught harmless signal (SIG{{(TRAP|ILL)}})

const hole = %LeakHole();
const zipped = Iterator.zip([[1], [1, 2]], {
  mode: "longest",
  padding: [hole, 0],
});
zipped.toArray();
