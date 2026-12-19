// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/compiler/turboshaft/instruction-selection-normalization-reducer.h"

#include <algorithm>
#include <array>
#include <cstdint>

#include "src/codegen/cpu-features.h"
#include "src/compiler/turboshaft/dead-code-elimination-reducer.h"
#include "test/unittests/compiler/turboshaft/reducer-test.h"

namespace v8::internal::compiler::turboshaft {

using InstructionSelectionNormalizationReducerTest = ReducerTest;

#if V8_ENABLE_SIMD128 && defined(V8_TARGET_ARCH_ARM64)
namespace {

struct ShiftTruncateConfig {
  Simd128BinopOp::Kind narrow;
  Simd128BinopOp::Kind truncate;
  Simd128ShiftOp::Kind shl;
  Simd128ShiftOp::Kind shr;
};

constexpr ShiftTruncateConfig kShiftTruncateConfigs[] = {
    {Simd128BinopOp::Kind::kI8x16SConvertI16x8,
     Simd128BinopOp::Kind::kI8x16TruncateI16x8, Simd128ShiftOp::Kind::kI16x8Shl,
     Simd128ShiftOp::Kind::kI16x8ShrS},
    {Simd128BinopOp::Kind::kI8x16UConvertI16x8,
     Simd128BinopOp::Kind::kI8x16TruncateI16x8, Simd128ShiftOp::Kind::kI16x8Shl,
     Simd128ShiftOp::Kind::kI16x8ShrU},
    {Simd128BinopOp::Kind::kI16x8SConvertI32x4,
     Simd128BinopOp::Kind::kI16x8TruncateI32x4, Simd128ShiftOp::Kind::kI32x4Shl,
     Simd128ShiftOp::Kind::kI32x4ShrS},
    {Simd128BinopOp::Kind::kI16x8UConvertI32x4,
     Simd128BinopOp::Kind::kI16x8TruncateI32x4, Simd128ShiftOp::Kind::kI32x4Shl,
     Simd128ShiftOp::Kind::kI32x4ShrU},
};

}  // namespace

TEST_F(InstructionSelectionNormalizationReducerTest,
       RightShiftSimd128Truncate) {
  // Input:
  //   I8x16{S,U}ConvertI16x8(
  //       I16x8Shr{S,U}(left, 8), I16x8Shr{S,U}(right, 8))
  // Expected:
  //   I8x16TruncateI16x8(
  //       I16x8Shr{S,U}(left, 8), I16x8Shr{S,U}(right, 8))
  const RegisterRepresentation simd_rep = RegisterRepresentation::Simd128();
  const std::array parameter_reps = {simd_rep, simd_rep};
  for (const ShiftTruncateConfig& config : kShiftTruncateConfigs) {
    const int narrow_lane_bits =
        ElementSizeInBits(Simd128BinopOp::input_element_rep(config.narrow)) / 2;
    for (bool zero_upper : {false, true}) {
      TestInstance test = CreateFromGraph(
          base::VectorOf(parameter_reps),
          [&](TestInstance& t) {
            const V<Word32> shift_amount =
                t.Asm().Word32Constant(narrow_lane_bits);
            const V<Simd128> left =
                t.Capture(t.Asm().Simd128Shift(t.GetParameter<Simd128>(0),
                                               shift_amount, config.shr),
                          "shifted_left");
            const V<Simd128> right =
                zero_upper ? t.Asm().Simd128Constant(Simd128ConstantOp::kZero)
                           : t.Asm().Simd128Shift(t.GetParameter<Simd128>(1),
                                                  shift_amount, config.shr);
            t.Capture(right, "right");
            t.Asm().Return(t.Capture(
                t.Asm().Simd128Binop(left, right, config.narrow), "truncate"));
          },
          true);
      test.Run<InstructionSelectionNormalizationReducer>();
      const auto* truncate = test.GetCapturedAs<Simd128BinopOp>("truncate");
      ASSERT_NE(truncate, nullptr);
      EXPECT_EQ(config.truncate, truncate->kind);
      EXPECT_TRUE(test.GetCapture("shifted_left").Is(truncate->left()));
      EXPECT_TRUE(test.GetCapture("right").Is(truncate->right()));
    }
  }
}

TEST_F(InstructionSelectionNormalizationReducerTest,
       LeftRightShiftSimd128Truncate) {
  // Input:
  //   I8x16{S,U}ConvertI16x8(
  //       I16x8Shr{S,U}(I16x8Shl(left, n), 8),
  //       I16x8Shr{S,U}(I16x8Shl(right, n), 8))
  // Expected (n = 8):
  //   I8x16TruncateI16x8(left, right)
  // Expected (n = 7):
  //   I8x16TruncateI16x8(
  //       I16x8Shr{S,U}(I16x8Shl(left, 7), 8),
  //       I16x8Shr{S,U}(I16x8Shl(right, 7), 8))
  const RegisterRepresentation simd_rep = RegisterRepresentation::Simd128();
  const std::array parameter_reps = {simd_rep, simd_rep};
  for (const ShiftTruncateConfig& config : kShiftTruncateConfigs) {
    const int wide_lane_bits =
        ElementSizeInBits(Simd128BinopOp::input_element_rep(config.narrow));
    const int narrow_lane_bits = wide_lane_bits / 2;
    struct TestCase {
      int left_amount;
      int right_amount;
      bool remove_shifts;
    };
    const TestCase test_cases[] = {
        {narrow_lane_bits, narrow_lane_bits, true},
        {narrow_lane_bits - 1, narrow_lane_bits, false},
        {wide_lane_bits + narrow_lane_bits, narrow_lane_bits, true},
        {narrow_lane_bits, -narrow_lane_bits, true},
        {narrow_lane_bits, narrow_lane_bits + 1, false},
        {wide_lane_bits + narrow_lane_bits, wide_lane_bits + narrow_lane_bits,
         true},
    };
    for (const TestCase& test_case : test_cases) {
      TestInstance test = CreateFromGraph(
          base::VectorOf(parameter_reps),
          [&](TestInstance& t) {
            V<Simd128> left = t.Capture(t.GetParameter<Simd128>(0), "left");
            V<Simd128> right = t.Capture(t.GetParameter<Simd128>(1), "right");
            const V<Word32> left_amount =
                t.Asm().Word32Constant(test_case.left_amount);
            left = t.Asm().Simd128Shift(left, left_amount, config.shl);
            right = t.Asm().Simd128Shift(right, left_amount, config.shl);
            const V<Word32> right_amount =
                t.Asm().Word32Constant(test_case.right_amount);
            left =
                t.Capture(t.Asm().Simd128Shift(left, right_amount, config.shr),
                          "shifted_left");
            right =
                t.Capture(t.Asm().Simd128Shift(right, right_amount, config.shr),
                          "shifted_right");
            t.Asm().Return(t.Capture(
                t.Asm().Simd128Binop(left, right, config.narrow), "truncate"));
          },
          true);
      test.Run<InstructionSelectionNormalizationReducer>();
      const Simd128BinopOp* truncate =
          test.GetCapturedAs<Simd128BinopOp>("truncate");
      ASSERT_NE(truncate, nullptr);
      EXPECT_EQ(config.truncate, truncate->kind);
      EXPECT_TRUE(
          test.GetCapture(test_case.remove_shifts ? "left" : "shifted_left")
              .Is(truncate->left()));
      EXPECT_TRUE(
          test.GetCapture(test_case.remove_shifts ? "right" : "shifted_right")
              .Is(truncate->right()));
    }
  }
}

TEST_F(InstructionSelectionNormalizationReducerTest,
       LeftRightShiftSimd128TruncateZeroUpperHalf) {
  // Input:
  //   I8x16{S,U}ConvertI16x8(I16x8Shr{S,U}(I16x8Shl(input, 8), n), zero)
  // Expected (n = 8):
  //   I8x16TruncateI16x8(input, zero)
  // Expected (n = 9):
  //   I8x16TruncateI16x8(I16x8Shr{S,U}(I16x8Shl(input, 8), 9), zero)
  const std::array parameter_reps = {RegisterRepresentation::Simd128()};
  for (const ShiftTruncateConfig& config : kShiftTruncateConfigs) {
    const int narrow_lane_bits =
        ElementSizeInBits(Simd128BinopOp::input_element_rep(config.narrow)) / 2;
    for (int right_amount : {narrow_lane_bits, narrow_lane_bits + 1}) {
      TestInstance test = CreateFromGraph(
          base::VectorOf(parameter_reps),
          [&](TestInstance& t) {
            const V<Simd128> input =
                t.Capture(t.GetParameter<Simd128>(0), "input");
            const V<Simd128> shl = t.Asm().Simd128Shift(
                input, t.Asm().Word32Constant(narrow_lane_bits), config.shl);
            const V<Simd128> shr = t.Capture(
                t.Asm().Simd128Shift(shl, t.Asm().Word32Constant(right_amount),
                                     config.shr),
                "shifted");
            const V<Simd128> zero = t.Capture(
                t.Asm().Simd128Constant(Simd128ConstantOp::kZero), "zero");
            t.Asm().Return(t.Capture(
                t.Asm().Simd128Binop(shr, zero, config.narrow), "truncate"));
          },
          true);
      test.Run<InstructionSelectionNormalizationReducer>();
      const auto* truncate = test.GetCapturedAs<Simd128BinopOp>("truncate");
      ASSERT_NE(truncate, nullptr);
      EXPECT_EQ(config.truncate, truncate->kind);
      const bool remove_shifts = right_amount == narrow_lane_bits;
      EXPECT_TRUE(test.GetCapture(remove_shifts ? "input" : "shifted")
                      .Is(truncate->left()));
      EXPECT_TRUE(test.GetCapture("zero").Is(truncate->right()));
    }
  }
}

TEST_F(InstructionSelectionNormalizationReducerTest,
       LeftRightShiftSimd128TruncateNoMatch) {
  // Input:
  //   low = I16x8ShrU(I16x8Shl(left, 8), 8)
  //   I8x16UConvertI16x8(low, I32x4ShrU(right, 8))
  //   I8x16UConvertI16x8(low, NonZeroConstant)
  // Expected: unchanged.
  using Kind = Simd128BinopOp::Kind;
  using ShiftKind = Simd128ShiftOp::Kind;
  const RegisterRepresentation simd_rep = RegisterRepresentation::Simd128();
  const std::array parameter_reps = {simd_rep, simd_rep};
  for (bool constant_upper : {false, true}) {
    TestInstance test = CreateFromGraph(
        base::VectorOf(parameter_reps),
        [&](TestInstance& t) {
          const V<Word32> amount = t.Asm().Word32Constant(8);
          V<Simd128> left = t.Asm().Simd128Shift(t.GetParameter<Simd128>(0),
                                                 amount, ShiftKind::kI16x8Shl);
          left = t.Capture(
              t.Asm().Simd128Shift(left, amount, ShiftKind::kI16x8ShrU),
              "left");
          V<Simd128> right;
          if (constant_upper) {
            std::array<uint8_t, kSimd128Size> upper{};
            upper.back() = 1;
            right = t.Asm().Simd128Constant(upper);
          } else {
            right = t.Asm().Simd128Shift(t.GetParameter<Simd128>(1), amount,
                                         ShiftKind::kI32x4ShrU);
          }
          t.Capture(right, "right");
          t.Asm().Return(t.Capture(
              t.Asm().Simd128Binop(left, right, Kind::kI8x16UConvertI16x8),
              "narrow"));
        },
        true);
    test.Run<InstructionSelectionNormalizationReducer>();
    const auto* narrow = test.GetCapturedAs<Simd128BinopOp>("narrow");
    ASSERT_NE(narrow, nullptr);
    EXPECT_EQ(Kind::kI8x16UConvertI16x8, narrow->kind);
    EXPECT_TRUE(test.GetCapture("left").Is(narrow->left()));
    EXPECT_TRUE(test.GetCapture("right").Is(narrow->right()));
  }
}

TEST_F(InstructionSelectionNormalizationReducerTest,
       ReduceWideningLoadTransforms) {
  using TransformKind = Simd128LoadTransformOp::TransformKind;
  using UnaryKind = Simd128UnaryOp::Kind;
  struct TestCase {
    TransformKind transform_kind;
    UnaryKind extension_kind;
  };
  constexpr std::array test_cases = {
      TestCase{TransformKind::k8x8S, UnaryKind::kI16x8SConvertI8x16Low},
      TestCase{TransformKind::k8x8U, UnaryKind::kI16x8UConvertI8x16Low},
      TestCase{TransformKind::k16x4S, UnaryKind::kI32x4SConvertI16x8Low},
      TestCase{TransformKind::k16x4U, UnaryKind::kI32x4UConvertI16x8Low},
      TestCase{TransformKind::k32x2S, UnaryKind::kI64x2SConvertI32x4Low},
      TestCase{TransformKind::k32x2U, UnaryKind::kI64x2UConvertI32x4Low},
  };
  const std::array parameter_reps = {RegisterRepresentation::WordPtr(),
                                     RegisterRepresentation::WordPtr()};

  for (const TestCase& test_case : test_cases) {
    auto test = CreateFromGraph(
        base::VectorOf(parameter_reps),
        [test_case](TestInstance& t) {
          V<WordPtr> base = t.GetParameter<WordPtr>(0);
          V<WordPtr> index = t.GetParameter<WordPtr>(1);
          V<Simd128> load = t.Capture(t.Asm().Simd128LoadTransform(
                                          base, index, LoadOp::Kind::Trapping(),
                                          test_case.transform_kind, 8),
                                      "load");
          t.Asm().Return(load);
        },
        true);

    test.Run<InstructionSelectionNormalizationReducer>();

    const auto& reduction = test.GetCapture("load");
    const Simd128LoadTransformOp* load =
        reduction.GetFirst<Simd128LoadTransformOp>();
    const Simd128UnaryOp* extension = reduction.GetFirst<Simd128UnaryOp>();

    ASSERT_NE(load, nullptr);
    EXPECT_EQ(TransformKind::k64Zero, load->transform_kind);
    EXPECT_EQ(LoadOp::Kind::Trapping(), load->load_kind);
    EXPECT_EQ(8, load->offset);
    ASSERT_NE(extension, nullptr);
    EXPECT_EQ(test_case.extension_kind, extension->kind);
    EXPECT_EQ(test.graph().Index(*load), extension->input());
  }
}

class WasmDotNormalizationTest
    : public InstructionSelectionNormalizationReducerTest,
      public ::testing::WithParamInterface<bool> {};

INSTANTIATE_TEST_SUITE_P(SignedAndUnsigned, WasmDotNormalizationTest,
                         ::testing::Bool());

TEST_P(WasmDotNormalizationTest, ReduceWasmDotsToArmDot) {
  // Input:
  //   I32x4Add(
  //       I32x4DotI16x8S(I16x8{S,U}ConvertI8x16Low(left),
  //                      I16x8{S,U}ConvertI8x16Low(right)),
  //       I32x4DotI16x8S(I16x8{S,U}ConvertI8x16High(left),
  //                      I16x8{S,U}ConvertI8x16High(right)))
  // Expected:
  //   I32x4DotI8x16{S,U}(Shuffle(left), Shuffle(right))
  if (!CpuFeatures::IsSupported(DOTPROD)) GTEST_SKIP();

  using BinopKind = Simd128BinopOp::Kind;
  using UnaryKind = Simd128UnaryOp::Kind;
  constexpr std::array parameter_reps = {RegisterRepresentation::Simd128(),
                                         RegisterRepresentation::Simd128()};
  auto test = CreateFromGraph(
      base::VectorOf(parameter_reps),
      [is_unsigned = GetParam()](TestInstance& test_instance) {
        V<Simd128> left = test_instance.Capture(
            test_instance.GetParameter<Simd128>(0), "left");
        V<Simd128> right = test_instance.Capture(
            test_instance.GetParameter<Simd128>(1), "right");
        auto WasmDot = [&](UnaryKind extension_kind) {
          V<Simd128> left_extension =
              test_instance.Asm().Simd128Unary(left, extension_kind);
          V<Simd128> right_extension =
              test_instance.Asm().Simd128Unary(right, extension_kind);
          return test_instance.Asm().Simd128Binop(
              left_extension, right_extension, BinopKind::kI32x4DotI16x8S);
        };
        V<Simd128> low_dot =
            WasmDot(is_unsigned ? UnaryKind::kI16x8UConvertI8x16Low
                                : UnaryKind::kI16x8SConvertI8x16Low);
        V<Simd128> high_dot =
            WasmDot(is_unsigned ? UnaryKind::kI16x8UConvertI8x16High
                                : UnaryKind::kI16x8SConvertI8x16High);
        V<Simd128> add = test_instance.Asm().Simd128Binop(low_dot, high_dot,
                                                          BinopKind::kI32x4Add);
        test_instance.Asm().Return(test_instance.Capture(add, "add"));
      },
      true);

  test.Run<InstructionSelectionNormalizationReducer>();
  test.Run<DeadCodeEliminationReducer>();

  ASSERT_EQ(test.CountOp(Opcode::kSimd128Unary), 0u);
  ASSERT_EQ(test.CountOp(Opcode::kSimd128Binop), 1u);
  ASSERT_EQ(test.CountOp(Opcode::kSimd128Shuffle), 2u);
  const auto* dot = test.GetCapture("add").GetFirst<Simd128BinopOp>();
  ASSERT_NE(dot, nullptr);
  EXPECT_EQ(
      GetParam() ? BinopKind::kI32x4DotI8x16U : BinopKind::kI32x4DotI8x16S,
      dot->kind);

  constexpr std::array expected_shuffle = {0, 1, 8,  9,  2, 3, 10, 11,
                                           4, 5, 12, 13, 6, 7, 14, 15};
  auto CheckShuffle = [&](OpIndex input, const char* capture) {
    const auto* shuffle = test.graph().Get(input).TryCast<Simd128ShuffleOp>();
    ASSERT_NE(shuffle, nullptr);
    EXPECT_EQ(Simd128ShuffleOp::Kind::kI8x16, shuffle->kind);
    EXPECT_TRUE(test.GetCapture(capture).Is(shuffle->left()));
    EXPECT_EQ(shuffle->left(), shuffle->right());
    EXPECT_TRUE(std::equal(expected_shuffle.begin(), expected_shuffle.end(),
                           std::begin(shuffle->shuffle)));
  };
  CheckShuffle(dot->left(), "left");
  CheckShuffle(dot->right(), "right");
}

TEST_F(InstructionSelectionNormalizationReducerTest,
       ReduceWasmDotOfWideningLoads) {
  // Input:
  //   I32x4DotI16x8S(Load8x8{S,U}(left), Load8x8{S,U}(right))
  // Expected:
  //   I32x4ExtAddPairwiseI16x8{S,U}(
  //       I16x8ExtMulLowI8x16{S,U}(Load64Zero(left), Load64Zero(right)))
  using BinopKind = Simd128BinopOp::Kind;
  using TransformKind = Simd128LoadTransformOp::TransformKind;
  using UnaryKind = Simd128UnaryOp::Kind;
  constexpr std::array parameter_reps = {RegisterRepresentation::WordPtr(),
                                         RegisterRepresentation::WordPtr()};

  for (TransformKind transform_kind :
       {TransformKind::k8x8S, TransformKind::k8x8U}) {
    auto test = CreateFromGraph(
        base::VectorOf(parameter_reps),
        [transform_kind](TestInstance& test_instance) {
          V<Simd128> left = test_instance.Capture(
              test_instance.Asm().Simd128LoadTransform(
                  test_instance.GetParameter<WordPtr>(0),
                  test_instance.Asm().WordPtrConstant(0),
                  LoadOp::Kind::Trapping(), transform_kind, 0),
              "left");
          V<Simd128> right = test_instance.Capture(
              test_instance.Asm().Simd128LoadTransform(
                  test_instance.GetParameter<WordPtr>(1),
                  test_instance.Asm().WordPtrConstant(0),
                  LoadOp::Kind::Trapping(), transform_kind, 0),
              "right");
          V<Simd128> dot = test_instance.Capture(
              test_instance.Asm().Simd128Binop(left, right,
                                               BinopKind::kI32x4DotI16x8S),
              "dot");
          test_instance.Asm().Return(dot);
        },
        true);

    test.Run<InstructionSelectionNormalizationReducer>();
    test.Run<DeadCodeEliminationReducer>();

    ASSERT_EQ(test.CountOp(Opcode::kSimd128LoadTransform), 2u);
    ASSERT_EQ(test.CountOp(Opcode::kSimd128Unary), 1u);
    ASSERT_EQ(test.CountOp(Opcode::kSimd128Shuffle), 0u);
    ASSERT_EQ(test.CountOp(Opcode::kSimd128Binop), 1u);
    const bool is_signed = transform_kind == TransformKind::k8x8S;
    const auto* pairwise = test.GetCapture("dot").GetFirst<Simd128UnaryOp>();
    ASSERT_NE(pairwise, nullptr);
    EXPECT_EQ(is_signed ? UnaryKind::kI32x4ExtAddPairwiseI16x8S
                        : UnaryKind::kI32x4ExtAddPairwiseI16x8U,
              pairwise->kind);
    const auto& product =
        test.graph().Get(pairwise->input()).Cast<Simd128BinopOp>();
    EXPECT_EQ(is_signed ? BinopKind::kI16x8ExtMulLowI8x16S
                        : BinopKind::kI16x8ExtMulLowI8x16U,
              product.kind);
    EXPECT_TRUE(test.GetCapture("left").Is(product.left()));
    EXPECT_TRUE(test.GetCapture("right").Is(product.right()));
    for (OpIndex input : product.inputs()) {
      const auto& load = test.graph().Get(input).Cast<Simd128LoadTransformOp>();
      EXPECT_EQ(TransformKind::k64Zero, load.transform_kind);
    }
  }
}

TEST_F(InstructionSelectionNormalizationReducerTest,
       ReduceWideningMultiplication) {
  using BinopKind = Simd128BinopOp::Kind;
  using UnaryKind = Simd128UnaryOp::Kind;
  struct TestCase {
    BinopKind mul_kind;
    UnaryKind extension_kind;
    BinopKind extmul_kind;
  };
  constexpr std::array test_cases = {
      TestCase{BinopKind::kI16x8Mul, UnaryKind::kI16x8SConvertI8x16Low,
               BinopKind::kI16x8ExtMulLowI8x16S},
      TestCase{BinopKind::kI16x8Mul, UnaryKind::kI16x8SConvertI8x16High,
               BinopKind::kI16x8ExtMulHighI8x16S},
      TestCase{BinopKind::kI16x8Mul, UnaryKind::kI16x8UConvertI8x16Low,
               BinopKind::kI16x8ExtMulLowI8x16U},
      TestCase{BinopKind::kI16x8Mul, UnaryKind::kI16x8UConvertI8x16High,
               BinopKind::kI16x8ExtMulHighI8x16U},
      TestCase{BinopKind::kI32x4Mul, UnaryKind::kI32x4SConvertI16x8Low,
               BinopKind::kI32x4ExtMulLowI16x8S},
      TestCase{BinopKind::kI32x4Mul, UnaryKind::kI32x4SConvertI16x8High,
               BinopKind::kI32x4ExtMulHighI16x8S},
      TestCase{BinopKind::kI32x4Mul, UnaryKind::kI32x4UConvertI16x8Low,
               BinopKind::kI32x4ExtMulLowI16x8U},
      TestCase{BinopKind::kI32x4Mul, UnaryKind::kI32x4UConvertI16x8High,
               BinopKind::kI32x4ExtMulHighI16x8U},
      TestCase{BinopKind::kI64x2Mul, UnaryKind::kI64x2SConvertI32x4Low,
               BinopKind::kI64x2ExtMulLowI32x4S},
      TestCase{BinopKind::kI64x2Mul, UnaryKind::kI64x2SConvertI32x4High,
               BinopKind::kI64x2ExtMulHighI32x4S},
      TestCase{BinopKind::kI64x2Mul, UnaryKind::kI64x2UConvertI32x4Low,
               BinopKind::kI64x2ExtMulLowI32x4U},
      TestCase{BinopKind::kI64x2Mul, UnaryKind::kI64x2UConvertI32x4High,
               BinopKind::kI64x2ExtMulHighI32x4U},
  };
  constexpr std::array parameter_reps = {RegisterRepresentation::Simd128(),
                                         RegisterRepresentation::Simd128()};

  for (const TestCase& test_case : test_cases) {
    auto test = CreateFromGraph(
        base::VectorOf(parameter_reps),
        [test_case](TestInstance& t) {
          V<Simd128> left = t.Capture(t.GetParameter<Simd128>(0), "left");
          V<Simd128> right = t.Capture(t.GetParameter<Simd128>(1), "right");
          V<Simd128> left_extension =
              t.Asm().Simd128Unary(left, test_case.extension_kind);
          V<Simd128> right_extension =
              t.Asm().Simd128Unary(right, test_case.extension_kind);
          V<Simd128> mul = t.Asm().Simd128Binop(left_extension, right_extension,
                                                test_case.mul_kind);
          t.Asm().Return(t.Capture(mul, "mul"));
        },
        true);

    test.Run<InstructionSelectionNormalizationReducer>();

    const Simd128BinopOp* extmul =
        test.GetCapture("mul").GetFirst<Simd128BinopOp>();
    ASSERT_NE(extmul, nullptr);
    EXPECT_EQ(test_case.extmul_kind, extmul->kind);
    EXPECT_TRUE(test.GetCapture("left").Is(extmul->left()));
    EXPECT_TRUE(test.GetCapture("right").Is(extmul->right()));
  }
}
#endif  // V8_ENABLE_SIMD128 && V8_TARGET_ARCH_ARM64

}  // namespace v8::internal::compiler::turboshaft
