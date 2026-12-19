// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Append-only structural WebAssembly module mutator.

#ifndef V8_EXPERIMENTAL_REDLINE_MUTATORS_WASM_MODULE_EDIT_H_
#define V8_EXPERIMENTAL_REDLINE_MUTATORS_WASM_MODULE_EDIT_H_

#include "experimental/redline/mutators/mutator.h"

namespace redline {

// Makes append-only structural additions or in-place declaration and type
// tweaks to one `WasmBytesLiteral` node without changing any existing index.
// Checks each candidate with V8's full module decoder and validator
// (`AnalyzeModule`). Disabled by default (weight 0).
class WasmModuleEditMutator : public Mutator {
 public:
  WasmModuleEditMutator();
  bool Mutate(Builder& b, MutationContext& ctx) override;
  bool requires_wasm() const override { return true; }
};

}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_MUTATORS_WASM_MODULE_EDIT_H_
