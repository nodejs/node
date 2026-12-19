// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_EXPERIMENTAL_REDLINE_MUTATORS_WASM_INVALID_H_
#define V8_EXPERIMENTAL_REDLINE_MUTATORS_WASM_INVALID_H_

#include "experimental/redline/mutators/mutator.h"

namespace redline {

// Inserts a typed invalid WebAssembly module variant inside a guarded try block
// to test decoder and validator error paths without changing earlier drivers.
class WasmInvalidMutator final : public Mutator {
 public:
  WasmInvalidMutator();
  ~WasmInvalidMutator() override = default;

  bool Mutate(Builder& builder, MutationContext& ctx) override;
  bool requires_wasm() const override { return true; }
};

}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_MUTATORS_WASM_INVALID_H_
