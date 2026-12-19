// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

assertThrows(
    () => eval('(async function() { for await (let a, [a] of x) {} })'),
    SyntaxError, "Identifier 'a' has already been declared");
