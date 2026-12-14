// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_EXECUTION_HOLE_FUZZING_H_
#define V8_EXECUTION_HOLE_FUZZING_H_

#include "src/common/globals.h"

namespace v8 {
namespace internal {

class Isolate;
class ReadOnlyHeap;

// --hole-fuzzing crash filter: traps, accesses to unmapped hole payloads, and
// (when the sandbox is enabled) zero-segment accesses exit silently; all other
// crashes are forwarded.
class HoleFuzzing : public AllStatic {
 public:
  // Called once from V8::Initialize(), before any isolate exists.
  static void InstallCrashFilter();

  // Registers the read-only heap's unmapped hole payloads. Must be called at
  // most once per read-only heap.
  static void RegisterHoles(const ReadOnlyHeap* ro_heap, Isolate* isolate);

  // Must be called before the read-only heap's pages are freed.
  static void UnregisterHoles(const ReadOnlyHeap* ro_heap);
};

}  // namespace internal
}  // namespace v8

#endif  // V8_EXECUTION_HOLE_FUZZING_H_
