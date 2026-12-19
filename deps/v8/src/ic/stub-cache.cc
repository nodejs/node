// Copyright 2012 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/ic/stub-cache.h"

#include <algorithm>

#include "src/ast/ast.h"
#include "src/base/bits.h"
#include "src/heap/heap-inl.h"  // For InYoungGeneration().
#include "src/ic/ic-inl.h"
#include "src/logging/counters.h"
#include "src/objects/cell-inl.h"
#include "src/objects/tagged-value-inl.h"
#include "src/sandbox/sandbox-malloc.h"

namespace v8 {
namespace internal {

StubCache::StubCache(Isolate* isolate) : isolate_(isolate) {
  // Ensure the nullptr (aka Smi::zero()) which StubCache::Get() returns
  // when the entry is not found is not considered as a handler.
  DCHECK(!IC::IsHandler(Tagged<MaybeObject>()));
}

// Hash algorithm for the primary table. This algorithm is replicated in
// the AccessorAssembler.  Returns an index into the table that
// is scaled by 1 << kCacheIndexShift.
int StubCache::PrimaryOffset(Tagged<Name> name, Tagged<Map> map) {
  // Compute the hash of the name (use entire hash field).
  uint32_t field = name->raw_hash_field();
  DCHECK(Name::IsHashFieldComputed(field));
  // Using only the low bits in 64-bit mode is unlikely to increase the
  // risk of collision even if the heap is spread over an area larger than
  // 4Gb (and not at all if it isn't).
  uint32_t map_low32bits =
      static_cast<uint32_t>(map.ptr() ^ (map.ptr() >> kPrimaryTableBits));
  // Base the offset on a simple combination of name and map.
  uint32_t key = map_low32bits + field;
  return key & ((kPrimaryTableSize - 1) << kCacheIndexShift);
}

// Hash algorithm for the secondary table.  This algorithm is replicated in
// assembler. This hash should be sufficiently different from the primary one
// in order to avoid collisions for minified code with short names.
// Returns an index into the table that is scaled by 1 << kCacheIndexShift.
int StubCache::SecondaryOffset(Tagged<Name> name, Tagged<Map> old_map) {
  uint32_t name_low32bits = static_cast<uint32_t>(name.ptr());
  uint32_t map_low32bits = static_cast<uint32_t>(old_map.ptr());
  uint32_t key = (map_low32bits + name_low32bits);
  key = key + (key >> kSecondaryTableBits);
  return key & ((kSecondaryTableSize - 1) << kCacheIndexShift);
}

int StubCache::PrimaryOffsetForTesting(Tagged<Name> name, Tagged<Map> map) {
  return PrimaryOffset(name, map);
}

int StubCache::SecondaryOffsetForTesting(Tagged<Name> name, Tagged<Map> map) {
  return SecondaryOffset(name, map);
}

#ifdef DEBUG
namespace {

bool CommonStubCacheChecks(StubCache* stub_cache, Tagged<Name> name,
                           Tagged<Map> map,
                           Tagged<MaybeObject> handler_or_value,
                           Tagged<Object> maybe_validity_cell) {
  // Validate that the name, handler_or_value, and maybe_validity_cell do not
  // move on scavenge, and that we can use identity checks instead of structural
  // equality checks.
  DCHECK(!HeapLayout::InYoungGeneration(name));
  DCHECK(!HeapLayout::InYoungGeneration(handler_or_value));
  DCHECK(!HeapLayout::InYoungGeneration(maybe_validity_cell));
#ifdef V8_COMPRESS_POINTERS
  // Objects stored in the cache must live in the main cage.
  DCHECK(handler_or_value.IsSmi() || handler_or_value.IsInMainCageBase());
  DCHECK(IsSmi(maybe_validity_cell) ||
         Tagged<MaybeObject>(maybe_validity_cell).IsInMainCageBase());
#endif  // V8_COMPRESS_POINTERS
  DCHECK(IsUniqueName(name));
  if (IsSmi(maybe_validity_cell)) {
    DCHECK_EQ(maybe_validity_cell, Smi::zero());
    if (handler_or_value.ptr() != kNullAddress) {
      DCHECK(IC::IsHandler(handler_or_value));
    }
  } else {
    DCHECK(IsCell(maybe_validity_cell));
    DCHECK_NE(Cast<Cell>(maybe_validity_cell)->maybe_value(),
              Map::kPrototypeChainInvalid);
    DCHECK(handler_or_value.IsStrong() && !handler_or_value.IsSmi());
  }
  return true;
}

}  // namespace
#endif

void StubCache::Set(Tagged<Name> name, Tagged<Map> map,
                    Tagged<MaybeObject> value, Tagged<Object> validity_cell) {
  DCHECK(CommonStubCacheChecks(this, name, map, value, validity_cell));

  // Compute the primary entry.
  int primary_offset = PrimaryOffset(name, map);
  Entry* primary = entry(primary_, primary_offset);
  // If the primary entry holds a live entry, retire it to the secondary cache
  // before overwriting. Skip invalidated inline entries so they don't evict
  // useful secondary entries.
  if (!primary->map.IsSmi() &&
      (primary->validity_cell.IsSmi() ||
       Cast<Cell>(
           StrongTaggedValue::ToObject(isolate(), primary->validity_cell))
               ->maybe_value() != Map::kPrototypeChainInvalid)) {
    Tagged<Map> old_map =
        Cast<Map>(StrongTaggedValue::ToObject(isolate(), primary->map));
    Tagged<Name> old_name =
        Cast<Name>(StrongTaggedValue::ToObject(isolate(), primary->key));
    int secondary_offset = SecondaryOffset(old_name, old_map);
    Entry* secondary = entry(secondary_, secondary_offset);
    *secondary = *primary;
  }

  // Update primary cache.
  primary->key = StrongTaggedValue(name);
  primary->map = StrongTaggedValue(map);
  primary->value = TaggedValue(value);
  primary->validity_cell = StrongTaggedValue(validity_cell);
  isolate()->counters()->megamorphic_stub_cache_updates()->Increment();
}

Tagged<MaybeObject> StubCache::Get(Tagged<Name> name, Tagged<Map> map) {
  DCHECK(CommonStubCacheChecks(this, name, map, Tagged<MaybeObject>(),
                               Smi::zero()));
  int primary_offset = PrimaryOffset(name, map);
  Entry* primary = entry(primary_, primary_offset);
  if (primary->key == name && primary->map == map) {
    return primary->validity_cell.IsSmi()
               ? TaggedValue::ToMaybeObject(isolate(), primary->value)
               : Tagged<MaybeObject>();
  }
  int secondary_offset = SecondaryOffset(name, map);
  Entry* secondary = entry(secondary_, secondary_offset);
  if (secondary->key == name && secondary->map == map) {
    return secondary->validity_cell.IsSmi()
               ? TaggedValue::ToMaybeObject(isolate(), secondary->value)
               : Tagged<MaybeObject>();
  }
  return Tagged<MaybeObject>();
}

void StubCache::Clear() {
  std::ranges::fill(primary_, Entry{});
  std::ranges::fill(secondary_, Entry{});
}

// static
PrototypeHasCache* PrototypeHasCache::New() {
#ifdef V8_ENABLE_SANDBOX_HARDWARE_SUPPORT
  // KeyedHasIC_Megamorphic writes directly to this table from sandboxed
  // builtin code, so allocate it inside the sandbox when hardware sandbox
  // support is enabled. Any future C++ reader must treat entries as untrusted.
  uint8_t* raw = SandboxAllocArray<uint8_t>(sizeof(PrototypeHasCache));
  DCHECK(IsAligned(reinterpret_cast<Address>(raw), alignof(PrototypeHasCache)));
  return new (raw) PrototypeHasCache();
#else
  return new PrototypeHasCache();
#endif  // V8_ENABLE_SANDBOX_HARDWARE_SUPPORT
}

// static
void PrototypeHasCache::Delete(PrototypeHasCache* cache) {
#ifdef V8_ENABLE_SANDBOX_HARDWARE_SUPPORT
  if (cache != nullptr) {
    cache->~PrototypeHasCache();
    SandboxFree(cache);
  }
#else
  delete cache;
#endif  // V8_ENABLE_SANDBOX_HARDWARE_SUPPORT
}

}  // namespace internal
}  // namespace v8
