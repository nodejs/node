// Copyright 2021 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_COMPILER_FAST_API_CALLS_H_
#define V8_COMPILER_FAST_API_CALLS_H_

#include "include/v8-fast-api-calls.h"
#include "src/compiler/graph-assembler.h"

namespace v8 {
namespace internal {
namespace compiler {
namespace fast_api_call {

bool CanOptimizeFastSignature(const CFunctionInfo* c_signature);

inline bool NeedsEagerFrameState(const CFunctionInfo* signature) {
  for (unsigned i = 0; i < signature->ArgumentCount(); ++i) {
    CTypeInfo::Type type = signature->ArgumentInfo(i).GetType();
    if (type == CTypeInfo::Type::kPointer ||
        type == CTypeInfo::Type::kSeqOneByteString) {
      return true;
    }
  }
  return false;
}

FastApiCallFunction GetFastApiCallTarget(
    JSHeapBroker* broker, FunctionTemplateInfoRef function_template_info,
    size_t arg_count);

}  // namespace fast_api_call
}  // namespace compiler
}  // namespace internal
}  // namespace v8

#endif  // V8_COMPILER_FAST_API_CALLS_H_
