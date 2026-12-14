// Copyright 2018 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "tools/debug_helper/debug-helper.h"

#include <sstream>

#include "include/v8-external.h"
#include "include/v8-template.h"
#include "src/api/api-inl.h"
#include "src/debug/debug.h"
#include "src/execution/frames-inl.h"
#include "src/flags/flags.h"
#include "src/heap/paged-spaces.h"
#include "src/heap/read-only-spaces.h"
#include "test/unittests/api/api-test-utils.h"

namespace v8 {
namespace internal {

namespace {

namespace d = v8::debug_helper;

uintptr_t memory_fail_start = 0;
uintptr_t memory_fail_end = 0;

class MemoryFailureRegion {
 public:
  MemoryFailureRegion(uintptr_t start, uintptr_t end) {
    memory_fail_start = start;
    memory_fail_end = end;
  }
  ~MemoryFailureRegion() {
    memory_fail_start = 0;
    memory_fail_end = 0;
  }
};

// Implement the memory-reading callback. This one just fetches memory from the
// current process, but a real implementation for a debugging extension would
// fetch memory from the debuggee process or crash dump.
d::MemoryAccessResult ReadMemory(uintptr_t address, void* destination,
                                 size_t byte_count) {
  if (address >= memory_fail_start && address <= memory_fail_end) {
    // Simulate failure to read debuggee memory.
    return d::MemoryAccessResult::kAddressValidButInaccessible;
  }
  memcpy(destination, reinterpret_cast<void*>(address), byte_count);
  return d::MemoryAccessResult::kOk;
}

void CheckPropBase(const d::PropertyBase& property, const char* expected_type,
                   const char* expected_name) {
  CHECK(property.type == std::string("v8::internal::TaggedValue") ||
        property.type == std::string(expected_type));
  CHECK(property.name == std::string(expected_name));
}

void CheckProp(const d::ObjectProperty& property, const char* expected_type,
               const char* expected_name,
               d::PropertyKind expected_kind = d::PropertyKind::kSingle,
               size_t expected_num_values = 1) {
  CheckPropBase(property, expected_type, expected_name);
  CHECK_EQ(property.num_values, expected_num_values);
  CHECK(property.kind == expected_kind);
}

template <typename TValue>
void CheckProp(const d::ObjectProperty& property, const char* expected_type,
               const char* expected_name, TValue expected_value) {
  CheckProp(property, expected_type, expected_name);
  CHECK(*reinterpret_cast<TValue*>(property.address) == expected_value);
}

bool StartsWith(const std::string& full_string, const std::string& prefix) {
  return full_string.substr(0, prefix.size()) == prefix;
}

bool Contains(const std::string& full_string, const std::string& substr) {
  return full_string.find(substr) != std::string::npos;
}

void CheckStructProp(const d::StructProperty& property,
                     const char* expected_type, const char* expected_name,
                     size_t expected_offset, uint8_t expected_num_bits = 0,
                     uint8_t expected_shift_bits = 0) {
  CheckPropBase(property, expected_type, expected_name);
  CHECK_EQ(property.offset, expected_offset);
  CHECK_EQ(property.num_bits, expected_num_bits);
  CHECK_EQ(property.shift_bits, expected_shift_bits);
}

const d::StructProperty& FindStructField(const d::ObjectProperty& property,
                                         const char* name) {
  for (size_t i = 0; i < property.num_struct_fields; i++) {
    if (property.struct_fields[i]->name == std::string(name)) {
      return *property.struct_fields[i];
    }
  }
  UNREACHABLE();
}

const d::ObjectProperty& FindProp(const d::ObjectPropertiesResult& props,
                                  std::string name) {
  for (size_t i = 0; i < props.num_properties; ++i) {
    if (name == props.properties[i]->name) {
      return *props.properties[i];
    }
  }
  CHECK_WITH_MSG(false, ("property '" + name + "' not found").c_str());
  UNREACHABLE();
}

template <typename TValue>
TValue ReadProp(const d::ObjectPropertiesResult& props, std::string name) {
  const d::ObjectProperty& prop = FindProp(props, name);
  return *reinterpret_cast<TValue*>(prop.address);
}

// A simple implementation of ExternalStringResource that lets us control the
// result of IsCacheable().
class StringResource : public v8::String::ExternalStringResource {
 public:
  explicit StringResource(bool cacheable) : cacheable_(cacheable) {}
  const uint16_t* data() const override {
    return reinterpret_cast<const uint16_t*>(u"abcde");
  }
  size_t length() const override { return 5; }
  bool IsCacheable() const override { return cacheable_; }

 private:
  bool cacheable_;
};

}  // namespace

class TestDebugHelper {
 public:
  static Address MetadataTableAddress() {
#ifdef V8_ENABLE_SANDBOX
    return reinterpret_cast<Address>(MemoryChunk::MetadataTableAddress());
#else
    return 0;
#endif
  }
};

using DebugHelperTest = ::v8::TestWithIsolate;

TEST(DebugHelperHandleTest, GetHandleValue) {
  static Address slot_value = 0;
  static size_t read_count = 0;
  static d::MemoryAccessResult read_status = d::MemoryAccessResult::kOk;
  auto read_slot = [](uintptr_t address, void* destination, size_t byte_count) {
    CHECK_EQ(address, reinterpret_cast<uintptr_t>(&slot_value));
    CHECK_EQ(byte_count, sizeof(Address));
    ++read_count;
    // Even a failing reader can have written partial or unusable bytes.
    memcpy(destination, &slot_value, byte_count);
    return read_status;
  };
  uintptr_t slot_address = reinterpret_cast<uintptr_t>(&slot_value);
  const Address values[] = {
      0,  // Smi zero is a value in both storage kinds.
      Smi::FromInt(42).ptr(),
      Smi::FromInt(-17).ptr(),
      static_cast<Address>(UINT64_C(0x1234567887654321)),
      static_cast<Address>(UINT64_C(0x1234567887654321)) | kWeakHeapObjectMask,
      kClearedWeakHeapObjectLower32,
      static_cast<Address>(UINT64_C(0x1234567800000000)),
  };
  read_status = d::MemoryAccessResult::kOk;
  for (auto kind :
       {d::HandleStorageKind::kDirect, d::HandleStorageKind::kIndirect}) {
    for (uintptr_t storage_address : {uintptr_t{0}, uintptr_t{0x2000}}) {
      for (Address value : values) {
        read_count = 0;
        slot_value = value;
        auto result = d::GetHandleValue(
            kind,
            kind == d::HandleStorageKind::kIndirect ? slot_address : value,
            read_slot, storage_address);
        CHECK_EQ(result.memory_access_result, d::MemoryAccessResult::kOk);
        CHECK(!result.is_empty);
        CHECK_EQ(result.value, value);
        CHECK_EQ(result.value_address, kind == d::HandleStorageKind::kIndirect
                                           ? slot_address
                                           : storage_address);
        CHECK_EQ(read_count, kind == d::HandleStorageKind::kIndirect ? 1 : 0);
      }
    }
    // Direct tagged-null (1) and a null indirect slot pointer are empty.
    read_count = 0;
    auto empty = d::GetHandleValue(
        kind, kind == d::HandleStorageKind::kIndirect ? 0 : kTaggedNullAddress,
        nullptr, 0x2000);
    CHECK_EQ(empty.memory_access_result, d::MemoryAccessResult::kOk);
    CHECK(empty.is_empty);
    CHECK_EQ(empty.value, 0);
    CHECK_EQ(empty.value_address, 0);
    CHECK_EQ(read_count, 0);
  }
  // A non-null indirect slot containing direct tagged-null (1) is not empty.
  read_count = 0;
  slot_value = kTaggedNullAddress;
  auto sentinel_slot = d::GetHandleValue(d::HandleStorageKind::kIndirect,
                                         slot_address, read_slot);
  CHECK_EQ(sentinel_slot.memory_access_result, d::MemoryAccessResult::kOk);
  CHECK(!sentinel_slot.is_empty);
  CHECK_EQ(sentinel_slot.value, kTaggedNullAddress);
  CHECK_EQ(sentinel_slot.value_address, slot_address);
  CHECK_EQ(read_count, 1);

  auto register_value =
      d::GetHandleValue(d::HandleStorageKind::kDirect, 0, nullptr);
  CHECK_EQ(register_value.memory_access_result, d::MemoryAccessResult::kOk);
  CHECK(!register_value.is_empty);
  CHECK_EQ(register_value.value, 0);
  CHECK_EQ(register_value.value_address, 0);

  for (auto failure : {d::MemoryAccessResult::kAddressNotValid,
                       d::MemoryAccessResult::kAddressValidButInaccessible}) {
    read_count = 0;
    read_status = failure;
    slot_value = values[3];
    auto result = d::GetHandleValue(d::HandleStorageKind::kIndirect,
                                    slot_address, read_slot, 0x2000);
    CHECK_EQ(result.memory_access_result, failure);
    CHECK(!result.is_empty);
    CHECK_EQ(result.value, 0);
    CHECK_EQ(result.value_address, 0);
    CHECK_EQ(read_count, 1);
  }
}

TEST_F(DebugHelperTest, GetObjectProperties) {
  v8::Isolate* isolate = v8_isolate();
  i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);
  PtrComprCageAccessScope ptr_compr_cage_access_scope(i_isolate);
  v8::HandleScope scope(isolate);
  LocalContext context;
  // Claim we don't know anything about the heap layout.
  d::HeapAddresses heap_addresses{0, 0, 0, 0, 0, 0, 0};

  v8::Local<v8::Value> v = CompileRun("42");
  DirectHandle<Object> o = v8::Utils::OpenDirectHandle(*v);
  d::ObjectPropertiesResultPtr props =
      d::GetObjectProperties((*o).ptr(), &ReadMemory, heap_addresses);
  CHECK(props->type_check_result == d::TypeCheckResult::kSmi);
  CHECK(props->brief == std::string("42 (0x2a)"));
  CHECK(props->type == std::string("v8::internal::Smi"));
  CHECK_EQ(props->num_properties, 0);

  v = CompileRun("[\"a\", \"bc\"]");
  o = v8::Utils::OpenDirectHandle(*v);
  props = d::GetObjectProperties((*o).ptr(), &ReadMemory, heap_addresses);
  CHECK(props->type_check_result == d::TypeCheckResult::kUsedMap);
  CHECK(props->type == std::string("v8::internal::JSArray"));
  CHECK_EQ(props->num_properties, 4);
  CheckProp(*props->properties[0],
            "v8::internal::TaggedMember<v8::internal::Map>", "map");
  CheckProp(*props->properties[1],
            "v8::internal::TaggedMember<v8::internal::Object>",
            "properties_or_hash");
  CheckProp(*props->properties[2],
            "v8::internal::TaggedMember<v8::internal::FixedArrayBase>",
            "elements");
  CheckProp(*props->properties[3],
            "v8::internal::TaggedMember<v8::internal::Object>", "length",
            static_cast<i::Tagged_t>(IntToSmi(2)));

  // We need to supply some valid address for decompression before reading the
  // elements from the JSArray.
  heap_addresses.any_heap_pointer = (*o).ptr();

  i::Tagged_t properties_or_hash =
      *reinterpret_cast<i::Tagged_t*>(props->properties[1]->address);
  i::Tagged_t elements =
      *reinterpret_cast<i::Tagged_t*>(props->properties[2]->address);

  // The properties_or_hash_code field should be an empty fixed array. Since
  // that is at a known offset, we should be able to detect it even without
  // any ability to read memory.
  {
    MemoryFailureRegion failure(0, UINTPTR_MAX);
    props =
        d::GetObjectProperties(properties_or_hash, &ReadMemory, heap_addresses);
    CHECK(props->type_check_result ==
          d::TypeCheckResult::kObjectPointerValidButInaccessible);
    CHECK(props->type == std::string("v8::internal::HeapObject"));
    CHECK_EQ(props->num_properties, 1);
    CheckProp(*props->properties[0],
              "v8::internal::TaggedMember<v8::internal::Map>", "map");
    // "maybe" prefix indicates that GetObjectProperties recognized the offset
    // within the page as matching a known object, but didn't know whether the
    // object is on the right page. This response can only happen in builds
    // without pointer compression, because otherwise heap addresses would be at
    // deterministic locations within the heap reservation.
    CHECK(COMPRESS_POINTERS_BOOL
              ? StartsWith(props->brief, "EmptyFixedArray")
              : Contains(props->brief, "maybe EmptyFixedArray"));

    // Provide a heap first page so the API can be more sure.
    heap_addresses.read_only_space_first_page =
        i_isolate->heap()->read_only_space()->FirstPageAddress();
    props =
        d::GetObjectProperties(properties_or_hash, &ReadMemory, heap_addresses);
    CHECK(props->type_check_result ==
          d::TypeCheckResult::kObjectPointerValidButInaccessible);
    CHECK(props->type == std::string("v8::internal::HeapObject"));
    CHECK_EQ(props->num_properties, 1);
    CheckProp(*props->properties[0],
              "v8::internal::TaggedMember<v8::internal::Map>", "map");
    CHECK(StartsWith(props->brief, "EmptyFixedArray"));
  }

  props = d::GetObjectProperties(elements, &ReadMemory, heap_addresses);
  CHECK(props->type_check_result == d::TypeCheckResult::kUsedMap);
  CHECK(props->type == std::string("v8::internal::FixedArray"));
#if TAGGED_SIZE_8_BYTES
  CHECK_EQ(props->num_properties, 4);
#else
  CHECK_EQ(props->num_properties, 3);
#endif  // TAGGED_SIZE_8_BYTES

  auto map_property = props->properties[0];
  auto length_property = props->properties[1];
#if TAGGED_SIZE_8_BYTES
  auto padding_property = props->properties[2];
#endif  // TAGGED_SIZE_8_BYTES
#if TAGGED_SIZE_8_BYTES
  auto objects_property = props->properties[3];
#else
  auto objects_property = props->properties[2];
#endif  // TAGGED_SIZE_8_BYTES

  CheckProp(*map_property, "v8::internal::TaggedMember<v8::internal::Map>",
            "map");
  CheckProp(*length_property, "uint32_t", "length", 2u);
#if TAGGED_SIZE_8_BYTES
  CheckProp(*padding_property, "uint32_t", "optional_padding", 0u);
#endif  // TAGGED_SIZE_8_BYTES
  CheckProp(*objects_property,
            "v8::internal::TaggedMember<v8::internal::Object>", "objects",
            d::PropertyKind::kArrayOfKnownSize, 2);

  // Get the second string value from the FixedArray.
  i::Tagged_t second_string_address =
      reinterpret_cast<i::Tagged_t*>(objects_property->address)[1];
  props = d::GetObjectProperties(second_string_address, &ReadMemory,
                                 heap_addresses);
  CHECK(props->type_check_result == d::TypeCheckResult::kUsedMap);
  CHECK(props->type == std::string("v8::internal::SeqOneByteString"));
  CHECK_EQ(props->num_properties, 4);
  CheckProp(*props->properties[0],
            "v8::internal::TaggedMember<v8::internal::Map>", "map");
  CheckProp(*props->properties[1], "uint32_t", "raw_hash_field");
  CheckProp(*props->properties[2], "int32_t", "length", 2);
  CheckProp(*props->properties[3], "char", "chars",
            d::PropertyKind::kArrayOfKnownSize, 2);
  CHECK_EQ(
      strncmp("bc",
              reinterpret_cast<const char*>(props->properties[3]->address), 2),
      0);

  // Read the second string again, using a type hint instead of the map. All of
  // its properties should match what we read last time.
  d::ObjectPropertiesResultPtr props2;
  {
    d::HeapAddresses heap_addresses_without_ro_space = heap_addresses;
    heap_addresses_without_ro_space.read_only_space_first_page = 0;
    uintptr_t map_ptr = props->properties[0]->address;
    uintptr_t map_map_ptr = *reinterpret_cast<i::Tagged_t*>(map_ptr);
#if V8_MAP_PACKING
    map_map_ptr = reinterpret_cast<i::MapWord*>(&map_map_ptr)->ToMap().ptr();
#endif
    uintptr_t map_address =
        d::GetObjectProperties(map_map_ptr, &ReadMemory,
                               heap_addresses_without_ro_space)
            ->properties[0]
            ->address;
    MemoryFailureRegion failure(map_address, map_address + i::Map::kSize);
    props2 = d::GetObjectProperties(second_string_address, &ReadMemory,
                                    heap_addresses_without_ro_space,
                                    "v8::internal::String");
    if (COMPRESS_POINTERS_BOOL) {
      // The first page of each heap space can be automatically detected when
      // pointer compression is active, so we expect to use known maps instead
      // of the type hint.
      CHECK_EQ(props2->type_check_result, d::TypeCheckResult::kKnownMapPointer);
      CHECK(props2->type == std::string("v8::internal::SeqOneByteString"));
      CHECK_EQ(props2->num_properties, 4);
      CheckProp(*props2->properties[3], "char", "chars",
                d::PropertyKind::kArrayOfKnownSize, 2);
      CHECK_EQ(props2->num_guessed_types, 0);
    } else {
      CHECK_EQ(props2->type_check_result, d::TypeCheckResult::kUsedTypeHint);
      CHECK(props2->type == std::string("v8::internal::String"));
      CHECK_EQ(props2->num_properties, 3);

      // The type hint we provided was the abstract class String, but
      // GetObjectProperties should have recognized that the Map pointer looked
      // like the right value for a SeqOneByteString.
      CHECK_EQ(props2->num_guessed_types, 1);
      CHECK(std::string(props2->guessed_types[0]) ==
            std::string("v8::internal::SeqOneByteString"));
    }
    CheckProp(*props2->properties[0],
              "v8::internal::TaggedMember<v8::internal::Map>", "map",
              *reinterpret_cast<i::Tagged_t*>(props->properties[0]->address));
    CheckProp(*props2->properties[1], "uint32_t", "raw_hash_field",
              *reinterpret_cast<int32_t*>(props->properties[1]->address));
    CheckProp(*props2->properties[2], "int32_t", "length", 2);
  }

  // Try a weak reference.
  props2 = d::GetObjectProperties(second_string_address | kWeakHeapObjectMask,
                                  &ReadMemory, heap_addresses);
  std::string weak_ref_prefix = "weak ref to ";
  CHECK(weak_ref_prefix + props->brief == props2->brief);
  CHECK(props2->type_check_result == d::TypeCheckResult::kUsedMap);
  CHECK(props2->type == std::string("v8::internal::SeqOneByteString"));
  CHECK_EQ(props2->num_properties, 4);
  CheckProp(*props2->properties[0],
            "v8::internal::TaggedMember<v8::internal::Map>", "map",
            *reinterpret_cast<i::Tagged_t*>(props->properties[0]->address));
  CheckProp(*props2->properties[1], "uint32_t", "raw_hash_field",
            *reinterpret_cast<i::Tagged_t*>(props->properties[1]->address));
  CheckProp(*props2->properties[2], "int32_t", "length", 2);

  // Build a complicated string (multi-level cons with slices inside) to test
  // string printing.
  v = CompileRun(R"(
    const alphabet = "abcdefghijklmnopqrstuvwxyz";
    alphabet.substr(3,20) + alphabet.toUpperCase().substr(5,15) + "7")");
  o = v8::Utils::OpenDirectHandle(*v);
  props = d::GetObjectProperties((*o).ptr(), &ReadMemory, heap_addresses);
  CHECK(Contains(props->brief, "\"defghijklmnopqrstuvwFGHIJKLMNOPQRST7\""));

  // Cause a failure when reading the "second" pointer within the top-level
  // ConsString.
  {
    CheckProp(*props->properties[4],
              "v8::internal::TaggedMember<v8::internal::String>", "second");
    uintptr_t second_address = props->properties[4]->address;
    MemoryFailureRegion failure(second_address, second_address + 4);
    props = d::GetObjectProperties((*o).ptr(), &ReadMemory, heap_addresses);
    CHECK(Contains(props->brief, "\"defghijklmnopqrstuvwFGHIJKLMNOPQRST...\""));
  }

  // Build a very long string.
  v = CompileRun("'a'.repeat(1000)");
  o = v8::Utils::OpenDirectHandle(*v);
  props = d::GetObjectProperties((*o).ptr(), &ReadMemory, heap_addresses);
  CHECK(Contains(props->brief, "\"" + std::string(80, 'a') + "...\""));

  // GetObjectProperties can read cacheable external strings.
  heap_addresses.metadata_pointer_table =
      TestDebugHelper::MetadataTableAddress();
  StringResource* string_resource = new StringResource(true);
  auto cachable_external_string =
      v8::String::NewExternalTwoByte(isolate, string_resource);
  o = v8::Utils::OpenDirectHandle(*cachable_external_string.ToLocalChecked());
  props = d::GetObjectProperties((*o).ptr(), &ReadMemory, heap_addresses);
  CHECK(Contains(props->brief, "\"abcde\""));
  CheckProp(*props->properties[5], "char16_t", "raw_characters",
            d::PropertyKind::kArrayOfKnownSize, string_resource->length());
  CHECK_EQ(props->properties[5]->address,
           reinterpret_cast<uintptr_t>(string_resource->data()));

  // GetObjectProperties cannot read uncacheable external strings.
  auto external_string =
      v8::String::NewExternalTwoByte(isolate, new StringResource(false));
  o = v8::Utils::OpenDirectHandle(*external_string.ToLocalChecked());
  props = d::GetObjectProperties((*o).ptr(), &ReadMemory, heap_addresses);
  CHECK_EQ(std::string(props->brief).find("\""), std::string::npos);

  // Build a basic JS object and get its properties.
  v = CompileRun("({a: 1, b: 2})");
  o = v8::Utils::OpenDirectHandle(*v);
  props = d::GetObjectProperties((*o).ptr(), &ReadMemory, heap_addresses);

  // Objects constructed from literals get their properties placed inline, so
  // the GetObjectProperties response should include an array.
  const d::ObjectProperty& prop = FindProp(*props, "in-object properties");
  CheckProp(prop, "v8::internal::TaggedMember<v8::internal::Object>",
            "in-object properties", d::PropertyKind::kArrayOfKnownSize, 2);
  // The second item in that array is the SMI value 2 from the object literal.
  props2 =
      d::GetObjectProperties(reinterpret_cast<i::Tagged_t*>(prop.address)[1],
                             &ReadMemory, heap_addresses);
  CHECK(props2->brief == std::string("2 (0x2)"));

  // Verify the result for a heap object field which is itself a struct: the
  // "entries" field on a DescriptorArray.
  // Start by getting the object's map and the map's descriptor array.
  uintptr_t map_ptr = ReadProp<i::Tagged_t>(*props, "map");
#if V8_MAP_PACKING
  map_ptr = reinterpret_cast<i::MapWord*>(&map_ptr)->ToMap().ptr();
#endif
  props = d::GetObjectProperties(map_ptr, &ReadMemory, heap_addresses);
  props = d::GetObjectProperties(
      ReadProp<i::Tagged_t>(*props, "instance_descriptors"), &ReadMemory,
      heap_addresses);
  CHECK_EQ(props->num_properties,
           V8_ADD_DESCRIPTOR_ARRAY_LOOKUP_TABLE_BOOL ? 7 : 6);
  // It should have at least two descriptors (possibly plus slack).
  CheckProp(*props->properties[1], "uint16_t", "number_of_all_descriptors");
  uint16_t number_of_all_descriptors =
      *reinterpret_cast<uint16_t*>(props->properties[1]->address);
  CHECK_GE(number_of_all_descriptors, 2);
  // The "entries" property should describe the struct layout for each
  // element in the array.
  const int descriptor_idx = V8_ADD_DESCRIPTOR_ARRAY_LOOKUP_TABLE_BOOL ? 6 : 5;
  const d::ObjectProperty& descriptors = *props->properties[descriptor_idx];
  // No C++ type is reported directly because there may not be an actual C++
  // struct with this layout, hence the empty string in this check.
  CheckProp(descriptors, /*type=*/"", "entries",
            d::PropertyKind::kArrayOfKnownSize, number_of_all_descriptors);
  CHECK_EQ(descriptors.size, 3 * i::kTaggedSize);
  CHECK_EQ(descriptors.num_struct_fields, 3);
  CheckStructProp(
      *descriptors.struct_fields[0],
      "v8::internal::TaggedMember<v8::internal::PrimitiveHeapObject>", "key",
      0 * i::kTaggedSize);
  CheckStructProp(*descriptors.struct_fields[1],
                  "v8::internal::TaggedMember<v8::internal::Object>", "details",
                  1 * i::kTaggedSize);
  CheckStructProp(*descriptors.struct_fields[2],
                  "v8::internal::TaggedMember<v8::internal::Object>", "value",
                  2 * i::kTaggedSize);

  // Build a basic JS function and get its properties. This will allow us to
  // exercise bitfield functionality.
  v = CompileRun("(function () {})");
  o = v8::Utils::OpenDirectHandle(*v);
  props = d::GetObjectProperties((*o).ptr(), &ReadMemory, heap_addresses);
  props = d::GetObjectProperties(
      ReadProp<i::Tagged_t>(*props, "shared_function_info"), &ReadMemory,
      heap_addresses);
  const d::ObjectProperty& flags = FindProp(*props, "flags");
  CHECK_GE(flags.num_struct_fields, 3);
  CheckStructProp(*flags.struct_fields[0], "FunctionKind", "function_kind", 0,
                  5, 0);
  CheckStructProp(*flags.struct_fields[1], "bool", "is_native", 0, 1, 5);
  CheckStructProp(*flags.struct_fields[2], "bool", "is_strict", 0, 1, 6);

  // Get data about a different bitfield struct which is contained within a smi.
  v = CompileRun("Promise.resolve(42)");
  o = v8::Utils::OpenDirectHandle(*v);
  props = d::GetObjectProperties((*o).ptr(), &ReadMemory, heap_addresses);
  const d::ObjectProperty& promise_flags = FindProp(*props, "flags");
  CHECK_EQ(promise_flags.num_struct_fields, 5);
  CheckStructProp(*promise_flags.struct_fields[0], "Promise::PromiseState",
                  "status", 0, 2, i::kSmiTagSize + i::kSmiShiftSize + 0);
  CheckStructProp(*promise_flags.struct_fields[1], "bool",
                  "is_native_resolver_invoked", 0, 1,
                  i::kSmiTagSize + i::kSmiShiftSize + 2);
  CheckStructProp(*promise_flags.struct_fields[2], "bool", "has_handler", 0, 1,
                  i::kSmiTagSize + i::kSmiShiftSize + 3);
  CheckStructProp(*promise_flags.struct_fields[3], "bool", "is_silent", 0, 1,
                  i::kSmiTagSize + i::kSmiShiftSize + 4);
  CheckStructProp(*promise_flags.struct_fields[4], "uint32_t", "async_task_id",
                  0, 26, i::kSmiTagSize + i::kSmiShiftSize + 5);

  // Get data about trusted objects with protected fields.
  // TODO(ishell): add debug-helper support for trusted objects, currently
  // it uses the main cage's base to decompresses protected fields.
  if ((false)) {
    v = CompileRun("(function () {})");
    o = v8::Utils::OpenDirectHandle(*v);
    DirectHandle<i::JSFunction> function = Cast<i::JSFunction>(o);
    DirectHandle<i::SharedFunctionInfo> shared(function->shared(), i_isolate);
    DirectHandle<i::DebugInfo> debug_info =
        i_isolate->debug()->GetOrCreateDebugInfo(shared);
    props =
        d::GetObjectProperties(debug_info->ptr(), &ReadMemory, heap_addresses);
    const d::ObjectProperty& debug_flags = FindProp(*props, "flags");
    CHECK_GE(debug_flags.num_struct_fields, 5);
    CheckStructProp(*debug_flags.struct_fields[0], "bool", "has_break_info", 0,
                    1, i::kSmiTagSize + i::kSmiShiftSize);
    CheckStructProp(*debug_flags.struct_fields[4], "bool", "can_break_at_entry",
                    0, 1, i::kSmiTagSize + i::kSmiShiftSize + 4);
  }
}

TEST_F(DebugHelperTest, GetObjectPropertiesWithOnlyIsolate) {
  v8::Isolate* isolate = v8_isolate();
  i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);
  PtrComprCageAccessScope ptr_compr_cage_access_scope(i_isolate);
  v8::HandleScope scope(isolate);
  LocalContext context;
  Heap* heap = i_isolate->heap();

  // The debug helper uses the undefined value (which is supposed to be in
  // read-only space) and the empty script (which is in old space)
  // as reference objects to locate the first pages of the spaces.
  // If the heap setup moves these reference objects, update the debug
  // helper.
  Tagged<HeapObject> undefined_value =
      Cast<HeapObject>(*v8::Utils::OpenDirectHandle(*v8::Undefined(isolate)));
  // No public API hands out a startup object that lives in old space.
  Tagged<HeapObject> empty_script = heap->empty_script();
  CHECK(heap->read_only_space()->pages().front()->Contains(
      undefined_value.address()));
  CHECK(heap->old_space()->first_page()->Contains(empty_script.address()));

  // Check inspections of objects with only the isolate pointer work correctly.
  d::HeapAddresses heap_addresses{
      0, 0, 0, 0, 0, 0, reinterpret_cast<uintptr_t>(i_isolate)};
  Tagged<HeapObject> true_value =
      Cast<HeapObject>(*v8::Utils::OpenDirectHandle(*v8::True(isolate)));
  Tagged<HeapObject> null_value =
      Cast<HeapObject>(*v8::Utils::OpenDirectHandle(*v8::Null(isolate)));
  d::ObjectPropertiesResultPtr props =
      d::GetObjectProperties(true_value.ptr(), &ReadMemory, heap_addresses);
  CHECK(StartsWith(props->brief, "TrueValue"));
  props = d::GetObjectProperties(null_value.ptr(), &ReadMemory, heap_addresses);
  CHECK(StartsWith(props->brief, "NullValue"));
  props =
      d::GetObjectProperties(empty_script.ptr(), &ReadMemory, heap_addresses);
  CHECK(StartsWith(props->brief, "EmptyScript"));

  // A new string should live in neither read-only space nor old space, except
  // in single-generation builds.
  Tagged<String> string = *v8::Utils::OpenDirectHandle(
      *v8::String::NewFromUtf8Literal(isolate, "test string"));
  CHECK(!heap->InSpace(string, RO_SPACE));
  CHECK(v8_flags.single_generation || !heap->InSpace(string, OLD_SPACE));
  props = d::GetObjectProperties(string.ptr(), &ReadMemory, heap_addresses);
  std::stringstream expected;
  expected << "\"test string\" (0x" << std::hex << string.ptr()
           << " <v8::internal::SeqOneByteString>)";
  CHECK(expected.str() == props->brief);

  // Verify that read-only roots on later pages do not shadow page-0 roots at
  // the same within-page offset (e.g. later-page holes at 0x0fffd shadowing
  // TheHoleValue) or leak into page-0 lookups, and that contiguous compressed
  // read-only space builds resolve known objects and maps on later pages.
  ReadOnlySpace* ro_space = heap->read_only_space();
  ReadOnlyPage* first_ro_page = ro_space->pages().front();
  d::HeapAddresses ro_only{0, 0, first_ro_page->ChunkAddress(), 0, 0, 0, 0};
  ReadOnlyRoots ro_roots(i_isolate);
  Tagged<HeapObject> the_hole = ro_roots.the_hole_value();
  CHECK(first_ro_page->Contains(the_hole.address()));
  {
    MemoryFailureRegion failure(0, UINTPTR_MAX);
    props = d::GetObjectProperties(the_hole.ptr(), &ReadMemory, ro_only);
    CHECK(StartsWith(props->brief, "TheHoleValue"));

#if CONTIGUOUS_COMPRESSED_READ_ONLY_SPACE_BOOL
    // Bare compressed pointers without a cage base resolve known RO and mutable
    // objects with low confidence ("maybe"), while respecting the contiguous RO
    // reservation boundary.
    d::HeapAddresses unknown{0, 0, 0, 0, 0, 0, 0};
    props = d::GetObjectProperties(static_cast<i::Tagged_t>(true_value.ptr()),
                                   &ReadMemory, unknown);
    CHECK_EQ(props->type_check_result, d::TypeCheckResult::kUnableToDecompress);
    CHECK(StartsWith(props->brief, "maybe TrueValue"));

    props = d::GetObjectProperties(static_cast<i::Tagged_t>(empty_script.ptr()),
                                   &ReadMemory, unknown);
    CHECK_EQ(props->type_check_result, d::TypeCheckResult::kUnableToDecompress);
    CHECK(StartsWith(props->brief, "maybe EmptyScript"));

    // An RO-range compressed pointer at empty_script's within-page offset must
    // not match old_space's EmptyScript.
    props = d::GetObjectProperties(
        MemoryChunk::AddressToOffset(empty_script.ptr()), &ReadMemory, unknown);
    CHECK_EQ(props->type_check_result, d::TypeCheckResult::kUnableToDecompress);
    CHECK(!Contains(props->brief, "EmptyScript"));

    // An address past the contiguous RO reservation must not match RO roots in
    // either the known-page or unknown-page lookup path.
    Address past_ro_reservation =
        first_ro_page->ChunkAddress() + kContiguousReadOnlyReservationSize +
        (true_value.ptr() - first_ro_page->ChunkAddress());
    props = d::GetObjectProperties(past_ro_reservation, &ReadMemory, ro_only);
    CHECK(!Contains(props->brief, "TrueValue"));
    props = d::GetObjectProperties(
        static_cast<i::Tagged_t>(past_ro_reservation), &ReadMemory, unknown);
    CHECK(!Contains(props->brief, "TrueValue"));
#endif
  }

  if (ro_space->pages().size() > 1) {
    Tagged<HeapObject> later_root = ro_roots.noop_named_interceptor_info();
    Tagged<Map> external_map = ro_roots.external_map();
    CHECK(!first_ro_page->Contains(later_root.address()));
    CHECK(!first_ro_page->Contains(external_map.address()));
    Address synthetic_page0_obj =
        first_ro_page->ChunkAddress() +
        MemoryChunk::AddressToOffset(later_root.ptr());
    Address synthetic_page0_map =
        first_ro_page->ChunkAddress() +
        MemoryChunk::AddressToOffset(external_map.ptr());
    {
      MemoryFailureRegion failure(0, UINTPTR_MAX);
      props = d::GetObjectProperties(synthetic_page0_obj, &ReadMemory, ro_only);
      CHECK(!Contains(props->brief, "NoOpNamedInterceptorInfo"));
      props = d::GetObjectProperties(synthetic_page0_map, &ReadMemory, ro_only);
      CHECK(!Contains(props->brief, "ExternalMap"));
#if CONTIGUOUS_COMPRESSED_READ_ONLY_SPACE_BOOL
      // Contiguous compressed read-only space supports resolving objects on
      // any read-only page from read_only_space_first_page alone, or as bare
      // compressed pointers without a cage base.
      props = d::GetObjectProperties(later_root.ptr(), &ReadMemory, ro_only);
      CHECK(StartsWith(props->brief, "NoOpNamedInterceptorInfo"));

      Tagged<HeapObject> later_hole = ro_roots.basic_block_counters_marker();
      CHECK(!first_ro_page->Contains(later_hole.address()));
      props = d::GetObjectProperties(later_hole.ptr(), &ReadMemory, ro_only);
      CHECK(StartsWith(props->brief, "BasicBlockCountersMarker"));

      d::HeapAddresses unknown{0, 0, 0, 0, 0, 0, 0};
      props = d::GetObjectProperties(static_cast<i::Tagged_t>(later_root.ptr()),
                                     &ReadMemory, unknown);
      CHECK_EQ(props->type_check_result,
               d::TypeCheckResult::kUnableToDecompress);
      CHECK(StartsWith(props->brief, "maybe NoOpNamedInterceptorInfo"));
#endif
    }
#if CONTIGUOUS_COMPRESSED_READ_ONLY_SPACE_BOOL
    // Also verify isolate-only lookup resolves later-page read-only objects
    // (both uncompressed and compressed).
    props =
        d::GetObjectProperties(later_root.ptr(), &ReadMemory, heap_addresses);
    CHECK(StartsWith(props->brief, "NoOpNamedInterceptorInfo"));
    props = d::GetObjectProperties(static_cast<i::Tagged_t>(later_root.ptr()),
                                   &ReadMemory, heap_addresses);
    CHECK(StartsWith(props->brief, "NoOpNamedInterceptorInfo"));

    // Verify that known maps on later read-only pages resolve when the map
    // itself is inaccessible (exercising FindKnownMapInstanceTypes).
    int dummy = 0;
    v8::Local<v8::External> external =
        v8::External::New(isolate, &dummy, v8::kExternalPointerTypeTagDefault);
    DirectHandle<Object> external_obj = v8::Utils::OpenDirectHandle(*external);
    MemoryFailureRegion failure(external_map.address(),
                                external_map.address() + i::Map::kSize);
    props = d::GetObjectProperties((*external_obj).ptr(), &ReadMemory, ro_only);
    CHECK_EQ(props->type_check_result, d::TypeCheckResult::kKnownMapPointer);
    CHECK_EQ(props->type, std::string("v8::internal::JSExternalObject"));
#endif
  }
}

static void FrameIterationCheck(
    v8::Local<v8::Name> name, const v8::PropertyCallbackInfo<v8::Value>& info) {
  i::StackFrameIterator iter(reinterpret_cast<i::Isolate*>(info.GetIsolate()));
  for (int i = 0; !iter.done(); i++) {
    i::StackFrame* frame = iter.frame();
    CHECK(i != 0 || (frame->type() == i::StackFrame::EXIT));
    d::StackFrameResultPtr props = d::GetStackFrame(frame->fp(), &ReadMemory);
    if (frame->is_javascript()) {
      JavaScriptFrame* js_frame = JavaScriptFrame::cast(frame);
      CHECK_EQ(props->num_properties, 9);
      auto js_function = js_frame->function();
      // This one is Tagged, not TaggedMember, because it's from the stack.
      CheckProp(*props->properties[0],
                "v8::internal::Tagged<v8::internal::JSFunction>",
                "currently_executing_jsfunction", js_function.ptr());
      auto shared_function_info = js_function->shared();
      auto script = i::Cast<i::Script>(shared_function_info->script());
      CheckProp(*props->properties[1],
                "v8::internal::TaggedMember<v8::internal::Object>",
                "script_name", static_cast<i::Tagged_t>(script->name().ptr()));
      CheckProp(*props->properties[2],
                "v8::internal::TaggedMember<v8::internal::Object>",
                "script_source",
                static_cast<i::Tagged_t>(script->source().ptr()));

      auto scope_info = shared_function_info->scope_info();
      CheckProp(*props->properties[3],
                "v8::internal::TaggedMember<v8::internal::Object>",
                "function_name",
                static_cast<i::Tagged_t>(scope_info->FunctionName().ptr()));

      CheckProp(*props->properties[6], "", "function_character_offset");
      const d::ObjectProperty& function_character_offset =
          *props->properties[6];
      CHECK_EQ(function_character_offset.num_struct_fields, 2);
      CheckStructProp(*function_character_offset.struct_fields[0],
                      "v8::internal::TaggedMember<v8::internal::Object>",
                      "start", 0);
      CheckStructProp(*function_character_offset.struct_fields[1],
                      "v8::internal::TaggedMember<v8::internal::Object>", "end",
                      4);

      int context_local_count = scope_info->ContextLocalCount();
      const d::ObjectProperty& local_names = *props->properties[4];
      CheckProp(local_names, "v8::internal::TaggedMember<v8::internal::String>",
                "context_local_names", d::PropertyKind::kArrayOfKnownSize,
                context_local_count);
      for (int local = 0; local < context_local_count; local++) {
        CHECK_EQ(reinterpret_cast<i::Tagged_t*>(local_names.address)[local],
                 static_cast<i::Tagged_t>(
                     scope_info->ContextInlinedLocalName(local).ptr()));
      }
      const d::ObjectProperty& local_infos = *props->properties[5];
      CheckProp(local_infos, "v8::internal::TaggedMember<v8::internal::Object>",
                "context_local_infos", d::PropertyKind::kArrayOfKnownSize,
                context_local_count);
      CHECK_EQ(local_infos.address,
               local_names.address + context_local_count * i::kTaggedSize);

      // The shifts of these fields include the Smi tag.
      const int smi_shift = i::kSmiTagSize + i::kSmiShiftSize;
      CheckStructProp(FindStructField(local_infos, "is_parameter"), "bool",
                      "is_parameter", 0, i::ScopeInfo::IsParameterBit::kSize,
                      smi_shift + i::ScopeInfo::IsParameterBit::kShift);
      CheckStructProp(
          FindStructField(local_infos, "parameter_number_or_position"),
          "uint32_t", "parameter_number_or_position", 0,
          i::ScopeInfo::ParameterNumberOrPositionBits::kSize,
          smi_shift + i::ScopeInfo::ParameterNumberOrPositionBits::kShift);

      // These are Tagged too because they are stack slots.
      CheckProp(*props->properties[7],
                "v8::internal::Tagged<v8::internal::Object>", "receiver",
                js_frame->receiver().ptr());
      const d::ObjectProperty& arguments = *props->properties[8];
      uint32_t argc = js_frame->GetActualArgumentCount();
      CheckProp(arguments, "v8::internal::Tagged<v8::internal::Object>",
                "arguments", d::PropertyKind::kArrayOfKnownSize, argc);
      for (uint32_t arg = 0; arg < argc; arg++) {
        CHECK_EQ(reinterpret_cast<Address*>(arguments.address)[arg],
                 js_frame->GetParameter(arg).ptr());
      }
    } else {
      CHECK_EQ(props->num_properties, 0);
    }
    iter.Advance();
  }
}

TEST_F(DebugHelperTest, GetFrameStack) {
  LocalContext env;
  v8::Isolate* isolate = env.isolate();
  i::Isolate* i_isolate = reinterpret_cast<Isolate*>(isolate);
  PtrComprCageAccessScope ptr_compr_cage_access_scope(i_isolate);
  v8::HandleScope scope(isolate);
  v8::Local<v8::ObjectTemplate> obj = v8::ObjectTemplate::New(isolate);
  obj->SetNativeDataProperty(v8_str("xxx"), FrameIterationCheck);
  CHECK(env->Global()
            ->Set(env.local(), v8_str("obj"),
                  obj->NewInstance(env.local()).ToLocalChecked())
            .FromJust());
  // Cover matched, under-applied, and over-applied argument counts.
  v8::Script::Compile(env.local(), v8_str("function exact(a) {"
                                          "  return obj.xxx;"
                                          "}"
                                          "function underapplied(a, b, c) {"
                                          "  return exact(40);"
                                          "}"
                                          "function overapplied(x) {"
                                          "  return underapplied(41);"
                                          "}"
                                          "overapplied(42, 43);"))
      .ToLocalChecked()
      ->Run(env.local())
      .ToLocalChecked();
}

TEST_F(DebugHelperTest, SmallOrderedHashSetGetObjectProperties) {
  LocalContext context;
  Isolate* isolate = context.i_isolate();
  Factory* factory = isolate->factory();
  PtrComprCageAccessScope ptr_compr_cage_access_scope(isolate);
  HandleScope scope(isolate);

  DirectHandle<SmallOrderedHashSet> set = factory->NewSmallOrderedHashSet();
  const size_t number_of_buckets = 2;
  CHECK_EQ(number_of_buckets, set->NumberOfBuckets());
  CHECK_EQ(0, set->NumberOfElements());

  // Verify with the definition of SmallOrderedHashSet in
  // src\objects\ordered-hash-table.tq.
  d::HeapAddresses heap_addresses{0, 0, 0, 0, 0, 0, 0};
  d::ObjectPropertiesResultPtr props =
      d::GetObjectProperties(set->ptr(), &ReadMemory, heap_addresses);
  CHECK_EQ(props->type_check_result, d::TypeCheckResult::kUsedMap);
  CHECK_EQ(props->type, std::string("v8::internal::SmallOrderedHashSet"));
  // The variable-length tail (data, hash and chain tables) is not visible to
  // Torque and thus not reported by the debug helper.
  CHECK_EQ(props->num_properties, 5);

  CheckProp(*props->properties[0],
            "v8::internal::TaggedMember<v8::internal::Map>", "map");
  CheckProp(*props->properties[1], "uint8_t", "number_of_elements");
  CheckProp(*props->properties[2], "uint8_t", "number_of_deleted_elements");
  CheckProp(*props->properties[3], "uint8_t", "number_of_buckets");
#if TAGGED_SIZE_8_BYTES
  CheckProp(*props->properties[4], "uint8_t", "padding",
            d::PropertyKind::kArrayOfKnownSize, 5);
#else
  CheckProp(*props->properties[4], "uint8_t", "padding",
            d::PropertyKind::kArrayOfKnownSize, 1);
#endif
}

TEST_F(DebugHelperTest, NativeContextGetObjectProperties) {
  LocalContext context;
  Isolate* isolate = context.i_isolate();
  PtrComprCageAccessScope ptr_compr_cage_access_scope(isolate);
  HandleScope scope(isolate);

  context.local()->SetAlignedPointerInEmbedderDataV2(
      1, reinterpret_cast<void*>(0x12345600), v8::kEmbedderDataTypeTagDefault);

  d::HeapAddresses heap_addresses{0, 0, 0, 0, 0, 0, 0};
  DirectHandle<NativeContext> native_context = isolate->native_context();
  d::ObjectPropertiesResultPtr props = d::GetObjectProperties(
      native_context->ptr(), &ReadMemory, heap_addresses);
  CHECK_EQ(props->type_check_result, d::TypeCheckResult::kUsedMap);
  CHECK_EQ(props->type, std::string("v8::internal::Context"));

  const d::ObjectProperty& elements = FindProp(*props, "elements");
  CheckProp(elements, "v8::internal::TaggedMember<v8::internal::Object>",
            "elements", d::PropertyKind::kArrayOfKnownSize,
            Context::FIRST_EMBEDDER_DATA_INDEX);
  CHECK_EQ(elements.address, native_context->ptr() - kHeapObjectTag +
                                 Context::OffsetOfElementAt(0));

  const d::ObjectProperty& native_context_elements =
      FindProp(*props, "native_context_elements");
  CheckProp(
      native_context_elements,
      "v8::internal::TaggedMember<v8::internal::Object>",
      "native_context_elements", d::PropertyKind::kArrayOfKnownSize,
      Context::NATIVE_CONTEXT_SLOTS - (Context::LAST_EMBEDDER_DATA_INDEX + 1));
  CHECK_EQ(
      native_context_elements.address,
      native_context->ptr() - kHeapObjectTag +
          Context::OffsetOfElementAt(Context::LAST_EMBEDDER_DATA_INDEX + 1));

  int elements_count = 0;
  for (size_t i = 0; i < props->num_properties; ++i) {
    if (std::string("elements") == props->properties[i]->name) {
      elements_count++;
    }
  }
  CHECK_EQ(elements_count, 1);

  // Non-native contexts should still report a single "elements" array and no
  // "native_context_elements" property.
  v8::Local<v8::Value> fn = CompileRun(
      "(function() { let x = 1; return function() { return x++; }; })()");
  DirectHandle<JSFunction> js_function =
      Cast<JSFunction>(v8::Utils::OpenDirectHandle(*fn));
  DirectHandle<Context> func_context(js_function->context(), isolate);
  CHECK(func_context->IsFunctionContext());

  d::ObjectPropertiesResultPtr func_props =
      d::GetObjectProperties(func_context->ptr(), &ReadMemory, heap_addresses);
  CHECK_EQ(func_props->type_check_result, d::TypeCheckResult::kUsedMap);
  CHECK_EQ(func_props->type, std::string("v8::internal::Context"));

  const d::ObjectProperty& func_elements = FindProp(*func_props, "elements");
  CheckProp(func_elements, "v8::internal::TaggedMember<v8::internal::Object>",
            "elements", d::PropertyKind::kArrayOfKnownSize,
            func_context->length());
  for (size_t i = 0; i < func_props->num_properties; ++i) {
    CHECK_NE(std::string("native_context_elements"),
             std::string(func_props->properties[i]->name));
  }
}

}  // namespace internal
}  // namespace v8
