// Copyright 2020 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_BUILTINS_BUILTINS_WASM_GEN_H_
#define V8_BUILTINS_BUILTINS_WASM_GEN_H_

#include "src/codegen/code-stub-assembler.h"

namespace v8 {
namespace internal {

class WasmBuiltinsAssembler : public CodeStubAssembler {
 public:
  explicit WasmBuiltinsAssembler(compiler::CodeAssemblerState* state)
      : CodeStubAssembler(state) {}

  TNode<WasmTrustedInstanceData> LoadInstanceDataFromFrame();

  TNode<NativeContext> LoadContextFromWasmOrJsFrame();

  TNode<NativeContext> LoadContextFromInstanceData(
      TNode<WasmTrustedInstanceData>);

  TNode<FixedArray> LoadTablesFromInstanceData(TNode<WasmTrustedInstanceData>);

  TNode<FixedArray> LoadFuncRefsFromInstanceData(
      TNode<WasmTrustedInstanceData>);

  TNode<Float64T> StringToFloat64(TNode<String>);

  TNode<BoolT> InSharedSpace(TNode<HeapObject>);

  TNode<Object> LoadWasmRefFromSlot(TNode<Object> object,
                                    TNode<IntPtrT> offset);

  TNode<Object> SelectCallIndirectTarget(TNode<BoolT> is_same_instance,
                                         TNode<Smi> same_instance_target,
                                         TNode<Symbol> cross_instance_symbol);
};

}  // namespace internal
}  // namespace v8

#endif  // V8_BUILTINS_BUILTINS_WASM_GEN_H_
