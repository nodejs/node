// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <Windows.h>

#include <cstring>
#include <type_traits>

#include "include/libplatform/libplatform.h"
#include "include/v8.h"
#include "src/api/api-inl.h"
#include "src/base/build_config.h"
#include "src/handles/maybe-handles-inl.h"
#include "src/heap/memory-chunk.h"
#include "src/objects/heap-number-inl.h"

namespace v8::internal::v8windbg_test {

template <typename Internal, typename Api>
struct HandleValues {
  explicit HandleValues(v8::Local<Api> value)
      : handle(value.IsEmpty() ? Handle<Internal>()
                               : Utils::OpenHandle(*value)),
        maybe_handle(handle),
        direct_handle(handle),
        maybe_direct_handle(direct_handle),
        local(value),
        maybe_local(value) {}

  void Snapshot() {
    expected = handle.is_null() ? kTaggedNullAddress : (*handle).ptr();
    if (!handle.is_null() && IsHeapObject(*handle)) {
      expected_instance_type =
          Cast<HeapObject>(*handle)->map()->instance_type();
    }
  }

  Handle<Internal> handle;
  MaybeHandle<Internal> maybe_handle;
  DirectHandle<Internal> direct_handle;
  MaybeDirectHandle<Internal> maybe_direct_handle;
  v8::Local<Api> local;
  v8::MaybeLocal<Api> maybe_local;
  Address expected = 0;
  uint16_t expected_instance_type = 0;
};

struct DebugPadding {
  Address debug_cookie = kTaggedNullAddress;
};

struct PaddedDirectHandle : DebugPadding, DirectHandle<Object> {
  explicit PaddedDirectHandle(Handle<Object> value)
      : DirectHandle<Object>(value) {}
};

struct HandleFixture {
  explicit HandleFixture(v8::Isolate* isolate)
      : object(v8::Array::New(isolate, 3)),
        string(v8::String::NewFromUtf8Literal(isolate, "native handle string")),
        zero(v8::Integer::New(isolate, 0)),
        positive(v8::Integer::New(isolate, 42)),
        negative(v8::Integer::New(isolate, -17)),
        empty(v8::Local<v8::Value>()),
        alias(object.handle),
        padded(positive.handle),
        heap_number(v8::Number::New(isolate, 1.25)) {}

  void Snapshot() {
    object.Snapshot();
    string.Snapshot();
    zero.Snapshot();
    positive.Snapshot();
    negative.Snapshot();
    empty.Snapshot();
  }

  HandleValues<JSArray, v8::Array> object;
  HandleValues<String, v8::String> string;
  HandleValues<Object, v8::Value> zero;
  HandleValues<Object, v8::Value> positive;
  HandleValues<Object, v8::Value> negative;
  HandleValues<Object, v8::Value> empty;
  Handle<Object> alias;
  PaddedDirectHandle padded;
  v8::Local<v8::Number> heap_number;
  struct UnsupportedLayout {
    Address unknown_storage = 0;
  } unsupported;
  struct NarrowStorage {
    std::conditional_t<sizeof(Address) == 8, uint32_t, uint16_t> location_ = 0;
  } narrow;
  // Raw layouts for injected debugger failures, not live GC roots.
  struct DirectStorage {
    Address obj_ = Smi::FromInt(42).ptr();
  } raw_direct;
  struct PointerStorage {
    Address ptr_ = Smi::FromInt(42).ptr();
  } raw_pointer;
  struct LocalStorage {
    DirectStorage local_;
    DirectStorage handle_;
  } raw_local;
  struct HandleStorage {
    DirectStorage handle_;
  } raw_handle;
  struct MultipleStorage {
    Address location_ = 0;
    Address obj_ = Smi::FromInt(42).ptr();
  } multiple_storage;
  Address scratch = 0;
  Address inaccessible = 0;
  Address partial = 0;
  Address partial_number = 0;
#ifndef V8_COMPRESS_POINTERS
  Address guessed_value = 0;
#endif
};

// Only the pointer is global. Direct handles must remain on the stack,
// including in builds that check StackAllocated's placement and lifetime.
extern "C" {
__declspec(dllexport) HandleFixture* v8windbg_fixture = nullptr;

V8_NOINLINE Address V8WindbgRegisterAnchor(Handle<Object> live,
                                           Address* volatile* slot);

V8_NOINLINE void V8WindbgHandleAnchor(HandleFixture* fixture) {
  CHECK_EQ(fixture->object.expected, (*fixture->object.handle).ptr());
  CHECK_EQ(fixture->string.expected, (*fixture->string.direct_handle).ptr());
  CHECK_EQ(fixture->zero.expected, (*fixture->zero.handle).ptr());
  CHECK_EQ(fixture->positive.expected, (*fixture->positive.handle).ptr());
  CHECK_EQ(fixture->negative.expected, (*fixture->negative.handle).ptr());
  CHECK(fixture->empty.handle.is_null());
}
}

void RunHandleFixture(v8::Isolate* isolate, bool optimized) {
  v8::Isolate::Scope isolate_scope(isolate);
  v8::HandleScope handle_scope(isolate);
  v8::Local<v8::Context> context = v8::Context::New(isolate);
  v8::Context::Scope context_scope(context);
  HandleFixture fixture(isolate);
  DisallowGarbageCollection no_gc;
  fixture.Snapshot();
  SYSTEM_INFO info;
  GetSystemInfo(&info);
  size_t reservation_size = 2 * info.dwPageSize;
#ifndef V8_COMPRESS_POINTERS
  reservation_size = 2 * kRegularPageSize;
#endif
  auto* memory = static_cast<uint8_t*>(
      VirtualAlloc(nullptr, reservation_size, MEM_RESERVE, PAGE_NOACCESS));
  CHECK_NOT_NULL(memory);
  CHECK_EQ(VirtualAlloc(memory, info.dwPageSize, MEM_COMMIT, PAGE_READWRITE),
           memory);
  uint8_t* guard = memory + info.dwPageSize;
  fixture.scratch = reinterpret_cast<Address>(memory);
  fixture.inaccessible = reinterpret_cast<Address>(guard);
  fixture.partial = fixture.inaccessible - sizeof(Address) / 2;
  // These are bytes for debugger-created views, never live V8 handles/roots.
  constexpr size_t kPartialNumberPrefixSize =
      offsetof(HeapNumber, value_) + sizeof(double) / 2;
  uint8_t* partial_number = guard - kPartialNumberPrefixSize;
  auto number = Utils::OpenDirectHandle(*fixture.heap_number);
  CHECK(IsHeapNumber(*number));
  CHECK_EQ(Cast<HeapNumber>(*number)->value(), 1.25);
  std::memcpy(partial_number,
              reinterpret_cast<void*>((*number).ptr() - kHeapObjectTag),
              kPartialNumberPrefixSize);
  // The copy is outside V8's compression cage. Relocate its map too, rather
  // than decoding the original compressed map pointer against a different base.
  uint8_t* copied_map = memory + 512;
  std::memcpy(copied_map,
              reinterpret_cast<void*>(Cast<HeapNumber>(*number)->map().ptr() -
                                      kHeapObjectTag),
              sizeof(Map));
  Address map_address = reinterpret_cast<Address>(copied_map) + kHeapObjectTag;
#ifdef V8_MAP_PACKING
  map_address = MapWord::Pack(map_address);
#endif
  Tagged_t map_word = static_cast<Tagged_t>(map_address);
  std::memcpy(partial_number + Internals::kHeapObjectMapOffset, &map_word,
              sizeof(map_word));
  fixture.partial_number =
      reinterpret_cast<Address>(partial_number) + kHeapObjectTag;
#ifndef V8_COMPRESS_POINTERS
  auto string = Cast<SeqOneByteString>(*fixture.string.handle);
  uint8_t* copied_string = memory + 1024;
  std::memcpy(copied_string,
              reinterpret_cast<void*>(string.ptr() - kHeapObjectTag),
              string->Size());
  // Preserve a known Map's page offset but put it in uncommitted memory, so
  // the helper returns a candidate rather than reading its instance type.
  Address missing_map =
      MemoryChunk::BaseAddress(reinterpret_cast<Address>(memory) +
                               kRegularPageSize) +
      MemoryChunk::AddressToOffset(string->map().ptr());
#ifdef V8_MAP_PACKING
  missing_map = MapWord::Pack(missing_map);
#endif
  std::memcpy(copied_string + Internals::kHeapObjectMapOffset, &missing_map,
              sizeof(missing_map));
  fixture.guessed_value =
      reinterpret_cast<Address>(copied_string) + kHeapObjectTag;
#endif
  v8windbg_fixture = &fixture;
  V8WindbgHandleAnchor(&fixture);
  if (optimized) {
    Address* volatile slot = fixture.negative.handle.location();
    CHECK_EQ(V8WindbgRegisterAnchor(fixture.positive.handle, &slot),
             fixture.positive.handle.address());
  }
  v8windbg_fixture = nullptr;
  CHECK(VirtualFree(memory, 0, MEM_RELEASE));
}

}  // namespace v8::internal::v8windbg_test

int main(int argc, char* argv[]) {
  CHECK(argc == 1 || (argc == 2 && std::strcmp(argv[1], "--optimized") == 0));
  CHECK(v8::V8::InitializeICUDefaultLocation(argv[0]));
  v8::V8::InitializeExternalStartupData(argv[0]);
  auto platform = v8::platform::NewDefaultPlatform();
  v8::V8::InitializePlatform(platform.get());
  CHECK(v8::V8::Initialize());
  auto allocator = std::unique_ptr<v8::ArrayBuffer::Allocator>(
      v8::ArrayBuffer::Allocator::NewDefaultAllocator());
  v8::Isolate::CreateParams params;
  params.array_buffer_allocator = allocator.get();
  v8::Isolate* isolate = v8::Isolate::New(params);
  v8::internal::v8windbg_test::RunHandleFixture(isolate, argc == 2);
  isolate->Dispose();
  v8::V8::Dispose();
  v8::V8::DisposePlatform();
  return 0;
}
