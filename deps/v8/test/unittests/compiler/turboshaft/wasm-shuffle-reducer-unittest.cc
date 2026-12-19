// Copyright 2025 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/compiler/turboshaft/wasm-shuffle-reducer.h"

#include "src/base/vector.h"
#include "src/compiler/backend/simd-shuffle.h"
#include "src/compiler/turboshaft/assembler.h"
#include "src/compiler/turboshaft/copying-phase.h"
#include "src/compiler/turboshaft/dead-code-elimination-reducer.h"
#include "src/compiler/turboshaft/loop-unrolling-reducer.h"
#include "src/compiler/turboshaft/operations.h"
#include "src/compiler/turboshaft/representations.h"
#include "src/compiler/turboshaft/required-optimization-reducer.h"
#include "test/common/wasm/flag-utils.h"
#include "test/unittests/compiler/turboshaft/reducer-test.h"

namespace v8::internal::compiler::turboshaft {

#include "src/compiler/turboshaft/define-assembler-macros.inc"

TEST_F(ReducerTest, UnaryConvertLowShuffle) {
  // Expected reduced shuffle lengths when used solely by the given op.
  std::array test_list = {
      Simd128UnaryOp::Kind::kI16x8SConvertI8x16Low,
      Simd128UnaryOp::Kind::kI16x8UConvertI8x16Low,
      Simd128UnaryOp::Kind::kI32x4SConvertI16x8Low,
      Simd128UnaryOp::Kind::kI32x4UConvertI16x8Low,
      Simd128UnaryOp::Kind::kI64x2SConvertI32x4Low,
      Simd128UnaryOp::Kind::kI64x2UConvertI32x4Low,
  };

  for (auto kind : test_list) {
    SCOPED_TRACE(kind);
    OpIndex shuffle;
    auto test = CreateFromGraph(1, [&kind, &shuffle](auto& Asm) {
      auto left =
          __ Simd128Splat(__ Word32Constant(1), Simd128SplatOp::Kind::kI32x4);
      auto right =
          __ Simd128Splat(__ Word32Constant(0), Simd128SplatOp::Kind::kI32x4);
      constexpr uint8_t shuffle_bytes[kSimd128Size] = {0, 1, 2, 3, 4, 5, 6, 7,
                                                       0, 0, 0, 0, 0, 0, 0, 0};
      shuffle = __ Simd128Shuffle(left, right, Simd128ShuffleOp::Kind::kI8x16,
                                  shuffle_bytes);
      __ Return(__ Simd128Unary(shuffle, kind));
    });
    WasmShuffleAnalyzer analyzer(test.zone(), test.graph());
    analyzer.Run();
    EXPECT_TRUE(analyzer.ShouldReduce());
    EXPECT_TRUE(analyzer.GetDemandedBytes(&test.graph().Get(shuffle))
                    .IsLow(kSimd128HalfSize));
    test.Run<WasmShuffleReducer>();
  }
}

TEST_F(ReducerTest, UnaryConvertHighShuffle) {
  // Expected reduced shuffle lengths when used only by the given op.
  std::array test_list = {
      Simd128UnaryOp::Kind::kI16x8SConvertI8x16High,
      Simd128UnaryOp::Kind::kI16x8UConvertI8x16High,
      Simd128UnaryOp::Kind::kI32x4SConvertI16x8High,
      Simd128UnaryOp::Kind::kI32x4UConvertI16x8High,
      Simd128UnaryOp::Kind::kI64x2SConvertI32x4High,
      Simd128UnaryOp::Kind::kI64x2UConvertI32x4High,
  };

  for (auto kind : test_list) {
    SCOPED_TRACE(kind);
    OpIndex shuffle;
    auto test = CreateFromGraph(1, [&kind, &shuffle](auto& Asm) {
      auto left =
          __ Simd128Splat(__ Word32Constant(1), Simd128SplatOp::Kind::kI32x4);
      auto right =
          __ Simd128Splat(__ Word32Constant(0), Simd128SplatOp::Kind::kI32x4);
      constexpr uint8_t shuffle_bytes[kSimd128Size] = {0, 1, 2, 3, 4, 5, 6, 7,
                                                       0, 0, 0, 0, 0, 0, 0, 0};
      shuffle = __ Simd128Shuffle(left, right, Simd128ShuffleOp::Kind::kI8x16,
                                  shuffle_bytes);
      __ Return(__ Simd128Unary(shuffle, kind));
    });
    WasmShuffleAnalyzer analyzer(test.zone(), test.graph());
    analyzer.Run();
    EXPECT_FALSE(analyzer.ShouldReduce());
    test.Run<WasmShuffleReducer>();
  }
}

TEST_F(ReducerTest, UnaryConvertTwoChainedShuffle) {
  // Expected reduced shuffle lengths when used only by the first op, itself
  // used only by the second.
  std::array<
      std::tuple<Simd128UnaryOp::Kind, Simd128UnaryOp::Kind, DemandedBytes>, 6>
      test_list = {{
          {Simd128UnaryOp::Kind::kI16x8SConvertI8x16Low,
           Simd128UnaryOp::Kind::kI32x4SConvertI16x8Low,
           DemandedBytes::Low<4>()},
          {Simd128UnaryOp::Kind::kI16x8UConvertI8x16Low,
           Simd128UnaryOp::Kind::kI32x4UConvertI16x8Low,
           DemandedBytes::Low<4>()},
          {Simd128UnaryOp::Kind::kI32x4SConvertI16x8Low,
           Simd128UnaryOp::Kind::kI64x2SConvertI32x4Low,
           DemandedBytes::Low<4>()},
          {Simd128UnaryOp::Kind::kI32x4SConvertI16x8Low,
           Simd128UnaryOp::Kind::kI64x2SConvertI32x4Low,
           DemandedBytes::Low<4>()},
          {Simd128UnaryOp::Kind::kI16x8SConvertI8x16Low,
           Simd128UnaryOp::Kind::kI32x4SConvertI16x8High,
           DemandedBytes::Low<kSimd128HalfSize>()},
          {Simd128UnaryOp::Kind::kI16x8UConvertI8x16High,
           Simd128UnaryOp::Kind::kI32x4UConvertI16x8Low,
           DemandedBytes::Low<kSimd128Size>()},
      }};

  for (auto const& [first_kind, second_kind, expected_demanded] : test_list) {
    OpIndex shuffle;
    SCOPED_TRACE(first_kind);
    SCOPED_TRACE(second_kind);
    auto test = CreateFromGraph(1, [&first_kind, &second_kind,
                                    &shuffle](auto& Asm) {
      auto left =
          __ Simd128Splat(__ Word32Constant(1), Simd128SplatOp::Kind::kI32x4);
      auto right =
          __ Simd128Splat(__ Word32Constant(0), Simd128SplatOp::Kind::kI32x4);
      constexpr uint8_t shuffle_bytes[kSimd128Size] = {0, 1, 2, 3, 4, 5, 6, 7,
                                                       0, 0, 0, 0, 0, 0, 0, 0};
      shuffle = __ Simd128Shuffle(left, right, Simd128ShuffleOp::Kind::kI8x16,
                                  shuffle_bytes);
      __ Return(
          __ Simd128Unary(__ Simd128Unary(shuffle, first_kind), second_kind));
    });
    WasmShuffleAnalyzer analyzer(test.zone(), test.graph());
    analyzer.Run();
    if (expected_demanded.IsAll()) {
      EXPECT_FALSE(analyzer.ShouldReduce());
    } else {
      EXPECT_TRUE(analyzer.ShouldReduce());
      auto demanded = analyzer.GetDemandedBytes(&test.graph().Get(shuffle));
      EXPECT_EQ(demanded.bytes(), expected_demanded.bytes());
    }
    test.Run<WasmShuffleReducer>();
  }
}

TEST_F(ReducerTest, UnaryConvertThreeChainedShuffle) {
  // Expected reduced shuffle lengths when used in a chain of three
  // conversions, each with a single use.
  std::array<std::tuple<Simd128UnaryOp::Kind, Simd128UnaryOp::Kind,
                        Simd128UnaryOp::Kind, DemandedBytes>,
             2>
      test_list = {{
          {Simd128UnaryOp::Kind::kI16x8SConvertI8x16Low,
           Simd128UnaryOp::Kind::kI32x4SConvertI16x8Low,
           Simd128UnaryOp::Kind::kI64x2SConvertI32x4Low,
           DemandedBytes::Low<2>()},
          {Simd128UnaryOp::Kind::kI16x8UConvertI8x16Low,
           Simd128UnaryOp::Kind::kI32x4UConvertI16x8Low,
           Simd128UnaryOp::Kind::kI64x2UConvertI32x4Low,
           DemandedBytes::Low<2>()},
      }};

  for (auto const& [first_kind, second_kind, third_kind, expected_demanded] :
       test_list) {
    SCOPED_TRACE(first_kind);
    SCOPED_TRACE(second_kind);
    OpIndex shuffle;
    auto test = CreateFromGraph(1, [&first_kind, &second_kind, &third_kind,
                                    &shuffle](auto& Asm) {
      auto left =
          __ Simd128Splat(__ Word32Constant(1), Simd128SplatOp::Kind::kI32x4);
      auto right =
          __ Simd128Splat(__ Word32Constant(0), Simd128SplatOp::Kind::kI32x4);
      constexpr uint8_t shuffle_bytes[kSimd128Size] = {0, 1, 2, 3, 4, 5, 6, 7,
                                                       0, 0, 0, 0, 0, 0, 0, 0};
      shuffle = __ Simd128Shuffle(left, right, Simd128ShuffleOp::Kind::kI8x16,
                                  shuffle_bytes);
      __ Return(__ Simd128Unary(
          __ Simd128Unary(__ Simd128Unary(shuffle, first_kind), second_kind),
          third_kind));
    });
    WasmShuffleAnalyzer analyzer(test.zone(), test.graph());
    analyzer.Run();
    EXPECT_TRUE(analyzer.ShouldReduce());
    EXPECT_EQ(analyzer.GetDemandedBytes(&test.graph().Get(shuffle)).bytes(),
              expected_demanded.bytes());
    test.Run<WasmShuffleReducer>();
  }
}

TEST_F(ReducerTest, BinaryExtLowShuffle) {
  // Expected reduced shuffle lengths when used solely by the given op.
  std::array test_list = {
      Simd128BinopOp::Kind::kI16x8ExtMulLowI8x16S,
      Simd128BinopOp::Kind::kI16x8ExtMulLowI8x16U,
      Simd128BinopOp::Kind::kI32x4ExtMulLowI16x8S,
      Simd128BinopOp::Kind::kI32x4ExtMulLowI16x8U,
      Simd128BinopOp::Kind::kI64x2ExtMulLowI32x4S,
      Simd128BinopOp::Kind::kI64x2ExtMulLowI32x4U,
  };
  for (auto kind : test_list) {
    SCOPED_TRACE(kind);
    OpIndex left_shuffle;
    OpIndex right_shuffle;
    auto test = CreateFromGraph(1, [&kind, &left_shuffle,
                                    &right_shuffle](auto& Asm) {
      auto ShuffleKind = Simd128ShuffleOp::Kind::kI8x16;
      auto zero =
          __ Simd128Splat(__ Word32Constant(0), Simd128SplatOp::Kind::kI32x4);
      auto one =
          __ Simd128Splat(__ Word32Constant(1), Simd128SplatOp::Kind::kI32x4);
      auto two =
          __ Simd128Splat(__ Word32Constant(2), Simd128SplatOp::Kind::kI32x4);
      auto three =
          __ Simd128Splat(__ Word32Constant(3), Simd128SplatOp::Kind::kI32x4);
      constexpr uint8_t shuffle_bytes[kSimd128Size] = {0, 1, 2, 3, 4, 5, 6, 7,
                                                       0, 0, 0, 0, 0, 0, 0, 0};
      left_shuffle = __ Simd128Shuffle(zero, one, ShuffleKind, shuffle_bytes);
      right_shuffle = __ Simd128Shuffle(two, three, ShuffleKind, shuffle_bytes);
      __ Return(__ Simd128Binop(left_shuffle, right_shuffle, kind));
    });
    WasmShuffleAnalyzer analyzer(test.zone(), test.graph());
    analyzer.Run();
    EXPECT_TRUE(analyzer.ShouldReduce());
    EXPECT_TRUE(analyzer.GetDemandedBytes(&test.graph().Get(left_shuffle))
                    .IsLow(kSimd128HalfSize));
    EXPECT_TRUE(analyzer.GetDemandedBytes(&test.graph().Get(right_shuffle))
                    .IsLow(kSimd128HalfSize));
    test.Run<WasmShuffleReducer>();
  }
}

TEST_F(ReducerTest, BinaryPassThruShuffleWidensToLaneBoundary) {
  FLAG_SCOPE(wasm_deep_shuffle_opt);
  auto test = CreateFromGraph(1, [&](auto& Asm) {
    auto ShuffleKind = Simd128ShuffleOp::Kind::kI8x16;
    auto zero =
        __ Simd128Splat(__ Word32Constant(0), Simd128SplatOp::Kind::kI32x4);
    auto one =
        __ Simd128Splat(__ Word32Constant(1), Simd128SplatOp::Kind::kI32x4);
    auto two =
        __ Simd128Splat(__ Word32Constant(2), Simd128SplatOp::Kind::kI32x4);
    auto three =
        __ Simd128Splat(__ Word32Constant(3), Simd128SplatOp::Kind::kI32x4);
    auto four =
        __ Simd128Splat(__ Word32Constant(4), Simd128SplatOp::Kind::kI32x4);
    auto five =
        __ Simd128Splat(__ Word32Constant(5), Simd128SplatOp::Kind::kI32x4);
    constexpr uint8_t shuffle_bytes[kSimd128Size] = {0, 1, 2, 3, 4, 5, 6, 7,
                                                     0, 0, 0, 0, 0, 0, 0, 0};

    V<Simd128> unary_shuffle =
        Asm.Capture(__ Simd128Shuffle(zero, one, ShuffleKind, shuffle_bytes),
                    "unary_shuffle");
    V<Simd128> binary_left_shuffle =
        Asm.Capture(__ Simd128Shuffle(one, two, ShuffleKind, shuffle_bytes),
                    "binary_left_shuffle");
    V<Simd128> binary_right_shuffle =
        Asm.Capture(__ Simd128Shuffle(two, three, ShuffleKind, shuffle_bytes),
                    "binary_right_shuffle");
    V<Simd128> ternary_first_shuffle =
        Asm.Capture(__ Simd128Shuffle(three, four, ShuffleKind, shuffle_bytes),
                    "ternary_first_shuffle");
    V<Simd128> ternary_second_shuffle =
        Asm.Capture(__ Simd128Shuffle(four, five, ShuffleKind, shuffle_bytes),
                    "ternary_second_shuffle");
    V<Simd128> ternary_third_shuffle =
        Asm.Capture(__ Simd128Shuffle(five, zero, ShuffleKind, shuffle_bytes),
                    "ternary_third_shuffle");

    OpIndex unary =
        __ Simd128Unary(unary_shuffle, Simd128UnaryOp::Kind::kI8x16Abs);
    OpIndex binary = __ Simd128Binop(binary_left_shuffle, binary_right_shuffle,
                                     Simd128BinopOp::Kind::kI16x8Add);
    OpIndex ternary = __ Simd128Ternary(
        ternary_first_shuffle, ternary_second_shuffle, ternary_third_shuffle,
        Simd128TernaryOp::Kind::kI64x2RelaxedLaneSelect);

    OpIndex unary_binary =
        __ Simd128Binop(unary, binary, Simd128BinopOp::Kind::kS128Or);
    OpIndex result =
        __ Simd128Binop(unary_binary, ternary, Simd128BinopOp::Kind::kS128Or);
    __ Return(
        __ Simd128ExtractLane(result, Simd128ExtractLaneOp::Kind::kI8x16S, 0));
  });

  WasmShuffleAnalyzer analyzer(test.zone(), test.graph());
  analyzer.Run();
  EXPECT_TRUE(analyzer.ShouldReduce());
  EXPECT_TRUE(analyzer.GetDemandedBytes(test.GetCapture("unary_shuffle").Get())
                  .IsLow(1));
  EXPECT_TRUE(
      analyzer.GetDemandedBytes(test.GetCapture("binary_left_shuffle").Get())
          .IsLow(2));
  EXPECT_TRUE(
      analyzer.GetDemandedBytes(test.GetCapture("binary_right_shuffle").Get())
          .IsLow(2));
  EXPECT_TRUE(
      analyzer.GetDemandedBytes(test.GetCapture("ternary_first_shuffle").Get())
          .IsLow(8));
  EXPECT_TRUE(
      analyzer.GetDemandedBytes(test.GetCapture("ternary_second_shuffle").Get())
          .IsLow(8));
  EXPECT_TRUE(
      analyzer.GetDemandedBytes(test.GetCapture("ternary_third_shuffle").Get())
          .IsLow(8));
  test.Run<WasmShuffleReducer>();
}

TEST_F(ReducerTest, PassThruDepthLimit) {
  FLAG_SCOPE(wasm_deep_shuffle_opt);
  constexpr uint8_t kLimit = DemandedByteAnalysis::kMaxPassThruDepth;
  auto test_depth = std::to_array<uint8_t>({kLimit, kLimit + 1});

  for (uint8_t depth : test_depth) {
    SCOPED_TRACE(static_cast<int>(depth));
    auto test = CreateFromGraph(1, [depth](auto& Asm) {
      auto ShuffleKind = Simd128ShuffleOp::Kind::kI8x16;
      auto left =
          __ Simd128Splat(__ Word32Constant(1), Simd128SplatOp::Kind::kI32x4);
      auto right =
          __ Simd128Splat(__ Word32Constant(0), Simd128SplatOp::Kind::kI32x4);
      constexpr uint8_t shuffle_bytes[kSimd128Size] = {0, 1, 2, 3, 4, 5, 6, 7,
                                                       0, 0, 0, 0, 0, 0, 0, 0};
      OpIndex shuffle = Asm.Capture(
          __ Simd128Shuffle(left, right, ShuffleKind, shuffle_bytes),
          "shuffle");
      OpIndex value = shuffle;
      for (uint8_t i = 0; i < depth; ++i) {
        value = __ Simd128Unary(value, Simd128UnaryOp::Kind::kS128Not);
      }
      __ Return(
          __ Simd128ExtractLane(value, Simd128ExtractLaneOp::Kind::kI8x16S, 0));
    });

    WasmShuffleAnalyzer analyzer(test.zone(), test.graph());
    analyzer.Run();
    if (depth <= kLimit) {
      EXPECT_TRUE(analyzer.ShouldReduce());
      EXPECT_TRUE(
          analyzer.GetDemandedBytes(test.GetCapture("shuffle").Get()).IsLow(1));
    } else {
      EXPECT_FALSE(analyzer.ShouldReduce());
    }
    test.Run<WasmShuffleReducer>();
  }
}

TEST_F(ReducerTest, LowHalfOpsDoNotConsumePassThruDepth) {
  FLAG_SCOPE(wasm_deep_shuffle_opt);
  constexpr uint8_t kLimit = DemandedByteAnalysis::kMaxPassThruDepth;

  auto test = CreateFromGraph(1, [](auto& Asm) {
    auto ShuffleKind = Simd128ShuffleOp::Kind::kI8x16;
    auto left =
        __ Simd128Splat(__ Word32Constant(1), Simd128SplatOp::Kind::kI32x4);
    auto right =
        __ Simd128Splat(__ Word32Constant(0), Simd128SplatOp::Kind::kI32x4);
    constexpr uint8_t shuffle_bytes[kSimd128Size] = {0, 1, 2, 3, 4, 5, 6, 7,
                                                     0, 0, 0, 0, 0, 0, 0, 0};
    OpIndex shuffle = Asm.Capture(
        __ Simd128Shuffle(left, right, ShuffleKind, shuffle_bytes), "shuffle");
    OpIndex value = shuffle;
    for (uint8_t i = 0; i < kLimit; ++i) {
      value = __ Simd128Unary(value, Simd128UnaryOp::Kind::kS128Not);
    }
    __ Return(
        __ Simd128Unary(value, Simd128UnaryOp::Kind::kI16x8SConvertI8x16Low));
  });

  WasmShuffleAnalyzer analyzer(test.zone(), test.graph());
  analyzer.Run();
  EXPECT_TRUE(analyzer.ShouldReduce());
  EXPECT_TRUE(
      analyzer.GetDemandedBytes(test.GetCapture("shuffle").Get()).IsLow(8));
  test.Run<WasmShuffleReducer>();
}

TEST_F(ReducerTest, BinaryExtLowUnaryShuffle) {
  // Expected reduced shuffle lengths when used solely by the given op.
  std::array<std::tuple<Simd128BinopOp::Kind, Simd128UnaryOp::Kind, uint8_t>,
             12>
      test_list = {{
          {Simd128BinopOp::Kind::kI16x8ExtMulLowI8x16S,
           Simd128UnaryOp::Kind::kI32x4SConvertI16x8Low, 4},
          {Simd128BinopOp::Kind::kI16x8ExtMulLowI8x16U,
           Simd128UnaryOp::Kind::kI32x4UConvertI16x8Low, 4},
          {Simd128BinopOp::Kind::kI32x4ExtMulLowI16x8S,
           Simd128UnaryOp::Kind::kI64x2SConvertI32x4Low, 4},
          {Simd128BinopOp::Kind::kI32x4ExtMulLowI16x8U,
           Simd128UnaryOp::Kind::kI64x2UConvertI32x4Low, 4},
          {Simd128BinopOp::Kind::kI16x8ExtMulHighI8x16S,
           Simd128UnaryOp::Kind::kI32x4SConvertI16x8Low, 0},
          {Simd128BinopOp::Kind::kI16x8ExtMulHighI8x16U,
           Simd128UnaryOp::Kind::kI32x4UConvertI16x8Low, 0},
          {Simd128BinopOp::Kind::kI32x4ExtMulHighI16x8S,
           Simd128UnaryOp::Kind::kI64x2SConvertI32x4Low, 0},
          {Simd128BinopOp::Kind::kI32x4ExtMulHighI16x8U,
           Simd128UnaryOp::Kind::kI64x2UConvertI32x4Low, 0},
          {Simd128BinopOp::Kind::kI16x8ExtMulLowI8x16S,
           Simd128UnaryOp::Kind::kI32x4SConvertI16x8High, 8},
          {Simd128BinopOp::Kind::kI16x8ExtMulLowI8x16U,
           Simd128UnaryOp::Kind::kI32x4UConvertI16x8High, 8},
          {Simd128BinopOp::Kind::kI32x4ExtMulLowI16x8S,
           Simd128UnaryOp::Kind::kI64x2SConvertI32x4High, 8},
          {Simd128BinopOp::Kind::kI32x4ExtMulLowI16x8U,
           Simd128UnaryOp::Kind::kI64x2UConvertI32x4High, 8},
      }};
  for (auto const& [binop_kind, unop_kind, expected_count] : test_list) {
    OpIndex left_shuffle;
    OpIndex right_shuffle;
    SCOPED_TRACE(binop_kind);
    SCOPED_TRACE(unop_kind);
    auto test = CreateFromGraph(1, [&binop_kind, unop_kind, &left_shuffle,
                                    &right_shuffle](auto& Asm) {
      auto ShuffleKind = Simd128ShuffleOp::Kind::kI8x16;
      auto zero =
          __ Simd128Splat(__ Word32Constant(0), Simd128SplatOp::Kind::kI32x4);
      auto one =
          __ Simd128Splat(__ Word32Constant(1), Simd128SplatOp::Kind::kI32x4);
      auto two =
          __ Simd128Splat(__ Word32Constant(2), Simd128SplatOp::Kind::kI32x4);
      auto three =
          __ Simd128Splat(__ Word32Constant(3), Simd128SplatOp::Kind::kI32x4);
      constexpr uint8_t shuffle_bytes[kSimd128Size] = {0, 1, 2, 3, 4, 5, 6, 7,
                                                       0, 0, 0, 0, 0, 0, 0, 0};
      left_shuffle = __ Simd128Shuffle(zero, one, ShuffleKind, shuffle_bytes);
      right_shuffle = __ Simd128Shuffle(two, three, ShuffleKind, shuffle_bytes);
      __ Return(__ Simd128Unary(
          __ Simd128Binop(left_shuffle, right_shuffle, binop_kind), unop_kind));
    });
    WasmShuffleAnalyzer analyzer(test.zone(), test.graph());
    analyzer.Run();
    if (expected_count == 0) {
      EXPECT_FALSE(analyzer.ShouldReduce());
    } else {
      EXPECT_TRUE(analyzer.ShouldReduce());
      EXPECT_TRUE(analyzer.GetDemandedBytes(&test.graph().Get(left_shuffle))
                      .IsLow(expected_count));
      EXPECT_TRUE(analyzer.GetDemandedBytes(&test.graph().Get(right_shuffle))
                      .IsLow(expected_count));
      test.Run<WasmShuffleReducer>();
    }
  }
}

TEST_F(ReducerTest, TwoUnaryConvert) {
  // Tests for when a shuffle is used by two unary convert ops.
  using UnaryOpTuple =
      std::tuple<Simd128UnaryOp::Kind, Simd128UnaryOp::Kind, uint8_t>;
  std::array test_list = std::to_array<UnaryOpTuple>({
      {Simd128UnaryOp::Kind::kI16x8SConvertI8x16Low,
       Simd128UnaryOp::Kind::kI16x8UConvertI8x16Low, 8},
      {Simd128UnaryOp::Kind::kI16x8SConvertI8x16Low,
       Simd128UnaryOp::Kind::kI32x4SConvertI16x8Low, 8},
      {Simd128UnaryOp::Kind::kI16x8UConvertI8x16Low,
       Simd128UnaryOp::Kind::kI32x4UConvertI16x8Low, 8},
      {Simd128UnaryOp::Kind::kI32x4SConvertI16x8Low,
       Simd128UnaryOp::Kind::kI64x2SConvertI32x4Low, 8},
      {Simd128UnaryOp::Kind::kI32x4SConvertI16x8Low,
       Simd128UnaryOp::Kind::kI64x2UConvertI32x4Low, 8},
      {Simd128UnaryOp::Kind::kI16x8SConvertI8x16High,
       Simd128UnaryOp::Kind::kI16x8UConvertI8x16Low, 0},
      {Simd128UnaryOp::Kind::kI16x8SConvertI8x16Low,
       Simd128UnaryOp::Kind::kI32x4SConvertI16x8High, 0},
      {Simd128UnaryOp::Kind::kI16x8UConvertI8x16High,
       Simd128UnaryOp::Kind::kI32x4UConvertI16x8Low, 0},
      {Simd128UnaryOp::Kind::kI32x4SConvertI16x8Low,
       Simd128UnaryOp::Kind::kI64x2SConvertI32x4High, 0},
      {Simd128UnaryOp::Kind::kI32x4SConvertI16x8High,
       Simd128UnaryOp::Kind::kI64x2UConvertI32x4Low, 0},
  });
  for (auto const& [first_unop_kind, second_unop_kind, expected_count] :
       test_list) {
    OpIndex shuffle;
    SCOPED_TRACE(first_unop_kind);
    SCOPED_TRACE(second_unop_kind);
    auto test = CreateFromGraph(1, [&first_unop_kind, &second_unop_kind,
                                    &shuffle](auto& Asm) {
      auto ShuffleKind = Simd128ShuffleOp::Kind::kI8x16;
      OpIndex zero =
          __ Simd128Splat(__ Word32Constant(0), Simd128SplatOp::Kind::kI32x4);
      OpIndex one =
          __ Simd128Splat(__ Word32Constant(1), Simd128SplatOp::Kind::kI32x4);
      constexpr uint8_t shuffle_bytes[kSimd128Size] = {0, 1, 2, 3, 4, 5, 6, 7,
                                                       0, 0, 0, 0, 0, 0, 0, 0};
      shuffle = __ Simd128Shuffle(zero, one, ShuffleKind, shuffle_bytes);
      __ Return(__ Simd128Binop(__ Simd128Unary(shuffle, first_unop_kind),
                                __ Simd128Unary(shuffle, second_unop_kind),
                                Simd128BinopOp::Kind::kI32x4Add));
    });
    WasmShuffleAnalyzer analyzer(test.zone(), test.graph());
    analyzer.Run();
    if (expected_count == 0) {
      EXPECT_FALSE(analyzer.ShouldReduce());
    } else {
      EXPECT_TRUE(analyzer.ShouldReduce());
      EXPECT_TRUE(analyzer.GetDemandedBytes(&test.graph().Get(shuffle))
                      .IsLow(expected_count));
      test.Run<WasmShuffleReducer>();
    }
  }
}

TEST_F(ReducerTest, TwoBinaryExt) {
  using BinaryOpTuple =
      std::tuple<Simd128BinopOp::Kind, Simd128BinopOp::Kind, uint8_t>;
  std::array test_list = std::to_array<BinaryOpTuple>({
      {Simd128BinopOp::Kind::kI16x8ExtMulLowI8x16S,
       Simd128BinopOp::Kind::kI16x8ExtMulLowI8x16U, 8},
      {Simd128BinopOp::Kind::kI32x4ExtMulLowI16x8S,
       Simd128BinopOp::Kind::kI32x4ExtMulLowI16x8U, 8},
      {Simd128BinopOp::Kind::kI16x8ExtMulLowI8x16U,
       Simd128BinopOp::Kind::kI32x4ExtMulLowI16x8U, 8},
      {Simd128BinopOp::Kind::kI16x8ExtMulHighI8x16S,
       Simd128BinopOp::Kind::kI16x8ExtMulHighI8x16U, 0},
      {Simd128BinopOp::Kind::kI32x4ExtMulHighI16x8S,
       Simd128BinopOp::Kind::kI32x4ExtMulLowI16x8U, 0},
      {Simd128BinopOp::Kind::kI16x8ExtMulLowI8x16S,
       Simd128BinopOp::Kind::kI16x8ExtMulHighI8x16U, 0},
      {Simd128BinopOp::Kind::kI16x8ExtMulHighI8x16U,
       Simd128BinopOp::Kind::kI32x4ExtMulLowI16x8U, 0},
  });
  for (auto const& [first_binop_kind, second_binop_kind, expected_count] :
       test_list) {
    OpIndex left_shuffle;
    OpIndex right_shuffle;
    SCOPED_TRACE(first_binop_kind);
    SCOPED_TRACE(second_binop_kind);
    auto test = CreateFromGraph(1, [&first_binop_kind, second_binop_kind,
                                    &left_shuffle, &right_shuffle](auto& Asm) {
      auto ShuffleKind = Simd128ShuffleOp::Kind::kI8x16;
      auto zero =
          __ Simd128Splat(__ Word32Constant(0), Simd128SplatOp::Kind::kI32x4);
      auto one =
          __ Simd128Splat(__ Word32Constant(1), Simd128SplatOp::Kind::kI32x4);
      auto two =
          __ Simd128Splat(__ Word32Constant(2), Simd128SplatOp::Kind::kI32x4);
      auto three =
          __ Simd128Splat(__ Word32Constant(3), Simd128SplatOp::Kind::kI32x4);
      constexpr uint8_t shuffle_bytes[kSimd128Size] = {0, 1, 2, 3, 4, 5, 6, 7,
                                                       0, 0, 0, 0, 0, 0, 0, 0};
      left_shuffle = __ Simd128Shuffle(zero, one, ShuffleKind, shuffle_bytes);
      right_shuffle = __ Simd128Shuffle(two, three, ShuffleKind, shuffle_bytes);
      __ Return(__ Simd128Binop(
          __ Simd128Binop(left_shuffle, right_shuffle, first_binop_kind),
          __ Simd128Binop(left_shuffle, right_shuffle, second_binop_kind),
          Simd128BinopOp::Kind::kI32x4Sub));
    });
    WasmShuffleAnalyzer analyzer(test.zone(), test.graph());
    analyzer.Run();
    if (expected_count == 0) {
      EXPECT_FALSE(analyzer.ShouldReduce());
    } else {
      EXPECT_TRUE(analyzer.ShouldReduce());
      EXPECT_TRUE(analyzer.GetDemandedBytes(&test.graph().Get(left_shuffle))
                      .IsLow(expected_count));
      EXPECT_TRUE(analyzer.GetDemandedBytes(&test.graph().Get(right_shuffle))
                      .IsLow(expected_count));
      test.Run<WasmShuffleReducer>();
    }
  }
}

TEST_F(ReducerTest, MultipleChained) {
  OpIndex shuffle0 = OpIndex::Invalid();
  OpIndex shuffle1 = OpIndex::Invalid();
  OpIndex shuffle2 = OpIndex::Invalid();
  OpIndex shuffle3 = OpIndex::Invalid();

  // The shuffles are used by unary converts, which have multiple extend low
  // users. Test that all the demanded lanes have been propagated from the
  // ExtMul ops so that we know only four bytes are required.
  auto test = CreateFromGraph(
      1, [&shuffle0, &shuffle1, &shuffle2, &shuffle3](auto& Asm) {
        constexpr uint8_t shuffle_bytes_0[kSimd128Size] = {
            0x0, 0x4, 0x8, 0xc, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        constexpr uint8_t shuffle_bytes_1[kSimd128Size] = {
            0x1, 0x5, 0x9, 0xd, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        constexpr uint8_t shuffle_bytes_2[kSimd128Size] = {
            0x2, 0x6, 0xa, 0xe, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
        constexpr uint8_t shuffle_bytes_3[kSimd128Size] = {
            0x3, 0x7, 0xb, 0xf, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};

        const auto kShuffleKind = Simd128ShuffleOp::Kind::kI8x16;
        const auto kUnopKind = Simd128UnaryOp::Kind::kI16x8SConvertI8x16Low;
        const auto kBinopKind = Simd128BinopOp::Kind::kI32x4ExtMulLowI16x8S;
        const auto kAccKind = Simd128BinopOp::Kind::kI32x4Add;

        OpIndex zero =
            __ Simd128Splat(__ Word32Constant(0), Simd128SplatOp::Kind::kI32x4);
        OpIndex one =
            __ Simd128Splat(__ Word32Constant(0), Simd128SplatOp::Kind::kI32x4);
        shuffle0 = __ Simd128Shuffle(zero, zero, kShuffleKind, shuffle_bytes_3);
        OpIndex unop0 = __ Simd128Unary(shuffle0, kUnopKind);
        shuffle1 = __ Simd128Shuffle(one, zero, kShuffleKind, shuffle_bytes_2);
        OpIndex unop1 = __ Simd128Unary(shuffle1, kUnopKind);
        OpIndex binop0 = __ Simd128Binop(unop0, unop1, kBinopKind);
        shuffle2 = __ Simd128Shuffle(one, zero, kShuffleKind, shuffle_bytes_1);
        OpIndex unop2 = __ Simd128Unary(shuffle2, kUnopKind);
        OpIndex binop1 = __ Simd128Binop(unop0, unop2, kBinopKind);
        shuffle3 = __ Simd128Shuffle(one, zero, kShuffleKind, shuffle_bytes_0);
        OpIndex unop3 = __ Simd128Unary(shuffle3, kUnopKind);
        OpIndex binop2 = __ Simd128Binop(unop0, unop3, kBinopKind);
        OpIndex acc0 = __ Simd128Binop(binop0, binop1, kAccKind);
        __ Return(__ Simd128Binop(acc0, binop2, kAccKind));
      });

  WasmShuffleAnalyzer analyzer(test.zone(), test.graph());
  analyzer.Run();
  EXPECT_TRUE(analyzer.ShouldReduce());
  OpIndex shuffles_to_test[] = {shuffle0, shuffle1, shuffle2, shuffle3};

  for (auto shuffle : shuffles_to_test) {
    EXPECT_TRUE(analyzer.GetDemandedBytes(&test.graph().Get(shuffle)).IsLow(4));
  }
  test.Run<WasmShuffleReducer>();
}

TEST_F(ReducerTest, ShuffleOfShufflePropagatesDemandedBytes) {
  struct TestCase {
    Simd128ExtractLaneOp::Kind extract_kind;
    uint8_t expected;
    bool shuffle_from_right;
  };

  std::array cases = {
      TestCase{Simd128ExtractLaneOp::Kind::kI64x2, 8, false},
      TestCase{Simd128ExtractLaneOp::Kind::kI32x4, 4, false},
      TestCase{Simd128ExtractLaneOp::Kind::kI16x8U, 2, false},
      TestCase{Simd128ExtractLaneOp::Kind::kI8x16S, 1, false},
      TestCase{Simd128ExtractLaneOp::Kind::kI64x2, 8, true},
      TestCase{Simd128ExtractLaneOp::Kind::kI32x4, 4, true},
      TestCase{Simd128ExtractLaneOp::Kind::kI16x8S, 2, true},
      TestCase{Simd128ExtractLaneOp::Kind::kI8x16U, 1, true},
  };

  constexpr std::array<uint8_t, kSimd128Size> inner_bytes = {
      0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};

  for (auto const& test_case : cases) {
    SCOPED_TRACE(test_case.expected);
    SCOPED_TRACE(test_case.shuffle_from_right);
    OpIndex inner_shuffle = OpIndex::Invalid();
    auto test = CreateFromGraph(1, [&](auto& Asm) {
      auto left =
          __ Simd128Splat(__ Word32Constant(0), Simd128SplatOp::Kind::kI32x4);
      auto right =
          __ Simd128Splat(__ Word32Constant(1), Simd128SplatOp::Kind::kI32x4);

      inner_shuffle = __ Simd128Shuffle(
          left, right, Simd128ShuffleOp::Kind::kI8x16, inner_bytes.data());

      const uint8_t source_offset = test_case.shuffle_from_right ? 16 : 0;
      const uint8_t filler_offset = test_case.shuffle_from_right ? 0 : 16;

      std::array<uint8_t, kSimd128Size> outer_bytes{};
      for (int i = 0; i < kSimd128Size; ++i) {
        outer_bytes[i] = i < test_case.expected
                             ? static_cast<uint8_t>(source_offset + i)
                             : filler_offset;
      }

      V<Simd128> outer = test_case.shuffle_from_right
                             ? __ Simd128Shuffle(left, inner_shuffle,
                                                 Simd128ShuffleOp::Kind::kI8x16,
                                                 outer_bytes.data())
                             : __ Simd128Shuffle(inner_shuffle, right,
                                                 Simd128ShuffleOp::Kind::kI8x16,
                                                 outer_bytes.data());

      __ Return(__ Simd128ExtractLane(outer, test_case.extract_kind, 0));
    });

    WasmShuffleAnalyzer analyzer(test.zone(), test.graph());
    analyzer.Run();
    EXPECT_TRUE(analyzer.ShouldReduce());
    EXPECT_TRUE(analyzer.GetDemandedBytes(&test.graph().Get(inner_shuffle))
                    .IsLow(test_case.expected));

    test.Run<WasmShuffleReducer>();
  }
}

TEST_F(ReducerTest, ShuffleOfShuffleAdjustsDemandedBytesBySpan) {
  constexpr std::array<uint8_t, kSimd128Size> inner_bytes = {
      0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};

  // A single ConvertLow operation sets the initial DemandedBytes, of
  // inner_shuffle to eight. But when we look at the span, we can see only
  // four bytes are needed. We could then do an i32x4 splat of lane zero.
  {
    OpIndex inner_shuffle = OpIndex::Invalid();
    constexpr std::array<uint8_t, kSimd128Size> outer_bytes = {
        0, 1, 2, 3, 0, 1, 2, 3, 16, 16, 16, 16, 16, 16, 16, 16};
    auto test = CreateFromGraph(1, [&](auto& Asm) {
      auto left =
          __ Simd128Splat(__ Word32Constant(0), Simd128SplatOp::Kind::kI32x4);
      auto right =
          __ Simd128Splat(__ Word32Constant(1), Simd128SplatOp::Kind::kI32x4);
      inner_shuffle = __ Simd128Shuffle(
          left, right, Simd128ShuffleOp::Kind::kI8x16, inner_bytes.data());
      V<Simd128> outer =
          __ Simd128Shuffle(inner_shuffle, right,
                            Simd128ShuffleOp::Kind::kI8x16, outer_bytes.data());
      __ Return(
          __ Simd128Unary(outer, Simd128UnaryOp::Kind::kI16x8SConvertI8x16Low));
    });

    WasmShuffleAnalyzer analyzer(test.zone(), test.graph());
    analyzer.Run();
    EXPECT_TRUE(analyzer.ShouldReduce());
    EXPECT_TRUE(
        analyzer.GetDemandedBytes(&test.graph().Get(inner_shuffle)).IsLow(4));

    test.Run<WasmShuffleReducer>();
  }

  // The ExtractLane sets the initial DemandedBytes to two, but the span shows
  // that we need more than that to cover the 0-2 range, so we choose the
  // smallest size possible.
  {
    OpIndex inner_shuffle = OpIndex::Invalid();
    constexpr std::array<uint8_t, kSimd128Size> outer_bytes = {
        0, 2, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16};
    auto test = CreateFromGraph(1, [&](auto& Asm) {
      auto left =
          __ Simd128Splat(__ Word32Constant(0), Simd128SplatOp::Kind::kI32x4);
      auto right =
          __ Simd128Splat(__ Word32Constant(1), Simd128SplatOp::Kind::kI32x4);
      inner_shuffle = __ Simd128Shuffle(
          left, right, Simd128ShuffleOp::Kind::kI8x16, inner_bytes.data());
      V<Simd128> outer =
          __ Simd128Shuffle(inner_shuffle, right,
                            Simd128ShuffleOp::Kind::kI8x16, outer_bytes.data());
      __ Return(
          __ Simd128ExtractLane(outer, Simd128ExtractLaneOp::Kind::kI16x8S, 0));
    });

    WasmShuffleAnalyzer analyzer(test.zone(), test.graph());
    analyzer.Run();
    EXPECT_TRUE(analyzer.ShouldReduce());
    EXPECT_TRUE(
        analyzer.GetDemandedBytes(&test.graph().Get(inner_shuffle)).IsLow(4));

    test.Run<WasmShuffleReducer>();
  }
}

TEST_F(ReducerTest, ShuffleOfShuffleRejectsDisjointWindows) {
  constexpr std::array<uint8_t, kSimd128Size> inner_bytes = {
      0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
  // Two disjoint in-range windows (0-3 and 4-7). The reducer must not shrink
  // to the second window only.
  constexpr std::array<uint8_t, kSimd128Size> outer_bytes = {
      0, 1, 2, 3, 16, 17, 18, 19, 4, 5, 6, 7, 16, 17, 18, 19};

  auto ShuffleKind = Simd128ShuffleOp::Kind::kI8x16;
  OpIndex inner_shuffle = OpIndex::Invalid();
  auto test = CreateFromGraph(1, [&](auto& Asm) {
    auto left =
        __ Simd128Splat(__ Word32Constant(0), Simd128SplatOp::Kind::kI32x4);
    auto right =
        __ Simd128Splat(__ Word32Constant(1), Simd128SplatOp::Kind::kI32x4);

    inner_shuffle = Asm.Capture(
        __ Simd128Shuffle(left, right, ShuffleKind, inner_bytes.data()),
        "inner");

    V<Simd128> outer = __ Simd128Shuffle(inner_shuffle, right, ShuffleKind,
                                         outer_bytes.data());
    __ Return(
        __ Simd128ExtractLane(outer, Simd128ExtractLaneOp::Kind::kI8x16S, 8));
  });

  WasmShuffleAnalyzer analyzer(test.zone(), test.graph());
  analyzer.Run();
  EXPECT_TRUE(analyzer.ShouldReduce());
  // The inner shuffle is still needed for two separate windows, so it should
  // only narrow to 8 bytes (kI8x8), not to 4.
  EXPECT_TRUE(
      analyzer.GetDemandedBytes(&test.graph().Get(inner_shuffle)).IsLow(8));

  test.Run<WasmShuffleReducer>();
  const Simd128ShuffleOp* reduced_inner =
      test.GetCapture("inner").GetAs<Simd128ShuffleOp>();
  ASSERT_TRUE(reduced_inner);
  EXPECT_EQ(reduced_inner->kind, Simd128ShuffleOp::Kind::kI8x8);
}

TEST_F(ReducerTest, ShuffleOfShuffleRepeatedIndexUpdatesAllDemandedBytes) {
  constexpr std::array<uint8_t, kSimd128Size> inner_bytes = {
      0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
  // Outer low half is entirely lane 8 of the inner shuffle.
  constexpr std::array<uint8_t, kSimd128Size> outer_bytes = {
      8, 8, 8, 8, 8, 8, 8, 8, 16, 17, 18, 19, 20, 21, 22, 23};

  auto ShuffleKind = Simd128ShuffleOp::Kind::kI8x16;
  OpIndex inner_shuffle = OpIndex::Invalid();
  OpIndex outer_shuffle = OpIndex::Invalid();
  auto test = CreateFromGraph(1, [&](auto& Asm) {
    auto left =
        __ Simd128Splat(__ Word32Constant(0), Simd128SplatOp::Kind::kI32x4);
    auto right =
        __ Simd128Splat(__ Word32Constant(1), Simd128SplatOp::Kind::kI32x4);

    inner_shuffle = Asm.Capture(
        __ Simd128Shuffle(left, right, ShuffleKind, inner_bytes.data()),
        "inner");

    outer_shuffle =
        Asm.Capture(__ Simd128Shuffle(inner_shuffle, right, ShuffleKind,
                                      outer_bytes.data()),
                    "outer");

    __ Return(__ Simd128Unary(outer_shuffle,
                              Simd128UnaryOp::Kind::kI16x8SConvertI8x16Low));
  });

  WasmShuffleAnalyzer analyzer(test.zone(), test.graph());
  analyzer.Run();
  EXPECT_TRUE(analyzer.ShouldReduce());

  test.Run<WasmShuffleReducer>();

  const Simd128ShuffleOp* reduced_inner =
      test.GetCapture("inner").GetAs<Simd128ShuffleOp>();
  ASSERT_TRUE(reduced_inner);
  if (v8_flags.wasm_deep_shuffle_opt) {
    EXPECT_EQ(reduced_inner->kind, Simd128ShuffleOp::Kind::kI8x1);
  } else {
    EXPECT_EQ(reduced_inner->kind, Simd128ShuffleOp::Kind::kI8x16);
  }

  const Simd128ShuffleOp* reduced_outer =
      test.GetCapture("outer").GetAs<Simd128ShuffleOp>();
  ASSERT_TRUE(reduced_outer);
  EXPECT_EQ(reduced_outer->kind, Simd128ShuffleOp::Kind::kI8x8);
}

TEST_F(ReducerTest, ShuffleOfShuffleRejectsRoundedWindowPastInputEnd) {
  constexpr std::array<uint8_t, kSimd128Size> inner_bytes = {
      0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
  // The used input span is 13..15, which rounds up to four bytes. Anchoring a
  // four-byte window at 13 would read past the end of the 16-byte input.
  constexpr std::array<uint8_t, kSimd128Size> outer_bytes = {
      13, 14, 15, 13, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27};

  auto ShuffleKind = Simd128ShuffleOp::Kind::kI8x16;
  OpIndex inner_shuffle = OpIndex::Invalid();
  auto test = CreateFromGraph(1, [&](auto& Asm) {
    auto left =
        __ Simd128Splat(__ Word32Constant(0), Simd128SplatOp::Kind::kI32x4);
    auto right =
        __ Simd128Splat(__ Word32Constant(1), Simd128SplatOp::Kind::kI32x4);

    inner_shuffle = Asm.Capture(
        __ Simd128Shuffle(left, right, ShuffleKind, inner_bytes.data()),
        "inner");

    V<Simd128> outer = __ Simd128Shuffle(inner_shuffle, right, ShuffleKind,
                                         outer_bytes.data());
    __ Return(
        __ Simd128ExtractLane(outer, Simd128ExtractLaneOp::Kind::kI32x4, 0));
  });

  WasmShuffleAnalyzer analyzer(test.zone(), test.graph());
  analyzer.Run();
  EXPECT_TRUE(
      analyzer.GetDemandedBytes(&test.graph().Get(inner_shuffle)).IsAll());

  test.Run<WasmShuffleReducer>();
  const Simd128ShuffleOp* reduced_inner =
      test.GetCapture("inner").GetAs<Simd128ShuffleOp>();
  ASSERT_TRUE(reduced_inner);
  EXPECT_EQ(reduced_inner->kind, Simd128ShuffleOp::Kind::kI8x16);
}

TEST_F(ReducerTest, ShuffleOfShuffleShiftsOnce) {
  // Test that the analysis is only run once.
  constexpr std::array<uint8_t, kSimd128Size> shuffle0 = {
      24, 13, 2, 30, 28, 31, 13, 31, 17, 27, 2, 0, 19, 31, 31, 0};
  constexpr std::array<uint8_t, kSimd128Size> shuffle1 = {
      2, 28, 0, 31, 24, 31, 5, 25, 30, 26, 0, 5, 0, 11, 6, 18};
  constexpr std::array<uint8_t, kSimd128Size> shuffle2 = {
      31, 31, 28, 4, 31, 11, 19, 22, 31, 20, 0, 3, 15, 30, 3, 0};
  constexpr std::array<uint8_t, kSimd128Size> shuffle5 = {
      3, 1, 21, 31, 16, 2, 9, 10, 22, 0, 31, 29, 0, 1, 0, 1};

  auto test = CreateFromGraph(1, [&](auto& Asm) {
    auto ShuffleKind = Simd128ShuffleOp::Kind::kI8x16;
    auto a =
        __ Simd128Splat(__ Word32Constant(0), Simd128SplatOp::Kind::kI32x4);
    auto b =
        __ Simd128Splat(__ Word32Constant(1), Simd128SplatOp::Kind::kI32x4);
    auto c =
        __ Simd128Splat(__ Word32Constant(2), Simd128SplatOp::Kind::kI32x4);
    auto d =
        __ Simd128Splat(__ Word32Constant(3), Simd128SplatOp::Kind::kI32x4);

    OpIndex x0 = Asm.Capture(
        __ Simd128Shuffle(a, b, ShuffleKind, shuffle0.data()), "x0");
    OpIndex y0 = __ Simd128Shuffle(c, d, ShuffleKind, shuffle1.data());
    OpIndex z0 = Asm.Capture(
        __ Simd128Shuffle(x0, y0, ShuffleKind, shuffle2.data()), "z0");

    OpIndex x1 = Asm.Capture(
        __ Simd128Shuffle(b, c, ShuffleKind, shuffle0.data()), "x1");
    OpIndex y1 = __ Simd128Shuffle(d, a, ShuffleKind, shuffle1.data());
    OpIndex z1 = Asm.Capture(
        __ Simd128Shuffle(x1, y1, ShuffleKind, shuffle5.data()), "z1");

    OpIndex extmul =
        __ Simd128Binop(z0, z1, Simd128BinopOp::Kind::kI64x2ExtMulLowI32x4S);
    __ Return(
        __ Simd128Unary(extmul, Simd128UnaryOp::Kind::kI32x4UConvertI16x8Low));
  });

  test.Run<WasmShuffleReducer>();

  const Simd128ShuffleOp* reduced_x0 =
      test.GetCapture("x0").GetAs<Simd128ShuffleOp>();
  ASSERT_TRUE(reduced_x0);
  const Simd128ShuffleOp* reduced_z0 =
      test.GetCapture("z0").GetAs<Simd128ShuffleOp>();
  ASSERT_TRUE(reduced_z0);
  const Simd128ShuffleOp* reduced_x1 =
      test.GetCapture("x1").GetAs<Simd128ShuffleOp>();
  ASSERT_TRUE(reduced_x1);
  const Simd128ShuffleOp* reduced_z1 =
      test.GetCapture("z1").GetAs<Simd128ShuffleOp>();
  ASSERT_TRUE(reduced_z1);

  if (v8_flags.wasm_deep_shuffle_opt) {
    // z0 only needs bytes {31, 31, 28, 4} from x0/y0. Since byte 28 comes from
    // x0, x0 can be shifted once to expose that byte as its byte zero.
    EXPECT_EQ(reduced_x0->kind, Simd128ShuffleOp::Kind::kI8x1);
    EXPECT_EQ(reduced_x0->shuffle[0], 28);

    EXPECT_EQ(reduced_z0->kind, Simd128ShuffleOp::Kind::kI8x4);
    EXPECT_EQ(reduced_z0->shuffle[0], 31);
    EXPECT_EQ(reduced_z0->shuffle[1], 31);
    EXPECT_EQ(reduced_z0->shuffle[2], 28);
    EXPECT_EQ(reduced_z0->shuffle[3], 0);

    // z1 needs a four-byte window from x1, so x1 is shifted once and z1 is
    // rewritten to address the shifted x1 bytes. If the analysis runs twice,
    // x1 is incorrectly shifted a second time to {2, 30, 28, 28}, while z1 is
    // still written for the once-shifted producer.
    EXPECT_EQ(reduced_x1->kind, Simd128ShuffleOp::Kind::kI8x4);
    EXPECT_EQ(reduced_x1->shuffle[0], 13);
    EXPECT_EQ(reduced_x1->shuffle[1], 2);
    EXPECT_EQ(reduced_x1->shuffle[2], 30);
    EXPECT_EQ(reduced_x1->shuffle[3], 28);

    EXPECT_EQ(reduced_z1->kind, Simd128ShuffleOp::Kind::kI8x4);
    EXPECT_EQ(reduced_z1->shuffle[0], 2);
    EXPECT_EQ(reduced_z1->shuffle[1], 0);
    EXPECT_EQ(reduced_z1->shuffle[2], 21);
    EXPECT_EQ(reduced_z1->shuffle[3], 31);
  } else {
    EXPECT_EQ(reduced_x0->kind, Simd128ShuffleOp::Kind::kI8x8);
    EXPECT_EQ(reduced_x0->shuffle[0], 24);
    EXPECT_EQ(reduced_x0->shuffle[1], 13);
    EXPECT_EQ(reduced_x0->shuffle[2], 2);
    EXPECT_EQ(reduced_x0->shuffle[3], 30);
    EXPECT_EQ(reduced_x0->shuffle[4], 28);
    EXPECT_EQ(reduced_x0->shuffle[5], 31);
    EXPECT_EQ(reduced_x0->shuffle[6], 13);
    EXPECT_EQ(reduced_x0->shuffle[7], 31);

    EXPECT_EQ(reduced_z0->kind, Simd128ShuffleOp::Kind::kI8x4);
    EXPECT_EQ(reduced_z0->shuffle[0], 31);
    EXPECT_EQ(reduced_z0->shuffle[1], 31);
    EXPECT_EQ(reduced_z0->shuffle[2], 28);
    EXPECT_EQ(reduced_z0->shuffle[3], 4);

    EXPECT_EQ(reduced_x1->kind, Simd128ShuffleOp::Kind::kI8x4);
    EXPECT_EQ(reduced_x1->shuffle[0], 24);
    EXPECT_EQ(reduced_x1->shuffle[1], 13);
    EXPECT_EQ(reduced_x1->shuffle[2], 2);
    EXPECT_EQ(reduced_x1->shuffle[3], 30);

    EXPECT_EQ(reduced_z1->kind, Simd128ShuffleOp::Kind::kI8x4);
    EXPECT_EQ(reduced_z1->shuffle[0], 3);
    EXPECT_EQ(reduced_z1->shuffle[1], 1);
    EXPECT_EQ(reduced_z1->shuffle[2], 21);
    EXPECT_EQ(reduced_z1->shuffle[3], 31);
  }
}

TEST_F(ReducerTest, ExtractLaneNarrowsShuffle) {
  using ExtractCase = std::tuple<Simd128ExtractLaneOp::Kind, uint8_t,
                                 Simd128ShuffleOp::Kind, DemandedBytes>;
  std::array test_list = std::to_array<ExtractCase>({
      {Simd128ExtractLaneOp::Kind::kI8x16S, 5, Simd128ShuffleOp::Kind::kI8x8,
       DemandedBytes::Low<8>()},
      {Simd128ExtractLaneOp::Kind::kI8x16U, 1, Simd128ShuffleOp::Kind::kI8x2,
       DemandedBytes::Low<2>()},
      {Simd128ExtractLaneOp::Kind::kI8x16U, 9, Simd128ShuffleOp::Kind::kI8x16,
       DemandedBytes::All()},
      {Simd128ExtractLaneOp::Kind::kI16x8U, 0, Simd128ShuffleOp::Kind::kI8x2,
       DemandedBytes::Low<2>()},
      {Simd128ExtractLaneOp::Kind::kI16x8U, 2, Simd128ShuffleOp::Kind::kI8x8,
       DemandedBytes::Low<8>()},
      {Simd128ExtractLaneOp::Kind::kI16x8S, 4, Simd128ShuffleOp::Kind::kI8x16,
       DemandedBytes::All()},
      {Simd128ExtractLaneOp::Kind::kI32x4, 0, Simd128ShuffleOp::Kind::kI8x4,
       DemandedBytes::Low<4>()},
      {Simd128ExtractLaneOp::Kind::kI32x4, 1, Simd128ShuffleOp::Kind::kI8x8,
       DemandedBytes::Low<8>()},
      {Simd128ExtractLaneOp::Kind::kI32x4, 2, Simd128ShuffleOp::Kind::kI8x16,
       DemandedBytes::All()},
      {Simd128ExtractLaneOp::Kind::kI64x2, 0, Simd128ShuffleOp::Kind::kI8x8,
       DemandedBytes::Low<8>()},
      {Simd128ExtractLaneOp::Kind::kI64x2, 1, Simd128ShuffleOp::Kind::kI8x16,
       DemandedBytes::All()},
  });

  for (auto const& [extract_kind, extract_lane, expected_shuffle_kind,
                    expected_demanded] : test_list) {
    SCOPED_TRACE(extract_lane);
    OpIndex shuffle = OpIndex::Invalid();
    auto test = CreateFromGraph(1, [&](auto& Asm) {
      auto left =
          __ Simd128Splat(__ Word32Constant(0), Simd128SplatOp::Kind::kI32x4);
      auto right =
          __ Simd128Splat(__ Word32Constant(1), Simd128SplatOp::Kind::kI32x4);
      constexpr uint8_t shuffle_bytes[kSimd128Size] = {
          0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
      V<Simd128> shuffled = Asm.Capture(
          __ Simd128Shuffle(left, right, Simd128ShuffleOp::Kind::kI8x16,
                            shuffle_bytes),
          "shuffle");
      shuffle = shuffled;
      __ Return(__ Simd128ExtractLane(shuffled, extract_kind, extract_lane));
    });

    WasmShuffleAnalyzer analyzer(test.zone(), test.graph());
    analyzer.Run();
    EXPECT_NE(analyzer.ShouldReduce(), expected_demanded.IsAll());
    if (analyzer.ShouldReduce()) {
      EXPECT_EQ(analyzer.GetDemandedBytes(&test.graph().Get(shuffle)).bytes(),
                expected_demanded.bytes());

      test.Run<WasmShuffleReducer>();
      const Simd128ShuffleOp* reduced_shuffle =
          test.GetCapture("shuffle").GetAs<Simd128ShuffleOp>();
      ASSERT_TRUE(reduced_shuffle);
      EXPECT_EQ(reduced_shuffle->kind, expected_shuffle_kind);
    }
  }
}

TEST_F(ReducerTest, StoreLaneNarrowsShuffle) {
  using StoreCase = std::tuple<uint8_t, Simd128ShuffleOp::Kind>;
  std::array store_cases = std::to_array<StoreCase>({
      {1, Simd128ShuffleOp::Kind::kI8x1},
      {2, Simd128ShuffleOp::Kind::kI8x2},
      {4, Simd128ShuffleOp::Kind::kI8x4},
      {8, Simd128ShuffleOp::Kind::kI8x8},
  });

  for (auto const [lane_size, expected_kind] : store_cases) {
    auto test = CreateFromGraph(0, [&lane_size](auto& Asm) {
      auto left =
          __ Simd128Splat(__ Word32Constant(0), Simd128SplatOp::Kind::kI32x4);
      auto right =
          __ Simd128Splat(__ Word32Constant(1), Simd128SplatOp::Kind::kI32x4);
      constexpr uint8_t shuffle_bytes[kSimd128Size] = {
          20, 5, 21, 4, 22, 3, 23, 2, 0, 1, 2, 3, 4, 5, 6, 7};
      V<Simd128> shuffle = Asm.Capture(
          __ Simd128Shuffle(left, right, Simd128ShuffleOp::Kind::kI8x16,
                            shuffle_bytes),
          "shuffle");

      __ Simd128LaneMemory(
          __ IntPtrConstant(0), __ IntPtrConstant(0), shuffle,
          Simd128LaneMemoryOp::Mode::kStore, LoadOp::Kind::RawAligned(),
          Simd128LaneMemoryOp::LaneKindFromBytes(lane_size), 0, 0);

      __ Return(__ Word32Constant(0));
    });

    WasmShuffleAnalyzer analyzer(test.zone(), test.graph());
    analyzer.Run();
    EXPECT_TRUE(analyzer.ShouldReduce());

    test.Run<WasmShuffleReducer>();
    const Simd128ShuffleOp* reduced_shuffle =
        test.GetCapture("shuffle").GetAs<Simd128ShuffleOp>();
    ASSERT_TRUE(reduced_shuffle);
    EXPECT_EQ(reduced_shuffle->kind, expected_kind);
  }
}

TEST_F(ReducerTest, ShuffleShuffle) {
  using config = std::tuple<std::array<uint8_t, kSimd128Size>, DemandedBytes>;
  std::array test_list = std::to_array<config>({
      {{0, 16, 0, 16, 0, 16, 0, 16, 0, 16, 0, 16, 0, 16, 0, 16},
       DemandedBytes::Low(1)},
      {{30, 21, 22, 23, 24, 25, 26, 27, 0, 1, 18, 19, 20, 21, 22, 23},
       DemandedBytes::Low(16)},
      {{0, 1, 2, 3, 4, 5, 6, 7, 16, 17, 18, 19, 20, 21, 22, 23},
       DemandedBytes::Low(8)},
      {{0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 20, 18, 17, 16},
       DemandedBytes::Low(8)},
      {{17, 16, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2},
       DemandedBytes::Low(16)},
  });

  for (auto [test_shuffle, demanded] : test_list) {
    auto test = CreateFromGraph(1, [&test_shuffle](auto& Asm) {
      auto ShuffleKind = Simd128ShuffleOp::Kind::kI8x16;
      auto zero =
          __ Simd128Splat(__ Word32Constant(0), Simd128SplatOp::Kind::kI32x4);
      auto one =
          __ Simd128Splat(__ Word32Constant(1), Simd128SplatOp::Kind::kI32x4);
      constexpr uint8_t shuffle_bytes[kSimd128Size] = {0, 1, 2, 3, 4, 5, 6, 7,
                                                       0, 0, 0, 0, 0, 0, 0, 0};
      OpIndex input_shuffle =
          Asm.Capture(__ Simd128Shuffle(zero, one, ShuffleKind, shuffle_bytes),
                      "input_shuffle");
      OpIndex root_shuffle = __ Simd128Shuffle(
          input_shuffle, input_shuffle, ShuffleKind, test_shuffle.data());
      __ Return(root_shuffle);
    });
    WasmShuffleAnalyzer analyzer(test.zone(), test.graph());
    analyzer.Run();
    if (demanded.bytes() != 16) {
      EXPECT_TRUE(analyzer.ShouldReduce());
      const Simd128ShuffleOp* input_shuffle =
          test.GetCapture("input_shuffle").GetAs<Simd128ShuffleOp>();
      EXPECT_TRUE(
          analyzer.GetDemandedBytes(input_shuffle).IsLow(demanded.bytes()));
    } else {
      EXPECT_FALSE(analyzer.ShouldReduce());
    }
    test.Run<WasmShuffleReducer>();
  }
}

#if V8_TARGET_ARCH_ARM64
TEST_F(ReducerTest, DecomposeDeinterleaveShuffles) {
  using Canonical = SimdShuffle::CanonicalShuffle;
  struct TestCase {
    Canonical shuffle;
    uint8_t demanded_bytes;
    std::array<Canonical, 3> patterns;
    uint8_t pattern_count;
    bool reverse_inputs = false;
    bool same_input = false;
  };
  constexpr Canonical kU = Canonical::kUnknown;
  constexpr Canonical kE8 = Canonical::kS8x16Even;
  constexpr Canonical kO8 = Canonical::kS8x16Odd;
  constexpr Canonical kE16 = Canonical::kS16x8Even;
  constexpr Canonical kO16 = Canonical::kS16x8Odd;
  constexpr std::array test_cases = {
      TestCase{Canonical::kS8x8DeinterleaveEvenEven, 8, {kE8, kE8, kU}, 2},
      TestCase{
          Canonical::kS8x8DeinterleaveEvenEven, 8, {kE8, kE8, kU}, 2, true},
      TestCase{Canonical::kS8x8DeinterleaveOddEven, 8, {kO8, kE8, kU}, 2},
      TestCase{Canonical::kS8x8DeinterleaveEvenOdd, 8, {kE8, kO8, kU}, 2},
      TestCase{Canonical::kS8x8DeinterleaveOddOdd, 8, {kO8, kO8, kU}, 2},
      TestCase{Canonical::kS8x8DeinterleaveEvenEven,
               8,
               {kE8, kE8, kU},
               2,
               false,
               true},
      // Also cover reducing these patterns further to four bytes. These were
      // the old instruction-selector S128Deinterleave4 test cases.
      TestCase{Canonical::kS8x8DeinterleaveEvenEven, 4, {kE8, kE8, kU}, 2},
      TestCase{Canonical::kS8x8DeinterleaveOddEven, 4, {kO8, kE8, kU}, 2},
      TestCase{Canonical::kS8x8DeinterleaveEvenOdd, 4, {kE8, kO8, kU}, 2},
      TestCase{Canonical::kS8x8DeinterleaveOddOdd, 4, {kO8, kO8, kU}, 2},
      TestCase{Canonical::kS16x4DeinterleaveEvenEven, 8, {kE16, kE16, kU}, 2},
      TestCase{
          Canonical::kS16x4DeinterleaveEvenEven, 8, {kE16, kE16, kU}, 2, true},
      TestCase{Canonical::kS16x4DeinterleaveOddEven, 8, {kO16, kE16, kU}, 2},
      TestCase{Canonical::kS16x4DeinterleaveEvenOdd, 8, {kE16, kO16, kU}, 2},
      TestCase{Canonical::kS16x4DeinterleaveOddOdd, 8, {kO16, kO16, kU}, 2},
      TestCase{Canonical::kS16x4DeinterleaveEvenEven,
               8,
               {kE16, kE16, kU},
               2,
               false,
               true},
      TestCase{Canonical::kS16x4DeinterleaveOddEven, 4, {kO16, kE16, kU}, 2},
      TestCase{Canonical::kS16x4DeinterleaveEvenOdd, 4, {kE16, kO16, kU}, 2},
      TestCase{Canonical::kS16x4DeinterleaveOddOdd, 4, {kO16, kO16, kU}, 2},
      TestCase{
          Canonical::kS16x4DeinterleaveOddEven, 4, {kO16, kE16, kU}, 2, true},
      TestCase{Canonical::kS8x8DeinterleaveEvenEven,
               4,
               {kE8, kE8, kU},
               2,
               false,
               true},
      TestCase{Canonical::kS8x8DeinterleaveOddEven,
               4,
               {kO8, kE8, kU},
               2,
               false,
               true},
      TestCase{Canonical::kS8x8DeinterleaveEvenOdd,
               4,
               {kE8, kO8, kU},
               2,
               false,
               true},
      TestCase{Canonical::kS8x8DeinterleaveOddOdd,
               4,
               {kO8, kO8, kU},
               2,
               false,
               true},
      TestCase{Canonical::kS8x4DeinterleaveEvenEvenEven, 4, {kE8, kE8, kE8}, 3},
      TestCase{Canonical::kS8x4DeinterleaveEvenEvenEven,
               4,
               {kE8, kE8, kE8},
               3,
               false,
               true},
      TestCase{Canonical::kS8x4DeinterleaveEvenEvenEven,
               4,
               {kE8, kE8, kE8},
               3,
               true},
      TestCase{Canonical::kS8x4DeinterleaveOddEvenEven, 4, {kO8, kE8, kE8}, 3},
      TestCase{Canonical::kS8x4DeinterleaveEvenOddEven, 4, {kE8, kO8, kE8}, 3},
      TestCase{Canonical::kS8x4DeinterleaveOddOddEven, 4, {kO8, kO8, kE8}, 3},
      TestCase{Canonical::kS8x4DeinterleaveEvenEvenOdd, 4, {kE8, kE8, kO8}, 3},
      TestCase{Canonical::kS8x4DeinterleaveOddEvenOdd, 4, {kO8, kE8, kO8}, 3},
      TestCase{Canonical::kS8x4DeinterleaveEvenOddOdd, 4, {kE8, kO8, kO8}, 3},
      TestCase{Canonical::kS8x4DeinterleaveOddOddOdd, 4, {kO8, kO8, kO8}, 3},
  };

  for (const TestCase& test_case : test_cases) {
    SCOPED_TRACE(static_cast<int>(test_case.shuffle));
    SCOPED_TRACE(static_cast<int>(test_case.demanded_bytes));
    auto shuffle = SimdShuffle::TryGetCanonicalMask(test_case.shuffle);
    ASSERT_TRUE(shuffle.has_value());
    for (uint8_t& index : *shuffle) {
      if (index >= 2 * kSimd128Size) index = 0;
    }
    if (test_case.reverse_inputs) {
      for (uint8_t i = 0; i < test_case.demanded_bytes; ++i) {
        (*shuffle)[i] ^= kSimd128Size;
      }
    }
    bool uses_left = false;
    bool uses_right = false;
    for (uint8_t i = 0; i < test_case.demanded_bytes; ++i) {
      uses_left |= (*shuffle)[i] < kSimd128Size;
      uses_right |= (*shuffle)[i] >= kSimd128Size;
    }
    const bool is_swizzle = test_case.same_input || !(uses_left && uses_right);
    auto test = CreateFromGraph(1, [&](auto& Asm) {
      auto left =
          __ Simd128Splat(__ Word32Constant(1), Simd128SplatOp::Kind::kI32x4);
      auto right =
          __ Simd128Splat(__ Word32Constant(2), Simd128SplatOp::Kind::kI32x4);
      OpIndex result =
          __ Simd128Shuffle(left, test_case.same_input ? left : right,
                            Simd128ShuffleOp::Kind::kI8x16, *shuffle);
      __ Return(__ Simd128ExtractLane(result,
                                      Simd128ExtractLaneOp::Kind::kI8x16U,
                                      test_case.demanded_bytes - 1));
    });

    test.Run<WasmShuffleReducer>();
    const ReturnOp* ret =
        test.graph().Get(test.graph().LastOperation()).TryCast<ReturnOp>();
    ASSERT_TRUE(ret);
    ASSERT_EQ(ret->return_values().size(), 1u);
    const Simd128ExtractLaneOp* extract = test.graph()
                                              .Get(ret->return_values()[0])
                                              .TryCast<Simd128ExtractLaneOp>();
    ASSERT_TRUE(extract);
    const Simd128ShuffleOp* stage =
        test.graph().Get(extract->input()).TryCast<Simd128ShuffleOp>();
    ASSERT_TRUE(stage);
    for (uint8_t i = test_case.pattern_count; i > 0; --i) {
      auto expected =
          SimdShuffle::TryGetCanonicalMask(test_case.patterns[i - 1]);
      ASSERT_TRUE(expected.has_value());
      const uint8_t stage_bytes =
          kSimd128Size >> (i - 1 +
                           (is_swizzle && test_case.demanded_bytes == 4 &&
                            test_case.pattern_count == 2));
      EXPECT_TRUE(std::equal(stage->shuffle.begin(),
                             stage->shuffle.begin() + stage_bytes,
                             expected->begin()));
      EXPECT_EQ(stage->kind, DemandedBytes::Low(stage_bytes).GetShuffleKind());
      if (i == 1) {
        auto splat_value = [&](OpIndex index) {
          const Simd128SplatOp* splat =
              test.graph().Get(index).TryCast<Simd128SplatOp>();
          CHECK_NOT_NULL(splat);
          const ConstantOp* constant =
              test.graph().Get(splat->input()).TryCast<ConstantOp>();
          CHECK_NOT_NULL(constant);
          return constant->word32();
        };
        EXPECT_EQ(splat_value(stage->left()),
                  test_case.reverse_inputs ? 2u : 1u);
        EXPECT_EQ(splat_value(stage->right()),
                  is_swizzle ? (test_case.reverse_inputs ? 2u : 1u)
                             : (test_case.reverse_inputs ? 1u : 2u));
        break;
      }
      EXPECT_EQ(stage->left(), stage->right());
      stage = test.graph().Get(stage->left()).TryCast<Simd128ShuffleOp>();
      ASSERT_TRUE(stage);
    }
  }
}

TEST_F(ReducerTest, DeinterleaveShufflesReuseGeneratedPrefix) {
  auto test = CreateFromGraph(1, [](auto& Asm) {
    auto left =
        __ Simd128Splat(__ Word32Constant(1), Simd128SplatOp::Kind::kI32x4);
    auto right =
        __ Simd128Splat(__ Word32Constant(2), Simd128SplatOp::Kind::kI32x4);
    constexpr std::array<uint8_t, kSimd128Size> even_even_even = {
        0, 8, 16, 24, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    constexpr std::array<uint8_t, kSimd128Size> even_even_odd = {
        4, 12, 20, 28, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    OpIndex first = Asm.Capture(
        __ Simd128Shuffle(left, right, Simd128ShuffleOp::Kind::kI8x16,
                          even_even_even),
        "first");
    OpIndex second = Asm.Capture(
        __ Simd128Shuffle(left, right, Simd128ShuffleOp::Kind::kI8x16,
                          even_even_odd),
        "second");
    OpIndex first_lane =
        __ Simd128ExtractLane(first, Simd128ExtractLaneOp::Kind::kI8x16U, 3);
    OpIndex second_lane =
        __ Simd128ExtractLane(second, Simd128ExtractLaneOp::Kind::kI8x16U, 3);
    __ Return(__ Word32Add(first_lane, second_lane));
  });

  test.Run<WasmShuffleReducer>();
  auto get_final_shuffle = [&](const char* capture) {
    for (OpIndex index : test.GetCapture(capture).generated_output) {
      const Simd128ShuffleOp* shuffle =
          test.graph().Get(index).TryCast<Simd128ShuffleOp>();
      if (shuffle && shuffle->kind == Simd128ShuffleOp::Kind::kI8x4) {
        return shuffle;
      }
    }
    return static_cast<const Simd128ShuffleOp*>(nullptr);
  };
  const Simd128ShuffleOp* first = get_final_shuffle("first");
  const Simd128ShuffleOp* second = get_final_shuffle("second");
  ASSERT_TRUE(first);
  ASSERT_TRUE(second);
  EXPECT_EQ(test.CountOp(Opcode::kSimd128Shuffle), 4u);
  EXPECT_EQ(first->left(), first->right());
  EXPECT_EQ(second->left(), second->right());
  EXPECT_EQ(first->left(), second->left());
}

TEST_F(ReducerTest, DeinterleaveShufflesDoNotReuseAcrossSiblingBlocks) {
  auto test = CreateFromGraph(1, [](auto& Asm) {
    Block* left_block = __ NewBlock();
    Block* right_block = __ NewBlock();
    auto left_input =
        __ Simd128Splat(__ Word32Constant(1), Simd128SplatOp::Kind::kI32x4);
    auto right_input =
        __ Simd128Splat(__ Word32Constant(2), Simd128SplatOp::Kind::kI32x4);
    __ Branch(
        __ TaggedEqual(Asm.GetParameter(0), __ SmiConstant(Smi::FromInt(0))),
        left_block, right_block);

    constexpr std::array<uint8_t, kSimd128Size> shuffle = {
        0, 8, 16, 24, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    __ Bind(left_block);
    OpIndex left =
        Asm.Capture(__ Simd128Shuffle(left_input, right_input,
                                      Simd128ShuffleOp::Kind::kI8x16, shuffle),
                    "left");
    __ Return(
        __ Simd128ExtractLane(left, Simd128ExtractLaneOp::Kind::kI32x4, 0));

    __ Bind(right_block);
    OpIndex right =
        Asm.Capture(__ Simd128Shuffle(left_input, right_input,
                                      Simd128ShuffleOp::Kind::kI8x16, shuffle),
                    "right");
    __ Return(
        __ Simd128ExtractLane(right, Simd128ExtractLaneOp::Kind::kI32x4, 0));
  });

  test.Run<WasmShuffleReducer>();
  auto get_final_shuffle = [&](const char* capture) {
    for (OpIndex index : test.GetCapture(capture).generated_output) {
      const Simd128ShuffleOp* shuffle =
          test.graph().Get(index).TryCast<Simd128ShuffleOp>();
      if (shuffle && shuffle->kind == Simd128ShuffleOp::Kind::kI8x4) {
        return shuffle;
      }
    }
    return static_cast<const Simd128ShuffleOp*>(nullptr);
  };
  const Simd128ShuffleOp* left = get_final_shuffle("left");
  const Simd128ShuffleOp* right = get_final_shuffle("right");
  ASSERT_TRUE(left);
  ASSERT_TRUE(right);
  EXPECT_EQ(test.CountOp(Opcode::kSimd128Shuffle), 6u);
  EXPECT_NE(left, right);
  EXPECT_NE(left->left(), right->left());
}
#endif  // V8_TARGET_ARCH_ARM64

TEST_F(ReducerTest, ShuffleTwoShuffles) {
  // The test graph builds a shuffle which shuffles two shuffles.
  // The below tuple consists of:
  // - shuffle bytes of the root shuffle.
  // - expected demanded bytes of the left shuffle.
  // - expected demanded bytes of the right shuffle.
  using config = std::tuple<std::array<uint8_t, kSimd128Size>, DemandedBytes,
                            DemandedBytes, uint8_t>;
  std::array test_list = std::to_array<config>({
      {{0, 16, 0, 16, 0, 16, 0, 16, 0, 16, 0, 16, 0, 16, 0, 16},
       DemandedBytes::Low(1),
       DemandedBytes::Low(1),
       15},
      {{30, 21, 22, 23, 24, 25, 26, 27, 0, 1, 18, 19, 20, 21, 22, 23},
       DemandedBytes::Low(2),
       DemandedBytes::Low(16),
       15},
      {{0, 1, 2, 3, 4, 5, 6, 7, 16, 17, 18, 19, 20, 21, 22, 23},
       DemandedBytes::Low(8),
       DemandedBytes::Low(8),
       15},
      {{0, 1, 2, 3, 0, 1, 2, 3, 0, 1, 2, 3, 20, 19, 18, 17},
       DemandedBytes::Low(4),
       v8_flags.wasm_deep_shuffle_opt ? DemandedBytes::Low(4)
                                      : DemandedBytes::Low(8),
       15},
      {{17, 16, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2},
       DemandedBytes::Low(16),
       DemandedBytes::Low(2),
       15},
      {{19, 18, 17, 16, 2, 3, 2, 3, 2, 3, 2, 3, 20, 21, 22, 23},
       v8_flags.wasm_deep_shuffle_opt ? DemandedBytes::Low(2)
                                      : DemandedBytes::Low(4),
       DemandedBytes::Low(8),
       15},
      {{19, 18, 17, 16, 2, 3, 2, 3, 2, 3, 2, 3, 20, 21, 22, 23},
       v8_flags.wasm_deep_shuffle_opt ? DemandedBytes::Low(2)
                                      : DemandedBytes::Low(4),
       DemandedBytes::Low(4),
       7},
      {{31, 30, 29, 28, 1, 2, 3, 3, 2, 3, 2, 3, 20, 21, 22, 23},
       DemandedBytes::Low(4),
       v8_flags.wasm_deep_shuffle_opt ? DemandedBytes::Low(4)
                                      : DemandedBytes::Low(16),
       7},
      {{1, 1, 17, 17, 0, 16, 0, 16, 0, 16, 0, 16, 0, 16, 0, 16},
       v8_flags.wasm_deep_shuffle_opt ? DemandedBytes::Low(1)
                                      : DemandedBytes::Low(2),
       v8_flags.wasm_deep_shuffle_opt ? DemandedBytes::Low(1)
                                      : DemandedBytes::Low(2),
       3},
      {{0, 1, 2, 3, 20, 21, 22, 23, 24, 21, 22, 23, 24, 25, 26, 27},
       DemandedBytes::Low(4),
       v8_flags.wasm_deep_shuffle_opt ? DemandedBytes::Low(4)
                                      : DemandedBytes::Low(8),
       4},
  });

  for (auto [test_shuffle, demanded_left, demanded_right, extract_lane] :
       test_list) {
    SCOPED_TRACE(static_cast<int32_t>(extract_lane));
    auto test = CreateFromGraph(1, [&test_shuffle, &extract_lane](auto& Asm) {
      auto ShuffleKind = Simd128ShuffleOp::Kind::kI8x16;
      auto zero =
          __ Simd128Splat(__ Word32Constant(0), Simd128SplatOp::Kind::kI32x4);
      auto one =
          __ Simd128Splat(__ Word32Constant(1), Simd128SplatOp::Kind::kI32x4);
      auto two =
          __ Simd128Splat(__ Word32Constant(2), Simd128SplatOp::Kind::kI32x4);
      auto three =
          __ Simd128Splat(__ Word32Constant(3), Simd128SplatOp::Kind::kI32x4);
      constexpr uint8_t shuffle_bytes[kSimd128Size] = {0, 1, 2, 3, 4, 5, 6, 7,
                                                       0, 0, 0, 0, 0, 0, 0, 0};
      OpIndex left_shuffle =
          Asm.Capture(__ Simd128Shuffle(zero, one, ShuffleKind, shuffle_bytes),
                      "left_shuffle");
      OpIndex right_shuffle =
          Asm.Capture(__ Simd128Shuffle(two, three, ShuffleKind, shuffle_bytes),
                      "right_shuffle");
      OpIndex root_shuffle = __ Simd128Shuffle(
          left_shuffle, right_shuffle, ShuffleKind, test_shuffle.data());
      OpIndex extract = __ Simd128ExtractLane(
          root_shuffle, Simd128ExtractLaneOp::Kind::kI8x16U, extract_lane);
      __ Return(extract);
    });
    WasmShuffleAnalyzer analyzer(test.zone(), test.graph());
    analyzer.Run();
    EXPECT_TRUE(analyzer.ShouldReduce());
    const Simd128ShuffleOp* left_shuffle =
        test.GetCapture("left_shuffle").GetAs<Simd128ShuffleOp>();
    const Simd128ShuffleOp* right_shuffle =
        test.GetCapture("right_shuffle").GetAs<Simd128ShuffleOp>();
    EXPECT_EQ(analyzer.GetDemandedBytes(left_shuffle).bytes(),
              demanded_left.bytes());
    EXPECT_EQ(analyzer.GetDemandedBytes(right_shuffle).bytes(),
              demanded_right.bytes());
    test.Run<WasmShuffleReducer>();
  }
}

namespace {
SimdShuffle::ShuffleArray<kSimd128Size> Mask(
    const SimdShuffle::CanonicalShuffle shuffle) {
  const std::optional<SimdShuffle::ShuffleArray<kSimd128Size>> byte_mask =
      SimdShuffle::TryGetCanonicalMask(shuffle);
  CHECK(byte_mask.has_value());
  return *byte_mask;
}
}  // namespace

TEST_F(ReducerTest, NarrowShuffle) {
  using Unary = Simd128UnaryOp::Kind;
  using Binary = Simd128BinopOp::Kind;
  using Shuffle = SimdShuffle::ShuffleArray<>;
  using CanonicalShuffle = SimdShuffle::CanonicalShuffle;

  struct Config {
    Unary left_extend;
    Unary right_extend;
    Shuffle lower_shuffle;
    Shuffle upper_shuffle;
    Binary narrow;
    bool expect_reduced;
    Shuffle expected_shuffle{};
  };

  const Shuffle zip8_low = Mask(CanonicalShuffle::kS8x16InterleaveLowHalves);
  const Shuffle zip16_low = Mask(CanonicalShuffle::kS16x8InterleaveLowHalves);
  const Shuffle zip16_high = Mask(CanonicalShuffle::kS16x8InterleaveHighHalves);
  const Shuffle zip32_low = Mask(CanonicalShuffle::kS32x4InterleaveLowHalves);
  const Shuffle zip32_high = Mask(CanonicalShuffle::kS32x4InterleaveHighHalves);

  const Config configs[] = {
      {Unary::kI16x8SConvertI8x16Low, Unary::kI16x8SConvertI8x16Low, zip16_low,
       zip16_high, Binary::kI8x16SConvertI16x8, true, zip8_low},
      {Unary::kI16x8UConvertI8x16Low, Unary::kI16x8UConvertI8x16Low, zip16_low,
       zip16_high, Binary::kI8x16UConvertI16x8, true, zip8_low},
      {Unary::kI32x4SConvertI16x8Low, Unary::kI32x4SConvertI16x8Low, zip32_low,
       zip32_high, Binary::kI16x8SConvertI32x4, true, zip16_low},
      {Unary::kI32x4UConvertI16x8Low, Unary::kI32x4UConvertI16x8Low, zip32_low,
       zip32_high, Binary::kI16x8UConvertI32x4, true, zip16_low},
      // Right extend's signedness mismatches from narrowing.
      {Unary::kI16x8SConvertI8x16Low, Unary::kI16x8UConvertI8x16Low, zip16_low,
       zip16_high, Binary::kI8x16SConvertI16x8, false},
      // Right extend's lane size mismatches from narrowing.
      {Unary::kI16x8SConvertI8x16Low, Unary::kI32x4SConvertI16x8Low, zip16_low,
       zip16_high, Binary::kI8x16SConvertI16x8, false},
      // Both extends' lane size mismatches from narrowing.
      {Unary::kI16x8SConvertI8x16Low, Unary::kI16x8SConvertI8x16Low, zip16_low,
       zip16_high, Binary::kI16x8SConvertI32x4, false},
      // Lower/upper shuffle's lane size mismatches from widening operations.
      {Unary::kI32x4SConvertI16x8Low, Unary::kI32x4SConvertI16x8Low, zip16_low,
       zip32_high, Binary::kI16x8SConvertI32x4, false},
      {Unary::kI32x4SConvertI16x8Low, Unary::kI32x4SConvertI16x8Low, zip32_low,
       zip16_high, Binary::kI16x8SConvertI32x4, false}};

  const RegisterRepresentation reps[] = {RegisterRepresentation::Simd128(),
                                         RegisterRepresentation::Simd128()};

  for (const Config& config : configs) {
    SCOPED_TRACE(config.left_extend);
    SCOPED_TRACE(config.right_extend);
    SCOPED_TRACE(::testing::PrintToString(config.lower_shuffle));
    SCOPED_TRACE(::testing::PrintToString(config.upper_shuffle));
    SCOPED_TRACE(config.narrow);

    auto test = CreateFromGraph(base::VectorOf(reps), [&](auto& Asm) {
      constexpr auto kind = Simd128ShuffleOp::Kind::kI8x16;
      OpIndex lhs = Asm.Capture(Asm.template GetParameter<Simd128>(0), "lhs");
      OpIndex rhs = Asm.Capture(Asm.template GetParameter<Simd128>(1), "rhs");
      OpIndex wide_left = __ Simd128Unary(lhs, config.left_extend);
      OpIndex wide_right = __ Simd128Unary(rhs, config.right_extend);
      OpIndex first_shuffle = __ Simd128Shuffle(wide_left, wide_right, kind,
                                                config.lower_shuffle.data());
      OpIndex second_shuffle = __ Simd128Shuffle(wide_left, wide_right, kind,
                                                 config.upper_shuffle.data());
      OpIndex narrow = Asm.Capture(
          __ Simd128Binop(first_shuffle, second_shuffle, config.narrow),
          "narrow");
      __ Return(narrow);
    });

    WasmShuffleAnalyzer analyzer(test.zone(), test.graph());
    analyzer.Run();
    const auto* narrow = test.GetCapture("narrow").GetAs<Simd128BinopOp>();
    ASSERT_NE(narrow, nullptr);
    EXPECT_EQ(analyzer.GetNarrowShuffleCandidate(test.graph().Index(*narrow))
                  .has_value(),
              config.expect_reduced);
    test.Run<WasmShuffleReducer>();
    test.Run<DeadCodeEliminationReducer>();

    if (!config.expect_reduced) {
      EXPECT_TRUE(test.GetCapture("narrow").GetAs<Simd128BinopOp>());
      continue;
    }
    const auto* shuffle = test.GetCapture("narrow").GetAs<Simd128ShuffleOp>();
    ASSERT_TRUE(shuffle);
    EXPECT_EQ(shuffle->kind, Simd128ShuffleOp::Kind::kI8x16);
    EXPECT_EQ(shuffle->shuffle, config.expected_shuffle);
    EXPECT_TRUE(test.GetCapture("lhs").Is(shuffle->left()));
    EXPECT_TRUE(test.GetCapture("rhs").Is(shuffle->right()));
    EXPECT_EQ(test.CountOp(Opcode::kSimd128Binop), 0u);
    EXPECT_EQ(test.CountOp(Opcode::kSimd128Unary), 0u);
    EXPECT_EQ(test.CountOp(Opcode::kSimd128Shuffle), 1u);
    EXPECT_TRUE(analyzer.ShouldReduce());
  }
}

class WasmDotShuffleTest
    : public ReducerTest,
      public ::testing::WithParamInterface<Simd128BinopOp::Kind> {};

INSTANTIATE_TEST_SUITE_P(
    SignedAndUnsigned, WasmDotShuffleTest,
    ::testing::Values(Simd128BinopOp::Kind::kI32x4DotI8x16S,
                      Simd128BinopOp::Kind::kI32x4DotI8x16U));

TEST_P(WasmDotShuffleTest, I32x4AddReduceOfDotI8x16) {
  auto test = CreateFromGraph(1, [](auto& Asm) {
    constexpr auto SplatKind = Simd128SplatOp::Kind::kI8x16;
    constexpr auto ShuffleKind = Simd128ShuffleOp::Kind::kI8x16;
    const Simd128BinopOp::Kind DotKind = GetParam();
    constexpr auto AddKind = Simd128BinopOp::Kind::kI32x4Add;
    constexpr uint8_t shuffle_bytes[kSimd128Size] = {
        0, 1, 8, 9, 2, 3, 10, 11, 4, 5, 12, 13, 6, 7, 14, 15};

    V<Simd128> left_input0 = Asm.Capture(
        __ Simd128Splat(__ Word32Constant(16), SplatKind), "left_input0");
    V<Simd128> right_input0 = Asm.Capture(
        __ Simd128Splat(__ Word32Constant(17), SplatKind), "right_input0");
    V<Simd128> left_input1 = Asm.Capture(
        __ Simd128Splat(__ Word32Constant(18), SplatKind), "left_input1");
    V<Simd128> right_input1 = Asm.Capture(
        __ Simd128Splat(__ Word32Constant(19), SplatKind), "right_input1");
    V<Simd128> left_input2 = Asm.Capture(
        __ Simd128Splat(__ Word32Constant(20), SplatKind), "left_input2");
    V<Simd128> right_input2 = Asm.Capture(
        __ Simd128Splat(__ Word32Constant(21), SplatKind), "right_input2");
    V<Simd128> initial_accumulator =
        __ Simd128Splat(__ Word32Constant(0), Simd128SplatOp::Kind::kI32x4);

    Block* loop = __ NewLoopHeader();
    Block *done = __ NewBlock(), *backedge = __ NewBlock();
    V<Word32> initial_iteration = __ Word32Constant(0);

    __ Goto(loop);
    __ Bind(loop);
    OpIndex accumulator_phi = __ PendingLoopPhi(
        initial_accumulator, RegisterRepresentation::Simd128());
    OpIndex iteration_phi =
        __ PendingLoopPhi(initial_iteration, RegisterRepresentation::Word32());

    V<Simd128> left_shuffle0 =
        __ Simd128Shuffle(left_input0, left_input0, ShuffleKind, shuffle_bytes);
    V<Simd128> right_shuffle0 = __ Simd128Shuffle(right_input0, right_input0,
                                                  ShuffleKind, shuffle_bytes);
    V<Simd128> dot0 = Asm.Capture(
        __ Simd128Binop(left_shuffle0, right_shuffle0, DotKind), "dot0");

    V<Simd128> left_shuffle1 =
        __ Simd128Shuffle(left_input1, left_input1, ShuffleKind, shuffle_bytes);
    V<Simd128> right_shuffle1 = __ Simd128Shuffle(right_input1, right_input1,
                                                  ShuffleKind, shuffle_bytes);
    V<Simd128> dot1 = Asm.Capture(
        __ Simd128Binop(left_shuffle1, right_shuffle1, DotKind), "dot1");

    V<Simd128> left_shuffle2 =
        __ Simd128Shuffle(left_input2, left_input2, ShuffleKind, shuffle_bytes);
    V<Simd128> right_shuffle2 = __ Simd128Shuffle(right_input2, right_input2,
                                                  ShuffleKind, shuffle_bytes);
    V<Simd128> dot2 = Asm.Capture(
        __ Simd128Binop(left_shuffle2, right_shuffle2, DotKind), "dot2");

    V<Simd128> dot_chain =
        __ Simd128Binop(__ Simd128Binop(dot0, dot1, AddKind), dot2, AddKind);
    V<Simd128> next_accumulator =
        __ Simd128Binop(V<Simd128>::Cast(accumulator_phi), dot_chain, AddKind);
    V<Word32> next_iteration = __ Word32Add(V<Word32>::Cast(iteration_phi), 1);
    __ Branch(__ Word32Equal(next_iteration, 4), done, backedge);

    __ Bind(backedge);
    __ Goto(loop);

    __ Bind(done);
    V<Simd128> reduce = __ Simd128Reduce(
        next_accumulator, Simd128ReduceOp::Kind::kI32x4AddReduce);
    __ Return(
        __ Simd128ExtractLane(reduce, Simd128ExtractLaneOp::Kind::kI32x4, 0));

    __ output_graph().template Replace<PhiOp>(
        accumulator_phi,
        base::VectorOf<OpIndex>({initial_accumulator, next_accumulator}),
        RegisterRepresentation::Simd128());
    __ output_graph().template Replace<PhiOp>(
        iteration_phi,
        base::VectorOf<OpIndex>({initial_iteration, next_iteration}),
        RegisterRepresentation::Word32());
  });

  test.Run<WasmShuffleReducer>();
  test.Run<DeadCodeEliminationReducer>();

  ASSERT_EQ(test.CountOp(Opcode::kSimd128Reduce), 1u);
  ASSERT_EQ(test.CountOp(Opcode::kSimd128Shuffle), 0u);

  struct DotExpectation {
    const char* dot;
    const char* left;
    const char* right;
  };
  for (const DotExpectation expectation :
       {DotExpectation{"dot0", "left_input0", "right_input0"},
        DotExpectation{"dot1", "left_input1", "right_input1"},
        DotExpectation{"dot2", "left_input2", "right_input2"}}) {
    const Simd128BinopOp* dot =
        test.GetCapture(expectation.dot).GetAs<Simd128BinopOp>();
    ASSERT_TRUE(dot);
    EXPECT_EQ(GetParam(), dot->kind);
    EXPECT_FALSE(test.graph().Get(dot->left()).Is<Simd128ShuffleOp>());
    EXPECT_FALSE(test.graph().Get(dot->right()).Is<Simd128ShuffleOp>());
    EXPECT_TRUE(test.GetCapture(expectation.left).Is(dot->left()));
    EXPECT_TRUE(test.GetCapture(expectation.right).Is(dot->right()));
  }
}

TEST_P(WasmDotShuffleTest, I32x4AddReduceOfDotI8x16InUnrolledLoop) {
  auto test = CreateFromGraph(1, [](auto& Asm) {
    constexpr auto SplatKind = Simd128SplatOp::Kind::kI8x16;
    constexpr auto ShuffleKind = Simd128ShuffleOp::Kind::kI8x16;
    const Simd128BinopOp::Kind DotKind = GetParam();
    constexpr auto AddKind = Simd128BinopOp::Kind::kI32x4Add;
    constexpr uint8_t shuffle_bytes[kSimd128Size] = {
        0, 1, 8, 9, 2, 3, 10, 11, 4, 5, 12, 13, 6, 7, 14, 15};

    V<Simd128> left_input = Asm.Capture(
        __ Simd128Splat(__ Word32Constant(16), SplatKind), "left_input");
    V<Simd128> right_input = Asm.Capture(
        __ Simd128Splat(__ Word32Constant(17), SplatKind), "right_input");
    V<Simd128> initial_accumulator =
        __ Simd128Splat(__ Word32Constant(0), Simd128SplatOp::Kind::kI32x4);

    Block* loop = __ NewLoopHeader();
    Block* done = __ NewBlock();
    V<Word32> initial_iteration = __ Word32Constant(0);

    __ Goto(loop);
    __ Bind(loop);
    OpIndex accumulator_phi = __ PendingLoopPhi(
        initial_accumulator, RegisterRepresentation::Simd128());
    OpIndex iteration_phi =
        __ PendingLoopPhi(initial_iteration, RegisterRepresentation::Word32());

    V<Simd128> left_shuffle =
        __ Simd128Shuffle(left_input, left_input, ShuffleKind, shuffle_bytes);
    V<Simd128> right_shuffle =
        __ Simd128Shuffle(right_input, right_input, ShuffleKind, shuffle_bytes);
    V<Simd128> dot = Asm.Capture(
        __ Simd128Binop(left_shuffle, right_shuffle, DotKind), "dot");

    V<Simd128> next_accumulator =
        __ Simd128Binop(V<Simd128>::Cast(accumulator_phi), dot, AddKind);
    V<Word32> next_iteration = __ Word32Add(V<Word32>::Cast(iteration_phi), 1);
    __ Branch(__ Word32Equal(next_iteration, 4), done, loop);

    __ Bind(done);
    V<Simd128> reduce = __ Simd128Reduce(
        next_accumulator, Simd128ReduceOp::Kind::kI32x4AddReduce);
    __ Return(
        __ Simd128ExtractLane(reduce, Simd128ExtractLaneOp::Kind::kI32x4, 0));

    __ output_graph().template Replace<PhiOp>(
        accumulator_phi,
        base::VectorOf<OpIndex>({initial_accumulator, next_accumulator}),
        RegisterRepresentation::Simd128());
    __ output_graph().template Replace<PhiOp>(
        iteration_phi,
        base::VectorOf<OpIndex>({initial_iteration, next_iteration}),
        RegisterRepresentation::Word32());
  });

  LoopUnrollingAnalyzer analyzer(test.zone(), &test.graph(), true);
  ASSERT_TRUE(analyzer.CanUnrollAtLeastOneLoop());
  test.graph().set_loop_unrolling_analyzer(&analyzer);
  test.Run<LoopUnrollingReducer>();

  test.Run<WasmShuffleReducer>();
  test.Run<DeadCodeEliminationReducer>();

  ASSERT_EQ(test.CountOp(Opcode::kSimd128Reduce), 1u);
  ASSERT_EQ(test.CountOp(Opcode::kSimd128Shuffle), 0u);

  const auto& dots = test.GetCapture("dot").generated_output;
  ASSERT_FALSE(dots.empty());
  for (OpIndex dot_index : dots) {
    const Simd128BinopOp* dot =
        test.graph().Get(dot_index).TryCast<Simd128BinopOp>();
    ASSERT_TRUE(dot);
    EXPECT_EQ(GetParam(), dot->kind);
    EXPECT_FALSE(test.graph().Get(dot->left()).Is<Simd128ShuffleOp>());
    EXPECT_FALSE(test.graph().Get(dot->right()).Is<Simd128ShuffleOp>());
    EXPECT_TRUE(
        test.GetCapture("left_input").generated_output.contains(dot->left()));
    EXPECT_TRUE(
        test.GetCapture("right_input").generated_output.contains(dot->right()));
  }
}

TEST_P(WasmDotShuffleTest, I32x4AddReduceOfDotI8x16WithoutPhi) {
  auto test = CreateFromGraph(1, [](auto& Asm) {
    constexpr auto SplatKind = Simd128SplatOp::Kind::kI8x16;
    constexpr auto ShuffleKind = Simd128ShuffleOp::Kind::kI8x16;
    const Simd128BinopOp::Kind DotKind = GetParam();
    constexpr uint8_t shuffle_bytes[kSimd128Size] = {
        0, 1, 8, 9, 2, 3, 10, 11, 4, 5, 12, 13, 6, 7, 14, 15};

    V<Simd128> left_input = Asm.Capture(
        __ Simd128Splat(__ Word32Constant(16), SplatKind), "left_input");
    V<Simd128> right_input = Asm.Capture(
        __ Simd128Splat(__ Word32Constant(17), SplatKind), "right_input");
    V<Simd128> left_shuffle =
        __ Simd128Shuffle(left_input, left_input, ShuffleKind, shuffle_bytes);
    V<Simd128> right_shuffle =
        __ Simd128Shuffle(right_input, right_input, ShuffleKind, shuffle_bytes);
    V<Simd128> dot = Asm.Capture(
        __ Simd128Binop(left_shuffle, right_shuffle, DotKind), "dot");
    V<Simd128> reduce =
        __ Simd128Reduce(dot, Simd128ReduceOp::Kind::kI32x4AddReduce);
    __ Return(
        __ Simd128ExtractLane(reduce, Simd128ExtractLaneOp::Kind::kI32x4, 0));
  });

  test.Run<WasmShuffleReducer>();
  test.Run<DeadCodeEliminationReducer>();

  ASSERT_EQ(test.CountOp(Opcode::kSimd128Reduce), 1u);
  ASSERT_EQ(test.CountOp(Opcode::kSimd128Shuffle), 0u);

  const Simd128BinopOp* dot = test.GetCapture("dot").GetAs<Simd128BinopOp>();
  ASSERT_TRUE(dot);
  EXPECT_EQ(GetParam(), dot->kind);
  EXPECT_FALSE(test.graph().Get(dot->left()).Is<Simd128ShuffleOp>());
  EXPECT_FALSE(test.graph().Get(dot->right()).Is<Simd128ShuffleOp>());
  EXPECT_TRUE(test.GetCapture("left_input").Is(dot->left()));
  EXPECT_TRUE(test.GetCapture("right_input").Is(dot->right()));
}

TEST_P(WasmDotShuffleTest, I32x4AddReduceOfDotI8x16WithUnsafeShuffle) {
  const RegisterRepresentation simd128 = RegisterRepresentation::Simd128();
  std::array reps = {simd128, simd128};
  auto test = CreateFromGraph(base::VectorOf(reps), [](auto& Asm) {
    constexpr auto ShuffleKind = Simd128ShuffleOp::Kind::kI8x16;
    const Simd128BinopOp::Kind DotKind = GetParam();
    constexpr uint8_t shuffle_bytes[kSimd128Size] = {0, 1, 2, 3, 4, 5, 6, 7,
                                                     0, 0, 0, 0, 0, 0, 0, 0};

    V<Simd128> left_input = Asm.template GetParameter<Simd128>(0);
    V<Simd128> right_input = Asm.template GetParameter<Simd128>(1);
    V<Simd128> left_shuffle = Asm.Capture(
        __ Simd128Shuffle(left_input, left_input, ShuffleKind, shuffle_bytes),
        "left_shuffle");
    V<Simd128> right_shuffle = Asm.Capture(
        __ Simd128Shuffle(right_input, right_input, ShuffleKind, shuffle_bytes),
        "right_shuffle");
    V<Simd128> dot = Asm.Capture(
        __ Simd128Binop(left_shuffle, right_shuffle, DotKind), "dot");
    V<Simd128> reduce =
        __ Simd128Reduce(dot, Simd128ReduceOp::Kind::kI32x4AddReduce);
    __ Return(
        __ Simd128ExtractLane(reduce, Simd128ExtractLaneOp::Kind::kI32x4, 0));
  });

  test.Run<WasmShuffleReducer>();
  test.Run<DeadCodeEliminationReducer>();

  ASSERT_EQ(test.CountOp(Opcode::kSimd128Reduce), 1u);
  ASSERT_EQ(test.CountOp(Opcode::kSimd128Shuffle), 2u);

  const Simd128BinopOp* dot = test.GetCapture("dot").GetAs<Simd128BinopOp>();
  ASSERT_TRUE(dot);
  EXPECT_EQ(GetParam(), dot->kind);
  EXPECT_TRUE(test.GetCapture("left_shuffle").Is(dot->left()));
  EXPECT_TRUE(test.GetCapture("right_shuffle").Is(dot->right()));
}

TEST_P(WasmDotShuffleTest, I32x4AddReduceOfTwoDotsWithoutPhi) {
  auto test = CreateFromGraph(1, [](auto& Asm) {
    constexpr auto SplatKind = Simd128SplatOp::Kind::kI8x16;
    constexpr auto ShuffleKind = Simd128ShuffleOp::Kind::kI8x16;
    const Simd128BinopOp::Kind DotKind = GetParam();
    constexpr auto AddKind = Simd128BinopOp::Kind::kI32x4Add;
    constexpr uint8_t shuffle_bytes[kSimd128Size] = {
        0, 1, 8, 9, 2, 3, 10, 11, 4, 5, 12, 13, 6, 7, 14, 15};

    V<Simd128> left_input0 = Asm.Capture(
        __ Simd128Splat(__ Word32Constant(16), SplatKind), "left_input0");
    V<Simd128> right_input0 = Asm.Capture(
        __ Simd128Splat(__ Word32Constant(17), SplatKind), "right_input0");
    V<Simd128> left_input1 = Asm.Capture(
        __ Simd128Splat(__ Word32Constant(18), SplatKind), "left_input1");
    V<Simd128> right_input1 = Asm.Capture(
        __ Simd128Splat(__ Word32Constant(19), SplatKind), "right_input1");

    V<Simd128> left_shuffle0 =
        __ Simd128Shuffle(left_input0, left_input0, ShuffleKind, shuffle_bytes);
    V<Simd128> right_shuffle0 = __ Simd128Shuffle(right_input0, right_input0,
                                                  ShuffleKind, shuffle_bytes);
    V<Simd128> dot0 = Asm.Capture(
        __ Simd128Binop(left_shuffle0, right_shuffle0, DotKind), "dot0");

    V<Simd128> left_shuffle1 =
        __ Simd128Shuffle(left_input1, left_input1, ShuffleKind, shuffle_bytes);
    V<Simd128> right_shuffle1 = __ Simd128Shuffle(right_input1, right_input1,
                                                  ShuffleKind, shuffle_bytes);
    V<Simd128> dot1 = Asm.Capture(
        __ Simd128Binop(left_shuffle1, right_shuffle1, DotKind), "dot1");

    V<Simd128> reduce =
        __ Simd128Reduce(__ Simd128Binop(dot0, dot1, AddKind),
                         Simd128ReduceOp::Kind::kI32x4AddReduce);
    __ Return(
        __ Simd128ExtractLane(reduce, Simd128ExtractLaneOp::Kind::kI32x4, 0));
  });

  test.Run<WasmShuffleReducer>();
  test.Run<DeadCodeEliminationReducer>();

  ASSERT_EQ(test.CountOp(Opcode::kSimd128Reduce), 1u);
  ASSERT_EQ(test.CountOp(Opcode::kSimd128Shuffle), 0u);

  struct DotExpectation {
    const char* dot;
    const char* left;
    const char* right;
  };
  for (const DotExpectation expectation :
       {DotExpectation{"dot0", "left_input0", "right_input0"},
        DotExpectation{"dot1", "left_input1", "right_input1"}}) {
    const Simd128BinopOp* dot =
        test.GetCapture(expectation.dot).GetAs<Simd128BinopOp>();
    ASSERT_TRUE(dot);
    EXPECT_EQ(GetParam(), dot->kind);
    EXPECT_FALSE(test.graph().Get(dot->left()).Is<Simd128ShuffleOp>());
    EXPECT_FALSE(test.graph().Get(dot->right()).Is<Simd128ShuffleOp>());
    EXPECT_TRUE(test.GetCapture(expectation.left).Is(dot->left()));
    EXPECT_TRUE(test.GetCapture(expectation.right).Is(dot->right()));
  }
}

TEST_P(WasmDotShuffleTest, I32x4AddReduceOfTwoDotsWithSideReduce) {
  auto test = CreateFromGraph(1, [](auto& Asm) {
    constexpr auto SplatKind = Simd128SplatOp::Kind::kI8x16;
    constexpr auto ShuffleKind = Simd128ShuffleOp::Kind::kI8x16;
    const Simd128BinopOp::Kind DotKind = GetParam();
    constexpr auto AddKind = Simd128BinopOp::Kind::kI32x4Add;
    constexpr uint8_t shuffle_bytes[kSimd128Size] = {
        0, 1, 8, 9, 2, 3, 10, 11, 4, 5, 12, 13, 6, 7, 14, 15};

    V<Simd128> left_input0 = Asm.Capture(
        __ Simd128Splat(__ Word32Constant(16), SplatKind), "left_input0");
    V<Simd128> right_input0 = Asm.Capture(
        __ Simd128Splat(__ Word32Constant(17), SplatKind), "right_input0");
    V<Simd128> left_input1 = Asm.Capture(
        __ Simd128Splat(__ Word32Constant(18), SplatKind), "left_input1");
    V<Simd128> right_input1 = Asm.Capture(
        __ Simd128Splat(__ Word32Constant(19), SplatKind), "right_input1");

    V<Simd128> left_shuffle0 =
        __ Simd128Shuffle(left_input0, left_input0, ShuffleKind, shuffle_bytes);
    V<Simd128> right_shuffle0 = __ Simd128Shuffle(right_input0, right_input0,
                                                  ShuffleKind, shuffle_bytes);
    V<Simd128> dot0 = Asm.Capture(
        __ Simd128Binop(left_shuffle0, right_shuffle0, DotKind), "dot0");

    V<Simd128> left_shuffle1 =
        __ Simd128Shuffle(left_input1, left_input1, ShuffleKind, shuffle_bytes);
    V<Simd128> right_shuffle1 = __ Simd128Shuffle(right_input1, right_input1,
                                                  ShuffleKind, shuffle_bytes);
    V<Simd128> dot1 = Asm.Capture(
        __ Simd128Binop(left_shuffle1, right_shuffle1, DotKind), "dot1");

    V<Simd128> reduce0 =
        __ Simd128Reduce(__ Simd128Binop(dot0, dot1, AddKind),
                         Simd128ReduceOp::Kind::kI32x4AddReduce);
    V<Simd128> reduce1 =
        __ Simd128Reduce(dot0, Simd128ReduceOp::Kind::kI32x4AddReduce);
    V<Word32> extract0 = V<Word32>::Cast(
        __ Simd128ExtractLane(reduce0, Simd128ExtractLaneOp::Kind::kI32x4, 0));
    V<Word32> extract1 = V<Word32>::Cast(
        __ Simd128ExtractLane(reduce1, Simd128ExtractLaneOp::Kind::kI32x4, 0));
    __ Return(__ Word32Add(extract0, extract1));
  });

  test.Run<WasmShuffleReducer>();
  test.Run<DeadCodeEliminationReducer>();

  ASSERT_EQ(test.CountOp(Opcode::kSimd128Reduce), 2u);
  ASSERT_EQ(test.CountOp(Opcode::kSimd128Shuffle), 0u);

  struct DotExpectation {
    const char* dot;
    const char* left;
    const char* right;
  };
  for (const DotExpectation expectation :
       {DotExpectation{"dot0", "left_input0", "right_input0"},
        DotExpectation{"dot1", "left_input1", "right_input1"}}) {
    const Simd128BinopOp* dot =
        test.GetCapture(expectation.dot).GetAs<Simd128BinopOp>();
    ASSERT_TRUE(dot);
    EXPECT_EQ(GetParam(), dot->kind);
    EXPECT_FALSE(test.graph().Get(dot->left()).Is<Simd128ShuffleOp>());
    EXPECT_FALSE(test.graph().Get(dot->right()).Is<Simd128ShuffleOp>());
    EXPECT_TRUE(test.GetCapture(expectation.left).Is(dot->left()));
    EXPECT_TRUE(test.GetCapture(expectation.right).Is(dot->right()));
  }
}

TEST_P(WasmDotShuffleTest, I32x4AddReduceOfSharedDotThroughTwoAdds) {
  auto test = CreateFromGraph(1, [](auto& Asm) {
    constexpr auto SplatKind = Simd128SplatOp::Kind::kI8x16;
    constexpr auto ShuffleKind = Simd128ShuffleOp::Kind::kI8x16;
    const Simd128BinopOp::Kind DotKind = GetParam();
    constexpr auto AddKind = Simd128BinopOp::Kind::kI32x4Add;
    constexpr uint8_t shuffle_bytes[kSimd128Size] = {
        0, 1, 8, 9, 2, 3, 10, 11, 4, 5, 12, 13, 6, 7, 14, 15};

    V<Simd128> left_input = Asm.Capture(
        __ Simd128Splat(__ Word32Constant(16), SplatKind), "left_input");
    V<Simd128> right_input = Asm.Capture(
        __ Simd128Splat(__ Word32Constant(17), SplatKind), "right_input");
    V<Simd128> acc0 =
        __ Simd128Splat(__ Word32Constant(18), Simd128SplatOp::Kind::kI32x4);
    V<Simd128> acc1 =
        __ Simd128Splat(__ Word32Constant(19), Simd128SplatOp::Kind::kI32x4);

    V<Simd128> left_shuffle =
        __ Simd128Shuffle(left_input, left_input, ShuffleKind, shuffle_bytes);
    V<Simd128> right_shuffle =
        __ Simd128Shuffle(right_input, right_input, ShuffleKind, shuffle_bytes);
    V<Simd128> dot = Asm.Capture(
        __ Simd128Binop(left_shuffle, right_shuffle, DotKind), "dot");

    V<Simd128> reduce0 =
        __ Simd128Reduce(__ Simd128Binop(dot, acc0, AddKind),
                         Simd128ReduceOp::Kind::kI32x4AddReduce);
    V<Simd128> reduce1 =
        __ Simd128Reduce(__ Simd128Binop(dot, acc1, AddKind),
                         Simd128ReduceOp::Kind::kI32x4AddReduce);
    V<Word32> extract0 = V<Word32>::Cast(
        __ Simd128ExtractLane(reduce0, Simd128ExtractLaneOp::Kind::kI32x4, 0));
    V<Word32> extract1 = V<Word32>::Cast(
        __ Simd128ExtractLane(reduce1, Simd128ExtractLaneOp::Kind::kI32x4, 0));
    __ Return(__ Word32Add(extract0, extract1));
  });

  test.Run<WasmShuffleReducer>();
  test.Run<DeadCodeEliminationReducer>();

  ASSERT_EQ(test.CountOp(Opcode::kSimd128Reduce), 2u);
  // The Dot is used by two Adds and our current checks only directly test for
  // other AddReduce users so the analysis can't prove the legality.
  ASSERT_EQ(test.CountOp(Opcode::kSimd128Shuffle), 2u);

  const Simd128BinopOp* dot = test.GetCapture("dot").GetAs<Simd128BinopOp>();
  ASSERT_TRUE(dot);
  EXPECT_EQ(GetParam(), dot->kind);
  const Simd128ShuffleOp* left_shuffle =
      test.graph().Get(dot->left()).TryCast<Simd128ShuffleOp>();
  const Simd128ShuffleOp* right_shuffle =
      test.graph().Get(dot->right()).TryCast<Simd128ShuffleOp>();
  ASSERT_TRUE(left_shuffle);
  ASSERT_TRUE(right_shuffle);
  EXPECT_TRUE(test.GetCapture("left_input").Is(left_shuffle->left()));
  EXPECT_TRUE(test.GetCapture("right_input").Is(right_shuffle->left()));
}

namespace {
auto ShuffleKind = Simd128ShuffleOp::Kind::kI8x16;
constexpr uint8_t shuffle_bytes_even[kSimd128Size] = {
    0, 1, 2, 3, 4, 5, 6, 7, 16, 17, 18, 19, 20, 21, 22, 23};
constexpr uint8_t shuffle_bytes_odd[kSimd128Size] = {
    8, 9, 10, 11, 12, 13, 14, 15, 24, 25, 26, 27, 28, 29, 30, 31};
}  // namespace

TEST_F(ReducerTest, LoadInterleaveTwo) {
  auto test = CreateFromGraph(2, [](auto& Asm) {
    auto base = __ BitcastTaggedToWordPtr(Asm.GetParameter(0));
    auto index = __ BitcastTaggedToWordPtr(Asm.GetParameter(1));
    auto ld0 = __ Load(base, index, LoadOp::Kind::Trapping(),
                       MemoryRepresentation::Simd128(),
                       RegisterRepresentation::Simd128(), 0);
    auto ld1 = __ Load(base, index, LoadOp::Kind::Trapping(),
                       MemoryRepresentation::Simd128(),
                       RegisterRepresentation::Simd128(), kSimd128Size);
    auto even_shuffle =
        __ Simd128Shuffle(ld0, ld1, ShuffleKind, shuffle_bytes_even);
    auto odd_shuffle =
        __ Simd128Shuffle(ld0, ld1, ShuffleKind, shuffle_bytes_odd);
    __ Return(__ Simd128Binop(even_shuffle, odd_shuffle,
                              Simd128BinopOp::Kind::kF64x2Add));
  });
  WasmShuffleAnalyzer analyzer(test.zone(), test.graph());
  analyzer.Run();
  EXPECT_EQ(analyzer.ShouldReduce(), v8_flags.wasm_deinterleave_loads);
}

TEST_F(ReducerTest, LoadInterleaveTwoNegativeDiffOffset) {
  auto test = CreateFromGraph(2, [](auto& Asm) {
    auto base = __ BitcastTaggedToWordPtr(Asm.GetParameter(0));
    auto index = __ BitcastTaggedToWordPtr(Asm.GetParameter(1));
    auto ld0 = __ Load(base, index, LoadOp::Kind::Trapping(),
                       MemoryRepresentation::Simd128(),
                       RegisterRepresentation::Simd128(), 0);
    auto ld1 = __ Load(base, index, LoadOp::Kind::Trapping(),
                       MemoryRepresentation::Simd128(),
                       RegisterRepresentation::Simd128(), kSimd128Size);
    auto even_shuffle =
        __ Simd128Shuffle(ld1, ld0, ShuffleKind, shuffle_bytes_even);
    auto odd_shuffle =
        __ Simd128Shuffle(ld1, ld0, ShuffleKind, shuffle_bytes_odd);
    __ Return(__ Simd128Binop(even_shuffle, odd_shuffle,
                              Simd128BinopOp::Kind::kF64x2Add));
  });
  WasmShuffleAnalyzer analyzer(test.zone(), test.graph());
  analyzer.Run();
  EXPECT_FALSE(analyzer.ShouldReduce());
  // TODO(sparker): This should expect TRUE when absolute difference
  // between loads offsets in deinterleaved load reduction is implemented.
}

TEST_F(ReducerTest, LoadInterleaveTwoNoIndex) {
  auto test = CreateFromGraph(1, [](auto& Asm) {
    auto ld0 = __ Load(Asm.GetParameter(0), {}, LoadOp::Kind::TaggedBase(),
                       MemoryRepresentation::Simd128(),
                       RegisterRepresentation::Simd128(), 0);
    auto ld1 = __ Load(Asm.GetParameter(0), {}, LoadOp::Kind::TaggedBase(),
                       MemoryRepresentation::Simd128(),
                       RegisterRepresentation::Simd128(), kSimd128Size);
    auto even_shuffle =
        __ Simd128Shuffle(ld0, ld1, ShuffleKind, shuffle_bytes_even);
    auto odd_shuffle =
        __ Simd128Shuffle(ld0, ld1, ShuffleKind, shuffle_bytes_odd);
    __ Return(__ Simd128Binop(even_shuffle, odd_shuffle,
                              Simd128BinopOp::Kind::kF64x2Mul));
  });
  WasmShuffleAnalyzer analyzer(test.zone(), test.graph());
  analyzer.Run();
  EXPECT_EQ(analyzer.ShouldReduce(), v8_flags.wasm_deinterleave_loads);
}

TEST_F(ReducerTest, LoadInterleaveTwoWrongIndex) {
  auto test = CreateFromGraph(2, [](auto& Asm) {
    auto ld0 = __ Load(Asm.GetParameter(0), {}, LoadOp::Kind::TaggedBase(),
                       MemoryRepresentation::Simd128(),
                       RegisterRepresentation::Simd128(), 0);
    auto index = __ BitcastTaggedToWordPtr(Asm.GetParameter(1));
    auto ld1 = __ Load(Asm.GetParameter(0), index, LoadOp::Kind::TaggedBase(),
                       MemoryRepresentation::Simd128(),
                       RegisterRepresentation::Simd128(), kSimd128Size);
    auto even_shuffle =
        __ Simd128Shuffle(ld0, ld1, ShuffleKind, shuffle_bytes_even);
    auto odd_shuffle =
        __ Simd128Shuffle(ld0, ld1, ShuffleKind, shuffle_bytes_odd);
    __ Return(__ Simd128Binop(even_shuffle, odd_shuffle,
                              Simd128BinopOp::Kind::kF64x2Mul));
  });
  WasmShuffleAnalyzer analyzer(test.zone(), test.graph());
  analyzer.Run();
  EXPECT_FALSE(analyzer.ShouldReduce());
}

TEST_F(ReducerTest, LoadInterleaveNoIndexNegativeDiffOffset) {
  auto test = CreateFromGraph(2, [](auto& Asm) {
    auto base = __ BitcastTaggedToWordPtr(Asm.GetParameter(0));
    auto ld0 = __ Load(base, {}, LoadOp::Kind::Trapping(),
                       MemoryRepresentation::Simd128(),
                       RegisterRepresentation::Simd128(), 0);
    auto ld1 = __ Load(base, {}, LoadOp::Kind::Trapping(),
                       MemoryRepresentation::Simd128(),
                       RegisterRepresentation::Simd128(), kSimd128Size);
    auto even_shuffle =
        __ Simd128Shuffle(ld1, ld0, ShuffleKind, shuffle_bytes_even);
    auto odd_shuffle =
        __ Simd128Shuffle(ld1, ld0, ShuffleKind, shuffle_bytes_odd);
    __ Return(__ Simd128Binop(even_shuffle, odd_shuffle,
                              Simd128BinopOp::Kind::kF64x2Add));
  });
  WasmShuffleAnalyzer analyzer(test.zone(), test.graph());
  analyzer.Run();
  EXPECT_FALSE(analyzer.ShouldReduce());
  // TODO(sparker): This should expect TRUE when absolute difference
  // between loads offsets in deinterleaved load reduction is implemented.
}

TEST_F(ReducerTest, LoadInterleaveTwoNoIndexWrongOffset) {
  auto test = CreateFromGraph(1, [](auto& Asm) {
    auto base = __ BitcastTaggedToWordPtr(Asm.GetParameter(0));
    auto ld0 = __ Load(base, {}, LoadOp::Kind::Trapping(),
                       MemoryRepresentation::Simd128(),
                       RegisterRepresentation::Simd128(), 0);
    auto ld1 = __ Load(base, {}, LoadOp::Kind::Trapping(),
                       MemoryRepresentation::Simd128(),
                       RegisterRepresentation::Simd128(), 2 * kSimd128Size);
    auto even_shuffle =
        __ Simd128Shuffle(ld0, ld1, ShuffleKind, shuffle_bytes_even);
    auto odd_shuffle =
        __ Simd128Shuffle(ld0, ld1, ShuffleKind, shuffle_bytes_odd);
    __ Return(__ Simd128Binop(even_shuffle, odd_shuffle,
                              Simd128BinopOp::Kind::kI64x2Mul));
  });
  WasmShuffleAnalyzer analyzer(test.zone(), test.graph());
  analyzer.Run();
  EXPECT_FALSE(analyzer.ShouldReduce());
}

TEST_F(ReducerTest, LoadInterleaveTwoNoIndexNotSameKind) {
  auto test = CreateFromGraph(1, [](auto& Asm) {
    auto ld0 = __ Load(Asm.GetParameter(0), {}, LoadOp::Kind::TaggedBase(),
                       MemoryRepresentation::Simd128(),
                       RegisterRepresentation::Simd128(), 0);
    auto base = __ BitcastTaggedToWordPtr(Asm.GetParameter(0));
    auto ld1 = __ Load(base, {}, LoadOp::Kind::Trapping(),
                       MemoryRepresentation::Simd128(),
                       RegisterRepresentation::Simd128(), kSimd128Size);
    auto even_shuffle =
        __ Simd128Shuffle(ld0, ld1, ShuffleKind, shuffle_bytes_even);
    auto odd_shuffle =
        __ Simd128Shuffle(ld0, ld1, ShuffleKind, shuffle_bytes_odd);
    __ Return(__ Simd128Binop(even_shuffle, odd_shuffle,
                              Simd128BinopOp::Kind::kI64x2Sub));
  });
  WasmShuffleAnalyzer analyzer(test.zone(), test.graph());
  analyzer.Run();
  EXPECT_FALSE(analyzer.ShouldReduce());
}

TEST_F(ReducerTest, LoadInterleaveTwoNoIndexNotLeftAndRight) {
  auto test = CreateFromGraph(1, [](auto& Asm) {
    auto base = __ BitcastTaggedToWordPtr(Asm.GetParameter(0));
    auto ld0 = __ Load(base, {}, LoadOp::Kind::Trapping(),
                       MemoryRepresentation::Simd128(),
                       RegisterRepresentation::Simd128(), 0);
    auto ld1 = __ Load(base, {}, LoadOp::Kind::Trapping(),
                       MemoryRepresentation::Simd128(),
                       RegisterRepresentation::Simd128(), kSimd128Size);
    auto even_shuffle =
        __ Simd128Shuffle(ld1, ld0, ShuffleKind, shuffle_bytes_even);
    auto odd_shuffle =
        __ Simd128Shuffle(ld0, ld1, ShuffleKind, shuffle_bytes_odd);
    __ Return(__ Simd128Binop(even_shuffle, odd_shuffle,
                              Simd128BinopOp::Kind::kF64x2Mul));
  });
  WasmShuffleAnalyzer analyzer(test.zone(), test.graph());
  analyzer.Run();
  EXPECT_FALSE(analyzer.ShouldReduce());
}

TEST_F(ReducerTest, LoadInterleaveTwoNoIndexCantReschedule) {
  auto test = CreateFromGraph(1, [](auto& Asm) {
    auto base = __ BitcastTaggedToWordPtr(Asm.GetParameter(0));
    auto ld0 = __ Load(base, {}, LoadOp::Kind::Trapping(),
                       MemoryRepresentation::Simd128(),
                       RegisterRepresentation::Simd128(), 0);
    auto data = __ HeapConstant(Asm.factory().undefined_value());
    __ Store(Asm.GetParameter(0), data, StoreOp::Kind::TaggedBase(),
             MemoryRepresentation::TaggedPointer(),
             WriteBarrierKind::kNoWriteBarrier, 0, true);
    auto ld1 = __ Load(base, {}, LoadOp::Kind::Trapping(),
                       MemoryRepresentation::Simd128(),
                       RegisterRepresentation::Simd128(), kSimd128Size);
    auto even_shuffle =
        __ Simd128Shuffle(ld0, ld1, ShuffleKind, shuffle_bytes_even);
    auto odd_shuffle =
        __ Simd128Shuffle(ld0, ld1, ShuffleKind, shuffle_bytes_odd);
    __ Return(__ Simd128Binop(even_shuffle, odd_shuffle,
                              Simd128BinopOp::Kind::kF64x2Mul));
  });
  WasmShuffleAnalyzer analyzer(test.zone(), test.graph());
  analyzer.Run();
  EXPECT_FALSE(analyzer.ShouldReduce());
}

TEST_F(ReducerTest, LoadInterleaveTwoWrongBlocks) {
  auto test = CreateFromGraph(2, [](auto& Asm) {
    Block* block_a = __ NewBlock();
    Block* block_b = __ NewBlock();
    Block* block_c = __ NewBlock();
    Block* block_d = __ NewBlock();
    __ Bind(block_a);
    auto base = __ BitcastTaggedToWordPtr(Asm.GetParameter(0));
    auto index = __ BitcastTaggedToWordPtr(Asm.GetParameter(1));
    __ Goto(block_b);
    __ Bind(block_b);
    auto ld0 = __ Load(base, index, LoadOp::Kind::Trapping(),
                       MemoryRepresentation::Simd128(),
                       RegisterRepresentation::Simd128(), 0);
    __ Goto(block_c);
    __ Bind(block_c);
    auto ld1 = __ Load(base, index, LoadOp::Kind::Trapping(),
                       MemoryRepresentation::Simd128(),
                       RegisterRepresentation::Simd128(), kSimd128Size);
    __ Goto(block_d);
    __ Bind(block_d);
    auto even_shuffle =
        __ Simd128Shuffle(ld0, ld1, ShuffleKind, shuffle_bytes_even);
    auto odd_shuffle =
        __ Simd128Shuffle(ld0, ld1, ShuffleKind, shuffle_bytes_odd);
    __ Return(__ Simd128Binop(even_shuffle, odd_shuffle,
                              Simd128BinopOp::Kind::kF64x2Add));
  });
  WasmShuffleAnalyzer analyzer(test.zone(), test.graph());
  analyzer.Run();
  EXPECT_FALSE(analyzer.ShouldReduce());
}

TEST_F(ReducerTest, TaggedLoadReplace) {
  auto test = CreateFromGraph(2, [](auto& Asm) {
    V<Object> base = Asm.GetParameter(0);
    V<WordPtr> index = __ BitcastTaggedToWordPtr(Asm.GetParameter(1));
    V<Simd128> into =
        __ Simd128Splat(__ Word32Constant(16), Simd128SplatOp::Kind::kI8x16);
    V<Object> new_lane = __ Load(base, index, LoadOp::Kind::TaggedBase(),
                                 MemoryRepresentation::Int32(),
                                 RegisterRepresentation::Word32(), 0);
    Asm.Capture(new_lane, "new_lane");
    V<Simd128> replace = __ Simd128ReplaceLane(
        into, new_lane, Simd128ReplaceLaneOp::Kind::kI32x4, 0);
    __ Return(
        __ Simd128ExtractLane(replace, Simd128ExtractLaneOp::Kind::kI16x8U, 1));
  });

  WasmShuffleAnalyzer analyzer(test.zone(), test.graph());
  analyzer.Run();
  EXPECT_FALSE(analyzer.ShouldReduce());

  test.Run<WasmShuffleReducer>();
  test.Run<DeadCodeEliminationReducer>();

  ASSERT_EQ(test.CountOp(Opcode::kLoad), 1u);
  ASSERT_EQ(test.GetCapture("new_lane").GetAs<LoadOp>()->kind,
            LoadOp::Kind::TaggedBase());
  ASSERT_EQ(test.CountOp(Opcode::kSimd128LaneMemory), 0u);
}

TEST_F(ReducerTest, TrappingLoadReplace) {
  auto test = CreateFromGraph(2, [](auto& Asm) {
    V<WordPtr> base = __ BitcastTaggedToWordPtr(Asm.GetParameter(0));
    V<WordPtr> index = __ BitcastTaggedToWordPtr(Asm.GetParameter(1));
    V<Simd128> into =
        __ Simd128Splat(__ Word32Constant(16), Simd128SplatOp::Kind::kI8x16);
    V<Word32> new_lane = __ Load(base, index, LoadOp::Kind::Trapping(),
                                 MemoryRepresentation::Int32(),
                                 RegisterRepresentation::Word32(), 4);
    V<Simd128> replace = __ Simd128ReplaceLane(
        into, new_lane, Simd128ReplaceLaneOp::Kind::kI32x4, 1);
    V<Any> extract =
        __ Simd128ExtractLane(replace, Simd128ExtractLaneOp::Kind::kI16x8S, 2);
    Asm.Capture(extract, "extract");
    __ Return(extract);
  });

  WasmShuffleAnalyzer analyzer(test.zone(), test.graph());
  analyzer.Run();
  EXPECT_TRUE(analyzer.ShouldReduce());

  test.Run<WasmShuffleReducer>();
  test.Run<DeadCodeEliminationReducer>();

  ASSERT_EQ(test.CountOp(Opcode::kLoad), 0u);
  ASSERT_EQ(test.CountOp(Opcode::kSimd128LaneMemory), 1u);
  const Simd128ExtractLaneOp* extract_op =
      test.GetCapture("extract").GetAs<Simd128ExtractLaneOp>();
  const Simd128LaneMemoryOp* lane_op =
      test.graph().Get(extract_op->input()).TryCast<Simd128LaneMemoryOp>();
  ASSERT_TRUE(lane_op);
  ASSERT_EQ(lane_op->kind, Simd128LaneMemoryOp::Kind::Trapping());
}

TEST_F(ReducerTest, AtomicTrappingLoadReplace) {
  auto test = CreateFromGraph(2, [](auto& Asm) {
    V<WordPtr> base = __ BitcastTaggedToWordPtr(Asm.GetParameter(0));
    V<WordPtr> index = __ BitcastTaggedToWordPtr(Asm.GetParameter(1));
    V<Simd128> into =
        __ Simd128Splat(__ Word32Constant(16), Simd128SplatOp::Kind::kI8x16);
    V<Word32> new_lane = __ Load(
        base, index,
        LoadOp::Kind::Trapping().Atomic(AtomicMemoryOrder::kSeqCst),
        MemoryRepresentation::Int16(), RegisterRepresentation::Word32(), 8);
    V<Simd128> replace = __ Simd128ReplaceLane(
        into, new_lane, Simd128ReplaceLaneOp::Kind::kI16x8, 1);
    V<Any> extract =
        __ Simd128ExtractLane(replace, Simd128ExtractLaneOp::Kind::kI16x8S, 2);
    Asm.Capture(extract, "extract");
    __ Return(extract);
  });

  WasmShuffleAnalyzer analyzer(test.zone(), test.graph());
  analyzer.Run();
  EXPECT_FALSE(analyzer.ShouldReduce());

  test.Run<WasmShuffleReducer>();
  test.Run<DeadCodeEliminationReducer>();

  ASSERT_EQ(test.CountOp(Opcode::kLoad), 1u);
  ASSERT_EQ(test.CountOp(Opcode::kSimd128LaneMemory), 0u);
}

TEST_F(ReducerTest, RawLoadReplace) {
  auto test = CreateFromGraph(2, [](auto& Asm) {
    V<WordPtr> base = __ BitcastTaggedToWordPtr(Asm.GetParameter(0));
    V<WordPtr> index = __ BitcastTaggedToWordPtr(Asm.GetParameter(1));
    V<Simd128> into =
        __ Simd128Splat(__ Word32Constant(16), Simd128SplatOp::Kind::kI8x16);
    V<Word32> new_lane = __ Load(base, index, LoadOp::Kind::RawAligned(),
                                 MemoryRepresentation::Int8(),
                                 RegisterRepresentation::Word32(), 1);
    V<Simd128> replace = __ Simd128ReplaceLane(
        into, new_lane, Simd128ReplaceLaneOp::Kind::kI8x16, 8);
    __ Return(
        __ Simd128ExtractLane(replace, Simd128ExtractLaneOp::Kind::kI8x16S, 9));
  });

  WasmShuffleAnalyzer analyzer(test.zone(), test.graph());
  analyzer.Run();
  EXPECT_TRUE(analyzer.ShouldReduce());

  test.Run<WasmShuffleReducer>();
  test.Run<DeadCodeEliminationReducer>();

  ASSERT_EQ(test.CountOp(Opcode::kLoad), 0u);
  ASSERT_EQ(test.CountOp(Opcode::kSimd128LaneMemory), 1u);
}

#include "src/compiler/turboshaft/undef-assembler-macros.inc"

}  // namespace v8::internal::compiler::turboshaft
