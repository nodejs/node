// Copyright 2022 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <array>
#include <deque>
#include <thread>
#include <vector>

#include "include/cppgc/persistent.h"
#include "include/v8-embedder-heap.h"
#include "include/v8-function.h"
#include "include/v8-traced-handle.h"
#include "src/base/synchronization-point-support.h"
#include "src/handles/handles.h"
#include "src/handles/traced-handles.h"
#include "src/heap/cppgc-js/unified-heap-marking-state-inl.h"
#include "test/unittests/heap/cppgc-js/unified-heap-utils.h"
#include "test/unittests/heap/heap-utils.h"

namespace v8::internal {

namespace {

using EmbedderRootsHandlerTest = TestWithHeapInternalsAndContext;

class V8_NODISCARD TemporaryEmbedderRootsHandleScope final {
 public:
  TemporaryEmbedderRootsHandleScope(v8::Isolate* isolate,
                                    v8::EmbedderRootsHandler* handler)
      : isolate_(isolate) {
    isolate_->SetEmbedderRootsHandler(handler);
  }

  ~TemporaryEmbedderRootsHandleScope() {
    isolate_->SetEmbedderRootsHandler(nullptr);
  }

 private:
  v8::Isolate* const isolate_;
};

// cppgc wrappable holding a back pointer to the handle of its JS wrapper.
struct WrappableTracedReference
    : public cppgc::GarbageCollected<WrappableTracedReference> {
  explicit WrappableTracedReference(v8::TracedReference<v8::Object>* h)
      : handle(h) {}
  v8::TracedReference<v8::Object>* handle;
  void Trace(cppgc::Visitor*) const {}
};

// EmbedderRootsHandler that can optimize Scavenger handling when used with
// TracedReference.
class ClearingEmbedderRootsHandler final : public v8::EmbedderRootsHandler {
 public:
  explicit ClearingEmbedderRootsHandler(v8::Isolate* isolate)
      : EmbedderRootsHandler(), isolate_(isolate) {}

  void ResetRoot(const v8::TracedReference<v8::Value>& handle) final {
    // Convention for test: Droppable objects are wrapped with a
    // WrappableTracedReference that points back to the original handle.
    auto* wrappable =
        v8::Object::Unwrap<kTagForTesting, WrappableTracedReference>(
            isolate_, handle.As<v8::Object>());
    CHECK_NOT_NULL(wrappable);
    wrappable->handle->Reset();
  }

 private:
  v8::Isolate* const isolate_;
};

void ConstructNonDroppableJSObject(v8::Isolate* isolate,
                                   v8::Local<v8::Context> context,
                                   v8::TracedReference<v8::Object>* handle) {
  v8::HandleScope scope(isolate);
  v8::Local<v8::Object> object(v8::Object::New(isolate));
  EXPECT_FALSE(object.IsEmpty());
  *handle = v8::TracedReference<v8::Object>(isolate, object);
  EXPECT_FALSE(handle->IsEmpty());
}

void ConstructNonDroppableJSApiObject(v8::Isolate* isolate,
                                      v8::Local<v8::Context> context,
                                      v8::TracedReference<v8::Object>* handle) {
  v8::HandleScope scope(isolate);
  v8::Local<v8::Object> object = WrapperHelper::CreateWrapper(context, nullptr);
  EXPECT_FALSE(object.IsEmpty());
  *handle = v8::TracedReference<v8::Object>(isolate, object);
  EXPECT_FALSE(handle->IsEmpty());
}

void ConstructDroppableJSApiObject(v8::Isolate* isolate,
                                   v8::Local<v8::Context> context,
                                   v8::TracedReference<v8::Object>* handle) {
  v8::HandleScope scope(isolate);
  cppgc::Persistent<WrappableTracedReference> wrappable =
      cppgc::MakeGarbageCollected<WrappableTracedReference>(
          isolate->GetCppHeap()->GetAllocationHandle(), handle);
  v8::Local<v8::Object> object =
      WrapperHelper::CreateWrapper(context, wrappable.Get());
  EXPECT_FALSE(object.IsEmpty());
  *handle = v8::TracedReference<v8::Object>(
      isolate, object, typename v8::TracedReference<v8::Object>::IsDroppable{});
  EXPECT_FALSE(handle->IsEmpty());
}

}  // namespace

namespace {

enum class SurvivalMode { kSurvives, kDies };

template <typename ModifierFunction, typename ConstructTracedReferenceFunction,
          typename GCFunction>
void TracedReferenceTest(v8::Isolate* isolate,
                         ConstructTracedReferenceFunction construct_function,
                         ModifierFunction modifier_function,
                         GCFunction gc_function, SurvivalMode survives) {
  auto i_isolate = reinterpret_cast<i::Isolate*>(isolate);
  ManualGCScope manual_gc_scope(i_isolate);
  DisableConservativeStackScanningScopeForTesting no_stack_scanning(
      i_isolate->heap());
  v8::HandleScope scope(isolate);
  auto* traced_handles = i_isolate->traced_handles();
  const size_t initial_count = traced_handles->used_node_count();
  v8::TracedReference<v8::Object> handle;
  construct_function(isolate, isolate->GetCurrentContext(), &handle);
  ASSERT_TRUE(IsNewObjectInCorrectGeneration(isolate, handle));
  modifier_function(handle);
  const size_t after_modification_count = traced_handles->used_node_count();
  gc_function();
  // Cannot check the handle as it is not explicitly cleared by the GC. Instead
  // check the handles count.
  CHECK_IMPLIES(survives == SurvivalMode::kSurvives,
                after_modification_count == traced_handles->used_node_count());
  CHECK_IMPLIES(survives == SurvivalMode::kDies,
                initial_count == traced_handles->used_node_count());
}

}  // namespace

TEST_F(EmbedderRootsHandlerTest,
       FullGC_UnreachableTracedReferenceToNonDroppableDies) {
  if (v8_flags.stress_incremental_marking) {
    GTEST_SKIP() << "When stressing incremental marking, a write barrier may "
                    "keep the object alive.";
  }

  ClearingEmbedderRootsHandler handler(v8_isolate());
  TemporaryEmbedderRootsHandleScope roots_handler_scope(v8_isolate(), &handler);
  TracedReferenceTest(
      v8_isolate(), ConstructNonDroppableJSObject,
      [](const TracedReference<v8::Object>&) {}, [this]() { InvokeMajorGC(); },
      SurvivalMode::kDies);
}

TEST_F(EmbedderRootsHandlerTest,
       FullGC_UnreachableTracedReferenceToNonDroppableDies2) {
  ManualGCScope manual_gcs(i_isolate());
  ClearingEmbedderRootsHandler handler(v8_isolate());
  TemporaryEmbedderRootsHandleScope roots_handler_scope(v8_isolate(), &handler);
  // The TracedReference itself will die as it's not found by the full GC. The
  // pointee will be kept alive through other means.
  v8::Global<v8::Object> strong_global;
  TracedReferenceTest(
      v8_isolate(), ConstructNonDroppableJSObject,
      [this, &strong_global](const TracedReference<v8::Object>& handle) {
        v8::HandleScope scope(v8_isolate());
        strong_global =
            v8::Global<v8::Object>(v8_isolate(), handle.Get(v8_isolate()));
      },
      [this, &strong_global]() {
        InvokeMajorGC();
        strong_global.Reset();
      },
      SurvivalMode::kDies);
}

TEST_F(EmbedderRootsHandlerTest,
       YoungGC_UnreachableTracedReferenceToNonDroppableSurvives) {
  if (v8_flags.single_generation) GTEST_SKIP();

  ManualGCScope manual_gc(i_isolate());
  ClearingEmbedderRootsHandler handler(v8_isolate());
  TemporaryEmbedderRootsHandleScope roots_handler_scope(v8_isolate(), &handler);
  TracedReferenceTest(
      v8_isolate(), ConstructNonDroppableJSObject,
      [](const TracedReference<v8::Object>&) {}, [this]() { InvokeMinorGC(); },
      SurvivalMode::kSurvives);
}

TEST_F(EmbedderRootsHandlerTest,
       YoungGC_UnreachableTracedReferenceToNonDroppableAPIObjectSurvives) {
  if (v8_flags.single_generation) GTEST_SKIP();

  ManualGCScope manual_gc(i_isolate());
  ClearingEmbedderRootsHandler handler(v8_isolate());
  TemporaryEmbedderRootsHandleScope roots_handler_scope(v8_isolate(), &handler);
  TracedReferenceTest(
      v8_isolate(), ConstructNonDroppableJSApiObject,
      [](const TracedReference<v8::Object>&) {}, [this]() { InvokeMinorGC(); },
      SurvivalMode::kSurvives);
}

TEST_F(EmbedderRootsHandlerTest,
       YoungGC_UnreachableTracedReferenceToDroppableDies) {
  if (v8_flags.single_generation || !v8_flags.reclaim_unmodified_wrappers) {
    GTEST_SKIP();
  }

  ManualGCScope manual_gc(i_isolate());
  ClearingEmbedderRootsHandler handler(v8_isolate());
  TemporaryEmbedderRootsHandleScope roots_handler_scope(v8_isolate(), &handler);
  TracedReferenceTest(
      v8_isolate(), ConstructDroppableJSApiObject,
      [](TracedReference<v8::Object>& handle) {}, [this]() { InvokeMinorGC(); },
      SurvivalMode::kDies);
}

namespace {

// Simulates Blink's ScriptWrappable + DOMDataStore multi-world wrapper storage:
// - `inline_wrappers_` represents main-world wrappers stored inline in
//   `ScriptWrappable::wrapper_`.
// - `secondary_wrappers_` represents isolated-world wrappers stored in a
//   per-world `DOMDataStore::wrapper_map_`.
// Both the main-world and isolated-world JS wrapper objects for item `i`
// unwrap via `v8::Object::Unwrap` to the same WrappableTracedReference, which
// points back to `inline_wrappers_[i]`.
class SharedWrappableEmbedderRootsHandler final
    : public v8::EmbedderRootsHandler {
 public:
  SharedWrappableEmbedderRootsHandler(
      v8::Isolate* isolate, v8::TracedReference<v8::Object>* inline_wrappers,
      v8::TracedReference<v8::Object>* secondary_wrappers)
      : EmbedderRootsHandler(),
        isolate_(isolate),
        inline_wrappers_(inline_wrappers),
        secondary_wrappers_(secondary_wrappers) {}

  void ResetRoot(const v8::TracedReference<v8::Value>& handle) final {
    if (TryResetRoot(handle)) {
      return;
    }
    const v8::TracedReference<v8::Object>& traced = handle.As<v8::Object>();
    auto* inline_wrapper =
        v8::Object::Unwrap<kTagForTesting, WrappableTracedReference>(isolate_,
                                                                     traced)
            ->handle;
    const size_t index = static_cast<size_t>(inline_wrapper - inline_wrappers_);
    if (secondary_wrappers_[index] == traced) {
      secondary_wrappers_[index].Reset();
    }
  }

  bool TryResetRoot(const v8::TracedReference<v8::Value>& handle) final {
    const v8::TracedReference<v8::Object>& traced = handle.As<v8::Object>();
    auto* inline_wrapper =
        v8::Object::Unwrap<kTagForTesting, WrappableTracedReference>(isolate_,
                                                                     traced)
            ->handle;
    if (*inline_wrapper == traced) {
      inline_wrapper->Reset();
      return true;
    }
    return false;
  }

 private:
  v8::Isolate* const isolate_;
  v8::TracedReference<v8::Object>* const inline_wrappers_;
  v8::TracedReference<v8::Object>* const secondary_wrappers_;
};

}  // namespace

TEST_F(EmbedderRootsHandlerTest,
       YoungGC_ParallelResetRootSharedWrappableAcrossWorlds) {
  if (v8_flags.single_generation || !v8_flags.reclaim_unmodified_wrappers ||
      !v8_flags.parallel_reclaim_unmodified_wrappers) {
    GTEST_SKIP();
  }

  ManualGCScope manual_gc(i_isolate());
  DisableConservativeStackScanningScopeForTesting no_stack_scanning(
      i_isolate()->heap());
  GrowNewSpaceToMaximumCapacity();

  // ParallelWeakHandlesProcessor spawns up to kMaxParallelTasks = 3 tasks at
  // kBlocksPerTask = 8 granularity. Allocate pairs of droppable handles in
  // block-sized batches (256) so that each item's inline_wrapper and
  // secondary_wrapper reside in adjacent TracedNodeBlocks and are processed
  // concurrently by different threads during minor GC.
  constexpr size_t kBatchSize = 256;
  constexpr size_t kNumWrappables = kBatchSize * 12;
  std::array<v8::TracedReference<v8::Object>, kNumWrappables> inline_wrappers;
  std::array<v8::TracedReference<v8::Object>, kNumWrappables>
      secondary_wrappers;
  std::vector<cppgc::Persistent<WrappableTracedReference>> wrappables;
  wrappables.reserve(kNumWrappables);
  for (size_t i = 0; i < kNumWrappables; ++i) {
    wrappables.emplace_back(
        cppgc::MakeGarbageCollected<WrappableTracedReference>(
            v8_isolate()->GetCppHeap()->GetAllocationHandle(),
            &inline_wrappers[i]));
  }

  SharedWrappableEmbedderRootsHandler handler(
      v8_isolate(), inline_wrappers.data(), secondary_wrappers.data());
  TemporaryEmbedderRootsHandleScope roots_handler_scope(v8_isolate(), &handler);

  v8::HandleScope outer_scope(v8_isolate());
  v8::Local<v8::Context> context = v8_isolate()->GetCurrentContext();
  v8::Local<v8::Function> ctor = v8::FunctionTemplate::New(v8_isolate())
                                     ->GetFunction(context)
                                     .ToLocalChecked();

  auto* traced_handles = i_isolate()->traced_handles();
  const size_t initial_count = traced_handles->used_node_count();

  for (int round = 0; round < 10; ++round) {
    for (size_t base = 0; base < kNumWrappables; base += kBatchSize) {
      v8::HandleScope scope(v8_isolate());
      for (size_t i = base; i < base + kBatchSize; ++i) {
        v8::Local<v8::Object> obj = ctor->NewInstance(context).ToLocalChecked();
        WrapperHelper::SetWrappableConnection(v8_isolate(), obj,
                                              wrappables[i].Get());
        inline_wrappers[i].Reset(
            v8_isolate(), obj,
            typename v8::TracedReference<v8::Object>::IsDroppable{});
      }
      for (size_t i = base; i < base + kBatchSize; ++i) {
        v8::Local<v8::Object> obj = ctor->NewInstance(context).ToLocalChecked();
        WrapperHelper::SetWrappableConnection(v8_isolate(), obj,
                                              wrappables[i].Get());
        secondary_wrappers[i].Reset(
            v8_isolate(), obj,
            typename v8::TracedReference<v8::Object>::IsDroppable{});
      }
    }

    InvokeMinorGC();
    CHECK_EQ(initial_count, traced_handles->used_node_count());
  }
}

TEST_F(EmbedderRootsHandlerTest,
       YoungGC_ParallelResetRootSurvivingSharedWrappableAcrossWorlds) {
  if (v8_flags.single_generation || !v8_flags.reclaim_unmodified_wrappers ||
      !v8_flags.parallel_reclaim_unmodified_wrappers ||
      V8::GetCurrentPlatform()->NumberOfWorkerThreads() < 1) {
    GTEST_SKIP();
  }

  ManualGCScope manual_gc(i_isolate());
  DisableConservativeStackScanningScopeForTesting no_stack_scanning(
      i_isolate()->heap());
  GrowNewSpaceToMaximumCapacity();

  auto* traced_handles = i_isolate()->traced_handles();
  const size_t initial_count = traced_handles->used_node_count();

  v8::TracedReference<v8::Object> inline_wrapper;
  v8::TracedReference<v8::Object> secondary_wrapper;
  cppgc::Persistent<WrappableTracedReference> wrappable =
      cppgc::MakeGarbageCollected<WrappableTracedReference>(
          v8_isolate()->GetCppHeap()->GetAllocationHandle(), &inline_wrapper);
  v8::Global<v8::Object> strong_ref;
  std::deque<v8::TracedReference<v8::Object>> dummy_refs;

  SharedWrappableEmbedderRootsHandler handler(v8_isolate(), &inline_wrapper,
                                              &secondary_wrapper);
  TemporaryEmbedderRootsHandleScope roots_handler_scope(v8_isolate(), &handler);

  v8::HandleScope outer_scope(v8_isolate());
  v8::Local<v8::Context> context = v8_isolate()->GetCurrentContext();
  v8::Local<v8::Function> ctor = v8::FunctionTemplate::New(v8_isolate())
                                     ->GetFunction(context)
                                     .ToLocalChecked();

  {
    v8::HandleScope scope(v8_isolate());
    v8::Local<v8::Object> dummy_obj = v8::Object::New(v8_isolate());

    auto block_of = [](const v8::TracedReference<v8::Object>& ref) {
      Address* slot =
          BasicTracedReferenceExtractor::GetObjectSlotForMarking(ref);
      return &TracedNodeBlock::From(*TracedNode::FromLocation(slot));
    };

    auto fill_current_block = [&]() {
      while (true) {
        dummy_refs.emplace_back(v8_isolate(), dummy_obj);
        if (block_of(dummy_refs.back())->IsFull()) {
          break;
        }
      }
    };

    // ParallelWeakHandlesProcessor uses kBlocksPerTask = 8. Populate 8 full
    // non-droppable young blocks before and after our two target blocks so that
    // at least 9 blocks remain when the first thread blocks at its sync point,
    // ensuring GetMaxConcurrency() >= 2 regardless of block list ordering.
    for (int b = 0; b < 8; ++b) {
      fill_current_block();
    }

    // Place the surviving main-world wrapper in its own block, kept alive via
    // an independent strong handle while leaving the API object unmodified (so
    // its TracedNode is marked weak in ComputeWeaknessForYoungObjects).
    v8::Local<v8::Object> surviving_obj =
        ctor->NewInstance(context).ToLocalChecked();
    WrapperHelper::SetWrappableConnection(v8_isolate(), surviving_obj,
                                          wrappable.Get());
    inline_wrapper.Reset(
        v8_isolate(), surviving_obj,
        typename v8::TracedReference<v8::Object>::IsDroppable{});
    strong_ref.Reset(v8_isolate(), surviving_obj);
    TracedNodeBlock* inline_block = block_of(inline_wrapper);
    if (!inline_block->IsFull()) {
      fill_current_block();
    }

    // Place the dying isolated-world wrapper in a separate block.
    v8::Local<v8::Object> dying_obj =
        ctor->NewInstance(context).ToLocalChecked();
    WrapperHelper::SetWrappableConnection(v8_isolate(), dying_obj,
                                          wrappable.Get());
    secondary_wrapper.Reset(
        v8_isolate(), dying_obj,
        typename v8::TracedReference<v8::Object>::IsDroppable{});
    TracedNodeBlock* secondary_block = block_of(secondary_wrapper);
    CHECK_NE(inline_block, secondary_block);
    if (!secondary_block->IsFull()) {
      fill_current_block();
    }

    for (int b = 0; b < 8; ++b) {
      fill_current_block();
    }
  }

  static constexpr base::TimeDelta kTimeout = base::TimeDelta::FromSeconds(10);
  static constexpr std::string_view kResetSyncPoint = "ClearWeaknessResetNode";
  static constexpr std::string_view kUpdateSyncPoint =
      "ClearWeaknessUpdateSurvivingNode";

  auto* sync_points = base::SynchronizationPointSupport::Get();
  // Arm both sync points from a short-lived thread so neither the main thread
  // nor the worker thread triggers the self-deadlock guard.
  std::thread([sync_points]() {
    sync_points->RequestBlockAt(std::string(kResetSyncPoint), kTimeout);
    sync_points->RequestBlockAt(std::string(kUpdateSyncPoint), kTimeout);
  }).join();

  // Wait until one thread reaches the dead-node reset branch and another thread
  // reaches the surviving-node update branch, then release both together.
  std::thread helper([sync_points]() {
    ASSERT_TRUE(sync_points->WaitUntilBlocked(kResetSyncPoint, kTimeout));
    ASSERT_TRUE(sync_points->WaitUntilBlocked(kUpdateSyncPoint, kTimeout));
    ASSERT_TRUE(sync_points->Resume(kResetSyncPoint));
    ASSERT_TRUE(sync_points->Resume(kUpdateSyncPoint));
  });

  InvokeMinorGC();
  helper.join();

  CHECK(!inline_wrapper.IsEmpty());
  CHECK(secondary_wrapper.IsEmpty());
  inline_wrapper.Reset();
  strong_ref.Reset();
  for (auto& ref : dummy_refs) {
    ref.Reset();
  }
  CHECK_EQ(initial_count, traced_handles->used_node_count());
}

}  // namespace v8::internal
