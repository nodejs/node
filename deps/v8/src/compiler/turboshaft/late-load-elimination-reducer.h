// Copyright 2023 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_COMPILER_TURBOSHAFT_LATE_LOAD_ELIMINATION_REDUCER_H_
#define V8_COMPILER_TURBOSHAFT_LATE_LOAD_ELIMINATION_REDUCER_H_

#include <limits>
#include <optional>

#include "src/base/compiler-specific.h"
#include "src/base/doubly-threaded-list.h"
#include "src/base/intrusive-set.h"
#include "src/compiler/turboshaft/analyzer-iterator.h"
#include "src/compiler/turboshaft/assembler.h"
#include "src/compiler/turboshaft/graph.h"
#include "src/compiler/turboshaft/index.h"
#include "src/compiler/turboshaft/loop-finder.h"
#include "src/compiler/turboshaft/operations.h"
#include "src/compiler/turboshaft/opmasks.h"
#include "src/compiler/turboshaft/phase.h"
#include "src/compiler/turboshaft/representations.h"
#include "src/compiler/turboshaft/sidetable.h"
#include "src/compiler/turboshaft/snapshot-table-opindex.h"
#include "src/compiler/turboshaft/utils.h"
#include "src/zone/zone-containers.h"
#include "src/zone/zone.h"

namespace v8::internal::compiler::turboshaft {

#include "src/compiler/turboshaft/define-assembler-macros.inc"

#ifdef DEBUG
#define TRACE(x)                                    \
  do {                                              \
    if (v8_flags.turboshaft_trace_load_elimination) \
      StdoutStream() << x << std::endl;             \
  } while (false)
#else
#define TRACE(x)
#endif

// Design doc:
// https://docs.google.com/document/d/1AEl4dATNLu8GlLyUBQFXJoCxoAT5BeG7RCWxoEtIBJE/edit?usp=sharing

// Load Elimination removes redundant loads. Loads can be redundant because:
//
//   - they follow a store to the same address. For instance:
//
//       x.a = 42;
//       y = x.a;
//
//   - or, they follow the same load. For instance:
//
//       y = x.a;
//       z = x.a;
//
// The "annoying" part of load elimination is that object can alias, and stores
// to dynamically computed indices tend to invalidate the whole state. For
// instance, if we don't know anything about aliasing regarding `a` and `b`,
// then, in this situation:
//
//     x.a = 42
//     y.a = 25
//     z = x.a
//
// We can't load-eliminate `z = x.a`, since `y` could alias with `x`, and `y.a =
// 25` could have overwritten `x.a`. Similarly, if we have something like:
//
//     x[0] = 42
//     y[i] = 25
//     z = x[0]
//
// We can't load-eliminate `z = x[0]`, since `y` could alias with `x`, and
// `y[i]` thus have overwritten `x[0]`.
//
//
// Implementation:
//
//   - In a `MemoryContentTable` (a SnapshotTable), we keep track of known
//     memory values.
//     * When we visit a Store:
//       + if it's to a constant offset, we invalidate all of the known values
//         at the same offset (for all bases).
//       + if it's to a dynamic index, we invalidate everything (because things
//         could alias).
//       We then update the known value at the address of the store.
//     * When we visit a Call, we invalidate everything (since the function
//       called could change any memory through aliases).
//     * When we visit a Load:
//       + if there is a known value at the address, we replace the Load by this
//         value.
//       + otherwise, the result of the Load becomes the known value at the load
//         address.
//
//   - We keep track (using a ChangeTrackingSparseOpIndexSnapshotTable) of some
//     objects that are known to not alias with anything: freshly allocated
//     objects, until they are passed to a function call, stored in an object,
//     or flow in a Phi. When storing in a fresh object, we only need to
//     invalidate things in the same object, leaving the rest of the state
//     untouched. When storing in a non-fresh object, we don't invalidate the
//     state for fresh objects.
//
//   - We keep track (using a SparseOpIndexSnapshotTable) of the maps of some
//     objects (which we get from AssumeMap operations, which are inserted when
//     lowering CheckMaps). We use them to know if some objects can alias or
//     not: 2 objects with different maps cannot alias.
//
//   - When a loop contains a Store or a Call, it could invalidate previously
//     eliminated loads in the beginning of the loop. Thus, once we reach the
//     end of a loop, we recompute the header's snapshot using {header,
//     backedge} as predecessors, and if anything is invalidated by the
//     backedge, we revisit the loop.
//
// How we "keep track" of objects:
//
// We need the following operation:
//     1. Load the value for a {base, index, offset}.
//     2. Store that {base, index, offset} = value
//     3. Invalidate everything at a given offset + everything at an index (for
//        when storing to a base that could alias with other things).
//     4. Invalidate everything in a base (for when said base is passed to a
//        function, or when there is an indexed store in this base).
//     5. Invalidate everything (for an indexed store into an arbitrary base)
//
// To have 1. in constant time, we maintain a global hashmap (`all_keys_`) from
// MemoryAddress (= {base, index, offset, element_size_log2,
// MemoryRepresentation}) to Keys, and from these Keys, we have constant-time
// lookup in the SnapshotTable.
// To have 3. efficiently, we maintain a Map from offsets to lists of every
// maybe-aliasing MemoryAddress with a mutable value at this offset
// (`offset_keys_`), and a list of maybe-aliasing indexed keys (`index_keys_`).
// To have 4. efficiently, we have a similar map from bases to lists of every
// MemoryAddress with a mutable value at this base (`base_keys_`).
// For 5., we partition bases that currently have at least one mutable value
// into disjoint intrusive sets (`maybe_aliasing_bases_` and
// `non_aliasing_bases_`), so `InvalidateMaybeAliasing` only visits non-empty
// maybe-aliasing bases and `InvalidateEverything` only visits non-empty bases.

// MapMask and related functions are an attempt to avoid having to store sets of
// maps for each AssumeMap that we encounter by compressing all of the maps into
// a single uint64_t.
//
// For each object, we keep in a MapMaskAndOr the "minimum" and "maximum" of
// all of its potential maps, where
//   - "or_" is computed using the union (logical or) of all of its potential
//     maps.
//   - "and_" is computed using the intersection (logical and) of all of its
//     potential maps.
//
// Then, given two objects A and B, if A.and_ has a bit set that isn't set in
// B.or_, it means that all of the maps of A have a bit that none of the maps of
// B have, ie, A and B are guaranteed to not have a map in common.
using MapMask = uint64_t;
constexpr MapMask kStringMapMask = 1;
struct MapMaskAndOr {
  MapMask or_ = 0;
  MapMask and_ = -1ull;

  bool is_empty() const { return or_ == 0 && and_ == -1ull; }
  bool could_be_string() const {
    return is_empty() || (or_ & kStringMapMask) != 0;
  }

  bool operator==(const MapMaskAndOr& other) const {
    return or_ == other.or_ && and_ == other.and_;
  }

  bool operator!=(const MapMaskAndOr& other) const { return !(*this == other); }
};
inline bool is_empty(MapMaskAndOr minmax) { return minmax.is_empty(); }
inline MapMask ComputeMapHash(MapRef map) {
  // `map.hash_value()` is probably not a good enough hash, since most user maps
  // will have the same upper bits, so we re-hash. We're using xorshift64* (from
  // "An experimental exploration of Marsaglia’s xorshift generators, scrambled"
  // by Vigna in ACM Transactions on Mathematical Software, Volume 42).
  // Reserve bit 0 to record whether {map} is a String map (which GC can
  // transition in-place).
  MapMask hash = map.hash_value();
  hash ^= hash >> 12;
  hash ^= hash << 25;
  hash ^= hash >> 27;
  hash = (hash * 0x2545f4914f6cdd1d) & ~kStringMapMask;
  if (map.IsStringMap()) hash |= kStringMapMask;
  return hash;
}
inline MapMaskAndOr ComputeMinMaxHash(ZoneRefSet<Map> maps) {
  MapMaskAndOr minmax;
  for (MapRef map : maps) {
    MapMask hash = ComputeMapHash(map);
    minmax.or_ |= hash;
    minmax.and_ &= hash;
  }
  return minmax;
}
inline MapMaskAndOr CombineMinMax(MapMaskAndOr a, MapMaskAndOr b) {
  return {a.or_ | b.or_, a.and_ & b.and_};
}
// Returns true if {a} and {b} could have a map in common.
inline bool CouldHaveSameMap(MapMaskAndOr a, MapMaskAndOr b) {
  return ((a.and_ & b.or_) == a.and_) && ((b.and_ & a.or_) == b.and_);
}

struct MemoryAddress {
  OpIndex base;
  OptionalOpIndex index;
  int32_t offset;
  uint8_t element_size_log2;
  MemoryRepresentation representation;

  MemoryAddress(OpIndex base, OptionalOpIndex index, int32_t offset,
                uint8_t element_size_log2, MemoryRepresentation representation)
      : base(base),
        index(index),
        offset(offset),
        element_size_log2(element_size_log2),
        representation(Canonicalize(representation)) {}

  bool operator==(const MemoryAddress& other) const {
    return base == other.base && index == other.index &&
           offset == other.offset &&
           element_size_log2 == other.element_size_log2 &&
           representation == other.representation;
  }

  template <typename H>
  friend H AbslHashValue(H h, const MemoryAddress& mem) {
    return H::combine(std::move(h), mem.base, mem.index, mem.offset,
                      mem.element_size_log2, mem.representation.value());
  }

 private:
  // We want to be able to eliminate loads with different tagged/compressed
  // representations. Therefore we canonicalize the representation before
  // creating a MemoryAddress.
  static MemoryRepresentation Canonicalize(MemoryRepresentation repr) {
    switch (repr) {
      case MemoryRepresentation::TaggedSigned():
      case MemoryRepresentation::TaggedPointer():
        return MemoryRepresentation::AnyTagged();
      case MemoryRepresentation::UncompressedTaggedSigned():
      case MemoryRepresentation::UncompressedTaggedPointer():
        return MemoryRepresentation::AnyUncompressedTagged();
      default:
        return repr;
    }
  }
};
std::ostream& operator<<(std::ostream& os, const MemoryAddress& mem);

// Compact 32-bit representation of `{OpIndex value, bool is_immutable}`.
//
// Immutability is not a property of the `MemoryAddress`. Instead it's a
// property established at some point in the graph (e.g. after a map check).
// Any dominated code can then assume it's immutable (even loads that aren't
// marked as such). If the immutability property doesn't hold anymore, code
// that relies on it would get deoptimized.
class MemorySlotValue {
 public:
  constexpr MemorySlotValue() = default;

  constexpr MemorySlotValue(OpIndex value, bool is_immutable)
      : raw_(base::bit_cast<uint32_t>(value) |
             (is_immutable ? kImmutableBit : 0)) {
    DCHECK(value.valid());
    DCHECK_EQ(base::bit_cast<uint32_t>(value) & kImmutableBit, 0);
    DCHECK_NE(raw_ | kImmutableBit, kInvalid);
  }

  constexpr bool valid() const { return raw_ != kInvalid; }

  constexpr OpIndex value() const {
    DCHECK(valid());
    OpIndex result = base::bit_cast<OpIndex>(raw_ & ~kImmutableBit);
    SLOW_DCHECK(result.CheckInvariants());
    return result;
  }

  constexpr bool is_immutable() const {
    DCHECK(valid());
    return (raw_ & kImmutableBit) != 0;
  }

  constexpr bool has_mutable_value() const {
    return valid() && !is_immutable();
  }

  // Intersects two slot values: keeps the `OpIndex` only if both agree (and
  // `is_immutable` only if both are immutable), otherwise returns invalid.
  constexpr MemorySlotValue Intersect(MemorySlotValue other) const {
    // Since no valid slot has `raw_ | kImmutableBit == kInvalid`, any
    // difference outside `kImmutableBit` means mismatched or invalid values.
    if ((raw_ ^ other.raw_) > kImmutableBit) {
      return MemorySlotValue{};
    }
    return MemorySlotValue(raw_ & other.raw_);
  }

  constexpr bool operator==(const MemorySlotValue&) const = default;

 private:
  explicit constexpr MemorySlotValue(uint32_t raw) : raw_(raw) {}

  // Valid `OpIndex` offsets are multiples of `sizeof(OperationStorageSlot)`
  // (8), so bit 0 (LSB) is always 0 and we encode `is_immutable` there to keep
  // this class 4 bytes.
  static constexpr uint32_t kImmutableBit = 1;
  static constexpr uint32_t kInvalid =
      base::bit_cast<uint32_t>(OpIndex::Invalid());
  static_assert(sizeof(OperationStorageSlot) == 8);
  static_assert(kInvalid == std::numeric_limits<uint32_t>::max());

  uint32_t raw_ = kInvalid;
};
static_assert(!MemorySlotValue{}.valid());
// Keep `MemorySlotValue` 32-bit: it is stored per key in `SnapshotTable` logs
// and merge buffers, so growing it can significantly increase peak compile
// memory on large merges.
static_assert(sizeof(MemorySlotValue) == 4);

struct BaseData;
class MemoryContentTable;

struct KeyData {
  using Key = SnapshotTableKey<MemorySlotValue, KeyData>;
  MemoryAddress mem;
  // Cached pointer to the BaseData for `mem.base` (populated for mutable keys
  // on first insertion into `base_keys_`).
  BaseData* base_data = nullptr;
  // Pointers to the previous and the next Keys at the same base.
  Key* prev_same_base = nullptr;
  Key next_same_base = {};
  // Pointers to either the next/previous Keys at the same offset.
  Key* prev_same_offset = nullptr;
  Key next_same_offset = {};
};

struct OffsetListTraits {
  using T = SnapshotTable<MemorySlotValue, KeyData>::Key;
  static T** prev(T t) { return &(t.data().prev_same_offset); }
  static T* next(T t) { return &(t.data().next_same_offset); }
  static bool non_empty(T t) { return t.valid(); }
};

struct BaseListTraits {
  using T = SnapshotTable<MemorySlotValue, KeyData>::Key;
  static T** prev(T t) { return &(t.data().prev_same_base); }
  static T* next(T t) { return &(t.data().next_same_base); }
  static bool non_empty(T t) { return t.valid(); }
};

struct BaseData {
  using Key = SnapshotTable<MemorySlotValue, KeyData>::Key;
  explicit BaseData(OpIndex base) : base(base) {}
  // List of every value at this base that has an offset rather than an index.
  v8::base::DoublyThreadedList<Key, BaseListTraits> with_offsets;
  // List of every value at this base that has a valid index.
  v8::base::DoublyThreadedList<Key, BaseListTraits> with_indices;
  OpIndex base;
  base::IntrusiveSetIndex maybe_aliasing_index = {};
  base::IntrusiveSetIndex non_aliasing_index = {};

  bool empty() const { return with_offsets.empty() && with_indices.empty(); }
};
static_assert(std::is_trivially_destructible_v<BaseData>);

struct GetMaybeAliasingBaseIndex {
  base::IntrusiveSetIndex& operator()(BaseData* base_data) const {
    return base_data->maybe_aliasing_index;
  }
};

struct GetNonAliasingBaseIndex {
  base::IntrusiveSetIndex& operator()(BaseData* base_data) const {
    return base_data->non_aliasing_index;
  }
};

class NonAliasingObjectsTable
    : public ChangeTrackingSparseOpIndexSnapshotTable<NonAliasingObjectsTable,
                                                      bool, OpIndex> {
 public:
  explicit NonAliasingObjectsTable(Zone* zone)
      : ChangeTrackingSparseOpIndexSnapshotTable(zone) {}

  void SetMemoryTable(MemoryContentTable* memory) {
    DCHECK_NULL(memory_);
    DCHECK_NOT_NULL(memory);
    memory_ = memory;
  }

  void OnNewKey(Key key, bool value) { DCHECK(!value); }

  void OnValueChange(Key key, bool old_value, bool new_value);

 private:
  MemoryContentTable* memory_ = nullptr;
};

class LoadEliminationReplacement {
 public:
  enum class Kind {
    kNone,             // We don't replace the operation
    kLoadElimination,  // We load eliminate a load operation
    // The following replacements are used for the special case optimization:
    // TruncateWord64ToWord32(
    //     BitcastTaggedToWordPtrForTagAndSmiBits(Load(x, Tagged)))
    // =>
    // Load(x, Int32)
    //
    kTaggedLoadToInt32Load,     // Turn a tagged load into a direct int32 load.
    kTaggedBitcastElimination,  // Remove this (now unused) bitcast.
    kInt32TruncationElimination,  // Replace truncation by the updated load.
  };

  LoadEliminationReplacement() : kind_(Kind::kNone), replacement_() {}

  static LoadEliminationReplacement None() {
    return LoadEliminationReplacement{};
  }
  static LoadEliminationReplacement LoadElimination(OpIndex replacement) {
    DCHECK(replacement.valid());
    return LoadEliminationReplacement{Kind::kLoadElimination, replacement};
  }
  static LoadEliminationReplacement TaggedLoadToInt32Load() {
    return LoadEliminationReplacement{Kind::kTaggedLoadToInt32Load, {}};
  }
  static LoadEliminationReplacement TaggedBitcastElimination() {
    return LoadEliminationReplacement{Kind::kTaggedBitcastElimination, {}};
  }
  static LoadEliminationReplacement Int32TruncationElimination(
      OpIndex replacement) {
    return LoadEliminationReplacement{Kind::kInt32TruncationElimination,
                                      replacement};
  }

  bool IsNone() const { return kind_ == Kind::kNone; }
  bool IsLoadElimination() const { return kind_ == Kind::kLoadElimination; }
  bool IsTaggedLoadToInt32Load() const {
    return kind_ == Kind::kTaggedLoadToInt32Load;
  }
  bool IsTaggedBitcastElimination() const {
    return kind_ == Kind::kTaggedBitcastElimination;
  }
  bool IsInt32TruncationElimination() const {
    return kind_ == Kind::kInt32TruncationElimination;
  }
  OpIndex replacement() const { return replacement_; }

 private:
  LoadEliminationReplacement(Kind kind, OpIndex replacement)
      : kind_(kind), replacement_(replacement) {}

  Kind kind_;
  OpIndex replacement_;
};

V8_EXPORT_PRIVATE bool IsInt32TruncatedLoadPattern(
    const Graph& graph, OpIndex change_idx, const ChangeOp& change,
    OpIndex* bitcast_idx = nullptr, OpIndex* load_idx = nullptr);

class MemoryContentTable
    : public ChangeTrackingSnapshotTable<MemoryContentTable, MemorySlotValue,
                                         KeyData> {
 public:
  using Replacement = LoadEliminationReplacement;
  explicit MemoryContentTable(
      Zone* zone, NonAliasingObjectsTable& non_aliasing_objects,
      SparseOpIndexSnapshotTable<MapMaskAndOr>& object_maps,
      FixedOpIndexSidetable<Replacement>& replacements)
      : ChangeTrackingSnapshotTable(zone),
        non_aliasing_objects_(non_aliasing_objects),
        object_maps_(object_maps),
        replacements_(replacements),
        all_keys_(zone),
        base_keys_(zone),
        offset_keys_(zone),
        maybe_aliasing_bases_(zone),
        non_aliasing_bases_(zone) {
    non_aliasing_objects_.SetMemoryTable(this);
  }

  void OnNewKey(Key key, MemorySlotValue value) {
    if (value.has_mutable_value()) {
      AddKeyInBaseOffsetMaps(key);
    }
  }

  void OnValueChange(Key key, MemorySlotValue old_value,
                     MemorySlotValue new_value) {
    DCHECK_NE(old_value, new_value);
    if (old_value.has_mutable_value() && !new_value.has_mutable_value()) {
      RemoveKeyFromBaseOffsetMaps(key);
    } else if (!old_value.has_mutable_value() &&
               new_value.has_mutable_value()) {
      AddKeyInBaseOffsetMaps(key);
    } else {
      DCHECK_EQ(old_value.has_mutable_value(), new_value.has_mutable_value());
    }
  }

  // Invalidate all previous known memory that could alias with {store}.
  void Invalidate(const StoreOp& store) {
    Invalidate(store.base(), store.index(), store.offset);
  }

  void Invalidate(OpIndex base, OptionalOpIndex index, int32_t offset) {
    TRACE("> MemoryContentTable: Invalidating based on "
          << base << ", " << index << ", " << offset);
    base = ResolveBase(base);

    if (non_aliasing_objects_.Get(base)) {
      TRACE(">> base is non-aliasing");
      // Since {base} is non-aliasing, it's enough to just iterate the values at
      // this base.
      auto base_keys = base_keys_.find(base);
      if (base_keys == base_keys_.end()) return;
      BaseData* base_data = base_keys->second;
      for (auto it = base_data->with_offsets.begin();
           it != base_data->with_offsets.end();) {
        Key key = *it;
        DCHECK_EQ(key.data().mem.base, base);
        DCHECK(!key.data().mem.index.valid());
        if (index.valid() || offset == key.data().mem.offset) {
          // Overwrites {key}.
          it = base_data->with_offsets.RemoveAt(it);
          TRACE(">>> invalidating " << key.data().mem);
          InvalidateMutable(key);
        } else {
          ++it;
        }
      }
      // Invalidating all of the value with valid Index at base {base}.
      for (auto it = base_data->with_indices.begin();
           it != base_data->with_indices.end();) {
        Key key = *it;
        DCHECK(key.data().mem.index.valid());
        it = base_data->with_indices.RemoveAt(it);
        InvalidateMutable(key);
      }
    } else {
      TRACE(">> base is maybe-aliasing");
      // {base} could alias with other things, so we iterate the whole state.
      if (index.valid()) {
        // {index} could be anything, so we invalidate everything.
        TRACE(">> Invalidating everything because of valid index");
        return InvalidateMaybeAliasing(base);
      }

      // Invalidating all maybe-aliasing values with valid Index.
      for (auto it = index_keys_.begin(); it != index_keys_.end();) {
        Key key = *it;
        DCHECK(!non_aliasing_objects_.Get(key.data().mem.base));
        it = index_keys_.RemoveAt(it);
        TRACE(">>> Invalidating indexed memory " << key.data().mem);
        InvalidateMutable(key);
      }

      TRACE(">>> Invalidating everything maybe-aliasing at offset " << offset);
      InvalidateAtOffset(offset, base);
    }
  }

  // Invalidates all Keys that are not known as non-aliasing.
  void InvalidateMaybeAliasing(
      OptionalOpIndex base = OptionalOpIndex::Nullopt()) {
    TRACE(">> InvalidateMaybeAliasing");
    DCHECK_IMPLIES(base.has_value(),
                   !non_aliasing_objects_.Get(ResolveBase(base.value())));
    if (maybe_aliasing_bases_.empty()) return;
    MapMaskAndOr base_maps =
        base.has_value() ? object_maps_.Get(base.value()) : MapMaskAndOr{};
    for (BaseData* base_data : maybe_aliasing_bases_) {
      OpIndex other_base = base_data->base;
      DCHECK(!base_data->empty());
      DCHECK(!non_aliasing_bases_.Contains(base_data));
      DCHECK(!non_aliasing_objects_.Get(other_base));
      if (base.has_value() &&
          !BasesCouldAlias(base.value(), base_maps, other_base)) {
        TRACE(">>> Not invalidating at base "
              << other_base << " because it can't alias with " << base
              << " (based on its map)");
        continue;
      }
      InvalidateBase(base_data);
      DCHECK(!maybe_aliasing_bases_.Contains(base_data));
    }
  }

  void InvalidateEverything() {
    InvalidateMaybeAliasing();
    for (BaseData* base_data : non_aliasing_bases_) {
      DCHECK(!base_data->empty());
      DCHECK(!maybe_aliasing_bases_.Contains(base_data));
      DCHECK(non_aliasing_objects_.Get(base_data->base));
      InvalidateBase(base_data);
      DCHECK(!non_aliasing_bases_.Contains(base_data));
    }
    DCHECK(maybe_aliasing_bases_.empty());
    DCHECK(non_aliasing_bases_.empty());
  }

  MemorySlotValue Find(const LoadOp& load) {
    OpIndex base = ResolveBase(load.base());
    OptionalOpIndex index = load.index();
    int32_t offset = load.offset;
    uint8_t element_size_log2 = index.valid() ? load.element_size_log2 : 0;
    return Find(base, index, offset, element_size_log2, load.loaded_rep);
  }

  void Insert(const StoreOp& store) {
    if (store.stored_rep == MemoryRepresentation::TrustedPointer()) {
      // We do not track stores of trusted pointers in MemoryContentTable
      // because LoadTrustedPointerOp expects any entry with
      // MemoryRepresentation::TrustedPointer() to be a LoadTrustedPointerOp.
      return;
    }
    OpIndex base = ResolveBase(store.base());
    OptionalOpIndex index = store.index();
    int32_t offset = store.offset;
    uint8_t element_size_log2 = index.valid() ? store.element_size_log2 : 0;

    // StoreOp never sets `kind.is_immutable = true` (even for initializing
    // stores of immutable fields); a subsequent dominating LoadOp with
    // `kind.is_immutable = true` will promote the slot to immutable.
    DCHECK(!store.kind.is_immutable);
    Insert(base, index, offset, element_size_log2, store.stored_rep,
           store.value(), /*is_immutable=*/false);
  }

  void Insert(const LoadOp& load, OpIndex load_idx) {
    OpIndex base = ResolveBase(load.base());
    OptionalOpIndex index = load.index();
    int32_t offset = load.offset;
    uint8_t element_size_log2 = index.valid() ? load.element_size_log2 : 0;

    Insert(base, index, offset, element_size_log2, load.loaded_rep, load_idx,
           load.kind.is_immutable);
  }

#if V8_ENABLE_SANDBOX
  MemorySlotValue Find(const LoadTrustedPointerOp& load) {
    OpIndex base = ResolveBase(load.base());
    int32_t offset = load.offset;
    constexpr uint8_t kElementSizeLog2 = 0;  // Unused;

    return Find(base, OpIndex::Invalid(), offset, kElementSizeLog2,
                MemoryRepresentation::TrustedPointer());
  }

  void Insert(const LoadTrustedPointerOp& load, OpIndex load_idx) {
    OpIndex base = ResolveBase(load.base());
    int32_t offset = load.offset;
    constexpr uint8_t kElementSizeLog2 = 0;  // Unused;

    Insert(base, OpIndex::Invalid(), offset, kElementSizeLog2,
           MemoryRepresentation::TrustedPointer(), load_idx,
           load.kind.is_immutable);
  }
#endif

#ifdef DEBUG
  void Print() {
    std::cout << "MemoryContentTable:\n";
    for (const auto& [mem, key] : all_keys_) {
      MemorySlotValue slot = Get(key);
      if (slot.valid()) {
        std::cout << "  * " << mem
                  << (slot.is_immutable() ? " (immutable)" : "") << " ==> "
                  << slot.value() << "\n";
      }
    }
  }
#endif

  void InvalidatePotentialLoadedStringMaps() {
    // TODO(dmercadier): Maintain a separate list of keys whose base could be a
    // string (once `object_maps_` is change-tracking) so we don't iterate over
    // map keys that can't be strings.
    auto invalidate_list =
        [&](v8::base::DoublyThreadedList<Key, OffsetListTraits>& list,
            bool expected_non_aliasing) {
          for (auto it = list.begin(); it != list.end();) {
            Key key = *it;
            DCHECK_EQ(kMapOffset, key.data().mem.offset);
            DCHECK(!key.data().mem.index.valid());
            DCHECK_EQ(non_aliasing_objects_.Get(key.data().mem.base),
                      expected_non_aliasing);
            if (!object_maps_.Get(key.data().mem.base).could_be_string()) {
              ++it;
              continue;
            }
            it = list.RemoveAt(it);
            TRACE(">>>> InvalidatePotentialLoadedStringMaps: invalidating "
                  << key.data().mem);
            InvalidateMutable(key);
          }
        };
    if (auto offset_keys = offset_keys_.find(kMapOffset);
        offset_keys != offset_keys_.end()) {
      invalidate_list(offset_keys->second, /*expected_non_aliasing=*/false);
    }
    invalidate_list(non_aliasing_map_keys_, /*expected_non_aliasing=*/true);
  }

  OpIndex ResolveBase(OpIndex base) {
    while (replacements_[base].IsLoadElimination()) {
      base = replacements_[base].replacement();
    }
    return base;
  }

 private:
  friend class NonAliasingObjectsTable;

  static constexpr int kMapOffset = offsetof(HeapObject, map_);

  // To avoid pathological execution times, we cap the maximum number of
  // keys we track. This is safe, because *not* tracking objects (even
  // though we could) only makes us miss out on possible optimizations.
  // TODO(dmercadier/jkummerow): Find a more elegant solution to keep
  // execution time in check. One example of a test case can be found in
  // crbug.com/v8/14370.
  static constexpr size_t kMaxKeys = 10000;

  // `offset_keys_` and `index_keys_` only hold potentially-aliasing keys (while
  // `non_aliasing_map_keys_` holds non-aliasing keys at `kMapOffset`), so keys
  // must be moved when a base's aliasing status changes.
  void OnAliasingChange(OpIndex base, bool became_non_aliasing) {
    auto it = base_keys_.find(base);
    if (it == base_keys_.end()) return;
    BaseData* base_data = it->second;
    if (base_data->empty()) return;

    if (became_non_aliasing) {
      // Transitioned from maybe-aliasing to non-aliasing (via snapshot
      // rollback/replay).
      DCHECK(maybe_aliasing_bases_.Contains(base_data));
      DCHECK(!non_aliasing_bases_.Contains(base_data));
      maybe_aliasing_bases_.Remove(base_data);
      non_aliasing_bases_.Add(base_data);
      for (Key key : base_data->with_offsets) {
        v8::base::DoublyThreadedList<Key, OffsetListTraits>::Remove(key);
        if (key.data().mem.offset == kMapOffset) {
          non_aliasing_map_keys_.PushFront(key);
        }
      }
      for (Key key : base_data->with_indices) {
        v8::base::DoublyThreadedList<Key, OffsetListTraits>::Remove(key);
      }
    } else {
      // Transitioned from non-aliasing to maybe-aliasing (escaped or merged).
      DCHECK(non_aliasing_bases_.Contains(base_data));
      DCHECK(!maybe_aliasing_bases_.Contains(base_data));
      non_aliasing_bases_.Remove(base_data);
      maybe_aliasing_bases_.Add(base_data);
      for (Key key : base_data->with_offsets) {
        if (key.data().mem.offset == kMapOffset) {
          v8::base::DoublyThreadedList<Key, OffsetListTraits>::Remove(key);
        }
        offset_keys_[key.data().mem.offset].PushFront(key);
      }
      for (Key key : base_data->with_indices) {
        index_keys_.PushFront(key);
      }
    }
  }

  void InvalidateBase(BaseData* base_data) {
    DCHECK(!base_data->empty());
    for (auto it = base_data->with_offsets.begin();
         it != base_data->with_offsets.end();) {
      Key key = *it;
      // It's important to remove with RemoveAt before invalidating the key,
      // otherwise OnValueChange will remove {key} from {base_data}, which
      // will invalidate {it}.
      it = base_data->with_offsets.RemoveAt(it);
      TRACE(">>> Invalidating " << key.data().mem);
      InvalidateMutable(key);
    }
    for (auto it = base_data->with_indices.begin();
         it != base_data->with_indices.end();) {
      Key key = *it;
      it = base_data->with_indices.RemoveAt(it);
      TRACE(">>> Invalidating " << key.data().mem);
      InvalidateMutable(key);
    }
  }

  void InvalidateMutable(Key key) {
    DCHECK(Get(key).has_mutable_value());
    Set(key, MemorySlotValue{});
  }

  MemorySlotValue Find(OpIndex base, OptionalOpIndex index, int32_t offset,
                       uint8_t element_size_log2,
                       MemoryRepresentation representation) {
    DCHECK_EQ(base, ResolveBase(base));
    MemoryAddress mem{base, index, offset, element_size_log2, representation};
    auto key = all_keys_.find(mem);
    if (key == all_keys_.end()) return {};
    return Get(key->second);
  }

  void Insert(OpIndex base, OptionalOpIndex index, int32_t offset,
              uint8_t element_size_log2, MemoryRepresentation representation,
              OpIndex value, bool is_immutable) {
    DCHECK_EQ(base, ResolveBase(base));

    MemoryAddress mem{base, index, offset, element_size_log2, representation};
    TRACE("> MemoryContentTable: will insert "
          << mem << (is_immutable ? " (immutable)" : "")
          << " with value=" << value);
    auto existing_key = all_keys_.find(mem);
    if (existing_key != all_keys_.end()) {
      TRACE(">> Reusing existing key");
      // Compatible loads of an already-immutable slot hit in Find() and return
      // early, though we can't DCHECK(!Get(...).valid() ||
      // !Get(...).is_immutable() || is_immutable) due to unreachable stores.
      Set(existing_key->second, {value, is_immutable});
      return;
    }

    if (all_keys_.size() > kMaxKeys) {
      TRACE(">> Bailing out because too many keys");
      if (V8_UNLIKELY(v8_flags.trace_turbo_bailouts)) {
        std::cout
            << "Bailing out in Late Load Elimination because of kMaxKeys\n";
      }
      return;
    }

    // Creating a new key.
    Key key = NewKey({mem});
    all_keys_.insert({mem, key});
    Set(key, {value, is_immutable});
  }

  void InvalidateAtOffset(int32_t offset, OpIndex base) {
    MapMaskAndOr base_maps = object_maps_.Get(base);
    auto offset_keys = offset_keys_.find(offset);
    if (offset_keys == offset_keys_.end()) return;
    for (auto it = offset_keys->second.begin();
         it != offset_keys->second.end();) {
      Key key = *it;
      DCHECK_EQ(offset, key.data().mem.offset);
      DCHECK(!non_aliasing_objects_.Get(key.data().mem.base));
      if (!BasesCouldAlias(base, base_maps, key)) {
        TRACE(">>>> InvalidateAtOffset: not invalidating thanks for maps: "
              << key.data().mem);
        ++it;
        continue;
      }
      it = offset_keys->second.RemoveAt(it);
      TRACE(">>>> InvalidateAtOffset: invalidating " << key.data().mem);
      InvalidateMutable(key);
    }
  }

  bool BasesCouldAlias(OpIndex base, MapMaskAndOr base_maps, Key other) {
    return BasesCouldAlias(base, base_maps, other.data().mem.base);
  }

  bool BasesCouldAlias(OpIndex base, MapMaskAndOr base_maps, OpIndex other) {
    if (is_empty(base_maps)) return true;

    MapMaskAndOr other_maps =
        other == base ? base_maps : object_maps_.Get(other);
    if (is_empty(other_maps)) return true;

    return CouldHaveSameMap(base_maps, other_maps);
  }

  void AddKeyInBaseOffsetMaps(Key key) {
    // Inserting in {base_keys_}.
    OpIndex base = key.data().mem.base;
    BaseData* base_data = key.data().base_data;
    if (base_data == nullptr) {
      auto [it, inserted] = base_keys_.try_emplace(base, nullptr);
      if (inserted) {
        it->second = zone()->New<BaseData>(base);
      }
      base_data = it->second;
      key.data().base_data = base_data;
    }
    bool was_empty = base_data->empty();
    if (key.data().mem.index.valid()) {
      base_data->with_indices.PushFront(key);
    } else {
      base_data->with_offsets.PushFront(key);
    }

    bool is_maybe_aliasing;
    if (was_empty) {
      is_maybe_aliasing = !non_aliasing_objects_.Get(base);
      if (is_maybe_aliasing) {
        DCHECK(!maybe_aliasing_bases_.Contains(base_data));
        maybe_aliasing_bases_.Add(base_data);
      } else {
        DCHECK(!non_aliasing_bases_.Contains(base_data));
        non_aliasing_bases_.Add(base_data);
      }
    } else {
      is_maybe_aliasing = maybe_aliasing_bases_.Contains(base_data);
      DCHECK_EQ(is_maybe_aliasing, !non_aliasing_objects_.Get(base));
      DCHECK_NE(is_maybe_aliasing, non_aliasing_bases_.Contains(base_data));
    }

    if (is_maybe_aliasing) {
      if (key.data().mem.index.valid()) {
        // Inserting in {index_keys_}.
        index_keys_.PushFront(key);
      } else {
        // Inserting in {offset_keys_}.
        offset_keys_[key.data().mem.offset].PushFront(key);
      }
    } else if (!key.data().mem.index.valid() &&
               key.data().mem.offset == kMapOffset) {
      non_aliasing_map_keys_.PushFront(key);
    }
  }

  void RemoveKeyFromBaseOffsetMaps(Key key) {
    // Removing from {base_keys_} and
    // {offset_keys_}/{index_keys_}/{non_aliasing_map_keys_}.
    v8::base::DoublyThreadedList<Key, BaseListTraits>::Remove(key);
    v8::base::DoublyThreadedList<Key, OffsetListTraits>::Remove(key);
    BaseData* base_data = key.data().base_data;
    DCHECK_NOT_NULL(base_data);
    if (base_data->empty()) {
      bool is_maybe_aliasing = maybe_aliasing_bases_.Contains(base_data);
      DCHECK_EQ(is_maybe_aliasing,
                !non_aliasing_objects_.Get(key.data().mem.base));
      DCHECK_NE(is_maybe_aliasing, non_aliasing_bases_.Contains(base_data));
      if (is_maybe_aliasing) {
        maybe_aliasing_bases_.Remove(base_data);
      } else {
        non_aliasing_bases_.Remove(base_data);
      }
    }
  }

  NonAliasingObjectsTable& non_aliasing_objects_;
  SparseOpIndexSnapshotTable<MapMaskAndOr>& object_maps_;
  FixedOpIndexSidetable<Replacement>& replacements_;

  // A map containing all of the keys, for fast lookup of a specific
  // MemoryAddress.
  ZoneAbslFlatHashMap<MemoryAddress, Key> all_keys_;
  // Map from base OpIndex to Zone-allocated BaseData tracking mutable keys at
  // this base. Zone allocation provides pointer stability across `base_keys_`
  // rehashes (for `KeyData::base_data` and the intrusive sets) and keeps
  // removed entries alive during `ZoneIntrusiveSet` iteration.
  ZoneAbslFlatHashMap<OpIndex, BaseData*> base_keys_;
  // Map from offsets to active mutable maybe-aliasing keys at this offset.
  ZoneAbslFlatHashMap<int, v8::base::DoublyThreadedList<Key, OffsetListTraits>>
      offset_keys_;

  // List of all active mutable maybe-aliasing keys that have a valid index.
  v8::base::DoublyThreadedList<Key, OffsetListTraits> index_keys_;
  // List of active mutable non-aliasing keys at `HeapObject::map_` offset
  // (reusing the `OffsetListTraits` links, which are otherwise unused for
  // non-aliasing keys). Scavenger can shortcut young non-aliasing ConsStrings
  // in-place on `can_allocate` ops, so `InvalidatePotentialLoadedStringMaps`
  // must check these alongside `offset_keys_[kMapOffset]`.
  v8::base::DoublyThreadedList<Key, OffsetListTraits> non_aliasing_map_keys_;
  // Disjoint sets of maybe-aliasing and non-aliasing bases that currently have
  // at least one active mutable key.
  ZoneIntrusiveSet<BaseData*, GetMaybeAliasingBaseIndex> maybe_aliasing_bases_;
  ZoneIntrusiveSet<BaseData*, GetNonAliasingBaseIndex> non_aliasing_bases_;
};

inline void NonAliasingObjectsTable::OnValueChange(Key key, bool old_value,
                                                   bool new_value) {
  DCHECK_NE(old_value, new_value);
  DCHECK_NOT_NULL(memory_);
  memory_->OnAliasingChange(key.data(), new_value);
}

class V8_EXPORT_PRIVATE LateLoadEliminationAnalyzer {
 public:
  using AliasTable = NonAliasingObjectsTable;
  using AliasKey = AliasTable::Key;
  using AliasSnapshot = AliasTable::Snapshot;

  using MapTable = SparseOpIndexSnapshotTable<MapMaskAndOr>;
  using MapKey = MapTable::Key;
  using MapSnapshot = MapTable::Snapshot;

  using MemoryKey = MemoryContentTable::Key;
  using MemorySnapshot = MemoryContentTable::Snapshot;

  using Replacement = LoadEliminationReplacement;

  enum class RawBaseAssumption {
    kNoInnerPointer,
    kMaybeInnerPointer,
  };

  LateLoadEliminationAnalyzer(PipelineData* data, Graph& graph,
                              Zone* phase_zone, JSHeapBroker* broker,
                              RawBaseAssumption raw_base_assumption)
      : data_(data),
        graph_(graph),
        phase_zone_(phase_zone),
        broker_(broker),
        raw_base_assumption_(raw_base_assumption),
        replacements_(graph.op_id_count(), phase_zone, &graph),
        non_aliasing_objects_(phase_zone),
        object_maps_(phase_zone),
        memory_(phase_zone, non_aliasing_objects_, object_maps_, replacements_),
        block_to_snapshot_mapping_(graph.block_count(), phase_zone),
        predecessor_alias_snapshots_(phase_zone),
        predecessor_maps_snapshots_(phase_zone),
        predecessor_memory_snapshots_(phase_zone) {}

  void Run();

  Replacement GetReplacement(OpIndex index) { return replacements_[index]; }

 private:
  void ProcessBlock(const Block& block, bool compute_start_snapshot);
  void ProcessLoad(OpIndex op_idx, const LoadOp& op);
#if V8_ENABLE_SANDBOX
  void ProcessTrustedLoad(OpIndex op_idx, const LoadTrustedPointerOp& op);
#endif
  void ProcessStore(OpIndex op_idx, const StoreOp& op);
  void ProcessAtomicRMW(OpIndex op_idx, const AtomicRMWOp& op);
  void ProcessAllocate(OpIndex op_idx, const AllocateOp& op);
  void ProcessCall(OpIndex op_idx, const CallOp& op);
  void ProcessAssumeMap(OpIndex op_idx, const AssumeMapOp& op);
  void ProcessChange(OpIndex op_idx, const ChangeOp& change);
  void ProcessCatchBlockBegin(OpIndex op_idx);

  void DcheckWordBinop(OpIndex op_idx, const WordBinopOp& binop);

  void WipeAllMaps();
  void WipeStringMaps();

  // BeginBlock initializes the various SnapshotTables for {block}, and returns
  // true if {block} is a loop that should be revisited.
  template <bool for_loop_revisit = false>
  bool BeginBlock(const Block* block);
  void FinishBlock(const Block* block);
  // Seals the current snapshot, but discards it. This is used when considering
  // whether a loop should be revisited or not: we recompute the loop header's
  // snapshots, and then revisit the loop if the snapshots contain
  // modifications. If the snapshots are unchanged, we discard them and don't
  // revisit the loop.
  void SealAndDiscard();
  void StoreLoopSnapshotInForwardPredecessor(const Block& loop_header);

  // Returns true if the loop's backedge already has snapshot data (meaning that
  // it was already visited).
  bool BackedgeHasSnapshot(const Block& loop_header) const;

  void InvalidateAllNonAliasingInputs(const Operation& op);
  void InvalidateIfAlias(OpIndex op_idx);

  PipelineData* data_;
  Graph& graph_;
  Zone* phase_zone_;
  JSHeapBroker* broker_;
  RawBaseAssumption raw_base_assumption_;

  FixedOpIndexSidetable<Replacement> replacements_;
  // We map: Load-index -> Change-index -> Bitcast-index
  std::map<OpIndex, base::SmallMap<std::map<OpIndex, OpIndex>, 4>>
      int32_truncated_loads_;

  // TODO(dmercadier): {non_aliasing_objects_} tends to be weak for
  // backing-stores, because they are often stored into an object right after
  // being created, and often don't have other aliases throughout their
  // lifetime. It would be more useful to have a more precise tracking of
  // aliases. Storing a non-aliasing object into a potentially-aliasing one
  // probably always means that the former becomes potentially-aliasing.
  // However, storing a non-aliasing object into another non-aliasing object
  // should be reasonably not-too-hard to track.
  AliasTable non_aliasing_objects_;
  MapTable object_maps_;
  MemoryContentTable memory_;

  struct Snapshot {
    AliasSnapshot alias_snapshot;
    MapSnapshot maps_snapshot;
    MemorySnapshot memory_snapshot;
  };
  FixedBlockSidetable<std::optional<Snapshot>> block_to_snapshot_mapping_;

  // {predecessor_alias_napshots_}, {predecessor_maps_snapshots_} and
  // {predecessor_memory_snapshots_} are used as temporary vectors when starting
  // to process a block. We store them as members to avoid reallocation.
  ZoneVector<AliasSnapshot> predecessor_alias_snapshots_;
  ZoneVector<MapSnapshot> predecessor_maps_snapshots_;
  ZoneVector<MemorySnapshot> predecessor_memory_snapshots_;
};

template <class Next>
class V8_EXPORT_PRIVATE LateLoadEliminationReducer : public Next {
 public:
  TURBOSHAFT_REDUCER_BOILERPLATE(LateLoadElimination)
  using Replacement = LoadEliminationReplacement;

  void Analyze() {
    if (v8_flags.turboshaft_load_elimination) {
      analyzer_.Run();
    }
    Next::Analyze();
  }

#if DEBUG
  void EmitReportLoadEliminationError() {
    CHECK(v8_flags.turboshaft_verify_load_elimination);
#if V8_ENABLE_WEBASSEMBLY
    if (__ data()->pipeline_kind() == TurboshaftPipelineKind::kWasm) {
      __ WasmCallRuntime(__ phase_zone(), Runtime::kAbort,
                         {__ TagSmi(static_cast<int>(
                             AbortReason::kTurboshaftLoadEliminationError))},
                         __ NoContextConstant());
      __ Unreachable();
      return;
    }
#endif
    __ template CallRuntime<runtime::Abort>(
        __ NoContextConstant(),
        {.messageOrMessageId = __ SmiConstant(
             Smi::FromEnum(AbortReason::kTurboshaftLoadEliminationError))});
    __ Unreachable();
  }
#endif  // DEBUG

  OpIndex REDUCE_INPUT_GRAPH(Load)(OpIndex ig_index, const LoadOp& load) {
    if (v8_flags.turboshaft_load_elimination) {
      Replacement replacement = analyzer_.GetReplacement(ig_index);
      if (replacement.IsLoadElimination()) {
        OpIndex replacement_ig_index = replacement.replacement();
        OpIndex replacement_idx = Asm().MapToNewGraph(replacement_ig_index);
        // The replacement might itself be a load that int32-truncated.
        if (analyzer_.GetReplacement(replacement_ig_index)
                .IsTaggedLoadToInt32Load()) {
          DCHECK_EQ(Asm().output_graph().Get(replacement_idx).outputs_rep()[0],
                    RegisterRepresentation::Word32());
        } else {
          DCHECK(Asm()
                     .output_graph()
                     .Get(replacement_idx)
                     .outputs_rep()[0]
                     .AllowImplicitRepresentationChangeTo(
                         load.outputs_rep()[0],
                         Asm().output_graph().IsCreatedFromTurbofan(),
                         Asm().output_graph().IsTurbolev()));
        }
#if DEBUG
        // We cannot verify loads with a shared base: Although it is valid to
        // eliminate them if there is no intervening atomic operation, another
        // thread could still modify the loaded value between two loads.
        if (v8_flags.turboshaft_verify_load_elimination &&
            !load.kind.shared_base) {
          // When the debug flag {turboshaft_verify_load_elimination} is used,
          // we perform the original load and assert that it's indeed equal to
          // the replacement that we are using.

          OpIndex actual_idx = Next::ReduceInputGraphLoad(ig_index, load);
          RegisterRepresentation actual_rep =
              __ output_graph().Get(actual_idx).outputs_rep()[0];
          RegisterRepresentation replacement_rep =
              __ output_graph().Get(replacement_idx).outputs_rep()[0];
          RegisterRepresentation compare_rep = actual_rep;

          if (actual_rep == RegisterRepresentation::Simd128()) {
            // TODO(dmercadier): enable verification for Simd128 as well (it's
            // mainly about changing the `__ Equal` below and using a mix of
            // Simd128Binop + Simd128ExtractLane + Equal).
            return replacement_idx;
          }

          if (actual_rep != replacement_rep) {
            // The replacement is a load that is int32-truncated. We also
            // truncate actual to match this.
            DCHECK_EQ(actual_rep, RegisterRepresentation::Tagged());
            DCHECK(replacement_rep == any_of(RegisterRepresentation::Word32(),
                                             RegisterRepresentation::Word64()));
            actual_idx = __ BitcastTaggedToWordPtrForTagAndSmiBits(actual_idx);
            if (replacement_rep == RegisterRepresentation::Word32()) {
              actual_idx = __ TruncateWordPtrToWord32(actual_idx);
              compare_rep = RegisterRepresentation::Word32();
            } else {
              DCHECK_EQ(replacement_rep, RegisterRepresentation::Word64());
              // Still using {Word32} rather than {Word64} here, since the upper
              // 32 bits are not initialized.
              compare_rep = RegisterRepresentation::Word32();
            }
          }

          IF_NOT (__ Equal(actual_idx, replacement_idx, compare_rep)) {
            if (actual_rep == any_of(RegisterRepresentation::Float32(),
                                     RegisterRepresentation::Float64())) {
              // Equality might have returned false because the 2 values are
              // NaN.
              DCHECK_EQ(compare_rep, actual_rep);
              IF (__ Word32BitwiseOr(
                      __ Equal(actual_idx, actual_idx, actual_rep),
                      __ Equal(replacement_idx, replacement_idx,
                               replacement_rep))) {
                // At least one of {actual_idx} and {replacement_idx} is not
                // NaN.
                EmitReportLoadEliminationError();
              }
            } else {
              EmitReportLoadEliminationError();
            }
          }
        }
#endif  // DEBUG
        return replacement_idx;
      } else if (replacement.IsTaggedLoadToInt32Load()) {
        auto loaded_rep = load.loaded_rep;
        auto result_rep = load.result_rep;
        DCHECK_EQ(result_rep, RegisterRepresentation::Tagged());
        loaded_rep = MemoryRepresentation::Int32();
        result_rep = RegisterRepresentation::Word32();
        return Asm().Load(Asm().MapToNewGraph(load.base()),
                          Asm().MapToNewGraph(load.index()), load.kind,
                          loaded_rep, result_rep, load.offset,
                          load.element_size_log2, load.gc_reordering);
      }
    }
    return Next::ReduceInputGraphLoad(ig_index, load);
  }

  OpIndex REDUCE_INPUT_GRAPH(Change)(OpIndex ig_index, const ChangeOp& change) {
    if (v8_flags.turboshaft_load_elimination) {
      Replacement replacement = analyzer_.GetReplacement(ig_index);
      if (replacement.IsInt32TruncationElimination()) {
        DCHECK(
            IsInt32TruncatedLoadPattern(Asm().input_graph(), ig_index, change));
        return Asm().MapToNewGraph(replacement.replacement());
      }
    }
    return Next::ReduceInputGraphChange(ig_index, change);
  }

  OpIndex REDUCE_INPUT_GRAPH(TaggedBitcast)(OpIndex ig_index,
                                            const TaggedBitcastOp& bitcast) {
    if (v8_flags.turboshaft_load_elimination) {
      Replacement replacement = analyzer_.GetReplacement(ig_index);
      if (replacement.IsTaggedBitcastElimination()) {
        return OpIndex::Invalid();
      }
    }
    return Next::ReduceInputGraphTaggedBitcast(ig_index, bitcast);
  }

  V<None> REDUCE(AssumeMap)(V<HeapObject>, ZoneRefSet<Map>) {
    // AssumeMaps are currently not used after Load Elimination. We thus remove
    // them now. If they ever become needed for later optimizations, we could
    // consider leaving them in the graph and just ignoring them in the
    // Instruction Selector.
    return {};
  }

#if V8_ENABLE_SANDBOX
  V<Object> REDUCE_INPUT_GRAPH(LoadTrustedPointer)(
      V<Object> ig_index, const LoadTrustedPointerOp& load) {
    if (v8_flags.turboshaft_trusted_load_elimination) {
      Replacement replacement = analyzer_.GetReplacement(ig_index);
      if (replacement.IsLoadElimination()) {
        OpIndex replacement_ig_index = replacement.replacement();
        OpIndex replacement_idx = Asm().MapToNewGraph(replacement_ig_index);
#if DEBUG
        if (v8_flags.turboshaft_verify_load_elimination) {
          OpIndex actual_idx =
              Next::ReduceInputGraphLoadTrustedPointer(ig_index, load);
          IF_NOT (__ TaggedEqual(actual_idx, replacement_idx)) {
            EmitReportLoadEliminationError();
          }
        }
#endif  // DEBUG
        return replacement_idx;
      }
    }
    return Next::ReduceInputGraphLoadTrustedPointer(ig_index, load);
  }
#endif

 private:
  using RawBaseAssumption = LateLoadEliminationAnalyzer::RawBaseAssumption;
  RawBaseAssumption raw_base_assumption_ =
      __ data()->pipeline_kind() == TurboshaftPipelineKind::kCSA
          ? RawBaseAssumption::kMaybeInnerPointer
          : RawBaseAssumption::kNoInnerPointer;
  LateLoadEliminationAnalyzer analyzer_{__ data(), __ modifiable_input_graph(),
                                        __ phase_zone(), __ data()->broker(),
                                        raw_base_assumption_};
};

#undef TRACE

#include "src/compiler/turboshaft/undef-assembler-macros.inc"

}  // namespace v8::internal::compiler::turboshaft

#endif  // V8_COMPILER_TURBOSHAFT_LATE_LOAD_ELIMINATION_REDUCER_H_
