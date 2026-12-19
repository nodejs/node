// Copyright 2025 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_MAGLEV_MAGLEV_INLINING_H_
#define V8_MAGLEV_MAGLEV_INLINING_H_

#include "src/compiler/heap-refs.h"
#include "src/compiler/js-heap-broker.h"
#include "src/maglev/maglev-basic-block.h"
#include "src/maglev/maglev-compilation-info.h"
#include "src/maglev/maglev-compilation-unit.h"
#include "src/maglev/maglev-graph-builder.h"
#include "src/maglev/maglev-graph-processor.h"
#include "src/maglev/maglev-ir.h"
#include "src/maglev/maglev-tracer.h"

namespace v8::internal::maglev {

// Lowers each ReturnedValue in-place to a tagging conversion. Runs before
// AnyUseMarkingProcessor, so unused conversions are unwrapped from deopt frames
// during marking and removed by DeadNodeSweepingProcessor.
class ReturnedValueRepresentationSelector {
 public:
  void PreProcessGraph(Graph* graph) {}
  void PostProcessGraph(Graph* graph) {}
  BlockProcessResult PostProcessBasicBlock(BasicBlock* block) {
    return BlockProcessResult::kContinue;
  }
  BlockProcessResult PreProcessBasicBlock(BasicBlock* block) {
    return BlockProcessResult::kContinue;
  }
  void PostPhiProcessing() {}
  ProcessResult Process(NodeBase* node, const ProcessingState& state) {
    return ProcessResult::kContinue;
  }
  V8_EXPORT_PRIVATE ProcessResult Process(ReturnedValue* node,
                                          const ProcessingState& state);
};

class MaglevInliner {
 public:
  explicit MaglevInliner(Graph* graph)
      : graph_(graph),
        tracer_(graph->compilation_info()),
        flags_(graph->compilation_info()->flags()) {}

  V8_EXPORT_PRIVATE bool Run();

 private:
  Graph* graph_;
  Tracer tracer_;
  const CompilationFlags flags_;

  bool returned_constant_function_ = false;

  int GetExistingInlinedSize(MaglevCallSiteInfo* call_site) const;

  compiler::JSHeapBroker* broker() const { return graph_->broker(); }
  Zone* zone() const { return graph_->zone(); }

  bool is_tracing_enabled() const { return graph_->is_tracing_enabled(); }

  bool CanInlineCall();
  MaglevCallSiteInfo* ChooseNextCallSite();
  bool InlineCallSites();
  void RunOptimizer();

  enum class InliningResult {
    kDone,
    kFail,
    kAbort,
  };
  InliningResult BuildInlineFunction(MaglevCallSiteInfo* call_site,
                                     bool is_small);

  // Truncates the graph at the given basic block `block`.  All blocks
  // following `block` (exclusive) are removed from the graph and returned.
  // `block` itself is removed from the graph and not returned.
  std::vector<BasicBlock*> TruncateGraphAt(BasicBlock* block);

  void RegisterNode(MaglevGraphBuilder& builder, Node* node) {
    if (builder.has_graph_labeller()) {
      builder.graph_labeller()->RegisterNode(node);
    }
  }

  bool ShouldPrintMaglevGraph() const {
    if (graph_->compilation_info()->is_turbolev()) {
      return v8_flags.trace_turbo_graph || v8_flags.print_turbolev_frontend;
    }
    return v8_flags.print_maglev_graphs && is_tracing_enabled();
  }

  CodeTracer* GetCodeTracer() const;
  void PrintMaglevGraph(const char* msg,
                        compiler::OptionalSharedFunctionInfoRef ref = {});

  static void UpdatePredecessorsOf(BasicBlock* block, BasicBlock* prev_pred,
                                   BasicBlock* new_pred);
};

}  // namespace v8::internal::maglev

#endif  // V8_MAGLEV_MAGLEV_INLINING_H_
