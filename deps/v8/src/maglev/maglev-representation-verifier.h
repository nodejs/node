// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_MAGLEV_MAGLEV_REPRESENTATION_VERIFIER_H_
#define V8_MAGLEV_MAGLEV_REPRESENTATION_VERIFIER_H_

#include "src/maglev/maglev-graph-processor.h"
#include "src/maglev/maglev-graph.h"
#include "src/maglev/maglev-ir.h"
#include "src/maglev/maglev-reducer.h"

namespace v8::internal::maglev {

class MaglevRepresentationVerifier {
 public:
  explicit MaglevRepresentationVerifier(Graph* graph);

  void PreProcessGraph(Graph* graph) {}
  void PostProcessGraph(Graph* graph) {}
  BlockProcessResult PreProcessBasicBlock(BasicBlock* block);
  BlockProcessResult PostProcessBasicBlock(BasicBlock* block);
  void PostPhiProcessing() {}

  ProcessResult Process(NodeBase* node, const ProcessingState& state);

 private:
  MaglevReducer<MaglevRepresentationVerifier> reducer_;
};

}  // namespace v8::internal::maglev

#endif  // V8_MAGLEV_MAGLEV_REPRESENTATION_VERIFIER_H_
