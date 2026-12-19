// Copyright 2022 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/maglev/maglev-compilation-info.h"

#include <utility>

#include "src/codegen/compiler.h"
#include "src/compiler/compilation-dependencies.h"
#include "src/compiler/js-heap-broker.h"
#include "src/execution/isolate.h"
#include "src/flags/flags.h"
#include "src/handles/persistent-handles.h"
#ifdef V8_ENABLE_MAGLEV
#include "src/maglev/maglev-code-generator.h"
#include "src/maglev/maglev-concurrent-dispatcher.h"
#endif
#include "src/maglev/maglev-compilation-unit.h"
#include "src/maglev/maglev-graph-labeller.h"
#include "src/objects/js-function-inl.h"
#include "src/objects/shared-function-info.h"
#include "src/utils/identity-map.h"

namespace v8 {
namespace internal {
namespace maglev {

namespace {

constexpr char kMaglevZoneName[] = "maglev-compilation-job-zone";

class V8_NODISCARD MaglevCompilationHandleScope final {
 public:
  MaglevCompilationHandleScope(Isolate* isolate,
                               maglev::MaglevCompilationInfo* info)
      : info_(info), persistent_(isolate) {
    info->ReopenAndCanonicalizeHandlesInNewScope(isolate);
  }

  ~MaglevCompilationHandleScope() {
    info_->set_persistent_handles(persistent_.Detach());
  }

 private:
  maglev::MaglevCompilationInfo* const info_;
  PersistentHandlesScope persistent_;
};

static bool SpecializeToFunctionContext(Isolate* isolate,
                                        BytecodeOffset osr_offset,
                                        DirectHandle<JSFunction> function) {
  if (osr_offset != BytecodeOffset::None()) return false;
  if (!v8_flags.maglev_function_context_specialization) return false;
  if (function->shared()->function_context_independent_compiled()) {
    return false;
  }
  return function->raw_feedback_cell()->map() ==
         ReadOnlyRoots(isolate).one_closure_cell_map();
}

}  // namespace

MaglevCompilationInfo::MaglevCompilationInfo(
    Isolate* isolate, IndirectHandle<JSFunction> function,
    BytecodeOffset osr_offset)
    : zone_(std::in_place, isolate->allocator(), kMaglevZoneName),
      zone_ptr_(&*zone_),
      broker_(new compiler::JSHeapBroker(
          isolate, zone(), v8_flags.trace_heap_broker, CodeKind::MAGLEV)),
      toplevel_function_(function),
      function_name_(function->shared()->DebugNameCStr().get()),
      osr_offset_(osr_offset),
      trace_id_(static_cast<uint16_t>(
          reinterpret_cast<uint64_t>(this) ^ function.address() ^
          function->shared()->function_literal_id(kRelaxedLoad))),
      owns_broker_(true),
      is_turbolev_(false),
      flags_(CompilationFlags::ForMaglev()),
      specialize_to_function_context_(
          SpecializeToFunctionContext(isolate, osr_offset, function)) {
  canonical_handles_ = std::make_unique<CanonicalHandlesMap>(
      isolate->heap(), ZoneAllocationPolicy(zone()));
  compiler::CurrentHeapBrokerScope current_broker(broker_);

  MaglevCompilationHandleScope compilation(isolate, this);

  compiler::CompilationDependencies* deps =
      zone()->New<compiler::CompilationDependencies>(broker(), zone());
  USE(deps);  // The deps register themselves in the heap broker.

  broker()->AttachCompilationInfo(this);

  // Heap broker initialization may already use IsPendingAllocation.
  isolate->heap()->PublishMainThreadPendingAllocations();
  broker()->InitializeAndStartSerializing(
      direct_handle(function->native_context(), isolate));
  broker()->StopSerializing();

  // Serialization may have allocated.
  isolate->heap()->PublishMainThreadPendingAllocations();

  toplevel_compilation_unit_ =
      MaglevCompilationUnit::New(zone(), this, function);

  InitTracingAndSourcePositions(isolate);
}

MaglevCompilationInfo::MaglevCompilationInfo(
    Isolate* isolate, compiler::JSHeapBroker* broker,
    IndirectHandle<JSFunction> function,
    IndirectHandle<SharedFunctionInfo> shared,
    IndirectHandle<BytecodeArray> bytecode, BytecodeOffset osr_offset,
    bool specialize_to_function_context, std::string function_name)
    : zone_(std::in_place, isolate->allocator(), kMaglevZoneName),
      zone_ptr_(&*zone_),
      broker_(broker),
      toplevel_function_(function),
      function_name_(std::move(function_name)),
      osr_offset_(osr_offset),
      trace_id_(static_cast<uint16_t>(
          reinterpret_cast<uint64_t>(this) ^ function.address() ^
          shared->function_literal_id(kRelaxedLoad))),
      owns_broker_(false),
      is_turbolev_(true),
      flags_(CompilationFlags::ForTurbolev()),
      specialize_to_function_context_(
          osr_offset == BytecodeOffset::None() &&
          v8_flags.maglev_function_context_specialization &&
          specialize_to_function_context) {
  toplevel_compilation_unit_ =
      MaglevCompilationUnit::New(zone(), this, function, shared, bytecode);

  InitTracingAndSourcePositions(isolate);
}

void MaglevCompilationInfo::InitTracingAndSourcePositions(Isolate* isolate) {
  if (FlagsMightEnableMaglevTracing()) {
    is_tracing_enabled_ =
        toplevel_compilation_unit_->shared_function_info()
            .object()
            ->PassesFilter(is_turbolev_ ? v8_flags.trace_turbo_filter
                                        : v8_flags.maglev_print_filter);
  }

  if (is_turbolev_ ? v8_flags.trace_turbo : v8_flags.trace_maglev) {
    trace_json_enabled_ =
        toplevel_compilation_unit_->shared_function_info()
            .object()
            ->PassesFilter(is_turbolev_ ? v8_flags.trace_turbo_filter
                                        : v8_flags.maglev_print_filter);
  }

  collect_source_positions_ = isolate->NeedsSourcePositionTables();
}

MaglevCompilationInfo::~MaglevCompilationInfo() {
  if (owns_broker_) {
    delete broker_;
  }
}

void MaglevCompilationInfo::ReleaseBrokerAndZone() {
  DCHECK_NULL(canonical_handles_);
  graph_labeller_.reset();
#ifdef V8_ENABLE_MAGLEV
  code_generator_.reset();
#endif
  toplevel_compilation_unit_ = nullptr;
  if (owns_broker_) {
    delete broker_;
    owns_broker_ = false;
  }
  broker_ = nullptr;
  // Reset zone_ last; zone() and broker() return nullptr afterwards, and
  // failed-job disposal on the main thread must not dereference them.
  zone_ptr_ = nullptr;
  zone_.reset();
}

void MaglevCompilationInfo::set_graph_labeller(
    MaglevGraphLabeller* graph_labeller) {
  graph_labeller_.reset(graph_labeller);
}

#ifdef V8_ENABLE_MAGLEV
void MaglevCompilationInfo::set_code_generator(
    std::unique_ptr<MaglevCodeGenerator> code_generator) {
  code_generator_ = std::move(code_generator);
}
#endif

namespace {
template <typename T>
IndirectHandle<T> CanonicalHandle(CanonicalHandlesMap* canonical_handles,
                                  Tagged<T> object, Isolate* isolate) {
  DCHECK_NOT_NULL(canonical_handles);
  DCHECK(PersistentHandlesScope::IsActive(isolate));
  auto find_result = canonical_handles->FindOrInsert(object);
  if (!find_result.already_exists) {
    *find_result.entry = IndirectHandle<T>(object, isolate).location();
  }
  return IndirectHandle<T>(*find_result.entry);
}
}  // namespace

void MaglevCompilationInfo::ReopenAndCanonicalizeHandlesInNewScope(
    Isolate* isolate) {
  toplevel_function_ =
      CanonicalHandle(canonical_handles_.get(), *toplevel_function_, isolate);
}

void MaglevCompilationInfo::set_persistent_handles(
    std::unique_ptr<PersistentHandles>&& persistent_handles) {
  DCHECK_NULL(ph_);
  ph_ = std::move(persistent_handles);
  DCHECK_NOT_NULL(ph_);
}

std::unique_ptr<PersistentHandles>
MaglevCompilationInfo::DetachPersistentHandles() {
  DCHECK_NOT_NULL(ph_);
  return std::move(ph_);
}

void MaglevCompilationInfo::set_canonical_handles(
    std::unique_ptr<CanonicalHandlesMap>&& canonical_handles) {
  DCHECK_NULL(canonical_handles_);
  canonical_handles_ = std::move(canonical_handles);
  DCHECK_NOT_NULL(canonical_handles_);
}

bool MaglevCompilationInfo::is_detached() {
  return toplevel_function_->native_context()->IsDetached();
}

std::unique_ptr<CanonicalHandlesMap>
MaglevCompilationInfo::DetachCanonicalHandles() {
  return std::move(canonical_handles_);
}

}  // namespace maglev
}  // namespace internal
}  // namespace v8
