// Copyright 2024 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_WASM_INTERPRETER_WASM_INTERPRETER_RUNTIME_H_
#define V8_WASM_INTERPRETER_WASM_INTERPRETER_RUNTIME_H_

#if !V8_ENABLE_WEBASSEMBLY
#error This header should only be included if WebAssembly is enabled.
#endif  // !V8_ENABLE_WEBASSEMBLY

#include <limits>
#include <memory>
#include <vector>

#include "src/base/vector.h"
#include "src/execution/simulator.h"
#include "src/wasm/interpreter/wasm-interpreter.h"
#include "src/wasm/wasm-limits.h"

namespace v8 {

namespace internal {
class BackingStore;
class WasmInstanceObject;

namespace wasm {

// Upper bound on the number of stack slots used by the return buffer of a
// JS-to-Wasm interpreter wrapper (one slot per return value, rounded up to an
// even count for 16-byte alignment). The assembly wrappers feed this size to
// MacroAssembler::StackOverflowCheck, which shifts it by
// kSystemPointerSizeLog2.
constexpr size_t kMaxInterpreterWrapperReturnBufferSlots =
    (kV8MaxWasmFunctionReturns + 1) & ~size_t{1};
static_assert(kMaxInterpreterWrapperReturnBufferSlots + 1 <=
                  std::numeric_limits<int32_t>::max(),
              "return buffer slot count must not wrap a 32-bit addition");
static_assert(kMaxInterpreterWrapperReturnBufferSlots <=
                  (std::numeric_limits<intptr_t>::max() >>
                   kSystemPointerSizeLog2),
              "return buffer size in bytes must not overflow a pointer-sized "
              "shift");

class InterpreterTracer;
class WasmBytecodeGenerator;
struct WasmTag;

class WasmInterpreterRuntime {
 public:
  WasmInterpreterRuntime(const WasmModule* module, Isolate* isolate,
                         DirectHandle<WasmTrustedInstanceData> trusted_data,
                         WasmInterpreter::CodeMap* codemap);

  // Edge-DrumBrake: set when a run is stopped by --drumbrake-fuzzer-timeout
  // (see WasmStackCheck). Lets a differential fuzzer tell a timed-out run
  // (whose result is not comparable) apart from a genuine trap, instead of
  // inferring it from the elapsed wall-clock time. The flag is thread-local:
  // the interpreter runs synchronously on the thread that invokes it, so the
  // run that sets it and the fuzzer code that consumes it are always the same
  // thread, while concurrent executions on other threads keep their own copy
  // and cannot consume each other's state. Callers clear it immediately before
  // a measured run (dropping stale state) and again immediately afterward
  // (consuming the result).
  //
  // Defined out-of-line and exported (rather than inline) so the thread-local
  // storage stays inside the v8 shared library on component builds: a
  // thread_local data member cannot be dllexported, and the fuzzer -- which
  // links v8 across the DLL boundary -- calls these functions instead of
  // touching the member directly.
  V8_EXPORT_PRIVATE static void set_had_fuzzer_timeout();
  V8_EXPORT_PRIVATE static bool clear_fuzzer_timeout();

  // RAII scope that publishes the currently-executing WasmTrustedInstanceData
  // to the runtime for the duration of one C++ entry. The handle is rooted in
  // the caller's HandleScope, so the GC keeps it alive while this scope is on
  // the C++ stack. Nested scopes save/restore the previous trusted data, which
  // is required for cross-instance call_indirect / re-entry.
  //
  // Every public method of WasmInterpreterRuntime that ultimately calls
  // wasm_trusted_instance_data() must be invoked while an InstanceScope is
  // active on this runtime (debug DCHECKs enforce this).
  class V8_EXPORT_PRIVATE V8_NODISCARD InstanceScope final {
   public:
    InstanceScope(WasmInterpreterRuntime* runtime,
                  DirectHandle<WasmTrustedInstanceData> trusted_data);
    ~InstanceScope();

    InstanceScope(const InstanceScope&) = delete;
    InstanceScope& operator=(const InstanceScope&) = delete;

   private:
    WasmInterpreterRuntime* const runtime_;
    IndirectHandle<WasmTrustedInstanceData> const previous_trusted_data_;
  };

  inline WasmBytecode* GetFunctionBytecode(uint32_t func_index);

  std::vector<WasmInterpreterStackEntry> GetInterpretedStack(
      Address frame_pointer);

  int GetFunctionIndex(Address frame_pointer, int index) const;

  void SetTrapFunctionIndex(int32_t func_index);

  inline Isolate* GetIsolate() const { return isolate_; }

  inline Address GetGlobalAddress(uint32_t index);
  inline DirectHandle<Object> GetGlobalRef(uint32_t index) const;
  inline void SetGlobalRef(uint32_t index, DirectHandle<Object> ref) const;

  int32_t MemoryGrow(uint32_t memory_index, uint32_t delta_pages);
  inline uint64_t MemorySize(uint32_t memory_index) const;
  inline bool IsMemory64(uint32_t memory_index) const;
  inline uint8_t* GetMemoryStart(uint32_t memory_index) const;
  inline uint8_t* GetMemoryStart() const;
  inline size_t GetMemorySize(uint32_t memory_index) const;
  inline size_t GetMemorySize() const;

  bool MemoryInit(const uint8_t*& current_code, uint32_t data_segment_index,
                  uint32_t memory_index, uint64_t dst, uint64_t src,
                  uint64_t size);
  bool MemoryCopy(const uint8_t*& current_code, uint32_t dst_memory_index,
                  uint32_t src_memory_index, uint64_t dst, uint64_t src,
                  uint64_t size);
  bool MemoryFill(const uint8_t*& current_code, uint32_t memory_index,
                  uint64_t dst, uint32_t value, uint64_t size);

  bool AllowsAtomicsWait(uint32_t memory_index) const;
  void ThrowAtomicsWaitNotAllowed(const uint8_t*& current_code);
  int32_t AtomicNotify(uint64_t effective_index, uint32_t memory_index,
                       int32_t val);
  int32_t I32AtomicWait(uint64_t effective_index, uint32_t memory_index,
                        int32_t val, int64_t timeout);
  int32_t I64AtomicWait(uint64_t effective_index, uint32_t memory_index,
                        int64_t val, int64_t timeout);

  inline bool WasmStackCheck(const uint8_t* current_bytecode,
                             const uint8_t*& code);

  bool TableGet(const uint8_t*& current_code, uint32_t table_index,
                uint32_t entry_index, DirectHandle<Object>* result);
  void TableSet(const uint8_t*& current_code, uint32_t table_index,
                uint32_t entry_index, DirectHandle<Object> ref);
  void TableInit(const uint8_t*& current_code, uint32_t table_index,
                 uint32_t element_segment_index, uint32_t dst, uint32_t src,
                 uint32_t size);
  void TableCopy(const uint8_t*& current_code, uint32_t dst_table_index,
                 uint32_t src_table_index, uint32_t dst, uint32_t src,
                 uint32_t size);
  uint32_t TableGrow(uint32_t table_index, uint32_t delta,
                     DirectHandle<Object> value);
  uint32_t TableSize(uint32_t table_index);
  void TableFill(const uint8_t*& current_code, uint32_t table_index,
                 uint32_t count, DirectHandle<Object> value, uint32_t start);

  static void UpdateIndirectCallTable(
      Isolate* isolate, DirectHandle<WasmTrustedInstanceData> trusted_data,
      uint32_t table_index);
  static void ClearIndirectCallCacheEntry(
      Isolate* isolate, DirectHandle<WasmTrustedInstanceData> trusted_data,
      uint32_t table_index, uint32_t entry_index);

  static void UpdateMemoryAddress(
      Isolate* isolate, DirectHandle<WasmTrustedInstanceData> trusted_data,
      uint32_t memory_index);

  inline void DataDrop(uint32_t index);
  inline void ElemDrop(uint32_t index);

  inline const WasmTag& GetWasmTag(uint32_t tag_index) const {
    return module_->tags[tag_index];
  }
  bool IsJSTag(uint32_t tag_index) const;
  const WasmModule* module() const { return module_; }
  DirectHandle<WasmExceptionPackage> CreateWasmExceptionPackage(
      uint32_t tag_index) const;

  // Read a WasmExceptionPackage's tag/values fields directly from their
  // in-object slots, mirroring WasmExceptionPackage::New. Unlike the shared
  // WasmExceptionPackage::GetExceptionTag/GetExceptionValues helpers, these
  // don't do a generic property lookup, so a rewritten accessor descriptor
  // can't run JS while the interpreter builds or handles an exception.
  static DirectHandle<Object> GetExceptionTagField(
      Isolate* isolate, DirectHandle<WasmExceptionPackage> exception_package);
  static DirectHandle<FixedArray> GetExceptionValuesField(
      Isolate* isolate, DirectHandle<WasmExceptionPackage> exception_package);

  void UnpackException(uint32_t* sp, const WasmTag& tag,
                       DirectHandle<Object> exception_object,
                       uint32_t first_param_slot_index,
                       uint32_t first_param_ref_stack_index);
  void ThrowException(const uint8_t*& code, uint32_t* sp,
                      Tagged<Object> exception_object);
  void RethrowException(const uint8_t*& code, uint32_t* sp,
                        Tagged<Object> exception_object);
  void RethrowException(const uint8_t*& code, uint32_t* sp,
                        uint32_t catch_block_index);

  void BeginExecution(WasmInterpreterThread* thread, uint32_t function_index,
                      Address frame_pointer, uint8_t* interpreter_fp,
                      uint32_t ref_stack_offset,
                      const std::vector<WasmValue>* argument_values = nullptr);
  void ContinueExecution(WasmInterpreterThread* thread, bool called_from_js);

  void ExecuteImportedFunction(const uint8_t*& code, uint32_t func_index,
                               uint32_t current_stack_size,
                               uint32_t ref_stack_fp_offset,
                               uint32_t slot_offset,
                               uint32_t return_slot_offset,
                               bool is_tail_call = false);

  void PrepareTailCall(const uint8_t*& code, uint32_t func_index,
                       uint32_t current_stack_size,
                       uint32_t return_slot_offset);

  void ExecuteFunction(const uint8_t*& code, uint32_t function_index,
                       uint32_t current_stack_size,
                       uint32_t ref_stack_fp_offset, uint32_t slot_offset,
                       uint32_t return_slot_offset);

  void ExecuteIndirectCall(const uint8_t*& current_code, uint32_t table_index,
                           uint32_t sig_index, uint32_t entry_index,
                           uint32_t stack_pos, uint32_t* sp,
                           uint32_t ref_stack_fp_offset, uint32_t slot_offset,
                           uint32_t return_slot_offset, bool is_tail_call);

  void ExecuteCallRef(const uint8_t*& current_code, WasmRef func_ref,
                      uint32_t sig_index, uint32_t stack_pos, uint32_t* sp,
                      uint32_t ref_stack_fp_offset, uint32_t slot_offset,
                      uint32_t return_slot_offset, bool is_tail_call);

  const WasmValue& GetReturnValue(size_t index) const {
    DCHECK_LT(index, function_result_.size());
    return function_result_[index];
  }

  inline bool IsRefNull(DirectHandle<Object> ref) const;
  inline DirectHandle<Object> GetFunctionRef(uint32_t index) const;
  void StoreWasmRef(uint32_t ref_stack_index, const WasmRef& ref);
  WasmRef ExtractWasmRef(uint32_t ref_stack_index);
  void UnwindCurrentStackFrame(uint32_t* sp, uint32_t slot_offset,
                               uint32_t rets_size, uint32_t args_size,
                               uint32_t rets_refs, uint32_t args_refs,
                               uint32_t ref_stack_fp_offset);

  void PrintStack(uint32_t* sp, RegMode reg_mode, int64_t r0, double fp0);

  void SetTrap(MessageTemplate message_template, pc_t trap_pc);
  void SetTrap(MessageTemplate message_template, const uint8_t*& current_code);

  // GC helpers.
  DirectHandle<Map> RttCanon(uint32_t type_index) const;
  struct StructNewResult {
    DirectHandle<WasmStruct> struct_object;
    const StructType* type;
    // See the matching comment on ArrayNewResult::needs_write_barrier.
    bool needs_write_barrier;
  };
  StructNewResult StructNewUninitialized(uint32_t index) const;

  struct ArrayNewResult {
    DirectHandle<WasmArray> array;
    const ArrayType* type;
    SharedFlag is_shared;
    // True when the array was allocated in a space that requires a
    // generational/shared write barrier for ref-typed element stores
    // (i.e. any old-space allocation). For young-space allocations the
    // barrier can be skipped during initialization.
    bool needs_write_barrier;
  };
  ArrayNewResult ArrayNewUninitialized(uint32_t length,
                                       uint32_t array_index) const;

  WasmRef WasmArrayNewSegment(const uint8_t* code, bool is_element,
                              uint32_t array_index, uint32_t segment_index,
                              uint32_t offset, uint32_t length);
  bool WasmArrayInitSegment(const uint8_t* code, bool is_element,
                            uint32_t array_index, uint32_t segment_index,
                            WasmRef wasm_array, uint32_t array_offset,
                            uint32_t segment_offset, uint32_t length);
  bool WasmArrayCopy(WasmRef dest_wasm_array, uint32_t dest_array_index,
                     uint32_t dest_index, WasmRef src_wasm_array,
                     uint32_t src_array_index, uint32_t src_index,
                     uint32_t length);
  WasmRef WasmJSToWasmObject(WasmRef extern_ref, ValueType value_type,
                             uint32_t canonical_index) const;
  WasmRef JSToWasmObject(WasmRef extern_ref, ValueType value_type) const;
  WasmRef WasmToJSObject(WasmRef ref) const;

  inline const ArrayType* GetArrayType(uint32_t array_index) const;
  inline DirectHandle<Object> GetWasmArrayRefElement(Tagged<WasmArray> array,
                                                     uint32_t index) const;
  bool SubtypeCheck(const WasmRef obj, const ValueType obj_type,
                    const DirectHandle<Map> rtt,
                    const ModuleTypeIndex target_type,
                    bool null_succeeds) const;
  bool RefIsEq(const WasmRef obj, const ValueType obj_type,
               bool null_succeeds) const;
  bool RefIsI31(const WasmRef obj, const ValueType obj_type,
                bool null_succeeds) const;
  bool RefIsStruct(const WasmRef obj, const ValueType obj_type,
                   bool null_succeeds) const;
  bool RefIsArray(const WasmRef obj, const ValueType obj_type,
                  bool null_succeeds) const;
  bool RefIsString(const WasmRef obj, const ValueType obj_type,
                   bool null_succeeds) const;
  inline bool IsNullTypecheck(const WasmRef obj,
                              const ValueType obj_type) const;
  inline static bool IsNull(Isolate* isolate, const WasmRef obj,
                            const ValueType obj_type);
  inline Tagged<Object> GetNullValue(const ValueType obj_type) const;

  static int memory_start_offset();
  static int instruction_table_offset();

#if defined(V8_ENABLE_DRUMBRAKE_TRACING) && !defined(V8_DRUMBRAKE_BOUNDS_CHECKS)
  static int trace_pop_func_offset();
  static int trace_pop2_func_offset();
  static int trace_push_func_offset();
  static int trace_replace_func_offset();
#endif  // defined(V8_ENABLE_DRUMBRAKE_TRACING) &&
        // !defined(V8_DRUMBRAKE_BOUNDS_CHECKS)

  size_t TotalBytecodeSize() const { return codemap_->TotalBytecodeSize(); }

  void ResetCurrentHandleScope();

#ifdef V8_ENABLE_DRUMBRAKE_TRACING
  void Trace(const char* format, ...);
#endif  // V8_ENABLE_DRUMBRAKE_TRACING

  // Stored in WasmExportedFunctionData::packed_args_size; used by
  // JSToWasmInterpreterWrapper and WasmToJSInterpreterWrapper builtins.
  // Note that the max size of the packed array of args is 16000, which fits
  // into 14 bits (kV8MaxWasmFunctionParams == 1000).
  static_assert(sizeof(Simd128) * kV8MaxWasmFunctionParams < (1 << 14));
  using PackedArgsSizeField = base::BitField<uint32_t, 0, 14>;
  using HasRefArgsField = base::BitField<bool, 14, 1>;
  using HasRefRetsField = base::BitField<bool, 15, 1>;

 private:
  // Returns the BackingStore kept alive in trusted space for the shared
  // memory at {memory_index} (WasmTrustedInstanceData::
  // shared_memory_backing_stores()), rather than one derived from the
  // WasmMemoryObject/JSArrayBuffer. Only valid for shared memories.
  std::shared_ptr<BackingStore> GetSharedMemoryBackingStore(
      uint32_t memory_index);

  ExternalCallResult CallImportedFunction(const uint8_t*& current_code,
                                          uint32_t function_index, uint32_t* sp,
                                          uint32_t current_stack_size,
                                          uint32_t ref_stack_fp_index,
                                          uint32_t current_slot_offset);
  void PurgeIndirectCallCache(uint32_t table_index);

  // {callsite_sig} drives stack/ref-slot layout and argument marshalling;
  // {callee_canonical_sig}, when non-null, is the callee's declared (canonical)
  // signature used to typecheck JS return values (see the definition for
  // details).
  ExternalCallResult CallExternalJSFunction(
      const uint8_t*& current_code, const WasmModule* module,
      DirectHandle<Object> object_ref, const FunctionSig* callsite_sig,
      uint32_t* sp, uint32_t return_slot_offset,
      const CanonicalSig* callee_canonical_sig = nullptr);

  // Overload that typechecks against a callee's canonical return type. Used
  // by CallExternalJSFunction for indirect/cross-instance calls to JS imports,
  // where the callee's declared signature is only available as a canonical
  // type (not as a module-relative {ValueType}).
  WasmRef JSToWasmObject(WasmRef extern_ref,
                         CanonicalValueType value_type) const;

  ExternalCallResult CallExternalWasmFunction(uint32_t function_index,
                                              DirectHandle<Object> object_ref,
                                              const FunctionSig* sig,
                                              uint32_t* sp,
                                              uint32_t return_slot_offset,
                                              uint32_t ref_stack_fp_offset);

  inline Address EffectiveAddress(uint32_t memory_index, uint64_t index) const;

  // Checks if [index, index+size) is in range [0, WasmMemSize), where
  // WasmMemSize is the size of the Wasm memory identified by {memory_index}
  // in the currently-executing instance.
  // If not in range, {size} is clamped to its valid range.
  // If in range, out_address contains the (virtual memory) address of the
  // {index}th memory location in the Wasm memory.
  inline bool BoundsCheckMemRange(uint32_t memory_index, uint64_t index,
                                  uint64_t* size, Address* out_address) const;

  inline void InitMemoryAddresses();
  void InitIndirectFunctionTables();

  enum class IndirectCallCheck { kValid, kInvalid, kNull };
  IndirectCallCheck CheckIndirectCallSignature(uint32_t table_index,
                                               uint32_t entry_index,
                                               uint32_t sig_index) const;

  void StoreRefArgsIntoStackSlots(uint8_t* sp, uint32_t ref_stack_fp_offset,
                                  const FunctionSig* sig);
  void StoreRefResultsIntoRefStack(uint8_t* sp, uint32_t ref_stack_fp_offset,
                                   const FunctionSig* sig);

  bool InitializeCurrentFrame(const WasmBytecode* target_function,
                              const uint8_t*& code);
  void InitializeRefLocalsRefs(const WasmBytecode* target_function);

  void ThrowExceptionImpl(const uint8_t*& code, uint32_t* sp,
                          Tagged<Object> exception_object, bool rethrow);
  enum class ExceptionTagMatch { kNoMatch, kWasmExceptionPackage, kJSTag };
  void StoreExceptionRef(Address slot, uint32_t ref_stack_index, WasmRef ref);
  ExceptionTagMatch MatchExceptionTag(DirectHandle<Object> exception_object,
                                      uint32_t tag_index) const;
  void StoreExceptionPayload(uint32_t* sp,
                             DirectHandle<Object> exception_object,
                             uint32_t tag_index, ExceptionTagMatch match,
                             uint32_t first_param_slot_offset,
                             uint32_t first_param_ref_stack_index);
  WasmInterpreterThread::ExceptionHandlingResult HandleException(
      uint32_t* sp, const uint8_t*& current_code);

  bool SubtypeCheck(Tagged<Map> rtt, Tagged<Map> formal_rtt,
                    uint32_t type_index) const;

  WasmInterpreterThread* thread() const {
    DCHECK_NOT_NULL(current_thread_);
    return current_thread_;
  }
  WasmInterpreterThread::State state() const { return thread()->state(); }

  DirectHandle<FixedArray> reference_stack() const {
    return thread()->reference_stack();
  }

  void CallWasmToJSBuiltin(Isolate* isolate, DirectHandle<Object> object_ref,
                           Address packed_args, const FunctionSig* sig);

  inline DirectHandle<WasmTrustedInstanceData> wasm_trusted_instance_data()
      const;

  Isolate* isolate_;
  const WasmModule* module_;

  // Stack-published handle to the currently-executing WasmTrustedInstanceData.
  // Set by an InstanceScope on every C++ entry into the runtime and restored on
  // scope exit; the handle is rooted in the calling C++ frame's HandleScope
  // (which the GC scans), so the runtime never keeps a global handle to it.
  // All trusted-data accesses (see wasm_trusted_instance_data()) read this
  // validated value instead of re-loading
  // WasmInstanceObject::trusted_data_ on every call. The WasmInstanceObject
  // (needed only for stack traces) is reached on demand via the trusted
  // `instance_object()` back-link.
  IndirectHandle<WasmTrustedInstanceData> current_trusted_data_;

  WasmInterpreter::CodeMap* codemap_;

  uint32_t start_function_index_;
  FrameState current_frame_;
  std::vector<WasmValue> function_result_;

  int trap_function_index_;
  pc_t trap_pc_;

  WasmInterpreterThread* current_thread_;

  base::TimeTicks fuzzer_start_time_;
  // See the set_had_fuzzer_timeout()/clear_fuzzer_timeout() accessors above.
  static thread_local bool had_fuzzer_timeout_;

  uint8_t* memory_start_;
  std::vector<uint8_t*> memory_starts_;
  std::vector<bool> is_memory64_;

#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-private-field"
#endif  // __clang__
  PWasmOp* const* instruction_table_;
#ifdef __clang__
#pragma clang diagnostic pop
#endif  // __clang__

  struct IndirectCallValue {
    // Describes where an indirect-call dispatch table entry leads, decided
    // when the entry is first populated (see ExecuteIndirectCall):
    enum class Mode {
      kInvalid,
      // Target is a Wasm function in the current instance; dispatched directly
      // by this interpreter via ExecuteFunction(). {func_index} is valid.
      kInternalCall,
      // Target is reached across an instance/JS boundary: either a Wasm
      // function in a different instance, or an imported JS function.
      // {func_index} is unused (kInvalidFunctionIndex); the callee is
      // re-resolved from the table entry at call time.
      kExternalCall,
    };

    static const uint32_t kInvalidFunctionIndex = UINT_MAX;

    IndirectCallValue()
        : mode(Mode::kInvalid),
          func_index(kInvalidFunctionIndex),
          sig_index({CanonicalTypeIndex::Invalid()}) {}
    IndirectCallValue(Mode mode, uint32_t func_index_,
                      CanonicalTypeIndex sig_index)
        : mode(mode), func_index(func_index_), sig_index(sig_index) {
      DCHECK_NE(mode, Mode::kInvalid);
      // External calls carry no function index; internal calls always carry a
      // valid one.
      DCHECK_EQ(mode == Mode::kExternalCall,
                func_index_ == kInvalidFunctionIndex);
    }

    operator bool() const { return mode != Mode::kInvalid; }

    Mode mode;
    uint32_t func_index;
    wasm::CanonicalTypeIndex sig_index;
  };
  typedef std::vector<IndirectCallValue> IndirectCallTable;
  std::vector<IndirectCallTable> indirect_call_tables_;

  using WasmToJSCallSig =
      // NOLINTNEXTLINE(readability/casting)
      Address(Address context, Address packed_args, Address isolate_root,
              const FunctionSig* sig, Address c_entry_fp, Address callable);
  GeneratedCode<WasmToJSCallSig> generic_wasm_to_js_interpreter_wrapper_fn_;

 public:
#ifdef V8_ENABLE_DRUMBRAKE_TRACING
  void TracePop() { shadow_stack_->TracePop(); }

  size_t TracePush(ValueKind kind, uint32_t slot_offset) {
    switch (kind) {
      case kI32:
        return TracePush<int32_t>(slot_offset);
      case kI64:
        return TracePush<int64_t>(slot_offset);
      case kF32:
        return TracePush<float>(slot_offset);
      case kF64:
        return TracePush<double>(slot_offset);
      case kS128:
        return TracePush<Simd128>(slot_offset);
      case kRef:
      case kRefNull:
        return TracePush<WasmRef>(slot_offset);
      default:
        UNREACHABLE();
    }
  }
  template <typename T>
  size_t TracePush(uint32_t slot_offset) {
    shadow_stack_->TracePush<T>(slot_offset);
    return sizeof(T);
  }

  void TracePushCopy(uint32_t from_index) {
    shadow_stack_->TracePushCopy(from_index);
  }

  void TraceUpdate(uint32_t stack_index, uint32_t slot_offset) {
    shadow_stack_->TraceUpdate(stack_index, slot_offset);
  }

  void TraceSetSlotType(uint32_t stack_index, uint32_t type) {
    shadow_stack_->TraceSetSlotType(stack_index, type);
  }

  // Used to redirect tracing output from {stdout} to a file.
  InterpreterTracer* GetTracer();

  std::unique_ptr<InterpreterTracer> tracer_;
  ShadowStack* shadow_stack_;

#ifndef V8_DRUMBRAKE_BOUNDS_CHECKS
  enum class TracePopType : bool {
    kNormal,     // pop once
    kDuplicate,  // pop twice
  };

  template <TracePopType type>
  static void TracePopWithCheck(WasmInterpreterRuntime* wasm_runtime) {
    if (v8_flags.trace_drumbrake_execution) {
      if constexpr (type == TracePopType::kDuplicate) {
        wasm_runtime->TracePop();
      }
      wasm_runtime->TracePop();
    }
  }

  enum class TracePushType : bool {
    kNormal,   // push once
    kReplace,  // pop and push
  };

  template <TracePushType type>
  static void TracePushWithCheck(WasmInterpreterRuntime* wasm_runtime,
                                 ValueKind kind, uint32_t slot_offset) {
    if (v8_flags.trace_drumbrake_execution) {
      if constexpr (type == TracePushType::kReplace) {
        wasm_runtime->TracePop();
      }
      wasm_runtime->TracePush(kind, slot_offset);
    }
  }

  using TracePopFuncT = void (*)(WasmInterpreterRuntime*);
  using TracePushFuncT = void (*)(WasmInterpreterRuntime*, ValueKind, uint32_t);
  TracePopFuncT trace_pop_func_ = &TracePopWithCheck<TracePopType::kNormal>;
  TracePopFuncT trace_pop2_func_ = &TracePopWithCheck<TracePopType::kDuplicate>;
  TracePushFuncT trace_push_func_ = &TracePushWithCheck<TracePushType::kNormal>;
  TracePushFuncT trace_replace_func_ =
      &TracePushWithCheck<TracePushType::kReplace>;
#endif  // V8_DRUMBRAKE_BOUNDS_CHECKS

#endif  // V8_ENABLE_DRUMBRAKE_TRACING

  WasmInterpreterRuntime(const WasmInterpreterRuntime&) = delete;
  WasmInterpreterRuntime& operator=(const WasmInterpreterRuntime&) = delete;
};

class V8_EXPORT_PRIVATE InterpreterHandle {
 public:
  InterpreterHandle(Isolate* isolate,
                    DirectHandle<WasmTrustedInstanceData> trusted_data);

  WasmInterpreter* interpreter() { return &interpreter_; }
  const WasmModule* module() const { return module_; }

  // Returns true if exited regularly, false if a trap/exception occurred and
  // was not handled inside this activation. In the latter case, a pending
  // exception will have been set on the isolate.
  bool Execute(WasmInterpreterThread* thread, Address frame_pointer,
               uint32_t func_index,
               const std::vector<WasmValue>& argument_values,
               std::vector<WasmValue>& return_values);
  bool Execute(WasmInterpreterThread* thread, Address frame_pointer,
               uint32_t func_index, uint8_t* interpreter_fp);

  inline WasmInterpreterThread::State ContinueExecution(
      WasmInterpreterThread* thread, bool called_from_js);

  DirectHandle<WasmInstanceObject> GetInstanceObject();

  std::vector<WasmInterpreterStackEntry> GetInterpretedStack(
      Address frame_pointer);

  int GetFunctionIndex(Address frame_pointer, int index) const;

  void SetTrapFunctionIndex(int32_t func_index);

 private:
  InterpreterHandle(const InterpreterHandle&) = delete;
  InterpreterHandle& operator=(const InterpreterHandle&) = delete;

  static ModuleWireBytes GetBytes(Tagged<WasmTrustedInstanceData> trusted_data);

  inline WasmInterpreterThread::State RunExecutionLoop(
      WasmInterpreterThread* thread, bool called_from_js);

  Isolate* isolate_;
  const WasmModule* module_;
  WasmInterpreter interpreter_;
};

}  // namespace wasm
}  // namespace internal
}  // namespace v8

#endif  // V8_WASM_INTERPRETER_WASM_INTERPRETER_RUNTIME_H_
