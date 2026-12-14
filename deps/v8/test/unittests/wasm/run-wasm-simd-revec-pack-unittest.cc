// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifdef V8_ENABLE_WASM_SIMD256_REVEC

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <type_traits>
#include <utility>
#include <vector>

#include "src/base/logging.h"
#include "src/base/macros.h"
#include "src/base/memory.h"
#include "src/base/overflowing-math.h"
#include "src/base/vector.h"
#include "src/codegen/cpu-features.h"
#include "src/codegen/machine-type.h"
#include "src/common/globals.h"
#include "src/flags/flags.h"
#include "src/wasm/compilation-environment.h"
#include "src/wasm/value-type.h"
#include "src/wasm/wasm-constants.h"
#include "src/wasm/wasm-opcodes.h"
#include "test/common/flag-utils.h"
#include "test/common/value-helper.h"
#include "test/common/wasm/flag-utils.h"
#include "test/common/wasm/wasm-macro-gen.h"
#include "test/unittests/wasm/wasm-runner.h"
#include "test/unittests/wasm/wasm-simd-utils.h"

namespace v8::internal::wasm::test_run_wasm_simd_revec_pack {

using RunWasmSimdTest = WasmExecutionTestBase;

TEST_F(RunWasmSimdTest, RunWasmTurbofan_ForcePackIdenticalLoad) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t> r(TestExecutionTier::kTurbofan);
  int32_t* memory = r.builder().AddMemoryElems<int32_t>(16);
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  uint8_t temp3 = r.AllocateLocal(kWasmS128);

  {
    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveOpcode<
                      compiler::turboshaft::Opcode::kSimdPack128To256>);
    // Load from [0:15], the two loads are indentical.
    r.Build({WASM_LOCAL_SET(temp3, WASM_SIMD_LOAD_MEM(WASM_ZERO)),
             WASM_LOCAL_SET(
                 temp1, WASM_SIMD_UNOP(kExprI32x4Abs,
                                       WASM_SIMD_UNOP(kExprS128Not,
                                                      WASM_LOCAL_GET(temp3)))),
             WASM_LOCAL_SET(
                 temp2, WASM_SIMD_UNOP(kExprI32x4Abs,
                                       WASM_SIMD_UNOP(kExprS128Not,
                                                      WASM_LOCAL_GET(temp3)))),

             WASM_SIMD_STORE_MEM_OFFSET(16, WASM_ZERO, WASM_LOCAL_GET(temp1)),
             WASM_SIMD_STORE_MEM_OFFSET(32, WASM_ZERO, WASM_LOCAL_GET(temp2)),

             WASM_ONE});
  }
  FOR_INT32_INPUTS(x) {
    r.builder().WriteMemory(&memory[1], x);
    r.builder().WriteMemory(&memory[13], x);
    r.Call();
    int32_t expected = std::abs(~x);
    CHECK_EQ(expected, memory[5]);
    CHECK_EQ(expected, memory[9]);
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_ForcePackedNodesNoExtract) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t> r(TestExecutionTier::kTurbofan);
  int32_t* memory = r.builder().AddMemoryElems<int32_t>(17);
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  {
    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveOpcode<
                      compiler::turboshaft::Opcode::kSimdPack128To256>);
    // Load from [0:15] and [4:19] which are inconsecutive and will be
    // force-packed. Use first load in temp1 in another store that is not
    // revectorized. Revectorization succeeds without getting extract node.
    r.Build({WASM_LOCAL_SET(temp1, WASM_SIMD_LOAD_MEM(WASM_ZERO)),
             WASM_LOCAL_SET(temp2, WASM_SIMD_LOAD_MEM_OFFSET(4, WASM_ZERO)),
             WASM_LOCAL_SET(
                 temp1, WASM_SIMD_UNOP(kExprI32x4Abs,
                                       WASM_SIMD_UNOP(kExprS128Not,
                                                      WASM_LOCAL_GET(temp1)))),
             WASM_LOCAL_SET(
                 temp2, WASM_SIMD_UNOP(kExprI32x4Abs,
                                       WASM_SIMD_UNOP(kExprS128Not,
                                                      WASM_LOCAL_GET(temp2)))),

             WASM_SIMD_STORE_MEM_OFFSET(20, WASM_ZERO, WASM_LOCAL_GET(temp1)),
             WASM_SIMD_STORE_MEM_OFFSET(36, WASM_ZERO, WASM_LOCAL_GET(temp2)),
             WASM_SIMD_STORE_MEM_OFFSET(52, WASM_ZERO, WASM_LOCAL_GET(temp1)),
             WASM_ONE});
  }
  FOR_INT32_INPUTS(x) {
    r.builder().WriteMemory(&memory[1], x);
    r.Call();
    int32_t expected = std::abs(~x);
    CHECK_EQ(expected, memory[6]);
    CHECK_EQ(expected, memory[9]);
    CHECK_EQ(expected, memory[14]);
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_ForcePackLoadsAtSameAddr) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t> r(TestExecutionTier::kTurbofan);
  int32_t* memory = r.builder().AddMemoryElems<int32_t>(16);
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);

  {
    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveOpcode<
                      compiler::turboshaft::Opcode::kSimdPack128To256>);
    // Load from [0:15], the two loads are identical.
    r.Build({WASM_LOCAL_SET(
                 temp1,
                 WASM_SIMD_UNOP(kExprI32x4Abs,
                                WASM_SIMD_UNOP(kExprS128Not,
                                               WASM_SIMD_LOAD_MEM(WASM_ZERO)))),
             WASM_LOCAL_SET(
                 temp2,
                 WASM_SIMD_UNOP(kExprI32x4Abs,
                                WASM_SIMD_UNOP(kExprS128Not,
                                               WASM_SIMD_LOAD_MEM(WASM_ZERO)))),

             WASM_SIMD_STORE_MEM_OFFSET(16, WASM_ZERO, WASM_LOCAL_GET(temp1)),
             WASM_SIMD_STORE_MEM_OFFSET(32, WASM_ZERO, WASM_LOCAL_GET(temp2)),

             WASM_ONE});
  }
  FOR_INT32_INPUTS(x) {
    r.builder().WriteMemory(&memory[1], x);
    r.builder().WriteMemory(&memory[13], x);
    r.Call();
    int32_t expected = std::abs(~x);
    CHECK_EQ(expected, memory[5]);
    CHECK_EQ(expected, memory[9]);
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_ForcePackInContinuousLoad) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t> r(TestExecutionTier::kTurbofan);
  int32_t* memory = r.builder().AddMemoryElems<int32_t>(16);
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);

  {
    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveOpcode<
                      compiler::turboshaft::Opcode::kSimdPack128To256>);
    // Load from [0:15] and [48:63] which are incontinuous, calculate the data
    // by Not and Abs and stores the results to [16:31] and [32:47] which are
    // continuous. By force-packing the incontinuous loads, we still revectorize
    // all the operations.
    //   simd128 *a,*b;
    //   simd128 temp1 = abs(!(*a));
    //   simd128 temp2 = abs(!(*(a + 3)));
    //   *b = temp1;
    //   *(b+1) = temp2;
    r.Build({WASM_LOCAL_SET(
                 temp1,
                 WASM_SIMD_UNOP(kExprI32x4Abs,
                                WASM_SIMD_UNOP(kExprS128Not,
                                               WASM_SIMD_LOAD_MEM(WASM_ZERO)))),
             WASM_LOCAL_SET(
                 temp2, WASM_SIMD_UNOP(kExprI32x4Abs,
                                       WASM_SIMD_UNOP(kExprS128Not,
                                                      WASM_SIMD_LOAD_MEM_OFFSET(
                                                          48, WASM_ZERO)))),

             WASM_SIMD_STORE_MEM_OFFSET(16, WASM_ZERO, WASM_LOCAL_GET(temp1)),
             WASM_SIMD_STORE_MEM_OFFSET(32, WASM_ZERO, WASM_LOCAL_GET(temp2)),

             WASM_ONE});
  }
  FOR_INT32_INPUTS(x) {
    r.builder().WriteMemory(&memory[1], x);
    r.builder().WriteMemory(&memory[13], 2 * x);
    r.Call();
    CHECK_EQ(std::abs(~x), memory[5]);
    CHECK_EQ(std::abs(~(2 * x)), memory[9]);
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_ForcePackIncontinuousLoadsReversed) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t> r(TestExecutionTier::kTurbofan);
  int32_t* memory = r.builder().AddMemoryElems<int32_t>(16);
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);

  {
    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveOpcode<
                      compiler::turboshaft::Opcode::kSimdPack128To256>);
    // Loads from [48:63] and [0:15] which are incontinuous, calculate the data
    // by Not and Abs and stores the results in reversed order to [16:31] and
    // [32:47] which are continuous. By force-packing the incontinuous loads, we
    // still revectorize all the operations.
    //   simd128 *a,*b;
    //   simd128 temp1 = abs(!(*(a + 3)));
    //   simd128 temp2 = abs(!(*a));
    //   *b = temp2;
    //   *(b+1) = temp1;
    r.Build({WASM_LOCAL_SET(
                 temp1, WASM_SIMD_UNOP(kExprI32x4Abs,
                                       WASM_SIMD_UNOP(kExprS128Not,
                                                      WASM_SIMD_LOAD_MEM_OFFSET(
                                                          48, WASM_ZERO)))),
             WASM_LOCAL_SET(
                 temp2,
                 WASM_SIMD_UNOP(kExprI32x4Abs,
                                WASM_SIMD_UNOP(kExprS128Not,
                                               WASM_SIMD_LOAD_MEM(WASM_ZERO)))),
             WASM_SIMD_STORE_MEM_OFFSET(16, WASM_ZERO, WASM_LOCAL_GET(temp2)),
             WASM_SIMD_STORE_MEM_OFFSET(32, WASM_ZERO, WASM_LOCAL_GET(temp1)),
             WASM_ONE});
  }
  FOR_INT32_INPUTS(x) {
    r.builder().WriteMemory(&memory[1], x);
    r.builder().WriteMemory(&memory[14], 2 * x);
    r.Call();
    CHECK_EQ(std::abs(~x), memory[5]);
    CHECK_EQ(std::abs(~(2 * x)), memory[10]);
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_RevecReduce) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX) || !CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int64_t, int32_t> r(TestExecutionTier::kTurbofan);
  uint32_t count = 8;
  int64_t* memory = r.builder().AddMemoryElems<int64_t>(count);
  // Build fn perform sum up 128 bit vectors a, return the result:
  // int64_t sum(simd128* a) {
  //   simd128 sum128 = a[0] + a[1] + a[2] + a[3];
  //   return LANE(sum128, 0) + LANE(sum128, 1);
  // }
  uint8_t param1 = 0;
  uint8_t sum1 = r.AllocateLocal(kWasmS128);
  uint8_t sum2 = r.AllocateLocal(kWasmS128);
  uint8_t sum = r.AllocateLocal(kWasmS128);
  constexpr uint8_t offset = 16;
  {
    TSSimd256VerifyScope ts_scope(r.zone());
    r.Build(
        {WASM_LOCAL_SET(
             sum1, WASM_SIMD_BINOP(kExprI64x2Add,
                                   WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1)),
                                   WASM_SIMD_LOAD_MEM_OFFSET(
                                       offset * 2, WASM_LOCAL_GET(param1)))),
         WASM_LOCAL_SET(
             sum2, WASM_SIMD_BINOP(kExprI64x2Add,
                                   WASM_SIMD_LOAD_MEM_OFFSET(
                                       offset, WASM_LOCAL_GET(param1)),
                                   WASM_SIMD_LOAD_MEM_OFFSET(
                                       offset * 3, WASM_LOCAL_GET(param1)))),
         WASM_LOCAL_SET(sum,
                        WASM_SIMD_BINOP(kExprI64x2Add, WASM_LOCAL_GET(sum1),
                                        WASM_LOCAL_GET(sum2))),
         WASM_I64_ADD(WASM_SIMD_I64x2_EXTRACT_LANE(0, WASM_LOCAL_GET(sum)),
                      WASM_SIMD_I64x2_EXTRACT_LANE(1, WASM_LOCAL_GET(sum)))});
  }
  for (int64_t x : compiler::ValueHelper::GetVector<int64_t>()) {
    for (uint32_t i = 0; i < count; i++) {
      r.builder().WriteMemory(&memory[i], x);
    }
    int64_t expected = count * x;
    CHECK_EQ(r.Call(0), expected);
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_ForcePackLoadSplat) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  // Use Load32Splat for the force packing test.

  WasmRunner<int32_t> r(TestExecutionTier::kTurbofan);
  int32_t* memory = r.builder().AddMemoryElems<int32_t>(10);
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  {
    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveOpcode<
                      compiler::turboshaft::Opcode::kSimdPack128To256>);
    r.Build({WASM_LOCAL_SET(
                 temp1, WASM_SIMD_UNOP(kExprI32x4Abs,
                                       WASM_SIMD_UNOP(kExprS128Not,
                                                      WASM_SIMD_LOAD_OP(
                                                          kExprS128Load32Splat,
                                                          WASM_ZERO)))),
             WASM_LOCAL_SET(
                 temp2, WASM_SIMD_UNOP(kExprI32x4Abs,
                                       WASM_SIMD_UNOP(kExprS128Not,
                                                      WASM_SIMD_LOAD_OP_OFFSET(
                                                          kExprS128Load32Splat,
                                                          WASM_ZERO, 4)))),

             WASM_SIMD_STORE_MEM_OFFSET(8, WASM_ZERO, WASM_LOCAL_GET(temp1)),
             WASM_SIMD_STORE_MEM_OFFSET(24, WASM_ZERO, WASM_LOCAL_GET(temp2)),

             WASM_ONE});
  }

  FOR_INT32_INPUTS(x) {
    FOR_INT32_INPUTS(y) {
      r.builder().WriteMemory(&memory[0], x);
      r.builder().WriteMemory(&memory[1], y);
      r.Call();
      int expected_x = std::abs(~x);
      int expected_y = std::abs(~y);
      for (int i = 0; i < 4; ++i) {
        CHECK_EQ(expected_x, memory[i + 2]);
        CHECK_EQ(expected_y, memory[i + 6]);
      }
    }
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_ForcePackLoadExtend) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  // Use load32x2_s for the force packing test.
  {
    // Test ForcePackType::kSplat
    WasmRunner<int32_t> r(TestExecutionTier::kTurbofan);
    int32_t* memory = r.builder().AddMemoryElems<int32_t>(10);
    uint8_t temp1 = r.AllocateLocal(kWasmS128);
    uint8_t temp2 = r.AllocateLocal(kWasmS128);
    {
      TSSimd256VerifyScope ts_scope(
          r.zone(), TSSimd256VerifyScope::VerifyHaveOpcode<
                        compiler::turboshaft::Opcode::kSimdPack128To256>);
      r.Build(
          {WASM_LOCAL_SET(
               temp1, WASM_SIMD_SHIFT_OP(
                          kExprI64x2Shl,
                          WASM_SIMD_UNOP(
                              kExprS128Not,
                              WASM_SIMD_LOAD_OP(kExprS128Load32x2S, WASM_ZERO)),
                          WASM_I32V(1))),
           WASM_LOCAL_SET(
               temp2, WASM_SIMD_SHIFT_OP(
                          kExprI64x2Shl,
                          WASM_SIMD_UNOP(
                              kExprS128Not,
                              WASM_SIMD_LOAD_OP(kExprS128Load32x2S, WASM_ZERO)),
                          WASM_I32V(1))),

           WASM_SIMD_STORE_MEM_OFFSET(8, WASM_ZERO, WASM_LOCAL_GET(temp1)),
           WASM_SIMD_STORE_MEM_OFFSET(24, WASM_ZERO, WASM_LOCAL_GET(temp2)),

           WASM_ONE});
    }

    FOR_INT32_INPUTS(x) {
      FOR_INT32_INPUTS(y) {
        r.builder().WriteMemory(&memory[0], x);
        r.builder().WriteMemory(&memory[1], y);
        r.Call();
        const int64_t expected_x =
            LogicalShiftLeft(~static_cast<int64_t>(x), 1);
        const int64_t expected_y =
            LogicalShiftLeft(~static_cast<int64_t>(y), 1);
        const int64_t* const output_mem =
            reinterpret_cast<const int64_t*>(&memory[2]);
        for (int i = 0; i < 2; ++i) {
          const int64_t actual_x = output_mem[i * 2];
          const int64_t actual_y = output_mem[i * 2 + 1];
          CHECK_EQ(expected_x, actual_x);
          CHECK_EQ(expected_y, actual_y);
        }
      }
    }
  }

  {
    // Test ForcePackType::kGeneral
    WasmRunner<int32_t> r(TestExecutionTier::kTurbofan);
    int32_t* memory = r.builder().AddMemoryElems<int32_t>(12);
    uint8_t temp1 = r.AllocateLocal(kWasmS128);
    uint8_t temp2 = r.AllocateLocal(kWasmS128);
    {
      // incontinuous load32x2_s
      TSSimd256VerifyScope ts_scope(
          r.zone(), TSSimd256VerifyScope::VerifyHaveOpcode<
                        compiler::turboshaft::Opcode::kSimdPack128To256>);
      r.Build(
          {WASM_LOCAL_SET(
               temp1, WASM_SIMD_SHIFT_OP(
                          kExprI64x2ShrU,
                          WASM_SIMD_UNOP(
                              kExprS128Not,
                              WASM_SIMD_LOAD_OP(kExprS128Load32x2S, WASM_ZERO)),
                          WASM_I32V(1))),
           WASM_LOCAL_SET(
               temp2, WASM_SIMD_SHIFT_OP(
                          kExprI64x2ShrU,
                          WASM_SIMD_UNOP(kExprS128Not, WASM_SIMD_LOAD_OP_OFFSET(
                                                           kExprS128Load32x2S,
                                                           WASM_ZERO, 40)),
                          WASM_I32V(1))),

           WASM_SIMD_STORE_MEM_OFFSET(8, WASM_ZERO, WASM_LOCAL_GET(temp1)),
           WASM_SIMD_STORE_MEM_OFFSET(24, WASM_ZERO, WASM_LOCAL_GET(temp2)),

           WASM_ONE});
    }
    FOR_INT32_INPUTS(a) {
      FOR_INT32_INPUTS(b) {
        // Don't loop over setting c and d, because an O(n^4) test takes too
        // much time.
        int32_t c = a + b;
        int32_t d = a - b;
        r.builder().WriteMemory(&memory[0], a);
        r.builder().WriteMemory(&memory[1], b);
        r.builder().WriteMemory(&memory[10], c);
        r.builder().WriteMemory(&memory[11], d);
        r.Call();
        const int64_t expected_a =
            LogicalShiftRight(~static_cast<int64_t>(a), 1);
        const int64_t expected_b =
            LogicalShiftRight(~static_cast<int64_t>(b), 1);
        const int64_t expected_c =
            LogicalShiftRight(~static_cast<int64_t>(c), 1);
        const int64_t expected_d =
            LogicalShiftRight(~static_cast<int64_t>(d), 1);
        const int64_t* const output_mem =
            reinterpret_cast<const int64_t*>(&memory[2]);
        const int64_t actual_a = output_mem[0];
        const int64_t actual_b = output_mem[1];
        const int64_t actual_c = output_mem[2];
        const int64_t actual_d = output_mem[3];
        CHECK_EQ(expected_a, actual_a);
        CHECK_EQ(expected_b, actual_b);
        CHECK_EQ(expected_c, actual_c);
        CHECK_EQ(expected_d, actual_d);
      }
    }
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_ForcePackLoadLane) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;

  // Use Load32Lane for the force packing test.
  {
    WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
    int32_t* memory = r.builder().AddMemoryElems<int32_t>(kWasmPageSize / 4);
    uint8_t param1 = 0;
    uint8_t param2 = 1;
    uint8_t temp1 = r.AllocateLocal(kWasmS128);
    uint8_t temp2 = r.AllocateLocal(kWasmS128);
    uint8_t temp3 = r.AllocateLocal(kWasmS128);

#define WASM_SIMD_LOAD_LANE32(index, val, lane)                               \
  index, val, WASM_SIMD_OP(kExprS128Load32Lane), ZERO_ALIGNMENT, ZERO_OFFSET, \
      lane
    {
      TSSimd256VerifyScope ts_scope(
          r.zone(), TSSimd256VerifyScope::VerifyHaveOpcode<
                        compiler::turboshaft::Opcode::kSimdPack128To256>);
      //  Load lanes from a[0] and temp1 at lane 0 and 2 respectively.
      //  Calculate the data by Not and Abs and stores the results to b[0:3] and
      //  b[4:7] which are continuous. By force-packing the two load lanes, we
      //  still revectorize all the operations.
      //    simd128 *a, *b;
      //    simd128 temp1 = splat(33);
      //    simd128 temp2 = abs(!loadlane(a, temp1, 0));
      //    simd128 temp3 = abs(!loadlane(a, temp1, 2));
      //    *b = temp2;
      //    *(b+1) = temp3;
      r.Build(
          {WASM_LOCAL_SET(temp1, WASM_SIMD_I32x4_SPLAT(WASM_I32V(33))),
           WASM_LOCAL_SET(
               temp2,
               WASM_SIMD_UNOP(kExprI32x4Abs,
                              WASM_SIMD_UNOP(kExprS128Not,
                                             WASM_SIMD_LOAD_LANE32(
                                                 WASM_LOCAL_GET(param1),
                                                 WASM_LOCAL_GET(temp1), 0)))),
           WASM_LOCAL_SET(
               temp3,
               WASM_SIMD_UNOP(kExprI32x4Abs,
                              WASM_SIMD_UNOP(kExprS128Not,
                                             WASM_SIMD_LOAD_LANE32(
                                                 WASM_LOCAL_GET(param1),
                                                 WASM_LOCAL_GET(temp1), 2)))),
           WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param2), WASM_LOCAL_GET(temp2)),
           WASM_SIMD_STORE_MEM_OFFSET(16, WASM_LOCAL_GET(param2),
                                      WASM_LOCAL_GET(temp3)),
           WASM_ONE});
    }
    FOR_INT32_INPUTS(x) {
      r.builder().WriteMemory(&memory[0], x);
      r.Call(0, 4);
      int32_t expected = std::abs(~x);
      CHECK_EQ(expected, memory[1]);
      CHECK_EQ(expected, memory[7]);
    }

    // Test for OOB.
    // Load lane load 4 bytes.
    for (uint32_t index = kWasmPageSize - 3; index < kWasmPageSize; ++index) {
      CHECK_TRAP(r.Call(index, index + 4));
    }
  }
#undef WASM_SIMD_LOAD_LANE32
}

namespace {

bool IsLowHalfExtensionOp(WasmOpcode opcode) {
  switch (opcode) {
    case kExprI16x8UConvertI8x16Low:
    case kExprI16x8SConvertI8x16Low:
    case kExprI32x4UConvertI16x8Low:
    case kExprI32x4SConvertI16x8Low:
    case kExprI64x2UConvertI32x4Low:
    case kExprI64x2SConvertI32x4Low:
      return true;
    case kExprI16x8UConvertI8x16High:
    case kExprI16x8SConvertI8x16High:
    case kExprI32x4UConvertI16x8High:
    case kExprI32x4SConvertI16x8High:
    case kExprI64x2UConvertI32x4High:
    case kExprI64x2SConvertI32x4High:
      return false;
    default:
      UNREACHABLE();
  }
}

}  // namespace

template <typename S, typename T>
void RunIntToIntExtensionRevecForcePack(
    WasmOpcode opcode1, WasmOpcode opcode2,
    ExpectedResult revec_result = ExpectedResult::kPass) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  static_assert(sizeof(T) == 2 * sizeof(S),
                "the element size of dst vector must be twice of src vector in "
                "integer to integer extension");
  WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);

  // v128 a = v128.load(param1);
  // v128 b = v128.not(v128.not(opcode1(a));
  // v128 c = v128.not(v128.not(opcode2(a));
  // v128.store(param2, b);
  // v128.store(param2 + 16, c);
  // Where opcode1 and opcode2 are int to int extension opcodes, the two
  // v128.not are used to make sure revec is beneficial in revec cost estimation
  // steps.
  uint32_t count = 3 * kSimd128Size / sizeof(S);
  S* memory = r.builder().AddMemoryElems<S>(count);

  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  uint8_t temp3 = r.AllocateLocal(kWasmS128);
  constexpr uint8_t offset = 16;
  {
    TSSimd256VerifyScope ts_scope(
        r.zone(),
        TSSimd256VerifyScope::VerifyHaveOpcode<
            compiler::turboshaft::Opcode::kSimdPack128To256>,
        revec_result);
    r.Build(
        {WASM_LOCAL_SET(temp3, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1))),
         WASM_LOCAL_SET(
             temp1, WASM_SIMD_UNOP(
                        kExprS128Not,
                        WASM_SIMD_UNOP(
                            kExprS128Not,
                            WASM_SIMD_UNOP(opcode1, WASM_LOCAL_GET(temp3))))),
         WASM_LOCAL_SET(
             temp2, WASM_SIMD_UNOP(
                        kExprS128Not,
                        WASM_SIMD_UNOP(
                            kExprS128Not,
                            WASM_SIMD_UNOP(opcode2, WASM_LOCAL_GET(temp3))))),
         WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param2), WASM_LOCAL_GET(temp1)),
         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param2),
                                    WASM_LOCAL_GET(temp2)),
         WASM_ONE});
  }

  constexpr uint32_t lanes = kSimd128Size / sizeof(S);
  for (S x : compiler::ValueHelper::GetVector<S>()) {
    for (S y : compiler::ValueHelper::GetVector<S>()) {
      for (uint32_t i = 0; i < lanes / 2; i++) {
        r.builder().WriteMemory(&memory[i], x);
        r.builder().WriteMemory(&memory[i + lanes / 2], y);
      }
      r.Call(0, 16);
      T expected_low = static_cast<T>(x);
      T expected_high = static_cast<T>(y);
      T* output = reinterpret_cast<T*>(memory + lanes);
      for (uint32_t i = 0; i < lanes / 2; i++) {
        CHECK_EQ(IsLowHalfExtensionOp(opcode1) ? expected_low : expected_high,
                 output[i]);
        CHECK_EQ(IsLowHalfExtensionOp(opcode2) ? expected_low : expected_high,
                 output[lanes / 2 + i]);
      }
    }
  }
}

// (low, low) unsign extend, revec succeed.
// (low, low) sign extend, revec succeed.
// (high, high) unsign extend, revec succeed.
// (high, high) sign extend, revec succeed.
// (high, low) unsign extend, revec failed, not supported yet.
// (high, low) sign extend, revec failed, not supported yet.
TEST_F(RunWasmSimdTest, RunWasmTurbofan_ForcePackIntToIntExtension) {
  // Extend 8 bits to 16 bits.
  RunIntToIntExtensionRevecForcePack<uint8_t, uint16_t>(
      kExprI16x8UConvertI8x16Low, kExprI16x8UConvertI8x16Low);
  RunIntToIntExtensionRevecForcePack<int8_t, int16_t>(
      kExprI16x8SConvertI8x16Low, kExprI16x8SConvertI8x16Low);
  RunIntToIntExtensionRevecForcePack<uint8_t, uint16_t>(
      kExprI16x8UConvertI8x16High, kExprI16x8UConvertI8x16High);
  RunIntToIntExtensionRevecForcePack<int8_t, int16_t>(
      kExprI16x8SConvertI8x16High, kExprI16x8SConvertI8x16High);
  RunIntToIntExtensionRevecForcePack<uint8_t, uint16_t>(
      kExprI16x8UConvertI8x16High, kExprI16x8UConvertI8x16Low,
      ExpectedResult::kFail);
  RunIntToIntExtensionRevecForcePack<int8_t, int16_t>(
      kExprI16x8SConvertI8x16High, kExprI16x8SConvertI8x16Low,
      ExpectedResult::kFail);

  // Extend 16 bits to 32 bits.
  RunIntToIntExtensionRevecForcePack<uint16_t, uint32_t>(
      kExprI32x4UConvertI16x8Low, kExprI32x4UConvertI16x8Low);
  RunIntToIntExtensionRevecForcePack<int16_t, int32_t>(
      kExprI32x4SConvertI16x8Low, kExprI32x4SConvertI16x8Low);
  RunIntToIntExtensionRevecForcePack<uint16_t, uint32_t>(
      kExprI32x4UConvertI16x8High, kExprI32x4UConvertI16x8High);
  RunIntToIntExtensionRevecForcePack<int16_t, int32_t>(
      kExprI32x4SConvertI16x8High, kExprI32x4SConvertI16x8High);
  RunIntToIntExtensionRevecForcePack<uint16_t, uint32_t>(
      kExprI32x4UConvertI16x8High, kExprI32x4UConvertI16x8Low,
      ExpectedResult::kFail);
  RunIntToIntExtensionRevecForcePack<int16_t, int32_t>(
      kExprI32x4SConvertI16x8High, kExprI32x4SConvertI16x8Low,
      ExpectedResult::kFail);

  // Extend 32 bits to 64 bits.
  RunIntToIntExtensionRevecForcePack<uint32_t, uint64_t>(
      kExprI64x2UConvertI32x4Low, kExprI64x2UConvertI32x4Low);
  RunIntToIntExtensionRevecForcePack<int32_t, int64_t>(
      kExprI64x2SConvertI32x4Low, kExprI64x2SConvertI32x4Low);
  RunIntToIntExtensionRevecForcePack<uint32_t, uint64_t>(
      kExprI64x2UConvertI32x4High, kExprI64x2UConvertI32x4High);
  RunIntToIntExtensionRevecForcePack<int32_t, int64_t>(
      kExprI64x2SConvertI32x4High, kExprI64x2SConvertI32x4High);
  RunIntToIntExtensionRevecForcePack<uint32_t, uint64_t>(
      kExprI64x2UConvertI32x4High, kExprI64x2UConvertI32x4Low,
      ExpectedResult::kFail);
  RunIntToIntExtensionRevecForcePack<int32_t, int64_t>(
      kExprI64x2SConvertI32x4High, kExprI64x2SConvertI32x4Low,
      ExpectedResult::kFail);
}

// Similar with RunIntToIntExtensionRevecForcePack, but two stores share an int
// to int extension op.
template <typename S, typename T>
void RunIntToIntExtensionRevecForcePackSplat(WasmOpcode opcode) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  static_assert(sizeof(T) == 2 * sizeof(S),
                "the element size of dst vector must be twice of src vector in "
                "integer to integer extension");
  WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);

  // v128 a = v128.load(param1);
  // v128 b = opcode1(a);
  // v128 c = v128.not(v128.not(b));
  // v128 d = v128.not(v128.not(b));
  // v128.store(param2, c);
  // v128.store(param2 + 16, d);
  // Where opcode1 is an int to int extension opcode, the two
  // v128.not are used to make sure revec is beneficial in revec cost estimation
  // steps.
  uint32_t count = 3 * kSimd128Size / sizeof(S);
  S* memory = r.builder().AddMemoryElems<S>(count);

  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  uint8_t temp3 = r.AllocateLocal(kWasmS128);
  constexpr uint8_t offset = 16;
  {
    TSSimd256VerifyScope ts_scope(
        r.zone(),
        TSSimd256VerifyScope::VerifyHaveOpcode<
            compiler::turboshaft::Opcode::kSimdPack128To256>,
        ExpectedResult::kPass);
    r.Build(
        {WASM_LOCAL_SET(
             temp3, WASM_SIMD_UNOP(opcode,
                                   WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1)))),
         WASM_LOCAL_SET(
             temp1, WASM_SIMD_UNOP(
                        kExprS128Not,
                        WASM_SIMD_UNOP(kExprS128Not, WASM_LOCAL_GET(temp3)))),
         WASM_LOCAL_SET(
             temp2, WASM_SIMD_UNOP(
                        kExprS128Not,
                        WASM_SIMD_UNOP(kExprS128Not, WASM_LOCAL_GET(temp3)))),
         WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param2), WASM_LOCAL_GET(temp1)),
         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param2),
                                    WASM_LOCAL_GET(temp2)),
         WASM_ONE});
  }

  constexpr uint32_t lanes = kSimd128Size / sizeof(S);
  for (S x : compiler::ValueHelper::GetVector<S>()) {
    for (S y : compiler::ValueHelper::GetVector<S>()) {
      for (uint32_t i = 0; i < lanes / 2; i++) {
        r.builder().WriteMemory(&memory[i], x);
        r.builder().WriteMemory(&memory[i + lanes / 2], y);
      }
      r.Call(0, 16);
      T expected_low = static_cast<T>(x);
      T expected_high = static_cast<T>(y);
      T* output = reinterpret_cast<T*>(memory + lanes);
      for (uint32_t i = 0; i < lanes; i++) {
        CHECK_EQ(IsLowHalfExtensionOp(opcode) ? expected_low : expected_high,
                 output[i]);
      }
    }
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_ForcePackIntToIntExtensionSplat) {
  // Extend 8 bits to 16 bits.
  RunIntToIntExtensionRevecForcePackSplat<uint8_t, uint16_t>(
      kExprI16x8UConvertI8x16Low);
  RunIntToIntExtensionRevecForcePackSplat<int8_t, int16_t>(
      kExprI16x8SConvertI8x16Low);
  RunIntToIntExtensionRevecForcePackSplat<uint8_t, uint16_t>(
      kExprI16x8UConvertI8x16High);
  RunIntToIntExtensionRevecForcePackSplat<int8_t, int16_t>(
      kExprI16x8SConvertI8x16High);

  // Extend 16 bits to 32 bits.
  RunIntToIntExtensionRevecForcePackSplat<uint16_t, uint32_t>(
      kExprI32x4UConvertI16x8Low);
  RunIntToIntExtensionRevecForcePackSplat<int16_t, int32_t>(
      kExprI32x4SConvertI16x8Low);
  RunIntToIntExtensionRevecForcePackSplat<uint16_t, uint32_t>(
      kExprI32x4UConvertI16x8High);
  RunIntToIntExtensionRevecForcePackSplat<int16_t, int32_t>(
      kExprI32x4SConvertI16x8High);

  // Extend 32 bits to 64 bits.
  RunIntToIntExtensionRevecForcePackSplat<uint32_t, uint64_t>(
      kExprI64x2UConvertI32x4Low);
  RunIntToIntExtensionRevecForcePackSplat<int32_t, int64_t>(
      kExprI64x2SConvertI32x4Low);
  RunIntToIntExtensionRevecForcePackSplat<uint32_t, uint64_t>(
      kExprI64x2UConvertI32x4High);
  RunIntToIntExtensionRevecForcePackSplat<int32_t, int64_t>(
      kExprI64x2SConvertI32x4High);
}

// Similar to RunIntToIntExtensionRevecForcePackSplat, but uses load-splat
// as the unary input so this test covers the load-splat packing path.
template <typename S, typename T>
void RunIntToIntExtensionRevecLoadSplat(WasmOpcode opcode1) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  static_assert(sizeof(T) == 2 * sizeof(S),
                "the element size of dst vector must be twice of src vector in "
                "integer to integer extension");

  WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  uint32_t count = 3 * kSimd128Size / sizeof(S);
  S* memory = r.builder().AddMemoryElems<S>(count);

  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  constexpr uint8_t offset = 16;

  {
    // Use Load32Splat as the unary-extension input. This should take the
    // load-splat path and produce a Simd256Unary node.
    TSSimd256VerifyScope ts_scope(
        r.zone(),
        TSSimd256VerifyScope::VerifyHaveOpcode<
            compiler::turboshaft::Opcode::kSimd256Unary>,
        ExpectedResult::kPass);
    r.Build(
        {WASM_LOCAL_SET(temp1, WASM_SIMD_LOAD_OP(kExprS128Load32Splat,
                                                 WASM_LOCAL_GET(param1))),
         WASM_LOCAL_SET(temp2, WASM_SIMD_UNOP(opcode1, WASM_LOCAL_GET(temp1))),
         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param2),
                                    WASM_LOCAL_GET(temp2)),
         WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param2), WASM_LOCAL_GET(temp2)),
         WASM_ONE});
  }

  constexpr uint32_t lanes = kSimd128Size / sizeof(S);
  for (S x : compiler::ValueHelper::GetVector<S>()) {
    for (uint32_t i = 0; i < lanes / 2; i++) {
      r.builder().WriteMemory(&memory[i], x);
    }
    r.Call(0, 16);
    T expected = static_cast<T>(x);
    T* output = reinterpret_cast<T*>(memory + lanes);
    for (uint32_t i = 0; i < lanes / 2; i++) {
      CHECK_EQ(expected, output[i]);
      CHECK_EQ(expected, output[lanes / 2 + i]);
    }
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_IntToIntExtensionLoadSplat) {
  // Extend 8 bits to 16 bits.
  RunIntToIntExtensionRevecLoadSplat<uint8_t, uint16_t>(
      kExprI16x8UConvertI8x16Low);
  RunIntToIntExtensionRevecLoadSplat<int8_t, int16_t>(
      kExprI16x8SConvertI8x16Low);
  RunIntToIntExtensionRevecLoadSplat<uint8_t, uint16_t>(
      kExprI16x8UConvertI8x16High);
  RunIntToIntExtensionRevecLoadSplat<int8_t, int16_t>(
      kExprI16x8SConvertI8x16High);

  // Extend 16 bits to 32 bits.
  RunIntToIntExtensionRevecLoadSplat<uint16_t, uint32_t>(
      kExprI32x4UConvertI16x8Low);
  RunIntToIntExtensionRevecLoadSplat<int16_t, int32_t>(
      kExprI32x4SConvertI16x8Low);
  RunIntToIntExtensionRevecLoadSplat<uint16_t, uint32_t>(
      kExprI32x4UConvertI16x8High);
  RunIntToIntExtensionRevecLoadSplat<int16_t, int32_t>(
      kExprI32x4SConvertI16x8High);

  // Extend 32 bits to 64 bits.
  RunIntToIntExtensionRevecLoadSplat<uint32_t, uint64_t>(
      kExprI64x2UConvertI32x4Low);
  RunIntToIntExtensionRevecLoadSplat<int32_t, int64_t>(
      kExprI64x2SConvertI32x4Low);
  RunIntToIntExtensionRevecLoadSplat<uint32_t, uint64_t>(
      kExprI64x2UConvertI32x4High);
  RunIntToIntExtensionRevecLoadSplat<int32_t, int64_t>(
      kExprI64x2SConvertI32x4High);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_ExtendLowHighRevec) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;

  auto RunCase = [&](WasmOpcode ext0, WasmOpcode ext1,
                     ExpectedResult expected) {
    WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
    int8_t* memory = r.builder().AddMemoryElems<int8_t>(64);

    uint8_t param1 = 0;
    uint8_t param2 = 1;
    uint8_t temp1 = r.AllocateLocal(kWasmS128);
    uint8_t temp2 = r.AllocateLocal(kWasmS128);
    uint8_t temp3 = r.AllocateLocal(kWasmS128);
    constexpr uint8_t offset = 16;

    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveAnySimd256Op, expected);

    // temp3 = v128.load(param1)
    // temp1 = ext0(temp3)
    // temp2 = ext1(temp3)
    // store temp1 at param2, temp2 at param2 + 16
    r.Build({WASM_LOCAL_SET(temp3, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1))),
             WASM_LOCAL_SET(temp1, WASM_SIMD_UNOP(ext0, WASM_LOCAL_GET(temp3))),
             WASM_LOCAL_SET(temp2, WASM_SIMD_UNOP(ext1, WASM_LOCAL_GET(temp3))),
             WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param2),
                                        WASM_LOCAL_GET(temp2)),
             WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param2), WASM_LOCAL_GET(temp1)),
             WASM_ONE});

    for (int i = 0; i < 16; ++i) {
      r.builder().WriteMemory(&memory[i], static_cast<int8_t>(i));
    }
    r.Call(0, 32);

    int16_t* out_memory = reinterpret_cast<int16_t*>(memory + 32);
    bool is_signed = (ext0 == kExprI16x8SConvertI8x16Low ||
                      ext0 == kExprI16x8SConvertI8x16High);
    // Check if inverted (High, Low) order
    bool is_inverted = (ext0 == kExprI16x8SConvertI8x16High ||
                        ext0 == kExprI16x8UConvertI8x16High);
    int16_t expected_value;
    // Check low and high extension results (lanes 0-15)
    for (int i = 0; i < 16; i++) {
      if (is_inverted) {
        if (i < 8) {
          expected_value =
              is_signed ? static_cast<int16_t>(static_cast<int8_t>(i + 8))
                        : static_cast<int16_t>(static_cast<uint8_t>(i + 8));
        } else {
          expected_value =
              is_signed ? static_cast<int16_t>(static_cast<int8_t>(i - 8))
                        : static_cast<int16_t>(static_cast<uint8_t>(i - 8));
        }
      } else {
        expected_value = is_signed
                             ? static_cast<int16_t>(static_cast<int8_t>(i))
                             : static_cast<int16_t>(static_cast<uint8_t>(i));
        CHECK_EQ(expected_value, out_memory[i]);
      }
    }
  };

  // Signed 8 -> 16: (low, high) expected to pass.
  RunCase(kExprI16x8SConvertI8x16Low, kExprI16x8SConvertI8x16High,
          ExpectedResult::kPass);
  // Unsigned 8 -> 16: (low, high) expected to pass.
  RunCase(kExprI16x8UConvertI8x16Low, kExprI16x8UConvertI8x16High,
          ExpectedResult::kPass);
  // Mixed signed / unsigned 8 -> 16: (low, high) expected to fail.
  RunCase(kExprI16x8UConvertI8x16Low, kExprI16x8SConvertI8x16High,
          ExpectedResult::kFail);
  RunCase(kExprI16x8SConvertI8x16Low, kExprI16x8UConvertI8x16High,
          ExpectedResult::kFail);
  // Inverted (high, low) expected to fail.
  RunCase(kExprI16x8SConvertI8x16High, kExprI16x8SConvertI8x16Low,
          ExpectedResult::kFail);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_ForcePackI16x16ConvertI8x16ExpectFail) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  r.builder().AddMemoryElems<int8_t>(48);
  uint8_t param1 = 0;
  uint8_t param2 = 1;

  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  uint8_t temp3 = r.AllocateLocal(kWasmS128);
  constexpr uint8_t offset = 16;
  {
    TSSimd256VerifyScope ts_scope(
        r.zone(),
        TSSimd256VerifyScope::VerifyHaveOpcode<
            compiler::turboshaft::Opcode::kSimdPack128To256>,
        ExpectedResult::kFail);
    // ExprI16x8SConvertI8x16Low use the result of another
    // ExprI16x8SConvertI8x16Low so the force pack should fail.
    r.Build({WASM_LOCAL_SET(temp3, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1))),
             WASM_LOCAL_SET(
                 temp1,
                 WASM_SIMD_UNOP(
                     kExprI16x8Neg,
                     WASM_SIMD_UNOP(kExprS128Not,
                                    WASM_SIMD_UNOP(kExprI16x8SConvertI8x16Low,
                                                   WASM_LOCAL_GET(temp3))))),
             WASM_LOCAL_SET(
                 temp2,
                 WASM_SIMD_UNOP(
                     kExprI16x8Neg,
                     WASM_SIMD_UNOP(kExprS128Not,
                                    WASM_SIMD_UNOP(kExprI16x8SConvertI8x16Low,
                                                   WASM_LOCAL_GET(temp1))))),
             WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param2), WASM_LOCAL_GET(temp1)),
             WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param2),
                                        WASM_LOCAL_GET(temp2)),
             WASM_ONE});
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_ForcePackInternalI16x16ConvertI8x16) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  int8_t* memory = r.builder().AddMemoryElems<int8_t>(64);
  uint8_t param1 = 0;
  uint8_t param2 = 1;

  // Load a i16x8 vector from memory, convert it to i8x16, and add the result
  // back to the original vector. This means that kExprI16x8SConvertI8x16Low
  // will be in an internal packed node, whose inputs are also packed nodes. In
  // this case we should properly handle the inputs by Simd256Extract128Lane.
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  uint8_t temp3 = r.AllocateLocal(kWasmS128);
  uint8_t temp4 = r.AllocateLocal(kWasmS128);
  uint8_t temp5 = r.AllocateLocal(kWasmS128);
  uint8_t temp6 = r.AllocateLocal(kWasmS128);
  constexpr uint8_t offset = 16;
  {
    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveOpcode<
                      compiler::turboshaft::Opcode::kSimdPack128To256>);
    r.Build(
        {WASM_LOCAL_SET(temp3, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1))),
         WASM_LOCAL_SET(
             temp4, WASM_SIMD_LOAD_MEM_OFFSET(offset, WASM_LOCAL_GET(param1))),
         WASM_LOCAL_SET(
             temp1, WASM_SIMD_UNOP(kExprI16x8Neg,
                                   WASM_SIMD_UNOP(kExprI16x8SConvertI8x16Low,
                                                  WASM_LOCAL_GET(temp3)))),
         WASM_LOCAL_SET(
             temp2, WASM_SIMD_UNOP(kExprI16x8Neg,
                                   WASM_SIMD_UNOP(kExprI16x8SConvertI8x16Low,
                                                  WASM_LOCAL_GET(temp3)))),
         WASM_LOCAL_SET(temp5,
                        WASM_SIMD_BINOP(kExprI16x8Add, WASM_LOCAL_GET(temp1),
                                        WASM_LOCAL_GET(temp3))),
         WASM_LOCAL_SET(temp6,
                        WASM_SIMD_BINOP(kExprI16x8Add, WASM_LOCAL_GET(temp2),
                                        WASM_LOCAL_GET(temp4))),
         WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param2), WASM_LOCAL_GET(temp5)),
         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param2),
                                    WASM_LOCAL_GET(temp6)),
         WASM_ONE});
  }
  FOR_INT8_INPUTS(x) {
    for (int i = 0; i < 16; i++) {
      r.builder().WriteMemory(&memory[i], x);
      r.builder().WriteMemory(&memory[i + 16], x);
    }
    r.Call(0, 32);
    int16_t extended_x = static_cast<int16_t>(x);
    int16_t expected_signed =
        -extended_x + ((extended_x << 8) + (extended_x & 0xFF));
    int16_t* out_memory = reinterpret_cast<int16_t*>(memory);
    for (int i = 0; i < 8; i++) {
      CHECK_EQ(expected_signed, out_memory[16 + i]);
      CHECK_EQ(expected_signed, out_memory[24 + i]);
    }
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_ForcePackLoadZero) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  // Use load32_zero for the force packing test.
  {
    // Test ForcePackType::kSplat
    WasmRunner<int32_t> r(TestExecutionTier::kTurbofan);
    int32_t* memory = r.builder().AddMemoryElems<int32_t>(9);
    uint8_t temp1 = r.AllocateLocal(kWasmS128);
    uint8_t temp2 = r.AllocateLocal(kWasmS128);
    {
      TSSimd256VerifyScope ts_scope(
          r.zone(), TSSimd256VerifyScope::VerifyHaveOpcode<
                        compiler::turboshaft::Opcode::kSimdPack128To256>);
      r.Build({WASM_LOCAL_SET(
                   temp1, WASM_SIMD_UNOP(kExprS128Not,
                                         WASM_SIMD_LOAD_OP(kExprS128Load32Zero,
                                                           WASM_ZERO))),
               WASM_LOCAL_SET(
                   temp2, WASM_SIMD_UNOP(kExprS128Not,
                                         WASM_SIMD_LOAD_OP(kExprS128Load32Zero,
                                                           WASM_ZERO))),

               WASM_SIMD_STORE_MEM_OFFSET(20, WASM_ZERO, WASM_LOCAL_GET(temp2)),
               WASM_SIMD_STORE_MEM_OFFSET(4, WASM_ZERO, WASM_LOCAL_GET(temp1)),

               WASM_ONE});
    }

    FOR_INT32_INPUTS(a) {
      int32_t expected_a = ~a;
      constexpr int32_t expected_padding = ~0;
      r.builder().WriteMemory(&memory[0], a);
      r.Call();
      CHECK_EQ(memory[1], expected_a);
      CHECK_EQ(memory[2], expected_padding);
      CHECK_EQ(memory[3], expected_padding);
      CHECK_EQ(memory[4], expected_padding);
      CHECK_EQ(memory[5], expected_a);
      CHECK_EQ(memory[6], expected_padding);
      CHECK_EQ(memory[7], expected_padding);
      CHECK_EQ(memory[8], expected_padding);
    }
  }

  {
    // Test ForcePackType::kGeneral
    WasmRunner<int32_t> r(TestExecutionTier::kTurbofan);
    int32_t* memory = r.builder().AddMemoryElems<int32_t>(10);
    uint8_t temp1 = r.AllocateLocal(kWasmS128);
    uint8_t temp2 = r.AllocateLocal(kWasmS128);
    {
      TSSimd256VerifyScope ts_scope(
          r.zone(), TSSimd256VerifyScope::VerifyHaveOpcode<
                        compiler::turboshaft::Opcode::kSimdPack128To256>);
      r.Build({WASM_LOCAL_SET(
                   temp1, WASM_SIMD_UNOP(kExprS128Not,
                                         WASM_SIMD_LOAD_OP(kExprS128Load32Zero,
                                                           WASM_ZERO))),
               WASM_LOCAL_SET(
                   temp2, WASM_SIMD_UNOP(kExprS128Not, WASM_SIMD_LOAD_OP_OFFSET(
                                                           kExprS128Load32Zero,
                                                           WASM_ZERO, 4))),

               WASM_SIMD_STORE_MEM_OFFSET(24, WASM_ZERO, WASM_LOCAL_GET(temp2)),
               WASM_SIMD_STORE_MEM_OFFSET(8, WASM_ZERO, WASM_LOCAL_GET(temp1)),
               WASM_ONE});
    }

    FOR_INT32_INPUTS(x) {
      FOR_INT32_INPUTS(y) {
        r.builder().WriteMemory(&memory[0], x);
        r.builder().WriteMemory(&memory[1], y);
        r.Call();
        int expected_x = ~x;
        int expected_y = ~y;
        constexpr int32_t expected_padding = ~0;
        CHECK_EQ(memory[2], expected_x);
        CHECK_EQ(memory[3], expected_padding);
        CHECK_EQ(memory[4], expected_padding);
        CHECK_EQ(memory[5], expected_padding);
        CHECK_EQ(memory[6], expected_y);
        CHECK_EQ(memory[7], expected_padding);
        CHECK_EQ(memory[8], expected_padding);
        CHECK_EQ(memory[8], expected_padding);
      }
    }
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_ForcePackInputWithSideEffect) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;

  WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  int8_t* memory = r.builder().AddMemoryElems<int8_t>(48);
  r.builder().SetMemoryShared();

  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  uint8_t temp3 = r.AllocateLocal(kWasmI32);
  uint8_t temp4 = r.AllocateLocal(kWasmS128);
  uint8_t temp5 = r.AllocateLocal(kWasmS128);
  constexpr uint8_t offset = 16;

  {
    TSSimd256VerifyScope ts_scope(
        r.zone(),
        TSSimd256VerifyScope::VerifyHaveOpcode<
            compiler::turboshaft::Opcode::kSimdPack128To256>,
        ExpectedResult::kFail);

    // Use I16x8SConvertI8x16Low for the force packing and test revectorization
    // failed due to side effect in the input tree.
    r.Build({WASM_LOCAL_SET(temp1, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1))),
             WASM_LOCAL_SET(
                 temp2,
                 WASM_SIMD_UNOP(
                     kExprI16x8Abs,
                     WASM_SIMD_UNOP(kExprI16x8Neg,
                                    WASM_SIMD_UNOP(kExprI16x8SConvertI8x16Low,
                                                   WASM_LOCAL_GET(temp1))))),

             WASM_LOCAL_SET(
                 temp3, WASM_ATOMICS_LOAD_OP(kExprI32AtomicLoad,
                                             WASM_I32V_3(kWasmPageSize),
                                             MachineRepresentation::kWord32)),
             WASM_LOCAL_SET(temp4, WASM_SIMD_SHIFT_OP(kExprI32x4ShrU,
                                                      WASM_LOCAL_GET(temp1),
                                                      WASM_LOCAL_GET(temp3))),
             WASM_LOCAL_SET(
                 temp5,
                 WASM_SIMD_UNOP(
                     kExprI16x8Abs,
                     WASM_SIMD_UNOP(kExprI16x8Neg,
                                    WASM_SIMD_UNOP(kExprI16x8SConvertI8x16Low,
                                                   WASM_LOCAL_GET(temp4))))),
             WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param2), WASM_LOCAL_GET(temp2)),
             WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param2),
                                        WASM_LOCAL_GET(temp5)),
             WASM_ONE});
  }

  FOR_INT8_INPUTS(x) {
    for (int i = 0; i < 16; i++) {
      r.builder().WriteMemory(&memory[i], x);
    }
    CHECK_TRAP(r.Call(0, 16));
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_ForcePackWithForcePackedInputs) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;

  WasmRunner<int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  int32_t* memory = r.builder().AddMemoryElems<int32_t>(4);
  uint8_t param1 = 0;
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  uint8_t temp3 = r.AllocateLocal(kWasmS128);
  uint8_t temp4 = r.AllocateLocal(kWasmS128);

  {
    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveOpcode<
                      compiler::turboshaft::Opcode::kSimdPack128To256>);

    // Force-pack temp4 with a I32x4ConvertI16x8Low node and reduced by
    // I32x4Add. Build another SLP tree that will force-pack two
    // I32x4SConvertI16x8Low nodes, one of which will use temp4 as an input.
    r.Build(
        {WASM_LOCAL_SET(temp1, WASM_SIMD_I16x8_SPLAT(WASM_I32V(1))),
         WASM_LOCAL_SET(
             temp2, WASM_SIMD_UNOP(
                        kExprI32x4Neg,
                        WASM_SIMD_UNOP(
                            kExprS128Not,
                            WASM_SIMD_UNOP(
                                kExprI32x4Abs,
                                WASM_SIMD_UNOP(
                                    kExprI32x4Neg,
                                    WASM_SIMD_UNOP(kExprI32x4SConvertI16x8Low,
                                                   WASM_LOCAL_GET(temp1))))))),
         WASM_LOCAL_SET(temp3, WASM_SIMD_I16x8_SPLAT(WASM_I32V(2))),
         WASM_LOCAL_SET(
             temp4, WASM_SIMD_UNOP(kExprI32x4Abs,
                                   WASM_SIMD_UNOP(kExprI32x4SConvertI16x8Low,
                                                  WASM_LOCAL_GET(temp1)))),
         WASM_LOCAL_SET(
             temp3,
             WASM_SIMD_BINOP(
                 kExprI32x4Add, WASM_LOCAL_GET(temp4),
                 WASM_SIMD_UNOP(kExprI32x4Abs,
                                WASM_SIMD_UNOP(kExprI32x4SConvertI16x8Low,
                                               WASM_LOCAL_GET(temp3))))),
         WASM_LOCAL_SET(
             temp4, WASM_SIMD_UNOP(
                        kExprI32x4Neg,
                        WASM_SIMD_UNOP(
                            kExprS128Not,
                            WASM_SIMD_UNOP(
                                kExprI32x4Abs,
                                WASM_SIMD_UNOP(
                                    kExprI32x4Neg,
                                    WASM_SIMD_UNOP(kExprI32x4SConvertI16x8Low,
                                                   WASM_LOCAL_GET(temp4))))))),
         WASM_LOCAL_SET(
             temp3, WASM_SIMD_BINOP(
                        kExprI32x4Add,
                        WASM_SIMD_BINOP(kExprI32x4Add, WASM_LOCAL_GET(temp2),
                                        WASM_LOCAL_GET(temp4)),
                        WASM_LOCAL_GET(temp3))),
         WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param1), WASM_LOCAL_GET(temp3)),
         WASM_ONE});
  }

  r.Call(0);
  auto func = [](int32_t a) { return -(~std::abs(-a)); };
  int32_t expected_signed[2] = {func(1) + func(1) + (1 + 2),
                                func(1) + func(0) + (1 + 2)};
  for (int i = 0; i < 4; i++) {
    CHECK_EQ(expected_signed[i % 2], memory[i]);
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_ForcePackWithForcePackedInputs2) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;

  WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  r.builder().AddMemoryElems<int32_t>(16);
  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  uint8_t temp3 = r.AllocateLocal(kWasmS128);
  uint8_t temp4 = r.AllocateLocal(kWasmS128);
  uint8_t temp5 = r.AllocateLocal(kWasmS128);
  constexpr uint8_t offset = 16;

  {
    TSSimd256VerifyScope ts_scope(
        r.zone(),
        TSSimd256VerifyScope::VerifyHaveOpcode<
            compiler::turboshaft::Opcode::kSimdPack128To256>,
        ExpectedResult::kFail);

    // Force-packed temp3 and temp4 from the first SLP tree.
    // Attempt to force-pack the inputs of temp2 and temp5, but fails as temp4
    // is already force-packed.
    r.Build(
        {WASM_LOCAL_SET(temp1, WASM_SIMD_I32x4_SPLAT(WASM_I32V(-1))),
         WASM_LOCAL_SET(
             temp2, WASM_SIMD_UNOP(kExprI32x4Abs, WASM_SIMD_I32x4_REPLACE_LANE(
                                                      2, WASM_LOCAL_GET(temp1),
                                                      WASM_I32V(-4)))),
         WASM_LOCAL_SET(temp3, WASM_SIMD_I32x4_REPLACE_LANE(
                                   0, WASM_LOCAL_GET(temp1), WASM_I32V(-2))),
         WASM_LOCAL_SET(temp4, WASM_SIMD_I32x4_REPLACE_LANE(
                                   1, WASM_LOCAL_GET(temp1), WASM_I32V(-3))),
         WASM_LOCAL_SET(
             temp5, WASM_SIMD_UNOP(kExprI32x4Abs, WASM_SIMD_I32x4_REPLACE_LANE(
                                                      2, WASM_LOCAL_GET(temp4),
                                                      WASM_I32V(-4)))),
         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param1),
                                    WASM_LOCAL_GET(temp4)),
         WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param1), WASM_LOCAL_GET(temp3)),
         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param2),
                                    WASM_LOCAL_GET(temp5)),
         WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param2), WASM_LOCAL_GET(temp2)),
         WASM_ONE});
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_ForcePackInputsExpectFail) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;

  WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  r.builder().AddMemoryElems<int8_t>(64);
  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  uint8_t temp3 = r.AllocateLocal(kWasmI32);
  uint8_t temp4 = r.AllocateLocal(kWasmS128);
  uint8_t temp5 = r.AllocateLocal(kWasmS128);
  uint8_t temp6 = r.AllocateLocal(kWasmS128);
  uint8_t temp7 = r.AllocateLocal(kWasmS128);
  uint8_t temp8 = r.AllocateLocal(kWasmS128);
  constexpr uint8_t offset = 16;

  {
    TSSimd256VerifyScope ts_scope(
        r.zone(),
        TSSimd256VerifyScope::VerifyHaveOpcode<
            compiler::turboshaft::Opcode::kSimdPack128To256>,
        ExpectedResult::kFail);

    // Force-pack two I32x4ConvertI16x8Low nodes, the one with bigger OpIndex
    // has an input from temp4. Later in the same SLP tree, we will try to
    // force-pack temp4 with temp7 from another tree branch. We should forbid
    // this force-packing since it will cause unchecked reordering of temp3
    // (input of temp7) before temp4.
    r.Build({WASM_LOCAL_SET(temp1, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1))),
             WASM_LOCAL_SET(temp2, WASM_SIMD_LOAD_MEM_OFFSET(
                                       offset, WASM_LOCAL_GET(param1))),
             WASM_LOCAL_SET(
                 temp1,
                 WASM_SIMD_UNOP(
                     kExprI16x8Neg,
                     WASM_SIMD_UNOP(kExprI16x8Abs,
                                    WASM_SIMD_UNOP(kExprI16x8SConvertI8x16Low,
                                                   WASM_LOCAL_GET(temp1))))),
             WASM_LOCAL_SET(
                 temp3, WASM_ATOMICS_LOAD_OP(kExprI32AtomicLoad,
                                             WASM_I32V_3(kWasmPageSize),
                                             MachineRepresentation::kWord32)),
             WASM_LOCAL_SET(temp4, WASM_SIMD_I16x8_REPLACE_LANE(
                                       0, WASM_LOCAL_GET(temp2), WASM_I32V(1))),
             WASM_LOCAL_SET(
                 temp5, WASM_SIMD_BINOP(kExprI16x8Add, WASM_LOCAL_GET(temp1),
                                        WASM_LOCAL_GET(temp4))),
             WASM_LOCAL_SET(
                 temp6,
                 WASM_SIMD_UNOP(
                     kExprI16x8Neg,
                     WASM_SIMD_UNOP(kExprI16x8Abs,
                                    WASM_SIMD_UNOP(kExprI16x8SConvertI8x16Low,
                                                   WASM_LOCAL_GET(temp4))))),
             WASM_LOCAL_SET(
                 temp7, WASM_SIMD_I16x8_REPLACE_LANE(1, WASM_LOCAL_GET(temp2),
                                                     WASM_LOCAL_GET(temp3))),
             WASM_LOCAL_SET(
                 temp8, WASM_SIMD_BINOP(kExprI16x8Add, WASM_LOCAL_GET(temp6),
                                        WASM_LOCAL_GET(temp7))),
             WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param2), WASM_LOCAL_GET(temp5)),
             WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param2),
                                        WASM_LOCAL_GET(temp8)),
             WASM_ONE});
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_TwoForcePackExpectFail) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  r.builder().AddMemoryElems<int8_t>(64);
  uint8_t param1 = 0;
  uint8_t param2 = 1;

  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  uint8_t temp3 = r.AllocateLocal(kWasmS128);
  constexpr uint8_t offset = 16;
  {
    TSSimd256VerifyScope ts_scope(
        r.zone(),
        TSSimd256VerifyScope::VerifyHaveOpcode<
            compiler::turboshaft::Opcode::kSimdPack128To256>,
        ExpectedResult::kFail);
    // ExprI16x8SConvertI8x16Low will use the result of another
    // ExprI16x8SConvertI8x16Low so the force pack should fail due to input
    // dependency. ForcePack another two ExprI16x8SConvertI8x16Low nodes that
    // will verify empty of shared hash-set and fail eventually due to higher
    // cost.
    r.Build(
        {WASM_LOCAL_SET(temp3, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1))),
         WASM_LOCAL_SET(
             temp1,
             WASM_SIMD_UNOP(
                 kExprI16x8Neg,
                 WASM_SIMD_UNOP(kExprS128Not,
                                WASM_SIMD_UNOP(kExprI16x8SConvertI8x16Low,
                                               WASM_LOCAL_GET(temp3))))),
         WASM_LOCAL_SET(
             temp2,
             WASM_SIMD_UNOP(
                 kExprI16x8Neg,
                 WASM_SIMD_UNOP(kExprS128Not,
                                WASM_SIMD_UNOP(kExprI16x8SConvertI8x16Low,
                                               WASM_LOCAL_GET(temp1))))),
         WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param2), WASM_LOCAL_GET(temp1)),
         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param2),
                                    WASM_LOCAL_GET(temp2)),
         WASM_LOCAL_SET(temp1, WASM_SIMD_I16x8_SPLAT(WASM_I32V(1))),
         WASM_LOCAL_SET(
             temp2, WASM_SIMD_BINOP(kExprI32x4Add,
                                    WASM_SIMD_UNOP(kExprI32x4SConvertI16x8Low,
                                                   WASM_LOCAL_GET(temp1)),
                                    WASM_SIMD_UNOP(kExprI32x4SConvertI16x8Low,
                                                   WASM_LOCAL_GET(temp1)))),
         WASM_SIMD_STORE_MEM_OFFSET(2 * offset, WASM_LOCAL_GET(param2),
                                    WASM_LOCAL_GET(temp2)),
         WASM_ONE});
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_ForcePackInputsRevisited) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;

  WasmRunner<int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  int16_t* memory = r.builder().AddMemoryElems<int16_t>(16);
  uint8_t param1 = 0;
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  uint8_t temp3 = r.AllocateLocal(kWasmS128);
  uint8_t temp4 = r.AllocateLocal(kWasmS128);
  uint8_t temp5 = r.AllocateLocal(kWasmS128);
  constexpr uint8_t offset = 16;

  {
    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveOpcode<
                      compiler::turboshaft::Opcode::kSimdPack128To256>);

    // Force-pack two I32x4ConvertI16x8Low nodes, the one with bigger OpIndex
    // has an input tree from temp4 that will be reduced earlier. Input temp3
    // will be revisited in ReduceInputsOfOp.
    r.Build({WASM_LOCAL_SET(temp1, WASM_SIMD_I16x8_SPLAT(WASM_I32V(10))),
             WASM_LOCAL_SET(
                 temp2,
                 WASM_SIMD_UNOP(
                     kExprI16x8Neg,
                     WASM_SIMD_UNOP(kExprI16x8Abs,
                                    WASM_SIMD_UNOP(kExprI16x8SConvertI8x16Low,
                                                   WASM_LOCAL_GET(temp1))))),
             WASM_LOCAL_SET(temp3, WASM_SIMD_I8x16_REPLACE_LANE(
                                       2, WASM_LOCAL_GET(temp1), WASM_I32V(1))),
             WASM_LOCAL_SET(
                 temp4, WASM_SIMD_BINOP(kExprI8x16Add, WASM_LOCAL_GET(temp3),
                                        WASM_SIMD_UNOP(kExprI8x16Abs,
                                                       WASM_LOCAL_GET(temp3)))),
             WASM_LOCAL_SET(
                 temp5,
                 WASM_SIMD_UNOP(
                     kExprI16x8Neg,
                     WASM_SIMD_UNOP(kExprI16x8Abs,
                                    WASM_SIMD_UNOP(kExprI16x8SConvertI8x16Low,
                                                   WASM_LOCAL_GET(temp4))))),
             WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param1), WASM_LOCAL_GET(temp5)),
             WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param1),
                                        WASM_LOCAL_GET(temp2)),
             WASM_ONE});
  }

  r.Call(0);
  auto func = [](int16_t a) { return -std::abs(a); };
  CHECK_EQ(func(10), memory[8]);
  CHECK_EQ(func(10 + 10), memory[0]);
  CHECK_EQ(func(1 + 1), memory[2]);
}

template <bool inputs_swapped = false>
void RunForcePackF32x4ReplaceLaneIntersectTest() {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  float* memory = r.builder().AddMemoryElems<float>(16);
  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  uint8_t temp3 = r.AllocateLocal(kWasmS128);
  uint8_t temp4 = r.AllocateLocal(kWasmS128);
  uint8_t temp5 = r.AllocateLocal(kWasmS128);
  constexpr uint8_t offset = 16;
  uint8_t add1, add2, add3, add4;
  if constexpr (inputs_swapped) {
    add1 = temp3;
    add2 = temp2;
    add3 = temp4;
    add4 = temp3;
  } else {
    add1 = temp2;
    add2 = temp3;
    add3 = temp3;
    add4 = temp4;
  }

  {
    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveOpcode<
                      compiler::turboshaft::Opcode::kSimdPack128To256>);
    // Test force-packing two f32x4 replace_lanes(2, 3) or (3, 4) in
    // ForcePackNode, and intersected replace_lanes(3, 4) or (2, 3) in
    // IntersectPackNode. Reduce the ForcePackNode and IntersectPackNode in
    // different order.
    r.Build(
        {WASM_LOCAL_SET(temp1, WASM_SIMD_F32x4_SPLAT(WASM_F32(3.14f))),
         WASM_LOCAL_SET(temp2, WASM_SIMD_F32x4_REPLACE_LANE(
                                   0, WASM_LOCAL_GET(temp1), WASM_F32(0.0f))),
         WASM_LOCAL_SET(temp3, WASM_SIMD_F32x4_REPLACE_LANE(
                                   1, WASM_LOCAL_GET(temp1), WASM_F32(1.0f))),
         WASM_LOCAL_SET(temp4, WASM_SIMD_F32x4_REPLACE_LANE(
                                   2, WASM_LOCAL_GET(temp1), WASM_F32(2.0f))),
         WASM_LOCAL_SET(
             temp5,
             WASM_SIMD_BINOP(
                 kExprF32x4Mul, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1)),
                 WASM_SIMD_BINOP(kExprF32x4Add, WASM_LOCAL_GET(add1),
                                 WASM_LOCAL_GET(add2)))),
         WASM_LOCAL_SET(
             temp4,
             WASM_SIMD_BINOP(
                 kExprF32x4Mul,
                 WASM_SIMD_LOAD_MEM_OFFSET(offset, WASM_LOCAL_GET(param1)),
                 WASM_SIMD_BINOP(kExprF32x4Add, WASM_LOCAL_GET(add3),
                                 WASM_LOCAL_GET(add4)))),
         WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param2), WASM_LOCAL_GET(temp5)),
         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param2),
                                    WASM_LOCAL_GET(temp4)),
         WASM_ONE});
  }

  for (int i = 0; i < 8; i++) {
    r.builder().WriteMemory(&memory[i], 2.0f);
  }
  r.Call(0, 32);
  CHECK_EQ(Mul(Add(3.14f, 0.0f), 2.0f), memory[8]);
  CHECK_EQ(Mul(Add(3.14f, 1.0f), 2.0f), memory[9]);
  CHECK_EQ(Mul(Add(3.14f, 1.0f), 2.0f), memory[13]);
  CHECK_EQ(Mul(Add(3.14f, 2.0f), 2.0f), memory[14]);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_ForcePackF32x4ReplaceLaneIntersect1) {
  RunForcePackF32x4ReplaceLaneIntersectTest<false>();
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_ForcePackF32x4ReplaceLaneIntersect2) {
  RunForcePackF32x4ReplaceLaneIntersectTest<true>();
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_ForcePackWithIntersectedInputs) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  r.builder().AddMemoryElems<float>(16);
  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  uint8_t temp3 = r.AllocateLocal(kWasmS128);
  uint8_t temp4 = r.AllocateLocal(kWasmS128);
  uint8_t temp5 = r.AllocateLocal(kWasmS128);
  uint8_t temp6 = r.AllocateLocal(kWasmS128);
  constexpr uint8_t offset = 16;

  {
    TSSimd256VerifyScope ts_scope(
        r.zone(),
        TSSimd256VerifyScope::VerifyHaveOpcode<
            compiler::turboshaft::Opcode::kSimdPack128To256>,
        ExpectedResult::kFail);
    // Force-pack two replace_lanes(temp3, temp4) and intersected
    // replace_lanes(temp4, temp5) in IntersectPackNode in another tree. Then
    // force-packing (temp2, temp6), where temp5 is input of temp6 and is
    // already in an IntersectPackNode. Revectorization is expected to fail due
    // to input dependency.
    r.Build(
        {WASM_LOCAL_SET(temp1, WASM_SIMD_F32x4_SPLAT(WASM_F32(3.14f))),
         WASM_LOCAL_SET(temp2, WASM_SIMD_F32x4_REPLACE_LANE(
                                   3, WASM_LOCAL_GET(temp1), WASM_F32(3.0f))),
         WASM_LOCAL_SET(temp3, WASM_SIMD_F32x4_REPLACE_LANE(
                                   0, WASM_LOCAL_GET(temp1), WASM_F32(0.0f))),
         WASM_LOCAL_SET(temp4, WASM_SIMD_F32x4_REPLACE_LANE(
                                   1, WASM_LOCAL_GET(temp1), WASM_F32(1.0f))),
         WASM_LOCAL_SET(temp5, WASM_SIMD_F32x4_REPLACE_LANE(
                                   2, WASM_LOCAL_GET(temp1), WASM_F32(2.0f))),
         WASM_LOCAL_SET(temp6, WASM_SIMD_F32x4_REPLACE_LANE(
                                   1, WASM_LOCAL_GET(temp5), WASM_F32(1.0f))),
         WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param1), WASM_LOCAL_GET(temp3)),
         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param1),
                                    WASM_LOCAL_GET(temp4)),
         WASM_LOCAL_SET(
             temp3, WASM_SIMD_BINOP(
                        kExprF32x4Mul, WASM_LOCAL_GET(temp1),
                        WASM_SIMD_BINOP(kExprF32x4Add, WASM_LOCAL_GET(temp4),
                                        WASM_LOCAL_GET(temp2)))),
         WASM_LOCAL_SET(
             temp4, WASM_SIMD_BINOP(
                        kExprF32x4Mul, WASM_LOCAL_GET(temp1),
                        WASM_SIMD_BINOP(kExprF32x4Add, WASM_LOCAL_GET(temp5),
                                        WASM_LOCAL_GET(temp6)))),
         WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param2), WASM_LOCAL_GET(temp3)),
         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param2),
                                    WASM_LOCAL_GET(temp4)),
         WASM_ONE});
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_IntersectPackNodeMerge1) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  float* memory = r.builder().AddMemoryElems<float>(24);
  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  uint8_t temp3 = r.AllocateLocal(kWasmS128);
  uint8_t temp4 = r.AllocateLocal(kWasmS128);
  uint8_t temp5 = r.AllocateLocal(kWasmS128);
  uint8_t temp6 = r.AllocateLocal(kWasmS128);
  uint8_t temp7 = r.AllocateLocal(kWasmS128);
  uint8_t temp8 = r.AllocateLocal(kWasmS128);
  constexpr uint8_t offset = 16;
  // Build an SLPTree with default, ForcePackNode and IntersectPackNode. Build
  // another SLPTree that will merge with the default and IntersectPackNode.
  {
    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveOpcode<
                      compiler::turboshaft::Opcode::kSimdPack128To256>);
    r.Build(
        {WASM_LOCAL_SET(temp1, WASM_SIMD_F32x4_SPLAT(WASM_F32(3.14f))),
         WASM_LOCAL_SET(temp2, WASM_SIMD_F32x4_REPLACE_LANE(
                                   0, WASM_LOCAL_GET(temp1), WASM_F32(0.0f))),
         WASM_LOCAL_SET(temp3, WASM_SIMD_F32x4_REPLACE_LANE(
                                   1, WASM_LOCAL_GET(temp1), WASM_F32(1.0f))),
         WASM_LOCAL_SET(temp4, WASM_SIMD_F32x4_REPLACE_LANE(
                                   2, WASM_LOCAL_GET(temp1), WASM_F32(2.0f))),
         WASM_LOCAL_SET(temp5, WASM_SIMD_LOAD_MEM(WASM_ZERO)),
         WASM_LOCAL_SET(temp6, WASM_SIMD_LOAD_MEM_OFFSET(offset, WASM_ZERO)),
         WASM_LOCAL_SET(
             temp7, WASM_SIMD_BINOP(
                        kExprF32x4Add, WASM_LOCAL_GET(temp5),
                        WASM_SIMD_BINOP(kExprF32x4Add, WASM_LOCAL_GET(temp2),
                                        WASM_LOCAL_GET(temp3)))),
         WASM_LOCAL_SET(
             temp8, WASM_SIMD_BINOP(
                        kExprF32x4Add, WASM_LOCAL_GET(temp6),
                        WASM_SIMD_BINOP(kExprF32x4Add, WASM_LOCAL_GET(temp3),
                                        WASM_LOCAL_GET(temp4)))),
         WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param1), WASM_LOCAL_GET(temp7)),
         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param1),
                                    WASM_LOCAL_GET(temp8)),
         WASM_LOCAL_SET(
             temp7, WASM_SIMD_BINOP(
                        kExprF32x4Add, WASM_LOCAL_GET(temp5),
                        WASM_SIMD_BINOP(kExprF32x4Add, WASM_LOCAL_GET(temp2),
                                        WASM_LOCAL_GET(temp3)))),
         WASM_LOCAL_SET(
             temp8, WASM_SIMD_BINOP(
                        kExprF32x4Add, WASM_LOCAL_GET(temp6),
                        WASM_SIMD_BINOP(kExprF32x4Add, WASM_LOCAL_GET(temp4),
                                        WASM_LOCAL_GET(temp4)))),
         WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param2), WASM_LOCAL_GET(temp7)),
         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param2),
                                    WASM_LOCAL_GET(temp8)),
         WASM_ONE});
  }
  for (int i = 0; i < 8; i++) {
    r.builder().WriteMemory(&memory[i], 2.0f);
  }

  r.Call(32, 64);
  CHECK_EQ(Add(Add(3.14f, 0.0f), 2.0f), memory[8]);
  CHECK_EQ(Add(Add(3.14f, 1.0f), 2.0f), memory[9]);
  CHECK_EQ(Add(Add(3.14f, 1.0f), 2.0f), memory[13]);
  CHECK_EQ(Add(Add(3.14f, 2.0f), 2.0f), memory[14]);
  CHECK_EQ(Add(Add(3.14f, 0.0f), 2.0f), memory[16]);
  CHECK_EQ(Add(Add(3.14f, 1.0f), 2.0f), memory[17]);
  CHECK_EQ(Add(Add(2.0f, 2.0f), 2.0f), memory[22]);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_IntersectPackNodeMerge2) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  float* memory = r.builder().AddMemoryElems<float>(24);
  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  uint8_t temp3 = r.AllocateLocal(kWasmS128);
  uint8_t temp4 = r.AllocateLocal(kWasmS128);
  uint8_t temp5 = r.AllocateLocal(kWasmS128);
  uint8_t temp6 = r.AllocateLocal(kWasmS128);
  uint8_t temp7 = r.AllocateLocal(kWasmS128);
  uint8_t temp8 = r.AllocateLocal(kWasmS128);
  constexpr uint8_t offset = 16;
  // Build an SLPTree with default, ForcePackNode(2, 3) and IntersectPackNode(3,
  // 4). Build another SLPTree that will create new IntersectPackNode(1, 3) and
  // (4, 4) and expand the existing revetorizable_intersect_node map entries.
  // This test will ensure no missing IntersectPackNode after the merge.
  {
    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveOpcode<
                      compiler::turboshaft::Opcode::kSimdPack128To256>);
    r.Build(
        {WASM_LOCAL_SET(temp1, WASM_SIMD_F32x4_SPLAT(WASM_F32(3.14f))),
         WASM_LOCAL_SET(temp2, WASM_SIMD_F32x4_REPLACE_LANE(
                                   0, WASM_LOCAL_GET(temp1), WASM_F32(0.0f))),
         WASM_LOCAL_SET(temp3, WASM_SIMD_F32x4_REPLACE_LANE(
                                   1, WASM_LOCAL_GET(temp1), WASM_F32(1.0f))),
         WASM_LOCAL_SET(temp4, WASM_SIMD_F32x4_REPLACE_LANE(
                                   2, WASM_LOCAL_GET(temp1), WASM_F32(2.0f))),
         WASM_LOCAL_SET(temp5, WASM_SIMD_LOAD_MEM(WASM_ZERO)),
         WASM_LOCAL_SET(temp6, WASM_SIMD_LOAD_MEM_OFFSET(offset, WASM_ZERO)),
         WASM_LOCAL_SET(
             temp7, WASM_SIMD_BINOP(
                        kExprF32x4Add, WASM_LOCAL_GET(temp5),
                        WASM_SIMD_BINOP(kExprF32x4Add, WASM_LOCAL_GET(temp2),
                                        WASM_LOCAL_GET(temp3)))),
         WASM_LOCAL_SET(
             temp8, WASM_SIMD_BINOP(
                        kExprF32x4Add, WASM_LOCAL_GET(temp6),
                        WASM_SIMD_BINOP(kExprF32x4Add, WASM_LOCAL_GET(temp3),
                                        WASM_LOCAL_GET(temp4)))),
         WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param1), WASM_LOCAL_GET(temp7)),
         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param1),
                                    WASM_LOCAL_GET(temp8)),
         WASM_LOCAL_SET(temp1, WASM_SIMD_F32x4_REPLACE_LANE(
                                   3, WASM_LOCAL_GET(temp1), WASM_F32(3.0f))),
         WASM_LOCAL_SET(
             temp7, WASM_SIMD_BINOP(
                        kExprF32x4Add, WASM_LOCAL_GET(temp5),
                        WASM_SIMD_BINOP(kExprF32x4Add, WASM_LOCAL_GET(temp1),
                                        WASM_LOCAL_GET(temp4)))),
         WASM_LOCAL_SET(
             temp8, WASM_SIMD_BINOP(
                        kExprF32x4Add, WASM_LOCAL_GET(temp6),
                        WASM_SIMD_BINOP(kExprF32x4Add, WASM_LOCAL_GET(temp3),
                                        WASM_LOCAL_GET(temp4)))),
         WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param2), WASM_LOCAL_GET(temp7)),
         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param2),
                                    WASM_LOCAL_GET(temp8)),
         WASM_ONE});
  }
  for (int i = 0; i < 8; i++) {
    r.builder().WriteMemory(&memory[i], 2.0f);
  }

  r.Call(32, 64);
  CHECK_EQ(Add(Add(3.14f, 0.0f), 2.0f), memory[8]);
  CHECK_EQ(Add(Add(3.14f, 1.0f), 2.0f), memory[9]);
  CHECK_EQ(Add(Add(3.14f, 1.0f), 2.0f), memory[13]);
  CHECK_EQ(Add(Add(3.14f, 2.0f), 2.0f), memory[14]);
  CHECK_EQ(Add(Add(3.14f, 2.0f), 2.0f), memory[18]);
  CHECK_EQ(Add(Add(3.14f, 3.0f), 2.0f), memory[19]);
  CHECK_EQ(Add(Add(3.14f, 1.0f), 2.0f), memory[21]);
  CHECK_EQ(Add(Add(3.14f, 2.0f), 2.0f), memory[22]);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_IntersectPackNodeMerge3) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  float* memory = r.builder().AddMemoryElems<float>(24);
  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  uint8_t temp3 = r.AllocateLocal(kWasmS128);
  uint8_t temp4 = r.AllocateLocal(kWasmS128);
  uint8_t temp5 = r.AllocateLocal(kWasmS128);
  uint8_t temp6 = r.AllocateLocal(kWasmS128);
  uint8_t temp7 = r.AllocateLocal(kWasmS128);
  uint8_t temp8 = r.AllocateLocal(kWasmS128);
  constexpr uint8_t offset = 16;
  // Build an SLPTree with default, ForcePackNode(2, 3) and IntersectPackNode(4,
  // 3). Build another SLPTree that will visit duplicate IntersectPackNode(4, 3)
  // and create another IntersectPackNode(4, 1), where temp4 is part of an
  // IntersectPackNode while not exists in any PackNode.
  {
    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveOpcode<
                      compiler::turboshaft::Opcode::kSimdPack128To256>);
    r.Build(
        {WASM_LOCAL_SET(temp1, WASM_SIMD_F32x4_SPLAT(WASM_F32(3.14f))),
         WASM_LOCAL_SET(temp2, WASM_SIMD_F32x4_REPLACE_LANE(
                                   0, WASM_LOCAL_GET(temp1), WASM_F32(0.0f))),
         WASM_LOCAL_SET(temp3, WASM_SIMD_F32x4_REPLACE_LANE(
                                   1, WASM_LOCAL_GET(temp1), WASM_F32(1.0f))),
         WASM_LOCAL_SET(temp4, WASM_SIMD_F32x4_REPLACE_LANE(
                                   2, WASM_LOCAL_GET(temp1), WASM_F32(2.0f))),
         WASM_LOCAL_SET(temp5, WASM_SIMD_LOAD_MEM(WASM_ZERO)),
         WASM_LOCAL_SET(temp6, WASM_SIMD_LOAD_MEM_OFFSET(offset, WASM_ZERO)),
         WASM_LOCAL_SET(
             temp7, WASM_SIMD_BINOP(
                        kExprF32x4Add, WASM_LOCAL_GET(temp5),
                        WASM_SIMD_BINOP(kExprF32x4Add, WASM_LOCAL_GET(temp2),
                                        WASM_LOCAL_GET(temp4)))),
         WASM_LOCAL_SET(
             temp8, WASM_SIMD_BINOP(
                        kExprF32x4Add, WASM_LOCAL_GET(temp6),
                        WASM_SIMD_BINOP(kExprF32x4Add, WASM_LOCAL_GET(temp3),
                                        WASM_LOCAL_GET(temp3)))),
         WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param1), WASM_LOCAL_GET(temp7)),
         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param1),
                                    WASM_LOCAL_GET(temp8)),
         WASM_LOCAL_SET(temp1, WASM_SIMD_F32x4_REPLACE_LANE(
                                   3, WASM_LOCAL_GET(temp1), WASM_F32(3.0f))),
         WASM_LOCAL_SET(
             temp7, WASM_SIMD_BINOP(
                        kExprF32x4Add, WASM_LOCAL_GET(temp5),
                        WASM_SIMD_BINOP(kExprF32x4Add, WASM_LOCAL_GET(temp4),
                                        WASM_LOCAL_GET(temp4)))),
         WASM_LOCAL_SET(
             temp8, WASM_SIMD_BINOP(
                        kExprF32x4Add, WASM_LOCAL_GET(temp6),
                        WASM_SIMD_BINOP(kExprF32x4Add, WASM_LOCAL_GET(temp3),
                                        WASM_LOCAL_GET(temp1)))),
         WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param2), WASM_LOCAL_GET(temp7)),
         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param2),
                                    WASM_LOCAL_GET(temp8)),
         WASM_ONE});
  }
  for (int i = 0; i < 8; i++) {
    r.builder().WriteMemory(&memory[i], 2.0f);
  }

  r.Call(32, 64);
  // temp2 + temp4 + temp5
  CHECK_EQ(Add(Add(3.14f, 0.0f), 2.0f), memory[8]);
  CHECK_EQ(Add(Add(3.14f, 3.14f), 2.0f), memory[9]);
  CHECK_EQ(Add(Add(3.14f, 2.0f), 2.0f), memory[10]);
  // temp3 + temp3 + temp6
  CHECK_EQ(Add(Add(3.14f, 3.14f), 2.0f), memory[12]);
  CHECK_EQ(Add(Add(1.0f, 1.0f), 2.0f), memory[13]);
  CHECK_EQ(Add(Add(3.14f, 3.14f), 2.0f), memory[14]);
  // temp4 + temp4 + temp5
  CHECK_EQ(Add(Add(3.14f, 3.14f), 2.0f), memory[16]);
  CHECK_EQ(Add(Add(2.0f, 2.0f), 2.0f), memory[18]);
  CHECK_EQ(Add(Add(3.14f, 3.14f), 2.0f), memory[19]);
  // temp3 + temp1 + temp6
  CHECK_EQ(Add(Add(3.14f, 3.14f), 2.0f), memory[20]);
  CHECK_EQ(Add(Add(1.0f, 3.14f), 2.0f), memory[21]);
  CHECK_EQ(Add(Add(3.14f, 3.0f), 2.0f), memory[23]);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_ForcePackExtractInputsTest) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  float* memory = r.builder().AddMemoryElems<float>(20);
  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  uint8_t temp3 = r.AllocateLocal(kWasmS128);
  uint8_t temp4 = r.AllocateLocal(kWasmS128);
  uint8_t temp5 = r.AllocateLocal(kWasmS128);
  uint8_t temp6 = r.AllocateLocal(kWasmS128);
  uint8_t temp7 = r.AllocateLocal(kWasmS128);
  constexpr uint8_t offset = 16;

  uint8_t c[kSimd128Size];
  for (size_t i = 0; i < kSimd128Size / sizeof(float); i++) {
    WriteLittleEndianValue<float>(reinterpret_cast<float*>(c) + i, 0.1f);
  }

  {
    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveOpcode<
                      compiler::turboshaft::Opcode::kSimdPack128To256>);
    // Test force-packing two f32x4 replace_lanes(2, 6), while input of node 6:
    // node 5 will also be packed and emit additional Extract128 node due to
    // used by unpacked nodes.
    r.Build(
        {WASM_LOCAL_SET(temp1, WASM_SIMD_F32x4_SPLAT(WASM_F32(3.14f))),
         WASM_LOCAL_SET(temp2, WASM_SIMD_F32x4_REPLACE_LANE(
                                   0, WASM_LOCAL_GET(temp1), WASM_F32(0.0f))),
         WASM_LOCAL_SET(temp3, WASM_SIMD_CONSTANT(c)),
         WASM_LOCAL_SET(
             temp4,
             WASM_SIMD_BINOP(
                 kExprF32x4Mul, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1)),
                 WASM_SIMD_BINOP(kExprF32x4Add, WASM_LOCAL_GET(temp3),
                                 WASM_LOCAL_GET(temp2)))),
         WASM_LOCAL_SET(temp5, WASM_SIMD_CONSTANT(c)),
         WASM_LOCAL_SET(temp6, WASM_SIMD_F32x4_REPLACE_LANE(
                                   2, WASM_LOCAL_GET(temp5), WASM_F32(2.0f))),
         WASM_LOCAL_SET(
             temp7,
             WASM_SIMD_BINOP(
                 kExprF32x4Mul,
                 WASM_SIMD_LOAD_MEM_OFFSET(offset, WASM_LOCAL_GET(param1)),
                 WASM_SIMD_BINOP(kExprF32x4Add, WASM_LOCAL_GET(temp5),
                                 WASM_LOCAL_GET(temp6)))),
         WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param2), WASM_LOCAL_GET(temp4)),
         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param2),
                                    WASM_LOCAL_GET(temp7)),
         WASM_SIMD_STORE_MEM_OFFSET(offset * 2, WASM_LOCAL_GET(param2),
                                    WASM_LOCAL_GET(temp5)),
         WASM_ONE});
  }

  for (int i = 0; i < 8; i++) {
    r.builder().WriteMemory(&memory[i], 2.0f);
  }
  r.Call(0, 32);
  CHECK_EQ(Mul(Add(0.0f, 0.1f), 2.0f), memory[8]);
  CHECK_EQ(Mul(Add(3.14f, 0.1f), 2.0f), memory[9]);
  CHECK_EQ(Mul(Add(0.1f, 0.1f), 2.0f), memory[13]);
  CHECK_EQ(Mul(Add(2.0f, 0.1f), 2.0f), memory[14]);
  CHECK_EQ(0.1f, memory[16]);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_RevecCommutativeOp) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX) || !CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t, int32_t, int32_t, int32_t> r(
      TestExecutionTier::kTurbofan);
  int32_t* memory = r.builder().AddMemoryElems<int32_t>(16);
  // Add int variable a to each element of 256 bit vectors b, store the result
  // in c
  //   int32_t a,
  //   simd128 *b,*c;
  //   *c = splat(a) + *b;
  //   *(c+1) = *(b+1) + splat(a);
  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t param3 = 2;

  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  uint8_t temp3 = r.AllocateLocal(kWasmS128);
  constexpr uint8_t offset = 16;
  {
    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveOpWithKind<
                      compiler::turboshaft::Simd256BinopOp,
                      compiler::turboshaft::Simd256BinopOp::Kind::kI32x8Add>);
    r.Build(
        {WASM_LOCAL_SET(temp1, WASM_SIMD_I32x4_SPLAT(WASM_LOCAL_GET(param1))),
         WASM_LOCAL_SET(temp2, WASM_SIMD_BINOP(
                                   kExprI32x4Add, WASM_LOCAL_GET(temp1),
                                   WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param2)))),
         WASM_LOCAL_SET(temp3,
                        WASM_SIMD_BINOP(kExprI32x4Add,
                                        WASM_SIMD_LOAD_MEM_OFFSET(
                                            offset, WASM_LOCAL_GET(param2)),
                                        WASM_LOCAL_GET(temp1))),
         WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param3), WASM_LOCAL_GET(temp2)),
         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param3),
                                    WASM_LOCAL_GET(temp3)),
         WASM_ONE});
  }

  for (int32_t x : compiler::ValueHelper::GetVector<int32_t>()) {
    for (int32_t y : compiler::ValueHelper::GetVector<int32_t>()) {
      for (int i = 0; i < 8; i++) {
        r.builder().WriteMemory(&memory[i], y);
      }
      int64_t expected = base::AddWithWraparound(x, y);
      CHECK_EQ(r.Call(x, 0, 32), 1);
      for (int i = 0; i < 8; i++) {
        CHECK_EQ(expected, memory[i + 8]);
      }
    }
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I16x16SConvertI32x8) {
  RunIntToIntNarrowingRevecTest<int32_t, int16_t>(kExprI16x8SConvertI32x4);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I16x16UConvertI32x8) {
  RunIntToIntNarrowingRevecTest<int32_t, uint16_t>(kExprI16x8UConvertI32x4);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I8x32SConvertI16x16) {
  RunIntToIntNarrowingRevecTest<int16_t, int8_t>(kExprI8x16SConvertI16x8);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I8x32UConvertI16x16) {
  RunIntToIntNarrowingRevecTest<int16_t, uint8_t>(kExprI8x16UConvertI16x8);
}

#define RunExtendIntToF32x4RevecTest(format, sign, convert_opcode,             \
                                     convert_sign, param_type, extract_type,   \
                                     convert_type)                             \
  TEST_F(RunWasmSimdTest,                                                      \
         RunWasmTurbofan_Extend##format##sign##ConvertF32x8##convert_sign) {   \
    EXPERIMENTAL_FLAG_SCOPE(revectorize);                                      \
    if (!CpuFeatures::IsSupported(AVX) || !CpuFeatures::IsSupported(AVX2))     \
      return;                                                                  \
    WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);     \
    param_type* memory =                                                       \
        r.builder().AddMemoryElems<param_type>(48 / sizeof(param_type));       \
    uint8_t param1 = 0;                                                        \
    uint8_t param2 = 1;                                                        \
    uint8_t input = r.AllocateLocal(kWasmS128);                                \
    uint8_t output1 = r.AllocateLocal(kWasmS128);                              \
    uint8_t output2 = r.AllocateLocal(kWasmS128);                              \
    constexpr uint8_t offset = 16;                                             \
    {                                                                          \
      TSSimd256VerifyScope ts_scope(                                           \
          r.zone(), TSSimd256VerifyScope::VerifyHaveOpWithKind<                \
                        compiler::turboshaft::Simd256UnaryOp,                  \
                        compiler::turboshaft::Simd256UnaryOp::Kind::           \
                            kF32x8##convert_sign##ConvertI32x8>);              \
      r.Build(                                                                 \
          {WASM_LOCAL_SET(input, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1))),  \
           WASM_LOCAL_SET(                                                     \
               output1,                                                        \
               WASM_SIMD_F32x4_SPLAT(WASM_UNOP(                                \
                   convert_opcode, WASM_SIMD_##format##_EXTRACT_LANE##sign(    \
                                       0, WASM_LOCAL_GET(input))))),           \
           WASM_LOCAL_SET(                                                     \
               output1, WASM_SIMD_F32x4_REPLACE_LANE(                          \
                            1, WASM_LOCAL_GET(output1),                        \
                            WASM_UNOP(convert_opcode,                          \
                                      WASM_SIMD_##format##_EXTRACT_LANE##sign( \
                                          1, WASM_LOCAL_GET(input))))),        \
           WASM_LOCAL_SET(                                                     \
               output1, WASM_SIMD_F32x4_REPLACE_LANE(                          \
                            2, WASM_LOCAL_GET(output1),                        \
                            WASM_UNOP(convert_opcode,                          \
                                      WASM_SIMD_##format##_EXTRACT_LANE##sign( \
                                          2, WASM_LOCAL_GET(input))))),        \
           WASM_LOCAL_SET(                                                     \
               output1, WASM_SIMD_F32x4_REPLACE_LANE(                          \
                            3, WASM_LOCAL_GET(output1),                        \
                            WASM_UNOP(convert_opcode,                          \
                                      WASM_SIMD_##format##_EXTRACT_LANE##sign( \
                                          3, WASM_LOCAL_GET(input))))),        \
           WASM_LOCAL_SET(                                                     \
               output2,                                                        \
               WASM_SIMD_F32x4_SPLAT(WASM_UNOP(                                \
                   convert_opcode, WASM_SIMD_##format##_EXTRACT_LANE##sign(    \
                                       4, WASM_LOCAL_GET(input))))),           \
           WASM_LOCAL_SET(                                                     \
               output2, WASM_SIMD_F32x4_REPLACE_LANE(                          \
                            1, WASM_LOCAL_GET(output2),                        \
                            WASM_UNOP(convert_opcode,                          \
                                      WASM_SIMD_##format##_EXTRACT_LANE##sign( \
                                          5, WASM_LOCAL_GET(input))))),        \
           WASM_LOCAL_SET(                                                     \
               output2, WASM_SIMD_F32x4_REPLACE_LANE(                          \
                            2, WASM_LOCAL_GET(output2),                        \
                            WASM_UNOP(convert_opcode,                          \
                                      WASM_SIMD_##format##_EXTRACT_LANE##sign( \
                                          6, WASM_LOCAL_GET(input))))),        \
           WASM_LOCAL_SET(                                                     \
               output2, WASM_SIMD_F32x4_REPLACE_LANE(                          \
                            3, WASM_LOCAL_GET(output2),                        \
                            WASM_UNOP(convert_opcode,                          \
                                      WASM_SIMD_##format##_EXTRACT_LANE##sign( \
                                          7, WASM_LOCAL_GET(input))))),        \
           WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param2),                         \
                               WASM_LOCAL_GET(output1)),                       \
           WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param2),          \
                                      WASM_LOCAL_GET(output2)),                \
           WASM_ONE});                                                         \
    }                                                                          \
                                                                               \
    constexpr uint32_t lanes = kSimd128Size / sizeof(param_type);              \
    auto values = compiler::ValueHelper::GetVector<param_type>();              \
    float* output = reinterpret_cast<float*>(memory + lanes);                  \
    for (uint32_t i = 0; i + lanes <= values.size(); i++) {                    \
      for (uint32_t j = 0; j < lanes; j++) {                                   \
        r.builder().WriteMemory(&memory[j], values[i + j]);                    \
      }                                                                        \
      r.Call(0, 16);                                                           \
                                                                               \
      /* Only lane0 to lane7 are processed*/                                   \
      for (uint32_t j = 0; j < 7; j++) {                                       \
        float expected = static_cast<float>(static_cast<convert_type>(         \
            static_cast<extract_type>(values[i + j])));                        \
        CHECK_EQ(output[j], expected);                                         \
      }                                                                        \
    }                                                                          \
  }

// clang-format off
RunExtendIntToF32x4RevecTest(I8x16, _U, kExprF32UConvertI32, U, uint8_t,
                           uint32_t, uint32_t)

RunExtendIntToF32x4RevecTest(I8x16, _U, kExprF32SConvertI32, S, uint8_t,
                           uint32_t, int32_t)

RunExtendIntToF32x4RevecTest(I8x16, , kExprF32UConvertI32, U, int8_t,
                           int32_t, uint32_t)

RunExtendIntToF32x4RevecTest(I8x16, , kExprF32SConvertI32, S, int8_t,
                           int32_t, int32_t)

RunExtendIntToF32x4RevecTest(I16x8, _U, kExprF32UConvertI32, U, uint16_t,
                           uint32_t, uint32_t)

RunExtendIntToF32x4RevecTest(I16x8, _U, kExprF32SConvertI32, S, uint16_t,
                           uint32_t, int32_t)

RunExtendIntToF32x4RevecTest(I16x8, , kExprF32UConvertI32, U, int16_t,
                           int32_t, uint32_t)

RunExtendIntToF32x4RevecTest(I16x8, , kExprF32SConvertI32, S, int16_t,
                           int32_t, int32_t)

#undef RunExtendIntToF32x4RevecTest

// ExtendIntToF32x4Revec try to match the following pattern:
// load 128-bit from memory into a, extract 8 continuous i8/i16 lanes(i to
// i+7) from a and sign extended or zero (unsigned) extended each lane to
// i32, then signed/unsigned covert each i32 to f32,  and finally combine
// f32 into two f32x4 vectors.
//
// Pseudo code snippet:
// v128 a = load(mem);
//
// Extract 8 continuous i8/i16 lanes from a, sign/unsign extend each lane to
// i32.
// int32_t b = extract_lane(a, i);
// int32_t c = extract_lane(a, i+1);
// int32_t d = extract_lane(a, i+2);
// int32_t e = extract_lane(a, i+3);
//
// int32_t f = extract_lane(a, i+4);
// int32_t g = extract_lane(a, i+5);
// int32_t h = extract_lane(a, i+6);
// int32_t k = extract_lane(a, i+7);
//
// Sign/unsign covert i32 to f32.
// float m = f32.convert_i32(b);
// float n = f32.convert_i32(c);
// float p = f32.convert_i32(d);
// float q = f32.convert_i32(e);
//
// float r = f32.convert_i32(f);
// float s = f32.convert_i32(g);
// float t = f32.convert_i32(h);
// float u = f32.convert_i32(k);
//
// Combine four scalar f32 into f32x4
// f32x4 v0 = f32x4.splat(m);
// v1 = f32x4.replace_lane(v0, 1, n);
// v2 = f32x4.replace_lane(v1, 2, p);
// v3 = f32x4.replace_lane(v2, 3, q);
//
// f32x4 w0 = f32x4.splat(r);
// w1 = f32x4.replace_lane(w0, 1, s);
// w2 = f32x4.replace_lane(w1, 2, t);
// w3 = f32x4.replace_lane(w2, 3, u);

// All the conditions need to be met.
// ExtendIntToF32x4RevecExpectedFail1 to ExtendIntToF32x4RevecExpectedFail11
// are the cases where the conditions are not met.

// Data type is f64x2, not f32x4.
TEST_F(RunWasmSimdTest, RunWasmTurbofan_ExtendIntToF32x4RevecExpectedFail1) {
  WasmRunner<int32_t> r(TestExecutionTier::kTurbofan);
  int64_t* memory = r.builder().AddMemoryElems<int64_t>(4);
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);

  constexpr int32_t offset = 16;
  {
    TSSimd256VerifyScope ts_scope(
        r.zone(),
        TSSimd256VerifyScope::VerifyHaveOpWithKind<
            compiler::turboshaft::Simd256UnaryOp,
            compiler::turboshaft::Simd256UnaryOp::Kind::kF32x8SConvertI32x8>,
        ExpectedResult::kFail);
    r.Build(
        {WASM_LOCAL_SET(temp1, WASM_SIMD_I64x2_SPLAT(WASM_I64V(0))),
         WASM_LOCAL_SET(temp1, WASM_SIMD_I64x2_REPLACE_LANE(
                                   1, WASM_LOCAL_GET(temp1), WASM_I64V(1))),
         WASM_LOCAL_SET(temp2, WASM_SIMD_I64x2_SPLAT(WASM_I64V(2))),
         WASM_LOCAL_SET(temp2, WASM_SIMD_I64x2_REPLACE_LANE(
                                   1, WASM_LOCAL_GET(temp2), WASM_I64V(3))),
         WASM_SIMD_STORE_MEM(WASM_ZERO, WASM_LOCAL_GET(temp1)),
         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_ZERO, WASM_LOCAL_GET(temp2)),
         WASM_ONE});
  }

  r.Call();
  for (int i = 0; i < 4; ++i) {
    CHECK_EQ(i, r.builder().ReadMemory(&memory[i]));
  }
}

// clang-format on
// Convert i32 constant to f32, not extracted from v128.
TEST_F(RunWasmSimdTest, RunWasmTurbofan_ExtendIntToF32x4RevecExpectedFail2) {
  WasmRunner<int32_t> r(TestExecutionTier::kTurbofan);
  float* memory = r.builder().AddMemoryElems<float>(8);
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);

  constexpr int32_t offset = 16;
  {
    TSSimd256VerifyScope ts_scope(
        r.zone(),
        TSSimd256VerifyScope::VerifyHaveOpWithKind<
            compiler::turboshaft::Simd256UnaryOp,
            compiler::turboshaft::Simd256UnaryOp::Kind::kF32x8SConvertI32x8>,
        ExpectedResult::kFail);
    r.Build(
        {WASM_LOCAL_SET(temp1, WASM_SIMD_F32x4_SPLAT(WASM_F32(0.0f))),
         WASM_LOCAL_SET(temp1, WASM_SIMD_F32x4_REPLACE_LANE(
                                   1, WASM_LOCAL_GET(temp1),
                                   WASM_F32_SCONVERT_I32(WASM_I32V(1)))),
         WASM_LOCAL_SET(temp2, WASM_SIMD_F32x4_SPLAT(WASM_F32(2.0f))),
         WASM_LOCAL_SET(temp2, WASM_SIMD_F32x4_REPLACE_LANE(
                                   1, WASM_LOCAL_GET(temp2),
                                   WASM_F32_SCONVERT_I32(WASM_I32V(3)))),

         WASM_SIMD_STORE_MEM(WASM_ZERO, WASM_LOCAL_GET(temp1)),
         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_ZERO, WASM_LOCAL_GET(temp2)),
         WASM_ONE});
  }

  r.Call();
  for (int i = 0; i < 4; ++i) {
    float expected1 = (i == 1 ? 1.0f : 0.0f);
    float expected2 = (i == 1 ? 3.0f : 2.0f);
    CHECK_EQ(expected1, r.builder().ReadMemory(&memory[i]));
    CHECK_EQ(expected2, r.builder().ReadMemory(&memory[i + 4]));
  }
}

// v0/w0 is constructed from a directly, extract_lane is not used.
// v0 = f32x4.convert_i32x4_s(i32x4.extend_low_i16x8_s(a));
// w0 = f32x4.convert_i32x4_s(i32x4.extend_high_i16x8_s(a));
TEST_F(RunWasmSimdTest, RunWasmTurbofan_ExtendIntToF32x4RevecExpectedFail3) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX) || !CpuFeatures::IsSupported(AVX2)) return;

  WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  int16_t* memory = r.builder().AddMemoryElems<int16_t>(48 / sizeof(int16_t));

  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t input = r.AllocateLocal(kWasmS128);
  uint8_t output1 = r.AllocateLocal(kWasmS128);
  uint8_t output2 = r.AllocateLocal(kWasmS128);
  constexpr uint8_t offset = 16;
  {
    TSSimd256VerifyScope ts_scope(
        r.zone(),
        TSSimd256VerifyScope::VerifyHaveOpWithKind<
            compiler::turboshaft::Simd256UnaryOp,
            compiler::turboshaft::Simd256UnaryOp::Kind::kF32x8SConvertI32x8>,
        ExpectedResult::kFail);
    r.Build(
        {WASM_LOCAL_SET(input, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1))),
         WASM_LOCAL_SET(
             output1, WASM_SIMD_UNOP(kExprF32x4SConvertI32x4,
                                     WASM_SIMD_UNOP(kExprI32x4SConvertI16x8Low,
                                                    WASM_LOCAL_GET(input)))),
         WASM_LOCAL_SET(output1, WASM_SIMD_F32x4_REPLACE_LANE(
                                     1, WASM_LOCAL_GET(output1),
                                     WASM_UNOP(kExprF32SConvertI32,
                                               WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   1, WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(output1, WASM_SIMD_F32x4_REPLACE_LANE(
                                     2, WASM_LOCAL_GET(output1),
                                     WASM_UNOP(kExprF32SConvertI32,
                                               WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   2, WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(output1, WASM_SIMD_F32x4_REPLACE_LANE(
                                     3, WASM_LOCAL_GET(output1),
                                     WASM_UNOP(kExprF32SConvertI32,
                                               WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   3, WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(
             output2, WASM_SIMD_UNOP(kExprF32x4SConvertI32x4,
                                     WASM_SIMD_UNOP(kExprI32x4SConvertI16x8High,
                                                    WASM_LOCAL_GET(input)))),
         WASM_LOCAL_SET(output2, WASM_SIMD_F32x4_REPLACE_LANE(
                                     1, WASM_LOCAL_GET(output2),
                                     WASM_UNOP(kExprF32SConvertI32,
                                               WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   5, WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(output2, WASM_SIMD_F32x4_REPLACE_LANE(
                                     2, WASM_LOCAL_GET(output2),
                                     WASM_UNOP(kExprF32SConvertI32,
                                               WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   6, WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(output2, WASM_SIMD_F32x4_REPLACE_LANE(
                                     3, WASM_LOCAL_GET(output2),
                                     WASM_UNOP(kExprF32SConvertI32,
                                               WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   7, WASM_LOCAL_GET(input))))),
         WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param2), WASM_LOCAL_GET(output1)),
         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param2),
                                    WASM_LOCAL_GET(output2)),
         WASM_ONE});
  }
  constexpr uint32_t lanes = kSimd128Size / sizeof(int16_t);
  auto values = compiler::ValueHelper::GetVector<int16_t>();
  float* output = reinterpret_cast<float*>(memory + lanes);
  for (uint32_t i = 0; i + lanes <= values.size(); i++) {
    for (uint32_t j = 0; j < lanes; j++) {
      r.builder().WriteMemory(&memory[j], values[i + j]);
    }
    r.Call(0, 16);

    // Only lane0 to lane7 are processed.
    for (uint32_t j = 0; j < 7; j++) {
      float expected = static_cast<float>(static_cast<int32_t>(values[i + j]));
      CHECK_EQ(output[j], expected);
    }
  }
}

// Extend a to i32x4 vector directly, not extracting i16 scalar from a and
// convert to f32.
// v0 = f32x4.splat(
//        f32x4.extract_lane(f32x4.convert_i32x4_s(i32x4.extend_low_i16x8_s(a)),0));
// w0 = f32x4.splat(
//        f32x4.extract_lane(f32x4.convert_i32x4_s(i32x4.extend_high_i16x8_s(a)),0));
TEST_F(RunWasmSimdTest, RunWasmTurbofan_ExtendIntToF32x4RevecExpectedFail4) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX) || !CpuFeatures::IsSupported(AVX2)) return;

  WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  int16_t* memory = r.builder().AddMemoryElems<int16_t>(48 / sizeof(int16_t));

  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t input = r.AllocateLocal(kWasmS128);
  uint8_t output1 = r.AllocateLocal(kWasmS128);
  uint8_t output2 = r.AllocateLocal(kWasmS128);
  constexpr uint8_t offset = 16;
  {
    TSSimd256VerifyScope ts_scope(
        r.zone(),
        TSSimd256VerifyScope::VerifyHaveOpWithKind<
            compiler::turboshaft::Simd256UnaryOp,
            compiler::turboshaft::Simd256UnaryOp::Kind::kF32x8SConvertI32x8>,
        ExpectedResult::kFail);
    r.Build(
        {WASM_LOCAL_SET(input, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1))),
         WASM_LOCAL_SET(
             output1,
             WASM_SIMD_F32x4_SPLAT(WASM_SIMD_F32x4_EXTRACT_LANE(
                 0, WASM_SIMD_UNOP(kExprF32x4SConvertI32x4,
                                   WASM_SIMD_UNOP(kExprI32x4SConvertI16x8Low,
                                                  WASM_LOCAL_GET(input)))))),
         WASM_LOCAL_SET(output1, WASM_SIMD_F32x4_REPLACE_LANE(
                                     1, WASM_LOCAL_GET(output1),
                                     WASM_UNOP(kExprF32SConvertI32,
                                               WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   1, WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(output1, WASM_SIMD_F32x4_REPLACE_LANE(
                                     2, WASM_LOCAL_GET(output1),
                                     WASM_UNOP(kExprF32SConvertI32,
                                               WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   2, WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(output1, WASM_SIMD_F32x4_REPLACE_LANE(
                                     3, WASM_LOCAL_GET(output1),
                                     WASM_UNOP(kExprF32SConvertI32,
                                               WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   3, WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(
             output2,
             WASM_SIMD_F32x4_SPLAT(WASM_SIMD_F32x4_EXTRACT_LANE(
                 0, WASM_SIMD_UNOP(kExprF32x4SConvertI32x4,
                                   WASM_SIMD_UNOP(kExprI32x4SConvertI16x8High,
                                                  WASM_LOCAL_GET(input)))))),
         WASM_LOCAL_SET(output2, WASM_SIMD_F32x4_REPLACE_LANE(
                                     1, WASM_LOCAL_GET(output2),
                                     WASM_UNOP(kExprF32SConvertI32,
                                               WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   5, WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(output2, WASM_SIMD_F32x4_REPLACE_LANE(
                                     2, WASM_LOCAL_GET(output2),
                                     WASM_UNOP(kExprF32SConvertI32,
                                               WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   6, WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(output2, WASM_SIMD_F32x4_REPLACE_LANE(
                                     3, WASM_LOCAL_GET(output2),
                                     WASM_UNOP(kExprF32SConvertI32,
                                               WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   7, WASM_LOCAL_GET(input))))),
         WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param2), WASM_LOCAL_GET(output1)),
         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param2),
                                    WASM_LOCAL_GET(output2)),
         WASM_ONE});
  }
  constexpr uint32_t lanes = kSimd128Size / sizeof(int16_t);
  auto values = compiler::ValueHelper::GetVector<int16_t>();
  float* output = reinterpret_cast<float*>(memory + lanes);
  for (uint32_t i = 0; i + lanes <= values.size(); i++) {
    for (uint32_t j = 0; j < lanes; j++) {
      r.builder().WriteMemory(&memory[j], values[i + j]);
    }
    r.Call(0, 16);

    // Only lane0 to lane7 are processed.
    for (uint32_t j = 0; j < 7; j++) {
      float expected = static_cast<float>(static_cast<int32_t>(values[i + j]));
      CHECK_EQ(output[j], expected);
    }
  }
}

// A additional load is used to construct v0/w0, a is not used.
// v0 = f32x4.splat(f32.convert_i32_s(I32LoadMem16S(mem)));
// w0 = f32x4.splat(f32.convert_i32_s(I32LoadMem16S(mem+8)));
TEST_F(RunWasmSimdTest, RunWasmTurbofan_ExtendIntToF32x4RevecExpectedFail5) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX) || !CpuFeatures::IsSupported(AVX2)) return;

  WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  int16_t* memory = r.builder().AddMemoryElems<int16_t>(48 / sizeof(int16_t));

  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t input = r.AllocateLocal(kWasmS128);
  uint8_t output1 = r.AllocateLocal(kWasmS128);
  uint8_t output2 = r.AllocateLocal(kWasmS128);
  constexpr uint8_t offset = 16;
  {
    TSSimd256VerifyScope ts_scope(
        r.zone(),
        TSSimd256VerifyScope::VerifyHaveOpWithKind<
            compiler::turboshaft::Simd256UnaryOp,
            compiler::turboshaft::Simd256UnaryOp::Kind::kF32x8SConvertI32x8>,
        ExpectedResult::kFail);
    r.Build(
        {WASM_LOCAL_SET(input, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1))),
         WASM_LOCAL_SET(output1, WASM_SIMD_F32x4_SPLAT(WASM_UNOP(
                                     kExprF32SConvertI32,
                                     WASM_LOAD_MEM(MachineType::Int16(),
                                                   WASM_LOCAL_GET(param1))))),
         WASM_LOCAL_SET(output1, WASM_SIMD_F32x4_REPLACE_LANE(
                                     1, WASM_LOCAL_GET(output1),
                                     WASM_UNOP(kExprF32SConvertI32,
                                               WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   1, WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(output1, WASM_SIMD_F32x4_REPLACE_LANE(
                                     2, WASM_LOCAL_GET(output1),
                                     WASM_UNOP(kExprF32SConvertI32,
                                               WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   2, WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(output1, WASM_SIMD_F32x4_REPLACE_LANE(
                                     3, WASM_LOCAL_GET(output1),
                                     WASM_UNOP(kExprF32SConvertI32,
                                               WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   3, WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(output2,
                        WASM_SIMD_F32x4_SPLAT(WASM_UNOP(
                            kExprF32SConvertI32,
                            WASM_LOAD_MEM_OFFSET(MachineType::Int16(), 8,
                                                 WASM_LOCAL_GET(param1))))),
         WASM_LOCAL_SET(output2, WASM_SIMD_F32x4_REPLACE_LANE(
                                     1, WASM_LOCAL_GET(output2),
                                     WASM_UNOP(kExprF32SConvertI32,
                                               WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   5, WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(output2, WASM_SIMD_F32x4_REPLACE_LANE(
                                     2, WASM_LOCAL_GET(output2),
                                     WASM_UNOP(kExprF32SConvertI32,
                                               WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   6, WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(output2, WASM_SIMD_F32x4_REPLACE_LANE(
                                     3, WASM_LOCAL_GET(output2),
                                     WASM_UNOP(kExprF32SConvertI32,
                                               WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   7, WASM_LOCAL_GET(input))))),
         WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param2), WASM_LOCAL_GET(output1)),
         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param2),
                                    WASM_LOCAL_GET(output2)),
         WASM_ONE});
  }
  constexpr uint32_t lanes = kSimd128Size / sizeof(int16_t);
  auto values = compiler::ValueHelper::GetVector<int16_t>();
  float* output = reinterpret_cast<float*>(memory + lanes);
  for (uint32_t i = 0; i + lanes <= values.size(); i++) {
    for (uint32_t j = 0; j < lanes; j++) {
      r.builder().WriteMemory(&memory[j], values[i + j]);
    }
    r.Call(0, 16);

    // Only lane0 to lane7 are processed.
    for (uint32_t j = 0; j < 7; j++) {
      float expected = static_cast<float>(static_cast<int32_t>(values[i + j]));
      CHECK_EQ(output[j], expected);
    }
  }
}

// Mixed use of sign and unsign covert i32 to f32:
// Unsign convert is used in lane 0 2 4 6 of a.
// Sign convert is used in lane 1 3 5 7 of a.
TEST_F(RunWasmSimdTest, RunWasmTurbofan_ExtendIntToF32x4RevecExpectedFail6) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX) || !CpuFeatures::IsSupported(AVX2)) return;

  WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  int16_t* memory = r.builder().AddMemoryElems<int16_t>(48 / sizeof(int16_t));

  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t input = r.AllocateLocal(kWasmS128);
  uint8_t output1 = r.AllocateLocal(kWasmS128);
  uint8_t output2 = r.AllocateLocal(kWasmS128);
  constexpr uint8_t offset = 16;
  {
    TSSimd256VerifyScope ts_scope(
        r.zone(),
        TSSimd256VerifyScope::VerifyHaveOpWithKind<
            compiler::turboshaft::Simd256UnaryOp,
            compiler::turboshaft::Simd256UnaryOp::Kind::kF32x8SConvertI32x8>,
        ExpectedResult::kFail);
    r.Build(
        {WASM_LOCAL_SET(input, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1))),
         WASM_LOCAL_SET(
             output1, WASM_SIMD_F32x4_SPLAT(WASM_UNOP(
                          kExprF32UConvertI32, WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   0, WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(output1, WASM_SIMD_F32x4_REPLACE_LANE(
                                     1, WASM_LOCAL_GET(output1),
                                     WASM_UNOP(kExprF32SConvertI32,
                                               WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   1, WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(output1, WASM_SIMD_F32x4_REPLACE_LANE(
                                     2, WASM_LOCAL_GET(output1),
                                     WASM_UNOP(kExprF32UConvertI32,
                                               WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   2, WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(output1, WASM_SIMD_F32x4_REPLACE_LANE(
                                     3, WASM_LOCAL_GET(output1),
                                     WASM_UNOP(kExprF32SConvertI32,
                                               WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   3, WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(
             output2, WASM_SIMD_F32x4_SPLAT(WASM_UNOP(
                          kExprF32UConvertI32, WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   4, WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(output2, WASM_SIMD_F32x4_REPLACE_LANE(
                                     1, WASM_LOCAL_GET(output2),
                                     WASM_UNOP(kExprF32SConvertI32,
                                               WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   5, WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(output2, WASM_SIMD_F32x4_REPLACE_LANE(
                                     2, WASM_LOCAL_GET(output2),
                                     WASM_UNOP(kExprF32UConvertI32,
                                               WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   6, WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(output2, WASM_SIMD_F32x4_REPLACE_LANE(
                                     3, WASM_LOCAL_GET(output2),
                                     WASM_UNOP(kExprF32SConvertI32,
                                               WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   7, WASM_LOCAL_GET(input))))),
         WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param2), WASM_LOCAL_GET(output1)),
         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param2),
                                    WASM_LOCAL_GET(output2)),
         WASM_ONE});
  }
  constexpr uint32_t lanes = kSimd128Size / sizeof(int16_t);
  auto values = compiler::ValueHelper::GetVector<int16_t>();
  float* output = reinterpret_cast<float*>(memory + lanes);
  for (uint32_t i = 0; i + lanes <= values.size(); i++) {
    for (uint32_t j = 0; j < lanes; j++) {
      r.builder().WriteMemory(&memory[j], values[i + j]);
    }
    r.Call(0, 16);

    float expected;
    // Only lane0 to lane7 are processed.
    for (uint32_t j = 0; j < 7; j++) {
      if ((j & 1) == 0) {
        expected = static_cast<float>(
            static_cast<uint32_t>(static_cast<int32_t>(values[i + j])));
      } else {
        expected = static_cast<float>(static_cast<int32_t>(values[i + j]));
      }
      CHECK_EQ(output[j], expected);
    }
  }
}

// Mixed use of sign and unsign covert i32 to f32:
// Unsign convert is used in lane 0 1 2 3 of a.
// Sign convert is used in lane 4 5 6 7 of a.
TEST_F(RunWasmSimdTest, RunWasmTurbofan_ExtendIntToF32x4RevecExpectedFail7) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX) || !CpuFeatures::IsSupported(AVX2)) return;

  WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  int16_t* memory = r.builder().AddMemoryElems<int16_t>(48 / sizeof(int16_t));

  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t input = r.AllocateLocal(kWasmS128);
  uint8_t output1 = r.AllocateLocal(kWasmS128);
  uint8_t output2 = r.AllocateLocal(kWasmS128);
  constexpr uint8_t offset = 16;
  {
    TSSimd256VerifyScope ts_scope(
        r.zone(),
        TSSimd256VerifyScope::VerifyHaveOpWithKind<
            compiler::turboshaft::Simd256UnaryOp,
            compiler::turboshaft::Simd256UnaryOp::Kind::kF32x8SConvertI32x8>,
        ExpectedResult::kFail);
    r.Build(
        {WASM_LOCAL_SET(input, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1))),
         WASM_LOCAL_SET(
             output1, WASM_SIMD_F32x4_SPLAT(WASM_UNOP(
                          kExprF32UConvertI32, WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   0, WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(output1, WASM_SIMD_F32x4_REPLACE_LANE(
                                     1, WASM_LOCAL_GET(output1),
                                     WASM_UNOP(kExprF32UConvertI32,
                                               WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   1, WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(output1, WASM_SIMD_F32x4_REPLACE_LANE(
                                     2, WASM_LOCAL_GET(output1),
                                     WASM_UNOP(kExprF32UConvertI32,
                                               WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   2, WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(output1, WASM_SIMD_F32x4_REPLACE_LANE(
                                     3, WASM_LOCAL_GET(output1),
                                     WASM_UNOP(kExprF32UConvertI32,
                                               WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   3, WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(
             output2, WASM_SIMD_F32x4_SPLAT(WASM_UNOP(
                          kExprF32SConvertI32, WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   4, WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(output2, WASM_SIMD_F32x4_REPLACE_LANE(
                                     1, WASM_LOCAL_GET(output2),
                                     WASM_UNOP(kExprF32SConvertI32,
                                               WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   5, WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(output2, WASM_SIMD_F32x4_REPLACE_LANE(
                                     2, WASM_LOCAL_GET(output2),
                                     WASM_UNOP(kExprF32SConvertI32,
                                               WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   6, WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(output2, WASM_SIMD_F32x4_REPLACE_LANE(
                                     3, WASM_LOCAL_GET(output2),
                                     WASM_UNOP(kExprF32SConvertI32,
                                               WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   7, WASM_LOCAL_GET(input))))),
         WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param2), WASM_LOCAL_GET(output1)),
         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param2),
                                    WASM_LOCAL_GET(output2)),
         WASM_ONE});
  }
  constexpr uint32_t lanes = kSimd128Size / sizeof(int16_t);
  auto values = compiler::ValueHelper::GetVector<int16_t>();
  float* output = reinterpret_cast<float*>(memory + lanes);
  for (uint32_t i = 0; i + lanes <= values.size(); i++) {
    for (uint32_t j = 0; j < lanes; j++) {
      r.builder().WriteMemory(&memory[j], values[i + j]);
    }
    r.Call(0, 16);

    float expected;
    // Only lane0 to lane7 are processed.
    for (uint32_t j = 0; j < 7; j++) {
      if (j < 4) {
        expected = static_cast<float>(
            static_cast<uint32_t>(static_cast<int32_t>(values[i + j])));
      } else {
        expected = static_cast<float>(static_cast<int32_t>(values[i + j]));
      }
      CHECK_EQ(output[j], expected);
    }
  }
}

// Mixed use of sign and unsign extract_lane:
// Unsign extract_lane is used in lane 0 2 4 6 of a.
// Sign extract_lane is used in lane 1 3 5 7 of a.
TEST_F(RunWasmSimdTest, RunWasmTurbofan_ExtendIntToF32x4RevecExpectedFail8) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX) || !CpuFeatures::IsSupported(AVX2)) return;

  WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  int16_t* memory = r.builder().AddMemoryElems<int16_t>(48 / sizeof(int16_t));

  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t input = r.AllocateLocal(kWasmS128);
  uint8_t output1 = r.AllocateLocal(kWasmS128);
  uint8_t output2 = r.AllocateLocal(kWasmS128);
  constexpr uint8_t offset = 16;
  {
    TSSimd256VerifyScope ts_scope(
        r.zone(),
        TSSimd256VerifyScope::VerifyHaveOpWithKind<
            compiler::turboshaft::Simd256UnaryOp,
            compiler::turboshaft::Simd256UnaryOp::Kind::kF32x8SConvertI32x8>,
        ExpectedResult::kFail);
    r.Build(
        {WASM_LOCAL_SET(input, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1))),
         WASM_LOCAL_SET(
             output1, WASM_SIMD_F32x4_SPLAT(WASM_UNOP(
                          kExprF32SConvertI32, WASM_SIMD_I16x8_EXTRACT_LANE_U(
                                                   0, WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(output1, WASM_SIMD_F32x4_REPLACE_LANE(
                                     1, WASM_LOCAL_GET(output1),
                                     WASM_UNOP(kExprF32SConvertI32,
                                               WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   1, WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(output1, WASM_SIMD_F32x4_REPLACE_LANE(
                                     2, WASM_LOCAL_GET(output1),
                                     WASM_UNOP(kExprF32SConvertI32,
                                               WASM_SIMD_I16x8_EXTRACT_LANE_U(
                                                   2, WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(output1, WASM_SIMD_F32x4_REPLACE_LANE(
                                     3, WASM_LOCAL_GET(output1),
                                     WASM_UNOP(kExprF32SConvertI32,
                                               WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   3, WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(
             output2, WASM_SIMD_F32x4_SPLAT(WASM_UNOP(
                          kExprF32SConvertI32, WASM_SIMD_I16x8_EXTRACT_LANE_U(
                                                   4, WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(output2, WASM_SIMD_F32x4_REPLACE_LANE(
                                     1, WASM_LOCAL_GET(output2),
                                     WASM_UNOP(kExprF32SConvertI32,
                                               WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   5, WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(output2, WASM_SIMD_F32x4_REPLACE_LANE(
                                     2, WASM_LOCAL_GET(output2),
                                     WASM_UNOP(kExprF32SConvertI32,
                                               WASM_SIMD_I16x8_EXTRACT_LANE_U(
                                                   6, WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(output2, WASM_SIMD_F32x4_REPLACE_LANE(
                                     3, WASM_LOCAL_GET(output2),
                                     WASM_UNOP(kExprF32SConvertI32,
                                               WASM_SIMD_I16x8_EXTRACT_LANE(
                                                   7, WASM_LOCAL_GET(input))))),
         WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param2), WASM_LOCAL_GET(output1)),
         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param2),
                                    WASM_LOCAL_GET(output2)),
         WASM_ONE});
  }
  constexpr uint32_t lanes = kSimd128Size / sizeof(int16_t);
  auto values = compiler::ValueHelper::GetVector<int16_t>();
  float* output = reinterpret_cast<float*>(memory + lanes);
  for (uint32_t i = 0; i + lanes <= values.size(); i++) {
    for (uint32_t j = 0; j < lanes; j++) {
      r.builder().WriteMemory(&memory[j], values[i + j]);
    }
    r.Call(0, 16);

    float expected;
    // Only lane0 to lane7 are processed.
    for (uint32_t j = 0; j < 7; j++) {
      if ((j & 1) == 0) {
        expected = static_cast<float>(
            static_cast<int32_t>(static_cast<uint16_t>(values[i + j])));
      } else {
        expected = static_cast<float>(static_cast<int32_t>(values[i + j]));
      }
      CHECK_EQ(output[j], expected);
    }
  }
}

// Two different inputs are used:
// a0 = S128Load64Zero(mem);
// a1 = S128Load64Zero(mem+8);
TEST_F(RunWasmSimdTest, RunWasmTurbofan_ExtendIntToF32x4RevecExpectedFail9) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX) || !CpuFeatures::IsSupported(AVX2)) return;

  WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  int16_t* memory = r.builder().AddMemoryElems<int16_t>(48 / sizeof(int16_t));

  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t input1 = r.AllocateLocal(kWasmS128);
  uint8_t input2 = r.AllocateLocal(kWasmS128);
  uint8_t output1 = r.AllocateLocal(kWasmS128);
  uint8_t output2 = r.AllocateLocal(kWasmS128);
  constexpr uint8_t offset = 16;
  {
    TSSimd256VerifyScope ts_scope(
        r.zone(),
        TSSimd256VerifyScope::VerifyHaveOpWithKind<
            compiler::turboshaft::Simd256UnaryOp,
            compiler::turboshaft::Simd256UnaryOp::Kind::kF32x8SConvertI32x8>,
        ExpectedResult::kFail);
    r.Build(
        {WASM_LOCAL_SET(input1, WASM_SIMD_LOAD_OP(kExprS128Load64Zero,
                                                  WASM_LOCAL_GET(param1))),
         WASM_LOCAL_SET(input2,
                        WASM_SIMD_LOAD_OP_OFFSET(kExprS128Load64Zero,
                                                 WASM_LOCAL_GET(param1), 8)),

         WASM_LOCAL_SET(output1, WASM_SIMD_F32x4_SPLAT(WASM_UNOP(
                                     kExprF32SConvertI32,
                                     WASM_SIMD_I16x8_EXTRACT_LANE(
                                         0, WASM_LOCAL_GET(input1))))),
         WASM_LOCAL_SET(output1,
                        WASM_SIMD_F32x4_REPLACE_LANE(
                            1, WASM_LOCAL_GET(output1),
                            WASM_UNOP(kExprF32SConvertI32,
                                      WASM_SIMD_I16x8_EXTRACT_LANE(
                                          0, WASM_LOCAL_GET(input2))))),
         WASM_LOCAL_SET(output1,
                        WASM_SIMD_F32x4_REPLACE_LANE(
                            2, WASM_LOCAL_GET(output1),
                            WASM_UNOP(kExprF32SConvertI32,
                                      WASM_SIMD_I16x8_EXTRACT_LANE(
                                          1, WASM_LOCAL_GET(input1))))),
         WASM_LOCAL_SET(output1,
                        WASM_SIMD_F32x4_REPLACE_LANE(
                            3, WASM_LOCAL_GET(output1),
                            WASM_UNOP(kExprF32SConvertI32,
                                      WASM_SIMD_I16x8_EXTRACT_LANE(
                                          1, WASM_LOCAL_GET(input2))))),
         WASM_LOCAL_SET(output2, WASM_SIMD_F32x4_SPLAT(WASM_UNOP(
                                     kExprF32SConvertI32,
                                     WASM_SIMD_I16x8_EXTRACT_LANE(
                                         2, WASM_LOCAL_GET(input1))))),
         WASM_LOCAL_SET(output2,
                        WASM_SIMD_F32x4_REPLACE_LANE(
                            1, WASM_LOCAL_GET(output2),
                            WASM_UNOP(kExprF32SConvertI32,
                                      WASM_SIMD_I16x8_EXTRACT_LANE(
                                          2, WASM_LOCAL_GET(input2))))),
         WASM_LOCAL_SET(output2,
                        WASM_SIMD_F32x4_REPLACE_LANE(
                            2, WASM_LOCAL_GET(output2),
                            WASM_UNOP(kExprF32SConvertI32,
                                      WASM_SIMD_I16x8_EXTRACT_LANE(
                                          3, WASM_LOCAL_GET(input1))))),
         WASM_LOCAL_SET(output2,
                        WASM_SIMD_F32x4_REPLACE_LANE(
                            3, WASM_LOCAL_GET(output2),
                            WASM_UNOP(kExprF32SConvertI32,
                                      WASM_SIMD_I16x8_EXTRACT_LANE(
                                          3, WASM_LOCAL_GET(input2))))),
         WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param2), WASM_LOCAL_GET(output1)),
         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param2),
                                    WASM_LOCAL_GET(output2)),
         WASM_ONE});
  }
  constexpr uint32_t lanes = kSimd128Size / sizeof(int16_t);
  auto values = compiler::ValueHelper::GetVector<int16_t>();
  float* output = reinterpret_cast<float*>(memory + lanes);
  for (uint32_t i = 0; i + lanes <= values.size(); i++) {
    for (uint32_t j = 0; j < lanes; j++) {
      r.builder().WriteMemory(&memory[j], values[i + j]);
    }
    r.Call(0, 16);

    float expected;
    constexpr std::array<uint8_t, 8> input_to_output = {0, 4, 1, 5, 2, 6, 3, 7};
    // Only lane0 to lane7 are processed.
    for (uint32_t j = 0; j < 7; j++) {
      expected = static_cast<float>(
          static_cast<int32_t>(values[i + input_to_output[j]]));
      CHECK_EQ(output[j], expected);
    }
  }
}

// Unsign extract i8x16 lane to i32 and unsign convert i32 to float.
// Lane indices are not continuous or the minimal index is not 0/8.
TEST_F(RunWasmSimdTest, RunWasmTurbofan_ExtendIntToF32x4RevecExpectedFail10) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX) || !CpuFeatures::IsSupported(AVX2)) return;
  uint8_t* memory;
  constexpr uint32_t lanes = kSimd128Size / sizeof(uint8_t);

  auto build_fn = [&memory](WasmRunner<int32_t, int32_t, int32_t>& r,
                            const std::array<uint8_t, 8>& extract_lane_index,
                            const std::array<uint8_t, 8>& replace_lane_index,
                            ExpectedResult result) {
    memory = r.builder().AddMemoryElems<uint8_t>(48 / sizeof(uint8_t));
    uint8_t param1 = 0;
    uint8_t param2 = 1;
    uint8_t input = r.AllocateLocal(kWasmS128);
    uint8_t output1 = r.AllocateLocal(kWasmS128);
    uint8_t output2 = r.AllocateLocal(kWasmS128);
    constexpr uint8_t offset = 16;
    TSSimd256VerifyScope ts_scope(
        r.zone(),
        TSSimd256VerifyScope::VerifyHaveOpWithKind<
            compiler::turboshaft::Simd256UnaryOp,
            compiler::turboshaft::Simd256UnaryOp::Kind::kF32x8UConvertI32x8>,
        result);
    r.Build(
        {WASM_LOCAL_SET(input, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1))),
         WASM_LOCAL_SET(
             output1, WASM_SIMD_F32x4_SPLAT(WASM_UNOP(
                          kExprF32UConvertI32,
                          WASM_SIMD_I8x16_EXTRACT_LANE_U(
                              extract_lane_index[0], WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(
             output1,
             WASM_SIMD_F32x4_REPLACE_LANE(
                 replace_lane_index[1], WASM_LOCAL_GET(output1),
                 WASM_UNOP(kExprF32UConvertI32,
                           WASM_SIMD_I8x16_EXTRACT_LANE_U(
                               extract_lane_index[1], WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(
             output1,
             WASM_SIMD_F32x4_REPLACE_LANE(
                 replace_lane_index[2], WASM_LOCAL_GET(output1),
                 WASM_UNOP(kExprF32UConvertI32,
                           WASM_SIMD_I8x16_EXTRACT_LANE_U(
                               extract_lane_index[2], WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(
             output1,
             WASM_SIMD_F32x4_REPLACE_LANE(
                 replace_lane_index[3], WASM_LOCAL_GET(output1),
                 WASM_UNOP(kExprF32UConvertI32,
                           WASM_SIMD_I8x16_EXTRACT_LANE_U(
                               extract_lane_index[3], WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(
             output2, WASM_SIMD_F32x4_SPLAT(WASM_UNOP(
                          kExprF32UConvertI32,
                          WASM_SIMD_I8x16_EXTRACT_LANE_U(
                              extract_lane_index[4], WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(
             output2,
             WASM_SIMD_F32x4_REPLACE_LANE(
                 replace_lane_index[5], WASM_LOCAL_GET(output2),
                 WASM_UNOP(kExprF32UConvertI32,
                           WASM_SIMD_I8x16_EXTRACT_LANE_U(
                               extract_lane_index[5], WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(
             output2,
             WASM_SIMD_F32x4_REPLACE_LANE(
                 replace_lane_index[6], WASM_LOCAL_GET(output2),
                 WASM_UNOP(kExprF32UConvertI32,
                           WASM_SIMD_I8x16_EXTRACT_LANE_U(
                               extract_lane_index[6], WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(
             output2,
             WASM_SIMD_F32x4_REPLACE_LANE(
                 replace_lane_index[7], WASM_LOCAL_GET(output2),
                 WASM_UNOP(kExprF32UConvertI32,
                           WASM_SIMD_I8x16_EXTRACT_LANE_U(
                               extract_lane_index[7], WASM_LOCAL_GET(input))))),
         WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param2), WASM_LOCAL_GET(output1)),
         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param2),
                                    WASM_LOCAL_GET(output2)),
         WASM_ONE});
  };

  auto init_memory = [&memory](WasmRunner<int32_t, int32_t, int32_t>& r,
                               const base::Vector<const uint8_t>& values,
                               uint32_t index) {
    for (uint32_t j = 0; j < lanes; j++) {
      r.builder().WriteMemory(&memory[j], values[index + j]);
    }
  };

  auto check_results =
      [&memory](WasmRunner<int32_t, int32_t, int32_t>& r,
                const base::Vector<const uint8_t>& values, uint32_t index,
                const std::array<uint8_t, 8>& extract_lane_index,
                const std::array<uint8_t, 8>& replace_lane_index) {
        float* output = reinterpret_cast<float*>(memory + lanes);
        // Only lane0 to lane7 are processed.
        for (uint32_t j = 0; j < 7; j++) {
          float expected = static_cast<float>(
              static_cast<uint32_t>(values[index + extract_lane_index[j]]));
          if (j < 4) {
            CHECK_EQ(output[replace_lane_index[j]], expected);
          } else {
            CHECK_EQ(output[4 + replace_lane_index[j]], expected);
          }
        }
      };

  {
    WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
    constexpr std::array<uint8_t, 8> extract_lane_index = {0, 1, 2, 3,
                                                           4, 5, 6, 7};
    constexpr std::array<uint8_t, 8> replace_lane_index = {0, 1, 2, 3,
                                                           0, 1, 2, 3};
    build_fn(r, extract_lane_index, replace_lane_index, ExpectedResult::kPass);

    auto values = compiler::ValueHelper::GetVector<uint8_t>();
    for (uint32_t i = 0; i + lanes <= values.size(); i++) {
      init_memory(r, values, i);
      r.Call(0, 16);
      check_results(r, values, i, extract_lane_index, replace_lane_index);
    }
  }

  {
    WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
    constexpr std::array<uint8_t, 8> extract_lane_index = {8,  9,  10, 11,
                                                           12, 13, 14, 15};
    constexpr std::array<uint8_t, 8> replace_lane_index = {0, 1, 2, 3,
                                                           0, 1, 2, 3};
    build_fn(r, extract_lane_index, replace_lane_index, ExpectedResult::kPass);

    auto values = compiler::ValueHelper::GetVector<uint8_t>();
    for (uint32_t i = 0; i + lanes <= values.size(); i++) {
      init_memory(r, values, i);
      r.Call(0, 16);
      check_results(r, values, i, extract_lane_index, replace_lane_index);
    }
  }

  // extract_lane_index is continuous, but not starting from 0 or 8.
  {
    WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
    constexpr std::array<uint8_t, 8> extract_lane_index = {4, 5, 6,  7,
                                                           8, 9, 10, 11};
    constexpr std::array<uint8_t, 8> replace_lane_index = {0, 1, 2, 3,
                                                           0, 1, 2, 3};
    build_fn(r, extract_lane_index, replace_lane_index, ExpectedResult::kFail);

    auto values = compiler::ValueHelper::GetVector<uint8_t>();
    for (uint32_t i = 0; i + lanes <= values.size(); i++) {
      init_memory(r, values, i);
      r.Call(0, 16);
      check_results(r, values, i, extract_lane_index, replace_lane_index);
    }
  }

  // extract_lane_index is not continuous.
  {
    WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
    constexpr std::array<uint8_t, 8> extract_lane_index = {0, 1, 2,  3,
                                                           8, 9, 10, 11};
    constexpr std::array<uint8_t, 8> replace_lane_index = {0, 1, 2, 3,
                                                           0, 1, 2, 3};
    build_fn(r, extract_lane_index, replace_lane_index, ExpectedResult::kFail);

    auto values = compiler::ValueHelper::GetVector<uint8_t>();
    for (uint32_t i = 0; i + lanes <= values.size(); i++) {
      init_memory(r, values, i);
      r.Call(0, 16);
      check_results(r, values, i, extract_lane_index, replace_lane_index);
    }
  }

  // extract_lane_index is not continuous.
  {
    WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
    constexpr std::array<uint8_t, 8> extract_lane_index = {0, 2,  4,  6,
                                                           8, 10, 12, 14};
    constexpr std::array<uint8_t, 8> replace_lane_index = {0, 1, 2, 3,
                                                           0, 1, 2, 3};
    build_fn(r, extract_lane_index, replace_lane_index, ExpectedResult::kFail);

    auto values = compiler::ValueHelper::GetVector<uint8_t>();
    for (uint32_t i = 0; i + lanes <= values.size(); i++) {
      init_memory(r, values, i);
      r.Call(0, 16);
      check_results(r, values, i, extract_lane_index, replace_lane_index);
    }
  }

  // The order of replace_lane_index is reversed.
  {
    WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
    constexpr std::array<uint8_t, 8> extract_lane_index = {0, 1, 2,  3,
                                                           8, 9, 10, 11};
    constexpr std::array<uint8_t, 8> replace_lane_index = {0, 3, 2, 1,
                                                           0, 3, 2, 1};
    build_fn(r, extract_lane_index, replace_lane_index, ExpectedResult::kFail);

    auto values = compiler::ValueHelper::GetVector<uint8_t>();
    for (uint32_t i = 0; i + lanes <= values.size(); i++) {
      init_memory(r, values, i);
      r.Call(0, 16);
      check_results(r, values, i, extract_lane_index, replace_lane_index);
    }
  }
}

// Similar to ExtendIntToF32x4RevecExpectedFail10,
// but sign extract i8x16 lane to i32 and sign convert i32 to float.
// Lane indices are not continuous or the minimal index is not 0/8.
TEST_F(RunWasmSimdTest, RunWasmTurbofan_ExtendIntToF32x4RevecExpectedFail11) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX) || !CpuFeatures::IsSupported(AVX2)) return;
  uint8_t* memory;
  constexpr uint32_t lanes = kSimd128Size / sizeof(uint8_t);

  auto build_fn = [&memory](WasmRunner<int32_t, int32_t, int32_t>& r,
                            const std::array<uint8_t, 8>& extract_lane_index,
                            const std::array<uint8_t, 8>& replace_lane_index,
                            ExpectedResult result) {
    memory = r.builder().AddMemoryElems<uint8_t>(48 / sizeof(uint8_t));
    uint8_t param1 = 0;
    uint8_t param2 = 1;
    uint8_t input = r.AllocateLocal(kWasmS128);
    uint8_t output1 = r.AllocateLocal(kWasmS128);
    uint8_t output2 = r.AllocateLocal(kWasmS128);
    constexpr uint8_t offset = 16;
    TSSimd256VerifyScope ts_scope(
        r.zone(),
        TSSimd256VerifyScope::VerifyHaveOpWithKind<
            compiler::turboshaft::Simd256UnaryOp,
            compiler::turboshaft::Simd256UnaryOp::Kind::kF32x8SConvertI32x8>,
        result);
    r.Build(
        {WASM_LOCAL_SET(input, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1))),
         WASM_LOCAL_SET(
             output1, WASM_SIMD_F32x4_SPLAT(WASM_UNOP(
                          kExprF32SConvertI32,
                          WASM_SIMD_I8x16_EXTRACT_LANE(
                              extract_lane_index[0], WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(
             output1,
             WASM_SIMD_F32x4_REPLACE_LANE(
                 replace_lane_index[1], WASM_LOCAL_GET(output1),
                 WASM_UNOP(kExprF32SConvertI32,
                           WASM_SIMD_I8x16_EXTRACT_LANE(
                               extract_lane_index[1], WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(
             output1,
             WASM_SIMD_F32x4_REPLACE_LANE(
                 replace_lane_index[2], WASM_LOCAL_GET(output1),
                 WASM_UNOP(kExprF32SConvertI32,
                           WASM_SIMD_I8x16_EXTRACT_LANE(
                               extract_lane_index[2], WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(
             output1,
             WASM_SIMD_F32x4_REPLACE_LANE(
                 replace_lane_index[3], WASM_LOCAL_GET(output1),
                 WASM_UNOP(kExprF32SConvertI32,
                           WASM_SIMD_I8x16_EXTRACT_LANE(
                               extract_lane_index[3], WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(
             output2, WASM_SIMD_F32x4_SPLAT(WASM_UNOP(
                          kExprF32SConvertI32,
                          WASM_SIMD_I8x16_EXTRACT_LANE(
                              extract_lane_index[4], WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(
             output2,
             WASM_SIMD_F32x4_REPLACE_LANE(
                 replace_lane_index[5], WASM_LOCAL_GET(output2),
                 WASM_UNOP(kExprF32SConvertI32,
                           WASM_SIMD_I8x16_EXTRACT_LANE(
                               extract_lane_index[5], WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(
             output2,
             WASM_SIMD_F32x4_REPLACE_LANE(
                 replace_lane_index[6], WASM_LOCAL_GET(output2),
                 WASM_UNOP(kExprF32SConvertI32,
                           WASM_SIMD_I8x16_EXTRACT_LANE(
                               extract_lane_index[6], WASM_LOCAL_GET(input))))),
         WASM_LOCAL_SET(
             output2,
             WASM_SIMD_F32x4_REPLACE_LANE(
                 replace_lane_index[7], WASM_LOCAL_GET(output2),
                 WASM_UNOP(kExprF32SConvertI32,
                           WASM_SIMD_I8x16_EXTRACT_LANE(
                               extract_lane_index[7], WASM_LOCAL_GET(input))))),
         WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param2), WASM_LOCAL_GET(output1)),
         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param2),
                                    WASM_LOCAL_GET(output2)),
         WASM_ONE});
  };

  auto init_memory = [&memory](WasmRunner<int32_t, int32_t, int32_t>& r,
                               const base::Vector<const uint8_t>& values,
                               uint32_t index) {
    for (uint32_t j = 0; j < lanes; j++) {
      r.builder().WriteMemory(&memory[j], values[index + j]);
    }
  };

  auto check_results =
      [&memory](WasmRunner<int32_t, int32_t, int32_t>& r,
                const base::Vector<const uint8_t>& values, uint32_t index,
                const std::array<uint8_t, 8>& extract_lane_index,
                const std::array<uint8_t, 8>& replace_lane_index) {
        float* output = reinterpret_cast<float*>(memory + lanes);
        // Only lane0 to lane7 are processed.
        for (uint32_t j = 0; j < 7; j++) {
          float expected = static_cast<float>(static_cast<int32_t>(
              static_cast<int8_t>(values[index + extract_lane_index[j]])));
          if (j < 4) {
            CHECK_EQ(output[replace_lane_index[j]], expected);
          } else {
            CHECK_EQ(output[4 + replace_lane_index[j]], expected);
          }
        }
      };

  {
    WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
    constexpr std::array<uint8_t, 8> extract_lane_index = {0, 1, 2, 3,
                                                           4, 5, 6, 7};
    constexpr std::array<uint8_t, 8> replace_lane_index = {0, 1, 2, 3,
                                                           0, 1, 2, 3};
    build_fn(r, extract_lane_index, replace_lane_index, ExpectedResult::kPass);

    auto values = compiler::ValueHelper::GetVector<uint8_t>();
    for (uint32_t i = 0; i + lanes <= values.size(); i++) {
      init_memory(r, values, i);
      r.Call(0, 16);
      check_results(r, values, i, extract_lane_index, replace_lane_index);
    }
  }

  {
    WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
    constexpr std::array<uint8_t, 8> extract_lane_index = {8,  9,  10, 11,
                                                           12, 13, 14, 15};
    constexpr std::array<uint8_t, 8> replace_lane_index = {0, 1, 2, 3,
                                                           0, 1, 2, 3};
    build_fn(r, extract_lane_index, replace_lane_index, ExpectedResult::kPass);

    auto values = compiler::ValueHelper::GetVector<uint8_t>();
    for (uint32_t i = 0; i + lanes <= values.size(); i++) {
      init_memory(r, values, i);
      r.Call(0, 16);
      check_results(r, values, i, extract_lane_index, replace_lane_index);
    }
  }

  // extract_lane_index is continuous, but not starting from 0 or 8.
  {
    WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
    constexpr std::array<uint8_t, 8> extract_lane_index = {4, 5, 6,  7,
                                                           8, 9, 10, 11};
    constexpr std::array<uint8_t, 8> replace_lane_index = {0, 1, 2, 3,
                                                           0, 1, 2, 3};
    build_fn(r, extract_lane_index, replace_lane_index, ExpectedResult::kFail);

    auto values = compiler::ValueHelper::GetVector<uint8_t>();
    for (uint32_t i = 0; i + lanes <= values.size(); i++) {
      init_memory(r, values, i);
      r.Call(0, 16);
      check_results(r, values, i, extract_lane_index, replace_lane_index);
    }
  }

  // extract_lane_index is not continuous.
  {
    WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
    constexpr std::array<uint8_t, 8> extract_lane_index = {0, 1, 2,  3,
                                                           8, 9, 10, 11};
    constexpr std::array<uint8_t, 8> replace_lane_index = {0, 1, 2, 3,
                                                           0, 1, 2, 3};
    build_fn(r, extract_lane_index, replace_lane_index, ExpectedResult::kFail);

    auto values = compiler::ValueHelper::GetVector<uint8_t>();
    for (uint32_t i = 0; i + lanes <= values.size(); i++) {
      init_memory(r, values, i);
      r.Call(0, 16);
      check_results(r, values, i, extract_lane_index, replace_lane_index);
    }
  }

  // extract_lane_index is not continuous.
  {
    WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
    constexpr std::array<uint8_t, 8> extract_lane_index = {0, 2,  4,  6,
                                                           8, 10, 12, 14};
    constexpr std::array<uint8_t, 8> replace_lane_index = {0, 1, 2, 3,
                                                           0, 1, 2, 3};
    build_fn(r, extract_lane_index, replace_lane_index, ExpectedResult::kFail);

    auto values = compiler::ValueHelper::GetVector<uint8_t>();
    for (uint32_t i = 0; i + lanes <= values.size(); i++) {
      init_memory(r, values, i);
      r.Call(0, 16);
      check_results(r, values, i, extract_lane_index, replace_lane_index);
    }
  }

  // The order of replace_lane_index is reversed.
  {
    WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
    constexpr std::array<uint8_t, 8> extract_lane_index = {0, 1, 2,  3,
                                                           8, 9, 10, 11};
    constexpr std::array<uint8_t, 8> replace_lane_index = {0, 3, 2, 1,
                                                           0, 3, 2, 1};
    build_fn(r, extract_lane_index, replace_lane_index, ExpectedResult::kFail);

    auto values = compiler::ValueHelper::GetVector<uint8_t>();
    for (uint32_t i = 0; i + lanes <= values.size(); i++) {
      init_memory(r, values, i);
      r.Call(0, 16);
      check_results(r, values, i, extract_lane_index, replace_lane_index);
    }
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_ChangeIndexFromI32ToI64ExpectFail) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX) || !CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  int32_t* memory =
      r.builder().AddMemoryElems<int32_t>(8, wasm::AddressType::kI64);
  int32_t param1 = 0;
  constexpr int32_t offset = 16;
  {
    TSSimd256VerifyScope ts_scope(r.zone(),
                                  TSSimd256VerifyScope::VerifyHaveAnySimd256Op,
                                  ExpectedResult::kFail);
    r.Build({WASM_SIMD_STORE_MEM_OFFSET(
                 offset, WASM_I64_SCONVERT_I32(WASM_ZERO),
                 WASM_SIMD_I32x4_SPLAT(WASM_LOCAL_GET(param1))),
             WASM_SIMD_STORE_MEM(WASM_ZERO64,
                                 WASM_SIMD_I32x4_SPLAT(WASM_LOCAL_GET(param1))),
             WASM_ONE});
  }

  FOR_INT32_INPUTS(x) {
    r.Call(x);
    for (int i = 0; i < 8; ++i) {
      CHECK_EQ(x, r.builder().ReadMemory(&memory[i]));
    }
  }
}

// Two splat have same constant value, may be revectorized.
TEST_F(RunWasmSimdTest, RunWasmTurbofan_ConstSplatRevec) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX) || !CpuFeatures::IsSupported(AVX2)) return;

  int32_t* memory;
  auto build_and_check_results = [&memory](WasmRunner<int32_t>& r, int32_t x,
                                           int32_t y, uint8_t offset,
                                           enum ExpectedResult expect) {
    memory = r.builder().AddMemoryElems<int32_t>(12);
    {
      TSSimd256VerifyScope ts_scope(
          r.zone(),
          TSSimd256VerifyScope::VerifyHaveOpWithKind<
              compiler::turboshaft::Simd256SplatOp,
              compiler::turboshaft::Simd256SplatOp::Kind::kI32x8>,
          expect);

      r.Build(
          {WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_ZERO,
                                      WASM_SIMD_I32x4_SPLAT(WASM_I32V(y))),
           WASM_SIMD_STORE_MEM(WASM_ZERO, WASM_SIMD_I32x4_SPLAT(WASM_I32V(x))),
           WASM_ONE});
    }
    r.Call();
    for (int i = 0; i < 4; ++i) {
      CHECK_EQ(x, r.builder().ReadMemory(&memory[i]));
      CHECK_EQ(y,
               r.builder().ReadMemory(&memory[i + offset / sizeof(int32_t)]));
    }
  };

  {
    // Splat from same constant(1)
    WasmRunner<int32_t> r(TestExecutionTier::kTurbofan);
    build_and_check_results(r, 1, 1, 16, ExpectedResult::kPass);
  }

  {
    // Splat from different constant(0 and 1)
    WasmRunner<int32_t> r(TestExecutionTier::kTurbofan);
    build_and_check_results(r, 0, 1, 16, ExpectedResult::kFail);
  }

  {
    // Non-continuous store
    WasmRunner<int32_t> r(TestExecutionTier::kTurbofan);
    build_and_check_results(r, 1, 1, 32, ExpectedResult::kFail);
  }
}

// Two Splat from different value, not constant
TEST_F(RunWasmSimdTest, RunWasmTurbofan_I32x4SplatRevecExpectFail) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX) || !CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  int32_t* memory = r.builder().AddMemoryElems<int32_t>(8);
  int32_t param1 = 0;
  int32_t param2 = 1;
  {
    TSSimd256VerifyScope ts_scope(
        r.zone(),
        TSSimd256VerifyScope::VerifyHaveOpWithKind<
            compiler::turboshaft::Simd256SplatOp,
            compiler::turboshaft::Simd256SplatOp::Kind::kI32x8>,
        ExpectedResult::kFail);

    r.Build({WASM_SIMD_STORE_MEM_OFFSET(
                 16, WASM_ZERO, WASM_SIMD_I32x4_SPLAT(WASM_LOCAL_GET(param2))),
             WASM_SIMD_STORE_MEM(WASM_ZERO,
                                 WASM_SIMD_I32x4_SPLAT(WASM_LOCAL_GET(param1))),
             WASM_ONE});
  }

  FOR_INT32_INPUTS(x) {
    FOR_INT32_INPUTS(y) {
      r.Call(x, y);
      for (int i = 0; i < 4; ++i) {
        CHECK_EQ(x, r.builder().ReadMemory(&memory[i]));
        CHECK_EQ(y, r.builder().ReadMemory(&memory[i + 4]));
      }
    }
  }
}

// Can't merge different opcode, I32x4Splat(i32) and S128Const
TEST_F(RunWasmSimdTest, RunWasmTurbofan_DifferentOpcodeRevecExpectFail) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX) || !CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t, int8_t> r(TestExecutionTier::kTurbofan);
  int8_t* memory = r.builder().AddMemoryElems<int8_t>(32);
  int8_t param1 = 0;
  std::array<uint8_t, kSimd128Size> expected = {0};
  // Test for generic constant
  for (int i = 0; i < kSimd128Size; i++) {
    expected[i] = i;
  }

  {
    TSSimd256VerifyScope ts_scope(r.zone(),
                                  TSSimd256VerifyScope::VerifyHaveAnySimd256Op,
                                  ExpectedResult::kFail);
    r.Build({WASM_SIMD_STORE_MEM_OFFSET(
                 16, WASM_ZERO, WASM_SIMD_I8x16_SPLAT(WASM_LOCAL_GET(param1))),
             WASM_SIMD_STORE_MEM(WASM_ZERO, WASM_SIMD_CONSTANT(expected)),
             WASM_ONE});
  }
  FOR_INT8_INPUTS(x) {
    r.Call(x);
    for (int i = 0; i < kSimd128Size; ++i) {
      CHECK_EQ(expected[i], r.builder().ReadMemory(&memory[i]));
      CHECK_EQ(x, r.builder().ReadMemory(&memory[i + 16]));
    }
  }
}

// Signed overflow in offset + index.
TEST_F(RunWasmSimdTest, RunWasmTurbofan_OffsetAddIndexMayOverflowRevec) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX) || !CpuFeatures::IsSupported(AVX2)) return;
  uint32_t mem_size = (max_mem32_pages() - 1) * kWasmPageSize;
  uint8_t* memory;
  auto build_fn = [mem_size, &memory](WasmRunner<int32_t>& r, uint32_t index,
                                      enum ExpectedResult expect) {
    memory = r.builder().AddMemory(mem_size);
    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveAnySimd256Op, expect);

    uint8_t temp1 = r.AllocateLocal(kWasmS128);
    uint8_t temp2 = r.AllocateLocal(kWasmS128);
    r.Build(
        {WASM_LOCAL_SET(temp1, WASM_SIMD_LOAD_MEM_OFFSET(16, WASM_I32V(index))),
         WASM_LOCAL_SET(temp2, WASM_SIMD_LOAD_MEM_OFFSET(32, WASM_I32V(index))),
         WASM_SIMD_STORE_MEM(
             WASM_ZERO, WASM_SIMD_UNOP(kExprS128Not, WASM_LOCAL_GET(temp1))),
         WASM_SIMD_STORE_MEM_OFFSET(
             16, WASM_ZERO,
             WASM_SIMD_UNOP(kExprS128Not, WASM_LOCAL_GET(temp2))),
         WASM_ONE});
  };

  auto init_memory = [&memory](WasmRunner<int32_t>& r, uint32_t index) {
    for (uint32_t i = 0; i < kSimd128Size * 2; ++i) {
      memory[i + 16 + index] = i;
    }
  };

  auto check_results = [&memory](uint32_t index) {
    for (uint32_t i = 0; i < kSimd128Size * 2; ++i) {
      CHECK_EQ(~memory[i + 16 + index] & 0xFF, memory[i]);
    }
  };

  {
    constexpr uint32_t index = std::numeric_limits<int32_t>::max();
    WasmRunner<int32_t> r(TestExecutionTier::kTurbofan);
    build_fn(r, index, ExpectedResult::kPass);
    if (index < mem_size - 48) {
      init_memory(r, index);
      r.Call();
      check_results(index);
    } else {
      CHECK_TRAP(r.Call());
    }
  }

  {
    constexpr uint32_t index = std::numeric_limits<uint32_t>::max();
    WasmRunner<int32_t> r(TestExecutionTier::kTurbofan);
    build_fn(r, index, ExpectedResult::kFail);
    if (index < mem_size - 48) {
      init_memory(r, index);
      r.Call();
      check_results(index);
    } else {
      CHECK_TRAP(r.Call());
    }
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_StoreContantIndexRevec) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<float> r(TestExecutionTier::kTurbofan);
  float* memory =
      r.builder().AddMemoryElems<float>(kWasmPageSize / sizeof(float));
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  uint8_t temp3 = r.AllocateLocal(kWasmF32);
  uint8_t temp4 = r.AllocateLocal(kWasmF32);
  constexpr uint8_t offset = 16;
  {
    TSSimd256VerifyScope ts_scope(r.zone(),
                                  TSSimd256VerifyScope::VerifyHaveAnySimd256Op,
                                  ExpectedResult::kFail);
    // Load a F32x8 vector, calculate the Abs and store the result to memory.
    // Expect revectoriztion fails due to unequal constant store indices.
    r.Build(
        {WASM_LOCAL_SET(temp1, WASM_SIMD_LOAD_MEM(WASM_ZERO)),
         WASM_LOCAL_SET(temp2, WASM_SIMD_LOAD_MEM_OFFSET(offset, WASM_ZERO)),
         WASM_SIMD_STORE_MEM_OFFSET(
             offset - 1, WASM_I32V(33),
             WASM_SIMD_UNOP(kExprF32x4Abs, WASM_LOCAL_GET(temp2))),
         WASM_SIMD_STORE_MEM(
             WASM_I32V(32),
             WASM_SIMD_UNOP(kExprF32x4Abs, WASM_LOCAL_GET(temp1))),
         WASM_LOCAL_SET(temp3, WASM_SIMD_F32x4_EXTRACT_LANE(
                                   1, WASM_SIMD_LOAD_MEM(WASM_I32V(32)))),
         WASM_LOCAL_SET(
             temp4, WASM_SIMD_F32x4_EXTRACT_LANE(
                        2, WASM_SIMD_LOAD_MEM_OFFSET(offset, WASM_I32V(32)))),
         WASM_BINOP(kExprF32Add, WASM_LOCAL_GET(temp3),
                    WASM_LOCAL_GET(temp4))});
  }
  r.builder().WriteMemory(&memory[1], -1.0f);
  r.builder().WriteMemory(&memory[6], 2.0f);
  CHECK_EQ(3.0f, r.Call());
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_GlobalGetRevecExpectFail) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;

  WasmRunner<float> r(TestExecutionTier::kTurbofan);
  const WasmGlobal* g0 = r.builder().AddGlobal(kWasmS128);
  const WasmGlobal* g1 = r.builder().AddGlobal(kWasmS128);
  r.builder().AddMemoryElems<float>(8);
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  uint8_t temp3 = r.AllocateLocal(kWasmF32);
  uint8_t temp4 = r.AllocateLocal(kWasmF32);
  constexpr uint8_t offset = 16;
  {
    TSSimd256VerifyScope ts_scope(r.zone(),
                                  TSSimd256VerifyScope::VerifyHaveAnySimd256Op,
                                  ExpectedResult::kFail);
    // Get a F32x8 vector from global, calculate the Abs and store the result to
    // memory. Expect revectorization to fail due to unsupported GlobalGetOp.
    r.Build(
        {// Load global data to local to avoid side effect with Stores.
         WASM_LOCAL_SET(temp1, WASM_GLOBAL_GET(0)),
         WASM_LOCAL_SET(temp2, WASM_GLOBAL_GET(1)),
         WASM_SIMD_STORE_MEM(
             WASM_ZERO, WASM_SIMD_UNOP(kExprF32x4Abs, WASM_LOCAL_GET(temp1))),
         WASM_SIMD_STORE_MEM_OFFSET(
             offset, WASM_ZERO,
             WASM_SIMD_UNOP(kExprF32x4Abs, WASM_LOCAL_GET(temp2))),
         WASM_LOCAL_SET(temp3, WASM_SIMD_F32x4_EXTRACT_LANE(
                                   1, WASM_SIMD_LOAD_MEM(WASM_ZERO))),
         WASM_LOCAL_SET(temp4,
                        WASM_SIMD_F32x4_EXTRACT_LANE(
                            2, WASM_SIMD_LOAD_MEM_OFFSET(offset, WASM_ZERO))),
         WASM_BINOP(kExprF32Add, WASM_LOCAL_GET(temp3),
                    WASM_LOCAL_GET(temp4))});
  }

  r.builder().WriteGlobal(
      *g0,
      WasmValue(Simd128(std::array<float, 4>{{-1.0f, -1.0f, -1.0f, -1.0f}})));
  r.builder().WriteGlobal(
      *g1, WasmValue(Simd128(std::array<float, 4>{{2.0f, 2.0f, 2.0f, 2.0f}})));
  CHECK_EQ(3.0f, r.Call());
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_CallParameterRevecExpectFail) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<float> r(TestExecutionTier::kTurbofan);
  r.builder().AddMemoryElems<float>(kWasmPageSize / sizeof(float));

  // Build the callee function.
  ValueType param_types[3] = {kWasmF32, kWasmS128, kWasmI32};
  FunctionSig sig(1, 2, param_types);
  WasmFunctionCompiler& t = r.NewFunction(&sig);

  int32_t param1 = 0;
  int32_t param2 = 1;
  uint8_t temp1 = t.AllocateLocal(kWasmF32);
  uint8_t temp2 = t.AllocateLocal(kWasmF32);
  constexpr uint8_t offset = 16;
  {
    TSSimd256VerifyScope ts_scope(t.zone(),
                                  TSSimd256VerifyScope::VerifyHaveAnySimd256Op,
                                  ExpectedResult::kFail);
    // Get a F32x4 vector from parameter, calculate the Abs and store the result
    // to memory. Expect revectorization to fail due to unsupported ParameterOp.
    t.Build({WASM_SIMD_STORE_MEM(
                 WASM_LOCAL_GET(param2),
                 WASM_SIMD_UNOP(kExprF32x4Abs, WASM_LOCAL_GET(param1))),
             WASM_SIMD_STORE_MEM_OFFSET(
                 offset, WASM_LOCAL_GET(param2),
                 WASM_SIMD_UNOP(kExprF32x4Abs, WASM_LOCAL_GET(param1))),
             WASM_LOCAL_SET(temp1,
                            WASM_SIMD_F32x4_EXTRACT_LANE(
                                1, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param2)))),
             WASM_LOCAL_SET(temp2, WASM_SIMD_F32x4_EXTRACT_LANE(
                                       2, WASM_SIMD_LOAD_MEM_OFFSET(
                                              offset, WASM_LOCAL_GET(param2)))),
             WASM_BINOP(kExprF32Add, WASM_LOCAL_GET(temp1),
                        WASM_LOCAL_GET(temp2))});
  }

  r.Build({WASM_CALL_FUNCTION(
      t.function_index(), WASM_SIMD_F32x4_SPLAT(WASM_F32(-1.0f)), WASM_ZERO)});
  CHECK_EQ(2.0f, r.Call());
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_DidntTrowRevecExpectFail) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t> r(TestExecutionTier::kTurbofan);
  uint8_t temp1 = r.AllocateLocal(kWasmS128);

  // Build a callee function that returns a Simd128 value.
  ValueType param_types[1] = {kWasmS128};
  FunctionSig sig(1, 0, param_types);
  WasmFunctionCompiler& t = r.NewFunction(&sig);
  std::array<uint8_t, kSimd128Size> one = {1};
  t.Build({WASM_SIMD_CONSTANT(one)});

  // Call function t twice. Adds up the return value to produce a reducer seed.
  // Revectorization fails anyway due to unsupported DidntTrow operation.
  TSSimd256VerifyScope ts_scope(r.zone(),
                                TSSimd256VerifyScope::VerifyHaveAnySimd256Op,
                                ExpectedResult::kFail);
  r.Build({WASM_LOCAL_SET(
               temp1, WASM_SIMD_BINOP(kExprI32x4Add,
                                      WASM_CALL_FUNCTION0(t.function_index()),
                                      WASM_CALL_FUNCTION0(t.function_index()))),
           WASM_SIMD_I32x4_EXTRACT_LANE(0, WASM_LOCAL_GET(temp1))});
  CHECK_EQ(2, r.Call());
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_ProjectionRevecExpectFail) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  uint8_t param1 = 0;
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);

  // Build a callee function that returns multiple values, one of which is using
  // Simd128 type.
  ValueType param_types[3] = {kWasmS128, kWasmI32, kWasmI32};
  FunctionSig sig(2, 1, param_types);
  WasmFunctionCompiler& t = r.NewFunction(&sig);
  std::array<uint8_t, kSimd128Size> one = {1};
  t.Build({WASM_SIMD_CONSTANT(one), WASM_LOCAL_GET(0)});

  // Call function t twice. The multiple return values will become Projection
  // ops after drop. The Simd128 Projections will be identified as
  // revectorization seed from inputs of I32x4Add. Revectorization fails due to
  // unsupported Projection operation.
  TSSimd256VerifyScope ts_scope(r.zone(),
                                TSSimd256VerifyScope::VerifyHaveAnySimd256Op,
                                ExpectedResult::kFail);
#define CALL_FUNCTION_WITH_DROP \
  WASM_CALL_FUNCTION(t.function_index(), WASM_LOCAL_GET(param1)), WASM_DROP

  r.Build({WASM_LOCAL_SET(temp1, CALL_FUNCTION_WITH_DROP),
           WASM_LOCAL_SET(temp2, CALL_FUNCTION_WITH_DROP),
           WASM_SIMD_I32x4_EXTRACT_LANE(
               0, WASM_SIMD_BINOP(kExprI32x4Add, WASM_LOCAL_GET(temp1),
                                  WASM_LOCAL_GET(temp2)))});
  CHECK_EQ(2, r.Call(0));
#undef CALL_FUNCTION_WITH_DROP
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_RegressStoreInfoCompareCollision) {
  if (!CpuFeatures::IsSupported(AVX2)) return;

  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  WasmRunner<int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  TSSimd256VerifyScope ts_scope(
      r.zone(), [](const compiler::turboshaft::Graph& graph) {
        for (const compiler::turboshaft::Operation& op :
             graph.AllOperations()) {
          if (const auto* store = op.TryCast<compiler::turboshaft::StoreOp>()) {
            if (store->stored_rep ==
                compiler::turboshaft::MemoryRepresentation::Simd256()) {
              return true;
            }
          }
        }
        return false;
      });

  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  r.builder().AddMemoryElems<int32_t>(kWasmPageSize / 4,
                                      wasm::AddressType::kI32);

  r.Build(
      {WASM_LOCAL_SET(temp1, WASM_SIMD_I32x4_SPLAT(WASM_I32V_1(42))),
       // Store 3: offset = 16, indexc = 64
       WASM_SIMD_STORE_MEM_OFFSET(16, WASM_I32V_2(64), WASM_LOCAL_GET(temp1)),
       // Store 2: offset = 0, indexc = 64
       WASM_SIMD_STORE_MEM(WASM_I32V_2(64), WASM_LOCAL_GET(temp1)),
       // Store 1: offset = 0, indexc = 0 (decoy)
       // Flaw in StoreInfoCompare: this store with offset 0 and constant index
       // 0 collides with Store 2 (offset 0, constant index 64) and causes Store
       // 2 to be dropped from the ZoneSet, suppressing vectorization.
       WASM_SIMD_STORE_MEM(WASM_I32V_1(0), WASM_LOCAL_GET(temp1)), WASM_ONE});

  r.Call(0);
}

// Two adjacent I32x4DotI16x8S are revectorized into one I32x8DotI16x16S
// (kX64I32x8DotI16x16S on x64), which is lowered to a 256-bit vpmaddwd.
TEST_F(RunWasmSimdTest, RunWasmTurbofan_I32x8DotI16x16S) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t, int32_t, int32_t, int32_t> r(
      TestExecutionTier::kTurbofan);
  int16_t* memory = r.builder().AddMemoryElems<int16_t>(64);
  // Layout (in int16 elements): a = [0, 16), b = [16, 32), c = [32, 48) where
  // c holds 8 int32 results.
  //   simd128 *a, *b, *c;
  //   *c = dot(*a, *b);
  //   *(c+1) = dot(*(a+1), *(b+1));
  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t param3 = 2;
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  constexpr uint8_t offset = 16;
  {
    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveOpcode<
                      compiler::turboshaft::Opcode::kSimd256Binop>);
    r.Build(
        {WASM_LOCAL_SET(temp1, WASM_SIMD_BINOP(
                                   kExprI32x4DotI16x8S,
                                   WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1)),
                                   WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param2)))),
         WASM_LOCAL_SET(
             temp2,
             WASM_SIMD_BINOP(
                 kExprI32x4DotI16x8S,
                 WASM_SIMD_LOAD_MEM_OFFSET(offset, WASM_LOCAL_GET(param1)),
                 WASM_SIMD_LOAD_MEM_OFFSET(offset, WASM_LOCAL_GET(param2)))),
         WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param3), WASM_LOCAL_GET(temp1)),
         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param3),
                                    WASM_LOCAL_GET(temp2)),
         WASM_ONE});
  }

  auto check = [&](const int16_t* a, const int16_t* b) {
    for (int i = 0; i < 16; i++) {
      r.builder().WriteMemory(&memory[i], a[i]);
      r.builder().WriteMemory(&memory[i + 16], b[i]);
    }
    r.Call(0, 32, 64);
    const int32_t* result = reinterpret_cast<const int32_t*>(&memory[32]);
    for (int i = 0; i < 8; i++) {
      // Products of two int16 fit in int32, but their sum can overflow
      // (-32768 * -32768 * 2); the behavior is to wrap around.
      int32_t expected = base::AddWithWraparound(
          static_cast<int32_t>(a[2 * i]) * b[2 * i],
          static_cast<int32_t>(a[2 * i + 1]) * b[2 * i + 1]);
      CHECK_EQ(expected, result[i]);
    }
  };

  // Distinct values in every lane, so lane mix-ups between the two 128-bit
  // halves or within pairs are detected.
  int16_t a[16], b[16];
  for (int i = 0; i < 16; i++) {
    a[i] = static_cast<int16_t>(i * 1001 - 7000);
    b[i] = static_cast<int16_t>(3000 - i * 777);
  }
  check(a, b);

  // Splat combinations of interesting values, including overflow cases.
  for (int16_t x : compiler::ValueHelper::GetVector<int16_t>()) {
    for (int16_t y : compiler::ValueHelper::GetVector<int16_t>()) {
      for (int i = 0; i < 16; i++) {
        a[i] = x;
        b[i] = y;
      }
      check(a, b);
    }
  }
}

#ifdef V8_TARGET_ARCH_X64
TEST_F(RunWasmSimdTest, RunWasmTurbofan_VZeroUpper) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  FLAG_VALUE_SCOPE(wasm_inlining, false);
#ifdef V8_ENABLE_DEBUG_CODE
  // Disable debug_code so leaf and tail-call functions do not emit prologue
  // abort/stack-guard calls that would mask missing return/tail-call checks.
  FLAG_VALUE_SCOPE(debug_code, false);
#endif
  if (!CpuFeatures::IsSupported(AVX) || !CpuFeatures::IsSupported(AVX2)) return;

  // Non-Simd256 function must not emit vzeroupper.
  {
    WasmRunner<int32_t> r(TestExecutionTier::kTurbofan);
    r.builder().AddMemoryElems<float>(12);
    {
      TSSimd256VerifyScope ts_scope(
          r.zone(), TSSimd256VerifyScope::VerifyHaveAnySimd256Op,
          ExpectedResult::kFail);
      r.Build({WASM_SIMD_STORE_MEM_OFFSET(
                   32, WASM_ZERO,
                   WASM_SIMD_BINOP(kExprF32x4Add, WASM_SIMD_LOAD_MEM(WASM_ZERO),
                                   WASM_SIMD_LOAD_MEM_OFFSET(16, WASM_ZERO))),
               WASM_ONE});
    }
    CHECK_EQ(1, r.Call());
    CHECK_EQ(0,
             CountVZeroUpper(r.builder().GetFunctionCode(r.function_index())));
  }

  // Revectorized leaf function emits vzeroupper before return.
  int return_only_count = 0;
  {
    WasmRunner<int32_t> r(TestExecutionTier::kTurbofan);
    r.builder().AddMemoryElems<float>(24);
    uint8_t t0 = r.AllocateLocal(kWasmS128);
    uint8_t t1 = r.AllocateLocal(kWasmS128);
    {
      TSSimd256VerifyScope ts_scope(r.zone());
      r.Build(
          {WASM_LOCAL_SET(
               t0, WASM_SIMD_BINOP(kExprF32x4Add, WASM_SIMD_LOAD_MEM(WASM_ZERO),
                                   WASM_SIMD_LOAD_MEM_OFFSET(32, WASM_ZERO))),
           WASM_LOCAL_SET(
               t1, WASM_SIMD_BINOP(kExprF32x4Add,
                                   WASM_SIMD_LOAD_MEM_OFFSET(16, WASM_ZERO),
                                   WASM_SIMD_LOAD_MEM_OFFSET(48, WASM_ZERO))),
           WASM_SIMD_STORE_MEM_OFFSET(80, WASM_ZERO, WASM_LOCAL_GET(t1)),
           WASM_SIMD_STORE_MEM_OFFSET(64, WASM_ZERO, WASM_LOCAL_GET(t0)),
           WASM_ONE});
    }
    CHECK_EQ(1, r.Call());
    return_only_count =
        CountVZeroUpper(r.builder().GetFunctionCode(r.function_index()));
#ifdef V8_IS_TSAN
    // Under TSAN, out-of-line load/store stubs also emit vzeroupper.
    CHECK_GE(return_only_count, 1);
#else
    CHECK_EQ(1, return_only_count);
#endif
  }

  // Revectorized function with a direct call emits vzeroupper before the call
  // as well as before return.
  {
    WasmRunner<int32_t> r(TestExecutionTier::kTurbofan);
    r.builder().AddMemoryElems<float>(24);
    uint8_t t0 = r.AllocateLocal(kWasmS128);
    uint8_t t1 = r.AllocateLocal(kWasmS128);
    WasmFunctionCompiler& callee = r.NewFunction<int32_t, int32_t>();
    callee.Build({WASM_LOCAL_GET(0)});
    {
      TSSimd256VerifyScope ts_scope(r.zone());
      r.Build(
          {WASM_LOCAL_SET(
               t0, WASM_SIMD_BINOP(kExprF32x4Add, WASM_SIMD_LOAD_MEM(WASM_ZERO),
                                   WASM_SIMD_LOAD_MEM_OFFSET(32, WASM_ZERO))),
           WASM_LOCAL_SET(
               t1, WASM_SIMD_BINOP(kExprF32x4Add,
                                   WASM_SIMD_LOAD_MEM_OFFSET(16, WASM_ZERO),
                                   WASM_SIMD_LOAD_MEM_OFFSET(48, WASM_ZERO))),
           WASM_SIMD_STORE_MEM_OFFSET(80, WASM_ZERO, WASM_LOCAL_GET(t1)),
           WASM_SIMD_STORE_MEM_OFFSET(64, WASM_ZERO, WASM_LOCAL_GET(t0)),
           WASM_CALL_FUNCTION(callee.function_index(), WASM_ONE)});
    }
    CHECK_EQ(1, r.Call());
    CHECK_GT(CountVZeroUpper(r.builder().GetFunctionCode(r.function_index())),
             return_only_count);
  }

  // Revectorized function exiting via tail call emits vzeroupper before the
  // tail call (there is no return instruction).
  {
    WasmRunner<int32_t> r(TestExecutionTier::kTurbofan);
    r.builder().AddMemoryElems<float>(24);
    uint8_t t0 = r.AllocateLocal(kWasmS128);
    uint8_t t1 = r.AllocateLocal(kWasmS128);
    WasmFunctionCompiler& callee = r.NewFunction<int32_t, int32_t>();
    callee.Build({WASM_LOCAL_GET(0)});
    {
      TSSimd256VerifyScope ts_scope(r.zone());
      r.Build(
          {WASM_LOCAL_SET(
               t0, WASM_SIMD_BINOP(kExprF32x4Add, WASM_SIMD_LOAD_MEM(WASM_ZERO),
                                   WASM_SIMD_LOAD_MEM_OFFSET(32, WASM_ZERO))),
           WASM_LOCAL_SET(
               t1, WASM_SIMD_BINOP(kExprF32x4Add,
                                   WASM_SIMD_LOAD_MEM_OFFSET(16, WASM_ZERO),
                                   WASM_SIMD_LOAD_MEM_OFFSET(48, WASM_ZERO))),
           WASM_SIMD_STORE_MEM_OFFSET(80, WASM_ZERO, WASM_LOCAL_GET(t1)),
           WASM_SIMD_STORE_MEM_OFFSET(64, WASM_ZERO, WASM_LOCAL_GET(t0)),
           WASM_RETURN_CALL_FUNCTION(callee.function_index(), WASM_ONE)});
    }
    CHECK_EQ(1, r.Call());
    CHECK_EQ(return_only_count,
             CountVZeroUpper(r.builder().GetFunctionCode(r.function_index())));
  }

  // Revectorized function with a conditional trap emits vzeroupper on the
  // out-of-line trap path in addition to return.
  {
    WasmRunner<int32_t, int32_t> r(TestExecutionTier::kTurbofan);
    r.builder().AddMemoryElems<float>(24);
    uint8_t t0 = r.AllocateLocal(kWasmS128);
    uint8_t t1 = r.AllocateLocal(kWasmS128);
    {
      TSSimd256VerifyScope ts_scope(r.zone());
      r.Build(
          {WASM_LOCAL_SET(
               t0, WASM_SIMD_BINOP(kExprF32x4Add, WASM_SIMD_LOAD_MEM(WASM_ZERO),
                                   WASM_SIMD_LOAD_MEM_OFFSET(32, WASM_ZERO))),
           WASM_LOCAL_SET(
               t1, WASM_SIMD_BINOP(kExprF32x4Add,
                                   WASM_SIMD_LOAD_MEM_OFFSET(16, WASM_ZERO),
                                   WASM_SIMD_LOAD_MEM_OFFSET(48, WASM_ZERO))),
           WASM_SIMD_STORE_MEM_OFFSET(80, WASM_ZERO, WASM_LOCAL_GET(t1)),
           WASM_SIMD_STORE_MEM_OFFSET(64, WASM_ZERO, WASM_LOCAL_GET(t0)),
           WASM_IF(WASM_LOCAL_GET(0), WASM_UNREACHABLE), WASM_ONE});
    }
    CHECK_EQ(1, r.Call(0));
    CHECK_TRAP(r.Call(1));
    CHECK_GT(CountVZeroUpper(r.builder().GetFunctionCode(r.function_index())),
             return_only_count);
  }
}
#endif  // V8_TARGET_ARCH_X64

}  // namespace v8::internal::wasm::test_run_wasm_simd_revec_pack

#endif  // V8_ENABLE_WASM_SIMD256_REVEC
