// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <string>

#include "include/v8-context.h"
#include "include/v8-function.h"
#include "include/v8-isolate.h"
#include "include/v8-local-handle.h"
#include "include/v8-primitive.h"
#include "include/v8-script.h"
#include "src/api/api-inl.h"
#include "src/common/ptr-compr-inl.h"
#include "src/execution/isolate-inl.h"
#include "src/heap/factory.h"
#include "src/heap/heap-layout-inl.h"
#include "src/heap/memory-chunk-constants.h"
#include "src/heap/memory-chunk.h"
#include "src/objects/js-array-inl.h"
#include "src/objects/string.h"
#include "test/unittests/heap/heap-utils.h"
#include "test/unittests/test-utils.h"

#ifdef V8_ENABLE_SANDBOX

namespace v8 {
namespace internal {

namespace {

uint32_t ExpectedMainCageMetadataIndex(Address chunk_address) {
  Tagged_t offset = V8HeapCompressionScheme::CompressAny(chunk_address);
  return static_cast<uint32_t>(MemoryChunkConstants::kMainCageMetadataOffset +
                               (offset >> kPageSizeBits));
}

#if V8_LOGGING_LEVEL == 0
// Official release builds strip CHECK messages to save binary size.
constexpr const char* kExpectedIsolateCheckFailure = "";
#else
// Expect BasePageTableEntry::GetMetadata to fail before any dereference
// of isolate_b's BasePage*.
constexpr const char* kExpectedIsolateCheckFailure =
    "Check failed: entry_isolate == isolate";
#endif

}  // namespace

class MetadataIsolateCheckTest : public TestWithPlatform {
 protected:
  static uint32_t* MetadataIndexSlot(MemoryChunk* chunk) {
    return reinterpret_cast<uint32_t*>(chunk->address() +
                                       MemoryChunk::MetadataIndexOffset());
  }

  template <typename Callback>
  static void RunWithCorruptedForeignMetadataIndex(Callback callback) {
    ManualGCScope manual_gc_scope(nullptr);
    std::unique_ptr<v8::ArrayBuffer::Allocator> allocator(
        v8::ArrayBuffer::Allocator::NewDefaultAllocator());
    v8::Isolate::CreateParams create_params;
    create_params.array_buffer_allocator = allocator.get();

    // Create two isolates in the same IsolateGroup so they share the V8 Sandbox
    // and its metadata pointer table. Create `isolate_b` first so that under
    // `--shared-heap`, `isolate_a` is a client isolate (avoiding a
    // single-thread global safepoint deadlock if `isolate_a` triggers GC).
    v8::Isolate* isolate_b = v8::Isolate::New(create_params);
    v8::Isolate* isolate_a = v8::Isolate::New(create_params);

    uint32_t foreign_metadata_index = 0;
    {
      v8::Isolate::Scope isolate_scope(isolate_b);
      v8::HandleScope handle_scope(isolate_b);
      Isolate* i_isolate_b = reinterpret_cast<Isolate*>(isolate_b);
      DirectHandle<String> str_b =
          i_isolate_b->factory()->NewStringFromAsciiChecked(
              "foreign-isolate-string-0123456789", AllocationType::kOld);
      MemoryChunk* chunk_b = MemoryChunk::FromHeapObject(*str_b);
      foreign_metadata_index = *MetadataIndexSlot(chunk_b);
      CHECK_EQ(foreign_metadata_index,
               ExpectedMainCageMetadataIndex(chunk_b->address()));
    }

    {
      v8::Isolate::Scope isolate_scope(isolate_a);
      v8::HandleScope handle_scope(isolate_a);
      Isolate* i_isolate_a = reinterpret_cast<Isolate*>(isolate_a);
      DirectHandle<String> str_a =
          i_isolate_a->factory()->NewStringFromAsciiChecked(
              "local-isolate-string-0123456789", AllocationType::kOld);
      MemoryChunk* chunk_a = MemoryChunk::FromHeapObject(*str_a);
      uint32_t* local_metadata_index_slot = MetadataIndexSlot(chunk_a);
      CHECK_EQ(*local_metadata_index_slot,
               ExpectedMainCageMetadataIndex(chunk_a->address()));
      CHECK_NE(*local_metadata_index_slot, foreign_metadata_index);

      // Simulate an in-sandbox write overwriting MemoryChunk::metadata_index_
      // to point to a page owned by isolate_b.
      *local_metadata_index_slot = foreign_metadata_index;

      callback(i_isolate_a, str_a);
    }

    isolate_a->Dispose();
    isolate_b->Dispose();
  }
};

TEST_F(MetadataIsolateCheckTest, StringSupportsExternalization) {
  auto trigger = []() {
    RunWithCorruptedForeignMetadataIndex(
        [](Isolate*, DirectHandle<String> str_a) {
          USE(Utils::ToLocal(str_a)->CanMakeExternal(
              v8::String::Encoding::ONE_BYTE_ENCODING));
        });
  };
  ASSERT_DEATH_IF_SUPPORTED(trigger(), kExpectedIsolateCheckFailure);
}

TEST_F(MetadataIsolateCheckTest, TrustedHeapLayoutInCodeSpace) {
  auto trigger_with_isolate = []() {
    RunWithCorruptedForeignMetadataIndex(
        [](Isolate* isolate_a, DirectHandle<String> str_a) {
          USE(TrustedHeapLayout::InCodeSpace(isolate_a, *str_a));
        });
  };
  ASSERT_DEATH_IF_SUPPORTED(trigger_with_isolate(),
                            kExpectedIsolateCheckFailure);

  auto trigger_current_isolate = []() {
    RunWithCorruptedForeignMetadataIndex(
        [](Isolate*, DirectHandle<String> str_a) {
          USE(TrustedHeapLayout::InCodeSpace(*str_a));
        });
  };
  ASSERT_DEATH_IF_SUPPORTED(trigger_current_isolate(),
                            kExpectedIsolateCheckFailure);
}

TEST_F(MetadataIsolateCheckTest, TrustedHeapLayoutInTrustedSpace) {
  auto trigger_with_isolate = []() {
    RunWithCorruptedForeignMetadataIndex(
        [](Isolate* isolate_a, DirectHandle<String> str_a) {
          USE(TrustedHeapLayout::InTrustedSpace(isolate_a, *str_a));
        });
  };
  ASSERT_DEATH_IF_SUPPORTED(trigger_with_isolate(),
                            kExpectedIsolateCheckFailure);

  auto trigger_current_isolate = []() {
    RunWithCorruptedForeignMetadataIndex(
        [](Isolate*, DirectHandle<String> str_a) {
          USE(TrustedHeapLayout::InTrustedSpace(*str_a));
        });
  };
  ASSERT_DEATH_IF_SUPPORTED(trigger_current_isolate(),
                            kExpectedIsolateCheckFailure);
}

TEST_F(MetadataIsolateCheckTest, CodeStubAssemblerBasePageFromMemoryChunk) {
  if (v8_flags.single_generation) return;

  auto trigger = []() {
    ManualGCScope manual_gc_scope(nullptr);
    std::unique_ptr<v8::ArrayBuffer::Allocator> allocator(
        v8::ArrayBuffer::Allocator::NewDefaultAllocator());
    v8::Isolate::CreateParams create_params;
    create_params.array_buffer_allocator = allocator.get();

    // Create `isolate_b` before `isolate_a` so that under `--shared-heap`,
    // `isolate_a` is a client isolate and InvokeMajorGC(i_isolate_a) does not
    // deadlock waiting for an unparked client isolate on the same thread.
    v8::Isolate* isolate_b = v8::Isolate::New(create_params);
    v8::Isolate* isolate_a = v8::Isolate::New(create_params);

    uint32_t foreign_metadata_index = 0;
    {
      v8::Isolate::Scope isolate_scope(isolate_b);
      v8::HandleScope handle_scope(isolate_b);
      Isolate* i_isolate_b = reinterpret_cast<Isolate*>(isolate_b);
      DirectHandle<String> str_b =
          i_isolate_b->factory()->NewStringFromAsciiChecked(
              "foreign-isolate-string-0123456789", AllocationType::kOld);
      MemoryChunk* chunk_b = MemoryChunk::FromHeapObject(*str_b);
      foreign_metadata_index = *MetadataIndexSlot(chunk_b);
    }

    {
      v8::Isolate::Scope isolate_scope(isolate_a);
      v8::HandleScope handle_scope(isolate_a);
      v8::Local<v8::Context> context = v8::Context::New(isolate_a);
      v8::Context::Scope context_scope(context);
      Isolate* i_isolate_a = reinterpret_cast<Isolate*>(isolate_a);

      auto eval = [&](const char* source) {
        v8::Local<v8::String> code =
            v8::String::NewFromUtf8(isolate_a, source).ToLocalChecked();
        return v8::Script::Compile(context, code)
            .ToLocalChecked()
            ->Run(context)
            .ToLocalChecked();
      };

      // Allocate an array whose elements FixedArray lives on its own dedicated
      // LargePage (so it does not share a page with `context` or `store_fn`)
      // and promote it to old large-object space so storing a young object into
      // it invokes the CSA generational write barrier
      // (`InsertIntoRememberedSet` -> `BasePageFromMemoryChunk`).
      v8::Local<v8::Function> store_fn =
          eval("function store(a, b) { a[0] = b; } store;").As<v8::Function>();
      constexpr int kLargeArrayLength =
          kMaxRegularHeapObjectSize / kTaggedSize + 1;
      std::string create_old_arr = "var old_arr = new Array(" +
                                   std::to_string(kLargeArrayLength) +
                                   "); old_arr.fill(old_arr); old_arr;";
      v8::Local<v8::Value> old_val = eval(create_old_arr.c_str());
      v8::Local<v8::Value> warmup_args[] = {old_val, old_val};
      for (int i = 0; i < 4; ++i) {
        store_fn->Call(context, v8::Undefined(isolate_a), 2, warmup_args)
            .ToLocalChecked();
      }
      InvokeMajorGC(i_isolate_a);

      v8::Local<v8::Value> young_val = eval("({ y: 3 })");
      DirectHandle<HeapObject> young_obj =
          Cast<HeapObject>(Utils::OpenDirectHandle(*young_val));
      CHECK(HeapLayout::InYoungGeneration(*young_obj));

      DirectHandle<JSArray> old_arr =
          Cast<JSArray>(Utils::OpenDirectHandle(*old_val));
      Tagged<FixedArrayBase> elements = old_arr->elements();
      CHECK(!HeapLayout::InYoungGeneration(elements));
      CHECK(TrustedHeapLayout::InAnyLargeSpace(i_isolate_a, elements));

      MemoryChunk* chunk_a = MemoryChunk::FromHeapObject(elements);
      uint32_t* local_metadata_index_slot = MetadataIndexSlot(chunk_a);
      CHECK_NE(*local_metadata_index_slot, foreign_metadata_index);
      *local_metadata_index_slot = foreign_metadata_index;

      // Trigger the CSA write barrier with the corrupted metadata index.
      v8::Local<v8::Value> args[] = {old_val, young_val};
      USE(store_fn->Call(context, v8::Undefined(isolate_a), 2, args));
    }

    isolate_a->Dispose();
    isolate_b->Dispose();
  };

#ifdef DEBUG
  // Verify the CSA isolate check fails before dereferencing `metadata` in
  // `metadata->Chunk() == address`.
  ASSERT_DEATH_IF_SUPPORTED(trigger(),
                            "WordEqual\\(isolate, current_isolate\\)");
#else
  ASSERT_DEATH_IF_SUPPORTED(trigger(), "");
#endif
}

}  // namespace internal
}  // namespace v8

#endif  // V8_ENABLE_SANDBOX
