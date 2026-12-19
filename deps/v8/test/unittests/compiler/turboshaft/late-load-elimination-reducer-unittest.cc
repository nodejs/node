// Copyright 2024 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/compiler/turboshaft/late-load-elimination-reducer.h"

#include <cstddef>

#if V8_ENABLE_WEBASSEMBLY
#include "src/compiler/turboshaft/wasm-load-elimination-reducer.h"
#include "src/wasm/wasm-objects.h"
#endif

#include "src/codegen/interface-descriptors.h"
#include "src/compiler/access-builder.h"
#include "src/compiler/globals.h"
#include "src/compiler/linkage.h"
#include "src/compiler/operator.h"
#include "src/compiler/turboshaft/assembler.h"
#include "src/compiler/turboshaft/builtin-call-descriptors.h"
#include "src/compiler/turboshaft/copying-phase.h"
#include "src/compiler/turboshaft/dead-code-elimination-reducer.h"
#include "src/compiler/turboshaft/index.h"
#include "src/compiler/turboshaft/machine-optimization-reducer.h"
#include "src/compiler/turboshaft/operations.h"
#include "src/compiler/turboshaft/opmasks.h"
#include "src/compiler/turboshaft/phase.h"
#include "src/compiler/turboshaft/representations.h"
#include "src/compiler/turboshaft/required-optimization-reducer.h"
#include "src/compiler/turboshaft/runtime-call-descriptors.h"
#include "src/compiler/turboshaft/value-numbering-reducer.h"
#include "src/compiler/turboshaft/variable-reducer.h"
#include "src/flags/flags.h"
#include "src/objects/code.h"
#include "src/objects/heap-object.h"
#include "src/objects/string.h"
#include "test/common/flag-utils.h"
#include "test/unittests/compiler/js-heap-broker-base.h"
#include "test/unittests/compiler/turboshaft/reducer-test.h"

namespace v8::internal::compiler::turboshaft {

#include "src/compiler/turboshaft/define-assembler-macros.inc"

#ifdef DEBUG
#define LATE_LOAD_ELIM_VERIFY v8_flags.turboshaft_verify_load_elimination
#else
#define LATE_LOAD_ELIM_VERIFY false
#endif

// Use like this:
// V<...> C(my_var) = ...
#define C(value) value = Asm.CaptureHelperForMacro(#value)

class LateLoadEliminationReducerTest : public ReducerTest {
 public:
  LateLoadEliminationReducerTest()
      : ReducerTest(),
        flag_load_elimination_(&v8_flags.turboshaft_load_elimination, true) {}

  void StoreToObject(
      TestInstance& Asm, V<HeapObject> object, V<WordPtr> offset, V<Any> value,
      MemoryRepresentation memory_rep,
      WriteBarrierKind write_barrier_kind = WriteBarrierKind::kNoWriteBarrier,
      bool initializing_transitioning = false) {
    __ Store(object, offset, value, StoreOp::Kind::TaggedBase(), memory_rep,
             write_barrier_kind, kHeapObjectTag, initializing_transitioning);
  }

  template <typename T = Any>
  V<T> LoadFromObject(TestInstance& Asm, V<HeapObject> object,
                      V<WordPtr> offset, MemoryRepresentation memory_rep) {
    return __ Load(object, offset, LoadOp::Kind::TaggedBase(), memory_rep,
                   kHeapObjectTag);
  }

  template <typename T>
  TestInstance CreateSimpleStoreLoadTest(MemoryRepresentation store_rep,
                                         MemoryRepresentation load_rep) {
    std::initializer_list<RegisterRepresentation> parameter_types{
        RegisterRepresentation::Tagged(), v_traits<T>::rep};
    return CreateFromGraph(base::VectorOf(parameter_types), [&](auto& Asm) {
      V<HeapObject> object = V<HeapObject>::Cast(Asm.GetParameter(0));
      V<WordPtr> offset = __ WordPtrConstant(5);
      V<T> C(value) = Asm.template GetParameter<T>(1);

      StoreToObject(Asm, object, offset, value, store_rep);
      V<Word32> C(load) = LoadFromObject<Word32>(Asm, object, offset, load_rep);

      __ Return(load);
    });
  }

 private:
  const FlagScope<bool> flag_load_elimination_;
};

TEST_F(LateLoadEliminationReducerTest, Store_Int32_Load_Int32) {
  auto test = CreateSimpleStoreLoadTest<Word32>(MemoryRepresentation::Int32(),
                                                MemoryRepresentation::Int32());

  test.Run<LateLoadEliminationReducer>();

  const ReturnOp* ret = test.graph()
                            .Get(test.graph().LastOperation())
                            .template TryCast<ReturnOp>();
  ASSERT_NE(nullptr, ret);
  ASSERT_EQ(1U, ret->return_values().size());
  OpIndex ret_val = ret->return_values()[0];

  ASSERT_TRUE(test.GetCapture("value").Is(ret_val));
  ASSERT_TRUE(test.GetCapture("load").IsEmpty());
}

TEST_F(LateLoadEliminationReducerTest, Store_Int64_Load_Int64) {
  auto test = CreateSimpleStoreLoadTest<Word64>(MemoryRepresentation::Int64(),
                                                MemoryRepresentation::Int64());

  test.Run<LateLoadEliminationReducer>();

  const ReturnOp* ret = test.graph()
                            .Get(test.graph().LastOperation())
                            .template TryCast<ReturnOp>();
  ASSERT_NE(nullptr, ret);
  ASSERT_EQ(1U, ret->return_values().size());
  OpIndex ret_val = ret->return_values()[0];

  ASSERT_TRUE(test.GetCapture("value").Is(ret_val));
  ASSERT_TRUE(test.GetCapture("load").IsEmpty());
}

// TODO(nicohartmann): This needs to be supported by LLE.
#if 0
TEST_F(LateLoadEliminationReducerTest, Store_Int64_Load_Int32) {
  auto test = CreateSimpleStoreLoadTest<Word64>(MemoryRepresentation::Int64(),
                                                MemoryRepresentation::Int32());

  test.Run<LateLoadEliminationReducer>();

  const ReturnOp* ret = test.graph()
                            .Get(test.graph().LastOperation())
                            .template TryCast<ReturnOp>();
  ASSERT_NE(nullptr, ret);
  ASSERT_EQ(1U, ret->return_values().size());

  const Operation& ret_val_op = test.graph().Get(ret->return_values()[0]);
  ASSERT_TRUE(ret_val_op.Is<Opmask::kTruncateWord64ToWord32>());

  ASSERT_TRUE(test.GetCapture("value").Is(ret_val_op.input(0)));
  ASSERT_TRUE(test.GetCapture("load").IsEmpty());
}

TEST_F(LateLoadEliminationReducerTest, Store_Int16_Load_Int16) {
  auto test = CreateSimpleStoreLoadTest<Word32>(MemoryRepresentation::Int16(),
                                                MemoryRepresentation::Int16());

  test.Run<LateLoadEliminationReducer>();

  const ReturnOp* ret = test.graph()
                            .Get(test.graph().LastOperation())
                            .template TryCast<ReturnOp>();
  ASSERT_NE(nullptr, ret);
  ASSERT_EQ(1U, ret->return_values().size());

  const Operation& ret_val_op = test.graph().Get(ret->return_values()[0]);
  ASSERT_TRUE(ret_val_op.Is<Opmask::kWord32ShiftRightArithmetic>());

  ASSERT_TRUE(test.GetCapture("value").Is(ret_val_op.input(0)));
  ASSERT_TRUE(test.GetCapture("load").IsEmpty());
}

TEST_F(LateLoadEliminationReducerTest, Store_Int16_Load_Uint8) {
  auto test = CreateSimpleStoreLoadTest<Word32>(MemoryRepresentation::Int16(),
                                                MemoryRepresentation::Uint8());

  test.Run<LateLoadEliminationReducer>();

  const ReturnOp* ret = test.graph()
                            .Get(test.graph().LastOperation())
                            .template TryCast<ReturnOp>();
  ASSERT_NE(nullptr, ret);
  ASSERT_EQ(1U, ret->return_values().size());

  const Operation& ret_val_op = test.graph().Get(ret->return_values()[0]);
  ASSERT_TRUE(ret_val_op.Is<Opmask::kWord32BitwiseAnd>());

  ASSERT_TRUE(test.GetCapture("value").Is(ret_val_op.input(0)));
  ASSERT_TRUE(test.GetCapture("load").IsEmpty());
}
#endif

/* TruncateInt64ToInt32(
 *     BitcastTaggedToWordPtrForTagAndSmiBits(
 *         Load[Tagged]))
 * => Load[Int32]
 */
TEST_F(LateLoadEliminationReducerTest, Int32TruncatedLoad_Foldable) {
  auto test = CreateFromGraph(2, [](auto& Asm) {
    V<Object> C(load) = __ Load(
        Asm.GetParameter(0), {}, LoadOp::Kind::TaggedBase(),
        MemoryRepresentation::AnyTagged(), RegisterRepresentation::Tagged(), 0);
    V<WordPtr> temp = __ BitcastTaggedToWordPtrForTagAndSmiBits(load);
    V<Word32> C(truncate) = __ TruncateWordPtrToWord32(temp);
    V<Object> C(result) =
        __ Conditional(truncate, Asm.GetParameter(0), Asm.GetParameter(1));
    __ Return(result);
  });

  test.Run<LateLoadEliminationReducer>();

#ifdef V8_COMPRESS_POINTERS

  // Load should have been replaced by an int32 load.
  const LoadOp* load = test.GetCapturedAs<LoadOp>("load");
  ASSERT_NE(load, nullptr);
  ASSERT_EQ(load->loaded_rep, MemoryRepresentation::Int32());
  ASSERT_EQ(load->result_rep, RegisterRepresentation::Word32());

  // The truncation chain should have been eliminated.
  ASSERT_TRUE(test.GetCapture("truncate").IsEmpty());

  // The select uses the load as condition directly.
  const SelectOp* result = test.GetCapturedAs<SelectOp>("result");
  ASSERT_NE(result, nullptr);
  ASSERT_EQ(&test.graph().Get(result->cond()), load);

#endif
}

/* TruncateInt64ToInt32(
 *     BitcastTaggedToWordPtrForTagAndSmiBits(
 *         Load[Tagged]))
 * cannot be optimized because Load[Tagged] has another non-truncating use.
 */
TEST_F(LateLoadEliminationReducerTest,
       Int32TruncatedLoad_NonFoldable_AdditionalUse) {
  auto test = CreateFromGraph(1, [](auto& Asm) {
    V<Object> C(load) = __ Load(
        Asm.GetParameter(0), {}, LoadOp::Kind::TaggedBase(),
        MemoryRepresentation::AnyTagged(), RegisterRepresentation::Tagged(), 0);
    V<WordPtr> temp = __ BitcastTaggedToWordPtrForTagAndSmiBits(load);
    V<Word32> C(truncate) = __ TruncateWordPtrToWord32(temp);
    __ Return(__ Conditional(truncate, Asm.GetParameter(0), load));
  });

  test.Run<LateLoadEliminationReducer>();

#ifdef V8_COMPRESS_POINTERS

  // Load should still be tagged.
  const LoadOp* load = test.GetCapturedAs<LoadOp>("load");
  ASSERT_NE(load, nullptr);
  ASSERT_EQ(load->loaded_rep, MemoryRepresentation::AnyTagged());
  ASSERT_EQ(load->result_rep, RegisterRepresentation::Tagged());

  // The truncation chain should still be present.
  ASSERT_FALSE(test.GetCapture("truncate").IsEmpty());

#endif
}

/* TruncateInt64ToInt32(
 *     BitcastTaggedToWordPtrForTagAndSmiBits(
 *         Load[Tagged]))
 * cannot be optimized because there is another non-truncated Load that is
 * elminated by LateLoadElimination that adds additional uses.
 */
TEST_F(LateLoadEliminationReducerTest,
       Int32TruncatedLoad_NonFoldable_ReplacingOtherLoad) {
  auto test = CreateFromGraph(1, [](auto& Asm) {
    V<Object> C(load) = __ Load(
        Asm.GetParameter(0), {}, LoadOp::Kind::TaggedBase(),
        MemoryRepresentation::AnyTagged(), RegisterRepresentation::Tagged(), 0);
    V<WordPtr> temp = __ BitcastTaggedToWordPtrForTagAndSmiBits(load);
    V<Word32> C(truncate) = __ TruncateWordPtrToWord32(temp);
    V<Object> C(other_load) = __ Load(
        Asm.GetParameter(0), {}, LoadOp::Kind::TaggedBase(),
        MemoryRepresentation::AnyTagged(), RegisterRepresentation::Tagged(), 0);
    V<Object> C(result) =
        __ Conditional(truncate, Asm.GetParameter(0), other_load);
    __ Return(result);
  });

  test.Run<LateLoadEliminationReducer>();

#ifdef V8_COMPRESS_POINTERS

  // Load should still be tagged.
  const LoadOp* load = test.GetCapturedAs<LoadOp>("load");
  ASSERT_NE(load, nullptr);
  ASSERT_EQ(load->loaded_rep, MemoryRepresentation::AnyTagged());
  ASSERT_EQ(load->result_rep, RegisterRepresentation::Tagged());

  // The truncation chain should still be present.
  ASSERT_FALSE(test.GetCapture("truncate").IsEmpty());

  // The other load has been eliminated.
  if (!LATE_LOAD_ELIM_VERIFY) {
    ASSERT_TRUE(test.GetCapture("other_load").IsEmpty());
  }

  // The select's input is the first load.
  const SelectOp* result = test.GetCapturedAs<SelectOp>("result");
  ASSERT_NE(result, nullptr);
  ASSERT_EQ(&test.graph().Get(result->vfalse()), load);

#endif
}

/* TruncateInt64ToInt32(
 *     BitcastTaggedToWordPtrForTagAndSmiBits(
 *         Load[Tagged]))
 * => Load[Int32]
 * because the other load that is eliminated by LateLoadElimination is also a
 * truncating load.
 */
TEST_F(LateLoadEliminationReducerTest,
       Int32TruncatedLoad_Foldable_ReplacingOtherLoad) {
  auto test = CreateFromGraph(1, [](auto& Asm) {
    V<Object> C(load) = __ Load(
        Asm.GetParameter(0), {}, LoadOp::Kind::TaggedBase(),
        MemoryRepresentation::AnyTagged(), RegisterRepresentation::Tagged(), 0);
    V<WordPtr> temp = __ BitcastTaggedToWordPtrForTagAndSmiBits(load);
    V<Word32> C(truncate) = __ TruncateWordPtrToWord32(temp);
    V<Object> C(other_load) = __ Load(
        Asm.GetParameter(0), {}, LoadOp::Kind::TaggedBase(),
        MemoryRepresentation::AnyTagged(), RegisterRepresentation::Tagged(), 0);
    V<WordPtr> other_temp =
        __ BitcastTaggedToWordPtrForTagAndSmiBits(other_load);
    V<Word32> C(other_truncate) = __ TruncateWordPtrToWord32(other_temp);
    V<Word32> C(result) =
        __ Conditional(truncate, __ Word32Constant(42), other_truncate);
    __ Return(__ TagSmi(result));
  });

  test.Run<LateLoadEliminationReducer>();

#ifdef V8_COMPRESS_POINTERS
  // Load should have been replaced by an int32 load.
  const LoadOp* load = test.GetCapturedAs<LoadOp>("load");
  ASSERT_NE(load, nullptr);
  ASSERT_EQ(load->loaded_rep, MemoryRepresentation::Int32());
  ASSERT_EQ(load->result_rep, RegisterRepresentation::Word32());

  // Both truncation chains should have been eliminated.
  ASSERT_TRUE(test.GetCapture("truncate").IsEmpty());
  ASSERT_TRUE(test.GetCapture("other_truncate").IsEmpty());

  // The other load should have been eliminated.
  if (!LATE_LOAD_ELIM_VERIFY) {
    ASSERT_TRUE(test.GetCapture("other_load").IsEmpty());
  }

  // The select uses the load as condition and the second input directly.
  const SelectOp* result = test.GetCapturedAs<SelectOp>("result");
  ASSERT_NE(result, nullptr);
  ASSERT_EQ(&test.graph().Get(result->cond()), load);
  ASSERT_EQ(&test.graph().Get(result->vfalse()), load);

#endif
}

/* TruncateInt64ToInt32(
 *     BitcastTaggedToWordPtrForTagAndSmiBits(
 *         Load[Tagged]))
 * cannot be optimized because this load is replaced by another load that has
 * non-truncated uses.
 */
TEST_F(LateLoadEliminationReducerTest,
       Int32TruncatedLoad_NonFoldable_ReplacedByOtherLoad) {
  auto test = CreateFromGraph(1, [](auto& Asm) {
    V<Object> C(other_load) = __ Load(
        Asm.GetParameter(0), {}, LoadOp::Kind::TaggedBase(),
        MemoryRepresentation::AnyTagged(), RegisterRepresentation::Tagged(), 0);
    V<Object> C(load) = __ Load(
        Asm.GetParameter(0), {}, LoadOp::Kind::TaggedBase(),
        MemoryRepresentation::AnyTagged(), RegisterRepresentation::Tagged(), 0);
    V<WordPtr> temp = __ BitcastTaggedToWordPtrForTagAndSmiBits(load);
    V<Word32> C(truncate) = __ TruncateWordPtrToWord32(temp);
    V<Object> C(result) =
        __ Conditional(truncate, Asm.GetParameter(0), other_load);
    __ Return(result);
  });

  test.Run<LateLoadEliminationReducer>();

#ifdef V8_COMPRESS_POINTERS

  // The other load should still be tagged.
  const LoadOp* other_load = test.GetCapturedAs<LoadOp>("other_load");
  ASSERT_NE(other_load, nullptr);
  ASSERT_EQ(other_load->loaded_rep, MemoryRepresentation::AnyTagged());
  ASSERT_EQ(other_load->result_rep, RegisterRepresentation::Tagged());

  // The truncation chain should still be present.
  const ChangeOp* truncate = test.GetCapturedAs<ChangeOp>("truncate");
  ASSERT_NE(truncate, nullptr);
  // ... but the input is now the other load.
  const TaggedBitcastOp& bitcast =
      test.graph().Get(truncate->input()).Cast<TaggedBitcastOp>();
  ASSERT_EQ(other_load, &test.graph().Get(bitcast.input()));

  // The load has been eliminated.
  if (!LATE_LOAD_ELIM_VERIFY) {
    ASSERT_TRUE(test.GetCapture("load").IsEmpty());
  }

  // The select's input is unchanged.
  const SelectOp* result = test.GetCapturedAs<SelectOp>("result");
  ASSERT_NE(result, nullptr);
  ASSERT_EQ(&test.graph().Get(result->cond()), truncate);
  ASSERT_EQ(&test.graph().Get(result->vfalse()), other_load);

#endif
}

/* TruncateInt64ToInt32(
 *     BitcastTaggedToWordPtrForTagAndSmiBits(
 *         Load[Tagged]))
 * => Load[Int32]
 * because the other load that is replacing the load is also a truncating load.
 */
TEST_F(LateLoadEliminationReducerTest,
       Int32TruncatedLoad_Foldable_ReplacedByOtherLoad) {
  auto test = CreateFromGraph(1, [](auto& Asm) {
    V<Object> C(other_load) = __ Load(
        Asm.GetParameter(0), {}, LoadOp::Kind::TaggedBase(),
        MemoryRepresentation::AnyTagged(), RegisterRepresentation::Tagged(), 0);
    V<Object> C(load) = __ Load(
        Asm.GetParameter(0), {}, LoadOp::Kind::TaggedBase(),
        MemoryRepresentation::AnyTagged(), RegisterRepresentation::Tagged(), 0);
    V<WordPtr> temp = __ BitcastTaggedToWordPtrForTagAndSmiBits(load);
    V<Word32> C(truncate) = __ TruncateWordPtrToWord32(temp);
    V<WordPtr> other_temp =
        __ BitcastTaggedToWordPtrForTagAndSmiBits(other_load);
    V<Word32> C(other_truncate) = __ TruncateWordPtrToWord32(other_temp);
    V<Word32> C(result) =
        __ Conditional(truncate, __ Word32Constant(42), other_truncate);
    __ Return(__ TagSmi(result));
  });

  test.Run<LateLoadEliminationReducer>();

#if V8_COMPRESS_POINTERS

  // The other load should be replaced by an int32 load.
  const LoadOp* other_load = test.GetCapturedAs<LoadOp>("other_load");
  ASSERT_NE(other_load, nullptr);
  ASSERT_EQ(other_load->loaded_rep, MemoryRepresentation::Int32());
  ASSERT_EQ(other_load->result_rep, RegisterRepresentation::Word32());

  // The truncation chains should be eliminated.
  ASSERT_TRUE(test.GetCapture("truncate").IsEmpty());
  ASSERT_TRUE(test.GetCapture("other_truncate").IsEmpty());

  // The load has been eliminated.
  if (!LATE_LOAD_ELIM_VERIFY) {
    ASSERT_TRUE(test.GetCapture("load").IsEmpty());
  }

  // The select uses the other load as condition and the second input directly.
  const SelectOp* result = test.GetCapturedAs<SelectOp>("result");
  ASSERT_NE(result, nullptr);
  ASSERT_EQ(&test.graph().Get(result->cond()), other_load);
  ASSERT_EQ(&test.graph().Get(result->vfalse()), other_load);

#endif
}

/* TruncateInt64ToInt32(
 *     BitcastTaggedToWordPtrForTagAndSmiBits(
 *         Load[Tagged]))
 * cannot be optimized because the BitcastTaggedToWordPtrForTagAndSmiBits has an
 * additional (potentially non-truncating) use.
 */
TEST_F(LateLoadEliminationReducerTest,
       Int32TruncatedLoad_NonFoldable_AdditionalBitcastUse) {
  auto test = CreateFromGraph(1, [](auto& Asm) {
    V<Object> C(load) = __ Load(
        Asm.GetParameter(0), {}, LoadOp::Kind::TaggedBase(),
        MemoryRepresentation::AnyTagged(), RegisterRepresentation::Tagged(), 0);
    V<WordPtr> temp = __ BitcastTaggedToWordPtrForTagAndSmiBits(load);
    V<Word32> C(truncate) = __ TruncateWordPtrToWord32(temp);
    V<WordPtr> C(result) = __ Conditional(
        truncate, __ BitcastTaggedToWordPtr(Asm.GetParameter(0)), temp);
    __ Return(__ BitcastWordPtrToSmi(result));
  });

  test.Run<LateLoadEliminationReducer>();

#ifdef V8_COMPRESS_POINTERS

  // The load should still be tagged.
  const LoadOp* other_load = test.GetCapturedAs<LoadOp>("load");
  ASSERT_NE(other_load, nullptr);
  ASSERT_EQ(other_load->loaded_rep, MemoryRepresentation::AnyTagged());
  ASSERT_EQ(other_load->result_rep, RegisterRepresentation::Tagged());

  // The truncation chain should still be present.
  const ChangeOp* truncate = test.GetCapturedAs<ChangeOp>("truncate");
  ASSERT_NE(truncate, nullptr);

  // The select's input is unchanged.
  const SelectOp* result = test.GetCapturedAs<SelectOp>("result");
  ASSERT_NE(result, nullptr);
  ASSERT_EQ(&test.graph().Get(result->cond()), truncate);

#endif
}

TEST_F(LateLoadEliminationReducerTest,
       IndexedStore_Invalidates_Offset_On_Other_Object) {
  auto test = CreateFromGraph(
      base::VectorOf({RegisterRepresentation::Tagged(),
                      RegisterRepresentation::Tagged(),
                      RegisterRepresentation::WordPtr()}),
      [](auto& Asm) {
        V<HeapObject> obj1 = V<HeapObject>::Cast(Asm.GetParameter(0));
        V<HeapObject> obj2 = V<HeapObject>::Cast(Asm.GetParameter(1));
        V<WordPtr> index = Asm.template GetParameter<WordPtr>(2);

        // Initial load from obj2 at offset 8.
        constexpr int kOffset = 8;
        constexpr MemoryRepresentation kRep = MemoryRepresentation::Int32();
        V<Word32> C(load0) = __ Load(obj2, {}, LoadOp::Kind::TaggedBase(), kRep,
                                     RegisterRepresentation::Word32(), kOffset);

        // Indexed store to obj1 (which may alias obj2).
        __ Store(obj1, index, __ Word32Constant(42),
                 StoreOp::Kind::TaggedBase(), kRep,
                 WriteBarrierKind::kNoWriteBarrier, /* offset= */ 0,
                 kRep.SizeInBytesLog2());

        // Second load from obj2 at offset 8.
        V<Word32> C(load1) = __ Load(obj2, {}, LoadOp::Kind::TaggedBase(), kRep,
                                     RegisterRepresentation::Word32(), kOffset);

        __ Return(__ Word32Constant(0), base::VectorOf({load0, load1}));
      });

  test.Run<LateLoadEliminationReducer>();

  // load1 MUST NOT be eliminated because obj1 may alias obj2 at runtime!
  const LoadOp* load1 = test.GetCapturedAs<LoadOp>("load1");
  ASSERT_NE(load1, nullptr);
}

TEST_F(LateLoadEliminationReducerTest,
       FindOrderedHashEntry_Invalidates_String_First_Load) {
  {
    auto effects_test = CreateFromGraph(2, [](auto& Asm) {
      V<Object> table = Asm.GetParameter(0);
      V<Smi> key = V<Smi>::Cast(Asm.GetParameter(1));
      V<Smi> C(map_op) = __ FindOrderedHashMapEntry(table, key);
      V<Smi> C(set_op) = __ FindOrderedHashSetEntry(table, key);
      V<WordPtr> C(int32_op) =
          __ FindOrderedHashMapEntryForInt32Key(table, __ Word32Constant(0));
      __ Return(__ Word32Constant(0),
                base::VectorOf<OpIndex>({map_op, set_op, int32_op}));
    });
    const Operation* map_op = effects_test.GetCapture("map_op").Get();
    EXPECT_TRUE(map_op->Effects().can_write());
    EXPECT_TRUE(map_op->Effects().can_allocate);
    EXPECT_FALSE(map_op->IsRequiredWhenUnused());

    const Operation* set_op = effects_test.GetCapture("set_op").Get();
    EXPECT_TRUE(set_op->Effects().can_write());
    EXPECT_TRUE(set_op->Effects().can_allocate);
    EXPECT_FALSE(set_op->IsRequiredWhenUnused());

    const Operation* int32_op = effects_test.GetCapture("int32_op").Get();
    EXPECT_FALSE(int32_op->Effects().can_write());
    EXPECT_FALSE(int32_op->Effects().can_allocate);
    EXPECT_TRUE(int32_op->Effects().produces.load_heap_memory);
  }

  EXPECT_EQ(AccessBuilder::ForConsStringFirst().offset,
            AccessBuilder::ForThinStringActual().offset);

  auto test = CreateFromGraph(3, [](auto& Asm) {
    V<Object> table = Asm.GetParameter(0);
    V<String> first0 = V<String>::Cast(Asm.GetParameter(1));
    V<String> first1 = V<String>::Cast(Asm.GetParameter(2));

    auto escaped_alloc = __ template Allocate<ConsString>(
        sizeof(ConsString), AllocationType::kYoung,
        AllocationAlignment::kTaggedAligned);
    __ InitializeField(escaped_alloc, AccessBuilder::ForConsStringFirst(),
                       first0);
    V<ConsString> escaped_str =
        __ FinishInitialization(std::move(escaped_alloc));

    auto local_alloc = __ template Allocate<ConsString>(
        sizeof(ConsString), AllocationType::kYoung,
        AllocationAlignment::kTaggedAligned);
    __ InitializeField(local_alloc, AccessBuilder::ForConsStringFirst(),
                       first1);
    V<ConsString> local_str = __ FinishInitialization(std::move(local_alloc));

    V<Smi> entry = __ template CallBuiltin<builtin::FindOrderedHashMapEntry>(
        Asm.context(), {.table = table, .key = escaped_str});

    // String::MakeThin overwrites ConsString::first_ with ThinString::actual_.
    V<String> C(escaped_load) = __ template LoadField<String>(
        escaped_str, AccessBuilder::ForThinStringActual());
    V<String> C(local_load) = __ template LoadField<String>(
        local_str, AccessBuilder::ForConsStringFirst());

    __ Return(__ Word32Constant(0),
              base::VectorOf<OpIndex>({entry, escaped_load, local_load}));
  });

  test.Run<LateLoadEliminationReducer>();

  // The load from the escaped ConsString must NOT be replaced with `first0`.
  const LoadOp* escaped_load = test.GetCapturedAs<LoadOp>("escaped_load");
  ASSERT_NE(escaped_load, nullptr);

  // Non-escaping allocations remain eligible for load elimination.
  if (!LATE_LOAD_ELIM_VERIFY) {
    ASSERT_TRUE(test.GetCapture("local_load").IsEmpty());
  }

  {
    TestInstance dce_test = CreateFromGraph(
        base::VectorOf({RegisterRepresentation::Tagged(),
                        RegisterRepresentation::Tagged(),
                        RegisterRepresentation::Word32()}),
        [](TestInstance& Asm) {
          V<Object> table = Asm.GetParameter<Object>(0);
          V<Smi> key = Asm.GetParameter<Smi>(1);
          V<Word32> cond = Asm.GetParameter<Word32>(2);
          IF (cond) {
            V<Smi> C(unused_map_op) = __ FindOrderedHashMapEntry(table, key);
            V<Smi> C(unused_set_op) = __ FindOrderedHashSetEntry(table, key);
            V<Smi> C(unused_builtin_call) =
                __ CallBuiltin<builtin::FindOrderedHashMapEntry>(
                    Asm.context(), {.table = table, .key = key});
            USE(unused_map_op);
            USE(unused_set_op);
            USE(unused_builtin_call);
          }
          __ Return(__ Word32Constant(0));
        });

    dce_test.Run<DeadCodeEliminationReducer>();

    // Unused ordered hash lookups have no observable side effects and are
    // eliminatable.
    EXPECT_TRUE(dce_test.GetCapture("unused_map_op").IsEmpty());
    EXPECT_TRUE(dce_test.GetCapture("unused_set_op").IsEmpty());
    EXPECT_TRUE(dce_test.GetCapture("unused_builtin_call").IsEmpty());
    EXPECT_LE(dce_test.graph().block_count(), 2u);
  }
}

TEST_F(LateLoadEliminationReducerTest,
       CatchBlockBeginPreservesNonStringMapsAndLoads) {
  JSHeapBrokerTestBase broker_base(isolate(), zone());
  MapRef map1 = MakeRef(
      broker_base.broker(),
      broker_base.CanonicalHandle(isolate()->factory()->heap_number_map()));
  MapRef map2 = MakeRef(
      broker_base.broker(),
      broker_base.CanonicalHandle(isolate()->factory()->fixed_array_map()));
  ZoneRefSet<Map> maps1(map1);
  ZoneRefSet<Map> maps2(map2);

  auto test = CreateFromGraph(4, [&](auto& Asm) {
    V<HeapObject> o1 = V<HeapObject>::Cast(Asm.GetParameter(0));
    V<HeapObject> o2 = V<HeapObject>::Cast(Asm.GetParameter(1));
    V<String> s1 = V<String>::Cast(Asm.GetParameter(2));
    V<String> s2 = V<String>::Cast(Asm.GetParameter(3));
    constexpr int kFieldOffset = 12;

    __ AssumeMap(o1, maps1);
    V<Any> load0 = __ Load(o1, LoadOp::Kind::TaggedBase(),
                           MemoryRepresentation::AnyTagged(), kFieldOffset);

    Block* catch_block = __ NewBlock();
    V<String> concat;
    {
      CatchScopeImpl<assembler_t> scope(Asm.Asm(), catch_block);
      concat = __ template CallBuiltin<builtin::StringAdd_NoMapCheck>(
          Asm.context(), {.left = s1, .right = s2});
    }
    __ Return(concat);

    if (__ Bind(catch_block)) {
      __ CatchBlockBegin();
      V<Any> C(load1) =
          __ Load(o1, LoadOp::Kind::TaggedBase(),
                  MemoryRepresentation::AnyTagged(), kFieldOffset);
      __ AssumeMap(o2, maps2);
      __ Store(o2, __ SmiConstant(Smi::FromInt(42)),
               StoreOp::Kind::TaggedBase(), MemoryRepresentation::AnyTagged(),
               WriteBarrierKind::kNoWriteBarrier, kFieldOffset);
      V<Any> C(load2) =
          __ Load(o1, LoadOp::Kind::TaggedBase(),
                  MemoryRepresentation::AnyTagged(), kFieldOffset);
      __ Return(__ Word32Constant(0), base::VectorOf({load0, load1, load2}));
    }
  });

  test.Run<LateLoadEliminationReducer>();

  if (!LATE_LOAD_ELIM_VERIFY) {
    ASSERT_TRUE(test.GetCapture("load1").IsEmpty());
    ASSERT_TRUE(test.GetCapture("load2").IsEmpty());
  }
}

TEST_F(LateLoadEliminationReducerTest, CatchBlockBeginInvalidatesStringMaps) {
  JSHeapBrokerTestBase broker_base(isolate(), zone());
  MapRef str_map =
      MakeRef(broker_base.broker(),
              broker_base.CanonicalHandle(
                  isolate()->factory()->seq_one_byte_string_map()));
  MapRef other_map = MakeRef(
      broker_base.broker(),
      broker_base.CanonicalHandle(isolate()->factory()->fixed_array_map()));
  ZoneRefSet<Map> str_maps(str_map);
  ZoneRefSet<Map> other_maps(other_map);

  const TSCallDescriptor* throw_desc = TSCallDescriptor::Create(
      Linkage::GetStubCallDescriptor(zone(), VoidDescriptor{}, 0,
                                     CallDescriptor::kNoFlags,
                                     Operator::kNoWrite),
      CanThrow{true}, LazyDeoptOnThrow{false}, zone());
  auto test = CreateFromGraph(3, [&](auto& Asm) {
    V<HeapObject> o1 = V<HeapObject>::Cast(Asm.GetParameter(0));
    V<HeapObject> o2 = V<HeapObject>::Cast(Asm.GetParameter(1));
    V<Code> callee = V<Code>::Cast(Asm.GetParameter(2));
    constexpr int kFieldOffset = 12;

    __ AssumeMap(o1, str_maps);
    V<Map> map0 = __ Load(o1, LoadOp::Kind::TaggedBase(),
                          MemoryRepresentation::TaggedPointer(),
                          offsetof(HeapObject, map_));
    V<Any> load0 = __ Load(o1, LoadOp::Kind::TaggedBase(),
                           MemoryRepresentation::AnyTagged(), kFieldOffset);

    Block* catch_block = __ NewBlock();
    OpIndex res;
    {
      CatchScopeImpl<assembler_t> scope(Asm.Asm(), catch_block);
      res = __ Call(callee, OptionalV<LazyFrameState>::Nullopt(),
                    base::VectorOf<OpIndex>({Asm.context()}), throw_desc,
                    OpEffects().CanDependOnChecks().CanLeaveCurrentFunction());
    }
    __ Return(__ Word32Constant(0),
              base::VectorOf<OpIndex>({map0, load0, res}));

    if (__ Bind(catch_block)) {
      __ CatchBlockBegin();
      V<Map> C(map1) = __ Load(o1, LoadOp::Kind::TaggedBase(),
                               MemoryRepresentation::TaggedPointer(),
                               offsetof(HeapObject, map_));
      __ AssumeMap(o2, other_maps);
      __ Store(o2, __ SmiConstant(Smi::FromInt(42)),
               StoreOp::Kind::TaggedBase(), MemoryRepresentation::AnyTagged(),
               WriteBarrierKind::kNoWriteBarrier, kFieldOffset);
      V<Any> C(load1) =
          __ Load(o1, LoadOp::Kind::TaggedBase(),
                  MemoryRepresentation::AnyTagged(), kFieldOffset);
      __ Return(__ Word32Constant(0),
                base::VectorOf<OpIndex>({map0, map1, load0, load1}));
    }
  });

  test.Run<LateLoadEliminationReducer>();

  // Exception handling (`CheckExceptionOp` / `CatchBlockBeginOp`) has
  // `can_allocate`, so both loaded string maps and assumed string maps must be
  // invalidated even when the throwing call does not declare `CanAllocate()`.
  ASSERT_NE(test.GetCapturedAs<LoadOp>("map1"), nullptr);
  ASSERT_NE(test.GetCapturedAs<LoadOp>("load1"), nullptr);
}

TEST_F(LateLoadEliminationReducerTest,
       CatchBlockBeginInvalidatesMemoryInBuiltins) {
  for (TurboshaftPipelineKind pipeline_kind : {
           TurboshaftPipelineKind::kCSA,
           TurboshaftPipelineKind::kTSABuiltin,
#if V8_ENABLE_WEBASSEMBLY
           TurboshaftPipelineKind::kJSToWasm,
#endif
       }) {
    auto test = CreateFromGraph(
        4,
        [&](auto& Asm) {
          V<HeapObject> o1 = Asm.template GetParameter<HeapObject>(0);
          V<String> s1 = Asm.template GetParameter<String>(1);
          V<String> s2 = Asm.template GetParameter<String>(2);
          V<String> init_val = Asm.template GetParameter<String>(3);
          constexpr int kFieldOffset = 12;

          V<Object> load0 =
              __ Load(o1, LoadOp::Kind::TaggedBase(),
                      MemoryRepresentation::AnyTagged(), kFieldOffset);

          auto local_alloc = __ template Allocate<ConsString>(
              sizeof(ConsString), AllocationType::kYoung,
              AllocationAlignment::kTaggedAligned);
          __ InitializeField(local_alloc, AccessBuilder::ForConsStringFirst(),
                             init_val);
          V<ConsString> local_str =
              __ FinishInitialization(std::move(local_alloc));

          Block* catch_block = __ NewBlock();
          V<String> concat;
          {
            CatchScopeImpl<assembler_t> scope(Asm.Asm(), catch_block);
            concat = __ template CallBuiltin<builtin::StringAdd_NoMapCheck>(
                Asm.context(), {.left = s1, .right = s2});
          }
          V<Object> C(load_fast) =
              __ Load(o1, LoadOp::Kind::TaggedBase(),
                      MemoryRepresentation::AnyTagged(), kFieldOffset);
          __ Return(__ Word32Constant(0),
                    base::VectorOf<OpIndex>({load0, concat, load_fast}));

          if (__ Bind(catch_block)) {
            __ CatchBlockBegin();
            V<Object> C(load_catch) =
                __ Load(o1, LoadOp::Kind::TaggedBase(),
                        MemoryRepresentation::AnyTagged(), kFieldOffset);
            V<String> C(local_load_catch) = __ template LoadField<String>(
                local_str, AccessBuilder::ForConsStringFirst());
            __ Return(
                __ Word32Constant(0),
                base::VectorOf<OpIndex>({load0, load_catch, local_load_catch}));
          }
        },
        pipeline_kind);

    test.Run<LateLoadEliminationReducer>();

    // Builtin and JS-to-Wasm wrapper frames cannot lazy-deoptimize on
    // `Debug::OnException`, so `CatchBlockBeginOp` must invalidate
    // maybe-aliasing memory in those pipelines without pessimizing the
    // non-throwing fast path or non-aliasing allocations.
    EXPECT_NE(test.GetCapturedAs<LoadOp>("load_catch"), nullptr);
    if (!LATE_LOAD_ELIM_VERIFY) {
      EXPECT_TRUE(test.GetCapture("load_fast").IsEmpty());
      EXPECT_TRUE(test.GetCapture("local_load_catch").IsEmpty());
    }
  }
}

TEST_F(LateLoadEliminationReducerTest,
       ImmutableSlotTrackingAcrossSnapshotsAndBranches) {
  auto test = CreateFromGraph(
      base::VectorOf({RegisterRepresentation::Tagged(),
                      RegisterRepresentation::Word32(),
                      RegisterRepresentation::Word32()}),
      [](auto& Asm) {
        V<HeapObject> obj = V<HeapObject>::Cast(Asm.GetParameter(0));
        V<Word32> val = Asm.template GetParameter<Word32>(1);
        V<Word32> cond = Asm.template GetParameter<Word32>(2);

        constexpr auto kInt32 = MemoryRepresentation::Int32();
        constexpr auto kMutL = LoadOp::Kind::TaggedBase();
        constexpr auto kImmL = kMutL.Immutable();
        auto StoreMut = [&](V<HeapObject> base, int off, V<Word32> v) {
          __ Store(base, v, StoreOp::Kind::TaggedBase(), kInt32,
                   WriteBarrierKind::kNoWriteBarrier, off);
        };
        auto WritingCall = [&]() {
          __ template CallBuiltin<builtin::CopyFastSmiOrObjectElements>(
              {.object = obj});
        };

        StoreMut(obj, 8, val);
        V<Word32> if_promote, if_after_call, else_after_call;
        IF (cond) {
          // Promotes `{val, false}` to `{val, true}`, surviving `WritingCall`.
          C(if_promote) = __ Load(obj, kImmL, kInt32, 8);
          WritingCall();
          C(if_after_call) = __ Load(obj, kMutL, kInt32, 8);
        } ELSE {
          // Promotion in `THEN` is rolled back, so `WritingCall` invalidates.
          WritingCall();
          C(else_after_call) = __ Load(obj, kMutL, kInt32, 8);
          StoreMut(obj, 8, val);
        }
        V<Word32> phi1 = __ Phi(base::VectorOf({if_promote, val}),
                                RegisterRepresentation::Word32());
        V<Word32> phi2 =
            __ Phi(base::VectorOf({if_after_call, else_after_call}),
                   RegisterRepresentation::Word32());

        // Merging `{val, true}` with `{val, false}` yields `{val, false}`:
        // valid before `WritingCall`, invalidated after.
        V<Word32> C(merged_before_call) = __ Load(obj, kMutL, kInt32, 8);
        WritingCall();
        V<Word32> C(merged_after_call) = __ Load(obj, kMutL, kInt32, 8);

        __ Return(__ Word32Constant(0),
                  base::VectorOf<OpIndex>(
                      {phi1, phi2, merged_before_call, merged_after_call}));
      });

  test.Run<LateLoadEliminationReducer>();

  EXPECT_NE(test.GetCapturedAs<LoadOp>("else_after_call"), nullptr);
  EXPECT_NE(test.GetCapturedAs<LoadOp>("merged_after_call"), nullptr);
  if (!LATE_LOAD_ELIM_VERIFY) {
    for (const char* name :
         {"if_promote", "if_after_call", "merged_before_call"}) {
      EXPECT_TRUE(test.GetCapture(name).IsEmpty()) << name;
    }
  }
}

TEST_F(LateLoadEliminationReducerTest, NonAliasingObjectEscapesAcrossBranches) {
  auto test = CreateFromGraph(
      base::VectorOf({RegisterRepresentation::Tagged(),
                      RegisterRepresentation::Word32(),
                      RegisterRepresentation::Word32()}),
      [](auto& Asm) {
        V<HeapObject> other = Asm.template GetParameter<HeapObject>(0);
        V<Word32> val = Asm.template GetParameter<Word32>(1);
        V<Word32> cond = Asm.template GetParameter<Word32>(2);

        constexpr auto kInt32 = MemoryRepresentation::Int32();
        constexpr auto kTagged = MemoryRepresentation::AnyTagged();
        constexpr auto kLoadKind = LoadOp::Kind::TaggedBase();
        constexpr auto kStoreKind = StoreOp::Kind::TaggedBase();

        auto alloc = __ template Allocate<HeapObject>(
            24, AllocationType::kYoung, AllocationAlignment::kTaggedAligned);
        V<HeapObject> fresh = __ FinishInitialization(std::move(alloc));
        __ Store(fresh, val, kStoreKind, kInt32,
                 WriteBarrierKind::kNoWriteBarrier, 8);
        // Second field stays live across the offset-8 invalidation below so
        // `fresh`'s `BaseData` is never emptied and `WritingCall` directly
        // tests `OnAliasingChange(fresh, false)` adding `fresh` to
        // `maybe_aliasing_bases_` at the merge.
        __ Store(fresh, val, kStoreKind, kInt32,
                 WriteBarrierKind::kNoWriteBarrier, 12);

        auto WritingCall = [&]() {
          __ template CallBuiltin<builtin::FindOrderedHashMapEntry>(
              Asm.context(), {.table = other, .key = other});
        };

        V<Word32> if_after_store, else_after_store_and_call;
        IF (cond) {
          // Branch-local allocation whose keys are cleared before its aliasing
          // bit reverts when switching to `ELSE`.
          auto local_alloc = __ template Allocate<HeapObject>(
              16, AllocationType::kYoung, AllocationAlignment::kTaggedAligned);
          V<HeapObject> local = __ FinishInitialization(std::move(local_alloc));
          __ Store(local, val, kStoreKind, kInt32,
                   WriteBarrierKind::kNoWriteBarrier, 8);

          // Escape `fresh` into `other` so `fresh` becomes maybe-aliasing.
          __ Store(other, fresh, kStoreKind, kTagged,
                   WriteBarrierKind::kFullWriteBarrier, 16);
          __ Store(other, __ Word32Constant(20), kStoreKind, kInt32,
                   WriteBarrierKind::kNoWriteBarrier, 8);
          C(if_after_store) = __ Load(fresh, kLoadKind, kInt32, 8);
          // Re-store `val` so both branches agree on `fresh@8` at the merge.
          __ Store(fresh, val, kStoreKind, kInt32,
                   WriteBarrierKind::kNoWriteBarrier, 8);
        } ELSE {
          // Rollback must restore `fresh` to non-aliasing, keeping `fresh@8`
          // valid across both maybe-aliasing stores and calls.
          __ Store(other, __ Word32Constant(30), kStoreKind, kInt32,
                   WriteBarrierKind::kNoWriteBarrier, 8);
          WritingCall();
          C(else_after_store_and_call) = __ Load(fresh, kLoadKind, kInt32, 8);
        }
        V<Word32> branch_phi =
            __ Phi(base::VectorOf({if_after_store, else_after_store_and_call}),
                   RegisterRepresentation::Word32());

        // At the merge, `fresh@8 == val` and `fresh@12 == val`, while `fresh`
        // is now maybe-aliasing.
        V<Word32> C(merged_before_store) = __ Load(fresh, kLoadKind, kInt32, 8);
        __ Store(other, __ Word32Constant(40), kStoreKind, kInt32,
                 WriteBarrierKind::kNoWriteBarrier, 8);
        V<Word32> C(merged_after_store) = __ Load(fresh, kLoadKind, kInt32, 8);

        // `fresh@12` is still active from before `IF (cond)`; `WritingCall`
        // must invalidate it via `maybe_aliasing_bases_`.
        WritingCall();
        V<Word32> C(merged_after_call) = __ Load(fresh, kLoadKind, kInt32, 12);

        __ Return(
            __ Word32Constant(0),
            base::VectorOf<OpIndex>({branch_phi, merged_before_store,
                                     merged_after_store, merged_after_call}));
      });

  test.Run<LateLoadEliminationReducer>();

  EXPECT_NE(test.GetCapturedAs<LoadOp>("if_after_store"), nullptr);
  EXPECT_NE(test.GetCapturedAs<LoadOp>("merged_after_store"), nullptr);
  EXPECT_NE(test.GetCapturedAs<LoadOp>("merged_after_call"), nullptr);
  if (!LATE_LOAD_ELIM_VERIFY) {
    EXPECT_TRUE(test.GetCapture("else_after_store_and_call").IsEmpty());
    EXPECT_TRUE(test.GetCapture("merged_before_store").IsEmpty());
  }
}

TEST_F(LateLoadEliminationReducerTest,
       NonAliasingIndexedStoreSurvivesMaybeAliasingOffsetStore) {
  auto test = CreateFromGraph(
      base::VectorOf(
          {RegisterRepresentation::Tagged(), RegisterRepresentation::WordPtr(),
           RegisterRepresentation::Word32(), RegisterRepresentation::Word32()}),
      [](auto& Asm) {
        V<HeapObject> other = Asm.template GetParameter<HeapObject>(0);
        V<WordPtr> index = Asm.template GetParameter<WordPtr>(1);
        V<Word32> val = Asm.template GetParameter<Word32>(2);
        V<Word32> cond = Asm.template GetParameter<Word32>(3);

        constexpr auto kInt32 = MemoryRepresentation::Int32();
        constexpr auto kTagged = MemoryRepresentation::AnyTagged();
        constexpr auto kLoadKind = LoadOp::Kind::TaggedBase();
        constexpr auto kStoreKind = StoreOp::Kind::TaggedBase();

        auto alloc = __ template Allocate<HeapObject>(
            32, AllocationType::kYoung, AllocationAlignment::kTaggedAligned);
        V<HeapObject> fresh = __ FinishInitialization(std::move(alloc));

        __ Store(fresh, index, val, kStoreKind, kInt32,
                 WriteBarrierKind::kNoWriteBarrier, 8,
                 kInt32.SizeInBytesLog2());

        V<Word32> if_after_escape, else_before_escape;
        IF (cond) {
          // Once `fresh` escapes, a maybe-aliasing constant-offset store must
          // invalidate its indexed entry via `index_keys_`.
          __ Store(other, fresh, kStoreKind, kTagged,
                   WriteBarrierKind::kFullWriteBarrier, 16);
          __ Store(other, __ Word32Constant(20), kStoreKind, kInt32,
                   WriteBarrierKind::kNoWriteBarrier, 8);
          C(if_after_escape) = __ Load(fresh, index, kLoadKind, kInt32,
                                       RegisterRepresentation::Word32(), 8,
                                       kInt32.SizeInBytesLog2());
          // Re-store `val` so both branches agree at the merge.
          __ Store(fresh, index, val, kStoreKind, kInt32,
                   WriteBarrierKind::kNoWriteBarrier, 8,
                   kInt32.SizeInBytesLog2());
        } ELSE {
          // Rollback removes `fresh[index]` from `index_keys_`, so a
          // maybe-aliasing constant-offset store must not invalidate it.
          __ Store(other, __ Word32Constant(30), kStoreKind, kInt32,
                   WriteBarrierKind::kNoWriteBarrier, 8);
          C(else_before_escape) = __ Load(fresh, index, kLoadKind, kInt32,
                                          RegisterRepresentation::Word32(), 8,
                                          kInt32.SizeInBytesLog2());
        }
        V<Word32> branch_phi =
            __ Phi(base::VectorOf({if_after_escape, else_before_escape}),
                   RegisterRepresentation::Word32());

        // At the merge, `fresh` is maybe-aliasing again, so `fresh[index]` is
        // back in `index_keys_` and must be invalidated by an offset store.
        V<Word32> C(merged_before_store) = __ Load(
            fresh, index, kLoadKind, kInt32, RegisterRepresentation::Word32(),
            8, kInt32.SizeInBytesLog2());
        __ Store(other, __ Word32Constant(40), kStoreKind, kInt32,
                 WriteBarrierKind::kNoWriteBarrier, 8);
        V<Word32> C(merged_after_store) = __ Load(
            fresh, index, kLoadKind, kInt32, RegisterRepresentation::Word32(),
            8, kInt32.SizeInBytesLog2());

        __ Return(__ Word32Constant(0),
                  base::VectorOf<OpIndex>(
                      {branch_phi, merged_before_store, merged_after_store}));
      });

  test.Run<LateLoadEliminationReducer>();

  EXPECT_NE(test.GetCapturedAs<LoadOp>("if_after_escape"), nullptr);
  EXPECT_NE(test.GetCapturedAs<LoadOp>("merged_after_store"), nullptr);
  if (!LATE_LOAD_ELIM_VERIFY) {
    EXPECT_TRUE(test.GetCapture("else_before_escape").IsEmpty());
    EXPECT_TRUE(test.GetCapture("merged_before_store").IsEmpty());
  }
}

TEST_F(LateLoadEliminationReducerTest,
       NonAliasingStringMapInvalidatedOnCanAllocate) {
  JSHeapBrokerTestBase broker_base(isolate(), zone());
  MapRef str_map =
      MakeRef(broker_base.broker(),
              broker_base.CanonicalHandle(
                  isolate()->factory()->cons_one_byte_string_map()));
  MapRef num_map = MakeRef(
      broker_base.broker(),
      broker_base.CanonicalHandle(isolate()->factory()->heap_number_map()));
  ZoneRefSet<Map> str_maps(str_map);
  ZoneRefSet<Map> num_maps(num_map);

  auto test = CreateFromGraph(
      base::VectorOf(
          {RegisterRepresentation::Tagged(), RegisterRepresentation::Word32()}),
      [&](auto& Asm) {
        V<HeapObject> other = Asm.template GetParameter<HeapObject>(0);
        V<Word32> cond = Asm.template GetParameter<Word32>(1);
        constexpr int kMapOffset = offsetof(HeapObject, map_);
        constexpr auto kMapRep = MemoryRepresentation::TaggedPointer();
        constexpr auto kLoadKind = LoadOp::Kind::TaggedBase();
        constexpr auto kStoreKind = StoreOp::Kind::TaggedBase();

        auto str_alloc = __ template Allocate<ConsString>(
            sizeof(ConsString), AllocationType::kYoung,
            AllocationAlignment::kTaggedAligned);
        V<ConsString> fresh_str = __ FinishInitialization(std::move(str_alloc));
        auto num_alloc = __ template Allocate<HeapNumber>(
            sizeof(HeapNumber), AllocationType::kYoung,
            AllocationAlignment::kTaggedAligned);
        V<HeapNumber> fresh_num = __ FinishInitialization(std::move(num_alloc));

        // Store both maps after both allocations so both entries are live in
        // `non_aliasing_map_keys_` when `dummy_alloc` triggers invalidation.
        __ Store(fresh_str, __ HeapConstant(str_map.object()), kStoreKind,
                 kMapRep, WriteBarrierKind::kNoWriteBarrier, kMapOffset);
        __ AssumeMap(fresh_str, str_maps);
        __ Store(fresh_num, __ HeapConstant(num_map.object()), kStoreKind,
                 kMapRep, WriteBarrierKind::kNoWriteBarrier, kMapOffset);
        __ AssumeMap(fresh_num, num_maps);

        // An intervening allocation (`can_allocate`) can trigger Scavenger,
        // which may shortcut a young non-aliasing ConsString in-place.
        auto dummy_alloc = __ template Allocate<HeapObject>(
            16, AllocationType::kYoung, AllocationAlignment::kTaggedAligned);
        V<HeapObject> dummy = __ FinishInitialization(std::move(dummy_alloc));

        V<Map> C(str_map_after_alloc) =
            __ Load(fresh_str, kLoadKind, kMapRep, kMapOffset);
        V<Map> C(num_map_after_alloc) =
            __ Load(fresh_num, kLoadKind, kMapRep, kMapOffset);

        // Also test `non_aliasing_map_keys_` across escape + rollback.
        auto str_alloc2 = __ template Allocate<ConsString>(
            sizeof(ConsString), AllocationType::kYoung,
            AllocationAlignment::kTaggedAligned);
        V<ConsString> fresh_str2 =
            __ FinishInitialization(std::move(str_alloc2));
        __ Store(fresh_str2, __ HeapConstant(str_map.object()), kStoreKind,
                 kMapRep, WriteBarrierKind::kNoWriteBarrier, kMapOffset);

        V<Map> if_map, if_map_after_store, else_map_after_store, else_map;
        V<HeapObject> if_dummy, else_dummy;
        IF (cond) {
          // Escape moves `fresh_str2@kMapOffset` to `offset_keys_`.
          __ Store(other, fresh_str2, kStoreKind,
                   MemoryRepresentation::AnyTagged(),
                   WriteBarrierKind::kFullWriteBarrier, 16);
          C(if_map) = __ Load(fresh_str2, kLoadKind, kMapRep, kMapOffset);
          // A maybe-aliasing map store must invalidate `fresh_str2@kMapOffset`
          // via `offset_keys_[kMapOffset]`.
          __ Store(other, __ HeapConstant(num_map.object()), kStoreKind,
                   kMapRep, WriteBarrierKind::kNoWriteBarrier, kMapOffset);
          C(if_map_after_store) =
              __ Load(fresh_str2, kLoadKind, kMapRep, kMapOffset);
          if_dummy = dummy;
        } ELSE {
          // Rollback moves `fresh_str2@kMapOffset` back out of
          // `offset_keys_[kMapOffset]` and into `non_aliasing_map_keys_`: a
          // maybe-aliasing map store must NOT invalidate it, while an
          // allocation MUST still invalidate it.
          __ Store(other, __ HeapConstant(num_map.object()), kStoreKind,
                   kMapRep, WriteBarrierKind::kNoWriteBarrier, kMapOffset);
          C(else_map_after_store) =
              __ Load(fresh_str2, kLoadKind, kMapRep, kMapOffset);
          auto dummy_alloc2 = __ template Allocate<HeapObject>(
              16, AllocationType::kYoung, AllocationAlignment::kTaggedAligned);
          else_dummy = __ FinishInitialization(std::move(dummy_alloc2));
          C(else_map) = __ Load(fresh_str2, kLoadKind, kMapRep, kMapOffset);
        }
        V<Map> branch_phi1 =
            __ Phi(base::VectorOf({if_map, else_map_after_store}),
                   RegisterRepresentation::Tagged());
        V<Map> branch_phi2 =
            __ Phi(base::VectorOf({if_map_after_store, else_map}),
                   RegisterRepresentation::Tagged());
        V<HeapObject> dummy_phi = __ Phi(base::VectorOf({if_dummy, else_dummy}),
                                         RegisterRepresentation::Tagged());

        __ Return(__ Word32Constant(0),
                  base::VectorOf<OpIndex>(
                      {dummy, dummy_phi, str_map_after_alloc,
                       num_map_after_alloc, branch_phi1, branch_phi2}));
      });

  test.Run<LateLoadEliminationReducer>();

  EXPECT_NE(test.GetCapturedAs<LoadOp>("str_map_after_alloc"), nullptr);
  EXPECT_NE(test.GetCapturedAs<LoadOp>("if_map_after_store"), nullptr);
  EXPECT_NE(test.GetCapturedAs<LoadOp>("else_map"), nullptr);
  if (!LATE_LOAD_ELIM_VERIFY) {
    EXPECT_TRUE(test.GetCapture("num_map_after_alloc").IsEmpty());
    EXPECT_TRUE(test.GetCapture("if_map").IsEmpty());
    EXPECT_TRUE(test.GetCapture("else_map_after_store").IsEmpty());
  }
}

TEST_F(LateLoadEliminationReducerTest, MapBitField3NotEliminatedOrGVNd) {
  auto test = CreateFromGraph(1, [](auto& Asm) {
    V<Map> map = V<Map>::Cast(Asm.GetParameter(0));

    V<Word32> C(load1) =
        __ template LoadField<Word32>(map, AccessBuilder::ForMapBitField3());
    V<Word32> C(load2) =
        __ template LoadField<Word32>(map, AccessBuilder::ForMapBitField3());

    __ Return(__ Word32Add(load1, load2));
  });

  test.Run<LateLoadEliminationReducer, ValueNumberingReducer>();

  const LoadOp* load1 = test.GetCapturedAs<LoadOp>("load1");
  const LoadOp* load2 = test.GetCapturedAs<LoadOp>("load2");
  ASSERT_NE(load1, nullptr);
  ASSERT_NE(load2, nullptr);
  EXPECT_EQ(load1->gc_reordering, GCReordering::kDisallowed);
  EXPECT_EQ(load2->gc_reordering, GCReordering::kDisallowed);
  EXPECT_NE(load1, load2);
}

#if V8_ENABLE_WEBASSEMBLY

class WasmLateLoadEliminationReducerTest
    : public LateLoadEliminationReducerTest {
 public:
  WasmLateLoadEliminationReducerTest()
      : LateLoadEliminationReducerTest(),
        flag_wasm_shared_(&v8_flags.wasm_shared, true) {}

 private:
  const FlagScope<bool> flag_wasm_shared_;
};

TEST_F(WasmLateLoadEliminationReducerTest, WasmCatchBlockBeginPreservesMemory) {
  auto test = CreateFromGraph(
      3,
      [](auto& Asm) {
        auto MakeLoad = [&Asm]() -> V<Word32> {
          return __ Load(Asm.GetParameter(0), {}, LoadOp::Kind::TaggedBase(),
                         MemoryRepresentation::Int32(),
                         RegisterRepresentation::Word32(), 4);
        };

        V<Word32> load0 = MakeLoad();

        Block* catch_block = __ NewBlock();
        V<String> concat;
        {
          CatchScopeImpl<assembler_t> scope(Asm.Asm(), catch_block);
          concat = __ template CallBuiltin<builtin::StringAdd_NoMapCheck>(
              Asm.context(), {.left = V<String>::Cast(Asm.GetParameter(1)),
                              .right = V<String>::Cast(Asm.GetParameter(2))});
        }
        __ Return(__ Word32Constant(0),
                  base::VectorOf<OpIndex>({load0, concat}));

        if (__ Bind(catch_block)) {
          __ CatchBlockBegin();
          V<Word32> C(load1) = MakeLoad();
          __ Return(__ Word32Constant(0), base::VectorOf({load0, load1}));
        }
      },
      /* is_wasm */ true);

  test.Run<LateLoadEliminationReducer>();

  if (!LATE_LOAD_ELIM_VERIFY) {
    ASSERT_TRUE(test.GetCapture("load1").IsEmpty());
  }
}

TEST_F(WasmLateLoadEliminationReducerTest, WasmTriviallyEliminatedLoad) {
  auto test = CreateFromGraph(
      1,
      [](auto& Asm) {
        auto MakeLoad = [&Asm]() -> V<Word32> {
          return __ Load(Asm.GetParameter(0), {}, LoadOp::Kind::TaggedBase(),
                         MemoryRepresentation::Int32(),
                         RegisterRepresentation::Word32(), 4);
        };

        V<Word32> load0 = MakeLoad();

        V<Word32> C(load1) = MakeLoad();

        // Make sure to keep both loads alive.
        __ Return(__ Word32Constant(0), base::VectorOf({load0, load1}));
      },
      /* is_wasm */ true);

  test.Run<LateLoadEliminationReducer>();

  // Baseline: load elimination occurs.
  ASSERT_TRUE(test.GetCapture("load1").IsEmpty());
}

TEST_F(WasmLateLoadEliminationReducerTest,
       WasmStringHashInvalidatesLoadAndIsEliminatable) {
  {
    TestInstance test = CreateFromGraph(
        1,
        [](TestInstance& Asm) {
          V<String> str = Asm.GetParameter<String>(0);
          V<Word32> load0 =
              __ LoadField<Word32>(str, AccessBuilder::ForNameRawHashField());
          V<Word32> C(hash_call) = __ WasmCallBuiltinThroughJumptable<
              deprecated::BuiltinCallDescriptor::WasmStringHash>({str});
          V<Word32> C(load1) =
              __ LoadField<Word32>(str, AccessBuilder::ForNameRawHashField());
          __ Return(__ Word32Constant(0),
                    base::VectorOf<OpIndex>({load0, hash_call, load1}));
        },
        /* is_wasm */ true);

    const Operation* hash_op = test.GetCapture("hash_call").Get();
    ASSERT_NE(hash_op, nullptr);
    EXPECT_TRUE(hash_op->Effects().can_write());
    EXPECT_FALSE(hash_op->IsRequiredWhenUnused());

    test.Run<LateLoadEliminationReducer>();

    // Live WasmStringHash writes Name::raw_hash_field_, so load1 must stay.
    const LoadOp* load1 = test.GetCapturedAs<LoadOp>("load1");
    ASSERT_NE(load1, nullptr);
  }

  {
    TestInstance dce_test = CreateFromGraph(
        base::VectorOf({RegisterRepresentation::Tagged(),
                        RegisterRepresentation::Word32()}),
        [](TestInstance& Asm) {
          V<String> str = Asm.GetParameter<String>(0);
          V<Word32> cond = Asm.GetParameter<Word32>(1);
          IF (cond) {
            V<Word32> C(unused_hash) = __ WasmCallBuiltinThroughJumptable<
                deprecated::BuiltinCallDescriptor::WasmStringHash>({str});
            USE(unused_hash);
          }
          __ Return(__ Word32Constant(0));
        },
        /* is_wasm */ true);

    dce_test.Run<DeadCodeEliminationReducer>();

    // Unused WasmStringHash has no observable side effects and is eliminatable.
    EXPECT_TRUE(dce_test.GetCapture("unused_hash").IsEmpty());
    EXPECT_LE(dce_test.graph().block_count(), 2u);
  }
}

TEST_F(WasmLateLoadEliminationReducerTest,
       WasmExternConvertAnyInvalidatesLoadAndIsEliminatable) {
  {
    TestInstance test = CreateFromGraph(1, [](TestInstance& Asm) {
      V<Object> obj = Asm.GetParameter<Object>(0);
      V<Object> load0 = __ Load(obj, LoadOp::Kind::TaggedBase(),
                                MemoryRepresentation::TaggedPointer(),
                                offsetof(WasmCustomMap, js_wrapper_));
      V<JSObject> C(convert_call) =
          __ CallRuntime<runtime::WasmExternConvertAny>(__ NoContextConstant(),
                                                        {.object = obj});
      V<Object> C(load1) = __ Load(obj, LoadOp::Kind::TaggedBase(),
                                   MemoryRepresentation::TaggedPointer(),
                                   offsetof(WasmCustomMap, js_wrapper_));
      __ Return(__ Word32Constant(0),
                base::VectorOf<OpIndex>({load0, convert_call, load1}));
    });

    const Operation* convert_op = test.GetCapture("convert_call").Get();
    ASSERT_NE(convert_op, nullptr);
    EXPECT_TRUE(convert_op->Effects().can_write());
    EXPECT_FALSE(convert_op->IsRequiredWhenUnused());

    test.Run<LateLoadEliminationReducer>();

    // Live WasmExternConvertAny writes WasmCustomMap::js_wrapper_, so load1
    // must stay.
    const LoadOp* load1 = test.GetCapturedAs<LoadOp>("load1");
    ASSERT_NE(load1, nullptr);
  }

  {
    TestInstance dce_test =
        CreateFromGraph(base::VectorOf({RegisterRepresentation::Tagged(),
                                        RegisterRepresentation::Word32()}),
                        [](TestInstance& Asm) {
                          V<Object> obj = Asm.GetParameter<Object>(0);
                          V<Word32> cond = Asm.GetParameter<Word32>(1);
                          IF (cond) {
                            V<JSObject> C(unused_convert) =
                                __ CallRuntime<runtime::WasmExternConvertAny>(
                                    __ NoContextConstant(), {.object = obj});
                            USE(unused_convert);
                          }
                          __ Return(__ Word32Constant(0));
                        });

    dce_test.Run<DeadCodeEliminationReducer>();

    // Unused WasmExternConvertAny has no observable side effects and is
    // eliminatable.
    EXPECT_TRUE(dce_test.GetCapture("unused_convert").IsEmpty());
    EXPECT_LE(dce_test.graph().block_count(), 2u);
  }
}

TEST_F(WasmLateLoadEliminationReducerTest, WasmAtomicsNoElimination) {
  auto test = CreateFromGraph(
      1,
      [](auto& Asm) {
        auto MakeLoad = [&Asm]() -> V<Word32> {
          return __ Load(
              Asm.GetParameter(0), {},
              LoadOp::Kind::TaggedBase().Atomic(AtomicMemoryOrder::kSeqCst),
              MemoryRepresentation::Int32(), RegisterRepresentation::Word32(),
              4);
        };

        V<Word32> load0 = MakeLoad();
        V<Word32> C(load1) = MakeLoad();
        __ Return(__ Word32Constant(0), base::VectorOf({load0, load1}));
      },
      /* is_wasm */ true);

  test.Run<LateLoadEliminationReducer>();

  const LoadOp* load1 = test.GetCapturedAs<LoadOp>("load1");
  // No load elimination for atomics.
  // TODO(manoskouk): Improve this.
  ASSERT_NE(load1, nullptr);
}

TEST_F(WasmLateLoadEliminationReducerTest, WasmInterveningNonAtomicStore) {
  auto test = CreateFromGraph(
      1,
      [](auto& Asm) {
        auto MakeLoad = [&Asm]() -> V<Word32> {
          return __ Load(Asm.GetParameter(0), {}, LoadOp::Kind::TaggedBase(),
                         MemoryRepresentation::Int32(),
                         RegisterRepresentation::Word32(), 4);
        };

        V<Word32> load0 = MakeLoad();

        V<HeapObject> fresh = __ FinishInitialization(
            __ Allocate(16, AllocationType::kSharedOld,
                        AllocationAlignment::kTaggedAligned));

        __ Store(fresh, {}, __ Word32Constant(1), StoreOp::Kind::TaggedBase(),
                 MemoryRepresentation::Int32(),
                 WriteBarrierKind::kNoWriteBarrier, 8);

        V<Word32> C(load1) = MakeLoad();

        __ Return(__ Word32Constant(0), base::VectorOf({load0, load1}));
      },
      /* is_wasm */ true);

  test.Run<LateLoadEliminationReducer>();

  // Baseline: load elimination happens if there exists an intervening store.
  ASSERT_TRUE(test.GetCapture("load1").IsEmpty());
}

TEST_F(WasmLateLoadEliminationReducerTest, WasmInterveningAtomicStore) {
  auto test = CreateFromGraph(
      1,
      [](auto& Asm) {
        auto MakeLoad = [&Asm]() -> V<Word32> {
          return __ Load(Asm.GetParameter(0), {}, LoadOp::Kind::TaggedBase(),
                         MemoryRepresentation::Int32(),
                         RegisterRepresentation::Word32(), 4);
        };

        V<Word32> load0 = MakeLoad();

        V<HeapObject> fresh = __ FinishInitialization(
            __ Allocate(16, AllocationType::kSharedOld,
                        AllocationAlignment::kTaggedAligned));

        __ Store(fresh, {}, __ Word32Constant(1),
                 StoreOp::Kind::TaggedBase().Atomic(AtomicMemoryOrder::kSeqCst),
                 MemoryRepresentation::Int32(),
                 WriteBarrierKind::kNoWriteBarrier, 8);

        V<Word32> C(load1) = MakeLoad();

        __ Return(__ Word32Constant(0), base::VectorOf({load0, load1}));
      },
      /* is_wasm */ true);

  test.Run<LateLoadEliminationReducer>();

  const LoadOp* load1 = test.GetCapturedAs<LoadOp>("load1");

  // No load elimination if there exists an intervening atomic store.
  ASSERT_NE(load1, nullptr);
}

TEST_F(WasmLateLoadEliminationReducerTest,
       WasmInterveningAtomicStoreInvalidatesFreshObject) {
  auto test = CreateFromGraph(
      1,
      [](auto& Asm) {
        V<HeapObject> fresh = __ FinishInitialization(
            __ Allocate(16, AllocationType::kSharedOld,
                        AllocationAlignment::kTaggedAligned));

        __ Store(fresh, {}, __ Word32Constant(42), StoreOp::Kind::TaggedBase(),
                 MemoryRepresentation::Int32(),
                 WriteBarrierKind::kNoWriteBarrier, 4);

        // Atomic store triggers `InvalidateEverything()`, which must also
        // invalidate active entries in `non_aliasing_bases_`.
        __ Store(Asm.GetParameter(0), {}, __ Word32Constant(1),
                 StoreOp::Kind::TaggedBase().Atomic(AtomicMemoryOrder::kSeqCst),
                 MemoryRepresentation::Int32(),
                 WriteBarrierKind::kNoWriteBarrier, 8);

        V<Word32> C(load_fresh) = __ Load(fresh, {}, LoadOp::Kind::TaggedBase(),
                                          MemoryRepresentation::Int32(),
                                          RegisterRepresentation::Word32(), 4);

        __ Return(__ Word32Constant(0), base::VectorOf<OpIndex>({load_fresh}));
      },
      /* is_wasm */ true);

  test.Run<LateLoadEliminationReducer>();

  ASSERT_NE(test.GetCapturedAs<LoadOp>("load_fresh"), nullptr);
}

TEST_F(WasmLateLoadEliminationReducerTest, WasmInterveningAtomicLoad) {
  auto test = CreateFromGraph(
      1,
      [](auto& Asm) {
        auto MakeLoad = [&Asm]() -> V<Word32> {
          return __ Load(Asm.GetParameter(0), {}, LoadOp::Kind::TaggedBase(),
                         MemoryRepresentation::Int32(),
                         RegisterRepresentation::Word32(), 4);
        };

        V<Word32> load0 = MakeLoad();

        V<HeapObject> fresh = __ FinishInitialization(
            __ Allocate(16, AllocationType::kSharedOld,
                        AllocationAlignment::kTaggedAligned));

        V<Word32> intervening = __ Load(
            fresh, {},
            LoadOp::Kind::TaggedBase().Atomic(AtomicMemoryOrder::kSeqCst),
            MemoryRepresentation::Int32(), RegisterRepresentation::Word32(), 8);

        V<Word32> C(load1) = MakeLoad();

        __ Return(__ Word32Constant(0),
                  base::VectorOf({load0, intervening, load1}));
      },
      /* is_wasm */ true);

  test.Run<LateLoadEliminationReducer>();

  const LoadOp* load1 = test.GetCapturedAs<LoadOp>("load1");

  // No load elimination if there exists an intervening atomic load.
  ASSERT_NE(load1, nullptr);
}

TEST_F(WasmLateLoadEliminationReducerTest, WasmInterveningMemoryBarrier) {
  for (AtomicMemoryOrder order :
       {AtomicMemoryOrder::kSeqCst, AtomicMemoryOrder::kAcqRel}) {
    auto test = CreateFromGraph(
        1,
        [order](auto& Asm) {
          auto MakeLoad = [&Asm]() -> V<Word32> {
            return __ Load(Asm.GetParameter(0), {}, LoadOp::Kind::TaggedBase(),
                           MemoryRepresentation::Int32(),
                           RegisterRepresentation::Word32(), 4);
          };

          V<Word32> load0 = MakeLoad();

          __ MemoryBarrier(order);

          V<Word32> C(load1) = MakeLoad();

          __ Return(__ Word32Constant(0), base::VectorOf({load0, load1}));
        },
        /* is_wasm */ true);

    test.Run<LateLoadEliminationReducer>();

    const LoadOp* load1 = test.GetCapturedAs<LoadOp>("load1");
    // No load elimination across a memory barrier.
    ASSERT_NE(load1, nullptr);
  }
}

TEST_F(WasmLateLoadEliminationReducerTest, WasmInterveningAtomicWord32Pair) {
  auto test_load = CreateFromGraph(
      base::VectorOf({RegisterRepresentation::Tagged(),
                      RegisterRepresentation::WordPtr()}),
      [](auto& Asm) {
        auto MakeLoad = [&Asm]() -> V<Word32> {
          return __ Load(Asm.GetParameter(0), {}, LoadOp::Kind::TaggedBase(),
                         MemoryRepresentation::Int32(),
                         RegisterRepresentation::Word32(), 4);
        };

        V<Word32> load0 = MakeLoad();
        __ AtomicWord32PairLoad(Asm.template GetParameter<WordPtr>(1), {}, 0);
        V<Word32> C(load1) = MakeLoad();

        __ Return(__ Word32Constant(0), base::VectorOf({load0, load1}));
      },
      /* is_wasm */ true);
  test_load.Run<LateLoadEliminationReducer>();
  ASSERT_NE(test_load.GetCapturedAs<LoadOp>("load1"), nullptr);

  auto test_store = CreateFromGraph(
      base::VectorOf({RegisterRepresentation::Tagged(),
                      RegisterRepresentation::WordPtr()}),
      [](auto& Asm) {
        auto MakeLoad = [&Asm]() -> V<Word32> {
          return __ Load(Asm.GetParameter(0), {}, LoadOp::Kind::TaggedBase(),
                         MemoryRepresentation::Int32(),
                         RegisterRepresentation::Word32(), 4);
        };

        V<Word32> load0 = MakeLoad();
        __ AtomicWord32PairStore(Asm.template GetParameter<WordPtr>(1), {},
                                 __ Word32Constant(1), __ Word32Constant(2), 0);
        V<Word32> C(load1) = MakeLoad();

        __ Return(__ Word32Constant(0), base::VectorOf({load0, load1}));
      },
      /* is_wasm */ true);
  test_store.Run<LateLoadEliminationReducer>();
  ASSERT_NE(test_store.GetCapturedAs<LoadOp>("load1"), nullptr);
}

class WasmLoadEliminationReducerTest : public ReducerTest {
 public:
  WasmLoadEliminationReducerTest()
      : ReducerTest(),
        flag_load_elimination_(&v8_flags.turboshaft_wasm_load_elimination,
                               true),
        flag_wasm_shared_(&v8_flags.wasm_shared, true) {}
  wasm::StructType* SetupModule(SharedFlag shared) {
    module_.reset(new wasm::WasmModule());
    wasm::StructType::Builder<Zone> type_builder(
        zone(), /* field_count */ 2, /* is_descriptor */ false, shared);
    type_builder.AddField(wasm::kWasmI32, true);
    type_builder.AddField(wasm::kWasmI32, true);
    wasm::StructType* type = type_builder.Build();

    module_->AddStructTypeForTesting(type, wasm::kNoSuperType, true, shared);
    return type;
  }

  static V<Any> MakeStructGet(
      TestInstance& Asm, wasm::StructType* struct_type,
      std::optional<AtomicMemoryOrder> memory_order = {}) {
    return __ StructGet(V<WasmStructNullable>::Cast(Asm.GetParameter(0)),
                        struct_type, {0}, 0, true, CheckForNull::kWithNullCheck,
                        memory_order);
  }

 private:
  const FlagScope<bool> flag_load_elimination_;
  const FlagScope<bool> flag_wasm_shared_;

 protected:
  std::unique_ptr<wasm::WasmModule> module_;
};

TEST_F(WasmLoadEliminationReducerTest, WasmTriviallyEliminatedStructGet) {
  wasm::StructType* struct_type = SetupModule(SharedFlag{true});
  auto test = CreateFromGraph(
      1,
      [struct_type](auto& Asm) {
        V<Any> get0 = MakeStructGet(Asm, struct_type);
        V<Any> C(get1) = MakeStructGet(Asm, struct_type);

        __ Return(__ Word32Constant(0), base::VectorOf({get0, get1}));
      },
      module_.get(),
      wasm::FunctionSig::Build(
          zone(), {wasm::kWasmI32, wasm::kWasmI32},
          {wasm::ValueType::Ref({0}, SharedFlag{true},
                                wasm::RefTypeKind::kStruct)}));

  test.Run<WasmLoadEliminationReducer>();

  // Baseline: Load elimination happens.
  ASSERT_TRUE(test.GetCapture("get1").IsEmpty());
}

TEST_F(WasmLoadEliminationReducerTest, WasmAtomicStructGetNoElimination) {
  wasm::StructType* struct_type = SetupModule(SharedFlag{true});
  auto test = CreateFromGraph(
      1,
      [struct_type](auto& Asm) {
        V<Any> get0 =
            MakeStructGet(Asm, struct_type, {AtomicMemoryOrder::kSeqCst});
        V<Any> C(get1) =
            MakeStructGet(Asm, struct_type, {AtomicMemoryOrder::kSeqCst});

        __ Return(__ Word32Constant(0), base::VectorOf({get0, get1}));
      },
      module_.get(),
      wasm::FunctionSig::Build(
          zone(), {wasm::kWasmI32, wasm::kWasmI32},
          {wasm::ValueType::Ref({0}, SharedFlag{true},
                                wasm::RefTypeKind::kStruct)}));

  test.Run<WasmLoadEliminationReducer>();

  const StructGetOp* get1 = test.GetCapturedAs<StructGetOp>("get1");
  // No load elimination for atomics.
  // TODO(manoskouk): Improve this.
  ASSERT_NE(get1, nullptr);
}

TEST_F(WasmLoadEliminationReducerTest,
       WasmStructGetInterveningAtomicStructSet) {
  wasm::StructType* struct_type = SetupModule(SharedFlag{true});
  auto test = CreateFromGraph(
      1,
      [struct_type](auto& Asm) {
        V<Any> get0 = MakeStructGet(Asm, struct_type);

        V<WasmStruct> fresh = __ WasmAllocateStruct(
            V<Map>::Cast(Asm.GetParameter(0)), struct_type, {0});

        __ StructSet(fresh, __ Word32Constant(1), struct_type, {0}, 0,
                     CheckForNull::kWithNullCheck, {AtomicMemoryOrder::kSeqCst},
                     WriteBarrierKind::kNoWriteBarrier,
                     StructSetOp::Kind::kAssign);

        V<Any> C(get1) = MakeStructGet(Asm, struct_type);

        __ Return(__ Word32Constant(0), base::VectorOf({get0, get1}));
      },
      module_.get(),
      wasm::FunctionSig::Build(
          zone(), {wasm::kWasmI32, wasm::kWasmI32},
          {wasm::ValueType::Ref({0}, SharedFlag{true},
                                wasm::RefTypeKind::kStruct)}));

  test.Run<WasmLoadEliminationReducer>();

  const StructGetOp* get1 = test.GetCapturedAs<StructGetOp>("get1");
  // No load elimination for an intervening atomic StructSet.
  ASSERT_NE(get1, nullptr);
}

TEST_F(WasmLoadEliminationReducerTest,
       WasmStructGetOnNonSharedStructInterveningAtomicStructSet) {
  wasm::StructType* struct_type = SetupModule(SharedFlag{false});
  auto test = CreateFromGraph(
      1,
      [struct_type](auto& Asm) {
        V<Any> get0 = MakeStructGet(Asm, struct_type);

        V<WasmStruct> fresh = __ WasmAllocateStruct(
            V<Map>::Cast(Asm.GetParameter(0)), struct_type, {0});

        __ StructSet(fresh, __ Word32Constant(1), struct_type, {0}, 1,
                     CheckForNull::kWithNullCheck, {AtomicMemoryOrder::kSeqCst},
                     WriteBarrierKind::kNoWriteBarrier,
                     StructSetOp::Kind::kAssign);

        V<Any> C(get1) = MakeStructGet(Asm, struct_type);

        __ Return(__ Word32Constant(0), base::VectorOf({get0, get1}));
      },
      module_.get(),
      wasm::FunctionSig::Build(
          zone(), {wasm::kWasmI32, wasm::kWasmI32},
          {wasm::ValueType::Ref({0}, SharedFlag{false},
                                wasm::RefTypeKind::kStruct)}));

  test.Run<WasmLoadEliminationReducer>();

  // Load elimination for non-shared struct happens.
  ASSERT_TRUE(test.GetCapture("get1").IsEmpty());
}

TEST_F(WasmLoadEliminationReducerTest,
       WasmStructGetInterveningStructSetOnFreshStruct) {
  wasm::StructType* struct_type = SetupModule(SharedFlag{false});
  auto test = CreateFromGraph(
      1,
      [struct_type](auto& Asm) {
        V<Any> get0 = MakeStructGet(Asm, struct_type);

        V<WasmStruct> fresh = __ WasmAllocateStruct(
            V<Map>::Cast(Asm.GetParameter(0)), struct_type, {0});

        __ StructSet(fresh, __ Word32Constant(1), struct_type, {0}, 0,
                     CheckForNull::kWithoutNullCheck, {},
                     WriteBarrierKind::kNoWriteBarrier,
                     StructSetOp::Kind::kInitialize);

        V<Any> C(get1) = MakeStructGet(Asm, struct_type);

        __ Return(__ Word32Constant(0), base::VectorOf({get0, get1}));
      },
      module_.get(),
      wasm::FunctionSig::Build(
          zone(), {wasm::kWasmI32, wasm::kWasmI32},
          {wasm::ValueType::Ref({0}, SharedFlag{false},
                                wasm::RefTypeKind::kStruct)}));

  test.Run<WasmLoadEliminationReducer>();

  // Load elimination happens because `fresh` is non-aliasing.
  ASSERT_TRUE(test.GetCapture("get1").IsEmpty());
}

TEST_F(WasmLoadEliminationReducerTest,
       WasmStructGetOnFreshStructAfterSupertypeStructSet) {
  module_.reset(new wasm::WasmModule());
  wasm::StructType::Builder<Zone> super_builder(zone(), /* field_count */ 1,
                                                /* is_descriptor */ false,
                                                SharedFlag{false});
  super_builder.AddField(wasm::kWasmI32, true);
  wasm::StructType* super_type = super_builder.Build();
  module_->AddStructTypeForTesting(super_type, wasm::kNoSuperType, false,
                                   SharedFlag{false});

  wasm::StructType::Builder<Zone> sub_builder(zone(), /* field_count */ 1,
                                              /* is_descriptor */ false,
                                              SharedFlag{false});
  sub_builder.AddField(wasm::kWasmI32, true);
  wasm::StructType* sub_type = sub_builder.Build();
  module_->AddStructTypeForTesting(sub_type, wasm::ModuleTypeIndex{0}, true,
                                   SharedFlag{false});

  auto test = CreateFromGraph(
      1,
      [super_type, sub_type](auto& Asm) {
        V<WasmStruct> fresh = __ WasmAllocateStruct(
            V<Map>::Cast(Asm.GetParameter(0)), sub_type, {1});

        __ StructSet(fresh, __ Word32Constant(10), sub_type, {1}, 0,
                     CheckForNull::kWithoutNullCheck, {},
                     WriteBarrierKind::kNoWriteBarrier,
                     StructSetOp::Kind::kInitialize);

        __ StructSet(fresh, __ Word32Constant(20), super_type, {0}, 0,
                     CheckForNull::kWithoutNullCheck, {},
                     WriteBarrierKind::kNoWriteBarrier,
                     StructSetOp::Kind::kAssign);

        V<Any> C(get) = __ StructGet(fresh, sub_type, {1}, 0, true,
                                     CheckForNull::kWithoutNullCheck, {});

        __ Return(__ Word32Constant(0), base::VectorOf({get}));
      },
      module_.get(),
      wasm::FunctionSig::Build(
          zone(), {wasm::kWasmI32},
          {wasm::ValueType::Ref({1}, SharedFlag{false},
                                wasm::RefTypeKind::kStruct)}));

  test.Run<WasmLoadEliminationReducer>();

  // The supertype StructSet must invalidate the subtype entry on `fresh`.
  const StructGetOp* get = test.GetCapturedAs<StructGetOp>("get");
  ASSERT_NE(get, nullptr);
}

TEST_F(WasmLoadEliminationReducerTest,
       WasmStructGetOnFreshNonSharedStructAfterAtomicStructSet) {
  wasm::StructType* struct_type = SetupModule(SharedFlag{false});
  auto test = CreateFromGraph(
      1,
      [struct_type](auto& Asm) {
        V<WasmStruct> fresh = __ WasmAllocateStruct(
            V<Map>::Cast(Asm.GetParameter(0)), struct_type, {0});

        __ StructSet(fresh, __ Word32Constant(10), struct_type, {0}, 0,
                     CheckForNull::kWithoutNullCheck, {},
                     WriteBarrierKind::kNoWriteBarrier,
                     StructSetOp::Kind::kInitialize);

        __ StructSet(
            fresh, __ Word32Constant(20), struct_type, {0}, 0,
            CheckForNull::kWithoutNullCheck, {AtomicMemoryOrder::kSeqCst},
            WriteBarrierKind::kNoWriteBarrier, StructSetOp::Kind::kAssign);

        V<Any> C(get) = __ StructGet(fresh, struct_type, {0}, 0, true,
                                     CheckForNull::kWithoutNullCheck, {});

        __ Return(__ Word32Constant(0), base::VectorOf({get}));
      },
      module_.get(),
      wasm::FunctionSig::Build(
          zone(), {wasm::kWasmI32},
          {wasm::ValueType::Ref({0}, SharedFlag{false},
                                wasm::RefTypeKind::kStruct)}));

  test.Run<WasmLoadEliminationReducer>();

  // The atomic StructSet must invalidate the entry on `fresh`.
  const StructGetOp* get = test.GetCapturedAs<StructGetOp>("get");
  ASSERT_NE(get, nullptr);
}

TEST_F(WasmLoadEliminationReducerTest,
       WasmStructGetOnFreshStructEscapedViaAssertNotNull) {
  wasm::StructType* struct_type = SetupModule(SharedFlag{false});
  wasm::WasmGlobal global{
      .type = wasm::ValueType::RefNull({0}, SharedFlag{false},
                                       wasm::RefTypeKind::kStruct),
      .mutability = true,
      .index_in_buffer = 0};
  auto test = CreateFromGraph(
      1,
      [struct_type, &global](auto& Asm) {
        V<WasmStruct> fresh = __ WasmAllocateStruct(
            V<Map>::Cast(Asm.GetParameter(0)), struct_type, {0});

        __ StructSet(fresh, __ Word32Constant(10), struct_type, {0}, 0,
                     CheckForNull::kWithoutNullCheck, {},
                     WriteBarrierKind::kNoWriteBarrier,
                     StructSetOp::Kind::kInitialize);

        wasm::ValueType nullable_struct_ref = wasm::ValueType::RefNull(
            {0}, SharedFlag{false}, wasm::RefTypeKind::kStruct);
        wasm::ValueType struct_ref = wasm::ValueType::Ref(
            {0}, SharedFlag{false}, wasm::RefTypeKind::kStruct);
        V<Object> non_null = __ AssertNotNull(fresh, nullable_struct_ref,
                                              TrapId::kTrapNullDereference);
        V<Object> annotated = __ AnnotateWasmType(non_null, struct_ref);
        V<Object> casted = __ WasmTypeCast(
            annotated, V<Map>::Cast(Asm.GetParameter(0)),
            WasmTypeCheckConfig{nullable_struct_ref, struct_ref});
        __ GlobalSet(V<WasmTrustedInstanceData>::Cast(Asm.GetParameter(0)),
                     casted, &global);

        // A StructSet on an arbitrary struct can now alias `fresh`.
        __ StructSet(V<WasmStructNullable>::Cast(Asm.GetParameter(0)),
                     __ Word32Constant(20), struct_type, {0}, 0,
                     CheckForNull::kWithNullCheck, {},
                     WriteBarrierKind::kNoWriteBarrier,
                     StructSetOp::Kind::kAssign);

        V<Any> C(get) = __ StructGet(fresh, struct_type, {0}, 0, true,
                                     CheckForNull::kWithoutNullCheck, {});

        __ Return(__ Word32Constant(0), base::VectorOf({get}));
      },
      module_.get(),
      wasm::FunctionSig::Build(
          zone(), {wasm::kWasmI32},
          {wasm::ValueType::Ref({0}, SharedFlag{false},
                                wasm::RefTypeKind::kStruct)}));

  test.Run<WasmLoadEliminationReducer>();

  // `fresh` escaped via `AssertNotNull`, `WasmTypeAnnotation`, and
  // `WasmTypeCast` into `GlobalSet`, so the `StructSet` must invalidate its
  // field.
  const StructGetOp* get = test.GetCapturedAs<StructGetOp>("get");
  ASSERT_NE(get, nullptr);
}

TEST_F(WasmLoadEliminationReducerTest,
       WasmStructGetOnFreshStructWithTypeCastAndAnnotation) {
  wasm::StructType* struct_type = SetupModule(SharedFlag{false});
  auto test = CreateFromGraph(
      1,
      [struct_type](auto& Asm) {
        wasm::ValueType nullable_struct_ref = wasm::ValueType::RefNull(
            {0}, SharedFlag{false}, wasm::RefTypeKind::kStruct);
        wasm::ValueType struct_ref = wasm::ValueType::Ref(
            {0}, SharedFlag{false}, wasm::RefTypeKind::kStruct);
        V<WasmStruct> fresh = __ WasmAllocateStruct(
            V<Map>::Cast(Asm.GetParameter(0)), struct_type, {0});

        __ StructSet(fresh, __ Word32Constant(10), struct_type, {0}, 0,
                     CheckForNull::kWithoutNullCheck, {},
                     WriteBarrierKind::kNoWriteBarrier,
                     StructSetOp::Kind::kInitialize);

        V<Word32> is_null = __ IsNull(fresh, nullable_struct_ref);
        V<Word32> type_check = __ WasmTypeCheck(
            fresh, V<Map>::Cast(Asm.GetParameter(0)),
            WasmTypeCheckConfig{nullable_struct_ref, struct_ref});
        V<Object> annotated = __ AnnotateWasmType(fresh, struct_ref);
        V<Object> casted = __ WasmTypeCast(
            annotated, V<Map>::Cast(Asm.GetParameter(0)),
            WasmTypeCheckConfig{nullable_struct_ref, struct_ref});

        // A StructSet on another struct must not invalidate `fresh` because
        // `IsNull`, `WasmTypeCheck`, `WasmTypeAnnotation`, and `WasmTypeCast`
        // do not create escaping aliases.
        __ StructSet(V<WasmStructNullable>::Cast(Asm.GetParameter(0)),
                     __ Word32Constant(20), struct_type, {0}, 0,
                     CheckForNull::kWithNullCheck, {},
                     WriteBarrierKind::kNoWriteBarrier,
                     StructSetOp::Kind::kAssign);

        V<Any> C(get) =
            __ StructGet(V<WasmStructNullable>::Cast(casted), struct_type, {0},
                         0, true, CheckForNull::kWithoutNullCheck, {});

        __ Return(__ Word32Constant(0),
                  base::VectorOf<V<Any>>({is_null, type_check, get}));
      },
      module_.get(),
      wasm::FunctionSig::Build(
          zone(), {wasm::kWasmI32, wasm::kWasmI32, wasm::kWasmI32},
          {wasm::ValueType::Ref({0}, SharedFlag{false},
                                wasm::RefTypeKind::kStruct)}));

  test.Run<WasmLoadEliminationReducer>();

  // Load elimination happens because `fresh` remains non-aliasing.
  ASSERT_TRUE(test.GetCapture("get").IsEmpty());
}

TEST_F(WasmLoadEliminationReducerTest, WasmStructGetInterveningAtomicStore) {
  wasm::StructType* struct_type = SetupModule(SharedFlag{true});
  auto test = CreateFromGraph(
      base::VectorOf({RegisterRepresentation::Tagged(),
                      RegisterRepresentation::WordPtr()}),
      [struct_type](auto& Asm) {
        V<Any> get0 = MakeStructGet(Asm, struct_type);

        __ Store(Asm.template GetParameter<WordPtr>(1), {},
                 __ Word32Constant(1),
                 StoreOp::Kind::RawAligned().Atomic(AtomicMemoryOrder::kSeqCst),
                 MemoryRepresentation::Int32(),
                 WriteBarrierKind::kNoWriteBarrier, 8);

        V<Any> C(get1) = MakeStructGet(Asm, struct_type);

        __ Return(__ Word32Constant(0), base::VectorOf({get0, get1}));
      },
      module_.get(),
      wasm::FunctionSig::Build(
          zone(), {wasm::kWasmI32, wasm::kWasmI32},
          {wasm::ValueType::Ref({0}, SharedFlag{true},
                                wasm::RefTypeKind::kStruct)}));

  test.Run<WasmLoadEliminationReducer>();

  const StructGetOp* get1 = test.GetCapturedAs<StructGetOp>("get1");
  // No load elimination for an intervening atomic Store.
  ASSERT_NE(get1, nullptr);
}

TEST_F(WasmLoadEliminationReducerTest, WasmCatchBlockBeginPreservesStructGet) {
  wasm::StructType* struct_type = SetupModule(SharedFlag{false});
  auto test = CreateFromGraph(
      1,
      [struct_type](auto& Asm) {
        V<Any> get0 = MakeStructGet(Asm, struct_type);

        Block* catch_block = __ NewBlock();
        V<String> str;
        {
          CatchScopeImpl<assembler_t> scope(Asm.Asm(), catch_block);
          str = __ template WasmCallBuiltinThroughJumptable<
              deprecated::BuiltinCallDescriptor::WasmIntToString>(
              {__ Word32Constant(0), __ Word32Constant(10)});
        }
        __ Return(__ Word32Constant(0), base::VectorOf<OpIndex>({get0, str}));

        if (__ Bind(catch_block)) {
          __ CatchBlockBegin();
          V<Any> C(get1) = MakeStructGet(Asm, struct_type);
          __ Return(__ Word32Constant(0), base::VectorOf({get0, get1}));
        }
      },
      module_.get(),
      wasm::FunctionSig::Build(
          zone(), {wasm::kWasmI32, wasm::kWasmI32},
          {wasm::ValueType::Ref({0}, SharedFlag{false},
                                wasm::RefTypeKind::kStruct)}));

  test.Run<WasmLoadEliminationReducer>();

  if (!LATE_LOAD_ELIM_VERIFY) {
    ASSERT_TRUE(test.GetCapture("get1").IsEmpty());
  }
}

TEST_F(WasmLoadEliminationReducerTest, WasmStructGetInterveningMemoryBarrier) {
  for (AtomicMemoryOrder order :
       {AtomicMemoryOrder::kSeqCst, AtomicMemoryOrder::kAcqRel}) {
    wasm::StructType* struct_type = SetupModule(SharedFlag{true});
    auto test = CreateFromGraph(
        1,
        [struct_type, order](auto& Asm) {
          V<Any> get0 = MakeStructGet(Asm, struct_type);
          __ MemoryBarrier(order);
          V<Any> C(get1) = MakeStructGet(Asm, struct_type);

          __ Return(__ Word32Constant(0), base::VectorOf({get0, get1}));
        },
        module_.get(),
        wasm::FunctionSig::Build(
            zone(), {wasm::kWasmI32, wasm::kWasmI32},
            {wasm::ValueType::Ref({0}, SharedFlag{true},
                                  wasm::RefTypeKind::kStruct)}));

    test.Run<WasmLoadEliminationReducer>();

    const StructGetOp* get1 = test.GetCapturedAs<StructGetOp>("get1");
    // No load elimination for a shared struct across a memory barrier.
    ASSERT_NE(get1, nullptr);
  }
}

TEST_F(WasmLoadEliminationReducerTest,
       WasmStructGetOnNonSharedStructInterveningMemoryBarrier) {
  wasm::StructType* struct_type = SetupModule(SharedFlag{false});
  auto test = CreateFromGraph(
      1,
      [struct_type](auto& Asm) {
        V<Any> get0 = MakeStructGet(Asm, struct_type);
        __ MemoryBarrier(AtomicMemoryOrder::kSeqCst);
        V<Any> C(get1) = MakeStructGet(Asm, struct_type);

        __ Return(__ Word32Constant(0), base::VectorOf({get0, get1}));
      },
      module_.get(),
      wasm::FunctionSig::Build(
          zone(), {wasm::kWasmI32, wasm::kWasmI32},
          {wasm::ValueType::Ref({0}, SharedFlag{false},
                                wasm::RefTypeKind::kStruct)}));

  test.Run<WasmLoadEliminationReducer>();

  // Non-shared struct loads can still be eliminated across a memory barrier.
  if (!LATE_LOAD_ELIM_VERIFY) {
    ASSERT_TRUE(test.GetCapture("get1").IsEmpty());
  }
}

TEST_F(WasmLoadEliminationReducerTest,
       WasmNonAliasingStructEscapesAcrossBranches) {
  wasm::StructType* struct_type = SetupModule(SharedFlag{false});
  wasm::WasmGlobal global{
      .type = wasm::ValueType::RefNull({0}, SharedFlag{false},
                                       wasm::RefTypeKind::kStruct),
      .mutability = true,
      .index_in_buffer = 0};
  const TSCallDescriptor* writing_call_desc = TSCallDescriptor::Create(
      Linkage::GetStubCallDescriptor(zone(), VoidDescriptor{}, 0,
                                     CallDescriptor::kNoFlags,
                                     Operator::kNoProperties),
      CanThrow{false}, LazyDeoptOnThrow{false}, zone());

  auto test = CreateFromGraph(
      base::VectorOf(
          {RegisterRepresentation::Tagged(), RegisterRepresentation::Word32()}),
      [struct_type, &global, writing_call_desc](auto& Asm) {
        V<WasmStructNullable> other =
            Asm.template GetParameter<WasmStructNullable>(0);
        V<Word32> cond = Asm.template GetParameter<Word32>(1);
        V<Word32> val = __ Word32Constant(10);

        V<WasmStruct> fresh = __ WasmAllocateStruct(
            Asm.template GetParameter<Map>(0), struct_type, {0});
        __ StructSet(fresh, val, struct_type, {0}, 0,
                     CheckForNull::kWithoutNullCheck, {},
                     WriteBarrierKind::kNoWriteBarrier,
                     StructSetOp::Kind::kInitialize);
        // Field 1 stays live across the field-0 invalidation below so
        // `fresh`'s `BaseData` is never emptied and `WritingCall` directly
        // tests `OnAliasingChange(fresh, false)` adding `fresh` to
        // `maybe_aliasing_bases_` at the merge.
        __ StructSet(fresh, val, struct_type, {0}, 1,
                     CheckForNull::kWithoutNullCheck, {},
                     WriteBarrierKind::kNoWriteBarrier,
                     StructSetOp::Kind::kInitialize);

        auto WritingCall = [&]() {
          __ Call(Asm.template GetParameter<Code>(0),
                  OptionalV<LazyFrameState>::Nullopt(), {}, writing_call_desc,
                  OpEffects().CanCallAnything());
        };

        V<Word32> if_after_set, else_after_set_and_call;
        IF (cond) {
          // Branch-local allocation whose keys are cleared before its aliasing
          // bit reverts when switching to `ELSE`.
          V<WasmStruct> local = __ WasmAllocateStruct(
              Asm.template GetParameter<Map>(0), struct_type, {0});
          __ StructSet(local, val, struct_type, {0}, 0,
                       CheckForNull::kWithoutNullCheck, {},
                       WriteBarrierKind::kNoWriteBarrier,
                       StructSetOp::Kind::kInitialize);

          // Escape `fresh` via `GlobalSet`.
          __ GlobalSet(Asm.template GetParameter<WasmTrustedInstanceData>(0),
                       fresh, &global);
          __ StructSet(other, __ Word32Constant(20), struct_type, {0}, 0,
                       CheckForNull::kWithNullCheck, {},
                       WriteBarrierKind::kNoWriteBarrier,
                       StructSetOp::Kind::kAssign);
          C(if_after_set) = V<Word32>::Cast(
              __ StructGet(fresh, struct_type, {0}, 0, true,
                           CheckForNull::kWithoutNullCheck, {}));
          // Re-store `val` so both branches agree on `fresh.0` at the merge.
          __ StructSet(fresh, val, struct_type, {0}, 0,
                       CheckForNull::kWithoutNullCheck, {},
                       WriteBarrierKind::kNoWriteBarrier,
                       StructSetOp::Kind::kAssign);
        } ELSE {
          // Rollback must restore `fresh` to non-aliasing, keeping `fresh.0`
          // valid across both maybe-aliasing stores and calls.
          __ StructSet(other, __ Word32Constant(30), struct_type, {0}, 0,
                       CheckForNull::kWithNullCheck, {},
                       WriteBarrierKind::kNoWriteBarrier,
                       StructSetOp::Kind::kAssign);
          WritingCall();
          C(else_after_set_and_call) = V<Word32>::Cast(
              __ StructGet(fresh, struct_type, {0}, 0, true,
                           CheckForNull::kWithoutNullCheck, {}));
        }
        V<Word32> branch_phi =
            __ Phi(base::VectorOf({if_after_set, else_after_set_and_call}),
                   RegisterRepresentation::Word32());

        // At the merge, `fresh.0 == val` and `fresh.1 == val`, while `fresh`
        // is now maybe-aliasing.
        V<Any> C(merged_before_set) =
            __ StructGet(fresh, struct_type, {0}, 0, true,
                         CheckForNull::kWithoutNullCheck, {});
        __ StructSet(other, __ Word32Constant(40), struct_type, {0}, 0,
                     CheckForNull::kWithNullCheck, {},
                     WriteBarrierKind::kNoWriteBarrier,
                     StructSetOp::Kind::kAssign);
        V<Any> C(merged_after_set) =
            __ StructGet(fresh, struct_type, {0}, 0, true,
                         CheckForNull::kWithoutNullCheck, {});

        // `fresh.1` is still active from before `IF (cond)`; `WritingCall`
        // must invalidate it via `maybe_aliasing_bases_`.
        WritingCall();
        V<Any> C(merged_after_call) =
            __ StructGet(fresh, struct_type, {0}, 1, true,
                         CheckForNull::kWithoutNullCheck, {});

        __ Return(
            __ Word32Constant(0),
            base::VectorOf<OpIndex>({branch_phi, merged_before_set,
                                     merged_after_set, merged_after_call}));
      },
      module_.get(),
      wasm::FunctionSig::Build(
          zone(),
          {wasm::kWasmI32, wasm::kWasmI32, wasm::kWasmI32, wasm::kWasmI32},
          {wasm::ValueType::Ref({0}, SharedFlag{false},
                                wasm::RefTypeKind::kStruct),
           wasm::kWasmI32}));

  test.Run<WasmLoadEliminationReducer>();

  EXPECT_NE(test.GetCapturedAs<StructGetOp>("if_after_set"), nullptr);
  EXPECT_NE(test.GetCapturedAs<StructGetOp>("merged_after_set"), nullptr);
  EXPECT_NE(test.GetCapturedAs<StructGetOp>("merged_after_call"), nullptr);
  if (!LATE_LOAD_ELIM_VERIFY) {
    EXPECT_TRUE(test.GetCapture("else_after_set_and_call").IsEmpty());
    EXPECT_TRUE(test.GetCapture("merged_before_set").IsEmpty());
  }
}

TEST_F(WasmLoadEliminationReducerTest,
       WasmSharedStructInvalidationAcrossBranches) {
  wasm::StructType* struct_type = SetupModule(SharedFlag{true});
  auto test = CreateFromGraph(
      base::VectorOf({RegisterRepresentation::Tagged(),
                      RegisterRepresentation::Tagged(),
                      RegisterRepresentation::WordPtr(),
                      RegisterRepresentation::Word32()}),
      [struct_type](auto& Asm) {
        V<WasmStructNullable> param =
            Asm.template GetParameter<WasmStructNullable>(0);
        V<WasmStructNullable> other =
            Asm.template GetParameter<WasmStructNullable>(1);
        V<WordPtr> raw_addr = Asm.template GetParameter<WordPtr>(2);
        V<Word32> cond = Asm.template GetParameter<Word32>(3);

        // Load both field 0 and field 1 so `mutable_shared_key_count == 2`.
        V<Word32> get0 = V<Word32>::Cast(MakeStructGet(Asm, struct_type));
        V<Word32> get1 =
            V<Word32>::Cast(__ StructGet(param, struct_type, {0}, 1, true,
                                         CheckForNull::kWithNullCheck, {}));

        auto AtomicStore = [&]() {
          __ Store(
              raw_addr, {}, __ Word32Constant(1),
              StoreOp::Kind::RawAligned().Atomic(AtomicMemoryOrder::kSeqCst),
              MemoryRepresentation::Int32(), WriteBarrierKind::kNoWriteBarrier,
              8);
        };

        V<Word32> if_get, else_before_atomic, else_after_atomic;
        IF (cond) {
          AtomicStore();
          C(if_get) = V<Word32>::Cast(MakeStructGet(Asm, struct_type));
        } ELSE {
          // Rollback restores both shared fields (`mutable_shared_key_count`
          // == 2). Store field 0 on a separate maybe-aliasing struct `other`
          // so `param`'s field 0 is invalidated (`2 -> 1`) without being
          // re-inserted on `param`; `param` must stay in
          // `mutable_shared_bases_` so `AtomicStore` still invalidates field 1.
          __ StructSet(other, __ Word32Constant(42), struct_type, {0}, 0,
                       CheckForNull::kWithNullCheck, {},
                       WriteBarrierKind::kNoWriteBarrier,
                       StructSetOp::Kind::kAssign);
          C(else_before_atomic) =
              V<Word32>::Cast(__ StructGet(param, struct_type, {0}, 1, true,
                                           CheckForNull::kWithNullCheck, {}));
          AtomicStore();
          C(else_after_atomic) =
              V<Word32>::Cast(__ StructGet(param, struct_type, {0}, 1, true,
                                           CheckForNull::kWithNullCheck, {}));
        }
        V<Word32> phi1 = __ Phi(base::VectorOf({if_get, else_before_atomic}),
                                RegisterRepresentation::Word32());
        V<Word32> phi2 = __ Phi(base::VectorOf({if_get, else_after_atomic}),
                                RegisterRepresentation::Word32());

        __ Return(__ Word32Constant(0),
                  base::VectorOf<OpIndex>({get0, get1, phi1, phi2}));
      },
      module_.get(),
      wasm::FunctionSig::Build(
          zone(),
          {wasm::kWasmI32, wasm::kWasmI32, wasm::kWasmI32, wasm::kWasmI32},
          {wasm::ValueType::Ref({0}, SharedFlag{true},
                                wasm::RefTypeKind::kStruct),
           wasm::ValueType::Ref({0}, SharedFlag{true},
                                wasm::RefTypeKind::kStruct),
           wasm::kWasmI64, wasm::kWasmI32}));

  test.Run<WasmLoadEliminationReducer>();

  EXPECT_NE(test.GetCapturedAs<StructGetOp>("if_get"), nullptr);
  EXPECT_NE(test.GetCapturedAs<StructGetOp>("else_after_atomic"), nullptr);
  if (!LATE_LOAD_ELIM_VERIFY) {
    EXPECT_TRUE(test.GetCapture("else_before_atomic").IsEmpty());
  }
}

#endif  // V8_ENABLE_WEBASSEMBLY

#undef C

#include "src/compiler/turboshaft/undef-assembler-macros.inc"

}  // namespace v8::internal::compiler::turboshaft
