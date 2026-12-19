// Copyright 2014 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/heap/heap.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "include/v8-callbacks.h"
#include "include/v8-function.h"
#include "include/v8-initialization.h"
#include "include/v8-isolate.h"
#include "include/v8-metrics.h"
#include "include/v8-object.h"
#include "src/api/api-inl.h"
#include "src/base/bounded-page-allocator.h"
#include "src/base/strings.h"
#include "src/builtins/accessors.h"
#include "src/builtins/builtins-inl.h"
#include "src/codegen/assembler-inl.h"
#include "src/codegen/compilation-cache.h"
#include "src/codegen/compiler.h"
#include "src/codegen/macro-assembler-inl.h"
#include "src/codegen/script-details.h"
#include "src/common/globals.h"
#include "src/deoptimizer/deoptimizer.h"
#include "src/flags/flags.h"
#include "src/handles/global-handles-inl.h"
#include "src/handles/handles-inl.h"
#include "src/heap/array-buffer-sweeper.h"
#include "src/heap/combined-heap.h"
#include "src/heap/cppgc-internal/stats-collector.h"
#include "src/heap/cppgc-js/cpp-heap.h"
#include "src/heap/factory.h"
#include "src/heap/gc-tracer-inl.h"
#include "src/heap/gc-tracer.h"
#include "src/heap/heap-controller.h"
#include "src/heap/heap-inl.h"
#include "src/heap/heap-layout-inl.h"
#include "src/heap/heap-layout.h"
#include "src/heap/heap-verifier.h"
#include "src/heap/incremental-marking.h"
#include "src/heap/large-page-inl.h"
#include "src/heap/large-spaces.h"
#include "src/heap/local-heap-inl.h"
#include "src/heap/main-allocator-inl.h"
#include "src/heap/mark-compact-inl.h"
#include "src/heap/marking-barrier.h"
#include "src/heap/marking-state-inl.h"
#include "src/heap/memory-reducer.h"
#include "src/heap/mutable-page.h"
#include "src/heap/remembered-set-inl.h"
#include "src/heap/remembered-set.h"
#include "src/heap/safepoint.h"
#include "src/heap/spaces-inl.h"
#include "src/heap/trusted-range.h"
#include "src/numbers/hash-seed-inl.h"
#include "src/objects/allocation-site-inl.h"
#include "src/objects/api-callbacks.h"
#include "src/objects/bytecode-array-inl.h"
#include "src/objects/call-site-info-inl.h"
#include "src/objects/elements.h"
#include "src/objects/feedback-vector-inl.h"
#include "src/objects/field-type.h"
#include "src/objects/fixed-array.h"
#include "src/objects/free-space-inl.h"
#include "src/objects/heap-number-inl.h"
#include "src/objects/instruction-stream-inl.h"
#include "src/objects/internal-index.h"
#include "src/objects/js-array-buffer-inl.h"
#include "src/objects/js-array-inl.h"
#include "src/objects/js-collection-inl.h"
#include "src/objects/managed-inl.h"
#include "src/objects/number-string-cache-inl.h"
#include "src/objects/object-conversions-inl.h"
#include "src/objects/objects-inl.h"
#include "src/objects/property.h"
#include "src/objects/script-inl.h"
#include "src/objects/shared-function-info-inl.h"
#include "src/objects/slots.h"
#include "src/objects/transitions-inl.h"
#include "src/regexp/regexp.h"
#include "src/sandbox/external-pointer-table.h"
#include "src/snapshot/snapshot.h"
#include "src/tracing/tracing-category-observer.h"
#include "src/utils/ostreams.h"
#include "test/common/flag-utils.h"
#include "test/common/noop-bytecode-verifier.h"
#include "test/unittests/heap/heap-utils.h"
#include "test/unittests/test-utils.h"
#include "testing/gmock/include/gmock/gmock.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace v8 {
namespace internal {

using HeapTest = TestWithHeapInternalsAndContext;

TEST(Heap, GenerationSizesFromHeapSize) {
  struct GenerationLimit {
    size_t heap_size;
    size_t expected_young_size;
    size_t expected_old_size;
  };

  static constexpr uint64_t kMB = static_cast<uint64_t>(MB);
  static constexpr uint64_t kGB = static_cast<uint64_t>(GB);

  // Here we just need to pick a large enough value.
  static constexpr uint64_t kPhysicalMemory = 16 * kGB;

  std::vector<GenerationLimit> limits = {
      {16 * kMB, 6 * kMB, 10 * kMB},    {32 * kMB, 6 * kMB, 26 * kMB},
      {64 * kMB, 6 * kMB, 58 * kMB},    {128 * kMB, 12 * kMB, 116 * kMB},
      {256 * kMB, 24 * kMB, 232 * kMB}, {512 * kMB, 48 * kMB, 464 * kMB},
      {1 * kGB, 96 * kMB, 928 * kMB},   {2 * kGB, 96 * kMB, 1952 * kMB},
      {3 * kGB, 96 * kMB, 2976 * kMB},
#if !defined(V8_TARGET_ARCH_32_BIT)
      {4 * kGB, 96 * kMB, 4000 * kMB},  {8 * kGB, 96 * kMB, 8096 * kMB},
#endif
  };

  for (const GenerationLimit& limit : limits) {
    size_t actual_young, actual_old;
    i::Heap::GenerationSizesFromHeapSize(kPhysicalMemory, limit.heap_size,
                                         &actual_young, &actual_old);
    if (limit.expected_old_size != actual_old ||
        limit.expected_young_size != actual_young) {
      printf(
          "FAIL for %.1fMB: old (actual=%.1fMB expected %.1fMB); young "
          "(actual=%.1fMB expected %.1fMB)",
          static_cast<double>(limit.heap_size) / MB,
          static_cast<double>(actual_old) / MB,
          static_cast<double>(limit.expected_old_size) / MB,
          static_cast<double>(actual_young) / MB,
          static_cast<double>(limit.expected_young_size) / MB);
    }
    EXPECT_EQ(limit.expected_old_size, actual_old);
    EXPECT_EQ(limit.expected_young_size, actual_young);
  }
}

TEST(Heap, LimitsComputationBoundariesClamp) {
  using Boundaries = HeapLimitBounds;
  Boundaries boundaries;
  boundaries.minimum_old_generation_allocation_limit = 100u;
  boundaries.maximum_old_generation_allocation_limit = 200u;
  boundaries.minimum_global_allocation_limit = 300u;
  boundaries.maximum_global_allocation_limit = 600u;

  EXPECT_EQ(100u, boundaries.bounded_old_generation_allocation_limit(50u));
  EXPECT_EQ(150u, boundaries.bounded_old_generation_allocation_limit(150u));
  EXPECT_EQ(200u, boundaries.bounded_old_generation_allocation_limit(250u));

  EXPECT_EQ(300u, boundaries.bounded_global_allocation_limit(100u));
  EXPECT_EQ(450u, boundaries.bounded_global_allocation_limit(450u));
  EXPECT_EQ(600u, boundaries.bounded_global_allocation_limit(900u));
}

TEST(Heap, LimitsComputationBoundariesAtLeastAndAtMost) {
  HeapLimitBounds boundaries;
  boundaries.maximum_old_generation_allocation_limit = 200u;
  boundaries.maximum_global_allocation_limit = 400u;

  boundaries.AtLeast(120u, 150u);
  EXPECT_EQ(120u, boundaries.minimum_old_generation_allocation_limit);
  EXPECT_EQ(150u, boundaries.minimum_global_allocation_limit);

  boundaries.AtLeast(0u, 0u);
  EXPECT_EQ(120u, boundaries.minimum_old_generation_allocation_limit);
  EXPECT_EQ(150u, boundaries.minimum_global_allocation_limit);

  const size_t kSizeMax = std::numeric_limits<size_t>::max();
  boundaries.AtMost(kSizeMax, kSizeMax);
  EXPECT_EQ(200u, boundaries.maximum_old_generation_allocation_limit);
  EXPECT_EQ(400u, boundaries.maximum_global_allocation_limit);

  boundaries.AtMost(180u, 300u);
  EXPECT_EQ(180u, boundaries.maximum_old_generation_allocation_limit);
  EXPECT_EQ(300u, boundaries.maximum_global_allocation_limit);

  boundaries.AtMost(100u, 100u);
  EXPECT_EQ(120u, boundaries.maximum_old_generation_allocation_limit);
  EXPECT_EQ(150u, boundaries.maximum_global_allocation_limit);
}

TEST_F(HeapTest, LimitsComputationBoundariesConstruction) {
  Heap* heap = i_isolate()->heap();

  const size_t kSizeMax = std::numeric_limits<size_t>::max();
  HeapLimitBounds no_boundaries;
  EXPECT_EQ(0u, no_boundaries.minimum_old_generation_allocation_limit);
  EXPECT_EQ(0u, no_boundaries.minimum_global_allocation_limit);
  EXPECT_EQ(kSizeMax, no_boundaries.maximum_old_generation_allocation_limit);
  EXPECT_EQ(kSizeMax, no_boundaries.maximum_global_allocation_limit);

  HeapLimitBounds at_least = heap->limits()->AtLeastCurrentLimits();
  EXPECT_EQ(heap->OldGenerationAllocationLimitForTesting(),
            at_least.minimum_old_generation_allocation_limit);
  EXPECT_EQ(heap->GlobalAllocationLimitForTesting(),
            at_least.minimum_global_allocation_limit);
  EXPECT_EQ(kSizeMax, at_least.maximum_old_generation_allocation_limit);
  EXPECT_EQ(kSizeMax, at_least.maximum_global_allocation_limit);

  HeapLimitBounds at_most = heap->limits()->AtMostCurrentLimits();
  EXPECT_EQ(heap->OldGenerationAllocationLimitForTesting(),
            at_most.maximum_old_generation_allocation_limit);
  EXPECT_EQ(heap->GlobalAllocationLimitForTesting(),
            at_most.maximum_global_allocation_limit);
  EXPECT_EQ(0u, at_most.minimum_old_generation_allocation_limit);
  EXPECT_EQ(0u, at_most.minimum_global_allocation_limit);
}

TEST_F(HeapTest, InitialOldGenerationAllocationLimit) {
  if (v8_flags.min_old_space_size != 0 ||
      v8_flags.initial_old_space_size != 0 || v8_flags.initial_heap_size != 0 ||
      v8_flags.max_old_space_size != 0 || v8_flags.max_heap_size != 0) {
    return;
  }

  std::unique_ptr<v8::ArrayBuffer::Allocator> array_buffer_allocator(
      v8::ArrayBuffer::Allocator::NewDefaultAllocator());

  // Default: uses 32 MB without setting a minimum.
  {
    v8::Isolate::CreateParams create_params;
    create_params.array_buffer_allocator = array_buffer_allocator.get();
    create_params.constraints.set_max_old_generation_size_in_bytes(256 * MB);
    v8::Isolate* isolate = v8::Isolate::New(create_params);
    Heap* heap = reinterpret_cast<Isolate*>(isolate)->heap();
    if (heap->limits()->using_initial_limit()) {
      EXPECT_EQ(32u * MB, heap->OldGenerationAllocationLimitForTesting());
    }
    EXPECT_EQ(0u, heap->limits()->min_old_generation_size());
    isolate->Dispose();
  }

  // Embedder ResourceConstraints::initial_old_generation_size_in_bytes()
  // overrides the 32 MB default without setting a minimum, and tiny values are
  // clamped to MinOldGenerationSize().
  {
    v8::Isolate::CreateParams create_params;
    create_params.array_buffer_allocator = array_buffer_allocator.get();
    create_params.constraints.set_max_old_generation_size_in_bytes(256 * MB);
    create_params.constraints.set_initial_old_generation_size_in_bytes(48 * MB);
    v8::Isolate* isolate = v8::Isolate::New(create_params);
    Heap* heap = reinterpret_cast<Isolate*>(isolate)->heap();
    if (heap->limits()->using_initial_limit()) {
      EXPECT_EQ(48u * MB, heap->OldGenerationAllocationLimitForTesting());
    }
    EXPECT_EQ(0u, heap->limits()->min_old_generation_size());
    isolate->Dispose();
  }
  {
    v8::Isolate::CreateParams create_params;
    create_params.array_buffer_allocator = array_buffer_allocator.get();
    create_params.constraints.set_max_old_generation_size_in_bytes(256 * MB);
    create_params.constraints.set_initial_old_generation_size_in_bytes(1);
    v8::Isolate* isolate = v8::Isolate::New(create_params);
    Heap* heap = reinterpret_cast<Isolate*>(isolate)->heap();
    if (heap->limits()->using_initial_limit()) {
      EXPECT_EQ(Heap::MinOldGenerationSize(),
                heap->OldGenerationAllocationLimitForTesting());
    }
    EXPECT_EQ(0u, heap->limits()->min_old_generation_size());
    isolate->Dispose();
  }

  // Explicit --initial-old-space-size overrides constraints and
  // --initial-heap-size without setting a minimum.
  {
    FlagScope<size_t> initial_heap(&v8_flags.initial_heap_size, 80);
    FlagScope<size_t> initial_old_space(&v8_flags.initial_old_space_size, 20);
    v8::Isolate::CreateParams create_params;
    create_params.array_buffer_allocator = array_buffer_allocator.get();
    create_params.constraints.set_max_old_generation_size_in_bytes(256 * MB);
    create_params.constraints.set_initial_old_generation_size_in_bytes(48 * MB);
    v8::Isolate* isolate = v8::Isolate::New(create_params);
    Heap* heap = reinterpret_cast<Isolate*>(isolate)->heap();
    if (heap->limits()->using_initial_limit()) {
      EXPECT_EQ(20u * MB, heap->OldGenerationAllocationLimitForTesting());
    }
    EXPECT_EQ(0u, heap->limits()->min_old_generation_size());
    isolate->Dispose();
  }

  // Explicit --initial-heap-size sets the initial limit without setting a
  // minimum.
  if (v8_flags.min_semi_space_size == 0 && v8_flags.max_semi_space_size == 0) {
    FlagScope<size_t> initial_heap(&v8_flags.initial_heap_size, 128);
    v8::Isolate::CreateParams create_params;
    create_params.array_buffer_allocator = array_buffer_allocator.get();
    create_params.constraints.set_max_old_generation_size_in_bytes(256 * MB);
    create_params.constraints.set_initial_old_generation_size_in_bytes(10 * MB);
    v8::Isolate* isolate = v8::Isolate::New(create_params);
    Heap* heap = reinterpret_cast<Isolate*>(isolate)->heap();
    if (heap->limits()->using_initial_limit()) {
      EXPECT_GT(heap->OldGenerationAllocationLimitForTesting(), 10u * MB);
      EXPECT_LE(heap->OldGenerationAllocationLimitForTesting(), 128u * MB);
    }
    EXPECT_EQ(0u, heap->limits()->min_old_generation_size());
    isolate->Dispose();
  }

  // Explicit --min-old-space-size sets minimum without shrinking the default
  // initial limit when smaller than 32 MB.
  {
    FlagScope<size_t> min_old_space(&v8_flags.min_old_space_size, 20);
    v8::Isolate::CreateParams create_params;
    create_params.array_buffer_allocator = array_buffer_allocator.get();
    create_params.constraints.set_max_old_generation_size_in_bytes(256 * MB);
    v8::Isolate* isolate = v8::Isolate::New(create_params);
    Heap* heap = reinterpret_cast<Isolate*>(isolate)->heap();
    if (heap->limits()->using_initial_limit()) {
      EXPECT_EQ(32u * MB, heap->OldGenerationAllocationLimitForTesting());
    }
    EXPECT_EQ(20u * MB, heap->limits()->min_old_generation_size());
    isolate->Dispose();
  }

  // Explicit --min-old-space-size and --initial-old-space-size work
  // independently when initial >= min.
  {
    FlagScope<size_t> min_old_space(&v8_flags.min_old_space_size, 20);
    FlagScope<size_t> initial_old_space(&v8_flags.initial_old_space_size, 64);
    v8::Isolate::CreateParams create_params;
    create_params.array_buffer_allocator = array_buffer_allocator.get();
    create_params.constraints.set_max_old_generation_size_in_bytes(256 * MB);
    create_params.constraints.set_initial_old_generation_size_in_bytes(48 * MB);
    v8::Isolate* isolate = v8::Isolate::New(create_params);
    Heap* heap = reinterpret_cast<Isolate*>(isolate)->heap();
    if (heap->limits()->using_initial_limit()) {
      EXPECT_EQ(64u * MB, heap->OldGenerationAllocationLimitForTesting());
    }
    EXPECT_EQ(20u * MB, heap->limits()->min_old_generation_size());
    isolate->Dispose();
  }

  // Explicit --min-old-space-size clamps the initial limit up when larger than
  // --initial-old-space-size and constraints.
  {
    FlagScope<size_t> min_old_space(&v8_flags.min_old_space_size, 64);
    FlagScope<size_t> initial_old_space(&v8_flags.initial_old_space_size, 20);
    v8::Isolate::CreateParams create_params;
    create_params.array_buffer_allocator = array_buffer_allocator.get();
    create_params.constraints.set_max_old_generation_size_in_bytes(256 * MB);
    create_params.constraints.set_initial_old_generation_size_in_bytes(48 * MB);
    v8::Isolate* isolate = v8::Isolate::New(create_params);
    Heap* heap = reinterpret_cast<Isolate*>(isolate)->heap();
    if (heap->limits()->using_initial_limit()) {
      EXPECT_EQ(64u * MB, heap->OldGenerationAllocationLimitForTesting());
    }
    EXPECT_EQ(64u * MB, heap->limits()->min_old_generation_size());
    isolate->Dispose();
  }
}

TEST_F(TestWithPlatform, RestoreHeapLimitRespectsMinOldSpaceSize) {
  std::unique_ptr<v8::ArrayBuffer::Allocator> array_buffer_allocator(
      v8::ArrayBuffer::Allocator::NewDefaultAllocator());

  for (size_t restored_limit : {150u * MB, 50u * MB}) {
    FlagScope<size_t> min_old_space(&v8_flags.min_old_space_size, 100);
    FlagScope<size_t> max_old_space(&v8_flags.max_old_space_size, 0);
    FlagScope<size_t> max_heap(&v8_flags.max_heap_size, 0);
    v8::Isolate::CreateParams create_params;
    create_params.array_buffer_allocator = array_buffer_allocator.get();
    create_params.constraints.set_max_old_generation_size_in_bytes(256 * MB);
    v8::Isolate* isolate = v8::Isolate::New(create_params);
    {
      v8::Isolate::Scope isolate_scope(isolate);
      Isolate* i_isolate = reinterpret_cast<Isolate*>(isolate);
      Heap* heap = i_isolate->heap();
      PtrComprCageAccessScope ptr_compr_cage_access_scope(i_isolate);
      auto callback = [](void*, size_t current_heap_limit, size_t) {
        return current_heap_limit;
      };
      isolate->AddNearHeapLimitCallback(callback, nullptr);
      isolate->RemoveNearHeapLimitCallback(callback, restored_limit);
      const size_t expected_max = std::max<size_t>(restored_limit, 100u * MB);
      EXPECT_EQ(expected_max, heap->limits()->max_old_generation_size());
      EXPECT_EQ(HeapLimits::GlobalMemorySizeFromV8Size(expected_max),
                heap->limits()->max_global_memory_size());
      InvokeMajorGC(i_isolate);
      EXPECT_EQ(100u * MB, heap->limits()->old_generation_allocation_limit());
      EXPECT_EQ(200u * MB, heap->limits()->global_allocation_limit());
    }
    isolate->Dispose();
  }
}

namespace {
std::pair<size_t, size_t> HeapLimitsForPhysicalMemory(
    uint64_t physical_memory) {
  std::unique_ptr<v8::ArrayBuffer::Allocator> array_buffer_allocator(
      v8::ArrayBuffer::Allocator::NewDefaultAllocator());
  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = array_buffer_allocator.get();
  create_params.constraints.ConfigureDefaults(physical_memory, 0);
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  Isolate* i_isolate = reinterpret_cast<Isolate*>(isolate);
  size_t max_old_generation_size = i_isolate->heap()->MaxOldGenerationSize();
  size_t young_generation_size = i_isolate->heap()->MaxSemiSpaceSize();
  isolate->Dispose();
  return std::make_pair(max_old_generation_size, young_generation_size);
}
}  // anonymous namespace

TEST_F(HeapTest, ExpectedGenerationLimitsForPhysicalMemory) {
  if (v8_flags.max_semi_space_size != 0) return;

  struct OldLimit {
    uint64_t physical_memory;
    // Max old generation allocation limit for 32-bit.
    uint64_t arch_32bit;
    uint64_t arch_64bit_android;
    // Max old generation allocation limit for 64-bit.
    uint64_t arch_64bit;
  };

  struct YoungLimit {
    uint64_t physical_memory;
    uint64_t scavenger;
    uint64_t scavenger_android;
  };

  static constexpr uint64_t kMB = static_cast<uint64_t>(MB);
  static constexpr uint64_t kGB = static_cast<uint64_t>(GB);

  // Expected young generation limits.
  std::vector<YoungLimit> young_limits = {
      {512 * kMB, 4 * kMB, 2 * kMB},   {1 * kGB, 8 * kMB, 2 * kMB},
      {1536 * kMB, 16 * kMB, 4 * kMB}, {2 * kGB, 16 * kMB, 4 * kMB},
      {3 * kGB, 32 * kMB, 8 * kMB},    {4 * kGB, 32 * kMB, 8 * kMB},
      {6 * kGB, 32 * kMB, 8 * kMB},    {8 * kGB - 1, 32 * kMB, 8 * kMB},
      {8 * kGB, 32 * kMB, 32 * kMB},   {15 * kGB - 1, 32 * kMB, 32 * kMB},
      {15 * kGB, 32 * kMB, 32 * kMB},  {16 * kGB, 32 * kMB, 32 * kMB},
      {32 * kGB, 32 * kMB, 32 * kMB},
  };

  // Expected old generation limits.
  std::vector<OldLimit> old_limits = {
      {512 * kMB, 256 * kMB, 256 * kMB, 256 * kMB},
      {1 * kGB, 256 * kMB, 256 * kMB, 512 * kMB},
      {1536 * kMB, 384 * kMB, 384 * kMB, 768 * kMB},
      {2 * kGB, 512 * kMB, 512 * kMB, 1 * kGB},
      {3 * kGB, 768 * kMB, 768 * kMB, 1536 * kMB},
      {4 * kGB, kGB, kGB, 2 * kGB},
      {6 * kGB, kGB, 1 * kGB + 512 * kMB, 3 * kGB},
      {8 * kGB - 1, kGB, 2 * kGB, 4 * kGB},
      {8 * kGB, kGB, 2 * kGB, 4 * kGB},
      {15 * kGB - 1, kGB, 3 * kGB + 768 * kMB, 4 * kGB},
      {15 * kGB, kGB, 3 * kGB + 768 * kMB, 4 * kGB},
      {16 * kGB, kGB, 4 * kGB, 4 * kGB},
      {32 * kGB, kGB, 4 * kGB, 4 * kGB},
  };

  EXPECT_EQ(young_limits.size(), old_limits.size());
  size_t last = 0;

  for (size_t i = 0; i < young_limits.size(); i++) {
    // Make sure that list is sorted by physical memory size.
    EXPECT_LT(last, young_limits[i].physical_memory);
    last = young_limits[i].physical_memory;

    // Make sure that same physical memory is tested for both old & young.
    EXPECT_EQ(young_limits[i].physical_memory, old_limits[i].physical_memory);
  }

  // There are no devices with < 1GB of RAM. We only test 512MB so we can show
  // that limits remain the same.
  EXPECT_EQ(512 * kMB, young_limits[0].physical_memory);
  EXPECT_EQ(1 * kGB, young_limits[1].physical_memory);

  for (size_t i = 0; i < old_limits.size(); i++) {
    const YoungLimit& young_limit = young_limits[i];
    const OldLimit& old_limit = old_limits[i];
    uint64_t physical_memory = old_limit.physical_memory;

#if defined(V8_TARGET_ARCH_32_BIT)
    const uint64_t expected_old = old_limit.arch_32bit;
#elif V8_OS_ANDROID
    const uint64_t expected_old = old_limit.arch_64bit_android;
#else
    const uint64_t expected_old = old_limit.arch_64bit;
#endif

#if V8_OS_ANDROID
    // Android enforces 8MB limit on semi-space size unless high-end android
    // mode is enabled.
    const uint64_t expected_young = young_limit.scavenger_android;
#else
    const uint64_t expected_young = young_limit.scavenger;
#endif

    auto [actual_old, actual_young] =
        HeapLimitsForPhysicalMemory(physical_memory);

    if (actual_old != expected_old || actual_young != expected_young) {
      printf("Error for physical memory size %dMB\n",
             static_cast<int>(physical_memory / kMB));
    }

    EXPECT_EQ(actual_old, expected_old);
    EXPECT_EQ(actual_young, expected_young);
  }
}

TEST_F(HeapTest, ASLR) {
#if V8_TARGET_ARCH_X64
#if V8_OS_DARWIN
  Heap* heap = i_isolate()->heap();
  std::set<void*> hints;
  for (int i = 0; i < 1000; i++) {
    hints.insert(heap->GetRandomMmapAddr());
  }
  if (hints.size() == 1) {
    EXPECT_TRUE((*hints.begin()) == nullptr);
    EXPECT_TRUE(i::GetRandomMmapAddr() == nullptr);
  } else {
    // It is unlikely that 1000 random samples will collide to less then 500
    // values.
    EXPECT_GT(hints.size(), 500u);
    const uintptr_t kRegionMask = 0xFFFFFFFFu;
    void* first = *hints.begin();
    for (void* hint : hints) {
      uintptr_t diff = reinterpret_cast<uintptr_t>(first) ^
                       reinterpret_cast<uintptr_t>(hint);
      EXPECT_LE(diff, kRegionMask);
    }
  }
#endif  // V8_OS_DARWIN
#endif  // V8_TARGET_ARCH_X64
}

TEST_F(HeapTest, ExternalLimitDefault) {
  Heap* heap = i_isolate()->heap();
  EXPECT_EQ(kExternalAllocationSoftLimit, heap->external_memory_soft_limit());
}

TEST_F(HeapTest, ExternalLimitStaysAboveDefaultForExplicitHandling) {
  v8::ExternalMemoryAccounter accounter;
  accounter.Increase(v8_isolate(), 10 * MB);
  accounter.Decrease(v8_isolate(), 10 * MB);
  Heap* heap = i_isolate()->heap();
  EXPECT_GE(heap->external_memory_soft_limit(), kExternalAllocationSoftLimit);
}

namespace {

constexpr size_t kLiveArrayBufferSize = 16 * MB;
constexpr size_t kDeadArrayBufferSize = 64 * MB;

// Allocates a live and a dead array buffer, then performs a full GC that leaves
// array buffer sweeping in progress. Returns false if array buffer sweeping
// already finished in the GC pause.
bool AllocateArrayBuffersAndCollectGarbage(v8::Isolate* isolate, Heap* heap,
                                           v8::Global<v8::ArrayBuffer>& live,
                                           uint64_t& external_memory_before) {
  {
    v8::HandleScope scope(isolate);
    live.Reset(isolate, v8::ArrayBuffer::New(isolate, kLiveArrayBufferSize));
    v8::Local<v8::ArrayBuffer> dead =
        v8::ArrayBuffer::New(isolate, kDeadArrayBufferSize);
    // The allocations may have started incremental marking. Finish it, and
    // the following sweeping, while `dead` is still alive.
    InvokeAtomicMajorGC(reinterpret_cast<Isolate*>(isolate));
    CHECK(!dead.IsEmpty());
    external_memory_before =
        heap->external_memory() - kLiveArrayBufferSize - kDeadArrayBufferSize;
  }
  // A single full GC in which `dead` dies.
  heap->CollectAllGarbage(GCFlag::kNoFlags, GarbageCollectionReason::kTesting);
  return heap->array_buffer_sweeper()->sweeping_in_progress();
}

}  // namespace

// External memory of dead array buffers is decremented in the GC pause based on
// marking, so that allocation limits computed in the pause don't account for
// it.
TEST_F(HeapTest, DeadArrayBufferBytesDecrementedInAtomicPause) {
  ManualGCScope manual_gc_scope(i_isolate());
  DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
  v8::Global<v8::ArrayBuffer> live;
  uint64_t external_memory_before;
  if (!AllocateArrayBuffersAndCollectGarbage(v8_isolate(), heap(), live,
                                             external_memory_before)) {
    GTEST_SKIP() << "Array buffer sweeping finished in the GC pause.";
  }

  EXPECT_EQ(external_memory_before + kLiveArrayBufferSize,
            heap()->limits()->external_memory_low_since_last_gc());
  EXPECT_EQ(external_memory_before + kLiveArrayBufferSize,
            heap()->external_memory());

  // Sweeping must not decrement the dead bytes again.
  heap()->EnsureSweepingCompleted(Heap::SweepingForcedFinalizationMode::kV8Only,
                                  CompleteSweepingReason::kTesting);
  EXPECT_EQ(external_memory_before + kLiveArrayBufferSize,
            heap()->external_memory());
  live.Reset();
}

TEST_F(HeapTest, DeadYoungArrayBufferBytesDecrementedInAtomicPause) {
  if (v8_flags.single_generation) return;
  ManualGCScope manual_gc_scope(i_isolate());
  DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
  constexpr size_t kYoungLiveSize = 8 * MB;
  constexpr size_t kYoungDeadSize = 16 * MB;
  const uint64_t external_memory_before = heap()->external_memory();
  v8::Global<v8::ArrayBuffer> live;
  {
    v8::HandleScope scope(v8_isolate());
    live.Reset(v8_isolate(),
               v8::ArrayBuffer::New(v8_isolate(), kYoungLiveSize));
    v8::Local<v8::ArrayBuffer> dead =
        v8::ArrayBuffer::New(v8_isolate(), kYoungDeadSize);
    CHECK(!dead.IsEmpty());
    EXPECT_EQ(external_memory_before + kYoungLiveSize + kYoungDeadSize,
              heap()->external_memory());
  }
  heap()->CollectGarbage(NEW_SPACE, GarbageCollectionReason::kTesting);
  if (!heap()->array_buffer_sweeper()->sweeping_in_progress()) {
    GTEST_SKIP() << "Array buffer sweeping finished in the GC pause.";
  }

  EXPECT_EQ(external_memory_before + kYoungLiveSize, heap()->external_memory());

  // Sweeping must not decrement the dead bytes again.
  heap()->EnsureSweepingCompleted(Heap::SweepingForcedFinalizationMode::kV8Only,
                                  CompleteSweepingReason::kTesting);
  EXPECT_EQ(external_memory_before + kYoungLiveSize, heap()->external_memory());
  live.Reset();
}

#ifdef V8_COMPRESS_POINTERS
TEST_F(HeapTest, HeapLayout) {
  // Produce some garbage.
  RunJS(
      "let ar = [];"
      "for (let i = 0; i < 100; i++) {"
      "  ar.push(Array(i));"
      "}"
      "ar.push(Array(32 * 1024 * 1024));");

  Address cage_base = i_isolate()->cage_base();
  EXPECT_TRUE(IsAligned(cage_base, size_t{4} * GB));

  Address code_cage_base = i_isolate()->code_cage_base();
  if (V8_EXTERNAL_CODE_SPACE_BOOL) {
    EXPECT_TRUE(IsAligned(code_cage_base, kMinExpectedOSPageSize));
  } else {
    EXPECT_TRUE(IsAligned(code_cage_base, size_t{4} * GB));
  }

#if V8_ENABLE_SANDBOX
  Address trusted_space_base =
      i_isolate()->isolate_group()->GetTrustedPtrComprCageBase();
  EXPECT_TRUE(IsAligned(trusted_space_base, size_t{4} * GB));
  base::AddressRegion trusted_reservation(trusted_space_base, size_t{4} * GB);
#endif

  // Check that all memory chunks belong this region.
  base::AddressRegion heap_reservation(cage_base, size_t{4} * GB);
  base::AddressRegion code_reservation(code_cage_base, size_t{4} * GB);

  SafepointScope scope(i_isolate(), kGlobalSafepointForSharedSpaceIsolate);
  OldGenerationMemoryChunkIterator iter(i_isolate()->heap());
  while (MutablePage* chunk = iter.next()) {
    Address address = chunk->ChunkAddress();
    size_t size = chunk->area_end() - address;
    AllocationSpace owner_id = chunk->owner_identity();
    if (V8_EXTERNAL_CODE_SPACE_BOOL && IsAnyCodeSpace(owner_id)) {
      EXPECT_TRUE(code_reservation.contains(address, size));
#if V8_ENABLE_SANDBOX
    } else if (IsAnyTrustedSpace(owner_id)) {
      EXPECT_TRUE(trusted_reservation.contains(address, size));
#endif
    } else {
      EXPECT_TRUE(heap_reservation.contains(address, size));
    }
  }
}
#endif  // V8_COMPRESS_POINTERS

namespace {
void ShrinkNewSpace(NewSpace* new_space) {
  new_space->heap()->ReduceNewSpaceSizeForTesting();
}
}  // namespace

TEST_F(HeapTest, GrowAndShrinkNewSpace) {
  if (v8_flags.single_generation) return;
  {
    ManualGCScope manual_gc_scope(i_isolate());
    // Avoid shrinking new space in GC epilogue. This can happen if allocation
    // throughput samples have been taken while executing the benchmark.
    v8_flags.predictable.Set(true);
    v8_flags.stress_concurrent_allocation.Set(false);  // For SimulateFullSpace.
  }
  NewSpace* new_space = heap()->new_space();

  if (heap()->MaxSemiSpaceSize() == heap()->InitialSemiSpaceSize()) {
    return;
  }

  // Make sure we're in a consistent state to start out.
  InvokeMajorGC();
  InvokeMajorGC();
  ShrinkNewSpace(new_space);

  // Explicitly growing should double the space capacity.
  size_t old_capacity, new_capacity;
  old_capacity = new_space->TotalCapacity();
  GrowNewSpaceToMaximumCapacity();
  new_capacity = new_space->TotalCapacity();

  old_capacity = new_space->TotalCapacity();
  {
    v8::HandleScope temporary_scope(v8_isolate());
    SimulateFullSpace(new_space);
  }
  new_capacity = new_space->TotalCapacity();
  CHECK_EQ(old_capacity, new_capacity);

  // Explicitly shrinking should not affect space capacity.
  old_capacity = new_space->TotalCapacity();
  ShrinkNewSpace(new_space);
  new_capacity = new_space->TotalCapacity();
  CHECK_EQ(old_capacity, new_capacity);

  // Let the scavenger empty the new space.
  EmptyNewSpaceUsingGC();
  CHECK_LE(new_space->Size(), old_capacity);

  // Explicitly shrinking should halve the space capacity.
  old_capacity = new_space->TotalCapacity();
  ShrinkNewSpace(new_space);
  new_capacity = new_space->TotalCapacity();
  CHECK_EQ(new_capacity, new_space->MinimumCapacity());

  // Consecutive shrinking should not affect space capacity.
  old_capacity = new_space->TotalCapacity();
  ShrinkNewSpace(new_space);
  ShrinkNewSpace(new_space);
  ShrinkNewSpace(new_space);
  new_capacity = new_space->TotalCapacity();
  CHECK_EQ(old_capacity, new_capacity);
}

TEST_F(HeapTest, CollectingAllAvailableGarbageShrinksNewSpace) {
  if (v8_flags.single_generation) return;
  v8_flags.stress_concurrent_allocation.Set(false);  // For SimulateFullSpace.
  if (heap()->MaxSemiSpaceSize() == heap()->InitialSemiSpaceSize()) {
    return;
  }

  v8::Isolate* iso = v8_isolate();
  v8::HandleScope scope(iso);
  NewSpace* new_space = heap()->new_space();
  GrowNewSpaceToMaximumCapacity();
  {
    v8::HandleScope temporary_scope(iso);
    SimulateFullSpace(new_space);
  }
  InvokeMemoryReducingMajorGCs();
  CHECK_EQ(new_space->TotalCapacity(), new_space->MinimumCapacity());
}

// Test that HAllocateObject will always return an object in new-space.
TEST_F(HeapTest, OptimizedAllocationAlwaysInNewSpace) {
  if (v8_flags.single_generation) return;
  v8_flags.allow_natives_syntax.Set(true);
  v8_flags.stress_concurrent_allocation.Set(false);  // For SimulateFullSpace.
  if (!isolate()->use_optimizer()) return;
  if (v8_flags.gc_global || v8_flags.stress_compaction ||
      v8_flags.stress_incremental_marking) {
    return;
  }
  v8::Isolate* iso = v8_isolate();
  ManualGCScope manual_gc_scope(isolate());
  v8::HandleScope scope(iso);
  v8::Local<v8::Context> ctx = iso->GetCurrentContext();
  SimulateFullSpace(heap()->new_space());
  AlwaysAllocateScopeForTesting always_allocate(heap());
  v8::Local<v8::Value> res = WithIsolateScopeMixin::RunJS(
      "function c(x) {"
      "  this.x = x;"
      "  for (var i = 0; i < 32; i++) {"
      "    this['x' + i] = x;"
      "  }"
      "}"
      "function f(x) { return new c(x); };"
      "%PrepareFunctionForOptimization(f);"
      "f(1); f(2); f(3);"
      "%OptimizeFunctionOnNextCall(f);"
      "f(4);");

  CHECK_EQ(4, res.As<v8::Object>()
                  ->GetRealNamedProperty(ctx, NewString("x"))
                  .ToLocalChecked()
                  ->Int32Value(ctx)
                  .FromJust());

  i::DirectHandle<JSReceiver> o =
      v8::Utils::OpenDirectHandle(*v8::Local<v8::Object>::Cast(res));

  CHECK(HeapLayout::InYoungGeneration(*o));
}

namespace {
template <RememberedSetType direction>
static size_t GetRememberedSetSize(Isolate* isolate, Tagged<HeapObject> obj) {
  size_t count = 0;
  auto chunk = MutablePage::FromHeapObject(isolate, obj);
  RememberedSet<direction>::Iterate(
      chunk,
      [&count](MaybeObjectSlot slot) {
        count++;
        return KEEP_SLOT;
      },
      SlotSet::KEEP_EMPTY_BUCKETS);
  return count;
}
}  // namespace

TEST_F(HeapTest, RememberedSet_InsertOnPromotingObjectToOld) {
  if (v8_flags.single_generation || v8_flags.stress_incremental_marking ||
      v8_flags.scavenger_chaos_mode) {
    return;
  }
  v8_flags.stress_concurrent_allocation.Set(false);  // For SealCurrentObjects.
  v8_flags.scavenger_precise_object_pinning.Set(false);
  ManualGCScope manual_gc_scope(isolate());
  Factory* factory = isolate()->factory();
  Heap* heap = isolate()->heap();
  SealCurrentObjects();
  HandleScope handle_scope(isolate());

  // Create a young object and age it one generation inside the new space.
  IndirectHandle<FixedArray> arr = factory->NewFixedArray(1);
  InvokeMinorGC();
  CHECK(HeapLayout::InYoungGeneration(*arr));

  // Add into 'arr' a reference to an object one generation younger.
  {
    HandleScope scope_inner(isolate());
    DirectHandle<Object> number = factory->NewHeapNumber(42);
    arr->set(0, *number);
  }

  // Promote 'arr' into old, its element is still in new, the old to new
  // refs are inserted into the remembered sets during GC.
  {
    // CSS prevents promoting objects to old space.
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap);
    InvokeMinorGC();
  }
  heap->EnsureSweepingCompleted(Heap::SweepingForcedFinalizationMode::kV8Only,
                                CompleteSweepingReason::kTesting);

  EXPECT_TRUE(heap->InOldSpace(*arr));
  EXPECT_TRUE(HeapLayout::InYoungGeneration(arr->get(0)));
  EXPECT_EQ(1u, GetRememberedSetSize<OLD_TO_NEW>(isolate(), *arr));
}

namespace {
Handle<JSFunction> GetFunctionByName(Isolate* isolate, const char* name) {
  DirectHandle<String> str = isolate->factory()->InternalizeUtf8String(name);
  Handle<Object> obj =
      Object::GetProperty(isolate, isolate->global_object(), str)
          .ToHandleChecked();
  return Cast<JSFunction>(obj);
}
}  // namespace

TEST_F(HeapTest, NewSpaceGrowsDuringFullGCIncrementalMarking) {
  if (!v8_flags.incremental_marking) return;
  if (v8_flags.single_generation) return;
  ManualGCScope manual_gc_scope(isolate());

  HandleScope handle_scope(isolate());
  Heap* heap = isolate()->heap();

  // 1. Record gc_count and epoch.
  auto gc_count = heap->gc_count();
  auto last_epoch = heap->tracer()->CurrentEpoch();
  // 2. Fill the new space with FixedArrays.
  std::vector<Handle<FixedArray>> arrays;
  SimulateFullSpace(heap->new_space(), &arrays);
  EXPECT_EQ(0u, heap->new_space()->Available());
  AllocationResult failed_allocation = heap->allocator()->AllocateRaw(
      2 * kTaggedSize, AllocationType::kYoung, AllocationOrigin::kRuntime);
  EXPECT_TRUE(failed_allocation.IsFailure());
  // 3. Start incremental marking.
  IncrementalMarking* marking = heap->incremental_marking();
  EXPECT_TRUE(marking->IsStopped());
  {
    SafepointScope scope(isolate(), kGlobalSafepointForSharedSpaceIsolate);
    heap->tracer()->StartCycle(GarbageCollector::MARK_COMPACTOR,
                               GarbageCollectionReason::kTesting, "tesing",
                               GCTracer::MarkingType::kIncremental);
    marking->Start(GarbageCollectionReason::kTesting, "testing");
  }
  // 4. Allocate in new space.
  AllocationResult allocation = heap->allocator()->AllocateRaw(
      2 * kTaggedSize, AllocationType::kYoung, AllocationOrigin::kRuntime);
  EXPECT_FALSE(allocation.IsFailure());
  // 5. Allocation should succeed without triggering a GC.
  EXPECT_EQ(gc_count, heap->gc_count());
  EXPECT_EQ(last_epoch + 1, heap->tracer()->CurrentEpoch());
}

#ifdef V8_ENABLE_ALLOCATION_TIMEOUT
namespace {
struct RandomGCIntervalTestSetter {
  RandomGCIntervalTestSetter() {
    static constexpr int kInterval = 87;
    v8_flags.random_gc_interval.Set(kInterval);
  }
  ~RandomGCIntervalTestSetter() { v8_flags.random_gc_interval.Set(0); }
};

struct HeapTestWithRandomGCInterval : RandomGCIntervalTestSetter, HeapTest {};
}  // namespace

TEST_F(HeapTestWithRandomGCInterval, AllocationTimeout) {
  if (v8_flags.stress_incremental_marking) return;
  if (v8_flags.stress_concurrent_allocation) return;

  auto* allocator = heap()->allocator();

  // Invoke major GC to cause the timeout to be updated.
  InvokeMajorGC();
  const int initial_allocation_timeout =
      allocator->get_allocation_timeout_for_testing().value_or(0);
  ASSERT_GT(initial_allocation_timeout, 0);

  for (int i = 0; i < initial_allocation_timeout - 1; ++i) {
    AllocationResult allocation = allocator->AllocateRaw(
        2 * kTaggedSize, AllocationType::kYoung, AllocationOrigin::kRuntime);
    EXPECT_FALSE(allocation.IsFailure());
  }

  // The last allocation must fail.
  AllocationResult allocation = allocator->AllocateRaw(
      2 * kTaggedSize, AllocationType::kYoung, AllocationOrigin::kRuntime);
  EXPECT_TRUE(allocation.IsFailure());
}
#endif  // V8_ENABLE_ALLOCATION_TIMEOUT

namespace {
struct CompactionDisabler {
  CompactionDisabler() : was_enabled_(v8_flags.compact) {
    v8_flags.compact.Set(false);
  }
  ~CompactionDisabler() {
    if (was_enabled_) {
      v8_flags.compact.Set(true);
    }
  }
  const bool was_enabled_;
};
}  // namespace

TEST_F(HeapTest, BlackAllocatedPages) {
  if (!v8_flags.incremental_marking) return;

  // Disable compaction to test that the FreeListCategories of black allocated
  // pages are not reset.
  CompactionDisabler disable_compaction;

  Isolate* iso = isolate();
  ManualGCScope manual_gc_scope(iso);

  auto in_free_list = [](NormalPage* page, Address address) {
    bool found = false;
    page->ForAllFreeListCategories(
        [address, &found](FreeListCategory* category) {
          category->IterateNodesForTesting(
              [address, &found](Tagged<FreeSpace> node) {
                if (!found) found = node.address() == address;
              });
        });
    return found;
  };

  Heap* heap = iso->heap();
  SimulateFullSpace(heap->old_space());

  // Allocate an object on a new page.
  HandleScope scope(iso);
  DirectHandle<FixedArray> arr =
      iso->factory()->NewFixedArray(1, AllocationType::kOld);
  Address next = arr->address() + arr->Size();

  // Assert that the next address is in the lab.
  const Address lab_top = heap->allocator()->old_space_allocator()->top();
  ASSERT_EQ(lab_top, next);

  auto* page = NormalPage::FromAddress(next);
  const size_t wasted_before_incremental_marking_start = page->wasted_memory();

  heap->StartIncrementalMarking(GCFlag::kNoFlags,
                                GarbageCollectionReason::kTesting,
                                GCCallbackFlags::kNoGCCallbackFlags);

  // Expect the free-space object is created.
  auto freed = HeapObject::FromAddress(next);
  EXPECT_TRUE(IsFreeSpaceOrFiller(freed));

  // The free-space object must be accounted as wasted.
  EXPECT_EQ(wasted_before_incremental_marking_start + freed->Size(),
            page->wasted_memory());

  // Check that the free-space object is not in freelist.
  EXPECT_FALSE(in_free_list(page, next));

  // The page allocated before incremental marking is not black.
  EXPECT_FALSE(page->is_black_allocated());

  // Allocate a new object on a BLACK_ALLOCATED page.
  arr = iso->factory()->NewFixedArray(1, AllocationType::kOld);
  next = arr->address() + arr->Size();

  // Expect the page to be black.
  page = NormalPage::FromHeapObject(*arr);
  EXPECT_TRUE(page->is_black_allocated());

  // Invoke GC.
  InvokeMajorGC();

  // The page is not black now.
  EXPECT_FALSE(page->is_black_allocated());
  // After the GC the next free-space object must be in freelist.
  EXPECT_TRUE(in_free_list(page, next));
}

TEST_F(HeapTest, ContainsSlow) {
  Isolate* iso = isolate();
  ManualGCScope manual_gc_scope(iso);

  Heap* heap = iso->heap();
  SimulateFullSpace(heap->old_space());

  // Allocate an object on a new page.
  HandleScope scope(iso);
  DirectHandle<FixedArray> arr =
      iso->factory()->NewFixedArray(1, AllocationType::kOld);
  EXPECT_TRUE(heap->old_space()->ContainsSlow(arr->address()));
  CHECK(heap->old_space()->ContainsSlow(
      MemoryChunk::FromAddress(arr->address())->address()));
  EXPECT_FALSE(heap->old_space()->ContainsSlow(0));

  DirectHandle<FixedArray> large_arr = iso->factory()->NewFixedArray(
      kMaxRegularHeapObjectSize + 1, AllocationType::kOld);
  EXPECT_TRUE(heap->lo_space()->ContainsSlow(large_arr->address()));
  CHECK(heap->lo_space()->ContainsSlow(
      MemoryChunk::FromAddress(large_arr->address())->address()));
  EXPECT_FALSE(heap->lo_space()->ContainsSlow(0));
}

TEST_F(HeapTest, ReadOnlySpaceContainsSlowRejectsAddressPastAreaEnd) {
  // After ShrinkToHighWaterMark, memory past area_end is decommitted,
  // so reporting it as "contained" simply because it's within the chunk
  // can be incorrect and lead to crashes when callers dereference it.
  Heap* heap = isolate()->heap();
  ReadOnlySpace* ro_space = heap->read_only_space();
  const auto& pages = ro_space->pages();
  EXPECT_FALSE(pages.empty());

  for (ReadOnlyPage* page : pages) {
    Address area_start = page->area_start();
    Address area_end = page->area_end();
    Address chunk_end = page->ChunkAddress() + kRegularPageSize;

    // Addresses within the committed area must be reported as contained.
    EXPECT_TRUE(ro_space->ContainsSlow(area_start));
    EXPECT_TRUE(ro_space->ContainsSlow(area_end - 1));

    // Addresses past area_end but still within the original chunk range must
    // NOT be reported as contained — that memory may be decommitted.
    if (area_end < chunk_end) {
      EXPECT_FALSE(ro_space->ContainsSlow(area_end));
      EXPECT_FALSE(ro_space->ContainsSlow(chunk_end - 1));
    }
  }
}

TEST_F(
    HeapTest,
    ConservativePinningScavengerDoesntMoveObjectReachableFromStackNoPromotion) {
  if (v8_flags.single_generation) return;
  if (v8_flags.scavenger_chaos_mode) return;
  v8_flags.scavenger_conservative_object_pinning.Set(true);
  v8_flags.scavenger_precise_object_pinning.Set(false);
  v8_flags.scavenger_promote_quarantined_pages.Set(false);
  ManualGCScope manual_gc_scope(isolate());

  IndirectHandle<HeapObject> number =
      isolate()->factory()->NewHeapNumber<AllocationType::kYoung>(42);

  // The conservative stack visitor will find this on the stack, so `number`
  // will not move during GCs with stack.
  Address number_address = number->address();

  EXPECT_TRUE(HeapLayout::InYoungGeneration(*number));

  for (int i = 0; i < 10; i++) {
    InvokeMinorGC();
    EXPECT_TRUE(HeapLayout::InYoungGeneration(*number));
    EXPECT_EQ(number_address, number->address());
  }

  // `number` is already in the intermediate generation. A stackless GC should
  // now evacuate the object to the old generation.
  {
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(
        isolate()->heap());
    InvokeMinorGC();
  }
  EXPECT_FALSE(HeapLayout::InYoungGeneration(*number));
  EXPECT_NE(number_address, number->address());
}

TEST_F(HeapTest,
       ConservativePinningScavengerDoesntMoveObjectReachableFromStack) {
  if (v8_flags.single_generation) return;
  v8_flags.scavenger_conservative_object_pinning.Set(true);
  v8_flags.scavenger_precise_object_pinning.Set(false);
  v8_flags.scavenger_promote_quarantined_pages.Set(true);
  ManualGCScope manual_gc_scope(isolate());

  IndirectHandle<HeapObject> number =
      isolate()->factory()->NewHeapNumber<AllocationType::kYoung>(42);

  // The conservative stack visitor will find this on the stack, so `number`
  // will not move during a GC with stack.
  Address number_address = number->address();

  EXPECT_TRUE(HeapLayout::InYoungGeneration(*number));

  InvokeMinorGC();
  EXPECT_TRUE(HeapLayout::InYoungGeneration(*number));
  EXPECT_EQ(number_address, number->address());

  // `number` is already in the intermediate generation. Another GC should
  // now promote the page to the old generation, again not moving the object.
  InvokeMinorGC();
  EXPECT_FALSE(HeapLayout::InYoungGeneration(*number));
  EXPECT_EQ(number_address, number->address());
}

TEST_F(HeapTest, ConservativePinningScavengerObjectWithSelfReference) {
  if (v8_flags.single_generation) return;
  v8_flags.scavenger_conservative_object_pinning.Set(true);
  ManualGCScope manual_gc_scope(isolate());

  static constexpr int kArraySize = 10;
  DirectHandle<FixedArray> array =
      isolate()->factory()->NewFixedArray(kArraySize, AllocationType::kYoung);
  EXPECT_TRUE(HeapLayout::InYoungGeneration(*array));

  for (int i = 0; i < kArraySize; i++) {
    array->set(i, *array);
  }

  InvokeMinorGC();
}

TEST_F(HeapTest,
       PrecisePinningScavengerDoesntMoveObjectReachableFromHandlesNoPromotion) {
  if (v8_flags.single_generation) return;
  v8_flags.scavenger_precise_object_pinning.Set(true);
  v8_flags.scavenger_conservative_object_pinning.Set(false);
  v8_flags.scavenger_promote_quarantined_pages.Set(false);
  ManualGCScope manual_gc_scope(isolate());

  v8::HandleScope handle_scope(v8_isolate());
  IndirectHandle<HeapObject> number =
      isolate()->factory()->NewHeapNumber<AllocationType::kYoung>(42);

  Address number_address = number->address();

  EXPECT_TRUE(HeapLayout::InYoungGeneration(*number));

  for (int i = 0; i < 10; i++) {
    InvokeMinorGC();
    EXPECT_TRUE(HeapLayout::InYoungGeneration(*number));
    EXPECT_EQ(number_address, number->address());
  }
}

TEST_F(HeapTest, PrecisePinningScavengerDoesntMoveObjectReachableFromHandles) {
  if (v8_flags.single_generation) return;
  v8_flags.scavenger_precise_object_pinning.Set(true);
  v8_flags.scavenger_conservative_object_pinning.Set(false);
  v8_flags.scavenger_promote_quarantined_pages.Set(true);
  ManualGCScope manual_gc_scope(isolate());

  v8::HandleScope handle_scope(v8_isolate());
  IndirectHandle<HeapObject> number =
      isolate()->factory()->NewHeapNumber<AllocationType::kYoung>(42);

  Address number_address = number->address();

  EXPECT_TRUE(HeapLayout::InYoungGeneration(*number));

  InvokeMinorGC();
  EXPECT_TRUE(HeapLayout::InYoungGeneration(*number));
  EXPECT_EQ(number_address, number->address());

  // `number` is already in the intermediate generation. Another GC should
  // now move it to old gen.
  InvokeMinorGC();
  EXPECT_FALSE(HeapLayout::InYoungGeneration(*number));
  EXPECT_EQ(number_address, number->address());
}

TEST_F(HeapTest,
       PrecisePinningFullGCDoesntMoveYoungObjectReachableFromHandles) {
  if (v8_flags.single_generation) return;
  v8_flags.precise_object_pinning.Set(true);
  FlagList::EnforceFlagImplications();
  ManualGCScope manual_gc_scope(isolate());

  v8::HandleScope handle_scope(v8_isolate());
  IndirectHandle<HeapObject> number =
      isolate()->factory()->NewHeapNumber<AllocationType::kYoung>(42);

  Address number_address = number->address();

  EXPECT_TRUE(HeapLayout::InYoungGeneration(*number));
  InvokeMajorGC();
  EXPECT_FALSE(HeapLayout::InYoungGeneration(*number));

  EXPECT_EQ(number_address, number->address());
}

TEST_F(HeapTest, PrecisePinningFullGCDoesntMoveOldObjectReachableFromHandles) {
  v8_flags.precise_object_pinning.Set(true);
  FlagList::EnforceFlagImplications();
  ManualGCScope manual_gc_scope(isolate());
  ManualEvacuationCandidatesSelectionScope
      manual_evacuation_candidate_selection_scope(manual_gc_scope);

  SimulateFullSpace(isolate()->heap()->old_space());

  v8::HandleScope handle_scope(v8_isolate());
  IndirectHandle<HeapObject> number =
      isolate()->factory()->NewHeapNumber<AllocationType::kOld>(42);

  EXPECT_FALSE(HeapLayout::InYoungGeneration(*number));

  Address number_address = number->address();

  MutablePage::FromHeapObject(isolate(), *number)
      ->set_forced_evacuation_candidate_for_testing(true);

  InvokeMajorGC();

  EXPECT_EQ(number_address, number->address());
}

TEST_F(
    HeapTest,
    ConservativePinningScopeScavengeDoesntMoveObjectReachableFromStackNoPromotion) {  // NOLINT(whitespace/line_length)
  if (v8_flags.single_generation) return;
  v8_flags.scavenger_conservative_object_pinning.Set(false);
  v8_flags.scavenger_precise_object_pinning.Set(false);
  v8_flags.scavenger_promote_quarantined_pages.Set(false);
  ManualGCScope manual_gc_scope(isolate());

  ConservativePinningScope conservative_pinning_scope(isolate()->heap());

  IndirectHandle<HeapObject> number =
      isolate()->factory()->NewHeapNumber<AllocationType::kYoung>(42);

  // The conservative stack visitor will find this on the stack, so `number`
  // will not move during GCs with stack.
  Address number_address = number->address();

  EXPECT_TRUE(HeapLayout::InYoungGeneration(*number));

  for (int i = 0; i < 10; i++) {
    InvokeMinorGC();
    EXPECT_TRUE(HeapLayout::InYoungGeneration(*number));
    EXPECT_EQ(number_address, number->address());
  }
}

TEST_F(HeapTest,
       ConservativePinningScopeScavengeDoesntMoveObjectReachableFromStack) {
  if (v8_flags.single_generation) return;
  v8_flags.scavenger_conservative_object_pinning.Set(false);
  v8_flags.scavenger_precise_object_pinning.Set(false);
  v8_flags.scavenger_promote_quarantined_pages.Set(true);
  ManualGCScope manual_gc_scope(isolate());

  ConservativePinningScope conservative_pinning_scope(isolate()->heap());

  IndirectHandle<HeapObject> number =
      isolate()->factory()->NewHeapNumber<AllocationType::kYoung>(42);

  // The conservative stack visitor will find this on the stack, so `number`
  // will not move during a GC with stack.
  Address number_address = number->address();

  EXPECT_TRUE(HeapLayout::InYoungGeneration(*number));

  InvokeMinorGC();
  EXPECT_TRUE(HeapLayout::InYoungGeneration(*number));
  EXPECT_EQ(number_address, number->address());

  // `number` is already in the intermediate generation. Another GC should
  // now promote the page to the old generation, again not moving the object.
  InvokeMinorGC();
  EXPECT_FALSE(HeapLayout::InYoungGeneration(*number));
  EXPECT_EQ(number_address, number->address());
}

TEST_F(HeapTest,
       ConservativePinningScopeMarkCompactDoesntMoveObjectReachableFromStack) {
  v8_flags.compact_with_stack.Set(true);
  ManualGCScope manual_gc_scope(isolate());
  ManualEvacuationCandidatesSelectionScope
      manual_evacuation_candidate_selection_scope(manual_gc_scope);

  SimulateFullSpace(isolate()->heap()->old_space());

  ConservativePinningScope conservative_pinning_scope(isolate()->heap());

  IndirectHandle<HeapObject> number =
      isolate()->factory()->NewHeapNumber<AllocationType::kOld>(42);

  // The conservative stack visitor will find this on the stack, so `number`
  // will not move during a GC with stack.
  Address number_address = number->address();

  for (int i = 0; i < 10; i++) {
    MutablePage::FromHeapObject(isolate(), *number)
        ->set_forced_evacuation_candidate_for_testing(true);
    InvokeMajorGC();
    EXPECT_EQ(number_address, number->address());
  }
}

TEST_F(HeapTest, ScavengerDoesntStrongifyWeakGlobals) {
  if (v8_flags.single_generation) return;
  v8_flags.scavenger_conservative_object_pinning.Set(false);
  v8_flags.scavenger_precise_object_pinning.Set(false);
  ManualGCScope manual_gc_scope(isolate());
  Factory* factory = isolate()->factory();
  v8::Isolate* iso = v8_isolate();

  // Make sure weak Globals are not strongified by Scavenger. If this ever
  // changes the CHECK in this block should fail.
  v8::Global<v8::String> global;
  {
    v8::HandleScope handle_scope(iso);
    IndirectHandle<String> str =
        factory->NewStringFromStaticChars("should be reclaimed");
    global.Reset(iso, Utils::ToLocal(str));
    global.SetWeak();
  }
  EXPECT_FALSE(global.IsEmpty());
  InvokeMinorGC();
  EXPECT_TRUE(global.IsEmpty());
}

namespace {
template <typename GCCallback>
void ConservativePinningScopeScavengeRetainsObjectReachableFromStack(
    HeapTest* test, AllocationType allocation_type, GCCallback gc_callback) {
  v8_flags.scavenger_conservative_object_pinning.Set(false);
  v8_flags.scavenger_precise_object_pinning.Set(false);
  v8_flags.scavenger_promote_quarantined_pages.Set(false);
  ManualGCScope manual_gc_scope(test->isolate());
  Factory* factory = test->isolate()->factory();
  v8::Isolate* iso = test->v8_isolate();

  ConservativePinningScope conservative_pinning_scope(test->isolate()->heap());

  // The conservative stack visitor will find this on the stack, so `object`
  // will not move during GCs with stack.
  Tagged<String> object;
  // Use a `Global` to check whether `object` is actually retained. There should
  // be no other references to it.
  v8::Global<v8::String> global;
  {
    v8::HandleScope handle_scope(iso);
    IndirectHandle<String> str =
        factory->NewStringFromStaticChars("test", allocation_type);
    // Set a weak Global reference to `str` to check that it isn't reclaimed.
    // Scavenger should not strongify weak Globals.
    global.Reset(iso, Utils::ToLocal(str));
    global.SetWeak();
    object = *str;
  }

  EXPECT_FALSE(global.IsEmpty());
  EXPECT_TRUE(global.IsWeak());
  gc_callback(object);
  EXPECT_TRUE(global.IsWeak());
  EXPECT_FALSE(global.IsEmpty());
  // Make sure `object` isn't optimized away.
  EXPECT_EQ(*Utils::OpenDirectHandle(*global.Get(iso)), object);
}
}  // namespace

TEST_F(HeapTest,
       ConservativePinningScopeScavengeRetainsObjectReachableFromStack) {
  if (v8_flags.single_generation) return;
  ConservativePinningScopeScavengeRetainsObjectReachableFromStack(
      this, AllocationType::kYoung, [this](Tagged<String> object) {
        EXPECT_TRUE(HeapLayout::InYoungGeneration(object));
        InvokeMinorGC();
        EXPECT_TRUE(HeapLayout::InYoungGeneration(object));
      });
}

TEST_F(HeapTest,
       ConservativePinningScopeMarkCompactRetainsObjectReachableFromStack) {
  ConservativePinningScopeScavengeRetainsObjectReachableFromStack(
      this, AllocationType::kOld,
      [this](Tagged<String> object) { InvokeMajorGC(); });
}

TEST_F(HeapTest, ReportStatsAsCrashKeys) {
  CrashKeyStore crash_key_store;

  HeapStats stats;
  auto next_value = [value = size_t{1}]() mutable { return value++; };
  stats.ro_space_size = ByteSize(static_cast<size_t>(KB));
  stats.ro_space_capacity = ByteSize(static_cast<size_t>(MB));
  stats.new_space_size = ByteSize(static_cast<size_t>(GB));
  stats.new_space_capacity = ByteSize(next_value());
  stats.old_space_size = ByteSize(next_value());
  stats.old_space_capacity = ByteSize(next_value());
  stats.code_space_size = ByteSize(next_value());
  stats.code_space_capacity = ByteSize(next_value());
  stats.map_space_size = ByteSize(next_value());
  stats.map_space_capacity = ByteSize(next_value());
  stats.lo_space_size = ByteSize(next_value());
  stats.code_lo_space_size = ByteSize(next_value());
  stats.global_handle_count = next_value();
  stats.weak_global_handle_count = next_value();
  stats.pending_global_handle_count = next_value();
  stats.near_death_global_handle_count = next_value();
  stats.free_global_handle_count = next_value();
  stats.memory_allocator_size = ByteSize(next_value());
  stats.memory_allocator_capacity = ByteSize(next_value());
  stats.malloced_memory = ByteSize(next_value());
  stats.malloced_peak_memory = ByteSize(next_value());
  stats.max_old_generation_size = ByteSize(next_value());
  stats.isolate_count = next_value();
  stats.native_context_count = next_value();
  stats.is_main_isolate = true;
  stats.last_os_error = next_value();

  stats.main_cage.start = HexAddress(0x1000);
  stats.main_cage.size = ByteSize(next_value());
  stats.main_cage.free_size = ByteSize(next_value());
  stats.main_cage.largest_free_region = ByteSize(next_value());
  stats.main_cage.last_allocation_status =
      base::BoundedPageAllocator::AllocationStatus::kSuccess;

  stats.trusted_cage.start = HexAddress(0x2000);
  stats.trusted_cage.size = ByteSize(next_value());
  stats.trusted_cage.free_size = ByteSize(next_value());
  stats.trusted_cage.largest_free_region = ByteSize(next_value());
  stats.trusted_cage.last_allocation_status =
      base::BoundedPageAllocator::AllocationStatus::kFailedToCommit;

  stats.code_cage.start = HexAddress(0x3000);
  stats.code_cage.size = ByteSize(next_value());
  stats.code_cage.free_size = ByteSize(next_value());
  stats.code_cage.largest_free_region = ByteSize(next_value());
  stats.code_cage.last_allocation_status =
      base::BoundedPageAllocator::AllocationStatus::kRanOutOfReservation;

  constexpr char kMessages[] = "Last GC: minor; reason: testing";
  std::strncpy(stats.last_few_messages, kMessages,
               sizeof(stats.last_few_messages) - 1);
  stats.last_few_messages[sizeof(stats.last_few_messages) - 1] = '\0';

  Heap::ReportStatsAsCrashKeys(stats);
  auto remaining_keys = crash_key_store.KeyNames();

  auto formatted_size = [](ByteSize size) {
    const size_t bytes = size.value();

    if (bytes >= MB) {
      return absl::StrFormat("%.2fMB", static_cast<double>(bytes) / MB);
    } else if (bytes >= KB) {
      return absl::StrFormat("%.2fKB", static_cast<double>(bytes) / KB);
    } else {
      return absl::StrFormat("%zuB", bytes);
    }
  };

  const std::vector<std::pair<std::string, ByteSize>>
      expected_byte_size_fields = {
          {"v8-oom-ro-space-size", stats.ro_space_size},
          {"v8-oom-ro-space-capacity", stats.ro_space_capacity},
          {"v8-oom-new-space-size", stats.new_space_size},
          {"v8-oom-new-space-capacity", stats.new_space_capacity},
          {"v8-oom-old-space-size", stats.old_space_size},
          {"v8-oom-old-space-capacity", stats.old_space_capacity},
          {"v8-oom-code-space-size", stats.code_space_size},
          {"v8-oom-code-space-capacity", stats.code_space_capacity},
          {"v8-oom-map-space-size", stats.map_space_size},
          {"v8-oom-map-space-capacity", stats.map_space_capacity},
          {"v8-oom-lo-space-size", stats.lo_space_size},
          {"v8-oom-code-lo-space-size", stats.code_lo_space_size},
          {"v8-oom-memory-allocator-size", stats.memory_allocator_size},
          {"v8-oom-memory-allocator-capacity", stats.memory_allocator_capacity},
          {"v8-oom-malloced-memory", stats.malloced_memory},
          {"v8-oom-malloced-peak-memory", stats.malloced_peak_memory},
          {"v8-oom-max-old-generation-size", stats.max_old_generation_size},
      };

  for (const auto& [key, value] : expected_byte_size_fields) {
    EXPECT_TRUE(crash_key_store.HasKey(key)) << key;
    EXPECT_EQ(formatted_size(value), crash_key_store.ValueForKey(key)) << key;
    remaining_keys.erase(key);
  }

  EXPECT_EQ("1.00KB", crash_key_store.ValueForKey("v8-oom-ro-space-size"));
  EXPECT_EQ("1.00MB", crash_key_store.ValueForKey("v8-oom-ro-space-capacity"));
  EXPECT_EQ("1024.00MB", crash_key_store.ValueForKey("v8-oom-new-space-size"));

  const std::vector<std::pair<std::string, size_t>> expected_size_fields = {
      {"v8-oom-global-handle-count", stats.global_handle_count},
      {"v8-oom-weak-global-handle-count", stats.weak_global_handle_count},
      {"v8-oom-pending-global-handle-count", stats.pending_global_handle_count},
      {"v8-oom-near-death-global-handle-count",
       stats.near_death_global_handle_count},
      {"v8-oom-free-global-handle-count", stats.free_global_handle_count},
      {"v8-oom-isolate-count", stats.isolate_count},
      {"v8-oom-native-context-count", stats.native_context_count},
      {"v8-oom-last-os-error", stats.last_os_error},
  };

  for (const auto& [key, value] : expected_size_fields) {
    EXPECT_TRUE(crash_key_store.HasKey(key)) << key;
    EXPECT_EQ(std::to_string(value), crash_key_store.ValueForKey(key)) << key;
    remaining_keys.erase(key);
  }

  const std::vector<std::pair<std::string, ByteSize>> expected_cage_fields = {
      {"v8-oom-main-cage-size", stats.main_cage.size},
      {"v8-oom-main-cage-free-size", stats.main_cage.free_size},
      {"v8-oom-main-cage-largest-free-region",
       stats.main_cage.largest_free_region},
      {"v8-oom-trusted-cage-size", stats.trusted_cage.size},
      {"v8-oom-trusted-cage-free-size", stats.trusted_cage.free_size},
      {"v8-oom-trusted-cage-largest-free-region",
       stats.trusted_cage.largest_free_region},
      {"v8-oom-code-cage-size", stats.code_cage.size},
      {"v8-oom-code-cage-free-size", stats.code_cage.free_size},
      {"v8-oom-code-cage-largest-free-region",
       stats.code_cage.largest_free_region},
  };

  for (const auto& [key, value] : expected_cage_fields) {
    EXPECT_TRUE(crash_key_store.HasKey(key)) << key;
    EXPECT_EQ(formatted_size(value), crash_key_store.ValueForKey(key)) << key;
    remaining_keys.erase(key);
  }

  std::vector<std::pair<std::string, std::string>> expected_string_fields = {
      {"v8-oom-main-cage-start", "0x1000"},
      {"v8-oom-trusted-cage-start", "0x2000"},
      {"v8-oom-code-cage-start", "0x3000"},
      {"v8-oom-is-main-isolate", "true"},
      {"v8-oom-last-few-messages", kMessages},
      {"v8-oom-main-cage-last-alloc-status",
       base::ToString(stats.main_cage.last_allocation_status)},
      {"v8-oom-trusted-cage-last-alloc-status",
       base::ToString(stats.trusted_cage.last_allocation_status)},
      {"v8-oom-code-cage-last-alloc-status",
       base::ToString(stats.code_cage.last_allocation_status)},
  };

  for (const auto& [key, expected] : expected_string_fields) {
    EXPECT_TRUE(crash_key_store.HasKey(key)) << key;
    EXPECT_EQ(expected, crash_key_store.ValueForKey(key)) << key;
    remaining_keys.erase(key);
  }

  EXPECT_THAT(remaining_keys, ::testing::IsEmpty());
}

namespace {
CrashKeyStore* g_crash_key_store_for_oom = nullptr;

void FatalMemoryErrorCallbackForTest(const char* location,
                                     const OOMDetails& details) {
  CHECK_NOT_NULL(g_crash_key_store_for_oom);
  // Update this number when adding/removing crash keys.
  CHECK_EQ(g_crash_key_store_for_oom->size(), 43u);
  CHECK(g_crash_key_store_for_oom->HasKey("v8-oom-stack"));
  base::OS::PrintError("Reached end of test.\n");
  std::abort();
}
}  // anonymous namespace

TEST_F(HeapTest, CheckCrashKeysAreReportedInOOM) {
  CrashKeyStore crash_key_store;
  g_crash_key_store_for_oom = &crash_key_store;
  v8_isolate()->SetOOMErrorHandler(FatalMemoryErrorCallbackForTest);
  EXPECT_DEATH_IF_SUPPORTED(
      { heap()->FatalProcessOutOfMemory("CheckCrashKeysAreReportedInOOM"); },
      "Reached end of test.");
  g_crash_key_store_for_oom = nullptr;
}

TEST_F(HeapTest, FindCodeForInnerPointer) {
#define __ assm.

  Assembler assm(i_isolate()->allocator(), AssemblerOptions{});

  __ nop();  // supported on all architectures

  CodeDesc desc;
  assm.GetCode(i_isolate(), &desc);
  DirectHandle<InstructionStream> code(
      Factory::CodeBuilder(i_isolate(), desc, CodeKind::FOR_TESTING)
          .Build()
          ->instruction_stream(),
      i_isolate());
  EXPECT_TRUE(IsInstructionStream(*code));

  Tagged<HeapObject> obj = Cast<HeapObject>(*code);
  Address obj_addr = obj.address();

  for (int i = 0; i < obj->Size(); i += kTaggedSize) {
    Tagged<Code> lookup_result = heap()->FindCodeForInnerPointer(obj_addr + i);
    EXPECT_EQ(*code, lookup_result->instruction_stream());
  }

  DirectHandle<InstructionStream> copy(
      Factory::CodeBuilder(i_isolate(), desc, CodeKind::FOR_TESTING)
          .Build()
          ->instruction_stream(),
      i_isolate());
  Tagged<HeapObject> obj_copy = Cast<HeapObject>(*copy);
  Tagged<Code> not_right = heap()->FindCodeForInnerPointer(
      obj_copy.address() + obj_copy->Size() / 2);
  EXPECT_NE(not_right->instruction_stream(), *code);
  EXPECT_EQ(not_right->instruction_stream(), *copy);
#undef __
}

TEST_F(HeapTest, BytecodeArray) {
  if (!v8_flags.compact) return;
  if (v8_flags.precise_object_pinning) return;
  static const uint8_t kRawBytes[] = {0xC3, 0x7E, 0xA5, 0x5A};
  static const int kRawBytesSize = sizeof(kRawBytes);
  static const int32_t kFrameSize = 32;
  static const uint16_t kParameterCount = 2;
  static const uint16_t kMaxArguments = 0;

  ManualGCScope manual_gc_scope(isolate());
  ManualEvacuationCandidatesSelectionScope
      manual_evacuation_candidate_selection_scope(manual_gc_scope);
  Factory* factory = i_isolate()->factory();
  HandleScope scope(i_isolate());

  SimulateFullSpace(heap()->trusted_space());

  IndirectHandle<TrustedFixedArray> constant_pool =
      factory->NewTrustedFixedArray(5);
  for (int i = 0; i < 5; i++) {
    IndirectHandle<Object> number = factory->NewHeapNumber(i);
    constant_pool->set(i, *number);
  }

  IndirectHandle<TrustedByteArray> handler_table =
      factory->NewTrustedByteArray(3);

  // Allocate and initialize BytecodeArray
  IndirectHandle<BytecodeArray> array = factory->NewBytecodeArray(
      kRawBytesSize, kRawBytes, kFrameSize, kParameterCount, kMaxArguments,
      constant_pool, handler_table);

  EXPECT_TRUE(IsBytecodeArray(*array));

#ifdef V8_ENABLE_SANDBOX
  // BytecodeArrays are not exposed to the sandbox ("published") immediately
  // after allocation. Instead, this only happens once the bytecode has been
  // verified. This way, we ensure that we only execute safe bytecode.
  EXPECT_FALSE(array->IsPublished(i_isolate()));
  NoOpBytecodeVerifier::Verify(i_isolate(), array);
  EXPECT_TRUE(array->IsPublished(i_isolate()));
#endif  // V8_ENABLE_SANDBOX

  EXPECT_EQ(array->length(), (int)sizeof(kRawBytes));
  EXPECT_EQ(array->frame_size(), kFrameSize);
  EXPECT_EQ(array->parameter_count(), kParameterCount);
  EXPECT_EQ(array->constant_pool(), *constant_pool);
  EXPECT_EQ(array->handler_table(), *handler_table);
  EXPECT_LE(array->address(), array->GetFirstBytecodeAddress());
  EXPECT_GE(array->address() + array->BytecodeArraySize(),
            array->GetFirstBytecodeAddress() + array->length());
  for (int i = 0; i < kRawBytesSize; i++) {
    EXPECT_EQ(Memory<uint8_t>(array->GetFirstBytecodeAddress() + i),
              kRawBytes[i]);
    EXPECT_EQ(array->get(i), kRawBytes[i]);
  }

  Tagged<TrustedFixedArray> old_constant_pool_address = *constant_pool;

  // Perform a full garbage collection and force the constant pool to be on an
  // evacuation candidate.
  MutablePage::FromHeapObject(isolate(), *constant_pool)
      ->set_forced_evacuation_candidate_for_testing(true);
  {
    // We need to invoke GC without stack, otherwise no compaction is performed.
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
    InvokeMajorGC();
  }

  // BytecodeArray should survive.
  EXPECT_EQ(array->length(), kRawBytesSize);
  EXPECT_EQ(array->frame_size(), kFrameSize);
  for (int i = 0; i < kRawBytesSize; i++) {
    EXPECT_EQ(array->get(i), kRawBytes[i]);
    EXPECT_EQ(Memory<uint8_t>(array->GetFirstBytecodeAddress() + i),
              kRawBytes[i]);
  }

  // Constant pool should have been migrated.
  EXPECT_EQ(array->constant_pool().ptr(), constant_pool->ptr());
  EXPECT_NE(array->constant_pool().ptr(), old_constant_pool_address.ptr());
}

TEST_F(HeapTest, BytecodeFlushing) {
#if !defined(V8_LITE_MODE) && defined(V8_ENABLE_TURBOFAN)
  v8_flags.turbofan.Set(false);
  v8_flags.optimize_for_size.Set(false);
#endif  // !defined(V8_LITE_MODE) && defined(V8_ENABLE_TURBOFAN)
#ifdef V8_ENABLE_SPARKPLUG
  v8_flags.always_sparkplug.Set(false);
#endif  // V8_ENABLE_SPARKPLUG
  v8_flags.flush_bytecode.Set(true);
  v8_flags.allow_natives_syntax.Set(true);

  ManualGCScope manual_gc_scope(i_isolate());
  v8::HandleScope scope(v8_isolate());
  const char* source =
      "function foo() {"
      "  var x = 42;"
      "  var y = 42;"
      "  var z = x + y;"
      "};"
      "foo()";

  // This compile will add the code to the compilation cache.
  {
    v8::HandleScope new_scope(v8_isolate());
    RunJS(source);
  }

  // Check function is compiled.
  DirectHandle<JSFunction> function = GetFunctionByName(i_isolate(), "foo");
  EXPECT_TRUE(function->shared()->is_compiled());

  // The code will survive at least two GCs.
  {
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
    InvokeMajorGC();
    InvokeMajorGC();
  }
  EXPECT_TRUE(function->shared()->is_compiled());

  SharedFunctionInfo::EnsureOldForTesting(function->shared());
  {
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
    InvokeMajorGC();
  }

  // foo should no longer be compiled
  EXPECT_FALSE(function->shared()->is_compiled());
  EXPECT_FALSE(function->is_compiled(i_isolate()));
  // Call foo to get it recompiled.
  RunJS("foo()");
  EXPECT_TRUE(function->shared()->is_compiled());
  EXPECT_TRUE(function->is_compiled(i_isolate()));
}

namespace {
void RunMultiReferencedBytecodeFlushingTest(HeapTest* test,
                                            bool sparkplug_compile) {
#if !defined(V8_LITE_MODE) && defined(V8_ENABLE_TURBOFAN)
  v8_flags.turbofan.Set(false);
  v8_flags.optimize_for_size.Set(false);
#endif  // !defined(V8_LITE_MODE) && defined(V8_ENABLE_TURBOFAN)
#ifdef V8_ENABLE_SPARKPLUG
  v8_flags.always_sparkplug.Set(false);
  v8_flags.flush_baseline_code.Set(true);
#else
  if (sparkplug_compile) return;
#endif  // V8_ENABLE_SPARKPLUG
  v8_flags.flush_bytecode.Set(true);
  v8_flags.allow_natives_syntax.Set(true);

  ManualGCScope manual_gc_scope(test->i_isolate());
  v8::HandleScope scope(test->v8_isolate());
  const char* source =
      "function foo() {"
      "  var x = 42;"
      "  var y = 42;"
      "  var z = x + y;"
      "};"
      "foo()";
  // This compile will add the code to the compilation cache.
  {
    v8::HandleScope new_scope(test->v8_isolate());
    test->RunJS(source);
  }

  // Check function is compiled.
  DirectHandle<JSFunction> function =
      GetFunctionByName(test->i_isolate(), "foo");
  DirectHandle<SharedFunctionInfo> shared(function->shared(),
                                          test->i_isolate());
  EXPECT_TRUE(shared->is_compiled());

  // Make a copy of the SharedFunctionInfo which points to the same bytecode.
  Handle<SharedFunctionInfo> copy =
      test->factory()->CloneSharedFunctionInfo(shared);

  if (sparkplug_compile) {
    v8::HandleScope baseline_compilation_scope(test->v8_isolate());
    IsCompiledScope is_compiled_scope =
        copy->is_compiled_scope(test->i_isolate());
    Compiler::CompileSharedWithBaseline(
        test->i_isolate(), copy, Compiler::CLEAR_EXCEPTION, &is_compiled_scope);
  }

  SharedFunctionInfo::EnsureOldForTesting(*shared);
  {
    // We need to invoke GC without stack, otherwise some objects may not be
    // reclaimed because of conservative stack scanning.
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(
        test->heap());
    test->InvokeMajorGC();
  }

  // shared SFI is marked old but BytecodeArray is kept alive by copy.
  EXPECT_TRUE(shared->is_compiled());
  EXPECT_TRUE(copy->is_compiled());
  EXPECT_TRUE(function->is_compiled(test->i_isolate()));

  // The feedback metadata for both SharedFunctionInfo instances should have
  // been reset.
  EXPECT_TRUE(shared->HasFeedbackMetadata());
  EXPECT_TRUE(copy->HasFeedbackMetadata());
}
}  // namespace

TEST_F(HeapTest, MultiReferencedBytecodeFlushing) {
  RunMultiReferencedBytecodeFlushingTest(this, /*sparkplug_compile=*/false);
}

TEST_F(HeapTest, MultiReferencedBytecodeFlushingWithSparkplug) {
  RunMultiReferencedBytecodeFlushingTest(this, /*sparkplug_compile=*/true);
}

TEST_F(HeapTest, JSInterceptorMap) {
  DirectHandle<InterceptorInfo> named_interceptor =
      factory()->NewInterceptorInfo(InterceptorKind::kNamed);
  DirectHandle<InterceptorInfo> indexed_interceptor =
      factory()->NewInterceptorInfo(InterceptorKind::kIndexed);

  DirectHandle<Map> last_map;
  {
    HandleScope sc1(isolate());

    const size_t N = 100;
    DirectHandleVector<JSObject> objects(isolate());
    objects.reserve(N);
    DirectHandle<JSInterceptorMap> map;

    for (size_t i = 0; i < N; i++) {
      if (i % 10 == 0) {
        // Create a fresh map every now and then.
        const int inobject_properties = 2;
        map = Cast<JSInterceptorMap>(factory()->NewExtendedMapWithMetaMap(
            isolate()->meta_map(), ExtendedMapKind::kJSInterceptorMap,
            JS_OBJECT_TYPE,
            JSObject::kHeaderSize + inobject_properties * kTaggedSize,
            TERMINAL_FAST_ELEMENTS_KIND, inobject_properties));
        map->init_flags_and_clear_extended_padding();
        map->set_named_interceptor(*named_interceptor);
        map->set_indexed_interceptor(*indexed_interceptor);
        map->set_fast_case_validity_cell(
            ReadOnlyRoots(isolate()).invalid_prototype_validity_cell());
      }

      Handle<JSObject> obj = factory()->NewJSObjectFromMap(map);
      Object::SetProperty(isolate(), obj, factory()->a_string(), obj).Check();
      Object::SetProperty(isolate(), obj, factory()->b_string(), obj).Check();
      Object::SetProperty(isolate(), obj, factory()->c_string(), obj).Check();
      Object::SetProperty(isolate(), obj, factory()->d_string(), obj).Check();

#ifdef VERIFY_HEAP
      obj->HeapObjectVerify(isolate());
      obj->map()->HeapObjectVerify(isolate());
#endif  // VERIFY_HEAP
      objects.emplace_back(obj);
      if (i == N / 2) {
        InvokeMajorGC();
        InvokeMajorGC();
      }
    }

    InvokeMajorGC();
    InvokeMajorGC();
    last_map = sc1.CloseAndEscape(map);
  }
  InvokeMajorGC();
  InvokeMajorGC();

  EXPECT_TRUE(IsJSObjectMap(*last_map));
  EXPECT_TRUE(last_map->is_extended_map());

  EXPECT_EQ(UncheckedCast<ExtendedMap>(last_map)->map_kind(),
            ExtendedMapKind::kJSInterceptorMap);
  DirectHandle<JSInterceptorMap> map = Cast<JSInterceptorMap>(last_map);
  EXPECT_EQ(map->named_interceptor(), *named_interceptor);
  EXPECT_EQ(map->indexed_interceptor(), *indexed_interceptor);
}

namespace {
void RunCompilationCacheCachingBehaviorTest(HeapTest* test,
                                            bool retain_script) {
  // If we do not have the compilation cache turned off, this test is invalid.
  if (!v8_flags.compilation_cache) {
    return;
  }
  if (!v8_flags.flush_bytecode ||
      (v8_flags.always_sparkplug && !v8_flags.flush_baseline_code)) {
    return;
  }
  Isolate* isolate = test->i_isolate();
  Factory* factory = test->factory();
  CompilationCache* compilation_cache = isolate->compilation_cache();
  LanguageMode language_mode = LanguageMode::kSloppy;

  v8::HandleScope outer_scope(test->v8_isolate());
  const char* raw_source = retain_script ? "function foo() {"
                                           "  var x = 42;"
                                           "  var y = 42;"
                                           "  var z = x + y;"
                                           "};"
                                           "foo();"
                                         : "(function foo() {"
                                           "  var x = 42;"
                                           "  var y = 42;"
                                           "  var z = x + y;"
                                           "})();";
  Handle<String> source =
      Cast<String>(factory->InternalizeUtf8String(raw_source));

  {
    v8::HandleScope scope(test->v8_isolate());
    test->RunJS(raw_source);
  }

  // The script should be in the cache now.
  {
    v8::HandleScope scope(test->v8_isolate());
    ScriptDetails script_details{Handle<Object>(), v8::ScriptOriginOptions()};
    auto lookup_result =
        compilation_cache->LookupScript(source, script_details, language_mode);
    EXPECT_FALSE(lookup_result.toplevel_sfi().is_null());
  }

  // Check that the code cache entry survives at least one GC.
  {
    // In this test, we need to invoke GC without stack, otherwise some objects
    // may not be reclaimed because of conservative stack scanning.
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(
        test->heap());
    test->InvokeMajorGC();
  }
  {
    v8::HandleScope scope(test->v8_isolate());
    ScriptDetails script_details{Handle<Object>(), v8::ScriptOriginOptions()};
    auto lookup_result =
        compilation_cache->LookupScript(source, script_details, language_mode);
    EXPECT_FALSE(lookup_result.toplevel_sfi().is_null());

    // Progress code age until it's old and ready for GC.
    DirectHandle<SharedFunctionInfo> shared =
        lookup_result.toplevel_sfi().ToHandleChecked();
    EXPECT_TRUE(shared->HasBytecodeArray());
    SharedFunctionInfo::EnsureOldForTesting(*shared);
  }

  {
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(
        test->heap());
    // The first GC flushes the BytecodeArray from the SFI.
    test->InvokeMajorGC();
    // The second GC removes the SFI from the compilation cache.
    test->InvokeMajorGC();
  }

  {
    v8::HandleScope scope(test->v8_isolate());
    // Ensure code aging cleared the entry from the cache.
    ScriptDetails script_details{Handle<Object>(), v8::ScriptOriginOptions()};
    auto lookup_result =
        compilation_cache->LookupScript(source, script_details, language_mode);
    EXPECT_TRUE(lookup_result.toplevel_sfi().is_null());
    EXPECT_EQ(retain_script, !lookup_result.script().is_null());
  }
}
}  // namespace

TEST_F(HeapTest, CompilationCacheCachingBehaviorDiscardScript) {
  RunCompilationCacheCachingBehaviorTest(this, false);
}

TEST_F(HeapTest, CompilationCacheCachingBehaviorRetainScript) {
  RunCompilationCacheCachingBehaviorTest(this, true);
}

#if !defined(V8_LITE_MODE) && defined(V8_ENABLE_TURBOFAN)
TEST_F(HeapTest, OptimizeAfterBytecodeFlushingCandidate) {
  if (v8_flags.jitless) return;
  if (v8_flags.single_generation) return;
  if (!v8_flags.incremental_marking) return;
  v8_flags.turbofan.Set(true);
#ifdef V8_ENABLE_SPARKPLUG
  v8_flags.always_sparkplug.Set(false);
#endif  // V8_ENABLE_SPARKPLUG
  v8_flags.optimize_for_size.Set(false);
  v8_flags.flush_bytecode.Set(true);
  v8_flags.allow_natives_syntax.Set(true);
  ManualGCScope manual_gc_scope(i_isolate());

  v8::HandleScope outer_scope(v8_isolate());
  const char* source =
      "function foo() {"
      "  var x = 42;"
      "  var y = 42;"
      "  var z = x + y;"
      "};"
      "foo()";

  // This compile will add the code to the compilation cache.
  {
    v8::HandleScope scope(v8_isolate());
    RunJS(source);
  }

  // Check function is compiled.
  DirectHandle<JSFunction> function = GetFunctionByName(i_isolate(), "foo");
  EXPECT_TRUE(function->shared()->is_compiled());

  // The code will survive at least two GCs.
  {
    // In this test, we need to invoke GC without stack, otherwise some objects
    // may not be reclaimed because of conservative stack scanning.
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
    InvokeMajorGC();
    InvokeMajorGC();
  }
  EXPECT_TRUE(function->shared()->is_compiled());

  SharedFunctionInfo::EnsureOldForTesting(function->shared());
  {
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
    InvokeMajorGC();
  }

  EXPECT_FALSE(function->shared()->is_compiled());
  EXPECT_FALSE(function->is_compiled(i_isolate()));

  // This compile will compile the function again.
  {
    v8::HandleScope scope(v8_isolate());
    RunJS("foo();");
  }

  SharedFunctionInfo::EnsureOldForTesting(function->shared());
  SimulateIncrementalMarking();

  // Force optimization while incremental marking is active and while
  // the function is enqueued as a candidate.
  {
    v8::HandleScope scope(v8_isolate());
    RunJS(
        "%PrepareFunctionForOptimization(foo); foo();"
        "%OptimizeFunctionOnNextCall(foo); foo();");
  }

  // Simulate one final GC and make sure the candidate wasn't flushed.
  {
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
    InvokeMajorGC();
  }
  EXPECT_TRUE(function->shared()->is_compiled());
  EXPECT_TRUE(function->is_compiled(i_isolate()));
}
#endif  // !defined(V8_LITE_MODE) && defined(V8_ENABLE_TURBOFAN)

TEST_F(HeapTest, MultiReferencedBytecodeFlushingBothOld) {
#if !defined(V8_LITE_MODE) && defined(V8_ENABLE_TURBOFAN)
  v8_flags.turbofan.Set(false);
  v8_flags.optimize_for_size.Set(false);
#endif  // !defined(V8_LITE_MODE) && defined(V8_ENABLE_TURBOFAN)
#ifdef V8_ENABLE_SPARKPLUG
  v8_flags.always_sparkplug.Set(false);
  v8_flags.flush_baseline_code.Set(true);
#endif  // V8_ENABLE_SPARKPLUG
  v8_flags.flush_bytecode.Set(true);
  v8_flags.allow_natives_syntax.Set(true);

  ManualGCScope manual_gc_scope(i_isolate());
  v8::HandleScope scope(v8_isolate());
  const char* source =
      "function foo() {"
      "  var x = 42;"
      "  var y = 42;"
      "  var z = x + y;"
      "};"
      "foo()";

  // This compile will add the code to the compilation cache.
  {
    v8::HandleScope new_scope(v8_isolate());
    RunJS(source);
  }

  // Check function is compiled.
  DirectHandle<JSFunction> function = GetFunctionByName(i_isolate(), "foo");
  DirectHandle<SharedFunctionInfo> shared(function->shared(), i_isolate());
  EXPECT_TRUE(shared->is_compiled());

  // Make a copy of the SharedFunctionInfo which points to the same bytecode.
  Handle<SharedFunctionInfo> copy = factory()->CloneSharedFunctionInfo(shared);

  // Verify that both SFIs share the same BytecodeArray.
  EXPECT_EQ(shared->GetBytecodeArray(i_isolate()),
            copy->GetBytecodeArray(i_isolate()));

  SharedFunctionInfo::EnsureOldForTesting(*shared);
  SharedFunctionInfo::EnsureOldForTesting(*copy);

  {
    // We need to invoke GC without stack, otherwise some objects may not be
    // reclaimed because of conservative stack scanning.
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
    InvokeMajorGC();
  }

  // Both should be decompiled (flushed) because both were old.
  EXPECT_FALSE(shared->is_compiled());
  EXPECT_FALSE(copy->is_compiled());
}

TEST_F(TestWithPlatform, Regress10843) {
  v8_flags.max_semi_space_size.Set(2);
  v8_flags.min_semi_space_size.Set(2);
  v8_flags.max_old_space_size.Set(8);
  v8_flags.compact_on_every_full_gc.Set(true);
  v8::Isolate::CreateParams create_params;
  std::unique_ptr<v8::ArrayBuffer::Allocator> allocator(
      v8::ArrayBuffer::Allocator::NewDefaultAllocator());
  create_params.array_buffer_allocator = allocator.get();
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  Isolate* i_isolate = reinterpret_cast<Isolate*>(isolate);
  Factory* factory = i_isolate->factory();
  Heap* heap = i_isolate->heap();
  bool callback_was_invoked = false;

  heap->AddNearHeapLimitCallback(
      [](void* data, size_t current_heap_limit,
         size_t initial_heap_limit) -> size_t {
        *reinterpret_cast<bool*>(data) = true;
        return current_heap_limit * 2;
      },
      &callback_was_invoked);

  {
    v8::Isolate::Scope isolate_scope(isolate);
    PtrComprCageAccessScope ptr_compr_cage_access_scope(i_isolate);
    HandleScope scope(i_isolate);
    std::vector<Handle<FixedArray>> arrays;
    for (int i = 0; i < 140; i++) {
      arrays.push_back(factory->NewFixedArray(10000));
    }
    InvokeMajorGC(i_isolate);
    InvokeMajorGC(i_isolate);
    for (int i = 0; i < 40; i++) {
      arrays.push_back(factory->NewFixedArray(10000));
    }
    InvokeMajorGC(i_isolate);
    for (int i = 0; i < 100; i++) {
      arrays.push_back(factory->NewFixedArray(10000));
    }
    InvokeMajorGC(i_isolate);
    EXPECT_TRUE(callback_was_invoked);
  }
  isolate->Dispose();
}

TEST_F(HeapTest, Regress10560) {
  v8_flags.flush_bytecode.Set(true);
  v8_flags.allow_natives_syntax.Set(true);
  // Disable flags that allocate a feedback vector eagerly.
#if !defined(V8_LITE_MODE) && defined(V8_ENABLE_TURBOFAN)
  v8_flags.turbofan.Set(false);
#endif  // !defined(V8_LITE_MODE) && defined(V8_ENABLE_TURBOFAN)
#ifdef V8_ENABLE_SPARKPLUG
  v8_flags.always_sparkplug.Set(false);
#endif  // V8_ENABLE_SPARKPLUG
  v8_flags.lazy_feedback_allocation.Set(true);

  ManualGCScope manual_gc_scope(i_isolate());
  v8::HandleScope scope(v8_isolate());
  const char* source =
      "function foo() {"
      "  var x = 42;"
      "  var y = 42;"
      "  var z = x + y;"
      "};"
      "foo()";
  RunJS(source);

  // Check function is compiled.
  DirectHandle<JSFunction> function = GetFunctionByName(i_isolate(), "foo");
  EXPECT_TRUE(function->shared()->is_compiled());
  EXPECT_FALSE(function->has_feedback_vector());

  // Pre-age bytecode so it will be flushed on next run.
  EXPECT_TRUE(function->shared()->HasBytecodeArray());
  SharedFunctionInfo::EnsureOldForTesting(function->shared());

  SimulateFullSpace(heap()->old_space());

  // Just check bytecode isn't flushed still
  EXPECT_TRUE(function->shared()->is_compiled());

  heap()->set_force_gc_on_next_allocation(true);

  // Allocate feedback vector.
  IsCompiledScope is_compiled_scope(
      function->shared()->is_compiled_scope(i_isolate()));
  JSFunction::EnsureFeedbackVector(i_isolate(), function, &is_compiled_scope);

  EXPECT_TRUE(function->has_feedback_vector());
  EXPECT_TRUE(function->shared()->is_compiled());
  EXPECT_TRUE(function->is_compiled(i_isolate()));
}

TEST_F(TestWithHeapInternals, LeakNativeContextViaMapKeyed) {
  v8_flags.allow_natives_syntax.Set(true);
  v8::Isolate* isolate = v8_isolate();
  Heap* heap_instance = heap();
  v8::HandleScope outer_scope(isolate);
  v8::Persistent<v8::Context> ctx1p;
  v8::Persistent<v8::Context> ctx2p;
  {
    v8::HandleScope scope(isolate);
    ctx1p.Reset(isolate, v8::Context::New(isolate));
    ctx2p.Reset(isolate, v8::Context::New(isolate));
    v8::Local<v8::Context>::New(isolate, ctx1p)->Enter();
  }

  {
    // In this test, we need to invoke GC without stack, otherwise some objects
    // may not be reclaimed because of conservative stack scanning.
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(
        heap_instance);
    InvokeMemoryReducingMajorGCs();
  }
  EXPECT_EQ(2, NumberOfGlobalObjects());

  {
    v8::HandleScope inner_scope(isolate);
    v8::Local<v8::Context> ctx1 = v8::Local<v8::Context>::New(isolate, ctx1p);
    v8::Local<v8::Context> ctx2 = v8::Local<v8::Context>::New(isolate, ctx2p);
    RunJS(ctx1, "var v = [42, 43];");
    v8::Local<v8::Value> v =
        ctx1->Global()
            ->Get(ctx1, v8::String::NewFromUtf8Literal(isolate, "v"))
            .ToLocalChecked();
    ctx2->Enter();
    EXPECT_TRUE(ctx2->Global()
                    ->Set(ctx2, v8::String::NewFromUtf8Literal(isolate, "o"), v)
                    .FromJust());
    Handle<Object> res = RunJS(ctx2,
                               "function f() { return o[0]; }"
                               "%PrepareFunctionForOptimization(f);"
                               "for (var i = 0; i < 10; ++i) f();"
                               "%OptimizeFunctionOnNextCall(f);"
                               "f();");
    EXPECT_EQ(42, Object::NumberValue(*res));
    EXPECT_TRUE(ctx2->Global()
                    ->Set(ctx2, v8::String::NewFromUtf8Literal(isolate, "o"),
                          v8::Int32::New(isolate, 0))
                    .FromJust());
    ctx2->Exit();
    v8::Local<v8::Context>::New(isolate, ctx1)->Exit();
    ctx1p.Reset();
    isolate->ContextDisposedNotification(
        v8::ContextDependants::kSomeDependants);
  }
  {
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(
        heap_instance);
    InvokeMemoryReducingMajorGCs();
  }
  EXPECT_EQ(1, NumberOfGlobalObjects());
  ctx2p.Reset();
  {
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(
        heap_instance);
    InvokeMemoryReducingMajorGCs();
  }
  EXPECT_EQ(0, NumberOfGlobalObjects());
}

namespace {
size_t near_heap_limit_invocation_count = 0;
size_t InvokeGCNearHeapLimitCallback(void* data, size_t current_heap_limit,
                                     size_t initial_heap_limit) {
  near_heap_limit_invocation_count++;
  if (near_heap_limit_invocation_count > 1) {
    // We are already in a GC triggered in this callback, raise the limit
    // to avoid an OOM.
    return current_heap_limit * 5;
  }

  DCHECK_EQ(near_heap_limit_invocation_count, 1);
  // Operations that may cause GC (e.g. taking heap snapshots) in the
  // near heap limit callback should not hit the AllowGarbageCollection
  // assertion.
  static_cast<v8::Isolate*>(data)->GetHeapProfiler()->TakeHeapSnapshot();
  return current_heap_limit * 5;
}
}  // namespace

TEST_F(TestWithPlatform, Regress12777) {
  v8::Isolate::CreateParams create_params;
  create_params.constraints.set_max_old_generation_size_in_bytes(10 * MB);
  std::unique_ptr<v8::ArrayBuffer::Allocator> allocator(
      v8::ArrayBuffer::Allocator::NewDefaultAllocator());
  create_params.array_buffer_allocator = allocator.get();
  v8::Isolate* isolate = v8::Isolate::New(create_params);

  near_heap_limit_invocation_count = 0;
  isolate->AddNearHeapLimitCallback(InvokeGCNearHeapLimitCallback, isolate);

  {
    v8::Isolate::Scope isolate_scope(isolate);

    Isolate* i_isolate = reinterpret_cast<Isolate*>(isolate);
    // Allocate data to trigger the NearHeapLimitCallback.
    HandleScope scope(i_isolate);
    int length = 2 * MB / kTaggedSize;
    std::vector<Handle<FixedArray>> arrays;
    for (int i = 0; i < 5; i++) {
      arrays.push_back(i_isolate->factory()->NewFixedArray(length));
    }
    InvokeMajorGC(i_isolate);
    for (int i = 0; i < 5; i++) {
      arrays.push_back(i_isolate->factory()->NewFixedArray(length));
    }
    InvokeMajorGC(i_isolate);
    for (int i = 0; i < 5; i++) {
      arrays.push_back(i_isolate->factory()->NewFixedArray(length));
    }
    InvokeMajorGC(i_isolate);
    EXPECT_GT(near_heap_limit_invocation_count, 0u);
  }
  isolate->Dispose();
}

TEST_F(TestWithHeapInternals, LeakNativeContextViaMap) {
  v8_flags.allow_natives_syntax.Set(true);
  v8::Isolate* isolate = v8_isolate();
  Heap* heap_instance = heap();
  v8::HandleScope outer_scope(isolate);
  v8::Persistent<v8::Context> ctx1p;
  v8::Persistent<v8::Context> ctx2p;
  {
    v8::HandleScope scope(isolate);
    ctx1p.Reset(isolate, v8::Context::New(isolate));
    ctx2p.Reset(isolate, v8::Context::New(isolate));
    v8::Local<v8::Context>::New(isolate, ctx1p)->Enter();
  }

  {
    // In this test, we need to invoke GC without stack, otherwise some objects
    // may not be reclaimed because of conservative stack scanning.
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(
        heap_instance);
    InvokeMemoryReducingMajorGCs();
  }
  EXPECT_EQ(2, NumberOfGlobalObjects());

  {
    v8::HandleScope inner_scope(isolate);
    v8::Local<v8::Context> ctx1 = v8::Local<v8::Context>::New(isolate, ctx1p);
    v8::Local<v8::Context> ctx2 = v8::Local<v8::Context>::New(isolate, ctx2p);
    RunJS(ctx1, "var v = {x: 42};");
    v8::Local<v8::Value> v =
        ctx1->Global()
            ->Get(ctx1, v8::String::NewFromUtf8Literal(isolate, "v"))
            .ToLocalChecked();
    ctx2->Enter();
    EXPECT_TRUE(ctx2->Global()
                    ->Set(ctx2, v8::String::NewFromUtf8Literal(isolate, "o"), v)
                    .FromJust());
    Handle<Object> res = RunJS(ctx2,
                               "function f() { return o.x; }"
                               "%PrepareFunctionForOptimization(f);"
                               "for (var i = 0; i < 10; ++i) f();"
                               "%OptimizeFunctionOnNextCall(f);"
                               "f();");
    EXPECT_EQ(42, Object::NumberValue(*res));
    EXPECT_TRUE(ctx2->Global()
                    ->Set(ctx2, v8::String::NewFromUtf8Literal(isolate, "o"),
                          v8::Int32::New(isolate, 0))
                    .FromJust());
    ctx2->Exit();
    v8::Local<v8::Context>::New(isolate, ctx1)->Exit();
    ctx1p.Reset();
    isolate->ContextDisposedNotification(
        v8::ContextDependants::kSomeDependants);
  }
  {
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(
        heap_instance);
    InvokeMemoryReducingMajorGCs();
  }
  EXPECT_EQ(1, NumberOfGlobalObjects());
  ctx2p.Reset();
  {
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(
        heap_instance);
    InvokeMemoryReducingMajorGCs();
  }
  EXPECT_EQ(0, NumberOfGlobalObjects());
}

TEST_F(TestWithHeapInternals, LeakNativeContextViaMapProto) {
  v8_flags.allow_natives_syntax.Set(true);
  v8::Isolate* isolate = v8_isolate();
  Heap* heap_instance = heap();
  v8::HandleScope outer_scope(isolate);
  v8::Persistent<v8::Context> ctx1p;
  v8::Persistent<v8::Context> ctx2p;
  {
    v8::HandleScope scope(isolate);
    ctx1p.Reset(isolate, v8::Context::New(isolate));
    ctx2p.Reset(isolate, v8::Context::New(isolate));
    v8::Local<v8::Context>::New(isolate, ctx1p)->Enter();
  }

  {
    // In this test, we need to invoke GC without stack, otherwise some objects
    // may not be reclaimed because of conservative stack scanning.
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(
        heap_instance);
    InvokeMemoryReducingMajorGCs();
  }
  EXPECT_EQ(2, NumberOfGlobalObjects());

  {
    v8::HandleScope inner_scope(isolate);
    v8::Local<v8::Context> ctx1 = v8::Local<v8::Context>::New(isolate, ctx1p);
    v8::Local<v8::Context> ctx2 = v8::Local<v8::Context>::New(isolate, ctx2p);
    RunJS(ctx1, "var v = { y: 42};");
    v8::Local<v8::Value> v =
        ctx1->Global()
            ->Get(ctx1, v8::String::NewFromUtf8Literal(isolate, "v"))
            .ToLocalChecked();
    ctx2->Enter();
    EXPECT_TRUE(ctx2->Global()
                    ->Set(ctx2, v8::String::NewFromUtf8Literal(isolate, "o"), v)
                    .FromJust());
    Handle<Object> res = RunJS(ctx2,
                               "function f() {"
                               "  var p = {x: 42};"
                               "  p.__proto__ = o;"
                               "  return p.x;"
                               "}"
                               "%PrepareFunctionForOptimization(f);"
                               "for (var i = 0; i < 10; ++i) f();"
                               "%OptimizeFunctionOnNextCall(f);"
                               "f();");
    EXPECT_EQ(42, Object::NumberValue(*res));
    EXPECT_TRUE(ctx2->Global()
                    ->Set(ctx2, v8::String::NewFromUtf8Literal(isolate, "o"),
                          v8::Int32::New(isolate, 0))
                    .FromJust());
    ctx2->Exit();
    v8::Local<v8::Context>::New(isolate, ctx1)->Exit();
    ctx1p.Reset();
    isolate->ContextDisposedNotification(
        v8::ContextDependants::kSomeDependants);
  }
  {
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(
        heap_instance);
    InvokeMemoryReducingMajorGCs();
  }
  EXPECT_EQ(1, NumberOfGlobalObjects());
  ctx2p.Reset();
  {
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(
        heap_instance);
    InvokeMemoryReducingMajorGCs();
  }
  EXPECT_EQ(0, NumberOfGlobalObjects());
}

TEST_F(HeapTest, IncrementalMarkingPreservesMonomorphicConstructor) {
  if (!v8_flags.incremental_marking) return;
  v8_flags.allow_natives_syntax.Set(true);
  v8::HandleScope scope(v8_isolate());
  v8::Local<v8::Context> ctx = v8_isolate()->GetCurrentContext();
  // Prepare function f that contains a monomorphic IC for object
  // originating from the same native context.
  RunJS(ctx,
        "function fun() { this.x = 1; };"
        "function f(o) { return new o(); }"
        "%EnsureFeedbackVectorForFunction(f);"
        "f(fun); f(fun);");
  DirectHandle<JSFunction> f = Cast<JSFunction>(
      v8::Utils::OpenDirectHandle(*v8::Local<v8::Function>::Cast(
          ctx->Global()
              ->Get(ctx, v8::String::NewFromUtf8Literal(v8_isolate(), "f"))
              .ToLocalChecked())));

  DirectHandle<FeedbackVector> vector(f->feedback_vector(), i_isolate());
  EXPECT_TRUE(vector->Get(FeedbackSlot(0)).IsWeakOrCleared());

  SimulateIncrementalMarking();
  InvokeMajorGC();

  EXPECT_TRUE(vector->Get(FeedbackSlot(0)).IsWeakOrCleared());
}
namespace {

template <typename T>
DirectHandle<SharedFunctionInfo> GetSharedFunctionInfo(
    v8::Local<T> function_or_script, Isolate* isolate) {
  DirectHandle<JSFunction> i_function =
      Cast<JSFunction>(v8::Utils::OpenDirectHandle(*function_or_script));
  return direct_handle(i_function->shared(), isolate);
}

template <typename T>
void AgeBytecode(v8::Local<T> function_or_script, Isolate* isolate) {
  DirectHandle<SharedFunctionInfo> shared =
      GetSharedFunctionInfo(function_or_script, isolate);
  EXPECT_TRUE(shared->HasBytecodeArray());
  SharedFunctionInfo::EnsureOldForTesting(*shared);
}

void RunCompilationCacheRegenerationTest(HeapTest* test, bool retain_root_sfi,
                                         bool flush_root_sfi,
                                         bool flush_eager_sfi) {
  // If the compilation cache is turned off, this test is invalid.
  if (!v8_flags.compilation_cache) {
    return;
  }

  // Skip test if code flushing was disabled.
  if (!v8_flags.flush_bytecode ||
      (v8_flags.always_sparkplug && !v8_flags.flush_baseline_code)) {
    return;
  }

  Isolate* isolate = test->i_isolate();
  Heap* heap = test->heap();
  v8::Isolate* v8_isolate = test->v8_isolate();

  const char* source =
      "({"
      "  lazyFunction: function () {"
      "    var x = 42;"
      "    var y = 42;"
      "    var z = x + y;"
      "  },"
      "  eagerFunction: (function () {"
      "    var x = 43;"
      "    var y = 43;"
      "    var z = x + y;"
      "  })"
      "})";

  v8::Global<v8::Script> outer_function;
  v8::Global<v8::Function> lazy_function;
  v8::Global<v8::Function> eager_function;

  {
    v8::HandleScope scope(v8_isolate);
    v8::Local<v8::Context> context = test->context();
    v8::Local<v8::String> source_str =
        v8::String::NewFromUtf8(v8_isolate, source).ToLocalChecked();
    v8::Local<v8::Script> script =
        v8::Script::Compile(context, source_str).ToLocalChecked();
    outer_function.Reset(v8_isolate, script);

    // Even though the script has not executed, it should already be parsed.
    DirectHandle<SharedFunctionInfo> script_sfi =
        GetSharedFunctionInfo(script, isolate);
    EXPECT_TRUE(script_sfi->is_compiled());

    v8::Local<v8::Value> result = script->Run(context).ToLocalChecked();

    // Now that the script has run, we can get references to the inner
    // functions, and verify that the eager parsing heuristics are behaving as
    // expected.
    v8::Local<v8::Object> result_obj =
        result->ToObject(context).ToLocalChecked();
    v8::Local<v8::Value> lazy_function_value =
        result_obj
            ->GetRealNamedProperty(
                context, v8::String::NewFromUtf8(v8_isolate, "lazyFunction")
                             .ToLocalChecked())
            .ToLocalChecked();
    EXPECT_TRUE(lazy_function_value->IsFunction());
    EXPECT_FALSE(
        GetSharedFunctionInfo(lazy_function_value, isolate)->is_compiled());
    lazy_function.Reset(v8_isolate, lazy_function_value.As<v8::Function>());
    v8::Local<v8::Value> eager_function_value =
        result_obj
            ->GetRealNamedProperty(
                context, v8::String::NewFromUtf8(v8_isolate, "eagerFunction")
                             .ToLocalChecked())
            .ToLocalChecked();
    EXPECT_TRUE(eager_function_value->IsFunction());
    eager_function.Reset(v8_isolate, eager_function_value.As<v8::Function>());
    EXPECT_TRUE(
        GetSharedFunctionInfo(eager_function_value, isolate)->is_compiled());
  }

  {
    v8::HandleScope scope(v8_isolate);

    // Progress code age until it's old and ready for GC.
    if (flush_root_sfi) {
      v8::Local<v8::Script> outer_function_value =
          outer_function.Get(v8_isolate);
      AgeBytecode(outer_function_value, isolate);
    }
    if (flush_eager_sfi) {
      v8::Local<v8::Function> eager_function_value =
          eager_function.Get(v8_isolate);
      AgeBytecode(eager_function_value, isolate);
    }
    if (!retain_root_sfi) {
      outer_function.Reset();
    }
  }

  {
    // In these tests, we need to invoke GC without stack, otherwise some
    // objects may not be reclaimed because of conservative stack scanning.
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap);

    if (v8_flags.stress_incremental_marking) {
      // This GC finishes incremental marking if it is already running. If
      // incremental marking was already running we would not flush the code
      // right away.
      test->InvokeMajorGC();
    }

    // The first GC performs code flushing.
    test->InvokeMajorGC();
    // The second GC clears the entry from the compilation cache.
    test->InvokeMajorGC();
  }

  // The root SharedFunctionInfo can be retained either by a Global in this
  // function or by the compilation cache.
  bool root_sfi_should_still_exist = retain_root_sfi || !flush_root_sfi;

  {
    v8::HandleScope scope(v8_isolate);

    // The lazy function should still not be compiled.
    DirectHandle<SharedFunctionInfo> lazy_sfi =
        GetSharedFunctionInfo(lazy_function.Get(v8_isolate), isolate);
    EXPECT_FALSE(lazy_sfi->is_compiled());

    // The eager function may have had its bytecode flushed.
    DirectHandle<SharedFunctionInfo> eager_sfi =
        GetSharedFunctionInfo(eager_function.Get(v8_isolate), isolate);
    EXPECT_EQ(!flush_eager_sfi, eager_sfi->is_compiled());

    // Check whether the root SharedFunctionInfo is still reachable from the
    // Script.
    DirectHandle<Script> script(Cast<Script>(lazy_sfi->script()), isolate);
    bool root_sfi_still_exists = false;
    Tagged<MaybeObject> maybe_root_sfi =
        script->infos()->get(kFunctionLiteralIdTopLevel);
    if (Tagged<HeapObject> sfi_or_undefined;
        maybe_root_sfi.GetHeapObject(&sfi_or_undefined)) {
      root_sfi_still_exists = !IsUndefined(sfi_or_undefined);
    }
    EXPECT_EQ(root_sfi_should_still_exist, root_sfi_still_exists);
  }

  {
    // Run the script again and check that no SharedFunctionInfos were
    // duplicated, and that the expected ones were compiled.
    v8::HandleScope scope(v8_isolate);
    v8::Local<v8::Context> context = test->context();
    v8::Local<v8::String> source_str =
        v8::String::NewFromUtf8(v8_isolate, source).ToLocalChecked();
    v8::Local<v8::Script> script =
        v8::Script::Compile(context, source_str).ToLocalChecked();

    // The script should be compiled by now.
    DirectHandle<SharedFunctionInfo> script_sfi =
        GetSharedFunctionInfo(script, isolate);
    EXPECT_TRUE(script_sfi->is_compiled());

    // This compilation should not have created a new root SharedFunctionInfo if
    // one already existed.
    if (retain_root_sfi) {
      DirectHandle<SharedFunctionInfo> old_script_sfi =
          GetSharedFunctionInfo(outer_function.Get(v8_isolate), isolate);
      EXPECT_EQ(*old_script_sfi, *script_sfi);
    }

    DirectHandle<SharedFunctionInfo> old_lazy_sfi =
        GetSharedFunctionInfo(lazy_function.Get(v8_isolate), isolate);
    EXPECT_FALSE(old_lazy_sfi->is_compiled());

    // The only way for the eager function to be uncompiled at this point is if
    // it was flushed but the root function was not.
    DirectHandle<SharedFunctionInfo> old_eager_sfi =
        GetSharedFunctionInfo(eager_function.Get(v8_isolate), isolate);
    EXPECT_EQ(!(flush_eager_sfi && !flush_root_sfi),
              old_eager_sfi->is_compiled());

    v8::Local<v8::Value> result = script->Run(context).ToLocalChecked();

    // Check that both functions reused the existing SharedFunctionInfos.
    v8::Local<v8::Object> result_obj =
        result->ToObject(context).ToLocalChecked();
    v8::Local<v8::Value> lazy_function_value =
        result_obj
            ->GetRealNamedProperty(
                context, v8::String::NewFromUtf8(v8_isolate, "lazyFunction")
                             .ToLocalChecked())
            .ToLocalChecked();
    EXPECT_TRUE(lazy_function_value->IsFunction());
    DirectHandle<SharedFunctionInfo> lazy_sfi =
        GetSharedFunctionInfo(lazy_function_value, isolate);
    EXPECT_EQ(*old_lazy_sfi, *lazy_sfi);
    v8::Local<v8::Value> eager_function_value =
        result_obj
            ->GetRealNamedProperty(
                context, v8::String::NewFromUtf8(v8_isolate, "eagerFunction")
                             .ToLocalChecked())
            .ToLocalChecked();
    EXPECT_TRUE(eager_function_value->IsFunction());
    DirectHandle<SharedFunctionInfo> eager_sfi =
        GetSharedFunctionInfo(eager_function_value, isolate);
    EXPECT_EQ(*old_eager_sfi, *eager_sfi);
  }
}

}  // namespace

TEST_F(HeapTest, CompilationCacheRegeneration0) {
  RunCompilationCacheRegenerationTest(this, false, false, false);
}

TEST_F(HeapTest, CompilationCacheRegeneration1) {
  RunCompilationCacheRegenerationTest(this, false, false, true);
}

TEST_F(HeapTest, CompilationCacheRegeneration2) {
  RunCompilationCacheRegenerationTest(this, false, true, false);
}

TEST_F(HeapTest, CompilationCacheRegeneration3) {
  RunCompilationCacheRegenerationTest(this, false, true, true);
}

TEST_F(HeapTest, CompilationCacheRegeneration4) {
  RunCompilationCacheRegenerationTest(this, true, false, false);
}

TEST_F(HeapTest, CompilationCacheRegeneration5) {
  RunCompilationCacheRegenerationTest(this, true, false, true);
}

TEST_F(HeapTest, CompilationCacheRegeneration6) {
  RunCompilationCacheRegenerationTest(this, true, true, false);
}

TEST_F(HeapTest, CompilationCacheRegeneration7) {
  RunCompilationCacheRegenerationTest(this, true, true, true);
}

namespace {
void CheckWeakness(HeapTest* test, const char* source) {
  // ManualGCScope is necessary to finalize any active incremental marking and
  // disable concurrent/stress marking. Otherwise, under flags like
  // --stress-incremental-marking, the isolate (initialized before this test
  // runs) may already have active marking retaining the object, preventing the
  // weak reference from being cleared.
  ManualGCScope manual_gc_scope(test->isolate());
  v8_flags.stress_compaction.Set(false);
  v8_flags.stress_incremental_marking.Set(false);
  v8_flags.allow_natives_syntax.Set(true);

  v8::Global<v8::Object> garbage;
  {
    v8::HandleScope scope(test->v8_isolate());
    HandleScope i_scope(test->i_isolate());
    v8::Local<v8::Object> obj =
        v8::Utils::ToLocal(test->RunJS<JSObject>(source));
    garbage.Reset(test->v8_isolate(), obj);
  }
  garbage.SetWeak();
  {
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(
        test->heap());
    test->InvokeMajorGC();
  }
  EXPECT_TRUE(garbage.IsEmpty());
}
}  // namespace

TEST_F(HeapTest, WeakFunctionInConstructor) {
  // ManualGCScope is necessary to finalize any active incremental marking and
  // disable concurrent/stress marking so that the weak reference can be
  // cleared.
  ManualGCScope manual_gc_scope(isolate());
  v8_flags.stress_compaction.Set(false);
  v8_flags.stress_incremental_marking.Set(false);
  v8_flags.allow_natives_syntax.Set(true);

  RunJS(
      "function createObj(obj) {"
      "  return new obj();"
      "}");
  DirectHandle<JSFunction> createObj = RunJS<JSFunction>("createObj");

  v8::Global<v8::Object> garbage;
  {
    v8::HandleScope scope(v8_isolate());
    HandleScope i_scope(i_isolate());
    const char* source =
        " (function() {"
        "   function hat() { this.x = 5; }"
        "   %EnsureFeedbackVectorForFunction(hat);"
        "   %EnsureFeedbackVectorForFunction(createObj);"
        "   createObj(hat);"
        "   createObj(hat);"
        "   return hat;"
        " })();";
    v8::Local<v8::Object> obj = v8::Utils::ToLocal(RunJS<JSObject>(source));
    garbage.Reset(v8_isolate(), obj);
  }
  garbage.SetWeak();
  {
    // In this test, we need to invoke GC without stack, otherwise some objects
    // may not be reclaimed because of conservative stack scanning.
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
    InvokeMajorGC();
  }
  EXPECT_TRUE(garbage.IsEmpty());

  // We've determined the constructor in createObj has had its weak cell
  // cleared. Now, verify that one additional call with a new function
  // allows monomorphicity.
  DirectHandle<FeedbackVector> feedback_vector(createObj->feedback_vector(),
                                               isolate());
  for (int i = 0; i < 20; i++) {
    Tagged<MaybeObject> slot_value = feedback_vector->Get(FeedbackSlot(0));
    EXPECT_TRUE(slot_value.IsWeakOrCleared());
    if (slot_value.IsCleared()) break;
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
    InvokeMajorGC();
  }

  Tagged<MaybeObject> slot_value = feedback_vector->Get(FeedbackSlot(0));
  EXPECT_TRUE(slot_value.IsCleared());
  RunJS(
      "function coat() { this.x = 6; }"
      "createObj(coat);");
  slot_value = feedback_vector->Get(FeedbackSlot(0));
  EXPECT_TRUE(slot_value.IsWeak());
}

TEST_F(HeapTest, WeakMapInMonomorphicLoadIC) {
  CheckWeakness(this,
                "function loadIC(obj) {"
                "  return obj.name;"
                "}"
                "%EnsureFeedbackVectorForFunction(loadIC);"
                " (function() {"
                "   var proto = {'name' : 'weak'};"
                "   var obj = Object.create(proto);"
                "   loadIC(obj);"
                "   loadIC(obj);"
                "   loadIC(obj);"
                "   return proto;"
                " })();");
}

TEST_F(HeapTest, WeakMapInPolymorphicLoadIC) {
  CheckWeakness(this,
                "function loadIC(obj) {"
                "  return obj.name;"
                "}"
                "%EnsureFeedbackVectorForFunction(loadIC);"
                " (function() {"
                "   var proto = {'name' : 'weak'};"
                "   var obj = Object.create(proto);"
                "   loadIC(obj);"
                "   loadIC(obj);"
                "   loadIC(obj);"
                "   var poly = Object.create(proto);"
                "   poly.x = true;"
                "   loadIC(poly);"
                "   return proto;"
                " })();");
}

TEST_F(HeapTest, WeakMapInMonomorphicKeyedLoadIC) {
  CheckWeakness(this,
                "function keyedLoadIC(obj, field) {"
                "  return obj[field];"
                "}"
                "%EnsureFeedbackVectorForFunction(keyedLoadIC);"
                " (function() {"
                "   var proto = {'name' : 'weak'};"
                "   var obj = Object.create(proto);"
                "   keyedLoadIC(obj, 'name');"
                "   keyedLoadIC(obj, 'name');"
                "   keyedLoadIC(obj, 'name');"
                "   return proto;"
                " })();");
}

TEST_F(HeapTest, WeakMapInPolymorphicKeyedLoadIC) {
  CheckWeakness(this,
                "function keyedLoadIC(obj, field) {"
                "  return obj[field];"
                "}"
                "%EnsureFeedbackVectorForFunction(keyedLoadIC);"
                " (function() {"
                "   var proto = {'name' : 'weak'};"
                "   var obj = Object.create(proto);"
                "   keyedLoadIC(obj, 'name');"
                "   keyedLoadIC(obj, 'name');"
                "   keyedLoadIC(obj, 'name');"
                "   var poly = Object.create(proto);"
                "   poly.x = true;"
                "   keyedLoadIC(poly, 'name');"
                "   return proto;"
                " })();");
}

TEST_F(HeapTest, WeakMapInMonomorphicStoreIC) {
  CheckWeakness(this,
                "function storeIC(obj, value) {"
                "  obj.name = value;"
                "}"
                "%EnsureFeedbackVectorForFunction(storeIC);"
                " (function() {"
                "   var proto = {'name' : 'weak'};"
                "   var obj = Object.create(proto);"
                "   storeIC(obj, 'x');"
                "   storeIC(obj, 'x');"
                "   storeIC(obj, 'x');"
                "   return proto;"
                " })();");
}

TEST_F(HeapTest, WeakMapInPolymorphicStoreIC) {
  CheckWeakness(this,
                "function storeIC(obj, value) {"
                "  obj.name = value;"
                "}"
                "%EnsureFeedbackVectorForFunction(storeIC);"
                " (function() {"
                "   var proto = {'name' : 'weak'};"
                "   var obj = Object.create(proto);"
                "   storeIC(obj, 'x');"
                "   storeIC(obj, 'x');"
                "   storeIC(obj, 'x');"
                "   var poly = Object.create(proto);"
                "   poly.x = true;"
                "   storeIC(poly, 'x');"
                "   return proto;"
                " })();");
}

TEST_F(HeapTest, WeakMapInMonomorphicKeyedStoreIC) {
  CheckWeakness(this,
                "function keyedStoreIC(obj, field, value) {"
                "  obj[field] = value;"
                "}"
                "%EnsureFeedbackVectorForFunction(keyedStoreIC);"
                " (function() {"
                "   var proto = {'name' : 'weak'};"
                "   var obj = Object.create(proto);"
                "   keyedStoreIC(obj, 'x');"
                "   keyedStoreIC(obj, 'x');"
                "   keyedStoreIC(obj, 'x');"
                "   return proto;"
                " })();");
}

TEST_F(HeapTest, WeakMapInPolymorphicKeyedStoreIC) {
  CheckWeakness(this,
                "function keyedStoreIC(obj, field, value) {"
                "  obj[field] = value;"
                "}"
                "%EnsureFeedbackVectorForFunction(keyedStoreIC);"
                " (function() {"
                "   var proto = {'name' : 'weak'};"
                "   var obj = Object.create(proto);"
                "   keyedStoreIC(obj, 'x');"
                "   keyedStoreIC(obj, 'x');"
                "   keyedStoreIC(obj, 'x');"
                "   var poly = Object.create(proto);"
                "   poly.x = true;"
                "   keyedStoreIC(poly, 'x');"
                "   return proto;"
                " })();");
}

TEST_F(HeapTest, WeakMapInMonomorphicCompareNilIC) {
  v8_flags.allow_natives_syntax.Set(true);
  CheckWeakness(this,
                "function compareNilIC(obj) {"
                "  return obj == null;"
                "}"
                "%EnsureFeedbackVectorForFunction(compareNilIC);"
                " (function() {"
                "   var proto = {'name' : 'weak'};"
                "   var obj = Object.create(proto);"
                "   compareNilIC(obj);"
                "   compareNilIC(obj);"
                "   compareNilIC(obj);"
                "   return proto;"
                " })();");
}

TEST_F(HeapTest, TestSizeOfRegExpCode) {
  if (!v8_flags.regexp_optimization) return;
  v8_flags.stress_concurrent_allocation.Set(false);

  v8::HandleScope scope(v8_isolate());

  EXPECT_EQ(static_cast<int>(RegExp::kMaxOptimizedPatternLength), 20 * KB);

  // Compile a regexp that is much larger if we are using regexp optimizations.
  RunJS(
      "var reg_exp_source = '(?:a|bc|def|ghij|klmno|pqrstu)';"
      "var half_size_reg_exp;"
      "while (reg_exp_source.length < 20 * 1024) {"
      "  half_size_reg_exp = reg_exp_source;"
      "  reg_exp_source = reg_exp_source + reg_exp_source;"
      "}"
      // Flatten string.
      "reg_exp_source.match(/f/);");

  {
    // In this test, we need to invoke GC without stack, otherwise some objects
    // may not be reclaimed because of conservative stack scanning.
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
    // Get initial heap size after several full GCs, which will stabilize
    // the heap size and return with sweeping finished completely.
    InvokeMemoryReducingMajorGCs();
    if (heap()->sweeping_in_progress()) {
      heap()->EnsureSweepingCompleted(
          Heap::SweepingForcedFinalizationMode::kV8Only,
          CompleteSweepingReason::kTesting);
    }
  }
  int initial_size = static_cast<int>(heap()->SizeOfObjects());

  RunJS("'foo'.match(reg_exp_source);");
  {
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
    InvokeMemoryReducingMajorGCs();
  }
  int size_with_regexp = static_cast<int>(heap()->SizeOfObjects());

  RunJS("'foo'.match(half_size_reg_exp);");
  {
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
    InvokeMemoryReducingMajorGCs();
  }
  int size_with_optimized_regexp = static_cast<int>(heap()->SizeOfObjects());

  int size_of_regexp_code = size_with_regexp - initial_size;

  // On some platforms the debug-code flag causes huge amounts of regexp code
  // to be emitted, breaking this test.
  if (!v8_flags.debug_code) {
    EXPECT_LE(size_of_regexp_code, 1 * MB);
  }

  // Small regexp is half the size, but compiles to more than twice the code
  // due to the optimization steps.
  EXPECT_GE(size_with_optimized_regexp,
            size_with_regexp + size_of_regexp_code * 2);
}

TEST_F(HeapTest, TestSizeOfObjects) {
  v8_flags.stress_concurrent_allocation.Set(false);

  // Disable LAB, such that calculations with SizeOfObjects() and object size
  // are correct.
  heap()->DisableInlineAllocation();

  // Get initial heap size after several full GCs, which will stabilize
  // the heap size and return with sweeping finished completely.
  {
    // In this test, we need to invoke GC without stack, otherwise some objects
    // may not be reclaimed because of conservative stack scanning.
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
    InvokeMemoryReducingMajorGCs();
    if (heap()->sweeping_in_progress()) {
      heap()->EnsureSweepingCompleted(
          Heap::SweepingForcedFinalizationMode::kV8Only,
          CompleteSweepingReason::kTesting);
    }
  }
  int initial_size = static_cast<int>(heap()->SizeOfObjects());

  {
    HandleScope scope(i_isolate());
    // Allocate objects on several different old-space pages so that
    // concurrent sweeper threads will be busy sweeping the old space on
    // subsequent GC runs.
    AlwaysAllocateScopeForTesting always_allocate(heap());
    int filler_size = static_cast<int>(FixedArray::SizeFor(8192));
    for (int i = 1; i <= 100; i++) {
      i_isolate()->factory()->NewFixedArray(8192, AllocationType::kOld);
      EXPECT_EQ(initial_size + i * filler_size,
                static_cast<int>(heap()->SizeOfObjects()));
    }
  }

  // The heap size should go back to initial size after a full GC, even
  // though sweeping didn't finish yet.
  {
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
    InvokeMajorGC();
  }
  // Normally sweeping would not be complete here, but no guarantees.
  EXPECT_EQ(initial_size, static_cast<int>(heap()->SizeOfObjects()));
  // Waiting for sweeper threads should not change heap size.
  if (heap()->sweeping_in_progress()) {
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
    heap()->EnsureSweepingCompleted(
        Heap::SweepingForcedFinalizationMode::kV8Only,
        CompleteSweepingReason::kTesting);
  }
  EXPECT_EQ(initial_size, static_cast<int>(heap()->SizeOfObjects()));
}

TEST_F(HeapTest, TestAlignmentCalculations) {
  // Maximum fill amounts are consistent.
  int maximum_double_misalignment = kDoubleSize - kTaggedSize;
  int max_word_fill = MainAllocator::GetMaximumFillToAlign(kTaggedAligned);
  EXPECT_EQ(0, max_word_fill);
  int max_double_fill = MainAllocator::GetMaximumFillToAlign(kDoubleAligned);
  EXPECT_EQ(maximum_double_misalignment, max_double_fill);
  int max_double_unaligned_fill =
      MainAllocator::GetMaximumFillToAlign(kDoubleUnaligned);
  EXPECT_EQ(maximum_double_misalignment, max_double_unaligned_fill);

  Address base = kNullAddress;
  int fill = 0;

  // Word alignment never requires fill.
  fill = MainAllocator::GetFillToAlign(base, kTaggedAligned);
  EXPECT_EQ(0, fill);
  fill = MainAllocator::GetFillToAlign(base + kTaggedSize, kTaggedAligned);
  EXPECT_EQ(0, fill);

  // No fill is required when address is double aligned.
  fill = MainAllocator::GetFillToAlign(base, kDoubleAligned);
  EXPECT_EQ(0, fill);
  // Fill is required if address is not double aligned.
  fill = MainAllocator::GetFillToAlign(base + kTaggedSize, kDoubleAligned);
  EXPECT_EQ(maximum_double_misalignment, fill);
  // kDoubleUnaligned has the opposite fill amounts.
  fill = MainAllocator::GetFillToAlign(base, kDoubleUnaligned);
  EXPECT_EQ(maximum_double_misalignment, fill);
  fill = MainAllocator::GetFillToAlign(base + kTaggedSize, kDoubleUnaligned);
  EXPECT_EQ(0, fill);
}

TEST_F(HeapTest, TestAlignedAllocation) {
  if (v8_flags.single_generation) return;
  // Double misalignment is 4 on 32-bit platforms or when pointer compression
  // is enabled, 0 on 64-bit ones when pointer compression is disabled.
  const intptr_t double_misalignment = kDoubleSize - kTaggedSize;
  Address start;
  Tagged<HeapObject> obj;
  Tagged<HeapObject> filler;
  if (double_misalignment) {
    MainAllocator* allocator = heap()->allocator()->new_space_allocator();

    // Make one allocation to force allocating an allocation area. Using
    // kDoubleSize to not change space alignment
    AllocationResult dummy =
        allocator->AllocateRaw(SafeHeapObjectSize(kDoubleSize), kDoubleAligned,
                               AllocationOrigin::kRuntime, AllocationHint());
    ASSERT_FALSE(dummy.IsFailure());
    heap()->CreateFillerObjectAt(dummy.ToObjectChecked().address(),
                                 kDoubleSize);

    // Allocate a pointer sized object that must be double aligned at an
    // aligned address.
    start = allocator->AlignTopForTesting(kDoubleAligned, 0);
    obj = AllocateAligned(heap(), allocator, kTaggedSize, kDoubleAligned);
    EXPECT_TRUE(IsAligned(obj.address(), kDoubleAlignment));
    // There is no filler.
    EXPECT_EQ(start, obj.address());

    // Allocate a second pointer sized object that must be double aligned at an
    // unaligned address.
    start = allocator->AlignTopForTesting(kDoubleAligned, kTaggedSize);
    obj = AllocateAligned(heap(), allocator, kTaggedSize, kDoubleAligned);
    EXPECT_TRUE(IsAligned(obj.address(), kDoubleAlignment));
    // There is a filler object before the object.
    filler = HeapObject::FromAddress(start);
    EXPECT_NE(obj, filler);
    EXPECT_TRUE(IsFreeSpaceOrFiller(filler));
    EXPECT_EQ(filler->Size(), kTaggedSize);
    EXPECT_EQ(start + double_misalignment, obj.address());

    // Similarly for kDoubleUnaligned.
    start = allocator->AlignTopForTesting(kDoubleUnaligned, 0);
    obj = AllocateAligned(heap(), allocator, kTaggedSize, kDoubleUnaligned);
    EXPECT_TRUE(IsAligned(obj.address() + kTaggedSize, kDoubleAlignment));
    EXPECT_EQ(start, obj.address());

    start = allocator->AlignTopForTesting(kDoubleUnaligned, kTaggedSize);
    obj = AllocateAligned(heap(), allocator, kTaggedSize, kDoubleUnaligned);
    EXPECT_TRUE(IsAligned(obj.address() + kTaggedSize, kDoubleAlignment));
    // There is a filler object before the object.
    filler = HeapObject::FromAddress(start);
    EXPECT_NE(obj, filler);
    EXPECT_TRUE(IsFreeSpaceOrFiller(filler));
    EXPECT_EQ(filler->Size(), kTaggedSize);
    EXPECT_EQ(start + kTaggedSize, obj.address());
  }
}

// Test the case where allocation must be done from the free list, so filler
// may precede or follow the object.
TEST_F(HeapTest, TestAlignedOverAllocation) {
  if (v8_flags.stress_concurrent_allocation) return;
  ManualGCScope manual_gc_scope(i_isolate());
  // Test checks for fillers before and behind objects and requires a fresh
  // page and empty free list.
  AbandonCurrentlyFreeMemory(heap()->old_space());
  // Allocate a dummy object to properly set up the linear allocation info.
  AllocationResult dummy =
      heap()->allocator()->old_space_allocator()->AllocateRaw(
          SafeHeapObjectSize(kTaggedSize), kTaggedAligned,
          AllocationOrigin::kRuntime, AllocationHint());
  ASSERT_FALSE(dummy.IsFailure());
  heap()->CreateFillerObjectAt(dummy.ToObjectChecked().address(), kTaggedSize);

  // Double misalignment is 4 on 32-bit platforms or when pointer compression
  // is enabled, 0 on 64-bit ones when pointer compression is disabled.
  const intptr_t double_misalignment = kDoubleSize - kTaggedSize;
  Address start;
  Tagged<HeapObject> obj;
  Tagged<HeapObject> filler;
  if (double_misalignment) {
    start = AlignOldSpace(heap(), kDoubleAligned, 0);
    obj = AllocateAligned(heap(), heap()->allocator()->old_space_allocator(),
                          kTaggedSize, kDoubleAligned);
    // The object is aligned.
    EXPECT_TRUE(IsAligned(obj.address(), kDoubleAlignment));
    // Try the opposite alignment case.
    start = AlignOldSpace(heap(), kDoubleAligned, kTaggedSize);
    obj = AllocateAligned(heap(), heap()->allocator()->old_space_allocator(),
                          kTaggedSize, kDoubleAligned);
    EXPECT_TRUE(IsAligned(obj.address(), kDoubleAlignment));
    filler = HeapObject::FromAddress(start);
    EXPECT_NE(obj, filler);
    EXPECT_TRUE(IsFreeSpaceOrFiller(filler));
    EXPECT_EQ(kTaggedSize, filler->Size());

    // Similarly for kDoubleUnaligned.
    start = AlignOldSpace(heap(), kDoubleUnaligned, 0);
    obj = AllocateAligned(heap(), heap()->allocator()->old_space_allocator(),
                          kTaggedSize, kDoubleUnaligned);
    // The object is aligned.
    EXPECT_TRUE(IsAligned(obj.address() + kTaggedSize, kDoubleAlignment));
    // Try the opposite alignment case.
    start = AlignOldSpace(heap(), kDoubleUnaligned, kTaggedSize);
    obj = AllocateAligned(heap(), heap()->allocator()->old_space_allocator(),
                          kTaggedSize, kDoubleUnaligned);
    EXPECT_TRUE(IsAligned(obj.address() + kTaggedSize, kDoubleAlignment));
    filler = HeapObject::FromAddress(start);
    EXPECT_NE(obj, filler);
    EXPECT_TRUE(IsFreeSpaceOrFiller(filler));
    EXPECT_EQ(kTaggedSize, filler->Size());
  }
}

#ifdef DEBUG
TEST_F(HeapTest, TransitionArrayShrinksDuringAllocToZero) {
  v8_flags.retain_maps_for_n_gc.Set(0);
  v8_flags.stress_compaction.Set(false);
  v8_flags.stress_incremental_marking.Set(false);
  v8_flags.allow_natives_syntax.Set(true);

  static const int transitions_count = 10;
  RunJS("function F() { }");
  {
    AlwaysAllocateScopeForTesting always_allocate(heap());
    for (int i = 0; i < transitions_count; i++) {
      std::array<char, 64> buffer;
      base::SNPrintF(buffer, "var o = new F; o.prop%d = %d;", i, i);
      RunJS(buffer.data());
    }
  }
  RunJS("var root = new F;");
  DirectHandle<JSObject> root = RunJS<JSObject>("root");

  // Count number of live transitions before marking.
  int transitions_before =
      TransitionsAccessor(i_isolate(), root->map()).NumberOfTransitions();
  EXPECT_EQ(transitions_count, transitions_before);

  // Get rid of o
  RunJS(
      "o = new F;"
      "root = new F");
  root = RunJS<JSObject>("root");

  DirectHandle<String> prop_name = factory()->InternalizeUtf8String("funny");
  DirectHandle<Smi> twenty_three(Smi::FromInt(23), i_isolate());
  HeapAllocator::SetAllocationGcInterval(2);
  v8_flags.gc_global.Set(true);
  heap()->set_allocation_timeout(2);
  Object::SetProperty(i_isolate(), root, prop_name, twenty_three).Check();
  {
    // We need to invoke GC without stack, otherwise some objects may not be
    // reclaimed because of conservative stack scanning.
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
    InvokeMinorGC();
  }

  // Count number of live transitions after marking. Note that one transition
  // is left, because 'o' still holds an instance of one transition target.
  int transitions_after =
      TransitionsAccessor(i_isolate(), Cast<Map>(root->map()->GetBackPointer()))
          .NumberOfTransitions();
  EXPECT_EQ(1, transitions_after);
}

TEST_F(HeapTest, TransitionArrayShrinksDuringAllocToOne) {
  v8_flags.retain_maps_for_n_gc.Set(0);
  v8_flags.stress_compaction.Set(false);
  v8_flags.stress_incremental_marking.Set(false);
  v8_flags.allow_natives_syntax.Set(true);

  static const int transitions_count = 10;
  RunJS("function F() {}");
  {
    AlwaysAllocateScopeForTesting always_allocate(heap());
    for (int i = 0; i < transitions_count; i++) {
      std::array<char, 64> buffer;
      base::SNPrintF(buffer, "var o = new F; o.prop%d = %d;", i, i);
      RunJS(buffer.data());
    }
  }
  RunJS("var root = new F;");
  DirectHandle<JSObject> root = RunJS<JSObject>("root");

  // Count number of live transitions before marking.
  int transitions_before =
      TransitionsAccessor(i_isolate(), root->map()).NumberOfTransitions();
  EXPECT_EQ(transitions_count, transitions_before);

  root = RunJS<JSObject>("root");
  DirectHandle<String> prop_name = factory()->InternalizeUtf8String("funny");
  DirectHandle<Smi> twenty_three(Smi::FromInt(23), i_isolate());
  HeapAllocator::SetAllocationGcInterval(2);
  v8_flags.gc_global.Set(true);
  heap()->set_allocation_timeout(2);
  Object::SetProperty(i_isolate(), root, prop_name, twenty_three).Check();
  {
    // We need to invoke GC without stack, otherwise some objects may not be
    // reclaimed because of conservative stack scanning.
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
    InvokeMinorGC();
  }

  // Count number of live transitions after marking. Note that one transition
  // is left, because 'o' still holds an instance of one transition target.
  int transitions_after =
      TransitionsAccessor(i_isolate(), Cast<Map>(root->map()->GetBackPointer()))
          .NumberOfTransitions();
  EXPECT_EQ(2, transitions_after);
}

TEST_F(HeapTest, TransitionArrayShrinksDuringAllocToOnePropertyFound) {
  v8_flags.retain_maps_for_n_gc.Set(0);
  v8_flags.stress_compaction.Set(false);
  v8_flags.stress_incremental_marking.Set(false);
  v8_flags.allow_natives_syntax.Set(true);

  static const int transitions_count = 10;
  RunJS("function F() {}");
  {
    AlwaysAllocateScopeForTesting always_allocate(heap());
    for (int i = 0; i < transitions_count; i++) {
      std::array<char, 64> buffer;
      base::SNPrintF(buffer, "var o = new F; o.prop%d = %d;", i, i);
      RunJS(buffer.data());
    }
  }
  RunJS("var root = new F;");
  Handle<JSObject> root = RunJS<JSObject>("root");

  // Count number of live transitions before marking.
  int transitions_before =
      TransitionsAccessor(i_isolate(), root->map()).NumberOfTransitions();
  EXPECT_EQ(transitions_count, transitions_before);

  root = RunJS<JSObject>("root");
  DirectHandle<String> prop_name = factory()->InternalizeUtf8String("prop9");
  DirectHandle<Smi> twenty_three(Smi::FromInt(23), i_isolate());
  HeapAllocator::SetAllocationGcInterval(0);
  v8_flags.gc_global.Set(true);
  heap()->set_allocation_timeout(0);
  Object::SetProperty(i_isolate(), root, prop_name, twenty_three).Check();
  {
    // We need to invoke GC without stack, otherwise some objects may not be
    // reclaimed because of conservative stack scanning.
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
    InvokeMajorGC();
  }

  // Count number of live transitions after marking. Note that one transition
  // is left, because 'o' still holds an instance of one transition target.
  int transitions_after =
      TransitionsAccessor(i_isolate(), Cast<Map>(root->map()->GetBackPointer()))
          .NumberOfTransitions();
  EXPECT_EQ(1, transitions_after);
}
#endif  // DEBUG

TEST_F(HeapTest, ReleaseOverReservedPages) {
  if (!v8_flags.compact) return;
  v8_flags.trace_gc.Set(true);
  // The optimizer can allocate stuff, messing up the test.
#if !defined(V8_LITE_MODE) && defined(V8_ENABLE_TURBOFAN)
  v8_flags.turbofan.Set(false);
#endif  // !defined(V8_LITE_MODE) && defined(V8_ENABLE_TURBOFAN)
  // - Parallel compaction increases fragmentation, depending on how existing
  //   memory is distributed. Since this is non-deterministic because of
  //   concurrent sweeping, we disable it for this test.
  // - Concurrent sweeping adds non determinism, depending on when memory is
  //   available for further reuse.
  // - Fast evacuation of pages may result in a different page count in old
  //   space.
  ManualGCScope manual_gc_scope(i_isolate());
  v8_flags.page_promotion.Set(false);
  v8_flags.parallel_compaction.Set(false);
  // If there's snapshot available, we don't know whether 20 small arrays will
  // fit on the initial pages.
  if (!i_isolate()->snapshot_available()) return;
  Factory* factory = i_isolate()->factory();
  Heap* heap = this->heap();

  // Ensure that the young generation is empty.
  {
    // In this test, we need to invoke GC without stack, otherwise some objects
    // may not be reclaimed because of conservative stack scanning.
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap);
    EmptyNewSpaceUsingGC();
  }
  static const int number_of_test_pages = 20;

  // Prepare many pages with low live-bytes count.
  PagedSpace* old_space = heap->old_space();
  const int initial_page_count = old_space->CountTotalPages();
  const int overall_page_count = number_of_test_pages + initial_page_count;

  Global<v8::FixedArray> fixed_arrays[number_of_test_pages];
  {
    v8::HandleScope scope(v8_isolate());

    for (int i = 0; i < number_of_test_pages; i++) {
      AlwaysAllocateScopeForTesting always_allocate(heap);
      {
        DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap);
        SimulateFullSpace(old_space);
      }
      Handle<FixedArray> fixed_array =
          factory->NewFixedArray(1, AllocationType::kOld);
      fixed_arrays[i].Reset(v8_isolate(),
                            v8::Utils::FixedArrayToLocal(fixed_array));
    }
  }

  EXPECT_EQ(overall_page_count, old_space->CountTotalPages());

  DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap);

  // Triggering one GC will cause a lot of garbage to be discovered but
  // even spread across all allocated pages.
  InvokeMajorGC();
  EXPECT_GE(overall_page_count, old_space->CountTotalPages());

  // Triggering subsequent GCs should cause at least half of the pages
  // to be released to the OS after at most two cycles.
  InvokeMajorGC();
  EXPECT_GE(overall_page_count, old_space->CountTotalPages());
  InvokeMajorGC();
  EXPECT_GE(number_of_test_pages,
            (old_space->CountTotalPages() - initial_page_count) * 2);

  // Triggering a last-resort GC should cause all pages to be released to the
  // OS so that other processes can seize the memory.
  const int page_count_before_memory_reducing_gcs =
      old_space->CountTotalPages();
  InvokeMemoryReducingMajorGCs();
  // With precise object pinning, some pages may be pinned and thus not
  // evacuated. It is therefore not guaranteed that the page count can return
  // to the initial count.
  EXPECT_GE(v8_flags.precise_object_pinning
                ? page_count_before_memory_reducing_gcs
                : initial_page_count,
            old_space->CountTotalPages());
}

TEST_F(HeapTest, RememberedSet_InsertOnWriteBarrier) {
  if (v8_flags.single_generation) return;
  v8_flags.stress_concurrent_allocation.Set(false);  // For SealCurrentObjects.
  ManualGCScope manual_gc_scope(isolate());
  SealCurrentObjects();
  HandleScope scope(isolate());

  // Allocate an object in old space.
  DirectHandle<FixedArray> arr =
      factory()->NewFixedArray(3, AllocationType::kOld);

  // Add into 'arr' references to young objects.
  {
    HandleScope scope_inner(isolate());
    DirectHandle<Object> number = factory()->NewHeapNumber(42);
    arr->set(0, *number);
    arr->set(1, *number);
    arr->set(2, *number);
    DirectHandle<Object> number_other = factory()->NewHeapNumber(24);
    arr->set(2, *number_other);
  }
  // Remembered sets track *slots* pages with cross-generational pointers, so
  // must have recorded three of them each exactly once.
  EXPECT_EQ(size_t{3}, GetRememberedSetSize<OLD_TO_NEW>(isolate(), *arr));
}

TEST_F(HeapTest, RememberedSet_InsertInLargePage) {
  if (v8_flags.single_generation) return;
  v8_flags.stress_concurrent_allocation.Set(false);  // For SealCurrentObjects.
  ManualGCScope manual_gc_scope(isolate());
  Factory* factory = isolate()->factory();
  Heap* heap = isolate()->heap();
  SealCurrentObjects();
  HandleScope scope(isolate());

  // Allocate an object in Large space.
  const int count = std::max(FixedArray::kMaxRegularLength + 1, 128 * KB);
  DirectHandle<FixedArray> arr =
      factory->NewFixedArray(count, AllocationType::kOld);
  EXPECT_TRUE(heap->lo_space()->Contains(*arr));
  EXPECT_EQ(size_t{0}, GetRememberedSetSize<OLD_TO_NEW>(isolate(), *arr));

  // Create OLD_TO_NEW references from the large object so that the
  // corresponding slots end up in different SlotSets.
  {
    HandleScope short_lived(isolate());
    DirectHandle<Object> number = factory->NewHeapNumber(42);
    arr->set(0, *number);
    arr->set(count - 1, *number);
  }
  EXPECT_EQ(size_t{2}, GetRememberedSetSize<OLD_TO_NEW>(isolate(), *arr));
}

TEST_F(HeapTest, RememberedSet_RemoveStaleOnScavenge) {
  if (v8_flags.single_generation || v8_flags.stress_incremental_marking) return;
  v8_flags.stress_concurrent_allocation.Set(false);  // For SealCurrentObjects.
  ManualGCScope manual_gc_scope(isolate());
  Factory* factory = isolate()->factory();
  Heap* heap = isolate()->heap();
  SealCurrentObjects();
  HandleScope scope(isolate());

  // Allocate an object in old space and add into it references to young.
  DirectHandle<FixedArray> arr =
      factory->NewFixedArray(3, AllocationType::kOld);
  {
    HandleScope scope_inner(isolate());
    DirectHandle<Object> number = factory->NewHeapNumber(42);
    arr->set(0, *number);  // will be trimmed away
    arr->set(1, *number);  // will be replaced with #undefined
    arr->set(2, *number);  // will be promoted into old
  }
  EXPECT_EQ(size_t{3}, GetRememberedSetSize<OLD_TO_NEW>(isolate(), *arr));

  arr->set(1, ReadOnlyRoots(heap).undefined_value());
  DirectHandle<FixedArrayBase> tail(heap->LeftTrimFixedArray(*arr, 1),
                                    isolate());

  // The first slot should be removed from the remembered set since the length
  // is now in that place and represented as a uint32_t.
  EXPECT_EQ(size_t{2}, GetRememberedSetSize<OLD_TO_NEW>(isolate(), *tail));

  // Run GC to promote the remaining young object and fixup the stale entries in
  // the remembered set.
  EmptyNewSpaceUsingGC();
  EXPECT_EQ(size_t{0}, GetRememberedSetSize<OLD_TO_NEW>(isolate(), *tail));
}

// The OLD_TO_OLD remembered set is created temporary by GC and is cleared at
// the end of the pass. There is no way to observe it so the test only checks
// that compaction has happened and otherwise relies on code's self-validation.
TEST_F(HeapTest, RememberedSet_OldToOld) {
  if (v8_flags.stress_incremental_marking) return;
  v8_flags.stress_concurrent_allocation.Set(false);  // For SealCurrentObjects.
  ManualGCScope manual_gc_scope(isolate());
  ManualEvacuationCandidatesSelectionScope
      manual_evacuation_candidate_selection_scope(manual_gc_scope);
  SealCurrentObjects();

  v8::Global<v8::FixedArray> arr_global;
  Tagged<FixedArray> prev_location;
  {
    HandleScope scope(isolate());

    DirectHandle<FixedArray> arr =
        factory()->NewFixedArray(10, AllocationType::kOld);
    {
      HandleScope short_lived(isolate());
      factory()->NewFixedArray(100, AllocationType::kOld);
    }
    DirectHandle<Object> ref =
        factory()->NewFixedArray(100, AllocationType::kOld);
    arr->set(0, *ref);

    // To force compaction of the old space, fill it with garbage and start a
    // new page (so that the page with 'arr' becomes subject to compaction).
    {
      HandleScope short_lived(isolate());
      SimulateFullSpace(heap()->old_space());
      factory()->NewFixedArray(100, AllocationType::kOld);
    }

    ForceEvacuationCandidate(NormalPage::FromHeapObject(*arr));
    prev_location = *arr;
    arr_global.Reset(v8_isolate(), v8::Utils::FixedArrayToLocal(arr));
  }
  {
    // This GC pass will evacuate the page with 'arr'/'ref' so it will have to
    // create OLD_TO_OLD remembered set to track the reference.
    // We need to invoke GC without stack, otherwise no compaction is performed.
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
    InvokeMajorGC();
  }
  {
    v8::HandleScope scope(v8_isolate());
    DirectHandle<FixedArray> arr =
        v8::Utils::OpenDirectHandle(*arr_global.Get(v8_isolate()));
    EXPECT_NE(prev_location.ptr(), arr->ptr());
  }
}

TEST_F(HeapTest, RememberedSetRemoveRange) {
  if (v8_flags.single_generation) return;
  HandleScope scope(isolate());

  DirectHandle<FixedArray> array = factory()->NewFixedArray(
      NormalPage::kPageSize / kTaggedSize, AllocationType::kOld);
  MutablePage* chunk = MutablePage::FromHeapObject(isolate(), *array);
  EXPECT_EQ(chunk->owner_identity(), LO_SPACE);
  Address start = array->address();
  // Maps slot to boolean indicator of whether the slot should be in the set.
  std::map<Address, bool> slots;
  slots[start + 0] = true;
  slots[start + kTaggedSize] = true;
  slots[start + NormalPage::kPageSize - kTaggedSize] = true;
  slots[start + NormalPage::kPageSize] = true;
  slots[start + NormalPage::kPageSize + kTaggedSize] = true;
  slots[chunk->area_end() - kTaggedSize] = true;

  for (auto x : slots) {
    RememberedSet<OLD_TO_NEW>::Insert<AccessMode::ATOMIC>(
        chunk, chunk->Offset(x.first));
  }

  RememberedSet<OLD_TO_NEW>::Iterate(
      chunk,
      [&slots](MaybeObjectSlot slot) {
        EXPECT_TRUE(slots[slot.address()]);
        return KEEP_SLOT;
      },
      SlotSet::FREE_EMPTY_BUCKETS);

  RememberedSet<OLD_TO_NEW>::RemoveRange(chunk, start, start + kTaggedSize,
                                         SlotSet::FREE_EMPTY_BUCKETS);
  slots[start] = false;
  RememberedSet<OLD_TO_NEW>::Iterate(
      chunk,
      [&slots](MaybeObjectSlot slot) {
        EXPECT_TRUE(slots[slot.address()]);
        return KEEP_SLOT;
      },
      SlotSet::FREE_EMPTY_BUCKETS);

  RememberedSet<OLD_TO_NEW>::RemoveRange(chunk, start + kTaggedSize,
                                         start + NormalPage::kPageSize,
                                         SlotSet::FREE_EMPTY_BUCKETS);
  slots[start + kTaggedSize] = false;
  slots[start + NormalPage::kPageSize - kTaggedSize] = false;
  RememberedSet<OLD_TO_NEW>::Iterate(
      chunk,
      [&slots](MaybeObjectSlot slot) {
        EXPECT_TRUE(slots[slot.address()]);
        return KEEP_SLOT;
      },
      SlotSet::FREE_EMPTY_BUCKETS);

  RememberedSet<OLD_TO_NEW>::RemoveRange(
      chunk, start, start + NormalPage::kPageSize + kTaggedSize,
      SlotSet::FREE_EMPTY_BUCKETS);
  slots[start + NormalPage::kPageSize] = false;
  RememberedSet<OLD_TO_NEW>::Iterate(
      chunk,
      [&slots](MaybeObjectSlot slot) {
        EXPECT_TRUE(slots[slot.address()]);
        return KEEP_SLOT;
      },
      SlotSet::FREE_EMPTY_BUCKETS);

  RememberedSet<OLD_TO_NEW>::RemoveRange(chunk, chunk->area_end() - kTaggedSize,
                                         chunk->area_end(),
                                         SlotSet::FREE_EMPTY_BUCKETS);
  slots[chunk->area_end() - kTaggedSize] = false;
  RememberedSet<OLD_TO_NEW>::Iterate(
      chunk,
      [&slots](MaybeObjectSlot slot) {
        EXPECT_TRUE(slots[slot.address()]);
        return KEEP_SLOT;
      },
      SlotSet::FREE_EMPTY_BUCKETS);
}

TEST_F(HeapTest, Regress670675) {
  if (!v8_flags.incremental_marking) return;
  ManualGCScope manual_gc_scope(isolate());
  HandleScope scope(isolate());
  Heap* heap = this->heap();
  Isolate* isolate = this->isolate();
  InvokeMajorGC();

  heap->EnsureSweepingCompleted(
      Heap::SweepingForcedFinalizationMode::kUnifiedHeap,
      CompleteSweepingReason::kTesting);
  heap->tracer()->StopFullCycleIfFinished();
  IncrementalMarking* marking = heap->incremental_marking();
  if (marking->IsStopped()) {
    SafepointScope safepoint_scope(isolate,
                                   kGlobalSafepointForSharedSpaceIsolate);
    heap->tracer()->StartCycle(
        GarbageCollector::MARK_COMPACTOR, GarbageCollectionReason::kTesting,
        "collector unittest", GCTracer::MarkingType::kIncremental);
    marking->Start(GarbageCollectionReason::kTesting, "testing");
  }
  size_t array_length = 128 * KB;
  size_t n = OldGenerationSpaceAvailable() / array_length;
  for (size_t i = 0; i < n + 60; i++) {
    {
      HandleScope inner_scope(isolate);
      isolate->factory()->NewFixedArray(static_cast<int>(array_length),
                                        AllocationType::kOld);
    }
    if (marking->IsStopped()) break;
    marking->AdvanceForTesting(v8::base::TimeDelta::FromMillisecondsD(0.1));
  }
  EXPECT_TRUE(marking->IsStopped());
}

TEST_F(HeapTest, RegressMissingWriteBarrierInAllocate) {
  if (!v8_flags.incremental_marking) return;
  ManualGCScope manual_gc_scope(isolate());
  v8::HandleScope scope(v8_isolate());
  Isolate* iso = isolate();
  InvokeMajorGC();
  SimulateIncrementalMarking(false);
  DirectHandle<Map> map;
  {
    AlwaysAllocateScopeForTesting always_allocate(heap());
    map = factory()->NewContextfulMapForCurrentContext(JS_OBJECT_TYPE,
                                                       JSObject::kHeaderSize);
  }
  EXPECT_TRUE(heap()->incremental_marking()->black_allocation());
  DirectHandle<JSObject> object;
  {
    AlwaysAllocateScopeForTesting always_allocate(heap());
    object = direct_handle(
        Cast<JSObject>(factory()->NewForTest(map, AllocationType::kOld)), iso);
  }
  // Initialize backing stores to ensure object is valid.
  ReadOnlyRoots roots(iso);
  object->set_raw_properties_or_hash(roots.empty_property_array(),
                                     SKIP_WRITE_BARRIER);
  object->set_elements(roots.empty_fixed_array(), SKIP_WRITE_BARRIER);

  // The object is black. If Factory::New sets the map without write-barrier,
  // then the map is white and will be freed prematurely.
  SimulateIncrementalMarking(true);
  InvokeMajorGC();
  if (heap()->sweeping_in_progress()) {
    heap()->EnsureSweepingCompleted(
        Heap::SweepingForcedFinalizationMode::kV8Only,
        CompleteSweepingReason::kTesting);
  }
  EXPECT_TRUE(IsMap(object->map()));
}

TEST_F(HeapTest, MarkCompactEpochCounter) {
  if (!v8_flags.incremental_marking) return;
  ManualGCScope manual_gc_scope(isolate());

  unsigned epoch0 = heap()->mark_compact_collector()->epoch();
  InvokeMajorGC();
  unsigned epoch1 = heap()->mark_compact_collector()->epoch();
  EXPECT_EQ(epoch0 + 1, epoch1);
  SimulateIncrementalMarking();
  InvokeMajorGC();
  unsigned epoch2 = heap()->mark_compact_collector()->epoch();
  EXPECT_EQ(epoch1 + 1, epoch2);
  InvokeMinorGC();
  unsigned epoch3 = heap()->mark_compact_collector()->epoch();
  EXPECT_EQ(epoch2, epoch3);
}

TEST_F(TestWithPlatform, ReinitializeStringHashSeed) {
  // Enable rehashing and create an isolate and context.
  v8_flags.rehash_snapshot.Set(true);
  std::unique_ptr<v8::ArrayBuffer::Allocator> allocator(
      v8::ArrayBuffer::Allocator::NewDefaultAllocator());
  for (int i = 1; i < 3; i++) {
    v8_flags.hash_seed.Set(1337 * i);
    v8::Isolate::CreateParams create_params;
    create_params.array_buffer_allocator = allocator.get();
    v8::Isolate* isolate = v8::Isolate::New(create_params);
    {
      v8::Isolate::Scope isolate_scope(isolate);
      EXPECT_EQ(static_cast<uint64_t>(1337 * i),
                HashSeed(reinterpret_cast<Isolate*>(isolate)).seed());
      v8::HandleScope handle_scope(isolate);
      v8::Local<v8::Context> context = v8::Context::New(isolate);
      EXPECT_FALSE(context.IsEmpty());
      v8::Context::Scope context_scope(context);
    }
    isolate->Dispose();
  }
}

TEST_F(HeapTest, LargeObjectSlotRecording) {
  if (!v8_flags.incremental_marking) return;
  if (!v8_flags.compact) return;
  ManualGCScope manual_gc_scope(isolate());
  ManualEvacuationCandidatesSelectionScope
      manual_evacuation_candidate_selection_scope(manual_gc_scope);

  const int size = std::max(1000000, kMaxRegularHeapObjectSize + KB);
  const int kStep = size / 10;

  v8::Global<v8::FixedArray> lit_global;
  v8::Global<v8::FixedArray> lo_global;
  Tagged<FixedArray> old_location;
  {
    HandleScope scope(isolate());

    // Create an object on an evacuation candidate.
    SimulateFullSpace(heap()->old_space());
    IndirectHandle<FixedArray> lit =
        factory()->NewFixedArray(4, AllocationType::kOld);
    MutablePage::FromHeapObject(isolate(), *lit)
        ->set_forced_evacuation_candidate_for_testing(true);
    old_location = *lit;

    // Allocate a large object.
    EXPECT_LT(kMaxRegularHeapObjectSize, size);
    IndirectHandle<FixedArray> lo =
        factory()->NewFixedArray(size, AllocationType::kOld);
    EXPECT_TRUE(heap()->lo_space()->Contains(*lo));

    // Start incremental marking to activate write barrier.
    SimulateIncrementalMarking(false);

    // Create references from the large object to the object on the evacuation
    // candidate.
    for (int i = 0; i < size; i += kStep) {
      lo->set(i, *lit);
      EXPECT_EQ(lo->get(i), old_location);
    }

    SimulateIncrementalMarking(true);
    lit_global.Reset(v8_isolate(), Utils::FixedArrayToLocal(lit));
    lo_global.Reset(v8_isolate(), Utils::FixedArrayToLocal(lo));
  }

  // Move the evacuation candidate object.
  {
    // We need to invoke GC without stack, otherwise no compaction is performed.
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
    InvokeMajorGC();
  }

  {
    v8::HandleScope scope(v8_isolate());
    IndirectHandle<FixedArray> lit =
        Utils::OpenHandle(*lit_global.Get(v8_isolate()));
    IndirectHandle<FixedArray> lo =
        Utils::OpenHandle(*lo_global.Get(v8_isolate()));
    // Verify that the pointers in the large object got updated.
    for (int i = 0; i < size; i += kStep) {
      EXPECT_EQ(lo->get(i).ptr(), lit->ptr());
      EXPECT_NE(lo->get(i).ptr(), old_location.ptr());
    }
  }
}

TEST_F(HeapTest, PersistentHandles) {
  Isolate* isolate = i_isolate();
  Heap* heap = isolate->heap();
  v8::HandleScope scope(v8_isolate());
  HandleScopeData* data = isolate->handle_scope_data();
  IndirectHandle<Object> init(ReadOnlyRoots(heap).empty_string(), isolate);
  while (data->next < data->limit) {
    IndirectHandle<Object> obj(ReadOnlyRoots(heap).empty_string(), isolate);
  }
  // An entire block of handles has been filled.
  // Next handle would require a new block.
  EXPECT_EQ(data->next, data->limit);

  PersistentHandlesScope persistent(isolate);
  class DummyVisitor : public RootVisitor {
   public:
    void VisitRootPointers(Root root, const char* description,
                           FullObjectSlot start, FullObjectSlot end) override {}
  } visitor;
  isolate->handle_scope_implementer()->Iterate(&visitor);
  persistent.Detach();
}

namespace {
void TestFillersFromPersistentHandles(HeapTest* test, bool promote) {
  // We assume that the fillers can only arise when left-trimming arrays.
  Isolate* isolate = test->i_isolate();
  ManualGCScope manual_gc_scope(isolate);
  Heap* heap = test->heap();
  v8::HandleScope scope(test->v8_isolate());

  const size_t n = 10;
  DirectHandle<FixedArray> array = test->factory()->NewFixedArray(n);

  if (promote) {
    // Age the array so it's ready for promotion on next GC.
    test->InvokeMinorGC();
  }
  EXPECT_TRUE(HeapLayout::InYoungGeneration(*array));

  PersistentHandlesScope persistent_scope(isolate);

  // Trim the array three times to different sizes so all kinds of fillers are
  // created and tracked by the persistent handles.
  DirectHandle<FixedArrayBase> filler_1(*array, isolate);
  DirectHandle<FixedArrayBase> filler_2(heap->LeftTrimFixedArray(*filler_1, 1),
                                        isolate);
  DirectHandle<FixedArrayBase> filler_3(heap->LeftTrimFixedArray(*filler_2, 2),
                                        isolate);
  DirectHandle<FixedArrayBase> tail(heap->LeftTrimFixedArray(*filler_3, 3),
                                    isolate);

  std::unique_ptr<PersistentHandles> persistent_handles(
      persistent_scope.Detach());

  // GC should retain the trimmed array but drop all of the three fillers.
  test->InvokeMinorGC();
  if (!v8_flags.single_generation) {
    if (promote) {
      EXPECT_TRUE(heap->InOldSpace(*tail));
    } else {
      EXPECT_TRUE(HeapLayout::InYoungGeneration(*tail));
    }
  }
  EXPECT_EQ(n - 6, static_cast<size_t>(tail->length().value()));
  EXPECT_FALSE(IsHeapObject(*filler_1));
  EXPECT_FALSE(IsHeapObject(*filler_2));
  EXPECT_FALSE(IsHeapObject(*filler_3));
}
}  // namespace

TEST_F(HeapTest, DoNotEvacuateFillersFromPersistentHandles) {
  if (v8_flags.single_generation || v8_flags.move_object_start) return;
  TestFillersFromPersistentHandles(this, false /*promote*/);
}

TEST_F(HeapTest, DoNotPromoteFillersFromPersistentHandles) {
  if (v8_flags.single_generation || v8_flags.move_object_start) return;
  TestFillersFromPersistentHandles(this, true /*promote*/);
}

TEST_F(HeapTest, IncrementalMarkingStepMakesBigProgressWithLargeObjects) {
  if (!v8_flags.incremental_marking) return;
  ManualGCScope manual_gc_scope(i_isolate());
  RunJS(
      "function f(n) {"
      "    var a = new Array(n);"
      "    for (var i = 0; i < n; i += 100) a[i] = i;"
      "};"
      "f(10 * 1024 * 1024);");
  IncrementalMarking* marking = heap()->incremental_marking();
  if (marking->IsStopped()) {
    heap()->StartIncrementalMarking(GCFlag::kNoFlags,
                                    GarbageCollectionReason::kTesting);
  }
  SimulateIncrementalMarking();
  EXPECT_TRUE(marking->IsMarkingComplete());
}

TEST_F(HeapTest, DisableInlineAllocation) {
  v8_flags.allow_natives_syntax.Set(true);
  RunJS(
      "function test() {"
      "  var x = [];"
      "  for (var i = 0; i < 10; i++) {"
      "    x[i] = [ {}, [1,2,3], [1,x,3] ];"
      "  }"
      "}"
      "function run() {"
      "  %PrepareFunctionForOptimization(test);"
      "  %OptimizeFunctionOnNextCall(test);"
      "  test();"
      "  %DeoptimizeFunction(test);"
      "}");

  // Warm-up with inline allocation enabled.
  RunJS("test(); test(); run();");

  // Run test with inline allocation disabled.
  heap()->DisableInlineAllocation();
  RunJS("run()");

  // Run test with inline allocation re-enabled.
  heap()->EnableInlineAllocation();
  RunJS("run()");
}

namespace {
void CountAllocationSites(Heap* heap, int* top_level_count, int* nested_count) {
  int total = 0;
  int nested = 0;
  HeapObjectIterator iterator(heap);
  for (Tagged<HeapObject> obj = iterator.Next(); !obj.is_null();
       obj = iterator.Next()) {
    Tagged<AllocationSite> site;
    if (TryCast(obj, &site)) {
      total++;
      if (IsAllocationSite(site->nested_site())) {
        nested++;
      }
    }
  }
  *top_level_count = total - nested;
  *nested_count = nested;
}

int AllocationSitesCount(Heap* heap) {
  int top_level_count = 0;
  int nested_count = 0;
  CountAllocationSites(heap, &top_level_count, &nested_count);
  return top_level_count;
}

int NestedAllocationSiteCount(Heap* heap) {
  int top_level_count = 0;
  int nested_count = 0;
  CountAllocationSites(heap, &top_level_count, &nested_count);
  return nested_count;
}

void CheckNumberOfAllocations(HeapTest* test, const char* source,
                              int expected_full_alloc,
                              int expected_nested_alloc) {
  int prev_fat_alloc_count = AllocationSitesCount(test->heap());
  int prev_nested_alloc_count = NestedAllocationSiteCount(test->heap());

  test->RunJS(source);

  int fat_alloc_sites =
      AllocationSitesCount(test->heap()) - prev_fat_alloc_count;
  int nested_alloc_sites =
      NestedAllocationSiteCount(test->heap()) - prev_nested_alloc_count;

  EXPECT_EQ(expected_full_alloc, fat_alloc_sites);
  EXPECT_EQ(expected_nested_alloc, nested_alloc_sites);
}
}  // namespace

TEST_F(HeapTest, AllocationSiteCacheForTrackedArray) {
  if (!V8_ALLOCATION_SITE_TRACKING_BOOL || v8_flags.single_generation) {
    GTEST_SKIP();
  }
  ManualGCScope manual_gc_scope(i_isolate());
  Isolate* isolate = i_isolate();
  HandleScope scope(isolate);

  DirectHandle<AllocationSite> site = isolate->factory()->NewAllocationSite();
  DirectHandle<AllocationSite> other_site =
      isolate->factory()->NewAllocationSite();
  DirectHandle<Map> array_map(
      isolate->raw_native_context()->GetInitialJSArrayMap(PACKED_SMI_ELEMENTS),
      isolate);
  DirectHandle<JSArray> tracked_array =
      Cast<JSArray>(isolate->factory()->NewJSObjectFromMap(
          array_map, AllocationType::kYoung, site));
  tracked_array->set_length(Smi::zero());
  Tagged<AllocationSite> cached_site;
  EXPECT_TRUE(
      isolate->allocation_site_cache()->Lookup(*tracked_array, &cached_site));
  EXPECT_EQ(cached_site, *site);

  DirectHandle<JSArray> old_array =
      Cast<JSArray>(isolate->factory()->NewJSObjectFromMap(
          array_map, AllocationType::kOld, site));
  old_array->set_length(Smi::zero());
  EXPECT_FALSE(
      isolate->allocation_site_cache()->Lookup(*old_array, &cached_site));

  // Minor GC prologue clears the cache.
  InvokeMinorGC();
  EXPECT_FALSE(
      isolate->allocation_site_cache()->Lookup(*tracked_array, &cached_site));

  // Direct slot collision overwrite: by the pigeonhole principle, at most
  // AllocationSiteCache::kSize + 1 allocations produce two JSArrays mapping to
  // the same cache index.
  DirectHandle<JSArray> seen_by_index[AllocationSiteCache::kSize];
  DirectHandle<JSArray> first_colliding;
  DirectHandle<JSArray> second_colliding;
  for (int i = 0; i <= AllocationSiteCache::kSize; ++i) {
    DirectHandle<JSArray> candidate =
        Cast<JSArray>(isolate->factory()->NewJSObjectFromMap(
            array_map, AllocationType::kYoung));
    candidate->set_length(Smi::zero());
    size_t idx = AllocationSiteCache::ComputeIndex(*candidate);
    if (!seen_by_index[idx].is_null() &&
        AllocationSiteCache::ComputeIndex(*seen_by_index[idx]) == idx) {
      first_colliding = seen_by_index[idx];
      second_colliding = candidate;
      break;
    }
    seen_by_index[idx] = candidate;
  }
  ASSERT_FALSE(first_colliding.is_null());
  ASSERT_FALSE(second_colliding.is_null());
  EXPECT_EQ(AllocationSiteCache::ComputeIndex(*first_colliding),
            AllocationSiteCache::ComputeIndex(*second_colliding));

  isolate->allocation_site_cache()->Update(*first_colliding, *site);
  EXPECT_TRUE(
      isolate->allocation_site_cache()->Lookup(*first_colliding, &cached_site));
  EXPECT_EQ(cached_site, *site);

  isolate->allocation_site_cache()->Update(*second_colliding, *other_site);
  EXPECT_FALSE(
      isolate->allocation_site_cache()->Lookup(*first_colliding, &cached_site));
  EXPECT_TRUE(isolate->allocation_site_cache()->Lookup(*second_colliding,
                                                       &cached_site));
  EXPECT_EQ(cached_site, *other_site);

  // Major GC prologue also clears the cache.
  InvokeMajorGC();
  EXPECT_FALSE(isolate->allocation_site_cache()->Lookup(*second_colliding,
                                                        &cached_site));
}

TEST_F(HeapTest, AllocationSiteCachePopulatedFromCSA) {
  if (!V8_ALLOCATION_SITE_TRACKING_BOOL || v8_flags.single_generation) {
    GTEST_SKIP();
  }
  ManualGCScope manual_gc_scope(i_isolate());
  FlagScope<bool> allow_natives(&v8_flags.allow_natives_syntax, true);
  Isolate* isolate = i_isolate();
  v8::HandleScope scope(v8_isolate());
  v8::Local<v8::Context> context = v8::Context::New(v8_isolate());
  v8::Context::Scope context_scope(context);

  auto FindAllocationSite = [&](DirectHandle<JSFunction> fn) {
    CHECK(fn->has_feedback_vector());
    DirectHandle<FeedbackVector> vector(fn->feedback_vector(), isolate);
    FeedbackMetadataIterator iter(handle(vector->metadata(), isolate));
    while (iter.HasNext()) {
      FeedbackSlot slot = iter.Next();
      Tagged<MaybeObject> obj = vector->Get(slot);
      if (Tagged<HeapObject> heap_obj;
          obj.GetHeapObjectIfStrong(&heap_obj) && IsAllocationSite(heap_obj)) {
        return direct_handle(Cast<AllocationSite>(heap_obj), isolate);
      }
    }
    return DirectHandle<AllocationSite>();
  };

  // `[1, 2, 3]` creates its boilerplate on call 1 and runs CSA
  // `CreateShallowArrayLiteral` -> `CloneFastJSArray` from call 2 onward.
  RunJS(context,
        "function makeEmpty() { return []; }"
        "function makeShallow() { return [1, 2, 3]; }"
        "function makeConstructed() { return new Array(); }"
        "for (const f of [makeEmpty, makeShallow, makeConstructed]) {"
        "  %EnsureFeedbackVectorForFunction(f);"
        "  %NeverOptimizeFunction(f);"
        "  f();"
        "  f();"
        "}");

  const char* makers[] = {"makeEmpty", "makeShallow", "makeConstructed"};
  for (const char* name : makers) {
    v8::Local<v8::Function> v8_fn = v8::Local<v8::Function>::Cast(
        context->Global()->Get(context, NewString(name)).ToLocalChecked());
    DirectHandle<JSFunction> fn =
        Cast<JSFunction>(v8::Utils::OpenDirectHandle(*v8_fn));
    DirectHandle<AllocationSite> expected_site = FindAllocationSite(fn);
    ASSERT_FALSE(expected_site.is_null()) << name;
    if (std::string_view(name) == "makeShallow") {
      EXPECT_TRUE(expected_site->PointsToLiteral());
    }

    isolate->allocation_site_cache()->Clear();
    v8::Local<v8::Value> result =
        v8_fn->Call(context, context->Global(), 0, nullptr).ToLocalChecked();
    DirectHandle<JSArray> array =
        Cast<JSArray>(v8::Utils::OpenDirectHandle(*result));

    Tagged<AllocationSite> cached_site;
    EXPECT_TRUE(isolate->allocation_site_cache()->Lookup(*array, &cached_site))
        << name;
    EXPECT_EQ(cached_site, *expected_site) << name;
  }

  // Once an empty literal's AllocationSite reaches TERMINAL_FAST_ELEMENTS_KIND
  // (HOLEY_ELEMENTS), CreateEmptyArrayLiteral skips populating the cache.
  RunJS(context, "const holeyInit = makeEmpty(); holeyInit[10] = {};");
  isolate->allocation_site_cache()->Clear();
  DirectHandle<JSArray> holey_empty = RunJS<JSArray>(context, "makeEmpty()");
  EXPECT_EQ(holey_empty->GetElementsKind(), HOLEY_ELEMENTS);
  Tagged<AllocationSite> cached_site;
  EXPECT_FALSE(
      isolate->allocation_site_cache()->Lookup(*holey_empty, &cached_site));
}

TEST_F(HeapTest, EnsureAllocationSiteDependentCodesProcessed) {
  if (!V8_ALLOCATION_SITE_TRACKING_BOOL) {
    return;
  }
  v8_flags.allow_natives_syntax.Set(true);
  Isolate* isolate = i_isolate();
  Heap* heap = this->heap();
  GlobalHandles* global_handles = isolate->global_handles();

  if (!isolate->use_optimizer()) return;

  IndirectHandle<AllocationSite> site;
  {
    v8::HandleScope scope(v8_isolate());
    v8::Local<v8::Context> context = v8::Context::New(v8_isolate());
    v8::Context::Scope context_scope(context);

    int count = AllocationSitesCount(heap);
    RunJS(context,
          "var bar = function() { return (new Array()); };"
          "%PrepareFunctionForOptimization(bar);"
          "var a = bar();"
          "bar();"
          "bar();");

    // One allocation site should have been created.
    int new_count = AllocationSitesCount(heap);
    EXPECT_EQ(new_count, count + 1);

    RunJS(context, "%OptimizeFunctionOnNextCall(bar); bar();");

    IndirectHandle<JSFunction> bar_handle =
        Cast<JSFunction>(v8::Utils::OpenIndirectHandle(
            *v8::Local<v8::Function>::Cast(context->Global()
                                               ->Get(context, NewString("bar"))
                                               .ToLocalChecked())));
    Tagged<FeedbackVector> vector = bar_handle->feedback_vector();
    FeedbackMetadataIterator iter(handle(vector->metadata(), isolate));
    while (iter.HasNext()) {
      FeedbackSlot slot = iter.Next();
      Tagged<MaybeObject> obj = vector->Get(slot);
      if (Tagged<HeapObject> heap_obj;
          obj.GetHeapObjectIfStrong(&heap_obj) && IsAllocationSite(heap_obj)) {
        site = Cast<AllocationSite>(global_handles->Create(heap_obj));
        break;
      }
    }
    ASSERT_FALSE(site.is_null());

    // Expect a dependent code object for transitioning.
    Tagged<DependentCode> dependency = site->dependent_code();
    EXPECT_NE(dependency,
              DependentCode::empty_dependent_code(ReadOnlyRoots(isolate)));
    EXPECT_EQ(dependency->length().value(),
              static_cast<uint32_t>(DependentCode::kSlotsPerEntry));
    Tagged<MaybeObject> code =
        dependency->Get(0 + DependentCode::kCodeSlotOffset);
    EXPECT_TRUE(code.IsWeak());
    EXPECT_EQ(bar_handle->code(isolate),
              Cast<CodeWrapper>(code.GetHeapObjectAssumeWeak())->code(isolate));
    Tagged<Smi> groups =
        dependency->Get(0 + DependentCode::kGroupsSlotOffset).ToSmi();
    EXPECT_EQ(static_cast<DependentCode::DependencyGroups>(groups.value()),
              DependentCode::DependencyGroups(
                  DependentCode::kAllocationSiteTransitionChangedGroup));
  }

  // Now make sure that a gc should get rid of the function, even though we
  // still have the allocation site alive.
  for (int i = 0; i < 4; i++) {
    // We need to invoke GC without stack, otherwise some objects may not be
    // reclaimed because of conservative stack scanning.
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap);
    InvokeMajorGC();
  }

  // The site still exists because of our global handle, but the code is no
  // longer referred to by dependent_code().
  EXPECT_TRUE(site->dependent_code()->Get(0).IsCleared());
}

namespace {
void OptimizeEmptyFunction(TestWithHeapInternals* test, const char* name) {
  HandleScope inner_scope(test->i_isolate());
  std::array<char, 256> source;
  base::SNPrintF(source,
                 "function %s() { return 0; }"
                 "%%PrepareFunctionForOptimization(%s);"
                 "%s(); %s();"
                 "%%OptimizeFunctionOnNextCall(%s);"
                 "%s();",
                 name, name, name, name, name, name);
  test->RunJS(source.data());
}

// Count the number of native contexts in the weak list of native contexts.
int CountNativeContexts(Heap* heap) {
  int count = 0;
  Tagged<Object> object = heap->native_contexts_list();
  while (!IsUndefined(object)) {
    count++;
    object = Cast<Context>(object)->next_context_link();
  }
  return count;
}
}  // namespace

TEST_F(TestWithHeapInternals, TestInternalWeakLists) {
  v8_flags.allow_natives_syntax.Set(true);

  // Some flags turn Scavenge collections into Mark-sweep collections
  // and hence are incompatible with this test case.
  if (v8_flags.gc_global || v8_flags.stress_compaction ||
      v8_flags.stress_incremental_marking || v8_flags.single_generation ||
      v8_flags.stress_concurrent_allocation) {
    return;
  }
  v8_flags.retain_maps_for_n_gc.Set(0);

  static const int kNumTestContexts = 10;

  ManualGCScope manual_gc_scope(i_isolate());
  HandleScope scope(i_isolate());
  v8::Global<v8::Context> ctx[kNumTestContexts];
  if (!i_isolate()->use_optimizer()) return;

  EXPECT_EQ(0, CountNativeContexts(heap()));

  // Create a number of global contexts which get linked together.
  for (int i = 0; i < kNumTestContexts; i++) {
    // Create a handle scope so no contexts or function objects get stuck in the
    // outer handle scope.
    HandleScope new_scope(i_isolate());

    ctx[i].Reset(v8_isolate(), v8::Context::New(v8_isolate()));

    // Collect garbage that might have been created by one of the
    // installed extensions.
    i_isolate()->compilation_cache()->Clear();
    {
      // In this test, we need to invoke GC without stack, otherwise some
      // objects may not be reclaimed because of conservative stack scanning.
      DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
      InvokeMajorGC();
    }

    EXPECT_EQ(i + 1, CountNativeContexts(heap()));

    ctx[i].Get(v8_isolate())->Enter();

    OptimizeEmptyFunction(this, "f1");
    OptimizeEmptyFunction(this, "f2");
    OptimizeEmptyFunction(this, "f3");
    OptimizeEmptyFunction(this, "f4");
    OptimizeEmptyFunction(this, "f5");

    // Remove function f1, and
    RunJS("f1=null");

    // Scavenge treats these references as strong.
    for (int j = 0; j < 10; j++) {
      DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
      InvokeMinorGC();
    }

    // Mark compact handles the weak references.
    i_isolate()->compilation_cache()->Clear();
    {
      DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
      InvokeMajorGC();
    }

    // Get rid of f3 and f5 in the same way.
    RunJS("f3=null");
    {
      DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
      for (int j = 0; j < 10; j++) {
        InvokeMinorGC();
      }
      InvokeMajorGC();
    }
    RunJS("f5=null");
    {
      DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
      for (int j = 0; j < 10; j++) {
        InvokeMinorGC();
      }
      InvokeMajorGC();
    }
    ctx[i].Get(v8_isolate())->Exit();
  }

  // Force compilation cache cleanup.
  heap()->NotifyContextDisposed(true);
  {
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
    InvokeMajorGC();
  }

  // Dispose the native contexts one by one.
  for (int i = 0; i < kNumTestContexts; i++) {
    ctx[i].Reset();

    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());

    // Scavenge treats these references as strong.
    for (int j = 0; j < 10; j++) {
      InvokeMinorGC();
      EXPECT_EQ(kNumTestContexts - i, CountNativeContexts(heap()));
    }
    // Mark-compact handles the weak references.
    InvokeMajorGC();

    EXPECT_EQ(kNumTestContexts - i - 1, CountNativeContexts(heap()));
  }

  EXPECT_EQ(0, CountNativeContexts(heap()));
}

TEST_F(TestWithHeapInternals, CountForcedGC) {
  v8_flags.expose_gc.Set(true);
  v8::HandleScope scope(v8_isolate());
  v8::Local<v8::Context> new_context = v8::Context::New(v8_isolate());
  v8::Context::Scope context_scope(new_context);

  struct Counter {
    static int& value() {
      static int c = 0;
      return c;
    }
    static void Callback(v8::Isolate* isolate,
                         v8::Isolate::UseCounterFeature feature) {
      isolate->GetCurrentContext();
      if (feature == v8::Isolate::kForcedGC) value()++;
    }
  };
  Counter::value() = 0;

  i_isolate()->SetUseCounterCallback(Counter::Callback);

  const char* source = "gc();";
  RunJS(source);
  EXPECT_GT(Counter::value(), 0);
}

#ifdef OBJECT_PRINT
TEST_F(HeapTest, PrintSharedFunctionInfo) {
  v8::HandleScope scope(v8_isolate());
  const char* source =
      "f = function() { return 987654321; }\n"
      "g = function() { return 123456789; }\n";
  RunJS(source);
  DirectHandle<JSFunction> g = Cast<
      JSFunction>(v8::Utils::OpenDirectHandle(*v8::Local<v8::Function>::Cast(
      context()->Global()->Get(context(), NewString("g")).ToLocalChecked())));

  StdoutStream os;
  Print(g->shared(), os);
  os << std::endl;
}
#endif  // OBJECT_PRINT

TEST_F(HeapTest, IncrementalMarkingPreservesMonomorphicCallIC) {
  if (!v8_flags.use_ic) return;
  if (!v8_flags.incremental_marking) return;
  v8_flags.allow_natives_syntax.Set(true);
  v8::HandleScope scope(v8_isolate());
  v8::Local<v8::Value> fun1, fun2;
  {
    RunJS("function fun() {};");
    fun1 =
        context()->Global()->Get(context(), NewString("fun")).ToLocalChecked();
  }

  {
    RunJS("function fun() {};");
    fun2 =
        context()->Global()->Get(context(), NewString("fun")).ToLocalChecked();
  }

  // Prepare function f that contains type feedback for the two closures.
  EXPECT_TRUE(
      context()->Global()->Set(context(), NewString("fun1"), fun1).FromJust());
  EXPECT_TRUE(
      context()->Global()->Set(context(), NewString("fun2"), fun2).FromJust());
  RunJS(
      "function f(a, b) { a(); b(); } %EnsureFeedbackVectorForFunction(f); "
      "f(fun1, fun2);");

  DirectHandle<JSFunction> f = Cast<
      JSFunction>(v8::Utils::OpenDirectHandle(*v8::Local<v8::Function>::Cast(
      context()->Global()->Get(context(), NewString("f")).ToLocalChecked())));

  Handle<FeedbackVector> feedback_vector(f->feedback_vector(), i_isolate());
  FeedbackVectorHelper helper(feedback_vector);

  ASSERT_EQ(2, helper.slot_count());
  FeedbackSlot slot1 = helper.slot(0);
  FeedbackSlot slot2 = helper.slot(1);
  EXPECT_TRUE(feedback_vector->Get(slot1).IsWeak());
  EXPECT_TRUE(feedback_vector->Get(slot2).IsWeak());

  SimulateIncrementalMarking();
  InvokeMajorGC();

  EXPECT_TRUE(feedback_vector->Get(slot1).IsWeak());
  EXPECT_TRUE(feedback_vector->Get(slot2).IsWeak());
}

namespace {
void CheckIC(Isolate* isolate, DirectHandle<JSFunction> f, int slot_index,
             InlineCacheState desired_state) {
  Handle<FeedbackVector> vector(f->feedback_vector(), isolate);
  FeedbackVectorHelper helper(vector);
  ASSERT_LT(slot_index, helper.slot_count());
  FeedbackNexus nexus(isolate, vector, helper.slot(slot_index));
  EXPECT_EQ(nexus.ic_state(), desired_state);
}
}  // namespace

TEST_F(HeapTest, IncrementalMarkingPreservesMonomorphicIC) {
  if (!v8_flags.use_ic) return;
  if (!v8_flags.incremental_marking) return;
  v8_flags.allow_natives_syntax.Set(true);
  v8::HandleScope scope(v8_isolate());
  // Prepare function f that contains a monomorphic IC for object
  // originating from the same native context.
  RunJS(
      "function fun() { this.x = 1; }; var obj = new fun();"
      "%EnsureFeedbackVectorForFunction(f);"
      "function f(o) { return o.x; } f(obj); f(obj);");
  DirectHandle<JSFunction> f = Cast<
      JSFunction>(v8::Utils::OpenDirectHandle(*v8::Local<v8::Function>::Cast(
      context()->Global()->Get(context(), NewString("f")).ToLocalChecked())));

  CheckIC(i_isolate(), f, 0, InlineCacheState::MONOMORPHIC);

  SimulateIncrementalMarking();
  InvokeMajorGC();

  CheckIC(i_isolate(), f, 0, InlineCacheState::MONOMORPHIC);
}

TEST_F(HeapTest, IncrementalMarkingPreservesPolymorphicIC) {
  if (!v8_flags.use_ic) return;
  if (!v8_flags.incremental_marking) return;
  v8_flags.allow_natives_syntax.Set(true);
  v8::HandleScope scope(v8_isolate());
  v8::Local<v8::Value> obj1, obj2;

  {
    v8::EscapableHandleScope inner_scope(v8_isolate());
    v8::Local<v8::Context> env = v8::Context::New(v8_isolate());
    v8::Context::Scope context_scope(env);
    RunJS("function fun() { this.x = 1; }; var obj = new fun();");
    obj1 = inner_scope.Escape(
        env->Global()->Get(env, NewString("obj")).ToLocalChecked());
  }

  {
    v8::EscapableHandleScope inner_scope(v8_isolate());
    v8::Local<v8::Context> env = v8::Context::New(v8_isolate());
    v8::Context::Scope context_scope(env);
    RunJS("function fun() { this.x = 2; }; var obj = new fun();");
    obj2 = inner_scope.Escape(
        env->Global()->Get(env, NewString("obj")).ToLocalChecked());
  }

  // Prepare function f that contains a polymorphic IC for objects
  // originating from two different native contexts.
  EXPECT_TRUE(
      context()->Global()->Set(context(), NewString("obj1"), obj1).FromJust());
  EXPECT_TRUE(
      context()->Global()->Set(context(), NewString("obj2"), obj2).FromJust());
  RunJS(
      "function f(o) { return o.x; }; "
      "%EnsureFeedbackVectorForFunction(f);"
      "f(obj1); f(obj1); f(obj2);");
  DirectHandle<JSFunction> f = Cast<
      JSFunction>(v8::Utils::OpenDirectHandle(*v8::Local<v8::Function>::Cast(
      context()->Global()->Get(context(), NewString("f")).ToLocalChecked())));

  CheckIC(i_isolate(), f, 0, InlineCacheState::POLYMORPHIC);

  // Fire context dispose notification.
  SimulateIncrementalMarking();
  InvokeMajorGC();

  CheckIC(i_isolate(), f, 0, InlineCacheState::POLYMORPHIC);
}

TEST_F(HeapTest, ContextDisposeDoesntClearPolymorphicIC) {
  if (!v8_flags.use_ic) return;
  if (!v8_flags.incremental_marking) return;
  v8_flags.allow_natives_syntax.Set(true);
  v8::HandleScope scope(v8_isolate());
  v8::Local<v8::Value> obj1, obj2;

  {
    v8::EscapableHandleScope inner_scope(v8_isolate());
    v8::Local<v8::Context> env = v8::Context::New(v8_isolate());
    v8::Context::Scope context_scope(env);
    RunJS("function fun() { this.x = 1; }; var obj = new fun();");
    obj1 = inner_scope.Escape(
        env->Global()->Get(env, NewString("obj")).ToLocalChecked());
  }

  {
    v8::EscapableHandleScope inner_scope(v8_isolate());
    v8::Local<v8::Context> env = v8::Context::New(v8_isolate());
    v8::Context::Scope context_scope(env);
    RunJS("function fun() { this.x = 2; }; var obj = new fun();");
    obj2 = inner_scope.Escape(
        env->Global()->Get(env, NewString("obj")).ToLocalChecked());
  }

  // Prepare function f that contains a polymorphic IC for objects
  // originating from two different native contexts.
  EXPECT_TRUE(
      context()->Global()->Set(context(), NewString("obj1"), obj1).FromJust());
  EXPECT_TRUE(
      context()->Global()->Set(context(), NewString("obj2"), obj2).FromJust());
  RunJS(
      "function f(o) { return o.x; }; "
      "%EnsureFeedbackVectorForFunction(f);"
      "f(obj1); f(obj1); f(obj2);");
  DirectHandle<JSFunction> f = Cast<
      JSFunction>(v8::Utils::OpenDirectHandle(*v8::Local<v8::Function>::Cast(
      context()->Global()->Get(context(), NewString("f")).ToLocalChecked())));

  CheckIC(i_isolate(), f, 0, InlineCacheState::POLYMORPHIC);

  // Fire context dispose notification.
  v8_isolate()->ContextDisposedNotification(
      v8::ContextDependants::kSomeDependants);
  SimulateIncrementalMarking();
  InvokeMajorGC();

  CheckIC(i_isolate(), f, 0, InlineCacheState::POLYMORPHIC);
}

namespace {
class SourceResource : public v8::String::ExternalOneByteStringResource {
 public:
  explicit SourceResource(const char* data)
      : data_(data), length_(strlen(data)) {}

  void Dispose() override {
    DeleteArray(data_);
    data_ = nullptr;
  }

  const char* data() const override { return data_; }

  size_t length() const override { return length_; }

  bool IsDisposed() { return data_ == nullptr; }

 private:
  const char* data_;
  size_t length_;
};

void ReleaseStackTraceDataTest(v8::Isolate* isolate, const char* source,
                               const char* accessor) {
  // Test that the data retained by the Error.stack accessor is released
  // after the first time the accessor is fired.  We use external string
  // to check whether the data is being released since the external string
  // resource's callback is fired when the external string is GC'ed.
  Isolate* i_isolate = reinterpret_cast<Isolate*>(isolate);
  Heap* heap = i_isolate->heap();
  v8::HandleScope scope(isolate);

  SourceResource* resource = new SourceResource(StrDup(source));
  {
    v8::HandleScope new_scope(isolate);
    v8::Local<v8::Context> context = isolate->GetCurrentContext();
    v8::Local<v8::String> source_string =
        v8::String::NewExternalOneByte(isolate, resource).ToLocalChecked();
    InvokeMemoryReducingMajorGCs(i_isolate);
    v8::Script::Compile(context, source_string)
        .ToLocalChecked()
        ->Run(context)
        .ToLocalChecked();
    EXPECT_FALSE(resource->IsDisposed());
  }
  EXPECT_FALSE(resource->IsDisposed());

  v8::Local<v8::Context> context = isolate->GetCurrentContext();
  v8::Script::Compile(
      context, v8::String::NewFromUtf8(isolate, accessor).ToLocalChecked())
      .ToLocalChecked()
      ->Run(context)
      .ToLocalChecked();

  {
    // We need to invoke GC without stack, otherwise some objects may not be
    // reclaimed because of conservative stack scanning.
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap);
    InvokeMemoryReducingMajorGCs(i_isolate);
    // Finishing the sweeping makes sure the resource is disposed.
    heap->EnsureSweepingCompleted(
        Heap::SweepingForcedFinalizationMode::kUnifiedHeap,
        CompleteSweepingReason::kTesting);
  }

  // External source has been released.
  EXPECT_TRUE(resource->IsDisposed());
  delete resource;
}
}  // namespace

TEST_F(TestWithPlatform, ReleaseStackTraceData) {
#ifndef V8_LITE_MODE
  // ICs retain objects.
  v8_flags.use_ic.Set(false);
#endif  // V8_LITE_MODE
  v8_flags.concurrent_recompilation.Set(false);
  std::unique_ptr<v8::ArrayBuffer::Allocator> allocator(
      v8::ArrayBuffer::Allocator::NewDefaultAllocator());
  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = allocator.get();
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  {
    v8::Isolate::Scope isolate_scope(isolate);
    v8::HandleScope handle_scope(isolate);
    v8::Local<v8::Context> context = v8::Context::New(isolate);
    v8::Context::Scope context_scope(context);
    static const char* source1 =
        "var error = null;            "
        /* Normal Error */
        "try {                        "
        "  throw new Error();         "
        "} catch (e) {                "
        "  error = e;                 "
        "}                            ";
    static const char* source2 =
        "var error = null;            "
        /* Stack overflow */
        "try {                        "
        "  (function f() { f(); })(); "
        "} catch (e) {                "
        "  error = e;                 "
        "}                            ";
    static const char* getter = "error.stack";
    static const char* setter = "error.stack = 0";

    ReleaseStackTraceDataTest(isolate, source1, setter);
    ReleaseStackTraceDataTest(isolate, source2, setter);
    ReleaseStackTraceDataTest(isolate, source1, getter);
    ReleaseStackTraceDataTest(isolate, source2, getter);
  }
  isolate->Dispose();
}

TEST_F(HeapTest, AllocationSiteCreation) {
  Isolate* isolate = i_isolate();
  HandleScope scope(isolate);
  v8_flags.allow_natives_syntax.Set(true);

  // Array literals.
  CheckNumberOfAllocations(this,
                           "function f1() {"
                           "  return []; "
                           "};"
                           "%EnsureFeedbackVectorForFunction(f1); f1();",
                           1, 0);
  CheckNumberOfAllocations(this,
                           "function f2() {"
                           "  return [1, 2];"
                           "};"
                           "%EnsureFeedbackVectorForFunction(f2); f2();",
                           1, 0);
  CheckNumberOfAllocations(this,
                           "function f3() {"
                           "  return [[1], [2]];"
                           "};"
                           "%EnsureFeedbackVectorForFunction(f3); f3();",
                           1, 2);
  CheckNumberOfAllocations(this,
                           "function f4() { "
                           "return [0, [1, 1.1, 1.2, "
                           "], 1.5, [2.1, 2.2], 3];"
                           "};"
                           "%EnsureFeedbackVectorForFunction(f4); f4();",
                           1, 2);

  // Object literals have lazy AllocationSites
  CheckNumberOfAllocations(this,
                           "function f5() {"
                           " return {};"
                           "};"
                           "%EnsureFeedbackVectorForFunction(f5); f5();",
                           0, 0);

  // No AllocationSites are created for the empty object literal.
  for (int i = 0; i < 5; i++) {
    CheckNumberOfAllocations(this, "f5(); ", 0, 0);
  }

  CheckNumberOfAllocations(this,
                           "function f6() {"
                           "  return {a:1};"
                           "};"
                           "%EnsureFeedbackVectorForFunction(f6); f6();",
                           0, 0);

  CheckNumberOfAllocations(this, "f6(); ", 1, 0);

  CheckNumberOfAllocations(this,
                           "function f7() {"
                           "  return {a:1, b:2};"
                           "};"
                           "%EnsureFeedbackVectorForFunction(f7); f7(); ",
                           0, 0);
  CheckNumberOfAllocations(this, "f7(); ", 1, 0);

  // No Allocation sites are created for object subliterals
  CheckNumberOfAllocations(this,
                           "function f8() {"
                           "return {a:{}, b:{ a:2, c:{ d:{f:{}}} } }; "
                           "};"
                           "%EnsureFeedbackVectorForFunction(f8); f8();",
                           0, 0);
  CheckNumberOfAllocations(this, "f8(); ", 1, 0);

  // We currently eagerly create allocation sites if there are sub-arrays.
  // Allocation sites are created only for array subliterals
  CheckNumberOfAllocations(this,
                           "function f9() {"
                           "return {a:[1, 2, 3], b:{ a:2, c:{ d:{f:[]} } }}; "
                           "};"
                           "%EnsureFeedbackVectorForFunction(f9); f9(); ",
                           1, 2);

  // No new AllocationSites created on the second invocation.
  CheckNumberOfAllocations(this, "f9(); ", 0, 0);
}

TEST_F(HeapTest, CellsInOptimizedCodeAreWeak) {
  v8_flags.allow_natives_syntax.Set(true);
  if (!i_isolate()->use_optimizer()) return;
  HandleScope outer_scope(i_isolate());
  IndirectHandle<Code> code;
  {
    HandleScope scope(i_isolate());
    {
      v8::Local<v8::Context> local_context = v8::Context::New(v8_isolate());
      v8::Context::Scope context_scope(local_context);

      RunJS(
          "bar = (function() {"
          "  function bar() {"
          "    return foo(1);"
          "  };"
          "  %PrepareFunctionForOptimization(bar);"
          "  var foo = function(x) { with (x) { return 1 + x; } };"
          "  %NeverOptimizeFunction(foo);"
          "  bar(foo);"
          "  bar(foo);"
          "  bar(foo);"
          "  %OptimizeFunctionOnNextCall(bar);"
          "  bar(foo);"
          "  return bar;})();");

      DirectHandle<JSFunction> bar = Cast<JSFunction>(
          v8::Utils::OpenDirectHandle(*v8::Local<v8::Function>::Cast(
              local_context->Global()
                  ->Get(local_context, NewString("bar"))
                  .ToLocalChecked())));
      code = handle(bar->code(i_isolate()), i_isolate());
    }
    code = scope.CloseAndEscape(code);
  }

  // Now make sure that a gc should get rid of the function
  for (int i = 0; i < 4; i++) {
    // We need to invoke GC without stack, otherwise some objects may not be
    // reclaimed because of conservative stack scanning.
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
    InvokeMajorGC();
  }

  EXPECT_TRUE(code->marked_for_deoptimization());
  EXPECT_TRUE(code->embedded_objects_cleared());
}

TEST_F(HeapTest, ObjectsInOptimizedCodeAreWeak) {
  v8_flags.allow_natives_syntax.Set(true);
  if (!i_isolate()->use_optimizer()) return;
  HandleScope outer_scope(i_isolate());
  IndirectHandle<Code> code;
  {
    HandleScope scope(i_isolate());
    {
      v8::Local<v8::Context> local_context = v8::Context::New(v8_isolate());
      v8::Context::Scope context_scope(local_context);

      RunJS(
          "function bar() {"
          "  return foo(1);"
          "};"
          "%PrepareFunctionForOptimization(bar);"
          "function foo(x) { with (x) { return 1 + x; } };"
          "%NeverOptimizeFunction(foo);"
          "bar();"
          "bar();"
          "bar();"
          "%OptimizeFunctionOnNextCall(bar);"
          "bar();");

      DirectHandle<JSFunction> bar = Cast<JSFunction>(
          v8::Utils::OpenDirectHandle(*v8::Local<v8::Function>::Cast(
              local_context->Global()
                  ->Get(local_context, NewString("bar"))
                  .ToLocalChecked())));
      code = handle(bar->code(i_isolate()), i_isolate());
    }
    code = scope.CloseAndEscape(code);
  }

  // Now make sure that a gc should get rid of the function
  for (int i = 0; i < 4; i++) {
    // We need to invoke GC without stack, otherwise some objects may not be
    // reclaimed because of conservative stack scanning.
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
    InvokeMajorGC();
  }

  EXPECT_TRUE(code->marked_for_deoptimization());
  EXPECT_TRUE(code->embedded_objects_cleared());
}

TEST_F(HeapTest, NewSpaceObjectsInOptimizedCode) {
  if (v8_flags.single_generation) return;
  v8_flags.allow_natives_syntax.Set(true);
  ManualGCScope manual_gc_scope(i_isolate());
  if (!i_isolate()->use_optimizer()) return;
  HandleScope outer_scope(i_isolate());
  IndirectHandle<Code> code;
  {
    HandleScope scope(i_isolate());
    {
      v8::Local<v8::Context> local_context = v8::Context::New(v8_isolate());
      v8::Context::Scope context_scope(local_context);

      RunJS(
          "var foo;"
          "var bar;"
          "(function() {"
          "  function foo_func(x) { with (x) { return 1 + x; } };"
          "  %NeverOptimizeFunction(foo_func);"
          "  function bar_func() {"
          "    return foo(1);"
          "  };"
          "  %PrepareFunctionForOptimization(bar_func);"
          "  bar = bar_func;"
          "  foo = foo_func;"
          "  bar_func();"
          "  bar_func();"
          "  bar_func();"
          "  %OptimizeFunctionOnNextCall(bar_func);"
          "  bar_func();"
          "})();");

      DirectHandle<JSFunction> bar = Cast<JSFunction>(
          v8::Utils::OpenDirectHandle(*v8::Local<v8::Function>::Cast(
              local_context->Global()
                  ->Get(local_context, NewString("bar"))
                  .ToLocalChecked())));

      DirectHandle<JSFunction> foo = Cast<JSFunction>(
          v8::Utils::OpenDirectHandle(*v8::Local<v8::Function>::Cast(
              local_context->Global()
                  ->Get(local_context, NewString("foo"))
                  .ToLocalChecked())));

      EXPECT_TRUE(HeapLayout::InYoungGeneration(*foo));
      InvokeMajorGC();
      EXPECT_FALSE(HeapLayout::InYoungGeneration(*foo));
#ifdef VERIFY_HEAP
      HeapVerifier::VerifyHeap(heap());
#endif
      EXPECT_FALSE(bar->code(i_isolate())->marked_for_deoptimization());
      code = handle(bar->code(i_isolate()), i_isolate());
    }
    code = scope.CloseAndEscape(code);
  }

  // Now make sure that a gc should get rid of the function
  for (int i = 0; i < 4; i++) {
    // We need to invoke GC without stack, otherwise some objects may not be
    // reclaimed because of conservative stack scanning.
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
    InvokeMajorGC();
  }

  EXPECT_TRUE(code->marked_for_deoptimization());
  EXPECT_TRUE(code->embedded_objects_cleared());
}

TEST_F(HeapTest, ObjectsInEagerlyDeoptimizedCodeAreWeak) {
  v8_flags.allow_natives_syntax.Set(true);
  if (!i_isolate()->use_optimizer()) return;
  HandleScope outer_scope(i_isolate());
  IndirectHandle<Code> code;
  {
    HandleScope scope(i_isolate());
    {
      v8::Local<v8::Context> local_context = v8::Context::New(v8_isolate());
      v8::Context::Scope context_scope(local_context);

      RunJS(
          "function bar() {"
          "  return foo(1);"
          "};"
          "function foo(x) { with (x) { return 1 + x; } };"
          "%NeverOptimizeFunction(foo);"
          "%PrepareFunctionForOptimization(bar);"
          "bar();"
          "bar();"
          "bar();"
          "%OptimizeFunctionOnNextCall(bar);"
          "bar();");

      DirectHandle<JSFunction> bar = Cast<JSFunction>(
          v8::Utils::OpenDirectHandle(*v8::Local<v8::Function>::Cast(
              local_context->Global()
                  ->Get(local_context, NewString("bar"))
                  .ToLocalChecked())));
      code = handle(bar->code(i_isolate()), i_isolate());
      RunJS("%DeoptimizeFunction(bar);");
      EXPECT_TRUE(code->marked_for_deoptimization());
      EXPECT_FALSE((*code).SafeEquals(bar->code(i_isolate())));
    }
    code = scope.CloseAndEscape(code);
  }

  // Now make sure that a gc should get rid of the function
  for (int i = 0; i < 4; i++) {
    // We need to invoke GC without stack, otherwise some objects may not be
    // reclaimed because of conservative stack scanning.
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
    InvokeMajorGC();
  }

  EXPECT_TRUE(code->marked_for_deoptimization());
  EXPECT_TRUE(code->embedded_objects_cleared());
}

TEST_F(HeapTest, MonomorphicStaysMonomorphicAfterGC) {
  if (!v8_flags.use_ic) return;
  ManualGCScope manual_gc_scope(i_isolate());
  v8::HandleScope scope(v8_isolate());
  v8_flags.allow_natives_syntax.Set(true);
  RunJS(
      "function loadIC(obj) {"
      "  return obj.name;"
      "}"
      "%EnsureFeedbackVectorForFunction(loadIC);"
      "function testIC() {"
      "  var proto = {'name' : 'weak'};"
      "  var obj = Object.create(proto);"
      "  loadIC(obj);"
      "  loadIC(obj);"
      "  loadIC(obj);"
      "  return proto;"
      "};");
  DirectHandle<JSFunction> loadIC = GetFunctionByName(i_isolate(), "loadIC");
  {
    v8::HandleScope new_scope(v8_isolate());
    RunJS("(testIC())");
  }
  InvokeMajorGC();
  CheckIC(i_isolate(), loadIC, 0, InlineCacheState::MONOMORPHIC);
  {
    v8::HandleScope new_scope(v8_isolate());
    RunJS("(testIC())");
  }
  CheckIC(i_isolate(), loadIC, 0, InlineCacheState::MONOMORPHIC);
}

TEST_F(HeapTest, PolymorphicStaysPolymorphicAfterGC) {
  if (!v8_flags.use_ic) return;
  ManualGCScope manual_gc_scope(i_isolate());
  v8::HandleScope scope(v8_isolate());
  v8_flags.allow_natives_syntax.Set(true);
  RunJS(
      "function loadIC(obj) {"
      "  return obj.name;"
      "}"
      "%EnsureFeedbackVectorForFunction(loadIC);"
      "function testIC() {"
      "  var proto = {'name' : 'weak'};"
      "  var obj = Object.create(proto);"
      "  loadIC(obj);"
      "  loadIC(obj);"
      "  loadIC(obj);"
      "  var poly = Object.create(proto);"
      "  poly.x = true;"
      "  loadIC(poly);"
      "  return proto;"
      "};");
  DirectHandle<JSFunction> loadIC = GetFunctionByName(i_isolate(), "loadIC");
  {
    v8::HandleScope new_scope(v8_isolate());
    RunJS("(testIC())");
  }
  InvokeMajorGC();
  CheckIC(i_isolate(), loadIC, 0, InlineCacheState::POLYMORPHIC);
  {
    v8::HandleScope new_scope(v8_isolate());
    RunJS("(testIC())");
  }
  CheckIC(i_isolate(), loadIC, 0, InlineCacheState::POLYMORPHIC);
}

#ifdef DEBUG
TEST_F(TestWithPlatform, AddInstructionChangesNewSpacePromotion) {
  v8_flags.allow_natives_syntax.Set(true);
  v8_flags.expose_gc.Set(true);
  v8_flags.stress_compaction.Set(true);
  FlagList::EnforceFlagImplications();
  HeapAllocator::SetAllocationGcInterval(1000);
  v8::Isolate::CreateParams create_params;
  std::unique_ptr<v8::ArrayBuffer::Allocator> allocator(
      v8::ArrayBuffer::Allocator::NewDefaultAllocator());
  create_params.array_buffer_allocator = allocator.get();
  v8::Isolate* v8_isolate = v8::Isolate::New(create_params);
  {
    v8::Isolate::Scope isolate_scope(v8_isolate);
    Isolate* isolate = reinterpret_cast<Isolate*>(v8_isolate);
    Heap* heap = isolate->heap();
    v8::HandleScope scope(v8_isolate);
    v8::Local<v8::Context> local_context = v8::Context::New(v8_isolate);
    v8::Context::Scope context_scope(local_context);
    v8::Script::Compile(
        local_context,
        v8::String::NewFromUtf8Literal(v8_isolate,
                                       "function add(a, b) {"
                                       "  return a + b;"
                                       "}"
                                       "add(1, 2);"
                                       "add(\"a\", \"b\");"
                                       "var oldSpaceObject;"
                                       "gc();"
                                       "function crash(x) {"
                                       "  var object = {a: null, b: null};"
                                       "  var result = add(1.5, x | 0);"
                                       "  object.a = result;"
                                       "  oldSpaceObject = object;"
                                       "  return object;"
                                       "}"
                                       "%PrepareFunctionForOptimization(crash);"
                                       "crash(1);"
                                       "crash(1);"
                                       "%OptimizeFunctionOnNextCall(crash);"
                                       "crash(1);"))
        .ToLocalChecked()
        ->Run(local_context)
        .ToLocalChecked();

    v8::Local<v8::Object> global = local_context->Global();
    v8::Local<v8::Function> g = v8::Local<v8::Function>::Cast(
        global
            ->Get(local_context,
                  v8::String::NewFromUtf8Literal(v8_isolate, "crash"))
            .ToLocalChecked());
    v8::Local<v8::Value> info1[] = {v8::Number::New(v8_isolate, 1)};
    heap->DisableInlineAllocation();
    heap->set_allocation_timeout(1);
    g->Call(local_context, global, 1, info1).ToLocalChecked();
    InvokeMajorGC(isolate);
  }
  v8_isolate->Dispose();
  HeapAllocator::SetAllocationGcInterval(-1);
}
#endif  // DEBUG

TEST_F(TestWithPlatformAndHeapInternals, Regress538257) {
  ManualGCScope manual_gc_scope(nullptr);
  ManualEvacuationCandidatesSelectionScope
      manual_evacuation_candidate_selection_scope(manual_gc_scope);
  v8::Isolate::CreateParams create_params;
  // Set heap limits.
  create_params.constraints.set_max_young_generation_size_in_bytes(3 * MB);
#ifdef DEBUG
  create_params.constraints.set_max_old_generation_size_in_bytes(20 * MB);
#else
  create_params.constraints.set_max_old_generation_size_in_bytes(6 * MB);
#endif
  std::unique_ptr<v8::ArrayBuffer::Allocator> allocator(
      v8::ArrayBuffer::Allocator::NewDefaultAllocator());
  create_params.array_buffer_allocator = allocator.get();
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  isolate->Enter();
  {
    Isolate* i_isolate = reinterpret_cast<Isolate*>(isolate);
    Heap* heap = i_isolate->heap();
    HandleScope handle_scope(i_isolate);
    PagedSpace* old_space = heap->old_space();
    const int kMaxObjects = 10000;
    const int kFixedArrayLen = 512;
    Handle<FixedArray> objects[kMaxObjects];
    for (int i = 0; (i < kMaxObjects) &&
                    heap->CanExpandOldGeneration(old_space->AreaSize());
         i++) {
      objects[i] = i_isolate->factory()->NewFixedArray(kFixedArrayLen,
                                                       AllocationType::kOld);
      ForceEvacuationCandidate(NormalPage::FromHeapObject(*objects[i]));
    }
    SimulateFullSpace(old_space);
    InvokeMajorGC(i_isolate);
    // If we get this far, we've successfully aborted compaction. Any further
    // allocations might trigger OOM.
  }
  isolate->Exit();
  isolate->Dispose();
}

TEST_F(HeapTest, Regress357137) {
  struct InterruptHelper {
    static void Callback(v8::Isolate*, void*) {}
    static void Request(const v8::FunctionCallbackInfo<v8::Value>& info) {
      EXPECT_TRUE(ValidateCallbackInfo(info));
      info.GetIsolate()->RequestInterrupt(&Callback, nullptr);
    }
  };
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope hscope(isolate);
  v8::Local<v8::ObjectTemplate> global = v8::ObjectTemplate::New(isolate);
  global->Set(isolate, "interrupt",
              v8::FunctionTemplate::New(isolate, InterruptHelper::Request));
  v8::Local<v8::Context> context = v8::Context::New(isolate, nullptr, global);
  EXPECT_FALSE(context.IsEmpty());
  v8::Context::Scope cscope(context);

  v8::Local<v8::Value> result = v8::Utils::ToLocal(RunJS(
      "var locals = '';"
      "for (var i = 0; i < 512; i++) locals += 'var v' + i + '= 42;';"
      "eval('function f() {' + locals + 'return function() { return v0; }; }');"
      "interrupt();"  // This triggers a fake stack overflow in f.
      "f()()"));
  EXPECT_EQ(42.0, result->ToNumber(context).ToLocalChecked()->Value());
}

TEST_F(HeapTest, Regress507979) {
  const int kFixedArrayLen = 10;
  ManualGCScope manual_gc_scope(i_isolate());
  Isolate* isolate = i_isolate();
  HandleScope handle_scope(isolate);

  DirectHandle<FixedArray> o1 =
      isolate->factory()->NewFixedArray(kFixedArrayLen);
  DirectHandle<FixedArray> o2 =
      isolate->factory()->NewFixedArray(kFixedArrayLen);
  EXPECT_TRUE(IsNewObjectInCorrectGeneration(*o1));
  EXPECT_TRUE(IsNewObjectInCorrectGeneration(*o2));

  HeapObjectIterator it(isolate->heap(),
                        HeapObjectIterator::kFilterUnreachable);

  // Replace parts of an object placed before a live object with a filler. This
  // way the filler object shares the mark bits with the following live object.
  o1->RightTrim(isolate, kFixedArrayLen - 1);

  for (Tagged<HeapObject> obj = it.Next(); !obj.is_null(); obj = it.Next()) {
    // Let's not optimize the loop away.
    EXPECT_NE(obj.address(), kNullAddress);
  }
}

TEST_F(HeapTest, Regress388880) {
  if (!v8_flags.incremental_marking) return;
  ManualGCScope manual_gc_scope(i_isolate());
  v8::HandleScope scope(v8_isolate());

  DirectHandle<Map> map1 = Map::Create(i_isolate(), 1);
  Handle<String> name = factory()->NewStringFromStaticChars("foo");
  name = factory()->InternalizeString(name);
  DirectHandle<Map> map2 =
      Map::CopyWithField(i_isolate(), map1, name, FieldType::Any(i_isolate()),
                         NONE, PropertyConstness::kMutable,
                         Representation::Tagged(), OMIT_TRANSITION)
          .ToHandleChecked();

  size_t desired_offset = NormalPage::kPageSize - map1->instance_size();

  // Allocate padding objects in old pointer space so, that object allocated
  // afterwards would end at the end of the page.
  SimulateFullSpace(heap()->old_space());
  size_t padding_size =
      desired_offset - MemoryChunkLayout::ObjectStartOffsetInDataPage();
  CreatePadding(static_cast<int>(padding_size), AllocationType::kOld);
  heap()->FreeMainThreadLinearAllocationAreas();

  DirectHandle<JSObject> o =
      factory()->NewJSObjectFromMap(map1, AllocationType::kOld);
  o->set_raw_properties_or_hash(*factory()->empty_fixed_array());

  // Ensure that the object allocated where we need it.
  NormalPage* page = NormalPage::FromHeapObject(*o);
  EXPECT_EQ(desired_offset, page->Offset(o->address()));

  // Now we have an object right at the end of the page.

  // Enable incremental marking to trigger actions in Heap::AdjustLiveBytes()
  // that would cause crash.
  IncrementalMarking* marking = heap()->incremental_marking();
  marking->Stop();
  heap()->StartIncrementalMarking(GCFlag::kNoFlags,
                                  GarbageCollectionReason::kTesting);
  EXPECT_TRUE(marking->IsMarking());

  // Now everything is set up for crashing in JSObject::MigrateFastToFast()
  // when it calls heap->AdjustLiveBytes(...).
  JSObject::MigrateToMap(i_isolate(), o, map2);
}

TEST_F(HeapTest, Regress3631) {
  if (!v8_flags.incremental_marking) return;
  ManualGCScope manual_gc_scope(i_isolate());
  v8::HandleScope scope(v8_isolate());
  IncrementalMarking* marking = heap()->incremental_marking();
  v8::Local<v8::Value> result =
      v8::Utils::ToLocal(RunJS("var weak_map = new WeakMap();"
                               "var future_keys = [];"
                               "for (var i = 0; i < 50; i++) {"
                               "  var key = {'k' : i + 0.1};"
                               "  weak_map.set(key, 1);"
                               "  future_keys.push({'x' : i + 0.2});"
                               "}"
                               "weak_map"));
  if (marking->IsStopped()) {
    heap()->StartIncrementalMarking(GCFlag::kNoFlags,
                                    GarbageCollectionReason::kTesting);
  }
  // Incrementally mark the backing store.
  DirectHandle<JSReceiver> obj =
      v8::Utils::OpenDirectHandle(*v8::Local<v8::Object>::Cast(result));
  DirectHandle<JSWeakCollection> weak_map(Cast<JSWeakCollection>(*obj),
                                          i_isolate());
  SimulateIncrementalMarking();
  // Stash the backing store in a handle.
  DirectHandle<Object> save(weak_map->table(), i_isolate());
  USE(save);
  // The following line will update the backing store.
  RunJS(
      "for (var i = 0; i < 50; i++) {"
      "  weak_map.set(future_keys[i], i);"
      "}");
  InvokeMajorGC();
}

TEST_F(HeapTest, Regress442710) {
  Isolate* isolate = i_isolate();
  Factory* factory = isolate->factory();

  HandleScope sc(isolate);
  DirectHandle<JSGlobalObject> global(isolate->context()->global_object(),
                                      isolate);
  DirectHandle<JSArray> array = factory->NewJSArray(2);

  DirectHandle<String> name = factory->InternalizeUtf8String("testArray");
  Object::SetProperty(isolate, global, name, array).Check();
  RunJS("testArray[0] = 1; testArray[1] = 2; testArray.shift();");
  InvokeMajorGC();
}

TEST_F(HeapTest, NumberStringCacheSize) {
  // Test that the number-string cache has not been resized in the snapshot.
  if (!i_isolate()->snapshot_available()) return;
  EXPECT_EQ(static_cast<uint32_t>(SmiStringCache::kInitialSize),
            factory()->smi_string_cache()->capacity());
  EXPECT_EQ(static_cast<uint32_t>(DoubleStringCache::kInitialSize),
            factory()->double_string_cache()->capacity());
}

TEST_F(HeapTest, Regress3877) {
  HandleScope scope(i_isolate());
  RunJS("function cls() { this.x = 10; }");
  IndirectHandle<WeakFixedArray> weak_prototype_holder =
      factory()->NewWeakFixedArray(1);
  {
    HandleScope inner_scope(i_isolate());
    DirectHandle<JSReceiver> proto = RunJS<JSReceiver>("cls.prototype");
    weak_prototype_holder->set(0, MakeWeak(*proto));
  }
  EXPECT_FALSE(weak_prototype_holder->get(0).IsCleared());
  RunJS(
      "var a = { };"
      "a.x = new cls();"
      "cls.prototype = null;");
  for (int i = 0; i < 4; i++) {
    InvokeMajorGC();
  }
  // The map of a.x keeps prototype alive
  EXPECT_FALSE(weak_prototype_holder->get(0).IsCleared());
  // Detach the map (by promoting it to a prototype).
  RunJS("var b = {}; b.__proto__ = a.x");
  // Change the map of a.x and make the previous map garbage collectable.
  RunJS("a.x.__proto__ = {};");

  for (int i = 0; i < 4; i++) {
    // We need to invoke GC without stack, otherwise some objects may not be
    // reclaimed because of conservative stack scanning.
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
    InvokeMajorGC();
  }
  EXPECT_TRUE(weak_prototype_holder->get(0).IsCleared());
}

namespace {
Handle<WeakFixedArray> AddRetainedMap(Isolate* isolate,
                                      DirectHandle<NativeContext> context) {
  HandleScope inner_scope(isolate);
  IndirectHandle<Map> map = Map::Create(isolate, 1);
  v8::Isolate* v8_iso = reinterpret_cast<v8::Isolate*>(isolate);
  v8::Local<v8::Context> v8_ctx = v8::Utils::ToLocal(context);
  v8::Local<v8::Value> result =
      v8::Script::Compile(v8_ctx,
                          v8::String::NewFromUtf8Literal(
                              v8_iso, "(function () { return {x : 10}; })();"))
          .ToLocalChecked()
          ->Run(v8_ctx)
          .ToLocalChecked();
  DirectHandle<JSReceiver> proto =
      v8::Utils::OpenDirectHandle(*v8::Local<v8::Object>::Cast(result));
  Map::SetPrototype(isolate, map, proto);
  isolate->heap()->AddRetainedMaps(context, base::VectorOf(&map, 1));
  Handle<WeakFixedArray> array = isolate->factory()->NewWeakFixedArray(1);
  array->set(0, MakeWeak(*map));
  return inner_scope.CloseAndEscape(array);
}

void CheckMapRetainingFor(HeapTest* test, int n) {
  v8_flags.retain_maps_for_n_gc.Set(n);
  IndirectHandle<NativeContext> native_context;
  // This global is used to visit the object's constructor alive when starting
  // incremental marking. The native context keeps the constructor alive. The
  // constructor needs to be alive to retain the map.
  v8::Global<v8::Context> global_ctxt;

  {
    v8::Local<v8::Context> ctx = v8::Context::New(test->v8_isolate());
    IndirectHandle<Context> context = v8::Utils::OpenIndirectHandle(*ctx);
    EXPECT_TRUE(IsNativeContext(*context));
    native_context = Cast<NativeContext>(context);
    global_ctxt.Reset(test->v8_isolate(), ctx);
    ctx->Enter();
  }

  IndirectHandle<WeakFixedArray> array_with_map =
      AddRetainedMap(test->i_isolate(), native_context);
  EXPECT_TRUE(array_with_map->get(0).IsWeak());
  for (int i = 0; i < n; i++) {
    test->SimulateIncrementalMarking();
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(
        test->heap());
    test->InvokeMajorGC();
  }
  EXPECT_TRUE(array_with_map->get(0).IsWeak());
  {
    test->SimulateIncrementalMarking();
    // In this test, we need to invoke GC without stack, otherwise some
    // objects may not be reclaimed because of conservative stack scanning.
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(
        test->heap());
    test->InvokeMajorGC();
  }
  EXPECT_TRUE(array_with_map->get(0).IsCleared());

  global_ctxt.Get(test->v8_isolate())->Exit();
}
}  // namespace

TEST_F(HeapTest, MapRetaining) {
  if (!v8_flags.incremental_marking) return;
  ManualGCScope manual_gc_scope(i_isolate());
  v8::HandleScope scope(v8_isolate());

  CheckMapRetainingFor(this, v8_flags.retain_maps_for_n_gc);
  CheckMapRetainingFor(this, 0);
  CheckMapRetainingFor(this, 1);
  CheckMapRetainingFor(this, 7);
}

TEST_F(HeapTest, RetainedMapsCleanup) {
  if (!v8_flags.incremental_marking) return;
  ManualGCScope manual_gc_scope(i_isolate());
  v8::HandleScope scope(v8_isolate());
  v8::Local<v8::Context> ctx = v8::Context::New(v8_isolate());
  DirectHandle<Context> context = v8::Utils::OpenDirectHandle(*ctx);
  EXPECT_TRUE(IsNativeContext(*context));
  DirectHandle<NativeContext> native_context = Cast<NativeContext>(context);

  {
    v8::Context::Scope context_scope(ctx);
    DirectHandle<WeakFixedArray> array_with_map =
        AddRetainedMap(i_isolate(), native_context);
    EXPECT_TRUE(array_with_map->get(0).IsWeak());
    heap()->NotifyContextDisposed(true);
    InvokeMajorGC();
  }

  EXPECT_EQ(ReadOnlyRoots(heap()).empty_weak_array_list(),
            native_context->retained_maps());
}

TEST_F(HeapTest, GeneratorMapRetaining) {
  if (!v8_flags.incremental_marking) return;
  ManualGCScope manual_gc_scope(i_isolate());
  FlagScope<int> retain_maps(&v8_flags.retain_maps_for_n_gc, 4);
  v8::HandleScope scope(v8_isolate());

  v8::Local<v8::Context> ctx = v8::Context::New(v8_isolate());
  IndirectHandle<Context> context = v8::Utils::OpenIndirectHandle(*ctx);
  EXPECT_TRUE(IsNativeContext(*context));
  IndirectHandle<NativeContext> native_context = Cast<NativeContext>(context);
  v8::Global<v8::Context> global_ctxt(v8_isolate(), ctx);
  ctx->Enter();

  auto register_dead_generator_maps = [&](const char* source,
                                          InstanceType expected_type) {
    HandleScope inner_scope(i_isolate());
    v8::Local<v8::Context> v8_ctx = global_ctxt.Get(v8_isolate());
    v8::Local<v8::Value> result =
        v8::Script::Compile(
            v8_ctx,
            v8::String::NewFromUtf8(v8_isolate(), source).ToLocalChecked())
            .ToLocalChecked()
            ->Run(v8_ctx)
            .ToLocalChecked();
    DirectHandle<JSObject> obj =
        Cast<JSObject>(v8::Utils::OpenDirectHandle(*result.As<v8::Object>()));
    IndirectHandle<Map> transitioned_map(obj->map(), i_isolate());
    IndirectHandle<Map> root_map(transitioned_map->FindRootMap(), i_isolate());
    DirectHandle<HeapObject> proto(Cast<HeapObject>(root_map->prototype()),
                                   i_isolate());
    EXPECT_NE(*transitioned_map, *root_map);
    EXPECT_EQ(root_map->instance_type(), expected_type);

    IndirectHandle<Map> maps[] = {root_map, transitioned_map};
    i_isolate()->heap()->AddRetainedMaps(native_context, base::VectorOf(maps));

    Handle<WeakFixedArray> weak = i_isolate()->factory()->NewWeakFixedArray(3);
    weak->set(0, MakeWeak(*root_map));
    weak->set(1, MakeWeak(*transitioned_map));
    weak->set(2, MakeWeak(*proto));
    return inner_scope.CloseAndEscape(weak);
  };

  IndirectHandle<WeakFixedArray> dead_sync = register_dead_generator_maps(
      "(function() { function* g() {} const o = g(); o.extra = 1; return o; "
      "})()",
      JS_GENERATOR_OBJECT_TYPE);
  IndirectHandle<WeakFixedArray> dead_async = register_dead_generator_maps(
      "(function() { async function* g() {} const o = g(); o.extra = 1; "
      "return o; })()",
      JS_ASYNC_GENERATOR_OBJECT_TYPE);

  // Dead generator root maps, transitioned maps, and prototypes must be
  // reclaimed on the first major GC instead of being retained via the
  // placeholder empty_function constructor.
  SimulateIncrementalMarking();
  {
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
    InvokeMajorGC();
  }
  for (int i = 0; i < 3; i++) {
    EXPECT_TRUE(dead_sync->get(i).IsCleared());
    EXPECT_TRUE(dead_async->get(i).IsCleared());
  }

  // While the generator closure remains alive, its unmarked transitioned map
  // is still retained for retain_maps_for_n_gc major GCs.
  {
    v8::HandleScope v8_inner_scope(v8_isolate());
    v8::Local<v8::Context> v8_ctx = global_ctxt.Get(v8_isolate());
    v8::Script::Compile(
        v8_ctx,
        v8::String::NewFromUtf8Literal(
            v8_isolate(),
            "var live_gen; (function() { function* g() {} live_gen = g; })();"))
        .ToLocalChecked()
        ->Run(v8_ctx)
        .ToLocalChecked();
  }

  IndirectHandle<WeakFixedArray> live_weak = [&]() {
    HandleScope inner_scope(i_isolate());
    v8::Local<v8::Context> v8_ctx = global_ctxt.Get(v8_isolate());
    v8::Local<v8::Value> result =
        v8::Script::Compile(
            v8_ctx,
            v8::String::NewFromUtf8Literal(
                v8_isolate(),
                "(function() { const o = live_gen(); o.extra = 1; return o; "
                "})()"))
            .ToLocalChecked()
            ->Run(v8_ctx)
            .ToLocalChecked();
    DirectHandle<JSObject> obj =
        Cast<JSObject>(v8::Utils::OpenDirectHandle(*result.As<v8::Object>()));
    IndirectHandle<Map> transitioned_map(obj->map(), i_isolate());
    EXPECT_NE(transitioned_map->FindRootMap(), *transitioned_map);

    i_isolate()->heap()->AddRetainedMaps(native_context,
                                         base::VectorOf(&transitioned_map, 1));
    Handle<WeakFixedArray> weak = i_isolate()->factory()->NewWeakFixedArray(1);
    weak->set(0, MakeWeak(*transitioned_map));
    return inner_scope.CloseAndEscape(weak);
  }();

  for (int i = 0; i < v8_flags.retain_maps_for_n_gc; i++) {
    SimulateIncrementalMarking();
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
    InvokeMajorGC();
  }
  EXPECT_TRUE(live_weak->get(0).IsWeak());
  {
    SimulateIncrementalMarking();
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
    InvokeMajorGC();
  }
  EXPECT_TRUE(live_weak->get(0).IsCleared());

  global_ctxt.Get(v8_isolate())->Exit();
}

TEST_F(HeapTest, TrimDescriptorArrayClearsSlackDescriptors) {
  FlagScope<bool> no_stress_trimming(&v8_flags.stress_descriptor_array_trimming,
                                     false);
  ManualGCScope manual_gc_scope(i_isolate());
  HandleScope scope(i_isolate());

  IndirectHandle<JSObject> parent =
      RunJS<JSObject>("var parent = { a: 1 }; parent");
  IndirectHandle<WeakFixedArray> weak_getter = factory()->NewWeakFixedArray(1);
  {
    HandleScope inner_scope(i_isolate());
    DirectHandle<JSFunction> getter = RunJS<JSFunction>(
        "(function() {"
        "  var child = { a: 1 };"
        "  var getter = function() { return 42; };"
        "  Object.defineProperty(child, 'b', { get: getter });"
        "  return getter;"
        "})()");
    weak_getter->set(0, MakeWeak(*getter));
  }
  EXPECT_EQ(1, parent->map()->NumberOfOwnDescriptors());
  EXPECT_FALSE(parent->map()->owns_descriptors());
  EXPECT_EQ(2, parent->map()->instance_descriptors()->number_of_descriptors());
  EXPECT_EQ(2,
            parent->map()->instance_descriptors()->number_of_all_descriptors());
  EXPECT_FALSE(weak_getter->get(0).IsCleared());

  // The first GC clears the dead child map transition and trims
  // `number_of_descriptors` back to 1 without right-trimming the
  // DescriptorArray. It should clear the slack descriptor slots.
  {
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
    InvokeMajorGC();
  }
  EXPECT_TRUE(parent->map()->owns_descriptors());
  EXPECT_EQ(1, parent->map()->instance_descriptors()->number_of_descriptors());
  EXPECT_EQ(2,
            parent->map()->instance_descriptors()->number_of_all_descriptors());
  // `getter` was still marked during the first GC before `TrimDescriptorArray`
  // cleared the slack descriptor slot during weak clearing.
  EXPECT_FALSE(weak_getter->get(0).IsCleared());

  // The second GC should now reclaim `getter` since the slack descriptor slot
  // was cleared.
  {
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap());
    InvokeMajorGC();
  }
  EXPECT_TRUE(weak_getter->get(0).IsCleared());
}

namespace {
void AllocateInSpace(Isolate* isolate, size_t bytes, AllocationSpace space) {
  ASSERT_LE(static_cast<size_t>(OFFSET_OF_DATA_START(FixedArray)), bytes);
  ASSERT_TRUE(IsAligned(bytes, kTaggedSize));
  Factory* factory = isolate->factory();
  HandleScope scope(isolate);
  AlwaysAllocateScopeForTesting always_allocate(isolate->heap());
  int elements = static_cast<int>((bytes - OFFSET_OF_DATA_START(FixedArray)) /
                                  kTaggedSize);
  DirectHandle<FixedArray> array = factory->NewFixedArray(
      elements,
      space == NEW_SPACE ? AllocationType::kYoung : AllocationType::kOld);
  EXPECT_EQ(space == NEW_SPACE, HeapLayout::InYoungGeneration(*array));
  EXPECT_EQ(bytes, static_cast<size_t>(array->Size()));
}
}  // namespace

TEST_F(HeapTest, NewSpaceAllocationCounter) {
  if (v8_flags.single_generation) return;
  ManualGCScope manual_gc_scope(i_isolate());
  v8::HandleScope scope(v8_isolate());
  Isolate* isolate = i_isolate();
  Heap* heap = this->heap();
  heap->FreeMainThreadLinearAllocationAreas();
  size_t counter1 = heap->NewSpaceAllocationCounter();
  EmptyNewSpaceUsingGC();  // Ensure new space is empty.
  const size_t kSize = 1024;
  AllocateInSpace(isolate, kSize, NEW_SPACE);
  heap->FreeMainThreadLinearAllocationAreas();
  size_t counter2 = heap->NewSpaceAllocationCounter();
  EXPECT_EQ(kSize, counter2 - counter1);
  InvokeMinorGC();
  size_t counter3 = heap->NewSpaceAllocationCounter();
  EXPECT_EQ(0U, counter3 - counter2);
  // Test counter overflow.
  heap->FreeMainThreadLinearAllocationAreas();
  size_t max_counter = static_cast<size_t>(-1);
  heap->SetNewSpaceAllocationCounterForTesting(max_counter - 10 * kSize);
  size_t start = heap->NewSpaceAllocationCounter();
  for (int i = 0; i < 20; i++) {
    AllocateInSpace(isolate, kSize, NEW_SPACE);
    heap->FreeMainThreadLinearAllocationAreas();
    size_t counter = heap->NewSpaceAllocationCounter();
    EXPECT_EQ(kSize, counter - start);
    start = counter;
  }
}

TEST_F(HeapTest, OldSpaceAllocationCounter) {
  ManualGCScope manual_gc_scope(i_isolate());
  v8::HandleScope scope(v8_isolate());
  Isolate* isolate = i_isolate();
  Heap* heap = this->heap();
  // Disable LAB, such that calculations with SizeOfObjects() and object size
  // are correct.
  heap->DisableInlineAllocation();
  EmptyNewSpaceUsingGC();
  size_t counter1 = heap->OldGenerationAllocationCounter();
  const size_t kSize = 1024;
  AllocateInSpace(isolate, kSize, OLD_SPACE);
  size_t counter2 = heap->OldGenerationAllocationCounter();
  // TODO(ulan): replace all CHECK_LE with CHECK_EQ after v8:4148 is fixed.
  EXPECT_LE(kSize, counter2 - counter1);
  InvokeMinorGC();
  size_t counter3 = heap->OldGenerationAllocationCounter();
  EXPECT_EQ(0u, counter3 - counter2);
  AllocateInSpace(isolate, kSize, OLD_SPACE);
  InvokeMajorGC();
  size_t counter4 = heap->OldGenerationAllocationCounter();
  EXPECT_LE(kSize, counter4 - counter3);
  // Test counter overflow.
  size_t max_counter = static_cast<size_t>(-1);
  heap->set_old_generation_allocation_counter_at_last_gc(max_counter -
                                                         10 * kSize);
  size_t start = heap->OldGenerationAllocationCounter();
  for (int i = 0; i < 20; i++) {
    AllocateInSpace(isolate, kSize, OLD_SPACE);
    size_t counter = heap->OldGenerationAllocationCounter();
    EXPECT_LE(kSize, counter - start);
    start = counter;
  }
}

TEST_F(HeapTest, MessageObjectLeak) {
  struct LeakHelper {
    static void CheckLeak(const v8::FunctionCallbackInfo<v8::Value>& info) {
      EXPECT_TRUE(ValidateCallbackInfo(info));
      Isolate* isolate = reinterpret_cast<Isolate*>(info.GetIsolate());
      Tagged<Object> message(
          *reinterpret_cast<Address*>(isolate->pending_message_address()));
      EXPECT_TRUE(IsTheHole(message));
    }
  };

  v8_flags.allow_natives_syntax.Set(true);
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope scope(isolate);
  v8::Local<v8::ObjectTemplate> global = v8::ObjectTemplate::New(isolate);
  global->Set(isolate, "check",
              v8::FunctionTemplate::New(isolate, LeakHelper::CheckLeak));
  v8::Local<v8::Context> context = v8::Context::New(isolate, nullptr, global);
  v8::Context::Scope cscope(context);

  const char* test =
      "function test() {"
      "  try {"
      "    throw 'message 1';"
      "  } catch (e) {"
      "  }"
      "  check();"
      "  L: try {"
      "    throw 'message 2';"
      "  } finally {"
      "    break L;"
      "  }"
      "  check();"
      "}"
      "%PrepareFunctionForOptimization(test);"
      "test()";
  RunJS(test);

  const char* test2 =
      "%OptimizeFunctionOnNextCall(test);"
      "test()";
  RunJS(test2);
}

TEST_F(HeapTest, CanonicalSharedFunctionInfo) {
  struct CanonicalSFIHelper {
    static void CheckEqualSharedFunctionInfos(
        const v8::FunctionCallbackInfo<v8::Value>& info) {
      EXPECT_TRUE(ValidateCallbackInfo(info));
      DirectHandle<Object> obj1 = v8::Utils::OpenDirectHandle(*info[0]);
      DirectHandle<Object> obj2 = v8::Utils::OpenDirectHandle(*info[1]);
      DirectHandle<JSFunction> fun1 = Cast<JSFunction>(obj1);
      DirectHandle<JSFunction> fun2 = Cast<JSFunction>(obj2);
      EXPECT_EQ(fun1->shared(), fun2->shared());
    }

    static void RemoveCodeAndGC(
        const v8::FunctionCallbackInfo<v8::Value>& info) {
      EXPECT_TRUE(ValidateCallbackInfo(info));
      Isolate* isolate = reinterpret_cast<Isolate*>(info.GetIsolate());
      DirectHandle<Object> obj = v8::Utils::OpenDirectHandle(*info[0]);
      DirectHandle<JSFunction> fun = Cast<JSFunction>(obj);
      // Bytecode is code too.
      SharedFunctionInfo::DiscardCompiled(
          isolate, direct_handle(fun->shared(), isolate));
      fun->UpdateCode(isolate, *BUILTIN_CODE(isolate, CompileLazy));
      internal::InvokeMemoryReducingMajorGCs(isolate);
    }
  };

  SetGlobalProperty(
      "check",
      v8::Function::New(v8_context(),
                        CanonicalSFIHelper::CheckEqualSharedFunctionInfos)
          .ToLocalChecked());
  SetGlobalProperty(
      "remove",
      v8::Function::New(v8_context(), CanonicalSFIHelper::RemoveCodeAndGC)
          .ToLocalChecked());
  RunJS(
      "function f() { return function g() {}; }"
      "var g1 = f();"
      "remove(f);"
      "var g2 = f();"
      "check(g1, g2);");

  RunJS(
      "function f() { return (function() { return function g() {}; })(); }"
      "var g1 = f();"
      "remove(f);"
      "var g2 = f();"
      "check(g1, g2);");
}

TEST_F(HeapTest, ScriptIterator) {
  v8::HandleScope scope(v8_isolate());
  Isolate* isolate = i_isolate();
  Heap* heap = this->heap();

  InvokeMajorGC();

  int script_count = 0;
  {
    HeapObjectIterator it(heap);
    for (Tagged<HeapObject> obj = it.Next(); !obj.is_null(); obj = it.Next()) {
      if (IsScript(obj)) script_count++;
    }
  }

  {
    Script::Iterator iterator(isolate);
    for (Tagged<Script> script = iterator.Next(); !script.is_null();
         script = iterator.Next()) {
      script_count--;
    }
  }

  EXPECT_EQ(0, script_count);
}

TEST_F(HeapTest, Regress587004) {
  if (v8_flags.single_generation) return;
  ManualGCScope manual_gc_scope(i_isolate());
#ifdef VERIFY_HEAP
  v8_flags.verify_heap.Set(false);
#endif
  v8::HandleScope scope(v8_isolate());
  Isolate* isolate = i_isolate();
  Factory* factory = isolate->factory();
  const int N = (kMaxRegularHeapObjectSize - OFFSET_OF_DATA_START(FixedArray)) /
                kTaggedSize;
  DirectHandle<FixedArray> array =
      factory->NewFixedArray(N, AllocationType::kOld);
  EXPECT_TRUE(heap()->old_space()->Contains(*array));
  DirectHandle<Object> number = factory->NewHeapNumber(1.0);
  EXPECT_TRUE(HeapLayout::InYoungGeneration(*number));
  for (int i = 0; i < N; i++) {
    array->set(i, *number);
  }
  InvokeMajorGC();
  SimulateFullSpace(heap()->old_space());
  heap()->RightTrimArray(*array, 1, N);
  heap()->EnsureSweepingCompleted(Heap::SweepingForcedFinalizationMode::kV8Only,
                                  CompleteSweepingReason::kTesting);
  Tagged<ByteArray> byte_array;
  const uint32_t M = 256;
  // Don't allow old space expansion. The test works without this flag too,
  // but becomes very slow.
  SetForceOOM(true);
  while (AllocateByteArrayForTest(heap(), M, AllocationType::kOld)
             .To(&byte_array)) {
    for (uint32_t j = 0; j < M; j++) {
      byte_array->set(j, 0x31);
    }
  }
  // Re-enable old space expansion to avoid OOM crash.
  SetForceOOM(false);
  InvokeMinorGC();
}

namespace {
template <typename TMixin>
class WithStressCompaction : public TMixin {
 private:
  FlagScope<bool> stress_compaction_{&v8_flags.stress_compaction, true};
};

using HeapTestWithStressCompaction =                       //
    WithContextMixin<                                      //
        WithHeapInternals<                                 //
            WithInternalIsolateMixin<                      //
                WithIsolateScopeMixin<                     //
                    WithIsolateMixin<                      //
                        WithCppHeap<                       //
                            WithStressCompaction<          //
                                WithDefaultPlatformMixin<  //
                                    ::testing::Test>>>>>>>>;
}  // namespace

TEST_F(HeapTestWithStressCompaction, Regress589413) {
  if (!v8_flags.incremental_marking || v8_flags.stress_concurrent_allocation) {
    return;
  }
  ManualGCScope manual_gc_scope(i_isolate());
  ManualEvacuationCandidatesSelectionScope
      manual_evacuation_candidate_selection_scope(manual_gc_scope);
  FLAG_VALUE_SCOPE(parallel_compaction, false);
  v8::HandleScope scope(v8_isolate());
  // Get the heap in clean state.
  InvokeMajorGC();
  InvokeMajorGC();
  Isolate* isolate = i_isolate();
  Factory* factory = isolate->factory();
  // Fill the new space with byte arrays with elements looking like pointers.
  const uint32_t M = 256;
  Tagged<ByteArray> byte_array;
  NormalPage* young_page = nullptr;
  while (AllocateByteArrayForTest(heap(), M, AllocationType::kYoung)
             .To(&byte_array)) {
    // Only allocate objects on one young page as a rough estimate on
    // how much memory can be promoted into the old generation.
    // Otherwise we would crash when forcing promotion of all young
    // live objects.
    if (!young_page) young_page = NormalPage::FromHeapObject(byte_array);
    if (NormalPage::FromHeapObject(byte_array) != young_page) break;

    for (uint32_t j = 0; j < M; j++) {
      byte_array->set(j, 0x31);
    }
    // Add the array in root set.
    handle(byte_array, isolate);
  }
  auto reset_oom = [](void* data, size_t limit, size_t) -> size_t {
    reinterpret_cast<HeapTestWithStressCompaction*>(data)->SetForceOOM(false);
    return limit;
  };
  heap()->AddNearHeapLimitCallback(
      reset_oom, static_cast<HeapTestWithStressCompaction*>(this));

  {
    // Ensure that incremental marking is not started unexpectedly.
    AlwaysAllocateScopeForTesting always_allocate(heap());

    // Make sure the byte arrays will be promoted on the next GC.
    InvokeMinorGC();
    // This number is close to large free list category threshold.
    const uint32_t N = 0x3EEE;

    std::vector<Tagged<FixedArray>> arrays;
    std::set<NormalPage*> pages;
    Tagged<FixedArray> array;
    // Fill all pages with fixed arrays.
    SetForceOOM(true);
    while (
        AllocateFixedArrayForTest(heap(), N, AllocationType::kOld).To(&array)) {
      arrays.push_back(array);
      pages.insert(NormalPage::FromHeapObject(array));
      // Add the array in root set.
      handle(array, isolate);
    }
    SetForceOOM(false);
    size_t initial_pages = pages.size();
    // Expand and fill two pages with fixed array to ensure enough space both
    // the young objects and the evacuation candidate pages.
    while (
        AllocateFixedArrayForTest(heap(), N, AllocationType::kOld).To(&array)) {
      arrays.push_back(array);
      pages.insert(NormalPage::FromHeapObject(array));
      // Add the array in root set.
      handle(array, isolate);
      // Do not expand anymore.
      if (pages.size() - initial_pages == 2) {
        SetForceOOM(true);
      }
    }
    // Expand and mark the new page as evacuation candidate.
    SetForceOOM(false);
    {
      DirectHandle<HeapObject> ec_obj =
          factory->NewFixedArray(5000, AllocationType::kOld);
      NormalPage* ec_page = NormalPage::FromHeapObject(*ec_obj);
      ForceEvacuationCandidate(ec_page);
      // Make all arrays point to evacuation candidate so that
      // slots are recorded for them.
      for (size_t j = 0; j < arrays.size(); j++) {
        array = arrays[j];
        for (uint32_t i = 0; i < N; i++) {
          array->set(i, *ec_obj);
        }
      }
    }
    EXPECT_TRUE(heap()->incremental_marking()->IsStopped());
    SimulateIncrementalMarking();
    for (size_t j = 0; j < arrays.size(); j++) {
      heap()->RightTrimArray(arrays[j], 1, N);
    }
  }

  // Force allocation from the free list.
  SetForceOOM(true);
  InvokeMajorGC();
  heap()->RemoveNearHeapLimitCallback(reset_oom, 0);
}

TEST_F(HeapTest, Regress598319) {
  if (!v8_flags.incremental_marking) return;
  ManualGCScope manual_gc_scope(i_isolate());
  // This test ensures that no white objects can cross the progress bar of large
  // objects during incremental marking. It checks this by using Shift() during
  // incremental marking.
  v8::HandleScope scope(v8_isolate());
  Isolate* isolate = i_isolate();

  // The size of the array should be larger than kProgressBarScanningChunk.
  const uint32_t kNumberOfObjects =
      std::max(FixedArray::kMaxRegularLength + 1, 128 * KB);

  struct Arr {
    Arr(v8::Isolate* v8_isolate, Isolate* isolate, uint32_t number_of_objects) {
      root = isolate->factory()->NewFixedArray(1, AllocationType::kOld);
      {
        // Temporary scope to avoid getting any other objects into the root set.
        v8::HandleScope new_scope(v8_isolate);
        DirectHandle<FixedArray> tmp = isolate->factory()->NewFixedArray(
            number_of_objects, AllocationType::kOld);
        root->set(0, *tmp);
        const uint32_t length = get()->length().value();
        for (uint32_t i = 0; i < length; i++) {
          tmp = isolate->factory()->NewFixedArray(100, AllocationType::kOld);
          get()->set(i, *tmp);
        }
      }
      global_root.Reset(v8_isolate, v8::Utils::ToLocal(Cast<Object>(root)));
    }

    Tagged<FixedArray> get() { return Cast<FixedArray>(root->get(0)); }

    Handle<FixedArray> root;

    // Store array in global as well to make it part of the root set when
    // starting incremental marking.
    v8::Global<v8::Value> global_root;
  } arr(v8_isolate(), isolate, kNumberOfObjects);

  EXPECT_EQ(arr.get()->length().value(), kNumberOfObjects);
  EXPECT_TRUE(heap()->lo_space()->Contains(arr.get()));
  LargePage* page = LargePage::FromHeapObject(isolate, arr.get());
  ASSERT_NE(nullptr, page);

  // GC to cleanup state
  InvokeMajorGC();
  if (heap()->sweeping_in_progress()) {
    heap()->EnsureSweepingCompleted(
        Heap::SweepingForcedFinalizationMode::kV8Only,
        CompleteSweepingReason::kTesting);
  }

  EXPECT_TRUE(heap()->lo_space()->Contains(arr.get()));
  IncrementalMarking* marking = heap()->incremental_marking();
  MarkingState* marking_state = heap()->marking_state();
  EXPECT_TRUE(marking_state->IsUnmarked(arr.get()));

  for (uint32_t i = 0; i < arr.get()->length().value(); i++) {
    Tagged<HeapObject> arr_value = Cast<HeapObject>(arr.get()->get(i));
    EXPECT_TRUE(marking_state->IsUnmarked(arr_value));
  }

  // Start incremental marking.
  EXPECT_TRUE(marking->IsMarking() || marking->IsStopped());
  if (marking->IsStopped()) {
    heap()->StartIncrementalMarking(GCFlag::kNoFlags,
                                    GarbageCollectionReason::kTesting);
  }
  EXPECT_TRUE(marking->IsMarking());

  // Check that we have not marked the interesting array during root scanning.
  for (uint32_t i = 0; i < arr.get()->length().value(); i++) {
    Tagged<HeapObject> arr_value = Cast<HeapObject>(arr.get()->get(i));
    EXPECT_TRUE(marking_state->IsUnmarked(arr_value));
  }

  // Now we search for a state where we are in incremental marking and have
  // only partially marked the large object.
  static constexpr auto kSmallStepSize =
      v8::base::TimeDelta::FromMillisecondsD(0.1);
  static constexpr size_t kSmallMaxBytesToMark = 100;
  while (!marking->IsMarkingComplete()) {
    marking->AdvanceForTesting(kSmallStepSize, kSmallMaxBytesToMark);
    MarkingProgressTracker& progress_tracker = page->marking_progress_tracker();
    if (progress_tracker.IsEnabled() &&
        progress_tracker.GetCurrentChunkForTesting() > 0) {
      EXPECT_NE(progress_tracker.GetCurrentChunkForTesting(),
                static_cast<size_t>(arr.get()->Size()));
      {
        // Shift by 1, effectively moving one white object across the progress
        // bar, meaning that we will miss marking it.
        v8::HandleScope new_scope(v8_isolate());
        DirectHandle<JSArray> js_array =
            isolate->factory()->NewJSArrayWithElements(
                DirectHandle<FixedArray>(arr.get(), isolate));
        js_array->GetElementsAccessor()->Shift(isolate, js_array);
      }
      break;
    }
  }

  SafepointScope safepoint_scope(isolate,
                                 kGlobalSafepointForSharedSpaceIsolate);
  MarkingBarrier::PublishAll(heap());

  // Finish marking with bigger steps to speed up test.
  static constexpr auto kLargeStepSize =
      v8::base::TimeDelta::FromMilliseconds(1000);
  while (!marking->IsMarkingComplete()) {
    marking->AdvanceForTesting(kLargeStepSize);
  }
  EXPECT_TRUE(marking->IsMarkingComplete());

  // All objects need to be black after marking. If a white object crossed the
  // progress bar, we would fail here.
  for (uint32_t i = 0; i < arr.get()->length().value(); i++) {
    Tagged<HeapObject> arr_value = Cast<HeapObject>(arr.get()->get(i));
    EXPECT_TRUE(HeapLayout::InReadOnlySpace(arr_value) ||
                marking_state->IsMarked(arr_value));
  }
}

namespace {
DirectHandle<FixedArray> ShrinkArrayAndCheckSize(HeapTest* test, int length) {
  Heap* heap = test->heap();
  DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap);
  // Make sure there is no garbage and the compilation cache is empty.
  for (int i = 0; i < 5; i++) {
    test->InvokeMajorGC();
  }
  heap->EnsureSweepingCompleted(Heap::SweepingForcedFinalizationMode::kV8Only,
                                CompleteSweepingReason::kTesting);
  // Disable LAB, such that calculations with SizeOfObjects() and object size
  // are correct.
  heap->DisableInlineAllocation();
  size_t size_before_allocation = heap->SizeOfObjects();
  IndirectHandle<FixedArray> array(
      *heap->isolate()->factory()->NewFixedArray(length, AllocationType::kOld),
      heap->isolate());
  size_t size_after_allocation = heap->SizeOfObjects();
  EXPECT_EQ(size_after_allocation, size_before_allocation + array->Size());
  array->RightTrim(heap->isolate(), 1);
  size_t size_after_shrinking = heap->SizeOfObjects();
  // Shrinking does not change the space size immediately.
  EXPECT_EQ(size_after_allocation, size_after_shrinking);
  // GC and sweeping updates the size to account for shrinking.
  test->InvokeMajorGC();
  heap->EnsureSweepingCompleted(Heap::SweepingForcedFinalizationMode::kV8Only,
                                CompleteSweepingReason::kTesting);
  size_t size_after_gc = heap->SizeOfObjects();
  EXPECT_EQ(size_after_gc, size_before_allocation + array->Size());
  return array;
}
}  // namespace

TEST_F(HeapTest, Regress609761) {
  ManualGCScope manual_gc_scope(i_isolate());
  v8::HandleScope scope(v8_isolate());
  int length = kMaxRegularHeapObjectSize / kTaggedSize + 1;
  DirectHandle<FixedArray> array = ShrinkArrayAndCheckSize(this, length);
  EXPECT_TRUE(heap()->lo_space()->Contains(*array));
}

TEST_F(HeapTest, LiveBytes) {
  ManualGCScope manual_gc_scope(i_isolate());
  v8::HandleScope scope(v8_isolate());
  DirectHandle<FixedArray> array = ShrinkArrayAndCheckSize(this, 2000);
  EXPECT_TRUE(heap()->old_space()->Contains(*array));
}

TEST_F(HeapTest, Regress615489) {
  if (!v8_flags.incremental_marking) return;
  ManualGCScope manual_gc_scope(i_isolate());
  v8::HandleScope scope(v8_isolate());
  Heap* heap = this->heap();
  Isolate* isolate = heap->isolate();
  InvokeMajorGC();

  IncrementalMarking* marking = heap->incremental_marking();
  if (heap->sweeping_in_progress()) {
    heap->EnsureSweepingCompleted(Heap::SweepingForcedFinalizationMode::kV8Only,
                                  CompleteSweepingReason::kTesting);
  }
  EXPECT_TRUE(marking->IsMarking() || marking->IsStopped());
  if (marking->IsStopped()) {
    heap->StartIncrementalMarking(GCFlag::kNoFlags,
                                  GarbageCollectionReason::kTesting);
  }
  EXPECT_TRUE(marking->IsMarking());
  EXPECT_TRUE(marking->black_allocation());
  {
    AlwaysAllocateScopeForTesting always_allocate(heap);
    v8::HandleScope inner(v8_isolate());
    isolate->factory()->NewFixedArray(500, AllocationType::kOld)->Size();
  }
  static constexpr auto kStepSize = v8::base::TimeDelta::FromMilliseconds(100);
  while (!marking->IsMarkingComplete()) {
    marking->AdvanceForTesting(kStepSize);
  }
  EXPECT_TRUE(marking->IsMarkingComplete());
  size_t size_before = heap->SizeOfObjects();
  InvokeMajorGC();
  size_t size_after = heap->SizeOfObjects();
  // Live size does not increase after garbage collection.
  EXPECT_LE(size_after, size_before);
}

TEST_F(HeapTest, Regress631969) {
  if (!v8_flags.incremental_marking) return;
  ManualGCScope manual_gc_scope(i_isolate());
  ManualEvacuationCandidatesSelectionScope
      manual_evacuation_candidate_selection_scope(manual_gc_scope);
  v8_flags.parallel_compaction.Set(false);
  v8::HandleScope scope(v8_isolate());
  Heap* heap = this->heap();
  // Get the heap in clean state.
  InvokeMajorGC();
  InvokeMajorGC();
  Isolate* isolate = i_isolate();
  Factory* factory = isolate->factory();
  // Allocate two strings in a fresh page and mark the page as evacuation
  // candidate.
  SimulateFullSpace(heap->old_space());
  Handle<String> s1 =
      factory->NewStringFromStaticChars("123456789", AllocationType::kOld);
  Handle<String> s2 =
      factory->NewStringFromStaticChars("01234", AllocationType::kOld);
  ForceEvacuationCandidate(NormalPage::FromHeapObject(*s1));

  SimulateIncrementalMarking(false);

  // Allocate a cons string and promote it to a fresh page in the old space.
  DirectHandle<String> s3 = factory->NewConsString(s1, s2).ToHandleChecked();
  EmptyNewSpaceUsingGC();

  SimulateIncrementalMarking(false);

  // Finish incremental marking.
  static constexpr auto kStepSize = v8::base::TimeDelta::FromMilliseconds(100);
  IncrementalMarking* marking = heap->incremental_marking();
  while (!marking->IsMarkingComplete()) {
    marking->AdvanceForTesting(kStepSize);
  }

  CHECK(String::MakeExternal(isolate, s3,
                             new StaticOneByteResource("12345678901234")));
  InvokeMajorGC();
}

TEST_F(HeapTest, RightTrimFixedArrayWithBlackAllocatedPages) {
  if (!v8_flags.incremental_marking) return;
  ManualGCScope manual_gc_scope(i_isolate());
  v8::HandleScope scope(v8_isolate());
  Heap* heap = this->heap();
  Isolate* isolate = i_isolate();
  InvokeMajorGC();

  IncrementalMarking* marking = heap->incremental_marking();
  if (heap->sweeping_in_progress()) {
    heap->EnsureSweepingCompleted(Heap::SweepingForcedFinalizationMode::kV8Only,
                                  CompleteSweepingReason::kTesting);
  }
  EXPECT_TRUE(marking->IsMarking() || marking->IsStopped());
  if (marking->IsStopped()) {
    heap->StartIncrementalMarking(GCFlag::kNoFlags,
                                  GarbageCollectionReason::kTesting);
  }
  EXPECT_TRUE(marking->IsMarking());
  EXPECT_TRUE(marking->black_allocation());

  // Ensure that we allocate a new page, set up a bump pointer area, and
  // perform the allocation on a black allocated page.
  SimulateFullSpace(heap->old_space());
  isolate->factory()->NewFixedArray(10, AllocationType::kOld);

  // Allocate the fixed array that will be trimmed later.
  DirectHandle<FixedArray> array =
      isolate->factory()->NewFixedArray(100, AllocationType::kOld);
  Address start_address = array->address();
  Address end_address = start_address + array->Size();
  NormalPage* page = NormalPage::FromHeapObject(*array);
  EXPECT_TRUE(page->is_black_allocated());
  EXPECT_TRUE(heap->old_space()->Contains(*array));

  // Trim it once by one word, which shouldn't affect the BLACK_ALLOCATED flag.
  Address previous = end_address - kTaggedSize;
  isolate->heap()->RightTrimArray(*array, 99, 100);

  Tagged<HeapObject> filler = HeapObject::FromAddress(previous);
  EXPECT_TRUE(IsFreeSpaceOrFiller(filler));
  EXPECT_TRUE(page->is_black_allocated());

  InvokeAtomicMajorGC();
  EXPECT_FALSE(NormalPage::FromHeapObject(*array)->is_black_allocated());

  heap->StartIncrementalMarking(GCFlag::kNoFlags,
                                GarbageCollectionReason::kTesting);

  // Allocate the large fixed array that will be trimmed later.
  array = isolate->factory()->NewFixedArray(200000, AllocationType::kOld);
  EXPECT_TRUE(heap->lo_space()->Contains(*array));
  EXPECT_FALSE(BasePage::FromHeapObject(*array)->is_black_allocated());

  InvokeAtomicMajorGC();
  EXPECT_FALSE(BasePage::FromHeapObject(*array)->is_black_allocated());
}

TEST_F(HeapTest, Regress618958) {
  if (!v8_flags.incremental_marking) return;
  v8::HandleScope scope(v8_isolate());
  Heap* heap = this->heap();
  bool isolate_is_locked = true;
  v8::ExternalMemoryAccounter accounter;
  accounter.Increase(v8_isolate(), 100 * MB);
  int mark_sweep_count_before = heap->ms_count();
  heap->MemoryPressureNotification(MemoryPressureLevel::kCritical,
                                   isolate_is_locked);
  int mark_sweep_count_after = heap->ms_count();
  int mark_sweeps_performed = mark_sweep_count_after - mark_sweep_count_before;
  // The memory pressuer handler either performed two GCs or performed one and
  // started incremental marking.
  EXPECT_TRUE(mark_sweeps_performed == 2 ||
              (mark_sweeps_performed == 1 &&
               !heap->incremental_marking()->IsStopped()));
  accounter.Decrease(v8_isolate(), 100 * MB);
}

TEST_F(HeapTest, YoungGenerationLargeObjectAllocationScavenge) {
  ManualGCScope manual_gc_scope(i_isolate());
  v8::HandleScope scope(v8_isolate());
  Isolate* isolate = i_isolate();
  if (!isolate->serializer_enabled()) return;

  DirectHandle<FixedArray> array_small =
      isolate->factory()->NewFixedArray(200000);
  MemoryChunk* chunk = MemoryChunk::FromHeapObject(*array_small);
  BasePage* metadata = chunk->Metadata(isolate);
  EXPECT_EQ(NEW_LO_SPACE, SbxCast<MutablePage>(metadata)->owner_identity());
  EXPECT_TRUE(metadata->is_large());
  EXPECT_TRUE(chunk->IsToPage());

  DirectHandle<Object> number = isolate->factory()->NewHeapNumber(123.456);
  array_small->set(0, *number);

  InvokeMinorGC();

  // After the first young generation GC array_small will be in the old
  // generation large object space.
  chunk = MemoryChunk::FromHeapObject(*array_small);
  EXPECT_EQ(LO_SPACE,
            SbxCast<MutablePage>(chunk->Metadata())->owner_identity());
  EXPECT_FALSE(chunk->InYoungGeneration());

  InvokeMemoryReducingMajorGCs();
}

TEST_F(HeapTest, YoungGenerationLargeObjectAllocationMarkCompact) {
  ManualGCScope manual_gc_scope(i_isolate());
  v8::HandleScope scope(v8_isolate());
  Isolate* isolate = i_isolate();
  if (!isolate->serializer_enabled()) return;

  DirectHandle<FixedArray> array_small =
      isolate->factory()->NewFixedArray(200000);
  MemoryChunk* chunk = MemoryChunk::FromHeapObject(*array_small);
  BasePage* metadata = chunk->Metadata(isolate);
  EXPECT_EQ(NEW_LO_SPACE, SbxCast<MutablePage>(metadata)->owner_identity());
  EXPECT_TRUE(metadata->is_large());
  EXPECT_TRUE(chunk->IsToPage());

  DirectHandle<Object> number = isolate->factory()->NewHeapNumber(123.456);
  array_small->set(0, *number);

  InvokeMajorGC();

  // After the first full GC array_small will be in the old generation
  // large object space.
  chunk = MemoryChunk::FromHeapObject(*array_small);
  EXPECT_EQ(LO_SPACE,
            SbxCast<MutablePage>(chunk->Metadata())->owner_identity());
  EXPECT_FALSE(chunk->InYoungGeneration());

  InvokeMemoryReducingMajorGCs();
}

TEST_F(HeapTest, YoungGenerationLargeObjectAllocationReleaseScavenger) {
  v8::HandleScope scope(v8_isolate());
  Isolate* isolate = i_isolate();
  if (!isolate->serializer_enabled()) return;

  {
    HandleScope new_scope(isolate);
    for (int i = 0; i < 10; i++) {
      DirectHandle<FixedArray> array_small =
          isolate->factory()->NewFixedArray(20000);
      MemoryChunk* chunk = MemoryChunk::FromHeapObject(*array_small);
      EXPECT_EQ(NEW_LO_SPACE,
                SbxCast<MutablePage>(chunk->Metadata())->owner_identity());
      EXPECT_TRUE(chunk->IsToPage());
    }
  }

  InvokeMinorGC();
  EXPECT_TRUE(isolate->heap()->new_lo_space()->IsEmpty());
  EXPECT_EQ(0u, isolate->heap()->new_lo_space()->Size());
  EXPECT_EQ(0u, isolate->heap()->new_lo_space()->SizeOfObjects());
  EXPECT_TRUE(isolate->heap()->lo_space()->IsEmpty());
  EXPECT_EQ(0u, isolate->heap()->lo_space()->Size());
  EXPECT_EQ(0u, isolate->heap()->lo_space()->SizeOfObjects());
}

TEST_F(HeapTest, UncommitUnusedLargeObjectMemory) {
  v8::HandleScope scope(v8_isolate());
  Isolate* isolate = i_isolate();

  DirectHandle<FixedArray> array =
      isolate->factory()->NewFixedArray(200000, AllocationType::kOld);
  MemoryChunk* chunk = MemoryChunk::FromHeapObject(*array);
  MutablePage* page = SbxCast<MutablePage>(chunk->Metadata());
  EXPECT_EQ(page->owner_identity(), LO_SPACE);

  intptr_t size_before = array->Size();
  size_t committed_memory_before = page->CommittedPhysicalMemory();

  array->RightTrim(isolate, 1);
  EXPECT_LT(array->Size(), size_before);

  InvokeMajorGC();
  EXPECT_LT(page->CommittedPhysicalMemory(), committed_memory_before);
  size_t shrinked_size = RoundUp(
      (array->address() - chunk->address()) + array->Size(), CommitPageSize());
  EXPECT_EQ(shrinked_size, page->CommittedPhysicalMemory());
}

namespace {
struct OOMCallbackTracker {
  static constexpr int kHeapLimit = 100 * MB;
  static Isolate* oom_isolate;
  static void Callback(const char* location, const OOMDetails&) {
    Heap* heap = oom_isolate->heap();
    size_t kSlack = heap->new_space() ? heap->MaxSemiSpaceSize() : 0;
    CHECK_LE(heap->OldGenerationCapacity(), kHeapLimit + kSlack);
    base::OS::PrintError("Reached OOM callback.\n");
    base::OS::Abort();
  }
};

Isolate* OOMCallbackTracker::oom_isolate = nullptr;

// The bodies of the OutOfMemory* death tests below are kept in separate
// functions instead of being passed to ASSERT_DEATH_IF_SUPPORTED directly:
// macros expanded inside the death test statement (e.g. CHECK_*) can introduce
// top-level commas, which the nested ASSERT_DEATH expansion would treat as
// argument separators.

void RunOutOfMemory() {
  v8_flags.max_old_space_size.Set(OOMCallbackTracker::kHeapLimit / MB);
  v8::Isolate::CreateParams create_params;
  std::unique_ptr<v8::ArrayBuffer::Allocator> allocator(
      v8::ArrayBuffer::Allocator::NewDefaultAllocator());
  create_params.array_buffer_allocator = allocator.get();
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  v8::Isolate::Scope isolate_scope(isolate);
  Isolate* i_isolate = reinterpret_cast<Isolate*>(isolate);
  OOMCallbackTracker::oom_isolate = i_isolate;
  isolate->SetOOMErrorHandler(OOMCallbackTracker::Callback);
  PtrComprCageAccessScope ptr_compr_cage_access_scope(i_isolate);
  Factory* factory = i_isolate->factory();
  HandleScope handle_scope(i_isolate);
  while (true) {
    factory->NewFixedArray(100);
  }
}

void RunOutOfMemoryIneffectiveGC() {
  v8_flags.max_old_space_size.Set(OOMCallbackTracker::kHeapLimit / MB);
  // The test timeouts on some platforms with the default 95% heap size
  // threshold.
  v8_flags.ineffective_gc_size_threshold.Set(0.8);
  v8::Isolate::CreateParams create_params;
  std::unique_ptr<v8::ArrayBuffer::Allocator> allocator(
      v8::ArrayBuffer::Allocator::NewDefaultAllocator());
  create_params.array_buffer_allocator = allocator.get();
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  Isolate* i_isolate = reinterpret_cast<Isolate*>(isolate);
  OOMCallbackTracker::oom_isolate = i_isolate;
  isolate->SetOOMErrorHandler(OOMCallbackTracker::Callback);
  Factory* factory = i_isolate->factory();
  Heap* heap = i_isolate->heap();
  {
    v8::Isolate::Scope isolate_scope(isolate);
    PtrComprCageAccessScope ptr_compr_cage_access_scope(i_isolate);
    std::vector<Handle<FixedArray>> arrays;
    InvokeMajorGC(i_isolate);

    HandleScope scope(i_isolate);
    const size_t heap_threshold = heap->MaxOldGenerationSize() * 0.8;
    while (heap->OldGenerationSizeOfObjects() < heap_threshold) {
      arrays.push_back(factory->NewFixedArray(1000, AllocationType::kOld));
      // This ensures OldGenerationSizeOfObjects() remains above the
      // threshold even after a last resort GC.
      if (heap->OldGenerationSizeOfObjects() >= heap_threshold) {
        heap->CollectAllAvailableGarbage(GarbageCollectionReason::kLastResort);
      }
    }
    {
      int initial_ms_count = heap->ms_count();
      int ineffective_ms_start = initial_ms_count;
      while (heap->ms_count() < initial_ms_count + 10) {
        HandleScope inner_scope(i_isolate);
        arrays.push_back(factory->NewFixedArray(30000, AllocationType::kOld));
        if (heap->tracer()->AverageMarkCompactMutatorUtilization() >= 0.3) {
          ineffective_ms_start = heap->ms_count() + 1;
        }
      }
      int consecutive_ineffective_ms = heap->ms_count() - ineffective_ms_start;
      if (heap->tracer()->AverageMarkCompactMutatorUtilization() < 0.3) {
        // The threshold for consecutive MC is 4, but
        // CollectAllAvailableGarbage can run 2 cycles which counts as 1
        // "ineffective MC".
        CHECK_LE(consecutive_ineffective_ms, 8);
      }
    }
  }
  isolate->Dispose();
  base::OS::PrintError("Reached end of test.\n");
  base::OS::Abort();
}

void RunOutOfMemoryIneffectiveGCRunningJS() {
  v8_flags.max_old_space_size.Set(10);
  v8::Isolate::CreateParams create_params;
  std::unique_ptr<v8::ArrayBuffer::Allocator> allocator(
      v8::ArrayBuffer::Allocator::NewDefaultAllocator());
  create_params.array_buffer_allocator = allocator.get();
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  Isolate* i_isolate = reinterpret_cast<Isolate*>(isolate);
  OOMCallbackTracker::oom_isolate = i_isolate;

  isolate->SetOOMErrorHandler(OOMCallbackTracker::Callback);

  v8::Isolate::Scope isolate_scope(isolate);
  v8::HandleScope handle_scope(isolate);
  v8::Local<v8::Context> context = v8::Context::New(isolate);
  context->Enter();

  // Test that source positions are not collected as part of a failing
  // GC, which will fail as allocation is disallowed. If the test works,
  // this should call OOMCallback and terminate without crashing.
  USE(v8::Script::Compile(context,
                          v8::String::NewFromUtf8Literal(isolate, R"javascript(
      var array = [];
      for(var i = 20000; i < 40000; ++i) {
        array.push(new Array(i));
      }
      )javascript"))
          .ToLocalChecked()
          ->Run(context));

  FATAL("Should not get here as OOMCallback should be called");
}
}  // namespace

TEST_F(TestWithPlatform, OutOfMemory) {
  if (v8_flags.stress_incremental_marking) return;
#ifdef VERIFY_HEAP
  if (v8_flags.verify_heap) return;
#endif
  ASSERT_DEATH_IF_SUPPORTED(RunOutOfMemory(), "Reached OOM callback.");
}

TEST_F(TestWithPlatform, OutOfMemoryIneffectiveGC) {
  if (!v8_flags.detect_ineffective_gcs_near_heap_limit) return;
  if (v8_flags.stress_incremental_marking ||
      v8_flags.stress_concurrent_allocation) {
    return;
  }
#ifdef VERIFY_HEAP
  if (v8_flags.verify_heap) return;
#endif

  // The test either terminates in the OOM callback once ineffective GCs are
  // detected near the heap limit, or runs to completion if GCs remain
  // effective enough. Both outcomes are valid.
  ASSERT_DEATH_IF_SUPPORTED(
      RunOutOfMemoryIneffectiveGC(),
      ::testing::AnyOf(::testing::HasSubstr("Reached OOM callback."),
                       ::testing::HasSubstr("Reached end of test.")));
}

TEST_F(TestWithPlatform, OutOfMemoryIneffectiveGCRunningJS) {
  if (!v8_flags.detect_ineffective_gcs_near_heap_limit) return;
  if (v8_flags.stress_incremental_marking) return;

  ASSERT_DEATH_IF_SUPPORTED(RunOutOfMemoryIneffectiveGCRunningJS(),
                            "Reached OOM callback.");
}

TEST_F(TestWithHeapInternals, Regress779503) {
  // The following regression test ensures that the Scavenger does not allocate
  // over invalid slots. More specific, the Scavenger should not sweep a page
  // that it currently processes because it might allocate over the currently
  // processed slot.
  if (v8_flags.single_generation) return;
  const uint32_t kArraySize = 2048;
  ManualGCScope manual_gc_scope(i_isolate());
  Isolate* isolate = i_isolate();
  SealCurrentObjects();
  {
    HandleScope handle_scope(isolate);
    // The byte array filled with kHeapObjectTag ensures that we cannot read
    // from the slot again and interpret it as heap value. Doing so will crash.
    DirectHandle<ByteArray> byte_array =
        isolate->factory()->NewByteArray(kArraySize);
    EXPECT_TRUE(HeapLayout::InYoungGeneration(*byte_array));
    for (uint32_t i = 0; i < kArraySize; i++) {
      byte_array->set(i, kHeapObjectTag);
    }

    {
      HandleScope new_scope(isolate);
      // The FixedArray in old space serves as space for slots.
      DirectHandle<FixedArray> fixed_array =
          isolate->factory()->NewFixedArray(kArraySize, AllocationType::kOld);
      EXPECT_FALSE(HeapLayout::InYoungGeneration(*fixed_array));
      for (uint32_t i = 0; i < kArraySize; i++) {
        fixed_array->set(i, *byte_array);
      }
    }
    // Delay sweeper tasks to allow the scavenger to sweep the page it is
    // currently scavenging.
    SetDelaySweeperTasksForTesting(true);
    InvokeMajorGC();
    EXPECT_FALSE(HeapLayout::InYoungGeneration(*byte_array));
  }
  // Scavenging and sweeping the same page will crash as slots will be
  // overridden.
  InvokeMinorGC();
  SetDelaySweeperTasksForTesting(false);
}

namespace {
struct OutOfMemoryState {
  Heap* heap;
  bool oom_triggered;
  size_t old_generation_capacity_at_oom;
  size_t memory_allocator_size_at_oom;
  size_t new_space_capacity_at_oom;
  size_t new_lo_space_size_at_oom;
  size_t current_heap_limit;
  size_t initial_heap_limit;

  static size_t NearHeapLimitCallback(void* raw_state,
                                      size_t current_heap_limit,
                                      size_t initial_heap_limit) {
    OutOfMemoryState* state = static_cast<OutOfMemoryState*>(raw_state);
    Heap* heap = state->heap;
    state->oom_triggered = true;
    state->old_generation_capacity_at_oom = heap->OldGenerationCapacity();
    state->memory_allocator_size_at_oom = heap->memory_allocator()->Size();
    state->new_space_capacity_at_oom =
        heap->new_space() ? heap->new_space()->Capacity() : 0;
    state->new_lo_space_size_at_oom =
        heap->new_lo_space() ? heap->new_lo_space()->Size() : 0;
    state->current_heap_limit = current_heap_limit;
    state->initial_heap_limit = initial_heap_limit;
    return initial_heap_limit + 100 * MB;
  }

  static size_t MemoryAllocatorSizeFromHeapCapacity(size_t capacity) {
    // Size to capacity factor.
    double factor = NormalPage::kPageSize * 1.0 /
                    MemoryChunkLayout::AllocatableMemoryInDataPage();
    // Some tables (e.g. deoptimization table) are allocated directly with the
    // memory allocator. Allow some slack to account for them.
    size_t slack = 5 * MB;
    return static_cast<size_t>(capacity * factor) + slack;
  }
};
}  // namespace

TEST_F(TestWithPlatform, OutOfMemorySmallObjects) {
  if (v8_flags.stress_incremental_marking) return;
#ifdef VERIFY_HEAP
  if (v8_flags.verify_heap) return;
#endif
  const size_t kOldGenerationLimit = 50 * MB;
  FLAG_VALUE_SCOPE(max_old_space_size, kOldGenerationLimit / MB);
  std::unique_ptr<v8::ArrayBuffer::Allocator> allocator(
      v8::ArrayBuffer::Allocator::NewDefaultAllocator());
  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = allocator.get();
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  Isolate* i_isolate = reinterpret_cast<Isolate*>(isolate);
  Heap* heap = i_isolate->heap();
  Factory* factory = i_isolate->factory();
  OutOfMemoryState state;
  state.heap = heap;
  state.oom_triggered = false;
  heap->AddNearHeapLimitCallback(OutOfMemoryState::NearHeapLimitCallback,
                                 &state);
  {
    PtrComprCageAccessScope ptr_compr_cage_access_scope(i_isolate);

    v8::Isolate::Scope isolate_scope(isolate);
    HandleScope handle_scope(i_isolate);
    while (!state.oom_triggered) {
      factory->NewFixedArray(100);
    }
  }
  EXPECT_LE(state.old_generation_capacity_at_oom,
            kOldGenerationLimit + heap->MaxSemiSpaceSize());
  EXPECT_LE(kOldGenerationLimit,
            state.old_generation_capacity_at_oom + heap->MaxSemiSpaceSize());
  EXPECT_LE(state.memory_allocator_size_at_oom,
            OutOfMemoryState::MemoryAllocatorSizeFromHeapCapacity(
                state.old_generation_capacity_at_oom +
                2 * state.new_space_capacity_at_oom));
  isolate->Dispose();
}

TEST_F(TestWithPlatform, OutOfMemoryLargeObjects) {
  if (v8_flags.stress_incremental_marking) return;
#ifdef VERIFY_HEAP
  if (v8_flags.verify_heap) return;
#endif
  const size_t kOldGenerationLimit = 50 * MB;
  FLAG_VALUE_SCOPE(max_old_space_size, kOldGenerationLimit / MB);
  std::unique_ptr<v8::ArrayBuffer::Allocator> allocator(
      v8::ArrayBuffer::Allocator::NewDefaultAllocator());
  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = allocator.get();
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  Isolate* i_isolate = reinterpret_cast<Isolate*>(isolate);
  Heap* heap = i_isolate->heap();
  Factory* factory = i_isolate->factory();
  OutOfMemoryState state;
  state.heap = heap;
  state.oom_triggered = false;
  heap->AddNearHeapLimitCallback(OutOfMemoryState::NearHeapLimitCallback,
                                 &state);
  {
    v8::Isolate::Scope isolate_scope(isolate);
    PtrComprCageAccessScope ptr_compr_cage_access_scope(i_isolate);
    const int kFixedArrayLength = 1000000;
    {
      HandleScope handle_scope(i_isolate);
      while (!state.oom_triggered) {
        factory->NewFixedArray(kFixedArrayLength);
      }
    }
    EXPECT_LE(state.old_generation_capacity_at_oom,
              kOldGenerationLimit + state.new_space_capacity_at_oom +
                  state.new_lo_space_size_at_oom +
                  FixedArray::SizeFor(kFixedArrayLength));
    EXPECT_LE(kOldGenerationLimit, state.old_generation_capacity_at_oom +
                                       state.new_space_capacity_at_oom +
                                       state.new_lo_space_size_at_oom +
                                       FixedArray::SizeFor(kFixedArrayLength));
    EXPECT_LE(state.memory_allocator_size_at_oom,
              OutOfMemoryState::MemoryAllocatorSizeFromHeapCapacity(
                  state.old_generation_capacity_at_oom +
                  2 * state.new_space_capacity_at_oom +
                  state.new_lo_space_size_at_oom));
  }
  isolate->Dispose();
}

TEST_F(TestWithPlatform, RestoreHeapLimit) {
  if (v8_flags.stress_incremental_marking) return;
#ifdef VERIFY_HEAP
  if (v8_flags.verify_heap) return;
#endif
  ManualGCScope manual_gc_scope(nullptr);
  const size_t kOldGenerationLimit = 50 * MB;
  FLAG_VALUE_SCOPE(max_old_space_size, kOldGenerationLimit / MB);
  std::unique_ptr<v8::ArrayBuffer::Allocator> allocator(
      v8::ArrayBuffer::Allocator::NewDefaultAllocator());
  v8::Isolate::CreateParams create_params;
  create_params.array_buffer_allocator = allocator.get();
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  Isolate* i_isolate = reinterpret_cast<Isolate*>(isolate);
  Heap* heap = i_isolate->heap();
  Factory* factory = i_isolate->factory();

  {
    v8::Isolate::Scope isolate_scope(isolate);
    PtrComprCageAccessScope ptr_compr_cage_access_scope(i_isolate);

    // In this test, we need to invoke GC without stack, otherwise some objects
    // may not be reclaimed because of conservative stack scanning and the heap
    // limit may be reached.
    DisableConservativeStackScanningScopeForTesting no_stack_scanning(heap);

    OutOfMemoryState state;
    state.heap = heap;
    state.oom_triggered = false;
    heap->AddNearHeapLimitCallback(OutOfMemoryState::NearHeapLimitCallback,
                                   &state);
    heap->AutomaticallyRestoreInitialHeapLimit(0.5);
    const int kFixedArrayLength = 1000000;
    {
      HandleScope handle_scope(i_isolate);
      while (!state.oom_triggered) {
        factory->NewFixedArray(kFixedArrayLength);
      }
    }
    heap->MemoryPressureNotification(MemoryPressureLevel::kCritical, true);
    state.oom_triggered = false;
    {
      HandleScope handle_scope(i_isolate);
      while (!state.oom_triggered) {
        factory->NewFixedArray(kFixedArrayLength);
      }
    }
    EXPECT_EQ(state.current_heap_limit, state.initial_heap_limit);
  }

  isolate->Dispose();
}

// The test only runs on 64-bit, because it simulates allocating ~9Gb
// external memory.
#if defined(V8_TARGET_ARCH_64_BIT)
namespace {
class DeleteNative {
 public:
  static constexpr ManagedTypeId kTypeID = ManagedTypeId::kTestDeleteNative;
};
}  // namespace

TEST_F(HeapTest, Regress8014) {
  Isolate* isolate = i_isolate();
  Heap* heap = isolate->heap();
  {
    HandleScope scope(isolate);
    for (int i = 0; i < 10000; i++) {
      auto handle = CppGCManaged<DeleteNative>::Create(
          isolate, 1000000, std::make_shared<DeleteNative>());
      USE(handle);
    }
  }
  int ms_count = heap->ms_count();
  heap->MemoryPressureNotification(MemoryPressureLevel::kCritical, true);
  // Several GCs can be triggred by the above call.
  // The bad case triggers 10000 GCs.
  EXPECT_LE(heap->ms_count(), ms_count + 10);
}
#endif

TEST_F(HeapTest, Regress8617) {
  if (!v8_flags.incremental_marking) return;
  ManualGCScope manual_gc_scope(i_isolate());
  ManualEvacuationCandidatesSelectionScope
      manual_evacuation_candidate_selection_scope(manual_gc_scope);
  Isolate* isolate = i_isolate();
  Heap* heap = isolate->heap();
  HandleScope scope(isolate);
  SimulateFullSpace(heap->old_space());
  // Step 1. Create a function and ensure that it is in the old space.
  DirectHandle<Object> foo = RunJS(
      "function foo() { return 42; };"
      "foo;");
  if (HeapLayout::InYoungGeneration(*foo)) {
    EmptyNewSpaceUsingGC();
  }
  // Step 2. Create an object with a reference to foo in the descriptor array.
  RunJS(
      "var obj = {};"
      "obj.method = foo;"
      "obj;");
  // Step 3. Make sure that foo moves during Mark-Compact.
  NormalPage* ec_page = NormalPage::FromAddress((*foo).ptr());
  ForceEvacuationCandidate(ec_page);
  // Step 4. Start incremental marking.
  SimulateIncrementalMarking(false);
  EXPECT_TRUE(ec_page->Chunk()->IsEvacuationCandidate());
  // Step 5. Install a new descriptor array on the map of the object.
  // This runs the marking barrier for the descriptor array.
  // In the bad case it sets the number of marked descriptors but does not
  // change the color of the descriptor array.
  RunJS("obj.bar = 10;");
  // Step 6. Promote the descriptor array to old space. During promotion
  // the Scavenger will not record the slot of foo in the descriptor array.
  EmptyNewSpaceUsingGC();
  // Step 7. Complete the Mark-Compact.
  InvokeMajorGC();
  // Step 8. Use the descriptor for foo, which contains a stale pointer.
  RunJS("obj.method()");
}

TEST_F(TestWithHeapInternals, MemoryReducerActivationForSmallHeaps) {
  if (v8_flags.single_generation || !v8_flags.memory_reducer) return;
  if (v8_flags.memory_reducer_limit_based) return;
  ManualGCScope manual_gc_scope(i_isolate());
  EXPECT_EQ(MemoryReducerStateId(), MemoryReducer::kUninit);
  v8::HandleScope handle_scope(v8_isolate());
  v8::Local<v8::Context> context = v8::Context::New(v8_isolate());
  v8::Context::Scope context_scope(context);
  const size_t kActivationThreshold = 1 * MB;
  size_t initial_capacity = heap()->OldGenerationCapacity();
  while (heap()->OldGenerationCapacity() <
         initial_capacity + kActivationThreshold) {
    factory()->NewFixedArray(1 * KB, AllocationType::kOld);
  }
  EXPECT_EQ(MemoryReducerStateId(), MemoryReducer::kWait);
}

TEST_F(TestWithHeapInternals, AllocateExternalBackingStore) {
  ManualGCScope manual_gc_scope(i_isolate());
  Isolate* isolate = i_isolate();
  Heap* heap = isolate->heap();
  int initial_ms_count = heap->ms_count();
  void* result =
      heap->AllocateExternalBackingStore([](size_t) { return nullptr; }, 10);
  EXPECT_EQ(nullptr, result);
  // At least two GCs should happen.
  EXPECT_LE(2, heap->ms_count() - initial_ms_count);
}

namespace {
DirectHandle<InstructionStream> DummyOptimizedCode(
    Isolate* isolate, CodeKind kind = CodeKind::TURBOFAN_JS) {
  uint8_t buffer[Assembler::kDefaultBufferSize];
  MacroAssembler masm(isolate, CodeObjectRequired{true},
                      ExternalAssemblerBuffer(buffer, sizeof(buffer)));
  CodeDesc desc;
#if V8_TARGET_ARCH_ARM64
  UseScratchRegisterScope temps(&masm);
  Register tmp = temps.AcquireX();
  masm.Mov(tmp, Operand(isolate->factory()->undefined_value()));
  masm.Push(tmp, tmp);
#else
  masm.Push(isolate->factory()->undefined_value());
  masm.Push(isolate->factory()->undefined_value());
#endif
  masm.Drop(2);
  masm.GetCode(isolate, &desc);
  Factory::CodeBuilder builder(isolate, desc, kind);
  builder.set_self_reference(masm.CodeObject())
      .set_empty_source_position_table();
  if (CodeKindUsesDeoptimizationData(kind)) {
    builder.set_deoptimization_data(DeoptimizationData::Empty(isolate));
  }
  DirectHandle<InstructionStream> code(builder.Build()->instruction_stream(),
                                       isolate);
  EXPECT_TRUE(IsInstructionStream(*code));
  return code;
}
}  // namespace

TEST_F(HeapTest, CodeObjectRegistry) {
  // We turn off compaction to ensure that code is not moving.
  v8_flags.compact.Set(false);

  Isolate* isolate = i_isolate();

  DirectHandle<InstructionStream> code1;
  HandleScope outer_scope(isolate);
  Address code2_address;
  {
    // Ensure that both code objects end up on the same page.
    EXPECT_TRUE(
        heap()->allocator()->code_space_allocator()->EnsureAllocationForTesting(
            MemoryChunkLayout::MaxRegularCodeObjectSize(),
            AllocationAlignment::kTaggedAligned, AllocationOrigin::kRuntime));
    code1 = DummyOptimizedCode(isolate);
    DirectHandle<InstructionStream> code2 = DummyOptimizedCode(isolate);
    code2_address = code2->address();

    EXPECT_EQ(MutablePage::FromHeapObject(isolate, *code1),
              MutablePage::FromHeapObject(isolate, *code2));
    EXPECT_TRUE(MutablePage::FromHeapObject(isolate, *code1)
                    ->Contains(code1->address()));
    EXPECT_TRUE(MutablePage::FromHeapObject(isolate, *code2)
                    ->Contains(code2->address()));
  }
  InvokeMemoryReducingMajorGCs();
  EXPECT_TRUE(
      MutablePage::FromHeapObject(isolate, *code1)->Contains(code1->address()));
  EXPECT_TRUE(MutablePage::FromAddress(isolate, code2_address)
                  ->Contains(code2_address));
}

TEST_F(TestWithHeapInternals, Regress9701) {
  ManualGCScope manual_gc_scope(i_isolate());
  if (!v8_flags.incremental_marking) return;
  v8::HandleScope handle_scope(v8_isolate());
  v8::Local<v8::Context> context = v8::Context::New(v8_isolate());
  v8::Context::Scope context_scope(context);
  // Start with an empty new space.
  InvokeMinorGC();

  int mark_sweep_count_before = heap()->ms_count();
  // Allocate many short living array buffers.
  for (int i = 0; i < 1000; i++) {
    HandleScope scope(i_isolate());
    i_isolate()->factory()->NewJSArrayBufferAndBackingStore(
        64 * KB, InitializedFlag{true});
  }
  int mark_sweep_count_after = heap()->ms_count();
  // We expect only scavenges, no full GCs.
  EXPECT_EQ(mark_sweep_count_before, mark_sweep_count_after);
}

#if defined(V8_TARGET_ARCH_64_BIT) && !defined(V8_OS_ANDROID)
TEST_F(TestWithPlatform, HugeHeapLimit) {
  uint64_t kMemoryGB = 16;
  v8::Isolate::CreateParams create_params;
  std::unique_ptr<v8::ArrayBuffer::Allocator> allocator(
      v8::ArrayBuffer::Allocator::NewDefaultAllocator());
  create_params.array_buffer_allocator = allocator.get();
  create_params.constraints.ConfigureDefaults(kMemoryGB * GB, kMemoryGB * GB);
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  Isolate* i_isolate = reinterpret_cast<Isolate*>(isolate);
#ifdef V8_COMPRESS_POINTERS
  size_t kExpectedHeapLimit = Heap::kAllocatorLimitOnMaxOldGenerationSize;
#else
  size_t kExpectedHeapLimit = size_t{4} * GB;
#endif
  EXPECT_EQ(kExpectedHeapLimit, i_isolate->heap()->MaxOldGenerationSize());
  EXPECT_LT(size_t{3} * GB, i_isolate->heap()->MaxOldGenerationSize());
  isolate->Dispose();
}
#endif

TEST_F(TestWithPlatform, HeapLimit) {
  uint64_t kMemoryGB = 16;
  FLAG_VALUE_SCOPE(high_end_android_physical_memory_threshold,
                   static_cast<unsigned int>(kMemoryGB));
  v8::Isolate::CreateParams create_params;
  std::unique_ptr<v8::ArrayBuffer::Allocator> allocator(
      v8::ArrayBuffer::Allocator::NewDefaultAllocator());
  create_params.array_buffer_allocator = allocator.get();
  create_params.constraints.ConfigureDefaults(kMemoryGB * GB, kMemoryGB * GB);
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  Isolate* i_isolate = reinterpret_cast<Isolate*>(isolate);
#if defined(V8_TARGET_ARCH_64_BIT)
  // Because we explicitly set --high_end_android_physical_memory_threshold,
  // Android has the same expected heap limit.
  size_t kExpectedHeapLimit = size_t{4} * GB;
#else
  size_t kExpectedHeapLimit = size_t{1} * GB;
#endif
  EXPECT_EQ(kExpectedHeapLimit, i_isolate->heap()->MaxOldGenerationSize());
  isolate->Dispose();
}

#ifdef V8_COMPRESS_POINTERS
TEST_F(TestWithPlatformAndHeapInternals,
       NearHeapLimitCallbackClampedAtAllocatorLimit) {
  FLAG_VALUE_SCOPE(max_old_space_size, 0);
  FLAG_VALUE_SCOPE(max_heap_size, 0);
  v8::Isolate::CreateParams create_params;
  std::unique_ptr<v8::ArrayBuffer::Allocator> allocator(
      v8::ArrayBuffer::Allocator::NewDefaultAllocator());
  create_params.array_buffer_allocator = allocator.get();
  constexpr size_t kInitialLimit =
      Heap::kAllocatorLimitOnMaxOldGenerationSize - 64 * MB;
  create_params.constraints.set_max_old_generation_size_in_bytes(kInitialLimit);
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  Isolate* i_isolate = reinterpret_cast<Isolate*>(isolate);
  Heap* heap = i_isolate->heap();

  int callback_invocations = 0;
  auto callback = [](void* data, size_t, size_t) -> size_t {
    ++(*static_cast<int*>(data));
    return Heap::kAllocatorLimitOnMaxOldGenerationSize + 64 * MB;
  };

  {
    v8::Isolate::Scope isolate_scope(isolate);
    isolate->AddNearHeapLimitCallback(callback, &callback_invocations);
    EXPECT_LT(heap->MaxOldGenerationSize(),
              Heap::kAllocatorLimitOnMaxOldGenerationSize);

    EXPECT_TRUE(InvokeNearHeapLimitCallback(heap));
    EXPECT_EQ(1, callback_invocations);
    EXPECT_EQ(Heap::kAllocatorLimitOnMaxOldGenerationSize,
              heap->MaxOldGenerationSize());

    EXPECT_FALSE(InvokeNearHeapLimitCallback(heap));
    EXPECT_EQ(2, callback_invocations);
    EXPECT_EQ(Heap::kAllocatorLimitOnMaxOldGenerationSize,
              heap->MaxOldGenerationSize());

    isolate->RemoveNearHeapLimitCallback(callback, 0);
  }
  isolate->Dispose();
}
#endif  // V8_COMPRESS_POINTERS

TEST_F(HeapTest, NoCodeRangeInJitlessMode) {
  if (!v8_flags.jitless) return;
  EXPECT_TRUE(i_isolate()->heap()->code_region().is_empty());
}

TEST_F(TestWithHeapInternals, GarbageCollectionWithLocalHeap) {
  ManualGCScope manual_gc_scope(i_isolate());

  LocalHeap* local_heap = i_isolate()->main_thread_local_heap();

  InvokeMajorGC();
  local_heap->ExecuteWhileParked([]() { /* nothing */ });
  InvokeMajorGC();
}

TEST_F(HeapTest, Regress10698) {
  if (!v8_flags.incremental_marking) return;
  Isolate* isolate = i_isolate();
  Factory* factory = isolate->factory();
  HandleScope handle_scope(isolate);
  // This is modeled after the manual allocation folding of heap numbers in
  // JSON parser (See commit ba7b25e).
  // Step 1. Allocate a byte array in the old space.
  DirectHandle<ByteArray> array =
      factory->NewByteArray(kTaggedSize, AllocationType::kOld);
  // Step 2. Start incremental marking.
  SimulateIncrementalMarking(false);
  // Step 3. Allocate another byte array. It will be black.
  factory->NewByteArray(kTaggedSize, AllocationType::kOld);
  Address address = reinterpret_cast<Address>(array->begin());
  Tagged<HeapObject> filler = HeapObject::FromAddress(address);
  // Step 4. Set the filler at the end of the first array.
  // It will have an impossible markbit pattern because the second markbit
  // will be taken from the second array.
  filler->set_map_after_allocation(isolate, *factory->one_pointer_filler_map());
}

namespace {
class TestAllocationTracker : public HeapObjectAllocationTracker {
 public:
  explicit TestAllocationTracker(int expected_size)
      : expected_size_(expected_size) {}
  void AllocationEvent(Address addr, int size) override {
    EXPECT_EQ(size, expected_size_);
    address_ = addr;
  }
  Address address() const { return address_; }

 private:
  int expected_size_;
  Address address_ = kNullAddress;
};
}  // namespace

TEST_F(HeapTest, CodeLargeObjectSpace) {
  Heap* heap = this->heap();
  int size_in_bytes =
      heap->MaxRegularHeapObjectSize(AllocationType::kCode) + kTaggedSize;
  TestAllocationTracker allocation_tracker{size_in_bytes};
  heap->AddHeapObjectAllocationTracker(&allocation_tracker);

  Tagged<HeapObject> obj;
  {
    AllocationResult allocation = heap->allocator()->AllocateRaw(
        size_in_bytes, AllocationType::kCode, AllocationOrigin::kRuntime);
    EXPECT_TRUE(allocation.To(&obj));
    EXPECT_EQ(allocation.ToAddress(), allocation_tracker.address());
    ThreadIsolation::RegisterInstructionStreamAllocation(obj.address(),
                                                         size_in_bytes);

    heap->CreateFillerObjectAt(obj.address(), size_in_bytes);
  }

  EXPECT_TRUE(TrustedHeapLayout::InAnyLargeSpace(obj));
  heap->RemoveHeapObjectAllocationTracker(&allocation_tracker);
}

TEST_F(TestWithPlatform, CodeLargeObjectSpace64k) {
  // Simulate having a system with 64k OS pages.
  FLAG_VALUE_SCOPE(v8_os_page_size, 64);

  // Initialize the isolate manually to make sure --v8-os-page-size is taken
  // into account.
  v8::Isolate::CreateParams create_params;
  std::unique_ptr<v8::ArrayBuffer::Allocator> allocator(
      v8::ArrayBuffer::Allocator::NewDefaultAllocator());
  create_params.array_buffer_allocator = allocator.get();
  v8::Isolate* isolate = v8::Isolate::New(create_params);
  Isolate* i_isolate = reinterpret_cast<Isolate*>(isolate);
  Heap* heap = i_isolate->heap();

  // Allocate a regular code object.
  {
    v8::Isolate::Scope isolate_scope(isolate);
    int size_in_bytes =
        heap->MaxRegularHeapObjectSize(AllocationType::kCode) - kTaggedSize;
    TestAllocationTracker allocation_tracker{size_in_bytes};
    heap->AddHeapObjectAllocationTracker(&allocation_tracker);

    Tagged<HeapObject> obj;
    {
      AllocationResult allocation = heap->allocator()->AllocateRaw(
          size_in_bytes, AllocationType::kCode, AllocationOrigin::kRuntime);
      EXPECT_TRUE(allocation.To(&obj));
      EXPECT_EQ(allocation.ToAddress(), allocation_tracker.address());
      ThreadIsolation::RegisterInstructionStreamAllocation(obj.address(),
                                                           size_in_bytes);

      heap->CreateFillerObjectAt(obj.address(), size_in_bytes);
    }

    EXPECT_FALSE(TrustedHeapLayout::InAnyLargeSpace(obj));
    heap->RemoveHeapObjectAllocationTracker(&allocation_tracker);
  }

  // Allocate a large code object.
  {
    v8::Isolate::Scope isolate_scope(isolate);
    int size_in_bytes =
        heap->MaxRegularHeapObjectSize(AllocationType::kCode) + kTaggedSize;
    TestAllocationTracker allocation_tracker{size_in_bytes};
    heap->AddHeapObjectAllocationTracker(&allocation_tracker);

    Tagged<HeapObject> obj;
    {
      AllocationResult allocation = heap->allocator()->AllocateRaw(
          size_in_bytes, AllocationType::kCode, AllocationOrigin::kRuntime);
      EXPECT_TRUE(allocation.To(&obj));
      EXPECT_EQ(allocation.ToAddress(), allocation_tracker.address());
      ThreadIsolation::RegisterInstructionStreamAllocation(obj.address(),
                                                           size_in_bytes);

      heap->CreateFillerObjectAt(obj.address(), size_in_bytes);
    }

    EXPECT_TRUE(TrustedHeapLayout::InAnyLargeSpace(obj));
    heap->RemoveHeapObjectAllocationTracker(&allocation_tracker);
  }

  isolate->Dispose();
}

TEST_F(HeapTest, IsPendingAllocationNewSpace) {
  Isolate* isolate = i_isolate();
  Heap* heap = isolate->heap();
  Factory* factory = isolate->factory();
  HandleScope handle_scope(isolate);
  DirectHandle<FixedArray> object =
      factory->NewFixedArray(5, AllocationType::kYoung);
  EXPECT_TRUE(heap->IsPendingAllocation(*object));
  heap->PublishMainThreadPendingAllocations();
  EXPECT_FALSE(heap->IsPendingAllocation(*object));
}

TEST_F(HeapTest, IsPendingAllocationNewLOSpace) {
  Isolate* isolate = i_isolate();
  Heap* heap = isolate->heap();
  Factory* factory = isolate->factory();
  HandleScope handle_scope(isolate);
  DirectHandle<FixedArray> object = factory->NewFixedArray(
      FixedArray::kMaxRegularLength + 1, AllocationType::kYoung);
  EXPECT_TRUE(heap->IsPendingAllocation(*object));
  heap->PublishMainThreadPendingAllocations();
  EXPECT_FALSE(heap->IsPendingAllocation(*object));
}

TEST_F(HeapTest, IsPendingAllocationOldSpace) {
  Isolate* isolate = i_isolate();
  Heap* heap = isolate->heap();
  Factory* factory = isolate->factory();
  HandleScope handle_scope(isolate);
  DirectHandle<FixedArray> object =
      factory->NewFixedArray(5, AllocationType::kOld);
  EXPECT_TRUE(heap->IsPendingAllocation(*object));
  heap->PublishMainThreadPendingAllocations();
  EXPECT_FALSE(heap->IsPendingAllocation(*object));
}

TEST_F(HeapTest, IsPendingAllocationLOSpace) {
  Isolate* isolate = i_isolate();
  Heap* heap = isolate->heap();
  Factory* factory = isolate->factory();
  HandleScope handle_scope(isolate);
  DirectHandle<FixedArray> object = factory->NewFixedArray(
      FixedArray::kMaxRegularLength + 1, AllocationType::kOld);
  EXPECT_TRUE(heap->IsPendingAllocation(*object));
  heap->PublishMainThreadPendingAllocations();
  EXPECT_FALSE(heap->IsPendingAllocation(*object));
}

TEST_F(HeapTest, Regress10900) {
  v8_flags.compact_on_every_full_gc.Set(true);
  Isolate* isolate = i_isolate();
  HandleScope handle_scope(isolate);
  for (int i = 0; i < 100; i++) {
    // Generate multiple code pages.
    DummyOptimizedCode(isolate, CodeKind::FOR_TESTING);
  }
  // Force garbage collection that compacts code pages and triggers
  // an assertion in Isolate::AddCodeMemoryRange before the bug fix.
  InvokeMemoryReducingMajorGCs();
}

namespace {
v8::Local<v8::Value> GenerateGarbage(HeapTest* test) {
  return Utils::ToLocal(test->RunJS(
      "let roots = []; for (let i = 0; i < 100; i++) roots.push(new "
      "Array(1000).fill(0)); roots.push(new Array(1000000).fill(0)); "
      "roots;"));
}
}  // namespace

TEST_F(HeapTest, Regress11181) {
  v8_flags.compact_on_every_full_gc.Set(true);
  unsigned int prev_runtime_stats = TracingFlags::runtime_stats.exchange(
      v8::tracing::TracingCategoryObserver::ENABLED_BY_NATIVE,
      std::memory_order_relaxed);
  v8::HandleScope scope(v8_isolate());
  GenerateGarbage(this);
  InvokeMemoryReducingMajorGCs();
  TracingFlags::runtime_stats.store(prev_runtime_stats,
                                    std::memory_order_relaxed);
}

TEST_F(HeapTest, LongTaskStatsFullAtomic) {
  ManualGCScope manual_gc_scope(i_isolate());
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope scope(v8_isolate());
  GenerateGarbage(this);
  v8::metrics::LongTaskStats::Reset(isolate);
  EXPECT_EQ(0u, v8::metrics::LongTaskStats::Get(isolate)
                    .gc_full_atomic_wall_clock_duration_us);
  for (int i = 0; i < 10; ++i) {
    InvokeMemoryReducingMajorGCs();
  }
  EXPECT_LT(0u, v8::metrics::LongTaskStats::Get(isolate)
                    .gc_full_atomic_wall_clock_duration_us);
  v8::metrics::LongTaskStats::Reset(isolate);
  EXPECT_EQ(0u, v8::metrics::LongTaskStats::Get(isolate)
                    .gc_full_atomic_wall_clock_duration_us);
}

TEST_F(HeapTest, LongTaskStatsFullIncremental) {
  if (!v8_flags.incremental_marking) return;
  ManualGCScope manual_gc_scope(i_isolate());
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope scope(v8_isolate());
  v8::Global<v8::Value> objects(isolate, GenerateGarbage(this));
  v8::metrics::LongTaskStats::Reset(isolate);
  EXPECT_EQ(0u, v8::metrics::LongTaskStats::Get(isolate)
                    .gc_full_incremental_wall_clock_duration_us);
  for (int i = 0; i < 10; ++i) {
    SimulateIncrementalMarking();
    InvokeMemoryReducingMajorGCs();
  }
  EXPECT_LT(0u, v8::metrics::LongTaskStats::Get(isolate)
                    .gc_full_incremental_wall_clock_duration_us);
  v8::metrics::LongTaskStats::Reset(isolate);
  EXPECT_EQ(0u, v8::metrics::LongTaskStats::Get(isolate)
                    .gc_full_incremental_wall_clock_duration_us);
}

TEST_F(HeapTest, LongTaskStatsYoung) {
  if (v8_flags.single_generation) return;
  ManualGCScope manual_gc_scope(i_isolate());
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope scope(v8_isolate());
  GenerateGarbage(this);
  v8::metrics::LongTaskStats::Reset(isolate);
  EXPECT_EQ(
      0u,
      v8::metrics::LongTaskStats::Get(isolate).gc_young_wall_clock_duration_us);
  for (int i = 0; i < 10; ++i) {
    InvokeMinorGC();
  }
  EXPECT_LT(
      0u,
      v8::metrics::LongTaskStats::Get(isolate).gc_young_wall_clock_duration_us);
  v8::metrics::LongTaskStats::Reset(isolate);
  EXPECT_EQ(
      0u,
      v8::metrics::LongTaskStats::Get(isolate).gc_young_wall_clock_duration_us);
}

namespace {

DirectHandle<Object> TestAllocateAfterFailures(Isolate* isolate) {
  // Similar to what the factory's retrying logic does in the last-resort case,
  // we wrap the allocator function in an AlwaysAllocateScope.  Test that
  // all allocations succeed immediately without any retry.
  Heap* heap = isolate->heap();
  InvokeMemoryReducingMajorGCs(isolate);
  AlwaysAllocateScopeForTesting scope(heap);
  int size = FixedArray::SizeFor(100);
  // Young generation.
  Tagged<HeapObject> obj =
      HeapTest::AllocateRawForTest(heap, size, AllocationType::kYoung)
          .ToObjectChecked();
  // In order to pass heap verification on Isolate teardown, mark the
  // allocated area as a filler.
  heap->CreateFillerObjectAt(obj.address(), size);

  // Old generation.
  HeapTest::SimulateFullSpace(heap->old_space());
  obj = HeapTest::AllocateRawForTest(heap, size, AllocationType::kOld)
            .ToObjectChecked();
  heap->CreateFillerObjectAt(obj.address(), size);

  // Large object space.
  static const size_t kLargeObjectSpaceFillerLength =
      3 * (NormalPage::kPageSize / 10);
  static const size_t kLargeObjectSpaceFillerSize =
      FixedArray::SizeFor(kLargeObjectSpaceFillerLength);
  CHECK_GT(kLargeObjectSpaceFillerSize,
           static_cast<size_t>(heap->old_space()->AreaSize()));
  while (HeapTest::OldGenerationSpaceAvailable(heap) >
         kLargeObjectSpaceFillerSize) {
    obj = HeapTest::AllocateRawForTest(
              heap, static_cast<int>(kLargeObjectSpaceFillerSize),
              AllocationType::kOld)
              .ToObjectChecked();
    heap->CreateFillerObjectAt(obj.address(), size);
  }
  obj = HeapTest::AllocateRawForTest(
            heap, static_cast<int>(kLargeObjectSpaceFillerSize),
            AllocationType::kOld)
            .ToObjectChecked();
  heap->CreateFillerObjectAt(obj.address(), size);

  // Map space.
  HeapTest::SimulateFullSpace(heap->old_space());
  obj = HeapTest::AllocateRawForTest(heap, Map::kSize, AllocationType::kMap)
            .ToObjectChecked();
  heap->CreateFillerObjectAt(obj.address(), Map::kSize);

  // Code space.
  HeapTest::SimulateFullSpace(heap->code_space());
  size = isolate->builtins()->code(Builtin::kIllegal)->Size();
  obj = HeapTest::AllocateRawForTest(heap, size, AllocationType::kCode,
                                     AllocationOrigin::kRuntime)
            .ToObjectChecked();
  heap->CreateFillerObjectAt(obj.address(), size);
  return isolate->factory()->true_value();
}

void TestGetter(v8::Local<v8::Name> name,
                const v8::PropertyCallbackInfo<v8::Value>& info) {
  Isolate* isolate = reinterpret_cast<Isolate*>(info.GetIsolate());
  HandleScope scope(isolate);
  info.GetReturnValue().Set(
      v8::Utils::ToLocal(TestAllocateAfterFailures(isolate)));
}

void TestSetter(v8::Local<v8::Name> name, v8::Local<v8::Value> value,
                const v8::PropertyCallbackInfo<v8::Boolean>& info) {
  UNREACHABLE();
}

DirectHandle<AccessorInfo> TestAccessorInfo(Isolate* isolate) {
  DirectHandle<String> name =
      isolate->factory()->NewStringFromStaticChars("get");
  return Accessors::MakeAccessor(isolate, name, &TestGetter, &TestSetter);
}

}  // namespace

TEST_F(HeapTest, StressHandles) {
  // For TestAllocateAfterFailures.
  v8_flags.stress_concurrent_allocation.Set(false);
  v8::HandleScope scope(v8_isolate());
  DirectHandle<Object> o = TestAllocateAfterFailures(i_isolate());
  CHECK(IsTrue(*o));
}

TEST_F(HeapTest, StressJS) {
  // For TestAllocateAfterFailures in TestGetter.
  v8_flags.stress_concurrent_allocation.Set(false);
  Isolate* isolate = i_isolate();
  Factory* factory = isolate->factory();
  v8::HandleScope scope(v8_isolate());

  DirectHandle<NativeContext> context(isolate->native_context());
  DirectHandle<SharedFunctionInfo> info =
      factory->NewSharedFunctionInfoForBuiltin(
          factory->function_string(), Builtin::kEmptyFunction, 0, kDontAdapt);
  info->set_language_mode(LanguageMode::kStrict);
  DirectHandle<JSFunction> function =
      Factory::JSFunctionBuilder{isolate, info, context}.Build();
  CHECK(!function->shared()->construct_as_builtin());

  // Force the creation of an initial map.
  factory->NewJSObject(function);

  // Patch the map to have an accessor for "get".
  DirectHandle<Map> map(function->initial_map(), isolate);
  DirectHandle<DescriptorArray> instance_descriptors(
      map->instance_descriptors(), isolate);
  CHECK_EQ(0, instance_descriptors->number_of_descriptors());

  PropertyAttributes attrs = NONE;
  DirectHandle<AccessorInfo> foreign = TestAccessorInfo(isolate);
  Map::EnsureDescriptorSlack(isolate, map, 1);

  Descriptor d = Descriptor::AccessorConstant(
      DirectHandle<Name>(Cast<Name>(foreign->name()), isolate), foreign, attrs);
  map->AppendDescriptor(isolate, &d);

  // Add the Foo constructor to the global object.
  SetGlobalProperty("Foo", v8::Utils::CallableToLocal(function));
  // Call the accessor through JavaScript.
  v8::Local<v8::Value> result = TryRunJS("(new Foo).get").ToLocalChecked();
  CHECK_EQ(true, result->BooleanValue(v8_isolate()));
}

TEST_F(HeapTest, ClearLeftTrimmedSlotPreservesCageBase) {
  ManualGCScope manual_gc_scope(i_isolate());
  DisableConservativeStackScanningScopeForTesting no_css(heap());
  HandleScope scope(i_isolate());

  IndirectHandle<FixedArray> stale_handle =
      i_isolate()->factory()->NewFixedArray(100);
  IndirectHandle<FixedArrayBase> trimmed_handle(
      heap()->LeftTrimFixedArray(*stale_handle, 10), i_isolate());
  USE(trimmed_handle);

  InvokeMajorGC();

  FullObjectSlot slot(stale_handle.location());
  EXPECT_TRUE(IsSmi(*slot));
#if defined(V8_COMPRESS_POINTERS) || defined(V8_ENABLE_SANDBOX)
  EXPECT_EQ((*slot).ptr(),
            V8HeapCompressionScheme::DecompressTagged(Smi::zero().ptr()));
#else
  EXPECT_EQ(*slot, Smi::zero());
#endif
}

TEST_F(HeapTest, ScavengerShortcutFlatConsToThinString) {
  if (v8_flags.single_generation || v8_flags.gc_global) return;
  FLAG_VALUE_SCOPE(shortcut_strings, true);
  FLAG_VALUE_SCOPE(shortcut_strings_with_stack, true);
  ManualGCScope manual_gc_scope(i_isolate());
  Isolate* isolate = i_isolate();
  Factory* factory = isolate->factory();
  HandleScope outer_scope(isolate);

  IndirectHandle<String> canonical =
      factory->InternalizeUtf8String("sample_prefix_0123456789_sample_suffix");
  ASSERT_TRUE(IsInternalizedString(*canonical));
  ASSERT_FALSE(HeapLayout::InYoungGeneration(*canonical));

  IndirectHandle<FixedArray> slots =
      factory->NewFixedArray(3, AllocationType::kOld);

  {
    HandleScope inner_scope(isolate);

    DirectHandle<String> prefix =
        factory->NewStringFromAsciiChecked("sample_prefix_");
    DirectHandle<String> suffix =
        factory->NewStringFromAsciiChecked("0123456789_sample_suffix");
    DirectHandle<ConsString> parent = Cast<ConsString>(
        factory->NewConsString(prefix, suffix, AllocationType::kYoung)
            .ToHandleChecked());
    // Flatten allocates a young SeqString with the same content as `canonical`
    // and rewrites `parent` into a flat ConsString pointing to it.
    DirectHandle<String> child =
        String::Flatten(isolate, parent, AllocationType::kYoung);
    ASSERT_TRUE(parent->IsFlat());
    ASSERT_EQ(parent->first(), *child);
    ASSERT_TRUE(HeapLayout::InYoungGeneration(*parent));
    ASSERT_TRUE(HeapLayout::InYoungGeneration(*child));

    // Internalizing `child` hits `canonical` in the StringTable and converts
    // `child` in-place into a young ThinString while `parent->first()` still
    // points to it.
    ASSERT_EQ(*factory->InternalizeString(child), *canonical);
    ASSERT_TRUE(IsThinString(*child));
    ASSERT_EQ(parent->first(), *child);

    // Visit [child, parent, child] in order during minor GC.
    slots->set(0, *child);
    slots->set(1, *parent);
    slots->set(2, *child);
  }

  {
    DisableConservativeStackScanningScopeForTesting no_css(heap());
    InvokeAtomicMinorGC();
  }

  // Identical pre-GC references must always relocate to the same HeapObject.
  EXPECT_EQ(slots->get(0), slots->get(2));

  if (!v8_flags.stress_scavenger_conservative_object_pinning) {
    for (int i = 0; i < 3; ++i) {
      EXPECT_EQ(slots->get(i), *canonical);
      EXPECT_FALSE(IsThinString(slots->get(i)));
    }
  }
}

TEST_F(HeapTest, NoShortcutStringsDisablesShortcutting) {
  if (v8_flags.single_generation) return;
  FLAG_VALUE_SCOPE(shortcut_strings, false);
  FLAG_VALUE_SCOPE(shortcut_strings_with_stack, true);
  ManualGCScope manual_gc_scope(i_isolate());
  Isolate* isolate = i_isolate();
  Factory* factory = isolate->factory();
  HandleScope outer_scope(isolate);

  IndirectHandle<String> canonical =
      factory->InternalizeUtf8String("no_shortcut_prefix_0123456789_suffix");
  ASSERT_TRUE(IsInternalizedString(*canonical));
  ASSERT_FALSE(HeapLayout::InYoungGeneration(*canonical));

  IndirectHandle<FixedArray> slots =
      factory->NewFixedArray(3, AllocationType::kOld);

  if (!v8_flags.gc_global) {
    {
      HandleScope inner_scope(isolate);
      DirectHandle<String> prefix =
          factory->NewStringFromAsciiChecked("no_shortcut_prefix_");
      DirectHandle<String> suffix =
          factory->NewStringFromAsciiChecked("0123456789_suffix");
      DirectHandle<ConsString> flat_cons = Cast<ConsString>(
          factory->NewConsString(prefix, suffix, AllocationType::kYoung)
              .ToHandleChecked());
      DirectHandle<String> thin =
          String::Flatten(isolate, flat_cons, AllocationType::kYoung);
      ASSERT_TRUE(flat_cons->IsFlat());
      ASSERT_EQ(*factory->InternalizeString(thin), *canonical);
      ASSERT_TRUE(IsThinString(*thin));
      ASSERT_TRUE(HeapLayout::InYoungGeneration(*thin));
      ASSERT_TRUE(HeapLayout::InYoungGeneration(*flat_cons));

      slots->set(0, *thin);
      slots->set(1, *flat_cons);
    }

    {
      DisableConservativeStackScanningScopeForTesting no_css(heap());
      InvokeAtomicMinorGC();
    }

    EXPECT_TRUE(IsThinString(slots->get(0)));
    EXPECT_NE(slots->get(0), *canonical);
    EXPECT_TRUE(IsConsString(slots->get(1)));
    EXPECT_NE(slots->get(1), *canonical);
  }

  // Also verify Mark-Compact does not shortcut young ThinStrings.
  {
    HandleScope inner_scope(isolate);
    DirectHandle<String> mc_thin = factory->NewStringFromAsciiChecked(
        "no_shortcut_prefix_0123456789_suffix", AllocationType::kYoung);
    ASSERT_EQ(*factory->InternalizeString(mc_thin), *canonical);
    ASSERT_TRUE(IsThinString(*mc_thin));
    ASSERT_TRUE(HeapLayout::InYoungGeneration(*mc_thin));
    slots->set(2, *mc_thin);
  }

  {
    DisableConservativeStackScanningScopeForTesting no_css(heap());
    InvokeMajorGC();
  }

  EXPECT_TRUE(IsThinString(slots->get(2)));
  EXPECT_NE(slots->get(2), *canonical);
}

}  // namespace internal
}  // namespace v8
