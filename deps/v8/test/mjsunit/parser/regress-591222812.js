// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

// ParseV8Intrinsic must classify contextual keywords like `await` in async
// arrow parameter lists and `arguments` in class field initializers.
assertThrows(
    'function f() { return async (p = %await()) => p; }', SyntaxError);
assertThrows(
    '(async (p = %await()) => { return new Error().stack; })();', SyntaxError);
assertThrows(
    'function f() { return class { x = %arguments(); }; }', SyntaxError);
