// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_MAGLEV_MAGLEV_NODE_CLONING_H_
#define V8_MAGLEV_MAGLEV_NODE_CLONING_H_

#include "src/maglev/maglev-ir.h"
#include "src/zone/zone-containers.h"

namespace v8::internal::maglev {

class Graph;

// Clones nodes for passes that duplicate parts of the graph, e.g. loop peeling.
// Maps each value to its clone, and remaps the inputs and deopt frames of later
// clones through that mapping. Cloning Allocation nodes requires a
// post-graph-building graph prior to escape analysis and allocation folding.
class NodeCloner {
 public:
  explicit NodeCloner(Graph* graph);

  // Whether CloneNodeInto supports {node}.
  static bool CanClone(Node* node);
  // Whether CloneControlNode supports {node}.
  static bool CanClone(ControlNode* node);

  // Maps {phi} to its input {index}, for clones on the path through that
  // predecessor, e.g. a loop body peeled off the forward edge.
  void MapPhiToInput(Phi* phi, int index);
  // Returns what {value} maps to, or {value} if it is not mapped.
  ValueNode* Lookup(ValueNode* value) const;

  // Clones {src}, which is neither a Phi nor a control node, and appends the
  // clone to {block}. An Identity is not cloned, but mapped to what its input
  // maps to.
  void CloneNodeInto(Node* src, BasicBlock* block);
  // Clones {src} into the merge state of {block}, which has as many
  // predecessors as the block of {src}.
  Phi* ClonePhiInto(Phi* src, BasicBlock* block);
  // Clones {src}. The clone has the targets of {src} and no owner.
  ControlNode* CloneControlNode(ControlNode* src);

 private:
  using ValueMap = ZoneAbslFlatHashMap<ValueNode*, ValueNode*>;

  void Map(ValueNode* from, ValueNode* to);
  Allocation* CloneAllocation(Allocation* src);

  // Wires up {clone}, a raw copy of {src}: remaps its inputs, gives it its own
  // deopt frames and exception handler info, and registers it with the graph
  // labeller.
  void InitClone(NodeBase* src, NodeBase* clone);
  void RemapDeoptInfo(NodeBase* src, NodeBase* clone);
  DeoptFrame* CloneDeoptFrame(const DeoptFrame& src, bool is_lazy);
  void RegisterClone(NodeBase* clone, const NodeBase* src);

  Zone* zone() const;

  Graph* const graph_;
  ValueMap value_map_;
};

}  // namespace v8::internal::maglev

#endif  // V8_MAGLEV_MAGLEV_NODE_CLONING_H_
