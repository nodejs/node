// Copyright 2022 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/wasm/canonical-types.h"

#include "src/base/hashing.h"
#include "src/base/string-format.h"
#include "src/execution/isolate.h"
#include "src/handles/handles-inl.h"
#include "src/heap/heap-inl.h"
#include "src/heap/parked-scope-inl.h"
#include "src/init/v8.h"
#include "src/roots/roots-inl.h"
#include "src/utils/utils.h"
#include "src/wasm/names-provider.h"
#include "src/wasm/std-object-sizes.h"
#include "src/wasm/wasm-engine.h"

namespace v8::internal::wasm {

TypeCanonicalizer* GetTypeCanonicalizer() {
  return GetWasmEngine()->type_canonicalizer();
}

TypeCanonicalizer::TypeCanonicalizer() { AddPredefinedTypes(); }

void TypeCanonicalizer::AddRecursiveGroup(WasmModule* module, uint32_t size) {
  if (size == 0) return;
  // If the caller knows statically that {size == 1}, it should have called
  // {AddRecursiveSingletonGroup} directly. For cases where this is not
  // statically determined we add this dispatch here.
  if (size == 1) return AddRecursiveSingletonGroup(module);

  uint32_t start_index = static_cast<uint32_t>(module->types.size() - size);

  // Multiple threads could try to register recursive groups concurrently.
  // TODO(manoskouk): Investigate if we can fine-grain the synchronization.
  base::MutexGuard mutex_guard(&mutex_);
  // Compute the first canonical index in the recgroup in the case that it does
  // not already exist.
  if (V8_UNLIKELY(size > kMaxCanonicalTypes - canonical_supertypes_.size())) {
    auto oom_detail = base::FormattedString{}
                      << "Previously: " << canonical_supertypes_.size()
                      << ", adding: " << size;
    V8::FatalProcessOutOfMemory(nullptr, "too many canonicalized types",
                                {.detail = oom_detail.PrintToArray().data()});
  }
  CanonicalTypeIndex first_new_canonical_index{
      static_cast<uint32_t>(canonical_supertypes_.size())};

  // Create a snapshot of the zone; this will be restored in case we find a
  // matching recursion group.
  ZoneSnapshot zone_snapshot = zone_.Snapshot();

  DCHECK_GE(module->types.size(), start_index + size);
  CanonicalGroup group{&zone_, size, first_new_canonical_index};
  for (uint32_t i = 0; i < size; i++) {
    group.types[i] = CanonicalizeTypeDef(module, ModuleTypeIndex{start_index},
                                         first_new_canonical_index, i);
  }
  if (CanonicalTypeIndex canonical_index = FindCanonicalGroup(group);
      canonical_index.valid()) {
    // Delete zone memory from {CanonicalizeTypeDef} and {CanonicalGroup}.
    zone_snapshot.Restore(&zone_);

    // Identical group found. Map new types to the old types's canonical
    // representatives.
    for (uint32_t i = 0; i < size; i++) {
      CanonicalTypeIndex existing_type_index =
          CanonicalTypeIndex{canonical_index.index + i};
      module->isorecursive_canonical_type_ids[start_index + i] =
          existing_type_index;
    }
    return;
  }
  canonical_supertypes_.resize(first_new_canonical_index.index + size);
  canonical_types_.reserve(first_new_canonical_index.index + size, &zone_);
  for (uint32_t i = 0; i < size; i++) {
    CanonicalType& canonical_type = group.types[i];
    CanonicalTypeIndex canonical_id{first_new_canonical_index.index + i};
    // {CanonicalGroup} allocates types in the Zone.
    DCHECK(zone_.Contains(&canonical_type));
    DCHECK_IMPLIES(canonical_type.kind == CanonicalType::kFunction,
                   canonical_type.function_sig->index() == canonical_id);
    canonical_types_.set(canonical_id, &canonical_type);
    canonical_supertypes_[canonical_id.index] = canonical_type.supertype;
    module->isorecursive_canonical_type_ids[start_index + i] = canonical_id;
  }
  // Check that this canonical ID is not used yet.
  DCHECK(std::none_of(
      canonical_singleton_groups_.begin(), canonical_singleton_groups_.end(),
      [=](auto& entry) { return entry.index == first_new_canonical_index; }));
  DCHECK(std::none_of(
      canonical_groups_.begin(), canonical_groups_.end(),
      [=](auto& entry) { return entry.first == first_new_canonical_index; }));
  canonical_groups_.emplace(group);
}

void TypeCanonicalizer::AddRecursiveSingletonGroup(WasmModule* module) {
  DCHECK(!module->types.empty());
  uint32_t type_index = static_cast<uint32_t>(module->types.size() - 1);
  base::MutexGuard guard(&mutex_);
  if (V8_UNLIKELY(canonical_supertypes_.size() == kMaxCanonicalTypes)) {
    auto oom_detail = base::FormattedString{}
                      << "Previously: " << canonical_supertypes_.size()
                      << ", adding: 1 (singleton)";
    V8::FatalProcessOutOfMemory(nullptr, "too many canonicalized types",
                                {.detail = oom_detail.PrintToArray().data()});
  }
  CanonicalTypeIndex new_canonical_index{
      static_cast<uint32_t>(canonical_supertypes_.size())};
  // Snapshot the zone before allocating the new type; the zone will be reset if
  // we find an identical type.
  ZoneSnapshot zone_snapshot = zone_.Snapshot();
  CanonicalType type = CanonicalizeTypeDef(module, ModuleTypeIndex{type_index},
                                           new_canonical_index, 0);
  CanonicalSingletonGroup group{type, new_canonical_index};
  if (CanonicalTypeIndex index = FindCanonicalGroup(group); index.valid()) {
    zone_snapshot.Restore(&zone_);
    module->isorecursive_canonical_type_ids[type_index] = index;
    return;
  }
  // Check that the new canonical ID is not used yet.
  DCHECK(std::none_of(
      canonical_singleton_groups_.begin(), canonical_singleton_groups_.end(),
      [=](auto& entry) { return entry.index == new_canonical_index; }));
  DCHECK(std::none_of(
      canonical_groups_.begin(), canonical_groups_.end(),
      [=](auto& entry) { return entry.first == new_canonical_index; }));
  // {group.type} is stack-allocated, whereas {canonical_singleton_groups_}
  // creates a long-lived zone-allocated copy of it.
  auto stored_group = canonical_singleton_groups_.emplace(group).first;
  canonical_supertypes_.push_back(type.supertype);
  canonical_types_.reserve(new_canonical_index.index + 1, &zone_);
  DCHECK_IMPLIES(
      stored_group->type.kind == CanonicalType::kFunction,
      stored_group->type.function_sig->index() == new_canonical_index);
  canonical_types_.set(new_canonical_index, &stored_group->type);
  module->isorecursive_canonical_type_ids[type_index] = new_canonical_index;
}

CanonicalTypeIndex TypeCanonicalizer::AddRecursiveGroup(
    const FunctionSig* sig) {
// Types in the signature must be module-independent.
#if DEBUG
  for (ValueType type : sig->all()) DCHECK(!type.has_index());
#endif
  const bool kFinal = true;
  // Because of the checks above, we can treat the type_def as canonical.
  // TODO(366180605): It would be nice to not have to rely on a cast here.
  // Is there a way to avoid it? In the meantime, these asserts provide at
  // least partial assurances that the cast is safe:
  static_assert(sizeof(CanonicalValueType) == sizeof(ValueType));
  static_assert(
      CanonicalValueType::Primitive(NumericKind::kI32).raw_bit_field() ==
      ValueType::Primitive(NumericKind::kI32).raw_bit_field());
  CanonicalType canonical{reinterpret_cast<const CanonicalSig*>(sig),
                          CanonicalTypeIndex{kNoSuperType}, kFinal,
                          SharedFlag{false}};
  base::MutexGuard guard(&mutex_);
  if (V8_UNLIKELY(canonical_supertypes_.size() == kMaxCanonicalTypes)) {
    auto oom_detail = base::FormattedString{}
                      << "Previously: " << canonical_supertypes_.size()
                      << ", adding: 1 (functionsig)";
    V8::FatalProcessOutOfMemory(nullptr, "too many canonicalized types",
                                {.detail = oom_detail.PrintToArray().data()});
  }

  // Fast path lookup before canonicalizing (== copying into the
  // TypeCanonicalizer's zone) the function signature.
  CanonicalTypeIndex new_canonical_index{
      static_cast<uint32_t>(canonical_supertypes_.size())};
  CanonicalTypeIndex index = FindCanonicalGroup(
      CanonicalSingletonGroup{canonical, new_canonical_index});
  if (index.valid()) return index;

  // Copy into this class's zone to store this as a new canonical function type.
  CanonicalSig::Builder builder(&zone_, sig->return_count(),
                                sig->parameter_count());
  for (ValueType ret : sig->returns()) {
    builder.AddReturn(CanonicalValueType{ret});
  }
  for (ValueType param : sig->parameters()) {
    builder.AddParam(CanonicalValueType{param});
  }
  canonical.function_sig = builder.Get(new_canonical_index);

  CanonicalSingletonGroup group{canonical, new_canonical_index};
  // Copying the signature shouldn't make a difference: There is no match.
  DCHECK(!FindCanonicalGroup(group).valid());
  // Check that the new canonical ID is not used yet.
  DCHECK(std::none_of(
      canonical_singleton_groups_.begin(), canonical_singleton_groups_.end(),
      [=](auto& entry) { return entry.index == new_canonical_index; }));
  DCHECK(std::none_of(
      canonical_groups_.begin(), canonical_groups_.end(),
      [=](auto& entry) { return entry.first == new_canonical_index; }));
  // {group.type} is stack-allocated, whereas {canonical_singleton_groups_}
  // creates a long-lived zone-allocated copy of it.
  const CanonicalSingletonGroup& stored_group =
      *canonical_singleton_groups_.emplace(group).first;
  canonical_supertypes_.push_back(CanonicalTypeIndex{kNoSuperType});
  canonical_types_.reserve(new_canonical_index.index + 1, &zone_);
  DCHECK_EQ(canonical.function_sig->index(), new_canonical_index);
  canonical_types_.set(new_canonical_index, &stored_group.type);
  return new_canonical_index;
}

const CanonicalSig* TypeCanonicalizer::LookupFunctionSignature(
    CanonicalTypeIndex index) const {
  const CanonicalType* type = canonical_types_[index];
  SBXCHECK_EQ(type->kind, CanonicalType::kFunction);
  DCHECK_EQ(index, type->function_sig->index());
  return type->function_sig;
}

const CanonicalStructType* TypeCanonicalizer::LookupStruct(
    CanonicalTypeIndex index) const {
  const CanonicalType* type = canonical_types_[index];
  SBXCHECK_EQ(type->kind, CanonicalType::kStruct);
  return type->struct_type;
}

const CanonicalArrayType* TypeCanonicalizer::LookupArray(
    CanonicalTypeIndex index) const {
  const CanonicalType* type = canonical_types_[index];
  SBXCHECK_EQ(type->kind, CanonicalType::kArray);
  return type->array_type;
}

void TypeCanonicalizer::AddPredefinedSingletonGroup(CanonicalTypeIndex index,
                                                    const CanonicalType& type) {
  CanonicalSingletonGroup group{.type = type, .index = index};
  const CanonicalSingletonGroup& stored_group =
      *canonical_singleton_groups_.emplace(group).first;
  canonical_types_.set(index, &stored_group.type);
  canonical_supertypes_.emplace_back(CanonicalTypeIndex{kNoSuperType});
  DCHECK_LE(canonical_supertypes_.size(), kMaxCanonicalTypes);
}

void TypeCanonicalizer::AddPredefinedTypes() {
  static constexpr bool kFinal = true;
  static constexpr CanonicalTypeIndex kNoSuper{kNoSuperType};
  // Array types.
  static constexpr std::tuple<CanonicalTypeIndex, CanonicalValueType,
                              SharedFlag>
      kPredefinedArrayTypes[] = {
          {kPredefinedArrayI8Index, {kWasmI8}, SharedFlag{false}},
          {kPredefinedArrayI8SharedIndex, {kWasmI8}, SharedFlag{true}},
          {kPredefinedArrayI16Index, {kWasmI16}, SharedFlag{false}},
          {kPredefinedArrayI16SharedIndex, {kWasmI16}, SharedFlag{true}},
          {kPredefinedArrayExternRefIndex, {kWasmExternRef}, SharedFlag{false}},
          {kPredefinedArrayFuncRefIndex, {kWasmFuncRef}, SharedFlag{false}}};
  canonical_types_.reserve(kNumberOfPredefinedTypes, &zone_);
  for (auto [index, element_type, sharedness] : kPredefinedArrayTypes) {
    DCHECK_GT(kNumberOfPredefinedTypes, index.index);
    DCHECK_EQ(index.index, canonical_singleton_groups_.size());
    static constexpr bool kMutable = true;
    CanonicalArrayType* type =
        zone_.New<CanonicalArrayType>(element_type, kMutable, sharedness);
    AddPredefinedSingletonGroup(
        index, CanonicalType(type, kNoSuper, kFinal, sharedness));
  }
  // Signature types.
  static constexpr CanonicalValueType kRefExtern = kWasmRefExtern;
  static constexpr CanonicalValueType kSharedRefExtern =
      kWasmSharedExternRef.AsNonNull();
  static constexpr CanonicalValueType kExternRef = kWasmExternRef;
  static constexpr CanonicalValueType kSharedExternRef = kWasmSharedExternRef;
  static constexpr CanonicalValueType kI32 = kWasmI32;
  static constexpr CanonicalValueType kA8 = CanonicalValueType::RefNull(
      kPredefinedArrayI8Index, SharedFlag{false}, RefTypeKind::kArray);
  static constexpr CanonicalValueType kAS8 = CanonicalValueType::RefNull(
      kPredefinedArrayI8SharedIndex, SharedFlag{true}, RefTypeKind::kArray);
  static constexpr CanonicalValueType kA16 = CanonicalValueType::RefNull(
      kPredefinedArrayI16Index, SharedFlag{false}, RefTypeKind::kArray);
  static constexpr CanonicalValueType kAS16 = CanonicalValueType::RefNull(
      kPredefinedArrayI16SharedIndex, SharedFlag{true}, RefTypeKind::kArray);
  static constexpr CanonicalValueType kN8 = CanonicalValueType::Ref(
      kPredefinedArrayI8Index, SharedFlag{false}, RefTypeKind::kArray);
  static constexpr CanonicalValueType kNS8 = CanonicalValueType::Ref(
      kPredefinedArrayI8SharedIndex, SharedFlag{true}, RefTypeKind::kArray);
  static constexpr CanonicalValueType kAE = CanonicalValueType::RefNull(
      kPredefinedArrayExternRefIndex, SharedFlag{false}, RefTypeKind::kArray);
  static constexpr CanonicalValueType kAF = CanonicalValueType::RefNull(
      kPredefinedArrayFuncRefIndex, SharedFlag{false}, RefTypeKind::kArray);

  static constexpr CanonicalValueType kReps_e_i[] = {kRefExtern, kI32};
  static constexpr CanonicalValueType kReps_t_i[] = {kSharedRefExtern, kI32};
  static constexpr CanonicalValueType kReps_e_rr[] = {kRefExtern, kExternRef,
                                                      kExternRef};
  static constexpr CanonicalValueType kReps_t_ss[] = {
      kSharedRefExtern, kSharedExternRef, kSharedExternRef};
  static constexpr CanonicalValueType kReps_e_rii[] = {kRefExtern, kExternRef,
                                                       kI32, kI32};
  static constexpr CanonicalValueType kReps_t_sii[] = {
      kSharedRefExtern, kSharedExternRef, kI32, kI32};
  static constexpr CanonicalValueType kReps_i_ri[] = {kI32, kExternRef, kI32};
  static constexpr CanonicalValueType kReps_i_si[] = {kI32, kSharedExternRef,
                                                      kI32};
  static constexpr CanonicalValueType kReps_i_rr[] = {kI32, kExternRef,
                                                      kExternRef};
  static constexpr CanonicalValueType kReps_i_ss[] = {kI32, kSharedExternRef,
                                                      kSharedExternRef};
  static constexpr CanonicalValueType kReps_e_a16ii[] = {kRefExtern, kA16, kI32,
                                                         kI32};
  static constexpr CanonicalValueType kReps_t_as16ii[] = {kSharedRefExtern,
                                                          kAS16, kI32, kI32};
  static constexpr CanonicalValueType kReps_i_ra16i[] = {kI32, kExternRef, kA16,
                                                         kI32};
  static constexpr CanonicalValueType kReps_i_sas16i[] = {
      kI32, kSharedExternRef, kAS16, kI32};
  static constexpr CanonicalValueType kReps_i_ra8i[] = {kI32, kExternRef, kA8,
                                                        kI32};
  static constexpr CanonicalValueType kReps_i_sas8i[] = {kI32, kSharedExternRef,
                                                         kAS8, kI32};
  static constexpr CanonicalValueType kReps_n8_r[] = {kN8, kExternRef};
  static constexpr CanonicalValueType kReps_ns8_s[] = {kNS8, kSharedExternRef};
  static constexpr CanonicalValueType kReps_e_a8ii[] = {kRefExtern, kA8, kI32,
                                                        kI32};
  static constexpr CanonicalValueType kReps_t_as8ii[] = {kSharedRefExtern, kAS8,
                                                         kI32, kI32};
  static constexpr CanonicalValueType kReps_configureAll[] = {kAE, kAF, kA8,
                                                              kExternRef};

  static constexpr std::tuple<CanonicalTypeIndex, size_t /* return count */,
                              size_t /* parameter count */,
                              const CanonicalValueType*>
      kPredefinedSigs[] = {
          {kPredefinedSigIndex_e_i, 1, 1, kReps_e_i},
          {kPredefinedSigIndex_t_i, 1, 1, kReps_t_i},
          {kPredefinedSigIndex_e_r, 1, 1, kReps_e_rr},
          {kPredefinedSigIndex_t_s, 1, 1, kReps_t_ss},
          {kPredefinedSigIndex_e_rr, 1, 2, kReps_e_rr},
          {kPredefinedSigIndex_t_ss, 1, 2, kReps_t_ss},
          {kPredefinedSigIndex_e_rii, 1, 3, kReps_e_rii},
          {kPredefinedSigIndex_t_sii, 1, 3, kReps_t_sii},
          {kPredefinedSigIndex_i_r, 1, 1, kReps_i_ri},
          {kPredefinedSigIndex_i_s, 1, 1, kReps_i_si},
          {kPredefinedSigIndex_i_ri, 1, 2, kReps_i_ri},
          {kPredefinedSigIndex_i_si, 1, 2, kReps_i_si},
          {kPredefinedSigIndex_i_rr, 1, 2, kReps_i_rr},
          {kPredefinedSigIndex_i_ss, 1, 2, kReps_i_ss},
          {kPredefinedSigIndex_e_a16ii, 1, 3, kReps_e_a16ii},
          {kPredefinedSigIndex_t_as16ii, 1, 3, kReps_t_as16ii},
          {kPredefinedSigIndex_i_ra16i, 1, 3, kReps_i_ra16i},
          {kPredefinedSigIndex_i_sas16i, 1, 3, kReps_i_sas16i},
          {kPredefinedSigIndex_i_ra8i, 1, 3, kReps_i_ra8i},
          {kPredefinedSigIndex_i_sas8i, 1, 3, kReps_i_sas8i},
          {kPredefinedSigIndex_n8_r, 1, 1, kReps_n8_r},
          {kPredefinedSigIndex_ns8_s, 1, 1, kReps_ns8_s},
          {kPredefinedSigIndex_e_a8ii, 1, 3, kReps_e_a8ii},
          {kPredefinedSigIndex_t_as8ii, 1, 3, kReps_t_as8ii},
          {kPredefinedSigIndex_configureAll, 0, 4, kReps_configureAll}};
  for (auto [index, return_count, parameter_count, reps] : kPredefinedSigs) {
    DCHECK_GT(kNumberOfPredefinedTypes, index.index);
    DCHECK_EQ(index.index, canonical_singleton_groups_.size());
    CanonicalSig* type =
        zone_.New<CanonicalSig>(return_count, parameter_count, reps, index);
    AddPredefinedSingletonGroup(
        index, CanonicalType(type, kNoSuper, kFinal, SharedFlag{false}));
  }
}

bool TypeCanonicalizer::IsCanonicalSubtype(CanonicalTypeIndex sub_index,
                                           CanonicalValueType super_type) {
  DCHECK(super_type.has_index());
  // Fast path without synchronization:
  if (sub_index == super_type.ref_index()) return true;
  // If the supertype is exact, then only the equality case above is
  // successful.
  if (super_type.is_exact()) return false;

  // Multiple threads could try to register and access recursive groups
  // concurrently.
  // TODO(manoskouk): Investigate if we can improve this synchronization.
  base::MutexGuard mutex_guard(&mutex_);
  return IsCanonicalSubtype_Locked(sub_index, super_type.ref_index());
}
bool TypeCanonicalizer::IsCanonicalSubtype_Locked(
    CanonicalTypeIndex sub_index, CanonicalTypeIndex super_index) const {
  while (sub_index.valid()) {
    if (sub_index == super_index) return true;
    // TODO(jkummerow): Investigate if replacing this with
    // `sub_index = canonical_types_[sub_index].supertype;`
    // has acceptable performance, which would allow us to save the memory
    // cost of storing {canonical_supertypes_}.
    sub_index = canonical_supertypes_[sub_index.index];
  }
  return false;
}

bool TypeCanonicalizer::IsHeapSubtype(CanonicalTypeIndex sub,
                                      CanonicalTypeIndex super) const {
  DCHECK_NE(sub, super);
  base::MutexGuard mutex_guard(&mutex_);
  return IsCanonicalSubtype_Locked(sub, super);
}

void TypeCanonicalizer::EmptyStorageForTesting() {
  // Any remaining native modules might reference the types we're about to
  // clear.
  CHECK_EQ(GetWasmEngine()->NativeModuleCount(), 0);

  base::MutexGuard mutex_guard(&mutex_);
  canonical_types_.ClearForTesting();
  canonical_supertypes_.clear();
  canonical_groups_.clear();
  canonical_singleton_groups_.clear();
  zone_.Reset();
  AddPredefinedTypes();
}

TypeCanonicalizer::CanonicalType TypeCanonicalizer::CanonicalizeTypeDef(
    const WasmModule* module, ModuleTypeIndex recgroup_start,
    CanonicalTypeIndex canonical_recgroup_start, uint32_t offset_in_recgroup) {
  mutex_.AssertHeld();  // The caller must hold the mutex.

  auto CanonicalizeTypeIndex = [=](ModuleTypeIndex type_index) {
    if (!type_index.valid()) return CanonicalTypeIndex::Invalid();
    if (type_index < recgroup_start) {
      // This references a type from an earlier recgroup; use the
      // already-canonicalized type index.
      return module->canonical_type_id(type_index);
    }
    // For types within the same recgroup, generate indexes assuming that this
    // is a new canonical recgroup. To prevent truncation in the
    // CanonicalValueType's bit field, we must check the range here.
    uint32_t new_index = canonical_recgroup_start.index +
                         (type_index.index - recgroup_start.index);
    if (V8_UNLIKELY(new_index >= kMaxCanonicalTypes)) {
      V8::FatalProcessOutOfMemory(nullptr, "too many canonicalized types");
    }
    return CanonicalTypeIndex{new_index};
  };

  auto CanonicalizeValueType = [=](ValueType type) {
    if (!type.has_index()) return CanonicalValueType{type};
    static_assert(kMaxCanonicalTypes <=
                  (1 << CanonicalValueType::kNumIndexBits));
    return type.Canonicalize(CanonicalizeTypeIndex(type.ref_index()));
  };

  ModuleTypeIndex module_type_index{recgroup_start.index + offset_in_recgroup};
  TypeDefinition type = module->type(module_type_index);
  CanonicalTypeIndex supertype = CanonicalizeTypeIndex(type.supertype);
  switch (type.kind) {
    case TypeDefinition::kFunction: {
      const FunctionSig* original_sig = type.function_sig;
      CanonicalSig::Builder builder(&zone_, original_sig->return_count(),
                                    original_sig->parameter_count());
      for (ValueType ret : original_sig->returns()) {
        builder.AddReturn(CanonicalizeValueType(ret));
      }
      for (ValueType param : original_sig->parameters()) {
        builder.AddParam(CanonicalizeValueType(param));
      }
      CanonicalTypeIndex index{canonical_recgroup_start.index +
                               offset_in_recgroup};
      return CanonicalType(builder.Get(index), supertype, type.is_final,
                           type.is_shared);
    }
    case TypeDefinition::kStruct: {
      const StructType* original_type = type.struct_type;
      CanonicalStructType::Builder<Zone> builder(
          &zone_, original_type->field_count(), original_type->is_descriptor(),
          original_type->is_shared());
      for (uint32_t i = 0; i < original_type->field_count(); i++) {
        builder.AddField(CanonicalizeValueType(original_type->field(i)),
                         original_type->mutability(i),
                         original_type->field_offset(i));
      }
      builder.set_total_fields_size(original_type->total_fields_size());
      return CanonicalType(
          builder.Build(
              CanonicalStructType::Builder<Zone>::kUseProvidedOffsets),
          supertype, CanonicalizeTypeIndex(type.descriptor),
          CanonicalizeTypeIndex(type.describes), type.is_final, type.is_shared);
    }
    case TypeDefinition::kArray: {
      DCHECK_EQ(type.array_type->is_shared(), type.is_shared);
      CanonicalValueType element_type =
          CanonicalizeValueType(type.array_type->element_type());
      CanonicalArrayType* array_type = zone_.New<CanonicalArrayType>(
          element_type, type.array_type->mutability(), type.is_shared);
      return CanonicalType(array_type, supertype, type.is_final,
                           type.is_shared);
    }
    case TypeDefinition::kCont: {
      CanonicalTypeIndex canonical_index =
          CanonicalizeTypeIndex(type.cont_type->contfun_typeindex());
      CanonicalContType* canonical_cont =
          zone_.New<CanonicalContType>(canonical_index);
      return CanonicalType(canonical_cont, supertype, type.is_final,
                           type.is_shared);
    }
  }
  UNREACHABLE();
}

// Returns the index of the canonical representative of the first type in this
// group if it exists, and `CanonicalTypeIndex::Invalid()` otherwise.
CanonicalTypeIndex TypeCanonicalizer::FindCanonicalGroup(
    const CanonicalGroup& group) const {
  // Groups of size 0 do not make sense here; groups of size 1 should use
  // {CanonicalSingletonGroup} (see below).
  DCHECK_LT(1, group.types.size());
  auto it = canonical_groups_.find(group);
  return it == canonical_groups_.end() ? CanonicalTypeIndex::Invalid()
                                       : it->first;
}

// Returns the canonical index of the given group if it already exists.
CanonicalTypeIndex TypeCanonicalizer::FindCanonicalGroup(
    const CanonicalSingletonGroup& group) const {
  auto it = canonical_singleton_groups_.find(group);
  static_assert(kMaxCanonicalTypes <= kMaxInt);
  return it == canonical_singleton_groups_.end() ? CanonicalTypeIndex::Invalid()
                                                 : it->index;
}

size_t TypeCanonicalizer::EstimateCurrentMemoryConsumption() const {
  UPDATE_WHEN_CLASS_CHANGES(TypeCanonicalizer, 8032);
  // The storage of the canonical group's types is accounted for via the
  // allocator below (which tracks the zone memory).
  base::MutexGuard mutex_guard(&mutex_);
  size_t result = ContentSize(canonical_supertypes_);
  result += ContentSize(canonical_groups_);
  result += ContentSize(canonical_singleton_groups_);
  // Note: the allocator also tracks zone allocations of `canonical_types_`.
  result += allocator_.GetCurrentMemoryUsage();
  if (v8_flags.trace_wasm_offheap_memory) {
    PrintF("TypeCanonicalizer: %zu\n", result);
  }
  return result;
}

size_t TypeCanonicalizer::GetCurrentNumberOfTypes() const {
  base::MutexGuard mutex_guard(&mutex_);
  return canonical_supertypes_.size();
}

namespace {
MaybeDirectHandle<WeakFixedArray> MaybeGrowRtts(
    Isolate* isolate, Tagged<WeakFixedArray> old_rtts_raw,
    CanonicalTypeIndex id, AllocationType allocation) {
  // The fast path is non-handlified.

  // This invocation's {id} may be the next invocation's {old_length}, and
  // the {old_length * 3} computation below must not overflow.
  static_assert(kMaxCanonicalTypes <= kMaxInt / 3 - 1);
  // Canonical types are zero-indexed.
  const uint32_t length = id.index + 1;

  // Fast path: length is sufficient.
  const uint32_t old_length = old_rtts_raw->length().value();
  if (old_length >= length) return {};

  // Allocate a bigger WeakFixedArray, growing exponentially.
  const uint32_t new_length = std::max(old_length * 3 / 2, length);
  CHECK_LT(old_length, new_length);

  // Allocation can invalidate previous unhandled pointers.
  DirectHandle<WeakFixedArray> old_rtts{old_rtts_raw, isolate};
  old_rtts_raw = {};

  // We allocate the WeakFixedArray filled with undefined values, as we cannot
  // pass the cleared value in a handle (see https://crbug.com/364591622). We
  // overwrite the new entries via {MemsetTagged} afterwards.
  DirectHandle<WeakFixedArray> new_rtts =
      WeakFixedArray::New(isolate, new_length, allocation);
  WeakFixedArray::CopyElements(isolate, *new_rtts, 0, *old_rtts, 0, old_length);
  MemsetTagged(new_rtts->RawFieldOfFirstElement() + old_length, ClearedValue(),
               new_length - old_length);
  return new_rtts;
}

}  // namespace

// static
void TypeCanonicalizer::PrepareForCanonicalTypeId(Isolate* isolate,
                                                  CanonicalTypeIndex id,
                                                  SharedFlag shared) {
  DirectHandle<WeakFixedArray> new_rtts;
  if (MaybeGrowRtts(isolate, isolate->heap()->wasm_canonical_rtts(), id,
                    AllocationType::kOld)
          .ToHandle(&new_rtts)) {
    isolate->heap()->SetWasmCanonicalRtts(*new_rtts);
  }

  if (shared) {
    // Another thread may cause shared GC while holding this mutex. We have to
    // use a safepoint-aware MutexGuard here, otherwise the GC might wait
    // forever on this blocked thread.
    ParkedMutexGuard mutex_guard(
        isolate->main_thread_local_isolate(),
        isolate->shared_space_isolate()->wasm_shared_canonical_types_mutex());
    DirectHandle<WeakFixedArray> new_shared_rtts;
    if (MaybeGrowRtts(isolate,
                      isolate->shared_space_isolate()
                          ->heap()
                          ->wasm_shared_canonical_rtts(),
                      id, AllocationType::kSharedOld)
            .ToHandle(&new_shared_rtts)) {
      isolate->shared_space_isolate()->heap()->SetWasmSharedCanonicalRtts(
          *new_shared_rtts);
    }
  }
}

// static
void TypeCanonicalizer::ClearWasmCanonicalTypesForTesting(Isolate* isolate) {
  ReadOnlyRoots roots(isolate);
  isolate->heap()->SetWasmCanonicalRtts(roots.empty_weak_fixed_array());
  isolate->heap()->SetJSToWasmWrappers(
      isolate->heap()->empty_protected_weak_fixed_array());
}

SharedFlag TypeCanonicalizer::IsShared(CanonicalTypeIndex index) const {
  return canonical_types_[index]->is_shared;
}
bool TypeCanonicalizer::has_descriptor(CanonicalTypeIndex index) const {
  return canonical_types_[index]->descriptor.valid();
}
bool TypeCanonicalizer::is_descriptor(CanonicalTypeIndex index) const {
  return canonical_types_[index]->describes.valid();
}

#ifdef DEBUG
bool TypeCanonicalizer::Contains(const CanonicalSig* sig) const {
  base::MutexGuard mutex_guard(&mutex_);
  return zone_.Contains(sig);
}
#endif

}  // namespace v8::internal::wasm
