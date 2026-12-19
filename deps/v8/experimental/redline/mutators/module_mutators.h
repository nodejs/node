// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_EXPERIMENTAL_REDLINE_MUTATORS_MODULE_MUTATORS_H_
#define V8_EXPERIMENTAL_REDLINE_MUTATORS_MODULE_MUTATORS_H_

#include "experimental/redline/mutators/mutator.h"

namespace redline {

// Builds and mutates multi-module ESM `--bundle` graphs. Rewires static
// imports, cycles, Top-Level Await, `import defer`, live bindings,
// re-exports, `import.meta`, dynamic imports, and JSON attributes. Disabled by
// default (weight 0).
class ModuleGraphMutator final : public Mutator {
 public:
  ModuleGraphMutator();
  bool Mutate(Builder& b, MutationContext& ctx) override;
};

}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_MUTATORS_MODULE_MUTATORS_H_
