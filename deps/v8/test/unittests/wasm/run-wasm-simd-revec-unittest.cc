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
#include <map>
#include <type_traits>
#include <utility>
#include <vector>

#include "src/base/logging.h"
#include "src/base/macros.h"
#include "src/base/overflowing-math.h"
#include "src/base/vector.h"
#include "src/codegen/cpu-features.h"
#include "src/codegen/machine-type.h"
#include "src/common/globals.h"
#include "src/flags/flags.h"
#include "src/utils/utils.h"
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

namespace v8::internal::wasm::test_run_wasm_simd_revec {

using RunWasmSimdTest = WasmExecutionTestBase;

void RunSimd256ConstTest(const std::array<uint8_t, kSimd128Size>& expected) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX) || !CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  uint8_t* memory = r.builder().AddMemoryElems<uint8_t>(32);
  uint8_t param1 = 0;
  constexpr uint8_t offset = 16;
  {
    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveOpcode<
                      compiler::turboshaft::Opcode::kSimd256Constant>);
    // Store in descending offset order so revectorization replaces both
    // 128-bit stores with a single 256-bit store (ascending order emits an
    // extra lower 128-bit store for OOB trap consistency and is not profitable
    // for standalone constant stores).
    r.Build({WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param1),
                                        WASM_SIMD_CONSTANT(expected)),
             WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param1),
                                 WASM_SIMD_CONSTANT(expected)),
             WASM_ONE});
  }
  CHECK_EQ(1, r.Call(0));
  for (size_t i = 0; i < expected.size(); i++) {
    CHECK_EQ(memory[i], expected[i]);
    CHECK_EQ(memory[i + 16], expected[i]);
  }
}

void RunSimd256ConstAscendingNotRevectorized(
    const std::array<uint8_t, kSimd128Size>& lo,
    const std::array<uint8_t, kSimd128Size>& hi) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX) || !CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  uint8_t* memory = r.builder().AddMemoryElems<uint8_t>(32);
  uint8_t param1 = 0;
  constexpr uint8_t offset = 16;
  {
    TSSimd256VerifyScope ts_scope(r.zone(),
                                  TSSimd256VerifyScope::VerifyHaveAnySimd256Op,
                                  ExpectedResult::kFail);
    r.Build(
        {WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param1), WASM_SIMD_CONSTANT(lo)),
         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param1),
                                    WASM_SIMD_CONSTANT(hi)),
         WASM_ONE});
  }
  CHECK_EQ(1, r.Call(0));
  for (size_t i = 0; i < kSimd128Size; i++) {
    CHECK_EQ(memory[i], lo[i]);
    CHECK_EQ(memory[i + 16], hi[i]);
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_S256ConstAscendingNotRevectorized) {
  std::array<uint8_t, kSimd128Size> zero = {0};
  RunSimd256ConstAscendingNotRevectorized(zero, zero);

  std::array<uint8_t, kSimd128Size> lo;
  std::array<uint8_t, kSimd128Size> hi;
  for (size_t i = 0; i < kSimd128Size; i++) {
    lo[i] = static_cast<uint8_t>(i);
    hi[i] = static_cast<uint8_t>(i + 16);
  }
  RunSimd256ConstAscendingNotRevectorized(lo, hi);

  // Combining a descending constant store pair (save = 1) with an ascending
  // constant store pair (save = 0, cost = 1 from lane-0 extract for the first
  // store) yields save == cost and must not revectorize. This pins down
  // excluding Simd128Constant from save++, checking lane 0 on x64, and
  // counting ascending first-store extracts in DecideVectorize().
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX) || !CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  uint8_t* memory = r.builder().AddMemoryElems<uint8_t>(64);
  uint8_t param1 = 0;
  {
    TSSimd256VerifyScope ts_scope(r.zone(),
                                  TSSimd256VerifyScope::VerifyHaveAnySimd256Op,
                                  ExpectedResult::kFail);
    r.Build(
        {WASM_SIMD_STORE_MEM_OFFSET(48, WASM_LOCAL_GET(param1),
                                    WASM_SIMD_CONSTANT(hi)),
         WASM_SIMD_STORE_MEM_OFFSET(32, WASM_LOCAL_GET(param1),
                                    WASM_SIMD_CONSTANT(lo)),
         WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param1), WASM_SIMD_CONSTANT(lo)),
         WASM_SIMD_STORE_MEM_OFFSET(16, WASM_LOCAL_GET(param1),
                                    WASM_SIMD_CONSTANT(hi)),
         WASM_ONE});
  }
  CHECK_EQ(1, r.Call(0));
  for (size_t i = 0; i < kSimd128Size; i++) {
    CHECK_EQ(memory[i], lo[i]);
    CHECK_EQ(memory[i + 16], hi[i]);
    CHECK_EQ(memory[i + 32], lo[i]);
    CHECK_EQ(memory[i + 48], hi[i]);
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_S256SplatAscendingNotRevectorized) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX) || !CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  int32_t* memory = r.builder().AddMemoryElems<int32_t>(8);
  uint8_t param1 = 0;
  {
    TSSimd256VerifyScope ts_scope(r.zone(),
                                  TSSimd256VerifyScope::VerifyHaveAnySimd256Op,
                                  ExpectedResult::kFail);
    r.Build({WASM_SIMD_STORE_MEM(WASM_ZERO,
                                 WASM_SIMD_I32x4_SPLAT(WASM_LOCAL_GET(param1))),
             WASM_SIMD_STORE_MEM_OFFSET(
                 16, WASM_ZERO, WASM_SIMD_I32x4_SPLAT(WASM_LOCAL_GET(param1))),
             WASM_ONE});
  }
  CHECK_EQ(1, r.Call(42));
  for (int i = 0; i < 8; ++i) {
    CHECK_EQ(42, r.builder().ReadMemory(&memory[i]));
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_S256Const) {
  // All zeroes
  std::array<uint8_t, kSimd128Size> expected = {0};
  RunSimd256ConstTest(expected);

  // All ones
  for (int i = 0; i < kSimd128Size; i++) {
    expected[i] = 0xff;
  }
  RunSimd256ConstTest(expected);

  // Test for generic constant
  for (int i = 0; i < kSimd128Size; i++) {
    expected[i] = i;
  }
  RunSimd256ConstTest(expected);

  // Keep the first 4 lanes as 0, set the remaining ones.
  for (int i = 0; i < 4; i++) {
    expected[i] = 0;
  }
  for (int i = 4; i < kSimd128Size; i++) {
    expected[i] = i;
  }
  RunSimd256ConstTest(expected);

  // Check sign extension logic used to pack int32s into int64.
  expected = {0};
  // Set the top bit of lane 3 (top bit of first int32), the rest can be 0.
  expected[3] = 0x80;
  RunSimd256ConstTest(expected);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_ExtractF128) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX) || !CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int64_t, int32_t, int32_t, int32_t> r(
      TestExecutionTier::kTurbofan);
  int64_t* memory = r.builder().AddMemoryElems<int64_t>(12);
  // Add two 256 bit vectors a and b, store the result in c and return the sum
  // of all the int64 elements in c:
  //   simd128 *a,*b,*c,*d;
  //   *c = *a + *b;
  //   *(c+1) = *(a+1) + *(b+1);
  //   *d = *c + *(c+1);
  //   return LANE(d, 0) + LANE(d,1);
  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t param3 = 2;
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  uint8_t temp3 = r.AllocateLocal(kWasmS128);
  constexpr uint8_t offset = 16;
  {
    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveOpcode<
                      compiler::turboshaft::Opcode::kSimd256Extract128Lane>);
    r.Build(
        {WASM_LOCAL_SET(temp1, WASM_SIMD_BINOP(
                                   kExprI64x2Add,
                                   WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1)),
                                   WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param2)))),
         WASM_LOCAL_SET(
             temp2,
             WASM_SIMD_BINOP(
                 kExprI64x2Add,
                 WASM_SIMD_LOAD_MEM_OFFSET(offset, WASM_LOCAL_GET(param1)),
                 WASM_SIMD_LOAD_MEM_OFFSET(offset, WASM_LOCAL_GET(param2)))),
         WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param3), WASM_LOCAL_GET(temp1)),
         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param3),
                                    WASM_LOCAL_GET(temp2)),
         WASM_LOCAL_SET(temp3,
                        WASM_SIMD_BINOP(kExprI64x2Add, WASM_LOCAL_GET(temp1),
                                        WASM_LOCAL_GET(temp2))),
         WASM_I64_ADD(WASM_SIMD_I64x2_EXTRACT_LANE(0, WASM_LOCAL_GET(temp3)),
                      WASM_SIMD_I64x2_EXTRACT_LANE(1, WASM_LOCAL_GET(temp3)))});
  }
  for (int64_t x : compiler::ValueHelper::GetVector<int64_t>()) {
    for (int64_t y : compiler::ValueHelper::GetVector<int64_t>()) {
      for (int i = 0; i < 4; i++) {
        r.builder().WriteMemory(&memory[i], x);
        r.builder().WriteMemory(&memory[i + 4], y);
      }
      int64_t expected = base::AddWithWraparound(x, y);
      CHECK_EQ(r.Call(0, 32, 64), expected * 4);
      for (int i = 0; i < 4; i++) {
        CHECK_EQ(expected, memory[i + 8]);
      }
    }
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F32x8Abs) {
  RunF32x8UnOpRevecTest(kExprF32x4Abs, std::abs);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F32x8Neg) {
  RunF32x8UnOpRevecTest(kExprF32x4Neg, Negate);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F32x8Sqrt) {
  RunF32x8UnOpRevecTest(kExprF32x4Sqrt, std::sqrt);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F32x8Ceil) {
  RunF32x8UnOpRevecTest(kExprF32x4Ceil, ceilf);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F32x8Floor) {
  RunF32x8UnOpRevecTest(kExprF32x4Floor, floorf);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F32x8Trunc) {
  RunF32x8UnOpRevecTest(kExprF32x4Trunc, truncf);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F32x8NearestInt) {
  RunF32x8UnOpRevecTest(kExprF32x4NearestInt, nearbyintf);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F32x8Add) {
  RunF32x8BinOpRevecTest(kExprF32x4Add, Add);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F32x8Sub) {
  RunF32x8BinOpRevecTest(kExprF32x4Sub, Sub);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F32x8Mul) {
  RunF32x8BinOpRevecTest(kExprF32x4Mul, Mul);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F32x8Div) {
  RunF32x8BinOpRevecTest(kExprF32x4Div, base::Divide);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F32x8Min) {
  RunF32x8BinOpRevecTest(kExprF32x4Min, JSMin);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F32x8Max) {
  RunF32x8BinOpRevecTest(kExprF32x4Max, JSMax);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F32x8Pmin) {
  RunF32x8BinOpRevecTest(kExprF32x4Pmin, Minimum);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F32x8Pmax) {
  RunF32x8BinOpRevecTest(kExprF32x4Pmax, Maximum);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F32x8Eq) {
  RunF32x8CompareOpRevecTest(kExprF32x4Eq, Equal);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F32x8Ne) {
  RunF32x8CompareOpRevecTest(kExprF32x4Ne, NotEqual);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F32x8Lt) {
  RunF32x8CompareOpRevecTest(kExprF32x4Lt, Less);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F32x8Le) {
  RunF32x8CompareOpRevecTest(kExprF32x4Le, LessEqual);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I64x4Shl) {
  RunI64x4ShiftOpRevecTest(kExprI64x2Shl, LogicalShiftLeft);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I64x4ShrU) {
  RunI64x4ShiftOpRevecTest(kExprI64x2ShrU, LogicalShiftRight);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I64x4Add) {
  RunI64x4BinOpRevecTest(kExprI64x2Add, base::AddWithWraparound);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I64x4Sub) {
  RunI64x4BinOpRevecTest(kExprI64x2Sub, base::SubWithWraparound);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I64x4Mul) {
  RunI64x4BinOpRevecTest(kExprI64x2Mul, base::MulWithWraparound);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I64x4Eq) {
  RunI64x4BinOpRevecTest(kExprI64x2Eq, Equal);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I64x4Ne) {
  RunI64x4BinOpRevecTest(kExprI64x2Ne, NotEqual);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I64x4GtS) {
  RunI64x4BinOpRevecTest(kExprI64x2GtS, Greater);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I64x4GeS) {
  RunI64x4BinOpRevecTest(kExprI64x2GeS, GreaterEqual);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F64x4Abs) {
  RunF64x4UnOpRevecTest(kExprF64x2Abs, std::abs);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F64x4Neg) {
  RunF64x4UnOpRevecTest(kExprF64x2Neg, Negate);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F64x4Sqrt) {
  RunF64x4UnOpRevecTest(kExprF64x2Sqrt, std::sqrt);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F64x4Add) {
  RunF64x4BinOpRevecTest(kExprF64x2Add, Add);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F64x4Sub) {
  RunF64x4BinOpRevecTest(kExprF64x2Sub, Sub);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F64x4Mul) {
  RunF64x4BinOpRevecTest(kExprF64x2Mul, Mul);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F64x4Div) {
  RunF64x4BinOpRevecTest(kExprF64x2Div, base::Divide);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F64x4Min) {
  RunF64x4BinOpRevecTest(kExprF64x2Min, JSMin);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F64x4Max) {
  RunF64x4BinOpRevecTest(kExprF64x2Max, JSMax);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F64x4Pmin) {
  RunF64x4BinOpRevecTest(kExprF64x2Pmin, Minimum);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F64x4Pmax) {
  RunF64x4BinOpRevecTest(kExprF64x2Pmax, Maximum);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F64x4Eq) {
  RunF64x4CompareOpRevecTest(kExprF64x2Eq, Equal);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F64x4Ne) {
  RunF64x4CompareOpRevecTest(kExprF64x2Ne, NotEqual);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F64x4Lt) {
  RunF64x4CompareOpRevecTest(kExprF64x2Lt, Less);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F64x4Le) {
  RunF64x4CompareOpRevecTest(kExprF64x2Le, LessEqual);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I32x8SConvertF32x8) {
  RunI32x8ConvertF32x8RevecTest<int32_t>(kExprI32x4SConvertF32x4, ConvertToInt);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I32x8UConvertF32x8) {
  RunI32x8ConvertF32x8RevecTest<uint32_t>(kExprI32x4UConvertF32x4,
                                          ConvertToInt);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F32x8SConvertI32x8) {
  RunF32x8ConvertI32x8RevecTest<int32_t>(kExprF32x4SConvertI32x4);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F32x8UConvertI32x8) {
  RunF32x8ConvertI32x8RevecTest<uint32_t>(kExprF32x4UConvertI32x4);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I64x4SConvertI32x4) {
  RunIntExtensionRevecTest<int32_t, int64_t>(
      kExprI64x2SConvertI32x4Low, kExprI64x2SConvertI32x4High, kExprI32x4Splat);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I64x4UConvertI32x4) {
  RunIntExtensionRevecTest<uint32_t, uint64_t>(
      kExprI64x2UConvertI32x4Low, kExprI64x2UConvertI32x4High, kExprI32x4Splat);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I32x8SConvertI16x8) {
  RunIntExtensionRevecTest<int16_t, int32_t>(
      kExprI32x4SConvertI16x8Low, kExprI32x4SConvertI16x8High, kExprI16x8Splat);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I32x8UConvertI16x8) {
  RunIntExtensionRevecTest<uint16_t, uint32_t>(
      kExprI32x4UConvertI16x8Low, kExprI32x4UConvertI16x8High, kExprI16x8Splat);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I16x16SConvertI8x16) {
  RunIntExtensionRevecTest<int8_t, int16_t>(
      kExprI16x8SConvertI8x16Low, kExprI16x8SConvertI8x16High, kExprI8x16Splat);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I16x16UConvertI8x16) {
  RunIntExtensionRevecTest<uint8_t, uint16_t>(
      kExprI16x8UConvertI8x16Low, kExprI16x8UConvertI8x16High, kExprI8x16Splat);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I32x8Neg) {
  RunI32x8UnOpRevecTest(kExprI32x4Neg, base::NegateWithWraparound);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I32x8Abs) {
  RunI32x8UnOpRevecTest(kExprI32x4Abs, std::abs);
}

template <typename Narrow, typename Wide>
void RunExtAddPairwiseRevecTest(WasmOpcode ext_add_pairwise) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  // [intput1(128bit)|intput2(128bit)|output(256bit)]
  Narrow* memory =
      r.builder().AddMemoryElems<Narrow>(kSimd128Size / sizeof(Narrow) * 4);
  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  constexpr uint8_t offset = 16;
  {
    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveOpcode<
                      compiler::turboshaft::Opcode::kSimd256Unary>);
    r.Build({WASM_LOCAL_SET(temp1, WASM_SIMD_UNOP(ext_add_pairwise,
                                                  WASM_SIMD_LOAD_MEM(
                                                      WASM_LOCAL_GET(param1)))),
             WASM_LOCAL_SET(
                 temp2, WASM_SIMD_UNOP(ext_add_pairwise,
                                       WASM_SIMD_LOAD_MEM_OFFSET(
                                           offset, WASM_LOCAL_GET(param1)))),
             WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param2), WASM_LOCAL_GET(temp1)),
             WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param2),
                                        WASM_LOCAL_GET(temp2)),
             WASM_ONE});
  }
  for (Narrow x : compiler::ValueHelper::GetVector<Narrow>()) {
    for (int i = 0; i < static_cast<int>(kSimd128Size / sizeof(Narrow) * 2);
         i++) {
      r.builder().WriteMemory(&memory[i], x);
    }
    r.Call(0, 32);
    Wide expected = AddLong<Wide>(x, x);
    for (int i = 0; i < static_cast<int>(kSimd128Size / sizeof(Wide) * 2);
         i++) {
      CHECK_EQ(memcmp((const void*)&expected,
                      &memory[kSimd128Size / sizeof(Narrow) * 2 + i * 2], 2),
               0);
    }
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I16x16ExtAddPairwiseI8x32S) {
  RunExtAddPairwiseRevecTest<int8_t, int16_t>(kExprI16x8ExtAddPairwiseI8x16S);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I16x16ExtAddPairwiseI8x32U) {
  RunExtAddPairwiseRevecTest<uint8_t, uint16_t>(kExprI16x8ExtAddPairwiseI8x16U);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I32x8ExtAddPairwiseI16x16S) {
  RunExtAddPairwiseRevecTest<int16_t, int32_t>(kExprI32x4ExtAddPairwiseI16x8S);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I32x8ExtAddPairwiseI16x16U) {
  RunExtAddPairwiseRevecTest<uint16_t, uint32_t>(
      kExprI32x4ExtAddPairwiseI16x8U);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_S256Not) {
  RunI32x8UnOpRevecTest(kExprS128Not, BitwiseNot);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_S256And) {
  RunI32x8BinOpRevecTest(kExprS128And, BitwiseAnd);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_S256Or) {
  RunI32x8BinOpRevecTest(kExprS128Or, BitwiseOr);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_S256Xor) {
  RunI32x8BinOpRevecTest(kExprS128Xor, BitwiseXor);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_S256AndNot) {
  RunI32x8BinOpRevecTest(kExprS128AndNot, BitwiseAndNot);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_S256Select) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX) || !CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t, int32_t, int32_t, int32_t, int32_t> r(
      TestExecutionTier::kTurbofan);
  int32_t* memory = r.builder().AddMemoryElems<int32_t>(32);
  // Build fn perform bitwise selection on two 256 bit vectors a and b, mask c,
  // store the result in d:
  //   simd128 *a,*b,*c,*d;
  //   *d = select(*a, *b, *c);
  //   *(d+1) = select(*(a+1), *(b+1), *(c+1))
  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t param3 = 2;
  uint8_t param4 = 3;
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  constexpr uint8_t offset = 16;

  {
    TSSimd256VerifyScope ts_scope(
        r.zone(),
        TSSimd256VerifyScope::VerifyHaveOpWithKind<
            compiler::turboshaft::Simd256TernaryOp,
            compiler::turboshaft::Simd256TernaryOp::Kind::kS256Select>);
    r.Build(
        {WASM_LOCAL_SET(
             temp1,
             WASM_SIMD_SELECT(32x4, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1)),
                              WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param2)),
                              WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param3)))),
         WASM_LOCAL_SET(
             temp2,
             WASM_SIMD_SELECT(
                 32x4,
                 WASM_SIMD_LOAD_MEM_OFFSET(offset, WASM_LOCAL_GET(param1)),
                 WASM_SIMD_LOAD_MEM_OFFSET(offset, WASM_LOCAL_GET(param2)),
                 WASM_SIMD_LOAD_MEM_OFFSET(offset, WASM_LOCAL_GET(param3)))),
         WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param4), WASM_LOCAL_GET(temp1)),
         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param4),
                                    WASM_LOCAL_GET(temp2)),
         WASM_ONE});
  }
  for (auto x : compiler::ValueHelper::GetVector<int32_t>()) {
    for (auto y : compiler::ValueHelper::GetVector<int32_t>()) {
      for (auto z : compiler::ValueHelper::GetVector<int32_t>()) {
        for (int i = 0; i < 4; i++) {
          r.builder().WriteMemory(&memory[i], x);
          r.builder().WriteMemory(&memory[i + 4], x);
          r.builder().WriteMemory(&memory[i + 8], y);
          r.builder().WriteMemory(&memory[i + 12], y);
          r.builder().WriteMemory(&memory[i + 16], z);
          r.builder().WriteMemory(&memory[i + 20], z);
        }
        CHECK_EQ(1, r.Call(0, 32, 64, 96));
        int32_t expected = BitwiseSelect(x, y, z);
        for (int i = 0; i < 4; i++) {
          CHECK_EQ(expected, memory[i + 24]);
          CHECK_EQ(expected, memory[i + 28]);
        }
      }
    }
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I32x8Add) {
  RunI32x8BinOpRevecTest(kExprI32x4Add, base::AddWithWraparound);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I32x8Sub) {
  RunI32x8BinOpRevecTest(kExprI32x4Sub, base::SubWithWraparound);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I32x8Mul) {
  RunI32x8BinOpRevecTest(kExprI32x4Mul, base::MulWithWraparound);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I32x8MinS) {
  RunI32x8BinOpRevecTest(kExprI32x4MinS, Minimum);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I32x8MinU) {
  RunI32x8BinOpRevecTest(kExprI32x4MinU, UnsignedMinimum);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I32x8MaxS) {
  RunI32x8BinOpRevecTest(kExprI32x4MaxS, Maximum);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I32x8MaxU) {
  RunI32x8BinOpRevecTest(kExprI32x4MaxU, UnsignedMaximum);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I32x8Eq) {
  RunI32x8BinOpRevecTest(kExprI32x4Eq, Equal);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I32x8Ne) {
  RunI32x8BinOpRevecTest(kExprI32x4Ne, NotEqual);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I32x8GtS) {
  RunI32x8BinOpRevecTest(kExprI32x4GtS, Greater);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I32x8GtU) {
  RunI32x8BinOpRevecTest<uint32_t>(kExprI32x4GtU, UnsignedGreater);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I32x8GeS) {
  RunI32x8BinOpRevecTest(kExprI32x4GeS, GreaterEqual);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I32x8GeU) {
  RunI32x8BinOpRevecTest<uint32_t>(kExprI32x4GeU, UnsignedGreaterEqual);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I32x8Shl) {
  RunI32x8ShiftOpRevecTest(kExprI32x4Shl, LogicalShiftLeft);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I32x8ShrS) {
  RunI32x8ShiftOpRevecTest(kExprI32x4ShrS, ArithmeticShiftRight);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I32x8ShrU) {
  RunI32x8ShiftOpRevecTest(kExprI32x4ShrU, LogicalShiftRight);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I16x16Neg) {
  RunI16x16UnOpRevecTest(kExprI16x8Neg, base::NegateWithWraparound);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I16x16Abs) {
  RunI16x16UnOpRevecTest(kExprI16x8Abs, Abs);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I16x16Add) {
  RunI16x16BinOpRevecTest(kExprI16x8Add, base::AddWithWraparound);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I16x16Sub) {
  RunI16x16BinOpRevecTest(kExprI16x8Sub, base::SubWithWraparound);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I16x16Mul) {
  RunI16x16BinOpRevecTest(kExprI16x8Mul, base::MulWithWraparound);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I16x16AddSatS) {
  RunI16x16BinOpRevecTest<int16_t>(kExprI16x8AddSatS, SaturateAdd);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I16x16SubSatS) {
  RunI16x16BinOpRevecTest<int16_t>(kExprI16x8SubSatS, SaturateSub);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I16x16AddSatU) {
  RunI16x16BinOpRevecTest<uint16_t>(kExprI16x8AddSatU, SaturateAdd);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I16x16SubSatU) {
  RunI16x16BinOpRevecTest<uint16_t>(kExprI16x8SubSatU, SaturateSub);
}

TEST_F(RunWasmSimdTest, WasmTurbofan_I16x16Eq) {
  RunI16x16BinOpRevecTest(kExprI16x8Eq, Equal);
}

TEST_F(RunWasmSimdTest, WasmTurbofan_I16x16Ne) {
  RunI16x16BinOpRevecTest(kExprI16x8Ne, NotEqual);
}

TEST_F(RunWasmSimdTest, WasmTurbofan_I16x16GtS) {
  RunI16x16BinOpRevecTest(kExprI16x8GtS, Greater);
}

TEST_F(RunWasmSimdTest, WasmTurbofan_I16x16GtU) {
  RunI16x16BinOpRevecTest<uint16_t>(kExprI16x8GtU, UnsignedGreater);
}

TEST_F(RunWasmSimdTest, WasmTurbofan_I16x16GeS) {
  RunI16x16BinOpRevecTest(kExprI16x8GeS, GreaterEqual);
}

TEST_F(RunWasmSimdTest, WasmTurbofan_I16x16GeU) {
  RunI16x16BinOpRevecTest<uint16_t>(kExprI16x8GeU, UnsignedGreaterEqual);
}

TEST_F(RunWasmSimdTest, WasmTurbofan_I16x16MinS) {
  RunI16x16BinOpRevecTest(kExprI16x8MinS, Minimum);
}

TEST_F(RunWasmSimdTest, WasmTurbofan_I16x16MinU) {
  RunI16x16BinOpRevecTest(kExprI16x8MinU, UnsignedMinimum);
}

TEST_F(RunWasmSimdTest, WasmTurbofan_I16x16MaxS) {
  RunI16x16BinOpRevecTest(kExprI16x8MaxS, Maximum);
}

TEST_F(RunWasmSimdTest, WasmTurbofan_I16x16MaxU) {
  RunI16x16BinOpRevecTest(kExprI16x8MaxU, UnsignedMaximum);
}

TEST_F(RunWasmSimdTest, WasmTurbofan_I16x16RoundingAverageU) {
  RunI16x16BinOpRevecTest<uint16_t>(kExprI16x8RoundingAverageU,
                                    RoundingAverageUnsigned);
}

namespace {

bool IsLowHalfExtMulOp(WasmOpcode opcode) {
  switch (opcode) {
    case kExprI16x8ExtMulLowI8x16S:
    case kExprI16x8ExtMulLowI8x16U:
    case kExprI32x4ExtMulLowI16x8S:
    case kExprI32x4ExtMulLowI16x8U:
    case kExprI64x2ExtMulLowI32x4S:
    case kExprI64x2ExtMulLowI32x4U:
      return true;
    case kExprI16x8ExtMulHighI8x16S:
    case kExprI16x8ExtMulHighI8x16U:
    case kExprI32x4ExtMulHighI16x8S:
    case kExprI32x4ExtMulHighI16x8U:
    case kExprI64x2ExtMulHighI32x4S:
    case kExprI64x2ExtMulHighI32x4U:
      return false;

    default:
      UNREACHABLE();
  }
}

}  // namespace

template <typename S, typename T,
          typename compiler::turboshaft::Opcode revec_opcode,
          typename OpType = T (*)(S, S)>
void RunExtMulRevecTest(WasmOpcode opcode_low, WasmOpcode opcode_high,
                        OpType expected_op,
                        ExpectedResult revec_result = ExpectedResult::kPass) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX) || !CpuFeatures::IsSupported(AVX2)) return;
  static_assert(sizeof(T) == 2 * sizeof(S),
                "the element size of dst vector must be twice of src vector in "
                "extended integer multiplication");
  WasmRunner<int32_t, int32_t, int32_t, int32_t> r(
      TestExecutionTier::kTurbofan);

  // Build fn perform extmul on two 128 bit vectors a and b, store the result in
  // c and d:
  // v128 a = v128.load(param1);
  // v128 b = v128.load(param2);
  // v128 c = v128.not(v128.not(opcode1(a, b)));
  // v128 d = v128.not(v128.not(opcode2(a, b)));
  // v128.store(param3, c);
  // v128.store(param3 + 16, d);
  // Where opcode1 and opcode2 are extended integer multiplication opcodes, the
  // two v128.not are used to make sure revec is beneficial in revec cost
  // estimation steps.
  uint32_t count = 4 * kSimd128Size / sizeof(S);
  S* memory = r.builder().AddMemoryElems<S>(count);
  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t param3 = 2;
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  uint8_t temp3 = r.AllocateLocal(kWasmS128);
  uint8_t temp4 = r.AllocateLocal(kWasmS128);
  constexpr uint8_t offset = 16;

  {
    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveOpcode<revec_opcode>,
        revec_result);
    r.Build({WASM_LOCAL_SET(temp1, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1))),
             WASM_LOCAL_SET(temp2, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param2))),
             WASM_LOCAL_SET(temp3,
                            WASM_SIMD_BINOP(opcode_low, WASM_LOCAL_GET(temp1),
                                            WASM_LOCAL_GET(temp2))),
             WASM_LOCAL_SET(
                 temp3, WASM_SIMD_UNOP(kExprS128Not,
                                       WASM_SIMD_UNOP(kExprS128Not,
                                                      WASM_LOCAL_GET(temp3)))),
             WASM_LOCAL_SET(temp4,
                            WASM_SIMD_BINOP(opcode_high, WASM_LOCAL_GET(temp1),
                                            WASM_LOCAL_GET(temp2))),
             WASM_LOCAL_SET(
                 temp4, WASM_SIMD_UNOP(kExprS128Not,
                                       WASM_SIMD_UNOP(kExprS128Not,
                                                      WASM_LOCAL_GET(temp4)))),
             WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param3), WASM_LOCAL_GET(temp3)),
             WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param3),
                                        WASM_LOCAL_GET(temp4)),
             WASM_ONE});
  }

  constexpr uint32_t lanes = kSimd128Size / sizeof(S);
  for (S x : compiler::ValueHelper::GetVector<S>()) {
    for (S y : compiler::ValueHelper::GetVector<S>()) {
      for (uint32_t i = 0; i < lanes / 2; i++) {
        r.builder().WriteMemory(&memory[i], x);
        r.builder().WriteMemory(&memory[i + lanes / 2], y);
        r.builder().WriteMemory(&memory[i + lanes], y);
        r.builder().WriteMemory(&memory[i + lanes + lanes / 2], y);
      }
      r.Call(0, 16, 32);
      T expected_low = expected_op(x, y);
      T expected_high = expected_op(y, y);
      T* output = reinterpret_cast<T*>(memory + 2 * lanes);
      for (uint32_t i = 0; i < lanes / 2; i++) {
        CHECK_EQ(IsLowHalfExtMulOp(opcode_low) ? expected_low : expected_high,
                 output[i]);
        CHECK_EQ(IsLowHalfExtMulOp(opcode_high) ? expected_low : expected_high,
                 output[lanes / 2 + i]);
      }
    }
  }
}

// (low, high) extmul, revec to simd256 extmul, revec succeed.
// (low, low) extmul, force pack, revec succeed.
// (high, high) extmul, force pack, revec succeed.
// (high, low) extmul, revec failed, not
// supported yet.
TEST_F(RunWasmSimdTest, RunWasmTurbofan_ForcePackExtMul) {
  // 8x16 to 16x8.
  RunExtMulRevecTest<int8_t, int16_t,
                     compiler::turboshaft::Opcode::kSimd256Binop>(
      kExprI16x8ExtMulLowI8x16S, kExprI16x8ExtMulHighI8x16S, MultiplyLong);
  RunExtMulRevecTest<int8_t, int16_t,
                     compiler::turboshaft::Opcode::kSimdPack128To256>(
      kExprI16x8ExtMulLowI8x16S, kExprI16x8ExtMulLowI8x16S, MultiplyLong);
  RunExtMulRevecTest<int8_t, int16_t,
                     compiler::turboshaft::Opcode::kSimdPack128To256>(
      kExprI16x8ExtMulHighI8x16S, kExprI16x8ExtMulHighI8x16S, MultiplyLong);
  RunExtMulRevecTest<int8_t, int16_t,
                     compiler::turboshaft::Opcode::kSimdPack128To256>(
      kExprI16x8ExtMulHighI8x16S, kExprI16x8ExtMulLowI8x16S, MultiplyLong,
      ExpectedResult::kFail);
  RunExtMulRevecTest<uint8_t, uint16_t,
                     compiler::turboshaft::Opcode::kSimd256Binop>(
      kExprI16x8ExtMulLowI8x16U, kExprI16x8ExtMulHighI8x16U, MultiplyLong);
  RunExtMulRevecTest<uint8_t, uint16_t,
                     compiler::turboshaft::Opcode::kSimdPack128To256>(
      kExprI16x8ExtMulLowI8x16U, kExprI16x8ExtMulLowI8x16U, MultiplyLong);
  RunExtMulRevecTest<uint8_t, uint16_t,
                     compiler::turboshaft::Opcode::kSimdPack128To256>(
      kExprI16x8ExtMulHighI8x16U, kExprI16x8ExtMulHighI8x16U, MultiplyLong);
  RunExtMulRevecTest<uint8_t, uint16_t,
                     compiler::turboshaft::Opcode::kSimdPack128To256>(
      kExprI16x8ExtMulHighI8x16U, kExprI16x8ExtMulLowI8x16U, MultiplyLong,
      ExpectedResult::kFail);

  // 16x8 to 32x4.
  RunExtMulRevecTest<int16_t, int32_t,
                     compiler::turboshaft::Opcode::kSimd256Binop>(
      kExprI32x4ExtMulLowI16x8S, kExprI32x4ExtMulHighI16x8S, MultiplyLong);
  RunExtMulRevecTest<int16_t, int32_t,
                     compiler::turboshaft::Opcode::kSimdPack128To256>(
      kExprI32x4ExtMulLowI16x8S, kExprI32x4ExtMulLowI16x8S, MultiplyLong);
  RunExtMulRevecTest<int16_t, int32_t,
                     compiler::turboshaft::Opcode::kSimdPack128To256>(
      kExprI32x4ExtMulHighI16x8S, kExprI32x4ExtMulHighI16x8S, MultiplyLong);
  RunExtMulRevecTest<int16_t, int32_t,
                     compiler::turboshaft::Opcode::kSimdPack128To256>(
      kExprI32x4ExtMulHighI16x8S, kExprI32x4ExtMulLowI16x8S, MultiplyLong,
      ExpectedResult::kFail);
  RunExtMulRevecTest<uint16_t, uint32_t,
                     compiler::turboshaft::Opcode::kSimd256Binop>(
      kExprI32x4ExtMulLowI16x8U, kExprI32x4ExtMulHighI16x8U, MultiplyLong);
  RunExtMulRevecTest<uint16_t, uint32_t,
                     compiler::turboshaft::Opcode::kSimdPack128To256>(
      kExprI32x4ExtMulLowI16x8U, kExprI32x4ExtMulLowI16x8U, MultiplyLong);
  RunExtMulRevecTest<uint16_t, uint32_t,
                     compiler::turboshaft::Opcode::kSimdPack128To256>(
      kExprI32x4ExtMulHighI16x8U, kExprI32x4ExtMulHighI16x8U, MultiplyLong);
  RunExtMulRevecTest<uint16_t, uint32_t,
                     compiler::turboshaft::Opcode::kSimdPack128To256>(
      kExprI32x4ExtMulHighI16x8U, kExprI32x4ExtMulLowI16x8U, MultiplyLong,
      ExpectedResult::kFail);

  // 32x4 to 64x2.
  RunExtMulRevecTest<int32_t, int64_t,
                     compiler::turboshaft::Opcode::kSimd256Binop>(
      kExprI64x2ExtMulLowI32x4S, kExprI64x2ExtMulHighI32x4S, MultiplyLong);
  RunExtMulRevecTest<int32_t, int64_t,
                     compiler::turboshaft::Opcode::kSimdPack128To256>(
      kExprI64x2ExtMulLowI32x4S, kExprI64x2ExtMulLowI32x4S, MultiplyLong);
  RunExtMulRevecTest<int32_t, int64_t,
                     compiler::turboshaft::Opcode::kSimdPack128To256>(
      kExprI64x2ExtMulHighI32x4S, kExprI64x2ExtMulHighI32x4S, MultiplyLong);
  RunExtMulRevecTest<int32_t, int64_t,
                     compiler::turboshaft::Opcode::kSimdPack128To256>(
      kExprI64x2ExtMulHighI32x4S, kExprI64x2ExtMulLowI32x4S, MultiplyLong,
      ExpectedResult::kFail);
  RunExtMulRevecTest<uint32_t, uint64_t,
                     compiler::turboshaft::Opcode::kSimd256Binop>(
      kExprI64x2ExtMulLowI32x4U, kExprI64x2ExtMulHighI32x4U, MultiplyLong);
  RunExtMulRevecTest<uint32_t, uint64_t,
                     compiler::turboshaft::Opcode::kSimdPack128To256>(
      kExprI64x2ExtMulLowI32x4U, kExprI64x2ExtMulLowI32x4U, MultiplyLong);
  RunExtMulRevecTest<uint32_t, uint64_t,
                     compiler::turboshaft::Opcode::kSimdPack128To256>(
      kExprI64x2ExtMulHighI32x4U, kExprI64x2ExtMulHighI32x4U, MultiplyLong);
  RunExtMulRevecTest<uint32_t, uint64_t,
                     compiler::turboshaft::Opcode::kSimdPack128To256>(
      kExprI64x2ExtMulHighI32x4U, kExprI64x2ExtMulLowI32x4U, MultiplyLong,
      ExpectedResult::kFail);
}

// Similar with RunExtMulRevecTest, but two stores share an extended integer
// multiplication op.
template <typename S, typename T,
          typename compiler::turboshaft::Opcode revec_opcode,
          typename OpType = T (*)(S, S)>
void RunExtMulRevecTestSplat(WasmOpcode opcode, OpType expected_op) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX) || !CpuFeatures::IsSupported(AVX2)) return;
  static_assert(sizeof(T) == 2 * sizeof(S),
                "the element size of dst vector must be twice of src vector in "
                "extended integer multiplication");
  WasmRunner<int32_t, int32_t, int32_t, int32_t> r(
      TestExecutionTier::kTurbofan);

  // Build fn perform extmul on two 128 bit vectors a and b, store the result in
  // d and e:
  // v128 a = v128.load(param1);
  // v128 b = v128.load(param2);
  // v128 c = opcode1(a, b)
  // v128 d = v128.not(v128.not(c));
  // v128 e = v128.not(v128.not(c));
  // v128.store(param3, d);
  // v128.store(param3 + 16, e);
  // Where opcode1 is an extended integer multiplication opcode, the two
  // v128.not are used to make sure revec is beneficial in revec cost estimation
  // steps.
  uint32_t count = 4 * kSimd128Size / sizeof(S);
  S* memory = r.builder().AddMemoryElems<S>(count);
  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t param3 = 2;
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  uint8_t temp3 = r.AllocateLocal(kWasmS128);
  uint8_t temp4 = r.AllocateLocal(kWasmS128);
  uint8_t temp5 = r.AllocateLocal(kWasmS128);
  constexpr uint8_t offset = 16;

  {
    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveOpcode<revec_opcode>,
        ExpectedResult::kPass);
    r.Build(
        {WASM_LOCAL_SET(temp1, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1))),
         WASM_LOCAL_SET(temp2, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param2))),
         WASM_LOCAL_SET(temp5, WASM_SIMD_BINOP(opcode, WASM_LOCAL_GET(temp1),
                                               WASM_LOCAL_GET(temp2))),
         WASM_LOCAL_SET(
             temp3, WASM_SIMD_UNOP(
                        kExprS128Not,
                        WASM_SIMD_UNOP(kExprS128Not, WASM_LOCAL_GET(temp5)))),
         WASM_LOCAL_SET(
             temp4, WASM_SIMD_UNOP(
                        kExprS128Not,
                        WASM_SIMD_UNOP(kExprS128Not, WASM_LOCAL_GET(temp5)))),
         WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param3), WASM_LOCAL_GET(temp3)),
         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param3),
                                    WASM_LOCAL_GET(temp4)),
         WASM_ONE});
  }

  constexpr uint32_t lanes = kSimd128Size / sizeof(S);
  for (S x : compiler::ValueHelper::GetVector<S>()) {
    for (S y : compiler::ValueHelper::GetVector<S>()) {
      for (uint32_t i = 0; i < lanes / 2; i++) {
        r.builder().WriteMemory(&memory[i], x);
        r.builder().WriteMemory(&memory[i + lanes / 2], y);
        r.builder().WriteMemory(&memory[i + lanes], y);
        r.builder().WriteMemory(&memory[i + lanes + lanes / 2], y);
      }
      r.Call(0, 16, 32);
      T expected_low = expected_op(x, y);
      T expected_high = expected_op(y, y);
      T* output = reinterpret_cast<T*>(memory + 2 * lanes);
      for (uint32_t i = 0; i < lanes; i++) {
        CHECK_EQ(IsLowHalfExtMulOp(opcode) ? expected_low : expected_high,
                 output[i]);
      }
    }
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_ForcePackExtMulSplat) {
  // 8x16 to 16x8.
  RunExtMulRevecTestSplat<int8_t, int16_t,
                          compiler::turboshaft::Opcode::kSimdPack128To256>(
      kExprI16x8ExtMulLowI8x16S, MultiplyLong);
  RunExtMulRevecTestSplat<int8_t, int16_t,
                          compiler::turboshaft::Opcode::kSimdPack128To256>(
      kExprI16x8ExtMulHighI8x16S, MultiplyLong);
  RunExtMulRevecTestSplat<uint8_t, uint16_t,
                          compiler::turboshaft::Opcode::kSimdPack128To256>(
      kExprI16x8ExtMulLowI8x16U, MultiplyLong);
  RunExtMulRevecTestSplat<uint8_t, uint16_t,
                          compiler::turboshaft::Opcode::kSimdPack128To256>(
      kExprI16x8ExtMulHighI8x16U, MultiplyLong);

  // 16x8 to 32x4.
  RunExtMulRevecTestSplat<int16_t, int32_t,
                          compiler::turboshaft::Opcode::kSimdPack128To256>(
      kExprI32x4ExtMulLowI16x8S, MultiplyLong);
  RunExtMulRevecTestSplat<int16_t, int32_t,
                          compiler::turboshaft::Opcode::kSimdPack128To256>(
      kExprI32x4ExtMulHighI16x8S, MultiplyLong);
  RunExtMulRevecTestSplat<uint16_t, uint32_t,
                          compiler::turboshaft::Opcode::kSimdPack128To256>(
      kExprI32x4ExtMulLowI16x8U, MultiplyLong);
  RunExtMulRevecTestSplat<uint16_t, uint32_t,
                          compiler::turboshaft::Opcode::kSimdPack128To256>(
      kExprI32x4ExtMulHighI16x8U, MultiplyLong);

  // 32x4 to 64x2.
  RunExtMulRevecTestSplat<int32_t, int64_t,
                          compiler::turboshaft::Opcode::kSimdPack128To256>(
      kExprI64x2ExtMulLowI32x4S, MultiplyLong);
  RunExtMulRevecTestSplat<int32_t, int64_t,
                          compiler::turboshaft::Opcode::kSimdPack128To256>(
      kExprI64x2ExtMulHighI32x4S, MultiplyLong);
  RunExtMulRevecTestSplat<uint32_t, uint64_t,
                          compiler::turboshaft::Opcode::kSimdPack128To256>(
      kExprI64x2ExtMulLowI32x4U, MultiplyLong);
  RunExtMulRevecTestSplat<uint32_t, uint64_t,
                          compiler::turboshaft::Opcode::kSimdPack128To256>(
      kExprI64x2ExtMulHighI32x4U, MultiplyLong);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_ExtMulContinuousLoadRevec) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX) || !CpuFeatures::IsSupported(AVX2)) return;

  WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);

  constexpr uint32_t lanes = kSimd128Size / sizeof(int8_t);
  int8_t* memory = r.builder().AddMemoryElems<int8_t>(lanes * 6);
  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t v1 = r.AllocateLocal(kWasmS128);
  uint8_t v2 = r.AllocateLocal(kWasmS128);
  uint8_t v3 = r.AllocateLocal(kWasmS128);
  uint8_t v4 = r.AllocateLocal(kWasmS128);
  uint8_t v5 = r.AllocateLocal(kWasmS128);
  uint8_t v6 = r.AllocateLocal(kWasmS128);
  constexpr uint8_t offset = 16;

  {
    TSSimd256VerifyScope ts_scope(
        r.zone(),
        TSSimd256VerifyScope::VerifyHaveOpcode<
            compiler::turboshaft::Opcode::kSimd256Extract128Lane>,
        ExpectedResult::kPass);
    // Simulates the clusterfuzz case:
    // v1 and v2 are sequentially loaded.
    // v3 and v4 use v1 and v2 sequentially and are stored sequentially,
    // naturally packing v1 and v2. v5 and v6 perform ExtMulLow / ExtMulHigh
    // using the naturally packed (v1, v2) pair and will create an extract node
    // as Simd128 input.
    r.Build(
        {WASM_LOCAL_SET(v1, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1))),
         WASM_LOCAL_SET(
             v2, WASM_SIMD_LOAD_MEM_OFFSET(offset, WASM_LOCAL_GET(param1))),
         WASM_LOCAL_SET(v3, WASM_SIMD_BINOP(kExprI16x8Add, WASM_LOCAL_GET(v1),
                                            WASM_LOCAL_GET(v1))),
         WASM_LOCAL_SET(v4, WASM_SIMD_BINOP(kExprI16x8Add, WASM_LOCAL_GET(v2),
                                            WASM_LOCAL_GET(v2))),
         WASM_LOCAL_SET(
             v5, WASM_SIMD_BINOP(kExprI16x8ExtMulLowI8x16S, WASM_LOCAL_GET(v1),
                                 WASM_LOCAL_GET(v2))),
         WASM_LOCAL_SET(
             v6, WASM_SIMD_BINOP(kExprI16x8ExtMulHighI8x16S, WASM_LOCAL_GET(v1),
                                 WASM_LOCAL_GET(v2))),

         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param2),
                                    WASM_LOCAL_GET(v4)),
         WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param2), WASM_LOCAL_GET(v3)),
         WASM_SIMD_STORE_MEM_OFFSET(offset * 3, WASM_LOCAL_GET(param2),
                                    WASM_LOCAL_GET(v6)),
         WASM_SIMD_STORE_MEM_OFFSET(offset * 2, WASM_LOCAL_GET(param2),
                                    WASM_LOCAL_GET(v5)),
         WASM_ONE});
  }

  for (int8_t x : compiler::ValueHelper::GetVector<int8_t>()) {
    for (int8_t y : compiler::ValueHelper::GetVector<int8_t>()) {
      for (uint32_t i = 0; i < lanes; i++) {
        r.builder().WriteMemory(&memory[i], x);          // v1
        r.builder().WriteMemory(&memory[i + lanes], y);  // v2
      }
      r.Call(0, 32);
      int16_t expected_low = MultiplyLong<int16_t>(x, y);
      int16_t expected_high = expected_low;
      int16_t* output = reinterpret_cast<int16_t*>(memory + lanes * 4);
      for (uint32_t i = 0; i < lanes / 2; i++) {
        CHECK_EQ(expected_low, output[i]);
        CHECK_EQ(expected_high, output[lanes / 2 + i]);
      }
    }
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I16x16Shl) {
  RunI16x16ShiftOpRevecTest(kExprI16x8Shl, LogicalShiftLeft);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I16x16ShrS) {
  RunI16x16ShiftOpRevecTest(kExprI16x8ShrS, ArithmeticShiftRight);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I16x16ShrU) {
  RunI16x16ShiftOpRevecTest(kExprI16x8ShrU, LogicalShiftRight);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I8x32Neg) {
  RunI8x32UnOpRevecTest(kExprI8x16Neg, base::NegateWithWraparound);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I8x32Abs) {
  RunI8x32UnOpRevecTest(kExprI8x16Abs, Abs);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I8x32Add) {
  RunI8x32BinOpRevecTest(kExprI8x16Add, base::AddWithWraparound);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I8x32Sub) {
  RunI8x32BinOpRevecTest(kExprI8x16Sub, base::SubWithWraparound);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I8x32AddSatS) {
  RunI8x32BinOpRevecTest<int8_t>(kExprI8x16AddSatS, SaturateAdd);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I8x32SubSatS) {
  RunI8x32BinOpRevecTest<int8_t>(kExprI8x16SubSatS, SaturateSub);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I8x32AddSatU) {
  RunI8x32BinOpRevecTest<uint8_t>(kExprI8x16AddSatU, SaturateAdd);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I8x32SubSatU) {
  RunI8x32BinOpRevecTest<uint8_t>(kExprI8x16SubSatU, SaturateSub);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I8x32Eq) {
  RunI8x32BinOpRevecTest(kExprI8x16Eq, Equal);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I8x32Ne) {
  RunI8x32BinOpRevecTest(kExprI8x16Ne, NotEqual);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I8x32GtS) {
  RunI8x32BinOpRevecTest(kExprI8x16GtS, Greater);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I8x32GtU) {
  RunI8x32BinOpRevecTest<uint8_t>(kExprI8x16GtU, UnsignedGreater);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I8x32GeS) {
  RunI8x32BinOpRevecTest(kExprI8x16GeS, GreaterEqual);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I8x32GeU) {
  RunI8x32BinOpRevecTest<uint8_t>(kExprI8x16GeU, UnsignedGreaterEqual);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I8x32MinS) {
  RunI8x32BinOpRevecTest(kExprI8x16MinS, Minimum);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I8x32MinU) {
  RunI8x32BinOpRevecTest(kExprI8x16MinU, UnsignedMinimum);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I8x32MaxS) {
  RunI8x32BinOpRevecTest(kExprI8x16MaxS, Maximum);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I8x32MaxU) {
  RunI8x32BinOpRevecTest(kExprI8x16MaxU, UnsignedMaximum);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I8x32RoundingAverageU) {
  RunI8x32BinOpRevecTest<uint8_t>(kExprI8x16RoundingAverageU,
                                  RoundingAverageUnsigned);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F32x4AddRevec) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<float, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  float* memory =
      r.builder().AddMemoryElems<float>(kWasmPageSize / sizeof(float));
  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  uint8_t temp3 = r.AllocateLocal(kWasmS128);
  uint8_t temp4 = r.AllocateLocal(kWasmS128);
  uint8_t temp5 = r.AllocateLocal(kWasmF32);
  uint8_t temp6 = r.AllocateLocal(kWasmF32);
  constexpr uint8_t offset = 16;

  {
    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveOpWithKind<
                      compiler::turboshaft::Simd256BinopOp,
                      compiler::turboshaft::Simd256BinopOp::Kind::kF32x8Add>);
    // Add a F32x8 vector by a constant vector and store the result to memory.
    r.Build({WASM_LOCAL_SET(temp1, WASM_SIMD_F32x4_SPLAT(WASM_F32(10.0f))),
             WASM_LOCAL_SET(temp2, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1))),
             WASM_LOCAL_SET(
                 temp3, WASM_SIMD_BINOP(kExprF32x4Add, WASM_LOCAL_GET(temp1),
                                        WASM_LOCAL_GET(temp2))),
             WASM_LOCAL_SET(temp2, WASM_SIMD_LOAD_MEM_OFFSET(
                                       offset, WASM_LOCAL_GET(param1))),
             WASM_LOCAL_SET(
                 temp4, WASM_SIMD_BINOP(kExprF32x4Add, WASM_LOCAL_GET(temp1),
                                        WASM_LOCAL_GET(temp2))),
             WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param2), WASM_LOCAL_GET(temp3)),
             WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param2),
                                        WASM_LOCAL_GET(temp4)),
             WASM_LOCAL_SET(temp5,
                            WASM_SIMD_F32x4_EXTRACT_LANE(
                                1, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param2)))),
             WASM_LOCAL_SET(temp6, WASM_SIMD_F32x4_EXTRACT_LANE(
                                       2, WASM_SIMD_LOAD_MEM_OFFSET(
                                              offset, WASM_LOCAL_GET(param2)))),
             WASM_BINOP(kExprF32Add, WASM_LOCAL_GET(temp5),
                        WASM_LOCAL_GET(temp6))});
  }
  r.builder().WriteMemory(&memory[1], 1.0f);
  r.builder().WriteMemory(&memory[6], 2.0f);
  CHECK_EQ(23.0f, r.Call(0, 32));
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_LoadStoreExtractRevec) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<float, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  float* memory =
      r.builder().AddMemoryElems<float>(kWasmPageSize / sizeof(float));
  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  uint8_t temp3 = r.AllocateLocal(kWasmF32);
  uint8_t temp4 = r.AllocateLocal(kWasmF32);
  constexpr uint8_t offset = 16;
  {
    TSSimd256VerifyScope ts_scope(r.zone());
    // Load a F32x8 vector, calculate the Abs and store the result to memory.
    r.Build(
        {WASM_LOCAL_SET(temp1, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1))),
         WASM_LOCAL_SET(
             temp2, WASM_SIMD_LOAD_MEM_OFFSET(offset, WASM_LOCAL_GET(param1))),
         WASM_SIMD_STORE_MEM(
             WASM_LOCAL_GET(param2),
             WASM_SIMD_UNOP(kExprF32x4Abs, WASM_LOCAL_GET(temp1))),
         WASM_SIMD_STORE_MEM_OFFSET(
             offset, WASM_LOCAL_GET(param2),
             WASM_SIMD_UNOP(kExprF32x4Abs, WASM_LOCAL_GET(temp2))),
         WASM_LOCAL_SET(temp3,
                        WASM_SIMD_F32x4_EXTRACT_LANE(
                            1, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param2)))),
         WASM_LOCAL_SET(temp4, WASM_SIMD_F32x4_EXTRACT_LANE(
                                   2, WASM_SIMD_LOAD_MEM_OFFSET(
                                          offset, WASM_LOCAL_GET(param2)))),
         WASM_BINOP(kExprF32Add,
                    WASM_BINOP(kExprF32Add, WASM_LOCAL_GET(temp3),
                               WASM_LOCAL_GET(temp4)),
                    WASM_SIMD_F32x4_EXTRACT_LANE(2, WASM_LOCAL_GET(temp2)))});
  }
  r.builder().WriteMemory(&memory[1], -1.0f);
  r.builder().WriteMemory(&memory[6], 2.0f);
  CHECK_EQ(5.0f, r.Call(0, 32));
}

#ifdef V8_TARGET_ARCH_X64
TEST_F(RunWasmSimdTest, RunWasmTurbofan_LoadStoreExtract2Revec) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<float, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  float* memory =
      r.builder().AddMemoryElems<float>(kWasmPageSize / sizeof(float));
  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  uint8_t temp3 = r.AllocateLocal(kWasmF32);
  constexpr uint8_t offset = 16;
  {
    TSSimd256VerifyScope ts_scope(r.zone());
    // Load two F32x4 vectors, calculate the Abs and store to memory. Sum up the
    // two F32x4 vectors from both temp and memory. Revectorization still
    // succeeds as we can omit the lane 0 extract on x64.
    r.Build(
        {WASM_LOCAL_SET(temp1, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1))),
         WASM_LOCAL_SET(
             temp2, WASM_SIMD_LOAD_MEM_OFFSET(offset, WASM_LOCAL_GET(param1))),
         WASM_SIMD_STORE_MEM(
             WASM_LOCAL_GET(param2),
             WASM_SIMD_UNOP(kExprF32x4Abs, WASM_LOCAL_GET(temp1))),
         WASM_SIMD_STORE_MEM_OFFSET(
             offset, WASM_LOCAL_GET(param2),
             WASM_SIMD_UNOP(kExprF32x4Abs, WASM_LOCAL_GET(temp2))),
         WASM_LOCAL_SET(
             temp3,
             WASM_BINOP(kExprF32Add,
                        WASM_SIMD_F32x4_EXTRACT_LANE(
                            1, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param2))),
                        WASM_SIMD_F32x4_EXTRACT_LANE(
                            1, WASM_SIMD_LOAD_MEM_OFFSET(
                                   offset, WASM_LOCAL_GET(param2))))),
         WASM_BINOP(kExprF32Add, WASM_LOCAL_GET(temp3),
                    WASM_SIMD_F32x4_EXTRACT_LANE(
                        1, WASM_SIMD_BINOP(kExprF32x4Add, WASM_LOCAL_GET(temp1),
                                           WASM_LOCAL_GET(temp2))))});
  }
  r.builder().WriteMemory(&memory[1], 1.0f);
  r.builder().WriteMemory(&memory[5], -2.0f);
  CHECK_EQ(2.0f, r.Call(0, 32));
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_ExtractCallParameterRevec) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<float, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  float* memory =
      r.builder().AddMemoryElems<float>(kWasmPageSize / sizeof(float));
  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  uint8_t temp3 = r.AllocateLocal(kWasmS128);
  uint8_t temp4 = r.AllocateLocal(kWasmS128);
  uint8_t temp5 = r.AllocateLocal(kWasmF32);
  uint8_t temp6 = r.AllocateLocal(kWasmF32);
  constexpr uint8_t offset = 16;

  // Build the callee function.
  ValueType param_types[2] = {kWasmF32, kWasmS128};
  FunctionSig sig(1, 1, param_types);
  WasmFunctionCompiler& t = r.NewFunction(&sig);
  t.Build({WASM_SIMD_F32x4_EXTRACT_LANE(1, WASM_LOCAL_GET(0))});

  {
    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveOpWithKind<
                      compiler::turboshaft::Simd256BinopOp,
                      compiler::turboshaft::Simd256BinopOp::Kind::kF32x8Add>);
    // Add a F32x8 vector by a constant vector and store the result to memory.
    // Call a wasm function using the Simd128 result in temp3 as a parameter.
    // Revectorization still succeeds even we omit the lane 0 extract on x64.
    r.Build(
        {WASM_LOCAL_SET(temp1, WASM_SIMD_F32x4_SPLAT(WASM_F32(10.0f))),
         WASM_LOCAL_SET(temp2, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1))),
         WASM_LOCAL_SET(temp3,
                        WASM_SIMD_BINOP(kExprF32x4Add, WASM_LOCAL_GET(temp1),
                                        WASM_LOCAL_GET(temp2))),
         WASM_LOCAL_SET(
             temp2, WASM_SIMD_LOAD_MEM_OFFSET(offset, WASM_LOCAL_GET(param1))),
         WASM_LOCAL_SET(temp4,
                        WASM_SIMD_BINOP(kExprF32x4Add, WASM_LOCAL_GET(temp1),
                                        WASM_LOCAL_GET(temp2))),
         WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param2), WASM_LOCAL_GET(temp3)),
         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param2),
                                    WASM_LOCAL_GET(temp4)),
         WASM_LOCAL_SET(temp5,
                        WASM_SIMD_F32x4_EXTRACT_LANE(
                            1, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param2)))),
         WASM_LOCAL_SET(temp6, WASM_SIMD_F32x4_EXTRACT_LANE(
                                   2, WASM_SIMD_LOAD_MEM_OFFSET(
                                          offset, WASM_LOCAL_GET(param2)))),
         WASM_LOCAL_SET(temp5, WASM_BINOP(kExprF32Add, WASM_LOCAL_GET(temp5),
                                          WASM_LOCAL_GET(temp6))),
         WASM_BINOP(
             kExprF32Add, WASM_LOCAL_GET(temp5),
             WASM_CALL_FUNCTION(t.function_index(), WASM_LOCAL_GET(temp3)))});
  }
  r.builder().WriteMemory(&memory[1], 1.0f);
  r.builder().WriteMemory(&memory[6], 2.0f);
  CHECK_EQ(34.0f, r.Call(0, 32));
}

void RunExtractByShuffleRevecTest(
    const std::array<int8_t, kSimd128Size>& shuffle) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);

  // Build fn to add a i32x8 vector by a constant splat, shuffle the two i32x4
  // vectors and store the result to memory:
  // v128 temp1 = *a; v128 temp2 = *(a + 16);
  // v128 temp3 = temp1 + i32x4.splat(1);
  // v128 temp4 = temp2 + i32x4.splat(2);
  // v128 *(b) = temp3;
  // v128 *(b+16) = temp4;
  // v128 *(b+32) = i8x16.shuffle(temp2, temp1, shuffle)
  // temp1 and temp2 will be extracted from YMM registers, and extract of temp1
  // will be omitted due to alias to xmm at lower 128-bit. Use temp1 at input 1
  // that will be checked by CanBeSimd128Register.
  int8_t* memory = r.builder().AddMemoryElems<int8_t>(80);
  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  uint8_t temp3 = r.AllocateLocal(kWasmS128);
  uint8_t temp4 = r.AllocateLocal(kWasmS128);
  constexpr uint8_t offset = 16;
  {
    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveOpcode<
                      compiler::turboshaft::Opcode::kSimd256Binop>);
    r.Build({WASM_LOCAL_SET(temp1, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1))),
             WASM_LOCAL_SET(temp2, WASM_SIMD_LOAD_MEM_OFFSET(
                                       offset, WASM_LOCAL_GET(param1))),
             WASM_LOCAL_SET(
                 temp3, WASM_SIMD_BINOP(kExprI32x4Add, WASM_LOCAL_GET(temp1),
                                        WASM_SIMD_I32x4_SPLAT(WASM_I32V(1)))),
             WASM_LOCAL_SET(
                 temp4, WASM_SIMD_BINOP(kExprI32x4Add, WASM_LOCAL_GET(temp2),
                                        WASM_SIMD_I32x4_SPLAT(WASM_I32V(1)))),
             WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param2), WASM_LOCAL_GET(temp3)),
             WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param2),
                                        WASM_LOCAL_GET(temp4)),
             WASM_SIMD_STORE_MEM_OFFSET(
                 offset * 2, WASM_LOCAL_GET(param2),
                 WASM_SIMD_I8x16_SHUFFLE_OP(kExprI8x16Shuffle, shuffle,
                                            WASM_LOCAL_GET(temp2),
                                            WASM_LOCAL_GET(temp1))),
             WASM_ONE});
  }

  for (int i = 0; i < 16; ++i) {
    r.builder().WriteMemory(&memory[i], static_cast<int8_t>(i + 16));
    r.builder().WriteMemory(&memory[i + 16], static_cast<int8_t>(i));
  }
  r.Call(0, 32);
  for (int i = 0; i < 16; ++i) {
    CHECK_EQ(shuffle[i], r.builder().ReadMemory(&memory[i + 64]));
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_Extract128LowForUnzipLow) {
  ShuffleMap::const_iterator it = test_shuffles.find(kS8x16UnzipLeft);
  DCHECK_NE(it, test_shuffles.end());
  // ExtractF128 used by S8x16UnzipLow and checked in ASSEMBLE_SIMD_INSTR.
  RunExtractByShuffleRevecTest(it->second);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_Extract128LowForUnpackLow) {
  // shuffle32x4 [0,4,1,5]
  const std::array<int8_t, 16> shuffle_unpack_low = {
      0, 1, 2, 3, 16, 17, 18, 19, 4, 5, 6, 7, 20, 21, 22, 23};
  // ExtractF128 used by S32x4UnpackLow and checked in
  // ASSEMBLE_SIMD_PUNPCK_SHUFFLE.
  RunExtractByShuffleRevecTest(shuffle_unpack_low);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_Extract128LowForS32x4Shuffle) {
  // shuffle32x4 [0,1,2,4]
  const std::array<int8_t, 16> shuffle = {0, 1, 2,  3,  4,  5,  6,  7,
                                          8, 9, 10, 11, 16, 17, 18, 19};
  // ExtractF128 used by S32x4Shuffle and checked in ASSEMBLE_SIMD_IMM_INSTR.
  RunExtractByShuffleRevecTest(shuffle);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_Extract128LowForS16x8Blend) {
  const std::array<int8_t, 16> shuffle_16x8_blend = {
      0, 1, 18, 19, 4, 5, 22, 23, 8, 9, 26, 27, 12, 13, 30, 31};
  // ExtractF128 used by S16x8Blend and checked in ASSEMBLE_SIMD_IMM_SHUFFLE.
  RunExtractByShuffleRevecTest(shuffle_16x8_blend);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_LoadStoreOOBRevec) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  float* memory =
      r.builder().AddMemoryElems<float>(kWasmPageSize / sizeof(float));
  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  constexpr uint8_t offset = 16;
  {
    TSSimd256VerifyScope ts_scope(r.zone());
    // Load a F32x8 vector, calculate the Abs and store the result to memory.
    r.Build({WASM_LOCAL_SET(temp1, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1))),
             WASM_LOCAL_SET(temp2, WASM_SIMD_LOAD_MEM_OFFSET(
                                       offset, WASM_LOCAL_GET(param1))),
             WASM_SIMD_STORE_MEM(
                 WASM_LOCAL_GET(param2),
                 WASM_SIMD_UNOP(kExprF32x4Abs, WASM_LOCAL_GET(temp1))),
             WASM_SIMD_STORE_MEM_OFFSET(
                 offset, WASM_LOCAL_GET(param2),
                 WASM_SIMD_UNOP(kExprF32x4Abs, WASM_LOCAL_GET(temp2))),
             WASM_ONE});
  }
  r.builder().WriteMemory(&memory[1], -1.0f);
  r.builder().WriteMemory(&memory[6], 2.0f);
  CHECK_TRAP(r.Call(0, kWasmPageSize - 16));
  CHECK_EQ(1.0f,
           r.builder().ReadMemory(&memory[kWasmPageSize / sizeof(float) - 3]));
}
#endif  // V8_TARGET_ARCH_X64

TEST_F(RunWasmSimdTest, RunWasmTurbofan_ReversedLoadStoreExtractRevec) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<float, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  float* memory =
      r.builder().AddMemoryElems<float>(kWasmPageSize / sizeof(float));
  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  uint8_t temp3 = r.AllocateLocal(kWasmF32);
  uint8_t temp4 = r.AllocateLocal(kWasmF32);
  constexpr uint8_t offset = 16;
  {
    TSSimd256VerifyScope ts_scope(r.zone());
    // Load a F32x8 vector and store the result to memory in the order from the
    // high 128-bit address.
    r.Build(
        {WASM_LOCAL_SET(
             temp1, WASM_SIMD_LOAD_MEM_OFFSET(offset, WASM_LOCAL_GET(param1))),
         WASM_LOCAL_SET(temp2, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1))),
         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param2),
                                    WASM_LOCAL_GET(temp1)),
         WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param2), WASM_LOCAL_GET(temp2)),
         WASM_LOCAL_SET(temp3,
                        WASM_SIMD_F32x4_EXTRACT_LANE(
                            1, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param2)))),
         WASM_LOCAL_SET(temp4, WASM_SIMD_F32x4_EXTRACT_LANE(
                                   2, WASM_SIMD_LOAD_MEM_OFFSET(
                                          offset, WASM_LOCAL_GET(param2)))),
         WASM_BINOP(kExprF32Add,
                    WASM_BINOP(kExprF32Add, WASM_LOCAL_GET(temp3),
                               WASM_LOCAL_GET(temp4)),
                    WASM_SIMD_F32x4_EXTRACT_LANE(1, WASM_LOCAL_GET(temp2)))});
  }
  r.builder().WriteMemory(&memory[1], 1.0f);
  r.builder().WriteMemory(&memory[6], 2.0f);
  CHECK_EQ(4.0f, r.Call(0, 32));
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_ReturnUseSimd128Revec) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<float, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  float* memory =
      r.builder().AddMemoryElems<float>(kWasmPageSize / sizeof(float));
  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmF32);
  constexpr uint8_t offset = 16;

  // Build the callee function.
  ValueType param_types[3] = {kWasmS128, kWasmI32, kWasmI32};
  FunctionSig sig(1, 2, param_types);
  WasmFunctionCompiler& t = r.NewFunction(&sig);
  uint8_t temp3 = t.AllocateLocal(kWasmS128);
  uint8_t temp4 = t.AllocateLocal(kWasmS128);

  TSSimd256VerifyScope ts_scope(r.zone());
  {
    // Load a F32x8 vector, calculate the Abs and store the result to memory.
    // Return the partial Simd128 result.
    t.Build({WASM_LOCAL_SET(temp3, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1))),
             WASM_LOCAL_SET(temp4, WASM_SIMD_LOAD_MEM_OFFSET(
                                       offset, WASM_LOCAL_GET(param1))),
             WASM_SIMD_STORE_MEM(
                 WASM_LOCAL_GET(param2),
                 WASM_SIMD_UNOP(kExprF32x4Abs, WASM_LOCAL_GET(temp3))),
             WASM_SIMD_STORE_MEM_OFFSET(
                 offset, WASM_LOCAL_GET(param2),
                 WASM_SIMD_UNOP(kExprF32x4Abs, WASM_LOCAL_GET(temp4))),
             WASM_LOCAL_GET(temp4)});
  }

  r.Build({WASM_LOCAL_SET(temp1, WASM_CALL_FUNCTION(t.function_index(),
                                                    WASM_LOCAL_GET(param1),
                                                    WASM_LOCAL_GET(param2))),
           WASM_LOCAL_SET(temp2,
                          WASM_SIMD_F32x4_EXTRACT_LANE(
                              1, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param2)))),
           WASM_BINOP(kExprF32Add, WASM_LOCAL_GET(temp2),
                      WASM_SIMD_F32x4_EXTRACT_LANE(2, WASM_LOCAL_GET(temp1)))});

  r.builder().WriteMemory(&memory[1], -1.0f);
  r.builder().WriteMemory(&memory[6], 2.0f);
  CHECK_EQ(3.0f, r.Call(0, 32));
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_TupleUseSimd128Revec) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  float* memory = r.builder().AddMemoryElems<float>(16);
  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  constexpr uint8_t offset = 16;

  // Build a callee function that returns multiple values, one of which is using
  // Simd128 type.
  ValueType param_types[5] = {kWasmI32, kWasmS128, kWasmI32, kWasmI32,
                              kWasmI32};
  FunctionSig sig(3, 2, param_types);
  WasmFunctionCompiler& t = r.NewFunction(&sig);
  std::array<uint8_t, kSimd128Size> one = {1};
  t.Build({WASM_LOCAL_GET(0), WASM_SIMD_CONSTANT(one), WASM_LOCAL_GET(1)});

  // Load a F32x8 vector, calculate the Abs and store the result to memory.
  // Call function t. The return values will be projected and used in
  // MakeTupleOp with drop.
  TSSimd256VerifyScope ts_scope(r.zone());
  r.Build({WASM_LOCAL_SET(temp1, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1))),
           WASM_LOCAL_SET(temp2, WASM_SIMD_LOAD_MEM_OFFSET(
                                     offset, WASM_LOCAL_GET(param1))),
           WASM_SIMD_STORE_MEM(
               WASM_LOCAL_GET(param2),
               WASM_SIMD_UNOP(kExprF32x4Abs, WASM_LOCAL_GET(temp1))),
           WASM_SIMD_STORE_MEM_OFFSET(
               offset, WASM_LOCAL_GET(param2),
               WASM_SIMD_UNOP(kExprF32x4Abs, WASM_LOCAL_GET(temp2))),
           WASM_CALL_FUNCTION(t.function_index(), WASM_LOCAL_GET(param2),
                              WASM_LOCAL_GET(param1)),
           WASM_DROP, WASM_DROP});

  r.builder().WriteMemory(&memory[1], -1.0f);
  r.builder().WriteMemory(&memory[6], 2.0f);
  CHECK_EQ(32, r.Call(0, 32));
  CHECK_EQ(1.0f, r.builder().ReadMemory(&memory[9]));
  CHECK_EQ(2.0f, r.builder().ReadMemory(&memory[14]));
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F32x4ShuffleForSplatRevec) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<float, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  float* memory =
      r.builder().AddMemoryElems<float>(kWasmPageSize / sizeof(float));
  constexpr Shuffle splat_shuffle = {8, 9, 10, 11, 8, 9, 10, 11,
                                     8, 9, 10, 11, 8, 9, 10, 11};
  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  uint8_t temp3 = r.AllocateLocal(kWasmS128);
  uint8_t temp4 = r.AllocateLocal(kWasmS128);
  uint8_t temp5 = r.AllocateLocal(kWasmF32);
  uint8_t temp6 = r.AllocateLocal(kWasmF32);
  constexpr uint8_t offset = 16;
  {
    TSSimd256VerifyScope ts_scope(r.zone());
    // Add a F32x8 vector to a splat shuffle vector and store the result to
    // memory.
    r.Build({WASM_LOCAL_SET(temp1, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1))),
             WASM_LOCAL_SET(temp2, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param2))),
             WASM_LOCAL_SET(temp3,
                            WASM_SIMD_I8x16_SHUFFLE_OP(
                                kExprI8x16Shuffle, splat_shuffle,
                                WASM_LOCAL_GET(temp2), WASM_LOCAL_GET(temp2))),
             WASM_LOCAL_SET(
                 temp4, WASM_SIMD_BINOP(kExprF32x4Add, WASM_LOCAL_GET(temp1),
                                        WASM_LOCAL_GET(temp3))),
             WASM_LOCAL_SET(temp1, WASM_SIMD_LOAD_MEM_OFFSET(
                                       offset, WASM_LOCAL_GET(param1))),
             WASM_LOCAL_SET(
                 temp2, WASM_SIMD_BINOP(kExprF32x4Add, WASM_LOCAL_GET(temp1),
                                        WASM_LOCAL_GET(temp3))),
             WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param2), WASM_LOCAL_GET(temp4)),
             WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param2),
                                        WASM_LOCAL_GET(temp2)),
             WASM_LOCAL_SET(temp5,
                            WASM_SIMD_F32x4_EXTRACT_LANE(
                                0, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param2)))),
             WASM_LOCAL_SET(temp6, WASM_SIMD_F32x4_EXTRACT_LANE(
                                       3, WASM_SIMD_LOAD_MEM_OFFSET(
                                              offset, WASM_LOCAL_GET(param2)))),
             WASM_BINOP(kExprF32Add, WASM_LOCAL_GET(temp5),
                        WASM_LOCAL_GET(temp6))});
  }
  r.builder().WriteMemory(&memory[0], 1.0f);
  r.builder().WriteMemory(&memory[7], 2.0f);
  r.builder().WriteMemory(&memory[10], 10.0f);
  CHECK_EQ(23.0f, r.Call(0, 32));
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I32x4ShuffleSplatRevec) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  int32_t* memory =
      r.builder().AddMemoryElems<int32_t>(kWasmPageSize / sizeof(int32_t));
  constexpr Shuffle shuffle = {4,  5,  6,  7,  0, 1, 2,  3,
                               12, 13, 14, 15, 8, 9, 10, 11};
  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  uint8_t temp3 = r.AllocateLocal(kWasmS128);
  uint8_t temp4 = r.AllocateLocal(kWasmS128);
  uint8_t temp5 = r.AllocateLocal(kWasmI32);
  uint8_t temp6 = r.AllocateLocal(kWasmI32);
  constexpr uint8_t offset = 16;
  {
    TSSimd256VerifyScope ts_scope(r.zone());
    // Add a F32x8 vector to a splat shuffle vector and store the result to
    // memory.
    r.Build({WASM_LOCAL_SET(temp1, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1))),
             WASM_LOCAL_SET(temp2, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param2))),
             WASM_LOCAL_SET(
                 temp3, WASM_SIMD_I8x16_SHUFFLE_OP(kExprI8x16Shuffle, shuffle,
                                                   WASM_LOCAL_GET(temp2),
                                                   WASM_LOCAL_GET(temp2))),
             WASM_LOCAL_SET(
                 temp4, WASM_SIMD_BINOP(kExprI32x4Add, WASM_LOCAL_GET(temp1),
                                        WASM_LOCAL_GET(temp3))),
             WASM_LOCAL_SET(temp1, WASM_SIMD_LOAD_MEM_OFFSET(
                                       offset, WASM_LOCAL_GET(param1))),
             WASM_LOCAL_SET(
                 temp2, WASM_SIMD_BINOP(kExprI32x4Add, WASM_LOCAL_GET(temp1),
                                        WASM_LOCAL_GET(temp3))),
             WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param2), WASM_LOCAL_GET(temp4)),
             WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param2),
                                        WASM_LOCAL_GET(temp2)),
             WASM_LOCAL_SET(temp5,
                            WASM_SIMD_I32x4_EXTRACT_LANE(
                                0, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param2)))),
             WASM_LOCAL_SET(temp6, WASM_SIMD_I32x4_EXTRACT_LANE(
                                       3, WASM_SIMD_LOAD_MEM_OFFSET(
                                              offset, WASM_LOCAL_GET(param2)))),
             WASM_BINOP(kExprI32Add, WASM_LOCAL_GET(temp5),
                        WASM_LOCAL_GET(temp6))});
  }
  r.builder().WriteMemory(&memory[0], 1);
  r.builder().WriteMemory(&memory[7], 2);
  r.builder().WriteMemory(&memory[9], 10);
  r.builder().WriteMemory(&memory[10], 10);
  CHECK_EQ(23, r.Call(0, 32));
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I64x2ShuffleForSplatRevec) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t, int32_t, int32_t, int64_t> r(
      TestExecutionTier::kTurbofan);
  int64_t* memory = r.builder().AddMemoryElems<int64_t>(6);
  constexpr Shuffle splat_shuffle = {8, 9, 10, 11, 12, 13, 14, 15,
                                     8, 9, 10, 11, 12, 13, 14, 15};
  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t param3 = 2;
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  uint8_t temp3 = r.AllocateLocal(kWasmS128);
  uint8_t temp4 = r.AllocateLocal(kWasmS128);
  constexpr uint8_t offset = 16;
  {
    TSSimd256VerifyScope ts_scope(r.zone(),
                                  TSSimd256VerifyScope::VerifyHaveAnySimd256Op,
                                  ExpectedResult::kPass);
    r.Build({WASM_LOCAL_SET(temp1, WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1))),
             WASM_LOCAL_SET(temp2,
                            WASM_SIMD_I8x16_SHUFFLE_OP(
                                kExprI8x16Shuffle, splat_shuffle,
                                WASM_LOCAL_GET(temp1), WASM_LOCAL_GET(temp1))),
             WASM_LOCAL_SET(temp3,
                            WASM_SIMD_BINOP(
                                kExprI64x2Add, WASM_LOCAL_GET(temp2),
                                WASM_SIMD_I64x2_SPLAT(WASM_LOCAL_GET(param3)))),
             WASM_LOCAL_SET(temp4,
                            WASM_SIMD_BINOP(
                                kExprI64x2Add, WASM_LOCAL_GET(temp2),
                                WASM_SIMD_I64x2_SPLAT(WASM_LOCAL_GET(param3)))),
             WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param2), WASM_LOCAL_GET(temp3)),
             WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param2),
                                        WASM_LOCAL_GET(temp4)),
             WASM_ONE});
  }

  FOR_INT64_INPUTS(x) {
    r.builder().WriteMemory(&memory[0], x);
    r.builder().WriteMemory(&memory[1], x);
    FOR_INT64_INPUTS(y) {
      r.Call(0, 16, y);
      for (int i = 0; i < 4; i++) {
        CHECK_EQ(x + y, r.builder().ReadMemory(&memory[i + 2]));
      }
    }
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_ShuffleVpshufd) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  int32_t* memory;
  auto build_fn = [&memory](WasmRunner<int32_t>& r,
                            const std::array<int8_t, 16>& shuffle,
                            enum ExpectedResult result) {
    memory = r.builder().AddMemoryElems<int32_t>(16);

    uint8_t temp1 = r.AllocateLocal(kWasmS128);
    uint8_t temp2 = r.AllocateLocal(kWasmS128);

    TSSimd256VerifyScope ts_scope(
        r.zone(),
        TSSimd256VerifyScope::VerifyHaveOpcode<
            compiler::turboshaft::Opcode::kSimd256Shufd>,
        result);

    r.Build({WASM_LOCAL_SET(temp1, WASM_SIMD_LOAD_MEM(WASM_ZERO)),
             WASM_LOCAL_SET(temp2, WASM_SIMD_LOAD_MEM_OFFSET(16, WASM_ZERO)),

             WASM_SIMD_STORE_MEM_OFFSET(
                 16 * 2, WASM_ZERO,
                 WASM_SIMD_I8x16_SHUFFLE_OP(kExprI8x16Shuffle, shuffle,
                                            WASM_LOCAL_GET(temp1),
                                            WASM_LOCAL_GET(temp1))),
             WASM_SIMD_STORE_MEM_OFFSET(
                 16 * 3, WASM_ZERO,
                 WASM_SIMD_I8x16_SHUFFLE_OP(kExprI8x16Shuffle, shuffle,
                                            WASM_LOCAL_GET(temp2),
                                            WASM_LOCAL_GET(temp2))),
             WASM_ONE});
  };

  auto init_memory = [&memory](WasmRunner<int32_t>& r,
                               const std::array<int32_t, 8>& input) {
    for (int i = 0; i < 8; ++i) {
      r.builder().WriteMemory(&memory[i], input[i]);
    }
  };

  auto check_results = [&memory](WasmRunner<int32_t>& r,
                                 const std::array<int32_t, 8>& expected) {
    for (int i = 0; i < 8; ++i) {
      CHECK_EQ(expected[i], r.builder().ReadMemory(&memory[i + 8]));
    }
  };

  {
    constexpr std::array<int8_t, 16> shuffle = {4,  5,  6,  7,  8, 9, 10, 11,
                                                12, 13, 14, 15, 0, 1, 2,  3};
    constexpr std::array<int32_t, 8> input = {1, 2, 3, 4, 5, 6, 7, 8};
    constexpr std::array<int32_t, 8> expected = {2, 3, 4, 1, 6, 7, 8, 5};

    WasmRunner<int32_t> r(TestExecutionTier::kTurbofan);
    build_fn(r, shuffle, ExpectedResult::kPass);
    init_memory(r, input);
    r.Call();
    check_results(r, expected);
  }

  {
    constexpr std::array<int8_t, 16> shuffle = {4,  5,  6,  7,  8, 9, 10, 11,
                                                12, 13, 14, 15, 0, 0, 0,  0};
    constexpr std::array<int32_t, 8> input = {1, 2, 3, 4, 5, 6, 7, 8};
    constexpr std::array<int32_t, 8> expected = {2, 3, 4, 0x1010101,
                                                 6, 7, 8, 0x5050505};
    WasmRunner<int32_t> r(TestExecutionTier::kTurbofan);
    build_fn(r, shuffle, ExpectedResult::kFail);
    init_memory(r, input);
    r.Call();
    check_results(r, expected);
  }
}

// Can't merge Shuffle(a, a) and shuffle(b,b)
// if a and b have different opcodes
TEST_F(RunWasmSimdTest, RunWasmTurbofan_ShuffleVpshufdExpectFail) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t> r(TestExecutionTier::kTurbofan);
  int32_t* memory = r.builder().AddMemoryElems<int32_t>(16);
  // I32x4, shuffle=[1,2,3,0]
  constexpr std::array<int8_t, 16> shuffle = {4,  5,  6,  7,  8, 9, 10, 11,
                                              12, 13, 14, 15, 0, 1, 2,  3};
  std::array<uint8_t, kSimd128Size> const_buffer = {5, 0, 0, 0, 6, 0, 0, 0,
                                                    7, 0, 0, 0, 8, 0, 0, 0};

  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  {
    TSSimd256VerifyScope ts_scope(
        r.zone(),
        TSSimd256VerifyScope::VerifyHaveOpcode<
            compiler::turboshaft::Opcode::kSimd256Shufd>,
        ExpectedResult::kFail);

    r.Build({WASM_LOCAL_SET(temp1, WASM_SIMD_LOAD_MEM(WASM_ZERO)),
             WASM_LOCAL_SET(temp2, WASM_SIMD_CONSTANT(const_buffer)),

             WASM_SIMD_STORE_MEM_OFFSET(
                 16 * 2, WASM_ZERO,
                 WASM_SIMD_I8x16_SHUFFLE_OP(kExprI8x16Shuffle, shuffle,
                                            WASM_LOCAL_GET(temp1),
                                            WASM_LOCAL_GET(temp1))),
             WASM_SIMD_STORE_MEM_OFFSET(
                 16 * 3, WASM_ZERO,
                 WASM_SIMD_I8x16_SHUFFLE_OP(kExprI8x16Shuffle, shuffle,
                                            WASM_LOCAL_GET(temp2),
                                            WASM_LOCAL_GET(temp2))),
             WASM_ONE});
  }
  std::pair<std::vector<int>, std::vector<int>> test_case = {
      {1, 2, 3, 4, 5, 6, 7, 8}, {2, 3, 4, 1, 6, 7, 8, 5}};

  auto input = test_case.first;
  auto expected_output = test_case.second;

  for (int i = 0; i < 8; ++i) {
    r.builder().WriteMemory(&memory[i], input[i]);
  }

  r.Call();

  for (int i = 0; i < 8; ++i) {
    CHECK_EQ(expected_output[i], r.builder().ReadMemory(&memory[i + 8]));
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I8x32ShuffleShufps) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t> r(TestExecutionTier::kTurbofan);
  int32_t* memory = r.builder().AddMemoryElems<int32_t>(24);
  constexpr std::array<int8_t, 16> shuffle = {0,  1,  2,  3,  8,  9,  10, 11,
                                              16, 17, 18, 19, 24, 25, 26, 27};
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  uint8_t temp3 = r.AllocateLocal(kWasmS128);
  uint8_t temp4 = r.AllocateLocal(kWasmS128);
  {
    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveOpcode<
                      compiler::turboshaft::Opcode::kSimd256Shufps>);
    r.Build(
        {WASM_LOCAL_SET(temp1, WASM_SIMD_LOAD_MEM(WASM_ZERO)),
         WASM_LOCAL_SET(temp2, WASM_SIMD_LOAD_MEM_OFFSET(16, WASM_ZERO)),
         WASM_LOCAL_SET(temp3, WASM_SIMD_LOAD_MEM_OFFSET(16 * 2, WASM_ZERO)),
         WASM_LOCAL_SET(temp4, WASM_SIMD_LOAD_MEM_OFFSET(16 * 3, WASM_ZERO)),

         WASM_SIMD_STORE_MEM_OFFSET(
             16 * 4, WASM_ZERO,
             WASM_SIMD_I8x16_SHUFFLE_OP(kExprI8x16Shuffle, shuffle,
                                        WASM_LOCAL_GET(temp1),
                                        WASM_LOCAL_GET(temp3))),

         WASM_SIMD_STORE_MEM_OFFSET(
             16 * 5, WASM_ZERO,
             WASM_SIMD_I8x16_SHUFFLE_OP(kExprI8x16Shuffle, shuffle,
                                        WASM_LOCAL_GET(temp2),
                                        WASM_LOCAL_GET(temp4))),
         WASM_ONE});
  }
  std::vector<std::pair<std::vector<int>, std::vector<int>>> test_cases = {
      {{{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15},
        {0, 2, 8, 10, 4, 6, 12, 14}}}};

  for (auto pair : test_cases) {
    auto input = pair.first;
    auto expected_output = pair.second;
    for (int i = 0; i < 16; ++i) {
      r.builder().WriteMemory(&memory[i], input[i]);
    }
    r.Call();
    for (int i = 0; i < 8; ++i) {
      CHECK_EQ(expected_output[i], r.builder().ReadMemory(&memory[i + 16]));
    }
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I8x32ShuffleS32x8UnpackLow) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t> r(TestExecutionTier::kTurbofan);
  int32_t* memory = r.builder().AddMemoryElems<int32_t>(24);
  // shuffle32x4 [0,4,1,5]
  constexpr std::array<int8_t, 16> shuffle = {0, 1, 2, 3, 16, 17, 18, 19,
                                              4, 5, 6, 7, 20, 21, 22, 23};
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  uint8_t temp3 = r.AllocateLocal(kWasmS128);
  uint8_t temp4 = r.AllocateLocal(kWasmS128);
  {
    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveOpcode<
                      compiler::turboshaft::Opcode::kSimd256Unpack>);

    r.Build(
        {WASM_LOCAL_SET(temp1, WASM_SIMD_LOAD_MEM(WASM_ZERO)),
         WASM_LOCAL_SET(temp2, WASM_SIMD_LOAD_MEM_OFFSET(16, WASM_ZERO)),
         WASM_LOCAL_SET(temp3, WASM_SIMD_LOAD_MEM_OFFSET(16 * 2, WASM_ZERO)),
         WASM_LOCAL_SET(temp4, WASM_SIMD_LOAD_MEM_OFFSET(16 * 3, WASM_ZERO)),

         WASM_SIMD_STORE_MEM_OFFSET(
             16 * 4, WASM_ZERO,
             WASM_SIMD_I8x16_SHUFFLE_OP(kExprI8x16Shuffle, shuffle,
                                        WASM_LOCAL_GET(temp1),
                                        WASM_LOCAL_GET(temp3))),
         WASM_SIMD_STORE_MEM_OFFSET(
             16 * 5, WASM_ZERO,
             WASM_SIMD_I8x16_SHUFFLE_OP(kExprI8x16Shuffle, shuffle,
                                        WASM_LOCAL_GET(temp2),
                                        WASM_LOCAL_GET(temp4))),
         WASM_ONE});
  }
  std::vector<std::pair<std::vector<int>, std::vector<int>>> test_cases = {
      {{{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15},
        {0, 8, 1, 9, 4, 12, 5, 13}}}};

  for (auto pair : test_cases) {
    auto input = pair.first;
    auto expected_output = pair.second;
    for (int i = 0; i < 16; ++i) {
      r.builder().WriteMemory(&memory[i], input[i]);
    }
    r.Call();
    for (int i = 0; i < 8; ++i) {
      CHECK_EQ(expected_output[i], r.builder().ReadMemory(&memory[i + 16]));
    }
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I8x32ShuffleS32x8UnpackHigh) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t> r(TestExecutionTier::kTurbofan);
  int32_t* memory = r.builder().AddMemoryElems<int32_t>(24);
  // shuffle32x4 [2,6,3,7]
  constexpr std::array<int8_t, 16> shuffle = {8,  9,  10, 11, 24, 25, 26, 27,
                                              12, 13, 14, 15, 28, 29, 30, 31};
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  uint8_t temp3 = r.AllocateLocal(kWasmS128);
  uint8_t temp4 = r.AllocateLocal(kWasmS128);

  {
    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveOpcode<
                      compiler::turboshaft::Opcode::kSimd256Unpack>);
    r.Build(
        {WASM_LOCAL_SET(temp1, WASM_SIMD_LOAD_MEM(WASM_ZERO)),
         WASM_LOCAL_SET(temp2, WASM_SIMD_LOAD_MEM_OFFSET(16, WASM_ZERO)),
         WASM_LOCAL_SET(temp3, WASM_SIMD_LOAD_MEM_OFFSET(16 * 2, WASM_ZERO)),
         WASM_LOCAL_SET(temp4, WASM_SIMD_LOAD_MEM_OFFSET(16 * 3, WASM_ZERO)),

         WASM_SIMD_STORE_MEM_OFFSET(
             16 * 4, WASM_ZERO,
             WASM_SIMD_I8x16_SHUFFLE_OP(kExprI8x16Shuffle, shuffle,
                                        WASM_LOCAL_GET(temp1),
                                        WASM_LOCAL_GET(temp3))),
         WASM_SIMD_STORE_MEM_OFFSET(
             16 * 5, WASM_ZERO,
             WASM_SIMD_I8x16_SHUFFLE_OP(kExprI8x16Shuffle, shuffle,
                                        WASM_LOCAL_GET(temp2),
                                        WASM_LOCAL_GET(temp4))),
         WASM_ONE});
  }
  std::vector<std::pair<std::vector<int>, std::vector<int>>> test_cases = {
      {{{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15},
        {2, 10, 3, 11, 6, 14, 7, 15}}}};

  for (auto pair : test_cases) {
    auto input = pair.first;
    auto expected_output = pair.second;
    for (int i = 0; i < 16; ++i) {
      r.builder().WriteMemory(&memory[i], input[i]);
    }
    r.Call();
    for (int i = 0; i < 8; ++i) {
      CHECK_EQ(expected_output[i], r.builder().ReadMemory(&memory[i + 16]));
    }
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_ShuffleToS256Load8x8U) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int8_t> r(TestExecutionTier::kTurbofan);
  int8_t* memory = r.builder().AddMemoryElems<int8_t>(40);

  constexpr std::array<int8_t, 16> shuffle0 = {16, 1, 2,  3,  17, 5,  6,  7,
                                               18, 9, 10, 11, 19, 13, 14, 15};
  constexpr std::array<int8_t, 16> shuffle1 = {4, 17, 18, 19, 5, 21, 22, 23,
                                               6, 25, 26, 27, 7, 29, 30, 31};
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  std::array<uint8_t, kSimd128Size> all_zero = {0};

  {
    auto verify_s256load8x8u = [](const compiler::turboshaft::Graph& graph) {
      for (const compiler::turboshaft::Operation& op : graph.AllOperations()) {
        if (const compiler::turboshaft::Simd256LoadTransformOp* load_op =
                op.TryCast<compiler::turboshaft::Simd256LoadTransformOp>()) {
          if (load_op->transform_kind ==
              compiler::turboshaft::Simd256LoadTransformOp::TransformKind::
                  k8x8U) {
            return true;
          }
        }
      }
      return false;
    };

    TSSimd256VerifyScope ts_scope(r.zone(), verify_s256load8x8u);
    r.Build({WASM_LOCAL_SET(temp1,
                            WASM_SIMD_LOAD_OP(kExprS128Load64Zero, WASM_ZERO)),
             WASM_SIMD_STORE_MEM_OFFSET(
                 8, WASM_ZERO,
                 WASM_SIMD_I8x16_SHUFFLE_OP(kExprI8x16Shuffle, shuffle0,
                                            WASM_SIMD_CONSTANT(all_zero),
                                            WASM_LOCAL_GET(temp1))),
             WASM_SIMD_STORE_MEM_OFFSET(
                 24, WASM_ZERO,
                 WASM_SIMD_I8x16_SHUFFLE_OP(kExprI8x16Shuffle, shuffle1,
                                            WASM_LOCAL_GET(temp1),
                                            WASM_SIMD_CONSTANT(all_zero))),
             WASM_ONE});
  }
  std::pair<std::vector<int8_t>, std::vector<int32_t>> test_case = {
      {0, 1, 2, 3, 4, 5, 6, -1}, {0, 1, 2, 3, 4, 5, 6, 255}};
  auto input = test_case.first;
  auto expected_output = test_case.second;
  for (int i = 0; i < 8; ++i) {
    r.builder().WriteMemory(&memory[i], input[i]);
  }
  r.Call();
  int32_t* memory_int32_t = reinterpret_cast<int32_t*>(memory);
  for (int i = 0; i < 8; ++i) {
    CHECK_EQ(expected_output[i],
             r.builder().ReadMemory(&memory_int32_t[i + 2]));
  }
}

// ShuffleToS256Load8x8U try to math the following pattern:
// a = S128Load64Zero(memory);
// b = S128Zero;
// c = S128Shuffle(a, b, s1);
// d = S128Shuffle(a, b, s2);
// where
// s1 = {0,x,x,x,  1,x,x,x,  2,x,x,x,  3,x,x,x};
// s2 = {4,x,x,x,  5,x,x,x,  6,x,x,x,  7,x,x,x};
// and x >= 16.
//
// All the conditions need to be met.
// ShuffleToS256Load8x8UExpectFail1 to ShuffleToS256Load8x8UExpectFail5 are the
// cases where the conditions are not met.

// Shuffle with same input e, shuffle(e, e, x).
TEST_F(RunWasmSimdTest, RunWasmTurbofan_ShuffleToS256Load8x8UExpectFail1) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int8_t> r(TestExecutionTier::kTurbofan);
  int8_t* memory = r.builder().AddMemoryElems<int8_t>(48);

  constexpr std::array<int8_t, 16> shuffle0 = {4,  5,  6,  7,  8, 9, 10, 11,
                                               12, 13, 14, 15, 0, 1, 2,  3};
  constexpr std::array<int8_t, 16> shuffle1 = {8, 9, 10, 11, 12, 13, 14, 15,
                                               0, 1, 2,  3,  4,  5,  6,  7};
  uint8_t temp1 = r.AllocateLocal(kWasmS128);

  {
    TSSimd256VerifyScope ts_scope(r.zone(),
                                  TSSimd256VerifyScope::VerifyHaveAnySimd256Op,
                                  ExpectedResult::kFail);
    r.Build({WASM_LOCAL_SET(temp1, WASM_SIMD_LOAD_MEM(WASM_ZERO)),
             WASM_SIMD_STORE_MEM_OFFSET(
                 16, WASM_ZERO,
                 WASM_SIMD_I8x16_SHUFFLE_OP(kExprI8x16Shuffle, shuffle0,
                                            WASM_LOCAL_GET(temp1),
                                            WASM_LOCAL_GET(temp1))),
             WASM_SIMD_STORE_MEM_OFFSET(
                 32, WASM_ZERO,
                 WASM_SIMD_I8x16_SHUFFLE_OP(kExprI8x16Shuffle, shuffle1,
                                            WASM_LOCAL_GET(temp1),
                                            WASM_LOCAL_GET(temp1))),
             WASM_ONE});
  }
  for (int8_t i = 0; i < 16; ++i) {
    r.builder().WriteMemory(&memory[i], i);
  }
  r.Call();
  for (int i = 0; i < 16; ++i) {
    CHECK_EQ(shuffle0[i], r.builder().ReadMemory(&memory[16 + i]));
    CHECK_EQ(shuffle1[i], r.builder().ReadMemory(&memory[32 + i]));
  }
}

// Not the same left, c.left_idx != d.left_idx.
TEST_F(RunWasmSimdTest, RunWasmTurbofan_ShuffleToS256Load8x8UExpectFail2) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int8_t> r(TestExecutionTier::kTurbofan);
  int8_t* memory = r.builder().AddMemoryElems<int8_t>(64);

  constexpr std::array<int8_t, 16> shuffle0 = {4,  5,  6,  17, 8, 9, 10, 11,
                                               22, 13, 14, 25, 0, 1, 2,  23};
  constexpr std::array<int8_t, 16> shuffle1 = {8,  9, 10, 11, 18, 13, 14, 15,
                                               20, 1, 2,  3,  4,  27, 6,  17};

  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  std::array<uint8_t, kSimd128Size> all_zero = {0};

  {
    TSSimd256VerifyScope ts_scope(r.zone(),
                                  TSSimd256VerifyScope::VerifyHaveAnySimd256Op,
                                  ExpectedResult::kFail);
    r.Build({WASM_LOCAL_SET(temp1, WASM_SIMD_LOAD_MEM(WASM_ZERO)),
             WASM_LOCAL_SET(temp2, WASM_SIMD_LOAD_MEM_OFFSET(16, WASM_ZERO)),
             WASM_SIMD_STORE_MEM_OFFSET(
                 32, WASM_ZERO,
                 WASM_SIMD_I8x16_SHUFFLE_OP(kExprI8x16Shuffle, shuffle0,
                                            WASM_LOCAL_GET(temp1),
                                            WASM_SIMD_CONSTANT(all_zero))),
             WASM_SIMD_STORE_MEM_OFFSET(
                 48, WASM_ZERO,
                 WASM_SIMD_I8x16_SHUFFLE_OP(kExprI8x16Shuffle, shuffle1,
                                            WASM_LOCAL_GET(temp2),
                                            WASM_SIMD_CONSTANT(all_zero))),
             WASM_ONE});
  }
  for (int8_t i = 0; i < 32; ++i) {
    r.builder().WriteMemory(&memory[i], i);
  }
  r.Call();
  for (int i = 0; i < 16; ++i) {
    CHECK_EQ(shuffle0[i] >= 16 ? 0 : shuffle0[i],
             r.builder().ReadMemory(&memory[32 + i]));
    CHECK_EQ(shuffle1[i] >= 16 ? 0 : shuffle1[i] + 16,
             r.builder().ReadMemory(&memory[48 + i]));
  }
}

// Shuffle left is not Simd128LoadTransformOp, a != S128Load64Zero(memory).
TEST_F(RunWasmSimdTest, RunWasmTurbofan_ShuffleToS256Load8x8UExpectFail3) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int8_t> r(TestExecutionTier::kTurbofan);
  int8_t* memory = r.builder().AddMemoryElems<int8_t>(48);

  constexpr std::array<int8_t, 16> shuffle0 = {4,  5,  6,  17, 8, 9, 10, 11,
                                               22, 13, 14, 25, 0, 1, 2,  23};
  constexpr std::array<int8_t, 16> shuffle1 = {8,  9, 10, 11, 18, 13, 14, 15,
                                               20, 1, 2,  3,  4,  27, 6,  17};
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  std::array<uint8_t, kSimd128Size> all_zero = {0};

  {
    TSSimd256VerifyScope ts_scope(r.zone(),
                                  TSSimd256VerifyScope::VerifyHaveAnySimd256Op,
                                  ExpectedResult::kFail);
    r.Build({WASM_LOCAL_SET(temp1, WASM_SIMD_LOAD_MEM(WASM_ZERO)),
             WASM_SIMD_STORE_MEM_OFFSET(
                 16, WASM_ZERO,
                 WASM_SIMD_I8x16_SHUFFLE_OP(kExprI8x16Shuffle, shuffle0,
                                            WASM_LOCAL_GET(temp1),
                                            WASM_SIMD_CONSTANT(all_zero))),
             WASM_SIMD_STORE_MEM_OFFSET(
                 32, WASM_ZERO,
                 WASM_SIMD_I8x16_SHUFFLE_OP(kExprI8x16Shuffle, shuffle1,
                                            WASM_LOCAL_GET(temp1),
                                            WASM_SIMD_CONSTANT(all_zero))),
             WASM_ONE});
  }
  for (int8_t i = 0; i < 16; ++i) {
    r.builder().WriteMemory(&memory[i], i);
  }
  r.Call();
  for (int i = 0; i < 16; ++i) {
    CHECK_EQ(shuffle0[i] >= 16 ? all_zero[shuffle0[i] - 16] : shuffle0[i],
             r.builder().ReadMemory(&memory[16 + i]));
    CHECK_EQ(shuffle1[i] >= 16 ? all_zero[shuffle1[i] - 16] : shuffle1[i],
             r.builder().ReadMemory(&memory[32 + i]));
  }
}

// a = S128Load32Zero(memory), not S128Load64Zero(memory).
TEST_F(RunWasmSimdTest, RunWasmTurbofan_ShuffleToS256Load8x8UExpectFail4) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int8_t> r(TestExecutionTier::kTurbofan);
  int8_t* memory = r.builder().AddMemoryElems<int8_t>(48);

  constexpr std::array<int8_t, 16> shuffle0 = {4,  5,  6,  17, 8, 9, 10, 11,
                                               22, 13, 14, 25, 0, 1, 2,  23};
  constexpr std::array<int8_t, 16> shuffle1 = {8,  9, 10, 11, 18, 13, 14, 15,
                                               20, 1, 2,  3,  4,  27, 6,  17};
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  std::array<uint8_t, kSimd128Size> all_zero = {0};

  {
    TSSimd256VerifyScope ts_scope(r.zone(),
                                  TSSimd256VerifyScope::VerifyHaveAnySimd256Op,
                                  ExpectedResult::kFail);
    r.Build({WASM_LOCAL_SET(temp1,
                            WASM_SIMD_LOAD_OP(kExprS128Load32Zero, WASM_ZERO)),
             WASM_SIMD_STORE_MEM_OFFSET(
                 16, WASM_ZERO,
                 WASM_SIMD_I8x16_SHUFFLE_OP(kExprI8x16Shuffle, shuffle0,
                                            WASM_LOCAL_GET(temp1),
                                            WASM_SIMD_CONSTANT(all_zero))),
             WASM_SIMD_STORE_MEM_OFFSET(
                 32, WASM_ZERO,
                 WASM_SIMD_I8x16_SHUFFLE_OP(kExprI8x16Shuffle, shuffle1,
                                            WASM_LOCAL_GET(temp1),
                                            WASM_SIMD_CONSTANT(all_zero))),
             WASM_ONE});
  }
  for (int8_t i = 0; i < 16; ++i) {
    r.builder().WriteMemory(&memory[i], i);
  }
  r.Call();
  for (int i = 0; i < 16; ++i) {
    CHECK_EQ(shuffle0[i] >= 4 ? 0 : shuffle0[i],
             r.builder().ReadMemory(&memory[16 + i]));
    CHECK_EQ(shuffle1[i] >= 4 ? 0 : shuffle1[i],
             r.builder().ReadMemory(&memory[32 + i]));
  }
}

// Shuffle indices s1/s2 don't met the conditions, or
// b != S128Zero.
TEST_F(RunWasmSimdTest, RunWasmTurbofan_ShuffleToS256Load8x8UExpectFail5) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;

  int8_t* memory;
  auto build_fn = [&memory](WasmRunner<int8_t>& r,
                            const std::array<uint8_t, 16>& shuffle0,
                            const std::array<uint8_t, 16>& shuffle1,
                            const std::array<uint8_t, 16>& const_buf) {
    memory = r.builder().AddMemoryElems<int8_t>(48);
    uint8_t temp1 = r.AllocateLocal(kWasmS128);
    TSSimd256VerifyScope ts_scope(r.zone(),
                                  TSSimd256VerifyScope::VerifyHaveAnySimd256Op,
                                  ExpectedResult::kFail);
    r.Build({WASM_LOCAL_SET(temp1,
                            WASM_SIMD_LOAD_OP(kExprS128Load64Zero, WASM_ZERO)),
             WASM_SIMD_STORE_MEM_OFFSET(
                 16, WASM_ZERO,
                 WASM_SIMD_I8x16_SHUFFLE_OP(kExprI8x16Shuffle, shuffle0,
                                            WASM_LOCAL_GET(temp1),
                                            WASM_SIMD_CONSTANT(const_buf))),
             WASM_SIMD_STORE_MEM_OFFSET(
                 32, WASM_ZERO,
                 WASM_SIMD_I8x16_SHUFFLE_OP(kExprI8x16Shuffle, shuffle1,
                                            WASM_LOCAL_GET(temp1),
                                            WASM_SIMD_CONSTANT(const_buf))),
             WASM_ONE});
  };

  auto init_memory = [&memory](WasmRunner<int8_t>& r) {
    for (int8_t i = 0; i < 16; ++i) {
      r.builder().WriteMemory(&memory[i], i);
    }
  };

  auto check_results = [&memory](WasmRunner<int8_t>& r,
                                 const std::array<uint8_t, 16>& shuffle0,
                                 const std::array<uint8_t, 16>& shuffle1,
                                 const std::array<uint8_t, 16>& const_buf) {
    for (int i = 0; i < 16; ++i) {
      CHECK_EQ(shuffle0[i] >= 16  ? const_buf[shuffle0[i] - 16]
               : shuffle0[i] >= 8 ? 0
                                  : memory[shuffle0[i]],
               r.builder().ReadMemory(&memory[16 + i]));
      CHECK_EQ(shuffle1[i] >= 16  ? const_buf[shuffle1[i] - 16]
               : shuffle1[i] >= 8 ? 0
                                  : memory[shuffle1[i]],
               r.builder().ReadMemory(&memory[32 + i]));
    }
  };

  {
    // shuffle[i] < 16, is_swizzle.
    constexpr std::array<uint8_t, 16> shuffle0 = {4,  5,  6,  7,  8, 9, 10, 11,
                                                  12, 13, 14, 15, 0, 1, 2,  3};
    constexpr std::array<uint8_t, 16> shuffle1 = {8, 9, 10, 11, 12, 13, 14, 15,
                                                  0, 1, 2,  3,  4,  5,  6,  7};
    constexpr std::array<uint8_t, kSimd128Size> const_buf = {0};

    WasmRunner<int8_t> r(TestExecutionTier::kTurbofan);
    build_fn(r, shuffle0, shuffle1, const_buf);
    init_memory(r);
    r.Call();
    check_results(r, shuffle0, shuffle1, const_buf);
  }

  {
    constexpr std::array<uint8_t, 16> shuffle0 = {1, 17, 18, 19, 1, 21, 22, 23,
                                                  2, 25, 26, 27, 3, 29, 30, 31};
    constexpr std::array<uint8_t, 16> shuffle1 = {5, 17, 18, 19, 5, 21, 22, 23,
                                                  6, 25, 26, 27, 7, 29, 30, 31};
    constexpr std::array<uint8_t, kSimd128Size> const_buf = {0};

    WasmRunner<int8_t> r(TestExecutionTier::kTurbofan);
    build_fn(r, shuffle0, shuffle1, const_buf);
    init_memory(r);
    r.Call();
    check_results(r, shuffle0, shuffle1, const_buf);
  }

  {
    constexpr std::array<uint8_t, 16> shuffle0 = {0, 1,  18, 19, 1, 21, 22, 23,
                                                  2, 25, 26, 27, 3, 29, 30, 31};
    constexpr std::array<uint8_t, 16> shuffle1 = {4, 1,  18, 19, 5, 21, 22, 23,
                                                  6, 25, 26, 27, 7, 29, 30, 31};
    constexpr std::array<uint8_t, kSimd128Size> const_buf = {0};

    WasmRunner<int8_t> r(TestExecutionTier::kTurbofan);
    build_fn(r, shuffle0, shuffle1, const_buf);
    init_memory(r);
    r.Call();
    check_results(r, shuffle0, shuffle1, const_buf);
  }

  {
    constexpr std::array<uint8_t, 16> shuffle0 = {4,  5,  6,  17, 8, 9, 10, 11,
                                                  22, 13, 14, 25, 0, 1, 2,  23};
    constexpr std::array<uint8_t, 16> shuffle1 = {
        8, 9, 10, 11, 18, 13, 14, 15, 20, 1, 2, 3, 4, 27, 6, 17};
    // b != S128Zero.
    constexpr std::array<uint8_t, kSimd128Size> const_buf = {1};

    WasmRunner<int8_t> r(TestExecutionTier::kTurbofan);
    build_fn(r, shuffle0, shuffle1, const_buf);
    init_memory(r);
    r.Call();
    check_results(r, shuffle0, shuffle1, const_buf);
  }
}

// Test that Load8x8U revectorization still succeeds, and still produces
// correct results, when a store intervenes between the load and the
// shuffles. The vector load-transform is emitted at the load's own
// position (see WasmRevecReducer::REDUCE_INPUT_GRAPH
// (Simd128LoadTransform)), so it can't observe the later store.
TEST_F(RunWasmSimdTest, RunWasmTurbofan_ShuffleToS256Load8x8USideEffectCheck) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int8_t> r(TestExecutionTier::kTurbofan);
  int8_t* memory = r.builder().AddMemoryElems<int8_t>(48);

  constexpr std::array<int8_t, 16> shuffle0 = {16, 1, 2,  3,  17, 5,  6,  7,
                                               18, 9, 10, 11, 19, 13, 14, 15};
  constexpr std::array<int8_t, 16> shuffle1 = {4, 17, 18, 19, 5, 21, 22, 23,
                                               6, 25, 26, 27, 7, 29, 30, 31};
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  std::array<uint8_t, kSimd128Size> all_zero = {0};

  {
    // Revectorization is expected to succeed despite the intervening store
    // between load and shuffles, since the vector load-transform is emitted
    // at the load's own position and can't observe the later store.
    TSSimd256VerifyScope ts_scope(r.zone(),
                                  TSSimd256VerifyScope::VerifyHaveAnySimd256Op);
    r.Build({// Load from memory[0]
             WASM_LOCAL_SET(temp1,
                            WASM_SIMD_LOAD_OP(kExprS128Load64Zero, WASM_ZERO)),
             // Intervening store: write to memory[0]
             WASM_STORE_MEM(MachineType::Int32(), WASM_ZERO, WASM_I32V(99)),
             // Shuffles that match Load8x8U pattern
             WASM_SIMD_STORE_MEM_OFFSET(
                 8, WASM_ZERO,
                 WASM_SIMD_I8x16_SHUFFLE_OP(kExprI8x16Shuffle, shuffle0,
                                            WASM_SIMD_CONSTANT(all_zero),
                                            WASM_LOCAL_GET(temp1))),
             WASM_SIMD_STORE_MEM_OFFSET(
                 24, WASM_ZERO,
                 WASM_SIMD_I8x16_SHUFFLE_OP(kExprI8x16Shuffle, shuffle1,
                                            WASM_LOCAL_GET(temp1),
                                            WASM_SIMD_CONSTANT(all_zero))),
             WASM_ONE});
  }

  // Initialize memory with test values matching Load8x8U test case
  std::pair<std::vector<int8_t>, std::vector<int32_t>> test_case = {
      {0, 1, 2, 3, 4, 5, 6, -1}, {0, 1, 2, 3, 4, 5, 6, 255}};
  auto input = test_case.first;
  auto expected_output = test_case.second;
  for (int i = 0; i < 8; ++i) {
    r.builder().WriteMemory(&memory[i], input[i]);
  }
  r.Call();

  // Verify the result: shuffles produce expected values based on Load8x8U
  // pattern. The load happens before the intervening store, so it reads the
  // input values. The intervening store to memory[0] should not affect the
  // shuffle results since they operate on the already-loaded value.
  int32_t* memory_int32_t = reinterpret_cast<int32_t*>(memory);
  for (int i = 0; i < 8; ++i) {
    int32_t result = r.builder().ReadMemory(&memory_int32_t[i + 2]);
    CHECK_EQ(expected_output[i], result);
  }
}

// Test that Load8x8U revectorization is rejected when the shared load and
// its consuming shuffles are not in the same basic block, since emitting
// the vector load-transform at the load's own position is only sound when
// it and the shuffles are reduced in the same relative order as they
// appear here, which requires them to be in the same block.
TEST_F(RunWasmSimdTest, RunWasmTurbofan_ShuffleToS256Load8x8UDifferentBlock) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  r.builder().AddMemoryElems<int8_t>(48);

  constexpr std::array<int8_t, 16> shuffle0 = {16, 1, 2,  3,  17, 5,  6,  7,
                                               18, 9, 10, 11, 19, 13, 14, 15};
  constexpr std::array<int8_t, 16> shuffle1 = {4, 17, 18, 19, 5, 21, 22, 23,
                                               6, 25, 26, 27, 7, 29, 30, 31};
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  uint8_t temp3 = r.AllocateLocal(kWasmS128);
  std::array<uint8_t, kSimd128Size> all_zero = {0};

  TSSimd256VerifyScope ts_scope(r.zone(),
                                TSSimd256VerifyScope::VerifyHaveAnySimd256Op,
                                ExpectedResult::kFail);
  r.Build(
      {// Load in the entry block.
       WASM_LOCAL_SET(temp1, WASM_SIMD_LOAD_OP(kExprS128Load64Zero, WASM_ZERO)),
       // Shuffles and stores live in the if's block, not the entry block.
       WASM_IF(
           WASM_LOCAL_GET(0),
           WASM_SEQ(
               WASM_LOCAL_SET(temp2, WASM_SIMD_I8x16_SHUFFLE_OP(
                                         kExprI8x16Shuffle, shuffle0,
                                         WASM_SIMD_CONSTANT(all_zero),
                                         WASM_LOCAL_GET(temp1))),
               WASM_LOCAL_SET(temp3, WASM_SIMD_I8x16_SHUFFLE_OP(
                                         kExprI8x16Shuffle, shuffle1,
                                         WASM_LOCAL_GET(temp1),
                                         WASM_SIMD_CONSTANT(all_zero))),
               WASM_SIMD_STORE_MEM_OFFSET(8, WASM_ZERO, WASM_LOCAL_GET(temp2)),
               WASM_SIMD_STORE_MEM_OFFSET(24, WASM_ZERO,
                                          WASM_LOCAL_GET(temp3)))),
       WASM_ONE});
  r.Call(1);
}

// Test that Load splat revectorization is rejected when the shared load and
// its consuming shuffle are not in the same basic block, similar to Load8x8U.
TEST_F(RunWasmSimdTest,
       RunWasmTurbofan_ShuffleToS256Load32SplatDifferentBlock) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  r.builder().AddMemoryElems<int32_t>(kWasmPageSize / sizeof(int32_t));

  // Splat pattern: shuffle selecting lane 2 (bytes 8-11) repeated
  constexpr Shuffle splat_shuffle = {8, 9, 10, 11, 8, 9, 10, 11,
                                     8, 9, 10, 11, 8, 9, 10, 11};
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);

  TSSimd256VerifyScope ts_scope(r.zone(),
                                TSSimd256VerifyScope::VerifyHaveAnySimd256Op,
                                ExpectedResult::kFail);
  r.Build(
      {// Load in the entry block.
       WASM_LOCAL_SET(temp1, WASM_SIMD_LOAD_MEM(WASM_ZERO)),
       // Shuffle and two adjacent stores live in the if's block, not the entry
       // block. The two stores trigger revectorization pattern matching.
       WASM_IF(
           WASM_LOCAL_GET(0),
           WASM_SEQ(WASM_LOCAL_SET(temp2, WASM_SIMD_I8x16_SHUFFLE_OP(
                                              kExprI8x16Shuffle, splat_shuffle,
                                              WASM_LOCAL_GET(temp1),
                                              WASM_LOCAL_GET(temp1))),
                    WASM_SIMD_STORE_MEM(WASM_ZERO, WASM_LOCAL_GET(temp2)),
                    WASM_SIMD_STORE_MEM_OFFSET(16, WASM_ZERO,
                                               WASM_LOCAL_GET(temp2)))),
       WASM_ONE});
  r.Call(1);
}

template <typename T, bool use_memory64 = false>
void RunLoadSplatRevecTest(WasmOpcode op, WasmOpcode bin_op,
                           T (*expected_op)(T, T)) {
  if (!CpuFeatures::IsSupported(AVX2)) return;

  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  constexpr int lanes = 16 / sizeof(T);
  constexpr int mem_index = 64;  // LoadSplat from mem index 64 (bytes).
  constexpr uint8_t offset = 16;

  using index_type = std::conditional_t<use_memory64, int64_t, int32_t>;
  wasm::AddressType address_type =
      use_memory64 ? wasm::AddressType::kI64 : wasm::AddressType::kI32;
  T* memory = nullptr;
#define BUILD_LOADSPLAT(TYPE)                                                  \
  memory = r.builder().template AddMemoryElems<T>(kWasmPageSize / sizeof(T),   \
                                                  address_type);               \
  uint8_t temp1 = r.AllocateLocal(kWasmS128);                                  \
  uint8_t temp2 = r.AllocateLocal(kWasmS128);                                  \
  uint8_t temp3 = r.AllocateLocal(kWasmS128);                                  \
                                                                               \
  r.Build(                                                                     \
      {WASM_LOCAL_SET(temp1, WASM_SIMD_LOAD_OP(op, WASM_LOCAL_GET(0))),        \
       WASM_LOCAL_SET(temp2,                                                   \
                      WASM_SIMD_BINOP(bin_op, WASM_SIMD_LOAD_MEM(TYPE(0)),     \
                                      WASM_LOCAL_GET(temp1))),                 \
       WASM_LOCAL_SET(                                                         \
           temp3,                                                              \
           WASM_SIMD_BINOP(bin_op, WASM_SIMD_LOAD_MEM_OFFSET(offset, TYPE(0)), \
                           WASM_LOCAL_GET(temp1))),                            \
                                                                               \
       /* Store the result to the 32-th byte, which is 2*lanes-th element      \
          (size T) of memory */                                                \
       WASM_SIMD_STORE_MEM(TYPE(32), WASM_LOCAL_GET(temp2)),                   \
       WASM_SIMD_STORE_MEM_OFFSET(offset, TYPE(32), WASM_LOCAL_GET(temp3)),    \
       WASM_ONE});                                                             \
                                                                               \
  r.builder().WriteMemory(&memory[1], T(1));                                   \
  r.builder().WriteMemory(&memory[lanes + 1], T(1));

  {
    WasmRunner<int32_t, index_type> r(TestExecutionTier::kTurbofan);
    TSSimd256VerifyScope ts_scope(r.zone());
    if (use_memory64) {
      BUILD_LOADSPLAT(WASM_I64V)
    } else {
      BUILD_LOADSPLAT(WASM_I32V)
    }

    for (T x : compiler::ValueHelper::GetVector<T>()) {
      // 64-th byte in memory is 4*lanes-th element (size T) of memory.
      r.builder().WriteMemory(&memory[4 * lanes], x);
      r.Call(mem_index);
      T expected = expected_op(1, x);
      CHECK_EQ(expected, memory[2 * lanes + 1]);
      CHECK_EQ(expected, memory[3 * lanes + 1]);
    }
  }

  // Test for OOB.
  {
    WasmRunner<int32_t, index_type> r(TestExecutionTier::kTurbofan);
    TSSimd256VerifyScope ts_scope(r.zone());
    if (use_memory64) {
      BUILD_LOADSPLAT(WASM_I64V)
    } else {
      BUILD_LOADSPLAT(WASM_I32V)
    }

    // Load splats load sizeof(T) bytes.
    for (uint32_t load_offset = kWasmPageSize - (sizeof(T) - 1);
         load_offset < kWasmPageSize; ++load_offset) {
      CHECK_TRAP(r.Call(load_offset));
    }
  }
#undef BUILD_LOADSPLAT
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_S256Load8Splat) {
  RunLoadSplatRevecTest<int8_t>(kExprS128Load8Splat, kExprI8x16Add,
                                base::AddWithWraparound);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_S256Load16Splat) {
  RunLoadSplatRevecTest<int16_t>(kExprS128Load16Splat, kExprI16x8Add,
                                 base::AddWithWraparound);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_S256Load32Splat) {
  RunLoadSplatRevecTest<int32_t>(kExprS128Load32Splat, kExprI32x4Add,
                                 base::AddWithWraparound);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_S256Load64Splat) {
  RunLoadSplatRevecTest<int64_t>(kExprS128Load64Splat, kExprI64x2Add,
                                 base::AddWithWraparound);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_S256Load8SplatMemory64) {
  RunLoadSplatRevecTest<int8_t, true>(kExprS128Load8Splat, kExprI8x16Add,
                                      base::AddWithWraparound);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_S256Load16SplatMemory64) {
  RunLoadSplatRevecTest<int16_t, true>(kExprS128Load16Splat, kExprI16x8Add,
                                       base::AddWithWraparound);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_S256Load32SplatMemory64) {
  RunLoadSplatRevecTest<int32_t, true>(kExprS128Load32Splat, kExprI32x4Add,
                                       base::AddWithWraparound);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_S256Load64SplatMemory64) {
  RunLoadSplatRevecTest<int64_t, true>(kExprS128Load64Splat, kExprI64x2Add,
                                       base::AddWithWraparound);
}

// Use load32splat for the reordered loadsplat test.
TEST_F(RunWasmSimdTest, RunWasmTurbofan_S256ReorderedLoad32Splat) {
  if (!CpuFeatures::IsSupported(AVX2)) return;

  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  constexpr int mem_index = 64;  // LoadSplat from mem index 64 (bytes).
  constexpr uint8_t offset = 16;
  int32_t* memory = nullptr;
#define BUILD_REORDERED_LOADSPLAT                                              \
  memory = r.builder().template AddMemoryElems<int32_t>(                       \
      kWasmPageSize / 4, wasm::AddressType::kI32);                             \
  uint8_t temp1 = r.AllocateLocal(kWasmS128);                                  \
  uint8_t temp2 = r.AllocateLocal(kWasmS128);                                  \
  uint8_t temp3 = r.AllocateLocal(kWasmS128);                                  \
  uint8_t temp4 = r.AllocateLocal(kWasmS128);                                  \
                                                                               \
  /* Build fn perform two loadsplats from the same address. The first one will \
     be used as input of temp4. As temp4 will be stored to the higher 128-bit  \
     address, the first loadsplat will be identified as the second node in     \
     PackNode group */                                                         \
  r.Build(                                                                     \
      {WASM_LOCAL_SET(                                                         \
           temp1, WASM_SIMD_LOAD_OP(kExprS128Load32Splat, WASM_LOCAL_GET(0))), \
       WASM_LOCAL_SET(                                                         \
           temp2, WASM_SIMD_LOAD_OP(kExprS128Load32Splat, WASM_LOCAL_GET(0))), \
       WASM_LOCAL_SET(temp3, WASM_SIMD_BINOP(kExprI32x4Add,                    \
                                             WASM_SIMD_LOAD_MEM(WASM_I32V(0)), \
                                             WASM_LOCAL_GET(temp2))),          \
       WASM_LOCAL_SET(temp4, WASM_SIMD_BINOP(kExprI32x4Add,                    \
                                             WASM_SIMD_LOAD_MEM_OFFSET(        \
                                                 offset, WASM_I32V(0)),        \
                                             WASM_LOCAL_GET(temp1))),          \
                                                                               \
       WASM_SIMD_STORE_MEM(WASM_I32V(32), WASM_LOCAL_GET(temp3)),              \
       WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_I32V(32),                       \
                                  WASM_LOCAL_GET(temp4)),                      \
       WASM_ONE});

  {
    WasmRunner<int32_t, int32_t> r(TestExecutionTier::kTurbofan);
    TSSimd256VerifyScope ts_scope(r.zone());
    BUILD_REORDERED_LOADSPLAT

    r.builder().WriteMemory(&memory[1], 1);
    r.builder().WriteMemory(&memory[5], 1);
    for (int32_t x : compiler::ValueHelper::GetVector<int32_t>()) {
      // 64-th byte in memory is 16th element (int32) of memory.
      r.builder().WriteMemory(&memory[16], x);
      r.Call(mem_index);
      int32_t expected = base::AddWithWraparound(1, x);
      CHECK_EQ(expected, memory[9]);
      CHECK_EQ(expected, memory[13]);
    }
  }

  // Test for OOB.
  {
    WasmRunner<int32_t, int32_t> r(TestExecutionTier::kTurbofan);
    TSSimd256VerifyScope ts_scope(r.zone());
    BUILD_REORDERED_LOADSPLAT

    // Load splats load 4 bytes.
    for (uint32_t load_offset = kWasmPageSize - 3; load_offset < kWasmPageSize;
         ++load_offset) {
      CHECK_TRAP(r.Call(load_offset));
    }
  }
#undef BUILD_REORDERED_LOADSPLAT
}

template <typename S, typename T, bool reordered = false>
void RunLoadExtendRevecTest(WasmOpcode op) {
  if (!CpuFeatures::IsSupported(AVX2)) return;

  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  static_assert(sizeof(S) < sizeof(T),
                "load extend should go from smaller to larger type");
  constexpr int lanes_s = 16 / sizeof(S);
  constexpr int lanes_t = 16 / sizeof(T);
  constexpr uint8_t offset_s = 8;  // Load extend accesses 8 bytes value.
  constexpr uint8_t offset = 16;
  constexpr int mem_index = 0;  // Load from mem index 0 (bytes).

#define BUILD_LOADEXTEND(get_op, index)                                       \
  uint8_t temp1 = r.AllocateLocal(kWasmS128);                                 \
  uint8_t temp2 = r.AllocateLocal(kWasmS128);                                 \
                                                                              \
  r.Build({WASM_LOCAL_SET(temp1, WASM_SIMD_LOAD_OP(op, get_op(index))),       \
           WASM_LOCAL_SET(                                                    \
               temp2, WASM_SIMD_LOAD_OP_OFFSET(op, get_op(index), offset_s)), \
                                                                              \
           /* Store the result to the 16-th byte, which is lanes-th element   \
              (size S) of memory. */                                          \
           WASM_SIMD_STORE_MEM(WASM_I32V(16), WASM_LOCAL_GET(temp1)),         \
           WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_I32V(16),                  \
                                      WASM_LOCAL_GET(temp2)),                 \
           WASM_ONE});

#define BUILD_REORDERED_LOADEXTEND(get_op, index)                             \
  uint8_t temp1 = r.AllocateLocal(kWasmS128);                                 \
  uint8_t temp2 = r.AllocateLocal(kWasmS128);                                 \
                                                                              \
  r.Build({WASM_LOCAL_SET(                                                    \
               temp2, WASM_SIMD_LOAD_OP_OFFSET(op, get_op(index), offset_s)), \
           WASM_LOCAL_SET(temp1, WASM_SIMD_LOAD_OP(op, get_op(index))),       \
                                                                              \
           /* Store the result to the 16-th byte, which is lanes-th element   \
              (size S) of memory. */                                          \
           WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_I32V(16),                  \
                                      WASM_LOCAL_GET(temp2)),                 \
           WASM_SIMD_STORE_MEM(WASM_I32V(16), WASM_LOCAL_GET(temp1)),         \
           WASM_ONE});

  {
    WasmRunner<int32_t> r(TestExecutionTier::kTurbofan);
    TSSimd256VerifyScope ts_scope(r.zone());
    S* memory = r.builder().AddMemoryElems<S>(kWasmPageSize / sizeof(S));
    if constexpr (reordered) {
      BUILD_REORDERED_LOADEXTEND(WASM_I32V, mem_index)
    } else {
      BUILD_LOADEXTEND(WASM_I32V, mem_index)
    }

    for (S x : compiler::ValueHelper::GetVector<S>()) {
      for (int i = 0; i < lanes_s; i++) {
        r.builder().WriteMemory(&memory[i], x);
      }
      r.Call();
      for (int i = 0; i < 2 * lanes_t; i++) {
        CHECK_EQ(static_cast<T>(x), reinterpret_cast<T*>(&memory[lanes_s])[i]);
      }
    }
  }

  // Test for OOB.
  {
    WasmRunner<int32_t, uint32_t> r(TestExecutionTier::kTurbofan);
    TSSimd256VerifyScope ts_scope(r.zone());
    r.builder().AddMemoryElems<S>(kWasmPageSize / sizeof(S));
    if constexpr (reordered) {
      BUILD_REORDERED_LOADEXTEND(WASM_LOCAL_GET, 0)
    } else {
      BUILD_LOADEXTEND(WASM_LOCAL_GET, 0)
    }

    // Load extends load 8 bytes, so should trap from -7.
    for (uint32_t load_offset = kWasmPageSize - 7; load_offset < kWasmPageSize;
         ++load_offset) {
      CHECK_TRAP(r.Call(load_offset));
    }
  }
#undef BUILD_REORDERED_LOADEXTEND
#undef BUILD_LOADEXTEND
}

TEST_F(RunWasmSimdTest, S128Load8x8U) {
  RunLoadExtendRevecTest<uint8_t, uint16_t>(kExprS128Load8x8U);
}

TEST_F(RunWasmSimdTest, S128Load8x8S) {
  RunLoadExtendRevecTest<int8_t, int16_t>(kExprS128Load8x8S);
}

TEST_F(RunWasmSimdTest, S128Load16x4U) {
  RunLoadExtendRevecTest<uint16_t, uint32_t>(kExprS128Load16x4U);
}

TEST_F(RunWasmSimdTest, S128Load16x4S) {
  RunLoadExtendRevecTest<int16_t, int32_t>(kExprS128Load16x4S);
}

TEST_F(RunWasmSimdTest, S128Load32x2U) {
  RunLoadExtendRevecTest<uint32_t, uint64_t>(kExprS128Load32x2U);
}

TEST_F(RunWasmSimdTest, S128Load32x2S) {
  RunLoadExtendRevecTest<int32_t, int64_t>(kExprS128Load32x2S);
}

// Use Load8x8U for reorder test.
TEST_F(RunWasmSimdTest, S128Load8x8UReorder) {
  RunLoadExtendRevecTest<uint8_t, uint16_t, true>(kExprS128Load8x8U);
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I8x32Splat) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX) || !CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t, int8_t> r(TestExecutionTier::kTurbofan);
  int8_t* memory = r.builder().AddMemoryElems<int8_t>(32);
  int8_t param1 = 0;
  {
    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveOpWithKind<
                      compiler::turboshaft::Simd256SplatOp,
                      compiler::turboshaft::Simd256SplatOp::Kind::kI8x32>);
    r.Build({WASM_SIMD_STORE_MEM_OFFSET(
                 16, WASM_ZERO, WASM_SIMD_I8x16_SPLAT(WASM_LOCAL_GET(param1))),
             WASM_SIMD_STORE_MEM(WASM_ZERO,
                                 WASM_SIMD_I8x16_SPLAT(WASM_LOCAL_GET(param1))),
             WASM_ONE});
  }
  FOR_INT8_INPUTS(x) {
    r.Call(x);
    for (int i = 0; i < 32; ++i) {
      CHECK_EQ(x, r.builder().ReadMemory(&memory[i]));
    }
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I16x16Splat) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX) || !CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t, int16_t> r(TestExecutionTier::kTurbofan);
  int16_t* memory = r.builder().AddMemoryElems<int16_t>(16);
  int16_t param1 = 0;
  {
    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveOpWithKind<
                      compiler::turboshaft::Simd256SplatOp,
                      compiler::turboshaft::Simd256SplatOp::Kind::kI16x16>);
    r.Build({WASM_SIMD_STORE_MEM_OFFSET(
                 16, WASM_ZERO, WASM_SIMD_I16x8_SPLAT(WASM_LOCAL_GET(param1))),
             WASM_SIMD_STORE_MEM(WASM_ZERO,
                                 WASM_SIMD_I16x8_SPLAT(WASM_LOCAL_GET(param1))),
             WASM_ONE});
  }
  FOR_INT16_INPUTS(x) {
    r.Call(x);
    for (int i = 0; i < 16; ++i) {
      CHECK_EQ(x, r.builder().ReadMemory(&memory[i]));
    }
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I32x8Splat) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX) || !CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  int32_t* memory = r.builder().AddMemoryElems<int32_t>(8);
  int32_t param1 = 0;

  {
    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveOpWithKind<
                      compiler::turboshaft::Simd256SplatOp,
                      compiler::turboshaft::Simd256SplatOp::Kind::kI32x8>);
    r.Build({WASM_SIMD_STORE_MEM_OFFSET(
                 16, WASM_ZERO, WASM_SIMD_I32x4_SPLAT(WASM_LOCAL_GET(param1))),
             WASM_SIMD_STORE_MEM(WASM_ZERO,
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

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I32x8SplatConst) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX) || !CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t> r(TestExecutionTier::kTurbofan);
  int32_t* memory = r.builder().AddMemoryElems<int32_t>(8);
  constexpr int32_t x = 5;

  {
    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveOpWithKind<
                      compiler::turboshaft::Simd256SplatOp,
                      compiler::turboshaft::Simd256SplatOp::Kind::kI32x8>);
    r.Build(
        {WASM_SIMD_STORE_MEM_OFFSET(16, WASM_ZERO,
                                    WASM_SIMD_I32x4_SPLAT(WASM_I32V(x))),
         WASM_SIMD_STORE_MEM(WASM_ZERO, WASM_SIMD_I32x4_SPLAT(WASM_I32V(x))),
         WASM_ONE});
  }

  r.Call();
  for (int i = 0; i < 8; ++i) {
    CHECK_EQ(x, r.builder().ReadMemory(&memory[i]));
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_Simd256AsSimd128) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX) || !CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t> r(TestExecutionTier::kTurbofan);
  int32_t* memory = r.builder().AddMemoryElems<int32_t>(20);
  constexpr int32_t x = 5;
  uint8_t temp1 = r.AllocateLocal(kWasmS128);
  uint8_t temp2 = r.AllocateLocal(kWasmS128);
  uint8_t temp3 = r.AllocateLocal(kWasmS128);
  uint8_t temp4 = r.AllocateLocal(kWasmS128);
  constexpr std::array<int8_t, kSimd128Size> shuffle = {
      0, 1, 2,  3,  4,  5,  6,  7,
      8, 9, 10, 11, 16, 17, 18, 18};  // Generic I8x16Shuffle

  {
    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveOpWithKind<
                      compiler::turboshaft::Simd256SplatOp,
                      compiler::turboshaft::Simd256SplatOp::Kind::kI32x8>);
    r.Build({WASM_LOCAL_SET(temp1, WASM_SIMD_LOAD_MEM(WASM_ZERO)),
             WASM_LOCAL_SET(temp2, WASM_SIMD_LOAD_MEM_OFFSET(16, WASM_ZERO)),
             WASM_LOCAL_SET(
                 temp3, WASM_SIMD_BINOP(kExprI32x4Add, WASM_LOCAL_GET(temp1),
                                        WASM_SIMD_I32x4_SPLAT(WASM_I32V(x)))),
             WASM_LOCAL_SET(
                 temp4, WASM_SIMD_BINOP(kExprI32x4Add, WASM_LOCAL_GET(temp2),
                                        WASM_SIMD_I32x4_SPLAT(WASM_I32V(x)))),

             WASM_SIMD_STORE_MEM_OFFSET(32, WASM_ZERO, WASM_LOCAL_GET(temp3)),
             WASM_SIMD_STORE_MEM_OFFSET(48, WASM_ZERO, WASM_LOCAL_GET(temp4)),
             WASM_SIMD_STORE_MEM_OFFSET(
                 64, WASM_ZERO,
                 WASM_SIMD_I8x16_SHUFFLE_OP(kExprI8x16Shuffle, shuffle,
                                            WASM_SIMD_I32x4_SPLAT(WASM_I32V(x)),
                                            WASM_LOCAL_GET(temp1))),
             WASM_ONE});
  }

  r.Call();
  for (int i = 0; i < 8; ++i) {
    CHECK_EQ(r.builder().ReadMemory(&memory[i + 8]),
             r.builder().ReadMemory(&memory[i]) + x);
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_I64x4Splat) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX) || !CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t, int64_t> r(TestExecutionTier::kTurbofan);
  int64_t* memory = r.builder().AddMemoryElems<int64_t>(4);
  int64_t param1 = 0;
  {
    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveOpWithKind<
                      compiler::turboshaft::Simd256SplatOp,
                      compiler::turboshaft::Simd256SplatOp::Kind::kI64x4>);
    r.Build({WASM_SIMD_STORE_MEM_OFFSET(
                 16, WASM_ZERO, WASM_SIMD_I64x2_SPLAT(WASM_LOCAL_GET(param1))),
             WASM_SIMD_STORE_MEM(WASM_ZERO,
                                 WASM_SIMD_I64x2_SPLAT(WASM_LOCAL_GET(param1))),
             WASM_ONE});
  }

  FOR_INT64_INPUTS(x) {
    r.Call(x);
    for (int i = 0; i < 4; ++i) {
      CHECK_EQ(x, r.builder().ReadMemory(&memory[i]));
    }
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F16x16Splat) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  EXPERIMENTAL_FLAG_SCOPE(fp16);
  if (!CpuFeatures::IsSupported(AVX2) || !CpuFeatures::IsSupported(F16C)) {
    return;
  }
  WasmRunner<int32_t, float> r(TestExecutionTier::kTurbofan);
  uint16_t* memory = r.builder().AddMemoryElems<uint16_t>(16);
  float param1 = 0;
  {
    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveOpWithKind<
                      compiler::turboshaft::Simd256SplatOp,
                      compiler::turboshaft::Simd256SplatOp::Kind::kF16x16>);
    r.Build({WASM_SIMD_STORE_MEM_OFFSET(
                 16, WASM_ZERO, WASM_SIMD_F16x8_SPLAT(WASM_LOCAL_GET(param1))),
             WASM_SIMD_STORE_MEM(WASM_ZERO,
                                 WASM_SIMD_F16x8_SPLAT(WASM_LOCAL_GET(param1))),
             WASM_ONE});
  }

  FOR_FLOAT32_INPUTS(x) {
    r.Call(x);
    uint16_t expected = fp16_ieee_from_fp32_value(x);
    for (int i = 0; i < 16; ++i) {
      if (std::isnan(x)) {
        CHECK(isnan(r.builder().ReadMemory(&memory[i])));
      } else {
        CHECK_EQ(expected, r.builder().ReadMemory(&memory[i]));
      }
    }
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F32x8Splat) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t, float> r(TestExecutionTier::kTurbofan);
  float* memory = r.builder().AddMemoryElems<float>(8);
  float param1 = 0;
  {
    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveOpWithKind<
                      compiler::turboshaft::Simd256SplatOp,
                      compiler::turboshaft::Simd256SplatOp::Kind::kF32x8>);
    r.Build({WASM_SIMD_STORE_MEM_OFFSET(
                 16, WASM_ZERO, WASM_SIMD_F32x4_SPLAT(WASM_LOCAL_GET(param1))),
             WASM_SIMD_STORE_MEM(WASM_ZERO,
                                 WASM_SIMD_F32x4_SPLAT(WASM_LOCAL_GET(param1))),
             WASM_ONE});
  }

  FOR_FLOAT32_INPUTS(x) {
    r.Call(x);
    for (int i = 0; i < 8; ++i) {
      if (std::isnan(x)) {
        CHECK(std::isnan(r.builder().ReadMemory(&memory[i])));
      } else {
        CHECK_EQ(x, r.builder().ReadMemory(&memory[i]));
      }
    }
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_F64x4Splat) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t, double> r(TestExecutionTier::kTurbofan);
  double* memory = r.builder().AddMemoryElems<double>(4);
  double param1 = 0;
  {
    TSSimd256VerifyScope ts_scope(
        r.zone(), TSSimd256VerifyScope::VerifyHaveOpWithKind<
                      compiler::turboshaft::Simd256SplatOp,
                      compiler::turboshaft::Simd256SplatOp::Kind::kF64x4>);
    r.Build({WASM_SIMD_STORE_MEM_OFFSET(
                 16, WASM_ZERO, WASM_SIMD_F64x2_SPLAT(WASM_LOCAL_GET(param1))),
             WASM_SIMD_STORE_MEM(WASM_ZERO,
                                 WASM_SIMD_F64x2_SPLAT(WASM_LOCAL_GET(param1))),
             WASM_ONE});
  }

  FOR_FLOAT64_INPUTS(x) {
    r.Call(x);
    for (int i = 0; i < 4; ++i) {
      if (std::isnan(x)) {
        CHECK(std::isnan(r.builder().ReadMemory(&memory[i])));
      } else {
        CHECK_EQ(x, r.builder().ReadMemory(&memory[i]));
      }
    }
  }
}

TEST_F(RunWasmSimdTest, RunWasmTurbofan_Phi) {
  EXPERIMENTAL_FLAG_SCOPE(revectorize);
  if (!CpuFeatures::IsSupported(AVX) || !CpuFeatures::IsSupported(AVX2)) return;
  WasmRunner<int32_t, int32_t, int32_t> r(TestExecutionTier::kTurbofan);
  constexpr int32_t iteration = 8;
  constexpr uint32_t lanes = kSimd128Size / sizeof(int32_t);
  constexpr int32_t count = 2 * iteration * lanes;
  int32_t* memory = r.builder().AddMemoryElems<int32_t>(count);
  // Build fn perform add on 128 bit vectors a, store the result in b:
  // int32_t func(simd128* a, simd128* b) {
  //   simd128 sum1 = sum2 = 0;
  //   for (int i = 0; i < 8; i++) {
  //     sum1 += *a;
  //     sum2 += *(a+1);
  //     a += 2;
  //   }
  //   *b = sum1;
  //   *(b+1) = sum2;
  // }
  uint8_t param1 = 0;
  uint8_t param2 = 1;
  uint8_t index = r.AllocateLocal(kWasmI32);
  uint8_t sum1 = r.AllocateLocal(kWasmS128);
  uint8_t sum2 = r.AllocateLocal(kWasmS128);
  constexpr uint8_t offset = 16;
  {
    TSSimd256VerifyScope ts_scope(r.zone());
    r.Build(
        {WASM_LOCAL_SET(index, WASM_I32V(0)),
         WASM_LOCAL_SET(sum1, WASM_SIMD_I32x4_SPLAT(WASM_I32V(0))),
         WASM_LOCAL_SET(sum2, WASM_LOCAL_GET(sum1)),
         WASM_LOOP(
             WASM_LOCAL_SET(
                 sum1,
                 WASM_SIMD_BINOP(kExprI32x4Add, WASM_LOCAL_GET(sum1),
                                 WASM_SIMD_LOAD_MEM(WASM_LOCAL_GET(param1)))),
             WASM_LOCAL_SET(
                 sum2, WASM_SIMD_BINOP(kExprI32x4Add, WASM_LOCAL_GET(sum2),
                                       WASM_SIMD_LOAD_MEM_OFFSET(
                                           offset, WASM_LOCAL_GET(param1)))),
             WASM_IF(WASM_I32_LTS(WASM_INC_LOCAL(index), WASM_I32V(iteration)),
                     WASM_BR(1))),
         WASM_SIMD_STORE_MEM(WASM_LOCAL_GET(param2), WASM_LOCAL_GET(sum1)),
         WASM_SIMD_STORE_MEM_OFFSET(offset, WASM_LOCAL_GET(param2),
                                    WASM_LOCAL_GET(sum2)),
         WASM_ONE});
  }
  for (int32_t x : compiler::ValueHelper::GetVector<int32_t>()) {
    for (int32_t y : compiler::ValueHelper::GetVector<int32_t>()) {
      for (int32_t i = 0; i < iteration; i++) {
        for (uint32_t j = 0; j < lanes; j++) {
          r.builder().WriteMemory(&memory[i * 2 * lanes + j], x);
          r.builder().WriteMemory(&memory[i * 2 * lanes + j + lanes], y);
        }
      }
      r.Call(0, iteration * 2 * kSimd128Size);
      int32_t* output = reinterpret_cast<int32_t*>(memory + count);
      for (uint32_t i = 0; i < lanes; i++) {
        CHECK_EQ(x * iteration, output[i]);
        CHECK_EQ(y * iteration, output[i + lanes]);
      }
    }
  }
}

}  // namespace v8::internal::wasm::test_run_wasm_simd_revec

#endif  // V8_ENABLE_WASM_SIMD256_REVEC
