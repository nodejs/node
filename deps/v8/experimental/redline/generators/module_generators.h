// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_EXPERIMENTAL_REDLINE_GENERATORS_MODULE_GENERATORS_H_
#define V8_EXPERIMENTAL_REDLINE_GENERATORS_MODULE_GENERATORS_H_

#include <string>
#include <string_view>
#include <vector>

#include "experimental/redline/fast/ast.h"

namespace redline {

class CodeGen;
struct GenContext;

// Computes a relative module specifier from `from_name` (or empty if
// anonymous/script root) to named bundle module `to_name`.
std::string RelativeModuleSpecifier(std::string_view from_name,
                                    std::string_view to_name);

// Generates a dynamic `import(...)` or `import.defer(...)` expression. Targets
// a named bundle module or an inline ESM data URL, and optionally awaits or
// handles the promise.
bool GenDynamicImport(GenContext& ctx, CodeGen& cg,
                      std::vector<fast::Statement*>* out);

}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_GENERATORS_MODULE_GENERATORS_H_
