// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --expose-externalize-string

// Pre-internalize property keys so internalizing ExternalStrings with the same
// content transitions them in place to ThinStrings via String::MakeThin.
const N = 2048;
const prefix = 'external_string_payload_';
const obj = {};
for (let i = 0; i < N; i++) {
  obj[prefix + i] = 1;
}

function runRound(remaining_rounds) {
  if (remaining_rounds === 0) return;

  const external_strings = new Array(N);
  for (let i = 0; i < N; i++) {
    // Depend on the loop index `i` so Maglev/Turboshaft CSE across loop peeling
    // cannot reuse the same OldSpace string under --single-generation or GC.
    const s = createExternalizableString(prefix + i);
    externalizeString(s);
    external_strings[i] = s;
  }

  // Enqueue an eager memory-measurement GC task, then yield to the event loop
  // so concurrent marking visits `external_strings` in per-context mode while
  // the callback internalizes them into ThinStrings on the main thread.
  this.performance.measureMemory();
  setTimeout(() => {
    for (let i = 0; i < N; i++) {
      obj[external_strings[i]] = 1;
    }
    runRound(remaining_rounds - 1);
  });
}

runRound(10);
