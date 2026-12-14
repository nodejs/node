// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --expose-externalize-string

let prepare_stack_trace_called = false;
Error.prepareStackTrace = () => {
  prepare_stack_trace_called = true;
  return createExternalizableString('abc');
};

onerror = () => {
  throw new Error('error in onerror');
};

setTimeout(() => {
  throw new Error('uncaught');
}, 0);

setTimeout(() => {
  assertTrue(prepare_stack_trace_called);
  quit(0);
}, 0);
