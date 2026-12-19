// Copyright 2017 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/zone/zone.h"

#include "src/zone/accounting-allocator.h"
#include "test/unittests/test-utils.h"
#include "testing/gtest/include/gtest/gtest.h"

#if defined(V8_ENABLE_PRECISE_ZONE_STATS) && !defined(V8_USE_ADDRESS_SANITIZER)
#include <optional>
#include <string>

#include "src/logging/tracing-flags.h"
#include "src/tracing/tracing-category-observer.h"
#include "test/common/flag-utils.h"
#endif

namespace v8 {
namespace internal {

class ZoneTest : public TestWithPlatform {};

// This struct is just a type tag for Zone::Allocate<T>(size_t) call.
struct ZoneTestTag {};

TEST_F(ZoneTest, 8ByteAlignment) {
  AccountingAllocator allocator;
  Zone zone(&allocator, ZONE_NAME);

  for (size_t i = 0; i < 16; ++i) {
    ASSERT_EQ(reinterpret_cast<intptr_t>(zone.Allocate<ZoneTestTag>(i)) % 8, 0);
  }
}

// Under ASan, Zone::Allocate() bypasses precise stats (see Zone::AsanNew).
#if defined(V8_ENABLE_PRECISE_ZONE_STATS) && !defined(V8_USE_ADDRESS_SANITIZER)
namespace {

class ZoneTypeStatsScope {
 public:
  ZoneTypeStatsScope()
      : flag_scope_(&v8_flags.trace_zone_type_stats, true),
        previous_zone_stats_(TracingFlags::zone_stats.exchange(
            v8::tracing::TracingCategoryObserver::ENABLED_BY_NATIVE)) {}

  ~ZoneTypeStatsScope() {
    TracingFlags::zone_stats.store(previous_zone_stats_);
  }

 private:
  FlagScope<bool> flag_scope_;
  unsigned int previous_zone_stats_;
};

}  // namespace

TEST_F(ZoneTest, PreciseZoneStatsClearedOnReset) {
  ZoneTypeStatsScope scope;
  AccountingAllocator allocator;
  Zone zone(&allocator, ZONE_NAME);

  void* p = zone.Allocate<ZoneTestTag>(16);
  zone.Delete<ZoneTestTag>(p, 16);
  EXPECT_FALSE(zone.type_stats().empty());
  EXPECT_EQ(zone.freed_size_for_tracing(), 16u);

  zone.Reset();
  EXPECT_TRUE(zone.type_stats().empty());
  EXPECT_EQ(zone.freed_size_for_tracing(), 0u);
}

// On Android without V8_ANDROID_LOG_STDOUT, PrintF writes to logcat.
#if !(defined(ANDROID) && !defined(V8_ANDROID_LOG_STDOUT))
TEST_F(ZoneTest, PreciseZoneStatsDumpedOnceOnAllocatorDestruction) {
  ZoneTypeStatsScope scope;

  std::optional<TracingAccountingAllocator> allocator(std::in_place, nullptr);
  testing::internal::CaptureStdout();
  {
    Zone zone(&allocator.value(), ZONE_NAME);
    zone.Allocate<ZoneTestTag>(16);
    zone.Reset();
    zone.Allocate<ZoneTestTag>(16);
  }
  // Neither Zone::Reset() nor ~Zone() should dump while allocator is alive.
  EXPECT_EQ(testing::internal::GetCapturedStdout(), "");

  testing::internal::CaptureStdout();
  allocator.reset();
  std::string output = testing::internal::GetCapturedStdout();
  size_t first = output.find("===== TypeStats (isolate-independent) =====");
  ASSERT_NE(first, std::string::npos);
  EXPECT_EQ(output.find("===== TypeStats", first + 1), std::string::npos);

  // An allocator with no recorded TypeStats should not dump on destruction.
  testing::internal::CaptureStdout();
  {
    TracingAccountingAllocator empty_allocator(nullptr);
    Zone empty_zone(&empty_allocator, ZONE_NAME);
  }
  EXPECT_EQ(testing::internal::GetCapturedStdout(), "");
}
#endif  // !(defined(ANDROID) && !defined(V8_ANDROID_LOG_STDOUT))
#endif  // defined(V8_ENABLE_PRECISE_ZONE_STATS) &&
        // !defined(V8_USE_ADDRESS_SANITIZER)

}  // namespace internal
}  // namespace v8
