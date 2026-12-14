// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --expose-async-hooks --strict-termination-checks

let instantiationPromiseId = -1;
async_hooks
    .createHook({
      init(id) {
        if (instantiationPromiseId === -1) {
          instantiationPromiseId = id;
        }
      },
      promiseResolve(id) {
        if (id === instantiationPromiseId) {
          d8.terminateNow();
        }
      },
    })
    .enable();

WebAssembly.instantiate(new Uint8Array([0, 0, 0, 0])).catch(() => {});
