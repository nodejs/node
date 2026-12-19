// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/wasm/local-liveness.h"

#include <initializer_list>
#include <vector>

#include "src/wasm/function-body-decoder-impl.h"
#include "src/wasm/wasm-opcodes-inl.h"
#include "test/common/wasm/wasm-macro-gen.h"
#include "test/unittests/test-utils.h"

namespace v8::internal::wasm {

namespace {

class WasmLocalLivenessTest : public TestWithZone {
 protected:
  // Finds the `nth` (0-based) instruction with `opcode` in `code`, stepping by
  // decoded instruction length so matching immediate bytes are not matched.
  static const uint8_t* FindOpcode(const std::vector<uint8_t>& code,
                                   uint8_t opcode, size_t nth = 0) {
    WasmDetectedFeatures unused_detected_features;
    constexpr FixedSizeSignature<ValueType, 0, 0> kNoSig;
    WasmDecoder<Decoder::NoValidationTag> decoder(
        nullptr, nullptr, WasmEnabledFeatures::All(), &unused_detected_features,
        &kNoSig, code.data(), code.data() + code.size());
    size_t count = 0;
    const uint8_t* pc = code.data();
    const uint8_t* end = code.data() + code.size();
    while (pc < end) {
      if (*pc == opcode) {
        if (count == nth) return pc;
        count++;
      }
      pc += WasmDecoder<Decoder::NoValidationTag>::OpcodeLength(&decoder, pc);
    }
    UNREACHABLE();
  }

  void ExpectLiveLocals(const LocalLiveness* liveness, const uint8_t* pc,
                        std::initializer_list<uint32_t> expected) {
    ASSERT_NE(liveness, nullptr);
    base::Vector<const uint64_t> bits = liveness->LiveLocalsAt(pc);
    ASSERT_FALSE(bits.empty());
    std::vector<uint32_t> actual;
    for (uint32_t i = 0; i < liveness->num_locals(); ++i) {
      if (LocalLiveness::IsLive(bits, i)) actual.push_back(i);
    }
    EXPECT_EQ(actual, std::vector<uint32_t>(expected));
  }
};

TEST_F(WasmLocalLivenessTest, EmptyOrNoCalls) {
  std::vector<uint8_t> empty_code;
  EXPECT_EQ(LocalLiveness::Compute(zone(), base::VectorOf(empty_code), 2),
            nullptr);
  std::vector<uint8_t> code = {WASM_LOCAL_GET(0), kExprDrop, kExprEnd};
  EXPECT_EQ(LocalLiveness::Compute(zone(), base::VectorOf(code), 2), nullptr);
  std::vector<uint8_t> call_code = {kExprCallFunction, 0, kExprEnd};
  EXPECT_EQ(LocalLiveness::Compute(zone(), base::VectorOf(call_code), 0),
            nullptr);
}

TEST_F(WasmLocalLivenessTest, StraightLineReuseAndTee) {
  // local 0: read after call -> live
  // local 1: written before call, never read after -> dead
  // local 2: overwritten with local.set after call, then read -> dead
  // local 3: overwritten with local.tee after call, then read -> dead
  // local 4: read after call, then overwritten -> live
  std::vector<uint8_t> code = {
      WASM_LOCAL_SET(1, WASM_ZERO),
      kExprCallFunction,
      0,
      WASM_LOCAL_GET(0),
      kExprDrop,
      WASM_LOCAL_SET(2, WASM_ZERO),
      WASM_LOCAL_GET(2),
      kExprDrop,
      WASM_LOCAL_TEE(3, WASM_ZERO),
      kExprDrop,
      WASM_LOCAL_GET(3),
      kExprDrop,
      WASM_LOCAL_GET(4),
      kExprDrop,
      WASM_LOCAL_SET(4, WASM_ZERO),
      kExprEnd,
  };
  LocalLiveness* liveness =
      LocalLiveness::Compute(zone(), base::VectorOf(code), 5);
  ExpectLiveLocals(liveness, FindOpcode(code, kExprCallFunction), {0, 4});
}

TEST_F(WasmLocalLivenessTest, MultiWordLocals) {
  // Exercise bitsets spanning > 2 uint64_t words (> 128 locals).
  constexpr uint32_t kNumLocals = 150;
  std::vector<uint8_t> code = {
      kExprI32Const,     1,
      kExprLocalSet,     U32V_2(130),
      kExprCallFunction, 0,
      kExprLocalGet,     U32V_1(0),
      kExprDrop,         kExprLocalGet,
      U32V_1(63),        kExprDrop,
      kExprLocalGet,     U32V_2(64),
      kExprDrop,         kExprLocalGet,
      U32V_2(149),       kExprDrop,
      kExprEnd,
  };
  LocalLiveness* liveness =
      LocalLiveness::Compute(zone(), base::VectorOf(code), kNumLocals);
  ExpectLiveLocals(liveness, FindOpcode(code, kExprCallFunction),
                   {0, 63, 64, 149});
}

TEST_F(WasmLocalLivenessTest, IfElseKillAndPartialKill) {
  // local 0: overwritten in BOTH then and else -> dead at call
  // local 1: overwritten only in then -> live at call
  // local 2: overwritten only in else -> live at call
  // local 3: overwritten in if-without-else -> live at call
  std::vector<uint8_t> code = {
      kExprCallFunction,
      0,
      WASM_I32V_1(1),
      kExprIf,
      kVoidCode,
      WASM_LOCAL_SET(0, WASM_ZERO),
      WASM_LOCAL_SET(1, WASM_ZERO),
      kExprElse,
      WASM_LOCAL_SET(0, WASM_ZERO),
      WASM_LOCAL_SET(2, WASM_ZERO),
      kExprEnd,
      WASM_I32V_1(1),
      kExprIf,
      kVoidCode,
      WASM_LOCAL_SET(3, WASM_ZERO),
      kExprEnd,
      WASM_LOCAL_GET(0),
      kExprDrop,
      WASM_LOCAL_GET(1),
      kExprDrop,
      WASM_LOCAL_GET(2),
      kExprDrop,
      WASM_LOCAL_GET(3),
      kExprDrop,
      kExprEnd,
  };
  LocalLiveness* liveness =
      LocalLiveness::Compute(zone(), base::VectorOf(code), 4);
  ExpectLiveLocals(liveness, FindOpcode(code, kExprCallFunction), {1, 2, 3});
}

TEST_F(WasmLocalLivenessTest, LoopBackedgeAndLoopInternalDeadLocal) {
  // Inside loop:
  // - local 0 is read before call -> live across backedge at call!
  // - local 1 is always written before read at loop top -> dead at call!
  // - local 2 is read only before entering loop -> dead at call!
  // - local 3 is read after loop -> live at call!
  std::vector<uint8_t> code = {
      WASM_LOCAL_GET(2),
      kExprDrop,
      kExprLoop,
      kVoidCode,
      WASM_LOCAL_GET(0),
      kExprDrop,
      WASM_LOCAL_SET(1, WASM_ZERO),
      WASM_LOCAL_GET(1),
      kExprDrop,
      kExprCallFunction,
      0,
      WASM_I32V_1(1),
      kExprBrIf,
      0,
      kExprEnd,
      WASM_LOCAL_GET(3),
      kExprDrop,
      kExprEnd,
  };
  LocalLiveness* liveness =
      LocalLiveness::Compute(zone(), base::VectorOf(code), 4);
  ExpectLiveLocals(liveness, FindOpcode(code, kExprCallFunction), {0, 3});
}

TEST_F(WasmLocalLivenessTest, NestedLoopsMultiPassConvergence) {
  // Local 0 is read at the top of the outer loop; call is inside the inner
  // loop. Backward propagation must carry local 0 across both loop headers.
  std::vector<uint8_t> code = {
      kExprLoop,         kVoidCode, WASM_LOCAL_GET(0),
      kExprDrop,         kExprLoop, kVoidCode,
      kExprCallFunction, 0,         WASM_I32V_1(1),
      kExprBrIf,         0,         kExprEnd,
      WASM_I32V_1(1),    kExprBrIf, 0,
      kExprEnd,          kExprEnd,
  };
  LocalLiveness* liveness =
      LocalLiveness::Compute(zone(), base::VectorOf(code), 2);
  ExpectLiveLocals(liveness, FindOpcode(code, kExprCallFunction), {0});
}

TEST_F(WasmLocalLivenessTest, BranchesBrTableAndBrOnCast) {
  // Call 0 followed by br_if to outer block reading local 0, then local.set 0
  // on fallthrough: local 0 MUST stay live at Call 0 (br_if splits block).
  // Call 1 followed by br_table targeting block reading local 1 or block
  // reading local 2 -> both 1 and 2 live at Call 1.
  // Call 2 followed by br_on_cast to block reading local 3 -> 3 live at Call 2.
  std::vector<uint8_t> code = {
      kExprBlock,
      kVoidCode,  // outer (reads 0)
      kExprBlock,
      kVoidCode,  // target3 (reads 3)
      kExprBlock,
      kVoidCode,  // target2 (reads 2)
      kExprBlock,
      kVoidCode,  // target1 (reads 1)
      kExprCallFunction,
      0,  // call #0
      WASM_I32V_1(1),
      kExprBrIf,
      3,  // branches to outer
      WASM_LOCAL_SET(0, WASM_ZERO),
      kExprCallRef,
      0,  // call #1
      WASM_I32V_1(0),
      kExprBrTable,
      1,
      0,
      1,  // targets target1 (0) and target2 (1)
      kExprEnd,
      WASM_LOCAL_GET(1),
      kExprDrop,
      kExprCallIndirect,
      0,
      0,  // call #2
      kExprLocalGet,
      4,
      // br_on_cast flags=0 depth=1 (target3) src=any tgt=eq
      kGCPrefix,
      static_cast<uint8_t>(kExprBrOnCast & 0xFF),
      0,
      1,
      kAnyRefCode,
      kEqRefCode,
      kExprDrop,
      kExprReturn,
      kExprEnd,
      WASM_LOCAL_GET(2),
      kExprDrop,
      kExprReturn,
      kExprEnd,
      WASM_LOCAL_GET(3),
      kExprDrop,
      kExprReturn,
      kExprEnd,
      WASM_LOCAL_GET(0),
      kExprDrop,
      kExprEnd,
  };
  LocalLiveness* liveness =
      LocalLiveness::Compute(zone(), base::VectorOf(code), 5);
  ExpectLiveLocals(liveness, FindOpcode(code, kExprCallFunction),
                   {0, 1, 2, 3, 4});
  ExpectLiveLocals(liveness, FindOpcode(code, kExprCallRef), {1, 2, 3, 4});
  ExpectLiveLocals(liveness, FindOpcode(code, kExprCallIndirect), {3, 4});
}

TEST_F(WasmLocalLivenessTest, TryTableOuterAndNestedHandlers) {
  // Structure (each call returns on normal completion so fallthrough cannot
  // mask missing exception handler edges):
  //   block $outer_catch (reads local 0)
  //     block $inner_catch (reads local 1)
  //       try_table (catch $tag0 -> $outer_catch)
  //         if (cond)
  //           call #0; return  ;; outer try_table only -> {0}
  //         end
  //         if (cond)
  //           try_table (catch $tag1 -> $inner_catch)  ;; no catch_all!
  //             call #1; return  ;; both outer and inner handlers -> {0, 1}
  //           end
  //         end
  //         if (cond)
  //           try_table (0 clauses)  ;; preserves outer handler
  //             call #2; throw 0  ;; outer handler -> {0}
  //           end
  //         end
  //         if (cond)
  //           try_table (catch_all_ref -> $inner_catch)  ;; blocks outer!
  //             call #3; throw_ref  ;; inner handler only -> {1}
  //           end
  //         end
  //         try_table (catch_all -> $inner_catch)  ;; catch_all blocks outer!
  //           call #4; return  ;; inner handler only -> {1}
  //         end
  //       end
  //       return
  //     end  ;; $inner_catch
  //     local.get 1; drop; return
  //   end  ;; $outer_catch
  //   local.get 0; drop
  std::vector<uint8_t> code = {
      kExprBlock,
      kVoidCode,  // $outer_catch
      kExprBlock,
      kVoidCode,  // $inner_catch
      kExprTryTable,
      kVoidCode,
      1,
      kCatch,
      0,
      1,  // catch 0 -> $outer_catch
      kExprI32Const,
      0,
      kExprIf,
      kVoidCode,
      kExprCallFunction,
      0,  // call #0
      kExprReturn,
      kExprEnd,
      kExprI32Const,
      0,
      kExprIf,
      kVoidCode,
      kExprTryTable,
      kVoidCode,
      1,
      kCatch,
      1,
      2,  // catch 1 -> $inner_catch (depth 2: past if + outer try_table)
      kExprCallFunction,
      0,  // call #1
      kExprReturn,
      kExprEnd,
      kExprEnd,
      kExprI32Const,
      0,
      kExprIf,
      kVoidCode,
      // Empty try_table (0 catch clauses) preserves enclosing outer handler.
      kExprTryTable,
      kVoidCode,
      0,
      kExprCallFunction,
      0,  // call #2: reaches outer handler via empty try_table + throw
      kExprThrow,
      0,
      kExprEnd,
      kExprEnd,
      kExprI32Const,
      0,
      kExprIf,
      kVoidCode,
      // Direct throw_ref after a call inside try_table(catch_all_ref).
      kExprTryTable,
      kVoidCode,
      1,
      kCatchAllRef,
      2,  // catch_all_ref -> $inner_catch (past if + outer try_table)
      kExprCallFunction,
      0,  // call #3: catch_all_ref blocks outer -> {1}
      kExprThrowRef,
      kExprEnd,
      kExprEnd,
      kExprTryTable,
      kVoidCode,
      1,
      kCatchAll,
      1,  // catch_all -> $inner_catch
      kExprCallFunction,
      0,  // call #4
      kExprReturn,
      kExprEnd,
      kExprEnd,
      kExprReturn,
      kExprEnd,  // $inner_catch
      WASM_LOCAL_GET(1),
      kExprDrop,
      kExprReturn,
      kExprEnd,  // $outer_catch
      WASM_LOCAL_GET(0),
      kExprDrop,
      kExprEnd,
  };
  LocalLiveness* liveness =
      LocalLiveness::Compute(zone(), base::VectorOf(code), 3);
  ExpectLiveLocals(liveness, FindOpcode(code, kExprCallFunction, 0), {0});
  ExpectLiveLocals(liveness, FindOpcode(code, kExprCallFunction, 1), {0, 1});
  ExpectLiveLocals(liveness, FindOpcode(code, kExprCallFunction, 2), {0});
  ExpectLiveLocals(liveness, FindOpcode(code, kExprCallFunction, 3), {1});
  ExpectLiveLocals(liveness, FindOpcode(code, kExprCallFunction, 4), {1});
}

TEST_F(WasmLocalLivenessTest, TryTableCatchToEnclosingLoop) {
  // Catching to an enclosing loop header must propagate locals read at the top
  // of the loop back into calls inside the try_table.
  std::vector<uint8_t> code = {
      kExprLoop,
      kVoidCode,
      WASM_LOCAL_GET(0),
      kExprDrop,
      kExprTryTable,
      kVoidCode,
      1,
      kCatchAll,
      0,  // depth 0 = loop
      kExprCallFunction,
      0,
      kExprEnd,
      kExprReturn,
      kExprEnd,
      kExprEnd,
  };
  LocalLiveness* liveness =
      LocalLiveness::Compute(zone(), base::VectorOf(code), 2);
  ExpectLiveLocals(liveness, FindOpcode(code, kExprCallFunction), {0});
}

TEST_F(WasmLocalLivenessTest, LegacyEhBailsOutToNull) {
  // Deprecated legacy EH (`try`/`catch`/`catch_all`/`delegate`/`rethrow`)
  // conservatively bails out (returning nullptr -> all locals live), whether
  // reachable or unreachable.
  std::vector<uint8_t> try_catch = {
      kExprTry, kVoidCode,         kExprCallFunction, 0,        kExprCatch,
      0,        WASM_LOCAL_GET(0), kExprDrop,         kExprEnd, kExprEnd,
  };
  EXPECT_EQ(LocalLiveness::Compute(zone(), base::VectorOf(try_catch), 2),
            nullptr);

  std::vector<uint8_t> try_delegate = {
      kExprTry,  kVoidCode,     kExprTry, kVoidCode,     kExprCallFunction,
      0,         kExprDelegate, 0,        kExprCatchAll, WASM_LOCAL_GET(0),
      kExprDrop, kExprEnd,      kExprEnd,
  };
  EXPECT_EQ(LocalLiveness::Compute(zone(), base::VectorOf(try_delegate), 2),
            nullptr);

  std::vector<uint8_t> unreachable_try = {
      kExprCallFunction, 0,        kExprReturn, kExprTry, kVoidCode,
      kExprCatchAll,     kExprEnd, kExprEnd,
  };
  EXPECT_EQ(LocalLiveness::Compute(zone(), base::VectorOf(unreachable_try), 2),
            nullptr);
}

TEST_F(WasmLocalLivenessTest, WasmFXResumeAndSuspend) {
  // Verifies immediate decoding and CFG edges for WasmFX stack-switching
  // opcodes: `resume` (kOnSuspend handler branch + kSwitch + try_table catch),
  // `resume_throw`, `resume_throw_ref`, `suspend`, and `switch`. Each opcode is
  // tested in its own arm so every handler/catch edge is independently
  // observable.
  std::vector<uint8_t> code = {
      kExprBlock,
      kVoidCode,  // $catch_resume (reads local 5)
      kExprBlock,
      kVoidCode,  // $catch_switch (reads local 4)
      kExprBlock,
      kVoidCode,  // $catch_suspend (reads local 3)
      kExprBlock,
      kVoidCode,  // $suspend_target (reads local 0)
      // 1) call #0 followed by `resume` (kOnSuspend -> $suspend_target,
      //    kSwitch) then local.set 0 + return -> only local 0 live.
      kExprI32Const,
      0,
      kExprIf,
      kVoidCode,
      kExprCallFunction,
      0,  // call #0
      kExprResume,
      0,  // cont type 0
      2,  // 2 handlers
      kOnSuspend,
      0,
      1,  // tag 0 -> $suspend_target (depth 1: past if)
      kSwitch,
      1,  // tag 1 (switch, no branch depth)
      kExprI32Const,
      0,
      kExprLocalSet,
      0,
      kExprReturn,
      kExprEnd,
      // 2) call #1 followed by `resume_throw` (with event tag immediate),
      //    then local.get 1 + return -> {0, 1}.
      kExprI32Const,
      0,
      kExprIf,
      kVoidCode,
      kExprCallFunction,
      0,  // call #1
      kExprResumeThrow,
      0,  // cont type 0
      0,  // event tag 0
      1,  // 1 handler
      kOnSuspend,
      0,
      1,  // tag 0 -> $suspend_target
      WASM_LOCAL_GET(1),
      kExprDrop,
      kExprReturn,
      kExprEnd,
      // 3) call #2 followed by `resume_throw_ref` (no event tag immediate),
      //    then local.get 2 + return -> {0, 2}.
      kExprI32Const,
      0,
      kExprIf,
      kVoidCode,
      kExprCallFunction,
      0,  // call #2
      kExprResumeThrowRef,
      0,  // cont type 0
      1,  // 1 handler
      kOnSuspend,
      0,
      1,  // tag 0 -> $suspend_target
      WASM_LOCAL_GET(2),
      kExprDrop,
      kExprReturn,
      kExprEnd,
      // 4) call #3 outside try_table, then try_table containing only `resume`
      //    (0 handlers) + return -> local 5 live solely via `resume`'s
      //    enclosing try_table handler edge.
      kExprI32Const,
      0,
      kExprIf,
      kVoidCode,
      kExprCallFunction,
      0,  // call #3
      kExprTryTable,
      kVoidCode,
      1,
      kCatch,
      0,
      4,  // -> $catch_resume (past if + suspend_target + catch_suspend +
          //    catch_switch)
      kExprResume,
      0,  // cont type 0
      0,  // 0 handlers
      kExprReturn,
      kExprEnd,
      kExprReturn,
      kExprEnd,
      // 5) call #4 outside try_table, then try_table containing only `suspend`
      //    + return -> local 3 is live solely via `suspend`'s handler edge.
      kExprI32Const,
      0,
      kExprIf,
      kVoidCode,
      kExprCallFunction,
      0,  // call #4
      kExprTryTable,
      kVoidCode,
      1,
      kCatch,
      0,
      2,  // -> $catch_suspend (depth 2: past if + $suspend_target)
      kExprSuspend,
      0,
      kExprReturn,
      kExprEnd,
      kExprReturn,
      kExprEnd,
      // 6) call #5 outside try_table, then try_table containing only `switch`
      //    + return -> local 4 is live solely via `switch`'s handler edge.
      kExprCallFunction,
      0,  // call #5
      kExprTryTable,
      kVoidCode,
      1,
      kCatch,
      0,
      2,  // -> $catch_switch (depth 2: past $suspend_target + $catch_suspend)
      kExprSwitch,
      0,  // cont type 0
      0,  // tag 0
      kExprReturn,
      kExprEnd,
      kExprReturn,
      kExprEnd,  // $suspend_target
      WASM_LOCAL_GET(0),
      kExprDrop,
      kExprReturn,
      kExprEnd,  // $catch_suspend
      WASM_LOCAL_GET(3),
      kExprDrop,
      kExprReturn,
      kExprEnd,  // $catch_switch
      WASM_LOCAL_GET(4),
      kExprDrop,
      kExprReturn,
      kExprEnd,  // $catch_resume
      WASM_LOCAL_GET(5),
      kExprDrop,
      kExprEnd,
  };
  LocalLiveness* liveness =
      LocalLiveness::Compute(zone(), base::VectorOf(code), 6);
  ExpectLiveLocals(liveness, FindOpcode(code, kExprCallFunction, 0), {0});
  ExpectLiveLocals(liveness, FindOpcode(code, kExprCallFunction, 1), {0, 1});
  ExpectLiveLocals(liveness, FindOpcode(code, kExprCallFunction, 2), {0, 2});
  ExpectLiveLocals(liveness, FindOpcode(code, kExprCallFunction, 3), {5});
  ExpectLiveLocals(liveness, FindOpcode(code, kExprCallFunction, 4), {3});
  ExpectLiveLocals(liveness, FindOpcode(code, kExprCallFunction, 5), {4});
}

TEST_F(WasmLocalLivenessTest, UnreachableCodeIgnored) {
  // Dead local.get after `return`, `br`, an unreachable `if`/`else`, or a
  // diverging `if`/`else` must not mark local 1 live, while `br` to an
  // enclosing block reading local 0 must keep local 0 live.
  std::vector<uint8_t> code = {
      kExprBlock,
      kVoidCode,
      kExprI32Const,
      0,
      kExprIf,
      kVoidCode,
      kExprCallFunction,
      0,  // call #0: `return` makes trailing if/else and call #1 unreachable
      kExprReturn,
      kExprI32Const,
      0,
      kExprIf,
      kVoidCode,
      WASM_LOCAL_GET(1),
      kExprDrop,
      kExprElse,
      kExprCallFunction,
      0,  // call #1: unreachable, not recorded in LiveLocalsAt
      WASM_LOCAL_GET(1),
      kExprDrop,
      kExprEnd,
      kExprElse,
      kExprCallFunction,
      0,  // call #2: both arms of outer if/else diverge -> code after end dead
      kExprBr,
      1,  // breaks out of enclosing `block` to read local 0
      kExprEnd,
      WASM_LOCAL_GET(1),
      kExprDrop,
      kExprEnd,
      WASM_LOCAL_GET(0),
      kExprDrop,
      kExprEnd,
  };
  LocalLiveness* liveness =
      LocalLiveness::Compute(zone(), base::VectorOf(code), 2);
  ASSERT_NE(liveness, nullptr);
  ExpectLiveLocals(liveness, FindOpcode(code, kExprCallFunction, 0), {});
  EXPECT_TRUE(
      liveness->LiveLocalsAt(FindOpcode(code, kExprCallFunction, 1)).empty());
  ExpectLiveLocals(liveness, FindOpcode(code, kExprCallFunction, 2), {0});
  // Non-call and out-of-range PCs return an empty vector.
  EXPECT_TRUE(liveness->LiveLocalsAt(code.data()).empty());
  EXPECT_TRUE(liveness->LiveLocalsAt(code.data() + code.size()).empty());
}

void AppendU32LEB(std::vector<uint8_t>* out, uint32_t value) {
  do {
    uint8_t byte = value & 0x7F;
    value >>= 7;
    if (value != 0) byte |= 0x80;
    out->push_back(byte);
  } while (value != 0);
}

TEST_F(WasmLocalLivenessTest, AlternatingBrTableTargetsDeduplicated) {
  // Emit more than kMaxEdges alternating br_table targets [0, 1, 0, 1, ...].
  // Without O(1) `last_pred` deduplication in AddEdge, this would exhaust
  // kMaxEdges and return nullptr.
  constexpr uint32_t kTableEntries = LocalLiveness::kMaxEdges + 1;
  std::vector<uint8_t> code = {
      kExprBlock,
      kVoidCode,  // depth 1 -> reads local 1
      kExprBlock,
      kVoidCode,  // depth 0 -> reads local 0
      kExprCallFunction, 0, kExprI32Const, 0, kExprBrTable,
  };
  AppendU32LEB(&code, kTableEntries);
  code.reserve(code.size() + kTableEntries + 16);
  for (uint32_t i = 0; i <= kTableEntries; ++i) {
    code.push_back(i & 1);
  }
  code.insert(code.end(), {
                              kExprEnd,  // depth 0
                              WASM_LOCAL_GET(0),
                              kExprDrop,
                              kExprReturn,
                              kExprEnd,  // depth 1
                              WASM_LOCAL_GET(1),
                              kExprDrop,
                              kExprEnd,
                          });
  LocalLiveness* liveness =
      LocalLiveness::Compute(zone(), base::VectorOf(code), 3);
  ASSERT_NE(liveness, nullptr);
  ExpectLiveLocals(liveness, FindOpcode(code, kExprCallFunction), {0, 1});
}

TEST_F(WasmLocalLivenessTest, ExceedsEdgeBudgetFallsBackToNull) {
  // Emit > kMaxEdges distinct edges using nested blocks and repeated br_tables
  // with distinct targets (200 distinct targets * 700 blocks = 140,000 >
  // kMaxEdges = 131,072) while staying well under max_blocks_ (65,536).
  constexpr uint32_t kTargets = 200;
  constexpr uint32_t kTables = 700;
  std::vector<uint8_t> code;
  for (uint32_t t = 0; t < kTargets; ++t) {
    code.push_back(kExprBlock);
    code.push_back(kVoidCode);
  }
  code.push_back(kExprCallFunction);
  code.push_back(0);
  for (uint32_t i = 0; i < kTables; ++i) {
    code.push_back(kExprI32Const);
    code.push_back(0);
    code.push_back(kExprIf);
    code.push_back(kVoidCode);
    code.push_back(kExprI32Const);
    code.push_back(0);
    code.push_back(kExprBrTable);
    AppendU32LEB(&code, kTargets - 1);
    for (uint32_t t = 0; t < kTargets; ++t) {
      // Depth 1..kTargets (past enclosing `if`).
      AppendU32LEB(&code, t + 1);
    }
    code.push_back(kExprEnd);
  }
  for (uint32_t t = 0; t < kTargets; ++t) {
    code.push_back(kExprEnd);
  }
  code.push_back(kExprEnd);
  EXPECT_EQ(LocalLiveness::Compute(zone(), base::VectorOf(code), 1), nullptr);
}

TEST_F(WasmLocalLivenessTest, ExceedsBitsetBudgetFallsBackToNull) {
  // With 32,000 locals (500 words/block), kMaxBitsetWords (65536) allows at
  // most 131 blocks. Emit 200 calls (creating > 200 blocks) and verify Compute
  // gracefully returns nullptr rather than consuming excessive memory.
  std::vector<uint8_t> code;
  for (int i = 0; i < 200; ++i) {
    code.push_back(kExprCallFunction);
    code.push_back(0);
  }
  code.push_back(kExprEnd);
  EXPECT_EQ(LocalLiveness::Compute(zone(), base::VectorOf(code), 32000),
            nullptr);
}

TEST_F(WasmLocalLivenessTest, ExceedsSolverWorkBudgetFallsBackToNull) {
  // With 8,192 locals (128 words/block), max_blocks_ is 512 and kMaxEdges is
  // 131,072. With 120 outer blocks and `num_tables` if-guarded 120-target
  // br_tables:
  // - `num_tables = 50`: ~223 blocks, ~6.2k edges, ~800k solver word ops -> OK.
  // - `num_tables = 100`: ~323 blocks (< 512), ~12.3k edges (< 131,072),
  //   ~1.55M solver word ops (> kMaxSolverWork = 1M) -> nullptr.
  auto build_code = [](uint32_t num_tables) {
    constexpr uint32_t kTargets = 120;
    std::vector<uint8_t> code;
    for (uint32_t t = 0; t < kTargets; ++t) {
      code.push_back(kExprBlock);
      code.push_back(kVoidCode);
    }
    code.push_back(kExprCallFunction);
    code.push_back(0);
    for (uint32_t i = 0; i < num_tables; ++i) {
      code.push_back(kExprI32Const);
      code.push_back(0);
      code.push_back(kExprIf);
      code.push_back(kVoidCode);
      code.push_back(kExprI32Const);
      code.push_back(0);
      code.push_back(kExprBrTable);
      AppendU32LEB(&code, kTargets - 1);
      for (uint32_t t = 0; t < kTargets; ++t) {
        AppendU32LEB(&code, t + 1);
      }
      code.push_back(kExprEnd);
    }
    for (uint32_t t = 0; t < kTargets; ++t) {
      code.push_back(kExprEnd);
    }
    code.push_back(kExprEnd);
    return code;
  };
  constexpr uint32_t kNumLocals = 8192;
  std::vector<uint8_t> under_budget = build_code(50);
  EXPECT_NE(
      LocalLiveness::Compute(zone(), base::VectorOf(under_budget), kNumLocals),
      nullptr);
  std::vector<uint8_t> over_budget = build_code(100);
  EXPECT_EQ(
      LocalLiveness::Compute(zone(), base::VectorOf(over_budget), kNumLocals),
      nullptr);
}

TEST_F(WasmLocalLivenessTest, DeeplyNestedLoopsConvergeQuicklyWithWorklist) {
  // Deeply nested loops where liveness from the outer exit block must climb
  // k backedges (L(k-1) -> L(k-2) -> ... -> L0 -> exit) to reach the call
  // inside the innermost loop. Without a predecessor worklist this would take
  // O(k^2) block visits, whereas the worklist converges in O(k) pops.
  constexpr int kNesting = 1500;
  std::vector<uint8_t> code;
  code.push_back(kExprBlock);
  code.push_back(kVoidCode);
  for (int i = 0; i < kNesting - 1; ++i) {
    code.push_back(kExprLoop);
    code.push_back(kVoidCode);
    // Depth 1: outer exit block (for i == 0) or immediately enclosing loop.
    code.push_back(kExprI32Const);
    code.push_back(0);
    code.push_back(kExprBrIf);
    code.push_back(1);
  }
  // Innermost loop: call followed by conditional backedge to L(k-2), then
  // return so the only path to the exit block climbs all k-1 backedges.
  code.push_back(kExprLoop);
  code.push_back(kVoidCode);
  code.push_back(kExprCallFunction);
  code.push_back(0);
  code.push_back(kExprI32Const);
  code.push_back(0);
  code.push_back(kExprBrIf);
  code.push_back(1);
  code.push_back(kExprReturn);
  for (int i = 0; i < kNesting; ++i) {
    code.push_back(kExprEnd);
  }
  code.push_back(kExprEnd);  // end outer block
  code.push_back(kExprLocalGet);
  code.push_back(0);
  code.push_back(kExprDrop);
  code.push_back(kExprEnd);
  LocalLiveness* liveness =
      LocalLiveness::Compute(zone(), base::VectorOf(code), 2);
  ASSERT_NE(liveness, nullptr);
  ExpectLiveLocals(liveness, FindOpcode(code, kExprCallFunction), {0});
}

}  // namespace
}  // namespace v8::internal::wasm
