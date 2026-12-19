// Copyright 2012 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_IC_STUB_CACHE_H_
#define V8_IC_STUB_CACHE_H_

#include <algorithm>
#include <type_traits>

#include "include/v8-callbacks.h"
#include "src/base/bits.h"
#include "src/objects/name.h"
#include "src/objects/smi.h"
#include "src/objects/tagged-value.h"

namespace v8 {
namespace internal {

// The stub cache is used for megamorphic property accesses.
// It maps (map, name, type) to property access handlers, or (in the load stub
// cache) to validity-cell-guarded inlined prototype load results. The cache
// does not need explicit invalidation when a prototype chain is modified,
// since handlers and inline entries verify the chain via validity cells.

class SCTableReference {
 public:
  Address address() const { return address_; }

 private:
  explicit SCTableReference(Address address) : address_(address) {}

  Address address_;

  friend class PrototypeHasCache;
  friend class StubCache;
};

class V8_EXPORT_PRIVATE StubCache {
 public:
  // An entry is either empty (all fields zero, i.e. Smi::zero()) or holds a
  // valid name, map, and either a handler (with {validity_cell} == Smi::zero())
  // or a validity-cell-guarded inlined prototype load result. Generated code
  // and Get() only read {value} after both {key} and {map} matched, which never
  // happens for an empty entry.
  static constexpr size_t kEntrySize = 4 * kTaggedSize;
  // Align tables to a CPU cache line so each power-of-two Entry stays within a
  // single cache line and never straddles cache-line boundaries.
  static constexpr size_t kTableAlignment = PROCESSOR_CACHE_LINE_SIZE;
  struct alignas(kEntrySize) Entry {
    // {key} is a tagged Name pointer.
    StrongTaggedValue key;
    // {map} is a tagged Map pointer, placed adjacent to {key} so 64-bit
    // pointer-compressed builds can compare (key, map) in a single 64-bit load.
    StrongTaggedValue map;
    // Normal handler (Smi or HeapObject/weak) when {validity_cell} ==
    // Smi::zero(); otherwise a strong non-young main-cage HeapObject inline
    // prototype load result (never a Smi).
    TaggedValue value;
    // Smi::zero() for normal handler entries; otherwise a strong tagged
    // pointer to the old-space prototype-chain validity Cell guarding {value}.
    StrongTaggedValue validity_cell;
  };
  static_assert(sizeof(Entry) == kEntrySize);
  static_assert(base::bits::IsPowerOfTwo(sizeof(Entry)));
  static_assert(kTableAlignment % kEntrySize == 0);
  static_assert(offsetof(Entry, key) == 0);
  static_assert(offsetof(Entry, map) == kTaggedSize);

  // Access cache for entry hash(name, map). Pass a valid old-space Cell as
  // {validity_cell} to store an inlined non-Smi prototype load result.
  void Set(Tagged<Name> name, Tagged<Map> map, Tagged<MaybeObject> value,
           Tagged<Object> validity_cell = Smi::zero());
  // Returns the cached handler for (name, map), or an empty MaybeObject on miss
  // or if the matching entry holds an inlined prototype load result rather than
  // a handler.
  Tagged<MaybeObject> Get(Tagged<Name> name, Tagged<Map> map);
  // Clear the lookup table (@ mark compact collection).
  void Clear();

  enum Table { kPrimary, kSecondary };

  SCTableReference key_reference(StubCache::Table table) {
    return SCTableReference(
        reinterpret_cast<Address>(&first_entry(table)->key));
  }

  SCTableReference map_reference(StubCache::Table table) {
    return SCTableReference(
        reinterpret_cast<Address>(&first_entry(table)->map));
  }

  SCTableReference value_reference(StubCache::Table table) {
    return SCTableReference(
        reinterpret_cast<Address>(&first_entry(table)->value));
  }

  StubCache::Entry* first_entry(StubCache::Table table) {
    switch (table) {
      case StubCache::kPrimary:
        return StubCache::primary_;
      case StubCache::kSecondary:
        return StubCache::secondary_;
    }
    UNREACHABLE();
  }

  Isolate* isolate() { return isolate_; }

  // Setting kCacheIndexShift to Name::Hash::HashBits::kShift is convenient
  // because it causes the bit field inside the hash field to get shifted out
  // implicitly. Note that kCacheIndexShift must not get too large, because
  // sizeof(Entry) needs to be a multiple of 1 << kCacheIndexShift (see
  // the static_assert below, in {entry(...)}).
  static const int kCacheIndexShift = Name::Hash::HashBits::kShift;

  static const int kPrimaryTableBits = 12;
  static const int kPrimaryTableSize = (1 << kPrimaryTableBits);
  static const int kSecondaryTableBits = 10;
  static const int kSecondaryTableSize = (1 << kSecondaryTableBits);

  static_assert(base::bits::IsPowerOfTwo(kPrimaryTableSize));
  static_assert(base::bits::IsPowerOfTwo(kSecondaryTableSize));

  static int PrimaryOffsetForTesting(Tagged<Name> name, Tagged<Map> map);
  static int SecondaryOffsetForTesting(Tagged<Name> name, Tagged<Map> map);

  // The constructor is made public only for the purposes of testing.
  explicit StubCache(Isolate* isolate);
  StubCache(const StubCache&) = delete;
  StubCache& operator=(const StubCache&) = delete;

 private:
  // The stub cache has a primary and secondary level.  The two levels have
  // different hashing algorithms in order to avoid simultaneous collisions
  // in both caches.  Unlike a probing strategy (quadratic or otherwise) the
  // update strategy on updates is fairly clear and simple:  Any live existing
  // entry in the primary cache is moved to the secondary cache (already-
  // invalidated inline entries are discarded instead), and secondary cache
  // entries are overwritten.

  // Hash algorithm for the primary table.  This algorithm is replicated in
  // assembler for every architecture.  Returns an index into the table that
  // is scaled by 1 << kCacheIndexShift.
  static int PrimaryOffset(Tagged<Name> name, Tagged<Map> map);

  // Hash algorithm for the secondary table.  This algorithm is replicated in
  // assembler for every architecture.  Returns an index into the table that
  // is scaled by 1 << kCacheIndexShift.
  static int SecondaryOffset(Tagged<Name> name, Tagged<Map> map);

  // Compute the entry for a given offset in exactly the same way as
  // we do in generated code.  We generate an hash code that already
  // ends in Name::Hash::HashBits::kShift 0s.  Then we multiply it so it is a
  // multiple of sizeof(Entry).  This makes it easier to avoid making mistakes
  // in the hashed offset computations.
  static Entry* entry(Entry* table, int offset) {
    // The size of {Entry} must be a multiple of 1 << kCacheIndexShift.
    static_assert((sizeof(*table) >> kCacheIndexShift) << kCacheIndexShift ==
                  sizeof(*table));
    const int multiplier = sizeof(*table) >> kCacheIndexShift;
    return reinterpret_cast<Entry*>(reinterpret_cast<Address>(table) +
                                    offset * multiplier);
  }

 private:
  alignas(kTableAlignment) Entry primary_[kPrimaryTableSize];
  alignas(kTableAlignment) Entry secondary_[kSecondaryTableSize];
  Isolate* isolate_;

  friend class Isolate;
  friend class SCTableReference;
};

// Memoizes prototype chain lookup results for megamorphic `in` checks, keyed
// by a prototype validity cell and a unique name. Because a validity cell is
// invalidated whenever its prototype chain or any object on it changes,
// entries need no explicit invalidation and are shared across receiver maps
// with the same prototype. Like StubCache, the table holds weak references to
// old or read-only space objects and is cleared on every full GC.
class V8_EXPORT_PRIVATE PrototypeHasCache {
 public:
  // An empty entry stores Smi zero in every field, while a populated entry
  // holds a unique name, a validity cell, and a boolean result.
  struct Entry {
    StrongTaggedValue name;
    StrongTaggedValue validity_cell;
    StrongTaggedValue result;
  };

  // Generated code reuses the primary StubCache hash and scales the index to
  // the Entry stride, so Entry alignment must match StubCache.
  static constexpr int kTableBits = 9;
  static constexpr int kTableSize = 1 << kTableBits;
  static_assert(sizeof(Entry) == 3 * kTaggedSize);
  static_assert(sizeof(Entry) % (1 << StubCache::kCacheIndexShift) == 0);

  PrototypeHasCache() = default;
  PrototypeHasCache(const PrototypeHasCache&) = delete;
  PrototypeHasCache& operator=(const PrototypeHasCache&) = delete;

  static PrototypeHasCache* New();
  static void Delete(PrototypeHasCache* cache);

  void Clear() { std::ranges::fill(entries_, Entry{}); }

  SCTableReference table_reference() {
    return SCTableReference(reinterpret_cast<Address>(entries_));
  }

 private:
  Entry entries_[kTableSize] = {};
};
static_assert(std::is_trivially_destructible_v<PrototypeHasCache>);

}  // namespace internal
}  // namespace v8

#endif  // V8_IC_STUB_CACHE_H_
