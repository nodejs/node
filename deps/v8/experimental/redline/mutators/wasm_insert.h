// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_EXPERIMENTAL_REDLINE_MUTATORS_WASM_INSERT_H_
#define V8_EXPERIMENTAL_REDLINE_MUTATORS_WASM_INSERT_H_

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

#include "experimental/redline/mutators/mutator.h"
#include "experimental/redline/wasm/typing.h"

namespace redline {

// One contiguous, balanced instruction span eligible for control-block
// wrapping in `WasmInsert`.
struct WasmWrapSpanSite {
  size_t func_idx = 0;
  size_t start_inst = 0;
  size_t end_inst = 0;
  bool zero_params = true;
  bool contains_loop_or_call = false;
};

// Appends all wrappable instruction spans in `analysis.functions[fi]` to
// `*out`, skipping protected loop-control instructions, forbidden opcodes,
// non-defaultable local initializations, unbalanced frames and unreachable
// gaps.
void CollectWasmWrapSpansForFunction(const wasm::ModuleAnalysis& analysis,
                                     std::span<const uint8_t> wire_bytes,
                                     size_t fi, size_t max_span,
                                     const std::vector<bool>& skip_inst,
                                     std::vector<WasmWrapSpanSite>* out);

// Inserts typed WebAssembly instruction sequences into one `WasmBytesLiteral`
// function body and checks each candidate with V8.
class WasmInsertMutator final : public Mutator {
 public:
  WasmInsertMutator();
  ~WasmInsertMutator() override = default;

  bool Mutate(Builder& builder, MutationContext& ctx) override;
  bool requires_wasm() const override { return true; }
};

}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_MUTATORS_WASM_INSERT_H_
