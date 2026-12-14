// Copyright 2016 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/snapshot/serializer.h"

#include <algorithm>
#include <cstring>

#include "include/v8-internal.h"
#include "src/base/logging.h"
#include "src/base/synchronization-point-support.h"
#include "src/base/unique-array.h"
#include "src/codegen/assembler-inl.h"
#include "src/common/globals.h"
#include "src/handles/global-handles-inl.h"
#include "src/heap/heap-inl.h"  // For Space::identity().
#include "src/heap/mutable-page-inl.h"
#include "src/heap/read-only-heap.h"
#include "src/heap/visit-object.h"
#include "src/objects/allocation-site.h"
#include "src/objects/code.h"
#include "src/objects/descriptor-array.h"
#include "src/objects/instance-type-checker.h"
#include "src/objects/instance-type.h"
#include "src/objects/js-array-buffer-inl.h"
#include "src/objects/map.h"
#include "src/objects/objects-body-descriptors-inl.h"
#include "src/objects/script-inl.h"
#include "src/objects/slots-inl.h"
#include "src/objects/slots.h"
#include "src/objects/smi.h"
#include "src/sandbox/check.h"
#include "src/sandbox/js-dispatch-table-inl.h"
#include "src/sandbox/sandbox.h"
#include "src/snapshot/embedded/embedded-data.h"
#include "src/snapshot/serializer-deserializer.h"
#include "src/snapshot/serializer-inl.h"
#include "src/snapshot/trusted-section-serializer.h"

namespace v8 {
namespace internal {

Serializer::Serializer(Isolate* isolate, Snapshot::SerializerFlags flags)
    : isolate_(isolate),
      reference_map_(isolate),
      external_reference_encoder_(isolate),
      root_index_map_(isolate),
      deferred_objects_(isolate->heap()),
      forward_refs_per_pending_object_(isolate->heap()),
      flags_(flags)
#ifdef DEBUG
      ,
      back_refs_(isolate->heap()),
      stack_(isolate->heap())
#endif
{
#ifdef VERBOSE_SERIALIZATION_STATISTICS
  if (v8_flags.serialization_statistics) {
    for (int space = 0; space < kNumberOfSnapshotSpaces; ++space) {
      // Value-initialized to 0.
      instance_type_count_[space] = std::make_unique<int[]>(kInstanceTypes);
      instance_type_size_[space] = std::make_unique<size_t[]>(kInstanceTypes);
    }
  }
#endif  // VERBOSE_SERIALIZATION_STATISTICS
}

#ifdef DEBUG
void Serializer::PopStack() { stack_.Pop(); }
#endif

void Serializer::CountAllocation(Tagged<Map> map, int size,
                                 SnapshotSpace space) {
  DCHECK(v8_flags.serialization_statistics);

  const int space_number = static_cast<int>(space);
  allocation_size_[space_number] += size;
#ifdef VERBOSE_SERIALIZATION_STATISTICS
  int instance_type = map->instance_type();
  instance_type_count_[space_number][instance_type]++;
  instance_type_size_[space_number][instance_type] += size;
#endif  // VERBOSE_SERIALIZATION_STATISTICS
}

int Serializer::TotalAllocationSize() const {
  int sum = 0;
  for (int space = 0; space < kNumberOfSnapshotSpaces; space++) {
    sum += allocation_size_[space];
  }
  if (const TrustedSectionSerializer* trusted = trusted_serializer()) {
    sum += trusted->TotalAllocationSize();
  }
  return sum;
}

namespace {

const char* ToString(SnapshotSpace space) {
  switch (space) {
    case SnapshotSpace::kReadOnlyHeap:
      return "ReadOnlyHeap";
    case SnapshotSpace::kOld:
      return "Old";
    case SnapshotSpace::kCode:
      return "Code";
    case SnapshotSpace::kTrusted:
      return "Trusted";
  }
  UNREACHABLE();
}

}  // namespace

void Serializer::OutputStatistics(const char* name) {
  if (!v8_flags.serialization_statistics) return;

  PrintF("%s:\n", name);
  if (!serializer_tracks_serialization_statistics()) {
    PrintF("  <serialization statistics are not tracked>\n");
    return;
  }

  PrintF("  Spaces (bytes):\n");

  static constexpr SnapshotSpace kAllSnapshotSpaces[] = {
      SnapshotSpace::kReadOnlyHeap,
      SnapshotSpace::kOld,
      SnapshotSpace::kCode,
  };

  for (SnapshotSpace space : kAllSnapshotSpaces) {
    PrintF("%16s", ToString(space));
  }
  PrintF("\n");

  for (SnapshotSpace space : kAllSnapshotSpaces) {
    PrintF("%16zu", allocation_size_[static_cast<int>(space)]);
  }
  PrintF("\n");

#ifdef VERBOSE_SERIALIZATION_STATISTICS
  PrintF("  Instance types (count and bytes):\n");
#define PRINT_INSTANCE_TYPE(Name)                                           \
  for (SnapshotSpace space : kAllSnapshotSpaces) {                          \
    const int space_i = static_cast<int>(space);                            \
    if (instance_type_count_[space_i][Name]) {                              \
      PrintF("%10d %10zu  %-10s %s\n", instance_type_count_[space_i][Name], \
             instance_type_size_[space_i][Name], ToString(space), #Name);   \
    }                                                                       \
  }
  INSTANCE_TYPE_LIST(PRINT_INSTANCE_TYPE)
#undef PRINT_INSTANCE_TYPE
  PrintF("\n");
#endif  // VERBOSE_SERIALIZATION_STATISTICS
}

void Serializer::SerializeDeferredObjects() {
  if (v8_flags.trace_serializer) {
    PrintF("Serializing deferred objects\n");
  }
  WHILE_WITH_HANDLE_SCOPE(isolate(), !deferred_objects_.empty()) {
    Handle<HeapObject> obj = handle(deferred_objects_.Pop(), isolate());

    const SerializerReference* back_reference =
        reference_map()->LookupReference(obj);
    if (back_reference != nullptr) {
      if (v8_flags.trace_serializer) {
        PrintF(" Deferred heap object ");
        ShortPrint(*obj);
        PrintF(" was already serialized\n");
      }
      continue;
    }

    if (v8_flags.trace_serializer) {
      PrintF(" Encoding deferred heap object\n");
    }
    SerializeDeferredObject(obj);
  }
  sink_.Put(kSynchronize, "Finished with deferred objects");
}

void Serializer::SerializeDeferredObject(Handle<HeapObject> obj) {
  ObjectSerializer obj_serializer(this, obj, &sink_);
  obj_serializer.Serialize(SlotType::kAnySlot);
}

void Serializer::SerializeObject(Handle<HeapObject> obj, SlotType slot_type) {
  if (IsInaccessible(*obj)) {
    // Only some roots are inaccessible.
    bool result = SerializeRoot(*obj);
    DCHECK(result);
    USE(result);
    return;
  }
  if (IsThinString(*obj)) {
    // ThinStrings are just an indirection to an internalized string, so elide
    // the indirection and serialize the actual string directly.
    obj = handle(Cast<ThinString>(*obj)->actual(), isolate());
  } else if (Is<Code>(*obj)) {
    Tagged<Code> code = TrustedCast<Code>(*obj);
    // The only expected Code objects here are baseline code and builtins.
    if (code->kind() == CodeKind::BASELINE) {
      // For now just serialize the BytecodeArray instead of baseline code.
      // TODO(v8:11429,pthier): Handle Baseline code in cases we want to
      // serialize it.
      SBXCHECK(OutsideSandbox(code.address()));
      obj = handle(code->bytecode_or_interpreter_data(), isolate());
    } else {
      CHECK(code->is_builtin());
    }
  }
  SerializeObjectImpl(obj, slot_type);
}

bool Serializer::MustBeDeferred(Tagged<HeapObject> object) { return false; }

void Serializer::VisitRootPointers(Root root, const char* description,
                                   FullObjectSlot start, FullObjectSlot end) {
  for (FullObjectSlot current = start; current < end; ++current) {
    SerializeRootObject(current);
  }
}

void Serializer::SerializeRootObject(FullObjectSlot slot) {
  Tagged<Object> o = *slot;
  if (IsSmi(o)) {
    PutSmiRoot(slot);
  } else {
    SerializeObject(Handle<HeapObject>(slot.location()), SlotType::kAnySlot);
  }
}

#ifdef DEBUG
void Serializer::PrintStack() { PrintStack(std::cout); }

void Serializer::PrintStack(std::ostream& out) {
  for (const auto o : stack_) {
    Print(*o, out);
    out << "\n";
  }
}
#endif  // DEBUG

bool Serializer::SerializeRoot(Tagged<HeapObject> obj) {
  RootIndex root_index;
  // Derived serializers are responsible for determining if the root has
  // actually been serialized before calling this.
  if (root_index_map()->Lookup(obj, &root_index)) {
    PutRoot(root_index);
    return true;
  }
  return false;
}

bool Serializer::SerializeBackReference(Tagged<HeapObject> obj) {
  DisallowGarbageCollection no_gc;
  const SerializerReference* reference = reference_map_.LookupReference(obj);
  if (reference == nullptr) return false;
  // Encode the location of an already deserialized object in order to write
  // its location into a later object.  We can encode the location as an
  // offset from the start of the deserialized objects or as an offset
  // backwards from the current allocation pointer.
  if (reference->is_attached_reference()) {
    if (v8_flags.trace_serializer) {
      PrintF(" Encoding attached reference %d\n",
             reference->attached_reference_index());
    }
    PutAttachedReference(*reference);
  } else {
    DCHECK(reference->is_back_reference());
    if (v8_flags.trace_serializer) {
      PrintF(" Encoding back reference to: ");
      ShortPrint(obj);
      PrintF("\n");
    }

    PutBackReference(obj, *reference);
  }
  return true;
}

bool Serializer::SerializePendingObject(Tagged<HeapObject> obj) {
  PendingObjectReferences* refs_to_object =
      forward_refs_per_pending_object_.Find(obj);
  if (refs_to_object == nullptr) {
    return false;
  }
  PutPendingForwardReference(*refs_to_object);
  return true;
}

bool Serializer::ObjectIsBytecodeHandler(Tagged<HeapObject> obj) const {
  if (!Is<Code>(obj)) return false;
  Tagged<Code> code = TrustedCast<Code>(obj);
  return (code->kind() == CodeKind::BYTECODE_HANDLER);
}

void Serializer::PutRoot(RootIndex root) {
  DisallowGarbageCollection no_gc;
  int root_index = static_cast<int>(root);
  Tagged<HeapObject> object = Cast<HeapObject>(isolate()->root(root));
  if (v8_flags.trace_serializer) {
    PrintF(" Encoding root %d:", root_index);
    ShortPrint(object);
    PrintF("\n");
  }

  SBXCHECK_IMPLIES(RootsTable::IsInTrustedObjectMapList(root),
                   RootsTable::IsInSerializableTrustedObjectMapList(root) ||
                       allow_serializing_all_trusted_objects());

  // Assert that the first 32 root array items are a conscious choice. They are
  // chosen so that the most common ones can be encoded more efficiently.
  static_assert(static_cast<int>(RootIndex::kArgumentsMarker) ==
                kRootArrayConstantsCount);

  // TODO(ulan): Check that it works with young large objects.
  if (root_index < kRootArrayConstantsCount &&
      !HeapLayout::InYoungGeneration(object)) {
    sink_.Put(RootArrayConstant::Encode(root), "RootConstant");
  } else {
    sink_.Put(kRootArray, "RootSerialization");
    sink_.PutUint30(root_index, "root_index");
  }
}

void Serializer::PutSmiRoot(FullObjectSlot slot) {
  // Serializing a smi root in compressed pointer builds will serialize the
  // full object slot (of kSystemPointerSize) to avoid complications during
  // deserialization (endianness or smi sequences).
  static_assert(decltype(slot)::kSlotDataSize == sizeof(Address));
  static_assert(decltype(slot)::kSlotDataSize == kSystemPointerSize);
  static constexpr int bytes_to_output = decltype(slot)::kSlotDataSize;
  static constexpr int size_in_tagged = bytes_to_output >> kTaggedSizeLog2;
  sink_.Put(FixedRawDataWithSize::Encode(size_in_tagged), "Smi");

  Address raw_value = Cast<Smi>(*slot).ptr();
  const uint8_t* raw_value_as_bytes =
      reinterpret_cast<const uint8_t*>(&raw_value);
  sink_.PutRaw(raw_value_as_bytes, bytes_to_output, "Bytes");
}

void Serializer::PutBackReference(Tagged<HeapObject> object,
                                  SerializerReference reference) {
  uint32_t index = reference.back_ref_index();
  DCHECK_EQ(object, *back_refs_[index]);
  size_t pos = sink_.Position();
  sink_.Put(kBackref, "Backref");
  sink_.PutUint30(index, "BackRefIndex");
  uint8_t len = base::checked_cast<uint8_t>(sink_.Position() - pos);
  backref_locations_.push_back({pos, index, len});
  if (index >= backref_counts_.size()) {
    backref_counts_.resize(num_back_refs_, 0);
  }
  backref_counts_[index]++;
}

void Serializer::PutAttachedReference(SerializerReference reference) {
  DCHECK(reference.is_attached_reference());
  sink_.Put(kAttachedReference, "AttachedRef");
  sink_.PutUint30(reference.attached_reference_index(), "AttachedRefIndex");
}

void Serializer::PutRepeatRoot(int repeat_count, RootIndex root_index) {
  if (repeat_count <= kLastEncodableFixedRepeatRootCount) {
    sink_.Put(FixedRepeatRootWithCount::Encode(repeat_count),
              "FixedRepeatRoot");
  } else {
    sink_.Put(kVariableRepeatRoot, "VariableRepeatRoot");
    sink_.PutUint30(VariableRepeatRootCount::Encode(repeat_count),
                    "repeat count");
  }
  DCHECK_LE(static_cast<uint32_t>(root_index), UINT8_MAX);
  sink_.Put(static_cast<uint8_t>(root_index), "root index");
}

void Serializer::PutPendingForwardReference(PendingObjectReferences& refs) {
  sink_.Put(kRegisterPendingForwardRef, "RegisterPendingForwardRef");
  unresolved_forward_refs_++;
  // Register the current slot with the pending object.
  int forward_ref_id = next_forward_ref_id_++;
  if (refs == nullptr) {
    // The IdentityMap holding the pending object reference vectors does not
    // support non-trivial types; in particular it doesn't support destructors
    // on values. So, we manually allocate a vector with new, and delete it when
    // resolving the pending object.
    refs = new std::vector<int>();
  }
  refs->push_back(forward_ref_id);
}

void Serializer::ResolvePendingForwardReference(int forward_reference_id) {
  sink_.Put(kResolvePendingForwardRef, "ResolvePendingForwardRef");
  sink_.PutUint30(forward_reference_id, "with this index");
  unresolved_forward_refs_--;

  // If there are no more unresolved forward refs, reset the forward ref id to
  // zero so that future forward refs compress better.
  if (unresolved_forward_refs_ == 0) {
    next_forward_ref_id_ = 0;
  }
}

ExternalReferenceEncoder::Value Serializer::EncodeExternalReference(
    Address addr) {
  Maybe<ExternalReferenceEncoder::Value> result =
      external_reference_encoder_.TryEncode(addr);
  if (result.IsNothing()) {
#ifdef DEBUG
    PrintStack(std::cerr);
#endif
    void* addr_ptr = reinterpret_cast<void*>(addr);
    v8::base::OS::PrintError("Unknown external reference %p.\n", addr_ptr);
    v8::base::OS::PrintError("%s\n",
                             ExternalReferenceTable::ResolveSymbol(addr_ptr));
    v8::base::OS::Abort();
  }
  return result.FromJust();
}

void Serializer::PutTrustedExternalRef(uint32_t index) {
  if (index == next_trusted_external_ref_) {
    ++next_trusted_external_ref_;
    sink_.Put(kNextTrustedExternalRef, "NextTrustedExternalRef");
  } else {
    DCHECK_LT(index, next_trusted_external_ref_);
    sink_.Put(kTrustedExternalRef, "TrustedExternalRef");
    sink_.PutUint30(index, "TrustedExternalRefIndex");
  }
}

// The untrusted section must not contain external pointers or their tags, so
// it refers to them by index into a table in the trusted section.
bool Serializer::SerializeTrustedExternalReference(
    ExternalReferenceEncoder::Value reference, ExternalPointerTag tag) {
  TrustedSectionSerializer* trusted = trusted_serializer();
  if (!V8_ENABLE_SANDBOX_BOOL || trusted == nullptr) return false;
  PutTrustedExternalRef(trusted->AddExternalReference(reference, tag));
  return true;
}

bool Serializer::SerializeTrustedExternalStringResource(
    ExternalReferenceEncoder::Value reference) {
  TrustedSectionSerializer* trusted = trusted_serializer();
  if (!V8_ENABLE_SANDBOX_BOOL || trusted == nullptr) return false;
  PutTrustedExternalRef(
      trusted->AddCppHeapPointer(reference, kExternalStringResourceTag));
  return true;
}

// The untrusted section can only reach exposed trusted objects, and exports
// all of them. Which trusted objects a code cache may contain is decided by
// SERIALIZABLE_TRUSTED_OBJECT_MAP_ROOT_LIST (see Serializer::PutRoot).
bool Serializer::SerializeTrustedExport(Tagged<HeapObject> obj) {
  TrustedSectionSerializer* trusted = trusted_serializer();
  if (!V8_ENABLE_SANDBOX_BOOL || trusted == nullptr ||
      !IsExposedTrustedObject(obj)) {
    return false;
  }
  if (v8_flags.trace_serializer) {
    PrintF(" Encoding trusted export reference to: ");
    ShortPrint(obj);
    PrintF("\n");
  }
  sink_.Put(kTrustedExportRef, "TrustedExportRef");
  sink_.PutUint30(trusted->Export(obj), "TrustedExportIndex");
  return true;
}

bool Serializer::SerializeTrustedJSDispatchEntry(JSDispatchHandle handle) {
  TrustedSectionSerializer* trusted = trusted_serializer();
  if (!V8_ENABLE_SANDBOX_BOOL || trusted == nullptr) return false;
  PutTrustedExternalRef(trusted->AddJSDispatchEntry(handle));
  return true;
}

void Serializer::RegisterObjectIsPending(Tagged<HeapObject> obj) {
  DisallowGarbageCollection no_gc;
  if (IsNotMappedSymbol(obj)) return;

  // Add the given object to the pending objects -> forward refs map.
  auto find_result = forward_refs_per_pending_object_.FindOrInsert(obj);
  USE(find_result);

  // If the above emplace didn't actually add the object, then the object must
  // already have been registered pending by deferring. It might not be in the
  // deferred objects queue though, since it may be the very object we just
  // popped off that queue, so just check that it can be deferred.
  DCHECK_IMPLIES(find_result.already_exists, *find_result.entry != nullptr);
  DCHECK_IMPLIES(find_result.already_exists,
                 CanBeDeferred(obj, SlotType::kAnySlot));
}

void Serializer::ResolvePendingObject(Tagged<HeapObject> obj) {
  DisallowGarbageCollection no_gc;
  if (IsNotMappedSymbol(obj)) return;

  std::vector<int>* refs;
  CHECK(forward_refs_per_pending_object_.Delete(obj, &refs));
  if (refs) {
    for (int index : *refs) {
      ResolvePendingForwardReference(index);
    }
    // See PutPendingForwardReference -- we have to manually manage the memory
    // of non-trivial IdentityMap values.
    delete refs;
  }
}

void Serializer::OptimizeBackReferences() {
  std::vector<uint32_t> candidates;
  for (uint32_t i = 0; i < backref_counts_.size(); i++) {
    if (backref_counts_[i] >= 2) {
      candidates.push_back(i);
    }
  }
  if (candidates.empty()) {
    backref_locations_.clear();
    backref_counts_.clear();
    return;
  }

  if (candidates.size() > kFixedBackrefCount) {
    std::partial_sort(candidates.begin(),
                      candidates.begin() + kFixedBackrefCount, candidates.end(),
                      [this](uint32_t a, uint32_t b) {
                        if (backref_counts_[a] != backref_counts_[b]) {
                          return backref_counts_[a] > backref_counts_[b];
                        }
                        return a > b;
                      });
    candidates.resize(kFixedBackrefCount);
  }

  // -1: not selected; -2: selected, awaiting 1st occurrence; >= 0: fixed slot.
  std::vector<int16_t> fixed_slot(backref_counts_.size(), -1);
  for (uint32_t index : candidates) {
    fixed_slot[index] = -2;
  }

  uint8_t* data = sink_.MutableData();
  size_t read_pos = 0;
  size_t write_pos = 0;
  int16_t next_slot = 0;

  for (const BackrefLocation& loc : backref_locations_) {
    int16_t slot = fixed_slot[loc.index];
    if (slot == -1) continue;
    if (slot == -2) {
      DCHECK_EQ(data[loc.position], kBackref);
      data[loc.position] = kRegisterFixedBackref;
      fixed_slot[loc.index] = next_slot++;
      continue;
    }
    size_t span = loc.position - read_pos;
    if (write_pos != read_pos && span > 0) {
      std::memmove(data + write_pos, data + read_pos, span);
    }
    write_pos += span;
    data[write_pos++] = FixedBackref::Encode(slot);
    read_pos = loc.position + loc.length;
  }

  if (write_pos != read_pos) {
    size_t tail = sink_.Position() - read_pos;
    if (tail > 0) {
      std::memmove(data + write_pos, data + read_pos, tail);
    }
    write_pos += tail;
    sink_.Resize(write_pos);
  }
  backref_locations_.clear();
  backref_counts_.clear();
}

void Serializer::Pad(int padding_offset) {
  DCHECK(backref_locations_.empty());
  // The non-branching GetInt will read up to 3 bytes too far, so we need
  // to pad the snapshot to make sure we don't read over the end.
  for (unsigned i = 0; i < sizeof(int32_t) - 1; i++) {
    sink_.Put(kNop, "Padding");
  }
  // Pad up to pointer size for checksum.
  while (!IsAligned(sink_.Position() + padding_offset, kPointerAlignment)) {
    sink_.Put(kNop, "Padding");
  }
}

void Serializer::FinishUntrustedSection() {
  sink_.Put(kSynchronize, "EndOfUntrustedSection");
  OptimizeBackReferences();
  Pad();
}

void Serializer::InitializeCodeAddressMap() {
  isolate_->InitializeLoggingAndCounters();
  code_address_map_ = std::make_unique<CodeAddressMap>(isolate_);
}

Tagged<InstructionStream> Serializer::CopyCode(
    Tagged<InstructionStream> istream) {
  code_buffer_.clear();  // Clear buffer without deleting backing store.
  // Add InstructionStream padding which is usually added by the allocator.
  // While this doesn't guarantee the exact same alignment, it's enough to
  // fulfill the alignment requirements of writes during relocation.
  code_buffer_.resize(InstructionStream::kCodeAlignmentMinusCodeHeader);
  int size = istream->Size();
  code_buffer_.insert(code_buffer_.end(),
                      reinterpret_cast<uint8_t*>(istream.address()),
                      reinterpret_cast<uint8_t*>(istream.address() + size));
  // When pointer compression is enabled the checked cast will try to
  // decompress map field of off-heap InstructionStream object.
  return UncheckedCast<InstructionStream>(
      HeapObject::FromAddress(reinterpret_cast<Address>(
          &code_buffer_[InstructionStream::kCodeAlignmentMinusCodeHeader])));
}

void Serializer::ObjectSerializer::SerializePrologue(SnapshotSpace space,
                                                     int size,
                                                     Tagged<Map> map) {
  if (serializer_->code_address_map_) {
    const char* code_name =
        serializer_->code_address_map_->Lookup(object_->address());
    LOG(serializer_->isolate_,
        CodeNameEvent(object_->address(), static_cast<int>(sink_->Position()),
                      code_name));
  }

  SBXCHECK_GT(size, kTaggedSize);
  SBXCHECK(IsAligned(size, kTaggedSize));

  if (IsMetaMap(*object_)) {
    if (map == ReadOnlyRoots(isolate()).meta_map()) {
      DCHECK_EQ(space, SnapshotSpace::kReadOnlyHeap);
      sink_->Put(kNewContextlessMetaMap, "NewContextlessMetaMap");
      sink_->PutUint30(map->instance_type(), "MetaMapInstanceType");
    } else {
      DCHECK_EQ(space, SnapshotSpace::kOld);
      DCHECK(IsContext(map->native_context_or_null()));
      sink_->Put(kNewContextfulMetaMap, "NewContextfulMetaMap");
      sink_->PutUint30(map->instance_type(), "MetaMapInstanceType");

      // Defer serialization of the native context in order to break
      // a potential cycle through the map slot:
      //   MAP -> meta map -> NativeContext -> ... -> MAP
      // Otherwise it'll be a "forward ref to a map" problem: deserializer
      // will not be able to create {obj} because {MAP} is not deserialized yet.
      Tagged<NativeContext> native_context = map->native_context();

      // Sanity check - the native context must not be serialized yet since
      // it has a contextful map and thus the respective meta map must be
      // serialized first. So we don't have to search the native context
      // among the back refs before adding it to the deferred queue.
      DCHECK_NULL(
          serializer_->reference_map()->LookupReference(native_context));

      if (!serializer_->forward_refs_per_pending_object_.Find(native_context)) {
        serializer_->RegisterObjectIsPending(native_context);
        serializer_->QueueDeferredObject(native_context);
      }
    }
    DCHECK_EQ(size, Map::kSize);
  } else {
    sink_->Put(NewObject::Encode(space), "NewObject");

    // Until the space for the object is allocated, it is considered "pending".
    serializer_->RegisterObjectIsPending(*object_);

    // Serialize map (first word of the object) before anything else, so that
    // the deserializer can access it when allocating. Make sure that the map
    // is known to be being serialized for the map slot, so that it is not
    // deferred.
    DCHECK(IsMap(map));
    serializer_->SerializeObject(handle(map, isolate()), SlotType::kMapSlot);
    // The deserializer reads the size of fixed-size objects from their map.
    if (map->instance_size_in_words() == kVariableSizeSentinel) {
      sink_->PutUint30(size >> kObjectAlignmentBits, "ObjectSizeInWords");
    }
    if (IsExtendedMap(*object_)) {
      // Extended maps store their actual size in bit_field_ex_, write it
      // upfront to make sure the ExtendedMap size can be fully initialized,
      // before deserializing tagged fields which might cause GC.
      // It must be serialized right after the map field.
      sink_->Put(kExtendedMapBitFieldEx, "NewExtendedMap");
      sink_->Put(Cast<ExtendedMap>(*object_)->bit_field_ex(),
                 "ExtendedMap::bit_field_ex");
    }

    // Make sure the map serialization didn't accidentally recursively serialize
    // this object.
    DCHECK_IMPLIES(
        !serializer_->IsNotMappedSymbol(*object_),
        serializer_->reference_map()->LookupReference(object_) == nullptr);

    // To support deserializing pending objects referenced through indirect
    // pointers, we need to make sure that the 'self' indirect pointer is
    // initialized before the pending reference is resolved. Otherwise, the
    // object cannot be referenced.
    if (V8_ENABLE_SANDBOX_BOOL && IsExposedTrustedObject(*object_)) {
      SBXCHECK_EQ(space, SnapshotSpace::kTrusted);
      sink_->Put(kInitializeSelfTrustedPointer, "InitializeSelfTrustedPointer");
    }

    // Now that the object is allocated, we can resolve pending references to
    // it.
    serializer_->ResolvePendingObject(*object_);
  }

  if (v8_flags.serialization_statistics) {
    serializer_->CountAllocation(object_->map(), size, space);
  }

  // The snapshot should only contain internalized strings (since these end up
  // in RO space). If this DCHECK fails, allocate the object_ String through
  // Factory::InternalizeString instead.
  // TODO(jgruber,v8:13789): Try to enable this DCHECK once custom snapshots
  // can extend RO space. We may have to do a pass over the heap prior to
  // serialization that in-place converts all strings to internalized strings.
  // DCHECK_IMPLIES(object_->IsString(), object_->IsInternalizedString());

  // Mark this object as already serialized, and add it to the reference map so
  // that it can be accessed by backreference by future objects.
  serializer_->num_back_refs_++;
#ifdef DEBUG
  serializer_->back_refs_.Push(*object_);
  DCHECK_EQ(serializer_->back_refs_.size(), serializer_->num_back_refs_);
#endif
  if (!serializer_->IsNotMappedSymbol(*object_)) {
    // Only add the object to the map if it's not not_mapped_symbol, else
    // the reference IdentityMap has issues. We don't expect to have back
    // references to the not_mapped_symbol anyway, so it's fine.
    SerializerReference back_reference =
        SerializerReference::BackReference(serializer_->num_back_refs_ - 1);
    serializer_->reference_map()->Add(*object_, back_reference);
    DCHECK_EQ(*object_,
              *serializer_->back_refs_[back_reference.back_ref_index()]);
    DCHECK_EQ(back_reference.back_ref_index(), serializer_->reference_map()
                                                   ->LookupReference(object_)
                                                   ->back_ref_index());
  }
}

uint32_t Serializer::ObjectSerializer::SerializeBackingStore(
    void* backing_store, uint32_t byte_length, Maybe<uint32_t> max_byte_length,
    SharedFlag is_shared, bool is_immutable) {
  DisallowGarbageCollection no_gc;
  const SerializerReference* reference_ptr =
      serializer_->reference_map()->LookupBackingStore(backing_store);

  // Serialize the off-heap backing store.
  if (reference_ptr) {
    return reference_ptr->off_heap_backing_store_index();
  }
  DCHECK(!(is_shared && is_immutable));
  DCHECK(!(max_byte_length.IsJust() && is_immutable));
  if (max_byte_length.IsJust()) {
    sink_->Put(kOffHeapResizableBackingStore,
               "Off-heap resizable backing store");
  } else {
    sink_->Put(kOffHeapBackingStore, "Off-heap backing store");
  }
  sink_->PutUint32(byte_length, "length");
  uint8_t flags = OffHeapBackingStoreSharedBit::encode(is_shared.value()) |
                  OffHeapBackingStoreImmutableBit::encode(is_immutable);
  sink_->Put(flags, "flags");
  if (max_byte_length.IsJust()) {
    sink_->PutUint32(max_byte_length.FromJust(), "max length");
  }
  sink_->PutRaw(static_cast<uint8_t*>(backing_store), byte_length,
                "BackingStore");
  DCHECK_NE(0, serializer_->seen_backing_stores_index_);
  SerializerReference reference =
      SerializerReference::OffHeapBackingStoreReference(
          serializer_->seen_backing_stores_index_++);
  // Mark this backing store as already serialized.
  serializer_->reference_map()->AddBackingStore(backing_store, reference);
  return reference.off_heap_backing_store_index();
}

void Serializer::ObjectSerializer::SerializeJSTypedArray() {
  uint32_t ref = kEmptyBackingStoreRefSentinel;
  {
    DisallowGarbageCollection no_gc;
    Tagged<JSTypedArray> typed_array = Cast<JSTypedArray>(*object_);
    if (!typed_array->is_on_heap() && !typed_array->IsDetachedOrOutOfBounds()) {
      // Explicitly serialize the backing store now.
      Tagged<JSArrayBuffer> buffer = Cast<JSArrayBuffer>(typed_array->buffer());
      // We cannot store byte_length or max_byte_length larger than uint32
      // range in the snapshot.
      size_t byte_length_size = buffer->GetByteLength();
      CHECK_LE(byte_length_size, size_t{std::numeric_limits<uint32_t>::max()});
      uint32_t byte_length = static_cast<uint32_t>(byte_length_size);
      Maybe<uint32_t> max_byte_length = Nothing<uint32_t>();
      if (buffer->is_resizable_by_js()) {
        CHECK_LE(buffer->max_byte_length(),
                 std::numeric_limits<uint32_t>::max());
        max_byte_length =
            Just(static_cast<uint32_t>(buffer->max_byte_length()));
      }
      size_t byte_offset = typed_array->byte_offset();

      // We need to calculate the backing store from the data pointer
      // because the ArrayBuffer may already have been serialized.
      void* backing_store = reinterpret_cast<void*>(
          reinterpret_cast<Address>(typed_array->DataPtr()) - byte_offset);

      ref = SerializeBackingStore(backing_store, byte_length, max_byte_length,
                                  buffer->is_shared(), buffer->is_immutable());
    }
  }
  SerializeObject();
  sink_->PutUint30(ref, "BackingStoreRef");
}

void Serializer::ObjectSerializer::SerializeJSArrayBuffer() {
  uint32_t ref = kEmptyBackingStoreRefSentinel;
  {
    DisallowGarbageCollection no_gc;
    Tagged<JSArrayBuffer> buffer = Cast<JSArrayBuffer>(*object_);
    // We cannot store byte_length or max_byte_length larger than uint32 range
    // in the snapshot.
    size_t byte_length_size = buffer->GetByteLength();
    CHECK_LE(byte_length_size, std::numeric_limits<uint32_t>::max());
    uint32_t byte_length = static_cast<uint32_t>(byte_length_size);
    Maybe<uint32_t> max_byte_length = Nothing<uint32_t>();
    if (buffer->is_resizable_by_js()) {
      CHECK_LE(buffer->max_byte_length(), std::numeric_limits<uint32_t>::max());
      max_byte_length = Just(static_cast<uint32_t>(buffer->max_byte_length()));
    }

    // Only serialize non-empty backing stores.
    if (!buffer->IsEmpty()) {
      ref = SerializeBackingStore(buffer->backing_store(), byte_length,
                                  max_byte_length, buffer->is_shared(),
                                  buffer->is_immutable());
    }
  }
  SerializeObject();
  sink_->PutUint30(ref, "BackingStoreRef");
}

void Serializer::ObjectSerializer::SerializeNativeContext() {
  DisallowGarbageCollection no_gc;
  Tagged<Context> context = Cast<Context>(*object_);
  Tagged<Object> saved_next_context_link = context->next_context_link();
  context->set_next_context_link(ReadOnlyRoots(isolate()).undefined_value());
  SerializeObject();
  context->set_next_context_link(saved_next_context_link);
}

void Serializer::ObjectSerializer::SerializeExternalString() {
  // For external strings with known resources, their resource slots are
  // serialized via VisitCppHeapPointer. For the rest we serialize them to
  // look like ordinary sequential strings.
  auto string = Cast<ExternalString>(object_);
  Address resource = reinterpret_cast<Address>(string->resource(isolate()));
  CHECK(resource);
  ExternalReferenceEncoder::Value reference;
  if (serializer_->external_reference_encoder_.TryEncode(resource).To(
          &reference)) {
    DCHECK(reference.is_from_api());
    SerializeObject();
  } else {
    SerializeExternalStringAsSequentialString();
  }
}

void Serializer::ObjectSerializer::SerializeExternalStringAsSequentialString() {
  // Instead of serializing this as an external string, we serialize
  // an imaginary sequential string with the same content.
  DCHECK(IsExternalString(*object_));
  DirectHandle<ExternalString> string = Cast<ExternalString>(object_);
  uint32_t length = string->length();
  bool one_byte = IsExternalOneByteString(*object_);
  const uint8_t* content;
  if (one_byte) {
    const auto* ext_resource = Cast<ExternalOneByteString>(string)->resource();
    SBXCHECK_EQ(length, ext_resource->length());
    content = reinterpret_cast<const uint8_t*>(ext_resource->data());
  } else {
    const auto* ext_resource = Cast<ExternalTwoByteString>(string)->resource();
    SBXCHECK_EQ(length, ext_resource->length());
    content = reinterpret_cast<const uint8_t*>(ext_resource->data());
  }
  SerializeStringAsSequentialString(one_byte, length, content);
}

void Serializer::ObjectSerializer::SerializeSlicedStringAsSequentialString() {
  // Instead of serializing this as a sliced string, we serialize an imaginary
  // sequential string with the same content, so that it does not depend on its
  // parent.
  DCHECK(IsSlicedString(*object_));
  DisallowGarbageCollection no_gc;
  String::FlatContent flat = Cast<String>(*object_)->GetFlatContent(no_gc);
  DCHECK(flat.IsFlat());
  uint32_t length = flat.length();
  if (flat.IsOneByte()) {
    SerializeStringAsSequentialString(true, length,
                                      flat.ToOneByteVector().begin());
    return;
  }
  base::Vector<const base::uc16> chars = flat.ToUC16Vector();
  if (String::IsOneByte(chars.begin(), length)) {
    // The parent of the slice is two-byte, but its contents are one-byte, so
    // serialize a one-byte string (which is also what copying them would
    // create).
    base::UniqueArray<uint8_t> one_byte =
        base::UniqueArray<uint8_t>::NewForOverwrite(length);
    CopyChars(one_byte.begin(), chars.begin(), length);
    SerializeStringAsSequentialString(true, length, one_byte.begin());
    return;
  }
  SerializeStringAsSequentialString(
      false, length, reinterpret_cast<const uint8_t*>(chars.begin()));
}

void Serializer::ObjectSerializer::SerializeStringAsSequentialString(
    bool one_byte, uint32_t length, const uint8_t* content) {
  ReadOnlyRoots roots(isolate());
  DirectHandle<String> string = Cast<String>(object_);
  Tagged<Map> map;
  int content_size;
  int allocation_size;
  // Find the map and size for the imaginary sequential string.
  bool internalized = IsInternalizedString(*object_);
  if (one_byte) {
    map = internalized ? roots.internalized_one_byte_string_map()
                       : roots.seq_one_byte_string_map();
    allocation_size = SeqOneByteString::SizeFor(length);
    content_size = length * kCharSize;
  } else {
    map = internalized ? roots.internalized_two_byte_string_map()
                       : roots.seq_two_byte_string_map();
    allocation_size = SeqTwoByteString::SizeFor(length);
    content_size = length * kShortSize;
  }

  SnapshotSpace space = SnapshotSpace::kOld;
  SerializePrologue(space, allocation_size, map);

  // Output the rest of the imaginary string.
  int bytes_to_output = allocation_size - sizeof(HeapObject);
  DCHECK(IsAligned(bytes_to_output, kTaggedSize));
  int slots_to_output = bytes_to_output >> kTaggedSizeLog2;

  // Output raw data header. Do not bother with common raw length cases here.
  sink_->Put(kVariableRawData, "RawDataForString");
  sink_->PutUint30(slots_to_output, "length");

  // Serialize string header (except for map).
  static_assert(offsetof(SeqString, raw_hash_field_) == sizeof(HeapObject));
  static_assert(offsetof(SeqString, length_) ==
                offsetof(SeqString, raw_hash_field_) + sizeof(uint32_t));
  static_assert(sizeof(SeqString) ==
                sizeof(HeapObject) + sizeof(uint32_t) + sizeof(uint32_t));
  sink_->PutUint32(string->raw_hash_field(), "StringHash");
  sink_->PutUint32(length, "StringLength");

  // Serialize string content.
  sink_->PutRaw(content, content_size, "StringContent");

  // Since the allocation size is rounded up to object alignment, there
  // maybe left-over bytes that need to be padded.
  size_t padding_size = allocation_size - sizeof(SeqString) - content_size;
  DCHECK(0 <= padding_size && padding_size < kObjectAlignment);
  for (size_t i = 0; i < padding_size; i++) {
    sink_->Put(static_cast<uint8_t>(0), "StringPadding");
  }
}

void Serializer::ObjectSerializer::Serialize(SlotType slot_type) {
  RecursionScope recursion(serializer_);

  {
    DisallowGarbageCollection no_gc;
    Tagged<HeapObject> raw = *object_;
    // Defer objects as "pending" if they cannot be serialized now, or if we
    // exceed a certain recursion depth. Some objects cannot be deferred.
    bool should_defer =
        recursion.ExceedsMaximum() || serializer_->MustBeDeferred(raw);
    if (should_defer && CanBeDeferred(raw, slot_type)) {
      if (v8_flags.trace_serializer) {
        PrintF(" Deferring heap object: ");
        ShortPrint(*object_);
        PrintF("\n");
      }
      // Deferred objects are considered "pending".
      serializer_->RegisterObjectIsPending(raw);
      serializer_->PutPendingForwardReference(
          *serializer_->forward_refs_per_pending_object_.Find(raw));
      serializer_->QueueDeferredObject(raw);
      return;
    } else {
      if (v8_flags.trace_serializer && recursion.ExceedsMaximum()) {
        PrintF(" Exceeding max recursion depth by %d for: ",
               recursion.ExceedsMaximumBy());
        ShortPrint(*object_);
        PrintF("\n");
      }
    }

    if (v8_flags.trace_serializer) {
      PrintF(" Encoding heap object: ");
      ShortPrint(*object_);
      PrintF("\n");
    }
  }

  InstanceType instance_type = object_->map()->instance_type();
  if (InstanceTypeChecker::IsExternalString(instance_type)) {
    SerializeExternalString();
    return;
  }
  if (InstanceTypeChecker::IsSlicedString(instance_type) &&
      serializer_->SerializeSlicedStringsAsSequentialStrings()) {
    SerializeSlicedStringAsSequentialString();
    return;
  }
  if (InstanceTypeChecker::IsJSTypedArray(instance_type)) {
    SerializeJSTypedArray();
    return;
  }
  if (InstanceTypeChecker::IsJSArrayBuffer(instance_type)) {
    SerializeJSArrayBuffer();
    return;
  }
  if (InstanceTypeChecker::IsNativeContext(instance_type)) {
    SerializeNativeContext();
    return;
  }
  if (InstanceTypeChecker::IsScript(instance_type)) {
    SerializeScript();
    return;
  }

  DCHECK(!IsFreeSpaceOrFiller(*object_));

  SerializeObject();
}

namespace {
SnapshotSpace GetSnapshotSpace(Isolate* isolate, Tagged<HeapObject> object) {
  if (ReadOnlyHeap::Contains(object)) {
    return SnapshotSpace::kReadOnlyHeap;
  } else {
    AllocationSpace heap_space =
        MutablePage::FromHeapObject(isolate, object)->owner_identity();
    // Large code objects are not supported and cannot be expressed by
    // SnapshotSpace.
    DCHECK_NE(heap_space, CODE_LO_SPACE);
    switch (heap_space) {
      case OLD_SPACE:
      // Young generation objects are tenured, as objects that have survived
      // until snapshot building probably deserve to be considered 'old'.
      case NEW_SPACE:
      // Large objects (young and old) are encoded as simply 'old' snapshot
      // objects, as "normal" objects vs large objects is a heap implementation
      // detail and isn't relevant to the snapshot.
      case NEW_LO_SPACE:
      case LO_SPACE:
      // Shared objects are currently encoded as 'old' snapshot objects. This
      // basically duplicates shared heap objects for each isolate again.
      case SHARED_SPACE:
      case SHARED_LO_SPACE:
        return SnapshotSpace::kOld;
      case CODE_SPACE:
        return SnapshotSpace::kCode;
      case TRUSTED_SPACE:
      case TRUSTED_LO_SPACE:
        return SnapshotSpace::kTrusted;
      // Shared objects are currently encoded as 'trusteds' snapshot objects.
      // This basically duplicates shared trusted heap objects for each isolate
      // again.
      case SHARED_TRUSTED_SPACE:
      case SHARED_TRUSTED_LO_SPACE:
        return SnapshotSpace::kTrusted;
      case CODE_LO_SPACE:
      case RO_SPACE:
        UNREACHABLE();
    }
    UNREACHABLE();
  }
}
}  // namespace

void Serializer::ObjectSerializer::SerializeObject() {
  Tagged<Map> map = object_->map();
  int size = object_->SizeFromMap(map);

  SnapshotSpace space = GetSnapshotSpace(isolate(), *object_);
  SerializePrologue(space, size, map);

  // Serialize the rest of the object.
  CHECK_EQ(0, bytes_processed_so_far_);
  bytes_processed_so_far_ = kTaggedSize;

  SerializeContent(map, size);
}

void Serializer::ObjectSerializer::SerializeContent(Tagged<Map> map, int size) {
  Tagged<HeapObject> raw = *object_;
  // Iterate references first.
  VisitObjectBody(isolate(), map, raw, this);
  // Then output data payload, if any.
  OutputRawData(raw.address() + size);
}

void Serializer::ObjectSerializer::SerializeScript() {
  static_assert(std::is_same_v<Script::BodyDescriptor, StructBodyDescriptor>);
  static_assert(sizeof(Struct) == kTaggedSize);
  static_assert(sizeof(Tagged_t) == kTaggedSize);
  static_assert(offsetof(Script, line_ends_) <
                offsetof(Script, compiled_lazy_function_positions_));

  DisallowGarbageCollection no_gc;
  Tagged<Script> script = Cast<Script>(*object_);
  Tagged<Map> map = script->map();
  int size = script->SizeFromMap(map);

  SnapshotSpace space = GetSnapshotSpace(isolate(), script);
  SerializePrologue(space, size, map);

  // Serialize the rest of the object, skipping cached line_ends (for non-Wasm
  // scripts) and compiled_lazy_function_positions without mutating the live
  // Script.
  CHECK_EQ(0, bytes_processed_so_far_);
  bytes_processed_so_far_ = kTaggedSize;

  Address object_start = script.address();
  ObjectSlot start(object_start + sizeof(Struct));
  ObjectSlot line_ends_slot(object_start + offsetof(Script, line_ends_));
  ObjectSlot compile_hints_slot(
      object_start + offsetof(Script, compiled_lazy_function_positions_));
  ObjectSlot end(object_start + size);

  if (script->CanHaveLineEnds()) {
    VisitPointers(script, start, line_ends_slot);
    OutputRawData(line_ends_slot.address());
    static constexpr Tagged_t kSmiZero =
        static_cast<Tagged_t>(Smi::zero().ptr());
    sink_->Put(FixedRawDataWithSize::Encode(1), "FixedRawData");
    sink_->PutRaw(reinterpret_cast<const uint8_t*>(&kSmiZero), kTaggedSize,
                  "ClearedLineEnds");
    bytes_processed_so_far_ += kTaggedSize;
    VisitPointers(script, line_ends_slot + 1, compile_hints_slot);
  } else {
    VisitPointers(script, start, compile_hints_slot);
  }

  OutputRawData(compile_hints_slot.address());
  serializer_->PutRoot(RootIndex::kUndefinedValue);
  bytes_processed_so_far_ += kTaggedSize;

  VisitPointers(script, compile_hints_slot + 1, end);
  OutputRawData(end.address());
  DCHECK_EQ(bytes_processed_so_far_, size);
}

void Serializer::ObjectSerializer::VisitPointers(Tagged<HeapObject> host,
                                                 ObjectSlot start,
                                                 ObjectSlot end) {
  VisitPointers(host, MaybeObjectSlot(start), MaybeObjectSlot(end));
}

void Serializer::ObjectSerializer::VisitPointers(Tagged<HeapObject> host,
                                                 MaybeObjectSlot start,
                                                 MaybeObjectSlot end) {
  HandleScope scope(isolate());
  PtrComprCageBase cage_base(isolate());
  DisallowGarbageCollection no_gc;

  MaybeObjectSlot current = start;
  while (current < end) {
    while (current < end && current.load(cage_base).IsSmi()) {
      ++current;
    }
    if (current < end) {
      OutputRawData(current.address());
    }
    // TODO(ishell): Revisit this change once we stick to 32-bit compressed
    // tagged values.
    while (current < end && current.load(cage_base).IsCleared()) {
      sink_->Put(kClearedWeakReference, "ClearedWeakReference");
      bytes_processed_so_far_ += kTaggedSize;
      ++current;
    }
    Tagged<HeapObject> current_contents;
    HeapObjectReferenceType reference_type;
    while (current < end && current.load(cage_base).GetHeapObject(
                                &current_contents, &reference_type)) {
      // Write a weak prefix if we need it. This has to be done before the
      // potential pending object serialization.
      if (reference_type == HeapObjectReferenceType::WEAK) {
        sink_->Put(kWeakPrefix, "WeakReference");
      }

      Handle<HeapObject> obj = handle(current_contents, isolate());
      if (serializer_->SerializePendingObject(*obj)) {
        bytes_processed_so_far_ += kTaggedSize;
        ++current;
        continue;
      }

      RootIndex root_index;
      // Compute repeat count and write repeat prefix if applicable.
      // Repeats are not subject to the write barrier so we can only use
      // immortal immovable root members. In practice we're most likely to only
      // repeat smaller root indices, so we limit the root index to 256 to keep
      // decoding simple.
      static_assert(UINT8_MAX <=
                    static_cast<int>(RootIndex::kLastImmortalImmovableRoot));
      MaybeObjectSlot repeat_end = current + 1;
      if (repeat_end < end &&
          serializer_->root_index_map()->Lookup(*obj, &root_index) &&
          static_cast<uint32_t>(root_index) <= UINT8_MAX &&
          current.load(cage_base) == repeat_end.load(cage_base) &&
          reference_type == HeapObjectReferenceType::STRONG) {
        DCHECK(!HeapLayout::InYoungGeneration(*obj));
        while (repeat_end < end &&
               repeat_end.load(cage_base) == current.load(cage_base)) {
          repeat_end++;
        }
        int repeat_count = static_cast<int>(repeat_end - current);
        current = repeat_end;
        bytes_processed_so_far_ += repeat_count * kTaggedSize;
        serializer_->PutRepeatRoot(repeat_count, root_index);
      } else {
        bytes_processed_so_far_ += kTaggedSize;
        ++current;
        serializer_->SerializeObject(obj, SlotType::kAnySlot);
      }
    }
  }
}

void Serializer::ObjectSerializer::VisitInstructionStreamPointer(
    Tagged<Code> host, InstructionStreamSlot slot) {
  // Copies of the interpreter entry trampoline created for profiling have an
  // on-heap InstructionStream, which is not serialized.
  CHECK_WITH_MSG(!host->has_instruction_stream(),
                 "Snapshots cannot contain copies of the interpreter entry "
                 "trampoline (see --interpreted-frames-native-stack).");
}

// All of these visitor functions are unreachable since we don't serialize
// InstructionStream objects anymore.
void Serializer::ObjectSerializer::VisitEmbeddedPointer(
    Tagged<InstructionStream> host, RelocInfo* rinfo) {
  UNREACHABLE();
}

void Serializer::ObjectSerializer::VisitExternalReference(
    Tagged<InstructionStream> host, RelocInfo* rinfo) {
  UNREACHABLE();
}

void Serializer::ObjectSerializer::VisitInternalReference(
    Tagged<InstructionStream> host, RelocInfo* rinfo) {
  UNREACHABLE();
}

void Serializer::ObjectSerializer::VisitOffHeapTarget(
    Tagged<InstructionStream> host, RelocInfo* rinfo) {
  UNREACHABLE();
}

void Serializer::ObjectSerializer::VisitCodeTarget(
    Tagged<InstructionStream> host, RelocInfo* rinfo) {
  UNREACHABLE();
}

void Serializer::ObjectSerializer::OutputExternalReference(
    Address target, int target_size, bool sandboxify, ExternalPointerTag tag) {
  DCHECK_LE(target_size, sizeof(target));  // Must fit in Address.
  DCHECK_IMPLIES(sandboxify, COMPRESS_POINTERS_BOOL);
  DCHECK_IMPLIES(sandboxify,
                 tag != kExternalPointerNullTag || target == kNullAddress);
  ExternalReferenceEncoder::Value encoded_reference;
  bool encoded_successfully;

  if (serializer_->allow_unknown_external_references_for_testing()) {
    encoded_successfully =
        serializer_->TryEncodeExternalReference(target).To(&encoded_reference);
  } else {
    encoded_reference = serializer_->EncodeExternalReference(target);
    encoded_successfully = true;
  }

  if (!encoded_successfully) {
    // In this case the serialized snapshot will not be used in a different
    // Isolate and thus the target address will not change between
    // serialization and deserialization. We can serialize seen external
    // references verbatim.
    CHECK(serializer_->allow_unknown_external_references_for_testing());
    CHECK(IsAligned(target_size, kTaggedSize));
    CHECK_LE(target_size, kFixedRawDataCount * kTaggedSize);
    if (sandboxify) {
      CHECK_EQ(target_size, kSystemPointerSize);
      sink_->Put(kSandboxedRawExternalReference, "SandboxedRawReference");
      sink_->PutRaw(reinterpret_cast<uint8_t*>(&target), target_size,
                    "raw pointer");
    } else {
      // Encode as FixedRawData instead of RawExternalReference as the target
      // may be less than kSystemPointerSize large.
      int size_in_tagged = target_size >> kTaggedSizeLog2;
      sink_->Put(FixedRawDataWithSize::Encode(size_in_tagged), "FixedRawData");
      sink_->PutRaw(reinterpret_cast<uint8_t*>(&target), target_size,
                    "raw pointer");
    }
  } else if (sandboxify && serializer_->SerializeTrustedExternalReference(
                               encoded_reference, tag)) {
    return;
  } else if (encoded_reference.is_from_api()) {
    if (sandboxify) {
      sink_->Put(kSandboxedApiReference, "SandboxedApiRef");
    } else {
      sink_->Put(kApiReference, "ApiRef");
    }
    sink_->PutUint30(encoded_reference.index(), "reference index");
  } else {
    if (sandboxify) {
      sink_->Put(kSandboxedExternalReference, "SandboxedExternalRef");
    } else {
      sink_->Put(kExternalReference, "ExternalRef");
    }
    sink_->PutUint30(encoded_reference.index(), "reference index");
  }
  if (sandboxify) {
    sink_->PutUint30(tag, "external pointer tag");
  }
}

void Serializer::ObjectSerializer::VisitCppHeapPointer(
    Tagged<HeapObject> host, CppHeapPointerSlot slot) {
  // If necessary, output any raw data preceding this slot.
  OutputRawData(slot.address());

  PtrComprCageBase cage_base(isolate());

  if (IsExternalString(*object_)) {
    // API-registered resource (other external strings are serialized as
    // sequential strings, see SerializeExternalString()); emit its index.
    Address resource = reinterpret_cast<Address>(
        Cast<ExternalString>(*object_)->resource(isolate()));
    CHECK(resource);
    ExternalReferenceEncoder::Value reference =
        serializer_->EncodeExternalReference(resource);
    DCHECK(reference.is_from_api());
    // Untrusted sections refer to it through the trusted section instead, like
    // for external pointers.
    if (!serializer_->SerializeTrustedExternalStringResource(reference)) {
      sink_->Put(kExternalStringResource, "ExternalStringResource");
      sink_->PutUint30(reference.index(), "external string resource index");
    }
    bytes_processed_so_far_ += kCppHeapPointerSlotSize;
    return;
  }

  // Currently there's only very limited support for CppHeapPointerSlot
  // serialization.
  //
  // We serialize the slot as initialized-but-unused slot.  The actual API
  // wrapper serialization is implemented in
  // `ContextSerializer::SerializeApiWrapperFields()`.
  DCHECK(JSObject::MayHaveEmbedderFields(object_->map()) ||
         IsNativeContext(*object_) || IsCppGCManagedBase(*object_));
  static_assert(kCppHeapPointerSlotSize % kTaggedSize == 0);
  sink_->Put(
      FixedRawDataWithSize::Encode(kCppHeapPointerSlotSize >> kTaggedSizeLog2),
      "FixedRawData");
  sink_->PutRaw(reinterpret_cast<const uint8_t*>(&kNullCppHeapPointer),
                kCppHeapPointerSlotSize, "empty cpp heap pointer handle");
  bytes_processed_so_far_ += kCppHeapPointerSlotSize;
}

void Serializer::ObjectSerializer::VisitExternalPointer(
    Tagged<HeapObject> host, ExternalPointerSlot slot) {
  InstanceType instance_type = object_->map()->instance_type();
  if (InstanceTypeChecker::IsForeign(instance_type) ||
      InstanceTypeChecker::IsJSExternalObject(instance_type) ||
      InstanceTypeChecker::IsAccessorInfo(instance_type) ||
      InstanceTypeChecker::IsInterceptorInfo(instance_type) ||
      InstanceTypeChecker::IsFunctionTemplateInfo(instance_type) ||
      InstanceTypeChecker::IsJSArrayBuffer(instance_type) ||
      InstanceTypeChecker::IsExternalString(instance_type)) {
    // If necessary, output any raw data preceding this slot.
    OutputRawData(slot.address());
#ifdef V8_COMPRESS_POINTERS
    ExternalPointerHandle handle = slot.Relaxed_LoadHandle();
    const ExternalPointerTable& table =
        IsolateForSandbox(isolate()).GetExternalPointerTableFor(
            slot.tag_range());
    Address value = table.Get(handle, slot.tag_range());
    // We need to load the actual tag from the table here since the slot may
    // use a generic tag (e.g. kAnyExternalPointerTag) if the concrete tag is
    // unknown by the visitor (for example the case for Foreigns).
    ExternalPointerTag tag = table.GetTag(handle);
#else
    Address value = slot.load(isolate());
    ExternalPointerTag tag = kExternalPointerNullTag;
#endif  // V8_COMPRESS_POINTERS
    if (slot.tag_range() == kExternalStringResourceDataTag ||
        slot.tag_range() == kArrayBufferExtensionTag) {
      // resource_data_ is initialized in PostProcessExternalString, and
      // extension_ in PostProcessNewJSReceiver. Serializing them as null also
      // keeps the snapshot deterministic, as both hold values that are only
      // meaningful within the serializing isolate. They are written as raw
      // data, so that they need no external reference.
      static_assert(kExternalPointerSlotSize % kTaggedSize == 0);
      sink_->Put(FixedRawDataWithSize::Encode(kExternalPointerSlotSize >>
                                              kTaggedSizeLog2),
                 "FixedRawData");
      sink_->PutRaw(reinterpret_cast<const uint8_t*>(&kNullExternalPointer),
                    kExternalPointerSlotSize, "null external pointer");
    } else {
      const bool sandboxify = COMPRESS_POINTERS_BOOL;
      OutputExternalReference(value, kSystemPointerSize, sandboxify, tag);
    }
    bytes_processed_so_far_ += kExternalPointerSlotSize;
  } else {
    // Serialization of external references in other objects is handled
    // elsewhere or not supported.
    // See ContextSerializer::SerializeObjectWithEmbedderFields().
    DCHECK(InstanceTypeChecker::IsJSObject(instance_type) &&
           Cast<JSObject>(host)->GetEmbedderFieldCount() > 0);
  }
}

void Serializer::ObjectSerializer::VisitTrustedPointer(
    Tagged<HeapObject> host, TrustedPointerSlot slot, TrustedPointerMode mode) {
#ifdef V8_ENABLE_SANDBOX
  // If the slot is empty (i.e. contains a null handle), then we can just skip
  // it since in that case the correct action is to encode the null handle as
  // raw data, which will automatically happen if the slot is skipped here.
  if (slot.IsEmpty()) return;

  // If necessary, output any raw data preceding this slot.
  OutputRawData(slot.address());

  // The slot must be properly initialized at this point, so will always contain
  // a reference to a HeapObject.
  Handle<HeapObject> slot_value(Cast<HeapObject>(slot.load(isolate())),
                                isolate());
  CHECK(IsHeapObject(*slot_value));
  bytes_processed_so_far_ += kTrustedPointerSize;

  // Currently we cannot see pending objects here, but we may need to support
  // them in the future. They should already be supported by the deserializer.
  CHECK(!serializer_->SerializePendingObject(*slot_value));
  // Split snapshots serialize exposed trusted objects in the trusted section
  // and reference them with kTrustedExportRef.
  if (serializer_->trusted_serializer() == nullptr) {
    sink_->Put(kTrustedPointerPrefix, "TrustedPointer");
  }
  serializer_->SerializeObject(slot_value, SlotType::kAnySlot);
#else
  UNREACHABLE();
#endif
}

void Serializer::ObjectSerializer::VisitTrustedPointerTableEntry(
    Tagged<HeapObject> host, TrustedPointerSlot slot) {
#ifdef V8_ENABLE_SANDBOX
  // These fields only exist on the ExposedTrustedObject class, and they are
  // located directly after the Map word.
  DCHECK_EQ(bytes_processed_so_far_,
            offsetof(ExposedTrustedObject, self_trusted_pointer_));

  // Nothing to do here. We already emitted the kInitializeSelfTrustedPointer
  // after processing the Map word in SerializePrologue.
  bytes_processed_so_far_ += kTrustedPointerSize;
#else
  UNREACHABLE();
#endif
}

void Serializer::ObjectSerializer::VisitProtectedPointer(
    Tagged<TrustedObject> host, ProtectedPointerSlot slot) {
  SBXCHECK(OutsideSandbox(host.address()));
  Tagged<Object> content = slot.load(isolate());

  // Empty slots (Smi::zero()) and Smi slots can be skipped here.
  if (IsSmi(content)) return;

  // If necessary, output any raw data preceding this slot.
  OutputRawData(slot.address());

  Handle<HeapObject> object(Cast<HeapObject>(content), isolate());
  bytes_processed_so_far_ += kTaggedSize;

  // Currently we cannot see pending objects here, but we may need to support
  // them in the future. They should already be supported by the deserializer.
  CHECK(!serializer_->SerializePendingObject(*object));
  sink_->Put(kProtectedPointerPrefix, "ProtectedPointer");
  serializer_->SerializeObject(object, SlotType::kAnySlot);
}

void Serializer::ObjectSerializer::VisitProtectedPointer(
    Tagged<TrustedObject> host, ProtectedMaybeObjectSlot slot) {
  SBXCHECK(OutsideSandbox(host.address()));
  Tagged<MaybeObject> maybe_content = slot.load();
  // Empty slots (Smi::zero()) and Smi slots can be skipped here.
  if (maybe_content.IsSmi()) return;

  // If necessary, output any raw data preceding this slot.
  OutputRawData(slot.address());

  if (maybe_content.IsCleared()) {
    sink_->Put(kClearedWeakReference, "ClearedWeakReference");
    bytes_processed_so_far_ += kTaggedSize;
    return;
  }

  Tagged<HeapObject> content;
  HeapObjectReferenceType reference_type;
  if (maybe_content.GetHeapObject(&content, &reference_type)) {
    if (reference_type == HeapObjectReferenceType::WEAK) {
      sink_->Put(kWeakPrefix, "WeakReference");
    }
    Handle<HeapObject> object = handle(content, isolate());
    // Currently we cannot see pending objects here, but we may need to support
    // them in the future. They should already be supported by the deserializer.
    CHECK(!serializer_->SerializePendingObject(*object));
    sink_->Put(kProtectedPointerPrefix, "ProtectedPointer");
    serializer_->SerializeObject(object, SlotType::kAnySlot);
  }
}

void Serializer::ObjectSerializer::VisitJSDispatchTableEntry(
    Tagged<HeapObject> host, JSDispatchHandle handle) {
  JSDispatchTable& jdt = isolate()->js_dispatch_table();
  // If the slot is empty, we will skip it here and then just serialize the
  // null handle as raw data.
  if (handle == kNullJSDispatchHandle) return;

  // TODO(saelo): we might want to call OutputRawData here, but for that we
  // first need to pass the slot address to this method (e.g. as part of a
  // JSDispatchHandleSlot struct).
#if !defined(V8_COMPRESS_POINTERS) && defined(V8_TARGET_ARCH_64_BIT)
  static_assert(kJSDispatchHandleSize + JSFunction::kPaddingOffsetEnd + 1 -
                    JSFunction::kPaddingOffset ==
                kSystemPointerSize);
#endif  // COMPRESS_POINTERS
  bytes_processed_so_far_ += RoundUp(kJSDispatchHandleSize, kTaggedSize);

  if (serializer_->SerializeTrustedJSDispatchEntry(handle)) return;

  auto it = serializer_->dispatch_handle_map_.find(handle);
  if (it == serializer_->dispatch_handle_map_.end()) {
    auto id = static_cast<uint32_t>(serializer_->dispatch_handle_map_.size());
    serializer_->dispatch_handle_map_[handle] = id;
    sink_->Put(kAllocateJSDispatchEntry, "AllocateJSDispatchEntry");
    sink_->PutUint30(jdt.GetParameterCount(handle), "ParameterCount");

    // Currently we cannot see pending objects here, but we may need to support
    // them in the future. They should already be supported by the deserializer.
    Handle<Code> code(jdt.GetCode(handle), isolate());
    SBXCHECK(code->is_builtin());
    CHECK(!serializer_->SerializePendingObject(*code));
    serializer_->SerializeObject(code, SlotType::kAnySlot);
  } else {
    sink_->Put(kJSDispatchEntry, "JSDispatchEntry");
    sink_->PutUint30(it->second, "EntryID");
  }
}
namespace {

// Similar to OutputRawData, but substitutes the given field with the given
// value instead of reading it from the object.
void OutputRawWithCustomField(SnapshotByteSink* sink, Address object_start,
                              int written_so_far, int bytes_to_write,
                              int field_offset, int field_size,
                              const uint8_t* field_value) {
  int offset = field_offset - written_so_far;
  if (0 <= offset && offset < bytes_to_write) {
    SBXCHECK_GE(bytes_to_write, offset + field_size);
    sink->PutRaw(reinterpret_cast<uint8_t*>(object_start + written_so_far),
                 offset, "Bytes");
    sink->PutRaw(field_value, field_size, "Bytes");
    written_so_far += offset + field_size;
    bytes_to_write -= offset + field_size;
    sink->PutRaw(reinterpret_cast<uint8_t*>(object_start + written_so_far),
                 bytes_to_write, "Bytes");
  } else {
    sink->PutRaw(reinterpret_cast<uint8_t*>(object_start + written_so_far),
                 bytes_to_write, "Bytes");
  }
}
}  // anonymous namespace

void Serializer::ObjectSerializer::OutputRawData(Address up_to) {
  Address object_start = object_->address();
  int base = bytes_processed_so_far_;
  int up_to_offset = static_cast<int>(up_to - object_start);
  int to_skip = up_to_offset - bytes_processed_so_far_;
  int bytes_to_output = to_skip;
  SBXCHECK(IsAligned(bytes_to_output, kTaggedSize));
  int tagged_to_output = bytes_to_output / kTaggedSize;
  bytes_processed_so_far_ += to_skip;
  SBXCHECK_GE(to_skip, 0);
  if (bytes_to_output != 0) {
    DCHECK(to_skip == bytes_to_output);
    if (tagged_to_output <= kFixedRawDataCount) {
      sink_->Put(FixedRawDataWithSize::Encode(tagged_to_output),
                 "FixedRawData");
    } else {
      sink_->Put(kVariableRawData, "VariableRawData");
      sink_->PutUint30(tagged_to_output, "length");
    }
#ifdef MEMORY_SANITIZER
    // Check that we do not serialize uninitialized memory.
    __msan_check_mem_is_initialized(
        reinterpret_cast<void*>(object_start + base), bytes_to_output);
#endif  // MEMORY_SANITIZER
    PtrComprCageBase cage_base(isolate_);
    if (IsSharedFunctionInfo(*object_)) {
      // The bytecode age field can be changed by GC concurrently.
      static_assert(SharedFunctionInfo::kAgeSize == kUInt16Size);
      uint16_t field_value = 0;
      OutputRawWithCustomField(sink_, object_start, base, bytes_to_output,
                               offsetof(SharedFunctionInfo, age_),
                               sizeof(field_value),
                               reinterpret_cast<uint8_t*>(&field_value));
    } else if (IsCode(*object_)) {
      // The instruction_start field contains a raw value that will be
      // recomputed after deserialization, so write zeros to keep the snapshot
      // deterministic.
      static uint8_t field_value[kSystemPointerSize] = {0};
      OutputRawWithCustomField(sink_, object_start, base, bytes_to_output,
                               Code::kInstructionStartOffset,
                               sizeof(field_value), field_value);
    } else if (IsJSTypedArray(*object_)) {
      // The external_pointer field contains a raw value that will be
      // recomputed after deserialization, so write zeros to keep the snapshot
      // deterministic.
      static uint8_t field_value[kSystemPointerSize] = {0};
      OutputRawWithCustomField(sink_, object_start, base, bytes_to_output,
                               offsetof(JSTypedArray, external_pointer_),
                               sizeof(field_value), field_value);
    } else if (IsJSArrayBuffer(*object_)) {
      // The backing_store field contains a raw value that will be
      // recomputed after deserialization, so write zeros to keep the snapshot
      // deterministic.
      static uint8_t field_value[kSystemPointerSize] = {0};
      OutputRawWithCustomField(sink_, object_start, base, bytes_to_output,
                               offsetof(JSArrayBuffer, backing_store_),
                               sizeof(field_value), field_value);
    } else if (IsUncompiledDataWithoutPreparseDataWithJob(*object_)) {
      // The job field contains a raw pointer that is not valid after
      // deserialization, so write zeros instead.
      static uint8_t field_value[kSystemPointerSize] = {0};
      OutputRawWithCustomField(
          sink_, object_start, base, bytes_to_output,
          offsetof(UncompiledDataWithoutPreparseDataWithJob, job_),
          sizeof(field_value), field_value);
    } else if (IsUncompiledDataWithPreparseDataAndJob(*object_)) {
      static uint8_t field_value[kSystemPointerSize] = {0};
      OutputRawWithCustomField(
          sink_, object_start, base, bytes_to_output,
          offsetof(UncompiledDataWithPreparseDataAndJob, job_),
          sizeof(field_value), field_value);
    } else if (IsSeqString(*object_)) {
      // SeqStrings may contain padding. Serialize the padding bytes as 0s to
      // make the snapshot content deterministic.
      SeqString::DataAndPaddingSizes sizes =
          Cast<SeqString>(*object_)->GetDataAndPaddingSizes();
      SBXCHECK_EQ(bytes_to_output, sizes.data_size - base + sizes.padding_size);
      int data_bytes_to_output = sizes.data_size - base;
      SBXCHECK_GE(data_bytes_to_output, 0);
      SBXCHECK_GE(sizes.padding_size, 0);
      sink_->PutRaw(reinterpret_cast<uint8_t*>(object_start + base),
                    data_bytes_to_output, "SeqStringData");
      sink_->PutN(sizes.padding_size, 0, "SeqStringPadding");
    } else {
#ifdef V8_ENABLE_TEST_ONLY_SYNC_POINTS
      if (IsScopeInfo(*object_) &&
          Cast<ScopeInfo>(*object_)->HasInferredFunctionName()) {
        Tagged<ScopeInfo> scope_info = Cast<ScopeInfo>(*object_);
        Tagged<Object> inferred_name = scope_info->inferred_function_name();
        if (IsString(inferred_name) &&
            Cast<String>(inferred_name)->length() > 0 &&
            up_to_offset >= scope_info->InferredFunctionNameOffset()) {
          SYNCHRONIZATION_POINT_TEST_ONLY("SerializerOutputRawDataScopeInfo");
        }
      }
#endif
      sink_->PutRaw(reinterpret_cast<uint8_t*>(object_start + base),
                    bytes_to_output, "Bytes");
    }
  }
}

DirectHandle<FixedArray> ObjectCacheIndexMap::Values(Isolate* isolate) {
  if (size() == 0) {
    return isolate->factory()->empty_fixed_array();
  }
  DirectHandle<FixedArray> externals =
      isolate->factory()->NewFixedArray(size());
  DisallowGarbageCollection no_gc;
  Tagged<FixedArray> raw = *externals;
  IdentityMap<int, base::DefaultAllocationPolicy>::IteratableScope it_scope(
      &map_);
  for (auto it = it_scope.begin(); it != it_scope.end(); ++it) {
    raw->set(*it.entry(), it.key());
  }

  return externals;
}

bool Serializer::SerializeReadOnlyObjectReference(Tagged<HeapObject> obj,
                                                  SnapshotByteSink* sink) {
  if (!HeapLayout::InReadOnlySpace(obj)) return false;

  // For objects on the read-only heap, never serialize the object, but instead
  // create a back reference that encodes the page number as the chunk_index and
  // the aligned offset within the page.
  Address address = obj.address();
  BasePage* chunk = BasePage::FromAddress(isolate(), address);
  uint32_t chunk_index = 0;
  ReadOnlySpace* const read_only_space = isolate()->heap()->read_only_space();
  DCHECK(!read_only_space->writable());
  for (ReadOnlyPage* page : read_only_space->pages()) {
    if (chunk == page) break;
    ++chunk_index;
  }
  uint32_t chunk_offset = static_cast<uint32_t>(chunk->Offset(address));
  DCHECK(IsAligned(chunk_offset, kObjectAlignment));
  DCHECK_LT(chunk_offset, kRegularPageSize);
  uint32_t encoded = (chunk_index << kReadOnlyHeapRefOffsetBits) |
                     (chunk_offset >> kObjectAlignmentBits);
  sink->Put(kReadOnlyHeapRef, "ReadOnlyHeapRef");
  sink->PutUint30(encoded, "ReadOnlyHeapRef");
  return true;
}

}  // namespace internal
}  // namespace v8
