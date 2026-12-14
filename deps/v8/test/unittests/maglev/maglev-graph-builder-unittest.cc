// Copyright 2025 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifdef V8_ENABLE_MAGLEV

#include "src/maglev/maglev-graph-builder.h"

#include "src/maglev/maglev-compilation-info.h"
#include "src/maglev/maglev-compiler.h"
#include "src/maglev/maglev-graph-labeller.h"
#include "src/maglev/maglev-ir-inl.h"
#include "src/maglev/maglev-ir.h"
#include "src/maglev/maglev-post-hoc-optimizations-processors.h"
#include "test/common/flag-utils.h"
#include "test/unittests/maglev/maglev-test.h"

namespace v8 {
namespace internal {
namespace maglev {

class MaglevGraphBuilderTest : public TestWithNativeContextAndZone {};

TEST_F(MaglevGraphBuilderTest, LoopEffectEpochComparison) {
  FlagScope<bool> allow_natives_syntax(&v8_flags.allow_natives_syntax, true);
  FlagScope<bool> non_eager_inlining(&v8_flags.maglev_non_eager_inlining, true);
  FlagScope<bool> optimistic_loops(&v8_flags.maglev_optimistic_peeled_loops,
                                   true);
  for (bool peeling : {false, true}) {
    FlagScope<bool> loop_peeling(&v8_flags.maglev_loop_peeling, peeling);
    for (bool has_effects : {false, true}) {
      HandleScope scope(isolate());
      std::string script = R"(
        function f(object, n) {
          let result = 0;
          for (let i = 0; i < n; ++i) {
            result += i;
      )";
      if (has_effects) script += "object.x = i;";
      script += R"(
          }
          return result;
        }
        %PrepareFunctionForOptimization(f);
        f({x: 0}, 10);
        (f)
      )";
      Handle<JSFunction> function = RunJS<JSFunction>(script.c_str());
      auto info = MaglevCompilationInfo::New(isolate(), function,
                                             BytecodeOffset::None());
      info->set_graph_labeller(new MaglevGraphLabeller());
      MaglevGraphLabellerScope graph_labeller_scope(info->graph_labeller());
      Graph* graph = Graph::New(info.get());
      compiler::CurrentHeapBrokerScope current_broker(info->broker());
      PersistentHandlesScope persistent_scope(isolate());
      MaglevGraphBuilder graph_builder(isolate()->AsLocalIsolate(),
                                       info->toplevel_compilation_unit(),
                                       graph);
      ASSERT_TRUE(graph_builder.Build());
      int loop_count = 0;
      for (BasicBlock* block : graph->blocks()) {
        if (!block->is_loop()) continue;
        ++loop_count;
        EXPECT_EQ(has_effects,
                  block->state()->AsLoopHeader()->loop_has_effects());
      }
      EXPECT_EQ(1, loop_count);
      persistent_scope.Detach();
    }
  }
}

template <typename T>
static T* getUniqueNode(Graph* graph) {
  T* target = nullptr;
  for (auto* block : graph->blocks()) {
    for (auto* node : block->nodes()) {
      if (node->Is<T>()) {
        CHECK_NULL(target);
        target = node->Cast<T>();
      }
    }
  }
  CHECK_NOT_NULL(target);
  return target;
}

template <typename T>
static int countNodes(Graph* graph) {
  int count = 0;
  for (BasicBlock* block : graph->blocks()) {
    for (Node* node : block->nodes()) {
      if (node->Is<T>()) {
        ++count;
      }
    }
  }
  return count;
}

TEST_F(MaglevGraphBuilderTest, TrailingArgumentsRemoval) {
  i::v8_flags.allow_natives_syntax.Set(true);
  for (bool strict : {true, false}) {
    HandleScope scope(isolate());
    std::string script;
    if (strict) {
      script += "'use strict'\n";
    }
    script += R"(
      function f(a, b) { return a + b; }
      function g(a, b, c, d) { return f(a, b, c, d); }
      %PrepareFunctionForOptimization(g);
      g(1, 2, 3, 4);
      (g)
    )";
    Handle<JSFunction> function = RunJS<JSFunction>(script.c_str());
    CHECK_EQ(strict, function->shared()->CanOnlyAccessFixedFormalParameters());
    auto info =
        MaglevCompilationInfo::New(isolate(), function, BytecodeOffset::None());
    Graph* graph = Graph::New(info.get());
    compiler::CurrentHeapBrokerScope current_broker(info->broker());
    PersistentHandlesScope persistent_scope(isolate());
    MaglevGraphBuilder graph_builder(isolate()->AsLocalIsolate(),
                                     info->toplevel_compilation_unit(), graph);
    CHECK(graph_builder.Build());
    CallKnownJSFunction* func = getUniqueNode<CallKnownJSFunction>(graph);
    CHECK_EQ(strict ? 2 : 4, func->num_args());
    auto callee = func->shared_function_info().object()->Name()->ToCString();
    CHECK_EQ(0, strcmp("f", callee.get()));
    persistent_scope.Detach();
  }
}

TEST_F(MaglevGraphBuilderTest, UnusedArgumentsRemoval) {
  i::v8_flags.allow_natives_syntax.Set(true);
  HandleScope scope(isolate());
  std::string script = R"(
      'use strict'
      function f(a, b) { return b; }
      function g(a, b) { return f(a, b); }
      %PrepareFunctionForOptimization(g);
      g(1, 2);
      (g)
    )";
  Handle<JSFunction> function = RunJS<JSFunction>(script.c_str());
  auto info =
      MaglevCompilationInfo::New(isolate(), function, BytecodeOffset::None());
  Graph* graph = Graph::New(info.get());
  compiler::CurrentHeapBrokerScope current_broker(info->broker());
  PersistentHandlesScope persistent_scope(isolate());
  MaglevGraphBuilder graph_builder(isolate()->AsLocalIsolate(),
                                   info->toplevel_compilation_unit(), graph);
  CHECK(graph_builder.Build());
  CallKnownJSFunction* func = getUniqueNode<CallKnownJSFunction>(graph);
  CHECK_EQ(2, func->num_args());
  auto callee = func->shared_function_info().object()->Name()->ToCString();
  CHECK_EQ(0, strcmp("f", callee.get()));
  // First arg has been eliminated.
  CHECK_EQ(func->arg(0).node()->Cast<RootConstant>()->index(),
           RootIndex::kOptimizedOut);
  persistent_scope.Detach();
}

// Regression test for the unused-parameter replacement loop bounding on
// `sizeof(unused_parameter_bits)` (== 4) instead of the highest set bit. An
// unused parameter at an index >= 4 must still be replaced by OptimizedOut.
TEST_F(MaglevGraphBuilderTest, UnusedArgumentsRemovalHighIndex) {
  i::v8_flags.allow_natives_syntax.Set(true);
  HandleScope scope(isolate());
  // The 6th parameter (index 5) is unused; all others are used.
  std::string script = R"(
      'use strict'
      function f(a, b, c, d, e, unused) { return a + b + c + d + e; }
      function g(a, b, c, d, e, h) { return f(a, b, c, d, e, h); }
      %PrepareFunctionForOptimization(g);
      g(1, 2, 3, 4, 5, 6);
      (g)
    )";
  Handle<JSFunction> function = RunJS<JSFunction>(script.c_str());
  auto info =
      MaglevCompilationInfo::New(isolate(), function, BytecodeOffset::None());
  Graph* graph = Graph::New(info.get());
  compiler::CurrentHeapBrokerScope current_broker(info->broker());
  PersistentHandlesScope persistent_scope(isolate());
  MaglevGraphBuilder graph_builder(isolate()->AsLocalIsolate(),
                                   info->toplevel_compilation_unit(), graph);
  CHECK(graph_builder.Build());
  CallKnownJSFunction* func = getUniqueNode<CallKnownJSFunction>(graph);
  // No trailing arguments to remove: all 6 are formal parameters.
  CHECK_EQ(6, func->num_args());
  auto callee = func->shared_function_info().object()->Name()->ToCString();
  CHECK_EQ(0, strcmp("f", callee.get()));
  // The unused parameter at index 5 must have been replaced.
  CHECK_EQ(func->arg(5).node()->Cast<RootConstant>()->index(),
           RootIndex::kOptimizedOut);
  persistent_scope.Detach();
}

// Regression test for the truncation path: when the callee is invoked with more
// arguments than it has formal parameters, the trailing arguments are dropped
// and unused parameters (including ones at high indices) must still be replaced
// by OptimizedOut, without indexing past the truncated argument list.
TEST_F(MaglevGraphBuilderTest, UnusedArgumentsRemovalWithTruncation) {
  i::v8_flags.allow_natives_syntax.Set(true);
  HandleScope scope(isolate());
  // `f` has 5 formal parameters; the 5th (index 4) is unused. It is called with
  // 6 arguments, so the call is truncated down to 5 arguments.
  std::string script = R"(
      'use strict'
      function f(a, b, c, d, unused) { return a + b + c + d; }
      function g(a, b, c, d, e, h) { return f(a, b, c, d, e, h); }
      %PrepareFunctionForOptimization(g);
      g(1, 2, 3, 4, 5, 6);
      (g)
    )";
  Handle<JSFunction> function = RunJS<JSFunction>(script.c_str());
  auto info =
      MaglevCompilationInfo::New(isolate(), function, BytecodeOffset::None());
  Graph* graph = Graph::New(info.get());
  compiler::CurrentHeapBrokerScope current_broker(info->broker());
  PersistentHandlesScope persistent_scope(isolate());
  MaglevGraphBuilder graph_builder(isolate()->AsLocalIsolate(),
                                   info->toplevel_compilation_unit(), graph);
  CHECK(graph_builder.Build());
  CallKnownJSFunction* func = getUniqueNode<CallKnownJSFunction>(graph);
  // The trailing 6th argument has been dropped, leaving the 5 formal params.
  CHECK_EQ(5, func->num_args());
  auto callee = func->shared_function_info().object()->Name()->ToCString();
  CHECK_EQ(0, strcmp("f", callee.get()));
  // The unused parameter at index 4 must have been replaced.
  CHECK_EQ(func->arg(4).node()->Cast<RootConstant>()->index(),
           RootIndex::kOptimizedOut);
  persistent_scope.Detach();
}

// Regression test for `unused_parameter_bits` being stored as a 31-bit pattern
// in a Smi: reading it back used to sign-extend bit 30 into the upper bits.
// With exactly 31 used-or-tracked parameters where the 31st parameter (index
// 30) is unused, the sign extension would incorrectly mark the 32nd parameter
// (index 31) as unused and replace it with OptimizedOut.
TEST_F(MaglevGraphBuilderTest, UnusedArgumentsRemovalSignExtension) {
  i::v8_flags.allow_natives_syntax.Set(true);
  HandleScope scope(isolate());
  // `f` has 32 parameters. Only the last one (index 31) is used; all of the
  // first 31 parameters (indices 0..30) are unused, yielding unused-parameter
  // bits of 0x7FFFFFFF. The used parameter at index 31 must NOT be replaced.
  std::string script = R"(
      'use strict'
      function f(p0, p1, p2, p3, p4, p5, p6, p7, p8, p9, p10, p11, p12, p13,
                 p14, p15, p16, p17, p18, p19, p20, p21, p22, p23, p24, p25,
                 p26, p27, p28, p29, p30, p31) {
        return p31;
      }
      function g() {
        return f(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17,
                 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31);
      }
      %PrepareFunctionForOptimization(g);
      g();
      (g)
    )";
  Handle<JSFunction> function = RunJS<JSFunction>(script.c_str());
  auto info =
      MaglevCompilationInfo::New(isolate(), function, BytecodeOffset::None());
  Graph* graph = Graph::New(info.get());
  compiler::CurrentHeapBrokerScope current_broker(info->broker());
  PersistentHandlesScope persistent_scope(isolate());
  MaglevGraphBuilder graph_builder(isolate()->AsLocalIsolate(),
                                   info->toplevel_compilation_unit(), graph);
  CHECK(graph_builder.Build());
  CallKnownJSFunction* func = getUniqueNode<CallKnownJSFunction>(graph);
  CHECK_EQ(32, func->num_args());
  auto callee = func->shared_function_info().object()->Name()->ToCString();
  CHECK_EQ(0, strcmp("f", callee.get()));
  // The used parameter at index 31 must NOT have been replaced.
  RootConstant* arg31 = func->arg(31).node()->TryCast<RootConstant>();
  CHECK(arg31 == nullptr || arg31->index() != RootIndex::kOptimizedOut);
  // The unused parameter at index 30 must have been replaced.
  CHECK_EQ(func->arg(30).node()->Cast<RootConstant>()->index(),
           RootIndex::kOptimizedOut);
  persistent_scope.Detach();
}

TEST_F(MaglevGraphBuilderTest, OldInlinedAllocationFoldingAndWriteBarriers) {
  FlagScope<bool> allow_natives_syntax(&v8_flags.allow_natives_syntax, true);
  HandleScope scope(isolate());
  Handle<JSFunction> function = RunJS<JSFunction>(R"(
      function f() { return {}; }
      %PrepareFunctionForOptimization(f);
      f();
      (f)
    )");
  auto info =
      MaglevCompilationInfo::New(isolate(), function, BytecodeOffset::None());
  Graph* graph = Graph::New(info.get());
  compiler::CurrentHeapBrokerScope current_broker(info->broker());
  info->broker()->AttachLocalIsolateForMaglev(info.get(),
                                              isolate()->AsLocalIsolate());
  MaglevGraphBuilder graph_builder(isolate()->AsLocalIsolate(),
                                   info->toplevel_compilation_unit(), graph);
  CHECK(graph_builder.Build());

  compiler::MapRef object_map = getUniqueNode<StoreMap>(graph)->map();
  BasicBlock* block = graph->blocks().back();
  block->nodes().clear();
  graph_builder.set_current_block(block);

  auto allocate = [&](AllocationType type) {
    return graph_builder
        .BuildInlinedAllocation(graph_builder.CreateJSObject(object_map), type)
        .value()
        ->Cast<Allocation>();
  };

  Allocation* young_1 = allocate(AllocationType::kYoung);
  Allocation* young_2 = allocate(AllocationType::kYoung);
  EXPECT_EQ(young_1->allocation_type(), AllocationType::kYoung);
  EXPECT_EQ(young_2->allocation_type(), AllocationType::kYoung);

  Allocation* old_1 = allocate(AllocationType::kOld);
  Allocation* old_2 = allocate(AllocationType::kOld);
  EXPECT_EQ(old_1->allocation_type(), AllocationType::kOld);
  EXPECT_EQ(old_2->allocation_type(), AllocationType::kOld);

  graph_builder.FlushNodesToBlock();
  // Mark allocations analyzed, escaped, and used (normally done by
  // AnyUseMarkingProcessor) so AllocationFoldingProcessor folds them.
  for (Allocation* alloc : {young_1, young_2, old_1, old_2}) {
    alloc->ForceEscaping();
    alloc->add_use();
    alloc->SetEscaped();
  }
  GraphProcessor<AllocationFoldingProcessor> folder;
  folder.ProcessGraph(graph);

  // Straight-line same-space allocations fold via SubAllocation; changing
  // from kYoung to kOld starts a new reserving head.
  EXPECT_TRUE(young_1->Is<Allocation>());
  EXPECT_EQ(young_1->bump_size(), static_cast<int>(young_1->size() * 2));
  EXPECT_TRUE(young_2->Is<SubAllocation>());
  EXPECT_EQ(young_2->Cast<SubAllocation>()->BaseAllocationInput().node(),
            young_1);

  EXPECT_TRUE(old_1->Is<Allocation>());
  EXPECT_EQ(old_1->bump_size(), static_cast<int>(old_1->size() * 2));
  EXPECT_TRUE(old_2->Is<SubAllocation>());
  EXPECT_EQ(old_2->Cast<SubAllocation>()->BaseAllocationInput().node(), old_1);

  int store_map_count = 0;
  for (Node* node : block->nodes()) {
    if (StoreMap* store_map = node->TryCast<StoreMap>()) {
      ++store_map_count;
      EXPECT_EQ(store_map->ValueInput().node() == young_1 ||
                    store_map->ValueInput().node() == young_2,
                store_map->NoWriteBarrier());
    }
  }
  EXPECT_EQ(4, store_map_count);
  info->broker()->DetachLocalIsolateForMaglev(info.get());
}

TEST_F(MaglevGraphBuilderTest, ConstructNodesHaveJSReceiverStaticType) {
  FlagScope<bool> allow_natives_syntax(&v8_flags.allow_natives_syntax, true);
  FlagScope<bool> non_eager_inlining(&v8_flags.maglev_non_eager_inlining,
                                     false);

  auto BuildGraphFor = [&](const char* script) {
    Handle<JSFunction> function = RunJS<JSFunction>(script);
    std::unique_ptr<MaglevCompilationInfo> info =
        MaglevCompilationInfo::New(isolate(), function, BytecodeOffset::None());
    info->broker()->AttachLocalIsolateForMaglev(info.get(),
                                                isolate()->AsLocalIsolate());
    Graph* graph = Graph::New(info.get());
    compiler::CurrentHeapBrokerScope current_broker(info->broker());
    MaglevGraphBuilder graph_builder(isolate()->AsLocalIsolate(),
                                     info->toplevel_compilation_unit(), graph);
    CHECK(graph_builder.Build());
    info->broker()->DetachLocalIsolateForMaglev(info.get());
    return std::make_pair(std::move(info), graph);
  };

  {
    HandleScope scope(isolate());
    auto [info, graph] = BuildGraphFor(R"(
      class A {}
      class B {}
      class Base1 {
        constructor(ctor) { return new ctor(); }
      }
      function f1(ctor) { return new Base1(ctor); }
      %PrepareFunctionForOptimization(Base1);
      %PrepareFunctionForOptimization(f1);
      f1(A);
      f1(B);
      (f1)
    )");
    CHECK_EQ(1, countNodes<Construct>(graph));
    CHECK_EQ(0, countNodes<CheckConstructResult>(graph));
  }

  {
    HandleScope scope(isolate());
    auto [info, graph] = BuildGraphFor(R"(
      class Base2 {
        constructor(ctor, arr) { return new ctor(...arr); }
      }
      function f2(ctor, arr) { return new Base2(ctor, arr); }
      %PrepareFunctionForOptimization(Base2);
      %PrepareFunctionForOptimization(f2);
      f2(A, [1]);
      f2(B, [1, 2]);
      (f2)
    )");
    CHECK_EQ(1, countNodes<ConstructWithSpread>(graph));
    CHECK_EQ(0, countNodes<CheckConstructResult>(graph));
  }

  {
    HandleScope scope(isolate());
    auto [info, graph] = BuildGraphFor(R"(
      class Base3 {
        constructor(ctor, args) { return new ctor(...args); }
      }
      function f3(ctor, ...args) { return new Base3(ctor, args); }
      %PrepareFunctionForOptimization(Base3);
      %PrepareFunctionForOptimization(f3);
      f3(A, 1);
      f3(B, 1, 2);
      (f3)
    )");
    CHECK_EQ(1, countNodes<ConstructForwardVarargs>(graph));
    CHECK_EQ(0, countNodes<CheckConstructResult>(graph));
  }
}

TEST_F(MaglevGraphBuilderTest, ConsStringMapCanonicalizesInputs) {
  FlagScope<bool> allow_natives_syntax(&v8_flags.allow_natives_syntax, true);
  FlagScope<bool> cons_string_elision(&v8_flags.maglev_cons_string_elision,
                                      true);
  HandleScope scope(isolate());
  Handle<JSFunction> function = RunJS<JSFunction>(R"(
      function f(s) { return s + "0123456789abc"; }
      %PrepareFunctionForOptimization(f);
      f("hello");
      (f)
    )");
  std::unique_ptr<MaglevCompilationInfo> info =
      MaglevCompilationInfo::New(isolate(), function, BytecodeOffset::None());
  info->broker()->AttachLocalIsolateForMaglev(info.get(),
                                              isolate()->AsLocalIsolate());
  Graph* graph = Graph::New(info.get());
  compiler::CurrentHeapBrokerScope current_broker(info->broker());
  MaglevGraphBuilder graph_builder(isolate()->AsLocalIsolate(),
                                   info->toplevel_compilation_unit(), graph);
  CHECK(graph_builder.Build());
  info->broker()->DetachLocalIsolateForMaglev(info.get());

  ConsStringMap* map_node = getUniqueNode<ConsStringMap>(graph);
  ASSERT_TRUE(map_node->LeftInput().node()->Is<RootConstant>());
  EXPECT_EQ(RootIndex::kConsOneByteStringMap,
            map_node->LeftInput().node()->Cast<RootConstant>()->index());
  EXPECT_FALSE(map_node->RightInput().node()->Is<RootConstant>());
}

TEST_F(MaglevGraphBuilderTest, CallSelfRequiresMatchingFeedbackCell) {
  FlagScope<bool> allow_natives_syntax(&v8_flags.allow_natives_syntax, true);
  FlagScope<bool> maglev(&v8_flags.maglev, true);
  FlagScope<bool> turbofan(&v8_flags.turbofan, false);
  FlagScope<bool> non_eager_inlining(&v8_flags.maglev_non_eager_inlining,
                                     false);

  auto BuildGraphFor = [&](const char* script) {
    Handle<JSFunction> function = RunJS<JSFunction>(script);
    std::unique_ptr<MaglevCompilationInfo> info =
        MaglevCompilationInfo::New(isolate(), function, BytecodeOffset::None());
    info->broker()->AttachLocalIsolateForMaglev(info.get(),
                                                isolate()->AsLocalIsolate());
    Graph* graph = Graph::New(info.get());
    compiler::CurrentHeapBrokerScope current_broker(info->broker());
    MaglevGraphBuilder graph_builder(isolate()->AsLocalIsolate(),
                                     info->toplevel_compilation_unit(), graph);
    CHECK(graph_builder.Build());
    info->broker()->DetachLocalIsolateForMaglev(info.get());
    return std::make_pair(std::move(info), graph);
  };

  // Distinct FeedbackCells sharing a SharedFunctionInfo (!context-specialized)
  // must emit CallKnownJSFunction rather than CallSelf.
  {
    HandleScope scope(isolate());
    auto [info, graph] = BuildGraphFor(R"(
      (() => {
        class DerivedFunction extends Function {}
        const body = `return function rec(call_other, x) {
          if (call_other) return target(false, x);
          return x + 1;
        };`;
        const make1 = new DerivedFunction("target", body);
        const make2 = new DerivedFunction("target", body);
        const unused2 = make2(null);
        const f2 = make2(null);
        const unused1 = make1(null);
        const f1 = make1(f2);
        %PrepareFunctionForOptimization(f1);
        f1(true, 0);
        f1(false, 1);
        return f1;
      })()
    )");
    EXPECT_FALSE(info->specialize_to_function_context());
    EXPECT_EQ(0, countNodes<CallSelf>(graph));
    EXPECT_EQ(1, countNodes<CallKnownJSFunction>(graph));
  }

  // Sibling closures sharing the same FeedbackCell (!context-specialized)
  // continue to emit CallSelf.
  {
    HandleScope scope(isolate());
    auto [info, graph] = BuildGraphFor(R"(
      (() => {
        class DerivedFunction extends Function {}
        const body = `return function rec(call_other, x) {
          if (call_other) return target(false, x);
          return x + 1;
        };`;
        const make1 = new DerivedFunction("target", body);
        const sibling = make1(null);
        const f1 = make1(sibling);
        %PrepareFunctionForOptimization(f1);
        f1(true, 0);
        f1(false, 1);
        return f1;
      })()
    )");
    EXPECT_FALSE(info->specialize_to_function_context());
    EXPECT_EQ(1, countNodes<CallSelf>(graph));
    EXPECT_EQ(0, countNodes<CallKnownJSFunction>(graph));
  }

  // Context-specialized single-closure self-recursion emits CallSelf, whereas
  // calling a distinct closure sharing SharedFunctionInfo emits
  // CallKnownJSFunction.
  {
    HandleScope scope(isolate());
    auto [info, graph] = BuildGraphFor(R"(
      (() => {
        function makeSelf(base) {
          return function selfRec(n) {
            if (n > 0) return selfRec(n - 1);
            return base + 1;
          };
        }
        const f1 = makeSelf(10);
        %PrepareFunctionForOptimization(f1);
        f1(1);
        return f1;
      })()
    )");
    if (v8_flags.maglev_function_context_specialization) {
      EXPECT_TRUE(info->specialize_to_function_context());
    }
    EXPECT_EQ(1, countNodes<CallSelf>(graph));
    EXPECT_EQ(0, countNodes<CallKnownJSFunction>(graph));
  }

  {
    HandleScope scope(isolate());
    auto [info, graph] = BuildGraphFor(R"(
      (() => {
        class DerivedFunction extends Function {}
        const body = `return function rec(call_other, x) {
          if (call_other) return target(false, x);
          return x + 1;
        };`;
        const make1 = new DerivedFunction("target", body);
        const make2 = new DerivedFunction("target", body);
        const f2 = make2(null);
        const f1 = make1(f2);
        %PrepareFunctionForOptimization(f1);
        f1(true, 0);
        f1(false, 1);
        return f1;
      })()
    )");
    if (v8_flags.maglev_function_context_specialization) {
      EXPECT_TRUE(info->specialize_to_function_context());
    }
    EXPECT_EQ(0, countNodes<CallSelf>(graph));
    EXPECT_EQ(1, countNodes<CallKnownJSFunction>(graph));
  }
}

}  // namespace maglev
}  // namespace internal
}  // namespace v8

#endif  // V8_ENABLE_MAGLEV
