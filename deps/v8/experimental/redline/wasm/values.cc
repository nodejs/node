// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/wasm/values.h"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <limits>
#include <span>
#include <vector>

namespace redline {
namespace wasm {

const std::vector<double>& InterestingNumbers(const Environment* env) {
  if (env != nullptr && !env->numbers().empty()) {
    return env->numbers();
  }
  return Environment::Default().numbers();
}

int32_t PickInterestingI32(Random& r, std::span<const double> numbers) {
  constexpr double kMin =
      static_cast<double>(std::numeric_limits<int32_t>::min());
  constexpr double kMax =
      static_cast<double>(std::numeric_limits<int32_t>::max());
  auto is_valid = [&](double d) {
    return std::isfinite(d) && d >= kMin && d <= kMax && std::trunc(d) == d;
  };
  size_t count = 0;
  for (double d : numbers) {
    if (is_valid(d)) {
      ++count;
    }
  }
  if (count == 0) {
    return 0;
  }
  size_t pick = r.Index(count);
  for (double d : numbers) {
    if (is_valid(d)) {
      if (pick == 0) {
        return static_cast<int32_t>(d);
      }
      --pick;
    }
  }
  return 0;
}

int64_t PickInterestingI64(Random& r, std::span<const double> numbers) {
  static constexpr int64_t kExtraI64[] = {
      std::numeric_limits<int64_t>::min(),
      std::numeric_limits<int64_t>::min() + 1,
      std::numeric_limits<int64_t>::max() - 1,
      std::numeric_limits<int64_t>::max(),
      -0x100000000LL,
      0xFFFFFFFFLL,
      0x100000000LL,
  };
  constexpr double kExactMin = -9007199254740992.0;
  constexpr double kExactMax = 9007199254740992.0;
  auto is_valid = [&](double d) {
    return std::isfinite(d) && d >= kExactMin && d <= kExactMax &&
           std::trunc(d) == d;
  };
  size_t count = std::size(kExtraI64);
  for (double d : numbers) {
    if (is_valid(d)) {
      ++count;
    }
  }
  size_t pick = r.Index(count);
  if (pick < std::size(kExtraI64)) {
    return kExtraI64[pick];
  }
  pick -= std::size(kExtraI64);
  for (double d : numbers) {
    if (is_valid(d)) {
      if (pick == 0) {
        return static_cast<int64_t>(d);
      }
      --pick;
    }
  }
  return 0;
}

float SafeDoubleToF32(double d) {
  if (std::isnan(d)) {
    return std::numeric_limits<float>::quiet_NaN();
  }
  if (std::isinf(d)) {
    return std::signbit(d) ? -std::numeric_limits<float>::infinity()
                           : std::numeric_limits<float>::infinity();
  }
  constexpr double kMax =
      static_cast<double>(std::numeric_limits<float>::max());
  if (d > kMax) {
    return std::numeric_limits<float>::max();
  }
  if (d < -kMax) {
    return -std::numeric_limits<float>::max();
  }
  return static_cast<float>(d);
}

float PickInterestingF32(Random& r, std::span<const double> numbers) {
  static constexpr float kExtraF32[] = {
      std::numeric_limits<float>::denorm_min(),
      -std::numeric_limits<float>::denorm_min(),
      std::numeric_limits<float>::min(),
      -std::numeric_limits<float>::min(),
      std::numeric_limits<float>::max(),
      -std::numeric_limits<float>::max(),
  };
  const size_t extra_count = std::size(kExtraF32);
  const size_t pick = r.Index(numbers.size() + extra_count);
  if (pick < extra_count) {
    return kExtraF32[pick];
  }
  return SafeDoubleToF32(numbers[pick - extra_count]);
}

double PickInterestingF64(Random& r, std::span<const double> numbers) {
  if (!numbers.empty()) {
    return numbers[r.Index(numbers.size())];
  }
  return 0.0;
}

namespace {

void WriteU32Le(uint32_t bits, uint8_t* dst) {
  for (size_t i = 0; i < 4; ++i) {
    dst[i] = static_cast<uint8_t>((bits >> (8 * i)) & 0xffu);
  }
}

void WriteU64Le(uint64_t bits, uint8_t* dst) {
  for (size_t i = 0; i < 8; ++i) {
    dst[i] = static_cast<uint8_t>((bits >> (8 * i)) & 0xffu);
  }
}

}  // namespace

void FillInterestingV128(Random& r, std::span<const double> numbers,
                         std::array<uint8_t, kV128Bytes>* out) {
  switch (r.Index(5)) {
    case 0:
      out->fill(0x00);
      return;
    case 1:
      out->fill(0xff);
      return;
    case 2: {
      for (size_t lane = 0; lane < 4; ++lane) {
        WriteU32Le(F32ToBits(PickInterestingF32(r, numbers)),
                   out->data() + lane * 4);
      }
      return;
    }
    case 3: {
      for (size_t lane = 0; lane < 2; ++lane) {
        WriteU64Le(F64ToBits(PickInterestingF64(r, numbers)),
                   out->data() + lane * 8);
      }
      return;
    }
    default: {
      for (size_t lane = 0; lane < 4; ++lane) {
        WriteU32Le(static_cast<uint32_t>(PickInterestingI32(r, numbers)),
                   out->data() + lane * 4);
      }
      return;
    }
  }
}

}  // namespace wasm
}  // namespace redline
