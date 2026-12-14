// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_WASM_LOCAL_LIVENESS_H_
#define V8_WASM_LOCAL_LIVENESS_H_

#if !V8_ENABLE_WEBASSEMBLY
#error This header should only be included if WebAssembly is enabled.
#endif  // !V8_ENABLE_WEBASSEMBLY

#include <cstdint>

#include "src/base/macros.h"
#include "src/base/vector.h"
#include "src/zone/zone.h"

namespace v8::internal::wasm {

// Computes per-call-site local-variable liveness (parameters and declared
// locals) over validated WebAssembly bytecode. Used by Turboshaft's
// CreateFrameState to omit dead locals from deoptimization frame states so
// dead references are not pinned across GC safepoints and dead scalars do not
// increase register pressure.
class V8_EXPORT_PRIVATE LocalLiveness : public ZoneObject {
 public:
  // Upper bound on total uint64_t words allocated for each per-block bitset
  // array (use, def, live_in) to prevent excessive memory/time on adversarial
  // inputs with huge local and block counts (~512 KB per array).
  static constexpr size_t kMaxBitsetWords = 65536;
  // Upper bound on CFG edges to prevent dense distinct-target br_table /
  // try_table instructions from bypassing the bitset budget (~1 MB in scratch
  // zone).
  static constexpr size_t kMaxEdges = 131072;
  // Upper bound on 64-bit word operations in the backward dataflow solver to
  // prevent quadratic compile-time blowup on deeply nested loops (~1M ops).
  static constexpr size_t kMaxSolverWork = 1 << 20;

  // Analyzes the validated instruction bytes in `code` (starting immediately
  // after the local declarations and ending after the function's final `end`
  // opcode).
  // Returns `nullptr` if `num_locals == 0`, there are no reachable call sites,
  // the function uses deprecated legacy exception handling, or any analysis
  // budget (`kMaxBitsetWords`, `kMaxEdges`, `kMaxSolverWork`) is exceeded;
  // callers must treat `nullptr` conservatively (all locals live).
  static LocalLiveness* Compute(Zone* zone, base::Vector<const uint8_t> code,
                                uint32_t num_locals);

  // Returns the live-out local bitset at the reachable call site (`call`,
  // `call_indirect`, `call_ref`) at `pc`, or an empty vector if `pc` was not
  // recorded.
  base::Vector<const uint64_t> LiveLocalsAt(const uint8_t* pc) const;

  static bool IsLive(base::Vector<const uint64_t> live_bits, uint32_t local) {
    DCHECK_LT(local / 64, live_bits.size());
    return (live_bits[local / 64] & (uint64_t{1} << (local % 64))) != 0;
  }

  uint32_t num_locals() const { return num_locals_; }

 private:
  friend class v8::internal::Zone;

  LocalLiveness(const uint8_t* code_start, uint32_t num_locals,
                uint32_t words_per_bitset,
                base::Vector<const uint32_t> call_offsets,
                base::Vector<const uint64_t> call_live_out)
      : code_start_(code_start),
        num_locals_(num_locals),
        words_per_bitset_(words_per_bitset),
        call_offsets_(call_offsets),
        call_live_out_(call_live_out) {}

  const uint8_t* code_start_;
  uint32_t num_locals_;
  uint32_t words_per_bitset_;
  // Offsets relative to `code_start_`, sorted in ascending wire-byte order.
  base::Vector<const uint32_t> call_offsets_;
  // Flat array: `call_offsets_.size() * words_per_bitset_` words.
  base::Vector<const uint64_t> call_live_out_;
};

}  // namespace v8::internal::wasm

#endif  // V8_WASM_LOCAL_LIVENESS_H_
