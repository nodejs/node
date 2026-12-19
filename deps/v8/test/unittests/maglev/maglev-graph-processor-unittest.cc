// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifdef V8_ENABLE_MAGLEV

#include "src/maglev/maglev-graph-processor.h"

#include <vector>

#include "src/maglev/maglev-compilation-info.h"
#include "src/maglev/maglev-graph-builder.h"
#include "src/maglev/maglev-graph-optimizer.h"
#include "src/maglev/maglev-ir-inl.h"
#include "src/maglev/maglev-ir.h"
#include "src/maglev/maglev-reducer-inl.h"
#include "test/common/flag-utils.h"
#include "test/unittests/maglev/maglev-test.h"

namespace v8 {
namespace internal {
namespace maglev {

class MaglevGraphProcessorTest : public TestWithNativeContextAndZone {
 public:
  template <typename Function>
  void RunSubgraphTest(Function&& body) {
    i::v8_flags.allow_natives_syntax.Set(true);
    HandleScope scope(isolate());
    const char* script = R"(
      function f(a) { return a; }
      %PrepareFunctionForOptimization(f);
      f(1);
      (f)
    )";
    Handle<JSFunction> function = RunJS<JSFunction>(script);
    auto info =
        MaglevCompilationInfo::New(isolate(), function, BytecodeOffset::None());
    Graph* graph = Graph::New(info.get());
    compiler::CurrentHeapBrokerScope current_broker(info->broker());
    PersistentHandlesScope persistent_scope(isolate());
    MaglevGraphBuilder graph_builder(isolate()->AsLocalIsolate(),
                                     info->toplevel_compilation_unit(), graph);
    ASSERT_TRUE(graph_builder.Build());

    ReachableExceptionHandlerTracker tracker(graph);
    RecomputeKnownNodeAspectsProcessor kna_processor(graph, tracker);
    MaglevGraphOptimizer optimizer(graph, kna_processor);
    MaglevReducer<MaglevGraphOptimizer> reducer(
        &optimizer, graph, info->toplevel_compilation_unit());

    ASSERT_FALSE(graph->blocks().empty());
    BasicBlock* block = graph->blocks()[0];
    reducer.set_current_block(block);
    reducer.set_known_node_aspects(KnownNodeAspects::New(graph->kna_pool()));

    body(reducer, block);

    persistent_scope.Detach();
  }

  struct AliasTestContext {
    Graph* graph;
    compiler::JSHeapBroker* broker;
    MaglevReducer<MaglevGraphOptimizer>& reducer;
    BasicBlock* entry_block;
    MergePointInterpreterFrameState* non_loop_merge;
    LoopMergePointInterpreterFrameState* loop_merge;
    BasicBlock* int_block;
    ValueNode* int_node;
    ValueNode* ctx;
    ValueNode* obj;
  };

  template <typename Function>
  void RunAliasTest(Function&& body) {
    i::v8_flags.allow_natives_syntax.Set(true);
    HandleScope scope(isolate());
    const char* script = R"(
      function f(a) {
        let x = 1;
        if (a) { x = 2; }
        for (let i = 0; i < a; i++) {}
        return x + (a & 7);
      }
      %PrepareFunctionForOptimization(f);
      f(0);
      f(1);
      f(2);
      (f)
    )";
    Handle<JSFunction> function = RunJS<JSFunction>(script);
    auto info =
        MaglevCompilationInfo::New(isolate(), function, BytecodeOffset::None());
    Graph* graph = Graph::New(info.get());
    compiler::CurrentHeapBrokerScope current_broker(info->broker());
    PersistentHandlesScope persistent_scope(isolate());
    MaglevGraphBuilder graph_builder(isolate()->AsLocalIsolate(),
                                     info->toplevel_compilation_unit(), graph);
    ASSERT_TRUE(graph_builder.Build());

    ReachableExceptionHandlerTracker tracker(graph);
    RecomputeKnownNodeAspectsProcessor kna_processor(graph, tracker);
    MaglevGraphOptimizer optimizer(graph, kna_processor);
    MaglevReducer<MaglevGraphOptimizer> reducer(
        &optimizer, graph, info->toplevel_compilation_unit());

    [&]() {
      BasicBlock* entry_block = graph->blocks()[0];
      MergePointInterpreterFrameState* non_loop_merge = nullptr;
      LoopMergePointInterpreterFrameState* loop_merge = nullptr;
      BasicBlock* int_block = nullptr;
      ValueNode* int_node = nullptr;
      for (BasicBlock* block : graph->blocks()) {
        if (block->has_state()) {
          if (block->is_loop()) {
            loop_merge = block->state()->AsLoopHeader();
          } else if (!block->is_exception_handler_block()) {
            non_loop_merge = block->state();
          }
        }
        if (!block->is_dead()) {
          for (Node* node : block->nodes()) {
            if (auto* bitwise_and = node->TryCast<Int32BitwiseAnd>()) {
              int_node = bitwise_and;
              int_block = block;
            }
          }
        }
      }
      ASSERT_NE(non_loop_merge, nullptr);
      ASSERT_NE(loop_merge, nullptr);
      ASSERT_NE(int_node, nullptr);
      ASSERT_NE(int_block, nullptr);
      ASSERT_FALSE(graph->parameters().empty());

      reducer.set_current_block(entry_block);
      reducer.set_known_node_aspects(KnownNodeAspects::New(graph->kna_pool()));
      ValueNode* ctx = reducer.AddNewNodeNoInputConversion<InitialValue>(
          {}, interpreter::Register::current_context(), NodeType::kContext);
      ValueNode* obj = graph->parameters().front();

      AliasTestContext test_ctx{
          graph,      info->broker(), reducer,  entry_block, non_loop_merge,
          loop_merge, int_block,      int_node, ctx,         obj};
      body(test_ctx);
      reducer.FlushNodesToBlock();
    }();
    persistent_scope.Detach();
  }
};

namespace {

struct EventRecorder {
  std::vector<std::string> log;
};

class FirstBackwardProcessor {
 public:
  explicit FirstBackwardProcessor(EventRecorder* recorder)
      : recorder_(recorder) {}

  void PreProcessGraph(Graph* graph) {
    recorder_->log.push_back("First::PreProcessGraph");
  }
  void PostProcessGraph(Graph* graph) {
    recorder_->log.push_back("First::PostProcessGraph");
  }
  BlockProcessResult PreProcessBasicBlock(BasicBlock* block) {
    recorder_->log.push_back("First::PreProcessBasicBlock");
    return BlockProcessResult::kContinue;
  }
  BlockProcessResult PostProcessBasicBlock(BasicBlock* block) {
    recorder_->log.push_back("First::PostProcessBasicBlock");
    return BlockProcessResult::kContinue;
  }
  template <typename NodeT>
  ProcessResult Process(NodeT* node) {
    recorder_->log.push_back("First::Process");
    return ProcessResult::kContinue;
  }

 private:
  EventRecorder* recorder_;
};

class SecondBackwardProcessor {
 public:
  explicit SecondBackwardProcessor(EventRecorder* recorder)
      : recorder_(recorder) {}

  void PreProcessGraph(Graph* graph) {
    recorder_->log.push_back("Second::PreProcessGraph");
  }
  void PostProcessGraph(Graph* graph) {
    recorder_->log.push_back("Second::PostProcessGraph");
  }
  BlockProcessResult PreProcessBasicBlock(BasicBlock* block) {
    recorder_->log.push_back("Second::PreProcessBasicBlock");
    return BlockProcessResult::kContinue;
  }
  BlockProcessResult PostProcessBasicBlock(BasicBlock* block) {
    recorder_->log.push_back("Second::PostProcessBasicBlock");
    return BlockProcessResult::kContinue;
  }
  template <typename NodeT>
  ProcessResult Process(NodeT* node) {
    recorder_->log.push_back("Second::Process");
    return ProcessResult::kContinue;
  }

 private:
  EventRecorder* recorder_;
};

struct TestInserter {
  MaglevReducer<MaglevGraphOptimizer>& reducer;
  Node* trigger;
  Node* splice_trigger;
  ControlNode* control_trigger;
  ValueNode* one;
  ValueNode* two;
  ValueNode* three;
  ValueNode* four;
  int trigger_visits = 0;
  Node* batch1 = nullptr;
  Node* batch2 = nullptr;
  Node* pre_splice = nullptr;
  Node* in_splice = nullptr;
  Node* in_splice_2 = nullptr;
  Node* ctrl_inserted = nullptr;
  BasicBlock* exit_block = nullptr;

  void PreProcessGraph(Graph*) {}
  void PostProcessGraph(Graph*) {}
  BlockProcessResult PreProcessBasicBlock(BasicBlock* b) {
    reducer.set_current_block(b);
    return BlockProcessResult::kContinue;
  }
  BlockProcessResult PostProcessBasicBlock(BasicBlock*) {
    reducer.FlushNodesToBlock();
    return BlockProcessResult::kContinue;
  }
  void PostPhiProcessing() {}
  auto& new_nodes_at() { return reducer.new_nodes_at(); }
  auto& new_nodes_at_end() { return reducer.new_nodes_at_end(); }
  bool HasPendingSplice() const { return reducer.HasPendingSplice(); }
  auto TakePendingSplice() { return reducer.TakePendingSplice(); }

  ProcessResult Process(NodeBase* node, const ProcessingState& state) {
    if (node == trigger) {
      reducer.SetNewNodePosition(BasicBlockPosition::At(state.node_index()));
      if (trigger_visits++ == 0) {
        batch1 = reducer.AddNewNodeNoInputConversion<Float64Add>({one, one});
        return ProcessResult::kRevisit;
      }
      batch2 = reducer.AddNewNodeNoInputConversion<Float64Add>({one, three});
      return ProcessResult::kContinue;
    }
    if (node == splice_trigger) {
      if (pre_splice != nullptr) {
        // BasicBlock::Split places the rewritten Identity at the start of the
        // tail moved to splice.exit; remove it there just like the optimizer.
        return ProcessResult::kRemove;
      }
      reducer.SetNewNodePosition(BasicBlockPosition::At(state.node_index()));
      pre_splice =
          reducer.AddNewNodeNoInputConversion<Float64Add>({three, three});
      {
        Subgraph<MaglevGraphOptimizer> sg(&reducer, 0);
        in_splice =
            reducer.AddNewNodeNoInputConversion<Float64Add>({four, four});
      }
      {
        // Sequential sibling Subgraph while pre-splice `new_nodes_at_` is still
        // buffered and un-flushed.
        Subgraph<MaglevGraphOptimizer> sg2(&reducer, 0);
        in_splice_2 =
            reducer.AddNewNodeNoInputConversion<Float64Add>({two, four});
      }
      splice_trigger->Cast<ValueNode>()->OverwriteWithIdentityTo(one);
      return ProcessResult::kRemove;
    }
    if (node == control_trigger) {
      exit_block = state.block();
      reducer.SetNewNodePosition(BasicBlockPosition::End());
      ctrl_inserted =
          reducer.AddNewNodeNoInputConversion<Float64Add>({three, four});
      return ProcessResult::kContinue;
    }
    return ProcessResult::kContinue;
  }
};

struct TestDefaultObserver {
  std::vector<NodeBase*> seen{};
  void PreProcessGraph(Graph*) {}
  void PostProcessGraph(Graph*) {}
  BlockProcessResult PreProcessBasicBlock(BasicBlock*) {
    return BlockProcessResult::kContinue;
  }
  BlockProcessResult PostProcessBasicBlock(BasicBlock*) {
    return BlockProcessResult::kContinue;
  }
  void PostPhiProcessing() {}
  ProcessResult Process(NodeBase* node, const ProcessingState&) {
    seen.push_back(node);
    return ProcessResult::kContinue;
  }
};

struct TestInsertedObserver : TestDefaultObserver {
  static constexpr bool kVisitInsertedNodes = true;
};

struct TestTruncateInserter {
  MaglevReducer<MaglevGraphOptimizer>& reducer;
  Node* truncate_trigger;
  ValueNode* one;
  Node* pre_truncate = nullptr;

  void PreProcessGraph(Graph*) {}
  void PostProcessGraph(Graph*) {}
  BlockProcessResult PreProcessBasicBlock(BasicBlock* b) {
    reducer.set_current_block(b);
    return BlockProcessResult::kContinue;
  }
  BlockProcessResult PostProcessBasicBlock(BasicBlock*) {
    reducer.FlushNodesToBlock();
    return BlockProcessResult::kContinue;
  }
  void PostPhiProcessing() {}
  auto& new_nodes_at() { return reducer.new_nodes_at(); }
  auto& new_nodes_at_end() { return reducer.new_nodes_at_end(); }

  ProcessResult Process(NodeBase* node, const ProcessingState& state) {
    if (node == truncate_trigger) {
      reducer.SetNewNodePosition(BasicBlockPosition::At(state.node_index()));
      pre_truncate =
          reducer.AddNewNodeNoInputConversion<Float64Add>({one, one});
      return ProcessResult::kTruncateBlock;
    }
    return ProcessResult::kContinue;
  }
};

}  // namespace

TEST_F(MaglevGraphProcessorTest, GraphBackwardMultiProcessorOrder) {
  i::v8_flags.allow_natives_syntax.Set(true);
  HandleScope scope(isolate());
  const char* script = R"(
    function f(a, b) { return a + b; }
    %PrepareFunctionForOptimization(f);
    f(1, 2);
    (f)
  )";
  Handle<JSFunction> function = RunJS<JSFunction>(script);
  auto info =
      MaglevCompilationInfo::New(isolate(), function, BytecodeOffset::None());
  Graph* graph = Graph::New(info.get());
  compiler::CurrentHeapBrokerScope current_broker(info->broker());
  PersistentHandlesScope persistent_scope(isolate());
  MaglevGraphBuilder graph_builder(isolate()->AsLocalIsolate(),
                                   info->toplevel_compilation_unit(), graph);
  ASSERT_TRUE(graph_builder.Build());

  EventRecorder recorder;
  GraphBackwardMultiProcessor<FirstBackwardProcessor, SecondBackwardProcessor>
      processor(FirstBackwardProcessor{&recorder},
                SecondBackwardProcessor{&recorder});
  processor.ProcessGraph(graph);

  ASSERT_FALSE(recorder.log.empty());
  // PreProcessGraph should run First then Second.
  EXPECT_EQ(recorder.log[0], "First::PreProcessGraph");
  EXPECT_EQ(recorder.log[1], "Second::PreProcessGraph");
  // PostProcessGraph should run Second then First (reverse order).
  EXPECT_EQ(recorder.log[recorder.log.size() - 2], "Second::PostProcessGraph");
  persistent_scope.Detach();
}

TEST_F(MaglevGraphProcessorTest, LoopHeaderAvailableExpressions) {
  RunSubgraphTest([&](MaglevReducer<MaglevGraphOptimizer>& reducer,
                      BasicBlock* block) {
    ValueNode* object = reducer.GetRootConstant(RootIndex::kUndefinedValue);
    auto* load =
        reducer.AddNewNodeNoInputConversion<LoadDataViewByteLength>({object});
    ValueNode* value = reducer.GetFloat64Constant(1.0);
    auto* pure =
        reducer.AddNewNodeNoInputConversion<Float64Add>({value, value});
    std::array<ValueNode*, 1> load_inputs{object};
    std::array<ValueNode*, 2> pure_inputs{value, value};
    KnownNodeAspects::Ptr backedge =
        KnownNodeAspects::New(reducer.graph()->kna_pool());
    for (bool loop_has_effects : {false, true}) {
      for (bool stale : {false, true}) {
        KnownNodeAspects::Ptr forward =
            KnownNodeAspects::New(reducer.graph()->kna_pool());
        forward->AddExpression(1, load);
        forward->AddExpression(2, pure);
        if (stale) forward->increment_effect_epoch();
        forward->MergeForLoop(*backedge, zone(), nullptr, loop_has_effects);
        EXPECT_EQ(
            !loop_has_effects && !stale ? load : nullptr,
            forward->FindExpression<LoadDataViewByteLength>(1, load_inputs));
        EXPECT_EQ(pure, forward->FindExpression<Float64Add>(2, pure_inputs));
      }
    }
    reducer.FlushNodesToBlock();
  });
}

TEST_F(MaglevGraphProcessorTest, SubgraphBufferStashingNodesFromBefore) {
  RunSubgraphTest(
      [](MaglevReducer<MaglevGraphOptimizer>& reducer, BasicBlock* block) {
        reducer.SetNewNodePosition(BasicBlockPosition::End());
        (void)reducer.AddNewNode<Float64Constant>({}, 1.0);

        size_t original_nodes_size = block->nodes().size();

        {
          // Top-level Subgraph directly instantiated in C++. Stashes buffered
          // nodes.
          Subgraph<MaglevGraphOptimizer> top_sg(&reducer, 0);
          EXPECT_EQ(original_nodes_size, block->nodes().size());

          {
            // Nested Subgraph directly instantiated in C++.
            Subgraph<MaglevGraphOptimizer> nested_sg(&reducer, 0);
          }
        }

        // Destruction of empty top-level Subgraph leaves block->nodes()
        // unmutated.
        EXPECT_EQ(original_nodes_size, block->nodes().size());

        reducer.FlushNodesToBlock();
      });
}

TEST_F(MaglevGraphProcessorTest, SubgraphBufferStashingNestedParentAndChild) {
  RunSubgraphTest(
      [](MaglevReducer<MaglevGraphOptimizer>& reducer, BasicBlock* block) {
        {
          Subgraph<MaglevGraphOptimizer> parent_sg(&reducer, 0);
          (void)reducer.AddNewNode<Float64Constant>({}, 2.0);

          {
            Subgraph<MaglevGraphOptimizer> child_sg(&reducer, 0);
            (void)reducer.AddNewNode<Float64Constant>({}, 3.0);
          }
        }

        // Non-empty subgraphs recorded pending splices cleanly.
        EXPECT_TRUE(reducer.HasPendingSplice());

        reducer.FlushNodesToBlock();
      });
}

TEST_F(MaglevGraphProcessorTest, SubgraphEmptyTopLevelWithNestedNonEmpty) {
  RunSubgraphTest(
      [](MaglevReducer<MaglevGraphOptimizer>& reducer, BasicBlock* block) {
        // Emit node before top_sg.
        (void)reducer.AddNewNode<Float64Constant>({}, 1.0);
        size_t original_nodes_size = block->nodes().size();

        {
          Subgraph<MaglevGraphOptimizer> top_sg(&reducer, 0);

          {
            Subgraph<MaglevGraphOptimizer> child_sg(&reducer, 0);
            (void)reducer.AddNewNode<Float64Constant>({}, 4.0);
          }
        }

        // Destruction of top_sg restores the outer node buffer without flushing
        // yet so NodeMultiProcessor can forward unvisited pre-splice nodes
        // before PostProcessBasicBlock flushes them after splitting.
        EXPECT_EQ(original_nodes_size, block->nodes().size());
        EXPECT_EQ(1u, reducer.new_nodes_at().size() +
                          reducer.new_nodes_at_end().size());
        EXPECT_TRUE(reducer.HasPendingSplice());

        reducer.FlushNodesToBlock();
        EXPECT_EQ(original_nodes_size + 1, block->nodes().size());
        EXPECT_TRUE(reducer.new_nodes_at().empty());
        EXPECT_TRUE(reducer.new_nodes_at_end().empty());
      });
}

TEST_F(MaglevGraphProcessorTest, GraphMultiProcessorForwardsInsertedNodes) {
  RunSubgraphTest([&](MaglevReducer<MaglevGraphOptimizer>& reducer,
                      BasicBlock* block) {
    Graph* graph = reducer.graph();
    ValueNode* one = reducer.GetFloat64Constant(1.0);
    ValueNode* two = reducer.GetFloat64Constant(2.0);
    ValueNode* three = reducer.GetFloat64Constant(3.0);
    ValueNode* four = reducer.GetFloat64Constant(4.0);
    size_t prefix_size = block->nodes().size();
    auto* trigger = reducer.AddNewNodeNoInputConversion<Float64Add>({one, two});
    auto* splice_trigger =
        reducer.AddNewNodeNoInputConversion<Float64Add>({two, two});
    reducer.FlushNodesToBlock();
    ControlNode* control_trigger = block->control_node();

    TestInserter inserter{reducer, trigger, splice_trigger, control_trigger,
                          one,     two,     three,          four};
    TestDefaultObserver skipped;
    TestInsertedObserver observed;
    GraphMultiProcessor<TestInserter&, TestDefaultObserver&,
                        TestInsertedObserver&>
        processor(inserter, skipped, observed);
    processor.ProcessGraph(graph);

    ASSERT_NE(inserter.batch1, nullptr);
    ASSERT_NE(inserter.batch2, nullptr);
    ASSERT_NE(inserter.pre_splice, nullptr);
    ASSERT_NE(inserter.in_splice, nullptr);
    ASSERT_NE(inserter.in_splice_2, nullptr);
    ASSERT_NE(inserter.ctrl_inserted, nullptr);
    ASSERT_NE(inserter.exit_block, nullptr);
    EXPECT_NE(inserter.exit_block, block);

    auto pos = [&](const std::vector<NodeBase*>& v, NodeBase* n) {
      return std::find(v.begin(), v.end(), n);
    };

    // Opted-in observer sees both revisit batches in order before `trigger`,
    // followed by pre-splice insert, sequential sibling splices, control
    // insert, and the control.
    std::vector<NodeBase*> expected_order = {
        inserter.batch1,        inserter.batch2,    trigger,
        inserter.pre_splice,    inserter.in_splice, inserter.in_splice_2,
        inserter.ctrl_inserted, control_trigger,
    };
    for (NodeBase* n : expected_order) {
      EXPECT_EQ(std::count(observed.seen.begin(), observed.seen.end(), n), 1);
    }
    for (size_t i = 1; i < expected_order.size(); ++i) {
      EXPECT_LT(pos(observed.seen, expected_order[i - 1]),
                pos(observed.seen, expected_order[i]));
    }
    EXPECT_EQ(pos(observed.seen, splice_trigger), observed.seen.end());

    // Exact final placement in `block` (pre-splice appended by
    // PostProcessBasicBlock via FlushNodesToBlock).
    std::vector<Node*> block_tail;
    for (size_t i = prefix_size; i < block->nodes().size(); ++i) {
      if (block->nodes()[i] != nullptr) block_tail.push_back(block->nodes()[i]);
    }
    EXPECT_EQ(block_tail, (std::vector<Node*>{inserter.batch1, inserter.batch2,
                                              trigger, inserter.pre_splice}));

    // Second sibling splice's node and control-node insert live in `exit_block`
    // in order, with `splice_trigger` removed.
    std::vector<Node*> exit_nodes;
    for (Node* n : inserter.exit_block->nodes()) {
      if (n != nullptr) exit_nodes.push_back(n);
    }
    EXPECT_EQ(exit_nodes, (std::vector<Node*>{inserter.in_splice_2,
                                              inserter.ctrl_inserted}));

    // Default (no kVisitInsertedNodes) skips all buffered inserts (At and End),
    // while still visiting regular nodes, spliced nodes, and controls.
    for (NodeBase* buffered : {
             static_cast<NodeBase*>(inserter.batch1),
             static_cast<NodeBase*>(inserter.batch2),
             static_cast<NodeBase*>(inserter.pre_splice),
             static_cast<NodeBase*>(inserter.ctrl_inserted),
         }) {
      EXPECT_EQ(pos(skipped.seen, buffered), skipped.seen.end());
    }
    EXPECT_NE(pos(skipped.seen, trigger), skipped.seen.end());
    EXPECT_EQ(std::count(skipped.seen.begin(), skipped.seen.end(),
                         inserter.in_splice),
              1);
    EXPECT_EQ(std::count(skipped.seen.begin(), skipped.seen.end(),
                         inserter.in_splice_2),
              1);
    EXPECT_EQ(
        std::count(skipped.seen.begin(), skipped.seen.end(), control_trigger),
        1);
  });
}

TEST_F(MaglevGraphProcessorTest,
       GraphMultiProcessorForwardsInsertedNodesOnTruncate) {
  RunSubgraphTest([&](MaglevReducer<MaglevGraphOptimizer>& reducer,
                      BasicBlock* block) {
    Graph* graph = reducer.graph();
    ValueNode* one = reducer.GetFloat64Constant(1.0);
    ValueNode* two = reducer.GetFloat64Constant(2.0);
    size_t prefix_size = block->nodes().size();
    auto* truncate_trigger =
        reducer.AddNewNodeNoInputConversion<Float64Add>({one, two});
    auto* dead_tail =
        reducer.AddNewNodeNoInputConversion<Float64Add>({two, two});
    reducer.FlushNodesToBlock();

    TestTruncateInserter inserter{reducer, truncate_trigger, one};
    TestInsertedObserver downstream;
    GraphMultiProcessor<TestTruncateInserter&, TestInsertedObserver&> processor(
        inserter, downstream);
    processor.ProcessGraph(graph);

    ASSERT_NE(inserter.pre_truncate, nullptr);
    EXPECT_EQ(std::count(downstream.seen.begin(), downstream.seen.end(),
                         inserter.pre_truncate),
              1);
    EXPECT_EQ(std::find(downstream.seen.begin(), downstream.seen.end(),
                        truncate_trigger),
              downstream.seen.end());
    EXPECT_EQ(
        std::find(downstream.seen.begin(), downstream.seen.end(), dead_tail),
        downstream.seen.end());

    std::vector<Node*> block_tail;
    for (size_t i = prefix_size; i < block->nodes().size(); ++i) {
      if (block->nodes()[i] != nullptr) block_tail.push_back(block->nodes()[i]);
    }
    EXPECT_EQ(block_tail, (std::vector<Node*>{inserter.pre_truncate}));
  });
}

TEST_F(MaglevGraphProcessorTest, SubgraphAbruptExit) {
  RunSubgraphTest(
      [](MaglevReducer<MaglevGraphOptimizer>& reducer, BasicBlock* block) {
        {
          Subgraph<MaglevGraphOptimizer> sg(&reducer, 0);
          (void)reducer.AddNewNode<Float64Constant>({}, 5.0);
          // Abrupt exit path (e.g. Throw/Deopt) flushes nodes before setting
          // current_block to null.
          reducer.FlushNodesToBlock();
          reducer.set_current_block(nullptr);
        }

        // Destructor of abrupt exit subgraph completes cleanly.
        EXPECT_EQ(block, reducer.current_block());
      });
}

TEST_F(MaglevGraphProcessorTest, KnownNodeAspectsPropertyAliasNormalization) {
  RunAliasTest([&](AliasTestContext& t) {
    auto* load_elem =
        t.reducer.AddNewNodeNoInputConversion<LoadFixedArrayElement>(
            {t.obj, t.int_node}, LoadType::kUnknown);
    ValueNode* val1 = t.reducer.GetSmiConstant(1);

    Phi* phi_obj =
        Node::New<Phi>(zone(), 1, t.non_loop_merge, interpreter::Register(0));
    phi_obj->set_input(0, t.obj);
    ASSERT_TRUE(phi_obj->IsAlias());

    Phi* phi_index =
        Node::New<Phi>(zone(), 1, t.non_loop_merge, interpreter::Register(1));
    phi_index->set_input(0, t.int_node);
    ASSERT_TRUE(phi_index->IsAlias());

    KnownNodeAspects::Ptr kna = KnownNodeAspects::New(t.graph->kna_pool());
    kna->RecordLoadedProperty(PropertyConstness::kMutable,
                              PropertyKey::Elements(), phi_obj, val1);
    EXPECT_EQ(kna->TryFindLoadedProperty(t.obj, PropertyKey::Elements()), val1);
    EXPECT_EQ(kna->TryFindLoadedProperty(phi_obj, PropertyKey::Elements()),
              val1);

    kna->RecordTaggedKeyedProperty(phi_obj, t.int_node, load_elem);
    EXPECT_EQ(kna->TryFindTaggedKeyedProperty(t.obj, phi_index), load_elem);

    Phi* loop_obj =
        Node::New<Phi>(zone(), 1, t.loop_merge, interpreter::Register(2));
    loop_obj->set_input(0, t.obj);
    ASSERT_FALSE(loop_obj->IsAlias());

    kna->RecordLoadedProperty(PropertyConstness::kMutable,
                              PropertyKey::TypedArrayLength(), loop_obj, val1);
    t.loop_merge->clear_is_loop();
    ASSERT_TRUE(loop_obj->IsAlias());

    kna->UnwrapAliasesInKeys();
    EXPECT_EQ(
        kna->TryFindLoadedProperty(t.obj, PropertyKey::TypedArrayLength()),
        val1);
  });
}

TEST_F(MaglevGraphProcessorTest, KnownNodeAspectsContextAliasNormalization) {
  RunAliasTest([&](AliasTestContext& t) {
    ValueNode* val1 = t.reducer.GetSmiConstant(1);
    ValueNode* val2 = t.reducer.GetSmiConstant(2);

    Phi* phi_ctx =
        Node::New<Phi>(zone(), 1, t.non_loop_merge, interpreter::Register(0));
    phi_ctx->set_input(0, t.ctx);
    ASSERT_TRUE(phi_ctx->IsAlias());

    KnownNodeAspects::Ptr kna = KnownNodeAspects::New(t.graph->kna_pool());
    kna->RecordContextSlotStore(t.graph, phi_ctx, 8, val1, kMaybeAssigned);
    EXPECT_NE(kna->may_have_aliasing_contexts(),
              KnownNodeAspects::ContextSlotLoadsAlias::kAlways);
    EXPECT_EQ(kna->TryGetContextCachedValue(t.ctx, 8, kMaybeAssigned), val1);
    EXPECT_EQ(kna->TryGetContextCachedValue(phi_ctx, 8, kMaybeAssigned), val1);
    kna->UpdateMayHaveAliasingContexts(t.broker, isolate()->AsLocalIsolate(),
                                       phi_ctx);
    EXPECT_NE(kna->may_have_aliasing_contexts(),
              KnownNodeAspects::ContextSlotLoadsAlias::kAlways);

    Phi* loop_ctx =
        Node::New<Phi>(zone(), 1, t.loop_merge, interpreter::Register(1));
    loop_ctx->set_input(0, t.ctx);
    ASSERT_FALSE(loop_ctx->IsAlias());

    KnownNodeAspects::Ptr kna_dead = KnownNodeAspects::New(t.graph->kna_pool());
    kna_dead->RecordContextSlotStore(t.graph, loop_ctx, 12, val1,
                                     kMaybeAssigned);
    kna_dead->RecordContextSlotStore(t.graph, loop_ctx, 16, val1,
                                     kMaybeAssigned);

    t.loop_merge->clear_is_loop();
    ASSERT_TRUE(loop_ctx->IsAlias());

    LoopEffects loop_effects(0, zone());
    loop_effects.context_slot_written.insert({t.ctx, 0, 16});
    KnownNodeAspects::Ptr header_kna = kna_dead->CloneForLoopHeader(
        /*optimistic_initial_state=*/true, &loop_effects);
    header_kna->UnwrapAliasesInKeys();
    EXPECT_EQ(header_kna->TryGetContextCachedValue(t.ctx, 16, kMaybeAssigned),
              nullptr);

    kna_dead->RecordContextSlotStore(t.graph, loop_ctx, 12, val2,
                                     kMaybeAssigned);
    EXPECT_EQ(kna_dead->TryGetContextCachedValue(t.ctx, 12, kMaybeAssigned),
              val2);
    kna_dead->UnwrapAliasesInKeys();
    // Stale `loop_ctx` was cleared to nullptr, so colliding with `val2` drops
    // the entry deterministically regardless of pointer order.
    EXPECT_EQ(kna_dead->TryGetContextCachedValue(t.ctx, 12, kMaybeAssigned),
              nullptr);
  });
}

TEST_F(MaglevGraphProcessorTest, KnownNodeAspectsContextKeyCanonicalization) {
  RunAliasTest([&](AliasTestContext& t) {
    constexpr int kPrevOffset =
        Context::OffsetOfElementAt(Context::PREVIOUS_INDEX);
    constexpr int kSlotOffset =
        Context::OffsetOfElementAt(Context::MIN_CONTEXT_SLOTS);
    ValueNode* val1 = t.reducer.GetSmiConstant(1);
    ValueNode* val2 = t.reducer.GetSmiConstant(2);

    Phi* loop_ctx =
        Node::New<Phi>(zone(), 1, t.loop_merge, interpreter::Register(0));
    loop_ctx->set_input(0, t.ctx);
    ASSERT_FALSE(loop_ctx->IsAlias());

    ValueNode* prev1 =
        t.reducer.AddNewNodeNoInputConversion<LoadContextSlotNoCells>(
            {loop_ctx}, kPrevOffset, kNotAssigned);
    ValueNode* prev2 =
        t.reducer.AddNewNodeNoInputConversion<LoadContextSlotNoCells>(
            {t.ctx}, kPrevOffset, kNotAssigned);
    ASSERT_NE(prev1, prev2);

    Phi* loop_prev =
        Node::New<Phi>(zone(), 1, t.loop_merge, interpreter::Register(1));
    loop_prev->set_input(0, prev2);
    ASSERT_FALSE(loop_prev->IsAlias());

    // Entries inserted while `loop_ctx` and `loop_prev` are still loop Phis are
    // keyed on those Phis and force kAlways.
    KnownNodeAspects::Ptr kna_stale =
        KnownNodeAspects::New(t.graph->kna_pool());
    kna_stale->RecordContextSlotStore(t.graph, prev1, kSlotOffset, val1,
                                      kMaybeAssigned);
    kna_stale->RecordContextSlotStore(t.graph, loop_prev, kSlotOffset, val1,
                                      kMaybeAssigned);
    EXPECT_EQ(kna_stale->may_have_aliasing_contexts(),
              KnownNodeAspects::ContextSlotLoadsAlias::kAlways);

    KnownNodeAspects::Ptr kna_const =
        KnownNodeAspects::New(t.graph->kna_pool());
    kna_const->GetContextCachedValue(loop_ctx, kPrevOffset, kNotAssigned) =
        prev1;

    t.loop_merge->clear_is_loop();
    ASSERT_TRUE(loop_ctx->IsAlias());
    ASSERT_TRUE(loop_prev->IsAlias());

    // CloneForLoopHeader filters stale pre-alias keys (including a demoted phi
    // that now resolves to a PREVIOUS_INDEX load at depth 1).
    LoopEffects loop_effects(0, zone());
    loop_effects.context_slot_written.insert({t.ctx, 1, kSlotOffset});
    KnownNodeAspects::Ptr header_kna = kna_stale->CloneForLoopHeader(
        /*optimistic_initial_state=*/true, &loop_effects);
    header_kna->UnwrapAliasesInKeys();
    EXPECT_EQ(header_kna->TryGetContextCachedValue(prev2, kSlotOffset,
                                                   kMaybeAssigned),
              nullptr);

    // UnwrapAliasesInKeys re-canonicalizes `loop_prev` -> {t.ctx, 1, offset}
    // and keeps the entry when colliding values agree.
    KnownNodeAspects::Ptr kna_remap = kna_stale->Clone();
    kna_remap->UnwrapAliasesInKeys();
    EXPECT_EQ(
        kna_remap->TryGetContextCachedValue(prev2, kSlotOffset, kMaybeAssigned),
        val1);

    // Distinct PREVIOUS_INDEX loads from the same root share (root, depth,
    // offset) without relying on loaded_context_constants_, while different
    // depths remain distinct.
    KnownNodeAspects::Ptr kna = KnownNodeAspects::New(t.graph->kna_pool());
    kna->RecordContextSlotStore(t.graph, prev1, kSlotOffset, val1,
                                kMaybeAssigned);
    EXPECT_EQ(kna->may_have_aliasing_contexts(),
              KnownNodeAspects::ContextSlotLoadsAlias::
                  kOnlyLoadsRelativeToCurrentContext);
    EXPECT_EQ(kna->TryGetContextCachedValue(prev2, kSlotOffset, kMaybeAssigned),
              val1);
    EXPECT_EQ(kna->TryGetContextCachedValue(t.ctx, kSlotOffset, kMaybeAssigned),
              nullptr);

    kna->RecordContextSlotStore(t.graph, prev2, kSlotOffset, val2,
                                kMaybeAssigned);
    EXPECT_EQ(kna->TryGetContextCachedValue(prev1, kSlotOffset, kMaybeAssigned),
              val2);

    // Depth-2 chains through distinct depth-1 loads also map to the same key.
    ValueNode* prev_outer1 =
        t.reducer.AddNewNodeNoInputConversion<LoadContextSlotNoCells>(
            {prev1}, kPrevOffset, kNotAssigned);
    ValueNode* prev_outer2 =
        t.reducer.AddNewNodeNoInputConversion<LoadContextSlotNoCells>(
            {prev2}, kPrevOffset, kNotAssigned);
    ASSERT_NE(prev_outer1, prev_outer2);
    kna->RecordContextSlotStore(t.graph, prev_outer1, kSlotOffset, val1,
                                kMaybeAssigned);
    EXPECT_EQ(
        kna->TryGetContextCachedValue(prev_outer2, kSlotOffset, kMaybeAssigned),
        val1);
    EXPECT_EQ(kna->TryGetContextCachedValue(prev1, kSlotOffset, kMaybeAssigned),
              val2);
    EXPECT_EQ(kna->may_have_aliasing_contexts(),
              KnownNodeAspects::ContextSlotLoadsAlias::
                  kOnlyLoadsRelativeToCurrentContext);

    // A non-InitialValue root at depth > 0 forces kAlways even though the root
    // itself is kOnlyLoadsRelativeToConstant at depth 0.
    ValueNode* const_ctx =
        t.graph->GetConstant(t.broker->target_native_context());
    ValueNode* const_prev =
        t.reducer.AddNewNodeNoInputConversion<LoadContextSlotNoCells>(
            {const_ctx}, kPrevOffset, kNotAssigned);
    KnownNodeAspects::Ptr kna_const_root =
        KnownNodeAspects::New(t.graph->kna_pool());
    kna_const_root->UpdateMayHaveAliasingContexts(
        t.broker, isolate()->AsLocalIsolate(), const_ctx);
    EXPECT_EQ(
        kna_const_root->may_have_aliasing_contexts(),
        KnownNodeAspects::ContextSlotLoadsAlias::kOnlyLoadsRelativeToConstant);
    KnownNodeAspects::Ptr kna_const_prev =
        KnownNodeAspects::New(t.graph->kna_pool());
    kna_const_prev->UpdateMayHaveAliasingContexts(
        t.broker, isolate()->AsLocalIsolate(), const_prev);
    EXPECT_EQ(kna_const_prev->may_have_aliasing_contexts(),
              KnownNodeAspects::ContextSlotLoadsAlias::kAlways);

    // Alias-equivalent collision during UnwrapAliasesInKeys preserves the
    // cached constant.
    kna_const->GetContextCachedValue(t.ctx, kPrevOffset, kNotAssigned) = prev2;
    prev2->OverwriteWithIdentityTo(prev1);
    kna_const->UnwrapAliasesInKeys();
    EXPECT_EQ(
        kna_const->TryGetContextCachedValue(t.ctx, kPrevOffset, kNotAssigned),
        prev1);
  });
}

TEST_F(MaglevGraphProcessorTest, AlternativeNodesAndCseAliasNormalization) {
  RunAliasTest([&](AliasTestContext& t) {
    ValueNode* val1 = t.reducer.GetSmiConstant(1);
    ValueNode* val2 = t.reducer.GetSmiConstant(2);

    Phi* phi_obj =
        Node::New<Phi>(zone(), 1, t.non_loop_merge, interpreter::Register(0));
    phi_obj->set_input(0, t.obj);
    ASSERT_TRUE(phi_obj->IsAlias());

    NodeInfo::AlternativeNodes alts_lhs;
    NodeInfo::AlternativeNodes alts_rhs;
    alts_lhs.set_tagged(phi_obj);
    alts_rhs.set_tagged(t.obj);
    alts_lhs.MergeWith(alts_rhs);
    EXPECT_EQ(alts_lhs.tagged(), t.obj);

    NodeInfo::AlternativeNodes alts_mismatch_lhs;
    NodeInfo::AlternativeNodes alts_mismatch_rhs;
    alts_mismatch_lhs.set_tagged(val1);
    alts_mismatch_rhs.set_tagged(val2);
    alts_mismatch_lhs.MergeWith(alts_mismatch_rhs);
    EXPECT_EQ(alts_mismatch_lhs.tagged(), nullptr);

    FlagScope<bool> cse_scope(&v8_flags.maglev_cse, true);
    auto* eq1 =
        t.reducer.AddNewNodeNoInputConversion<TaggedEqual>({t.obj, val1});
    auto* eq2 =
        t.reducer.AddNewNodeNoInputConversion<TaggedEqual>({phi_obj, val1});
    EXPECT_EQ(eq1, eq2);
  });
}

TEST_F(MaglevGraphProcessorTest, NodeRangesAliasNormalization) {
  RunAliasTest([&](AliasTestContext& t) {
    NodeRanges ranges(t.graph);
    ranges.ProcessGraph();

    Phi* phi_int =
        Node::New<Phi>(zone(), 1, t.non_loop_merge, interpreter::Register(0));
    phi_int->set_input(0, t.int_node);
    ASSERT_TRUE(phi_int->IsAlias());

    Range int_range = ranges.Get(t.int_block, t.int_node);
    EXPECT_EQ(int_range, Range(0, 7));
    EXPECT_EQ(ranges.Get(t.int_block, phi_int), int_range);

    ASSERT_GE(t.graph->blocks().size(), 4u);
    BasicBlock* b0 = t.graph->blocks()[0];
    BasicBlock* b1 = t.graph->blocks()[1];
    BasicBlock* b2 = t.graph->blocks()[2];
    BasicBlock* b3 = t.graph->blocks()[3];

    // Two distinct untaggings of the same tagged root (bypassing reducer CSE
    // for the second), plus a conversion chain around t.int_node and an
    // unrelated non-constant Int32 node.
    ValueNode* rhs1 =
        t.reducer.AddNewNodeNoInputConversion<UnsafeSmiUntag>({t.obj});
    ValueNode* rhs2 = Node::New<UnsafeSmiUntag>(zone(), {t.obj});
    ASSERT_NE(rhs1, rhs2);
    ValueNode* tagged_int =
        t.reducer.AddNewNodeNoInputConversion<UnsafeSmiTagInt32>({t.int_node});
    ValueNode* roundtrip_int =
        t.reducer.AddNewNodeNoInputConversion<UnsafeSmiUntag>({tagged_int});
    ValueNode* other_int =
        t.reducer.AddNewNodeNoInputConversion<Int32BitwiseAnd>(
            {t.int_node, t.reducer.GetInt32Constant(3)});

    Phi* phi_rhs =
        Node::New<Phi>(zone(), 1, t.non_loop_merge, interpreter::Register(1));
    phi_rhs->set_input(0, rhs1);
    ASSERT_TRUE(phi_rhs->IsAlias());

    // AddLessThanConstraint requires initialized, unprocessed blocks.
    NodeRanges constraints(t.graph);
    constraints.MarkBlockProcessed(b0);
    constraints.Join(b1, b0);
    constraints.Join(b2, b0);

    // Self-comparisons and constant operands are skipped.
    constraints.AddLessThanConstraint(b1, t.int_node, t.int_node);
    EXPECT_FALSE(constraints.IsLessThanConstraint(b1, t.int_node, t.int_node));
    ValueNode* cst = t.reducer.GetInt32Constant(10);
    constraints.AddLessThanConstraint(b1, t.int_node, cst);
    EXPECT_FALSE(constraints.IsLessThanConstraint(b1, t.int_node, cst));

    // Matches across aliases, distinct untaggings, and conversions later
    // folded to Identity.
    constraints.AddLessThanConstraint(b1, roundtrip_int, rhs1);
    constraints.AddLessThanConstraint(b1, t.int_node, other_int);
    EXPECT_TRUE(constraints.IsLessThanConstraint(b1, phi_int, phi_rhs));
    EXPECT_TRUE(constraints.IsLessThanConstraint(b1, t.int_node, rhs2));
    roundtrip_int->OverwriteWithIdentityTo(t.int_node);
    EXPECT_TRUE(constraints.IsLessThanConstraint(b1, roundtrip_int, rhs2));

    // Join copies on first predecessor and intersects on subsequent ones.
    constraints.AddLessThanConstraint(b2, t.int_node, rhs2);
    constraints.MarkBlockProcessed(b1);
    constraints.MarkBlockProcessed(b2);
    constraints.Join(b3, b1);
    EXPECT_TRUE(constraints.IsLessThanConstraint(b3, t.int_node, rhs1));
    EXPECT_TRUE(constraints.IsLessThanConstraint(b3, t.int_node, other_int));
    constraints.Join(b3, b2);
    EXPECT_TRUE(constraints.IsLessThanConstraint(b3, phi_int, rhs1));
    EXPECT_FALSE(constraints.IsLessThanConstraint(b3, t.int_node, other_int));

    Phi* loop_int =
        Node::New<Phi>(zone(), 1, t.loop_merge, interpreter::Register(2));
    loop_int->set_input(0, t.int_node);
    loop_int->change_representation(ValueRepresentation::kInt32);
    ASSERT_FALSE(loop_int->IsAlias());
    constraints.AddLessThanConstraint(b3, loop_int, other_int);
    t.loop_merge->clear_is_loop();
    ASSERT_TRUE(loop_int->IsAlias());
    // Like global_ and overrides, less_than keys are normalized on insertion
    // only, so a non-conversion node demoted to an alias later conservatively
    // misses.
    EXPECT_FALSE(constraints.IsLessThanConstraint(b3, t.int_node, other_int));
  });
}

TEST_F(MaglevGraphProcessorTest, ThrowingSideEffectInvalidatesCatchKna) {
  FlagScope<bool> allow_natives(&v8_flags.allow_natives_syntax, true);
  HandleScope scope(isolate());
  const char* script = R"(
    function thrower(a) {
      a[0] = 1.5;
      throw 1;
    }
    %NeverOptimizeFunction(thrower);
    function f() {
      let a = [1, 2];
      try {
        thrower(a);
      } catch (e) {
        return a[0];
      }
    }
    %PrepareFunctionForOptimization(f);
    f();
    f();
    (f)
  )";
  Handle<JSFunction> function = RunJS<JSFunction>(script);
  auto info =
      MaglevCompilationInfo::New(isolate(), function, BytecodeOffset::None());
  Graph* graph = Graph::New(info.get());
  compiler::CurrentHeapBrokerScope current_broker(info->broker());
  PersistentHandlesScope persistent_scope(isolate());
  MaglevGraphBuilder graph_builder(isolate()->AsLocalIsolate(),
                                   info->toplevel_compilation_unit(), graph);
  ASSERT_TRUE(graph_builder.Build());

  Allocation* array_alloc = nullptr;
  CallKnownJSFunction* throwing_call = nullptr;
  BasicBlock* catch_block = nullptr;
  for (BasicBlock* block : graph->blocks()) {
    if (block->is_exception_handler_block()) {
      catch_block = block;
    }
    for (Node* node : block->nodes()) {
      if (auto* alloc = node->TryCast<Allocation>();
          alloc && alloc->object()->map() &&
          alloc->object()->map()->IsJSArrayMap()) {
        array_alloc = alloc;
      } else if (auto* call = node->TryCast<CallKnownJSFunction>()) {
        throwing_call = call;
      }
    }
  }
  ASSERT_NE(array_alloc, nullptr);
  ASSERT_NE(throwing_call, nullptr);
  ASSERT_NE(catch_block, nullptr);

  compiler::MapRef array_map = *array_alloc->object()->map();
  ASSERT_FALSE(array_map.is_stable());
  auto init_fresh_map = [&](KnownNodeAspects& kna) {
    NodeInfo* entry_info = kna.GetOrCreateInfoFor(info->broker(), array_alloc);
    ASSERT_TRUE(entry_info->SetPossibleMaps(
        PossibleMaps{array_map}, /*any_map_is_unstable=*/true,
        NodeType::kJSArray, info->broker(), kna));
    kna.MarkSideEffectsRequireInvalidation();
    ASSERT_FALSE(entry_info->maps_are_stale());
  };

  // 1. RecomputeKnownNodeAspectsProcessor must invalidate unstable maps before
  // merging KNA into the catch block (prior to any SetPendingMessage inside
  // it).
  ReachableExceptionHandlerTracker tracker(graph);
  RecomputeKnownNodeAspectsProcessor kna_processor(graph, tracker);
  kna_processor.PreProcessGraph(graph);
  init_fresh_map(kna_processor.known_node_aspects());
  ProcessingState state(graph, 0);
  kna_processor.Process(throwing_call, state);
  KnownNodeAspects::Ptr catch_kna =
      catch_block->state()->CloneKnownNodeAspects();
  const NodeInfo* catch_info = catch_kna->TryGetInfoFor(array_alloc);
  ASSERT_NE(catch_info, nullptr);
  EXPECT_TRUE(catch_info->maps_are_stale());

  // 2. MaglevReducer::AttachExtraInfoAndAddToGraph must invalidate unstable
  // maps before invoking AttachExceptionHandlerInfo.
  struct RecordingBase {
    KnownNodeAspects::Ptr kna;
    DeoptFrame* lazy_frame;
    ValueNode* tracked;
    bool stale_at_attach = false;
    bool attached = false;

    KnownNodeAspects& known_node_aspects() { return *kna; }
    std::tuple<DeoptFrame*, interpreter::Register, int>
    GetDeoptFrameForLazyDeopt(bool) {
      return {lazy_frame, interpreter::Register::virtual_accumulator(), 1};
    }
    void AttachExceptionHandlerInfo(NodeBase* node) {
      new (node->exception_handler_info()) ExceptionHandlerInfo();
      const NodeInfo* info = kna->TryGetInfoFor(tracked);
      stale_at_attach = info != nullptr && info->maps_are_stale();
      attached = true;
    }
  };
  RecordingBase base{KnownNodeAspects::New(graph->kna_pool()),
                     &throwing_call->lazy_deopt_info()->top_frame(),
                     array_alloc};
  init_fresh_map(*base.kna);

  MaglevReducer<RecordingBase> reducer(&base, graph,
                                       info->toplevel_compilation_unit());
  reducer.set_current_block(graph->blocks()[0]);
  ValueNode* ctx = throwing_call->ContextInput().node();
  reducer.AddNewNodeNoInputConversion<ToName>({ctx, array_alloc});
  reducer.FlushNodesToBlock();
  EXPECT_TRUE(base.attached);
  EXPECT_TRUE(base.stale_at_attach);

  persistent_scope.Detach();
}

namespace {

struct ForwardNodeBaseOnlyProcessor {
  ProcessResult Process(NodeBase*, const ProcessingState&) {
    return ProcessResult::kContinue;
  }
};

struct BackwardNodeBaseOnlyProcessor {
  ProcessResult Process(NodeBase*) { return ProcessResult::kContinue; }
};

struct ConstNodeBaseOnlyProcessor {
  ProcessResult Process(NodeBase*, const ProcessingState&) const {
    return ProcessResult::kContinue;
  }
};

struct InheritedNodeBaseOnlyProcessor : ForwardNodeBaseOnlyProcessor {};

struct OverloadedProcessor {
  ProcessResult Process(NodeBase*, const ProcessingState&) {
    return ProcessResult::kContinue;
  }
  ProcessResult Process(Phi*, const ProcessingState&) {
    return ProcessResult::kContinue;
  }
};

struct HidingNodeBaseOnlyProcessor : OverloadedProcessor {
  ProcessResult Process(NodeBase*, const ProcessingState&) {
    return ProcessResult::kContinue;
  }
};

struct UsingOverloadedProcessor : OverloadedProcessor {
  using OverloadedProcessor::Process;
  ProcessResult Process(Int32Add*, const ProcessingState&) {
    return ProcessResult::kContinue;
  }
};

struct TemplatedProcessor {
  template <typename NodeT>
  ProcessResult Process(NodeT*, const ProcessingState&) {
    return ProcessResult::kContinue;
  }
};

static_assert(detail::HasOnlyNodeBaseProcess<ForwardNodeBaseOnlyProcessor>);
static_assert(detail::HasOnlyNodeBaseProcess<BackwardNodeBaseOnlyProcessor>);
static_assert(detail::HasOnlyNodeBaseProcess<ConstNodeBaseOnlyProcessor>);
static_assert(detail::HasOnlyNodeBaseProcess<InheritedNodeBaseOnlyProcessor>);
static_assert(detail::HasOnlyNodeBaseProcess<HidingNodeBaseOnlyProcessor>);
static_assert(!detail::HasOnlyNodeBaseProcess<OverloadedProcessor>);
static_assert(!detail::HasOnlyNodeBaseProcess<UsingOverloadedProcessor>);
static_assert(!detail::HasOnlyNodeBaseProcess<TemplatedProcessor>);
static_assert(!detail::HasOnlyNodeBaseProcess<
              NodeMultiProcessor<ForwardNodeBaseOnlyProcessor>>);

}  // namespace

}  // namespace maglev
}  // namespace internal
}  // namespace v8

#endif  // V8_ENABLE_MAGLEV
