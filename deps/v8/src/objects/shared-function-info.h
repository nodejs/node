// Copyright 2017 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_OBJECTS_SHARED_FUNCTION_INFO_H_
#define V8_OBJECTS_SHARED_FUNCTION_INFO_H_

#include <memory>
#include <optional>

#include "src/base/bit-field.h"
#include "src/base/macros.h"
#include "src/base/strong-alias.h"
#include "src/builtins/builtins.h"
#include "src/codegen/bailout-reason.h"
#include "src/common/globals.h"
#include "src/objects/bit-field-group.h"
#include "src/objects/compressed-slots.h"
#include "src/objects/function-kind.h"
#include "src/objects/function-syntax-kind.h"
#include "src/objects/name.h"
#include "src/objects/objects-body-descriptors.h"
#include "src/objects/objects.h"
#include "src/objects/script.h"
#include "src/objects/slots.h"
#include "src/objects/smi.h"
#include "src/objects/struct.h"
#include "src/objects/tagged-field.h"
#include "src/objects/trusted-object.h"
#include "src/roots/roots.h"
#include "testing/gtest/include/gtest/gtest_prod.h"  // nogncheck

// Has to be the last include (doesn't have include guards):
#include "src/objects/object-macros.h"

namespace v8::internal {

class BytecodeArray;
class CoverageInfo;
class DebugInfo;
class IsCompiledScope;
template <typename>
class Signature;
class WasmFunctionData;
class WasmCapiFunctionData;
class WasmExportedFunctionData;
class WasmResumeData;

#if V8_ENABLE_WEBASSEMBLY
namespace wasm {
class CanonicalValueType;
struct WasmModule;
class ValueType;
}  // namespace wasm
#endif

// Defines whether the source positions should be created during function
// compilation.
using CreateSourcePositions =
    base::StrongAlias<struct CreateSourcePositionsTag, bool>;

// Data collected by the pre-parser storing information about scopes and inner
// functions.
//
// PreparseData Layout:
// +-------------------------------+
// | data_length | children_length |
// +-------------------------------+
// | Scope Byte Data ...           |
// | ...                           |
// +-------------------------------+
// | [Padding]                     |
// +-------------------------------+
// | Inner PreparseData 1          |
// +-------------------------------+
// | ...                           |
// +-------------------------------+
// | Inner PreparseData N          |
// +-------------------------------+
V8_OBJECT class PreparseData : public HeapObject {
 public:
  inline PreparseData(const AllocationWitness& witness, int data_length,
                      int children_length);

  int32_t data_length() const { return data_length_; }

  int32_t children_length() const { return children_length_; }

  inline uint8_t get(int index) const;
  inline void set(int index, uint8_t value);
  inline void copy_in(int index, const uint8_t* buffer, int length);

  inline Tagged<PreparseData> get_child(int index) const;
  inline void set_child(int index, Tagged<PreparseData> value,
                        WriteBarrierMode mode = UPDATE_WRITE_BARRIER);

  // Clear uninitialized padding space.
  inline void clear_padding();

  DECL_PRINTER(PreparseData)
  DECL_VERIFIER(PreparseData)

  class BodyDescriptor;

  static inline int SizeFor(int data_length, int children_length);

 private:
  friend class TorqueGeneratedPreparseDataAsserts;
  template <typename Impl>
  friend class FactoryBase;

  static int ChildrenOffsetInData(int data_length) {
    return RoundUp(data_length * kByteSize, kTaggedSize);
  }

  uint8_t* data() { return reinterpret_cast<uint8_t*>(data_and_children()); }
  const uint8_t* data() const {
    return reinterpret_cast<const uint8_t*>(data_and_children());
  }
  TaggedMember<PreparseData>* children() {
    return reinterpret_cast<TaggedMember<PreparseData>*>(
        &data_and_children()[ChildrenOffsetInData(data_length())]);
  }
  const TaggedMember<PreparseData>* children() const {
    return reinterpret_cast<const TaggedMember<PreparseData>*>(
        &data_and_children()[ChildrenOffsetInData(data_length())]);
  }

  inline int children_start_offset() const;

  const int32_t data_length_;
  const int32_t children_length_;
  V8_TQ_NO_TAIL;
  FLEXIBLE_ARRAY_MEMBER(char, data_and_children);
} V8_OBJECT_END;

static_assert(IsAligned(OFFSET_OF_DATA_START(PreparseData),
                        alignof(TaggedMember<PreparseData>)));

// Abstract class representing extra data for an uncompiled function, which is
// not stored in the SharedFunctionInfo.
V8_OBJECT class UncompiledData : public ExposedTrustedObject {
  V8_IT_ABSTRACT;

 public:
  inline Tagged<String> inferred_name() const;
  inline void set_inferred_name(Tagged<String> value,
                                WriteBarrierMode mode = UPDATE_WRITE_BARRIER);

  inline int32_t start_position() const { return start_position_; }
  inline void set_start_position(int32_t value) { start_position_ = value; }

  inline int32_t end_position() const { return end_position_; }
  inline void set_end_position(int32_t value) { end_position_ = value; }

  inline void InitAfterBytecodeFlush(
      Isolate* isolate, Tagged<String> inferred_name, int start_position,
      int end_position,
      std::function<void(Tagged<HeapObject> object, ObjectSlot slot,
                         Tagged<HeapObject> target)>
          gc_notify_updated_slot);

  DECL_VERIFIER(UncompiledData)

  friend class Torque;
  friend struct OffsetsForDebug;

  TaggedMember<String> inferred_name_;
  int32_t start_position_;
  int32_t end_position_;
} V8_OBJECT_END;

// Class representing data for an uncompiled function that does not have any
// data from the pre-parser, either because it's a leaf function or because the
// pre-parser bailed out.
V8_OBJECT class UncompiledDataWithoutPreparseData : public UncompiledData {
  V8_IT_OWN_TYPE;

 public:
  DECL_PRINTER(UncompiledDataWithoutPreparseData)
  DECL_VERIFIER(UncompiledDataWithoutPreparseData)

  class BodyDescriptor;
} V8_OBJECT_END;

// Class representing data for an uncompiled function that has pre-parsed scope
// data.
V8_OBJECT class UncompiledDataWithPreparseData : public UncompiledData {
  V8_IT_OWN_TYPE;

 public:
  inline Tagged<PreparseData> preparse_data() const;
  inline void set_preparse_data(Tagged<PreparseData> value,
                                WriteBarrierMode mode = UPDATE_WRITE_BARRIER);

  DECL_PRINTER(UncompiledDataWithPreparseData)
  DECL_VERIFIER(UncompiledDataWithPreparseData)

  class BodyDescriptor;

  TaggedMember<PreparseData> preparse_data_;
} V8_OBJECT_END;

// Class representing data for an uncompiled function that does not have any
// data from the pre-parser, either because it's a leaf function or because the
// pre-parser bailed out, but has a job pointer.
V8_OBJECT class UncompiledDataWithoutPreparseDataWithJob
    : public UncompiledDataWithoutPreparseData {
 public:
  inline Address job() const { return job_; }
  inline void set_job(Address value) { job_ = value; }

  DECL_PRINTER(UncompiledDataWithoutPreparseDataWithJob)
  DECL_VERIFIER(UncompiledDataWithoutPreparseDataWithJob)

  class BodyDescriptor;

  Address job_;
} V8_OBJECT_END;

// Class representing data for an uncompiled function that has pre-parsed scope
// data and a job pointer.
V8_OBJECT class UncompiledDataWithPreparseDataAndJob
    : public UncompiledDataWithPreparseData {
 public:
  inline Address job() const { return job_; }
  inline void set_job(Address value) { job_ = value; }

  DECL_PRINTER(UncompiledDataWithPreparseDataAndJob)
  DECL_VERIFIER(UncompiledDataWithPreparseDataAndJob)

  class BodyDescriptor;

  Address job_;
} V8_OBJECT_END;

V8_OBJECT class InterpreterData : public ExposedTrustedObject {
 public:
  inline Tagged<BytecodeArray> bytecode_array() const;
  inline void set_bytecode_array(Tagged<BytecodeArray> value,
                                 WriteBarrierMode mode = UPDATE_WRITE_BARRIER);
  inline bool has_bytecode_array() const;
  inline void clear_bytecode_array();

  inline Tagged<Code> interpreter_trampoline() const;
  inline void set_interpreter_trampoline(
      Tagged<Code> value, WriteBarrierMode mode = UPDATE_WRITE_BARRIER);
  inline bool has_interpreter_trampoline() const;
  inline void clear_interpreter_trampoline();

  DECL_VERIFIER(InterpreterData)
  DECL_PRINTER(InterpreterData)

  class BodyDescriptor;

 private:
  friend class TorqueGeneratedInterpreterDataAsserts;
  friend class MacroAssembler;
  friend class CodeStubAssembler;

  ProtectedTaggedMember<BytecodeArray> bytecode_array_;
  ProtectedTaggedMember<Code> interpreter_trampoline_;
} V8_OBJECT_END;

using NameOrScopeInfoT = UnionOf<Smi, String, ScopeInfo>;

// SharedFunctionInfo describes the JSFunction information that can be
// shared by multiple instances of the function.
V8_OBJECT class SharedFunctionInfo : public HeapObject {
 public:
  struct Flags : BitFieldGroup<Flags, uint32_t> {
    using BitFieldGroup::BitFieldGroup;

    using FunctionKindBits = base::BitField<FunctionKind, 0, 5, uint32_t>;
    using IsNativeBit = FunctionKindBits::Next<bool, 1>;
    using IsStrictBit = IsNativeBit::Next<bool, 1>;
    using FunctionSyntaxKindBits = IsStrictBit::Next<FunctionSyntaxKind, 3>;
    using IsClassConstructorBit = FunctionSyntaxKindBits::Next<bool, 1>;
    using HasDuplicateParametersBit = IsClassConstructorBit::Next<bool, 1>;
    using AllowLazyCompilationBit = HasDuplicateParametersBit::Next<bool, 1>;
    using FunctionMapIndexBits = AllowLazyCompilationBit::Next<uint32_t, 5>;
    using DisabledOptimizationReasonBits =
        FunctionMapIndexBits::Next<BailoutReason, 4>;
    using RequiresInstanceMembersInitializerBit =
        DisabledOptimizationReasonBits::Next<bool, 1>;
    using ConstructAsBuiltinBit =
        RequiresInstanceMembersInitializerBit::Next<bool, 1>;
    using NameShouldPrintAsAnonymousBit = ConstructAsBuiltinBit::Next<bool, 1>;
    using HasReportedBinaryCoverageBit =
        NameShouldPrintAsAnonymousBit::Next<bool, 1>;
    using IsTopLevelBit = HasReportedBinaryCoverageBit::Next<bool, 1>;
    using PropertiesAreFinalBit = IsTopLevelBit::Next<bool, 1>;
    using PrivateNameLookupSkipsOuterClassBit =
        PropertiesAreFinalBit::Next<bool, 1>;
    using IsHoistedInContextBit =
        PrivateNameLookupSkipsOuterClassBit::Next<bool, 1>;
    using ClassInitializerAllowsAwaitBit = IsHoistedInContextBit::Next<bool, 1>;

    BIT_FIELD_GROUP_ACCESSORS(function_kind, FunctionKindBits)
    BIT_FIELD_GROUP_ACCESSORS(is_native, IsNativeBit)
    BIT_FIELD_GROUP_ACCESSORS(is_strict, IsStrictBit)
    BIT_FIELD_GROUP_ACCESSORS(function_syntax_kind, FunctionSyntaxKindBits)
    BIT_FIELD_GROUP_ACCESSORS(is_class_constructor, IsClassConstructorBit)
    BIT_FIELD_GROUP_ACCESSORS(has_duplicate_parameters,
                              HasDuplicateParametersBit)
    BIT_FIELD_GROUP_ACCESSORS(allow_lazy_compilation, AllowLazyCompilationBit)
    BIT_FIELD_GROUP_ACCESSORS(function_map_index, FunctionMapIndexBits)
    BIT_FIELD_GROUP_ACCESSORS(disabled_optimization_reason,
                              DisabledOptimizationReasonBits)
    BIT_FIELD_GROUP_ACCESSORS(requires_instance_members_initializer,
                              RequiresInstanceMembersInitializerBit)
    BIT_FIELD_GROUP_ACCESSORS(construct_as_builtin, ConstructAsBuiltinBit)
    BIT_FIELD_GROUP_ACCESSORS(name_should_print_as_anonymous,
                              NameShouldPrintAsAnonymousBit)
    BIT_FIELD_GROUP_ACCESSORS(has_reported_binary_coverage,
                              HasReportedBinaryCoverageBit)
    BIT_FIELD_GROUP_ACCESSORS(is_top_level, IsTopLevelBit)
    BIT_FIELD_GROUP_ACCESSORS(properties_are_final, PropertiesAreFinalBit)
    BIT_FIELD_GROUP_ACCESSORS(private_name_lookup_skips_outer_class,
                              PrivateNameLookupSkipsOuterClassBit)
    BIT_FIELD_GROUP_ACCESSORS(is_hoisted_in_context, IsHoistedInContextBit)
    BIT_FIELD_GROUP_ACCESSORS(class_initializer_allows_await,
                              ClassInitializerAllowsAwaitBit)
  };

  struct Flags2 : BitFieldGroup<Flags2, uint8_t> {
    using BitFieldGroup::BitFieldGroup;

    using ClassScopeHasPrivateBrandBit = base::BitField<bool, 0, 1, uint8_t>;
    using HasStaticPrivateMethodsOrAccessorsBit =
        ClassScopeHasPrivateBrandBit::Next<bool, 1>;
    using IsSparkplugCompilingBit =
        HasStaticPrivateMethodsOrAccessorsBit::Next<bool, 1>;
    using MaglevCompilationFailedBit = IsSparkplugCompilingBit::Next<bool, 1>;
    using CachedTieringDecisionBits =
        MaglevCompilationFailedBit::Next<CachedTieringDecision, 3>;
    using FunctionContextIndependentCompiledBit =
        CachedTieringDecisionBits::Next<bool, 1>;

    BIT_FIELD_GROUP_ACCESSORS(class_scope_has_private_brand,
                              ClassScopeHasPrivateBrandBit)
    BIT_FIELD_GROUP_ACCESSORS(has_static_private_methods_or_accessors,
                              HasStaticPrivateMethodsOrAccessorsBit)
    BIT_FIELD_GROUP_ACCESSORS(is_sparkplug_compiling, IsSparkplugCompilingBit)
    BIT_FIELD_GROUP_ACCESSORS(maglev_compilation_failed,
                              MaglevCompilationFailedBit)
    BIT_FIELD_GROUP_ACCESSORS(cached_tiering_decision,
                              CachedTieringDecisionBits)
    BIT_FIELD_GROUP_ACCESSORS(function_context_independent_compiled,
                              FunctionContextIndependentCompiledBit)
  };

  // Primitive header accessors (equivalents of the previously Torque-
  // generated inline getters/setters). Kept in the same order as the
  // field declarations. Other accessors are declared further below with
  // the existing DECL_* macros.
  inline Tagged<Object> untrusted_function_data() const;
  inline void set_untrusted_function_data(
      Tagged<Object> value, WriteBarrierMode mode = UPDATE_WRITE_BARRIER);

  inline Tagged<UnionOf<ScopeInfo, FeedbackMetadata, TheHole>>
  outer_scope_info_or_feedback_metadata() const;
  inline void set_outer_scope_info_or_feedback_metadata(
      Tagged<UnionOf<ScopeInfo, FeedbackMetadata, TheHole>> value,
      WriteBarrierMode mode = UPDATE_WRITE_BARRIER);

  inline uint16_t length() const;
  inline void set_length(uint16_t value);

  inline uint16_t formal_parameter_count() const;
  inline void set_formal_parameter_count(uint16_t value);

  inline uint16_t function_token_offset() const;
  inline void set_function_token_offset(uint16_t value);

  inline uint8_t expected_nof_properties() const;
  inline void set_expected_nof_properties(uint8_t value);

  inline int32_t unique_id() const;
  inline void set_unique_id(int32_t value);

  // [feedback_slot]: ClosureFeedbackCellArray slot index in the enclosing
  // function for closures assigned in a consecutive prototype assignment
  // sequence (SetPrototypeProperties), used for lazy closure instantiation
  // (see InstantiateLazyClosureGetter). Stored shifted by +1 in feedback_slot_
  // so kNoFeedbackSlot (0) means unset.
  static constexpr uint16_t kNoFeedbackSlot = 0;
  static constexpr int kMaxFeedbackSlot = kMaxUInt16 - 1;

  // Returns true if a prototype closure feedback slot was assigned at compile
  // time.
  inline bool has_feedback_slot() const;
  // Returns the 0-based ClosureFeedbackCellArray slot index. Requires
  // has_feedback_slot().
  inline uint16_t feedback_slot() const;

  // Initializes the SharedFunctionInfo after allocation. Leaves the
  // SharedFunctionInfo in a state where it is safe for the GC to visit it.
  //
  // Important: These constructors MUST not allocate.
  SharedFunctionInfo(const AllocationWitness& witness, int unique_id);
  SharedFunctionInfo(const AllocationWitness& witness,
                     Tagged<SharedFunctionInfo> other, int unique_id,
                     IsolateForSandbox isolate);

  V8_EXPORT_PRIVATE static constexpr Tagged<Smi> const kNoSharedNameSentinel =
      Smi::zero();

  // [name]: Returns shared name if it exists or an empty string otherwise.
  inline Tagged<String> Name() const;
  inline void SetName(Tagged<String> name);

  // For wrapped functions (created via ScriptCompiler::CompileFunction),
  // returns the number of outer WITH_SCOPE context extensions in the outer
  // ScopeInfo chain.
  inline uint32_t context_extension_count() const;

  // Get the code object which represents the execution of this function.
  V8_EXPORT_PRIVATE Tagged<Code> GetCode(Isolate* isolate) const;

  // Get the abstract code associated with the function, which will either be
  // a Code object or a BytecodeArray.
  inline Tagged<AbstractCode> abstract_code(Isolate* isolate);

  // Set up the link between shared function info and the script. The shared
  // function info is added to the list on the script.
  V8_EXPORT_PRIVATE void SetScript(IsolateForSandbox isolate,
                                   ReadOnlyRoots roots,
                                   Tagged<HeapObject> script_object,
                                   int function_literal_id,
                                   bool reset_preparsed_scope_data = true);

  // Copy compiled data from another SharedFunctionInfo onto `this`, preserving
  // `script_` and `unique_id_`. Immutable identity fields (`length_`,
  // `formal_parameter_count_`, `function_token_offset_`, and
  // `function_literal_id_`) must already match. Never mutates `other` itself
  // (since `CloneSharedFunctionInfo` calls `CopyFrom` off-thread with live
  // main-thread `other`); when `this` has an inline `v8::Function::SetName`
  // and `other` has a non-RO `ScopeInfo`, propagates the inline name onto
  // `other`'s `ScopeInfo::FunctionName` and recomputes `this`'s
  // `function_map_index`. Used when cloning SFIs or installing merged or
  // background-compiled data onto an existing main-thread SharedFunctionInfo.
  V8_EXPORT_PRIVATE void CopyFrom(Tagged<SharedFunctionInfo> other,
                                  IsolateForSandbox isolate);

  // Layout description of the optimized code map.
  static const int kEntriesStart = 0;
  static const int kContextOffset = 0;
  static const int kCachedCodeOffset = 1;
  static const int kEntryLength = 2;
  static const int kInitialLength = kEntriesStart + kEntryLength;

  static const int kNotFound = -1;

  static constexpr int kAgeSize = sizeof(uint16_t);
  static constexpr uint16_t kMaxAge = UINT16_MAX;

  inline bool HasScopeInfo() const;
  inline bool HasScopeInfo(AcquireLoadTag tag) const;
  DECL_ACQUIRE_GETTER(scope_info, Tagged<ScopeInfo>)
  // Deprecated, use the ACQUIRE version instead.
  DECL_GETTER(scope_info, Tagged<ScopeInfo>)
  // Slow but safe:
  inline Tagged<ScopeInfo> EarlyScopeInfo(AcquireLoadTag tag);

  // Set scope_info without moving the existing name onto the ScopeInfo.
  inline void set_raw_scope_info(Tagged<ScopeInfo> scope_info,
                                 WriteBarrierMode mode = UPDATE_WRITE_BARRIER);

  // Controls whether `ReuseScopeInfo` backfills unset sentinel/undefined name
  // slots on `scope_info`. Only safe when no live SFI already owns
  // `scope_info` (e.g. a ScopeInfo leaked via a child SFI's `outer_scope_info`
  // from an aborted parallel compile); when an existing SFI owns `scope_info`,
  // mutating `FunctionName` would desync that SFI's `function_map_index`.
  using BackfillUnsetNames =
      base::StrongAlias<struct BackfillUnsetNamesTag, bool>;

  // Attach an existing ScopeInfo without overwriting already-initialized name
  // slots (optionally backfilling unset sentinel/undefined slots when no live
  // SFI owns `scope_info`), and update function_map_index to match the
  // ScopeInfo's shared name. `BackfillUnsetNames{true}` must only be used on
  // the main thread inside `DisallowGarbageCollection`.
  inline void ReuseScopeInfo(Tagged<ScopeInfo> scope_info,
                             BackfillUnsetNames backfill_unset_names,
                             WriteBarrierMode mode = UPDATE_WRITE_BARRIER);

  // Detach compiled data, outer scope/feedback metadata, and ScopeInfo from a
  // discarded new-script SFI (e.g. a deserialized or streamed SFI not published
  // into the cached Script) so it neither shares a BytecodeArray with the
  // surviving SFI (which GC bytecode flushing would morph in place using
  // missing source positions) nor shares a live ScopeInfo whose FunctionName
  // mutations could desync function_map_index before GC sweeps it.
  inline void ClearOnDiscard();

  inline void SetScopeInfo(Tagged<ScopeInfo> scope_info,
                           WriteBarrierMode mode = UPDATE_WRITE_BARRIER);

  inline bool is_script() const;
  inline bool needs_script_context() const;

  // End position of this function in the script source.
  V8_EXPORT_PRIVATE int EndPosition() const;

  // Start position of this function in the script source.
  V8_EXPORT_PRIVATE int StartPosition() const;

  // [outer scope info | feedback metadata] Shared storage for outer scope info
  // (on uncompiled functions) and feedback metadata (on compiled functions).
  DECL_ACCESSORS(raw_outer_scope_info_or_feedback_metadata,
                 Tagged<UnionOf<ScopeInfo, FeedbackMetadata, TheHole>>)
  DECL_ACQUIRE_GETTER(raw_outer_scope_info_or_feedback_metadata,
                      Tagged<UnionOf<ScopeInfo, FeedbackMetadata, TheHole>>)
  // Get the outer scope info whether this function is compiled or not.
  inline bool HasOuterScopeInfo() const;
  inline Tagged<ScopeInfo> GetOuterScopeInfo() const;
  enum class MergeScopeInfoKind {
    kOwn,
    kOuter,
    kEmpty,
  };
  // Concurrently-safe read of the own ScopeInfo (setting `*kind` to kOwn) or
  // outer ScopeInfo (if uncompiled without own ScopeInfo, setting `*kind` to
  // kOuter) for background merging. Re-reads and returns the newly installed
  // own ScopeInfo if a concurrent compile overwrites raw outer scope info with
  // FeedbackMetadata, and returns empty_scope_info (setting `*kind` to kEmpty)
  // only if neither is present.
  inline Tagged<ScopeInfo> TryGetScopeInfoForMerge(
      MergeScopeInfoKind* kind) const;

  // [feedback metadata] Metadata template for feedback vectors of instances of
  // this function.
  inline bool HasFeedbackMetadata() const;
  inline bool HasFeedbackMetadata(AcquireLoadTag tag) const;
  DECL_GETTER(feedback_metadata, Tagged<FeedbackMetadata>)
  DECL_RELEASE_ACQUIRE_ACCESSORS(feedback_metadata, Tagged<FeedbackMetadata>)

  // Returns if this function has been compiled yet. Note: with bytecode
  // flushing, any GC after this call is made could cause the function
  // to become uncompiled. If you need to ensure the function remains compiled
  // for some period of time, use IsCompiledScope instead.
  inline bool is_compiled() const;

  // Returns an IsCompiledScope which reports whether the function is compiled,
  // and if compiled, will avoid the function becoming uncompiled while it is
  // held.
  template <typename IsolateT>
  inline IsCompiledScope is_compiled_scope(IsolateT* isolate) const;

  // [internal formal parameter count]: The declared number of parameters.
  // For subclass constructors, also includes new.target.
  //
  // NOTE: SharedFunctionInfo objects are located inside the sandbox, so an
  // attacker able to corrupt in-sandbox memory can change this field
  // arbitrarily. As such, it is not safe to use this field for invoking a
  // JSFunction or computing the size of stack frames (or similar use-cases
  // that involve accessing out-of-sandbox memory such as the stack). Instead,
  // for such purposes, a trusted parameter count must be used, the source of
  // which depends on the concrete use case. For example, a (trusted) parameter
  // count can be obtained from a BytecodeArray (e.g. for interpreting
  // bytecode), a Code object (e.g. for deoptimizing optimized code), or the
  // JSDispatchTable (e.g. for invoking a JSFunction).
  inline void set_internal_formal_parameter_count(int value);
  inline uint16_t internal_formal_parameter_count_with_receiver() const;
  inline uint16_t internal_formal_parameter_count_without_receiver() const;

  inline uint32_t unused_parameter_bits() const;
  inline bool CanOnlyAccessFixedFormalParameters() const;
  inline bool IsSloppyNormalJSFunction() const;

  // Set the formal parameter count so the function code will be
  // called without using argument adaptor frames.
  inline void DontAdaptArguments();

  // Accessors for the data associated with this SFI.
  //
  // Currently it can be one of:
  //  - a FunctionTemplateInfo to make benefit the API [IsApiFunction()].
  //  - a BytecodeArray for the interpreter [HasBytecodeArray()].
  //  - a InterpreterData with the BytecodeArray and a copy of the
  //    interpreter trampoline [HasInterpreterData()]
  //  - a Smi containing the builtin id [HasBuiltinId()]
  //  - a UncompiledDataWithoutPreparseData for lazy compilation
  //    [HasUncompiledDataWithoutPreparseData()]
  //  - a UncompiledDataWithPreparseData for lazy compilation
  //    [HasUncompiledDataWithPreparseData()]
  //  - a WasmExportedFunctionData for Wasm [HasWasmExportedFunctionData()]
  //  - a WasmCapiFunctionData for Wasm C-API functions
  //  - a WasmResumeData for JSPI Wasm functions
  //
  // If the (expected) type of data is known, prefer to use the specialized
  // accessors (e.g. bytecode_array(), uncompiled_data(), etc.).
  V8_EXPORT_PRIVATE Tagged<Union<Smi, TrustedObject>> GetTrustedData(
      IsolateForSandbox isolate) const;
  inline Tagged<Object> GetUntrustedData() const;

  // Helper function for use when a specific data type is expected.
  template <typename T, TrustedPointerTagRange tag_range>
  inline Tagged<T> GetTrustedData(IsolateForSandbox isolate) const;

  // Some code may encounter unreachable unusable objects and needs to skip
  // over them without crashing.
  // If we end up needing to check for this condition in many places, it might
  // be easier to instead clear the trusted pointer of these SFIs as they are
  // anyway unusable (and should always be unreachable as well).
  inline bool HasUnpublishedTrustedData(IsolateForSandbox isolate) const;

 private:
  // For the sandbox, the function's data is split across two fields, with the
  // "trusted" part containing a trusted pointer and the regular/untrusted part
  // containing a tagged pointer. In that case, code accessing the data field
  // will first load the trusted data field. If that is empty (i.e.
  // kNullTrustedPointerHandle), it will then load the regular field. With
  // that, the only racy transition would be a tagged -> trusted transition
  // (one thread may first read the empty trusted pointer, then another thread
  // transitions to the trusted field, clearing the tagged field, and then the
  // first thread continues to load the tagged field). As such, this transition
  // is only allowed on the main thread. From a GC perspective, both fields
  // always contain a valid value and so can be processed unconditionally.
  // Only one of these two fields should be in use at any time and the other
  // field should be cleared. As such, when setting these fields use
  // SetTrustedData() and SetUntrustedData() which automatically clear the
  // inactive field.
  // TODO(chromium:1490564): try to merge these two fields back together, for
  // example by moving all data objects into trusted space.
  inline void SetTrustedData(Tagged<ExposedTrustedObject> value,
                             WriteBarrierMode mode = UPDATE_WRITE_BARRIER);
  inline void SetUntrustedData(Tagged<Object> value,
                               WriteBarrierMode mode = UPDATE_WRITE_BARRIER);

  inline bool HasTrustedData() const;
  inline bool HasUntrustedData() const;

 public:
  static constexpr TrustedPointerTagRange kTrustedDataTrustedPointerRange =
      kSFITrustedDataTrustedPointerRange;

  inline bool IsApiFunction() const;
  inline bool is_class_constructor() const;
  DECL_ACCESSORS(api_func_data, Tagged<FunctionTemplateInfo>)
  DECL_GETTER(HasBytecodeArray, bool)
  template <typename IsolateT>
  inline Tagged<BytecodeArray> GetBytecodeArray(IsolateT* isolate) const;
  inline Tagged<BytecodeArray> GetBytecodeArrayForGC(Isolate* isolate) const;

  // Sets the bytecode for this SFI. This is only allowed when this SFI has not
  // yet been compiled or if it has been "uncompiled", or in other words when
  // there is no existing bytecode yet.
  inline void set_bytecode_array(Tagged<BytecodeArray> bytecode);
  // Like set_bytecode_array but allows overwriting existing bytecode.
  inline void overwrite_bytecode_array(Tagged<BytecodeArray> bytecode);

  inline Tagged<Code> InterpreterTrampoline(IsolateForSandbox isolate) const;
  inline bool HasInterpreterData(IsolateForSandbox isolate) const;
  inline Tagged<InterpreterData> interpreter_data(
      IsolateForSandbox isolate) const;
  inline void set_interpreter_data(
      Isolate* isolate, Tagged<InterpreterData> interpreter_data,
      WriteBarrierMode mode = UPDATE_WRITE_BARRIER);
  DECL_GETTER(HasBaselineCode, bool)
  DECL_RELEASE_ACQUIRE_ACCESSORS(baseline_code, Tagged<Code>)
  // Returns the baseline code that was flushed.
  inline Tagged<Code> FlushBaselineCode();
  struct BytecodeArrays {
    Tagged<BytecodeArray> original;
    Tagged<BytecodeArray> active;
  };
  inline BytecodeArrays GetBytecodeArrays(Isolate* isolate) const;
  inline Tagged<BytecodeArray> GetActiveBytecodeArray(Isolate* isolate) const;
  inline void SetActiveBytecodeArray(Tagged<BytecodeArray> bytecode,
                                     IsolateForSandbox isolate);

#if V8_ENABLE_WEBASSEMBLY
  inline bool HasWasmFunctionData(IsolateForSandbox) const;
  inline bool HasWasmExportedFunctionData(IsolateForSandbox) const;
  inline bool HasWasmCapiFunctionData(IsolateForSandbox) const;
  inline bool HasWasmResumeData() const;

  // Note: The accessors below will read a trusted pointer; when accessing it
  // again, you must assume that it might have been swapped out e.g. by a
  // concurrently running worker.
  DECL_GETTER(wasm_function_data, Tagged<WasmFunctionData>)
  DECL_GETTER(wasm_exported_function_data, Tagged<WasmExportedFunctionData>)
  DECL_GETTER(wasm_capi_function_data, Tagged<WasmCapiFunctionData>)

  DECL_GETTER(wasm_resume_data, Tagged<WasmResumeData>)
#endif  // V8_ENABLE_WEBASSEMBLY

  // builtin corresponds to the auto-generated Builtin enum.
  inline bool HasBuiltinId() const;
  DECL_PRIMITIVE_ACCESSORS(builtin_id, Builtin)

  inline bool HasUncompiledData(IsolateForSandbox isolate) const;
  inline Tagged<UncompiledData> uncompiled_data(
      IsolateForSandbox isolate) const;
  inline void set_uncompiled_data(Tagged<UncompiledData> data,
                                  WriteBarrierMode mode = UPDATE_WRITE_BARRIER);
  inline bool HasUncompiledDataWithPreparseData(
      IsolateForSandbox isolate) const;
  inline Tagged<UncompiledDataWithPreparseData>
  uncompiled_data_with_preparse_data(IsolateForSandbox isolate) const;
  inline void set_uncompiled_data_with_preparse_data(
      Tagged<UncompiledDataWithPreparseData> data,
      WriteBarrierMode mode = UPDATE_WRITE_BARRIER);
  inline bool HasUncompiledDataWithoutPreparseData(
      IsolateForSandbox isolate) const;

  // Clear out pre-parsed scope data from UncompiledDataWithPreparseData,
  // turning it into UncompiledDataWithoutPreparseData.
  inline void ClearPreparseData(IsolateForSandbox isolate);

  // The inferred_name is inferred from variable or property assignment of this
  // function. It is used to facilitate debugging and profiling of JavaScript
  // code written in OO style, where almost all functions are anonymous but are
  // assigned to object properties.
  inline bool HasInferredName();
  DECL_GETTER(inferred_name, Tagged<String>)

  // All DebugInfo accessors forward to the Debug object which stores DebugInfo
  // objects in a sidetable.
  V8_EXPORT_PRIVATE bool HasDebugInfo(Isolate* isolate) const;
  V8_EXPORT_PRIVATE Tagged<DebugInfo> GetDebugInfo(Isolate* isolate) const;
  V8_EXPORT_PRIVATE std::optional<Tagged<DebugInfo>> TryGetDebugInfo(
      Isolate* isolate) const;
  V8_EXPORT_PRIVATE bool HasBreakInfo(Isolate* isolate) const;
  bool BreakAtEntry(Isolate* isolate) const;
  bool HasCoverageInfo(Isolate* isolate) const;
  Tagged<CoverageInfo> GetCoverageInfo(Isolate* isolate) const;

  // The function's name if it is non-empty, otherwise the inferred name.
  std::unique_ptr<char[]> DebugNameCStr() const;
  static Handle<String> DebugName(
      Isolate* isolate, DirectHandle<SharedFunctionInfo> shared,
      AllowAllocation allow_allocation = AllowAllocation{true});

  // Used for flags such as --turbo-filter.
  bool PassesFilter(const char* raw_filter);

  // [script]: the Script from which the function originates, or undefined.
  DECL_RELEASE_ACQUIRE_ACCESSORS(script, Tagged<HeapObject>)
  // Use `raw_script` if deserialization of this SharedFunctionInfo may still
  // be in progress and thus the `script` field still equal to
  // Smi::uninitialized_deserialization_value.
  DECL_RELEASE_ACQUIRE_ACCESSORS(raw_script, Tagged<Object>)
  // TODO(jgruber): Remove these overloads and pass the kAcquireLoad tag
  // explicitly.
  inline Tagged<HeapObject> script() const;
  inline bool has_script(AcquireLoadTag tag) const;

  // True if the underlying script was parsed and compiled in REPL mode.
  inline bool is_repl_mode() const;

  // The offset of the 'function' token in the script source relative to the
  // start position. Can return kFunctionTokenOutOfRange if offset doesn't
  // fit in 16 bits.
  DECL_UINT16_ACCESSORS(raw_function_token_offset)

  // The position of the 'function' token in the script source. Can return
  // kNoSourcePosition if raw_function_token_offset() returns
  // kFunctionTokenOutOfRange.
  inline int function_token_position() const;

  // Returns true if the function has shared name.
  inline bool HasSharedName() const;

  // [flags] Bit field containing various flags about the function.
  DECL_RELAXED_PRIMITIVE_ACCESSORS(flags, Flags)
  DECL_RELAXED_INT32_ACCESSORS(function_literal_id)
  DECL_PRIMITIVE_ACCESSORS(flags2, Flags2)

  DECL_UINT16_ACCESSORS(age)

  // True if the outer class scope contains a private brand for
  // private instance methods.
  DECL_BOOLEAN_ACCESSORS(class_scope_has_private_brand)
  DECL_BOOLEAN_ACCESSORS(has_static_private_methods_or_accessors)

  DECL_BOOLEAN_ACCESSORS(is_sparkplug_compiling)
  DECL_BOOLEAN_ACCESSORS(maglev_compilation_failed)

  CachedTieringDecision cached_tiering_decision();
  void set_cached_tiering_decision(CachedTieringDecision decision);

  DECL_BOOLEAN_ACCESSORS(function_context_independent_compiled)

  // Is this function a top-level function (scripts, evals).
  DECL_BOOLEAN_ACCESSORS(is_toplevel)

  // Indicates if this function can be lazy compiled.
  DECL_BOOLEAN_ACCESSORS(allows_lazy_compilation)

  // Indicates the language mode.
  inline LanguageMode language_mode() const;
  inline void set_language_mode(LanguageMode language_mode);

  // How the function appears in source text.
  DECL_PRIMITIVE_ACCESSORS(syntax_kind, FunctionSyntaxKind)

  // Indicates whether the source is implicitly wrapped in a function.
  inline bool is_wrapped() const;

  // True if the function has any duplicated parameter names.
  DECL_BOOLEAN_ACCESSORS(has_duplicate_parameters)

  // Indicates whether the function is a native function.
  // These needs special treatment in .call and .apply since
  // null passed as the receiver should not be translated to the
  // global object.
  DECL_BOOLEAN_ACCESSORS(native)

  // Indicates that the function was created by the Function function.
  // Though it's anonymous, toString should treat it as if it had the name
  // "anonymous".  We don't set the name itself so that the system does not
  // see a binding for it.
  DECL_BOOLEAN_ACCESSORS(name_should_print_as_anonymous)

  // Whether or not the number of expected properties may change.
  DECL_BOOLEAN_ACCESSORS(are_properties_final)

  // Indicates that the function has been reported for binary code coverage.
  DECL_BOOLEAN_ACCESSORS(has_reported_binary_coverage)

  // Indicates that the private name lookups inside the function skips the
  // closest outer class scope.
  DECL_BOOLEAN_ACCESSORS(private_name_lookup_skips_outer_class)

  // Indicates that the function is a hoisted-in-context declaration.
  DECL_BOOLEAN_ACCESSORS(is_hoisted_in_context)

  // Indicates that a class initializer's enclosing scope allowed await.
  DECL_BOOLEAN_ACCESSORS(class_initializer_allows_await)

  inline FunctionKind kind() const;

  int UniqueIdInScript() const;

  // Defines the index in a native context of closure's map instantiated using
  // this shared function info.
  DECL_INT_ACCESSORS(function_map_index)

  // Recalculates the |map_index| value after modifications of this shared info.
  inline void UpdateFunctionMapIndex();

  // Indicates whether optimizations have been disabled for this shared function
  // info. If we cannot optimize the function we disable optimization to avoid
  // spending time attempting to optimize it again.
  inline bool optimization_disabled(CodeKind kind) const;
  inline bool all_optimization_disabled() const;

  // The reason why optimization was disabled.
  inline BailoutReason disabled_optimization_reason() const;

  // Disable (further) attempted optimization of all functions sharing this
  // shared function info.
  V8_EXPORT_PRIVATE void DisableOptimization(Isolate* isolate,
                                             BailoutReason reason);

  // This class constructor needs to call out to an instance fields
  // initializer. This flag is set when creating the
  // SharedFunctionInfo as a reminder to emit the initializer call
  // when generating code later.
  DECL_BOOLEAN_ACCESSORS(requires_instance_members_initializer)

  // [source code]: Source code for the function.
  bool HasSourceCode() const;
  static DirectHandle<Object> GetSourceCode(
      Isolate* isolate, DirectHandle<SharedFunctionInfo> shared);
  static Handle<Object> GetSourceCodeHarmony(
      Isolate* isolate, DirectHandle<SharedFunctionInfo> shared);

  // Tells whether this function should be subject to debugging, e.g. for
  // - scope inspection
  // - internal break points
  // - coverage and type profile
  // - error stack trace
  inline bool IsSubjectToDebugging() const;

  // Whether this function is defined in user-provided JavaScript code.
  inline bool IsUserJavaScript() const;

  using DiscardableData = UnionOf<BytecodeArray, InterpreterData, Code,
                                  UncompiledDataWithPreparseData>;
  inline bool CanDiscardCompiled(
      Tagged<DiscardableData>* out_data = nullptr) const;

  // Flush compiled data from this function, setting it back to CompileLazy and
  // clearing any compiled metadata.
  V8_EXPORT_PRIVATE static void DiscardCompiled(
      Isolate* isolate, DirectHandle<SharedFunctionInfo> shared_info);

  // Discard the compiled metadata. If called during GC then
  // |gc_notify_updated_slot| should be used to record any slot updates.
  void DiscardCompiledMetadata(
      Isolate* isolate,
      std::function<void(Tagged<HeapObject> object, ObjectSlot slot,
                         Tagged<HeapObject> target)>
          gc_notify_updated_slot = [](Tagged<HeapObject> object,
                                      ObjectSlot slot,
                                      Tagged<HeapObject> target) {});

  // Returns true if the function has old bytecode that could be flushed. This
  // function shouldn't access any flags as it is used by concurrent marker.
  // Hence it takes the mode as an argument.
  inline bool ShouldFlushCode(base::EnumSet<CodeFlushMode> code_flush_mode);

  enum Inlineability {
    // Different reasons for not being inlineable:
    kHasNoScript,
    kNeedsBinaryCoverage,
    kIsBuiltin,
    kIsNotUserCode,
    kHasNoBytecode,
    kExceedsBytecodeLimit,
    kMayContainBreakPoints,
    kHasOptimizationDisabled,
    // Actually inlineable!
    kIsInlineable,
  };
  // Returns the first value that applies (see enum definition for the order).
  template <typename IsolateT>
  Inlineability GetInlineability(CodeKind code_kind, IsolateT* isolate) const;

  // Source size of this function.
  int SourceSize();

  // Returns `false` if formal parameters include rest parameters, optional
  // parameters, or destructuring parameters.
  // TODO(caitp): make this a flag set during parsing
  inline bool has_simple_parameters() const;

  // Initialize a SharedFunctionInfo from a parsed or preparsed function
  // literal.
  template <typename IsolateT>
  static void InitFromFunctionLiteral(IsolateT* isolate, FunctionLiteral* lit,
                                      bool is_toplevel);

  template <typename IsolateT>
  static void CreateAndSetUncompiledData(IsolateT* isolate,
                                         FunctionLiteral* lit);

  // Updates the expected number of properties based on estimate from parser.
  void UpdateExpectedNofPropertiesFromEstimate(FunctionLiteral* literal);
  void UpdateAndFinalizeExpectedNofPropertiesFromEstimate(
      FunctionLiteral* literal);

  // Sets the FunctionTokenOffset field based on the given token position and
  // start position.
  void SetFunctionTokenPosition(int function_token_position,
                                int start_position);

  V8_EXPORT_PRIVATE static void EnsureBytecodeArrayAvailable(
      Isolate* isolate, Handle<SharedFunctionInfo> shared_info,
      IsCompiledScope* is_compiled_scope,
      CreateSourcePositions flag = CreateSourcePositions{false});

  inline bool CanCollectSourcePosition(Isolate* isolate);
  V8_EXPORT_PRIVATE static void EnsureSourcePositionsAvailable(
      Isolate* isolate, DirectHandle<SharedFunctionInfo> shared_info);

  template <typename IsolateT>
  bool AreSourcePositionsAvailable(IsolateT* isolate) const;

  // Hash based on function literal id and script id.
  V8_EXPORT_PRIVATE uint32_t Hash();

  inline bool construct_as_builtin() const;

  // Determines and sets the ConstructAsBuiltinBit in |flags|, based on the
  // |function_data|. Must be called when creating the SFI after other fields
  // are initialized. The ConstructAsBuiltinBit determines whether
  // JSBuiltinsConstructStub or JSConstructStubGeneric should be called to
  // construct this function.
  inline void CalculateConstructAsBuiltin();

  // Replaces the current age with a new value if the current value matches the
  // one expected. Returns the value before this operation.
  inline uint16_t CompareExchangeAge(uint16_t expected_age, uint16_t new_age);

  // Bytecode aging
  V8_EXPORT_PRIVATE static void EnsureOldForTesting(
      Tagged<SharedFunctionInfo> sfu);

  // Dispatched behavior.
  DECL_PRINTER(SharedFunctionInfo)
  DECL_VERIFIER(SharedFunctionInfo)
#ifdef VERIFY_HEAP
  void SharedFunctionInfoVerify(LocalIsolate* isolate);
#endif
#ifdef OBJECT_PRINT
  void PrintSourceCode(std::ostream& os);
#endif

  // Iterate over all shared function infos in a given script.
  // V8_OBJECT_INNER_CLASS restores default alignment: the enclosing
  // V8_OBJECT pragma packs to 4 bytes, but ScriptIterator's Handle<...>
  // member needs 8-byte alignment.
  V8_OBJECT_INNER_CLASS class ScriptIterator {
   public:
    V8_EXPORT_PRIVATE ScriptIterator(Isolate* isolate, Tagged<Script> script);
    explicit ScriptIterator(Handle<WeakFixedArray> infos);
    ScriptIterator(const ScriptIterator&) = delete;
    ScriptIterator& operator=(const ScriptIterator&) = delete;
    V8_EXPORT_PRIVATE Tagged<SharedFunctionInfo> Next();
    uint32_t CurrentIndex() const {
      DCHECK_GT(index_, 0);
      return index_ - 1;
    }

    // Reset the iterator to run on |script|.
    void Reset(Isolate* isolate, Tagged<Script> script);

   private:
    Handle<WeakFixedArray> infos_;
    uint32_t index_;
  } V8_OBJECT_INNER_CLASS_END;

  // Constants.
  static const int kMaximumFunctionTokenOffset = kMaxUInt16 - 1;
  static const uint16_t kFunctionTokenOutOfRange = static_cast<uint16_t>(-1);
  static_assert(kMaximumFunctionTokenOffset + 1 == kFunctionTokenOutOfRange);

  static const int kEndOfStrongFieldsOffset;
  static const int kSize;
  static const int kHeaderSize;

  class BodyDescriptor;

  // Bailout reasons must fit in the DisabledOptimizationReason bitfield.
  static_assert(Flags::DisabledOptimizationReasonBits::is_valid(
      BailoutReason::kLastErrorMessage));

  static_assert(
      Flags::FunctionKindBits::is_valid(FunctionKind::kLastFunctionKind));
  static_assert(Flags::FunctionSyntaxKindBits::is_valid(
      FunctionSyntaxKind::kLastFunctionSyntaxKind));

  // Sets the bytecode in {debug_info} as the bytecode to
  // be returned by following calls to GetActiveBytecodeArray. Stores a
  // reference to the original bytecode in the DebugInfo.
  static void InstallDebugBytecode(DirectHandle<DebugInfo> debug_info,
                                   Isolate* isolate);
  // Removes the debug bytecode and restores the original bytecode to be
  // returned by following calls to GetActiveBytecodeArray.
  static void UninstallDebugBytecode(Tagged<DebugInfo> debug_info,
                                     Isolate* isolate);

#ifdef DEBUG
  // Verifies that all SFI::unique_id values on the heap are unique, including
  // Isolate::new_unique_sfi_id_.
  static bool UniqueIdsAreUnique(Isolate* isolate);
#endif  // DEBUG

 private:
#ifdef VERIFY_HEAP
  void SharedFunctionInfoVerify(ReadOnlyRoots roots);
#endif

  // [name_or_scope_info]: Function name string, kNoSharedNameSentinel or
  // ScopeInfo.
  DECL_RELEASE_ACQUIRE_ACCESSORS(name_or_scope_info, Tagged<NameOrScopeInfoT>)

  // [outer scope info] The outer scope info, needed to lazily parse this
  // function.
  DECL_ACCESSORS(outer_scope_info, Tagged<UnionOf<ScopeInfo, TheHole>>)

  // [properties_are_final]: This bit is used to track if we have finished
  // parsing its properties. The properties final bit is only used by
  // class constructors to handle lazily parsed properties.
  DECL_BOOLEAN_ACCESSORS(properties_are_final)

  inline void set_kind(FunctionKind kind);

  inline uint16_t get_property_estimate_from_literal(FunctionLiteral* literal);

  // For ease of use of the BITFIELD macro.
  inline Flags relaxed_flags() const;
  inline void set_relaxed_flags(Flags flags);

  template <typename Impl>
  friend class FactoryBase;
  friend class V8HeapExplorer;
  friend class TorqueGeneratedSharedFunctionInfoAsserts;
  FRIEND_TEST(PreParserTest, LazyFunctionLength);

  inline Tagged<BytecodeArray> GetBytecodeArrayInternal(Isolate* isolate) const;
  // Sets the 0-based ClosureFeedbackCellArray slot index for lazy prototype
  // closure instantiation. Must only be called once during SharedFunctionInfo
  // initialization.
  inline void set_feedback_slot(int slot);

 public:
  V8_TQ_CUSTOM_WEAK
  TrustedPointerMember<ExposedTrustedObject, kTrustedDataTrustedPointerRange>
      trusted_function_data_;
  TaggedMember<Object> untrusted_function_data_;
  TaggedMember<UnionOf<Smi, String, ScopeInfo>> name_or_scope_info_;
  TaggedMember<UnionOf<ScopeInfo, FeedbackMetadata, TheHole>>
      outer_scope_info_or_feedback_metadata_;
  TaggedMember<HeapObject> script_ V8_TQ_TYPE(Script | Undefined);
  uint16_t length_ = 0;
  uint16_t formal_parameter_count_ = JSParameterCount(0);
  uint16_t function_token_offset_ = 0;
  uint8_t expected_nof_properties_ = 0;
  Flags2 flags2_;
  // All flags default to false or 0, except ConstructAsBuiltinBit just because
  // we're using the kIllegal builtin.
  std::atomic<Flags> flags_ = Flags().with_construct_as_builtin(true);
  std::atomic<int32_t> function_literal_id_ = kInvalidInfoId;
  int32_t unique_id_;
  std::atomic<uint16_t> age_ = 0;
  uint16_t feedback_slot_ = kNoFeedbackSlot;
} V8_OBJECT_END;

inline constexpr int SharedFunctionInfo::kEndOfStrongFieldsOffset =
    offsetof(SharedFunctionInfo, script_) + kTaggedSize;
inline constexpr int SharedFunctionInfo::kSize = sizeof(SharedFunctionInfo);
inline constexpr int SharedFunctionInfo::kHeaderSize =
    sizeof(SharedFunctionInfo);

std::ostream& operator<<(std::ostream& os, SharedFunctionInfo::Inlineability i);

// A SharedFunctionInfoWrapper wraps a SharedFunctionInfo from trusted space.
// It can be useful when a protected pointer reference to a SharedFunctionInfo
// is needed, for example for a ProtectedFixedArray.
V8_OBJECT class SharedFunctionInfoWrapper : public TrustedObject {
 public:
  inline Tagged<SharedFunctionInfo> shared_info() const;
  inline void set_shared_info(Tagged<SharedFunctionInfo> value,
                              WriteBarrierMode mode = UPDATE_WRITE_BARRIER);

  DECL_PRINTER(SharedFunctionInfoWrapper)
  DECL_VERIFIER(SharedFunctionInfoWrapper)

  static const int kHeaderSize;
  static const int kSize;

 public:
  TaggedMember<SharedFunctionInfo> shared_info_;
} V8_OBJECT_END;

inline constexpr int SharedFunctionInfoWrapper::kHeaderSize =
    sizeof(SharedFunctionInfoWrapper);
inline constexpr int SharedFunctionInfoWrapper::kSize =
    sizeof(SharedFunctionInfoWrapper);

template <>
struct ObjectTraits<SharedFunctionInfoWrapper> {
  using BodyDescriptor =
      FixedBodyDescriptor<offsetof(SharedFunctionInfoWrapper, shared_info_),
                          sizeof(SharedFunctionInfoWrapper),
                          sizeof(SharedFunctionInfoWrapper)>;
};

static constexpr int kStaticRootsSFISize = 48;
#ifdef V8_STATIC_ROOTS
static_assert(SharedFunctionInfo::kSize == kStaticRootsSFISize);
#endif  // V8_STATIC_ROOTS

// Printing support.
struct SourceCodeOf {
  explicit SourceCodeOf(Tagged<SharedFunctionInfo> v, int max = -1)
      : value(v), max_length(max) {}
  const Tagged<SharedFunctionInfo> value;
  int max_length;
};

// IsCompiledScope enables a caller to check if a function is compiled, and
// ensure it remains compiled (i.e., doesn't have it's bytecode flushed) while
// the scope is retained.
class V8_NODISCARD IsCompiledScope {
 public:
  inline IsCompiledScope(const Tagged<SharedFunctionInfo> shared,
                         Isolate* isolate);
  inline IsCompiledScope(const Tagged<SharedFunctionInfo> shared,
                         LocalIsolate* isolate);
  inline IsCompiledScope() = default;

  inline bool is_compiled() const { return is_compiled_; }

 private:
  MaybeHandle<HeapObject> retain_code_ = {};
  bool is_compiled_ = false;
};

// IsBaselineCompiledScope enables a caller to check if a function is baseline
// compiled, and ensure it remains compiled (i.e., doesn't have it's baseline
// code flushed) while the scope is retained.
class V8_NODISCARD IsBaselineCompiledScope {
 public:
  inline IsBaselineCompiledScope(const Tagged<SharedFunctionInfo> shared,
                                 Isolate* isolate);
  inline IsBaselineCompiledScope() = default;

  inline bool is_compiled() const { return is_compiled_; }

 private:
  MaybeHandle<Code> retain_code_ = {};
  bool is_compiled_ = false;
};

std::ostream& operator<<(std::ostream& os, const SourceCodeOf& v);

V8_OBJECT class OnHeapBasicBlockProfilerData : public HeapObject {
 public:
  inline Tagged<ByteArray> block_ids() const;
  inline void set_block_ids(Tagged<ByteArray> value,
                            WriteBarrierMode mode = UPDATE_WRITE_BARRIER);
  inline Tagged<ByteArray> counts() const;
  inline void set_counts(Tagged<ByteArray> value,
                         WriteBarrierMode mode = UPDATE_WRITE_BARRIER);
  inline Tagged<ByteArray> branches() const;
  inline void set_branches(Tagged<ByteArray> value,
                           WriteBarrierMode mode = UPDATE_WRITE_BARRIER);
  inline Tagged<String> name() const;
  inline void set_name(Tagged<String> value,
                       WriteBarrierMode mode = UPDATE_WRITE_BARRIER);
  inline Tagged<String> schedule() const;
  inline void set_schedule(Tagged<String> value,
                           WriteBarrierMode mode = UPDATE_WRITE_BARRIER);
  inline Tagged<String> code() const;
  inline void set_code(Tagged<String> value,
                       WriteBarrierMode mode = UPDATE_WRITE_BARRIER);
  inline Tagged<Smi> hash() const;
  inline void set_hash(Tagged<Smi> value);

  DECL_PRINTER(OnHeapBasicBlockProfilerData)
  DECL_VERIFIER(OnHeapBasicBlockProfilerData)

  class BodyDescriptor;

  static constexpr int SizeFor() {
    return sizeof(OnHeapBasicBlockProfilerData);
  }

  TaggedMember<ByteArray> block_ids_ V8_TQ_TYPE(FixedInt32Array);
  TaggedMember<ByteArray> counts_ V8_TQ_TYPE(FixedUInt32Array);
  TaggedMember<ByteArray> branches_ V8_TQ_TYPE(PodArrayOfIntegerPairs);
  TaggedMember<String> name_;
  TaggedMember<String> schedule_;
  TaggedMember<String> code_;
  TaggedMember<Smi> hash_;
} V8_OBJECT_END;

}  // namespace v8::internal

#include "src/objects/object-macros-undef.h"

#endif  // V8_OBJECTS_SHARED_FUNCTION_INFO_H_
