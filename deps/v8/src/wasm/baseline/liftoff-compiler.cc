// Copyright 2017 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/wasm/baseline/liftoff-compiler.h"

#include <array>
#include <optional>

#include "src/base/enum-set.h"
#include "src/base/sanitizer/msan.h"
#include "src/base/strong-alias.h"
#include "src/base/unique-array.h"
#include "src/codegen/assembler-inl.h"
// TODO(clemensb): Remove dependences on compiler stuff.
#include "src/codegen/external-reference.h"
#include "src/codegen/interface-descriptors-inl.h"
#include "src/codegen/machine-type.h"
#include "src/codegen/macro-assembler-inl.h"
#include "src/codegen/register-configuration.h"
#include "src/compiler/access-builder.h"
#include "src/compiler/backend/simd-shuffle.h"
#include "src/compiler/wasm-compiler.h"
#include "src/logging/counters.h"
#include "src/logging/log.h"
#include "src/objects/contexts.h"
#include "src/objects/smi.h"
#include "src/roots/roots.h"
#include "src/strings/unicode.h"
#include "src/tracing/trace-event.h"
#include "src/utils/ostreams.h"
#include "src/utils/utils.h"
#include "src/wasm/baseline/liftoff-assembler-inl.h"
#include "src/wasm/baseline/liftoff-register.h"
#include "src/wasm/basic-block-calculator.h"
#include "src/wasm/compilation-environment-inl.h"
#include "src/wasm/function-body-decoder-impl.h"
#include "src/wasm/function-compiler.h"
#include "src/wasm/wasm-code-coverage.h"
#include "src/wasm/wasm-debug.h"
#include "src/wasm/wasm-engine.h"
#include "src/wasm/wasm-linkage.h"
#include "src/wasm/wasm-objects.h"
#include "src/wasm/wasm-opcodes-inl.h"
#include "src/wasm/wasm-tracing.h"

namespace v8::internal::wasm {

using VarState = LiftoffAssembler::VarState;
constexpr auto kRegister = VarState::kRegister;
constexpr auto kIntConst = VarState::kIntConst;
constexpr auto kStack = VarState::kStack;

namespace {

#define __ asm_.

// It's important that we don't modify the LiftoffAssembler's cache state
// in conditionally-executed code paths. Creating these witnesses helps
// enforce that (using DCHECKs in the cache state).
// Conditional jump instructions require a witness to have been created (to
// make sure we don't forget); the witness should stay alive until the label
// is bound where regular control flow resumes. This implies that when we're
// jumping to a trap, the live range of the witness isn't important.
#define FREEZE_STATE(witness_name) FreezeCacheState witness_name(asm_)

#define TRACE(...)                                                \
  do {                                                            \
    if (v8_flags.trace_liftoff) PrintF("[liftoff] " __VA_ARGS__); \
  } while (false)

#define WASM_TRUSTED_INSTANCE_DATA_FIELD_OFFSET(name) \
  WasmTrustedInstanceData::k##name##Offset

template <int expected_size, int actual_size>
struct assert_field_size {
  static_assert(expected_size == actual_size,
                "field in WasmInstance does not have the expected size");
  static constexpr int size = actual_size;
};

#define WASM_TRUSTED_INSTANCE_DATA_FIELD_SIZE(name) \
  FIELD_SIZE(WasmTrustedInstanceData::k##name##Offset)

#define LOAD_INSTANCE_FIELD(dst, name, load_size, pinned)            \
  __ LoadFromInstance(                                               \
      dst, LoadInstanceIntoRegister(pinned, dst),                    \
      WASM_TRUSTED_INSTANCE_DATA_FIELD_OFFSET(name),                 \
      assert_field_size<WASM_TRUSTED_INSTANCE_DATA_FIELD_SIZE(name), \
                        load_size>::size);

#define LOAD_TAGGED_PTR_INSTANCE_FIELD(dst, name, pinned)                  \
  static_assert(                                                           \
      WASM_TRUSTED_INSTANCE_DATA_FIELD_SIZE(name) == kTaggedSize,          \
      "field in WasmTrustedInstanceData does not have the expected size"); \
  __ LoadTaggedPointerFromInstance(                                        \
      dst, LoadInstanceIntoRegister(pinned, dst),                          \
      WASM_TRUSTED_INSTANCE_DATA_FIELD_OFFSET(name));

#define LOAD_TAGGED_PTR_FROM_INSTANCE(dst, name, instance)                 \
  static_assert(                                                           \
      WASM_TRUSTED_INSTANCE_DATA_FIELD_SIZE(name) == kTaggedSize,          \
      "field in WasmTrustedInstanceData does not have the expected size"); \
  __ LoadTaggedPointerFromInstance(                                        \
      dst, instance, WASM_TRUSTED_INSTANCE_DATA_FIELD_OFFSET(name));

#define LOAD_PROTECTED_PTR_INSTANCE_FIELD(dst, name, pinned)                 \
  static_assert(                                                             \
      WASM_TRUSTED_INSTANCE_DATA_FIELD_SIZE(Protected##name) == kTaggedSize, \
      "field in WasmTrustedInstanceData does not have the expected size");   \
  __ LoadProtectedPointer(                                                   \
      dst, LoadInstanceIntoRegister(pinned, dst),                            \
      WASM_TRUSTED_INSTANCE_DATA_FIELD_OFFSET(Protected##name));

// Liftoff's code comments are intentionally without source location to keep
// readability up.
#ifdef V8_CODE_COMMENTS
#define CODE_COMMENT(str)                      \
  do {                                         \
    if (V8_UNLIKELY(v8_flags.code_comments)) { \
      __ RecordComment(str, SourceLocation{}); \
    }                                          \
  } while (false)
#define SCOPED_CODE_COMMENT(str)                                \
  AssemblerBase::CodeComment CONCAT(scoped_comment_, __LINE__)( \
      &asm_, str, SourceLocation{})
#else
#define CODE_COMMENT(str) ((void)0)
#define SCOPED_CODE_COMMENT(str) ((void)0)
#endif

// Returns the complexity cost of an opcode for fuzzer step tracking.
// These weights are chosen to reflect the backend complexity (TurboFan/
// Turboshaft graph size and edge density) and runtime cost.
// By charging more for complex opcodes, we prevent fuzzer-generated modules
// from exceeding backend limits (like register allocation timeouts).
constexpr int GetOpcodeCost(WasmOpcode opcode) {
  switch (opcode) {
    // Opcodes that trigger memory growth and external memory reallocation.
    // Memory allocation, zeroing, and external memory GC accounting have high
    // overhead, so we charge a higher static cost to prevent GC thrashing in
    // loops.
    case kExprMemoryGrow:
      return 10000;

    // Opcodes that trigger runtime calls and process bulk data.
    // These can have execution times significantly higher than a single
    // instruction and often involve complex backend lowering.
    case kExprMemoryCopy:
    case kExprMemoryFill:
    case kExprMemoryInit:
    case kExprDataDrop:
    case kExprTableCopy:
    case kExprTableFill:
    case kExprTableInit:
    case kExprElemDrop:
    case kExprArrayCopy:
    case kExprArrayFill:
    case kExprArrayInitData:
    case kExprArrayInitElem:
    case kExprStringNewWtf8Array:
    case kExprStringNewWtf16Array:
    case kExprStringNewUtf8Array:
    case kExprStringNewLossyUtf8Array:
    case kExprStringNewUtf8ArrayTry:
    case kExprStringEncodeWtf8Array:
    case kExprStringEncodeWtf16Array:
    case kExprStringEncodeUtf8Array:
    case kExprStringEncodeLossyUtf8Array:
    case kExprI32AtomicWait:
    case kExprI64AtomicWait:
    case kExprStringConst:
    case kExprStringConcat:
    case kExprStringViewWtf8Slice:
    case kExprStringViewWtf16Slice:
    case kExprStringViewIterSlice:
    case kExprThrow:
    case kExprRethrow:
    case kExprThrowRef:
      return 1000;

    // Opcodes that perform heap allocations or introduce high edge density in
    // the backend. These significantly increase register allocator pressure and
    // graph complexity.
    case kExprStructNew:
    case kExprStructNewDefault:
    case kExprStructNewDefaultDesc:
    case kExprArrayNew:
    case kExprArrayNewDefault:
    case kExprArrayNewFixed:
    case kExprArrayNewData:
    case kExprArrayNewElem:
    case kExprStringNewWtf8:
    case kExprStringNewWtf16:
    case kExprStringNewUtf8:
    case kExprStringNewLossyUtf8:
    case kExprStringNewUtf8Try:
    case kExprCallIndirect:
    case kExprCallRef:
    case kExprReturnCallIndirect:
    case kExprReturnCallRef:
    case kExprBrTable:
    case kExprTry:
    case kExprCatch:
    case kExprCatchAll:
      return 20;

    // Opcodes that introduce simple control flow branches or type checks.
    // Each of these typically results in at least one additional block in
    // TurboFan/Turboshaft.
    case kExprIf:
    case kExprLoop:
    case kExprBrIf:
    case kExprBrOnNull:
    case kExprBrOnNonNull:
    case kExprBrOnCast:
    case kExprBrOnCastFail:
    case kExprRefTest:
    case kExprRefTestNull:
    case kExprRefCast:
    case kExprRefCastNull:
    case kExprRefCastNop:
    case kExprAnyConvertExtern:
    case kExprExternConvertAny:
      return 5;

    // Baseline for simple instructions that typically map to a small number of
    // machine instructions within a single block.
    default:
      return 1;
  }
}

constexpr ValueKind kIntPtrKind = LiftoffAssembler::kIntPtrKind;
constexpr ValueKind kSmiKind = LiftoffAssembler::kSmiKind;

// Used to construct fixed-size signatures: MakeSig::Returns(...).Params(...);
using MakeSig = FixedSizeSignature<ValueKind>;

#if V8_TARGET_ARCH_ARM64
// On ARM64, the Assembler keeps track of pointers to Labels to resolve
// branches to distant targets. Moving labels would confuse the Assembler,
// thus store the label in the Zone.
class MovableLabel {
 public:
  MOVE_ONLY_NO_DEFAULT_CONSTRUCTOR(MovableLabel);
  explicit MovableLabel(Zone* zone) : label_(zone->New<Label>()) {}

  Label* get() { return label_; }

 private:
  Label* label_;
};
#else
// On all other platforms, just store the Label directly.
class MovableLabel {
 public:
  MOVE_ONLY_NO_DEFAULT_CONSTRUCTOR(MovableLabel);
  explicit MovableLabel(Zone*) {}

  Label* get() { return &label_; }

 private:
  Label label_;
};
#endif

compiler::CallDescriptor* GetLoweredCallDescriptor(
    Zone* zone, compiler::CallDescriptor* call_desc) {
  return kSystemPointerSize == 4
             ? compiler::GetI32WasmCallDescriptor(zone, call_desc)
             : call_desc;
}

constexpr Condition GetCompareCondition(WasmOpcode opcode) {
  switch (opcode) {
    case kExprI32Eq:
      return kEqual;
    case kExprI32Ne:
      return kNotEqual;
    case kExprI32LtS:
      return kLessThan;
    case kExprI32LtU:
      return kUnsignedLessThan;
    case kExprI32GtS:
      return kGreaterThan;
    case kExprI32GtU:
      return kUnsignedGreaterThan;
    case kExprI32LeS:
      return kLessThanEqual;
    case kExprI32LeU:
      return kUnsignedLessThanEqual;
    case kExprI32GeS:
      return kGreaterThanEqual;
    case kExprI32GeU:
      return kUnsignedGreaterThanEqual;
    default:
      UNREACHABLE();
  }
}

// Builds a {DebugSideTable}.
class DebugSideTableBuilder {
  using Entry = DebugSideTable::Entry;
  using Value = Entry::Value;

 public:
  enum AssumeSpilling {
    // All register values will be spilled before the pc covered by the debug
    // side table entry. Register slots will be marked as stack slots in the
    // generated debug side table entry.
    kAssumeSpilling,
    // Register slots will be written out as they are.
    kAllowRegisters,
    // Register slots cannot appear since we already spilled.
    kDidSpill
  };

  class EntryBuilder {
   public:
    explicit EntryBuilder(int pc_offset, int stack_height,
                          std::vector<Value> changed_values)
        : pc_offset_(pc_offset),
          stack_height_(stack_height),
          changed_values_(std::move(changed_values)) {}

    Entry ToTableEntry() {
      return Entry{pc_offset_, stack_height_, std::move(changed_values_)};
    }

    void MinimizeBasedOnPreviousStack(const std::vector<Value>& last_values) {
      auto dst = changed_values_.begin();
      auto end = changed_values_.end();
      for (auto src = dst; src != end; ++src) {
        if (src->index < static_cast<int>(last_values.size()) &&
            *src == last_values[src->index]) {
          continue;
        }
        if (dst != src) *dst = *src;
        ++dst;
      }
      changed_values_.erase(dst, end);
    }

    int pc_offset() const { return pc_offset_; }
    void set_pc_offset(int new_pc_offset) { pc_offset_ = new_pc_offset; }

   private:
    int pc_offset_;
    int stack_height_;
    std::vector<Value> changed_values_;
  };

  // Adds a new entry in regular code.
  void NewEntry(int pc_offset,
                base::Vector<DebugSideTable::Entry::Value> values) {
    entries_.emplace_back(pc_offset, static_cast<int>(values.size()),
                          GetChangedStackValues(last_values_, values));
  }

  // Adds a new entry for OOL code, and returns a pointer to a builder for
  // modifying that entry.
  EntryBuilder* NewOOLEntry(base::Vector<DebugSideTable::Entry::Value> values) {
    constexpr int kNoPcOffsetYet = -1;
    ool_entries_.emplace_back(kNoPcOffsetYet, static_cast<int>(values.size()),
                              GetChangedStackValues(last_ool_values_, values));
    return &ool_entries_.back();
  }

  void SetNumLocals(int num_locals) {
    DCHECK_EQ(-1, num_locals_);
    DCHECK_LE(0, num_locals);
    num_locals_ = num_locals;
  }

  std::unique_ptr<DebugSideTable> GenerateDebugSideTable() {
    DCHECK_LE(0, num_locals_);

    // Connect {entries_} and {ool_entries_} by removing redundant stack
    // information from the first {ool_entries_} entry (based on
    // {last_values_}).
    if (!entries_.empty() && !ool_entries_.empty()) {
      ool_entries_.front().MinimizeBasedOnPreviousStack(last_values_);
    }

    std::vector<Entry> entries;
    entries.reserve(entries_.size() + ool_entries_.size());
    for (auto& entry : entries_) entries.push_back(entry.ToTableEntry());
    for (auto& entry : ool_entries_) entries.push_back(entry.ToTableEntry());
    DCHECK(std::is_sorted(
        entries.begin(), entries.end(),
        [](Entry& a, Entry& b) { return a.pc_offset() < b.pc_offset(); }));
    return std::make_unique<DebugSideTable>(num_locals_, std::move(entries));
  }

 private:
  static std::vector<Value> GetChangedStackValues(
      std::vector<Value>& last_values, base::Vector<Value> values) {
    std::vector<Value> changed_values;
    int old_stack_size = static_cast<int>(last_values.size());
    last_values.resize(values.size());

    int index = 0;
    for (const auto& value : values) {
      if (index >= old_stack_size || last_values[index] != value) {
        changed_values.push_back(value);
        last_values[index] = value;
      }
      ++index;
    }
    return changed_values;
  }

  int num_locals_ = -1;
  // Keep a snapshot of the stack of the last entry, to generate a delta to the
  // next entry.
  std::vector<Value> last_values_;
  std::vector<EntryBuilder> entries_;
  // Keep OOL code entries separate so we can do proper delta-encoding (more
  // entries might be added between the existing {entries_} and the
  // {ool_entries_}). Store the entries in a list so the pointer is not
  // invalidated by adding more entries.
  std::vector<Value> last_ool_values_;
  std::list<EntryBuilder> ool_entries_;
};

void CheckBailoutAllowed(LiftoffBailoutReason reason, const char* detail,
                         const CompilationEnv* env) {
  // Decode errors are ok.
  if (reason == kDecodeError) return;

  // --liftoff-only ensures that tests actually exercise the Liftoff path
  // without bailing out. We also fail for missing CPU support, to avoid
  // running any TurboFan code under --liftoff-only.
  if (v8_flags.liftoff_only) {
    FATAL("--liftoff-only: treating bailout as fatal error. Cause: %s", detail);
  }

  // Missing CPU features are generally OK, except with --liftoff-only.
  if (reason == kMissingCPUFeature) return;

  // If --enable-testing-opcode-in-wasm is set, we are expected to bailout with
  // "testing opcode".
  if (v8_flags.enable_testing_opcode_in_wasm &&
      strcmp(detail, "testing opcode") == 0) {
    return;
  }

  // Some externally maintained architectures don't fully implement Liftoff yet.
#if V8_TARGET_ARCH_MIPS64 || V8_TARGET_ARCH_S390X || V8_TARGET_ARCH_PPC64 || \
    V8_TARGET_ARCH_LOONG64
  return;
#endif

#if V8_TARGET_ARCH_ARM
  // Allow bailout for missing ARMv7 support.
  if (!CpuFeatures::IsSupported(ARMv7) && reason == kUnsupportedArchitecture) {
    return;
  }
#endif

#define LIST_FEATURE(name, ...) WasmEnabledFeature::name,
  constexpr WasmEnabledFeatures kExperimentalFeatures{
      FOREACH_EXPERIMENTAL_FEATURE_FLAG(IGNORE_NON_WASM_FEATURE, LIST_FEATURE,
                                        IGNORE_NON_WASM_FEATURE)};
#undef LIST_FEATURE

  // Bailout is allowed if any experimental feature is enabled.
  if (env->enabled_features.contains_any(kExperimentalFeatures)) return;

  // Otherwise, bailout is not allowed.
  FATAL("Liftoff bailout should not happen. Cause: %s\n", detail);
}

class TempRegisterScope {
 public:
  LiftoffRegister Acquire(RegClass rc) {
    LiftoffRegList candidates = free_temps_ & GetCacheRegList(rc);
    DCHECK(!candidates.is_empty());
    return free_temps_.clear(candidates.GetFirstRegSet());
  }

  void Return(LiftoffRegister&& temp) {
    DCHECK(!free_temps_.has(temp));
    free_temps_.set(temp);
  }

  void Return(Register&& temp) {
    Return(LiftoffRegister{temp});
    temp = no_reg;
  }

  LiftoffRegList AddTempRegisters(int count, RegClass rc,
                                  LiftoffAssembler* lasm,
                                  LiftoffRegList pinned) {
    LiftoffRegList temps;
    pinned |= free_temps_;
    for (int i = 0; i < count; ++i) {
      temps.set(lasm->GetUnusedRegister(rc, pinned | temps));
    }
    free_temps_ |= temps;
    return temps;
  }

 private:
  LiftoffRegList free_temps_;
};

class ScopedTempRegister {
 public:
  ScopedTempRegister(TempRegisterScope& temp_scope, RegClass rc)
      : reg_(temp_scope.Acquire(rc)), temp_scope_(&temp_scope) {}

  ScopedTempRegister(const ScopedTempRegister&) = delete;

  ScopedTempRegister(ScopedTempRegister&& other) V8_NOEXCEPT
      : reg_(other.reg_),
        temp_scope_(other.temp_scope_) {
    other.temp_scope_ = nullptr;
  }

  ScopedTempRegister& operator=(const ScopedTempRegister&) = delete;

  ~ScopedTempRegister() {
    if (temp_scope_) Reset();
  }

  LiftoffRegister reg() const {
    DCHECK_NOT_NULL(temp_scope_);
    return reg_;
  }

  Register gp_reg() const { return reg().gp(); }

  void Reset() {
    DCHECK_NOT_NULL(temp_scope_);
    temp_scope_->Return(std::move(reg_));
    temp_scope_ = nullptr;
  }

 private:
  LiftoffRegister reg_;
  TempRegisterScope* temp_scope_;
};

// The Custom Descriptors proposal provides a way to configure JS-side
// prototypes by calling a compile-time import from the start function,
// passing three large arrays to it.
// To speed up that operation, we detect this pattern, and avoid materializing
// the arrays by instead calling a runtime function that reads the respective
// element/data segments directly. This class provides the pattern-matching
// logic.
class PrototypeSetupSequenceDetector : public Decoder {
 public:
  PrototypeSetupSequenceDetector(const uint8_t* start, const uint8_t* end,
                                 uint32_t offset, const WasmModule* module)
      : Decoder(start, end, offset), module_(module) {}

  bool DetectSequence(LiftoffAssembler::CacheState* cache_state) {
    // Look back: we must just have gotten two i32 constants (probably via
    // i32.const, but as long as they're on the value stack we don't care
    // how they got there).
    DCHECK_LE(2, cache_state->stack_height());
    const LiftoffVarState& start1 = cache_state->stack_state.end()[-2];
    if (!start1.is_const()) return false;
    if (start1.kind() != kI32) return false;
    recorded_constants_[0] = start1.i32_const();

    const LiftoffVarState& length1 = cache_state->stack_state.end()[-1];
    if (!length1.is_const()) return false;
    if (length1.kind() != kI32) return false;
    recorded_constants_[1] = length1.i32_const();

    // Look ahead to the rest of the sequence.
    //
    // array.new_elem $array-of-externref
    if (!ExpectArrayNewSegment(kExprArrayNewElem, array_of_extern,
                               recorded_constants_[0], recorded_constants_[1],
                               recorded_constants_[2])) {
      return false;
    }
    // i32.const start
    // i32.const end
    if (!ExpectI32Const(recorded_constants_[3])) return false;
    if (!ExpectI32Const(recorded_constants_[4])) return false;
    // array.new_elem $array-of-funcref
    if (!ExpectArrayNewSegment(kExprArrayNewElem, array_of_func,
                               recorded_constants_[3], recorded_constants_[4],
                               recorded_constants_[5])) {
      return false;
    }
    // i32.const start
    // i32.const end
    if (!ExpectI32Const(recorded_constants_[6])) return false;
    if (!ExpectI32Const(recorded_constants_[7])) return false;
    // array.new_data $array-of-i8
    if (!ExpectArrayNewSegment(kExprArrayNewData, array_of_i8,
                               recorded_constants_[6], recorded_constants_[7],
                               recorded_constants_[8])) {
      return false;
    }
    // global.get $constructors
    if (!ExpectGlobalGetImportedImmutableExternref()) return false;
    // call $configureAll
    final_call_position_ = position();
    final_call_pc_ = pc();
    if (!ExpectCallImportedWithSig(
            TypeCanonicalizer::kPredefinedSigIndex_configureAll)) {
      return false;
    }
    return ok();
  }

  int function_index() const { return function_index_; }
  int global_offset() const { return global_offset_; }
  uint32_t final_call_position() const { return final_call_position_; }
  const uint8_t* final_call_pc() const { return final_call_pc_; }
  uint32_t recorded_constant(int i) const { return recorded_constants_[i]; }

 private:
  static constexpr char* kNoTrace = nullptr;
  static constexpr CanonicalTypeIndex array_of_extern =
      TypeCanonicalizer::kPredefinedArrayExternRefIndex;
  static constexpr CanonicalTypeIndex array_of_func =
      TypeCanonicalizer::kPredefinedArrayFuncRefIndex;
  static constexpr CanonicalTypeIndex array_of_i8 =
      TypeCanonicalizer::kPredefinedArrayI8Index;

  static constexpr size_t kNumRecordedConstants = 9;

  bool ExpectArrayNewSegment(WasmOpcode opcode, CanonicalTypeIndex type,
                             uint32_t start, uint32_t length,
                             uint32_t& recorded_segment_index) {
    if (consume_u8() != kGCPrefix) return false;
    if (consume_u8() != (opcode & 0xFF)) return false;
    ModuleTypeIndex actual_type{consume_u32v(kNoTrace)};
    if (!module_->has_array(actual_type)) return false;
    if (module_->canonical_type_id(actual_type) != type) return false;
    uint32_t segment_index = consume_u32v(kNoTrace);
    ValueType element_type = module_->array_type(actual_type)->element_type();
    if (element_type.is_ref()) {
      if (segment_index >= module_->elem_segments.size()) return false;
      uint32_t segment_length =
          module_->elem_segments[segment_index].element_count;
      if (start > segment_length) return false;
      if (length > segment_length - start) return false;
    } else {
      if (segment_index >= module_->num_declared_data_segments) return false;
      // We can't inspect the segment yet, because it comes after the code
      // section and we might be streaming.
    }
    if (length > static_cast<uint32_t>(
                     WasmArray::MaxLength(element_type.value_kind_size()))) {
      return false;
    }
    recorded_segment_index = segment_index;
    return true;
  }

  bool ExpectI32Const(uint32_t& record) {
    if (consume_u8() != kExprI32Const) return false;
    record = consume_i32v(kNoTrace);  // Constant value.
    return true;
  }

  bool ExpectGlobalGetImportedImmutableExternref() {
    if (consume_u8() != kExprGlobalGet) return false;
    uint32_t global_index = consume_u32v(kNoTrace);
    if (global_index >= module_->num_imported_globals) return false;
    const WasmGlobal& global = module_->globals[global_index];
    if (global.type != kWasmExternRef) return false;
    if (global.mutability) return false;
    global_offset_ = global.index_in_buffer;
    return true;
  }

  bool ExpectCallImportedWithSig(CanonicalTypeIndex sig) {
    if (consume_u8() != kExprCallFunction) return false;
    function_index_ = consume_u32v(kNoTrace);
    if (function_index_ >= module_->num_imported_functions) return false;
    if (module_->canonical_sig_id(
            module_->functions[function_index_].sig_index) != sig) {
      return false;
    }
    // Do not inspect `module_->type_feedback.well_known_imports` here: it is
    // mutated at instantiation time (e.g. kUninstantiated -> kGeneric) and
    // after streaming code-section decoding, whereas Liftoff compilation must
    // be deterministic across initial compilation and deopt recompilation so
    // the frame size matches. The emitted code checks the instance's
    // `well_known_imports` array dynamically at runtime.
    return true;
  }

  const WasmModule* module_;
  uint32_t function_index_{~0u};
  uint32_t global_offset_{~0u};
  uint32_t final_call_position_{0};
  const uint8_t* final_call_pc_{nullptr};
  // Collects certain constants found while detecting the right sequence,
  // to be emitted into the fast-path code.
  std::array<uint32_t, kNumRecordedConstants> recorded_constants_;
};

// See docs/wasm/liftoff.md for design decisions and invariants.
class LiftoffCompiler {
 public:
  using ValidationTag = Decoder::NoValidationTag;
  using Value = ValueBase<ValidationTag>;
  static constexpr bool kUsesPoppedArgs = false;

  // Some constants for tier-up checks.
  // In general we use the number of executed machine code bytes as an estimate
  // of how much time was spent in this function.
  // - {kTierUpCostForCheck} is the cost for checking for the tier-up itself,
  //   which is added to the PC distance on every tier-up check. This cost is
  //   for loading the tiering budget, subtracting from one entry in the array,
  //   and the conditional branch if the value is negative.
  // - {kTierUpCostForFunctionEntry} reflects the cost of function entry
  //   overhead, including calling the frame setup stub (which lives in another
  //   code object, chases the feedback vector array, and updates the invocation
  //   count) as well as frame setup/teardown. Charging a realistic entry cost
  //   ensures frequently-called small functions (common in WasmGC) tier up
  //   without requiring excessive call counts, while leaving loop backedge
  //   tiering unaffected.
  static constexpr int kTierUpCostForCheck = 20;
  static constexpr int kTierUpCostForFunctionEntry = 1000;
  // Charging a capped per-call cost orders tier-up top-down (callers
  // tier up before tiny leaves and inline them) while keeping leaves at
  // baseline speed so un-inlinable polymorphic leaves do not starve.
  // kMaxTierUpCallBonus caps the combined entry+call cost near 8192
  // (1000 + 7200 = 8200), while capping the return body cost avoids
  // premature tier-up of huge loop-free/switch functions on cold returns
  // (loop backedges remain uncapped).
  static constexpr int kTierUpCostPerCall = 1500;
  static constexpr int kMaxTierUpCallBonus = 7200;
  static constexpr int kMaxTierUpReturnBodyCost = 4096;

  struct ElseState {
    explicit ElseState(Zone* zone) : label(zone), state(zone) {}
    MovableLabel label;
    LiftoffAssembler::CacheState state;
  };

  struct FastPathEndState {
    explicit FastPathEndState(Zone* zone) : label(zone), state(zone) {}
    MovableLabel label;
    LiftoffAssembler::CacheState state;
    const uint8_t* pc{nullptr};
  };

  struct TryInfo {
    explicit TryInfo(Zone* zone) : catch_state(zone) {}
    LiftoffAssembler::CacheState catch_state;
    Label catch_label;
    bool catch_reached = false;
    bool in_handler = false;
  };

  struct Control : public ControlBase<Value, ValidationTag> {
    ElseState* else_state = nullptr;
    LiftoffAssembler::CacheState label_state;
    MovableLabel label;
    TryInfo* try_info = nullptr;
    // Number of exceptions on the stack below this control.
    int num_exceptions = 0;

    MOVE_ONLY_NO_DEFAULT_CONSTRUCTOR(Control);

    template <typename... Args>
    explicit Control(Zone* zone, Args&&... args) V8_NOEXCEPT
        : ControlBase(zone, std::forward<Args>(args)...),
          label_state(zone),
          label(zone) {}
  };

  using FullDecoder = WasmFullDecoder<ValidationTag, LiftoffCompiler>;
  using ValueKindSig = LiftoffAssembler::ValueKindSig;

  class MostlySmallValueKindSig : public Signature<ValueKind> {
   public:
    MostlySmallValueKindSig(Zone* zone, const FunctionSig* sig)
        : Signature<ValueKind>(sig->return_count(), sig->parameter_count(),
                               MakeKinds(inline_storage_, zone, sig)) {}

   private:
    static constexpr size_t kInlineStorage = 8;

    static ValueKind* MakeKinds(ValueKind* storage, Zone* zone,
                                const FunctionSig* sig) {
      const size_t size = sig->parameter_count() + sig->return_count();
      if (V8_UNLIKELY(size > kInlineStorage)) {
        storage = zone->AllocateArray<ValueKind>(size);
      }
      std::transform(sig->all().begin(), sig->all().end(), storage,
                     [](ValueType type) { return type.kind(); });
      return storage;
    }

    ValueKind inline_storage_[kInlineStorage];
  };

  // For debugging, we need to spill registers before a trap or a stack check to
  // be able to inspect them.
  struct SpilledRegistersForInspection : public ZoneObject {
    struct Entry {
      int offset;
      LiftoffRegister reg;
      ValueKind kind;
    };
    ZoneVector<Entry> entries;

    explicit SpilledRegistersForInspection(Zone* zone) : entries(zone) {}
  };

  struct OutOfLineSafepointInfo {
    ZoneVector<int> slots;
    LiftoffRegList spills;

    explicit OutOfLineSafepointInfo(Zone* zone) : slots(zone) {}
  };

  struct OutOfLineCode : public ZoneObject {
    Label label;
    Label continuation;
    Builtin builtin;
    WasmCodePosition position;
    LiftoffRegList regs_to_save;
    Register cached_instance_data{no_reg};
    Register cached_mem_start{no_reg};
    int cached_mem_index{-1};
    OutOfLineSafepointInfo* safepoint_info = nullptr;
    // These two pointers will only be used for debug code:
    SpilledRegistersForInspection* spilled_registers = nullptr;
    DebugSideTableBuilder::EntryBuilder* debug_sidetable_entry_builder =
        nullptr;

    // Named constructors, adding the allocated object to {list}:
    static OutOfLineCode* Trap(
        Zone* zone, ZoneVector<OutOfLineCode*>* list, Builtin builtin,
        WasmCodePosition pos, OutOfLineSafepointInfo* safepoint_info,
        DebugSideTableBuilder::EntryBuilder* debug_sidetable_entry_builder) {
      DCHECK_LT(0, pos);
      OutOfLineCode* ool = zone->New<OutOfLineCode>();
      ool->builtin = builtin;
      ool->position = pos;
      ool->safepoint_info = safepoint_info;
      ool->debug_sidetable_entry_builder = debug_sidetable_entry_builder;
      list->push_back(ool);
      return ool;
    }
    static OutOfLineCode* StackCheck(
        Zone* zone, ZoneVector<OutOfLineCode*>* list, WasmCodePosition pos,
        LiftoffRegList regs_to_save, Register cached_instance_data,
        Register cached_mem_start, int cached_mem_index,
        SpilledRegistersForInspection* spilled_regs,
        OutOfLineSafepointInfo* safepoint_info,
        DebugSideTableBuilder::EntryBuilder* debug_sidetable_entry_builder) {
      Builtin stack_guard = Builtin::kWasmStackGuard;
      if (v8_flags.wasm_growable_stacks) {
        stack_guard = Builtin::kWasmGrowableStackGuard;
      }
      OutOfLineCode* ool = zone->New<OutOfLineCode>();
      ool->builtin = stack_guard;
      ool->position = pos;
      ool->regs_to_save = regs_to_save;
      ool->cached_instance_data = cached_instance_data;
      ool->cached_mem_start = cached_mem_start;
      ool->cached_mem_index = cached_mem_index;
      ool->safepoint_info = safepoint_info;
      ool->spilled_registers = spilled_regs;
      ool->debug_sidetable_entry_builder = debug_sidetable_entry_builder;
      list->push_back(ool);
      return ool;
    }
    static OutOfLineCode* TierupCheck(
        Zone* zone, ZoneVector<OutOfLineCode*>* list, WasmCodePosition pos,
        LiftoffRegList regs_to_save, Register cached_instance_data,
        Register cached_mem_start, int cached_mem_index,
        SpilledRegistersForInspection* spilled_regs,
        OutOfLineSafepointInfo* safepoint_info,
        DebugSideTableBuilder::EntryBuilder* debug_sidetable_entry_builder) {
      OutOfLineCode* ool = zone->New<OutOfLineCode>();
      ool->builtin = Builtin::kWasmTriggerTierUp;
      ool->position = pos;
      ool->regs_to_save = regs_to_save;
      ool->cached_instance_data = cached_instance_data;
      ool->cached_mem_start = cached_mem_start;
      ool->cached_mem_index = cached_mem_index;
      ool->safepoint_info = safepoint_info;
      ool->spilled_registers = spilled_regs;
      ool->debug_sidetable_entry_builder = debug_sidetable_entry_builder;
      list->push_back(ool);
      return ool;
    }
    static OutOfLineCode* DeoptPoint(Zone* zone,
                                     ZoneVector<OutOfLineCode*>* list,
                                     LiftoffRegList regs_to_save,
                                     Register cached_instance_data,
                                     Register cached_mem_start,
                                     int cached_mem_index,
                                     OutOfLineSafepointInfo* safepoint_info) {
      OutOfLineCode* ool = zone->New<OutOfLineCode>();
      ool->builtin = Builtin::kWasmLiftoffDeoptFinish;
      ool->position = kNoSourcePosition;
      ool->regs_to_save = regs_to_save;
      ool->cached_instance_data = cached_instance_data;
      ool->cached_mem_start = cached_mem_start;
      ool->cached_mem_index = cached_mem_index;
      ool->safepoint_info = safepoint_info;
      list->push_back(ool);
      return ool;
    }
  };

  static FunctionBodyHints LoadBodyHints(const CompilationEnv* env,
                                         int func_index) {
    DCHECK_NOT_NULL(env);
    DCHECK_NOT_NULL(env->module);
    DCHECK_GE(func_index, 0);
    DCHECK_LT(static_cast<uint32_t>(func_index), env->module->functions.size());
    return env->module->functions[func_index].hints();
  }

  static bool ComputeUseLoopHints(ForDebugging for_debugging,
                                  FunctionBodyHints hints) {
    // Disable loop hints for debugging builds so DebugSideTable and debug OSR
    // layouts remain uniform, and skip functions with calls in any loop since
    // an in-loop call would spill pinned locals and force back-edge reloads.
    return !for_debugging && hints.is_valid() && !hints.has_calls_in_loop();
  }

  using ForMetadataOnly = base::StrongAlias<struct ForMetadataOnlyTag, bool>;

  LiftoffCompiler(compiler::CallDescriptor* call_descriptor,
                  CompilationEnv* env, Zone* zone,
                  std::unique_ptr<AssemblerBuffer> buffer,
                  DebugSideTableBuilder* debug_sidetable_builder,
                  const LiftoffOptions& options,
                  WasmFunctionCoverageData* coverage_data,
                  ForMetadataOnly for_metadata_only)
      : asm_(zone, std::move(buffer)),
        return_label_state_(zone),
        descriptor_(GetLoweredCallDescriptor(zone, call_descriptor)),
        env_(env),
        debug_sidetable_builder_(debug_sidetable_builder),
        for_debugging_(options.for_debugging),
        func_index_(options.func_index),
        hints_(LoadBodyHints(env, options.func_index)),
        use_loop_hints_(ComputeUseLoopHints(options.for_debugging, hints_)),
        for_metadata_only_(for_metadata_only),
        out_of_line_code_(zone),
        out_of_line_code_without_safepoints_(zone),
        source_position_table_builder_(
            zone, options.generate_source_positions
                      ? SourcePositionTableBuilder::RECORD_SOURCE_POSITIONS
                      : SourcePositionTableBuilder::OMIT_SOURCE_POSITIONS),
        trapping_instructions_(zone),
        zone_(zone),
        safepoint_table_builder_(zone_,
                                 SafepointTableBuilder::LazyDeoptSupport::kNo),
        next_breakpoint_ptr_(options.breakpoints.begin()),
        next_breakpoint_end_(options.breakpoints.end()),
        next_dead_breakpoint_ptr_(options.dead_breakpoints.begin()),
        next_dead_breakpoint_end_(options.dead_breakpoints.end()),
        handlers_(zone),
        encountered_call_instructions_(zone),
        max_steps_(options.max_steps),
        deopt_info_bytecode_offset_(options.deopt_info_bytecode_offset),
        deopt_location_kind_(options.deopt_location_kind) {
    // We often see huge numbers of traps per function, so pre-reserve some
    // space in that vector. 128 entries is enough for ~94% of functions on
    // modern modules, as of 2022-06-03.
    out_of_line_code_without_safepoints_.reserve(128);
    // OOL code *with* safepoints is used for stack checks (at function entry
    // and in loops), tierup checks (at function exit), and deopt points.
    out_of_line_code_.reserve(4);

    // If there are no breakpoints, both pointers should be nullptr.
    DCHECK_IMPLIES(
        next_breakpoint_ptr_ == next_breakpoint_end_,
        next_breakpoint_ptr_ == nullptr && next_breakpoint_end_ == nullptr);
    DCHECK_IMPLIES(next_dead_breakpoint_ptr_ == next_dead_breakpoint_end_,
                   next_dead_breakpoint_ptr_ == nullptr &&
                       next_dead_breakpoint_end_ == nullptr);
    DCHECK_IMPLIES(!for_debugging_, debug_sidetable_builder_ == nullptr);

    if (v8_flags.wasm_code_coverage) {
      DCHECK(for_debugging_);
      coverage_instrumentation_ =
          std::make_unique<WasmCoverageInstrumentation<FullDecoder>>(
              coverage_data);
    }
  }

  bool did_bailout() const { return bailout_reason_ != kNoReason; }
  LiftoffBailoutReason bailout_reason() const { return bailout_reason_; }

  void GetCode(CodeDesc* desc) {
    asm_.GetCode(nullptr, desc, &safepoint_table_builder_,
                 handler_table_offset_);
  }

  std::unique_ptr<AssemblerBuffer> ReleaseBuffer() {
    return asm_.ReleaseBuffer();
  }

  std::unique_ptr<LiftoffFrameDescriptionForDeopt> ReleaseFrameDescriptions() {
    return std::move(frame_description_);
  }

  base::UniqueArray<uint8_t> GetSourcePositionTable() {
    return source_position_table_builder_.ToSourcePositionTableVector();
  }

  base::UniqueArray<uint8_t> GetTrappingInstructionsData() const {
    return base::UniqueCopyOf(base::Vector<const uint8_t>::cast(
        base::VectorOf(trapping_instructions_)));
  }

  uint32_t GetTotalFrameSlotCountForGC() const {
    return __ GetTotalFrameSlotCountForGC();
  }

  uint32_t OolSpillCount() const { return __ OolSpillCount(); }

  void unsupported(FullDecoder* decoder, LiftoffBailoutReason reason,
                   const char* detail) {
    DCHECK_NE(kNoReason, reason);
    if (did_bailout()) return;
    bailout_reason_ = reason;
    TRACE("unsupported: %s\n", detail);
    decoder->errorf(decoder->pc_offset(), "unsupported liftoff operation: %s",
                    detail);
    UnuseLabels(decoder);
    CheckBailoutAllowed(reason, detail, env_);
  }

  bool DidAssemblerBailout(FullDecoder* decoder) {
    if (decoder->failed() || !__ did_bailout()) return false;
    unsupported(decoder, __ bailout_reason(), __ bailout_detail());
    return true;
  }

  V8_INLINE bool CheckSupportedType(FullDecoder* decoder, ValueKind kind,
                                    const char* context) {
    if (V8_LIKELY(supported_types_.contains(kind))) return true;
    return MaybeBailoutForUnsupportedType(decoder, kind, context);
  }

  V8_NOINLINE bool MaybeBailoutForUnsupportedType(FullDecoder* decoder,
                                                  ValueKind kind,
                                                  const char* context) {
    DCHECK(!supported_types_.contains(kind));

    // Lazily update {supported_types_}; then check again.
    if (CpuFeatures::SupportsSimd128()) supported_types_.Add(kS128);
    if (supported_types_.contains(kind)) return true;

    LiftoffBailoutReason bailout_reason;
    switch (kind) {
      case kS128:
        bailout_reason = kSimd;
        break;
      default:
        UNREACHABLE();
    }
    std::array<char, 128> buffer;
    base::SNPrintF(buffer, "%s %s", name(kind), context);
    unsupported(decoder, bailout_reason, buffer.data());
    return false;
  }

  void UnuseLabels(FullDecoder* decoder) {
#ifdef DEBUG
    auto Unuse = [](Label* label) {
      label->Unuse();
      label->UnuseNear();
    };
    // Unuse all labels now, otherwise their destructor will fire a DCHECK error
    // if they where referenced before.
    uint32_t control_depth = decoder ? decoder->control_depth() : 0;
    for (uint32_t i = 0; i < control_depth; ++i) {
      Control* c = decoder->control_at(i);
      Unuse(c->label.get());
      if (c->else_state) Unuse(c->else_state->label.get());
      if (c->try_info != nullptr) Unuse(&c->try_info->catch_label);
    }
    for (auto& ool : out_of_line_code_) Unuse(&ool->label);
    for (auto& ool : out_of_line_code_without_safepoints_) Unuse(&ool->label);
    Unuse(&return_label_);
#endif
  }

  void StartFunction(FullDecoder* decoder) {
    if (v8_flags.trace_liftoff && !v8_flags.trace_wasm_decoder) {
      StdoutStream{} << "hint: add --trace-wasm-decoder to also see the wasm "
                        "instructions being decoded\n";
    }
    int num_locals = decoder->num_locals();
    __ set_num_locals(num_locals);
    for (int i = 0; i < num_locals; ++i) {
      ValueKind kind = decoder->local_type(i).kind();
      __ set_local_kind(i, kind);
    }
  }

  class ParameterProcessor {
   public:
    ParameterProcessor(LiftoffCompiler* compiler, uint32_t num_params)
        : compiler_(compiler), num_params_(num_params) {}

    void Process() {
      // First pass: collect parameter registers.
      while (NextParam()) {
        MaybeCollectRegister();
        if (needs_gp_pair_) {
          NextLocation();
          MaybeCollectRegister();
        }
      }
      // Second pass: allocate parameters.
      param_idx_ = 0;
      input_idx_ = kFirstInputIdx;
      while (NextParam()) {
        LiftoffRegister reg = LoadToReg(param_regs_);
        // The sandbox's function signature checks don't care to distinguish
        // i32 and i64 primitives. That's usually fine, but in a few cases
        // i32 parameters with non-zero upper halves can violate security-
        // relevant invariants, so we explicitly clear them here.
        // 'clear_i32_upper_half' is empty on LoongArch64, MIPS64 and riscv64,
        // because they will explicitly zero-extend their lower halves before
        // using them for memory accesses anyway.
        // In addition, the generic js-to-wasm wrapper does a sign-extension
        // of i32 parameters, so clearing the upper half is required for
        // correctness in this case.
#if V8_TARGET_ARCH_64_BIT
        if (kind_ == kI32 && location_.IsRegister()) {
          compiler_->asm_.clear_i32_upper_half(reg.gp());
        }
#endif
#if V8_ENABLE_SANDBOX
        // For sandbox hardening, treat tagged parameters as compressed values
        // and re-apply the pointer compression cage base on function entry.
        if (is_reference(kind_)) {
          compiler_->asm_.DecompressTagged(reg.gp(), reg.gp());
        }
#endif
        if (needs_gp_pair_) {
          NextLocation();
          LiftoffRegister reg2 = LoadToReg(param_regs_ | LiftoffRegList{reg});
          reg = LiftoffRegister::ForPair(reg.gp(), reg2.gp());
        }
        compiler_->asm_.PushRegister(kind_, reg);
      }
    }

   private:
    bool NextParam() {
      if (param_idx_ >= num_params_) {
        DCHECK_EQ(input_idx_, compiler_->descriptor_->InputCount());
        return false;
      }
      kind_ = compiler_->asm_.local_kind(param_idx_++);
      needs_gp_pair_ = needs_gp_reg_pair(kind_);
      reg_kind_ = needs_gp_pair_ ? kI32 : kind_;
      rc_ = reg_class_for(reg_kind_);
      NextLocation();
      return true;
    }

    void NextLocation() {
      location_ = compiler_->descriptor_->GetInputLocation(input_idx_++);
    }

    LiftoffRegister CurrentRegister() {
      DCHECK(!location_.IsAnyRegister());
      return LiftoffRegister::from_external_code(rc_, reg_kind_,
                                                 location_.AsRegister());
    }

    void MaybeCollectRegister() {
      if (!location_.IsRegister()) return;
      DCHECK(!param_regs_.has(CurrentRegister()));
      param_regs_.set(CurrentRegister());
    }

    LiftoffRegister LoadToReg(LiftoffRegList pinned) {
      if (location_.IsRegister()) {
        LiftoffRegister reg = CurrentRegister();
        DCHECK(compiler_->asm_.cache_state()->is_free(reg));
        // Unpin the register, to avoid depending on the set of allocatable
        // registers being larger than the set of parameter registers.
        param_regs_.clear(reg);
        return reg;
      }
      DCHECK(location_.IsCallerFrameSlot());
      LiftoffRegister reg = compiler_->asm_.GetUnusedRegister(rc_, pinned);
      compiler_->asm_.LoadCallerFrameSlot(reg, -location_.AsCallerFrameSlot(),
                                          reg_kind_);
      return reg;
    }

    // Input 0 is the code target, 1 is the instance data.
    static constexpr uint32_t kFirstInputIdx = 2;

    LiftoffCompiler* compiler_;
    const uint32_t num_params_;
    uint32_t param_idx_{0};
    uint32_t input_idx_{kFirstInputIdx};
    ValueKind kind_;
    bool needs_gp_pair_;
    ValueKind reg_kind_;
    RegClass rc_;
    LinkageLocation location_{LinkageLocation::ForAnyRegister()};
    LiftoffRegList param_regs_;
  };

  void StackCheck(FullDecoder* decoder, WasmCodePosition position) {
    CODE_COMMENT("stack check");
    if (!v8_flags.wasm_stack_checks) return;

    LiftoffRegList regs_to_save = __ cache_state()->used_registers;
    // The cached instance data and memory start will be reloaded separately.
    if (__ cache_state()->cached_instance_data != no_reg) {
      DCHECK(regs_to_save.has(__ cache_state()->cached_instance_data));
      regs_to_save.clear(__ cache_state()->cached_instance_data);
    }
    if (__ cache_state()->cached_mem_start != no_reg) {
      DCHECK(regs_to_save.has(__ cache_state()->cached_mem_start));
      regs_to_save.clear(__ cache_state()->cached_mem_start);
    }
    SpilledRegistersForInspection* spilled_regs = nullptr;

    OutOfLineSafepointInfo* safepoint_info =
        zone_->New<OutOfLineSafepointInfo>(zone_);
    __ cache_state()->GetTaggedSlotsForOOLCode(
        &safepoint_info->slots, &safepoint_info->spills,
        for_debugging_
            ? LiftoffAssembler::CacheState::SpillLocation::kStackSlots
            : LiftoffAssembler::CacheState::SpillLocation::kTopOfStack);
    if (V8_UNLIKELY(for_debugging_)) {
      // When debugging, we do not just push all registers to the stack, but we
      // spill them to their proper stack locations such that we can inspect
      // them.
      regs_to_save = {};
      spilled_regs = GetSpilledRegistersForInspection();
    }
    OutOfLineCode* ool = OutOfLineCode::StackCheck(
        zone_, &out_of_line_code_, position, regs_to_save,
        __ cache_state()->cached_instance_data,
        __ cache_state()->cached_mem_start, __ cache_state()->cached_mem_index,
        spilled_regs, safepoint_info,
        RegisterOOLDebugSideTableEntry(decoder,
                                       DebugSideTableBuilder::kAssumeSpilling));
    __ StackCheck(&ool->label);
    __ bind(&ool->continuation);
  }

  void TierupCheck(FullDecoder* decoder, WasmCodePosition position,
                   int budget_used) {
    if (for_debugging_ != kNotForDebugging) return;
    SCOPED_CODE_COMMENT("tierup check");
    budget_used += kTierUpCostForCheck;
    // We never want to blow the entire budget at once.
    const int max_budget_use = std::max(1, v8_flags.wasm_tiering_budget / 4);
    if (budget_used > max_budget_use) budget_used = max_budget_use;

    // We should always decrement the budget, and we don't expect integer
    // overflows in the budget calculation.
    DCHECK_LE(1, budget_used);

    SpilledRegistersForInspection* spilled_regs = nullptr;

    OutOfLineSafepointInfo* safepoint_info =
        zone_->New<OutOfLineSafepointInfo>(zone_);
    __ cache_state()->GetTaggedSlotsForOOLCode(
        &safepoint_info->slots, &safepoint_info->spills,
        LiftoffAssembler::CacheState::SpillLocation::kTopOfStack);

    LiftoffRegList regs_to_save = __ cache_state()->used_registers;
    // The cached instance data and memory start will be reloaded separately.
    if (__ cache_state()->cached_instance_data != no_reg) {
      DCHECK(regs_to_save.has(__ cache_state()->cached_instance_data));
      regs_to_save.clear(__ cache_state()->cached_instance_data);
    }
    if (__ cache_state()->cached_mem_start != no_reg) {
      DCHECK(regs_to_save.has(__ cache_state()->cached_mem_start));
      regs_to_save.clear(__ cache_state()->cached_mem_start);
    }

    OutOfLineCode* ool = OutOfLineCode::TierupCheck(
        zone_, &out_of_line_code_, position, regs_to_save,
        __ cache_state()->cached_instance_data,
        __ cache_state()->cached_mem_start, __ cache_state()->cached_mem_index,
        spilled_regs, safepoint_info,
        RegisterOOLDebugSideTableEntry(decoder,
                                       DebugSideTableBuilder::kAssumeSpilling));

    FREEZE_STATE(tierup_check);
    __ CheckTierUp(defined_function_index(env_->module, func_index_),
                   budget_used, &ool->label, tierup_check);

    __ bind(&ool->continuation);
  }

  bool SpillLocalsInitially(FullDecoder* decoder, uint32_t num_params) {
    int actual_locals = __ num_locals() - num_params;
    DCHECK_LE(0, actual_locals);
    constexpr int kNumCacheRegisters = kLiftoffAssemblerGpCacheRegs.Count();
    // If we have many locals, we put them on the stack initially. This avoids
    // having to spill them on merge points. Use of these initial values should
    // be rare anyway.
    if (actual_locals > kNumCacheRegisters / 2) return true;
    // If there are locals which are not i32, i64, f32, or f64, we also spill
    // all locals, because other types cannot be initialized to constants.
    for (uint32_t param_idx = num_params; param_idx < __ num_locals();
         ++param_idx) {
      ValueKind kind = __ local_kind(param_idx);
      if (kind != kI32 && kind != kI64 && kind != kF32 && kind != kF64) {
        return true;
      }
    }
    return false;
  }

  V8_NOINLINE V8_PRESERVE_MOST void TraceFunctionEntry(FullDecoder* decoder) {
    CODE_COMMENT("trace function entry");
    __ SpillAllRegisters();
    __ CallBuiltin(Builtin::kWasmTraceEnter);
    RecordCallSourcePosition(decoder->position(), IsStatement::kNo);
    DefineSafepoint();
  }

  bool dynamic_tiering() {
    return v8_flags.wasm_dynamic_tiering &&
           for_debugging_ == kNotForDebugging &&
           (v8_flags.wasm_tier_up_filter == -1 ||
            v8_flags.wasm_tier_up_filter == func_index_);
  }

  void StartFunctionBody(FullDecoder* decoder, Control* block) {
    for (uint32_t i = 0; i < __ num_locals(); ++i) {
      if (!CheckSupportedType(decoder, __ local_kind(i), "param")) return;
    }

    // Parameter 0 is the instance data.
    uint32_t num_params =
        static_cast<uint32_t>(decoder->sig_->parameter_count());

    __ CodeEntry();

#ifdef V8_ENABLE_SANDBOX_HARDWARE_SUPPORT
    // Wasm code should always execute in sandboxed mode.
    __ AssertInSandboxedExecutionMode();
#endif  // V8_ENABLE_SANDBOX_HARDWARE_SUPPORT

    if (v8_flags.wasm_inlining) {
      CODE_COMMENT("frame setup");
      int defined_func_index =
          func_index_ - env_->module->num_imported_functions;
      DCHECK_GE(defined_func_index, 0);
      __ CallFrameSetupStub(defined_func_index);
    } else {
      __ EnterFrame(StackFrame::WASM);
    }
    __ set_has_frame(true);
    pc_offset_stack_frame_construction_ = __ PrepareStackFrame();
    // {PrepareStackFrame} is the first platform-specific assembler method.
    // If this failed, we can bail out immediately, avoiding runtime overhead
    // and potential failures because of other unimplemented methods.
    // A platform implementing {PrepareStackFrame} must ensure that we can
    // finish compilation without errors even if we hit unimplemented
    // LiftoffAssembler methods.
    if (DidAssemblerBailout(decoder)) return;

    // Input 0 is the call target, the trusted instance data is at 1.
    [[maybe_unused]] constexpr int kInstanceDataParameterIndex = 1;
    // Check that {kWasmImplicitArgRegister} matches our call descriptor.
    DCHECK_EQ(kWasmImplicitArgRegister,
              Register::from_code(
                  descriptor_->GetInputLocation(kInstanceDataParameterIndex)
                      .AsRegister()));
    __ cache_state()->SetInstanceCacheRegister(kWasmImplicitArgRegister);

    if (num_params) {
      CODE_COMMENT("process parameters");
      ParameterProcessor processor(this, num_params);
      processor.Process();
    }
    int params_size = __ TopSpillOffset();

    // Initialize locals beyond parameters.
    if (num_params < __ num_locals()) CODE_COMMENT("init locals");
    if (SpillLocalsInitially(decoder, num_params)) {
      bool has_refs = false;
      for (uint32_t param_idx = num_params; param_idx < __ num_locals();
           ++param_idx) {
        ValueKind kind = __ local_kind(param_idx);
        has_refs |= is_reference(kind);
        __ PushStack(kind);
      }
      int spill_size = __ TopSpillOffset() - params_size;
      __ FillStackSlotsWithZero(params_size, spill_size);

      // Initialize all reference type locals with ref.null.
      if (has_refs) {
        LiftoffRegList pinned;
        Register null_ref_reg =
            pinned.set(__ GetUnusedRegister(kGpReg, pinned).gp());
        Register wasm_null_ref_reg =
            pinned.set(__ GetUnusedRegister(kGpReg, pinned).gp());
        LoadNullValue(null_ref_reg, kWasmExternRef);
        LoadNullValue(wasm_null_ref_reg, kWasmAnyRef);
        for (uint32_t local_index = num_params; local_index < __ num_locals();
             ++local_index) {
          ValueType type = decoder->local_types_[local_index];
          if (type.is_ref()) {
            __ Spill(__ cache_state()->stack_state[local_index].offset(),
                     type.use_wasm_null() ? LiftoffRegister(wasm_null_ref_reg)
                                          : LiftoffRegister(null_ref_reg),
                     type.kind());
          }
        }
      }
    } else {
      for (uint32_t param_idx = num_params; param_idx < __ num_locals();
           ++param_idx) {
        ValueKind kind = __ local_kind(param_idx);
        // Anything which is not i32, i64, f32, or f64 requires spilling.
        DCHECK(kind == kI32 || kind == kI64 || kind == kF32 || kind == kF64);
        __ PushConstant(kind, int32_t{0});
      }
    }

    DCHECK_EQ(__ num_locals(), __ cache_state()->stack_height());
    __ RecordTaggedLocalSlots();

    if (V8_UNLIKELY(debug_sidetable_builder_)) {
      debug_sidetable_builder_->SetNumLocals(__ num_locals());
    }

    if (V8_UNLIKELY(for_debugging_)) {
      __ ResetOSRTarget();
      if (V8_UNLIKELY(max_steps_)) {
        // Generate the single OOL code to jump to if {max_steps_} have been
        // executed.
        DCHECK_EQ(0, out_of_line_code_without_safepoints_.size());
        // This trap is never intercepted (e.g. by a debugger), so we do not
        // need safepoint information (which would be difficult to compute if
        // the OOL code is shared).
        OutOfLineCode::Trap(zone_, &out_of_line_code_without_safepoints_,
                            Builtin::kThrowWasmTrapUnreachable,
                            decoder->position(), nullptr, nullptr);

        // Subtract 16 steps for the function call itself (including the
        // function prologue), plus 1 for each local (including parameters). Do
        // this only *after* setting up the frame completely, even though we
        // already executed the work then.
        CheckMaxSteps(decoder, static_cast<int32_t>(16 + __ num_locals()));
      }
    } else {
      DCHECK(!max_steps_);
    }

    // If debug code is enabled, assert that the first parameter is a
    // WasmTrustedInstanceData.
    if (v8_flags.debug_code) {
      SCOPED_CODE_COMMENT("Check instance data parameter type");
      LiftoffRegList pinned;
      Register scratch = pinned.set(__ GetUnusedRegister(kGpReg, pinned)).gp();
      Register instance = pinned.set(LoadInstanceIntoRegister(pinned, scratch));
      // Load the map.
      __ LoadMap(scratch, instance);
      // Load the instance type.
      __ Load(LiftoffRegister{scratch}, scratch, no_reg,
              offsetof(Map, instance_type_) - kHeapObjectTag,
              LoadType::kI32Load16U);
      // If not WASM_TRUSTED_INSTANCE_DATA_TYPE -> error.
      Label ok;
      FreezeCacheState frozen{asm_};
      __ emit_i32_cond_jumpi(kEqual, &ok, scratch,
                             WASM_TRUSTED_INSTANCE_DATA_TYPE, frozen);
      __ AssertUnreachable(AbortReason::kUnexpectedInstanceType);
      __ bind(&ok);
    }

    // The function-prologue stack check is associated with position 0, which
    // is never a position of any instruction in the function.
    StackCheck(decoder, 0);

    if (V8_UNLIKELY(v8_flags.trace_wasm)) TraceFunctionEntry(decoder);

    if (EnableCompilationHintsInfrastructure() && !for_metadata_only_) {
      base::MutexGuard mutex(&decoder->module_->compilation_hints_mutex);
      decoder->module_->feedback_slots_to_wire_byte_offsets.emplace(
          func_index_, std::vector<uint32_t>());
    }
  }

  void GenerateOutOfLineCode(OutOfLineCode* ool) {
    CODE_COMMENT((std::string("OOL: ") + Builtins::name(ool->builtin)).c_str());
    __ bind(&ool->label);
    const bool is_stack_check =
        ool->builtin == Builtin::kWasmStackGuard ||
        ool->builtin == Builtin::kWasmGrowableStackGuard;
    const bool is_tierup = ool->builtin == Builtin::kWasmTriggerTierUp;
    const bool is_deopt_point =
        ool->builtin == Builtin::kWasmLiftoffDeoptFinish;

    if (is_deopt_point) {
      DCHECK_NOT_NULL(frame_description_);
#ifdef V8_ENABLE_CET_SHADOW_STACK
      frame_description_->adapt_shadow_stack_pc_offset =
          static_cast<uint32_t>(__ pc_offset());
      if (v8_flags.cet_compatible) {
        __ CallBuiltin(Builtin::kAdaptShadowStackForDeopt);
      }
#endif  // V8_ENABLE_CET_SHADOW_STACK
      frame_description_->pc_offset = static_cast<uint32_t>(__ pc_offset());
    }

    if (!ool->regs_to_save.is_empty()) {
      __ PushRegisters(ool->regs_to_save);
    }
    if (V8_UNLIKELY(ool->spilled_registers != nullptr)) {
      for (auto& entry : ool->spilled_registers->entries) {
        // We should not push and spill the same register.
        DCHECK(!ool->regs_to_save.has(entry.reg));
        __ Spill(entry.offset, entry.reg, entry.kind);
      }
    }

    if (ool->builtin == Builtin::kWasmGrowableStackGuard) {
      WasmGrowableStackGuardDescriptor descriptor;
      DCHECK_EQ(0, descriptor.GetStackParameterCount());
      DCHECK_EQ(3, descriptor.GetRegisterParameterCount());
      Register param_reg0 =
          WasmGrowableStackGuardDescriptor::GetRegisterParameter(0);
      Register param_reg1 =
          WasmGrowableStackGuardDescriptor::GetRegisterParameter(1);
      Register param_reg2 =
          WasmGrowableStackGuardDescriptor::GetRegisterParameter(2);
      __ LoadConstant(LiftoffRegister(param_reg0),
                      WasmValue::ForUintPtr((descriptor_->ParameterSlotCount() +
                                             descriptor_->ReturnSlotCount()) *
                                            kSystemPointerSize));
      __ LoadConstant(LiftoffRegister(param_reg1), WasmValue::ForUintPtr(0));
      __ LoadConstant(LiftoffRegister(param_reg2),
                      WasmValue::ForUintPtr(descriptor_->ParameterSlotCount() *
                                            kSystemPointerSize));
    } else if (ool->builtin == Builtin::kWasmStackGuard) {
      WasmStackGuardDescriptor descriptor;
      DCHECK_EQ(0, descriptor.GetStackParameterCount());
      DCHECK_EQ(1, descriptor.GetRegisterParameterCount());
      Register param_reg = WasmStackGuardDescriptor::GetRegisterParameter(0);
      __ LoadConstant(LiftoffRegister(param_reg), WasmValue::ForUintPtr(0));
    }

    Builtin builtin = ool->builtin;
    if (V8_UNLIKELY(for_debugging_)) {
      // In debug mode, we handle traps by calling the
      // kWasmTrapHandlerThrowTrap builtin instead of the specific
      // trap-throwing builtin. This allows the debugger to inspect all
      // registers at the trap site.
      std::optional<MessageTemplate> message =
          GetMessageTemplateForBuiltin(builtin);
      if (message) {
        builtin = Builtin::kWasmTrapHandlerThrowTrap;
        __ PrepareDebugTrap(*message);
      }
    }

    __ CallBuiltin(builtin);
    auto pc_offset_after_call = __ pc_offset_for_safepoint();
    if (ool->position != kNoSourcePosition) {
      RecordCallSourcePosition(ool->position, IsStatement::kYes,
                               pc_offset_after_call);
    }
    if (ool->safepoint_info) {
      SafepointTableBuilder::Safepoint safepoint =
          safepoint_table_builder_.DefineSafepoint(&asm_);
      for (int index : ool->safepoint_info->slots) {
        safepoint.DefineTaggedStackSlot(index);
      }

      // Debug traps use a builtin that saves all registers in a
      // WasmDebugBreakFrame. We must record which of these registers are tagged
      // so that the GC can scan them (similar to
      // `DefineSafepointWithCalleeSavedRegisters` in `EmitBreakpoint`, used for
      // the WasmDebugBreak builtin).
      if (builtin == Builtin::kWasmTrapHandlerThrowTrap) {
        for (Register reg : ool->safepoint_info->spills.GetGpList()) {
          safepoint.DefineTaggedRegister(reg.code());
        }
      }

      int total_frame_size = __ GetTotalFrameSize();
      // {total_frame_size} is the highest offset from the FP that is used to
      // store a value. The offset of the first spill slot should therefore be
      // {(total_frame_size / kSystemPointerSize) + 1}. However, spill slots
      // don't start at offset '0' but at offset '-1' (or
      // {-kSystemPointerSize}). Therefore we have to add another '+ 1' to the
      // index of the first spill slot.
      int index = (total_frame_size / kSystemPointerSize) + 2;

      __ RecordSpillsInSafepoint(safepoint, ool->regs_to_save,
                                 ool->safepoint_info->spills, index);
    } else {
      // Allocating the trap exception can trigger GC, and SafepointTable
      // resolves the greatest entry.pc <= pc, so reset to an empty entry after
      // any preceding non-empty safepoint (no-op on subsequent traps).
      DCHECK(ool->regs_to_save.is_empty());
      safepoint_table_builder_.DefineEmptySafepoint(&asm_);
    }

    DCHECK_EQ(!debug_sidetable_builder_, !ool->debug_sidetable_entry_builder);
    if (V8_UNLIKELY(ool->debug_sidetable_entry_builder)) {
      ool->debug_sidetable_entry_builder->set_pc_offset(pc_offset_after_call);
    }
    DCHECK_EQ(ool->continuation.is_bound(),
              is_stack_check || is_tierup || is_deopt_point);
    if (is_stack_check) {
      MaybeOSR();
    }
    if (!ool->regs_to_save.is_empty()) __ PopRegisters(ool->regs_to_save);
    if (is_stack_check || is_tierup || is_deopt_point) {
      if (V8_UNLIKELY(ool->spilled_registers != nullptr)) {
        DCHECK(for_debugging_);
        for (auto& entry : ool->spilled_registers->entries) {
          __ Fill(entry.reg, entry.offset, entry.kind);
        }
      }
      __ RestoreCachedRegisters(
          ool->cached_instance_data, ool->cached_instance_data != no_reg,
          ool->cached_mem_start, ool->cached_mem_start != no_reg,
          ool->cached_mem_index);
      __ emit_jump(&ool->continuation);
    } else {
      __ AssertUnreachable(AbortReason::kUnexpectedReturnFromWasmTrap);
    }
  }

  void FinishFunction(FullDecoder* decoder) {
    if (DidAssemblerBailout(decoder)) return;

    DCHECK_EQ(decoder->control_depth(), 0);
#ifdef DEBUG
    DCHECK_EQ(debug_loop_depth_, 0u);
#endif
    bool has_returns = !return_label_.is_unused();
    if (falls_through_to_implicit_return_ && has_returns) {
      uint32_t num_returns =
          static_cast<uint32_t>(decoder->sig_->return_count());
      __ MergeStackWith(return_label_state_, num_returns,
                        LiftoffAssembler::kForwardJump);
    }

    if (has_returns) {
      __ bind(&return_label_);
      __ cache_state()->Steal(return_label_state_);
      // `return_label_state_` was created with `kIgnoreLocals`, so locals are
      // no longer in `cache_state_` (and were not spilled across the branch).
      // Drop them so `ReturnImpl` (e.g. `TraceFunctionExit`) does not treat
      // them as part of `cache_state_` or include them in safepoints.
      __ DropLocals();
    }

    if (has_returns || falls_through_to_implicit_return_) {
      ReturnImpl(decoder);
    }

    __ AlignFrameSize();
#if DEBUG
    int frame_size = __ GetTotalFrameSize();
#endif
    for (OutOfLineCode* ool : out_of_line_code_) {
      // For correctness and security, it's not a big deal if we put an OOL
      // entry into the wrong list, but memory efficiency would suffer.
      DCHECK_NOT_NULL(ool->safepoint_info);
      GenerateOutOfLineCode(ool);
    }
    // Group all OOL blocks without safepoint information at the end, so that
    // their empty safepoint table entries can be deduplicated.
    for (OutOfLineCode* ool : out_of_line_code_without_safepoints_) {
      // For correctness and security, it's not a big deal if we put an OOL
      // entry into the wrong list, but memory efficiency would suffer.
      DCHECK_NULL(ool->safepoint_info);
      GenerateOutOfLineCode(ool);
    }
    DCHECK_EQ(frame_size, __ GetTotalFrameSize());
    __ PatchPrepareStackFrame(pc_offset_stack_frame_construction_,
                              &safepoint_table_builder_, v8_flags.wasm_inlining,
                              descriptor_->ParameterSlotCount(),
                              descriptor_->ReturnSlotCount());
    __ FinishCode();
    safepoint_table_builder_.Emit(&asm_, __ GetTotalFrameSlotCountForGC());
    // Emit the handler table.
    if (!handlers_.empty()) {
      handler_table_offset_ = HandlerTable::EmitReturnTableStart(&asm_);
      for (auto& handler : handlers_) {
        HandlerTable::EmitReturnEntry(&asm_, handler.pc_offset,
                                      handler.handler.get()->pos());
      }
    }
    __ MaybeEmitOutOfLineConstantPool();
    // The previous calls may have also generated a bailout.
    DidAssemblerBailout(decoder);
    DCHECK_EQ(num_exceptions_, 0);
    DCHECK_NULL(next_dead_breakpoint_ptr_);

    if (v8_flags.wasm_inlining && !encountered_call_instructions_.empty() &&
        !for_metadata_only_) {
      // Update the call targets stored in the WasmModule. Allocate and copy
      // the call targets before taking the (module-wide) mutex, to keep the
      // critical section short.
      base::UniqueArray<uint32_t> new_call_targets =
          base::UniqueCopyOf(encountered_call_instructions_);
      const uint32_t liftoff_frame_size = __ GetTotalFrameSize();
      const uint16_t liftoff_max_pushed_argument_slots =
          base::checked_cast<uint16_t>(__ max_pushed_argument_slots());
      // Only record frame/argument sizes for the debugging mode used by
      // CompileWithLiftoffAndGetDeoptInfo and GetLiftoffFrameSize; debug
      // compiles disable loop hints and can have different frame sizes.
      const ForDebugging expected_for_debugging =
          v8_flags.wasm_code_coverage ? kForDebugging : kNotForDebugging;
      TypeFeedbackStorage& type_feedback = env_->module->type_feedback;
      base::MutexGuard mutex_guard(&type_feedback.mutex);
      FunctionTypeFeedback& function_feedback =
          type_feedback.feedback_for_function[func_index_];
      if (for_debugging_ == expected_for_debugging) {
        if (deopt_location_kind_ != LocationKindForDeopt::kNone &&
            function_feedback.liftoff_frame_size !=
                FunctionTypeFeedback::kUninitializedLiftoffFrameSize) {
          DCHECK_EQ(liftoff_frame_size, function_feedback.liftoff_frame_size);
          DCHECK_EQ(liftoff_max_pushed_argument_slots,
                    function_feedback.liftoff_max_pushed_argument_slots);
        }
        function_feedback.liftoff_frame_size = liftoff_frame_size;
        function_feedback.liftoff_max_pushed_argument_slots =
            liftoff_max_pushed_argument_slots;
      }
      base::UniqueArray<uint32_t>& call_targets =
          function_feedback.call_targets;
      if (call_targets.empty()) {
        call_targets = std::move(new_call_targets);
      } else {
        DCHECK_EQ(call_targets, base::VectorOf(encountered_call_instructions_));
      }
    }

    if (frame_description_) {
      DCHECK_NE(frame_description_->pc_offset, 0u);
      frame_description_->total_frame_size = __ GetTotalFrameSize();
    }
  }

  void OnFirstError(FullDecoder* decoder) {
    if (!did_bailout()) bailout_reason_ = kDecodeError;
    UnuseLabels(decoder);
    asm_.AbortCompilation();
  }

  // Load the length of a string, which will be used as steps.
  V8_INLINE void FuzzerChargeStringLength(FullDecoder* decoder,
                                          LiftoffRegister input,
                                          LiftoffRegList pinned = {}) {
    if (V8_LIKELY(max_steps_ == nullptr)) return;
    LiftoffRegister length_reg =
        pinned.set(__ GetUnusedRegister(kGpReg, pinned));
    LoadObjectField(decoder, length_reg, input.gp(), no_reg,
                    offsetof(String, length_) - kHeapObjectTag, kI32,
                    false /* is_signed */, false /* trapping */);
    FuzzerChargeSteps(decoder, length_reg, kI32, pinned);
  }

  // Use steps in `steps_reg` with value kind `kind`.
  V8_INLINE void FuzzerChargeSteps(FullDecoder* decoder,
                                   LiftoffRegister steps_reg, ValueKind kind,
                                   LiftoffRegList pinned = {}) {
    if (V8_LIKELY(max_steps_ == nullptr)) return;
    pinned.set(steps_reg);

#if V8_TARGET_ARCH_64_BIT
    LiftoffAssembler::MaxStepsVariant steps_done{
        std::make_pair(steps_reg.gp(), kind)};
#else
    LiftoffAssembler::MaxStepsVariant steps_done{steps_reg};
#endif
    CheckMaxSteps(decoder, steps_done, pinned);
  }

  // Load steps from stack position `stack_idx`.
  V8_INLINE void FuzzerChargeSteps(FullDecoder* decoder, int stack_idx,
                                   LiftoffRegList pinned = {}) {
    if (V8_LIKELY(max_steps_ == nullptr)) return;
    LiftoffRegister reg = pinned.set(__ PeekToRegister(stack_idx, pinned));
    ValueKind kind = __ cache_state()->stack_state.end()[-1 - stack_idx].kind();
    FuzzerChargeSteps(decoder, reg, kind, pinned);
  }

  // This is the bottlenectk that all other functions above call in order to
  // perform the actual check.
  V8_NOINLINE void CheckMaxSteps(FullDecoder* decoder,
                                 LiftoffAssembler::MaxStepsVariant steps_done,
                                 LiftoffRegList pinned = {}) {
    DCHECK_NOT_NULL(max_steps_);
    SCOPED_CODE_COMMENT("check max steps");
    OutOfLineCode* ool = out_of_line_code_without_safepoints_.front();
    DCHECK_EQ(Builtin::kThrowWasmTrapUnreachable, ool->builtin);
#ifdef DEBUG
    if (const int32_t* steps_int = std::get_if<int32_t>(&steps_done)) {
      DCHECK_LE(1, *steps_int);
      DCHECK_GE(kMaxInt / 2, *steps_int);
    }
#endif  // DEBUG
    __ DecrementMaxSteps(max_steps_, steps_done, &ool->label, pinned);
  }

  V8_NOINLINE void EmitDebuggingInfo(FullDecoder* decoder, WasmOpcode opcode) {
    DCHECK(for_debugging_);

#if V8_TARGET_ARCH_X64
    // If OSR is triggered during a builtin call, it must be consumed by
    // {MaybeOSR} before the next instruction.
    __ AssertOSREmpty();
#endif

    if (V8_UNLIKELY(v8_flags.wasm_code_coverage && (opcode != kExprLoop))) {
      // Coverage instrumention for 'loop' instructions is emitted in Loop().
      EmitCoverageInstrumentationIfReachable(decoder, opcode);
    }

    // Snapshot the value types (from the decoder) here, for potentially
    // building a debug side table entry later. Arguments will have been popped
    // from the stack later (when we need them), and Liftoff does not keep
    // precise type information.
    stack_value_types_for_debugging_ = GetStackValueTypesForDebugging(decoder);

    if (V8_UNLIKELY(max_steps_ != nullptr)) {
      WasmOpcode full_opcode =
          WasmOpcodes::IsPrefixOpcode(opcode)
              ? decoder->read_prefixed_opcode<ValidationTag>(decoder->pc())
                    .first
              : opcode;
      CheckMaxSteps(decoder, GetOpcodeCost(full_opcode));
    }

    if (!WasmOpcodes::IsBreakable(opcode)) return;

    bool has_breakpoint = false;
    if (next_breakpoint_ptr_) {
      if (*next_breakpoint_ptr_ == 0) {
        // A single breakpoint at offset 0 indicates stepping.
        DCHECK_EQ(next_breakpoint_ptr_ + 1, next_breakpoint_end_);
        has_breakpoint = true;
      } else {
        while (next_breakpoint_ptr_ != next_breakpoint_end_ &&
               *next_breakpoint_ptr_ < decoder->position()) {
          // Skip unreachable breakpoints.
          ++next_breakpoint_ptr_;
        }
        if (next_breakpoint_ptr_ == next_breakpoint_end_) {
          next_breakpoint_ptr_ = next_breakpoint_end_ = nullptr;
        } else if (*next_breakpoint_ptr_ == decoder->position()) {
          has_breakpoint = true;
        }
      }
    }
    if (!did_function_entry_break_checks_) {
      did_function_entry_break_checks_ = true;
      CODE_COMMENT("check function entry break");
      Label do_break;
      Label no_break;
      Register flag = __ GetUnusedRegister(kGpReg, {}).gp();

      // Check the "hook on function call" flag. If set, trigger a break.
      LOAD_INSTANCE_FIELD(flag, HookOnFunctionCallAddress, kSystemPointerSize,
                          {});
      FREEZE_STATE(frozen);
      __ Load(LiftoffRegister{flag}, flag, no_reg, 0, LoadType::kI32Load8U, {});

      if (has_breakpoint) {
        // We will break anyway, but keep the entry check register usage for
        // consistency. No need for conditional jumps.
        EmitBreakpoint(decoder);
        has_breakpoint = false;
      } else {
        __ emit_cond_jump(kNotZero, &do_break, kI32, flag, no_reg, frozen);

        // Check if we should stop on "script entry".
        LOAD_INSTANCE_FIELD(flag, BreakOnEntry, kUInt8Size, {});
        __ emit_cond_jump(kZero, &no_break, kI32, flag, no_reg, frozen);

        __ bind(&do_break);
        EmitBreakpoint(decoder);
        __ bind(&no_break);
      }
    }

    bool has_dead_breakpoint = false;
    if (next_dead_breakpoint_ptr_) {
      DCHECK_LE(decoder->position(), *next_dead_breakpoint_ptr_);
      if (*next_dead_breakpoint_ptr_ == decoder->position()) {
        DCHECK(!has_breakpoint);
        has_dead_breakpoint = true;
        if (++next_dead_breakpoint_ptr_ == next_dead_breakpoint_end_) {
          next_dead_breakpoint_ptr_ = next_dead_breakpoint_end_ = nullptr;
        }
      }
    }

    if (has_breakpoint) {
      CODE_COMMENT("breakpoint");
      EmitBreakpoint(decoder);
    } else if (has_dead_breakpoint) {
      // A frame is paused at this position, but the breakpoint was removed.
      // Adding a dead breakpoint here ensures that the statement source
      // position and post-breakpoint return site still exist in the new code.
      CODE_COMMENT("dead breakpoint");
      Label cont;
      __ emit_jump(&cont);
      EmitBreakpoint(decoder);
      __ bind(&cont);
    }
  }

  void EmitCoverageInstrumentationIfReachable(FullDecoder* decoder,
                                              WasmOpcode opcode) {
    coverage_instrumentation_->EmitCoverageInstrumentationIfReachable(
        decoder, opcode,
        [this](Address counter_addr) { __ emit_inc_i32_at(counter_addr); });
  }

  void NextInstruction(FullDecoder* decoder, WasmOpcode opcode) {
    TraceCacheState(decoder);
    SLOW_DCHECK(__ ValidateCacheState());
    CODE_COMMENT(WasmOpcodes::OpcodeName(
        WasmOpcodes::IsPrefixOpcode(opcode)
            ? decoder->read_prefixed_opcode<ValidationTag>(decoder->pc()).first
            : opcode));

    if (!has_outstanding_op() && decoder->control_at(0)->reachable()) {
      // Decoder stack and liftoff stack have to be in sync if current code
      // path is reachable.
      DCHECK_EQ(decoder->stack_size() + __ num_locals() + num_exceptions_,
                __ cache_state()->stack_state.size());
    }

    // Add a single check, so that the fast path can be inlined while
    // {EmitDebuggingInfo} stays outlined.
    if (V8_UNLIKELY(for_debugging_)) {
      EmitDebuggingInfo(decoder, opcode);
    }
  }

  void EmitBreakpoint(FullDecoder* decoder) {
    DCHECK(for_debugging_);
    __ CallBuiltin(Builtin::kWasmDebugBreak);
    RecordCallSourcePosition(decoder->position());
    DefineSafepointWithCalleeSavedRegisters();
    RegisterDebugSideTableEntry(decoder,
                                DebugSideTableBuilder::kAllowRegisters);
    MaybeOSR();

    // Reload cached registers.
    Register instance_data = __ cache_state()->cached_instance_data;
    Register mem_start = __ cache_state()->cached_mem_start;
    __ RestoreCachedRegisters(instance_data, instance_data != no_reg, mem_start,
                              mem_start != no_reg,
                              __ cache_state()->cached_mem_index);
  }

  void PushControl(Control* block) {
    // The Liftoff stack includes implicit exception refs stored for catch
    // blocks, so that they can be rethrown.
    block->num_exceptions = num_exceptions_;
  }

  void Block(FullDecoder* decoder, Control* block) { PushControl(block); }

  void Loop(FullDecoder* decoder, Control* loop) {
    // Spill loop inputs first so any register shared between a loop argument
    // and a loop-read register local drops back to single ownership.
    __ SpillLoopArgs(loop->start_merge.arity);

    // Before entering a loop, spill non-loop-read locals to the stack so
    // back-edges merge cleanly without extra reloading, while keeping
    // loop-read register locals (function-wide union identified during upfront
    // validation) pinned in registers when no loop in the function contains
    // calls. See docs/wasm/liftoff.md.
    uint32_t keep_locals_mask =
        use_loop_hints_ ? hints_.loop_read_locals_mask() : 0;
    if (keep_locals_mask == 0) {
      __ SpillLocals();
    } else {
      // Reserve 60% of the GP cache register pool (at least 3 regs on 5-reg
      // ia32; 6 of 10 on x64, capping pinned GP locals at 4) and half of the
      // FP/SIMD pools for temporaries inside the loop body so pinning locals
      // avoids extra in-loop spills.
      constexpr int kMinFreeGpRegs = std::max<int>(
          3, static_cast<int>(kLiftoffAssemblerGpCacheRegs.Count()) * 3 / 5);
      constexpr int kMinFreeFpRegs = kLiftoffAssemblerFpCacheRegs.Count() / 2;
      constexpr int kMinFreeSimdRegs =
          kLiftoffAssemblerSimd128CacheRegs.Count() / 2;
      __ SpillLocalsForLoop(keep_locals_mask, kMinFreeGpRegs, kMinFreeFpRegs,
                            kMinFreeSimdRegs);
    }

    // Hoist memory 0 base pointer (and instance data if needed) before loops in
    // single-memory functions whose loops are call-free and access linear
    // memory, eliminating per-iteration `[instance + kMemory0StartOffset]`
    // reloads. `use_loop_hints_` is a function-wide profitability heuristic;
    // soundness against any unpredicted spill or `memory.grow` is always
    // preserved by `SpillAllRegisters` clearing cache registers and back-edge
    // `MergeStackWith(kBackwardJump)` reloading them. See docs/wasm/liftoff.md.
    if (use_loop_hints_ && hints_.has_mem_access_in_loop() &&
        env_->module->memories.size() == 1 &&
        __ cache_state()->cached_mem_index != 0) {
      DCHECK_EQ(no_reg, __ cache_state()->cached_mem_start);
      LiftoffRegList free_gp =
          kGpCacheRegList.MaskOut(__ cache_state()->used_registers);
      // Reserve enough free GP registers after hoisting for address/index
      // calculations inside the loop body (at least 3 on 5-reg ia32; 4 on
      // 10-reg x64, so hoisting can still take 1-2 regs from `kMinFreeGpRegs`).
      constexpr int kMinFreeGpAfterHoist = std::max<int>(
          3, static_cast<int>(kLiftoffAssemblerGpCacheRegs.Count()) / 2 - 1);
      int needed =
          1 + (__ cache_state()->cached_instance_data == no_reg ? 1 : 0);
      if (static_cast<int>(free_gp.GetNumRegsSet()) >=
          kMinFreeGpAfterHoist + needed) {
        GetMemoryStart_Slow(0, {});
      }
    }

    // Loop labels bind at the beginning of the block.
    __ bind(loop->label.get());

#ifdef DEBUG
    if (++debug_loop_depth_ == 1 && use_loop_hints_) {
      __ set_disallow_spill_all_registers(true);
    }
#endif

    // Save the current cache state for the merge when jumping to this loop.
    loop->label_state.Split(*__ cache_state());

    PushControl(loop);

    if (V8_UNLIKELY(v8_flags.wasm_code_coverage)) {
      EmitCoverageInstrumentationIfReachable(decoder, kExprLoop);
    }

    if (!dynamic_tiering()) {
      // When the budget-based tiering mechanism is enabled, use that to
      // check for interrupt requests; otherwise execute a stack check in the
      // loop header.
      StackCheck(decoder, decoder->position());
    }
  }

  void Try(FullDecoder* decoder, Control* block) {
    block->try_info = zone_->New<TryInfo>(zone_);
    PushControl(block);
  }

  void ClearPendingMessage() {
    CODE_COMMENT("clear pending message");
    Register the_hole = __ GetUnusedRegister(kGpReg, {}).gp();
    __ LoadFullPointer(the_hole, kRootRegister,
                       IsolateData::root_slot_offset(RootIndex::kTheHoleValue));
    __ StoreRootRelative(IsolateData::pending_message_offset(), the_hole);
  }

  // Load the property in {kReturnRegister0}.
  LiftoffRegister GetExceptionProperty(const VarState& exception,
                                       RootIndex root_index) {
    DCHECK(root_index == RootIndex::kwasm_exception_tag_symbol ||
           root_index == RootIndex::kwasm_exception_values_symbol);

    LiftoffRegList pinned;
    LiftoffRegister tag_symbol_reg =
        pinned.set(__ GetUnusedRegister(kGpReg, pinned));
    LoadExceptionSymbol(tag_symbol_reg.gp(), pinned, root_index);

    VarState tag_symbol{kRef, tag_symbol_reg, 0};

    CallBuiltin(Builtin::kWasmGetOwnProperty,
                MakeSig::Returns(kRef).Params(kRef, kRef),
                {exception, tag_symbol}, kNoSourcePosition);

    return LiftoffRegister(kReturnRegister0);
  }

  void CatchException(FullDecoder* decoder, const TagIndexImmediate& imm,
                      Control* block, base::Vector<Value> values) {
    DCHECK(block->is_try_catch());
    __ emit_jump(block->label.get());

    // This is the last use of this label. Reuse the field for the label of the
    // next catch block, and jump there if the tag does not match.
    __ bind(&block->try_info->catch_label);
    block->try_info->catch_label.Unuse();
    block->try_info->catch_label.UnuseNear();

    __ cache_state()->Split(block->try_info->catch_state);

    CODE_COMMENT("load caught exception tag");
    DCHECK_EQ(__ cache_state()->stack_state.back().kind(), kRef);
    LiftoffRegister caught_tag =
        GetExceptionProperty(__ cache_state()->stack_state.back(),
                             RootIndex::kwasm_exception_tag_symbol);
    LiftoffRegList pinned;
    pinned.set(caught_tag);

    CODE_COMMENT("load expected exception tag");
    Register imm_tag = pinned.set(__ GetUnusedRegister(kGpReg, pinned)).gp();
    LOAD_TAGGED_PTR_INSTANCE_FIELD(imm_tag, TagsTable, pinned);
    __ LoadTaggedPointer(
        imm_tag, imm_tag, no_reg,
        FixedArray::OffsetOfElementAt(imm.index) - kHeapObjectTag);

    CODE_COMMENT("compare tags");

    if (imm.tag->sig->parameter_count() == 1 &&
        imm.tag->sig->GetParam(0) == kWasmExternRef) {
      // Check for the special case where the tag is WebAssembly.JSTag and the
      // exception is not a WebAssembly.Exception. In this case the exception is
      // caught and pushed on the operand stack.
      // Only perform this check if the tag signature is the same as
      // the JSTag signature, i.e. a single externref, otherwise we know
      // statically that it cannot be the JSTag.
      LiftoffRegister undefined =
          pinned.set(__ GetUnusedRegister(kGpReg, pinned));
      __ LoadFullPointer(
          undefined.gp(), kRootRegister,
          IsolateData::root_slot_offset(RootIndex::kUndefinedValue));
      {
        LiftoffAssembler::CacheState initial_state(zone_);
        LiftoffAssembler::CacheState end_state(zone_);
        Label js_exception;
        Label done;
        Label uncaught;
        initial_state.Split(*__ cache_state());
        {
          FREEZE_STATE(state_merged_explicitly);
          // If the tag is undefined, this is not a wasm exception. Go to a
          // different block to process the JS exception. Otherwise compare it
          // with the expected tag.
          __ emit_cond_jump(kEqual, &js_exception, kRefNull, caught_tag.gp(),
                            undefined.gp(), state_merged_explicitly);
          __ emit_cond_jump(kNotEqual, &uncaught, kRefNull, imm_tag,
                            caught_tag.gp(), state_merged_explicitly);
        }
        // Case 1: A wasm exception with a matching tag.
        GetExceptionValues(decoder, __ cache_state()->stack_state.back(),
                           imm.tag);
        // GetExceptionValues modified the cache state. Remember the new state
        // to merge the end state of case 2 into it.
        end_state.Steal(*__ cache_state());
        __ emit_jump(&done);

        __ bind(&js_exception);
        __ cache_state()->Split(initial_state);
        {
          FREEZE_STATE(state_merged_explicitly);
          Register js_tag = undefined.gp();
#if V8_STATIC_ROOTS_BOOL
          __ LoadConstant(LiftoffRegister(js_tag),
                          WasmValue(static_cast<uint32_t>(
                              StaticReadOnlyRoot::kWasmJSExceptionTag)));
#else
          __ LoadFullPointer(
              js_tag, kRootRegister,
              IsolateData::root_slot_offset(RootIndex::kWasmJSExceptionTag));
#endif
          __ emit_cond_jump(kNotEqual, &uncaught, kRefNull, imm_tag, js_tag,
                            state_merged_explicitly);
        }
        // Case 2: A JS exception, and the expected tag is JSTag.
        // TODO(thibaudm): Can we avoid some state splitting/stealing by
        // reserving this register earlier and not modifying the state in this
        // block?
        LiftoffRegister exception = __ PeekToRegister(0, pinned);
        __ PushRegister(kRef, exception);
        // The exception is now on the stack twice: once as an implicit operand
        // for rethrow, and once as the "unpacked" value.
        __ MergeFullStackWith(end_state);
        __ emit_jump(&done);

        // Case 3: Either a wasm exception with a mismatching tag, or a JS
        // exception but the expected tag is not JSTag.
        __ bind(&uncaught);
        __ cache_state()->Steal(initial_state);
        __ MergeFullStackWith(block->try_info->catch_state);
        __ emit_jump(&block->try_info->catch_label);

        __ bind(&done);
        __ cache_state()->Steal(end_state);
      }
    } else {
      {
        FREEZE_STATE(frozen);
        Label caught;
        __ emit_cond_jump(kEqual, &caught, kRefNull, imm_tag, caught_tag.gp(),
                          frozen);
        // The tags don't match, merge the current state into the catch state
        // and jump to the next handler.
        __ MergeFullStackWith(block->try_info->catch_state);
        __ emit_jump(&block->try_info->catch_label);
        __ bind(&caught);
      }
      GetExceptionValues(decoder, __ cache_state()->stack_state.back(),
                         imm.tag);
    }
    ClearPendingMessage();
    if (!block->try_info->in_handler) {
      block->try_info->in_handler = true;
      num_exceptions_++;
    }
  }

  void Rethrow(FullDecoder* decoder, const VarState& exception,
               Builtin builtin = Builtin::kWasmRethrow) {
    CallBuiltin(builtin, MakeSig::Params(kRef), {exception},
                decoder->position());
  }

  void Delegate(FullDecoder* decoder, uint32_t depth, Control* block) {
    DCHECK_EQ(block, decoder->control_at(0));
    Control* target = decoder->control_at(depth);
    DCHECK(block->is_incomplete_try());
    __ bind(&block->try_info->catch_label);
    if (block->try_info->catch_reached) {
      __ cache_state()->Steal(block->try_info->catch_state);
      if (depth == decoder->control_depth() - 1) {
        // Delegate to the caller, do not emit a landing pad.
        Rethrow(decoder, __ cache_state()->stack_state.back());
        MaybeOSR();
      } else {
        DCHECK(target->is_incomplete_try());
        if (target->try_info->catch_reached) {
          __ MergeStackWith(target->try_info->catch_state, 1,
                            LiftoffAssembler::kForwardJump);
        } else {
          target->try_info->catch_state = __ MergeIntoNewState(
              __ num_locals(), 1, target->stack_depth + target->num_exceptions,
              LiftoffAssembler::kIncludeLocals);
          target->try_info->catch_reached = true;
        }
        __ emit_jump(&target->try_info->catch_label);
      }
    }
  }

  void Rethrow(FullDecoder* decoder, Control* try_block, RethrowKind kind) {
    int index = try_block->try_info->catch_state.stack_height() - 1;
    auto& exception = __ cache_state()->stack_state[index];
    Builtin builtin = kind == RethrowKind::kExplicit ? Builtin::kWasmThrowRef
                                                     : Builtin::kWasmRethrow;
    Rethrow(decoder, exception, builtin);
    int pc_offset = __ pc_offset_for_safepoint();
    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);
    MaybeOSR();
    EmitLandingPad(decoder, pc_offset);
  }

  void CatchAll(FullDecoder* decoder, Control* block) {
    DCHECK(block->is_try_catchall() || block->is_try_catch());
    DCHECK_EQ(decoder->control_at(0), block);
    __ bind(&block->try_info->catch_label);
    __ cache_state()->Split(block->try_info->catch_state);
    // Only clear the pending message for an explicit `catch_all`. An implicit
    // catch-all at the end of a `try`/`catch` immediately rethrows to continue
    // unwinding and must preserve the original pending message.
    if (block->is_try_catchall()) {
      ClearPendingMessage();
    }
    if (!block->try_info->in_handler) {
      block->try_info->in_handler = true;
      num_exceptions_++;
    }
  }

  void TryTable(FullDecoder* decoder, Control* block) {
    block->try_info = zone_->New<TryInfo>(zone_);
    PushControl(block);
  }

  void CatchCase(FullDecoder* decoder, Control* block,
                 const CatchCase& catch_case, base::Vector<Value> values) {
    DCHECK(block->is_try_table());

    // This is the last use of this label. Reuse the field for the label of the
    // next catch block, and jump there if the tag does not match.
    __ bind(&block->try_info->catch_label);
    block->try_info->catch_label.Unuse();
    block->try_info->catch_label.UnuseNear();
    __ cache_state()->Split(block->try_info->catch_state);

    if (catch_case.kind == kCatchAll || catch_case.kind == kCatchAllRef) {
      // The landing pad pushed the exception on the stack, so keep
      // it there for {kCatchAllRef}, and drop it for {kCatchAll}.
      if (catch_case.kind == kCatchAll) {
        __ DropValues(1);
      }
      ClearPendingMessage();
      BrOrRet(decoder, catch_case.br_imm.depth);
      return;
    }

    CODE_COMMENT("load caught exception tag");
    DCHECK_EQ(__ cache_state()->stack_state.back().kind(), kRef);
    LiftoffRegister caught_tag =
        GetExceptionProperty(__ cache_state()->stack_state.back(),
                             RootIndex::kwasm_exception_tag_symbol);
    LiftoffRegList pinned;
    pinned.set(caught_tag);

    CODE_COMMENT("load expected exception tag");
    Register imm_tag = pinned.set(__ GetUnusedRegister(kGpReg, pinned)).gp();
    LOAD_TAGGED_PTR_INSTANCE_FIELD(imm_tag, TagsTable, pinned);
    __ LoadTaggedPointer(
        imm_tag, imm_tag, no_reg,
        FixedArray::OffsetOfElementAt(catch_case.maybe_tag.tag_imm.index) -
            kHeapObjectTag);

    VarState exn = __ cache_state()->stack_state.back();

    CODE_COMMENT("compare tags");
    if (catch_case.maybe_tag.tag_imm.tag->sig->parameter_count() == 1 &&
        catch_case.maybe_tag.tag_imm.tag->sig->GetParam(0) == kWasmExternRef) {
      // Check for the special case where the tag is WebAssembly.JSTag and the
      // exception is not a WebAssembly.Exception. In this case the exception is
      // caught and pushed on the operand stack.
      // Only perform this check if the tag signature is the same as
      // the JSTag signature, i.e. a single externref, otherwise we know
      // statically that it cannot be the JSTag.
      LiftoffRegister undefined =
          pinned.set(__ GetUnusedRegister(kGpReg, pinned));
      __ LoadFullPointer(
          undefined.gp(), kRootRegister,
          IsolateData::root_slot_offset(RootIndex::kUndefinedValue));
      {
        LiftoffAssembler::CacheState initial_state(zone_);
        LiftoffAssembler::CacheState end_state(zone_);
        Label js_exception;
        Label done;
        Label uncaught;
        initial_state.Split(*__ cache_state());
        {
          FREEZE_STATE(state_merged_explicitly);
          // If the tag is undefined, this is not a wasm exception. Go to a
          // different block to process the JS exception. Otherwise compare it
          // with the expected tag.
          __ emit_cond_jump(kEqual, &js_exception, kRefNull, caught_tag.gp(),
                            undefined.gp(), state_merged_explicitly);
          __ emit_cond_jump(kNotEqual, &uncaught, kRefNull, imm_tag,
                            caught_tag.gp(), state_merged_explicitly);
        }
        // Case 1: A wasm exception with a matching tag.
        CODE_COMMENT("unpack exception");
        GetExceptionValues(decoder, __ cache_state()->stack_state.back(),
                           catch_case.maybe_tag.tag_imm.tag);
        // GetExceptionValues modified the cache state. Remember the new state
        // to merge the end state of case 2 into it.
        end_state.Steal(*__ cache_state());
        __ emit_jump(&done);

        __ bind(&js_exception);
        __ cache_state()->Split(initial_state);
        {
          FREEZE_STATE(state_merged_explicitly);
          Register js_tag = undefined.gp();
#if V8_STATIC_ROOTS_BOOL
          __ LoadConstant(LiftoffRegister(js_tag),
                          WasmValue(static_cast<uint32_t>(
                              StaticReadOnlyRoot::kWasmJSExceptionTag)));
#else
          __ LoadFullPointer(
              js_tag, kRootRegister,
              IsolateData::root_slot_offset(RootIndex::kWasmJSExceptionTag));
#endif
          __ emit_cond_jump(kNotEqual, &uncaught, kRefNull, imm_tag, js_tag,
                            state_merged_explicitly);
        }
        // Case 2: A JS exception, and the expected tag is JSTag.
        // TODO(thibaudm): Can we avoid some state splitting/stealing by
        // reserving this register earlier and not modifying the state in this
        // block?
        CODE_COMMENT("JS exception caught by JSTag");
        LiftoffRegister exception = __ PeekToRegister(0, pinned);
        __ PushRegister(kRefNull, exception);
        // The exception is now on the stack twice: once as an implicit operand
        // for rethrow, and once as the "unpacked" value.
        __ MergeFullStackWith(end_state);
        __ emit_jump(&done);

        // Case 3: Either a wasm exception with a mismatching tag, or a JS
        // exception but the expected tag is not JSTag.
        __ bind(&uncaught);
        __ cache_state()->Steal(initial_state);
        __ MergeFullStackWith(block->try_info->catch_state);
        __ emit_jump(&block->try_info->catch_label);

        __ bind(&done);
        __ cache_state()->Steal(end_state);
      }
    } else {
      {
        FREEZE_STATE(frozen);
        Label caught;
        __ emit_cond_jump(kEqual, &caught, kRefNull, imm_tag, caught_tag.gp(),
                          frozen);
        // The tags don't match, merge the current state into the catch state
        // and jump to the next handler.
        __ MergeFullStackWith(block->try_info->catch_state);
        __ emit_jump(&block->try_info->catch_label);
        __ bind(&caught);
      }

      CODE_COMMENT("unpack exception");
      pinned = {};
      GetExceptionValues(decoder, __ cache_state()->stack_state.back(),
                         catch_case.maybe_tag.tag_imm.tag);
    }

    if (catch_case.kind == kCatchRef) {
      // Append the exception on the operand stack.
      DCHECK(exn.is_stack());
      auto rc = reg_class_for(kRefNull);
      LiftoffRegister reg = __ GetUnusedRegister(rc, pinned);
      __ Fill(reg, exn.offset(), kRefNull);
      __ PushRegister(kRefNull, reg);
    }
    ClearPendingMessage();
    // There is an extra copy of the exception at this point, below the unpacked
    // values (if any). It will be dropped in the branch below.
    BrOrRet(decoder, catch_case.br_imm.depth);
    bool is_last = &catch_case == &block->catch_cases.back();
    if (is_last && !decoder->HasCatchAll(block)) {
      __ bind(&block->try_info->catch_label);
      __ cache_state()->Steal(block->try_info->catch_state);
      // Unmatched exception: rethrow without clearing the pending message or
      // firing a new throw event.
      ThrowRef(decoder, Builtin::kWasmRethrow);
    }
  }

  void ThrowRef(FullDecoder* decoder, Value*) {
    // Like Rethrow, but pops the exception from the stack.
    ThrowRef(decoder, Builtin::kWasmThrowRef);
  }

  void ThrowRef(FullDecoder* decoder, Builtin builtin) {
    VarState exn = __ PopVarState();
    CallBuiltin(builtin, MakeSig::Params(kRef), {exn}, decoder->position());
    int pc_offset = __ pc_offset_for_safepoint();
    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);
    MaybeOSR();
    EmitLandingPad(decoder, pc_offset);
  }

  // LINT.IfChange
  void ContNew(FullDecoder* decoder, const ContIndexImmediate& imm,
               const Value& func_ref, Value* result) {
    // Use UNIMPLEMENTED under --liftoff-only to avoid spurious fuzzer reports.
    // Otherwise, bail out to Turboshaft.
    if (v8_flags.liftoff_only) {
      UNIMPLEMENTED();
    } else {
      unsupported(decoder, kWasmfx,
                  "unimplemented Liftoff instruction: cont.new");
    }
  }
  // LINT.ThenChange(/test/mjsunit/wasm/compilation-hints/hints-and-deopts.js)

  void ContBind(FullDecoder* decoder, const ContIndexImmediate& orig_imm,
                Value input_cont, const Value args[],
                const ContIndexImmediate& new_imm, Value* result) {
    // Use UNIMPLEMENTED under --liftoff-only to avoid spurious fuzzer reports.
    // Otherwise, bail out to Turboshaft.
    if (v8_flags.liftoff_only) {
      UNIMPLEMENTED();
    } else {
      unsupported(decoder, kWasmfx,
                  "unimplemented Liftoff instruction: cont.bind");
    }
  }

  void Resume(FullDecoder* decoder, const ContIndexImmediate& imm,
              base::Vector<HandlerCase> handlers, const Value& cont_ref,
              const Value args[], const Value returns[]) {
    // Use UNIMPLEMENTED under --liftoff-only to avoid spurious fuzzer reports.
    // Otherwise, bail out to Turboshaft.
    if (v8_flags.liftoff_only) {
      UNIMPLEMENTED();
    } else {
      unsupported(decoder, kWasmfx,
                  "unimplemented Liftoff instruction: resume");
    }
  }

  void ResumeHandler(FullDecoder* decoder, const HandlerCase& handler,
                     size_t handler_index, Value* cont, Value* tag_params) {
    // "Resume" bails out before this can be reached.
    UNREACHABLE();
  }

  void ResumeThrow(FullDecoder* decoder,
                   const wasm::ContIndexImmediate& cont_imm,
                   const TagIndexImmediate& exc_imm,
                   base::Vector<wasm::HandlerCase> handlers, const Value& cont,
                   const Value args[], const Value returns[]) {
    // Use UNIMPLEMENTED under --liftoff-only to avoid spurious fuzzer reports.
    // Otherwise, bail out to Turboshaft.
    if (v8_flags.liftoff_only) {
      UNIMPLEMENTED();
    } else {
      unsupported(decoder, kWasmfx,
                  "unimplemented Liftoff instruction: resume_throw");
    }
  }

  void ResumeThrowRef(FullDecoder* decoder,
                      const wasm::ContIndexImmediate& cont_imm,
                      base::Vector<wasm::HandlerCase> handlers,
                      const Value& cont, const Value& exn,
                      const Value returns[]) {
    // Use UNIMPLEMENTED under --liftoff-only to avoid spurious fuzzer reports.
    // Otherwise, bail out to Turboshaft.
    if (v8_flags.liftoff_only) {
      UNIMPLEMENTED();
    } else {
      unsupported(decoder, kWasmfx,
                  "unimplemented Liftoff instruction: resume_throw_ref");
    }
  }

  void Switch(FullDecoder* decoder, const TagIndexImmediate& tag_imm,
              const ContIndexImmediate& con_imm, const Value& cont_ref,
              const Value args[], Value returns[]) {
    // Use UNIMPLEMENTED under --liftoff-only to avoid spurious fuzzer reports.
    // Otherwise, bail out to Turboshaft.
    if (v8_flags.liftoff_only) {
      UNIMPLEMENTED();
    } else {
      unsupported(decoder, kWasmfx,
                  "unimplemented Liftoff instruction: switch");
    }
  }

  void BeginEffectHandlers(FullDecoder* decoder) { UNREACHABLE(); }

  void EndEffectHandlers(FullDecoder* decoder) { UNREACHABLE(); }

  void Suspend(FullDecoder* decoder, const TagIndexImmediate& imm,
               const Value args[], const Value returns[]) {
    // Use UNIMPLEMENTED under --liftoff-only to avoid spurious fuzzer reports.
    // Otherwise, bail out to Turboshaft.
    if (v8_flags.liftoff_only) {
      UNIMPLEMENTED();
    } else {
      unsupported(decoder, kWasmfx,
                  "unimplemented Liftoff instruction: suspend");
    }
  }

  // Before emitting the conditional branch, {will_freeze} will be initialized
  // to prevent cache state changes in conditionally executed code.
  void JumpIfFalse(FullDecoder* decoder, Label* false_dst,
                   std::optional<FreezeCacheState>& will_freeze) {
    DCHECK(!will_freeze.has_value());
    Condition cond =
        test_and_reset_outstanding_op(kExprI32Eqz) ? kNotZero : kZero;

    if (!has_outstanding_op()) {
      // Unary comparison.
      Register value = __ PopToRegister().gp();
      will_freeze.emplace(asm_);
      __ emit_cond_jump(cond, false_dst, kI32, value, no_reg, *will_freeze);
      return;
    }

    // Binary comparison of i32 values.
    cond = Negate(GetCompareCondition(outstanding_op_));
    outstanding_op_ = kNoOutstandingOp;
    VarState rhs_slot = __ cache_state()->stack_state.back();
    if (rhs_slot.is_const()) {
      // Compare to a constant.
      int32_t rhs_imm = rhs_slot.i32_const();
      __ cache_state()->stack_state.pop_back();
      Register lhs = __ PopToRegister().gp();
      will_freeze.emplace(asm_);
      __ emit_i32_cond_jumpi(cond, false_dst, lhs, rhs_imm, *will_freeze);
      return;
    }

    Register rhs = __ PopToRegister().gp();
    VarState lhs_slot = __ cache_state()->stack_state.back();
    if (lhs_slot.is_const()) {
      // Compare a constant to an arbitrary value.
      int32_t lhs_imm = lhs_slot.i32_const();
      __ cache_state()->stack_state.pop_back();
      // Flip the condition, because {lhs} and {rhs} are swapped.
      will_freeze.emplace(asm_);
      __ emit_i32_cond_jumpi(Flip(cond), false_dst, rhs, lhs_imm, *will_freeze);
      return;
    }

    // Compare two arbitrary values.
    Register lhs = __ PopToRegister(LiftoffRegList{rhs}).gp();
    will_freeze.emplace(asm_);
    __ emit_cond_jump(cond, false_dst, kI32, lhs, rhs, *will_freeze);
  }

  void If(FullDecoder* decoder, const Value& cond, Control* if_block) {
    DCHECK_EQ(if_block, decoder->control_at(0));
    DCHECK(if_block->is_if());

    // Allocate the else state.
    if_block->else_state = zone_->New<ElseState>(zone_);

    // Test the condition on the value stack, jump to else if zero.
    std::optional<FreezeCacheState> frozen;
    JumpIfFalse(decoder, if_block->else_state->label.get(), frozen);
    frozen.reset();

    // Store the state (after popping the value) for executing the else branch.
    if_block->else_state->state.Split(*__ cache_state());

    PushControl(if_block);
  }

  void FallThruTo(FullDecoder* decoder, Control* c) {
    DCHECK_IMPLIES(c->is_try_catchall(), !c->end_merge.reached);
    if (c->end_merge.reached) {
      __ MergeStackWith(c->label_state, c->br_merge()->arity,
                        LiftoffAssembler::kForwardJump);
    } else {
      c->label_state = __ MergeIntoNewState(__ num_locals(), c->end_merge.arity,
                                            c->stack_depth + c->num_exceptions,
                                            LiftoffAssembler::kIncludeLocals);
    }
    __ emit_jump(c->label.get());
    TraceCacheState(decoder);
  }

  void FinishOneArmedIf(FullDecoder* decoder, Control* c) {
    DCHECK(c->is_onearmed_if());
    if (c->end_merge.reached) {
      // Someone already merged to the end of the if. Merge both arms into that.
      if (c->reachable()) {
        // Merge the if state into the end state.
        __ MergeFullStackWith(c->label_state);
        __ emit_jump(c->label.get());
      }
      // Merge the else state into the end state. Set this state as the current
      // state first so helper functions know which registers are in use.
      __ bind(c->else_state->label.get());
      __ cache_state()->Steal(c->else_state->state);
      __ MergeFullStackWith(c->label_state);
      __ cache_state()->Steal(c->label_state);
    } else if (c->reachable()) {
      // No merge yet at the end of the if, but we need to create a merge for
      // the both arms of this if. Thus init the merge point from the current
      // state, then merge the else state into that.
      DCHECK_EQ(c->start_merge.arity, c->end_merge.arity);
      c->label_state = __ MergeIntoNewState(
          __ num_locals(), c->start_merge.arity,
          c->stack_depth + c->num_exceptions, LiftoffAssembler::kIncludeLocals);
      __ emit_jump(c->label.get());
      // Merge the else state into the end state. Set this state as the current
      // state first so helper functions know which registers are in use.
      __ bind(c->else_state->label.get());
      __ cache_state()->Steal(c->else_state->state);
      __ MergeFullStackWith(c->label_state);
      __ cache_state()->Steal(c->label_state);
    } else {
      // No merge needed, just continue with the else state.
      __ bind(c->else_state->label.get());
      __ cache_state()->Steal(c->else_state->state);
    }
  }

  void FinishTry(FullDecoder* decoder, Control* c) {
    DCHECK(c->is_try_catch() || c->is_try_catchall() || c->is_try_table());
    if (!c->end_merge.reached) {
      if (c->try_info->catch_reached && !c->is_try_table()) {
        // Drop the implicit exception ref.
        __ DropExceptionValueAtOffset(__ num_locals() + c->stack_depth +
                                      c->num_exceptions);
      }
      // Else we did not enter the catch state, continue with the current state.
    } else {
      if (c->reachable()) {
        __ MergeStackWith(c->label_state, c->br_merge()->arity,
                          LiftoffAssembler::kForwardJump);
      }
      __ cache_state()->Steal(c->label_state);
    }
    if (c->try_info->catch_reached && !c->is_try_table()) {
      num_exceptions_--;
    }
  }

  void PopControl(FullDecoder* decoder, Control* c) {
    if (c->is_loop()) {
#ifdef DEBUG
      DCHECK_GT(debug_loop_depth_, 0u);
      if (--debug_loop_depth_ == 0) {
        __ set_disallow_spill_all_registers(false);
      }
#endif
      return;  // A loop just falls through.
    }
    if (c->is_onearmed_if()) {
      // Special handling for one-armed ifs.
      FinishOneArmedIf(decoder, c);
    } else if (c->is_try_catch() || c->is_try_catchall() || c->is_try_table()) {
      FinishTry(decoder, c);
    } else if (c->end_merge.reached) {
      // There is a merge already. Merge our state into that, then continue with
      // that state.
      if (c->reachable()) {
        __ MergeFullStackWith(c->label_state);
      }
      __ cache_state()->Steal(c->label_state);
    } else {
      // No merge, just continue with our current state.
    }

    if (!c->label.get()->is_bound()) __ bind(c->label.get());
  }

  // Call a C function (with default C calling conventions). Returns the
  // register holding the result if any.
  LiftoffRegister GenerateCCall(ValueKind return_kind,
                                const std::initializer_list<VarState> args,
                                ExternalReference ext_ref) {
    SCOPED_CODE_COMMENT(
        std::string{"Call extref: "} +
        ExternalReferenceTable::NameOfIsolateIndependentAddress(
            ext_ref.address(), IsolateGroup::current()->external_ref_table()));
    __ SpillAllRegisters();
    __ CallC(args, ext_ref);
    if (needs_gp_reg_pair(return_kind)) {
      return LiftoffRegister::ForPair(kReturnRegister0, kReturnRegister1);
    }
    return LiftoffRegister{kReturnRegister0};
  }

  void GenerateCCallWithStackBuffer(const LiftoffRegister* result_regs,
                                    ValueKind return_kind,
                                    ValueKind out_argument_kind,
                                    const std::initializer_list<VarState> args,
                                    ExternalReference ext_ref) {
    SCOPED_CODE_COMMENT(
        std::string{"Call extref: "} +
        ExternalReferenceTable::NameOfIsolateIndependentAddress(
            ext_ref.address(), IsolateGroup::current()->external_ref_table()));

    // Before making a call, spill all cache registers. Stack-buffer C calls
    // back rare architecture/CPU-feature/FP16 fallbacks intentionally not
    // mirrored in `FunctionBodyHints`.
    LiftoffAssembler::AllowSpillAllRegistersScope allow_spill(asm_);
    __ SpillAllRegisters();

    // Store arguments on our stack, then align the stack for calling to C.
    int param_bytes = 0;
    for (const VarState& arg : args) {
      param_bytes += value_kind_size(arg.kind());
    }
    int out_arg_bytes =
        out_argument_kind == kVoid ? 0 : value_kind_size(out_argument_kind);
    int stack_bytes = std::max(param_bytes, out_arg_bytes);
    __ CallCWithStackBuffer(args, result_regs, return_kind, out_argument_kind,
                            stack_bytes, ext_ref);
  }

  template <typename EmitFn, typename... Args>
  void CallEmitFn(EmitFn fn, Args... args)
    requires(!std::is_member_function_pointer_v<EmitFn>)
  {
    fn(args...);
  }

  template <typename EmitFn, typename... Args>
  void CallEmitFn(EmitFn fn, Args... args)
    requires std::is_member_function_pointer_v<EmitFn>
  {
    (asm_.*fn)(ConvertAssemblerArg(args)...);
  }

  // Wrap a {LiftoffRegister} with implicit conversions to {Register} and
  // {DoubleRegister}.
  struct AssemblerRegisterConverter {
    LiftoffRegister reg;
    operator LiftoffRegister() { return reg; }
    operator Register() { return reg.gp(); }
    operator DoubleRegister() { return reg.fp(); }
  };

  // Convert {LiftoffRegister} to {AssemblerRegisterConverter}, other types stay
  // unchanged.
  template <typename T>
  std::conditional_t<std::is_same_v<LiftoffRegister, T>,
                     AssemblerRegisterConverter, T>
  ConvertAssemblerArg(T t) {
    return {t};
  }

  template <typename EmitFn, typename ArgType>
  struct EmitFnWithFirstArg {
    EmitFn fn;
    ArgType first_arg;
  };

  template <typename EmitFn, typename ArgType>
  EmitFnWithFirstArg<EmitFn, ArgType> BindFirst(EmitFn fn, ArgType arg) {
    return {fn, arg};
  }

  template <typename EmitFn, typename T, typename... Args>
  void CallEmitFn(EmitFnWithFirstArg<EmitFn, T> bound_fn, Args... args) {
    CallEmitFn(bound_fn.fn, bound_fn.first_arg, ConvertAssemblerArg(args)...);
  }

  template <ValueKind src_kind, ValueKind result_kind,
            ValueKind result_lane_kind = kVoid, class EmitFn>
  void EmitUnOp(EmitFn fn) {
    constexpr RegClass src_rc = reg_class_for(src_kind);
    constexpr RegClass result_rc = reg_class_for(result_kind);
    LiftoffRegister src = __ PopToRegister();
    LiftoffRegister dst = src_rc == result_rc
                              ? __ GetUnusedRegister(result_rc, {src}, {})
                              : __ GetUnusedRegister(result_rc, {});
    CallEmitFn(fn, dst, src);
    __ PushRegister(result_kind, dst);
  }

  template <ValueKind kind>
  void EmitFloatUnOpWithCFallback(
      bool (LiftoffAssembler::*emit_fn)(DoubleRegister, DoubleRegister),
      ExternalReference (*fallback_fn)()) {
    auto emit_with_c_fallback = [this, emit_fn, fallback_fn](
                                    LiftoffRegister dst, LiftoffRegister src) {
      if ((asm_.*emit_fn)(dst.fp(), src.fp())) return;
      ExternalReference ext_ref = fallback_fn();
      GenerateCCallWithStackBuffer(&dst, kVoid, kind, {VarState{kind, src, 0}},
                                   ext_ref);
    };
    EmitUnOp<kind, kind>(emit_with_c_fallback);
  }

  enum TypeConversionTrapping : bool { kCanTrap = true, kNoTrap = false };
  template <ValueKind dst_kind, ValueKind src_kind,
            TypeConversionTrapping can_trap,
            ExternalReference (*fallback_fn)() = nullptr>
  void EmitTypeConversion(FullDecoder* decoder, WasmOpcode opcode) {
    static constexpr RegClass src_rc = reg_class_for(src_kind);
    static constexpr RegClass dst_rc = reg_class_for(dst_kind);
    LiftoffRegister src = __ PopToRegister();
    LiftoffRegister dst = src_rc == dst_rc
                              ? __ GetUnusedRegister(dst_rc, {src}, {})
                              : __ GetUnusedRegister(dst_rc, {});
    std::optional<OolTrapLabel> trap;
    if (can_trap) {
      trap.emplace(AddOutOfLineTrap(
          decoder, Builtin::kThrowWasmTrapFloatUnrepresentable));
    }
    bool emitted = __ emit_type_conversion(opcode, dst, src,
                                           can_trap ? trap->label() : nullptr);
    if (!emitted) {
      if constexpr (fallback_fn == nullptr) {
        UNREACHABLE();
      }
      ExternalReference ext_ref = fallback_fn();
      if (can_trap) {
        // TODO(clemensb): Resetting the OolTrapLabel here and then capturing a
        // new one later is problematic as it will result in showing the state
        // of the stack *after* the operation instead of before.
        trap.reset();
        // External references for potentially trapping conversions return int.
        LiftoffRegister ret_reg =
            __ GetUnusedRegister(kGpReg, LiftoffRegList{dst});
        LiftoffRegister dst_regs[] = {ret_reg, dst};
        GenerateCCallWithStackBuffer(dst_regs, kI32, dst_kind,
                                     {VarState{src_kind, src, 0}}, ext_ref);
        trap.emplace(AddOutOfLineTrap(
            decoder, Builtin::kThrowWasmTrapFloatUnrepresentable));
        __ emit_cond_jump(kEqual, trap->label(), kI32, ret_reg.gp(), no_reg,
                          trap->frozen());
      } else {
        GenerateCCallWithStackBuffer(&dst, kVoid, dst_kind,
                                     {VarState{src_kind, src, 0}}, ext_ref);
      }
    }
    trap.reset();
    __ PushRegister(dst_kind, dst);
  }

  void EmitIsNull(WasmOpcode opcode, ValueType type) {
    LiftoffRegList pinned;
    LiftoffRegister ref = pinned.set(__ PopToRegister());
    LiftoffRegister null = __ GetUnusedRegister(kGpReg, pinned);
    LoadNullValueForCompare(null.gp(), pinned, type);
    // Prefer to overwrite one of the input registers with the result
    // of the comparison.
    LiftoffRegister dst = __ GetUnusedRegister(kGpReg, {ref, null}, {});
#if defined(V8_COMPRESS_POINTERS)
    // As the value in the {null} register is only the tagged pointer part,
    // we may only compare 32 bits, not the full pointer size.
    __ emit_i32_set_cond(opcode == kExprRefIsNull ? kEqual : kNotEqual,
                         dst.gp(), ref.gp(), null.gp());
#else
    __ emit_ptrsize_set_cond(opcode == kExprRefIsNull ? kEqual : kNotEqual,
                             dst.gp(), ref, null);
#endif
    __ PushRegister(kI32, dst);
  }

  void UnOp(FullDecoder* decoder, WasmOpcode opcode, const Value& value,
            Value* result) {
#define CASE_I32_UNOP(opcode, fn) \
  case kExpr##opcode:             \
    return EmitUnOp<kI32, kI32>(&LiftoffAssembler::emit_##fn);
#define CASE_I64_UNOP(opcode, fn) \
  case kExpr##opcode:             \
    return EmitUnOp<kI64, kI64>(&LiftoffAssembler::emit_##fn);
#define CASE_FLOAT_UNOP(opcode, kind, fn) \
  case kExpr##opcode:                     \
    return EmitUnOp<k##kind, k##kind>(&LiftoffAssembler::emit_##fn);
#define CASE_FLOAT_UNOP_WITH_CFALLBACK(opcode, kind, fn)                     \
  case kExpr##opcode:                                                        \
    return EmitFloatUnOpWithCFallback<k##kind>(&LiftoffAssembler::emit_##fn, \
                                               &ExternalReference::wasm_##fn);
#define CASE_TYPE_CONVERSION(opcode, dst_kind, src_kind, ext_ref, can_trap) \
  case kExpr##opcode:                                                       \
    return EmitTypeConversion<k##dst_kind, k##src_kind, can_trap, ext_ref>( \
        decoder, kExpr##opcode);
    switch (opcode) {
      CASE_I32_UNOP(I32Clz, i32_clz)
      CASE_I32_UNOP(I32Ctz, i32_ctz)
      CASE_FLOAT_UNOP(F32Abs, F32, f32_abs)
      CASE_FLOAT_UNOP(F32Neg, F32, f32_neg)
      CASE_FLOAT_UNOP_WITH_CFALLBACK(F32Ceil, F32, f32_ceil)
      CASE_FLOAT_UNOP_WITH_CFALLBACK(F32Floor, F32, f32_floor)
      CASE_FLOAT_UNOP_WITH_CFALLBACK(F32Trunc, F32, f32_trunc)
      CASE_FLOAT_UNOP_WITH_CFALLBACK(F32NearestInt, F32, f32_nearest_int)
      CASE_FLOAT_UNOP(F32Sqrt, F32, f32_sqrt)
      CASE_FLOAT_UNOP(F64Abs, F64, f64_abs)
      CASE_FLOAT_UNOP(F64Neg, F64, f64_neg)
      CASE_FLOAT_UNOP_WITH_CFALLBACK(F64Ceil, F64, f64_ceil)
      CASE_FLOAT_UNOP_WITH_CFALLBACK(F64Floor, F64, f64_floor)
      CASE_FLOAT_UNOP_WITH_CFALLBACK(F64Trunc, F64, f64_trunc)
      CASE_FLOAT_UNOP_WITH_CFALLBACK(F64NearestInt, F64, f64_nearest_int)
      CASE_FLOAT_UNOP(F64Sqrt, F64, f64_sqrt)
      CASE_TYPE_CONVERSION(I32ConvertI64, I32, I64, nullptr, kNoTrap)
      CASE_TYPE_CONVERSION(I32SConvertF32, I32, F32, nullptr, kCanTrap)
      CASE_TYPE_CONVERSION(I32UConvertF32, I32, F32, nullptr, kCanTrap)
      CASE_TYPE_CONVERSION(I32SConvertF64, I32, F64, nullptr, kCanTrap)
      CASE_TYPE_CONVERSION(I32UConvertF64, I32, F64, nullptr, kCanTrap)
      CASE_TYPE_CONVERSION(I32ReinterpretF32, I32, F32, nullptr, kNoTrap)
      CASE_TYPE_CONVERSION(I64SConvertI32, I64, I32, nullptr, kNoTrap)
      CASE_TYPE_CONVERSION(I64UConvertI32, I64, I32, nullptr, kNoTrap)
      CASE_TYPE_CONVERSION(I64SConvertF32, I64, F32,
                           &ExternalReference::wasm_float32_to_int64, kCanTrap)
      CASE_TYPE_CONVERSION(I64UConvertF32, I64, F32,
                           &ExternalReference::wasm_float32_to_uint64, kCanTrap)
      CASE_TYPE_CONVERSION(I64SConvertF64, I64, F64,
                           &ExternalReference::wasm_float64_to_int64, kCanTrap)
      CASE_TYPE_CONVERSION(I64UConvertF64, I64, F64,
                           &ExternalReference::wasm_float64_to_uint64, kCanTrap)
      CASE_TYPE_CONVERSION(I64ReinterpretF64, I64, F64, nullptr, kNoTrap)
      CASE_TYPE_CONVERSION(F32SConvertI32, F32, I32, nullptr, kNoTrap)
      CASE_TYPE_CONVERSION(F32UConvertI32, F32, I32, nullptr, kNoTrap)
      CASE_TYPE_CONVERSION(F32SConvertI64, F32, I64,
                           &ExternalReference::wasm_int64_to_float32, kNoTrap)
      CASE_TYPE_CONVERSION(F32UConvertI64, F32, I64,
                           &ExternalReference::wasm_uint64_to_float32, kNoTrap)
      CASE_TYPE_CONVERSION(F32ConvertF64, F32, F64, nullptr, kNoTrap)
      CASE_TYPE_CONVERSION(F32ReinterpretI32, F32, I32, nullptr, kNoTrap)
      CASE_TYPE_CONVERSION(F64SConvertI32, F64, I32, nullptr, kNoTrap)
      CASE_TYPE_CONVERSION(F64UConvertI32, F64, I32, nullptr, kNoTrap)
      CASE_TYPE_CONVERSION(F64SConvertI64, F64, I64,
                           &ExternalReference::wasm_int64_to_float64, kNoTrap)
      CASE_TYPE_CONVERSION(F64UConvertI64, F64, I64,
                           &ExternalReference::wasm_uint64_to_float64, kNoTrap)
      CASE_TYPE_CONVERSION(F64ConvertF32, F64, F32, nullptr, kNoTrap)
      CASE_TYPE_CONVERSION(F64ReinterpretI64, F64, I64, nullptr, kNoTrap)
      CASE_I32_UNOP(I32SExtendI8, i32_signextend_i8)
      CASE_I32_UNOP(I32SExtendI16, i32_signextend_i16)
      CASE_I64_UNOP(I64SExtendI8, i64_signextend_i8)
      CASE_I64_UNOP(I64SExtendI16, i64_signextend_i16)
      CASE_I64_UNOP(I64SExtendI32, i64_signextend_i32)
      CASE_I64_UNOP(I64Clz, i64_clz)
      CASE_I64_UNOP(I64Ctz, i64_ctz)
      CASE_TYPE_CONVERSION(I32SConvertSatF32, I32, F32, nullptr, kNoTrap)
      CASE_TYPE_CONVERSION(I32UConvertSatF32, I32, F32, nullptr, kNoTrap)
      CASE_TYPE_CONVERSION(I32SConvertSatF64, I32, F64, nullptr, kNoTrap)
      CASE_TYPE_CONVERSION(I32UConvertSatF64, I32, F64, nullptr, kNoTrap)
      CASE_TYPE_CONVERSION(I64SConvertSatF32, I64, F32,
                           &ExternalReference::wasm_float32_to_int64_sat,
                           kNoTrap)
      CASE_TYPE_CONVERSION(I64UConvertSatF32, I64, F32,
                           &ExternalReference::wasm_float32_to_uint64_sat,
                           kNoTrap)
      CASE_TYPE_CONVERSION(I64SConvertSatF64, I64, F64,
                           &ExternalReference::wasm_float64_to_int64_sat,
                           kNoTrap)
      CASE_TYPE_CONVERSION(I64UConvertSatF64, I64, F64,
                           &ExternalReference::wasm_float64_to_uint64_sat,
                           kNoTrap)
      case kExprI32Eqz:
        DCHECK(decoder->lookahead(0, kExprI32Eqz));
        if ((decoder->lookahead(1, kExprBrIf) ||
             decoder->lookahead(1, kExprIf)) &&
            !for_debugging_) {
          DCHECK(!has_outstanding_op());
          outstanding_op_ = kExprI32Eqz;
          break;
        }
        return EmitUnOp<kI32, kI32>(&LiftoffAssembler::emit_i32_eqz);
      case kExprI64Eqz:
        return EmitUnOp<kI64, kI32>(&LiftoffAssembler::emit_i64_eqz);
      case kExprI32Popcnt:
        return EmitUnOp<kI32, kI32>(
            [this](LiftoffRegister dst, LiftoffRegister src) {
              if (__ emit_i32_popcnt(dst.gp(), src.gp())) return;
              LiftoffAssembler::AllowSpillAllRegistersScope allow_spill(asm_);
              LiftoffRegister result =
                  GenerateCCall(kI32, {VarState{kI32, src, 0}},
                                ExternalReference::wasm_word32_popcnt());
              if (result != dst) __ Move(dst.gp(), result.gp(), kI32);
            });
      case kExprI64Popcnt:
        return EmitUnOp<kI64, kI64>(
            [this](LiftoffRegister dst, LiftoffRegister src) {
              if (__ emit_i64_popcnt(dst, src)) return;
              LiftoffAssembler::AllowSpillAllRegistersScope allow_spill(asm_);
              // The c function returns i32. We will zero-extend later.
              LiftoffRegister result =
                  GenerateCCall(kI32, {VarState{kI64, src, 0}},
                                ExternalReference::wasm_word64_popcnt());
              // Now zero-extend the result to i64.
              __ emit_type_conversion(kExprI64UConvertI32, dst, result,
                                      nullptr);
            });
      case kExprRefIsNull:
      // We abuse ref.as_non_null, which isn't otherwise used in this switch, as
      // a sentinel for the negation of ref.is_null.
      case kExprRefAsNonNull:
        return EmitIsNull(opcode, value.type);
      case kExprAnyConvertExtern: {
        VarState input_state = __ cache_state()->stack_state.back();
        const SharedFlag is_shared = value.type.is_shared();
        CallBuiltin(is_shared ? Builtin::kWasmAnyConvertExternShared
                              : Builtin::kWasmAnyConvertExtern,
                    MakeSig::Returns(kRefNull).Params(kRefNull), {input_state},
                    decoder->position());
        __ DropValues(1);
        RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);
        __ PushRegister(kRef, LiftoffRegister(kReturnRegister0));
        return;
      }
      case kExprExternConvertAny: {
        VarState input_state = __ cache_state()->stack_state.back();
        CallBuiltin(Builtin::kWasmExternConvertAny,
                    MakeSig::Returns(kRefNull).Params(kRefNull), {input_state},
                    decoder->position());
        __ DropValues(1);
        __ PushRegister(kRef, LiftoffRegister(kReturnRegister0));
        return;
      }
      default:
        UNREACHABLE();
    }
#undef CASE_I32_UNOP
#undef CASE_I64_UNOP
#undef CASE_FLOAT_UNOP
#undef CASE_FLOAT_UNOP_WITH_CFALLBACK
#undef CASE_TYPE_CONVERSION
  }

  template <ValueKind src_kind, ValueKind result_kind, typename EmitFn,
            typename EmitFnImm>
  void EmitBinOpImm(EmitFn fn, EmitFnImm fnImm) {
    static constexpr RegClass src_rc = reg_class_for(src_kind);
    static constexpr RegClass result_rc = reg_class_for(result_kind);

    VarState rhs_slot = __ cache_state()->stack_state.back();
    // Check if the RHS is an immediate.
    if (rhs_slot.is_const()) {
      __ cache_state()->stack_state.pop_back();
      int32_t imm = rhs_slot.i32_const();

      LiftoffRegister lhs = __ PopToRegister();
      // Either reuse {lhs} for {dst}, or choose a register (pair) which does
      // not overlap, for easier code generation.
      LiftoffRegList pinned{lhs};
      LiftoffRegister dst = src_rc == result_rc
                                ? __ GetUnusedRegister(result_rc, {lhs}, pinned)
                                : __ GetUnusedRegister(result_rc, pinned);

      CallEmitFn(fnImm, dst, lhs, imm);
      __ PushRegister(result_kind, dst);
    } else {
      // The RHS was not an immediate.
      EmitBinOp<src_kind, result_kind>(fn);
    }
  }

  template <ValueKind src_kind, ValueKind result_kind,
            bool swap_lhs_rhs = false, ValueKind result_lane_kind = kVoid,
            typename EmitFn>
  void EmitBinOp(EmitFn fn) {
    static constexpr RegClass src_rc = reg_class_for(src_kind);
    static constexpr RegClass result_rc = reg_class_for(result_kind);
    LiftoffRegister rhs = __ PopToRegister();
    LiftoffRegister lhs = __ PopToRegister(LiftoffRegList{rhs});
    LiftoffRegister dst = src_rc == result_rc
                              ? __ GetUnusedRegister(result_rc, {lhs, rhs}, {})
                              : __ GetUnusedRegister(result_rc, {});

    if (swap_lhs_rhs) std::swap(lhs, rhs);

    CallEmitFn(fn, dst, lhs, rhs);
    __ PushRegister(result_kind, dst);
  }

  // We do not use EmitBinOp for Swizzle because in the no-avx case, we have the
  // additional constraint that dst does not alias the mask.
  void EmitI8x16Swizzle(bool relaxed) {
    static constexpr RegClass result_rc = reg_class_for(kS128);
    LiftoffRegister mask = __ PopToRegister();
    LiftoffRegister src = __ PopToRegister(LiftoffRegList{mask});
#if defined(V8_TARGET_ARCH_IA32) || defined(V8_TARGET_ARCH_X64)
    LiftoffRegister dst =
        CpuFeatures::IsSupported(AVX)
            ? __ GetUnusedRegister(result_rc, {src, mask}, {})
        : src == mask
            ? __ GetUnusedRegister(result_rc, LiftoffRegList{mask})
            : __ GetUnusedRegister(result_rc, {src}, LiftoffRegList{mask});
#else
    LiftoffRegister dst = __ GetUnusedRegister(result_rc, {src, mask}, {});
#endif
    if (relaxed) {
      __ emit_i8x16_relaxed_swizzle(dst, src, mask);
    } else {
      __ emit_i8x16_swizzle(dst, src, mask);
    }
    __ PushRegister(kS128, dst);
  }

  void EmitDivOrRem64CCall(
      LiftoffRegister dst, LiftoffRegister lhs, LiftoffRegister rhs,
      ExternalReference ext_ref, FullDecoder* decoder, Builtin builtin_by_zero,
      Builtin builtin_unrepresentable = Builtin::kNoBuiltinId) {
    LiftoffRegister ret = __ GetUnusedRegister(kGpReg, LiftoffRegList{dst});
    LiftoffRegister result_regs[] = {ret, dst};
    GenerateCCallWithStackBuffer(result_regs, kI32, kI64,
                                 {{kI64, lhs, 0}, {kI64, rhs, 0}}, ext_ref);

    // After the C call, all registers are spilled. Create the traps now.
    // The snapshot will correctly reflect that all references are on the stack.
    // TODO(clemensb): The operands of the div/rem operation are not visible in
    // the debugger, as they were already popped from the value stack.
    OolTrapLabel trap_by_zero = AddOutOfLineTrap(decoder, builtin_by_zero);

    __ emit_i32_cond_jumpi(kEqual, trap_by_zero.label(), ret.gp(), 0,
                           trap_by_zero.frozen());
    if (builtin_unrepresentable != Builtin::kNoBuiltinId) {
      OolTrapLabel trap_unrepresentable =
          AddOutOfLineTrap(decoder, builtin_unrepresentable);
      __ emit_i32_cond_jumpi(kEqual, trap_unrepresentable.label(), ret.gp(), -1,
                             trap_unrepresentable.frozen());
    }
  }

  template <WasmOpcode opcode>
  void EmitI32CmpOp(FullDecoder* decoder) {
    DCHECK(decoder->lookahead(0, opcode));
    if ((decoder->lookahead(1, kExprBrIf) || decoder->lookahead(1, kExprIf)) &&
        !for_debugging_) {
      DCHECK(!has_outstanding_op());
      outstanding_op_ = opcode;
      return;
    }
    return EmitBinOp<kI32, kI32>(BindFirst(&LiftoffAssembler::emit_i32_set_cond,
                                           GetCompareCondition(opcode)));
  }

  template <ValueKind kind, ExternalReference(ExtRefFn)()>
  void EmitBitRotationCCall() {
    EmitBinOp<kind, kind>([this](LiftoffRegister dst, LiftoffRegister input,
                                 LiftoffRegister shift) {
      // The shift is always passed as 32-bit value.
      if (needs_gp_reg_pair(kind)) shift = shift.low();
      LiftoffRegister result =
          GenerateCCall(kind, {{kind, input, 0}, {kI32, shift, 0}}, ExtRefFn());
      if (dst != result) __ Move(dst, result, kind);
    });
  }

  template <typename EmitFn, typename EmitFnImm>
  void EmitI64Shift(EmitFn fn, EmitFnImm fnImm) {
    return EmitBinOpImm<kI64, kI64>(
        [this, fn](LiftoffRegister dst, LiftoffRegister src,
                   LiftoffRegister amount) {
          CallEmitFn(fn, dst, src,
                     amount.is_gp_pair() ? amount.low_gp() : amount.gp());
        },
        fnImm);
  }

  void BinOp(FullDecoder* decoder, WasmOpcode opcode, const Value& lhs,
             const Value& rhs, Value* result) {
    switch (opcode) {
      case kExprI32Add:
        return EmitBinOpImm<kI32, kI32>(&LiftoffAssembler::emit_i32_add,
                                        &LiftoffAssembler::emit_i32_addi);
      case kExprI32Sub:
        return EmitBinOpImm<kI32, kI32>(&LiftoffAssembler::emit_i32_sub,
                                        &LiftoffAssembler::emit_i32_subi);
      case kExprI32Mul:
        return EmitBinOp<kI32, kI32>(&LiftoffAssembler::emit_i32_mul);
      case kExprI32And:
        return EmitBinOpImm<kI32, kI32>(&LiftoffAssembler::emit_i32_and,
                                        &LiftoffAssembler::emit_i32_andi);
      case kExprI32Ior:
        return EmitBinOpImm<kI32, kI32>(&LiftoffAssembler::emit_i32_or,
                                        &LiftoffAssembler::emit_i32_ori);
      case kExprI32Xor:
        return EmitBinOpImm<kI32, kI32>(&LiftoffAssembler::emit_i32_xor,
                                        &LiftoffAssembler::emit_i32_xori);
      case kExprI32Eq:
        return EmitI32CmpOp<kExprI32Eq>(decoder);
      case kExprI32Ne:
        return EmitI32CmpOp<kExprI32Ne>(decoder);
      case kExprI32LtS:
        return EmitI32CmpOp<kExprI32LtS>(decoder);
      case kExprI32LtU:
        return EmitI32CmpOp<kExprI32LtU>(decoder);
      case kExprI32GtS:
        return EmitI32CmpOp<kExprI32GtS>(decoder);
      case kExprI32GtU:
        return EmitI32CmpOp<kExprI32GtU>(decoder);
      case kExprI32LeS:
        return EmitI32CmpOp<kExprI32LeS>(decoder);
      case kExprI32LeU:
        return EmitI32CmpOp<kExprI32LeU>(decoder);
      case kExprI32GeS:
        return EmitI32CmpOp<kExprI32GeS>(decoder);
      case kExprI32GeU:
        return EmitI32CmpOp<kExprI32GeU>(decoder);
      case kExprI64Add:
        return EmitBinOpImm<kI64, kI64>(&LiftoffAssembler::emit_i64_add,
                                        &LiftoffAssembler::emit_i64_addi);
      case kExprI64Sub:
        return EmitBinOp<kI64, kI64>(&LiftoffAssembler::emit_i64_sub);
      case kExprI64Mul:
        return EmitBinOp<kI64, kI64>(&LiftoffAssembler::emit_i64_mul);
      case kExprI64And:
        return EmitBinOpImm<kI64, kI64>(&LiftoffAssembler::emit_i64_and,
                                        &LiftoffAssembler::emit_i64_andi);
      case kExprI64Ior:
        return EmitBinOpImm<kI64, kI64>(&LiftoffAssembler::emit_i64_or,
                                        &LiftoffAssembler::emit_i64_ori);
      case kExprI64Xor:
        return EmitBinOpImm<kI64, kI64>(&LiftoffAssembler::emit_i64_xor,
                                        &LiftoffAssembler::emit_i64_xori);
      case kExprI64Eq:
        return EmitBinOp<kI64, kI32>(
            BindFirst(&LiftoffAssembler::emit_i64_set_cond, kEqual));
      case kExprI64Ne:
        return EmitBinOp<kI64, kI32>(
            BindFirst(&LiftoffAssembler::emit_i64_set_cond, kNotEqual));
      case kExprI64LtS:
        return EmitBinOp<kI64, kI32>(
            BindFirst(&LiftoffAssembler::emit_i64_set_cond, kLessThan));
      case kExprI64LtU:
        return EmitBinOp<kI64, kI32>(
            BindFirst(&LiftoffAssembler::emit_i64_set_cond, kUnsignedLessThan));
      case kExprI64GtS:
        return EmitBinOp<kI64, kI32>(
            BindFirst(&LiftoffAssembler::emit_i64_set_cond, kGreaterThan));
      case kExprI64GtU:
        return EmitBinOp<kI64, kI32>(BindFirst(
            &LiftoffAssembler::emit_i64_set_cond, kUnsignedGreaterThan));
      case kExprI64LeS:
        return EmitBinOp<kI64, kI32>(
            BindFirst(&LiftoffAssembler::emit_i64_set_cond, kLessThanEqual));
      case kExprI64LeU:
        return EmitBinOp<kI64, kI32>(BindFirst(
            &LiftoffAssembler::emit_i64_set_cond, kUnsignedLessThanEqual));
      case kExprI64GeS:
        return EmitBinOp<kI64, kI32>(
            BindFirst(&LiftoffAssembler::emit_i64_set_cond, kGreaterThanEqual));
      case kExprI64GeU:
        return EmitBinOp<kI64, kI32>(BindFirst(
            &LiftoffAssembler::emit_i64_set_cond, kUnsignedGreaterThanEqual));
      case kExprF32Eq:
        return EmitBinOp<kF32, kI32>(
            BindFirst(&LiftoffAssembler::emit_f32_set_cond, kEqual));
      case kExprF32Ne:
        return EmitBinOp<kF32, kI32>(
            BindFirst(&LiftoffAssembler::emit_f32_set_cond, kNotEqual));
      case kExprF32Lt:
        return EmitBinOp<kF32, kI32>(
            BindFirst(&LiftoffAssembler::emit_f32_set_cond, kUnsignedLessThan));
      case kExprF32Gt:
        return EmitBinOp<kF32, kI32>(BindFirst(
            &LiftoffAssembler::emit_f32_set_cond, kUnsignedGreaterThan));
      case kExprF32Le:
        return EmitBinOp<kF32, kI32>(BindFirst(
            &LiftoffAssembler::emit_f32_set_cond, kUnsignedLessThanEqual));
      case kExprF32Ge:
        return EmitBinOp<kF32, kI32>(BindFirst(
            &LiftoffAssembler::emit_f32_set_cond, kUnsignedGreaterThanEqual));
      case kExprF64Eq:
        return EmitBinOp<kF64, kI32>(
            BindFirst(&LiftoffAssembler::emit_f64_set_cond, kEqual));
      case kExprF64Ne:
        return EmitBinOp<kF64, kI32>(
            BindFirst(&LiftoffAssembler::emit_f64_set_cond, kNotEqual));
      case kExprF64Lt:
        return EmitBinOp<kF64, kI32>(
            BindFirst(&LiftoffAssembler::emit_f64_set_cond, kUnsignedLessThan));
      case kExprF64Gt:
        return EmitBinOp<kF64, kI32>(BindFirst(
            &LiftoffAssembler::emit_f64_set_cond, kUnsignedGreaterThan));
      case kExprF64Le:
        return EmitBinOp<kF64, kI32>(BindFirst(
            &LiftoffAssembler::emit_f64_set_cond, kUnsignedLessThanEqual));
      case kExprF64Ge:
        return EmitBinOp<kF64, kI32>(BindFirst(
            &LiftoffAssembler::emit_f64_set_cond, kUnsignedGreaterThanEqual));
      case kExprI32Shl:
        return EmitBinOpImm<kI32, kI32>(&LiftoffAssembler::emit_i32_shl,
                                        &LiftoffAssembler::emit_i32_shli);
      case kExprI32ShrS:
        return EmitBinOpImm<kI32, kI32>(&LiftoffAssembler::emit_i32_sar,
                                        &LiftoffAssembler::emit_i32_sari);
      case kExprI32ShrU:
        return EmitBinOpImm<kI32, kI32>(&LiftoffAssembler::emit_i32_shr,
                                        &LiftoffAssembler::emit_i32_shri);
      case kExprI32Rol:
        return EmitBitRotationCCall<kI32, ExternalReference::wasm_word32_rol>();
      case kExprI32Ror:
        return EmitBitRotationCCall<kI32, ExternalReference::wasm_word32_ror>();
      case kExprI64Shl:
        return EmitI64Shift(&LiftoffAssembler::emit_i64_shl,
                            &LiftoffAssembler::emit_i64_shli);
      case kExprI64ShrS:
        return EmitI64Shift(&LiftoffAssembler::emit_i64_sar,
                            &LiftoffAssembler::emit_i64_sari);
      case kExprI64ShrU:
        return EmitI64Shift(&LiftoffAssembler::emit_i64_shr,
                            &LiftoffAssembler::emit_i64_shri);
      case kExprI64Rol:
#if V8_TARGET_ARCH_X64 || V8_TARGET_ARCH_ARM64 || V8_TARGET_ARCH_LOONG64 || \
    V8_TARGET_ARCH_MIPS64 || V8_TARGET_ARCH_S390X
        return EmitI64Shift(&LiftoffAssembler::emit_i64_rol,
                            &LiftoffAssembler::emit_i64_roli);
#else
        return EmitBitRotationCCall<kI64, ExternalReference::wasm_word64_rol>();
#endif
      case kExprI64Ror:
#if V8_TARGET_ARCH_X64 || V8_TARGET_ARCH_ARM64 || V8_TARGET_ARCH_LOONG64 || \
    V8_TARGET_ARCH_MIPS64 || V8_TARGET_ARCH_S390X
        return EmitI64Shift(&LiftoffAssembler::emit_i64_ror,
                            &LiftoffAssembler::emit_i64_rori);
#else
        return EmitBitRotationCCall<kI64, ExternalReference::wasm_word64_ror>();
#endif
      case kExprF32Add:
        return EmitBinOp<kF32, kF32>(&LiftoffAssembler::emit_f32_add);
      case kExprF32Sub:
        return EmitBinOp<kF32, kF32>(&LiftoffAssembler::emit_f32_sub);
      case kExprF32Mul:
        return EmitBinOp<kF32, kF32>(&LiftoffAssembler::emit_f32_mul);
      case kExprF32Div:
        return EmitBinOp<kF32, kF32>(&LiftoffAssembler::emit_f32_div);
      case kExprF32Min:
        return EmitBinOp<kF32, kF32>(&LiftoffAssembler::emit_f32_min);
      case kExprF32Max:
        return EmitBinOp<kF32, kF32>(&LiftoffAssembler::emit_f32_max);
      case kExprF32CopySign:
        return EmitBinOp<kF32, kF32>(&LiftoffAssembler::emit_f32_copysign);
      case kExprF64Add:
        return EmitBinOp<kF64, kF64>(&LiftoffAssembler::emit_f64_add);
      case kExprF64Sub:
        return EmitBinOp<kF64, kF64>(&LiftoffAssembler::emit_f64_sub);
      case kExprF64Mul:
        return EmitBinOp<kF64, kF64>(&LiftoffAssembler::emit_f64_mul);
      case kExprF64Div:
        return EmitBinOp<kF64, kF64>(&LiftoffAssembler::emit_f64_div);
      case kExprF64Min:
        return EmitBinOp<kF64, kF64>(&LiftoffAssembler::emit_f64_min);
      case kExprF64Max:
        return EmitBinOp<kF64, kF64>(&LiftoffAssembler::emit_f64_max);
      case kExprF64CopySign:
        return EmitBinOp<kF64, kF64>(&LiftoffAssembler::emit_f64_copysign);
      case kExprI32DivS:
        return EmitBinOp<kI32, kI32>([this, decoder](LiftoffRegister dst,
                                                     LiftoffRegister lhs,
                                                     LiftoffRegister rhs) {
          __ SpillDivRegisters();
          OolTrapLabel div_by_zero =
              AddOutOfLineTrap(decoder, Builtin::kThrowWasmTrapDivByZero);
          OolTrapLabel div_unrepresentable = AddOutOfLineTrap(
              decoder, Builtin::kThrowWasmTrapDivUnrepresentable);
          __ emit_i32_divs(dst.gp(), lhs.gp(), rhs.gp(), div_by_zero.label(),
                           div_unrepresentable.label());
        });
      case kExprI32DivU:
        return EmitBinOp<kI32, kI32>([this, decoder](LiftoffRegister dst,
                                                     LiftoffRegister lhs,
                                                     LiftoffRegister rhs) {
          __ SpillDivRegisters();
          OolTrapLabel div_by_zero =
              AddOutOfLineTrap(decoder, Builtin::kThrowWasmTrapDivByZero);
          __ emit_i32_divu(dst.gp(), lhs.gp(), rhs.gp(), div_by_zero.label());
        });
      case kExprI32RemS:
        return EmitBinOp<kI32, kI32>([this, decoder](LiftoffRegister dst,
                                                     LiftoffRegister lhs,
                                                     LiftoffRegister rhs) {
          __ SpillDivRegisters();
          OolTrapLabel rem_by_zero =
              AddOutOfLineTrap(decoder, Builtin::kThrowWasmTrapRemByZero);
          __ emit_i32_rems(dst.gp(), lhs.gp(), rhs.gp(), rem_by_zero.label());
        });
      case kExprI32RemU:
        return EmitBinOp<kI32, kI32>([this, decoder](LiftoffRegister dst,
                                                     LiftoffRegister lhs,
                                                     LiftoffRegister rhs) {
          __ SpillDivRegisters();
          OolTrapLabel rem_by_zero =
              AddOutOfLineTrap(decoder, Builtin::kThrowWasmTrapRemByZero);
          __ emit_i32_remu(dst.gp(), lhs.gp(), rhs.gp(), rem_by_zero.label());
        });
      case kExprI64DivS:
        return EmitBinOp<kI64, kI64>([this, decoder](LiftoffRegister dst,
                                                     LiftoffRegister lhs,
                                                     LiftoffRegister rhs) {
          __ SpillDivRegisters();
          std::optional<OolTrapLabel> div_by_zero;
          div_by_zero.emplace(
              AddOutOfLineTrap(decoder, Builtin::kThrowWasmTrapDivByZero));
          std::optional<OolTrapLabel> div_unrepresentable;
          div_unrepresentable.emplace(AddOutOfLineTrap(
              decoder, Builtin::kThrowWasmTrapDivUnrepresentable));
          if (!__ emit_i64_divs(dst, lhs, rhs, div_by_zero->label(),
                                div_unrepresentable->label())) {
#if V8_TARGET_ARCH_64_BIT
            UNREACHABLE();
#else   // !V8_TARGET_ARCH_64_BIT
            ExternalReference ext_ref = ExternalReference::wasm_int64_div();
            // Reset the traps to unfreeze the state before the fallback.
            // The OOL code will be unused, new OOL code will be generated after
            // the C call.
            div_unrepresentable.reset();
            div_by_zero.reset();
            EmitDivOrRem64CCall(dst, lhs, rhs, ext_ref, decoder,
                                Builtin::kThrowWasmTrapDivByZero,
                                Builtin::kThrowWasmTrapDivUnrepresentable);
#endif  // !V8_TARGET_ARCH_64_BIT
          }
        });
      case kExprI64DivU:
        return EmitBinOp<kI64, kI64>([this, decoder](LiftoffRegister dst,
                                                     LiftoffRegister lhs,
                                                     LiftoffRegister rhs) {
          __ SpillDivRegisters();
          std::optional<OolTrapLabel> div_by_zero;
          div_by_zero.emplace(
              AddOutOfLineTrap(decoder, Builtin::kThrowWasmTrapDivByZero));
          if (!__ emit_i64_divu(dst, lhs, rhs, div_by_zero->label())) {
#if V8_TARGET_ARCH_64_BIT
            UNREACHABLE();
#else   // !V8_TARGET_ARCH_64_BIT
            ExternalReference ext_ref = ExternalReference::wasm_uint64_div();
            // Reset the trap to unfreeze the state before the fallback.
            // The OOL code will be unused, new OOL code will be generated after
            // the C call.
            div_by_zero.reset();
            EmitDivOrRem64CCall(dst, lhs, rhs, ext_ref, decoder,
                                Builtin::kThrowWasmTrapDivByZero);
#endif  // !V8_TARGET_ARCH_64_BIT
          }
        });
      case kExprI64RemS:
        return EmitBinOp<kI64, kI64>([this, decoder](LiftoffRegister dst,
                                                     LiftoffRegister lhs,
                                                     LiftoffRegister rhs) {
          __ SpillDivRegisters();
          std::optional<OolTrapLabel> rem_by_zero;
          rem_by_zero.emplace(
              AddOutOfLineTrap(decoder, Builtin::kThrowWasmTrapRemByZero));
          if (!__ emit_i64_rems(dst, lhs, rhs, rem_by_zero->label())) {
#if V8_TARGET_ARCH_64_BIT
            UNREACHABLE();
#else   // !V8_TARGET_ARCH_64_BIT
            ExternalReference ext_ref = ExternalReference::wasm_int64_mod();
            // Reset the trap to unfreeze the state before the fallback.
            // The OOL code will be unused, new OOL code will be generated after
            // the C call.
            rem_by_zero.reset();
            EmitDivOrRem64CCall(dst, lhs, rhs, ext_ref, decoder,
                                Builtin::kThrowWasmTrapRemByZero);
#endif  // !V8_TARGET_ARCH_64_BIT
          }
        });
      case kExprI64RemU:
        return EmitBinOp<kI64, kI64>([this, decoder](LiftoffRegister dst,
                                                     LiftoffRegister lhs,
                                                     LiftoffRegister rhs) {
          __ SpillDivRegisters();
          std::optional<OolTrapLabel> rem_by_zero;
          rem_by_zero.emplace(
              AddOutOfLineTrap(decoder, Builtin::kThrowWasmTrapRemByZero));
          if (!__ emit_i64_remu(dst, lhs, rhs, rem_by_zero->label())) {
#if V8_TARGET_ARCH_64_BIT
            UNREACHABLE();
#else   // !V8_TARGET_ARCH_64_BIT
            ExternalReference ext_ref = ExternalReference::wasm_uint64_mod();
            // Reset the trap to unfreeze the state before the fallback.
            // The OOL code will be unused, new OOL code will be generated after
            // the C call.
            rem_by_zero.reset();
            EmitDivOrRem64CCall(dst, lhs, rhs, ext_ref, decoder,
                                Builtin::kThrowWasmTrapRemByZero);
#endif  // !V8_TARGET_ARCH_64_BIT
          }
        });
      case kExprRefEq: {
#if defined(V8_COMPRESS_POINTERS)
        // In pointer compression, we smi-corrupt (the upper bits of a
        // Smi are arbitrary). So, we should only compare the lower 32 bits.
        return EmitBinOp<kRefNull, kI32>(
            BindFirst(&LiftoffAssembler::emit_i32_set_cond, kEqual));
#else
        return EmitBinOp<kRefNull, kI32>(
            BindFirst(&LiftoffAssembler::emit_ptrsize_set_cond, kEqual));
#endif
      }

      default:
        UNREACHABLE();
    }
  }

  void WideOp2(FullDecoder* decoder, WasmOpcode opcode, const Value& lhs_val,
               const Value& rhs_val, Value* result_low, Value* result_high) {
#if V8_TARGET_ARCH_32_BIT
    // Spill the two 64-bit arguments to multiplication.
    __ SpillLoopArgs(2);
    // Spill the remaining registers (if any).
    __ SpillAllRegisters();

    // Compute the lowest address of the two 64bit inputs.
    // The top of the stack has the lowest address (stack grows down).
    // The top value is at the back of the stack_state.
    int stack_offset = __ cache_state()->stack_state.back().offset();

    LiftoffRegister addr_reg = __ GetUnusedRegister(kGpReg, {});
    __ LoadSpillAddress(addr_reg.gp(), stack_offset,
                        __ cache_state()->stack_state.back().kind());

    ExternalReference ext_ref;
    switch (opcode) {
      case kExprI64MulWideS:
        ext_ref = ExternalReference::wasm_int64_mul_wide_s();
        break;
      case kExprI64MulWideU:
        ext_ref = ExternalReference::wasm_int64_mul_wide_u();
        break;
      default:
        UNREACHABLE();
    }
    GenerateCCall(kVoid, {VarState{kIntPtrKind, addr_reg, 0}}, ext_ref);
#else
    switch (opcode) {
      case kExprI64MulWideS:
        __ emit_i64_mul_wide_s();
        break;
      case kExprI64MulWideU:
        __ emit_i64_mul_wide_u();
        break;
      default:
        UNREACHABLE();
    }
#endif
  }

  void WideOp4(FullDecoder* decoder, WasmOpcode opcode, const Value& lhs_lo_val,
               const Value& lhs_hi_val, const Value& rhs_lo_val,
               const Value& rhs_hi_val, Value* result_low, Value* result_high) {
#if V8_TARGET_ARCH_32_BIT || V8_TARGET_ARCH_PPC64 || V8_TARGET_ARCH_S390X
    __ SpillLoopArgs(4);
    __ SpillAllRegisters();

    // Compute the lowest address of the four 64bit inputs.
    // The top of the stack has the lowest address (stack grows down).
    // The top value is at the back of the stack_state.
    int stack_offset = __ cache_state()->stack_state.back().offset();

    LiftoffRegister addr_reg = __ GetUnusedRegister(kGpReg, {});
    __ LoadSpillAddress(addr_reg.gp(), stack_offset,
                        __ cache_state()->stack_state.back().kind());

    ExternalReference ext_ref;
    switch (opcode) {
      case kExprI64Add128:
        ext_ref = ExternalReference::wasm_int128_add();
        break;
      case kExprI64Sub128:
        ext_ref = ExternalReference::wasm_int128_sub();
        break;
      default:
        UNREACHABLE();
    }
    GenerateCCall(kVoid, {VarState{kIntPtrKind, addr_reg, 0}}, ext_ref);

    __ DropValues(2);

#else
    static constexpr RegClass rc = reg_class_for(kI64);

    LiftoffRegList pinned;
    LiftoffRegister bh = pinned.set(__ PopToRegister(pinned));
    LiftoffRegister bl = pinned.set(__ PopToRegister(pinned));
    LiftoffRegister ah = pinned.set(__ PopToRegister(pinned));
    LiftoffRegister al = pinned.set(__ PopToRegister(pinned));

    // If al (low input) aliases with any pinned registers for dest_low
    // ({ah, bh, bl}), we must not specify it as a `try_first` register.
    // GetUnusedRegister reuses `try_first` registers without checking the
    // pinned mask, which would cause a register collision if the physical
    // register is in both lists.
    LiftoffRegister dest_low =
        LiftoffRegList{ah, bh, bl}.has(al)
            ? __ GetUnusedRegister(rc, {}, LiftoffRegList{ah, bh, bl})
            : __ GetUnusedRegister(rc, {al}, LiftoffRegList{ah, bh, bl});
    LiftoffRegister dest_high =
        __ GetUnusedRegister(rc, {ah}, LiftoffRegList{dest_low, bh});
    switch (opcode) {
      case kExprI64Add128: {
        // TODO(491766259): Check if high sections are 0 constants and
        // fall back to simpler add + set carry bit.
        __ emit_i64_add128(dest_low.gp(), dest_high.gp(), al.gp(), ah.gp(),
                           bl.gp(), bh.gp());
        break;
      }
      case kExprI64Sub128: {
        __ emit_i64_sub128(dest_low.gp(), dest_high.gp(), al.gp(), ah.gp(),
                           bl.gp(), bh.gp());
        break;
      }
      default:
        UNREACHABLE();
    }

    __ PushRegister(kI64, dest_low);
    __ PushRegister(kI64, dest_high);
#endif
  }

  void I32Const(FullDecoder* decoder, Value* result, int32_t value) {
    __ PushConstant(kI32, value);
  }

  void I64Const(FullDecoder* decoder, Value* result, int64_t value) {
    // The {VarState} stores constant values as int32_t, thus we only store
    // 64-bit constants in this field if it fits in an int32_t. Larger values
    // cannot be used as immediate value anyway, so we can also just put them in
    // a register immediately.
    int32_t value_i32 = static_cast<int32_t>(value);
    if (value_i32 == value) {
      __ PushConstant(kI64, value_i32);
    } else {
      LiftoffRegister reg = __ GetUnusedRegister(reg_class_for(kI64), {});
      __ LoadConstant(reg, WasmValue(value));
      __ PushRegister(kI64, reg);
    }
  }

  void F32Const(FullDecoder* decoder, Value* result, float value) {
    __ PushConstant(kF32, base::bit_cast<int32_t>(value));
  }

  void F64Const(FullDecoder* decoder, Value* result, double value) {
    int64_t value_bits = base::bit_cast<int64_t>(value);
    int32_t value_i32 = static_cast<int32_t>(value_bits);
    if (value_i32 == value_bits) {
      __ PushConstant(kF64, value_i32);
    } else {
      LiftoffRegister reg = __ GetUnusedRegister(kFpReg, {});
      __ LoadConstant(reg, WasmValue(value));
      __ PushRegister(kF64, reg);
    }
  }

  void RefNull(FullDecoder* decoder, ValueType type, Value*) {
    LiftoffRegister null = __ GetUnusedRegister(kGpReg, {});
    LoadNullValue(null.gp(), type);
    __ PushRegister(type.kind(), null);
  }

  void RefFunc(FullDecoder* decoder, uint32_t function_index, Value* result) {
    Register instance_data = __ cache_state()->cached_instance_data;
    if (instance_data == no_reg) {
      instance_data = __ GetUnusedRegister(kGpReg, {}).gp();
      __ LoadInstanceDataFromFrame(instance_data);
    }
    CallBuiltin(Builtin::kWasmRefFunc,
                MakeSig::Returns(kRef).Params(kRef, kI32),
                {VarState{kRef, LiftoffRegister{instance_data}, 0},
                 VarState{kI32, static_cast<int>(function_index), 0}},
                decoder->position());
    __ PushRegister(kRef, LiftoffRegister(kReturnRegister0));
  }

  void RefAsNonNull(FullDecoder* decoder, const Value& arg, Value* result) {
    // The decoder only calls this function if the type is nullable.
    DCHECK(arg.type.is_nullable());
    LiftoffRegList pinned;
    LiftoffRegister obj = pinned.set(__ PopToRegister(pinned));
    if (null_check_strategy_ == compiler::NullCheckStrategy::kExplicit ||
        arg.type.can_be_i31() ||
        IsSubtypeOf(kWasmExnRef, arg.type.AsNonShared(), decoder->module_) ||
        !arg.type.use_wasm_null()) {
      // Use an explicit null check if
      // (1) we cannot use trap handler or
      // (2) the object might be a Smi or
      // (3) the object might be a JS object.
      MaybeEmitNullCheck(decoder, obj.gp(), pinned, arg.type);
    } else if (!v8_flags.wasm_skip_null_checks) {
      // Otherwise, load the word after the map word.
      static_assert(WasmStruct::kHeaderSize > kTaggedSize);
      static_assert(WasmCustomMap::kHeaderSize > kTaggedSize);
      static_assert(WasmArray::HeaderSize(SharedFlag{false}) > kTaggedSize);
      static_assert(WasmInternalFunction::kHeaderSize > kTaggedSize);
      LiftoffRegister dst = pinned.set(__ GetUnusedRegister(kGpReg, pinned));
      uint32_t trapping_load_pc = 0;
      __ Load(dst, obj.gp(), no_reg, kTaggedSize - kHeapObjectTag,
              LoadType::kI32Load, &trapping_load_pc);
      RegisterTrappingInstruction(decoder, trapping_load_pc);
    }
    __ PushRegister(kRef, obj);
  }

  void Drop(FullDecoder* decoder) { __ DropValues(1); }

  struct TraceFunctionExit {
    V8_NOINLINE TraceFunctionExit(LiftoffCompiler* compiler,
                                  FullDecoder* decoder)
        : compiler_(compiler),
          asm_(compiler->asm_),
          saved_state_(__ cache_state(), compiler->zone_) {
      CODE_COMMENT("trace function exit");
      // Before making the runtime call, spill all cache registers.
      __ SpillAllRegisters();

      // Store the return value if there is exactly one. Multiple return values
      // are not handled yet.
      size_t num_returns = decoder->sig_->return_count();
      // Put the parameter in its place.
      WasmTraceExitDescriptor descriptor;
      DCHECK_EQ(0, descriptor.GetStackParameterCount());
      DCHECK_EQ(1, descriptor.GetRegisterParameterCount());
      Register param_reg = WasmTraceExitDescriptor::GetRegisterParameter(0);
      if (num_returns == 1) {
        auto& return_slot = __ cache_state()->stack_state.back();
        if (return_slot.is_const()) {
          __ Spill(&return_slot);
        }
        DCHECK(return_slot.is_stack());
        __ LoadSpillAddress(param_reg, return_slot.offset(),
                            return_slot.kind());
      } else {
        // Make sure to pass a "valid" parameter (Smi::zero()).
        compiler_->LoadSmi(LiftoffRegister{param_reg}, 0);
      }

      __ CallBuiltin(Builtin::kWasmTraceExit);
      compiler_->RecordCallSourcePosition(decoder->position(),
                                          IsStatement::kNo);
      compiler_->DefineSafepoint();
    }

    ~TraceFunctionExit() = default;

    LiftoffCompiler* compiler_;
    LiftoffAssembler& asm_;
    // Saving and unfreezing the current cache state to allow spills is safe
    // because we're about to emit a function exit; callers who will see the
    // restored cache state will only deal with control flow that didn't exit
    // from the function.
    SaveAndUnfreezeCacheState saved_state_;
  };

  // Computes the tier-up budget cost charged at a return or tail call.
  // Tail calls pass `extra_calls = 1` because TierupCheckOnTailCall runs
  // before CallDirect/CallIndirectImpl/CallRefImpl (which only increment
  // `num_calls_` for non-tail calls).
  int ReturnTierUpCost(int extra_calls) const {
    int64_t calls = int64_t{num_calls_} + extra_calls;
    int call_bonus = static_cast<int>(
        std::min<int64_t>(kMaxTierUpCallBonus, calls * kTierUpCostPerCall));
    int body_cost = std::min(__ pc_offset(), kMaxTierUpReturnBodyCost);
    return kTierUpCostForFunctionEntry + call_bonus + body_cost;
  }

  void TierupCheckOnTailCall(FullDecoder* decoder) {
    if (!dynamic_tiering()) return;
    TierupCheck(decoder, decoder->position(),
                ReturnTierUpCost(/*extra_calls=*/1));
  }

  void DoReturn(FullDecoder* decoder, uint32_t /* drop values */) {
    // If we are at the end of the function body, we can just fall through to
    // the epilogue instead of emitting a redundant branch.
    if (decoder->pc() + 1 == decoder->end()) {
      DCHECK_EQ(1, decoder->control_depth());
      falls_through_to_implicit_return_ = true;
      return;
    }
    BrOrRet(decoder, decoder->control_depth() - 1);
  }

  void ReturnImpl(FullDecoder* decoder) {
    std::optional<TraceFunctionExit> trace_exit;
    if (V8_UNLIKELY(v8_flags.trace_wasm)) {
      trace_exit.emplace(this, decoder);
    }
    // A function returning an uninhabitable type can't ever actually reach
    // a {ret} instruction (it can only return by throwing or trapping). So
    // if we do get here, there must have been a bug. Crash to flush it out.
    base::Vector<const ValueType> returns = decoder->sig_->returns();
    if (V8_UNLIKELY(std::any_of(
            returns.begin(), returns.end(),
            [](const ValueType type) { return type.is_uninhabited(); }))) {
      __ Abort(AbortReason::kUninhabitableType);
      return;
    }
    if (dynamic_tiering()) {
      TierupCheck(decoder, decoder->position(), ReturnTierUpCost(0));
    }
    size_t num_returns = decoder->sig_->return_count();
    if (num_returns > 0) __ MoveToReturnLocations(decoder->sig_, descriptor_);
    __ LeaveFrame(StackFrame::WASM);
    __ DropStackSlotsAndRet(
        static_cast<uint32_t>(descriptor_->ParameterSlotCount()));
  }

  void LocalGet(FullDecoder* decoder, Value* result,
                const IndexImmediate& imm) {
#ifdef DEBUG
    DCHECK_IMPLIES(debug_loop_depth_ > 0 && hints_.is_valid() &&
                       imm.index < FunctionBodyHints::kMaxTrackedLoopLocals,
                   (hints_.loop_read_locals_mask() & (1u << imm.index)) != 0);
#endif
    VarState local_slot = __ cache_state()->stack_state[imm.index];
    // Copying an existing local preserves its kind, so {has_ref_values_} was
    // already updated when the local was initialized.
    int offset = __ NextSpillOffset(local_slot.kind());
    if (V8_LIKELY(local_slot.is_reg())) {
      __ cache_state()->inc_used(local_slot.reg());
    } else if (local_slot.is_stack()) {
      RegClass rc = reg_class_for(local_slot.kind());
      LiftoffRegister reg = __ GetUnusedRegister(rc, {});
      __ cache_state()->inc_used(reg);
      __ Fill(reg, local_slot.offset(), local_slot.kind());
      local_slot.MakeRegister(reg);
    }
    __ cache_state()->stack_state.push_back(local_slot.WithOffset(offset));
  }

  void LocalSetFromStackSlot(VarState* dst_slot, uint32_t local_index) {
    auto& state = *__ cache_state();
    auto& src_slot = state.stack_state.back();
    ValueKind kind = dst_slot->kind();
    if (dst_slot->is_reg()) {
      LiftoffRegister slot_reg = dst_slot->reg();
      if (state.get_use_count(slot_reg) == 1) {
        __ Fill(dst_slot->reg(), src_slot.offset(), kind);
        return;
      }
      state.dec_used(slot_reg);
      dst_slot->MakeStack();
    }
    DCHECK(CompatibleStackSlotTypes(kind, __ local_kind(local_index)));
    RegClass rc = reg_class_for(kind);
    LiftoffRegister dst_reg = __ GetUnusedRegister(rc, {});
    __ Fill(dst_reg, src_slot.offset(), kind);
    *dst_slot = VarState(kind, dst_reg, dst_slot->offset());
    __ cache_state()->inc_used(dst_reg);
  }

  void LocalSet(uint32_t local_index, bool is_tee) {
    auto& state = *__ cache_state();
    auto& source_slot = state.stack_state.back();
    auto& target_slot = state.stack_state[local_index];
    switch (source_slot.loc()) {
      case kRegister:
        if (target_slot.is_reg()) state.dec_used(target_slot.reg());
        target_slot.Copy(source_slot);
        if (is_tee) state.inc_used(target_slot.reg());
        break;
      case kIntConst:
        if (target_slot.is_reg()) state.dec_used(target_slot.reg());
        target_slot.Copy(source_slot);
        break;
      case kStack:
        LocalSetFromStackSlot(&target_slot, local_index);
        break;
    }
    if (!is_tee) __ cache_state()->stack_state.pop_back();
  }

  void LocalSet(FullDecoder* decoder, const Value& value,
                const IndexImmediate& imm) {
    LocalSet(imm.index, false);
  }

  void LocalTee(FullDecoder* decoder, const Value& value, Value* result,
                const IndexImmediate& imm) {
    LocalSet(imm.index, true);
  }

  void GetBufferAndOffsetForNumericGlobal(const WasmGlobal* global,
                                          Register buffer, int* offset,
                                          LiftoffRegList pinned) {
    DCHECK(!global->mutability || !global->imported);
    DCHECK(!global->type.is_ref());

    LOAD_TAGGED_PTR_INSTANCE_FIELD(buffer, UntaggedGlobalsBuffer, pinned);
    *offset =
        ByteArray::OffsetOfElementAt(global->index_in_buffer) - kHeapObjectTag;
  }

  void GetBufferAndOffsetForRefGlobal(const WasmGlobal* global, Register buffer,
                                      int* offset, LiftoffRegList pinned) {
    DCHECK(!global->mutability || !global->imported);
    DCHECK(global->type.is_ref());

    LOAD_TAGGED_PTR_INSTANCE_FIELD(buffer, TaggedGlobalsBuffer, pinned);
    *offset =
        FixedArray::OffsetOfElementAt(global->index_in_buffer) - kHeapObjectTag;
  }

  // Loads the tagged buffer (ByteArray or FixedArray) and the offset from that
  // tagged address (no need to subtract kHeapObjectTag; this makes the
  // generated code more compact).
  void GetBufferAndOffsetForImportedMutableGlobal(const WasmGlobal* global,
                                                  Register buffer,
                                                  Register offset,
                                                  LiftoffRegList pinned) {
    SCOPED_CODE_COMMENT("GetBufferAndOffsetForImportedMutableGlobal");
    LOAD_TAGGED_PTR_INSTANCE_FIELD(buffer, ImportedMutableGlobalsBuffers,
                                   pinned);
    // Load the global-specific `FixedArray` from the
    // `imported_mutable_globals_buffers` `FixedArray`.
    __ LoadTaggedPointer(
        buffer, buffer, no_reg,
        FixedArray::OffsetOfElementAt(global->mutable_imported_global_index) -
            kHeapObjectTag);

    // Load the offset of the global within its buffer.
    LOAD_TAGGED_PTR_INSTANCE_FIELD(offset, ImportedMutableGlobalsOffsets,
                                   pinned);
    __ Load(LiftoffRegister(offset), offset, no_reg,
            FixedUInt32Array::OffsetOfElementAt(
                global->mutable_imported_global_index) -
                kHeapObjectTag,
            LoadType::kI32Load);
  }

  void GlobalGet(FullDecoder* decoder, Value* result,
                 const GlobalIndexImmediate& imm) {
    const auto* global = &env_->module->globals[imm.index];
    ValueKind kind = global->type.kind();
    if (!CheckSupportedType(decoder, kind, "global")) return;
    LiftoffRegList pinned;
    Register buffer = pinned.set(__ GetUnusedRegister(kGpReg, pinned)).gp();
    Register offset_reg = no_reg;
    int offset_imm = 0;
    LiftoffRegister dst{buffer};

    if (global->mutability && global->imported) {
      offset_reg = pinned.set(__ GetUnusedRegister(kGpReg, pinned)).gp();
      GetBufferAndOffsetForImportedMutableGlobal(global, buffer, offset_reg,
                                                 pinned);
      RegClass dst_reg_class = reg_class_for(kind);
      dst = dst_reg_class == kGpReg
                ? LiftoffRegister{buffer}
                : pinned.set(__ GetUnusedRegister(dst_reg_class, pinned));
      if (is_reference(kind)) {
        __ LoadTaggedPointer(dst.gp(), buffer, offset_reg, 0);
      } else {
        LoadType type = LoadType::ForValueKind(kind);
        __ Load(dst, buffer, offset_reg, offset_imm, type);
      }
    } else if (is_reference(kind)) {
      GetBufferAndOffsetForRefGlobal(global, buffer, &offset_imm, pinned);
      dst = LiftoffRegister{buffer};
      __ LoadTaggedPointer(dst.gp(), buffer, offset_reg, offset_imm);
    } else {
      GetBufferAndOffsetForNumericGlobal(global, buffer, &offset_imm, pinned);
      RegClass dst_reg_class = reg_class_for(kind);
      dst = dst_reg_class == kGpReg
                ? LiftoffRegister{buffer}
                : pinned.set(__ GetUnusedRegister(dst_reg_class, pinned));
      LoadType type = LoadType::ForValueKind(kind);
      __ Load(dst, buffer, offset_reg, offset_imm, type);
    }

    __ PushRegister(kind, dst);

    if (V8_UNLIKELY(v8_flags.trace_wasm_globals)) {
      TraceGlobalOperation(imm.index, false, decoder->position());
    }
  }

  void GlobalSet(FullDecoder* decoder, const Value&,
                 const GlobalIndexImmediate& imm) {
    auto* global = &env_->module->globals[imm.index];
    ValueKind kind = global->type.kind();
    if (!CheckSupportedType(decoder, kind, "global")) return;
    LiftoffRegList pinned;
    LiftoffRegister value = pinned.set(__ PopToRegister(pinned));
    Register buffer = pinned.set(__ GetUnusedRegister(kGpReg, pinned)).gp();
    Register offset_reg = no_reg;
    int offset_imm = 0;

    if (global->mutability && global->imported) {
      offset_reg = pinned.set(__ GetUnusedRegister(kGpReg, pinned)).gp();
      GetBufferAndOffsetForImportedMutableGlobal(global, buffer, offset_reg,
                                                 pinned);
      if (global->type.is_ref()) {
        __ StoreTaggedPointer(buffer, offset_reg, offset_imm, value.gp(),
                              pinned);
      } else {
        StoreType type = StoreType::ForValueKind(kind);
        __ Store(buffer, offset_reg, offset_imm, value, type, pinned);
      }
    } else if (is_reference(kind)) {
      GetBufferAndOffsetForRefGlobal(global, buffer, &offset_imm, pinned);
      __ StoreTaggedPointer(buffer, offset_reg, offset_imm, value.gp(), pinned);
    } else {
      GetBufferAndOffsetForNumericGlobal(global, buffer, &offset_imm, pinned);
      StoreType type = StoreType::ForValueKind(kind);
      __ Store(buffer, offset_reg, offset_imm, value, type, pinned);
    }

    if (V8_UNLIKELY(v8_flags.trace_wasm_globals)) {
      TraceGlobalOperation(imm.index, true, decoder->position());
    }
  }

  void TableGet(FullDecoder* decoder, const Value&, Value*,
                const TableIndexImmediate& imm) {
    Register index_high_word = no_reg;
    LiftoffRegList pinned;
    VarState table_index{kI32, static_cast<int>(imm.index), 0};

    // Convert the index to the table to an intptr.
    VarState index = PopIndexToVarState(&index_high_word, &pinned);
    // Trap if any bit in the high word was set.
    CheckHighWordEmptyForTableType(decoder, index_high_word, &pinned);

    ValueType type = imm.table->type;
    bool is_funcref = IsSubtypeOf(type, kWasmFuncRef, env_->module);
    auto stub =
        is_funcref ? Builtin::kWasmTableGetFuncRef : Builtin::kWasmTableGet;

    CallBuiltin(stub, MakeSig::Returns(type.kind()).Params(kI32, kIntPtrKind),
                {table_index, index}, decoder->position());

    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);

    __ PushRegister(type.kind(), LiftoffRegister(kReturnRegister0));
  }

  void TableSet(FullDecoder* decoder, const Value&, const Value&,
                const TableIndexImmediate& imm) {
    Register index_high_word = no_reg;
    LiftoffRegList pinned;
    VarState table_index{kI32, static_cast<int>(imm.index), 0};

    VarState value = __ PopVarState();
    if (value.is_reg()) pinned.set(value.reg());
    // Convert the index to the table to an intptr.
    VarState index = PopIndexToVarState(&index_high_word, &pinned);
    // Trap if any bit in the high word was set.
    CheckHighWordEmptyForTableType(decoder, index_high_word, &pinned);

    bool is_funcref = IsSubtypeOf(imm.table->type, kWasmFuncRef, env_->module);
    auto stub =
        is_funcref ? Builtin::kWasmTableSetFuncRef : Builtin::kWasmTableSet;

    CallBuiltin(stub, MakeSig::Params(kI32, kIntPtrKind, kRefNull),
                {table_index, index, value}, decoder->position());

    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);
  }

  Builtin GetBuiltinForTrapReason(TrapReason reason) {
    switch (reason) {
#define RUNTIME_STUB_FOR_TRAP(trap_reason) \
  case k##trap_reason:                     \
    return Builtin::kThrowWasm##trap_reason;

      FOREACH_WASM_TRAPREASON(RUNTIME_STUB_FOR_TRAP)
#undef RUNTIME_STUB_FOR_TRAP
      default:
        UNREACHABLE();
    }
  }

  static std::optional<MessageTemplate> GetMessageTemplateForBuiltin(
      Builtin builtin) {
    switch (builtin) {
#define CHECK_BUILTIN(name)       \
  case Builtin::kThrowWasm##name: \
    return MessageTemplate::kWasm##name;
      FOREACH_WASM_TRAPREASON(CHECK_BUILTIN)
#undef CHECK_BUILTIN
      default:
        return {};
    }
  }

  void Trap(FullDecoder* decoder, TrapReason reason) {
    OolTrapLabel trap =
        AddOutOfLineTrap(decoder, GetBuiltinForTrapReason(reason));
    __ emit_jump(trap.label());
    __ AssertUnreachable(AbortReason::kUnexpectedReturnFromWasmTrap);
  }

  void AssertNullTypecheckImpl(FullDecoder* decoder, const Value& arg,
                               Value* result, Condition cond) {
    LiftoffRegList pinned;
    LiftoffRegister obj = pinned.set(__ PopToRegister(pinned));
    LiftoffRegister null = __ GetUnusedRegister(kGpReg, pinned);
    LoadNullValueForCompare(null.gp(), pinned, arg.type);
    {
      OolTrapLabel trap =
          AddOutOfLineTrap(decoder, Builtin::kThrowWasmTrapIllegalCast);
      __ emit_cond_jump(cond, trap.label(), kRefNull, obj.gp(), null.gp(),
                        trap.frozen());
    }
    __ PushRegister(kRefNull, obj);
  }

  void AssertNullTypecheck(FullDecoder* decoder, const Value& arg,
                           Value* result) {
    AssertNullTypecheckImpl(decoder, arg, result, kNotEqual);
  }

  void AssertNotNullTypecheck(FullDecoder* decoder, const Value& arg,
                              Value* result) {
    AssertNullTypecheckImpl(decoder, arg, result, kEqual);
  }

  void NopForTestingUnsupportedInLiftoff(FullDecoder* decoder) {
    unsupported(decoder, kOtherReason, "testing opcode");
  }

  void Select(FullDecoder* decoder, const Value& cond, const Value& fval,
              const Value& tval, Value* result) {
    LiftoffRegList pinned;
    Register condition = pinned.set(__ PopToRegister()).gp();
    ValueKind kind = __ cache_state()->stack_state.end()[-1].kind();
    DCHECK(CompatibleStackSlotTypes(
        kind, __ cache_state()->stack_state.end()[-2].kind()));
    LiftoffRegister false_value = pinned.set(__ PopToRegister(pinned));
    LiftoffRegister true_value = __ PopToRegister(pinned);
    LiftoffRegister dst = __ GetUnusedRegister(true_value.reg_class(),
                                               {true_value, false_value}, {});
    if (!__ emit_select(dst, condition, true_value, false_value, kind)) {
      FREEZE_STATE(frozen);
      // Emit generic code (using branches) instead.
      Label cont;
      Label case_false;
      __ emit_cond_jump(kEqual, &case_false, kI32, condition, no_reg, frozen);
      if (dst != true_value) __ Move(dst, true_value, kind);
      __ emit_jump(&cont);

      __ bind(&case_false);
      if (dst != false_value) __ Move(dst, false_value, kind);
      __ bind(&cont);
    }
    __ PushRegister(kind, dst);
  }

  void BrImpl(FullDecoder* decoder, Control* target) {
    if (dynamic_tiering()) {
      if (target->is_loop()) {
        DCHECK(target->label.get()->is_bound());
        int jump_distance = __ pc_offset() - target->label.get()->pos();
        TierupCheck(decoder, decoder->position(), jump_distance);
      } else {
        // To estimate time spent in this function more accurately, we could
        // increment the tiering budget on forward jumps. However, we don't
        // know the jump distance yet; using a blanket value has been tried
        // and found to not make a difference.
      }
    }
    if (target->br_merge()->reached) {
      __ MergeStackWith(target->label_state, target->br_merge()->arity,
                        target->is_loop() ? LiftoffAssembler::kBackwardJump
                                          : LiftoffAssembler::kForwardJump);
    } else {
      target->label_state =
          __ MergeIntoNewState(__ num_locals(), target->br_merge()->arity,
                               target->stack_depth + target->num_exceptions,
                               LiftoffAssembler::kIncludeLocals);
    }
    __ jmp(target->label.get());
  }

  void BrOrRet(FullDecoder* decoder, uint32_t depth) {
    if (depth != decoder->control_depth() - 1) {
      BrImpl(decoder, decoder->control_at(depth));
      return;
    }
    uint32_t num_returns = static_cast<uint32_t>(decoder->sig_->return_count());
    if (return_label_.is_unused()) {
      return_label_state_ = __ MergeIntoNewState(
          __ num_locals(), num_returns, 0, LiftoffAssembler::kIgnoreLocals);
    } else {
      __ MergeStackWith(return_label_state_, num_returns,
                        LiftoffAssembler::kForwardJump);
    }
    __ jmp(&return_label_);
  }

  void BrIf(FullDecoder* decoder, const Value& /* cond */, uint32_t depth) {
    // Avoid having sequences of branches do duplicate work.
    bool is_return = depth == decoder->control_depth() - 1;
    __ PrepareForBranch(decoder->control_at(depth)->br_merge()->arity, {},
                        is_return ? LiftoffAssembler::kIgnoreLocals
                                  : LiftoffAssembler::kIncludeLocals);

    Label cont_false;

    // Test the condition on the value stack, jump to {cont_false} if zero.
    std::optional<FreezeCacheState> frozen;
    JumpIfFalse(decoder, &cont_false, frozen);

    BrOrRet(decoder, depth);

    __ bind(&cont_false);
  }

  // Generate a branch table case, potentially reusing previously generated
  // stack transfer code.
  void GenerateBrCase(FullDecoder* decoder, uint32_t br_depth,
                      ZoneMap<uint32_t, MovableLabel>* br_targets) {
    auto [iterator, is_new_target] = br_targets->emplace(br_depth, zone_);
    Label* label = iterator->second.get();
    DCHECK_EQ(is_new_target, !label->is_bound());
    if (is_new_target) {
      __ bind(label);
      BrOrRet(decoder, br_depth);
    } else {
      __ jmp(label);
    }
  }

  // Generate a branch table for input in [min, max).
  // TODO(wasm): Generate a real branch table (like TF TableSwitch).
  void GenerateBrTable(FullDecoder* decoder, LiftoffRegister value,
                       uint32_t min, uint32_t max,
                       BranchTableIterator<ValidationTag>* table_iterator,
                       ZoneMap<uint32_t, MovableLabel>* br_targets,
                       const FreezeCacheState& frozen) {
    DCHECK_LT(min, max);
    // Check base case.
    if (max == min + 1) {
      DCHECK_EQ(min, table_iterator->cur_index());
      GenerateBrCase(decoder, table_iterator->next(), br_targets);
      return;
    }

    uint32_t split = min + (max - min) / 2;
    Label upper_half;
    __ emit_i32_cond_jumpi(kUnsignedGreaterThanEqual, &upper_half, value.gp(),
                           split, frozen);
    // Emit br table for lower half:
    GenerateBrTable(decoder, value, min, split, table_iterator, br_targets,
                    frozen);
    __ bind(&upper_half);
    // table_iterator will trigger a DCHECK if we don't stop decoding now.
    if (did_bailout()) return;
    // Emit br table for upper half:
    GenerateBrTable(decoder, value, split, max, table_iterator, br_targets,
                    frozen);
  }

  void BrTable(FullDecoder* decoder, const BranchTableImmediate& imm,
               const Value& key) {
    LiftoffRegList pinned;
    LiftoffRegister value = pinned.set(__ PopToRegister());

    {
      // All targets must have the same arity (checked by validation), so
      // we can just sample any of them to find that arity.
      auto [sample_depth, unused_length] =
          decoder->read_u32v<Decoder::NoValidationTag>(imm.table,
                                                       "first depth");
      __ PrepareForBranch(decoder->control_at(sample_depth)->br_merge()->arity,
                          pinned, LiftoffAssembler::kIncludeLocals);
    }

    BranchTableIterator<ValidationTag> table_iterator{decoder, imm};
    ZoneMap<uint32_t, MovableLabel> br_targets{zone_};

    if (imm.table_count > 0) {
      FREEZE_STATE(frozen);
      Label case_default;
      __ emit_i32_cond_jumpi(kUnsignedGreaterThanEqual, &case_default,
                             value.gp(), imm.table_count, frozen);

      GenerateBrTable(decoder, value, 0, imm.table_count, &table_iterator,
                      &br_targets, frozen);

      __ bind(&case_default);
      // table_iterator will trigger a DCHECK if we don't stop decoding now.
      if (did_bailout()) return;
    }

    // Generate the default case.
    GenerateBrCase(decoder, table_iterator.next(), &br_targets);
    DCHECK(!table_iterator.has_next());
  }

  void Else(FullDecoder* decoder, Control* c) {
    if (c->reachable()) {
      if (c->end_merge.reached) {
        __ MergeFullStackWith(c->label_state);
      } else {
        c->label_state =
            __ MergeIntoNewState(__ num_locals(), c->end_merge.arity,
                                 c->stack_depth + c->num_exceptions,
                                 LiftoffAssembler::kIncludeLocals);
      }
      __ emit_jump(c->label.get());
    }
    __ bind(c->else_state->label.get());
    __ cache_state()->Steal(c->else_state->state);
  }

  SpilledRegistersForInspection* GetSpilledRegistersForInspection() {
    DCHECK(for_debugging_);
    // If we are generating debugging code, we really need to spill all
    // registers to make them inspectable when stopping at the trap.
    auto* spilled = zone_->New<SpilledRegistersForInspection>(zone_);
    for (uint32_t i = 0, e = __ cache_state()->stack_height(); i < e; ++i) {
      auto& slot = __ cache_state()->stack_state[i];
      if (!slot.is_reg()) continue;
      spilled->entries.push_back(SpilledRegistersForInspection::Entry{
          slot.offset(), slot.reg(), slot.kind()});
      __ RecordUsedSpillOffset(slot.offset());
    }
    return spilled;
  }

  class OolTrapLabel {
   public:
    OolTrapLabel(LiftoffAssembler& assembler, Label* label)
        : label_(label), freeze_(assembler) {}

    Label* label() const V8_LIFETIME_BOUND { return label_; }
    const FreezeCacheState& frozen() const { return freeze_; }

   private:
    Label* label_;
    FreezeCacheState freeze_;
  };

  OolTrapLabel AddOutOfLineTrap(FullDecoder* decoder, Builtin builtin) {
    DCHECK_IMPLIES(builtin == Builtin::kThrowWasmTrapMemOutOfBounds,
                   v8_flags.wasm_bounds_checks);
    OutOfLineSafepointInfo* safepoint_info = nullptr;
    ZoneVector<OutOfLineCode*>* list = &out_of_line_code_without_safepoints_;
    DebugSideTableBuilder::AssumeSpilling spilling =
        DebugSideTableBuilder::kAssumeSpilling;
    // Execution does not return after a trap. Therefore we don't have to define
    // a safepoint for traps that would preserve references on the stack.
    // However, if this is debug code, then we have to preserve the references
    // so that they can be inspected.
    if (V8_UNLIKELY(for_debugging_)) {
      DCHECK(GetMessageTemplateForBuiltin(builtin).has_value());
      // Debug traps allow registers in the side table because the debug trap
      // builtin saves them for inspection.
      spilling = DebugSideTableBuilder::kAllowRegisters;

      safepoint_info = zone_->New<OutOfLineSafepointInfo>(zone_);
      __ cache_state()->GetTaggedSlotsForOOLCode(
          &safepoint_info->slots, &safepoint_info->spills,
          LiftoffAssembler::CacheState::SpillLocation::kTopOfStack);
      list = &out_of_line_code_;
    }
    OutOfLineCode* ool = OutOfLineCode::Trap(
        zone_, list, builtin, decoder->position(), safepoint_info,
        RegisterOOLDebugSideTableEntry(decoder, spilling));
    return OolTrapLabel(asm_, &ool->label);
  }

  enum ForceCheck : bool { kDoForceCheck = true, kDontForceCheck = false };
  enum AlignmentCheck : bool {
    kCheckAlignment = true,
    kDontCheckAlignment = false
  };

  // Returns the GP {index} register holding the ptrsized index. For memory32,
  // its high word may not be cleared, see {emit_u32_index_bounds_check}.
  // Note that the {index} will typically not be pinned, but the returned
  // register will be pinned by the caller. This avoids one pinned register if
  // {full_index} is a pair.
  Register BoundsCheckMem(FullDecoder* decoder, const WasmMemory* memory,
                          uint32_t access_size, uint64_t offset,
                          LiftoffRegister index, LiftoffRegList pinned,
                          ForceCheck force_check,
                          AlignmentCheck check_alignment) {
    // The decoder ensures that the access is not statically OOB.
    DCHECK(base::IsInBounds<uintptr_t>(offset, access_size,
                                       memory->max_memory_size));

    wasm::BoundsCheckStrategy bounds_checks = memory->bounds_checks;

    // After bounds checking, we know that the index must be ptrsize, hence only
    // look at the lower word on 32-bit systems (the high word is bounds-checked
    // further down).
    Register index_ptrsize =
        kNeedI64RegPair && index.is_gp_pair() ? index.low_gp() : index.gp();

    if (check_alignment) {
      AlignmentCheckMem(decoder, access_size, offset, index_ptrsize,
                        pinned | LiftoffRegList{index});
    }

    // Without bounds checks (testing only), just return the ptrsize index.
    if (V8_UNLIKELY(bounds_checks == kNoBoundsChecks)) {
      return index_ptrsize;
    }

    // We already checked that an access at `offset` is within max memory size.
    uintptr_t end_offset = offset + access_size - 1u;
    DCHECK_LT(end_offset, memory->max_memory_size);

    // Early return for trap handler.
    bool use_trap_handler = !force_check && bounds_checks == kTrapHandler;

    DCHECK_IMPLIES(
        memory->is_memory64() && !v8_flags.wasm_memory64_trap_handling,
        bounds_checks == kExplicitBoundsChecks);
#if V8_TRAP_HANDLER_SUPPORTED
    if (use_trap_handler) {
#if V8_TARGET_ARCH_ARM64 || V8_TARGET_ARCH_X64 || V8_TARGET_ARCH_RISCV64 || \
    V8_TARGET_ARCH_LOONG64
      if (memory->is_memory64()) {
        FREEZE_STATE(trapping);
        OolTrapLabel trap =
            AddOutOfLineTrap(decoder, Builtin::kThrowWasmTrapMemOutOfBounds);
        SCOPED_CODE_COMMENT("bounds check memory");
        // Bounds check `index` against `max_mem_size - end_offset`, such that
        // at runtime `index + end_offset` will be < `max_mem_size`, where the
        // trap handler can handle out-of-bound accesses.
        __ set_trap_on_oob_mem64(index_ptrsize, kMaxMemory64Size - end_offset,
                                 trap.label());
      }
#else
      CHECK(!memory->is_memory64());
#endif  // V8_TARGET_ARCH_ARM64 || V8_TARGET_ARCH_X64

      // With trap handlers we should not have a register pair as input (we
      // would only return the lower half).
      DCHECK(index.is_gp());
      return index_ptrsize;
    }
#else
    CHECK(!use_trap_handler);
#endif  // V8_TRAP_HANDLER_SUPPORTED

    SCOPED_CODE_COMMENT("bounds check memory");

    pinned.set(index_ptrsize);
    // Bounds-check the high word on 32-bit systems for memory64.
    if (memory->is_memory64() && kSystemPointerSize == kInt32Size) {
      DCHECK_GE(kMaxUInt32, memory->max_memory_size);
      OolTrapLabel trap =
          AddOutOfLineTrap(decoder, Builtin::kThrowWasmTrapMemOutOfBounds);
      __ emit_cond_jump(kNotZero, trap.label(), kI32, index.high_gp(), no_reg,
                        trap.frozen());
    }

    // Note that allocating the registers here before creating the trap label is
    // needed to prevent the tagged bits for the ool safe point to be
    // invalidated!
    LiftoffRegister end_offset_reg =
        pinned.set(__ GetUnusedRegister(kGpReg, pinned));
    LiftoffRegister mem_size = pinned.set(__ GetUnusedRegister(kGpReg, pinned));

    // TODO(13957): Clamp the loaded memory size to a safe value.
    if (memory->index == 0) {
      LOAD_INSTANCE_FIELD(mem_size.gp(), Memory0SizeOrAddress,
                          kSystemPointerSize, pinned);
    } else {
      LOAD_PROTECTED_PTR_INSTANCE_FIELD(mem_size.gp(), MemoryBasesAndSizes,
                                        pinned);
      int buffer_offset = OFFSET_OF_DATA_START(ByteArray) - kHeapObjectTag +
                          kSystemPointerSize * (memory->index * 2 + 1);
      __ LoadFullPointer(mem_size.gp(), mem_size.gp(), buffer_offset);
    }
    if (memory->is_shared) {
      // mem_size holds the address of the atomic byte_length_; dereference it.
      __ LoadFullPointer(mem_size.gp(), mem_size.gp(), 0);
    }

    // {for_debugging_} needs spill slots in out of line code.
    OolTrapLabel trap =
        AddOutOfLineTrap(decoder, Builtin::kThrowWasmTrapMemOutOfBounds);

    __ LoadConstant(end_offset_reg, WasmValue::ForUintPtr(end_offset));

    // If the end offset is larger than the smallest memory, dynamically check
    // the end offset against the actual memory size, which is not known at
    // compile time. Otherwise, only one check is required (see below).
    if (end_offset > memory->min_memory_size) {
      __ emit_cond_jump(kUnsignedGreaterThanEqual, trap.label(), kIntPtrKind,
                        end_offset_reg.gp(), mem_size.gp(), trap.frozen());
    }

    // Just reuse the end_offset register for computing the effective size
    // (which is >= 0 because of the check above).
    LiftoffRegister effective_size_reg = end_offset_reg;
    __ emit_ptrsize_sub(effective_size_reg.gp(), mem_size.gp(),
                        end_offset_reg.gp());

    if (memory->is_memory64()) {
      __ emit_cond_jump(kUnsignedGreaterThanEqual, trap.label(), kIntPtrKind,
                        index_ptrsize, effective_size_reg.gp(), trap.frozen());
    } else {
      __ emit_u32_index_bounds_check(index_ptrsize, effective_size_reg.gp(),
                                     trap.label(), trap.frozen());
    }
    return index_ptrsize;
  }

  void AlignmentCheckMem(FullDecoder* decoder, uint32_t access_size,
                         uintptr_t offset, Register index,
                         LiftoffRegList pinned) {
    DCHECK_NE(0, access_size);
    // For access_size 1 there is no minimum alignment.
    if (access_size == 1) return;
    SCOPED_CODE_COMMENT("alignment check");
    Register address = __ GetUnusedRegister(kGpReg, pinned).gp();
    OolTrapLabel trap =
        AddOutOfLineTrap(decoder, Builtin::kThrowWasmTrapUnalignedAccess);

    const uint32_t align_mask = access_size - 1;
    if ((offset & align_mask) == 0) {
      // If {offset} is aligned, we can produce faster code.

      // TODO(ahaas): On Intel, the "test" instruction implicitly computes the
      // AND of two operands. We could introduce a new variant of
      // {emit_cond_jump} to use the "test" instruction without the "and" here.
      // Then we can also avoid using the temp register here.
      __ emit_i32_andi(address, index, align_mask);
      __ emit_cond_jump(kNotEqual, trap.label(), kI32, address, no_reg,
                        trap.frozen());
    } else {
      // For alignment checks we only look at the lower 32-bits in {offset}.
      __ emit_i32_addi(address, index, static_cast<uint32_t>(offset));
      __ emit_i32_andi(address, address, align_mask);
      __ emit_cond_jump(kNotEqual, trap.label(), kI32, address, no_reg,
                        trap.frozen());
    }
  }

  void TraceGlobalOperation(uint32_t global_index, bool is_store,
                            WasmCodePosition position) {
    LiftoffAssembler::AllowSpillAllRegistersScope allow_spill(asm_);
    __ SpillAllRegisters();

    LiftoffRegList pinned;

    LiftoffRegister info = pinned.set(__ GetUnusedRegister(kGpReg, pinned));
    __ AllocateStackSlot(info.gp(), sizeof(GlobalTracingInfo));

    LiftoffRegister data = pinned.set(__ GetUnusedRegister(kGpReg, pinned));

    __ LoadConstant(data, WasmValue(global_index));
    __ Store(info.gp(), no_reg, offsetof(GlobalTracingInfo, global_index), data,
             StoreType::kI32Store, pinned);
    __ LoadConstant(data, WasmValue(is_store ? 1 : 0));
    __ Store(info.gp(), no_reg, offsetof(GlobalTracingInfo, is_store), data,
             StoreType::kI32Store8, pinned);

    WasmTraceGlobalDescriptor descriptor;
    DCHECK_EQ(0, descriptor.GetStackParameterCount());
    DCHECK_EQ(1, descriptor.GetRegisterParameterCount());
    Register param_reg = WasmTraceGlobalDescriptor::GetRegisterParameter(0);
    if (info.gp() != param_reg) {
      __ Move(param_reg, info.gp(), kIntPtrKind);
    }

    __ CallBuiltin(Builtin::kWasmTraceGlobal);
    RecordCallSourcePosition(position, IsStatement::kNo);
    DefineSafepoint();

    __ DeallocateStackSlot(sizeof(GlobalTracingInfo));
  }

  void TraceMemoryOperation(bool is_store, uint32_t mem_index,
                            MachineRepresentation rep, Register index,
                            uintptr_t offset, WasmCodePosition position) {
    DCHECK(v8_flags.trace_wasm_memory);
    SCOPED_CODE_COMMENT("TraceMemoryOperation");
    // Before making the runtime call, spill all cache registers.
    LiftoffAssembler::AllowSpillAllRegistersScope allow_spill(asm_);
    __ SpillAllRegisters();

    LiftoffRegList pinned;
    if (index != no_reg) pinned.set(index);
    // Get one register for computing the effective offset (offset + index).
    LiftoffRegister effective_offset =
        pinned.set(__ GetUnusedRegister(kGpReg, pinned));
    const WasmMemory& memory = env_->module->memories[mem_index];
    if (memory.is_memory64() && !kNeedI64RegPair) {
      __ LoadConstant(effective_offset,
                      WasmValue(static_cast<uint64_t>(offset)));
      if (index != no_reg) {
        __ emit_i64_add(effective_offset, effective_offset,
                        LiftoffRegister(index));
      }
    } else {
      // The offset is actually a 32-bits number when 'kNeedI64RegPair'
      // is true, so we just do 32-bits operations on it under memory64.
      DCHECK_GE(kMaxUInt32, offset);
      __ LoadConstant(effective_offset,
                      WasmValue(static_cast<uint32_t>(offset)));
      if (index != no_reg) {
        __ emit_i32_add(effective_offset.gp(), effective_offset.gp(), index);
      }
    }

    // Get a register to hold the stack slot for MemoryTracingInfo.
    LiftoffRegister info = pinned.set(__ GetUnusedRegister(kGpReg, pinned));
    // Allocate stack slot for MemoryTracingInfo.
    __ AllocateStackSlot(info.gp(), sizeof(MemoryTracingInfo));

    // Reuse the {effective_offset} register for all information to be stored in
    // the MemoryTracingInfo struct.
    LiftoffRegister data = effective_offset;

    // Now store all information into the MemoryTracingInfo struct.
    if (kSystemPointerSize == 8 && !memory.is_memory64()) {
      // Zero-extend the effective offset to u64.
      CHECK(__ emit_type_conversion(kExprI64UConvertI32, data, effective_offset,
                                    nullptr));
    }
    __ Store(
        info.gp(), no_reg, offsetof(MemoryTracingInfo, offset), data,
        kSystemPointerSize == 8 ? StoreType::kI64Store : StoreType::kI32Store,
        pinned);
    __ LoadConstant(data, WasmValue(mem_index));
    __ Store(info.gp(), no_reg, offsetof(MemoryTracingInfo, mem_index), data,
             StoreType::kI32Store, pinned);
    __ LoadConstant(data, WasmValue(is_store ? 1 : 0));
    __ Store(info.gp(), no_reg, offsetof(MemoryTracingInfo, is_store), data,
             StoreType::kI32Store8, pinned);
    __ LoadConstant(data, WasmValue(static_cast<int>(rep)));
    __ Store(info.gp(), no_reg, offsetof(MemoryTracingInfo, mem_rep), data,
             StoreType::kI32Store8, pinned);

    WasmTraceMemoryDescriptor descriptor;
    DCHECK_EQ(0, descriptor.GetStackParameterCount());
    DCHECK_EQ(1, descriptor.GetRegisterParameterCount());
    Register param_reg = WasmTraceMemoryDescriptor::GetRegisterParameter(0);
    if (info.gp() != param_reg) {
      __ Move(param_reg, info.gp(), kIntPtrKind);
    }

    __ CallBuiltin(Builtin::kWasmTraceMemory);
    RecordCallSourcePosition(position, IsStatement::kNo);
    DefineSafepoint();

    __ DeallocateStackSlot(sizeof(MemoryTracingInfo));
  }

  bool IndexStaticallyInBounds(const WasmMemory* memory,
                               const VarState& index_slot, int access_size,
                               uintptr_t* offset) {
    if (!index_slot.is_const()) return false;

    // memory64: Sign-extend to restore the original index value.
    // memory32: Zero-extend the 32 bit value.
    const uintptr_t index =
        memory->is_memory64()
            ? static_cast<uintptr_t>(intptr_t{index_slot.i32_const()})
            : uintptr_t{static_cast<uint32_t>(index_slot.i32_const())};
    const uintptr_t effective_offset = index + *offset;

    if (effective_offset < index  // overflow
        || !base::IsInBounds<uintptr_t>(effective_offset, access_size,
                                        memory->min_memory_size)) {
      return false;
    }

    *offset = effective_offset;
    return true;
  }

  bool IndexStaticallyInBoundsAndAligned(const WasmMemory* memory,
                                         const VarState& index_slot,
                                         int access_size, uintptr_t* offset) {
    uintptr_t new_offset = *offset;
    if (IndexStaticallyInBounds(memory, index_slot, access_size, &new_offset) &&
        IsAligned(new_offset, access_size)) {
      *offset = new_offset;
      return true;
    }
    return false;
  }

  V8_INLINE Register GetMemoryStart(int memory_index, LiftoffRegList pinned) {
#ifdef DEBUG
    DCHECK_IMPLIES(debug_loop_depth_ > 0 && hints_.is_valid() &&
                       !hints_.has_calls_in_loop(),
                   hints_.has_mem_access_in_loop());
#endif
    if (memory_index == __ cache_state()->cached_mem_index) {
      Register memory_start = __ cache_state()->cached_mem_start;
      DCHECK_NE(no_reg, memory_start);
      return memory_start;
    }
    return GetMemoryStart_Slow(memory_index, pinned);
  }

  V8_NOINLINE V8_PRESERVE_MOST Register
  GetMemoryStart_Slow(int memory_index, LiftoffRegList pinned) {
    // This method should only be called if we cannot use the cached memory
    // start.
    DCHECK_NE(memory_index, __ cache_state()->cached_mem_index);
    __ cache_state()->ClearCachedMemStartRegister();
    SCOPED_CODE_COMMENT("load memory start");
    Register memory_start = __ GetUnusedRegister(kGpReg, pinned).gp();
    Register instance_data = LoadInstanceIntoRegister(pinned, memory_start);
    __ LoadMemoryStart(memory_start, instance_data, memory_index);
    __ cache_state()->SetMemStartCacheRegister(memory_start, memory_index);
    return memory_start;
  }

  void LoadMem(FullDecoder* decoder, LoadType type,
               const MemoryAccessImmediate& imm, const Value& index_val,
               Value* result) {
    DCHECK_EQ(type.value_type().kind(), result->type.kind());
    bool needs_f16_to_f32_conv = false;
    if (type.value() == LoadType::kF32LoadF16 &&
        !asm_.supports_f16_mem_access()) {
      needs_f16_to_f32_conv = true;
      type = LoadType::kI32Load16U;
    }
    ValueKind kind = type.value_type().kind();
    if (!CheckSupportedType(decoder, kind, "load")) return;

    uintptr_t offset = imm.offset;
    Register index = no_reg;
    RegClass rc = reg_class_for(kind);

    // Only look at the slot, do not pop it yet (will happen in PopToRegister
    // below, if this is not a statically-in-bounds index).
    auto& index_slot = __ cache_state()->stack_state.back();
    DCHECK_EQ(index_val.type.kind(), index_slot.kind());
    bool i64_offset = imm.memory->is_memory64();
    DCHECK_EQ(i64_offset ? kI64 : kI32, index_slot.kind());
    std::optional<LiftoffRegister> value;
    if (IndexStaticallyInBounds(imm.memory, index_slot, type.size(), &offset)) {
      __ cache_state()->stack_state.pop_back();
      SCOPED_CODE_COMMENT("load from memory (constant offset)");
      LiftoffRegList pinned;
      Register mem = pinned.set(GetMemoryStart(imm.mem_index, pinned));
      value = pinned.set(__ GetUnusedRegister(rc, pinned));
      __ Load(*value, mem, no_reg, offset, type, nullptr, true, i64_offset);
    } else {
      LiftoffRegister full_index = __ PopToRegister();
      index =
          BoundsCheckMem(decoder, imm.memory, type.size(), offset, full_index,
                         {}, kDontForceCheck, kDontCheckAlignment);

      SCOPED_CODE_COMMENT("load from memory");
      LiftoffRegList pinned{index};

      // Load the memory start address only now to reduce register pressure
      // (important on ia32).
      Register mem = pinned.set(GetMemoryStart(imm.mem_index, pinned));
      value = pinned.set(__ GetUnusedRegister(rc, pinned));

      uint32_t trapping_load_pc = 0;
      __ Load(*value, mem, index, offset, type, &trapping_load_pc, true,
              i64_offset);
      if (imm.memory->bounds_checks == kTrapHandler) {
        RegisterTrappingInstruction(decoder, trapping_load_pc);
      }
    }

    if (needs_f16_to_f32_conv) {
      if (V8_UNLIKELY(v8_flags.trace_wasm_memory)) {
        // Trace before the C conversion call clobbers `index`, pushing `value`
        // so TraceMemoryOperation's SpillAllRegisters preserves it.
        __ PushRegister(kind, *value);
        TraceMemoryOperation(false, imm.mem_index,
                             type.mem_type().representation(), index, offset,
                             decoder->position());
        value = __ PopToRegister();
      }
      LiftoffRegister dst = __ GetUnusedRegister(kFpReg, {});
      auto conv_ref = ExternalReference::wasm_float16_to_float32();
      GenerateCCallWithStackBuffer(&dst, kVoid, kF32,
                                   {VarState{kI16, *value, 0}}, conv_ref);
      __ PushRegister(kF32, dst);
    } else {
      __ PushRegister(kind, *value);
      if (V8_UNLIKELY(v8_flags.trace_wasm_memory)) {
        TraceMemoryOperation(false, imm.mem_index,
                             type.mem_type().representation(), index, offset,
                             decoder->position());
      }
    }
  }

  void LoadTransform(FullDecoder* decoder, LoadType type,
                     LoadTransformationKind transform,
                     const MemoryAccessImmediate& imm, const Value& index_val,
                     Value* result) {
    CHECK(CheckSupportedType(decoder, kS128, "LoadTransform"));

    LiftoffRegister full_index = __ PopToRegister();
    // For load splats and load zero, LoadType is the size of the load, and for
    // load extends, LoadType is the size of the lane, and it always loads 8
    // bytes.
    uint32_t access_size =
        transform == LoadTransformationKind::kExtend ? 8 : type.size();
    Register index =
        BoundsCheckMem(decoder, imm.memory, access_size, imm.offset, full_index,
                       {}, kDontForceCheck, kDontCheckAlignment);

    uintptr_t offset = imm.offset;
    LiftoffRegList pinned{index};
    CODE_COMMENT("load with transformation");
    Register addr = GetMemoryStart(imm.mem_index, pinned);
    LiftoffRegister value = __ GetUnusedRegister(reg_class_for(kS128), {});
    uint32_t trapping_load_pc = 0;
    bool i64_offset = imm.memory->is_memory64();
    __ LoadTransform(value, addr, index, offset, type, transform,
                     &trapping_load_pc, i64_offset);

    if (imm.memory->bounds_checks == kTrapHandler) {
      RegisterTrappingInstruction(decoder, trapping_load_pc);
    }
    __ PushRegister(kS128, value);

    if (V8_UNLIKELY(v8_flags.trace_wasm_memory)) {
      // Again load extend is different.
      MachineRepresentation mem_rep =
          transform == LoadTransformationKind::kExtend
              ? MachineRepresentation::kWord64
              : type.mem_type().representation();
      TraceMemoryOperation(false, imm.mem_index, mem_rep, index, offset,
                           decoder->position());
    }
  }

  void LoadLane(FullDecoder* decoder, LoadType type, const Value& _value,
                const Value& _index, const MemoryAccessImmediate& imm,
                const uint8_t laneidx, Value* _result) {
    if (!CheckSupportedType(decoder, kS128, "LoadLane")) {
      return;
    }

    LiftoffRegList pinned;
    LiftoffRegister value = pinned.set(__ PopToRegister());
    LiftoffRegister full_index = __ PopToRegister();
    Register index =
        BoundsCheckMem(decoder, imm.memory, type.size(), imm.offset, full_index,
                       pinned, kDontForceCheck, kDontCheckAlignment);

    bool i64_offset = imm.memory->is_memory64();
    DCHECK_EQ(i64_offset ? kI64 : kI32, _index.type.kind());

    uintptr_t offset = imm.offset;
    pinned.set(index);
    CODE_COMMENT("load lane");
    Register addr = GetMemoryStart(imm.mem_index, pinned);
    LiftoffRegister result = __ GetUnusedRegister(reg_class_for(kS128), {});
    uint32_t trapping_load_pc = 0;
    __ LoadLane(result, value, addr, index, offset, type, laneidx,
                &trapping_load_pc, i64_offset);
    if (imm.memory->bounds_checks == kTrapHandler) {
      RegisterTrappingInstruction(decoder, trapping_load_pc);
    }

    __ PushRegister(kS128, result);

    if (V8_UNLIKELY(v8_flags.trace_wasm_memory)) {
      TraceMemoryOperation(false, imm.mem_index,
                           type.mem_type().representation(), index, offset,
                           decoder->position());
    }
  }

  void StoreMem(FullDecoder* decoder, StoreType type,
                const MemoryAccessImmediate& imm, const Value& index_val,
                const Value& value_val) {
    ValueKind kind = type.value_type().kind();
    DCHECK_EQ(kind, value_val.type.kind());
    if (!CheckSupportedType(decoder, kind, "store")) return;

    LiftoffRegList pinned;
    // Where the architecture has an immediate store form, store an integer or
    // float constant directly instead of materializing it in a register first.
    // Liftoff keeps 64-bit constants as sign-extended 32-bit values.
    VarState value = __ PopVarState();
    if (!value.is_const() ||
        !LiftoffAssembler::CanStoreConst(type, value.i32_const())) {
      LiftoffRegister reg = pinned.set(__ LoadToRegister(value, pinned));
      value.MakeRegister(reg);
    }

    if (type.value() == StoreType::kF32StoreF16 &&
        !asm_.supports_f16_mem_access()) {
      type = StoreType::kI32Store16;
      // {value} was loaded into an FP register above, so it cannot alias with
      // {i16}.
      DCHECK_EQ(kF32, kind);
      DCHECK(value.is_reg());
      LiftoffRegister i16 = pinned.set(__ GetUnusedRegister(kGpReg, {}));
      auto conv_ref = ExternalReference::wasm_float32_to_float16();
      GenerateCCallWithStackBuffer(&i16, kVoid, kI16,
                                   {VarState{kF32, value.reg(), 0}}, conv_ref);
      value.MakeRegister(i16);
    }

    uintptr_t offset = imm.offset;
    Register index = no_reg;

    auto& index_slot = __ cache_state()->stack_state.back();
    DCHECK_EQ(index_val.type.kind(), index_slot.kind());
    bool i64_offset = imm.memory->is_memory64();
    DCHECK_EQ(i64_offset ? kI64 : kI32, index_val.type.kind());
    if (IndexStaticallyInBounds(imm.memory, index_slot, type.size(), &offset)) {
      __ cache_state()->stack_state.pop_back();
      SCOPED_CODE_COMMENT("store to memory (constant offset)");
      Register mem = pinned.set(GetMemoryStart(imm.mem_index, pinned));
      if (value.is_const()) {
        __ StoreConst(mem, no_reg, offset, value.i32_const(), type, nullptr,
                      i64_offset);
      } else {
        __ Store(mem, no_reg, offset, value.reg(), type, pinned, nullptr, true,
                 i64_offset);
      }
    } else {
      LiftoffRegister full_index = __ PopToRegister(pinned);
      ForceCheck force_check =
          (v8_flags.wasm_partial_oob_writes_are_noops || type.size() == 1)
              ? kDontForceCheck
              : kDoForceCheck;
      index =
          BoundsCheckMem(decoder, imm.memory, type.size(), imm.offset,
                         full_index, pinned, force_check, kDontCheckAlignment);

      pinned.set(index);
      SCOPED_CODE_COMMENT("store to memory");
      uint32_t trapping_store_pc = 0;
      // Load the memory start address only now to reduce register pressure
      // (important on ia32).
      Register mem = pinned.set(GetMemoryStart(imm.mem_index, pinned));
      LiftoffRegList outer_pinned;
      if (V8_UNLIKELY(v8_flags.trace_wasm_memory)) outer_pinned.set(index);
      if (value.is_const()) {
        __ StoreConst(mem, index, offset, value.i32_const(), type,
                      &trapping_store_pc, i64_offset);
      } else {
        __ Store(mem, index, offset, value.reg(), type, outer_pinned,
                 &trapping_store_pc, true, i64_offset);
      }
      if (imm.memory->bounds_checks == kTrapHandler) {
        RegisterTrappingInstruction(decoder, trapping_store_pc);
      }
    }

    if (V8_UNLIKELY(v8_flags.trace_wasm_memory)) {
      TraceMemoryOperation(true, imm.mem_index, type.mem_rep(), index, offset,
                           decoder->position());
    }
  }

  void StoreLane(FullDecoder* decoder, StoreType type,
                 const MemoryAccessImmediate& imm, const Value& _index,
                 const Value& _value, const uint8_t lane) {
    if (!CheckSupportedType(decoder, kS128, "StoreLane")) return;
    LiftoffRegList pinned;
    LiftoffRegister value = pinned.set(__ PopToRegister());
    LiftoffRegister full_index = __ PopToRegister(pinned);
    ForceCheck force_check =
        (v8_flags.wasm_partial_oob_writes_are_noops || type.size() == 1)
            ? kDontForceCheck
            : kDoForceCheck;
    Register index =
        BoundsCheckMem(decoder, imm.memory, type.size(), imm.offset, full_index,
                       pinned, force_check, kDontCheckAlignment);

    bool i64_offset = imm.memory->is_memory64();
    DCHECK_EQ(i64_offset ? kI64 : kI32, _index.type.kind());

    uintptr_t offset = imm.offset;
    pinned.set(index);
    CODE_COMMENT("store lane to memory");
    Register addr = pinned.set(GetMemoryStart(imm.mem_index, pinned));
    uint32_t trapping_store_pc = 0;
    __ StoreLane(addr, index, offset, value, type, lane, &trapping_store_pc,
                 i64_offset);
    if (imm.memory->bounds_checks == kTrapHandler) {
      RegisterTrappingInstruction(decoder, trapping_store_pc);
    }
    if (V8_UNLIKELY(v8_flags.trace_wasm_memory)) {
      TraceMemoryOperation(true, imm.mem_index, type.mem_rep(), index, offset,
                           decoder->position());
    }
  }

  void CurrentMemoryPages(FullDecoder* /* decoder */,
                          const MemoryIndexImmediate& imm,
                          Value* /* result */) {
    LiftoffRegList pinned;
    LiftoffRegister mem_size = pinned.set(__ GetUnusedRegister(kGpReg, pinned));
    if (imm.index == 0) {
      LOAD_INSTANCE_FIELD(mem_size.gp(), Memory0SizeOrAddress,
                          kSystemPointerSize, pinned);
    } else {
      LOAD_PROTECTED_PTR_INSTANCE_FIELD(mem_size.gp(), MemoryBasesAndSizes,
                                        pinned);
      int buffer_offset = OFFSET_OF_DATA_START(ByteArray) - kHeapObjectTag +
                          kSystemPointerSize * (imm.index * 2 + 1);
      __ LoadFullPointer(mem_size.gp(), mem_size.gp(), buffer_offset);
    }
    if (imm.memory->is_shared) {
      // The Wasm spec requires memory.size to be atomic seq_cst for shared
      // memory. mem_size holds the address of BackingStore::byte_length_.
      LoadType load_type =
          kSystemPointerSize == 8 ? LoadType::kI64Load : LoadType::kI32Load;
      __ AtomicLoad(mem_size, mem_size.gp(), no_reg, 0, load_type, nullptr,
                    AtomicMemoryOrder::kSeqCst, pinned, false,
                    LiftoffAssembler::kNative);
    }
    // Convert bytes to pages.
    __ emit_ptrsize_shri(mem_size.gp(), mem_size.gp(), kWasmPageSizeLog2);
    if (imm.memory->is_memory64() && kNeedI64RegPair) {
      LiftoffRegister high_word =
          __ GetUnusedRegister(kGpReg, LiftoffRegList{mem_size});
      // The high word is always 0 on 32-bit systems.
      __ LoadConstant(high_word, WasmValue{uint32_t{0}});
      mem_size = LiftoffRegister::ForPair(mem_size.gp(), high_word.gp());
    }
    __ PushRegister(imm.memory->is_memory64() ? kI64 : kI32, mem_size);
  }

  void MemoryGrow(FullDecoder* decoder, const MemoryIndexImmediate& imm,
                  const Value& value, Value* result_val) {
    // Pop the input, then spill all cache registers to make the runtime call.
    LiftoffRegList pinned;
    LiftoffRegister num_pages = pinned.set(__ PopToRegister());
    FuzzerChargeSteps(decoder, num_pages,
                      imm.memory->is_memory64() ? kI64 : kI32, pinned);
    __ SpillAllRegisters();

    LiftoffRegister result = pinned.set(__ GetUnusedRegister(kGpReg, pinned));

    Label done;

    if (imm.memory->is_memory64()) {
      // If the high word is not 0, this will always fail (would grow by
      // >=256TB). The int32_t value will be sign-extended below.
      __ LoadConstant(result, WasmValue(int32_t{-1}));
      if (kNeedI64RegPair) {
        FREEZE_STATE(all_spilled_anyway);
        __ emit_cond_jump(kNotEqual, &done, kI32, num_pages.high_gp(), no_reg,
                          all_spilled_anyway);
        num_pages = num_pages.low();
      } else {
        LiftoffRegister high_word = __ GetUnusedRegister(kGpReg, pinned);
        __ emit_i64_shri(high_word, num_pages, 32);
        FREEZE_STATE(all_spilled_anyway);
        __ emit_cond_jump(kNotEqual, &done, kI32, high_word.gp(), no_reg,
                          all_spilled_anyway);
      }
    }

    WasmMemoryGrowDescriptor descriptor;
    DCHECK_EQ(0, descriptor.GetStackParameterCount());
    DCHECK_EQ(2, descriptor.GetRegisterParameterCount());
    DCHECK_EQ(machine_type(kI32), descriptor.GetParameterType(0));
    DCHECK_EQ(machine_type(kI32), descriptor.GetParameterType(1));

    Register num_pages_param_reg =
        WasmMemoryGrowDescriptor::GetRegisterParameter(1);
    if (num_pages.gp() != num_pages_param_reg) {
      __ Move(num_pages_param_reg, num_pages.gp(), kI32);
    }

    // Load the constant after potentially moving the {num_pages} register to
    // avoid overwriting it.
    Register mem_index_param_reg =
        WasmMemoryGrowDescriptor::GetRegisterParameter(0);
    __ LoadConstant(LiftoffRegister{mem_index_param_reg}, WasmValue(imm.index));

    __ CallBuiltin(Builtin::kWasmMemoryGrow);
    RecordCallSourcePosition(decoder->position());
    DefineSafepoint();
    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);
    MaybeOSR();

    if (kReturnRegister0 != result.gp()) {
      __ Move(result.gp(), kReturnRegister0, kI32);
    }

    __ bind(&done);

    // Note: The called runtime function will update the
    // {WasmEngine::had_nondeterminism_} flag if growing failed
    // nondeterministically. So we do not have to handle this here by looking at
    // the return value.

    if (imm.memory->is_memory64()) {
      LiftoffRegister result64 = result;
      if (kNeedI64RegPair) result64 = __ GetUnusedRegister(kGpRegPair, pinned);
      __ emit_type_conversion(kExprI64SConvertI32, result64, result, nullptr);
      __ PushRegister(kI64, result64);
    } else {
      __ PushRegister(kI32, result);
    }
  }

  base::UniqueArray<ValueType> GetStackValueTypesForDebugging(
      FullDecoder* decoder) {
    DCHECK(for_debugging_);
    auto stack_value_types =
        base::UniqueArray<ValueType>::NewForOverwrite(decoder->stack_size());

    int depth = 0;
    for (ValueType& type : base::Reversed(stack_value_types)) {
      type = decoder->stack_value(++depth)->type;
    }
    return stack_value_types;
  }

  base::UniqueArray<DebugSideTable::Entry::Value>
  GetCurrentDebugSideTableEntries(
      FullDecoder* decoder,
      DebugSideTableBuilder::AssumeSpilling assume_spilling) {
    auto& stack_state = __ cache_state()->stack_state;

#ifdef DEBUG
    // For value types, we use the cached {stack_value_types_for_debugging_}
    // vector (gathered in {NextInstruction}). This still includes call
    // arguments, which Liftoff has already popped at this point. Hence the size
    // of this vector can be larger than the Liftoff stack size. Just ignore
    // that and use the lower part only.
    size_t expected_value_stack_size =
        stack_state.size() - num_exceptions_ - __ num_locals();
    DCHECK_LE(expected_value_stack_size,
              stack_value_types_for_debugging_.size());
#endif

    auto values =
        base::UniqueArray<DebugSideTable::Entry::Value>::NewForOverwrite(
            stack_state.size());

    int index = 0;
    ValueType* stack_value_type_ptr = stack_value_types_for_debugging_.begin();
    // Iterate the operand stack control block by control block, so that we can
    // handle the implicit exception value for try blocks.
    for (int j = decoder->control_depth() - 1; j >= 0; j--) {
      Control* control = decoder->control_at(j);
      Control* next_control = j > 0 ? decoder->control_at(j - 1) : nullptr;
      int end_index = next_control
                          ? next_control->stack_depth + __ num_locals() +
                                next_control->num_exceptions
                          : __ cache_state()->stack_height();
      bool exception_on_stack =
          control->is_try_catch() || control->is_try_catchall();
      for (; index < end_index; ++index) {
        const LiftoffVarState& slot = stack_state[index];
        DebugSideTable::Entry::Value& value = values[index];
        value.module = decoder->module_;
        value.index = index;
        if (exception_on_stack) {
          value.type = kWasmAnyRef.AsNonNull();
          exception_on_stack = false;
        } else if (index < static_cast<int>(__ num_locals())) {
          value.type = decoder->local_type(index);
        } else {
          DCHECK_LT(stack_value_type_ptr,
                    stack_value_types_for_debugging_.end());
          value.type = *stack_value_type_ptr++;
        }
        DCHECK(CompatibleStackSlotTypes(slot.kind(), value.type.kind()));
        switch (slot.loc()) {
          case kIntConst:
            value.storage = DebugSideTable::Entry::kConstant;
            value.i32_const = slot.i32_const();
            break;
          case kRegister:
            DCHECK_NE(DebugSideTableBuilder::kDidSpill, assume_spilling);
            if (assume_spilling == DebugSideTableBuilder::kAllowRegisters) {
              value.storage = DebugSideTable::Entry::kRegister;
              value.reg_code = slot.reg().liftoff_code();
              break;
            }
            DCHECK_EQ(DebugSideTableBuilder::kAssumeSpilling, assume_spilling);
            [[fallthrough]];
          case kStack:
            value.storage = DebugSideTable::Entry::kStack;
            value.stack_offset = slot.offset();
            break;
        }
      }
    }
    DCHECK_EQ(values.size(), index);
    DCHECK_EQ(
        stack_value_types_for_debugging_.data() + expected_value_stack_size,
        stack_value_type_ptr);
    return values;
  }

  // Call this after emitting a runtime call that can show up in a stack trace
  // (e.g. because it can trap).
  void RegisterDebugSideTableEntry(
      FullDecoder* decoder,
      DebugSideTableBuilder::AssumeSpilling assume_spilling) {
    if (V8_LIKELY(!debug_sidetable_builder_)) return;
    debug_sidetable_builder_->NewEntry(
        __ pc_offset_for_safepoint(),
        GetCurrentDebugSideTableEntries(decoder, assume_spilling).as_span());
  }

  DebugSideTableBuilder::EntryBuilder* RegisterOOLDebugSideTableEntry(
      FullDecoder* decoder, DebugSideTableBuilder::AssumeSpilling spilling) {
    if (V8_LIKELY(!debug_sidetable_builder_)) return nullptr;
    return debug_sidetable_builder_->NewOOLEntry(
        GetCurrentDebugSideTableEntries(decoder, spilling).as_span());
  }

  void CallDirect(FullDecoder* decoder, const CallFunctionImmediate& imm,
                  const Value args[], Value[]) {
    CallDirect(decoder, imm, args, nullptr, CallJumpMode::kCall);

    if (prototype_setup_end_ != nullptr) {
      DCHECK_EQ(prototype_setup_end_->pc, decoder->pc());
      DCHECK_EQ(0, imm.sig->return_count());

      // Emit the end merge of the if/else split we materialized.
      SCOPED_CODE_COMMENT("End merge of optimized prototype setup");
      __ MergeFullStackWith(prototype_setup_end_->state);
      __ cache_state()->Steal(prototype_setup_end_->state);
      __ bind(prototype_setup_end_->label.get());

      prototype_setup_end_ = nullptr;  // Done with this sequence.
    }
  }

  void CallIndirect(FullDecoder* decoder, const Value& index_val,
                    const CallIndirectImmediate& imm, const Value args[],
                    Value returns[]) {
    CallIndirectImpl(decoder, imm, CallJumpMode::kCall);
  }

  void CallRef(FullDecoder* decoder, const Value& func_ref,
               const FunctionSig* sig, const Value args[], Value returns[]) {
    CallRefImpl(decoder, func_ref.type, sig, CallJumpMode::kCall);
  }

  void ReturnCall(FullDecoder* decoder, const CallFunctionImmediate& imm,
                  const Value args[]) {
    TierupCheckOnTailCall(decoder);
    CallDirect(decoder, imm, args, nullptr, CallJumpMode::kTailCall);
  }

  void ReturnCallIndirect(FullDecoder* decoder, const Value& index_val,
                          const CallIndirectImmediate& imm,
                          const Value args[]) {
    TierupCheckOnTailCall(decoder);
    CallIndirectImpl(decoder, imm, CallJumpMode::kTailCall);
  }

  void ReturnCallRef(FullDecoder* decoder, const Value& func_ref,
                     const FunctionSig* sig, const Value args[]) {
    TierupCheckOnTailCall(decoder);
    CallRefImpl(decoder, func_ref.type, sig, CallJumpMode::kTailCall);
  }

  void BrOnNull(FullDecoder* decoder, const Value& ref_object, uint32_t depth,
                bool pass_null_along_branch,
                Value* /* result_on_fallthrough */) {
    // Avoid having sequences of branches do duplicate work.
    if (depth != decoder->control_depth() - 1) {
      __ PrepareForBranch(decoder->control_at(depth)->br_merge()->arity, {},
                          LiftoffAssembler::kIncludeLocals);
    }

    Label cont_false;
    LiftoffRegList pinned;
    LiftoffRegister ref =
        pinned.set(pass_null_along_branch ? __ PeekToRegister(0, pinned)
                                          : __ PopToRegister(pinned));
    Register null = pinned.set(__ GetUnusedRegister(kGpReg, pinned)).gp();
    LoadNullValueForCompare(null, pinned, ref_object.type);
    {
      FREEZE_STATE(frozen);
      __ emit_cond_jump(kNotEqual, &cont_false, ref_object.type.kind(),
                        ref.gp(), null, frozen);
      BrOrRet(decoder, depth);
    }
    __ bind(&cont_false);
    if (!pass_null_along_branch) {
      // We popped the value earlier, must push it back now.
      __ PushRegister(kRef, ref);
    }
  }

  void BrOnNonNull(FullDecoder* decoder, const Value& ref_object,
                   Value* /* result */, uint32_t depth,
                   bool drop_null_on_fallthrough) {
    // Avoid having sequences of branches do duplicate work.
    if (depth != decoder->control_depth() - 1) {
      __ PrepareForBranch(decoder->control_at(depth)->br_merge()->arity, {},
                          LiftoffAssembler::kIncludeLocals);
    }

    Label cont_false;
    LiftoffRegList pinned;
    LiftoffRegister ref = pinned.set(__ PeekToRegister(0, pinned));

    Register null = pinned.set(__ GetUnusedRegister(kGpReg, pinned)).gp();
    LoadNullValueForCompare(null, pinned, ref_object.type);
    {
      FREEZE_STATE(frozen);
      __ emit_cond_jump(kEqual, &cont_false, ref_object.type.kind(), ref.gp(),
                        null, frozen);

      BrOrRet(decoder, depth);
    }
    // Drop the reference if we are not branching.
    if (drop_null_on_fallthrough) __ DropValues(1);
    __ bind(&cont_false);
  }

  template <ValueKind src_kind, ValueKind result_kind,
            ValueKind result_lane_kind = kVoid, typename EmitFn,
            typename... ExtraArgs>
  void EmitTerOp(EmitFn fn, LiftoffRegister dst, LiftoffRegister src1,
                 LiftoffRegister src2, LiftoffRegister src3,
                 ExtraArgs... extra_args) {
    CallEmitFn(fn, dst, src1, src2, src3, extra_args...);
    __ PushRegister(result_kind, dst);
  }

  template <ValueKind src_kind, ValueKind result_kind,
            ValueKind result_lane_kind = kVoid, typename EmitFn>
  void EmitTerOp(EmitFn fn) {
    LiftoffRegister src3 = __ PopToRegister();
    LiftoffRegister src2 = __ PopToRegister(LiftoffRegList{src3});
    LiftoffRegister src1 = __ PopToRegister(LiftoffRegList{src3, src2});
    static constexpr RegClass result_rc = reg_class_for(result_kind);
    // Reusing src1 and src2 will complicate codegen for select for some
    // backend, so we allow only reusing src3 (the mask), and pin src1 and src2.
    // Additionally, only reuse src3 if it does not alias src1/src2,
    // otherwise dst will also alias it src1/src2.
    LiftoffRegister dst =
        (src2 == src3 || src1 == src3)
            ? __ GetUnusedRegister(result_rc, LiftoffRegList{src1, src2})
            : __ GetUnusedRegister(result_rc, {src3},
                                   LiftoffRegList{src1, src2});
    EmitTerOp<src_kind, result_kind, result_lane_kind, EmitFn>(fn, dst, src1,
                                                               src2, src3);
  }

  void EmitRelaxedLaneSelect(int lane_width) {
    DCHECK(lane_width == 8 || lane_width == 32 || lane_width == 64);
#if defined(V8_TARGET_ARCH_IA32) || defined(V8_TARGET_ARCH_X64)
    if (!CpuFeatures::IsSupported(AVX)) {
#if defined(V8_TARGET_ARCH_IA32)
      // On ia32 xmm0 is not a cached register.
      LiftoffRegister mask = LiftoffRegister::from_uncached(xmm0);
#else
      LiftoffRegister mask(xmm0);
#endif
      __ PopToFixedRegister(mask);
      LiftoffRegister src2 = __ PopToModifiableRegister(LiftoffRegList{mask});
      LiftoffRegister src1 = __ PopToRegister(LiftoffRegList{src2, mask});
      EmitTerOp<kS128, kS128>(&LiftoffAssembler::emit_s128_relaxed_laneselect,
                              src2, src1, src2, mask, lane_width);
      return;
    }
#endif
    LiftoffRegList pinned;
    LiftoffRegister mask = pinned.set(__ PopToRegister(pinned));
    LiftoffRegister src2 = pinned.set(__ PopToRegister(pinned));
    LiftoffRegister src1 = pinned.set(__ PopToRegister(pinned));
    LiftoffRegister dst =
        __ GetUnusedRegister(reg_class_for(kS128), {}, pinned);
    EmitTerOp<kS128, kS128>(&LiftoffAssembler::emit_s128_relaxed_laneselect,
                            dst, src1, src2, mask, lane_width);
  }

  template <typename EmitFn, typename EmitFnImm>
  void EmitSimdShiftOp(EmitFn fn, EmitFnImm fnImm) {
    static constexpr RegClass result_rc = reg_class_for(kS128);

    VarState rhs_slot = __ cache_state()->stack_state.back();
    // Check if the RHS is an immediate.
    if (rhs_slot.is_const()) {
      __ cache_state()->stack_state.pop_back();
      int32_t imm = rhs_slot.i32_const();

      LiftoffRegister operand = __ PopToRegister();
      LiftoffRegister dst = __ GetUnusedRegister(result_rc, {operand}, {});

      CallEmitFn(fnImm, dst, operand, imm);
      __ PushRegister(kS128, dst);
    } else {
      LiftoffRegister count = __ PopToRegister();
      LiftoffRegister operand = __ PopToRegister();
      LiftoffRegister dst = __ GetUnusedRegister(result_rc, {operand}, {});

      CallEmitFn(fn, dst, operand, count);
      __ PushRegister(kS128, dst);
    }
  }

  template <ValueKind result_lane_kind>
  void EmitSimdFloatRoundingOpWithCFallback(
      bool (LiftoffAssembler::*emit_fn)(LiftoffRegister, LiftoffRegister),
      ExternalReference (*ext_ref)()) {
    static constexpr RegClass rc = reg_class_for(kS128);
    LiftoffRegister src = __ PopToRegister();
    LiftoffRegister dst = __ GetUnusedRegister(rc, {src}, {});
    if (!(asm_.*emit_fn)(dst, src)) {
      // Return v128 via stack for ARM.
      GenerateCCallWithStackBuffer(&dst, kVoid, kS128,
                                   {VarState{kS128, src, 0}}, ext_ref());
    }
    __ PushRegister(kS128, dst);
  }

  template <ValueKind result_lane_kind, bool swap_lhs_rhs = false>
  void EmitSimdFloatBinOpWithCFallback(
      bool (LiftoffAssembler::*emit_fn)(LiftoffRegister, LiftoffRegister,
                                        LiftoffRegister),
      ExternalReference (*ext_ref)()) {
    static constexpr RegClass rc = reg_class_for(kS128);
    LiftoffRegister src2 = __ PopToRegister();
    LiftoffRegister src1 = __ PopToRegister(LiftoffRegList{src2});
    LiftoffRegister dst = __ GetUnusedRegister(rc, {src1, src2}, {});

    if (swap_lhs_rhs) std::swap(src1, src2);

    if (!(asm_.*emit_fn)(dst, src1, src2)) {
      // Return v128 via stack for ARM.
      GenerateCCallWithStackBuffer(
          &dst, kVoid, kS128,
          {VarState{kS128, src1, 0}, VarState{kS128, src2, 0}}, ext_ref());
    }
    __ PushRegister(kS128, dst);
  }

  template <ValueKind result_lane_kind, typename EmitFn>
  void EmitSimdFmaOp(EmitFn emit_fn) {
    LiftoffRegList pinned;
    LiftoffRegister src3 = pinned.set(__ PopToRegister(pinned));
    LiftoffRegister src2 = pinned.set(__ PopToRegister(pinned));
    LiftoffRegister src1 = pinned.set(__ PopToRegister(pinned));
    RegClass dst_rc = reg_class_for(kS128);
    LiftoffRegister dst = __ GetUnusedRegister(dst_rc, {});
    (asm_.*emit_fn)(dst, src1, src2, src3);
    __ PushRegister(kS128, dst);
  }

  template <ValueKind result_lane_kind, typename EmitFn>
  void EmitSimdFmaOpWithCFallback(EmitFn emit_fn,
                                  ExternalReference (*ext_ref)()) {
    LiftoffRegList pinned;
    LiftoffRegister src3 = pinned.set(__ PopToRegister(pinned));
    LiftoffRegister src2 = pinned.set(__ PopToRegister(pinned));
    LiftoffRegister src1 = pinned.set(__ PopToRegister(pinned));
    static constexpr RegClass dst_rc = reg_class_for(kS128);
    LiftoffRegister dst = __ GetUnusedRegister(dst_rc, {});
    if (!(asm_.*emit_fn)(dst, src1, src2, src3)) {
      // Return v128 via stack for ARM.
      GenerateCCallWithStackBuffer(
          &dst, kVoid, kS128,
          {VarState{kS128, src1, 0}, VarState{kS128, src2, 0},
           VarState{kS128, src3, 0}},
          ext_ref());
    }
    __ PushRegister(kS128, dst);
  }

  void SimdOp(FullDecoder* decoder, WasmOpcode opcode, const Value* /* args */,
              Value* /* result */) {
    CHECK(CpuFeatures::SupportsSimd128());
    switch (opcode) {
      case wasm::kExprI8x16Swizzle:
        return EmitI8x16Swizzle(false);
      case wasm::kExprI8x16RelaxedSwizzle:
        return EmitI8x16Swizzle(true);
      case wasm::kExprI8x16Popcnt:
        return EmitUnOp<kS128, kS128>(&LiftoffAssembler::emit_i8x16_popcnt);
      case wasm::kExprI8x16Splat:
        return EmitUnOp<kI32, kS128>(&LiftoffAssembler::emit_i8x16_splat);
      case wasm::kExprI16x8Splat:
        return EmitUnOp<kI32, kS128>(&LiftoffAssembler::emit_i16x8_splat);
      case wasm::kExprI32x4Splat:
        return EmitUnOp<kI32, kS128>(&LiftoffAssembler::emit_i32x4_splat);
      case wasm::kExprI64x2Splat:
        return EmitUnOp<kI64, kS128>(&LiftoffAssembler::emit_i64x2_splat);
      case wasm::kExprF16x8Splat: {
        auto emit_with_c_fallback = [this](LiftoffRegister dst,
                                           LiftoffRegister src) {
          if (asm_.emit_f16x8_splat(dst, src)) return;
          LiftoffRegister value = __ GetUnusedRegister(kGpReg, {});
          auto conv_ref = ExternalReference::wasm_float32_to_float16();
          GenerateCCallWithStackBuffer(&value, kVoid, kI16,
                                       {VarState{kF32, src, 0}}, conv_ref);
          __ emit_i16x8_splat(dst, value);
        };
        return EmitUnOp<kF32, kS128>(emit_with_c_fallback);
      }
      case wasm::kExprF32x4Splat:
        return EmitUnOp<kF32, kS128, kF32>(&LiftoffAssembler::emit_f32x4_splat);
      case wasm::kExprF64x2Splat:
        return EmitUnOp<kF64, kS128, kF64>(&LiftoffAssembler::emit_f64x2_splat);
      case wasm::kExprI8x16Eq:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i8x16_eq);
      case wasm::kExprI8x16Ne:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i8x16_ne);
      case wasm::kExprI8x16LtS:
        return EmitBinOp<kS128, kS128, true>(
            &LiftoffAssembler::emit_i8x16_gt_s);
      case wasm::kExprI8x16LtU:
        return EmitBinOp<kS128, kS128, true>(
            &LiftoffAssembler::emit_i8x16_gt_u);
      case wasm::kExprI8x16GtS:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i8x16_gt_s);
      case wasm::kExprI8x16GtU:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i8x16_gt_u);
      case wasm::kExprI8x16LeS:
        return EmitBinOp<kS128, kS128, true>(
            &LiftoffAssembler::emit_i8x16_ge_s);
      case wasm::kExprI8x16LeU:
        return EmitBinOp<kS128, kS128, true>(
            &LiftoffAssembler::emit_i8x16_ge_u);
      case wasm::kExprI8x16GeS:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i8x16_ge_s);
      case wasm::kExprI8x16GeU:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i8x16_ge_u);
      case wasm::kExprI16x8Eq:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i16x8_eq);
      case wasm::kExprI16x8Ne:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i16x8_ne);
      case wasm::kExprI16x8LtS:
        return EmitBinOp<kS128, kS128, true>(
            &LiftoffAssembler::emit_i16x8_gt_s);
      case wasm::kExprI16x8LtU:
        return EmitBinOp<kS128, kS128, true>(
            &LiftoffAssembler::emit_i16x8_gt_u);
      case wasm::kExprI16x8GtS:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i16x8_gt_s);
      case wasm::kExprI16x8GtU:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i16x8_gt_u);
      case wasm::kExprI16x8LeS:
        return EmitBinOp<kS128, kS128, true>(
            &LiftoffAssembler::emit_i16x8_ge_s);
      case wasm::kExprI16x8LeU:
        return EmitBinOp<kS128, kS128, true>(
            &LiftoffAssembler::emit_i16x8_ge_u);
      case wasm::kExprI16x8GeS:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i16x8_ge_s);
      case wasm::kExprI16x8GeU:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i16x8_ge_u);
      case wasm::kExprI32x4Eq:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i32x4_eq);
      case wasm::kExprI32x4Ne:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i32x4_ne);
      case wasm::kExprI32x4LtS:
        return EmitBinOp<kS128, kS128, true>(
            &LiftoffAssembler::emit_i32x4_gt_s);
      case wasm::kExprI32x4LtU:
        return EmitBinOp<kS128, kS128, true>(
            &LiftoffAssembler::emit_i32x4_gt_u);
      case wasm::kExprI32x4GtS:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i32x4_gt_s);
      case wasm::kExprI32x4GtU:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i32x4_gt_u);
      case wasm::kExprI32x4LeS:
        return EmitBinOp<kS128, kS128, true>(
            &LiftoffAssembler::emit_i32x4_ge_s);
      case wasm::kExprI32x4LeU:
        return EmitBinOp<kS128, kS128, true>(
            &LiftoffAssembler::emit_i32x4_ge_u);
      case wasm::kExprI32x4GeS:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i32x4_ge_s);
      case wasm::kExprI32x4GeU:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i32x4_ge_u);
      case wasm::kExprI64x2Eq:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i64x2_eq);
      case wasm::kExprI64x2Ne:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i64x2_ne);
      case wasm::kExprI64x2LtS:
        return EmitBinOp<kS128, kS128, true>(
            &LiftoffAssembler::emit_i64x2_gt_s);
      case wasm::kExprI64x2GtS:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i64x2_gt_s);
      case wasm::kExprI64x2LeS:
        return EmitBinOp<kS128, kS128, true>(
            &LiftoffAssembler::emit_i64x2_ge_s);
      case wasm::kExprI64x2GeS:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i64x2_ge_s);
      case wasm::kExprF16x8Eq:
        return EmitSimdFloatBinOpWithCFallback<kI16>(
            &LiftoffAssembler::emit_f16x8_eq, ExternalReference::wasm_f16x8_eq);
      case wasm::kExprF16x8Ne:
        return EmitSimdFloatBinOpWithCFallback<kI16>(
            &LiftoffAssembler::emit_f16x8_ne, ExternalReference::wasm_f16x8_ne);
      case wasm::kExprF16x8Lt:
        return EmitSimdFloatBinOpWithCFallback<kI16>(
            &LiftoffAssembler::emit_f16x8_lt, ExternalReference::wasm_f16x8_lt);
      case wasm::kExprF16x8Gt:
        return EmitSimdFloatBinOpWithCFallback<kI16, true>(
            &LiftoffAssembler::emit_f16x8_lt, ExternalReference::wasm_f16x8_lt);
      case wasm::kExprF16x8Le:
        return EmitSimdFloatBinOpWithCFallback<kI16>(
            &LiftoffAssembler::emit_f16x8_le, ExternalReference::wasm_f16x8_le);
      case wasm::kExprF16x8Ge:
        return EmitSimdFloatBinOpWithCFallback<kI16, true>(
            &LiftoffAssembler::emit_f16x8_le, ExternalReference::wasm_f16x8_le);
      case wasm::kExprF32x4Eq:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_f32x4_eq);
      case wasm::kExprF32x4Ne:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_f32x4_ne);
      case wasm::kExprF32x4Lt:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_f32x4_lt);
      case wasm::kExprF32x4Gt:
        return EmitBinOp<kS128, kS128, true>(&LiftoffAssembler::emit_f32x4_lt);
      case wasm::kExprF32x4Le:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_f32x4_le);
      case wasm::kExprF32x4Ge:
        return EmitBinOp<kS128, kS128, true>(&LiftoffAssembler::emit_f32x4_le);
      case wasm::kExprF64x2Eq:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_f64x2_eq);
      case wasm::kExprF64x2Ne:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_f64x2_ne);
      case wasm::kExprF64x2Lt:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_f64x2_lt);
      case wasm::kExprF64x2Gt:
        return EmitBinOp<kS128, kS128, true>(&LiftoffAssembler::emit_f64x2_lt);
      case wasm::kExprF64x2Le:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_f64x2_le);
      case wasm::kExprF64x2Ge:
        return EmitBinOp<kS128, kS128, true>(&LiftoffAssembler::emit_f64x2_le);
      case wasm::kExprS128Not:
        return EmitUnOp<kS128, kS128>(&LiftoffAssembler::emit_s128_not);
      case wasm::kExprS128And:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_s128_and);
      case wasm::kExprS128Or:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_s128_or);
      case wasm::kExprS128Xor:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_s128_xor);
      case wasm::kExprS128Select:
        return EmitTerOp<kS128, kS128>(&LiftoffAssembler::emit_s128_select);
      case wasm::kExprI8x16Neg:
        return EmitUnOp<kS128, kS128>(&LiftoffAssembler::emit_i8x16_neg);
      case wasm::kExprV128AnyTrue:
        return EmitUnOp<kS128, kI32>(&LiftoffAssembler::emit_v128_anytrue);
      case wasm::kExprI8x16AllTrue:
        return EmitUnOp<kS128, kI32>(&LiftoffAssembler::emit_i8x16_alltrue);
      case wasm::kExprI8x16BitMask:
        return EmitUnOp<kS128, kI32>(&LiftoffAssembler::emit_i8x16_bitmask);
      case wasm::kExprI8x16Shl:
        return EmitSimdShiftOp(&LiftoffAssembler::emit_i8x16_shl,
                               &LiftoffAssembler::emit_i8x16_shli);
      case wasm::kExprI8x16ShrS:
        return EmitSimdShiftOp(&LiftoffAssembler::emit_i8x16_shr_s,
                               &LiftoffAssembler::emit_i8x16_shri_s);
      case wasm::kExprI8x16ShrU:
        return EmitSimdShiftOp(&LiftoffAssembler::emit_i8x16_shr_u,
                               &LiftoffAssembler::emit_i8x16_shri_u);
      case wasm::kExprI8x16Add:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i8x16_add);
      case wasm::kExprI8x16AddSatS:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i8x16_add_sat_s);
      case wasm::kExprI8x16AddSatU:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i8x16_add_sat_u);
      case wasm::kExprI8x16Sub:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i8x16_sub);
      case wasm::kExprI8x16SubSatS:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i8x16_sub_sat_s);
      case wasm::kExprI8x16SubSatU:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i8x16_sub_sat_u);
      case wasm::kExprI8x16MinS:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i8x16_min_s);
      case wasm::kExprI8x16MinU:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i8x16_min_u);
      case wasm::kExprI8x16MaxS:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i8x16_max_s);
      case wasm::kExprI8x16MaxU:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i8x16_max_u);
      case wasm::kExprI16x8Neg:
        return EmitUnOp<kS128, kS128>(&LiftoffAssembler::emit_i16x8_neg);
      case wasm::kExprI16x8AllTrue:
        return EmitUnOp<kS128, kI32>(&LiftoffAssembler::emit_i16x8_alltrue);
      case wasm::kExprI16x8BitMask:
        return EmitUnOp<kS128, kI32>(&LiftoffAssembler::emit_i16x8_bitmask);
      case wasm::kExprI16x8Shl:
        return EmitSimdShiftOp(&LiftoffAssembler::emit_i16x8_shl,
                               &LiftoffAssembler::emit_i16x8_shli);
      case wasm::kExprI16x8ShrS:
        return EmitSimdShiftOp(&LiftoffAssembler::emit_i16x8_shr_s,
                               &LiftoffAssembler::emit_i16x8_shri_s);
      case wasm::kExprI16x8ShrU:
        return EmitSimdShiftOp(&LiftoffAssembler::emit_i16x8_shr_u,
                               &LiftoffAssembler::emit_i16x8_shri_u);
      case wasm::kExprI16x8Add:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i16x8_add);
      case wasm::kExprI16x8AddSatS:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i16x8_add_sat_s);
      case wasm::kExprI16x8AddSatU:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i16x8_add_sat_u);
      case wasm::kExprI16x8Sub:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i16x8_sub);
      case wasm::kExprI16x8SubSatS:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i16x8_sub_sat_s);
      case wasm::kExprI16x8SubSatU:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i16x8_sub_sat_u);
      case wasm::kExprI16x8Mul:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i16x8_mul);
      case wasm::kExprI16x8MinS:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i16x8_min_s);
      case wasm::kExprI16x8MinU:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i16x8_min_u);
      case wasm::kExprI16x8MaxS:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i16x8_max_s);
      case wasm::kExprI16x8MaxU:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i16x8_max_u);
      case wasm::kExprI16x8ExtAddPairwiseI8x16S:
        return EmitUnOp<kS128, kS128>(
            &LiftoffAssembler::emit_i16x8_extadd_pairwise_i8x16_s);
      case wasm::kExprI16x8ExtAddPairwiseI8x16U:
        return EmitUnOp<kS128, kS128>(
            &LiftoffAssembler::emit_i16x8_extadd_pairwise_i8x16_u);
      case wasm::kExprI16x8ExtMulLowI8x16S:
        return EmitBinOp<kS128, kS128>(
            &LiftoffAssembler::emit_i16x8_extmul_low_i8x16_s);
      case wasm::kExprI16x8ExtMulLowI8x16U:
        return EmitBinOp<kS128, kS128>(
            &LiftoffAssembler::emit_i16x8_extmul_low_i8x16_u);
      case wasm::kExprI16x8ExtMulHighI8x16S:
        return EmitBinOp<kS128, kS128>(
            &LiftoffAssembler::emit_i16x8_extmul_high_i8x16_s);
      case wasm::kExprI16x8ExtMulHighI8x16U:
        return EmitBinOp<kS128, kS128>(
            &LiftoffAssembler::emit_i16x8_extmul_high_i8x16_u);
      case wasm::kExprI16x8Q15MulRSatS:
        return EmitBinOp<kS128, kS128>(
            &LiftoffAssembler::emit_i16x8_q15mulr_sat_s);
      case wasm::kExprI32x4Neg:
        return EmitUnOp<kS128, kS128>(&LiftoffAssembler::emit_i32x4_neg);
      case wasm::kExprI32x4AllTrue:
        return EmitUnOp<kS128, kI32>(&LiftoffAssembler::emit_i32x4_alltrue);
      case wasm::kExprI32x4BitMask:
        return EmitUnOp<kS128, kI32>(&LiftoffAssembler::emit_i32x4_bitmask);
      case wasm::kExprI32x4Shl:
        return EmitSimdShiftOp(&LiftoffAssembler::emit_i32x4_shl,
                               &LiftoffAssembler::emit_i32x4_shli);
      case wasm::kExprI32x4ShrS:
        return EmitSimdShiftOp(&LiftoffAssembler::emit_i32x4_shr_s,
                               &LiftoffAssembler::emit_i32x4_shri_s);
      case wasm::kExprI32x4ShrU:
        return EmitSimdShiftOp(&LiftoffAssembler::emit_i32x4_shr_u,
                               &LiftoffAssembler::emit_i32x4_shri_u);
      case wasm::kExprI32x4Add:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i32x4_add);
      case wasm::kExprI32x4Sub:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i32x4_sub);
      case wasm::kExprI32x4Mul:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i32x4_mul);
      case wasm::kExprI32x4MinS:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i32x4_min_s);
      case wasm::kExprI32x4MinU:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i32x4_min_u);
      case wasm::kExprI32x4MaxS:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i32x4_max_s);
      case wasm::kExprI32x4MaxU:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i32x4_max_u);
      case wasm::kExprI32x4DotI16x8S:
        return EmitBinOp<kS128, kS128>(
            &LiftoffAssembler::emit_i32x4_dot_i16x8_s);
      case wasm::kExprI32x4ExtAddPairwiseI16x8S:
        return EmitUnOp<kS128, kS128>(
            &LiftoffAssembler::emit_i32x4_extadd_pairwise_i16x8_s);
      case wasm::kExprI32x4ExtAddPairwiseI16x8U:
        return EmitUnOp<kS128, kS128>(
            &LiftoffAssembler::emit_i32x4_extadd_pairwise_i16x8_u);
      case wasm::kExprI32x4ExtMulLowI16x8S:
        return EmitBinOp<kS128, kS128>(
            &LiftoffAssembler::emit_i32x4_extmul_low_i16x8_s);
      case wasm::kExprI32x4ExtMulLowI16x8U:
        return EmitBinOp<kS128, kS128>(
            &LiftoffAssembler::emit_i32x4_extmul_low_i16x8_u);
      case wasm::kExprI32x4ExtMulHighI16x8S:
        return EmitBinOp<kS128, kS128>(
            &LiftoffAssembler::emit_i32x4_extmul_high_i16x8_s);
      case wasm::kExprI32x4ExtMulHighI16x8U:
        return EmitBinOp<kS128, kS128>(
            &LiftoffAssembler::emit_i32x4_extmul_high_i16x8_u);
      case wasm::kExprI64x2Neg:
        return EmitUnOp<kS128, kS128>(&LiftoffAssembler::emit_i64x2_neg);
      case wasm::kExprI64x2AllTrue:
        return EmitUnOp<kS128, kI32>(&LiftoffAssembler::emit_i64x2_alltrue);
      case wasm::kExprI64x2Shl:
        return EmitSimdShiftOp(&LiftoffAssembler::emit_i64x2_shl,
                               &LiftoffAssembler::emit_i64x2_shli);
      case wasm::kExprI64x2ShrS:
        return EmitSimdShiftOp(&LiftoffAssembler::emit_i64x2_shr_s,
                               &LiftoffAssembler::emit_i64x2_shri_s);
      case wasm::kExprI64x2ShrU:
        return EmitSimdShiftOp(&LiftoffAssembler::emit_i64x2_shr_u,
                               &LiftoffAssembler::emit_i64x2_shri_u);
      case wasm::kExprI64x2Add:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i64x2_add);
      case wasm::kExprI64x2Sub:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i64x2_sub);
      case wasm::kExprI64x2Mul:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_i64x2_mul);
      case wasm::kExprI64x2ExtMulLowI32x4S:
        return EmitBinOp<kS128, kS128>(
            &LiftoffAssembler::emit_i64x2_extmul_low_i32x4_s);
      case wasm::kExprI64x2ExtMulLowI32x4U:
        return EmitBinOp<kS128, kS128>(
            &LiftoffAssembler::emit_i64x2_extmul_low_i32x4_u);
      case wasm::kExprI64x2ExtMulHighI32x4S:
        return EmitBinOp<kS128, kS128>(
            &LiftoffAssembler::emit_i64x2_extmul_high_i32x4_s);
      case wasm::kExprI64x2ExtMulHighI32x4U:
        return EmitBinOp<kS128, kS128>(
            &LiftoffAssembler::emit_i64x2_extmul_high_i32x4_u);
      case wasm::kExprI64x2BitMask:
        return EmitUnOp<kS128, kI32>(&LiftoffAssembler::emit_i64x2_bitmask);
      case wasm::kExprI64x2SConvertI32x4Low:
        return EmitUnOp<kS128, kS128>(
            &LiftoffAssembler::emit_i64x2_sconvert_i32x4_low);
      case wasm::kExprI64x2SConvertI32x4High:
        return EmitUnOp<kS128, kS128>(
            &LiftoffAssembler::emit_i64x2_sconvert_i32x4_high);
      case wasm::kExprI64x2UConvertI32x4Low:
        return EmitUnOp<kS128, kS128>(
            &LiftoffAssembler::emit_i64x2_uconvert_i32x4_low);
      case wasm::kExprI64x2UConvertI32x4High:
        return EmitUnOp<kS128, kS128>(
            &LiftoffAssembler::emit_i64x2_uconvert_i32x4_high);
      case wasm::kExprF16x8Abs:
        return EmitSimdFloatRoundingOpWithCFallback<kF16>(
            &LiftoffAssembler::emit_f16x8_abs,
            &ExternalReference::wasm_f16x8_abs);
      case wasm::kExprF16x8Neg:
        return EmitSimdFloatRoundingOpWithCFallback<kF16>(
            &LiftoffAssembler::emit_f16x8_neg,
            &ExternalReference::wasm_f16x8_neg);
      case wasm::kExprF16x8Sqrt:
        return EmitSimdFloatRoundingOpWithCFallback<kF16>(
            &LiftoffAssembler::emit_f16x8_sqrt,
            &ExternalReference::wasm_f16x8_sqrt);
      case wasm::kExprF16x8Ceil:
        return EmitSimdFloatRoundingOpWithCFallback<kF16>(
            &LiftoffAssembler::emit_f16x8_ceil,
            &ExternalReference::wasm_f16x8_ceil);
      case wasm::kExprF16x8Floor:
        return EmitSimdFloatRoundingOpWithCFallback<kF16>(
            &LiftoffAssembler::emit_f16x8_floor,
            ExternalReference::wasm_f16x8_floor);
      case wasm::kExprF16x8Trunc:
        return EmitSimdFloatRoundingOpWithCFallback<kF16>(
            &LiftoffAssembler::emit_f16x8_trunc,
            ExternalReference::wasm_f16x8_trunc);
      case wasm::kExprF16x8NearestInt:
        return EmitSimdFloatRoundingOpWithCFallback<kF16>(
            &LiftoffAssembler::emit_f16x8_nearest_int,
            ExternalReference::wasm_f16x8_nearest_int);
      case wasm::kExprF16x8Add:
        return EmitSimdFloatBinOpWithCFallback<kF16>(
            &LiftoffAssembler::emit_f16x8_add,
            ExternalReference::wasm_f16x8_add);
      case wasm::kExprF16x8Sub:
        return EmitSimdFloatBinOpWithCFallback<kF16>(
            &LiftoffAssembler::emit_f16x8_sub,
            ExternalReference::wasm_f16x8_sub);
      case wasm::kExprF16x8Mul:
        return EmitSimdFloatBinOpWithCFallback<kF16>(
            &LiftoffAssembler::emit_f16x8_mul,
            ExternalReference::wasm_f16x8_mul);
      case wasm::kExprF16x8Div:
        return EmitSimdFloatBinOpWithCFallback<kF16>(
            &LiftoffAssembler::emit_f16x8_div,
            ExternalReference::wasm_f16x8_div);
      case wasm::kExprF16x8Min:
        return EmitSimdFloatBinOpWithCFallback<kF16>(
            &LiftoffAssembler::emit_f16x8_min,
            ExternalReference::wasm_f16x8_min);
      case wasm::kExprF16x8Max:
        return EmitSimdFloatBinOpWithCFallback<kF16>(
            &LiftoffAssembler::emit_f16x8_max,
            ExternalReference::wasm_f16x8_max);
      case wasm::kExprF16x8Pmin:
        return EmitSimdFloatBinOpWithCFallback<kF16>(
            &LiftoffAssembler::emit_f16x8_pmin,
            ExternalReference::wasm_f16x8_pmin);
      case wasm::kExprF16x8Pmax:
        return EmitSimdFloatBinOpWithCFallback<kF16>(
            &LiftoffAssembler::emit_f16x8_pmax,
            ExternalReference::wasm_f16x8_pmax);
      case wasm::kExprF32x4Abs:
        return EmitUnOp<kS128, kS128, kF32>(&LiftoffAssembler::emit_f32x4_abs);
      case wasm::kExprF32x4Neg:
        return EmitUnOp<kS128, kS128, kF32>(&LiftoffAssembler::emit_f32x4_neg);
      case wasm::kExprF32x4Sqrt:
        return EmitUnOp<kS128, kS128, kF32>(&LiftoffAssembler::emit_f32x4_sqrt);
      case wasm::kExprF32x4Ceil:
        return EmitSimdFloatRoundingOpWithCFallback<kF32>(
            &LiftoffAssembler::emit_f32x4_ceil,
            &ExternalReference::wasm_f32x4_ceil);
      case wasm::kExprF32x4Floor:
        return EmitSimdFloatRoundingOpWithCFallback<kF32>(
            &LiftoffAssembler::emit_f32x4_floor,
            ExternalReference::wasm_f32x4_floor);
      case wasm::kExprF32x4Trunc:
        return EmitSimdFloatRoundingOpWithCFallback<kF32>(
            &LiftoffAssembler::emit_f32x4_trunc,
            ExternalReference::wasm_f32x4_trunc);
      case wasm::kExprF32x4NearestInt:
        return EmitSimdFloatRoundingOpWithCFallback<kF32>(
            &LiftoffAssembler::emit_f32x4_nearest_int,
            ExternalReference::wasm_f32x4_nearest_int);
      case wasm::kExprF32x4Add:
        return EmitBinOp<kS128, kS128, false, kF32>(
            &LiftoffAssembler::emit_f32x4_add);
      case wasm::kExprF32x4Sub:
        return EmitBinOp<kS128, kS128, false, kF32>(
            &LiftoffAssembler::emit_f32x4_sub);
      case wasm::kExprF32x4Mul:
        return EmitBinOp<kS128, kS128, false, kF32>(
            &LiftoffAssembler::emit_f32x4_mul);
      case wasm::kExprF32x4Div:
        return EmitBinOp<kS128, kS128, false, kF32>(
            &LiftoffAssembler::emit_f32x4_div);
      case wasm::kExprF32x4Min:
        return EmitBinOp<kS128, kS128, false, kF32>(
            &LiftoffAssembler::emit_f32x4_min);
      case wasm::kExprF32x4Max:
        return EmitBinOp<kS128, kS128, false, kF32>(
            &LiftoffAssembler::emit_f32x4_max);
      case wasm::kExprF32x4Pmin:
        return EmitBinOp<kS128, kS128, false, kF32>(
            &LiftoffAssembler::emit_f32x4_pmin);
      case wasm::kExprF32x4Pmax:
        return EmitBinOp<kS128, kS128, false, kF32>(
            &LiftoffAssembler::emit_f32x4_pmax);
      case wasm::kExprF64x2Abs:
        return EmitUnOp<kS128, kS128, kF64>(&LiftoffAssembler::emit_f64x2_abs);
      case wasm::kExprF64x2Neg:
        return EmitUnOp<kS128, kS128, kF64>(&LiftoffAssembler::emit_f64x2_neg);
      case wasm::kExprF64x2Sqrt:
        return EmitUnOp<kS128, kS128, kF64>(&LiftoffAssembler::emit_f64x2_sqrt);
      case wasm::kExprF64x2Ceil:
        return EmitSimdFloatRoundingOpWithCFallback<kF64>(
            &LiftoffAssembler::emit_f64x2_ceil,
            &ExternalReference::wasm_f64x2_ceil);
      case wasm::kExprF64x2Floor:
        return EmitSimdFloatRoundingOpWithCFallback<kF64>(
            &LiftoffAssembler::emit_f64x2_floor,
            ExternalReference::wasm_f64x2_floor);
      case wasm::kExprF64x2Trunc:
        return EmitSimdFloatRoundingOpWithCFallback<kF64>(
            &LiftoffAssembler::emit_f64x2_trunc,
            ExternalReference::wasm_f64x2_trunc);
      case wasm::kExprF64x2NearestInt:
        return EmitSimdFloatRoundingOpWithCFallback<kF64>(
            &LiftoffAssembler::emit_f64x2_nearest_int,
            ExternalReference::wasm_f64x2_nearest_int);
      case wasm::kExprF64x2Add:
        return EmitBinOp<kS128, kS128, false, kF64>(
            &LiftoffAssembler::emit_f64x2_add);
      case wasm::kExprF64x2Sub:
        return EmitBinOp<kS128, kS128, false, kF64>(
            &LiftoffAssembler::emit_f64x2_sub);
      case wasm::kExprF64x2Mul:
        return EmitBinOp<kS128, kS128, false, kF64>(
            &LiftoffAssembler::emit_f64x2_mul);
      case wasm::kExprF64x2Div:
        return EmitBinOp<kS128, kS128, false, kF64>(
            &LiftoffAssembler::emit_f64x2_div);
      case wasm::kExprF64x2Min:
        return EmitBinOp<kS128, kS128, false, kF64>(
            &LiftoffAssembler::emit_f64x2_min);
      case wasm::kExprF64x2Max:
        return EmitBinOp<kS128, kS128, false, kF64>(
            &LiftoffAssembler::emit_f64x2_max);
      case wasm::kExprF64x2Pmin:
        return EmitBinOp<kS128, kS128, false, kF64>(
            &LiftoffAssembler::emit_f64x2_pmin);
      case wasm::kExprF64x2Pmax:
        return EmitBinOp<kS128, kS128, false, kF64>(
            &LiftoffAssembler::emit_f64x2_pmax);
      case wasm::kExprI32x4SConvertF32x4:
        return EmitUnOp<kS128, kS128, kF32>(
            &LiftoffAssembler::emit_i32x4_sconvert_f32x4);
      case wasm::kExprI32x4UConvertF32x4:
        return EmitUnOp<kS128, kS128, kF32>(
            &LiftoffAssembler::emit_i32x4_uconvert_f32x4);
      case wasm::kExprF32x4SConvertI32x4:
        return EmitUnOp<kS128, kS128, kF32>(
            &LiftoffAssembler::emit_f32x4_sconvert_i32x4);
      case wasm::kExprF32x4UConvertI32x4:
        return EmitUnOp<kS128, kS128, kF32>(
            &LiftoffAssembler::emit_f32x4_uconvert_i32x4);
      case wasm::kExprF32x4PromoteLowF16x8:
        return EmitSimdFloatRoundingOpWithCFallback<kF32>(
            &LiftoffAssembler::emit_f32x4_promote_low_f16x8,
            &ExternalReference::wasm_f32x4_promote_low_f16x8);
      case wasm::kExprF16x8DemoteF32x4Zero:
        return EmitSimdFloatRoundingOpWithCFallback<kF16>(
            &LiftoffAssembler::emit_f16x8_demote_f32x4_zero,
            &ExternalReference::wasm_f16x8_demote_f32x4_zero);
      case wasm::kExprF16x8DemoteF64x2Zero:
        return EmitSimdFloatRoundingOpWithCFallback<kF16>(
            &LiftoffAssembler::emit_f16x8_demote_f64x2_zero,
            &ExternalReference::wasm_f16x8_demote_f64x2_zero);
      case wasm::kExprI16x8SConvertF16x8:
        return EmitSimdFloatRoundingOpWithCFallback<kI16>(
            &LiftoffAssembler::emit_i16x8_sconvert_f16x8,
            &ExternalReference::wasm_i16x8_sconvert_f16x8);
      case wasm::kExprI16x8UConvertF16x8:
        return EmitSimdFloatRoundingOpWithCFallback<kI16>(
            &LiftoffAssembler::emit_i16x8_uconvert_f16x8,
            &ExternalReference::wasm_i16x8_uconvert_f16x8);
      case wasm::kExprF16x8SConvertI16x8:
        return EmitSimdFloatRoundingOpWithCFallback<kF16>(
            &LiftoffAssembler::emit_f16x8_sconvert_i16x8,
            &ExternalReference::wasm_f16x8_sconvert_i16x8);
      case wasm::kExprF16x8UConvertI16x8:
        return EmitSimdFloatRoundingOpWithCFallback<kF16>(
            &LiftoffAssembler::emit_f16x8_uconvert_i16x8,
            &ExternalReference::wasm_f16x8_uconvert_i16x8);
      case wasm::kExprI8x16SConvertI16x8:
        return EmitBinOp<kS128, kS128>(
            &LiftoffAssembler::emit_i8x16_sconvert_i16x8);
      case wasm::kExprI8x16UConvertI16x8:
        return EmitBinOp<kS128, kS128>(
            &LiftoffAssembler::emit_i8x16_uconvert_i16x8);
      case wasm::kExprI16x8SConvertI32x4:
        return EmitBinOp<kS128, kS128>(
            &LiftoffAssembler::emit_i16x8_sconvert_i32x4);
      case wasm::kExprI16x8UConvertI32x4:
        return EmitBinOp<kS128, kS128>(
            &LiftoffAssembler::emit_i16x8_uconvert_i32x4);
      case wasm::kExprI16x8SConvertI8x16Low:
        return EmitUnOp<kS128, kS128>(
            &LiftoffAssembler::emit_i16x8_sconvert_i8x16_low);
      case wasm::kExprI16x8SConvertI8x16High:
        return EmitUnOp<kS128, kS128>(
            &LiftoffAssembler::emit_i16x8_sconvert_i8x16_high);
      case wasm::kExprI16x8UConvertI8x16Low:
        return EmitUnOp<kS128, kS128>(
            &LiftoffAssembler::emit_i16x8_uconvert_i8x16_low);
      case wasm::kExprI16x8UConvertI8x16High:
        return EmitUnOp<kS128, kS128>(
            &LiftoffAssembler::emit_i16x8_uconvert_i8x16_high);
      case wasm::kExprI32x4SConvertI16x8Low:
        return EmitUnOp<kS128, kS128>(
            &LiftoffAssembler::emit_i32x4_sconvert_i16x8_low);
      case wasm::kExprI32x4SConvertI16x8High:
        return EmitUnOp<kS128, kS128>(
            &LiftoffAssembler::emit_i32x4_sconvert_i16x8_high);
      case wasm::kExprI32x4UConvertI16x8Low:
        return EmitUnOp<kS128, kS128>(
            &LiftoffAssembler::emit_i32x4_uconvert_i16x8_low);
      case wasm::kExprI32x4UConvertI16x8High:
        return EmitUnOp<kS128, kS128>(
            &LiftoffAssembler::emit_i32x4_uconvert_i16x8_high);
      case wasm::kExprS128AndNot:
        return EmitBinOp<kS128, kS128>(&LiftoffAssembler::emit_s128_and_not);
      case wasm::kExprI8x16RoundingAverageU:
        return EmitBinOp<kS128, kS128>(
            &LiftoffAssembler::emit_i8x16_rounding_average_u);
      case wasm::kExprI16x8RoundingAverageU:
        return EmitBinOp<kS128, kS128>(
            &LiftoffAssembler::emit_i16x8_rounding_average_u);
      case wasm::kExprI8x16Abs:
        return EmitUnOp<kS128, kS128>(&LiftoffAssembler::emit_i8x16_abs);
      case wasm::kExprI16x8Abs:
        return EmitUnOp<kS128, kS128>(&LiftoffAssembler::emit_i16x8_abs);
      case wasm::kExprI32x4Abs:
        return EmitUnOp<kS128, kS128>(&LiftoffAssembler::emit_i32x4_abs);
      case wasm::kExprI64x2Abs:
        return EmitUnOp<kS128, kS128>(&LiftoffAssembler::emit_i64x2_abs);
      case wasm::kExprF64x2ConvertLowI32x4S:
        return EmitUnOp<kS128, kS128, kF64>(
            &LiftoffAssembler::emit_f64x2_convert_low_i32x4_s);
      case wasm::kExprF64x2ConvertLowI32x4U:
        return EmitUnOp<kS128, kS128, kF64>(
            &LiftoffAssembler::emit_f64x2_convert_low_i32x4_u);
      case wasm::kExprF64x2PromoteLowF32x4:
        return EmitUnOp<kS128, kS128, kF64>(
            &LiftoffAssembler::emit_f64x2_promote_low_f32x4);
      case wasm::kExprF32x4DemoteF64x2Zero:
        return EmitUnOp<kS128, kS128, kF32>(
            &LiftoffAssembler::emit_f32x4_demote_f64x2_zero);
      case wasm::kExprI32x4TruncSatF64x2SZero:
        return EmitUnOp<kS128, kS128>(
            &LiftoffAssembler::emit_i32x4_trunc_sat_f64x2_s_zero);
      case wasm::kExprI32x4TruncSatF64x2UZero:
        return EmitUnOp<kS128, kS128>(
            &LiftoffAssembler::emit_i32x4_trunc_sat_f64x2_u_zero);
      case wasm::kExprF16x8Qfma:
        return EmitSimdFmaOpWithCFallback<kF16>(
            &LiftoffAssembler::emit_f16x8_qfma,
            &ExternalReference::wasm_f16x8_qfma);
      case wasm::kExprF16x8Qfms:
        return EmitSimdFmaOpWithCFallback<kF16>(
            &LiftoffAssembler::emit_f16x8_qfms,
            &ExternalReference::wasm_f16x8_qfms);
      case wasm::kExprF32x4Qfma:
        return EmitSimdFmaOp<kF32>(&LiftoffAssembler::emit_f32x4_qfma);
      case wasm::kExprF32x4Qfms:
        return EmitSimdFmaOp<kF32>(&LiftoffAssembler::emit_f32x4_qfms);
      case wasm::kExprF64x2Qfma:
        return EmitSimdFmaOp<kF64>(&LiftoffAssembler::emit_f64x2_qfma);
      case wasm::kExprF64x2Qfms:
        return EmitSimdFmaOp<kF64>(&LiftoffAssembler::emit_f64x2_qfms);
      case wasm::kExprI16x8RelaxedLaneSelect:
      case wasm::kExprI8x16RelaxedLaneSelect:
        // There is no special hardware instruction for 16-bit wide lanes on
        // any of our platforms, so fall back to bytewise selection for i16x8.
        return EmitRelaxedLaneSelect(8);
      case wasm::kExprI32x4RelaxedLaneSelect:
        return EmitRelaxedLaneSelect(32);
      case wasm::kExprI64x2RelaxedLaneSelect:
        return EmitRelaxedLaneSelect(64);
      case wasm::kExprF32x4RelaxedMin:
        return EmitBinOp<kS128, kS128, false, kF32>(
            &LiftoffAssembler::emit_f32x4_relaxed_min);
      case wasm::kExprF32x4RelaxedMax:
        return EmitBinOp<kS128, kS128, false, kF32>(
            &LiftoffAssembler::emit_f32x4_relaxed_max);
      case wasm::kExprF64x2RelaxedMin:
        return EmitBinOp<kS128, kS128, false, kF64>(
            &LiftoffAssembler::emit_f64x2_relaxed_min);
      case wasm::kExprF64x2RelaxedMax:
        return EmitBinOp<kS128, kS128, false, kF64>(
            &LiftoffAssembler::emit_f64x2_relaxed_max);
      case wasm::kExprI16x8RelaxedQ15MulRS:
        return EmitBinOp<kS128, kS128>(
            &LiftoffAssembler::emit_i16x8_relaxed_q15mulr_s);
      case wasm::kExprI32x4RelaxedTruncF32x4S:
        return EmitUnOp<kS128, kS128>(
            &LiftoffAssembler::emit_i32x4_relaxed_trunc_f32x4_s);
      case wasm::kExprI32x4RelaxedTruncF32x4U:
        return EmitUnOp<kS128, kS128>(
            &LiftoffAssembler::emit_i32x4_relaxed_trunc_f32x4_u);
      case wasm::kExprI32x4RelaxedTruncF64x2SZero:
        return EmitUnOp<kS128, kS128>(
            &LiftoffAssembler::emit_i32x4_relaxed_trunc_f64x2_s_zero);
      case wasm::kExprI32x4RelaxedTruncF64x2UZero:
        return EmitUnOp<kS128, kS128>(
            &LiftoffAssembler::emit_i32x4_relaxed_trunc_f64x2_u_zero);
      case wasm::kExprI16x8DotI8x16I7x16S:
        return EmitBinOp<kS128, kS128>(
            &LiftoffAssembler::emit_i16x8_dot_i8x16_i7x16_s);
      case wasm::kExprI32x4DotI8x16I7x16AddS: {
        // There is no helper for an instruction with 3 SIMD operands
        // and we do not expect to add any more, so inlining it here.
        static constexpr RegClass res_rc = reg_class_for(kS128);
        LiftoffRegList pinned;
        LiftoffRegister acc = pinned.set(__ PopToRegister(pinned));
        LiftoffRegister rhs = pinned.set(__ PopToRegister(pinned));
        LiftoffRegister lhs = pinned.set(__ PopToRegister(pinned));
#if V8_TARGET_ARCH_X64 || V8_TARGET_ARCH_IA32 || V8_TARGET_ARCH_ARM64
        // x86 and arm64 platforms save an instruction when dst == acc, so
        // prefer that.
        LiftoffRegister dst = (acc == lhs || acc == rhs)
                                  ? __ GetUnusedRegister(res_rc, pinned)
                                  : __ GetUnusedRegister(res_rc, {acc}, pinned);
#else
        // On other platforms, for simplicity, we ensure that none of the
        // registers alias. (If we cared, it would probably be feasible to
        // allow {dst} to alias with {lhs} or {rhs}, but that'd be brittle.)
        LiftoffRegister dst = __ GetUnusedRegister(res_rc, pinned);
#endif

        __ emit_i32x4_dot_i8x16_i7x16_add_s(dst, lhs, rhs, acc);
        __ PushRegister(kS128, dst);
        return;
      }
      default:
        UNREACHABLE();
    }
  }

  template <ValueKind src_kind, ValueKind result_kind, typename EmitFn>
  void EmitSimdExtractLaneOp(EmitFn fn, const SimdLaneImmediate& imm) {
    static constexpr RegClass src_rc = reg_class_for(src_kind);
    static constexpr RegClass result_rc = reg_class_for(result_kind);
    LiftoffRegister lhs = __ PopToRegister();
    LiftoffRegister dst = src_rc == result_rc
                              ? __ GetUnusedRegister(result_rc, {lhs}, {})
                              : __ GetUnusedRegister(result_rc, {});
    fn(dst, lhs, imm.lane);
    __ PushRegister(result_kind, dst);
  }

  template <ValueKind src2_kind, typename EmitFn>
  void EmitSimdReplaceLaneOp(EmitFn fn, const SimdLaneImmediate& imm) {
    static constexpr RegClass src1_rc = reg_class_for(kS128);
    static constexpr RegClass src2_rc = reg_class_for(src2_kind);
    static constexpr RegClass result_rc = reg_class_for(kS128);
    // On backends which need fp pair, src1_rc and result_rc end up being
    // kFpRegPair, which is != kFpReg, but we still want to pin src2 when it is
    // kFpReg, since it can overlap with those pairs.
    static constexpr bool pin_src2 = kNeedS128RegPair && src2_rc == kFpReg;

    // Does not work for arm
    LiftoffRegister src2 = __ PopToRegister();
    LiftoffRegister src1 = (src1_rc == src2_rc || pin_src2)
                               ? __ PopToRegister(LiftoffRegList{src2})
                               : __
                                 PopToRegister();
    LiftoffRegister dst =
        (src2_rc == result_rc || pin_src2)
            ? __ GetUnusedRegister(result_rc, {src1}, LiftoffRegList{src2})
            : __ GetUnusedRegister(result_rc, {src1}, {});
    fn(dst, src1, src2, imm.lane);
    __ PushRegister(kS128, dst);
  }

  void SimdLaneOp(FullDecoder* decoder, WasmOpcode opcode,
                  const SimdLaneImmediate& imm,
                  base::Vector<const Value> inputs, Value* result) {
    CHECK(CpuFeatures::SupportsSimd128());
    switch (opcode) {
#define CASE_SIMD_EXTRACT_LANE_OP(opcode, kind, fn)      \
  case wasm::kExpr##opcode:                              \
    EmitSimdExtractLaneOp<kS128, k##kind>(               \
        [this](LiftoffRegister dst, LiftoffRegister lhs, \
               uint8_t imm_lane_idx) {                   \
          __ emit_##fn(dst, lhs, imm_lane_idx);          \
        },                                               \
        imm);                                            \
    break;
      CASE_SIMD_EXTRACT_LANE_OP(I8x16ExtractLaneS, I32, i8x16_extract_lane_s)
      CASE_SIMD_EXTRACT_LANE_OP(I8x16ExtractLaneU, I32, i8x16_extract_lane_u)
      CASE_SIMD_EXTRACT_LANE_OP(I16x8ExtractLaneS, I32, i16x8_extract_lane_s)
      CASE_SIMD_EXTRACT_LANE_OP(I16x8ExtractLaneU, I32, i16x8_extract_lane_u)
      CASE_SIMD_EXTRACT_LANE_OP(I32x4ExtractLane, I32, i32x4_extract_lane)
      CASE_SIMD_EXTRACT_LANE_OP(I64x2ExtractLane, I64, i64x2_extract_lane)
      CASE_SIMD_EXTRACT_LANE_OP(F32x4ExtractLane, F32, f32x4_extract_lane)
      CASE_SIMD_EXTRACT_LANE_OP(F64x2ExtractLane, F64, f64x2_extract_lane)
#undef CASE_SIMD_EXTRACT_LANE_OP
      case wasm::kExprF16x8ExtractLane:
        EmitSimdExtractLaneOp<kS128, kF32>(
            [this](LiftoffRegister dst, LiftoffRegister lhs,
                   uint8_t imm_lane_idx) {
              if (asm_.emit_f16x8_extract_lane(dst, lhs, imm_lane_idx)) return;
              LiftoffRegister value = __ GetUnusedRegister(kGpReg, {});
              __ emit_i16x8_extract_lane_u(value, lhs, imm_lane_idx);
              auto conv_ref = ExternalReference::wasm_float16_to_float32();
              GenerateCCallWithStackBuffer(
                  &dst, kVoid, kF32, {VarState{kI16, value, 0}}, conv_ref);
            },
            imm);
        break;
#define CASE_SIMD_REPLACE_LANE_OP(opcode, kind, fn)          \
  case wasm::kExpr##opcode:                                  \
    EmitSimdReplaceLaneOp<k##kind>(                          \
        [this](LiftoffRegister dst, LiftoffRegister src1,    \
               LiftoffRegister src2, uint8_t imm_lane_idx) { \
          __ emit_##fn(dst, src1, src2, imm_lane_idx);       \
        },                                                   \
        imm);                                                \
    break;
      CASE_SIMD_REPLACE_LANE_OP(I8x16ReplaceLane, I32, i8x16_replace_lane)
      CASE_SIMD_REPLACE_LANE_OP(I16x8ReplaceLane, I32, i16x8_replace_lane)
      CASE_SIMD_REPLACE_LANE_OP(I32x4ReplaceLane, I32, i32x4_replace_lane)
      CASE_SIMD_REPLACE_LANE_OP(I64x2ReplaceLane, I64, i64x2_replace_lane)
      CASE_SIMD_REPLACE_LANE_OP(F32x4ReplaceLane, F32, f32x4_replace_lane)
      CASE_SIMD_REPLACE_LANE_OP(F64x2ReplaceLane, F64, f64x2_replace_lane)
#undef CASE_SIMD_REPLACE_LANE_OP
      case wasm::kExprF16x8ReplaceLane: {
        EmitSimdReplaceLaneOp<kF32>(
            [this](LiftoffRegister dst, LiftoffRegister src1,
                   LiftoffRegister src2, uint8_t imm_lane_idx) {
              if (asm_.emit_f16x8_replace_lane(dst, src1, src2, imm_lane_idx)) {
                return;
              }
              __ PushRegister(kS128, src1);
              LiftoffRegister value = __ GetUnusedRegister(kGpReg, {});
              auto conv_ref = ExternalReference::wasm_float32_to_float16();
              GenerateCCallWithStackBuffer(&value, kVoid, kI16,
                                           {VarState{kF32, src2, 0}}, conv_ref);
              __ PopToFixedRegister(src1);
              __ emit_i16x8_replace_lane(dst, src1, value, imm_lane_idx);
            },
            imm);
        break;
      }
      default:
        UNREACHABLE();
    }
  }

  void S128Const(FullDecoder* decoder, const Simd128Immediate& imm,
                 Value* result) {
    CHECK(CpuFeatures::SupportsSimd128());
    constexpr RegClass result_rc = reg_class_for(kS128);
    LiftoffRegister dst = __ GetUnusedRegister(result_rc, {});
    bool all_zeroes = std::all_of(std::begin(imm.value), std::end(imm.value),
                                  [](uint8_t v) { return v == 0; });
    bool all_ones = std::all_of(std::begin(imm.value), std::end(imm.value),
                                [](uint8_t v) { return v == 0xff; });
    if (all_zeroes) {
      __ LiftoffAssembler::emit_s128_xor(dst, dst, dst);
    } else if (all_ones) {
      // Any SIMD eq will work, i32x4 is efficient on all archs.
      __ LiftoffAssembler::emit_i32x4_eq(dst, dst, dst);
    } else {
      __ LiftoffAssembler::emit_s128_const(dst, imm.value);
    }
    __ PushRegister(kS128, dst);
  }

  void Simd8x16ShuffleOp(FullDecoder* decoder, const Simd128Immediate& imm,
                         const Value& input0, const Value& input1,
                         Value* result) {
    CHECK(CpuFeatures::SupportsSimd128());
    static constexpr RegClass result_rc = reg_class_for(kS128);
    LiftoffRegList pinned;
    LiftoffRegister rhs = pinned.set(__ PopToRegister(pinned));
    LiftoffRegister lhs = pinned.set(__ PopToRegister(pinned));
    LiftoffRegister dst = __ GetUnusedRegister(result_rc, {lhs, rhs}, {});

    uint8_t shuffle[kSimd128Size];
    memcpy(shuffle, imm.value, sizeof(shuffle));
    bool is_swizzle;
    bool needs_swap;
    compiler::SimdShuffle::CanonicalizeShuffle(lhs == rhs, shuffle, &needs_swap,
                                               &is_swizzle);
    if (needs_swap) {
      std::swap(lhs, rhs);
    }
    __ LiftoffAssembler::emit_i8x16_shuffle(dst, lhs, rhs, shuffle, is_swizzle);
    __ PushRegister(kS128, dst);
  }

  void ToSmi(Register reg) {
    if (COMPRESS_POINTERS_BOOL || kSystemPointerSize == 4) {
      __ emit_i32_shli(reg, reg, kSmiShiftSize + kSmiTagSize);
    } else {
      __ emit_i64_shli(LiftoffRegister{reg}, LiftoffRegister{reg},
                       kSmiShiftSize + kSmiTagSize);
    }
  }

  void Store32BitExceptionValue(Register values_array, int* index_in_array,
                                Register value, LiftoffRegList pinned) {
    Register tmp_reg = __ GetUnusedRegister(kGpReg, pinned).gp();
    // Get the lower half word into tmp_reg and extend to a Smi.
    --*index_in_array;
    __ emit_i32_andi(tmp_reg, value, 0xffff);
    ToSmi(tmp_reg);
    __ StoreTaggedPointer(
        values_array, no_reg,
        FixedArray::OffsetOfElementAt(*index_in_array) - kHeapObjectTag,
        tmp_reg, pinned, nullptr, compiler::kNoWriteBarrier);

    // Get the upper half word into tmp_reg and extend to a Smi.
    --*index_in_array;
    __ emit_i32_shri(tmp_reg, value, 16);
    ToSmi(tmp_reg);
    __ StoreTaggedPointer(
        values_array, no_reg,
        FixedArray::OffsetOfElementAt(*index_in_array) - kHeapObjectTag,
        tmp_reg, pinned, nullptr, compiler::kNoWriteBarrier);
  }

  void Store64BitExceptionValue(Register values_array, int* index_in_array,
                                LiftoffRegister value, LiftoffRegList pinned) {
    if (kNeedI64RegPair) {
      Store32BitExceptionValue(values_array, index_in_array, value.low_gp(),
                               pinned);
      Store32BitExceptionValue(values_array, index_in_array, value.high_gp(),
                               pinned);
    } else {
      Store32BitExceptionValue(values_array, index_in_array, value.gp(),
                               pinned);
      __ emit_i64_shri(value, value, 32);
      Store32BitExceptionValue(values_array, index_in_array, value.gp(),
                               pinned);
    }
  }

  void Load16BitExceptionValue(LiftoffRegister dst,
                               LiftoffRegister values_array, uint32_t* index,
                               LiftoffRegList pinned) {
    __ LoadSmiAsInt32(dst, values_array.gp(),
                      FixedArray::OffsetOfElementAt(*index) - kHeapObjectTag);
    (*index)++;
  }

  void Load32BitExceptionValue(Register dst, LiftoffRegister values_array,
                               uint32_t* index, LiftoffRegList pinned) {
    LiftoffRegister upper = pinned.set(__ GetUnusedRegister(kGpReg, pinned));
    Load16BitExceptionValue(upper, values_array, index, pinned);
    __ emit_i32_shli(upper.gp(), upper.gp(), 16);
    Load16BitExceptionValue(LiftoffRegister(dst), values_array, index, pinned);
    __ emit_i32_or(dst, upper.gp(), dst);
  }

  void Load64BitExceptionValue(LiftoffRegister dst,
                               LiftoffRegister values_array, uint32_t* index,
                               LiftoffRegList pinned) {
    if (kNeedI64RegPair) {
      Load32BitExceptionValue(dst.high_gp(), values_array, index, pinned);
      Load32BitExceptionValue(dst.low_gp(), values_array, index, pinned);
    } else {
      Load16BitExceptionValue(dst, values_array, index, pinned);
      __ emit_i64_shli(dst, dst, 48);
      LiftoffRegister tmp_reg =
          pinned.set(__ GetUnusedRegister(kGpReg, pinned));
      Load16BitExceptionValue(tmp_reg, values_array, index, pinned);
      __ emit_i64_shli(tmp_reg, tmp_reg, 32);
      __ emit_i64_or(dst, tmp_reg, dst);
      Load16BitExceptionValue(tmp_reg, values_array, index, pinned);
      __ emit_i64_shli(tmp_reg, tmp_reg, 16);
      __ emit_i64_or(dst, tmp_reg, dst);
      Load16BitExceptionValue(tmp_reg, values_array, index, pinned);
      __ emit_i64_or(dst, tmp_reg, dst);
    }
  }

  void StoreExceptionValue(ValueType type, Register values_array,
                           int* index_in_array, LiftoffRegList pinned) {
    LiftoffRegister value = pinned.set(__ PopToRegister(pinned));
    switch (type.kind()) {
      case kI32:
        Store32BitExceptionValue(values_array, index_in_array, value.gp(),
                                 pinned);
        break;
      case kF32: {
        LiftoffRegister gp_reg =
            pinned.set(__ GetUnusedRegister(kGpReg, pinned));
        __ emit_type_conversion(kExprI32ReinterpretF32, gp_reg, value, nullptr);
        Store32BitExceptionValue(values_array, index_in_array, gp_reg.gp(),
                                 pinned);
        break;
      }
      case kI64:
        Store64BitExceptionValue(values_array, index_in_array, value, pinned);
        break;
      case kF64: {
        LiftoffRegister tmp_reg =
            pinned.set(__ GetUnusedRegister(reg_class_for(kI64), pinned));
        __ emit_type_conversion(kExprI64ReinterpretF64, tmp_reg, value,
                                nullptr);
        Store64BitExceptionValue(values_array, index_in_array, tmp_reg, pinned);
        break;
      }
      case kS128: {
        LiftoffRegister tmp_reg =
            pinned.set(__ GetUnusedRegister(kGpReg, pinned));
        for (int i : {3, 2, 1, 0}) {
          __ emit_i32x4_extract_lane(tmp_reg, value, i);
          Store32BitExceptionValue(values_array, index_in_array, tmp_reg.gp(),
                                   pinned);
        }
        break;
      }
      case wasm::kRef:
      case wasm::kRefNull: {
        --(*index_in_array);
        __ StoreTaggedPointer(
            values_array, no_reg,
            FixedArray::OffsetOfElementAt(*index_in_array) - kHeapObjectTag,
            value.gp(), pinned);
        break;
      }
      case wasm::kI8:
      case wasm::kI16:
      case wasm::kF16:
      case wasm::kVoid:
      case wasm::kTop:
      case wasm::kBottom:
        UNREACHABLE();
    }
  }

  void LoadExceptionValue(ValueKind kind, LiftoffRegister values_array,
                          uint32_t* index, LiftoffRegList pinned) {
    RegClass rc = reg_class_for(kind);
    LiftoffRegister value = pinned.set(__ GetUnusedRegister(rc, pinned));
    switch (kind) {
      case kI32:
        Load32BitExceptionValue(value.gp(), values_array, index, pinned);
        break;
      case kF32: {
        LiftoffRegister tmp_reg =
            pinned.set(__ GetUnusedRegister(kGpReg, pinned));
        Load32BitExceptionValue(tmp_reg.gp(), values_array, index, pinned);
        __ emit_type_conversion(kExprF32ReinterpretI32, value, tmp_reg,
                                nullptr);
        break;
      }
      case kI64:
        Load64BitExceptionValue(value, values_array, index, pinned);
        break;
      case kF64: {
        RegClass rc_i64 = reg_class_for(kI64);
        LiftoffRegister tmp_reg =
            pinned.set(__ GetUnusedRegister(rc_i64, pinned));
        Load64BitExceptionValue(tmp_reg, values_array, index, pinned);
        __ emit_type_conversion(kExprF64ReinterpretI64, value, tmp_reg,
                                nullptr);
        break;
      }
      case kS128: {
        LiftoffRegister tmp_reg =
            pinned.set(__ GetUnusedRegister(kGpReg, pinned));
        Load32BitExceptionValue(tmp_reg.gp(), values_array, index, pinned);
        __ emit_i32x4_splat(value, tmp_reg);
        for (int lane : {1, 2, 3}) {
          Load32BitExceptionValue(tmp_reg.gp(), values_array, index, pinned);
          __ emit_i32x4_replace_lane(value, value, tmp_reg, lane);
        }
        break;
      }
      case wasm::kRef:
      case wasm::kRefNull: {
        __ LoadTaggedPointer(
            value.gp(), values_array.gp(), no_reg,
            FixedArray::OffsetOfElementAt(*index) - kHeapObjectTag);
        (*index)++;
        break;
      }
      case wasm::kI8:
      case wasm::kI16:
      case wasm::kF16:
      case wasm::kVoid:
      case wasm::kTop:
      case wasm::kBottom:
        UNREACHABLE();
    }
    __ PushRegister(kind, value);
  }

  void GetExceptionValues(FullDecoder* decoder, const VarState& exception_var,
                          const WasmTag* tag) {
    LiftoffRegList pinned;
    CODE_COMMENT("get exception values");
    LiftoffRegister values_array = GetExceptionProperty(
        exception_var, RootIndex::kwasm_exception_values_symbol);
    pinned.set(values_array);
    uint32_t index = 0;
    const WasmTagSig* sig = tag->sig;
    for (ValueType param : sig->parameters()) {
      LoadExceptionValue(param.kind(), values_array, &index, pinned);
    }
    DCHECK_EQ(index,
              WasmExceptionPackage::GetEncodedSize(decoder->module_, tag));
  }

  void EmitLandingPad(FullDecoder* decoder, int handler_offset) {
    if (decoder->current_catch() == -1) return;
    MovableLabel handler{zone_};

    // If we return from the throwing code normally, just skip over the handler.
    Label skip_handler;
    __ emit_jump(&skip_handler);

    // Handler: merge into the catch state, and jump to the catch body.
    CODE_COMMENT("-- landing pad --");
    __ bind(handler.get());
    __ ExceptionHandler();
    if (V8_UNLIKELY(for_debugging_)) {
      // Any pending OSR target was computed for the call's return continuation
      // and is stale on the exception path; clear it so we keep executing the
      // catch body in this code object.
      // We might miss breakpoint updates by staying in the old code.
      // TODO(thibaudm): Get the exception handler address in the new code and
      // jump to it. Maybe by using a second OSR slot on top of kOSRTargetSlot,
      // specifically for exceptional returns.
      __ ResetOSRTarget();
    }
    __ PushException();
    handlers_.push_back({std::move(handler), handler_offset});
    Control* current_try =
        decoder->control_at(decoder->control_depth_of_current_catch());
    DCHECK_NOT_NULL(current_try->try_info);
    if (current_try->try_info->catch_reached) {
      __ MergeStackWith(current_try->try_info->catch_state, 1,
                        LiftoffAssembler::kForwardJump);
    } else {
      current_try->try_info->catch_state = __ MergeIntoNewState(
          __ num_locals(), 1,
          current_try->stack_depth + current_try->num_exceptions,
          LiftoffAssembler::kIncludeLocals);
      current_try->try_info->catch_reached = true;
    }
    __ emit_jump(&current_try->try_info->catch_label);

    __ bind(&skip_handler);
    // Drop the exception.
    __ DropValues(1);
  }

  void Throw(FullDecoder* decoder, const TagIndexImmediate& imm,
             const Value* /* args */) {
    LiftoffRegList pinned;

    // Load the encoded size in a register for the builtin call.
    int encoded_size =
        WasmExceptionPackage::GetEncodedSize(decoder->module_, imm.tag);
    LiftoffRegister encoded_size_reg =
        pinned.set(__ GetUnusedRegister(kGpReg, pinned));
    __ LoadConstant(encoded_size_reg, WasmValue::ForUintPtr(encoded_size));

    // Call the WasmAllocateFixedArray builtin to create the values array.
    CallBuiltin(Builtin::kWasmAllocateFixedArray,
                MakeSig::Returns(kIntPtrKind).Params(kIntPtrKind),
                {VarState{kIntPtrKind, LiftoffRegister{encoded_size_reg}, 0}},
                decoder->position());
    MaybeOSR();

    // The FixedArray for the exception values is now in the first gp return
    // register.
    LiftoffRegister values_array{kReturnRegister0};
    pinned.set(values_array);

    // Now store the exception values in the FixedArray. Do this from last to
    // first value, such that we can just pop them from the value stack.
    CODE_COMMENT("fill values array");
    int index = encoded_size;
    auto* sig = imm.tag->sig;
    for (size_t param_idx = sig->parameter_count(); param_idx > 0;
         --param_idx) {
      ValueType type = sig->GetParam(param_idx - 1);
      StoreExceptionValue(type, values_array.gp(), &index, pinned);
    }
    DCHECK_EQ(0, index);

    // Load the exception tag.
    CODE_COMMENT("load exception tag");
    LiftoffRegister exception_tag =
        pinned.set(__ GetUnusedRegister(kGpReg, pinned));
    LOAD_TAGGED_PTR_INSTANCE_FIELD(exception_tag.gp(), TagsTable, pinned);
    __ LoadTaggedPointer(
        exception_tag.gp(), exception_tag.gp(), no_reg,
        FixedArray::OffsetOfElementAt(imm.index) - kHeapObjectTag);

    // Finally, call WasmThrow.
    Register instance_data = __ cache_state()->cached_instance_data;
    if (instance_data == no_reg) {
      instance_data = __ GetUnusedRegister(kGpReg, pinned).gp();
      __ LoadInstanceDataFromFrame(instance_data);
    }
    CallBuiltin(Builtin::kWasmThrow,
                MakeSig::Params(kIntPtrKind, kIntPtrKind, kRef),
                {VarState{kIntPtrKind, exception_tag, 0},
                 VarState{kIntPtrKind, values_array, 0},
                 VarState{kRef, LiftoffRegister{instance_data}, 0}},
                decoder->position());
    int pc_offset = __ pc_offset_for_safepoint();

    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);

    MaybeOSR();
    EmitLandingPad(decoder, pc_offset);
  }

  void AtomicStoreMem(FullDecoder* decoder, StoreType type,
                      const MemoryAccessImmediate& imm) {
    LiftoffRegList pinned;
    LiftoffRegister value = pinned.set(__ PopToRegister());
    bool i64_offset = imm.memory->is_memory64();
    auto& index_slot = __ cache_state()->stack_state.back();
    DCHECK_EQ(i64_offset ? kI64 : kI32, index_slot.kind());
    uintptr_t offset = imm.offset;
    Register index = no_reg;

    if (IndexStaticallyInBoundsAndAligned(imm.memory, index_slot, type.size(),
                                          &offset)) {
      __ cache_state()->stack_state.pop_back();  // Pop index.
      CODE_COMMENT("atomic store (constant offset)");
    } else {
      LiftoffRegister full_index = __ PopToRegister(pinned);
      index =
          BoundsCheckMem(decoder, imm.memory, type.size(), imm.offset,
                         full_index, pinned, kDoForceCheck, kCheckAlignment);
      pinned.set(index);
      CODE_COMMENT("atomic store");
    }
    Register addr = pinned.set(GetMemoryStart(imm.mem_index, pinned));
    // Preserve `index` on Liftoff's value stack across AtomicStore when tracing
    // so backends that clobber `src` (x64/ia32 xchg) or fixed registers (ARM
    // i64 AtomicOp64) preserve or spill it via normal cache_state() tracking.
    if (V8_UNLIKELY(v8_flags.trace_wasm_memory) && index != no_reg) {
      __ PushRegister(kIntPtrKind, LiftoffRegister{index});
    }
    __ AtomicStore(addr, index, offset, value, type, nullptr, imm.memory_order,
                   {}, i64_offset);
    if (V8_UNLIKELY(v8_flags.trace_wasm_memory)) {
      if (index != no_reg) index = __ PopToRegister().gp();
      TraceMemoryOperation(true, imm.mem_index, type.mem_rep(), index, offset,
                           decoder->position());
    }
  }

  void AtomicLoadMem(FullDecoder* decoder, LoadType type,
                     const MemoryAccessImmediate& imm) {
    ValueKind kind = type.value_type().kind();
    bool i64_offset = imm.memory->is_memory64();
    auto& index_slot = __ cache_state()->stack_state.back();
    DCHECK_EQ(i64_offset ? kI64 : kI32, index_slot.kind());
    uintptr_t offset = imm.offset;
    Register index = no_reg;
    LiftoffRegList pinned;

    if (IndexStaticallyInBoundsAndAligned(imm.memory, index_slot, type.size(),
                                          &offset)) {
      __ cache_state()->stack_state.pop_back();  // Pop index.
      CODE_COMMENT("atomic load (constant offset)");
    } else {
      LiftoffRegister full_index = __ PopToRegister();
      index = BoundsCheckMem(decoder, imm.memory, type.size(), imm.offset,
                             full_index, {}, kDontForceCheck, kCheckAlignment);
      pinned.set(index);
      CODE_COMMENT("atomic load");
    }

    Register addr = pinned.set(GetMemoryStart(imm.mem_index, pinned));
    RegClass rc = reg_class_for(kind);
    LiftoffRegister value = pinned.set(__ GetUnusedRegister(rc, pinned));
    uint32_t trapping_load_pc = 0;
    // Preserve `index` on Liftoff's value stack across AtomicLoad when tracing
    // (e.g. ARM i64 AtomicLoad clobbers fixed r8/r9).
    if (V8_UNLIKELY(v8_flags.trace_wasm_memory) && index != no_reg) {
      __ PushRegister(kIntPtrKind, LiftoffRegister{index});
    }
    __ AtomicLoad(value, addr, index, offset, type, &trapping_load_pc,
                  imm.memory_order, pinned, i64_offset);
    if (V8_UNLIKELY(v8_flags.trace_wasm_memory) && index != no_reg) {
      index = __ PopToRegister(LiftoffRegList{value}).gp();
    }
    if (index != no_reg && imm.memory->bounds_checks == kTrapHandler) {
      DCHECK_NE(trapping_load_pc, 0);
      RegisterTrappingInstruction(decoder, trapping_load_pc);
    }
    __ PushRegister(kind, value);

    if (V8_UNLIKELY(v8_flags.trace_wasm_memory)) {
      TraceMemoryOperation(false, imm.mem_index,
                           type.mem_type().representation(), index, offset,
                           decoder->position());
    }
  }

  void AtomicBinop(
      FullDecoder* decoder, StoreType type, const MemoryAccessImmediate& imm,
      void (LiftoffAssembler::*emit_fn)(Register, Register, uintptr_t,
                                        LiftoffRegister, LiftoffRegister,
                                        StoreType, uint32_t*, bool,
                                        LiftoffAssembler::Endianness)) {
    ValueKind result_kind = type.value_type().kind();
    LiftoffRegList pinned;
    LiftoffRegister value = pinned.set(__ PopToRegister());
#ifdef V8_TARGET_ARCH_IA32
    // We have to reuse the value register as the result register so that we
    // don't run out of registers on ia32. For this we use the value register as
    // the result register if it has no other uses. Otherwise we allocate a new
    // register and let go of the value register to get spilled.
    LiftoffRegister result = value;
    if (__ cache_state()->is_used(value)) {
      result = pinned.set(__ GetUnusedRegister(value.reg_class(), pinned));
      __ Move(result, value, result_kind);
      pinned.clear(value);
      value = result;
    }
#else
    LiftoffRegister result =
        pinned.set(__ GetUnusedRegister(value.reg_class(), pinned));
#endif
    auto& index_slot = __ cache_state()->stack_state.back();
    uintptr_t offset = imm.offset;
    bool i64_offset = imm.memory->is_memory64();
    DCHECK_EQ(i64_offset ? kI64 : kI32, index_slot.kind());
    Register index = no_reg;

    if (IndexStaticallyInBoundsAndAligned(imm.memory, index_slot, type.size(),
                                          &offset)) {
      __ cache_state()->stack_state.pop_back();  // Pop index.
      CODE_COMMENT("atomic binop (constant offset)");
    } else {
      LiftoffRegister full_index = __ PopToRegister(pinned);
      index =
          BoundsCheckMem(decoder, imm.memory, type.size(), imm.offset,
                         full_index, pinned, kDoForceCheck, kCheckAlignment);

      pinned.set(index);
      CODE_COMMENT("atomic binop");
    }

    Register addr = pinned.set(GetMemoryStart(imm.mem_index, pinned));
    (asm_.*emit_fn)(addr, index, offset, value, result, type, nullptr,
                    i64_offset, LiftoffAssembler::kLittle);
    __ PushRegister(result_kind, result);
  }

  void AtomicCompareExchange(FullDecoder* decoder, StoreType type,
                             const MemoryAccessImmediate& imm) {
#ifdef V8_TARGET_ARCH_IA32
    // On ia32 we don't have enough registers to first pop all the values off
    // the stack and then start with the code generation. Instead we do the
    // complete address calculation first, so that the address only needs a
    // single register. Afterwards we load all remaining values into the
    // other registers.
    LiftoffRegister full_index = __ PeekToRegister(2, {});

    Register index =
        BoundsCheckMem(decoder, imm.memory, type.size(), imm.offset, full_index,
                       {}, kDoForceCheck, kCheckAlignment);
    LiftoffRegList pinned{index};

    uintptr_t offset = imm.offset;
    Register addr = pinned.set(__ GetUnusedRegister(kGpReg, pinned)).gp();
    if (imm.mem_index == 0) {
      LOAD_INSTANCE_FIELD(addr, Memory0Start, kSystemPointerSize, pinned);
    } else {
      LOAD_PROTECTED_PTR_INSTANCE_FIELD(addr, MemoryBasesAndSizes, pinned);
      int buffer_offset = OFFSET_OF_DATA_START(ByteArray) - kHeapObjectTag +
                          kSystemPointerSize * imm.mem_index * 2;
      __ LoadFullPointer(addr, addr, buffer_offset);
    }
    __ emit_i32_add(addr, addr, index);
    pinned.clear(LiftoffRegister(index));
    LiftoffRegister new_value = pinned.set(__ PopToRegister(pinned));
    LiftoffRegister expected = pinned.set(__ PopToRegister(pinned));

    // Pop the index from the stack.
    bool i64_offset = imm.memory->is_memory64();
    DCHECK_EQ(i64_offset ? kI64 : kI32,
              __ cache_state()->stack_state.back().kind());
    __ DropValues(1);

    LiftoffRegister result = expected;
    if (__ cache_state()->is_used(result)) __ SpillRegister(result);

    // We already added the index to addr, so we can just pass no_reg to the
    // assembler now.
    __ AtomicCompareExchange(addr, no_reg, offset, expected, new_value, result,
                             type, nullptr, i64_offset);
    __ PushRegister(type.value_type().kind(), result);
    return;
#else
    ValueKind result_kind = type.value_type().kind();
    LiftoffRegList pinned;
    LiftoffRegister new_value = pinned.set(__ PopToRegister(pinned));
    LiftoffRegister expected = pinned.set(__ PopToRegister(pinned));
    LiftoffRegister result =
        pinned.set(__ GetUnusedRegister(reg_class_for(result_kind), pinned));

    auto& index_slot = __ cache_state()->stack_state.back();
    uintptr_t offset = imm.offset;
    bool i64_offset = imm.memory->is_memory64();
    DCHECK_EQ(i64_offset ? kI64 : kI32, index_slot.kind());
    Register index = no_reg;

    if (IndexStaticallyInBoundsAndAligned(imm.memory, index_slot, type.size(),
                                          &offset)) {
      __ cache_state()->stack_state.pop_back();  // Pop index.
      CODE_COMMENT("atomic cmpxchg (constant offset)");
    } else {
      LiftoffRegister full_index = __ PopToRegister(pinned);
      index =
          BoundsCheckMem(decoder, imm.memory, type.size(), imm.offset,
                         full_index, pinned, kDoForceCheck, kCheckAlignment);
      pinned.set(index);
      CODE_COMMENT("atomic cmpxchg");
    }

    Register addr = pinned.set(GetMemoryStart(imm.mem_index, pinned));
    __ AtomicCompareExchange(addr, index, offset, expected, new_value, result,
                             type, nullptr, i64_offset);
    __ PushRegister(result_kind, result);
#endif
  }

  void CallBuiltin(Builtin builtin, const ValueKindSig& sig,
                   std::initializer_list<VarState> params, int position) {
    SCOPED_CODE_COMMENT(
        (std::string{"Call builtin: "} + Builtins::name(builtin)));
    auto interface_descriptor = Builtins::CallInterfaceDescriptorFor(builtin);
    auto* call_descriptor = compiler::Linkage::GetStubCallDescriptor(
        zone_,                                          // zone
        interface_descriptor,                           // descriptor
        interface_descriptor.GetStackParameterCount(),  // stack parameter count
        compiler::CallDescriptor::kNoFlags,             // flags
        compiler::Operator::kNoProperties,              // properties
        StubCallMode::kCallWasmRuntimeStub);            // stub call mode

    __ PrepareBuiltinCall(&sig, call_descriptor, params);
    __ CallBuiltin(builtin);
    if (position != kNoSourcePosition) {
      RecordCallSourcePosition(position);
    }
    DefineSafepoint();
  }

  void AtomicWait(FullDecoder* decoder, ValueKind kind,
                  const MemoryAccessImmediate& imm) {
    {
      LiftoffRegList pinned;
      LiftoffRegister full_index = __ PeekToRegister(2, pinned);

      // Execute bounds and alignment checks upfront to preserve Wasm traps
      // without modifying the value stack before any BigInt conversion.
      BoundsCheckMem(decoder, imm.memory, value_kind_size(kind), imm.offset,
                     full_index, pinned, kDoForceCheck, kCheckAlignment);
    }
    {
      // Convert the top value of the stack (the timeout) from I64 to a BigInt,
      // which we can then pass to the atomic.wait builtin.
      VarState i64_timeout = __ cache_state()->stack_state.back();
      CallBuiltin(
          kNeedI64RegPair ? Builtin::kI32PairToBigInt : Builtin::kI64ToBigInt,
          MakeSig::Returns(kRef).Params(kI64), {i64_timeout},
          decoder->position());
      __ DropValues(1);
      // We put the result on the value stack so that it gets preserved across
      // a potential GC that may get triggered by the BigInt allocation below.
      __ PushRegister(kRef, LiftoffRegister(kReturnRegister0));
    }

    Register expected = no_reg;
    if (kind == kI32) {
      expected = __ PeekToRegister(1, {}).gp();
    } else {
      VarState i64_expected = __ cache_state()->stack_state.end()[-2];
      CallBuiltin(
          kNeedI64RegPair ? Builtin::kI32PairToBigInt : Builtin::kI64ToBigInt,
          MakeSig::Returns(kRef).Params(kI64), {i64_expected},
          decoder->position());
      expected = kReturnRegister0;
    }
    ValueKind expected_kind = kind == kI32 ? kI32 : kRef;

    // Compute index + offset into a fresh pointer-sized register after BigInt
    // conversions. For memory32, zero-extend to uintptr to prevent 64-bit
    // sign-extension of >=2GiB offsets.
    LiftoffRegList pinned{expected};
    LiftoffRegister index = pinned.set(__ PeekToRegister(2, pinned));

    Register index_plus_offset = no_reg;
    if (imm.memory->is_memory64()) {
      DCHECK_IMPLIES(kNeedI64RegPair, index.is_gp_pair());
      // On 32-bit platforms, BoundsCheckMem already trapped if the high word of
      // the 64-bit index was non-zero. The index fits in pointer size.
      Register index_ptrsize = kNeedI64RegPair ? index.low_gp() : index.gp();
      if (imm.offset) {
        index_plus_offset =
            pinned.set(__ GetUnusedRegister(kGpReg, pinned)).gp();
        __ emit_ptrsize_addi(index_plus_offset, index_ptrsize, imm.offset);
      } else {
        index_plus_offset = index_ptrsize;
      }
    } else {
      index_plus_offset = pinned.set(__ GetUnusedRegister(kGpReg, pinned)).gp();
      __ emit_u32_to_uintptr(index_plus_offset, index.gp());
      if (imm.offset) {
        __ emit_ptrsize_addi(index_plus_offset, index_plus_offset, imm.offset);
      }
    }

    VarState timeout = __ cache_state()->stack_state.end()[-1];

    Builtin target = kind == kI32 ? Builtin::kWasmI32AtomicWait
                                  : Builtin::kWasmI64AtomicWait;

    CallBuiltin(target, MakeSig::Params(kI32, kIntPtrKind, expected_kind, kRef),
                {{kI32, static_cast<int32_t>(imm.mem_index), 0},
                 {kIntPtrKind, LiftoffRegister{index_plus_offset}, 0},
                 {expected_kind, LiftoffRegister{expected}, 0},
                 timeout},
                decoder->position());
    // Pop parameters from the value stack.
    __ DropValues(3);

    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);

    __ PushRegister(kI32, LiftoffRegister(kReturnRegister0));
    MaybeOSR();
  }

  void AtomicNotify(FullDecoder* decoder, const MemoryAccessImmediate& imm) {
    LiftoffRegList pinned;
    LiftoffRegister num_waiters_to_wake = pinned.set(__ PopToRegister(pinned));
    LiftoffRegister full_index = __ PopToRegister(pinned);
    Register index_reg =
        BoundsCheckMem(decoder, imm.memory, kInt32Size, imm.offset, full_index,
                       pinned, kDoForceCheck, kCheckAlignment);

    Register mem_start =
        GetMemoryStart(imm.mem_index, pinned | LiftoffRegList{index_reg});
    pinned.set(mem_start);

    // Allocate `addr` disjoint from `num_waiters_to_wake` and `mem_start` (in
    // `pinned`) and from live `cache_state()` registers. Intentionally omit
    // `index_reg` from `pinned`: if `GetUnusedRegister` returns `index_reg`
    // (free or after spilling its `cache_state()` uses), its physical value is
    // still intact for the computation below.
    Register addr = __ GetUnusedRegister(kGpReg, pinned).gp();
    if (imm.memory->is_memory64()) {
      __ emit_ptrsize_add(addr, index_reg, mem_start);
    } else {
      __ emit_u32_to_uintptr(addr, index_reg);
      __ emit_ptrsize_add(addr, addr, mem_start);
    }
    if (uintptr_t offset = imm.offset) {
      __ emit_ptrsize_addi(addr, addr, offset);
    }

    LiftoffRegister result =
        GenerateCCall(kI32,
                      {{kIntPtrKind, LiftoffRegister{addr}, 0},
                       {kI32, num_waiters_to_wake, 0}},
                      ExternalReference::wasm_atomic_notify());

    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);

    __ PushRegister(kI32, result);
  }

#define ATOMIC_STORE_LIST(V)        \
  V(I32AtomicStore, kI32Store)      \
  V(I64AtomicStore, kI64Store)      \
  V(I32AtomicStore8U, kI32Store8)   \
  V(I32AtomicStore16U, kI32Store16) \
  V(I64AtomicStore8U, kI64Store8)   \
  V(I64AtomicStore16U, kI64Store16) \
  V(I64AtomicStore32U, kI64Store32)

#define ATOMIC_LOAD_LIST(V)        \
  V(I32AtomicLoad, kI32Load)       \
  V(I64AtomicLoad, kI64Load)       \
  V(I32AtomicLoad8U, kI32Load8U)   \
  V(I32AtomicLoad16U, kI32Load16U) \
  V(I64AtomicLoad8U, kI64Load8U)   \
  V(I64AtomicLoad16U, kI64Load16U) \
  V(I64AtomicLoad32U, kI64Load32U)

#define ATOMIC_BINOP_INSTRUCTION_LIST(V)         \
  V(Add, I32AtomicAdd, kI32Store)                \
  V(Add, I64AtomicAdd, kI64Store)                \
  V(Add, I32AtomicAdd8U, kI32Store8)             \
  V(Add, I32AtomicAdd16U, kI32Store16)           \
  V(Add, I64AtomicAdd8U, kI64Store8)             \
  V(Add, I64AtomicAdd16U, kI64Store16)           \
  V(Add, I64AtomicAdd32U, kI64Store32)           \
  V(Sub, I32AtomicSub, kI32Store)                \
  V(Sub, I64AtomicSub, kI64Store)                \
  V(Sub, I32AtomicSub8U, kI32Store8)             \
  V(Sub, I32AtomicSub16U, kI32Store16)           \
  V(Sub, I64AtomicSub8U, kI64Store8)             \
  V(Sub, I64AtomicSub16U, kI64Store16)           \
  V(Sub, I64AtomicSub32U, kI64Store32)           \
  V(And, I32AtomicAnd, kI32Store)                \
  V(And, I64AtomicAnd, kI64Store)                \
  V(And, I32AtomicAnd8U, kI32Store8)             \
  V(And, I32AtomicAnd16U, kI32Store16)           \
  V(And, I64AtomicAnd8U, kI64Store8)             \
  V(And, I64AtomicAnd16U, kI64Store16)           \
  V(And, I64AtomicAnd32U, kI64Store32)           \
  V(Or, I32AtomicOr, kI32Store)                  \
  V(Or, I64AtomicOr, kI64Store)                  \
  V(Or, I32AtomicOr8U, kI32Store8)               \
  V(Or, I32AtomicOr16U, kI32Store16)             \
  V(Or, I64AtomicOr8U, kI64Store8)               \
  V(Or, I64AtomicOr16U, kI64Store16)             \
  V(Or, I64AtomicOr32U, kI64Store32)             \
  V(Xor, I32AtomicXor, kI32Store)                \
  V(Xor, I64AtomicXor, kI64Store)                \
  V(Xor, I32AtomicXor8U, kI32Store8)             \
  V(Xor, I32AtomicXor16U, kI32Store16)           \
  V(Xor, I64AtomicXor8U, kI64Store8)             \
  V(Xor, I64AtomicXor16U, kI64Store16)           \
  V(Xor, I64AtomicXor32U, kI64Store32)           \
  V(Exchange, I32AtomicExchange, kI32Store)      \
  V(Exchange, I64AtomicExchange, kI64Store)      \
  V(Exchange, I32AtomicExchange8U, kI32Store8)   \
  V(Exchange, I32AtomicExchange16U, kI32Store16) \
  V(Exchange, I64AtomicExchange8U, kI64Store8)   \
  V(Exchange, I64AtomicExchange16U, kI64Store16) \
  V(Exchange, I64AtomicExchange32U, kI64Store32)

#define ATOMIC_COMPARE_EXCHANGE_LIST(V)       \
  V(I32AtomicCompareExchange, kI32Store)      \
  V(I64AtomicCompareExchange, kI64Store)      \
  V(I32AtomicCompareExchange8U, kI32Store8)   \
  V(I32AtomicCompareExchange16U, kI32Store16) \
  V(I64AtomicCompareExchange8U, kI64Store8)   \
  V(I64AtomicCompareExchange16U, kI64Store16) \
  V(I64AtomicCompareExchange32U, kI64Store32)

  void AtomicOp(FullDecoder* decoder, WasmOpcode opcode, const Value args[],
                const size_t argc, const MemoryAccessImmediate& imm,
                Value* result) {
    switch (opcode) {
#define ATOMIC_STORE_OP(name, type)                \
  case wasm::kExpr##name:                          \
    AtomicStoreMem(decoder, StoreType::type, imm); \
    break;

      ATOMIC_STORE_LIST(ATOMIC_STORE_OP)
#undef ATOMIC_STORE_OP

#define ATOMIC_LOAD_OP(name, type)               \
  case wasm::kExpr##name:                        \
    AtomicLoadMem(decoder, LoadType::type, imm); \
    break;

      ATOMIC_LOAD_LIST(ATOMIC_LOAD_OP)
#undef ATOMIC_LOAD_OP

#define ATOMIC_BINOP_OP(op, name, type)                                        \
  case wasm::kExpr##name:                                                      \
    AtomicBinop(decoder, StoreType::type, imm, &LiftoffAssembler::Atomic##op); \
    break;

      ATOMIC_BINOP_INSTRUCTION_LIST(ATOMIC_BINOP_OP)
#undef ATOMIC_BINOP_OP

#define ATOMIC_COMPARE_EXCHANGE_OP(name, type)            \
  case wasm::kExpr##name:                                 \
    AtomicCompareExchange(decoder, StoreType::type, imm); \
    break;

      ATOMIC_COMPARE_EXCHANGE_LIST(ATOMIC_COMPARE_EXCHANGE_OP)
#undef ATOMIC_COMPARE_EXCHANGE_OP

      case kExprI32AtomicWait:
        AtomicWait(decoder, kI32, imm);
        break;
      case kExprI64AtomicWait:
        AtomicWait(decoder, kI64, imm);
        break;
      case kExprAtomicNotify:
        AtomicNotify(decoder, imm);
        break;
      default:
        UNREACHABLE();
    }
  }

#undef ATOMIC_STORE_LIST
#undef ATOMIC_LOAD_LIST
#undef ATOMIC_BINOP_INSTRUCTION_LIST
#undef ATOMIC_COMPARE_EXCHANGE_LIST

  void AtomicFence(FullDecoder* decoder, const MemoryOrderImmediate& imm) {
    __ AtomicFence(imm.order);
  }

  void Publish(FullDecoder* decoder, const Value& ref) {
    // Overapproximate a release fence with an acquire-release fence.
    __ AtomicFence(AtomicMemoryOrder::kAcqRel);
  }

  void Pause(FullDecoder* decoder) { __ Pause(); }

  void StructAtomicRMW(FullDecoder* decoder, WasmOpcode opcode,
                       const Value& struct_object, const FieldImmediate& field,
                       const Value& field_value, AtomicMemoryOrder order,
                       Value* result) {
    const StructType* struct_type = field.struct_imm.struct_type;
    ValueKind field_kind = struct_type->field(field.field_imm.index).kind();
    int offset = StructFieldOffset(struct_type, field.field_imm.index);
    LiftoffRegList pinned;
    LiftoffRegister value = pinned.set(__ PopToRegister(pinned));
    LiftoffRegister obj = pinned.set(__ PopToRegister(pinned));

    auto [explicit_check, implicit_check] =
        null_checks_for_struct_op(struct_object.type, field.field_imm.index);
    if (explicit_check) {
      MaybeEmitNullCheck(decoder, obj.gp(), pinned, struct_object.type);
    }

// Skip the non-atomic implementation special case on ia32 as it is not needed
// (ia32 doesn't require any alignment for these operation) and there are only
// painfully few registers available on ia32.
#if !V8_TARGET_ARCH_IA32
    if (!field.struct_imm.shared && field_kind == ValueKind::kI64) {
      // On some architectures atomic operations require aligned accesses while
      // unshared objects don't have the required alignment for 64 bit
      // operations.
      LiftoffRegister result_reg =
          pinned.set(__ GetUnusedRegister(reg_class_for(field_kind), pinned));
      LoadObjectField(decoder, result_reg, obj.gp(), no_reg, offset, field_kind,
                      false, implicit_check);
      LiftoffRegister new_value = opcode == kExprStructAtomicExchange
                                      ? value
                                      : pinned.set(__ GetUnusedRegister(
                                            reg_class_for(field_kind), pinned));

      switch (opcode) {
        case kExprStructAtomicAdd:
          __ emit_i64_add(new_value, result_reg, value);
          break;
        case kExprStructAtomicSub:
          __ emit_i64_sub(new_value, result_reg, value);
          break;
        case kExprStructAtomicAnd:
          __ emit_i64_and(new_value, result_reg, value);
          break;
        case kExprStructAtomicOr:
          __ emit_i64_or(new_value, result_reg, value);
          break;
        case kExprStructAtomicXor:
          __ emit_i64_xor(new_value, result_reg, value);
          break;
        case kExprStructAtomicExchange:
          break;
        default:
          UNREACHABLE();
      }
      __ PushRegister(field_kind, result_reg);
      StoreObjectField(decoder, obj.gp(), no_reg, offset, new_value, false,
                       pinned, field_kind);
      return;
    }
#endif  // !V8_TARGET_ARCH_IA32

#ifdef V8_TARGET_ARCH_IA32
    // The tagged atomic exchange needs the value register for the write
    // barrier.
    LiftoffRegister result_reg = value;
    if (opcode != kExprStructAtomicExchange || !is_reference(field_kind)) {
      // We have to reuse the value register as the result register so that we
      // don't run out of registers on ia32. For this we use the value register
      // as the result register if it has no other uses. Otherwise we allocate a
      // new register and let go of the value register to get spilled.
      if (__ cache_state()->is_used(value)) {
        result_reg =
            pinned.set(__ GetUnusedRegister(reg_class_for(field_kind), pinned));
        __ Move(result_reg, value, unpacked(field_kind));
        pinned.clear(value);
        value = result_reg;
      }
    } else {
      result_reg =
          pinned.set(__ GetUnusedRegister(reg_class_for(field_kind), pinned));
    }
#else
    LiftoffRegister result_reg =
        pinned.set(__ GetUnusedRegister(reg_class_for(field_kind), pinned));
#endif
    uint32_t trapping_load_pc = 0;
    switch (opcode) {
      case kExprStructAtomicAdd:
        __ AtomicAdd(obj.gp(), no_reg, offset, value, result_reg,
                     StoreType::ForValueKind(field_kind), &trapping_load_pc,
                     false, LiftoffAssembler::kNative);
        break;
      case kExprStructAtomicSub:
        __ AtomicSub(obj.gp(), no_reg, offset, value, result_reg,
                     StoreType::ForValueKind(field_kind), &trapping_load_pc,
                     false, LiftoffAssembler::kNative);
        break;
      case kExprStructAtomicAnd:
        __ AtomicAnd(obj.gp(), no_reg, offset, value, result_reg,
                     StoreType::ForValueKind(field_kind), &trapping_load_pc,
                     false, LiftoffAssembler::kNative);
        break;
      case kExprStructAtomicOr:
        __ AtomicOr(obj.gp(), no_reg, offset, value, result_reg,
                    StoreType::ForValueKind(field_kind), &trapping_load_pc,
                    false, LiftoffAssembler::kNative);
        break;
      case kExprStructAtomicXor:
        __ AtomicXor(obj.gp(), no_reg, offset, value, result_reg,
                     StoreType::ForValueKind(field_kind), &trapping_load_pc,
                     false, LiftoffAssembler::kNative);
        break;
      case kExprStructAtomicExchange:
        if (is_reference(field_kind)) {
          __ AtomicExchangeTaggedPointer(obj.gp(), no_reg, offset, value,
                                         result_reg, &trapping_load_pc, pinned);
          break;
        }
        __ AtomicExchange(obj.gp(), no_reg, offset, value, result_reg,
                          StoreType::ForValueKind(field_kind),
                          &trapping_load_pc, false, LiftoffAssembler::kNative);
        break;
      default:
        UNREACHABLE();
    }
    if (implicit_check) {
      RegisterTrappingInstruction(decoder, trapping_load_pc);
    }
    __ PushRegister(unpacked(field_kind), result_reg);
  }

  void StructAtomicCompareExchange(FullDecoder* decoder, WasmOpcode opcode,
                                   const Value& struct_object,
                                   const FieldImmediate& field,
                                   const Value& expected_val,
                                   const Value& new_val,
                                   AtomicMemoryOrder order, Value* result) {
    const StructType* struct_type = field.struct_imm.struct_type;
    ValueKind field_kind = struct_type->field(field.field_imm.index).kind();
    int offset = StructFieldOffset(struct_type, field.field_imm.index);
    auto [explicit_check, implicit_check] =
        null_checks_for_struct_op(struct_object.type, field.field_imm.index);

#if V8_TARGET_ARCH_IA32
    DCHECK(!implicit_check);  // No trap handler on 32-bit.
    // Instead of first popping all inputs into registers, emit an early null
    // check on ia32 (as the null check requires yet another register which
    // isn't available otherwise.)
    if (explicit_check) {
      LiftoffRegList pinned;
      LiftoffRegister obj = pinned.set(__ PeekToRegister(2, pinned));
      MaybeEmitNullCheck(decoder, obj.gp(), pinned, struct_object.type);
    }

    LiftoffRegList pinned;
    LiftoffRegister new_value = pinned.set(__ PopToRegister(pinned));
    LiftoffRegister expected_value = pinned.set(__ PopToRegister(pinned));
    LiftoffRegister obj = pinned.set(__ PopToRegister(pinned));

    LiftoffRegister result_reg = expected_value;
    if (__ cache_state()->is_used(result_reg)) {
      __ SpillRegister(result_reg);
    }
#else   // V8_TARGET_ARCH_IA32

    LiftoffRegList pinned;
    LiftoffRegister new_value = pinned.set(__ PopToRegister(pinned));
    LiftoffRegister expected_value = pinned.set(__ PopToRegister(pinned));
    LiftoffRegister obj = pinned.set(__ PopToRegister(pinned));

    if (explicit_check) {
      MaybeEmitNullCheck(decoder, obj.gp(), pinned, struct_object.type);
    }

    // Special implementation for unshared objects which don't guarantee aligned
    // i64 values.
    if (!field.struct_imm.shared && field_kind == ValueKind::kI64) {
      LiftoffRegister result_reg =
          pinned.set(__ GetUnusedRegister(reg_class_for(field_kind), pinned));
      LoadObjectField(decoder, result_reg, obj.gp(), no_reg, offset, field_kind,
                      false, implicit_check);
      {
        Label end;
        FREEZE_STATE(frozen);
        if constexpr (Is64()) {
          __ emit_cond_jump(kNotEqual, &end, field_kind, result_reg.gp(),
                            expected_value.gp(), frozen);
        } else {
          DCHECK(result_reg.is_gp_pair());
          DCHECK(expected_value.is_gp_pair());
          __ emit_cond_jump(kNotEqual, &end, kI32, result_reg.high_gp(),
                            expected_value.high_gp(), frozen);
          __ emit_cond_jump(kNotEqual, &end, kI32, result_reg.low_gp(),
                            expected_value.low_gp(), frozen);
        }
        StoreObjectField(decoder, obj.gp(), no_reg, offset, new_value, false,
                         pinned, field_kind);
        __ bind(&end);
      }
      __ PushRegister(field_kind, result_reg);
      return;
    }

    LiftoffRegister result_reg =
        pinned.set(__ GetUnusedRegister(reg_class_for(field_kind), pinned));
#endif  // V8_TARGET_ARCH_IA32

    uint32_t trapping_load_pc = 0;
    if (is_reference(field_kind)) {
      __ AtomicCompareExchangeTaggedPointer(
          obj.gp(), no_reg, offset, expected_value, new_value, result_reg,
          &trapping_load_pc, pinned);
    } else {
      __ AtomicCompareExchange(
          obj.gp(), no_reg, offset, expected_value, new_value, result_reg,
          StoreType::ForValueKind(field_kind), &trapping_load_pc, false,
          LiftoffAssembler::kNative);
    }
    if (implicit_check) {
      RegisterTrappingInstruction(decoder, trapping_load_pc);
    }
    __ PushRegister(unpacked(field_kind), result_reg);
  }

  void StructWait(FullDecoder* decoder, const Value& /* struct_obj */,
                  const FieldImmediate& imm, const Value& /* waitqueue */,
                  const Value& expected_value_arg,
                  const Value& /* timeout_ns */, Value* /* result */) {
    ValueKind kind = expected_value_arg.type.kind();
    DCHECK(kind == kI32 || kind == kI64 || is_reference(kind));
    VarState timeout_ns_i64 = __ PopVarState();

    // Convert the timeout from I64 to a BigInt.
    CallBuiltin(
        kNeedI64RegPair ? Builtin::kI32PairToBigInt : Builtin::kI64ToBigInt,
        MakeSig::Returns(kRef).Params(kI64), {timeout_ns_i64},
        decoder->position());

    VarState timeout{kRef, LiftoffRegister{kReturnRegister0}, 0};
    VarState expected_value = __ cache_state()->stack_state.back();
    if (kind == kI64) {
      // Put the timeout BigInt on the value stack so that it gets preserved
      // across a potential GC triggered by the BigInt allocation below.
      __ PushRegister(kRef, LiftoffRegister{kReturnRegister0});
      CallBuiltin(
          kNeedI64RegPair ? Builtin::kI32PairToBigInt : Builtin::kI64ToBigInt,
          MakeSig::Returns(kRef).Params(kI64), {expected_value},
          decoder->position());
      timeout = __ PopVarState();
      // Replace untagged expected_value with allocated BigInt:
      __ DropValues(1);
      expected_value = VarState{kRef, LiftoffRegister{kReturnRegister0}, 0};
    } else {
      expected_value = __ PopVarState();
    }

    // We need to pop these values after the previous builtin call(s),
    // because register VarStates will get spilled and registers will be
    // overwritten by them.
    VarState waitqueue = __ PopVarState();
    VarState struct_obj = __ PopVarState();

    int offset = WasmStruct::FieldOffset(imm.struct_imm.struct_type,
                                         imm.field_imm.index);
    Builtin target = kind == kI32   ? Builtin::kWasmManagedObjectWait32
                     : kind == kI64 ? Builtin::kWasmManagedObjectWait64
                                    : Builtin::kWasmManagedObjectWaitRef;
    ValueKind expected_kind = kind == kI32 ? kI32 : kRef;
    // Null check happens within the builtin.
    CallBuiltin(
        target,
        MakeSig::Params(kRef, kI32, expected_kind, kRef, kRef).Returns(kI32),
        {struct_obj, VarState{kI32, offset, 0}, expected_value, waitqueue,
         timeout},
        decoder->position());
    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);
    __ PushRegister(kI32, LiftoffRegister{kReturnRegister0});
    MaybeOSR();
  }

  void ArrayWait(FullDecoder* decoder, const Value& array_obj,
                 const ArrayIndexImmediate& /* imm */,
                 const Value& /* waitqueue */, const Value& /* index */,
                 const Value& expected_value_arg, const Value& /* timeout_ns */,
                 Value* /* result */) {
    ValueKind kind = expected_value_arg.type.kind();
    DCHECK(kind == kI32 || kind == kI64 || is_reference(kind));
    VarState timeout_ns_i64 = __ PopVarState();

    // Convert the timeout from I64 to a BigInt.
    CallBuiltin(
        kNeedI64RegPair ? Builtin::kI32PairToBigInt : Builtin::kI64ToBigInt,
        MakeSig::Returns(kRef).Params(kI64), {timeout_ns_i64},
        decoder->position());

    VarState timeout{kRef, LiftoffRegister{kReturnRegister0}, 0};
    VarState expected_value = __ cache_state()->stack_state.back();
    if (kind == kI64) {
      // Put the timeout BigInt on the value stack so that it gets preserved
      // across a potential GC triggered by the BigInt allocation below.
      __ PushRegister(kRef, LiftoffRegister{kReturnRegister0});
      CallBuiltin(
          kNeedI64RegPair ? Builtin::kI32PairToBigInt : Builtin::kI64ToBigInt,
          MakeSig::Returns(kRef).Params(kI64), {expected_value},
          decoder->position());
      timeout = __ PopVarState();
      // Replace untagged expected_value with allocated BigInt:
      __ DropValues(1);
      expected_value = VarState{kRef, LiftoffRegister{kReturnRegister0}, 0};
    } else {
      expected_value = __ PopVarState();
    }

    // We need to pop these values after the previous builtin call(s),
    // because register VarStates will get spilled and registers will be
    // overwritten by them.
    LiftoffRegList pinned{kReturnRegister0};
    LiftoffRegister index = pinned.set(__ PopToModifiableRegister(pinned));
    VarState waitqueue = __ PopVarState();
    if (waitqueue.is_reg()) pinned.set(waitqueue.reg());
    LiftoffRegister array = pinned.set(__ PopToRegister(pinned));

    if (null_check_strategy_ == compiler::NullCheckStrategy::kExplicit) {
      MaybeEmitNullCheck(decoder, array.gp(), pinned, array_obj.type);
    }
    bool implicit_null_check =
        array_obj.type.is_nullable() &&
        null_check_strategy_ == compiler::NullCheckStrategy::kTrapHandler;
    BoundsCheckArray(decoder, implicit_null_check, array, index, pinned);

    int elem_size_shift = value_kind_size_log2(kind);
    DCHECK_NE(elem_size_shift, 0);
    __ emit_i32_shli(index.gp(), index.gp(), elem_size_shift);
    __ emit_i32_addi(index.gp(), index.gp(),
                     WasmArray::HeaderSize(array_obj.type.is_shared()));

    Builtin target = kind == kI32   ? Builtin::kWasmManagedObjectWait32
                     : kind == kI64 ? Builtin::kWasmManagedObjectWait64
                                    : Builtin::kWasmManagedObjectWaitRef;
    ValueKind expected_kind = kind == kI32 ? kI32 : kRef;
    // Waitqueue null check happens within the builtin.
    CallBuiltin(
        target,
        MakeSig::Params(kRef, kI32, expected_kind, kRef, kRef).Returns(kI32),
        {VarState{kRef, array, 0}, VarState{kI32, index, 0}, expected_value,
         waitqueue, timeout},
        decoder->position());
    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);
    __ PushRegister(kI32, LiftoffRegister{kReturnRegister0});
    MaybeOSR();
  }

  void WaitqueueNotify(FullDecoder* decoder, const Value& waitqueue,
                       const Value& /* max_waiters */, Value* /* result */) {
    LiftoffRegList pinned;
    LiftoffRegister max_waiters = pinned.set(__ PopToRegister(pinned));
    LiftoffRegister waitqueue_reg = pinned.set(__ PopToRegister(pinned));

    MaybeEmitNullCheck(decoder, waitqueue_reg.gp(), pinned, waitqueue.type);

    LiftoffRegister result = GenerateCCall(
        kI32,
        {VarState{kRefNull, waitqueue_reg, 0}, VarState{kI32, max_waiters, 0}},
        ExternalReference::wasm_waitqueue_notify());
    __ PushRegister(kI32, result);
  }

  void WaitqueueNew(FullDecoder* decoder, Value* /* result */) {
    CallBuiltin(Builtin::kWasmWaitqueueNew, MakeSig::Returns(kRef), {},
                decoder->position());
    __ PushRegister(kRef, LiftoffRegister{kReturnRegister0});
  }

  void ArrayAtomicRMW(FullDecoder* decoder, WasmOpcode opcode,
                      const Value& array_obj, const ArrayIndexImmediate& imm,
                      const Value& index_val, const Value& value_val,
                      AtomicMemoryOrder order, Value* result) {
    LiftoffRegList pinned;
#ifdef V8_TARGET_ARCH_IA32
    LiftoffRegister value = pinned.set(__ PopToModifiableRegister(pinned));
#else
    LiftoffRegister value = pinned.set(__ PopToRegister(pinned));
#endif
    LiftoffRegister index = pinned.set(__ PopToModifiableRegister(pinned));
    LiftoffRegister array = pinned.set(__ PopToRegister(pinned));
    if (null_check_strategy_ == compiler::NullCheckStrategy::kExplicit) {
      MaybeEmitNullCheck(decoder, array.gp(), pinned, array_obj.type);
    }
    bool implicit_null_check =
        array_obj.type.is_nullable() &&
        null_check_strategy_ == compiler::NullCheckStrategy::kTrapHandler;
    BoundsCheckArray(decoder, implicit_null_check, array, index, pinned);
    ValueKind elem_kind = imm.array_type->element_type().kind();
    if (!CheckSupportedType(decoder, elem_kind, "array load")) return;
    int elem_size_shift = value_kind_size_log2(elem_kind);
    if (elem_size_shift != 0) {
      __ emit_i32_shli(index.gp(), index.gp(), elem_size_shift);
    }

    const int offset =
        WasmArray::HeaderSize(imm.array_type->is_shared()) - kHeapObjectTag;

    // Skip the non-atomic implementation special case on ia32 as it is not
    // needed (ia32 doesn't require any alignment for these operation) and there
    // are only painfully few registers available on ia32.
#if !V8_TARGET_ARCH_IA32
    if (!array_obj.type.is_shared() && elem_kind == ValueKind::kI64) {
      // On some architectures atomic operations require aligned accesses while
      // unshared objects don't have the required alignment for 64 bit
      // operations.
      LiftoffRegister result_reg =
          pinned.set(__ GetUnusedRegister(reg_class_for(elem_kind), pinned));
      LoadObjectField(decoder, result_reg, array.gp(), index.gp(), offset,
                      elem_kind, true, false);
      LiftoffRegister new_value = opcode == kExprArrayAtomicExchange
                                      ? value
                                      : pinned.set(__ GetUnusedRegister(
                                            reg_class_for(elem_kind), pinned));
      switch (opcode) {
        case kExprArrayAtomicAdd:
          __ emit_i64_add(new_value, result_reg, value);
          break;
        case kExprArrayAtomicSub:
          __ emit_i64_sub(new_value, result_reg, value);
          break;
        case kExprArrayAtomicAnd:
          __ emit_i64_and(new_value, result_reg, value);
          break;
        case kExprArrayAtomicOr:
          __ emit_i64_or(new_value, result_reg, value);
          break;
        case kExprArrayAtomicXor:
          __ emit_i64_xor(new_value, result_reg, value);
          break;
        case kExprArrayAtomicExchange:
          break;
        default:
          UNREACHABLE();
      }
      __ PushRegister(elem_kind, result_reg);
      StoreObjectField(decoder, array.gp(), index.gp(), offset, new_value,
                       false, pinned, elem_kind);
      return;
    }
#endif  // !V8_TARGET_ARCH_IA32

#ifdef V8_TARGET_ARCH_IA32
    // The tagged atomic exchange needs the value register for the write
    // barrier.
    const bool preserve_value_reg =
        opcode == kExprArrayAtomicExchange && is_reference(elem_kind);
    LiftoffRegister result_reg =
        preserve_value_reg
            ? pinned.set(__ GetUnusedRegister(reg_class_for(elem_kind), pinned))
            : value;
#else
    LiftoffRegister result_reg =
        pinned.set(__ GetUnusedRegister(reg_class_for(elem_kind), pinned));
#endif
    switch (opcode) {
      case kExprArrayAtomicAdd:
        __ AtomicAdd(array.gp(), index.gp(), offset, value, result_reg,
                     StoreType::ForValueKind(elem_kind), nullptr, false,
                     LiftoffAssembler::kNative);
        break;
      case kExprArrayAtomicSub:
        __ AtomicSub(array.gp(), index.gp(), offset, value, result_reg,
                     StoreType::ForValueKind(elem_kind), nullptr, false,
                     LiftoffAssembler::kNative);
        break;
      case kExprArrayAtomicAnd:
        __ AtomicAnd(array.gp(), index.gp(), offset, value, result_reg,
                     StoreType::ForValueKind(elem_kind), nullptr, false,
                     LiftoffAssembler::kNative);
        break;
      case kExprArrayAtomicOr:
        __ AtomicOr(array.gp(), index.gp(), offset, value, result_reg,
                    StoreType::ForValueKind(elem_kind), nullptr, false,
                    LiftoffAssembler::kNative);
        break;
      case kExprArrayAtomicXor:
        __ AtomicXor(array.gp(), index.gp(), offset, value, result_reg,
                     StoreType::ForValueKind(elem_kind), nullptr, false,
                     LiftoffAssembler::kNative);
        break;
      case kExprArrayAtomicExchange:
        if (is_reference(elem_kind)) {
          __ AtomicExchangeTaggedPointer(array.gp(), index.gp(), offset, value,
                                         result_reg, nullptr, pinned);
          break;
        }
        __ AtomicExchange(array.gp(), index.gp(), offset, value, result_reg,
                          StoreType::ForValueKind(elem_kind), nullptr, false,
                          LiftoffAssembler::kNative);
        break;
      default:
        UNREACHABLE();
    }
    __ PushRegister(elem_kind, result_reg);
  }

  void ArrayAtomicCompareExchange(FullDecoder* decoder, WasmOpcode opcode,
                                  const Value& array_obj,
                                  const ArrayIndexImmediate& imm,
                                  const Value& index_val,
                                  const Value& expected_val,
                                  const Value& new_val, AtomicMemoryOrder order,
                                  Value* result) {
    const int offset =
        WasmArray::HeaderSize(imm.array_type->is_shared()) - kHeapObjectTag;
#if V8_TARGET_ARCH_IA32
    // This is an ia32-specific implementation that tries to use as few
    // registers as possible, so that it works with i64 values lowered to
    // register pairs.
    LiftoffRegList pinned;
    std::optional<LiftoffRegister> array =
        pinned.set(__ PeekToRegister(3, pinned));
    DCHECK_EQ(null_check_strategy_, compiler::NullCheckStrategy::kExplicit);
    MaybeEmitNullCheck(decoder, array->gp(), pinned, array_obj.type);

    std::optional<LiftoffRegister> index =
        pinned.set(__ PeekToRegister(2, pinned));

    const bool implicit_null_check = false;
    BoundsCheckArray(decoder, implicit_null_check, *array, *index, pinned);
    ValueKind elem_kind = imm.array_type->element_type().kind();
    if (!CheckSupportedType(decoder, elem_kind, "array load")) return;

    // As we don't have `PeekToModifiableRegister`, allocate a new register for
    // the scaled index (or for `array + scaled_index` for non-reference types,
    // where i64 values need register pairs and no write barrier is emitted).
    LiftoffRegister offset_or_mem_location =
        pinned.set(__ GetUnusedRegister(kGpReg, pinned));
    int elem_size_shift = value_kind_size_log2(elem_kind);
    if (is_reference(elem_kind)) {
      DCHECK_NE(elem_size_shift, 0);
      __ emit_i32_shli(offset_or_mem_location.gp(), index->gp(),
                       elem_size_shift);
    } else if (elem_size_shift != 0) {
      __ emit_i32_shli(offset_or_mem_location.gp(), index->gp(),
                       elem_size_shift);
      __ emit_i32_add(offset_or_mem_location.gp(), offset_or_mem_location.gp(),
                      array->gp());
      pinned.clear(*array);
      array = {};
    } else {
      __ emit_i32_add(offset_or_mem_location.gp(), array->gp(), index->gp());
      pinned.clear(*array);
      array = {};
    }
    pinned.clear(*index);
    index = {};

    LiftoffRegister new_value = pinned.set(__ PopToRegister(pinned));
    LiftoffRegister expected_value =
        pinned.set(__ PopToModifiableRegister(pinned));
    __ DropValues(2);  // index, array.

    LiftoffRegister result_reg = expected_value;
    if (is_reference(elem_kind)) {
      __ AtomicCompareExchangeTaggedPointer(
          array->gp(), offset_or_mem_location.gp(), offset, expected_value,
          new_value, result_reg, nullptr, pinned);
    } else {
      __ AtomicCompareExchange(offset_or_mem_location.gp(), no_reg, offset,
                               expected_value, new_value, result_reg,
                               StoreType::ForValueKind(elem_kind), nullptr,
                               false, LiftoffAssembler::kNative);
    }
    __ PushRegister(elem_kind, result_reg);
#else
    LiftoffRegList pinned;
    LiftoffRegister new_value = pinned.set(__ PopToRegister(pinned));
    LiftoffRegister expected_value = pinned.set(__ PopToRegister(pinned));
    LiftoffRegister index = pinned.set(__ PopToModifiableRegister(pinned));
    LiftoffRegister array = pinned.set(__ PopToRegister(pinned));
    if (null_check_strategy_ == compiler::NullCheckStrategy::kExplicit) {
      MaybeEmitNullCheck(decoder, array.gp(), pinned, array_obj.type);
    }
    bool implicit_null_check =
        array_obj.type.is_nullable() &&
        null_check_strategy_ == compiler::NullCheckStrategy::kTrapHandler;
    BoundsCheckArray(decoder, implicit_null_check, array, index, pinned);
    ValueKind elem_kind = imm.array_type->element_type().kind();
    if (!CheckSupportedType(decoder, elem_kind, "array load")) return;
    int elem_size_shift = value_kind_size_log2(elem_kind);
    if (elem_size_shift != 0) {
      __ emit_i32_shli(index.gp(), index.gp(), elem_size_shift);
    }

    // Special implementation for unshared objects which don't guarantee aligned
    // i64 values.
    if (!array_obj.type.is_shared() && elem_kind == ValueKind::kI64) {
      LiftoffRegister result_reg =
          pinned.set(__ GetUnusedRegister(reg_class_for(elem_kind), pinned));
      LoadObjectField(decoder, result_reg, array.gp(), index.gp(), offset,
                      elem_kind, true, false);
      {
        Label end;
        FREEZE_STATE(frozen);
        if constexpr (Is64()) {
          __ emit_cond_jump(kNotEqual, &end, elem_kind, result_reg.gp(),
                            expected_value.gp(), frozen);
        } else {
          DCHECK(result_reg.is_gp_pair());
          DCHECK(expected_value.is_gp_pair());
          __ emit_cond_jump(kNotEqual, &end, kI32, result_reg.high_gp(),
                            expected_value.high_gp(), frozen);
          __ emit_cond_jump(kNotEqual, &end, kI32, result_reg.low_gp(),
                            expected_value.low_gp(), frozen);
        }
        StoreObjectField(decoder, array.gp(), index.gp(), offset, new_value,
                         false, pinned, elem_kind);
        __ bind(&end);
      }
      __ PushRegister(elem_kind, result_reg);
      return;
    }

    LiftoffRegister result_reg =
        pinned.set(__ GetUnusedRegister(reg_class_for(elem_kind), pinned));
    Register offset_reg = index.gp();
    if (is_reference(elem_kind)) {
      __ AtomicCompareExchangeTaggedPointer(array.gp(), offset_reg, offset,
                                            expected_value, new_value,
                                            result_reg, nullptr, pinned);
    } else {
      __ AtomicCompareExchange(array.gp(), offset_reg, offset, expected_value,
                               new_value, result_reg,
                               StoreType::ForValueKind(elem_kind), nullptr,
                               false, LiftoffAssembler::kNative);
    }
    __ PushRegister(elem_kind, result_reg);
#endif
  }

  // Pop a VarState and if needed transform it to an intptr.
  // When truncating from u64 to u32, the {*high_word} is updated to contain
  // the ORed combination of all high words.
  VarState PopIndexToVarState(Register* high_word, LiftoffRegList* pinned) {
    VarState slot = __ PopVarState();
    const bool is_64bit_value = slot.kind() == kI64;
    // For memory32 on a 32-bit system or memory64 on a 64-bit system, there is
    // nothing to do.
    if (Is64() == is_64bit_value) {
      if (slot.is_reg()) pinned->set(slot.reg());
      return slot;
    }

    // {kI64} constants will be stored as 32-bit integers in the {VarState} and
    // will be sign-extended later. Hence we can return constants if they are
    // positive (such that sign-extension and zero-extension are identical).
    if (slot.is_const() && (kIntPtrKind == kI32 || slot.i32_const() >= 0)) {
      return {kIntPtrKind, slot.i32_const(), 0};
    }

    // For memory32 on 64-bit hosts, zero-extend.
    if constexpr (Is64()) {
      DCHECK(!is_64bit_value);  // Handled above.
      LiftoffRegister reg = __ LoadToModifiableRegister(slot, *pinned);
      __ emit_u32_to_uintptr(reg.gp(), reg.gp());
      pinned->set(reg);
      return {kIntPtrKind, reg, 0};
    }

    // For memory64 on 32-bit systems, combine all high words for a zero-check
    // and only use the low words afterwards. This keeps the register pressure
    // manageable.
    DCHECK(is_64bit_value && !Is64());  // Other cases are handled above.
    LiftoffRegister reg = __ LoadToRegister(slot, *pinned);
    pinned->set(reg.low());
    if (*high_word == no_reg) {
      // Choose a register to hold the (combination of) high word(s). It cannot
      // be one of the pinned registers, and it cannot be used in the value
      // stack.
      *high_word =
          !pinned->has(reg.high()) && __ cache_state()->is_free(reg.high())
              ? reg.high().gp()
              : __ GetUnusedRegister(kGpReg, *pinned).gp();
      pinned->set(*high_word);
      if (*high_word != reg.high_gp()) {
        __ Move(*high_word, reg.high_gp(), kI32);
      }
    } else if (*high_word != reg.high_gp()) {
      // Combine the new high word into existing high words.
      __ emit_i32_or(*high_word, *high_word, reg.high_gp());
    }
    return {kIntPtrKind, reg.low(), 0};
  }

  // This is a helper function that traps with TableOOB if any bit is set in
  // `high_word`. It is meant to be used after `PopIndexToVarState()` to check
  // if the conversion was valid.
  // Note that this is suboptimal as we add an OOL code for this special
  // condition, and there's also another conditional trap in the caller builtin.
  // However, it only applies for the rare case of 32-bit platforms with
  // table64.
  void CheckHighWordEmptyForTableType(FullDecoder* decoder,
                                      const Register high_word,
                                      LiftoffRegList* pinned) {
    if constexpr (Is64()) {
      DCHECK_EQ(no_reg, high_word);
      return;
    }
    if (high_word == no_reg) return;

    OolTrapLabel trap =
        AddOutOfLineTrap(decoder, Builtin::kThrowWasmTrapTableOutOfBounds);
    __ emit_cond_jump(kNotZero, trap.label(), kI32, high_word, no_reg,
                      trap.frozen());
    // Clearing `high_word` is safe because this never aliases with another
    // in-use register, see `PopIndexToVarState()`.
    pinned->clear(high_word);
  }

  // Same as {PopIndexToVarState}, but can take a VarState in the middle of the
  // stack without popping it.
  // For 64-bit values on 32-bit systems, the resulting VarState will contain a
  // single register whose value will be kMaxUint32 if the high word had any
  // bits set.
  VarState IndexToVarStateSaturating(int stack_index, LiftoffRegList* pinned) {
    DCHECK_LE(0, stack_index);
    DCHECK_LT(stack_index, __ cache_state()->stack_height());
    VarState& slot = __ cache_state()->stack_state.end()[-1 - stack_index];
    const bool is_mem64 = slot.kind() == kI64;
    // For memory32 on a 32-bit system or memory64 on a 64-bit system, there is
    // nothing to do.
    if ((kSystemPointerSize == kInt64Size) == is_mem64) {
      if (slot.is_reg()) pinned->set(slot.reg());
      return slot;
    }

    // {kI64} constants will be stored as 32-bit integers in the {VarState} and
    // will be sign-extended later. Hence we can return constants if they are
    // positive (such that sign-extension and zero-extension are identical).
    if (slot.is_const() && (kIntPtrKind == kI32 || slot.i32_const() >= 0)) {
      return {kIntPtrKind, slot.i32_const(), 0};
    }

    LiftoffRegister reg = __ LoadToModifiableRegister(slot, *pinned);
    // For memory32 on 64-bit hosts, zero-extend.
    if constexpr (Is64()) {
      DCHECK(!is_mem64);  // Handled above.
      __ emit_u32_to_uintptr(reg.gp(), reg.gp());
      pinned->set(reg);
      return {kIntPtrKind, reg, 0};
    }

    // For memory64 on 32-bit systems, saturate the low word.
    DCHECK(is_mem64);  // Other cases are handled above.
    DCHECK_EQ(kSystemPointerSize, kInt32Size);
    pinned->set(reg.low());
    Label ok;
    FREEZE_STATE(frozen);
    __ emit_cond_jump(kZero, &ok, kI32, reg.high().gp(), no_reg, frozen);
    __ LoadConstant(reg.low(), WasmValue{kMaxUInt32});
    __ emit_jump(&ok);
    __ bind(&ok);
    return {kIntPtrKind, reg.low(), 0};
  }

  // Same as {PopIndexToVarState}, but saturates 64-bit values on 32-bit
  // platforms like {IndexToVarStateSaturating}.
  VarState PopIndexToVarStateSaturating(LiftoffRegList* pinned) {
    VarState result = IndexToVarStateSaturating(0, pinned);
    __ DropValues(1);
    return result;
  }

  // The following functions are to be used inside a DCHECK. They always return
  // true and will fail internally on a detected inconsistency.
#ifdef DEBUG
  // Checks that the top-of-stack value matches the declared memory (64-bit or
  // 32-bit).
  bool MatchingMemTypeOnTopOfStack(const WasmMemory* memory) {
    return MatchingAddressTypeOnTopOfStack(memory->is_memory64());
  }

  // Checks that the top-of-stack value matches the expected bitness.
  bool MatchingAddressTypeOnTopOfStack(bool expect_64bit_value) {
    DCHECK_LT(0, __ cache_state()->stack_height());
    ValueKind expected_kind = expect_64bit_value ? kI64 : kI32;
    DCHECK_EQ(expected_kind, __ cache_state()->stack_state.back().kind());
    return true;
  }

  bool MatchingMemType(const WasmMemory* memory, int stack_index) {
    DCHECK_LE(0, stack_index);
    DCHECK_LT(stack_index, __ cache_state()->stack_state.size());
    ValueKind expected_kind = memory->is_memory64() ? kI64 : kI32;
    DCHECK_EQ(expected_kind,
              __ cache_state()->stack_state.end()[-1 - stack_index].kind());
    return true;
  }
#endif

  void MemoryInit(FullDecoder* decoder, const MemoryInitImmediate& imm,
                  const Value&, const Value&, const Value&) {
    FuzzerChargeSteps(decoder, 0);
    Register mem_offsets_high_word = no_reg;
    LiftoffRegList pinned;
    VarState size = __ PopVarState();
    if (size.is_reg()) pinned.set(size.reg());
    VarState src = __ PopVarState();
    if (src.is_reg()) pinned.set(src.reg());
    DCHECK(MatchingMemTypeOnTopOfStack(imm.memory.memory));
    VarState dst = PopIndexToVarState(&mem_offsets_high_word, &pinned);

    Register instance_data = __ cache_state()->cached_instance_data;
    if (instance_data == no_reg) {
      instance_data = __ GetUnusedRegister(kGpReg, pinned).gp();
      __ LoadInstanceDataFromFrame(instance_data);
    }
    pinned.set(instance_data);

    // TODO(crbug.com/41480344): The stack state in the OOL code should reflect
    // the state before popping any values (for a better debugging experience).
    if (mem_offsets_high_word != no_reg) {
      // If any high word has bits set, jump to the OOB trap.
      OolTrapLabel trap =
          AddOutOfLineTrap(decoder, Builtin::kThrowWasmTrapMemOutOfBounds);
      __ emit_cond_jump(kNotZero, trap.label(), kI32, mem_offsets_high_word,
                        no_reg, trap.frozen());
      pinned.clear(mem_offsets_high_word);
    }

    LiftoffRegister result =
        GenerateCCall(kI32,
                      {{kIntPtrKind, LiftoffRegister{instance_data}, 0},
                       {kI32, static_cast<int32_t>(imm.memory.index), 0},
                       dst,
                       src,
                       {kI32, static_cast<int32_t>(imm.data_segment.index), 0},
                       size},
                      ExternalReference::wasm_memory_init());
    OolTrapLabel trap =
        AddOutOfLineTrap(decoder, Builtin::kThrowWasmTrapMemOutOfBounds);
    __ emit_cond_jump(kEqual, trap.label(), kI32, result.gp(), no_reg,
                      trap.frozen());
  }

  void DataDrop(FullDecoder* decoder, const IndexImmediate& imm) {
    LiftoffRegList pinned;
    Register instance_data = __ cache_state()->cached_instance_data;
    if (instance_data == no_reg) {
      instance_data = pinned.set(__ GetUnusedRegister(kGpReg, pinned)).gp();
      __ LoadInstanceDataFromFrame(instance_data);
    }

    GenerateCCall(kVoid,
                  {{kIntPtrKind, LiftoffRegister{instance_data}, 0},
                   {kI32, static_cast<int32_t>(imm.index), 0}},
                  ExternalReference::wasm_data_drop());
  }

  void MemoryCopy(FullDecoder* decoder, const MemoryCopyImmediate& imm,
                  const Value&, const Value&, const Value&) {
    FuzzerChargeSteps(decoder, 0);
    Register mem_offsets_high_word = no_reg;
    LiftoffRegList pinned;

    // The type of {size} is the min of {src} and {dst} (where {kI32 < kI64}).
    DCHECK(
        MatchingAddressTypeOnTopOfStack(imm.memory_dst.memory->is_memory64() &&
                                        imm.memory_src.memory->is_memory64()));
    VarState size = PopIndexToVarState(&mem_offsets_high_word, &pinned);
    DCHECK(MatchingMemTypeOnTopOfStack(imm.memory_src.memory));
    VarState src = PopIndexToVarState(&mem_offsets_high_word, &pinned);
    DCHECK(MatchingMemTypeOnTopOfStack(imm.memory_dst.memory));
    VarState dst = PopIndexToVarState(&mem_offsets_high_word, &pinned);

    Register instance_data = __ cache_state()->cached_instance_data;
    if (instance_data == no_reg) {
      instance_data = __ GetUnusedRegister(kGpReg, pinned).gp();
      __ LoadInstanceDataFromFrame(instance_data);
    }
    pinned.set(instance_data);

    // TODO(crbug.com/41480344): The stack state in the OOL code should reflect
    // the state before popping any values (for a better debugging experience).
    DCHECK_IMPLIES(Is64(), mem_offsets_high_word == no_reg);
    if (!Is64() && mem_offsets_high_word != no_reg) {
      // If any high word has bits set, jump to the OOB trap.
      OolTrapLabel trap =
          AddOutOfLineTrap(decoder, Builtin::kThrowWasmTrapMemOutOfBounds);
      __ emit_cond_jump(kNotZero, trap.label(), kI32, mem_offsets_high_word,
                        no_reg, trap.frozen());
    }

    LiftoffRegister result =
        GenerateCCall(kI32,
                      {{kIntPtrKind, LiftoffRegister{instance_data}, 0},
                       {kI32, static_cast<int32_t>(imm.memory_dst.index), 0},
                       {kI32, static_cast<int32_t>(imm.memory_src.index), 0},
                       dst,
                       src,
                       size},
                      ExternalReference::wasm_memory_copy());
    OolTrapLabel trap =
        AddOutOfLineTrap(decoder, Builtin::kThrowWasmTrapMemOutOfBounds);
    __ emit_cond_jump(kEqual, trap.label(), kI32, result.gp(), no_reg,
                      trap.frozen());
  }

  void MemoryFill(FullDecoder* decoder, const MemoryIndexImmediate& imm,
                  const Value&, const Value&, const Value&) {
    FuzzerChargeSteps(decoder, 0);
    Register mem_offsets_high_word = no_reg;
    LiftoffRegList pinned;
    DCHECK(MatchingMemTypeOnTopOfStack(imm.memory));
    VarState size = PopIndexToVarState(&mem_offsets_high_word, &pinned);
    VarState value = __ PopVarState();
    if (value.is_reg()) pinned.set(value.reg());
    DCHECK(MatchingMemTypeOnTopOfStack(imm.memory));
    VarState dst = PopIndexToVarState(&mem_offsets_high_word, &pinned);

    Register instance_data = __ cache_state()->cached_instance_data;
    if (instance_data == no_reg) {
      instance_data = __ GetUnusedRegister(kGpReg, pinned).gp();
      __ LoadInstanceDataFromFrame(instance_data);
    }
    pinned.set(instance_data);

    // TODO(crbug.com/41480344): The stack state in the OOL code should reflect
    // the state before popping any values (for a better debugging experience).
    if (mem_offsets_high_word != no_reg) {
      // If any high word has bits set, jump to the OOB trap.
      OolTrapLabel trap =
          AddOutOfLineTrap(decoder, Builtin::kThrowWasmTrapMemOutOfBounds);
      __ emit_cond_jump(kNotZero, trap.label(), kI32, mem_offsets_high_word,
                        no_reg, trap.frozen());
    }

    LiftoffRegister result =
        GenerateCCall(kI32,
                      {{kIntPtrKind, LiftoffRegister{instance_data}, 0},
                       {kI32, static_cast<int32_t>(imm.index), 0},
                       dst,
                       value,
                       size},
                      ExternalReference::wasm_memory_fill());
    OolTrapLabel trap =
        AddOutOfLineTrap(decoder, Builtin::kThrowWasmTrapMemOutOfBounds);
    __ emit_cond_jump(kEqual, trap.label(), kI32, result.gp(), no_reg,
                      trap.frozen());
  }

  void LoadSmi(LiftoffRegister reg, int value) {
    Address smi_value = Smi::FromInt(value).ptr();
    using smi_type = std::conditional_t<kSmiKind == kI32, int32_t, int64_t>;
    __ LoadConstant(reg, WasmValue{static_cast<smi_type>(smi_value)});
  }

  VarState LoadSmiConstant(int32_t constant, LiftoffRegList* pinned) {
    if constexpr (kSmiKind == kI32) {
      int32_t smi_const = static_cast<int32_t>(Smi::FromInt(constant).ptr());
      return VarState{kI32, smi_const, 0};
    } else {
      LiftoffRegister reg = pinned->set(__ GetUnusedRegister(kGpReg, *pinned));
      LoadSmi(reg, constant);
      return VarState{kSmiKind, reg, 0};
    }
  }

  void TableInit(FullDecoder* decoder, const TableInitImmediate& imm,
                 const Value&, const Value&, const Value&) {
    FuzzerChargeSteps(decoder, 0);
    LiftoffRegList pinned;

    VarState table_index = LoadSmiConstant(imm.table.index, &pinned);
    VarState segment_index =
        LoadSmiConstant(imm.element_segment.index, &pinned);

    VarState size = __ PopVarState();
    if (size.is_reg()) pinned.set(size.reg());
    VarState src = __ PopVarState();
    if (src.is_reg()) pinned.set(src.reg());
    Register index_high_word = no_reg;
    VarState dst = PopIndexToVarState(&index_high_word, &pinned);

    // Trap if any bit in high word was set.
    CheckHighWordEmptyForTableType(decoder, index_high_word, &pinned);

    CallBuiltin(Builtin::kWasmTableInit,
                MakeSig::Params(kIntPtrKind, kI32, kI32, kSmiKind, kSmiKind),
                {dst, src, size, table_index, segment_index},
                decoder->position());

    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);
  }

  void ElemDrop(FullDecoder* decoder, const IndexImmediate& imm) {
    LiftoffRegList pinned;
    Register element_segments =
        pinned.set(__ GetUnusedRegister(kGpReg, pinned)).gp();
    LOAD_TAGGED_PTR_INSTANCE_FIELD(element_segments, ElementSegments, pinned);

    LiftoffRegister seg_index =
        pinned.set(__ GetUnusedRegister(kGpReg, pinned));
    __ LoadConstant(
        seg_index,
        WasmValue(FixedArray::OffsetOfElementAt(imm.index) - kHeapObjectTag));

    // Mark the segment as dropped by setting it to the empty fixed array.
    Register empty_fixed_array =
        pinned.set(__ GetUnusedRegister(kGpReg, pinned)).gp();
    __ LoadFullPointer(
        empty_fixed_array, kRootRegister,
        IsolateData::root_slot_offset(RootIndex::kEmptyFixedArray));

    __ StoreTaggedPointer(element_segments, seg_index.gp(), 0,
                          empty_fixed_array, pinned);
  }

  void TableCopy(FullDecoder* decoder, const TableCopyImmediate& imm,
                 const Value&, const Value&, const Value&) {
    FuzzerChargeSteps(decoder, 0);
    Register index_high_word = no_reg;
    LiftoffRegList pinned;

    VarState table_src_index = LoadSmiConstant(imm.table_src.index, &pinned);
    VarState table_dst_index = LoadSmiConstant(imm.table_dst.index, &pinned);

    VarState size = PopIndexToVarState(&index_high_word, &pinned);
    VarState src = PopIndexToVarState(&index_high_word, &pinned);
    VarState dst = PopIndexToVarState(&index_high_word, &pinned);

    // Trap if any bit in the combined high words was set.
    CheckHighWordEmptyForTableType(decoder, index_high_word, &pinned);

    CallBuiltin(Builtin::kWasmTableCopy,
                MakeSig::Params(kIntPtrKind, kIntPtrKind, kIntPtrKind, kSmiKind,
                                kSmiKind),
                {dst, src, size, table_dst_index, table_src_index},
                decoder->position());

    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);
    MaybeOSR();
  }

  void TableGrow(FullDecoder* decoder, const TableIndexImmediate& imm,
                 const Value&, const Value&, Value* result) {
    FuzzerChargeSteps(decoder, 0);
    LiftoffRegList pinned;

    LiftoffRegister table_index_reg =
        pinned.set(__ GetUnusedRegister(kGpReg, pinned));
    LoadSmi(table_index_reg, imm.index);
    VarState table_index(kSmiKind, table_index_reg, 0);
    // If `delta` is, OOB table.grow should return -1.
    VarState delta = PopIndexToVarStateSaturating(&pinned);
    VarState value = __ PopVarState();

    CallBuiltin(
        Builtin::kWasmTableGrow,
        MakeSig::Returns(kSmiKind).Params(kSmiKind, kIntPtrKind, kRefNull),
        {table_index, delta, value}, decoder->position());

    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);
    MaybeOSR();
    __ SmiToInt32(kReturnRegister0);
    if (imm.table->is_table64()) {
      LiftoffRegister result64 = LiftoffRegister(kReturnRegister0);
      if (kNeedI64RegPair) {
        result64 = LiftoffRegister::ForPair(kReturnRegister0, kReturnRegister1);
      }
      __ emit_type_conversion(kExprI64SConvertI32, result64,
                              LiftoffRegister(kReturnRegister0), nullptr);
      __ PushRegister(kI64, result64);
    } else {
      __ PushRegister(kI32, LiftoffRegister(kReturnRegister0));
    }
  }

  void TableSize(FullDecoder* decoder, const TableIndexImmediate& imm, Value*) {
    // We have to look up instance->tables[table_index].length.

    LiftoffRegList pinned;
    // Get the number of calls array address.
    Register tables = pinned.set(__ GetUnusedRegister(kGpReg, pinned)).gp();
    LOAD_TAGGED_PTR_INSTANCE_FIELD(tables, Tables, pinned);

    Register table = tables;
    __ LoadTaggedPointer(
        table, tables, no_reg,
        FixedArray::OffsetOfElementAt(imm.index) - kHeapObjectTag);

    int length_field_size = WasmTableObject::kCurrentLengthOffsetEnd -
                            offsetof(WasmTableObject, current_length_) + 1;

    Register result = table;
    __ Load(LiftoffRegister(result), table, no_reg,
            offsetof(WasmTableObject, current_length_) - kHeapObjectTag,
            length_field_size == 4 ? LoadType::kI32Load : LoadType::kI64Load);

    __ SmiUntag(result);

    if (imm.table->is_table64()) {
      LiftoffRegister result64 = LiftoffRegister(result);
      if (kNeedI64RegPair) {
        result64 = LiftoffRegister::ForPair(
            result, __ GetUnusedRegister(kGpReg, pinned).gp());
      }
      __ emit_type_conversion(kExprI64SConvertI32, result64,
                              LiftoffRegister(result), nullptr);
      __ PushRegister(kI64, result64);
    } else {
      __ PushRegister(kI32, LiftoffRegister(result));
    }
  }

  void TableFill(FullDecoder* decoder, const TableIndexImmediate& imm,
                 const Value&, const Value&, const Value&) {
    FuzzerChargeSteps(decoder, 0);
    Register high_words = no_reg;
    LiftoffRegList pinned;

    VarState table_index = LoadSmiConstant(imm.index, &pinned);

    VarState count = PopIndexToVarState(&high_words, &pinned);
    VarState value = __ PopVarState();
    if (value.is_reg()) pinned.set(value.reg());
    VarState start = PopIndexToVarState(&high_words, &pinned);
    // Trap if any bit in the combined high words was set.
    CheckHighWordEmptyForTableType(decoder, high_words, &pinned);

    CallBuiltin(Builtin::kWasmTableFill,
                MakeSig::Params(kIntPtrKind, kIntPtrKind, kSmiKind, kRefNull),
                {start, count, table_index, value}, decoder->position());

    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);
  }

  LiftoffRegister GetRtt(FullDecoder* decoder, ModuleTypeIndex index,
                         const TypeDefinition& type,
                         const Value& descriptor_value) {
    if (!type.has_descriptor()) return RttCanon(decoder, index, {});
    return GetRttFromDescriptorOnStack(decoder, descriptor_value);
  }

  LiftoffRegister GetRttFromDescriptorOnStack(FullDecoder* decoder,
                                              const Value& descriptor_value) {
    LiftoffRegList pinned;
    LiftoffRegister descriptor = pinned.set(__ PopToRegister({}));
    if (v8_flags.wasm_merged_descriptors) {
      // The descriptor is the RTT, but we have to check if it's null, and
      // there's no load that could trigger an implicit check.
      if (descriptor_value.type.is_nullable()) {
        MaybeEmitNullCheck(decoder, descriptor.gp(), pinned,
                           descriptor_value.type);
      }
      return descriptor;
    }
    auto [explicit_check, implicit_check] =
        null_checks_for_struct_op(descriptor_value.type, 0);
    if (explicit_check) {
      MaybeEmitNullCheck(decoder, descriptor.gp(), pinned,
                         descriptor_value.type);
    }
    LiftoffRegister rtt = __ GetUnusedRegister(kGpReg, pinned);
    LoadObjectField(decoder, rtt, descriptor.gp(), no_reg,
                    WasmStruct::kHeaderSize - kHeapObjectTag, kRef, false,
                    implicit_check);
    return rtt;
  }

  VarState GetFirstFieldIfPrototype(const StructType* struct_type,
                                    bool initial_values_on_stack,
                                    LiftoffRegList pinned) {
    // If the first field might be a JS prototype, we must pass it along.
    // Otherwise, to satisfy the parameter count, we pass Smi(0).
    if (initial_values_on_stack &&
        struct_type->first_field_can_be_prototype()) {
      int slot = -struct_type->field_count();
      return __ cache_state()->stack_state.end()[slot];
    }
    LiftoffRegister reg = __ GetUnusedRegister(kGpReg, pinned);
    LoadSmi(reg, 0);
    return VarState{kRef, reg, 0};
  }

  void StructNew(FullDecoder* decoder, const StructIndexImmediate& imm,
                 const Value& descriptor, bool initial_values_on_stack) {
    if (V8_UNLIKELY(max_steps_ && !initial_values_on_stack &&
                    imm.struct_type->field_count() > 0)) {
      // Charge proportional to the number of fields for `struct.new_default`.
      // The fields are initialized with default values, which were not
      // individually charged for (unlike `struct.new` where each initial value
      // is pushed onto the stack and charged for).
      CheckMaxSteps(decoder,
                    static_cast<int32_t>(imm.struct_type->field_count()));
    }
    const TypeDefinition& type = decoder->module_->type(imm.index);
    LiftoffRegister rtt = GetRtt(decoder, imm.index, type, descriptor);

    if (type.is_descriptor()) {
      VarState first_field = GetFirstFieldIfPrototype(
          imm.struct_type, initial_values_on_stack, LiftoffRegList{rtt});
      CallBuiltin(Builtin::kWasmAllocateDescriptorStruct,
                  MakeSig::Returns(kRef).Params(kRef, kI32, kRef),
                  {VarState{kRef, rtt, 0},
                   VarState{kI32, static_cast<int32_t>(imm.index.index), 0},
                   first_field},
                  decoder->position());
    } else {
      SharedFlag is_shared = type.is_shared;
      CallBuiltin(is_shared ? Builtin::kWasmAllocateSharedStructWithRtt
                            : Builtin::kWasmAllocateStructWithRtt,
                  MakeSig::Returns(kRef).Params(kRef, kI32),
                  {VarState{kRef, rtt, 0},
                   VarState{kI32, WasmStruct::Size(imm.struct_type), 0}},
                  decoder->position());
    }

    LiftoffRegister obj(kReturnRegister0);
    LiftoffRegList pinned{obj};

    bool in_old_space =
        type.is_shared || type.is_descriptor() || v8_flags.single_generation;

    for (uint32_t i = imm.struct_type->field_count(); i > 0;) {
      i--;
      int offset = StructFieldOffset(imm.struct_type, i);
      ValueType field_type = imm.struct_type->field(i);
      LiftoffRegister value = pinned.set(
          initial_values_on_stack
              ? __ PopToRegister(pinned)
              : __ GetUnusedRegister(reg_class_for(field_type.kind()), pinned));
      if (!initial_values_on_stack) {
        if (!CheckSupportedType(decoder, field_type.kind(), "default value")) {
          return;
        }
        SetDefaultValue(value, field_type);
      }
      // Skipping the write barrier is safe as long as:
      // {obj} is freshly allocated, and
      // {obj} is in new-space.
      // OR
      // {!initial_values_on_stack}, i.e., only RO-space objects as fields.
      // There currently is no shared new-space, and descriptors are allocated
      // in old-space as an optimization.
      auto write_barrier =
          in_old_space && initial_values_on_stack && field_type.is_ref()
              ? compiler::kFullWriteBarrier
              : compiler::kNoWriteBarrier;
      StoreObjectField(decoder, obj.gp(), no_reg, offset, value, false, pinned,
                       field_type.kind(), write_barrier);
      pinned.clear(value);
    }

    if (type.is_shared) __ AtomicFence(AtomicMemoryOrder::kAcqRel);

    // If this assert fails then initialization of padding field might be
    // necessary.
    static_assert(Heap::kMinObjectSizeInTaggedWords == 2 &&
                      WasmStruct::kHeaderSize == 2 * kTaggedSize,
                  "empty struct might require initialization of padding field");
    __ PushRegister(kRef, obj);
  }

  void StructNew(FullDecoder* decoder, const StructIndexImmediate& imm,
                 const Value& descriptor, const Value args[], Value* result) {
    StructNew(decoder, imm, descriptor, true);
  }

  void StructNewDefault(FullDecoder* decoder, const StructIndexImmediate& imm,
                        const Value& descriptor, Value* result) {
    StructNew(decoder, imm, descriptor, false);
  }

  void StructGet(FullDecoder* decoder, const Value& struct_obj,
                 const FieldImmediate& field, bool is_signed, Value* result) {
    const StructType* struct_type = field.struct_imm.struct_type;
    ValueKind field_kind = struct_type->field(field.field_imm.index).kind();
    if (!CheckSupportedType(decoder, field_kind, "field load")) return;
    int offset = StructFieldOffset(struct_type, field.field_imm.index);
    LiftoffRegList pinned;
    LiftoffRegister obj = pinned.set(__ PopToRegister(pinned));

    auto [explicit_check, implicit_check] =
        null_checks_for_struct_op(struct_obj.type, field.field_imm.index);

    if (explicit_check) {
      MaybeEmitNullCheck(decoder, obj.gp(), pinned, struct_obj.type);
    }
    LiftoffRegister value =
        __ GetUnusedRegister(reg_class_for(field_kind), pinned);
    LoadObjectField(decoder, value, obj.gp(), no_reg, offset, field_kind,
                    is_signed, implicit_check);
    __ PushRegister(unpacked(field_kind), value);
  }

  void StructAtomicGet(FullDecoder* decoder, const Value& struct_obj,
                       const FieldImmediate& field, bool is_signed,
                       AtomicMemoryOrder memory_order, Value* result) {
    const StructType* struct_type = field.struct_imm.struct_type;
    ValueKind field_kind = struct_type->field(field.field_imm.index).kind();
    int offset = StructFieldOffset(struct_type, field.field_imm.index);
    LiftoffRegList pinned;
    LiftoffRegister obj = pinned.set(__ PopToRegister(pinned));

    auto [explicit_check, implicit_check] =
        null_checks_for_struct_op(struct_obj.type, field.field_imm.index);

    if (explicit_check) {
      MaybeEmitNullCheck(decoder, obj.gp(), pinned, struct_obj.type);
    }
    LiftoffRegister value =
        __ GetUnusedRegister(reg_class_for(field_kind), pinned);
    LoadAtomicObjectField(decoder, value, obj.gp(), no_reg, offset, field_kind,
                          is_signed, implicit_check, memory_order, pinned);
    __ PushRegister(unpacked(field_kind), value);
  }

  void StructSet(FullDecoder* decoder, const Value& struct_obj,
                 const FieldImmediate& field, const Value& field_value) {
    const StructType* struct_type = field.struct_imm.struct_type;
    ValueKind field_kind = struct_type->field(field.field_imm.index).kind();
    int offset = StructFieldOffset(struct_type, field.field_imm.index);
    LiftoffRegList pinned;
    LiftoffRegister value = pinned.set(__ PopToRegister(pinned));
    LiftoffRegister obj = pinned.set(__ PopToRegister(pinned));

    auto [explicit_check, implicit_check] =
        null_checks_for_struct_op(struct_obj.type, field.field_imm.index);

    if (explicit_check) {
      MaybeEmitNullCheck(decoder, obj.gp(), pinned, struct_obj.type);
    }

    StoreObjectField(decoder, obj.gp(), no_reg, offset, value, implicit_check,
                     pinned, field_kind);
  }

  void StructAtomicSet(FullDecoder* decoder, const Value& struct_obj,
                       const FieldImmediate& field, const Value& field_value,
                       AtomicMemoryOrder memory_order) {
    // TODO(mliedtke): Merge this with the StructSet (same question for similar
    // atomic operations)?
    const StructType* struct_type = field.struct_imm.struct_type;
    ValueKind field_kind = struct_type->field(field.field_imm.index).kind();
    int offset = StructFieldOffset(struct_type, field.field_imm.index);
    LiftoffRegList pinned;
    LiftoffRegister value = pinned.set(__ PopToRegister(pinned));
    LiftoffRegister obj = pinned.set(__ PopToRegister(pinned));

    auto [explicit_check, implicit_check] =
        null_checks_for_struct_op(struct_obj.type, field.field_imm.index);
    if (explicit_check) {
      MaybeEmitNullCheck(decoder, obj.gp(), pinned, struct_obj.type);
    }

    StoreAtomicObjectField(decoder, obj.gp(), no_reg, offset, value,
                           implicit_check, pinned, field_kind, memory_order);
  }

  void ArrayNew(FullDecoder* decoder, const ArrayIndexImmediate& imm,
                bool initial_value_on_stack) {
    FuzzerChargeSteps(decoder, 0);
    // Max length check.
    {
      LiftoffRegister length =
          __ LoadToRegister(__ cache_state()->stack_state.end()[-1], {});
      OolTrapLabel trap =
          AddOutOfLineTrap(decoder, Builtin::kThrowWasmTrapArrayTooLarge);
      __ emit_i32_cond_jumpi(kUnsignedGreaterThan, trap.label(), length.gp(),
                             WasmArray::MaxLength(imm.array_type),
                             trap.frozen());
    }
    ValueType elem_type = imm.array_type->element_type();
    ValueKind elem_kind = elem_type.kind();
    int elem_size = value_kind_size(elem_kind);
    const SharedFlag is_shared = imm.array_type->is_shared();

    // Allocate the array.
    {
      LiftoffRegister rtt = RttCanon(decoder, imm.index, {});
      CallBuiltin(is_shared ? Builtin::kWasmAllocateSharedArray_Uninitialized
                            : Builtin::kWasmAllocateArray_Uninitialized,
                  MakeSig::Returns(kRef).Params(kRef, kI32, kI32),
                  {VarState{kRef, rtt, 0},
                   __ cache_state()->stack_state.end()[-1],  // length
                   VarState{kI32, elem_size, 0}},
                  decoder->position());
      MaybeOSR();
    }

    LiftoffRegister obj(kReturnRegister0);
    LiftoffRegList pinned{obj};
    LiftoffRegister length = pinned.set(__ PopToModifiableRegister(pinned));
    LiftoffRegister value =
        pinned.set(__ GetUnusedRegister(reg_class_for(elem_kind), pinned));
    if (initial_value_on_stack) {
      __ PopToFixedRegister(value);
    } else {
      if (!CheckSupportedType(decoder, elem_kind, "default value")) return;
      SetDefaultValue(value, elem_type);
    }

    LiftoffRegister index = pinned.set(__ GetUnusedRegister(kGpReg, pinned));
    __ LoadConstant(index, WasmValue(int32_t{0}));

    // Initialize the array's elements.
    // Skipping the write barrier is safe as long as:
    // {obj} is freshly allocated, and
    // {obj} is in new-space.
    // OR
    // {value} is read-only.
    bool in_old_space = is_shared || v8_flags.single_generation;
    ArrayFillImpl(decoder, pinned, obj, index, value, length, elem_kind,
                  is_shared,
                  in_old_space && imm.array_type->element_type().is_ref() &&
                          initial_value_on_stack
                      ? compiler::kFullWriteBarrier
                      : compiler::kNoWriteBarrier);

    if (is_shared) __ AtomicFence(AtomicMemoryOrder::kAcqRel);

    __ PushRegister(kRef, obj);
  }

  void ArrayNew(FullDecoder* decoder, const ArrayIndexImmediate& imm,
                const Value& length_value, const Value& initial_value,
                Value* result) {
    ArrayNew(decoder, imm, true);
  }

  void ArrayNewDefault(FullDecoder* decoder, const ArrayIndexImmediate& imm,
                       const Value& length, Value* result) {
    ArrayNew(decoder, imm, false);
  }

  void ArrayFill(FullDecoder* decoder, ArrayIndexImmediate& imm,
                 const Value& array, const Value& /* index */,
                 const Value& /* value */, const Value& /* length */) {
    FuzzerChargeSteps(decoder, 0);
    {
      // Null check.
      LiftoffRegList pinned;
      LiftoffRegister array_reg = pinned.set(__ PeekToRegister(3, pinned));
      if (null_check_strategy_ == compiler::NullCheckStrategy::kExplicit) {
        MaybeEmitNullCheck(decoder, array_reg.gp(), pinned, array.type);
      }

      // Bounds checks.
      LiftoffRegister array_length =
          pinned.set(__ GetUnusedRegister(kGpReg, pinned));
      bool implicit_null_check =
          array.type.is_nullable() &&
          null_check_strategy_ == compiler::NullCheckStrategy::kTrapHandler;
      LoadObjectField(decoder, array_length, array_reg.gp(), no_reg,
                      offsetof(WasmArray, length_) - kHeapObjectTag, kI32,
                      false, implicit_null_check);
      LiftoffRegister index = pinned.set(__ PeekToRegister(2, pinned));
      LiftoffRegister length = pinned.set(__ PeekToRegister(0, pinned));
      LiftoffRegister index_plus_length =
          pinned.set(__ GetUnusedRegister(kGpReg, pinned));
      DCHECK(index_plus_length != array_length);
      __ emit_i32_add(index_plus_length.gp(), length.gp(), index.gp());
      OolTrapLabel trap =
          AddOutOfLineTrap(decoder, Builtin::kThrowWasmTrapArrayOutOfBounds);
      __ emit_cond_jump(kUnsignedGreaterThan, trap.label(), kI32,
                        index_plus_length.gp(), array_length.gp(),
                        trap.frozen());
      // Guard against overflow.
      __ emit_cond_jump(kUnsignedGreaterThan, trap.label(), kI32, index.gp(),
                        index_plus_length.gp(), trap.frozen());
    }

    LiftoffRegList pinned;
    LiftoffRegister length = pinned.set(__ PopToModifiableRegister(pinned));
    LiftoffRegister value = pinned.set(__ PopToRegister(pinned));
    LiftoffRegister index = pinned.set(__ PopToModifiableRegister(pinned));
    LiftoffRegister obj = pinned.set(__ PopToRegister(pinned));

    ArrayFillImpl(
        decoder, pinned, obj, index, value, length,
        imm.array_type->element_type().kind(), imm.array_type->is_shared(),
        imm.array_type->element_type().is_ref() ? compiler::kFullWriteBarrier
                                                : compiler::kNoWriteBarrier);
  }

  void ArrayGet(FullDecoder* decoder, const Value& array_obj,
                const ArrayIndexImmediate& imm, const Value& index_val,
                bool is_signed, Value* result) {
    LiftoffRegList pinned;
    LiftoffRegister index = pinned.set(__ PopToModifiableRegister(pinned));
    LiftoffRegister array = pinned.set(__ PopToRegister(pinned));
    if (null_check_strategy_ == compiler::NullCheckStrategy::kExplicit) {
      MaybeEmitNullCheck(decoder, array.gp(), pinned, array_obj.type);
    }
    bool implicit_null_check =
        array_obj.type.is_nullable() &&
        null_check_strategy_ == compiler::NullCheckStrategy::kTrapHandler;
    BoundsCheckArray(decoder, implicit_null_check, array, index, pinned);
    ValueKind elem_kind = imm.array_type->element_type().kind();
    if (!CheckSupportedType(decoder, elem_kind, "array load")) return;
    int elem_size_shift = value_kind_size_log2(elem_kind);
    if (elem_size_shift != 0) {
      __ emit_i32_shli(index.gp(), index.gp(), elem_size_shift);
    }
    LiftoffRegister value =
        __ GetUnusedRegister(reg_class_for(elem_kind), pinned);
    LoadObjectField(
        decoder, value, array.gp(), index.gp(),
        WasmArray::HeaderSize(imm.array_type->is_shared()) - kHeapObjectTag,
        elem_kind, is_signed, false);
    __ PushRegister(unpacked(elem_kind), value);
  }

  void ArrayAtomicGet(FullDecoder* decoder, const Value& array_obj,
                      const ArrayIndexImmediate& imm, const Value& index_val,
                      bool is_signed, AtomicMemoryOrder memory_order,
                      Value* result) {
    LiftoffRegList pinned;
    LiftoffRegister index = pinned.set(__ PopToModifiableRegister(pinned));
    LiftoffRegister array = pinned.set(__ PopToRegister(pinned));
    if (null_check_strategy_ == compiler::NullCheckStrategy::kExplicit) {
      MaybeEmitNullCheck(decoder, array.gp(), pinned, array_obj.type);
    }
    bool implicit_null_check =
        array_obj.type.is_nullable() &&
        null_check_strategy_ == compiler::NullCheckStrategy::kTrapHandler;
    BoundsCheckArray(decoder, implicit_null_check, array, index, pinned);
    ValueKind elem_kind = imm.array_type->element_type().kind();
    if (!CheckSupportedType(decoder, elem_kind, "array load")) return;
    int elem_size_shift = value_kind_size_log2(elem_kind);
    if (elem_size_shift != 0) {
      __ emit_i32_shli(index.gp(), index.gp(), elem_size_shift);
    }
    LiftoffRegister value =
        __ GetUnusedRegister(reg_class_for(elem_kind), pinned);
    LoadAtomicObjectField(
        decoder, value, array.gp(), index.gp(),
        WasmArray::HeaderSize(imm.array_type->is_shared()) - kHeapObjectTag,
        elem_kind, is_signed, false, memory_order, pinned);
    __ PushRegister(unpacked(elem_kind), value);
  }

  void ArraySet(FullDecoder* decoder, const Value& array_obj,
                const ArrayIndexImmediate& imm, const Value& index_val,
                const Value& value_val) {
    LiftoffRegList pinned;
    LiftoffRegister value = pinned.set(__ PopToRegister(pinned));
    DCHECK_EQ(reg_class_for(imm.array_type->element_type().kind()),
              value.reg_class());
    LiftoffRegister index = pinned.set(__ PopToModifiableRegister(pinned));
    LiftoffRegister array = pinned.set(__ PopToRegister(pinned));
    if (null_check_strategy_ == compiler::NullCheckStrategy::kExplicit) {
      MaybeEmitNullCheck(decoder, array.gp(), pinned, array_obj.type);
    }
    bool implicit_null_check =
        array_obj.type.is_nullable() &&
        null_check_strategy_ == compiler::NullCheckStrategy::kTrapHandler;
    BoundsCheckArray(decoder, implicit_null_check, array, index, pinned);
    ValueKind elem_kind = imm.array_type->element_type().kind();
    int elem_size_shift = value_kind_size_log2(elem_kind);
    if (elem_size_shift != 0) {
      __ emit_i32_shli(index.gp(), index.gp(), elem_size_shift);
    }
    StoreObjectField(
        decoder, array.gp(), index.gp(),
        WasmArray::HeaderSize(imm.array_type->is_shared()) - kHeapObjectTag,
        value, false, pinned, elem_kind);
  }

  void ArrayAtomicSet(FullDecoder* decoder, const Value& array_obj,
                      const ArrayIndexImmediate& imm, const Value& index_val,
                      const Value& value_val, AtomicMemoryOrder order) {
    // TODO(mliedtke): Share the implementation with ArraySet?
    LiftoffRegList pinned;
    LiftoffRegister value = pinned.set(__ PopToRegister(pinned));
    DCHECK_EQ(reg_class_for(imm.array_type->element_type().kind()),
              value.reg_class());
    LiftoffRegister index = pinned.set(__ PopToModifiableRegister(pinned));
    LiftoffRegister array = pinned.set(__ PopToRegister(pinned));
    if (null_check_strategy_ == compiler::NullCheckStrategy::kExplicit) {
      MaybeEmitNullCheck(decoder, array.gp(), pinned, array_obj.type);
    }
    bool implicit_null_check =
        array_obj.type.is_nullable() &&
        null_check_strategy_ == compiler::NullCheckStrategy::kTrapHandler;
    BoundsCheckArray(decoder, implicit_null_check, array, index, pinned);
    ValueKind elem_kind = imm.array_type->element_type().kind();
    int elem_size_shift = value_kind_size_log2(elem_kind);
    if (elem_size_shift != 0) {
      __ emit_i32_shli(index.gp(), index.gp(), elem_size_shift);
    }
    StoreAtomicObjectField(
        decoder, array.gp(), index.gp(),
        WasmArray::HeaderSize(imm.array_type->is_shared()) - kHeapObjectTag,
        value, false, pinned, elem_kind, order);
  }

  void ArrayLen(FullDecoder* decoder, const Value& array_obj, Value* result) {
    LiftoffRegList pinned;
    LiftoffRegister obj = pinned.set(__ PopToRegister(pinned));
    if (null_check_strategy_ == compiler::NullCheckStrategy::kExplicit) {
      MaybeEmitNullCheck(decoder, obj.gp(), pinned, array_obj.type);
    }
    LiftoffRegister len = __ GetUnusedRegister(kGpReg, pinned);
    int kLengthOffset = offsetof(WasmArray, length_) - kHeapObjectTag;
    bool implicit_null_check =
        array_obj.type.is_nullable() &&
        null_check_strategy_ == compiler::NullCheckStrategy::kTrapHandler;
    LoadObjectField(decoder, len, obj.gp(), no_reg, kLengthOffset, kI32,
                    false /* is_signed */, implicit_null_check);
    __ PushRegister(kI32, len);
  }

  void ArrayCopy(FullDecoder* decoder, const Value& dst, const Value& dst_index,
                 const Value& src, const Value& src_index,
                 const ArrayIndexImmediate& src_imm, const Value& length) {
    FuzzerChargeSteps(decoder, 0);
    // TODO(14034): Unify implementation with TF: Implement this with
    // GenerateCCallWithStackBuffer. Remove runtime function and builtin in
    // wasm.tq.
    CallBuiltin(Builtin::kWasmArrayCopy,
                MakeSig::Params(kI32, kI32, kI32, kRefNull, kRefNull),
                // Builtin parameter order:
                // [dst_index, src_index, length, dst, src].
                {__ cache_state()->stack_state.end()[-4],
                 __ cache_state()->stack_state.end()[-2],
                 __ cache_state()->stack_state.end()[-1],
                 __ cache_state()->stack_state.end()[-5],
                 __ cache_state()->stack_state.end()[-3]},
                decoder->position());
    __ DropValues(5);
    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);
  }

  void ArrayNewFixed(FullDecoder* decoder, const ArrayIndexImmediate& array_imm,
                     const IndexImmediate& length_imm,
                     const Value* /* elements */, Value* /* result */) {
    LiftoffRegister rtt = RttCanon(decoder, array_imm.index, {});
    ValueKind elem_kind = array_imm.array_type->element_type().kind();
    int32_t elem_count = length_imm.index;
    // Allocate the array.
    const SharedFlag is_shared = array_imm.array_type->is_shared();
    CallBuiltin(is_shared ? Builtin::kWasmAllocateSharedArray_Uninitialized
                          : Builtin::kWasmAllocateArray_Uninitialized,
                MakeSig::Returns(kRef).Params(kRef, kI32, kI32),
                {VarState{kRef, rtt, 0}, VarState{kI32, elem_count, 0},
                 VarState{kI32, value_kind_size(elem_kind), 0}},
                decoder->position());
    MaybeOSR();

    // Initialize the array with stack arguments.
    LiftoffRegister array(kReturnRegister0);
    if (!CheckSupportedType(decoder, elem_kind, "array.new_fixed")) return;
    compiler::WriteBarrierKind write_barrier =
        (is_shared || v8_flags.single_generation) &&
                array_imm.array_type->element_type().is_ref()
            ? compiler::kFullWriteBarrier
            : compiler::kNoWriteBarrier;
    for (int i = elem_count - 1; i >= 0; i--) {
      LiftoffRegList pinned{array};
      LiftoffRegister element = pinned.set(__ PopToRegister(pinned));
      int offset = WasmArray::HeaderSize(is_shared) +
                   (i << value_kind_size_log2(elem_kind));
      // Skipping the write barrier is safe as long as:
      // (1) {array} is freshly allocated, and
      // (2) {array} is in new-space.
      StoreObjectField(decoder, array.gp(), no_reg, offset - kHeapObjectTag,
                       element, false, pinned, elem_kind, write_barrier);
    }

    if (is_shared) __ AtomicFence(AtomicMemoryOrder::kAcqRel);

    // Push the array onto the stack.
    __ PushRegister(kRef, array);
  }

  void ArrayNewSegment(FullDecoder* decoder,
                       const ArrayIndexImmediate& array_imm,
                       const IndexImmediate& segment_imm,
                       const Value& /* offset */, const Value& /* length */,
                       Value* /* result */) {
    FuzzerChargeSteps(decoder, 0);

    // We wouldn't need to disable this optimization in code for debugging, but
    // code for debugging (1) doesn't need optimizations, and (2) relies on
    // PC offsets not changing, so it's safer to skip all conditional
    // decision-making for it on general principle.
    if (prototype_setup_end_ == nullptr && !for_debugging_ &&
        decoder->enabled_.has_custom_descriptors() &&
        v8_flags.wasm_js_interop) {
      PrototypeSetupSequenceDetector matcher(decoder->pc(), decoder->end(),
                                             decoder->pc_offset(),
                                             decoder->module_);
      if (matcher.DetectSequence(__ cache_state())) {
        // We will now materialize the following control-flow:
        //
        //   if (instance_data->well_known_imports()->get(call_target) ==
        //       WKI::kConfigureAllPrototypes) {
        //     /* fast-path sequence: call runtime with constant args */
        //   } else {  // [1]
        //     /* regular code we would normally generate */
        //   }         // [2]
        //
        // So right now we'll emit everything up to [1], then resume the
        // usual workflow, until the call instruction at
        // {prototype_setup_end_->pc} emits the state merging required
        // for [2].
        LiftoffRegList pinned;
        LiftoffRegister tmp1 = pinned.set(__ GetUnusedRegister(kGpReg, pinned));
        LiftoffRegister tmp2 = pinned.set(__ GetUnusedRegister(kGpReg, pinned));
        ElseState else_state(zone_);
        prototype_setup_end_ = zone_->New<FastPathEndState>(zone_);
        prototype_setup_end_->pc = matcher.final_call_pc();
        {
          SCOPED_CODE_COMMENT("Check for optimized prototype setup");
          Register actual = tmp1.gp();
          LiftoffRegister expected = tmp2;
          LOAD_TAGGED_PTR_INSTANCE_FIELD(actual, WellKnownImports, pinned);
          int field_offset =
              FixedArray::OffsetOfElementAt(matcher.function_index()) -
              kHeapObjectTag;
          // TODO(clemensb): Introduce `LoadTaggedPointerWithoutDecompressing`
          // and use it here and elsewhere where we only compare the loaded
          // value against another reference or Smi.
          __ LoadTaggedPointer(actual, actual, no_reg, field_offset);
          LoadSmi(expected,
                  static_cast<int>(WellKnownImport::kConfigureAllPrototypes));

          else_state.state.Split(*__ cache_state());
          {
            FREEZE_STATE(merges_managed_manually);
            __ emit_cond_jump(kNotEqual, else_state.label.get(),
                              ValueKind::kRef, actual, expected.gp(),
                              merges_managed_manually);
          }
        }
        {
          // Now we're in the "if"-block for the fast path.
          SCOPED_CODE_COMMENT("Optimized prototype setup");
          LiftoffRegister buffer = tmp1;
          static constexpr int kNumInts = 9;
          static constexpr int kBufferSize =
              RoundUp(kNumInts * kInt32Size, kSystemPointerSize);
          __ AllocateStackSlot(buffer.gp(), kBufferSize);
          for (int i = 0; i < kNumInts; i++) {
            LiftoffRegister temp = tmp2;
            __ LoadConstant(temp, WasmValue(matcher.recorded_constant(i)));
            __ Store(buffer.gp(), no_reg, i * kInt32Size, temp,
                     StoreType::kI32Store, pinned);
          }
          // Get the "constructors" global.
          LiftoffRegister global = tmp2;
          LOAD_TAGGED_PTR_INSTANCE_FIELD(tmp2.gp(), TaggedGlobalsBuffer,
                                         pinned);
          __ LoadTaggedPointer(
              tmp2.gp(), global.gp(), no_reg,
              FixedArray::OffsetOfElementAt(matcher.global_offset()) -
                  kHeapObjectTag);

          // The {matcher} started at the current position, so the positions
          // it reports are relative to that. Here we translate them to being
          // relative to the start of the function.
          uint32_t position =
              decoder->position() + matcher.final_call_position();
          CallBuiltin(
              Builtin::kWasmConfigureAllPrototypesOpt,
              MakeSig::Params(kIntPtrKind, kRef),
              {VarState{kIntPtrKind, buffer, 0}, VarState{kRef, global, 0}},
              position);
          int pc_offset = __ pc_offset_for_safepoint();
          __ DeallocateStackSlot(kBufferSize);
          static constexpr int kNumDroppedConstants = 2;
          __ DropValues(kNumDroppedConstants);
          EmitLandingPad(decoder, pc_offset);

          uint32_t num_locals = __ num_locals();
          uint32_t stack_depth = __ cache_state()->stack_height() - num_locals;
          // The decoder has already dropped start/length and pushed the array.
          DCHECK_EQ(decoder->stack_size(), stack_depth + 1 - num_exceptions_);
          prototype_setup_end_->state = __ MergeIntoNewState(
              num_locals, 0, stack_depth, LiftoffAssembler::kIncludeLocals);
          __ emit_jump(prototype_setup_end_->label.get());

          __ bind(else_state.label.get());
          __ cache_state()->Steal(else_state.state);
          // Now we're in the "else"-block for the regular path. The {call}
          // instruction at the end of the sequence will emit the final merge.
        }
      }
    }

    LiftoffRegList pinned;

    LiftoffRegister rtt =
        pinned.set(RttCanon(decoder, array_imm.index, pinned));

    LiftoffRegister is_element_reg =
        pinned.set(__ GetUnusedRegister(kGpReg, pinned));
    LoadSmi(is_element_reg, array_imm.array_type->element_type().is_ref());

    CallBuiltin(
        Builtin::kWasmArrayNewSegment,
        MakeSig::Returns(kRef).Params(kI32, kI32, kI32, kSmiKind, kRef),
        {
            VarState{kI32, static_cast<int>(segment_imm.index), 0},  // segment
            __ cache_state()->stack_state.end()[-2],                 // offset
            __ cache_state()->stack_state.end()[-1],                 // length
            VarState{kSmiKind, is_element_reg, 0},  // is_element
            VarState{kRef, rtt, 0}                  // rtt
        },
        decoder->position());

    // Pop parameters from the value stack.
    __ DropValues(2);

    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);
    MaybeOSR();

    LiftoffRegister result(kReturnRegister0);
    __ PushRegister(kRef, result);
  }

  void ArrayInitSegment(FullDecoder* decoder,
                        const ArrayIndexImmediate& array_imm,
                        const IndexImmediate& segment_imm,
                        const Value& /* array */,
                        const Value& /* array_index */,
                        const Value& /* segment_offset*/,
                        const Value& /* length */) {
    FuzzerChargeSteps(decoder, 0);
    LiftoffRegList pinned;

    LiftoffRegister segment_index_reg =
        pinned.set(__ GetUnusedRegister(kGpReg, pinned));
    LoadSmi(segment_index_reg, static_cast<int32_t>(segment_imm.index));

    LiftoffRegister is_element_reg =
        pinned.set(__ GetUnusedRegister(kGpReg, pinned));
    LoadSmi(is_element_reg, array_imm.array_type->element_type().is_ref());

    // Builtin parameter order: array_index, segment_offset, length,
    //                          segment_index, array.
    CallBuiltin(Builtin::kWasmArrayInitSegment,
                MakeSig::Params(kI32, kI32, kI32, kSmiKind, kSmiKind, kRefNull),
                {__ cache_state()->stack_state.end()[-3],
                 __ cache_state()->stack_state.end()[-2],
                 __ cache_state()->stack_state.end()[-1],
                 VarState{kSmiKind, segment_index_reg, 0},
                 VarState{kSmiKind, is_element_reg, 0},
                 __ cache_state()->stack_state.end()[-4]},
                decoder->position());
    __ DropValues(4);
    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);
    MaybeOSR();
  }

  void RefI31(FullDecoder* decoder, const Value& input, Value* result) {
    LiftoffRegister src = __ PopToRegister();
    LiftoffRegister dst = __ GetUnusedRegister(kGpReg, {src}, {});
    if constexpr (SmiValuesAre31Bits()) {
      static_assert(kSmiTag == 0);
      __ emit_i32_shli(dst.gp(), src.gp(), kSmiTagSize);
    } else {
      DCHECK(SmiValuesAre32Bits());
      // Set the topmost bit to sign-extend the second bit. This way,
      // interpretation in JS (if this value escapes there) will be the same as
      // i31.get_s.
      __ emit_i64_shli(dst, src, kSmiTagSize + kSmiShiftSize + 1);
      __ emit_i64_sari(dst, dst, 1);
    }
    __ PushRegister(kRef, dst);
  }

  void I31GetS(FullDecoder* decoder, const Value& input, Value* result) {
    LiftoffRegList pinned;
    LiftoffRegister src = pinned.set(__ PopToRegister());
    MaybeEmitNullCheck(decoder, src.gp(), pinned, input.type);
    LiftoffRegister dst = __ GetUnusedRegister(kGpReg, {src}, {});
    if constexpr (SmiValuesAre31Bits()) {
      __ emit_i32_sari(dst.gp(), src.gp(), kSmiTagSize);
    } else {
      DCHECK(SmiValuesAre32Bits());
      // The topmost bit is already sign-extended.
      // Liftoff expects that the upper half of any i32 value in a register
      // is zeroed out, not sign-extended from the lower half.
      __ emit_i64_shri(dst, src, kSmiTagSize + kSmiShiftSize);
    }
    __ PushRegister(kI32, dst);
  }

  void I31GetU(FullDecoder* decoder, const Value& input, Value* result) {
    LiftoffRegList pinned;
    LiftoffRegister src = pinned.set(__ PopToRegister());
    MaybeEmitNullCheck(decoder, src.gp(), pinned, input.type);
    LiftoffRegister dst = __ GetUnusedRegister(kGpReg, {src}, {});
    if constexpr (SmiValuesAre31Bits()) {
      __ emit_i32_shri(dst.gp(), src.gp(), kSmiTagSize);
    } else {
      DCHECK(SmiValuesAre32Bits());
      // Remove topmost bit.
      __ emit_i64_shli(dst, src, 1);
      __ emit_i64_shri(dst, dst, kSmiTagSize + kSmiShiftSize + 1);
    }
    __ PushRegister(kI32, dst);
  }

  void RefGetDesc(FullDecoder* decoder, ModuleTypeIndex struct_index,
                  const Value& ref_val, Value* desc_val) {
    LiftoffRegList pinned;
    LiftoffRegister ref = pinned.set(__ PopToRegister());

    auto [explicit_check, implicit_check] =
        null_checks_for_struct_op(ref_val.type, 0);

    if (explicit_check) {
      MaybeEmitNullCheck(decoder, ref.gp(), pinned, ref_val.type);
    }

    LiftoffRegister value = __ GetUnusedRegister(kGpReg, pinned);
    // Can't use {LoadObjectField} because it's not designed for negative
    // offsets.
    uint32_t protected_load_pc = __ pc_offset();
    __ LoadMap(value.gp(), ref.gp());
    if (implicit_check) {
      RegisterTrappingInstruction(decoder, protected_load_pc);
    }
    if (!v8_flags.wasm_merged_descriptors) {
      LoadObjectField(decoder, value, value.gp(), no_reg,
                      offsetof(Map, instance_descriptors_) - kHeapObjectTag,
                      kRef, false, false);
    }
    __ PushRegister(kRef, value);
  }

  LiftoffRegister RttCanon(FullDecoder* decoder, ModuleTypeIndex type_index,
                           LiftoffRegList pinned) {
    LiftoffRegister rtt = pinned.set(__ GetUnusedRegister(kGpReg, pinned));
    LOAD_TAGGED_PTR_INSTANCE_FIELD(rtt.gp(), ManagedObjectMaps, pinned);
    __ LoadTaggedPointer(
        rtt.gp(), rtt.gp(), no_reg,
        FixedArray::OffsetOfElementAt(type_index.index) - kHeapObjectTag);
    return rtt;
  }

  enum NullSucceeds : bool {  // --
    kNullSucceeds = true,
    kNullFails = false
  };

  // Falls through on match (=successful type check).
  // Returns the register containing the object.
  void SubtypeCheck(FullDecoder* decoder, Register obj_reg, ValueType obj_type,
                    Register rtt_reg, HeapType target_type,
                    Register scratch_null, Register scratch2, Label* no_match,
                    NullSucceeds null_succeeds, bool rtt_is_custom_descriptor,
                    const FreezeCacheState& frozen) {
    const WasmModule* module = decoder->module_;
    Label match;
    bool is_cast_from_any = obj_type.is_reference_to(GenericKind::kAny);

    if (obj_type.is_nullable()) {
      __ emit_cond_jump(kEqual, null_succeeds ? &match : no_match,
                        obj_type.kind(), obj_reg, scratch_null, frozen);
    }
    Register tmp1 = scratch_null;  // Done with null checks.

    // Add Smi check if the source type may store a Smi (i31ref or JS Smi).
    if (obj_type.can_be_i31()) {
      __ emit_smi_check(obj_reg, no_match, LiftoffAssembler::kJumpOnSmi,
                        frozen);
    }

    __ LoadMap(tmp1, obj_reg);
    // {tmp1} now holds the object's map.

    // We need to do one of three things:
    // (1) Compare only the object's map against the target RTT. That's
    //     appropriate for any of these cases:
    //     - target RTT is a canonical RTT for a final or exact target type
    //       that doesn't have a custom descriptor
    //     - target RTT is a custom descriptor
    // (2) Compare only the last (most specific) type in the object's map's
    //     supertypes list against the target RTT. That's appropriate for:
    //     - target RTT is a canonical RTT for a final or exact target type
    //       that does have a custom descriptor.
    //       The object's map will be that custom descriptor, its immediate
    //       super-RTT will be the same type's canonical RTT.
    // (3) Perform the full flexible subtype check: compare the object's map
    //     against the target RTT, and if they're not equal, load the right
    //     entry from the supertypes list and compare with that. This is for:
    //     - any case not listed above.
    // Cases (2) and (3) can share most of their implementation.
    const TypeDefinition& type = module->type(target_type.ref_index());
    bool compare_map =
        (!type.has_descriptor() && (type.is_final || target_type.is_exact())) ||
        rtt_is_custom_descriptor;
    bool compare_last_super =
        type.has_descriptor() && (type.is_final || target_type.is_exact());

    if (compare_map) {
      __ emit_cond_jump(kNotEqual, no_match, ValueKind::kRef, tmp1, rtt_reg,
                        frozen);
    } else {
      if (!compare_last_super) {
        // Check for rtt equality.
        __ emit_cond_jump(kEqual, &match, ValueKind::kRef, tmp1, rtt_reg,
                          frozen);
      }

      if (is_cast_from_any) {
        // Check for map being a map for a wasm object (struct or array).
        __ Load(LiftoffRegister(scratch2), tmp1, no_reg,
                offsetof(Map, instance_type_) - kHeapObjectTag,
                LoadType::kI32Load16U);
        Label is_wasm_obj;
        __ emit_i32_subi(scratch2, scratch2, FIRST_WASM_OBJECT_TYPE);
        __ emit_i32_cond_jumpi(kUnsignedLessThanEqual, &is_wasm_obj, scratch2,
                               LAST_WASM_OBJECT_TYPE - FIRST_WASM_OBJECT_TYPE,
                               frozen);
        __ emit_i32_cond_jumpi(kNotEqual, no_match, scratch2,
                               WASM_CUSTOM_MAP_TYPE - FIRST_WASM_OBJECT_TYPE,
                               frozen);
        __ bind(&is_wasm_obj);
      }

      // Constant-time subtyping check: load exactly one candidate RTT from the
      // supertypes list.
      if (compare_last_super) {
        DCHECK(type.has_descriptor());
        __ LoadTaggedPointer(tmp1, tmp1, no_reg,
                             offsetof(Map, dependent_code_) - kHeapObjectTag);
      } else {
        // Load the WasmTypeInfo into {tmp1}.
        constexpr int kTypeInfoOffset =
            offsetof(Map, constructor_or_back_pointer_or_native_context_) -
            kHeapObjectTag;
        __ LoadTaggedPointer(tmp1, tmp1, no_reg, kTypeInfoOffset);
        constexpr int kLengthOffset =
            offsetof(WasmTypeInfo, supertypes_length_) - kHeapObjectTag;
        // Check the list's length if needed.
        uint32_t rtt_depth = GetSubtypingDepth(module, target_type.ref_index());
        if (rtt_depth >= kMinimumSupertypeArraySize) {
          LiftoffRegister list_length(scratch2);
          __ LoadSmiAsInt32(list_length, tmp1, kLengthOffset);
          __ emit_i32_cond_jumpi(kUnsignedLessThanEqual, no_match,
                                 list_length.gp(), rtt_depth, frozen);
        }
        // Load the candidate list slot into {tmp1}.
        __ LoadTaggedPointer(tmp1, tmp1, no_reg,
                             WasmTypeInfo::kSupertypesOffset +
                                 rtt_depth * kTaggedSize - kHeapObjectTag);
      }
      __ emit_cond_jump(kNotEqual, no_match, ValueKind::kRef, tmp1, rtt_reg,
                        frozen);
    }

    // Fall through to {match}.
    __ bind(&match);
  }

  void RefTest(FullDecoder* decoder, HeapType target_type, const Value& obj,
               Value* /* result_val */, bool null_succeeds) {
    Label return_false, done;
    LiftoffRegList pinned;
    LiftoffRegister rtt_reg =
        pinned.set(RttCanon(decoder, target_type.ref_index(), pinned));
    LiftoffRegister obj_reg = pinned.set(__ PopToRegister(pinned));
    Register scratch_null =
        pinned.set(__ GetUnusedRegister(kGpReg, pinned)).gp();
    LiftoffRegister result = pinned.set(__ GetUnusedRegister(kGpReg, pinned));
    if (obj.type.is_nullable()) {
      LoadNullValueForCompare(scratch_null, pinned, obj.type);
    }

    {
      FREEZE_STATE(frozen);
      constexpr bool kNoCustomDescriptor = false;
      SubtypeCheck(decoder, obj_reg.gp(), obj.type, rtt_reg.gp(), target_type,
                   scratch_null, result.gp(), &return_false,
                   null_succeeds ? kNullSucceeds : kNullFails,
                   kNoCustomDescriptor, frozen);

      __ LoadConstant(result, WasmValue(1));
      // TODO(jkummerow): Emit near jumps on platforms that have them.
      __ emit_jump(&done);

      __ bind(&return_false);
      __ LoadConstant(result, WasmValue(0));
      __ bind(&done);
    }
    __ PushRegister(kI32, result);
  }

  void CallBuiltinUnsharedTestFromAny(FullDecoder* decoder, Builtin builtin,
                                      bool null_succeeds) {
    LiftoffRegister null_succeeds_reg = __ GetUnusedRegister(kGpReg, {});
    __ LoadConstant(null_succeeds_reg, WasmValue{int32_t{null_succeeds}});
    CallBuiltin(builtin, MakeSig::Returns(kI32).Params(kRefNull, kI32),
                {
                    __ cache_state()->stack_state.end()[-1],
                    VarState{kI32, null_succeeds_reg, 0},
                },
                decoder->position());
    __ DropValues(1);
    __ PushRegister(kI32, LiftoffRegister(kReturnRegister0));
    MaybeOSR();
  }

  void RefTestAbstract(FullDecoder* decoder, const Value& obj, HeapType type,
                       Value* result_val, bool null_succeeds) {
    switch (type.generic_kind()) {
      case GenericKind::kEq:
        if (v8_flags.wasm_shared && !type.is_shared() &&
            obj.type.AsNullable() == wasm::kWasmAnyRef) {
          return CallBuiltinUnsharedTestFromAny(
              decoder, Builtin::kWasmLiftoffIsEqRefUnshared, null_succeeds);
        }
        return AbstractTypeCheck<&LiftoffCompiler::EqCheck>(decoder, obj,
                                                            null_succeeds);
      case GenericKind::kI31:
        return AbstractTypeCheck<&LiftoffCompiler::I31Check>(decoder, obj,
                                                             null_succeeds);
      case GenericKind::kStruct:
        if (v8_flags.wasm_shared && !type.is_shared() &&
            obj.type.AsNullable() == wasm::kWasmAnyRef) {
          return CallBuiltinUnsharedTestFromAny(
              decoder, Builtin::kWasmLiftoffIsStructRefUnshared, null_succeeds);
        }
        return AbstractTypeCheck<&LiftoffCompiler::StructCheck>(decoder, obj,
                                                                null_succeeds);
      case GenericKind::kArray:
        if (v8_flags.wasm_shared && !type.is_shared() &&
            obj.type.AsNullable() == wasm::kWasmAnyRef) {
          return CallBuiltinUnsharedTestFromAny(
              decoder, Builtin::kWasmLiftoffIsArrayRefUnshared, null_succeeds);
        }
        return AbstractTypeCheck<&LiftoffCompiler::ArrayCheck>(decoder, obj,
                                                               null_succeeds);
      case GenericKind::kString:
        return AbstractTypeCheck<&LiftoffCompiler::StringCheck>(decoder, obj,
                                                                null_succeeds);
      case GenericKind::kNone:
      case GenericKind::kNoExtern:
      case GenericKind::kNoFunc:
      case GenericKind::kNoExn:
      case GenericKind::kNoCont:
      case GenericKind::kNoWaitqueue:
        DCHECK(null_succeeds);
        return EmitIsNull(kExprRefIsNull, obj.type);
      case GenericKind::kAny:
      case GenericKind::kFunc:
      case GenericKind::kExtern:
      case GenericKind::kExn:
      case GenericKind::kWaitqueue:
        // These may never need a cast as they are either implicitly convertible
        // or never convertible for any given type.
      case GenericKind::kVoid:
      case GenericKind::kTop:
      case GenericKind::kBottom:
      case GenericKind::kExternString:
        // Internal-only sentinels.
      case GenericKind::kCont:
      case GenericKind::kStringViewWtf8:
      case GenericKind::kStringViewWtf16:
      case GenericKind::kStringViewIter:
        // Not type testable.
        UNREACHABLE();
    }
  }

  void RefCast(FullDecoder* decoder, const Value& obj, Value* result) {
    if (v8_flags.wasm_assume_ref_cast_succeeds) return;
    LiftoffRegister rtt = RttCanon(decoder, result->type.ref_index(), {});
    return RefCastImpl(decoder, result->type, obj, rtt, false);
  }

  void RefCastDescEq(FullDecoder* decoder, const Value& obj, const Value& desc,
                     Value* result) {
    if (v8_flags.wasm_assume_ref_cast_succeeds) {
      __ DropValues(1);  // Drop the descriptor, pretend it was consumed.
      return;
    }
    LiftoffRegister rtt = GetRttFromDescriptorOnStack(decoder, desc);
    return RefCastImpl(decoder, result->type, obj, rtt, true);
  }

  void RefCastImpl(FullDecoder* decoder, ValueType target_type,
                   const Value& obj, LiftoffRegister rtt,
                   bool rtt_is_custom_descriptor) {
    LiftoffRegList pinned{rtt};
    LiftoffRegister obj_reg = pinned.set(__ PopToRegister(pinned));
    Register scratch_null =
        pinned.set(__ GetUnusedRegister(kGpReg, pinned)).gp();
    Register scratch2 = pinned.set(__ GetUnusedRegister(kGpReg, pinned)).gp();
    if (obj.type.is_nullable()) {
      LoadNullValueForCompare(scratch_null, pinned, obj.type);
    }

    {
      NullSucceeds on_null =
          target_type.is_nullable() ? kNullSucceeds : kNullFails;
      OolTrapLabel trap =
          AddOutOfLineTrap(decoder, Builtin::kThrowWasmTrapIllegalCast);
      SubtypeCheck(decoder, obj_reg.gp(), obj.type, rtt.gp(),
                   target_type.heap_type(), scratch_null, scratch2,
                   trap.label(), on_null, rtt_is_custom_descriptor,
                   trap.frozen());
    }
    __ PushRegister(obj.type.kind(), obj_reg);
  }

  void CallBuiltinUnsharedCastFromAny(FullDecoder* decoder, Builtin builtin,
                                      bool null_succeeds) {
    LiftoffRegister null_succeeds_reg = __ GetUnusedRegister(kGpReg, {});
    __ LoadConstant(null_succeeds_reg, WasmValue{int32_t{null_succeeds}});
    CallBuiltin(builtin, MakeSig::Returns(kI32).Params(kRefNull, kI32),
                {
                    __ cache_state()->stack_state.end()[-1],
                    VarState{kI32, null_succeeds_reg, 0},
                },
                decoder->position());
    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);
    MaybeOSR();
  }

  void RefCastAbstract(FullDecoder* decoder, const Value& obj, HeapType type,
                       Value* result_val, bool null_succeeds) {
    if (v8_flags.wasm_assume_ref_cast_succeeds) return;
    switch (type.generic_kind()) {
      case GenericKind::kEq:
        if (v8_flags.wasm_shared && !type.is_shared() &&
            obj.type.AsNullable() == wasm::kWasmAnyRef) {
          return CallBuiltinUnsharedCastFromAny(
              decoder, Builtin::kWasmLiftoffCastEqRefUnshared, null_succeeds);
        }
        return AbstractTypeCast<&LiftoffCompiler::EqCheck>(obj, decoder,
                                                           null_succeeds);
      case GenericKind::kI31:
        return AbstractTypeCast<&LiftoffCompiler::I31Check>(obj, decoder,
                                                            null_succeeds);
      case GenericKind::kStruct:
        if (v8_flags.wasm_shared && !type.is_shared() &&
            obj.type.AsNullable() == wasm::kWasmAnyRef) {
          return CallBuiltinUnsharedCastFromAny(
              decoder, Builtin::kWasmLiftoffCastStructRefUnshared,
              null_succeeds);
        }
        return AbstractTypeCast<&LiftoffCompiler::StructCheck>(obj, decoder,
                                                               null_succeeds);
      case GenericKind::kArray:
        if (v8_flags.wasm_shared && !type.is_shared() &&
            obj.type.AsNullable() == wasm::kWasmAnyRef) {
          return CallBuiltinUnsharedCastFromAny(
              decoder, Builtin::kWasmLiftoffCastArrayRefUnshared,
              null_succeeds);
        }
        return AbstractTypeCast<&LiftoffCompiler::ArrayCheck>(obj, decoder,
                                                              null_succeeds);
      case GenericKind::kString:
        return AbstractTypeCast<&LiftoffCompiler::StringCheck>(obj, decoder,
                                                               null_succeeds);
      case GenericKind::kNone:
      case GenericKind::kNoExtern:
      case GenericKind::kNoFunc:
      case GenericKind::kNoExn:
      case GenericKind::kNoCont:
      case GenericKind::kNoWaitqueue:
        DCHECK(null_succeeds);
        return AssertNullTypecheck(decoder, obj, result_val);
      case GenericKind::kAny:
      case GenericKind::kFunc:
      case GenericKind::kExtern:
      case GenericKind::kExn:
      case GenericKind::kWaitqueue:
        // These may never need a cast as they are either implicitly convertible
        // or never convertible for any given type.
      case GenericKind::kVoid:
      case GenericKind::kTop:
      case GenericKind::kBottom:
      case GenericKind::kExternString:
        // Internal-only sentinels.
      case GenericKind::kCont:
      case GenericKind::kStringViewWtf8:
      case GenericKind::kStringViewWtf16:
      case GenericKind::kStringViewIter:
        // Not castable.
        UNREACHABLE();
    }
  }

  void BrOnCast(FullDecoder* decoder, HeapType target_type, const Value& obj,
                Value* /* result_on_branch */, uint32_t depth,
                bool null_succeeds) {
    LiftoffRegister rtt = RttCanon(decoder, target_type.ref_index(), {});
    return BrOnCastImpl(decoder, target_type, obj, rtt, depth, null_succeeds,
                        false);
  }

  void BrOnCastDescEq(FullDecoder* decoder, HeapType target_type,
                      const Value& obj, const Value& descriptor,
                      Value* /* result_on_branch */, uint32_t depth,
                      bool null_succeeds) {
    LiftoffRegister rtt = GetRttFromDescriptorOnStack(decoder, descriptor);
    // Pretending that the target type is exact skips the supertype check.
    return BrOnCastImpl(decoder, target_type.AsExact(), obj, rtt, depth,
                        null_succeeds, true);
  }
  void BrOnCastImpl(FullDecoder* decoder, HeapType target_type,
                    const Value& obj, LiftoffRegister rtt, uint32_t depth,
                    bool null_succeeds, bool rtt_is_custom_descriptor) {
    LiftoffRegList pinned{rtt};
    // Avoid having sequences of branches do duplicate work.
    if (depth != decoder->control_depth() - 1) {
      __ PrepareForBranch(decoder->control_at(depth)->br_merge()->arity, pinned,
                          LiftoffAssembler::kIncludeLocals);
    }

    Label cont_false;
    LiftoffRegister obj_reg = pinned.set(__ PeekToRegister(0, pinned));
    Register scratch_null =
        pinned.set(__ GetUnusedRegister(kGpReg, pinned)).gp();
    Register scratch2 = pinned.set(__ GetUnusedRegister(kGpReg, pinned)).gp();
    if (obj.type.is_nullable()) {
      LoadNullValue(scratch_null, kWasmAnyRef);
    }
    FREEZE_STATE(frozen);

    NullSucceeds null_handling = null_succeeds ? kNullSucceeds : kNullFails;
    SubtypeCheck(decoder, obj_reg.gp(), obj.type, rtt.gp(), target_type,
                 scratch_null, scratch2, &cont_false, null_handling,
                 rtt_is_custom_descriptor, frozen);

    BrOrRet(decoder, depth);

    __ bind(&cont_false);
  }

  void BrOnCastFail(FullDecoder* decoder, HeapType target_type,
                    const Value& obj, Value* /* result_on_fallthrough */,
                    uint32_t depth, bool null_succeeds) {
    LiftoffRegister rtt = RttCanon(decoder, target_type.ref_index(), {});
    return BrOnCastFailImpl(decoder, target_type, obj, rtt, depth,
                            null_succeeds, false);
  }

  void BrOnCastDescEqFail(FullDecoder* decoder, HeapType target_type,
                          const Value& obj, const Value& descriptor,
                          Value* /* result_on_fallthrough */, uint32_t depth,
                          bool null_succeeds) {
    LiftoffRegister rtt = GetRttFromDescriptorOnStack(decoder, descriptor);
    // Pretending that the target type is exact skips the supertype check.
    return BrOnCastFailImpl(decoder, target_type.AsExact(), obj, rtt, depth,
                            null_succeeds, true);
  }

  void BrOnCastFailImpl(FullDecoder* decoder, HeapType target_type,
                        const Value& obj, LiftoffRegister rtt, uint32_t depth,
                        bool null_succeeds, bool rtt_is_custom_descriptor) {
    LiftoffRegList pinned{rtt};
    // Avoid having sequences of branches do duplicate work.
    if (depth != decoder->control_depth() - 1) {
      __ PrepareForBranch(decoder->control_at(depth)->br_merge()->arity, pinned,
                          LiftoffAssembler::kIncludeLocals);
    }

    Label cont_branch, fallthrough;

    LiftoffRegister obj_reg = pinned.set(__ PeekToRegister(0, pinned));
    Register scratch_null =
        pinned.set(__ GetUnusedRegister(kGpReg, pinned)).gp();
    Register scratch2 = pinned.set(__ GetUnusedRegister(kGpReg, pinned)).gp();
    if (obj.type.is_nullable()) {
      LoadNullValue(scratch_null, kWasmAnyRef);
    }
    FREEZE_STATE(frozen);

    NullSucceeds null_handling = null_succeeds ? kNullSucceeds : kNullFails;
    SubtypeCheck(decoder, obj_reg.gp(), obj.type, rtt.gp(), target_type,
                 scratch_null, scratch2, &cont_branch, null_handling,
                 rtt_is_custom_descriptor, frozen);
    __ emit_jump(&fallthrough);

    __ bind(&cont_branch);
    BrOrRet(decoder, depth);

    __ bind(&fallthrough);
  }

  void BrOnCastAbstractFromAnyRejectShared(FullDecoder* decoder, uint32_t depth,
                                           bool null_succeeds, Builtin builtin,
                                           bool inverted) {
    // Avoid having sequences of branches do duplicate work.
    if (depth != decoder->control_depth() - 1) {
      __ PrepareForBranch(decoder->control_at(depth)->br_merge()->arity, {},
                          LiftoffAssembler::kIncludeLocals);
    }

    LiftoffRegister null_succeeds_reg = __ GetUnusedRegister(kGpReg, {});
    __ LoadConstant(null_succeeds_reg, WasmValue{int32_t{null_succeeds}});
    CallBuiltin(builtin, MakeSig::Returns(kI32).Params(kRefNull, kI32),
                {
                    __ cache_state()->stack_state.end()[-1],
                    VarState{kI32, null_succeeds_reg, 0},
                },
                decoder->position());
    FREEZE_STATE(frozen);
    Label no_match;
    __ emit_cond_jump(inverted ? kNotZero : kZero, &no_match, kI32,
                      kReturnRegister0, no_reg, frozen);
    BrOrRet(decoder, depth);
    __ bind(&no_match);
  }

  void BrOnCastAbstract(FullDecoder* decoder, const Value& obj, HeapType type,
                        Value* result_on_branch, uint32_t depth,
                        bool null_succeeds) {
    switch (type.generic_kind()) {
      case GenericKind::kEq:
        if (v8_flags.wasm_shared && !type.is_shared() &&
            obj.type.AsNullable() == wasm::kWasmAnyRef) {
          return BrOnCastAbstractFromAnyRejectShared(
              decoder, depth, null_succeeds,
              Builtin::kWasmLiftoffIsEqRefUnshared, false);
        }
        return BrOnAbstractType<&LiftoffCompiler::EqCheck>(obj, decoder, depth,
                                                           null_succeeds);
      case GenericKind::kI31:
        return BrOnAbstractType<&LiftoffCompiler::I31Check>(obj, decoder, depth,
                                                            null_succeeds);
      case GenericKind::kStruct:
        if (v8_flags.wasm_shared && !type.is_shared() &&
            obj.type.AsNullable() == wasm::kWasmAnyRef) {
          return BrOnCastAbstractFromAnyRejectShared(
              decoder, depth, null_succeeds,
              Builtin::kWasmLiftoffIsStructRefUnshared, false);
        }
        return BrOnAbstractType<&LiftoffCompiler::StructCheck>(
            obj, decoder, depth, null_succeeds);
      case GenericKind::kArray:
        if (v8_flags.wasm_shared && !type.is_shared() &&
            obj.type.AsNullable() == wasm::kWasmAnyRef) {
          return BrOnCastAbstractFromAnyRejectShared(
              decoder, depth, null_succeeds,
              Builtin::kWasmLiftoffIsArrayRefUnshared, false);
        }
        return BrOnAbstractType<&LiftoffCompiler::ArrayCheck>(
            obj, decoder, depth, null_succeeds);
      case GenericKind::kString:
        return BrOnAbstractType<&LiftoffCompiler::StringCheck>(
            obj, decoder, depth, null_succeeds);
      case GenericKind::kNone:
      case GenericKind::kNoExtern:
      case GenericKind::kNoFunc:
      case GenericKind::kNoExn:
      case GenericKind::kNoCont:
      case GenericKind::kNoWaitqueue:
        DCHECK(null_succeeds);
        return BrOnNull(decoder, obj, depth, /*pass_null_along_branch*/ true,
                        nullptr);
      case GenericKind::kAny:
      case GenericKind::kFunc:
      case GenericKind::kExtern:
      case GenericKind::kExn:
      case GenericKind::kWaitqueue:
        // These may never need a cast as they are either implicitly convertible
        // or never convertible for any given type.
      case GenericKind::kVoid:
      case GenericKind::kTop:
      case GenericKind::kBottom:
      case GenericKind::kExternString:
        // Internal sentinels.
      case GenericKind::kCont:
      case GenericKind::kStringViewWtf8:
      case GenericKind::kStringViewWtf16:
      case GenericKind::kStringViewIter:
        // Not castable.
        UNREACHABLE();
    }
  }

  void BrOnCastFailAbstract(FullDecoder* decoder, const Value& obj,
                            HeapType type, Value* result_on_fallthrough,
                            uint32_t depth, bool null_succeeds) {
    switch (type.generic_kind()) {
      case GenericKind::kEq:
        if (v8_flags.wasm_shared && !type.is_shared() &&
            obj.type.AsNullable() == wasm::kWasmAnyRef) {
          return BrOnCastAbstractFromAnyRejectShared(
              decoder, depth, null_succeeds,
              Builtin::kWasmLiftoffIsEqRefUnshared, true);
        }
        return BrOnNonAbstractType<&LiftoffCompiler::EqCheck>(
            obj, decoder, depth, null_succeeds);
      case GenericKind::kI31:
        return BrOnNonAbstractType<&LiftoffCompiler::I31Check>(
            obj, decoder, depth, null_succeeds);
      case GenericKind::kStruct:
        if (v8_flags.wasm_shared && !type.is_shared() &&
            obj.type.AsNullable() == wasm::kWasmAnyRef) {
          return BrOnCastAbstractFromAnyRejectShared(
              decoder, depth, null_succeeds,
              Builtin::kWasmLiftoffIsStructRefUnshared, true);
        }
        return BrOnNonAbstractType<&LiftoffCompiler::StructCheck>(
            obj, decoder, depth, null_succeeds);
      case GenericKind::kArray:
        if (v8_flags.wasm_shared && !type.is_shared() &&
            obj.type.AsNullable() == wasm::kWasmAnyRef) {
          return BrOnCastAbstractFromAnyRejectShared(
              decoder, depth, null_succeeds,
              Builtin::kWasmLiftoffIsArrayRefUnshared, true);
        }
        return BrOnNonAbstractType<&LiftoffCompiler::ArrayCheck>(
            obj, decoder, depth, null_succeeds);
      case GenericKind::kString:
        return BrOnNonAbstractType<&LiftoffCompiler::StringCheck>(
            obj, decoder, depth, null_succeeds);
      case GenericKind::kNone:
      case GenericKind::kNoExtern:
      case GenericKind::kNoFunc:
      case GenericKind::kNoExn:
      case GenericKind::kNoCont:
      case GenericKind::kNoWaitqueue:
        DCHECK(null_succeeds);
        return BrOnNonNull(decoder, obj, nullptr, depth,
                           /*drop_null_on_fallthrough*/ false);
      case GenericKind::kAny:
      case GenericKind::kFunc:
      case GenericKind::kExtern:
      case GenericKind::kExn:
      case GenericKind::kWaitqueue:
        // These may never need a cast as they are either implicitly convertible
        // or never convertible for any given type.
      case GenericKind::kVoid:
      case GenericKind::kTop:
      case GenericKind::kBottom:
      case GenericKind::kExternString:
        // Internal sentinels.
      case GenericKind::kCont:
      case GenericKind::kStringViewWtf8:
      case GenericKind::kStringViewWtf16:
      case GenericKind::kStringViewIter:
        // Not castable.
        UNREACHABLE();
    }
  }

  struct TypeCheck {
    Register obj_reg = no_reg;
    ValueType obj_type;
    Register tmp = no_reg;
    Label* no_match;
    Builtin no_match_trap;
    std::optional<OolTrapLabel> trap;
    bool null_succeeds;

    TypeCheck(ValueType obj_type, Label* no_match, bool null_succeeds,
              Builtin no_match_trap = Builtin::kNoBuiltinId)
        : obj_type(obj_type),
          no_match(no_match),
          no_match_trap(no_match_trap),
          null_succeeds(null_succeeds) {
      // Either a non-trapping no_match label needs to be provided or a builtin
      // to trap with in case the type check fails.
      DCHECK_NE(no_match == nullptr, no_match_trap == Builtin::kNoBuiltinId);
    }

    Register null_reg() { return tmp; }       // After {Initialize}.
    Register instance_type() { return tmp; }  // After {LoadInstanceType}.
  };

  enum PopOrPeek { kPop, kPeek };

  void Initialize(TypeCheck& check, FullDecoder* decoder, PopOrPeek pop_or_peek,
                  ValueType type) {
    LiftoffRegList pinned;
    if (pop_or_peek == kPop) {
      check.obj_reg = pinned.set(__ PopToRegister(pinned)).gp();
    } else {
      check.obj_reg = pinned.set(__ PeekToRegister(0, pinned)).gp();
    }
    check.tmp = pinned.set(__ GetUnusedRegister(kGpReg, pinned)).gp();
    if (check.obj_type.is_nullable()) {
      LoadNullValue(check.null_reg(), type);
    }
    if (check.no_match == nullptr) {
      check.trap.emplace(AddOutOfLineTrap(decoder, check.no_match_trap));
      check.no_match = check.trap->label();
    }
  }
  void LoadInstanceType(TypeCheck& check, const FreezeCacheState& frozen,
                        Label* on_smi) {
    // The check for null_succeeds == true has to be handled by the caller!
    // TODO(mliedtke): Reiterate the null_succeeds case once all generic cast
    // instructions are implemented.
    if (!check.null_succeeds && check.obj_type.is_nullable()) {
      __ emit_cond_jump(kEqual, check.no_match, kRefNull, check.obj_reg,
                        check.null_reg(), frozen);
    }
    __ emit_smi_check(check.obj_reg, on_smi, LiftoffAssembler::kJumpOnSmi,
                      frozen);
    __ LoadMap(check.instance_type(), check.obj_reg);
    __ Load(LiftoffRegister(check.instance_type()), check.instance_type(),
            no_reg, offsetof(Map, instance_type_) - kHeapObjectTag,
            LoadType::kI32Load16U);
  }

  // Abstract type checkers. They all fall through on match.
  void StructCheck(TypeCheck& check, const FreezeCacheState& frozen) {
    Label match;
    LoadInstanceType(check, frozen, check.no_match);
    LiftoffRegister instance_type(check.instance_type());
    __ emit_i32_cond_jumpi(kEqual, &match, check.instance_type(),
                           WASM_STRUCT_TYPE, frozen);
    __ emit_i32_cond_jumpi(kNotEqual, check.no_match, check.instance_type(),
                           WASM_CUSTOM_MAP_TYPE, frozen);
    __ bind(&match);
  }

  void ArrayCheck(TypeCheck& check, const FreezeCacheState& frozen) {
    LoadInstanceType(check, frozen, check.no_match);
    LiftoffRegister instance_type(check.instance_type());
    __ emit_i32_cond_jumpi(kNotEqual, check.no_match, check.instance_type(),
                           WASM_ARRAY_TYPE, frozen);
  }

  void I31Check(TypeCheck& check, const FreezeCacheState& frozen) {
    __ emit_smi_check(check.obj_reg, check.no_match,
                      LiftoffAssembler::kJumpOnNotSmi, frozen);
  }

  void EqCheck(TypeCheck& check, const FreezeCacheState& frozen) {
    Label match;
    LoadInstanceType(check, frozen, &match);
    // We're going to test a range of WasmObject instance types with a single
    // unsigned comparison.
    Register tmp = check.instance_type();
    __ emit_i32_subi(tmp, tmp, FIRST_WASM_OBJECT_TYPE);
    __ emit_i32_cond_jumpi(kUnsignedLessThanEqual, &match, tmp,
                           LAST_WASM_OBJECT_TYPE - FIRST_WASM_OBJECT_TYPE,
                           frozen);
    // This will look weird in disassembly, but we want to prioritize the
    // fast path (non-descriptor object, successful cast).
    __ emit_i32_cond_jumpi(kNotEqual, check.no_match, tmp,
                           WASM_CUSTOM_MAP_TYPE - FIRST_WASM_OBJECT_TYPE,
                           frozen);
    __ bind(&match);
  }

  void StringCheck(TypeCheck& check, const FreezeCacheState& frozen) {
    LoadInstanceType(check, frozen, check.no_match);
    LiftoffRegister instance_type(check.instance_type());
    __ emit_i32_cond_jumpi(kUnsignedGreaterThanEqual, check.no_match,
                           check.instance_type(), FIRST_NONSTRING_TYPE, frozen);
  }

  using TypeChecker = void (LiftoffCompiler::*)(TypeCheck& check,
                                                const FreezeCacheState& frozen);

  template <TypeChecker type_checker>
  void AbstractTypeCheck(FullDecoder* decoder, const Value& object,
                         bool null_succeeds) {
    Label match, no_match, done;
    TypeCheck check(object.type, &no_match, null_succeeds);
    Initialize(check, decoder, kPop, object.type);
    LiftoffRegister result(check.tmp);
    {
      FREEZE_STATE(frozen);

      if (null_succeeds && check.obj_type.is_nullable()) {
        __ emit_cond_jump(kEqual, &match, kRefNull, check.obj_reg,
                          check.null_reg(), frozen);
      }

      (this->*type_checker)(check, frozen);

      __ bind(&match);
      __ LoadConstant(result, WasmValue(1));
      // TODO(jkummerow): Emit near jumps on platforms that have them.
      __ emit_jump(&done);

      __ bind(&no_match);
      __ LoadConstant(result, WasmValue(0));
      __ bind(&done);
    }
    __ PushRegister(kI32, result);
  }

  template <TypeChecker type_checker>
  void AbstractTypeCast(const Value& object, FullDecoder* decoder,
                        bool null_succeeds) {
    Label match;
    TypeCheck check(object.type, nullptr, null_succeeds,
                    Builtin::kThrowWasmTrapIllegalCast);
    Initialize(check, decoder, kPeek, object.type);
    FREEZE_STATE(frozen);

    if (null_succeeds && check.obj_type.is_nullable()) {
      __ emit_cond_jump(kEqual, &match, kRefNull, check.obj_reg,
                        check.null_reg(), frozen);
    }
    (this->*type_checker)(check, frozen);
    __ bind(&match);
  }

  template <TypeChecker type_checker>
  void BrOnAbstractType(const Value& object, FullDecoder* decoder,
                        uint32_t br_depth, bool null_succeeds) {
    // Avoid having sequences of branches do duplicate work.
    if (br_depth != decoder->control_depth() - 1) {
      __ PrepareForBranch(decoder->control_at(br_depth)->br_merge()->arity, {},
                          LiftoffAssembler::kIncludeLocals);
    }

    Label no_match, match;
    TypeCheck check(object.type, &no_match, null_succeeds);
    Initialize(check, decoder, kPeek, object.type);
    {
      FREEZE_STATE(frozen);

      if (null_succeeds && check.obj_type.is_nullable()) {
        __ emit_cond_jump(kEqual, &match, kRefNull, check.obj_reg,
                          check.null_reg(), frozen);
      }

      (this->*type_checker)(check, frozen);
      __ bind(&match);
    }
    BrOrRet(decoder, br_depth);

    __ bind(&no_match);
  }

  template <TypeChecker type_checker>
  void BrOnNonAbstractType(const Value& object, FullDecoder* decoder,
                           uint32_t br_depth, bool null_succeeds) {
    // Avoid having sequences of branches do duplicate work.
    if (br_depth != decoder->control_depth() - 1) {
      __ PrepareForBranch(decoder->control_at(br_depth)->br_merge()->arity, {},
                          LiftoffAssembler::kIncludeLocals);
    }

    Label no_match, end;
    TypeCheck check(object.type, &no_match, null_succeeds);
    Initialize(check, decoder, kPeek, object.type);
    {
      FREEZE_STATE(frozen);

      if (null_succeeds && check.obj_type.is_nullable()) {
        __ emit_cond_jump(kEqual, &end, kRefNull, check.obj_reg,
                          check.null_reg(), frozen);
      }

      (this->*type_checker)(check, frozen);
      __ emit_jump(&end);

      __ bind(&no_match);
    }
    BrOrRet(decoder, br_depth);

    __ bind(&end);
  }

  void StringNewWtf8(FullDecoder* decoder, const MemoryIndexImmediate& imm,
                     const unibrow::Utf8Variant variant, const Value& offset,
                     const Value& size, Value* result) {
    FuzzerChargeSteps(decoder, 0);
    LiftoffRegList pinned;

    VarState memory_var{kI32, static_cast<int>(imm.index), 0};

    LiftoffRegister config_reg =
        pinned.set(__ GetUnusedRegister(kGpReg, pinned));
    UnicodeConfig config(variant, imm.memory->is_shared,
                         result->type.is_shared());
    LoadSmi(config_reg, config.raw_as_int());
    VarState config_var(kSmiKind, config_reg, 0);

    VarState& size_var = __ cache_state()->stack_state.end()[-1];

    DCHECK(MatchingMemType(imm.memory, 1));
    VarState address = IndexToVarStateSaturating(1, &pinned);

    CallBuiltin(
        Builtin::kWasmStringNewWtf8,
        MakeSig::Returns(kRefNull).Params(kIntPtrKind, kI32, kI32, kSmiKind),
        {address, size_var, memory_var, config_var}, decoder->position());
    __ DropValues(2);
    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);

    LiftoffRegister result_reg(kReturnRegister0);
    __ PushRegister(kRef, result_reg);
  }

  void StringNewWtf8Array(FullDecoder* decoder,
                          const unibrow::Utf8Variant variant,
                          const Value& array, const Value& start,
                          const Value& end, Value* result) {
    FuzzerChargeSteps(decoder, 0);
    LiftoffRegList pinned;

    LiftoffRegister array_reg = pinned.set(
        __ LoadToRegister(__ cache_state()->stack_state.end()[-3], pinned));
    MaybeEmitNullCheck(decoder, array_reg.gp(), pinned, array.type);
    VarState array_var(kRef, array_reg, 0);

    LiftoffRegister config_reg =
        pinned.set(__ GetUnusedRegister(kGpReg, pinned));
    UnicodeConfig config(variant, array.type.is_shared(),
                         result->type.is_shared());
    LoadSmi(config_reg, config.raw_as_int());
    VarState config_var(kSmiKind, config_reg, 0);

    CallBuiltin(Builtin::kWasmStringNewWtf8Array,
                MakeSig::Returns(kRefNull).Params(kI32, kI32, kRef, kSmiKind),
                {__ cache_state()->stack_state.end()[-2],  // start
                 __ cache_state()->stack_state.end()[-1],  // end
                 array_var, config_var},
                decoder->position());
    __ cache_state()->stack_state.pop_back(3);
    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);

    LiftoffRegister result_reg(kReturnRegister0);
    __ PushRegister(kRef, result_reg);
  }

  void StringNewWtf16(FullDecoder* decoder, const MemoryIndexImmediate& imm,
                      const Value& offset, const Value& size, Value* result) {
    FuzzerChargeSteps(decoder, 0);
    LiftoffRegList pinned;

    VarState memory_var{kI32, static_cast<int32_t>(imm.index), 0};

    LiftoffRegister config_reg =
        pinned.set(__ GetUnusedRegister(kGpReg, pinned));
    UnicodeConfig config(imm.memory->is_shared, result->type.is_shared());
    LoadSmi(config_reg, config.raw_as_int());
    VarState config_var(kSmiKind, config_reg, 0);

    VarState& size_var = __ cache_state()->stack_state.end()[-1];

    DCHECK(MatchingMemType(imm.memory, 1));
    VarState address = IndexToVarStateSaturating(1, &pinned);

    CallBuiltin(
        Builtin::kWasmStringNewWtf16,
        MakeSig::Returns(kRef).Params(kI32, kIntPtrKind, kI32, kSmiKind),
        {memory_var, address, size_var, config_var}, decoder->position());
    __ DropValues(2);
    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);

    LiftoffRegister result_reg(kReturnRegister0);
    __ PushRegister(kRef, result_reg);
  }

  void StringNewWtf16Array(FullDecoder* decoder, const Value& array,
                           const Value& start, const Value& end,
                           Value* result) {
    FuzzerChargeSteps(decoder, 0);
    LiftoffRegList pinned;

    LiftoffRegister array_reg = pinned.set(
        __ LoadToRegister(__ cache_state()->stack_state.end()[-3], pinned));
    MaybeEmitNullCheck(decoder, array_reg.gp(), pinned, array.type);
    VarState array_var(kRef, array_reg, 0);

    LiftoffRegister config_reg =
        pinned.set(__ GetUnusedRegister(kGpReg, pinned));
    UnicodeConfig config(array.type.is_shared(), result->type.is_shared());
    LoadSmi(config_reg, config.raw_as_int());
    VarState config_var(kSmiKind, config_reg, 0);

    CallBuiltin(Builtin::kWasmStringNewWtf16Array,
                MakeSig::Returns(kRef).Params(kRef, kI32, kI32, kSmiKind),
                {
                    array_var,
                    __ cache_state()->stack_state.end()[-2],  // start
                    __ cache_state()->stack_state.end()[-1],  // end
                    config_var,
                },
                decoder->position());
    __ cache_state()->stack_state.pop_back(3);
    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);

    LiftoffRegister result_reg(kReturnRegister0);
    __ PushRegister(kRef, result_reg);
  }

  void StringConst(FullDecoder* decoder, const StringConstImmediate& imm,
                   Value* result) {
    VarState index_var{kI32, static_cast<int32_t>(imm.index), 0};

    CallBuiltin(Builtin::kWasmStringConst, MakeSig::Returns(kRef).Params(kI32),
                {index_var}, decoder->position());
    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);

    LiftoffRegister result_reg(kReturnRegister0);
    __ PushRegister(kRef, result_reg);
  }

  void StringMeasureWtf8(FullDecoder* decoder,
                         const unibrow::Utf8Variant variant, const Value& str,
                         Value* result) {
    LiftoffRegList pinned;
    LiftoffRegister string_reg = pinned.set(__ PopToRegister(pinned));
    MaybeEmitNullCheck(decoder, string_reg.gp(), pinned, str.type);
    FuzzerChargeStringLength(decoder, string_reg, pinned);
    VarState string_var(kRef, string_reg, 0);

    Builtin builtin;
    switch (variant) {
      case unibrow::Utf8Variant::kUtf8:
        builtin = Builtin::kWasmStringMeasureUtf8;
        break;
      case unibrow::Utf8Variant::kLossyUtf8:
      case unibrow::Utf8Variant::kWtf8:
        builtin = Builtin::kWasmStringMeasureWtf8;
        break;
      case unibrow::Utf8Variant::kUtf8NoTrap:
        UNREACHABLE();
    }
    CallBuiltin(builtin, MakeSig::Returns(kI32).Params(kRef),
                {
                    string_var,
                },
                decoder->position());
    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);

    LiftoffRegister result_reg(kReturnRegister0);
    __ PushRegister(kI32, result_reg);
  }

  void StringMeasureWtf16(FullDecoder* decoder, const Value& str,
                          Value* result) {
    LiftoffRegList pinned;
    LiftoffRegister string_reg = pinned.set(__ PopToRegister(pinned));
    MaybeEmitNullCheck(decoder, string_reg.gp(), pinned, str.type);
    FuzzerChargeStringLength(decoder, string_reg, pinned);
    LiftoffRegister value = __ GetUnusedRegister(kGpReg, pinned);
    LoadObjectField(decoder, value, string_reg.gp(), no_reg,
                    offsetof(String, length_) - kHeapObjectTag, ValueKind::kI32,
                    false /* is_signed */, false /* trapping */);
    __ PushRegister(kI32, value);
  }

  void StringEncodeWtf8(FullDecoder* decoder, const MemoryIndexImmediate& imm,
                        const unibrow::Utf8Variant variant, const Value& str,
                        const Value& offset, Value* result) {
    LiftoffRegList pinned;

    DCHECK(MatchingMemType(imm.memory, 0));
    VarState offset_var = IndexToVarStateSaturating(0, &pinned);

    LiftoffRegister string_reg = pinned.set(
        __ LoadToRegister(__ cache_state()->stack_state.end()[-2], pinned));
    MaybeEmitNullCheck(decoder, string_reg.gp(), pinned, str.type);
    FuzzerChargeStringLength(decoder, string_reg, pinned);
    VarState string_var(kRef, string_reg, 0);

    VarState memory_var{kI32, static_cast<int32_t>(imm.index), 0};
    VarState variant_var{kI32, static_cast<int32_t>(variant), 0};

    CallBuiltin(Builtin::kWasmStringEncodeWtf8,
                MakeSig::Returns(kI32).Params(kIntPtrKind, kI32, kI32, kRef),
                {offset_var, memory_var, variant_var, string_var},
                decoder->position());
    __ DropValues(2);
    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);

    LiftoffRegister result_reg(kReturnRegister0);
    __ PushRegister(kI32, result_reg);
  }

  void StringEncodeWtf8Array(FullDecoder* decoder,
                             const unibrow::Utf8Variant variant,
                             const Value& str, const Value& array,
                             const Value& start, Value* result) {
    LiftoffRegList pinned;

    LiftoffRegister array_reg = pinned.set(
        __ LoadToRegister(__ cache_state()->stack_state.end()[-2], pinned));
    MaybeEmitNullCheck(decoder, array_reg.gp(), pinned, array.type);
    VarState array_var(kRef, array_reg, 0);

    LiftoffRegister string_reg = pinned.set(
        __ LoadToRegister(__ cache_state()->stack_state.end()[-3], pinned));
    MaybeEmitNullCheck(decoder, string_reg.gp(), pinned, str.type);
    FuzzerChargeStringLength(decoder, string_reg, pinned);
    VarState string_var(kRef, string_reg, 0);

    VarState& start_var = __ cache_state()->stack_state.end()[-1];

    LiftoffRegister variant_reg =
        pinned.set(__ GetUnusedRegister(kGpReg, pinned));
    LoadSmi(variant_reg, static_cast<int32_t>(variant));
    VarState variant_var(kSmiKind, variant_reg, 0);

    CallBuiltin(Builtin::kWasmStringEncodeWtf8Array,
                MakeSig::Returns(kI32).Params(kRef, kRef, kI32, kSmiKind),
                {
                    string_var,
                    array_var,
                    start_var,
                    variant_var,
                },
                decoder->position());
    __ DropValues(3);
    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);

    LiftoffRegister result_reg(kReturnRegister0);
    __ PushRegister(kI32, result_reg);
  }

  void StringEncodeWtf16(FullDecoder* decoder, const MemoryIndexImmediate& imm,
                         const Value& str, const Value& offset, Value* result) {
    LiftoffRegList pinned;

    DCHECK(MatchingMemType(imm.memory, 0));
    VarState offset_var = IndexToVarStateSaturating(0, &pinned);

    LiftoffRegister string_reg = pinned.set(
        __ LoadToRegister(__ cache_state()->stack_state.end()[-2], pinned));
    MaybeEmitNullCheck(decoder, string_reg.gp(), pinned, str.type);
    FuzzerChargeStringLength(decoder, string_reg, pinned);
    VarState string_var(kRef, string_reg, 0);

    VarState memory_var{kI32, static_cast<int32_t>(imm.index), 0};

    CallBuiltin(Builtin::kWasmStringEncodeWtf16,
                MakeSig::Returns(kI32).Params(kRef, kIntPtrKind, kI32),
                {string_var, offset_var, memory_var}, decoder->position());
    __ DropValues(2);
    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);

    LiftoffRegister result_reg(kReturnRegister0);
    __ PushRegister(kI32, result_reg);
  }

  void StringEncodeWtf16Array(FullDecoder* decoder, const Value& str,
                              const Value& array, const Value& start,
                              Value* result) {
    LiftoffRegList pinned;

    LiftoffRegister array_reg = pinned.set(
        __ LoadToRegister(__ cache_state()->stack_state.end()[-2], pinned));
    MaybeEmitNullCheck(decoder, array_reg.gp(), pinned, array.type);
    VarState array_var(kRef, array_reg, 0);

    LiftoffRegister string_reg = pinned.set(
        __ LoadToRegister(__ cache_state()->stack_state.end()[-3], pinned));
    MaybeEmitNullCheck(decoder, string_reg.gp(), pinned, str.type);
    FuzzerChargeStringLength(decoder, string_reg, pinned);
    VarState string_var(kRef, string_reg, 0);

    VarState& start_var = __ cache_state()->stack_state.end()[-1];

    CallBuiltin(Builtin::kWasmStringEncodeWtf16Array,
                MakeSig::Returns(kI32).Params(kRef, kRef, kI32),
                {
                    string_var,
                    array_var,
                    start_var,
                },
                decoder->position());
    __ DropValues(3);
    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);

    LiftoffRegister result_reg(kReturnRegister0);
    __ PushRegister(kI32, result_reg);
  }

  void StringConcat(FullDecoder* decoder, const Value& head, const Value& tail,
                    Value* result) {
    LiftoffRegList pinned;

    LiftoffRegister tail_reg = pinned.set(__ PopToRegister(pinned));
    MaybeEmitNullCheck(decoder, tail_reg.gp(), pinned, tail.type);
    VarState tail_var(kRef, tail_reg, 0);

    LiftoffRegister head_reg = pinned.set(__ PopToRegister(pinned));
    MaybeEmitNullCheck(decoder, head_reg.gp(), pinned, head.type);
    VarState head_var(kRef, head_reg, 0);

    CallBuiltin(Builtin::kWasmStringConcat,
                MakeSig::Returns(kRef).Params(kRef, kRef),
                {
                    head_var,
                    tail_var,
                },
                decoder->position());
    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);

    LiftoffRegister result_reg(kReturnRegister0);
    __ PushRegister(kRef, result_reg);
  }

  void StringEq(FullDecoder* decoder, const Value& a, const Value& b,
                Value* result) {
    LiftoffRegister result_reg(kReturnRegister0);
    LiftoffRegList pinned{result_reg};
    LiftoffRegister b_reg = pinned.set(__ PopToModifiableRegister(pinned));
    LiftoffRegister a_reg = pinned.set(__ PopToModifiableRegister(pinned));
    __ SpillAllRegisters();

    Label done;

    {
      LiftoffRegister null = pinned.set(__ GetUnusedRegister(kGpReg, pinned));
      bool check_for_null = a.type.is_nullable() || b.type.is_nullable();
      if (check_for_null) {
        LoadNullValueForCompare(null.gp(), pinned, kWasmStringRef);
      }

      FREEZE_STATE(frozen);

      // If values pointer-equal, result is 1.
      __ LoadConstant(result_reg, WasmValue(int32_t{1}));
      __ emit_cond_jump(kEqual, &done, kRefNull, a_reg.gp(), b_reg.gp(),
                        frozen);

      // Otherwise if either operand is null, result is 0.
      if (check_for_null) {
        __ LoadConstant(result_reg, WasmValue(int32_t{0}));
        if (a.type.is_nullable()) {
          __ emit_cond_jump(kEqual, &done, kRefNull, a_reg.gp(), null.gp(),
                            frozen);
        }
        if (b.type.is_nullable()) {
          __ emit_cond_jump(kEqual, &done, kRefNull, b_reg.gp(), null.gp(),
                            frozen);
        }
      }

      // Ending the frozen state here is fine, because we already spilled the
      // rest of the cache, and the subsequent runtime call will reset the cache
      // state anyway.
    }

    // Operands are pointer-distinct and neither is null; call out to the
    // runtime.

    // Slow path is linear in string length.
    FuzzerChargeStringLength(decoder, a_reg, pinned);
    FuzzerChargeStringLength(decoder, b_reg, pinned);

    VarState a_var(kRef, a_reg, 0);
    VarState b_var(kRef, b_reg, 0);
    CallBuiltin(Builtin::kWasmStringEqual,
                MakeSig::Returns(kI32).Params(kRef, kRef),
                {
                    a_var,
                    b_var,
                },
                decoder->position());
    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);

    __ bind(&done);

    __ PushRegister(kI32, result_reg);
  }

  void StringIsUSVSequence(FullDecoder* decoder, const Value& str,
                           Value* result) {
    LiftoffRegList pinned;

    LiftoffRegister str_reg = pinned.set(__ PopToRegister(pinned));
    MaybeEmitNullCheck(decoder, str_reg.gp(), pinned, str.type);
    FuzzerChargeStringLength(decoder, str_reg, pinned);
    VarState str_var(kRef, str_reg, 0);

    CallBuiltin(Builtin::kWasmStringIsUSVSequence,
                MakeSig::Returns(kI32).Params(kRef),
                {
                    str_var,
                },
                decoder->position());
    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);

    LiftoffRegister result_reg(kReturnRegister0);
    __ PushRegister(kI32, result_reg);
  }

  void StringAsWtf8(FullDecoder* decoder, const Value& str, Value* result) {
    LiftoffRegList pinned;

    LiftoffRegister str_reg = pinned.set(__ PopToRegister(pinned));
    MaybeEmitNullCheck(decoder, str_reg.gp(), pinned, str.type);
    FuzzerChargeStringLength(decoder, str_reg, pinned);
    VarState str_var(kRef, str_reg, 0);

    CallBuiltin(Builtin::kWasmStringAsWtf8, MakeSig::Returns(kRef).Params(kRef),
                {
                    str_var,
                },
                decoder->position());
    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);

    LiftoffRegister result_reg(kReturnRegister0);
    __ PushRegister(kRef, result_reg);
  }

  void StringViewWtf8Advance(FullDecoder* decoder, const Value& view,
                             const Value& pos, const Value& bytes,
                             Value* result) {
    LiftoffRegList pinned;

    VarState& bytes_var = __ cache_state()->stack_state.end()[-1];
    VarState& pos_var = __ cache_state()->stack_state.end()[-2];

    LiftoffRegister view_reg = pinned.set(
        __ LoadToRegister(__ cache_state()->stack_state.end()[-3], pinned));
    MaybeEmitNullCheck(decoder, view_reg.gp(), pinned, view.type);
    FuzzerChargeSteps(decoder, 0, pinned);
    VarState view_var(kRef, view_reg, 0);

    CallBuiltin(Builtin::kWasmStringViewWtf8Advance,
                MakeSig::Returns(kI32).Params(kRef, kI32, kI32),
                {
                    view_var,
                    pos_var,
                    bytes_var,
                },
                decoder->position());
    __ DropValues(3);
    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);

    LiftoffRegister result_reg(kReturnRegister0);
    __ PushRegister(kI32, result_reg);
  }

  void StringViewWtf8Encode(FullDecoder* decoder,
                            const MemoryIndexImmediate& imm,
                            const unibrow::Utf8Variant variant,
                            const Value& view, const Value& addr,
                            const Value& pos, const Value& bytes,
                            Value* next_pos, Value* bytes_written) {
    FuzzerChargeSteps(decoder, 0);
    LiftoffRegList pinned;

    VarState& bytes_var = __ cache_state()->stack_state.end()[-1];
    VarState& pos_var = __ cache_state()->stack_state.end()[-2];

    DCHECK(MatchingMemType(imm.memory, 2));
    VarState addr_var = IndexToVarStateSaturating(2, &pinned);

    LiftoffRegister view_reg = pinned.set(
        __ LoadToRegister(__ cache_state()->stack_state.end()[-4], pinned));
    MaybeEmitNullCheck(decoder, view_reg.gp(), pinned, view.type);
    VarState view_var(kRef, view_reg, 0);

    // TODO(jkummerow): Support Smi offsets when constructing {VarState}s
    // directly; avoid requesting a register.
    LiftoffRegister memory_reg =
        pinned.set(__ GetUnusedRegister(kGpReg, pinned));
    LoadSmi(memory_reg, imm.index);
    VarState memory_var(kSmiKind, memory_reg, 0);

    LiftoffRegister variant_reg =
        pinned.set(__ GetUnusedRegister(kGpReg, pinned));
    LoadSmi(variant_reg, static_cast<int32_t>(variant));
    VarState variant_var(kSmiKind, variant_reg, 0);

    CallBuiltin(
        Builtin::kWasmStringViewWtf8Encode,
        MakeSig::Returns(kI32, kI32)
            .Params(kIntPtrKind, kI32, kI32, kRef, kSmiKind, kSmiKind),
        {addr_var, pos_var, bytes_var, view_var, memory_var, variant_var},
        decoder->position());
    __ DropValues(4);
    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);

    LiftoffRegister next_pos_reg(kReturnRegister0);
    __ PushRegister(kI32, next_pos_reg);
    LiftoffRegister bytes_written_reg(kReturnRegister1);
    __ PushRegister(kI32, bytes_written_reg);
  }

  void StringViewWtf8Slice(FullDecoder* decoder, const Value& view,
                           const Value& start, const Value& end,
                           Value* result) {
    LiftoffRegList pinned;

    VarState& end_var = __ cache_state()->stack_state.end()[-1];
    VarState& start_var = __ cache_state()->stack_state.end()[-2];

    LiftoffRegister view_reg = pinned.set(
        __ LoadToRegister(__ cache_state()->stack_state.end()[-3], pinned));
    MaybeEmitNullCheck(decoder, view_reg.gp(), pinned, view.type);
    FuzzerChargeSteps(decoder, 0, pinned);
    VarState view_var(kRef, view_reg, 0);

    CallBuiltin(Builtin::kWasmStringViewWtf8Slice,
                MakeSig::Returns(kRef).Params(kRef, kI32, kI32),
                {
                    view_var,
                    start_var,
                    end_var,
                },
                decoder->position());
    __ DropValues(3);
    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);

    LiftoffRegister result_reg(kReturnRegister0);
    __ PushRegister(kRef, result_reg);
  }

  void StringAsWtf16(FullDecoder* decoder, const Value& str, Value* result) {
    LiftoffRegList pinned;

    LiftoffRegister str_reg = pinned.set(__ PopToRegister(pinned));
    MaybeEmitNullCheck(decoder, str_reg.gp(), pinned, str.type);
    VarState str_var(kRef, str_reg, 0);

    CallBuiltin(Builtin::kWasmStringAsWtf16,
                MakeSig::Returns(kRef).Params(kRef),
                {
                    str_var,
                },
                decoder->position());
    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);

    LiftoffRegister result_reg(kReturnRegister0);
    __ PushRegister(kRef, result_reg);
  }

  void StringViewWtf16GetCodeUnit(FullDecoder* decoder, const Value& view,
                                  const Value& pos, Value* result) {
    LiftoffRegList pinned;
    LiftoffRegister pos_reg = pinned.set(__ PopToRegister(pinned));
    LiftoffRegister view_reg = pinned.set(__ PopToRegister(pinned));
    MaybeEmitNullCheck(decoder, view_reg.gp(), pinned, view.type);
    VarState view_var(kRef, view_reg, 0);
    VarState pos_var(kI32, pos_reg, 0);

    CallBuiltin(Builtin::kWasmStringViewWtf16GetCodeUnit,
                MakeSig::Returns(kI32).Params(kRef, kI32), {view_var, pos_var},
                decoder->position());
    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);

    LiftoffRegister result_reg(kReturnRegister0);
    __ PushRegister(kI32, result_reg);
  }

  void StringViewWtf16Encode(FullDecoder* decoder,
                             const MemoryIndexImmediate& imm, const Value& view,
                             const Value& offset, const Value& pos,
                             const Value& codeunits, Value* result) {
    FuzzerChargeSteps(decoder, 0);
    LiftoffRegList pinned;

    VarState& codeunits_var = __ cache_state()->stack_state.end()[-1];
    VarState& pos_var = __ cache_state()->stack_state.end()[-2];

    DCHECK(MatchingMemType(imm.memory, 2));
    VarState offset_var = IndexToVarStateSaturating(2, &pinned);

    LiftoffRegister view_reg = pinned.set(
        __ LoadToRegister(__ cache_state()->stack_state.end()[-4], pinned));
    MaybeEmitNullCheck(decoder, view_reg.gp(), pinned, view.type);
    VarState view_var(kRef, view_reg, 0);

    LiftoffRegister memory_reg =
        pinned.set(__ GetUnusedRegister(kGpReg, pinned));
    LoadSmi(memory_reg, imm.index);
    VarState memory_var(kSmiKind, memory_reg, 0);

    CallBuiltin(
        Builtin::kWasmStringViewWtf16Encode,
        MakeSig::Returns(kI32).Params(kIntPtrKind, kI32, kI32, kRef, kSmiKind),
        {offset_var, pos_var, codeunits_var, view_var, memory_var},
        decoder->position());
    __ DropValues(4);
    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);

    LiftoffRegister result_reg(kReturnRegister0);
    __ PushRegister(kI32, result_reg);
  }

  void StringViewWtf16Slice(FullDecoder* decoder, const Value& view,
                            const Value& start, const Value& end,
                            Value* result) {
    LiftoffRegList pinned;
    LiftoffRegister end_reg = pinned.set(__ PopToRegister(pinned));
    LiftoffRegister start_reg = pinned.set(__ PopToRegister(pinned));
    LiftoffRegister view_reg = pinned.set(__ PopToRegister(pinned));
    MaybeEmitNullCheck(decoder, view_reg.gp(), pinned, view.type);
    FuzzerChargeSteps(decoder, end_reg, kI32, pinned);
    VarState view_var(kRef, view_reg, 0);
    VarState start_var(kI32, start_reg, 0);
    VarState end_var(kI32, end_reg, 0);

    CallBuiltin(Builtin::kWasmStringViewWtf16Slice,
                MakeSig::Returns(kRef).Params(kRef, kI32, kI32),
                {
                    view_var,
                    start_var,
                    end_var,
                },
                decoder->position());
    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);

    LiftoffRegister result_reg(kReturnRegister0);
    __ PushRegister(kRef, result_reg);
  }

  void StringAsIter(FullDecoder* decoder, const Value& str, Value* result) {
    LiftoffRegList pinned;

    LiftoffRegister str_reg = pinned.set(__ PopToRegister(pinned));
    MaybeEmitNullCheck(decoder, str_reg.gp(), pinned, str.type);
    VarState str_var(kRef, str_reg, 0);

    CallBuiltin(Builtin::kWasmStringAsIter, MakeSig::Returns(kRef).Params(kRef),
                {
                    str_var,
                },
                decoder->position());
    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);

    LiftoffRegister result_reg(kReturnRegister0);
    __ PushRegister(kRef, result_reg);
  }

  void StringViewIterNext(FullDecoder* decoder, const Value& view,
                          Value* result) {
    LiftoffRegList pinned;

    LiftoffRegister view_reg = pinned.set(__ PopToRegister(pinned));
    MaybeEmitNullCheck(decoder, view_reg.gp(), pinned, view.type);
    VarState view_var(kRef, view_reg, 0);

    CallBuiltin(Builtin::kWasmStringViewIterNext,
                MakeSig::Returns(kI32).Params(kRef),
                {
                    view_var,
                },
                decoder->position());
    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);

    LiftoffRegister result_reg(kReturnRegister0);
    __ PushRegister(kI32, result_reg);
  }

  void StringViewIterAdvance(FullDecoder* decoder, const Value& view,
                             const Value& codepoints, Value* result) {
    LiftoffRegList pinned;

    VarState& codepoints_var = __ cache_state()->stack_state.end()[-1];

    LiftoffRegister view_reg = pinned.set(
        __ LoadToRegister(__ cache_state()->stack_state.end()[-2], pinned));
    MaybeEmitNullCheck(decoder, view_reg.gp(), pinned, view.type);
    VarState view_var(kRef, view_reg, 0);

    CallBuiltin(Builtin::kWasmStringViewIterAdvance,
                MakeSig::Returns(kI32).Params(kRef, kI32),
                {
                    view_var,
                    codepoints_var,
                },
                decoder->position());
    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);

    LiftoffRegister result_reg(kReturnRegister0);
    __ DropValues(2);
    __ PushRegister(kI32, result_reg);
  }

  void StringViewIterRewind(FullDecoder* decoder, const Value& view,
                            const Value& codepoints, Value* result) {
    LiftoffRegList pinned;

    VarState& codepoints_var = __ cache_state()->stack_state.end()[-1];

    LiftoffRegister view_reg = pinned.set(
        __ LoadToRegister(__ cache_state()->stack_state.end()[-2], pinned));
    MaybeEmitNullCheck(decoder, view_reg.gp(), pinned, view.type);
    VarState view_var(kRef, view_reg, 0);

    CallBuiltin(Builtin::kWasmStringViewIterRewind,
                MakeSig::Returns(kI32).Params(kRef, kI32),
                {
                    view_var,
                    codepoints_var,
                },
                decoder->position());
    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);

    LiftoffRegister result_reg(kReturnRegister0);
    __ DropValues(2);
    __ PushRegister(kI32, result_reg);
  }

  void StringViewIterSlice(FullDecoder* decoder, const Value& view,
                           const Value& codepoints, Value* result) {
    LiftoffRegList pinned;

    VarState& codepoints_var = __ cache_state()->stack_state.end()[-1];

    LiftoffRegister view_reg = pinned.set(
        __ LoadToRegister(__ cache_state()->stack_state.end()[-2], pinned));
    MaybeEmitNullCheck(decoder, view_reg.gp(), pinned, view.type);
    FuzzerChargeSteps(decoder, 0, pinned);
    VarState view_var(kRef, view_reg, 0);

    CallBuiltin(Builtin::kWasmStringViewIterSlice,
                MakeSig::Returns(kRef).Params(kRef, kI32),
                {
                    view_var,
                    codepoints_var,
                },
                decoder->position());
    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);

    LiftoffRegister result_reg(kReturnRegister0);
    __ DropValues(2);
    __ PushRegister(kRef, result_reg);
  }

  void StringCompare(FullDecoder* decoder, const Value& lhs, const Value& rhs,
                     Value* result) {
    LiftoffRegList pinned;
    LiftoffRegister rhs_reg = pinned.set(
        __ LoadToRegister(__ cache_state()->stack_state.end()[-1], pinned));
    MaybeEmitNullCheck(decoder, rhs_reg.gp(), pinned, rhs.type);
    FuzzerChargeStringLength(decoder, rhs_reg, pinned);
    VarState rhs_var(kRef, rhs_reg, 0);

    LiftoffRegister lhs_reg = pinned.set(
        __ LoadToRegister(__ cache_state()->stack_state.end()[-2], pinned));
    MaybeEmitNullCheck(decoder, lhs_reg.gp(), pinned, lhs.type);
    FuzzerChargeStringLength(decoder, lhs_reg, pinned);
    VarState lhs_var(kRef, lhs_reg, 0);

    CallBuiltin(Builtin::kWasmStringCompare,
                MakeSig::Returns(kSmiKind).Params(kRef, kRef),
                {lhs_var, rhs_var}, decoder->position());
    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);

    LiftoffRegister result_reg(kReturnRegister0);
    __ DropValues(2);
    __ SmiToInt32(kReturnRegister0);
    __ PushRegister(kI32, result_reg);
  }

  void StringFromCodePoint(FullDecoder* decoder, const Value& code_point,
                           Value* result) {
    VarState& codepoint_var = __ cache_state()->stack_state.end()[-1];
    VarState shared_var(kSmiKind, 0, 0);

    CallBuiltin(Builtin::kWasmStringFromCodePoint,
                MakeSig::Returns(kRef).Params(kI32, kSmiKind),
                {codepoint_var, shared_var}, decoder->position());
    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);

    LiftoffRegister result_reg(kReturnRegister0);
    __ DropValues(1);
    __ PushRegister(kRef, result_reg);
  }

  void StringHash(FullDecoder* decoder, const Value& string, Value* result) {
    LiftoffRegList pinned;
    LiftoffRegister string_reg = pinned.set(
        __ LoadToRegister(__ cache_state()->stack_state.end()[-1], pinned));
    MaybeEmitNullCheck(decoder, string_reg.gp(), pinned, string.type);
    FuzzerChargeStringLength(decoder, string_reg, pinned);
    VarState string_var(kRef, string_reg, 0);

    CallBuiltin(Builtin::kWasmStringHash, MakeSig::Returns(kI32).Params(kRef),
                {string_var}, decoder->position());

    LiftoffRegister result_reg(kReturnRegister0);
    __ DropValues(1);
    __ PushRegister(kI32, result_reg);
  }

  void Forward(FullDecoder* decoder, const Value& from, Value* to) {
    // Nothing to do here.
  }

 private:
  void CallDirect(FullDecoder* decoder, const CallFunctionImmediate& imm,
                  const Value args[], Value returns[],
                  CallJumpMode call_jump_mode) {
    MostlySmallValueKindSig sig(zone_, imm.sig);
    for (ValueKind ret : sig.returns()) {
      if (!CheckSupportedType(decoder, ret, "return")) return;
    }

    if (call_jump_mode == CallJumpMode::kCall) ++num_calls_;
    bool needs_indirect_call = imm.index < env_->module->num_imported_functions;
    auto call_descriptor = compiler::GetWasmCallDescriptor(
        zone_, imm.sig,
        needs_indirect_call ? compiler::kWasmIndirectFunction
                            : compiler::kWasmFunction);
    call_descriptor = GetLoweredCallDescriptor(zone_, call_descriptor);

    int vector_slot = NextFeedbackVectorSlot(decoder);

    if (v8_flags.wasm_inlining) {
      encountered_call_instructions_.push_back(imm.index);
    }

    if (needs_indirect_call) {
      // A direct call to an imported function.
      LiftoffRegList pinned;
      Register implicit_arg =
          pinned.set(__ GetUnusedRegister(kGpReg, pinned)).gp();
      Register target = pinned.set(__ GetUnusedRegister(kGpReg, pinned)).gp();

      {
        SCOPED_CODE_COMMENT("Load ref and target for imported function");
        Register dispatch_table = target;
        LOAD_PROTECTED_PTR_INSTANCE_FIELD(dispatch_table,
                                          DispatchTableForImports, pinned);
        __ LoadProtectedPointer(
            implicit_arg, dispatch_table,
            WasmDispatchTableForImports::OffsetOf(imm.index) +
                WasmDispatchTableForImports::kImplicitArgBias);

        __ LoadCodePointer(target, dispatch_table,
                           WasmDispatchTableForImports::OffsetOf(imm.index) +
                               WasmDispatchTableForImports::kTargetBias);
      }

      __ PrepareCall(&sig, call_descriptor, &target, implicit_arg);
      if (call_jump_mode == CallJumpMode::kTailCall) {
        __ PrepareTailCall(
            static_cast<int>(call_descriptor->ParameterSlotCount()),
            static_cast<int>(
                call_descriptor->GetStackParameterDelta(descriptor_)));
        __ TailCallIndirect(call_descriptor, target);
      } else {
        __ CallIndirect(call_descriptor, target);
        int pc_offset = __ pc_offset_for_safepoint();
        FinishCall(decoder, &sig, call_descriptor, pc_offset);
      }
    } else {
      // Update call counts for inlining.
      if (v8_flags.wasm_inlining) {
        LiftoffRegister vector = __ GetUnusedRegister(kGpReg, {});
        __ Fill(vector, WasmLiftoffFrameConstants::kFeedbackVectorOffset,
                kIntPtrKind);
        __ IncrementSmi(vector, FixedArray::OffsetOfElementAt(vector_slot) -
                                    kHeapObjectTag);
        // Warning: {vector} may be clobbered by {IncrementSmi}!
      }
      // A direct call within this module just gets the current instance.
      __ PrepareCall(&sig, call_descriptor);
      // Just encode the function index. This will be patched at instantiation.
      Address addr = static_cast<Address>(imm.index);
      if (call_jump_mode == CallJumpMode::kTailCall) {
        DCHECK(descriptor_->CanTailCall(call_descriptor));
        __ PrepareTailCall(
            static_cast<int>(call_descriptor->ParameterSlotCount()),
            static_cast<int>(
                call_descriptor->GetStackParameterDelta(descriptor_)));
        __ TailCallNativeWasmCode(addr);
      } else {
        __ CallNativeWasmCode(addr);
        int pc_offset = __ pc_offset_for_safepoint();
        FinishCall(decoder, &sig, call_descriptor, pc_offset);
      }
    }
  }

  void CallIndirectImpl(FullDecoder* decoder, const CallIndirectImmediate& imm,
                        CallJumpMode call_jump_mode) {
    MostlySmallValueKindSig sig(zone_, imm.sig);
    for (ValueKind ret : sig.returns()) {
      if (!CheckSupportedType(decoder, ret, "return")) return;
    }
    if (call_jump_mode == CallJumpMode::kCall) ++num_calls_;
    const WasmTable* table = imm.table_imm.table;

    if (deopt_info_bytecode_offset_ == decoder->pc_offset() &&
        deopt_location_kind_ == LocationKindForDeopt::kEagerDeopt) {
      CHECK(v8_flags.wasm_deopt);
      EmitDeoptPoint(decoder);
    }

    LiftoffRegList pinned;
    VarState index_slot = IndexToVarStateSaturating(0, &pinned);

    const bool is_static_index = index_slot.is_const();
    Register index_reg =
        is_static_index
            ? no_reg
            : pinned.set(__ LoadToRegister(index_slot, pinned).gp());

    static_assert(kV8MaxWasmTableSize <= kMaxUInt32);
    const uint32_t max_table_size = static_cast<uint32_t>(
        table->has_maximum_size
            ? std::min<uint64_t>(table->maximum_size, wasm::max_table_size())
            : wasm::max_table_size());
    const bool statically_oob =
        is_static_index &&
        static_cast<uint32_t>(index_slot.i32_const()) >= max_table_size;

    TempRegisterScope temps;
    pinned |= temps.AddTempRegisters(3, kGpReg, &asm_, pinned);

    ScopedTempRegister dispatch_table{temps, kGpReg};
    if (imm.table_imm.index == 0) {
      // Load the dispatch table directly.
      LOAD_PROTECTED_PTR_INSTANCE_FIELD(dispatch_table.gp_reg(), DispatchTable0,
                                        pinned);
    } else {
      // Load the dispatch table from the ProtectedFixedArray of all dispatch
      // tables.
      Register dispatch_tables = dispatch_table.gp_reg();
      LOAD_PROTECTED_PTR_INSTANCE_FIELD(dispatch_tables, DispatchTables,
                                        pinned);
      __ LoadProtectedPointer(
          dispatch_table.gp_reg(), dispatch_tables,
          ProtectedFixedArray::OffsetOfElementAt(imm.table_imm.index));
    }

    {
      SCOPED_CODE_COMMENT("Check index is in-bounds");
      // Bounds check against the table size: Compare against the dispatch table
      // size, or a constant if the size is statically known.
      const bool needs_dynamic_size =
          !table->has_maximum_size ||
          table->maximum_size != table->initial_size;

      ScopedTempRegister table_size{temps, kGpReg};
      OolTrapLabel out_of_bounds =
          AddOutOfLineTrap(decoder, Builtin::kThrowWasmTrapTableOutOfBounds);

      if (statically_oob) {
        __ emit_jump(out_of_bounds.label());
        // This case is unlikely to happen in production. Thus we just continue
        // generating code afterwards, to make sure that the stack is in a
        // consistent state for following instructions.
      } else if (needs_dynamic_size) {
        __ Load(table_size.reg(), dispatch_table.gp_reg(), no_reg,
                WasmDispatchTable::kLengthOffset - kHeapObjectTag,
                LoadType::kI32Load);

        if (is_static_index) {
          __ emit_i32_cond_jumpi(kUnsignedLessThanEqual, out_of_bounds.label(),
                                 table_size.gp_reg(), index_slot.i32_const(),
                                 out_of_bounds.frozen());
        } else {
          ValueKind comparison_type = kI32;
          if (Is64() && table->is_table64()) {
            // {index_reg} is a uintptr, so do a ptrsize comparison.
            __ emit_u32_to_uintptr(table_size.gp_reg(), table_size.gp_reg());
            comparison_type = kIntPtrKind;
          }
          __ emit_cond_jump(kUnsignedLessThanEqual, out_of_bounds.label(),
                            comparison_type, table_size.gp_reg(), index_reg,
                            out_of_bounds.frozen());
        }
      } else {
        DCHECK_EQ(max_table_size, table->initial_size);
        if (is_static_index) {
          DCHECK_LT(index_slot.i32_const(), max_table_size);
        } else if (Is64() && table->is_table64()) {
          // On 32-bit, this is the same as below, so include the `Is64()` test
          // to statically tell the compiler to skip this branch.
          // Note: {max_table_size} will be sign-extended, which is fine because
          // the MSB is known to be 0 (asserted by the static_assert below).
          static_assert(kV8MaxWasmTableSize <= kMaxInt);
          __ emit_ptrsize_cond_jumpi(kUnsignedGreaterThanEqual,
                                     out_of_bounds.label(), index_reg,
                                     max_table_size, out_of_bounds.frozen());
        } else {
          __ emit_i32_cond_jumpi(kUnsignedGreaterThanEqual,
                                 out_of_bounds.label(), index_reg,
                                 max_table_size, out_of_bounds.frozen());
        }
      }
    }

    // If the function index is dynamic, compute a pointer to the dispatch table
    // entry. Otherwise remember the static offset from the dispatch table to
    // add it to later loads from that table.
    ScopedTempRegister dispatch_table_base{std::move(dispatch_table)};
    int dispatch_table_offset = 0;
    if (is_static_index) {
      // Avoid potential integer overflow here by excluding too large
      // (statically OOB) indexes. This code is not reached for statically OOB
      // indexes anyway.
      dispatch_table_offset =
          statically_oob ? kHeapObjectTag
                         : WasmDispatchTable::OffsetOf(index_slot.i32_const());
    } else {
      // TODO(clemensb): Produce better code for this (via more specialized
      // platform-specific methods?).

      Register entry_offset = index_reg;
      // After this computation we don't need the index register any more. If
      // there is no other user we can overwrite it.
      bool index_reg_still_used =
          __ cache_state()->get_use_count(LiftoffRegister{index_reg}) > 1;
      if (index_reg_still_used) entry_offset = temps.Acquire(kGpReg).gp();

      __ emit_u32_to_uintptr(entry_offset, index_reg);
      index_reg = no_reg;
      __ emit_ptrsize_muli(entry_offset, entry_offset,
                           WasmDispatchTable::kEntrySize);
      __ emit_ptrsize_add(dispatch_table_base.gp_reg(),
                          dispatch_table_base.gp_reg(), entry_offset);
      if (index_reg_still_used) temps.Return(std::move(entry_offset));
      dispatch_table_offset = WasmDispatchTable::kEntriesOffset;
    }

    bool needs_type_check = !EquivalentTypes(
        table->type.AsNonNull(), ValueType::Ref(imm.sig_imm.heap_type()),
        decoder->module_);
    bool needs_null_check = table->type.is_nullable();

    // We do both the type check and the null check by checking the signature,
    // so this shares most code. For the null check we then only check if the
    // stored signature is != -1.
    if (needs_type_check || needs_null_check) {
      SCOPED_CODE_COMMENT(needs_type_check ? "Check signature"
                                           : "Check for null entry");
      ScopedTempRegister real_sig_id{temps, kGpReg};

      // Load the signature from the dispatch table.
      __ Load(
          real_sig_id.reg(), dispatch_table_base.gp_reg(), no_reg,
          dispatch_table_offset + WasmDispatchTable::kSigBias - kHeapObjectTag,
          LoadType::kI32Load);

      // Compare against expected signature.
      // Since Liftoff code is never serialized (hence not reused across
      // isolates / processes) the canonical signature ID is a static integer.
      CanonicalTypeIndex canonical_sig_id =
          decoder->module_->canonical_sig_id(imm.sig_imm.index);
      OolTrapLabel null_func =
          AddOutOfLineTrap(decoder, Builtin::kThrowWasmTrapNullFunc);
      OolTrapLabel sig_mismatch =
          AddOutOfLineTrap(decoder, Builtin::kThrowWasmTrapFuncSigMismatch);

      if (!needs_type_check) {
        DCHECK(needs_null_check);
        // Only check for -1 (nulled table entry).
        __ emit_i32_cond_jumpi(kEqual, null_func.label(), real_sig_id.gp_reg(),
                               -1, null_func.frozen());
      } else if (!decoder->module_->type(imm.sig_imm.index).is_final) {
        Label success_label;
        if (needs_null_check) {
          __ emit_i32_cond_jumpi(kEqual, null_func.label(),
                                 real_sig_id.gp_reg(), -1, null_func.frozen());
        }
        __ emit_i32_cond_jumpi(kEqual, &success_label, real_sig_id.gp_reg(),
                               canonical_sig_id.index, sig_mismatch.frozen());
        ScopedTempRegister real_rtt{temps, kGpReg};
        __ LoadFullPointer(
            real_rtt.gp_reg(), kRootRegister,
            IsolateData::root_slot_offset(RootIndex::kWasmCanonicalRtts));
        __ LoadTaggedPointer(
            real_rtt.gp_reg(), real_rtt.gp_reg(), real_sig_id.gp_reg(),
            OFFSET_OF_DATA_START(WeakFixedArray) - kHeapObjectTag, nullptr,
            true);
        // real_sig_id is not used any more.
        real_sig_id.Reset();
        // Remove the weak reference tag.
        if constexpr (kSystemPointerSize == 4) {
          __ emit_i32_andi(real_rtt.gp_reg(), real_rtt.gp_reg(),
                           static_cast<int32_t>(~kWeakHeapObjectMask));
        } else {
          __ emit_i64_andi(real_rtt.reg(), real_rtt.reg(),
                           static_cast<int32_t>(~kWeakHeapObjectMask));
        }
        // Constant-time subtyping check: load exactly one candidate RTT from
        // the supertypes list.
        // Step 1: load the WasmTypeInfo.
        constexpr int kTypeInfoOffset =
            offsetof(Map, constructor_or_back_pointer_or_native_context_) -
            kHeapObjectTag;
        ScopedTempRegister type_info{std::move(real_rtt)};
        __ LoadTaggedPointer(type_info.gp_reg(), type_info.gp_reg(), no_reg,
                             kTypeInfoOffset);
        // Step 2: check the list's length if needed.
        uint32_t rtt_depth =
            GetSubtypingDepth(decoder->module_, imm.sig_imm.index);
        if (rtt_depth >= kMinimumSupertypeArraySize) {
          ScopedTempRegister list_length{temps, kGpReg};
          int offset =
              offsetof(WasmTypeInfo, supertypes_length_) - kHeapObjectTag;
          __ LoadSmiAsInt32(list_length.reg(), type_info.gp_reg(), offset);
          __ emit_i32_cond_jumpi(kUnsignedLessThanEqual, sig_mismatch.label(),
                                 list_length.gp_reg(), rtt_depth,
                                 sig_mismatch.frozen());
        }
        // Step 3: load the candidate list slot, and compare it.
        ScopedTempRegister maybe_match{std::move(type_info)};
        __ LoadTaggedPointer(maybe_match.gp_reg(), maybe_match.gp_reg(), no_reg,
                             WasmTypeInfo::kSupertypesOffset +
                                 rtt_depth * kTaggedSize - kHeapObjectTag);
        ScopedTempRegister formal_rtt{temps, kGpReg};
        // Instead of {pinned}, we use {kGpCacheRegList} as the list of pinned
        // registers, to prevent any attempt to cache the instance, which would
        // be incompatible with the {FREEZE_STATE} that is in effect here.
        LOAD_TAGGED_PTR_INSTANCE_FIELD(formal_rtt.gp_reg(), ManagedObjectMaps,
                                       kGpCacheRegList);
        __ LoadTaggedPointer(
            formal_rtt.gp_reg(), formal_rtt.gp_reg(), no_reg,
            FixedArray::OffsetOfElementAt(imm.sig_imm.index.index) -
                kHeapObjectTag);
        __ emit_cond_jump(kNotEqual, sig_mismatch.label(), kRef,
                          formal_rtt.gp_reg(), maybe_match.gp_reg(),
                          sig_mismatch.frozen());

        __ bind(&success_label);
      } else {
        if (needs_null_check) {
          __ emit_i32_cond_jumpi(kEqual, null_func.label(),
                                 real_sig_id.gp_reg(), -1, null_func.frozen());
        }
        __ emit_i32_cond_jumpi(kNotEqual, sig_mismatch.label(),
                               real_sig_id.gp_reg(), canonical_sig_id.index,
                               sig_mismatch.frozen());
      }
    }
    __ DropValues(1);

    {
      SCOPED_CODE_COMMENT("Execute indirect call");

      // The first parameter will be either a WasmTrustedInstanceData or a
      // WasmImportData.
      Register implicit_arg = temps.Acquire(kGpReg).gp();
      Register target = temps.Acquire(kGpReg).gp();

      {
        SCOPED_CODE_COMMENT("Load implicit arg and target from dispatch table");
        __ LoadProtectedPointer(
            implicit_arg, dispatch_table_base.gp_reg(),
            dispatch_table_offset + WasmDispatchTable::kImplicitArgBias);
        __ LoadCodePointer(
            target, dispatch_table_base.gp_reg(),
            dispatch_table_offset + WasmDispatchTable::kTargetBias);
      }

      if (v8_flags.wasm_inlining_call_indirect) {
        SCOPED_CODE_COMMENT("Feedback collection for speculative inlining");

        ScopedTempRegister vector{std::move(dispatch_table_base)};
        __ Fill(vector.reg(), WasmLiftoffFrameConstants::kFeedbackVectorOffset,
                kRef);
        VarState vector_var{kRef, vector.reg(), 0};

        int vector_slot = NextFeedbackVectorSlot(decoder);

        encountered_call_instructions_.push_back(
            FunctionTypeFeedback::kCallIndirect);
        VarState index_var(kI32, vector_slot, 0);

        // Thread the target and ref through the builtin call (i.e., pass them
        // as parameters and return them unchanged) as `CallBuiltin` otherwise
        // clobbers them. (The spilling code in `SpillAllRegisters` is only
        // aware of registers used on Liftoff's abstract value stack, not the
        // ones manually allocated above.)
        // TODO(335082212): We could avoid this and reduce the code size for
        // each call_indirect by moving the target and ref lookup into the
        // builtin as well.
        // However, then we would either (a) need to replicate the optimizations
        // above for static indices etc., which increases code duplication and
        // maintenance cost, or (b) regress performance even more than the
        // builtin call itself already does.
        // All in all, let's keep it simple at first, i.e., share the maximum
        // amount of code when inlining is enabled vs. not.
        VarState target_var(kI32, LiftoffRegister(target), 0);
        VarState implicit_arg_var(kRef, LiftoffRegister(implicit_arg), 0);

        // CallIndirectIC(vector: FixedArray, vectorIndex: int32,
        //                target: WasmCodePointer (== uint32),
        //                implicitArg: WasmTrustedInstanceData|WasmImportData)
        //               -> <target, implicit_arg>
        CallBuiltin(Builtin::kCallIndirectIC,
                    MakeSig::Returns(kIntPtrKind, kIntPtrKind)
                        .Params(kRef, kI32, kI32, kRef),
                    {vector_var, index_var, target_var, implicit_arg_var},
                    decoder->position());
        target = kReturnRegister0;
        implicit_arg = kReturnRegister1;
      }

      auto call_descriptor = compiler::GetWasmCallDescriptor(
          zone_, imm.sig, compiler::WasmCallKind::kWasmIndirectFunction);
      call_descriptor = GetLoweredCallDescriptor(zone_, call_descriptor);

      __ PrepareCall(&sig, call_descriptor, &target, implicit_arg);
      if (call_jump_mode == CallJumpMode::kTailCall) {
        __ PrepareTailCall(
            static_cast<int>(call_descriptor->ParameterSlotCount()),
            static_cast<int>(
                call_descriptor->GetStackParameterDelta(descriptor_)));
        __ TailCallIndirect(call_descriptor, target);
      } else {
        __ CallIndirect(call_descriptor, target);
        int pc_offset = __ pc_offset_for_safepoint();
        FinishCall(decoder, &sig, call_descriptor, pc_offset);
      }
    }
  }

  void StoreFrameDescriptionForDeopt(
      FullDecoder* decoder, uint32_t adapt_shadow_stack_pc_offset = 0) {
    DCHECK(v8_flags.wasm_deopt);
    DCHECK(!frame_description_);

    frame_description_ = std::make_unique<LiftoffFrameDescriptionForDeopt>(
        LiftoffFrameDescriptionForDeopt{
            decoder->pc_offset(), static_cast<uint32_t>(__ pc_offset()),
#ifdef V8_ENABLE_CET_SHADOW_STACK
            adapt_shadow_stack_pc_offset,
#endif  // V8_ENABLE_CET_SHADOW_STACK
            std::vector<LiftoffVarState>(__ cache_state()->stack_state.begin(),
                                         __ cache_state()->stack_state.end()),
            __ cache_state()->cached_instance_data});
  }

  void EmitDeoptPoint(FullDecoder* decoder) {
#if defined(DEBUG) and !defined(V8_TARGET_ARCH_ARM)
    // Liftoff may only use "allocatable registers" as defined by the
    // RegisterConfiguration. (The deoptimizer will not handle non-allocatable
    // registers).
    // Note that this DCHECK is skipped for arm 32 bit as its deoptimizer
    // decides to handle all available double / simd registers.
    const RegisterConfiguration* config = RegisterConfiguration::Default();
    if constexpr (kHasIndependentSimd128Regs) {
      DCHECK_LE(kLiftoffAssemblerSimd128CacheRegs.Count(),
                config->num_allocatable_simd128_registers());
      for (Simd128Register reg : kLiftoffAssemblerSimd128CacheRegs) {
        const int* end = config->allocatable_simd128_codes() +
                         config->num_allocatable_simd128_registers();
        DCHECK(std::find(config->allocatable_simd128_codes(), end,
                         reg.code()) != end);
      }
    }
    DCHECK_LE(kLiftoffAssemblerFpCacheRegs.Count(),
              config->num_allocatable_double_registers());
    for (DoubleRegister reg : kLiftoffAssemblerFpCacheRegs) {
      const int* end = config->allocatable_double_codes() +
                       config->num_allocatable_double_registers();
      DCHECK(std::find(config->allocatable_double_codes(), end, reg.code()) !=
             end);
    }
#endif

    DCHECK_NULL(debug_sidetable_builder_);
    // Capture the var_state and cached_instance_data at the call site;
    // pc_offset (and CET adapt_shadow_stack_pc_offset) are filled when the
    // out-of-line stub is emitted in GenerateOutOfLineCode.
    StoreFrameDescriptionForDeopt(decoder);

    OutOfLineSafepointInfo* safepoint_info =
        zone_->New<OutOfLineSafepointInfo>(zone_);
    __ cache_state()->GetTaggedSlotsForOOLCode(
        &safepoint_info->slots, &safepoint_info->spills,
        LiftoffAssembler::CacheState::SpillLocation::kTopOfStack);

    LiftoffRegList regs_to_save = __ cache_state()->used_registers;
    // The cached instance data and memory start will be reloaded separately.
    if (__ cache_state()->cached_instance_data != no_reg) {
      DCHECK(regs_to_save.has(__ cache_state()->cached_instance_data));
      regs_to_save.clear(__ cache_state()->cached_instance_data);
    }
    if (__ cache_state()->cached_mem_start != no_reg) {
      DCHECK(regs_to_save.has(__ cache_state()->cached_mem_start));
      regs_to_save.clear(__ cache_state()->cached_mem_start);
    }

    // Emit the deopt point out-of-line so calling WasmLiftoffDeoptFinish pushes
    // live registers onto the stack instead of spilling them into the Liftoff
    // frame and inflating its frame size relative to the normal compilation
    // (which Turboshaft uses to compute its entry stack check offset).
    OutOfLineCode* ool = OutOfLineCode::DeoptPoint(
        zone_, &out_of_line_code_, regs_to_save,
        __ cache_state()->cached_instance_data,
        __ cache_state()->cached_mem_start, __ cache_state()->cached_mem_index,
        safepoint_info);
    __ bind(&ool->continuation);
  }

  void CallRefImpl(FullDecoder* decoder, ValueType func_ref_type,
                   const FunctionSig* type_sig, CallJumpMode call_jump_mode) {
    MostlySmallValueKindSig sig(zone_, type_sig);
    for (ValueKind ret : sig.returns()) {
      if (!CheckSupportedType(decoder, ret, "return")) return;
    }
    if (call_jump_mode == CallJumpMode::kCall) ++num_calls_;
    compiler::CallDescriptor* call_descriptor = compiler::GetWasmCallDescriptor(
        zone_, type_sig, compiler::WasmCallKind::kWasmIndirectFunction);
    call_descriptor = GetLoweredCallDescriptor(zone_, call_descriptor);

    Register target_reg = no_reg;
    Register implicit_arg_reg = no_reg;

    if (v8_flags.wasm_inlining) {
      if (deopt_info_bytecode_offset_ == decoder->pc_offset() &&
          deopt_location_kind_ == LocationKindForDeopt::kEagerDeopt) {
        CHECK(v8_flags.wasm_deopt);
        EmitDeoptPoint(decoder);
      }
      LiftoffRegList pinned;
      LiftoffRegister func_ref = pinned.set(__ PopToRegister(pinned));
      LiftoffRegister vector = pinned.set(__ GetUnusedRegister(kGpReg, pinned));
      MaybeEmitNullCheck(decoder, func_ref.gp(), pinned, func_ref_type);
      VarState func_ref_var(kRef, func_ref, 0);

      __ Fill(vector, WasmLiftoffFrameConstants::kFeedbackVectorOffset, kRef);
      VarState vector_var{kRef, vector, 0};

      int vector_slot = NextFeedbackVectorSlot(decoder);
      encountered_call_instructions_.push_back(FunctionTypeFeedback::kCallRef);
      VarState index_var(kI32, vector_slot, 0);

      // CallRefIC(vector: FixedArray, vectorIndex: int32,
      //           funcref: WasmFuncRef) -> <target, implicit_arg>
      CallBuiltin(
          Builtin::kCallRefIC,
          MakeSig::Returns(kIntPtrKind, kIntPtrKind).Params(kRef, kI32, kRef),
          {vector_var, index_var, func_ref_var}, decoder->position());
      target_reg = LiftoffRegister(kReturnRegister0).gp();
      implicit_arg_reg = kReturnRegister1;
    } else {  // v8_flags.wasm_inlining
      // Non-feedback-collecting version.
      // Executing a write barrier needs temp registers; doing this on a
      // conditional branch confuses the LiftoffAssembler's register management.
      // Spill everything up front to work around that.
      __ SpillAllRegisters();

      LiftoffRegList pinned;
      Register func_ref = pinned.set(__ PopToModifiableRegister(pinned)).gp();
      MaybeEmitNullCheck(decoder, func_ref, pinned, func_ref_type);
      implicit_arg_reg = pinned.set(__ GetUnusedRegister(kGpReg, pinned)).gp();
      target_reg = pinned.set(__ GetUnusedRegister(kGpReg, pinned)).gp();

      // Load the WasmInternalFunction from the WasmFuncRef.
      Register internal_function = func_ref;
      __ LoadTrustedPointer(
          internal_function, func_ref,
          offsetof(WasmFuncRef, trusted_internal_) - kHeapObjectTag,
          kWasmInternalFunctionTrustedPointerTag);

      // Load the implicit argument (WasmTrustedInstanceData or WasmImportData)
      // and target.
      __ LoadProtectedPointer(
          implicit_arg_reg, internal_function,
          offsetof(WasmInternalFunction, protected_implicit_arg_));

      __ LoadCodePointer(target_reg, internal_function,
                         offsetof(WasmInternalFunction, call_target_));

      // Now the call target is in {target_reg} and the first parameter
      // (WasmTrustedInstanceData or WasmImportData) is in
      // {implicit_arg_reg}.
    }  // v8_flags.wasm_inlining

    __ PrepareCall(&sig, call_descriptor, &target_reg, implicit_arg_reg);
    if (call_jump_mode == CallJumpMode::kTailCall) {
      __ PrepareTailCall(
          static_cast<int>(call_descriptor->ParameterSlotCount()),
          static_cast<int>(
              call_descriptor->GetStackParameterDelta(descriptor_)));
      __ TailCallIndirect(call_descriptor, target_reg);
    } else {
      __ CallIndirect(call_descriptor, target_reg);
      int pc_offset = __ pc_offset_for_safepoint();
      FinishCall(decoder, &sig, call_descriptor, pc_offset);
    }
  }

  void LoadNullValue(Register null, ValueType type) {
    __ LoadFullPointer(
        null, kRootRegister,
        type.use_wasm_null()
            ? IsolateData::root_slot_offset(RootIndex::kWasmNull)
            : IsolateData::root_slot_offset(RootIndex::kNullValue));
  }

  // Stores the null value representation in the passed register.
  // If pointer compression is active, only the compressed tagged pointer
  // will be stored. Any operations with this register therefore must
  // not compare this against 64 bits using quadword instructions.
  void LoadNullValueForCompare(Register null, LiftoffRegList pinned,
                               ValueType type) {
#if V8_STATIC_ROOTS_BOOL
    uint32_t value = type.use_wasm_null() ? StaticReadOnlyRoot::kWasmNull
                                          : StaticReadOnlyRoot::kNullValue;
    __ LoadConstant(LiftoffRegister(null),
                    WasmValue(static_cast<uint32_t>(value)));
#else
    LoadNullValue(null, type);
#endif
  }

  void LoadExceptionSymbol(Register dst, LiftoffRegList pinned,
                           RootIndex root_index) {
    __ LoadFullPointer(dst, kRootRegister,
                       IsolateData::root_slot_offset(root_index));
  }

  void MaybeEmitNullCheck(FullDecoder* decoder, Register object,
                          LiftoffRegList pinned, ValueType type) {
    if (v8_flags.wasm_skip_null_checks || !type.is_nullable()) {
      return;
    }
    SCOPED_CODE_COMMENT("null check");
    LiftoffRegister null = __ GetUnusedRegister(kGpReg, pinned);
    LoadNullValueForCompare(null.gp(), pinned, type);
    OolTrapLabel trap =
        AddOutOfLineTrap(decoder, Builtin::kThrowWasmTrapNullDereference);
    __ emit_cond_jump(kEqual, trap.label(), kRefNull, object, null.gp(),
                      trap.frozen());
  }

  void BoundsCheckArray(FullDecoder* decoder, bool implicit_null_check,
                        LiftoffRegister array, LiftoffRegister index,
                        LiftoffRegList pinned) {
    if (V8_UNLIKELY(v8_flags.wasm_skip_bounds_checks)) return;
    SCOPED_CODE_COMMENT("array bounds check");
    LiftoffRegister length = __ GetUnusedRegister(kGpReg, pinned);
    constexpr int kLengthOffset = offsetof(WasmArray, length_) - kHeapObjectTag;
    uint32_t trapping_instruction_pc = 0;
    __ Load(length, array.gp(), no_reg, kLengthOffset, LoadType::kI32Load,
            implicit_null_check ? &trapping_instruction_pc : nullptr);
    if (implicit_null_check) {
      RegisterTrappingInstruction(decoder, trapping_instruction_pc);
    }
    OolTrapLabel trap =
        AddOutOfLineTrap(decoder, Builtin::kThrowWasmTrapArrayOutOfBounds);
    __ emit_cond_jump(kUnsignedGreaterThanEqual, trap.label(), kI32, index.gp(),
                      length.gp(), trap.frozen());
  }

  int StructFieldOffset(const StructType* struct_type, int field_index) {
    return WasmStruct::FieldOffset(struct_type, field_index) - kHeapObjectTag;
  }

  std::pair<bool, bool> null_checks_for_struct_op(ValueType struct_type,
                                                  int field_index) {
    bool explicit_null_check =
        struct_type.is_nullable() &&
        (null_check_strategy_ == compiler::NullCheckStrategy::kExplicit ||
         field_index > wasm::kMaxStructFieldIndexForImplicitNullCheck);
    bool implicit_null_check =
        struct_type.is_nullable() && !explicit_null_check;
    return {explicit_null_check, implicit_null_check};
  }

  void LoadObjectField(FullDecoder* decoder, LiftoffRegister dst, Register src,
                       Register offset_reg, int offset, ValueKind kind,
                       bool is_signed, bool trapping) {
    uint32_t trapping_load_pc = 0;
    if (is_reference(kind)) {
      __ LoadTaggedPointer(dst.gp(), src, offset_reg, offset,
                           trapping ? &trapping_load_pc : nullptr);
    } else {
      // Primitive kind.
      LoadType load_type = LoadType::ForValueKind(kind, is_signed);
      __ Load(dst, src, offset_reg, offset, load_type,
              trapping ? &trapping_load_pc : nullptr);
    }
    if (trapping) RegisterTrappingInstruction(decoder, trapping_load_pc);
  }

  void LoadAtomicObjectField(FullDecoder* decoder, LiftoffRegister dst,
                             Register src, Register offset_reg, int offset,
                             ValueKind kind, bool is_signed, bool trapping,
                             AtomicMemoryOrder memory_order,
                             LiftoffRegList pinned) {
    uint32_t trapping_load_pc = 0;
    if (is_reference(kind)) {
      __ AtomicLoadTaggedPointer(dst.gp(), src, offset_reg, offset,
                                 memory_order,
                                 trapping ? &trapping_load_pc : nullptr);
    } else {
      // Primitive kind.
      LoadType load_type = LoadType::ForValueKind(kind, is_signed);
      // TODO(mliedtke): Can we emit something better if the memory order is
      // acqrel?
      __ AtomicLoad(dst, src, offset_reg, offset, load_type, &trapping_load_pc,
                    memory_order, pinned, false, LiftoffAssembler::kNative);
    }
    if (trapping) RegisterTrappingInstruction(decoder, trapping_load_pc);
  }

  void StoreObjectField(
      FullDecoder* decoder, Register obj, Register offset_reg, int offset,
      LiftoffRegister value, bool trapping, LiftoffRegList pinned,
      ValueKind kind,
      compiler::WriteBarrierKind write_barrier = compiler::kFullWriteBarrier) {
    uint32_t trapping_load_pc = 0;
    if (is_reference(kind)) {
      __ StoreTaggedPointer(obj, offset_reg, offset, value.gp(), pinned,
                            trapping ? &trapping_load_pc : nullptr,
                            write_barrier);
    } else {
      // Primitive kind.
      StoreType store_type = StoreType::ForValueKind(kind);
      __ Store(obj, offset_reg, offset, value, store_type, pinned,
               trapping ? &trapping_load_pc : nullptr);
    }
    if (trapping) RegisterTrappingInstruction(decoder, trapping_load_pc);
  }

  void StoreAtomicObjectField(FullDecoder* decoder, Register obj,
                              Register offset_reg, int offset,
                              LiftoffRegister value, bool trapping,
                              LiftoffRegList pinned, ValueKind kind,
                              AtomicMemoryOrder memory_order) {
    uint32_t trapping_load_pc = 0;
    if (is_reference(kind)) {
      __ AtomicStoreTaggedPointer(obj, offset_reg, offset, value.gp(), pinned,
                                  memory_order, &trapping_load_pc);
    } else {
      // Primitive kind.
      StoreType store_type = StoreType::ForValueKind(kind);
      __ AtomicStore(obj, offset_reg, offset, value, store_type,
                     &trapping_load_pc, memory_order, pinned, false,
                     LiftoffAssembler::kNative);
    }
    if (trapping) RegisterTrappingInstruction(decoder, trapping_load_pc);
  }

  void SetDefaultValue(LiftoffRegister reg, ValueType type) {
    DCHECK(type.is_defaultable());
    switch (type.kind()) {
      case kI8:
      case kI16:
      case kI32:
        return __ LoadConstant(reg, WasmValue(int32_t{0}));
      case kI64:
        return __ LoadConstant(reg, WasmValue(int64_t{0}));
      case kF16:
      case kF32:
        return __ LoadConstant(reg, WasmValue(float{0.0}));
      case kF64:
        return __ LoadConstant(reg, WasmValue(double{0.0}));
      case kS128:
        DCHECK(CpuFeatures::SupportsSimd128());
        return __ emit_s128_xor(reg, reg, reg);
      case kRefNull:
        return LoadNullValue(reg.gp(), type);
      case kVoid:
      case kTop:
      case kBottom:
      case kRef:
        UNREACHABLE();
    }
  }

  void MaybeOSR() {
#if V8_TARGET_ARCH_X64
    if (V8_UNLIKELY(for_debugging_)) {
      __ MaybeOSR();
    }
#endif
  }

  void FinishCall(FullDecoder* decoder, ValueKindSig* sig,
                  compiler::CallDescriptor* call_descriptor,
                  int pc_offset_after_call) {
    RecordCallSourcePosition(decoder->position(), IsStatement::kYes,
                             pc_offset_after_call);
    DefineSafepoint(pc_offset_after_call);
    RegisterDebugSideTableEntry(decoder, DebugSideTableBuilder::kDidSpill);

    if (deopt_info_bytecode_offset_ == decoder->pc_offset() &&
        deopt_location_kind_ == LocationKindForDeopt::kInlinedCall) {
      CHECK(v8_flags.wasm_deopt);
      uint32_t adapt_shadow_stack_pc_offset = 0;
#ifdef V8_ENABLE_CET_SHADOW_STACK
      if (v8_flags.cet_compatible) {
        SCOPED_CODE_COMMENT("deopt entry for kAdaptShadowStackForDeopt");
        // AdaptShadowStackForDeopt is be called to build shadow stack after
        // deoptimization. Deoptimizer will directly jump to
        // `call AdaptShadowStackForDeopt`. But, in any other case, it should be
        // ignored.
        Label deopt_point;
        __ emit_jump(&deopt_point);
        adapt_shadow_stack_pc_offset = __ pc_offset();
        __ CallBuiltin(Builtin::kAdaptShadowStackForDeopt);
        __ bind(&deopt_point);
      }
#endif  // V8_ENABLE_CET_SHADOW_STACK
      StoreFrameDescriptionForDeopt(decoder, adapt_shadow_stack_pc_offset);
    }

    MaybeOSR();
    EmitLandingPad(decoder, pc_offset_after_call);
    __ FinishCall(sig, call_descriptor);
  }

  void ArrayFillImpl(FullDecoder* decoder, LiftoffRegList pinned,
                     LiftoffRegister obj, LiftoffRegister index,
                     LiftoffRegister value, LiftoffRegister length,
                     ValueKind elem_kind, SharedFlag is_shared,
                     compiler::WriteBarrierKind write_barrier) {
    // initial_offset = WasmArray::HeaderSize(is_shared) + index * elem_size.
    LiftoffRegister offset = index;
    if (value_kind_size_log2(elem_kind) != 0) {
      __ emit_i32_shli(offset.gp(), index.gp(),
                       value_kind_size_log2(elem_kind));
    }
    __ emit_i32_addi(offset.gp(), offset.gp(),
                     WasmArray::HeaderSize(is_shared) - kHeapObjectTag);

    // end_offset = initial_offset + length * elem_size.
    LiftoffRegister end_offset = length;
    if (value_kind_size_log2(elem_kind) != 0) {
      __ emit_i32_shli(end_offset.gp(), length.gp(),
                       value_kind_size_log2(elem_kind));
    }
    __ emit_i32_add(end_offset.gp(), end_offset.gp(), offset.gp());

    FREEZE_STATE(frozen_for_conditional_jumps);
    Label loop, done;
    __ bind(&loop);
    __ emit_cond_jump(kUnsignedGreaterThanEqual, &done, kI32, offset.gp(),
                      end_offset.gp(), frozen_for_conditional_jumps);
    StoreObjectField(decoder, obj.gp(), offset.gp(), 0, value, false, pinned,
                     elem_kind, write_barrier);
    __ emit_i32_addi(offset.gp(), offset.gp(), value_kind_size(elem_kind));
    __ emit_jump(&loop);

    __ bind(&done);
  }

  enum class IsStatement : bool { kNo = false, kYes = true };

  // Record a call's source position at 1 byte before its return address
  // (`pc_offset_for_safepoint() - 1`). This guarantees that
  // `WasmCode::GetSourcePositionBefore(return_pc)` finds the entry and that
  // `FindNewPC` in `wasm-debug.cc` can always compute the new return address as
  // `code_offset + 1`, independent of call sequence lengths or interleaved
  // constant/veneer pools (matching `kTrappingInstructionReturnAddressOffset`).
  void RecordCallSourcePosition(int position,
                                IsStatement is_statement = IsStatement::kYes,
                                int pc_offset_after_call = 0) {
    if (pc_offset_after_call == 0) {
      pc_offset_after_call = __ pc_offset_for_safepoint();
    }
    DCHECK_GT(pc_offset_after_call, 0);
    source_position_table_builder_.AddPosition(
        pc_offset_after_call - 1, SourcePosition(position),
        is_statement == IsStatement::kYes);
  }

  void RegisterTrappingInstruction(FullDecoder* decoder,
                                   uint32_t trapping_instruction_pc) {
    trapping_instructions_.emplace_back(
        trap_handler::TrappingInstructionData{trapping_instruction_pc});
    source_position_table_builder_.AddPosition(
        trapping_instruction_pc, SourcePosition(decoder->position()), true);
    // The trap handler fakes a call from fault_address + 1, so the GC and
    // debugger will look up the safepoint, stack frame, and scope at
    // trapping_instruction_pc + 1.
    if (for_debugging_) {
      DefineSafepointWithCalleeSavedRegisters(
          trapping_instruction_pc +
          WasmFrameConstants::kTrappingInstructionReturnAddressOffset);
    }
    if (V8_UNLIKELY(debug_sidetable_builder_)) {
      debug_sidetable_builder_->NewEntry(
          trapping_instruction_pc +
              WasmFrameConstants::kTrappingInstructionReturnAddressOffset,
          GetCurrentDebugSideTableEntries(
              decoder, DebugSideTableBuilder::kAllowRegisters)
              .as_span());
    }
  }

  int NextFeedbackVectorSlot(FullDecoder* decoder) {
    // A constant `int` is sufficient for the vector slot index.
    // The number of call instructions (and hence feedback vector slots) is
    // capped by the number of instructions, which is capped by the maximum
    // function body size.
    static_assert(kV8MaxWasmFunctionSize *
                          FeedbackConstants::kSlotsPerInstruction +
                      FeedbackConstants::kHeaderSlots <
                  static_cast<size_t>(std::numeric_limits<int>::max()));

    if (EnableCompilationHintsInfrastructure() && !for_metadata_only_) {
      base::MutexGuard mutex(&decoder->module_->compilation_hints_mutex);
      decoder->module_->feedback_slots_to_wire_byte_offsets[func_index_]
          .push_back(decoder->pc_relative_offset());
    }

    return static_cast<int>(encountered_call_instructions_.size() *
                                FeedbackConstants::kSlotsPerInstruction +
                            FeedbackConstants::kHeaderSlots);
  }

  bool has_outstanding_op() const {
    return outstanding_op_ != kNoOutstandingOp;
  }

  bool test_and_reset_outstanding_op(WasmOpcode opcode) {
    DCHECK_NE(kNoOutstandingOp, opcode);
    if (outstanding_op_ != opcode) return false;
    outstanding_op_ = kNoOutstandingOp;
    return true;
  }

  void TraceCacheState(FullDecoder* decoder) const {
    if (!v8_flags.trace_liftoff) return;
    StdoutStream os;
    for (int control_depth = decoder->control_depth() - 1; control_depth >= -1;
         --control_depth) {
      auto* cache_state =
          control_depth == -1
              ? __ cache_state()
              : &decoder->control_at(control_depth)->label_state;
      os << PrintCollection(cache_state->stack_state);
      if (control_depth != -1) PrintF("; ");
    }
    os << "\n";
  }

  void DefineSafepoint(int pc_offset = 0) {
    if (!__ has_ref_values()) {
      safepoint_table_builder_.DefineEmptySafepoint(&asm_, pc_offset);
      return;
    }
    SafepointTableBuilder::Safepoint safepoint =
        safepoint_table_builder_.DefineSafepoint(&asm_, pc_offset);
    __ DefineSafepoint(safepoint);
  }

  void DefineSafepointWithCalleeSavedRegisters(int pc_offset = 0) {
    auto safepoint = safepoint_table_builder_.DefineSafepoint(&asm_, pc_offset);
    __ cache_state()->DefineSafepointWithCalleeSavedRegisters(safepoint);
  }

  // Return a register holding the instance, populating the "cached instance"
  // register if possible. If no free register is available, the cache is not
  // set and we use {fallback} instead. This can be freely overwritten by the
  // caller then.
  V8_INLINE Register LoadInstanceIntoRegister(LiftoffRegList pinned,
                                              Register fallback) {
    Register instance = __ cache_state()->cached_instance_data;
    if (instance == no_reg) {
      instance = LoadInstanceIntoRegister_Slow(pinned, fallback);
    }
    return instance;
  }

  // Intentionally not V8_PRESERVE_MOST (and not V8_UNLIKELY above): misses are
  // common (e.g., after calls or in GetMemoryStart_Slow), and callers
  // immediately make a normal-ABI assembler call anyway.
  V8_NOINLINE Register LoadInstanceIntoRegister_Slow(LiftoffRegList pinned,
                                                     Register fallback) {
    DCHECK_EQ(no_reg, __ cache_state()->cached_instance_data);
    SCOPED_CODE_COMMENT("load instance");
    Register instance = __ cache_state()->TrySetCachedInstanceRegister(
        pinned | LiftoffRegList{fallback});
    if (instance == no_reg) instance = fallback;
    __ LoadInstanceDataFromFrame(instance);
    return instance;
  }

  bool EnableCompilationHintsInfrastructure() {
    return v8_flags.wasm_generate_compilation_hints ||
           v8_flags.trace_wasm_generate_compilation_hints;
  }

  static constexpr WasmOpcode kNoOutstandingOp = kExprUnreachable;
  static constexpr base::EnumSet<ValueKind> kUnconditionallySupported{
      // MVP:
      kI32, kI64, kF32, kF64,
      // Extern ref:
      kRef, kRefNull, kI8, kI16};

  LiftoffAssembler asm_;
  Label return_label_;
  LiftoffAssembler::CacheState return_label_state_;
  bool falls_through_to_implicit_return_ = false;

  // Used for merging code generation of subsequent operations (via look-ahead).
  // Set by the first opcode, reset by the second.
  WasmOpcode outstanding_op_ = kNoOutstandingOp;
  // End of a longer optimized sequence identified via lookahead. Is nullptr
  // when we're not currently in the middle of such a sequence.
  FastPathEndState* prototype_setup_end_ = nullptr;

  // {supported_types_} is updated in {MaybeBailoutForUnsupportedType}.
  base::EnumSet<ValueKind> supported_types_ = kUnconditionallySupported;
  compiler::CallDescriptor* const descriptor_;
  CompilationEnv* const env_;
  DebugSideTableBuilder* const debug_sidetable_builder_;
  base::UniqueArray<ValueType> stack_value_types_for_debugging_;
  const ForDebugging for_debugging_;
  LiftoffBailoutReason bailout_reason_ = kNoReason;
  const int func_index_;
  const FunctionBodyHints hints_;
  const bool use_loop_hints_;
  const ForMetadataOnly for_metadata_only_;
#ifdef DEBUG
  uint32_t debug_loop_depth_ = 0;
#endif
  // For both OOL code lists, the OutOfLineCode objects themselves are placed
  // in the zone directly, to prevent them from moving, so that pointers to
  // their contained Labels are stable.
  ZoneVector<OutOfLineCode*> out_of_line_code_;
  ZoneVector<OutOfLineCode*> out_of_line_code_without_safepoints_;
  SourcePositionTableBuilder source_position_table_builder_;
  ZoneVector<trap_handler::TrappingInstructionData> trapping_instructions_;
  // Zone used to store information during compilation. The result will be
  // stored independently, such that this zone can die together with the
  // LiftoffCompiler after compilation.
  Zone* zone_;
  SafepointTableBuilder safepoint_table_builder_;
  // The pc offset of the instructions to reserve the stack frame. Needed to
  // patch the actually needed stack size in the end.
  uint32_t pc_offset_stack_frame_construction_ = 0;
  // For emitting breakpoint, we store a pointer to the position of the next
  // breakpoint, and a pointer after the list of breakpoints as end marker.
  // A single breakpoint at offset 0 indicates that we should prepare the
  // function for stepping by flooding it with breakpoints.
  const int* next_breakpoint_ptr_ = nullptr;
  const int* next_breakpoint_end_ = nullptr;

  // Manages code coverage instrumentation.
  std::unique_ptr<WasmCoverageInstrumentation<FullDecoder>>
      coverage_instrumentation_;

  // Introduce dead breakpoints to ensure that the calculation of the return
  // address in OSR is correct when active frames are paused at removed
  // breakpoints.
  const int* next_dead_breakpoint_ptr_ = nullptr;
  const int* next_dead_breakpoint_end_ = nullptr;

  // Remember whether the did function-entry break checks (for "hook on function
  // call" and "break on entry" a.k.a. instrumentation breakpoint). This happens
  // at the first breakable opcode in the function (if compiling for debugging).
  bool did_function_entry_break_checks_ = false;

  struct HandlerInfo {
    MovableLabel handler;
    int pc_offset;
  };

  ZoneVector<HandlerInfo> handlers_;
  int handler_table_offset_ = Assembler::kNoHandlerTable;

  // Current number of exception refs on the stack.
  int num_exceptions_ = 0;

  // Updated during compilation on every "call", "call_indirect", and "call_ref"
  // instruction.
  // Holds the call target, or for "call_indirect" and "call_ref" the sentinels
  // {FunctionTypeFeedback::kCallIndirect} / {FunctionTypeFeedback::kCallRef}.
  // After compilation, this is transferred into {WasmModule::type_feedback}.
  SmallZoneVector<uint32_t, 32> encountered_call_instructions_;

  // Running count of non-tail call instructions decoded so far in this
  // function, used by ReturnTierUpCost (tracked independently of
  // --wasm-inlining).
  int num_calls_ = 0;

  // Pointer to information passed from the fuzzer. The pointer will be
  // embedded in generated code, which will update the value at runtime.
  int32_t* const max_steps_;

  // Information for deopt'ed code.
  const uint32_t deopt_info_bytecode_offset_;
  const LocationKindForDeopt deopt_location_kind_;

  std::unique_ptr<LiftoffFrameDescriptionForDeopt> frame_description_;

  const compiler::NullCheckStrategy null_check_strategy_ =
      trap_handler::IsTrapHandlerEnabled() && V8_STATIC_ROOTS_BOOL
          ? compiler::NullCheckStrategy::kTrapHandler
          : compiler::NullCheckStrategy::kExplicit;

  DISALLOW_IMPLICIT_CONSTRUCTORS(LiftoffCompiler);
};

// static
constexpr WasmOpcode LiftoffCompiler::kNoOutstandingOp;
// static
constexpr base::EnumSet<ValueKind> LiftoffCompiler::kUnconditionallySupported;

constexpr char kLiftoffZoneName[] = "LiftoffCompilationZone";

int LiftoffAssemblerBufferSize(int func_body_size) {
  size_t code_size_estimate =
      WasmCodeManager::EstimateLiftoffCodeSize(func_body_size);
  // Request a bit more than the estimate to avoid reallocation during code
  // generation. Overflows when casting to int are fine, as both
  // {NewAssemblerBuffer} and {LiftoffCompilationContext::NewAssemblerBuffer}
  // enforce a minimum size, so in the worst case we have to grow more often.
  return static_cast<int>(128 + code_size_estimate * 4 / 3);
}

}  // namespace

WasmCompilationResult ExecuteLiftoffCompilation(
    CompilationEnv* env, const FunctionBody& func_body,
    const LiftoffOptions& compiler_options) {
  base::TimeTicks start_time;
  if (V8_UNLIKELY(v8_flags.trace_wasm_compilation_times)) {
    start_time = base::TimeTicks::Now();
  }
  int func_body_size = static_cast<int>(func_body.end - func_body.start);
  TRACE_EVENT(TRACE_DISABLED_BY_DEFAULT("v8.wasm.detailed"),
              "wasm.CompileBaseline", "funcIndex", compiler_options.func_index,
              "bodySize", func_body_size);

  LiftoffCompilationContext* context = compiler_options.context;
  std::optional<Zone> owned_zone;
  Zone* zone_ptr = context ? context->zone()
                           : &owned_zone.emplace(GetWasmEngine()->allocator(),
                                                 kLiftoffZoneName);
  // Reset the reused zone when compilation exits (after {decoder} and any other
  // zone-backed objects are destroyed) so idle memory stays bounded across
  // publishing, lock waits, and subsequent TurboFan units.
  struct ZoneResetScope {
    LiftoffCompilationContext* const context;
    ~ZoneResetScope() {
      if (context) context->ResetZone();
    }
  } zone_reset_scope{context};
  Zone& zone = *zone_ptr;
  auto call_descriptor = compiler::GetWasmCallDescriptor(&zone, func_body.sig);

  std::unique_ptr<DebugSideTableBuilder> debug_sidetable_builder;
  if (compiler_options.debug_sidetable) {
    debug_sidetable_builder = std::make_unique<DebugSideTableBuilder>();
  }
  DCHECK_IMPLIES(compiler_options.max_steps,
                 compiler_options.for_debugging == kForDebugging);
  WasmDetectedFeatures unused_detected_features;

  WasmFunctionCoverageData* function_coverage_data = nullptr;
  if (V8_UNLIKELY(v8_flags.wasm_code_coverage)) {
    DCHECK_NOT_NULL(env->module_coverage_data);
    int defined_function_index =
        compiler_options.func_index - env->module->num_imported_functions;
    function_coverage_data = env->module_coverage_data->GetFunctionCoverageData(
        defined_function_index);
    if (!function_coverage_data) {
      // There can be a race here, if another thread finds that
      // GetFunctionCoverageData() returns nullptr, but in that case we would
      // just waste some time calling ComputeBasicBlocks().
      BasicBlockCalculator basic_block_calculator(
          &zone, {func_body.start, static_cast<size_t>(func_body_size)});
      basic_block_calculator.ComputeBasicBlocks();
      function_coverage_data = env->module_coverage_data->InstallCoverageData(
          defined_function_index, basic_block_calculator.GetCodeRanges());
    }
  }

  WasmFullDecoder<Decoder::NoValidationTag, LiftoffCompiler> decoder(
      &zone, env->module, env->enabled_features,
      compiler_options.detected_features ? compiler_options.detected_features
                                         : &unused_detected_features,
      func_body, call_descriptor, env, &zone,
      context ? context->NewAssemblerBuffer(
                    LiftoffAssemblerBufferSize(func_body_size))
              : NewAssemblerBuffer(LiftoffAssemblerBufferSize(func_body_size)),
      debug_sidetable_builder.get(), compiler_options, function_coverage_data,
      LiftoffCompiler::ForMetadataOnly{false});
  decoder.Decode();
  LiftoffCompiler* compiler = &decoder.interface();
  if (decoder.failed()) compiler->OnFirstError(&decoder);

  // Statically check that the "liftoff_bailout_reasons" histogram configuration
  // matches what we expect according to kNumBailoutReasons.
  constexpr int kCheckedHistograms = ([]() {
    int checked_histograms = 0;
#define HR(name, caption, min, max, num_buckets)                        \
  if constexpr (std::string_view(#name) == "liftoff_bailout_reasons") { \
    checked_histograms += 1;                                            \
    CHECK_EQ(0, min);                                                   \
    CHECK_EQ(kNumBailoutReasons - 1, max);                              \
    CHECK_EQ(kNumBailoutReasons, num_buckets);                          \
  }
    HISTOGRAM_RANGE_LIST(HR)
#undef HR
    return checked_histograms;
  })();
  static_assert(kCheckedHistograms == 1);

  // Register the bailout reason (can also be {kNoReason}).
  compiler_options.counter_updates->AddSample(
      &Counters::liftoff_bailout_reasons,
      static_cast<int>(compiler->bailout_reason()));

  if (compiler->did_bailout()) {
    WasmCompilationResult result;
    result.bailout_reason = compiler->bailout_reason();
    return result;
  }

  WasmCompilationResult result;
  compiler->GetCode(&result.code_desc);
  if (context) {
    // The code lives in the arena of the context (or a standalone grown
    // buffer retained by the context until {ReleaseCode}).
    context->CommitCode(compiler->ReleaseBuffer(), &result.code_desc);
  } else {
    result.instr_buffer = compiler->ReleaseBuffer();
  }
  result.source_positions = compiler->GetSourcePositionTable();
  result.trapping_instructions_data = compiler->GetTrappingInstructionsData();
  result.frame_slot_count = compiler->GetTotalFrameSlotCountForGC();
  result.ool_spill_count = compiler->OolSpillCount();
  auto* lowered_call_desc = GetLoweredCallDescriptor(&zone, call_descriptor);
  result.tagged_parameter_slots = lowered_call_desc->GetTaggedParameterSlots();
  result.func_index = compiler_options.func_index;
  result.result_tier = ExecutionTier::kLiftoff;
  result.for_debugging = compiler_options.for_debugging;
  result.frame_has_feedback_slot = v8_flags.wasm_inlining;
  // Omitting source positions in compiled code is only supported for regular
  // (non-debugging, non-deopt) compilations of module functions whose wire
  // bytes are stored.
  DCHECK_IMPLIES(
      !compiler_options.generate_source_positions,
      compiler_options.for_debugging == kNotForDebugging &&
          compiler_options.deopt_location_kind == LocationKindForDeopt::kNone &&
          compiler_options.func_index >= 0 &&
          env->module->functions[compiler_options.func_index].code.is_set());
  result.lazy_source_positions = !compiler_options.generate_source_positions;
  result.liftoff_frame_descriptions = compiler->ReleaseFrameDescriptions();
  if (auto* debug_sidetable = compiler_options.debug_sidetable) {
    *debug_sidetable = debug_sidetable_builder->GenerateDebugSideTable();
  }

  if (V8_UNLIKELY(v8_flags.trace_wasm_compilation_times)) {
    base::TimeDelta time = base::TimeTicks::Now() - start_time;
    int codesize = result.code_desc.body_size();
    StdoutStream{} << "Compiled function "
                   << reinterpret_cast<const void*>(env->module) << "#"
                   << compiler_options.func_index << " using Liftoff, took "
                   << time.InMicroseconds() << " μs and "
                   << zone.allocation_size() << " bytes; bodysize "
                   << func_body_size << " codesize " << codesize << std::endl;
  }

  DCHECK(result.succeeded());

  return result;
}

// An assembler buffer which lives in the code arena of a
// {LiftoffCompilationContext}, or temporarily owns a standalone grown chunk
// until it is superseded by another {Grow()} or transferred to the context in
// {CommitCode()}.
class LiftoffCompilationContext::ArenaAssemblerBuffer final
    : public AssemblerBuffer {
 public:
  ArenaAssemblerBuffer(uint8_t* start, int size,
                       base::UniqueArray<uint8_t> owned_chunk = {})
      : owned_chunk_(std::move(owned_chunk)), start_(start), size_(size) {}

  bool owns_chunk() const { return owned_chunk_ != nullptr; }
  base::UniqueArray<uint8_t> ReleaseOwnedChunk() {
    return std::move(owned_chunk_);
  }

  uint8_t* start() const override { return start_; }

  int size() const override { return size_; }

  std::unique_ptr<AssemblerBuffer> Grow(int new_size) override {
    DCHECK_LT(size(), new_size);
    // Allocate a standalone chunk rather than appending to the context's chunks
    // so repeated linear growths (such as kDoubleCapped1MB on non-x64) free
    // superseded intermediate buffers immediately instead of retaining O(N^2)
    // memory until {ReleaseCode}.
    base::UniqueArray<uint8_t> chunk =
        base::UniqueArray<uint8_t>::NewForOverwrite(
            static_cast<size_t>(new_size));
    uint8_t* ptr = chunk.begin();
#ifdef DEBUG
    ZapCode(reinterpret_cast<Address>(ptr), new_size);
#endif
    MSAN_ALLOCATED_UNINITIALIZED_MEMORY(ptr, new_size);
    return std::make_unique<ArenaAssemblerBuffer>(ptr, new_size,
                                                  std::move(chunk));
  }

 private:
  base::UniqueArray<uint8_t> owned_chunk_;
  uint8_t* const start_;
  const int size_;
};

LiftoffCompilationContext::LiftoffCompilationContext() = default;

LiftoffCompilationContext::~LiftoffCompilationContext() = default;

Zone* LiftoffCompilationContext::zone() {
  if (!zone_.has_value()) {
    zone_.emplace(GetWasmEngine()->allocator(), kLiftoffZoneName);
  }
  return &zone_.value();
}

void LiftoffCompilationContext::ResetZone() {
  if (!zone_.has_value()) return;
  zone_->Reset();
  if (zone_->segment_bytes_allocated() > kMaxRetainedZoneSize) {
    zone_.reset();
  }
}

void LiftoffCompilationContext::AddChunk(size_t min_size) {
  size_t size = std::max(kChunkSize, min_size);
  base::UniqueArray<uint8_t> chunk =
      base::UniqueArray<uint8_t>::NewForOverwrite(size);
#ifdef DEBUG
  ZapCode(reinterpret_cast<Address>(chunk.begin()), size);
#endif
  chunks_.push_back(std::move(chunk));
  committed_pos_ = 0;
}

std::unique_ptr<AssemblerBuffer> LiftoffCompilationContext::NewAssemblerBuffer(
    int min_size) {
  size_t needed = static_cast<size_t>(
      std::max(AssemblerBase::kDefaultBufferSize, min_size));
  if (chunks_.empty() || chunks_.back().size() - committed_pos_ < needed) {
    AddChunk(needed);
  }
  base::UniqueArray<uint8_t>& chunk = chunks_.back();
  // Hand out all remaining memory of the chunk. {CommitCode} will later only
  // mark as used what was actually needed.
  size_t available = chunk.size() - committed_pos_;
  CHECK_GE(kMaxInt, available);
  uint8_t* start = chunk.begin() + committed_pos_;
  MSAN_ALLOCATED_UNINITIALIZED_MEMORY(start, available);
  return std::make_unique<ArenaAssemblerBuffer>(start,
                                                static_cast<int>(available));
}

void LiftoffCompilationContext::CommitCode(
    std::unique_ptr<AssemblerBuffer> buffer, CodeDesc* desc) {
  ArenaAssemblerBuffer* arena_buffer =
      static_cast<ArenaAssemblerBuffer*>(buffer.get());
  if (arena_buffer->owns_chunk()) {
    chunks_.push_back(arena_buffer->ReleaseOwnedChunk());
    committed_pos_ = 0;
  }
  DCHECK(!chunks_.empty());
  base::UniqueArray<uint8_t>& chunk = chunks_.back();
  DCHECK_LE(chunk.begin(), desc->buffer);
  DCHECK_LE(desc->buffer + desc->buffer_size, chunk.begin() + chunk.size());
  // The relocation info was written backwards from the end of the buffer. Move
  // it right behind the instructions, such that the memory behind can be
  // reused for the next function.
  DCHECK_EQ(desc->reloc_offset, desc->buffer_size - desc->reloc_size);
  DCHECK_LE(desc->instr_size, desc->reloc_offset);
  if (desc->reloc_size > 0) {
    memmove(desc->buffer + desc->instr_size, desc->buffer + desc->reloc_offset,
            static_cast<size_t>(desc->reloc_size));
  }
  desc->reloc_offset = desc->instr_size;
  desc->buffer_size = desc->instr_size + desc->reloc_size;
  size_t end_offset = static_cast<size_t>(desc->buffer - chunk.begin()) +
                      static_cast<size_t>(desc->buffer_size);
  committed_pos_ = RoundUp<kSystemPointerSize>(end_offset);
  // Rounding up can exceed the chunk by a few bytes, which only means that the
  // next function needs a new chunk.
  if (committed_pos_ > chunk.size()) committed_pos_ = chunk.size();
}

void LiftoffCompilationContext::ReleaseCode() {
  committed_pos_ = 0;
  if (chunks_.empty()) return;
  // Keep one chunk within {kMaxRetainedChunkSize} alive for reuse.
  for (auto it = chunks_.rbegin(); it != chunks_.rend(); ++it) {
    if (it->size() <= kMaxRetainedChunkSize) {
      if (&*it != &chunks_.front()) {
        std::swap(chunks_.front(), *it);
      }
      chunks_.resize(1);
#ifdef DEBUG
      ZapCode(reinterpret_cast<Address>(chunks_.front().begin()),
              chunks_.front().size());
#endif
      return;
    }
  }
  chunks_.clear();
}

namespace {

// Recompile an existing Liftoff function solely to regenerate metadata
// (either a {DebugSideTable} for debugging code or a source position table for
// non-debugging code) without mutating {WasmModule}.
template <typename Callback>
auto RecompileLiftoffForMetadata(const WasmCode* code,
                                 const LiftoffOptions& options,
                                 DebugSideTableBuilder* debug_sidetable_builder,
                                 const Callback& on_decoded) {
  DCHECK(code->is_liftoff());
  NativeModule* native_module = code->native_module();
  const WasmModule* module = native_module->module();
  const WasmFunction* function = &module->functions[code->index()];
  // Hold on to the wire bytes storage while decoding the function body.
  std::shared_ptr<WireBytesStorage> wire_bytes_storage =
      native_module->compilation_state()->GetWireBytesStorage();
  base::Vector<const uint8_t> function_bytes =
      wire_bytes_storage->GetCode(function->code);
  CompilationEnv env = CompilationEnv::ForModule(native_module);
  FunctionBody func_body{function->sig, function->code.offset(),
                         function_bytes.begin(), function_bytes.end()};

  WasmFunctionCoverageData* coverage_data = nullptr;
  if (V8_UNLIKELY(v8_flags.wasm_code_coverage)) {
    DCHECK_NE(kNotForDebugging, options.for_debugging);
    DCHECK_NOT_NULL(env.module_coverage_data);
    int defined_function_index = code->index() - module->num_imported_functions;
    coverage_data = env.module_coverage_data->GetFunctionCoverageData(
        defined_function_index);
    DCHECK_NOT_NULL(coverage_data);
  }

  Zone zone(GetWasmEngine()->allocator(), "LiftoffMetadataZone");
  compiler::CallDescriptor* call_descriptor =
      compiler::GetWasmCallDescriptor(&zone, function->sig);
  WasmDetectedFeatures detected;
  WasmFullDecoder<Decoder::NoValidationTag, LiftoffCompiler> decoder(
      &zone, module, env.enabled_features, &detected, func_body,
      call_descriptor, &env, &zone,
      NewAssemblerBuffer(
          LiftoffAssemblerBufferSize(static_cast<int>(function_bytes.size()))),
      debug_sidetable_builder, options, coverage_data,
      LiftoffCompiler::ForMetadataOnly{true});
  decoder.Decode();
  DCHECK(decoder.ok());
  DCHECK(!decoder.interface().did_bailout());
  return on_decoded(decoder.interface());
}

}  // namespace

std::unique_ptr<DebugSideTable> GenerateLiftoffDebugSideTable(
    const WasmCode* code) {
  constexpr int kSteppingBreakpoints[] = {0};
  DCHECK(code->for_debugging() == kForDebugging ||
         code->for_debugging() == kForStepping);
  base::Vector<const int> breakpoints =
      code->for_debugging() == kForStepping
          ? base::ArrayVector(kSteppingBreakpoints)
          : base::Vector<const int>{};
  DebugSideTableBuilder debug_sidetable_builder;
  LiftoffOptions options{.func_index = code->index(),
                         .for_debugging = code->for_debugging(),
                         .breakpoints = breakpoints,
                         .generate_source_positions = false};
  return RecompileLiftoffForMetadata(
      code, options, &debug_sidetable_builder, [&](LiftoffCompiler&) {
        return debug_sidetable_builder.GenerateDebugSideTable();
      });
}

base::UniqueArray<uint8_t> GenerateLiftoffSourcePositionTable(
    const WasmCode* code) {
  TRACE_EVENT(TRACE_DISABLED_BY_DEFAULT("v8.wasm.detailed"),
              "wasm.GenerateLiftoffSourcePositionTable");
  DCHECK_EQ(kNotForDebugging, code->for_debugging());
  LiftoffOptions options{.func_index = code->index(),
                         .for_debugging = kNotForDebugging};
  return RecompileLiftoffForMetadata(
      code, options, nullptr, [&](LiftoffCompiler& compiler) {
        // The recompilation must reproduce the exact same code.
        CodeDesc desc;
        compiler.GetCode(&desc);
        CHECK_EQ(desc.instr_size, code->unpadded_binary_size());
        return compiler.GetSourcePositionTable();
      });
}

#undef __
#undef CODE_COMMENT
#undef FREEZE_STATE
#undef LOAD_INSTANCE_FIELD
#undef LOAD_PROTECTED_PTR_INSTANCE_FIELD
#undef LOAD_TAGGED_PTR_FROM_INSTANCE
#undef LOAD_TAGGED_PTR_INSTANCE_FIELD
#undef SCOPED_CODE_COMMENT
#undef TRACE
#undef WASM_TRUSTED_INSTANCE_DATA_FIELD_OFFSET

}  // namespace v8::internal::wasm
