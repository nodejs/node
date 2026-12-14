// Copyright 2015 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_OBJECTS_SCOPE_INFO_H_
#define V8_OBJECTS_SCOPE_INFO_H_

#include "src/base/bit-field.h"
#include "src/common/globals.h"
#include "src/objects/bit-field-group.h"
#include "src/objects/dependent-code.h"
#include "src/objects/fixed-array.h"
#include "src/objects/function-kind.h"
#include "src/objects/objects.h"
#include "src/objects/tagged-field.h"
#include "src/utils/utils.h"
#include "testing/gtest/include/gtest/gtest_prod.h"  // nogncheck

// Has to be the last include (doesn't have include guards):
#include "src/objects/object-macros.h"

namespace v8 {
namespace internal {

class SourceTextModuleInfo;
class StringSet;
class Zone;

V8_EXPORT_PRIVATE const char* ToString(ScopeType type);

inline std::ostream& operator<<(std::ostream& os, ScopeType type) {
  return os << ToString(type);
}

struct VariableLookupResult {
  uint32_t context_index;
  int slot_index;
  // repl_mode flag is needed to disable inlining of 'const' variables in REPL
  // mode.
  bool is_repl_mode;
  IsStaticFlag is_static_flag;
  VariableMode mode;
  InitializationFlag init_flag;
  MaybeAssignedFlag maybe_assigned_flag;
  int initializer_position;
};

// Layout of the function_variable_info / module_variables sections of the
// ScopeInfo tail (see the layout comment at the end of the class).
struct FunctionVariableInfo {
  TaggedMember<Object> name;
  TaggedMember<Smi> context_or_stack_slot_index;
};

struct ModuleVariableInfo {
  TaggedMember<String> name;
  TaggedMember<Smi> index;
  TaggedMember<Smi> properties;
};

// ScopeInfo represents information about different scopes of a source
// program  and the allocation of the scope's variables. Scope information
// is stored in a compressed form in ScopeInfo objects and is used
// at runtime (stack dumps, deoptimization, etc.).

// This object provides quick access to scope info details for runtime
// routines.
V8_OBJECT class ScopeInfo : public HeapObject {
 public:
  struct Flags : BitFieldGroup<Flags, uint32_t> {
    using BitFieldGroup::BitFieldGroup;

    using ScopeTypeBits = base::BitField<ScopeType, 0, 4, uint32_t>;
    using SloppyEvalCanExtendVarsBit = ScopeTypeBits::Next<bool, 1>;
    using LanguageModeBit = SloppyEvalCanExtendVarsBit::Next<LanguageMode, 1>;
    using DeclarationScopeBit = LanguageModeBit::Next<bool, 1>;
    using ReceiverVariableBits =
        DeclarationScopeBit::Next<VariableAllocationInfo, 2>;
    using ClassScopeHasPrivateBrandBit = ReceiverVariableBits::Next<bool, 1>;
    using HasSavedClassVariableBit =
        ClassScopeHasPrivateBrandBit::Next<bool, 1>;
    using AllocatesArgumentsBit = HasSavedClassVariableBit::Next<bool, 1>;
    using FunctionVariableBits =
        AllocatesArgumentsBit::Next<VariableAllocationInfo, 2>;
    using HasInferredFunctionNameBit = FunctionVariableBits::Next<bool, 1>;
    using HasSimpleParametersBit = HasInferredFunctionNameBit::Next<bool, 1>;
    using FunctionKindBits = HasSimpleParametersBit::Next<FunctionKind, 5>;
    using HasOuterScopeInfoBit = FunctionKindBits::Next<bool, 1>;
    using IsDebugEvaluateScopeBit = HasOuterScopeInfoBit::Next<bool, 1>;
    using ForceContextAllocationBit = IsDebugEvaluateScopeBit::Next<bool, 1>;
    using PrivateNameLookupSkipsOuterClassBit =
        ForceContextAllocationBit::Next<bool, 1>;
    using HasContextExtensionSlotBit =
        PrivateNameLookupSkipsOuterClassBit::Next<bool, 1>;
    using SomeContextHasExtensionBit =
        HasContextExtensionSlotBit::Next<bool, 1>;
    using IsHiddenBit = SomeContextHasExtensionBit::Next<bool, 1>;
    using IsWrappedFunctionBit = IsHiddenBit::Next<bool, 1>;
    using HasContextCellsBit = IsWrappedFunctionBit::Next<bool, 1>;
    using IsHoistedInContextBit = HasContextCellsBit::Next<bool, 1>;

    BIT_FIELD_GROUP_ACCESSORS(scope_type, ScopeTypeBits)
    BIT_FIELD_GROUP_ACCESSORS(sloppy_eval_can_extend_vars,
                              SloppyEvalCanExtendVarsBit)
    BIT_FIELD_GROUP_ACCESSORS(language_mode, LanguageModeBit)
    BIT_FIELD_GROUP_ACCESSORS(declaration_scope, DeclarationScopeBit)
    BIT_FIELD_GROUP_ACCESSORS(receiver_variable, ReceiverVariableBits)
    BIT_FIELD_GROUP_ACCESSORS(class_scope_has_private_brand,
                              ClassScopeHasPrivateBrandBit)
    BIT_FIELD_GROUP_ACCESSORS(has_saved_class_variable,
                              HasSavedClassVariableBit)
    BIT_FIELD_GROUP_ACCESSORS(allocates_arguments, AllocatesArgumentsBit)
    BIT_FIELD_GROUP_ACCESSORS(function_variable, FunctionVariableBits)
    BIT_FIELD_GROUP_ACCESSORS(has_inferred_function_name,
                              HasInferredFunctionNameBit)
    BIT_FIELD_GROUP_ACCESSORS(has_simple_parameters, HasSimpleParametersBit)
    BIT_FIELD_GROUP_ACCESSORS(function_kind, FunctionKindBits)
    BIT_FIELD_GROUP_ACCESSORS(has_outer_scope_info, HasOuterScopeInfoBit)
    BIT_FIELD_GROUP_ACCESSORS(is_debug_evaluate_scope, IsDebugEvaluateScopeBit)
    BIT_FIELD_GROUP_ACCESSORS(force_context_allocation,
                              ForceContextAllocationBit)
    BIT_FIELD_GROUP_ACCESSORS(private_name_lookup_skips_outer_class,
                              PrivateNameLookupSkipsOuterClassBit)
    BIT_FIELD_GROUP_ACCESSORS(has_context_extension_slot,
                              HasContextExtensionSlotBit)
    BIT_FIELD_GROUP_ACCESSORS(some_context_has_extension,
                              SomeContextHasExtensionBit)
    BIT_FIELD_GROUP_ACCESSORS(is_hidden, IsHiddenBit)
    BIT_FIELD_GROUP_ACCESSORS(is_wrapped_function, IsWrappedFunctionBit)
    BIT_FIELD_GROUP_ACCESSORS(has_context_cells, HasContextCellsBit)
    BIT_FIELD_GROUP_ACCESSORS(is_hoisted_in_context, IsHoistedInContextBit)
  };

  // Properties of variables.
  using VariableModeBits = base::BitField<VariableMode, 0, 4, uint32_t>;
  using InitFlagBit = VariableModeBits::Next<InitializationFlag, 1>;
  using MaybeAssignedFlagBit = InitFlagBit::Next<MaybeAssignedFlag, 1>;
  using IsParameterBit = MaybeAssignedFlagBit::Next<bool, 1>;
  using ParameterNumberOrPositionBits = IsParameterBit::Next<uint32_t, 16>;
  using IsStaticFlagBit = ParameterNumberOrPositionBits::Next<IsStaticFlag, 1>;

  DECL_PRINTER(ScopeInfo)
  DECL_VERIFIER(ScopeInfo)
  class BodyDescriptor;

  // Return the type of this scope.
  ScopeType scope_type() const;

  // The maximum distance from the start position that can be stored for a
  // variable's initializer position. High distance results in kMaxInt.
  static constexpr int kMaxVariablePositionDistance = 0xFFFF;

  // Return the language mode of this scope.
  LanguageMode language_mode() const;

  // True if this scope is a (var) declaration scope.
  bool is_declaration_scope() const;

  // Does this scope make a sloppy eval call?
  bool SloppyEvalCanExtendVars() const;

  // Return the number of context slots for code if a context is allocated. This
  // number consists of three parts:
  //  1. Size of header for every context.
  //  2. One context slot per context allocated local.
  //  3. One context slot for the function name if it is context allocated.
  // Parameters allocated in the context count as context allocated locals. If
  // no contexts are allocated for this scope ContextLength returns 0.
  int ContextLength() const;
  V8_EXPORT_PRIVATE int ContextHeaderLength() const;

  // Returns true if the respective contexts have a context extension slot.
  V8_EXPORT_PRIVATE bool HasContextExtensionSlot() const;

  // Returns true if there is a context with created context extension
  // (meaningful only for contexts that call sloppy eval, see
  // SloppyEvalCanExtendVars()).
  bool SomeContextHasExtension() const;
  void mark_some_context_has_extension();

  // Does this scope declare a "this" binding?
  bool HasReceiver() const;

  // Does this scope declare a "this" binding, and the "this" binding is stack-
  // or context-allocated?
  bool HasAllocatedReceiver() const;

  // Does this scope has class brand (for private methods)? If it's a class
  // scope, this indicates whether the class has a private brand. If it's a
  // constructor scope, this indicates whether it needs to initialize the
  // brand.
  bool ClassScopeHasPrivateBrand() const;

  // Does this scope contain a saved class variable for checking receivers of
  // static private methods?
  bool HasSavedClassVariable() const;

  bool IsSloppyNormalJSFunction() const;

  // This (function) scope cannot access rest parameters or the arguments
  // exotic object.
  V8_EXPORT_PRIVATE bool CanOnlyAccessFixedFormalParameters() const;

  // Is this scope the scope of a named function expression?
  V8_EXPORT_PRIVATE bool HasFunctionName() const;

  bool HasContextAllocatedFunctionName() const;

  // See SharedFunctionInfo::HasSharedName.
  V8_EXPORT_PRIVATE bool HasSharedFunctionName() const;

  V8_EXPORT_PRIVATE bool HasInferredFunctionName() const;

  V8_EXPORT_PRIVATE void SetFunctionName(Tagged<UnionOf<Smi, String>> name);
  V8_EXPORT_PRIVATE void SetInferredFunctionName(Tagged<String> name);

  bool IsWrappedFunctionScope() const;

  // Return if contexts are allocated for this scope.
  bool HasContext() const;

  inline bool HasSimpleParameters() const;

  inline bool HasContextCells() const;

  inline bool is_hoisted_in_context() const;

  // Return the function_name if present.
  V8_EXPORT_PRIVATE Tagged<UnionOf<Smi, String>> FunctionName() const;

  // The function's name if it is non-empty, otherwise the inferred name or an
  // empty string.
  Tagged<String> FunctionDebugName() const;

  // Return the function's inferred name if present.
  // See SharedFunctionInfo::function_identifier.
  V8_EXPORT_PRIVATE Tagged<Object> InferredFunctionName() const;

  // Position information accessors.
  int StartPosition() const;
  int EndPosition() const;
  void SetPositionInfo(int start, int end);

  V8_EXPORT_PRIVATE int UniqueIdInScript() const;

  Tagged<SourceTextModuleInfo> ModuleDescriptorInfo() const;

  // Return true if the local names are inlined in the scope info object.
  inline bool HasInlinedLocalNames() const;

  template <typename ScopeInfoPtr>
  class LocalNamesRange;

  static inline LocalNamesRange<DirectHandle<ScopeInfo>> IterateLocalNames(
      DirectHandle<ScopeInfo> scope_info);

  static inline LocalNamesRange<Tagged<ScopeInfo>> IterateLocalNames(
      Tagged<ScopeInfo> scope_info, const DisallowGarbageCollection& no_gc);

  // Return the name of a given context local.
  // It should only be used if inlined local names.
  V8_EXPORT_PRIVATE Tagged<String> ContextInlinedLocalName(int var) const;

  // Return the mode of the given context local.
  VariableMode ContextLocalMode(int var) const;

  // Return whether the given context local variable is static.
  IsStaticFlag ContextLocalIsStaticFlag(int var) const;

  // Return the initialization flag of the given context local.
  InitializationFlag ContextLocalInitFlag(int var) const;

  bool ContextLocalIsParameter(int var) const;
  uint32_t ContextLocalParameterNumber(int var) const;
  int ContextLocalInitializerPosition(int var) const;

  // Return the initialization flag of the given context local.
  MaybeAssignedFlag ContextLocalMaybeAssignedFlag(int var) const;

  // Returns true if compiled code accesses the given context slot through
  // context cell aware loads and stores, which means the slot may hold a
  // ContextCell. All other slots must never hold one. Note that this takes a
  // context slot index, not the index of a context local.
  bool ContextSlotMayHaveContextCell(int slot_index) const;

  // Return true if this local was introduced by the compiler, and should not be
  // exposed to the user in a debugger.
  static bool VariableIsSynthetic(Tagged<String> name);

  // Lookup support for serialized scope info. Returns the local context slot
  // index for a given slot name if the slot is present; otherwise
  // returns a value < 0. The name must be an internalized string.
  // If the slot is present and mode != nullptr, sets *mode to the corresponding
  // mode for that variable.
  int ContextSlotIndex(Tagged<String> name);
  int ContextSlotIndex(Tagged<String> name,
                       VariableLookupResult* lookup_result);

  // Lookup metadata of a MODULE-allocated variable.  Return 0 if there is no
  // module variable with the given name (the index value of a MODULE variable
  // is never 0).
  int ModuleIndex(Tagged<String> name, VariableMode* mode,
                  InitializationFlag* init_flag,
                  MaybeAssignedFlag* maybe_assigned_flag = nullptr,
                  int* initializer_position = nullptr);

  int ModuleVariableCount() const;

  // Lookup support for serialized scope info. Returns the function context
  // slot index if the function name is present and context-allocated (named
  // function expressions, only), otherwise returns a value < 0. The name
  // must be an internalized string.
  int FunctionContextSlotIndex(Tagged<String> name) const;
  // Same as above but works without knowing the name.
  int FunctionContextSlotIndex() const;

  // Lookup support for serialized scope info.  Returns the receiver context
  // slot index if scope has a "this" binding, and the binding is
  // context-allocated.  Otherwise returns a value < 0.
  int ReceiverContextSlotIndex() const;

  // Returns the first parameter context slot index.
  int ParametersStartIndex() const;

  // Lookup support for serialized scope info.  Returns the name and index of
  // the saved class variable in context local slots if scope is a class scope
  // and it contains static private methods that may be accessed.
  std::pair<Tagged<String>, int> SavedClassVariable() const;

  FunctionKind function_kind() const;

  // Returns true if this ScopeInfo is linked to an outer ScopeInfo.
  V8_EXPORT_PRIVATE bool HasOuterScopeInfo() const;

  // Returns true if this ScopeInfo was created for a debug-evaluate scope.
  bool IsDebugEvaluateScope() const;

  // Can be used to mark a ScopeInfo that looks like a with-scope as actually
  // being a debug-evaluate scope.
  void SetIsDebugEvaluateScope();

  // Return the outer ScopeInfo if present.
  V8_EXPORT_PRIVATE Tagged<ScopeInfo> OuterScopeInfo() const;

  V8_EXPORT_PRIVATE bool is_script_scope() const;

  // Returns true if this ScopeInfo was created for a scope that skips the
  // closest outer class when resolving private names.
  bool PrivateNameLookupSkipsOuterClass() const;

  // REPL mode scopes allow re-declaraction of let and const variables. They
  // come from debug evaluate but are different to IsDebugEvaluateScope().
  bool IsReplModeScope() const;

  bool Equals(Tagged<ScopeInfo> other,
              int* out_last_checked_field = nullptr) const;

  template <typename IsolateT>
  static Handle<ScopeInfo> Create(IsolateT* isolate, Zone* zone, Scope* scope,
                                  MaybeDirectHandle<ScopeInfo> outer_scope);
  V8_EXPORT_PRIVATE static DirectHandle<ScopeInfo> CreateForWithScope(
      Isolate* isolate, MaybeDirectHandle<ScopeInfo> outer_scope);
  V8_EXPORT_PRIVATE static DirectHandle<ScopeInfo> CreateForEmptyFunction(
      Isolate* isolate);
  static DirectHandle<ScopeInfo> CreateForNativeContext(Isolate* isolate);
  static DirectHandle<ScopeInfo> CreateForShadowRealmNativeContext(
      Isolate* isolate);
  static DirectHandle<ScopeInfo> CreateGlobalThisBinding(Isolate* isolate);

  // Serializes empty scope info.
  V8_EXPORT_PRIVATE static Tagged<ScopeInfo> Empty(Isolate* isolate);

  inline Flags flags() const;
  inline int ParameterCount() const;
  inline int ContextLocalCount() const;

  // Pre-port flat-index field identifiers, preserved for the crash-dump
  // `out_last_checked_field` encoding in Equals(). Indices 0..4 identify
  // fixed-header fields; values >= kVariablePartStart encode
  // (kVariablePartStart + tail_index).
  enum Fields {
    kFlags,
    kParameterCount,
    kContextLocalCount,
    kPositionInfoStart,
    kPositionInfoEnd,
    kVariablePartStart
  };

  static_assert(LanguageModeSize == 1 << Flags::LanguageModeBit::kSize);
  static_assert(
      Flags::FunctionKindBits::is_valid(FunctionKind::kLastFunctionKind));

  // Named field accessors.
  inline Flags flags(RelaxedLoadTag) const;
  inline void set_flags(Flags value, RelaxedStoreTag);

  inline int parameter_count() const;
  inline void set_parameter_count(int value);

  inline int context_local_count() const;
  inline void set_context_local_count(int value);

  inline int position_info_start() const;
  inline void set_position_info_start(int value);

  inline int position_info_end() const;
  inline void set_position_info_end(int value);

  inline int module_variable_count() const;
  inline void set_module_variable_count(int value);

  // Variable-length array accessors. Indices are bounds-checked in debug
  // builds against the corresponding slice length.
  inline Tagged<String> context_local_names(int i) const;
  inline void set_context_local_names(
      int i, Tagged<String> value,
      WriteBarrierMode mode = UPDATE_WRITE_BARRIER);

  inline Tagged<NameToIndexHashTable> context_local_names_hashtable() const;
  inline void set_context_local_names_hashtable(
      Tagged<NameToIndexHashTable> value,
      WriteBarrierMode mode = UPDATE_WRITE_BARRIER);

  inline int context_local_infos(int i) const;
  inline void set_context_local_infos(int i, int value);

  inline Tagged<Union<Name, Smi>> saved_class_variable_info() const;
  inline void set_saved_class_variable_info(
      Tagged<Union<Name, Smi>> value,
      WriteBarrierMode mode = UPDATE_WRITE_BARRIER);

  inline Tagged<Union<Smi, String>> function_variable_info_name() const;
  inline void set_function_variable_info_name(
      Tagged<Union<Smi, String>> value,
      WriteBarrierMode mode = UPDATE_WRITE_BARRIER);

  inline int function_variable_info_context_or_stack_slot_index() const;
  inline void set_function_variable_info_context_or_stack_slot_index(int value);

  inline Tagged<Union<String, Undefined>> inferred_function_name() const;
  inline void set_inferred_function_name(
      Tagged<Union<String, Undefined>> value,
      WriteBarrierMode mode = UPDATE_WRITE_BARRIER);

  inline Tagged<ScopeInfo> outer_scope_info() const;
  inline void set_outer_scope_info(
      Tagged<ScopeInfo> value, WriteBarrierMode mode = UPDATE_WRITE_BARRIER);

  inline Tagged<FixedArray> module_info() const;
  inline void set_module_info(Tagged<FixedArray> value,
                              WriteBarrierMode mode = UPDATE_WRITE_BARRIER);

  inline Tagged<String> module_variables_name(int i) const;
  inline void set_module_variables_name(
      int i, Tagged<String> value,
      WriteBarrierMode mode = UPDATE_WRITE_BARRIER);

  inline int module_variables_index(int i) const;
  inline void set_module_variables_index(int i, int value);

  inline int module_variables_properties(int i) const;
  inline void set_module_variables_properties(int i, int value);

  // Present only for module scopes with at least
  // kScopeInfoMaxInlinedLocalNamesSize module variables: maps a module
  // variable's name to its entry index in module_variables, so ModuleIndex()
  // does not have to scan the entries linearly. (Bundlers routinely emit
  // modules with hundreds of imported/exported bindings, and every free
  // variable of every lazily compiled function inside them is resolved
  // through ModuleIndex().)
  inline bool HasModuleVariablesHashtable() const;
  inline Tagged<NameToIndexHashTable> module_variables_hashtable() const;
  inline void set_module_variables_hashtable(
      Tagged<NameToIndexHashTable> value,
      WriteBarrierMode mode = UPDATE_WRITE_BARRIER);

  inline Tagged<DependentCode> dependent_code() const;
  inline void set_dependent_code(Tagged<DependentCode> value,
                                 WriteBarrierMode mode = UPDATE_WRITE_BARRIER);

  inline uint32_t unused_parameter_bits() const;
  inline void set_unused_parameter_bits(uint32_t value);

  // Conditional-slice offset accessors. Each returns the byte offset of
  // the corresponding variable-length field. Offsets chain off of each
  // other based on flags and preceding array lengths.
  inline int ModuleVariableCountOffset() const;
  inline int ContextLocalNamesOffset() const;
  inline int ContextLocalNamesHashtableOffset() const;
  inline int ContextLocalInfosOffset() const;
  inline int SavedClassVariableInfoOffset() const;
  inline int FunctionVariableInfoOffset() const;
  inline int InferredFunctionNameOffset() const;
  inline int OuterScopeInfoOffset() const;
  inline int ModuleInfoOffset() const;
  inline int ModuleVariablesOffset() const;
  inline int ModuleVariablesHashtableOffset() const;
  inline int DependentCodeOffset() const;
  inline int UnusedParameterBitsOffset() const;

  // Total byte size of this object (depends on flags and local counts).
  inline int AllocatedSize() const;

  V8_EXPORT_PRIVATE bool IsEmpty() const;

  // Returns the size in bytes for a ScopeInfo with |length| variable-part
  // (tail) slots. |length| is the count returned by length(). Defined
  // out-of-line because it depends on OFFSET_OF_DATA_START(ScopeInfo).
  static inline constexpr int SizeFor(int length);

  // Zero-initializes all GC-visible tagged slots (4 fixed Smi header fields
  // plus |tail_length| variable-part slots) with `value`. Safe to call only
  // immediately after allocation, before GC or any reader observes the
  // object; callers pass `tail_length` explicitly because the flags-derived
  // accessors (including length()) are not yet valid at this point.
  inline void InitializeTaggedMembers(Tagged<Object> value, int tail_length);

  // Hash based on position info and flags. Falls back to flags + local count.
  V8_EXPORT_PRIVATE uint32_t Hash();

  static const int kFlagsOffsetEnd;
  static const int kPositionInfoOffsetEnd;
  static const int kHeaderSize;
  static const int kModuleVariableCountOffset;

  // Offset of the first tagged slot. Everything from here to the end of
  // the object (fixed TaggedMember<Smi> header fields + variable-part
  // tail) is the GC-visible tagged region visited by BodyDescriptor.
  // Number of fixed TaggedMember<Smi> header slots
  // (parameter_count_..position_info_end_) that sit between the non-tagged
  // flags/padding and the variable-part tail (data[]).
  static const int kFixedTaggedHeaderSlotCount;

 private:
  int InlinedLocalNamesLookup(Tagged<String> name);

  int ContextLocalNamesIndex() const;
  int ContextLocalInfosIndex() const;
  int SavedClassVariableInfoIndex() const;
  int FunctionVariableInfoIndex() const;
  int InferredFunctionNameIndex() const;
  int OuterScopeInfoIndex() const;
  int ModuleInfoIndex() const;
  int ModuleVariableCountIndex() const;
  int ModuleVariablesIndex() const;
  int ModuleVariablesHashtableIndex() const;
  int DependentCodeIndex() const;
  int UnusedParameterBitsIndex() const;

  // Raw access by slot index into the variable-part tail. `index` is
  // 0-based; valid range is [0, length()).
  V8_EXPORT_PRIVATE Tagged<Object> get(int index) const;
  // Setter that doesn't need write barrier.
  void set(int index, Tagged<Smi> value);
  // Setter with explicit barrier mode.
  void set(int index, Tagged<Object> value,
           WriteBarrierMode mode = UPDATE_WRITE_BARRIER);
  void CopyElements(Isolate* isolate, int dst_index, Tagged<ScopeInfo> src,
                    int src_index, int len, WriteBarrierMode mode);
  ObjectSlot RawFieldOfElementAt(int index);
  // The number of tagged-pointer-sized slots in the variable-part tail.
  V8_EXPORT_PRIVATE int length() const;

  // Conversions between offset (bytes from the beginning of the object)
  // and index (0-based position in the variable-part tail). Defined
  // out-of-line below the class because they depend on
  // OFFSET_OF_DATA_START(ScopeInfo).
  static inline constexpr int OffsetOfElementAt(int index);
  static inline constexpr int ConvertOffsetToIndex(int offset);

  enum class BootstrappingType { kScript, kFunction, kNative, kShadowRealm };
  static DirectHandle<ScopeInfo> CreateForBootstrapping(Isolate* isolate,
                                                        BootstrappingType type);

  int Lookup(Handle<String> name, int start, int end, VariableMode* mode,
             VariableLocation* location, InitializationFlag* init_flag,
             MaybeAssignedFlag* maybe_assigned_flag);

  // Get metadata of i-th MODULE-allocated variable, where 0 <= i <
  // ModuleVariableCount.  The metadata is returned via out-arguments, which may
  // be nullptr if the corresponding information is not requested
  void ModuleVariable(int i, Tagged<String>* name, int* index,
                      VariableMode* mode = nullptr,
                      InitializationFlag* init_flag = nullptr,
                      MaybeAssignedFlag* maybe_assigned_flag = nullptr,
                      int* initializer_position = nullptr);

  static const int kFunctionNameEntries =
      sizeof(FunctionVariableInfo) / kTaggedSize;
  static const int kModuleVariableEntryLength =
      sizeof(ModuleVariableInfo) / kTaggedSize;

  friend class ScopeIterator;
  friend class CodeStubAssembler;
  friend class TorqueGeneratedBitFieldAsserts;

 public:
  V8_TQ_CONST V8_TQ_RELAXED std::atomic<Flags> flags_;
#if TAGGED_SIZE_8_BYTES
  uint32_t optional_padding_;
#endif
  // TODO(jgruber): Consider plain uint32_t (or similar) for these.
  TaggedMember<Smi> parameter_count_;
  V8_TQ_CONST TaggedMember<Smi> context_local_count_;
  // Match the Torque PositionInfo struct as one struct-typed field.
  struct PositionInfo {
    TaggedMember<Smi> start_;
    TaggedMember<Smi> end_;
  };
  PositionInfo position_info_;
  // Variable-length tagged tail. The presence and position of each
  // sub-section is determined by flags and by header counts; the layout is
  // defined by the Foo...Offset() accessors above (scope-info-inl.h). In
  // order:
  //
  //   module_variable_count      [scope_type == MODULE_SCOPE]: Smi
  //   context_local_names        [context_local_count < kMax ? count : 0]:
  //                              String
  //   context_local_names_hashtable [kMax <= context_local_count]:
  //                              NameToIndexHashTable
  //   context_local_infos        [context_local_count]:
  //                              SmiTagged<VariableProperties>
  //   saved_class_variable_info  [has_saved_class_variable]: Smi|Name
  //   function_variable_info     [function_variable != NONE]:
  //                              {name: String|Zero, slot_index: Smi}
  //   inferred_function_name     [has_inferred_function_name]:
  //                              String|Undefined
  //   outer_scope_info           [has_outer_scope_info]: ScopeInfo
  //   module_info                [scope_type == MODULE_SCOPE]:
  //                              SourceTextModuleInfo
  //   module_variables           [module_variable_count]:
  //                              {name: String, index: Smi,
  //                               properties: SmiTagged<VariableProperties>}
  //   module_variables_hashtable [MODULE_SCOPE && kMax <= module_var_count]:
  //                              NameToIndexHashTable
  //   dependent_code             [sloppy_eval_can_extend_vars]: DependentCode
  //   unused_parameter_bits      [scope_type == FUNCTION_SCOPE]: Smi
  //
  // where kMax is kScopeInfoMaxInlinedLocalNamesSize. Torque only sees the
  // fixed header; CSA reaches context_local_names / _hashtable /
  // context_local_infos through CodeStubAssembler::IndexOfLocalName and
  // GetFunctionContextSlotInitialValue.
  V8_TQ_NO_TAIL;
  FLEXIBLE_ARRAY_MEMBER(TaggedMember<Object>, data);
} V8_OBJECT_END;

inline constexpr int ScopeInfo::kHeaderSize = OFFSET_OF_DATA_START(ScopeInfo);
// ModuleVariableCount is the first slot of the variable tail (data[0]).
inline constexpr int ScopeInfo::kModuleVariableCountOffset =
    OFFSET_OF_DATA_START(ScopeInfo);

// Derived from the C++ layout so adding/removing a TaggedMember<Smi>
// header field keeps this in sync automatically.
inline constexpr int ScopeInfo::kFixedTaggedHeaderSlotCount =
    (OFFSET_OF_DATA_START(ScopeInfo) - offsetof(ScopeInfo, parameter_count_)) /
    kTaggedSize;

inline constexpr int ScopeInfo::SizeFor(int length) {
  return OffsetOfElementAt(length);
}

inline constexpr int ScopeInfo::OffsetOfElementAt(int index) {
  return OFFSET_OF_DATA_START(ScopeInfo) + index * kTaggedSize;
}

inline constexpr int ScopeInfo::ConvertOffsetToIndex(int offset) {
  int index = (offset - OFFSET_OF_DATA_START(ScopeInfo)) / kTaggedSize;
  DCHECK_EQ(OffsetOfElementAt(index), offset);
  return index;
}

V8_EXPORT_PRIVATE std::ostream& operator<<(std::ostream& os,
                                           VariableAllocationInfo var);

}  // namespace internal
}  // namespace v8

#include "src/objects/object-macros-undef.h"

#endif  // V8_OBJECTS_SCOPE_INFO_H_
