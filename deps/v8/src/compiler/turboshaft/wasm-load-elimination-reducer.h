// Copyright 2023 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_COMPILER_TURBOSHAFT_WASM_LOAD_ELIMINATION_REDUCER_H_
#define V8_COMPILER_TURBOSHAFT_WASM_LOAD_ELIMINATION_REDUCER_H_

#include <optional>

#if !V8_ENABLE_WEBASSEMBLY
#error This header should only be included if WebAssembly is enabled.
#endif  // !V8_ENABLE_WEBASSEMBLY

#include "src/base/doubly-threaded-list.h"
#include "src/base/intrusive-set.h"
#include "src/compiler/turboshaft/assembler.h"
#include "src/compiler/turboshaft/builtin-call-descriptors.h"
#include "src/compiler/turboshaft/graph.h"
#include "src/compiler/turboshaft/phase.h"
#include "src/compiler/turboshaft/snapshot-table-opindex.h"
#include "src/compiler/turboshaft/utils.h"
#include "src/wasm/wasm-subtyping.h"
#include "src/zone/zone-containers.h"
#include "src/zone/zone.h"

namespace v8::internal::compiler::turboshaft {

#include "src/compiler/turboshaft/define-assembler-macros.inc"

// WLE is short for Wasm Load Elimination.
// We need the namespace because we reuse class names below that also exist
// in the LateLoadEliminationReducer, and in the same namespace that'd be
// an ODR violation, i.e. Undefined Behavior.
// TODO(jkummerow): Refactor the two Load Elimination implementations to
// reuse commonalities.
namespace wle {

// We model array length and string canonicalization as fields at negative
// indices.
static constexpr int kArrayLengthFieldIndex = -1;
static constexpr int kStringPrepareForGetCodeunitIndex = -2;
static constexpr int kStringAsWtf16Index = -3;
static constexpr int kAnyConvertExternIndex = -4;
static constexpr int kGetDescIndex = -5;

// All "load-like" special cases use the same fake size and type. The specific
// values we use don't matter; for accurate alias analysis, the type should
// be "unrelated" to any struct type.
static constexpr wasm::ModuleTypeIndex kLoadLikeType{wasm::kV8MaxWasmTypes + 1};
static constexpr int kLoadLikeSize = 4;  // Chosen by fair dice roll.

struct WasmMemoryAddress {
  OpIndex base;
  int32_t offset;
  wasm::ModuleTypeIndex type_index;
  uint8_t size;
  bool mutability;

  bool operator==(const WasmMemoryAddress& other) const {
    return base == other.base && offset == other.offset &&
           type_index == other.type_index && size == other.size &&
           mutability == other.mutability;
  }

  template <typename H>
  friend H AbslHashValue(H h, const WasmMemoryAddress& mem) {
    return H::combine(std::move(h), mem.base, mem.offset, mem.type_index.index,
                      mem.size, mem.mutability);
  }
};

struct BaseData;
class WasmMemoryContentTable;

struct KeyData {
  using Key = SnapshotTableKey<OpIndex, KeyData>;
  WasmMemoryAddress mem = {};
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
  using T = SnapshotTable<OpIndex, KeyData>::Key;
  static T** prev(T t) { return &(t.data().prev_same_offset); }
  static T* next(T t) { return &(t.data().next_same_offset); }
  static bool non_empty(T t) { return t.valid(); }
};

struct BaseListTraits {
  using T = SnapshotTable<OpIndex, KeyData>::Key;
  static T** prev(T t) { return &(t.data().prev_same_base); }
  static T* next(T t) { return &(t.data().next_same_base); }
  static bool non_empty(T t) { return t.valid(); }
};

struct BaseData {
  using Key = SnapshotTable<OpIndex, KeyData>::Key;
  // List of every active mutable key at this base.
  v8::base::DoublyThreadedList<Key, BaseListTraits> with_offsets;
  base::IntrusiveSetIndex maybe_aliasing_index = {};
  base::IntrusiveSetIndex mutable_shared_index = {};
  uint32_t mutable_shared_key_count = 0;
};
static_assert(std::is_trivially_destructible_v<BaseData>);

struct GetMaybeAliasingBaseIndex {
  base::IntrusiveSetIndex& operator()(BaseData* base_data) const {
    return base_data->maybe_aliasing_index;
  }
};

struct GetMutableSharedBaseIndex {
  base::IntrusiveSetIndex& operator()(BaseData* base_data) const {
    return base_data->mutable_shared_index;
  }
};

class AliasTable
    : public ChangeTrackingSparseOpIndexSnapshotTable<AliasTable, bool,
                                                      OpIndex> {
 public:
  explicit AliasTable(Zone* zone)
      : ChangeTrackingSparseOpIndexSnapshotTable(zone) {}

  void SetMemoryTable(WasmMemoryContentTable* memory) {
    DCHECK_NULL(memory_);
    DCHECK_NOT_NULL(memory);
    memory_ = memory;
  }

  void OnNewKey(Key key, bool value) { DCHECK(!value); }

  void OnValueChange(Key key, bool old_value, bool new_value);

 private:
  WasmMemoryContentTable* memory_ = nullptr;
};

class WasmMemoryContentTable
    : public ChangeTrackingSnapshotTable<WasmMemoryContentTable, OpIndex,
                                         KeyData> {
 public:
  explicit WasmMemoryContentTable(const wasm::WasmModule* module, Zone* zone,
                                  AliasTable& non_aliasing_objects,
                                  FixedOpIndexSidetable<OpIndex>& replacements,
                                  Graph& graph)
      : ChangeTrackingSnapshotTable(zone),
        non_aliasing_objects_(non_aliasing_objects),
        replacements_(replacements),
        graph_(graph),
        module_(module),
        all_keys_(zone),
        base_keys_(zone),
        offset_keys_(zone),
        maybe_aliasing_bases_(zone),
        mutable_shared_bases_(zone),
        allocated_immutable_fields_(zone) {
    non_aliasing_objects_.SetMemoryTable(this);
  }

  void OnNewKey(Key key, OpIndex value) {
    if (value.valid() && key.data().mem.mutability) {
      AddKeyInBaseOffsetMaps(key);
    }
  }

  void OnValueChange(Key key, OpIndex old_value, OpIndex new_value) {
    DCHECK_NE(old_value, new_value);
    // `base_keys_` and `offset_keys_` only track mutable keys for invalidation.
    if (!key.data().mem.mutability) return;
    if (old_value.valid() && !new_value.valid()) {
      RemoveKeyFromBaseOffsetMaps(key);
    } else if (new_value.valid() && !old_value.valid()) {
      AddKeyInBaseOffsetMaps(key);
    } else {
      DCHECK_EQ(new_value.valid(), old_value.valid());
    }
  }

  bool TypesUnrelated(wasm::ModuleTypeIndex type1,
                      wasm::ModuleTypeIndex type2) {
    return wasm::HeapTypesUnrelated(module_->heap_type(type1),
                                    module_->heap_type(type2), module_);
  }

  void Invalidate(OpIndex base, int offset, wasm::ModuleTypeIndex type_index) {
    // This is like LateLoadElimination's {Invalidate} and {InvalidateAtOffset},
    // but based on Wasm types instead of tracked JS maps.
    base = ResolveBase(base);

    if (non_aliasing_objects_.Get(base)) {
      // Since {base} is non-aliasing, it's enough to just iterate the values at
      // this base.
      auto base_keys = base_keys_.find(base);
      if (base_keys == base_keys_.end()) return;
      BaseData* base_data = base_keys->second;
      for (auto it = base_data->with_offsets.begin();
           it != base_data->with_offsets.end();) {
        Key key = *it;
        DCHECK(key.data().mem.mutability);
        DCHECK_EQ(key.data().mem.base, base);
        if (offset == key.data().mem.offset) {
          it = base_data->with_offsets.RemoveAt(it);
          Set(key, OpIndex::Invalid());
        } else {
          ++it;
        }
      }
      return;
    }

    auto offset_keys = offset_keys_.find(offset);
    if (offset_keys == offset_keys_.end()) return;
    for (auto it = offset_keys->second.begin();
         it != offset_keys->second.end();) {
      Key key = *it;
      DCHECK(key.data().mem.mutability);
      DCHECK_EQ(offset, key.data().mem.offset);
      DCHECK(!non_aliasing_objects_.Get(key.data().mem.base));

      if (TypesUnrelated(type_index, key.data().mem.type_index)) {
        ++it;
        continue;
      }

      it = offset_keys->second.RemoveAt(it);
      Set(key, OpIndex::Invalid());
    }
  }

  void Invalidate(const StructSetOp& set) {
    Invalidate(set.object(), WasmStruct::FieldOffset(set.type, set.field_index),
               set.type_index);
  }

  void Invalidate(const StructAtomicRMWOp& rmw_op) {
    Invalidate(rmw_op.object(),
               WasmStruct::FieldOffset(rmw_op.type, rmw_op.field_index),
               rmw_op.type_index);
  }

  // Invalidates all Keys that are not known as non-aliasing.
  void InvalidateMaybeAliasing() {
    for (BaseData* base_data : maybe_aliasing_bases_) {
      DCHECK(!base_data->with_offsets.empty());
      for (auto it = base_data->with_offsets.begin();
           it != base_data->with_offsets.end();) {
        Key key = *it;
        DCHECK(key.data().mem.mutability);
        DCHECK(!non_aliasing_objects_.Get(key.data().mem.base));
        // It's important to remove with RemoveAt before Setting the key to
        // invalid, otherwise OnValueChange will remove {key} from {base_data},
        // which will invalidate {it}.
        it = base_data->with_offsets.RemoveAt(it);
        Set(key, OpIndex::Invalid());
      }
      DCHECK(!maybe_aliasing_bases_.Contains(base_data));
    }
    DCHECK(maybe_aliasing_bases_.empty());
  }

  void InvalidateMutableSharedBase() {
    for (BaseData* base_data : mutable_shared_bases_) {
      DCHECK_GT(base_data->mutable_shared_key_count, 0);
      for (auto it = base_data->with_offsets.begin();
           it != base_data->with_offsets.end();) {
        Key key = *it;
        DCHECK(key.data().mem.mutability);
        // As long as we do not have indirect strings in shared space,
        // shared string shape cannot change and it is safe to keep
        // kStringPrepareForGetCodeunitIndex (which is the only mutable
        // loadlike type).
        if (!IsSharedStructKey(key)) {
          ++it;
          continue;
        }
        // It's important to remove with RemoveAt before Setting the key to
        // invalid, otherwise OnValueChange will remove {key} from {base_data},
        // which will invalidate {it}.
        it = base_data->with_offsets.RemoveAt(it);
        Set(key, OpIndex::Invalid());
      }
      DCHECK_EQ(base_data->mutable_shared_key_count, 0);
      DCHECK(!mutable_shared_bases_.Contains(base_data));
    }
    DCHECK(mutable_shared_bases_.empty());
  }

  OpIndex Find(const StructGetOp& get) {
    OpIndex base = ResolveBase(get.object());
    if (get.is_get_desc()) {
      return FindImpl(base, kGetDescIndex, get.type_index, kTaggedSize, false);
    }
    int32_t offset = WasmStruct::FieldOffset(get.type, get.field_index);
    uint8_t size = get.type->field(get.field_index).value_kind_size();
    if (get.type->mutability(get.field_index)) {
      return FindImpl(base, offset, get.type_index, size, true);
    }
    // Check allocation initializers first; they aren't stored in {all_keys_}.
    if (OpIndex found =
            FindAllocatedImmutableField(base, get.field_index, get.type_index);
        found.valid()) {
      return found;
    }
    return FindImpl(base, offset, get.type_index, size, false);
  }

  bool HasValueWithIncorrectMutability(const StructSetOp& set) {
    int32_t offset = WasmStruct::FieldOffset(set.type, set.field_index);
    uint8_t size = set.type->field(set.field_index).value_kind_size();
    bool mutability = set.type->mutability(set.field_index);
    WasmMemoryAddress mem{ResolveBase(set.object()), offset, set.type_index,
                          size, !mutability};
    return all_keys_.find(mem) != all_keys_.end();
  }

  bool LoadLikeMutability(int offset_sentinel) {
    // While strings themselves are immutable, their heap object representation
    // could get rewritten into a ThinString or ExternalString, so we need
    // to consider them mutable (and invalidate such values at calls).
    if (offset_sentinel == kStringPrepareForGetCodeunitIndex) return true;
    return false;
  }

  OpIndex FindLoadLike(OpIndex op_idx, int offset_sentinel) {
    return FindImpl(ResolveBase(op_idx), offset_sentinel, kLoadLikeType,
                    kLoadLikeSize, LoadLikeMutability(offset_sentinel));
  }

  void Insert(const StructSetOp& set) {
    OpIndex base = ResolveBase(set.object());
    int32_t offset = WasmStruct::FieldOffset(set.type, set.field_index);
    uint8_t size = set.type->field(set.field_index).value_kind_size();
    bool mutability = set.type->mutability(set.field_index);
    // Immutable fields are only ever written by their initializer.
    DCHECK_IMPLIES(!mutability, set.kind == StructSetOp::Kind::kInitialize);
    // The initializer of an immutable field of a {WasmAllocateStruct} is a
    // flow-insensitive fact, see {allocated_immutable_fields_}. Descriptor
    // structs are allocated by a builtin call instead; their initializers take
    // the regular path below.
    if (!mutability && graph_.Get(base).Is<WasmAllocateStructOp>()) {
      DCHECK_EQ(graph_.Get(base).Cast<WasmAllocateStructOp>().type_index,
                set.type_index);
      OpIndex& value = allocated_immutable_fields_[{base, set.field_index}];
      // On a loop revisit we find the entry of the previous visit.
      DCHECK(!value.valid() || value == set.value());
      value = set.value();
      return;
    }
    Insert(base, offset, set.type_index, size, mutability, set.value());
  }

  void Insert(const StructGetOp& get, OpIndex get_idx) {
    if (get.is_get_desc()) {
      Insert(ResolveBase(get.object()), kGetDescIndex, get.type_index,
             kTaggedSize, false, get_idx);
      return;
    }
    OpIndex base = ResolveBase(get.object());
    int32_t offset = WasmStruct::FieldOffset(get.type, get.field_index);
    uint8_t size = get.type->field(get.field_index).value_kind_size();
    bool mutability = get.type->mutability(get.field_index);
    Insert(base, offset, get.type_index, size, mutability, get_idx);
  }

  void InsertLoadLike(OpIndex base_idx, int offset_sentinel,
                      OpIndex value_idx) {
    OpIndex base = ResolveBase(base_idx);
    Insert(base, offset_sentinel, kLoadLikeType, kLoadLikeSize,
           LoadLikeMutability(offset_sentinel), value_idx);
  }

  OpIndex ResolveBase(OpIndex base) {
    while (true) {
      if (replacements_[base] != OpIndex::Invalid()) {
        base = replacements_[base];
        continue;
      }
      Operation& op = graph_.Get(base);
      if (AssertNotNullOp* check = op.TryCast<AssertNotNullOp>()) {
        base = check->object();
        continue;
      }
      if (WasmTypeCastOp* cast = op.TryCast<WasmTypeCastOp>()) {
        base = cast->object();
        continue;
      }
      if (WasmTypeAnnotationOp* annot = op.TryCast<WasmTypeAnnotationOp>()) {
        base = annot->value();
        continue;
      }
      break;  // Terminate if nothing happened.
    }
    return base;
  }

#ifdef DEBUG
  void Print() {
    std::cout << "WasmMemoryContentTable:\n";
    for (const auto& base_keys : base_keys_) {
      for (Key key : base_keys.second->with_offsets) {
        std::cout << "  * " << key.data().mem.base << " - "
                  << key.data().mem.offset << " ==> " << Get(key) << "\n";
      }
    }
  }
#endif  // DEBUG

 private:
  friend class AliasTable;

  // A {WasmAllocateStruct} and the index of one of its fields.
  using ImmutableFieldKey = std::pair<OpIndex, int>;

  // `offset_keys_` only holds potentially-aliasing keys, so keys must be
  // removed when their base becomes non-aliasing and inserted when it becomes
  // potentially-aliasing.
  void OnAliasingChange(OpIndex base, bool became_non_aliasing) {
    auto it = base_keys_.find(base);
    if (it == base_keys_.end()) return;
    BaseData* base_data = it->second;
    if (base_data->with_offsets.empty()) return;

    if (became_non_aliasing) {
      // Transitioned from maybe-aliasing to non-aliasing (via snapshot
      // rollback/replay).
      DCHECK(maybe_aliasing_bases_.Contains(base_data));
      maybe_aliasing_bases_.Remove(base_data);
      for (Key key : base_data->with_offsets) {
        v8::base::DoublyThreadedList<Key, OffsetListTraits>::Remove(key);
      }
    } else {
      // Transitioned from non-aliasing to maybe-aliasing (escaped or merged).
      DCHECK(!maybe_aliasing_bases_.Contains(base_data));
      maybe_aliasing_bases_.Add(base_data);
      for (Key key : base_data->with_offsets) {
        offset_keys_[key.data().mem.offset].PushFront(key);
      }
    }
  }

  bool IsSharedStructKey(Key key) const {
    wasm::ModuleTypeIndex type_index = key.data().mem.type_index;
    return type_index != kLoadLikeType && module_->type(type_index).is_shared;
  }

  OpIndex FindImpl(OpIndex object, int offset, wasm::ModuleTypeIndex type_index,
                   uint8_t size, bool mutability) {
    WasmMemoryAddress mem{object, offset, type_index, size, mutability};
    auto key = all_keys_.find(mem);
    if (key == all_keys_.end()) return OpIndex::Invalid();
    return Get(key->second);
  }

  void Insert(OpIndex base, int32_t offset, wasm::ModuleTypeIndex type_index,
              uint8_t size, bool mutability, OpIndex value) {
    DCHECK_EQ(base, ResolveBase(base));

    WasmMemoryAddress mem{base, offset, type_index, size, mutability};
    auto existing_key = all_keys_.find(mem);
    if (existing_key != all_keys_.end()) {
      Set(existing_key->second, value);
      return;
    }

    // Creating a new key.
    Key key = NewKey({mem});
    all_keys_.insert({mem, key});
    Set(key, value);
  }

  // Returns the value that the immutable field {field_index} of {object} was
  // initialized with, if {object} is a {WasmAllocateStruct} of {type_index} or
  // of one of its subtypes.
  OpIndex FindAllocatedImmutableField(OpIndex object, int field_index,
                                      wasm::ModuleTypeIndex type_index) const;

  void AddKeyInBaseOffsetMaps(Key key) {
    DCHECK(key.data().mem.mutability);
    // Inserting in {base_keys_}.
    OpIndex base = key.data().mem.base;
    BaseData* base_data = key.data().base_data;
    if (base_data == nullptr) {
      auto [it, inserted] = base_keys_.try_emplace(base, nullptr);
      if (inserted) {
        it->second = zone()->New<BaseData>();
      }
      base_data = it->second;
      key.data().base_data = base_data;
    }
    bool was_empty = base_data->with_offsets.empty();
    base_data->with_offsets.PushFront(key);

    bool is_maybe_aliasing;
    if (was_empty) {
      is_maybe_aliasing = !non_aliasing_objects_.Get(base);
      if (is_maybe_aliasing) {
        DCHECK(!maybe_aliasing_bases_.Contains(base_data));
        maybe_aliasing_bases_.Add(base_data);
      }
    } else {
      is_maybe_aliasing = maybe_aliasing_bases_.Contains(base_data);
      DCHECK_EQ(is_maybe_aliasing, !non_aliasing_objects_.Get(base));
    }

    if (is_maybe_aliasing) {
      // Inserting in {offset_keys_}.
      offset_keys_[key.data().mem.offset].PushFront(key);
    }

    if (IsSharedStructKey(key)) {
      if (base_data->mutable_shared_key_count++ == 0) {
        mutable_shared_bases_.Add(base_data);
      }
    }
  }

  void RemoveKeyFromBaseOffsetMaps(Key key) {
    DCHECK(key.data().mem.mutability);
    // Removing from {base_keys_} and {offset_keys_}.
    v8::base::DoublyThreadedList<Key, BaseListTraits>::Remove(key);
    v8::base::DoublyThreadedList<Key, OffsetListTraits>::Remove(key);
    BaseData* base_data = key.data().base_data;
    DCHECK_NOT_NULL(base_data);
    if (base_data->with_offsets.empty()) {
      DCHECK_EQ(maybe_aliasing_bases_.Contains(base_data),
                !non_aliasing_objects_.Get(key.data().mem.base));
      if (maybe_aliasing_bases_.Contains(base_data)) {
        maybe_aliasing_bases_.Remove(base_data);
      }
    }
    if (IsSharedStructKey(key)) {
      DCHECK_GT(base_data->mutable_shared_key_count, 0);
      if (--base_data->mutable_shared_key_count == 0) {
        mutable_shared_bases_.Remove(base_data);
      }
    }
  }

  AliasTable& non_aliasing_objects_;
  FixedOpIndexSidetable<OpIndex>& replacements_;

  Graph& graph_;

  const wasm::WasmModule* module_;

  // A map containing all of the keys, for fast lookup of a specific
  // WasmMemoryAddress.
  ZoneAbslFlatHashMap<WasmMemoryAddress, Key> all_keys_;
  // Map from base OpIndex to Zone-allocated BaseData tracking mutable keys at
  // this base. Zone allocation provides pointer stability across `base_keys_`
  // rehashes (for `KeyData::base_data` and the intrusive sets) and keeps
  // removed entries alive during `ZoneIntrusiveSet` iteration.
  ZoneAbslFlatHashMap<OpIndex, BaseData*> base_keys_;
  // Map from offsets to active mutable maybe-aliasing keys at this offset.
  ZoneAbslFlatHashMap<int, v8::base::DoublyThreadedList<Key, OffsetListTraits>>
      offset_keys_;
  // Set of maybe-aliasing bases that currently have at least one active
  // mutable key.
  ZoneIntrusiveSet<BaseData*, GetMaybeAliasingBaseIndex> maybe_aliasing_bases_;
  // Set of bases that currently have at least one active mutable key of a
  // shared Wasm struct type.
  ZoneIntrusiveSet<BaseData*, GetMutableSharedBaseIndex> mutable_shared_bases_;
  // The values that immutable fields of {WasmAllocateStruct}s are initialized
  // with, keyed by allocation and field index. These are flow-insensitive
  // facts: the initializing store runs once per allocation, before anything
  // can read the object, so it dominates every read of the object, and the
  // field is never written again.
  // We never erase entries; that is safe across loop revisits because neither
  // the key nor the value depends on {replacements_} or on snapshot state.
  ZoneAbslFlatHashMap<ImmutableFieldKey, OpIndex> allocated_immutable_fields_;
};

inline void AliasTable::OnValueChange(Key key, bool old_value, bool new_value) {
  DCHECK_NE(old_value, new_value);
  DCHECK_NOT_NULL(memory_);
  memory_->OnAliasingChange(key.data(), new_value);
}

}  // namespace wle

class V8_EXPORT_PRIVATE WasmLoadEliminationAnalyzer {
 public:
  using AliasTable = wle::AliasTable;
  using AliasKey = AliasTable::Key;
  using AliasSnapshot = AliasTable::Snapshot;

  using MemoryKey = wle::WasmMemoryContentTable::Key;
  using MemorySnapshot = wle::WasmMemoryContentTable::Snapshot;

  WasmLoadEliminationAnalyzer(PipelineData* data, Graph& graph,
                              Zone* phase_zone)
      : pipeline_kind_(data->pipeline_kind()),
        graph_(graph),
        phase_zone_(phase_zone),
        replacements_(graph.op_id_count(), phase_zone, &graph),
        non_aliasing_objects_(phase_zone),
        memory_(data->wasm_module(), phase_zone, non_aliasing_objects_,
                replacements_, graph_),
        block_to_snapshot_mapping_(graph.block_count(), phase_zone),
        predecessor_alias_snapshots_(phase_zone),
        predecessor_memory_snapshots_(phase_zone),
        phi_replacements_backups_(phase_zone) {}

  void Run();

  OpIndex Replacement(OpIndex index) { return replacements_[index]; }

 private:
  void ProcessBlock(const Block& block, bool compute_start_snapshot);
  void ProcessStructGet(OpIndex op_idx, const StructGetOp& op);
  void ProcessStructSet(OpIndex op_idx, const StructSetOp& op);
  void ProcessArrayLength(OpIndex op_idx, const ArrayLengthOp& op);
  void ProcessArrayGet(const ArrayGetOp& op);
  void ProcessArraySet(const ArraySetOp& op);
  void ProcessWasmAllocateArray(OpIndex op_idx, const WasmAllocateArrayOp& op);
  void ProcessWasmAllocateStruct(OpIndex op_idx);
  void ProcessLoadLike(OpIndex op_idx, OpIndex object, int offset_sentinel);
  void ProcessCall(const CallOp& op);
  void ProcessPhi(OpIndex op_idx, const PhiOp& op);
  OpIndex MaybeReplacePhi(const PhiOp& phi);

  void ProcessStructAtomicRMW(const StructAtomicRMWOp& op);
  void ProcessArrayAtomicRMW(const ArrayAtomicRMWOp& op);
  void ProcessLoad(const LoadOp& op);
  void ProcessStore(const StoreOp& op);

  void DcheckWordBinop(const WordBinopOp& binop);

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

  TurboshaftPipelineKind pipeline_kind_;
  Graph& graph_;
  Zone* phase_zone_;

  FixedOpIndexSidetable<OpIndex> replacements_;

  AliasTable non_aliasing_objects_;
  wle::WasmMemoryContentTable memory_;

  struct Snapshot {
    AliasSnapshot alias_snapshot;
    MemorySnapshot memory_snapshot;
  };
  FixedBlockSidetable<std::optional<Snapshot>> block_to_snapshot_mapping_;

  // {predecessor_alias_snapshots_} and {predecessor_memory_snapshots_} are used
  // as temporary vectors when starting to process a block. We store them as
  // members to avoid reallocation.
  ZoneVector<AliasSnapshot> predecessor_alias_snapshots_;
  ZoneVector<MemorySnapshot> predecessor_memory_snapshots_;

  // When figuring out whether a Phi change should cause a loop revisit, we
  // need to temporarily store all loop Phis' previous replacements. This
  // ZoneVector thus stores pairs of {phi index, previous phi replacement}.
  ZoneVector<std::pair<OpIndex, OpIndex>> phi_replacements_backups_;
};

template <class Next>
class V8_EXPORT_PRIVATE WasmLoadEliminationReducer : public Next {
 public:
  TURBOSHAFT_REDUCER_BOILERPLATE(WasmLoadElimination)

  void Analyze() {
    if (v8_flags.turboshaft_wasm_load_elimination) {
      DCHECK(AllowHandleDereference::IsAllowed());
      analyzer_.Run();
    }
    Next::Analyze();
  }

#if DEBUG
  void EmitReportLoadEliminationError() {
    CHECK(v8_flags.turboshaft_verify_load_elimination);
    if (__ data()->pipeline_kind() == TurboshaftPipelineKind::kWasm) {
      __ WasmCallRuntime(__ phase_zone(), Runtime::kAbort,
                         {__ TagSmi(static_cast<int>(
                             AbortReason::kTurboshaftLoadEliminationError))},
                         __ NoContextConstant());
    } else {
      __ template CallRuntime<runtime::Abort>(
          __ NoContextConstant(),
          {.messageOrMessageId = __ SmiConstant(
               Smi::FromEnum(AbortReason::kTurboshaftLoadEliminationError))});
    }
    __ Unreachable();
  }

  void VerifySingleReplacement(OpIndex actual_idx, OpIndex replacement) {
    RegisterRepresentation actual_rep =
        __ output_graph().Get(actual_idx).outputs_rep()[0];
    RegisterRepresentation replacement_rep =
        __ output_graph().Get(replacement).outputs_rep()[0];

    if (actual_rep == RegisterRepresentation::Simd128()) {
      // TODO(dmercadier): Implement along with support in LLE.
      return;
    }

    // No WLE support is implemented for mismatched (e.g. truncated)
    // representations.
    DCHECK_EQ(actual_rep, replacement_rep);
    IF_NOT (__ Equal(actual_idx, replacement, actual_rep)) {
      if (actual_rep == any_of(RegisterRepresentation::Float32(),
                               RegisterRepresentation::Float64())) {
        // Equality might have returned false because both values are NaN.
        IF (__ Word32BitwiseOr(
                __ Equal(actual_idx, actual_idx, actual_rep),
                __ Equal(replacement, replacement, replacement_rep))) {
          // At least one of {actual_idx} and {replacement} is not NaN.
          EmitReportLoadEliminationError();
        }
      } else {
        EmitReportLoadEliminationError();
      }
    }
  }

  void VerifyReplacement(OpIndex actual_idx, OpIndex replacement) {
    if (const MakeTupleOp* actual_tuple =
            __ output_graph().Get(actual_idx).template TryCast<MakeTupleOp>()) {
      const MakeTupleOp& replacement_tuple =
          __ output_graph().Get(replacement).template Cast<MakeTupleOp>();
      DCHECK_EQ(actual_tuple->input_count, replacement_tuple.input_count);
      for (int i = 0; i < actual_tuple->input_count; ++i) {
        VerifySingleReplacement(actual_tuple->input(i),
                                replacement_tuple.input(i));
      }
      return;
    }
    VerifySingleReplacement(actual_idx, replacement);
  }

  void VerifyStringAsWtf16(OpIndex actual_idx, OpIndex replacement) {
    IF_NOT (__ Equal(actual_idx, replacement,
                     RegisterRepresentation::Tagged())) {
      V<Word32> is_equal = __ template WasmCallBuiltinThroughJumptable<
          deprecated::BuiltinCallDescriptor::WasmStringEqual>(
          {actual_idx, replacement});
      IF_NOT (is_equal) {
        EmitReportLoadEliminationError();
      }
    }
  }

#define VERIFY(Name, ig_index, op, replacement, condition)            \
  if (v8_flags.turboshaft_verify_load_elimination && condition) {     \
    OpIndex actual_idx = Next::ReduceInputGraph##Name(ig_index, op);  \
    if (!actual_idx.valid()) {                                        \
      DCHECK(__ generating_unreachable_operations());                 \
    } else if constexpr (std::is_same_v<Name##Op, StringAsWtf16Op>) { \
      VerifyStringAsWtf16(actual_idx, replacement);                   \
    } else {                                                          \
      VerifyReplacement(actual_idx, replacement);                     \
    }                                                                 \
  }
#else
#define VERIFY(Name, ig_index, op, replacement, condition)
#endif  // DEBUG

#define EMIT_OP(Name) /*                                       force 80 cols*/ \
  OpIndex REDUCE_INPUT_GRAPH(Name)(OpIndex ig_index, const Name##Op& op) {     \
    if (v8_flags.turboshaft_wasm_load_elimination) {                           \
      OpIndex ig_replacement_index = analyzer_.Replacement(ig_index);          \
      if (ig_replacement_index.valid()) {                                      \
        OpIndex replacement = Asm().MapToNewGraph(ig_replacement_index);       \
        VERIFY(Name, ig_index, op, replacement, true)                          \
        return replacement;                                                    \
      }                                                                        \
    }                                                                          \
    return Next::ReduceInputGraph##Name(ig_index, op);                         \
  }

  EMIT_OP(ArrayLength)
  EMIT_OP(StringAsWtf16)
  EMIT_OP(StringPrepareForGetCodeUnit)
  EMIT_OP(AnyConvertExtern)

  OpIndex REDUCE_INPUT_GRAPH(StructGet)(OpIndex ig_index,
                                        const StructGetOp& op) {
    // Atomic loads are never eliminated (not even on unshared objects).
    if (v8_flags.turboshaft_wasm_load_elimination && !op.is_atomic()) {
      OpIndex ig_replacement_index = analyzer_.Replacement(ig_index);
      if (ig_replacement_index.valid()) {
        OpIndex replacement = Asm().MapToNewGraph(ig_replacement_index);
        // We do not verify an eliminated struct.get on a shared base as another
        // thread might have modified the struct field in the meantime.
        VERIFY(StructGet, ig_index, op, replacement, !op.type->is_shared());
        return replacement;
      }
    }
    return Next::ReduceInputGraphStructGet(ig_index, op);
  }

  OpIndex REDUCE_INPUT_GRAPH(StructSet)(OpIndex ig_index,
                                        const StructSetOp& op) {
    if (v8_flags.turboshaft_wasm_load_elimination) {
      OpIndex ig_replacement_index = analyzer_.Replacement(ig_index);
      if (ig_replacement_index.valid()) {
        // For struct.set, "replace with itself" is a sentinel for
        // "unreachable", and those are the only replacements we schedule for
        // this operation.
        DCHECK_EQ(ig_replacement_index, ig_index);
        __ Unreachable();
        return OpIndex::Invalid();
      }
    }
    return Next::ReduceInputGraphStructSet(ig_index, op);
  }

 private:
  WasmLoadEliminationAnalyzer analyzer_{
      Asm().data(), Asm().modifiable_input_graph(), Asm().phase_zone()};
};

#include "src/compiler/turboshaft/undef-assembler-macros.inc"

}  // namespace v8::internal::compiler::turboshaft

#endif  // V8_COMPILER_TURBOSHAFT_WASM_LOAD_ELIMINATION_REDUCER_H_
