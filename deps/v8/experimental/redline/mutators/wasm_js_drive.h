// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_EXPERIMENTAL_REDLINE_MUTATORS_WASM_JS_DRIVE_H_
#define V8_EXPERIMENTAL_REDLINE_MUTATORS_WASM_JS_DRIVE_H_

#include "experimental/redline/mutators/mutator.h"

namespace redline {

// Inserts plain JavaScript statements that drive an existing WebAssembly
// module (`WasmBytesLiteral`) through compilation, tiering, JS-to-Wasm
// optimization, multi-instance sharing, resource operations and JSPI.
class WasmJsDriveMutator final : public Mutator {
 public:
  WasmJsDriveMutator();

  bool Mutate(Builder& b, MutationContext& ctx) override;
  bool requires_wasm() const override { return true; }
  void SetNatives(bool natives) override { natives_ = natives; }

 private:
  bool natives_ = true;
};

}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_MUTATORS_WASM_JS_DRIVE_H_
