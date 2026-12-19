// Copyright 2020 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_WASM_WASM_SUBTYPING_H_
#define V8_WASM_WASM_SUBTYPING_H_

#if !V8_ENABLE_WEBASSEMBLY
#error This header should only be included if WebAssembly is enabled.
#endif  // !V8_ENABLE_WEBASSEMBLY

#include "src/wasm/value-type.h"

namespace v8::internal::wasm {

struct WasmModule;

V8_NOINLINE V8_EXPORT_PRIVATE bool IsSubtypeOfImpl(
    ValueType subtype, ValueType supertype, const WasmModule* sub_module,
    const WasmModule* super_module);
V8_NOINLINE V8_EXPORT_PRIVATE bool IsSubtypeOfImpl(
    HeapType sub_heap, HeapType super_heap, const WasmModule* sub_module,
    const WasmModule* super_module);
V8_NOINLINE V8_EXPORT_PRIVATE bool IsSubtypeOfImpl(
    CanonicalValueType subtype, CanonicalValueType supertype);

// Checks if type1, defined in module1, is equivalent with type2, defined in
// module2.
// Type equivalence (~) is described by the following rules:
// - Two numeric or generic types are equivalent iff they are equal.
// - Two indexed heap types are equivalent iff they are iso-recursively
//   equivalent (aka their canonicalized indices are equal).
V8_NOINLINE V8_EXPORT_PRIVATE bool EquivalentTypes(ValueType type1,
                                                   ValueType type2,
                                                   const WasmModule* module);
V8_NOINLINE V8_EXPORT_PRIVATE bool EquivalentTypes(ValueType type1,
                                                   ValueType type2,
                                                   const WasmModule* module1,
                                                   const WasmModule* module2);

V8_EXPORT_PRIVATE bool EquivalentIndices(ModuleTypeIndex index1,
                                         ModuleTypeIndex index2,
                                         const WasmModule* module);

// Checks if {subtype}, defined in {module1}, is a subtype of {supertype},
// defined in {module2}.
// Subtyping between value types is described by the following rules
// (structural subtyping):
// - numeric types are subtype-related iff they are equal.
// - (ref null ht1) <: (ref null ht2) iff ht1 <: ht2.
// - (ref ht1) <: (ref null? ht2) iff ht1 <: ht2.
// - rtt1 <: rtt2 iff rtt1 ~ rtt2.
// For heap types, the following subtyping rules hold:
// - The abstract heap types form the following type hierarchies:
//
//                   any               func         extern      waitqueue
//               /        \             |             |             |
//             eq          \          nofunc       noextern    nowaitqueue
//          /   |   \       \
//       i31  array  struct  string
//          \___|______|_____/
//                  |
//                 none
//
// - All functions are subtypes of func.
// - All structs are subtypes of struct.
// - All arrays are subtypes of array.
// - An indexed heap type h1 is a subtype of indexed heap type h2 if h2 is
//   transitively an explicit canonical supertype of h1.
// Note that {any} includes references introduced by the host which belong to
// none of any's subtypes (e.g. JS objects).
V8_INLINE bool IsSubtypeOf(ValueType subtype, ValueType supertype,
                           const WasmModule* sub_module,
                           const WasmModule* super_module) {
  if (subtype == supertype && sub_module == super_module) return true;
  return IsSubtypeOfImpl(subtype, supertype, sub_module, super_module);
}

// Fast check for trivial subtyping: exact equality, or (ref H) <: (ref null H)
// for the same heap type H (common in WasmGC). {kIsNullableBit} is always 0 for
// non-reference types, so this folds to {subtype == supertype} when {supertype}
// is a non-nullable constant.
V8_INLINE constexpr bool IsTrivialSubtypeOf(ValueType subtype,
                                            ValueType supertype) {
  uint32_t sub = subtype.raw_bit_field();
  uint32_t super = supertype.raw_bit_field();
  return (sub | (super & ValueTypeBase::kIsNullableBit)) == super;
}

// Checks if {subtype} is a subtype of {supertype} (both defined in {module}).
// TODO(369369573): Make sure this overload is not misused.
V8_INLINE bool IsSubtypeOf(ValueType subtype, ValueType supertype,
                           const WasmModule* module) {
  // If the types are trivially identical, exit early.
  if (V8_LIKELY(subtype == supertype)) return true;
  return IsSubtypeOfImpl(subtype, supertype, module, module);
}

V8_INLINE bool IsSubtypeOf(CanonicalValueType subtype,
                           CanonicalValueType supertype) {
  if (subtype == supertype) return true;
  return IsSubtypeOfImpl(subtype, supertype);
}

// Checks if {subtype} is a subtype of {supertype} (both defined in {module}).
V8_INLINE bool IsHeapSubtypeOf(HeapType subtype, HeapType supertype,
                               const WasmModule* module) {
  // If the types are trivially identical, exit early.
  if (V8_LIKELY(subtype == supertype)) return true;
  return IsSubtypeOfImpl(subtype, supertype, module, module);
}

V8_INLINE bool HeapTypesUnrelated(HeapType heap1, HeapType heap2,
                                  const WasmModule* module) {
  if (heap1.is_bottom() || heap2.is_bottom()) return true;
  if (heap1.is_top() || heap2.is_top()) return false;
  if (heap1.is_shared() != heap2.is_shared()) return true;
  if (heap1.can_be_i31() && heap2.can_be_i31()) return false;
  HeapType h1 = heap1.AsNonI31();
  HeapType h2 = heap2.AsNonI31();
  if (h1.is_none_type() || h2.is_none_type()) return true;
  return !IsHeapSubtypeOf(h1, h2, module) && !IsHeapSubtypeOf(h2, h1, module);
}

// Checks whether {subtype_index} is valid as a declared subtype of
// {supertype_index}.
// - Both type must be of the same kind (function, struct, or array).
// - Both type must have the same {is_shared} flag.
// - Structs: Subtype must have at least as many fields as supertype,
//   covariance for respective immutable fields, equivalence for respective
//   mutable fields.
// - Arrays: subtyping of respective element types for immutable arrays,
//   equivalence of element types for mutable arrays.
// - Functions: equal number of parameter and return types. Contravariance for
//   respective parameter types, covariance for respective return types.
V8_EXPORT_PRIVATE bool ValidSubtypeDefinition(ModuleTypeIndex subtype_index,
                                              ModuleTypeIndex supertype_index,
                                              const WasmModule* module);

struct TypeInModule {
  ValueType type;
  const WasmModule* module;

  TypeInModule(ValueType type, const WasmModule* module)
      : type(type), module(module) {}

  TypeInModule() : TypeInModule(kWasmBottom, nullptr) {}

  bool operator==(const TypeInModule& other) const {
    return type == other.type && module == other.module;
  }
};

inline std::ostream& operator<<(std::ostream& oss, TypeInModule type) {
  return oss << type.type.name() << "@"
             << reinterpret_cast<intptr_t>(type.module);
}

// Returns the common ancestor of {type1} and {type2}. Returns kTop if they
// don't have a common ancestor.
V8_EXPORT_PRIVATE TypeInModule Union(ValueType type1, ValueType type2,
                                     const WasmModule* module);

V8_EXPORT_PRIVATE TypeInModule Intersection(ValueType type1, ValueType type2,
                                            const WasmModule* module);

// Returns the matching abstract null type (none, nofunc, noextern, ...).
ValueType ToNullSentinel(TypeInModule type);

// Returns the matching top type (any, func, extern, ...).
ValueType ToTopType(ValueType type);

// Returns if two types share the same type hierarchy (any, extern, funcref).
V8_EXPORT_PRIVATE bool IsSameTypeHierarchy(HeapType type1, HeapType type2);

}  // namespace v8::internal::wasm

#endif  // V8_WASM_WASM_SUBTYPING_H_
