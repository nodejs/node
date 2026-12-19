// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifdef V8_ENABLE_MAGLEV

#include "src/api/api-inl.h"
#include "src/execution/simulator.h"
#include "src/maglev/maglev-assembler-inl.h"
#include "src/maglev/maglev-assembler.h"
#include "src/maglev/maglev-code-generator.h"
#include "src/maglev/maglev-compilation-info.h"
#include "src/maglev/maglev-compiler.h"
#include "src/maglev/maglev-graph.h"
#include "test/unittests/maglev/maglev-test.h"

#if V8_TARGET_ARCH_PPC64

namespace v8 {
namespace internal {
namespace maglev {

// Regression tests for the sticky XER.SO overflow-check hazard: seed a
// genuine overflow (which sets the sticky summary bit), then verify that
// checked Smi inc/dec only takes its overflow path on real overflows.
class MaglevPpcAssemblerTest : public MaglevTest {
 public:
  MaglevPpcAssemblerTest()
      : MaglevTest(),
        codegen_state(nullptr, nullptr, nullptr, 0),
        as(isolate(), zone(), &codegen_state) {
    // Default scratch list {r26, ip} includes callee-saved r26. Since
    // test-generated code has no prologue, restrict to volatile ip only.
    *as.GetScratchRegisterList() = RegList{ip};
  }

  Handle<Code> FinalizeAndRun(Label* pass, Label* fail) {
    as.bind(pass);
    as.Ret();
    as.bind(fail);
    as.AssertUnreachable(AbortReason::kNoReason);
    CodeDesc desc;
    as.GetCode(isolate(), &desc);
    Factory::CodeBuilder build(isolate(), desc, CodeKind::FOR_TESTING);
    auto res = build.TryBuild().ToHandleChecked();
    using Function = GeneratedCode<Address()>;
    auto fun = Function::FromAddress(isolate(), res->instruction_start());
    fun.Call();
    return res;
  }

  // Genuinely overflows 64-bit addition, setting the sticky XER.SO bit.
  void SeedStickyOverflow() {
    as.Move(r9, static_cast<intptr_t>(0x7fffffffffffffff));
    as.li(r10, Operand(1));
    as.AddS64(r9, r9, r10, SetOE);
  }

  MaglevCodeGenState codegen_state;
  MaglevAssembler as;
};

TEST_F(MaglevPpcAssemblerTest, StickyOverflowDoesNotAffectSmiAddConstant) {
  Label pass, fail;
  as.CodeEntry();
  SeedStickyOverflow();
  as.Move(r5, Smi::FromInt(5));
  as.SmiAddConstant(r5, r5, 1, &fail);
  as.Move(r6, Smi::FromInt(6));
  as.CmpS64(r5, r6);
  as.Assert(Condition::kEqual, AbortReason::kNoReason);
  as.Jump(&pass);
  FinalizeAndRun(&pass, &fail);
}

TEST_F(MaglevPpcAssemblerTest, StickyOverflowDoesNotAffectSmiSubConstant) {
  Label pass, fail;
  as.CodeEntry();
  SeedStickyOverflow();
  as.Move(r5, Smi::FromInt(5));
  as.SmiSubConstant(r5, r5, 1, &fail);
  as.Move(r6, Smi::FromInt(4));
  as.CmpS64(r5, r6);
  as.Assert(Condition::kEqual, AbortReason::kNoReason);
  as.Jump(&pass);
  FinalizeAndRun(&pass, &fail);
}

TEST_F(MaglevPpcAssemblerTest, SmiAddConstantCatchesRealOverflow) {
  Label pass, fail;
  as.CodeEntry();
  as.Move(r5, Smi::FromInt(Smi::kMaxValue));
  as.SmiAddConstant(r5, r5, 1, &pass);
  as.Jump(&fail);
  FinalizeAndRun(&pass, &fail);
}

TEST_F(MaglevPpcAssemblerTest, SmiSubConstantCatchesRealOverflow) {
  Label pass, fail;
  as.CodeEntry();
  as.Move(r5, Smi::FromInt(Smi::kMinValue));
  as.SmiSubConstant(r5, r5, 1, &pass);
  as.Jump(&fail);
  FinalizeAndRun(&pass, &fail);
}

}  // namespace maglev
}  // namespace internal
}  // namespace v8

#endif  // V8_TARGET_ARCH_PPC64
#endif  // V8_ENABLE_MAGLEV
