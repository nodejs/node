// Copyright 2017 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_WASM_WASM_CODE_MANAGER_H_
#define V8_WASM_WASM_CODE_MANAGER_H_

#if !V8_ENABLE_WEBASSEMBLY
#error This header should only be included if WebAssembly is enabled.
#endif  // !V8_ENABLE_WEBASSEMBLY

#include <atomic>
#include <map>
#include <memory>
#include <set>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "src/base/address-region.h"
#include "src/base/bit-field.h"
#include "src/base/logging.h"
#include "src/base/macros.h"
#include "src/base/small-vector.h"
#include "src/base/unique-array.h"
#include "src/base/vector.h"
#include "src/builtins/builtins.h"
#include "src/codegen/safepoint-table.h"
#include "src/codegen/source-position.h"
#include "src/handles/handles.h"
#include "src/logging/counters.h"
#include "src/sandbox/sandbox-malloc.h"
#include "src/tasks/operations-barrier.h"
#include "src/trap-handler/trap-handler.h"
#include "src/wasm/compilation-environment.h"
#include "src/wasm/effect-handler.h"
#include "src/wasm/wasm-code-coverage.h"
#include "src/wasm/wasm-code-pointer-table.h"
#include "src/wasm/wasm-features.h"
#include "src/wasm/wasm-limits.h"
#include "src/wasm/wasm-module-sourcemap.h"
#include "src/wasm/wasm-tier.h"

namespace v8 {
class CFunctionInfo;
namespace internal {

class CodeDesc;
class InstructionStream;
class Isolate;
class WritableJitAllocation;

namespace wasm {

class AssumptionsJournal;
class DebugInfo;
class NamesProvider;
class NativeModule;
struct WasmCompilationResult;
class WasmEngine;
template <typename CacheKey>
class WasmWrapperCache;
class WasmWrapperHandle;
struct WasmModule;
enum class WellKnownImport : uint8_t;

struct FastApiData {
  std::atomic<Address> target;
  std::atomic<const MachineSignature*> signature;
};

// Sorted, disjoint and non-overlapping memory regions. A region is of the
// form [start, end). So there's no [start, end), [end, other_end),
// because that should have been reduced to [start, other_end).
class V8_EXPORT_PRIVATE DisjointAllocationPool final {
 public:
  MOVE_ONLY_WITH_DEFAULT_CONSTRUCTORS(DisjointAllocationPool);
  explicit DisjointAllocationPool(base::AddressRegion region)
      : regions_({region}) {}

  // Merge the parameter region into this object. The assumption is that the
  // passed parameter is not intersecting this object - for example, it was
  // obtained from a previous Allocate. Returns the merged region.
  base::AddressRegion Merge(base::AddressRegion);

  // Allocate a contiguous region of size {size}. Return an empty region on
  // failure.
  base::AddressRegion Allocate(size_t size);

  // Allocate a contiguous region of size {size} within {region}. Return an
  // empty region on failure.
  base::AddressRegion AllocateInRegion(size_t size, base::AddressRegion);

  bool IsEmpty() const { return regions_.empty(); }

  const auto& regions() const { return regions_; }

 private:
  std::set<base::AddressRegion, base::AddressRegion::StartAddressLess> regions_;
};

constexpr WasmCodePointer kInvalidWasmCodePointer =
    WasmCodePointer{WasmCodePointerTable::kInvalidHandle};

class V8_EXPORT_PRIVATE WasmCode final {
 public:
  enum Kind {
    kWasmFunction,
    kWasmToCapiWrapper,
    kWasmToJsWrapper,
    kWasmStackEntryWrapper,
#if V8_ENABLE_DRUMBRAKE
    kInterpreterEntry,
#endif  // V8_ENABLE_DRUMBRAKE
    kJumpTable
  };

  static constexpr Builtin GetRecordWriteBuiltin(SaveFPRegsMode fp_mode) {
    switch (fp_mode) {
      case SaveFPRegsMode::kIgnore:
        return Builtin::kRecordWriteIgnoreFP;
      case SaveFPRegsMode::kSave:
        return Builtin::kRecordWriteSaveFP;
    }
    UNREACHABLE();
  }

#ifdef V8_IS_TSAN
  static Builtin GetTSANStoreBuiltin(SaveFPRegsMode fp_mode, int size,
                                     std::memory_order order) {
    if (order == std::memory_order_relaxed) {
      if (size == kInt8Size) {
        return fp_mode == SaveFPRegsMode::kIgnore
                   ? Builtin::kTSANRelaxedStore8IgnoreFP
                   : Builtin::kTSANRelaxedStore8SaveFP;
      } else if (size == kInt16Size) {
        return fp_mode == SaveFPRegsMode::kIgnore
                   ? Builtin::kTSANRelaxedStore16IgnoreFP
                   : Builtin::kTSANRelaxedStore16SaveFP;
      } else if (size == kInt32Size) {
        return fp_mode == SaveFPRegsMode::kIgnore
                   ? Builtin::kTSANRelaxedStore32IgnoreFP
                   : Builtin::kTSANRelaxedStore32SaveFP;
      } else {
        CHECK_EQ(size, kInt64Size);
        return fp_mode == SaveFPRegsMode::kIgnore
                   ? Builtin::kTSANRelaxedStore64IgnoreFP
                   : Builtin::kTSANRelaxedStore64SaveFP;
      }
    } else if (order == std::memory_order_release) {
      if (size == kInt8Size) {
        return fp_mode == SaveFPRegsMode::kIgnore
                   ? Builtin::kTSANReleaseStore8IgnoreFP
                   : Builtin::kTSANReleaseStore8SaveFP;
      } else if (size == kInt16Size) {
        return fp_mode == SaveFPRegsMode::kIgnore
                   ? Builtin::kTSANReleaseStore16IgnoreFP
                   : Builtin::kTSANReleaseStore16SaveFP;
      } else if (size == kInt32Size) {
        return fp_mode == SaveFPRegsMode::kIgnore
                   ? Builtin::kTSANReleaseStore32IgnoreFP
                   : Builtin::kTSANReleaseStore32SaveFP;
      } else {
        CHECK_EQ(size, kInt64Size);
        return fp_mode == SaveFPRegsMode::kIgnore
                   ? Builtin::kTSANReleaseStore64IgnoreFP
                   : Builtin::kTSANReleaseStore64SaveFP;
      }
    } else {
      DCHECK_EQ(order, std::memory_order_seq_cst);
      if (size == kInt8Size) {
        return fp_mode == SaveFPRegsMode::kIgnore
                   ? Builtin::kTSANSeqCstStore8IgnoreFP
                   : Builtin::kTSANSeqCstStore8SaveFP;
      } else if (size == kInt16Size) {
        return fp_mode == SaveFPRegsMode::kIgnore
                   ? Builtin::kTSANSeqCstStore16IgnoreFP
                   : Builtin::kTSANSeqCstStore16SaveFP;
      } else if (size == kInt32Size) {
        return fp_mode == SaveFPRegsMode::kIgnore
                   ? Builtin::kTSANSeqCstStore32IgnoreFP
                   : Builtin::kTSANSeqCstStore32SaveFP;
      } else {
        CHECK_EQ(size, kInt64Size);
        return fp_mode == SaveFPRegsMode::kIgnore
                   ? Builtin::kTSANSeqCstStore64IgnoreFP
                   : Builtin::kTSANSeqCstStore64SaveFP;
      }
    }
  }

  static Builtin GetTSANRelaxedLoadBuiltin(SaveFPRegsMode fp_mode, int size) {
    if (size == kInt32Size) {
      return fp_mode == SaveFPRegsMode::kIgnore
                 ? Builtin::kTSANRelaxedLoad32IgnoreFP
                 : Builtin::kTSANRelaxedLoad32SaveFP;
    } else {
      CHECK_EQ(size, kInt64Size);
      return fp_mode == SaveFPRegsMode::kIgnore
                 ? Builtin::kTSANRelaxedLoad64IgnoreFP
                 : Builtin::kTSANRelaxedLoad64SaveFP;
    }
  }
#endif  // V8_IS_TSAN

  base::Vector<uint8_t> instructions() const V8_LIFETIME_BOUND {
    return base::VectorOf(instructions_, instructions_size_);
  }
  Address instruction_start() const {
    return reinterpret_cast<Address>(instructions_);
  }
  size_t instructions_size() const { return instructions_size_; }
  base::Vector<const uint8_t> reloc_info() const V8_LIFETIME_BOUND {
    return {trapping_instructions_data().end(), reloc_info_size_};
  }
  base::Vector<const uint8_t> source_positions() const V8_LIFETIME_BOUND {
    if (V8_UNLIKELY(has_lazy_source_positions())) {
      return GetOrGenerateLazySourcePositions();
    }
    return {reloc_info().end(), source_positions_size_};
  }
  base::Vector<const uint8_t> inlining_positions() const V8_LIFETIME_BOUND {
    // Do not use {source_positions()}, which might regenerate lazy positions.
    return {reloc_info().end() + source_positions_size_,
            inlining_positions_size_};
  }
  base::Vector<const uint8_t> deopt_data() const V8_LIFETIME_BOUND {
    return {inlining_positions().end(), deopt_data_size_};
  }

  int index() const { return index_; }
  // Anonymous functions are functions that don't carry an index.
  bool IsAnonymous() const { return index_ == kAnonymousFuncIndex; }
  Kind kind() const { return KindField::decode(flags_); }
  NativeModule* native_module() const { return native_module_; }
  ExecutionTier tier() const { return ExecutionTierField::decode(flags_); }
  Address constant_pool() const;
  Address handler_table() const;
  int handler_table_size() const;
  Address code_comments() const;
  int code_comments_size() const;
  Address jump_table_info() const;
  int jump_table_info_size() const;
  bool has_jump_table_info() const { return jump_table_info_size() > 0; }
  int constant_pool_offset() const { return constant_pool_offset_; }
  int safepoint_table_offset() const { return safepoint_table_offset_; }
  int handler_table_offset() const { return handler_table_offset_; }
  int code_comments_offset() const { return code_comments_offset_; }
  int jump_table_info_offset() const { return jump_table_info_offset_; }
  int unpadded_binary_size() const { return unpadded_binary_size_; }
  int stack_slots() const { return stack_slots_; }
  int ool_spills() const { return ool_spills_; }
  uint64_t signature_hash() const { return signature_hash_; }
  uint16_t first_tagged_parameter_slot() const {
    return tagged_parameter_slots_ >> 16;
  }
  uint16_t num_tagged_parameter_slots() const {
    return tagged_parameter_slots_ & 0xFFFF;
  }
  uint32_t raw_tagged_parameter_slots_for_serialization() const {
    return tagged_parameter_slots_;
  }

  bool is_liftoff() const { return tier() == ExecutionTier::kLiftoff; }

  bool is_turbofan() const { return tier() == ExecutionTier::kTurbofan; }

  bool contains(Address pc) const {
    return reinterpret_cast<Address>(instructions_) <= pc &&
           pc < reinterpret_cast<Address>(instructions_ + instructions_size_);
  }

  // Only Liftoff code that was generated for debugging can be inspected
  // (otherwise debug side table positions would not match up).
  bool is_inspectable() const { return is_liftoff() && for_debugging(); }

  base::Vector<const EffectHandlerEntry> effect_handlers() const
      V8_LIFETIME_BOUND {
    if (effect_handlers_size_ == 0) return {};
    return base::Vector<const EffectHandlerEntry>::cast(
        base::VectorOf(meta_data_.get(), effect_handlers_size_));
  }

  base::Vector<const uint8_t> trapping_instructions_data() const
      V8_LIFETIME_BOUND {
    static_assert(sizeof(EffectHandlerEntry) %
                      alignof(trap_handler::TrappingInstructionData) ==
                  0);
    return {meta_data_.get() + effect_handlers_size_,
            trapping_instructions_size_};
  }

  base::Vector<const trap_handler::TrappingInstructionData>
  trapping_instructions() const V8_LIFETIME_BOUND {
    return base::Vector<const trap_handler::TrappingInstructionData>::cast(
        trapping_instructions_data());
  }

  bool IsTrappingInstruction(Address pc);

  void Validate() const;
  void Print(const char* name = nullptr) const;
  void MaybePrint() const;
  void Disassemble(const char* name, std::ostream& os,
                   Address current_pc = kNullAddress) const;

  static bool ShouldBeLogged(Isolate* isolate);
  void LogCode(Isolate* isolate, const char* source_url, int script_id) const;

  WasmCode(const WasmCode&) = delete;
  WasmCode& operator=(const WasmCode&) = delete;
  ~WasmCode();

  void IncRef() {
    [[maybe_unused]] uint32_t old_field =
        ref_count_bitfield_.fetch_add(1, std::memory_order_acq_rel);
    DCHECK_LE(1, refcount(old_field));
    DCHECK_GT(kMaxInt, refcount(old_field));
  }

  // Returns true if the refcount was incremented, false if {this->is_dying()}.
  bool IncRefIfNotDying() {
    uint32_t old_field = ref_count_bitfield_.load(std::memory_order_acquire);
    while (true) {
      if (is_dying(old_field)) return false;
      if (ref_count_bitfield_.compare_exchange_weak(
              old_field, old_field + 1, std::memory_order_acq_rel)) {
        return true;
      }
    }
  }

  // Decrement the ref count. Returns whether this code becomes dead and needs
  // to be freed.
  V8_WARN_UNUSED_RESULT bool DecRef() {
    uint32_t old_field = ref_count_bitfield_.load(std::memory_order_acquire);
    while (true) {
      DCHECK_LE(1, refcount(old_field));
      if (V8_UNLIKELY(refcount(old_field) == 1)) {
        if (is_dying(old_field)) {
          // The code was already on the path to deletion, only temporary
          // C++ references to it are left. Decrement the refcount, and
          // return true if it drops to zero.
          return DecRefOnDeadCode();
        }
        // Otherwise, the code enters the path to destruction now.
        if (ref_count_bitfield_.compare_exchange_weak(
                old_field, old_field | kIsDyingMask,
                std::memory_order_acq_rel)) {
          // No other thread got in the way. Commit to the decision.
          DecRefOnPotentiallyDeadCode();
          return false;
        }
        // Another thread interfered. Re-evaluate what to do.
        continue;
      }
      DCHECK_LT(1, refcount(old_field));
      if (ref_count_bitfield_.compare_exchange_weak(
              old_field, old_field - 1, std::memory_order_acq_rel)) {
        return false;
      }
    }
  }

  // Decrement the ref count on code that is known to be in use (i.e. the ref
  // count cannot drop to zero here).
  void DecRefOnLiveCode() {
    [[maybe_unused]] uint32_t old_bitfield_value =
        ref_count_bitfield_.fetch_sub(1, std::memory_order_acq_rel);
    DCHECK_LE(2, refcount(old_bitfield_value));
  }

  // Decrement the ref count on code that is known to be dead, even though there
  // might still be C++ references. Returns whether this drops the last
  // reference and the code needs to be freed.
  V8_WARN_UNUSED_RESULT bool DecRefOnDeadCode() {
    uint32_t old_bitfield_value =
        ref_count_bitfield_.fetch_sub(1, std::memory_order_acq_rel);
    return refcount(old_bitfield_value) == 1;
  }

  // Decrement the ref count on a set of {WasmCode} objects, potentially
  // belonging to different {NativeModule}s. Dead code will be deleted.
  static void DecrementRefCount(base::Vector<WasmCode* const>);

  // Called by the WasmEngine when it shuts down for code it thinks is
  // probably dead (i.e. is in the "potentially_dead_code_" set). Wrapped
  // in a method only because {ref_count_bitfield_} is private.
  void DcheckRefCountIsOne() {
    DCHECK_EQ(1, refcount(ref_count_bitfield_.load(std::memory_order_acquire)));
  }

  // Returns the last source position before {offset}.
  SourcePosition GetSourcePositionBefore(int code_offset);

  std::tuple<int, bool, SourcePosition> GetInliningPosition(
      int inlining_id) const;

  // Returns whether this code was generated for debugging. If this returns
  // {kForDebugging}, but {tier()} is not {kLiftoff}, then Liftoff compilation
  // bailed out.
  ForDebugging for_debugging() const {
    return ForDebuggingField::decode(flags_);
  }

  bool is_dying() const {
    return is_dying(ref_count_bitfield_.load(std::memory_order_acquire));
  }
  static bool is_dying(uint32_t bit_field_value) {
    return (bit_field_value & kIsDyingMask) != 0;
  }
  static uint32_t refcount(uint32_t bit_field_value) {
    return bit_field_value & ~kIsDyingMask;
  }

  // Returns {true} for Liftoff code that sets up a feedback vector slot in its
  // stack frame.
  // TODO(jkummerow): This can be dropped when we ship Wasm inlining.
  bool frame_has_feedback_slot() const {
    return FrameHasFeedbackSlotField::decode(flags_);
  }

  // Returns {true} for Liftoff code whose source position table was omitted
  // during compilation and is regenerated on demand.
  bool has_lazy_source_positions() const {
    return HasLazySourcePositionsField::decode(flags_);
  }

  size_t EstimateCurrentMemoryConsumption() const;

  // Tries to get a reasonable name. Lazily looks up the name section, and falls
  // back to the function index. Return value is guaranteed to not be empty.
  std::string DebugName() const;

 private:
  friend class NativeModule;
  template <typename CacheKey>
  friend class WasmWrapperCache;

  WasmCode(NativeModule* native_module, int index,
           base::Vector<uint8_t> instructions, int stack_slots, int ool_spills,
           uint32_t tagged_parameter_slots, int safepoint_table_offset,
           int handler_table_offset, int constant_pool_offset,
           int code_comments_offset, int jump_table_info_offset,
           int unpadded_binary_size,
           base::Vector<const uint8_t> trapping_instructions_data,
           base::Vector<const uint8_t> reloc_info,
           base::Vector<const uint8_t> source_position_table,
           base::Vector<const uint8_t> inlining_positions,
           base::Vector<const uint8_t> deopt_data, Kind kind,
           ExecutionTier tier, ForDebugging for_debugging,
           uint64_t signature_hash,
           base::Vector<const EffectHandlerEntry> effect_handlers,
           bool frame_has_feedback_slot = false,
           bool has_lazy_source_positions = false)
      : native_module_(native_module),
        instructions_(instructions.begin()),
        signature_hash_(signature_hash),
        meta_data_(ConcatenateBytes(
            {base::Vector<const uint8_t>::cast(effect_handlers),
             trapping_instructions_data, reloc_info, source_position_table,
             inlining_positions, deopt_data})),
        instructions_size_(static_cast<uint32_t>(instructions.size())),
        reloc_info_size_(static_cast<uint32_t>(reloc_info.size())),
        source_positions_size_(
            static_cast<uint32_t>(source_position_table.size())),
        inlining_positions_size_(
            static_cast<uint32_t>(inlining_positions.size())),
        deopt_data_size_(static_cast<uint32_t>(deopt_data.size())),
        trapping_instructions_size_(
            static_cast<uint32_t>(trapping_instructions_data.size())),
        index_(index),
        constant_pool_offset_(constant_pool_offset),
        stack_slots_(stack_slots),
        ool_spills_(ool_spills),
        tagged_parameter_slots_(tagged_parameter_slots),
        safepoint_table_offset_(safepoint_table_offset),
        handler_table_offset_(handler_table_offset),
        code_comments_offset_(code_comments_offset),
        jump_table_info_offset_(jump_table_info_offset),
        unpadded_binary_size_(unpadded_binary_size),
        effect_handlers_size_(static_cast<uint32_t>(
            effect_handlers.size() * sizeof(EffectHandlerEntry))),
        flags_(KindField::encode(kind) | ExecutionTierField::encode(tier) |
               ForDebuggingField::encode(for_debugging) |
               FrameHasFeedbackSlotField::encode(frame_has_feedback_slot) |
               HasLazySourcePositionsField::encode(has_lazy_source_positions)) {
    DCHECK_IMPLIES(has_lazy_source_positions,
                   kind == kWasmFunction && index != kAnonymousFuncIndex &&
                       tier == ExecutionTier::kLiftoff &&
                       for_debugging == kNotForDebugging &&
                       source_position_table.empty() &&
                       native_module != nullptr);
    DCHECK_LE(safepoint_table_offset, unpadded_binary_size);
    DCHECK_LE(handler_table_offset, unpadded_binary_size);
    DCHECK_LE(code_comments_offset, unpadded_binary_size);
    DCHECK_LE(constant_pool_offset, unpadded_binary_size);
    DCHECK_LE(jump_table_info_offset, unpadded_binary_size);
    DCHECK_IMPLIES(effect_handlers_size_ > 0,
                   reinterpret_cast<uintptr_t>(meta_data_.get()) %
                           alignof(EffectHandlerEntry) ==
                       0);
    DCHECK_EQ(effect_handlers_size_ / sizeof(EffectHandlerEntry),
              effect_handlers.size());
    // Ensure scanning from any valid slice start always terminates inside the
    // table (also covers deserialized WasmCode).
    CHECK(effect_handlers.empty() ||
          effect_handlers.back().tag_and_kind.is_last());
  }

  std::unique_ptr<const uint8_t[]> ConcatenateBytes(
      std::initializer_list<base::Vector<const uint8_t>>);

  // Code objects that have been registered with the global trap
  // handler within this process, will have a {trap_handler_index} associated
  // with them.
  int trap_handler_index() const {
    CHECK(has_trap_handler_index());
    return trap_handler_index_;
  }
  void set_trap_handler_index(int value) {
    CHECK(!has_trap_handler_index());
    trap_handler_index_ = value;
  }
  bool has_trap_handler_index() const { return trap_handler_index_ >= 0; }

  // Register trapping instruction information with the trap handler. Sets
  // trap_handler_index.
  void RegisterTrapHandlerData();

  // Slow path for {source_positions}: Look up or regenerate the source
  // position table in the {NativeModule}.
  V8_NOINLINE base::Vector<const uint8_t> GetOrGenerateLazySourcePositions()
      const;

  // Slow path for {DecRef}: The code becomes potentially dead. Schedule it
  // for consideration in the next Code GC cycle.
  V8_NOINLINE void DecRefOnPotentiallyDeadCode();

  NativeModule* const native_module_ = nullptr;
  uint8_t* const instructions_;
  const uint64_t signature_hash_;
  // {meta_data_} contains several byte vectors concatenated into one:
  //  - effect handlers of size {effect_handlers_size_}
  //  - trapping instructions data of size {trapping_instructions_size_}
  //  - relocation info of size {reloc_info_size_}
  //  - source positions of size {source_positions_size_}
  //  - inlining positions of size {inlining_positions_size_}
  //  - deopt data of size {deopt_data_size_}
  // Note that effect handlers and trapping instructions come first to ensure
  // alignment.
  std::unique_ptr<const uint8_t[]> meta_data_;
  const uint32_t instructions_size_;
  const uint32_t reloc_info_size_;
  const uint32_t source_positions_size_;
  const uint32_t inlining_positions_size_;
  const uint32_t deopt_data_size_;
  const uint32_t trapping_instructions_size_;
  const int index_;  // The wasm function-index within the module.
  const int constant_pool_offset_;
  const int stack_slots_;
  const int ool_spills_;
  // Number and position of tagged parameters passed to this function via the
  // stack, packed into a single uint32. These values are used by the stack
  // walker (e.g. GC) to find references.
  const uint32_t tagged_parameter_slots_;
  // We care about safepoint data for wasm-to-js functions, since there may be
  // stack/register tagged values for large number conversions.
  const int safepoint_table_offset_;
  const int handler_table_offset_;
  const int code_comments_offset_;
  const int jump_table_info_offset_;
  const int unpadded_binary_size_;
  int trap_handler_index_ = -1;
  const uint32_t effect_handlers_size_;

  const uint16_t flags_;  // Bit field, see below.
  // Bits encoded in {flags_}:
  using KindField = base::BitField16<Kind, 0, 3>;
  using ExecutionTierField = KindField::Next<ExecutionTier, 2>;
  using ForDebuggingField = ExecutionTierField::Next<ForDebugging, 2>;
  using FrameHasFeedbackSlotField = ForDebuggingField::Next<bool, 1>;
  using HasLazySourcePositionsField = FrameHasFeedbackSlotField::Next<bool, 1>;

  // WasmCode is ref counted. Counters are held by:
  //   1) The jump table / code table.
  //   2) {WasmCodeRefScope}s.
  //   3) The set of potentially dead code in the {WasmEngine}.
  // If a decrement of (1) would drop the ref count to 0, that code becomes a
  // candidate for garbage collection. At that point, we add a ref count for (3)
  // *before* decrementing the counter to ensure the code stays alive as long as
  // it's being used. Once the ref count drops to zero (i.e. after being removed
  // from (3) and all (2)), the code object is deleted and the memory for the
  // machine code is freed.
  // The topmost bit is used to indicate that the code is in (3). It is stored
  // in this same field to avoid race conditions between atomic updates to
  // that state and the refcount.
  static constexpr uint32_t kIsDyingMask = 0x8000'0000u;
  std::atomic<uint32_t> ref_count_bitfield_{1};
};

// Return a textual description of the kind.
const char* GetWasmCodeKindAsString(WasmCode::Kind);

// Unpublished code is still tied to the assumptions made when generating this
// code; those will be checked right before publishing.
struct UnpublishedWasmCode {
  std::unique_ptr<WasmCode> code;
  std::unique_ptr<AssumptionsJournal> assumptions;
  bool for_deopt = false;

  static constexpr AssumptionsJournal* kNoAssumptions = nullptr;
};

// Manages the code reservations and allocations of a single {NativeModule} or
// the {WasmImportWrapperCache}.
class WasmCodeAllocator {
 public:
  // The passed {DelayedCounterUpdates} object must outlive the
  // {WasmCodeAllocator}. It's typically a field in the class which also holds
  // the code allocator.
  explicit WasmCodeAllocator(DelayedCounterUpdates*);

  ~WasmCodeAllocator();

  // Call before use, after the {NativeModule} / {WasmImportWrapperCache} is set
  // up completely.
  void Init(VirtualMemory code_space);

  // Call on newly allocated code ranges, to write platform-specific headers.
  void InitializeCodeRange(NativeModule* native_module,
                           base::AddressRegion region);

  size_t committed_code_space() const {
    return committed_code_space_.load(std::memory_order_acquire);
  }
  size_t generated_code_size() const {
    return generated_code_size_.load(std::memory_order_acquire);
  }
  size_t freed_code_size() const {
    return freed_code_size_.load(std::memory_order_acquire);
  }

  // Allocate code space. Returns a valid buffer or fails with OOM (crash).
  // Hold the {NativeModule}'s {allocation_mutex_} when calling this method.
  base::Vector<uint8_t> AllocateForCode(NativeModule*, size_t size);
  // Same, but for wrappers (which are shared across NativeModules).
  base::Vector<uint8_t> AllocateForWrapper(size_t size);

  // Allocate code space within a specific region. Returns a valid buffer or
  // fails with OOM (crash).
  // Hold the {NativeModule}'s {allocation_mutex_} when calling this method.
  base::Vector<uint8_t> AllocateForCodeInRegion(NativeModule*, size_t size,
                                                base::AddressRegion);

  // Free memory pages of all given code objects. Used for wasm code GC.
  // Hold the {NativeModule}'s {allocation_mutex_} when calling this method.
  void FreeCode(base::Vector<WasmCode* const>);

  // Retrieve the number of separately reserved code spaces.
  // Hold the {NativeModule}'s {allocation_mutex_} when calling this method.
  size_t GetNumCodeSpaces() const;

 private:
  //////////////////////////////////////////////////////////////////////////////
  // These fields are protected by the mutex in {NativeModule}.

  // Code space that was reserved and is available for allocations
  // (subset of {owned_code_space_}).
  DisjointAllocationPool free_code_space_;
  // Code space that was allocated before but is dead now. Full
  // pages within this region are discarded. It's still a subset of
  // {owned_code_space_}.
  DisjointAllocationPool freed_code_space_;
  std::vector<VirtualMemory> owned_code_space_;

  // End of fields protected by {mutex_}.
  //////////////////////////////////////////////////////////////////////////////

  std::atomic<size_t> committed_code_space_{0};
  std::atomic<size_t> generated_code_size_{0};
  std::atomic<size_t> freed_code_size_{0};

  DelayedCounterUpdates* counter_updates_;
};

class V8_EXPORT_PRIVATE NativeModule final {
 public:
  static constexpr ManagedTypeId kTypeID = ManagedTypeId::kWasmNativeModule;

#if V8_TARGET_ARCH_X64 || V8_TARGET_ARCH_S390X || V8_TARGET_ARCH_ARM64 || \
    V8_TARGET_ARCH_PPC64 || V8_TARGET_ARCH_LOONG64 ||                     \
    V8_TARGET_ARCH_RISCV64 || V8_TARGET_ARCH_MIPS64
  static constexpr bool kNeedsFarJumpsBetweenCodeSpaces = true;
#else
  static constexpr bool kNeedsFarJumpsBetweenCodeSpaces = false;
#endif

  NativeModule(const NativeModule&) = delete;
  NativeModule& operator=(const NativeModule&) = delete;
  ~NativeModule();

  // Returns the number of lines generated in the disassembly of the whole
  // module.
  // {bytecode_disasm_offsets} maps the bytecode offset of a Wasm instruction
  // into the corresponding line in the disassembler text output.
  uint32_t DisassembleForLcov(
      std::ostream& out, std::vector<int>& function_body_offsets,
      std::map<uint32_t, uint32_t>& bytecode_disasm_offsets);

  // {PublishCode} makes the code available to the system by entering it into
  // the code table and patching the jump table. It returns a raw pointer to the
  // {WasmCode} object in the argument. Ownership is transferred to the
  // {NativeModule}. Returns {nullptr} if the {AssumptionsJournal} in the
  // argument is non-nullptr and contains invalid assumptions.
  // The vector overload uses inline capacity 1 to avoid heap allocation when
  // publishing a single function (e.g. during lazy compilation).
  WasmCode* PublishCode(UnpublishedWasmCode) V8_LIFETIME_BOUND;
  base::SmallVector<WasmCode*, 1> PublishCode(base::Vector<UnpublishedWasmCode>)
      V8_LIFETIME_BOUND;

  // Clears outdated code as necessary when a new instantiation's imports
  // conflict with previously seen well-known imports.
  void UpdateWellKnownImports(base::Vector<WellKnownImport> entries);

  // ReinstallDebugCode does a subset of PublishCode: It installs the code in
  // the code table and patches the jump table. The given code must be debug
  // code (with breakpoints) and must be owned by this {NativeModule} already.
  // This method is used to re-instantiate code that was removed from the code
  // table and jump table via another {PublishCode}.
  void ReinstallDebugCode(WasmCode*);

  struct JumpTablesRef {
    Address jump_table_start = kNullAddress;
    Address far_jump_table_start = kNullAddress;

    bool is_valid() const { return far_jump_table_start != kNullAddress; }
  };

  std::pair<base::Vector<uint8_t>, JumpTablesRef> AllocateForDeserializedCode(
      size_t total_code_size);

  std::unique_ptr<WasmCode> AddDeserializedCode(
      int index, base::Vector<uint8_t> instructions, int stack_slots,
      int ool_spills, uint32_t tagged_parameter_slots,
      int safepoint_table_offset, int handler_table_offset,
      int constant_pool_offset, int code_comments_offset,
      int jump_table_info_offset, int unpadded_binary_size,
      base::Vector<const uint8_t> trapping_instructions_data,
      base::Vector<const uint8_t> reloc_info,
      base::Vector<const uint8_t> source_position_table,
      base::Vector<const uint8_t> inlining_positions,
      base::Vector<const uint8_t> deopt_data, WasmCode::Kind kind,
      ExecutionTier tier,
      base::Vector<const EffectHandlerEntry> effect_handlers);

  // Adds anonymous code for testing purposes. Requires an active
  // {WasmCodeRefScope} and a successful {result} without assumptions.
  WasmCode* AddCodeForTesting(const WasmCompilationResult& result,
                              uint64_t signature_hash) V8_LIFETIME_BOUND;

  // Allocates and initializes the {lazy_compile_table_} and initializes the
  // first jump table with jumps to the {lazy_compile_table_}.
  void InitializeJumpTableForLazyCompilation(uint32_t num_wasm_functions);

  // Initialize/Free the code pointer table handles for defined functions.
  void InitializeCodePointerTableHandles(uint32_t num_wasm_functions);
  void FreeCodePointerTableHandles();

  // Use {UseLazyStubLocked} to setup lazy compilation per function. It will use
  // the existing {WasmCode::kWasmCompileLazy} runtime stub and populate the
  // jump table with trampolines accordingly.
  void UseLazyStubLocked(uint32_t func_index);

  // Creates a snapshot of the current state of the code table, along with the
  // current import statuses that these code objects depend on. This is useful
  // to get a consistent view of the table (e.g. used by the serializer).
  std::pair<std::vector<WasmCode*>, std::vector<WellKnownImport>>
  SnapshotCodeTable() const V8_LIFETIME_BOUND;
  // Creates a snapshot of all {owned_code_}, will transfer new code (if any) to
  // {owned_code_}.
  std::vector<WasmCode*> SnapshotAllOwnedCode() const V8_LIFETIME_BOUND;

  WasmCode* GetCode(uint32_t index) const V8_LIFETIME_BOUND;
  bool HasCode(uint32_t index) const;
  bool HasCodeWithTier(uint32_t index, ExecutionTier tier) const;

  // Protected by {allocation_mutex_}.
  // Does nothing if {source_map_} is already populated.
  void SetWasmSourceMapIfUnset(std::unique_ptr<WasmModuleSourceMap> source_map);
  WasmModuleSourceMap* GetWasmSourceMap() const V8_LIFETIME_BOUND;

  Address jump_table_start() const {
    return main_jump_table_ ? main_jump_table_->instruction_start()
                            : kNullAddress;
  }

  // Get the call target in the jump table previously looked up via
  // {FindJumpTablesForRegionLocked}.
  Address GetNearCallTargetForFunction(uint32_t func_index,
                                       const JumpTablesRef&) const;

  // Get the slot offset in the far jump table that jumps to the given builtin.
  Address GetJumpTableEntryForBuiltin(Builtin builtin,
                                      const JumpTablesRef&) const;

  // Reverse lookup from a given call target (which must be a jump table slot)
  // to a function index.
  uint32_t GetFunctionIndexFromJumpTableSlot(Address slot_address) const;

  using CallIndirectTargetMap = absl::flat_hash_map<WasmCodePointer, uint32_t>;
  CallIndirectTargetMap CreateIndirectCallTargetToFunctionIndexMap() const;

  // Log all owned code in the given isolate, using the given script as the
  // containing script. Use this after transferring the module to a new isolate
  // or when enabling a component that needs all code to be logged (profiler).
  void LogWasmCodes(Isolate*, DirectHandle<Script>);

  CompilationState* compilation_state() const V8_LIFETIME_BOUND {
    return compilation_state_.get();
  }

  uint32_t num_functions() const {
    return module_->num_defined_functions + module_->num_imported_functions;
  }
  uint32_t num_imported_functions() const {
    return module_->num_imported_functions;
  }
  uint32_t num_defined_functions() const {
    return module_->num_defined_functions;
  }
  void set_lazy_compile_frozen(bool frozen) { lazy_compile_frozen_ = frozen; }
  bool lazy_compile_frozen() const { return lazy_compile_frozen_; }
  base::Vector<const uint8_t> wire_bytes() const V8_LIFETIME_BOUND {
    return std::atomic_load(&wire_bytes_)->as_span();
  }
  const WasmModule* module() const V8_LIFETIME_BOUND { return module_.get(); }
  std::shared_ptr<const WasmModule> shared_module() const { return module_; }
  size_t committed_code_space() const {
    return code_allocator_.committed_code_space();
  }
  size_t generated_code_size() const {
    return code_allocator_.generated_code_size();
  }
  size_t liftoff_bailout_count() const {
    return liftoff_bailout_count_.load(std::memory_order_relaxed);
  }

  // Scheduling a repeated task to write out PGO data is only
  // needed once per module, not per instantiation.
  bool ShouldPgoDataBeWritten() {
    return should_pgo_data_be_written_.exchange(false,
                                                std::memory_order_relaxed);
  }

  bool HasWireBytes() const {
    auto wire_bytes = std::atomic_load(&wire_bytes_);
    return wire_bytes && !wire_bytes->empty();
  }
  void SetWireBytes(base::UniqueArray<const uint8_t> wire_bytes);

  void AddLiftoffBailout() {
    liftoff_bailout_count_.fetch_add(1, std::memory_order_relaxed);
  }

  WasmCode* Lookup(Address) const V8_LIFETIME_BOUND;

  WasmEnabledFeatures enabled_features() const { return enabled_features_; }
  const CompileTimeImports& compile_imports() const { return compile_imports_; }

  // Returns the builtin that corresponds to the given address (which
  // must be a far jump table slot). Returns {kNoBuiltinId} on failure.
  Builtin GetBuiltinInJumptableSlot(Address target) const;

  // Sample the current code size of this modules to the given counters.
  void SampleCodeSize(Counters*) const;

  // The vector overload uses inline capacity 1 to avoid heap allocation when
  // compiling a single function (e.g. during lazy compilation).
  V8_WARN_UNUSED_RESULT UnpublishedWasmCode
  AddCompiledCode(WasmCompilationResult&);
  V8_WARN_UNUSED_RESULT base::SmallVector<UnpublishedWasmCode, 1>
      AddCompiledCode(base::Vector<WasmCompilationResult>);

  // Set a new debugging state, but don't trigger any recompilation;
  // recompilation happens lazily.
  void SetDebugState(DebugState);

  // Check whether this modules is in debug state.
  DebugState IsInDebugState() const {
    base::MutexGuard lock(&allocation_mutex_);
    return debug_state_;
  }

  enum class RemoveFilter {
    kRemoveDebugCode,
    kRemoveNonDebugCode,
    kRemoveLiftoffCode,
    kRemoveTurbofanCode,
    kRemoveAllCode,
  };
  // Remove all compiled code based on the `filter` from the {NativeModule} and
  // replace it with {CompileLazy} builtins.
  void RemoveCompiledCode(RemoveFilter filter);

  // Returns the code size of all Liftoff compiled functions.
  size_t SumLiftoffCodeSizeForTesting() const;

  // Free a set of functions of this module. Uncommits whole pages if possible.
  // The given vector must be ordered by the instruction start address, and all
  // {WasmCode} objects must not be used any more.
  // Should only be called via {WasmEngine::FreeDeadCode}, so the engine can do
  // its accounting.
  void FreeCode(base::Vector<WasmCode* const>);

  // Retrieve the number of separately reserved code spaces for this module.
  size_t GetNumberOfCodeSpacesForTesting() const;

  // Check whether there is DebugInfo for this NativeModule.
  bool HasDebugInfo() const;

  // Get or create the debug info for this NativeModule.
  DebugInfo* GetDebugInfo() V8_LIFETIME_BOUND;

  // Get or create the NamesProvider. Requires {HasWireBytes()}.
  NamesProvider* GetNamesProvider() V8_LIFETIME_BOUND;

  std::atomic<uint32_t>* tiering_budget_array() const V8_LIFETIME_BOUND {
    return tiering_budgets_.get();
  }

  // Returns an approximation of current off-heap memory used by this module.
  size_t EstimateCurrentMemoryConsumption() const;
  // Print the current memory consumption estimate to standard output.
  void PrintCurrentMemoryConsumptionEstimate() const;

  bool log_code() const { return log_code_.load(std::memory_order_relaxed); }

  void EnableCodeLogging() { log_code_.store(true, std::memory_order_relaxed); }

  void DisableCodeLogging() {
    log_code_.store(false, std::memory_order_relaxed);
  }

  enum class JumpTableType {
    kJumpTable,
    kFarJumpTable,
    kLazyCompileTable,
  };

  // This function tries to set the fast API call target of function import
  // `index`. If the call target has been set before with a different value,
  // then this function returns false, and this import will be marked as not
  // suitable for well-known imports, i.e. all existing compiled code of the
  // module gets flushed, and future calls to this import will not use fast API
  // calls.
  bool TrySetFastApiCallTarget(int func_index, Address target) {
    Address old_val =
        fast_api_data_[func_index].target.load(std::memory_order_relaxed);
    if (old_val == target) {
      return true;
    }
    if (old_val != kNullAddress) {
      // If already a different target is stored, then there are conflicting
      // targets and fast api calls are not possible. In that case the import
      // will be marked as not suitable for well-known imports, and the
      // `fast_api_target` of this import will never be used anymore in the
      // future.
      return false;
    }
    if (fast_api_data_[func_index].target.compare_exchange_strong(
            old_val, target, std::memory_order_relaxed)) {
      return true;
    }
    // If a concurrent call to `TrySetFastAPICallTarget` set the call target to
    // the same value as this call, we consider also this call successful.
    return old_val == target;
  }

  const std::shared_ptr<FastApiData[]>& fast_api_data() const
      V8_LIFETIME_BOUND {
    return fast_api_data_;
  }

  // Stores the signature of the C++ call target of an imported web API
  // function. The signature got copied from the `FunctionTemplateInfo` object
  // of the web API function into the `signature_storage` of the `WasmModule` so
  // that it stays alive as long as the `WasmModule` exists.
  void set_fast_api_signature(int func_index, const MachineSignature* sig) {
    fast_api_data_[func_index].signature = sig;
  }

  bool has_fast_api_signature(int index) {
    return fast_api_data_[index].signature != nullptr;
  }

  WasmCodePointer GetCodePointerHandle(int index) const;

  const std::shared_ptr<WasmModuleCoverageData>& coverage_data() const {
    return coverage_data_;
  }

  DelayedCounterUpdates* counter_updates() V8_LIFETIME_BOUND {
    return &counter_updates_;
  }

  void RegisterStackEntryWrapper(std::shared_ptr<WasmWrapperHandle> wrapper) {
    base::LockGuard<base::Mutex> guard(stack_wrapper_mutex_);
    stack_entry_wrappers_.insert(std::move(wrapper));
  }

 private:
  friend class WasmCode;
  friend class WasmCodeAllocator;
  friend class WasmCodeManager;
  friend class CodeSpaceWriteScope;

  struct CodeSpaceData {
    base::AddressRegion region;
    WasmCode* jump_table;
    WasmCode* far_jump_table;
  };

  // Private constructor, called via {WasmCodeManager::NewNativeModule()}.
  NativeModule(WasmEnabledFeatures enabled_features,
               WasmDetectedFeatures detected_features,
               CompileTimeImports compile_imports, VirtualMemory code_space,
               std::shared_ptr<const WasmModule> module,
               std::shared_ptr<NativeModule>* shared_this);

  void TryLoadSourceMap(Isolate* isolate);

  std::unique_ptr<WasmCode> AddCodeWithCodeSpace(
      const WasmCompilationResult& result, uint64_t signature_hash,
      base::Vector<uint8_t> code_space, const JumpTablesRef& jump_tables_ref,
      bool register_jit_allocation);

  // Look up the cached source position table for {code} (which must have lazy
  // source positions), or regenerate and cache it.
  base::Vector<const uint8_t> GetOrGenerateLazySourcePositions(
      const WasmCode* code);
  // Called when {code} (which has lazy source positions) dies.
  void RemoveLazySourcePositionsIfPresent(const WasmCode* code);

  WasmCode* CreateEmptyJumpTableLocked(int jump_table_size, JumpTableType type);

  WasmCode* CreateEmptyJumpTableInRegionLocked(int jump_table_size,
                                               base::AddressRegion,
                                               JumpTableType type);

  // Finds the jump tables that should be used for given code region. This
  // information is then passed to {GetNearCallTargetForFunction} and
  // {GetNearRuntimeStubEntry} to avoid the overhead of looking this information
  // up there. Return an empty struct if no suitable jump tables exist.
  JumpTablesRef FindJumpTablesForRegionLocked(base::AddressRegion) const;

  // Hold the {allocation_mutex_} when calling one of these methods.
  // {slot_index} is the index in the defined functions, i.e. function index
  // minus the number of imported functions.
  // The {code_pointer_table_target} will be used to update the code pointer
  // table. It should usually be the same as target, except for jump to the lazy
  // compile table which doesn't have the bti instruction on ARM and is thus not
  // a valid target for indirect branches.
  void PatchJumpTablesLocked(uint32_t slot_index, Address target,
                             Address code_pointer_table_target,
                             uint64_t signature_hash);
  void PatchJumpTableLocked(WritableJumpTablePair& jump_table_pair,
                            const CodeSpaceData&, uint32_t slot_index,
                            Address target);

  // Apply relocations to newly copied code in {dst_code_bytes}.
  // {effect_handlers} is the {EffectHandlerEntry} array in
  // {WasmCode::meta_data_}, needed to resolve and bounds-check
  // {WASM_EFFECT_HANDLER_SLICE} relocations. Does not require
  // {allocation_mutex_}.
  void ApplyRelocations(
      WritableJitAllocation& jit_allocation,
      base::Vector<uint8_t> dst_code_bytes,
      base::Vector<const uint8_t> reloc_info, const CodeDesc& desc,
      const JumpTablesRef& jump_tables,
      base::Vector<const EffectHandlerEntry> effect_handlers) const;

  // Called by the {WasmCodeAllocator} to register a new code space.
  void AddCodeSpaceLocked(base::AddressRegion);

  // Hold the {allocation_mutex_} when calling {PublishCodeLocked}.
  // This takes the code by value because ownership will be transferred to the
  // {NativeModule}. The {AssumptionsJournal} (if provided) will be checked
  // before publishing the code, but should only be deallocated by the caller
  // after releasing the lock, to keep the critical section small. Returns
  // {nullptr} if any assumption in {AssumptionsJournal} was invalidated; the
  // caller must then call {AllowAnotherTopTierJob} after releasing
  // {allocation_mutex_}.
  WasmCode* PublishCodeLocked(std::unique_ptr<WasmCode>, AssumptionsJournal*,
                              bool for_deopt = false);

  // Hold the {allocation_mutex_} (inside a {WasmCodeRefScope} outliving the
  // lock). Unlike {RemoveCompiledCode}, this does not call
  // {AllowAnotherTopTierJobForAllFunctions}; callers removing debug or TurboFan
  // code must do so after releasing {allocation_mutex_}.
  void RemoveCompiledCodeLocked(RemoveFilter filter);

  // Transfer owned code from {new_owned_code_} to {owned_code_}.
  void TransferNewOwnedCodeLocked() const;

  bool should_update_code_table(WasmCode* new_code, WasmCode* prior_code,
                                bool for_deopt) const;

  // -- Fields of {NativeModule} start here.

  // Keep the engine alive as long as this NativeModule is alive. In its
  // destructor, the NativeModule still communicates with the WasmCodeManager,
  // owned by the engine. This fields comes before other fields which also still
  // access the engine (like the code allocator), so that it's destructor runs
  // last.
  OperationsBarrier::Token engine_scope_;

  // Features enabled for this module. We keep a copy of the features that
  // were enabled at the time of the creation of this native module,
  // to be consistent across asynchronous compilations later.
  const WasmEnabledFeatures enabled_features_;

  // Compile-time imports requested for this module.
  const CompileTimeImports compile_imports_;

  // The decoded module, stored in a shared_ptr such that background compile
  // tasks can keep this alive.
  std::shared_ptr<const WasmModule> module_;

  // Wire bytes, held in a shared_ptr so they can be kept alive by the
  // {WireBytesStorage}, held by background compile tasks.
  std::shared_ptr<base::UniqueArray<const uint8_t>> wire_bytes_;

  // The first allocated jump table. Always used by external calls (from JS).
  // Wasm calls might use one of the other jump tables stored in
  // {code_space_data_}.
  WasmCode* main_jump_table_ = nullptr;

  // The first allocated far jump table.
  WasmCode* main_far_jump_table_ = nullptr;

  // Lazy compile stub table, containing entries to jump to the
  // {WasmCompileLazy} builtin, passing the function index.
  WasmCode* lazy_compile_table_ = nullptr;

  // Regenerated source position tables of code with lazy source positions,
  // protected by {lazy_source_positions_mutex_}. Declared before all owners of
  // {WasmCode} objects ({compilation_state_}, {owned_code_},
  // {new_owned_code_}), so that {WasmCode} destructors can remove entries.
  // Values must own a stable out-of-line heap buffer (no inline storage) and
  // must never be overwritten until {~WasmCode()}, so spans returned by
  // {GetOrGenerateLazySourcePositions} remain valid across concurrent rehashes.
  mutable base::Mutex lazy_source_positions_mutex_;
  absl::flat_hash_map<const WasmCode*, base::UniqueArray<uint8_t>>
      lazy_source_positions_;

  // The compilation state keeps track of compilation tasks for this module.
  // Note that its destructor blocks until all tasks are finished/aborted and
  // hence needs to be destructed first when this native module dies.
  std::unique_ptr<CompilationState> compilation_state_;

#ifdef V8_ENABLE_SANDBOX_HARDWARE_SUPPORT
  // Array to handle number of function calls. Allocated inside the sandbox as
  // it is written to from generated code and only contains untrusted data.
  // TODO(427410040): Make this in-sandbox allocated in all configurations.
  std::unique_ptr<std::atomic<uint32_t>[], SandboxFreeDeleter> tiering_budgets_;
#else
  // Array to handle number of function calls.
  std::unique_ptr<std::atomic<uint32_t>[]> tiering_budgets_;
#endif  // V8_ENABLE_SANDBOX_HARDWARE_SUPPORT

  // This mutex protects concurrent calls to {AddCode} and friends.
  mutable base::Mutex allocation_mutex_;

  //////////////////////////////////////////////////////////////////////////////
  // Protected by {allocation_mutex_}:

  // Holds allocated code objects for fast lookup and deletion. For lookup based
  // on pc, the key is the instruction start address of the value. Filled lazily
  // from {new_owned_code_} (below).
  mutable std::map<Address, std::unique_ptr<WasmCode>> owned_code_;

  // Holds owned code which is not inserted into {owned_code_} yet. It will be
  // inserted on demand. This has much better performance than inserting
  // individual code objects.
  mutable std::vector<std::unique_ptr<WasmCode>> new_owned_code_;

  // Table of the latest code object per function, updated on initial
  // compilation and tier up. The number of entries is
  // {WasmModule::num_defined_functions}, i.e. there are no entries for
  // imported functions.
  std::unique_ptr<WasmCode*[]> code_table_;

  // CodePointerTable handles for all defined functions. The entries are
  // initialized to point to the lazy compile table and will later be updated to
  // point to the compiled code.
  std::unique_ptr<WasmCodePointer[]> code_pointer_handles_;
  // The size will usually be num_defined_functions, except that we sometimes
  // allocate larger arrays for testing.
  size_t code_pointer_handles_size_ = 0;

  // Data (especially jump table) per code space.
  std::vector<CodeSpaceData> code_space_data_;

  // Debug information for this module. You only need to hold the allocation
  // mutex while getting the {DebugInfo} pointer, or initializing this field.
  // Further accesses to the {DebugInfo} do not need to be protected by the
  // mutex.
  std::unique_ptr<DebugInfo> debug_info_;

  std::unique_ptr<WasmModuleSourceMap> source_map_;

  std::unique_ptr<NamesProvider> names_provider_;

  // {WasmCodeAllocator} manages all code reservations and allocations for this
  // {NativeModule}. It must be declared after {owned_code_} so that its
  // destructor runs before {owned_code_}, removing memory ranges from the
  // global {WasmCodeManager::lookup_map_} before code objects are freed.
  WasmCodeAllocator code_allocator_;

  DebugState debug_state_ = kNotDebugging;

  // End of fields protected by {allocation_mutex_}.
  //////////////////////////////////////////////////////////////////////////////

  bool lazy_compile_frozen_ = false;
  std::atomic<size_t> liftoff_bailout_count_{0};

  // Whether the next instantiation should trigger repeated output of PGO data
  // (if --wasm-pgo-to-file is enabled).
  std::atomic<bool> should_pgo_data_be_written_{true};

  // A lock-free quick-access flag to indicate whether code for this
  // NativeModule might need to be logged in any isolate. This is updated by the
  // {WasmEngine}, which keeps the source of truth. After checking this flag,
  // you would typically call into {WasmEngine::LogCode} which then checks
  // (under a mutex) which isolate needs logging.
  std::atomic<bool> log_code_{false};

  std::shared_ptr<FastApiData[]> fast_api_data_;

  std::shared_ptr<WasmModuleCoverageData> coverage_data_;

  // The native module does not belong to an isolate, so we cannot immediately
  // update counters in an isolate. Store them here instead and publish them the
  // next time we get hold of an isolate.
  DelayedCounterUpdates counter_updates_;

  // The stack wrappers are compiled lazily and shared across modules, but the
  // cache itself only holds weak pointers. Keep strong pointers in the module
  // to keep them alive.
  mutable base::Mutex stack_wrapper_mutex_;
  std::unordered_set<std::shared_ptr<WasmWrapperHandle>> stack_entry_wrappers_;
};

class V8_EXPORT_PRIVATE WasmCodeManager final {
 public:
  WasmCodeManager();
  WasmCodeManager(const WasmCodeManager&) = delete;
  WasmCodeManager& operator=(const WasmCodeManager&) = delete;

  ~WasmCodeManager();

#if defined(V8_OS_WIN64)
  static bool CanRegisterUnwindInfoForNonABICompliantCodeRange();
#endif  // V8_OS_WIN64

  // Returns the NativeModule that contains the given address. Note that the
  // returned pointer is borrowed and not reference-counted. Callers MUST ensure
  // that the target NativeModule is kept alive (e.g. by an active call stack,
  // owning pointer, or WasmCodeRefScope).
  NativeModule* LookupNativeModule(Address pc) const;
  // Returns the Wasm code that contains the given address. The result is cached
  // in the given isolate's lookup cache. Note that the returned pointer is
  // borrowed and not reference-counted. The {isolate} must not be nullptr.
  WasmCode* LookupCode(Isolate* isolate, Address pc) const;
  // Non-cached version of LookupCode for contexts where no Isolate is available
  // (e.g., in the disassembler). The caller must have an active
  // WasmCodeRefScope. Returns a borrowed pointer.
  WasmCode* LookupCode(Address pc) const;
  // The referenced {SafepointEntry} is owned by the cache. The next call
  // to this function must be assumed to invalidate the reference.
  std::pair<WasmCode*, SafepointEntry&> LookupCodeAndSafepoint(Isolate* isolate,
                                                               Address pc);
  void FlushCodeLookupCache(Isolate* isolate);
  size_t committed_code_space() const {
    return total_committed_code_space_.load();
  }

  // Estimate the needed code space for a Liftoff function based on the size of
  // the function body (wasm byte code).
  static size_t EstimateLiftoffCodeSize(int body_size);
  // Estimate the needed code space from a completely decoded module.
  static size_t EstimateNativeModuleCodeSize(const WasmModule*);
  // Estimate the needed code space from the number of functions and total code
  // section length.
  static size_t EstimateNativeModuleCodeSize(int num_functions,
                                             size_t code_section_length);
  // Estimate the size of metadata needed for the NativeModule, excluding
  // generated code. This data is stored on the C++ heap.
  static size_t EstimateNativeModuleMetaDataSize(const WasmModule*);

  // Returns true if there is hardware support for PKU. Use
  // {MemoryProtectionKeysEnabled} to also check if PKU usage is enabled via
  // flags.
  static bool HasMemoryProtectionKeySupport();

  // Returns true if PKU should be used.
  static bool MemoryProtectionKeysEnabled();

  // Returns {true} if the memory protection key is write-enabled for the
  // current thread.
  // Can only be called if {HasMemoryProtectionKeySupport()} is {true}.
  static bool MemoryProtectionKeyWritable();

 private:
  friend class WasmCodeAllocator;
  friend class WasmCodeLookupCache;
  friend class WasmEngine;
  template <typename CacheKey>
  friend class WasmWrapperCache;

  std::shared_ptr<NativeModule> NewNativeModule(
      WasmEnabledFeatures enabled_features,
      WasmDetectedFeatures detected_features,
      CompileTimeImports compile_imports, size_t code_size_estimate,
      std::shared_ptr<const WasmModule> module);

  V8_WARN_UNUSED_RESULT VirtualMemory TryAllocate(size_t size);
  void Commit(base::AddressRegion);
  void Decommit(base::AddressRegion);

  void FreeNativeModule(base::Vector<VirtualMemory> owned_code,
                        size_t committed_size);

  void AssignRange(base::AddressRegion, NativeModule*);

  // Monotonically increasing epoch bumped in `TryAllocate` whenever a new Wasm
  // code space is reserved.
  uint64_t code_space_epoch() const {
    return code_space_epoch_.load(std::memory_order_relaxed);
  }

  const size_t max_committed_code_space_;

  std::atomic<size_t> total_committed_code_space_{0};
  // If the committed code space exceeds {critical_committed_code_space_}, then
  // we trigger a GC before creating the next module. This value is set to the
  // currently committed space plus 50% of the available code space on creation
  // and updated after each GC.
  std::atomic<size_t> critical_committed_code_space_;

  mutable base::Mutex native_modules_mutex_;

  //////////////////////////////////////////////////////////////////////////////
  // Protected by {native_modules_mutex_}:

  std::map<Address, std::pair<Address, NativeModule*>> lookup_map_;

  // End of fields protected by {native_modules_mutex_}.
  //////////////////////////////////////////////////////////////////////////////

  // We remember the end address of the last allocated code space and use that
  // as a hint for the next code space. As the WasmCodeManager is shared by the
  // whole process this ensures that Wasm code spaces are allocated next to each
  // other with a high likelyhood. This improves the performance of cross-module
  // calls as the branch predictor can only predict indirect call targets within
  // a certain range around the call instruction.
  std::atomic<Address> next_code_space_hint_;

  // Bumped in `TryAllocate` whenever a new Wasm code space is reserved.
  // Keep as the last member so cache-line alignment and tail padding isolate it
  // from adjacent fields in `WasmCodeManager` and `GlobalWasmState`.
  alignas(PROCESSOR_CACHE_LINE_SIZE) std::atomic<uint64_t> code_space_epoch_{0};
};

// {WasmCodeRefScope}s form a perfect stack. New {WasmCode} pointers generated
// by e.g. creating new code or looking up code by its address are added to the
// top-most {WasmCodeRefScope}.
class V8_EXPORT_PRIVATE V8_NODISCARD WasmCodeRefScope {
 public:
  WasmCodeRefScope();
  WasmCodeRefScope(const WasmCodeRefScope&) = delete;
  WasmCodeRefScope& operator=(const WasmCodeRefScope&) = delete;
  ~WasmCodeRefScope();

  // Register a {WasmCode} reference in the current {WasmCodeRefScope}. Fails if
  // there is no current scope.
  static void AddRef(WasmCode*);
  // Same, but conditional:
  // - if the {code} is marked as dying, do nothing, return nullptr.
  // - otherwise add a ref and return {code}.
  static WasmCode* AddRefIfNotDying(WasmCode* code);

 private:
  WasmCodeRefScope* const previous_scope_;
  std::vector<WasmCode*> code_ptrs_;
};

class WasmCodeLookupCache final {
  friend WasmCodeManager;

 public:
  WasmCodeLookupCache() { Flush(); }

  WasmCodeLookupCache(const WasmCodeLookupCache&) = delete;
  WasmCodeLookupCache& operator=(const WasmCodeLookupCache&) = delete;

 private:
  struct CacheEntry {
    std::atomic<Address> pc;
    wasm::WasmCode* code;
    SafepointEntry safepoint_entry;
    CacheEntry() : safepoint_entry() {}
  };

  void Flush();
  CacheEntry* GetCacheEntry(const WasmCodeManager* code_manager, Address pc);

  static const int kWasmCodeLookupCacheSize = 1024;
  // `WasmCodeManager::code_space_epoch_` for which `cache_` is valid. Placed
  // before `cache_` for compact offset addressing. Non-atomic: only accessed by
  // the thread executing or stack-walking this isolate (including a shared-heap
  // GC thread at a global safepoint); never touched by concurrent `Flush()`.
  uint64_t code_space_epoch_ = 0;
  CacheEntry cache_[kWasmCodeLookupCacheSize];
};

}  // namespace wasm
}  // namespace internal
}  // namespace v8

#endif  // V8_WASM_WASM_CODE_MANAGER_H_
