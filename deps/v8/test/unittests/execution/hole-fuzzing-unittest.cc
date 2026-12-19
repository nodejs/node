// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/execution/hole-fuzzing.h"

#include "include/v8config.h"  // For V8_OS_LINUX.

#ifdef V8_OS_LINUX

#include <signal.h>
#include <sys/prctl.h>

#include <cstddef>
#include <functional>
#include <ostream>

#include "include/v8-platform.h"
#include "src/base/macros.h"
#include "src/base/platform/platform.h"
#include "src/base/sanitizer/asan.h"
#include "src/common/globals.h"
#include "src/execution/isolate.h"
#include "src/flags/flags.h"
#include "src/objects/casting.h"
#include "src/objects/heap-object.h"
#include "src/objects/hole.h"
#include "src/objects/object-list-macros.h"
#include "src/objects/objects-inl.h"
#include "src/roots/roots.h"
#include "src/sandbox/sandbox-zero-segment.h"
#include "src/utils/allocation.h"
#include "test/unittests/test-utils.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace v8 {
namespace internal {

namespace hole_fuzzing_unittest {

// Enables hole fuzzing mode before V8 is initialized, as that is when the
// crash filter is installed.
class HoleFuzzingTest : public TestWithIsolate {
 public:
  static void SetUpTestSuite() {
    v8_flags.hole_fuzzing.Set(true);
    TestWithIsolate::SetUpTestSuite();
  }
};

class HoleFuzzingWithoutIsolateTest : public TestWithPlatform {
 public:
  static void SetUpTestSuite() {
    v8_flags.hole_fuzzing.Set(true);
    TestWithPlatform::SetUpTestSuite();
  }
};

struct HoleRoot {
  const char* name;
  RootIndex index;
};

void PrintTo(const HoleRoot& hole, std::ostream* os) { *os << hole.name; }

constexpr HoleRoot kHoleRoots[] = {
#define HOLE_ROOT(CamelName, snake_name, RootName) \
  {#CamelName, RootIndex::k##RootName},
    HOLE_LIST(HOLE_ROOT)
#undef HOLE_ROOT
};

class HolePayloadTest : public HoleFuzzingTest,
                        public ::testing::WithParamInterface<HoleRoot> {};

Address HoleAddress(Isolate* isolate, RootIndex index) {
  return Cast<HeapObject>(isolate->root(index)).address();
}

// The payload of a hole starts immediately after its HeapObject header (map
// word).
static_assert(sizeof(Hole) == sizeof(HeapObject) + Hole::kPayloadSize);

char* FirstPayloadByte(Isolate* isolate, RootIndex index) {
  return reinterpret_cast<char*>(HoleAddress(isolate, index) +
                                 sizeof(HeapObject));
}

char* LastPayloadByte(Isolate* isolate, RootIndex index) {
  return reinterpret_cast<char*>(HoleAddress(isolate, index) + sizeof(Hole) -
                                 1);
}

// Harmless crashes exit with a non-zero status, like CHECK failures in this
// mode.
constexpr int kFilteredExitStatus = 255;
constexpr char kHoleTrapRegex[] =
    "Caught harmless memory access violation \\(Hole trap\\)";
constexpr char kSigtrapRegex[] = "Caught harmless signal \\(SIG(TRAP|ILL)\\)";
#ifdef V8_ENABLE_SANDBOX
constexpr char kZeroSegmentRegex[] =
    "Caught harmless memory access violation \\(first 4GB of virtual address "
    "space\\)";
#endif  // V8_ENABLE_SANDBOX

// Skip core dumps in intentionally-crashing children to avoid slow timeouts
// under systemd-coredump (kept child-only so parent LSan/ptrace still works).
void DisableCoreDumps() { USE(prctl(PR_SET_DUMPABLE, 0)); }

void ReadByte(char* address) {
  volatile char* p = address;
  char c = *p;
  USE(c);
}

void WriteByte(char* address) {
  volatile char* p = address;
  *p = 42;
}

TEST_P(HolePayloadTest, FilterPayloadBeginRead) {
  char* first_byte = FirstPayloadByte(i_isolate(), GetParam().index);
  ASSERT_EXIT(ReadByte(first_byte),
              ::testing::ExitedWithCode(kFilteredExitStatus), kHoleTrapRegex);
}

INSTANTIATE_TEST_SUITE_P(AllHoles, HolePayloadTest,
                         ::testing::ValuesIn(kHoleRoots),
                         ::testing::PrintToStringParamName());

TEST_F(HoleFuzzingTest, FilterPayloadEndRead) {
  char* last_byte = LastPayloadByte(i_isolate(), RootIndex::kTheHoleValue);
  ASSERT_EXIT(ReadByte(last_byte),
              ::testing::ExitedWithCode(kFilteredExitStatus), kHoleTrapRegex);
}

TEST_F(HoleFuzzingTest, FilterPayloadBeginWrite) {
  char* first_byte = FirstPayloadByte(i_isolate(), RootIndex::kTheHoleValue);
  ASSERT_EXIT(WriteByte(first_byte),
              ::testing::ExitedWithCode(kFilteredExitStatus), kHoleTrapRegex);
}

TEST_F(HoleFuzzingTest, FilterPayloadEndWrite) {
  char* last_byte = LastPayloadByte(i_isolate(), RootIndex::kTheHoleValue);
  ASSERT_EXIT(WriteByte(last_byte),
              ::testing::ExitedWithCode(kFilteredExitStatus), kHoleTrapRegex);
}

TEST_F(HoleFuzzingTest, FilterTrap) {
  ASSERT_EXIT(base::OS::DebugBreak(),
              ::testing::ExitedWithCode(kFilteredExitStatus), kSigtrapRegex);
}

#ifdef V8_ENABLE_SANDBOX
TEST_F(HoleFuzzingTest, FilterZeroSegmentNullRead) {
  volatile Address null_addr = kNullAddress;
  ASSERT_EXIT(NoSanitizeProbeMemory(null_addr),
              ::testing::ExitedWithCode(kFilteredExitStatus),
              kZeroSegmentRegex);
}

TEST_F(HoleFuzzingTest, FilterZeroSegmentBaseRead) {
  ASSERT_EXIT(NoSanitizeProbeMemory(0x10000),
              ::testing::ExitedWithCode(kFilteredExitStatus),
              kZeroSegmentRegex);
}

TEST_F(HoleFuzzingTest, FilterZeroSegmentBaseWrite) {
  ASSERT_EXIT(WriteByte(reinterpret_cast<char*>(0x10000)),
              ::testing::ExitedWithCode(kFilteredExitStatus),
              kZeroSegmentRegex);
}

TEST_F(HoleFuzzingTest, FilterZeroSegmentPaddingRead) {
  ASSERT_EXIT(NoSanitizeProbeMemory(kMinZeroSegmentSize - 1),
              ::testing::ExitedWithCode(kFilteredExitStatus),
              kZeroSegmentRegex);
}

TEST_F(HoleFuzzingTest, DontFilterAboveZeroSegment) {
  ASSERT_EXIT(
      {
        DisableCoreDumps();
        // Probe without ASan instrumentation so the fault occurs at
        // kMinZeroSegmentSize rather than on ASan's shadow-gap check (< 4GB).
        NoSanitizeProbeMemory(kMinZeroSegmentSize);
      },
      std::not_fn(::testing::ExitedWithCode(kFilteredExitStatus)), "");
}

#ifdef V8_HOST_ARCH_X64
// Non-canonical 64-bit accesses raise SIGSEGV with SI_KERNEL and si_addr=0;
// verify they are not mistaken for zero-segment accesses.
TEST_F(HoleFuzzingTest, DontFilterNonCanonicalCrash) {
  ASSERT_EXIT(
      {
        DisableCoreDumps();
        NoSanitizeProbeMemory(0x4141414141414141ULL);
      },
      std::not_fn(::testing::ExitedWithCode(kFilteredExitStatus)), "");
}
#endif  // V8_HOST_ARCH_X64
#endif  // V8_ENABLE_SANDBOX

// The byte before the payload is in the hole's read-only map word.
TEST_F(HoleFuzzingTest, DontFilterWriteBeforePayload) {
  char* first_byte = FirstPayloadByte(i_isolate(), RootIndex::kTheHoleValue);
  ASSERT_EXIT(
      {
        DisableCoreDumps();
        WriteByte(first_byte - 1);
      },
      std::not_fn(::testing::ExitedWithCode(kFilteredExitStatus)), "");
}

TEST_F(HoleFuzzingTest, DontFilterOtherCrash) {
  v8::PageAllocator* allocator = GetPlatformPageAllocator();
  size_t size = allocator->AllocatePageSize();
  void* page = allocator->AllocatePages(nullptr, size, size,
                                        v8::PageAllocator::kNoAccess);
  ASSERT_NE(page, nullptr);

  ASSERT_EXIT(
      {
        DisableCoreDumps();
        WriteByte(static_cast<char*>(page));
      },
      std::not_fn(::testing::ExitedWithCode(kFilteredExitStatus)), "");

  allocator->FreePages(page, size);
}

TEST_F(HoleFuzzingTest, DontFilterRaisedSigsegv) {
  ASSERT_EXIT(
      {
        DisableCoreDumps();
        raise(SIGSEGV);
      },
      std::not_fn(::testing::ExitedWithCode(kFilteredExitStatus)), "");
}

TEST_F(HoleFuzzingWithoutIsolateTest, DontFilterAfterTeardown) {
  char* old_hole_payload;
  {
    IsolateWrapper isolate_wrapper(kNoCounters);
    old_hole_payload =
        FirstPayloadByte(isolate_wrapper.i_isolate(), RootIndex::kTheHoleValue);
  }

  ASSERT_EXIT(
      {
        DisableCoreDumps();
        ReadByte(old_hole_payload);
      },
      std::not_fn(::testing::ExitedWithCode(kFilteredExitStatus)), "");
}

#ifdef V8_ENABLE_SANDBOX
class HoleFuzzingWithSandboxTestingTest : public TestWithIsolate {
 public:
  static void SetUpTestSuite() {
    v8_flags.hole_fuzzing.Set(true);
    v8_flags.sandbox_testing.Set(true);
    TestWithIsolate::SetUpTestSuite();
  }
};

TEST_F(HoleFuzzingWithSandboxTestingTest, SandboxTestingTakesPrecedence) {
  char* first_byte = FirstPayloadByte(i_isolate(), RootIndex::kTheHoleValue);
  ASSERT_EXIT(ReadByte(first_byte), ::testing::ExitedWithCode(0),
              "Caught harmless memory access violation \\(inside sandbox\\)");
  ASSERT_EXIT(NoSanitizeProbeMemory(0x10000), ::testing::ExitedWithCode(0),
              kZeroSegmentRegex);
  ASSERT_EXIT(base::OS::DebugBreak(), ::testing::ExitedWithCode(0),
              kSigtrapRegex);
  ASSERT_EXIT(CHECK(false), ::testing::ExitedWithCode(0), "");
}
#endif  // V8_ENABLE_SANDBOX

}  // namespace hole_fuzzing_unittest

}  // namespace internal
}  // namespace v8

#endif  // V8_OS_LINUX
