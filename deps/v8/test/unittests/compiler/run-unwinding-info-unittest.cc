// Copyright 2016 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "include/v8config.h"
#include "src/objects/foreign.h"

// Test enabled only on supported architectures.
#if V8_OS_LINUX &&                                                 \
    (defined(V8_TARGET_ARCH_X64) || defined(V8_TARGET_ARCH_ARM) || \
     defined(V8_TARGET_ARCH_ARM64))

#include "absl/container/flat_hash_set.h"
#if defined(V8_TARGET_ARCH_ARM64)
#include "src/codegen/arm64/instructions-arm64.h"
#endif
#include "src/diagnostics/eh-frame.h"
#include "src/flags/flags.h"
#include "src/objects/deoptimization-data-inl.h"
#include "src/objects/objects-inl.h"
#include "src/objects/objects.h"
#include "test/unittests/compiler/function-tester.h"
#include "test/unittests/test-utils.h"

namespace v8::internal::compiler {

using RunUnwindingInfoTest = TestWithPlatform;

TEST_F(RunUnwindingInfoTest, RunUnwindingInfo) {
  SaveFlags save_flags;
  v8_flags.perf_prof_unwinding_info.Set(true);
  v8_flags.jit_fuzzing.Set(true);
  v8_flags.concurrent_recompilation.Set(false);
  FlagList::EnforceFlagImplications();

  IsolateWithContextWrapper isolate_wrapper;
  i::Isolate* i_isolate = isolate_wrapper.isolate();

  FunctionTester tester(i_isolate,
                        "(function (x) {\n"
                        "  function f(x) { return x*x; }\n"
                        "  return x > 0 ? x+1 : f(x);\n"
                        "})");

  for (int i = 0; i < 500; ++i) {
    tester.Call(tester.NewNumber(-1));
  }

  EXPECT_TRUE(tester.function->code(i_isolate)->has_unwinding_info());
}

namespace {

#if defined(V8_TARGET_ARCH_X64)
constexpr int kRbpDwarfCode = 6;
#elif defined(V8_TARGET_ARCH_ARM)
constexpr int kLrDwarfCode = 14;
#elif defined(V8_TARGET_ARCH_ARM64)
constexpr int kFpDwarfCode = 29;
constexpr int kLrDwarfCode = 30;
#endif

// The rules a code object's unwinding info gives for one pc offset.
struct UnwindingRules {
  int cfa_register = -1;
  int cfa_offset = -1;
  absl::flat_hash_set<int> saved_registers;
};

// Applies the directives in [start, end) up to the row covering {pc_offset}.
// Returns false once a row starting beyond {pc_offset} is reached.
bool ApplyDirectives(const uint8_t* start, const uint8_t* end, int pc_offset,
                     int* location, UnwindingRules* rules) {
  EhFrameIterator iterator(start, end);
  auto advance = [&](uint32_t factored_delta) {
    *location += factored_delta * EhFrameConstants::kCodeAlignmentFactor;
    return *location <= pc_offset;
  };
  while (!iterator.Done()) {
    uint8_t bytecode = iterator.GetNextByte();
    if ((bytecode >> EhFrameConstants::kLocationMaskSize) ==
        EhFrameConstants::kLocationTag) {
      if (!advance(bytecode & EhFrameConstants::kLocationMask)) return false;
      continue;
    }
    if ((bytecode >> EhFrameConstants::kSavedRegisterMaskSize) ==
        EhFrameConstants::kSavedRegisterTag) {
      rules->saved_registers.insert(bytecode &
                                    EhFrameConstants::kSavedRegisterMask);
      iterator.GetNextULeb128();
      continue;
    }
    if ((bytecode >> EhFrameConstants::kFollowInitialRuleMaskSize) ==
        EhFrameConstants::kFollowInitialRuleTag) {
      rules->saved_registers.erase(bytecode &
                                   EhFrameConstants::kFollowInitialRuleMask);
      continue;
    }
    switch (static_cast<EhFrameConstants::DwarfOpcodes>(bytecode)) {
      case EhFrameConstants::DwarfOpcodes::kNop:
        break;
      case EhFrameConstants::DwarfOpcodes::kAdvanceLoc1:
        if (!advance(iterator.GetNextByte())) return false;
        break;
      case EhFrameConstants::DwarfOpcodes::kAdvanceLoc2:
        if (!advance(iterator.GetNextUInt16())) return false;
        break;
      case EhFrameConstants::DwarfOpcodes::kAdvanceLoc4:
        if (!advance(iterator.GetNextUInt32())) return false;
        break;
      case EhFrameConstants::DwarfOpcodes::kRestoreExtended:
      case EhFrameConstants::DwarfOpcodes::kSameValue:
        rules->saved_registers.erase(iterator.GetNextULeb128());
        break;
      case EhFrameConstants::DwarfOpcodes::kDefCfa:
        rules->cfa_register = iterator.GetNextULeb128();
        rules->cfa_offset = iterator.GetNextULeb128();
        break;
      case EhFrameConstants::DwarfOpcodes::kDefCfaRegister:
        rules->cfa_register = iterator.GetNextULeb128();
        break;
      case EhFrameConstants::DwarfOpcodes::kDefCfaOffset:
        rules->cfa_offset = iterator.GetNextULeb128();
        break;
      case EhFrameConstants::DwarfOpcodes::kOffsetExtendedSf:
        rules->saved_registers.insert(iterator.GetNextULeb128());
        iterator.GetNextSLeb128();
        break;
      default:
        UNREACHABLE();
    }
  }
  return true;
}

UnwindingRules GetUnwindingRulesAt(Tagged<Code> code, int pc_offset) {
  const uint8_t* start =
      reinterpret_cast<const uint8_t*>(code->unwinding_info_start());
  const uint8_t* end =
      reinterpret_cast<const uint8_t*>(code->unwinding_info_end());
  const uint8_t* fde_end = end - EhFrameConstants::kEhFrameHdrSize -
                           EhFrameConstants::kEhFrameTerminatorSize;
  EhFrameIterator fde_iterator(start, fde_end);
  fde_iterator.SkipToFdeDirectives();
  const uint8_t* fde_directives =
      static_cast<const uint8_t*>(fde_iterator.current_address());
  // The encoded CIE size does not include the size field itself.
  const int cie_size =
      base::ReadUnalignedValue<uint32_t>(reinterpret_cast<Address>(start)) +
      kInt32Size;
  UnwindingRules rules;
  int location = 0;
  CHECK(ApplyDirectives(start + EhFrameConstants::kInitialStateOffsetInCie,
                        start + cie_size, pc_offset, &location, &rules));
  ApplyDirectives(fde_directives, fde_end, pc_offset, &location, &rules);
  return rules;
}

void ExpectFrame(Tagged<Code> code, int pc_offset, bool has_frame) {
  UnwindingRules rules = GetUnwindingRulesAt(code, pc_offset);
#if defined(V8_TARGET_ARCH_X64)
  // The return address is the only slot above RSP outside a frame, and the
  // saved RBP follows it inside one.
  if (has_frame) {
    EXPECT_EQ(kRbpDwarfCode, rules.cfa_register) << "at " << pc_offset;
    EXPECT_EQ(2 * kSystemPointerSize, rules.cfa_offset) << "at " << pc_offset;
  } else {
    EXPECT_NE(kRbpDwarfCode, rules.cfa_register) << "at " << pc_offset;
    EXPECT_EQ(kSystemPointerSize, rules.cfa_offset) << "at " << pc_offset;
  }
  EXPECT_EQ(has_frame, rules.saved_registers.contains(kRbpDwarfCode))
      << "at " << pc_offset;
#else
  EXPECT_EQ(has_frame, rules.saved_registers.contains(kLrDwarfCode))
      << "at " << pc_offset;
#if defined(V8_TARGET_ARCH_ARM64)
  EXPECT_EQ(has_frame, rules.saved_registers.contains(kFpDwarfCode))
      << "at " << pc_offset;
#endif
#endif
}

// Returns the TurboFan code of the function that calling {source} returns
// after optimizing it.
Tagged<Code> GetOptimizedCode(i::Isolate* i_isolate, const char* source) {
  FunctionTester tester(i_isolate, source);
  DirectHandle<JSFunction> function =
      Cast<JSFunction>(tester.Call().ToHandleChecked());
  Tagged<Code> code = function->code(i_isolate);
  CHECK_EQ(CodeKind::TURBOFAN_JS, code->kind());
  CHECK(code->has_unwinding_info());
  return code;
}

int DeoptExitStart(Tagged<Code> code) {
  return Cast<DeoptimizationData>(code->deoptimization_data())
      ->DeoptExitStart()
      .value();
}

// Returns the offset of the code that directly precedes the deoptimization
// exits and runs in their frames, or of the exits themselves without such code.
int DeoptJumpsStart(Tagged<Code> code) {
#if defined(V8_TARGET_ARCH_ARM64)
  // The exits call the jumps to the deoptimization entries, and the first exit
  // calls the first of them.
  Address first_exit = code->instruction_start() + DeoptExitStart(code);
  Instruction* call = reinterpret_cast<Instruction*>(first_exit);
  CHECK(call->IsBranchAndLink());
  Address target = reinterpret_cast<Address>(call->ImmPCOffsetTarget());
  CHECK_LT(target, first_exit);
  return static_cast<int>(target - code->instruction_start());
#else
  return DeoptExitStart(code);
#endif
}

void SetFlagsForOptimizedCode() {
  v8_flags.perf_prof_unwinding_info.Set(true);
  v8_flags.allow_natives_syntax.Set(true);
#ifdef V8_ENABLE_MAGLEV
  v8_flags.optimize_on_next_call_optimizes_to_maglev.Overwrite(false);
#endif
  FlagList::EnforceFlagImplications();
}

}  // namespace

// Out-of-line code runs in the frame of the instruction that jumps to it, not
// in the state left by the last block.
TEST_F(RunUnwindingInfoTest, OutOfLineCodeAfterReturn) {
  // Without write barriers {f} has no out-of-line code.
  if (!v8_flags.turbofan || v8_flags.disable_write_barriers) GTEST_SKIP();
  SaveFlags save_flags;
  SetFlagsForOptimizedCode();

  IsolateWithContextWrapper isolate_wrapper;
  i::Isolate* i_isolate = isolate_wrapper.isolate();

  // The only return in {f} is in the catch block. It is deferred, so it comes
  // last and leaves the frame deconstructed ahead of the out-of-line write
  // barrier, which is the last out-of-line code.
  Tagged<Code> code = GetOptimizedCode(i_isolate,
                                       "(function () {\n"
                                       "  function f(o, v) {\n"
                                       "    try {\n"
                                       "      o.x = v;\n"
                                       "      throw o;\n"
                                       "    } catch (e) {\n"
                                       "      return e;\n"
                                       "    }\n"
                                       "  }\n"
                                       "  %PrepareFunctionForOptimization(f);\n"
                                       "  const o = {x: {}};\n"
                                       "  f(o, {});\n"
                                       "  f(o, {});\n"
                                       "  %OptimizeFunctionOnNextCall(f);\n"
                                       "  f(o, {});\n"
                                       "  return f;\n"
                                       "})");
  ExpectFrame(code, DeoptJumpsStart(code) - 1, true);
  ExpectFrame(code, DeoptExitStart(code), true);
}

// The deoptimization exits run in the frame of the instruction that reaches
// them as well.
#if defined(V8_TARGET_ARCH_X64) && defined(V8_IS_TSAN)
// The loads in {g} have out-of-line code under TSAN.
#define MAYBE_DeoptimizationExitsAfterReturn \
  DISABLED_DeoptimizationExitsAfterReturn
#else
#define MAYBE_DeoptimizationExitsAfterReturn DeoptimizationExitsAfterReturn
#endif
TEST_F(RunUnwindingInfoTest, MAYBE_DeoptimizationExitsAfterReturn) {
  if (!v8_flags.turbofan) GTEST_SKIP();
  SaveFlags save_flags;
  SetFlagsForOptimizedCode();

  IsolateWithContextWrapper isolate_wrapper;
  i::Isolate* i_isolate = isolate_wrapper.isolate();

  // As above, but without out-of-line code, so that nothing but the exits
  // themselves restores the frame after the return.
  Tagged<Code> code = GetOptimizedCode(i_isolate,
                                       "(function () {\n"
                                       "  function g(o) {\n"
                                       "    try {\n"
                                       "      throw o.x;\n"
                                       "    } catch (e) {\n"
                                       "      return e;\n"
                                       "    }\n"
                                       "  }\n"
                                       "  %PrepareFunctionForOptimization(g);\n"
                                       "  const o = {x: {}};\n"
                                       "  g(o);\n"
                                       "  g(o);\n"
                                       "  %OptimizeFunctionOnNextCall(g);\n"
                                       "  g(o);\n"
                                       "  return g;\n"
                                       "})");
  ExpectFrame(code, DeoptJumpsStart(code) - 1, false);
  ExpectFrame(code, DeoptJumpsStart(code), true);
  ExpectFrame(code, DeoptExitStart(code), true);
}

// TODO(ssanfilippo) Build low-level graph and check that state is correctly
// restored in the following situation:
//
//                         +-----------------+
//                         |     no frame    |---+
//  check that a           +-----------------+   |
//  a noframe state        | construct frame |<--+
//  is restored here  -->  +-----------------+   |
//                         | construct frame |<--+
//                         +-----------------+
//
// Same for <construct>/<destruct>/<destruct> (a <construct> status is restored)

// TODO(ssanfilippo) Intentionally reach a BB with different initial states
// and check that the UnwindingInforWriter fails in debug mode:
//
//      +----------------+
//  +---|     State A    |
//  |   +----------------+
//  |   |  State B != A  |---+
//  |   +----------------+   |
//  +-->|  Failure here  |<--+
//      +----------------+

}  // namespace v8::internal::compiler

#endif
