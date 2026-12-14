// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// The translation unit that metagen parses. It has to include every heap
// object class. src/objects/all-objects.h does, which PRESUBMIT.py checks.
// That header includes no -inl.h files, since inline implementations can
// depend on metagen's output.
//
// This is a .cc file because clang would parse a .h file as C.

#include "src/objects/all-objects.h"

// Include tnode.h so metagen also parses the tagged type aliases defined there
// (AnyTaggedT, ContextOrEmptyContext, BuiltinPtr).
#include "src/codegen/tnode.h"
