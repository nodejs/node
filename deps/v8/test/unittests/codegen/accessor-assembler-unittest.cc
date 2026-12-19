// Copyright 2016 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/ic/accessor-assembler.h"

#include <sstream>
#include <vector>

#include "src/base/utils/random-number-generator.h"
#include "src/ic/handler-configuration-inl.h"
#include "src/ic/stub-cache.h"
#include "src/objects/data-handler-inl.h"
#include "src/objects/objects-inl.h"
#include "src/objects/smi.h"
#include "test/common/code-assembler-tester.h"
#include "test/unittests/compiler/function-tester.h"
#include "test/unittests/test-utils.h"

namespace v8 {
namespace internal {
namespace accessor_assembler_unittest {

#include "src/codegen/define-code-stub-assembler-macros.inc"

namespace {

using compiler::CodeAssemblerTester;
using compiler::FunctionTester;

using AccessorAssemblerTest = TestWithNativeContext;

void TestStubCacheOffsetCalculation(Isolate* isolate, StubCache::Table table) {
  const int kNumParams = 2;
  CodeAssemblerTester data(isolate, JSParameterCount(kNumParams));
  AccessorAssembler m(data.state());

  {
    auto name = m.Parameter<Name>(1);
    auto map = m.Parameter<Map>(2);
    TNode<IntPtrT> primary_offset =
        m.StubCachePrimaryOffsetForTesting(name, map);
    TNode<IntPtrT> result;
    if (table == StubCache::kPrimary) {
      result = primary_offset;
    } else {
      CHECK_EQ(StubCache::kSecondary, table);
      result = m.StubCacheSecondaryOffsetForTesting(name, map);
    }
    m.Return(m.SmiTag(result));
  }

  DirectHandle<Code> code = data.GenerateCode();
  FunctionTester ft(isolate, code, kNumParams);

  Factory* factory = isolate->factory();
  Handle<Name> names[] = {
      factory->NewSymbol(),
      factory->InternalizeUtf8String("a"),
      factory->InternalizeUtf8String("bb"),
      factory->InternalizeUtf8String("ccc"),
      factory->NewPrivateSymbol(),
      factory->InternalizeUtf8String("dddd"),
      factory->InternalizeUtf8String("eeeee"),
      factory->InternalizeUtf8String("name"),
      factory->NewSymbol(),
      factory->NewPrivateSymbol(),
  };

  Handle<Map> maps[] = {
      factory->cell_map(),     Map::Create(isolate, 0),
      factory->meta_map(),     factory->instruction_stream_map(),
      Map::Create(isolate, 0), factory->hash_table_map(),
      factory->symbol_map(),   factory->seq_two_byte_string_map(),
      Map::Create(isolate, 0), factory->sloppy_arguments_elements_map(),
  };

  for (size_t name_index = 0; name_index < arraysize(names); name_index++) {
    Handle<Name> name = names[name_index];
    for (size_t map_index = 0; map_index < arraysize(maps); map_index++) {
      Handle<Map> map = maps[map_index];

      int expected_result;
      {
        int primary_offset = StubCache::PrimaryOffsetForTesting(*name, *map);
        if (table == StubCache::kPrimary) {
          expected_result = primary_offset;
        } else {
          expected_result = StubCache::SecondaryOffsetForTesting(*name, *map);
        }
      }
      DirectHandle<Object> result = ft.Call(name, map).ToHandleChecked();

      Tagged<Smi> expected = Smi::FromInt(expected_result & Smi::kMaxValue);
      CHECK_EQ(expected, Cast<Smi>(*result));
    }
  }
}

TEST_F(AccessorAssemblerTest, StubCachePrimaryOffset) {
  TestStubCacheOffsetCalculation(i_isolate(), StubCache::kPrimary);
}

TEST_F(AccessorAssemblerTest, StubCacheSecondaryOffset) {
  TestStubCacheOffsetCalculation(i_isolate(), StubCache::kSecondary);
}

// Here we create a dummy handler object. With pointer compression, it is
// important that this lives in the regular cage (not the code cage), as
// we will store such objects to the StubCache which expects it to be so.
Handle<DataHandler> CreateDummyHandler(Isolate* isolate) {
  Handle<DataHandler> result =
      isolate->factory()->NewLoadHandler(1, AllocationType::kOld);
  result->set_smi_handler(Smi::zero());
  result->set_validity_cell(Smi::zero());
  result->set_data1(Smi::zero());
  return result;
}

TEST_F(AccessorAssemblerTest, BasicStubCache) {
  Isolate* isolate = i_isolate();
  HandleScope scope(isolate);
  StubCache stub_cache(isolate);
  stub_cache.Clear();

  DirectHandle<Name> name = isolate->factory()->InternalizeUtf8String("x");
  DirectHandle<Map> map = Map::Create(isolate, 0);
  DirectHandle<DataHandler> handler = CreateDummyHandler(isolate);

  // Ensure that GC does not happen because from now on we are going to fill our
  // own stub cache instance with raw values.
  DisallowGarbageCollection no_gc;

  stub_cache.Set(*name, *map, *handler);
  Tagged<MaybeObject> result = stub_cache.Get(*name, *map);
  CHECK_EQ((*handler).ptr(), result.ptr());
}

TEST_F(AccessorAssemblerTest, TryProbeStubCache) {
  using Label = CodeStubAssembler::Label;
  Isolate* isolate = i_isolate();
  const int kNumParams = 3;
  CodeAssemblerTester data(isolate, JSParameterCount(kNumParams));
  AccessorAssembler m(data.state());

  StubCache stub_cache(isolate);
  stub_cache.Clear();

  {
    auto receiver = m.Parameter<JSObject>(1);
    auto name = m.Parameter<Name>(2);
    TNode<MaybeObject> expected_handler = m.UncheckedParameter<MaybeObject>(3);

    Label passed(&m), failed(&m);

    CodeStubAssembler::TVariable<MaybeObject> var_handler(&m);
    Label if_handler(&m), if_miss(&m);

    TNode<Map> receiver_map = m.LoadMap(receiver);
    m.TryProbeStubCache(&stub_cache, receiver, receiver_map, name, &if_handler,
                        &var_handler, &if_miss);
    m.BIND(&if_handler);
    m.Branch(m.TaggedEqual(expected_handler, var_handler.value()), &passed,
             &failed);

    m.BIND(&if_miss);
    m.Branch(m.TaggedEqual(expected_handler, m.SmiConstant(0)), &passed,
             &failed);

    m.BIND(&passed);
    m.Return(m.BooleanConstant(true));

    m.BIND(&failed);
    m.Return(m.BooleanConstant(false));
  }

  DirectHandle<Code> code = data.GenerateCode();
  FunctionTester ft(isolate, code, kNumParams);

  std::vector<Handle<Name>> names;
  std::vector<Handle<JSObject>> receivers;
  std::vector<Handle<Object>> handlers;

  base::RandomNumberGenerator rand_gen(v8_flags.random_seed);

  Factory* factory = isolate->factory();

  // Generate some number of names.
  for (int i = 0; i < StubCache::kPrimaryTableSize / 7; i++) {
    Handle<Name> name;
    switch (rand_gen.NextInt(3)) {
      case 0: {
        // Generate string.
        std::stringstream ss;
        ss << "s" << std::hex
           << (rand_gen.NextInt(Smi::kMaxValue) % StubCache::kPrimaryTableSize)
           << std::dec;
        name = factory->InternalizeUtf8String(ss.str().c_str());
        break;
      }
      case 1: {
        // Generate number string.
        std::stringstream ss;
        ss << (rand_gen.NextInt(Smi::kMaxValue) % StubCache::kPrimaryTableSize);
        name = factory->InternalizeUtf8String(ss.str().c_str());
        break;
      }
      case 2: {
        // Generate symbol.
        name = factory->NewSymbol();
        break;
      }
      default:
        UNREACHABLE();
    }
    names.push_back(name);
  }

  // Generate some number of receiver maps and receivers.
  for (int i = 0; i < StubCache::kSecondaryTableSize / 2; i++) {
    DirectHandle<Map> map = Map::Create(isolate, 0);
    receivers.push_back(factory->NewJSObjectFromMap(map));
  }

  // Generate some number of handlers.
  for (int i = 0; i < 30; i++) {
    handlers.push_back(CreateDummyHandler(isolate));
  }

  // Ensure that GC does not happen because from now on we are going to fill our
  // own stub cache instance with raw values.
  DisallowGarbageCollection no_gc;

  // Populate {stub_cache}.
  const int N = StubCache::kPrimaryTableSize + StubCache::kSecondaryTableSize;
  for (int i = 0; i < N; i++) {
    int index = rand_gen.NextInt();
    DirectHandle<Name> name = names[index % names.size()];
    DirectHandle<JSObject> receiver = receivers[index % receivers.size()];
    DirectHandle<Object> handler = handlers[index % handlers.size()];
    stub_cache.Set(*name, receiver->map(), *handler);
  }

  // Perform some queries.
  bool queried_existing = false;
  bool queried_non_existing = false;
  for (int i = 0; i < N; i++) {
    int index = rand_gen.NextInt();
    Handle<Name> name = names[index % names.size()];
    Handle<JSObject> receiver = receivers[index % receivers.size()];
    Tagged<MaybeObject> handler = stub_cache.Get(*name, receiver->map());
    if (handler.ptr() == kNullAddress) {
      queried_non_existing = true;
    } else {
      queried_existing = true;
    }

    Handle<Object> expected_handler(handler.GetHeapObjectOrSmi(), isolate);
    ft.CheckTrue(receiver, name, expected_handler);
  }

  for (int i = 0; i < N; i++) {
    int index1 = rand_gen.NextInt();
    int index2 = rand_gen.NextInt();
    Handle<Name> name = names[index1 % names.size()];
    Handle<JSObject> receiver = receivers[index2 % receivers.size()];
    Tagged<MaybeObject> handler = stub_cache.Get(*name, receiver->map());
    if (handler.ptr() == kNullAddress) {
      queried_non_existing = true;
    } else {
      queried_existing = true;
    }

    Handle<Object> expected_handler(handler.GetHeapObjectOrSmi(), isolate);
    ft.CheckTrue(receiver, name, expected_handler);
  }
  // Ensure we performed both kind of queries.
  CHECK(queried_existing && queried_non_existing);
}

TEST_F(AccessorAssemblerTest, TryProbeStubCacheInline) {
  using Label = CodeStubAssembler::Label;
  Isolate* isolate = i_isolate();
  const int kNumParams = 2;
  CodeAssemblerTester data(isolate, JSParameterCount(kNumParams));
  AccessorAssembler m(data.state());

  StubCache stub_cache(isolate);
  stub_cache.Clear();

  // Returns:
  //   - var_inline_value on valid inline HeapObject hit
  //   - Smi(1) on normal Smi handler hit
  //   - Smi(2) on normal non-Smi handler hit
  //   - Smi(0) on miss (including invalidated validity cell)
  {
    auto receiver = m.Parameter<JSObject>(1);
    auto name = m.Parameter<Name>(2);

    CodeStubAssembler::TVariable<MaybeObject> var_handler(&m);
    CodeStubAssembler::TVariable<JSAnyNotSmi> var_inline_value(&m);
    Label if_handler(&m, &var_handler), if_inline(&m, &var_inline_value),
        if_miss(&m);

    TNode<Map> receiver_map = m.LoadMap(receiver);
    m.TryProbeStubCache(&stub_cache, receiver, receiver_map, name, &if_handler,
                        &var_handler, &if_miss, &if_inline, &var_inline_value);

    m.BIND(&if_inline);
    m.Return(var_inline_value.value());

    m.BIND(&if_handler);
    m.Return(m.Select<Smi>(
        m.TaggedIsSmi(var_handler.value()), [&] { return m.SmiConstant(1); },
        [&] { return m.SmiConstant(2); }));

    m.BIND(&if_miss);
    m.Return(m.SmiConstant(0));
  }

  DirectHandle<Code> code = data.GenerateCode();
  FunctionTester ft(isolate, code, kNumParams);

  Factory* factory = isolate->factory();
  Handle<Name> name1 = factory->InternalizeUtf8String("inline_prop");
  Handle<Name> name2 = factory->InternalizeUtf8String("handler_prop");
  Handle<Name> name3 = factory->InternalizeUtf8String("const_prop");
  Handle<Name> name4 = factory->InternalizeUtf8String("smi_handler_prop");

  Handle<JSObject> receiver =
      factory->NewJSObject(isolate->object_function(), AllocationType::kOld);
  Handle<HeapObject> old_constant =
      factory->NewJSObject(isolate->object_function(), AllocationType::kOld);
  Handle<Cell> cell1 = factory->NewCell(Smi::zero());
  Handle<Cell> cell2 = factory->NewCell(Smi::zero());
  Handle<Cell> fresh_cell = factory->NewCell(Smi::zero());
  Handle<Cell> c_cell = factory->NewCell(Smi::zero());
  Handle<Object> handler = CreateDummyHandler(isolate);
  Tagged<Smi> smi_handler = LoadHandler::LoadField(
      JSObject::kHeaderSize / kTaggedSize, true, false, InternalIndex(0));

  // Pre-allocate a pool of candidate names before entering
  // DisallowGarbageCollection. PrimaryOffset/SecondaryOffset depend on object
  // addresses, so we select a colliding triple inside the no-GC scope below.
  // By the pigeonhole principle, 2 * kPrimaryTableSize + 1 names guarantee at
  // least one primary bucket with >= 3 entries.
  const int kNumCandidates = 2 * StubCache::kPrimaryTableSize + 1;
  std::vector<Handle<Name>> candidates;
  candidates.reserve(kNumCandidates);
  for (int i = 0; i < kNumCandidates; ++i) {
    std::string s = "collide_" + std::to_string(i);
    candidates.push_back(factory->InternalizeUtf8String(s.c_str()));
  }

  // Ensure that GC does not happen while our stack-local stub cache holds raw
  // pointers or while computing address-dependent table offsets.
  DisallowGarbageCollection no_gc;

  std::vector<Handle<Name>> colliding;
  std::vector<std::vector<Handle<Name>>> buckets(StubCache::kPrimaryTableSize);
  Tagged<Map> receiver_map = receiver->map();
  for (Handle<Name> candidate : candidates) {
    int bucket = StubCache::PrimaryOffsetForTesting(*candidate, receiver_map) >>
                 StubCache::kCacheIndexShift;
    auto& entries = buckets[bucket];
    if (entries.size() == 1 &&
        StubCache::SecondaryOffsetForTesting(*candidate, receiver_map) ==
            StubCache::SecondaryOffsetForTesting(*entries[0], receiver_map)) {
      continue;
    }
    entries.push_back(candidate);
    if (entries.size() == 3) {
      colliding = entries;
      break;
    }
  }
  CHECK_EQ(colliding.size(), 3u);

  stub_cache.Set(*name1, receiver->map(),
                 ReadOnlyRoots(isolate).undefined_value(), *cell1);
  stub_cache.Set(*name2, receiver->map(), *handler);
  stub_cache.Set(*name3, receiver->map(), *old_constant, *cell2);
  stub_cache.Set(*name4, receiver->map(), smi_handler);

  CHECK(stub_cache.Get(*name1, receiver->map()).ptr() == kNullAddress);
  CHECK_EQ((*handler).ptr(), stub_cache.Get(*name2, receiver->map()).ptr());
  CHECK(stub_cache.Get(*name3, receiver->map()).ptr() == kNullAddress);
  CHECK_EQ(Tagged<MaybeObject>(smi_handler),
           stub_cache.Get(*name4, receiver->map()));

  // Inline hits return the inline JSAnyNotSmi directly; Smi handler returns
  // Smi(1); non-Smi handler returns Smi(2).
  CHECK_EQ(ReadOnlyRoots(isolate).undefined_value(),
           *ft.Call(receiver, name1).ToHandleChecked());
  CHECK_EQ(Smi::FromInt(2), *ft.Call(receiver, name2).ToHandleChecked());
  CHECK_EQ(*old_constant, *ft.Call(receiver, name3).ToHandleChecked());
  CHECK_EQ(Smi::FromInt(1), *ft.Call(receiver, name4).ToHandleChecked());

  // Invalidating cell1 invalidates name1 without affecting either normal
  // handler entries (name2/name4) or unrelated inline entries (name3).
  cell1->set_maybe_value(Map::kPrototypeChainInvalid, SKIP_WRITE_BARRIER);
  CHECK_EQ(Smi::FromInt(0), *ft.Call(receiver, name1).ToHandleChecked());
  CHECK_EQ(Smi::FromInt(2), *ft.Call(receiver, name2).ToHandleChecked());
  CHECK_EQ(*old_constant, *ft.Call(receiver, name3).ToHandleChecked());
  CHECK_EQ(Smi::FromInt(1), *ft.Call(receiver, name4).ToHandleChecked());

  // Re-populating with a fresh valid cell restores inline hits.
  stub_cache.Set(*name1, receiver->map(), *old_constant, *fresh_cell);
  CHECK_EQ(*old_constant, *ft.Call(receiver, name1).ToHandleChecked());

  // Verify primary -> secondary retirement and skipping retirement of
  // invalidated inline entries.
  stub_cache.Clear();
  stub_cache.Set(*colliding[0], receiver->map(), smi_handler);
  stub_cache.Set(*colliding[1], receiver->map(), *old_constant, *c_cell);
  CHECK_EQ(Smi::FromInt(1), *ft.Call(receiver, colliding[0]).ToHandleChecked());
  CHECK_EQ(*old_constant, *ft.Call(receiver, colliding[1]).ToHandleChecked());

  // Invalidate primary (colliding[1]), then insert colliding[2]: should
  // overwrite invalidated primary without retiring it to secondary.
  c_cell->set_maybe_value(Map::kPrototypeChainInvalid, SKIP_WRITE_BARRIER);
  stub_cache.Set(*colliding[2], receiver->map(), *handler);
  int c1_secondary_idx =
      StubCache::SecondaryOffsetForTesting(*colliding[1], receiver->map()) >>
      StubCache::kCacheIndexShift;
  CHECK(stub_cache.first_entry(StubCache::kSecondary)[c1_secondary_idx]
            .key.IsSmi());
  CHECK_EQ(Smi::FromInt(1), *ft.Call(receiver, colliding[0]).ToHandleChecked());
  CHECK_EQ(Smi::FromInt(0), *ft.Call(receiver, colliding[1]).ToHandleChecked());
  CHECK_EQ(Smi::FromInt(2), *ft.Call(receiver, colliding[2]).ToHandleChecked());
}

}  // namespace

#include "src/codegen/undef-code-stub-assembler-macros.inc"

}  // namespace accessor_assembler_unittest
}  // namespace internal
}  // namespace v8
