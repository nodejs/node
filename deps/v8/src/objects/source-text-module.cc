// Copyright 2019 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/objects/source-text-module.h"

#include "src/api/api-inl.h"
#include "src/ast/modules.h"
#include "src/builtins/accessors.h"
#include "src/common/assert-scope.h"
#include "src/objects/js-generator-inl.h"
#include "src/objects/module-inl.h"
#include "src/objects/objects-inl.h"
#include "src/objects/shared-function-info.h"
#include "src/utils/ostreams.h"

namespace v8 {
namespace internal {

struct StringHandleHash {
  V8_INLINE size_t operator()(DirectHandle<String> string) const {
    return string->EnsureHash();
  }
};

struct StringHandleEqual {
  V8_INLINE bool operator()(DirectHandle<String> lhs,
                            DirectHandle<String> rhs) const {
    return lhs->Equals(*rhs);
  }
};

class UnorderedStringSet
    : public std::unordered_set<Handle<String>, StringHandleHash,
                                StringHandleEqual,
                                ZoneAllocator<Handle<String>>> {
 public:
  explicit UnorderedStringSet(Zone* zone)
      : std::unordered_set<Handle<String>, StringHandleHash, StringHandleEqual,
                           ZoneAllocator<Handle<String>>>(
            2 /* bucket count */, StringHandleHash(), StringHandleEqual(),
            ZoneAllocator<Handle<String>>(zone)) {}
};

class UnorderedStringMap
    : public std::unordered_map<
          Handle<String>, Handle<Object>, StringHandleHash, StringHandleEqual,
          ZoneAllocator<std::pair<const Handle<String>, Handle<Object>>>> {
 public:
  explicit UnorderedStringMap(Zone* zone)
      : std::unordered_map<
            Handle<String>, Handle<Object>, StringHandleHash, StringHandleEqual,
            ZoneAllocator<std::pair<const Handle<String>, Handle<Object>>>>(
            2 /* bucket count */, StringHandleHash(), StringHandleEqual(),
            ZoneAllocator<std::pair<const Handle<String>, Handle<Object>>>(
                zone)) {}
};

class Module::ResolveSet
    : public std::unordered_map<
          Handle<Module>, UnorderedStringSet*, ModuleHandleHash,
          ModuleHandleEqual,
          ZoneAllocator<std::pair<const Handle<Module>, UnorderedStringSet*>>> {
 public:
  explicit ResolveSet(Zone* zone)
      : std::unordered_map<Handle<Module>, UnorderedStringSet*,
                           ModuleHandleHash, ModuleHandleEqual,
                           ZoneAllocator<std::pair<const Handle<Module>,
                                                   UnorderedStringSet*>>>(
            2 /* bucket count */, ModuleHandleHash(), ModuleHandleEqual(),
            ZoneAllocator<std::pair<const Handle<Module>, UnorderedStringSet*>>(
                zone)),
        zone_(zone) {}

  Zone* zone() const { return zone_; }

 private:
  Zone* zone_;
};

struct SourceTextModule::AsyncEvaluationOrdinalCompare {
  bool operator()(DirectHandle<SourceTextModule> lhs,
                  DirectHandle<SourceTextModule> rhs) const {
    DCHECK(lhs->HasAsyncEvaluationOrdinal());
    DCHECK(rhs->HasAsyncEvaluationOrdinal());
    return lhs->async_evaluation_ordinal() < rhs->async_evaluation_ordinal();
  }
};

Tagged<SharedFunctionInfo> SourceTextModule::GetSharedFunctionInfo() const {
  DisallowGarbageCollection no_gc;
  switch (status()) {
    case kUnlinked:
    case kPreLinking:
      return Cast<SharedFunctionInfo>(code());
    case kLinking:
      return Cast<JSFunction>(code())->shared();
    case kLinked:
    case kEvaluating:
    case kEvaluatingAsync:
    case kEvaluated:
      return Cast<JSGeneratorObject>(code())->function()->shared();
    case kEvaluatedError:
      return Cast<SharedFunctionInfo>(code());
  }
  UNREACHABLE();
}

Tagged<Script> SourceTextModule::GetScript() const {
  DisallowGarbageCollection no_gc;
  return Cast<Script>(GetSharedFunctionInfo()->script());
}

#if defined(DEBUG) || defined(VERIFY_HEAP)
void SourceTextModule::VerifyRequestedModules() const {
  DisallowGarbageCollection no_gc;
  Tagged<FixedArray> requests = info()->module_requests();
  Tagged<FixedArray> modules = requested_modules();
  const uint32_t len = modules->length().value();
  CHECK_EQ(len, requests->length().value());
  if (status() >= kLinked) {
    for (uint32_t i = 0; i < len; ++i) {
      Tagged<ModuleRequest> req = Cast<ModuleRequest>(requests->get(i));
      if (req->phase() != ModuleImportPhase::kSource) {
        Tagged<Object> m = modules->get(i);
        CHECK(IsModule(m));
        CHECK_GE(Cast<Module>(m)->status(), kLinked);
      }
    }
  }
}
#endif  // defined(DEBUG) || defined(VERIFY_HEAP)

int SourceTextModule::ExportIndex(int cell_index) {
  DCHECK_EQ(SourceTextModuleDescriptor::GetCellIndexKind(cell_index),
            SourceTextModuleDescriptor::kExport);
  return cell_index - 1;
}

int SourceTextModule::ImportIndex(int cell_index) {
  DCHECK_EQ(SourceTextModuleDescriptor::GetCellIndexKind(cell_index),
            SourceTextModuleDescriptor::kImport);
  return -cell_index - 1;
}

void SourceTextModule::CreateIndirectExport(
    Isolate* isolate, DirectHandle<InState<kPreLinking>> module,
    DirectHandle<String> name, DirectHandle<SourceTextModuleInfoEntry> entry) {
  Handle<ObjectHashTable> exports(module->exports(), isolate);
  DCHECK(IsTheHole(exports->Lookup(name)));
  exports = ObjectHashTable::Put(isolate, exports, name, entry);
  module->set_exports(*exports);
}

void SourceTextModule::CreateExport(Isolate* isolate,
                                    DirectHandle<InState<kPreLinking>> module,
                                    int cell_index,
                                    DirectHandle<FixedArray> names) {
  const uint32_t names_len = names->length().value();
  DCHECK_LT(0, names_len);
  DirectHandle<Cell> cell = isolate->factory()->NewCell();
  module->regular_exports()->set(ExportIndex(cell_index), *cell);

  Handle<ObjectHashTable> exports(module->exports(), isolate);
  for (uint32_t i = 0; i < names_len; ++i) {
    DirectHandle<String> name(Cast<String>(names->get(i)), isolate);
    DCHECK(IsTheHole(exports->Lookup(name)));
    exports = ObjectHashTable::Put(isolate, exports, name, cell);
  }
  module->set_exports(*exports);
}

Tagged<Cell> SourceTextModule::GetCell(int cell_index) {
  DisallowGarbageCollection no_gc;
  Tagged<Object> cell;
  switch (SourceTextModuleDescriptor::GetCellIndexKind(cell_index)) {
    case SourceTextModuleDescriptor::kImport:
      cell = regular_imports()->get(ImportIndex(cell_index));
      break;
    case SourceTextModuleDescriptor::kExport:
      cell = regular_exports()->get(ExportIndex(cell_index));
      break;
    case SourceTextModuleDescriptor::kInvalid:
      UNREACHABLE();
  }
  return Cast<Cell>(cell);
}

Handle<Object> SourceTextModule::LoadVariable(
    Isolate* isolate, DirectHandle<SourceTextModule> module, int cell_index) {
  Tagged<Object> value = module->GetCell(cell_index)->value();
#ifdef V8_ENABLE_TDZ_HOLE
  DCHECK(!IsTheHole(value));
#endif
  return handle(value, isolate);
}

void SourceTextModule::StoreVariable(DirectHandle<SourceTextModule> module,
                                     int cell_index,
                                     DirectHandle<Object> value) {
  DisallowGarbageCollection no_gc;
  DCHECK_EQ(SourceTextModuleDescriptor::GetCellIndexKind(cell_index),
            SourceTextModuleDescriptor::kExport);
#ifdef V8_ENABLE_TDZ_HOLE
  DCHECK(!IsTheHole(*value));
#endif
  module->GetCell(cell_index)->set_value(*value);
}

MaybeHandle<Cell> SourceTextModule::ResolveExport(
    Isolate* isolate,
    Handle<InState<kPreLinking, kLinking, kLinked, kEvaluatingAsync, kEvaluated,
                   kEvaluatedError>>
        module,
    DirectHandle<String> module_specifier, Handle<String> export_name,
    MessageLocation loc, bool must_resolve, Module::ResolveSet* resolve_set) {
  DCHECK(!export_name.is_null());

  Handle<Object> object(module->exports()->Lookup(export_name), isolate);
  if (IsCell(*object)) {
    // Already resolved (e.g. because it's a local export).
    return Cast<Cell>(object);
  }

  // Check for cycle before recursing.
  {
    // Attempt insertion with a null string set.
    auto result = resolve_set->insert({module, nullptr});
    UnorderedStringSet*& name_set = result.first->second;
    if (result.second) {
      // |module| wasn't in the map previously, so allocate a new name set.
      Zone* zone = resolve_set->zone();
      name_set = zone->New<UnorderedStringSet>(zone);
    } else if (name_set->count(export_name)) {
      // Cycle detected.
      if (must_resolve) {
        isolate->ThrowAt(isolate->factory()->NewSyntaxError(
                             MessageTemplate::kCyclicModuleDependency,
                             export_name, module_specifier),
                         &loc);
        return MaybeHandle<Cell>();
      }
      return MaybeHandle<Cell>();
    }
    name_set->insert(export_name);
  }

  if (IsTheHole(*object)) {
    return SourceTextModule::ResolveExportUsingStarExports(
        isolate, module, module_specifier, export_name, loc, must_resolve,
        resolve_set);
  }

  auto linking_module = CheckedCast<InState<kPreLinking, kLinking>>(module);
  DCHECK(IsSourceTextModuleInfoEntry(*object));
  // Not yet resolved indirect export.
  auto entry = Cast<SourceTextModuleInfoEntry>(object);
  MaybeHandle<String> import_name =
      IsUndefined(entry->import_name())
          ? MaybeHandle<String>()
          : handle(Cast<String>(entry->import_name()), isolate);

  Handle<Script> script(linking_module->GetScript(), isolate);
  MessageLocation new_loc(script, entry->beg_pos(), entry->end_pos());

  Handle<Cell> cell;
  if (!ResolveImport(isolate, linking_module, import_name,
                     entry->module_request(), new_loc, must_resolve,
                     resolve_set)
           .ToHandle(&cell)) {
    return MaybeHandle<Cell>();
  }

  // The export table may have changed but the entry in question should be
  // unchanged.
  Handle<ObjectHashTable> exports(linking_module->exports(), isolate);
  DCHECK(IsSourceTextModuleInfoEntry(exports->Lookup(export_name)));

  exports = ObjectHashTable::Put(isolate, exports, export_name, cell);
  linking_module->set_exports(*exports);
  return cell;
}

MaybeHandle<Cell> SourceTextModule::ResolveImport(
    Isolate* isolate,
    DirectHandle<InState<kPreLinking, kLinking, kLinked, kEvaluatingAsync,
                         kEvaluated, kEvaluatedError>>
        module,
    MaybeHandle<String> maybe_name, int module_request_index,
    MessageLocation loc, bool must_resolve, Module::ResolveSet* resolve_set) {
  DirectHandle<ModuleRequest> module_request(
      Cast<ModuleRequest>(
          module->info()->module_requests()->get(module_request_index)),
      isolate);
  ModuleImportPhase phase = module_request->phase();
  switch (phase) {
    case ModuleImportPhase::kSource: {
      DCHECK(v8_flags.js_source_phase_imports);

      // https://tc39.es/proposal-source-phase-imports/#sec-source-text-module-record-initialize-environment
      // InitializeEnvironment
      // 7.c. Else if in.[[ImportName]] is source, then
      // 7.c.i. Let moduleSourceObject be ? importedModule.GetModuleSource().
      // 7.c.ii. Perform ! env.CreateImmutableBinding(in.[[LocalName]], true).
      // 7.c.iii. Perform ! env.InitializeBinding(in.[[LocalName]],
      //          moduleSourceObject).
      Handle<Cell> cell = isolate->factory()->NewCell();
      cell->set_value(module->requested_modules()->get(module_request_index));
      return cell;
    }
    case ModuleImportPhase::kDefer:
    case ModuleImportPhase::kEvaluation: {
      Handle<Module> requested_module(
          CheckedCast<Module>(
              module->requested_modules()->get(module_request_index)),
          isolate);
      DirectHandle<String> module_specifier(
          Cast<String>(module_request->specifier()), isolate);
      Handle<String> name;
      if (maybe_name.ToHandle(&name)) {
        MaybeHandle<Cell> result =
            Module::ResolveExport(isolate, requested_module, module_specifier,
                                  name, loc, must_resolve, resolve_set);
        DCHECK_IMPLIES(isolate->has_exception(), result.is_null());
        return result;
      } else {
        // This is to resolve an indirect include of the * as namespace.
        // b. If in.[[ImportName]] is namespace-object, then
        //   i. Let namespace be GetModuleNamespace(importedModule,
        //   in.[[ModuleRequest]].[[Phase]]).
        return GetModuleNamespaceCell(isolate, requested_module, phase);
      }
    }
    default:
      UNREACHABLE();
  }
}

MaybeHandle<Cell> SourceTextModule::ResolveExportUsingStarExports(
    Isolate* isolate,
    DirectHandle<InState<kPreLinking, kLinking, kLinked, kEvaluatingAsync,
                         kEvaluated, kEvaluatedError>>
        module,
    DirectHandle<String> module_specifier, Handle<String> export_name,
    MessageLocation loc, bool must_resolve, Module::ResolveSet* resolve_set) {
  if (!export_name->Equals(ReadOnlyRoots(isolate).default_string())) {
    // Go through all star exports looking for the given name.  If multiple star
    // exports provide the name, make sure they all map it to the same cell.
    Handle<Cell> unique_cell;
    DirectHandle<FixedArray> special_exports(module->info()->special_exports(),
                                             isolate);
    const uint32_t special_exports_len = special_exports->length().value();
    for (uint32_t i = 0; i < special_exports_len; ++i) {
      i::DirectHandle<i::SourceTextModuleInfoEntry> entry(
          i::Cast<i::SourceTextModuleInfoEntry>(special_exports->get(i)),
          isolate);
      if (!IsUndefined(entry->export_name())) {
        continue;  // Indirect export.
      }

      Handle<Script> script(module->GetScript(), isolate);
      MessageLocation new_loc(script, entry->beg_pos(), entry->end_pos());

      Handle<Cell> cell;
      if (ResolveImport(isolate, module, export_name, entry->module_request(),
                        new_loc, false, resolve_set)
              .ToHandle(&cell)) {
        if (unique_cell.is_null()) unique_cell = cell;
        if (*unique_cell != *cell) {
          isolate->ThrowAt(isolate->factory()->NewSyntaxError(
                               MessageTemplate::kAmbiguousExport,
                               module_specifier, export_name),
                           &loc);
          return MaybeHandle<Cell>();
        }
      } else if (isolate->has_exception()) {
        return MaybeHandle<Cell>();
      }
    }

    if (!unique_cell.is_null()) {
      // Found a unique star export for this name.
      if (DirectHandle<InState<kPreLinking, kLinking>> linking_module;
          TryCast(module, &linking_module)) {
        Handle<ObjectHashTable> exports(linking_module->exports(), isolate);
        DCHECK(IsTheHole(exports->Lookup(export_name)));
        exports =
            ObjectHashTable::Put(isolate, exports, export_name, unique_cell);
        linking_module->set_exports(*exports);
      }
      return unique_cell;
    }
  }

  // Unresolvable.
  if (must_resolve) {
    isolate->ThrowAt(
        isolate->factory()->NewSyntaxError(MessageTemplate::kUnresolvableExport,
                                           module_specifier, export_name),
        &loc);
    return MaybeHandle<Cell>();
  }
  return MaybeHandle<Cell>();
}

bool SourceTextModule::PrepareInstantiate(
    Isolate* isolate, DirectHandle<InState<kPreLinking>> module,
    v8::Local<v8::Context> context,
    const Module::UserResolveCallbacks& callbacks) {
  // One of the callbacks must be set, otherwise we cannot resolve.
  DCHECK_IMPLIES(callbacks.module_callback == nullptr,
                 callbacks.module_callback_by_index != nullptr);
  // Obtain requested modules.
  DirectHandle<SourceTextModuleInfo> module_info(module->info(), isolate);
  DirectHandle<FixedArray> module_requests(module_info->module_requests(),
                                           isolate);
  DirectHandle<FixedArray> requested_modules(module->requested_modules(),
                                             isolate);
  const uint32_t module_requests_len = module_requests->length().value();
  for (uint32_t i = 0; i < module_requests_len; ++i) {
    DirectHandle<ModuleRequest> module_request(
        Cast<ModuleRequest>(module_requests->get(i)), isolate);
    DirectHandle<String> specifier(module_request->specifier(), isolate);
    DirectHandle<FixedArray> import_attributes(
        module_request->import_attributes(), isolate);
    switch (module_request->phase()) {
      case ModuleImportPhase::kDefer:
      case ModuleImportPhase::kEvaluation: {
        v8::Local<v8::Module> api_requested_module;
        if (callbacks.module_callback != nullptr) {
          if (!callbacks
                   .module_callback(
                       context, v8::Utils::ToLocal(specifier),
                       v8::Utils::FixedArrayToLocal(import_attributes),
                       v8::Utils::ToLocal(DirectHandle<Module>(module)))
                   .ToLocal(&api_requested_module)) {
            return false;
          }
        } else {
          DCHECK_NOT_NULL(callbacks.module_callback_by_index);
          if (!callbacks
                   .module_callback_by_index(
                       context, i,
                       v8::Utils::ToLocal(DirectHandle<Module>(module)))
                   .ToLocal(&api_requested_module)) {
            return false;
          }
        }
        DirectHandle<Module> requested_module =
            Utils::OpenDirectHandle(*api_requested_module);
        requested_modules->set(i, *requested_module);
        break;
      }
      case ModuleImportPhase::kSource: {
        DCHECK(v8_flags.js_source_phase_imports);
        v8::Local<v8::Object> api_requested_module_source;
        if (callbacks.source_callback != nullptr) {
          if (!callbacks
                   .source_callback(
                       context, v8::Utils::ToLocal(specifier),
                       v8::Utils::FixedArrayToLocal(import_attributes),
                       v8::Utils::ToLocal(DirectHandle<Module>(module)))
                   .ToLocal(&api_requested_module_source)) {
            return false;
          }
        } else {
          DCHECK_NOT_NULL(callbacks.source_callback_by_index);
          if (!callbacks
                   .source_callback_by_index(
                       context, i,
                       v8::Utils::ToLocal(DirectHandle<Module>(module)))
                   .ToLocal(&api_requested_module_source)) {
            return false;
          }
        }
        DirectHandle<JSReceiver> requested_module_source =
            Utils::OpenDirectHandle(*api_requested_module_source);
        requested_modules->set(i, *requested_module_source);
        break;
      }
      default:
        UNREACHABLE();
    }
  }

  // Recurse.
  const uint32_t requested_modules_len = requested_modules->length().value();
  for (uint32_t i = 0; i < requested_modules_len; ++i) {
    DirectHandle<ModuleRequest> module_request(
        Cast<ModuleRequest>(module_requests->get(i)), isolate);
    if (module_request->phase() == ModuleImportPhase::kSource) {
      continue;
    }
    Handle<Module> requested_module(Cast<Module>(requested_modules->get(i)),
                                    isolate);
    if (!Module::PrepareInstantiate(isolate, requested_module, context,
                                    callbacks)) {
      return false;
    }
  }

  // Set up local exports.
  // TODO(neis): Create regular_exports array here instead of in factory method?
  for (uint32_t i = 0, n = module_info->RegularExportCount(); i < n; ++i) {
    int cell_index = module_info->RegularExportCellIndex(i);
    DirectHandle<FixedArray> export_names(
        module_info->RegularExportExportNames(i), isolate);
    CreateExport(isolate, module, cell_index, export_names);
  }

  // Partially set up indirect exports.
  // For each indirect export, we create the appropriate slot in the export
  // table and store its SourceTextModuleInfoEntry there.  When we later find
  // the correct Cell in the module that actually provides the value, we replace
  // the SourceTextModuleInfoEntry by that Cell (see ResolveExport).
  DirectHandle<FixedArray> special_exports(module_info->special_exports(),
                                           isolate);
  const uint32_t special_exports_len = special_exports->length().value();
  for (uint32_t i = 0; i < special_exports_len; ++i) {
    DirectHandle<SourceTextModuleInfoEntry> entry(
        Cast<SourceTextModuleInfoEntry>(special_exports->get(i)), isolate);
    DirectHandle<Object> export_name(entry->export_name(), isolate);
    if (IsUndefined(*export_name)) continue;  // Star export.
    CreateIndirectExport(isolate, module, Cast<String>(export_name), entry);
  }

  DCHECK_EQ(module->status(), kPreLinking);
  return true;
}

Handle<SourceTextModule::InState<Module::kLinking>>
SourceTextModule::TransitionToLinking(
    Isolate* isolate, Handle<InState<kPreLinking>> module,
    ZoneForwardList<Handle<InState<kLinking>>>* stack, unsigned* dfs_index) {
  DirectHandle<SharedFunctionInfo> shared(module->sfi(), isolate);
  DirectHandle<JSFunction> function =
      Factory::JSFunctionBuilder{isolate, shared, isolate->native_context()}
          .Build();
  module->set_code(*function);
  Handle<InState<kLinking>> linking = TransitionStatus<kLinking>(module);
  linking->set_dfs_index(*dfs_index);
  linking->set_dfs_ancestor_index(*dfs_index);
  (*dfs_index)++;
  stack->push_front(linking);
  return linking;
}

MaybeDirectHandle<JSGeneratorObject> SourceTextModule::RunInitializationCode(
    Isolate* isolate, DirectHandle<InState<kLinking>> module) {
  DirectHandle<JSFunction> function(module->function(), isolate);
  DCHECK_EQ(MODULE_SCOPE, function->shared()->scope_info()->scope_type());
  DirectHandle<Object> receiver = isolate->factory()->undefined_value();

  DirectHandle<ScopeInfo> scope_info(function->shared()->scope_info(), isolate);
  DirectHandle<Context> context = isolate->factory()->NewModuleContext(
      module, isolate->native_context(), scope_info);
  function->set_context(*context);

  MaybeDirectHandle<Object> maybe_generator =
      Execution::Call(isolate, function, receiver, {});
  DirectHandle<Object> generator;
  if (!maybe_generator.ToHandle(&generator)) {
    DCHECK(isolate->has_exception());
    return {};
  }
  DCHECK_EQ(*function, Cast<JSGeneratorObject>(generator)->function());
  return Cast<JSGeneratorObject>(generator);
}

// https://tc39.es/ecma262/#sec-innermodulelinking and
// https://tc39.es/ecma262/#sec-innermoduleevaluation
template <Module::Status kFromState, typename TransitionFn>
void SourceTextModule::TransitionComponent(
    DirectHandle<InState<kFromState>> module,
    ZoneForwardList<Handle<InState<kFromState>>>* stack, Status trace_status,
    TransitionFn&& transition_ancestor) {
#ifdef DEBUG
  if (v8_flags.trace_module_status) {
    StdoutStream os;
    os << "Transitioning strongly connected module graph component to "
       << Module::StatusString(trace_status) << " {\n";
  }
#endif  // DEBUG

  // Below, N/M means step N in InnerModuleLinking and step M in
  // InnerModuleEvaluation.

  // 11/14. Assert: module occurs exactly once in stack.
  SLOW_DCHECK(std::count_if(stack->begin(), stack->end(),
                            [&](DirectHandle<InState<kFromState>> m) {
                              return *m == *module;
                            }) == 1);

  // 12/15. Assert: module.[[DFSAncestorIndex]] ≤ module.[[DFSIndex]].
  DCHECK_LE(module->dfs_ancestor_index(), module->dfs_index());

  // 13/16. If module.[[DFSAncestorIndex]] = module.[[DFSIndex]], then
  if (module->dfs_ancestor_index() == module->dfs_index()) {
    // This is the root of its strongly connected component.
    DisallowGarbageCollection no_gc;
    // a. Let done be false.
    bool done;
    // b. Repeat, while done is false,
    do {
      // i. Let requiredModule be the last element of stack.
      Handle<InState<kFromState>> ancestor = stack->front();
      // ii. Remove the last element of stack.
      stack->pop_front();
      // iii. Assert: requiredModule is a Cyclic Module Record.
      DCHECK(IsSourceTextModule(*ancestor));
      // v/vii. If requiredModule and module are the same Module Record, set
      //        done to true.
      done = *ancestor == *module;
      transition_ancestor(ancestor);
    } while (!done);
  }
#ifdef DEBUG
  if (v8_flags.trace_module_status) {
    StdoutStream os;
    os << "}\n";
  }
#endif  // DEBUG
}

// https://tc39.es/ecma262/#sec-innermodulelinking
bool SourceTextModule::TransitionComponentToLinked(
    Isolate* isolate, DirectHandle<InState<kLinking>> module,
    ZoneForwardList<Handle<InState<kLinking>>>* stack) {
  // In the spec, InnerModuleLinking step 10 performs
  // ? module.InitializeEnvironment() for every module in the strongly
  // connected component (SCC) before the SCC root reaches the infallible
  // status-transition loop at step 13, ensuring that all modules in an SCC
  // transition to ~linked~ atomically and that on abrupt completion every
  // module on stack still has [[Status]] == ~linking~ (Link step 4.a.i,
  // https://tc39.es/ecma262/#sec-moduledeclarationlinking).
  //
  // V8 splits InitializeEnvironment() into two parts: static import and
  // indirect-export resolution runs at the step-10 position in
  // FinishInstantiate, while environment and namespace instantiation
  // (RunInitializationCode) is deferred until all imports and indirect
  // exports across the SCC have been resolved. Because
  // RunInitializationCode can fail (e.g. stack overflow or termination), it
  // must complete for every module in the SCC before any module in the SCC
  // transitions to kLinked below.
  DirectHandleSmallVector<JSGeneratorObject, 4> generators(isolate);
  if (module->dfs_ancestor_index() == module->dfs_index()) {
    bool found = false;
    for (DirectHandle<InState<kLinking>> required_module : *stack) {
      DirectHandle<JSGeneratorObject> generator;
      if (!SourceTextModule::RunInitializationCode(isolate, required_module)
               .ToHandle(&generator)) {
        return false;
      }
      generators.push_back(generator);
      if (*required_module == *module) {
        found = true;
        break;
      }
    }
    CHECK(found);
  }

  auto gen_it = generators.begin();
  TransitionComponent(module, stack, kLinked,
                      [&](Handle<InState<kLinking>> ancestor) {
                        // iv. Set requiredModule.[[Status]] to LINKED.
                        ancestor->set_code(**gen_it++);
                        TransitionStatus<kLinked>(ancestor);
                      });
  DCHECK_EQ(gen_it, generators.end());
  return true;
}

// https://tc39.es/ecma262/#sec-innermoduleevaluation
void SourceTextModule::TransitionComponentAfterEvaluation(
    DirectHandle<InState<kEvaluating>> module,
    ZoneForwardList<Handle<InState<kEvaluating>>>* stack) {
  TransitionComponent(
      module, stack, kEvaluated, [&](Handle<InState<kEvaluating>> ancestor) {
        // iv. Assert: requiredModule.[[AsyncEvaluationOrder]] is either an
        //     integer or unset.
        DCHECK(ancestor->async_evaluation_ordinal() == kNotAsyncEvaluated ||
               ancestor->HasAsyncEvaluationOrdinal());
        // viii. Assert: requiredModule.[[CycleRoot]] is empty.
        DCHECK(IsTheHole(ancestor->cycle_root()));
        // ix. Set requiredModule.[[CycleRoot]] to module.
        ancestor->set_cycle_root(*module, kReleaseStore);
        // v. If requiredModule.[[AsyncEvaluation]] is false, set
        //    requiredModule.[[Status]] to EVALUATED.
        // vi. Else, set requiredModule.[[Status]] to EVALUATING-ASYNC.
        if (ancestor->HasAsyncEvaluationOrdinal()) {
          TransitionStatus<kEvaluatingAsync>(ancestor);
        } else {
          TransitionStatus<kEvaluated>(ancestor);
        }
      });
}

bool SourceTextModule::FinishInstantiate(
    Isolate* isolate, Handle<InState<kPreLinking>> pre_linking_module,
    ZoneForwardList<Handle<InState<kLinking>>>* stack, unsigned* dfs_index,
    Zone* zone, unsigned depth, unsigned* max_depth) {
  // Instantiate SharedFunctionInfo and mark module as instantiating for
  // the recursion.
  Handle<InState<kLinking>> module =
      TransitionToLinking(isolate, pre_linking_module, stack, dfs_index);

  // Recurse.
  DirectHandle<FixedArray> module_requests(module->info()->module_requests(),
                                           isolate);
  DirectHandle<FixedArray> requested_modules(module->requested_modules(),
                                             isolate);
  const uint32_t requested_modules_len = requested_modules->length().value();
  for (uint32_t i = 0; i < requested_modules_len; ++i) {
    DirectHandle<ModuleRequest> module_request(
        Cast<ModuleRequest>(module_requests->get(i)), isolate);
    if (module_request->phase() == ModuleImportPhase::kSource) {
      continue;
    }
    Handle<Module> requested_module(
        CheckedCast<Module>(requested_modules->get(i)), isolate);
    if (!Module::FinishInstantiate(isolate, requested_module, stack, dfs_index,
                                   zone, depth + 1, max_depth)) {
      return false;
    }

    SLOW_DCHECK(
        // {requested_module} is instantiating iff it's on the {stack}.
        (requested_module->status() == kLinking) ==
        std::count_if(stack->begin(), stack->end(),
                      [&](DirectHandle<InState<kLinking>> m) {
                        return *m == *requested_module;
                      }));

    MatchState(
        requested_module,
        [&](DirectHandle<Module::InState<Module, kLinking>> m) {
          // SyntheticModules go straight to kLinked so this must be a
          // SourceTextModule.
          module->UpdateDfsAncestorIndex(Cast<InState<kLinking>>(m));
        },
        [](DirectHandle<Module::InState<Module, kLinked, kEvaluatingAsync,
                                        kEvaluated, kEvaluatedError>>) {});
  }

  Handle<Script> script(module->GetScript(), isolate);
  DirectHandle<SourceTextModuleInfo> module_info(module->info(), isolate);

  // Resolve imports (InitializeEnvironment step 7) and indirect exports
  // (InitializeEnvironment step 1).
  //
  // Note: Environment and namespace creation (InitializeEnvironment steps 5-6
  // and 7.b-26) is performed by RunInitializationCode in
  // TransitionComponentToLinked once all imports and indirect exports in the
  // strongly connected component are resolved.
  DirectHandle<FixedArray> regular_imports(module_info->regular_imports(),
                                           isolate);
  const uint32_t regular_imports_len = regular_imports->length().value();
  for (uint32_t i = 0; i < regular_imports_len; ++i) {
    DirectHandle<SourceTextModuleInfoEntry> entry(
        Cast<SourceTextModuleInfoEntry>(regular_imports->get(i)), isolate);
    Handle<String> name(Cast<String>(entry->import_name()), isolate);
    MessageLocation loc(script, entry->beg_pos(), entry->end_pos());
    ResolveSet resolve_set(zone);
    DirectHandle<Cell> cell;
    if (!ResolveImport(isolate, module, name, entry->module_request(), loc,
                       true, &resolve_set)
             .ToHandle(&cell)) {
      return false;
    }
    module->regular_imports()->set(ImportIndex(entry->cell_index()), *cell);
  }

  // Resolve indirect exports.
  DirectHandle<FixedArray> special_exports(module_info->special_exports(),
                                           isolate);
  const uint32_t special_exports_len = special_exports->length().value();
  for (uint32_t i = 0; i < special_exports_len; ++i) {
    DirectHandle<SourceTextModuleInfoEntry> entry(
        Cast<SourceTextModuleInfoEntry>(special_exports->get(i)), isolate);
    Handle<Object> name(entry->export_name(), isolate);
    if (IsUndefined(*name)) continue;  // Star export.
    MessageLocation loc(script, entry->beg_pos(), entry->end_pos());
    ResolveSet resolve_set(zone);
    if (ResolveExport(isolate, module, {}, Cast<String>(name), loc, true,
                      &resolve_set)
            .is_null()) {
      return false;
    }
  }

  return TransitionComponentToLinked(isolate, module, stack);
}

void SourceTextModule::FetchStarExports(
    Isolate* isolate,
    Handle<InState<kLinking, kLinked, kEvaluating, kEvaluatingAsync, kEvaluated,
                   kEvaluatedError>>
        module,
    Zone* zone, UnorderedModuleSet* visited) {
  // Shortcut.
  if (module->ExportsFinalized()) {
    return;
  }

  bool cycle = !visited->insert(module).second;
  if (cycle) return;
  Handle<ObjectHashTable> exports(module->exports(), isolate);
  UnorderedStringMap more_exports(zone);

  // TODO(neis): Only allocate more_exports if there are star exports.
  // Maybe split special_exports into indirect_exports and star_exports.

  ReadOnlyRoots roots(isolate);
  DirectHandle<FixedArray> special_exports(module->info()->special_exports(),
                                           isolate);
  const uint32_t special_exports_len = special_exports->length().value();
  for (uint32_t i = 0; i < special_exports_len; ++i) {
    DirectHandle<SourceTextModuleInfoEntry> entry(
        Cast<SourceTextModuleInfoEntry>(special_exports->get(i)), isolate);
    if (!IsUndefined(entry->export_name())) {
      continue;  // Indirect export.
    }

    // Source phase imports store a JSReceiver (not a Module) in
    // requested_modules. Guard against type confusion if a future change
    // breaks the invariant that star exports only reference evaluation-phase
    // imports.
    CHECK_EQ(Cast<ModuleRequest>(module->info()->module_requests()->get(
                                     entry->module_request()))
                 ->phase(),
             ModuleImportPhase::kEvaluation);
    Handle<Module> requested_module(
        CheckedCast<Module>(
            module->requested_modules()->get(entry->module_request())),
        isolate);

    // Recurse.
    if (Handle<SourceTextModule> requested_stm;
        TryCast(requested_module, &requested_stm)) {
      FetchStarExports(
          isolate,
          CheckedCast<InState<kLinking, kLinked, kEvaluating, kEvaluatingAsync,
                              kEvaluated, kEvaluatedError>>(requested_stm),
          zone, visited);
    }

    // Collect all of [requested_module]'s exports that must be added to
    // [module]'s exports (i.e. to [exports]).  We record these in
    // [more_exports].  Ambiguities (conflicting exports) are marked by mapping
    // the name to undefined instead of a Cell.
    DirectHandle<ObjectHashTable> requested_exports(requested_module->exports(),
                                                    isolate);
    for (InternalIndex index : requested_exports->IterateEntries()) {
      Tagged<Object> key;
      if (!requested_exports->ToKey(roots, index, &key)) continue;
      Handle<String> name(Cast<String>(key), isolate);

      if (name->Equals(roots.default_string())) continue;
      if (!IsTheHole(exports->Lookup(name))) continue;

      Handle<Cell> cell(Cast<Cell>(requested_exports->ValueAt(index)), isolate);
      auto insert_result = more_exports.insert(std::make_pair(name, cell));
      if (!insert_result.second) {
        auto it = insert_result.first;
        if (*it->second == *cell || IsUndefined(*it->second)) {
          // We already recorded this mapping before, or the name is already
          // known to be ambiguous.  In either case, there's nothing to do.
        } else {
          DCHECK(IsCell(*it->second));
          // Different star exports provide different cells for this name, hence
          // mark the name as ambiguous.
          it->second = isolate->factory()->undefined_value();
        }
      }
    }
  }

  // Copy [more_exports] into [exports].
  for (const auto& elem : more_exports) {
    if (IsUndefined(*elem.second)) continue;  // Ambiguous export.
    DCHECK(!elem.first->Equals(ReadOnlyRoots(isolate).default_string()));
    DCHECK(IsCell(*elem.second));
    exports = ObjectHashTable::Put(isolate, exports, elem.first, elem.second);
  }
  module->set_star_exports(*exports);
}

void SourceTextModule::GatherAvailableAncestors(
    Isolate* isolate, Zone* zone, Handle<InState<kEvaluated>> start,
    AvailableAncestorsSet* exec_list) {
  // The spec algorithm is recursive. It is transformed to an equivalent
  // iterative one here.
  ZoneStack<Handle<InState<kEvaluatingAsync, kEvaluated>>> worklist(zone);
  worklist.push(start);

  while (!worklist.empty()) {
    Handle<InState<kEvaluatingAsync, kEvaluated>> module = worklist.top();
    worklist.pop();

    // 1. For each Cyclic Module Record m of module.[[AsyncParentModules]], do
    const uint32_t module_count = module->AsyncParentModuleCount();
    DCHECK_LE(module_count, kMaxInt);
    for (int i = static_cast<int>(module_count); i-- > 0;) {
      Handle<SourceTextModule> m = module->GetAsyncParentModule(isolate, i);
      // a. If execList does not contain m and m.[[EvaluationError]] is empty,
      //    then
      MatchState(
          m, [](DirectHandle<InState<kEvaluatedError>>) {},
          [&](Handle<InState<kEvaluatingAsync>> evaluating_parent) {
            // i. Assert: m.[[Status]] is EVALUATING-ASYNC.
            DCHECK_EQ(evaluating_parent->status(), kEvaluatingAsync);
            if (exec_list->find(evaluating_parent) != exec_list->end()) {
              return;
            }
            // ii. Assert: m.[[CycleRoot]] is not empty.
            DCHECK(!IsTheHole(evaluating_parent->cycle_root()));
            // iii. If m.[[CycleRoot]].[[EvaluationError]] is empty, then
            if (evaluating_parent->GetCycleRoot(isolate)->status() !=
                kEvaluatedError) {
              // 1. Assert: m.[[AsyncEvaluation]] is true.
              DCHECK(evaluating_parent->HasAsyncEvaluationOrdinal());
              // 2. Assert: m.[[PendingAsyncDependencies]] > 0.
              DCHECK(evaluating_parent->HasPendingAsyncDependencies());
              // 3. Set m.[[PendingAsyncDependencies]] to
              //    m.[[PendingAsyncDependencies]] - 1.
              evaluating_parent->DecrementPendingAsyncDependencies();
              // 4. If m.[[PendingAsyncDependencies]] = 0, then
              if (!evaluating_parent->HasPendingAsyncDependencies()) {
                // a. Append m to execList.
                exec_list->insert(evaluating_parent);
                // b. If m.[[HasTLA]] is false,
                //    perform ! GatherAvailableAncestors(m, execList).
                if (!evaluating_parent->has_toplevel_await()) {
                  worklist.push(evaluating_parent);
                }
              }
            }
          });
    }
  }

  // 2. Return UNUSED.
}

DirectHandle<JSModuleNamespace> SourceTextModule::GetModuleNamespace(
    Isolate* isolate, DirectHandle<SourceTextModule> module,
    int module_request_index) {
  Tagged<ModuleRequest> module_request = Cast<ModuleRequest>(
      module->info()->module_requests()->get(module_request_index));
  // Source phase imports store a JSReceiver (not a Module) in
  // requested_modules. Guard against type confusion if a future change
  // routes a source-phase request through GetModuleNamespace.
  CHECK_NE(module_request->phase(), ModuleImportPhase::kSource);

  Handle<Module> requested_module(
      CheckedCast<Module>(
          module->requested_modules()->get(module_request_index)),
      isolate);
  return Module::GetModuleNamespace(isolate, requested_module,
                                    module_request->phase());
}

MaybeHandle<JSObject> SourceTextModule::GetImportMeta(
    Isolate* isolate, DirectHandle<SourceTextModule> module) {
  Handle<UnionOf<JSObject, TheHole>> import_meta(
      module->import_meta(kAcquireLoad), isolate);
  if (IsTheHole(*import_meta)) {
    if (!isolate->RunHostInitializeImportMetaObjectCallback(module).ToHandle(
            &import_meta)) {
      return {};
    }
    module->set_import_meta(*import_meta, kReleaseStore);
  }
  return Cast<JSObject>(import_meta);
}

// https://tc39.es/ecma262/#sec-async-module-execution-fulfilled
// Steps 2-7 (for the fulfilled module itself) and steps 12.c.iii.1-3 (for each
// available synchronous ancestor whose execution succeeded).
Handle<SourceTextModule::InState<Module::kEvaluated>>
SourceTextModule::TransitionAsyncToEvaluated(
    Isolate* isolate, Handle<InState<kEvaluatingAsync>> module) {
  // 2. Assert: module.[[Status]] is EVALUATING-ASYNC.
  DCHECK_EQ(module->status(), kEvaluatingAsync);
  // 3. Assert: module.[[AsyncEvaluationOrder]] is an integer.
  DCHECK(module->HasAsyncEvaluationOrdinal());
  DCHECK(!module->HasPendingAsyncDependencies());
  // 4. Assert: module.[[EvaluationError]] is EMPTY.
  DCHECK(IsTheHole(module->exception()));
  // 5. (12.c.iii.1.) Set module.[[AsyncEvaluationOrder]] to DONE.
  module->set_async_evaluation_ordinal(kAsyncEvaluateDidFinish);
  // 6. (12.c.iii.2.) Set module.[[Status]] to EVALUATED.
  Handle<InState<kEvaluated>> evaluated = TransitionStatus<kEvaluated>(module);
  // 7. (12.c.iii.3.) If module.[[TopLevelCapability]] is not EMPTY, then
  if (!IsUndefined(evaluated->top_level_capability())) {
    // a. Assert: module.[[CycleRoot]] and module are the same Module Record.
    DCHECK_EQ(*evaluated->GetCycleRoot(isolate), *evaluated);
    // b. Perform ! Call(module.[[TopLevelCapability]].[[Resolve]],
    //                   undefined, « undefined »).
    DirectHandle<JSPromise> capability(
        Cast<JSPromise>(evaluated->top_level_capability()), isolate);
    if (JSPromise::Resolve(capability, isolate->factory()->undefined_value())
            .is_null()) {
      evaluated->set_top_level_capability(
          ReadOnlyRoots(isolate).undefined_value());
    }
  }
  return evaluated;
}

// https://tc39.es/ecma262/#sec-moduleevaluation
MaybeDirectHandle<JSPromise> SourceTextModule::Evaluate(
    Isolate* isolate, Handle<InState<kLinked>> module, bool debug_event,
    bool* body_threw) {
  DCHECK(IsUndefined(module->top_level_capability()));
  bool unused_body_threw = false;
  if (body_threw == nullptr) body_threw = &unused_body_threw;

  // 5. Let stack be a new empty List.
  Zone zone(isolate->allocator(), ZONE_NAME);
  ZoneForwardList<Handle<InState<kEvaluating>>> stack(&zone);
  unsigned dfs_index = 0;

  // 6. Let capability be ! NewPromiseCapability(%Promise%).
  DirectHandle<JSPromise> capability = isolate->factory()->NewJSPromise();

  // 7. Set module.[[TopLevelCapability]] to capability.
  module->set_top_level_capability(*capability);

  // 8. Let result be InnerModuleEvaluation(module, stack, 0).
  // 9. If result is an abrupt completion, then
  v8::TryCatch try_catch(reinterpret_cast<v8::Isolate*>(isolate));
  try_catch.SetVerbose(false);
  try_catch.SetCaptureMessage(false);
  if (!InnerModuleEvaluation(isolate, module, &stack, &dfs_index, body_threw)) {
    DirectHandle<Object> exception(isolate->exception(), isolate);
    // a. For each Cyclic Module Record m in stack, do
    DirectHandle<InState<kEvaluatedError>> errored_module;
    for (DirectHandle<InState<kEvaluating>> m : stack) {
      //   i. Assert: m.[[Status]] is EVALUATING.
      DCHECK_EQ(m->status(), kEvaluating);
      //  ii. Set m.[[Status]] to EVALUATED.
      // iii. Set m.[[EvaluationError]] to result.
      const bool is_root = *m == *module;
      DirectHandle<InState<kEvaluatedError>> errored =
          RecordError(isolate, m, exception);
      if (is_root) errored_module = errored;
    }
    // b. Assert: module.[[Status]] is EVALUATED.
    CHECK(!errored_module.is_null());
    DCHECK_EQ(errored_module->status(), kEvaluatedError);

    // A termination exception cannot reject the capability: that would run
    // embedder code (see Isolate::ReportPromiseReject). Drop the capability
    // instead; Module::Evaluate materializes a rejected one for an errored
    // module.
    if (isolate->is_execution_terminating()) {
      CHECK_EQ(errored_module->exception(),
               ReadOnlyRoots(isolate).null_value());
      errored_module->set_top_level_capability(
          ReadOnlyRoots(isolate).undefined_value());
      return {};
    }
    CHECK(try_catch.HasCaught());

    // We are clearing the internal exception here because JSPromise::Reject can
    // call Isolate::ReportPromiseReject that will trap to a host defined hook
    // and given we are already registering this exception on promise
    // capability, we shouldn't keep it as pending on isolate. This is important
    // because host might have paths that call `Isolate::ReportPendingMessages`
    // while `AllowExceptions::IsAllowed` is `false` and leaving such exception
    // pending will cause a DCHECK failure.
    isolate->clear_internal_exception();
    // d. Perform ! Call(capability.[[Reject]], undefined,
    //                   «result.[[Value]]»).
    if (JSPromise::Reject(capability, exception, debug_event).is_null()) {
      errored_module->set_top_level_capability(
          ReadOnlyRoots(isolate).undefined_value());
      return {};
    }
  } else {  // 10. Else,
    // a. Assert: module.[[Status]] is either EVALUATING-ASYNC or EVALUATED.
    DCHECK(module->status() == kEvaluatingAsync ||
           module->status() == kEvaluated);
    const bool resolved = MatchState(
        Handle<SourceTextModule>(module),
        [](DirectHandle<InState<kEvaluatingAsync>> m) {
          DCHECK(m->HasAsyncEvaluationOrdinal());
          return true;
        },
        [&](DirectHandle<InState<kEvaluated>> m) {
          // c. If module.[[AsyncEvaluation]] is false, then
          DCHECK(!m->HasAsyncEvaluationOrdinal());
          // ii. Perform ! Call(capability.[[Resolve]], undefined,
          //                    «undefined»).
          if (JSPromise::Resolve(capability,
                                 isolate->factory()->undefined_value())
                  .is_null()) {
            m->set_top_level_capability(
                ReadOnlyRoots(isolate).undefined_value());
            return false;
          }
          return true;
        });

    // d. Assert: stack is empty.
    DCHECK(stack.empty());
    if (!resolved) return {};
  }

  // 11. Return capability.[[Promise]].
  return capability;
}

// https://tc39.es/ecma262/#sec-async-module-execution-fulfilled
Maybe<bool> SourceTextModule::AsyncModuleExecutionFulfilled(
    Isolate* isolate, Handle<SourceTextModule> module) {
  return MatchState(
      module,
      [](DirectHandle<InState<kEvaluatedError>> errored) -> Maybe<bool> {
        // 1. If module.[[Status]] is EVALUATED, then
        //   a. Assert: module.[[EvaluationError]] is not EMPTY.
        DCHECK(!IsTheHole(errored->exception()));
        //   b. Return UNUSED.
        return Just(true);
      },
      [&](Handle<InState<kEvaluatingAsync>> evaluating_async) -> Maybe<bool> {
        // Steps 2-7.
        Handle<InState<kEvaluated>> evaluated_module =
            TransitionAsyncToEvaluated(isolate, evaluating_async);

        // 8. Let execList be a new empty List.
        Zone zone(isolate->allocator(), ZONE_NAME);
        AvailableAncestorsSet exec_set(&zone);

        // 9. Perform GatherAvailableAncestors(module, execList).
        GatherAvailableAncestors(isolate, &zone, evaluated_module, &exec_set);

    // 10. Let sortedExecList be a List of elements that are the elements of
    //    execList, in the order in which they had their [[AsyncEvaluation]]
    //    fields set to true in InnerModuleEvaluation.
    //
    // This step is implemented by AvailableAncestorsSet, which is a set
    // ordered on async_evaluation_ordinal.

    // 11. Assert: All elements of sortedExecList have their
    //    [[AsyncEvaluation]] field set to true,
    //    [[PendingAsyncDependencies]] field set to 0 and
    //    [[EvaluationError]] field set to undefined.
#ifdef DEBUG
        for (DirectHandle<SourceTextModule> m : exec_set) {
          DCHECK(m->HasAsyncEvaluationOrdinal());
          DCHECK(!m->HasPendingAsyncDependencies());
          DCHECK_NE(m->status(), kEvaluatedError);
        }
#endif

        // 12. For each Module m of sortedExecList, do
        for (Handle<SourceTextModule> m : exec_set) {
          MatchState(
              m,
              [](DirectHandle<InState<kEvaluatedError>> errored_m) {
                // a. If m.[[Status]] is EVALUATED, then
                //   i. Assert: m.[[EvaluationError]] is not EMPTY.
                DCHECK(!IsTheHole(errored_m->exception()));
              },
              [&](Handle<InState<kEvaluatingAsync>> evaluating_m) {
                if (!isolate->is_execution_terminating()) {
                  // b. Else if m.[[HasTLA]] is true, then
                  if (evaluating_m->has_toplevel_await()) {
                    // i. Perform ExecuteAsyncModule(m).
                    USE(ExecuteAsyncModule(isolate, evaluating_m));
                  } else {  // c. Else,
                    // i. Let result be m.ExecuteModule().
                    MaybeDirectHandle<Object> exception;
                    // ii. If result is an abrupt completion, then
                    if (ExecuteModule(isolate, evaluating_m, &exception)) {
                      // iii. Else, steps 12.c.iii.1-3.
                      TransitionAsyncToEvaluated(isolate, evaluating_m);
                      return;
                    } else if (!isolate->is_execution_terminating()) {
                      // 1. Perform AsyncModuleExecutionRejected(
                      //        m, result.[[Value]]).
                      AsyncModuleExecutionRejected(isolate, evaluating_m,
                                                   exception.ToHandleChecked());
                    }
                  }
                }
                if (isolate->is_execution_terminating()) {
                  AsyncModuleExecutionRejected(
                      isolate, evaluating_m,
                      isolate->factory()->termination_exception());
                }
              });
        }

        if (isolate->is_execution_terminating()) return Nothing<bool>();
        // Return UNUSED.
        return Just(true);
      });
}

// https://tc39.es/ecma262/#sec-async-module-execution-rejected
void SourceTextModule::AsyncModuleExecutionRejected(
    Isolate* isolate, DirectHandle<SourceTextModule> module,
    DirectHandle<Object> exception) {
  MatchState(
      module,
      [](DirectHandle<InState<kEvaluatedError>> errored) {
        // 1. If module.[[Status]] is EVALUATED, then
        //   a. Assert: module.[[EvaluationError]] is not empty.
        DCHECK(!IsTheHole(errored->exception()));
        //   b. Return UNUSED.
      },
      [&](DirectHandle<InState<kEvaluatingAsync>> evaluating_module) {
        // 2. Assert: module.[[Status]] is EVALUATING-ASYNC.
        DCHECK_EQ(evaluating_module->status(), kEvaluatingAsync);
        // 3. Assert: module.[[AsyncEvaluationOrder]] is an integer.
        DCHECK(evaluating_module->HasAsyncEvaluationOrdinal());
        // 4. Assert: module.[[EvaluationError]] is EMPTY.
        DCHECK(IsTheHole(evaluating_module->exception()));

        // 7. Set module.[[AsyncEvaluationOrder]] to DONE.
        evaluating_module->set_async_evaluation_ordinal(
            kAsyncEvaluateDidFinish);
        // 5. Set module.[[EvaluationError]] to ThrowCompletion(error).
        // 6. Set module.[[Status]] to EVALUATED.
        DirectHandle<InState<kEvaluatedError>> errored_module =
            RecordError(isolate, evaluating_module, exception);

        // 8. If module.[[TopLevelCapability]] is not EMPTY, then
        if (!IsUndefined(errored_module->top_level_capability())) {
          // a. Assert: module.[[CycleRoot]] and module are the same Module
          //    Record.
          DCHECK_EQ(errored_module->cycle_root(), *errored_module);
          // Even if `exception` itself is catchable, an earlier
          // `JSPromise::Reject` in this recursive walk may have triggered
          // termination; drop `top_level_capability` without returning early so
          // step 9 still records `exception` on all `AsyncParentModules`.
          if (isolate->is_catchable_by_javascript(*exception) &&
              !isolate->is_execution_terminating()) {
            // b. Perform ! Call(module.[[TopLevelCapability]].[[Reject]],
            //                   undefined, «error»).
            DirectHandle<JSPromise> capability(
                Cast<JSPromise>(errored_module->top_level_capability()),
                isolate);
            if (JSPromise::Reject(capability, exception).is_null()) {
              errored_module->set_top_level_capability(
                  ReadOnlyRoots(isolate).undefined_value());
            }
          } else {
            errored_module->set_top_level_capability(
                ReadOnlyRoots(isolate).undefined_value());
          }
        }

        // 9. For each Cyclic Module Record m of module.[[AsyncParentModules]],
        //    do
        const uint32_t module_count = errored_module->AsyncParentModuleCount();
        for (uint32_t i = 0; i < module_count; i++) {
          // a. Perform AsyncModuleExecutionRejected(m, error).
          DirectHandle<SourceTextModule> m =
              errored_module->GetAsyncParentModule(isolate, i);
          AsyncModuleExecutionRejected(isolate, m, exception);
        }
        // 10. Return UNUSED.
      });
}

// static
Maybe<bool> SourceTextModule::ExecuteAsyncModule(
    Isolate* isolate,
    DirectHandle<InState<kEvaluating, kEvaluatingAsync>> module) {
  // 1. Assert: module.[[Status]] is either EVALUATING or EVALUATING-ASYNC.
  CHECK(module->status() == kEvaluating ||
        module->status() == kEvaluatingAsync);
  // 2. Assert: module.[[HasTLA]] is true.
  DCHECK(module->has_toplevel_await());

  // 3. Let capability be ! NewPromiseCapability(%Promise%).
  DirectHandle<JSPromise> capability = isolate->factory()->NewJSPromise();

  DirectHandle<Context> execute_async_module_context =
      isolate->factory()->NewBuiltinContext(
          isolate->native_context(),
          ExecuteAsyncModuleContextSlots::kContextLength);
  execute_async_module_context->SetNoCell(
      ExecuteAsyncModuleContextSlots::kModule, *module);

  // 4. Let fulfilledClosure be a new Abstract Closure with no parameters that
  //    captures module and performs the following steps when called:
  //   a. Perform AsyncModuleExecutionFulfilled(module).
  //   b. Return undefined.
  // 5. Let onFulfilled be CreateBuiltinFunction(fulfilledClosure, 0, "", « »).
  DirectHandle<JSFunction> on_fulfilled =
      Factory::JSFunctionBuilder{
          isolate,
          isolate->factory()
              ->source_text_module_execute_async_module_fulfilled_sfi(),
          execute_async_module_context}
          .Build();

  // 6. Let rejectedClosure be a new Abstract Closure with parameters (error)
  //    that captures module and performs the following steps when called:
  //   a. Perform AsyncModuleExecutionRejected(module, error).
  //   b. Return undefined.
  // 7. Let onRejected be CreateBuiltinFunction(rejectedClosure, 0, "", « »).
  DirectHandle<JSFunction> on_rejected =
      Factory::JSFunctionBuilder{
          isolate,
          isolate->factory()
              ->source_text_module_execute_async_module_rejected_sfi(),
          execute_async_module_context}
          .Build();

  // 8. Perform PerformPromiseThen(capability.[[Promise]],
  //                               onFulfilled, onRejected).
#ifdef V8_HAS_JS_BUILTIN_ENTRY
  DirectHandle<Object> args[] = {capability, on_fulfilled, on_rejected,
                                 isolate->factory()->undefined_value()};
  if (V8_UNLIKELY(Execution::CallBuiltin(isolate, Builtin::kPerformPromiseThen,
                                         base::VectorOf(args))
                      .is_null())) {
#else
  DirectHandle<Object> args[] = {on_fulfilled, on_rejected};
  if (V8_UNLIKELY(Execution::CallBuiltin(isolate,
                                         isolate->perform_promise_then(),
                                         capability, base::VectorOf(args))
                      .is_null())) {
#endif  // V8_HAS_JS_BUILTIN_ENTRY
    // This may only fail with a termination exception.
    CHECK(isolate->is_execution_terminating());
    return Nothing<bool>();
  }

  // 9. Perform ! module.ExecuteModule(capability).
  // Note: In V8 we have broken module.ExecuteModule into
  // ExecuteModule for synchronous module execution and
  // InnerExecuteAsyncModule for asynchronous execution.
  MaybeDirectHandle<Object> ret =
      InnerExecuteAsyncModule(isolate, module, capability);
  if (ret.is_null()) {
    // The evaluation of async module cannot throw a JavaScript observable
    // exception.
    DCHECK_IMPLIES(v8_flags.strict_termination_checks,
                   isolate->is_execution_terminating());
    return Nothing<bool>();
  }

  // 10. Return UNUSED.
  return Just<bool>(true);
}

MaybeDirectHandle<Object> SourceTextModule::InnerExecuteAsyncModule(
    Isolate* isolate,
    DirectHandle<InState<kEvaluating, kEvaluatingAsync>> module,
    DirectHandle<JSPromise> capability) {
  // If we have an async module, then it has an associated
  // JSAsyncFunctionObject, which we then evaluate with the passed in promise
  // capability.
  DirectHandle<JSAsyncFunctionObject> async_function_object(
      module->async_function_object(), isolate);
  async_function_object->set_promise(*capability);
  DirectHandle<JSFunction> resume(
      isolate->native_context()->async_module_evaluate_internal(), isolate);
  return Execution::Call(isolate, resume, async_function_object, {});
}

bool SourceTextModule::ExecuteModule(
    Isolate* isolate,
    DirectHandle<InState<kEvaluating, kEvaluatingAsync>> module,
    MaybeDirectHandle<Object>* exception_out) {
  // Synchronous modules have an associated JSGeneratorObject.
  DirectHandle<JSGeneratorObject> generator(module->generator(), isolate);
  DirectHandle<JSFunction> resume(
      isolate->native_context()->generator_next_internal(), isolate);
  DirectHandle<Object> result;

  if (!Execution::TryCall(isolate, resume, generator, {},
                          Execution::MessageHandling::kKeepPending,
                          exception_out)
           .ToHandle(&result)) {
    return false;
  }
  DCHECK(
      Object::BooleanValue(Cast<JSIteratorResult>(*result)->done(), isolate));
  return true;
}

bool SourceTextModule::InnerModuleEvaluation(
    Isolate* isolate, Handle<SourceTextModule> module,
    ZoneForwardList<Handle<InState<kEvaluating>>>* stack, unsigned* dfs_index,
    bool* body_threw) {
  // InnerModuleEvaluation(module, stack, index)
  // The spec returns the module index for proper numbering of dependencies;
  // we pass it by pointer instead and return a bool for success/failure.
  return MatchState(
      module,
      [](DirectHandle<InState<kEvaluatingAsync, kEvaluating, kEvaluated>>) {
        // 2. If module.[[Status]] is either EVALUATING-ASYNC or EVALUATED, then
        //   a. If module.[[EvaluationError]] is undefined, return index.
        // 3. If module.[[Status]] is EVALUATING, return index.
        return true;
      },
      [&](DirectHandle<InState<kEvaluatedError>> errored) {
        //   b. Otherwise return module.[[EvaluationError]].
        isolate->Throw(errored->exception());
        return false;
      },
      [&](Handle<InState<kLinked>> linked_module) {
        // 4. Assert: module.[[Status]] is LINKED.
        DCHECK_EQ(linked_module->status(), kLinked);
        // 5. Set module.[[Status]] to EVALUATING.
        Handle<InState<kEvaluating>> evaluating_module =
            TransitionStatus<kEvaluating>(linked_module);
        // 6. Set module.[[DFSIndex]] to index.
        evaluating_module->set_dfs_index(*dfs_index);
        // 7. Set module.[[DFSAncestorIndex]] to index.
        evaluating_module->set_dfs_ancestor_index(*dfs_index);
        // 8. Set module.[[PendingAsyncDependencies]] to 0.
        DCHECK(!evaluating_module->HasPendingAsyncDependencies());
        // 9. Set index to index + 1.
        (*dfs_index)++;
        // 10. Append module to stack.
        stack->push_front(evaluating_module);

        // Check for stack overflow or interrupts after pushing
        // {evaluating_module} onto {stack} so that if STACK_CHECK_VALUE throws
        // and returns false, {evaluating_module} is already on {stack} and will
        // be transitioned to kEvaluatedError by SourceTextModule::Evaluate.
        STACK_CHECK_VALUE(isolate, false);

        DirectHandle<FixedArray> module_requests(
            evaluating_module->info()->module_requests(), isolate);
        DirectHandle<FixedArray> requested_modules(
            evaluating_module->requested_modules(), isolate);

        Zone zone(isolate->allocator(), ZONE_NAME);
        // There's an evaluation set to perform optimized check if a module is
        // already in evaluation_list. It's necessary to keep evaluation order
        // as it's seen to be spec compliant.
        UnorderedModuleSet evaluation_set(&zone);
        ZoneVector<Handle<Module>> evaluation_list(&zone);
        UnorderedModuleSet seen_modules(&zone);
        const uint32_t requested_modules_len =
            requested_modules->length().value();
        for (uint32_t i = 0; i < requested_modules_len; ++i) {
          DirectHandle<ModuleRequest> module_request(
              Cast<ModuleRequest>(module_requests->get(i)), isolate);

          if (module_request->phase() == ModuleImportPhase::kSource) {
            continue;
          }

          Handle<Module> requested_module(
              CheckedCast<Module>(requested_modules->get(i)), isolate);
          if (module_request->phase() == ModuleImportPhase::kDefer) {
            ZoneVector<Handle<SourceTextModule>> async_evaluation_list(&zone);
            GatherAsynchronousTransitiveDependencies(
                isolate, requested_module, &evaluation_set,
                &async_evaluation_list, &seen_modules);
            for (auto async_module : async_evaluation_list) {
              evaluation_list.push_back(async_module);
            }
          } else if (evaluation_set.insert(requested_module).second) {
            evaluation_list.push_back(requested_module);
          }
        }

        // 11. For each ModuleRequest Record required of
        //     module.[[RequestedModules]],
        for (size_t i = 0, length = evaluation_list.size(); i < length; ++i) {
          // b. If requiredModule.[[Phase]] is evaluation, then
          Handle<Module> requested_module = evaluation_list[i];
          // c. If requiredModule is a Cyclic Module Record, then
          if (Handle<SourceTextModule> required_source_module;
              TryCast(requested_module, &required_source_module)) {
            // b. Set index to ? InnerModuleEvaluation(requiredModule, stack,
            //                                         index).
            // (Out of order because InnerModuleEvaluation is type-driven.)
            if (!InnerModuleEvaluation(isolate, required_source_module, stack,
                                       dfs_index, body_threw)) {
              return false;
            }

            // ii. Assert: requiredModule.[[Status]] is EVALUATING if and only
            //     if requiredModule is in stack.
            SLOW_DCHECK(
                (required_source_module->status() == kEvaluating) ==
                std::count_if(stack->begin(), stack->end(),
                              [&](DirectHandle<InState<kEvaluating>> m) {
                                return *m == *required_source_module;
                              }));

            // i. Assert: requiredModule.[[Status]] is one of EVALUATING,
            //    EVALUATING-ASYNC, or EVALUATED.
            // (kEvaluatedError already returned false from
            // InnerModuleEvaluation above.)
            DCHECK(required_source_module->status() == kEvaluating ||
                   required_source_module->status() == kEvaluatingAsync ||
                   required_source_module->status() == kEvaluated);
            const bool ok = MatchState(
                required_source_module,
                [&](DirectHandle<InState<kEvaluating>> evaluating_req) {
                  // iii. If requiredModule.[[Status]] is EVALUATING, then
                  //   1. Set module.[[DFSAncestorIndex]] to
                  //      min(module.[[DFSAncestorIndex]],
                  //          requiredModule.[[DFSAncestorIndex]]).
                  evaluating_module->UpdateDfsAncestorIndex(evaluating_req);
                  // v. If requiredModule.[[AsyncEvaluation]] is true, then
                  if (evaluating_req->HasAsyncEvaluationOrdinal()) {
                    // 1. Set module.[[PendingAsyncDependencies]] to
                    //    module.[[PendingAsyncDependencies]] + 1.
                    evaluating_module->IncrementPendingAsyncDependencies();
                    // 2. Append module to
                    //    requiredModule.[[AsyncParentModules]].
                    AddAsyncParentModule(isolate, evaluating_req,
                                         evaluating_module);
                  }
                  return true;
                },
                [&](DirectHandle<InState<kEvaluatingAsync, kEvaluated>>
                        finished_req) {
                  // iv. Else,
                  //   1. Assert: requiredModule.[[CycleRoot]] is not empty.
                  DCHECK(!IsTheHole(finished_req->cycle_root()));
                  //   2. Set requiredModule to requiredModule.[[CycleRoot]].
                  DirectHandle<SourceTextModule> cycle_root =
                      finished_req->GetCycleRoot(isolate);
                  //   3. Assert: requiredModule.[[Status]] is either
                  //      EVALUATING-ASYNC or EVALUATED.
                  DCHECK(cycle_root->status() == kEvaluatingAsync ||
                         cycle_root->status() == kEvaluated ||
                         cycle_root->status() == kEvaluatedError);
                  return MatchState(
                      cycle_root,
                      [&](DirectHandle<InState<kEvaluatingAsync>> async_root) {
                        // v. If requiredModule.[[AsyncEvaluation]] is true,
                        //    then
                        DCHECK(async_root->HasAsyncEvaluationOrdinal());
                        // 1. Set module.[[PendingAsyncDependencies]] to
                        //    module.[[PendingAsyncDependencies]] + 1.
                        evaluating_module->IncrementPendingAsyncDependencies();
                        // 2. Append module to
                        //    requiredModule.[[AsyncParentModules]].
                        AddAsyncParentModule(isolate, async_root,
                                             evaluating_module);
                        return true;
                      },
                      [](DirectHandle<InState<kEvaluated>> evaluated_root) {
                        DCHECK(!evaluated_root->HasAsyncEvaluationOrdinal());
                        return true;
                      },
                      [&](DirectHandle<InState<kEvaluatedError>> errored_root) {
                        // 4. If requiredModule.[[EvaluationError]] is not
                        //    EMPTY, return ? module.[[EvaluationError]].
                        isolate->Throw(errored_root->exception());
                        return false;
                      });
                });
            if (!ok) return false;
          } else {
            // 1. If module is not a Cyclic Module Record, then
            //    a. Perform ? EvaluateModuleSync(module).
            // (Out of order because InnerModuleEvaluation is type-driven.)
            if (!Module::EvaluateModuleSync(isolate, requested_module)) {
              return false;
            }
          }
        }

        // 12. If module.[[PendingAsyncDependencies]] > 0 or module.[[HasTLA]]
        //     is true, then
        if (evaluating_module->HasPendingAsyncDependencies() ||
            evaluating_module->has_toplevel_await()) {
          // a. Assert: module.[[AsyncEvaluation]] is false and was never
          //    previously set to true.
          DCHECK_EQ(evaluating_module->async_evaluation_ordinal(),
                    kNotAsyncEvaluated);
          // b. Set module.[[AsyncEvaluation]] to true.
          // c. NOTE: The order in which module records have their
          //    [[AsyncEvaluation]] fields transition to true is significant.
          evaluating_module->set_async_evaluation_ordinal(
              isolate->NextModuleAsyncEvaluationOrdinal());

          // d. If module.[[PendingAsyncDependencies]] = 0, perform
          //    ExecuteAsyncModule(module).
          // The execution may have been terminated and can not be resumed, so
          // just raise the exception.
          if (!evaluating_module->HasPendingAsyncDependencies()) {
            MAYBE_RETURN(SourceTextModule::ExecuteAsyncModule(
                             isolate, evaluating_module),
                         false);
          }
        } else {  // 13. Else,
          // a. Perform ? module.ExecuteModule().
          MaybeDirectHandle<Object> exception;
          if (!ExecuteModule(isolate, evaluating_module, &exception)) {
            if (!isolate->is_execution_terminating()) {
              *body_threw = true;
              isolate->Throw(*exception.ToHandleChecked());
            }
            return false;
          }
        }

        TransitionComponentAfterEvaluation(evaluating_module, stack);
        return true;
      });
}

bool SourceTextModule::IsModuleSCCEvaluated(
    DirectHandle<SourceTextModule> module) {
  return MatchState(
      module, [](DirectHandle<InState<kLinked, kEvaluating>>) { return false; },
      [](DirectHandle<InState<kEvaluatingAsync, kEvaluated>> m) {
        Tagged<SourceTextModule> cycle_root = m->GetCycleRoot();
        return cycle_root->status() == Module::kEvaluated ||
               cycle_root->status() == Module::kEvaluatedError;
      },
      [](DirectHandle<InState<kEvaluatedError>>) { return true; });
}

// https://tc39.es/proposal-defer-import-eval/#sec-GatherAsynchronousTransitiveDependencies
void SourceTextModule::GatherAsynchronousTransitiveDependencies(
    Isolate* isolate, Handle<Module> module, UnorderedModuleSet* evaluation_set,
    ZoneVector<Handle<SourceTextModule>>* evaluation_list,
    UnorderedModuleSet* seen_set) {
  if (!seen_set->insert(module).second) {
    return;
  }

  if (!IsSourceTextModule(*module)) {
    return;
  }

  Handle<SourceTextModule> source_text_module = Cast<SourceTextModule>(module);
  // If IsModuleSCCEvaluated(module) is true and either module.[[HasTLA]] is
  // false or module.[[EvaluationError]] is empty, return result.
  if (IsModuleSCCEvaluated(source_text_module) &&
      (!source_text_module->has_toplevel_await() ||
       source_text_module->status() != kEvaluatedError)) {
    return;
  }

  // If module.[[Status]] is not linked or module.[[HasTLA]] is true, then
  // append module to result and return result.
  //
  // The search only continues through linked modules. Any other module has
  // already been visited by InnerModuleEvaluation, and collecting it makes
  // InnerModuleEvaluation handle it exactly as a non-deferred import: if it
  // is evaluating it is on the stack, so the importer joins its SCC, and
  // otherwise the importer depends on its [[CycleRoot]].
  if (source_text_module->status() != kLinked ||
      source_text_module->has_toplevel_await()) {
    if (evaluation_set->insert(source_text_module).second) {
      evaluation_list->push_back(source_text_module);
    }
    return;
  }

  DirectHandle<FixedArray> module_requests(
      source_text_module->info()->module_requests(), isolate);
  DirectHandle<FixedArray> requested_modules(
      source_text_module->requested_modules(), isolate);
  const uint32_t requested_modules_len = requested_modules->length().value();
  for (uint32_t i = 0; i < requested_modules_len; ++i) {
    DirectHandle<ModuleRequest> module_request(
        Cast<ModuleRequest>(module_requests->get(i)), isolate);

    // Only process evaluation phase modules (skip source phase)
    if (module_request->phase() == ModuleImportPhase::kSource) {
      continue;
    }

    Handle<Module> requested_module(
        CheckedCast<Module>(requested_modules->get(i)), isolate);

    GatherAsynchronousTransitiveDependencies(
        isolate, requested_module, evaluation_set, evaluation_list, seen_set);
  }
}

// https://tc39.es/proposal-defer-import-eval/#sec-ReadyForSyncExecution
bool SourceTextModule::ReadyForSyncExecution(Isolate* isolate,
                                             Handle<Module> module,
                                             UnorderedModuleSet* seen) {
  if (!seen->insert(module).second) {
    return true;
  }

  if (!IsSourceTextModule(*module)) {
    return MatchState(
        module,
        [](DirectHandle<
            Module::InState<Module, kLinked, kEvaluated, kEvaluatedError>>) {
          return true;
        },
        [](DirectHandle<Module::InState<Module, kEvaluating>>) {
          return false;
        });
  }

  Handle<SourceTextModule> source_text_module = Cast<SourceTextModule>(module);
  if (IsModuleSCCEvaluated(source_text_module)) {
    return true;
  }

  return MatchState(
      source_text_module,
      [](DirectHandle<InState<kEvaluating, kEvaluatingAsync>>) {
        return false;
      },
      [](DirectHandle<InState<kEvaluated>> m) {
        // Its SCC has not finished evaluating, so the cycle root is still
        // evaluating asynchronously.
        DCHECK_EQ(m->GetCycleRoot()->status(), kEvaluatingAsync);
        return false;
      },
      [&](DirectHandle<InState<kLinked>> m) {
        if (m->has_toplevel_await()) {
          return false;
        }

        DirectHandle<FixedArray> module_requests(m->info()->module_requests(),
                                                 isolate);
        DirectHandle<FixedArray> requested_modules(m->requested_modules(),
                                                   isolate);
        const uint32_t requested_modules_len =
            requested_modules->length().value();
        for (uint32_t i = 0; i < requested_modules_len; ++i) {
          DirectHandle<ModuleRequest> module_request(
              Cast<ModuleRequest>(module_requests->get(i)), isolate);
          if (module_request->phase() == ModuleImportPhase::kSource) {
            continue;
          }
          Handle<Module> requested_module(
              Cast<Module>(requested_modules->get(i)), isolate);
          if (!ReadyForSyncExecution(isolate, requested_module, seen)) {
            return false;
          }
        }
        return true;
      });
}

void SourceTextModule::Reset(
    Isolate* isolate, DirectHandle<InState<kPreLinking, kLinking>> module) {
  Factory* factory = isolate->factory();

  DCHECK(IsTheHole(module->import_meta(kAcquireLoad)));

  DirectHandle<FixedArray> regular_exports =
      factory->NewFixedArray(module->regular_exports()->length().value());
  DirectHandle<FixedArray> regular_imports =
      factory->NewFixedArray(module->regular_imports()->length().value());
  DirectHandle<FixedArray> requested_modules =
      factory->NewFixedArray(module->requested_modules()->length().value());

  DisallowGarbageCollection no_gc;
  Tagged<SourceTextModule> raw_module = *module;
  if (raw_module->status() == kLinking) {
    raw_module->set_code(Cast<JSFunction>(raw_module->code())->shared());
  }
  raw_module->set_regular_exports(*regular_exports);
  raw_module->set_regular_imports(*regular_imports);
  raw_module->set_requested_modules(*requested_modules);
  raw_module->set_dfs_index(-1);
  raw_module->set_dfs_ancestor_index(-1);
}

std::pair<DirectHandleVector<SourceTextModule>,
          DirectHandleVector<JSMessageObject>>
SourceTextModule::GetStalledTopLevelAwaitMessages(Isolate* isolate) {
  Zone zone(isolate->allocator(), ZONE_NAME);
  UnorderedModuleSet visited(&zone);
  DirectHandleVector<SourceTextModule> stalled_modules(isolate);
  DirectHandleVector<JSMessageObject> messages(isolate);
  InnerGetStalledTopLevelAwaitModule(isolate, &visited, &stalled_modules);
  size_t stalled_modules_size = stalled_modules.size();
  if (stalled_modules_size == 0) return {stalled_modules, messages};

  messages.reserve(stalled_modules_size);
  for (DirectHandle<SourceTextModule> found : stalled_modules) {
    MatchState(found, [&](DirectHandle<InState<kEvaluatingAsync>> stalled) {
      DirectHandle<JSGeneratorObject> code(stalled->generator(), isolate);
      Handle<SharedFunctionInfo> shared(stalled->GetSharedFunctionInfo(),
                                        isolate);
      Handle<Object> script(shared->script(), isolate);
      MessageLocation location =
          MessageLocation(Cast<Script>(script), shared,
                          code->code_offset(shared->GetBytecodeArray(isolate)));
      DirectHandle<JSMessageObject> message = MessageHandler::MakeMessageObject(
          isolate, MessageTemplate::kTopLevelAwaitStalled, &location, {});
      messages.push_back(message);
    });
  }
  return {stalled_modules, messages};
}

void SourceTextModule::InnerGetStalledTopLevelAwaitModule(
    Isolate* isolate, UnorderedModuleSet* visited,
    DirectHandleVector<SourceTextModule>* result) {
  DisallowGarbageCollection no_gc;
  // A module that is async-evaluating but not waiting for any dependency is
  // waiting on its own top-level await: it is what we are looking for.
  if (status() == kEvaluatingAsync && !HasPendingAsyncDependencies()) {
    DCHECK(HasAsyncEvaluationOrdinal());
    if (Cast<JSGeneratorObject>(code())->is_suspended()) {
      result->push_back(direct_handle(Tagged<SourceTextModule>(this), isolate));
    }
    return;
  }
  // The module isn't what we are looking for, continue looking in the graph.
  Tagged<FixedArray> requests = info()->module_requests();
  Tagged<FixedArray> requested = requested_modules();
  const uint32_t length = requested->length().value();
  for (uint32_t i = 0; i < length; ++i) {
    Tagged<ModuleRequest> request = Cast<ModuleRequest>(requests->get(i));
    switch (request->phase()) {
      case ModuleImportPhase::kSource:
        continue;
      case ModuleImportPhase::kDefer:
      case ModuleImportPhase::kEvaluation:
        break;
    }
    Tagged<Module> requested_module = Cast<Module>(requested->get(i));
    if (IsSourceTextModule(requested_module) &&
        visited->insert(handle(requested_module, isolate)).second) {
      Tagged<SourceTextModule> source_text_module =
          Cast<SourceTextModule>(requested_module);
      source_text_module->InnerGetStalledTopLevelAwaitModule(isolate, visited,
                                                             result);
    }
  }
}

}  // namespace internal
}  // namespace v8
