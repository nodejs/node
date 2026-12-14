// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <algorithm>
#include <sstream>
#include <string>

#include "src/compiler/linkage.h"
#include "src/compiler/turboshaft/operations.h"
#include "src/compiler/turboshaft/representations.h"
#include "test/unittests/compiler/turboshaft/reducer-test.h"
#include "testing/gmock/include/gmock/gmock.h"

namespace v8::internal::compiler::turboshaft {

#include "src/compiler/turboshaft/define-assembler-macros.inc"

namespace {

using ::testing::HasSubstr;

std::string OptionsToString(const Operation& op) {
  std::ostringstream os;
  op.PrintOptions(os);
  return os.str();
}

std::string EffectsToString(OpEffects effects) {
  std::ostringstream os;
  os << effects;
  return os.str();
}

template <typename Op>
const Operation* FindOp(const Graph& graph) {
  auto ops = graph.AllOperations();
  auto it = std::find_if(ops.begin(), ops.end(),
                         [](const Operation& op) { return op.Is<Op>(); });
  return it != ops.end() ? &(*it) : nullptr;
}

}  // namespace

class OperationsPrintingTest : public ReducerTest {};

TEST_F(OperationsPrintingTest, ConstantFloatAndNumberHexBits) {
  ConstantOp f64_op(
      ConstantOp::Kind::kFloat64,
      v8::internal::Float64::FromBits(uint64_t{0x3fbf9add3739635f}));
  EXPECT_THAT(OptionsToString(f64_op), HasSubstr("(0x3fbf9add3739635f)"));

  ConstantOp neg_zero_op(
      ConstantOp::Kind::kFloat64,
      v8::internal::Float64::FromBits(uint64_t{0x8000000000000000}));
  EXPECT_THAT(OptionsToString(neg_zero_op), HasSubstr("(0x8000000000000000)"));

  ConstantOp f32_op(ConstantOp::Kind::kFloat32,
                    v8::internal::Float32::FromBits(uint32_t{0x3dfcd6ea}));
  EXPECT_THAT(OptionsToString(f32_op), HasSubstr("(0x3dfcd6ea)"));

  ConstantOp num_op(
      ConstantOp::Kind::kNumber,
      v8::internal::Float64::FromBits(uint64_t{0x3fbf9add3739635f}));
  EXPECT_THAT(OptionsToString(num_op), HasSubstr("(0x3fbf9add3739635f)"));
}

TEST_F(OperationsPrintingTest, OpEffectsRequiredWhenUnused) {
  std::string pure = EffectsToString(OpEffects());
  std::string req = EffectsToString(OpEffects().RequiredWhenUnused());
  ASSERT_FALSE(pure.empty());
  ASSERT_FALSE(req.empty());
  EXPECT_EQ(pure.back(), '_');
  EXPECT_EQ(req.back(), 'r');
}

TEST_F(OperationsPrintingTest, LoadStoreAtomicAndCallOptions) {
  const RegisterRepresentation param_reps[] = {
      RegisterRepresentation::WordPtr(), RegisterRepresentation::Word32()};
  auto test = CreateFromGraph(base::VectorOf(param_reps), [&](auto& Asm) {
    V<WordPtr> base = Asm.template GetParameter<WordPtr>(0);
    V<Word32> val = Asm.template GetParameter<Word32>(1);
    __ Load(
        base,
        LoadOp::Kind::RawAligned().NotLoadEliminable().Immutable().SharedBase(),
        MemoryRepresentation::Int32());
    __ Store(base, val, StoreOp::Kind::RawAligned().NotLoadEliminable(),
             MemoryRepresentation::Int32(), WriteBarrierKind::kNoWriteBarrier);
    __ AtomicRMW(base, base, val, AtomicRMWOp::BinOp::kAdd,
                 RegisterRepresentation::Word32(),
                 MemoryRepresentation::Uint32(), MemoryAccessKind::kTrapping,
                 RegisterRepresentation::WordPtr());
    __ AtomicWord32Pair(base, OpIndex::Invalid(), val, val, OpIndex::Invalid(),
                        OpIndex::Invalid(), AtomicWord32PairOp::Kind::kStore,
                        16);

    MachineSignature::Builder sig_builder(zone(), 0, 0);
    CallDescriptor* call_desc =
        Linkage::GetSimplifiedCDescriptor(zone(), sig_builder.Get());
    const TSCallDescriptor* ts_desc = TSCallDescriptor::Create(
        call_desc, CanThrow{true}, LazyDeoptOnThrow{true}, zone());
    __ Call(base, {}, ts_desc);
    __ Return(val);
  });

  const Operation* load_op = FindOp<LoadOp>(test.graph());
  ASSERT_NE(load_op, nullptr);
  std::string load_opts = OptionsToString(*load_op);
  EXPECT_THAT(load_opts, HasSubstr("not load eliminable"));
  EXPECT_THAT(load_opts, HasSubstr("immutable"));
  EXPECT_THAT(load_opts, HasSubstr("shared_base"));

  const Operation* store_op = FindOp<StoreOp>(test.graph());
  ASSERT_NE(store_op, nullptr);
  EXPECT_THAT(OptionsToString(*store_op), HasSubstr("not load eliminable"));

  const Operation* rmw_op = FindOp<AtomicRMWOp>(test.graph());
  ASSERT_NE(rmw_op, nullptr);
  EXPECT_THAT(OptionsToString(*rmw_op), HasSubstr("access_kind: kTrapping"));

  const Operation* pair_op = FindOp<AtomicWord32PairOp>(test.graph());
  ASSERT_NE(pair_op, nullptr);
  EXPECT_THAT(OptionsToString(*pair_op), HasSubstr("offset: 16"));

  const Operation* call_op = FindOp<CallOp>(test.graph());
  ASSERT_NE(call_op, nullptr);
  std::string call_opts = OptionsToString(*call_op);
  EXPECT_THAT(call_opts, HasSubstr("can throw"));
  EXPECT_THAT(call_opts, HasSubstr("lazy deopt on throw"));
}

#include "src/compiler/turboshaft/undef-assembler-macros.inc"

}  // namespace v8::internal::compiler::turboshaft
