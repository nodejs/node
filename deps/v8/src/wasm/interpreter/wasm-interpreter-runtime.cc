// Copyright 2024 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/wasm/interpreter/wasm-interpreter-runtime.h"

#include <optional>

#include "src/base/platform/time.h"
#include "src/execution/frames-inl.h"
#include "src/execution/isolate.h"
#include "src/objects/js-array-buffer-inl.h"
#include "src/objects/managed-inl.h"
#include "src/runtime/runtime-utils.h"
#include "src/sandbox/check.h"
#include "src/wasm/canonical-types.h"
#include "src/wasm/interpreter/wasm-interpreter-runtime-inl.h"
#include "src/wasm/wasm-arguments.h"
#include "src/wasm/wasm-objects-inl.h"
#include "src/wasm/wasm-opcodes-inl.h"
#include "src/wasm/wasm-subtyping.h"

namespace v8 {
namespace internal {

namespace wasm {

class V8_EXPORT_PRIVATE ValueTypes {
 public:
  static inline int ElementSizeInBytes(ValueType type) {
    switch (type.kind()) {
      case kI32:
      case kF32:
        return 4;
      case kI64:
      case kF64:
        return 8;
      case kS128:
        return 16;
      case kRef:
      case kRefNull:
        return kSystemPointerSize;
      default:
        UNREACHABLE();
    }  // namespace wasm
  }  // namespace internal
};  // namespace v8

}  // namespace wasm

namespace {

// Find the frame pointer of the interpreter frame on the stack.
Address FindInterpreterEntryFramePointer(Isolate* isolate) {
  StackFrameIterator it(isolate, isolate->thread_local_top());

  // StackFrameIterator::frame() must not be called once the iterator is done.
  if (it.done() && v8_flags.drumbrake_fuzzing_mode) {
    wasm::WasmInterpreterThread* thread =
        wasm::WasmInterpreterThread::GetCurrentInterpreterThread(isolate);
    DCHECK_NOT_NULL(thread);
    return thread->fuzzer_entry_frame_pointer();
  }

  // On top: C entry stub.
  DCHECK_EQ(StackFrame::EXIT, it.frame()->type());
  it.Advance();
  // Next: the wasm interpreter entry.
  DCHECK_EQ(StackFrame::WASM_INTERPRETER_ENTRY, it.frame()->type());
  return it.frame()->fp();
}

}  // namespace

RUNTIME_FUNCTION(Runtime_WasmRunInterpreter) {
  DCHECK_EQ(5, args.length());
  HandleScope scope(isolate);
  DirectHandle<WasmInstanceObject> instance = args.at<WasmInstanceObject>(0);
  DirectHandle<WasmTrustedInstanceData> trusted_data(
      instance->trusted_data(isolate), isolate);
  // The signature that sizes the on-stack buffers comes from trusted data, so
  // check that it belongs to {instance} before trusting its module and
  // signature.
  SBXCHECK(trusted_data->has_instance_object() &&
           trusted_data->instance_object() == *instance);
  DirectHandle<Object> ref_param_array_obj = args.at(1);
  int32_t func_index = NumberToInt32(args[2]);
  DirectHandle<Object> arg_buffer_obj = args.at(3);
  DirectHandle<Object> return_buffer_obj = args.at(4);

  // The arg buffer is the raw pointer to the caller's stack. It looks like a
  // Smi (lowest bit not set, as checked by IsSmi), but is no valid Smi. We just
  // cast it back to the raw pointer.
  SBXCHECK(IsSmi(*arg_buffer_obj));
  Address arg_buffer = (*arg_buffer_obj).ptr();
  SBXCHECK_EQ(arg_buffer & (kSystemPointerSize - 1), 0);

  // The return buffer follows the same raw-pointer-through-Smi contract as the
  // argument buffer.
  SBXCHECK(IsSmi(*return_buffer_obj));
  Address return_buffer = (*return_buffer_obj).ptr();
  SBXCHECK_EQ(return_buffer & (kSystemPointerSize - 1), 0);

  // Reference parameters are either absent (Undefined) or provided as a
  // GC-visible FixedArray.
  const bool has_valid_ref_param_array =
      IsUndefined(*ref_param_array_obj) || IsFixedArray(*ref_param_array_obj);
  SBXCHECK(has_valid_ref_param_array);

  // Reserve buffers for argument and return values.
  SBXCHECK_LT(static_cast<uint32_t>(func_index),
              trusted_data->module()->functions.size());
  const wasm::FunctionSig* sig =
      trusted_data->module()->functions[func_index].sig;
  DCHECK_GE(kMaxInt, sig->parameter_count());
  int num_params = static_cast<int>(sig->parameter_count());
  std::vector<wasm::WasmValue> wasm_args(num_params);
  DCHECK_GE(kMaxInt, sig->return_count());
  int num_returns = static_cast<int>(sig->return_count());
  std::vector<wasm::WasmValue> wasm_rets(num_returns);

  // Set the current isolate's context.
  isolate->set_context(trusted_data->native_context());

  // Make sure the InterpreterHandle for this instance exists.
  DirectHandle<TrustedManaged<wasm::InterpreterHandle>> interpreter_handle =
      wasm::GetOrCreateInterpreterHandle(isolate, trusted_data);

  // StackOverflow() needs the handle to summarize the interpreter entry frame.
  StackLimitCheck stack_check(isolate);
  if (stack_check.JsHasOverflowed()) {
    return isolate->StackOverflow();
  }

  if (wasm::WasmBytecode::ContainsSimd(sig)) {
    interpreter_handle->raw(DisallowGarbageCollection{})
        ->SetTrapFunctionIndex(func_index);
    isolate->Throw(*isolate->factory()->NewTypeError(
        MessageTemplate::kWasmTrapJSTypeError));
    return ReadOnlyRoots(isolate).exception();
  }

  Address frame_pointer = FindInterpreterEntryFramePointer(isolate);

  // If there are Ref arguments or return values, we store their pointers into
  // an array of bytes so we need to disable GC until they are unpacked by the
  // callee.
  {
    DisallowHeapAllocation no_gc;

    // Copy the arguments for the {arg_buffer} into a vector of {WasmValue}.
    // This also boxes reference types into handles, which needs to happen
    // before any methods that could trigger a GC are being called.
    // kTqStackSlotSize is sizeof(intptr), see  LocationAllocator::GetStackSlot
    size_t kTqStackSlotSize = sizeof(intptr_t);
    Address arg_buf_ptr = arg_buffer;
    std::queue<int> ref_indices;
    for (int i = 0; i < num_params; ++i) {
#define CASE_ARG_TYPE(type, ctype)                                     \
  case wasm::type:                                                     \
    DCHECK_EQ(wasm::ValueTypes::ElementSizeInBytes(sig->GetParam(i)),  \
              sizeof(ctype));                                          \
    wasm_args[i] =                                                     \
        wasm::WasmValue(base::ReadUnalignedValue<ctype>(arg_buf_ptr)); \
    arg_buf_ptr += kTqStackSlotSize;                                   \
    break;

      wasm::ValueType value_type = sig->GetParam(i);
      wasm::ValueKind kind = value_type.kind();
      switch (kind) {
        CASE_ARG_TYPE(kWasmI32.kind(), uint32_t)
        CASE_ARG_TYPE(kWasmI64.kind(), uint64_t)
        CASE_ARG_TYPE(kWasmF32.kind(), float)
        CASE_ARG_TYPE(kWasmF64.kind(), double)
#undef CASE_ARG_TYPE
        case wasm::kRef:
        case wasm::kRefNull: {
          DCHECK_EQ(wasm::ValueTypes::ElementSizeInBytes(sig->GetParam(i)),
                    kSystemPointerSize);
          ref_indices.push(i);
          break;
        }
        case wasm::kWasmS128.kind():
        default:
          UNREACHABLE();
      }
    }

      if (isolate->has_exception()) {
        interpreter_handle->raw(DisallowGarbageCollection{})
            ->SetTrapFunctionIndex(func_index);
        return ReadOnlyRoots(isolate).exception();
      }

      if (!ref_indices.empty()) {
        // Read reference parameters from the GC-visible FixedArray rather than
        // from the GC-unsafe arg_buffer. The FixedArray was passed as a runtime
        // argument and is properly tracked by the GC across safepoints.
        const bool is_fixed_array = IsFixedArray(*ref_param_array_obj);
        SBXCHECK(is_fixed_array);
        DirectHandle<FixedArray> ref_array =
            Cast<FixedArray>(ref_param_array_obj);
        while (!ref_indices.empty()) {
          int idx = ref_indices.front();
          const uint32_t ref_array_length =
              static_cast<uint32_t>(ref_array->length());
          SBXCHECK_LT(static_cast<uint32_t>(idx), ref_array_length);
          DirectHandle<Object> ref(ref_array->get(idx), isolate);
          wasm_args[idx] = wasm::WasmValue(ref, wasm::kWasmAnyRef);
          ref_indices.pop();
        }
      }

    // Run the function in the interpreter. Note that neither the
    // {WasmInterpreterObject} nor the {InterpreterHandle} have to exist,
    // because interpretation might have been triggered by another Isolate
    // sharing the same WasmEngine.
      bool success = WasmInterpreterObject::RunInterpreter(
          isolate, frame_pointer, trusted_data, func_index, wasm_args,
          wasm_rets);

      // Early return on failure.
      if (!success) {
        DCHECK(isolate->has_exception());
        return ReadOnlyRoots(isolate).exception();
      }

    // Copy return values from the vector of {WasmValue} into {arg_buffer}. This
    // also un-boxes reference types from handles into raw pointers.
    arg_buf_ptr = return_buffer;
    for (int i = 0; i < num_returns; ++i) {
#define CASE_RET_TYPE(type, ctype)                                           \
  case wasm::type:                                                           \
    DCHECK_EQ(wasm::ValueTypes::ElementSizeInBytes(sig->GetReturn(i)),       \
              sizeof(ctype));                                                \
    base::WriteUnalignedValue<ctype>(arg_buf_ptr, wasm_rets[i].to<ctype>()); \
    arg_buf_ptr += kTqStackSlotSize;                                         \
    break;

      switch (sig->GetReturn(i).kind()) {
        CASE_RET_TYPE(kWasmI32.kind(), uint32_t)
        CASE_RET_TYPE(kWasmI64.kind(), uint64_t)
        CASE_RET_TYPE(kWasmF32.kind(), float)
        CASE_RET_TYPE(kWasmF64.kind(), double)
#undef CASE_RET_TYPE
        case wasm::kRef:
        case wasm::kRefNull: {
          DCHECK_EQ(wasm::ValueTypes::ElementSizeInBytes(sig->GetReturn(i)),
                    kSystemPointerSize);
          DirectHandle<Object> ref = wasm_rets[i].to_ref();
          // Note: WasmToJSObject(ref) already called in ContinueExecution or
          // CallExternalJSFunction.

          base::WriteUnalignedValue<Tagged<Object>>(arg_buf_ptr, *ref);
          arg_buf_ptr += kSystemPointerSize;
          break;
        }
        case wasm::kWasmS128.kind():
        default:
          UNREACHABLE();
      }
    }

    return ReadOnlyRoots(isolate).undefined_value();
  }
}

namespace wasm {

V8_EXPORT_PRIVATE DirectHandle<TrustedManaged<InterpreterHandle>>
GetInterpreterHandle(Isolate* isolate,
                     DirectHandle<WasmTrustedInstanceData> trusted_data) {
  CHECK(trusted_data->has_interpreter_handle());
  return direct_handle(trusted_data->interpreter_handle(), isolate);
}

V8_EXPORT_PRIVATE DirectHandle<TrustedManaged<InterpreterHandle>>
GetOrCreateInterpreterHandle(
    Isolate* isolate, DirectHandle<WasmTrustedInstanceData> trusted_data) {
  if (!trusted_data->has_interpreter_handle()) {
    // Use the maximum stack size to estimate the maximum size of the
    // interpreter. The interpreter keeps its own stack internally, and the size
    // of the stack should dominate the overall size of the interpreter. We
    // multiply by '2' to account for the growing strategy for the backing store
    // of the stack.
    size_t interpreter_size = v8_flags.stack_size * KB * 2;
    DirectHandle<TrustedManaged<InterpreterHandle>> handle =
        TrustedManaged<InterpreterHandle>::From(
            isolate, interpreter_size,
            std::make_shared<InterpreterHandle>(isolate, trusted_data));
    trusted_data->set_interpreter_handle(*handle);
    return handle;
  }
  return direct_handle(trusted_data->interpreter_handle(), isolate);
}

// A helper for an entry in an indirect function table (IFT).
// The underlying storage in the instance is used by generated code to
// call functions indirectly at runtime.
// Each entry has the following fields:
// - implicit_arg = A WasmTrustedInstanceData or a WasmImportData.
// - sig_id = signature id of function.
// - target = entrypoint to Wasm code or import wrapper code.
// - function_index = function index, if a Wasm function, or
// WasmDispatchTable::kInvalidFunctionIndex otherwise.
class IndirectFunctionTableEntry {
 public:
  inline IndirectFunctionTableEntry(Isolate* isolate,
                                    DirectHandle<WasmTrustedInstanceData>,
                                    int table_index, int entry_index);

  inline Tagged<Object> implicit_arg() const {
    return table_->implicit_arg(index_);
  }
  inline wasm::CanonicalTypeIndex sig_id() const { return table_->sig(index_); }
  inline WasmCodePointer target() const { return table_->target(index_); }
  inline uint32_t function_index() const { return validated_function_index_; }

 private:
  DirectHandle<WasmDispatchTable> const table_;
  int const index_;
  uint32_t const validated_function_index_;
};

namespace {
// Reads the trusted (out-of-cage) WasmDispatchTable for {table_index} from
// {trusted_data}, bounds-checking {table_index} first. {table_index} comes
// from module metadata, but the dispatch tables live in trusted space, so a
// table-count desync must not be able to drive an out-of-bounds read of the
// trusted dispatch-table array. {trusted_data} is the current, validated
// trusted data (see wasm_trusted_instance_data()), not a fresh load of the
// in-cage WasmInstanceObject::trusted_data_ handle.
DirectHandle<WasmDispatchTable> GetCheckedDispatchTable(
    Isolate* isolate, DirectHandle<WasmTrustedInstanceData> trusted_data,
    int table_index) {
  SBXCHECK_GE(table_index, 0);
  if (table_index == 0) {
    return direct_handle(
        TrustedCast<WasmDispatchTable>(trusted_data->dispatch_table0()),
        isolate);
  }
  auto dispatch_tables = trusted_data->dispatch_tables();
  SBXCHECK_LT(static_cast<uint32_t>(table_index),
              dispatch_tables->length().value());
  return direct_handle(
      TrustedCast<WasmDispatchTable>(dispatch_tables->get(table_index)),
      isolate);
}

// Validates entry_index against the dispatch table bounds and returns the
// function index from the table. This helper executes bounds checks before
// reading from the trusted dispatch table, ensuring SBXCHECK guards all
// access to dispatch-table entries.
uint32_t GetValidatedFunctionIndex(DirectHandle<WasmDispatchTable> table,
                                   int entry_index) {
  SBXCHECK_GE(entry_index, 0);
  SBXCHECK_LT(entry_index, table->length());
  return table->function_index(entry_index);
}
}  // namespace

IndirectFunctionTableEntry::IndirectFunctionTableEntry(
    Isolate* isolate, DirectHandle<WasmTrustedInstanceData> trusted_data,
    int table_index, int entry_index)
    : table_(GetCheckedDispatchTable(isolate, trusted_data, table_index)),
      index_(entry_index),
      validated_function_index_(
          GetValidatedFunctionIndex(table_, entry_index)) {
  Tagged<Object> implicit_arg = table_->implicit_arg(index_);
  if (IsWasmTrustedInstanceData(implicit_arg)) {
    const WasmModule* target_module =
        TrustedCast<WasmTrustedInstanceData>(implicit_arg)->module();
    // Use the cached validated_function_index_ rather than re-reading from
    // the mutable dispatch table. This ensures the function index validated
    // here is the same one used in subsequent calls.
    SBXCHECK_GE(validated_function_index_,
                target_module->num_imported_functions);
    SBXCHECK_LT(validated_function_index_, target_module->functions.size());
    CanonicalTypeIndex actual_sig_id = target_module->canonical_sig_id(
        target_module->functions[validated_function_index_].sig_index);
    CanonicalTypeIndex expected_sig_id = sig_id();
    // Imported indices originate in sandbox memory. Validate the selected
    // function before trusting the dispatch signature for stack layout.
    SBXCHECK(
        actual_sig_id == expected_sig_id ||
        GetTypeCanonicalizer()->IsHeapSubtype(actual_sig_id, expected_sig_id));
  }
}

WasmInterpreterRuntime::InstanceScope::InstanceScope(
    WasmInterpreterRuntime* runtime,
    DirectHandle<WasmTrustedInstanceData> trusted_data)
    : runtime_(runtime),
      previous_trusted_data_(runtime->current_trusted_data_) {
  DCHECK(!trusted_data.is_null());
  Isolate* isolate = runtime->isolate_;
  // {runtime} is reached from {trusted_data} through the protected
  // `interpreter_handle` link, and its {module_} was fixed at construction from
  // this same trusted data's module. The DCHECK documents that invariant.
  // The passed {trusted_data} is itself trusted and rooted in the caller's
  // HandleScope, so it stays valid for the lifetime of this scope.
  DCHECK_EQ(trusted_data->module(), runtime->module_);
  runtime->current_trusted_data_ =
      IndirectHandle<WasmTrustedInstanceData>(*trusted_data, isolate);
}

WasmInterpreterRuntime::InstanceScope::~InstanceScope() {
  runtime_->current_trusted_data_ = previous_trusted_data_;
}

// Edge-DrumBrake: thread-local flag used by the differential fuzzer to tell a
// run stopped by --drumbrake-fuzzer-timeout (which raises an "unreachable"
// trap; see WasmStackCheck) apart from a genuine trap. It is thread-local
// because the interpreter runs synchronously on the thread that invokes it, so
// concurrent executions on other threads cannot consume each other's state.
// The accessors are defined out-of-line here so this thread_local storage stays
// internal to the v8 shared library (a thread_local member cannot be
// dllexported on Windows component builds).
thread_local bool WasmInterpreterRuntime::had_fuzzer_timeout_ = false;

void WasmInterpreterRuntime::set_had_fuzzer_timeout() {
  had_fuzzer_timeout_ = true;
}

bool WasmInterpreterRuntime::clear_fuzzer_timeout() {
  bool fired = had_fuzzer_timeout_;
  had_fuzzer_timeout_ = false;
  return fired;
}

WasmInterpreterRuntime::WasmInterpreterRuntime(
    const WasmModule* module, Isolate* isolate,
    DirectHandle<WasmTrustedInstanceData> trusted_data,
    WasmInterpreter::CodeMap* codemap)
    : isolate_(isolate),
      module_(module),
      codemap_(codemap),
      start_function_index_(UINT_MAX),
      trap_function_index_(-1),
      trap_pc_(0),
      current_thread_(nullptr),
      fuzzer_start_time_(base::TimeTicks::Now()),
      instruction_table_(kInstructionTable),
      generic_wasm_to_js_interpreter_wrapper_fn_(
          GeneratedCode<WasmToJSCallSig>::FromAddress(isolate, {}))
#ifdef V8_ENABLE_DRUMBRAKE_TRACING
      ,
      shadow_stack_(nullptr)
#endif  // V8_ENABLE_DRUMBRAKE_TRACING
{
  DCHECK(v8_flags.wasm_jitless);

  // Initialization touches wasm_trusted_instance_data(); publish the trusted
  // data for the duration of these calls. The handle is rooted in the caller's
  // (WasmInterpreter) HandleScope.
  InstanceScope instance_scope(this, trusted_data);

  InitMemoryAddresses();
  InitIndirectFunctionTables();

  // Initialize address of GenericWasmToJSInterpreterWrapper builtin.
  Address wasm_to_js_code_addr_addr =
      isolate->isolate_root() +
      IsolateData::BuiltinEntrySlotOffset(Builtin::kWasmInterpreterCWasmEntry);
  Address wasm_to_js_code_addr =
      *reinterpret_cast<Address*>(wasm_to_js_code_addr_addr);
  generic_wasm_to_js_interpreter_wrapper_fn_ =
      GeneratedCode<WasmToJSCallSig>::FromAddress(isolate,
                                                  wasm_to_js_code_addr);
}

// static
void WasmInterpreterRuntime::UpdateMemoryAddress(
    Isolate* isolate, DirectHandle<WasmTrustedInstanceData> trusted_data,
    uint32_t memory_index) {
  DirectHandle<TrustedManaged<InterpreterHandle>> handle =
      GetOrCreateInterpreterHandle(isolate, trusted_data);
  auto interpreter_handle = handle->get();
  WasmInterpreterRuntime* wasm_runtime =
      handle->raw(DisallowGarbageCollection{})->interpreter()->GetWasmRuntime();
  DCHECK_LT(memory_index, wasm_runtime->module_->memories.size());

  // Publish the trusted data for the duration of this call.
  InstanceScope instance_scope(wasm_runtime, trusted_data);
  wasm_runtime->InitMemoryAddresses();
}

int32_t WasmInterpreterRuntime::MemoryGrow(uint32_t memory_index,
                                           uint32_t delta_pages) {
  HandleScope handle_scope(isolate_);  // Avoid leaking handles.
  DirectHandle<WasmMemoryObject> memory(
      wasm_trusted_instance_data()->memory_object(memory_index), isolate_);
  int32_t result = WasmMemoryObject::Grow(isolate_, memory, delta_pages);
  InitMemoryAddresses();
  return result;
}

void WasmInterpreterRuntime::InitIndirectFunctionTables() {
  int table_count = static_cast<int>(module_->tables.size());
  indirect_call_tables_.resize(table_count);
  for (int table_index = 0; table_index < table_count; ++table_index) {
    PurgeIndirectCallCache(table_index);
  }
}

bool WasmInterpreterRuntime::TableGet(const uint8_t*& current_code,
                                      uint32_t table_index,
                                      uint32_t entry_index,
                                      DirectHandle<Object>* result) {
  // This function assumes that it is executed in a HandleScope.

  auto table = direct_handle(
      Cast<WasmTableObject>(
          wasm_trusted_instance_data()->tables()->get(table_index)),
      isolate_);
  uint32_t table_size = table->current_length();
  if (entry_index >= table_size) {
    SetTrap(MessageTemplate::kWasmTrapTableOutOfBounds, current_code);
    return false;
  }

  *result = WasmTableObject::Get(isolate_, table, entry_index);
  return true;
}

void WasmInterpreterRuntime::TableSet(const uint8_t*& current_code,
                                      uint32_t table_index,
                                      uint32_t entry_index,
                                      DirectHandle<Object> ref) {
  // This function assumes that it is executed in a HandleScope.

  auto table = direct_handle(
      Cast<WasmTableObject>(
          wasm_trusted_instance_data()->tables()->get(table_index)),
      isolate_);
  uint32_t table_size = table->current_length();
  if (entry_index >= table_size) {
    SetTrap(MessageTemplate::kWasmTrapTableOutOfBounds, current_code);
  } else {
    DirectHandle<WasmDispatchTable> dispatch_table(
        wasm_trusted_instance_data()->dispatch_table(table_index), isolate_);
    WasmTableObject::Set(isolate_, table, dispatch_table, entry_index, ref);
  }
}

void WasmInterpreterRuntime::TableInit(const uint8_t*& current_code,
                                       uint32_t table_index,
                                       uint32_t element_segment_index,
                                       uint32_t dst, uint32_t src,
                                       uint32_t size) {
  HandleScope scope(isolate_);  // Avoid leaking handles.

  // The JIT tiers go through the WasmTableInit builtin, which reports a table
  // trap whenever one of the operands does not fit in a Smi. Mirror that so
  // that the trap reason is the same in all tiers.
  if (V8_UNLIKELY(!Smi::IsValid(dst) || !Smi::IsValid(src) ||
                  !Smi::IsValid(size))) {
    SetTrap(MessageTemplate::kWasmTrapTableOutOfBounds, current_code);
    return;
  }

  DirectHandle<WasmTrustedInstanceData> trusted_data =
      wasm_trusted_instance_data();
  PurgeIndirectCallCache(table_index);

  std::optional<MessageTemplate> msg_template =
      WasmTrustedInstanceData::InitTableEntries(
          isolate_, trusted_data, table_index, element_segment_index, dst, src,
          size);
  // See WasmInstanceObject::InitTableEntries.
  if (msg_template == MessageTemplate::kWasmTrapTableOutOfBounds) {
    SetTrap(MessageTemplate::kWasmTrapTableOutOfBounds, current_code);
  } else if (msg_template ==
             MessageTemplate::kWasmTrapElementSegmentOutOfBounds) {
    SetTrap(MessageTemplate::kWasmTrapElementSegmentOutOfBounds, current_code);
  }
}

void WasmInterpreterRuntime::TableCopy(const uint8_t*& current_code,
                                       uint32_t dst_table_index,
                                       uint32_t src_table_index, uint32_t dst,
                                       uint32_t src, uint32_t size) {
  HandleScope scope(isolate_);  // Avoid leaking handles.

  DirectHandle<WasmTrustedInstanceData> trusted_data =
      wasm_trusted_instance_data();
  PurgeIndirectCallCache(dst_table_index);

  if (!WasmTrustedInstanceData::CopyTableEntries(
          isolate_, trusted_data, dst_table_index, src_table_index, dst, src,
          size)) {
    SetTrap(MessageTemplate::kWasmTrapTableOutOfBounds, current_code);
  }
}

uint32_t WasmInterpreterRuntime::TableGrow(uint32_t table_index, uint32_t delta,
                                           DirectHandle<Object> value) {
  // This function assumes that it is executed in a HandleScope.

  auto table = direct_handle(
      Cast<WasmTableObject>(
          wasm_trusted_instance_data()->tables()->get(table_index)),
      isolate_);
  DirectHandle<WasmDispatchTable> dispatch_table(
      wasm_trusted_instance_data()->dispatch_table(table_index), isolate_);
  return WasmTableObject::Grow(isolate_, table, dispatch_table, delta, value);
}

uint32_t WasmInterpreterRuntime::TableSize(uint32_t table_index) {
  HandleScope handle_scope(isolate_);  // Avoid leaking handles.
  auto table = direct_handle(
      Cast<WasmTableObject>(
          wasm_trusted_instance_data()->tables()->get(table_index)),
      isolate_);
  return table->current_length();
}

void WasmInterpreterRuntime::TableFill(const uint8_t*& current_code,
                                       uint32_t table_index, uint32_t count,
                                       DirectHandle<Object> value,
                                       uint32_t start) {
  // This function assumes that it is executed in a HandleScope.

  auto table = direct_handle(
      Cast<WasmTableObject>(
          wasm_trusted_instance_data()->tables()->get(table_index)),
      isolate_);
  uint32_t table_size = table->current_length();
  if (start + count < start ||  // Check for overflow.
      start + count > table_size) {
    SetTrap(MessageTemplate::kWasmTrapTableOutOfBounds, current_code);
    return;
  }

  if (count == 0) {
    return;
  }
  DirectHandle<WasmDispatchTable> dispatch_table(
      wasm_trusted_instance_data()->dispatch_table(table_index), isolate_);
  WasmTableObject::Fill(isolate_, table, dispatch_table, start, value, count);
}

bool WasmInterpreterRuntime::MemoryInit(const uint8_t*& current_code,
                                        uint32_t data_segment_index,
                                        uint32_t memory_index, uint64_t dst,
                                        uint64_t src, uint64_t size) {
  DirectHandle<WasmTrustedInstanceData> trusted_data =
      wasm_trusted_instance_data();
  Address dst_addr;
  wasm::WireBytesRef segment_source =
      trusted_data->data_segments()->get(data_segment_index);
  if (!BoundsCheckMemRange(memory_index, dst, &size, &dst_addr) ||
      !base::IsInBounds(src, size,
                        static_cast<uint64_t>(segment_source.length()))) {
    SetTrap(MessageTemplate::kWasmTrapMemOutOfBounds, current_code);
    return false;
  }

  base::Vector<const uint8_t> wire_bytes =
      trusted_data->native_module()->wire_bytes();
  const uint8_t* src_addr = wire_bytes.data() + segment_source.offset() + src;
  std::memmove(reinterpret_cast<void*>(dst_addr),
               reinterpret_cast<const void*>(src_addr), size);
  return true;
}

bool WasmInterpreterRuntime::MemoryCopy(const uint8_t*& current_code,
                                        uint32_t dst_memory_index,
                                        uint32_t src_memory_index, uint64_t dst,
                                        uint64_t src, uint64_t size) {
  Address dst_addr;
  Address src_addr;
  if (!BoundsCheckMemRange(dst_memory_index, dst, &size, &dst_addr) ||
      !BoundsCheckMemRange(src_memory_index, src, &size, &src_addr)) {
    SetTrap(MessageTemplate::kWasmTrapMemOutOfBounds, current_code);
    return false;
  }

  std::memmove(reinterpret_cast<void*>(dst_addr),
               reinterpret_cast<void*>(src_addr), size);
  return true;
}

bool WasmInterpreterRuntime::MemoryFill(const uint8_t*& current_code,
                                        uint32_t memory_index, uint64_t dst,
                                        uint32_t value, uint64_t size) {
  Address dst_addr;
  if (!BoundsCheckMemRange(memory_index, dst, &size, &dst_addr)) {
    SetTrap(MessageTemplate::kWasmTrapMemOutOfBounds, current_code);
    return false;
  }

  std::memset(reinterpret_cast<void*>(dst_addr), value, size);
  return true;
}

// Unpack the values encoded in the given exception. The exception values are
// pushed onto the operand stack.
void WasmInterpreterRuntime::UnpackException(
    uint32_t* sp, const WasmTag& tag, DirectHandle<Object> exception_object,
    uint32_t first_param_slot_index, uint32_t first_param_ref_stack_index) {
  DirectHandle<FixedArray> encoded_values = GetExceptionValuesField(
      isolate_, Cast<WasmExceptionPackage>(exception_object));
  // Snapshot the length before the SBXCHECK: encoded_values->length() reads
  // an in-sandbox field, and SBXCHECK's arguments are evaluated under
  // DisallowSandboxAccess.
  const uint32_t encoded_values_length =
      static_cast<uint32_t>(encoded_values->length());
  SBXCHECK_LE(WasmExceptionPackage::GetEncodedSize(module_, &tag),
              encoded_values_length);
  // Decode the exception values from the given exception package and push
  // them onto the operand stack. This encoding has to be in sync with other
  // backends so that exceptions can be passed between them.
  const WasmTagSig* sig = tag.sig;
  uint32_t encoded_index = 0;
  uint32_t* p = sp + first_param_slot_index;
  for (size_t i = 0; i < sig->parameter_count(); ++i) {
#ifdef V8_ENABLE_DRUMBRAKE_TRACING
    if (v8_flags.trace_drumbrake_execution) {
      TracePush(sig->GetParam(i).kind(), static_cast<uint32_t>(p - sp));
    }
#endif  // V8_ENABLE_DRUMBRAKE_TRACING

    WasmValue value;
    switch (sig->GetParam(i).kind()) {
      case kI32: {
        uint32_t u32 = 0;
        DecodeI32ExceptionValue(encoded_values, &encoded_index, &u32);
        base::WriteUnalignedValue<uint32_t>(reinterpret_cast<Address>(p), u32);
        p += sizeof(uint32_t) / kSlotSize;
        break;
      }
      case kF32: {
        uint32_t f32_bits = 0;
        DecodeI32ExceptionValue(encoded_values, &encoded_index, &f32_bits);
        float f32 = Float32::FromBits(f32_bits).get_scalar();
        base::WriteUnalignedValue<float>(reinterpret_cast<Address>(p), f32);
        p += sizeof(float) / kSlotSize;
        break;
      }
      case kI64: {
        uint64_t u64 = 0;
        DecodeI64ExceptionValue(encoded_values, &encoded_index, &u64);
        base::WriteUnalignedValue<uint64_t>(reinterpret_cast<Address>(p), u64);
        p += sizeof(uint64_t) / kSlotSize;
        break;
      }
      case kF64: {
        uint64_t f64_bits = 0;
        DecodeI64ExceptionValue(encoded_values, &encoded_index, &f64_bits);
        double f64 = Float64::FromBits(f64_bits).get_scalar();
        base::WriteUnalignedValue<double>(reinterpret_cast<Address>(p), f64);
        p += sizeof(double) / kSlotSize;
        break;
      }
      case kS128: {
        Simd128::int32x4 s128 = {0, 0, 0, 0};
        uint32_t* vals = reinterpret_cast<uint32_t*>(s128.data());
        DecodeI32ExceptionValue(encoded_values, &encoded_index, &vals[0]);
        DecodeI32ExceptionValue(encoded_values, &encoded_index, &vals[1]);
        DecodeI32ExceptionValue(encoded_values, &encoded_index, &vals[2]);
        DecodeI32ExceptionValue(encoded_values, &encoded_index, &vals[3]);
        base::WriteUnalignedValue<Simd128>(reinterpret_cast<Address>(p),
                                           Simd128(s128));
        p += sizeof(Simd128) / kSlotSize;
        break;
      }
      case kRef:
      case kRefNull: {
        DirectHandle<Object> ref(encoded_values->get(encoded_index++),
                                 isolate_);
        const ValueType param_type = sig->GetParam(i);
        // Exception payloads use the same null representation as Wasm values
        // (WasmNull for internal types, JS null for extern types). The
        // encoded values live in the sandbox, so fail closed on a mismatch:
        // a wrong null would bypass the interpreter's typed null checks.
        if (param_type.use_wasm_null()) {
          // JS-thrown null can legitimately flow as a non-null exnref through
          // catch_all_ref / catch_ref and then into tag payloads.
          const bool allow_js_null_exception_ref =
              IsSubtypeOf(param_type.AsNonShared(), kWasmExnRef, module_) &&
              !param_type.is_none_type();
          if (!allow_js_null_exception_ref) {
            SBXCHECK(!i::IsNull(*ref));
          }
        } else {
          const bool is_wasm_null = i::IsWasmNull(*ref);
          SBXCHECK(!is_wasm_null);
        }
        StoreExceptionRef(reinterpret_cast<Address>(p),
                          first_param_ref_stack_index++, ref);
        p += sizeof(WasmRef) / kSlotSize;
        break;
      }
      default:
        UNREACHABLE();
    }
  }
  SBXCHECK_EQ(WasmExceptionPackage::GetEncodedSize(module_, &tag),
              encoded_index);
}

namespace {
// Invalidates the caller's published reentry frame pointer on every return path
// from a callout. A legitimate reentry re-publishes its own frame geometry
// before calling out; one that does not fails BeginExecution's range check
// instead of reusing a stale pointer.
struct InvalidateActivationFrameOnReturn {
  WasmInterpreterThread* thread;
  ~InvalidateActivationFrameOnReturn() { thread->InvalidateActivationFrame(); }
};
}  // namespace

bool WasmInterpreterRuntime::IsJSTag(uint32_t tag_index) const {
  DCHECK_LT(tag_index, module_->tags.size());
  const WasmTagSig* sig = GetWasmTag(tag_index).sig;
  // Reject incompatible signatures before looking up runtime tag objects.
  if (sig->return_count() != 0 || sig->parameter_count() != 1 ||
      sig->GetParam(0) != kWasmExternRef) {
    return false;
  }

  DirectHandle<Object> tag(
      wasm_trusted_instance_data()->tags_table()->get(tag_index), isolate_);
  // JSTag is realm-specific, so compare against the tag from this Wasm
  // instance's native context rather than the isolate's current context.
  Tagged<Context> context = wasm_trusted_instance_data()->native_context();
  DirectHandle<JSObject> js_tag_object(context->wasm_js_tag(), isolate_);
  DirectHandle<WasmTagObject> wasm_tag_object(
      Cast<WasmTagObject>(*js_tag_object), isolate_);
  DirectHandle<Object> js_tag(wasm_tag_object->tag(), isolate_);
  return tag.is_identical_to(js_tag);
}

// Allocate a new exception.
DirectHandle<WasmExceptionPackage>
WasmInterpreterRuntime::CreateWasmExceptionPackage(uint32_t tag_index) const {
  DirectHandle<WasmTrustedInstanceData> trusted_data =
      wasm_trusted_instance_data();
  DirectHandle<WasmExceptionTag> exception_tag(
      Cast<WasmExceptionTag>(trusted_data->tags_table()->get(tag_index)),
      isolate_);
  const WasmTag& tag = GetWasmTag(tag_index);
  uint32_t encoded_size = WasmExceptionPackage::GetEncodedSize(module_, &tag);
  DirectHandle<WasmExceptionPackage> exception_object =
      WasmExceptionPackage::New(isolate_, exception_tag, encoded_size);
  return exception_object;
}

// static
DirectHandle<Object> WasmInterpreterRuntime::GetExceptionTagField(
    Isolate* isolate, DirectHandle<WasmExceptionPackage> exception_package) {
  Tagged<JSObject> object = Cast<JSObject>(*exception_package);
  if (V8_UNLIKELY(!object->HasFastProperties())) {
    // Ordinary JS (e.g. adding then deleting an expando property) can
    // normalize this object to a dictionary-mode map whose instance is
    // shrunk to just the JSObject header, while {GetInObjectPropertyOffset}
    // still returns the same arithmetic offset for index 0. Fall back to the
    // generic, layout-agnostic lookup instead of failing closed: it only
    // reads this object's own private-symbol data property, so it can't run
    // JS, and it works correctly for both fast and dictionary layouts.
    return WasmExceptionPackage::GetExceptionTag(isolate, exception_package);
  }
  // Read the in-object field directly instead of through a property lookup, so
  // a rewritten accessor descriptor can't run JS during exception handling.
  // WasmExceptionPackage::New stores this field the same way.
  // Check the map-derived offset against the fixed, compile-time layout
  // WasmExceptionPackage::New always uses, rather than against other
  // values also derived from this object's map.
  const int instance_size = object->map()->instance_size();
  SBXCHECK_EQ(instance_size, WasmExceptionPackage::kSize);
  const int offset =
      object->GetInObjectPropertyOffset(WasmExceptionPackage::kTagIndex);
  constexpr int kExpectedTagOffset =
      WasmExceptionPackage::kHeaderSize +
      WasmExceptionPackage::kTagIndex * kTaggedSize;
  static_assert(kExpectedTagOffset + kTaggedSize <=
                WasmExceptionPackage::kSize);
  SBXCHECK_EQ(offset, kExpectedTagOffset);
  return direct_handle(object->InObjectPropertyAtOffset(offset), isolate);
}

// static
DirectHandle<FixedArray> WasmInterpreterRuntime::GetExceptionValuesField(
    Isolate* isolate, DirectHandle<WasmExceptionPackage> exception_package) {
  Tagged<JSObject> object = Cast<JSObject>(*exception_package);
  if (V8_UNLIKELY(!object->HasFastProperties())) {
    // See the comment in GetExceptionTagField.
    DirectHandle<Object> values =
        WasmExceptionPackage::GetExceptionValues(isolate, exception_package);
    const bool is_fixed_array = IsFixedArray(*values);
    SBXCHECK(is_fixed_array);
    return Cast<FixedArray>(values);
  }
  // See the comment in GetExceptionTagField: pin the offset to the fixed,
  // compile-time layout of WasmExceptionPackage.
  const int instance_size = object->map()->instance_size();
  SBXCHECK_EQ(instance_size, WasmExceptionPackage::kSize);
  const int offset =
      object->GetInObjectPropertyOffset(WasmExceptionPackage::kValuesIndex);
  constexpr int kExpectedValuesOffset =
      WasmExceptionPackage::kHeaderSize +
      WasmExceptionPackage::kValuesIndex * kTaggedSize;
  static_assert(kExpectedValuesOffset + kTaggedSize <=
                WasmExceptionPackage::kSize);
  SBXCHECK_EQ(offset, kExpectedValuesOffset);
  Tagged<Object> values = object->InObjectPropertyAtOffset(offset);
  // The slot offset comes from the map, so check the type before the callers
  // encode or decode payload values through it.
  const bool is_fixed_array = IsFixedArray(values);
  SBXCHECK(is_fixed_array);
  return direct_handle(Cast<FixedArray>(values), isolate);
}

void WasmInterpreterRuntime::ThrowExceptionImpl(const uint8_t*& code,
                                                uint32_t* sp,
                                                Tagged<Object> exception_object,
                                                bool rethrow) {
  // Keep track of the code offset of the current instruction, which we'll need
  // to calculate the stack trace from Isolate::Throw.
  current_frame_.current_bytecode_ = code;

  DCHECK_NOT_NULL(current_thread_);
  current_thread_->SetCurrentFrame(current_frame_);

  if (rethrow) {
    isolate_->ReThrow(exception_object);
  } else {
    isolate_->Throw(exception_object);
  }
  if (HandleException(sp, code) != WasmInterpreterThread::HANDLED) {
    RedirectCodeToUnwindHandler(code);
  }
}

// Throw a Wasm exception.
void WasmInterpreterRuntime::ThrowException(const uint8_t*& code, uint32_t* sp,
                                            Tagged<Object> exception_object) {
  ThrowExceptionImpl(code, sp, exception_object, false);
}

// Rethrow an existing exception without replacing its original throw metadata.
void WasmInterpreterRuntime::RethrowException(const uint8_t*& code,
                                              uint32_t* sp,
                                              Tagged<Object> exception_object) {
  ThrowExceptionImpl(code, sp, exception_object, true);
}

// Throw a given existing exception caught by the catch block specified.
void WasmInterpreterRuntime::RethrowException(const uint8_t*& code,
                                              uint32_t* sp,
                                              uint32_t catch_block_index) {
  DirectHandle<Object> exception_object =
      current_frame_.GetCaughtException(isolate_, catch_block_index);
  DCHECK(!IsTheHole(*exception_object));
  RethrowException(code, sp, *exception_object);
}

WasmInterpreterRuntime::ExceptionTagMatch
WasmInterpreterRuntime::MatchExceptionTag(DirectHandle<Object> exception_object,
                                          uint32_t tag_index) const {
  if (IsWasmExceptionPackage(*exception_object)) {
    DirectHandle<Object> expected_tag(
        wasm_trusted_instance_data()->tags_table()->get(tag_index), isolate_);
    // The exception was thrown by Wasm code and is wrapped in a
    // WasmExceptionPackage.
    DirectHandle<Object> caught_tag = GetExceptionTagField(
        isolate_, Cast<WasmExceptionPackage>(exception_object));
    DCHECK(IsWasmExceptionTag(*expected_tag));
    // Determine whether the caught tag matches the expected tag in this
    // instance's exception table.
    return expected_tag.is_identical_to(caught_tag)
               ? ExceptionTagMatch::kWasmExceptionPackage
               : ExceptionTagMatch::kNoMatch;
  } else {
    // Check for the special case where the expected tag is WebAssembly.JSTag
    // and the exception is not a WebAssembly.Exception.
    return IsJSTag(tag_index) ? ExceptionTagMatch::kJSTag
                              : ExceptionTagMatch::kNoMatch;
  }
}

void WasmInterpreterRuntime::StoreExceptionRef(Address slot,
                                               uint32_t ref_stack_index,
                                               WasmRef ref) {
  StoreWasmRef(ref_stack_index, ref);
  base::WriteUnalignedValue<WasmRef>(slot, ref);
}

void WasmInterpreterRuntime::StoreExceptionPayload(
    uint32_t* sp, DirectHandle<Object> exception_object, uint32_t tag_index,
    ExceptionTagMatch match, uint32_t first_param_slot_offset,
    uint32_t first_param_ref_stack_index) {
  switch (match) {
    case ExceptionTagMatch::kWasmExceptionPackage:
      DCHECK_LT(tag_index, module_->tags.size());
      UnpackException(sp, module_->tags[tag_index], exception_object,
                      first_param_slot_offset, first_param_ref_stack_index);
      break;
    case ExceptionTagMatch::kJSTag:
      StoreExceptionRef(reinterpret_cast<Address>(sp + first_param_slot_offset),
                        first_param_ref_stack_index, exception_object);
      break;
    case ExceptionTagMatch::kNoMatch:
      UNREACHABLE();
  }
}

// Handle a thrown exception. Returns whether the exception was handled inside
// of wasm. Unwinds the interpreted stack accordingly.
WasmInterpreterThread::ExceptionHandlingResult
WasmInterpreterRuntime::HandleException(uint32_t* sp,
                                        const uint8_t*& current_code) {
  DCHECK_IMPLIES(current_code, current_frame_.current_function_);
  DCHECK_IMPLIES(!current_code, !current_frame_.current_function_);
  DCHECK(isolate_->has_exception());

  bool catchable = current_frame_.current_function_ &&
                   isolate_->is_catchable_by_wasm(isolate_->exception());
  if (catchable) {
    HandleScope scope(isolate_);
    DirectHandle<Object> exception(isolate_->exception(), isolate_);

    // We might need to allocate a new FixedArray<Object> to store the caught
    // exception.
    DCHECK(AllowHeapAllocation::IsAllowed());

    size_t current_code_offset =
        current_code - current_frame_.current_function_->GetCode();
    const WasmEHData::TryBlock* try_block =
        current_frame_.current_function_->GetTryBlock(current_code_offset);
    while (try_block) {
      if (try_block->IsTryTable()) {
        for (const auto& catch_handler : try_block->try_table_catch_handlers) {
          bool is_typed;
          bool has_exception_ref;
          switch (catch_handler.kind) {
            case kCatch:
              is_typed = true;
              has_exception_ref = false;
              break;
            case kCatchRef:
              is_typed = true;
              has_exception_ref = true;
              break;
            case kCatchAll:
              is_typed = false;
              has_exception_ref = false;
              break;
            case kCatchAllRef:
              is_typed = false;
              has_exception_ref = true;
              break;
          }
          ExceptionTagMatch match =
              is_typed ? MatchExceptionTag(exception, catch_handler.tag_index)
                       : ExceptionTagMatch::kNoMatch;
          if (is_typed && match == ExceptionTagMatch::kNoMatch) continue;

          current_code = current_frame_.current_function_->GetCode() +
                         catch_handler.code_offset;
          if (is_typed) {
            StoreExceptionPayload(sp, exception, catch_handler.tag_index, match,
                                  catch_handler.first_param_slot_offset,
                                  catch_handler.first_param_ref_stack_index);
          }

          if (has_exception_ref) {
            StoreExceptionRef(reinterpret_cast<Address>(
                                  sp + catch_handler.exception_ref_slot_offset),
                              catch_handler.exception_ref_stack_index,
                              exception);
          }

          isolate_->clear_exception();
          return WasmInterpreterThread::HANDLED;
        }
      }

      for (const auto& catch_handler : try_block->catch_handlers) {
        if (catch_handler.tag_index < 0) {
          // Catch all.
          current_code = current_frame_.current_function_->GetCode() +
                         catch_handler.code_offset;
          current_frame_.SetCaughtException(
              isolate_, catch_handler.catch_block_index, exception);
          isolate_->clear_exception();
          return WasmInterpreterThread::HANDLED;
        }

        ExceptionTagMatch match =
            MatchExceptionTag(exception, catch_handler.tag_index);
        if (match == ExceptionTagMatch::kNoMatch) continue;

        current_code = current_frame_.current_function_->GetCode() +
                       catch_handler.code_offset;
        auto exception_payload_slot_offsets =
            current_frame_.current_function_
                ->GetExceptionPayloadStartSlotOffsets(
                    catch_handler.catch_block_index);
        StoreExceptionPayload(
            sp, exception, catch_handler.tag_index, match,
            exception_payload_slot_offsets.first_param_slot_offset,
            exception_payload_slot_offsets.first_param_ref_stack_index);
        current_frame_.SetCaughtException(
            isolate_, catch_handler.catch_block_index, exception);
        isolate_->clear_exception();
        return WasmInterpreterThread::HANDLED;
      }
      try_block =
          current_frame_.current_function_->GetParentTryBlock(try_block);
    }
  }

  DCHECK_NOT_NULL(current_thread_);
  current_thread_->Unwinding();
  return WasmInterpreterThread::UNWOUND;
}

std::shared_ptr<BackingStore>
WasmInterpreterRuntime::GetSharedMemoryBackingStore(uint32_t memory_index) {
  Tagged<ProtectedFixedArray> backing_stores =
      wasm_trusted_instance_data()->shared_memory_backing_stores();
  SBXCHECK_LT(memory_index, backing_stores->length().value());
  return TrustedCast<TrustedManaged<BackingStore>>(
             backing_stores->get(memory_index))
      ->get();
}

bool WasmInterpreterRuntime::AllowsAtomicsWait(uint32_t memory_index) const {
  return memory_index < module_->memories.size() &&
         module_->memories[memory_index].is_shared &&
         isolate_->allow_atomics_wait();
}

void WasmInterpreterRuntime::ThrowAtomicsWaitNotAllowed(
    const uint8_t*& current_code) {
  SetTrap(MessageTemplate::kAtomicsOperationNotAllowed, current_code);
  // Same error as thrown by Runtime_WasmI32AtomicWait in the JIT tiers.
  DirectHandle<JSObject> error_obj = isolate_->factory()->NewWasmRuntimeError(
      MessageTemplate::kAtomicsOperationNotAllowed,
      isolate_->factory()->NewStringFromAsciiChecked("Atomics.wait"));
  JSObject::AddProperty(isolate_, error_obj,
                        isolate_->factory()->wasm_uncatchable_symbol(),
                        isolate_->factory()->true_value(), NONE);
  isolate_->Throw(*error_obj);
}

int32_t WasmInterpreterRuntime::AtomicNotify(uint64_t buffer_offset,
                                             uint32_t memory_index,
                                             int32_t val) {
  if (memory_index >= module_->memories.size() ||
      !module_->memories[memory_index].is_shared) {
    return 0;
  } else {
    // Compute the wait location from the trusted memory-base pointer (the
    // same one compiled Wasm code uses for atomic.notify), not from the
    // WasmMemoryObject/JSArrayBuffer.
    void* wait_location = GetMemoryStart(memory_index) + buffer_offset;
    return FutexEmulation::Wake(wait_location, val);
  }
}

int32_t WasmInterpreterRuntime::I32AtomicWait(uint64_t buffer_offset,
                                              uint32_t memory_index,
                                              int32_t val, int64_t timeout) {
  // We might handle interrupts (for example from a debugger) here while we are
  // locked in the futex. We need to make sure that the current activation is
  // up-to-date, if we need to traverse the call stack.
  current_thread_->SetCurrentFrame(current_frame_);

  // FutexEmulation::WaitWasm32 (via WaitSyncImpl) allocates a DirectHandle
  // that, with V8_ENABLE_DIRECT_HANDLE disabled (the default), is a real
  // Handle backed by the ambient HandleScope. Numeric-only Wasm loops use
  // s2s_OnLoopBeginNoRefSlots, which never resets {current_frame_}'s
  // HandleScope, so without a scope of our own here, repeated immediate waits
  // (e.g. a spin-retry loop) would retain one handle per call until the
  // Wasm invocation returns, which can exhaust handle storage.
  HandleScope handle_scope(isolate_);
  auto backing_store = GetSharedMemoryBackingStore(memory_index);
  auto result = FutexEmulation::WaitWasm32(isolate_, backing_store.get(),
                                           buffer_offset, val, timeout);
  return result.ToSmi().value();
}

int32_t WasmInterpreterRuntime::I64AtomicWait(uint64_t buffer_offset,
                                              uint32_t memory_index,
                                              int64_t val, int64_t timeout) {
  // We might handle interrupts (for example from a debugger) here while we are
  // locked in the futex. We need to make sure that the current activation is
  // up-to-date, if we need to traverse the call stack.
  current_thread_->SetCurrentFrame(current_frame_);

  // See the comment in I32AtomicWait: reclaim the DirectHandle that
  // FutexEmulation::WaitWasm64 allocates (when direct handles are disabled)
  // instead of letting it accumulate in the per-call HandleScope, which
  // numeric-only loops (s2s_OnLoopBeginNoRefSlots) never reset.
  HandleScope handle_scope(isolate_);
  auto backing_store = GetSharedMemoryBackingStore(memory_index);
  auto result = FutexEmulation::WaitWasm64(isolate_, backing_store.get(),
                                           buffer_offset, val, timeout);
  return result.ToSmi().value();
}

void WasmInterpreterThread::Activation::CheckReentryStackFramePointer(
    uint8_t* interpreter_fp) const {
  // `interpreter_fp` (== NextFrameAddress()) is where a reentrant JS->Wasm call
  // starts its native frame. A legitimate reentry publishes its geometry from
  // the live caller frame, so it starts at or above that frame's base and
  // within this thread's interpreter stack reservation. Reject anything
  // outside that range: BeginExecution computes `stack_limit - interpreter_fp`,
  // which is only defined for a pointer inside the allocation.
  const Address reentry = reinterpret_cast<Address>(interpreter_fp);
  const Address stack_base = reinterpret_cast<Address>(thread_->stack_mem());
  const Address stack_end =
      stack_base + static_cast<Address>(kInterpreterStackReservationSize);
  // Lower bound: live caller frame base, or the stack base if this activation
  // has no bytecode frame (e.g. entered through an imported function).
  const Address lower_bound =
      current_frame_state_.current_function_ != nullptr
          ? reinterpret_cast<Address>(current_frame_state_.current_sp_)
          : stack_base;
  SBXCHECK_LE(lower_bound, reentry);
  SBXCHECK_LE(reentry, stack_end);
}

void WasmInterpreterRuntime::BeginExecution(
    WasmInterpreterThread* thread, uint32_t func_index, Address frame_pointer,
    uint8_t* interpreter_fp, uint32_t ref_stack_offset,
    const std::vector<WasmValue>* argument_values) {
  current_thread_ = thread;
  start_function_index_ = func_index;

  // Validate the published reentry frame pointer stays within the top caller
  // activation's live frame before we write arguments and slots there.
  thread->ValidateReentrantStackFramePointer(interpreter_fp);

  thread->StartActivation(this, frame_pointer, current_frame_);

  current_frame_.current_function_ = nullptr;
  current_frame_.previous_frame_ = nullptr;
  current_frame_.current_bytecode_ = nullptr;
  current_frame_.current_sp_ = interpreter_fp;
  current_frame_.ref_array_current_sp_ = ref_stack_offset;
  current_frame_.ref_array_frame_size_ = 0;
  current_frame_.thread_ = thread;
#ifdef V8_ENABLE_DRUMBRAKE_TRACING
  current_frame_.current_stack_start_args_ = thread->CurrentStackFrameStart();
#endif  // V8_ENABLE_DRUMBRAKE_TRACING

  const FunctionSig* sig = module_->functions[func_index].sig;
  size_t args_count = 0;
  uint32_t rets_slots_size = 0;
  uint32_t args_slots_size = 0;
  uint32_t ref_rets_count = 0;
  uint32_t ref_args_count = 0;
  WasmBytecode* target_function = GetFunctionBytecode(func_index);
  if (target_function) {
    args_count = target_function->args_count();
    rets_slots_size = target_function->rets_slots_size();
    args_slots_size = target_function->args_slots_size();
    ref_rets_count = target_function->ref_rets_count();
    ref_args_count = target_function->ref_args_count();
  } else {
    // We begin execution by calling an imported function.
    args_count = sig->parameter_count();
    rets_slots_size = WasmBytecode::RetsSizeInSlots(sig);
    args_slots_size = WasmBytecode::ArgsSizeInSlots(sig);
    ref_rets_count = WasmBytecode::RefRetsCount(sig);
    ref_args_count = WasmBytecode::RefArgsCount(sig);
  }

  // Here GC is disabled, we cannot "resize" the reference_stack_ FixedArray
  // before having created Handles for the Ref arguments passed in
  // argument_values.
  HandleScope handle_scope(isolate_);  // Avoid leaking handles.

  DirectHandleVector<Object> ref_args(isolate_);
  if (ref_args_count > 0) {
    ref_args.reserve(ref_args_count);
  }

  uint8_t* p = interpreter_fp + rets_slots_size * kSlotSize;

  // The interpreter stack frame holds slots for return values, arguments,
  // locals, constants and the result of each instruction (the SSA-like
  // registers). For an imported function we don't enter a new interpreter
  // frame, so only the args+rets we write here need to fit.
  size_t required_frame_size =
      target_function ? target_function->frame_size()
                      : (rets_slots_size + args_slots_size) * kSlotSize;
  const uint8_t* stack_limit = thread->StackLimitAddress();
  if (V8_UNLIKELY(stack_limit <= interpreter_fp ||
                  static_cast<size_t>(stack_limit - interpreter_fp) <
                      required_frame_size)) {
    size_t additional_required_size =
        required_frame_size - (stack_limit - interpreter_fp);
    if (!thread->ExpandStack(additional_required_size)) {
      // TODO(paolosev@microsoft.com) - Calculate initial function offset.
      {
        // Raising the stack-overflow RangeError allocates. Both entries into
        // the interpreter hold a DisallowHeapAllocation across this call:
        // Runtime_WasmRunInterpreter, to protect the raw arg buffer, and
        // CallExternalWasmFunction, to protect the raw ref args that
        // StoreRefArgsIntoStackSlots just wrote into the callee's (unscanned)
        // interpreter stack slots. Re-enabling allocation is safe here only
        // because this branch returns without reading either raw buffer again:
        // the JS entry has already boxed its ref arguments into handles, and
        // the cross-instance entry abandons the callee frame it just filled.
        // Keep the allowance as narrow as possible so the invariant stays in
        // force for the rest of the function. Handles created below belong to
        // the HandleScope opened above.
        AllowHeapAllocation allow_allocation;
        isolate_->StackOverflow();
      }
      const pc_t trap_pc = 0;
      SetTrap(MessageTemplate::kWasmTrapUnreachable, trap_pc);
      thread->FinishActivation();
      // Restore the caller's frame state.
      const FrameState* frame_state = thread->GetCurrentActivationFor(this);
      current_frame_ = frame_state ? *frame_state : FrameState();
      return;
    }
  }

  if (argument_values) {
    // We are being called from JS, arguments are passed in the
    // {argument_values} vector.
    for (size_t i = 0; i < argument_values->size(); i++) {
      const WasmValue& value = (*argument_values)[i];
      switch (value.type().kind()) {
        case kI32:
          base::WriteUnalignedValue<int32_t>(reinterpret_cast<Address>(p),
                                             value.to<int32_t>());
          p += sizeof(int32_t);
          break;
        case kI64:
          base::WriteUnalignedValue<int64_t>(reinterpret_cast<Address>(p),
                                             value.to<int64_t>());
          p += sizeof(int64_t);
          break;
        case kF32:
          base::WriteUnalignedValue<float>(reinterpret_cast<Address>(p),
                                           value.to<float>());
          p += sizeof(float);
          break;
        case kF64:
          base::WriteUnalignedValue<double>(reinterpret_cast<Address>(p),
                                            value.to<double>());
          p += sizeof(double);
          break;
        case kRef:
        case kRefNull:
          ref_args.push_back(value.to_ref());
          base::WriteUnalignedValue<uint64_t>(reinterpret_cast<Address>(p),
                                              kSlotsZapValue);
          p += sizeof(WasmRef);
          break;
        case kS128:
        default:
          UNREACHABLE();
      }
    }
  } else {
    // We are being called from Wasm, arguments are already in the stack.
    for (size_t i = 0; i < args_count; i++) {
      switch (sig->GetParam(i).kind()) {
        case kI32:
          p += sizeof(int32_t);
          break;
        case kI64:
          p += sizeof(int64_t);
          break;
        case kF32:
          p += sizeof(float);
          break;
        case kF64:
          p += sizeof(double);
          break;
        case kS128:
          p += sizeof(Simd128);
          break;
        case kRef:
        case kRefNull: {
          DirectHandle<Object> ref =
              base::ReadUnalignedValue<DirectHandle<Object>>(
                  reinterpret_cast<Address>(p));
          ref_args.push_back(ref);
          p += sizeof(WasmRef);
          break;
        }
        default:
          UNREACHABLE();
      }
    }
  }

  {
    // Once we have read ref argument passed on the stack and we have stored
    // them into the ref_args vector of Handles, we can re-enable the GC.
    AllowHeapAllocation allow_gc;

    if (ref_rets_count + ref_args_count > 0) {
      // Reserve space for reference args and return values in the
      // reference_stack_.
      current_thread_->EnsureRefStackSpace(
          current_frame_.ref_array_current_sp_ + ref_rets_count +
          ref_args_count);
      current_frame_.ref_array_frame_size_ = ref_rets_count + ref_args_count;

      uint32_t ref_stack_arg_index = ref_rets_count;
      for (uint32_t ref_arg_index = 0; ref_arg_index < ref_args_count;
           ref_arg_index++) {
        StoreWasmRef(ref_stack_arg_index++, ref_args[ref_arg_index]);
      }
    }
  }
}

void WasmInterpreterRuntime::ContinueExecution(WasmInterpreterThread* thread,
                                               bool called_from_js) {
  DCHECK_NE(start_function_index_, UINT_MAX);

  uint32_t start_function_index = start_function_index_;
  FrameState current_frame = current_frame_;

  const uint8_t* code = nullptr;
  const FunctionSig* sig = nullptr;
  const CanonicalSig* canonicalized_sig = nullptr;
  uint32_t return_count = 0;
  WasmBytecode* target_function = GetFunctionBytecode(start_function_index_);
  if (target_function) {
    sig = target_function->GetFunctionSignature();
    canonicalized_sig = target_function->GetCanonicalFunctionSignature();
    return_count = target_function->return_count();
    ExecuteFunction(code, start_function_index_, target_function->args_count(),
                    0, 0, 0);
  } else {
    sig = module_->functions[start_function_index_].sig;
    CanonicalTypeIndex canonical_sig_index = module_->canonical_sig_id(
        module_->functions[start_function_index_].sig_index);
    canonicalized_sig =
        GetTypeCanonicalizer()->LookupFunctionSignature(canonical_sig_index);
    return_count = static_cast<uint32_t>(sig->return_count());
    ExecuteImportedFunction(code, start_function_index_,
                            static_cast<uint32_t>(sig->parameter_count()), 0, 0,
                            0);
  }

  // If there are Ref types in the set of result types defined in the function
  // signature, they are located from the first ref_stack_ slot of the current
  // Activation.
  uint32_t ref_result_slot_index = 0;

  if (state() == WasmInterpreterThread::State::RUNNING) {
    if (return_count > 0) {
      uint32_t* dst = reinterpret_cast<uint32_t*>(current_frame_.current_sp_);

      if (called_from_js) {
        // We are returning the results to a JS caller, we need to store them
        // into the {function_result_} vector and they will be retrieved via
        // {GetReturnValue}.
        function_result_.resize(return_count);

        // PASS 1: Convert all ref results to JS objects in a GC-rooted
        // container. WasmToJSObject() may allocate and trigger GC (e.g. when
        // creating external JSFunction wrappers for fresh funcrefs). If
        // V8_ENABLE_DIRECT_HANDLE is enabled, a DirectHandle stored in
        // {function_result_} would be a raw Address; because {function_result_}
        // lives on the malloc heap (not on the native stack and not registered
        // with a StrongRootAllocator) it is not visited by conservative stack
        // scanning, so GC would not update those addresses and a later
        // WasmToJSObject() call could leave earlier entries stale. We therefore
        // gather and convert all refs here, keeping them alive in a GC-rooted
        // DirectHandleVector, and only copy them into {function_result_} in
        // PASS 2 where no further allocation happens. Reading the refs via
        // ExtractWasmRef() is safe to interleave with conversion because they
        // are read from the GC-managed reference stack, which GC keeps updated.
        DirectHandleVector<Object> ref_results(isolate_);
        for (size_t index = 0; index < return_count; index++) {
          ValueKind kind = canonicalized_sig->GetReturn(index).kind();
          if (kind == kRef || kind == kRefNull) {
            DirectHandle<Object> ref = ExtractWasmRef(ref_result_slot_index++);
            ref_results.push_back(WasmToJSObject(ref));
          }
        }

        // PASS 2: Store all results into {function_result_}. No allocation
        // happens here, so the raw DirectHandle values copied from
        // {ref_results} remain valid until they are consumed by
        // {GetReturnValue}. The scope below enforces that invariant: it
        // DCHECK-fails if anyone later introduces an allocating call here.
        {
          DisallowGarbageCollection no_gc;
          size_t ref_index = 0;
          for (size_t index = 0; index < return_count; index++) {
            CanonicalValueType ret_value_type =
                canonicalized_sig->GetReturn(index);
            switch (ret_value_type.kind()) {
              case kI32:
                function_result_[index] =
                    WasmValue(base::ReadUnalignedValue<int32_t>(
                        reinterpret_cast<Address>(dst)));
                dst += sizeof(uint32_t) / kSlotSize;
                break;
              case kI64:
                function_result_[index] =
                    WasmValue(base::ReadUnalignedValue<int64_t>(
                        reinterpret_cast<Address>(dst)));
                dst += sizeof(uint64_t) / kSlotSize;
                break;
              case kF32:
                function_result_[index] =
                    WasmValue(base::ReadUnalignedValue<float>(
                        reinterpret_cast<Address>(dst)));
                dst += sizeof(float) / kSlotSize;
                break;
              case kF64:
                function_result_[index] =
                    WasmValue(base::ReadUnalignedValue<double>(
                        reinterpret_cast<Address>(dst)));
                dst += sizeof(double) / kSlotSize;
                break;
              case kRef:
              case kRefNull: {
                function_result_[index] =
                    WasmValue(ref_results[ref_index++], ret_value_type);
                dst += sizeof(WasmRef) / kSlotSize;
                break;
              }
              case kS128:
              default:
                UNREACHABLE();
            }
          }
        }
      } else {
        // We are returning the results on the stack
        for (size_t index = 0; index < return_count; index++) {
          switch (sig->GetReturn(index).kind()) {
            case kI32:
              dst += sizeof(uint32_t) / kSlotSize;
              break;
            case kI64:
              dst += sizeof(uint64_t) / kSlotSize;
              break;
            case kF32:
              dst += sizeof(float) / kSlotSize;
              break;
            case kF64:
              dst += sizeof(double) / kSlotSize;
              break;
            case kS128:
              dst += sizeof(Simd128) / kSlotSize;
              break;
            case kRef:
            case kRefNull: {
              // Make sure the ref result is termporarily stored in a stack
              // slot, to be retrieved by the caller.
              DirectHandle<Object> ref =
                  ExtractWasmRef(ref_result_slot_index++);
              base::WriteUnalignedValue<WasmRef>(reinterpret_cast<Address>(dst),
                                                 ref);
              dst += sizeof(WasmRef) / kSlotSize;
              break;
            }
            default:
              UNREACHABLE();
          }
        }
      }
    }

    DCHECK(current_frame_.caught_exceptions_.is_null());

    start_function_index_ = start_function_index;
    current_frame_ = current_frame;
  } else if (state() == WasmInterpreterThread::State::TRAPPED) {
    MessageTemplate message_id = thread->GetMessageTemplate();
    thread->RaiseException(isolate_, message_id);
  } else if (state() == WasmInterpreterThread::State::EH_UNWINDING) {
    // Uncaught exception.
    thread->Stop();
  } else {
    DCHECK_EQ(state(), WasmInterpreterThread::State::STOPPED);
  }

  // Entry arguments also need retiring when the entry is imported (and never
  // enters ExecuteFunction), or when execution unwinds without returning
  // results.
  if (current_frame.ref_array_frame_size_ > 0) {
    thread->ClearRefStackValues(current_frame.ref_array_current_sp_,
                                current_frame.ref_array_frame_size_);
  }
  thread->FinishActivation();
  const FrameState* frame_state = thread->GetCurrentActivationFor(this);
  current_frame_ = frame_state ? *frame_state : FrameState();
}

void WasmInterpreterRuntime::StoreWasmRef(uint32_t ref_stack_index,
                                          const WasmRef& ref) {
  uint32_t index = ref_stack_index + current_frame_.ref_array_current_sp_;
  if (ref.is_null()) {
    reference_stack()->set_the_hole(isolate_, index);
  } else {
    reference_stack()->set(index, *ref);
  }
}

WasmRef WasmInterpreterRuntime::ExtractWasmRef(uint32_t ref_stack_index) {
  int index =
      static_cast<int>(ref_stack_index) + current_frame_.ref_array_current_sp_;
  DirectHandle<Object> ref(reference_stack()->get(index), isolate_);
  DCHECK(!IsTheHole(*ref));
  return WasmRef(ref);
}

// A tail call should not add an additional stack frame to the interpreter
// stack. This is implemented by unwinding the current stack frame just before
// the tail call.
void WasmInterpreterRuntime::UnwindCurrentStackFrame(
    uint32_t* sp, uint32_t slot_offset, uint32_t rets_size, uint32_t args_size,
    uint32_t rets_refs, uint32_t args_refs, uint32_t ref_stack_fp_offset) {
  // At the moment of the call the interpreter stack is as in the diagram below.
  // A new interpreter frame for the callee function has been initialized, with
  // `R` slots to contain the R return values, followed by {args_size} slots to
  // contain the callee arguments.
  //
  // In order to unwind an interpreter stack frame we just copy the content of
  // the slots that contain the callee arguments into the caller stack frame,
  // just after the slots of the return values. Note that the return call is
  // invalid if the number and types of the return values of the callee function
  // do not exactly match the number and types of the return values of the
  // caller function. Instead, the number of types of the caller and callee
  // functions arguments can differ.
  //
  // The other slots in the caller frame, for const values and locals, will be
  // initialized later in ExecuteFunction().
  //
  // +----------------------+
  // | argA-1               |      ^         ^
  // | ...                  |      |         | ->-----+
  // | ...                  |      |         |        |
  // | arg0                 |    callee      v        |
  // | retR-1               |    frame                |
  // | ...                  |      |                  |
  // | ret0                 |      v                  | copy
  // +----------------------+ (slot_offset)           |
  // | ...                  |      ^                  V
  // | <stack slots>        |      |                  |
  // | <locals slots>       |      |                  |
  // | <const slots>        |      |         ^        |
  // | argN-1               |    caller      | <------+
  // | ...                  |    frame       |
  // | arg0                 |      |         v
  // | retR-1               |      |
  // | ...                  |      |
  // | ret0                 |      v
  // +----------------------+ (0)

  uint8_t* next_sp = reinterpret_cast<uint8_t*>(sp);
  uint8_t* prev_sp = next_sp + slot_offset;
  // Here {args_size} is the number of arguments expected by the function we are
  // calling, which can be different from the number of args of the caller
  // function.
  ::memmove(next_sp + rets_size, prev_sp, args_size);

  // If some of the argument-slots contain Ref values, we need to move them
  // accordingly, in the thread {reference_stack_}.
  if (rets_refs) {
    current_thread_->ClearRefStackValues(current_frame_.ref_array_current_sp_,
                                         rets_refs);
  }
  // Here {args_refs} is the number of reference args expected by the function
  // we are calling, which can be different from the number of reference args of
  // the caller function.
  DCHECK_LE(rets_refs, ref_stack_fp_offset);
  DCHECK_LE(ref_stack_fp_offset + args_refs,
            current_frame_.ref_array_frame_size_);
  // The destination is at or below the source, so forward copying also handles
  // overlapping argument ranges.
  for (uint32_t i = 0; i < args_refs; i++) {
    StoreWasmRef(rets_refs + i, ExtractWasmRef(ref_stack_fp_offset + i));
  }
  uint32_t new_ref_frame_size = rets_refs + args_refs;
  if (current_frame_.ref_array_frame_size_ > new_ref_frame_size) {
    current_thread_->ClearRefStackValues(
        current_frame_.ref_array_current_sp_ + new_ref_frame_size,
        current_frame_.ref_array_frame_size_ - new_ref_frame_size);
  }
  current_frame_.ref_array_frame_size_ = new_ref_frame_size;
}

void WasmInterpreterRuntime::StoreRefArgsIntoStackSlots(
    uint8_t* sp, uint32_t ref_stack_fp_offset, const FunctionSig* sig) {
  // Argument values of type Ref, if present, are already stored in the thread's
  // reference_stack_ starting at index ref_stack_fp_offset + RefRetsCount(sig).
  // We want to temporarily copy the pointers to these object also in the stack
  // slots, because functions WasmInterpreter::RunInterpreter() and
  // WasmInterpreter::CallExternalJSFunction gets all arguments from the stack.

  // TODO(paolosev@microsoft.com) - Too slow?
  ref_stack_fp_offset += WasmBytecode::RefRetsCount(sig);

  size_t args_count = sig->parameter_count();
  sp += WasmBytecode::RetsSizeInSlots(sig) * kSlotSize;
  for (size_t i = 0; i < args_count; i++) {
    switch (sig->GetParam(i).kind()) {
      case kI32:
      case kF32:
        sp += sizeof(int32_t);
        break;
      case kI64:
      case kF64:
        sp += sizeof(int64_t);
        break;
      case kS128:
        sp += sizeof(Simd128);
        break;
      case kRef:
      case kRefNull: {
        WasmRef ref = ExtractWasmRef(ref_stack_fp_offset++);
        base::WriteUnalignedValue<WasmRef>(reinterpret_cast<Address>(sp), ref);
        sp += sizeof(WasmRef);
        break;
      }
      default:
        UNREACHABLE();
    }
  }
}

void WasmInterpreterRuntime::StoreRefResultsIntoRefStack(
    uint8_t* sp, uint32_t ref_stack_fp_offset, const FunctionSig* sig) {
  size_t rets_count = sig->return_count();
  for (size_t i = 0; i < rets_count; i++) {
    switch (sig->GetReturn(i).kind()) {
      case kI32:
      case kF32:
        sp += sizeof(int32_t);
        break;
      case kI64:
      case kF64:
        sp += sizeof(int64_t);
        break;
      case kS128:
        sp += sizeof(Simd128);
        break;
      case kRef:
      case kRefNull:
        StoreWasmRef(ref_stack_fp_offset++, base::ReadUnalignedValue<WasmRef>(
                                                reinterpret_cast<Address>(sp)));
        base::WriteUnalignedValue<uint64_t>(reinterpret_cast<Address>(sp),
                                            kSlotsZapValue);
        sp += sizeof(WasmRef);
        break;
      default:
        UNREACHABLE();
    }
  }
}

void WasmInterpreterRuntime::ExecuteImportedFunction(
    const uint8_t*& code, uint32_t func_index, uint32_t current_stack_size,
    uint32_t ref_stack_fp_offset, uint32_t slot_offset,
    uint32_t return_slot_offset, bool is_tail_call) {
  WasmInterpreterThread* thread = this->thread();
  DCHECK_NOT_NULL(thread);

  // Store a pointer to the current FrameState before leaving the current
  // Activation.
  current_frame_.current_bytecode_ = code;
  // For tail calls, the caller's frame is being replaced, so its
  // caught_exceptions_ GlobalHandle must be freed now to avoid leaking it.
  if (is_tail_call) current_frame_.DisposeCaughtExceptionsArray(isolate_);

  // The imported function may reenter the interpreter, which saves and restores
  // the caller's frame through a non-owning bookmark that cannot carry
  // caught_exceptions_ (see SetCurrentFrame). Hold the caller's caught
  // exceptions on the C++ stack across the call and reattach them to the
  // resumed frame afterwards, so a later rethrow still finds them. The handle
  // is a global handle, so it stays valid across the call.
  Handle<FixedArray> caller_caught_exceptions =
      current_frame_.caught_exceptions_;
  current_frame_.caught_exceptions_ = Handle<FixedArray>::null();

  thread->SetCurrentFrame(current_frame_);
  thread->SetCurrentActivationFrame(
      reinterpret_cast<uint32_t*>(current_frame_.current_sp_ + slot_offset),
      slot_offset, current_stack_size,
      current_frame_.ref_array_current_sp_ + ref_stack_fp_offset,
      ref_stack_fp_offset);

  ExternalCallResult result = CallImportedFunction(
      code, func_index,
      reinterpret_cast<uint32_t*>(current_frame_.current_sp_ + slot_offset),
      current_stack_size, ref_stack_fp_offset, slot_offset);

  // Reattach the caller's caught exceptions to the now-resumed current frame.
  current_frame_.caught_exceptions_ = caller_caught_exceptions;

  if (result == ExternalCallResult::EXTERNAL_EXCEPTION) {
    if (is_tail_call) {
      current_frame_.DisposeCaughtExceptionsArray(isolate_);
      thread->Unwinding();
      RedirectCodeToUnwindHandler(code);
    } else {
      WasmInterpreterThread::ExceptionHandlingResult exception_handling_result =
          HandleException(
              reinterpret_cast<uint32_t*>(current_frame_.current_sp_), code);
      if (exception_handling_result ==
          WasmInterpreterThread::ExceptionHandlingResult::HANDLED) {
        // The exception was caught by Wasm EH. Resume execution,
        // {HandleException} has already updated {code} to point to the first
        // instruction in the catch handler.
        thread->Run();
      } else {
        DCHECK_EQ(exception_handling_result,
                  WasmInterpreterThread::ExceptionHandlingResult::UNWOUND);
        if (thread->state() != WasmInterpreterThread::State::EH_UNWINDING) {
          thread->Stop();
        }
        // Resume execution from s2s_Unwind, which unwinds the Wasm stack
        // frames.
        RedirectCodeToUnwindHandler(code);
      }
    }
  }

  if (is_tail_call) {
    RedirectCodeToUnwindHandler(code);
  }
}

inline DISABLE_CFI_ICALL void CallThroughDispatchTable(
    const uint8_t* code, uint32_t* sp, WasmInterpreterRuntime* wasm_runtime,
    int64_t r0, double fp0) {
  kInstructionTable[ReadFnId(code) & kInstructionTableMask](
      code, sp, wasm_runtime, r0, fp0);
}

void WasmInterpreterRuntime::InitializeRefLocalsRefs(
    const WasmBytecode* target_function) {
  if (V8_UNLIKELY(target_function->ref_locals_count() > 0)) {
    uint32_t ref_stack_index =
        target_function->ref_rets_count() + target_function->ref_args_count();
    for (uint32_t i = 0; i < target_function->locals_count(); i++) {
      ValueType local_type = target_function->local_type(i);
      if (local_type == kWasmExternRef || local_type == kWasmNullExternRef) {
        StoreWasmRef(ref_stack_index++,
                     WasmRef(isolate_->factory()->null_value()));
      } else if (local_type.is_ref()) {
        StoreWasmRef(ref_stack_index++,
                     WasmRef(isolate_->factory()->wasm_null()));
      }
    }
  }
}

bool WasmInterpreterRuntime::InitializeCurrentFrame(
    const WasmBytecode* target_function, const uint8_t*& code) {
  if (!WasmStackCheck(target_function->GetCode(), code)) {
    return false;
  }

  const uint8_t* stack_limit = current_frame_.thread_->StackLimitAddress();
  if (V8_UNLIKELY(stack_limit <= current_frame_.current_sp_ ||
                  !target_function->InitializeSlots(
                      current_frame_.current_sp_,
                      stack_limit - current_frame_.current_sp_))) {
    size_t additional_required_space =
        target_function->frame_size() -
        (stack_limit - current_frame_.current_sp_);
    if (!current_frame_.thread_->ExpandStack(additional_required_space) ||
        !target_function->InitializeSlots(
            current_frame_.current_sp_,
            (stack_limit = current_frame_.thread_->StackLimitAddress()) -
                current_frame_.current_sp_)) {
      SealHandleScope shs(isolate_);
      // {code} still points into the caller's bytecode, so it can't be mapped
      // to a pc in {target_function}; report the trap at the callee's entry.
      SetTrap(MessageTemplate::kWasmTrapUnreachable, pc_t{0});
      RedirectCodeToUnwindHandler(code);
      isolate_->StackOverflow();
      return false;
    }
  }

  uint32_t ref_slots_count = target_function->ref_slots_count();
  DCHECK_LE(current_frame_.ref_array_frame_size_, ref_slots_count);
  if (V8_UNLIKELY(ref_slots_count > 0)) {
    current_thread_->EnsureRefStackSpace(current_frame_.ref_array_current_sp_ +
                                         ref_slots_count);
    current_frame_.ref_array_frame_size_ = ref_slots_count;
    InitializeRefLocalsRefs(target_function);
  }
  return true;
}

// Sets up the current interpreter stack frame to start executing a new function
// with a tail call. Do not move the stack pointer for the interpreter stack,
// and avoids calling WasmInterpreterRuntime::ExecuteFunction(), which would add
// a new C++ stack frame.
void WasmInterpreterRuntime::PrepareTailCall(const uint8_t*& code,
                                             uint32_t func_index,
                                             uint32_t current_stack_size,
                                             uint32_t return_slot_offset) {
  WasmBytecode* target_function = GetFunctionBytecode(func_index);
  DCHECK_NOT_NULL(target_function);

  // Update the current (caller) frame setting current_bytecode_ to the initial
  // instruction of the callee.
  current_frame_.current_function_ = target_function;
  current_frame_.DisposeCaughtExceptionsArray(isolate_);

#ifdef V8_ENABLE_DRUMBRAKE_TRACING
  current_frame_.current_stack_start_locals_ =
      current_frame_.current_stack_start_args_ + target_function->args_count();
  current_frame_.current_stack_start_stack_ =
      current_frame_.current_stack_start_locals_ +
      target_function->locals_count();

  if (v8_flags.trace_drumbrake_execution) {
    Trace("\nTailCallFunction: %d\n", func_index);
    Trace("= > PushFrame #%d(#%d @%d)\n", current_frame_.current_stack_height_,
          func_index, 0);
  }
#endif  // V8_ENABLE_DRUMBRAKE_TRACING

  if (!InitializeCurrentFrame(target_function, code)) {
    return;
  }

#ifdef V8_ENABLE_DRUMBRAKE_TRACING
  uint32_t shadow_stack_offset = 0;
  if (v8_flags.trace_drumbrake_execution) {
    shadow_stack_offset = target_function->rets_slots_size() * kSlotSize;
    for (uint32_t i = 0; i < target_function->args_count(); i++) {
      shadow_stack_offset +=
          TracePush(target_function->arg_type(i).kind(), shadow_stack_offset);
    }

    // Make room for locals in shadow stack
    shadow_stack_offset += target_function->const_slots_size_in_bytes();
    for (size_t i = 0; i < target_function->locals_count(); i++) {
      shadow_stack_offset +=
          TracePush(target_function->local_type(i).kind(), shadow_stack_offset);
    }
  }
#endif  // V8_ENABLE_DRUMBRAKE_TRACING

  code = target_function->GetCode();
}

void WasmInterpreterRuntime::ExecuteFunction(const uint8_t*& code,
                                             uint32_t func_index,
                                             uint32_t current_stack_size,
                                             uint32_t ref_stack_fp_offset,
                                             uint32_t slot_offset,
                                             uint32_t return_slot_offset) {
  // Execute an internal call.
  WasmBytecode* target_function = GetFunctionBytecode(func_index);
  DCHECK_NOT_NULL(target_function);

#ifdef V8_ENABLE_DRUMBRAKE_TRACING
  ShadowStack* prev_shadow_stack = shadow_stack_;
  ShadowStack shadow_stack;
  if (v8_flags.trace_drumbrake_execution) {
    // The `shadow_stack` local outlives all uses of `shadow_stack_` because
    // `shadow_stack_` is restored to `prev_shadow_stack` before this function
    // returns. Suppress the clang lifetime-safety warning for this by-design
    // pattern.
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunknown-warning-option"
#pragma clang diagnostic ignored "-Wlifetime-safety-dangling-field"
#endif
    shadow_stack_ = &shadow_stack;
#if defined(__clang__)
#pragma clang diagnostic pop
#endif
  }
#endif  // V8_ENABLE_DRUMBRAKE_TRACING

  // This HandleScope is used for all handles created in instruction handlers.
  // We reset it every time we get to a backward jump in a loop.
  HandleScope handle_scope(GetIsolate());

  // Update the current (caller) frame setting current_bytecode_ to the current
  // call instruction.
  current_frame_.current_bytecode_ = code;

  FrameState prev_frame_state = current_frame_;
  current_frame_.current_sp_ += slot_offset;
  current_frame_.handle_scope_ = &handle_scope;

#ifdef V8_ENABLE_DRUMBRAKE_TRACING
  current_frame_.current_stack_start_args_ +=
      (current_stack_size - target_function->args_count());
#endif  // V8_ENABLE_DRUMBRAKE_TRACING

  current_frame_.current_function_ = target_function;
  current_frame_.previous_frame_ = &prev_frame_state;
  // Must precede InitializeCurrentFrame(), which sizes and initializes ref
  // slots from this base. Args/rets were already reserved by the caller.
  current_frame_.ref_array_current_sp_ += ref_stack_fp_offset;
  current_frame_.ref_array_frame_size_ =
      target_function->ref_rets_count() + target_function->ref_args_count();
  current_frame_.caught_exceptions_ = Handle<FixedArray>::null();

#ifdef V8_ENABLE_DRUMBRAKE_TRACING
  current_frame_.current_stack_height_++;
  current_frame_.current_stack_start_locals_ =
      current_frame_.current_stack_start_args_ + target_function->args_count();
  current_frame_.current_stack_start_stack_ =
      current_frame_.current_stack_start_locals_ +
      target_function->locals_count();

  if (v8_flags.trace_drumbrake_execution) {
    Trace("\nCallFunction: %d\n", func_index);
    Trace("= > PushFrame #%d(#%d @%d)\n", current_frame_.current_stack_height_,
          func_index, 0);
  }
#endif  // V8_ENABLE_DRUMBRAKE_TRACING

  bool initialized = InitializeCurrentFrame(target_function, code);
  if (initialized) {
#ifdef V8_ENABLE_DRUMBRAKE_TRACING
    uint32_t shadow_stack_offset = 0;
    if (v8_flags.trace_drumbrake_execution) {
      shadow_stack_offset = target_function->rets_slots_size() * kSlotSize;
      for (uint32_t i = 0; i < target_function->args_count(); i++) {
        shadow_stack_offset +=
            TracePush(target_function->arg_type(i).kind(), shadow_stack_offset);
      }

      // Make room for locals in shadow stack
      shadow_stack_offset += target_function->const_slots_size_in_bytes();
      for (size_t i = 0; i < target_function->locals_count(); i++) {
        shadow_stack_offset += TracePush(target_function->local_type(i).kind(),
                                         shadow_stack_offset);
      }
    }
#endif  // V8_ENABLE_DRUMBRAKE_TRACING

    const uint8_t* callee_code = target_function->GetCode();
    int64_t r0 = 0;
    double fp0 = .0;

    // Execute function
    CallThroughDispatchTable(
        callee_code, reinterpret_cast<uint32_t*>(current_frame_.current_sp_),
        this, r0, fp0);
  }

  DCHECK(initialized || state() != WasmInterpreterThread::State::RUNNING);
  uint32_t ref_rets_count = state() == WasmInterpreterThread::State::RUNNING
                                ? target_function->ref_rets_count()
                                : 0;
  uint32_t ref_slots_to_clear =
      current_frame_.ref_array_frame_size_ - ref_rets_count;
  if (V8_UNLIKELY(ref_slots_to_clear > 0)) {
    current_thread_->ClearRefStackValues(
        current_frame_.ref_array_current_sp_ + ref_rets_count,
        ref_slots_to_clear);
  }

#ifdef V8_ENABLE_DRUMBRAKE_TRACING
  shadow_stack_ = prev_shadow_stack;

  if (initialized && v8_flags.trace_drumbrake_execution &&
      shadow_stack_ != nullptr && prev_frame_state.current_function_) {
    for (size_t i = 0; i < target_function->args_count(); i++) {
      TracePop();
    }

    for (size_t i = 0; i < target_function->return_count(); i++) {
      return_slot_offset +=
          TracePush(target_function->return_type(i).kind(), return_slot_offset);
    }
  }
#endif  // V8_ENABLE_DRUMBRAKE_TRACING

  current_frame_.handle_scope_ = nullptr;
  current_frame_.DisposeCaughtExceptionsArray(isolate_);
  current_frame_ = prev_frame_state;

  // Check state.
  WasmInterpreterThread::State current_state = state();
  if (V8_UNLIKELY(current_state != WasmInterpreterThread::State::RUNNING)) {
    switch (current_state) {
      case WasmInterpreterThread::State::EH_UNWINDING:
        DCHECK(isolate_->has_exception());
        if (!current_frame_.current_function_) {
          // We unwound the whole call stack without finding a catch handler.
          current_frame_.thread_->Stop();
          RedirectCodeToUnwindHandler(code);
        } else if (HandleException(
                       reinterpret_cast<uint32_t*>(current_frame_.current_sp_),
                       code) == WasmInterpreterThread::HANDLED) {
          current_frame_.thread_->Run();
        } else {
          // UNWOUND
          RedirectCodeToUnwindHandler(code);
        }
        break;

      case WasmInterpreterThread::State::TRAPPED:
      case WasmInterpreterThread::State::STOPPED:
        RedirectCodeToUnwindHandler(code);
        break;

      default:
        UNREACHABLE();
    }
  }
  // TODO(paolosev@microsoft.com): StackCheck.
}

void WasmInterpreterRuntime::PurgeIndirectCallCache(uint32_t table_index) {
  // SANDBOX SAFETY: `indirect_call_tables_` is an out-of-cage std::vector sized
  // to `module_->tables.size()` (see InitIndirectFunctionTables). Bounds-check
  // unconditionally so that a {table_index} which does not match this runtime's
  // module can never drive an out-of-cage OOB access here or into
  // `module_->tables` below.
  SBXCHECK_LT(table_index, indirect_call_tables_.size());
  const WasmTable& table = module_->tables[table_index];
  if (IsSubtypeOf(table.type, kWasmFuncRef, module_)) {
    size_t length =
        TrustedCast<WasmDispatchTable>(
            wasm_trusted_instance_data()->dispatch_tables()->get(table_index))
            ->length();
    indirect_call_tables_[table_index].resize(length);
    for (size_t i = 0; i < length; i++) {
      indirect_call_tables_[table_index][i] = {};
    }
  }
}

// static
void WasmInterpreterRuntime::ClearIndirectCallCacheEntry(
    Isolate* isolate, DirectHandle<WasmTrustedInstanceData> trusted_data,
    uint32_t table_index, uint32_t entry_index) {
  DirectHandle<TrustedManaged<InterpreterHandle>> handle =
      GetOrCreateInterpreterHandle(isolate, trusted_data);
  auto interpreter_handle = handle->get();
  WasmInterpreterRuntime* wasm_runtime =
      handle->raw(DisallowGarbageCollection{})->interpreter()->GetWasmRuntime();
  // SANDBOX SAFETY: `indirect_call_tables_` is an out-of-cage std::vector.
  // Bounds-check unconditionally (see PurgeIndirectCallCache) so a mismatched
  // {table_index}/{entry_index} can never drive an out-of-cage OOB write.
  SBXCHECK_LT(table_index, wasm_runtime->indirect_call_tables_.size());
  SBXCHECK_LT(entry_index,
              wasm_runtime->indirect_call_tables_[table_index].size());
  wasm_runtime->indirect_call_tables_[table_index][entry_index] = {};
}

// static
void WasmInterpreterRuntime::UpdateIndirectCallTable(
    Isolate* isolate, DirectHandle<WasmTrustedInstanceData> trusted_data,
    uint32_t table_index) {
  DirectHandle<TrustedManaged<InterpreterHandle>> handle =
      GetOrCreateInterpreterHandle(isolate, trusted_data);
  auto interpreter_handle = handle->get();
  WasmInterpreterRuntime* wasm_runtime =
      handle->raw(DisallowGarbageCollection{})->interpreter()->GetWasmRuntime();

  // Publish the trusted data for the duration of this call.
  InstanceScope instance_scope(wasm_runtime, trusted_data);
  wasm_runtime->PurgeIndirectCallCache(table_index);
}

WasmInterpreterRuntime::IndirectCallCheck
WasmInterpreterRuntime::CheckIndirectCallSignature(uint32_t table_index,
                                                   uint32_t entry_index,
                                                   uint32_t sig_index) const {
  const WasmTable& table = module_->tables[table_index];
  bool needs_type_check = !EquivalentTypes(
      table.type.AsNonNull(),
      ValueType::Ref(ModuleTypeIndex({sig_index}), SharedFlag{false},
                     RefTypeKind::kFunction),
      module_, module_);
  bool needs_null_check = table.type.is_nullable();

  // Copied from Liftoff.
  // We do both the type check and the null check by checking the signature,
  // so this shares most code. For the null check we then only check if the
  // stored signature is != -1.
  if (needs_type_check || needs_null_check) {
    const IndirectCallTable& dispatch_table =
        indirect_call_tables_[table_index];
    const wasm::CanonicalTypeIndex real_sig_id =
        dispatch_table[entry_index].sig_index;
    wasm::CanonicalTypeIndex canonical_sig_id =
        module_->canonical_sig_id(ModuleTypeIndex({sig_index}));
    if (!needs_type_check) {
      DCHECK(needs_null_check);
      // Only check for -1 (nulled table entry).
      if (!real_sig_id.valid()) return IndirectCallCheck::kNull;
    } else if (!module_->types[sig_index].is_final) {
      if (real_sig_id == canonical_sig_id) return IndirectCallCheck::kValid;
      if (!real_sig_id.valid()) return IndirectCallCheck::kNull;

      // {real_sig_id} comes from the trusted dispatch table. Check subtyping
      // with the trusted type canonicalizer rather than via RTTs.
      CanonicalValueType expected_type = CanonicalValueType::Ref(
          canonical_sig_id,
          module_->type(ModuleTypeIndex({sig_index})).is_shared,
          RefTypeKind::kFunction);
      return GetTypeCanonicalizer()->IsCanonicalSubtype(real_sig_id,
                                                        expected_type)
                 ? IndirectCallCheck::kValid
                 : IndirectCallCheck::kInvalid;
    } else {
      if (needs_type_check && !real_sig_id.valid()) {
        return IndirectCallCheck::kNull;
      }
      if (real_sig_id != canonical_sig_id) return IndirectCallCheck::kInvalid;
    }
  }

  return IndirectCallCheck::kValid;
}

void WasmInterpreterRuntime::ExecuteIndirectCall(
    const uint8_t*& current_code, uint32_t table_index, uint32_t sig_index,
    uint32_t entry_index, uint32_t stack_pos, uint32_t* sp,
    uint32_t ref_stack_fp_offset, uint32_t slot_offset,
    uint32_t return_slot_offset, bool is_tail_call) {
  DCHECK_LT(table_index, indirect_call_tables_.size());

  IndirectCallTable& table = indirect_call_tables_[table_index];

  // Bounds check against table size.
  DCHECK_GE(
      table.size(),
      TrustedCast<WasmDispatchTable>(
          wasm_trusted_instance_data()->dispatch_tables()->get(table_index))
          ->length());
  if (entry_index >= table.size()) {
    SetTrap(MessageTemplate::kWasmTrapTableOutOfBounds, current_code);
    return;
  }

  if (!table[entry_index]) {
    HandleScope handle_scope(isolate_);  // Avoid leaking handles.

    IndirectFunctionTableEntry entry(isolate_, wasm_trusted_instance_data(),
                                     table_index, entry_index);

    DirectHandle<Object> object_implicit_arg(entry.implicit_arg(), isolate_);
    if (Is<WasmTrustedInstanceData>(*object_implicit_arg)) {
      Tagged<WasmTrustedInstanceData> trusted_instance_object =
          TrustedCast<WasmTrustedInstanceData>(*object_implicit_arg);
      if (trusted_instance_object == *current_trusted_data_) {
        // Same-instance Wasm call.
        uint32_t func_index = entry.function_index();
        DCHECK(func_index != IndirectCallValue::kInvalidFunctionIndex);
        table[entry_index] = IndirectCallValue(
            IndirectCallValue::Mode::kInternalCall, func_index, entry.sig_id());
      } else {
        // Cross-instance call.
        table[entry_index] = IndirectCallValue(
            IndirectCallValue::Mode::kExternalCall,
            IndirectCallValue::kInvalidFunctionIndex, entry.sig_id());
      }
    } else {
      // Call JS function.
      table[entry_index] = IndirectCallValue(
          IndirectCallValue::Mode::kExternalCall,
          IndirectCallValue::kInvalidFunctionIndex, entry.sig_id());
    }
  }

  IndirectCallCheck check_signature_result =
      CheckIndirectCallSignature(table_index, entry_index, sig_index);
  if (check_signature_result == IndirectCallCheck::kNull) {
    SetTrap(MessageTemplate::kWasmTrapNullFunc, current_code);
    return;
  } else if (check_signature_result == IndirectCallCheck::kInvalid) {
    SetTrap(MessageTemplate::kWasmTrapFuncSigMismatch, current_code);
    return;
  }

  IndirectCallValue indirect_call = table[entry_index];
  DCHECK(indirect_call);

  if (indirect_call.mode == IndirectCallValue::Mode::kInternalCall) {
    if (is_tail_call) {
      PrepareTailCall(current_code, indirect_call.func_index, stack_pos,
                      return_slot_offset);
    } else {
      ExecuteFunction(current_code, indirect_call.func_index, stack_pos,
                      ref_stack_fp_offset, slot_offset, return_slot_offset);
      if (state() == WasmInterpreterThread::State::TRAPPED ||
          state() == WasmInterpreterThread::State::STOPPED ||
          state() == WasmInterpreterThread::State::EH_UNWINDING) {
        RedirectCodeToUnwindHandler(current_code);
      }
    }
  } else {
    // ExternalCall
    HandleScope handle_scope(isolate_);  // Avoid leaking handles.

    // Store a pointer to the current FrameState before leaving the current
    // Activation.
    WasmInterpreterThread* thread = this->thread();
    current_frame_.current_bytecode_ = current_code;
    // For tail calls, the caller's frame is being replaced, so its
    // caught_exceptions_ GlobalHandle must be freed now to avoid leaking it.
    if (is_tail_call) current_frame_.DisposeCaughtExceptionsArray(isolate_);

    // Preserve the caller's caught_exceptions_ across the reentrant call; see
    // ExecuteImportedFunction for the rationale.
    Handle<FixedArray> caller_caught_exceptions =
        current_frame_.caught_exceptions_;
    current_frame_.caught_exceptions_ = Handle<FixedArray>::null();

    thread->SetCurrentFrame(current_frame_);
    thread->SetCurrentActivationFrame(
        sp, slot_offset, stack_pos,
        current_frame_.ref_array_current_sp_ + ref_stack_fp_offset,
        ref_stack_fp_offset);

    // TODO(paolosev@microsoft.com): Optimize this code.
    IndirectFunctionTableEntry entry(isolate_, wasm_trusted_instance_data(),
                                     table_index, entry_index);
    DirectHandle<Object> object_implicit_arg(entry.implicit_arg(), isolate_);

    // The reference stack was populated according to the callsite signature,
    // so StoreRefArgsIntoStackSlots / StoreRefResultsIntoRefStack must always
    // walk the callsite signature to find ref positions.
    const FunctionSig* callsite_signature = module_->signature({sig_index});

    if (IsWasmTrustedInstanceData(*object_implicit_arg)) {
      // Call Wasm function in a different instance.
      ExternalCallResult result = CallExternalWasmFunction(
          entry.function_index(), object_implicit_arg, callsite_signature,
          sp + slot_offset / kSlotSize, return_slot_offset,
          ref_stack_fp_offset);
      // Reattach the caller's caught exceptions to the now-resumed frame.
      current_frame_.caught_exceptions_ = caller_caught_exceptions;
      if (result == ExternalCallResult::EXTERNAL_EXCEPTION) {
        if (is_tail_call) {
          current_frame_.DisposeCaughtExceptionsArray(isolate_);
          thread->Unwinding();
          RedirectCodeToUnwindHandler(current_code);
        } else {
          AllowHeapAllocation allow_gc;

          const auto exception_handling_result =
              HandleException(sp, current_code);
          if (exception_handling_result ==
              WasmInterpreterThread::ExceptionHandlingResult::HANDLED) {
            thread->Run();
          } else {
            DCHECK_EQ(exception_handling_result,
                      WasmInterpreterThread::ExceptionHandlingResult::UNWOUND);
            // Preserve EH_UNWINDING so enclosing interpreted frames can catch.
            if (thread->state() != WasmInterpreterThread::State::EH_UNWINDING) {
              thread->Stop();
            }
            RedirectCodeToUnwindHandler(current_code);
          }
        }
      }
    } else {
      SBXCHECK(Is<WasmImportData>(*object_implicit_arg));

      // We should not allocate anything in the heap and avoid GCs after we
      // store ref arguments into stack slots.
      DisallowHeapAllocation no_gc;

      // Note that tail calls to host functions do not have to guarantee tail
      // behaviour, so it is ok to recursively allocate C++ stack frames here.
      uint8_t* fp = reinterpret_cast<uint8_t*>(sp) + slot_offset;
      StoreRefArgsIntoStackSlots(fp, ref_stack_fp_offset, callsite_signature);

      // Validate JS return values against the callee's declared signature, to
      // match compiled code (which coerces JS results through a Wasm-to-JS
      // wrapper built from the callee's signature). The callsite signature may
      // be a strict supertype, which would accept return values the callee's
      // type rejects (e.g. a null for a non-nullable declared return).
      // indirect_call.sig_index holds the dispatch table entry's canonical sig
      // (populated from entry.sig_id() during cache fill above), not the
      // callsite immediate (which is the separate sig_index parameter to this
      // function).
      const CanonicalSig* callee_canonical_sig =
          GetTypeCanonicalizer()->LookupFunctionSignature(
              indirect_call.sig_index);

      ExternalCallResult result = CallExternalJSFunction(
          current_code, module_, object_implicit_arg, callsite_signature,
          sp + slot_offset / kSlotSize, slot_offset, callee_canonical_sig);
      // Reattach the caller's caught exceptions to the now-resumed frame.
      current_frame_.caught_exceptions_ = caller_caught_exceptions;
      if (result == ExternalCallResult::EXTERNAL_RETURNED) {
        StoreRefResultsIntoRefStack(fp, ref_stack_fp_offset,
                                    callsite_signature);
      } else {  // ExternalCallResult::EXTERNAL_EXCEPTION
        if (is_tail_call) {
          current_frame_.DisposeCaughtExceptionsArray(isolate_);
          thread->Unwinding();
          RedirectCodeToUnwindHandler(current_code);
        } else {
          AllowHeapAllocation allow_gc;

          const auto exception_handling_result =
              HandleException(sp, current_code);
          if (exception_handling_result ==
              WasmInterpreterThread::ExceptionHandlingResult::HANDLED) {
            thread->Run();
          } else {
            DCHECK_EQ(exception_handling_result,
                      WasmInterpreterThread::ExceptionHandlingResult::UNWOUND);
            // Preserve EH_UNWINDING so enclosing interpreted frames can catch.
            if (thread->state() != WasmInterpreterThread::State::EH_UNWINDING) {
              thread->Stop();
            }
            RedirectCodeToUnwindHandler(current_code);
          }
        }
      }
    }

    if (is_tail_call) {
      // For tail calls to external functions, we need to unwind the callee
      // frame.
      RedirectCodeToUnwindHandler(current_code);
    }
  }
}

void WasmInterpreterRuntime::ExecuteCallRef(
    const uint8_t*& current_code, WasmRef func_ref, uint32_t sig_index,
    uint32_t stack_pos, uint32_t* sp, uint32_t ref_stack_fp_offset,
    uint32_t slot_offset, uint32_t return_slot_offset, bool is_tail_call) {
  // {func_ref} is read from the reference stack. Verify its type before
  // dereferencing its internal function. Null is already trapped by the
  // s2s_CallRef / s2s_ReturnCallRef handlers.
  const bool is_wasm_func_ref = Is<WasmFuncRef>(*func_ref);
  SBXCHECK(is_wasm_func_ref);
  DirectHandle<WasmFuncRef> wasm_func_ref = Cast<WasmFuncRef>(func_ref);
  Tagged<WasmInternalFunction> internal = wasm_func_ref->internal(isolate_);
  DirectHandle<Object> object_implicit_arg{internal->implicit_arg(), isolate_};

  const FunctionSig* signature = module_->signature({sig_index});
  CanonicalTypeIndex expected_sig_index =
      module_->canonical_sig_id(ModuleTypeIndex({sig_index}));
  CanonicalValueType expected_type = CanonicalValueType::Ref(
      expected_sig_index, module_->type(ModuleTypeIndex({sig_index})).is_shared,
      RefTypeKind::kFunction);
  CanonicalTypeIndex actual_sig_index = internal->sig()->index();
  if (V8_UNLIKELY(actual_sig_index != expected_sig_index &&
                  !GetTypeCanonicalizer()->IsCanonicalSubtype(actual_sig_index,
                                                              expected_type))) {
    SetTrap(MessageTemplate::kWasmTrapFuncSigMismatch, current_code);
    return;
  }
  bool hasWasmInstance = IsWasmTrustedInstanceData(*object_implicit_arg);
  if (hasWasmInstance) {
    if (TrustedCast<WasmTrustedInstanceData>(*object_implicit_arg) ==
        *current_trusted_data_) {
      // InternalCall
      uint32_t function_index = internal->function_index();
      if (is_tail_call) {
        PrepareTailCall(current_code, function_index, stack_pos,
                        return_slot_offset);
      } else {
        ExecuteFunction(current_code, function_index, stack_pos,
                        ref_stack_fp_offset, slot_offset, return_slot_offset);
        if (state() == WasmInterpreterThread::State::TRAPPED ||
            state() == WasmInterpreterThread::State::STOPPED ||
            state() == WasmInterpreterThread::State::EH_UNWINDING) {
          RedirectCodeToUnwindHandler(current_code);
        }
      }
      return;
    }
  }

  // ExternalCall
  HandleScope handle_scope(isolate_);  // Avoid leaking handles.

  // Store a pointer to the current FrameState before leaving the current
  // Activation.
  WasmInterpreterThread* thread = this->thread();
  current_frame_.current_bytecode_ = current_code;
  // For tail calls, the caller's frame is being replaced, so its
  // caught_exceptions_ GlobalHandle must be freed now to avoid leaking it.
  if (is_tail_call) current_frame_.DisposeCaughtExceptionsArray(isolate_);

  // Preserve the caller's caught_exceptions_ across the reentrant call; see
  // ExecuteImportedFunction for the rationale.
  Handle<FixedArray> caller_caught_exceptions =
      current_frame_.caught_exceptions_;
  current_frame_.caught_exceptions_ = Handle<FixedArray>::null();

  thread->SetCurrentFrame(current_frame_);
  thread->SetCurrentActivationFrame(
      sp, slot_offset, stack_pos,
      current_frame_.ref_array_current_sp_ + ref_stack_fp_offset,
      ref_stack_fp_offset);

  if (hasWasmInstance) {
    uint32_t function_index = internal->function_index();
    ExternalCallResult result = CallExternalWasmFunction(
        function_index, object_implicit_arg, signature,
        sp + slot_offset / kSlotSize, return_slot_offset, ref_stack_fp_offset);
    // Reattach the caller's caught exceptions to the now-resumed frame.
    current_frame_.caught_exceptions_ = caller_caught_exceptions;
    if (result == ExternalCallResult::EXTERNAL_EXCEPTION) {
      if (is_tail_call) {
        current_frame_.DisposeCaughtExceptionsArray(isolate_);
        thread->Unwinding();
        RedirectCodeToUnwindHandler(current_code);
      } else {
        AllowHeapAllocation allow_gc;

        const auto exception_handling_result =
            HandleException(sp, current_code);
        if (exception_handling_result ==
            WasmInterpreterThread::ExceptionHandlingResult::HANDLED) {
          thread->Run();
        } else {
          DCHECK_EQ(exception_handling_result,
                    WasmInterpreterThread::ExceptionHandlingResult::UNWOUND);
          // Preserve EH_UNWINDING so enclosing interpreted frames can catch.
          if (thread->state() != WasmInterpreterThread::State::EH_UNWINDING) {
            thread->Stop();
          }
          RedirectCodeToUnwindHandler(current_code);
        }
      }
    }
  } else {
    SBXCHECK(Is<WasmImportData>(*object_implicit_arg));

    // We should not allocate anything in the heap and avoid GCs after we
    // store ref arguments into stack slots.
    DisallowHeapAllocation no_gc;

    // Note that tail calls to host functions do not have to guarantee tail
    // behaviour, so it is ok to recursively allocate C++ stack frames here.
    uint8_t* fp = reinterpret_cast<uint8_t*>(sp) + slot_offset;
    StoreRefArgsIntoStackSlots(fp, ref_stack_fp_offset, signature);

    // Use the callee's declared canonical signature for JS return-value
    // validation, matching compiled code's per-import wrapper behavior.
    const CanonicalSig* callee_canonical_sig =
        GetTypeCanonicalizer()->LookupFunctionSignature(
            internal->sig()->index());

    ExternalCallResult result = CallExternalJSFunction(
        current_code, module_, object_implicit_arg, signature,
        sp + slot_offset / kSlotSize, return_slot_offset, callee_canonical_sig);
    // Reattach the caller's caught exceptions to the now-resumed frame.
    current_frame_.caught_exceptions_ = caller_caught_exceptions;
    if (result == ExternalCallResult::EXTERNAL_RETURNED) {
      StoreRefResultsIntoRefStack(fp, ref_stack_fp_offset, signature);
    } else {  // ExternalCallResult::EXTERNAL_EXCEPTION
      if (is_tail_call) {
        current_frame_.DisposeCaughtExceptionsArray(isolate_);
        thread->Unwinding();
        RedirectCodeToUnwindHandler(current_code);
      } else {
        AllowHeapAllocation allow_gc;

        const auto exception_handling_result =
            HandleException(sp, current_code);
        if (exception_handling_result ==
            WasmInterpreterThread::ExceptionHandlingResult::HANDLED) {
          thread->Run();
        } else {
          DCHECK_EQ(exception_handling_result,
                    WasmInterpreterThread::ExceptionHandlingResult::UNWOUND);
          // Preserve EH_UNWINDING so enclosing interpreted frames can catch.
          if (thread->state() != WasmInterpreterThread::State::EH_UNWINDING) {
            thread->Stop();
          }
          RedirectCodeToUnwindHandler(current_code);
        }
      }
    }
  }

  if (is_tail_call) {
    RedirectCodeToUnwindHandler(current_code);
  }
}

ExternalCallResult WasmInterpreterRuntime::CallImportedFunction(
    const uint8_t*& current_code, uint32_t function_index, uint32_t* sp,
    uint32_t current_stack_size, uint32_t ref_stack_fp_offset,
    uint32_t current_slot_offset) {
  DCHECK_GT(module_->num_imported_functions, function_index);
  HandleScope handle_scope(isolate_);  // Avoid leaking handles.

  const FunctionSig* sig = module_->functions[function_index].sig;

  ImportedFunctionEntry entry(wasm_trusted_instance_data(), function_index);
  DirectHandle<Object> object_implicit_arg(entry.implicit_arg(), isolate_);
  int target_function_index = entry.function_index_in_called_module();
  if (target_function_index >= 0) {
    // WasmToWasm call.
    SBXCHECK(IsWasmTrustedInstanceData(*object_implicit_arg));
    DirectHandle<WasmTrustedInstanceData> target_trusted_data(
        TrustedCast<WasmTrustedInstanceData>(*object_implicit_arg), isolate_);
    const WasmModule* target_module = target_trusted_data->module();
    SBXCHECK_GE(static_cast<uint32_t>(target_function_index),
                target_module->num_imported_functions);
    SBXCHECK_LT(static_cast<uint32_t>(target_function_index),
                target_module->functions.size());

    const WasmFunction& imported_function = module_->functions[function_index];
    CanonicalTypeIndex expected_sig_id =
        module_->canonical_sig_id(imported_function.sig_index);
    CanonicalTypeIndex actual_sig_id = target_module->canonical_sig_id(
        target_module->functions[static_cast<uint32_t>(target_function_index)]
            .sig_index);
    CanonicalValueType expected_type = CanonicalValueType::Ref(
        expected_sig_id, module_->type(imported_function.sig_index).is_shared,
        RefTypeKind::kFunction);
    SBXCHECK(GetTypeCanonicalizer()->IsCanonicalSubtype(actual_sig_id,
                                                        expected_type));

    return CallExternalWasmFunction(target_function_index, target_trusted_data,
                                    sig, sp, current_slot_offset,
                                    ref_stack_fp_offset);
  } else {
    // WasmToJS call.
    SBXCHECK(Is<WasmImportData>(*object_implicit_arg));

    // Note that tail calls to host functions do not have to guarantee tail
    // behaviour, so it is ok to recursively allocate C++ stack frames here.

    // We should not allocate anything in the heap and avoid GCs after we store
    // ref arguments into stack slots.
    DisallowHeapAllocation no_gc;

    uint8_t* fp = reinterpret_cast<uint8_t*>(sp);
    StoreRefArgsIntoStackSlots(fp, ref_stack_fp_offset, sig);
    ExternalCallResult result =
        CallExternalJSFunction(current_code, module_, object_implicit_arg, sig,
                               sp, current_slot_offset);
    if (result == ExternalCallResult::EXTERNAL_RETURNED) {
      StoreRefResultsIntoRefStack(fp, ref_stack_fp_offset, sig);
    }
    return result;
  }
}

// static
int WasmInterpreterRuntime::memory_start_offset() {
  return OFFSET_OF(WasmInterpreterRuntime, memory_start_);
}

// static
int WasmInterpreterRuntime::instruction_table_offset() {
  return OFFSET_OF(WasmInterpreterRuntime, instruction_table_);
}

#if defined(V8_ENABLE_DRUMBRAKE_TRACING) && !defined(V8_DRUMBRAKE_BOUNDS_CHECKS)
// static
int WasmInterpreterRuntime::trace_pop_func_offset() {
  return OFFSET_OF(WasmInterpreterRuntime, trace_pop_func_);
}

// static
int WasmInterpreterRuntime::trace_pop2_func_offset() {
  return OFFSET_OF(WasmInterpreterRuntime, trace_pop2_func_);
}

// static
int WasmInterpreterRuntime::trace_push_func_offset() {
  return OFFSET_OF(WasmInterpreterRuntime, trace_push_func_);
}

// static
int WasmInterpreterRuntime::trace_replace_func_offset() {
  return OFFSET_OF(WasmInterpreterRuntime, trace_replace_func_);
}
#endif  // defined(V8_ENABLE_DRUMBRAKE_TRACING) &&
        // !defined(V8_DRUMBRAKE_BOUNDS_CHECKS)

struct StackHandlerMarker {
  Address next;
  Address padding;
};

void WasmInterpreterRuntime::CallWasmToJSBuiltin(
    Isolate* isolate, DirectHandle<Object> object_ref, Address packed_args,
    const FunctionSig* sig) {
  DCHECK(!WasmBytecode::ContainsSimd(sig));
  // Conversions must use the importing realm, not the callable's realm.
  DirectHandle<WasmImportData> import_data =
      TrustedCast<WasmImportData>(object_ref);

  // Save and restore context around invocation and block the
  // allocation of handles without explicit handle scopes.
  SaveContext save(isolate);
  SealHandleScope shs(isolate);

  Address saved_c_entry_fp = *isolate->c_entry_fp_address();
  Address saved_js_entry_sp = *isolate->js_entry_sp_address();
  if (saved_js_entry_sp == kNullAddress) {
    *isolate->js_entry_sp_address() = GetCurrentStackPosition();
  }
  StackHandlerMarker stack_handler;
  stack_handler.next = isolate->thread_local_top()->handler_;
#ifdef V8_USE_ADDRESS_SANITIZER
  stack_handler.padding = GetCurrentStackPosition();
#else
  stack_handler.padding = 0;
#endif
  // {saved_c_entry_fp} can be null if we run the interpreter directly from the
  // fuzzer, not from JS. In this case, we need to break the handler chain.
  isolate->thread_local_top()->handler_ =
      saved_c_entry_fp ? reinterpret_cast<Address>(&stack_handler)
                       : kNullAddress;
  {
    RCS_SCOPE(isolate, RuntimeCallCounterId::kJS_Execution);
    Address result = generic_wasm_to_js_interpreter_wrapper_fn_.Call(
        import_data->native_context().ptr(), packed_args,
        isolate->isolate_root(), sig, saved_c_entry_fp,
        import_data->callable().ptr());
    if (result != WasmToJSInterpreterFrameConstants::kSuccess) {
      isolate->set_exception(Tagged<Object>(result));
    } else {
      current_thread_->Run();
    }
  }

  isolate->thread_local_top()->handler_ = stack_handler.next;
  if (saved_js_entry_sp == kNullAddress) {
    *isolate->js_entry_sp_address() = saved_js_entry_sp;
  }
  *isolate->c_entry_fp_address() = saved_c_entry_fp;
}

// Calls an imported/cross-instance JS function from the interpreter.
//
// Two signatures are involved because the callsite and the callee may differ
// when the callee is reached through a subtype-compatible signature (e.g. an
// indirect call whose declared type is a supertype of the callee's type):
//   - {callsite_sig}: the signature declared at the callsite. Drives the wasm
//     stack/ref-slot layout and argument marshalling, since the interpreter
//     populated those slots according to the callsite.
//   - {callee_canonical_sig}: the callee's declared (canonical) signature, used
//     only to typecheck JS return values, matching the Wasm-to-JS wrapper that
//     compiled code builds from the callee's signature. When null (direct
//     imports, where callsite == callee), {callsite_sig} is used instead.
ExternalCallResult WasmInterpreterRuntime::CallExternalJSFunction(
    const uint8_t*& current_code, const WasmModule* module,
    DirectHandle<Object> object_ref, const FunctionSig* callsite_sig,
    uint32_t* sp, uint32_t return_slot_offset,
    const CanonicalSig* callee_canonical_sig) {
  // Invalidate the published reentry frame pointer on every return path.
  InvalidateActivationFrameOnReturn invalidate_on_return{current_thread_};

  // TODO(paolosev@microsoft.com) Cache IsJSCompatibleSignature result?
  if (!IsJSCompatibleSignature(
          reinterpret_cast<const wasm::CanonicalSig*>(callsite_sig))) {
    AllowHeapAllocation allow_gc;

    isolate_->Throw(*isolate_->factory()->NewTypeError(
        MessageTemplate::kWasmTrapJSTypeError));
    return ExternalCallResult::EXTERNAL_EXCEPTION;
  }

#ifdef V8_ENABLE_DRUMBRAKE_TRACING
  if (v8_flags.trace_drumbrake_execution) {
    Trace("  => Calling external js function\n");
  }
#endif  // V8_ENABLE_DRUMBRAKE_TRACING

  DisallowHeapAllocation no_gc;

  // PASS 1: Convert ref parameters to JS objects in a GC-rooted container.
  // WasmToJSObject() may allocate and trigger GC (e.g. when creating external
  // JSFunction wrappers for fresh funcrefs). We gather all refs here where
  // allocations are safe, then pack them into the non-GC-scanned packer buffer
  // in a second pass with no further allocations.
  //
  // Split into two sub-passes to guard against stale reads from stack_mem_
  // if V8_ENABLE_DIRECT_HANDLE is ever enabled (DirectHandle would then store
  // a raw Address not updated by GC; currently it is disabled in Chromium
  // builds). First we read all WasmRefs out of stack_mem_ under
  // DisallowHeapAllocation so GC cannot run between reads; then we call
  // WasmToJSObject on each GC-rooted ref (GC now allowed).
  DirectHandleVector<Object> ref_args(isolate_);
  ref_args.reserve(callsite_sig->parameter_count());
  {
    // Collect all refs from stack_mem_ (outer DisallowHeapAllocation in
    // effect).
    uint32_t* p = sp + WasmBytecode::RetsSizeInSlots(callsite_sig);
    for (size_t i = 0; i < callsite_sig->parameter_count(); ++i) {
      switch (callsite_sig->GetParam(i).kind()) {
        case kI32:
          p += sizeof(int32_t) / kSlotSize;
          break;
        case kI64:
          p += sizeof(int64_t) / kSlotSize;
          break;
        case kF32:
          p += sizeof(float) / kSlotSize;
          break;
        case kF64:
          p += sizeof(double) / kSlotSize;
          break;
        case kRef:
        case kRefNull:
          ref_args.push_back(
              base::ReadUnalignedValue<WasmRef>(reinterpret_cast<Address>(p)));
          p += sizeof(WasmRef) / kSlotSize;
          break;
        case kS128:
        default:
          UNREACHABLE();
      }
    }
  }
  {
    // Convert gathered refs to JS objects (GC allowed; read only from
    // GC-rooted ref_args, not from stack_mem_).
    AllowHeapAllocation allow_gc;
    for (DirectHandle<Object>& ref : ref_args) {
      ref = WasmToJSObject(ref);
    }
  }

  // PASS 2: Pack all parameters (primitives and converted refs) into the buffer
  // and call the JS function.
  CWasmArgumentsPacker packer(CWasmArgumentsPacker::TotalSize(
      reinterpret_cast<const wasm::CanonicalSig*>(callsite_sig)));
  {
    // Packing the raw refs must not allocate; the only allocation in this
    // block is the JS call below, which re-enables GC via its own nested
    // {AllowHeapAllocation} scope.
    DisallowGarbageCollection no_gc_packing;
    size_t ref_idx = 0;
    uint32_t* p = sp + WasmBytecode::RetsSizeInSlots(callsite_sig);
    for (size_t i = 0; i < callsite_sig->parameter_count(); ++i) {
      switch (callsite_sig->GetParam(i).kind()) {
        case kI32:
          packer.Push(
              base::ReadUnalignedValue<int32_t>(reinterpret_cast<Address>(p)));
          p += sizeof(int32_t) / kSlotSize;
          break;
        case kI64:
          packer.Push(
              base::ReadUnalignedValue<int64_t>(reinterpret_cast<Address>(p)));
          p += sizeof(int64_t) / kSlotSize;
          break;
        case kF32:
          packer.Push(
              base::ReadUnalignedValue<float>(reinterpret_cast<Address>(p)));
          p += sizeof(float) / kSlotSize;
          break;
        case kF64:
          packer.Push(
              base::ReadUnalignedValue<double>(reinterpret_cast<Address>(p)));
          p += sizeof(double) / kSlotSize;
          break;
        case kRef:
        case kRefNull:
          packer.Push(*ref_args[ref_idx++]);
          p += sizeof(WasmRef) / kSlotSize;
          break;
        case kS128:
        default:
          UNREACHABLE();
      }
    }

    DCHECK_NOT_NULL(current_thread_);
    current_thread_->StopExecutionTimer();
    {
      // The enclosing {no_gc_packing} scope is a DisallowGarbageCollection,
      // which disables both heap allocation AND safepoints. Calling into JS
      // runs arbitrary code that must be allowed to allocate and to safepoint
      // (GC). AllowHeapAllocation only re-enables allocation, leaving
      // safepoints disallowed, so an allocation inside the JS callee trips
      // DCHECK(AllowSafepoints::IsAllowed()) in LocalHeap::Safepoint. Use
      // AllowGarbageCollection to re-enable both for the duration of the call.
      AllowGarbageCollection allow_gc;
      CallWasmToJSBuiltin(isolate_, object_ref, packer.argv(), callsite_sig);
    }
    current_thread_->StartExecutionTimer();
  }

#ifdef V8_ENABLE_DRUMBRAKE_TRACING
  if (v8_flags.trace_drumbrake_execution) {
    Trace("  => External js function returned%s\n",
          isolate_->has_exception() ? " with exception" : "");
  }
#endif  // V8_ENABLE_DRUMBRAKE_TRACING

  if (V8_UNLIKELY(isolate_->has_exception())) {
    return ExternalCallResult::EXTERNAL_EXCEPTION;
  }

  // Process return values.
  if (callsite_sig->return_count() > 0) {
    packer.Reset();

    // PASS 1: Convert ref return values in a GC-rooted container.
    // JSToWasmObject() may allocate and trigger GC. Split into two sub-passes
    // for the same reason as the argument PASS 1: if V8_ENABLE_DIRECT_HANDLE
    // were enabled, raw Address values in the packer buffer would not be
    // GC-updated (currently disabled in Chromium builds). First, drain the
    // packer into GC-rooted handles (no GC) before calling JSToWasmObject (GC
    // allowed).
    DirectHandleVector<Object> ref_returns(isolate_);
    ref_returns.reserve(callsite_sig->return_count());
    {
      // Drain packer into ref_returns (outer DisallowHeapAllocation in effect).
      for (size_t i = 0; i < callsite_sig->return_count(); i++) {
        switch (callsite_sig->GetReturn(i).kind()) {
          case kI32:
            packer.Pop<uint32_t>();
            break;
          case kI64:
            packer.Pop<uint64_t>();
            break;
          case kF32:
            packer.Pop<float>();
            break;
          case kF64:
            packer.Pop<double>();
            break;
          case kRef:
          case kRefNull: {
#ifdef V8_COMPRESS_POINTERS
            Address address = packer.Pop<Address>();
            ref_returns.push_back(
                DirectHandle<Object>(Tagged<Object>(address), isolate_));
#else
            CHECK(false);  // Not supported.
#endif  // V8_COMPRESS_POINTERS
            break;
          }
          case kS128:
          default:
            UNREACHABLE();
        }
      }
    }
    {
      // Call JSToWasmObject on each GC-rooted ref (GC allowed).
      AllowHeapAllocation allow_gc;
      CHECK(callee_canonical_sig == nullptr ||
            callee_canonical_sig->return_count() ==
                callsite_sig->return_count());
      size_t ref_idx = 0;
      for (size_t i = 0; i < callsite_sig->return_count(); i++) {
        if (callsite_sig->GetReturn(i).kind() != kRef &&
            callsite_sig->GetReturn(i).kind() != kRefNull) {
          continue;
        }
        DirectHandle<Object>& ref = ref_returns[ref_idx++];
        // Coerce against the callee's declared type when available,
        // otherwise fall back to the callsite type. {ref} is a JS value here;
        // JSToWasmObject() itself maps JS null to wasm_null where needed.
        if (callee_canonical_sig) {
          ref = JSToWasmObject(ref, callee_canonical_sig->GetReturn(i));
        } else {
          ref = JSToWasmObject(ref, callsite_sig->GetReturn(i));
        }
        if (isolate_->has_exception()) {
          return ExternalCallResult::EXTERNAL_EXCEPTION;
        }
      }
    }

    // PASS 2: Write return values to the wasm stack with no allocations.
    // Refs come from the rooted ref_returns container, primitives are read
    // from re-scanning the packer buffer in the same order as PASS 1.
    {
      // No allocation may happen while we copy the raw refs out of the rooted
      // {ref_returns} container onto the wasm stack.
      DisallowGarbageCollection no_gc_returns;
      packer.Reset();
      size_t ref_idx = 0;
      for (size_t i = 0; i < callsite_sig->return_count(); i++) {
        switch (callsite_sig->GetReturn(i).kind()) {
          case kI32:
            base::WriteUnalignedValue<int32_t>(reinterpret_cast<Address>(sp),
                                               packer.Pop<uint32_t>());
            sp += sizeof(uint32_t) / kSlotSize;
            break;
          case kI64:
            base::WriteUnalignedValue<uint64_t>(reinterpret_cast<Address>(sp),
                                                packer.Pop<uint64_t>());
            sp += sizeof(uint64_t) / kSlotSize;
            break;
          case kF32:
            base::WriteUnalignedValue<float>(reinterpret_cast<Address>(sp),
                                             packer.Pop<float>());
            sp += sizeof(float) / kSlotSize;
            break;
          case kF64:
            base::WriteUnalignedValue<double>(reinterpret_cast<Address>(sp),
                                              packer.Pop<double>());
            sp += sizeof(double) / kSlotSize;
            break;
          case kRef:
          case kRefNull:
            packer
                .Pop<Address>();  // Advance offset to stay in sync with PASS 1
            base::WriteUnalignedValue<WasmRef>(reinterpret_cast<Address>(sp),
                                               ref_returns[ref_idx++]);
            sp += sizeof(WasmRef) / kSlotSize;
            break;
          case kS128:
          default:
            UNREACHABLE();
        }
      }
    }
  }

#ifdef V8_ENABLE_DRUMBRAKE_TRACING
  if (v8_flags.trace_drumbrake_execution && shadow_stack_ != nullptr) {
    for (size_t i = 0; i < callsite_sig->parameter_count(); i++) {
      TracePop();
    }

    for (size_t i = 0; i < callsite_sig->return_count(); i++) {
      return_slot_offset +=
          TracePush(callsite_sig->GetReturn(i).kind(), return_slot_offset);
    }
  }
#endif  // V8_ENABLE_DRUMBRAKE_TRACING

  return ExternalCallResult::EXTERNAL_RETURNED;
}

ExternalCallResult WasmInterpreterRuntime::CallExternalWasmFunction(
    uint32_t target_function_index, DirectHandle<Object> object_ref,
    const FunctionSig* sig, uint32_t* sp, uint32_t return_slot_offset,
    uint32_t ref_stack_fp_offset) {
  // Invalidate the published reentry frame pointer on every return path.
  InvalidateActivationFrameOnReturn invalidate_on_return{current_thread_};

#ifdef V8_ENABLE_DRUMBRAKE_TRACING
  if (v8_flags.trace_drumbrake_execution) {
    Trace("  => Calling external wasm function\n");
  }
#endif  // V8_ENABLE_DRUMBRAKE_TRACING

  SBXCHECK(IsWasmTrustedInstanceData(*object_ref));
  // {object_ref} already IS the target's (trusted, out-of-cage)
  // WasmTrustedInstanceData, obtained from the trusted import/dispatch
  // metadata.
  DirectHandle<WasmTrustedInstanceData> target_trusted_data(
      TrustedCast<WasmTrustedInstanceData>(*object_ref), isolate_);
  // Defined targets execute a stack check; import targets would recursively
  // dispatch another import without checking the C++ stack.
  SBXCHECK_GE(target_function_index,
              target_trusted_data->module()->num_imported_functions);
  SBXCHECK_LT(target_function_index,
              target_trusted_data->module()->functions.size());

  // Make sure the WasmInterpreterObject and InterpreterHandle for this
  // Make sure the InterpreterHandle for this instance exists.
  GetOrCreateInterpreterHandle(isolate_, target_trusted_data);

  Address frame_pointer = FindInterpreterEntryFramePointer(isolate_);

  {
    // We should not allocate anything in the heap and avoid GCs after we
    // store ref arguments into stack slots.
    DisallowHeapAllocation no_gc;

    uint8_t* fp = reinterpret_cast<uint8_t*>(sp);
    StoreRefArgsIntoStackSlots(fp, ref_stack_fp_offset, sig);
    // Note that tail calls across WebAssembly module boundaries should
    // guarantee tail behavior, so this implementation does not conform to the
    // spec for a tail call. But it is really difficult to implement
    // cross-instance calls in the interpreter without recursively adding C++
    // stack frames.

    DCHECK(*target_trusted_data != *current_trusted_data_);
    bool success = WasmInterpreterObject::RunInterpreter(
        isolate_, frame_pointer, target_trusted_data, target_function_index,
        fp);
    if (success) {
      StoreRefResultsIntoRefStack(fp, ref_stack_fp_offset, sig);

#ifdef V8_ENABLE_DRUMBRAKE_TRACING
      // Update shadow stack
      if (v8_flags.trace_drumbrake_execution && shadow_stack_ != nullptr) {
        for (size_t i = 0; i < sig->parameter_count(); i++) {
          TracePop();
        }

        for (size_t i = 0; i < sig->return_count(); i++) {
          return_slot_offset +=
              TracePush(sig->GetReturn(i).kind(), return_slot_offset);
        }
      }
#endif  // V8_ENABLE_DRUMBRAKE_TRACING
    }

#ifdef V8_ENABLE_DRUMBRAKE_TRACING
    if (v8_flags.trace_drumbrake_execution) {
      Trace("  => External wasm function returned%s\n",
            success ? "" : " with exception");
    }
#endif  // V8_ENABLE_DRUMBRAKE_TRACING

    return success ? ExternalCallResult::EXTERNAL_RETURNED
                   : ExternalCallResult::EXTERNAL_EXCEPTION;
  }
}

DirectHandle<Map> WasmInterpreterRuntime::RttCanon(uint32_t type_index) const {
  // {managed_object_maps} holds the canonical RTTs for all (shared and
  // non-shared) types on the single trusted instance data.
  DirectHandle<Map> rtt{
      Cast<Map>(
          wasm_trusted_instance_data()->managed_object_maps()->get(type_index)),
      isolate_};
  return rtt;
}

WasmInterpreterRuntime::StructNewResult
WasmInterpreterRuntime::StructNewUninitialized(uint32_t index) const {
  const TypeDefinition& type = module_->types[index];
  const StructType* struct_type = module_->struct_type({index});
  DirectHandle<Map> rtt = RttCanon(index);
  AllocationType allocation =
      type.is_shared ? AllocationType::kSharedOld : AllocationType::kYoung;
  const bool needs_write_barrier = allocation != AllocationType::kYoung;
  return {isolate_->factory()->NewWasmStructUninitialized(struct_type, rtt,
                                                          allocation),
          struct_type, needs_write_barrier};
}

WasmInterpreterRuntime::ArrayNewResult
WasmInterpreterRuntime::ArrayNewUninitialized(uint32_t length,
                                              uint32_t array_index) const {
  const ArrayType* array_type = GetArrayType(array_index);
  const SharedFlag is_shared =
      module_->type(ModuleTypeIndex{array_index}).is_shared;
  if (V8_UNLIKELY(static_cast<int>(length) < 0 ||
                  static_cast<int>(length) >
                      WasmArray::MaxLength(array_type))) {
    return {};
  }

  DirectHandle<Map> rtt = RttCanon(array_index);
  AllocationType allocation =
      is_shared ? AllocationType::kSharedOld : AllocationType::kYoung;
  // Ref-typed element initialization must use a write barrier whenever the
  // backing store is not in (per-isolate) young space. Young-space
  // allocations are scanned in full by the Scavenger, so the barrier can
  // be skipped during initialization.
  const bool needs_write_barrier = allocation != AllocationType::kYoung;
  // Check {rtt}'s element size against the trusted array type; it is used to
  // size the allocation and by the s2s_ArrayNew*/s2s_RefArrayNew* handlers.
  uint32_t expected_element_size = array_type->element_type().value_kind_size();
  uint32_t map_element_size = WasmArray::DecodeElementSizeFromMap(*rtt);
  SBXCHECK_EQ(expected_element_size, map_element_size);
  return {
      {isolate_->factory()->NewWasmArrayUninitialized(length, rtt, allocation),
       isolate_},
      array_type,
      is_shared,
      needs_write_barrier};
}
// Validates the element layout of {map} against the trusted {array_type}.
static void CheckArrayLayout(Tagged<Map> map, const ArrayType* array_type) {
  // Read all in-sandbox values before the checks: SBXCHECK disallows sandbox
  // access while evaluating its arguments.
  const uint32_t trusted_size = array_type->element_type().value_kind_size();
  const bool trusted_is_ref = array_type->element_type().is_ref();
  const CanonicalValueType type_info_type =
      map->wasm_type_info()->element_type();
  const uint32_t type_info_size = type_info_type.value_kind_size();
  const bool type_info_is_ref = type_info_type.is_ref();
  const uint32_t map_size = WasmArray::DecodeElementSizeFromMap(map);
  SBXCHECK_EQ(trusted_size, map_size);
  SBXCHECK_EQ(trusted_size, type_info_size);
  SBXCHECK_EQ(trusted_is_ref, type_info_is_ref);
}

static void CheckArrayObjectLayout(Tagged<Object> object,
                                   const ArrayType* array_type) {
  const bool is_wasm_array = IsWasmArray(object);
  SBXCHECK(is_wasm_array);
  CheckArrayLayout(Cast<WasmArray>(object)->map(), array_type);
}

WasmRef WasmInterpreterRuntime::WasmArrayNewSegment(
    const uint8_t* code, bool is_element, uint32_t array_index,
    uint32_t segment_index, uint32_t offset, uint32_t length) {
  DirectHandle<Map> rtt = RttCanon(array_index);
  // Validate the array layout against the trusted array type.
  CheckArrayLayout(*rtt, GetArrayType(array_index));

  // Call runtime function Runtime_WasmArrayNewSegment. Store the arguments in
  // reverse order and pass a pointer to the first argument, which is the last
  // on the stack.
  //
  // args[args_length] -> |       rtt        |
  //                      |      length      |
  //                      |      offset      |
  //                      |  segment_index   |
  //                      |    is_element    |
  //    first_arg_addr -> | trusted_instance |
  //
  constexpr size_t kArgsLength = 6;
  Address args[kArgsLength] = {rtt->ptr(),
                               IntToSmi(length),
                               IntToSmi(offset),
                               IntToSmi(segment_index),
                               IntToSmi(is_element ? 1 : 0),
                               wasm_trusted_instance_data()->ptr()};
  Address* first_arg_addr = &args[kArgsLength - 1];

  // A runtime function can throw, therefore we need to make sure that the
  // current activation is up-to-date, if we need to traverse the call stack.
  current_frame_.current_bytecode_ = code;
  current_thread_->SetCurrentFrame(current_frame_);

  Address result =
      Runtime_WasmArrayNewSegment(kArgsLength, first_arg_addr, isolate_);
  if (isolate_->has_exception()) return {};

  return direct_handle(Tagged<Object>(result), isolate_);
}

bool WasmInterpreterRuntime::WasmArrayInitSegment(
    const uint8_t* code, bool is_element, uint32_t array_index,
    uint32_t segment_index, WasmRef wasm_array, uint32_t array_offset,
    uint32_t segment_offset, uint32_t length) {
  // Validate the array layout against the trusted array type.
  CheckArrayObjectLayout(*wasm_array, GetArrayType(array_index));

  // Call runtime function Runtime_WasmArrayInitSegment. Store the arguments in
  // reverse order and pass a pointer to the first argument, which is the last
  // on the stack.
  //
  // args[args_length] -> |      length       |
  //                      |  segment_offset   |
  //                      |   array_offset    |
  //                      |    wasm_array     |
  //                      |   segment_index   |
  //                      |    is_element     |
  //    first_arg_addr -> | trusted_instance  |
  //
  constexpr size_t kArgsLength = 7;
  Address args[kArgsLength] = {IntToSmi(length),
                               IntToSmi(segment_offset),
                               IntToSmi(array_offset),
                               (*wasm_array).ptr(),
                               IntToSmi(segment_index),
                               IntToSmi(is_element ? 1 : 0),
                               wasm_trusted_instance_data()->ptr()};
  Address* first_arg_addr = &args[kArgsLength - 1];

  // A runtime function can throw, therefore we need to make sure that the
  // current activation is up-to-date, if we need to traverse the call stack.
  current_frame_.current_bytecode_ = code;
  current_thread_->SetCurrentFrame(current_frame_);

  Runtime_WasmArrayInitSegment(kArgsLength, first_arg_addr, isolate_);
  return (!isolate_->has_exception());
}

bool WasmInterpreterRuntime::WasmArrayCopy(
    WasmRef dest_wasm_array, uint32_t dest_array_index, uint32_t dest_index,
    WasmRef src_wasm_array, uint32_t src_array_index, uint32_t src_index,
    uint32_t length) {
  // Validate both array layouts against their trusted array types.
  CheckArrayObjectLayout(*dest_wasm_array, GetArrayType(dest_array_index));
  CheckArrayObjectLayout(*src_wasm_array, GetArrayType(src_array_index));

  // Call runtime function Runtime_WasmArrayCopy. Store the arguments in reverse
  // order and pass a pointer to the first argument, which is the last on the
  // stack.
  //
  // args[args_length] -> |     length     |
  //                      |   src_index    |
  //                      |   src_array    |
  //                      |   dest_index   |
  //    first_arg_addr -> |   dest_array   |
  //
  constexpr size_t kArgsLength = 5;
  Address args[kArgsLength] = {IntToSmi(length), IntToSmi(src_index),
                               (*src_wasm_array).ptr(), IntToSmi(dest_index),
                               (*dest_wasm_array).ptr()};
  Address* first_arg_addr = &args[kArgsLength - 1];

  // A runtime function can throw, therefore we need to make sure that the
  // current activation is up-to-date, if we need to traverse the call stack.
  current_thread_->SetCurrentFrame(current_frame_);

  Runtime_WasmArrayCopy(kArgsLength, first_arg_addr, isolate_);
  return (!isolate_->has_exception());
}

WasmRef WasmInterpreterRuntime::WasmJSToWasmObject(
    WasmRef extern_ref, ValueType value_type, uint32_t canonical_index) const {
  // Call runtime function Runtime_WasmJSToWasmObject. Store the arguments in
  // reverse order and pass a pointer to the first argument, which is the last
  // on the stack.
  //
  // args[args_length] -> | value_type represent.|
  //    first_arg_addr -> |      extern_ref      |
  //
  constexpr size_t kArgsLength = 2;
  Address args[kArgsLength] = {IntToSmi(value_type.raw_bit_field()),
                               (*extern_ref).ptr()};
  Address* first_arg_addr = &args[kArgsLength - 1];

  // A runtime function can throw, therefore we need to make sure that the
  // current activation is up-to-date, if we need to traverse the call stack.
  current_thread_->SetCurrentFrame(current_frame_);

  Address result =
      Runtime_WasmJSToWasmObject(kArgsLength, first_arg_addr, isolate_);
  if (isolate_->has_exception()) return {};

  return direct_handle(Tagged<Object>(result), isolate_);
}

WasmRef WasmInterpreterRuntime::JSToWasmObject(WasmRef extern_ref,
                                               ValueType type) const {
  // {extern_ref} must be a JS value.
  DCHECK(!IsWasmNull(*extern_ref));
  DirectHandle<Object> result;
  const char* error_message;
  if (wasm::JSToWasmObject(isolate_, module_, extern_ref, type, &error_message)
          .ToHandle(&result)) {
    return result;
  }

  {
    // Only in case of exception it can allocate.
    AllowHeapAllocation allow_gc;

    Tagged<Object> error = isolate_->Throw(*isolate_->factory()->NewTypeError(
        MessageTemplate::kWasmTrapJSTypeError));
    return direct_handle(error, isolate_);
  }
}

WasmRef WasmInterpreterRuntime::JSToWasmObject(WasmRef extern_ref,
                                               CanonicalValueType type) const {
  DCHECK(!IsWasmNull(*extern_ref));
  DirectHandle<Object> result;
  const char* error_message;
  if (wasm::JSToWasmObject(isolate_, extern_ref, type, &error_message)
          .ToHandle(&result)) {
    return result;
  }

  {
    // Only in case of exception it can allocate.
    AllowHeapAllocation allow_gc;

    Tagged<Object> error = isolate_->Throw(*isolate_->factory()->NewTypeError(
        MessageTemplate::kWasmTrapJSTypeError));
    return direct_handle(error, isolate_);
  }
}

WasmRef WasmInterpreterRuntime::WasmToJSObject(WasmRef value) const {
  if (IsWasmNull(*value) || i::IsNull(*value)) {
    return direct_handle(ReadOnlyRoots(isolate_).null_value(), isolate_);
  }
  // Only reach a WasmInternalFunction through the protected pointer of a
  // genuine WasmFuncRef; never cast a raw reference to a trusted object.
  if (Is<WasmFuncRef>(*value)) {
    DirectHandle<WasmInternalFunction> internal(
        Cast<WasmFuncRef>(*value)->internal(isolate_), isolate_);
    Tagged<JSFunction> external;
    if (internal->try_get_external(&external)) {
      return direct_handle(external, isolate_);
    }
    return WasmInternalFunction::GetOrCreateExternal(internal);
  }
  return value;
}

// Implementation similar to Liftoff's SubtypeCheck in
// src\wasm\baseline\liftoff-compiler.cc.
bool WasmInterpreterRuntime::SubtypeCheck(Tagged<Map> rtt,
                                          Tagged<Map> formal_rtt,
                                          uint32_t type_index) const {
  // Constant-time subtyping check: load exactly one candidate RTT from the
  // supertypes list.
  // Step 1: load the WasmTypeInfo.
  Tagged<WasmTypeInfo> type_info = rtt->wasm_type_info();

  // Step 2: check the list's length if needed.
  uint32_t rtt_depth =
      GetSubtypingDepth(module_, ModuleTypeIndex({type_index}));
  if (rtt_depth >= kMinimumSupertypeArraySize &&
      static_cast<uint32_t>(type_info->supertypes_length()) <= rtt_depth) {
    return false;
  }

  // Step 3: load the candidate list slot into {tmp1}, and compare it.
  Tagged<Object> supertype = type_info->supertypes(rtt_depth);
  if (formal_rtt != supertype) return false;
  return true;
}

// Implementation similar to Liftoff's SubtypeCheck in
// src\wasm\baseline\liftoff-compiler.cc.
bool WasmInterpreterRuntime::SubtypeCheck(const WasmRef obj,
                                          const ValueType obj_type,
                                          const DirectHandle<Map> rtt,
                                          const ModuleTypeIndex target_type,
                                          bool null_succeeds) const {
  bool is_cast_from_any = obj_type.is_reference_to(wasm::GenericKind::kAny);

  // Skip the null check if casting from any and not {null_succeeds}.
  // In that case the instance type check will identify null as not being a
  // wasm object and fail.
  if (obj_type.is_nullable()) {
    if (obj_type == kWasmExternRef || obj_type == kWasmNullExternRef) {
      if (i::IsNull(*obj)) return null_succeeds;
    } else {
      if (i::IsWasmNull(*obj)) return null_succeeds;
    }
  }

  // Add Smi check if the source type may store a Smi (i31ref or JS Smi).
  if (IsSubtypeOf(kWasmRefI31, obj_type, module_) && IsSmi(*obj)) {
    return false;
  }

  Tagged<HeapObject> heap_obj;
  if (!TryCast(*obj, &heap_obj)) return false;
  Tagged<Map> obj_map = heap_obj->map();

  if (module_->types[target_type.index].is_final) {
    // In this case, simply check for map equality.
    if (obj_map != *rtt) {
      return false;
    }
  } else {
    // Check for rtt equality, and if not, check if the rtt is a struct/array
    // rtt.
    if (obj_map == *rtt) {
      return true;
    }

    if (is_cast_from_any) {
      // Check for map being a map for a wasm object (struct, array, func).
      InstanceType obj_type1 = obj_map->instance_type();
      if (obj_type1 < FIRST_WASM_OBJECT_TYPE ||
          obj_type1 > LAST_WASM_OBJECT_TYPE) {
        return false;
      }
    }

    return SubtypeCheck(obj_map, *rtt, target_type.index);
  }

  return true;
}

using TypeChecker = bool (*)(const WasmRef obj);

template <TypeChecker type_checker>
bool AbstractTypeCast(Isolate* isolate, const WasmRef obj,
                      const ValueType obj_type, bool null_succeeds) {
  if (WasmInterpreterRuntime::IsNull(isolate, obj, obj_type)) {
    return null_succeeds;
  }
  return type_checker(obj);
}

static bool EqCheck(const WasmRef obj) {
  if (IsSmi(*obj)) {
    return true;
  }
  Tagged<HeapObject> heap_obj;
  if (!TryCast(*obj, &heap_obj)) return false;
  if (i::IsWasmNull(heap_obj)) return false;
  InstanceType instance_type = heap_obj->map()->instance_type();
  return instance_type >= FIRST_WASM_OBJECT_TYPE &&
         instance_type <= LAST_WASM_OBJECT_TYPE;
}
bool WasmInterpreterRuntime::RefIsEq(const WasmRef obj,
                                     const ValueType obj_type,
                                     bool null_succeeds) const {
  return AbstractTypeCast<&EqCheck>(isolate_, obj, obj_type, null_succeeds);
}

static bool I31Check(const WasmRef obj) { return IsSmi(*obj); }
bool WasmInterpreterRuntime::RefIsI31(const WasmRef obj,
                                      const ValueType obj_type,
                                      bool null_succeeds) const {
  return AbstractTypeCast<&I31Check>(isolate_, obj, obj_type, null_succeeds);
}

static bool StructCheck(const WasmRef obj) {
  if (IsSmi(*obj)) {
    return false;
  }
  Tagged<HeapObject> heap_obj;
  if (!TryCast(*obj, &heap_obj)) return false;
  if (i::IsWasmNull(heap_obj)) return false;
  InstanceType instance_type = heap_obj->map()->instance_type();
  return instance_type == WASM_STRUCT_TYPE;
}
bool WasmInterpreterRuntime::RefIsStruct(const WasmRef obj,
                                         const ValueType obj_type,
                                         bool null_succeeds) const {
  return AbstractTypeCast<&StructCheck>(isolate_, obj, obj_type, null_succeeds);
}

static bool ArrayCheck(const WasmRef obj) {
  if (IsSmi(*obj)) {
    return false;
  }
  Tagged<HeapObject> heap_obj;
  if (!TryCast(*obj, &heap_obj)) return false;
  if (i::IsWasmNull(heap_obj)) return false;
  InstanceType instance_type = heap_obj->map()->instance_type();
  return instance_type == WASM_ARRAY_TYPE;
}
bool WasmInterpreterRuntime::RefIsArray(const WasmRef obj,
                                        const ValueType obj_type,
                                        bool null_succeeds) const {
  return AbstractTypeCast<&ArrayCheck>(isolate_, obj, obj_type, null_succeeds);
}

static bool StringCheck(const WasmRef obj) {
  if (IsSmi(*obj)) {
    return false;
  }
  Tagged<HeapObject> heap_obj;
  if (!TryCast(*obj, &heap_obj)) return false;
  if (i::IsWasmNull(heap_obj)) return false;
  InstanceType instance_type = heap_obj->map()->instance_type();
  return instance_type < FIRST_NONSTRING_TYPE;
}
bool WasmInterpreterRuntime::RefIsString(const WasmRef obj,
                                         const ValueType obj_type,
                                         bool null_succeeds) const {
  return AbstractTypeCast<&StringCheck>(isolate_, obj, obj_type, null_succeeds);
}

void WasmInterpreterRuntime::SetTrap(MessageTemplate message_template,
                                     pc_t trap_pc) {
  trap_function_index_ =
      current_frame_.current_function_
          ? current_frame_.current_function_->GetFunctionIndex()
          : 0;
  DCHECK_GE(trap_function_index_, 0);
  DCHECK_LT(trap_function_index_, module_->functions.size());

  trap_pc_ = trap_pc;
  thread()->Trap(message_template, trap_function_index_,
                 static_cast<int>(trap_pc_), current_frame_);
}

void WasmInterpreterRuntime::SetTrap(MessageTemplate message_template,
                                     const uint8_t*& code) {
  SetTrap(message_template,
          current_frame_.current_function_
              ? current_frame_.current_function_->GetPcFromTrapCode(code)
              : 0);
  RedirectCodeToUnwindHandler(code);
}

void WasmInterpreterRuntime::ResetCurrentHandleScope() {
  current_frame_.ResetHandleScope(isolate_);
}

std::vector<WasmInterpreterStackEntry>
WasmInterpreterRuntime::GetInterpretedStack(Address frame_pointer) {
  // The current thread can be nullptr if we throw an exception before calling
  // {BeginExecution}.
  if (current_thread_) {
    WasmInterpreterThread::Activation* activation =
        current_thread_->GetActivation(frame_pointer);
    if (activation) {
      return activation->GetStackTrace();
    }

    if (trap_function_index_ < 0) {
      // It is possible to have a trap before starting to execute Wasm code.
      // This can happen if the JSToWasmObject fails for a type mismatch in the
      // JSToWasmInterpreterWrapper. In this case we know that we were going to
      // execute the initial function {start_function_index_}.
      trap_function_index_ = start_function_index_;
    }

    return {{trap_function_index_, static_cast<int>(trap_pc_)}};
  }

  // It is possible to throw before entering a Wasm function, while converting
  // the args from JS to Wasm, with JSToWasmObject.
  return {{0, 0}};
}

int WasmInterpreterRuntime::GetFunctionIndex(Address frame_pointer,
                                             int index) const {
  if (current_thread_) {
    WasmInterpreterThread::Activation* activation =
        current_thread_->GetActivation(frame_pointer);
    if (activation) {
      return activation->GetFunctionIndex(index);
    }
  }
  return -1;
}

void WasmInterpreterRuntime::SetTrapFunctionIndex(int32_t func_index) {
  trap_function_index_ = func_index;
  trap_pc_ = 0;
}

void WasmInterpreterRuntime::PrintStack(uint32_t* sp, RegMode reg_mode,
                                        int64_t r0, double fp0) {
#ifdef V8_ENABLE_DRUMBRAKE_TRACING
  if (tracer_ && tracer_->ShouldTraceFunction(
                     current_frame_.current_function_->GetFunctionIndex())) {
    shadow_stack_->Print(this, sp, current_frame_.current_stack_start_args_,
                         current_frame_.current_stack_start_locals_,
                         current_frame_.current_stack_start_stack_, reg_mode,
                         r0, fp0);
  }
#endif  // V8_ENABLE_DRUMBRAKE_TRACING
}

#ifdef V8_ENABLE_DRUMBRAKE_TRACING
InterpreterTracer* WasmInterpreterRuntime::GetTracer() {
  if (tracer_ == nullptr) tracer_.reset(new InterpreterTracer(-1));
  return tracer_.get();
}

void WasmInterpreterRuntime::Trace(const char* format, ...) {
  if (!current_frame_.current_function_) {
    // This can happen when the entry function is an imported JS function.
    return;
  }
  InterpreterTracer* tracer = GetTracer();
  if (tracer->ShouldTraceFunction(
          current_frame_.current_function_->GetFunctionIndex())) {
    va_list arguments;
    va_start(arguments, format);
    base::OS::VFPrint(tracer->file(), format, arguments);
    va_end(arguments);
    tracer->CheckFileSize();
  }
}
#endif  // V8_ENABLE_DRUMBRAKE_TRACING

// static
ModuleWireBytes InterpreterHandle::GetBytes(
    Tagged<WasmTrustedInstanceData> trusted_data) {
  return ModuleWireBytes{trusted_data->native_module()->wire_bytes()};
}

InterpreterHandle::InterpreterHandle(
    Isolate* isolate, DirectHandle<WasmTrustedInstanceData> trusted_data)
    : isolate_(isolate),
      module_(trusted_data->module()),
      interpreter_(isolate, module_, GetBytes(*trusted_data), trusted_data) {}

inline WasmInterpreterThread::State InterpreterHandle::RunExecutionLoop(
    WasmInterpreterThread* thread, bool called_from_js) {
  // If there were Ref values passed as arguments they have already been read
  // in BeginExecution(), so we can re-enable GC.
  AllowHeapAllocation allow_gc;

  bool finished = false;
  WasmInterpreterThread::State state = thread->state();
  if (state != WasmInterpreterThread::State::RUNNING) {
    return state;
  }

  while (!finished) {
    state = ContinueExecution(thread, called_from_js);
    switch (state) {
      case WasmInterpreterThread::State::FINISHED:
      case WasmInterpreterThread::State::RUNNING:
        // Perfect, just break the switch and exit the loop.
        finished = true;
        break;
      case WasmInterpreterThread::State::TRAPPED: {
        if (!isolate_->has_exception()) {
          // An exception handler was found, keep running the loop.
          break;
        }
        thread->Stop();
        [[fallthrough]];
      }
      case WasmInterpreterThread::State::STOPPED:
        // An exception happened, and the current activation was unwound
        // without hitting a local exception handler. All that remains to be
        // done is finish the activation and let the exception propagate.
        DCHECK(isolate_->has_exception());
        return state;  // Either STOPPED or TRAPPED.
      case WasmInterpreterThread::State::EH_UNWINDING: {
        thread->Stop();
        return WasmInterpreterThread::State::STOPPED;
      }
    }
  }
  return state;
}

V8_EXPORT_PRIVATE bool InterpreterHandle::Execute(
    WasmInterpreterThread* thread, Address frame_pointer, uint32_t func_index,
    const std::vector<WasmValue>& argument_values,
    std::vector<WasmValue>& return_values) {
  SBXCHECK_GT(module()->functions.size(), func_index);
  const FunctionSig* sig = module()->functions[func_index].sig;
  SBXCHECK_EQ(sig->parameter_count(), argument_values.size());
  SBXCHECK_EQ(sig->return_count(), return_values.size());

  thread->StartExecutionTimer();
  interpreter_.BeginExecution(thread, func_index, frame_pointer,
                              thread->NextFrameAddress(),
                              thread->NextRefStackOffset(), argument_values);

  WasmInterpreterThread::State state = RunExecutionLoop(thread, true);
  thread->StopExecutionTimer();

  switch (state) {
    case WasmInterpreterThread::RUNNING:
    case WasmInterpreterThread::FINISHED:
      for (unsigned i = 0; i < sig->return_count(); ++i) {
        return_values[i] = interpreter_.GetReturnValue(i);
      }
      return true;

    case WasmInterpreterThread::TRAPPED:
      for (unsigned i = 0; i < sig->return_count(); ++i) {
        return_values[i] = WasmValue(0xDEADBEEF);
      }
      return false;

    case WasmInterpreterThread::STOPPED:
      return false;

    case WasmInterpreterThread::EH_UNWINDING:
      UNREACHABLE();
  }
}

bool InterpreterHandle::Execute(WasmInterpreterThread* thread,
                                Address frame_pointer, uint32_t func_index,
                                uint8_t* interpreter_fp) {
  SBXCHECK_GT(module()->functions.size(), func_index);

  interpreter_.BeginExecution(thread, func_index, frame_pointer,
                              interpreter_fp);
  WasmInterpreterThread::State state = RunExecutionLoop(thread, false);
  return (state == WasmInterpreterThread::RUNNING ||
          state == WasmInterpreterThread::FINISHED);
}

DirectHandle<WasmInstanceObject> InterpreterHandle::GetInstanceObject() {
  DebuggableStackFrameIterator it(isolate_);
  WasmInterpreterEntryFrame* frame =
      WasmInterpreterEntryFrame::cast(it.frame());
  DirectHandle<WasmInstanceObject> instance_obj(frame->wasm_instance(),
                                                isolate_);
  // Check that this is indeed the instance which is connected to this
  // interpreter.
  DCHECK_EQ(this,
            instance_obj->trusted_data(isolate_)->interpreter_handle()->raw(
                DisallowGarbageCollection{}));
  return instance_obj;
}

std::vector<WasmInterpreterStackEntry> InterpreterHandle::GetInterpretedStack(
    Address frame_pointer) {
  return interpreter_.GetInterpretedStack(frame_pointer);
}

int InterpreterHandle::GetFunctionIndex(Address frame_pointer,
                                        int index) const {
  return interpreter_.GetFunctionIndex(frame_pointer, index);
}

void InterpreterHandle::SetTrapFunctionIndex(int32_t func_index) {
  interpreter_.SetTrapFunctionIndex(func_index);
}

}  // namespace wasm
}  // namespace internal
}  // namespace v8
