// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "include/v8-array-buffer.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>

#include "src/objects/backing-store.h"
#include "src/utils/allocation.h"
#include "test/unittests/test-utils.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace v8 {
namespace {

using ArrayBufferTest = TestWithContext;

TEST_F(ArrayBufferTest, TransferWithDetachKey) {
  Local<ArrayBuffer> ab = ArrayBuffer::New(isolate(), 1);
  Local<Value> key = Symbol::New(isolate());
  ab->SetDetachKey(key);
  Local<Object> global = context()->Global();
  Local<String> property_name =
      String::NewFromUtf8Literal(isolate(), "test_ab");
  global->Set(context(), property_name, ab).ToChecked();

  {
    TryCatch try_catch(isolate());
    CHECK(TryRunJS("globalThis.test_ab.transfer()").IsEmpty());
  }

  // Didnot transfer.
  EXPECT_EQ(ab->ByteLength(), 1u);

  ab->SetDetachKey(Undefined(isolate()));
  RunJS("globalThis.test_ab.transfer()");

  // Transferred.
  EXPECT_EQ(ab->ByteLength(), 0u);
}

TEST_F(ArrayBufferTest, BackingStoreByteSpan) {
  constexpr size_t kByteLength = 8;

  std::unique_ptr<BackingStore> backing_store =
      ArrayBuffer::NewBackingStore(isolate(), kByteLength);

  std::span<uint8_t> span = backing_store->ByteSpan();

  EXPECT_EQ(span.data(), static_cast<uint8_t*>(backing_store->Data()));
  EXPECT_EQ(span.size(), backing_store->ByteLength());

  std::fill(span.begin(), span.end(), uint8_t{0xAB});
  const auto* data = static_cast<const uint8_t*>(backing_store->Data());

  for (size_t i = 0; i < kByteLength; ++i) {
    EXPECT_EQ(uint8_t{0xAB}, data[i]);
  }
}

TEST_F(ArrayBufferTest, BackingStoreMutableByteSpan) {
  constexpr size_t kByteLength = 8;

  std::unique_ptr<BackingStore> backing_store =
      ArrayBuffer::NewBackingStore(isolate(), kByteLength);
  ASSERT_NE(backing_store, nullptr);

  std::optional<std::span<uint8_t>> mutable_span =
      backing_store->MutableByteSpan();
  ASSERT_TRUE(mutable_span.has_value());
  EXPECT_EQ(mutable_span->data(), static_cast<uint8_t*>(backing_store->Data()));
  EXPECT_EQ(mutable_span->size(), kByteLength);

  std::fill(mutable_span->begin(), mutable_span->end(), uint8_t{0xAB});
  std::span<const uint8_t> read_span = backing_store->ByteSpan();
  for (size_t i = 0; i < kByteLength; ++i) {
    EXPECT_EQ(uint8_t{0xAB}, read_span[i]);
  }

  reinterpret_cast<i::BackingStore*>(backing_store.get())
      ->set_is_immutable(true);
  ASSERT_TRUE(backing_store->IsImmutable());
  EXPECT_EQ(backing_store->MutableByteSpan(), std::nullopt);
  EXPECT_EQ(backing_store->ByteSpan().size(), kByteLength);

  std::unique_ptr<BackingStore> empty_store =
      ArrayBuffer::NewBackingStore(isolate(), 0);
  ASSERT_NE(empty_store, nullptr);
  std::optional<std::span<uint8_t>> empty_mutable =
      empty_store->MutableByteSpan();
  ASSERT_TRUE(empty_mutable.has_value());
  EXPECT_TRUE(empty_mutable->empty());
  EXPECT_EQ(empty_mutable->data(), nullptr);

  reinterpret_cast<i::BackingStore*>(empty_store.get())->set_is_immutable(true);
  EXPECT_EQ(empty_store->MutableByteSpan(), std::nullopt);
}

TEST_F(ArrayBufferTest, ArrayBufferByteSpan) {
  constexpr size_t kByteLength = 8;

  Local<ArrayBuffer> ab = ArrayBuffer::New(isolate(), kByteLength);
  std::optional<std::span<uint8_t>> mutable_span = ab->MutableByteSpan();
  ASSERT_TRUE(mutable_span.has_value());
  EXPECT_EQ(mutable_span->data(), static_cast<uint8_t*>(ab->Data()));
  EXPECT_EQ(mutable_span->size(), kByteLength);

  std::fill(mutable_span->begin(), mutable_span->end(), uint8_t{0xCD});

  std::span<const uint8_t> span = ab->ByteSpan();
  EXPECT_EQ(span.data(), static_cast<const uint8_t*>(ab->Data()));
  EXPECT_EQ(span.size(), kByteLength);
  for (size_t i = 0; i < kByteLength; ++i) {
    EXPECT_EQ(uint8_t{0xCD}, span[i]);
  }

  ab->Detach({}).Check();
  std::span<const uint8_t> detached_span = ab->ByteSpan();
  EXPECT_TRUE(detached_span.empty());
  EXPECT_EQ(detached_span.data(), nullptr);

  std::optional<std::span<uint8_t>> detached_mutable = ab->MutableByteSpan();
  ASSERT_TRUE(detached_mutable.has_value());
  EXPECT_TRUE(detached_mutable->empty());
  EXPECT_EQ(detached_mutable->data(), nullptr);

  Local<ArrayBuffer> empty_ab = ArrayBuffer::New(isolate(), 0);
  std::span<const uint8_t> empty_span = empty_ab->ByteSpan();
  EXPECT_TRUE(empty_span.empty());
  EXPECT_EQ(empty_span.data(), nullptr);

  std::optional<std::span<uint8_t>> empty_mutable = empty_ab->MutableByteSpan();
  ASSERT_TRUE(empty_mutable.has_value());
  EXPECT_TRUE(empty_mutable->empty());
  EXPECT_EQ(empty_mutable->data(), nullptr);
}

TEST_F(ArrayBufferTest, ImmutableArrayBufferByteSpan) {
  constexpr size_t kByteLength = 8;

  std::unique_ptr<BackingStore> backing_store =
      ArrayBuffer::NewBackingStore(isolate(), kByteLength);
  ASSERT_NE(backing_store, nullptr);
  std::fill(backing_store->ByteSpan().begin(), backing_store->ByteSpan().end(),
            uint8_t{0xEF});
  reinterpret_cast<i::BackingStore*>(backing_store.get())
      ->set_is_immutable(true);

  std::shared_ptr<BackingStore> shared_backing_store = std::move(backing_store);
  Local<ArrayBuffer> ab = ArrayBuffer::New(isolate(), shared_backing_store);
  ASSERT_TRUE(ab->IsImmutable());

  std::span<const uint8_t> span = ab->ByteSpan();
  EXPECT_EQ(span.data(), static_cast<const uint8_t*>(ab->Data()));
  EXPECT_EQ(span.size(), kByteLength);
  for (size_t i = 0; i < kByteLength; ++i) {
    EXPECT_EQ(uint8_t{0xEF}, span[i]);
  }

  EXPECT_EQ(ab->MutableByteSpan(), std::nullopt);
}

TEST_F(ArrayBufferTest, SharedArrayBufferByteSpan) {
  constexpr size_t kByteLength = 8;

  Local<SharedArrayBuffer> sab = SharedArrayBuffer::New(isolate(), kByteLength);
  std::optional<std::span<uint8_t>> mutable_span = sab->MutableByteSpan();
  ASSERT_TRUE(mutable_span.has_value());
  EXPECT_EQ(mutable_span->data(), static_cast<uint8_t*>(sab->Data()));
  EXPECT_EQ(mutable_span->size(), kByteLength);

  std::fill(mutable_span->begin(), mutable_span->end(), uint8_t{0x5A});

  std::span<const uint8_t> span = sab->ByteSpan();
  EXPECT_EQ(span.data(), static_cast<const uint8_t*>(sab->Data()));
  EXPECT_EQ(span.size(), kByteLength);
  for (size_t i = 0; i < kByteLength; ++i) {
    EXPECT_EQ(uint8_t{0x5A}, span[i]);
  }

  Local<SharedArrayBuffer> empty_sab = SharedArrayBuffer::New(isolate(), 0);
  std::span<const uint8_t> empty_span = empty_sab->ByteSpan();
  EXPECT_TRUE(empty_span.empty());
  EXPECT_EQ(empty_span.data(), nullptr);

  std::optional<std::span<uint8_t>> empty_mutable =
      empty_sab->MutableByteSpan();
  ASSERT_TRUE(empty_mutable.has_value());
  EXPECT_TRUE(empty_mutable->empty());
  EXPECT_EQ(empty_mutable->data(), nullptr);
}

TEST_F(ArrayBufferTest, ResizableArrayBufferByteSpan) {
  Local<Value> ab_val =
      RunJS("var rab = new ArrayBuffer(4, {maxByteLength: 16}); rab;");
  ASSERT_TRUE(ab_val->IsArrayBuffer());
  Local<ArrayBuffer> rab = ab_val.As<ArrayBuffer>();

  std::optional<std::span<uint8_t>> span = rab->MutableByteSpan();
  ASSERT_TRUE(span.has_value());
  EXPECT_EQ(span->size(), 4u);
  EXPECT_EQ(span->data(), static_cast<uint8_t*>(rab->Data()));
  std::fill(span->begin(), span->end(), uint8_t{0x42});

  RunJS("rab.resize(12);");
  std::span<const uint8_t> grown_span = rab->ByteSpan();
  EXPECT_EQ(grown_span.size(), 12u);
  EXPECT_EQ(grown_span.data(), static_cast<const uint8_t*>(rab->Data()));
  for (size_t i = 0; i < 4; ++i) {
    EXPECT_EQ(uint8_t{0x42}, grown_span[i]);
  }
  for (size_t i = 4; i < 12; ++i) {
    EXPECT_EQ(uint8_t{0}, grown_span[i]);
  }

  RunJS("rab.resize(0);");
  std::span<const uint8_t> shrunk_span = rab->ByteSpan();
  EXPECT_TRUE(shrunk_span.empty());
  EXPECT_EQ(shrunk_span.data(), nullptr);

  std::optional<std::span<uint8_t>> shrunk_mutable = rab->MutableByteSpan();
  ASSERT_TRUE(shrunk_mutable.has_value());
  EXPECT_TRUE(shrunk_mutable->empty());
  EXPECT_EQ(shrunk_mutable->data(), nullptr);

  Local<Value> gsab_val =
      RunJS("var gsab = new SharedArrayBuffer(4, {maxByteLength: 16}); gsab;");
  ASSERT_TRUE(gsab_val->IsSharedArrayBuffer());
  Local<SharedArrayBuffer> gsab = gsab_val.As<SharedArrayBuffer>();
  EXPECT_EQ(gsab->ByteSpan().size(), 4u);
  ASSERT_TRUE(gsab->MutableByteSpan().has_value());
  EXPECT_EQ(gsab->MutableByteSpan()->size(), 4u);
  RunJS("gsab.grow(8);");
  EXPECT_EQ(gsab->ByteSpan().size(), 8u);
  ASSERT_TRUE(gsab->MutableByteSpan().has_value());
  EXPECT_EQ(gsab->MutableByteSpan()->size(), 8u);
}

TEST_F(ArrayBufferTest, TryAllocateAndPartiallyCommitMemoryNullIsolate) {
  size_t page_size = i::AllocatePageSize();
  size_t max_pages = std::numeric_limits<size_t>::max() / page_size;
  size_t max_byte_length = max_pages * page_size;
  std::unique_ptr<i::BackingStore> backing_store =
      i::BackingStore::TryAllocateAndPartiallyCommitMemory(
          nullptr, 0, max_byte_length, page_size, 0, max_pages,
          i::WasmMemoryFlag::kNotWasm, i::SharedFlag{false});
  EXPECT_EQ(backing_store, nullptr);
}

}  // namespace
}  // namespace v8
