// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Typing analysis for WebAssembly modules using V8's in-process decoder.
// This header exposes only standard and Redline types, so callers need no V8
// internal headers.

#ifndef V8_EXPERIMENTAL_REDLINE_WASM_TYPING_H_
#define V8_EXPERIMENTAL_REDLINE_WASM_TYPING_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace redline {
namespace wasm {

inline constexpr size_t kWasmHeaderSize = 8;
inline constexpr uint8_t kCustomSectionId = 0;
inline constexpr uint8_t kCodeSectionId = 10;

// Kinds of WebAssembly value types that the typing analysis reports.
enum class ValueTypeKind : uint8_t {
  kVoid,
  kI32,
  kI64,
  kF32,
  kF64,
  kV128,
  kI8,
  kI16,
  kF16,
  kFuncRef,
  kExternRef,
  kAnyRef,
  kEqRef,
  kI31Ref,
  kStructRef,
  kArrayRef,
  kExnRef,
  kContRef,
  kWaitqueueRef,
  kNoneRef,
  kNoFuncRef,
  kNoExternRef,
  kNoExnRef,
  kNoContRef,
  kNoWaitqueueRef,
  kStringRef,
  kStringViewWtf8,
  kStringViewWtf16,
  kStringViewIter,
  kExternString,
  kIndexedRef,
  kTop,
  kBottom,
};

// One WebAssembly value type. Compares by value and prints as WAT text.
struct ValueType {
  ValueTypeKind kind = ValueTypeKind::kVoid;
  bool nullable = false;
  bool exact = false;
  bool shared = false;
  // Module type index when `kind` is `kIndexedRef`. Always 0 otherwise.
  uint32_t type_index = 0;

  constexpr bool operator==(const ValueType& other) const = default;
  constexpr bool operator!=(const ValueType& other) const = default;

  constexpr bool IsNumeric() const {
    return kind == ValueTypeKind::kI32 || kind == ValueTypeKind::kI64 ||
           kind == ValueTypeKind::kF32 || kind == ValueTypeKind::kF64 ||
           kind == ValueTypeKind::kV128 || kind == ValueTypeKind::kI8 ||
           kind == ValueTypeKind::kI16 || kind == ValueTypeKind::kF16;
  }

  constexpr bool IsIndexedRef() const {
    return kind == ValueTypeKind::kIndexedRef;
  }

  constexpr bool IsRef() const {
    return !IsNumeric() && kind != ValueTypeKind::kVoid &&
           kind != ValueTypeKind::kTop && kind != ValueTypeKind::kBottom;
  }

  constexpr bool IsPacked() const {
    return kind == ValueTypeKind::kI8 || kind == ValueTypeKind::kI16 ||
           kind == ValueTypeKind::kF16;
  }

  constexpr ValueType Unpacked() const {
    if (kind == ValueTypeKind::kI8 || kind == ValueTypeKind::kI16) {
      return I32();
    }
    if (kind == ValueTypeKind::kF16) {
      return F32();
    }
    return *this;
  }

  constexpr bool IsDefaultable() const {
    return IsNumeric() || (IsRef() && nullable);
  }

  static constexpr ValueType I32() { return ValueType{ValueTypeKind::kI32}; }
  static constexpr ValueType I64() { return ValueType{ValueTypeKind::kI64}; }
  static constexpr ValueType F32() { return ValueType{ValueTypeKind::kF32}; }
  static constexpr ValueType F64() { return ValueType{ValueTypeKind::kF64}; }
  static constexpr ValueType V128() { return ValueType{ValueTypeKind::kV128}; }

  static constexpr ValueType AbstractRef(ValueTypeKind ref_kind,
                                         bool is_nullable = true,
                                         bool is_shared = false) {
    return ValueType{ref_kind, is_nullable, false, is_shared, 0};
  }

  static constexpr ValueType IndexedRef(uint32_t index,
                                        bool is_nullable = false,
                                        bool is_exact = false,
                                        bool is_shared = false) {
    return ValueType{ValueTypeKind::kIndexedRef, is_nullable, is_exact,
                     is_shared, index};
  }

  // Returns the WAT text form of this value type, for example `i32`,
  // `funcref` or `(ref 0)`.
  std::string ToString() const;
};

// One section in the WebAssembly wire bytes.
struct SectionInfo {
  uint8_t id = 0;
  // Byte offset and total byte size of the section, including its header.
  uint32_t offset = 0;
  uint32_t size = 0;
  // Byte offset and byte size of the section payload after id and length.
  uint32_t payload_offset = 0;
  uint32_t payload_size = 0;
};

// Returns a short text name for a standard section id byte.
const char* SectionName(uint8_t section_id);

// One reachable instruction recorded by V8's function-body decoder.
struct InstructionRecord {
  // Byte offset of the instruction in the module wire bytes.
  uint32_t offset = 0;
  // Length of the instruction in bytes, including immediates.
  uint32_t length = 0;
  // Full opcode with prefix in V8's `WasmOpcode` layout (`0x00..0xff` for
  // single-byte opcodes, `(prefix << 8) | op` or `(prefix << 12) | op` for
  // prefixed opcodes).
  uint32_t opcode = 0;
  // Static mnemonic name from V8's opcode table.
  const char* opcode_name = "";
  // Control stack depth at this instruction (1 at the function top level).
  uint32_t control_depth = 0;
  // Number of enclosing `loop` blocks on the control stack at this instruction.
  uint32_t loop_depth = 0;
  // Slice in `FunctionAnalysis::stack_pool` for the operand stack before this
  // instruction, stored bottom-to-top.
  uint32_t stack_offset = 0;
  uint32_t stack_height = 0;
  // Number of operand stack values in the current control frame.
  uint32_t frame_stack_height = 0;
  // True when this instruction initializes, updates, tests or branches for a
  // loop control condition. Mutators must not edit, replace or wrap it alone.
  // Data-flow tracking covers operand stack, locals and globals.
  bool protected_loop_control = false;
  // True when the top operand stack slot before this instruction comes from a
  // protected loop-control instruction. Mutators must not transform that slot.
  bool top_feeds_loop_control = false;
  // True when any operand stack slot in the current frame before this
  // instruction comes from a protected loop-control instruction.
  bool frame_feeds_loop_control = false;
};

// Byte range in a function body that the decoder skipped as unreachable.
// A gap can hold the `end` or `else` of a block, so a mutator must keep its
// bytes unchanged.
struct UnreachableGap {
  uint32_t offset = 0;
  uint32_t size = 0;
  // Index in `FunctionAnalysis::instructions` of the next reachable
  // instruction, or `instructions.size()` for a trailing gap.
  uint32_t before_instruction = 0;
};

// Typing analysis of one defined WebAssembly function.
struct FunctionAnalysis {
  // Function index in the module's function index space.
  uint32_t index = 0;
  // Type index of the function signature.
  uint32_t sig_index = 0;
  std::vector<ValueType> params;
  std::vector<ValueType> results;
  // Declared non-parameter local types. Use `LocalType` to index all locals.
  std::vector<ValueType> locals;
  // Byte offset and size of the full body (local declarations and code).
  uint32_t body_offset = 0;
  uint32_t body_size = 0;
  // Byte offset of the first instruction after local declarations.
  uint32_t code_offset = 0;
  std::vector<InstructionRecord> instructions;
  std::vector<UnreachableGap> unreachable_gaps;
  // Deduplicated flat pool of operand stack slices for `instructions`.
  std::vector<ValueType> stack_pool;
  // One byte per local (`0..NumLocals()-1`), nonzero when that local feeds a
  // loop-control condition or a protected loop-control global. Mutators must
  // not write it.
  std::vector<uint8_t> protected_locals;

  uint32_t NumLocals() const {
    return static_cast<uint32_t>(params.size() + locals.size());
  }

  bool IsProtectedLocal(uint32_t local_index) const {
    return local_index < protected_locals.size() &&
           protected_locals[local_index] != 0;
  }

  ValueType LocalType(uint32_t local_index) const {
    if (local_index < params.size()) {
      return params[local_index];
    }
    return locals[local_index - params.size()];
  }

  // Returns the operand stack types before `inst`, bottom-to-top.
  std::span<const ValueType> StackBefore(const InstructionRecord& inst) const {
    if (inst.stack_height == 0) {
      return {};
    }
    return {stack_pool.data() + inst.stack_offset, inst.stack_height};
  }
};

// Kind of one WebAssembly type definition in the module's type section.
enum class TypeDefKind : uint8_t {
  kFunction,
  kStruct,
  kArray,
  kCont,
};

// One field of a WebAssembly struct type definition.
struct StructFieldInfo {
  ValueType type;
  bool mut = false;
};

// One entry in the module's type section.
struct TypeDefInfo {
  static constexpr uint32_t kNoSupertype = UINT32_MAX;
  static constexpr uint32_t kNoTypeIndex = UINT32_MAX;

  TypeDefKind kind = TypeDefKind::kFunction;
  uint32_t supertype = kNoSupertype;
  // V8's canonical type index recorded at decode time for exact subtyping.
  uint32_t canonical_id = 0;
  uint8_t subtyping_depth = 0;
  bool is_final = true;
  bool is_shared = false;
  bool has_descriptor = false;
  bool is_descriptor = false;
  uint32_t descriptor_index = kNoTypeIndex;
  uint32_t describes_index = kNoTypeIndex;
  uint32_t rec_group_index = 0;
  uint32_t cont_sig_index = kNoTypeIndex;
  // Populated when `kind == kStruct`.
  std::vector<StructFieldInfo> fields;
  // Populated when `kind == kArray`.
  ValueType element_type;
  bool element_mut = false;
  // Populated when `kind == kFunction`.
  std::vector<ValueType> params;
  std::vector<ValueType> results;
};

// One global variable declared or imported by a WebAssembly module.
struct GlobalInfo {
  ValueType type;
  bool mut = false;
  bool is_imported = false;
  bool is_exported = false;
  bool is_protected_loop_control = false;
};

// One linear memory declared or imported by a WebAssembly module.
struct MemoryInfo {
  bool is_memory64 = false;
  bool is_shared = false;
  uint64_t min_size_bytes = 0;
  uint32_t initial_pages = 0;
  uint64_t maximum_pages = 0;
  bool has_maximum_pages = false;
  bool is_imported = false;
};

// One table slot known to hold a function from an initializer or active
// element segment.
struct TableSlotInfo {
  uint32_t slot = 0;
  uint32_t func_index = 0;
};

// One table declared or imported by a WebAssembly module.
struct TableInfo {
  ValueType element_type;
  uint32_t initial_size = 0;
  uint64_t maximum_size = 0;
  bool has_maximum_size = false;
  bool is_table64 = false;
  bool is_shared = false;
  bool is_imported = false;
  bool is_exported = false;
  bool is_mutated_by_code = false;
  bool has_unparsed_active_elem = false;
  bool has_non_null_initializer = false;
  bool known_slots_truncated = false;
  // Slots known to hold a function in increasing slot order.
  std::vector<TableSlotInfo> known_func_slots;

  // Returns true when neither Wasm code, JavaScript nor unparsed active
  // element segments can change `known_func_slots`.
  bool slots_immutable() const {
    return !is_imported && !is_exported && !is_mutated_by_code &&
           !has_unparsed_active_elem;
  }
};

// One exception or continuation tag declared or imported by a module.
struct TagInfo {
  uint32_t sig_index = 0;
  std::vector<ValueType> params;
  std::vector<ValueType> results;
};

// Recognized WebAssembly compile-time builtin imports that V8 checks.
enum class BuiltinImportKind : uint8_t {
  kNone = 0,
  // wasm:js-string
  kStringCast,
  kStringTest,
  kStringFromCharCode,
  kStringFromCodePoint,
  kStringCharCodeAt,
  kStringCodePointAt,
  kStringLength,
  kStringConcat,
  kStringSubstring,
  kStringEquals,
  kStringCompare,
  kStringFromCharCodeArray,
  kStringIntoCharCodeArray,
  // wasm:text-encoder
  kTextMeasureStringAsUtf8,
  kTextEncodeStringIntoUtf8Array,
  kTextEncodeStringToUtf8Array,
  // wasm:text-decoder
  kTextDecodeStringFromUtf8Array,
  // wasm:js-prototypes (may run JS Proxy traps via DefineOwnProperty)
  kJsPrototypesConfigureAll,
};

// Returns true when `kind` identifies a pure V8 compile-time builtin import.
// Purity holds only when instantiation enables the matching `builtins` option
// (rather than supplying arbitrary user JavaScript functions as imports).
inline bool IsPureCompileTimeBuiltinKind(BuiltinImportKind kind) {
  return kind != BuiltinImportKind::kNone &&
         kind != BuiltinImportKind::kJsPrototypesConfigureAll;
}

// Kind of one WebAssembly import or export entry.
enum class ImportExportKind : uint8_t {
  kFunction,
  kTable,
  kMemory,
  kGlobal,
  kTag,
};

// One entry in the module's import section.
struct ImportInfo {
  std::string module_name;
  std::string field_name;
  ImportExportKind kind = ImportExportKind::kFunction;
  uint32_t index = 0;
  bool is_exact = false;
  BuiltinImportKind builtin_kind = BuiltinImportKind::kNone;
};

// One entry in the module's export section.
struct ExportInfo {
  std::string name;
  ImportExportKind kind = ImportExportKind::kFunction;
  uint32_t index = 0;
  bool is_exact = false;
};

// One data segment in a WebAssembly module.
struct DataSegmentInfo {
  uint32_t byte_length = 0;
  bool is_passive = false;
  bool is_shared = false;
};

// One element segment in a WebAssembly module.
struct ElemSegmentInfo {
  ValueType type;
  uint32_t element_count = 0;
  bool is_passive = false;
  bool is_shared = false;
};

// Parameter and result types of one function signature equivalence group.
struct FunctionSigInfo {
  std::vector<ValueType> params;
  std::vector<ValueType> results;

  bool operator==(const FunctionSigInfo& other) const = default;
};

// One recursion group in the module type section.
struct RecGroupInfo {
  uint32_t start = 0;
  uint32_t count = 1;
  bool explicit_rec = false;
};

// Immutable typing analysis of one valid WebAssembly module.
struct ModuleAnalysis {
  struct DecodedState;

  ModuleAnalysis();
  ~ModuleAnalysis();
  ModuleAnalysis(const ModuleAnalysis&) = delete;
  ModuleAnalysis& operator=(const ModuleAnalysis&) = delete;

  uint32_t wire_size = 0;
  std::vector<SectionInfo> sections;
  uint32_t num_types = 0;
  uint32_t num_imports = 0;
  uint32_t num_functions = 0;
  uint32_t num_imported_functions = 0;
  uint32_t num_defined_functions = 0;
  uint32_t num_globals = 0;
  uint32_t num_tables = 0;
  uint32_t num_memories = 0;
  uint32_t num_tags = 0;
  uint32_t num_elem_segments = 0;
  uint32_t num_data_segments = 0;
  // Exported names in module export-table order (mirrors `exports` names).
  std::vector<std::string> export_names;
  // Type index for every function in the module, imports first then defined.
  std::vector<uint32_t> function_sig_indices;
  // Equivalence group id for each function's parameter and result types,
  // imports first then defined. Two functions share an id iff their parameter
  // and result types match.
  std::vector<uint32_t> function_sig_groups;
  // Module type definitions in type-index order.
  std::vector<TypeDefInfo> types;
  // Recursion groups in type-section order covering all module types.
  std::vector<RecGroupInfo> rec_groups;
  // Function indices declared for `ref.func` in the module.
  std::vector<uint32_t> declared_func_refs;
  // Unique function signatures referenced by `function_sig_groups`.
  std::vector<FunctionSigInfo> sig_groups;
  // Globals in module index order, imports first then defined.
  std::vector<GlobalInfo> globals;
  // Linear memories in module index order, imports first then defined.
  std::vector<MemoryInfo> memories;
  // Tables in module index order, imports first then defined.
  std::vector<TableInfo> tables;
  // Tags in module index order, imports first then defined.
  std::vector<TagInfo> tags;
  // Imports in module import-section order.
  std::vector<ImportInfo> imports;
  // Exports in module export-section order.
  std::vector<ExportInfo> exports;
  // Names of custom sections in wire order.
  std::vector<std::string> custom_section_names;
  // Data segment count from the DataCount section (0 when section is absent).
  uint32_t num_declared_data_segments = 0;
  // Data segments in module index order.
  std::vector<DataSegmentInfo> data_segments;
  // Element segments in module index order.
  std::vector<ElemSegmentInfo> elem_segments;
  // True when `CheckFunctionBody` allows fp16 opcodes for this module.
  bool fp16_enabled = false;
  // True when the module uses legacy exception handling (`try`/`catch`).
  bool has_legacy_eh = false;
  // True when the module uses `exnref` types or `try_table`/`throw_ref`.
  bool has_exnref = false;
  // True when `CheckFunctionBody` enables pre-staged stringref opcodes.
  bool stringref_enabled = false;
  // Number of stringref literals declared in section 14.
  uint32_t num_stringref_literals = 0;
  // True when external code (imports, exported tables/globals or function
  // reference parameters) can supply a funcref from outside the module.
  bool has_external_funcref_source = false;
  // Static call graph in CSR layout (`call_graph_offsets` has size
  // `num_functions + 1`) and per-function reachability to unknown targets
  // (imports, `call_ref`, `call_indirect` or continuation resumes).
  // `func_reaches_untrusted` excludes pure compile-time builtin imports.
  std::vector<uint32_t> call_graph_offsets;
  std::vector<uint32_t> call_graph_edges;
  std::vector<uint8_t> func_reaches_all;
  std::vector<uint8_t> func_reaches_untrusted;
  std::vector<BuiltinImportKind> function_builtins;
  std::vector<FunctionAnalysis> functions;

  // Returns the compile-time builtin kind for `func_index`, or `kNone`.
  BuiltinImportKind BuiltinKindOfFunction(uint32_t func_index) const {
    return func_index < function_builtins.size() ? function_builtins[func_index]
                                                 : BuiltinImportKind::kNone;
  }

  // Returns true when `func_index` is a pure compile-time builtin that cannot
  // call back into Wasm or invoke user JavaScript.
  bool IsPureCompileTimeBuiltin(uint32_t func_index) const {
    return IsPureCompileTimeBuiltinKind(BuiltinKindOfFunction(func_index));
  }

  // Returns the signature of function `func_index` (imported or defined).
  const FunctionSigInfo& FunctionSig(uint32_t func_index) const {
    return sig_groups[function_sig_groups[func_index]];
  }

  // Returns the analysis of defined function `func_index`, or `nullptr` for an
  // imported or out-of-range `func_index`.
  const FunctionAnalysis* DefinedFunction(uint32_t func_index) const {
    if (func_index < num_imported_functions) {
      return nullptr;
    }
    const uint32_t def_idx = func_index - num_imported_functions;
    if (def_idx >= functions.size()) {
      return nullptr;
    }
    return &functions[def_idx];
  }

  // Returns true when `from_func` can reach `to_func` in the static call graph
  // (or reaches an import, `call_ref`, `call_indirect` or continuation op).
  // When `allow_pure_builtins` is true, pure compile-time builtin imports do
  // not mark callers as reaching unknown targets.
  bool CanFunctionReach(uint32_t from_func, uint32_t to_func,
                        bool allow_pure_builtins = false) const;

  // Returns true when `sub` is a subtype of `sup` in this module's type graph,
  // using V8's canonical type ids recorded at decode time for indexed types.
  // Ignores shared types, continuations and string views.
  bool IsSubtypeOf(ValueType sub, ValueType sup) const;

  // Returns true when `a` and `b` are classifiable references in one hierarchy.
  // Uses the same approximation as `IsSubtypeOf`.
  bool SameRefHierarchy(ValueType a, ValueType b) const;

  // Returns the first non-builtin import module whose imports are all
  // immutable non-shared `externref` globals.
  std::string_view StringConstantsModule() const;

  // Returns true when `t` is a non-shared, non-exact reference type valid as a
  // target of `ref.test` and `ref.cast`.
  bool IsClassifiableRef(ValueType t) const;

  // Returns the analysis of defined function `function_index`, or `nullptr`
  // when `function_index` is an import or out of range.
  const FunctionAnalysis* FindDefinedFunction(uint32_t function_index) const {
    const FunctionAnalysis* fn = DefinedFunction(function_index);
    return fn != nullptr && fn->index == function_index ? fn : nullptr;
  }

  // Returns true when `sig_index` names a single-type final non-shared
  // function type with no supertype, including single-type `rec` groups.
  bool IsStandaloneFinalFuncType(uint32_t sig_index) const {
    if (sig_index >= types.size()) {
      return false;
    }
    const TypeDefInfo& td = types[sig_index];
    return td.kind == TypeDefKind::kFunction && td.is_final && !td.is_shared &&
           td.supertype == TypeDefInfo::kNoSupertype &&
           td.rec_group_index < rec_groups.size() &&
           rec_groups[td.rec_group_index].count == 1;
  }

  // Canonicalizer epoch in which V8 decoded this module.
  uint64_t epoch() const { return epoch_; }

 private:
  friend class TypingManager;

  uint64_t epoch_ = 0;
  // Opaque V8 decoded module state used by `CheckFunctionBody`.
  std::unique_ptr<DecodedState> decoded_;
};

// Outcome of checking replacement body bytes against a decoded module.
enum class BodyCheckStatus {
  kValid,
  kInvalid,
  kStale,
};

struct BodyCheckResult {
  BodyCheckStatus status = BodyCheckStatus::kInvalid;
  std::string error;
  uint32_t error_offset = 0;

  bool ok() const { return status == BodyCheckStatus::kValid; }
  bool stale() const { return status == BodyCheckStatus::kStale; }
};

// Counters and state snapshot of the process-wide `TypingManager`.
struct TypingStats {
  uint64_t analyses = 0;
  uint64_t failures = 0;
  uint64_t cache_hits = 0;
  uint64_t resets = 0;
  uint64_t refusals = 0;
  uint64_t body_checks = 0;
  uint64_t body_checks_invalid = 0;
  uint64_t epoch = 0;
  size_t current_type_count = 0;
  size_t cache_size = 0;
};

// Process-wide manager for WebAssembly typing analysis, caching and V8's
// type canonicalizer limit. Call `InitializeV8` before use. Do not compile a
// Wasm module in the Redline process while other threads analyze. V8 aborts
// (`CHECK`) if a native module appears between the check and the reset. Only
// the selftest compiles Wasm.
class TypingManager {
 public:
  static TypingManager& Instance();

  TypingManager(const TypingManager&) = delete;
  TypingManager& operator=(const TypingManager&) = delete;

  // Analyzes `bytes` and returns an immutable shared result, or `nullptr`
  // with `*error` set when decoding fails or the type limit refuses the call.
  // Turns on all Wasm features (`WasmEnabledFeatures::All()`), so `d8` can
  // still reject an accepted module when a `d8` flag is off.
  std::shared_ptr<const ModuleAnalysis> Analyze(std::span<const uint8_t> bytes,
                                                std::string* error = nullptr);

  // Checks `body_bytes` for defined function `function_index` against the
  // decoded module of `analysis` without registering canonical types.
  // Enables staged and shipped features plus features detected in the original
  // module, so edits cannot add experimental or pre-staged features.
  // Returns `kStale` if a canonicalizer reset happened after `analysis`.
  BodyCheckResult CheckFunctionBody(const ModuleAnalysis& analysis,
                                    uint32_t function_index,
                                    std::span<const uint8_t> body_bytes) const;

  TypingStats Stats() const;
  size_t CurrentTypeCount() const;
  size_t NativeModuleCount() const;
  uint64_t Epoch() const;

  // Empties the process-wide cache without resetting V8's type table.
  void ClearCache();

  // Runs `fn` under an exclusive canonicalizer lock after enforcing the type
  // limit. Returns false with `*error` set when the limit refuses the call.
  // Callers must not invoke `TypingManager` methods inside `fn` because the
  // lock is not reentrant.
  bool WithCanonicalizerLock(const std::function<bool()>& fn,
                             std::string* error = nullptr);

 private:
  struct Impl;

  TypingManager();
  ~TypingManager();

  std::unique_ptr<Impl> impl_;
};

// Shorthands for `TypingManager::Instance()`.
std::shared_ptr<const ModuleAnalysis> AnalyzeModule(
    std::span<const uint8_t> bytes, std::string* error = nullptr);

BodyCheckResult CheckFunctionBody(const ModuleAnalysis& analysis,
                                  uint32_t function_index,
                                  std::span<const uint8_t> body_bytes);

// Formats a `ModuleAnalysis` as readable text with sections, functions,
// instructions and unreachable gaps.
std::string FormatAnalysis(const ModuleAnalysis& analysis);

}  // namespace wasm
}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_WASM_TYPING_H_
