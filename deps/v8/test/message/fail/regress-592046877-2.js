// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --bundle

// JS_BUNDLE_MODULE_ENTRYPOINT:tla.mjs
// Request termination in the microtask just before the await resumes via
// AsyncResumeTask::kAsyncFunctionAwait (already-fulfilled promise fast path).
Promise.resolve().then(() => d8.terminate());
await Promise.resolve();

// JS_BUNDLE_MODULE_ENTRYPOINT:entry2.mjs
// Absorbs the re-requested termination.

// JS_BUNDLE_MODULE_ENTRYPOINT:entry3.mjs
// Reports tla.mjs as stalled at its await.
import './tla.mjs';
