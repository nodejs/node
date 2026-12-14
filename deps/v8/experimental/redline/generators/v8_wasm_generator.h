// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Generator that builds WebAssembly modules with V8's random module generator
// and emits a JavaScript harness around one `WasmBytesLiteral` node.

#ifndef V8_EXPERIMENTAL_REDLINE_GENERATORS_V8_WASM_GENERATOR_H_
#define V8_EXPERIMENTAL_REDLINE_GENERATORS_V8_WASM_GENERATOR_H_

#include <vector>

#include "experimental/redline/generators/codegen.h"

namespace redline {

// Generates one WebAssembly module via V8's random module generator, wraps
// its wire bytes in a `WasmBytesLiteral`, instantiates it and invokes exports.
bool GenV8WasmModule(GenContext& ctx, CodeGen& cg,
                     std::vector<fast::Statement*>* out);

}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_GENERATORS_V8_WASM_GENERATOR_H_
