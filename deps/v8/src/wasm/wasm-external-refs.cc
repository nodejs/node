// Copyright 2016 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/wasm/wasm-external-refs.h"

#include <math.h>
#include <stdint.h>
#include <stdlib.h>

#include <limits>
#include <optional>

#if !V8_TARGET_ARCH_64_BIT
#include "absl/numeric/int128.h"
#endif
#include "src/base/bits.h"
#include "src/base/float16.h"
#include "src/base/memory.h"
#include "src/base/numerics/safe_conversions.h"
#include "src/base/overflowing-math.h"
#include "src/base/sanitizer/tsan.h"
#include "src/builtins/builtins-inl.h"
#include "src/common/assert-scope.h"
#include "src/execution/frames-inl.h"
#include "src/execution/pointer-authentication.h"
#include "src/numbers/conversions.h"
#include "src/sandbox/check.h"
#include "src/utils/memcopy.h"
#include "src/utils/utils.h"
#include "src/wasm/canonical-types.h"
#include "src/wasm/effect-handler.h"
#include "src/wasm/stacks-inl.h"
#include "src/wasm/wasm-code-manager.h"
#include "src/wasm/wasm-engine-globals.h"
#include "src/wasm/wasm-objects-inl.h"

namespace v8::internal::wasm {

using base::ReadUnalignedValue;
using base::WriteUnalignedValue;

void f32_trunc_wrapper(Address data) {
  WriteUnalignedValue<float>(data, truncf(ReadUnalignedValue<float>(data)));
}

void f32_floor_wrapper(Address data) {
  WriteUnalignedValue<float>(data, floorf(ReadUnalignedValue<float>(data)));
}

void f32_ceil_wrapper(Address data) {
  WriteUnalignedValue<float>(data, ceilf(ReadUnalignedValue<float>(data)));
}

void f32_nearest_int_wrapper(Address data) {
  float input = ReadUnalignedValue<float>(data);
  float value = nearbyintf(input);
#if V8_OS_AIX
  value = FpOpWorkaround<float>(input, value);
#endif
  WriteUnalignedValue<float>(data, value);
}

void f64_trunc_wrapper(Address data) {
  WriteUnalignedValue<double>(data, trunc(ReadUnalignedValue<double>(data)));
}

void f64_floor_wrapper(Address data) {
  WriteUnalignedValue<double>(data, floor(ReadUnalignedValue<double>(data)));
}

void f64_ceil_wrapper(Address data) {
  WriteUnalignedValue<double>(data, ceil(ReadUnalignedValue<double>(data)));
}

void f64_nearest_int_wrapper(Address data) {
  double input = ReadUnalignedValue<double>(data);
  double value = nearbyint(input);
#if V8_OS_AIX
  value = FpOpWorkaround<double>(input, value);
#endif
  WriteUnalignedValue<double>(data, value);
}

void int64_to_float32_wrapper(Address data) {
  int64_t input = ReadUnalignedValue<int64_t>(data);
  WriteUnalignedValue<float>(data, static_cast<float>(input));
}

void uint64_to_float32_wrapper(Address data) {
  uint64_t input = ReadUnalignedValue<uint64_t>(data);
#if defined(V8_OS_WIN)
  // On Windows, the FP stack registers calculate with less precision, which
  // leads to a uint64_t to float32 conversion which does not satisfy the
  // WebAssembly specification. Therefore we do a different approach here:
  //
  // / leading 0 \/  24 float data bits  \/  for rounding \/ trailing 0 \
  // 00000000000001XXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXXX100000000000000
  //
  // Float32 can only represent 24 data bit (1 implicit 1 bit + 23 mantissa
  // bits). Starting from the most significant 1 bit, we can therefore extract
  // 24 bits and do the conversion only on them. The other bits can affect the
  // result only through rounding. Rounding works as follows:
  // * If the most significant rounding bit is not set, then round down.
  // * If the most significant rounding bit is set, and at least one of the
  //   other rounding bits is set, then round up.
  // * If the most significant rounding bit is set, but all other rounding bits
  //   are not set, then round to even.
  // We can aggregate 'all other rounding bits' in the second-most significant
  // rounding bit.
  // The resulting algorithm is therefore as follows:
  // * Check if the distance between the most significant bit (MSB) and the
  //   least significant bit (LSB) is greater than 25 bits. If the distance is
  //   less or equal to 25 bits, the uint64 to float32 conversion is anyways
  //   exact, and we just use the C++ conversion.
  // * Find the most significant bit (MSB).
  // * Starting from the MSB, extract 25 bits (24 data bits + the first rounding
  //   bit).
  // * The remaining rounding bits are guaranteed to contain at least one 1 bit,
  //   due to the check we did above.
  // * Store the 25 bits + 1 aggregated bit in an uint32_t.
  // * Convert this uint32_t to float. The conversion does the correct rounding
  //   now.
  // * Shift the result back to the original magnitude.
  uint32_t leading_zeros = base::bits::CountLeadingZeros(input);
  uint32_t trailing_zeros = base::bits::CountTrailingZeros(input);
  constexpr uint32_t num_extracted_bits = 25;
  // Check if there are any rounding bits we have to aggregate.
  if (leading_zeros + trailing_zeros + num_extracted_bits < 64) {
    // Shift to extract the data bits.
    uint32_t num_aggregation_bits = 64 - num_extracted_bits - leading_zeros;
    // We extract the bits we want to convert. Note that we convert one bit more
    // than necessary. This bit is a placeholder where we will store the
    // aggregation bit.
    int32_t extracted_bits =
        static_cast<int32_t>(input >> (num_aggregation_bits - 1));
    // Set the aggregation bit. We don't have to clear the slot first, because
    // the bit there is also part of the aggregation.
    extracted_bits |= 1;
    float result = static_cast<float>(extracted_bits);
    // We have to shift the result back. The shift amount is
    // (num_aggregation_bits - 1), which is the shift amount we did originally,
    // and (-2), which is for the two additional bits we kept originally for
    // rounding.
    int32_t shift_back = static_cast<int32_t>(num_aggregation_bits) - 1 - 2;
    // Calculate the multiplier to shift the extracted bits back to the original
    // magnitude. This multiplier is a power of two, so in the float32 bit
    // representation we just have to construct the correct exponent and put it
    // at the correct bit offset. The exponent consists of 8 bits, starting at
    // the second MSB (a.k.a '<< 23'). The encoded exponent itself is
    // ('actual exponent' - 127).
    int32_t multiplier_bits = ((shift_back - 127) & 0xff) << 23;
    result *= base::bit_cast<float>(multiplier_bits);
    WriteUnalignedValue<float>(data, result);
    return;
  }
#endif  // defined(V8_OS_WIN)
  WriteUnalignedValue<float>(data, static_cast<float>(input));
}

void int64_to_float64_wrapper(Address data) {
  int64_t input = ReadUnalignedValue<int64_t>(data);
  WriteUnalignedValue<double>(data, static_cast<double>(input));
}

void uint64_to_float64_wrapper(Address data) {
  uint64_t input = ReadUnalignedValue<uint64_t>(data);
  double result = static_cast<double>(input);

#if V8_CC_MSVC
  // With MSVC we use static_cast<double>(uint32_t) instead of
  // static_cast<double>(uint64_t) to achieve round-to-nearest-ties-even
  // semantics. The idea is to calculate
  // static_cast<double>(high_word) * 2^32 + static_cast<double>(low_word).
  uint32_t low_word = static_cast<uint32_t>(input & 0xFFFFFFFF);
  uint32_t high_word = static_cast<uint32_t>(input >> 32);

  double shift = static_cast<double>(1ull << 32);

  result = static_cast<double>(high_word);
  result *= shift;
  result += static_cast<double>(low_word);
#endif

  WriteUnalignedValue<double>(data, result);
}

int32_t float32_to_int64_wrapper(Address data) {
  float input = ReadUnalignedValue<float>(data);
  if (base::IsValueInRangeForNumericType<int64_t>(input)) {
    WriteUnalignedValue<int64_t>(data, static_cast<int64_t>(input));
    return 1;
  }
  return 0;
}

int32_t float32_to_uint64_wrapper(Address data) {
  float input = ReadUnalignedValue<float>(data);
  if (base::IsValueInRangeForNumericType<uint64_t>(input)) {
    WriteUnalignedValue<uint64_t>(data, static_cast<uint64_t>(input));
    return 1;
  }
  return 0;
}

int32_t float64_to_int64_wrapper(Address data) {
  double input = ReadUnalignedValue<double>(data);
  if (base::IsValueInRangeForNumericType<int64_t>(input)) {
    WriteUnalignedValue<int64_t>(data, static_cast<int64_t>(input));
    return 1;
  }
  return 0;
}

int32_t float64_to_uint64_wrapper(Address data) {
  double input = ReadUnalignedValue<double>(data);
  if (base::IsValueInRangeForNumericType<uint64_t>(input)) {
    WriteUnalignedValue<uint64_t>(data, static_cast<uint64_t>(input));
    return 1;
  }
  return 0;
}

void float32_to_int64_sat_wrapper(Address data) {
  float input = ReadUnalignedValue<float>(data);
  if (base::IsValueInRangeForNumericType<int64_t>(input)) {
    WriteUnalignedValue<int64_t>(data, static_cast<int64_t>(input));
    return;
  }
  if (std::isnan(input)) {
    WriteUnalignedValue<int64_t>(data, 0);
    return;
  }
  if (input < 0.0) {
    WriteUnalignedValue<int64_t>(data, std::numeric_limits<int64_t>::min());
    return;
  }
  WriteUnalignedValue<int64_t>(data, std::numeric_limits<int64_t>::max());
}

void float32_to_uint64_sat_wrapper(Address data) {
  float input = ReadUnalignedValue<float>(data);
  if (base::IsValueInRangeForNumericType<uint64_t>(input)) {
    WriteUnalignedValue<uint64_t>(data, static_cast<uint64_t>(input));
    return;
  }
  if (input >= static_cast<float>(std::numeric_limits<uint64_t>::max())) {
    WriteUnalignedValue<uint64_t>(data, std::numeric_limits<uint64_t>::max());
    return;
  }
  WriteUnalignedValue<uint64_t>(data, 0);
}

void float64_to_int64_sat_wrapper(Address data) {
  double input = ReadUnalignedValue<double>(data);
  if (base::IsValueInRangeForNumericType<int64_t>(input)) {
    WriteUnalignedValue<int64_t>(data, static_cast<int64_t>(input));
    return;
  }
  if (std::isnan(input)) {
    WriteUnalignedValue<int64_t>(data, 0);
    return;
  }
  if (input < 0.0) {
    WriteUnalignedValue<int64_t>(data, std::numeric_limits<int64_t>::min());
    return;
  }
  WriteUnalignedValue<int64_t>(data, std::numeric_limits<int64_t>::max());
}

void float64_to_uint64_sat_wrapper(Address data) {
  double input = ReadUnalignedValue<double>(data);
  if (base::IsValueInRangeForNumericType<uint64_t>(input)) {
    WriteUnalignedValue<uint64_t>(data, static_cast<uint64_t>(input));
    return;
  }
  if (input >= static_cast<double>(std::numeric_limits<uint64_t>::max())) {
    WriteUnalignedValue<uint64_t>(data, std::numeric_limits<uint64_t>::max());
    return;
  }
  WriteUnalignedValue<uint64_t>(data, 0);
}

void float16_to_float32_wrapper(Address data) {
  WriteUnalignedValue<float>(data, Float16::Read(data).ToFloat32());
}

void float32_to_float16_wrapper(Address data) {
  Float16::FromFloat32(ReadUnalignedValue<float>(data)).Write(data);
}

int32_t int64_div_wrapper(Address data) {
  int64_t dividend = ReadUnalignedValue<int64_t>(data);
  int64_t divisor = ReadUnalignedValue<int64_t>(data + sizeof(dividend));
  if (divisor == 0) {
    return 0;
  }
  if (divisor == -1 && dividend == std::numeric_limits<int64_t>::min()) {
    return -1;
  }
  WriteUnalignedValue<int64_t>(data, dividend / divisor);
  return 1;
}

int32_t int64_mod_wrapper(Address data) {
  int64_t dividend = ReadUnalignedValue<int64_t>(data);
  int64_t divisor = ReadUnalignedValue<int64_t>(data + sizeof(dividend));
  if (divisor == 0) {
    return 0;
  }
  if (divisor == -1 && dividend == std::numeric_limits<int64_t>::min()) {
    WriteUnalignedValue<int64_t>(data, 0);
    return 1;
  }
  WriteUnalignedValue<int64_t>(data, dividend % divisor);
  return 1;
}

int32_t uint64_div_wrapper(Address data) {
  uint64_t dividend = ReadUnalignedValue<uint64_t>(data);
  uint64_t divisor = ReadUnalignedValue<uint64_t>(data + sizeof(dividend));
  if (divisor == 0) {
    return 0;
  }
  WriteUnalignedValue<uint64_t>(data, dividend / divisor);
  return 1;
}

int32_t uint64_mod_wrapper(Address data) {
  uint64_t dividend = ReadUnalignedValue<uint64_t>(data);
  uint64_t divisor = ReadUnalignedValue<uint64_t>(data + sizeof(dividend));
  if (divisor == 0) {
    return 0;
  }
  WriteUnalignedValue<uint64_t>(data, dividend % divisor);
  return 1;
}

uint32_t word32_rol_wrapper(uint32_t input, uint32_t shift) {
  return (input << (shift & 31)) | (input >> ((32 - shift) & 31));
}

uint32_t word32_ror_wrapper(uint32_t input, uint32_t shift) {
  return (input >> (shift & 31)) | (input << ((32 - shift) & 31));
}

uint64_t word64_rol_wrapper(uint64_t input, uint32_t shift) {
  return (input << (shift & 63)) | (input >> ((64 - shift) & 63));
}

uint64_t word64_ror_wrapper(uint64_t input, uint32_t shift) {
  return (input >> (shift & 63)) | (input << ((64 - shift) & 63));
}

void wasm_int128_add_wrapper(Address data) {
  // Implemented for 32-bit platforms, where __uint128_t is not available.
  uint64_t* ptr = reinterpret_cast<uint64_t*>(data);

  uint64_t bh = ptr[0];
  uint64_t bl = ptr[1];
  uint64_t ah = ptr[2];
  uint64_t al = ptr[3];

  uint64_t rl = al + bl;
  bool carry = (rl < al);
  uint64_t rh = ah + bh + (carry ? 1 : 0);

  // Overwrite slots for Operand A.
  ptr[2] = rh;
  ptr[3] = rl;
}

void wasm_int128_sub_wrapper(Address data) {
  // Implemented for 32-bit platforms, where __uint128_t is not available.
  uint64_t* ptr = reinterpret_cast<uint64_t*>(data);

  uint64_t bh = ptr[0];
  uint64_t bl = ptr[1];
  uint64_t ah = ptr[2];
  uint64_t al = ptr[3];

  uint64_t rl = al - bl;
  bool borrow = (al < bl);
  uint64_t rh = ah - bh - (borrow ? 1 : 0);

  // Overwrite slots for Operand A.
  ptr[2] = rh;
  ptr[3] = rl;
}

void wasm_int64_mul_wide_s_wrapper(Address data) {
#if V8_TARGET_ARCH_64_BIT
  UNREACHABLE();
#else
  int64_t* ptr = reinterpret_cast<int64_t*>(data);

  int64_t b = ptr[0];
  int64_t a = ptr[1];

  absl::int128 res = absl::int128(a) * absl::int128(b);

  ptr[0] = absl::Int128High64(res);
  ptr[1] = absl::Int128Low64(res);
#endif
}

void wasm_int64_mul_wide_u_wrapper(Address data) {
#if V8_TARGET_ARCH_64_BIT
  UNREACHABLE();
#else
  uint64_t* ptr = reinterpret_cast<uint64_t*>(data);

  uint64_t b = ptr[0];
  uint64_t a = ptr[1];

  absl::uint128 res = absl::uint128(a) * absl::uint128(b);

  ptr[0] = absl::Uint128High64(res);
  ptr[1] = absl::Uint128Low64(res);
#endif
}

template <typename T, T (*float_round_op)(T)>
void simd_float_round_wrapper(Address data) {
  constexpr int n = kSimd128Size / sizeof(T);
  for (int i = 0; i < n; i++) {
    T input = ReadUnalignedValue<T>(data + (i * sizeof(T)));
    T value = float_round_op(input);
#if V8_OS_AIX
    value = FpOpWorkaround<T>(input, value);
#endif
    WriteUnalignedValue<T>(data + (i * sizeof(T)), value);
  }
}

void f64x2_ceil_wrapper(Address data) {
  simd_float_round_wrapper<double, &ceil>(data);
}

void f64x2_floor_wrapper(Address data) {
  simd_float_round_wrapper<double, &floor>(data);
}

void f64x2_trunc_wrapper(Address data) {
  simd_float_round_wrapper<double, &trunc>(data);
}

void f64x2_nearest_int_wrapper(Address data) {
  simd_float_round_wrapper<double, &nearbyint>(data);
}

void f32x4_ceil_wrapper(Address data) {
  simd_float_round_wrapper<float, &ceilf>(data);
}

void f32x4_floor_wrapper(Address data) {
  simd_float_round_wrapper<float, &floorf>(data);
}

void f32x4_trunc_wrapper(Address data) {
  simd_float_round_wrapper<float, &truncf>(data);
}

void f32x4_nearest_int_wrapper(Address data) {
  simd_float_round_wrapper<float, &nearbyintf>(data);
}

Float16 f16_abs(Float16 a) { return Float16::FromBits(a.get_bits() & 0x7fff); }

void f16x8_abs_wrapper(Address data) {
  simd_float_round_wrapper<Float16, &f16_abs>(data);
}

Float16 f16_neg(Float16 a) { return Float16::FromBits(a.get_bits() ^ 0x8000); }

void f16x8_neg_wrapper(Address data) {
  simd_float_round_wrapper<Float16, &f16_neg>(data);
}

Float16 f16_sqrt(Float16 a) {
  return Float16::FromFloat32(std::sqrt(a.ToFloat32()));
}

void f16x8_sqrt_wrapper(Address data) {
  simd_float_round_wrapper<Float16, &f16_sqrt>(data);
}

Float16 f16_ceil(Float16 a) {
  return Float16::FromFloat32(ceilf(a.ToFloat32()));
}

void f16x8_ceil_wrapper(Address data) {
  simd_float_round_wrapper<Float16, &f16_ceil>(data);
}

Float16 f16_floor(Float16 a) {
  return Float16::FromFloat32(floorf(a.ToFloat32()));
}

void f16x8_floor_wrapper(Address data) {
  simd_float_round_wrapper<Float16, &f16_floor>(data);
}

Float16 f16_trunc(Float16 a) {
  return Float16::FromFloat32(truncf(a.ToFloat32()));
}

void f16x8_trunc_wrapper(Address data) {
  simd_float_round_wrapper<Float16, &f16_trunc>(data);
}

Float16 f16_nearest_int(Float16 a) {
  return Float16::FromFloat32(nearbyintf(a.ToFloat32()));
}

void f16x8_nearest_int_wrapper(Address data) {
  simd_float_round_wrapper<Float16, &f16_nearest_int>(data);
}

template <typename R, R (*float_bin_op)(Float16, Float16)>
void simd_float16_bin_wrapper(Address data) {
  constexpr int n = kSimd128Size / sizeof(Float16);
  for (int i = 0; i < n; i++) {
    Float16 lhs = Float16::Read(data + (i * sizeof(Float16)));
    Float16 rhs = Float16::Read(data + kSimd128Size + (i * sizeof(Float16)));
    R value = float_bin_op(lhs, rhs);
    WriteUnalignedValue<R>(data + (i * sizeof(R)), value);
  }
}

int16_t f16_eq(Float16 a, Float16 b) {
  return a.ToFloat32() == b.ToFloat32() ? -1 : 0;
}

void f16x8_eq_wrapper(Address data) {
  simd_float16_bin_wrapper<int16_t, &f16_eq>(data);
}

int16_t f16_ne(Float16 a, Float16 b) {
  return a.ToFloat32() != b.ToFloat32() ? -1 : 0;
}

void f16x8_ne_wrapper(Address data) {
  simd_float16_bin_wrapper<int16_t, &f16_ne>(data);
}

int16_t f16_lt(Float16 a, Float16 b) {
  return a.ToFloat32() < b.ToFloat32() ? -1 : 0;
}

void f16x8_lt_wrapper(Address data) {
  simd_float16_bin_wrapper<int16_t, &f16_lt>(data);
}

int16_t f16_le(Float16 a, Float16 b) {
  return a.ToFloat32() <= b.ToFloat32() ? -1 : 0;
}

void f16x8_le_wrapper(Address data) {
  simd_float16_bin_wrapper<int16_t, &f16_le>(data);
}

Float16 f16_add(Float16 a, Float16 b) {
  return Float16::FromFloat32(a.ToFloat32() + b.ToFloat32());
}

void f16x8_add_wrapper(Address data) {
  simd_float16_bin_wrapper<Float16, &f16_add>(data);
}

Float16 f16_sub(Float16 a, Float16 b) {
  return Float16::FromFloat32(a.ToFloat32() - b.ToFloat32());
}

void f16x8_sub_wrapper(Address data) {
  simd_float16_bin_wrapper<Float16, &f16_sub>(data);
}

Float16 f16_mul(Float16 a, Float16 b) {
  return Float16::FromFloat32(a.ToFloat32() * b.ToFloat32());
}

void f16x8_mul_wrapper(Address data) {
  simd_float16_bin_wrapper<Float16, &f16_mul>(data);
}

Float16 f16_div(Float16 a, Float16 b) {
  return Float16::FromFloat32(base::Divide(a.ToFloat32(), b.ToFloat32()));
}

void f16x8_div_wrapper(Address data) {
  simd_float16_bin_wrapper<Float16, &f16_div>(data);
}

Float16 f16_min(Float16 a, Float16 b) {
  return Float16::FromFloat32(JSMin(a.ToFloat32(), b.ToFloat32()));
}

void f16x8_min_wrapper(Address data) {
  simd_float16_bin_wrapper<Float16, &f16_min>(data);
}

Float16 f16_max(Float16 a, Float16 b) {
  return Float16::FromFloat32(JSMax(a.ToFloat32(), b.ToFloat32()));
}

void f16x8_max_wrapper(Address data) {
  simd_float16_bin_wrapper<Float16, &f16_max>(data);
}

Float16 f16_pmin(Float16 a, Float16 b) {
  return Float16::FromFloat32(std::min(a.ToFloat32(), b.ToFloat32()));
}

void f16x8_pmin_wrapper(Address data) {
  simd_float16_bin_wrapper<Float16, &f16_pmin>(data);
}

Float16 f16_pmax(Float16 a, Float16 b) {
  return Float16::FromFloat32(std::max(a.ToFloat32(), b.ToFloat32()));
}

void f16x8_pmax_wrapper(Address data) {
  simd_float16_bin_wrapper<Float16, &f16_pmax>(data);
}

template <typename T, typename R, R (*float_un_op)(T)>
void simd_float_un_wrapper(Address data) {
  constexpr int n = kSimd128Size / sizeof(T);
  for (int i = 0; i < n; i++) {
    T input = ReadUnalignedValue<T>(data + (i * sizeof(T)));
    R value = float_un_op(input);
    WriteUnalignedValue<R>(data + (i * sizeof(T)), value);
  }
}

int16_t ConvertToIntS(Float16 val) {
  float f32 = val.ToFloat32();
  if (std::isnan(f32)) return 0;
  if (f32 > float{kMaxInt16}) return kMaxInt16;
  if (f32 < float{kMinInt16}) return kMinInt16;
  return static_cast<int16_t>(f32);
}

uint16_t ConvertToIntU(Float16 val) {
  float f32 = val.ToFloat32();
  if (std::isnan(f32)) return 0;
  if (f32 > float{kMaxUInt16}) return kMaxUInt16;
  if (f32 < float{0}) return 0;
  return static_cast<uint16_t>(f32);
}

void i16x8_sconvert_f16x8_wrapper(Address data) {
  simd_float_un_wrapper<Float16, int16_t, &ConvertToIntS>(data);
}

void i16x8_uconvert_f16x8_wrapper(Address data) {
  simd_float_un_wrapper<Float16, uint16_t, &ConvertToIntU>(data);
}

Float16 ConvertToF16S(int16_t val) { return Float16::FromFloat32(val); }

void f16x8_sconvert_i16x8_wrapper(Address data) {
  simd_float_un_wrapper<int16_t, Float16, &ConvertToF16S>(data);
}

Float16 ConvertToF16U(uint16_t val) { return Float16::FromFloat32(val); }

void f16x8_uconvert_i16x8_wrapper(Address data) {
  simd_float_un_wrapper<uint16_t, Float16, &ConvertToF16U>(data);
}

void f32x4_promote_low_f16x8_wrapper(Address data) {
  // Result is stored in the same buffer, so read all values to local
  // stack variables first.
  Float16 a = Float16::Read(data);
  Float16 b = Float16::Read(data + sizeof(Float16));
  Float16 c = Float16::Read(data + 2 * sizeof(Float16));
  Float16 d = Float16::Read(data + 3 * sizeof(Float16));

  WriteUnalignedValue<float>(data, a.ToFloat32());
  WriteUnalignedValue<float>(data + sizeof(float), b.ToFloat32());
  WriteUnalignedValue<float>(data + (2 * sizeof(float)), c.ToFloat32());
  WriteUnalignedValue<float>(data + (3 * sizeof(float)), d.ToFloat32());
}

void f16x8_demote_f32x4_zero_wrapper(Address data) {
#if V8_TARGET_BIG_ENDIAN
  for (int i = 3, j = 7; i >= 0; i--, j--) {
    float input = ReadUnalignedValue<float>(data + (i * sizeof(float)));
    Float16::FromFloat32(input).Write(data + (j * sizeof(Float16)));
  }
  for (int i = 0; i < 4; i++) {
    WriteUnalignedValue<Float16>(data + (i * sizeof(Float16)),
                                 Float16::FromFloat32(0));
  }
#else
  for (int i = 0; i < 4; i++) {
    float input = ReadUnalignedValue<float>(data + (i * sizeof(float)));
    Float16::FromFloat32(input).Write(data + (i * sizeof(Float16)));
  }
  for (int i = 4; i < 8; i++) {
    WriteUnalignedValue<Float16>(data + (i * sizeof(Float16)),
                                 Float16::FromFloat32(0));
  }
#endif
}

void f16x8_demote_f64x2_zero_wrapper(Address data) {
#if V8_TARGET_BIG_ENDIAN
  for (int i = 1, j = 7; i >= 0; i--, j--) {
    double input = ReadUnalignedValue<double>(data + (i * sizeof(double)));
    WriteUnalignedValue<uint16_t>(data + (j * sizeof(uint16_t)),
                                  DoubleToFloat16(input));
  }
  for (int i = 0; i < 6; i++) {
    WriteUnalignedValue<Float16>(data + (i * sizeof(Float16)),
                                 Float16::FromFloat32(0));
  }
#else
  for (int i = 0; i < 2; i++) {
    double input = ReadUnalignedValue<double>(data + (i * sizeof(double)));
    WriteUnalignedValue<uint16_t>(data + (i * sizeof(uint16_t)),
                                  DoubleToFloat16(input));
  }
  for (int i = 2; i < 8; i++) {
    WriteUnalignedValue<Float16>(data + (i * sizeof(Float16)),
                                 Float16::FromFloat32(0));
  }
#endif
}

template <float (*float_fma_op)(float, float, float)>
void simd_float16_fma_wrapper(Address data) {
  constexpr int n = kSimd128Size / sizeof(Float16);
  for (int i = 0; i < n; i++) {
    Address offset = data + i * sizeof(Float16);
    Float16 a = Float16::Read(offset);
    Float16 b = Float16::Read(offset + kSimd128Size);
    Float16 c = Float16::Read(offset + 2 * kSimd128Size);
    float value = float_fma_op(a.ToFloat32(), b.ToFloat32(), c.ToFloat32());
    Float16::FromFloat32(value).Write(offset);
  }
}

float Qfma(float a, float b, float c) { return a * b + c; }

void f16x8_qfma_wrapper(Address data) {
  return simd_float16_fma_wrapper<&Qfma>(data);
}

float Qfms(float a, float b, float c) { return -(a * b) + c; }

void f16x8_qfms_wrapper(Address data) {
  return simd_float16_fma_wrapper<&Qfms>(data);
}

namespace {
inline uint8_t* EffectiveAddress(Tagged<WasmTrustedInstanceData> trusted_data,
                                 uint32_t mem_index, uintptr_t index) {
  // `index` was bounds-checked in the caller.
  DCHECK_LE(index, trusted_data->memory_size(mem_index));
  return trusted_data->memory_base(mem_index) + index;
}

constexpr int32_t kMemOpSuccess = 1;
constexpr int32_t kOutOfBounds = 0;
}  // namespace

void data_drop_wrapper(Address trusted_data_addr, uint32_t segment_index) {
  DisallowGarbageCollection no_gc;
  Tagged<WasmTrustedInstanceData> trusted_data =
      TrustedCast<WasmTrustedInstanceData>(Tagged<Object>{trusted_data_addr});

  // The segment index was statically validated so we do not need a bounds check
  // here.
  trusted_data->data_segments()->set(segment_index, WireBytesRef{});
}

int32_t memory_init_wrapper(Address trusted_data_addr, uint32_t mem_index,
                            uintptr_t dst, uint32_t src, uint32_t seg_index,
                            uint32_t size) {
  DisallowGarbageCollection no_gc;
  Tagged<WasmTrustedInstanceData> trusted_data =
      TrustedCast<WasmTrustedInstanceData>(Tagged<Object>{trusted_data_addr});

  uint64_t mem_size = trusted_data->memory_size(mem_index);
  if (!base::IsInBounds<uint64_t>(dst, size, mem_size)) return kOutOfBounds;

  WireBytesRef segment_source = trusted_data->data_segments()->get(seg_index);
  if (!base::IsInBounds<uint32_t>(src, size, segment_source.length())) {
    return kOutOfBounds;
  }

  base::Vector<const uint8_t> wire_bytes =
      trusted_data->native_module()->wire_bytes();
  const uint8_t* start = wire_bytes.data() + segment_source.offset() + src;
  std::memcpy(EffectiveAddress(trusted_data, mem_index, dst), start, size);
  return kMemOpSuccess;
}

int32_t memory_copy_wrapper(Address trusted_data_addr, uint32_t dst_mem_index,
                            uint32_t src_mem_index, uintptr_t dst,
                            uintptr_t src, uintptr_t size) {
  DisallowGarbageCollection no_gc;
  Tagged<WasmTrustedInstanceData> trusted_data =
      TrustedCast<WasmTrustedInstanceData>(Tagged<Object>{trusted_data_addr});

  size_t dst_mem_size = trusted_data->memory_size(dst_mem_index);
  size_t src_mem_size = trusted_data->memory_size(src_mem_index);
  static_assert(std::is_same_v<size_t, uintptr_t>);
  if (!base::IsInBounds<size_t>(dst, size, dst_mem_size)) return kOutOfBounds;
  if (!base::IsInBounds<size_t>(src, size, src_mem_size)) return kOutOfBounds;

  // Use std::memmove, because the ranges can overlap.
  std::memmove(EffectiveAddress(trusted_data, dst_mem_index, dst),
               EffectiveAddress(trusted_data, src_mem_index, src), size);
  return kMemOpSuccess;
}

int32_t memory_fill_wrapper(Address trusted_data_addr, uint32_t mem_index,
                            uintptr_t dst, uint8_t value, uintptr_t size) {
  DisallowGarbageCollection no_gc;

  Tagged<WasmTrustedInstanceData> trusted_data =
      TrustedCast<WasmTrustedInstanceData>(Tagged<Object>{trusted_data_addr});

  uint64_t mem_size = trusted_data->memory_size(mem_index);
  if (!base::IsInBounds<uint64_t>(dst, size, mem_size)) return kOutOfBounds;

  std::memset(EffectiveAddress(trusted_data, mem_index, dst), value, size);
  return kMemOpSuccess;
}

namespace {
inline void* ArrayElementAddress(Tagged<WasmArray> array, uint32_t index,
                                 int element_size_bytes) {
  return reinterpret_cast<void*>(array.ptr() + array->header_size() -
                                 kHeapObjectTag + index * element_size_bytes);
}
}  // namespace

DISABLE_TSAN void array_copy_wrapper(Address raw_dst_array, uint32_t dst_index,
                                     Address raw_src_array, uint32_t src_index,
                                     uint32_t length) {
  DCHECK_GT(length, 0);
  DisallowGarbageCollection no_gc;
  Tagged<WasmArray> dst_array = Cast<WasmArray>(Tagged<Object>(raw_dst_array));
  Tagged<WasmArray> src_array = Cast<WasmArray>(Tagged<Object>(raw_src_array));

  bool overlapping_ranges =
      dst_array.ptr() == src_array.ptr() &&
      (dst_index < src_index ? dst_index + length > src_index
                             : src_index + length > dst_index);
  wasm::CanonicalValueType element_type =
      src_array->map()->wasm_type_info()->element_type();
  if (element_type.is_ref()) {
    ObjectSlot dst_slot = dst_array->ElementSlot(dst_index);
    ObjectSlot src_slot = src_array->ElementSlot(src_index);
    Heap* heap = Isolate::Current()->heap();
    if (overlapping_ranges) {
      heap->MoveRange(dst_array, dst_slot, src_slot, length,
                      UPDATE_WRITE_BARRIER);
    } else {
      heap->CopyRange(dst_array, dst_slot, src_slot, length,
                      UPDATE_WRITE_BARRIER);
    }
  } else {
    int element_size_bytes = element_type.value_kind_size();
    void* dst = ArrayElementAddress(dst_array, dst_index, element_size_bytes);
    void* src = ArrayElementAddress(src_array, src_index, element_size_bytes);
    size_t copy_size = length * element_size_bytes;
    if (overlapping_ranges) {
      MemMove(dst, src, copy_size);
    } else {
      MemCopy(dst, src, copy_size);
    }
  }
}

DISABLE_TSAN void array_fill_wrapper(Address raw_array, uint32_t index,
                                     uint32_t length,
                                     uint32_t emit_write_barrier,
                                     uint32_t raw_type,
                                     Address initial_value_addr) {
  DisallowGarbageCollection no_gc;
  Tagged<WasmArray> array = Cast<WasmArray>(Tagged<Object>(raw_array));
  ValueType type = ValueType::FromRawBitField(raw_type);
  int8_t* initial_element_address = reinterpret_cast<int8_t*>(
      ArrayElementAddress(array, index, type.value_kind_size()));
  const int bytes_to_set = length * type.value_kind_size();

  // We implement the general case by setting the first 8 bytes manually, then
  // filling the rest by exponentially growing {memcpy}s.

  CHECK_GE(static_cast<size_t>(bytes_to_set), sizeof(int64_t));

  switch (type.kind()) {
    case kI64:
    case kF64: {
      // Stack pointers are only aligned to 4 bytes.
      int64_t initial_value =
          base::ReadUnalignedValue<int64_t>(initial_value_addr);
      if (initial_value == 0) {
        std::memset(initial_element_address, 0, bytes_to_set);
        return;
      }
      // Array elements are only aligned to 4 bytes, therefore
      // `initial_element_address` may be misaligned as a 64-bit pointer.
      base::WriteUnalignedValue<int64_t>(
          reinterpret_cast<Address>(initial_element_address), initial_value);
      break;
    }
    case kI32:
    case kF32: {
      int32_t initial_value = *reinterpret_cast<int32_t*>(initial_value_addr);
      if (initial_value == 0) {
        std::memset(initial_element_address, 0, bytes_to_set);
        return;
      }
      int32_t* base = reinterpret_cast<int32_t*>(initial_element_address);
      base[0] = base[1] = initial_value;
      break;
    }
    case kF16:
    case kI16: {
      // The array.fill input is an i32!
      int16_t initial_value = *reinterpret_cast<int32_t*>(initial_value_addr);
      if (initial_value == 0) {
        std::memset(initial_element_address, 0, bytes_to_set);
        return;
      }
      int16_t* base = reinterpret_cast<int16_t*>(initial_element_address);
      base[0] = base[1] = base[2] = base[3] = initial_value;
      break;
    }
    case kI8: {
      // The array.fill input is an i32!
      int8_t initial_value = *reinterpret_cast<int32_t*>(initial_value_addr);
      if (initial_value == 0) {
        std::memset(initial_element_address, 0, bytes_to_set);
        return;
      }
      int8_t* base = reinterpret_cast<int8_t*>(initial_element_address);
      for (size_t i = 0; i < sizeof(int64_t); i++) {
        base[i] = initial_value;
      }
      break;
    }
    case kRefNull:
    case kRef: {
      Tagged<Object> initial_value(
          base::ReadUnalignedValue<Address>(initial_value_addr));
      ObjectSlot start = array->ElementSlot(index);
      Relaxed_MemsetTagged(start, initial_value, length);
      if (emit_write_barrier) {
        WriteBarrier::ForRange(Isolate::Current()->heap(), array, start,
                               start + length);
      }
      return;
    }
    case kS128:
      // S128 can only be filled with zeros.
      DCHECK_EQ(base::ReadUnalignedValue<int64_t>(initial_value_addr), 0);
      std::memset(initial_element_address, 0, bytes_to_set);
      return;
    case kVoid:
    case kTop:
    case kBottom:
      UNREACHABLE();
  }

  int bytes_already_set = sizeof(int64_t);

  while (bytes_already_set * 2 <= bytes_to_set) {
    std::memcpy(initial_element_address + bytes_already_set,
                initial_element_address, bytes_already_set);
    bytes_already_set *= 2;
  }

  if (bytes_already_set < bytes_to_set) {
    std::memcpy(initial_element_address + bytes_already_set,
                initial_element_address, bytes_to_set - bytes_already_set);
  }

  DCHECK(!emit_write_barrier);
}

double flat_string_to_f64(Address string_address) {
  Tagged<String> s = Cast<String>(Tagged<Object>(string_address));
  return FlatStringToDouble(s, ALLOW_TRAILING_JUNK,
                            std::numeric_limits<double>::quiet_NaN());
}

namespace {
V8_INLINE void ResumeStack(Isolate* isolate, wasm::StackMemory* from,
                           wasm::StackMemory* to, Address sp, Address fp,
                           Address pc) {
  wasm::SwitchStacks<JumpBuffer::Inactive, JumpBuffer::Suspended>(
      isolate, from, to, sp, fp, pc);
  DCHECK(!to->jmpbuf()->is_on_central_stack);
  if (from->jmpbuf()->is_on_central_stack) {
    to->SwitchStackBoundsFromCentral();
  } else {
    to->SetCurrentThreadStackBounds();
  }
}

V8_INLINE void SuspendStack(Isolate* isolate, wasm::StackMemory* from,
                            wasm::StackMemory* to, Address sp, Address fp,
                            Address pc,
                            wasm::StackMemory* handler_child = nullptr) {
  wasm::SwitchStacks<JumpBuffer::Suspended, JumpBuffer::Inactive>(
      isolate, from, to, sp, fp, pc, handler_child);
  DCHECK(!from->jmpbuf()->is_on_central_stack);
  if (to->jmpbuf()->is_on_central_stack) {
    wasm::StackMemory::RestoreCentralStackBounds();
  } else {
    to->SetCurrentThreadStackBounds();
  }
}

V8_INLINE void ReturnStack(Isolate* isolate, wasm::StackMemory* from,
                           wasm::StackMemory* to) {
  wasm::SwitchStacks<JumpBuffer::Retired, JumpBuffer::Inactive>(
      isolate, from, to, kNullAddress, kNullAddress, kNullAddress);
  if (to->jmpbuf()->is_on_central_stack) {
    wasm::StackMemory::RestoreCentralStackBounds();
  } else {
    to->SetCurrentThreadStackBounds();
  }
}
}  // namespace

void start_stack(Isolate* isolate, wasm::StackMemory* to, Address sp,
                 Address fp, Address pc) {
  wasm::StackMemory* from = isolate->isolate_data()->active_stack();
  if (v8_flags.trace_wasm_stack_switching) {
    PrintF("Switch from stack %d to %d (start)\n", from->id(), to->id());
  }
  isolate->isolate_data()->active_suspender()->set_stack(nullptr);
  ResumeStack(isolate, from, to, sp, fp, pc);
}

// The active stack is checked inline in the wasm-to-js wrapper. This only
// checks the inactive stacks.
int32_t suspender_has_js_frames(Isolate* isolate) {
  wasm::StackMemory* from_stack = isolate->isolate_data()->active_stack();
  Tagged<WasmSuspenderObject> suspender =
      isolate->isolate_data()->active_suspender();
  if (!suspender->has_parent()) {
    // This is the sentinel suspender. It only exists to represent the parent of
    // the first actual suspender, but it is not suspendable.
    return true;
  }
  Tagged<WasmSuspenderObject> parent = suspender->parent();
  wasm::StackMemory* to_stack = parent->stack();
  for (wasm::StackMemory* stack = from_stack; stack != to_stack;
       stack = stack->jmpbuf()->parent) {
    if (stack->jmpbuf()->is_on_central_stack) {
      return true;
    }
  }
  return false;
}

void suspend_stack(Isolate* isolate, wasm::StackMemory* to, Address sp,
                   Address fp, Address pc) {
  wasm::StackMemory* from = isolate->isolate_data()->active_stack();
  auto suspender = isolate->isolate_data()->active_suspender();
  DCHECK_NULL(suspender->stack());
  suspender->set_stack(from);
  suspender->parent()->set_stack(nullptr);
  suspender->clear_parent();
  if (v8_flags.trace_wasm_stack_switching) {
    PrintF("Switch from stack %d to %d (suspend)\n", from->id(), to->id());
  }
  SuspendStack(isolate, from, to, sp, fp, pc);
}

void resume_jspi_stack(Isolate* isolate, wasm::StackMemory* to, Address sp,
                       Address fp, Address pc, Address suspender_raw) {
  Tagged<Object> suspender_obj(suspender_raw);
  auto suspender = TrustedCast<WasmSuspenderObject>(suspender_obj);
  Tagged<WasmSuspenderObject> active_suspender =
      isolate->isolate_data()->active_suspender();
  wasm::StackMemory* from = isolate->isolate_data()->active_stack();
  DCHECK_NULL(active_suspender->stack());
  active_suspender->set_stack(from);
  suspender->set_parent(active_suspender);
  suspender->set_stack(nullptr);
  if (v8_flags.trace_wasm_stack_switching) {
    PrintF("Switch from stack %d to %d (resume)\n", from->id(), to->id());
  }
  isolate->isolate_data()->set_active_suspender(suspender);
  ResumeStack(isolate, from, to, sp, fp, pc);
}

void resume_wasmfx_stack(Isolate* isolate, wasm::StackMemory* to, Address sp,
                         Address fp, Address pc,
                         const wasm::EffectHandlerEntry* effect_handlers) {
  DisallowGarbageCollection no_gc;
  wasm::StackMemory* from = isolate->isolate_data()->active_stack();
  to->set_current_continuation({});
  // We must not visit bound arguments after the stack has been resumed.
  to->clear_bound_args();
  if (v8_flags.trace_wasm_stack_switching) {
    PrintF("Switch from stack %d to %d (resume)\n", from->id(), to->id());
  }
  ResumeStack(isolate, from, to, sp, fp, pc);
  from->set_effect_handlers(effect_handlers);
}

namespace {
#ifdef DEBUG
void VerifyEffectHandlerSlice(Address target_pc,
                              const wasm::EffectHandlerEntry* e) {
  // The slice must belong to the WasmCode containing the resume call's return
  // address; otherwise {target_pc + handler_delta} and {entry_tag_index} would
  // be mismatched.
  wasm::WasmCodeRefScope code_ref_scope;
  wasm::WasmCode* code = wasm::GetWasmCodeManager()->LookupCode(target_pc);
  DCHECK_LE(code->effect_handlers().begin(), e);
  DCHECK_LT(e, code->effect_handlers().end());
  if (!e->tag_and_kind.is_switch()) {
    DCHECK(code->contains(target_pc + static_cast<intptr_t>(e->handler_delta)));
  }
}
#endif

struct HandlerStackResult {
  // The ancestor stack owning the matching effect handler (null if unhandled).
  wasm::StackMemory* handler = nullptr;
  // Direct child of {handler} along the active stack chain (tail to detach).
  wasm::StackMemory* handler_child = nullptr;
  // Expected continuation signature for suspend handlers (Invalid for switch).
  CanonicalTypeIndex cont_sig = CanonicalTypeIndex::Invalid();
};

V8_INLINE Address UnwrapCallerWasmFP(Address fp, wasm::SwitchKind kind) {
#if V8_TARGET_ARCH_X64
  // On x64, frameless WasmFXSuspend passes the caller WASM frame directly,
  // while out-of-line WasmFXSwitch still pushes WASM_STACK_EXIT.
  if (kind == wasm::SwitchKind::kOnSuspend) {
    DCHECK_EQ(StackFrame::MarkerToType(base::Memory<intptr_t>(
                  fp + CommonFrameConstants::kContextOrFrameTypeOffset)),
              StackFrame::WASM);
    return fp;
  }
#endif
  DCHECK_EQ(StackFrame::MarkerToType(base::Memory<intptr_t>(
                fp + CommonFrameConstants::kContextOrFrameTypeOffset)),
            StackFrame::WASM_STACK_EXIT);
  Address caller_fp =
      base::Memory<Address>(fp + CommonFrameConstants::kCallerFPOffset);
  DCHECK_EQ(StackFrame::MarkerToType(base::Memory<intptr_t>(
                caller_fp + CommonFrameConstants::kContextOrFrameTypeOffset)),
            StackFrame::WASM);
  return caller_fp;
}

V8_INLINE void SetHandlerJumpBuffer(wasm::StackMemory* to, Address top_fp,
                                    Address target_fp,
                                    bool is_direct_wasm_frame,
                                    const wasm::EffectHandlerEntry* e,
                                    wasm::SwitchKind kind) {
  DCHECK_EQ(e->tag_and_kind.is_switch(), kind == wasm::SwitchKind::kSwitch);
  DCHECK_EQ(is_direct_wasm_frame, top_fp == target_fp);
  if (kind != wasm::SwitchKind::kSwitch) {
    // {target_pc} is the return address of the resume* site that owns {e}
    // (authenticated by ReadPC under CFI for out-of-line WASM_STACK_EXIT
    // frames); {handler_delta} is compile-time metadata relative to exactly
    // that address (pc_offset_for_safepoint()).
    if (is_direct_wasm_frame) {
      Address target_pc = to->jmpbuf()->pc;
#ifdef DEBUG
      VerifyEffectHandlerSlice(target_pc, e);
#endif
      to->jmpbuf()->pc = target_pc + static_cast<intptr_t>(e->handler_delta);
    } else {
      Address target_pc = StackFrame::ReadPC(reinterpret_cast<Address*>(
          top_fp + CommonFrameConstants::kCallerPCOffset));
#ifdef DEBUG
      VerifyEffectHandlerSlice(target_pc, e);
#endif
      Address target_sp = top_fp + CommonFrameConstants::kCallerSPOffset;
      to->jmpbuf()->pc = target_pc + static_cast<intptr_t>(e->handler_delta);
      to->jmpbuf()->sp = target_sp;
      to->jmpbuf()->fp = target_fp;
    }
  } else {
    DCHECK(!e->cont_sig.valid());
#ifdef DEBUG
    Address target_pc =
        is_direct_wasm_frame
            ? to->jmpbuf()->pc
            : StackFrame::ReadPC(reinterpret_cast<Address*>(
                  top_fp + CommonFrameConstants::kCallerPCOffset));
    VerifyEffectHandlerSlice(target_pc, e);
#endif
  }
}

// Cold out-of-line slow path for multi-stack walks, cross-instance matches,
// aliased imported tags, out-of-line resume_throw* frames on x64, and JSPI /
// 0-handler frames. Marked V8_PRESERVE_MOST so {find_wasmfx_handler_stack}
// (and its inlined callers) avoids spilling caller-saved registers when
// delegating here.
V8_NOINLINE V8_PRESERVE_MOST HandlerStackResult
FindWasmFXHandlerStackSlow(wasm::StackMemory* from, Address fp,
                           uintptr_t tag_index, wasm::SwitchKind kind) {
  const bool is_switch = kind == wasm::SwitchKind::kSwitch;
  Address caller_fp = UnwrapCallerWasmFP(fp, kind);
  Tagged<Object> caller_instance_obj(base::Memory<Address>(
      caller_fp + WasmFrameConstants::kWasmInstanceDataOffset));
  Tagged<WasmTrustedInstanceData> caller_trusted_data =
      TrustedCast<WasmTrustedInstanceData>(caller_instance_obj);
  DCHECK_LT(tag_index, caller_trusted_data->module()->tags.size());
  std::optional<Tagged<Object>> wanted_tag;

  wasm::StackMemory* child = from;
  wasm::StackMemory* to = from->jmpbuf()->parent;
  // Search the innermost effect handler with a matching tag.
  // Unlike exception handling, we don't need to look at each frame. Only the
  // top frame of each stack can have an effect handler.
  while (true) {
    DCHECK_EQ(to->jmpbuf()->state, wasm::JumpBuffer::Inactive);
    Address top_fp = to->jmpbuf()->fp;
    // Get the per-resume-site effect handler slice (nullptr if 0 handlers).
    const wasm::EffectHandlerEntry* entry = to->effect_handlers();
    if (entry == nullptr) {
      // Only a WasmFX or JSPI frame can appear at the top of a stack. If this
      // is a JSPI frame, we are about to suspend past JS frames which is not
      // allowed, stop the search.
      StackFrame::Type top_type =
          StackFrame::MarkerToType(base::Memory<intptr_t>(
              top_fp + CommonFrameConstants::kContextOrFrameTypeOffset));
      if (V8_UNLIKELY(top_type != StackFrame::WASM &&
                      top_type != StackFrame::WASM_STACK_EXIT)) {
        CHECK_EQ(top_type, StackFrame::WASM_JSPI);
        break;
      }
    } else {
      // By Invariant 1 (docs/wasm/stack-switching.md), effect_handlers_ is
      // non-null only while the top frame is WASM (x64 inlined resume) or
      // WASM_STACK_EXIT (out-of-line resume*), never WASM_JSPI.
      intptr_t top_marker = base::Memory<intptr_t>(
          top_fp + CommonFrameConstants::kContextOrFrameTypeOffset);
      const bool is_direct_wasm_frame =
          top_marker == StackFrame::TypeToMarker(StackFrame::WASM);
      Address target_fp;
      if (is_direct_wasm_frame) {
        target_fp = top_fp;
      } else {
        DCHECK_EQ(StackFrame::MarkerToType(top_marker),
                  StackFrame::WASM_STACK_EXIT);
        // The caller frame is the WASM frame that contains the handler.
        target_fp = base::Memory<Address>(
            top_fp + CommonFrameConstants::kCallerFPOffset);
        DCHECK_EQ(
            StackFrame::MarkerToType(base::Memory<intptr_t>(
                target_fp + CommonFrameConstants::kContextOrFrameTypeOffset)),
            StackFrame::WASM);
      }

      Tagged<Object> trusted_instance_data_obj(base::Memory<Address>(
          target_fp + WasmFrameConstants::kWasmInstanceDataOffset));
      Tagged<WasmTrustedInstanceData> target_trusted_data =
          TrustedCast<WasmTrustedInstanceData>(trusted_instance_data_obj);
      // Establish a release-acquire relationship with
      // NativeModule::PublishCodeLocked (which releases {this}).
      // Although hardware synchronization is guaranteed transitively via the
      // instruction cache flushing barriers (or x64 TSO) when publishing JIT
      // code, C++ compilers and TSan do not understand this JIT-to-C++ data
      // flow and report a false positive data race.
      TSAN_ACQUIRE(target_trusted_data->native_module());
      const bool same_instance = target_trusted_data == caller_trusted_data;
      Tagged<FixedArray> tags_table;
      bool is_last = false;
      for (const wasm::EffectHandlerEntry* e = entry; !is_last; ++e) {
        is_last = e->tag_and_kind.is_last();
        if (e->tag_and_kind.is_switch() != is_switch) continue;
        const uint32_t entry_tag_index = e->tag_and_kind.index();
        DCHECK_EQ(
            e->tag_and_kind.is_imported(),
            entry_tag_index < target_trusted_data->module()->num_imported_tags);
        if (same_instance && entry_tag_index == tag_index) {
          // Fast path: same instance and same tag index trivially imply both
          // identical tag identity and identical canonical tag signature.
        } else {
          // Optimization, not a security check. In an uncorrupted heap a
          // module-defined tag owns a fresh WasmExceptionTag
          // (InstanceBuilder::InitializeTags) and differs from every other slot
          // of the same tags_table, so a differing index cannot match. Even if
          // in-sandbox corruption aliases an imported tag with a defined tag
          // via WasmTagObject::tag_ or corrupted tags_table entries, skipping a
          // defined-tag entry remains sandbox-safe (at worst continuing to an
          // outer checked handler or trapping). Entries are only selected on
          // the same-instance/same-index path or after the SBXCHECK below.
          if (same_instance && !e->tag_and_kind.is_imported()) continue;
          if (!wanted_tag.has_value()) {
            wanted_tag = caller_trusted_data->tags_table()->get(
                static_cast<uint32_t>(tag_index));
          }
          if (tags_table.is_null()) {
            tags_table = target_trusted_data->tags_table();
          }
          if (tags_table->get(entry_tag_index) != *wanted_tag) continue;
          const wasm::WasmModule* caller_module = caller_trusted_data->module();
          const wasm::WasmModule* target_module = target_trusted_data->module();
          // Verify that the suspender's and handler's canonical tag signatures
          // match. WasmTagObject::canonical_type_index, WasmTagObject::tag_,
          // and tags_table live in the sandbox and could be corrupted to match
          // a tag identity across conflicting signatures, causing type
          // confusion or OOB access on the raw off-heap arg_buffer. Both
          // modules are loaded from trusted-space WasmTrustedInstanceData,
          // outside the sandbox.
          SBXCHECK_EQ(caller_module->canonical_sig_id(
                          caller_module->tags[tag_index].sig_index),
                      target_module->canonical_sig_id(
                          target_module->tags[entry_tag_index].sig_index));
        }
        SetHandlerJumpBuffer(to, top_fp, target_fp, is_direct_wasm_frame, e,
                             kind);
        return {to, child, e->cont_sig};
      }
    }

    // Suspending past JS/C++ frames is disallowed, so stop after scanning the
    // central stack.
    if (to->jmpbuf()->is_on_central_stack) break;
    child = to;
    to = to->jmpbuf()->parent;
  }
  return {};
}

// Inline fast path for direct-parent, same-instance effect handler lookup.
// Avoids loading tags_table, WasmModule, or canonical_sig_id when the tag
// index and kind match directly, and scans past non-matching defined-tag
// entries (falling back to {FindWasmFXHandlerStackSlow} on kind-matching
// imported tags, slice end, cross-instance calls, or multi-stack walks). See
// docs/wasm/stack-switching.md for the sandbox invariants.
V8_INLINE bool TryFindWasmFXHandlerStackFast(wasm::StackMemory* from,
                                             Address fp, uintptr_t tag_index,
                                             wasm::SwitchKind kind,
                                             HandlerStackResult* out) {
  DCHECK_LT(tag_index, wasm::kV8MaxWasmImports + wasm::kV8MaxWasmTags);
  // {suspend} and {switch} trap inline on the central stack, so {from} is
  // always a secondary stack with a non-null parent.
  wasm::StackMemory* to = from->jmpbuf()->parent;
  const wasm::EffectHandlerEntry* entry = to->effect_handlers();
  if (V8_UNLIKELY(entry == nullptr)) {
    return false;
  }
  DCHECK_EQ(to->jmpbuf()->state, wasm::JumpBuffer::Inactive);
  Address top_fp = to->jmpbuf()->fp;
#if V8_TARGET_ARCH_X64
  // On x64, WasmFXResume is inlined directly into its WASM frame; rare
  // out-of-line resume_throw* frames (WASM_STACK_EXIT) fall back to slow path.
  constexpr bool kDirectWasmFrame = true;
  intptr_t top_marker = base::Memory<intptr_t>(
      top_fp + CommonFrameConstants::kContextOrFrameTypeOffset);
  if (V8_UNLIKELY(top_marker != StackFrame::TypeToMarker(StackFrame::WASM))) {
    return false;
  }
  Address target_fp = top_fp;
#else
  // On other architectures, Invariant 1 guarantees a non-null slice implies a
  // WASM_STACK_EXIT top frame whose caller is WASM.
  constexpr bool kDirectWasmFrame = false;
  DCHECK_EQ(base::Memory<intptr_t>(
                top_fp + CommonFrameConstants::kContextOrFrameTypeOffset),
            StackFrame::TypeToMarker(StackFrame::WASM_STACK_EXIT));
  Address target_fp =
      base::Memory<Address>(top_fp + CommonFrameConstants::kCallerFPOffset);
  DCHECK_EQ(base::Memory<intptr_t>(
                target_fp + CommonFrameConstants::kContextOrFrameTypeOffset),
            StackFrame::TypeToMarker(StackFrame::WASM));
#endif
  Address caller_fp = UnwrapCallerWasmFP(fp, kind);
  // Both slots hold full pointers to trusted-space WasmTrustedInstanceData
  // read from WASM frames on the machine stack (nothing here can allocate).
  // Equal pointers mean both frames share one tags_table and {entry} was
  // compiled for that instance's module.
  Address caller_instance_raw = base::Memory<Address>(
      caller_fp + WasmFrameConstants::kWasmInstanceDataOffset);
  Address target_instance_raw = base::Memory<Address>(
      target_fp + WasmFrameConstants::kWasmInstanceDataOffset);
  if (V8_UNLIKELY(caller_instance_raw != target_instance_raw)) {
    return false;
  }
  // Pairs with TSAN_RELEASE(this) in NativeModule::PublishCodeLocked.
  TSAN_ACQUIRE(
      TrustedCast<WasmTrustedInstanceData>(Tagged<Object>(caller_instance_raw))
          ->native_module());
#ifdef DEBUG
  Tagged<WasmTrustedInstanceData> trusted_data =
      TrustedCast<WasmTrustedInstanceData>(Tagged<Object>(caller_instance_raw));
  DCHECK_LT(tag_index, trusted_data->module()->tags.size());
#endif
  const bool is_switch = kind == wasm::SwitchKind::kSwitch;
  constexpr uint32_t kKindAndIndexMask =
      wasm::EffectHandlerTagIndex::IsSwitchField::kMask |
      wasm::EffectHandlerTagIndex::IndexField::kMask;
  const uint32_t expected_tag_and_kind =
      wasm::EffectHandlerTagIndex::IsSwitchField::encode(is_switch) |
      wasm::EffectHandlerTagIndex::IndexField::encode_unchecked(
          static_cast<uint32_t>(tag_index));
  for (const wasm::EffectHandlerEntry* e = entry;; ++e) {
    DCHECK_EQ(
        e->tag_and_kind.is_imported(),
        e->tag_and_kind.index() < trusted_data->module()->num_imported_tags);
    if ((e->tag_and_kind.raw_value() & kKindAndIndexMask) ==
        expected_tag_and_kind) {
      // Same instance + same tag index guarantees both tag identity and
      // canonical tag signature equality tautologically, so no tags_table,
      // WasmModule, or canonical_sig_id loads are needed.
      SetHandlerJumpBuffer(to, top_fp, target_fp, kDirectWasmFrame, e, kind);
      *out = {to, from, e->cont_sig};
      return true;
    }
    // Stop at the end of the slice or any imported tag of the requested kind
    // with a different index (which might alias {tag_index} and must be checked
    // via tags_table in the slow path; a different-kind entry can never match
    // regardless of tag aliasing). Skipping non-matching defined tags is an
    // optimization (fresh WasmExceptionTag in InstanceBuilder::InitializeTags)
    // that remains sandbox-safe even under in-sandbox tag aliasing: it can only
    // miss a handler (outer checked handler or trap), never select a mistyped
    // one.
    constexpr uint32_t kStopFastScanMask =
        wasm::EffectHandlerTagIndex::IsLastField::kMask |
        wasm::EffectHandlerTagIndex::IsImportedField::kMask;
    if (V8_UNLIKELY((e->tag_and_kind.raw_value() & kStopFastScanMask) != 0)) {
      if (e->tag_and_kind.is_last() ||
          e->tag_and_kind.is_switch() == is_switch) {
        return false;
      }
    }
  }
}

V8_INLINE bool find_wasmfx_handler_stack(wasm::StackMemory* from, Address fp,
                                         uintptr_t tag_index,
                                         wasm::SwitchKind kind,
                                         HandlerStackResult* out) {
  if (V8_LIKELY(
          TryFindWasmFXHandlerStackFast(from, fp, tag_index, kind, out))) {
    return true;
  }
  *out = FindWasmFXHandlerStackSlow(from, fp, tag_index, kind);
  return out->handler != nullptr;
}
}  // namespace

// Note: x64 frameless WasmFXSuspend calls this with SetIsolateDataSlots::kNo,
// so this function (and find_wasmfx_handler_stack) must not GC, throw, or
// iterate frames.
Address suspend_wasmfx_stack(Isolate* isolate, Address sp, Address fp,
                             Address pc, uintptr_t tag_index, Address cont_raw,
                             Address arg_buffer) {
  DisallowGarbageCollection no_gc;
  Tagged<Object> cont_obj(cont_raw);
  auto cont = Cast<WasmContinuationObject>(cont_obj);
  wasm::StackMemory* from = isolate->isolate_data()->active_stack();
  // The {stack_obj} field was already initialized by the generated code.
  DCHECK(!from->stack_obj().is_null());
  DCHECK_EQ(cont->stack_obj(), from->stack_obj());
  HandlerStackResult result;
  if (V8_UNLIKELY(!find_wasmfx_handler_stack(
          from, fp, tag_index, wasm::SwitchKind::kOnSuspend, &result))) {
    return kNullAddress;
  }
  wasm::StackMemory* to = result.handler;

  DCHECK(from->Contains(arg_buffer));
  DCHECK_EQ(from->num_bound_args(), 0);
  DCHECK(from->param_types().empty());
  from->set_arg_buffer(arg_buffer);
  from->set_current_continuation(cont);
  from->set_signature_id(result.cont_sig);
  isolate->isolate_data()->set_wasmfx_arg_buffer(arg_buffer);

  if (v8_flags.trace_wasm_stack_switching) {
    PrintF("Switch from stack %d to %d (suspend)\n", from->id(), to->id());
  }
  SuspendStack(isolate, from, to, sp, fp, pc, result.handler_child);
  return reinterpret_cast<Address>(to);
}

Address switch_wasmfx_stack(Isolate* isolate, Address sp, Address fp,
                            Address pc, uintptr_t tag_index, Address cont_raw,
                            wasm::StackMemory* target_stack, Address arg_buffer,
                            const uint32_t sig_index) {
  Tagged<Object> cont_obj(cont_raw);
  auto cont = Cast<WasmContinuationObject>(cont_obj);
  wasm::StackMemory* from = isolate->isolate_data()->active_stack();

  // The {stack_obj} field was already initialized by the generated code.
  DCHECK(!from->stack_obj().is_null());
  DCHECK_EQ(cont->stack_obj(), from->stack_obj());
  HandlerStackResult result;
  if (V8_UNLIKELY(!find_wasmfx_handler_stack(
          from, fp, tag_index, wasm::SwitchKind::kSwitch, &result))) {
    return kNullAddress;
  }
  wasm::StackMemory* parent = result.handler;

  if (v8_flags.trace_wasm_stack_switching) {
    PrintF("Switch from stack %d to %d, parent %d\n", from->id(),
           target_stack->id(), parent->id());
  }

  target_stack->set_current_continuation({});
  target_stack->clear_bound_args();

  DCHECK_EQ(from->num_bound_args(), 0);
  DCHECK(from->param_types().empty());
  from->set_arg_buffer(arg_buffer);
  from->set_current_continuation(cont);
  from->set_signature_id(CanonicalTypeIndex{sig_index});
  // {parent}'s top frame (WASM for inlined resume, or WASM_STACK_EXIT) stays in
  // place and now delimits {target_stack}, so {parent->effect_handlers()} is
  // intentionally preserved.
  wasm::SwitchStacksForWasmFXSwitch(isolate, from, parent, result.handler_child,
                                    target_stack, sp, fp, pc);
  // Both {from} and {target_stack} are secondary stacks, so Windows TEB bounds
  // already reflect a secondary stack and the saved central-stack limit is
  // unchanged; updating bounds directly to {target_stack} suffices.
  target_stack->SetCurrentThreadStackBounds();
  return reinterpret_cast<Address>(target_stack);
}

void return_stack(Isolate* isolate, wasm::StackMemory* to) {
  // The active stack was already updated by the builtin.
  wasm::StackMemory* from = isolate->isolate_data()->active_stack();
  if (v8_flags.trace_wasm_stack_switching) {
    PrintF("Switch from stack %d to %d (return)\n", from->id(), to->id());
  }
  ReturnStack(isolate, from, to);
  isolate->RetireWasmStack(from);
}

void return_jspi_stack(Isolate* isolate, wasm::StackMemory* to) {
  Tagged<WasmSuspenderObject> suspender =
      isolate->isolate_data()->active_suspender();
  DCHECK_NULL(suspender->stack());
  suspender->parent()->set_stack(nullptr);
  return_stack(isolate, to);
}

void return_wasmfx_stack(Isolate* isolate, wasm::StackMemory* to) {
  return_stack(isolate, to);
}

void retire_stack(Isolate* isolate, wasm::StackMemory* stack) {
  isolate->RetireWasmStack(stack);
}

void cont_bind(Address cont_raw, wasm::StackMemory* stack, int num_args,
               uint32_t new_sig) {
  auto cont = Cast<WasmContinuationObject>(Tagged<Object>(cont_raw));
  if (num_args > 0 && stack->param_types().empty()) {
    const CanonicalSig* orig_sig =
        GetTypeCanonicalizer()->LookupFunctionSignature(stack->signature_id());
    stack->set_param_types(orig_sig->parameters());
  }
  stack->bind_arguments(num_args);
  stack->set_signature_id(CanonicalTypeIndex{new_sig});
  stack->set_current_continuation(cont);
  stack->set_contains_only_old_pointers(false);
}

intptr_t switch_to_the_central_stack(Isolate* isolate, uintptr_t current_sp) {
  ThreadLocalTop* thread_local_top = isolate->thread_local_top();
  StackGuard* stack_guard = isolate->stack_guard();

  stack_guard->SetStackLimitForStackSwitching(
      thread_local_top->central_stack_limit_);
  wasm::StackMemory::RestoreCentralStackBounds();

  thread_local_top->is_on_central_stack_flag_ = true;

  auto counter = isolate->wasm_switch_to_the_central_stack_counter();
  isolate->set_wasm_switch_to_the_central_stack_counter(counter + 1);

  DCHECK_NE(thread_local_top->central_stack_sp_, kNullAddress);
  return thread_local_top->central_stack_sp_;
}

void switch_from_the_central_stack(Isolate* isolate) {
  ThreadLocalTop* thread_local_top = isolate->thread_local_top();
  wasm::StackMemory* active_stack = isolate->isolate_data()->active_stack();
  CHECK_NE(thread_local_top->c_entry_fp_, 0);

  auto secondary_stack_limit =
      reinterpret_cast<uintptr_t>(active_stack->jslimit());
  thread_local_top->is_on_central_stack_flag_ = false;

  StackGuard* stack_guard = isolate->stack_guard();
  stack_guard->SetStackLimitForStackSwitching(secondary_stack_limit);
  active_stack->SwitchStackBoundsFromCentral();
}

intptr_t switch_to_the_central_stack_for_js(Isolate* isolate, Address fp) {
  ThreadLocalTop* thread_local_top = isolate->thread_local_top();
  StackGuard* stack_guard = isolate->stack_guard();
  wasm::StackMemory* stack = isolate->isolate_data()->active_stack();
  Address central_stack_sp = thread_local_top->central_stack_sp_;
  DCHECK_NE(central_stack_sp, kNullAddress);
  stack->set_stack_switch_info(fp, central_stack_sp);
  stack_guard->SetStackLimitForStackSwitching(
      thread_local_top->central_stack_limit_);
  wasm::StackMemory::RestoreCentralStackBounds();
  thread_local_top->is_on_central_stack_flag_ = true;
  return central_stack_sp;
}

void switch_from_the_central_stack_for_js(Isolate* isolate) {
  // The stack only contains wasm frames after this JS call.
  wasm::StackMemory* stack = isolate->isolate_data()->active_stack();
  stack->clear_stack_switch_info();
  ThreadLocalTop* thread_local_top = isolate->thread_local_top();
  thread_local_top->is_on_central_stack_flag_ = false;
  StackGuard* stack_guard = isolate->stack_guard();
  stack_guard->SetStackLimitForStackSwitching(
      reinterpret_cast<uintptr_t>(stack->jslimit()));
  stack->SwitchStackBoundsFromCentral();
}

// frame_size includes param slots area, return values and frame size.
Address grow_stack(Isolate* isolate, void* current_sp, size_t frame_size,
                   size_t gap, Address current_fp,
                   size_t parameter_slots_size) {
  if (isolate->IsOnCentralStack()) {
    // Should not grow the central stack.
    return 0;
  }
  // Check if this is a real stack overflow.
  StackLimitCheck check(isolate);
  if (check.WasmGrowableStackHasOverflowed(gap)) {
    wasm::StackMemory* active_stack = isolate->isolate_data()->active_stack();
    DCHECK(active_stack->IsActive());
    // Grow by at least the new frame size plus the stack limit margin.
    size_t min =
        gap + frame_size + StackMemory::JSGrowableStackLimitMarginKB() * KB;
    Address relocated_fp = current_fp + parameter_slots_size;
    if (!active_stack->Grow(relocated_fp, min)) {
      return 0;
    }

    Address new_sp = active_stack->base() - frame_size;
    size_t sp_to_fp = current_fp - reinterpret_cast<Address>(current_sp);
    size_t copy_size = sp_to_fp + CommonFrameConstants::kFixedFrameSizeAboveFp +
                       parameter_slots_size;
    // Here we assume stack values don't refer other moved stack slots.
    // A stack grow event happens right in the beginning of the function
    // call so moved slots contain only incoming params and frame header.
    // So, it is reasonable to assume no self references.
    std::memcpy(reinterpret_cast<void*>(new_sp), current_sp, copy_size);

    Address new_fp = new_sp + sp_to_fp;
    Address new_pc_address = new_fp + CommonFrameConstants::kCallerPCOffset;
    Address trampoline_entry =
        Builtins::EntryOf(Builtin::kWasmReturnFromSegment, isolate);
    Address signed_trampoline = PointerAuthentication::SignAndCheckPC(
        isolate, trampoline_entry, new_pc_address + kSystemPointerSize);
    WriteUnalignedValue<Address>(new_pc_address, signed_trampoline);

    // Relocate the partial frame linkage on the parent stack to just below the
    // return slots. This facilitates the return from the stack shrinking
    // trampoline: it can assume that the only thing it has to manage is the
    // region allocated for return slots. The original parameters were copied to
    // the new stack segment during this stack growth.
    if (parameter_slots_size > 0) {
      Address old_pc_address =
          current_fp + CommonFrameConstants::kCallerPCOffset;
      Address new_parent_pc_address =
          relocated_fp + CommonFrameConstants::kCallerPCOffset;
      Address caller_pc = *reinterpret_cast<Address*>(old_pc_address);
      Address caller_fp = *reinterpret_cast<Address*>(
          current_fp + CommonFrameConstants::kCallerFPOffset);
      Address signed_caller_pc = PointerAuthentication::MoveSignedPC(
          isolate, caller_pc, new_parent_pc_address + kSystemPointerSize,
          old_pc_address + kSystemPointerSize);
      WriteUnalignedValue<Address>(new_parent_pc_address, signed_caller_pc);
      WriteUnalignedValue<Address>(
          relocated_fp + CommonFrameConstants::kCallerFPOffset, caller_fp);
    }

    isolate->stack_guard()->SetStackLimitForStackSwitching(
        reinterpret_cast<uintptr_t>(active_stack->jslimit()));
    return new_sp;
  }

  return 0;
}
// Drop top-most segment in the stack.
Address shrink_stack(Isolate* isolate, void* current_sp) {
  CHECK(!isolate->IsOnCentralStack());
  wasm::StackMemory* active_stack = isolate->isolate_data()->active_stack();
  CHECK_NE(active_stack->parent_frame_fp(), 0);
  DCHECK(active_stack->IsActive());
  Address current_sp_addr = reinterpret_cast<Address>(current_sp);
  Address active_segment_base = active_stack->base();
  DCHECK_GE(active_segment_base, current_sp_addr);
  size_t slots_size = active_segment_base - current_sp_addr;

  // The parent_frame is the partially constructed frame in the parent segment
  // that originated the stack growth, relocated to just below the return slots.
  Address parent_frame_fp = active_stack->Shrink();

  // Return slots on the parent stack are at a fixed offset above
  // parent_frame_fp.
  Address dest = parent_frame_fp + CommonFrameConstants::kFixedFrameSizeAboveFp;
  if (slots_size > 0) {
    std::memcpy(reinterpret_cast<void*>(dest), current_sp, slots_size);
  }

  isolate->stack_guard()->SetStackLimitForStackSwitching(
      reinterpret_cast<uintptr_t>(active_stack->jslimit()));
  return parent_frame_fp;
}

}  // namespace v8::internal::wasm
