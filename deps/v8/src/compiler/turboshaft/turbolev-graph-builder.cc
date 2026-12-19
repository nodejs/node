// Copyright 2023 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/compiler/turboshaft/turbolev-graph-builder.h"

#include <limits>
#include <memory>
#include <optional>
#include <type_traits>

#include "src/api/api.h"
#include "src/base/logging.h"
#include "src/base/macros.h"
#include "src/base/small-vector.h"
#include "src/base/strong-alias.h"
#include "src/base/vector.h"
#include "src/codegen/bailout-reason.h"
#include "src/codegen/interface-descriptors-inl.h"
#include "src/codegen/optimized-compilation-info.h"
#include "src/codegen/signature.h"
#include "src/common/globals.h"
#include "src/compiler/access-builder.h"
#include "src/compiler/bytecode-analysis.h"
#include "src/compiler/bytecode-liveness-map.h"
#include "src/compiler/frame-states.h"
#include "src/compiler/globals.h"
#include "src/compiler/js-call-reducer.h"
#include "src/compiler/js-heap-broker.h"
#include "src/compiler/js-inlining.h"
#include "src/compiler/node-origin-table.h"
#include "src/compiler/turboshaft/access-builder.h"
#include "src/compiler/turboshaft/assembler.h"
#include "src/compiler/turboshaft/graph.h"
#include "src/compiler/turboshaft/index.h"
#include "src/compiler/turboshaft/machine-optimization-reducer.h"
#include "src/compiler/turboshaft/operations.h"
#include "src/compiler/turboshaft/opmasks.h"
#include "src/compiler/turboshaft/phase.h"
#include "src/compiler/turboshaft/representations.h"
#include "src/compiler/turboshaft/required-optimization-reducer.h"
#include "src/compiler/turboshaft/sidetable.h"
#include "src/compiler/turboshaft/simplified-optimization-reducer.h"
#include "src/compiler/turboshaft/snapshot-table.h"
#include "src/compiler/turboshaft/turbolev-early-lowering-reducer-inl.h"
#include "src/compiler/turboshaft/turbolev-frontend-pipeline.h"
#include "src/compiler/turboshaft/utils.h"
#include "src/compiler/turboshaft/value-numbering-reducer.h"
#include "src/compiler/turboshaft/variable-reducer.h"
#include "src/compiler/write-barrier-kind.h"
#include "src/deoptimizer/deoptimize-reason.h"
#include "src/deoptimizer/translated-state.h"
#include "src/handles/global-handles-inl.h"
#include "src/handles/handles.h"
#include "src/interpreter/bytecode-register.h"
#include "src/maglev/maglev-basic-block.h"
#include "src/maglev/maglev-compilation-info.h"
#include "src/maglev/maglev-compilation-unit.h"
#include "src/maglev/maglev-graph-builder.h"
#include "src/maglev/maglev-graph-labeller.h"
#include "src/maglev/maglev-graph-processor.h"
#include "src/maglev/maglev-graph-verifier.h"
#include "src/maglev/maglev-ir-inl.h"
#include "src/maglev/maglev-ir.h"
#include "src/maglev/maglev-node-type.h"
#include "src/objects/contexts.h"
#include "src/objects/dictionary.h"
#include "src/objects/elements-kind.h"
#include "src/objects/feedback-vector.h"
#include "src/objects/heap-object.h"
#include "src/objects/js-array-buffer.h"
#include "src/objects/map.h"
#include "src/objects/objects.h"
#include "src/objects/property-cell.h"
#if V8_ENABLE_WEBASSEMBLY
#include "src/wasm/canonical-types.h"
#include "src/wasm/wasm-module.h"
#include "src/wasm/wasm-objects-inl.h"
#endif  // V8_ENABLE_WEBASSEMBLY
#include "src/zone/zone-containers.h"

namespace v8::internal::compiler::turboshaft {

#ifdef DEBUG
#define TRACE(x)                                               \
  do {                                                         \
    if (V8_UNLIKELY(v8_flags.trace_turbolev_graph_building)) { \
      StdoutStream() << x << std::endl;                        \
    }                                                          \
  } while (false)
#else
#define TRACE(x)
#endif

#include "src/compiler/turboshaft/define-assembler-macros.inc"

namespace {

MachineType MachineTypeFor(maglev::ValueRepresentation repr) {
  switch (repr) {
    case maglev::ValueRepresentation::kAnyTagged:
    case maglev::ValueRepresentation::kTaggedSigned:
    case maglev::ValueRepresentation::kTaggedPointer:
      return MachineType::AnyTagged();
    case maglev::ValueRepresentation::kInt32:
      return MachineType::Int32();
    case maglev::ValueRepresentation::kUint32:
      return MachineType::Uint32();
    case maglev::ValueRepresentation::kIntPtr:
      return MachineType::IntPtr();
    case maglev::ValueRepresentation::kRawPtr:
      return MachineType::IntPtr();
    case maglev::ValueRepresentation::kFloat64:
      return MachineType::Float64();
    case maglev::ValueRepresentation::kHoleyFloat64:
      return MachineType::HoleyFloat64();
    case maglev::ValueRepresentation::kNone:
      UNREACHABLE();
  }
  UNREACHABLE();
}

}  // namespace

template <typename T, typename... Nodes>
concept Either = (std::is_same_v<T, Nodes> || ...);

// A SnapshotTable mapping exception phi owner registers to the Maglev node that
// flows into them, tracked per predecessor. See BlockOriginTrackingReducer.
using MaglevNodeTable = SnapshotTable<const maglev::ValueNode*>;
using MaglevNodeKey = MaglevNodeTable::Key;
using MaglevNodeSnapshot = MaglevNodeTable::Snapshot;

// This reducer tracks the Maglev origin of the Turboshaft blocks that we build
// during the translation. This is then used when reordering Phi inputs.
template <class Next>
class BlockOriginTrackingReducer : public Next {
 public:
  TURBOSHAFT_REDUCER_BOILERPLATE(BlockOriginTracking)

  void SetMaglevInputBlock(const maglev::BasicBlock* block) {
    maglev_input_block_ = block;
  }
  const maglev::BasicBlock* maglev_input_block() const {
    return maglev_input_block_;
  }
  void Bind(Block* block) {
    Next::Bind(block);
    DCHECK_NOT_NULL(maglev_input_block_);
    turboshaft_block_origins_[block->index()] = maglev_input_block_;
    StartExceptionPhiInputSnapshot(block);
  }

  // Seals the previously bound block's Maglev-node snapshot and starts
  // {block}'s by resetting the table to its predecessors, so that
  // GetExceptionPhiInput resolves the exception-phi input as recorded by
  // its (single) throwing predecessor.
  void StartExceptionPhiInputSnapshot(Block* block) {
    if (!exception_phi_input_table_.IsSealed()) {
      DCHECK_NOT_NULL(exception_phi_input_snapshot_block_);
      block_to_exception_phi_input_snapshot_[exception_phi_input_snapshot_block_
                                                 ->index()]
          .Set(exception_phi_input_table_.Seal());
    }
    exception_phi_input_predecessors_.clear();
    for (const Block* pred : block->PredecessorsIterable()) {
      MaglevNodeTable::MaybeSnapshot pred_snapshot =
          block_to_exception_phi_input_snapshot_[pred->index()];
      DCHECK(pred_snapshot.has_value());
      exception_phi_input_predecessors_.push_back(pred_snapshot.value());
    }
    // We intentionally don't pass a merge function: GetExceptionPhiInput
    // is only ever read in a block dominated by a single throwing predecessor,
    // so we never depend on a real merge (for a block with several
    // predecessors, values that diverged since the common ancestor are simply
    // dropped).
    // TODO(dmercadier): avoid tracking a snapshot for every block. We could
    // instead always start a fresh snapshot and, right before
    // InsertTaggingForPhis, seed one with the single throwing predecessor's
    // snapshot.
    exception_phi_input_table_.StartNewSnapshot(
        base::VectorOf(exception_phi_input_predecessors_));
    exception_phi_input_snapshot_block_ = block;
  }

  const maglev::BasicBlock* GetMaglevOrigin(const Block* block) {
    DCHECK_NOT_NULL(turboshaft_block_origins_[block->index()]);
    return turboshaft_block_origins_[block->index()];
  }

  void SetExceptionPhiInput(interpreter::Register reg,
                            const maglev::ValueNode* node) {
    if (__ generating_unreachable_operations()) return;
    exception_phi_input_table_.Set(ExceptionPhiInputKeyFor(reg), node);
  }
  const maglev::ValueNode* GetExceptionPhiInput(interpreter::Register reg) {
    return exception_phi_input_table_.Get(ExceptionPhiInputKeyFor(reg));
  }

  SourcePosition GetSourcePositionFor(OpIndex index) {
    return SourcePosition::Unknown();
  }

 private:
  // Returns the (lazily created) SnapshotTable key tracking the Maglev node of
  // {reg}'s exception phi.
  MaglevNodeKey ExceptionPhiInputKeyFor(interpreter::Register reg) {
    auto it = register_to_exception_phi_input_key_.find(reg.index());
    if (it == register_to_exception_phi_input_key_.end()) {
      it =
          register_to_exception_phi_input_key_
              .insert({reg.index(), exception_phi_input_table_.NewKey(nullptr)})
              .first;
    }
    return it->second;
  }

  const maglev::BasicBlock* maglev_input_block_ = nullptr;
  GrowingBlockSidetable<const maglev::BasicBlock*> turboshaft_block_origins_{
      __ phase_zone()};

  // {exception_phi_input_table_} maps each exception phi's owner register to
  // the Maglev node that flows into it, tracked per predecessor. It is used
  // when translating exception phis, which might need to be re-tagged depending
  // on the Maglev ValueRepresentation of their input (e.g. to distinguish Int32
  // from Uint32, or Float64 from HoleyFloat64). We can't key this on the
  // Turboshaft OpIndex of the value, because reducers can collapse Maglev nodes
  // with distinct representations to a single OpIndex; the Maglev node, on the
  // other hand, uniquely determines the representation. Because the value can
  // differ per throwing predecessor, we snapshot the table in lockstep with
  // block binds (like VariableReducer does for Variables).
  MaglevNodeTable exception_phi_input_table_{__ phase_zone()};
  ZoneUnorderedMap<int, MaglevNodeKey> register_to_exception_phi_input_key_{
      __ phase_zone()};
  GrowingBlockSidetable<MaglevNodeTable::MaybeSnapshot>
      block_to_exception_phi_input_snapshot_{__ phase_zone()};
  const Block* exception_phi_input_snapshot_block_ = nullptr;
  ZoneVector<MaglevNodeSnapshot> exception_phi_input_predecessors_{
      __ phase_zone()};
};

class GeneratorAnalyzer {
  // A document explaning how generators are handled by the translation can be
  // found here:
  //
  //     https://docs.google.com/document/d/1-iFoVuvpIEjA9dtSsOjmKL5vAzzvf0cKI6f4zaObiV8/edit?usp=sharing
  //
  //
  // Because of generator resumes, Maglev graphs can have edges that bypass loop
  // headers. This actually happens everytime a loop contains a `yield`.
  // In Turboshaft, however, the loop header must always dominate every block in
  // the loop, and thus does not allow such edges that bypass the loop header.
  // For instance,
  //
  //     function* foo() {
  //       for (let i = 0; i < 10; i++) {
  //         if (i % 2 == 0) {
  //           yield i;
  //         }
  //       }
  //     }
  //
  // The corresponding Maglev graph will look something like (this is a little
  // bit simplified since details don't matter much for this high level
  // explanation; the drawing in FindLoopHeaderBypasses below gives a more
  // precise view of what the Maglev graph looks like):
  //
  //                       + 1 ------+
  //                       | Switch  |
  //                       +---------+
  //                        /      \
  //                      /          \      |----------------------|
  //                    /              \    |                      |
  //                  /                 v   v                      |
  //                /              + 2 --------+                   |
  //              /                | Loop      |                   |
  //             |                 +-----------+                   |
  //             |                      |                          |
  //             |                      |                          |
  //             v                      v                          |
  //        + 4 ------+             + 3 --------------+            |
  //        | Resume  |             | Branch(i%2==0)  |            |
  //        +---------+             +-----------------+            |
  //            |                     /        \                   |
  //            |                    /          \                  |
  //            |                   /            \                 |
  //            |             + 5 -------+        |                |
  //            |             | yield i  |        |                |
  //            |             +----------+        |                |
  //            |                                 |                |
  //            |----------------------------|    |                |
  //                                         |    |                |
  //                                         v    v                |
  //                                    + 6 ----------+            |
  //                                    | i++         |            |
  //                                    | backedge    |            |
  //                                    +-------------+            |
  //                                           |                   |
  //                                           |-------------------|
  //
  // In this graph, the edge from block 4 to block 6 bypasses the loop header.
  //
  //
  // Note that it's even possible that the graph contains no forward path from
  // the loop header to the backedge. This happens for instance when the loop
  // body always unconditionally yields. In such cases, the backedge is always
  // reached through the main resume switch. For instance:
  //
  //     function* foo() {
  //       for (let i = 0; i < 10; i++) {
  //         yield i;
  //       }
  //     }
  //
  // Will produce the following graph:
  //
  //                       + 1 ------+
  //                       | Switch  |
  //                       +---------+
  //                        /      \
  //                      /          \      |-------------|
  //                    /              \    |             |
  //                  /                 v   v             |
  //                /              + 2 --------+          |
  //              /                | Loop      |          |
  //             |                 +-----------+          |
  //             |                      |                 |
  //             |                      |                 |
  //             v                      v                 |
  //        + 4 ------+             + 3 -------+          |
  //        | Resume  |             | yield i  |          |
  //        +---------+             +----------+          |
  //             |                                        |
  //             |                                        |
  //             |----------------------------------------|
  //
  //
  // GeneratorAnalyzer finds the loop in the Maglev graph, and finds the
  // generator resume edges that bypass loops headers. The GraphBuilder then
  // uses this information to re-route such edges to loop headers and insert
  // secondary switches. For instance, the graph right above will be transformed
  // to something like this:
  //
  //                       + 1 ------+
  //                       | Switch  |
  //                       +---------+
  //                          |  |
  //                          |  |
  //                          v  v
  //                     + 2 --------+
  //                     | p1 = phi  |
  //                     +-----------+
  //                          |
  //                          |    |-----------------------|
  //                          |    |                       |
  //                          v    v                       |
  //                     + 3 -----------------+            |
  //                     | Loop               |            |
  //                     | p2 = phi(p1,...)   |            |
  //                     +--------------------+            |
  //                           |                           |
  //                           |                           |
  //                           v                           |
  //                     + 4 -----------+                  |
  //                     | Switch(p2)   |                  |
  //                     +--------------+                  |
  //                       /       \                       |
  //                     /           \                     |
  //                   /               \                   |
  //                 v                   v                 |
  //           + 5 --------+        + 6 --------+          |
  //           | Resume    |        | yield i   |          |
  //           +-----------+        +-----------+          |
  //                 |                                     |
  //                 |                                     |
  //                 |-------------------------------------|

 public:
  explicit GeneratorAnalyzer(Zone* phase_zone)
      : block_to_header_(phase_zone), visit_queue_(phase_zone) {}

  void Analyze(maglev::Graph* graph) {
    for (auto it = graph->rbegin(); it != graph->rend(); ++it) {
      if ((*it)->is_loop()) {
        FindLoopBody(it);
      }
    }

    FindLoopHeaderBypasses(graph);
  }

  bool JumpBypassesHeader(const maglev::BasicBlock* target) {
    return block_to_innermost_bypassed_header_.contains(target);
  }

  const maglev::BasicBlock* GetInnermostBypassedHeader(
      const maglev::BasicBlock* target) {
    DCHECK(JumpBypassesHeader(target));
    return block_to_innermost_bypassed_header_[target];
  }

  bool HeaderIsBypassed(const maglev::BasicBlock* header) {
    DCHECK(header->is_loop());
    return bypassed_headers_.contains(header);
  }

  const maglev::BasicBlock* GetLoopHeader(const maglev::BasicBlock* node) {
    if (auto it = block_to_header_.find(node); it != block_to_header_.end()) {
      return it->second;
    }
    return nullptr;
  }

  bool has_header_bypasses() const { return !bypassed_headers_.empty(); }

 private:
  // We consider that every block in between the loop header and the backedge
  // belongs to the loop. This is a little bit more conservative than necessary
  // and might include blocks that in fact cannot reach the backedge, but it
  // makes dealing with exception blocks easier (because they have no explicit
  // predecessors in Maglev).
  void FindLoopBody(maglev::BlockConstReverseIterator it) {
    const maglev::BasicBlock* header = *it;
    DCHECK(header->is_loop());

    --it;  // Skipping the header, since we consider its loop header to be the
           // header of their outer loop (if any).

    const maglev::BasicBlock* backedge_block = header->backedge_predecessor();
    if (backedge_block == header) {
      // This is a 1-block loop. Since headers are part of the outer loop, we
      // have nothing to mark.
      return;
    }

    block_to_header_.insert_or_assign(backedge_block, header);

    for (; *it != backedge_block; --it) {
      const maglev::BasicBlock* curr = *it;
      // Update header iff {curr} doesn't exist as a key. If it does,
      // {curr} is part of an inner loop.
      block_to_header_.try_emplace(curr, header);
    }
  }

  void FindLoopHeaderBypasses(maglev::Graph* graph) {
    // As mentioned earlier, Maglev graphs for resumable generator functions
    // always start with a main dispatch switch in the 3rd block:
    //
    //
    //                       + 1 -----------------+
    //                       | InitialValues...   |
    //                       | Jump               |
    //                       +--------------------+
    //                                  |
    //                                  |
    //                                  v
    //                       + 2 --------------------+
    //                       | BranchIfRootConstant  |
    //                       +-----------------------+
    //                          /                  \
    //                         /                     \
    //                        /                        \
    //                       /                           \
    //                      v                              v
    //              + 3 ----------+                  + 4 --------------+
    //              | Load state  |                  | Initial setup   |
    //              | Switch      |                  | return          |
    //              +-------------+                  +-----------------+
    //                /    |    \
    //               /     |     \
    //              v      v      v
    //          Resuming in various places
    //
    //
    //
    // In order to find loop header bypasses, we are looking for cases where
    // the destination of the dispatch switch (= the successors of block 3) are
    // inside a loop.

    constexpr int kGeneratorSwitchBLockIndex = 2;
    maglev::BasicBlock* generator_switch_block =
        graph->blocks()[kGeneratorSwitchBLockIndex];
    DCHECK(generator_switch_block->control_node()->Is<maglev::Switch>());

    for (maglev::BasicBlock* target : generator_switch_block->successors()) {
      const maglev::BasicBlock* innermost_header = GetLoopHeader(target);

      if (innermost_header) {
        // This case bypasses a loop header.
        RecordHeadersForBypass(target, innermost_header);
      }
    }
  }

  void RecordHeadersForBypass(maglev::BasicBlock* initial_target,
                              const maglev::BasicBlock* innermost_header) {
    block_to_innermost_bypassed_header_[initial_target] = innermost_header;
    bypassed_headers_.insert(innermost_header);

    for (const maglev::BasicBlock* outer_header =
             GetLoopHeader(innermost_header);
         outer_header; outer_header = GetLoopHeader(outer_header)) {
      bypassed_headers_.insert(outer_header);
    }
  }

  // Map from blocks inside loops to the header of said loops.
  ZoneAbslFlatHashMap<const maglev::BasicBlock*, const maglev::BasicBlock*>
      block_to_header_;

  // Map from jump target to the innermost header they bypass.
  std::unordered_map<const maglev::BasicBlock*, const maglev::BasicBlock*>
      block_to_innermost_bypassed_header_;
  // Set of headers that are bypassed because of generator resumes.
  std::unordered_set<const maglev::BasicBlock*> bypassed_headers_;

  // {visit_queue_} is used in FindLoopBody to store nodes that still need to be
  // visited. It is an instance variable in order to reuse its memory more
  // efficiently.
  ZoneVector<const maglev::BasicBlock*> visit_queue_;
};

#define GET_FRAME_STATE_MAYBE_ABORT(name, deopt_info)    \
  auto _maybe_frame_state = BuildFrameState(deopt_info); \
  if (!_maybe_frame_state.has_value()) {                 \
    DCHECK(bailout_->has_value());                       \
    return maglev::ProcessResult::kAbort;                \
  }                                                      \
  auto name = _maybe_frame_state.value();

constexpr bool TooManyArgumentsForCall(size_t arguments_count) {
  constexpr int kCalleeCount = 1;
  constexpr int kFrameStateCount = 1;
  return (arguments_count + kCalleeCount + kFrameStateCount) >
         std::numeric_limits<decltype(Operation::input_count)>::max();
}

#define BAILOUT_IF_TOO_MANY_ARGUMENTS_FOR_CALL(count) \
  {                                                   \
    if (TooManyArgumentsForCall(count)) {             \
      *bailout_ = BailoutReason::kTooManyArguments;   \
      return maglev::ProcessResult::kAbort;           \
    }                                                 \
  }

#define GENERATE_AND_MAP_BUILTIN_CALL(node, builtin, frame_state, arguments, \
                                      ...)                                   \
  BAILOUT_IF_TOO_MANY_ARGUMENTS_FOR_CALL(arguments.size());                  \
  SetMap(node, GenerateBuiltinCall(node, builtin, frame_state, arguments,    \
                                   ##__VA_ARGS__));

// Turboshaft's MachineOptimizationReducer will sometimes detect that the
// condition for a DeoptimizeIf is always true, and replace it with an
// unconditional Deoptimize. When this happens, the assembler doesn't emit
// anything until the next reachable block is bound, which can lead to some
// Variable or OpIndex being Invalid, which can break some assumptions. To avoid
// this, the RETURN_IF_UNREACHABLE macro can be used to early-return.
#define RETURN_IF_UNREACHABLE()                 \
  if (__ generating_unreachable_operations()) { \
    return maglev::ProcessResult::kContinue;    \
  }

// TODO(dmercadier): LazyDeoptOnThrow is currently not very cleanly dealt with.
// In Maglev, it is a property of the ExceptionHandlerInfo, which is use by all
// throwing nodes and is created in a single place
// (MaglevGraphBuilder::AttachExceptionHandlerInfo). However, during the
// translation, we create different kind of calls from different places (Call,
// CallBuiltin_XXX, CallRuntime_XXX), and non-call nodes can also
// LazyDeoptOnThrow (such as GenericBinop) and we always have to manually
// remember to pass ShouldLazyDeoptOnThrow, which is easy to forget, which can
// then easily lead to bugs. A few ideas come to mind:
//
//  - Make ShouldLazyDeoptOnThrow non-optional on all throwing nodes. This is a
//    bit verbose, but at least we won't forget it.
//
//  - Make ThrowingScope automatically annotate all throwing nodes that are
//    emitted while the scope is active. The Assembler would be doing most of
//    the work: it would have a "LazyDeoptOnThrowScope" or something similar,
//    and any throwing node emitted during this scope would have the
//    LazyDeoptOnThrow property added as needed. All throwing nodes have a
//    {lazy_deopt_on_throw} field defined by THROWING_OP_BOILERPLATE (except
//    calls, but we could add it), so it shouldn't be very hard for the
//    Assembler to deal with this in a unified way.
//    The downside of this approach is that the interaction between this and
//    {current_catch_block} (in particular with nested scopes) might introduce
//    even more complexity and magic in the assembler.

class GraphBuildingNodeProcessor {
 public:
  using AssemblerT =
      Assembler<BlockOriginTrackingReducer, TurbolevEarlyLoweringReducer,
                SimplifiedOptimizationReducer, MachineOptimizationReducer,
                VariableReducer, RequiredOptimizationReducer,
                ValueNumberingReducer>;

  GraphBuildingNodeProcessor(
      PipelineData* data, Graph& graph, Zone* temp_zone,
      maglev::MaglevCompilationUnit* maglev_compilation_unit,
      std::optional<BailoutReason>* bailout)
      : data_(data),
        temp_zone_(temp_zone),
        assembler_(data, graph, graph, temp_zone),
        maglev_compilation_unit_(maglev_compilation_unit),
        node_mapping_(temp_zone),
        phi_constant_mapping_(temp_zone),
        regs_to_vars_(temp_zone),
        loop_single_edge_predecessors_(temp_zone),
        generator_analyzer_(temp_zone),
        bailout_(bailout) {}

  void PreProcessGraph(maglev::Graph* graph) {
    block_mapping_ =
        temp_zone_->NewVector<Block*>(graph->max_block_id(), nullptr);
    for (maglev::BasicBlock* block : *graph) {
      DCHECK_NULL(block_mapping_[block->id()]);
      block_mapping_[block->id()] =
          block->is_loop() ? __ NewLoopHeader() : __ NewBlock();
    }
    // Bind the 1st block now so that entry-block setup operations (Parameters,
    // shared constants like undefined/native_context, and OSR budget reset) can
    // be emitted before visiting blocks. Maglev constants themselves are
    // emitted lazily in Map() (and right before Jump for forward Phi inputs)
    // so they don't stay live from the entry block across the whole function.
    const maglev::BasicBlock* first_maglev_block = graph->blocks().front();
    __ SetMaglevInputBlock(first_maglev_block);
    __ Bind(Map(first_maglev_block));

    // Initializing undefined constant so that we don't need to recreate it too
    // often.
    undefined_value_ = __ HeapConstant(local_factory_->undefined_value());

    if (maglev_compilation_unit_->bytecode()
            .incoming_new_target_or_generator_register()
            .is_valid()) {
      // The Maglev graph might contain a RegisterInput for
      // kJavaScriptCallNewTargetRegister later in the graph, which in
      // Turboshaft is represented as a Parameter. We create this Parameter
      // here, because the Instruction Selector tends to be unhappy when
      // Parameters are defined late in the graph.
      int new_target_index = Linkage::GetJSCallNewTargetParamIndex(
          maglev_compilation_unit_->parameter_count());
      new_target_param_ = __ Parameter<Object>(new_target_index, "%new.target");
    }

    if (graph->has_resumable_generator()) {
      generator_analyzer_.Analyze(graph);

      dummy_object_input_ = __ SmiZeroConstant();
      dummy_word32_input_ = __ Word32Constant(0);
      dummy_float64_input_ = __ Float64Constant(0);

      header_switch_input_ = __ NewVariable(RegisterRepresentation::Word32());
      loop_default_generator_value_ = __ Word32Constant(kDefaultSwitchVarValue);
      generator_context_ =
          __ NewLoopInvariantVariable(RegisterRepresentation::Tagged());
      __ SetVariable(generator_context_, __ NoContextConstant());
    }

    // Maglev nodes often don't have the NativeContext as input, but instead
    // rely on the MaglevAssembler to provide it during code generation, unlike
    // Turboshaft nodes, which need the NativeContext as an explicit input if
    // they use it. We thus emit a single NativeContext constant here, which we
    // reuse later to construct Turboshaft nodes.
    native_context_ =
        __ HeapConstant(broker_->target_native_context().object());

    if (maglev_compilation_unit_->is_osr()) {
      // Turbolev does not decrement the budget anymore. If we happen to have
      // some budget left from an earlier deopt, we want to make sure we do not
      // get stuck in a lower tier for the whole function. Thus entering
      // turbolev code resets it to 0.
      V<FeedbackCell> feedback_cell =
          __ HeapConstant(maglev_compilation_unit_->feedback_cell().object());
      __ StoreField(feedback_cell,
                    AccessBuilder::ForFeedbackCellInterruptBudget(),
                    __ Word32Constant(0));
    }
  }

  void PostProcessGraph(maglev::Graph* graph) {
    // It can happen that some Maglev loops don't actually loop (the backedge
    // isn't actually reachable). We can't know this when emitting the header in
    // Turboshaft, which means that we still emit the header, but then we never
    // come around to calling FixLoopPhis on it. So, once we've generated the
    // whole Turboshaft graph, we go over all loop headers, and if some turn out
    // to not be headers, we turn them into regular merge blocks (and patch
    // their PendingLoopPhis).
    for (Block& block : __ output_graph().blocks()) {
      if (block.IsLoop() && block.PredecessorCount() == 1) {
        __ output_graph().TurnLoopIntoMerge(&block);
      }
    }
  }

  // The Maglev graph for resumable generator functions always has the main
  // dispatch Switch in the same block.
  bool IsMaglevMainGeneratorSwitchBlock(
      const maglev::BasicBlock* maglev_block) {
    if (!generator_analyzer_.has_header_bypasses()) return false;
    constexpr int kMainSwitchBlockId = 2;
    bool is_main_switch_block = maglev_block->id() == kMainSwitchBlockId;
    DCHECK_IMPLIES(is_main_switch_block,
                   maglev_block->control_node()->Is<maglev::Switch>());
    return is_main_switch_block;
  }

  maglev::BlockProcessResult PostProcessBasicBlock(
      maglev::BasicBlock* maglev_block) {
    return maglev::BlockProcessResult::kContinue;
  }
  maglev::BlockProcessResult PreProcessBasicBlock(
      maglev::BasicBlock* maglev_block) {
    TRACE("\nMaglev block: b" << maglev_block->id());

    // Note that it's important to call SetMaglevInputBlock before calling Bind,
    // so that BlockOriginTrackingReducer::Bind records the correct predecessor
    // for the current block.
    __ SetMaglevInputBlock(maglev_block);

    is_visiting_generator_main_switch_ =
        IsMaglevMainGeneratorSwitchBlock(maglev_block);

    Block* turboshaft_block = Map(maglev_block);

    if (__ current_block() != nullptr) {
      // We must be in the first block of the graph, bound by Turboshaft in
      // PreProcessGraph for entry-block setup (Parameters, shared constants,
      // and OSR budget reset). No need to do anything else: we don't emit a
      // Goto so that the actual 1st block of the Maglev graph gets inlined into
      // this first block of the Turboshaft graph, which, in addition to saving
      // a Goto, saves the need to clone the destination into the current block
      // later, and also ensures that Parameters are always in the 1st block.
      DCHECK_EQ(__ output_graph().block_count(), 1);
      DCHECK_EQ(maglev_block->id(), 0);
      DCHECK_EQ(__ current_block(), Map(maglev_block));
      // maglev_input_block should have been set by calling SetMaglevInputBlock
      // in PreProcessGraph.
      DCHECK_EQ(__ maglev_input_block(), maglev_block);
      return maglev::BlockProcessResult::kContinue;
    }

#ifdef DEBUG
    loop_phis_first_input_.clear();
    loop_phis_first_input_index_ = -1;
    catch_block_begin_ = V<Object>::Invalid();
#endif

    if (maglev_block->is_loop() &&
        generator_analyzer_.HeaderIsBypassed(maglev_block)) {
      EmitLoopSinglePredecessorBlock(maglev_block);
    }

    if (maglev_block->is_exception_handler_block()) {
      StartExceptionBlock(maglev_block);
      return maglev::BlockProcessResult::kContinue;
    }

    // SetMaglevInputBlock should have been called before calling Bind, and the
    // current `maglev_input_block` should thus already be `maglev_block`.
    DCHECK_EQ(__ maglev_input_block(), maglev_block);
    if (!__ Bind(turboshaft_block)) {
      // The current block is not reachable.
      return maglev::BlockProcessResult::kContinue;
    }

    if (maglev_block->is_loop()) {
      // The "permutation" stuff that comes afterwards in this function doesn't
      // apply to loops, since loops always have 2 predecessors in Turboshaft,
      // and in both Turboshaft and Maglev, the backedge is always the last
      // predecessors, so we never need to reorder phi inputs.
      return maglev::BlockProcessResult::kContinue;
    }

    // Because of edge splitting in Maglev (which happens on Bind rather than on
    // Goto), predecessors in the Maglev graph are not always ordered by their
    // position in the graph (ie, block 4 could be the second predecessor and
    // block 5 the first one). However, since we're processing the graph "in
    // order" (because that's how the maglev GraphProcessor works), predecessors
    // in the Turboshaft graph will be ordered by their position in the graph.
    // Additionally, optimizations during the translation (like constant folding
    // by MachineOptimizationReducer) could change control flow and remove
    // predecessors (by changing a Branch into a Goto for instance).
    // We thus compute in {predecessor_permutation_} a map from Maglev
    // predecessor index to Turboshaft predecessor index, and we'll use this
    // later when emitting Phis to reorder their inputs.
    predecessor_permutation_.clear();
    if (maglev_block->has_phi() &&
        // We ignore this for exception phis since they have no inputs in Maglev
        // anyways, and in Turboshaft we rely on {regs_to_vars_} to populate
        // their inputs (and also, Maglev exception blocks have no
        // predecessors).
        !maglev_block->is_exception_handler_block()) {
      ComputePredecessorPermutations(maglev_block, turboshaft_block);
    }
    return maglev::BlockProcessResult::kContinue;
  }

  void ComputePredecessorPermutations(maglev::BasicBlock* maglev_block,
                                      Block* turboshaft_block) {
    // When {maglev_block} is a loop, it is one whose header is bypassed by
    // generator resumes, and {turboshaft_block} is the single forward
    // predecessor that EmitLoopSinglePredecessorBlock created for it: the
    // backedge is not one of its predecessors, and its last predecessor is the
    // block gathering the resume edges, which has no Maglev origin.
    const bool is_loop = maglev_block->is_loop();
    DCHECK(!turboshaft_block->IsLoop());

    DCHECK(maglev_block->has_phi());
    DCHECK(turboshaft_block->IsBound());
    DCHECK_EQ(__ current_block(), turboshaft_block);

    // Collecting the Maglev predecessors, skipping the backedge for a loop.
    base::SmallVector<const maglev::BasicBlock*, 16> maglev_predecessors;
    maglev_predecessors.resize(maglev_block->predecessor_count());
    for (int i = 0; i < maglev_block->predecessor_count() - is_loop; ++i) {
      maglev_predecessors[i] = maglev_block->predecessor_at(i);
    }

    predecessor_permutation_.clear();
    predecessor_permutation_.resize(maglev_block->predecessor_count(),
                                    Block::kInvalidPredecessorIndex);
    int index = turboshaft_block->PredecessorCount() - 1;
    // Iterating predecessors from the end (because it's simpler and more
    // efficient in Turboshaft).
    for (const Block* pred : turboshaft_block->PredecessorsIterable()) {
      if (is_loop && index == turboshaft_block->PredecessorCount() - 1) {
        // When generator resumes bypass loop headers, we add an additional
        // predecessor to the header's predecessor (called {pred_for_generator}
        // in EmitLoopSinglePredecessorBlock). This block doesn't have Maglev
        // origin, we thus have to skip it here. To compensate,
        // MakePhiMaybePermuteInputs will take an additional input for these
        // cases.
        index--;
        continue;
      }
      // Finding out to which Maglev predecessor {pred} corresponds.
      const maglev::BasicBlock* orig = __ GetMaglevOrigin(pred);
      auto orig_index = *base::index_of(maglev_predecessors, orig);

      predecessor_permutation_[orig_index] = index;
      index--;
    }
    DCHECK_EQ(index, -1);
  }

  // Exceptions Phis are a bit special in Maglev: they have no predecessors, and
  // get populated on Throw based on values in the FrameState, which can be raw
  // Int32/Float64. However, they are always Tagged, which means that retagging
  // happens when they are populated. This can lead to exception Phis having a
  // mix of tagged and untagged predecessors (the latter would be automatically
  // retagged). When this happens, we need to manually retag all of the
  // predecessors of the exception Phis. To do so:
  //
  //   - If {block} has a single predecessor, it means that it won't have
  //     exception "phis" per se, but just values that have to retag.
  //
  //   - If {block} has multiple predecessors, then we need to do the retagging
  //     in the predecessors. It's a bit annoying because we've already bound
  //     and finalized all of the predecessors by now. So, we create new
  //     predecessor blocks in which we insert the taggings, patch the old
  //     predecessors to point to the new ones, and update the predecessors of
  //     {block}.
  void StartExceptionBlock(maglev::BasicBlock* maglev_catch_handler) {
    Block* turboshaft_catch_handler = Map(maglev_catch_handler);
    if (turboshaft_catch_handler->PredecessorCount() == 0) {
      // Some Assembler optimizations made this catch handler not be actually
      // reachable.
      return;
    }
    if (turboshaft_catch_handler->PredecessorCount() == 1) {
      StartSinglePredecessorExceptionBlock(maglev_catch_handler,
                                           turboshaft_catch_handler);
    } else {
      StartMultiPredecessorExceptionBlock(maglev_catch_handler,
                                          turboshaft_catch_handler);
    }
  }
  void StartSinglePredecessorExceptionBlock(
      maglev::BasicBlock* maglev_catch_handler,
      Block* turboshaft_catch_handler) {
    // Binding the catch handler should always succeed since
    // StartExceptionBlock should have already bailed out if the current block
    // isn't reachable (which is the only reason for which a Bind could fail).
    __ BindReachable(turboshaft_catch_handler);

    catch_block_begin_ = __ CatchBlockBegin();
    if (!maglev_catch_handler->has_phi()) return;
    InsertTaggingForPhis(maglev_catch_handler);
  }
  // InsertTaggingForPhis makes sure that all of the inputs of the exception
  // phis of {maglev_catch_handler} are tagged. If some aren't tagged, it
  // inserts a tagging node in the current block and updates the corresponding
  // Variable.
  void InsertTaggingForPhis(maglev::BasicBlock* maglev_catch_handler) {
    DCHECK(maglev_catch_handler->has_phi());

    IterCatchHandlerPhis(maglev_catch_handler, [&](interpreter::Register owner,
                                                   Variable var) {
      DCHECK_NE(owner, interpreter::Register::virtual_accumulator());
      const maglev::ValueNode* maglev_value = __ GetExceptionPhiInput(owner);
      DCHECK_NOT_NULL(maglev_value);
      V<Any> ts_idx = Map(maglev_value);
      switch (maglev_value->value_representation()) {
        case maglev::ValueRepresentation::kAnyTagged:
        case maglev::ValueRepresentation::kTaggedSigned:
        case maglev::ValueRepresentation::kTaggedPointer:
          // Already tagged, we just forward the value into the phi's Variable.
          __ SetVariable(var, ts_idx);
          break;
        case maglev::ValueRepresentation::kInt32:
          __ SetVariable(var, __ ConvertInt32ToNumber(V<Word32>::Cast(ts_idx)));
          break;
        case maglev::ValueRepresentation::kUint32:
          __ SetVariable(var,
                         __ ConvertUint32ToNumber(V<Word32>::Cast(ts_idx)));
          break;
        case maglev::ValueRepresentation::kFloat64:
          __ SetVariable(var, Float64ToTagged(V<Float64>::Cast(ts_idx)));
          break;
        case maglev::ValueRepresentation::kHoleyFloat64:
          __ SetVariable(var, HoleyFloat64ToTagged(V<Float64>::Cast(ts_idx)));
          break;
        case maglev::ValueRepresentation::kIntPtr:
          __ SetVariable(var,
                         __ ConvertIntPtrToNumber(V<WordPtr>::Cast(ts_idx)));
          break;
        case maglev::ValueRepresentation::kRawPtr:
        case maglev::ValueRepresentation::kNone:
          UNREACHABLE();
      }
    });
  }
  void StartMultiPredecessorExceptionBlock(
      maglev::BasicBlock* maglev_catch_handler,
      Block* turboshaft_catch_handler) {
    if (!maglev_catch_handler->has_phi()) {
      // The very simple case: the catch handler didn't have any Phis, we don't
      // have to do anything complex.

      // Binding the catch handler should always succeed since
      // StartExceptionBlock should have already bailed out if the current block
      // isn't reachable (which is the only reason for which a Bind could fail).
      __ BindReachable(turboshaft_catch_handler);

      catch_block_begin_ = __ CatchBlockBegin();
      return;
    }

    // Inserting the tagging in all of the predecessors.
    auto predecessors = turboshaft_catch_handler->Predecessors();
    turboshaft_catch_handler->ResetAllPredecessors();
    base::SmallVector<V<Object>, 16> catch_block_begins;
    for (Block* predecessor : predecessors) {
      // Recording the CatchBlockBegin of this predecessor.
      V<Object> catch_begin = predecessor->begin();
      DCHECK(Asm().Get(catch_begin).template Is<CatchBlockBeginOp>());
      catch_block_begins.push_back(catch_begin);

      TagExceptionPhiInputsForBlock(predecessor, maglev_catch_handler,
                                    turboshaft_catch_handler);
    }

    // Finally binding the catch handler (should always succeeds since
    // StartExceptionBlock bails out if the catch handler isn't reachable).
    __ BindReachable(turboshaft_catch_handler);

    // We now need to insert a Phi for the CatchBlockBegins of the
    // predecessors (usually, we would just call `__ CatchBlockbegin`, which
    // takes care of creating a Phi node if necessary, but this won't work here,
    // because this mechanisms expects the CatchBlockBegin to be the 1st
    // instruction of the predecessors, and it isn't the case since the
    // predecessors are now the blocks with the tagging).
    catch_block_begin_ = __ Phi(base::VectorOf(catch_block_begins));
  }
  void TagExceptionPhiInputsForBlock(Block* old_block,
                                     maglev::BasicBlock* maglev_catch_handler,
                                     Block* turboshaft_catch_handler) {
    DCHECK(maglev_catch_handler->has_phi());

    // We start by patching in-place the predecessors final Goto of {old_block}
    // to jump to a new block (in which we'll insert the tagging).
    Block* new_block = __ NewBlock();
    const GotoOp& old_goto =
        old_block->LastOperation(__ output_graph()).Cast<GotoOp>();
    DCHECK_EQ(old_goto.destination, turboshaft_catch_handler);
    __ output_graph().Replace<GotoOp>(__ output_graph().Index(old_goto),
                                      new_block, /* is_backedge */ false);
    __ AddPredecessor(old_block, new_block, false);

    // Now, we bind the new block and insert the taggings
    __ BindReachable(new_block);
    InsertTaggingForPhis(maglev_catch_handler);

    // Finally, we just go from this block to the catch handler.
    __ Goto(turboshaft_catch_handler);
  }

  void EmitLoopSinglePredecessorBlock(maglev::BasicBlock* maglev_loop_header) {
    DCHECK(maglev_loop_header->is_loop());

    DCHECK(pre_loop_generator_blocks_.contains(maglev_loop_header));

    // This loop header used to be bypassed by generator resume edges. It will
    // now act as a secondary switch for the generator resumes.
    std::vector<GeneratorSplitEdge>& generator_preds =
        pre_loop_generator_blocks_[maglev_loop_header];
    // {generator_preds} contains all of the edges that were bypassing this
    // loop header. Rather than adding that many predecessors to the loop
    // header, will create a single predecessor, {pred_for_generator}, to
    // which all of the edges of {generator_preds} will go.
    Block* pred_for_generator = __ NewBlock();

    for (GeneratorSplitEdge pred : generator_preds) {
      __ Bind(pred.pre_loop_dst);
      __ SetVariable(header_switch_input_,
                     __ Word32Constant(pred.switch_value));
      __ Goto(pred_for_generator);
    }

    __ Bind(pred_for_generator);
    V<Word32> switch_var_first_input = __ GetVariable(header_switch_input_);
    DCHECK(switch_var_first_input.valid());

    BuildJump(maglev_loop_header);

    on_generator_switch_loop_ = true;

    DCHECK(loop_single_edge_predecessors_.contains(maglev_loop_header));
    Block* loop_pred = loop_single_edge_predecessors_[maglev_loop_header];
    __ Bind(loop_pred);

    if (maglev_loop_header->has_phi()) {
      ComputePredecessorPermutations(maglev_loop_header, loop_pred);

      // Now we need to emit Phis (one per loop phi in {block}, which should
      // contain the same input except for the backedge).
      loop_phis_first_input_.clear();
      loop_phis_first_input_index_ = 0;
      for (maglev::Phi* phi : *maglev_loop_header->phis()) {
        constexpr int kSkipBackedge = 1;
        int input_count = phi->input_count() - kSkipBackedge;

        // Adding an input to the Phis to account for the additional
        // generator-related predecessor.
        V<Any> additional_input;
        switch (phi->value_representation()) {
          case maglev::ValueRepresentation::kAnyTagged:
          case maglev::ValueRepresentation::kTaggedSigned:
          case maglev::ValueRepresentation::kTaggedPointer:
            additional_input = dummy_object_input_;
            break;
          case maglev::ValueRepresentation::kInt32:
          case maglev::ValueRepresentation::kUint32:
            additional_input = dummy_word32_input_;
            break;
          case maglev::ValueRepresentation::kFloat64:
          case maglev::ValueRepresentation::kHoleyFloat64:
            additional_input = dummy_float64_input_;
            break;
          case maglev::ValueRepresentation::kIntPtr:
          case maglev::ValueRepresentation::kRawPtr:
          case maglev::ValueRepresentation::kNone:
            // Maglev doesn't have IntPtr / RawPtr Phis.
            UNREACHABLE();
        }
        loop_phis_first_input_.push_back(MakePhiMaybePermuteInputs(
            phi, input_count, maglev_loop_header, additional_input));
      }
    }

    // We now emit the Phi that will be used in the loop's main switch.
    base::SmallVector<OpIndex, 16> inputs;
    constexpr int kSkipGeneratorPredecessor = 1;

    // We insert a default input for all of the non-generator predecessor.
    int input_count_without_generator =
        loop_pred->PredecessorCount() - kSkipGeneratorPredecessor;
    DCHECK(loop_default_generator_value_.valid());
    inputs.insert(inputs.begin(), input_count_without_generator,
                  loop_default_generator_value_);

    // And we insert the "true" input for the generator predecessor (which is
    // {pred_for_generator} above).
    DCHECK(switch_var_first_input.valid());
    inputs.push_back(switch_var_first_input);

    __ SetVariable(
        header_switch_input_,
        __ Phi(base::VectorOf(inputs), RegisterRepresentation::Word32()));

    // Actually jumping to the loop.
    __ Goto(Map(maglev_loop_header));
  }

  void PostPhiProcessing() {
    // Loop headers that are bypassed because of generators need to be turned
    // into secondary generator switches (so as to not be bypassed anymore).
    // Concretely, we split the loop headers in half by inserting a Switch right
    // after the loop phis have been emitted. Here is a visual representation of
    // what's happening:
    //
    // Before:
    //
    //              |         ----------------------------
    //              |         |                          |
    //              |         |                          |
    //              v         v                          |
    //      +------------------------+                   |
    //      | phi_1(...)             |                   |
    //      | ...                    |                   |
    //      | phi_k(...)             |                   |
    //      | <some op 1>            |                   |
    //      | ...                    |                   |
    //      | <some op n>            |                   |
    //      | Branch                 |                   |
    //      +------------------------+                   |
    //                 |                                 |
    //                 |                                 |
    //                 v                                 |
    //
    //
    // After:
    //
    //
    //              |         -----------------------------------
    //              |         |                                 |
    //              |         |                                 |
    //              v         v                                 |
    //      +------------------------+                          |
    //      | phi_1(...)             |                          |
    //      | ...                    |                          |
    //      | phi_k(...)             |                          |
    //      | Switch                 |                          |
    //      +------------------------+                          |
    //        /   |     |      \                                |
    //       /    |     |       \                               |
    //      /     |     |        \                              |
    //     v      v     v         v                             |
    //                        +------------------+              |
    //                        | <some op 1>      |              |
    //                        | ...              |              |
    //                        | <some op n>      |              |
    //                        | Branch           |              |
    //                        +------------------+              |
    //                                 |                        |
    //                                 |                        |
    //                                 v                        |
    //
    //
    // Since `PostPhiProcessing` is called right after all phis have been
    // emitted, now is thus the time to split the loop header.

    if (on_generator_switch_loop_) {
      const maglev::BasicBlock* maglev_loop_header = __ maglev_input_block();
      DCHECK(maglev_loop_header->is_loop());
      std::vector<GeneratorSplitEdge>& generator_preds =
          pre_loop_generator_blocks_[maglev_loop_header];

      compiler::turboshaft::SwitchOp::Case* cases =
          __ output_graph()
              .graph_zone()
              ->AllocateArray<compiler::turboshaft::SwitchOp::Case>(
                  generator_preds.size());

      for (int i = 0; static_cast<unsigned int>(i) < generator_preds.size();
           i++) {
        GeneratorSplitEdge pred = generator_preds[i];
        cases[i] = {pred.switch_value, pred.inside_loop_target,
                    BranchHint::kNone};
      }
      Block* default_block = __ NewBlock();
      __ Switch(__ GetVariable(header_switch_input_),
                base::VectorOf(cases, generator_preds.size()), default_block);

      // We now bind {default_block}. It will contain the rest of the loop
      // header. The MaglevGraphProcessor will continue to visit the header's
      // body as if nothing happened.
      __ Bind(default_block);
    }
    on_generator_switch_loop_ = false;
  }

  // NodeProcessorBase::Process skips constant nodes before calling
  // DispatchNodeBase, because constants are emitted lazily in Map() (and right
  // before Jump for forward Phi inputs). These overloads are only needed so
  // that DispatchNodeBase's switch over NODE_BASE_LIST compiles.
#define CONSTANT_PROCESS(Name)                                    \
  maglev::ProcessResult Process(maglev::Name* node,               \
                                const maglev::ProcessingState&) { \
    UNREACHABLE();                                                \
  }
  CONSTANT_VALUE_NODE_LIST(CONSTANT_PROCESS)
#undef CONSTANT_PROCESS

  V<Any> EmitConstantNode(const maglev::HeapConstant* node) {
    return __ HeapConstant(node->object().object());
  }
  V<Any> EmitConstantNode(const maglev::RootConstant* node) {
    return __ HeapConstant(MakeRef(broker_, node->DoReify(local_isolate_))
                               .AsHeapObject()
                               .object());
  }
  V<Any> EmitConstantNode(const maglev::Int32Constant* node) {
    return __ Word32Constant(node->value());
  }
  V<Any> EmitConstantNode(const maglev::Uint32Constant* node) {
    return __ Word32Constant(node->value());
  }
  V<Any> EmitConstantNode(const maglev::IntPtrConstant* node) {
    return __ WordPtrConstant(node->value());
  }
  V<Any> EmitConstantNode(const maglev::Float64Constant* node) {
    return __ Float64Constant(node->value());
  }
  V<Any> EmitConstantNode(const maglev::HoleyFloat64Constant* node) {
    return __ Float64Constant(node->value());
  }
  V<Any> EmitConstantNode(const maglev::SmiConstant* node) {
    return __ SmiConstant(node->value());
  }
  V<Any> EmitConstantNode(const maglev::TaggedIndexConstant* node) {
    return __ TaggedIndexConstant(static_cast<int32_t>(node->value().value()));
  }
  V<Any> EmitConstantNode(const maglev::TrustedConstant* node) {
    return __ TrustedHeapConstant(node->object().object());
  }

  V<Any> EmitConstant(const maglev::NodeBase* node) {
    DCHECK_NOT_NULL(__ current_block());
    switch (node->opcode()) {
#define CASE(Name)              \
  case maglev::Opcode::k##Name: \
    return EmitConstantNode(node->Cast<maglev::Name>());
      CONSTANT_VALUE_NODE_LIST(CASE)
#undef CASE
      default:
        UNREACHABLE();
    }
  }
  maglev::ProcessResult Process(maglev::InitialValue* node,
                                const maglev::ProcessingState& state) {
    // TODO(dmercadier): InitialValues are much simpler in Maglev because they
    // are mapped directly to interpreter registers, whereas Turbofan changes
    // the indices, making everything more complex. We should try to have the
    // same InitialValues in Turboshaft as in Maglev, in order to simplify
    // things.
#ifdef DEBUG
    // We cannot use strdup or something that simple for {debug_name}, because
    // it has to be zone allocated rather than heap-allocated, since it won't be
    // freed and this would thus cause a leak.
    std::string reg_string_name = node->source().ToString();
    base::Vector<char> debug_name_arr =
        graph_zone()->NewVector<char>(reg_string_name.length() + /* \n */ 1);
    snprintf(debug_name_arr.data(), debug_name_arr.length(), "%s",
             reg_string_name.c_str());
    char* debug_name = debug_name_arr.data();
#else
    char* debug_name = nullptr;
#endif
    interpreter::Register source = node->source();
    V<Object> value;
    if (source.is_function_closure()) {
      // The function closure is a Parameter rather than an OsrValue even when
      // OSR-compiling.
      value =
          __ Parameter<Object>(Linkage::kJSCallClosureParamIndex, debug_name);
    } else if (maglev_compilation_unit_->is_osr()) {
      int index;
      if (source.is_current_context()) {
        index = Linkage::kOsrContextSpillSlotIndex;
      } else if (source == interpreter::Register::virtual_accumulator()) {
        index = Linkage::kOsrAccumulatorRegisterIndex;
      } else if (source.is_parameter()) {
        index = source.ToParameterIndex();
      } else {
        // For registers, recreate the index computed by FillWithOsrValues in
        // BytecodeGraphBuilder.
        index = source.index() + InterpreterFrameConstants::kExtraSlotCount +
                maglev_compilation_unit_->parameter_count();
      }
      value = __ OsrValue(index);
    } else {
      int index = source.ToParameterIndex();
      if (source.is_current_context()) {
        index = Linkage::GetJSCallContextParamIndex(
            maglev_compilation_unit_->parameter_count());
      } else {
        index = source.ToParameterIndex();
      }
      value = __ Parameter<Object>(index, debug_name);
    }
    SetMap(node, value);
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::RegisterInput* node,
                                const maglev::ProcessingState& state) {
    DCHECK(maglev_compilation_unit_->bytecode()
               .incoming_new_target_or_generator_register()
               .is_valid());
    DCHECK_EQ(node->ValueInput(), kJavaScriptCallNewTargetRegister);
    DCHECK(new_target_param_.valid());
    SetMap(node, new_target_param_);
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::FunctionEntryStackCheck* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());
    __ JSFunctionEntryStackCheck(native_context(), frame_state);
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::Phi* node,
                                const maglev::ProcessingState& state) {
    int input_count = node->input_count();
    RegisterRepresentation rep =
        RegisterRepresentationFor(node->value_representation());
    if (node->is_exception_phi()) {
      if (node->owner() == interpreter::Register::virtual_accumulator()) {
        DCHECK(catch_block_begin_.valid());
        SetMap(node, catch_block_begin_);
      } else {
        Variable var = regs_to_vars_.at(node->owner().index());
        SetMap(node, __ GetVariable(var));
        // {var} won't be used anymore once we've created the mapping from
        // {node} to its value. We thus reset it, in order to avoid Phis being
        // created for {var} at later merge points.
        __ SetVariable(var, V<Object>::Invalid());
      }
      return maglev::ProcessResult::kContinue;
    }
    if (__ current_block()->IsLoop()) {
      DCHECK(state.block()->is_loop());
      OpIndex first_phi_input;
      if (generator_analyzer_.HeaderIsBypassed(state.block())) {
        // Resume jumps enter this loop without going through its header, so we
        // should have created an intermediate block in Turboshaft, which will
        // be the only predecessor of the Turboshaft loop, and from which we'll
        // find the first input for this loop phi.
        DCHECK_EQ(loop_phis_first_input_.size(),
                  static_cast<size_t>(state.block()->phis()->LengthForTest()));
        DCHECK_GE(loop_phis_first_input_index_, 0);
        DCHECK_LT(loop_phis_first_input_index_, loop_phis_first_input_.size());
        DCHECK(loop_single_edge_predecessors_.contains(state.block()));
        DCHECK_EQ(loop_single_edge_predecessors_[state.block()],
                  __ current_block()->LastPredecessor());
        first_phi_input = loop_phis_first_input_[loop_phis_first_input_index_];
        loop_phis_first_input_index_++;
      } else {
        DCHECK_EQ(input_count, 2);
        DCHECK_EQ(state.block()->predecessor_count(), 2);
        DCHECK(loop_phis_first_input_.empty());
        first_phi_input =
            MapPhiInput(node->input(0), state.block()->predecessor_at(0), 0);
      }
      SetMap(node, __ PendingLoopPhi(first_phi_input, rep));
    } else {
      SetMap(node, MakePhiMaybePermuteInputs(node, input_count, state.block()));
    }
    return maglev::ProcessResult::kContinue;
  }

  V<Any> MakePhiMaybePermuteInputs(
      maglev::ValueNode* maglev_node, int maglev_input_count,
      const maglev::BasicBlock* maglev_block,
      OptionalV<Any> additional_input = OptionalV<Any>::Nullopt()) {
    DCHECK(!predecessor_permutation_.empty());

    base::SmallVector<OpIndex, 16> inputs;
    // Note that it's important to use `current_block()->PredecessorCount()` as
    // the size of {inputs}, because some Maglev predecessors could have been
    // dropped by Turboshaft during the translation (and thus, `input_count`
    // might be too much).
    inputs.resize(__ current_block()->PredecessorCount(), {});
    for (int i = 0; i < maglev_input_count; ++i) {
      if (predecessor_permutation_[i] != Block::kInvalidPredecessorIndex) {
        inputs[predecessor_permutation_[i]] =
            MapPhiInput(maglev_node->input(i), maglev_block->predecessor_at(i),
                        predecessor_permutation_[i]);
      }
    }

    if (additional_input.has_value()) {
      // When a loop header was bypassed by a generator resume, we insert an
      // additional predecessor to the loop, and thus need an additional input
      // for the Phis.
      inputs[inputs.size() - 1] = additional_input.value();
    }

    return __ Phi(
        base::VectorOf(inputs),
        RegisterRepresentationFor(maglev_node->value_representation()));
  }

  maglev::ProcessResult Process(maglev::Call* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());
    V<Object> function = Map(node->TargetInput());
    V<Context> context = Map(node->ContextInput());

    Builtin builtin;
    switch (node->target_type()) {
      case maglev::Call::TargetType::kAny:
        switch (node->receiver_mode()) {
          case ConvertReceiverMode::kNullOrUndefined:
            builtin = Builtin::kCall_ReceiverIsNullOrUndefined;
            break;
          case ConvertReceiverMode::kNotNullOrUndefined:
            builtin = Builtin::kCall_ReceiverIsNotNullOrUndefined;
            break;
          case ConvertReceiverMode::kAny:
            builtin = Builtin::kCall_ReceiverIsAny;
            break;
        }
        break;
      case maglev::Call::TargetType::kJSFunction:
        switch (node->receiver_mode()) {
          case ConvertReceiverMode::kNullOrUndefined:
            builtin = Builtin::kCallFunction_ReceiverIsNullOrUndefined;
            break;
          case ConvertReceiverMode::kNotNullOrUndefined:
            builtin = Builtin::kCallFunction_ReceiverIsNotNullOrUndefined;
            break;
          case ConvertReceiverMode::kAny:
            builtin = Builtin::kCallFunction_ReceiverIsAny;
            break;
        }
        break;
    }

    base::SmallVector<OpIndex, 16> arguments;
    arguments.push_back(function);
    arguments.push_back(__ Word32Constant(node->num_args()));
    for (auto arg : node->args()) {
      arguments.push_back(Map(arg));
    }
    arguments.push_back(context);

    GENERATE_AND_MAP_BUILTIN_CALL(node, builtin, frame_state,
                                  base::VectorOf(arguments), node->num_args());

    return maglev::ProcessResult::kContinue;
  }

#if V8_ENABLE_WEBASSEMBLY
  // Returns nullptr if not inlining the wrapper. Also outputs trace
  // information.
  JSWasmCallParameters* TryInlineWasmWrapper(
      maglev::CallKnownJSFunction* node,
      Tagged<WasmExportedFunctionData> function_data,
      Handle<WasmTrustedInstanceData> instance_handle,
      wasm::NativeModule* native_module) {
#define TRACE_WASM_INLINING(...)                  \
  do {                                            \
    if (v8_flags.trace_turbo_inlining) {          \
      StdoutStream() << __VA_ARGS__ << std::endl; \
    }                                             \
  } while (false)

    int wasm_function_index = function_data->function_index();
    TRACE_WASM_INLINING("Considering JS-to-Wasm wrapper for Wasm function ["
                        << wasm_function_index << "] "
                        << compiler::JSInliner::WasmFunctionNameForTrace(
                               native_module, wasm_function_index)
                        << " of module " << native_module->module()
                        << " for inlining");

    FeedbackSource feedback = node->feedback_source();
    SpeculationMode speculation_mode =
        maglev::MaglevGraphBuilder::GetSpeculationMode(broker_, feedback);
    if (speculation_mode != SpeculationMode::kAllowSpeculation) {
      TRACE_WASM_INLINING(
          "- not inlining: feedback says we should be conservative");
      return nullptr;
    }

    const wasm::CanonicalSig* wasm_signature = function_data->internal()->sig();
    if (!CanInlineJSToWasmCall(wasm_signature)) {
      TRACE_WASM_INLINING(
          "- not inlining: unsupported types in Wasm signature");
      return nullptr;
    }

    int wasm_arity = static_cast<int>(wasm_signature->parameter_count());
    int js_arity = node->num_args();
    // TODO(353475584): The old Turbofan-based inlining also handled
    // mismatched arity by creating the appropriate undefined values.
    // For now, we conservatively inline only if the arguments match.
    if (js_arity != wasm_arity) {
      TRACE_WASM_INLINING(
          "- not inlining: mismatched JS argument vs. "
          "Wasm parameter arity");
      return nullptr;
    }

    SBXCHECK_EQ(node->expected_parameter_count(), JSParameterCount(wasm_arity));
    // WasmInJSInliningReducer requires every argument to be wrapped in a
    // ProcessWasmArgument node to provide the caller's eager deopt FrameState.
    for (int i = 0; i < wasm_arity; ++i) {
      SBXCHECK(node->arg(i).node()->Is<maglev::ProcessWasmArgument>());
    }

    if (!__ data()->TrySetWasmInstanceForInlining(native_module->module(),
                                                  instance_handle)) {
      TRACE_WASM_INLINING(
          "- not inlining: already inlining from "
          "another Wasm instance");
      return nullptr;
    }

    SharedFunctionInfoRef shared = node->shared_function_info();
    bool has_break_on_entry = instance_handle->break_on_entry();
    JSWasmCallParameters* wasm_call_params =
        graph_zone()->New<JSWasmCallParameters>(
            native_module, wasm_function_index, shared, feedback,
            has_break_on_entry,
            broker_->CanonicalPersistentHandle(function_data->internal()));
    __ data()->set_turbolev_graph_has_inlineable_wasm_calls();
    TRACE_WASM_INLINING("- inlining wrapper");
    return wasm_call_params;
#undef TRACE_WASM_INLINING
  }
#endif  // V8_ENABLE_WEBASSEMBLY

  template <typename NodeT>
  maglev::ProcessResult ProcessJSBuiltinCall(NodeT* node, Builtin builtin,
                                             V<Object> callee,
                                             V<LazyFrameState> frame_state) {
    int actual_parameter_count = JSParameterCount(node->num_args());

    DCHECK(Builtins::HasJSLinkage(builtin));
    SBXCHECK(Builtins::IsCompatibleJSBuiltin(builtin,
                                             node->expected_parameter_count()));

    base::SmallVector<OpIndex, 16> arguments;
    arguments.push_back(callee);
    arguments.push_back(Map(node->NewTargetInput()));
    arguments.push_back(__ Word32Constant(actual_parameter_count));
#ifdef V8_JS_LINKAGE_INCLUDES_DISPATCH_HANDLE
    arguments.push_back(__ Word32Constant(kPlaceholderDispatchHandle.value()));
#endif
    arguments.push_back(Map(node->ReceiverInput()));
    for (int i = 0; i < node->num_args(); i++) {
      arguments.push_back(Map(node->arg(i)));
    }
    // Setting missing arguments to Undefined.
    for (int i = actual_parameter_count; i < node->expected_parameter_count();
         i++) {
      arguments.push_back(undefined_value_);
    }
    arguments.push_back(Map(node->ContextInput()));

    GENERATE_AND_MAP_BUILTIN_CALL(
        node, builtin, frame_state, base::VectorOf(arguments),
        std::max<int>(actual_parameter_count,
                      node->expected_parameter_count()));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::CallKnownJSFunction* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());

    JSWasmCallParameters* wasm_call_params = nullptr;
#if V8_ENABLE_WEBASSEMBLY
    // Reuse CanInlineJSToWasmWrapper recorded on the CallKnownJSFunction node,
    // avoiding a TOCTOU race if the JSDispatchTable entry for the target
    // function changes between Maglev graph building and Turbolev graph
    // building.
    if (node->can_inline_js_to_wasm_wrapper()) {
      DCHECK(v8_flags.wasm_in_js_inlining_wrapper);
      SharedFunctionInfoRef shared = node->shared_function_info();
      Tagged<WasmExportedFunctionData> function_data;
      if (TryCast(shared.object()->GetTrustedData(isolate_), &function_data)) {
        Tagged<WasmTrustedInstanceData> instance_data =
            function_data->instance_data();
        wasm::NativeModule* native_module = instance_data->native_module();

        // Keep the instance data (and thus the NativeModule) alive via a GC
        // root.
        Handle<WasmTrustedInstanceData> instance_handle =
            broker_->CanonicalPersistentHandle(instance_data);
        wasm_call_params = TryInlineWasmWrapper(node, function_data,
                                                instance_handle, native_module);
      }
    }
#endif  // V8_ENABLE_WEBASSEMBLY

    V<Object> callee = Map(node->TargetInput());
    int actual_parameter_count = JSParameterCount(node->num_args());

    if (node->builtin_id() != Builtin::kNoBuiltinId) {
      return ProcessJSBuiltinCall(node, node->builtin_id(), callee,
                                  frame_state);
    } else {
      ThrowingScope throwing_scope(this, node);
      base::SmallVector<OpIndex, 16> arguments;
      arguments.push_back(Map(node->ReceiverInput()));
      for (int i = 0; i < node->num_args(); i++) {
        arguments.push_back(Map(node->arg(i)));
      }
      // Setting missing arguments to Undefined.
      for (int i = actual_parameter_count; i < node->expected_parameter_count();
           i++) {
        arguments.push_back(undefined_value_);
      }
      arguments.push_back(Map(node->NewTargetInput()));
      arguments.push_back(__ Word32Constant(actual_parameter_count));
#ifdef V8_JS_LINKAGE_INCLUDES_DISPATCH_HANDLE
      arguments.push_back(
          __ Word32Constant(kPlaceholderDispatchHandle.value()));
#endif

      // Load the context from {callee}.
      OpIndex context =
          __ LoadField(callee, AccessBuilder::ForJSFunctionContext());
      arguments.push_back(context);

      const CallDescriptor* descriptor = Linkage::GetJSCallDescriptor(
          graph_zone(), false,
          std::max<int>(actual_parameter_count,
                        node->expected_parameter_count()),
          node->expected_parameter_count(), CallDescriptor::kNeedsFrameState);

      LazyDeoptOnThrow lazy_deopt_on_throw = ShouldLazyDeoptOnThrow(node);

      BAILOUT_IF_TOO_MANY_ARGUMENTS_FOR_CALL(arguments.size());
      SetMap(node, __ Call(V<CallTarget>::Cast(callee), frame_state,
                           base::VectorOf(arguments),
                           TSCallDescriptor::Create(
                               descriptor, CanThrow{true}, lazy_deopt_on_throw,
                               graph_zone(), wasm_call_params)));
    }

    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::CallKnownBuiltin* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());

    V<Object> callee = Map(node->TargetInput());
    Builtin builtin = node->builtin_id();
    return ProcessJSBuiltinCall(node, builtin, callee, frame_state);
  }

  maglev::ProcessResult Process(maglev::CallKnownApiFunction* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());

    if (node->inline_builtin()) {
      DCHECK(v8_flags.maglev_inline_api_calls);
      // TODO(dmercadier, 40912714, 42203760): The flag maglev_inline_api_calls
      // is currently experimental, and it's not clear at this point if it will
      // even become non-experimental, so we currently don't support it in the
      // Maglev->Turboshaft translation. Note that a quick-fix would be to treat
      // kNoProfilingInlined like kNoProfiling, although this would be slower
      // than desired.
      UNIMPLEMENTED();
    }

    V<Object> target =
        __ HeapConstant(node->function_template_info().AsHeapObject().object());

    ApiFunction function(node->function_template_info().callback(broker_));
    ExternalReference function_ref = ExternalReference::Create(
        &function, ExternalReference::DIRECT_API_CALL);

    base::SmallVector<OpIndex, 16> arguments;
    arguments.push_back(__ ExternalConstant(function_ref));
    arguments.push_back(__ Word32Constant(node->num_args()));
    arguments.push_back(target);
    arguments.push_back(Map(node->ReceiverInput()));
    for (maglev::Input arg : node->args()) {
      arguments.push_back(Map(arg));
    }
    arguments.push_back(native_context());

    Builtin builtin;
    switch (node->mode()) {
      case maglev::CallKnownApiFunction::Mode::kNoProfiling:
        builtin = Builtin::kCallApiCallbackOptimizedNoProfiling;
        break;
      case maglev::CallKnownApiFunction::Mode::kNoProfilingInlined:
        // Handled earlier when checking `node->inline_builtin()`.
        UNREACHABLE();
      case maglev::CallKnownApiFunction::Mode::kGeneric:
        builtin = Builtin::kCallApiCallbackOptimized;
        break;
    }

    int stack_arg_count = node->num_args() + /* implicit receiver */ 1;
    GENERATE_AND_MAP_BUILTIN_CALL(node, builtin, frame_state,
                                  base::VectorOf(arguments), stack_arg_count);

    return maglev::ProcessResult::kContinue;
  }
  template <typename Type = Any>
  V<Type> GenerateBuiltinCall(
      maglev::NodeBase* node, Builtin builtin,
      OptionalV<LazyFrameState> frame_state,
      base::Vector<const OpIndex> arguments,
      std::optional<int> stack_arg_count = std::nullopt) {
    ThrowingScope throwing_scope(this, node);
    DCHECK(!TooManyArgumentsForCall(arguments.size()));

    Callable callable = Builtins::CallableFor(isolate_, builtin);
    const CallInterfaceDescriptor& descriptor = callable.descriptor();
    CallDescriptor* call_descriptor = Linkage::GetStubCallDescriptor(
        graph_zone(), descriptor,
        stack_arg_count.has_value() ? stack_arg_count.value()
                                    : descriptor.GetStackParameterCount(),
        frame_state.valid() ? CallDescriptor::kNeedsFrameState
                            : CallDescriptor::kNoFlags);
    V<Code> stub_code = __ HeapConstant(callable.code());

    LazyDeoptOnThrow lazy_deopt_on_throw = ShouldLazyDeoptOnThrow(node);

    return __ Call<Type>(
        stub_code, frame_state, base::VectorOf(arguments),
        TSCallDescriptor::Create(call_descriptor, CanThrow{true},
                                 lazy_deopt_on_throw, graph_zone()));
  }
  maglev::ProcessResult Process(maglev::CallBuiltin* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());

    base::SmallVector<OpIndex, 16> arguments;
    for (int i = 0; i < node->InputCountWithoutContext(); i++) {
      arguments.push_back(Map(node->input(i)));
    }

    if (node->has_feedback()) {
      V<Any> feedback_slot;
      switch (node->slot_type()) {
        case maglev::CallBuiltin::kTaggedIndex:
          feedback_slot = __ TaggedIndexConstant(node->feedback().index());
          break;
        case maglev::CallBuiltin::kSmi:
          feedback_slot = __ WordPtrConstant(node->feedback().index());
          break;
      }
      arguments.push_back(feedback_slot);
      arguments.push_back(__ HeapConstant(node->feedback().vector));
    }

    auto descriptor = Builtins::CallInterfaceDescriptorFor(node->builtin());
    if (descriptor.HasContextParameter()) {
      arguments.push_back(Map(node->context_input()));
    }

    int stack_arg_count =
        node->InputCountWithoutContext() - node->InputsInRegisterCount();
    if (node->has_feedback()) {
      // We might need to take the feedback slot and vector into account for
      // {stack_arg_count}. There are three possibilities:
      // 1. Feedback slot and vector are in register.
      // 2. Feedback slot is in register and vector is on stack.
      // 3. Feedback slot and vector are on stack.
      int slot_index = node->InputCountWithoutContext();
      int vector_index = slot_index + 1;
      if (vector_index < descriptor.GetRegisterParameterCount()) {
        // stack_arg_count is already correct.
      } else if (vector_index == descriptor.GetRegisterParameterCount()) {
        // feedback vector is on the stack
        stack_arg_count += 1;
      } else {
        // feedback slot and vector on the stack
        stack_arg_count += 2;
      }
    }

    BAILOUT_IF_TOO_MANY_ARGUMENTS_FOR_CALL(arguments.size());
    V<Any> call_idx =
        GenerateBuiltinCall(node, node->builtin(), frame_state,
                            base::VectorOf(arguments), stack_arg_count);
    SetMapMaybeMultiReturn(node, call_idx);

    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::CallRuntime* node,
                                const maglev::ProcessingState& state) {
    ThrowingScope throwing_scope(this, node);
    LazyDeoptOnThrow lazy_deopt_on_throw = ShouldLazyDeoptOnThrow(node);

    auto c_entry_stub = __ CEntryStubConstant(isolate_, node->ReturnCount());

    CallDescriptor* call_descriptor = Linkage::GetRuntimeCallDescriptor(
        graph_zone(), node->function_id(), node->num_args(),
        Operator::kNoProperties, CallDescriptor::kNeedsFrameState,
        lazy_deopt_on_throw);

    base::SmallVector<OpIndex, 16> arguments;
    for (int i = 0; i < node->num_args(); i++) {
      arguments.push_back(Map(node->arg(i)));
    }

    arguments.push_back(
        __ ExternalConstant(ExternalReference::Create(node->function_id())));
    arguments.push_back(__ Word32Constant(node->num_args()));

    arguments.push_back(Map(node->ContextInput()));

    OptionalV<LazyFrameState> frame_state =
        OptionalV<LazyFrameState>::Nullopt();
    if (call_descriptor->NeedsFrameState()) {
      GET_FRAME_STATE_MAYBE_ABORT(frame_state_value, node->lazy_deopt_info());
      frame_state = frame_state_value;
    }
    DCHECK_IMPLIES(lazy_deopt_on_throw, frame_state.has_value());

    BAILOUT_IF_TOO_MANY_ARGUMENTS_FOR_CALL(arguments.size());
    V<Any> call_idx =
        __ Call(c_entry_stub, frame_state, base::VectorOf(arguments),
                TSCallDescriptor::Create(call_descriptor, CanThrow{true},
                                         lazy_deopt_on_throw, graph_zone()));
    SetMapMaybeMultiReturn(node, call_idx);

    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::Throw* node,
                                const maglev::ProcessingState&) {
    ThrowingScope throwing_scope(this, node);
    LazyDeoptOnThrow lazy_deopt_on_throw = ShouldLazyDeoptOnThrow(node);

    auto c_entry_stub = __ CEntryStubConstant(isolate_, 1);

    CallDescriptor* call_descriptor = Linkage::GetRuntimeCallDescriptor(
        graph_zone(), node->runtime_function(), node->has_input() ? 1 : 0,
        Operator::kNoProperties, CallDescriptor::kNeedsFrameState,
        lazy_deopt_on_throw);

    OptionalV<LazyFrameState> frame_state =
        OptionalV<LazyFrameState>::Nullopt();
    if (call_descriptor->NeedsFrameState()) {
      GET_FRAME_STATE_MAYBE_ABORT(frame_state_value, node->lazy_deopt_info());
      frame_state = frame_state_value;
    }
    DCHECK_IMPLIES(lazy_deopt_on_throw, frame_state.has_value());

    base::SmallVector<OpIndex, 4> arguments;
    if (node->has_input()) {
      arguments.push_back(Map(node->ValueInput()));
    }

    arguments.push_back(__ ExternalConstant(
        ExternalReference::Create(node->runtime_function())));
    arguments.push_back(__ Word32Constant(node->has_input() ? 1 : 0));

    arguments.push_back(native_context());
    __ Call(c_entry_stub, frame_state, base::VectorOf(arguments),
            TSCallDescriptor::Create(call_descriptor, CanThrow{true},
                                     lazy_deopt_on_throw, graph_zone()));

    // Throw is a block terminator in Maglev but not in Turboshaft (because it's
    // hard to make it one in Turboshaft because it's not a Machine-level
    // operation), so we insert an Unreachable to end the current block here.
    static_assert(std::is_base_of_v<maglev::ControlNode, maglev::Throw>,
                  "Remove the following Unreachable if Throw isn't a block "
                  "terminator in Maglev anymore.");
    __ Unreachable();

    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::ThrowReferenceErrorIfTdzHole* node,
                                const maglev::ProcessingState& state) {
    ThrowingScope throwing_scope(this, node);

    IF (UNLIKELY(RootEqual(node->ValueInput(), RootIndex::kTdzHoleValue))) {
      GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());
      __ template CallRuntime<runtime::ThrowAccessedUninitializedVariable>(
          frame_state, native_context(),
          {.object = __ HeapConstant(node->name().object())},
          ShouldLazyDeoptOnThrow(node));
      // TODO(dmercadier): use RuntimeAbort here instead of Unreachable.
      // However, before doing so, RuntimeAbort should be changed so that 1)
      // it's a block terminator and 2) it doesn't call the runtime when
      // v8_flags.trap_on_abort is true.
      __ Unreachable();
    }
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::ThrowIfNotSuperConstructor* node,
                                const maglev::ProcessingState& state) {
    ThrowingScope throwing_scope(this, node);

    V<HeapObject> constructor = Map(node->ConstructorInput());
    V<i::Map> map = __ LoadMapField(constructor);
    static_assert(
        i::Map::kBitFieldOffsetEnd + 1 - offsetof(i::Map, bit_field_) == 1);
    V<Word32> bitfield =
        __ template LoadField<Word32>(map, AccessBuilder::ForMapBitField());
    IF_NOT (LIKELY(__ Word32BitwiseAnd(bitfield,
                                       Map::Bits1::IsConstructorBit::kMask))) {
      GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());
      __ template CallRuntime<runtime::ThrowNotSuperConstructor>(
          frame_state, native_context(),
          {.constructor = constructor, .function = Map(node->FunctionInput())},
          ShouldLazyDeoptOnThrow(node));
      // TODO(dmercadier): use RuntimeAbort here instead of Unreachable.
      // However, before doing so, RuntimeAbort should be changed so that 1)
      // it's a block terminator and 2) it doesn't call the runtime when
      // v8_flags.trap_on_abort is true.
      __ Unreachable();
    }

    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(
      maglev::ThrowSuperAlreadyCalledIfNotTdzHole* node,
      const maglev::ProcessingState& state) {
    ThrowingScope throwing_scope(this, node);

    IF_NOT (LIKELY(__ RootEqual(Map(node->ValueInput()),
                                RootIndex::kTdzHoleValue, isolate_))) {
      GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());
      __ template CallRuntime<runtime::ThrowSuperAlreadyCalledError>(
          frame_state, native_context(), {}, ShouldLazyDeoptOnThrow(node));
      // TODO(dmercadier): use RuntimeAbort here instead of Unreachable.
      // However, before doing so, RuntimeAbort should be changed so that 1)
      // it's a block terminator and 2) it doesn't call the runtime when
      // v8_flags.trap_on_abort is true.
      __ Unreachable();
    }

    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::ThrowSuperNotCalledIfTdzHole* node,
                                const maglev::ProcessingState& state) {
    ThrowingScope throwing_scope(this, node);

    IF (UNLIKELY(__ RootEqual(Map(node->ValueInput()), RootIndex::kTdzHoleValue,
                              isolate_))) {
      GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());
      __ template CallRuntime<runtime::ThrowSuperNotCalled>(
          frame_state, native_context(), {}, ShouldLazyDeoptOnThrow(node));
      // TODO(dmercadier): use RuntimeAbort here instead of Unreachable.
      // However, before doing so, RuntimeAbort should be changed so that 1)
      // it's a block terminator and 2) it doesn't call the runtime when
      // v8_flags.trap_on_abort is true.
      __ Unreachable();
    }

    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::ThrowIfNotCallable* node,
                                const maglev::ProcessingState& state) {
    ThrowingScope throwing_scope(this, node);

    V<Object> value = Map(node->ValueInput());

    IF_NOT (LIKELY(__ ObjectIsCallable(value))) {
      GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());
      __ template CallRuntime<runtime::ThrowCalledNonCallable>(
          frame_state, native_context(), {.value = value},
          ShouldLazyDeoptOnThrow(node));
      // TODO(dmercadier): use RuntimeAbort here instead of Unreachable.
      // However, before doing so, RuntimeAbort should be changed so that 1)
      // it's a block terminator and 2) it doesn't call the runtime when
      // v8_flags.trap_on_abort is true.
      __ Unreachable();
    }

    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::CreateFunctionContext* node,
                                const maglev::ProcessingState& state) {
    ThrowingScope throwing_scope(this, node);

    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());
    V<Context> context = Map(node->ContextInput());
    V<ScopeInfo> scope_info = __ HeapConstant(node->scope_info().object());
    if (node->scope_type() == FUNCTION_SCOPE) {
      SetMap(node,
             __ template CallBuiltin<builtin::FastNewFunctionContextFunction>(
                 frame_state, context,
                 {.scope_info = scope_info,
                  .slots = __ Word32Constant(node->slot_count())},
                 ShouldLazyDeoptOnThrow(node)));
    } else {
      DCHECK_EQ(node->scope_type(), EVAL_SCOPE);
      SetMap(node, __ template CallBuiltin<builtin::FastNewFunctionContextEval>(
                       frame_state, context,
                       {.scope_info = scope_info,
                        .slots = __ Word32Constant(node->slot_count())},
                       ShouldLazyDeoptOnThrow(node)));
    }
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::FastCreateClosure* node,
                                const maglev::ProcessingState& state) {
    NoThrowingScopeRequired no_throws(node);

    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());
    V<Context> context = Map(node->ContextInput());
    V<SharedFunctionInfo> shared_function_info =
        __ HeapConstant(node->shared_function_info().object());
    V<FeedbackCell> feedback_cell =
        __ HeapConstant(node->feedback_cell().object());

    SetMap(node, __ template CallBuiltin<builtin::FastNewClosure>(
                     frame_state, context,
                     {.shared_function_info = shared_function_info,
                      .feedback_cell = feedback_cell}));

    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::CreateClosure* node,
                                const maglev::ProcessingState& state) {
    NoThrowingScopeRequired no_throws(node);

    V<Context> context = Map(node->ContextInput());
    V<SharedFunctionInfo> shared_function_info =
        __ HeapConstant(node->shared_function_info().object());
    V<FeedbackCell> feedback_cell =
        __ HeapConstant(node->feedback_cell().object());

    V<JSFunction> closure = __ template CallRuntime<runtime::NewClosure>(
        context, {.shared_function_info = shared_function_info,
                  .feedback_cell = feedback_cell});

    SetMap(node, closure);

    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::CallWithArrayLike* node,
                                const maglev::ProcessingState& state) {
    ThrowingScope throwing_scope(this, node);

    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());
    V<Context> context = Map(node->ContextInput());
    V<Object> function = Map(node->TargetInput());
    V<Object> receiver = Map(node->ReceiverInput());
    V<Object> arguments_list = Map(node->ArgumentsListInput());

    SetMap(node, __ CallBuiltin_CallWithArrayLike(
                     isolate_, graph_zone(), frame_state, context, receiver,
                     function, arguments_list, ShouldLazyDeoptOnThrow(node)));

    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::CallWithSpread* node,
                                const maglev::ProcessingState& state) {
    ThrowingScope throwing_scope(this, node);

    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());
    V<Context> context = Map(node->ContextInput());
    V<Object> function = Map(node->TargetInput());
    V<Object> spread = Map(node->spread());

    base::SmallVector<V<Object>, 16> arguments_no_spread;
    for (auto arg : node->args_no_spread()) {
      arguments_no_spread.push_back(Map(arg));
    }

    SetMap(node, __ CallBuiltin_CallWithSpread(
                     isolate_, graph_zone(), frame_state, context, function,
                     node->num_args_no_spread(), spread,
                     base::VectorOf(arguments_no_spread),
                     ShouldLazyDeoptOnThrow(node)));

    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::CallForwardVarargs* node,
                                const maglev::ProcessingState& state) {
    ThrowingScope throwing_scope(this, node);

    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());
    V<JSFunction> function = Map(node->TargetInput());
    V<Context> context = Map(node->ContextInput());

    base::SmallVector<V<Object>, 16> arguments;
    for (auto arg : node->args()) {
      arguments.push_back(Map(arg));
    }
    DCHECK_EQ(node->num_args(), arguments.size());

    Builtin builtin;
    switch (node->target_type()) {
      case maglev::Call::TargetType::kJSFunction:
        builtin = Builtin::kCallFunctionForwardVarargs;
        break;
      case maglev::Call::TargetType::kAny:
        builtin = Builtin::kCallForwardVarargs;
        break;
    }
    V<Object> call = __ CallBuiltin_CallForwardVarargs(
        isolate_, graph_zone(), builtin, frame_state, context, function,
        node->num_args(), node->start_index(), base::VectorOf(arguments),
        ShouldLazyDeoptOnThrow(node));

    SetMap(node, call);
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::Construct* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());
    base::SmallVector<OpIndex, 16> arguments;

    arguments.push_back(Map(node->TargetInput()));
    arguments.push_back(Map(node->NewTargetInput()));
    arguments.push_back(__ Word32Constant(node->num_args()));

#if !defined(V8_TARGET_ARCH_ARM64) && !V8_X64_16BYTE_STACK_ALIGNMENT_BOOL
    arguments.push_back(__ WordPtrConstant(node->feedback().index()));
    arguments.push_back(__ HeapConstant(node->feedback().vector));
#endif

    for (auto arg : node->args()) {
      arguments.push_back(Map(arg));
    }

    arguments.push_back(Map(node->ContextInput()));

#if !defined(V8_TARGET_ARCH_ARM64) && !V8_X64_16BYTE_STACK_ALIGNMENT_BOOL
    // Construct_WithFeedback can't be called from Turboshaft when stack
    // alignment is enforced, because of the stack alignment requirements:
    // the feedback vector is dropped by Construct_WithFeedback while the other
    // arguments are passed through to Construct. As a result, when the feedback
    // vector is pushed on the stack, it should be padded to 16-bytes, but there
    // is no way to express this in Turboshaft.
    // Anyways, long-term we'll want to feedback-specialize Construct in the
    // frontend (ie, probably in Maglev), so we don't really need to adapt
    // Turboshaft to be able to call Construct_WithFeedback when stack alignment
    // is enforced.
    static constexpr int kFeedbackVector = 1;
    int stack_arg_count = node->num_args() + kFeedbackVector;
    Builtin builtin = Builtin::kConstruct_WithFeedback;
#else
    int stack_arg_count = node->num_args();
    Builtin builtin = Builtin::kConstruct;
#endif

    GENERATE_AND_MAP_BUILTIN_CALL(node, builtin, frame_state,
                                  base::VectorOf(arguments), stack_arg_count);

    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::ConstructWithSpread* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());

    base::SmallVector<OpIndex, 16> arguments;
    arguments.push_back(Map(node->TargetInput()));
    arguments.push_back(Map(node->NewTargetInput()));
    arguments.push_back(__ Word32Constant(node->num_args_no_spread()));
    arguments.push_back(Map(node->spread()));

    for (auto arg : node->args_no_spread()) {
      arguments.push_back(Map(arg));
    }

    arguments.push_back(Map(node->ContextInput()));

    GENERATE_AND_MAP_BUILTIN_CALL(node, Builtin::kConstructWithSpread,
                                  frame_state, base::VectorOf(arguments),
                                  node->num_args_no_spread());
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::ConstructForwardVarargs* node,
                                const maglev::ProcessingState& state) {
    ThrowingScope throwing_scope(this, node);

    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());
    V<JSFunction> target = Map(node->TargetInput());
    V<JSFunction> new_target = Map(node->NewTargetInput());
    V<Context> context = Map(node->ContextInput());

    base::SmallVector<V<Object>, 16> arguments;
    for (auto arg : node->args()) {
      arguments.push_back(Map(arg));
    }
    DCHECK_EQ(node->num_args(), arguments.size());

    Builtin builtin;
    switch (node->target_type()) {
      case maglev::Call::TargetType::kJSFunction:
        builtin = Builtin::kConstructFunctionForwardVarargs;
        break;
      case maglev::Call::TargetType::kAny:
        builtin = Builtin::kConstructForwardVarargs;
        break;
    }
    V<Object> call = __ CallBuiltin_ConstructForwardVarargs(
        isolate_, graph_zone(), builtin, frame_state, context, target,
        new_target, node->num_args(), node->start_index(),
        base::VectorOf(arguments), ShouldLazyDeoptOnThrow(node));

    SetMap(node, call);
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::CheckConstructResult* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, __ CheckConstructResult(Map(node->ConstructResultInput()),
                                         Map(node->ImplicitReceiverInput())));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::CheckDerivedConstructResult* node,
                                const maglev::ProcessingState& state) {
    ThrowingScope throwing_scope(this, node);
    V<Object> construct_result = Map(node->ConstructResultInput());
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());
    __ CheckDerivedConstructResult(construct_result, frame_state,
                                   native_context(),
                                   ShouldLazyDeoptOnThrow(node));
    SetMap(node, construct_result);
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::SetKeyedGeneric* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());

    OpIndex arguments[] = {Map(node->ObjectInput()),
                           Map(node->KeyInput()),
                           Map(node->ValueInput()),
                           __ TaggedIndexConstant(node->feedback().index()),
                           __ HeapConstant(node->feedback().vector),
                           Map(node->ContextInput())};

    GENERATE_AND_MAP_BUILTIN_CALL(node, Builtin::kKeyedStoreIC, frame_state,
                                  base::VectorOf(arguments));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::GetKeyedGeneric* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());

    OpIndex arguments[] = {Map(node->ObjectInput()), Map(node->KeyInput()),
                           __ TaggedIndexConstant(node->feedback().index()),
                           __ HeapConstant(node->feedback().vector),
                           Map(node->ContextInput())};

    GENERATE_AND_MAP_BUILTIN_CALL(node, Builtin::kKeyedLoadIC, frame_state,
                                  base::VectorOf(arguments));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::SetNamedGeneric* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());

    OpIndex arguments[] = {Map(node->ObjectInput()),
                           __ HeapConstant(node->name().object()),
                           Map(node->ValueInput()),
                           __ TaggedIndexConstant(node->feedback().index()),
                           __ HeapConstant(node->feedback().vector),
                           Map(node->ContextInput())};

    GENERATE_AND_MAP_BUILTIN_CALL(node, Builtin::kStoreIC, frame_state,
                                  base::VectorOf(arguments));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::LoadNamedGeneric* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());

    OpIndex arguments[] = {
        Map(node->ObjectInput()), __ HeapConstant(node->name().object()),
        __ TaggedIndexConstant(node->feedback().index()),
        __ HeapConstant(node->feedback().vector), Map(node->ContextInput())};

    GENERATE_AND_MAP_BUILTIN_CALL(node, Builtin::kLoadIC, frame_state,
                                  base::VectorOf(arguments));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::LoadDictionaryField* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());

    V<JSReceiver> object = Map(node->ObjectInput());
    V<Context> context = Map(node->ContextInput());

    InternalIndex dictionary_index(node->dictionary_index());
    FeedbackSource feedback(node->feedback());

    ThrowingScope throwing_scope(this, node);
    V<Object> result = __ LoadDictionaryField(
        object, Map(node->ReceiverInput()), context, frame_state,
        dictionary_index.raw_value(), node->name(), feedback, node->is_super(),
        ShouldLazyDeoptOnThrow(node));
    SetMap(node, result);
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::LoadNamedFromSuperGeneric* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());

    OpIndex arguments[] = {Map(node->ReceiverInput()),
                           Map(node->LookupStartObjectInput()),
                           __ HeapConstant(node->name().object()),
                           __ TaggedIndexConstant(node->feedback().index()),
                           __ HeapConstant(node->feedback().vector),
                           Map(node->ContextInput())};

    GENERATE_AND_MAP_BUILTIN_CALL(node, Builtin::kLoadSuperIC, frame_state,
                                  base::VectorOf(arguments));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::LoadGlobal* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());

    OpIndex arguments[] = {__ HeapConstant(node->name().object()),
                           __ TaggedIndexConstant(node->feedback().index()),
                           __ HeapConstant(node->feedback().vector),
                           Map(node->ContextInput())};

    Builtin builtin;
    switch (node->typeof_mode()) {
      case TypeofMode::kInside:
        builtin = Builtin::kLoadGlobalICInsideTypeof;
        break;
      case TypeofMode::kNotInside:
        builtin = Builtin::kLoadGlobalIC;
        break;
    }

    GENERATE_AND_MAP_BUILTIN_CALL(node, builtin, frame_state,
                                  base::VectorOf(arguments));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::StoreGlobal* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());

    OpIndex arguments[] = {
        __ HeapConstant(node->name().object()), Map(node->ValueInput()),
        __ TaggedIndexConstant(node->feedback().index()),
        __ HeapConstant(node->feedback().vector), Map(node->ContextInput())};

    GENERATE_AND_MAP_BUILTIN_CALL(node, Builtin::kStoreGlobalIC, frame_state,
                                  base::VectorOf(arguments));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::DefineKeyedOwnGeneric* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());

    OpIndex arguments[] = {Map(node->ObjectInput()),
                           Map(node->KeyInput()),
                           Map(node->ValueInput()),
                           Map(node->FlagsInput()),
                           __ TaggedIndexConstant(node->feedback().index()),
                           __ HeapConstant(node->feedback().vector),
                           Map(node->ContextInput())};

    GENERATE_AND_MAP_BUILTIN_CALL(node, Builtin::kDefineKeyedOwnIC, frame_state,
                                  base::VectorOf(arguments));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::DefineNamedOwnGeneric* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());

    OpIndex arguments[] = {Map(node->ObjectInput()),
                           __ HeapConstant(node->name().object()),
                           Map(node->ValueInput()),
                           __ TaggedIndexConstant(node->feedback().index()),
                           __ HeapConstant(node->feedback().vector),
                           Map(node->ContextInput())};

    GENERATE_AND_MAP_BUILTIN_CALL(node,
                                  node->in_literal()
                                      ? Builtin::kDefineNamedOwnInLiteralIC
                                      : Builtin::kDefineNamedOwnIC,
                                  frame_state, base::VectorOf(arguments));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::GetIterator* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());

    OpIndex arguments[] = {
        Map(node->ReceiverInput()), __ TaggedIndexConstant(node->load_slot()),
        __ TaggedIndexConstant(node->call_slot()),
        __ HeapConstant(node->feedback()), Map(node->ContextInput())};

    GENERATE_AND_MAP_BUILTIN_CALL(node, Builtin::kGetIteratorWithFeedback,
                                  frame_state, base::VectorOf(arguments));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::CreateShallowObjectLiteral* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());

    OpIndex arguments[] = {
        __ HeapConstant(node->feedback().vector),
        __ TaggedIndexConstant(node->feedback().index()),
        __ HeapConstant(node->boilerplate_descriptor().object()),
        __ SmiConstant(Smi::FromInt(node->flags())), native_context()};

    GENERATE_AND_MAP_BUILTIN_CALL(node, Builtin::kCreateShallowObjectLiteral,
                                  frame_state, base::VectorOf(arguments));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::CreateShallowArrayLiteral* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());

    OpIndex arguments[] = {__ HeapConstant(node->feedback().vector),
                           __ TaggedIndexConstant(node->feedback().index()),
                           __ HeapConstant(node->constant_elements().object()),
                           __ SmiConstant(Smi::FromInt(node->flags())),
                           native_context()};

    GENERATE_AND_MAP_BUILTIN_CALL(node, Builtin::kCreateShallowArrayLiteral,
                                  frame_state, base::VectorOf(arguments));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::StoreInArrayLiteralGeneric* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());

    OpIndex arguments[] = {Map(node->ObjectInput()),
                           Map(node->NameInput()),
                           Map(node->ValueInput()),
                           __ TaggedIndexConstant(node->feedback().index()),
                           __ HeapConstant(node->feedback().vector),
                           native_context()};

    GENERATE_AND_MAP_BUILTIN_CALL(node, Builtin::kStoreInArrayLiteralIC,
                                  frame_state, base::VectorOf(arguments));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::MapPrototypeGet* node,
                                const maglev::ProcessingState& state) {
    V<Object> table = Map(node->TableInput());
    V<Smi> key = Map(node->KeyInput());

    V<Smi> entry = __ FindOrderedHashMapEntry(table, key);
    ScopedVar<Object, AssemblerT> result(this, undefined_value_);

    IF_NOT (__ TaggedEqual(entry, __ SmiConstant(Smi::FromInt(-1)))) {
      result =
          __ LoadElement(table, AccessBuilderTS::ForOrderedHashMapEntryValue(),
                         __ ChangeInt32ToIntPtr(__ UntagSmi(entry)));
    }

    SetMap(node, result);

    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::MapPrototypeGetInt32Key* node,
                                const maglev::ProcessingState& state) {
    V<Object> table = Map(node->TableInput());
    V<Word32> key = Map(node->KeyInput());

    V<WordPtr> entry = __ FindOrderedHashMapEntryForInt32Key(table, key);
    ScopedVar<Object, AssemblerT> result(this, undefined_value_);

    IF_NOT (__ Word32Equal(__ TruncateWordPtrToWord32(entry), -1)) {
      result = __ LoadElement(
          table, AccessBuilderTS::ForOrderedHashMapEntryValue(), entry);
    }

    SetMap(node, result);

    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::MapPrototypeHas* node,
                                const maglev::ProcessingState& state) {
    V<Object> table = Map(node->TableInput());
    V<Smi> key = Map(node->KeyInput());

    V<Smi> entry = __ FindOrderedHashMapEntry(table, key);
    ScopedVar<Object, AssemblerT> result(
        this, __ HeapConstant(local_factory_->true_value()));

    IF (__ TaggedEqual(entry, __ SmiConstant(Smi::FromInt(-1)))) {
      result = __ HeapConstant(local_factory_->false_value());
    }
    SetMap(node, result);

    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::MapPrototypeHasInt32Key* node,
                                const maglev::ProcessingState& state) {
    V<Object> table = Map(node->TableInput());
    V<Word32> key = Map(node->KeyInput());

    V<WordPtr> entry = __ FindOrderedHashMapEntryForInt32Key(table, key);
    ScopedVar<Object, AssemblerT> result(
        this, __ HeapConstant(local_factory_->true_value()));

    IF (__ Word32Equal(__ TruncateWordPtrToWord32(entry), -1)) {
      result = __ HeapConstant(local_factory_->false_value());
    }
    SetMap(node, result);

    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::SetPrototypeHas* node,
                                const maglev::ProcessingState& state) {
    V<Object> table = Map(node->TableInput());
    V<Smi> key = Map(node->KeyInput());

    V<Smi> entry = __ FindOrderedHashSetEntry(table, key);
    ScopedVar<Object, AssemblerT> result(
        this, __ HeapConstant(local_factory_->true_value()));

    IF (__ TaggedEqual(entry, __ SmiConstant(Smi::FromInt(-1)))) {
      result = __ HeapConstant(local_factory_->false_value());
    }
    SetMap(node, result);

    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::WeakMapPrototypeGet* node,
                                const maglev::ProcessingState& state) {
    V<JSWeakCollection> receiver = Map(node->ReceiverInput());
    V<Object> key = Map(node->KeyInput());
    SetMap(node, __ WeakCollectionGet(receiver, key));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::StringSlice* node,
                                const maglev::ProcessingState& state) {
    V<String> string = Map(node->StringInput());
    V<Word32> start = Map(node->StartIndexInput());
    V<Word32> end = Map(node->EndIndexInput());
    V<String> slice = __ StringSlice(string, start, end);
    SetMap(node, slice);
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::StringSubstring* node,
                                const maglev::ProcessingState& state) {
    V<String> string = Map(node->StringInput());
    V<Word32> from = Map(node->FromInput());
    V<Word32> to = Map(node->ToInput());
    V<String> substring = __ StringSubstring(string, from, to);
    SetMap(node, substring);
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::ObjectIsArray* node,
                                const maglev::ProcessingState& state) {
    ThrowingScope throwing_scope(this, node);
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());
    LazyDeoptOnThrow lazy_deopt_on_throw = ShouldLazyDeoptOnThrow(node);

    V<Boolean> is_array =
        __ ObjectIsArray(Map(node->ValueInput()), frame_state, native_context(),
                         lazy_deopt_on_throw);

    SetMap(node, is_array);
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::ProcessWasmArgument* node,
                                const maglev::ProcessingState& state) {
    // ProcessWasmArgument is an identity node emitted by the Maglev graph
    // builder for arguments to JS-to-Wasm wrapper calls. It carries an eager
    // deopt frame state (pre-call checkpoint) that the
    // wasm-in-js-inlining reducer uses for conversion builtins.
    V<Object> value = Map(node->ValueInput());
#if V8_ENABLE_WEBASSEMBLY
    DCHECK(v8_flags.wasm_in_js_inlining_wrapper);
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    SetMap(node, __ ProcessWasmArgument(value, frame_state));
    // Ensure WasmInJSInliningPhase runs to strip ProcessWasmArgumentOp
    // even when the corresponding Call lacks js_wasm_call_parameters
    // (e.g. because speculation was disallowed for that call site).
    __ data()->set_turbolev_graph_has_inlineable_wasm_calls();
    return maglev::ProcessResult::kContinue;
#else
    UNREACHABLE();
#endif  // V8_ENABLE_WEBASSEMBLY
  }

  maglev::ProcessResult Process(maglev::TestInstanceOf* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());

    OpIndex arguments[] = {Map(node->ObjectInput()), Map(node->CallableInput()),
                           Map(node->ContextInput())};

    GENERATE_AND_MAP_BUILTIN_CALL(node, Builtin::kInstanceOf, frame_state,
                                  base::VectorOf(arguments));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::DeleteProperty* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());

    OpIndex arguments[] = {
        Map(node->ObjectInput()), Map(node->KeyInput()),
        __ SmiConstant(Smi::FromInt(static_cast<int>(node->mode()))),
        Map(node->ContextInput())};

    GENERATE_AND_MAP_BUILTIN_CALL(node, Builtin::kDeleteProperty, frame_state,
                                  base::VectorOf(arguments));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::ToName* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());

    OpIndex arguments[] = {Map(node->ValueInput()), Map(node->ContextInput())};

    GENERATE_AND_MAP_BUILTIN_CALL(node, Builtin::kToName, frame_state,
                                  base::VectorOf(arguments));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::CreateRegExpLiteral* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());

    OpIndex arguments[] = {__ HeapConstant(node->feedback().vector),
                           __ TaggedIndexConstant(node->feedback().index()),
                           __ HeapConstant(node->pattern().object()),
                           __ SmiConstant(Smi::FromInt(node->flags())),
                           native_context()};

    GENERATE_AND_MAP_BUILTIN_CALL(node, Builtin::kCreateRegExpLiteral,
                                  frame_state, base::VectorOf(arguments));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::GetTemplateObject* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());

    OpIndex arguments[] = {
        __ HeapConstant(node->shared_function_info().object()),
        Map(node->DescriptionInput()),
        __ WordPtrConstant(node->feedback().index()),
        __ HeapConstant(node->feedback().vector), native_context()};

    GENERATE_AND_MAP_BUILTIN_CALL(node, Builtin::kGetTemplateObject,
                                  frame_state, base::VectorOf(arguments));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::CreateObjectLiteral* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());

    OpIndex arguments[] = {
        __ HeapConstant(node->feedback().vector),
        __ TaggedIndexConstant(node->feedback().index()),
        __ HeapConstant(node->boilerplate_descriptor().object()),
        __ SmiConstant(Smi::FromInt(node->flags())), native_context()};

    GENERATE_AND_MAP_BUILTIN_CALL(node,
                                  Builtin::kCreateObjectFromSlowBoilerplate,
                                  frame_state, base::VectorOf(arguments));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::CreateFastArrayElements* node,
                                const maglev::ProcessingState& state) {
    V<Word32> length = Map(node->LengthInput());
    SetMap(node,
           __ NewArray(__ ChangeInt32ToIntPtr(length),
                       NewArrayOp::Kind::kObject, node->allocation_type()));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::NewConsString* node,
                                const maglev::ProcessingState& state) {
    SetMap(node,
           __ NewConsString(Map(node->LengthInput()), Map(node->FirstInput()),
                            Map(node->SecondInput())));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::CreateArrayLiteral* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());

    OpIndex arguments[] = {__ HeapConstant(node->feedback().vector),
                           __ TaggedIndexConstant(node->feedback().index()),
                           __ HeapConstant(node->constant_elements().object()),
                           __ SmiConstant(Smi::FromInt(node->flags())),
                           native_context()};

    GENERATE_AND_MAP_BUILTIN_CALL(node,
                                  Builtin::kCreateArrayFromSlowBoilerplate,
                                  frame_state, base::VectorOf(arguments));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::ForInPrepare* node,
                                const maglev::ProcessingState& state) {
    OpIndex arguments[] = {Map(node->EnumeratorInput()),
                           __ TaggedIndexConstant(node->feedback().index()),
                           __ HeapConstant(node->feedback().vector),
                           Map(node->ContextInput())};

    V<Any> call = GenerateBuiltinCall(node, Builtin::kForInPrepare,
                                      OptionalV<LazyFrameState>::Nullopt(),
                                      base::VectorOf(arguments));
    SetMap(node, __ Projection(call, 0, RegisterRepresentation::Tagged()));
    second_return_value_ = V<Object>::Cast(
        __ Projection(call, 1, RegisterRepresentation::Tagged()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::ForInNext* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());

    OpIndex arguments[] = {__ WordPtrConstant(node->feedback().index()),
                           Map(node->ReceiverInput()),
                           Map(node->CacheArrayInput()),
                           Map(node->CacheTypeInput()),
                           Map(node->CacheIndexInput()),
                           __ HeapConstant(node->feedback().vector),
                           Map(node->ContextInput())};

    GENERATE_AND_MAP_BUILTIN_CALL(node, Builtin::kForInNext, frame_state,
                                  base::VectorOf(arguments));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::FulfillPromise* node,
                                const maglev::ProcessingState&) {
    OpIndex arguments[] = {Map(node->PromiseInput()), Map(node->ValueInput()),
                           native_context()};

    constexpr OptionalV<LazyFrameState> kNoFrameState = {};
    GENERATE_AND_MAP_BUILTIN_CALL(node, Builtin::kFulfillPromise, kNoFrameState,
                                  base::VectorOf(arguments));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::CheckSmi* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    __ DeoptimizeIfNot(__ ObjectIsSmi(Map(node->ValueInput())), frame_state,
                       DeoptimizeReason::kNotASmi,
                       node->eager_deopt_info()->feedback_to_update());
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::CheckInt32IsSmi* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    DeoptIfInt32IsNotSmi(node->ValueInput(), frame_state,
                         node->eager_deopt_info()->feedback_to_update());
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::CheckUint32IsSmi* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    __ DeoptimizeIfNot(
        __ Uint32LessThanOrEqual(Map(node->ValueInput()), Smi::kMaxValue),
        frame_state, DeoptimizeReason::kNotASmi,
        node->eager_deopt_info()->feedback_to_update());
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::CheckIntPtrIsSmi* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    __ DeoptimizeIfNot(
        __ UintPtrLessThanOrEqual(Map(node->ValueInput()), Smi::kMaxValue),
        frame_state, DeoptimizeReason::kNotASmi,
        node->eager_deopt_info()->feedback_to_update());
    // TODO(388844115): Rename the IntPtr in Maglev to make it clear it's
    // non-negative.
    return maglev::ProcessResult::kContinue;
  }

  template <Either<maglev::CheckFloat64IsSmi, maglev::CheckHoleyFloat64IsSmi> T>
  maglev::ProcessResult Process(T* node, const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    V<Word32> w32 = __ ChangeFloat64ToInt32OrDeopt(
        Map(node->ValueInput()), frame_state,
        CheckForMinusZeroMode::kCheckForMinusZero,
        node->eager_deopt_info()->feedback_to_update());
    if (!SmiValuesAre32Bits()) {
      DeoptIfInt32IsNotSmi(w32, frame_state,
                           node->eager_deopt_info()->feedback_to_update());
    }
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::CheckNumber* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    V<Object> input = Map(node->ValueInput());
    V<Word32> check;
    if (node->mode() == Object::Conversion::kToNumeric) {
      check = __ ObjectIsNumberOrBigInt(input);
    } else {
      DCHECK_EQ(node->mode(), Object::Conversion::kToNumber);
      check = __ ObjectIsNumber(input);
    }
    __ DeoptimizeIfNot(check, frame_state, DeoptimizeReason::kNotANumber,
                       node->eager_deopt_info()->feedback_to_update());
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::CheckHeapObject* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    __ DeoptimizeIf(__ ObjectIsSmi(Map(node->ValueInput())), frame_state,
                    DeoptimizeReason::kSmi,
                    node->eager_deopt_info()->feedback_to_update());
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::CheckedNumberToInt32* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    V<Object> input = Map(node->ValueInput());
    ScopedVar<Word32, AssemblerT> value(this);
    IF (__ IsSmi(input)) {
      value = __ UntagSmi(V<Smi>::Cast(input));
    } ELSE {
      __ DeoptimizeIfNot(__ IsHeapNumberMap(__ LoadMapField(input)),
                         frame_state, DeoptimizeReason::kNotInt32,
                         node->eager_deopt_info()->feedback_to_update());
      value = __ ChangeFloat64ToInt32OrDeopt(
          __ LoadHeapNumberValue(V<HeapNumber>::Cast(input)), frame_state,
          CheckForMinusZeroMode::kCheckForMinusZero,
          node->eager_deopt_info()->feedback_to_update());
    }
    SetMap(node, value);
    return maglev::ProcessResult::kContinue;
  }
  void CheckMaps(V<Object> receiver_input, V<EagerFrameState> frame_state,
                 OptionalV<Map> object_map, const FeedbackSource& feedback,
                 const compiler::ZoneRefSet<Map>& maps, bool check_heap_object,
                 CheckMapsFlags flags) {
    Label<> done(this);
    if (check_heap_object) {
      OpIndex is_smi = __ IsSmi(receiver_input);
      if (AnyMapIsHeapNumber(maps)) {
        // Smis count as matching the HeapNumber map, so we're done.
        GOTO_IF(is_smi, done);
      } else {
        __ DeoptimizeIf(is_smi, frame_state, DeoptimizeReason::kWrongMap,
                        feedback);
      }
    }

#ifdef DEBUG
    if (flags & CheckMapsFlag::kTryMigrateInstance) {
      bool has_migration_targets = false;
      for (MapRef map : maps) {
        if (map.object()->is_migration_target()) {
          has_migration_targets = true;
          break;
        }
      }
      DCHECK(has_migration_targets);
    }
#endif  // DEBUG

    __ CheckMaps(V<HeapObject>::Cast(receiver_input), frame_state, object_map,
                 maps, flags, feedback);

    if (done.has_incoming_jump()) {
      GOTO(done);
      BIND(done);
    }
  }
  maglev::ProcessResult Process(maglev::CheckMaps* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    CheckMaps(Map(node->ReceiverInput()), frame_state, {},
              node->eager_deopt_info()->feedback_to_update(),
              node->maps().Clone(graph_zone()),
              node->check_type() == maglev::CheckType::kCheckHeapObject,
              CheckMapsFlag::kNone);
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::CheckHomomorphicMap* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());

    V<HeapObject> object = Map(node->ObjectInput());

    uint32_t length = node->homomorphic_array().length().value();
    CHECK_EQ(length, static_cast<uint32_t>(v8_flags.homomorphic_ic_count));

    __ CheckHomomorphic(
        object, frame_state, node->name(), node->homomorphic_array(),
        node->handler_value(),
        node->check_type() == maglev::CheckType::kCheckHeapObject,
        node->eager_deopt_info()->feedback_to_update());

    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::CheckMapsWithAlreadyLoadedMap* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    CheckMaps(Map(node->ReceiverInput()), frame_state, Map(node->MapInput()),
              node->eager_deopt_info()->feedback_to_update(),
              node->maps().Clone(graph_zone()), /*check_heap_object*/ false,
              CheckMapsFlag::kNone);
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::CheckMapsWithMigration* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    CheckMaps(Map(node->ReceiverInput()), frame_state, {},
              node->eager_deopt_info()->feedback_to_update(),
              node->maps().Clone(graph_zone()),
              node->check_type() == maglev::CheckType::kCheckHeapObject,
              CheckMapsFlag::kTryMigrateInstance);
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::CheckMapsWithMigrationAndDeopt* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    CheckMaps(Map(node->ReceiverInput()), frame_state, {},
              node->eager_deopt_info()->feedback_to_update(),
              node->maps().Clone(graph_zone()),
              node->check_type() == maglev::CheckType::kCheckHeapObject,
              CheckMapsFlag::kTryMigrateInstanceAndDeopt);
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::MigrateMapIfNeeded* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    SetMap(node,
           __ MigrateMapIfNeeded(
               Map(node->ReceiverInput()), Map(node->MapInput()), frame_state,
               node->eager_deopt_info()->feedback_to_update()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::CheckValue* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    __ DeoptimizeIfNot(__ TaggedEqual(Map(node->ValueInput()),
                                      __ HeapConstant(node->value().object())),
                       frame_state, node->deoptimize_reason(),
                       node->eager_deopt_info()->feedback_to_update());
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::CheckValueEqualsInt32* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    __ DeoptimizeIfNot(__ Word32Equal(Map(node->ValueInput()), node->value()),
                       frame_state, node->deoptimize_reason(),
                       node->eager_deopt_info()->feedback_to_update());
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::CheckFloat64SameValue* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    __ DeoptimizeIfNot(__ Float64SameValue(Map(node->ValueInput()),
                                           node->value().get_scalar()),
                       frame_state, node->deoptimize_reason(),
                       node->eager_deopt_info()->feedback_to_update());
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::CheckString* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    ObjectIsOp::InputAssumptions input_assumptions =
        node->check_type() == maglev::CheckType::kCheckHeapObject
            ? ObjectIsOp::InputAssumptions::kNone
            : ObjectIsOp::InputAssumptions::kHeapObject;
    V<Word32> check = __ ObjectIs(Map(node->ReceiverInput()),
                                  ObjectIsOp::Kind::kString, input_assumptions);
    __ DeoptimizeIfNot(check, frame_state, DeoptimizeReason::kNotAString,
                       node->eager_deopt_info()->feedback_to_update());
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::CheckStringOrStringWrapper* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    ObjectIsOp::InputAssumptions input_assumptions =
        node->check_type() == maglev::CheckType::kCheckHeapObject
            ? ObjectIsOp::InputAssumptions::kNone
            : ObjectIsOp::InputAssumptions::kHeapObject;
    V<Word32> check = __ ObjectIs(Map(node->ReceiverInput()),
                                  ObjectIsOp::Kind::kStringOrStringWrapper,
                                  input_assumptions);
    __ DeoptimizeIfNot(check, frame_state,
                       DeoptimizeReason::kNotAStringOrStringWrapper,
                       node->eager_deopt_info()->feedback_to_update());
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::CheckStringOrOddball* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    ObjectIsOp::InputAssumptions input_assumptions =
        node->check_type() == maglev::CheckType::kCheckHeapObject
            ? ObjectIsOp::InputAssumptions::kNone
            : ObjectIsOp::InputAssumptions::kHeapObject;
    V<Word32> check =
        __ ObjectIs(Map(node->ReceiverInput()),
                    ObjectIsOp::Kind::kStringOrOddball, input_assumptions);
    __ DeoptimizeIfNot(check, frame_state,
                       DeoptimizeReason::kNotAStringOrOddball,
                       node->eager_deopt_info()->feedback_to_update());
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::CheckSymbol* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    ObjectIsOp::InputAssumptions input_assumptions =
        node->check_type() == maglev::CheckType::kCheckHeapObject
            ? ObjectIsOp::InputAssumptions::kNone
            : ObjectIsOp::InputAssumptions::kHeapObject;
    V<Word32> check = __ ObjectIs(Map(node->ReceiverInput()),
                                  ObjectIsOp::Kind::kSymbol, input_assumptions);
    __ DeoptimizeIfNot(check, frame_state, DeoptimizeReason::kNotASymbol,
                       node->eager_deopt_info()->feedback_to_update());
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::CheckInstanceType* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    __ CheckInstanceType(
        Map(node->ValueInput()), frame_state,
        node->eager_deopt_info()->feedback_to_update(),
        node->first_instance_type(), node->last_instance_type(),
        node->check_type() != maglev::CheckType::kOmitHeapObjectCheck);

    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::CheckDynamicValue* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    __ DeoptimizeIfNot(
        __ TaggedEqual(Map(node->LeftInput()), Map(node->RightInput())),
        frame_state, node->deoptimize_reason(),
        node->eager_deopt_info()->feedback_to_update());
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::CheckedSmiSizedInt32* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    DeoptIfInt32IsNotSmi(node->ValueInput(), frame_state,
                         node->eager_deopt_info()->feedback_to_update());
    SetMap(node, Map(node->ValueInput()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::CheckNotHole* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    __ DeoptimizeIf(RootEqual(node->ObjectInput(), RootIndex::kTheHoleValue),
                    frame_state, DeoptimizeReason::kHole,
                    node->eager_deopt_info()->feedback_to_update());
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::CheckNotUndefined* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    __ DeoptimizeIf(RootEqual(node->ObjectInput(), RootIndex::kUndefinedValue),
                    frame_state, DeoptimizeReason::kHoleOrUndefined,
                    node->eager_deopt_info()->feedback_to_update());
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(
      maglev::CheckHoleyFloat64NotHoleOrUndefined* node,
      const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
    __ DeoptimizeIf(__ Float64IsUndefinedOrHole(Map(node->Float64Input())),
                    frame_state, DeoptimizeReason::kHoleOrUndefined,
                    node->eager_deopt_info()->feedback_to_update());
#else
    __ DeoptimizeIf(__ Float64IsHole(Map(node->Float64Input())), frame_state,
                    DeoptimizeReason::kHole,
                    node->eager_deopt_info()->feedback_to_update());
#endif  // V8_ENABLE_UNDEFINED_DOUBLE
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::CheckInt32Condition* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    bool negate_result = false;
    V<Word32> cmp = ConvertInt32Compare(node->LeftInput(), node->RightInput(),
                                        node->condition(), &negate_result);
    if (negate_result) {
      __ DeoptimizeIf(cmp, frame_state, node->deoptimize_reason(),
                      node->eager_deopt_info()->feedback_to_update());
    } else {
      __ DeoptimizeIfNot(cmp, frame_state, node->deoptimize_reason(),
                         node->eager_deopt_info()->feedback_to_update());
    }
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::CheckMaglevType* node,
                                const maglev::ProcessingState& state) {
    __ CheckMaglevType(Map(node->input(0)), node->expected_type());
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::Allocation* node,
                                const maglev::ProcessingState& state) {
    DCHECK(!node->HasBeenAnalysed() ||
           !node->HasBeenElided());  // Would have been removed otherwise.
    SetMap(node, __ FinishInitialization(__ Allocate<HeapObject>(
                     node->size(), node->allocation_type(), kTaggedAligned)));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::FoldedAllocation* node,
                                const maglev::ProcessingState& state) {
    UNREACHABLE();
  }
  maglev::ProcessResult Process(maglev::SubAllocation* node,
                                const maglev::ProcessingState& state) {
    UNREACHABLE();
  }

  maglev::ProcessResult Process(maglev::EnsureWritableFastElements* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, __ EnsureWritableFastElements(Map(node->ObjectInput()),
                                               Map(node->ElementsInput())));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::MaybeGrowFastElements* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    GrowFastElementsMode mode =
        IsDoubleElementsKind(node->elements_kind())
            ? GrowFastElementsMode::kDoubleElements
            : GrowFastElementsMode::kSmiOrObjectElements;
    SetMap(node, __ MaybeGrowFastElements(
                     Map(node->ObjectInput()), Map(node->ElementsInput()),
                     Map(node->IndexInput()), Map(node->ElementsLengthInput()),
                     frame_state, mode,
                     node->eager_deopt_info()->feedback_to_update()));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::ExtendPropertiesBackingStore* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    SetMap(node, __ ExtendPropertiesBackingStore(
                     Map(node->PropertyArrayInput()), Map(node->ObjectInput()),
                     node->old_map(), node->old_length(), frame_state,
                     node->eager_deopt_info()->feedback_to_update()));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::TransitionAndStoreArrayElement* node,
                                const maglev::ProcessingState& state) {
    __ TransitionAndStoreArrayElement(
        Map(node->ArrayInput()),
        __ ChangeInt32ToIntPtr(Map(node->IndexInput())),
        Map(node->ValueInput()),
        TransitionAndStoreArrayElementOp::Kind::kElement,
        node->fast_map().object(), node->double_map().object());
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::TransitionElementsKindOrCheckMap* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    ZoneRefSet<i::Map> sources(node->transition_sources().begin(),
                               node->transition_sources().end(), graph_zone());
    __ TransitionElementsKindOrCheckMap(
        Map(node->ObjectInput()), Map(node->MapInput()), frame_state,
        ElementsTransitionWithMultipleSources(
            sources, node->transition_target(),
            node->eager_deopt_info()->feedback_to_update()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::TransitionElementsKind* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, __ TransitionMultipleElementsKind(
                     Map(node->ObjectInput()), Map(node->MapInput()),
                     node->transition_sources(), node->transition_target()));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::HasInPrototypeChain* node,
                                const maglev::ProcessingState& state) {
    ThrowingScope throwing_scope(this, node);

    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());
    SetMap(node, __ HasInPrototypeChain(Map(node->ObjectInput()),
                                        Map(node->PrototypeInput()),
                                        frame_state, native_context(),
                                        ShouldLazyDeoptOnThrow(node)));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::UpdateJSArrayLength* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, __ UpdateJSArrayLength(Map(node->LengthInput()),
                                        Map(node->ObjectInput()),
                                        Map(node->IndexInput())));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::AllocateElementsArray* node,
                                const maglev::ProcessingState& state) {
    V<Word32> length = Map(node->LengthInput());
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    // Note that {length} cannot be negative (Maglev inserts a check before
    // AllocateElementsArray to ensure this).
    __ DeoptimizeIfNot(
        __ Uint32LessThan(length, JSArray::kInitialMaxFastElementArray),
        frame_state, DeoptimizeReason::kGreaterThanMaxFastElementArray,
        node->eager_deopt_info()->feedback_to_update());
    RETURN_IF_UNREACHABLE();

    NewArrayOp::Kind kind = IsDoubleElementsKind(node->elements_kind())
                                ? NewArrayOp::Kind::kDouble
                                : NewArrayOp::Kind::kObject;
    SetMap(node, __ NewArray(__ ChangeUint32ToUintPtr(length), kind,
                             node->allocation_type()));
    return maglev::ProcessResult::kContinue;
  }

  template <typename Node>
  maglev::ProcessResult StringConcatHelper(Node* node, V<String> left,
                                           V<String> right) {
    // When coming from Turbofan, StringConcat is always guarded by a check that
    // the length is less than String::kMaxLength, which prevents StringConcat
    // from ever throwing (and as a consequence of this, it does not need a
    // Context input). This is not the case for Maglev. To mimic Turbofan's
    // behavior, we thus insert here a length check.
    // TODO(dmercadier): I'm not convinced that these checks make a lot of
    // sense, since they make the graph bigger, and throwing before the builtin
    // call to StringConcat isn't super important since throwing is not supposed
    // to be fast. We should consider just calling the builtin and letting it
    // throw. With LazyDeopOnThrow, this is currently a bit verbose to
    // implement, so we should first find a way to have this LazyDeoptOnThrow
    // without adding a member to all throwing operations (like adding
    // LazyDeoptOnThrow in FrameStateOp).
    ThrowingScope throwing_scope(this, node);

    V<Word32> left_len = __ StringLength(left);
    V<Word32> right_len = __ StringLength(right);

    V<Tuple<Word32, Word32>> len_and_ovf =
        __ Int32AddCheckOverflow(left_len, right_len);
    V<Word32> len = __ Projection<0>(len_and_ovf);
    V<Word32> ovf = __ Projection<1>(len_and_ovf);

    Label<> throw_invalid_length(this);
    Label<> done(this);

    GOTO_IF(UNLIKELY(ovf), throw_invalid_length);
    GOTO_IF(LIKELY(__ Uint32LessThanOrEqual(len, String::kMaxLength)), done);

    GOTO(throw_invalid_length);
    BIND(throw_invalid_length);
    {
      GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());
      __ template CallRuntime<runtime::ThrowInvalidStringLength>(
          frame_state, native_context(), {}, ShouldLazyDeoptOnThrow(node));
      // We should not return from Throw.
      __ Unreachable();
    }

    BIND(done);
    SetMap(node, __ StringConcat(__ TagSmi(len), left, right));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::StringConcat* node,
                                const maglev::ProcessingState& state) {
    V<String> left = Map(node->LeftInput());
    V<String> right = Map(node->RightInput());
    return StringConcatHelper(node, left, right);
  }
  maglev::ProcessResult Process(maglev::UnwrapStringWrapper* node,
                                const maglev::ProcessingState& state) {
    V<HeapObject> string_or_wrapper = Map(node->ValueInput());

    ScopedVar<String, AssemblerT> string(this);
    IF (__ ObjectIsString(string_or_wrapper)) {
      string = V<String>::Cast(string_or_wrapper);
    } ELSE {
      string = V<String>::Cast(
          __ LoadTaggedField(V<JSPrimitiveWrapper>::Cast(string_or_wrapper),
                             offsetof(JSPrimitiveWrapper, value_)));
    }
    SetMap(node, string);
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::ConsStringMap* node,
                                const maglev::ProcessingState& state) {
    UNREACHABLE();
  }
  maglev::ProcessResult Process(maglev::StringEqual* node,
                                const maglev::ProcessingState& state) {
    if (node->input_mode() ==
        maglev::StringEqualInputMode::kStringsOrOddballs) {
      // TODO(marja): Can we get rid of the StringOrOddballStrictEqual operator,
      // by handling the oddballs somewhere and delegating strings to
      // StringEqual?
      SetMap(node, __ StringOrOddballStrictEqual(Map(node->LeftInput()),
                                                 Map(node->RightInput())));
    } else {
      SetMap(node,
             __ StringEqual(Map(node->LeftInput()), Map(node->RightInput())));
    }
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::StringLength* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, __ StringLength(Map(node->StringInput())));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::RegExpDataQuickCheckRejects* node,
                                const maglev::ProcessingState& state) {
    DCHECK_IMPLIES(V8_ENABLE_SANDBOX_BOOL,
                   node->DataInput().node()->Is<maglev::TrustedConstant>());
    SetMap(node, __ RegExpDataQuickCheckRejects(Map(node->DataInput()),
                                                Map(node->SubjectInput())));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::RegExpExecQuickCheckRejects* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, __ RegExpExecQuickCheckRejects(
                     Map(node->RegExpInput()), Map(node->SubjectInput()),
                     Map(node->LastIndexInput()), node->mode()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::StringIndexOf* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, __ StringIndexOf(Map(node->StringInput()),
                                  Map(node->SearchStringInput()),
                                  Map(node->PositionInput())));
    return maglev::ProcessResult::kContinue;
  }
#ifdef V8_INTL_SUPPORT
  maglev::ProcessResult Process(maglev::StringLocaleCompareIntl* node,
                                const maglev::ProcessingState& state) {
    ThrowingScope throwing_scope(this, node);
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());
    SetMap(node, __ StringLocaleCompareIntl(
                     Map<JSFunction>(node->LocaleCompareFnInput()),
                     Map(node->LeftInput()), Map(node->RightInput()),
                     Map<StringOrUndefined>(node->LocalesInput()), frame_state,
                     native_context(), ShouldLazyDeoptOnThrow(node)));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::StringToLowerCaseIntl* node,
                                const maglev::ProcessingState& state) {
    ThrowingScope throwing_scope(this, node);
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());
    SetMap(node, __ StringToLowerCaseIntl(Map(node->StringInput()), frame_state,
                                          native_context(),
                                          ShouldLazyDeoptOnThrow(node)));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::StringToUpperCaseIntl* node,
                                const maglev::ProcessingState& state) {
    ThrowingScope throwing_scope(this, node);
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());
    SetMap(node, __ StringToUpperCaseIntl(Map(node->StringInput()), frame_state,
                                          native_context(),
                                          ShouldLazyDeoptOnThrow(node)));
    return maglev::ProcessResult::kContinue;
  }
#endif  // V8_INTL_SUPPORT
  maglev::ProcessResult Process(maglev::StringAt* node,
                                const maglev::ProcessingState& state) {
    V<Word32> char_code =
        __ StringCharCodeAt(Map(node->StringInput()),
                            __ ChangeUint32ToUintPtr(Map(node->IndexInput())));
    SetMap(node, __ ConvertCharCodeToString(char_code));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::CheckedInternalizedString* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    SetMap(node, __ CheckedInternalizedString(
                     Map(node->ValueInput()), frame_state,
                     node->check_type() == maglev::CheckType::kCheckHeapObject,
                     node->eager_deopt_info()->feedback_to_update()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::CheckValueEqualsString* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    __ CheckValueEqualsString(Map(node->ValueInput()), node->value(),
                              frame_state,
                              node->eager_deopt_info()->feedback_to_update());
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::BuiltinStringFromCharCode* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, __ ConvertCharCodeToString(Map(node->CharCodeInput())));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(
      maglev::BuiltinStringPrototypeCharCodeOrCodePointAt* node,
      const maglev::ProcessingState& state) {
    if (node->mode() == maglev::BuiltinStringPrototypeCharCodeOrCodePointAt::
                            Mode::kCharCodeAt) {
      SetMap(node, __ StringCharCodeAt(
                       Map(node->StringInput()),
                       __ ChangeUint32ToUintPtr(Map(node->IndexInput()))));
    } else {
      DCHECK_EQ(node->mode(),
                maglev::BuiltinStringPrototypeCharCodeOrCodePointAt::Mode::
                    kCodePointAt);
      SetMap(node, __ StringCodePointAt(
                       Map(node->StringInput()),
                       __ ChangeUint32ToUintPtr(Map(node->IndexInput()))));
    }
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::ToString* node,
                                const maglev::ProcessingState& state) {
    ThrowingScope throwing_scope(this, node);

    Label<String> done(this);

    V<Object> value = Map(node->ValueInput());
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());

    GOTO_IF(__ ObjectIsString(value), done, V<String>::Cast(value));

    IF_NOT (__ IsSmi(value)) {
      if (node->mode() == maglev::ToString::ConversionMode::kConvertSymbol) {
        V<i::Map> map = __ LoadMapField(value);
        V<Word32> instance_type = __ LoadInstanceTypeField(map);
        IF (__ Word32Equal(instance_type, SYMBOL_TYPE)) {
          GOTO(done, __ template CallRuntime<runtime::SymbolDescriptiveString>(
                         frame_state, Map(node->ContextInput()),
                         {.symbol = V<Symbol>::Cast(value)},
                         ShouldLazyDeoptOnThrow(node)));
        }
      }
    }

    GOTO(done, __ template CallBuiltin<builtin::ToString>(
                   frame_state, Map(node->ContextInput()), {.o = value},
                   ShouldLazyDeoptOnThrow(node)));

    BIND(done, result);
    SetMap(node, result);
    return maglev::ProcessResult::kContinue;
  }

#define DEFINE_NUMBER_TO_STRING(Name)                                   \
  maglev::ProcessResult Process(maglev::Name##ToString* node,           \
                                const maglev::ProcessingState& state) { \
    NoThrowingScopeRequired no_throws(node);                            \
    SetMap(node, __ template CallBuiltin<builtin::Name##ToString>(      \
                     {.input = Map(node->ValueInput())}));              \
    return maglev::ProcessResult::kContinue;                            \
  }
  DEFINE_NUMBER_TO_STRING(Int32)
  DEFINE_NUMBER_TO_STRING(Float64)
  DEFINE_NUMBER_TO_STRING(Smi)
  DEFINE_NUMBER_TO_STRING(Number)
#undef DEFINE_NUMBER_TO_STRING

  maglev::ProcessResult Process(maglev::ArgumentsLength* node,
                                const maglev::ProcessingState& state) {
    // TODO(dmercadier): ArgumentsLength in Maglev returns a raw Word32, while
    // in Turboshaft, it returns a Smi. We thus untag this Smi here to match
    // Maglev's behavior, but it would be more efficient to change Turboshaft's
    // ArgumentsLength operation to return a raw Word32 as well.
    SetMap(node, __ UntagSmi(__ ArgumentsLength()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::ArgumentsElements* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, __ NewArgumentsElements(Map(node->ArgumentsCountInput()),
                                         node->create_arguments_type(),
                                         node->formal_parameter_count()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::RestLength* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, __ RestLength(node->formal_parameter_count()));
    return maglev::ProcessResult::kContinue;
  }

  template <typename NodeT>
  maglev::ProcessResult ProcessAbstractLoadTaggedField(
      NodeT* node, MemoryRepresentation mem_repr) {
    LoadOp::Kind kind = LoadOp::Kind::TaggedBase();
    if constexpr (requires { node->is_const(); }) {
      if (node->is_const()) kind = kind.Immutable();
    }
    V<Object> value =
        __ Load(Map(node->ValueInput()), kind, mem_repr, node->offset());
    SetMap(node, value);

    if (generator_analyzer_.has_header_bypasses() &&
        maglev_generator_context_node_ == nullptr &&
        node->ValueInput().node()->template Is<maglev::RegisterInput>() &&
        node->offset() == offsetof(JSGeneratorObject, context_)) {
      // This is loading the context of a generator for the 1st time. We save it
      // in {generator_context_} for later use.
      __ SetVariable(generator_context_, value);
      maglev_generator_context_node_ = node;
    }

    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::LoadTaggedField* node,
                                const maglev::ProcessingState& state) {
    maglev::ProcessResult result = ProcessAbstractLoadTaggedField(
        node, TaggedMemoryRepresentation(node->type()));
    if (node->stable_field_map().has_value()) {
      // Propagate the field's stable map so that LateLoadElimination knows
      // the map of the loaded value.
      __ AssumeMap(Map(node), compiler::ZoneRefSet<i::Map>(
                                  node->stable_field_map().value()));
    }
    return result;
  }
  maglev::ProcessResult Process(maglev::LoadContextSlotNoCells* node,
                                const maglev::ProcessingState& state) {
    return ProcessAbstractLoadTaggedField(node,
                                          MemoryRepresentation::AnyTagged());
  }
  maglev::ProcessResult Process(maglev::LoadContextSlot* node,
                                const maglev::ProcessingState& state) {
    V<Context> script_context = V<Context>::Cast(Map(node->ContextInput()));
    V<Object> value = __ LoadTaggedField(script_context, node->offset());
    ScopedVar<Object, AssemblerT> result(this, value);
    IF_NOT (__ IsSmi(value)) {
      V<i::Map> value_map = __ LoadMapField(value);
      IF (UNLIKELY(__ TaggedEqual(
              value_map,
              __ HeapConstant(local_factory_->context_cell_map())))) {
        V<ContextCell> slot = V<ContextCell>::Cast(value);
        V<Word32> slot_state =
            __ LoadField<Word32>(slot, AccessBuilder::ForContextCellState());
        static_assert(ContextCell::State::kConst == 0);
        static_assert(ContextCell::State::kSmi == 1);
        IF (__ Int32LessThanOrEqual(slot_state, ContextCell::kSmi)) {
          result = __ LoadField<Object>(
              slot, AccessBuilder::ForContextCellTaggedValue());
        } ELSE {
          IF (__ Word32Equal(slot_state, ContextCell::kInt32)) {
            result = V<Number>::Cast(__ ConvertUntaggedToJSPrimitive(
                __ LoadField<Word32>(slot,
                                     AccessBuilder::ForContextCellInt32Value()),
                ConvertUntaggedToJSPrimitiveOp::JSPrimitiveKind::kNumber,
                RegisterRepresentation::Word32(),
                ConvertUntaggedToJSPrimitiveOp::InputInterpretation::kSigned,
                CheckForMinusZeroMode::kDontCheckForMinusZero));
          } ELSE {
            result = __ AllocateHeapNumberWithValue(
                __ LoadField<Float64>(
                    slot, AccessBuilder::ForContextCellFloat64Value()),
                isolate_->factory());
          }
        }
      }
    }
    SetMap(node, result);
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::LoadFloat64* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, __ Load(Map(node->ValueInput()), LoadOp::Kind::TaggedBase(),
                         MemoryRepresentation::Float64(), node->offset()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::LoadInt32* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, __ Load(Map(node->ValueInput()), LoadOp::Kind::TaggedBase(),
                         MemoryRepresentation::Int32(), node->offset()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::LoadUint32* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, __ Load(Map(node->ValueInput()), LoadOp::Kind::TaggedBase(),
                         MemoryRepresentation::Uint32(), node->offset()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::LoadFixedArrayElement* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, __ LoadFixedArrayElement(
                     Map(node->ElementsInput()),
                     __ ChangeUint32ToUintPtr(Map(node->IndexInput()))));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::LoadFixedDoubleArrayElement* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, __ LoadFixedDoubleArrayElement(
                     Map(node->ElementsInput()),
                     __ ChangeUint32ToUintPtr(Map(node->IndexInput()))));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::LoadHoleyFixedDoubleArrayElement* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, __ LoadFixedDoubleArrayElement(
                     Map(node->ElementsInput()),
                     __ ChangeUint32ToUintPtr(Map(node->IndexInput()))));
    return maglev::ProcessResult::kContinue;
  }
  // Maps a maglev static type to the memory representation of a tagged
  // field access.
  MemoryRepresentation TaggedMemoryRepresentation(maglev::NodeType type) {
    if (maglev::NodeTypeIs(type, maglev::NodeType::kSmi)) {
      return MemoryRepresentation::TaggedSigned();
    }
    if (maglev::NodeTypeIs(type, maglev::NodeType::kAnyHeapObject)) {
      return MemoryRepresentation::TaggedPointer();
    }
    return MemoryRepresentation::AnyTagged();
  }
  MemoryRepresentation TaggedMemoryRepresentation(maglev::Input input) {
    return TaggedMemoryRepresentation(input.node()->GetStaticType(broker_));
  }
  // Write barrier kind for tagged stores for which we already established
  // that no write barrier is needed. With write barrier verification enabled,
  // such stores are marked as "skipped" rather than as "no barrier", which
  // makes the backend emit a runtime check.
  WriteBarrierKind ElidedWriteBarrierKind(maglev::Input value_input) {
    if (!v8_flags.verify_write_barriers ||
        value_input.node()->Is<maglev::SmiConstant>()) {
      return WriteBarrierKind::kNoWriteBarrier;
    }
    return WriteBarrierKind::kSkippedWriteBarrier;
  }
  WriteBarrierKind WriteBarrierKindFor(maglev::Input value_input,
                                       MemoryRepresentation mem_repr) {
    if (mem_repr == MemoryRepresentation::TaggedSigned()) {
      return ElidedWriteBarrierKind(value_input);
    }
    if (mem_repr == MemoryRepresentation::TaggedPointer()) {
      return WriteBarrierKind::kPointerWriteBarrier;
    }
    DCHECK(mem_repr == MemoryRepresentation::AnyTagged());
    return WriteBarrierKind::kFullWriteBarrier;
  }
  maglev::ProcessResult Process(maglev::StoreTaggedFieldNoWriteBarrier* node,
                                const maglev::ProcessingState& state) {
    MemoryRepresentation mem_repr =
        TaggedMemoryRepresentation(node->ValueInput());
    __ Store(Map(node->ObjectInput()), Map(node->ValueInput()),
             StoreOp::Kind::TaggedBase(), mem_repr,
             ElidedWriteBarrierKind(node->ValueInput()), node->offset(),
             node->initializing_or_transitioning());
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::StoreTaggedFieldWithWriteBarrier* node,
                                const maglev::ProcessingState& state) {
    MemoryRepresentation mem_repr =
        TaggedMemoryRepresentation(node->ValueInput());
    __ Store(Map(node->ObjectInput()), Map(node->ValueInput()),
             StoreOp::Kind::TaggedBase(), mem_repr,
             WriteBarrierKindFor(node->ValueInput(), mem_repr), node->offset(),
             node->initializing_or_transitioning());
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::StoreContextSlotWithWriteBarrier* node,
                                const maglev::ProcessingState& state) {
    V<Context> context = V<i::Context>::Cast(Map(node->ContextInput()));
    V<Object> new_value = Map(node->NewValueInput());
    V<Object> old_value = __ LoadTaggedField(context, node->offset());
    IF (__ IsSmi(old_value)) {
      __ Store(context, new_value, StoreOp::Kind::TaggedBase(),
               MemoryRepresentation::AnyTagged(),
               WriteBarrierKind::kFullWriteBarrier, node->offset(), false);
    } ELSE {
      V<i::Map> value_map = __ LoadMapField(old_value);
      IF (UNLIKELY(__ TaggedEqual(
              value_map,
              __ HeapConstant(local_factory_->context_cell_map())))) {
        GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());
        __ CallBuiltin<builtin::DetachContextCell>(
            frame_state, {.the_context = context,
                          .new_value = new_value,
                          .i = __ WordPtrConstant(node->index())});
      } ELSE {
        __ Store(context, new_value, StoreOp::Kind::TaggedBase(),
                 MemoryRepresentation::AnyTagged(),
                 WriteBarrierKind::kFullWriteBarrier, node->offset(), false);
      }
    }
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::StoreSmiContextCell* node,
                                const maglev::ProcessingState& state) {
    __ Store(Map(node->CellInput()), Map(node->ValueInput()),
             StoreOp::Kind::TaggedBase(), MemoryRepresentation::TaggedSigned(),
             ElidedWriteBarrierKind(node->ValueInput()), node->offset(), false);
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::StoreInt32ContextCell* node,
                                const maglev::ProcessingState& state) {
    __ Store(Map(node->CellInput()), Map(node->ValueInput()),
             StoreOp::Kind::TaggedBase(), MemoryRepresentation::Int32(),
             WriteBarrierKind::kNoWriteBarrier, node->offset());
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::StoreFloat64ContextCell* node,
                                const maglev::ProcessingState& state) {
    __ Store(Map(node->CellInput()), Map(node->ValueInput()),
             StoreOp::Kind::TaggedBase(), MemoryRepresentation::Float64(),
             WriteBarrierKind::kNoWriteBarrier, node->offset());
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(
      maglev::StoreTrustedPointerFieldWithWriteBarrier* node,
      const maglev::ProcessingState& state) {
    __ Store(Map(node->ObjectInput()), Map(node->ValueInput()),
             StoreOp::Kind::TaggedBase(),
             MemoryRepresentation::TrustedPointer(),
             WriteBarrierKind::kTrustedPointerWriteBarrier, node->offset(),
             node->initializing_or_transitioning(), node->tag());
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(
      maglev::StoreFixedArrayElementNoWriteBarrier* node,
      const maglev::ProcessingState& state) {
    MemoryRepresentation mem_repr =
        TaggedMemoryRepresentation(node->ValueInput());
    __ Store(Map(node->ElementsInput()),
             __ ChangeUint32ToUintPtr(Map(node->IndexInput())),
             Map(node->ValueInput()), StoreOp::Kind::TaggedBase(), mem_repr,
             ElidedWriteBarrierKind(node->ValueInput()),
             OFFSET_OF_DATA_START(FixedArray), kTaggedSizeLog2);
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(
      maglev::StoreFixedArrayElementWithWriteBarrier* node,
      const maglev::ProcessingState& state) {
    __ StoreFixedArrayElement(Map(node->ElementsInput()),
                              __ ChangeUint32ToUintPtr(Map(node->IndexInput())),
                              Map(node->ValueInput()),
                              WriteBarrierKind::kFullWriteBarrier);
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::StoreFixedDoubleArrayElement* node,
                                const maglev::ProcessingState& state) {
    V<Float64> value = Map(node->ValueInput());
    if (node->ValueInput().node()->UnwrapAliases()->MayBeHoleOrUndefinedNan()) {
      value = __ Float64SilenceNaN(value);
    }
    __ StoreFixedDoubleArrayElement(
        Map(node->ElementsInput()),
        __ ChangeUint32ToUintPtr(Map(node->IndexInput())), value);
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::StoreFixedDoubleArrayHole* node,
                                const maglev::ProcessingState& state) {
    __ StoreFixedDoubleArrayElement(
        Map(node->ElementsInput()),
        __ ChangeUint32ToUintPtr(Map(node->IndexInput())),
        __ Float64Constant(internal::Float64::hole_nan()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::StoreFixedHoleyDoubleArrayElement* node,
                                const maglev::ProcessingState& state) {
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
    ScopedVar<Float64, AssemblerT> value(this, Map(node->ValueInput()));
    IF (__ Float64IsHole(value)) {
      value = __ Float64Constant(internal::Float64::undefined_nan());
    }
#else
    V<Float64> value = Map(node->ValueInput());
#endif  // V8_ENABLE_UNDEFINED_DOUBLE
    __ StoreFixedDoubleArrayElement(
        Map(node->ElementsInput()),
        __ ChangeUint32ToUintPtr(Map(node->IndexInput())), value);
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::StoreMap* node,
                                const maglev::ProcessingState& state) {
    __ Store(Map(node->ValueInput()), __ HeapConstant(node->map().object()),
             StoreOp::Kind::TaggedBase(), MemoryRepresentation::TaggedPointer(),
             WriteBarrierKind::kMapWriteBarrier, offsetof(HeapObject, map_),
             /*maybe_initializing_or_transitioning*/ true);
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::StoreFloat64* node,
                                const maglev::ProcessingState& state) {
    V<Float64> value = Map(node->ValueInput());
    if (node->needs_nan_silencing()) {
      value = __ Float64SilenceNaN(value);
    }
    __ Store(Map(node->ObjectInput()), value, StoreOp::Kind::TaggedBase(),
             MemoryRepresentation::Float64(), WriteBarrierKind::kNoWriteBarrier,
             node->offset(), node->is_initializing());
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::UnsafeStoreHoleyFloat64* node,
                                const maglev::ProcessingState& state) {
    // Store raw bits as is; unlike StoreFixedHoleyDoubleArrayElement, do not
    // convert hole NaNs to undefined NaNs, so a hole NaN stays a hole.
    __ Store(Map(node->ObjectInput()), Map(node->ValueInput()),
             StoreOp::Kind::TaggedBase(), MemoryRepresentation::Float64(),
             WriteBarrierKind::kNoWriteBarrier, node->offset(),
             /*maybe_initializing_or_transitioning*/ true);
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::StoreInt32* node,
                                const maglev::ProcessingState& state) {
    __ Store(Map(node->ObjectInput()), Map(node->ValueInput()),
             StoreOp::Kind::TaggedBase(), MemoryRepresentation::Int32(),
             WriteBarrierKind::kNoWriteBarrier, node->offset());
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::StoreUint32* node,
                                const maglev::ProcessingState& state) {
    __ Store(Map(node->ObjectInput()), Map(node->ValueInput()),
             StoreOp::Kind::TaggedBase(), MemoryRepresentation::Uint32(),
             WriteBarrierKind::kNoWriteBarrier, node->offset());
    return maglev::ProcessResult::kContinue;
  }

  // For-in specific operations.
  maglev::ProcessResult Process(maglev::LoadEnumCacheLength* node,
                                const maglev::ProcessingState& state) {
    V<Word32> bitfield3 =
        __ LoadField<Word32>(V<i::Map>::Cast(Map(node->MapInput())),
                             AccessBuilder::ForMapBitField3());
    V<Word32> length = __ Word32ShiftRightLogical(
        __ Word32BitwiseAnd(bitfield3, Map::Bits3::EnumLengthBits::kMask),
        Map::Bits3::EnumLengthBits::kShift);
    SetMap(node, length);
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::CheckCacheIndicesNotCleared* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    // If the cache length is zero, we don't have any indices, so we know this
    // is ok even though the indices are the empty array.
    IF_NOT (__ Word32Equal(Map(node->CacheLengthInput()), 0)) {
      // Otherwise, an empty array with non-zero required length is not valid.
      V<Word32> condition =
          RootEqual(node->EnumIndicesInput(), RootIndex::kEmptyFixedArray);
      __ DeoptimizeIf(condition, frame_state,
                      DeoptimizeReason::kWrongEnumIndices,
                      node->eager_deopt_info()->feedback_to_update());
    }
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::LoadTaggedFieldByFieldIndex* node,
                                const maglev::ProcessingState& state) {
    SetMap(node,
           __ LoadFieldByIndex(Map(node->ObjectInput()),
                               __ UntagSmi(Map<Smi>(node->IndexInput()))));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::LoadTypedArrayLength* node,
                                const maglev::ProcessingState& state) {
    V<WordPtr> length =
        __ LoadField<WordPtr>(Map<JSTypedArray>(node->ValueInput()),
                              AccessBuilder::ForJSTypedArrayByteLength());

    int shift_size = ElementsKindToShiftSize(node->elements_kind());
    if (shift_size > 0) {
      DCHECK(shift_size == 1 || shift_size == 2 || shift_size == 3);
      length = __ WordPtrShiftRightLogical(length, shift_size);
    }
    SetMap(node, length);
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::LoadDataViewByteLength* node,
                                const maglev::ProcessingState& state) {
    SetMap(node,
           __ LoadField<WordPtr>(Map<JSDataView>(node->ValueInput()),
                                 AccessBuilder::ForJSDataViewByteLength()));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::LoadDataViewDataPointer* node,
                                const maglev::ProcessingState& state) {
    auto data_view = Map<JSDataView>(node->ValueInput());
    SetMap(node, __ LoadField<WordPtr>(
                     data_view, AccessBuilder::ForJSDataViewDataPointer()));
    // We need to keep the {object} (either the JSArrayBuffer or the JSDataView)
    // alive so that the GC will not release the JSArrayBuffer (if there's any)
    // as long as we are still operating on it.
    __ Retain(data_view);
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::CheckTypedArrayBounds* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    V<WordPtr> index = ConvertTypedArrayIndexForBoundsCheck(
        node->IndexInput(), node->LengthInput());
    __ DeoptimizeIfNot(__ UintPtrLessThan(index, Map(node->LengthInput())),
                       frame_state, DeoptimizeReason::kOutOfBounds,
                       node->eager_deopt_info()->feedback_to_update());
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::LoadUnsignedIntTypedArrayElement* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, BuildTypedArrayLoad(Map<JSTypedArray>(node->ObjectInput()),
                                     Map<Word32>(node->IndexInput()),
                                     node->elements_kind()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::LoadSignedIntTypedArrayElement* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, BuildTypedArrayLoad(Map<JSTypedArray>(node->ObjectInput()),
                                     Map<Word32>(node->IndexInput()),
                                     node->elements_kind()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::LoadDoubleTypedArrayElement* node,
                                const maglev::ProcessingState& state) {
    DCHECK_EQ(node->elements_kind(),
              any_of(FLOAT16_ELEMENTS, FLOAT32_ELEMENTS, FLOAT64_ELEMENTS));
    V<Untagged> loaded = BuildTypedArrayLoad(
        Map<JSTypedArray>(node->ObjectInput()), Map<Word32>(node->IndexInput()),
        node->elements_kind());
    SetMap(node, ConvertFloatElementToFloat64(loaded, node->elements_kind()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(
      maglev::LoadUnsignedIntConstantTypedArrayElement* node,
      const maglev::ProcessingState& state) {
    SetMap(node, BuildConstantTypedArrayLoad(node->typed_array(),
                                             Map<Word32>(node->IndexInput()),
                                             node->elements_kind()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(
      maglev::LoadSignedIntConstantTypedArrayElement* node,
      const maglev::ProcessingState& state) {
    SetMap(node, BuildConstantTypedArrayLoad(node->typed_array(),
                                             Map<Word32>(node->IndexInput()),
                                             node->elements_kind()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(
      maglev::LoadDoubleConstantTypedArrayElement* node,
      const maglev::ProcessingState& state) {
    DCHECK_EQ(node->elements_kind(),
              any_of(FLOAT16_ELEMENTS, FLOAT32_ELEMENTS, FLOAT64_ELEMENTS));
    V<Untagged> loaded = BuildConstantTypedArrayLoad(
        node->typed_array(), Map<Word32>(node->IndexInput()),
        node->elements_kind());
    SetMap(node, ConvertFloatElementToFloat64(loaded, node->elements_kind()));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::StoreIntTypedArrayElement* node,
                                const maglev::ProcessingState& state) {
    BuildTypedArrayStore(
        Map<JSTypedArray>(node->ObjectInput()), Map<Word32>(node->IndexInput()),
        Map<Untagged>(node->ValueInput()), node->elements_kind());
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::StoreDoubleTypedArrayElement* node,
                                const maglev::ProcessingState& state) {
    DCHECK_EQ(node->elements_kind(),
              any_of(FLOAT16_ELEMENTS, FLOAT32_ELEMENTS, FLOAT64_ELEMENTS));
    V<Untagged> value = TruncateFloat64ToFloatElement(
        Map<Float64>(node->ValueInput()), node->elements_kind());
    BuildTypedArrayStore(Map<JSTypedArray>(node->ObjectInput()),
                         Map<Word32>(node->IndexInput()), value,
                         node->elements_kind());
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::StoreIntConstantTypedArrayElement* node,
                                const maglev::ProcessingState& state) {
    BuildConstantTypedArrayStore(
        node->typed_array(), Map<Word32>(node->IndexInput()),
        Map<Untagged>(node->ValueInput()), node->elements_kind());
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(
      maglev::StoreDoubleConstantTypedArrayElement* node,
      const maglev::ProcessingState& state) {
    DCHECK_EQ(node->elements_kind(),
              any_of(FLOAT16_ELEMENTS, FLOAT32_ELEMENTS, FLOAT64_ELEMENTS));
    V<Untagged> value = TruncateFloat64ToFloatElement(
        Map<Float64>(node->ValueInput()), node->elements_kind());
    BuildConstantTypedArrayStore(node->typed_array(),
                                 Map<Word32>(node->IndexInput()), value,
                                 node->elements_kind());
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::CheckJSDataViewBounds* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    V<WordPtr> byte_length = Map<WordPtr>(node->ByteLengthInput());

    int element_size = ExternalArrayElementSize(node->element_type());
    if (element_size > 1) {
      // For element_size larger than 1, we need to make sure that {index} is
      // less than {byte_length}, but also that {index+element_size} is less
      // than {byte_length}. We do this by subtracting {element_size-1} from
      // {byte_length}: if the resulting length is greater than 0, then we can
      // just treat {element_size} as 1 and check if {index} is less than this
      // new {byte_length}.
      DCHECK(element_size == 2 || element_size == 4 || element_size == 8);
      byte_length = __ WordPtrSub(byte_length, element_size - 1);
      __ DeoptimizeIf(__ IntPtrLessThan(byte_length, 0), frame_state,
                      DeoptimizeReason::kOutOfBounds,
                      node->eager_deopt_info()->feedback_to_update());
    }
    __ DeoptimizeIfNot(__ UintPtrLessThan(__ ChangeInt32ToIntPtr(
                                              Map<Word32>(node->IndexInput())),
                                          byte_length),
                       frame_state, DeoptimizeReason::kOutOfBounds,
                       node->eager_deopt_info()->feedback_to_update());
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::LoadInt32DataViewElement* node,
                                const maglev::ProcessingState& state) {
    V<WordPtr> storage = Map<WordPtr>(node->DataPointerInput());
    V<Word32> is_little_endian =
        ToBit(node->IsLittleEndianInput(),
              TruncateJSPrimitiveToUntaggedOp::InputAssumptions::kObject);
    SetMap(node, __ LoadDataViewElement(
                     Map(node->ObjectInput()), storage,
                     __ ChangeInt32ToIntPtr(Map<Word32>(node->IndexInput())),
                     is_little_endian, node->external_array_type()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::LoadUint32DataViewElement* node,
                                const maglev::ProcessingState& state) {
    V<WordPtr> storage = Map<WordPtr>(node->DataPointerInput());
    V<Word32> is_little_endian =
        ToBit(node->IsLittleEndianInput(),
              TruncateJSPrimitiveToUntaggedOp::InputAssumptions::kObject);
    SetMap(node,
           __ LoadDataViewElement(
               Map(node->ObjectInput()), storage,
               __ ChangeInt32ToIntPtr(Map<Word32>(node->IndexInput())),
               is_little_endian, ExternalArrayType::kExternalUint32Array));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::LoadDoubleDataViewElement* node,
                                const maglev::ProcessingState& state) {
    V<WordPtr> storage = Map<WordPtr>(node->DataPointerInput());
    V<Word32> is_little_endian =
        ToBit(node->IsLittleEndianInput(),
              TruncateJSPrimitiveToUntaggedOp::InputAssumptions::kObject);
    V<Untagged> loaded = __ LoadDataViewElement(
        Map(node->ObjectInput()), storage,
        __ ChangeInt32ToIntPtr(Map<Word32>(node->IndexInput())),
        is_little_endian, node->external_array_type());
    SetMap(node,
           ConvertFloatElementToFloat64(loaded, node->external_array_type()));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::StoreInt32DataViewElement* node,
                                const maglev::ProcessingState& state) {
    V<WordPtr> storage = Map<WordPtr>(node->DataPointerInput());
    V<Word32> is_little_endian =
        ToBit(node->IsLittleEndianInput(),
              TruncateJSPrimitiveToUntaggedOp::InputAssumptions::kObject);
    __ StoreDataViewElement(
        Map(node->ObjectInput()), storage,
        __ ChangeInt32ToIntPtr(Map<Word32>(node->IndexInput())),
        Map<Word32>(node->ValueInput()), is_little_endian,
        node->external_array_type());
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::StoreDoubleDataViewElement* node,
                                const maglev::ProcessingState& state) {
    V<WordPtr> storage = Map<WordPtr>(node->DataPointerInput());
    V<Word32> is_little_endian =
        ToBit(node->IsLittleEndianInput(),
              TruncateJSPrimitiveToUntaggedOp::InputAssumptions::kObject);
    V<Untagged> value = TruncateFloat64ToFloatElement(
        Map<Float64>(node->ValueInput()), node->external_array_type());
    __ StoreDataViewElement(
        Map(node->ObjectInput()), storage,
        __ ChangeInt32ToIntPtr(Map<Word32>(node->IndexInput())), value,
        is_little_endian, node->external_array_type());
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::CheckTypedArrayValid* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    __ DeoptimizeIf(
        __ ArrayBufferNotValid(Map<JSArrayBufferView>(node->ValueInput()),
                               node->access_mode()),
        frame_state, DeoptimizeReason::kArrayBufferWasDetached,
        node->eager_deopt_info()->feedback_to_update());

    return maglev::ProcessResult::kContinue;
  }

  void BuildJump(maglev::BasicBlock* target) {
    Block* destination = Map(target);
    DCHECK_IMPLIES(target->is_loop(), target->predecessor_count() <= 2);
    if (target->is_loop() && generator_analyzer_.HeaderIsBypassed(target)) {
      // Resume jumps enter this loop without going through its header, so
      // we'll create an extra block in Turboshaft that will be the only
      // predecessor.
      auto it = loop_single_edge_predecessors_.find(target);
      if (it != loop_single_edge_predecessors_.end()) {
        destination = it->second;
      } else {
        Block* loop_only_pred = __ NewBlock();
        loop_single_edge_predecessors_[target] = loop_only_pred;
        destination = loop_only_pred;
      }
    }
    __ Goto(destination);
  }

  maglev::ProcessResult Process(maglev::Jump* node,
                                const maglev::ProcessingState& state) {
    maglev::BasicBlock* target = node->target();
    if (target->has_phi()) {
      const maglev::BasicBlock* pred = state.block();
      int predecessor_id = node->predecessor_id();
      DCHECK(!target->is_exception_handler_block());
      DCHECK_EQ(target->predecessor_at(predecessor_id), pred);
      for (const maglev::Phi* phi : *target->phis()) {
        const maglev::ValueNode* in = phi->input(predecessor_id).node();
        DCHECK_NOT_NULL(in);
        if (maglev::IsConstantNode(in->opcode())) {
          auto [it, inserted] =
              phi_constant_mapping_.try_emplace({pred, in}, V<Any>::Invalid());
          if (inserted) {
            it->second = EmitConstant(in);
          }
        }
      }
    }
    BuildJump(target);
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::CheckpointedJump* node,
                                const maglev::ProcessingState& state) {
    UNREACHABLE();
  }

  maglev::ProcessResult Process(maglev::JumpLoop* node,
                                const maglev::ProcessingState& state) {
    if (header_switch_input_.valid()) {
      __ SetVariable(header_switch_input_, loop_default_generator_value_);
    }
    // Fix loop phis before emitting the backedge Goto so the backedge block
    // stays open for Map() to emit constant backedge inputs directly into it
    // (matching CopyingPhase::AssembleOutputGraphGoto).
    FixLoopPhis(node->target());
    __ Goto(Map(node->target()));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::Int32Compare* node,
                                const maglev::ProcessingState& state) {
    V<Word32> bool_res =
        ConvertCompare<Word32>(node->LeftInput(), node->RightInput(),
                               node->operation(), Sign::kSigned);
    SetMap(node, ConvertWord32ToJSBool(bool_res));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::Uint32Compare* node,
                                const maglev::ProcessingState& state) {
    V<Word32> bool_res =
        ConvertCompare<Word32>(node->LeftInput(), node->RightInput(),
                               node->operation(), Sign::kUnsigned);
    SetMap(node, ConvertWord32ToJSBool(bool_res));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::Float64Compare* node,
                                const maglev::ProcessingState& state) {
    V<Word32> bool_res =
        ConvertCompare<Float64>(node->LeftInput(), node->RightInput(),
                                node->operation(), Sign::kSigned);
    SetMap(node, ConvertWord32ToJSBool(bool_res));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::Float64SameValue* node,
                                const maglev::ProcessingState& state) {
    V<Word32> bool_res =
        __ Float64SameValue(Map(node->LeftInput()), Map(node->RightInput()));
    SetMap(node, ConvertWord32ToJSBool(bool_res));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::BigIntBinaryOperation* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    BigIntBinopOp::Kind kind;
    switch (node->operation()) {
      case ::Operation::kAdd:
        kind = BigIntBinopOp::Kind::kAdd;
        break;
      case ::Operation::kSubtract:
        kind = BigIntBinopOp::Kind::kSub;
        break;
      case ::Operation::kMultiply:
        kind = BigIntBinopOp::Kind::kMul;
        break;
      case ::Operation::kDivide:
        kind = BigIntBinopOp::Kind::kDiv;
        break;
      case ::Operation::kModulus:
        kind = BigIntBinopOp::Kind::kMod;
        break;
      case ::Operation::kBitwiseAnd:
        kind = BigIntBinopOp::Kind::kBitwiseAnd;
        break;
      case ::Operation::kBitwiseOr:
        kind = BigIntBinopOp::Kind::kBitwiseOr;
        break;
      case ::Operation::kBitwiseXor:
        kind = BigIntBinopOp::Kind::kBitwiseXor;
        break;
      case ::Operation::kShiftLeft:
        kind = BigIntBinopOp::Kind::kShiftLeft;
        break;
      case ::Operation::kShiftRight:
        kind = BigIntBinopOp::Kind::kShiftRightArithmetic;
        break;
      default:
        UNREACHABLE();
    }
    SetMap(node,
           __ BigIntBinop(Map<BigInt>(node->LeftInput()),
                          Map<BigInt>(node->RightInput()), frame_state, kind));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::BigIntCompare* node,
                                const maglev::ProcessingState& state) {
    BigIntComparisonOp::Kind kind;
    switch (node->operation()) {
      case ::Operation::kEqual:
        kind = BigIntComparisonOp::Kind::kEqual;
        break;
      case ::Operation::kLessThan:
        kind = BigIntComparisonOp::Kind::kLessThan;
        break;
      case ::Operation::kLessThanOrEqual:
        kind = BigIntComparisonOp::Kind::kLessThanOrEqual;
        break;
      default:
        UNREACHABLE();
    }
    SetMap(node, __ BigIntComparison(Map<BigInt>(node->LeftInput()),
                                     Map<BigInt>(node->RightInput()), kind));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::BigIntNegate* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, __ BigIntNegate(Map<BigInt>(node->ValueInput())));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::TaggedEqual* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, ConvertWord32ToJSBool(__ TaggedEqual(
                     Map(node->LeftInput()), Map(node->RightInput()))));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::TaggedNotEqual* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, ConvertWord32ToJSBool(__ TaggedEqual(Map(node->LeftInput()),
                                                      Map(node->RightInput())),
                                       /*flip*/ true));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::TestUndetectable* node,
                                const maglev::ProcessingState& state) {
    ObjectIsOp::InputAssumptions assumption;
    switch (node->check_type()) {
      case maglev::CheckType::kCheckHeapObject:
        assumption = ObjectIsOp::InputAssumptions::kNone;
        break;
      case maglev::CheckType::kOmitHeapObjectCheck:
        assumption = ObjectIsOp::InputAssumptions::kHeapObject;
        break;
    }
    SetMap(node, ConvertWord32ToJSBool(
                     __ ObjectIs(Map(node->ValueInput()),
                                 ObjectIsOp::Kind::kUndetectable, assumption)));
    return maglev::ProcessResult::kContinue;
  }
  // Evaluates `typeof input === literal`, invoking `callback(early_cond,
  // result)` for early exits and returning the final Word32 condition.
  template <typename Function>
  V<Word32> BuildTestTypeOf(V<Object> input,
                            interpreter::TestTypeOfFlags::LiteralFlag literal,
                            Function&& callback) {
    using LiteralFlag = interpreter::TestTypeOfFlags::LiteralFlag;
    switch (literal) {
      case LiteralFlag::kNumber:
        return __ ObjectIsNumber(input);
      case LiteralFlag::kString:
        return __ ObjectIsString(input);
      case LiteralFlag::kSymbol:
        return __ ObjectIsSymbol(input);
      case LiteralFlag::kBigInt:
        return __ ObjectIsBigInt(input);
      case LiteralFlag::kFunction:
        return __ ObjectIsDetectableCallable(input);
      case LiteralFlag::kBoolean:
        callback(__ RootEqual(input, RootIndex::kTrueValue, isolate_), true);
        return __ RootEqual(input, RootIndex::kFalseValue, isolate_);
      case LiteralFlag::kUndefined:
        callback(__ RootEqual(input, RootIndex::kNullValue, isolate_), false);
        return __ ObjectIsUndetectable(input);
      case LiteralFlag::kObject:
        callback(__ ObjectIsNonCallable(input), true);
        return __ RootEqual(input, RootIndex::kNullValue, isolate_);
      case LiteralFlag::kOther:
        UNREACHABLE();  // Should never be emitted.
    }
  }

  maglev::ProcessResult Process(maglev::TestTypeOf* node,
                                const maglev::ProcessingState& state) {
    Label<Boolean> done(this);
    V<Word32> cond = BuildTestTypeOf(
        Map(node->ValueInput()), node->literal(),
        [&](V<Word32> early_cond, bool result) {
          GOTO_IF(early_cond, done,
                  __ HeapConstant(local_factory_->ToBoolean(result)));
        });
    GOTO(done, ConvertWord32ToJSBool(cond));
    BIND(done, result);
    SetMap(node, result);
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::CheckDetectableCallable* node,
                                const maglev::ProcessingState& state) {
    V<Object> receiver = Map(node->ReceiverInput());
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());

    ObjectIsOp::InputAssumptions assumptions;
    switch (node->check_type()) {
      case maglev::CheckType::kCheckHeapObject:
        assumptions = ObjectIsOp::InputAssumptions::kNone;
        break;
      case maglev::CheckType::kOmitHeapObjectCheck:
        assumptions = ObjectIsOp::InputAssumptions::kHeapObject;
        break;
    }

    __ DeoptimizeIfNot(
        __ ObjectIs(receiver, ObjectIsOp::Kind::kDetectableCallable,
                    assumptions),
        frame_state, DeoptimizeReason::kNotDetectableReceiver,
        node->eager_deopt_info()->feedback_to_update());

    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::CheckJSReceiverOrNullOrUndefined* node,
                                const maglev::ProcessingState& state) {
    V<Object> object = Map(node->ObjectInput());
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());

    ObjectIsOp::InputAssumptions assumptions;
    switch (node->check_type()) {
      case maglev::CheckType::kCheckHeapObject:
        assumptions = ObjectIsOp::InputAssumptions::kNone;
        break;
      case maglev::CheckType::kOmitHeapObjectCheck:
        assumptions = ObjectIsOp::InputAssumptions::kHeapObject;
        break;
    }

    __ DeoptimizeIfNot(
        __ ObjectIs(object, ObjectIsOp::Kind::kReceiverOrNullOrUndefined,
                    assumptions),
        frame_state, DeoptimizeReason::kNotAJavaScriptObjectOrNullOrUndefined,
        node->eager_deopt_info()->feedback_to_update());

    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::BranchIfToBooleanTrue* node,
                                const maglev::ProcessingState& state) {
    TruncateJSPrimitiveToUntaggedOp::InputAssumptions assumption =
        node->check_type() == maglev::CheckType::kCheckHeapObject
            ? TruncateJSPrimitiveToUntaggedOp::InputAssumptions::kObject
            : TruncateJSPrimitiveToUntaggedOp::InputAssumptions::kHeapObject;
    V<Word32> condition = ToBit(node->ConditionInput(), assumption);
    __ Branch(condition, Map(node->if_true()), Map(node->if_false()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::BranchIfInt32Compare* node,
                                const maglev::ProcessingState& state) {
    V<Word32> condition =
        ConvertCompare<Word32>(node->LeftInput(), node->RightInput(),
                               node->operation(), Sign::kSigned);
    __ Branch(condition, Map(node->if_true()), Map(node->if_false()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::BranchIfUint32Compare* node,
                                const maglev::ProcessingState& state) {
    V<Word32> condition =
        ConvertCompare<Word32>(node->LeftInput(), node->RightInput(),
                               node->operation(), Sign::kUnsigned);
    __ Branch(condition, Map(node->if_true()), Map(node->if_false()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::BranchIfFloat64Compare* node,
                                const maglev::ProcessingState& state) {
    V<Word32> condition =
        ConvertCompare<Float64>(node->LeftInput(), node->RightInput(),
                                node->operation(), Sign::kSigned);
    __ Branch(condition, Map(node->if_true()), Map(node->if_false()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::BranchIfInt32ToBooleanTrue* node,
                                const maglev::ProcessingState& state) {
    V<Word32> condition = Map(node->ConditionInput());
    __ Branch(condition, Map(node->if_true()), Map(node->if_false()));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::BranchIfInt32BitwiseAndNonZero* node,
                                const maglev::ProcessingState& state) {
    V<Word32> masked =
        __ Word32BitwiseAnd(Map(node->ValueInput()), node->mask());
    __ Branch(masked, Map(node->if_true()), Map(node->if_false()));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::BranchIfIntPtrToBooleanTrue* node,
                                const maglev::ProcessingState& state) {
    V<Word32> condition = __ WordPtrEqual(Map(node->ConditionInput()), 0);
    __ Branch(condition, Map(node->if_false()), Map(node->if_true()));
    return maglev::ProcessResult::kContinue;
  }

  template <Either<maglev::BranchIfFloat64ToBooleanTrue,
                   maglev::BranchIfHoleyFloat64ToBooleanTrue>
                T>
  maglev::ProcessResult Process(T* node, const maglev::ProcessingState& state) {
    V<Word32> condition = Float64ToBit(Map(node->ConditionInput()));
    __ Branch(condition, Map(node->if_true()), Map(node->if_false()));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::BranchIfFloat64IsHole* node,
                                const maglev::ProcessingState& state) {
    V<Word32> condition = __ Float64IsHole(Map(node->ConditionInput()));
    __ Branch(condition, Map(node->if_true()), Map(node->if_false()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::BranchIfFloat64IsNan* node,
                                const maglev::ProcessingState& state) {
    V<Float64> value = Map(node->ConditionInput());
    V<Word32> is_not_nan = __ Float64Equal(value, value);
    __ Branch(is_not_nan, Map(node->if_false()), Map(node->if_true()));
    return maglev::ProcessResult::kContinue;
  }
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
  maglev::ProcessResult Process(maglev::BranchIfFloat64IsUndefinedOrHole* node,
                                const maglev::ProcessingState& state) {
    V<Float64> input = Map(node->ConditionInput());
    V<Word32> undefined_condition = __ Float64IsUndefined(input);
    __ GotoIf(undefined_condition, Map(node->if_true()));
    V<Word32> hole_condition = __ Float64IsHole(Map(node->ConditionInput()));
    __ Branch(hole_condition, Map(node->if_true()), Map(node->if_false()));
    return maglev::ProcessResult::kContinue;
  }
#endif  // V8_ENABLE_UNDEFINED_DOUBLE
  maglev::ProcessResult Process(maglev::BranchIfReferenceEqual* node,
                                const maglev::ProcessingState& state) {
    V<Word32> condition =
        __ TaggedEqual(Map(node->LeftInput()), Map(node->RightInput()));
    __ Branch(condition, Map(node->if_true()), Map(node->if_false()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::BranchIfTypedArrayBounds* node,
                                const maglev::ProcessingState& state) {
    V<WordPtr> index = ConvertTypedArrayIndexForBoundsCheck(
        node->IndexInput(), node->LengthInput());
    V<WordPtr> length = Map<WordPtr>(node->LengthInput());
    V<Word32> condition = __ UintPtrLessThan(index, length);
    __ Branch(condition, Map(node->if_true()), Map(node->if_false()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::BranchIfRootConstant* node,
                                const maglev::ProcessingState& state) {
    V<Word32> condition = RootEqual(node->ConditionInput(), node->root_index());
    __ Branch(condition, Map(node->if_true()), Map(node->if_false()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::BranchIfUndefinedOrNull* node,
                                const maglev::ProcessingState& state) {
    __ GotoIf(RootEqual(node->ConditionInput(), RootIndex::kUndefinedValue),
              Map(node->if_true()));
    __ Branch(RootEqual(node->ConditionInput(), RootIndex::kNullValue),
              Map(node->if_true()), Map(node->if_false()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::BranchIfUndetectable* node,
                                const maglev::ProcessingState& state) {
    ObjectIsOp::InputAssumptions assumption;
    switch (node->check_type()) {
      case maglev::CheckType::kCheckHeapObject:
        assumption = ObjectIsOp::InputAssumptions::kNone;
        break;
      case maglev::CheckType::kOmitHeapObjectCheck:
        assumption = ObjectIsOp::InputAssumptions::kHeapObject;
        break;
    }
    __ Branch(__ ObjectIs(Map(node->ConditionInput()),
                          ObjectIsOp::Kind::kUndetectable, assumption),
              Map(node->if_true()), Map(node->if_false()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::BranchIfSmi* node,
                                const maglev::ProcessingState& state) {
    __ Branch(__ IsSmi(Map(node->ConditionInput())), Map(node->if_true()),
              Map(node->if_false()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::BranchIfTypeOf* node,
                                const maglev::ProcessingState& state) {
    Block* if_true = Map(node->if_true());
    Block* if_false = Map(node->if_false());
    V<Word32> cond =
        BuildTestTypeOf(Map(node->ConditionInput()), node->literal(),
                        [&](V<Word32> early_cond, bool result) {
                          __ GotoIf(early_cond, result ? if_true : if_false);
                        });
    __ Branch(cond, if_true, if_false);
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::BranchIfJSReceiver* node,
                                const maglev::ProcessingState& state) {
    __ GotoIf(__ IsSmi(Map(node->ConditionInput())), Map(node->if_false()));
    __ Branch(__ JSAnyIsNotPrimitive(Map(node->ConditionInput())),
              Map(node->if_true()), Map(node->if_false()));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::Switch* node,
                                const maglev::ProcessingState& state) {
    if (is_visiting_generator_main_switch_) {
      // This is the main resume-switch for a generator, and some of its target
      // bypass loop headers. We need to re-route the destinations to the
      // bypassed loop headers, where secondary switches will be inserted.

      compiler::turboshaft::SwitchOp::Case* cases =
          __ output_graph()
              .graph_zone()
              ->AllocateArray<compiler::turboshaft::SwitchOp::Case>(
                  node->size());

      DCHECK_EQ(0, node->value_base());

      for (int i = 0; i < node->size(); i++) {
        maglev::BasicBlock* target = node->targets()[i].block_ptr();
        if (generator_analyzer_.JumpBypassesHeader(target)) {
          Block* new_dst = __ NewBlock();

          const maglev::BasicBlock* innermost_bypassed_header =
              generator_analyzer_.GetInnermostBypassedHeader(target);

          pre_loop_generator_blocks_[innermost_bypassed_header].push_back(
              {new_dst, Map(target), i});

          // {innermost_bypassed_header} is only the innermost bypassed header.
          // We also need to record bypasses of outer headers. In the end, we
          // want this main Switch to go to before the outermost header, which
          // will dispatch to the next inner loop, and so on until the innermost
          // loop header and then to the initial destination.
          for (const maglev::BasicBlock* bypassed_header =
                   generator_analyzer_.GetLoopHeader(innermost_bypassed_header);
               bypassed_header != nullptr;
               bypassed_header =
                   generator_analyzer_.GetLoopHeader(bypassed_header)) {
            Block* prev_loop_dst = __ NewBlock();
            pre_loop_generator_blocks_[bypassed_header].push_back(
                {prev_loop_dst, new_dst, i});
            new_dst = prev_loop_dst;
          }

          cases[i] = {i, new_dst, BranchHint::kNone};

        } else {
          cases[i] = {i, Map(target), BranchHint::kNone};
        }
      }

      Block* default_block = __ NewBlock();
      __ Switch(Map(node->ValueInput()), base::VectorOf(cases, node->size()),
                default_block);
      __ Bind(default_block);
      __ Unreachable();

      return maglev::ProcessResult::kContinue;
    }

    compiler::turboshaft::SwitchOp::Case* cases =
        __ output_graph()
            .graph_zone()
            ->AllocateArray<compiler::turboshaft::SwitchOp::Case>(node->size());
    int case_value_base = node->value_base();
    for (int i = 0; i < node->size(); i++) {
      cases[i] = {i + case_value_base, Map(node->targets()[i].block_ptr()),
                  BranchHint::kNone};
    }
    Block* default_block;
    bool emit_default_block = false;
    if (node->has_fallthrough()) {
      default_block = Map(state.next_block());
    } else {
      default_block = __ NewBlock();
      emit_default_block = true;
    }
    __ Switch(Map(node->ValueInput()), base::VectorOf(cases, node->size()),
              default_block);
    if (emit_default_block) {
      __ Bind(default_block);
      __ Unreachable();
    }
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::CheckedSmiUntag* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    SetMap(node,
           __ CheckedSmiUntag(Map(node->ValueInput()), frame_state,
                              node->eager_deopt_info()->feedback_to_update()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::UnsafeSmiUntag* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, __ UntagSmi(Map(node->ValueInput())));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::CheckedSmiTagInt32* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    SetMap(node, __ ConvertInt32ToSmiOrDeopt(
                     Map(node->ValueInput()), frame_state,
                     node->eager_deopt_info()->feedback_to_update()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::CheckedSmiTagUint32* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    SetMap(node, __ ConvertUint32ToSmiOrDeopt(
                     Map(node->ValueInput()), frame_state,
                     node->eager_deopt_info()->feedback_to_update()));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::CheckedSmiTagIntPtr* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    SetMap(node, __ ConvertIntPtrToSmiOrDeopt(
                     Map(node->ValueInput()), frame_state,
                     node->eager_deopt_info()->feedback_to_update()));
    return maglev::ProcessResult::kContinue;
  }

  template <
      Either<maglev::CheckedSmiTagFloat64, maglev::CheckedSmiTagHoleyFloat64> T>
  maglev::ProcessResult Process(T* node, const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    V<Word32> as_int32 = __ ChangeFloat64ToInt32OrDeopt(
        Map(node->ValueInput()), frame_state,
        CheckForMinusZeroMode::kCheckForMinusZero,
        node->eager_deopt_info()->feedback_to_update());
    SetMap(node, __ ConvertInt32ToSmiOrDeopt(
                     as_int32, frame_state,
                     node->eager_deopt_info()->feedback_to_update()));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::UnsafeSmiTagInt32* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, __ TagSmi(Map(node->ValueInput())));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::UnsafeSmiTagFloat64* node,
                                const maglev::ProcessingState& state) {
    V<Float64> value = Map<Float64>(node->ValueInput());
#ifdef DEBUG
    if (v8_flags.debug_code) {
      AssertFloat64IsSmi(value);
    }
#endif
    V<Word32> result_int32 = __ JSTruncateFloat64ToWord32(value);
    SetMap(node, __ TagSmi(result_int32));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::UnsafeSmiTagHoleyFloat64* node,
                                const maglev::ProcessingState& state) {
    V<Float64> value = Map<Float64>(node->ValueInput());
#ifdef DEBUG
    if (v8_flags.debug_code) {
      AssertHoleyFloat64IsSmi(value);
    }
#endif
    V<Word32> result_int32 = __ JSTruncateFloat64ToWord32(value);
    SetMap(node, __ TagSmi(result_int32));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::UnsafeSmiTagUint32* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, __ TagSmi(Map(node->ValueInput())));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::UnsafeSmiTagIntPtr* node,
                                const maglev::ProcessingState& state) {
    // TODO(388844115): Rename the IntPtr in Maglev to make it clear it's
    // non-negative.
    SetMap(node,
           __ TagSmi(__ TruncateWordPtrToWord32(Map(node->ValueInput()))));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::Int32Add* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, __ Word32Add(Map(node->LeftInput()), Map(node->RightInput())));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::Int32Subtract* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, __ Word32Sub(Map(node->LeftInput()), Map(node->RightInput())));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::Int32Multiply* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, __ Word32Mul(Map(node->LeftInput()), Map(node->RightInput())));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::Int32Divide* node,
                                const maglev::ProcessingState& state) {
    // TODO(victorgomes): Since ARM and X64 treat this differently, maybe
    // Turbolev should lowered this div much later.
    V<Word32> lhs = Map(node->LeftInput());
    V<Word32> rhs = Map(node->RightInput());
    ScopedVar<Word32, AssemblerT> result(this);
    IF (UNLIKELY(__ Word32Equal(rhs, 0))) {
      // Truncated value of anything divided by 0 is 0.
      result = 0;
    } ELSE IF (UNLIKELY(__ Word32Equal(rhs, -1))) {
      // Return -left if right = -1.
      // This avoids a hardware exception if left = INT32_MIN.
      // Int32Divide returns a truncated value and according to
      // ecma262#sec-toint32, the truncated value of INT32_MIN
      // is INT32_MIN.
      result = __ Word32Sub(0, lhs);
    } ELSE {
      result = __ Int32Div(lhs, rhs);
    }
    SetMap(node, result);
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::Int32Modulus* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, __ Word32SignedModTruncating(Map(node->LeftInput()),
                                              Map(node->RightInput())));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::Int32MultiplyOverflownBits* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, __ Int32MulOverflownBits(Map(node->LeftInput()),
                                          Map(node->RightInput())));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::Int32Min* node,
                                const maglev::ProcessingState& state) {
    V<Word32> lhs = Map(node->LeftInput());
    V<Word32> rhs = Map(node->RightInput());
    SetMap(node, __ Word32Select(__ Int32LessThan(rhs, lhs), rhs, lhs));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::Int32Max* node,
                                const maglev::ProcessingState& state) {
    V<Word32> lhs = Map(node->LeftInput());
    V<Word32> rhs = Map(node->RightInput());
    SetMap(node, __ Word32Select(__ Int32LessThan(lhs, rhs), rhs, lhs));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::Float64SpeculateSafeAdd* node,
                                const maglev::ProcessingState& state) {
    // Just lower it as Float64Add.
    SetMap(node,
           __ Float64Add(Map(node->LeftInput()), Map(node->RightInput())));
    return maglev::ProcessResult::kContinue;
  }
#define PROCESS_BINOP_WITH_OVERFLOW(MaglevName, TurboshaftName,                \
                                    minus_zero_mode)                           \
  maglev::ProcessResult Process(maglev::Int32##MaglevName##WithOverflow* node, \
                                const maglev::ProcessingState& state) {        \
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());        \
    SetMap(node,                                                               \
           __ Word32##TurboshaftName##DeoptOnOverflow(                         \
               Map(node->LeftInput()), Map(node->RightInput()), frame_state,   \
               node->eager_deopt_info()->feedback_to_update(),                 \
               CheckForMinusZeroMode::k##minus_zero_mode));                    \
    return maglev::ProcessResult::kContinue;                                   \
  }
  PROCESS_BINOP_WITH_OVERFLOW(Add, SignedAdd, DontCheckForMinusZero)
  PROCESS_BINOP_WITH_OVERFLOW(Subtract, SignedSub, DontCheckForMinusZero)
  PROCESS_BINOP_WITH_OVERFLOW(Multiply, SignedMul, CheckForMinusZero)
  PROCESS_BINOP_WITH_OVERFLOW(Divide, SignedDiv, CheckForMinusZero)
  PROCESS_BINOP_WITH_OVERFLOW(Modulus, SignedMod, CheckForMinusZero)
#undef PROCESS_BINOP_WITH_OVERFLOW
  maglev::ProcessResult Process(maglev::Int32Increment* node,
                                const maglev::ProcessingState& state) {
    // Turboshaft doesn't have a dedicated Increment operation; we use a regular
    // addition instead.
    SetMap(node, __ Word32Add(Map(node->ValueInput()), 1));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::Int32Decrement* node,
                                const maglev::ProcessingState& state) {
    // Turboshaft doesn't have a dedicated Decrement operation; we use a regular
    // addition instead.
    SetMap(node, __ Word32Sub(Map(node->ValueInput()), 1));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::Int32IncrementWithOverflow* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    // Turboshaft doesn't have a dedicated Increment operation; we use a regular
    // addition instead.
    SetMap(node, __ Word32SignedAddDeoptOnOverflow(
                     Map(node->ValueInput()), 1, frame_state,
                     node->eager_deopt_info()->feedback_to_update()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::Int32DecrementWithOverflow* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    // Turboshaft doesn't have a dedicated Decrement operation; we use a regular
    // addition instead.
    SetMap(node, __ Word32SignedSubDeoptOnOverflow(
                     Map(node->ValueInput()), 1, frame_state,
                     node->eager_deopt_info()->feedback_to_update()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::Int32NegateWithOverflow* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    // Turboshaft doesn't have an Int32NegateWithOverflow operation, but
    // Turbofan emits multiplications by -1 for this, so using this as well
    // here.
    SetMap(node, __ Word32SignedMulDeoptOnOverflow(
                     Map(node->ValueInput()), -1, frame_state,
                     node->eager_deopt_info()->feedback_to_update(),
                     CheckForMinusZeroMode::kCheckForMinusZero));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::Int32CountLeadingZeros* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, __ Word32CountLeadingZeros(Map(node->ValueInput())));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::TaggedCountLeadingZeros* node,
                                const maglev::ProcessingState& state) {
    ScopedVar<Word32, AssemblerT> result(this);
    V<Object> value = Map(node->ValueInput());
    IF (__ IsSmi(value)) {
      result = __ Word32CountLeadingZeros(__ UntagSmi(V<Smi>::Cast(value)));
    } ELSE {
#ifdef DEBUG
      Label<> abort(this);
      Label<> heap_number(this);

      V<i::Map> map = __ LoadMapField(value);
      V<Word32> is_heap_number = __ TaggedEqual(
          map, __ HeapConstant(local_factory_->heap_number_map()));
      GOTO_IF_NOT(is_heap_number, abort);
      GOTO(heap_number);

      BIND(abort);
      __ RuntimeAbort(AbortReason::kUnexpectedValue);

      BIND(heap_number);
#endif
      result = __ Word32CountLeadingZeros(__ JSTruncateFloat64ToWord32(
          __ LoadHeapNumberValue(V<HeapNumber>::Cast(value))));
    }
    SetMap(node, result);
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::Float64CountLeadingZeros* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, __ Word32CountLeadingZeros(
                     __ JSTruncateFloat64ToWord32(Map(node->ValueInput()))));
    return maglev::ProcessResult::kContinue;
  }

#define PROCESS_FLOAT64_BINOP(MaglevName, TurboshaftName)               \
  maglev::ProcessResult Process(maglev::Float64##MaglevName* node,      \
                                const maglev::ProcessingState& state) { \
    SetMap(node, __ Float64##TurboshaftName(Map(node->LeftInput()),     \
                                            Map(node->RightInput())));  \
    return maglev::ProcessResult::kContinue;                            \
  }
  PROCESS_FLOAT64_BINOP(Add, Add)
  PROCESS_FLOAT64_BINOP(Subtract, Sub)
  PROCESS_FLOAT64_BINOP(Multiply, Mul)
  PROCESS_FLOAT64_BINOP(Divide, Div)
  PROCESS_FLOAT64_BINOP(Modulus, Mod)
  PROCESS_FLOAT64_BINOP(Exponentiate, Power)
#undef PROCESS_FLOAT64_BINOP

  maglev::ProcessResult Process(maglev::Float64Min* node,
                                const maglev::ProcessingState& state) {
    SetMap(node,
           __ Float64Min(Map(node->LeftInput()), Map(node->RightInput())));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::Float64Max* node,
                                const maglev::ProcessingState& state) {
    SetMap(node,
           __ Float64Max(Map(node->LeftInput()), Map(node->RightInput())));
    return maglev::ProcessResult::kContinue;
  }

#define PROCESS_INT32_BITWISE_BINOP(Name)                               \
  maglev::ProcessResult Process(maglev::Int32Bitwise##Name* node,       \
                                const maglev::ProcessingState& state) { \
    SetMap(node, __ Word32Bitwise##Name(Map(node->LeftInput()),         \
                                        Map(node->RightInput())));      \
    return maglev::ProcessResult::kContinue;                            \
  }
  PROCESS_INT32_BITWISE_BINOP(And)
  PROCESS_INT32_BITWISE_BINOP(Or)
  PROCESS_INT32_BITWISE_BINOP(Xor)
#undef PROCESS_INT32_BITWISE_BINOP

#define PROCESS_INT32_SHIFT(MaglevName, TurboshaftName)                        \
  maglev::ProcessResult Process(maglev::Int32##MaglevName* node,               \
                                const maglev::ProcessingState& state) {        \
    V<Word32> right = Map(node->RightInput());                                 \
    if (!SupportedOperations::word32_shift_is_safe()) {                        \
      /* JavaScript spec says that the right-hand side of a shift should be    \
       * taken modulo 32. Some architectures do this automatically, some       \
       * don't. For those that don't, which do this modulo 32 with a `& 0x1f`. \
       */                                                                      \
      right = __ Word32BitwiseAnd(right, 0x1f);                                \
    }                                                                          \
    SetMap(node, __ Word32##TurboshaftName(Map(node->LeftInput()), right));    \
    return maglev::ProcessResult::kContinue;                                   \
  }
  PROCESS_INT32_SHIFT(ShiftLeft, ShiftLeft)
  PROCESS_INT32_SHIFT(ShiftRight, ShiftRightArithmetic)
#undef PROCESS_INT32_SHIFT

  maglev::ProcessResult Process(maglev::Int32ShiftRightLogical* node,
                                const maglev::ProcessingState& state) {
    V<Word32> right = Map(node->RightInput());
    if (!SupportedOperations::word32_shift_is_safe()) {
      // JavaScript spec says that the right-hand side of a shift should be
      // taken modulo 32. Some architectures do this automatically, some
      // don't. For those that don't, which do this modulo 32 with a `& 0x1f`.
      right = __ Word32BitwiseAnd(right, 0x1f);
    }
    V<Word32> ts_op = __ Word32ShiftRightLogical(Map(node->LeftInput()), right);
    SetMap(node, ts_op);
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::Int32BitwiseNot* node,
                                const maglev::ProcessingState& state) {
    // Turboshaft doesn't have a bitwise Not operator; we instead use "^ -1".
    SetMap(node, __ Word32BitwiseXor(Map(node->ValueInput()), -1));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::Int32AbsWithOverflow* node,
                                const maglev::ProcessingState& state) {
    V<Word32> input = Map(node->ValueInput());
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    ScopedVar<Word32, AssemblerT> result(this, input);

    IF (__ Int32LessThan(input, 0)) {
      V<Tuple<Word32, Word32>> result_with_ovf =
          __ Int32MulCheckOverflow(input, -1);
      __ DeoptimizeIf(__ Projection<1>(result_with_ovf), frame_state,
                      DeoptimizeReason::kOverflow,
                      node->eager_deopt_info()->feedback_to_update());
      result = __ Projection<0>(result_with_ovf);
    }

    SetMap(node, result);
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::Float64Negate* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, __ Float64Negate(Map(node->ValueInput())));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::Float64Abs* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, __ Float64Abs(Map(node->ValueInput())));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::Float64Round* node,
                                const maglev::ProcessingState& state) {
    if (node->kind() == maglev::Float64Round::Kind::kFloor) {
      SetMap(node, __ Float64RoundDown(Map(node->ValueInput())));
    } else if (node->kind() == maglev::Float64Round::Kind::kCeil) {
      SetMap(node, __ Float64RoundUp(Map(node->ValueInput())));
    } else if (node->kind() == maglev::Float64Round::Kind::kTrunc) {
      SetMap(node, __ Float64RoundToZero(Map(node->ValueInput())));
    } else {
      DCHECK_EQ(node->kind(), maglev::Float64Round::Kind::kNearest);
      // Nearest rounds to +infinity on ties.
      V<Float64> input = Map(node->ValueInput());
      if (SupportedOperations::float64_round_ties_even()) {
        // Round to nearest (ties to even), and adjust by +1.0 if we rounded
        // down by exactly 0.5 (i.e. exact 2k + 0.5 ties). Use a conditional
        // move (e.g. fcsel on arm64) when supported; otherwise use an unlikely
        // branch so the fixup is deferred out-of-line and never mispredicted
        // for non-tie inputs.
        V<Float64> rounded = __ Float64RoundTiesEven(input);
        V<Word32> is_tie_down =
            __ Float64Equal(__ Float64Sub(input, rounded), 0.5);
        if (SupportedOperations::float64_cmove()) {
          SetMap(node, __ Float64CMove(is_tie_down, __ Float64Add(rounded, 1.0),
                                       rounded));
        } else {
          ScopedVar<Float64, AssemblerT> result(this, rounded);
          IF (UNLIKELY(is_tie_down)) {
            result = __ Float64Add(rounded, 1.0);
          }
          SetMap(node, result);
        }
      } else {
        // Emulate by rounding up and adjusting if the difference exceeds 0.5.
        V<Float64> ceil = __ Float64RoundUp(input);
        V<Word32> cond =
            __ Float64LessThanOrEqual(__ Float64Sub(ceil, 0.5), input);
        SetMap(node, __ Float64Select(cond, ceil, __ Float64Sub(ceil, 1.0)));
      }
    }
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::Float64RoundToFloat32* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, __ ChangeFloat32ToFloat64(
                     __ TruncateFloat64ToFloat32(Map(node->ValueInput()))));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::Float64Ieee754Unary* node,
                                const maglev::ProcessingState& state) {
    FloatUnaryOp::Kind kind;
    switch (node->ieee_function()) {
#define IEEE_UNARY_CASE(MathName, ExpName, EnumName)              \
  case maglev::Float64Ieee754Unary::Ieee754Function::k##EnumName: \
    kind = FloatUnaryOp::Kind::k##EnumName;                       \
    break;
      IEEE_754_UNARY_LIST(IEEE_UNARY_CASE)
#undef IEEE_UNARY_CASE
    }
    SetMap(node, __ Float64Unary(Map(node->ValueInput()), kind));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::Float64Ieee754Binary* node,
                                const maglev::ProcessingState& state) {
    FloatBinopOp::Kind kind;
    switch (node->ieee_function()) {
#define IEEE_BINARY_CASE(MathName, ExpName, EnumName)              \
  case maglev::Float64Ieee754Binary::Ieee754Function::k##EnumName: \
    kind = FloatBinopOp::Kind::k##EnumName;                        \
    break;
      IEEE_754_BINARY_LIST(IEEE_BINARY_CASE)
#undef IEEE_BINARY_CASE
    }
    SetMap(node, __ Float64Binary(Map(node->LeftInput()),
                                  Map(node->RightInput()), kind));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::Float64Sqrt* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, __ Float64Sqrt(Map(node->ValueInput())));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::CheckedSmiIncrement* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    V<Smi> result;
    if constexpr (SmiValuesAre31Bits()) {
      result = __ BitcastWord32ToSmi(__ Word32SignedAddDeoptOnOverflow(
          __ BitcastSmiToWord32(Map(node->ValueInput())), Smi::FromInt(1).ptr(),
          frame_state, node->eager_deopt_info()->feedback_to_update()));
    } else {
      // Remember that 32-bit Smis are stored in the upper 32 bits of 64-bit
      // qwords. We thus perform a 64-bit addition rather than a 32-bit one,
      // despite Smis being only 32 bits.
      result = __ BitcastWordPtrToSmi(__ WordPtrSignedAddDeoptOnOverflow(
          __ BitcastSmiToWordPtr(Map(node->ValueInput())),
          Smi::FromInt(1).ptr(), frame_state,
          node->eager_deopt_info()->feedback_to_update()));
    }
    SetMap(node, result);
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::CheckedSmiDecrement* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    V<Smi> result;
    if constexpr (SmiValuesAre31Bits()) {
      result = __ BitcastWord32ToSmi(__ Word32SignedSubDeoptOnOverflow(
          __ BitcastSmiToWord32(Map(node->ValueInput())), Smi::FromInt(1).ptr(),
          frame_state, node->eager_deopt_info()->feedback_to_update()));
    } else {
      result = __ BitcastWordPtrToSmi(__ WordPtrSignedSubDeoptOnOverflow(
          __ BitcastSmiToWordPtr(Map(node->ValueInput())),
          Smi::FromInt(1).ptr(), frame_state,
          node->eager_deopt_info()->feedback_to_update()));
    }
    SetMap(node, result);
    return maglev::ProcessResult::kContinue;
  }

// Note that Maglev collects feedback in the generic binops and unops, so that
// Turbofan has chance to get better feedback. However, once we reach Turbofan,
// we stop collecting feedback, since we've tried multiple times to keep
// collecting feedback in Turbofan, but it never seemed worth it. The latest
// occurence of this was ended by this CL: https://crrev.com/c/4110858.
#define PROCESS_GENERIC_BINOP(Name)                                          \
  maglev::ProcessResult Process(maglev::Generic##Name* node,                 \
                                const maglev::ProcessingState& state) {      \
    ThrowingScope throwing_scope(this, node);                                \
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());       \
    SetMap(node,                                                             \
           __ Generic##Name(Map(node->LeftInput()), Map(node->RightInput()), \
                            frame_state, native_context(),                   \
                            ShouldLazyDeoptOnThrow(node)));                  \
    return maglev::ProcessResult::kContinue;                                 \
  }
  GENERIC_BINOP_LIST(PROCESS_GENERIC_BINOP)
#undef PROCESS_GENERIC_BINOP

#define PROCESS_GENERIC_UNOP(Name)                                            \
  maglev::ProcessResult Process(maglev::Generic##Name* node,                  \
                                const maglev::ProcessingState& state) {       \
    ThrowingScope throwing_scope(this, node);                                 \
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());        \
    SetMap(node,                                                              \
           __ Generic##Name(Map(node->ValueInput()), frame_state,             \
                            native_context(), ShouldLazyDeoptOnThrow(node))); \
    return maglev::ProcessResult::kContinue;                                  \
  }
  GENERIC_UNOP_LIST(PROCESS_GENERIC_UNOP)
#undef PROCESS_GENERIC_UNOP

  maglev::ProcessResult Process(maglev::ToNumberOrNumeric* node,
                                const maglev::ProcessingState& state) {
    ThrowingScope throwing_scope(this, node);
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());
    SetMap(node, __ ToNumberOrNumeric(Map(node->ValueInput()), frame_state,
                                      native_context(), node->mode(),
                                      ShouldLazyDeoptOnThrow(node)));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::LogicalNot* node,
                                const maglev::ProcessingState& state) {
    V<Word32> condition = __ TaggedEqual(
        Map(node->ValueInput()), __ HeapConstant(local_factory_->true_value()));
    SetMap(node, ConvertWord32ToJSBool(condition, /*flip*/ true));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::ToBooleanLogicalNot* node,
                                const maglev::ProcessingState& state) {
    TruncateJSPrimitiveToUntaggedOp::InputAssumptions assumption =
        node->check_type() == maglev::CheckType::kCheckHeapObject
            ? TruncateJSPrimitiveToUntaggedOp::InputAssumptions::kObject
            : TruncateJSPrimitiveToUntaggedOp::InputAssumptions::kHeapObject;
    V<Word32> condition = ToBit(node->ValueInput(), assumption);
    SetMap(node, ConvertWord32ToJSBool(condition, /*flip*/ true));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::ToBoolean* node,
                                const maglev::ProcessingState& state) {
    TruncateJSPrimitiveToUntaggedOp::InputAssumptions input_assumptions;
    switch (node->check_type()) {
      case maglev::CheckType::kCheckHeapObject:
        input_assumptions =
            TruncateJSPrimitiveToUntaggedOp::InputAssumptions::kObject;
        break;
      case maglev::CheckType::kOmitHeapObjectCheck:
        input_assumptions =
            TruncateJSPrimitiveToUntaggedOp::InputAssumptions::kHeapObject;
        break;
    }
    SetMap(node,
           ConvertWord32ToJSBool(ToBit(node->ValueInput(), input_assumptions)));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::Int32ToBoolean* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, ConvertWord32ToJSBool(Map(node->ValueInput()), node->flip()));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::IntPtrToBoolean* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, ConvertWordPtrToJSBool(Map(node->ValueInput()), node->flip()));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::Float64IsNan* node,
                                const maglev::ProcessingState& state) {
    V<Float64> value = Map(node->ValueInput());
    V<Word32> is_not_nan = __ Float64Equal(value, value);
    SetMap(node, ConvertWord32ToJSBool(is_not_nan, /*flip=*/!node->flip()));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::Float64ToBoolean* node,
                                const maglev::ProcessingState& state) {
    V<Word32> condition = Float64ToBit(Map(node->ValueInput()));
    SetMap(node, ConvertWord32ToJSBool(condition, node->flip()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::Int32ToNumber* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, __ ConvertInt32ToNumber(Map(node->ValueInput())));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::Int32ToHeapNumber* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, __ ConvertInt32ToHeapNumber(Map(node->ValueInput())));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::Uint32ToNumber* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, __ ConvertUint32ToNumber(Map(node->ValueInput())));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::IntPtrToNumber* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, __ ConvertIntPtrToNumber(Map(node->ValueInput())));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::Float64ToTagged* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, Float64ToTagged(Map(node->ValueInput())));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::Float64ToHeapNumber* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, Float64ToHeapNumber(Map(node->ValueInput())));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::HoleyFloat64ToTagged* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, HoleyFloat64ToTagged(Map(node->ValueInput())));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(
      maglev::HoleyFloat64ToHeapNumberOrUndefined* node,
      const maglev::ProcessingState& state) {
    SetMap(node, HoleyFloat64ToHeapNumberOrUndefined(Map(node->ValueInput())));
    return maglev::ProcessResult::kContinue;
  }

#ifdef V8_ENABLE_UNDEFINED_DOUBLE
  maglev::ProcessResult Process(maglev::HoleyFloat64IsUndefinedOrHole* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, ConvertWord32ToJSBool(
                     __ Float64IsUndefinedOrHole(Map(node->ValueInput()))));
    return maglev::ProcessResult::kContinue;
  }
#else
  maglev::ProcessResult Process(maglev::HoleyFloat64IsHole* node,
                                const maglev::ProcessingState& state) {
    SetMap(node,
           ConvertWord32ToJSBool(__ Float64IsHole(Map(node->ValueInput()))));
    return maglev::ProcessResult::kContinue;
  }
#endif  // V8_ENABLE_UNDEFINED_DOUBLE

  maglev::ProcessResult Process(maglev::CheckedNumberToFloat64* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    ConvertJSPrimitiveToUntaggedOrDeoptOp::JSPrimitiveKind kind =
        ConvertJSPrimitiveToUntaggedOrDeoptOp::JSPrimitiveKind::kNumber;
    SetMap(node,
           __ ConvertJSPrimitiveToUntaggedOrDeopt(
               Map(node->ValueInput()), frame_state, kind,
               ConvertJSPrimitiveToUntaggedOrDeoptOp::UntaggedKind::kFloat64,
               CheckForMinusZeroMode::kCheckForMinusZero,
               node->eager_deopt_info()->feedback_to_update()));
    return maglev::ProcessResult::kContinue;
  }
  // The narrowest kind that still admits everything the conversion is allowed
  // to assume about its input.
  static ConvertJSPrimitiveToUntaggedOrDeoptOp::JSPrimitiveKind
  JSPrimitiveKindFor(maglev::NodeType assumed_input_type) {
    if (maglev::NodeTypeIs(assumed_input_type, maglev::NodeType::kNumber)) {
      return ConvertJSPrimitiveToUntaggedOrDeoptOp::JSPrimitiveKind::kNumber;
    }
    if (maglev::NodeTypeIs(assumed_input_type,
                           maglev::NodeType::kNumberOrBoolean)) {
      return ConvertJSPrimitiveToUntaggedOrDeoptOp::JSPrimitiveKind::
          kNumberOrBoolean;
    }
    if (maglev::NodeTypeIs(assumed_input_type,
                           maglev::NodeType::kNumberOrUndefined)) {
      return ConvertJSPrimitiveToUntaggedOrDeoptOp::JSPrimitiveKind::
          kNumberOrUndefined;
    }
    DCHECK(maglev::NodeTypeIs(assumed_input_type,
                              maglev::NodeType::kNumberOrOddball));
    return ConvertJSPrimitiveToUntaggedOrDeoptOp::JSPrimitiveKind::
        kNumberOrOddball;
  }

  maglev::ProcessResult Process(maglev::CheckedNumberOrOddballToFloat64* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    ConvertJSPrimitiveToUntaggedOrDeoptOp::JSPrimitiveKind kind =
        JSPrimitiveKindFor(node->assumed_input_type());
    SetMap(node,
           __ ConvertJSPrimitiveToUntaggedOrDeopt(
               Map(node->ValueInput()), frame_state, kind,
               ConvertJSPrimitiveToUntaggedOrDeoptOp::UntaggedKind::kFloat64,
               CheckForMinusZeroMode::kCheckForMinusZero,
               node->eager_deopt_info()->feedback_to_update()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(
      maglev::CheckedNumberOrOddballToHoleyFloat64* node,
      const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    ConvertJSPrimitiveToUntaggedOrDeoptOp::JSPrimitiveKind kind =
        JSPrimitiveKindFor(node->assumed_input_type());
    SetMap(
        node,
        __ ConvertJSPrimitiveToUntaggedOrDeopt(
            Map(node->ValueInput()), frame_state, kind,
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
            ConvertJSPrimitiveToUntaggedOrDeoptOp::UntaggedKind::kHoleyFloat64,
#else
            ConvertJSPrimitiveToUntaggedOrDeoptOp::UntaggedKind::kFloat64,
#endif  // V8_ENABLE_UNDEFINED_DOUBLE
            CheckForMinusZeroMode::kCheckForMinusZero,
            node->eager_deopt_info()->feedback_to_update()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::UnsafeNumberToFloat64* node,
                                const maglev::ProcessingState& state) {
    // `node->assumed_input_type()` doesn't matter here, since for both
    // HeapNumbers and Oddballs, the Float64 value is at the same index (and
    // this node never deopts, regardless of its input).
    SetMap(node, __ ConvertJSPrimitiveToUntagged(
                     Map(node->ValueInput()),
                     ConvertJSPrimitiveToUntaggedOp::UntaggedKind::kFloat64,
                     ConvertJSPrimitiveToUntaggedOp::InputAssumptions::
                         kNumberOrOddball));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::UnsafeNumberOrOddballToFloat64* node,
                                const maglev::ProcessingState& state) {
    // `node->assumed_input_type()` doesn't matter here, since for both
    // HeapNumbers and Oddballs, the Float64 value is at the same index (and
    // this node never deopts, regardless of its input).
    SetMap(node, __ ConvertJSPrimitiveToUntagged(
                     Map(node->ValueInput()),
                     ConvertJSPrimitiveToUntaggedOp::UntaggedKind::kFloat64,
                     ConvertJSPrimitiveToUntaggedOp::InputAssumptions::
                         kNumberOrOddball));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(
      maglev::UnsafeNumberOrOddballToHoleyFloat64* node,
      const maglev::ProcessingState& state) {
    // `node->assumed_input_type()` doesn't matter here, since for both
    // HeapNumbers and Oddballs, the Float64 value is at the same index (and
    // this node never deopts, regardless of its input).
    SetMap(node,
           __ ConvertJSPrimitiveToUntagged(
               Map(node->ValueInput()),
               ConvertJSPrimitiveToUntaggedOp::UntaggedKind::kHoleyFloat64,
               ConvertJSPrimitiveToUntaggedOp::InputAssumptions::
                   kNumberOrOddball));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::BitcastUint32ToInt32* node,
                                const maglev::ProcessingState& state) {
    // This doesn't matter in Turboshaft: both Uint32 and Int32 are Word32.
    SetMap(node, Map(node->ValueInput()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::BitcastInt32ToUint32* node,
                                const maglev::ProcessingState& state) {
    // This doesn't matter in Turboshaft: both Int32 and Uint32 are Word32.
    SetMap(node, Map(node->ValueInput()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::CheckedInt32ToUint32* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    __ DeoptimizeIf(__ Int32LessThan(Map(node->ValueInput()), 0), frame_state,
                    DeoptimizeReason::kNotUint32,
                    node->eager_deopt_info()->feedback_to_update());
    SetMap(node, Map(node->ValueInput()));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::CheckedUint32ToInt32* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    __ DeoptimizeIf(__ Int32LessThan(Map(node->ValueInput()), 0), frame_state,
                    DeoptimizeReason::kNotInt32,
                    node->eager_deopt_info()->feedback_to_update());
    SetMap(node, Map(node->ValueInput()));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::CheckedIntPtrToInt32* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    // TODO(388844115): Rename the IntPtr in Maglev to make it clear it's
    // non-negative.
    __ DeoptimizeIfNot(
        __ UintPtrLessThanOrEqual(Map(node->ValueInput()),
                                  std::numeric_limits<int32_t>::max()),
        frame_state, DeoptimizeReason::kNotInt32,
        node->eager_deopt_info()->feedback_to_update());
    SetMap(node, __ TruncateWordPtrToWord32(Map(node->ValueInput())));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::CheckedIntPtrToUint32* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    // TODO(388844115): Rename the IntPtr in Maglev to make it clear it's
    // non-negative.
    __ DeoptimizeIfNot(
        __ UintPtrLessThanOrEqual(Map(node->ValueInput()),
                                  std::numeric_limits<uint32_t>::max()),
        frame_state, DeoptimizeReason::kNotUint32,
        node->eager_deopt_info()->feedback_to_update());
    SetMap(node, __ TruncateWordPtrToWord32(Map(node->ValueInput())));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::UnsafeInt32ToUint32* node,
                                const maglev::ProcessingState& state) {
    V<Word32> value = Map<Word32>(node->ValueInput());
#ifdef DEBUG
    if (v8_flags.debug_code) {
      __ Assert(__ Int32LessThanOrEqual(0, value));
    }
#endif
    SetMap(node, value);
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::UnsafeUint32ToInt32* node,
                                const maglev::ProcessingState& state) {
    V<Word32> value = Map<Word32>(node->ValueInput());
#ifdef DEBUG
    if (v8_flags.debug_code) {
      __ Assert(__ Int32LessThanOrEqual(0, value));
    }
#endif
    SetMap(node, value);
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::CheckedObjectToIndex* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    const FeedbackSource& feedback =
        node->eager_deopt_info()->feedback_to_update();
    OpIndex result = __ ConvertJSPrimitiveToUntaggedOrDeopt(
        Map(node->ValueInput()), frame_state,
        ConvertJSPrimitiveToUntaggedOrDeoptOp::JSPrimitiveKind::kNumberOrString,
        ConvertJSPrimitiveToUntaggedOrDeoptOp::UntaggedKind::kArrayIndex,
        CheckForMinusZeroMode::kCheckForMinusZero, feedback);
    if constexpr (Is64()) {
      // UntaggedKind::kArrayIndex produces signed Word64 in Turboshaft, but
      // Maglev's CheckedObjectToIndex produces signed Int32. Ensure the value
      // fits in a signed Int32 before mapping it (negative indices are valid
      // and handled downstream by bounds checks).
      V<Word32> i32 = __ TruncateWord64ToWord32(result);
      __ DeoptimizeIfNot(__ Word64Equal(__ ChangeInt32ToInt64(i32), result),
                         frame_state, DeoptimizeReason::kNotInt32, feedback);
      RETURN_IF_UNREACHABLE();
      SetMap(node, i32);
    } else {
      SetMap(node, result);
    }
    return maglev::ProcessResult::kContinue;
  }
  template <
      Either<maglev::ChangeInt32ToFloat64, maglev::ChangeInt32ToHoleyFloat64> T>
  maglev::ProcessResult Process(T* node, const maglev::ProcessingState& state) {
    SetMap(node, __ ChangeInt32ToFloat64(Map(node->ValueInput())));
    return maglev::ProcessResult::kContinue;
  }
  template <
      Either<maglev::ChangeUint32ToFloat64, maglev::ChangeUint32ToHoleyFloat64>
          T>
  maglev::ProcessResult Process(T* node, const maglev::ProcessingState& state) {
    SetMap(node, __ ChangeUint32ToFloat64(Map(node->ValueInput())));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::ChangeIntPtrToFloat64* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, __ ChangeIntPtrToFloat64(Map(node->ValueInput())));
    return maglev::ProcessResult::kContinue;
  }

  template <
      Either<maglev::CheckedFloat64ToInt32, maglev::CheckedHoleyFloat64ToInt32>
          T>
  maglev::ProcessResult Process(T* node, const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    SetMap(node, __ ChangeFloat64ToInt32OrDeopt(
                     Map(node->ValueInput()), frame_state,
                     CheckForMinusZeroMode::kCheckForMinusZero,
                     node->eager_deopt_info()->feedback_to_update()));
    return maglev::ProcessResult::kContinue;
  }

  template <
      Either<maglev::CheckedFloat64ToIndex, maglev::CheckedHoleyFloat64ToIndex>
          T>
  maglev::ProcessResult Process(T* node, const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    SetMap(node, __ ChangeFloat64ToInt32OrDeopt(
                     Map(node->ValueInput()), frame_state,
                     CheckForMinusZeroMode::kDontCheckForMinusZero,
                     node->eager_deopt_info()->feedback_to_update()));
    return maglev::ProcessResult::kContinue;
  }

  template <Either<maglev::CheckedFloat64ToUint32,
                   maglev::CheckedHoleyFloat64ToUint32>
                T>
  maglev::ProcessResult Process(T* node, const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    SetMap(node, __ ChangeFloat64ToUint32OrDeopt(
                     Map(node->ValueInput()), frame_state,
                     CheckForMinusZeroMode::kCheckForMinusZero,
                     node->eager_deopt_info()->feedback_to_update()));
    return maglev::ProcessResult::kContinue;
  }

  template <Either<maglev::CheckedFloat64ToSmiSizedInt32,
                   maglev::CheckedHoleyFloat64ToSmiSizedInt32>
                T>
  maglev::ProcessResult Process(T* node, const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    V<Word32> as_word32 = __ ChangeFloat64ToInt32OrDeopt(
        Map(node->ValueInput()), frame_state,
        CheckForMinusZeroMode::kCheckForMinusZero,
        node->eager_deopt_info()->feedback_to_update());
    DeoptIfInt32IsNotSmi(as_word32, frame_state,
                         node->eager_deopt_info()->feedback_to_update());
    SetMap(node, as_word32);
    return maglev::ProcessResult::kContinue;
  }

  template <
      Either<maglev::UnsafeFloat64ToInt32, maglev::UnsafeHoleyFloat64ToInt32> T>
  maglev::ProcessResult Process(T* node, const maglev::ProcessingState& state) {
    SetMap(node, __ JSTruncateFloat64ToWord32(Map(node->ValueInput())));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(
      maglev::TruncateCheckedNumberAsSafeIntToInt32* node,
      const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    auto feedback = node->eager_deopt_info()->feedback_to_update();
    V<Word64> value = V<Word64>::Cast(__ ConvertJSPrimitiveToUntaggedOrDeopt(
        Map(node->ValueInput()), frame_state,
        ConvertJSPrimitiveToUntaggedOrDeoptOp::JSPrimitiveKind::kNumber,
        ConvertJSPrimitiveToUntaggedOrDeoptOp::UntaggedKind::
            kAdditiveSafeInteger,
        CheckForMinusZeroMode::kDontCheckForMinusZero, feedback));
    SetMap(node, __ TruncateWord64ToWord32(value));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(
      maglev::TruncateUnsafeNumberAsSafeIntToInt32* node,
      const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    auto feedback = node->eager_deopt_info()->feedback_to_update();
    V<Object> input = Map(node->ValueInput());
    ScopedVar<Word32, AssemblerT> result(this);
    IF (__ IsSmi(input)) {
      result = __ UntagSmi(V<Smi>::Cast(input));
    } ELSE {
      V<Float64> vf64 = __ LoadHeapNumberValue(V<HeapNumber>::Cast(input));
      V<Word64> value = __ ChangeFloat64ToAdditiveSafeIntegerOrDeopt(
          vf64, frame_state, CheckForMinusZeroMode::kDontCheckForMinusZero,
          feedback);
      result = __ TruncateWord64ToWord32(value);
    }
    SetMap(node, result);
    return maglev::ProcessResult::kContinue;
  }
  template <Either<maglev::TruncateFloat64AsSafeIntToInt32,
                   maglev::TruncateHoleyFloat64AsSafeIntToInt32>
                T>
  maglev::ProcessResult Process(T* node, const maglev::ProcessingState& state) {
    // HoleyFloat64 shares the Float64 machine representation; the hole is a NaN
    // pattern which fails the AdditiveSafeInteger check and deopts.
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    auto feedback = node->eager_deopt_info()->feedback_to_update();
    V<Word64> value = __ ChangeFloat64ToAdditiveSafeIntegerOrDeopt(
        Map(node->ValueInput()), frame_state,
        CheckForMinusZeroMode::kDontCheckForMinusZero, feedback);
    SetMap(node, __ TruncateWord64ToWord32(value));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(
      maglev::TruncateCheckedNumberOrOddballToInt32* node,
      const maglev::ProcessingState& state) {
    TruncateJSPrimitiveToWord32OrDeoptOp::InputRequirement input_requirement;
    if (maglev::NodeTypeIs(node->assumed_input_type(),
                           maglev::NodeType::kNumber)) {
      input_requirement =
          TruncateJSPrimitiveToWord32OrDeoptOp::InputRequirement::kNumber;
    } else if (maglev::NodeTypeIs(node->assumed_input_type(),
                                  maglev::NodeType::kNumberOrBoolean)) {
      input_requirement = TruncateJSPrimitiveToWord32OrDeoptOp::
          InputRequirement::kNumberOrBoolean;
    } else {
      DCHECK(maglev::NodeTypeIs(node->assumed_input_type(),
                                maglev::NodeType::kNumberOrOddball));
      DCHECK_NE(node->assumed_input_type(),
                maglev::NodeType::kNumberOrUndefined);
      input_requirement = TruncateJSPrimitiveToWord32OrDeoptOp::
          InputRequirement::kNumberOrOddball;
    }
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    SetMap(node, __ TruncateJSPrimitiveToWord32OrDeopt(
                     Map(node->ValueInput()), frame_state, input_requirement,
                     node->eager_deopt_info()->feedback_to_update()));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(
      maglev::TruncateUnsafeNumberOrOddballToInt32* node,
      const maglev::ProcessingState& state) {
    // In Maglev, TruncateUnsafeNumberOrOddballToInt32 does the same thing for
    // both NumberOrOddball and Number; except when debug_code is enabled: then,
    // Maglev inserts runtime checks ensuring that the input is indeed a Number
    // or NumberOrOddball. Turboshaft doesn't typically introduce such runtime
    // checks, so we instead just lower both Number and NumberOrOddball to the
    // NumberOrOddball variant.
    SetMap(node, __ TruncateJSPrimitiveToUntagged(
                     Map(node->ValueInput()),
                     TruncateJSPrimitiveToUntaggedOp::UntaggedKind::kInt32,
                     TruncateJSPrimitiveToUntaggedOp::InputAssumptions::
                         kNumberOrOddball));
    return maglev::ProcessResult::kContinue;
  }

  template <Either<maglev::TruncateFloat64ToInt32,
                   maglev::TruncateHoleyFloat64ToInt32>
                T>
  maglev::ProcessResult Process(T* node, const maglev::ProcessingState& state) {
    SetMap(node, __ JSTruncateFloat64ToWord32(Map(node->ValueInput())));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::ChangeFloat64ToHoleyFloat64* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, __ Float64SilenceNaN(Map(node->ValueInput())));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::CheckedHoleyFloat64ToFloat64* node,
                                const maglev::ProcessingState& state) {
    V<Float64> input = Map(node->ValueInput());
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());

#ifdef V8_ENABLE_UNDEFINED_DOUBLE
    __ DeoptimizeIf(__ Float64IsUndefinedOrHole(input), frame_state,
                    DeoptimizeReason::kHole,
                    node->eager_deopt_info()->feedback_to_update());
#else
    __ DeoptimizeIf(__ Float64IsHole(input), frame_state,
                    DeoptimizeReason::kHole,
                    node->eager_deopt_info()->feedback_to_update());
#endif  // V8_ENABLE_UNDEFINED_DOUBLE

    SetMap(node, input);
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::UnsafeHoleyFloat64ToFloat64* node,
                                const maglev::ProcessingState& state) {
    V<Float64> input = Map(node->ValueInput());
    SetMap(node, input);
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::UnsafeFloat64ToHoleyFloat64* node,
                                const maglev::ProcessingState& state) {
    V<Float64> input = Map(node->ValueInput());
    SetMap(node, input);
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::ConvertHoleToUndefined* node,
                                const maglev::ProcessingState& state) {
    V<Word32> cond = RootEqual(node->ObjectInput(), RootIndex::kTheHoleValue);
    SetMap(node,
           __ Select(cond, undefined_value_, Map<Object>(node->ObjectInput()),
                     RegisterRepresentation::Tagged(), BranchHint::kFalse,
                     SelectOp::Implementation::kForceBranch));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::ConvertReceiver* node,
                                const maglev::ProcessingState& state) {
    NoThrowingScopeRequired no_throws(node);

    Label<Object> done(this);
    Label<> non_js_receiver(this);
    V<Object> receiver = Map(node->ReceiverInput());

    GOTO_IF(__ IsSmi(receiver), non_js_receiver);

    GOTO_IF(__ JSAnyIsNotPrimitive(V<HeapObject>::Cast(receiver)), done,
            receiver);

    if (node->mode() != ConvertReceiverMode::kNotNullOrUndefined) {
      Label<> convert_global_proxy(this);
      GOTO_IF(__ RootEqual(receiver, RootIndex::kUndefinedValue, isolate_),
              convert_global_proxy);
      GOTO_IF_NOT(__ RootEqual(receiver, RootIndex::kNullValue, isolate_),
                  non_js_receiver);
      GOTO(convert_global_proxy);
      BIND(convert_global_proxy);
      GOTO(done,
           __ HeapConstant(
               node->native_context().global_proxy_object(broker_).object()));
    } else {
      GOTO(non_js_receiver);
    }

    BIND(non_js_receiver);
    GOTO(done, __ template CallBuiltin<builtin::ToObject>(
                   __ HeapConstant(node->native_context().object()),
                   {.input = V<JSPrimitive>::Cast(receiver)}));

    BIND(done, result);
    SetMap(node, result);

    return maglev::ProcessResult::kContinue;
  }

  static constexpr int kMinClampedUint8 = 0;
  static constexpr int kMaxClampedUint8 = 255;
  V<Word32> Int32ToUint8Clamped(V<Word32> value) {
    ScopedVar<Word32, AssemblerT> result(this);
    IF (__ Int32LessThan(value, kMinClampedUint8)) {
      result = kMinClampedUint8;
    } ELSE IF (__ Int32LessThan(value, kMaxClampedUint8)) {
      result = value;
    } ELSE {
      result = kMaxClampedUint8;
    }
    return result;
  }
  V<Word32> Float64ToUint8Clamped(V<Float64> value) {
    if (SupportedOperations::float64_min_max()) {
      // ToUint8Clamp, branchless: clamp to [0, 255], round ties to even,
      // truncate. NaN is correct with either NaN semantics of Float64Min/Max:
      // if it propagates through the clamping, JSTruncateFloat64ToWord32 maps
      // it to 0; if min/max ignore it, it was already clamped to 0.
      V<Float64> clamped = __ Float64Min(__ Float64Max(value, kMinClampedUint8),
                                         kMaxClampedUint8);
      return __ JSTruncateFloat64ToWord32(__ Float64RoundTiesEven(clamped));
    }
    // Without native Float64Min/Max, the branchless version lowers to a long
    // branchy sequence; use an explicit comparison chain instead.
    ScopedVar<Word32, AssemblerT> result(this);
    IF (__ Float64LessThan(value, kMinClampedUint8)) {
      result = kMinClampedUint8;
    } ELSE IF (__ Float64LessThan(kMaxClampedUint8, value)) {
      result = kMaxClampedUint8;
    } ELSE {
      // Note that this case handles values that are in range of Clamped Uint8
      // and NaN. The order of the IF/ELSE-IF/ELSE in this function is so that
      // we do indeed end up here for NaN.
      result = __ JSTruncateFloat64ToWord32(__ Float64RoundTiesEven(value));
    }
    return result;
  }

  maglev::ProcessResult Process(maglev::Int32ToUint8Clamped* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, Int32ToUint8Clamped(Map(node->ValueInput())));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::Uint32ToUint8Clamped* node,
                                const maglev::ProcessingState& state) {
    ScopedVar<Word32, AssemblerT> result(this);
    V<Word32> value = Map(node->ValueInput());
    IF (__ Uint32LessThan(value, kMaxClampedUint8)) {
      result = value;
    } ELSE {
      result = kMaxClampedUint8;
    }
    SetMap(node, result);
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::Float64ToUint8Clamped* node,
                                const maglev::ProcessingState& state) {
    SetMap(node, Float64ToUint8Clamped(Map(node->ValueInput())));
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(
      maglev::CheckedNumberOrOddballToUint8Clamped* node,
      const maglev::ProcessingState& state) {
    ScopedVar<Word32, AssemblerT> result(this);
    V<Object> value = Map(node->ValueInput());
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    IF (__ IsSmi(value)) {
      result = Int32ToUint8Clamped(__ UntagSmi(V<Smi>::Cast(value)));
    } ELSE {
      V<Float64> double_value =
          V<Float64>::Cast(__ ConvertJSPrimitiveToUntaggedOrDeopt(
              value, frame_state,
              ConvertJSPrimitiveToUntaggedOrDeoptOp::JSPrimitiveKind::
                  kNumberOrOddball,
              ConvertJSPrimitiveToUntaggedOrDeoptOp::UntaggedKind::kFloat64,
              CheckForMinusZeroMode::kDontCheckForMinusZero,
              node->eager_deopt_info()->feedback_to_update()));
      result = Float64ToUint8Clamped(double_value);
    }
    RETURN_IF_UNREACHABLE();
    SetMap(node, result);
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::ToObject* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());
    OpIndex arguments[] = {Map(node->ValueInput()), Map(node->ContextInput())};

    GENERATE_AND_MAP_BUILTIN_CALL(node, Builtin::kToObject, frame_state,
                                  base::VectorOf(arguments));

    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::Return* node,
                                const maglev::ProcessingState& state) {
    __ Return(Map(node->ValueInput()));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::Deopt* node,
                                const maglev::ProcessingState& state) {
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->eager_deopt_info());
    __ Deoptimize(frame_state, node->deoptimize_reason(),
                  node->eager_deopt_info()->feedback_to_update());
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::SetPendingMessage* node,
                                const maglev::ProcessingState& state) {
    V<WordPtr> message_address =
        __ IsolateField(IsolateFieldId::kPendingMessage);
    V<Object> old_message = __ LoadMessage(message_address);
    __ StoreMessage(message_address, Map(node->ValueInput()));
    SetMap(node, old_message);
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::GeneratorStore* node,
                                const maglev::ProcessingState& state) {
    base::SmallVector<OpIndex, 32> parameters_and_registers;
    int num_parameters_and_registers = node->num_parameters_and_registers();
    for (int i = 0; i < num_parameters_and_registers; i++) {
      parameters_and_registers.push_back(
          Map(node->parameters_and_registers(i)));
    }
    __ GeneratorStore(Map(node->ContextInput()), Map(node->GeneratorInput()),
                      parameters_and_registers, node->suspend_id());
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::GeneratorRestoreRegister* node,
                                const maglev::ProcessingState& state) {
    V<FixedArray> array = Map(node->ArrayInput());
    V<Object> result =
        __ LoadTaggedField(array, FixedArray::OffsetOfElementAt(node->index()));
    V<HeapObject> stale = Map(node->StaleInput());
    DCHECK(__ Get(stale).Is<Opmask::kHeapConstant>());
    __ Store(array, stale, StoreOp::Kind::TaggedBase(),
             MemoryRepresentation::TaggedPointer(),
             WriteBarrierKind::kNoWriteBarrier,
             FixedArray::OffsetOfElementAt(node->index()));

    SetMap(node, result);

    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::Abort* node,
                                const maglev::ProcessingState& state) {
    __ RuntimeAbort(node->reason());
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::Trap* node,
                                const maglev::ProcessingState& state) {
    __ Unreachable();
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::Identity* node,
                                const maglev::ProcessingState&) {
    SetMap(node, Map(node->input(0)));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::AssumeMap* node,
                                const maglev::ProcessingState&) {
    __ AssumeMap(Map(node->ObjectInput()), node->maps().Clone(graph_zone()));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::AssumeType* node,
                                const maglev::ProcessingState&) {
    // Turboshaft doesn't track node types.
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::Retain* node,
                                const maglev::ProcessingState&) {
    __ Retain(Map(node->ValueInput()));
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::TurbofanStaticAssert* node,
                                const maglev::ProcessingState&) {
    V<Word32> condition = __ TaggedEqual(
        Map(node->CheckInput()), __ HeapConstant(local_factory_->true_value()));
    __ StaticAssert(condition, "%TurbofanStaticAssert");
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::AssertPeeled* node,
                                const maglev::ProcessingState&) {
    // The loop peeler removes this marker when it peels the surrounding loop,
    // so reaching it means the loop was not peeled. That satisfies
    // %AssertNotPeeled but fails %AssertPeeled.
    if (node->expect_peeled()) {
      FATAL("%%AssertPeeled: loop was not peeled");
    }
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::AssertEscapeAnalysisElided* node,
                                const maglev::ProcessingState&) {
    DCHECK(!v8_flags.turbolev_escape_analysis);
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::MajorGCForCompilerTesting* node,
                                const maglev::ProcessingState&) {
    __ MajorGCForCompilerTesting();
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::Dead*, const maglev::ProcessingState&) {
    // Nothing to do; `Dead` is in Maglev to kill a node when removing it
    // directly from the graph is not possible.
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::DeadValue*,
                                const maglev::ProcessingState&) {
    // `DeadValue` is a frame-state-only placeholder that must never be
    // translated into a real operation.
    UNREACHABLE();
  }

  maglev::ProcessResult Process(maglev::DebugBreak*,
                                const maglev::ProcessingState&) {
    __ DebugBreak();
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::GapMove*,
                                const maglev::ProcessingState&) {
    // GapMove nodes are created by Maglev's register allocator, which
    // doesn't run when using Maglev as a frontend for Turboshaft.
    UNREACHABLE();
  }
  maglev::ProcessResult Process(maglev::ConstantGapMove*,
                                const maglev::ProcessingState&) {
    // ConstantGapMove nodes are created by Maglev's register allocator, which
    // doesn't run when using Maglev as a frontend for Turboshaft.
    UNREACHABLE();
  }

  maglev::ProcessResult Process(maglev::VirtualObject*,
                                const maglev::ProcessingState&) {
    // VirtualObjects should never be part of the Maglev graph.
    UNREACHABLE();
  }
  maglev::ProcessResult Process(maglev::ReturnedValue*,
                                const maglev::ProcessingState&) {
    // ReturnedValue should be removed before TS graph building.
    UNREACHABLE();
  }

  maglev::ProcessResult Process(maglev::GetSecondReturnedValue* node,
                                const maglev::ProcessingState& state) {
    DCHECK(second_return_value_.valid());
    SetMap(node, second_return_value_);

#ifdef DEBUG
    second_return_value_ = V<Object>::Invalid();
#endif

    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::ReduceInterruptBudgetForEntry*,
                                const maglev::ProcessingState&) {
    // No need to update the interrupt budget once we reach Turboshaft.
    return maglev::ProcessResult::kContinue;
  }
  maglev::ProcessResult Process(maglev::ReduceInterruptBudgetForLoop* node,
                                const maglev::ProcessingState&) {
    // ReduceInterruptBudgetForLoop nodes are not emitted by Maglev when it is
    // used as a frontend for Turboshaft.
    UNREACHABLE();
  }
  maglev::ProcessResult Process(maglev::HandleNoHeapWritesInterrupt* node,
                                const maglev::ProcessingState&) {
    DCHECK(!v8_flags.disable_loop_stack_checks);
    GET_FRAME_STATE_MAYBE_ABORT(frame_state, node->lazy_deopt_info());
    __ JSLoopStackCheck(native_context(), frame_state);
    return maglev::ProcessResult::kContinue;
  }

#ifdef V8_ENABLE_CONTINUATION_PRESERVED_EMBEDDER_DATA
  maglev::ProcessResult Process(
      maglev::GetContinuationPreservedEmbedderData* node,
      const maglev::ProcessingState&) {
    V<Object> data = __ GetContinuationPreservedEmbedderData();
    SetMap(node, data);
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(
      maglev::SetContinuationPreservedEmbedderData* node,
      const maglev::ProcessingState&) {
    V<Object> data = Map(node->input(0));
    __ SetContinuationPreservedEmbedderData(data);
    return maglev::ProcessResult::kContinue;
  }
#endif  // V8_ENABLE_CONTINUATION_PRESERVED_EMBEDDER_DATA

  maglev::ProcessResult Process(maglev::AssertInt32* node,
                                const maglev::ProcessingState&) {
    bool negate_result = false;
    V<Word32> cmp = ConvertInt32Compare(node->LeftInput(), node->RightInput(),
                                        node->condition(), &negate_result);
    Label<> abort(this);
    Label<> end(this);
    if (negate_result) {
      GOTO_IF(cmp, abort);
    } else {
      GOTO_IF_NOT(cmp, abort);
    }
    GOTO(end);

    BIND(abort);
    __ RuntimeAbort(node->reason());

    BIND(end);
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::AssertTaggedSigned* node,
                                const maglev::ProcessingState&) {
    V<Object> value = Map(node->ValueInput());
    IF_NOT (LIKELY(__ IsSmi(value))) {
#ifdef DEBUG
      if (v8_flags.turboshaft_enable_debug_features &&
          maglev::GetCurrentGraphLabeller() != nullptr) {
        __ DebugPrint("n" +
                          std::to_string(
                              maglev::GetCurrentGraphLabeller()->NodeId(node)) +
                          ": AssertTaggedSigned: expected Smi, got value ",
                      value);
      }
#endif  // DEBUG
      __ RuntimeAbort(AbortReason::kOperandIsNotASmi);
    }
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::AssertTaggedPointer* node,
                                const maglev::ProcessingState&) {
    V<Object> value = Map(node->ValueInput());
    IF (UNLIKELY(__ IsSmi(value))) {
#ifdef DEBUG
      if (v8_flags.turboshaft_enable_debug_features &&
          maglev::GetCurrentGraphLabeller() != nullptr) {
        __ DebugPrint(
            "n" +
                std::to_string(
                    maglev::GetCurrentGraphLabeller()->NodeId(node)) +
                ": AssertTaggedPointer: expected HeapObject, got value ",
            value);
      }
#endif  // DEBUG
      __ RuntimeAbort(AbortReason::kOperandIsASmi);
    }
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::AssertRangeInt32* node,
                                const maglev::ProcessingState&) {
    CHECK(node->range().IsInt32());
    CHECK(!node->range().is_all());
    CHECK(!node->range().is_empty());
    Label<> abort(this);
    Label<> end(this);

    V<Word32> value = Map(node->input(0));
    GOTO_IF_NOT(__ Int32LessThanOrEqual(
                    value, static_cast<int32_t>(*node->range().max())),
                abort);
    GOTO_IF_NOT(__ Int32LessThanOrEqual(
                    static_cast<int32_t>(*node->range().min()), value),
                abort);
    GOTO(end);

    BIND(abort);
#ifdef DEBUG
    if (v8_flags.turboshaft_enable_debug_features) {
      __ DebugPrint(
          std::format(
              "n{}: AssertRangeInt32: expected range [{}, {}], got value ",
              maglev::GetCurrentGraphLabeller()->NodeId(node),
              *node->range().min(), *node->range().max()),
          value);
    }
#endif  // DEBUG
    __ RuntimeAbort(AbortReason::kUnexpectedValue);

    BIND(end);
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::AssertRangeFloat64* node,
                                const maglev::ProcessingState&) {
    CHECK(!node->range().is_all());
    CHECK(!node->range().is_empty());

    Label<> abort(this);
    Label<> end(this);
    V<Float64> value = Map(node->input(0));

    if (auto max = node->range().max()) {
      GOTO_IF_NOT(__ Float64LessThanOrEqual(value, *max), abort);
    }
    if (auto min = node->range().min()) {
      GOTO_IF_NOT(__ Float64LessThanOrEqual(*min, value), abort);
    }
    GOTO(end);

    BIND(abort);
#ifdef DEBUG
    if (v8_flags.turboshaft_enable_debug_features) {
      __ DebugPrint(
          std::format(
              "n{}: AssertRangeFloat64: expected range [{}, {}], got value ",
              maglev::GetCurrentGraphLabeller()->NodeId(node),
              node->range().min() ? *node->range().min() : -INFINITY,
              node->range().max() ? *node->range().max() : +INFINITY),
          value);
    }
#endif  // DEBUG
    __ RuntimeAbort(AbortReason::kUnexpectedValue);

    BIND(end);
    return maglev::ProcessResult::kContinue;
  }

  maglev::ProcessResult Process(maglev::CallSelf*,
                                const maglev::ProcessingState&) {
    // CallSelf nodes are only created when Maglev is the top-tier compiler
    // (which can't be the case here, since we're currently compiling for
    // Turboshaft).
    UNREACHABLE();
  }

  AssemblerT& Asm() { return assembler_; }
  Zone* temp_zone() { return temp_zone_; }
  Zone* graph_zone() { return Asm().output_graph().graph_zone(); }

  bool IsMapped(const maglev::NodeBase* node) const {
    if (V8_UNLIKELY(node == maglev_generator_context_node_)) {
      return true;
    }
    return node_mapping_.contains(node);
  }

 private:
  OptionalV<EagerFrameState> BuildFrameState(
      maglev::EagerDeoptInfo* eager_deopt_info) {
    deduplicator_.Reset();
    // Eager deopts don't have a result location/size.
    const interpreter::Register result_location =
        interpreter::Register::invalid_value();
    const int result_size = 0;

    switch (eager_deopt_info->top_frame().type()) {
      case maglev::DeoptFrame::FrameType::kInterpretedFrame:
        return BuildFrameState<EagerFrameState>(
            eager_deopt_info->top_frame().as_interpreted(), result_location,
            result_size);
      case maglev::DeoptFrame::FrameType::kBuiltinContinuationFrame:
        return BuildFrameState<EagerFrameState>(
            eager_deopt_info->top_frame().as_builtin_continuation());
      case maglev::DeoptFrame::FrameType::kInlinedArgumentsFrame:
      case maglev::DeoptFrame::FrameType::kConstructInvokeStubFrame:
        UNIMPLEMENTED();
    }
    UNREACHABLE();
  }

  OptionalV<LazyFrameState> BuildFrameState(
      maglev::LazyDeoptInfo* lazy_deopt_info) {
    deduplicator_.Reset();
    switch (lazy_deopt_info->top_frame().type()) {
      case maglev::DeoptFrame::FrameType::kInterpretedFrame:
        return BuildFrameState<LazyFrameState>(
            lazy_deopt_info->top_frame().as_interpreted(),
            lazy_deopt_info->result_location(), lazy_deopt_info->result_size());
      case maglev::DeoptFrame::FrameType::kConstructInvokeStubFrame:
        return BuildFrameState<LazyFrameState>(
            lazy_deopt_info->top_frame().as_construct_stub());

      case maglev::DeoptFrame::FrameType::kBuiltinContinuationFrame:
        return BuildFrameState<LazyFrameState>(
            lazy_deopt_info->top_frame().as_builtin_continuation());

      case maglev::DeoptFrame::FrameType::kInlinedArgumentsFrame:
        UNIMPLEMENTED();
    }
    UNREACHABLE();
  }

  template <typename FrameStateType>
  OptionalV<FrameStateType> BuildParentFrameState(maglev::DeoptFrame& frame) {
    // Only the topmost frame should have a valid result_location and
    // result_size. One reason for this is that, in Maglev, the PokeAt is not an
    // attribute of the DeoptFrame but rather of the LazyDeoptInfo (to which the
    // topmost frame is attached).
    const interpreter::Register result_location =
        interpreter::Register::invalid_value();
    const int result_size = 0;

    switch (frame.type()) {
      case maglev::DeoptFrame::FrameType::kInterpretedFrame:
        return BuildFrameState<FrameStateType>(frame.as_interpreted(),
                                               result_location, result_size);
      case maglev::DeoptFrame::FrameType::kConstructInvokeStubFrame:
        return BuildFrameState<FrameStateType>(frame.as_construct_stub());
      case maglev::DeoptFrame::FrameType::kInlinedArgumentsFrame:
        return BuildFrameState<FrameStateType>(frame.as_inlined_arguments());
      case maglev::DeoptFrame::FrameType::kBuiltinContinuationFrame:
        return BuildFrameState<FrameStateType>(frame.as_builtin_continuation());
    }
    UNREACHABLE();
  }

  template <typename FrameStateType>
  OptionalV<FrameStateType> BuildFrameState(
      maglev::ConstructInvokeStubDeoptFrame& frame) {
    FrameStateData::Builder builder;
    if (frame.parent() != nullptr) {
      OptionalV<FrameStateType> parent_frame =
          BuildParentFrameState<FrameStateType>(*frame.parent());
      if (!parent_frame.has_value())
        return OptionalV<FrameStateType>::Nullopt();
      builder.AddParentFrameState(parent_frame.value());
    }

    // Closure
    // TODO(dmercadier): ConstructInvokeStub frames don't have a Closure input,
    // but the instruction selector assumes that they do and that it should be
    // skipped. We thus use SmiConstant(0) as a fake Closure input here, but it
    // would be nicer to fix the instruction selector to not require this input
    // at all for such frames.
    V<Any> fake_closure_input = __ SmiZeroConstant();
    builder.AddInput(MachineType::AnyTagged(), fake_closure_input);

    // Parameters
    AddDeoptInput(builder, frame.receiver());

    // Context
    AddDeoptInput(builder, frame.context());

    if (builder.Inputs().size() >
        std::numeric_limits<decltype(Operation::input_count)>::max() - 1) {
      *bailout_ = BailoutReason::kTooManyArguments;
      return OptionalV<FrameStateType>::Nullopt();
    }

    const FrameStateInfo* frame_state_info = MakeFrameStateInfo(frame);
    return __ template FrameState<FrameStateType>(
        builder.Inputs(), builder.inlined(),
        builder.AllocateFrameStateData(*frame_state_info, graph_zone()));
  }

  template <typename FrameStateType>
  OptionalV<FrameStateType> BuildFrameState(
      maglev::InlinedArgumentsDeoptFrame& frame) {
    FrameStateData::Builder builder;
    if (frame.parent() != nullptr) {
      OptionalV<FrameStateType> parent_frame =
          BuildParentFrameState<FrameStateType>(*frame.parent());
      if (!parent_frame.has_value())
        return OptionalV<FrameStateType>::Nullopt();
      builder.AddParentFrameState(parent_frame.value());
    }

    // Closure
    AddDeoptInput(builder, frame.closure());

    // Parameters
    for (const maglev::ValueNode* arg : frame.arguments()) {
      AddDeoptInput(builder, arg);
    }

    // Context
    // TODO(dmercadier): InlinedExtraArguments frames don't have a Context
    // input, but the instruction selector assumes that they do and that it
    // should be skipped. We thus use SmiConstant(0) as a fake Context input
    // here, but it would be nicer to fix the instruction selector to not
    // require this input at all for such frames.
    V<Any> fake_context_input = __ SmiZeroConstant();
    builder.AddInput(MachineType::AnyTagged(), fake_context_input);

    if (builder.Inputs().size() >
        std::numeric_limits<decltype(Operation::input_count)>::max() - 1) {
      *bailout_ = BailoutReason::kTooManyArguments;
      return OptionalV<FrameStateType>::Nullopt();
    }

    const FrameStateInfo* frame_state_info = MakeFrameStateInfo(frame);
    return __ template FrameState<FrameStateType>(
        builder.Inputs(), builder.inlined(),
        builder.AllocateFrameStateData(*frame_state_info, graph_zone()));
  }

  template <typename FrameStateType>
  OptionalV<FrameStateType> BuildFrameState(
      maglev::BuiltinContinuationDeoptFrame& frame) {
    FrameStateData::Builder builder;
    if (frame.parent() != nullptr) {
      OptionalV<FrameStateType> parent_frame =
          BuildParentFrameState<FrameStateType>(*frame.parent());
      if (!parent_frame.has_value())
        return OptionalV<FrameStateType>::Nullopt();
      builder.AddParentFrameState(parent_frame.value());
    }

    // Closure
    if (frame.is_javascript()) {
      builder.AddInput(MachineType::AnyTagged(),
                       __ HeapConstant(frame.javascript_target().object()));
    } else {
      builder.AddUnusedRegister();
    }

    // Parameters. For stubs, this is the parameters in the expected order (the
    // first N parameters are in registers, then remaining parameters are stack
    // parameters). For JS continuations, this is the stack parameters only,
    // with the JS trampoline's register parameters handled second. This is
    // because JS frame iteration requires the receiver to be the first
    // parameter.
    static_assert(TranslatedFrame::kReceiverIsFirstParameterInJSFrames);
    for (maglev::ValueNode* param : frame.parameters()) {
      AddDeoptInput(builder, param);
    }

    if (frame.is_javascript()) {
      constexpr int kFixedJSFrameRegisterParameters =
          JSTrampolineDescriptor::GetRegisterParameterCount();

      // kJavaScriptCallTargetRegister
      builder.AddInput(MachineType::AnyTagged(),
                       __ HeapConstant(frame.javascript_target().object()));
      // kJavaScriptCallNewTargetRegister
      builder.AddInput(MachineType::AnyTagged(), undefined_value_);
      // kJavaScriptCallArgCountRegister
      builder.AddInput(
          MachineType::AnyTagged(),
          __ SmiConstant(Smi::FromInt(
              Builtins::GetStackParameterCount(frame.builtin_id()))));
#ifdef V8_JS_LINKAGE_INCLUDES_DISPATCH_HANDLE
      // kJavaScriptCallDispatchHandleRegister
      builder.AddInput(
          MachineType::AnyTagged(),
          __ SmiConstant(Smi::FromInt(kInvalidDispatchHandle.value())));
      static_assert(kFixedJSFrameRegisterParameters == 4);
#else
      static_assert(kFixedJSFrameRegisterParameters == 3);
#endif
    }

    // Context
    AddDeoptInput(builder, frame.context());

    if (builder.Inputs().size() >
        std::numeric_limits<decltype(Operation::input_count)>::max() - 1) {
      *bailout_ = BailoutReason::kTooManyArguments;
      return OptionalV<FrameStateType>::Nullopt();
    }

    const FrameStateInfo* frame_state_info = MakeFrameStateInfo(frame);
    return __ template FrameState<FrameStateType>(
        builder.Inputs(), builder.inlined(),
        builder.AllocateFrameStateData(*frame_state_info, graph_zone()));
  }

  template <typename FrameStateType>
  OptionalV<FrameStateType> BuildFrameState(
      maglev::InterpretedDeoptFrame& frame,
      interpreter::Register result_location, int result_size) {
    DCHECK_EQ(result_size != 0, result_location.is_valid());
    FrameStateData::Builder builder;

    if (frame.parent() != nullptr) {
      OptionalV<FrameStateType> parent_frame =
          BuildParentFrameState<FrameStateType>(*frame.parent());
      if (!parent_frame.has_value()) {
        return OptionalV<FrameStateType>::Nullopt();
      }
      builder.AddParentFrameState(parent_frame.value());
    }

    // Closure
    AddDeoptInput(builder, frame.closure());

    // Parameters
    frame.frame_state()->ForEachParameter(
        frame.unit(), [&](maglev::ValueNode* value, interpreter::Register reg) {
          AddDeoptInput(builder, value);
        });

    // Context
    AddDeoptInput(builder, frame.frame_state()->context(frame.unit()));

    // Locals
    // ForEachLocal in Maglev skips over dead registers, but we still need to
    // call AddUnusedRegister on the Turboshaft FrameStateData Builder.
    // {local_index} is used to keep track of such unused registers.
    // Among the variables not included in ForEachLocal is the Accumulator (but
    // this is fine since there is an entry in the state specifically for the
    // accumulator later).
    int local_index = 0;
    frame.frame_state()->ForEachLocal(
        frame.unit(), [&](maglev::ValueNode* value, interpreter::Register reg) {
          while (local_index < reg.index()) {
            builder.AddUnusedRegister();
            local_index++;
          }
          AddDeoptInput(builder, value);
          local_index++;
        });
    for (; local_index < frame.unit().register_count(); local_index++) {
      builder.AddUnusedRegister();
    }

    // Accumulator
    if (frame.frame_state()->liveness()->AccumulatorIsLive()) {
      AddDeoptInput(builder, frame.frame_state()->accumulator(frame.unit()));
    } else {
      builder.AddUnusedRegister();
    }

    OutputFrameStateCombine combine =
        ComputeCombine(frame, result_location, result_size);
    DCHECK_IMPLIES((std::is_same_v<FrameStateType, EagerFrameState>),
                   combine.IsOutputIgnored());

    if (builder.Inputs().size() >
        std::numeric_limits<decltype(Operation::input_count)>::max() - 1) {
      *bailout_ = BailoutReason::kTooManyArguments;
      return OptionalV<FrameStateType>::Nullopt();
    }

    const FrameStateInfo* frame_state_info = MakeFrameStateInfo(frame, combine);
    return __ template FrameState<FrameStateType>(
        builder.Inputs(), builder.inlined(),
        builder.AllocateFrameStateData(*frame_state_info, graph_zone()));
  }

  void AddDeoptInput(FrameStateData::Builder& builder,
                     const maglev::ValueNode* node) {
    node = node->UnwrapAliases();
    if (const maglev::VirtualObject* vobj =
            node->TryCast<maglev::VirtualObject>()) {
      DCHECK(v8_flags.turbolev_escape_analysis);
      AddVirtualObjectInput(builder, vobj);
      return;
    }
    if (const maglev::Allocation* alloc = node->TryCast<maglev::Allocation>();
        alloc && alloc->HasBeenAnalysed() && alloc->HasBeenElided()) {
      // TurbolevEscapeAnalysis replaces elided allocations with snapshot
      // VirtualObjects, so this is only reached with Maglev escape analysis.
      DCHECK(!v8_flags.turbolev_escape_analysis);
      AddVirtualObjectInput(builder, alloc->object());
      return;
    }
    builder.AddInput(MachineTypeFor(node->value_representation()), Map(node));
  }

  void AddVirtualObjectInput(FrameStateData::Builder& builder,
                             const maglev::VirtualObject* vobj) {
    Deduplicator::DuplicatedId dup_id =
        vobj->object_type() == maglev::vobj::ObjectType::kHeapNumber
            ? deduplicator_.CreateUnduplicatableId()
            : deduplicator_.GetDuplicatedId(vobj);
    if (dup_id.duplicated) {
      builder.AddDematerializedObjectReference(dup_id.id);
      return;
    }

    // TODO(olivf): Support elided maglev cons strings in turbolev.
    DCHECK_NE(vobj->object_type(), maglev::vobj::ObjectType::kConsString);

    int fields = vobj->slot_count();
#if TAGGED_SIZE_8_BYTES
    // To keep the deoptimization data in sync with TF (which represents
    // length/dispatch_handle and padding in a single 8-byte slot), we skip the
    // padding.
    if (vobj->object_type() == maglev::vobj::ObjectType::kFixedArray ||
        vobj->object_type() == maglev::vobj::ObjectType::kJSFunction) {
      fields--;
    }
#endif  // TAGGED_SIZE_8_BYTES
    builder.AddDematerializedObject(dup_id.id, fields);

    vobj->ForEachSlot(
        [&](maglev::ValueNode* value_node, maglev::vobj::Field desc) -> bool {
#if TAGGED_SIZE_8_BYTES
          if ((vobj->object_type() == maglev::vobj::ObjectType::kFixedArray &&
               desc.offset == FixedArrayBase::kPaddingOffset) ||
              (vobj->object_type() == maglev::vobj::ObjectType::kJSFunction &&
               desc.offset == JSFunction::kPaddingOffset)) {
            return true;
          }
#endif  // TAGGED_SIZE_8_BYTES
          switch (desc.type) {
            case maglev::vobj::FieldType::kTagged:
            case maglev::vobj::FieldType::kTrustedPointer:
            case maglev::vobj::FieldType::kFloat64:
            case maglev::vobj::FieldType::kHoleyFloat64:
            case maglev::vobj::FieldType::kInt32:
            case maglev::vobj::FieldType::kUint32:
              AddVirtualObjectNestedValue(builder, value_node);
              break;
            case maglev::vobj::FieldType::kNone:
              UNREACHABLE();
          }
          return true;
        });
  }

  void AddVirtualObjectNestedValue(FrameStateData::Builder& builder,
                                   const maglev::ValueNode* value) {
    if (maglev::IsConstantNode(value->opcode())) {
      switch (value->opcode()) {
        case maglev::Opcode::kHeapConstant:
          builder.AddInput(
              MachineType::AnyTagged(),
              __ HeapConstant(
                  value->Cast<maglev::HeapConstant>()->ref().object()));
          break;

        case maglev::Opcode::kFloat64Constant:
          builder.AddInput(
              MachineType::Float64(),
              __ Float64Constant(
                  value->Cast<maglev::Float64Constant>()->value()));
          break;
        case maglev::Opcode::kHoleyFloat64Constant:
          builder.AddInput(
              MachineType::HoleyFloat64(),
              __ Float64Constant(
                  value->Cast<maglev::HoleyFloat64Constant>()->value()));
          break;
        case maglev::Opcode::kInt32Constant:
          builder.AddInput(
              MachineType::AnyTagged(),
              __ NumberConstant(value->Cast<maglev::Int32Constant>()->value()));
          break;

        case maglev::Opcode::kUint32Constant:
          builder.AddInput(MachineType::AnyTagged(),
                           __ NumberConstant(
                               value->Cast<maglev::Uint32Constant>()->value()));
          break;

        case maglev::Opcode::kIntPtrConstant:
          builder.AddInput(MachineType::AnyTagged(),
                           __ NumberConstant(
                               value->Cast<maglev::IntPtrConstant>()->value()));
          break;

        case maglev::Opcode::kRootConstant:
          builder.AddInput(
              MachineType::AnyTagged(),
              (__ HeapConstant(Cast<HeapObject>(isolate_->root_handle(
                  value->Cast<maglev::RootConstant>()->index())))));
          break;

        case maglev::Opcode::kSmiConstant:
          builder.AddInput(
              MachineType::AnyTagged(),
              __ SmiConstant(value->Cast<maglev::SmiConstant>()->value()));
          break;

        case maglev::Opcode::kTrustedConstant:
          builder.AddInput(
              MachineType::AnyTagged(),
              __ TrustedHeapConstant(
                  value->Cast<maglev::TrustedConstant>()->object().object()));
          break;

        case maglev::Opcode::kTaggedIndexConstant:
        default:
          UNREACHABLE();
      }
      return;
    }

    // Special nodes.
    switch (value->opcode()) {
      case maglev::Opcode::kArgumentsElements:
        builder.AddArgumentsElements(
            value->Cast<maglev::ArgumentsElements>()->create_arguments_type());
        break;
      case maglev::Opcode::kArgumentsLength:
        builder.AddArgumentsLength();
        break;
      case maglev::Opcode::kRestLength:
        builder.AddRestLength();
        break;
      case maglev::Opcode::kVirtualObject:
        AddVirtualObjectInput(builder, value->Cast<maglev::VirtualObject>());
        break;
      default:
        AddDeoptInput(builder, value);
        break;
    }
  }

  class Deduplicator {
   public:
    struct DuplicatedId {
      uint32_t id;
      bool duplicated;
    };
    DuplicatedId GetDuplicatedId(const maglev::VirtualObject* object) {
      DCHECK_NOT_NULL(object);
      // TODO(dmercadier): do better than a linear search here.
      for (uint32_t idx = 0; idx < object_ids_.size(); idx++) {
        if (object_ids_[idx] == object) {
          return {idx, true};
        }
      }
      return CreateFreshId(object);
    }

    DuplicatedId CreateUnduplicatableId() { return CreateFreshId(nullptr); }

    void Reset() { object_ids_.clear(); }

   private:
    DuplicatedId CreateFreshId(const maglev::VirtualObject* object) {
      uint32_t next_id = static_cast<uint32_t>(object_ids_.size());
      object_ids_.push_back(object);
      return {next_id, false};
    }

    std::vector<const maglev::VirtualObject*> object_ids_;
  };

  OutputFrameStateCombine ComputeCombine(maglev::InterpretedDeoptFrame& frame,
                                         interpreter::Register result_location,
                                         int result_size) {
    if (result_size == 0) {
      return OutputFrameStateCombine::Ignore();
    }
    return OutputFrameStateCombine::PokeAt(
        frame.ComputeReturnOffset(result_location, result_size));
  }

  const FrameStateInfo* MakeFrameStateInfo(
      maglev::InterpretedDeoptFrame& maglev_frame,
      OutputFrameStateCombine combine) {
    FrameStateType type = FrameStateType::kUnoptimizedFunction;
    uint16_t parameter_count = maglev_frame.unit().parameter_count();
    uint16_t max_arguments = maglev_frame.unit().max_arguments();
    int local_count = maglev_frame.unit().register_count();
    Handle<SharedFunctionInfo> shared_info =
        maglev_frame.unit().shared_function_info().object();
    Handle<BytecodeArray> bytecode_array =
        maglev_frame.unit().bytecode().object();
    FrameStateFunctionInfo* info = graph_zone()->New<FrameStateFunctionInfo>(
        type, parameter_count, max_arguments, local_count, shared_info,
        bytecode_array);

    return graph_zone()->New<FrameStateInfo>(maglev_frame.bytecode_position(),
                                             combine, info);
  }

  const FrameStateInfo* MakeFrameStateInfo(
      maglev::InlinedArgumentsDeoptFrame& maglev_frame) {
    FrameStateType type = FrameStateType::kInlinedExtraArguments;
    uint16_t parameter_count =
        static_cast<uint16_t>(maglev_frame.arguments().size());
    uint16_t max_arguments = 0;
    int local_count = 0;
    Handle<SharedFunctionInfo> shared_info =
        maglev_frame.unit().shared_function_info().object();
    Handle<BytecodeArray> bytecode_array =
        maglev_frame.unit().bytecode().object();
    FrameStateFunctionInfo* info = graph_zone()->New<FrameStateFunctionInfo>(
        type, parameter_count, max_arguments, local_count, shared_info,
        bytecode_array);

    return graph_zone()->New<FrameStateInfo>(maglev_frame.bytecode_position(),
                                             OutputFrameStateCombine::Ignore(),
                                             info);
  }

  const FrameStateInfo* MakeFrameStateInfo(
      maglev::ConstructInvokeStubDeoptFrame& maglev_frame) {
    FrameStateType type = FrameStateType::kConstructInvokeStub;
    Handle<SharedFunctionInfo> shared_info =
        maglev_frame.unit().shared_function_info().object();
    Handle<BytecodeArray> bytecode_array =
        maglev_frame.unit().bytecode().object();
    constexpr uint16_t kParameterCount = 1;  // Only 1 parameter: the receiver.
    constexpr uint16_t kMaxArguments = 0;
    constexpr int kLocalCount = 0;
    FrameStateFunctionInfo* info = graph_zone()->New<FrameStateFunctionInfo>(
        type, kParameterCount, kMaxArguments, kLocalCount, shared_info,
        bytecode_array);

    return graph_zone()->New<FrameStateInfo>(
        BytecodeOffset::None(), OutputFrameStateCombine::Ignore(), info);
  }

  const FrameStateInfo* MakeFrameStateInfo(
      maglev::BuiltinContinuationDeoptFrame& maglev_frame) {
    FrameStateType type = maglev_frame.is_javascript()
                              ? FrameStateType::kJavaScriptBuiltinContinuation
                              : FrameStateType::kBuiltinContinuation;
    DCHECK_IMPLIES(
        maglev_frame.is_javascript(),
        Builtins::CallInterfaceDescriptorFor(maglev_frame.builtin_id())
                .GetRegisterParameterCount() ==
            JSTrampolineDescriptor::GetRegisterParameterCount());
    uint16_t parameter_count =
        static_cast<uint16_t>(maglev_frame.translation_height());
    Handle<SharedFunctionInfo> shared_info =
        GetSharedFunctionInfo(maglev_frame).object();
    constexpr int kLocalCount = 0;
    constexpr uint16_t kMaxArguments = 0;
    FrameStateFunctionInfo* info = graph_zone()->New<FrameStateFunctionInfo>(
        type, parameter_count, kMaxArguments, kLocalCount, shared_info,
        kNullMaybeHandle);

    return graph_zone()->New<FrameStateInfo>(
        Builtins::GetContinuationBytecodeOffset(maglev_frame.builtin_id()),
        OutputFrameStateCombine::Ignore(), info);
  }

  SharedFunctionInfoRef GetSharedFunctionInfo(
      const maglev::DeoptFrame& deopt_frame) {
    switch (deopt_frame.type()) {
      case maglev::DeoptFrame::FrameType::kInterpretedFrame:
        return deopt_frame.as_interpreted().unit().shared_function_info();
      case maglev::DeoptFrame::FrameType::kInlinedArgumentsFrame:
        return deopt_frame.as_inlined_arguments().unit().shared_function_info();
      case maglev::DeoptFrame::FrameType::kConstructInvokeStubFrame:
        return deopt_frame.as_construct_stub().unit().shared_function_info();
      case maglev::DeoptFrame::FrameType::kBuiltinContinuationFrame:
        return GetSharedFunctionInfo(*deopt_frame.parent());
    }
    UNREACHABLE();
  }

  enum class Sign { kSigned, kUnsigned };
  template <typename rep>
  V<Word32> ConvertCompare(maglev::Input LeftInput, maglev::Input RightInput,
                           ::Operation operation, Sign sign) {
    DCHECK_IMPLIES(
        (std::is_same_v<rep, Float64> || std::is_same_v<rep, Float32>),
        sign == Sign::kSigned);
    ComparisonOp::Kind kind;
    bool swap_inputs = false;
    switch (operation) {
      case ::Operation::kEqual:
      case ::Operation::kStrictEqual:
        kind = ComparisonOp::Kind::kEqual;
        break;
      case ::Operation::kLessThan:
        kind = sign == Sign::kSigned ? ComparisonOp::Kind::kSignedLessThan
                                     : ComparisonOp::Kind::kUnsignedLessThan;
        break;
      case ::Operation::kLessThanOrEqual:
        kind = sign == Sign::kSigned
                   ? ComparisonOp::Kind::kSignedLessThanOrEqual
                   : ComparisonOp::Kind::kUnsignedLessThanOrEqual;
        break;
      case ::Operation::kGreaterThan:
        kind = sign == Sign::kSigned ? ComparisonOp::Kind::kSignedLessThan
                                     : ComparisonOp::Kind::kUnsignedLessThan;
        swap_inputs = true;
        break;
      case ::Operation::kGreaterThanOrEqual:
        kind = sign == Sign::kSigned
                   ? ComparisonOp::Kind::kSignedLessThanOrEqual
                   : ComparisonOp::Kind::kUnsignedLessThanOrEqual;
        swap_inputs = true;
        break;
      default:
        UNREACHABLE();
    }
    V<rep> left = Map(LeftInput);
    V<rep> right = Map(RightInput);
    if (swap_inputs) std::swap(left, right);
    return __ Comparison(left, right, kind, V<rep>::rep);
  }

  V<Word32> ConvertInt32Compare(maglev::Input LeftInput,
                                maglev::Input RightInput,
                                maglev::AssertCondition condition,
                                bool* negate_result) {
    ComparisonOp::Kind kind;
    bool swap_inputs = false;
    switch (condition) {
      case maglev::AssertCondition::kEqual:
        kind = ComparisonOp::Kind::kEqual;
        break;
      case maglev::AssertCondition::kNotEqual:
        kind = ComparisonOp::Kind::kEqual;
        *negate_result = true;
        break;
      case maglev::AssertCondition::kLessThan:
        kind = ComparisonOp::Kind::kSignedLessThan;
        break;
      case maglev::AssertCondition::kLessThanEqual:
        kind = ComparisonOp::Kind::kSignedLessThanOrEqual;
        break;
      case maglev::AssertCondition::kGreaterThan:
        kind = ComparisonOp::Kind::kSignedLessThan;
        swap_inputs = true;
        break;
      case maglev::AssertCondition::kGreaterThanEqual:
        kind = ComparisonOp::Kind::kSignedLessThanOrEqual;
        swap_inputs = true;
        break;
      case maglev::AssertCondition::kUnsignedLessThan:
        kind = ComparisonOp::Kind::kUnsignedLessThan;
        break;
      case maglev::AssertCondition::kUnsignedLessThanEqual:
        kind = ComparisonOp::Kind::kUnsignedLessThanOrEqual;
        break;
      case maglev::AssertCondition::kUnsignedGreaterThan:
        kind = ComparisonOp::Kind::kUnsignedLessThan;
        swap_inputs = true;
        break;
      case maglev::AssertCondition::kUnsignedGreaterThanEqual:
        kind = ComparisonOp::Kind::kUnsignedLessThanOrEqual;
        swap_inputs = true;
        break;
    }
    V<Word32> left = Map(LeftInput);
    V<Word32> right = Map(RightInput);
    if (swap_inputs) std::swap(left, right);
    return __ Comparison(left, right, kind, WordRepresentation::Word32());
  }

  V<Word32> RootEqual(maglev::Input input, RootIndex root) {
    return __ RootEqual(Map(input), root, isolate_);
  }

  void DeoptIfInt32IsNotSmi(maglev::Input maglev_input,
                            V<EagerFrameState> frame_state,
                            const compiler::FeedbackSource& feedback) {
    return DeoptIfInt32IsNotSmi(Map<Word32>(maglev_input), frame_state,
                                feedback);
  }
  void DeoptIfInt32IsNotSmi(V<Word32> input, V<EagerFrameState> frame_state,
                            const compiler::FeedbackSource& feedback) {
    // TODO(dmercadier): is there no higher level way of doing this?
    V<Tuple<Word32, Word32>> add = __ Int32AddCheckOverflow(input, input);
    V<Word32> check = __ template Projection<1>(add);
    __ DeoptimizeIf(check, frame_state, DeoptimizeReason::kNotASmi, feedback);
  }

#ifdef DEBUG
  void AssertFloat64IsSmi(V<Float64> value) {
    // 1. Verify lossless conversion to Int32
    V<Word32> as_int32 = __ JSTruncateFloat64ToWord32(value);
    V<Float64> as_float64 = __ ChangeInt32ToFloat64(as_int32);
    __ Assert(__ Float64Equal(value, as_float64));

    // 2. Verify Smi range bounds (on 32-bit Smi architectures, step 1 already
    // guarantees the value fits in a Smi).
    if constexpr (SmiValuesAre31Bits()) {
      V<Tuple<Word32, Word32>> add =
          __ Int32AddCheckOverflow(as_int32, as_int32);
      V<Word32> overflow = __ template Projection<1>(add);
      __ Assert(__ Word32Equal(overflow, 0));
    }

    // 3. Verify not minus zero
    __ Assert(__ Word32Equal(__ Float64Is(value, NumericKind::kMinusZero), 0));
  }

  void AssertHoleyFloat64IsSmi(V<Float64> value) {
    // 1. Verify not hole NaN or undefined NaN
    __ Assert(__ Word32Equal(__ Float64IsUndefinedOrHole(value), 0));

    // 2. Verify Float64 Smi range bounds
    AssertFloat64IsSmi(value);
  }
#endif

  V<WordPtr> ConvertTypedArrayIndexForBoundsCheck(maglev::Input index_input,
                                                  maglev::Input length_input) {
    maglev::ValueNode* index_node = index_input.node();
    const auto* length_cst =
        length_input.node()->TryCast<maglev::IntPtrConstant>();
    bool can_zero_extend =
        index_node->GetStaticRange().min() >= 0 ||
        (length_cst != nullptr &&
         base::IsInRange(length_cst->value(), intptr_t{0}, intptr_t{kMaxInt}));
    return can_zero_extend ? __ ChangeUint32ToUintPtr(Map<Word32>(index_input))
                           : __ ChangeInt32ToIntPtr(Map<Word32>(index_input));
  }

  V<WordPtr> ConvertTypedArrayIndex(V<Word32> index) {
    // Reuse a dominating sign-extension if one already exists, so the bounds
    // check and element access share the same 64-bit extension and preserve
    // backend instruction fusion (e.g. sbfx/ldrsw).
    if constexpr (Is64()) {
      base::SmallVector<OperationStorageSlot, 32> storage;
      ChangeOp* sign_ext = CreateOperation<ChangeOp>(
          storage, index, ChangeOp::Kind::kSignExtend,
          ChangeOp::Assumption::kNoAssumption, RegisterRepresentation::Word32(),
          RegisterRepresentation::Word64());
      if (__ WillGVNOp(*sign_ext)) {
        return __ ChangeInt32ToIntPtr(index);
      }
    }
    return __ ChangeUint32ToUintPtr(index);
  }

  std::pair<V<WordPtr>, V<Object>> GetTypedArrayDataAndBasePointers(
      V<JSTypedArray> typed_array) {
    V<WordPtr> data_pointer = __ LoadField<WordPtr>(
        typed_array, AccessBuilder::ForJSTypedArrayExternalPointer());
    V<Object> base_pointer = __ LoadField<Object>(
        typed_array, AccessBuilder::ForJSTypedArrayBasePointer());
    return {data_pointer, base_pointer};
  }
  V<Untagged> BuildTypedArrayLoad(V<JSTypedArray> typed_array, V<Word32> index,
                                  ElementsKind kind) {
    auto [data_pointer, base_pointer] =
        GetTypedArrayDataAndBasePointers(typed_array);
    return __ LoadTypedElement(typed_array, base_pointer, data_pointer,
                               ConvertTypedArrayIndex(index),
                               GetArrayTypeFromElementsKind(kind));
  }

  V<Untagged> BuildConstantTypedArrayLoad(compiler::JSTypedArrayRef typed_array,
                                          V<Word32> index, ElementsKind kind) {
    // Using the 0 as the base pointer is fine, since the typed array is not on
    // the heap.
    DCHECK(!typed_array.is_on_heap());
    return __ LoadTypedElement(
        __ HeapConstant(typed_array.object()), __ SmiConstant(Smi::zero()),
        __ WordPtrConstant(reinterpret_cast<uintptr_t>(typed_array.data_ptr())),
        ConvertTypedArrayIndex(index), GetArrayTypeFromElementsKind(kind));
  }

  void BuildTypedArrayStore(V<JSTypedArray> typed_array, V<Word32> index,
                            V<Untagged> value, ElementsKind kind) {
    auto [data_pointer, base_pointer] =
        GetTypedArrayDataAndBasePointers(typed_array);
    __ StoreTypedElement(typed_array, base_pointer, data_pointer,
                         ConvertTypedArrayIndex(index), value,
                         GetArrayTypeFromElementsKind(kind));
  }

  void BuildConstantTypedArrayStore(compiler::JSTypedArrayRef typed_array,
                                    V<Word32> index, V<Untagged> value,
                                    ElementsKind kind) {
    // Using the 0 as the base pointer is fine, since the typed array is not on
    // the heap.
    DCHECK(!typed_array.is_on_heap());
    __ StoreTypedElement(
        __ HeapConstant(typed_array.object()), __ SmiConstant(Smi::zero()),
        __ WordPtrConstant(reinterpret_cast<uintptr_t>(typed_array.data_ptr())),
        ConvertTypedArrayIndex(index), value,
        GetArrayTypeFromElementsKind(kind));
  }

#ifdef V8_ENABLE_FP_PARAMS_IN_C_LINKAGE
  static constexpr bool kSupportsFpParamsInCLinkage = Is64();
#else
  static constexpr bool kSupportsFpParamsInCLinkage = false;
#endif

  V<Float64> ConvertFloat16RawBitsToFloat64(V<Word32> input) {
    if (SupportedOperations::float16_raw_bits_conversion()) {
      return __ ChangeFloat16RawBitsToFloat64(input);
    }
    auto sig = FixedSizeSignature<MachineType>::Returns(MachineType::Uint32())
                   .Params(MachineType::Uint32());
    V<Word32> float32_raw_bits = __ CallC<Word32>(
        &sig, ExternalReference::ieee754_fp16_raw_bits_to_fp32_raw_bits(),
        input, OpEffects());
    return __ ChangeFloat32ToFloat64(
        __ BitcastWord32ToFloat32(float32_raw_bits));
  }

  V<Word32> TruncateFloat64ToFloat16RawBits(V<Float64> input) {
    if (SupportedOperations::float16_raw_bits_conversion()) {
      return __ TruncateFloat64ToFloat16RawBits(input);
    }
    if constexpr (kSupportsFpParamsInCLinkage) {
      auto sig = FixedSizeSignature<MachineType>::Returns(MachineType::Uint32())
                     .Params(MachineType::Float64());
      return __ CallC<Word32>(
          &sig, ExternalReference::ieee754_fp64_to_fp16_raw_bits(), input,
          OpEffects());
    } else {
      auto sig = FixedSizeSignature<MachineType>::Returns(MachineType::Uint32())
                     .Params(MachineType::Uint32(), MachineType::Uint32());
      V<Word32> hi = __ Float64ExtractHighWord32(input);
      V<Word32> lo = __ Float64ExtractLowWord32(input);
      return __ CallC<Word32>(
          &sig,
          ExternalReference::
              ieee754_fp64_raw_bits_to_fp16_raw_bits_for_32bit_arch(),
          {hi, lo}, OpEffects());
    }
  }

  V<Float64> ConvertFloatElementToFloat64(V<Untagged> loaded,
                                          ExternalArrayType type) {
    switch (type) {
      case ExternalArrayType::kExternalFloat16Array:
        return ConvertFloat16RawBitsToFloat64(V<Word32>::Cast(loaded));
      case ExternalArrayType::kExternalFloat32Array:
        return __ ChangeFloat32ToFloat64(V<Float32>::Cast(loaded));
      case ExternalArrayType::kExternalFloat64Array:
        return V<Float64>::Cast(loaded);
      default:
        UNREACHABLE();
    }
  }
  V<Float64> ConvertFloatElementToFloat64(V<Untagged> loaded,
                                          ElementsKind kind) {
    return ConvertFloatElementToFloat64(loaded,
                                        GetArrayTypeFromElementsKind(kind));
  }

  V<Untagged> TruncateFloat64ToFloatElement(V<Float64> input,
                                            ExternalArrayType type) {
    switch (type) {
      case ExternalArrayType::kExternalFloat16Array:
        return TruncateFloat64ToFloat16RawBits(input);
      case ExternalArrayType::kExternalFloat32Array:
        return __ TruncateFloat64ToFloat32(input);
      case ExternalArrayType::kExternalFloat64Array:
        return input;
      default:
        UNREACHABLE();
    }
  }
  V<Untagged> TruncateFloat64ToFloatElement(V<Float64> input,
                                            ElementsKind kind) {
    return TruncateFloat64ToFloatElement(input,
                                         GetArrayTypeFromElementsKind(kind));
  }

  V<Number> Float64ToTagged(V<Float64> input) {
    return __ ConvertFloat64ToNumber(input,
                                     CheckForMinusZeroMode::kCheckForMinusZero);
  }

  V<HeapNumber> Float64ToHeapNumber(V<Float64> input) {
    return V<HeapNumber>::Cast(__ ConvertUntaggedToJSPrimitive(
        input, ConvertUntaggedToJSPrimitiveOp::JSPrimitiveKind::kHeapNumber,
        RegisterRepresentation::Float64(),
        ConvertUntaggedToJSPrimitiveOp::InputInterpretation::kDouble,
        CheckForMinusZeroMode::kCheckForMinusZero));
  }

  V<HeapNumberOrUndefined> HoleyFloat64ToHeapNumberOrUndefined(
      V<Float64> input) {
    return V<HeapNumberOrUndefined>::Cast(__ ConvertUntaggedToJSPrimitive(
        input,
        ConvertUntaggedToJSPrimitiveOp::JSPrimitiveKind::kHeapNumberOrUndefined,
        RegisterRepresentation::Float64(),
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
        ConvertUntaggedToJSPrimitiveOp::InputInterpretation::
            kDoubleOrUndefinedOrHole,
#else
        ConvertUntaggedToJSPrimitiveOp::InputInterpretation::kDoubleOrHole,
#endif  // V8_ENABLE_UNDEFINED_DOUBLE
        CheckForMinusZeroMode::kCheckForMinusZero));
  }

  V<NumberOrUndefined> HoleyFloat64ToTagged(V<Float64> input) {
    Label<NumberOrUndefined> done(this);
    // ConvertUntaggedToJSPrimitive cannot at the same time canonicalize smis
    // and handle holes. We thus manually insert a smi check here.
    IF (__ Float64IsSmi(input)) {
      V<Word32> as_int32 = __ TruncateFloat64ToInt32OverflowUndefined(input);
      V<Smi> as_smi = V<Smi>::Cast(__ ConvertUntaggedToJSPrimitive(
          as_int32, ConvertUntaggedToJSPrimitiveOp::JSPrimitiveKind::kSmi,
          RegisterRepresentation::Word32(),
          ConvertUntaggedToJSPrimitiveOp::InputInterpretation::kSigned,
          CheckForMinusZeroMode::kDontCheckForMinusZero));
      GOTO(done, as_smi);
    }
    V<NumberOrUndefined> as_obj = HoleyFloat64ToHeapNumberOrUndefined(input);
    GOTO(done, as_obj);
    BIND(done, result);
    return result;
  }

  void FixLoopPhis(maglev::BasicBlock* loop) {
    DCHECK(loop->is_loop());
    DCHECK(!__ generating_unreachable_operations());
    if (!loop->has_phi()) return;
    for (maglev::Phi* maglev_phi : *loop->phis()) {
      OpIndex phi_index = Map(maglev_phi);
      // Evaluate the backedge input before taking a reference to the
      // PendingLoopPhiOp, as emitting a constant may grow OperationBuffer.
      OpIndex backedge_input = Map(maglev_phi->backedge());
      PendingLoopPhiOp& pending_phi =
          __ output_graph().Get(phi_index).Cast<PendingLoopPhiOp>();
      __ output_graph().Replace<PhiOp>(
          phi_index, base::VectorOf({pending_phi.first(), backedge_input}),
          pending_phi.rep);
    }
  }

  RegisterRepresentation RegisterRepresentationFor(
      maglev::ValueRepresentation value_rep) {
    switch (value_rep) {
      case maglev::ValueRepresentation::kAnyTagged:
      case maglev::ValueRepresentation::kTaggedSigned:
      case maglev::ValueRepresentation::kTaggedPointer:
        return RegisterRepresentation::Tagged();
      case maglev::ValueRepresentation::kInt32:
      case maglev::ValueRepresentation::kUint32:
        return RegisterRepresentation::Word32();
      case maglev::ValueRepresentation::kFloat64:
      case maglev::ValueRepresentation::kHoleyFloat64:
        return RegisterRepresentation::Float64();
      case maglev::ValueRepresentation::kIntPtr:
      case maglev::ValueRepresentation::kRawPtr:
        return RegisterRepresentation::WordPtr();
      case maglev::ValueRepresentation::kNone:
        UNREACHABLE();
    }
    UNREACHABLE();
  }

  // TODO(dmercadier): Using a Branch would open more optimization opportunities
  // for BranchElimination compared to using a Select. However, in most cases,
  // Maglev should avoid materializing JS booleans, so there is a good chance
  // that it we actually need to do it, it's because we have to, and
  // BranchElimination probably cannot help. Thus, using a Select rather than a
  // Branch leads to smaller graphs, which is generally beneficial. Still, once
  // the graph builder is finished, we should evaluate whether Select or Branch
  // is the best choice here.
  V<Boolean> ConvertWord32ToJSBool(V<Word32> b, bool flip = false) {
    V<Boolean> true_idx = __ HeapConstant(local_factory_->true_value());
    V<Boolean> false_idx = __ HeapConstant(local_factory_->false_value());
    if (flip) std::swap(true_idx, false_idx);
    return __ Select(b, true_idx, false_idx, RegisterRepresentation::Tagged(),
                     BranchHint::kNone, SelectOp::Implementation::kForceBranch);
  }

  V<Boolean> ConvertWord64ToJSBool(V<Word64> b, bool flip = false) {
    V<Boolean> true_idx = __ HeapConstant(local_factory_->true_value());
    V<Boolean> false_idx = __ HeapConstant(local_factory_->false_value());
    if (flip) std::swap(true_idx, false_idx);
    return __ Select(__ Word64Equal(b, 0), false_idx, true_idx,
                     RegisterRepresentation::Tagged(), BranchHint::kNone,
                     SelectOp::Implementation::kForceBranch);
  }

  V<Boolean> ConvertWordPtrToJSBool(V<WordPtr> b, bool flip = false) {
    V<Boolean> true_idx = __ HeapConstant(local_factory_->true_value());
    V<Boolean> false_idx = __ HeapConstant(local_factory_->false_value());
    if (flip) std::swap(true_idx, false_idx);
    return __ Select(__ WordPtrEqual(b, 0), false_idx, true_idx,
                     RegisterRepresentation::Tagged(), BranchHint::kNone,
                     SelectOp::Implementation::kForceBranch);
  }

  // This function corresponds to MaglevAssembler::ToBoolean.
  V<Word32> ToBit(
      maglev::Input input,
      TruncateJSPrimitiveToUntaggedOp::InputAssumptions assumptions) {
    // TODO(dmercadier): {input} in Maglev is of type Object (like, any
    // HeapObject or Smi). However, the implementation of ToBoolean in Maglev is
    // identical to the lowering of TruncateJSPrimitiveToUntaggedOp(kBit) in
    // Turboshaft (which is done in MachineLoweringReducer), so we're using
    // TruncateJSPrimitiveToUntaggedOp with a non-JSPrimitive input (but it
    // still works). We should avoid doing this to avoid any confusion. Renaming
    // TruncateJSPrimitiveToUntagged to TruncateObjectToUntagged might be the
    // proper fix, in particular because it seems that the Turbofan input to
    // this operation is indeed an Object rather than a JSPrimitive (since
    // we use this operation in the regular TF->TS graph builder to translate
    // TruncateTaggedToBit and TruncateTaggedPointerToBit).
    return V<Word32>::Cast(__ TruncateJSPrimitiveToUntagged(
        Map(input.node()), TruncateJSPrimitiveToUntaggedOp::UntaggedKind::kBit,
        assumptions));
  }

  // Converts a Float64 to a Word32 boolean, correctly producing 0 for NaN, by
  // relying on the fact that "0.0 < abs(x)" is only false for NaN and 0.
  V<Word32> Float64ToBit(V<Float64> input) {
    return __ Float64LessThan(0.0, __ Float64Abs(input));
  }

  LazyDeoptOnThrow ShouldLazyDeoptOnThrow(maglev::NodeBase* node) {
    if (!node->properties().can_throw()) return LazyDeoptOnThrow{false};
    const maglev::ExceptionHandlerInfo* info = node->exception_handler_info();
    if (info->ShouldLazyDeopt()) return LazyDeoptOnThrow{true};
    return LazyDeoptOnThrow{false};
  }

  class ThrowingScope {
    // In Maglev, exception handlers have no predecessors, and their Phis are a
    // bit special: they all correspond to interpreter registers, and get
    // eventually initialized with the value that their predecessors have for
    // the corresponding interpreter registers.

    // In Turboshaft, exception handlers have predecessors and contain regular
    // phis. Creating a ThrowingScope takes care of recording in Variables
    // the current value of interpreter registers (right before emitting a node
    // that can throw), and sets the current_catch_block of the Assembler.
    // Throwing operations that are emitted while the scope is active will
    // automatically be wired to the catch handler. Then, when calling
    // Process(Phi) on exception phis (= when processing the catch handler),
    // these Phis will be mapped to the Variable corresponding to their owning
    // intepreter register.

   public:
    ThrowingScope(GraphBuildingNodeProcessor* builder,
                  maglev::NodeBase* throwing_node)
        : builder_(*builder) {
      DCHECK_EQ(__ current_catch_block(), nullptr);
      if (!throwing_node->properties().can_throw()) return;
      const maglev::ExceptionHandlerInfo* handler_info =
          throwing_node->exception_handler_info();
      if (!handler_info->HasExceptionHandler() ||
          handler_info->ShouldLazyDeopt()) {
        return;
      }

      catch_block_ = handler_info->catch_block();

      __ set_current_catch_block(builder_.Map(catch_block_));

      // We now need to prepare recording the inputs for the exception phis of
      // the catch handler.

      if (!catch_block_->has_phi()) {
        // Catch handler doesn't have any Phis, no need to do anything else.
        return;
      }

      const maglev::InterpretedDeoptFrame& interpreted_frame =
          throwing_node->lazy_deopt_info()->GetFrameForExceptionHandler(
              handler_info);
      const maglev::CompactInterpreterFrameState* compact_frame =
          interpreted_frame.frame_state();
      const maglev::MaglevCompilationUnit& maglev_unit =
          interpreted_frame.unit();

      builder_.IterCatchHandlerPhis(
          catch_block_, [this, compact_frame, maglev_unit](
                            interpreter::Register owner, Variable) {
            DCHECK_NE(owner, interpreter::Register::virtual_accumulator());

            const maglev::ValueNode* maglev_value =
                compact_frame->GetValueOf(owner, maglev_unit);
            DCHECK_NOT_NULL(maglev_value);

            maglev_value = maglev_value->UnwrapAliases();

            if (const maglev::VirtualObject* vobj =
                    maglev_value->TryCast<maglev::VirtualObject>()) {
              maglev_value = vobj->allocation();
            }

            DCHECK(!maglev_value->Is<maglev::Identity>());
            DCHECK(!maglev_value->Is<maglev::VirtualObject>());
            // Record the Maglev node (rather than its Turboshaft OpIndex): the
            // OpIndex can be shared by nodes of distinct representations, but
            // the Maglev node uniquely determines the representation used to
            // re-tag the exception phi. The phi's Turboshaft value is set
            // later, when binding the catch handler, in InsertTaggingForPhis.
            __ SetExceptionPhiInput(owner, maglev_value);
          });
    }

    ~ThrowingScope() {
      // Resetting the catch handler. It is always set on a case-by-case basis
      // before emitting a throwing node, so there is no need to "reset the
      // previous catch handler" or something like that, since there is no
      // previous handler (there is a DCHECK in the ThrowingScope constructor
      // checking that the current_catch_block is indeed nullptr when the scope
      // is created).
      __ set_current_catch_block(nullptr);
    }

   private:
    GraphBuildingNodeProcessor::AssemblerT& Asm() { return builder_.Asm(); }
    GraphBuildingNodeProcessor& builder_;
    const maglev::BasicBlock* catch_block_ = nullptr;
  };

  class NoThrowingScopeRequired {
   public:
    explicit NoThrowingScopeRequired(maglev::NodeBase* node) {
      // If this DCHECK fails, then the caller should instead use a
      // ThrowingScope. Additionally, all of the calls it contains should
      // explicitely pass LazyDeoptOnThrow.
      DCHECK(!node->properties().can_throw());
    }
  };

  template <typename Function>
  void IterCatchHandlerPhis(const maglev::BasicBlock* catch_block,
                            Function&& callback) {
    DCHECK_NOT_NULL(catch_block);
    DCHECK(catch_block->has_phi());
    for (auto phi : *catch_block->phis()) {
      DCHECK(phi->is_exception_phi());
      interpreter::Register owner = phi->owner();
      if (owner == interpreter::Register::virtual_accumulator()) {
        // The accumulator exception phi corresponds to the exception object
        // rather than whatever value the accumulator contained before the
        // throwing operation. We don't need to iterate here, since there is
        // special handling when processing Phis to use `catch_block_begin_`
        // for it instead of a Variable.
        continue;
      }

      auto it = regs_to_vars_.find(owner.index());
      Variable var;
      if (it == regs_to_vars_.end()) {
        // We use a LoopInvariantVariable: if loop phis were needed, then the
        // Maglev value would already be a loop Phi, and we wouldn't need
        // Turboshaft to automatically insert a loop phi.
        var = __ NewLoopInvariantVariable(RegisterRepresentation::Tagged());
        regs_to_vars_.insert({owner.index(), var});
      } else {
        var = it->second;
      }

      callback(owner, var);
    }
  }

  V<Any> MapPhiConstantInput(const maglev::BasicBlock* pred,
                             const maglev::NodeBase* node) {
    DCHECK(maglev::IsConstantNode(node->opcode()));
    V<Any> result = phi_constant_mapping_.at({pred, node});
    CHECK(result.valid());
    return result;
  }

  OpIndex MapPhiInput(const maglev::Input input, const maglev::BasicBlock* pred,
                      int input_index) {
    return MapPhiInput(input.node(), pred, input_index);
  }
  OpIndex MapPhiInput(const maglev::NodeBase* node,
                      const maglev::BasicBlock* pred, int input_index) {
    if (V8_UNLIKELY(node == maglev_generator_context_node_)) {
      OpIndex generator_context = __ GetVariable(generator_context_);
      if (__ current_block()->Contains(generator_context)) {
        DCHECK(!__ current_block()->IsLoop());
        DCHECK(__ output_graph().Get(generator_context).Is<PhiOp>());
        // If {generator_context} is a Phi defined in the current block and it's
        // used as input for another Phi, then we need to use it's value from
        // the correct predecessor, since a Phi can't be an input to another Phi
        // in the same block.
        return __ GetPredecessorValue(generator_context_, input_index);
      }
      return generator_context;
    }
    if (maglev::IsConstantNode(node->opcode())) {
      return MapPhiConstantInput(pred, node);
    }
    return Map(node);
  }

  template <typename T>
  V<T> Map(const maglev::Input input) {
    return V<T>::Cast(Map(input.node()));
  }
  OpIndex Map(const maglev::Input input) { return Map(input.node()); }
  OpIndex Map(const maglev::NodeBase* node) {
    if (__ generating_unreachable_operations()) {
      return OpIndex::Invalid();
    }
    if (V8_UNLIKELY(node == maglev_generator_context_node_)) {
      return __ GetVariable(generator_context_);
    }
    if (maglev::IsConstantNode(node->opcode())) {
      return EmitConstant(node);
    }
    auto it = node_mapping_.find(node);
    CHECK(it != node_mapping_.end() && it->second.valid());
    return it->second;
  }
  Block* Map(const maglev::BasicBlock* block) {
    Block* ts_block = block_mapping_[block->id()];
    DCHECK_NOT_NULL(ts_block);
    return ts_block;
  }

  void SetMap(maglev::NodeBase* node, V<Any> idx) {
    if (__ generating_unreachable_operations()) return;
    DCHECK(idx.valid());
    DCHECK_EQ(__ output_graph().Get(idx).outputs_rep().size(), 1);
    node_mapping_.insert_or_assign(node, idx);
  }

  void SetMapMaybeMultiReturn(maglev::NodeBase* node, V<Any> idx) {
    const Operation& op = __ output_graph().Get(idx);
    if (const MakeTupleOp* tuple = op.TryCast<MakeTupleOp>()) {
      // If the call returned multiple values, then in Maglev, {node} is
      // used as the 1st returned value, and a GetSecondReturnedValue node is
      // used to access the 2nd value. We thus call `SetMap` with the 1st
      // projection of the call, and record the 2nd projection in
      // {second_return_value_}, which we'll use when translating
      // GetSecondReturnedValue.
      DCHECK_EQ(tuple->input_count, 2);
      SetMap(node, tuple->input(0));
      second_return_value_ = tuple->input<Object>(1);
    } else {
      SetMap(node, idx);
    }
  }

  V<NativeContext> native_context() {
    DCHECK(native_context_.valid());
    return native_context_;
  }

  PipelineData* data_;
  Zone* temp_zone_;
  Isolate* isolate_ = data_->isolate();
  LocalIsolate* local_isolate_ = isolate_->AsLocalIsolate();
  JSHeapBroker* broker_ = data_->broker();
  LocalFactory* local_factory_ = local_isolate_->factory();
  AssemblerT assembler_;
  maglev::MaglevCompilationUnit* maglev_compilation_unit_;
  ZoneAbslFlatHashMap<const maglev::NodeBase*, OpIndex> node_mapping_;
  ZoneAbslFlatHashMap<
      std::pair<const maglev::BasicBlock*, const maglev::NodeBase*>, V<Any>>
      phi_constant_mapping_;
  base::Vector<Block*> block_mapping_;
  ZoneAbslFlatHashMap<int, Variable> regs_to_vars_;

  V<HeapObject> undefined_value_;

  // The {deduplicator_} is used when building frame states containing escaped
  // objects. It could be a local object in `BuildFrameState`, but it's instead
  // defined here to recycle its memory.
  Deduplicator deduplicator_;

  // In Turboshaft, exception blocks start with a CatchBlockBegin. In Maglev,
  // there is no such operation, and the exception is instead populated into the
  // accumulator by the throwing code, and is then loaded in Maglev through an
  // exception phi. When emitting a Turboshaft exception block, we thus store
  // the CatchBlockBegin in {catch_block_begin_}, which we then use when trying
  // to map the exception phi corresponding to the accumulator.
  V<Object> catch_block_begin_ = V<Object>::Invalid();

  // Maglev generator loops can be entered through resume jumps that bypass
  // their header, while a Turboshaft loop should only have a single forward
  // edge. For those loops we create an additional Turboshaft block before
  // (which we record in {loop_single_edge_predecessors_}), and jumps to the
  // loop will instead go to this additional block, which will become the only
  // forward predecessor of the loop.
  ZoneUnorderedMap<const maglev::BasicBlock*, Block*>
      loop_single_edge_predecessors_;
  // When we create an additional loop predecessor for such loops, we store the
  // newly created phis in {loop_phis_first_input_}, so that we can then use
  // them as the first input of the original loop phis.
  // {loop_phis_first_input_index_} is used as an index in
  // {loop_phis_first_input_} in VisitPhi so that we know where to find the
  // first input for the current loop phi.
  base::SmallVector<OpIndex, 16> loop_phis_first_input_;
  int loop_phis_first_input_index_ = -1;

  // Magle doesn't have projections. Instead, after nodes that return multiple
  // values (currently, only maglev::ForInPrepare and maglev::CallBuiltin for
  // some builtins), Maglev inserts a GetSecondReturnedValue node, which
  // basically just binds kReturnRegister1 to a ValueNode. In the
  // Maglev->Turboshaft translation, when we emit a builtin call with multiple
  // return values, we set {second_return_value_} to the 2nd projection, and
  // then use it when translating GetSecondReturnedValue.
  V<Object> second_return_value_ = V<Object>::Invalid();

  GeneratorAnalyzer generator_analyzer_;
  static constexpr int kDefaultSwitchVarValue = -1;
  // {is_visiting_generator_main_switch_} is true if the function is a resumable
  // generator, and the current input block is the main dispatch switch for
  // resuming the generator.
  bool is_visiting_generator_main_switch_ = false;
  // {on_generator_switch_loop_} is true if the current input block is a loop
  // that used to be bypassed by generator resumes, and thus that needs a
  // secondary generator dispatch switch.
  bool on_generator_switch_loop_ = false;
  // {header_switch_input_} is the value on which secondary generator switches
  // should switch.
  Variable header_switch_input_;
  // When secondary dispatch switches for generators are created,
  // {loop_default_generator_value_} is used as the default inputs for
  // {header_switch_input_} for edges that weren't manually inserted in the
  // translation for generators.
  V<Word32> loop_default_generator_value_ = V<Word32>::Invalid();
  // If the main generator switch bypasses some loop headers, we'll need to
  // add an additional predecessor to these loop headers to get rid of the
  // bypass. If we do so, we'll need a dummy input for the loop Phis, which
  // we create here.
  V<Object> dummy_object_input_ = V<Object>::Invalid();
  V<Word32> dummy_word32_input_ = V<Word32>::Invalid();
  V<Word64> dummy_word64_input_ = V<Word64>::Invalid();
  V<Float64> dummy_float64_input_ = V<Float64>::Invalid();
  // {maglev_generator_context_node_} is the 1st Maglev node that load the
  // context from the generator. Because of the removal of loop header bypasses,
  // we can end up using this node in place that's not dominated by the block
  // defining this node. To fix this problem, when loading the context from the
  // generator for the 1st time, we set {generator_context_}, and in `Map`, we
  // always check whether we're trying to get the generator context (=
  // {maglev_generator_context_node_}): if so, then we get the value from
  // {generator_context_} instead. Note that {generator_context_} is initialized
  // with a dummy value (NoContextConstant) so that valid Phis get inserted
  // where needed, but by construction, we'll never actually use this dummy
  // value.
  maglev::NodeBase* maglev_generator_context_node_ = nullptr;
  Variable generator_context_;

  struct GeneratorSplitEdge {
    Block* pre_loop_dst;
    Block* inside_loop_target;
    int switch_value;
  };
  std::unordered_map<const maglev::BasicBlock*, std::vector<GeneratorSplitEdge>>
      pre_loop_generator_blocks_;

  V<NativeContext> native_context_ = V<NativeContext>::Invalid();
  V<Object> new_target_param_ = V<Object>::Invalid();
  base::SmallVector<int, 16> predecessor_permutation_;

  std::optional<BailoutReason>* bailout_;
};

// A wrapper around GraphBuildingNodeProcessor that takes care of
//  - skipping nodes when we are in Unreachable code.
//  - recording source positions.
class NodeProcessorBase : public GraphBuildingNodeProcessor {
 public:
  using GraphBuildingNodeProcessor::GraphBuildingNodeProcessor;

  NodeProcessorBase(PipelineData* data, Graph& graph, Zone* temp_zone,
                    maglev::MaglevCompilationUnit* maglev_compilation_unit,
                    std::optional<BailoutReason>* bailout)
      : GraphBuildingNodeProcessor(data, graph, temp_zone,
                                   maglev_compilation_unit, bailout),
        graph_(graph),
        data_(data),
        maglev_compilation_unit_(maglev_compilation_unit) {}

  maglev::ProcessResult Process(maglev::NodeBase* node,
                                const maglev::ProcessingState& state) {
    if (maglev::IsConstantNode(node->opcode())) {
      // Constants are emitted lazily at their use sites in Map() (and right
      // before Jump for forward Phi inputs).
      return maglev::ProcessResult::kContinue;
    }
    TRACE("> " << maglev::PrintNodeLabel(node) << " : "
               << maglev::PrintNode(node));

    if (GraphBuildingNodeProcessor::Asm().generating_unreachable_operations()) {
      // It doesn't matter much whether we return kRemove or kContinue here,
      // since we'll be done with the Maglev graph anyway once this phase is
      // over. Maglev currently doesn't support kRemove for control nodes, so we
      // just return kContinue for simplicity.
      TRACE("skipped (unreachable)");
      return maglev::ProcessResult::kContinue;
    }

    if (data_->node_origins() &&
        maglev_compilation_unit_->has_graph_labeller()) {
      int maglev_id = maglev_compilation_unit_->graph_labeller()->NodeId(node);
      DCHECK_GE(maglev_id, 0);
      GraphBuildingNodeProcessor::Asm().SetCurrentOrigin(
          OpIndex::EncodeExternalId(maglev_id));
    }

    OpIndex end_index_before = graph_.EndIndex();
    maglev::ProcessResult result = maglev::detail::DispatchNodeBase(
        static_cast<GraphBuildingNodeProcessor&>(*this), node, state);
    DCHECK_IMPLIES(result == maglev::ProcessResult::kContinue &&
                       !GraphBuildingNodeProcessor::Asm()
                            .generating_unreachable_operations() &&
                       maglev::IsValueNode(node->opcode()),
                   IsMapped(node));

    // Recording the SourcePositions of the OpIndex that were just created.
    SourcePosition source =
        maglev::GetCurrentGraphLabeller()->GetNodeProvenance(node).position;
    for (OpIndex idx = end_index_before; idx != graph_.EndIndex();
         idx = graph_.NextIndex(idx)) {
      graph_.source_positions()[idx] = source;
    }

    return result;
  }

 private:
  Graph& graph_;
  PipelineData* data_;
  maglev::MaglevCompilationUnit* maglev_compilation_unit_;
};

std::optional<BailoutReason> TurbolevGraphBuildingPhase::Run(
    PipelineData* data, Zone* temp_zone, maglev::Graph* maglev_graph) {
  JSHeapBroker* broker = data->broker();
  UnparkedScopeIfNeeded unparked_scope(broker);

  std::optional<BailoutReason> bailout;
  maglev::GraphProcessor<NodeProcessorBase> builder(
      data, data->graph(), temp_zone,
      maglev_graph->compilation_info()->toplevel_compilation_unit(), &bailout);
  builder.ProcessGraph(maglev_graph);

  // Copying {inlined_functions} from Maglev to Turboshaft.
  for (OptimizedCompilationInfo::InlinedFunctionHolder holder :
       maglev_graph->inlined_functions()) {
    data->info()->inlined_functions().push_back(holder);
  }

  if (data->node_origins()) {
    // Decode and record Maglev node origins for Turboshaft operations.
    for (OpIndex index : data->graph().AllOperationIndices()) {
      OpIndex origin = data->graph().operation_origins()[index];
      if (origin.valid() && origin.IsExternalId()) {
        data->node_origins()->SetNodeOrigin(
            index.id(), origin.DecodeExternalId(),
            data->node_origins()->previous_phase_name());
      }
    }
  }

  if (V8_UNLIKELY(bailout.has_value() &&
                  (v8_flags.trace_turbo || v8_flags.trace_turbo_graph))) {
    // If we've bailed out, then we've probably left the graph in some kind of
    // invalid state. We Reset it now, so that --trace-turbo doesn't try to
    // print an invalid graph.
    data->graph().Reset();
  }

  return bailout;
}

#include "src/compiler/turboshaft/undef-assembler-macros.inc"

}  // namespace v8::internal::compiler::turboshaft
