// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Shared WebAssembly numeric encoding and interesting-value helpers.
// This header uses only standard and Redline types.

#ifndef V8_EXPERIMENTAL_REDLINE_WASM_VALUES_H_
#define V8_EXPERIMENTAL_REDLINE_WASM_VALUES_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

#include "experimental/redline/core/environment.h"
#include "experimental/redline/core/random.h"

namespace redline {
namespace wasm {

constexpr size_t kV128Bytes = 16;

inline uint32_t ReadU32Le(std::span<const uint8_t, 4> bytes) {
  uint32_t bits = 0;
  for (size_t i = 0; i < 4; ++i) {
    bits |= static_cast<uint32_t>(bytes[i]) << (8 * i);
  }
  return bits;
}

inline uint64_t ReadU64Le(std::span<const uint8_t, 8> bytes) {
  uint64_t bits = 0;
  for (size_t i = 0; i < 8; ++i) {
    bits |= static_cast<uint64_t>(bytes[i]) << (8 * i);
  }
  return bits;
}

inline void AppendU32Le(uint32_t bits, std::vector<uint8_t>* out) {
  for (size_t i = 0; i < 4; ++i) {
    out->push_back(static_cast<uint8_t>((bits >> (8 * i)) & 0xffu));
  }
}

inline void AppendU64Le(uint64_t bits, std::vector<uint8_t>* out) {
  for (size_t i = 0; i < 8; ++i) {
    out->push_back(static_cast<uint8_t>((bits >> (8 * i)) & 0xffu));
  }
}

inline float BitsToF32(uint32_t bits) {
  float value = 0.0f;
  std::memcpy(&value, &bits, sizeof(value));
  return value;
}

inline uint32_t F32ToBits(float value) {
  uint32_t bits = 0;
  std::memcpy(&bits, &value, sizeof(bits));
  return bits;
}

inline double BitsToF64(uint64_t bits) {
  double value = 0.0;
  std::memcpy(&value, &bits, sizeof(value));
  return value;
}

inline uint64_t F64ToBits(double value) {
  uint64_t bits = 0;
  std::memcpy(&bits, &value, sizeof(bits));
  return bits;
}

// Returns `env->numbers()` when available, or the default environment numbers.
const std::vector<double>& InterestingNumbers(const Environment* env);

int32_t PickInterestingI32(Random& r, std::span<const double> numbers);
int64_t PickInterestingI64(Random& r, std::span<const double> numbers);
float SafeDoubleToF32(double d);
float PickInterestingF32(Random& r, std::span<const double> numbers);
double PickInterestingF64(Random& r, std::span<const double> numbers);

// Fills `*out` with an interesting 128-bit vector pattern.
void FillInterestingV128(Random& r, std::span<const double> numbers,
                         std::array<uint8_t, kV128Bytes>* out);

}  // namespace wasm
}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_WASM_VALUES_H_
