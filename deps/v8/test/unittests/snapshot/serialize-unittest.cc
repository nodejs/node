// Copyright 2007-2010 the V8 project authors. All rights reserved.
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions are
// met:
//
//     * Redistributions of source code must retain the above copyright
//       notice, this list of conditions and the following disclaimer.
//     * Redistributions in binary form must reproduce the above
//       copyright notice, this list of conditions and the following
//       disclaimer in the documentation and/or other materials provided
//       with the distribution.
//     * Neither the name of Google Inc. nor the names of its
//       contributors may be used to endorse or promote products derived
//       from this software without specific prior written permission.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
// "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
// LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
// A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
// OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
// SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
// LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
// DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
// THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
// (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
// OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

#include <signal.h>
#include <sys/stat.h>

#include <string>
#include <vector>

#include "include/cppgc/allocation.h"
#include "include/v8-context.h"
#include "include/v8-cppgc.h"
#include "include/v8-extension.h"
#include "include/v8-function.h"
#include "include/v8-inspector.h"
#include "include/v8-locker.h"
#include "include/v8-platform.h"
#include "include/v8-sandbox.h"
#include "include/v8-snapshot.h"
#include "src/api/api-inl.h"
#include "src/base/memory.h"
#include "src/base/numerics/safe_conversions.h"
#include "src/base/platform/platform.h"
#include "src/base/unique-array.h"
#include "src/codegen/compilation-cache.h"
#include "src/codegen/compiler.h"
#include "src/codegen/script-details.h"
#include "src/common/assert-scope.h"
#include "src/debug/debug-coverage.h"
#include "src/debug/debug-interface.h"
#include "src/flags/flags.h"
#include "src/heap/heap-inl.h"
#include "src/heap/heap-layout-inl.h"
#include "src/heap/mark-compact-inl.h"
#include "src/heap/parked-scope-inl.h"
#include "src/heap/read-only-heap.h"
#include "src/heap/read-only-promotion.h"
#include "src/heap/safepoint.h"
#include "src/heap/spaces.h"
#include "src/init/setup-isolate.h"
#include "src/numbers/hash-seed-inl.h"
#include "src/objects/js-array-buffer-inl.h"
#include "src/objects/js-regexp-inl.h"
#include "src/objects/object-conversions-inl.h"
#include "src/objects/objects-inl.h"
#include "src/runtime/runtime.h"
#include "src/snapshot/code-serializer.h"
#include "src/snapshot/context-deserializer.h"
#include "src/snapshot/context-serializer.h"
#include "src/snapshot/read-only-deserializer.h"
#include "src/snapshot/read-only-serializer.h"
#include "src/snapshot/shared-heap-deserializer.h"
#include "src/snapshot/shared-heap-serializer.h"
#include "src/snapshot/snapshot-compression.h"
#include "src/snapshot/snapshot.h"
#include "src/snapshot/sort-builtins.h"
#include "src/snapshot/startup-deserializer.h"
#include "src/snapshot/startup-serializer.h"
#include "src/strings/owning-external-string-resource.h"
#include "src/utils/allocation.h"
#include "test/common/flag-utils.h"
#include "test/common/version-utils.h"
#include "test/unittests/heap/heap-utils.h"
#include "test/unittests/setup-isolate-for-tests.h"
#include "test/unittests/test-utils.h"

namespace v8 {
namespace internal {

namespace serialize_unittest {

// A convenience struct to simplify management of the blobs required to
// deserialize an isolate.
struct StartupBlobs {
  base::UniqueArray<const uint8_t> startup;
  base::UniqueArray<const uint8_t> read_only;
  base::UniqueArray<const uint8_t> shared_space;
};

}  // namespace serialize_unittest

// TestSerializer is used for testing isolate serialization.
// Kept in v8::internal to match `friend class TestSerializer` in Isolate.
class TestSerializer {
 public:
  static v8::ArrayBuffer::Allocator* array_buffer_allocator() {
    static v8::ArrayBuffer::Allocator* allocator =
        v8::ArrayBuffer::Allocator::NewDefaultAllocator();
    return allocator;
  }

  static v8::Isolate* NewIsolateInitialized() {
    const bool kEnableSerializer = true;
    DisableEmbeddedBlobRefcounting();
    v8::Isolate* v8_isolate = NewIsolate(kEnableSerializer);
    v8::Isolate::Scope isolate_scope(v8_isolate);
    i::Isolate* isolate = reinterpret_cast<i::Isolate*>(v8_isolate);
    isolate->InitWithoutSnapshot();
    return v8_isolate;
  }

  // Wraps v8::Isolate::New, but with a test isolate under the hood.
  // Allows flexibility to bootstrap with or without snapshot even when
  // the production Isolate class has one or the other behavior baked in.
  static v8::Isolate* NewIsolate(const v8::Isolate::CreateParams& params) {
    const bool kEnableSerializer = false;
    v8::Isolate* v8_isolate = NewIsolate(kEnableSerializer);
    v8::Isolate::Initialize(v8_isolate, params);
    return v8_isolate;
  }

  static v8::Isolate* NewIsolateFromBlob(
      const serialize_unittest::StartupBlobs& blobs) {
    SnapshotData startup_snapshot(blobs.startup.as_span());
    SnapshotData read_only_snapshot(blobs.read_only.as_span());
    SnapshotData shared_space_snapshot(blobs.shared_space.as_span());
    const bool kEnableSerializer = false;
    v8::Isolate* v8_isolate = NewIsolate(kEnableSerializer);
    v8::Isolate::Scope isolate_scope(v8_isolate);
    i::Isolate* isolate = reinterpret_cast<i::Isolate*>(v8_isolate);
    isolate->InitWithSnapshot(&startup_snapshot, &read_only_snapshot,
                              &shared_space_snapshot, false);
    return v8_isolate;
  }

 private:
  // Creates an Isolate instance configured for testing.
  static v8::Isolate* NewIsolate(bool with_serializer) {
    i::Isolate* isolate = i::Isolate::New();
    v8::Isolate* v8_isolate = reinterpret_cast<v8::Isolate*>(isolate);

    if (with_serializer) isolate->enable_serializer();
    isolate->set_array_buffer_allocator(array_buffer_allocator());
    isolate->setup_delegate_ = new SetupIsolateDelegateForTests;

    return v8_isolate;
  }
};

namespace serialize_unittest {

using UninitializedSerializeTest = v8::TestWithPlatform;
using SerializeTest = TestWithHeapInternalsAndContext;

namespace {

constexpr EmbedderDataTypeTag kInternalFieldDataTag = 1;
constexpr EmbedderDataTypeTag kRawDataTag = 2;

enum CodeCacheType { kLazy, kEager, kAfterExecute };

inline v8::ArrayBuffer::Allocator* array_buffer_allocator() {
  return TestSerializer::array_buffer_allocator();
}

inline v8::Local<v8::String> v8_str(v8::Isolate* isolate, const char* str) {
  return v8::String::NewFromUtf8(isolate, str).ToLocalChecked();
}

inline v8::Local<v8::Number> v8_num(v8::Isolate* isolate, double x) {
  return v8::Number::New(isolate, x);
}

inline v8::Local<v8::Script> v8_compile(v8::Isolate* isolate,
                                        v8::Local<v8::Context> context,
                                        const char* str) {
  return v8::Script::Compile(context, v8_str(isolate, str)).ToLocalChecked();
}

inline v8::Local<v8::Script> v8_compile(v8::Isolate* isolate, const char* str) {
  return v8_compile(isolate, isolate->GetCurrentContext(), str);
}

inline v8::Local<v8::Value> CompileRun(v8::Local<v8::Context> context,
                                       v8::Local<v8::String> source) {
  v8::Local<v8::Script> script;
  v8::Local<v8::Value> result;
  if (v8::Script::Compile(context, source).ToLocal(&script) &&
      script->Run(context).ToLocal(&result)) {
    return result;
  }
  return v8::Local<v8::Value>();
}

inline v8::Local<v8::Value> CompileRun(v8::Isolate* isolate,
                                       v8::Local<v8::String> source) {
  return CompileRun(isolate->GetCurrentContext(), source);
}

inline v8::Local<v8::Value> CompileRun(v8::Isolate* isolate,
                                       const char* source) {
  return CompileRun(isolate->GetCurrentContext(), v8_str(isolate, source));
}

inline v8::MaybeLocal<v8::Value> CompileRun(v8::Isolate* isolate,
                                            v8::Local<v8::Context> context,
                                            const char* source) {
  v8::Local<v8::Script> script;
  if (!v8::Script::Compile(context, v8_str(isolate, source)).ToLocal(&script)) {
    return {};
  }
  return script->Run(context);
}

inline v8::MaybeLocal<v8::Value> CompileRun(
    v8::Local<v8::Context> context, v8::ScriptCompiler::Source* script_source,
    v8::ScriptCompiler::CompileOptions options) {
  v8::Local<v8::Script> script;
  if (!v8::ScriptCompiler::Compile(context, script_source, options)
           .ToLocal(&script)) {
    return {};
  }
  return script->Run(context);
}

inline void ExpectInt32(v8::Isolate* isolate, const char* code,
                        int32_t expected) {
  v8::Local<v8::Context> context = isolate->GetCurrentContext();
  v8::Local<v8::Value> result = CompileRun(isolate, code);
  CHECK(result->IsInt32());
  CHECK_EQ(expected, result->Int32Value(context).FromJust());
}

inline void ExpectBoolean(v8::Isolate* isolate, const char* code,
                          bool expected) {
  v8::Local<v8::Value> result = CompileRun(isolate, code);
  CHECK(result->IsBoolean());
  CHECK_EQ(expected, result->BooleanValue(isolate));
}

inline void ExpectTrue(v8::Isolate* isolate, const char* code) {
  ExpectBoolean(isolate, code, true);
}

inline void ExpectFalse(v8::Isolate* isolate, const char* code) {
  ExpectBoolean(isolate, code, false);
}

inline void ExpectString(v8::Isolate* isolate, const char* code,
                         const char* expected) {
  v8::Local<v8::Context> context = isolate->GetCurrentContext();
  v8::Local<v8::Value> result = CompileRun(isolate, code);
  CHECK(result->IsString());
  CHECK(result->Equals(context, v8_str(isolate, expected)).FromJust());
}

inline void ExpectUndefined(v8::Isolate* isolate, const char* code) {
  v8::Local<v8::Value> result = CompileRun(isolate, code);
  CHECK(result->IsUndefined());
}

base::UniqueArray<const uint8_t> WritePayload(
    const base::Vector<const uint8_t>& payload) {
  return base::UniqueCopyOf(payload);
}

// Convenience wrapper around the convenience wrapper.
v8::StartupData CreateSnapshotDataBlob(const char* embedded_source) {
  v8::StartupData data = CreateSnapshotDataBlobInternal(
      v8::SnapshotCreator::FunctionCodeHandling::kClear, embedded_source);
  return data;
}

StartupBlobs Serialize(v8::Isolate* isolate) {
  // We have to create one context.  One reason for this is so that the builtins
  // can be loaded from self hosted JS builtins and their addresses can be
  // processed.  This will clear the pending fixups array, which would otherwise
  // contain GC roots that would confuse the serialization/deserialization
  // process.
  v8::Isolate::Scope isolate_scope(isolate);
  {
    v8::HandleScope scope(isolate);
    v8::Context::New(isolate);
  }

  Isolate* i_isolate = reinterpret_cast<Isolate*>(isolate);
  {
    // Note that we need to run a garbage collection without stack at this
    // point, so that all dead objects are reclaimed. This is required to avoid
    // conservative stack scanning and guarantee deterministic behaviour.
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(
        i_isolate->heap());
    InvokeMemoryReducingMajorGCs(i_isolate);
  }

  // Note this effectively reimplements Snapshot::Create, keep in sync.

  SafepointScope safepoint(i_isolate, kGlobalSafepointForSharedSpaceIsolate);
  DisallowGarbageCollection no_gc;
  HandleScope scope(i_isolate);

  if (i_isolate->heap()->read_only_space()->writable()) {
    // Promote objects from mutable heap spaces to read-only space prior to
    // serialization. Objects can be promoted if a) they are themselves
    // immutable-after-deserialization and b) all objects in the transitive
    // object graph also satisfy condition a).
    ReadOnlyPromotion::Promote(i_isolate, safepoint, no_gc);
    // When creating the snapshot from scratch, we are responsible for sealing
    // the RO heap here. Note we cannot delegate the responsibility e.g. to
    // Isolate::Init since it should still be possible to allocate into RO
    // space after the Isolate has been initialized, for example as part of
    // Context creation.
    i_isolate->read_only_heap()->OnCreateHeapObjectsComplete(i_isolate);
  }

  Snapshot::SerializerFlags flags(Snapshot::kAllowSerializingAllTrustedObjects);
  ReadOnlySerializer read_only_serializer(i_isolate, flags);
  read_only_serializer.Serialize();

  SharedHeapSerializer shared_space_serializer(i_isolate, flags);

  StartupSerializer ser(i_isolate, flags, &shared_space_serializer);
  ser.SerializeStrongReferences(no_gc);

  ser.SerializeWeakReferencesAndDeferred();

  shared_space_serializer.FinalizeSerialization();
  SnapshotData startup_snapshot(&ser);
  SnapshotData read_only_snapshot(&read_only_serializer);
  SnapshotData shared_space_snapshot(&shared_space_serializer);
  return {WritePayload(startup_snapshot.RawData()),
          WritePayload(read_only_snapshot.RawData()),
          WritePayload(shared_space_snapshot.RawData())};
}

std::string ConstructSource(std::string_view head, std::string_view body,
                            std::string_view tail, int repeats) {
  std::string source;
  source.reserve(head.size() + body.size() * repeats + tail.size());
  source.append(head);
  for (int i = 0; i < repeats; i++) {
    source.append(body);
  }
  source.append(tail);
  return source;
}

v8::Isolate* Deserialize(const StartupBlobs& blobs) {
  v8::Isolate* isolate = TestSerializer::NewIsolateFromBlob(blobs);
  CHECK(isolate);
  return isolate;
}

void SanityCheck(v8::Isolate* v8_isolate) {
  Isolate* isolate = reinterpret_cast<Isolate*>(v8_isolate);
  v8::HandleScope scope(v8_isolate);
#ifdef VERIFY_HEAP
  HeapVerifier::VerifyHeap(isolate->heap());
#endif
  CHECK(IsJSObject(*isolate->global_object()));
  CHECK(IsContext(*isolate->native_context()));
  isolate->factory()->InternalizeString("Empty");
}

void TestStartupSerializerOnceImpl() {
  v8::Isolate* isolate = TestSerializer::NewIsolateInitialized();
  StartupBlobs blobs = Serialize(isolate);
  isolate->Dispose();
  isolate = Deserialize(blobs);
  {
    v8::HandleScope handle_scope(isolate);
    v8::Isolate::Scope isolate_scope(isolate);

    v8::Local<v8::Context> env = v8::Context::New(isolate);
    env->Enter();

    SanityCheck(isolate);
  }
  isolate->Dispose();
  FreeCurrentEmbeddedBlob();
}

}  // namespace

TEST_F(UninitializedSerializeTest, StartupSerializerOnce) {
  TestStartupSerializerOnceImpl();
}

TEST_F(UninitializedSerializeTest, StartupSerializerTwice) {
  v8::Isolate* isolate = TestSerializer::NewIsolateInitialized();
  StartupBlobs blobs1 = Serialize(isolate);
  isolate->Dispose();

  isolate = Deserialize(blobs1);
  StartupBlobs blobs2 = Serialize(isolate);
  isolate->Dispose();

  isolate = Deserialize(blobs2);
  {
    v8::Isolate::Scope isolate_scope(isolate);
    v8::HandleScope handle_scope(isolate);

    v8::Local<v8::Context> env = v8::Context::New(isolate);
    env->Enter();

    SanityCheck(isolate);
  }
  isolate->Dispose();
  FreeCurrentEmbeddedBlob();
}

TEST_F(UninitializedSerializeTest, StartupSerializerOnceRunScript) {
  v8::Isolate* isolate = TestSerializer::NewIsolateInitialized();
  StartupBlobs blobs = Serialize(isolate);
  isolate->Dispose();
  isolate = Deserialize(blobs);
  {
    v8::Isolate::Scope isolate_scope(isolate);
    v8::HandleScope handle_scope(isolate);

    v8::Local<v8::Context> env = v8::Context::New(isolate);
    env->Enter();

    const char* c_source = "\"1234\".length";
    v8::Local<v8::Script> script = v8_compile(isolate, c_source);
    v8::Maybe<int32_t> result = script->Run(isolate->GetCurrentContext())
                                    .ToLocalChecked()
                                    ->Int32Value(isolate->GetCurrentContext());
    CHECK_EQ(4, result.FromJust());
  }
  isolate->Dispose();
  FreeCurrentEmbeddedBlob();
}

TEST_F(UninitializedSerializeTest, StartupSerializerTwiceRunScript) {
  v8::Isolate* isolate = TestSerializer::NewIsolateInitialized();
  StartupBlobs blobs1 = Serialize(isolate);
  isolate->Dispose();

  isolate = Deserialize(blobs1);
  StartupBlobs blobs2 = Serialize(isolate);
  isolate->Dispose();

  isolate = Deserialize(blobs2);
  {
    v8::Isolate::Scope isolate_scope(isolate);
    v8::HandleScope handle_scope(isolate);

    v8::Local<v8::Context> env = v8::Context::New(isolate);
    env->Enter();

    const char* c_source = "\"1234\".length";
    v8::Local<v8::Script> script = v8_compile(isolate, c_source);
    v8::Maybe<int32_t> result = script->Run(isolate->GetCurrentContext())
                                    .ToLocalChecked()
                                    ->Int32Value(isolate->GetCurrentContext());
    CHECK_EQ(4, result.FromJust());
  }
  isolate->Dispose();
  FreeCurrentEmbeddedBlob();
}

static void SerializeContext(
    base::UniqueArray<const uint8_t>* startup_blob_out,
    base::UniqueArray<const uint8_t>* read_only_blob_out,
    base::UniqueArray<const uint8_t>* shared_space_blob_out,
    base::UniqueArray<const uint8_t>* context_blob_out) {
  v8::Isolate* v8_isolate = TestSerializer::NewIsolateInitialized();
  Isolate* isolate = reinterpret_cast<Isolate*>(v8_isolate);
  Heap* heap = isolate->heap();
  {
    v8::Isolate::Scope isolate_scope(v8_isolate);

    v8::Persistent<v8::Context> env;
    {
      HandleScope scope(isolate);
      env.Reset(v8_isolate, v8::Context::New(v8_isolate));
    }
    CHECK(!env.IsEmpty());
    {
      v8::HandleScope handle_scope(v8_isolate);
      v8::Local<v8::Context>::New(v8_isolate, env)->Enter();
    }

    // If we don't do this then we end up with a stray root pointing at the
    // context even after we have disposed of env.
    {
      // Note that we need to run a garbage collection without stack at this
      // point, so that all dead objects are reclaimed. This is required to
      // avoid conservative stack scanning and guarantee deterministic
      // behaviour.
      DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap);
      InvokeMemoryReducingMajorGCs(isolate);
    }

    {
      v8::HandleScope handle_scope(v8_isolate);
      v8::Local<v8::Context>::New(v8_isolate, env)->Exit();
    }

    HandleScope scope(isolate);
    i::Tagged<i::Context> raw_context =
        i::Cast<i::Context>(*v8::Utils::OpenPersistent(env));

    env.Reset();

    SafepointScope safepoint(isolate, kGlobalSafepointForSharedSpaceIsolate);
    DisallowGarbageCollection no_gc;

    if (!isolate->initialized_from_snapshot()) {
      // Promote objects from mutable heap spaces to read-only space prior to
      // serialization. Objects can be promoted if a) they are themselves
      // immutable-after-deserialization and b) all objects in the transitive
      // object graph also satisfy condition a).
      ReadOnlyPromotion::Promote(isolate, safepoint, no_gc);
      // When creating the snapshot from scratch, we are responsible for sealing
      // the RO heap here. Note we cannot delegate the responsibility e.g. to
      // Isolate::Init since it should still be possible to allocate into RO
      // space after the Isolate has been initialized, for example as part of
      // Context creation.
      isolate->read_only_heap()->OnCreateHeapObjectsComplete(isolate);
    }

    Snapshot::SerializerFlags flags(
        Snapshot::kAllowSerializingAllTrustedObjects);
    SnapshotByteSink read_only_sink;
    ReadOnlySerializer read_only_serializer(isolate, flags);
    read_only_serializer.Serialize();

    SharedHeapSerializer shared_space_serializer(isolate, flags);

    SnapshotByteSink startup_sink;
    StartupSerializer startup_serializer(isolate, flags,
                                         &shared_space_serializer);
    startup_serializer.SerializeStrongReferences(no_gc);

    SnapshotByteSink context_sink;
    ContextSerializer context_serializer(
        isolate, flags, &startup_serializer,
        SerializeEmbedderFieldsCallback(v8::SerializeInternalFieldsCallback()));
    context_serializer.Serialize(&raw_context, no_gc);

    startup_serializer.SerializeWeakReferencesAndDeferred();

    shared_space_serializer.FinalizeSerialization();

    SnapshotData read_only_snapshot(&read_only_serializer);
    SnapshotData shared_space_snapshot(&shared_space_serializer);
    SnapshotData startup_snapshot(&startup_serializer);
    SnapshotData context_snapshot(&context_serializer);

    *context_blob_out = WritePayload(context_snapshot.RawData());
    *startup_blob_out = WritePayload(startup_snapshot.RawData());
    *read_only_blob_out = WritePayload(read_only_snapshot.RawData());
    *shared_space_blob_out = WritePayload(shared_space_snapshot.RawData());
  }
  v8_isolate->Dispose();
}

#ifdef SNAPSHOT_COMPRESSION
TEST_F(UninitializedSerializeTest, SnapshotCompression) {
  base::UniqueArray<const uint8_t> startup_blob;
  base::UniqueArray<const uint8_t> read_only_blob;
  base::UniqueArray<const uint8_t> shared_space_blob;
  base::UniqueArray<const uint8_t> context_blob;
  SerializeContext(&startup_blob, &read_only_blob, &shared_space_blob,
                   &context_blob);
  SnapshotData original_snapshot_data(context_blob.as_span());
  SnapshotData compressed =
      i::SnapshotCompression::Compress(&original_snapshot_data);
  SnapshotData decompressed =
      i::SnapshotCompression::Decompress(compressed.RawData());
  CHECK_EQ(context_blob, decompressed.RawData());
}
#endif  // SNAPSHOT_COMPRESSION

TEST_F(UninitializedSerializeTest, ContextSerializerContext) {
  base::UniqueArray<const uint8_t> startup_blob;
  base::UniqueArray<const uint8_t> read_only_blob;
  base::UniqueArray<const uint8_t> shared_space_blob;
  base::UniqueArray<const uint8_t> context_blob;
  SerializeContext(&startup_blob, &read_only_blob, &shared_space_blob,
                   &context_blob);

  StartupBlobs blobs = {std::move(startup_blob), std::move(read_only_blob),
                        std::move(shared_space_blob)};
  v8::Isolate* v8_isolate = TestSerializer::NewIsolateFromBlob(blobs);
  CHECK(v8_isolate);
  {
    v8::Isolate::Scope isolate_scope(v8_isolate);

    Isolate* isolate = reinterpret_cast<Isolate*>(v8_isolate);
    HandleScope handle_scope(isolate);
    DirectHandle<Object> root;
    DirectHandle<JSGlobalProxy> global_proxy =
        isolate->factory()->NewUninitializedJSGlobalProxy(
            JSGlobalProxy::SizeWithEmbedderFields(0));
    {
      SnapshotData snapshot_data(context_blob.as_span());
      root = ContextDeserializer::DeserializeContext(
                 isolate, &snapshot_data, 0, false, global_proxy,
                 DeserializeEmbedderFieldsCallback(
                     v8::DeserializeInternalFieldsCallback()))
                 .ToHandleChecked();
      CHECK(IsContext(*root));
      CHECK(Cast<Context>(root)->global_proxy() == *global_proxy);
    }

    DirectHandle<Object> root2;
    {
      SnapshotData snapshot_data(context_blob.as_span());
      root2 = ContextDeserializer::DeserializeContext(
                  isolate, &snapshot_data, 0, false, global_proxy,
                  DeserializeEmbedderFieldsCallback(
                      v8::DeserializeInternalFieldsCallback()))
                  .ToHandleChecked();
      CHECK(IsContext(*root2));
      CHECK(!root.is_identical_to(root2));
    }
  }
  v8_isolate->Dispose();
  FreeCurrentEmbeddedBlob();
}

static void SerializeCustomContext(
    base::UniqueArray<const uint8_t>* startup_blob_out,
    base::UniqueArray<const uint8_t>* read_only_blob_out,
    base::UniqueArray<const uint8_t>* shared_space_blob_out,
    base::UniqueArray<const uint8_t>* context_blob_out) {
  v8::Isolate* isolate = TestSerializer::NewIsolateInitialized();
  Isolate* i_isolate = reinterpret_cast<Isolate*>(isolate);

  {
    v8::Global<v8::Context> env;
    v8::Isolate::Scope isolate_scope(isolate);

    {
      HandleScope scope(i_isolate);
      env.Reset(isolate, v8::Context::New(isolate));
    }
    CHECK(!env.IsEmpty());
    {
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context>::New(isolate, env)->Enter();
      // After execution, e's function context refers to the global object.
      CompileRun(isolate,
                 "var e;"
                 "(function() {"
                 "  e = function(s) { return eval (s); }"
                 "})();"
                 "var o = this;"
                 "var r = Math.random();"
                 "var c = Math.sin(0) + Math.cos(0);"
                 "var f = (function(a, b) { return a + b; }).bind(1, 2, 3);"
                 "var s = parseInt('12345');"
                 "var p = 0;"
                 "(async ()=>{ p = await 42; })();");

      std::string source =
          ConstructSource("function g() { return [,", "1,",
                          "];} a = g(); b = g(); b.push(1);", 100000);
      v8::MaybeLocal<v8::String> source_str = v8::String::NewFromUtf8(
          isolate, source.data(), v8::NewStringType::kNormal,
          static_cast<int>(source.size()));
      CompileRun(isolate, source_str.ToLocalChecked());
    }
    // If we don't do this then we end up with a stray root pointing at the
    // context even after we have disposed of env.
    {
      // Note that we need to run a garbage collection without stack at this
      // point, so that all dead objects are reclaimed. This is required to
      // avoid conservative stack scanning and guarantee deterministic
      // behaviour.
      DisableConservativeStackScanningScopeForTesting no_stack_scanning(
          i_isolate->heap());
      InvokeMemoryReducingMajorGCs(i_isolate);
    }

    {
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context>::New(isolate, env)->Exit();
    }

    {
      HandleScope scope(i_isolate);
      i::Tagged<i::Context> raw_context =
          i::Cast<i::Context>(*v8::Utils::OpenPersistent(env));

      // On purpose we do not reset the global context here --- env.Reset() ---
      // so that it is found below, during heap verification at the GC before
      // isolate disposal.

      SafepointScope safepoint(i_isolate,
                               kGlobalSafepointForSharedSpaceIsolate);
      DisallowGarbageCollection no_gc;

      if (i_isolate->heap()->read_only_space()->writable()) {
        // Promote objects from mutable heap spaces to read-only space prior to
        // serialization. Objects can be promoted if a) they are themselves
        // immutable-after-deserialization and b) all objects in the transitive
        // object graph also satisfy condition a).
        ReadOnlyPromotion::Promote(i_isolate, safepoint, no_gc);
        // When creating the snapshot from scratch, we are responsible for
        // sealing the RO heap here. Note we cannot delegate the responsibility
        // e.g. to Isolate::Init since it should still be possible to allocate
        // into RO space after the Isolate has been initialized, for example as
        // part of Context creation.
        i_isolate->read_only_heap()->OnCreateHeapObjectsComplete(i_isolate);
      }

      Snapshot::SerializerFlags flags(
          Snapshot::kAllowSerializingAllTrustedObjects);
      SnapshotByteSink read_only_sink;
      ReadOnlySerializer read_only_serializer(i_isolate, flags);
      read_only_serializer.Serialize();

      SharedHeapSerializer shared_space_serializer(i_isolate, flags);

      SnapshotByteSink startup_sink;
      StartupSerializer startup_serializer(i_isolate, flags,
                                           &shared_space_serializer);
      startup_serializer.SerializeStrongReferences(no_gc);

      SnapshotByteSink context_sink;
      ContextSerializer context_serializer(
          i_isolate, flags, &startup_serializer,
          SerializeEmbedderFieldsCallback(
              v8::SerializeInternalFieldsCallback()));
      context_serializer.Serialize(&raw_context, no_gc);

      startup_serializer.SerializeWeakReferencesAndDeferred();

      shared_space_serializer.FinalizeSerialization();

      SnapshotData read_only_snapshot(&read_only_serializer);
      SnapshotData shared_space_snapshot(&shared_space_serializer);
      SnapshotData startup_snapshot(&startup_serializer);
      SnapshotData context_snapshot(&context_serializer);

      *context_blob_out = WritePayload(context_snapshot.RawData());
      *startup_blob_out = WritePayload(startup_snapshot.RawData());
      *read_only_blob_out = WritePayload(read_only_snapshot.RawData());
      *shared_space_blob_out = WritePayload(shared_space_snapshot.RawData());
    }

    // At this point, the heap must be in a consistent state and this GC must
    // not crash, even with the live handle to the global environment.
    InvokeMajorGC(i_isolate);
    // We reset the global context, before isolate disposal.
  }

  isolate->Dispose();
}

TEST_F(UninitializedSerializeTest, ContextSerializerCustomContext) {
  base::UniqueArray<const uint8_t> startup_blob;
  base::UniqueArray<const uint8_t> read_only_blob;
  base::UniqueArray<const uint8_t> shared_space_blob;
  base::UniqueArray<const uint8_t> context_blob;
  SerializeCustomContext(&startup_blob, &read_only_blob, &shared_space_blob,
                         &context_blob);

  StartupBlobs blobs = {std::move(startup_blob), std::move(read_only_blob),
                        std::move(shared_space_blob)};
  v8::Isolate* v8_isolate = TestSerializer::NewIsolateFromBlob(blobs);
  CHECK(v8_isolate);
  {
    v8::Isolate::Scope isolate_scope(v8_isolate);

    Isolate* isolate = reinterpret_cast<Isolate*>(v8_isolate);
    HandleScope handle_scope(isolate);
    DirectHandle<Object> root;
    Handle<JSGlobalProxy> global_proxy =
        isolate->factory()->NewUninitializedJSGlobalProxy(
            JSGlobalProxy::SizeWithEmbedderFields(0));
    {
      SnapshotData snapshot_data(context_blob.as_span());
      root = ContextDeserializer::DeserializeContext(
                 isolate, &snapshot_data, 0, false, global_proxy,
                 DeserializeEmbedderFieldsCallback(
                     v8::DeserializeInternalFieldsCallback()))
                 .ToHandleChecked();
      CHECK(IsContext(*root));
      DirectHandle<NativeContext> context = Cast<NativeContext>(root);
      CHECK(context->global_proxy() == *global_proxy);
      DirectHandle<String> o =
          isolate->factory()->NewStringFromAsciiChecked("o");
      DirectHandle<JSObject> global_object(context->global_object(), isolate);
      DirectHandle<Object> property =
          JSReceiver::GetDataProperty(isolate, global_object, o);
      CHECK(property.is_identical_to(global_proxy));

      v8::Local<v8::Context> v8_context = v8::Utils::ToLocal(context);
      v8::Context::Scope context_scope(v8_context);
      double r = CompileRun(v8_isolate, "r")
                     ->ToNumber(v8_isolate->GetCurrentContext())
                     .ToLocalChecked()
                     ->Value();
      CHECK(0.0 <= r && r < 1.0);
      // Math.random still works.
      double random = CompileRun(v8_isolate, "Math.random()")
                          ->ToNumber(v8_isolate->GetCurrentContext())
                          .ToLocalChecked()
                          ->Value();
      CHECK(0.0 <= random && random < 1.0);
      double c = CompileRun(v8_isolate, "c")
                     ->ToNumber(v8_isolate->GetCurrentContext())
                     .ToLocalChecked()
                     ->Value();
      CHECK_EQ(1, c);
      int f = CompileRun(v8_isolate, "f()")
                  ->ToNumber(v8_isolate->GetCurrentContext())
                  .ToLocalChecked()
                  ->Int32Value(v8_isolate->GetCurrentContext())
                  .FromJust();
      CHECK_EQ(5, f);
      f = CompileRun(v8_isolate, "e('f()')")
              ->ToNumber(v8_isolate->GetCurrentContext())
              .ToLocalChecked()
              ->Int32Value(v8_isolate->GetCurrentContext())
              .FromJust();
      CHECK_EQ(5, f);
      v8::Local<v8::String> s = CompileRun(v8_isolate, "s")
                                    ->ToString(v8_isolate->GetCurrentContext())
                                    .ToLocalChecked();
      CHECK(s->Equals(v8_isolate->GetCurrentContext(),
                      v8_str(v8_isolate, "12345"))
                .FromJust());
      v8::Local<v8::String> p = CompileRun(v8_isolate, "p")
                                    ->ToString(v8_isolate->GetCurrentContext())
                                    .ToLocalChecked();
      CHECK(p->Equals(v8_isolate->GetCurrentContext(), v8_str(v8_isolate, "42"))
                .FromJust());
      int a = CompileRun(v8_isolate, "a.length")
                  ->ToNumber(v8_isolate->GetCurrentContext())
                  .ToLocalChecked()
                  ->Int32Value(v8_isolate->GetCurrentContext())
                  .FromJust();
      CHECK_EQ(100001, a);
      int b = CompileRun(v8_isolate, "b.length")
                  ->ToNumber(v8_isolate->GetCurrentContext())
                  .ToLocalChecked()
                  ->Int32Value(v8_isolate->GetCurrentContext())
                  .FromJust();
      CHECK_EQ(100002, b);
    }
  }
  v8_isolate->Dispose();
  FreeCurrentEmbeddedBlob();
}

TEST_F(UninitializedSerializeTest, CustomSnapshotDataBlob1) {
  const char* source1 = "function f() { return 42; }";

  DisableEmbeddedBlobRefcounting();
  v8::StartupData data1 = CreateSnapshotDataBlob(source1);

  v8::Isolate::CreateParams params1;
  params1.snapshot_blob = &data1;
  params1.array_buffer_allocator = array_buffer_allocator();

  // Test-appropriate equivalent of v8::Isolate::New.
  v8::Isolate* isolate1 = TestSerializer::NewIsolate(params1);
  {
    v8::Isolate::Scope i_scope(isolate1);
    v8::HandleScope h_scope(isolate1);
    v8::Local<v8::Context> context = v8::Context::New(isolate1);
    v8::Context::Scope c_scope(context);
    v8::Maybe<int32_t> result =
        CompileRun(isolate1, "f()")->Int32Value(isolate1->GetCurrentContext());
    CHECK_EQ(42, result.FromJust());
    CHECK(CompileRun(isolate1, "this.g")->IsUndefined());
  }
  isolate1->Dispose();
  delete[] data1.data;  // We can dispose of the snapshot blob now.
  FreeCurrentEmbeddedBlob();
}

static void UnreachableCallback(const FunctionCallbackInfo<Value>& info) {
  UNREACHABLE();
}

TEST_F(UninitializedSerializeTest, CustomSnapshotDataBlobOverwriteGlobal) {
  const char* source1 = "function f() { return 42; }";

  DisableEmbeddedBlobRefcounting();
  v8::StartupData data1 = CreateSnapshotDataBlob(source1);

  v8::Isolate::CreateParams params1;
  params1.snapshot_blob = &data1;
  params1.array_buffer_allocator = array_buffer_allocator();

  // Test that the snapshot overwrites the object template when there are
  // duplicate global properties.
  v8::Isolate* isolate1 = TestSerializer::NewIsolate(params1);
  {
    v8::Isolate::Scope i_scope(isolate1);
    v8::HandleScope h_scope(isolate1);
    v8::Local<v8::ObjectTemplate> global_template =
        v8::ObjectTemplate::New(isolate1);
    global_template->Set(
        isolate1, "f",
        v8::FunctionTemplate::New(isolate1, UnreachableCallback));
    v8::Local<v8::Context> context =
        v8::Context::New(isolate1, nullptr, global_template);
    v8::Context::Scope c_scope(context);
    v8::Maybe<int32_t> result =
        CompileRun(isolate1, "f()")->Int32Value(isolate1->GetCurrentContext());
    CHECK_EQ(42, result.FromJust());
  }
  isolate1->Dispose();
  delete[] data1.data;  // We can dispose of the snapshot blob now.
  FreeCurrentEmbeddedBlob();
}

TEST_F(UninitializedSerializeTest, CustomSnapshotDataBlobDirectEval) {
  // The direct eval records f's ScopeInfo weakly in Script::infos(). The
  // reference must stay weak across snapshot serialization or calling f() again
  // after deserialization fails a CHECK.
  const char* source = "function f() { var x = 1; return eval('x + 1'); } f();";

  DisableEmbeddedBlobRefcounting();
  v8::StartupData data = CreateSnapshotDataBlobInternal(
      v8::SnapshotCreator::FunctionCodeHandling::kKeep, source);

  v8::Isolate::CreateParams params;
  params.snapshot_blob = &data;
  params.array_buffer_allocator = array_buffer_allocator();

  // Test-appropriate equivalent of v8::Isolate::New.
  v8::Isolate* isolate = TestSerializer::NewIsolate(params);
  {
    v8::Isolate::Scope i_scope(isolate);
    v8::HandleScope h_scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(isolate);
    v8::Context::Scope c_scope(context);
    ExpectInt32(isolate, "f()", 2);
  }
  isolate->Dispose();
  delete[] data.data;
  FreeCurrentEmbeddedBlob();
}

TEST_F(UninitializedSerializeTest,
       CustomSnapshotDataBlobStringNotInternalized) {
  const char* source1 =
      R"javascript(
      // String would be internalized if it came from a literal so create "AB"
      // via a function call.
      var global = String.fromCharCode(65, 66);
      function f() { return global; }
      )javascript";

  DisableEmbeddedBlobRefcounting();
  v8::StartupData data1 = CreateSnapshotDataBlob(source1);

  v8::Isolate::CreateParams params1;
  params1.snapshot_blob = &data1;
  params1.array_buffer_allocator = array_buffer_allocator();

  // Test-appropriate equivalent of v8::Isolate::New.
  v8::Isolate* isolate1 = TestSerializer::NewIsolate(params1);
  {
    v8::Isolate::Scope i_scope(isolate1);
    v8::HandleScope h_scope(isolate1);
    v8::Local<v8::Context> context = v8::Context::New(isolate1);
    v8::Context::Scope c_scope(context);
    v8::Local<v8::Value> result = CompileRun(isolate1, "f()").As<v8::Value>();
    CHECK(result->IsString());
    i::Tagged<i::String> str =
        *v8::Utils::OpenDirectHandle(*result.As<v8::String>());
    CHECK_EQ(std::string(str->ToCString().get()), "AB");
    CHECK(!IsInternalizedString(str));
    CHECK(!i::ReadOnlyHeap::Contains(str));
  }
  isolate1->Dispose();
  delete[] data1.data;  // We can dispose of the snapshot blob now.
  FreeCurrentEmbeddedBlob();
}

namespace {

void TestCustomSnapshotDataBlobWithIrregexpCode(
    v8::SnapshotCreator::FunctionCodeHandling function_code_handling) {
  const char* source =
      "var re1 = /\\/\\*[^*]*\\*+([^/*][^*]*\\*+)*\\//;\n"
      "function f() { return '/* a comment */'.search(re1); }\n"
      "function g() { return 'not a comment'.search(re1); }\n"
      "function h() { return '// this is a comment'.search(re1); }\n"
      "var re2 = /a/;\n"
      "function i() { return '/* a comment */'.search(re2); }\n"
      "f(); f(); g(); g(); h(); h(); i(); i();\n";

  DisableEmbeddedBlobRefcounting();
  v8::StartupData data1 =
      CreateSnapshotDataBlobInternal(function_code_handling, source);

  v8::Isolate::CreateParams params1;
  params1.snapshot_blob = &data1;
  params1.array_buffer_allocator = array_buffer_allocator();

  // Test-appropriate equivalent of v8::Isolate::New.
  v8::Isolate* isolate1 = TestSerializer::NewIsolate(params1);
  Isolate* i_isolate1 = reinterpret_cast<Isolate*>(isolate1);
  {
    v8::Isolate::Scope i_scope(isolate1);
    v8::HandleScope h_scope(isolate1);
    v8::Local<v8::Context> context = v8::Context::New(isolate1);
    v8::Context::Scope c_scope(context);
    {
      // Check that compiled irregexp code has been flushed prior to
      // serialization.
      i::DirectHandle<i::JSRegExp> re = Utils::OpenDirectHandle(
          *CompileRun(isolate1, "re1").As<v8::RegExp>());
      CHECK(!re->data(i_isolate1)->HasCompiledCode());
    }
    {
      v8::Maybe<int32_t> result =
          CompileRun(isolate1, "f()")
              ->Int32Value(isolate1->GetCurrentContext());
      CHECK_EQ(0, result.FromJust());
    }
    {
      v8::Maybe<int32_t> result =
          CompileRun(isolate1, "g()")
              ->Int32Value(isolate1->GetCurrentContext());
      CHECK_EQ(-1, result.FromJust());
    }
    {
      v8::Maybe<int32_t> result =
          CompileRun(isolate1, "h()")
              ->Int32Value(isolate1->GetCurrentContext());
      CHECK_EQ(-1, result.FromJust());
    }
    {
      // Check that ATOM regexp remains valid.
      i::DirectHandle<i::JSRegExp> re = Utils::OpenDirectHandle(
          *CompileRun(isolate1, "re2").As<v8::RegExp>());
      i::Tagged<i::RegExpData> data = re->data(i_isolate1);
      CHECK_EQ(data->type_tag(), RegExpData::Type::ATOM);
      CHECK(!data->HasCompiledCode());
    }
  }
  isolate1->Dispose();
  delete[] data1.data;  // We can dispose of the snapshot blob now.
  FreeCurrentEmbeddedBlob();
}

}  // namespace

TEST_F(UninitializedSerializeTest,
       CustomSnapshotDataBlobWithIrregexpCodeKeepCode) {
  TestCustomSnapshotDataBlobWithIrregexpCode(
      v8::SnapshotCreator::FunctionCodeHandling::kKeep);
}

TEST_F(UninitializedSerializeTest,
       CustomSnapshotDataBlobWithIrregexpCodeClearCode) {
  TestCustomSnapshotDataBlobWithIrregexpCode(
      v8::SnapshotCreator::FunctionCodeHandling::kClear);
}

TEST_F(UninitializedSerializeTest,
       TestCustomSnapshotDataBlobWithLargeObjectString) {
  if (V8_SINGLE_GENERATION_BOOL) {
    // The relevant strings are in-place internalized in this mode, and thus
    // never reach the codepath that allocates them in RO space. Skip the test.
    return;
  }

  FlagScope<bool> allow_natives_syntax(&i::v8_flags.allow_natives_syntax, true);
  std::stringstream ss;
  ss << "var short_onebyte_string = %InternalizeString('a'.repeat(128));"
     << std::endl
     << "var lo_onebyte_string = %InternalizeString('a'.repeat("
     << kMaxRegularHeapObjectSize << "));" << std::endl;
  ss << "var short_twobyte_string = "
        "%InternalizeString('\\u{1F600}'.repeat(128));"
     << std::endl
     << "var lo_twobyte_string = %InternalizeString('\\u{1F600}'.repeat("
     << kMaxRegularHeapObjectSize << "));" << std::endl;
  std::string src = ss.str();

  DisableEmbeddedBlobRefcounting();
  v8::StartupData data1 = CreateSnapshotDataBlob(src.c_str());

  v8::Isolate::CreateParams params1;
  params1.snapshot_blob = &data1;
  params1.array_buffer_allocator = array_buffer_allocator();

  // Test-appropriate equivalent of v8::Isolate::New.
  v8::Isolate* isolate1 = TestSerializer::NewIsolate(params1);
  {
    v8::Isolate::Scope i_scope(isolate1);
    v8::HandleScope h_scope(isolate1);
    v8::Local<v8::Context> context = v8::Context::New(isolate1);
    v8::Context::Scope c_scope(context);
    {
      // Short internalized strings go into RO space.
      i::DirectHandle<i::String> obj_handle = Utils::OpenDirectHandle(
          *CompileRun(isolate1, "short_onebyte_string").As<v8::String>());
      Tagged<String> obj = *obj_handle;
      CHECK(HeapLayout::InReadOnlySpace(obj));
    }
    {
      // Large objects (according to kMaxRegularHeapObjectSize) go into LO
      // spaces.
      i::DirectHandle<i::String> obj_handle = Utils::OpenDirectHandle(
          *CompileRun(isolate1, "lo_onebyte_string").As<v8::String>());
      Tagged<String> obj = *obj_handle;
      CHECK(TrustedHeapLayout::InAnyLargeSpace(obj));
    }
    {
      i::DirectHandle<i::String> obj_handle = Utils::OpenDirectHandle(
          *CompileRun(isolate1, "short_twobyte_string").As<v8::String>());
      Tagged<String> obj = *obj_handle;
      CHECK(StringShape{obj}.IsTwoByte());
      CHECK(HeapLayout::InReadOnlySpace(obj));
    }
    {
      i::DirectHandle<i::String> obj_handle = Utils::OpenDirectHandle(
          *CompileRun(isolate1, "lo_twobyte_string").As<v8::String>());
      Tagged<String> obj = *obj_handle;
      CHECK(StringShape{obj}.IsTwoByte());
      CHECK(TrustedHeapLayout::InAnyLargeSpace(obj));
    }
  }
  isolate1->Dispose();
  delete[] data1.data;  // We can dispose of the snapshot blob now.
  FreeCurrentEmbeddedBlob();
}

TEST_F(UninitializedSerializeTest, SnapshotChecksum) {
  const char* source1 = "function f() { return 42; }";

  DisableEmbeddedBlobRefcounting();
  v8::StartupData data1 = CreateSnapshotDataBlob(source1);
  CHECK(i::Snapshot::VerifyChecksum(&data1));
  const_cast<char*>(data1.data)[142] = data1.data[142] ^ 4;  // Flip a bit.
  CHECK(!i::Snapshot::VerifyChecksum(&data1));
  delete[] data1.data;  // We can dispose of the snapshot blob now.
  FreeCurrentEmbeddedBlob();
}

struct InternalFieldData {
  uint32_t data;
};

v8::StartupData SerializeInternalFields(v8::Local<v8::Object> holder, int index,
                                        void* data) {
  if (data == reinterpret_cast<void*>(2000)) {
    // Used for SnapshotCreatorTemplates test. We check that none of the fields
    // have been cleared yet.
    CHECK_NOT_NULL(
        holder->GetAlignedPointerFromInternalField(1, kInternalFieldDataTag));
  } else {
    CHECK_EQ(reinterpret_cast<void*>(2016), data);
  }
  if (index != 1) return {nullptr, 0};
  InternalFieldData* embedder_field = static_cast<InternalFieldData*>(
      holder->GetAlignedPointerFromInternalField(index, kInternalFieldDataTag));
  if (embedder_field == nullptr) return {nullptr, 0};
  int size = sizeof(*embedder_field);
  char* payload = new char[size];
  // We simply use memcpy to serialize the content.
  memcpy(payload, embedder_field, size);
  return {payload, size};
}

std::vector<InternalFieldData*> deserialized_data;

void DeserializeInternalFields(v8::Local<v8::Object> holder, int index,
                               v8::StartupData payload, void* data) {
  if (payload.raw_size == 0) {
    holder->SetAlignedPointerInInternalField(index, nullptr,
                                             kInternalFieldDataTag);
    return;
  }
  CHECK_EQ(reinterpret_cast<void*>(2017), data);
  InternalFieldData* embedder_field = new InternalFieldData{0};
  memcpy(embedder_field, payload.data, payload.raw_size);
  holder->SetAlignedPointerInInternalField(index, embedder_field,
                                           kInternalFieldDataTag);
  deserialized_data.push_back(embedder_field);
}

using Int32Expectations = std::vector<std::tuple<const char*, int32_t>>;

void TestInt32Expectations(v8::Isolate* isolate,
                           const Int32Expectations& expectations) {
  for (const auto& e : expectations) {
    ExpectInt32(isolate, std::get<0>(e), std::get<1>(e));
  }
}

struct SnapshotCreatorParams {
  explicit SnapshotCreatorParams(const intptr_t* external_references = nullptr,
                                 const StartupData* existing_blob = nullptr) {
    allocator.reset(ArrayBuffer::Allocator::NewDefaultAllocator());
    create_params.array_buffer_allocator = allocator.get();
    create_params.external_references = external_references;
    create_params.snapshot_blob = existing_blob;
  }

  std::unique_ptr<v8::ArrayBuffer::Allocator> allocator;
  v8::Isolate::CreateParams create_params;
};

void TypedArrayTestHelper(
    const char* code, const Int32Expectations& expectations,
    const char* code_to_run_after_restore = nullptr,
    const Int32Expectations& after_restore_expectations = Int32Expectations(),
    v8::ArrayBuffer::Allocator* allocator = nullptr) {
  FlagScope<bool> allow_natives_syntax(&i::v8_flags.allow_natives_syntax, true);
  DisableEmbeddedBlobRefcounting();
  v8::StartupData blob;
  {
    SnapshotCreatorParams testing_params;
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    {
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);

      CompileRun(isolate, code);
      TestInt32Expectations(isolate, expectations);
      creator.SetDefaultContext(
          context, v8::SerializeInternalFieldsCallback(
                       SerializeInternalFields, reinterpret_cast<void*>(2016)));
    }
    blob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
  }

  v8::Isolate::CreateParams create_params;
  create_params.snapshot_blob = &blob;
  create_params.array_buffer_allocator =
      allocator != nullptr ? allocator : array_buffer_allocator();
  v8::Isolate* isolate = TestSerializer::NewIsolate(create_params);
  {
    v8::Isolate::Scope i_scope(isolate);
    v8::HandleScope h_scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(
        isolate, nullptr, v8::MaybeLocal<v8::ObjectTemplate>(),
        v8::MaybeLocal<v8::Value>(),
        v8::DeserializeInternalFieldsCallback(DeserializeInternalFields,
                                              reinterpret_cast<void*>(2017)));
    CHECK(deserialized_data.empty());  // We do not expect any embedder data.
    v8::Context::Scope c_scope(context);
    TestInt32Expectations(isolate, expectations);
    if (code_to_run_after_restore) {
      CompileRun(isolate, code_to_run_after_restore);
    }
    TestInt32Expectations(isolate, after_restore_expectations);
  }
  isolate->Dispose();
  delete[] blob.data;  // We can dispose of the snapshot blob now.
  FreeCurrentEmbeddedBlob();
}

TEST_F(UninitializedSerializeTest,
       CustomSnapshotDataBlobWithOffHeapTypedArray) {
  const char* code =
      "var x = new Uint8Array(128);"
      "x[0] = 12;"
      "var arr = new Array(17);"
      "arr[1] = 24;"
      "var y = new Uint32Array(arr);"
      "var buffer = new ArrayBuffer(128);"
      "var z = new Int16Array(buffer);"
      "z[0] = 48;";
  Int32Expectations expectations = {std::make_tuple("x[0]", 12),
                                    std::make_tuple("y[1]", 24),
                                    std::make_tuple("z[0]", 48)};

  TypedArrayTestHelper(code, expectations);
}

TEST_F(UninitializedSerializeTest,
       CustomSnapshotDataBlobWithEmptyOffHeapTypedArray) {
  // Empty off-heap backing stores are serialized: those of typed arrays over
  // empty buffers, and those of resizable buffers of length zero.
  const char* code =
      "var x = new Uint8Array(new ArrayBuffer(0));"
      "var r = new ArrayBuffer(0, {maxByteLength: 16});"
      "var z = new Uint8Array(r);"
      "var y = new Uint8Array(new ArrayBuffer(4));"
      "y[0] = 7;";
  Int32Expectations expectations = {
      std::make_tuple("x.length", 0), std::make_tuple("x.buffer.byteLength", 0),
      std::make_tuple("z.length", 0), std::make_tuple("r.maxByteLength", 16),
      std::make_tuple("y[0]", 7)};
  const char* code_to_run_after_restore = "r.resize(8); z[7] = 9;";
  Int32Expectations after_restore_expectations = {
      std::make_tuple("z.length", 8), std::make_tuple("z[7]", 9)};

  TypedArrayTestHelper(code, expectations, code_to_run_after_restore,
                       after_restore_expectations);
}

TEST_F(UninitializedSerializeTest,
       CustomSnapshotDataBlobWithDeferredOffHeapTypedArray) {
  Int32Expectations expectations = {std::make_tuple("restoredBytes[0]", 12),
                                    std::make_tuple("restoredBytes[4095]", 48)};
  v8::StartupData blob;
  DisableEmbeddedBlobRefcounting();
  {
    SnapshotCreatorParams testing_params;
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    {
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);

      v8::Local<v8::ArrayBuffer> buffer = v8::ArrayBuffer::New(isolate, 4096);
      v8::Local<v8::Uint8Array> bytes = v8::Uint8Array::New(buffer, 0, 4096);
      CHECK(bytes->Set(context, 0, v8::Integer::New(isolate, 12)).FromJust());
      CHECK(
          bytes->Set(context, 4095, v8::Integer::New(isolate, 48)).FromJust());

      v8::Local<v8::ObjectTemplate> holder_template =
          v8::ObjectTemplate::New(isolate);
      holder_template->SetInternalFieldCount(2);
      v8::Local<v8::Object> holder =
          holder_template->NewInstance(context).ToLocalChecked();
      holder->SetInternalField(0, bytes);
      holder->SetAlignedPointerInInternalField(1, nullptr,
                                               kInternalFieldDataTag);
      CHECK(context->Global()
                ->Set(context,
                      v8::String::NewFromUtf8Literal(isolate, "holder"), holder)
                .FromJust());
      CHECK(context->Global()
                ->Set(context,
                      v8::String::NewFromUtf8Literal(isolate, "restoredBytes"),
                      bytes)
                .FromJust());

      CompileRun(isolate,
                 "var root = (() => {"
                 "  let node = holder;"
                 "  for (let i = 0; i < 124; ++i) {"
                 "    node = { next: node };"
                 "  }"
                 "  return node;"
                 "})();"
                 "delete globalThis.holder;");
      TestInt32Expectations(isolate, expectations);
      CompileRun(isolate, "delete globalThis.restoredBytes;");
      creator.SetDefaultContext(
          context, v8::SerializeInternalFieldsCallback(
                       SerializeInternalFields, reinterpret_cast<void*>(2016)));
    }
    blob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
  }

  v8::Isolate::CreateParams create_params;
  create_params.snapshot_blob = &blob;
  create_params.array_buffer_allocator = array_buffer_allocator();
  v8::Isolate* isolate = TestSerializer::NewIsolate(create_params);
  {
    v8::Isolate::Scope i_scope(isolate);
    v8::HandleScope h_scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(
        isolate, nullptr, v8::MaybeLocal<v8::ObjectTemplate>(),
        v8::MaybeLocal<v8::Value>(),
        v8::DeserializeInternalFieldsCallback(DeserializeInternalFields,
                                              reinterpret_cast<void*>(2017)));
    v8::Context::Scope c_scope(context);

    v8::Local<v8::Value> root_value =
        context->Global()
            ->Get(context, v8::String::NewFromUtf8Literal(isolate, "root"))
            .ToLocalChecked();
    v8::Local<v8::Object> current = root_value.As<v8::Object>();
    v8::Local<v8::String> next =
        v8::String::NewFromUtf8Literal(isolate, "next");
    for (int i = 0; i < 124; ++i) {
      current = current->Get(context, next).ToLocalChecked().As<v8::Object>();
    }
    v8::Local<v8::Value> restored_bytes =
        current->GetInternalField(0).As<v8::Value>();
    CHECK(restored_bytes->IsUint8Array());
    CHECK(context->Global()
              ->Set(context,
                    v8::String::NewFromUtf8Literal(isolate, "restoredBytes"),
                    restored_bytes)
              .FromJust());
    TestInt32Expectations(isolate, expectations);
  }
  isolate->Dispose();
  delete[] blob.data;
  FreeCurrentEmbeddedBlob();
}

TEST_F(UninitializedSerializeTest, CustomSnapshotDataBlobSharedArrayBuffer) {
  const char* code =
      "var x = new Int32Array([12, 24, 48, 96]);"
      "var y = new Uint8Array(x.buffer)";
  Int32Expectations expectations = {
      std::make_tuple("x[0]", 12), std::make_tuple("x[1]", 24),
#if !V8_TARGET_BIG_ENDIAN
      std::make_tuple("y[0]", 12), std::make_tuple("y[1]", 0),
      std::make_tuple("y[2]", 0),  std::make_tuple("y[3]", 0),
      std::make_tuple("y[4]", 24)
#else
      std::make_tuple("y[3]", 12), std::make_tuple("y[2]", 0),
      std::make_tuple("y[1]", 0),  std::make_tuple("y[0]", 0),
      std::make_tuple("y[7]", 24)
#endif
  };

  TypedArrayTestHelper(code, expectations);
}

TEST_F(UninitializedSerializeTest,
       CustomSnapshotDataBlobArrayBufferWithOffset) {
  const char* code =
      "var x = new Int32Array([12, 24, 48, 96]);"
      "var y = new Int32Array(x.buffer, 4, 2)";
  Int32Expectations expectations = {
      std::make_tuple("x[1]", 24),
      std::make_tuple("x[2]", 48),
      std::make_tuple("y[0]", 24),
      std::make_tuple("y[1]", 48),
  };

  // Verify that the typed arrays use the same buffer (not independent copies).
  const char* code_to_run_after_restore = "x[2] = 57; y[0] = 42;";
  Int32Expectations after_restore_expectations = {
      std::make_tuple("x[1]", 42),
      std::make_tuple("y[1]", 57),
  };

  TypedArrayTestHelper(code, expectations, code_to_run_after_restore,
                       after_restore_expectations);
}

TEST_F(UninitializedSerializeTest, CustomSnapshotDataBlobDataView) {
  const char* code =
      "var x = new Int8Array([1, 2, 3, 4]);"
      "var v = new DataView(x.buffer)";
  Int32Expectations expectations = {std::make_tuple("v.getInt8(0)", 1),
                                    std::make_tuple("v.getInt8(1)", 2),
                                    std::make_tuple("v.getInt16(0)", 258),
                                    std::make_tuple("v.getInt16(1)", 515)};

  TypedArrayTestHelper(code, expectations);
}

namespace {
class AlternatingArrayBufferAllocator : public v8::ArrayBuffer::Allocator {
 public:
  AlternatingArrayBufferAllocator()
      : allocation_fails_(false),
        allocator_(v8::ArrayBuffer::Allocator::NewDefaultAllocator()) {}
  ~AlternatingArrayBufferAllocator() { delete allocator_; }
  void* Allocate(size_t length) override {
    allocation_fails_ = !allocation_fails_;
    if (allocation_fails_) return nullptr;
    return allocator_->Allocate(length);
  }

  void* AllocateUninitialized(size_t length) override {
    return this->Allocate(length);
  }

  void Free(void* data, size_t size) override { allocator_->Free(data, size); }

 private:
  bool allocation_fails_;
  v8::ArrayBuffer::Allocator* allocator_;
};
}  // anonymous namespace

TEST_F(UninitializedSerializeTest, CustomSnapshotManyArrayBuffers) {
  const char* code =
      "var buffers = [];"
      "for (let i = 0; i < 70; i++) buffers.push(new Uint8Array(1000));";
  Int32Expectations expectations = {std::make_tuple("buffers.length", 70)};
  std::unique_ptr<v8::ArrayBuffer::Allocator> allocator(
      new AlternatingArrayBufferAllocator());
  TypedArrayTestHelper(code, expectations, nullptr, Int32Expectations(),
                       allocator.get());
}

TEST_F(UninitializedSerializeTest, CustomSnapshotDataBlobDetachedArrayBuffer) {
  const char* code =
      "var x = new Int16Array([12, 24, 48]);"
      "%ArrayBufferDetach(x.buffer);";
  Int32Expectations expectations = {std::make_tuple("x.buffer.byteLength", 0),
                                    std::make_tuple("x.length", 0)};

  FlagScope<bool> allow_natives_syntax(&i::v8_flags.allow_natives_syntax, true);
  DisableEmbeddedBlobRefcounting();
  v8::StartupData blob;
  {
    SnapshotCreatorParams testing_params;
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    {
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);

      CompileRun(isolate, code);
      TestInt32Expectations(isolate, expectations);
      creator.SetDefaultContext(
          context, v8::SerializeInternalFieldsCallback(
                       SerializeInternalFields, reinterpret_cast<void*>(2016)));
    }
    blob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
  }

  v8::Isolate::CreateParams create_params;
  create_params.snapshot_blob = &blob;
  create_params.array_buffer_allocator = array_buffer_allocator();
  v8::Isolate* isolate = TestSerializer::NewIsolate(create_params);
  {
    v8::Isolate::Scope i_scope(isolate);
    v8::HandleScope h_scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(
        isolate, nullptr, v8::MaybeLocal<v8::ObjectTemplate>(),
        v8::MaybeLocal<v8::Value>(),
        v8::DeserializeInternalFieldsCallback(DeserializeInternalFields,
                                              reinterpret_cast<void*>(2017)));
    v8::Context::Scope c_scope(context);
    TestInt32Expectations(isolate, expectations);

    v8::Local<v8::Value> x = CompileRun(isolate, "x");
    CHECK(x->IsTypedArray());
    i::DirectHandle<i::JSTypedArray> array =
        i::Cast<i::JSTypedArray>(v8::Utils::OpenDirectHandle(*x));
    CHECK(array->WasDetached());
  }
  isolate->Dispose();
  delete[] blob.data;  // We can dispose of the snapshot blob now.
  FreeCurrentEmbeddedBlob();
}

TEST_F(UninitializedSerializeTest,
       CustomSnapshotDataBlobArrayBufferPreservesMetadata) {
  DisableEmbeddedBlobRefcounting();
  v8::StartupData blob;
  {
    SnapshotCreatorParams testing_params;
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    {
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);

      v8::Local<v8::ArrayBuffer> ab = v8::ArrayBuffer::New(isolate, 16);
      ab->SetDetachKey(v8_str(isolate, "secret"));
      if constexpr (v8::ArrayBuffer::kEmbedderFieldCount > 0) {
        ab->SetInternalField(0, v8_str(isolate, "embedder"));
      }
      CHECK(context->Global()
                ->Set(context, v8_str(isolate, "ab_with_key"), ab)
                .FromJust());

      i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);

      v8::Local<v8::ArrayBuffer> immutable_ab =
          v8::ArrayBuffer::New(isolate, 16);
      i::Cast<i::JSArrayBuffer>(v8::Utils::OpenDirectHandle(*immutable_ab))
          ->MakeImmutable(i_isolate);
      CHECK(context->Global()
                ->Set(context, v8_str(isolate, "immutable_ab"), immutable_ab)
                .FromJust());

      v8::Local<v8::ArrayBuffer> non_detachable_ab =
          v8::ArrayBuffer::New(isolate, 16);
      i::Cast<i::JSArrayBuffer>(v8::Utils::OpenDirectHandle(*non_detachable_ab))
          ->set_is_detachable(false);
      CHECK(context->Global()
                ->Set(context, v8_str(isolate, "non_detachable_ab"),
                      non_detachable_ab)
                .FromJust());

      v8::Local<v8::ArrayBuffer> immutable_view_ab =
          v8::ArrayBuffer::New(isolate, 16);
      v8::Local<v8::Uint8Array> immutable_view_only =
          v8::Uint8Array::New(immutable_view_ab, 0, 16);
      static_cast<uint8_t*>(immutable_view_ab->GetBackingStore()->Data())[0] =
          13;
      i::Cast<i::JSArrayBuffer>(v8::Utils::OpenDirectHandle(*immutable_view_ab))
          ->MakeImmutable(i_isolate);
      CHECK(context->Global()
                ->Set(context, v8_str(isolate, "immutable_view_only"),
                      immutable_view_only)
                .FromJust());

      v8::Local<v8::SharedArrayBuffer> sab_only =
          v8::SharedArrayBuffer::New(isolate, 16);
      v8::Local<v8::Uint8Array> sab_view_only =
          v8::Uint8Array::New(sab_only, 0, 16);
      CHECK(context->Global()
                ->Set(context, v8_str(isolate, "sab_view_only"), sab_view_only)
                .FromJust());

      v8::Local<v8::SharedArrayBuffer> sab =
          v8::SharedArrayBuffer::New(isolate, 16);
      v8::Local<v8::Uint8Array> sab_view = v8::Uint8Array::New(sab, 0, 16);
      CHECK(context->Global()
                ->Set(context, v8_str(isolate, "sab"), sab)
                .FromJust());
      CHECK(context->Global()
                ->Set(context, v8_str(isolate, "sab_view"), sab_view)
                .FromJust());

      size_t page_size = i::AllocatePageSize();
      CHECK_LE(32u, page_size);
      std::unique_ptr<i::BackingStore> gsab_bs =
          i::BackingStore::TryAllocateAndPartiallyCommitMemory(
              i_isolate, 16, 32, page_size, 1, 1, i::WasmMemoryFlag::kNotWasm,
              i::SharedFlag{true});
      CHECK_NOT_NULL(gsab_bs);
      v8::Local<v8::SharedArrayBuffer> gsab = v8::Utils::ToLocalShared(
          i_isolate->factory()->NewJSSharedArrayBuffer(std::move(gsab_bs)));
      CHECK(context->Global()
                ->Set(context, v8_str(isolate, "gsab"), gsab)
                .FromJust());

      CompileRun(isolate,
                 "sab_view[0] = 42;"
                 "sab_view_only[0] = 99;"
                 "var gsab_view = new Uint8Array(gsab);"
                 "gsab_view[0] = 7;");

      creator.SetDefaultContext(
          context, v8::SerializeInternalFieldsCallback(
                       SerializeInternalFields, reinterpret_cast<void*>(2016)));
    }
    blob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
  }

  v8::Isolate::CreateParams create_params;
  create_params.snapshot_blob = &blob;
  create_params.array_buffer_allocator = array_buffer_allocator();
  v8::Isolate* isolate = TestSerializer::NewIsolate(create_params);
  {
    v8::Isolate::Scope i_scope(isolate);
    v8::HandleScope h_scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(
        isolate, nullptr, v8::MaybeLocal<v8::ObjectTemplate>(),
        v8::MaybeLocal<v8::Value>(),
        v8::DeserializeInternalFieldsCallback(DeserializeInternalFields,
                                              reinterpret_cast<void*>(2017)));
    v8::Context::Scope c_scope(context);

    v8::Local<v8::Value> ab_val =
        context->Global()
            ->Get(context, v8_str(isolate, "ab_with_key"))
            .ToLocalChecked();
    CHECK(ab_val->IsArrayBuffer());
    v8::Local<v8::ArrayBuffer> ab = ab_val.As<v8::ArrayBuffer>();
    if constexpr (v8::ArrayBuffer::kEmbedderFieldCount > 0) {
      EXPECT_TRUE(ab->GetInternalField(0).As<v8::Value>()->StrictEquals(
          v8_str(isolate, "embedder")));
    }
    {
      v8::TryCatch try_catch(isolate);
      EXPECT_TRUE(ab->Detach(v8::Local<v8::Value>()).IsNothing());
      EXPECT_TRUE(try_catch.HasCaught());
    }
    EXPECT_FALSE(ab->WasDetached());
    EXPECT_TRUE(ab->Detach(v8_str(isolate, "secret")).FromMaybe(false));
    EXPECT_TRUE(ab->WasDetached());

    v8::Local<v8::Value> imm_val =
        context->Global()
            ->Get(context, v8_str(isolate, "immutable_ab"))
            .ToLocalChecked();
    CHECK(imm_val->IsArrayBuffer());
    v8::Local<v8::ArrayBuffer> imm_ab = imm_val.As<v8::ArrayBuffer>();
    EXPECT_TRUE(imm_ab->IsImmutable());
    EXPECT_FALSE(imm_ab->IsDetachable());
    EXPECT_TRUE(imm_ab->GetBackingStore()->IsImmutable());
    {
      v8::TryCatch try_catch(isolate);
      EXPECT_TRUE(
          CompileRun(isolate, context, "immutable_ab.transfer()").IsEmpty());
      EXPECT_TRUE(try_catch.HasCaught());
    }

    v8::Local<v8::Value> non_detachable_val =
        context->Global()
            ->Get(context, v8_str(isolate, "non_detachable_ab"))
            .ToLocalChecked();
    CHECK(non_detachable_val->IsArrayBuffer());
    v8::Local<v8::ArrayBuffer> non_detachable_ab =
        non_detachable_val.As<v8::ArrayBuffer>();
    EXPECT_FALSE(non_detachable_ab->IsShared());
    EXPECT_FALSE(non_detachable_ab->IsImmutable());
    EXPECT_FALSE(non_detachable_ab->IsDetachable());
    {
      v8::TryCatch try_catch(isolate);
      EXPECT_TRUE(CompileRun(isolate, context, "non_detachable_ab.transfer()")
                      .IsEmpty());
      EXPECT_TRUE(try_catch.HasCaught());
    }

    v8::Local<v8::Value> imm_view_val =
        context->Global()
            ->Get(context, v8_str(isolate, "immutable_view_only"))
            .ToLocalChecked();
    CHECK(imm_view_val->IsUint8Array());
    v8::Local<v8::ArrayBufferBase> imm_view_buf =
        imm_view_val.As<v8::Uint8Array>()->GetBuffer();
    EXPECT_TRUE(imm_view_buf->IsImmutable());
    EXPECT_FALSE(imm_view_buf->IsShared());
    EXPECT_FALSE(imm_view_buf->IsDetachable());
    EXPECT_TRUE(imm_view_buf->GetBackingStore()->IsImmutable());
    EXPECT_EQ(13, CompileRun(isolate, "immutable_view_only[0]")
                      ->Int32Value(context)
                      .FromJust());

    v8::Local<v8::Value> sab_view_val =
        context->Global()
            ->Get(context, v8_str(isolate, "sab_view_only"))
            .ToLocalChecked();
    CHECK(sab_view_val->IsUint8Array());
    v8::Local<v8::ArrayBufferBase> sab_view_buf =
        sab_view_val.As<v8::Uint8Array>()->GetBuffer();
    EXPECT_TRUE(sab_view_buf->IsShared());
    EXPECT_FALSE(sab_view_buf->IsImmutable());
    EXPECT_FALSE(sab_view_buf->IsDetachable());
    EXPECT_TRUE(sab_view_buf->GetBackingStore()->IsShared());
    EXPECT_EQ(99, CompileRun(isolate, "sab_view_only[0]")
                      ->Int32Value(context)
                      .FromJust());

    v8::Local<v8::Value> sab_val = context->Global()
                                       ->Get(context, v8_str(isolate, "sab"))
                                       .ToLocalChecked();
    CHECK(sab_val->IsSharedArrayBuffer());
    v8::Local<v8::SharedArrayBuffer> sab = sab_val.As<v8::SharedArrayBuffer>();
    EXPECT_TRUE(sab->IsShared());
    EXPECT_FALSE(sab->IsDetachable());
    EXPECT_TRUE(sab->GetBackingStore()->IsShared());
    {
      v8::TryCatch try_catch(isolate);
      EXPECT_TRUE(CompileRun(isolate, context,
                             "ArrayBuffer.prototype.transfer.call(sab)")
                      .IsEmpty());
      EXPECT_TRUE(try_catch.HasCaught());
    }
    EXPECT_EQ(
        42, CompileRun(isolate, "sab_view[0]")->Int32Value(context).FromJust());

    v8::Local<v8::Value> gsab_val = context->Global()
                                        ->Get(context, v8_str(isolate, "gsab"))
                                        .ToLocalChecked();
    CHECK(gsab_val->IsSharedArrayBuffer());
    v8::Local<v8::SharedArrayBuffer> gsab =
        gsab_val.As<v8::SharedArrayBuffer>();
    EXPECT_TRUE(gsab->IsShared());
    EXPECT_TRUE(gsab->IsResizableByUserJavaScript());
    EXPECT_FALSE(gsab->IsDetachable());
    EXPECT_TRUE(gsab->GetBackingStore()->IsShared());
    EXPECT_TRUE(gsab->GetBackingStore()->IsResizableByUserJavaScript());
    EXPECT_EQ(
        7, CompileRun(isolate, "gsab_view[0]")->Int32Value(context).FromJust());
    CompileRun(isolate, "gsab.grow(24);");
    EXPECT_EQ(
        24,
        CompileRun(isolate, "gsab.byteLength")->Int32Value(context).FromJust());
    EXPECT_EQ(24, CompileRun(isolate, "gsab_view.length")
                      ->Int32Value(context)
                      .FromJust());
  }
  isolate->Dispose();
  delete[] blob.data;
  FreeCurrentEmbeddedBlob();
}

i::DirectHandle<i::JSArrayBuffer> GetBufferFromTypedArray(
    v8::Isolate* isolate, v8::Local<v8::Value> typed_array) {
  CHECK(typed_array->IsTypedArray());

  i::DirectHandle<i::JSArrayBufferView> view =
      i::Cast<i::JSArrayBufferView>(v8::Utils::OpenDirectHandle(*typed_array));

  return i::direct_handle(i::Cast<i::JSArrayBuffer>(view->buffer()),
                          reinterpret_cast<i::Isolate*>(isolate));
}

TEST_F(UninitializedSerializeTest,
       CustomSnapshotDataBlobOnOrOffHeapTypedArray) {
  const char* code =
      "var x = new Uint8Array(8);"
      "x[0] = 12;"
      "x[7] = 24;"
      "var y = new Int16Array([12, 24, 48]);"
      "var z = new Int32Array(64);"
      "z[0] = 96;";
  Int32Expectations expectations = {
      std::make_tuple("x[0]", 12), std::make_tuple("x[7]", 24),
      std::make_tuple("y[2]", 48), std::make_tuple("z[0]", 96)};

  FlagScope<bool> allow_natives_syntax(&i::v8_flags.allow_natives_syntax, true);
  DisableEmbeddedBlobRefcounting();
  v8::StartupData blob;
  {
    SnapshotCreatorParams testing_params;
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    {
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);

      CompileRun(isolate, code);
      TestInt32Expectations(isolate, expectations);
      i::DirectHandle<i::JSArrayBuffer> buffer =
          GetBufferFromTypedArray(isolate, CompileRun(isolate, "x"));
      // The resulting buffer should be on-heap.
      CHECK(buffer->IsEmpty());
      creator.SetDefaultContext(
          context, v8::SerializeInternalFieldsCallback(
                       SerializeInternalFields, reinterpret_cast<void*>(2016)));
    }
    blob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
  }

  v8::Isolate::CreateParams create_params;
  create_params.snapshot_blob = &blob;
  create_params.array_buffer_allocator = array_buffer_allocator();
  v8::Isolate* isolate = TestSerializer::NewIsolate(create_params);
  {
    v8::Isolate::Scope i_scope(isolate);
    v8::HandleScope h_scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(
        isolate, nullptr, v8::MaybeLocal<v8::ObjectTemplate>(),
        v8::MaybeLocal<v8::Value>(),
        v8::DeserializeInternalFieldsCallback(DeserializeInternalFields,
                                              reinterpret_cast<void*>(2017)));
    v8::Context::Scope c_scope(context);
    TestInt32Expectations(isolate, expectations);

    i::DirectHandle<i::JSArrayBuffer> buffer =
        GetBufferFromTypedArray(isolate, CompileRun(isolate, "x"));
    // The resulting buffer should be on-heap.
    CHECK(buffer->IsEmpty());

    buffer = GetBufferFromTypedArray(isolate, CompileRun(isolate, "y"));
    CHECK(buffer->IsEmpty());

    buffer = GetBufferFromTypedArray(isolate, CompileRun(isolate, "z"));
    // The resulting buffer should be off-heap.
    CHECK(!buffer->IsEmpty());
  }
  isolate->Dispose();
  delete[] blob.data;  // We can dispose of the snapshot blob now.
  FreeCurrentEmbeddedBlob();
}

TEST_F(UninitializedSerializeTest,
       CustomSnapshotDataBlobTypedArrayNoEmbedderFieldCallback) {
  const char* code = "var x = new Uint8Array(8);";
  FlagScope<bool> allow_natives_syntax(&i::v8_flags.allow_natives_syntax, true);
  DisableEmbeddedBlobRefcounting();
  v8::StartupData blob;
  {
    SnapshotCreatorParams testing_params;
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    {
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);

      CompileRun(isolate, code);
      creator.SetDefaultContext(context, v8::SerializeInternalFieldsCallback());
    }
    blob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
  }

  v8::Isolate::CreateParams create_params;
  create_params.snapshot_blob = &blob;
  create_params.array_buffer_allocator = array_buffer_allocator();
  v8::Isolate* isolate = TestSerializer::NewIsolate(create_params);
  {
    v8::Isolate::Scope i_scope(isolate);
    v8::HandleScope h_scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(
        isolate, nullptr, v8::MaybeLocal<v8::ObjectTemplate>(),
        v8::MaybeLocal<v8::Value>(), v8::DeserializeInternalFieldsCallback());
    v8::Context::Scope c_scope(context);
  }
  isolate->Dispose();
  delete[] blob.data;  // We can dispose of the snapshot blob now.
  FreeCurrentEmbeddedBlob();
}

TEST_F(UninitializedSerializeTest, CustomSnapshotDataBlob2) {
  const char* source2 =
      "function f() { return g() * 2; }"
      "function g() { return 43; }"
      "/./.test('a')";

  DisableEmbeddedBlobRefcounting();
  v8::StartupData data2 = CreateSnapshotDataBlob(source2);

  v8::Isolate::CreateParams params2;
  params2.snapshot_blob = &data2;
  params2.array_buffer_allocator = array_buffer_allocator();
  // Test-appropriate equivalent of v8::Isolate::New.
  v8::Isolate* isolate2 = TestSerializer::NewIsolate(params2);
  {
    v8::Isolate::Scope i_scope(isolate2);
    v8::HandleScope h_scope(isolate2);
    v8::Local<v8::Context> context = v8::Context::New(isolate2);
    v8::Context::Scope c_scope(context);
    v8::Maybe<int32_t> result =
        CompileRun(isolate2, "f()")->Int32Value(isolate2->GetCurrentContext());
    CHECK_EQ(86, result.FromJust());
    result =
        CompileRun(isolate2, "g()")->Int32Value(isolate2->GetCurrentContext());
    CHECK_EQ(43, result.FromJust());
  }
  isolate2->Dispose();
  delete[] data2.data;  // We can dispose of the snapshot blob now.
  FreeCurrentEmbeddedBlob();
}

static void SerializationFunctionTemplate(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  CHECK(i::ValidateCallbackInfo(info));
  info.GetReturnValue().Set(info[0]);
}

TEST_F(UninitializedSerializeTest,
       CustomSnapshotDataBlobOutdatedContextWithOverflow) {
  const char* source1 =
      "var o = {};"
      "(function() {"
      "  function f1(x) { return f2(x) instanceof Array; }"
      "  function f2(x) { return foo.bar(x); }"
      "  o.a = f2.bind(null);"
      "  o.b = 1;"
      "  o.c = 2;"
      "  o.d = 3;"
      "  o.e = 4;"
      "})();\n";

  const char* source2 = "o.a(42)";

  DisableEmbeddedBlobRefcounting();
  v8::StartupData data = CreateSnapshotDataBlob(source1);

  v8::Isolate::CreateParams params;
  params.snapshot_blob = &data;
  params.array_buffer_allocator = array_buffer_allocator();

  // Test-appropriate equivalent of v8::Isolate::New.
  v8::Isolate* isolate = TestSerializer::NewIsolate(params);
  {
    v8::Isolate::Scope i_scope(isolate);
    v8::HandleScope h_scope(isolate);

    v8::Local<v8::ObjectTemplate> global = v8::ObjectTemplate::New(isolate);
    v8::Local<v8::ObjectTemplate> property = v8::ObjectTemplate::New(isolate);
    v8::Local<v8::FunctionTemplate> function =
        v8::FunctionTemplate::New(isolate, SerializationFunctionTemplate);
    property->Set(isolate, "bar", function);
    global->Set(isolate, "foo", property);

    v8::Local<v8::Context> context = v8::Context::New(isolate, nullptr, global);
    v8::Context::Scope c_scope(context);
    v8::Local<v8::Value> result = CompileRun(isolate, source2);
    v8::Maybe<bool> compare =
        v8_str(isolate, "42")->Equals(isolate->GetCurrentContext(), result);
    CHECK(compare.FromJust());
  }
  isolate->Dispose();
  delete[] data.data;  // We can dispose of the snapshot blob now.
  FreeCurrentEmbeddedBlob();
}

TEST_F(UninitializedSerializeTest, CustomSnapshotDataBlobWithLocker) {
  DisableEmbeddedBlobRefcounting();
  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = array_buffer_allocator();
  v8::Isolate* isolate0 = v8::Isolate::New(create_params);
  {
    v8::Locker locker(isolate0);
    v8::Isolate::Scope i_scope(isolate0);
    v8::HandleScope h_scope(isolate0);
    v8::Local<v8::Context> context = v8::Context::New(isolate0);
    v8::Context::Scope c_scope(context);
    v8::Maybe<int32_t> result = CompileRun(isolate0, "Math.cos(0)")
                                    ->Int32Value(isolate0->GetCurrentContext());
    CHECK_EQ(1, result.FromJust());
  }
  isolate0->Dispose();

  const char* source1 = "function f() { return 42; }";

  DisableEmbeddedBlobRefcounting();
  v8::StartupData data1 = CreateSnapshotDataBlob(source1);

  v8::Isolate::CreateParams params1;
  params1.snapshot_blob = &data1;
  params1.array_buffer_allocator = array_buffer_allocator();
  // Test-appropriate equivalent of v8::Isolate::New.
  v8::Isolate* isolate1 = TestSerializer::NewIsolate(params1);
  {
    v8::Locker locker(isolate1);
    v8::Isolate::Scope i_scope(isolate1);
    v8::HandleScope h_scope(isolate1);
    v8::Local<v8::Context> context = v8::Context::New(isolate1);
    v8::Context::Scope c_scope(context);
    v8::Maybe<int32_t> result =
        CompileRun(isolate1, "f()")->Int32Value(context);
    CHECK_EQ(42, result.FromJust());
  }
  isolate1->Dispose();
  delete[] data1.data;  // We can dispose of the snapshot blob now.
  FreeCurrentEmbeddedBlob();
}

TEST_F(UninitializedSerializeTest, CustomSnapshotDataBlobStackOverflow) {
  const char* source =
      "var a = [0];"
      "var b = a;"
      "for (var i = 0; i < 10000; i++) {"
      "  var c = [i];"
      "  b.push(c);"
      "  b.push(c);"
      "  b = c;"
      "}";

  DisableEmbeddedBlobRefcounting();
  v8::StartupData data = CreateSnapshotDataBlob(source);

  v8::Isolate::CreateParams params;
  params.snapshot_blob = &data;
  params.array_buffer_allocator = array_buffer_allocator();

  // Test-appropriate equivalent of v8::Isolate::New.
  v8::Isolate* isolate = TestSerializer::NewIsolate(params);
  {
    v8::Isolate::Scope i_scope(isolate);
    v8::HandleScope h_scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(isolate);
    v8::Context::Scope c_scope(context);
    const char* test =
        "var sum = 0;"
        "while (a) {"
        "  sum += a[0];"
        "  a = a[1];"
        "}"
        "sum";
    v8::Maybe<int32_t> result =
        CompileRun(isolate, test)->Int32Value(isolate->GetCurrentContext());
    CHECK_EQ(9999 * 5000, result.FromJust());
  }
  isolate->Dispose();
  delete[] data.data;  // We can dispose of the snapshot blob now.
  FreeCurrentEmbeddedBlob();
}

bool IsCompiled(v8::Isolate* isolate, const char* name) {
  return i::Cast<i::JSFunction>(
             v8::Utils::OpenDirectHandle(*CompileRun(isolate, name)))
      ->shared()
      ->is_compiled();
}

TEST_F(UninitializedSerializeTest, SnapshotDataBlobWithWarmup) {
  const char* warmup = "Math.abs(1); Math.random = 1;";

  DisableEmbeddedBlobRefcounting();
  v8::StartupData cold = CreateSnapshotDataBlob(nullptr);
  v8::StartupData warm = WarmUpSnapshotDataBlobInternal(cold, warmup);
  delete[] cold.data;

  v8::Isolate::CreateParams params;
  params.snapshot_blob = &warm;
  params.array_buffer_allocator = array_buffer_allocator();

  // Test-appropriate equivalent of v8::Isolate::New.
  v8::Isolate* isolate = TestSerializer::NewIsolate(params);
  {
    v8::Isolate::Scope i_scope(isolate);
    v8::HandleScope h_scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(isolate);
    v8::Context::Scope c_scope(context);
    // Running the warmup script has effect on whether functions are
    // pre-compiled, but does not pollute the context.
    CHECK(IsCompiled(isolate, "Math.abs"));
    CHECK(IsCompiled(isolate, "String.raw"));
    CHECK(CompileRun(isolate, "Math.random")->IsFunction());
  }
  isolate->Dispose();
  delete[] warm.data;
  FreeCurrentEmbeddedBlob();
}

TEST_F(UninitializedSerializeTest, CustomSnapshotDataBlobWithWarmup) {
  const char* source =
      "function f() { return Math.abs(1); }\n"
      "function g() { return String.raw(1); }\n"
      "Object.valueOf(1);"
      "var a = 5";
  const char* warmup = "a = f()";

  DisableEmbeddedBlobRefcounting();
  v8::StartupData cold = CreateSnapshotDataBlob(source);
  v8::StartupData warm = WarmUpSnapshotDataBlobInternal(cold, warmup);
  delete[] cold.data;

  v8::Isolate::CreateParams params;
  params.snapshot_blob = &warm;
  params.array_buffer_allocator = array_buffer_allocator();

  // Test-appropriate equivalent of v8::Isolate::New.
  v8::Isolate* isolate = TestSerializer::NewIsolate(params);
  {
    v8::Isolate::Scope i_scope(isolate);
    v8::HandleScope h_scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(isolate);
    v8::Context::Scope c_scope(context);
    // Running the warmup script has effect on whether functions are
    // pre-compiled, but does not pollute the context.
    CHECK(IsCompiled(isolate, "f"));
    CHECK(IsCompiled(isolate, "Math.abs"));
    CHECK(!IsCompiled(isolate, "g"));
    CHECK(IsCompiled(isolate, "String.raw"));
    CHECK(IsCompiled(isolate, "Array.prototype.lastIndexOf"));
    CHECK_EQ(5, CompileRun(isolate, "a")->Int32Value(context).FromJust());
  }
  isolate->Dispose();
  delete[] warm.data;
  FreeCurrentEmbeddedBlob();
}

namespace {
v8::StartupData CreateCustomSnapshotWithKeep() {
  SnapshotCreatorParams testing_params;
  v8::SnapshotCreator creator(testing_params.create_params);
  v8::Isolate* isolate = creator.GetIsolate();
  {
    v8::HandleScope handle_scope(isolate);
    {
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      v8::Local<v8::String> source_str =
          v8_str(isolate,
                 "function f() { return Math.abs(1); }\n"
                 "function g() { return String.raw(1); }");
      v8::ScriptOrigin origin(v8_str(isolate, "test"));
      v8::ScriptCompiler::Source source(source_str, origin);
      USE(CompileRun(isolate->GetCurrentContext(), &source,
                     v8::ScriptCompiler::kEagerCompile));
      creator.SetDefaultContext(context);
    }
  }
  return creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kKeep);
}
}  // namespace

TEST_F(UninitializedSerializeTest, CustomSnapshotDataBlobWithKeep) {
  DisableEmbeddedBlobRefcounting();
  v8::StartupData blob = CreateCustomSnapshotWithKeep();

  {
    v8::Isolate::CreateParams params;
    params.snapshot_blob = &blob;
    params.array_buffer_allocator = array_buffer_allocator();
    // Test-appropriate equivalent of v8::Isolate::New.
    v8::Isolate* isolate = TestSerializer::NewIsolate(params);
    {
      v8::Isolate::Scope isolate_scope(isolate);
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      CHECK(IsCompiled(isolate, "f"));
      CHECK(IsCompiled(isolate, "g"));
    }
    isolate->Dispose();
  }
  delete[] blob.data;
  FreeCurrentEmbeddedBlob();
}

TEST_F(UninitializedSerializeTest,
       CustomSnapshotDataBlobImmortalImmovableRoots) {
  // Flood the startup snapshot with shared function infos. If they are
  // serialized before the immortal immovable root, the root will no longer end
  // up on the first page.
  std::string source = ConstructSource(
      "var a = [];", "a.push(function() {return 7});", "", 10000);

  DisableEmbeddedBlobRefcounting();
  v8::StartupData data = CreateSnapshotDataBlob(source.c_str());

  v8::Isolate::CreateParams params;
  params.snapshot_blob = &data;
  params.array_buffer_allocator = array_buffer_allocator();

  // Test-appropriate equivalent of v8::Isolate::New.
  v8::Isolate* isolate = TestSerializer::NewIsolate(params);
  {
    v8::Isolate::Scope i_scope(isolate);
    v8::HandleScope h_scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(isolate);
    v8::Context::Scope c_scope(context);
    CHECK_EQ(7, CompileRun(isolate, "a[0]()")->Int32Value(context).FromJust());
  }
  isolate->Dispose();
  delete[] data.data;  // We can dispose of the snapshot blob now.
  FreeCurrentEmbeddedBlob();
}

TEST_F(UninitializedSerializeTest, TestThatAlwaysSucceeds) {}

TEST_F(UninitializedSerializeTest, TestCheckThatAlwaysFails) {
  bool ArtificialFailure = false;
  CHECK(ArtificialFailure);
}

TEST_F(UninitializedSerializeTest, TestFatal) { GRACEFUL_FATAL("fatal"); }

int CountBuiltins(Isolate* isolate) {
  // Check that we have not deserialized any additional builtin.
  HeapObjectIterator iterator(isolate->heap());
  DisallowGarbageCollection no_gc;
  int counter = 0;
  for (Tagged<HeapObject> obj = iterator.Next(); !obj.is_null();
       obj = iterator.Next()) {
    if (Is<Code>(obj)) {
      Tagged<Code> code = TrustedCast<Code>(obj);
      if (code->kind() == CodeKind::BUILTIN) counter++;
    }
  }
  return counter;
}

static DirectHandle<SharedFunctionInfo> CompileScript(
    Isolate* isolate, Handle<String> source,
    const ScriptDetails& script_details, AlignedCachedData* cached_data,
    v8::ScriptCompiler::CompileOptions options,
    ScriptCompiler::InMemoryCacheResult expected_lookup_result =
        ScriptCompiler::InMemoryCacheResult::kMiss) {
  ScriptCompiler::CompilationDetails compilation_details;
  auto result = Compiler::GetSharedFunctionInfoForScriptWithCachedData(
                    isolate, source, script_details, cached_data, options,
                    ScriptCompiler::kNoCacheNoReason, NOT_NATIVES_CODE,
                    &compilation_details)
                    .ToHandleChecked();
  CHECK_EQ(compilation_details.in_memory_cache_result, expected_lookup_result);
  return result;
}

static DirectHandle<SharedFunctionInfo> CompileScriptAndProduceCache(
    Isolate* isolate, Handle<String> source,
    const ScriptDetails& script_details, AlignedCachedData** out_cached_data,
    v8::ScriptCompiler::CompileOptions options,
    ScriptCompiler::InMemoryCacheResult expected_lookup_result =
        ScriptCompiler::InMemoryCacheResult::kMiss) {
  ScriptCompiler::CompilationDetails compilation_details;
  DirectHandle<SharedFunctionInfo> sfi =
      Compiler::GetSharedFunctionInfoForScript(
          isolate, source, script_details, options,
          ScriptCompiler::kNoCacheNoReason, NOT_NATIVES_CODE,
          &compilation_details)
          .ToHandleChecked();
  CHECK_EQ(compilation_details.in_memory_cache_result, expected_lookup_result);
  std::unique_ptr<ScriptCompiler::CachedData> cached_data(
      ScriptCompiler::CreateCodeCache(ToApiHandle<UnboundScript>(sfi)));
  uint8_t* buffer = NewArray<uint8_t>(cached_data->length);
  MemCopy(buffer, cached_data->data, cached_data->length);
  *out_cached_data = new i::AlignedCachedData(buffer, cached_data->length);
  (*out_cached_data)->AcquireDataOwnership();
  return sfi;
}

namespace {

Handle<SharedFunctionInfo> FirstInnerFunction(
    Isolate* isolate, DirectHandle<SharedFunctionInfo> toplevel) {
  SharedFunctionInfo::ScriptIterator it(isolate,
                                        Cast<Script>(toplevel->script()));
  CHECK_EQ(it.Next(), *toplevel);
  return handle(it.Next(), isolate);
}

}  // namespace

TEST_F(SerializeTest, CodeSerializerWithProfiler) {
  FlagScope<bool> enable_lazy_source_positions(
      &v8_flags.enable_lazy_source_positions, true);
  FlagScope<bool> stress_lazy_source_positions(
      &v8_flags.stress_lazy_source_positions, false);

  Isolate* isolate = i_isolate();
  isolate->compilation_cache()
      ->DisableScriptAndEval();  // Disable same-isolate code cache.

  v8::HandleScope scope(v8_isolate());

  const char* source = "function f() { return 1; }";

  Handle<String> orig_source =
      isolate->factory()->NewStringFromUtf8(source).ToHandleChecked();
  Handle<String> copy_source =
      isolate->factory()->NewStringFromUtf8(source).ToHandleChecked();
  CHECK(!orig_source.is_identical_to(copy_source));
  CHECK(orig_source->Equals(*copy_source));

  ScriptDetails default_script_details;
  ScriptCompiler::CompilationDetails compilation_details;
  DirectHandle<SharedFunctionInfo> orig =
      Compiler::GetSharedFunctionInfoForScript(
          isolate, orig_source, default_script_details,
          v8::ScriptCompiler::kNoCompileOptions,
          ScriptCompiler::kNoCacheNoReason, NOT_NATIVES_CODE,
          &compilation_details)
          .ToHandleChecked();

  // Unlike top-level code, f is compiled on its own and therefore has no
  // source positions until they are collected.
  Handle<SharedFunctionInfo> orig_f = FirstInnerFunction(isolate, orig);
  CHECK(!orig_f->is_compiled());
  IsCompiledScope is_compiled_scope;
  CHECK(Compiler::Compile(isolate, orig_f, Compiler::CLEAR_EXCEPTION,
                          &is_compiled_scope));
  CHECK(!orig_f->GetBytecodeArray(isolate)->HasSourcePositionTable());

  std::unique_ptr<ScriptCompiler::CachedData> cached_data(
      ScriptCompiler::CreateCodeCache(ToApiHandle<UnboundScript>(orig)));
  AlignedCachedData cache(cached_data->data, cached_data->length);

  isolate->SetIsProfiling(true);

  // This does not assert that no compilation can happen as source position
  // collection could trigger it.
  DirectHandle<SharedFunctionInfo> copy =
      CompileScript(isolate, copy_source, default_script_details, &cache,
                    v8::ScriptCompiler::kConsumeCodeCache);

  // Since the profiler is now enabled, source positions should be collected
  // after deserialization.
  DirectHandle<SharedFunctionInfo> copy_f = FirstInnerFunction(isolate, copy);
  CHECK(copy_f->is_compiled());
  CHECK(copy_f->GetBytecodeArray(isolate)->HasSourcePositionTable());

  isolate->SetIsProfiling(false);
}

TEST_F(SerializeTest, CodeSerializerSkipsScriptCachedFields) {
  FlagScope<bool> lazy(&v8_flags.lazy, true);
  FlagScope<bool> stress_lazy(&v8_flags.stress_lazy, false);

  Isolate* isolate = i_isolate();
  isolate->compilation_cache()->DisableScriptAndEval();

  v8::HandleScope scope(v8_isolate());

  const char* source = "function inner() {\n  return 42;\n}\ninner();\n";
  Handle<String> orig_source =
      isolate->factory()->NewStringFromUtf8(source).ToHandleChecked();
  Handle<String> copy_source =
      isolate->factory()->NewStringFromUtf8(source).ToHandleChecked();

  ScriptDetails default_script_details;
  ScriptCompiler::CompilationDetails details;
  DirectHandle<SharedFunctionInfo> sfi =
      Compiler::GetSharedFunctionInfoForScript(
          isolate, orig_source, default_script_details,
          v8::ScriptCompiler::kProduceCompileHints,
          ScriptCompiler::kNoCacheNoReason, NOT_NATIVES_CODE, &details)
          .ToHandleChecked();
  DirectHandle<Script> script(Cast<Script>(sfi->script()), isolate);
  Script::InitLineEnds(isolate, script);
  ASSERT_TRUE(script->has_line_ends());

  DirectHandle<JSFunction> top_level =
      Factory::JSFunctionBuilder{isolate, sfi, isolate->native_context()}
          .Build();
  DirectHandle<JSObject> global(isolate->context()->global_object(), isolate);
  DirectHandle<Object> orig_result =
      Execution::CallScript(isolate, top_level, global,
                            isolate->factory()->empty_fixed_array())
          .ToHandleChecked();
  ASSERT_EQ(42, Cast<Smi>(*orig_result).value());
  ASSERT_TRUE(IsArrayList(script->compiled_lazy_function_positions()));

  DirectHandle<UnionOf<FixedArray, Smi>> line_ends_before(script->line_ends(),
                                                          isolate);
  DirectHandle<UnionOf<ArrayList, Undefined>> compile_hints_before(
      script->compiled_lazy_function_positions(), isolate);

  std::unique_ptr<ScriptCompiler::CachedData> cached_data(
      ScriptCompiler::CreateCodeCache(ToApiHandle<UnboundScript>(sfi)));
  ASSERT_NE(cached_data, nullptr);

  // Serialization must leave cached fields untouched on the live Script.
  EXPECT_EQ(script->line_ends(), *line_ends_before);
  EXPECT_EQ(script->compiled_lazy_function_positions(), *compile_hints_before);

  // The serialized payload itself must still omit line_ends and compile hints,
  // while keeping all surrounding Script fields intact.
  uint8_t* buffer = NewArray<uint8_t>(cached_data->length);
  MemCopy(buffer, cached_data->data, cached_data->length);
  AlignedCachedData aligned_cache(buffer, cached_data->length);
  aligned_cache.AcquireDataOwnership();
  DirectHandle<SharedFunctionInfo> deserialized =
      CompileScript(isolate, copy_source, default_script_details,
                    &aligned_cache, v8::ScriptCompiler::kConsumeCodeCache);
  DirectHandle<Script> deserialized_script(Cast<Script>(deserialized->script()),
                                           isolate);
  EXPECT_NE(*deserialized_script, *script);
  if (!isolate->NeedsSourcePositionsAndLineEnds()) {
    EXPECT_FALSE(deserialized_script->has_line_ends());
  }
  EXPECT_TRUE(
      IsUndefined(deserialized_script->compiled_lazy_function_positions()));

  DirectHandle<JSFunction> deserialized_fun =
      Factory::JSFunctionBuilder{isolate, deserialized,
                                 isolate->native_context()}
          .Build();
  DirectHandle<Object> deserialized_result =
      Execution::CallScript(isolate, deserialized_fun, global,
                            isolate->factory()->empty_fixed_array())
          .ToHandleChecked();
  EXPECT_EQ(42, Cast<Smi>(*deserialized_result).value());
}

void TestCodeSerializerOnePlusOneImpl(Isolate* isolate,
                                      bool verify_builtins_count = true) {
  v8::Isolate* v8_isolate = reinterpret_cast<v8::Isolate*>(isolate);
  v8::HandleScope outer_scope(v8_isolate);
  v8::Local<v8::Context> context = v8::Context::New(v8_isolate);
  v8::Context::Scope context_scope(context);
  isolate->compilation_cache()
      ->DisableScriptAndEval();  // Disable same-isolate code cache.

  v8::HandleScope scope(v8_isolate);

  const char* source = "1 + 1";

  Handle<String> orig_source =
      isolate->factory()->NewStringFromUtf8(source).ToHandleChecked();
  Handle<String> copy_source =
      isolate->factory()->NewStringFromUtf8(source).ToHandleChecked();
  CHECK(!orig_source.is_identical_to(copy_source));
  CHECK(orig_source->Equals(*copy_source));

  AlignedCachedData* cache = nullptr;

  ScriptDetails default_script_details;
  DirectHandle<SharedFunctionInfo> orig = CompileScriptAndProduceCache(
      isolate, orig_source, default_script_details, &cache,
      v8::ScriptCompiler::kNoCompileOptions);

  int builtins_count = CountBuiltins(isolate);

  DirectHandle<SharedFunctionInfo> copy;
  {
    DisallowCompilation no_compile_expected(isolate);
    copy = CompileScript(isolate, copy_source, default_script_details, cache,
                         v8::ScriptCompiler::kConsumeCodeCache);
  }

  CHECK_NE(*orig, *copy);
  CHECK(Cast<String>(Cast<Script>(copy->script())->source())
            ->Equals(*copy_source));

  DirectHandle<JSFunction> copy_fun =
      Factory::JSFunctionBuilder{isolate, copy, isolate->native_context()}
          .Build();
  DirectHandle<JSObject> global(isolate->context()->global_object(), isolate);
  DirectHandle<Object> copy_result =
      Execution::CallScript(isolate, copy_fun, global,
                            isolate->factory()->empty_fixed_array())
          .ToHandleChecked();
  CHECK_EQ(2, Cast<Smi>(*copy_result).value());

  if (verify_builtins_count) CHECK_EQ(builtins_count, CountBuiltins(isolate));

  delete cache;
}

TEST_F(SerializeTest, CodeSerializerOnePlusOne) {
  TestCodeSerializerOnePlusOneImpl(i_isolate());
}

// See bug v8:9122
TEST_F(SerializeTest,
       CodeSerializerOnePlusOneWithInterpretedFramesNativeStack) {
  FlagScope<bool> interpreted_frames_native_stack(
      &v8_flags.interpreted_frames_native_stack, true);
  // We pass false because this test will create IET copies (which are
  // builtins).
  TestCodeSerializerOnePlusOneImpl(i_isolate(), false);
}

TEST_F(SerializeTest, CodeSerializerOnePlusOneWithDebugger) {
  v8::HandleScope scope(v8_isolate());
  static v8::debug::DebugDelegate dummy_delegate;
  v8::debug::SetDebugDelegate(v8_isolate(), &dummy_delegate);
  TestCodeSerializerOnePlusOneImpl(i_isolate());
  v8::debug::SetDebugDelegate(v8_isolate(), nullptr);
}

TEST_F(SerializeTest, CodeSerializerOnePlusOneWithBlockCoverage) {
  Isolate* isolate = i_isolate();
  isolate->compilation_cache()->DisableScriptAndEval();

  v8::HandleScope scope(v8_isolate());
  static v8::debug::DebugDelegate dummy_delegate;
  v8::debug::SetDebugDelegate(v8_isolate(), &dummy_delegate);
  Coverage::SelectMode(isolate, debug::CoverageMode::kBlockCount);

  const char* source = "1 + 1";
  Handle<String> orig_source =
      isolate->factory()->NewStringFromAsciiChecked(source);
  Handle<String> copy_source =
      isolate->factory()->NewStringFromAsciiChecked(source);

  AlignedCachedData* cache = nullptr;
  ScriptDetails default_script_details;
  DirectHandle<SharedFunctionInfo> orig = CompileScriptAndProduceCache(
      isolate, orig_source, default_script_details, &cache,
      v8::ScriptCompiler::kNoCompileOptions);

  auto raw_cache = std::make_unique<v8::ScriptCompiler::CachedData>(
      cache->data(), cache->length(),
      v8::ScriptCompiler::CachedData::BufferNotOwned);
  CHECK_NULL(v8::ScriptCompiler::StartConsumingCodeCache(v8_isolate(),
                                                         std::move(raw_cache)));

  DirectHandle<SharedFunctionInfo> copy =
      CompileScript(isolate, copy_source, default_script_details, cache,
                    v8::ScriptCompiler::kConsumeCodeCache);
  CHECK_NE(*orig, *copy);
  CHECK(!cache->rejected());

  Coverage::SelectMode(isolate, debug::CoverageMode::kBestEffort);
  DirectHandle<SharedFunctionInfo> copy2 =
      CompileScript(isolate, copy_source, default_script_details, cache,
                    v8::ScriptCompiler::kConsumeCodeCache);
  CHECK_NE(*orig, *copy2);
  CHECK(!cache->rejected());

  v8::debug::SetDebugDelegate(v8_isolate(), nullptr);
  delete cache;
}

TEST_F(SerializeTest, CodeSerializerLazySourcePositionsSwitchToBlockCoverage) {
  FlagScope<bool> enable_lazy_source_positions(
      &v8_flags.enable_lazy_source_positions, true);
  Isolate* isolate = i_isolate();
  isolate->compilation_cache()->DisableScriptAndEval();

  v8::HandleScope scope(v8_isolate());

  const char* source =
      "function f(x) { if (x) return 1; if (!x) return 2; return 3; } f(1);";
  Handle<String> orig_source =
      isolate->factory()->NewStringFromAsciiChecked(source);
  Handle<String> copy_source =
      isolate->factory()->NewStringFromAsciiChecked(source);

  AlignedCachedData* cache = nullptr;
  ScriptDetails default_script_details;
  CompileScriptAndProduceCache(isolate, orig_source, default_script_details,
                               &cache, v8::ScriptCompiler::kEagerCompile);

  static v8::debug::DebugDelegate dummy_delegate;
  v8::debug::SetDebugDelegate(v8_isolate(), &dummy_delegate);
  Coverage::SelectMode(isolate, debug::CoverageMode::kBlockBinary);

  DirectHandle<SharedFunctionInfo> copy =
      CompileScript(isolate, copy_source, default_script_details, cache,
                    v8::ScriptCompiler::kConsumeCodeCache);

  DirectHandle<JSFunction> copy_fun =
      Factory::JSFunctionBuilder{isolate, copy, isolate->native_context()}
          .Build();
  DirectHandle<JSObject> global(isolate->context()->global_object(), isolate);
  Execution::CallScript(isolate, copy_fun, global,
                        isolate->factory()->empty_fixed_array())
      .ToHandleChecked();

  Handle<Script> copy_script(Cast<Script>(copy->script()), isolate);
  int position = 20;
  int id = 0;
  isolate->debug()->SetBreakPointForScript(
      copy_script, isolate->factory()->empty_string(), &position, &id);

  Coverage::SelectMode(isolate, debug::CoverageMode::kBestEffort);
  v8::debug::SetDebugDelegate(v8_isolate(), nullptr);
  delete cache;
}

TEST_F(SerializeTest, CodeSerializerPromotedToCompilationCache) {
  Isolate* isolate = i_isolate();

  v8::HandleScope scope(v8_isolate());

  const char* source = "1 + 1";

  Handle<String> src = isolate->factory()->NewStringFromAsciiChecked(source);
  AlignedCachedData* cache = nullptr;

  Handle<FixedArray> default_host_defined_options =
      isolate->factory()->NewFixedArray(2);
  default_host_defined_options->set(0, Smi::FromInt(0));
  const char* default_host_defined_option_1_string = "custom string";
  DirectHandle<String> default_host_defined_option_1 =
      isolate->factory()->NewStringFromAsciiChecked(
          default_host_defined_option_1_string);
  default_host_defined_options->set(1, *default_host_defined_option_1);

  ScriptDetails default_script_details(src);
  default_script_details.host_defined_options = default_host_defined_options;
  CompileScriptAndProduceCache(isolate, src, default_script_details, &cache,
                               v8::ScriptCompiler::kNoCompileOptions,
                               ScriptCompiler::InMemoryCacheResult::kMiss);

  DirectHandle<SharedFunctionInfo> copy;
  {
    DisallowCompilation no_compile_expected(isolate);
    copy = CompileScript(isolate, src, default_script_details, cache,
                         v8::ScriptCompiler::kConsumeCodeCache,
                         ScriptCompiler::InMemoryCacheResult::kHit);
  }

  {
    ScriptDetails script_details(src);
    script_details.host_defined_options =
        default_script_details.host_defined_options;
    auto lookup_result = isolate->compilation_cache()->LookupScript(
        src, script_details, LanguageMode::kSloppy);
    CHECK_EQ(*lookup_result.toplevel_sfi().ToHandleChecked(), *copy);
  }

  {
    // Lookup with strictly equal host_defined_options should succeed:
    ScriptDetails script_details(src);
    Handle<FixedArray> host_defined_options =
        isolate->factory()->NewFixedArray(2);
    host_defined_options->set(0, default_host_defined_options->get(0));
    DirectHandle<String> host_defined_option_1 =
        isolate->factory()->NewStringFromAsciiChecked(
            default_host_defined_option_1_string);
    host_defined_options->set(1, *host_defined_option_1);
    script_details.host_defined_options = host_defined_options;
    auto lookup_result = isolate->compilation_cache()->LookupScript(
        src, script_details, LanguageMode::kSloppy);
    CHECK_EQ(*lookup_result.toplevel_sfi().ToHandleChecked(), *copy);
  }

  {
    // Lookup with different string with same contents should succeed:
    ScriptDetails script_details(
        isolate->factory()->NewStringFromAsciiChecked(source));
    script_details.host_defined_options =
        default_script_details.host_defined_options;
    auto lookup_result = isolate->compilation_cache()->LookupScript(
        src, script_details, LanguageMode::kSloppy);
    CHECK_EQ(*lookup_result.toplevel_sfi().ToHandleChecked(), *copy);
  }

  {
    // Lookup with different name string should fail:
    ScriptDetails script_details(
        isolate->factory()->NewStringFromAsciiChecked("other"));
    auto lookup_result = isolate->compilation_cache()->LookupScript(
        src, script_details, LanguageMode::kSloppy);
    CHECK(lookup_result.script().is_null() &&
          lookup_result.toplevel_sfi().is_null());
  }

  {
    // Lookup with different position should fail:
    ScriptDetails script_details(src);
    script_details.line_offset = 0xFF;
    auto lookup_result = isolate->compilation_cache()->LookupScript(
        src, script_details, LanguageMode::kSloppy);
    CHECK(lookup_result.script().is_null() &&
          lookup_result.toplevel_sfi().is_null());
  }

  {
    // Lookup with different position should fail:
    ScriptDetails script_details(src);
    script_details.column_offset = 0xFF;
    auto lookup_result = isolate->compilation_cache()->LookupScript(
        src, script_details, LanguageMode::kSloppy);
    CHECK(lookup_result.script().is_null() &&
          lookup_result.toplevel_sfi().is_null());
  }

  {
    // Lookup with different language mode should fail:
    ScriptDetails script_details(src);
    auto lookup_result = isolate->compilation_cache()->LookupScript(
        src, script_details, LanguageMode::kStrict);
    CHECK(lookup_result.script().is_null() &&
          lookup_result.toplevel_sfi().is_null());
  }

  {
    // Lookup with different script_options should fail
    ScriptOriginOptions origin_options(false, true);
    CHECK_NE(ScriptOriginOptions().Flags(), origin_options.Flags());
    ScriptDetails script_details(src, origin_options);
    auto lookup_result = isolate->compilation_cache()->LookupScript(
        src, script_details, LanguageMode::kSloppy);
    CHECK(lookup_result.script().is_null() &&
          lookup_result.toplevel_sfi().is_null());
  }

  {
    // Lookup with different host_defined_options should fail:
    ScriptDetails script_details(src);
    script_details.host_defined_options = isolate->factory()->NewFixedArray(5);
    auto lookup_result = isolate->compilation_cache()->LookupScript(
        src, script_details, LanguageMode::kSloppy);
    CHECK(lookup_result.script().is_null() &&
          lookup_result.toplevel_sfi().is_null());
  }

  // Compile the script again with different options.
  ScriptDetails alternative_script_details(src);
  ScriptCompiler::CompilationDetails compilation_details;
  DirectHandle<SharedFunctionInfo> alternative_toplevel_sfi =
      Compiler::GetSharedFunctionInfoForScript(
          isolate, src, alternative_script_details,
          ScriptCompiler::kNoCompileOptions, ScriptCompiler::kNoCacheNoReason,
          NOT_NATIVES_CODE, &compilation_details)
          .ToHandleChecked();
  CHECK_NE(*copy, *alternative_toplevel_sfi);
  CHECK_EQ(compilation_details.in_memory_cache_result,
           ScriptCompiler::InMemoryCacheResult::kMiss);

  {
    // The original script can still be found.
    ScriptDetails script_details(src);
    script_details.host_defined_options =
        default_script_details.host_defined_options;
    auto lookup_result = isolate->compilation_cache()->LookupScript(
        src, script_details, LanguageMode::kSloppy);
    CHECK_EQ(*lookup_result.toplevel_sfi().ToHandleChecked(), *copy);
  }

  {
    // The new script can also be found.
    ScriptDetails script_details(src);
    auto lookup_result = isolate->compilation_cache()->LookupScript(
        src, script_details, LanguageMode::kSloppy);
    CHECK_EQ(*lookup_result.toplevel_sfi().ToHandleChecked(),
             *alternative_toplevel_sfi);
  }

  delete cache;
}

TEST_F(SerializeTest, CompileFunctionCompilationCache) {
  Isolate* i_isolate = this->i_isolate();

  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope scope(isolate);
  const char* source = "a + b";
  v8::Local<v8::String> src = v8_str(isolate, source);
  v8::Local<v8::String> resource_name = v8_str(isolate, "test");
  Handle<String> i_src = Utils::OpenHandle(*src);
  Handle<String> i_resource_name = Utils::OpenHandle(*resource_name);

  v8::Local<v8::PrimitiveArray> host_defined_options =
      v8::PrimitiveArray::New(isolate, 1);
  v8::Local<v8::Symbol> sym = v8::Symbol::New(isolate, v8_str(isolate, "hdo"));
  host_defined_options->Set(isolate, 0, sym);

  Handle<FixedArray> i_host_defined_options =
      i_isolate->factory()->NewFixedArray(1);
  DirectHandle<Symbol> i_sym = Utils::OpenDirectHandle(*sym);
  i_host_defined_options->set(0, *i_sym);

  v8::ScriptOrigin origin(resource_name, 0, 0, false, -1,
                          v8::Local<v8::Value>(), false, false, false,
                          host_defined_options);

  std::vector<const char*> raw_args = {"a", "b"};

  std::vector<v8::Local<v8::String>> args;
  for (size_t i = 0; i < raw_args.size(); ++i) {
    args.push_back(v8_str(isolate, raw_args[i]));
  }
  Handle<FixedArray> i_args =
      i_isolate->factory()->NewFixedArray(static_cast<int>(args.size()));
  for (size_t i = 0; i < raw_args.size(); ++i) {
    DirectHandle<String> arg =
        i_isolate->factory()->NewStringFromAsciiChecked(raw_args[i]);
    i_args->set(static_cast<int>(i), *arg);
  }

  DirectHandle<SharedFunctionInfo> sfi;
  v8::ScriptCompiler::CachedData* cache;
  {
    v8::ScriptCompiler::Source script_source(src, origin);
    v8::Local<v8::Function> fun =
        v8::ScriptCompiler::CompileFunction(
            context(), &script_source, args.size(), args.data(), 0, nullptr,
            v8::ScriptCompiler::kEagerCompile)
            .ToLocalChecked();
    cache = v8::ScriptCompiler::CreateCodeCacheForFunction(fun);
    auto js_function = Cast<JSFunction>(Utils::OpenDirectHandle(*fun));
    sfi = direct_handle(js_function->shared(), i_isolate);
  }

  {
    DisallowCompilation no_compile_expected(i_isolate);
    v8::ScriptCompiler::Source script_source(src, origin, cache);
    v8::Local<v8::Function> fun =
        v8::ScriptCompiler::CompileFunction(
            context(), &script_source, args.size(), args.data(), 0, nullptr,
            v8::ScriptCompiler::kConsumeCodeCache)
            .ToLocalChecked();
    auto js_function = Cast<JSFunction>(Utils::OpenDirectHandle(*fun));
    CHECK_EQ(js_function->shared(), *sfi);
  }

  auto CopyScriptDetails = [&](ScriptOriginOptions origin_options =
                                   v8::ScriptOriginOptions()) {
    ScriptDetails script_details(i_resource_name, origin_options);
    script_details.wrapped_arguments = i_args;
    script_details.host_defined_options = i_host_defined_options;
    return script_details;
  };

  {
    // Lookup with the same wrapped arguments should succeed.
    ScriptDetails script_details = CopyScriptDetails();
    auto lookup_result = i_isolate->compilation_cache()->LookupScript(
        i_src, script_details, LanguageMode::kSloppy);
    CHECK_EQ(*lookup_result.toplevel_sfi().ToHandleChecked(), *sfi);
  }

  {
    // Lookup with empty wrapped arguments and host-defined options should fail:
    ScriptDetails script_details = CopyScriptDetails();
    script_details.wrapped_arguments = kNullMaybeHandle;

    auto lookup_result = i_isolate->compilation_cache()->LookupScript(
        i_src, script_details, LanguageMode::kSloppy);
    CHECK(lookup_result.script().is_null() &&
          lookup_result.toplevel_sfi().is_null());
  }

  {
    // Lookup with different wrapped arguments should fail:
    Handle<FixedArray> new_args = i_isolate->factory()->NewFixedArray(3);
    DirectHandle<String> arg_1 =
        i_isolate->factory()->NewStringFromAsciiChecked("a");
    DirectHandle<String> arg_2 =
        i_isolate->factory()->NewStringFromAsciiChecked("b");
    DirectHandle<String> arg_3 =
        i_isolate->factory()->NewStringFromAsciiChecked("c");
    new_args->set(0, *arg_1);
    new_args->set(1, *arg_2);
    new_args->set(2, *arg_3);
    ScriptDetails script_details = CopyScriptDetails();
    script_details.wrapped_arguments = new_args;

    auto lookup_result = i_isolate->compilation_cache()->LookupScript(
        i_src, script_details, LanguageMode::kSloppy);
    CHECK(lookup_result.script().is_null() &&
          lookup_result.toplevel_sfi().is_null());
  }

  {
    // Lookup with different host_defined_options should fail:
    Handle<FixedArray> new_options = i_isolate->factory()->NewFixedArray(1);
    DirectHandle<Symbol> new_sym = i_isolate->factory()->NewSymbol();
    new_options->set(0, *new_sym);
    ScriptDetails script_details = CopyScriptDetails();
    script_details.host_defined_options = new_options;

    auto lookup_result = i_isolate->compilation_cache()->LookupScript(
        i_src, script_details, LanguageMode::kSloppy);
    CHECK(lookup_result.script().is_null() &&
          lookup_result.toplevel_sfi().is_null());
  }

  {
    // Lookup with different string with same contents should succeed:
    ScriptDetails script_details = CopyScriptDetails();

    Handle<String> new_src =
        i_isolate->factory()->NewStringFromAsciiChecked(source);
    auto lookup_result = i_isolate->compilation_cache()->LookupScript(
        new_src, script_details, LanguageMode::kSloppy);
    CHECK_EQ(*lookup_result.toplevel_sfi().ToHandleChecked(), *sfi);
  }

  {
    // Lookup with different content should fail;
    ScriptDetails script_details = CopyScriptDetails();

    Handle<String> new_src =
        i_isolate->factory()->NewStringFromAsciiChecked("a + b + 1");
    auto lookup_result = i_isolate->compilation_cache()->LookupScript(
        new_src, script_details, LanguageMode::kSloppy);
    CHECK(lookup_result.script().is_null() &&
          lookup_result.toplevel_sfi().is_null());
  }

  {
    // Lookup with different name string should fail:
    ScriptDetails script_details = CopyScriptDetails();
    script_details.name_obj =
        i_isolate->factory()->NewStringFromAsciiChecked("other");

    auto lookup_result = i_isolate->compilation_cache()->LookupScript(
        i_src, script_details, LanguageMode::kSloppy);
    CHECK(lookup_result.script().is_null() &&
          lookup_result.toplevel_sfi().is_null());
  }

  {
    // Lookup with different position should fail:
    ScriptDetails script_details = CopyScriptDetails();
    script_details.line_offset = 0xFF;

    auto lookup_result = i_isolate->compilation_cache()->LookupScript(
        i_src, script_details, LanguageMode::kSloppy);
    CHECK(lookup_result.script().is_null() &&
          lookup_result.toplevel_sfi().is_null());
  }

  {
    // Lookup with different position should fail:
    ScriptDetails script_details = CopyScriptDetails();
    script_details.column_offset = 0xFF;

    auto lookup_result = i_isolate->compilation_cache()->LookupScript(
        i_src, script_details, LanguageMode::kSloppy);
    CHECK(lookup_result.script().is_null() &&
          lookup_result.toplevel_sfi().is_null());
  }

  {
    // Lookup with different language mode should fail:
    ScriptDetails script_details = CopyScriptDetails();

    auto lookup_result = i_isolate->compilation_cache()->LookupScript(
        i_src, script_details, LanguageMode::kStrict);
    CHECK(lookup_result.script().is_null() &&
          lookup_result.toplevel_sfi().is_null());
  }

  {
    // Lookup with different script_options should fail
    ScriptOriginOptions origin_options(false, true);
    CHECK_NE(ScriptOriginOptions().Flags(), origin_options.Flags());
    ScriptDetails script_details = CopyScriptDetails(origin_options);

    auto lookup_result = i_isolate->compilation_cache()->LookupScript(
        i_src, script_details, LanguageMode::kSloppy);
    CHECK(lookup_result.script().is_null() &&
          lookup_result.toplevel_sfi().is_null());
  }

  // Compile the function again with different options.
  DirectHandle<SharedFunctionInfo> other_sfi;
  v8::Local<v8::Symbol> other_sym;
  {
    v8::Local<v8::PrimitiveArray> other_options =
        v8::PrimitiveArray::New(isolate, 1);
    other_sym = v8::Symbol::New(isolate, v8_str(isolate, "hdo2"));
    other_options->Set(isolate, 0, other_sym);
    v8::ScriptOrigin other_origin(resource_name, 0, 0, false, -1,
                                  v8::Local<v8::Value>(), false, false, false,
                                  other_options);

    v8::ScriptCompiler::Source script_source(src, other_origin);
    v8::Local<v8::Function> fun =
        v8::ScriptCompiler::CompileFunction(
            context(), &script_source, args.size(), args.data(), 0, nullptr,
            v8::ScriptCompiler::kNoCompileOptions,
            ScriptCompiler::kNoCacheNoReason)
            .ToLocalChecked();
    auto js_function = Cast<JSFunction>(Utils::OpenDirectHandle(*fun));
    other_sfi = direct_handle(js_function->shared(), i_isolate);
    CHECK_NE(*other_sfi, *sfi);
  }

  {
    // The original script can still be found.
    ScriptDetails script_details = CopyScriptDetails();
    auto lookup_result = i_isolate->compilation_cache()->LookupScript(
        i_src, script_details, LanguageMode::kSloppy);
    CHECK_EQ(*lookup_result.toplevel_sfi().ToHandleChecked(), *sfi);
  }

  {
    // The new script can also be found.
    Handle<FixedArray> other_options = i_isolate->factory()->NewFixedArray(1);
    DirectHandle<Symbol> i_other_sym = Utils::OpenDirectHandle(*other_sym);
    other_options->set(0, *i_other_sym);
    ScriptDetails script_details = CopyScriptDetails();
    script_details.host_defined_options = other_options;

    auto lookup_result = i_isolate->compilation_cache()->LookupScript(
        i_src, script_details, LanguageMode::kSloppy);
    CHECK_EQ(*lookup_result.toplevel_sfi().ToHandleChecked(), *other_sfi);
  }
}

TEST_F(SerializeTest, CodeSerializerInternalizedString) {
  Isolate* isolate = i_isolate();
  isolate->compilation_cache()
      ->DisableScriptAndEval();  // Disable same-isolate code cache.

  v8::HandleScope scope(v8_isolate());

  const char* source = "'string1'";

  Handle<String> orig_source =
      isolate->factory()->NewStringFromUtf8(source).ToHandleChecked();
  Handle<String> copy_source =
      isolate->factory()->NewStringFromUtf8(source).ToHandleChecked();
  CHECK(!orig_source.is_identical_to(copy_source));
  CHECK(orig_source->Equals(*copy_source));

  DirectHandle<JSObject> global(isolate->context()->global_object(), isolate);

  i::AlignedCachedData* cached_data = nullptr;
  DirectHandle<SharedFunctionInfo> orig = CompileScriptAndProduceCache(
      isolate, orig_source, ScriptDetails(), &cached_data,
      v8::ScriptCompiler::kNoCompileOptions);
  DirectHandle<JSFunction> orig_fun =
      Factory::JSFunctionBuilder{isolate, orig, isolate->native_context()}
          .Build();
  DirectHandle<Object> orig_result =
      Execution::CallScript(isolate, orig_fun, global,
                            isolate->factory()->empty_fixed_array())
          .ToHandleChecked();
  CHECK(IsInternalizedString(*orig_result));

  int builtins_count = CountBuiltins(isolate);

  DirectHandle<SharedFunctionInfo> copy;
  {
    DisallowCompilation no_compile_expected(isolate);
    copy = CompileScript(isolate, copy_source, ScriptDetails(), cached_data,
                         v8::ScriptCompiler::kConsumeCodeCache);
  }
  CHECK_NE(*orig, *copy);
  CHECK(Cast<String>(Cast<Script>(copy->script())->source())
            ->Equals(*copy_source));

  DirectHandle<JSFunction> copy_fun =
      Factory::JSFunctionBuilder{isolate, copy, isolate->native_context()}
          .Build();
  CHECK_NE(*orig_fun, *copy_fun);
  Handle<Object> copy_result =
      Execution::CallScript(isolate, copy_fun, global,
                            isolate->factory()->empty_fixed_array())
          .ToHandleChecked();
  CHECK(orig_result.is_identical_to(copy_result));
  DirectHandle<String> expected =
      isolate->factory()->NewStringFromAsciiChecked("string1");

  CHECK(Cast<String>(copy_result)->Equals(*expected));
  CHECK_EQ(builtins_count, CountBuiltins(isolate));

  delete cached_data;
}

TEST_F(SerializeTest, CodeSerializerLargeCodeObject) {
  Isolate* isolate = i_isolate();
  isolate->compilation_cache()
      ->DisableScriptAndEval();  // Disable same-isolate code cache.

  v8::HandleScope scope(v8_isolate());

  std::string source = ConstructSource(
      "var j=1; if (j == 0) {",
      "for (let i of Object.prototype) for (let k = 0; k < 0; ++k);",
      "} j=7; j", 2000);
  Handle<String> source_str =
      isolate->factory()->NewStringFromUtf8(source).ToHandleChecked();

  DirectHandle<JSObject> global(isolate->context()->global_object(), isolate);
  AlignedCachedData* cache = nullptr;

  DirectHandle<SharedFunctionInfo> orig =
      CompileScriptAndProduceCache(isolate, source_str, ScriptDetails(), &cache,
                                   v8::ScriptCompiler::kNoCompileOptions);

  // The object may end up in LO_SPACE or TRUSTED_LO_SPACE depending on whether
  // the sandbox is enabled.
  CHECK(
      isolate->heap()->InSpace(orig->abstract_code(isolate), LO_SPACE) ||
      isolate->heap()->InSpace(orig->abstract_code(isolate), TRUSTED_LO_SPACE));

  DirectHandle<SharedFunctionInfo> copy;
  {
    DisallowCompilation no_compile_expected(isolate);
    copy = CompileScript(isolate, source_str, ScriptDetails(), cache,
                         v8::ScriptCompiler::kConsumeCodeCache);
  }
  CHECK_NE(*orig, *copy);

  DirectHandle<JSFunction> copy_fun =
      Factory::JSFunctionBuilder{isolate, copy, isolate->native_context()}
          .Build();

  DirectHandle<Object> copy_result =
      Execution::CallScript(isolate, copy_fun, global,
                            isolate->factory()->empty_fixed_array())
          .ToHandleChecked();

  int result_int;
  CHECK(Object::ToInt32(*copy_result, &result_int));
  CHECK_EQ(7, result_int);

  delete cache;
}

TEST_F(SerializeTest, CodeSerializerLargeCodeObjectWithIncrementalMarking) {
  if (!v8_flags.incremental_marking) return;
  if (!v8_flags.compact) return;
  ManualGCScope manual_gc_scope(i_isolate());
  v8_flags.turbo_filter.Set("NOTHING");
  ManualEvacuationCandidatesSelectionScope
      manual_evacuation_candidate_selection_scope(manual_gc_scope);

  Isolate* isolate = i_isolate();
  Heap* heap = isolate->heap();
  isolate->compilation_cache()
      ->DisableScriptAndEval();  // Disable same-isolate code cache.

  v8::HandleScope scope(v8_isolate());

  std::string source = ConstructSource(
      "var j=1; if (j == 0) {", "for (var i = 0; i < Object.prototype; i++);",
      "} j=7; var s = 'happy_hippo'; j", 20000);
  Handle<String> source_str =
      isolate->factory()->NewStringFromUtf8(source).ToHandleChecked();

  // Create a string on an evacuation candidate in old space.
  DirectHandle<String> moving_object;
  NormalPage* ec_page;
  {
    AlwaysAllocateScopeForTesting always_allocate(heap);
    SimulateFullSpace(heap->old_space());
    moving_object = isolate->factory()->InternalizeString(
        isolate->factory()->NewStringFromAsciiChecked("happy_hippo"));
    ec_page = NormalPage::FromHeapObject(*moving_object);
  }

  DirectHandle<JSObject> global(isolate->context()->global_object(), isolate);
  AlignedCachedData* cache = nullptr;

  DirectHandle<SharedFunctionInfo> orig =
      CompileScriptAndProduceCache(isolate, source_str, ScriptDetails(), &cache,
                                   v8::ScriptCompiler::kNoCompileOptions);

  // The object may end up in LO_SPACE or TRUSTED_LO_SPACE depending on whether
  // the sandbox is enabled.
  CHECK(heap->InSpace(orig->abstract_code(isolate), LO_SPACE) ||
        heap->InSpace(orig->abstract_code(isolate), TRUSTED_LO_SPACE));

  // Pretend that incremental marking is on when deserialization begins.
  ForceEvacuationCandidate(ec_page);
  SimulateIncrementalMarking(heap, false);
  IncrementalMarking* marking = heap->incremental_marking();
  CHECK(marking->black_allocation());
  CHECK(marking->IsCompacting());
  CHECK(MarkCompactCollector::IsOnEvacuationCandidate(*moving_object));

  DirectHandle<SharedFunctionInfo> copy;
  {
    DisallowCompilation no_compile_expected(isolate);
    copy = CompileScript(isolate, source_str, ScriptDetails(), cache,
                         v8::ScriptCompiler::kConsumeCodeCache);
  }
  CHECK_NE(*orig, *copy);

  // We should have missed a write barrier. Complete incremental marking
  // to flush out the bug.
  SimulateIncrementalMarking(heap, true);
  i::InvokeMajorGC(isolate);

  DirectHandle<JSFunction> copy_fun =
      Factory::JSFunctionBuilder{isolate, copy, isolate->native_context()}
          .Build();

  DirectHandle<Object> copy_result =
      Execution::CallScript(isolate, copy_fun, global,
                            isolate->factory()->empty_fixed_array())
          .ToHandleChecked();

  int result_int;
  CHECK(Object::ToInt32(*copy_result, &result_int));
  CHECK_EQ(7, result_int);

  delete cache;
}

TEST_F(SerializeTest, CodeSerializerLargeStrings) {
  Isolate* isolate = i_isolate();
  Factory* f = isolate->factory();
  isolate->compilation_cache()
      ->DisableScriptAndEval();  // Disable same-isolate code cache.

  v8::HandleScope scope(v8_isolate());

  std::string source_s =
      ConstructSource("var s = \"", "abcdef", "\";", 1000000);
  std::string source_t =
      ConstructSource("var t = \"", "uvwxyz", "\"; s + t", 999999);
  Handle<String> source_str =
      f->NewConsString(f->NewStringFromUtf8(source_s).ToHandleChecked(),
                       f->NewStringFromUtf8(source_t).ToHandleChecked())
          .ToHandleChecked();

  DirectHandle<JSObject> global(isolate->context()->global_object(), isolate);
  AlignedCachedData* cache = nullptr;

  DirectHandle<SharedFunctionInfo> orig =
      CompileScriptAndProduceCache(isolate, source_str, ScriptDetails(), &cache,
                                   v8::ScriptCompiler::kNoCompileOptions);

  DirectHandle<SharedFunctionInfo> copy;
  {
    DisallowCompilation no_compile_expected(isolate);
    copy = CompileScript(isolate, source_str, ScriptDetails(), cache,
                         v8::ScriptCompiler::kConsumeCodeCache);
  }
  CHECK_NE(*orig, *copy);

  DirectHandle<JSFunction> copy_fun =
      Factory::JSFunctionBuilder{isolate, copy, isolate->native_context()}
          .Build();

  DirectHandle<Object> copy_result =
      Execution::CallScript(isolate, copy_fun, global,
                            isolate->factory()->empty_fixed_array())
          .ToHandleChecked();

  CHECK_EQ(6 * 1999999, Cast<String>(copy_result)->length());
  DirectHandle<Object> property = JSReceiver::GetDataProperty(
      isolate, isolate->global_object(), f->NewStringFromAsciiChecked("s"));
  CHECK(isolate->heap()->InSpace(Cast<HeapObject>(*property), LO_SPACE));
  property = JSReceiver::GetDataProperty(isolate, isolate->global_object(),
                                         f->NewStringFromAsciiChecked("t"));
  CHECK(isolate->heap()->InSpace(Cast<HeapObject>(*property), LO_SPACE));
// Make sure we do not serialize too much.
#ifdef DEBUG
  CHECK_LT(cache->length(), 24100000);
#else
  // Make sure we don't include the source string.
  CHECK_LT(cache->length(), 13000000);
#endif

  delete cache;
}

TEST_F(SerializeTest, CodeSerializerThreeBigStrings) {
  Isolate* isolate = i_isolate();
  Factory* f = isolate->factory();
  isolate->compilation_cache()
      ->DisableScriptAndEval();  // Disable same-isolate code cache.

  v8::HandleScope scope(v8_isolate());

  const int32_t length_of_a = kMaxRegularHeapObjectSize * 2;
  const int32_t length_of_b = kMaxRegularHeapObjectSize / 2;
  const int32_t length_of_c = kMaxRegularHeapObjectSize / 2;

  std::string source_a = ConstructSource("var a = \"", "a", "\";", length_of_a);
  Handle<String> source_a_str =
      f->NewStringFromUtf8(source_a).ToHandleChecked();

  std::string source_b = ConstructSource("var b = \"", "b", "\";", length_of_b);
  Handle<String> source_b_str =
      f->NewStringFromUtf8(source_b).ToHandleChecked();

  std::string source_c = ConstructSource("var c = \"", "c", "\";", length_of_c);
  Handle<String> source_c_str =
      f->NewStringFromUtf8(source_c).ToHandleChecked();

  Handle<String> source_str =
      f->NewConsString(
           f->NewConsString(source_a_str, source_b_str).ToHandleChecked(),
           source_c_str)
          .ToHandleChecked();

  DirectHandle<JSObject> global(isolate->context()->global_object(), isolate);
  AlignedCachedData* cache = nullptr;

  DirectHandle<SharedFunctionInfo> orig =
      CompileScriptAndProduceCache(isolate, source_str, ScriptDetails(), &cache,
                                   v8::ScriptCompiler::kNoCompileOptions);

  DirectHandle<SharedFunctionInfo> copy;
  {
    DisallowCompilation no_compile_expected(isolate);
    copy = CompileScript(isolate, source_str, ScriptDetails(), cache,
                         v8::ScriptCompiler::kConsumeCodeCache);
  }
  CHECK_NE(*orig, *copy);

  DirectHandle<JSFunction> copy_fun =
      Factory::JSFunctionBuilder{isolate, copy, isolate->native_context()}
          .Build();

  USE(Execution::CallScript(isolate, copy_fun, global,
                            isolate->factory()->empty_fixed_array()));

  v8::Maybe<int32_t> result =
      CompileRun(v8_isolate(), "(a + b).length")
          ->Int32Value(v8_isolate()->GetCurrentContext());
  CHECK_EQ(length_of_a + length_of_b, result.FromJust());
  result = CompileRun(v8_isolate(), "(b + c).length")
               ->Int32Value(v8_isolate()->GetCurrentContext());
  CHECK_EQ(length_of_b + length_of_c, result.FromJust());
  Heap* heap = isolate->heap();
  v8::Local<v8::String> result_str =
      CompileRun(v8_isolate(), "a")
          ->ToString(v8_isolate()->GetCurrentContext())
          .ToLocalChecked();
  CHECK(heap->InSpace(*v8::Utils::OpenDirectHandle(*result_str), LO_SPACE));
  result_str = CompileRun(v8_isolate(), "b")
                   ->ToString(v8_isolate()->GetCurrentContext())
                   .ToLocalChecked();
  CHECK(heap->InSpace(*v8::Utils::OpenDirectHandle(*result_str), OLD_SPACE));

  result_str = CompileRun(v8_isolate(), "c")
                   ->ToString(v8_isolate()->GetCurrentContext())
                   .ToLocalChecked();
  CHECK(heap->InSpace(*v8::Utils::OpenDirectHandle(*result_str), OLD_SPACE));

  delete cache;
}

class SerializerOneByteResource
    : public v8::String::ExternalOneByteStringResource {
 public:
  SerializerOneByteResource(const char* data, size_t length)
      : data_(data), length_(length), dispose_count_(0) {}
  const char* data() const override { return data_; }
  size_t length() const override { return length_; }
  void Dispose() override { dispose_count_++; }
  int dispose_count() { return dispose_count_; }
  void reset_dispose_count() { dispose_count_ = 0; }

 private:
  const char* data_;
  size_t length_;
  int dispose_count_;
};

class SerializerTwoByteResource : public v8::String::ExternalStringResource {
 public:
  SerializerTwoByteResource(const uint16_t* data, size_t length)
      : data_(data), length_(length), dispose_count_(0) {}
  ~SerializerTwoByteResource() override { DeleteArray<const uint16_t>(data_); }

  const uint16_t* data() const override { return data_; }
  size_t length() const override { return length_; }
  void Dispose() override { dispose_count_++; }
  int dispose_count() { return dispose_count_; }
  void reset_dispose_count() { dispose_count_ = 0; }

 private:
  const uint16_t* data_;
  size_t length_;
  int dispose_count_;
};

TEST_F(SerializeTest, CodeSerializerExternalString) {
  Isolate* isolate = i_isolate();
  isolate->compilation_cache()
      ->DisableScriptAndEval();  // Disable same-isolate code cache.

  v8::HandleScope scope(v8_isolate());

  // Obtain external internalized one-byte string.
  Handle<String> one_byte_string =
      isolate->factory()->NewStringFromAsciiChecked("one_byte");
  one_byte_string = isolate->factory()->InternalizeString(one_byte_string);
  CHECK(String::MakeExternal(
      isolate, one_byte_string,
      new OwningExternalOneByteStringResource(*one_byte_string)));
  CHECK(IsExternalOneByteString(*one_byte_string));
  CHECK(IsInternalizedString(*one_byte_string));

  // Obtain external internalized two-byte string.
  const char16_t kTwoByte[] = u"two_byte 🤓";
  std::vector<uint16_t> two_byte(kTwoByte, kTwoByte + arraysize(kTwoByte) - 1);
  Handle<String> two_byte_string =
      isolate->factory()
          ->NewStringFromTwoByte(base::VectorOf(two_byte))
          .ToHandleChecked();
  two_byte_string = isolate->factory()->InternalizeString(two_byte_string);
  CHECK(
      String::MakeExternal(isolate, two_byte_string,
                           new OwningExternalStringResource(*two_byte_string)));
  CHECK(IsExternalTwoByteString(*two_byte_string));
  CHECK(IsInternalizedString(*two_byte_string));

  const char* source =
      "var o = {}               \n"
      "o.one_byte = 7;          \n"
      "o.two_byte = 8;          \n"
      "o.one_byte + o.two_byte; \n";
  Handle<String> source_string =
      isolate->factory()->NewStringFromUtf8(source).ToHandleChecked();

  DirectHandle<JSObject> global(isolate->context()->global_object(), isolate);
  AlignedCachedData* cache = nullptr;

  DirectHandle<SharedFunctionInfo> orig = CompileScriptAndProduceCache(
      isolate, source_string, ScriptDetails(), &cache,
      v8::ScriptCompiler::kNoCompileOptions);

  DirectHandle<SharedFunctionInfo> copy;
  {
    DisallowCompilation no_compile_expected(isolate);
    copy = CompileScript(isolate, source_string, ScriptDetails(), cache,
                         v8::ScriptCompiler::kConsumeCodeCache);
  }
  CHECK_NE(*orig, *copy);

  DirectHandle<JSFunction> copy_fun =
      Factory::JSFunctionBuilder{isolate, copy, isolate->native_context()}
          .Build();

  DirectHandle<Object> copy_result =
      Execution::CallScript(isolate, copy_fun, global,
                            isolate->factory()->empty_fixed_array())
          .ToHandleChecked();

  CHECK_EQ(15.0, Object::NumberValue(*copy_result));

  delete cache;
}

namespace {

// The addresses of these resources are registered as API external references
// below, so that ObjectSerializer::SerializeExternalString() takes the "known
// resource" path for the strings backed by them. This is the state an embedder
// ends up in when it externalizes strings it also hands to the compiler, e.g.
// builtin module sources that are later turned into a code cache.
constexpr char kExternalCodeCacheSource[] =
    "function f() { return 'abc'; }; f() + 'def';";
constexpr char kExternalCodeCacheName[] = "external-script-name";

SerializerOneByteResource external_code_cache_source_resource(
    kExternalCodeCacheSource, sizeof(kExternalCodeCacheSource) - 1);
SerializerOneByteResource external_code_cache_name_resource(
    kExternalCodeCacheName, sizeof(kExternalCodeCacheName) - 1);

const intptr_t external_code_cache_references[] = {
    reinterpret_cast<intptr_t>(&external_code_cache_source_resource),
    reinterpret_cast<intptr_t>(&external_code_cache_name_resource), 0};

}  // namespace

// Serializing a live cached ExternalString must leave its resource_data_
// (cached data pointer) external pointer handle intact, so that reads of the
// string's characters from generated code keep working afterwards.
TEST_F(UninitializedSerializeTest,
       CodeSerializerExternalStringResourceDataRestored) {
  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = array_buffer_allocator();
  create_params.external_references = external_code_cache_references;
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  {
    v8::Isolate::Scope isolate_scope(isolate);
    v8::HandleScope scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(isolate);
    v8::Context::Scope context_scope(context);

    v8::Local<v8::String> source_string =
        v8::String::NewExternalOneByte(isolate,
                                       &external_code_cache_source_resource)
            .ToLocalChecked();
    v8::Local<v8::String> name_string =
        v8::String::NewExternalOneByte(isolate,
                                       &external_code_cache_name_resource)
            .ToLocalChecked();
    // Only cached external strings have a resource_data_ field.
    CHECK(!Cast<ExternalString>(*Utils::OpenDirectHandle(*source_string))
               ->is_uncached());
    CHECK(!Cast<ExternalString>(*Utils::OpenDirectHandle(*name_string))
               ->is_uncached());

    v8::ScriptCompiler::Source source(source_string, {name_string});
    v8::Local<v8::UnboundScript> script =
        v8::ScriptCompiler::CompileUnboundScript(
            isolate, &source, v8::ScriptCompiler::kEagerCompile)
            .ToLocalChecked();

    // Serializes the script name in every build, and additionally the script
    // source in DEBUG builds - CodeSerializer::Serialize() only attaches the
    // source instead of serializing it when DEBUG is not defined. Both strings
    // stay live in this isolate afterwards.
    std::unique_ptr<v8::ScriptCompiler::CachedData> cache(
        v8::ScriptCompiler::CreateCodeCache(script));
    CHECK(cache);

    // Read the character data of both strings from generated code.
    v8::Local<v8::Object> global = context->Global();
    CHECK(global->Set(context, v8_str(isolate, "source"), source_string)
              .FromJust());
    CHECK(
        global->Set(context, v8_str(isolate, "name"), name_string).FromJust());
    ExpectTrue(isolate, "source.startsWith('function f()')");
    ExpectTrue(isolate, "source.indexOf('def') > 0");
    ExpectTrue(isolate, "name.startsWith('external-script')");
  }
  isolate->Dispose();
}

// The resource of an external string is restored from the code cache.
TEST_F(UninitializedSerializeTest, CodeSerializerExternalStringRoundTrip) {
  // Off-thread deserialization doesn't support external strings with API
  // resources.
  FlagScope<bool> stress_background_compile(&v8_flags.stress_background_compile,
                                            false);
  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = array_buffer_allocator();
  create_params.external_references = external_code_cache_references;

  v8::ScriptCompiler::CachedData* cache;
  v8::Isolate* isolate1 = v8::Isolate::New(create_params);
  {
    v8::Isolate::Scope isolate_scope(isolate1);
    v8::HandleScope scope(isolate1);
    v8::Local<v8::Context> context = v8::Context::New(isolate1);
    v8::Context::Scope context_scope(context);

    v8::Local<v8::String> name_string =
        v8::String::NewExternalOneByte(isolate1,
                                       &external_code_cache_name_resource)
            .ToLocalChecked();
    v8::ScriptCompiler::Source source(
        v8_str(isolate1, kExternalCodeCacheSource), {name_string});
    v8::Local<v8::UnboundScript> script =
        v8::ScriptCompiler::CompileUnboundScript(
            isolate1, &source, v8::ScriptCompiler::kEagerCompile)
            .ToLocalChecked();
    cache = v8::ScriptCompiler::CreateCodeCache(script);
  }
  isolate1->Dispose();

  v8::Isolate* isolate2 = v8::Isolate::New(create_params);
  {
    v8::Isolate::Scope isolate_scope(isolate2);
    v8::HandleScope scope(isolate2);
    v8::Local<v8::Context> context = v8::Context::New(isolate2);
    v8::Context::Scope context_scope(context);

    // Without an origin, the script name is taken from the code cache.
    v8::ScriptCompiler::Source source(
        v8_str(isolate2, kExternalCodeCacheSource), cache);
    v8::Local<v8::UnboundScript> script =
        v8::ScriptCompiler::CompileUnboundScript(
            isolate2, &source, v8::ScriptCompiler::kConsumeCodeCache)
            .ToLocalChecked();
    CHECK(!source.GetCachedData()->rejected);
    v8::Local<v8::Value> name = script->GetScriptName();
    CHECK(name->IsString());
    CHECK(name.As<v8::String>()->GetExternalOneByteStringResource() ==
          &external_code_cache_name_resource);
    v8::Local<v8::Value> result =
        script->BindToCurrentContext()->Run(context).ToLocalChecked();
    CHECK(result->StrictEquals(v8_str(isolate2, "abcdef")));
  }
  isolate2->Dispose();
}

TEST_F(SerializeTest, CodeSerializerLargeExternalString) {
  Isolate* isolate = i_isolate();
  isolate->compilation_cache()
      ->DisableScriptAndEval();  // Disable same-isolate code cache.

  Factory* f = isolate->factory();

  v8::HandleScope scope(v8_isolate());

  // Create a huge external internalized string to use as variable name.
  std::string string = ConstructSource("", "abcdef", "", 999999);
  Handle<String> name = f->NewStringFromUtf8(string).ToHandleChecked();
  name = f->InternalizeString(name);
  CHECK(String::MakeExternal(isolate, name,
                             new OwningExternalOneByteStringResource(string)));
  CHECK(IsExternalOneByteString(*name));
  CHECK(IsInternalizedString(*name));
  CHECK(isolate->heap()->InSpace(*name, LO_SPACE));

  // Create the source, which is "var <literal> = 42; <literal>".
  Handle<String> source_str =
      f->NewConsString(
           f->NewConsString(f->NewStringFromAsciiChecked("var "), name)
               .ToHandleChecked(),
           f->NewConsString(f->NewStringFromAsciiChecked(" = 42; "), name)
               .ToHandleChecked())
          .ToHandleChecked();

  DirectHandle<JSObject> global(isolate->context()->global_object(), isolate);
  AlignedCachedData* cache = nullptr;

  DirectHandle<SharedFunctionInfo> orig =
      CompileScriptAndProduceCache(isolate, source_str, ScriptDetails(), &cache,
                                   v8::ScriptCompiler::kNoCompileOptions);

  DirectHandle<SharedFunctionInfo> copy;
  {
    DisallowCompilation no_compile_expected(isolate);
    copy = CompileScript(isolate, source_str, ScriptDetails(), cache,
                         v8::ScriptCompiler::kConsumeCodeCache);
  }
  CHECK_NE(*orig, *copy);

  DirectHandle<JSFunction> copy_fun =
      Factory::JSFunctionBuilder{isolate, copy, isolate->native_context()}
          .Build();

  DirectHandle<Object> copy_result =
      Execution::CallScript(isolate, copy_fun, global,
                            isolate->factory()->empty_fixed_array())
          .ToHandleChecked();

  CHECK_EQ(42.0, Object::NumberValue(*copy_result));

  delete cache;
}

TEST_F(SerializeTest, CodeSerializerExternalScriptName) {
  Isolate* isolate = i_isolate();
  isolate->compilation_cache()
      ->DisableScriptAndEval();  // Disable same-isolate code cache.

  Factory* f = isolate->factory();

  v8::HandleScope scope(v8_isolate());

  const char* source =
      "var a = [1, 2, 3, 4];"
      "a.reduce(function(x, y) { return x + y }, 0)";

  Handle<String> source_string = f->NewStringFromUtf8(source).ToHandleChecked();

  Handle<String> name =
      f->NewExternalStringFromOneByte(
           new OwningExternalOneByteStringResource("one_byte"))
          .ToHandleChecked();
  CHECK(IsExternalOneByteString(*name));
  CHECK(!IsInternalizedString(*name));

  DirectHandle<JSObject> global(isolate->context()->global_object(), isolate);
  AlignedCachedData* cache = nullptr;

  DirectHandle<SharedFunctionInfo> orig = CompileScriptAndProduceCache(
      isolate, source_string, ScriptDetails(name), &cache,
      v8::ScriptCompiler::kNoCompileOptions);

  DirectHandle<SharedFunctionInfo> copy;
  {
    DisallowCompilation no_compile_expected(isolate);
    copy = CompileScript(isolate, source_string, ScriptDetails(name), cache,
                         v8::ScriptCompiler::kConsumeCodeCache);
  }
  CHECK_NE(*orig, *copy);

  DirectHandle<JSFunction> copy_fun =
      Factory::JSFunctionBuilder{isolate, copy, isolate->native_context()}
          .Build();

  DirectHandle<Object> copy_result =
      Execution::CallScript(isolate, copy_fun, global,
                            isolate->factory()->empty_fixed_array())
          .ToHandleChecked();

  CHECK_EQ(10.0, Object::NumberValue(*copy_result));

  delete cache;
}

static bool toplevel_test_code_event_found = false;

static void SerializerLogEventListener(const v8::JitCodeEvent* event) {
  if (event->type == v8::JitCodeEvent::CODE_ADDED &&
      (memcmp(event->name.str, "Script:~ test", 13) == 0 ||
       memcmp(event->name.str, "Script: test", 12) == 0)) {
    toplevel_test_code_event_found = true;
  }
}

v8::ScriptCompiler::CachedData* CompileRunAndProduceCache(
    v8::Isolate* isolate, const char* js_source, CodeCacheType cacheType) {
  v8::ScriptCompiler::CachedData* cache;
  {
    v8::Isolate::Scope iscope(isolate);
    v8::HandleScope scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(isolate);
    v8::Context::Scope context_scope(context);

    v8::Local<v8::String> source_str = v8_str(isolate, js_source);
    v8::ScriptOrigin origin(v8_str(isolate, "test"));
    v8::ScriptCompiler::Source source(source_str, origin);
    v8::ScriptCompiler::CompileOptions options;
    switch (cacheType) {
      case CodeCacheType::kEager:
        options = v8::ScriptCompiler::kEagerCompile;
        break;
      case CodeCacheType::kLazy:
      case CodeCacheType::kAfterExecute:
        options = v8::ScriptCompiler::kNoCompileOptions;
        break;
      default:
        UNREACHABLE();
    }
    v8::Local<v8::UnboundScript> script =
        v8::ScriptCompiler::CompileUnboundScript(isolate, &source, options)
            .ToLocalChecked();

    if (cacheType != CodeCacheType::kAfterExecute) {
      cache = ScriptCompiler::CreateCodeCache(script);
    }

    v8::Local<v8::Value> result = script->BindToCurrentContext()
                                      ->Run(isolate->GetCurrentContext())
                                      .ToLocalChecked();
    v8::Local<v8::String> result_string =
        result->ToString(isolate->GetCurrentContext()).ToLocalChecked();
    CHECK(result_string
              ->Equals(isolate->GetCurrentContext(), v8_str(isolate, "abcdef"))
              .FromJust());

    if (cacheType == CodeCacheType::kAfterExecute) {
      cache = ScriptCompiler::CreateCodeCache(script);
    }
    CHECK(cache);
  }
  return cache;
}

v8::ScriptCompiler::CachedData* CompileRunAndProduceCache(
    const char* js_source, CodeCacheType cacheType = CodeCacheType::kLazy) {
  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = array_buffer_allocator();
  v8::Isolate* isolate1 = v8::Isolate::New(create_params);
  v8::ScriptCompiler::CachedData* cache =
      CompileRunAndProduceCache(isolate1, js_source, cacheType);
  isolate1->Dispose();
  return cache;
}

TEST_F(UninitializedSerializeTest, CodeSerializerIsolates) {
  const char* js_source = "function f() { return 'abc'; }; f() + 'def'";
  v8::ScriptCompiler::CachedData* cache = CompileRunAndProduceCache(js_source);

  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = array_buffer_allocator();
  v8::Isolate* isolate2 = v8::Isolate::New(create_params);
  isolate2->SetJitCodeEventHandler(v8::kJitCodeEventDefault,
                                   SerializerLogEventListener);
  toplevel_test_code_event_found = false;
  {
    v8::Isolate::Scope iscope(isolate2);
    v8::HandleScope scope(isolate2);
    v8::Local<v8::Context> context = v8::Context::New(isolate2);
    v8::Context::Scope context_scope(context);

    v8::Local<v8::String> source_str = v8_str(isolate2, js_source);
    v8::ScriptOrigin origin(v8_str(isolate2, "test"));
    v8::ScriptCompiler::Source source(source_str, origin, cache);
    v8::Local<v8::UnboundScript> script;
    {
      DisallowCompilation no_compile(reinterpret_cast<Isolate*>(isolate2));
      script = v8::ScriptCompiler::CompileUnboundScript(
                   isolate2, &source, v8::ScriptCompiler::kConsumeCodeCache)
                   .ToLocalChecked();
    }
    CHECK(!cache->rejected);
    v8::Local<v8::Value> result = script->BindToCurrentContext()
                                      ->Run(isolate2->GetCurrentContext())
                                      .ToLocalChecked();
    CHECK(
        result->ToString(isolate2->GetCurrentContext())
            .ToLocalChecked()
            ->Equals(isolate2->GetCurrentContext(), v8_str(isolate2, "abcdef"))
            .FromJust());
  }
  CHECK(toplevel_test_code_event_found);
  isolate2->Dispose();
}

TEST_F(UninitializedSerializeTest, CodeSerializerIsolatesEager) {
  const char* js_source =
      "function f() {"
      "  return function g() {"
      "    return 'abc';"
      "  }"
      "}"
      "f()() + 'def'";
  v8::ScriptCompiler::CachedData* cache =
      CompileRunAndProduceCache(js_source, CodeCacheType::kEager);

  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = array_buffer_allocator();
  v8::Isolate* isolate2 = v8::Isolate::New(create_params);
  isolate2->SetJitCodeEventHandler(v8::kJitCodeEventDefault,
                                   SerializerLogEventListener);
  toplevel_test_code_event_found = false;
  {
    v8::Isolate::Scope iscope(isolate2);
    v8::HandleScope scope(isolate2);
    v8::Local<v8::Context> context = v8::Context::New(isolate2);
    v8::Context::Scope context_scope(context);

    v8::Local<v8::String> source_str = v8_str(isolate2, js_source);
    v8::ScriptOrigin origin(v8_str(isolate2, "test"));
    v8::ScriptCompiler::Source source(source_str, origin, cache);
    v8::Local<v8::UnboundScript> script;
    {
      DisallowCompilation no_compile(reinterpret_cast<Isolate*>(isolate2));
      script = v8::ScriptCompiler::CompileUnboundScript(
                   isolate2, &source, v8::ScriptCompiler::kConsumeCodeCache)
                   .ToLocalChecked();
    }
    CHECK(!cache->rejected);
    v8::Local<v8::Value> result = script->BindToCurrentContext()
                                      ->Run(isolate2->GetCurrentContext())
                                      .ToLocalChecked();
    CHECK(
        result->ToString(isolate2->GetCurrentContext())
            .ToLocalChecked()
            ->Equals(isolate2->GetCurrentContext(), v8_str(isolate2, "abcdef"))
            .FromJust());
  }
  CHECK(toplevel_test_code_event_found);
  isolate2->Dispose();
}

TEST_F(UninitializedSerializeTest, CodeSerializerAfterExecute) {
  const char* js_source = "function f() { return 'abc'; }; f() + 'def'";
  v8::ScriptCompiler::CachedData* cache =
      CompileRunAndProduceCache(js_source, CodeCacheType::kAfterExecute);

  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = array_buffer_allocator();
  v8::Isolate* isolate2 = v8::Isolate::New(create_params);
  Isolate* i_isolate2 = reinterpret_cast<Isolate*>(isolate2);

  {
    v8::Isolate::Scope iscope(isolate2);
    v8::HandleScope scope(isolate2);
    v8::Local<v8::Context> context = v8::Context::New(isolate2);
    v8::Context::Scope context_scope(context);

    v8::Local<v8::String> source_str = v8_str(isolate2, js_source);
    v8::ScriptOrigin origin(v8_str(isolate2, "test"));
    v8::ScriptCompiler::Source source(source_str, origin, cache);
    v8::Local<v8::UnboundScript> script;
    {
      DisallowCompilation no_compile_expected(i_isolate2);
      script = v8::ScriptCompiler::CompileUnboundScript(
                   isolate2, &source, v8::ScriptCompiler::kConsumeCodeCache)
                   .ToLocalChecked();
    }
    CHECK(!cache->rejected);

    DirectHandle<SharedFunctionInfo> sfi = v8::Utils::OpenDirectHandle(*script);
    CHECK(sfi->HasBytecodeArray());

    {
      DisallowCompilation no_compile_expected(i_isolate2);
      v8::Local<v8::Value> result = script->BindToCurrentContext()
                                        ->Run(isolate2->GetCurrentContext())
                                        .ToLocalChecked();
      v8::Local<v8::String> result_string =
          result->ToString(isolate2->GetCurrentContext()).ToLocalChecked();
      CHECK(result_string
                ->Equals(isolate2->GetCurrentContext(),
                         v8_str(isolate2, "abcdef"))
                .FromJust());
    }
  }
  isolate2->Dispose();
}

TEST_F(UninitializedSerializeTest, CodeSerializerEmptyContextDependency) {
  FlagScope<bool> allow_natives_syntax(&v8_flags.allow_natives_syntax, true);
  FlagScope<bool> empty_context_extension_dep(
      &v8_flags.empty_context_extension_dep, true);

  const char* js_source = R"(
    function f() {
      var foo = 'abc';
      function g(src) {
        eval(src);
        return foo;
      }
      return g;
    };
    var g = f();
    %PrepareFunctionForOptimization(g);
    g('') + 'def';
    %OptimizeFunctionOnNextCall(g);
    g('') + 'def';
  )";
  v8::ScriptCompiler::CachedData* cache =
      CompileRunAndProduceCache(js_source, CodeCacheType::kAfterExecute);

  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = array_buffer_allocator();
  v8::Isolate* isolate2 = v8::Isolate::New(create_params);

  {
    v8::Isolate::Scope iscope(isolate2);
    v8::HandleScope scope(isolate2);
    v8::Local<v8::Context> context = v8::Context::New(isolate2);
    v8::Context::Scope context_scope(context);

    v8::Local<v8::String> source_str = v8_str(isolate2, js_source);
    v8::ScriptOrigin origin(v8_str(isolate2, "test"));
    v8::ScriptCompiler::Source source(source_str, origin, cache);
    v8::Local<v8::UnboundScript> script;
    {
      script = v8::ScriptCompiler::CompileUnboundScript(
                   isolate2, &source, v8::ScriptCompiler::kConsumeCodeCache)
                   .ToLocalChecked();
    }
    CHECK(!cache->rejected);

    DirectHandle<SharedFunctionInfo> sfi = v8::Utils::OpenDirectHandle(*script);
    CHECK(sfi->HasBytecodeArray());

    {
      v8::Local<v8::Value> result = script->BindToCurrentContext()
                                        ->Run(isolate2->GetCurrentContext())
                                        .ToLocalChecked();
      v8::Local<v8::String> result_string =
          result->ToString(isolate2->GetCurrentContext()).ToLocalChecked();
      CHECK(result_string
                ->Equals(isolate2->GetCurrentContext(),
                         v8_str(isolate2, "abcdef"))
                .FromJust());
    }
  }
  isolate2->Dispose();
}

TEST_F(UninitializedSerializeTest, CodeSerializerFlagChange) {
  const char* js_source = "function f() { return 'abc'; }; f() + 'def'";
  v8::ScriptCompiler::CachedData* cache = CompileRunAndProduceCache(js_source);

  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = array_buffer_allocator();
  v8::Isolate* isolate2 = v8::Isolate::New(create_params);

  FlagScope<bool> allow_natives_syntax(
      &v8_flags.allow_natives_syntax,
      true);  // Flag change should trigger cache reject.
  FlagList::EnforceFlagImplications();
  {
    v8::Isolate::Scope iscope(isolate2);
    v8::HandleScope scope(isolate2);
    v8::Local<v8::Context> context = v8::Context::New(isolate2);
    v8::Context::Scope context_scope(context);

    v8::Local<v8::String> source_str = v8_str(isolate2, js_source);
    v8::ScriptOrigin origin(v8_str(isolate2, "test"));
    v8::ScriptCompiler::Source source(source_str, origin, cache);
    v8::ScriptCompiler::CompileUnboundScript(
        isolate2, &source, v8::ScriptCompiler::kConsumeCodeCache)
        .ToLocalChecked();
    CHECK(cache->rejected);
  }
  isolate2->Dispose();
}

TEST_F(UninitializedSerializeTest, CachedDataCompatibilityCheck) {
  {
    v8::Isolate::CreateParams create_params;
    create_params.array_buffer_allocator = array_buffer_allocator();
    v8::Isolate* isolate = v8::Isolate::New(create_params);
    // Hand-craft a zero-filled cached data which cannot be valid.
    int length = 64;
    uint8_t* payload = new uint8_t[length];
    memset(payload, 0, length);
    v8::ScriptCompiler::CachedData cache(
        payload, length, v8::ScriptCompiler::CachedData::BufferOwned);
    {
      v8::Isolate::Scope iscope(isolate);
      v8::ScriptCompiler::CachedData::CompatibilityCheckResult result =
          cache.CompatibilityCheck(isolate);
      CHECK_NE(result, v8::ScriptCompiler::CachedData::kSuccess);
    }
    isolate->Dispose();
  }

  const char* js_source = "function f() { return 'abc'; }; f() + 'def'";
  std::unique_ptr<v8::ScriptCompiler::CachedData> cache;
  {
    v8::Isolate::CreateParams create_params;
    create_params.array_buffer_allocator = array_buffer_allocator();
    v8::Isolate* isolate = v8::Isolate::New(create_params);
    {
      v8::Isolate::Scope iscope(isolate);
      v8::HandleScope scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      v8::ScriptCompiler::Source source(v8_str(isolate, js_source),
                                        {v8_str(isolate, "test")});
      v8::Local<v8::UnboundScript> script =
          v8::ScriptCompiler::CompileUnboundScript(
              isolate, &source, v8::ScriptCompiler::kEagerCompile)
              .ToLocalChecked();
      cache.reset(ScriptCompiler::CreateCodeCache(script));
    }
    isolate->Dispose();
  }

  {
    v8::Isolate::CreateParams create_params;
    create_params.array_buffer_allocator = array_buffer_allocator();
    v8::Isolate* isolate = v8::Isolate::New(create_params);
    {
      v8::Isolate::Scope iscope(isolate);
      v8::ScriptCompiler::CachedData::CompatibilityCheckResult result =
          cache->CompatibilityCheck(isolate);
      CHECK_EQ(result, v8::ScriptCompiler::CachedData::kSuccess);
    }
    isolate->Dispose();
  }

  {
    FlagScope<bool> allow_natives_syntax(
        &v8_flags.allow_natives_syntax,
        true);  // Flag change should trigger cache reject.
    FlagList::EnforceFlagImplications();
    v8::Isolate::CreateParams create_params;
    create_params.array_buffer_allocator = array_buffer_allocator();
    v8::Isolate* isolate = v8::Isolate::New(create_params);
    {
      v8::Isolate::Scope iscope(isolate);
      v8::ScriptCompiler::CachedData::CompatibilityCheckResult result =
          cache->CompatibilityCheck(isolate);
      CHECK_EQ(result, v8::ScriptCompiler::CachedData::kFlagsMismatch);
    }
    isolate->Dispose();
  }
}

TEST_F(UninitializedSerializeTest, CodeSerializerEmbedderString) {
  const char* js_source = "function f() { return 'abc'; }; f() + 'def'";
  std::unique_ptr<v8::ScriptCompiler::CachedData> empty_embedder_cache;
  std::unique_ptr<v8::ScriptCompiler::CachedData> custom_embedder_cache;

  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = array_buffer_allocator();
  v8::Isolate* isolate = v8::Isolate::New(create_params);

  {
    ScopedVersionEmbedderString embedder("");
    empty_embedder_cache.reset(
        CompileRunAndProduceCache(isolate, js_source, CodeCacheType::kLazy));
    CHECK_EQ(empty_embedder_cache->CompatibilityCheck(isolate),
             v8::ScriptCompiler::CachedData::kSuccess);
  }

  {
    ScopedVersionEmbedderString embedder("-test");
    CHECK_EQ(empty_embedder_cache->CompatibilityCheck(isolate),
             v8::ScriptCompiler::CachedData::kVersionMismatch);
    custom_embedder_cache.reset(
        CompileRunAndProduceCache(isolate, js_source, CodeCacheType::kLazy));
    CHECK_EQ(custom_embedder_cache->CompatibilityCheck(isolate),
             v8::ScriptCompiler::CachedData::kSuccess);
  }

  {
    ScopedVersionEmbedderString embedder("-test.2");
    CHECK_EQ(custom_embedder_cache->CompatibilityCheck(isolate),
             v8::ScriptCompiler::CachedData::kVersionMismatch);
  }

  isolate->Dispose();
}

// The trusted section must be part of the payload.
TEST_F(SerializeTest, CodeSerializerTrustedSectionLengthMismatch) {
  std::unique_ptr<v8::ScriptCompiler::CachedData> cache(
      CompileRunAndProduceCache("'abcdef'"));
  Address header = reinterpret_cast<Address>(cache->data);
  base::WriteLittleEndianValue<uint32_t>(
      header + SerializedCodeData::kTrustedPayloadLengthOffset,
      base::ReadLittleEndianValue<uint32_t>(
          header + SerializedCodeData::kPayloadLengthOffset) +
          1);
  CHECK_EQ(cache->CompatibilityCheck(v8_isolate()),
           v8::ScriptCompiler::CachedData::kLengthMismatch);
}

// The checksum covers the trusted section.
TEST_F(SerializeTest, CodeSerializerTrustedSectionBitFlip) {
  FlagScope<bool> verify_snapshot_checksum(
      &i::v8_flags.verify_snapshot_checksum, true);
  std::unique_ptr<v8::ScriptCompiler::CachedData> cache(
      CompileRunAndProduceCache("'abcdef'"));
  const_cast<uint8_t*>(cache->data)[SerializedCodeData::kHeaderSize] ^= 0x40;
  CHECK_EQ(cache->CompatibilityCheck(v8_isolate()),
           v8::ScriptCompiler::CachedData::kChecksumMismatch);
}

TEST_F(UninitializedSerializeTest, CodeSerializerBitFlip) {
  FlagScope<bool> verify_snapshot_checksum(
      &i::v8_flags.verify_snapshot_checksum, true);
  const char* js_source = "function f() { return 'abc'; }; f() + 'def'";
  v8::ScriptCompiler::CachedData* cache = CompileRunAndProduceCache(js_source);

  // Arbitrary bit flip.
  int arbitrary_spot = 237;
  CHECK_LT(arbitrary_spot, cache->length);
  const_cast<uint8_t*>(cache->data)[arbitrary_spot] ^= 0x40;

  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = array_buffer_allocator();
  v8::Isolate* isolate2 = v8::Isolate::New(create_params);
  {
    v8::Isolate::Scope iscope(isolate2);
    v8::HandleScope scope(isolate2);
    v8::Local<v8::Context> context = v8::Context::New(isolate2);
    v8::Context::Scope context_scope(context);

    v8::Local<v8::String> source_str = v8_str(isolate2, js_source);
    v8::ScriptOrigin origin(v8_str(isolate2, "test"));
    v8::ScriptCompiler::Source source(source_str, origin, cache);
    v8::ScriptCompiler::CompileUnboundScript(
        isolate2, &source, v8::ScriptCompiler::kConsumeCodeCache)
        .ToLocalChecked();
    CHECK(cache->rejected);
  }
  isolate2->Dispose();
}

namespace {
v8::Local<v8::UnboundScript> ConsumeCodeCache(
    v8::Isolate* isolate, const char* js_source,
    v8::ScriptCompiler::CachedData* cache) {
  v8::ScriptCompiler::Source source(v8_str(isolate, js_source),
                                    {v8_str(isolate, "test")}, cache);
  v8::Local<v8::UnboundScript> script =
      v8::ScriptCompiler::CompileUnboundScript(
          isolate, &source, v8::ScriptCompiler::kConsumeCodeCache)
          .ToLocalChecked();
  CHECK(!cache->rejected);
  return script;
}
}  // namespace

#ifdef V8_ENABLE_SANDBOX
// Objects from the trusted section refer to the untrusted section, and the
// SharedFunctionInfo and BytecodeWrapper share one export.
TEST_F(SerializeTest, CodeSerializerTrustedSectionRoundTrip) {
  const char* js_source = "function f() { function g() {} }; 'abcdef'";
  v8::ScriptCompiler::CachedData* cache = CompileRunAndProduceCache(js_source);
  Isolate* isolate = i_isolate();
  v8::HandleScope scope(v8_isolate());
  DirectHandle<SharedFunctionInfo> toplevel = v8::Utils::OpenDirectHandle(
      *ConsumeCodeCache(v8_isolate(), js_source, cache));
  Tagged<BytecodeArray> bytecode = toplevel->GetBytecodeArray(isolate);
  CHECK(TrustedHeapLayout::InTrustedSpace(isolate, bytecode));
  CHECK_EQ(bytecode->wrapper()->bytecode(isolate), bytecode);
  SharedFunctionInfo::ScriptIterator it(isolate,
                                        Cast<Script>(toplevel->script()));
  CHECK_EQ(it.Next(), *toplevel);
  Tagged<SharedFunctionInfo> f = it.Next();
  CHECK(
      TrustedHeapLayout::InTrustedSpace(isolate, f->uncompiled_data(isolate)));
  CHECK(IsPreparseData(
      f->uncompiled_data_with_preparse_data(isolate)->preparse_data()));
}
#endif  // V8_ENABLE_SANDBOX

// The job is written as null without modifying the live object.
TEST_F(SerializeTest, CodeSerializerUncompiledDataJob) {
  constexpr Address kJob = 0x1230;
  const char* js_source = "function f() {}; function g() { function h() {} }";
  Isolate* isolate = i_isolate();
  isolate->compilation_cache()->DisableScriptAndEval();
  Factory* factory = isolate->factory();
  v8::HandleScope scope(v8_isolate());
  v8::ScriptCompiler::Source source(v8_str(v8_isolate(), js_source),
                                    {v8_str(v8_isolate(), "test")});
  v8::Local<v8::UnboundScript> script =
      v8::ScriptCompiler::CompileUnboundScript(v8_isolate(), &source)
          .ToLocalChecked();
  DirectHandle<SharedFunctionInfo> toplevel =
      v8::Utils::OpenDirectHandle(*script);
  SharedFunctionInfo::ScriptIterator it(isolate,
                                        Cast<Script>(toplevel->script()));
  CHECK_EQ(it.Next(), *toplevel);
  DirectHandle<SharedFunctionInfo> f(it.Next(), isolate);
  DirectHandle<SharedFunctionInfo> g(it.Next(), isolate);
  DirectHandle<UncompiledDataWithoutPreparseDataWithJob> f_data =
      factory->NewUncompiledDataWithoutPreparseDataWithJob(
          factory->empty_string(), f->StartPosition(), f->EndPosition());
  DirectHandle<UncompiledDataWithPreparseDataAndJob> g_data =
      factory->NewUncompiledDataWithPreparseDataAndJob(
          factory->empty_string(), g->StartPosition(), g->EndPosition(),
          direct_handle(
              g->uncompiled_data_with_preparse_data(isolate)->preparse_data(),
              isolate));
  f_data->set_job(kJob);
  g_data->set_job(kJob);
  f->set_uncompiled_data(*f_data);
  g->set_uncompiled_data(*g_data);

  std::unique_ptr<v8::ScriptCompiler::CachedData> cache(
      v8::ScriptCompiler::CreateCodeCache(script));
  CHECK_EQ(f_data->job(), kJob);
  CHECK_EQ(g_data->job(), kJob);

  toplevel = v8::Utils::OpenDirectHandle(
      *ConsumeCodeCache(v8_isolate(), js_source, cache.release()));
  SharedFunctionInfo::ScriptIterator copy_it(isolate,
                                             Cast<Script>(toplevel->script()));
  CHECK_EQ(copy_it.Next(), *toplevel);
  CHECK_EQ(TrustedCast<UncompiledDataWithoutPreparseDataWithJob>(
               copy_it.Next()->uncompiled_data(isolate))
               ->job(),
           kNullAddress);
  CHECK_EQ(TrustedCast<UncompiledDataWithPreparseDataAndJob>(
               copy_it.Next()->uncompiled_data(isolate))
               ->job(),
           kNullAddress);
}

// InterpreterData is serialized as its bytecode.
TEST_F(SerializeTest, CodeSerializerInterpreterData) {
  FlagScope<bool> interpreted_frames_native_stack(
      &v8_flags.interpreted_frames_native_stack, true);
  const char* js_source = "function f() { return 'abc'; }; f() + 'def'";
  v8::ScriptCompiler::CachedData* cache =
      CompileRunAndProduceCache(js_source, CodeCacheType::kEager);
  i_isolate()->compilation_cache()->DisableScriptAndEval();
  v8::HandleScope scope(v8_isolate());
  // Deserializing creates InterpreterData.
  v8::Local<v8::UnboundScript> script =
      ConsumeCodeCache(v8_isolate(), js_source, cache);
  CHECK(v8::Utils::OpenDirectHandle(*script)->HasInterpreterData(i_isolate()));
  script = ConsumeCodeCache(v8_isolate(), js_source,
                            v8::ScriptCompiler::CreateCodeCache(script));
  CHECK(script->BindToCurrentContext()
            ->Run(context())
            .ToLocalChecked()
            ->StrictEquals(v8_str(v8_isolate(), "abcdef")));
}

TEST_F(UninitializedSerializeTest, CodeSerializerWithHarmonyScoping) {
  const char* source1 = "'use strict'; let x = 'X'";
  const char* source2 = "'use strict'; let y = 'Y'";
  const char* source3 = "'use strict'; x + y";

  v8::ScriptCompiler::CachedData* cache;

  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = array_buffer_allocator();
  v8::Isolate* isolate1 = v8::Isolate::New(create_params);
  {
    v8::Isolate::Scope iscope(isolate1);
    v8::HandleScope scope(isolate1);
    v8::Local<v8::Context> context = v8::Context::New(isolate1);
    v8::Context::Scope context_scope(context);

    CompileRun(isolate1, source1);
    CompileRun(isolate1, source2);

    v8::Local<v8::String> source_str = v8_str(isolate1, source3);
    v8::ScriptOrigin origin(v8_str(isolate1, "test"));
    v8::ScriptCompiler::Source source(source_str, origin);
    v8::Local<v8::UnboundScript> script =
        v8::ScriptCompiler::CompileUnboundScript(
            isolate1, &source, v8::ScriptCompiler::kNoCompileOptions)
            .ToLocalChecked();
    cache = v8::ScriptCompiler::CreateCodeCache(script);
    CHECK(cache);

    v8::Local<v8::Value> result = script->BindToCurrentContext()
                                      ->Run(isolate1->GetCurrentContext())
                                      .ToLocalChecked();
    v8::Local<v8::String> result_str =
        result->ToString(isolate1->GetCurrentContext()).ToLocalChecked();
    CHECK(result_str
              ->Equals(isolate1->GetCurrentContext(), v8_str(isolate1, "XY"))
              .FromJust());
  }
  isolate1->Dispose();

  v8::Isolate* isolate2 = v8::Isolate::New(create_params);
  {
    v8::Isolate::Scope iscope(isolate2);
    v8::HandleScope scope(isolate2);
    v8::Local<v8::Context> context = v8::Context::New(isolate2);
    v8::Context::Scope context_scope(context);

    // Reverse order of prior running scripts.
    CompileRun(isolate2, source2);
    CompileRun(isolate2, source1);

    v8::Local<v8::String> source_str = v8_str(isolate2, source3);
    v8::ScriptOrigin origin(v8_str(isolate2, "test"));
    v8::ScriptCompiler::Source source(source_str, origin, cache);
    v8::Local<v8::UnboundScript> script;
    {
      DisallowCompilation no_compile(reinterpret_cast<Isolate*>(isolate2));
      script = v8::ScriptCompiler::CompileUnboundScript(
                   isolate2, &source, v8::ScriptCompiler::kConsumeCodeCache)
                   .ToLocalChecked();
    }
    v8::Local<v8::Value> result = script->BindToCurrentContext()
                                      ->Run(isolate2->GetCurrentContext())
                                      .ToLocalChecked();
    v8::Local<v8::String> result_str =
        result->ToString(isolate2->GetCurrentContext()).ToLocalChecked();
    CHECK(result_str
              ->Equals(isolate2->GetCurrentContext(), v8_str(isolate2, "XY"))
              .FromJust());
  }
  isolate2->Dispose();
}

TEST_F(SerializeTest, Regress503552) {
  if (!v8_flags.incremental_marking) return;
  // Test that the code serializer can deal with weak cells that form a linked
  // list during incremental marking.
  Isolate* isolate = i_isolate();

  HandleScope scope(isolate);
  Handle<String> source = isolate->factory()->NewStringFromAsciiChecked(
      "function f() {} function g() {}");
  AlignedCachedData* cached_data = nullptr;
  DirectHandle<SharedFunctionInfo> shared = CompileScriptAndProduceCache(
      isolate, source, ScriptDetails(), &cached_data,
      v8::ScriptCompiler::kNoCompileOptions);
  delete cached_data;

  SimulateIncrementalMarking(isolate->heap());

  v8::ScriptCompiler::CachedData* cache_data =
      CodeSerializer::Serialize(isolate, indirect_handle(shared, isolate));
  delete cache_data;
}

static void CodeSerializerMergeDeserializedScript(Isolate* isolate,
                                                  bool retain_toplevel_sfi) {
  FlagScope<bool> stress_background_compile(&v8_flags.stress_background_compile,
                                            false);

  HandleScope outer_scope(isolate);
  Handle<String> source = isolate->factory()->NewStringFromAsciiChecked(
      "(function () {return 123;})");
  AlignedCachedData* cached_data = nullptr;
  DirectHandle<Script> script;
  {
    HandleScope first_compilation_scope(isolate);
    DirectHandle<SharedFunctionInfo> shared = CompileScriptAndProduceCache(
        isolate, source, ScriptDetails(), &cached_data,
        v8::ScriptCompiler::kNoCompileOptions,
        ScriptCompiler::InMemoryCacheResult::kMiss);
    SharedFunctionInfo::EnsureOldForTesting(*shared);
    Handle<Script> local_script(Cast<Script>(shared->script()), isolate);
    script = first_compilation_scope.CloseAndEscape(local_script);
  }

  DirectHandle<HeapObject> retained_toplevel_sfi;
  if (retain_toplevel_sfi) {
    retained_toplevel_sfi = direct_handle(script->infos()
                                              ->get(kFunctionLiteralIdTopLevel)
                                              .GetHeapObjectAssumeWeak(),
                                          isolate);
  }

  // GC twice in case incremental marking had already marked the bytecode array.
  // After this, the Isolate compilation cache contains a weak reference to the
  // Script but not the top-level SharedFunctionInfo.
  i::InvokeMajorGC(isolate);
  i::InvokeMajorGC(isolate);

  // If the top-level SFI was compiled by Sparkplug, and flushing of Sparkplug
  // code is not enabled, then the cache entry can never be cleared.
  ScriptCompiler::InMemoryCacheResult expected_lookup_result =
      v8_flags.always_sparkplug && !v8_flags.flush_baseline_code
          ? ScriptCompiler::InMemoryCacheResult::kHit
          : ScriptCompiler::InMemoryCacheResult::kPartial;

  DirectHandle<SharedFunctionInfo> copy = CompileScript(
      isolate, source, ScriptDetails(), cached_data,
      v8::ScriptCompiler::kConsumeCodeCache, expected_lookup_result);
  delete cached_data;

  // The existing Script was reused.
  CHECK_EQ(*script, copy->script());

  // The existing top-level SharedFunctionInfo was also reused.
  if (retain_toplevel_sfi) {
    CHECK_EQ(*retained_toplevel_sfi, *copy);
  }
}

TEST_F(SerializeTest, CodeSerializerMergeDeserializedScript) {
  CodeSerializerMergeDeserializedScript(i_isolate(),
                                        /*retain_toplevel_sfi=*/false);
}

TEST_F(SerializeTest,
       CodeSerializerMergeDeserializedScriptRetainingToplevelSfi) {
  CodeSerializerMergeDeserializedScript(i_isolate(),
                                        /*retain_toplevel_sfi=*/true);
}

TEST_F(UninitializedSerializeTest, SnapshotCreatorBlobNotCreated) {
  DisableEmbeddedBlobRefcounting();
  {
    SnapshotCreatorParams testing_params;
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    {
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      v8::TryCatch try_catch(isolate);
      v8::Local<v8::String> code = v8_str(isolate, "throw new Error('test');");
      CHECK(v8::Script::Compile(context, code)
                .ToLocalChecked()
                ->Run(context)
                .IsEmpty());
      CHECK(try_catch.HasCaught());
    }
    // SnapshotCreator should be destroyed just fine even when no
    // blob is created.
  }

  FreeCurrentEmbeddedBlob();
}

TEST_F(UninitializedSerializeTest, SnapshotCreatorDisallowsDebugging) {
  DisableEmbeddedBlobRefcounting();
  // Passive V8Inspector attachment is allowed during snapshot creation
  // (matching Blink's v8_context_snapshot_generator behavior).
  {
    SnapshotCreatorParams testing_params;
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    v8_inspector::V8InspectorClient client;
    std::unique_ptr<v8_inspector::V8Inspector> inspector =
        v8_inspector::V8Inspector::create(isolate, &client);
    {
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> default_context = v8::Context::New(isolate);
      creator.SetDefaultContext(default_context);
    }
    v8::StartupData blob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
    delete[] blob.data;
  }
  ASSERT_DEATH_IF_SUPPORTED(
      {
        SnapshotCreatorParams testing_params;
        v8::SnapshotCreator creator(testing_params.create_params);
        v8::Isolate* isolate = creator.GetIsolate();
        v8::HandleScope handle_scope(isolate);
        v8::Local<v8::Context> warmup_context = v8::Context::New(isolate);
        v8::Context::Scope context_scope(warmup_context);
        v8::debug::SetContextId(warmup_context, 1);
      },
      "Cannot set debug context ID while creating a snapshot");
  ASSERT_DEATH_IF_SUPPORTED(
      {
        SnapshotCreatorParams testing_params;
        v8::SnapshotCreator creator(testing_params.create_params);
        v8::Isolate* isolate = creator.GetIsolate();
        class DummyDelegate : public v8::debug::DebugDelegate {};
        DummyDelegate delegate;
        v8::debug::SetDebugDelegate(isolate, &delegate);
      },
      "Cannot set debug delegate while creating a snapshot");
  FreeCurrentEmbeddedBlob();
}

TEST_F(UninitializedSerializeTest, SnapshotCreatorMultipleContexts) {
  DisableEmbeddedBlobRefcounting();
  v8::StartupData blob;
  {
    SnapshotCreatorParams testing_params;
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    {
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      CompileRun(isolate, "var f = function() { return 1; }");
      creator.SetDefaultContext(context);
    }
    {
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      CompileRun(isolate, "var f = function() { return 2; }");
      CHECK_EQ(0u, creator.AddContext(context));
    }
    {
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      CHECK_EQ(1u, creator.AddContext(context));
    }
    blob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
  }

  v8::Isolate::CreateParams params;
  params.snapshot_blob = &blob;
  params.array_buffer_allocator = array_buffer_allocator();
  // Test-appropriate equivalent of v8::Isolate::New.
  v8::Isolate* isolate = TestSerializer::NewIsolate(params);
  {
    v8::Isolate::Scope isolate_scope(isolate);
    {
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      ExpectInt32(isolate, "f()", 1);
    }
    {
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context =
          v8::Context::FromSnapshot(isolate, 0).ToLocalChecked();
      v8::Context::Scope context_scope(context);
      ExpectInt32(isolate, "f()", 2);
    }
    {
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context =
          v8::Context::FromSnapshot(isolate, 1).ToLocalChecked();
      v8::Context::Scope context_scope(context);
      ExpectUndefined(isolate, "this.f");
    }
  }

  isolate->Dispose();
  delete[] blob.data;
  FreeCurrentEmbeddedBlob();
}

namespace {
// This tag value has been picked arbitrarily between 0 and
// V8_EXTERNAL_POINTER_TAG_COUNT.
constexpr v8::ExternalPointerTypeTag kIntPointerTag = 28;
int serialized_static_field = 314;

void SerializedCallback(const v8::FunctionCallbackInfo<v8::Value>& info) {
  CHECK(i::ValidateCallbackInfo(info));
  if (info.Data()->IsValue() && info.Data().As<v8::Value>()->IsExternal()) {
    CHECK_EQ(info.Data().As<v8::External>()->Value(kIntPointerTag),
             static_cast<void*>(&serialized_static_field));
    int* value = reinterpret_cast<int*>(
        info.Data().As<v8::External>()->Value(kIntPointerTag));
    (*value)++;
  }
  info.GetReturnValue().Set(v8_num(info.GetIsolate(), 42));
}

void SerializedCallbackReplacement(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  CHECK(i::ValidateCallbackInfo(info));
  info.GetReturnValue().Set(v8_num(info.GetIsolate(), 1337));
}

v8::Intercepted NamedPropertyGetterForSerialization(
    v8::Local<v8::Name> name, const v8::PropertyCallbackInfo<v8::Value>& info) {
  CHECK(i::ValidateCallbackInfo(info));
  v8::Isolate* isolate = info.GetIsolate();
  v8::Local<v8::Context> context = isolate->GetCurrentContext();
  if (name->Equals(context, v8_str(isolate, "x")).FromJust()) {
    info.GetReturnValue().Set(v8_num(isolate, 2016));
    return v8::Intercepted::kYes;
  }
  return v8::Intercepted::kNo;
}

void AccessorForSerialization(v8::Local<v8::Name> property,
                              const v8::PropertyCallbackInfo<v8::Value>& info) {
  CHECK(i::ValidateCallbackInfo(info));
  info.GetReturnValue().Set(v8_num(info.GetIsolate(), 2017));
}

void MessageCallbackForSerialization(Local<Message> message,
                                     Local<Value> data) {}

SerializerOneByteResource serializable_one_byte_resource("one_byte", 8);
SerializerTwoByteResource serializable_two_byte_resource(
    AsciiToTwoByteString(u"two_byte 🤓"), 11);
// Resources with the same lengths but different contents, which replace the
// ones above in `replaced_external_references`.
SerializerOneByteResource replacement_one_byte_resource("ONE_BYTE", 8);
SerializerTwoByteResource replacement_two_byte_resource(
    AsciiToTwoByteString(u"TWO_BYTE 🤓"), 11);

const intptr_t original_external_references[] = {
    reinterpret_cast<intptr_t>(SerializedCallback),
    reinterpret_cast<intptr_t>(&serialized_static_field),
    reinterpret_cast<intptr_t>(&NamedPropertyGetterForSerialization),
    reinterpret_cast<intptr_t>(&AccessorForSerialization),
    reinterpret_cast<intptr_t>(&serialized_static_field),  // duplicate entry
    reinterpret_cast<intptr_t>(&serializable_one_byte_resource),
    reinterpret_cast<intptr_t>(&serializable_two_byte_resource),
    reinterpret_cast<intptr_t>(&MessageCallbackForSerialization),
    0};

const intptr_t replaced_external_references[] = {
    reinterpret_cast<intptr_t>(SerializedCallbackReplacement),
    reinterpret_cast<intptr_t>(&serialized_static_field),
    reinterpret_cast<intptr_t>(&NamedPropertyGetterForSerialization),
    reinterpret_cast<intptr_t>(&AccessorForSerialization),
    reinterpret_cast<intptr_t>(&serialized_static_field),
    reinterpret_cast<intptr_t>(&replacement_one_byte_resource),
    reinterpret_cast<intptr_t>(&replacement_two_byte_resource),
    reinterpret_cast<intptr_t>(&MessageCallbackForSerialization),
    0};

const intptr_t short_external_references[] = {
    reinterpret_cast<intptr_t>(SerializedCallbackReplacement),
    reinterpret_cast<intptr_t>(&serialized_static_field), 0};

}  // namespace

TEST_F(UninitializedSerializeTest, SnapshotCreatorExternalReferences) {
  serializable_one_byte_resource.reset_dispose_count();
  serializable_two_byte_resource.reset_dispose_count();
  DisableEmbeddedBlobRefcounting();
  v8::StartupData blob;
  uint32_t my_context_embedder_field_index = 0;
  {
    SnapshotCreatorParams testing_params(original_external_references);
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    {
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      my_context_embedder_field_index =
          context->GetNumberOfEmbedderDataFields() - 1;
      v8::Context::Scope context_scope(context);
      v8::Local<v8::External> writable_external =
          v8::External::New(isolate, &serialized_static_field, kIntPointerTag);
      context->SetEmbedderDataV3(my_context_embedder_field_index,
                                 writable_external);
      v8::Local<v8::External> external =
          v8::External::New(isolate, &serialized_static_field, kIntPointerTag);
      v8::Local<v8::FunctionTemplate> callback =
          v8::FunctionTemplate::New(isolate, SerializedCallback, external);
      callback->SealAndPrepareForPromotionToReadOnly();
      v8::Local<v8::Value> function =
          callback->GetFunction(context).ToLocalChecked();
      CHECK(context->Global()
                ->Set(context, v8_str(isolate, "f"), function)
                .FromJust());

      CHECK(context->Global()
                ->Set(context, v8_str(isolate, "one_byte"),
                      v8::String::NewExternalOneByte(
                          isolate, &serializable_one_byte_resource)
                          .ToLocalChecked())
                .FromJust());
      CHECK(context->Global()
                ->Set(context, v8_str(isolate, "two_byte"),
                      v8::String::NewExternalTwoByte(
                          isolate, &serializable_two_byte_resource)
                          .ToLocalChecked())
                .FromJust());

      ExpectInt32(isolate, "f()", 42);
      ExpectString(isolate, "one_byte", "one_byte");
      ExpectString(isolate, "two_byte", "two_byte 🤓");
      creator.SetDefaultContext(context);
    }
    blob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
  }

  CHECK_EQ(1, serializable_one_byte_resource.dispose_count());
  CHECK_EQ(1, serializable_two_byte_resource.dispose_count());

  // Deserialize with the original external reference.
  {
    v8::Isolate::CreateParams params;
    params.snapshot_blob = &blob;
    params.array_buffer_allocator = array_buffer_allocator();
    params.external_references = original_external_references;
    // Test-appropriate equivalent of v8::Isolate::New.
    v8::Isolate* isolate = TestSerializer::NewIsolate(params);
    {
      v8::Isolate::Scope isolate_scope(isolate);
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      ExpectInt32(isolate, "f()", 42);
      ExpectString(isolate, "one_byte", "one_byte");
      ExpectString(isolate, "two_byte", "two_byte 🤓");
      v8::Local<v8::String> one_byte =
          CompileRun(isolate, "one_byte").As<v8::String>();
      v8::Local<v8::String> two_byte =
          CompileRun(isolate, "two_byte").As<v8::String>();
      CHECK(one_byte->IsExternalOneByte());
      CHECK(!one_byte->IsExternalTwoByte());
      CHECK(!two_byte->IsExternalOneByte());
      CHECK(two_byte->IsExternalTwoByte());

      // Ensure function template was promoted to RO space.
      v8::Local<v8::Function> v8_func =
          CompileRun(isolate, "f").As<v8::Function>();
      auto func = Cast<i::JSFunction>(Utils::OpenHandle(*v8_func));
      Tagged<FunctionTemplateInfo> func_temp = func->shared()->api_func_data();
      CHECK(HeapLayout::InReadOnlySpace(func_temp));

      // Ensure that writable v8::External was NOT promoted to RO space.
      v8::Local<v8::External> v8_external =
          context->GetEmbedderDataV2(my_context_embedder_field_index)
              .As<v8::External>();
      auto external = Cast<i::HeapObject>(Utils::OpenHandle(*v8_external));
      CHECK(!HeapLayout::InReadOnlySpace(*external));
    }
    isolate->Dispose();
  }

  CHECK_EQ(2, serializable_one_byte_resource.dispose_count());
  CHECK_EQ(2, serializable_two_byte_resource.dispose_count());

  // Deserialize with some other external reference.
  {
    v8::Isolate::CreateParams params;
    params.snapshot_blob = &blob;
    params.array_buffer_allocator = array_buffer_allocator();
    params.external_references = replaced_external_references;
    // Test-appropriate equivalent of v8::Isolate::New.
    v8::Isolate* isolate = TestSerializer::NewIsolate(params);
    {
      v8::Isolate::Scope isolate_scope(isolate);
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      ExpectInt32(isolate, "f()", 1337);
      // The external strings are backed by the replacement resources.
      ExpectString(isolate, "one_byte", "ONE_BYTE");
      ExpectString(isolate, "two_byte", "TWO_BYTE 🤓");
      v8::Local<v8::String> one_byte =
          CompileRun(isolate, "one_byte").As<v8::String>();
      v8::Local<v8::String> two_byte =
          CompileRun(isolate, "two_byte").As<v8::String>();
      CHECK(one_byte->IsExternalOneByte());
      CHECK(two_byte->IsExternalTwoByte());
      CHECK(one_byte->GetExternalOneByteStringResource() ==
            &replacement_one_byte_resource);
      CHECK(two_byte->GetExternalStringResource() ==
            &replacement_two_byte_resource);
    }
    isolate->Dispose();
  }

  CHECK_EQ(2, serializable_one_byte_resource.dispose_count());
  CHECK_EQ(2, serializable_two_byte_resource.dispose_count());
  CHECK_EQ(1, replacement_one_byte_resource.dispose_count());
  CHECK_EQ(1, replacement_two_byte_resource.dispose_count());

  delete[] blob.data;
  FreeCurrentEmbeddedBlob();
}

// Internalized strings, including external ones, are in the shared heap
// snapshot.
TEST_F(UninitializedSerializeTest, SnapshotCreatorInternalizedExternalString) {
  DisableEmbeddedBlobRefcounting();
  static SerializerOneByteResource resource("internalized", 12);
  static const intptr_t external_references[] = {
      reinterpret_cast<intptr_t>(&resource), 0};
  v8::StartupData blob;
  {
    SnapshotCreatorParams testing_params(external_references);
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    {
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      v8::Local<v8::String> string =
          v8::String::NewExternalOneByte(isolate, &resource).ToLocalChecked();
      // Using the string as a key internalizes it in place.
      CHECK(context->Global()->Set(context, string, string).FromJust());
      CHECK(IsInternalizedString(*Utils::OpenDirectHandle(*string)));
      CHECK(IsExternalString(*Utils::OpenDirectHandle(*string)));
      creator.SetDefaultContext(context);
    }
    blob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
  }

  {
    v8::Isolate::CreateParams params;
    params.snapshot_blob = &blob;
    params.array_buffer_allocator = array_buffer_allocator();
    params.external_references = external_references;
    // Test-appropriate equivalent of v8::Isolate::New.
    v8::Isolate* isolate = TestSerializer::NewIsolate(params);
    {
      v8::Isolate::Scope isolate_scope(isolate);
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      v8::Local<v8::String> string =
          CompileRun(isolate, "internalized").As<v8::String>();
      CHECK(string->IsExternalOneByte());
      CHECK_EQ(string->GetExternalOneByteStringResource(), &resource);
    }
    isolate->Dispose();
  }

  delete[] blob.data;
  FreeCurrentEmbeddedBlob();
}

// A v8::External promoted to read-only space must stay valid after a GC,
// as well as in other isolates sharing the read-only space.
TEST_F(UninitializedSerializeTest, SnapshotCreatorReadOnlyExternal) {
  DisableEmbeddedBlobRefcounting();
  v8::StartupData blob;
  {
    SnapshotCreatorParams testing_params(original_external_references);
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    {
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      v8::Local<v8::External> external =
          v8::External::New(isolate, &serialized_static_field, kIntPointerTag);
      v8::Local<v8::FunctionTemplate> callback =
          v8::FunctionTemplate::New(isolate, SerializedCallback, external);
      callback->SealAndPrepareForPromotionToReadOnly();
      v8::Local<v8::Value> function =
          callback->GetFunction(context).ToLocalChecked();
      CHECK(context->Global()
                ->Set(context, v8_str(isolate, "f"), function)
                .FromJust());
      creator.SetDefaultContext(context);
    }
    blob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
  }

  v8::Isolate::CreateParams params;
  params.snapshot_blob = &blob;
  params.array_buffer_allocator = array_buffer_allocator();
  params.external_references = original_external_references;
  // The first isolate deserializes the read-only space, the second one is
  // created while the first one is alive and shares it.
  std::vector<v8::Isolate*> isolates;
  for (int i = 0; i < 2; i++) {
    v8::Isolate* isolate = TestSerializer::NewIsolate(params);
    isolates.push_back(isolate);
    v8::Isolate::Scope isolate_scope(isolate);
    v8::HandleScope handle_scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(isolate);
    v8::Context::Scope context_scope(context);
    // Ensure the v8::External was promoted to RO space.
    v8::Local<v8::Function> v8_func =
        CompileRun(isolate, "f").As<v8::Function>();
    auto func = Cast<i::JSFunction>(Utils::OpenHandle(*v8_func));
    Tagged<FunctionTemplateInfo> func_temp = func->shared()->api_func_data();
    CHECK(HeapLayout::InReadOnlySpace(func_temp));
    Tagged<Object> external = func_temp->callback_data(kAcquireLoad);
    CHECK(IsJSExternalObject(external));
    CHECK(HeapLayout::InReadOnlySpace(Cast<HeapObject>(external)));
    i::InvokeMajorGC(reinterpret_cast<i::Isolate*>(isolate));
    ExpectInt32(isolate, "f()", 42);
  }
  for (v8::Isolate* isolate : isolates) isolate->Dispose();

  delete[] blob.data;
  FreeCurrentEmbeddedBlob();
}

TEST_F(UninitializedSerializeTest, SnapshotCreatorShortExternalReferences) {
  DisableEmbeddedBlobRefcounting();
  v8::StartupData blob;
  {
    SnapshotCreatorParams testing_params(original_external_references);
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    {
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      v8::Local<v8::External> external =
          v8::External::New(isolate, &serialized_static_field, kIntPointerTag);
      v8::Local<v8::FunctionTemplate> callback =
          v8::FunctionTemplate::New(isolate, SerializedCallback, external);
      callback->SealAndPrepareForPromotionToReadOnly();
      v8::Local<v8::Value> function =
          callback->GetFunction(context).ToLocalChecked();
      CHECK(context->Global()
                ->Set(context, v8_str(isolate, "f"), function)
                .FromJust());
      ExpectInt32(isolate, "f()", 42);
      creator.SetDefaultContext(context);
    }
    blob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
  }

  // Deserialize with an incomplete list of external references.
  {
    v8::Isolate::CreateParams params;
    params.snapshot_blob = &blob;
    params.array_buffer_allocator = array_buffer_allocator();
    params.external_references = short_external_references;
    // Test-appropriate equivalent of v8::Isolate::New.
    v8::Isolate* isolate = TestSerializer::NewIsolate(params);
    {
      v8::Isolate::Scope isolate_scope(isolate);
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      ExpectInt32(isolate, "f()", 1337);

      // Ensure function template was promoted to RO space.
      v8::Local<v8::Function> v8_func =
          CompileRun(isolate, "f").As<v8::Function>();
      auto func = Cast<i::JSFunction>(Utils::OpenHandle(*v8_func));
      Tagged<FunctionTemplateInfo> func_temp = func->shared()->api_func_data();
      CHECK(HeapLayout::InReadOnlySpace(func_temp));
    }
    isolate->Dispose();
  }
  delete[] blob.data;
  FreeCurrentEmbeddedBlob();
}

namespace {
v8::StartupData CreateSnapshotWithDefaultAndCustom() {
  SnapshotCreatorParams testing_params(original_external_references);
  v8::SnapshotCreator creator(testing_params.create_params);
  v8::Isolate* isolate = creator.GetIsolate();
  {
    v8::HandleScope handle_scope(isolate);
    {
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      CompileRun(isolate, "function f() { return 41; }");
      creator.SetDefaultContext(context);
      ExpectInt32(isolate, "f()", 41);
    }
    {
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      v8::Local<v8::FunctionTemplate> function_template =
          v8::FunctionTemplate::New(isolate, SerializedCallback);
      v8::Local<v8::Value> function =
          function_template->GetFunction(context).ToLocalChecked();
      CHECK(context->Global()
                ->Set(context, v8_str(isolate, "f"), function)
                .FromJust());
      v8::Local<v8::ObjectTemplate> object_template =
          v8::ObjectTemplate::New(isolate);
      object_template->SetNativeDataProperty(v8_str(isolate, "x"),
                                             AccessorForSerialization);
      v8::Local<v8::Object> object =
          object_template->NewInstance(context).ToLocalChecked();
      CHECK(context->Global()
                ->Set(context, v8_str(isolate, "o"), object)
                .FromJust());
      ExpectInt32(isolate, "f()", 42);
      ExpectInt32(isolate, "o.x", 2017);
      creator.AddContext(context);
    }
  }
  return creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
}
}  // namespace

TEST_F(UninitializedSerializeTest, SnapshotCreatorNoExternalReferencesDefault) {
  DisableEmbeddedBlobRefcounting();
  v8::StartupData blob = CreateSnapshotWithDefaultAndCustom();

  // Deserialize with an incomplete list of external references.
  {
    v8::Isolate::CreateParams params;
    params.snapshot_blob = &blob;
    params.array_buffer_allocator = array_buffer_allocator();
    params.external_references = nullptr;
    // Test-appropriate equivalent of v8::Isolate::New.
    v8::Isolate* isolate = TestSerializer::NewIsolate(params);
    {
      v8::Isolate::Scope isolate_scope(isolate);
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      ExpectInt32(isolate, "f()", 41);
    }
    isolate->Dispose();
  }
  delete[] blob.data;
  FreeCurrentEmbeddedBlob();
}

v8::StartupData CreateCustomSnapshotWithPreparseDataAndNoOuterScope() {
  SnapshotCreatorParams testing_params;
  v8::SnapshotCreator creator(testing_params.create_params);
  v8::Isolate* isolate = creator.GetIsolate();
  {
    v8::HandleScope handle_scope(isolate);
    {
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      CompileRun(
          isolate,
          "var foo = {\n"
          "  // This function is not top-level, but also has no outer scope.\n"
          "  bar: function(){\n"
          "    // Add an inner function so that the outer one has preparse\n"
          "    // scope data.\n"
          "    return function(){}\n"
          "  }\n"
          "};\n");
      creator.SetDefaultContext(context);
    }
  }
  return creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
}

TEST_F(UninitializedSerializeTest, SnapshotCreatorPreparseDataAndNoOuterScope) {
  DisableEmbeddedBlobRefcounting();
  v8::StartupData blob = CreateCustomSnapshotWithPreparseDataAndNoOuterScope();

  // Deserialize with an incomplete list of external references.
  {
    v8::Isolate::CreateParams params;
    params.snapshot_blob = &blob;
    params.array_buffer_allocator = array_buffer_allocator();
    // Test-appropriate equivalent of v8::Isolate::New.
    v8::Isolate* isolate = TestSerializer::NewIsolate(params);
    {
      v8::Isolate::Scope isolate_scope(isolate);
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
    }
    isolate->Dispose();
  }
  delete[] blob.data;
  FreeCurrentEmbeddedBlob();
}

v8::StartupData CreateCustomSnapshotArrayJoinWithKeep() {
  SnapshotCreatorParams testing_params;
  v8::SnapshotCreator creator(testing_params.create_params);
  v8::Isolate* isolate = creator.GetIsolate();
  {
    v8::HandleScope handle_scope(isolate);
    {
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      CompileRun(isolate,
                 "[].join('');\n"
                 "function g() { return String([1,2,3]); }\n");
      ExpectString(isolate, "g()", "1,2,3");
      creator.SetDefaultContext(context);
    }
  }
  return creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kKeep);
}

TEST_F(UninitializedSerializeTest, SnapshotCreatorArrayJoinWithKeep) {
  DisableEmbeddedBlobRefcounting();
  v8::StartupData blob = CreateCustomSnapshotArrayJoinWithKeep();

  // Deserialize with an incomplete list of external references.
  {
    v8::Isolate::CreateParams params;
    params.snapshot_blob = &blob;
    params.array_buffer_allocator = array_buffer_allocator();
    // Test-appropriate equivalent of v8::Isolate::New.
    v8::Isolate* isolate = TestSerializer::NewIsolate(params);
    {
      v8::Isolate::Scope isolate_scope(isolate);
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      ExpectString(isolate, "g()", "1,2,3");
    }
    isolate->Dispose();
  }
  delete[] blob.data;
  FreeCurrentEmbeddedBlob();
}

v8::StartupData CreateCustomSnapshotWithDuplicateFunctions() {
  SnapshotCreatorParams testing_params;
  v8::SnapshotCreator creator(testing_params.create_params);
  v8::Isolate* isolate = creator.GetIsolate();
  {
    v8::HandleScope handle_scope(isolate);
    {
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      CompileRun(isolate,
                 "function f() { return (() => 'a'); }\n"
                 "let g1 = f();\n"
                 "let g2 = f();\n");
      ExpectString(isolate, "g1()", "a");
      ExpectString(isolate, "g2()", "a");
      creator.SetDefaultContext(context);
    }
  }
  return creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kKeep);
}

TEST_F(UninitializedSerializeTest, SnapshotCreatorDuplicateFunctions) {
  DisableEmbeddedBlobRefcounting();
  v8::StartupData blob = CreateCustomSnapshotWithDuplicateFunctions();

  // Deserialize with an incomplete list of external references.
  {
    v8::Isolate::CreateParams params;
    params.snapshot_blob = &blob;
    params.array_buffer_allocator = array_buffer_allocator();
    // Test-appropriate equivalent of v8::Isolate::New.
    v8::Isolate* isolate = TestSerializer::NewIsolate(params);
    {
      v8::Isolate::Scope isolate_scope(isolate);
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      ExpectString(isolate, "g1()", "a");
      ExpectString(isolate, "g2()", "a");
    }
    isolate->Dispose();
  }
  delete[] blob.data;
  FreeCurrentEmbeddedBlob();
}

#ifndef V8_SHARED_RO_HEAP
// We do not support building multiple snapshots when read-only heap is shared.

TEST_F(UninitializedSerializeTest,
       SnapshotCreatorNoExternalReferencesCustomFail1) {
  v8::StartupData blob = CreateSnapshotWithDefaultAndCustom();

  // Deserialize with an incomplete list of external references.
  {
    v8::Isolate::CreateParams params;
    params.snapshot_blob = &blob;
    params.array_buffer_allocator = array_buffer_allocator();
    params.external_references = nullptr;
    // Test-appropriate equivalent of v8::Isolate::New.
    v8::Isolate* isolate = TestSerializer::NewIsolate(params);
    {
      v8::Isolate::Scope isolate_scope(isolate);
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context =
          v8::Context::FromSnapshot(isolate, 0).ToLocalChecked();
      v8::Context::Scope context_scope(context);
      ExpectInt32(isolate, "f()", 42);
    }
    isolate->Dispose();
  }
  delete[] blob.data;
}

TEST_F(UninitializedSerializeTest,
       SnapshotCreatorNoExternalReferencesCustomFail2) {
  v8::StartupData blob = CreateSnapshotWithDefaultAndCustom();

  // Deserialize with an incomplete list of external references.
  {
    v8::Isolate::CreateParams params;
    params.snapshot_blob = &blob;
    params.array_buffer_allocator = array_buffer_allocator();
    params.external_references = nullptr;
    // Test-appropriate equivalent of v8::Isolate::New.
    v8::Isolate* isolate = TestSerializer::NewIsolate(params);
    {
      v8::Isolate::Scope isolate_scope(isolate);
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context =
          v8::Context::FromSnapshot(isolate, 0).ToLocalChecked();
      v8::Context::Scope context_scope(context);
      ExpectInt32(isolate, "o.x", 2017);
    }
    isolate->Dispose();
  }
  delete[] blob.data;
}

#endif  // V8_SHARED_RO_HEAP

TEST_F(UninitializedSerializeTest, SnapshotCreatorUnknownExternalReferences) {
  DisableEmbeddedBlobRefcounting();
  SnapshotCreatorParams testing_params;
  v8::SnapshotCreator creator(testing_params.create_params);
  v8::Isolate* isolate = creator.GetIsolate();
  {
    v8::HandleScope handle_scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(isolate);
    v8::Context::Scope context_scope(context);

    v8::Local<v8::FunctionTemplate> callback =
        v8::FunctionTemplate::New(isolate, SerializedCallback);
    v8::Local<v8::Value> function =
        callback->GetFunction(context).ToLocalChecked();
    CHECK(context->Global()
              ->Set(context, v8_str(isolate, "f"), function)
              .FromJust());
    ExpectInt32(isolate, "f()", 42);

    creator.SetDefaultContext(context);
  }
  v8::StartupData blob =
      creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);

  delete[] blob.data;
  FreeCurrentEmbeddedBlob();
}

TEST_F(UninitializedSerializeTest, SnapshotCreatorRareDataReadOnlyPromotion) {
  DisableEmbeddedBlobRefcounting();
  v8::StartupData blob;
  {
    SnapshotCreatorParams testing_params(original_external_references);
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    {
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);

      v8::Local<v8::FunctionTemplate> parent =
          v8::FunctionTemplate::New(isolate);
      parent->SealAndPrepareForPromotionToReadOnly();

      v8::Local<v8::FunctionTemplate> sealed_child =
          v8::FunctionTemplate::New(isolate);
      sealed_child->Inherit(parent);
      sealed_child->SealAndPrepareForPromotionToReadOnly();

      // The rare data of this template only references read-only objects.
      v8::Local<v8::FunctionTemplate> unsealed_child =
          v8::FunctionTemplate::New(isolate);
      unsealed_child->Inherit(parent);

      CHECK_EQ(0u, creator.AddData(sealed_child));
      CHECK_EQ(1u, creator.AddData(unsealed_child));
      creator.SetDefaultContext(context);
    }
    blob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
  }

  {
    v8::Isolate::CreateParams params;
    params.snapshot_blob = &blob;
    params.array_buffer_allocator = array_buffer_allocator();
    params.external_references = original_external_references;
    v8::Isolate* isolate = TestSerializer::NewIsolate(params);
    {
      v8::Isolate::Scope isolate_scope(isolate);
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      auto get_template = [isolate](size_t index) {
        return isolate->GetDataFromSnapshotOnce<v8::FunctionTemplate>(index)
            .ToLocalChecked();
      };
      auto rare_data_in_read_only_space =
          [](v8::Local<v8::FunctionTemplate> function_template) {
            return HeapLayout::InReadOnlySpace(
                Cast<HeapObject>(Utils::OpenDirectHandle(*function_template)
                                     ->rare_data(kAcquireLoad)));
          };

      CHECK(rare_data_in_read_only_space(get_template(0)));

      v8::Local<v8::FunctionTemplate> unsealed_child = get_template(1);
      CHECK(!rare_data_in_read_only_space(unsealed_child));
      // Creating the instance template writes to the rare data.
      CHECK(!unsealed_child->InstanceTemplate().IsEmpty());
    }
    isolate->Dispose();
  }
  delete[] blob.data;
  FreeCurrentEmbeddedBlob();
}

namespace {

constexpr char kScriptScopeInfoSrc[] =
    "var key = 'f';"
    "var obj = { [key]: function() { let x = 1; return () => x; } };"
    "globalThis.outer = obj[key];"
    "if (globalThis.run_outer) globalThis.inner = outer();";
constexpr char kScriptScopeInfoUrl[] =
    "http://example.com/script_scope_info.js";

v8::StartupData CreateSnapshotWithScriptScopeInfo() {
  SnapshotCreatorParams testing_params;
  v8::SnapshotCreator creator(testing_params.create_params);
  v8::Isolate* isolate = creator.GetIsolate();
  {
    v8::HandleScope handle_scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(isolate);
    v8::Context::Scope context_scope(context);
    CompileRun(isolate, "globalThis.run_outer = true;");
    v8::ScriptOrigin origin(v8_str(isolate, kScriptScopeInfoUrl));
    v8::Local<v8::Script> script =
        v8::Script::Compile(context, v8_str(isolate, kScriptScopeInfoSrc),
                            &origin)
            .ToLocalChecked();
    CHECK(!script->Run(context).IsEmpty());
    creator.AddData(context, script);
    creator.SetDefaultContext(context);
  }
  return creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kKeep);
}

std::unique_ptr<v8::ScriptCompiler::CachedData> CreateCodeCacheFromOuter(
    Isolate* i_isolate, v8::Local<v8::Function> outer) {
  Tagged<SharedFunctionInfo> outer_sfi =
      Cast<JSFunction>(Utils::OpenDirectHandle(*outer))->shared();
  Tagged<Script> script = Cast<Script>(outer_sfi->script());
  DirectHandle<SharedFunctionInfo> toplevel_sfi(
      Cast<SharedFunctionInfo>(script->infos()
                                   ->get(kFunctionLiteralIdTopLevel)
                                   .GetHeapObjectAssumeWeak()),
      i_isolate);
  std::unique_ptr<v8::ScriptCompiler::CachedData> cache(
      v8::ScriptCompiler::CreateCodeCache(
          v8::ToApiHandle<v8::UnboundScript>(toplevel_sfi)));
  CHECK_NOT_NULL(cache);
  return cache;
}

void FlushBytecodeWithMajorGC(Isolate* i_isolate) {
  DisableConservativeStackScanningScopeForTesting no_css(i_isolate->heap());
  InvokeMajorGC(i_isolate);
  InvokeMajorGC(i_isolate);
}

}  // namespace

TEST_F(UninitializedSerializeTest,
       SnapshotCreatorScriptScopeInfoNotPromotedToReadOnly) {
  DisableEmbeddedBlobRefcounting();
  v8::StartupData blob = CreateSnapshotWithScriptScopeInfo();

  {
    v8::Isolate::CreateParams params;
    params.snapshot_blob = &blob;
    params.array_buffer_allocator = array_buffer_allocator();
    v8::Isolate* isolate = TestSerializer::NewIsolate(params);
    {
      v8::Isolate::Scope isolate_scope(isolate);
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);

      v8::Local<v8::Function> outer =
          context->Global()
              ->Get(context, v8_str(isolate, "outer"))
              .ToLocalChecked()
              .As<v8::Function>();
      Tagged<SharedFunctionInfo> outer_sfi =
          Cast<JSFunction>(Utils::OpenDirectHandle(*outer))->shared();
      CHECK(outer_sfi->HasScopeInfo());
      EXPECT_FALSE(HeapLayout::InReadOnlySpace(outer_sfi->scope_info()));

      // Setting the function name writes to ScopeInfo::FunctionName.
      outer->SetName(v8_str(isolate, "renamed_outer"));
      EXPECT_TRUE(
          outer->GetName()->StrictEquals(v8_str(isolate, "renamed_outer")));
      EXPECT_EQ(
          1, CompileRun(isolate, "outer()()")->Int32Value(context).FromJust());
    }
    isolate->Dispose();
  }
  delete[] blob.data;
  FreeCurrentEmbeddedBlob();
}

TEST_F(UninitializedSerializeTest,
       SnapshotCreatorScriptScopeInfoMergeCopyFrom) {
  FlagScope<bool> flush_bytecode(&v8_flags.flush_bytecode, true);
  FlagScope<bool> flush_baseline_code(&v8_flags.flush_baseline_code, true);
  FlagScope<bool> verify_code_merge(&v8_flags.verify_code_merge, true);

  DisableEmbeddedBlobRefcounting();
  v8::StartupData blob = CreateSnapshotWithScriptScopeInfo();

  {
    v8::Isolate::CreateParams params;
    params.snapshot_blob = &blob;
    params.array_buffer_allocator = array_buffer_allocator();
    v8::Isolate* isolate = TestSerializer::NewIsolate(params);
    {
      v8::Isolate::Scope isolate_scope(isolate);
      Isolate* i_isolate = reinterpret_cast<Isolate*>(isolate);
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);

      std::unique_ptr<v8::ScriptCompiler::CachedData> snapshot_cache;
      {
        v8::HandleScope hs(isolate);
        v8::Local<v8::Function> outer =
            context->Global()
                ->Get(context, v8_str(isolate, "outer"))
                .ToLocalChecked()
                .As<v8::Function>();
        snapshot_cache = CreateCodeCacheFromOuter(i_isolate, outer);
      }

      // Merge snapshot_cache into a cached script whose uncompiled
      // ScopeInfo-less outer SFI has an inline SetName (CopyFrom).
      i_isolate->compilation_cache()->Clear();
      CompileRun(isolate,
                 "globalThis.run_outer = false;"
                 "delete globalThis.outer;"
                 "delete globalThis.inner;");
      {
        v8::HandleScope hs(isolate);
        v8::ScriptOrigin origin(v8_str(isolate, kScriptScopeInfoUrl));
        v8::Local<v8::Script> script =
            v8::Script::Compile(context, v8_str(isolate, kScriptScopeInfoSrc),
                                &origin)
                .ToLocalChecked();
        CHECK(!script->Run(context).IsEmpty());
        v8::Local<v8::Function> outer =
            context->Global()
                ->Get(context, v8_str(isolate, "outer"))
                .ToLocalChecked()
                .As<v8::Function>();
        Tagged<SharedFunctionInfo> outer_sfi =
            Cast<JSFunction>(Utils::OpenDirectHandle(*outer))->shared();
        CHECK(!outer_sfi->is_compiled());
        CHECK(!outer_sfi->HasScopeInfo());
        outer->SetName(v8_str(isolate, "custom_name"));
        Tagged<SharedFunctionInfo> toplevel_sfi =
            Cast<JSFunction>(Utils::OpenDirectHandle(*script))->shared();
        SharedFunctionInfo::EnsureOldForTesting(toplevel_sfi);
      }
      FlushBytecodeWithMajorGC(i_isolate);
      {
        v8::HandleScope hs(isolate);
        v8::ScriptOrigin origin(v8_str(isolate, kScriptScopeInfoUrl));
        v8::ScriptCompiler::Source source(v8_str(isolate, kScriptScopeInfoSrc),
                                          origin, snapshot_cache.release());
        v8::Local<v8::Script> merged =
            v8::ScriptCompiler::Compile(context, &source,
                                        v8::ScriptCompiler::kConsumeCodeCache)
                .ToLocalChecked();
        CHECK(!merged.IsEmpty());
        CHECK(!source.GetCachedData()->rejected);
        v8::Local<v8::Function> outer =
            context->Global()
                ->Get(context, v8_str(isolate, "outer"))
                .ToLocalChecked()
                .As<v8::Function>();
        EXPECT_TRUE(
            outer->GetName()->StrictEquals(v8_str(isolate, "custom_name")));
        EXPECT_EQ(
            1,
            CompileRun(isolate, "outer()()")->Int32Value(context).FromJust());
      }
    }
    isolate->Dispose();
  }
  delete[] blob.data;
  FreeCurrentEmbeddedBlob();
}

TEST_F(UninitializedSerializeTest,
       SnapshotCreatorScriptScopeInfoMergeReuseScopeInfo) {
  FlagScope<bool> flush_bytecode(&v8_flags.flush_bytecode, true);
  FlagScope<bool> flush_baseline_code(&v8_flags.flush_baseline_code, true);
  FlagScope<bool> verify_code_merge(&v8_flags.verify_code_merge, true);

  DisableEmbeddedBlobRefcounting();
  v8::StartupData blob = CreateSnapshotWithScriptScopeInfo();

  {
    v8::Isolate::CreateParams params;
    params.snapshot_blob = &blob;
    params.array_buffer_allocator = array_buffer_allocator();
    v8::Isolate* isolate = TestSerializer::NewIsolate(params);
    {
      v8::Isolate::Scope isolate_scope(isolate);
      Isolate* i_isolate = reinterpret_cast<Isolate*>(isolate);
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);

      std::unique_ptr<v8::ScriptCompiler::CachedData> snapshot_cache;
      {
        v8::HandleScope hs(isolate);
        v8::Local<v8::Function> outer =
            context->Global()
                ->Get(context, v8_str(isolate, "outer"))
                .ToLocalChecked()
                .As<v8::Function>();
        snapshot_cache = CreateCodeCacheFromOuter(i_isolate, outer);
      }

      // Produce a second code cache whose outer ScopeInfo has a FunctionName.
      i_isolate->compilation_cache()->Clear();
      CompileRun(isolate,
                 "globalThis.run_outer = true;"
                 "delete globalThis.outer;"
                 "delete globalThis.inner;");
      std::unique_ptr<v8::ScriptCompiler::CachedData> named_cache;
      {
        v8::HandleScope hs(isolate);
        v8::ScriptOrigin origin(v8_str(isolate, kScriptScopeInfoUrl));
        v8::Local<v8::Script> script =
            v8::Script::Compile(context, v8_str(isolate, kScriptScopeInfoSrc),
                                &origin)
                .ToLocalChecked();
        CHECK(!script->Run(context).IsEmpty());
        v8::Local<v8::Function> outer =
            context->Global()
                ->Get(context, v8_str(isolate, "outer"))
                .ToLocalChecked()
                .As<v8::Function>();
        outer->SetName(v8_str(isolate, "producer_name"));
        named_cache.reset(
            v8::ScriptCompiler::CreateCodeCache(script->GetUnboundScript()));
        CHECK_NOT_NULL(named_cache);
      }

      // Populate compilation_cache from snapshot_cache, collect outer's SFI
      // while inner keeps outer's ScopeInfo alive, then merge named_cache
      // (ReuseScopeInfo with BackfillUnsetNames).
      i_isolate->compilation_cache()->Clear();
      CompileRun(isolate,
                 "globalThis.run_outer = true;"
                 "delete globalThis.outer;"
                 "delete globalThis.inner;");
      int outer_literal_id = -1;
      {
        v8::HandleScope hs(isolate);
        v8::ScriptOrigin origin(v8_str(isolate, kScriptScopeInfoUrl));
        v8::ScriptCompiler::Source source(v8_str(isolate, kScriptScopeInfoSrc),
                                          origin, snapshot_cache.release());
        v8::Local<v8::Script> script =
            v8::ScriptCompiler::Compile(context, &source,
                                        v8::ScriptCompiler::kConsumeCodeCache)
                .ToLocalChecked();
        CHECK(!source.GetCachedData()->rejected);
        CHECK(!script->Run(context).IsEmpty());

        v8::Local<v8::Function> outer =
            context->Global()
                ->Get(context, v8_str(isolate, "outer"))
                .ToLocalChecked()
                .As<v8::Function>();
        Tagged<SharedFunctionInfo> outer_sfi =
            Cast<JSFunction>(Utils::OpenDirectHandle(*outer))->shared();
        CHECK(outer_sfi->HasScopeInfo());
        CHECK_EQ(outer_sfi->scope_info()->FunctionName(),
                 SharedFunctionInfo::kNoSharedNameSentinel);
        outer_literal_id = outer_sfi->function_literal_id(kRelaxedLoad);

        Tagged<SharedFunctionInfo> toplevel_sfi =
            Cast<JSFunction>(Utils::OpenDirectHandle(*script))->shared();
        SharedFunctionInfo::EnsureOldForTesting(toplevel_sfi);
        SharedFunctionInfo::EnsureOldForTesting(outer_sfi);
      }

      CompileRun(isolate, "delete globalThis.outer; obj = null;");
      FlushBytecodeWithMajorGC(i_isolate);
      {
        v8::HandleScope hs(isolate);
        v8::Local<v8::Function> inner =
            context->Global()
                ->Get(context, v8_str(isolate, "inner"))
                .ToLocalChecked()
                .As<v8::Function>();
        Tagged<SharedFunctionInfo> inner_sfi =
            Cast<JSFunction>(Utils::OpenDirectHandle(*inner))->shared();
        Tagged<Script> old_script = Cast<Script>(inner_sfi->script());
        CHECK(old_script->infos()->get(outer_literal_id).IsCleared());
        CHECK(inner_sfi->HasOuterScopeInfo());
      }
      {
        v8::HandleScope hs(isolate);
        v8::ScriptOrigin origin(v8_str(isolate, kScriptScopeInfoUrl));
        v8::ScriptCompiler::Source source(v8_str(isolate, kScriptScopeInfoSrc),
                                          origin, named_cache.release());
        v8::Local<v8::Script> merged =
            v8::ScriptCompiler::Compile(context, &source,
                                        v8::ScriptCompiler::kConsumeCodeCache)
                .ToLocalChecked();
        CHECK(!merged.IsEmpty());
        CHECK(!source.GetCachedData()->rejected);
        EXPECT_EQ(
            1, CompileRun(isolate, "inner()")->Int32Value(context).FromJust());
        v8::Local<v8::Function> inner =
            context->Global()
                ->Get(context, v8_str(isolate, "inner"))
                .ToLocalChecked()
                .As<v8::Function>();
        Tagged<SharedFunctionInfo> inner_sfi =
            Cast<JSFunction>(Utils::OpenDirectHandle(*inner))->shared();
        Tagged<Script> old_script = Cast<Script>(inner_sfi->script());
        Tagged<SharedFunctionInfo> merged_outer_sfi =
            Cast<SharedFunctionInfo>(old_script->infos()
                                         ->get(outer_literal_id)
                                         .GetHeapObjectAssumeWeak());
        EXPECT_FALSE(
            HeapLayout::InReadOnlySpace(merged_outer_sfi->scope_info()));
        EXPECT_TRUE(merged_outer_sfi->Name()->IsEqualTo("producer_name"));
      }
    }
    isolate->Dispose();
  }
  delete[] blob.data;
  FreeCurrentEmbeddedBlob();
}

namespace {
void TestSnapshotCreatorTemplates(bool promote_templates_to_read_only) {
  serialized_static_field = 314;
  DisableEmbeddedBlobRefcounting();
  v8::StartupData blob;

  {
    InternalFieldData* a1 = new InternalFieldData{11};
    InternalFieldData* b1 = new InternalFieldData{20};
    InternalFieldData* c1 = new InternalFieldData{30};

    SnapshotCreatorParams testing_params(original_external_references);
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    {
      v8::HandleScope handle_scope(isolate);
      CHECK(isolate->AddMessageListener(MessageCallbackForSerialization));

      v8::ExtensionConfiguration* no_extension = nullptr;
      v8::Local<v8::FunctionTemplate> global_template_constructor =
          v8::FunctionTemplate::New(isolate);
      v8::Local<v8::ObjectTemplate> global_template =
          v8::ObjectTemplate::New(isolate, global_template_constructor);
      v8::Local<v8::External> external =
          v8::External::New(isolate, &serialized_static_field, kIntPointerTag);
      v8::Local<v8::FunctionTemplate> callback =
          v8::FunctionTemplate::New(isolate, SerializedCallback, external);
      global_template->Set(isolate, "f", callback);

      if (promote_templates_to_read_only) {
        callback->SealAndPrepareForPromotionToReadOnly();
        global_template->SealAndPrepareForPromotionToReadOnly();
        global_template_constructor->SealAndPrepareForPromotionToReadOnly();
      }

      v8::Local<v8::Context> context =
          v8::Context::New(isolate, no_extension, global_template);
      creator.SetDefaultContext(context);
      context = v8::Context::New(isolate, no_extension, global_template);
      v8::Local<v8::ObjectTemplate> object_template =
          v8::ObjectTemplate::New(isolate);
      object_template->SetInternalFieldCount(3);

      v8::Context::Scope context_scope(context);
      ExpectInt32(isolate, "f()", 42);
      CHECK_EQ(315, serialized_static_field);

      v8::Local<v8::Object> a =
          object_template->NewInstance(context).ToLocalChecked();
      v8::Local<v8::Object> b =
          object_template->NewInstance(context).ToLocalChecked();
      v8::Local<v8::Object> c =
          object_template->NewInstance(context).ToLocalChecked();
      v8::Local<v8::External> resource_external = v8::External::New(
          isolate, &serializable_one_byte_resource, kIntPointerTag);
      v8::Local<v8::External> field_external =
          v8::External::New(isolate, &serialized_static_field, kIntPointerTag);

      a->SetInternalField(0, b);
      b->SetInternalField(0, c);

      a->SetAlignedPointerInInternalField(1, a1, kInternalFieldDataTag);
      b->SetAlignedPointerInInternalField(1, b1, kInternalFieldDataTag);
      c->SetAlignedPointerInInternalField(1, c1, kInternalFieldDataTag);

      a->SetInternalField(2, resource_external);
      b->SetInternalField(2, field_external);
      c->SetInternalField(2, v8_num(isolate, 35));
      CHECK(
          context->Global()->Set(context, v8_str(isolate, "a"), a).FromJust());

      CHECK_EQ(0u,
               creator.AddContext(context, v8::SerializeInternalFieldsCallback(
                                               SerializeInternalFields,
                                               reinterpret_cast<void*>(2000))));
      CHECK_EQ(0u, creator.AddData(callback));
      CHECK_EQ(1u, creator.AddData(global_template));
    }
    blob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);

    delete a1;
    delete b1;
    delete c1;
  }

  {
    v8::Isolate::CreateParams params;
    params.snapshot_blob = &blob;
    params.array_buffer_allocator = array_buffer_allocator();
    params.external_references = original_external_references;
    // Test-appropriate equivalent of v8::Isolate::New.
    v8::Isolate* isolate = TestSerializer::NewIsolate(params);
    {
      v8::Isolate::Scope isolate_scope(isolate);
      {
        // Create a new context without a new object template.
        v8::HandleScope handle_scope(isolate);
        // Ensure that the message listeners ArrayList didn't end up in the RO
        // space.
        isolate->RemoveMessageListeners(MessageCallbackForSerialization);

        v8::Local<v8::Context> context =
            v8::Context::FromSnapshot(
                isolate, 0,
                v8::DeserializeInternalFieldsCallback(
                    DeserializeInternalFields, reinterpret_cast<void*>(2017)))
                .ToLocalChecked();
        v8::Context::Scope context_scope(context);
        ExpectInt32(isolate, "f()", 42);
        CHECK_EQ(316, serialized_static_field);

        // Retrieve the snapshotted object template.
        v8::Local<v8::ObjectTemplate> obj_template =
            isolate->GetDataFromSnapshotOnce<v8::ObjectTemplate>(1)
                .ToLocalChecked();
        CHECK(!obj_template.IsEmpty());
        if (promote_templates_to_read_only) {
          auto obj_template_info = Utils::OpenHandle(*obj_template);
          CHECK(obj_template_info->should_promote_to_read_only());
          CHECK(HeapLayout::InReadOnlySpace(*obj_template_info));
        }

        v8::Local<v8::Object> object =
            obj_template->NewInstance(context).ToLocalChecked();
        CHECK(context->Global()
                  ->Set(context, v8_str(isolate, "o"), object)
                  .FromJust());
        ExpectInt32(isolate, "o.f()", 42);
        CHECK_EQ(317, serialized_static_field);
        // Check that it instantiates to the same prototype.
        ExpectTrue(isolate, "o.f.prototype === f.prototype");

        // Retrieve the snapshotted function template.
        v8::Local<v8::FunctionTemplate> fun_template =
            isolate->GetDataFromSnapshotOnce<v8::FunctionTemplate>(0)
                .ToLocalChecked();
        CHECK(!fun_template.IsEmpty());
        if (promote_templates_to_read_only) {
          auto fun_template_info = Utils::OpenHandle(*fun_template);
          CHECK(fun_template_info->should_promote_to_read_only());
          CHECK(HeapLayout::InReadOnlySpace(*fun_template_info));
        }
        v8::Local<v8::Function> fun =
            fun_template->GetFunction(context).ToLocalChecked();
        CHECK(context->Global()
                  ->Set(context, v8_str(isolate, "g"), fun)
                  .FromJust());
        ExpectInt32(isolate, "g()", 42);
        // Check that it instantiates to the same prototype.
        ExpectTrue(isolate, "g.prototype === f.prototype");

        // Retrieve embedder fields.
        v8::Local<v8::Object> a = context->Global()
                                      ->Get(context, v8_str(isolate, "a"))
                                      .ToLocalChecked()
                                      ->ToObject(context)
                                      .ToLocalChecked();
        v8::Local<v8::Object> b = a->GetInternalField(0)
                                      .As<v8::Value>()
                                      ->ToObject(context)
                                      .ToLocalChecked();
        v8::Local<v8::Object> c = b->GetInternalField(0)
                                      .As<v8::Value>()
                                      ->ToObject(context)
                                      .ToLocalChecked();

        InternalFieldData* a1 = reinterpret_cast<InternalFieldData*>(
            a->GetAlignedPointerFromInternalField(1, kInternalFieldDataTag));
        v8::Local<v8::Value> a2 = a->GetInternalField(2).As<v8::Value>();

        InternalFieldData* b1 = reinterpret_cast<InternalFieldData*>(
            b->GetAlignedPointerFromInternalField(1, kInternalFieldDataTag));
        v8::Local<v8::Value> b2 = b->GetInternalField(2).As<v8::Value>();

        v8::Local<v8::Value> c0 = c->GetInternalField(0).As<v8::Value>();
        InternalFieldData* c1 = reinterpret_cast<InternalFieldData*>(
            c->GetAlignedPointerFromInternalField(1, kInternalFieldDataTag));
        v8::Local<v8::Value> c2 = c->GetInternalField(2).As<v8::Value>();

        CHECK(c0->IsUndefined());

        CHECK_EQ(11u, a1->data);
        CHECK_EQ(20u, b1->data);
        CHECK_EQ(30u, c1->data);

        CHECK(a2->IsExternal());
        CHECK_EQ(static_cast<void*>(&serializable_one_byte_resource),
                 v8::Local<v8::External>::Cast(a2)->Value(kIntPointerTag));
        CHECK(b2->IsExternal());
        CHECK_EQ(static_cast<void*>(&serialized_static_field),
                 v8::Local<v8::External>::Cast(b2)->Value(kIntPointerTag));
        CHECK(c2->IsInt32() && c2->Int32Value(context).FromJust() == 35);

        // Calling GetDataFromSnapshotOnce again returns an empty MaybeLocal.
        CHECK(
            isolate->GetDataFromSnapshotOnce<v8::ObjectTemplate>(1).IsEmpty());
        CHECK(isolate->GetDataFromSnapshotOnce<v8::FunctionTemplate>(0)
                  .IsEmpty());
        CHECK(v8::Context::FromSnapshot(isolate, 1).IsEmpty());

        for (auto data : deserialized_data) delete data;
        deserialized_data.clear();
      }
    }
    isolate->Dispose();
  }
  delete[] blob.data;
  FreeCurrentEmbeddedBlob();
}
}  // namespace

TEST_F(UninitializedSerializeTest, SnapshotCreatorTemplates) {
  const bool promote_templates_to_read_only = false;
  TestSnapshotCreatorTemplates(promote_templates_to_read_only);
}

TEST_F(UninitializedSerializeTest, SnapshotCreatorTemplatesReadOnlyPromotion) {
  const bool promote_templates_to_read_only = true;
  TestSnapshotCreatorTemplates(promote_templates_to_read_only);
}

namespace context_data_test {

// Data passed to callbacks.
static int serialize_internal_fields_data = 2016;
static int serialize_context_data_data = 2017;
static int deserialize_internal_fields_data = 2018;
static int deserialize_context_data_data = 2019;

InternalFieldData context_data = InternalFieldData{11};
InternalFieldData object_data = InternalFieldData{22};

v8::StartupData SerializeInternalFields(v8::Local<v8::Object> holder, int index,
                                        void* data) {
  CHECK_EQ(data, &serialize_internal_fields_data);
  // Context embedder data must remain intact while JSObject internal fields
  // are serialized.
  v8::Local<v8::Context> context =
      holder->GetCreationContextChecked(v8::Isolate::GetCurrent());
  CHECK_NULL(context->GetAlignedPointerFromEmbedderData(0, kRawDataTag));
  CHECK_EQ(&context_data,
           context->GetAlignedPointerFromEmbedderData(1, kRawDataTag));
  InternalFieldData* field = static_cast<InternalFieldData*>(
      holder->GetAlignedPointerFromInternalField(index, kRawDataTag));
  if (index == 0) {
    CHECK_NULL(field);
    return {nullptr, 0};
  }
  CHECK_EQ(1, index);
  CHECK_EQ(object_data.data, field->data);
  int size = sizeof(*field);
  char* payload = new char[size];
  // We simply use memcpy to serialize the content.
  memcpy(payload, field, size);
  return {payload, size};
}

v8::StartupData SerializeContextData(v8::Local<v8::Context> context, int index,
                                     void* data) {
  CHECK_EQ(data, &serialize_context_data_data);
  InternalFieldData* field = static_cast<InternalFieldData*>(
      context->GetAlignedPointerFromEmbedderData(index, kRawDataTag));
  if (index == 0) {
    CHECK_NULL(field);
    return {nullptr, 0};
  }
  CHECK_EQ(1, index);
  CHECK_EQ(context_data.data, field->data);
  int size = sizeof(*field);
  char* payload = new char[size];
  // We simply use memcpy to serialize the content.
  memcpy(payload, field, size);
  return {payload, size};
}

void DeserializeInternalFields(v8::Local<v8::Object> holder, int index,
                               v8::StartupData payload, void* data) {
  CHECK_EQ(data, &deserialize_internal_fields_data);
  CHECK_EQ(1, index);
  InternalFieldData* field = new InternalFieldData{0};
  memcpy(field, payload.data, payload.raw_size);
  CHECK_EQ(object_data.data, field->data);
  holder->SetAlignedPointerInInternalField(index, field, kInternalFieldDataTag);
}

void DeserializeContextData(v8::Local<v8::Context> context, int index,
                            v8::StartupData payload, void* data) {
  CHECK_EQ(data, &deserialize_context_data_data);
  CHECK_EQ(1, index);
  InternalFieldData* field = new InternalFieldData{0};
  memcpy(field, payload.data, payload.raw_size);
  CHECK_EQ(context_data.data, field->data);
  context->SetAlignedPointerInEmbedderDataV2(index, field,
                                             kInternalFieldDataTag);
}

}  // namespace context_data_test

TEST_F(UninitializedSerializeTest, SerializeContextData) {
  DisableEmbeddedBlobRefcounting();

  v8::SerializeInternalFieldsCallback serialize_internal_fields(
      context_data_test::SerializeInternalFields,
      &context_data_test::serialize_internal_fields_data);
  v8::SerializeContextDataCallback serialize_context_data(
      context_data_test::SerializeContextData,
      &context_data_test::serialize_context_data_data);
  v8::DeserializeInternalFieldsCallback deserialize_internal_fields(
      context_data_test::DeserializeInternalFields,
      &context_data_test::deserialize_internal_fields_data);
  v8::DeserializeContextDataCallback deserialize_context_data(
      context_data_test::DeserializeContextData,
      &context_data_test::deserialize_context_data_data);

  {
    v8::StartupData blob;
    {
      SnapshotCreatorParams params;
      v8::SnapshotCreator creator(params.create_params);
      v8::Isolate* isolate = creator.GetIsolate();
      {
        v8::HandleScope handle_scope(isolate);
        v8::Local<v8::Context> context = v8::Context::New(isolate);
        v8::Context::Scope context_scope(context);
        context->SetAlignedPointerInEmbedderDataV2(0, nullptr, kRawDataTag);
        context->SetAlignedPointerInEmbedderDataV2(
            1, &context_data_test::context_data, kRawDataTag);

        v8::Local<v8::ObjectTemplate> object_template =
            v8::ObjectTemplate::New(isolate);
        object_template->SetInternalFieldCount(2);
        v8::Local<v8::Object> obj =
            object_template->NewInstance(context).ToLocalChecked();
        obj->SetAlignedPointerInInternalField(0, nullptr, kRawDataTag);
        obj->SetAlignedPointerInInternalField(
            1, &context_data_test::object_data, kRawDataTag);

        CHECK(context->Global()
                  ->Set(context, v8_str(isolate, "obj"), obj)
                  .FromJust());
        creator.SetDefaultContext(context, serialize_internal_fields,
                                  serialize_context_data);
      }

      blob =
          creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
    }

    {
      v8::Isolate::CreateParams params;
      params.snapshot_blob = &blob;
      params.array_buffer_allocator = array_buffer_allocator();
      // Test-appropriate equivalent of v8::Isolate::New.
      v8::Isolate* isolate = TestSerializer::NewIsolate(params);
      {
        v8::Isolate::Scope isolate_scope(isolate);

        v8::HandleScope handle_scope(isolate);
        v8::Local<v8::Context> context = v8::Context::New(
            isolate, nullptr, {}, {}, deserialize_internal_fields, nullptr,
            deserialize_context_data);
        InternalFieldData* data = static_cast<InternalFieldData*>(
            context->GetAlignedPointerFromEmbedderData(1,
                                                       kInternalFieldDataTag));
        CHECK_EQ(context_data_test::context_data.data, data->data);
        context->SetAlignedPointerInEmbedderDataV2(1, nullptr, kRawDataTag);
        delete data;

        v8::Local<v8::Value> obj_val =
            context->Global()
                ->Get(context, v8_str(isolate, "obj"))
                .ToLocalChecked();
        CHECK(obj_val->IsObject());
        v8::Local<v8::Object> obj = obj_val.As<v8::Object>();
        InternalFieldData* field = static_cast<InternalFieldData*>(
            obj->GetAlignedPointerFromInternalField(1, kInternalFieldDataTag));
        CHECK_EQ(context_data_test::object_data.data, field->data);
        obj->SetAlignedPointerInInternalField(1, nullptr, kRawDataTag);
        delete field;
      }
      isolate->Dispose();
    }
    delete[] blob.data;
  }
  {
    v8::StartupData blob;
    {
      SnapshotCreatorParams params;
      v8::SnapshotCreator creator(params.create_params);
      v8::Isolate* isolate = creator.GetIsolate();
      {
        v8::HandleScope handle_scope(isolate);

        v8::Local<v8::Context> default_context = v8::Context::New(isolate);
        creator.SetDefaultContext(default_context);

        v8::Local<v8::Context> context = v8::Context::New(isolate);
        v8::Context::Scope context_scope(context);
        context->SetAlignedPointerInEmbedderDataV2(0, nullptr, kRawDataTag);
        context->SetAlignedPointerInEmbedderDataV2(
            1, &context_data_test::context_data, kRawDataTag);

        v8::Local<v8::ObjectTemplate> object_template =
            v8::ObjectTemplate::New(isolate);
        object_template->SetInternalFieldCount(2);
        v8::Local<v8::Object> obj =
            object_template->NewInstance(context).ToLocalChecked();
        obj->SetAlignedPointerInInternalField(0, nullptr, kRawDataTag);
        obj->SetAlignedPointerInInternalField(
            1, &context_data_test::object_data, kRawDataTag);

        CHECK(context->Global()
                  ->Set(context, v8_str(isolate, "obj"), obj)
                  .FromJust());
        CHECK_EQ(0, creator.AddContext(context, serialize_internal_fields,
                                       serialize_context_data));
      }

      blob =
          creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
    }

    {
      v8::Isolate::CreateParams params;
      params.snapshot_blob = &blob;
      params.array_buffer_allocator = array_buffer_allocator();
      // Test-appropriate equivalent of v8::Isolate::New.
      v8::Isolate* isolate = TestSerializer::NewIsolate(params);
      {
        v8::Isolate::Scope isolate_scope(isolate);

        v8::HandleScope handle_scope(isolate);
        v8::Local<v8::Context> context =
            v8::Context::FromSnapshot(isolate, 0, deserialize_internal_fields,
                                      nullptr, v8::MaybeLocal<v8::Value>(),
                                      nullptr, deserialize_context_data)
                .ToLocalChecked();
        InternalFieldData* data = static_cast<InternalFieldData*>(
            context->GetAlignedPointerFromEmbedderData(1,
                                                       kInternalFieldDataTag));
        CHECK_EQ(context_data_test::context_data.data, data->data);
        context->SetAlignedPointerInEmbedderDataV2(1, nullptr, kRawDataTag);
        delete data;

        v8::Local<v8::Value> obj_val =
            context->Global()
                ->Get(context, v8_str(isolate, "obj"))
                .ToLocalChecked();
        CHECK(obj_val->IsObject());
        v8::Local<v8::Object> obj = obj_val.As<v8::Object>();
        InternalFieldData* field = static_cast<InternalFieldData*>(
            obj->GetAlignedPointerFromInternalField(1, kInternalFieldDataTag));
        CHECK_EQ(context_data_test::object_data.data, field->data);
        obj->SetAlignedPointerInInternalField(1, nullptr, kRawDataTag);
        delete field;
      }
      isolate->Dispose();
    }
    delete[] blob.data;
  }
  {
    // Check that embedder pointers set on a context serialize into a snapshot
    // as nullptr if a context_data_serializer is not provided.

    char raw_data[] = "hey hey hey";
    v8::StartupData blob;
    {
      SnapshotCreatorParams params;
      v8::SnapshotCreator creator(params.create_params);
      v8::Isolate* isolate = creator.GetIsolate();
      {
        v8::HandleScope handle_scope(isolate);

        v8::Local<v8::Context> default_context = v8::Context::New(isolate);
        creator.SetDefaultContext(default_context);

        v8::Local<v8::Context> context = v8::Context::New(isolate);
        v8::Context::Scope context_scope(context);
        context->SetAlignedPointerInEmbedderDataV2(0, nullptr, kRawDataTag);
        context->SetAlignedPointerInEmbedderDataV2(1, raw_data, kRawDataTag);

        v8::Local<v8::ObjectTemplate> object_template =
            v8::ObjectTemplate::New(isolate);
        v8::Local<v8::Object> obj =
            object_template->NewInstance(context).ToLocalChecked();
        USE(obj);
        CHECK(context->Global()
                  ->Set(context, v8_str(isolate, "obj"), obj)
                  .FromJust());
        CHECK_EQ(0, creator.AddContext(context));
      }

      blob =
          creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
    }

    {
      v8::Isolate::CreateParams params;
      params.snapshot_blob = &blob;
      params.array_buffer_allocator = array_buffer_allocator();
      // Test-appropriate equivalent of v8::Isolate::New.
      v8::Isolate* isolate = TestSerializer::NewIsolate(params);
      {
        v8::Isolate::Scope isolate_scope(isolate);

        v8::HandleScope handle_scope(isolate);
        v8::Local<v8::Context> context =
            v8::Context::FromSnapshot(isolate, 0).ToLocalChecked();
        CHECK_NULL(context->GetAlignedPointerFromEmbedderData(0, kRawDataTag));
        // Embedder pointers stored in embedder slots are always cleared during
        // snapshot serialization if no custom serializer/deserializer is
        // provided.
        CHECK_NULL(context->GetAlignedPointerFromEmbedderData(1, kRawDataTag));
      }
      isolate->Dispose();
    }
    delete[] blob.data;
  }

  FreeCurrentEmbeddedBlob();
}

class DummyWrappable : public v8::Object::Wrappable {
 public:
  void Trace(cppgc::Visitor* visitor) const override {
    v8::Object::Wrappable::Trace(visitor);
  }

  bool is_special = false;
};

static constexpr char kSpecialTag = 1;

static v8::StartupData SerializeAPIWrapperCallback(Local<v8::Object> holder,
                                                   void* cpp_heap_pointer,
                                                   void* data) {
  auto* wrappable = reinterpret_cast<DummyWrappable*>(cpp_heap_pointer);
  if (wrappable && wrappable->is_special) {
    *reinterpret_cast<int64_t*>(data) += 1;
    return v8::StartupData{&kSpecialTag, 1};
  }
  return v8::StartupData{nullptr, 0};
}

static void DeserializeAPIWrapperCallback(Local<v8::Object> holder,
                                          v8::StartupData payload, void* data) {
  if (payload.raw_size == 1 &&
      *reinterpret_cast<const char*>(payload.data) == kSpecialTag) {
    *reinterpret_cast<int64_t*>(data) -= 1;
  }
}

START_ALLOW_USE_DEPRECATED()

TEST_F(UninitializedSerializeTest, SerializeApiWrapperData) {
  DisableEmbeddedBlobRefcounting();

  int64_t special_objects_encountered = 0;

  v8::SerializeAPIWrapperCallback serialize_api_fields(
      &SerializeAPIWrapperCallback, &special_objects_encountered);
  v8::DeserializeAPIWrapperCallback deserialize_api_fields(
      &DeserializeAPIWrapperCallback, &special_objects_encountered);

  v8::StartupData blob;
  auto* platform = V8::GetCurrentPlatform();
  {
    // Create a blob with API wrapper objects. One of the objects is marked as
    // special which results in providing a tag via embedder callbacks.

    SnapshotCreatorParams params;
    params.create_params.cpp_heap =
        v8::CppHeap::Create(platform, v8::CppHeapCreateParams({})).release();
    v8::SnapshotCreator creator(params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    v8::CppHeap* cpp_heap = isolate->GetCppHeap();
    DummyWrappable *wrappable1, *wrappable2;
    {
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);

      v8::Local<v8::FunctionTemplate> function_template =
          v8::FunctionTemplate::New(isolate);
      auto object_template = function_template->InstanceTemplate();

      v8::Local<v8::Object> obj1 =
          object_template->NewInstance(context).ToLocalChecked();
      wrappable1 = cppgc::MakeGarbageCollected<DummyWrappable>(
          cpp_heap->GetAllocationHandle());
      v8::Object::Wrap<i::kTagForTesting>(isolate, obj1, wrappable1);
      CHECK_EQ(wrappable1,
               v8::Object::Unwrap<i::kTagForTesting>(isolate, obj1));
      CHECK(context->Global()
                ->Set(context, v8_str(isolate, "obj1"), obj1)
                .FromJust());

      v8::Local<v8::Object> obj2 =
          object_template->NewInstance(context).ToLocalChecked();
      wrappable2 = cppgc::MakeGarbageCollected<DummyWrappable>(
          cpp_heap->GetAllocationHandle());
      wrappable2->is_special = true;
      v8::Object::Wrap<i::kTagForTesting>(isolate, obj2, wrappable2);
      CHECK_EQ(wrappable2,
               v8::Object::Unwrap<i::kTagForTesting>(isolate, obj2));
      CHECK(context->Global()
                ->Set(context, v8_str(isolate, "obj2"), obj2)
                .FromJust());

      creator.SetDefaultContext(context, SerializeInternalFieldsCallback(),
                                SerializeContextDataCallback(),
                                serialize_api_fields);
    }
    blob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
    CHECK_EQ(special_objects_encountered, 1);
  }
  {
    // Initialize an Isolate from the blob.

    v8::Isolate::CreateParams params;
    params.snapshot_blob = &blob;
    params.array_buffer_allocator = array_buffer_allocator();
    // Test-appropriate equivalent of v8::Isolate::New.
    v8::Isolate* isolate = TestSerializer::NewIsolate(params);
    {
      v8::Isolate::Scope isolate_scope(isolate);
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(
          isolate, nullptr, {}, {}, DeserializeInternalFieldsCallback(),
          nullptr, DeserializeContextDataCallback(), deserialize_api_fields);
      v8::Local<v8::Value> obj1 = context->Global()
                                      ->Get(context, v8_str(isolate, "obj1"))
                                      .ToLocalChecked();
      CHECK(obj1->IsObject());
      v8::Local<v8::Value> obj2 = context->Global()
                                      ->Get(context, v8_str(isolate, "obj2"))
                                      .ToLocalChecked();
      CHECK(obj2->IsObject());
      CHECK_EQ(nullptr, v8::Object::Unwrap<CppHeapPointerTag::kNullTag>(
                            isolate, obj1.As<v8::Object>()));
      CHECK_EQ(nullptr, v8::Object::Unwrap<CppHeapPointerTag::kNullTag>(
                            isolate, obj2.As<v8::Object>()));
      CHECK_EQ(special_objects_encountered, 0);
    }
    isolate->Dispose();
  }
  delete[] blob.data;
  FreeCurrentEmbeddedBlob();
}

END_ALLOW_USE_DEPRECATED()

MaybeLocal<v8::Module> ResolveCallback(Local<v8::Context> context,
                                       Local<v8::String> specifier,
                                       Local<v8::FixedArray> import_attributes,
                                       Local<v8::Module> referrer) {
  return {};
}

TEST_F(UninitializedSerializeTest, SnapshotCreatorAddData) {
  DisableEmbeddedBlobRefcounting();
  v8::StartupData blob;

  // i::PerformCastCheck(Data*) should compile and be no-op
  {
    v8::Local<v8::Data> data;
    i::PerformCastCheck(*data);
  }

  {
    SnapshotCreatorParams testing_params;
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    v8::Eternal<v8::Value> eternal_number;
    v8::Persistent<v8::Value> persistent_number_1;
    v8::Persistent<v8::Value> persistent_number_2;
    v8::Persistent<v8::Context> persistent_context;
    {
      v8::HandleScope handle_scope(isolate);

      eternal_number.Set(isolate, v8_num(isolate, 2017));
      persistent_number_1.Reset(isolate, v8_num(isolate, 2018));
      persistent_number_2.Reset(isolate, v8_num(isolate, 2019));

      v8::Local<v8::Context> context = v8::Context::New(isolate);
      CHECK_EQ(0u, creator.AddData(context, persistent_number_2.Get(isolate)));
      creator.SetDefaultContext(context);
      context = v8::Context::New(isolate);
      persistent_context.Reset(isolate, context);

      v8::Context::Scope context_scope(context);

      v8::Local<v8::Object> object =
          CompileRun(isolate, "({ p: 12 })").As<v8::Object>();

      v8::Local<v8::ObjectTemplate> object_template =
          v8::ObjectTemplate::New(isolate);
      object_template->SetInternalFieldCount(3);

      v8::Local<v8::Private> private_symbol =
          v8::Private::ForApi(isolate, v8_str(isolate, "private_symbol"));

      v8::Local<v8::Signature> signature =
          v8::Signature::New(isolate, v8::FunctionTemplate::New(isolate));

      v8::ScriptOrigin origin(v8_str(isolate, ""), {}, {}, {}, {}, {}, {}, {},
                              true);
      v8::ScriptCompiler::Source source(
          v8::String::NewFromUtf8Literal(
              isolate, "export let a = 42; globalThis.a = {};"),
          origin);
      v8::Local<v8::Module> module =
          v8::ScriptCompiler::CompileModule(isolate, &source).ToLocalChecked();
      module->InstantiateModule(context, ResolveCallback).ToChecked();
      module->Evaluate(context).ToLocalChecked();

      CHECK_EQ(0u, creator.AddData(context, object));
      CHECK_EQ(1u,
               creator.AddData(context, v8_str(isolate, "context-dependent")));
      CHECK_EQ(2u, creator.AddData(context, persistent_number_1.Get(isolate)));
      CHECK_EQ(3u, creator.AddData(context, object_template));
      CHECK_EQ(4u, creator.AddData(context, persistent_context.Get(isolate)));
      CHECK_EQ(5u, creator.AddData(context, module));
      creator.AddContext(context);

      CHECK_EQ(0u, creator.AddData(v8_str(isolate, "context-independent")));
      CHECK_EQ(1u, creator.AddData(eternal_number.Get(isolate)));
      CHECK_EQ(2u, creator.AddData(object_template));
      CHECK_EQ(3u, creator.AddData(v8::FunctionTemplate::New(isolate)));
      CHECK_EQ(4u, creator.AddData(private_symbol));
      CHECK_EQ(5u, creator.AddData(signature));
    }

    blob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
  }

  {
    v8::Isolate::CreateParams params;
    params.snapshot_blob = &blob;
    params.array_buffer_allocator = array_buffer_allocator();
    // Test-appropriate equivalent of v8::Isolate::New.
    v8::Isolate* isolate = TestSerializer::NewIsolate(params);
    {
      v8::Isolate::Scope isolate_scope(isolate);
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context =
          v8::Context::FromSnapshot(isolate, 0).ToLocalChecked();

      // Check serialized data on the context.
      v8::Local<v8::Object> object =
          context->GetDataFromSnapshotOnce<v8::Object>(0).ToLocalChecked();
      CHECK(context->GetDataFromSnapshotOnce<v8::Object>(0).IsEmpty());
      CHECK_EQ(12, object->Get(context, v8_str(isolate, "p"))
                       .ToLocalChecked()
                       ->Int32Value(context)
                       .FromJust());

      v8::Local<v8::String> string =
          context->GetDataFromSnapshotOnce<v8::String>(1).ToLocalChecked();
      CHECK(context->GetDataFromSnapshotOnce<v8::String>(1).IsEmpty());
      CHECK(string->Equals(context, v8_str(isolate, "context-dependent"))
                .FromJust());

      v8::Local<v8::Number> number =
          context->GetDataFromSnapshotOnce<v8::Number>(2).ToLocalChecked();
      CHECK(context->GetDataFromSnapshotOnce<v8::Number>(2).IsEmpty());
      CHECK_EQ(2018, number->Int32Value(context).FromJust());

      v8::Local<v8::ObjectTemplate> templ =
          context->GetDataFromSnapshotOnce<v8::ObjectTemplate>(3)
              .ToLocalChecked();
      CHECK(context->GetDataFromSnapshotOnce<v8::ObjectTemplate>(3).IsEmpty());
      CHECK_EQ(3, templ->InternalFieldCount());

      v8::Local<v8::Context> serialized_context =
          context->GetDataFromSnapshotOnce<v8::Context>(4).ToLocalChecked();
      CHECK(context->GetDataFromSnapshotOnce<v8::Context>(4).IsEmpty());
      CHECK_EQ(*v8::Utils::OpenDirectHandle(*serialized_context),
               *v8::Utils::OpenDirectHandle(*context));

      v8::Local<v8::Module> serialized_module =
          context->GetDataFromSnapshotOnce<v8::Module>(5).ToLocalChecked();
      CHECK(context->GetDataFromSnapshotOnce<v8::Context>(5).IsEmpty());
      {
        v8::Context::Scope context_scope(context);
        v8::Local<v8::Object> mod_ns =
            serialized_module->GetModuleNamespace().As<v8::Object>();
        CHECK(mod_ns->Get(context, v8_str(isolate, "a"))
                  .ToLocalChecked()
                  ->StrictEquals(v8_num(isolate, 42.0)));
      }

      CHECK(context->GetDataFromSnapshotOnce<v8::Value>(6).IsEmpty());

      // Check serialized data on the isolate.
      string = isolate->GetDataFromSnapshotOnce<v8::String>(0).ToLocalChecked();
      CHECK(context->GetDataFromSnapshotOnce<v8::String>(0).IsEmpty());
      CHECK(string->Equals(context, v8_str(isolate, "context-independent"))
                .FromJust());

      number = isolate->GetDataFromSnapshotOnce<v8::Number>(1).ToLocalChecked();
      CHECK(isolate->GetDataFromSnapshotOnce<v8::Number>(1).IsEmpty());
      CHECK_EQ(2017, number->Int32Value(context).FromJust());

      templ = isolate->GetDataFromSnapshotOnce<v8::ObjectTemplate>(2)
                  .ToLocalChecked();
      CHECK(isolate->GetDataFromSnapshotOnce<v8::ObjectTemplate>(2).IsEmpty());
      CHECK_EQ(3, templ->InternalFieldCount());

      isolate->GetDataFromSnapshotOnce<v8::FunctionTemplate>(3)
          .ToLocalChecked();
      CHECK(
          isolate->GetDataFromSnapshotOnce<v8::FunctionTemplate>(3).IsEmpty());

      isolate->GetDataFromSnapshotOnce<v8::Private>(4).ToLocalChecked();
      CHECK(isolate->GetDataFromSnapshotOnce<v8::Private>(4).IsEmpty());

      isolate->GetDataFromSnapshotOnce<v8::Signature>(5).ToLocalChecked();
      CHECK(isolate->GetDataFromSnapshotOnce<v8::Signature>(5).IsEmpty());

      CHECK(isolate->GetDataFromSnapshotOnce<v8::Value>(7).IsEmpty());
    }
    isolate->Dispose();
  }
  {
    SnapshotCreatorParams testing_params(nullptr, &blob);
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    {
      // Adding data to a snapshot replaces the list of existing data.
      v8::HandleScope hscope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      creator.SetDefaultContext(context);
      context = v8::Context::FromSnapshot(isolate, 0).ToLocalChecked();
      v8::Local<v8::String> string =
          context->GetDataFromSnapshotOnce<v8::String>(1).ToLocalChecked();
      CHECK(context->GetDataFromSnapshotOnce<v8::String>(1).IsEmpty());
      CHECK(string->Equals(context, v8_str(isolate, "context-dependent"))
                .FromJust());
      v8::Local<v8::Number> number =
          isolate->GetDataFromSnapshotOnce<v8::Number>(1).ToLocalChecked();
      CHECK(isolate->GetDataFromSnapshotOnce<v8::Number>(1).IsEmpty());
      CHECK_EQ(2017, number->Int32Value(context).FromJust());

      CHECK_EQ(0u, creator.AddData(context, v8_num(isolate, 2016)));
      CHECK_EQ(0u, creator.AddContext(context));
      CHECK_EQ(0u, creator.AddData(v8_str(isolate, "stuff")));
    }
    delete[] blob.data;
    blob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
  }
  {
    v8::Isolate::CreateParams params;
    params.snapshot_blob = &blob;
    params.array_buffer_allocator = array_buffer_allocator();
    // Test-appropriate equivalent of v8::Isolate::New.
    v8::Isolate* isolate = TestSerializer::NewIsolate(params);
    {
      v8::Isolate::Scope isolate_scope(isolate);
      v8::HandleScope handle_scope(isolate);

      // Context where we did not re-add data no longer has data.
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      CHECK(context->GetDataFromSnapshotOnce<v8::Object>(0).IsEmpty());

      // Context where we re-added data has completely new ones.
      context = v8::Context::FromSnapshot(isolate, 0).ToLocalChecked();
      v8::Local<v8::Value> value =
          context->GetDataFromSnapshotOnce<v8::Value>(0).ToLocalChecked();
      CHECK_EQ(2016, value->Int32Value(context).FromJust());
      CHECK(context->GetDataFromSnapshotOnce<v8::Value>(1).IsEmpty());

      // Ditto for the isolate.
      v8::Local<v8::String> string =
          isolate->GetDataFromSnapshotOnce<v8::String>(0).ToLocalChecked();
      CHECK(string->Equals(context, v8_str(isolate, "stuff")).FromJust());
      CHECK(context->GetDataFromSnapshotOnce<v8::String>(1).IsEmpty());
    }
    isolate->Dispose();
  }
  delete[] blob.data;
  FreeCurrentEmbeddedBlob();
}

TEST_F(UninitializedSerializeTest, SnapshotCreatorUnknownHandles) {
  v8::StartupData blob;

  {
    SnapshotCreatorParams testing_params;
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    v8::Eternal<v8::Value> eternal_number;
    v8::Persistent<v8::Value> persistent_number;
    {
      v8::HandleScope handle_scope(isolate);

      eternal_number.Set(isolate, v8_num(isolate, 2017));
      persistent_number.Reset(isolate, v8_num(isolate, 2018));

      v8::Local<v8::Context> context = v8::Context::New(isolate);
      creator.SetDefaultContext(context);
    }

    blob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
  }
  delete[] blob.data;
}

TEST_F(UninitializedSerializeTest, SnapshotAccessorDescriptors) {
  const char* source1 =
      "var bValue = 38;\n"
      "Object.defineProperty(this, 'property1', {\n"
      "    get() { return bValue; },\n"
      "    set(newValue) { bValue = newValue; },\n"
      "});";
  v8::StartupData data1 = CreateSnapshotDataBlob(source1);

  v8::Isolate::CreateParams params1;
  params1.snapshot_blob = &data1;
  params1.array_buffer_allocator = array_buffer_allocator();

  v8::Isolate* isolate1 = v8::Isolate::New(params1);
  {
    v8::Isolate::Scope i_scope(isolate1);
    v8::HandleScope h_scope(isolate1);
    v8::Local<v8::Context> context = v8::Context::New(isolate1);
    v8::Context::Scope c_scope(context);
    ExpectInt32(isolate1, "this.property1", 38);
  }
  isolate1->Dispose();
  delete[] data1.data;
}

TEST_F(UninitializedSerializeTest,
       SnapshotObjectDefinePropertyWhenNewGlobalTemplate) {
  const char* source1 =
      "Object.defineProperty(this, 'property1', {\n"
      "  value: 42,\n"
      "  writable: false\n"
      "});\n"
      "var bValue = 38;\n"
      "Object.defineProperty(this, 'property2', {\n"
      "  get() { return bValue; },\n"
      "  set(newValue) { bValue = newValue; }\n"
      "});";
  v8::StartupData data1 = CreateSnapshotDataBlob(source1);

  v8::Isolate::CreateParams params1;
  params1.snapshot_blob = &data1;
  params1.array_buffer_allocator = array_buffer_allocator();

  v8::Isolate* isolate1 = v8::Isolate::New(params1);
  {
    v8::Isolate::Scope i_scope(isolate1);
    v8::HandleScope h_scope(isolate1);
    v8::Local<v8::ObjectTemplate> global_template =
        v8::ObjectTemplate::New(isolate1);
    v8::Local<v8::Context> context =
        v8::Context::New(isolate1, nullptr, global_template);
    v8::Context::Scope c_scope(context);
    ExpectInt32(isolate1, "this.property1", 42);
    ExpectInt32(isolate1, "this.property2", 38);
  }
  isolate1->Dispose();
  delete[] data1.data;
}

TEST_F(UninitializedSerializeTest, SnapshotCreatorIncludeGlobalProxy) {
  DisableEmbeddedBlobRefcounting();
  v8::StartupData blob;

  {
    SnapshotCreatorParams testing_params(original_external_references);
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    {
      // Set default context. This context implicitly does *not* serialize
      // the global proxy, and upon deserialization one has to be created
      // in the bootstrapper from the global object template.
      // Side effects from extensions are persisted though.
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::ObjectTemplate> global_template =
          v8::ObjectTemplate::New(isolate);
      v8::Local<v8::FunctionTemplate> callback =
          v8::FunctionTemplate::New(isolate, SerializedCallback);
      global_template->Set(isolate, "f", callback);
      global_template->SetHandler(v8::NamedPropertyHandlerConfiguration(
          NamedPropertyGetterForSerialization));
      v8::Local<v8::Context> context =
          v8::Context::New(isolate, nullptr, global_template);
      v8::Context::Scope context_scope(context);
      CompileRun(isolate,
                 "function h() { return 13; };"
                 "function i() { return 14; };"
                 "var o = { p: 7 };");
      ExpectInt32(isolate, "f()", 42);
      ExpectInt32(isolate, "h()", 13);
      ExpectInt32(isolate, "o.p", 7);
      ExpectInt32(isolate, "x", 2016);
      creator.SetDefaultContext(context);
    }
    {
      // Add additional context. This context implicitly *does* serialize
      // the global proxy, and upon deserialization one has to be created
      // in the bootstrapper from the global object template.
      // Side effects from extensions are persisted.
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::ObjectTemplate> global_template =
          v8::ObjectTemplate::New(isolate);
      v8::Local<v8::FunctionTemplate> callback =
          v8::FunctionTemplate::New(isolate, SerializedCallback);
      global_template->SetInternalFieldCount(3);
      global_template->Set(isolate, "f", callback);
      global_template->SetHandler(v8::NamedPropertyHandlerConfiguration(
          NamedPropertyGetterForSerialization));
      global_template->SetNativeDataProperty(v8_str(isolate, "y"),
                                             AccessorForSerialization);
      v8::Local<v8::Private> priv =
          v8::Private::ForApi(isolate, v8_str(isolate, "cached"));
      global_template->SetAccessorProperty(
          v8_str(isolate, "cached"),
          v8::FunctionTemplate::NewWithCache(isolate, SerializedCallback, priv,
                                             v8::Local<v8::Value>()));
      v8::Local<v8::Context> context =
          v8::Context::New(isolate, nullptr, global_template);
      v8::Context::Scope context_scope(context);

      CHECK(context->Global()
                ->SetPrivate(context, priv, v8_str(isolate, "cached string"))
                .FromJust());
      v8::Local<v8::Private> hidden =
          v8::Private::ForApi(isolate, v8_str(isolate, "hidden"));
      CHECK(context->Global()
                ->SetPrivate(context, hidden, v8_str(isolate, "hidden string"))
                .FromJust());

      ExpectInt32(isolate, "f()", 42);
      ExpectInt32(isolate, "x", 2016);
      ExpectInt32(isolate, "y", 2017);
      CHECK(v8_str(isolate, "hidden string")
                ->Equals(context, context->Global()
                                      ->GetPrivate(context, hidden)
                                      .ToLocalChecked())
                .FromJust());

      CHECK_EQ(0u,
               creator.AddContext(context, v8::SerializeInternalFieldsCallback(
                                               SerializeInternalFields,
                                               reinterpret_cast<void*>(2016))));
    }
    blob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
  }

  {
    v8::Isolate::CreateParams params;
    params.snapshot_blob = &blob;
    params.array_buffer_allocator = array_buffer_allocator();
    params.external_references = original_external_references;
    // Test-appropriate equivalent of v8::Isolate::New.
    v8::Isolate* isolate = TestSerializer::NewIsolate(params);
    {
      v8::Isolate::Scope isolate_scope(isolate);
      // We can introduce new extensions, which could override functions already
      // in the snapshot.
      auto extension =
          std::make_unique<v8::Extension>("new extension",
                                          "function i() { return 24; }"
                                          "function j() { return 25; }"
                                          "let a = 26;"
                                          "try {"
                                          "  if (o.p == 7) o.p++;"
                                          "} catch {}");
      v8::Extension* extension_ptr = extension.get();
      extension->set_auto_enable(true);
      v8::RegisterExtension(std::move(extension));
      {
        // Create a new context from default context snapshot. This will also
        // deserialize its global object with interceptor.
        v8::HandleScope handle_scope(isolate);
        v8::Local<v8::Context> context = v8::Context::New(isolate);
        v8::Context::Scope context_scope(context);
        ExpectInt32(isolate, "f()", 42);
        ExpectInt32(isolate, "h()", 13);
        ExpectInt32(isolate, "i()", 24);
        ExpectInt32(isolate, "j()", 25);
        ExpectInt32(isolate, "o.p", 8);
        ExpectInt32(isolate, "a", 26);
        ExpectInt32(isolate, "x", 2016);
      }
      {
        // Create a new context from first additional context snapshot. This
        // will use the global object from the snapshot, including interceptor.
        v8::HandleScope handle_scope(isolate);
        v8::Local<v8::Context> context =
            v8::Context::FromSnapshot(
                isolate, 0,
                v8::DeserializeInternalFieldsCallback(
                    DeserializeInternalFields, reinterpret_cast<void*>(2017)))
                .ToLocalChecked();

        {
          v8::Context::Scope context_scope(context);
          ExpectInt32(isolate, "f()", 42);
          ExpectInt32(isolate, "i()", 24);
          ExpectInt32(isolate, "j()", 25);
          ExpectInt32(isolate, "x", 2016);
          v8::Local<v8::Private> hidden =
              v8::Private::ForApi(isolate, v8_str(isolate, "hidden"));
          CHECK(v8_str(isolate, "hidden string")
                    ->Equals(context, context->Global()
                                          ->GetPrivate(context, hidden)
                                          .ToLocalChecked())
                    .FromJust());
          ExpectString(isolate, "cached", "cached string");
        }

        v8::Local<v8::Object> global = context->Global();
        CHECK_EQ(3, global->InternalFieldCount());
        context->DetachGlobal();

        // New context, but reuse global proxy.
        v8::ExtensionConfiguration* no_extensions = nullptr;
        v8::Local<v8::Context> context2 =
            v8::Context::FromSnapshot(
                isolate, 0,
                v8::DeserializeInternalFieldsCallback(
                    DeserializeInternalFields, reinterpret_cast<void*>(2017)),
                no_extensions, global)
                .ToLocalChecked();
        {
          v8::Context::Scope context_scope(context2);
          ExpectInt32(isolate, "f()", 42);
          ExpectInt32(isolate, "i()", 24);
          ExpectInt32(isolate, "j()", 25);
          ExpectInt32(isolate, "x", 2016);
          v8::Local<v8::Private> hidden =
              v8::Private::ForApi(isolate, v8_str(isolate, "hidden"));
          CHECK(v8_str(isolate, "hidden string")
                    ->Equals(context2, context2->Global()
                                           ->GetPrivate(context2, hidden)
                                           .ToLocalChecked())
                    .FromJust());

          // Set cached accessor property again.
          v8::Local<v8::Private> priv =
              v8::Private::ForApi(isolate, v8_str(isolate, "cached"));
          CHECK(context2->Global()
                    ->SetPrivate(context2, priv,
                                 v8_str(isolate, "cached string 1"))
                    .FromJust());
          ExpectString(isolate, "cached", "cached string 1");
        }

        CHECK(context2->Global()->Equals(context2, global).FromJust());
      }
      extension_ptr->set_auto_enable(false);
    }
    isolate->Dispose();
  }
  for (auto data : deserialized_data) delete data;
  deserialized_data.clear();
  delete[] blob.data;
  FreeCurrentEmbeddedBlob();
}

TEST_F(UninitializedSerializeTest,
       SnapshotCreatorSerializeInterceptorInOldSpace) {
  DisableEmbeddedBlobRefcounting();
  v8::StartupData blob;

  {
    SnapshotCreatorParams testing_params(original_external_references);
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();

    {
      v8::HandleScope handle_scope(isolate);

      v8::Local<v8::ObjectTemplate> global_template =
          v8::ObjectTemplate::New(isolate);

      NamedPropertyHandlerConfiguration config(
          NamedPropertyGetterForSerialization, {}, {}, {}, {}, {}, {},
          v8_str(isolate, "test"),  // Stop it from being promoted to RO space.
          PropertyHandlerFlags::kHasNoSideEffect);

      global_template->SetHandler(config);

      v8::Local<v8::Context> context =
          v8::Context::New(isolate, nullptr, global_template);
      v8::Context::Scope context_scope(context);
      ExpectInt32(isolate, "x", 2016);
      creator.SetDefaultContext(context);
    }

    blob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
  }

  {
    v8::Isolate::CreateParams params;
    params.snapshot_blob = &blob;
    params.array_buffer_allocator = array_buffer_allocator();
    params.external_references = original_external_references;
    // Test-appropriate equivalent of v8::Isolate::New.
    v8::Isolate* isolate = TestSerializer::NewIsolate(params);
    {
      v8::Isolate::Scope isolate_scope(isolate);
      v8::HandleScope handle_scope(isolate);

      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);

      // Check that the InterceptorInfo is not promoted to RO space after
      // deserialization.
      i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);
      CHECK(i_isolate->global_object()->map()->has_named_interceptor());
      CHECK(i_isolate->heap()->InOldSpace(
          i_isolate->global_object()->GetNamedInterceptor()));

      ExpectInt32(isolate, "x", 2016);  // Check deserialized getter.
      // Check the unset interceptors.
      CompileRun(isolate,
                 "Object.defineProperty(globalThis, 'test', {"
                 "  value: 0, enumerable: true"
                 "})");
      ExpectFalse(isolate, "delete globalThis.test");
      ExpectTrue(isolate, "Object.keys(globalThis).includes('test')");
    }

    isolate->Dispose();
  }
  delete[] blob.data;
  FreeCurrentEmbeddedBlob();
}

TEST_F(UninitializedSerializeTest, ReinitializeHashSeedJSCollectionRehashable) {
  FlagScope<bool> rehash_snapshot(&i::v8_flags.rehash_snapshot, true);
  FlagScope<uint64_t> hash_seed(&i::v8_flags.hash_seed, 42);
  FlagScope<bool> allow_natives_syntax(&i::v8_flags.allow_natives_syntax, true);
  DisableEmbeddedBlobRefcounting();
  v8::StartupData blob;
  {
    SnapshotCreatorParams testing_params;
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    {
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      // Create an object with an ordered hash table.
      CompileRun(isolate,
                 "var m = new Map();"
                 "m.set('a', 1);"
                 "m.set('b', 2);"
                 "var s = new Set();"
                 "s.add(1);"
                 "s.add(globalThis);");
      ExpectInt32(isolate, "m.get('b')", 2);
      ExpectTrue(isolate, "s.has(1)");
      ExpectTrue(isolate, "s.has(globalThis)");
      creator.SetDefaultContext(context);
    }
    blob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
    CHECK(blob.CanBeRehashed());
  }

  FlagScope<uint64_t> deserialize_hash_seed(&i::v8_flags.hash_seed, 1337);
  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = array_buffer_allocator();
  create_params.snapshot_blob = &blob;
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  {
    v8::Isolate::Scope isolate_scope(isolate);
    // Check that rehashing has been performed.
    CHECK_EQ(static_cast<uint64_t>(1337),
             HashSeed(reinterpret_cast<i::Isolate*>(isolate)).seed());
    v8::HandleScope handle_scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(isolate);
    CHECK(!context.IsEmpty());
    v8::Context::Scope context_scope(context);
    ExpectInt32(isolate, "m.get('b')", 2);
    ExpectTrue(isolate, "s.has(1)");
    ExpectTrue(isolate, "s.has(globalThis)");
  }
  isolate->Dispose();
  delete[] blob.data;
  FreeCurrentEmbeddedBlob();
}

TEST_F(UninitializedSerializeTest, ReinitializeHashSeedNameToIndexRehashable) {
  FlagScope<bool> rehash_snapshot(&i::v8_flags.rehash_snapshot, true);
  FlagScope<uint64_t> hash_seed(&i::v8_flags.hash_seed, 42);
  FlagScope<bool> allow_natives_syntax(&i::v8_flags.allow_natives_syntax, true);
  DisableEmbeddedBlobRefcounting();
  v8::StartupData blob;
  {
    SnapshotCreatorParams testing_params;
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    {
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      // Be sure to use the name-to-index hash table.
      static_assert(kScopeInfoMaxInlinedLocalNamesSize < 80);
      CompileRun(isolate,
                 "class a { "
                 "  #x0; #x1; #x2; #x3; #x4; #x5; #x6; #x7; #x8; #x9;"
                 "  #x10; #x11; #x12; #x13; #x14; #x15; #x16; #x17; #x18; #x19;"
                 "  #x20; #x21; #x22; #x23; #x24; #x25; #x26; #x27; #x28; #x29;"
                 "  #x30; #x31; #x32; #x33; #x34; #x35; #x36; #x37; #x38; #x39;"
                 "  #x40; #x41; #x42; #x43; #x44; #x45; #x46; #x47; #x48; #x49;"
                 "  #x50; #x51; #x52; #x53; #x54; #x55; #x56; #x57; #x58; #x59;"
                 "  #x60; #x61; #x62; #x63; #x64; #x65; #x66; #x67; #x68; #x69;"
                 "  #x70; #x71; #x72; #x73; #x74; #x75; #x76; #x77; #x78; #x79;"
                 "  static #foo() { return new Error(); }"
                 "  f() { return this.#foo(); } }"
                 "let o = new a()");
      creator.SetDefaultContext(context);
    }
    blob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
    CHECK(blob.CanBeRehashed());
  }

  FlagScope<uint64_t> deserialize_hash_seed(&i::v8_flags.hash_seed, 1337);
  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = array_buffer_allocator();
  create_params.snapshot_blob = &blob;
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  {
    v8::Isolate::Scope isolate_scope(isolate);
    // Check that rehashing has been performed.
    CHECK_EQ(static_cast<uint64_t>(1337),
             HashSeed(reinterpret_cast<i::Isolate*>(isolate)).seed());
    v8::HandleScope handle_scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(isolate);
    CHECK(!context.IsEmpty());
    v8::Context::Scope context_scope(context);
    CompileRun(isolate, "try {o.f()} catch(o) { o; }");
  }
  isolate->Dispose();
  delete[] blob.data;
  FreeCurrentEmbeddedBlob();
}

TEST_F(UninitializedSerializeTest, ReinitializeHashSeedRehashable) {
  FlagScope<bool> rehash_snapshot(&i::v8_flags.rehash_snapshot, true);
  FlagScope<uint64_t> hash_seed(&i::v8_flags.hash_seed, 42);
  FlagScope<bool> allow_natives_syntax(&i::v8_flags.allow_natives_syntax, true);
  DisableEmbeddedBlobRefcounting();
  v8::StartupData blob;
  {
    SnapshotCreatorParams testing_params;
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    {
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      // Create dictionary mode object.
      CompileRun(isolate,
                 "var a = new Array(10000);"
                 "%NormalizeElements(a);"
                 "a[133] = 1;"
                 "a[177] = 2;"
                 "a[971] = 3;"
                 "a[7997] = 4;"
                 "a[2111] = 5;"
                 "var o = {};"
                 "%OptimizeObjectForAddingMultipleProperties(o, 3);"
                 "o.a = 1;"
                 "o.b = 2;"
                 "o.c = 3;"
                 "var p = { foo: 1 };"  // Test rehashing of transition arrays.
                 "p = JSON.parse('{\"foo\": {\"x\": 1}}');");
      i::DirectHandle<i::Object> i_a =
          v8::Utils::OpenDirectHandle(*CompileRun(isolate, "a"));
      i::DirectHandle<i::Object> i_o =
          v8::Utils::OpenDirectHandle(*CompileRun(isolate, "o"));
      CHECK(IsJSArray(*i_a));
      CHECK(IsJSObject(*i_a));
      CHECK(!i::Cast<i::JSArray>(i_a)->HasFastElements());
      CHECK(!i::Cast<i::JSObject>(i_o)->HasFastProperties());
      ExpectInt32(isolate, "a[2111]", 5);
      ExpectInt32(isolate, "o.c", 3);
      creator.SetDefaultContext(context);
    }
    blob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
    CHECK(blob.CanBeRehashed());
  }

  FlagScope<uint64_t> deserialize_hash_seed(&i::v8_flags.hash_seed, 1337);
  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = array_buffer_allocator();
  create_params.snapshot_blob = &blob;
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  {
    v8::Isolate::Scope isolate_scope(isolate);
    // Check that rehashing has been performed.
    CHECK_EQ(static_cast<uint64_t>(1337),
             HashSeed(reinterpret_cast<i::Isolate*>(isolate)).seed());
    v8::HandleScope handle_scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(isolate);
    CHECK(!context.IsEmpty());
    v8::Context::Scope context_scope(context);
    i::DirectHandle<i::Object> i_a =
        v8::Utils::OpenDirectHandle(*CompileRun(isolate, "a"));
    i::DirectHandle<i::Object> i_o =
        v8::Utils::OpenDirectHandle(*CompileRun(isolate, "o"));
    CHECK(IsJSArray(*i_a));
    CHECK(IsJSObject(*i_a));
    CHECK(!i::Cast<i::JSArray>(i_a)->HasFastElements());
    CHECK(!i::Cast<i::JSObject>(i_o)->HasFastProperties());
    ExpectInt32(isolate, "a[2111]", 5);
    ExpectInt32(isolate, "o.c", 3);
  }
  isolate->Dispose();
  delete[] blob.data;
  FreeCurrentEmbeddedBlob();
}

TEST_F(UninitializedSerializeTest, ClassFields) {
  FlagScope<bool> rehash_snapshot(&i::v8_flags.rehash_snapshot, true);
  FlagScope<uint64_t> hash_seed(&i::v8_flags.hash_seed, 42);
  FlagScope<bool> allow_natives_syntax(&i::v8_flags.allow_natives_syntax, true);
  DisableEmbeddedBlobRefcounting();
  v8::StartupData blob;
  {
    SnapshotCreatorParams testing_params;
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    {
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      CompileRun(isolate,
                 "class ClassWithFieldInitializer {"
                 "  #field = 1;"
                 "  constructor(val) {"
                 "    this.#field = val;"
                 "  }"
                 "  get field() {"
                 "    return this.#field;"
                 "  }"
                 "}"
                 "class ClassWithDefaultConstructor {"
                 "  #field = 42;"
                 "  get field() {"
                 "    return this.#field;"
                 "  }"
                 "}"
                 "class ClassWithFieldDeclaration {"
                 "  #field;"
                 "  constructor(val) {"
                 "    this.#field = val;"
                 "  }"
                 "  get field() {"
                 "    return this.#field;"
                 "  }"
                 "}"
                 "class ClassWithPublicField {"
                 "  field = 1;"
                 "  constructor(val) {"
                 "    this.field = val;"
                 "  }"
                 "}"
                 "class ClassWithFunctionField {"
                 "  field = 123;"
                 "  func = () => { return this.field; }"
                 "}"
                 "class ClassWithThisInInitializer {"
                 "  #field = 123;"
                 "  field = this.#field;"
                 "}");
      creator.SetDefaultContext(context);
    }
    blob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
  }

  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = array_buffer_allocator();
  create_params.snapshot_blob = &blob;
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  {
    v8::Isolate::Scope isolate_scope(isolate);
    v8::HandleScope handle_scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(isolate);
    CHECK(!context.IsEmpty());
    v8::Context::Scope context_scope(context);
    ExpectInt32(isolate, "(new ClassWithFieldInitializer(123)).field", 123);
    ExpectInt32(isolate, "(new ClassWithDefaultConstructor()).field", 42);
    ExpectInt32(isolate, "(new ClassWithFieldDeclaration(123)).field", 123);
    ExpectInt32(isolate, "(new ClassWithPublicField(123)).field", 123);
    ExpectInt32(isolate, "(new ClassWithFunctionField()).func()", 123);
    ExpectInt32(isolate, "(new ClassWithThisInInitializer()).field", 123);
  }
  isolate->Dispose();
  delete[] blob.data;
  FreeCurrentEmbeddedBlob();
}

TEST_F(UninitializedSerializeTest, ClassFieldsReferencePrivateInInitializer) {
  FlagScope<bool> rehash_snapshot(&i::v8_flags.rehash_snapshot, true);
  FlagScope<uint64_t> hash_seed(&i::v8_flags.hash_seed, 42);
  FlagScope<bool> allow_natives_syntax(&i::v8_flags.allow_natives_syntax, true);
  DisableEmbeddedBlobRefcounting();
  v8::StartupData blob;
  {
    SnapshotCreatorParams testing_params;
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    {
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      CompileRun(isolate,
                 "class A {"
                 "  #a = 42;"
                 "  a = this.#a;"
                 "}"
                 "let str;"
                 "class ClassWithEval {"
                 "  field = eval(str);"
                 "}"
                 "class ClassWithPrivateAndEval {"
                 "  #field = 42;"
                 "  field = eval(str);"
                 "}");
      creator.SetDefaultContext(context);
    }
    blob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
  }

  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = array_buffer_allocator();
  create_params.snapshot_blob = &blob;
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  {
    v8::Isolate::Scope isolate_scope(isolate);
    v8::HandleScope handle_scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(isolate);
    CHECK(!context.IsEmpty());
    v8::Context::Scope context_scope(context);
    ExpectInt32(isolate, "(new A()).a", 42);
    v8::TryCatch try_catch(isolate);
    CompileRun(isolate,
               "str = 'this.#nonexistent'; (new ClassWithEval()).field");
    CHECK(try_catch.HasCaught());
    try_catch.Reset();
    ExpectInt32(isolate,
                "str = 'this.#field'; (new ClassWithPrivateAndEval()).field",
                42);
  }
  isolate->Dispose();
  delete[] blob.data;
  FreeCurrentEmbeddedBlob();
}

TEST_F(UninitializedSerializeTest, ClassFieldsReferenceClassVariable) {
  FlagScope<bool> rehash_snapshot(&i::v8_flags.rehash_snapshot, true);
  FlagScope<uint64_t> hash_seed(&i::v8_flags.hash_seed, 42);
  FlagScope<bool> allow_natives_syntax(&i::v8_flags.allow_natives_syntax, true);
  DisableEmbeddedBlobRefcounting();
  v8::StartupData blob;
  {
    SnapshotCreatorParams testing_params;
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    {
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      CompileRun(isolate,
                 "class PrivateFieldClass {"
                 "  #consturctor = PrivateFieldClass;"
                 "  func() {"
                 "    return this.#consturctor;"
                 "  }"
                 "}"
                 "class PublicFieldClass {"
                 "  ctor = PublicFieldClass;"
                 "  func() {"
                 "    return this.ctor;"
                 "  }"
                 "}");
      creator.SetDefaultContext(context);
    }
    blob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
  }

  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = array_buffer_allocator();
  create_params.snapshot_blob = &blob;
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  {
    v8::Isolate::Scope isolate_scope(isolate);
    v8::HandleScope handle_scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(isolate);
    CHECK(!context.IsEmpty());
    v8::Context::Scope context_scope(context);
    ExpectTrue(isolate, "new PrivateFieldClass().func() === PrivateFieldClass");
    ExpectTrue(isolate, "new PublicFieldClass().func() === PublicFieldClass");
  }
  isolate->Dispose();
  delete[] blob.data;
  FreeCurrentEmbeddedBlob();
}

TEST_F(UninitializedSerializeTest, ClassFieldsNested) {
  FlagScope<bool> rehash_snapshot(&i::v8_flags.rehash_snapshot, true);
  FlagScope<uint64_t> hash_seed(&i::v8_flags.hash_seed, 42);
  FlagScope<bool> allow_natives_syntax(&i::v8_flags.allow_natives_syntax, true);
  DisableEmbeddedBlobRefcounting();
  v8::StartupData blob;
  {
    SnapshotCreatorParams testing_params;
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    {
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      CompileRun(isolate,
                 "class Outer {"
                 "  #odata = 42;"
                 "  #inner;"
                 "  static getInner() {"
                 "    class Inner {"
                 "      #idata = 42;"
                 "      #outer;"
                 "      constructor(outer) {"
                 "        this.#outer = outer;"
                 "        outer.#inner = this;"
                 "      }"
                 "      check() {"
                 "        return this.#idata === this.#outer.#odata &&"
                 "               this === this.#outer.#inner;"
                 "      }"
                 "    }"
                 "    return Inner;"
                 "  }"
                 "  check() {"
                 "    return this.#inner.check();"
                 "  }"
                 "}"
                 "const Inner = Outer.getInner();");
      creator.SetDefaultContext(context);
    }
    blob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
  }

  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = array_buffer_allocator();
  create_params.snapshot_blob = &blob;
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  {
    v8::Isolate::Scope isolate_scope(isolate);
    v8::HandleScope handle_scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(isolate);
    CHECK(!context.IsEmpty());
    v8::Context::Scope context_scope(context);
    ExpectTrue(isolate, "(new Inner(new Outer)).check()");
  }
  isolate->Dispose();
  delete[] blob.data;
  FreeCurrentEmbeddedBlob();
}

TEST_F(UninitializedSerializeTest, ClassPrivateMethods) {
  FlagScope<bool> rehash_snapshot(&i::v8_flags.rehash_snapshot, true);
  FlagScope<uint64_t> hash_seed(&i::v8_flags.hash_seed, 42);
  FlagScope<bool> allow_natives_syntax(&i::v8_flags.allow_natives_syntax, true);
  DisableEmbeddedBlobRefcounting();
  v8::StartupData blob;
  {
    SnapshotCreatorParams testing_params;
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    {
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      CompileRun(isolate,
                 "class JustPrivateMethods {"
                 "  #method() { return this.val; }"
                 "  get #accessor() { return this.val; };"
                 "  set #accessor(val) { this.val = val; }"
                 "  method() { return this.#method(); } "
                 "  getter() { return this.#accessor; } "
                 "  setter(val) { this.#accessor = val } "
                 "}"
                 "class PrivateMethodsAndFields {"
                 "  #val = 1;"
                 "  #method() { return this.#val; }"
                 "  get #accessor() { return this.#val; };"
                 "  set #accessor(val) { this.#val = val; }"
                 "  method() { return this.#method(); } "
                 "  getter() { return this.#accessor; } "
                 "  setter(val) { this.#accessor = val } "
                 "}"
                 "class Nested {"
                 "  #val = 42;"
                 "  static #method(obj) { return obj.#val; }"
                 "  getInner() {"
                 "    class Inner {"
                 "      runEval(obj, str) {"
                 "        return eval(str);"
                 "      }"
                 "    }"
                 "    return Inner;"
                 "  }"
                 "}");
      creator.SetDefaultContext(context);
    }
    blob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
  }

  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = array_buffer_allocator();
  create_params.snapshot_blob = &blob;
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  {
    v8::Isolate::Scope isolate_scope(isolate);
    v8::HandleScope handle_scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(isolate);
    CHECK(!context.IsEmpty());
    v8::Context::Scope context_scope(context);
    CompileRun(isolate, "const a = new JustPrivateMethods(); a.setter(42);");
    ExpectInt32(isolate, "a.method()", 42);
    ExpectInt32(isolate, "a.getter()", 42);
    CompileRun(isolate,
               "const b = new PrivateMethodsAndFields(); b.setter(42);");
    ExpectInt32(isolate, "b.method()", 42);
    ExpectInt32(isolate, "b.getter()", 42);
    CompileRun(isolate, "const c = new (new Nested().getInner());");
    ExpectInt32(isolate, "c.runEval(new Nested(), 'Nested.#method(obj)')", 42);
  }
  isolate->Dispose();
  delete[] blob.data;
  FreeCurrentEmbeddedBlob();
}

TEST_F(UninitializedSerializeTest, ClassFieldsWithInheritance) {
  FlagScope<bool> rehash_snapshot(&i::v8_flags.rehash_snapshot, true);
  FlagScope<uint64_t> hash_seed(&i::v8_flags.hash_seed, 42);
  FlagScope<bool> allow_natives_syntax(&i::v8_flags.allow_natives_syntax, true);
  DisableEmbeddedBlobRefcounting();
  v8::StartupData blob;
  {
    SnapshotCreatorParams testing_params;
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    {
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      CompileRun(isolate,
                 "class Base {"
                 "    #a = 'test';"
                 "    getA() { return this.#a; }"
                 "}"
                 "class Derived extends Base {"
                 "  #b = 1;"
                 "  constructor() {"
                 "      super();"
                 "      this.#b = this.getA();"
                 "  }"
                 "  check() {"
                 "    return this.#b === this.getA();"
                 "  }"
                 "}"
                 "class DerivedDefaultConstructor extends Base {"
                 "  #b = 1;"
                 "  check() {"
                 "    return this.#b === 1;"
                 "  }"
                 "}"
                 "class NestedSuper extends Base {"
                 "  #b = 1;"
                 "  constructor() {"
                 "    const t = () => {"
                 "      super();"
                 "    };"
                 "    t();"
                 "  }"
                 "  check() {"
                 "    return this.#b === 1;"
                 "  }"
                 "}"
                 "class EvaledSuper extends Base {"
                 "  #b = 1;"
                 "  constructor() {"
                 "    eval('super()');"
                 "  }"
                 "  check() {"
                 "    return this.#b === 1;"
                 "  }"
                 "}"
                 "class NestedEvaledSuper extends Base {"
                 "  #b = 1;"
                 "  constructor() {"
                 "    const t = () => {"
                 "      eval('super()');"
                 "    };"
                 "    t();"
                 "  }"
                 "  check() {"
                 "    return this.#b === 1;"
                 "  }"
                 "}");
      creator.SetDefaultContext(context);
    }
    blob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
  }

  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = array_buffer_allocator();
  create_params.snapshot_blob = &blob;
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  {
    v8::Isolate::Scope isolate_scope(isolate);
    v8::HandleScope handle_scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(isolate);
    CHECK(!context.IsEmpty());
    v8::Context::Scope context_scope(context);
    ExpectBoolean(isolate, "(new Derived()).check()", true);
    ExpectBoolean(isolate, "(new DerivedDefaultConstructor()).check()", true);
    ExpectBoolean(isolate, "(new NestedSuper()).check()", true);
    ExpectBoolean(isolate, "(new EvaledSuper()).check()", true);
    ExpectBoolean(isolate, "(new NestedEvaledSuper()).check()", true);
  }
  isolate->Dispose();
  delete[] blob.data;
  FreeCurrentEmbeddedBlob();
}

TEST_F(UninitializedSerializeTest, ClassFieldsRecalcPrivateNames) {
  FlagScope<bool> rehash_snapshot(&i::v8_flags.rehash_snapshot, true);
  FlagScope<uint64_t> hash_seed(&i::v8_flags.hash_seed, 42);
  FlagScope<bool> allow_natives_syntax(&i::v8_flags.allow_natives_syntax, true);
  DisableEmbeddedBlobRefcounting();
  v8::StartupData blob;
  {
    SnapshotCreatorParams testing_params;
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    {
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      CompileRun(
          isolate,
          "let heritageFn;"
          "class Outer {"
          "  #f = 'Outer.#f';"
          "  static Inner = class Inner extends (heritageFn = function () {"
          "               return class Nested {"
          "                 exfil(obj) { return obj.#f; }"
          "                 exfilEval(obj) { return eval('obj.#f'); }"
          "               };"
          "             }) {"
          "               #f = 'Inner.#f';"
          "             };"
          "};");
      creator.SetDefaultContext(context);
    }
    blob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
  }

  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = array_buffer_allocator();
  create_params.snapshot_blob = &blob;
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  {
    v8::Isolate::Scope isolate_scope(isolate);
    v8::HandleScope handle_scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(isolate);
    CHECK(!context.IsEmpty());
    v8::Context::Scope context_scope(context);
    CompileRun(isolate,
               "const o = new Outer;"
               "const c = new Outer.Inner;"
               "const D = heritageFn();"
               "const d = new D;"
               "let error1;"
               "let error2;");
    ExpectString(isolate, "d.exfil(o)", "Outer.#f");
    ExpectString(isolate, "d.exfilEval(o)", "Outer.#f");
    CompileRun(isolate, "try { d.exfil(c) } catch(e) { error1 = e; }");
    ExpectBoolean(isolate, "error1 instanceof TypeError", true);
    CompileRun(isolate, "try { d.exfilEval(c) } catch(e) { error2 = e; }");
    ExpectBoolean(isolate, "error2 instanceof TypeError", true);
  }
  isolate->Dispose();
  delete[] blob.data;
  FreeCurrentEmbeddedBlob();
}

TEST_F(UninitializedSerializeTest, ClassFieldsWithBindings) {
  FlagScope<bool> rehash_snapshot(&i::v8_flags.rehash_snapshot, true);
  FlagScope<uint64_t> hash_seed(&i::v8_flags.hash_seed, 42);
  FlagScope<bool> allow_natives_syntax(&i::v8_flags.allow_natives_syntax, true);
  DisableEmbeddedBlobRefcounting();
  v8::StartupData blob;
  {
    SnapshotCreatorParams testing_params;
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    {
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      CompileRun(isolate,
                 "function testVarBinding() {"
                 "  function FuncWithVar() {"
                 "    this.getPrivate = () => 'test';"
                 "  }"
                 "  class Derived extends FuncWithVar {"
                 "    ['computed'] = FuncWithVar;"
                 "    #private = FuncWithVar;"
                 "    public = FuncWithVar;"
                 "    constructor() {"
                 "        super();"
                 "        this.#private = this.getPrivate();"
                 "    }"
                 "    check() {"
                 "      return this.#private === this.getPrivate() &&"
                 "             this.computed === FuncWithVar &&"
                 "             this.public === FuncWithVar;"
                 "    }"
                 "  }"
                 ""
                 "  return((new Derived()).check());"
                 "}"
                 "class ClassWithLet {"
                 "    #private = 'test';"
                 "    getPrivate() { return this.#private; }"
                 "}"
                 "function testLetBinding() {"
                 "  class Derived extends ClassWithLet {"
                 "    ['computed'] = ClassWithLet;"
                 "    #private = ClassWithLet;"
                 "    public = ClassWithLet;"
                 "    constructor() {"
                 "        super();"
                 "        this.#private = this.getPrivate();"
                 "    }"
                 "    check() {"
                 "      return this.#private === this.getPrivate() &&"
                 "             this.computed === ClassWithLet &&"
                 "             this.public === ClassWithLet;"
                 "    }"
                 "  }"
                 ""
                 "  return((new Derived()).check());"
                 "}"
                 "const ClassWithConst = class {"
                 "    #private = 'test';"
                 "    getPrivate() { return this.#private; }"
                 "};"
                 "function testConstBinding() {"
                 "  class Derived extends ClassWithConst {"
                 "    ['computed'] = ClassWithConst;"
                 "    #private = ClassWithConst;"
                 "    public = ClassWithConst;"
                 "    constructor() {"
                 "        super();"
                 "        this.#private = this.getPrivate();"
                 "    }"
                 "    check() {"
                 "      return this.#private === this.getPrivate() &&"
                 "             this.computed === ClassWithConst &&"
                 "             this.public === ClassWithConst;"
                 "    }"
                 "  }"
                 ""
                 "  return((new Derived()).check());"
                 "}");
      creator.SetDefaultContext(context);
    }
    blob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
  }

  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = array_buffer_allocator();
  create_params.snapshot_blob = &blob;
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  {
    v8::Isolate::Scope isolate_scope(isolate);
    v8::HandleScope handle_scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(isolate);
    CHECK(!context.IsEmpty());
    v8::Context::Scope context_scope(context);
    ExpectBoolean(isolate, "testVarBinding()", true);
    ExpectBoolean(isolate, "testLetBinding()", true);
    ExpectBoolean(isolate, "testConstBinding()", true);
  }
  isolate->Dispose();
  delete[] blob.data;
  FreeCurrentEmbeddedBlob();
}

void CheckInfosAreWeak(Tagged<WeakFixedArray> sfis, Isolate* isolate) {
  const uint32_t sfis_len = sfis->length().value();
  CHECK_GT(sfis_len, 0);
  int no_of_weak = 0;
  for (uint32_t i = 0; i < sfis_len; ++i) {
    Tagged<MaybeObject> maybe_object = sfis->get(i);
    Tagged<HeapObject> heap_object;
    CHECK(!maybe_object.GetHeapObjectIfWeak(isolate, &heap_object) ||
          (maybe_object.GetHeapObjectIfStrong(&heap_object) &&
           IsUndefined(heap_object)) ||
          Is<SharedFunctionInfo>(heap_object) || Is<ScopeInfo>(heap_object));
    if (maybe_object.IsWeak()) {
      ++no_of_weak;
    }
  }
  CHECK_GT(no_of_weak, 0);
}

TEST_F(UninitializedSerializeTest, WeakArraySerializationInSnapshot) {
  const char* code = "var my_func = function() { }";

  DisableEmbeddedBlobRefcounting();
  FlagScope<bool> allow_natives_syntax(&i::v8_flags.allow_natives_syntax, true);
  v8::StartupData blob;
  {
    SnapshotCreatorParams testing_params;
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    {
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);

      CompileRun(isolate, code);
      creator.SetDefaultContext(
          context, v8::SerializeInternalFieldsCallback(
                       SerializeInternalFields, reinterpret_cast<void*>(2016)));
    }
    blob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
  }

  v8::Isolate::CreateParams create_params;
  create_params.snapshot_blob = &blob;
  create_params.array_buffer_allocator = array_buffer_allocator();
  v8::Isolate* isolate = TestSerializer::NewIsolate(create_params);
  {
    v8::Isolate::Scope i_scope(isolate);
    v8::HandleScope h_scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(
        isolate, nullptr, v8::MaybeLocal<v8::ObjectTemplate>(),
        v8::MaybeLocal<v8::Value>(),
        v8::DeserializeInternalFieldsCallback(DeserializeInternalFields,
                                              reinterpret_cast<void*>(2017)));
    v8::Context::Scope c_scope(context);

    v8::Local<v8::Value> x = CompileRun(isolate, "my_func");
    CHECK(x->IsFunction());
    DirectHandle<JSFunction> function =
        Cast<JSFunction>(v8::Utils::OpenDirectHandle(*x));

    // Verify that the pointers in infos are weak.
    Tagged<WeakFixedArray> sfis =
        Cast<Script>(function->shared()->script())->infos();
    CheckInfosAreWeak(sfis, reinterpret_cast<i::Isolate*>(isolate));
  }
  for (auto data : deserialized_data) delete data;
  deserialized_data.clear();
  isolate->Dispose();
  delete[] blob.data;
  FreeCurrentEmbeddedBlob();
}

TEST_F(SerializeTest, WeakArraySerializationInCodeCache) {
  Isolate* isolate = i_isolate();
  isolate->compilation_cache()->DisableScriptAndEval();

  v8::HandleScope scope(v8_isolate());

  const char* source = "function foo() { }";

  Handle<String> src =
      isolate->factory()->NewStringFromUtf8(source).ToHandleChecked();
  AlignedCachedData* cache = nullptr;

  ScriptDetails script_details(src);
  CompileScriptAndProduceCache(isolate, src, script_details, &cache,
                               v8::ScriptCompiler::kNoCompileOptions);

  DisallowCompilation no_compile_expected(isolate);
  DirectHandle<SharedFunctionInfo> copy =
      CompileScript(isolate, src, script_details, cache,
                    v8::ScriptCompiler::kConsumeCodeCache);

  // Verify that the pointers in infos are weak.
  Tagged<WeakFixedArray> sfis = Cast<Script>(copy->script())->infos();
  CheckInfosAreWeak(sfis, isolate);

  delete cache;
}

v8::MaybeLocal<v8::Promise> TestHostDefinedOptionFromCachedScript(
    Local<v8::Context> context, Local<v8::Data> host_defined_options,
    Local<v8::Value> resource_name, Local<v8::String> specifier,
    Local<v8::FixedArray> import_attributes) {
  v8::Isolate* isolate = v8::Isolate::GetCurrent();
  CHECK(host_defined_options->IsFixedArray());
  auto arr = host_defined_options.As<v8::FixedArray>();
  CHECK_EQ(arr->Length(), 1);
  v8::Local<v8::Symbol> expected =
      v8::Symbol::For(isolate, v8_str(isolate, "hdo"));
  CHECK_EQ(arr->Get(0), expected);
  CHECK(resource_name->Equals(context, v8_str(isolate, "test_hdo")).FromJust());
  CHECK(specifier->Equals(context, v8_str(isolate, "foo")).FromJust());

  Local<v8::Promise::Resolver> resolver =
      v8::Promise::Resolver::New(context).ToLocalChecked();
  resolver->Resolve(context, v8_str(isolate, "hello")).ToChecked();
  return resolver->GetPromise();
}

TEST_F(SerializeTest, CachedFunctionHostDefinedOption) {
  v8::Isolate* isolate = v8_isolate();
  i::Isolate* i_isolate = this->i_isolate();
  i_isolate->compilation_cache()
      ->DisableScriptAndEval();  // Disable same-isolate code cache.
  isolate->SetHostImportModuleDynamicallyCallback(
      TestHostDefinedOptionFromCachedScript);

  v8::HandleScope scope(isolate);

  v8::Local<v8::String> source = v8_str(isolate, "return import(x)");
  v8::Local<v8::String> arg_str = v8_str(isolate, "x");

  v8::Local<v8::PrimitiveArray> hdo = v8::PrimitiveArray::New(isolate, 1);
  hdo->Set(isolate, 0, v8::Symbol::For(isolate, v8_str(isolate, "hdo")));
  v8::ScriptOrigin origin(v8_str(isolate, "test_hdo"),  // resource_name
                          0,                            // resource_line_offset
                          0,      // resource_column_offset
                          false,  // resource_is_shared_cross_origin
                          -1,     // script_id
                          {},     // source_map_url
                          false,  // resource_is_opaque
                          false,  // is_wasm
                          false,  // is_module
                          hdo     // host_defined_options
  );
  ScriptCompiler::CachedData* cache;
  {
    v8::ScriptCompiler::Source script_source(source, origin);
    v8::Local<v8::Function> fun =
        v8::ScriptCompiler::CompileFunction(
            context(), &script_source, 1, &arg_str, 0, nullptr,
            v8::ScriptCompiler::kNoCompileOptions)
            .ToLocalChecked();
    cache = v8::ScriptCompiler::CreateCodeCacheForFunction(fun);
  }

  {
    DisallowCompilation no_compile_expected(i_isolate);
    v8::ScriptCompiler::Source script_source(source, origin, cache);
    v8::Local<v8::Function> fun =
        v8::ScriptCompiler::CompileFunction(
            context(), &script_source, 1, &arg_str, 0, nullptr,
            v8::ScriptCompiler::kConsumeCodeCache)
            .ToLocalChecked();
    v8::Local<v8::Value> arg = v8_str(isolate, "foo");
    v8::Local<v8::Value> result =
        fun->Call(context(), v8::Undefined(isolate), 1, &arg).ToLocalChecked();
    CHECK(result->IsPromise());
    v8::Local<v8::Promise> promise = result.As<v8::Promise>();
    isolate->PerformMicrotaskCheckpoint();
    v8::Local<v8::Value> resolved = promise->Result();
    CHECK(resolved->IsString());
    CHECK(resolved.As<v8::String>()
              ->Equals(context(), v8_str(isolate, "hello"))
              .FromJust());
  }
  isolate->SetHostImportModuleDynamicallyCallback(nullptr);
}

TEST_F(SerializeTest, CachedUnboundScriptHostDefinedOption) {
  v8::Isolate* isolate = v8_isolate();
  i::Isolate* i_isolate = this->i_isolate();
  i_isolate->compilation_cache()
      ->DisableScriptAndEval();  // Disable same-isolate code cache.
  isolate->SetHostImportModuleDynamicallyCallback(
      TestHostDefinedOptionFromCachedScript);

  v8::HandleScope scope(isolate);

  v8::Local<v8::String> source =
      v8_str(isolate, "globalThis.foo =import('foo')");

  v8::Local<v8::PrimitiveArray> hdo = v8::PrimitiveArray::New(isolate, 1);
  hdo->Set(isolate, 0, v8::Symbol::For(isolate, v8_str(isolate, "hdo")));
  v8::ScriptOrigin origin(v8_str(isolate, "test_hdo"),  // resource_name
                          0,                            // resource_line_offset
                          0,      // resource_column_offset
                          false,  // resource_is_shared_cross_origin
                          -1,     // script_id
                          {},     // source_map_url
                          false,  // resource_is_opaque
                          false,  // is_wasm
                          false,  // is_module
                          hdo     // host_defined_options
  );
  ScriptCompiler::CachedData* cache;
  {
    v8::ScriptCompiler::Source script_source(source, origin);
    v8::Local<v8::UnboundScript> script =
        v8::ScriptCompiler::CompileUnboundScript(
            isolate, &script_source, v8::ScriptCompiler::kNoCompileOptions)
            .ToLocalChecked();
    cache = v8::ScriptCompiler::CreateCodeCache(script);
  }

  {
    DisallowCompilation no_compile_expected(i_isolate);
    v8::ScriptCompiler::Source script_source(source, origin, cache);
    v8::Local<v8::UnboundScript> script =
        v8::ScriptCompiler::CompileUnboundScript(
            isolate, &script_source, v8::ScriptCompiler::kConsumeCodeCache)
            .ToLocalChecked();
    v8::Local<v8::Script> bound = script->BindToCurrentContext();
    USE(bound->Run(context(), hdo).ToLocalChecked());
    v8::Local<v8::Value> result = context()
                                      ->Global()
                                      ->Get(context(), v8_str(isolate, "foo"))
                                      .ToLocalChecked();
    CHECK(result->IsPromise());
    v8::Local<v8::Promise> promise = result.As<v8::Promise>();
    isolate->PerformMicrotaskCheckpoint();
    v8::Local<v8::Value> resolved = promise->Result();
    CHECK(resolved->IsString());
    CHECK(resolved.As<v8::String>()
              ->Equals(context(), v8_str(isolate, "hello"))
              .FromJust());
  }
  isolate->SetHostImportModuleDynamicallyCallback(nullptr);
}

v8::MaybeLocal<v8::Module> UnexpectedModuleResolveCallback(
    v8::Local<v8::Context> context, v8::Local<v8::String> specifier,
    v8::Local<v8::FixedArray> import_attributes,
    v8::Local<v8::Module> referrer) {
  CHECK_WITH_MSG(false, "Unexpected call to resolve callback");
}

TEST_F(SerializeTest, CachedModuleScriptFunctionHostDefinedOption) {
  v8::Isolate* isolate = v8_isolate();
  i::Isolate* i_isolate = this->i_isolate();
  i_isolate->compilation_cache()
      ->DisableScriptAndEval();  // Disable same-isolate code cache.
  isolate->SetHostImportModuleDynamicallyCallback(
      TestHostDefinedOptionFromCachedScript);

  v8::HandleScope scope(isolate);

  v8::Local<v8::String> source =
      v8_str(isolate, "globalThis.foo = import('foo')");

  v8::Local<v8::PrimitiveArray> hdo = v8::PrimitiveArray::New(isolate, 1);
  hdo->Set(isolate, 0, v8::Symbol::For(isolate, v8_str(isolate, "hdo")));
  v8::ScriptOrigin origin(v8_str(isolate, "test_hdo"),  // resource_name
                          0,                            // resource_line_offset
                          0,      // resource_column_offset
                          false,  // resource_is_shared_cross_origin
                          -1,     // script_id
                          {},     // source_map_url
                          false,  // resource_is_opaque
                          false,  // is_wasm
                          true,   // is_module
                          hdo     // host_defined_options
  );
  ScriptCompiler::CachedData* cache;
  {
    v8::ScriptCompiler::Source script_source(source, origin);
    v8::Local<v8::Module> mod =
        v8::ScriptCompiler::CompileModule(isolate, &script_source,
                                          v8::ScriptCompiler::kNoCompileOptions)
            .ToLocalChecked();
    cache = v8::ScriptCompiler::CreateCodeCache(mod->GetUnboundModuleScript());
  }

  {
    DisallowCompilation no_compile_expected(i_isolate);
    v8::ScriptCompiler::Source script_source(source, origin, cache);
    v8::Local<v8::Module> mod =
        v8::ScriptCompiler::CompileModule(isolate, &script_source,
                                          v8::ScriptCompiler::kConsumeCodeCache)
            .ToLocalChecked();
    mod->InstantiateModule(context(), UnexpectedModuleResolveCallback).Check();
    v8::Local<v8::Value> evaluted = mod->Evaluate(context()).ToLocalChecked();
    CHECK(evaluted->IsPromise());
    CHECK_EQ(evaluted.As<v8::Promise>()->State(),
             v8::Promise::PromiseState::kFulfilled);
    v8::Local<v8::Value> result = context()
                                      ->Global()
                                      ->Get(context(), v8_str(isolate, "foo"))
                                      .ToLocalChecked();
    v8::Local<v8::Promise> promise = result.As<v8::Promise>();
    isolate->PerformMicrotaskCheckpoint();
    v8::Local<v8::Value> resolved = promise->Result();
    CHECK(resolved->IsString());
    CHECK(resolved.As<v8::String>()
              ->Equals(context(), v8_str(isolate, "hello"))
              .FromJust());
  }
  isolate->SetHostImportModuleDynamicallyCallback(nullptr);
}

TEST_F(SerializeTest, CachedCompileFunction) {
  Isolate* isolate = i_isolate();
  isolate->compilation_cache()
      ->DisableScriptAndEval();  // Disable same-isolate code cache.

  v8::HandleScope scope(v8_isolate());

  v8::Local<v8::String> source = v8_str(v8_isolate(), "return x*x;");
  v8::Local<v8::String> arg_str = v8_str(v8_isolate(), "x");
  ScriptCompiler::CachedData* cache;
  {
    v8::ScriptCompiler::Source script_source(source);
    v8::Local<v8::Function> fun =
        v8::ScriptCompiler::CompileFunction(context(), &script_source, 1,
                                            &arg_str, 0, nullptr,
                                            v8::ScriptCompiler::kEagerCompile)
            .ToLocalChecked();
    cache = v8::ScriptCompiler::CreateCodeCacheForFunction(fun);
  }

  {
    DisallowCompilation no_compile_expected(isolate);
    v8::ScriptCompiler::Source script_source(source, cache);
    v8::Local<v8::Function> fun =
        v8::ScriptCompiler::CompileFunction(
            context(), &script_source, 1, &arg_str, 0, nullptr,
            v8::ScriptCompiler::kConsumeCodeCache)
            .ToLocalChecked();
    v8::Local<v8::Value> arg = v8_num(v8_isolate(), 3);
    v8::Local<v8::Value> result =
        fun->Call(context(), v8::Undefined(v8_isolate()), 1, &arg)
            .ToLocalChecked();
    CHECK_EQ(9, result->Int32Value(context()).FromJust());
  }
}

TEST_F(SerializeTest, InvalidCachedCompileFunction) {
  Isolate* isolate = i_isolate();
  isolate->compilation_cache()
      ->DisableScriptAndEval();  // Disable same-isolate code cache.

  v8::HandleScope scope(v8_isolate());

  v8::Local<v8::String> source = v8_str(v8_isolate(), "");
  ScriptCompiler::CachedData* script_cache;
  {
    v8::ScriptCompiler::Source script_source(source);
    v8::Local<v8::UnboundScript> script =
        v8::ScriptCompiler::CompileUnboundScript(
            reinterpret_cast<v8::Isolate*>(isolate), &script_source,
            v8::ScriptCompiler::kEagerCompile)
            .ToLocalChecked();
    script_cache = v8::ScriptCompiler::CreateCodeCache(script);
  }

  ScriptCompiler::CachedData* fun_cache;
  {
    v8::ScriptCompiler::Source script_source(source, script_cache);
    v8::Local<v8::Function> fun =
        v8::ScriptCompiler::CompileFunction(
            context(), &script_source, 0, nullptr, 0, nullptr,
            v8::ScriptCompiler::kConsumeCodeCache)
            .ToLocalChecked();
    // Check that the cached data can be re-created.
    fun_cache = v8::ScriptCompiler::CreateCodeCacheForFunction(fun);
    // Check that the cached data without wrapped arguments is rejected.
    CHECK(script_source.GetCachedData()->rejected);
  }

  {
    DisallowCompilation no_compile_expected(isolate);
    v8::ScriptCompiler::Source script_source(source, fun_cache);
    v8::Local<v8::Function> fun =
        v8::ScriptCompiler::CompileFunction(
            context(), &script_source, 0, nullptr, 0, nullptr,
            v8::ScriptCompiler::kConsumeCodeCache)
            .ToLocalChecked();
    v8::Local<v8::Value> result =
        fun->Call(context(), v8::Undefined(v8_isolate()), 0, nullptr)
            .ToLocalChecked();
    CHECK(result->IsUndefined());
    fun_cache = v8::ScriptCompiler::CreateCodeCacheForFunction(fun);
  }

  {
    v8::ScriptCompiler::Source script_source(source, fun_cache);
    v8::Local<v8::UnboundScript> script =
        v8::ScriptCompiler::CompileUnboundScript(
            reinterpret_cast<v8::Isolate*>(isolate), &script_source,
            v8::ScriptCompiler::kConsumeCodeCache)
            .ToLocalChecked();
    // Check that the cached data can be re-created.
    script_cache = v8::ScriptCompiler::CreateCodeCache(script);
    // Check that the cached data with wrapped arguments is rejected.
    CHECK(script_source.GetCachedData()->rejected);
    delete script_cache;
  }
}

TEST_F(SerializeTest, CompileFunctionContextExtensionsCache) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope scope(isolate);

  v8::Local<v8::String> source =
      v8_str(isolate, "\"use strict\"; return x + eval('x');");
  v8::Local<v8::Object> ext1 = v8::Object::New(isolate);
  ext1->Set(context(), v8_str(isolate, "x"), v8_num(isolate, 11)).Check();
  v8::Local<v8::Object> ext2 = v8::Object::New(isolate);
  ext2->Set(context(), v8_str(isolate, "x"), v8_num(isolate, 22)).Check();
  context()
      ->Global()
      ->Set(context(), v8_str(isolate, "x"), v8_num(isolate, 99))
      .Check();

  // 1. Compile with 0 context extensions (populates isolate cache) and produce
  // code cache.
  v8::Local<v8::Function> fun_0_ext;
  ScriptCompiler::CachedData* cache_0_ext;
  {
    v8::ScriptCompiler::Source script_source(source);
    fun_0_ext = v8::ScriptCompiler::CompileFunction(
                    context(), &script_source, 0, nullptr, 0, nullptr,
                    v8::ScriptCompiler::kEagerCompile)
                    .ToLocalChecked();
    v8::Local<v8::Value> res =
        fun_0_ext->Call(context(), v8::Undefined(isolate), 0, nullptr)
            .ToLocalChecked();
    CHECK_EQ(198, res->Int32Value(context()).FromJust());
    cache_0_ext = v8::ScriptCompiler::CreateCodeCacheForFunction(fun_0_ext);
  }

  // 2. Consuming 0-extension code cache with 1 extension must be rejected and
  // must not hit the 0-extension entry in the isolate compilation cache.
  v8::Local<v8::Function> fun_1_ext;
  {
    v8::ScriptCompiler::Source script_source(source, cache_0_ext);
    fun_1_ext = v8::ScriptCompiler::CompileFunction(
                    context(), &script_source, 0, nullptr, 1, &ext1,
                    v8::ScriptCompiler::kConsumeCodeCache)
                    .ToLocalChecked();
    v8::Local<v8::Value> res =
        fun_1_ext->Call(context(), v8::Undefined(isolate), 0, nullptr)
            .ToLocalChecked();
    CHECK_EQ(22, res->Int32Value(context()).FromJust());
    CHECK(script_source.GetCachedData()->rejected);
    CHECK_NE(Cast<JSFunction>(Utils::OpenDirectHandle(*fun_0_ext))->shared(),
             Cast<JSFunction>(Utils::OpenDirectHandle(*fun_1_ext))->shared());
  }

  // 3. Compiling again with 1 extension (different object) hits the 1-extension
  // entry in the isolate compilation cache and binds the new extension object.
  {
    v8::ScriptCompiler::Source script_source(source);
    v8::Local<v8::Function> fun_1_ext_cached =
        v8::ScriptCompiler::CompileFunction(
            context(), &script_source, 0, nullptr, 1, &ext2,
            v8::ScriptCompiler::kNoCompileOptions)
            .ToLocalChecked();
    CHECK_EQ(
        Cast<JSFunction>(Utils::OpenDirectHandle(*fun_1_ext))->shared(),
        Cast<JSFunction>(Utils::OpenDirectHandle(*fun_1_ext_cached))->shared());
    v8::Local<v8::Value> res =
        fun_1_ext_cached->Call(context(), v8::Undefined(isolate), 0, nullptr)
            .ToLocalChecked();
    CHECK_EQ(44, res->Int32Value(context()).FromJust());
  }
}

TEST_F(SerializeTest, CodeCacheSha256SourceHash) {
  v8::Isolate* isolate = v8_isolate();
  i::Isolate* i_isolate = this->i_isolate();
  i_isolate->compilation_cache()->DisableScriptAndEval();

  v8::HandleScope scope(isolate);

  // 1. Direct unit checks on SourceHash with SHA256 flag enabled.
  {
    FlagScope<bool> flag_scope(&v8_flags.code_cache_source_hash_sha256, true);

    // Use a 600-character string (> ConsString::kMinLength == 13) so
    // ConsString flattening and SlicedString handling are exercised.
    static constexpr int kPartLength = 300;
    static constexpr int kTotalLength = kPartLength * 2;
    std::string part1_ascii(kPartLength, 'a');
    std::string part2_ascii(kPartLength, 'b');
    for (int i = 0; i < kPartLength; ++i) {
      part1_ascii[i] = static_cast<char>('a' + (i % 26));
      part2_ascii[i] = static_cast<char>('A' + (i % 26));
    }
    std::string full_ascii = part1_ascii + part2_ascii;

    Handle<String> one_byte =
        i_isolate->factory()->NewStringFromAsciiChecked(full_ascii.c_str());
    CHECK(one_byte->IsOneByteRepresentation());

    std::vector<uint16_t> two_byte_data(kTotalLength);
    for (int i = 0; i < kTotalLength; ++i) {
      two_byte_data[i] = static_cast<uint16_t>(full_ascii[i]);
    }
    Handle<String> two_byte = i_isolate->factory()
                                  ->NewRawTwoByteString(kTotalLength)
                                  .ToHandleChecked();
    {
      DisallowGarbageCollection no_gc;
      CopyChars(Cast<SeqTwoByteString>(*two_byte)->GetChars(no_gc),
                two_byte_data.data(), kTotalLength);
    }
    CHECK(!two_byte->IsOneByteRepresentation());

    Handle<String> part1 =
        i_isolate->factory()->NewStringFromAsciiChecked(part1_ascii.c_str());
    Handle<String> part2 =
        i_isolate->factory()->NewStringFromAsciiChecked(part2_ascii.c_str());
    Handle<String> cons =
        i_isolate->factory()->NewConsString(part1, part2).ToHandleChecked();
    CHECK(IsConsString(*cons));
    CHECK(!cons->IsFlat());

    // ConsString with mixed one-byte and two-byte leaves flattens to two-byte.
    Handle<String> two_byte_part2 = i_isolate->factory()
                                        ->NewRawTwoByteString(kPartLength)
                                        .ToHandleChecked();
    {
      DisallowGarbageCollection no_gc;
      CopyChars(Cast<SeqTwoByteString>(*two_byte_part2)->GetChars(no_gc),
                two_byte_data.data() + kPartLength, kPartLength);
    }
    Handle<String> cons_mixed = i_isolate->factory()
                                    ->NewConsString(part1, two_byte_part2)
                                    .ToHandleChecked();
    CHECK(IsConsString(*cons_mixed));
    CHECK(!cons_mixed->IsFlat());

    // SlicedString representation of the same content.
    std::string padded_ascii = "0123456789" + full_ascii + "9876543210";
    Handle<String> padded =
        i_isolate->factory()->NewStringFromAsciiChecked(padded_ascii.c_str());
    Handle<String> sliced =
        i_isolate->factory()->NewProperSubString(padded, 10, 10 + kTotalLength);
    CHECK(IsSlicedString(*sliced));

    Handle<FixedArray> empty_wrapped_arguments;
    ScriptOriginOptions default_origin_options;

    SerializedCodeData::SourceHash hash_one_byte(
        one_byte, empty_wrapped_arguments, default_origin_options, i_isolate);
    SerializedCodeData::SourceHash hash_two_byte(
        two_byte, empty_wrapped_arguments, default_origin_options, i_isolate);
    SerializedCodeData::SourceHash hash_cons(cons, empty_wrapped_arguments,
                                             default_origin_options, i_isolate);
    SerializedCodeData::SourceHash hash_cons_mixed(
        cons_mixed, empty_wrapped_arguments, default_origin_options, i_isolate);
    SerializedCodeData::SourceHash hash_sliced(
        sliced, empty_wrapped_arguments, default_origin_options, i_isolate);

    CHECK_EQ(hash_one_byte.kSize, kSizeOfSha256Digest);
    CHECK_EQ(hash_one_byte, hash_cons);
    CHECK_EQ(hash_one_byte, hash_sliced);
    CHECK_NE(hash_one_byte, hash_two_byte);
    CHECK_EQ(hash_two_byte, hash_cons_mixed);

    // A one-byte string with the exact same raw byte sequence as a two-byte
    // string (twice the character length) must produce a different hash
    // because the character length is included in the hash.
    Handle<SeqOneByteString> one_byte_same_raw_bytes =
        i_isolate->factory()
            ->NewRawOneByteString(kTotalLength * sizeof(uint16_t))
            .ToHandleChecked();
    {
      DisallowGarbageCollection no_gc;
      CopyChars(one_byte_same_raw_bytes->GetChars(no_gc),
                reinterpret_cast<const uint8_t*>(two_byte_data.data()),
                kTotalLength * sizeof(uint16_t));
    }
    SerializedCodeData::SourceHash hash_same_raw_bytes(
        one_byte_same_raw_bytes, empty_wrapped_arguments,
        default_origin_options, i_isolate);
    CHECK_NE(hash_two_byte, hash_same_raw_bytes);

    // Different content of the same length produces a different hash.
    std::string diff_ascii = full_ascii;
    diff_ascii[550] ^= 1;
    Handle<String> diff_content =
        i_isolate->factory()->NewStringFromAsciiChecked(diff_ascii.c_str());
    SerializedCodeData::SourceHash hash_diff(diff_content,
                                             empty_wrapped_arguments,
                                             default_origin_options, i_isolate);
    CHECK_NE(hash_one_byte, hash_diff);

    // Module origin produces different hash.
    ScriptOriginOptions module_origin_options(false, false, false, true);
    SerializedCodeData::SourceHash hash_module(
        one_byte, empty_wrapped_arguments, module_origin_options, i_isolate);
    CHECK_NE(hash_one_byte, hash_module);

    // Wrapped arguments presence and contents produce different hashes.
    Handle<FixedArray> wrapped_zero = i_isolate->factory()->NewFixedArray(0);
    SerializedCodeData::SourceHash hash_wrapped_zero(
        one_byte, wrapped_zero, default_origin_options, i_isolate);
    SerializedCodeData::SourceHash hash_wrapped_zero_ext1(
        one_byte, wrapped_zero, default_origin_options, i_isolate, 1);
    CHECK_NE(hash_one_byte, hash_wrapped_zero);
    CHECK_NE(hash_wrapped_zero, hash_wrapped_zero_ext1);

    Handle<FixedArray> wrapped_x = i_isolate->factory()->NewFixedArray(1);
    wrapped_x->set(0, *i_isolate->factory()->NewStringFromAsciiChecked("x"));
    Handle<FixedArray> wrapped_y = i_isolate->factory()->NewFixedArray(1);
    wrapped_y->set(0, *i_isolate->factory()->NewStringFromAsciiChecked("y"));
    SerializedCodeData::SourceHash hash_wrapped_x(
        one_byte, wrapped_x, default_origin_options, i_isolate);
    SerializedCodeData::SourceHash hash_wrapped_y(
        one_byte, wrapped_y, default_origin_options, i_isolate);
    CHECK_NE(hash_wrapped_zero, hash_wrapped_x);
    CHECK_NE(hash_wrapped_x, hash_wrapped_y);

    // Argument boundaries are domain-separated (["ab", "c"] != ["a", "bc"]).
    Handle<FixedArray> wrapped_ab_c = i_isolate->factory()->NewFixedArray(2);
    wrapped_ab_c->set(0,
                      *i_isolate->factory()->NewStringFromAsciiChecked("ab"));
    wrapped_ab_c->set(1, *i_isolate->factory()->NewStringFromAsciiChecked("c"));
    Handle<FixedArray> wrapped_a_bc = i_isolate->factory()->NewFixedArray(2);
    wrapped_a_bc->set(0, *i_isolate->factory()->NewStringFromAsciiChecked("a"));
    wrapped_a_bc->set(1,
                      *i_isolate->factory()->NewStringFromAsciiChecked("bc"));
    SerializedCodeData::SourceHash hash_wrapped_ab_c(
        one_byte, wrapped_ab_c, default_origin_options, i_isolate);
    SerializedCodeData::SourceHash hash_wrapped_a_bc(
        one_byte, wrapped_a_bc, default_origin_options, i_isolate);
    CHECK_NE(hash_wrapped_ab_c, hash_wrapped_a_bc);

    // One-byte and two-byte strings of the same character length are
    // domain-separated across argument/source boundaries (crbug.com/582260175):
    // - Input 1: two-byte arg of length 2 (bytes: 61 62 02 00) + one-byte
    //   source of length 0 (length bytes: 00 00 00 00).
    // - Input 2: one-byte arg of length 2 (bytes: 61 62) + one-byte source of
    //   length 2 (length bytes: 02 00 00 00, content: 00 00).
    Handle<SeqTwoByteString> arg_two_byte =
        i_isolate->factory()->NewRawTwoByteString(2).ToHandleChecked();
    {
      DisallowGarbageCollection no_gc;
      const uint16_t chars[2] = {0x6261, 0x0002};
      CopyChars(arg_two_byte->GetChars(no_gc), chars, 2);
    }
    Handle<FixedArray> wrapped_two_byte =
        i_isolate->factory()->NewFixedArray(1);
    wrapped_two_byte->set(0, *arg_two_byte);
    Handle<String> empty_source = i_isolate->factory()->empty_string();

    Handle<FixedArray> wrapped_one_byte =
        i_isolate->factory()->NewFixedArray(1);
    wrapped_one_byte->set(
        0, *i_isolate->factory()->NewStringFromAsciiChecked("ab"));
    Handle<SeqOneByteString> zero_bytes_source =
        i_isolate->factory()->NewRawOneByteString(2).ToHandleChecked();
    {
      DisallowGarbageCollection no_gc;
      const uint8_t chars[2] = {0x00, 0x00};
      CopyChars(zero_bytes_source->GetChars(no_gc), chars, 2);
    }

    SerializedCodeData::SourceHash hash_two_byte_arg(
        empty_source, wrapped_two_byte, default_origin_options, i_isolate);
    SerializedCodeData::SourceHash hash_one_byte_arg(
        zero_bytes_source, wrapped_one_byte, default_origin_options, i_isolate);
    CHECK_NE(hash_two_byte_arg, hash_one_byte_arg);
  }

  // 2. End-to-end code cache serialization and rejection on same-length source
  // or parameter name change.
  {
    FlagScope<bool> flag_scope(&v8_flags.code_cache_source_hash_sha256, true);

    v8::Local<v8::String> source1 =
        v8_str(isolate, "function f() { return 1; }");
    v8::Local<v8::String> source2 =
        v8_str(isolate, "function f() { return 2; }");
    CHECK_EQ(source1->Length(), source2->Length());

    // 2a. Consuming with the exact same source succeeds.
    {
      v8::ScriptCompiler::Source script_source(source1);
      v8::Local<v8::UnboundScript> script =
          v8::ScriptCompiler::CompileUnboundScript(
              isolate, &script_source, v8::ScriptCompiler::kEagerCompile)
              .ToLocalChecked();
      ScriptCompiler::CachedData* cache =
          v8::ScriptCompiler::CreateCodeCache(script);
      CHECK_NOT_NULL(cache);
      CHECK(!cache->rejected);

      v8::ScriptCompiler::Source consume_source(source1, cache);
      v8::Local<v8::UnboundScript> script2 =
          v8::ScriptCompiler::CompileUnboundScript(
              isolate, &consume_source, v8::ScriptCompiler::kConsumeCodeCache)
              .ToLocalChecked();
      CHECK(!script2.IsEmpty());
      CHECK(!consume_source.GetCachedData()->rejected);
    }

    // 2b. Consuming with different source of the same length must be rejected
    // with SHA256.
    {
      v8::ScriptCompiler::Source script_source(source1);
      v8::Local<v8::UnboundScript> script =
          v8::ScriptCompiler::CompileUnboundScript(
              isolate, &script_source, v8::ScriptCompiler::kEagerCompile)
              .ToLocalChecked();
      ScriptCompiler::CachedData* cache =
          v8::ScriptCompiler::CreateCodeCache(script);
      CHECK_NOT_NULL(cache);
      CHECK(!cache->rejected);

      v8::ScriptCompiler::Source consume_source(source2, cache);
      v8::Local<v8::UnboundScript> script2 =
          v8::ScriptCompiler::CompileUnboundScript(
              isolate, &consume_source, v8::ScriptCompiler::kConsumeCodeCache)
              .ToLocalChecked();
      CHECK(!script2.IsEmpty());
      CHECK(consume_source.GetCachedData()->rejected);
    }

    // 2c. CompileFunction cache is rejected if wrapped argument names differ.
    {
      v8::Local<v8::String> body = v8_str(isolate, "return arguments[0];");
      v8::Local<v8::String> arg_x = v8_str(isolate, "x");
      v8::Local<v8::String> arg_y = v8_str(isolate, "y");
      v8::ScriptCompiler::Source script_source(body);
      v8::Local<v8::Function> fun =
          v8::ScriptCompiler::CompileFunction(context(), &script_source, 1,
                                              &arg_x, 0, nullptr,
                                              v8::ScriptCompiler::kEagerCompile)
              .ToLocalChecked();
      ScriptCompiler::CachedData* cache =
          v8::ScriptCompiler::CreateCodeCacheForFunction(fun);
      CHECK_NOT_NULL(cache);
      CHECK(!cache->rejected);

      v8::ScriptCompiler::Source consume_source(body, cache);
      v8::Local<v8::Function> fun2 =
          v8::ScriptCompiler::CompileFunction(
              context(), &consume_source, 1, &arg_y, 0, nullptr,
              v8::ScriptCompiler::kConsumeCodeCache)
              .ToLocalChecked();
      CHECK(!fun2.IsEmpty());
      CHECK(consume_source.GetCachedData()->rejected);
    }
  }

  // 3. Cached data produced with SHA-256 is rejected if flag is disabled.
  {
    v8::Local<v8::String> source =
        v8_str(isolate, "function f() { return 42; }");
    ScriptCompiler::CachedData* sha256_cache;
    {
      FlagScope<bool> flag_scope(&v8_flags.code_cache_source_hash_sha256, true);
      v8::ScriptCompiler::Source script_source(source);
      v8::Local<v8::UnboundScript> script =
          v8::ScriptCompiler::CompileUnboundScript(
              isolate, &script_source, v8::ScriptCompiler::kEagerCompile)
              .ToLocalChecked();
      sha256_cache = v8::ScriptCompiler::CreateCodeCache(script);
      CHECK_NOT_NULL(sha256_cache);
      CHECK(!sha256_cache->rejected);
    }

    {
      FlagScope<bool> flag_scope(&v8_flags.code_cache_source_hash_sha256,
                                 false);
      v8::ScriptCompiler::Source consume_source(source, sha256_cache);
      v8::Local<v8::UnboundScript> script2 =
          v8::ScriptCompiler::CompileUnboundScript(
              isolate, &consume_source, v8::ScriptCompiler::kConsumeCodeCache)
              .ToLocalChecked();
      CHECK(!script2.IsEmpty());
      CHECK(consume_source.GetCachedData()->rejected);
    }
  }
}

TEST_F(SerializeTest, CachedCompileFunctionRespectsEager) {
  Isolate* isolate = i_isolate();
  isolate->compilation_cache()
      ->DisableScriptAndEval();  // Disable same-isolate code cache.

  v8::HandleScope scope(v8_isolate());

  v8::Local<v8::String> source =
      v8_str(v8_isolate(), "return function() { return 42; }");
  v8::ScriptCompiler::Source script_source(source);

  for (bool eager_compile : {false, true}) {
    v8::ScriptCompiler::CompileOptions options =
        eager_compile ? v8::ScriptCompiler::kEagerCompile
                      : v8::ScriptCompiler::kNoCompileOptions;
    v8::Local<v8::Value> fun =
        v8::ScriptCompiler::CompileFunction(context(), &script_source, 0,
                                            nullptr, 0, nullptr, options)
            .ToLocalChecked()
            .As<v8::Function>()
            ->Call(context(), v8::Undefined(v8_isolate()), 0, nullptr)
            .ToLocalChecked();

    auto i_fun = i::Cast<i::JSFunction>(Utils::OpenHandle(*fun));

    // Function should be compiled iff kEagerCompile was used.
    CHECK_EQ(i_fun->shared()->is_compiled(), eager_compile);
  }
}

TEST_F(UninitializedSerializeTest, SnapshotCreatorAnonClassWithKeep) {
  SnapshotCreatorParams testing_params;
  v8::SnapshotCreator creator(testing_params.create_params);
  v8::Isolate* isolate = creator.GetIsolate();
  {
    v8::HandleScope handle_scope(isolate);
    {
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      CompileRun(isolate,
                 "function Foo() { return class {}; } \n"
                 "class Bar extends Foo() {}\n"
                 "Foo()\n");
      creator.SetDefaultContext(context);
    }
  }
  v8::StartupData blob =
      creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kKeep);

  delete[] blob.data;
}

TEST_F(UninitializedSerializeTest,
       SnapshotCreatorInterpretedFramesNativeStack) {
  // Death tests re-run the test in a new process; skip abort() there.
  i::v8_flags.hard_abort.Set(true);
  FlagScope<bool> interpreted_frames_native_stack(
      &i::v8_flags.interpreted_frames_native_stack, true);
  SnapshotCreatorParams testing_params;
  v8::SnapshotCreator creator(testing_params.create_params);
  v8::Isolate* isolate = creator.GetIsolate();
  // With a code event listener, each compiled function gets its own copy of
  // the interpreter entry trampoline.
  isolate->SetJitCodeEventHandler(v8::kJitCodeEventDefault,
                                  [](const v8::JitCodeEvent*) {});
  {
    v8::HandleScope handle_scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(isolate);
    v8::Context::Scope context_scope(context);
    CompileRun(isolate, "function f() { return 1; } f();");
    creator.SetDefaultContext(context);
  }
#if !defined(DEBUG) && defined(OFFICIAL_BUILD)
  constexpr const char* kExpectedDeathMessage = "";
#else
  constexpr const char* kExpectedDeathMessage =
      "copies of the interpreter entry trampoline";
#endif
  ASSERT_DEATH_IF_SUPPORTED(
      creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kKeep),
      kExpectedDeathMessage);
}

TEST_F(UninitializedSerializeTest,
       SnapshotCreatorDontDeferByteArrayForTypedArray) {
  v8::StartupData blob;
  {
    SnapshotCreatorParams testing_params;
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    {
      v8::HandleScope handle_scope(isolate);

      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      CompileRun(isolate,
                 "const z = new Uint8Array(1);\n"
                 "class A { \n"
                 "  static x() { \n"
                 "  } \n"
                 "} \n"
                 "class B extends A {} \n"
                 "B.foo = ''; \n"
                 "class C extends B {} \n"
                 "class D extends C {} \n"
                 "class E extends B {} \n"
                 "function F() {} \n"
                 "Object.setPrototypeOf(F, D); \n");
      creator.SetDefaultContext(context);
    }

    blob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
    CHECK(blob.raw_size > 0 && blob.data != nullptr);
  }
  {
    SnapshotCreatorParams testing_params(nullptr, &blob);
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    v8::HandleScope scope(isolate);
    USE(v8::Context::New(isolate));
  }
  delete[] blob.data;
}

class V8_NODISCARD DisableLazySourcePositionScope {
 public:
  DisableLazySourcePositionScope()
      : backup_value_(v8_flags.enable_lazy_source_positions) {
    v8_flags.enable_lazy_source_positions.Set(false);
  }
  ~DisableLazySourcePositionScope() {
    v8_flags.enable_lazy_source_positions.Set(backup_value_);
  }

 private:
  bool backup_value_;
};

TEST_F(UninitializedSerializeTest, NoStackFrameCacheSerialization) {
  // Checks that exceptions caught are not cached in the
  // stack frame cache during serialization. The individual frames
  // can point to JSFunction objects, which need to be stored in a
  // context snapshot, *not* isolate snapshot.
  DisableLazySourcePositionScope lazy_scope;

  SnapshotCreatorParams testing_params;
  v8::SnapshotCreator creator(testing_params.create_params);
  v8::Isolate* isolate = creator.GetIsolate();
  isolate->SetCaptureStackTraceForUncaughtExceptions(true);
  {
    v8::HandleScope handle_scope(isolate);
    {
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);
      v8::TryCatch try_catch(isolate);
      CompileRun(isolate, R"(
        function foo() { throw new Error('bar'); }
        function bar() {
          foo();
        }
        bar();
      )");

      creator.SetDefaultContext(context);
    }
  }
  v8::StartupData blob =
      creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kKeep);

  delete[] blob.data;
}

namespace {

class DebugBreakCounter : public v8::debug::DebugDelegate {
 public:
  void BreakProgramRequested(v8::Local<v8::Context>,
                             const std::vector<v8::debug::BreakpointId>&,
                             v8::debug::BreakReasons break_reasons) override {
    break_point_hit_count_++;
  }

  int break_point_hit_count() const { return break_point_hit_count_; }

 private:
  int break_point_hit_count_ = 0;
};

}  // namespace

TEST_F(UninitializedSerializeTest, BreakPointAccessorContextSnapshot) {
  // Tests that a breakpoint set in one deserialized context also gets hit in
  // another for lazy accessors.
  DisableEmbeddedBlobRefcounting();
  v8::StartupData blob;

  {
    SnapshotCreatorParams testing_params(original_external_references);
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    {
      // Add a context to the snapshot that adds an object with an accessor to
      // the global template.
      v8::HandleScope scope(isolate);

      auto accessor_tmpl =
          v8::FunctionTemplate::New(isolate, SerializedCallback);
      accessor_tmpl->SetClassName(v8_str(isolate, "get f"));
      auto object_tmpl = v8::ObjectTemplate::New(isolate);
      object_tmpl->SetAccessorProperty(v8_str(isolate, "f"), accessor_tmpl);

      auto global_tmpl = v8::ObjectTemplate::New(isolate);
      global_tmpl->Set(v8_str(isolate, "o"), object_tmpl);

      creator.SetDefaultContext(v8::Context::New(isolate));

      v8::Local<v8::Context> context =
          v8::Context::New(isolate, nullptr, global_tmpl);
      creator.AddContext(context);
    }
    blob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
  }

  v8::Isolate::CreateParams params;
  params.snapshot_blob = &blob;
  params.array_buffer_allocator = array_buffer_allocator();
  params.external_references = original_external_references;
  // Test-appropriate equivalent of v8::Isolate::New.
  v8::Isolate* isolate = TestSerializer::NewIsolate(params);
  {
    v8::Isolate::Scope isolate_scope(isolate);

    DebugBreakCounter delegate;
    v8::debug::SetDebugDelegate(isolate, &delegate);

    {
      // Create a new context from the snapshot, put a breakpoint on the
      // accessor and make sure we hit the breakpoint.
      v8::HandleScope scope(isolate);
      v8::Local<v8::Context> context =
          v8::Context::FromSnapshot(isolate, 0).ToLocalChecked();
      v8::Context::Scope context_scope(context);

      // 1. Set the breakpoint
      v8::Local<v8::Function> function =
          CompileRun(isolate, context,
                     "Object.getOwnPropertyDescriptor(o, 'f').get")
              .ToLocalChecked()
              .As<v8::Function>();
      debug::BreakpointId id;
      debug::SetFunctionBreakpoint(function, v8::Local<v8::String>(), &id);

      // 2. Run and check that we hit the breakpoint
      CompileRun(isolate, context, "o.f");
      CHECK_EQ(1, delegate.break_point_hit_count());
    }

    {
      // Create a second context from the snapshot and make sure we still hit
      // the breakpoint without setting it again.
      v8::HandleScope scope(isolate);
      v8::Local<v8::Context> context =
          v8::Context::FromSnapshot(isolate, 0).ToLocalChecked();
      v8::Context::Scope context_scope(context);

      CompileRun(isolate, context, "o.f");
      CHECK_EQ(2, delegate.break_point_hit_count());
    }

    v8::debug::SetDebugDelegate(isolate, nullptr);
  }

  isolate->Dispose();
  delete[] blob.data;
  FreeCurrentEmbeddedBlob();
}

// These two flags are preconditions for static roots to work. We don't check
// for V8_STATIC_ROOTS_BOOL since the test targets mksnapshot built without
// static roots, to be able to generate the static-roots.h file.
#if defined(V8_COMPRESS_POINTERS_IN_SHARED_CAGE) && defined(V8_SHARED_RO_HEAP)
TEST_F(UninitializedSerializeTest, StaticRootsPredictableSnapshot) {
  // TODO(jgruber): Snapshot determinism requires predictable heap layout
  // (v8_flags.predictable), but this flag is currently known not to work with
  // CSS due to false positives.
  CHECK(!v8_flags.conservative_stack_scanning);
  if (v8_flags.random_seed == 0) return;
  const int random_seed = v8_flags.random_seed;
  FlagScope<int> random_seed_scope(&v8_flags.random_seed, random_seed);

  // Predictable RO promotion order requires a predictable initial heap layout.
  FlagScope<bool> predictable_scope(&v8_flags.predictable, true);
  // Emulate v8_enable_fast_mksnapshot to speed up this test.
  FlagScope<bool> turbo_verify_allocation_scope(
      &v8_flags.turbo_verify_allocation, false);
#if defined(V8_TARGET_ARCH_X64) || defined(V8_TARGET_ARCH_IA32)
  FlagScope<bool> turbo_rewrite_far_jumps_scope(
      &v8_flags.turbo_rewrite_far_jumps, false);
#endif
#ifdef ENABLE_SLOW_DCHECKS
  FlagScope<bool> enable_slow_asserts_scope(&v8_flags.enable_slow_asserts,
                                            false);
#endif
  i::FlagList::EnforceFlagImplications();

  v8::Isolate* isolate1 = TestSerializer::NewIsolateInitialized();
  StartupBlobs blobs1 = Serialize(isolate1);
  isolate1->Dispose();

  // Reset the seed. The outer `random_seed_scope` restores the original value
  // when the test ends.
  FlagScope<int> reset_random_seed_scope(&v8_flags.random_seed, random_seed);

  v8::Isolate* isolate2 = TestSerializer::NewIsolateInitialized();
  StartupBlobs blobs2 = Serialize(isolate2);
  isolate2->Dispose();

  // We want to ensure that setup-heap-internal.cc creates a predictable heap.
  // For static roots it would be sufficient to check that the root pointers
  // relative to the cage base are identical. However, we can't test this, since
  // when we create two isolates in the same process, the offsets will actually
  // be different.
  CHECK_EQ(blobs1.read_only, blobs2.read_only);

  FreeCurrentEmbeddedBlob();
}
#endif  // defined(V8_COMPRESS_POINTERS_IN_SHARED_CAGE) &&
        // defined(V8_SHARED_RO_HEAP)

TEST_F(UninitializedSerializeTest, SnapshotCreatorScriptContextCellsMismatch) {
  v8::StartupData blob;
  {
    SnapshotCreatorParams testing_params;
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    {
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);

      CompileRun(isolate,
                 "let x = 1; x = 2;\n"
                 "function lazy() { x = 3; return x; }\n");

      creator.SetDefaultContext(context);
    }
    blob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
  }

  FlagScope<bool> script_context_cells(&v8_flags.script_context_cells, false);
  FlagScope<bool> function_context_cells(&v8_flags.function_context_cells,
                                         false);
  FlagScope<bool> allow_natives_syntax(&v8_flags.allow_natives_syntax, true);

  {
    SnapshotCreatorParams testing_params(nullptr, &blob);
    v8::Isolate* isolate = v8::Isolate::New(testing_params.create_params);
    {
      v8::Isolate::Scope isolate_scope(isolate);
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);

      ExpectInt32(isolate,
                  "%PrepareFunctionForOptimization(lazy);\n"
                  "lazy();\n"
                  "%OptimizeFunctionOnNextCall(lazy);\n"
                  "lazy();\n",
                  3);

      ExpectInt32(isolate,
                  "function f() { x = 4; return x; }\n"
                  "%PrepareFunctionForOptimization(f);\n"
                  "f(); f();\n"
                  "%OptimizeMaglevOnNextCall(f);\n"
                  "f();\n",
                  4);

      ExpectInt32(isolate,
                  "function get_x() { return x; }\n"
                  "%PrepareFunctionForOptimization(get_x);\n"
                  "get_x(); get_x();\n"
                  "%OptimizeMaglevOnNextCall(get_x);\n"
                  "get_x();\n",
                  4);

      ExpectInt32(isolate,
                  "function g() { x = 5; return x; }\n"
                  "%PrepareFunctionForOptimization(g);\n"
                  "g(); g();\n"
                  "%OptimizeFunctionOnNextCall(g);\n"
                  "g();\n",
                  5);
    }
    isolate->Dispose();
  }
  delete[] blob.data;
}

TEST_F(UninitializedSerializeTest, SerializeWeakRootArrayConstantsLeak) {
  DisableEmbeddedBlobRefcounting();
  v8::StartupData blob;
  {
    SnapshotCreatorParams testing_params;
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    {
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);

      i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);
      i::DirectHandle<i::WeakArrayList> list =
          i_isolate->factory()->NewWeakArrayList(2);
      list->Set(0, i::MakeWeak(i::Cast<i::HeapObject>(
                       i_isolate->root(i::RootIndex::kHeapNumberMap))));
      i::DirectHandle<i::JSObject> strong_obj =
          i_isolate->factory()->NewJSObjectWithNullProto();
      list->Set(1, *strong_obj);

      i::DirectHandle<i::Context> i_context =
          v8::Utils::OpenDirectHandle(*context);
      i_context->native_context()->set_retained_maps(*list);

      creator.SetDefaultContext(context);
    }
    blob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
  }

  {
    SnapshotCreatorParams testing_params(nullptr, &blob);
    v8::Isolate* isolate = v8::Isolate::New(testing_params.create_params);
    {
      v8::Isolate::Scope isolate_scope(isolate);
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);

      i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);
      i::DirectHandle<i::Context> i_context =
          v8::Utils::OpenDirectHandle(*context);
      i::Tagged<i::WeakArrayList> list = i::Cast<i::WeakArrayList>(
          i_context->native_context()->retained_maps());

      i::Tagged<i::MaybeObject> elem0 = list->Get(0);
      CHECK(elem0.IsWeak());
      CHECK_EQ(elem0.GetHeapObjectAssumeWeak(),
               i_isolate->root(i::RootIndex::kHeapNumberMap));

      i::Tagged<i::MaybeObject> elem1 = list->Get(1);
      CHECK(elem1.IsStrong());
    }
    isolate->Dispose();
  }
  delete[] blob.data;
  FreeCurrentEmbeddedBlob();
}

TEST_F(UninitializedSerializeTest, ReadOnlyPromotionPreservesWeakSlots) {
  DisableEmbeddedBlobRefcounting();
  v8::StartupData blob;
  {
    SnapshotCreatorParams testing_params;
    v8::SnapshotCreator creator(testing_params.create_params);
    v8::Isolate* isolate = creator.GetIsolate();
    {
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);

      i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);
      i::DirectHandle<i::Symbol> symbol = i_isolate->factory()->NewSymbol();
      CHECK(!HeapLayout::InReadOnlySpace(*symbol));

      // Store the promoted Symbol both weakly and strongly (to keep it alive
      // across the pre-promotion GC) and verify ReadOnlyPromotion preserves the
      // weak tag when updating slots.
      i::DirectHandle<i::WeakArrayList> list =
          i_isolate->factory()->NewWeakArrayList(2);
      list->Set(0, i::MakeWeak(*symbol));
      list->Set(1, *symbol);

      i::DirectHandle<i::Context> i_context =
          v8::Utils::OpenDirectHandle(*context);
      i_context->native_context()->set_retained_maps(*list);

      creator.SetDefaultContext(context);
    }
    blob =
        creator.CreateBlob(v8::SnapshotCreator::FunctionCodeHandling::kClear);
  }

  {
    SnapshotCreatorParams testing_params(nullptr, &blob);
    v8::Isolate* isolate = v8::Isolate::New(testing_params.create_params);
    {
      v8::Isolate::Scope isolate_scope(isolate);
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      v8::Context::Scope context_scope(context);

      i::DirectHandle<i::Context> i_context =
          v8::Utils::OpenDirectHandle(*context);
      i::Tagged<i::WeakArrayList> list = i::Cast<i::WeakArrayList>(
          i_context->native_context()->retained_maps());

      i::Tagged<i::MaybeObject> elem0 = list->Get(0);
      i::Tagged<i::MaybeObject> elem1 = list->Get(1);
      CHECK(elem0.IsWeak());
      CHECK(elem1.IsStrong());
      CHECK_EQ(elem0.GetHeapObjectAssumeWeak(),
               elem1.GetHeapObjectAssumeStrong());
      CHECK(HeapLayout::InReadOnlySpace(elem0.GetHeapObjectAssumeWeak()));
    }
    isolate->Dispose();
  }
  delete[] blob.data;
  FreeCurrentEmbeddedBlob();
}

TEST_F(SerializeTest, DeserializeProtectedPointerFromStartupObjectCache) {
  struct SnapshotBytecodes : public SerializerDeserializer {
    using SerializerDeserializer::FixedRawDataWithSize;
    using SerializerDeserializer::kInitializeSelfTrustedPointer;
    using SerializerDeserializer::kNop;
    using SerializerDeserializer::kProtectedPointerPrefix;
    using SerializerDeserializer::kRootArray;
    using SerializerDeserializer::kStartupObjectCache;
    using SerializerDeserializer::kSynchronize;
    using SerializerDeserializer::NewObject;
  };

  auto pad = [](SnapshotByteSink* sink) {
    for (int i = 0; i < 3; i++) sink->Put(SnapshotBytecodes::kNop, "padding");
    while (!IsAligned(sink->Position(), kPointerAlignment)) {
      sink->Put(SnapshotBytecodes::kNop, "padding");
    }
  };

  HandleScope scope(i_isolate());
  DirectHandle<Context> default_context =
      v8::Utils::OpenDirectHandle(*v8_context());
  v8::Local<v8::Value> fun_val = CompileRun(
      v8_isolate(),
      "(function() { function f() { return 1; } f(); return f; })()");
  DirectHandle<JSFunction> fun =
      Cast<JSFunction>(v8::Utils::OpenDirectHandle(*fun_val));
  DirectHandle<BytecodeArray> bytecode =
      i_isolate()->factory()->CopyBytecodeArray(direct_handle(
          fun->shared()->GetBytecodeArray(i_isolate()), i_isolate()));

  std::vector<Tagged<Object>>* cache = i_isolate()->startup_object_cache();
  CHECK(!cache->empty());
  Tagged<Object> undefined = ReadOnlyRoots(i_isolate()).undefined_value();
  CHECK(cache->back().SafeEquals(undefined));
  uint32_t context_idx = base::checked_cast<uint32_t>(cache->size() - 1);
  uint32_t bytecode_idx = context_idx + 1;
  (*cache)[context_idx] = *default_context;
  cache->push_back(*bytecode);
  cache->push_back(undefined);

  SnapshotByteSink untrusted;
  untrusted.Put(SnapshotBytecodes::kStartupObjectCache, "context");
  untrusted.PutUint30(context_idx, "context_idx");
  untrusted.Put(SnapshotBytecodes::kSynchronize, "end_deferred");
  untrusted.Put(SnapshotBytecodes::kSynchronize, "end_untrusted");
  pad(&untrusted);

  uint8_t zero_slot[kTaggedSize] = {};
  SnapshotByteSink trusted;
  trusted.PutUint30(0, "external_ref_count");
  trusted.Put(SnapshotBytecodes::NewObject::Encode(SnapshotSpace::kTrusted),
              "InterpreterData");
  trusted.Put(SnapshotBytecodes::kRootArray, "InterpreterDataMap");
  trusted.PutUint30(static_cast<uint32_t>(RootIndex::kInterpreterDataMap),
                    "map");
#ifdef V8_ENABLE_SANDBOX
  trusted.Put(SnapshotBytecodes::kInitializeSelfTrustedPointer, "self");
#endif
  trusted.Put(SnapshotBytecodes::kProtectedPointerPrefix, "protected");
  trusted.Put(SnapshotBytecodes::kStartupObjectCache, "bytecode");
  trusted.PutUint30(bytecode_idx, "bytecode_idx");
  trusted.Put(SnapshotBytecodes::FixedRawDataWithSize::Encode(1), "trampoline");
  trusted.PutRaw(zero_slot, sizeof(zero_slot), "trampoline");
  trusted.Put(SnapshotBytecodes::kSynchronize, "end_trusted");
  pad(&trusted);

  constexpr uint32_t kHeaderSize =
      SnapshotData::kTrustedPayloadLengthOffset + kUInt32Size;
  uint32_t trusted_len = base::checked_cast<uint32_t>(trusted.data()->size());
  uint32_t payload_len =
      trusted_len + base::checked_cast<uint32_t>(untrusted.data()->size());
  std::vector<uint8_t> bytes(kHeaderSize + payload_len);
  auto set_u32 = [&](uint32_t off, uint32_t val) {
    base::WriteLittleEndianValue<uint32_t>(
        reinterpret_cast<Address>(bytes.data() + off), val);
  };
  set_u32(SnapshotData::kMagicNumberOffset, SnapshotData::kMagicNumber);
  set_u32(SnapshotData::kPayloadLengthOffset, payload_len);
  set_u32(SnapshotData::kTrustedPayloadLengthOffset, trusted_len);
  std::copy(trusted.data()->begin(), trusted.data()->end(),
            bytes.begin() + kHeaderSize);
  std::copy(untrusted.data()->begin(), untrusted.data()->end(),
            bytes.begin() + kHeaderSize + trusted_len);

  SnapshotData snapshot(base::VectorOf(bytes));
  DirectHandle<JSGlobalProxy> global_proxy =
      i_isolate()->factory()->NewUninitializedJSGlobalProxy(
          JSGlobalProxy::SizeWithEmbedderFields(0));
  DirectHandle<Context> result =
      ContextDeserializer::DeserializeContext(
          i_isolate(), &snapshot, 0, false, global_proxy,
          DeserializeEmbedderFieldsCallback())
          .ToHandleChecked();
  CHECK_EQ(*result, *default_context);

  cache->resize(context_idx + 1);
  (*cache)[context_idx] = undefined;

  HeapObjectIterator it(i_isolate()->heap());
  DisallowGarbageCollection no_gc;
  bool found = false;
  for (Tagged<HeapObject> obj = it.Next(); !obj.is_null(); obj = it.Next()) {
    if (!IsInterpreterData(obj)) continue;
    Tagged<InterpreterData> data = TrustedCast<InterpreterData>(obj);
    if (data->bytecode_array() == *bytecode) {
      CHECK(!data->has_interpreter_trampoline());
      found = true;
      break;
    }
  }
  CHECK(found);
}

}  // namespace serialize_unittest

TEST(BuiltinsSorterTest, FindBestPredecessorOf) {
  BuiltinsSorter sorter;
  const Builtin callee = Builtins::FromInt(0);
  const Builtin low_prob_caller = Builtins::FromInt(1);
  const Builtin oversized_caller = Builtins::FromInt(2);
  const Builtin density_drop_caller = Builtins::FromInt(3);
  const Builtin zero_density_caller = Builtins::FromInt(4);
  const Builtin unknown_prob_caller = Builtins::FromInt(5);
  const Builtin valid_caller = Builtins::FromInt(6);

  auto add_cluster = [&](Builtin b, uint32_t density, uint32_t size) {
    Cluster* c = new Cluster(density, size, b, &sorter);
    sorter.clusters_.push_back(c);
    return c;
  };
  // Returns the predecessor found when `callers` are the only callers.
  auto find = [&](std::initializer_list<std::pair<Builtin, int32_t>> callers) {
    sorter.call_graph_.clear();
    for (const auto& [caller, prob] : callers) {
      sorter.call_graph_[caller][callee] = CallProbability(prob, prob);
    }
    return sorter.FindBestPredecessorOf(callee);
  };

  Cluster* callee_cls = add_cluster(callee, 10, 1000);
  add_cluster(low_prob_caller, 50, 1000);
  add_cluster(oversized_caller, 50, 1 * MB);
  add_cluster(density_drop_caller, 1000, 100);
  add_cluster(zero_density_caller, 0, 1000);
  add_cluster(unknown_prob_caller, 50, 1000);
  Cluster* valid_cls = add_cluster(valid_caller, 50, 1000);

  EXPECT_EQ(find({}), Builtin::kNoBuiltinId);
  EXPECT_EQ(find({{valid_caller, 50}}), valid_caller);
  EXPECT_EQ(find({{valid_caller, 50}, {low_prob_caller, 5}}), valid_caller);

  // Each check rejects the most likely predecessor.
  EXPECT_EQ(find({{low_prob_caller, 5}}), Builtin::kNoBuiltinId);
  EXPECT_EQ(find({{oversized_caller, 90}}), Builtin::kNoBuiltinId);
  EXPECT_EQ(find({{density_drop_caller, 90}}), Builtin::kNoBuiltinId);
  EXPECT_EQ(find({{zero_density_caller, 90}}), Builtin::kNoBuiltinId);

  // There is no fallback to a less likely predecessor.
  EXPECT_EQ(find({{valid_caller, 50}, {oversized_caller, 90}}),
            Builtin::kNoBuiltinId);

  // Edges with unknown probability and self-edges are not candidates.
  EXPECT_EQ(find({{unknown_prob_caller, -1}}), Builtin::kNoBuiltinId);
  EXPECT_EQ(find({{valid_caller, 50}, {unknown_prob_caller, -1}}),
            valid_caller);
  EXPECT_EQ(find({{valid_caller, 50}, {callee, 90}}), valid_caller);

  // A predecessor in the same cluster is rejected.
  valid_cls->Merge(callee_cls);
  EXPECT_EQ(sorter.builtin_cluster_map_[callee], valid_cls);
  EXPECT_EQ(find({{valid_caller, 50}}), Builtin::kNoBuiltinId);
}

TEST(BuiltinsSorterTest, MergeBestPredecessorsCycle) {
  BuiltinsSorter sorter;
  const Builtin a = Builtins::FromInt(0);
  const Builtin b = Builtins::FromInt(1);
  const Builtin c = Builtins::FromInt(2);

  Cluster* cls_a = new Cluster(100, 1000, a, &sorter);
  Cluster* cls_b = new Cluster(50, 1000, b, &sorter);
  Cluster* cls_c = new Cluster(25, 1000, c, &sorter);
  sorter.clusters_ = {cls_a, cls_b, cls_c};
  sorter.builtin_density_order_ = {{100, a}, {50, b}, {25, c}};
  sorter.call_graph_[a][b] = CallProbability(90, 90);
  sorter.call_graph_[b][a] = CallProbability(90, 90);
  sorter.call_graph_[a][c] = CallProbability(90, 90);

  // a is merged into b's cluster. b must then not be merged into itself, and
  // c must be merged into a's current cluster.
  sorter.MergeBestPredecessors();
  EXPECT_EQ(sorter.builtin_cluster_map_[a], cls_b);
  EXPECT_EQ(sorter.builtin_cluster_map_[b], cls_b);
  EXPECT_EQ(sorter.builtin_cluster_map_[c], cls_b);
  EXPECT_TRUE(cls_a->targets_.empty());
  EXPECT_TRUE(cls_c->targets_.empty());
  EXPECT_EQ(cls_b->targets_, (std::vector<Builtin>{b, a, c}));
}

TEST(BuiltinsSorterTest, AsmBuiltins) {
  const Builtin hot_caller = Builtin::kStringEqual;
  const Builtin other_caller = Builtin::kStringLessThan;
  const Builtin callee = Builtin::kCall_ReceiverIsAny;
  const Builtin uncalled = Builtin::kJSEntry;
  ASSERT_EQ(Builtins::KindOf(callee), Builtins::Kind::ASM);
  ASSERT_EQ(Builtins::KindOf(uncalled), Builtins::Kind::ASM);

  BuiltinsCallGraph call_graph;
  call_graph.AddBuiltinCall(hot_caller, callee, 1);
  call_graph.AddBuiltinCall(hot_caller, callee, 2);
  call_graph.AddBuiltinCall(other_caller, callee, 1);

  BuiltinsSorter sorter(&call_graph);
  sorter.builtin_size_.assign(Builtins::kBuiltinCount, 128);
  sorter.builtin_density_map_[hot_caller] = 500;
  sorter.builtin_density_map_[other_caller] = 1000;

  std::unordered_map<std::string, Builtin> name2id;
  for (Builtin b : {hot_caller, other_caller}) {
    name2id.emplace(Builtins::name(b), b);
  }
  auto add_block_count = [&](Builtin caller, int block, int count) {
    std::ostringstream line;
    line << Builtins::name(caller) << "," << block << "," << count;
    std::istringstream line_stream(line.str());
    sorter.ProcessBlockCountLineInfo(line_stream, name2id);
  };
  add_block_count(hot_caller, 1, 300);
  add_block_count(hot_caller, 2, 100);
  add_block_count(other_caller, 1, 100);
  sorter.AddAsmBuiltinsToCallGraph();

  // The density is the summed count of all calling blocks.
  EXPECT_EQ(sorter.builtin_density_map_[callee], 500u);
  EXPECT_EQ(sorter.call_graph_[hot_caller][callee].incoming_, 80);
  EXPECT_EQ(sorter.call_graph_[hot_caller][callee].outgoing_, 80);
  EXPECT_EQ(sorter.call_graph_[other_caller][callee].incoming_, 20);
  EXPECT_EQ(sorter.call_graph_[other_caller][callee].outgoing_, 10);

  sorter.InitializeClusters();
  EXPECT_EQ(sorter.builtin_cluster_map_.count(uncalled), 0u);

  sorter.MergeBestPredecessors();
  Cluster* cluster = sorter.builtin_cluster_map_[hot_caller];
  EXPECT_EQ(sorter.builtin_cluster_map_[callee], cluster);
  EXPECT_EQ(cluster->targets_, (std::vector<Builtin>{hot_caller, callee}));
  EXPECT_EQ(cluster->density_, 500u);
}

}  // namespace internal
}  // namespace v8
