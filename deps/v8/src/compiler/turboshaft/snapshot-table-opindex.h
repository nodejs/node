// Copyright 2022 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_COMPILER_TURBOSHAFT_SNAPSHOT_TABLE_OPINDEX_H_
#define V8_COMPILER_TURBOSHAFT_SNAPSHOT_TABLE_OPINDEX_H_

#include <optional>
#include <type_traits>
#include <utility>

#include "src/compiler/turboshaft/index.h"
#include "src/compiler/turboshaft/snapshot-table.h"

namespace v8::internal::compiler::turboshaft {
// A Wrapper around a SnapshotTable, which takes care of mapping OpIndex to Key.
// It uses a ZoneAbslFlatHashMap to store this mapping, and is thus more
// appropriate for cases where not many OpIndex have a corresponding key.
template <class Value, class KeyData, class Super>
class SparseOpIndexSnapshotTableBase : public Super {
 public:
  using Base = Super;
  using Key = typename Super::Key;

  explicit SparseOpIndexSnapshotTableBase(Zone* zone)
      : Base(zone), indices_to_keys_(zone) {}

  using Base::Get;
  Value Get(OpIndex idx) const {
    auto it = indices_to_keys_.find(idx);
    if (it == indices_to_keys_.end()) return Value{};
    return Base::Get(it->second);
  }

  Value GetPredecessorValue(OpIndex idx, int predecessor_index) {
    auto it = indices_to_keys_.find(idx);
    if (it == indices_to_keys_.end()) return Value{};
    return Base::GetPredecessorValue(it->second, predecessor_index);
  }

  using Base::Set;
  bool Set(OpIndex idx, Value new_value) {
    Key key = GetOrCreateKey(idx);
    return Base::Set(key, std::move(new_value));
  }

  // Disabled when `KeyData` is `OpIndex` because `idx` is stored automatically
  // in `key.data()` (and to avoid ambiguity when `Value` is also `OpIndex`).
  void NewKey(OpIndex idx, KeyData data, Value initial_value = Value{})
    requires(!std::is_same_v<KeyData, OpIndex>)
  {
    InsertNewKey(idx, std::move(data), std::move(initial_value));
  }
  void NewKey(OpIndex idx, Value initial_value = Value{}) {
    if constexpr (std::is_same_v<KeyData, OpIndex>) {
      InsertNewKey(idx, idx, std::move(initial_value));
    } else {
      InsertNewKey(idx, KeyData{}, std::move(initial_value));
    }
  }

  bool HasKeyFor(OpIndex idx) const {
    return indices_to_keys_.find(idx) != indices_to_keys_.end();
  }

  std::optional<Key> TryGetKeyFor(OpIndex idx) const {
    auto it = indices_to_keys_.find(idx);
    if (it != indices_to_keys_.end()) return it->second;
    return std::nullopt;
  }

  auto begin() { return indices_to_keys_.begin(); }
  auto end() { return indices_to_keys_.end(); }
  bool empty() const { return indices_to_keys_.empty(); }

 private:
  Key InsertNewKey(OpIndex idx, KeyData data, Value initial_value) {
    DCHECK(!indices_to_keys_.contains(idx));
    Key key = SnapshotTable<Value, KeyData>::NewKey(std::move(data),
                                                    std::move(initial_value));
    indices_to_keys_.emplace(idx, key);
    if constexpr (!std::is_same_v<Super, SnapshotTable<Value, KeyData>>) {
      Base::NotifyNewKey(key);
    }
    return key;
  }

  Key GetOrCreateKey(OpIndex idx) {
    auto it = indices_to_keys_.find(idx);
    if (it != indices_to_keys_.end()) return it->second;
    if constexpr (std::is_same_v<KeyData, OpIndex>) {
      return InsertNewKey(idx, idx, Value{});
    } else {
      return InsertNewKey(idx, KeyData{}, Value{});
    }
  }
  ZoneAbslFlatHashMap<OpIndex, Key> indices_to_keys_;
};

template <class Value, class KeyData = NoKeyData>
class SparseOpIndexSnapshotTable
    : public SparseOpIndexSnapshotTableBase<Value, KeyData,
                                            SnapshotTable<Value, KeyData>> {
 public:
  using SparseOpIndexSnapshotTableBase<
      Value, KeyData,
      SnapshotTable<Value, KeyData>>::SparseOpIndexSnapshotTableBase;
};

// A change-tracking variant of `SparseOpIndexSnapshotTable` backed by
// `ChangeTrackingSnapshotTable`. `KeyData` defaults to `OpIndex`; when
// `KeyData` is `OpIndex`, `NewKey` and `Set` automatically store the key's
// `OpIndex` in `key.data()` so `OnNewKey` and `OnValueChange` can recover it.
template <class Derived, class Value, class KeyData = OpIndex>
class ChangeTrackingSparseOpIndexSnapshotTable
    : public SparseOpIndexSnapshotTableBase<
          Value, KeyData,
          ChangeTrackingSnapshotTable<Derived, Value, KeyData>> {
 public:
  using SparseOpIndexSnapshotTableBase<
      Value, KeyData, ChangeTrackingSnapshotTable<Derived, Value, KeyData>>::
      SparseOpIndexSnapshotTableBase;
};

}  // namespace v8::internal::compiler::turboshaft

#endif  // V8_COMPILER_TURBOSHAFT_SNAPSHOT_TABLE_OPINDEX_H_
