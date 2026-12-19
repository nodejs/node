// Use of this source code is governed by a BSD-style license that can be
// Copyright 2021 the V8 project authors. All rights reserved.
// found in the LICENSE file.

#ifndef V8_BASELINE_X64_BASELINE_COMPILER_X64_INL_H_
#define V8_BASELINE_X64_BASELINE_COMPILER_X64_INL_H_

#include "src/base/macros.h"
#include "src/baseline/baseline-compiler.h"
#include "src/codegen/interface-descriptors.h"

namespace v8 {
namespace internal {
namespace baseline {

#define __ basm_.

// A builtin call/jump mode that is used then short builtin calls feature is
// not enabled.
constexpr BuiltinCallJumpMode kFallbackBuiltinCallJumpModeForBaseline =
    BuiltinCallJumpMode::kIndirect;

void BaselineCompiler::Prologue() {
  ASM_CODE_COMMENT(&masm_);
  DCHECK_EQ(kJSFunctionRegister, kJavaScriptCallTargetRegister);
  int max_frame_size = bytecode_->max_frame_size();
  {
    // BaselineOutOfLinePrologue is called before this code has a frame
    // (rsp % 16 == 8), and builds the frame for it. Its deopt continuation
    // (BaselineOutOfLinePrologueDeopt) is entered by the deoptimizer, not
    // through a call, so it needs no exemption.
    MacroAssembler::NoSpAlignmentCheckScope no_sp_alignment_check(&masm_);
    CallBuiltin<Builtin::kBaselineOutOfLinePrologue>(
        kContextRegister, kJSFunctionRegister, kJavaScriptCallArgCountRegister,
        max_frame_size, kJavaScriptCallNewTargetRegister, bytecode_);
  }
#ifdef V8_ENABLE_CET_SHADOW_STACK
  __ MaybeEmitPlaceHolderForDeopt();
#endif  // V8_ENABLE_CET_SHADOW_STACK

  PrologueFillFrame();
  __ masm()->AssertSpAlignedForCall();
}

void BaselineCompiler::PrologueFillFrame() {
  ASM_CODE_COMMENT(&masm_);
  // Inlined register frame fill
  interpreter::Register new_target_or_generator_register =
      bytecode_->incoming_new_target_or_generator_register();
  if (v8_flags.debug_code) {
    __ masm()->Cmp(kInterpreterAccumulatorRegister,
                   handle(ReadOnlyRoots(local_isolate_).undefined_value(),
                          local_isolate_));
    __ masm()->Assert(equal, AbortReason::kUnexpectedValue);
  }
  int register_count = bytecode_->register_count();
  // Magic value
  const int kLoopUnrollSize = 8;
  const int new_target_index = new_target_or_generator_register.index();
  const bool has_new_target = new_target_index != kMaxInt;
  if (has_new_target) {
    DCHECK_LE(new_target_index, register_count);
    for (int i = 0; i < new_target_index; i++) {
      __ PushUnpadded(kInterpreterAccumulatorRegister);
    }
    // Push new_target_or_generator.
    __ PushUnpadded(kJavaScriptCallNewTargetRegister);
    register_count -= new_target_index + 1;
  }
  if (register_count < 2 * kLoopUnrollSize) {
    // If the frame is small enough, just unroll the frame fill completely.
    for (int i = 0; i < register_count; ++i) {
      __ PushUnpadded(kInterpreterAccumulatorRegister);
    }
  } else {
    // Extract the first few registers to round to the unroll size.
    int first_registers = register_count % kLoopUnrollSize;
    for (int i = 0; i < first_registers; ++i) {
      __ PushUnpadded(kInterpreterAccumulatorRegister);
    }
    BaselineAssembler::ScratchRegisterScope scope(&basm_);
    Register scratch = scope.AcquireScratch();
    __ Move(scratch, register_count / kLoopUnrollSize);
    // We enter the loop unconditionally, so make sure we need to loop at least
    // once.
    DCHECK_GT(register_count / kLoopUnrollSize, 0);
    Label loop;
    __ Bind(&loop);
    for (int i = 0; i < kLoopUnrollSize; ++i) {
      __ PushUnpadded(kInterpreterAccumulatorRegister);
    }
    __ masm()->decl(scratch);
    __ masm()->j(greater, &loop);
  }
  if (V8_X64_16BYTE_STACK_ALIGNMENT_BOOL &&
      (bytecode_->register_count() & 1) != 0) {
    __ PushUnpadded(kInterpreterAccumulatorRegister);
  }
}

void BaselineCompiler::VerifyFrameSize() {
  ASM_CODE_COMMENT(&masm_);
  __ Move(kScratchRegister, rsp);
  __ masm()->addq(
      kScratchRegister,
      Immediate(RoundUp(
          InterpreterFrameConstants::kFixedFrameSizeFromFp +
              bytecode_->frame_size(),
          V8_X64_16BYTE_STACK_ALIGNMENT_BOOL ? 2 * kSystemPointerSize : 1)));
  __ masm()->cmpq(kScratchRegister, rbp);
  __ masm()->Assert(equal, AbortReason::kUnexpectedStackPointer);
}

#undef __

}  // namespace baseline
}  // namespace internal
}  // namespace v8

#endif  // V8_BASELINE_X64_BASELINE_COMPILER_X64_INL_H_
