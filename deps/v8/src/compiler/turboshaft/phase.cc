// Copyright 2023 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/compiler/turboshaft/phase.h"

#include "src/codegen/optimized-compilation-info.h"
#include "src/compiler/backend/code-generator.h"
#include "src/compiler/backend/instruction.h"
#include "src/compiler/backend/register-allocator.h"
#include "src/compiler/frame.h"
#include "src/compiler/js-heap-broker.h"
#include "src/compiler/linkage.h"
#include "src/compiler/node-origin-table.h"
#include "src/compiler/osr.h"
#include "src/compiler/turbofan-graph-visualizer.h"
#include "src/compiler/turboshaft/graph-visualizer.h"
#include "src/diagnostics/code-tracer.h"
#include "src/flags/flags.h"
#include "src/utils/ostreams.h"
#ifdef V8_ENABLE_WEBASSEMBLY
#include "src/wasm/wasm-engine.h"
#endif

namespace v8::internal::compiler::turboshaft {

namespace detail {
CodegenComponent::CodegenComponent(ZoneStats* zone_stats)
    : ComponentWithZone<kCodegenZoneName>(zone_stats) {}
CodegenComponent::~CodegenComponent() = default;
}  // namespace detail

PipelineData::PipelineData(ZoneStats* zone_stats,
                           TurboshaftPipelineKind pipeline_kind,
                           Isolate* isolate, OptimizedCompilationInfo* info,
                           const AssemblerOptions& assembler_options,
                           int start_source_position)
    : zone_stats_(zone_stats),
      compilation_zone_(zone_stats, kCompilationZoneName),
      pipeline_kind_(pipeline_kind),
      isolate_(isolate),
      info_(info),
      debug_name_(info_ ? info_->GetDebugName() : std::unique_ptr<char[]>{}),
      start_source_position_(start_source_position),
      assembler_options_(assembler_options) {
#if V8_ENABLE_WEBASSEMBLY
  if (info != nullptr) {
    DCHECK_EQ(assembler_options_.is_wasm,
              info->IsWasm() || info->IsWasmBuiltin());
  }
#endif
}

PipelineData::~PipelineData() = default;

void PipelineData::InitializeGraphComponent(
    SourcePositionTable* source_positions, Graph::Origin origin) {
  DCHECK(!graph_component_.has_value());
  graph_component_.emplace(zone_stats_);
  auto& zone = graph_component_->zone;
  graph_component_->graph = zone.New<Graph>(zone, origin);
  graph_component_->source_positions =
      GraphComponent::Pointer<SourcePositionTable>(source_positions);
  if (info_ && info_->trace_turbo_json()) {
    graph_component_->node_origins = zone.New<NodeOriginTable>(zone);
  }
}

void PipelineData::InitializeGraphComponentWithGraphZone(
    ZoneWithName<kGraphZoneName> graph_zone,
    ZoneWithNamePointer<SourcePositionTable, kGraphZoneName> source_positions,
    ZoneWithNamePointer<NodeOriginTable, kGraphZoneName> node_origins,
    Graph::Origin origin) {
  DCHECK(!graph_component_.has_value());
  graph_component_.emplace(std::move(graph_zone));
  auto& zone = graph_component_->zone;
  graph_component_->graph = zone.New<Graph>(zone, origin);
  graph_component_->source_positions = source_positions;
  graph_component_->node_origins = node_origins;
  if (!graph_component_->node_origins && info_ && info_->trace_turbo_json()) {
    graph_component_->node_origins = zone.New<NodeOriginTable>(zone);
  }
}

void PipelineData::InitializeCodeGenerator(Linkage* linkage) {
  DCHECK(codegen_component_.has_value());
  CodegenComponent& cg = *codegen_component_;
  DCHECK_NULL(codegen_component_->code_generator);
#if V8_ENABLE_WEBASSEMBLY
  DCHECK_EQ(assembler_options_.is_wasm,
            info()->IsWasm() || info()->IsWasmBuiltin());
#endif
  std::optional<OsrHelper> osr_helper;
  if (cg.osr_helper) osr_helper = *cg.osr_helper;
  cg.code_generator = std::make_unique<CodeGenerator>(
      cg.zone, cg.frame, linkage, sequence(), info_, isolate_,
      std::move(osr_helper), start_source_position_, cg.jump_optimization_info,
      assembler_options_, info_->builtin(), cg.max_unoptimized_frame_height,
      cg.max_pushed_argument_count,
      v8_flags.trace_turbo_stack_accesses ? debug_name_.get() : nullptr);
}

void PipelineData::InitializeInstructionComponent(
    const CallDescriptor* call_descriptor) {
  DCHECK(!instruction_component_.has_value());
  instruction_component_.emplace(zone_stats());
  auto& zone = instruction_component_->zone;
  InstructionBlocks* instruction_blocks =
      InstructionSequence::InstructionBlocksFor(zone, graph());
  instruction_component_->sequence =
      zone.New<InstructionSequence>(isolate(), zone, instruction_blocks);
  if (call_descriptor && call_descriptor->RequiresFrameAsIncoming()) {
    instruction_component_->sequence->instruction_blocks()[0]
        ->mark_needs_frame();
  } else {
    DCHECK(call_descriptor->CalleeSavedFPRegisters().is_empty());
  }
}

void PipelineData::InitializeFrameData(CallDescriptor* call_descriptor) {
  DCHECK(codegen_component_.has_value());
  DCHECK_NULL(codegen_component_->frame);
  int fixed_frame_size = 0;
  if (call_descriptor != nullptr) {
    fixed_frame_size =
        call_descriptor->CalculateFixedFrameSize(info()->code_kind());
  }
  codegen_component_->frame = codegen_component_->zone.New<Frame>(
      fixed_frame_size, codegen_component_->zone);
  if (codegen_component_->osr_helper) {
    codegen_component_->osr_helper->SetupFrame(codegen_component_->frame);
  }
}

void PipelineData::InitializeRegisterComponent(
    const RegisterConfiguration* config) {
  DCHECK(!register_component_.has_value());
  register_component_.emplace(zone_stats());
  auto& zone = register_component_->zone;
  register_component_->allocation_data = zone.New<RegisterAllocationData>(
      config, zone, frame(), sequence(), &info()->tick_counter(),
      debug_name_.get());
}

AccountingAllocator* PipelineData::allocator() const {
  if (isolate_) return isolate_->allocator();
#ifdef V8_ENABLE_WEBASSEMBLY
  if (auto e = wasm::GetWasmEngine()) {
    return e->allocator();
  }
#endif
  return nullptr;
}

void PrintTurboshaftGraph(PipelineData* data, CodeTracer* code_tracer,
                          const char* phase_name) {
  if (data->info()->trace_turbo_json()) {
    UnparkedScopeIfNeeded scope(data->broker());
    AllowHandleDereference allow_deref;
    turboshaft::Graph& graph = data->graph();

    TurboJsonFile json_of(data->info(), std::ios_base::app);
    Zone temp_zone{data->allocator(), "PrintTurboshaftGraph"};
    PrintTurboshaftGraphForTurbolizer(json_of, graph, phase_name,
                                      data->node_origins(), &temp_zone);
  }

  if (data->info()->trace_turbo_graph()) {
    DCHECK(code_tracer);
    UnparkedScopeIfNeeded scope(data->broker());
    AllowHandleDereference allow_deref;

    CodeTracer::StreamScope tracing_scope(code_tracer);
    tracing_scope.stream() << "\n----- " << phase_name << " -----\n"
                           << data->graph();
  }
}

void PrintTurboshaftGraphForTurbolizer(std::ofstream& stream,
                                       const Graph& graph,
                                       const char* phase_name,
                                       NodeOriginTable* node_origins,
                                       Zone* temp_zone) {
  stream << "{\"name\":\"" << phase_name
         << "\",\"type\":\"turboshaft_graph\",\"data\":"
         << AsJSON(graph, node_origins, temp_zone) << "},\n";

  PrintTurboshaftCustomDataPerOperation(
      stream, "Properties", graph,
      [](std::ostream& stream, const turboshaft::Graph& graph,
         turboshaft::OpIndex index) -> bool {
        const auto& op = graph.Get(index);
        op.PrintOptions(stream);
        return true;
      });
  PrintTurboshaftCustomDataPerOperation(
      stream, "Types", graph,
      [](std::ostream& stream, const turboshaft::Graph& graph,
         turboshaft::OpIndex index) -> bool {
        turboshaft::Type type = graph.operation_types()[index];
        if (!type.IsInvalid()) {
          type.PrintTo(stream);
          return true;
        }
        return false;
      });
  PrintTurboshaftCustomDataPerOperation(
      stream, "Representations", graph,
      [](std::ostream& stream, const turboshaft::Graph& graph,
         turboshaft::OpIndex index) -> bool {
        const Operation& op = graph.Get(index);
        stream << PrintCollection(op.outputs_rep());
        return true;
      });
  PrintTurboshaftCustomDataPerOperation(
      stream, "Use Count (saturated)", graph,
      [](std::ostream& stream, const turboshaft::Graph& graph,
         turboshaft::OpIndex index) -> bool {
        stream << static_cast<int>(
            graph.Get(index).saturated_use_count.GetMaybeSaturated());
        return true;
      });
#ifdef DEBUG
  PrintTurboshaftCustomDataPerBlock(
      stream, "Type Refinements", graph,
      [](std::ostream& stream, const turboshaft::Graph& graph,
         turboshaft::BlockIndex index) -> bool {
        const std::vector<std::pair<turboshaft::OpIndex, turboshaft::Type>>&
            refinements = graph.block_type_refinement()[index];
        if (refinements.empty()) return false;
        stream << "\n";
        for (const auto& [op, type] : refinements) {
          stream << op << " : " << type << "\n";
        }
        return true;
      });
#endif  // DEBUG
}

CodeTracer* PipelineData::GetCodeTracer() const {
#if V8_ENABLE_WEBASSEMBLY
  if (info_->IsWasm() || info_->IsWasmBuiltin()) {
    return wasm::GetWasmEngine()->GetCodeTracer();
  }
#endif  // V8_ENABLE_WEBASSEMBLY
  DCHECK_NOT_NULL(isolate_);
  return isolate_->GetCodeTracer();
}

}  // namespace v8::internal::compiler::turboshaft
