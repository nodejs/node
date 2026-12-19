//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Conversion between floating-point types.
///
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIBC_SRC___SUPPORT_FPUTIL_CAST_H
#define LLVM_LIBC_SRC___SUPPORT_FPUTIL_CAST_H

#include "hdr/fenv_macros.h"
#include "src/__support/CPP/algorithm.h"
#include "src/__support/CPP/type_traits.h"
#include "src/__support/FPUtil/FEnvImpl.h"
#include "src/__support/FPUtil/FPBits.h"
#include "src/__support/FPUtil/dyadic_float.h"
#include "src/__support/macros/attributes.h"
#include "src/__support/macros/config.h"
#include "src/__support/macros/optimization.h"
#include "src/__support/macros/properties/types.h"

namespace LIBC_NAMESPACE_DECL {
namespace fputil {

#if !defined(LIBC_MATH_HAS_NO_EXCEPT) &&                                       \
    !defined(LIBC_FPUTIL_HAS_DUMMY_FENV_IMPL)
namespace internal {

// Handle double-to-float conversion on [2^-127, 2^-126) for after-rounding
// tininess on before-rounding hardware. Kept non-inlined with volatile barriers
// so compilers do not if-convert the branch and speculatively execute
// static_cast<float>(x) (which would raise FE_UNDERFLOW when 24-bit rounding
// reaches 2^-126).
LIBC_COLD LIBC_NOINLINE LIBC_INLINE float
cast_double_to_float_after_rounding_boundary(double x) {
  volatile double vx = x;
  double x_scaled = vx * 0x1.0p+26;
  float res_scaled = static_cast<float>(x_scaled);
  // 0x1.0p-100f in float encoding (biased exponent 127 - 100 = 27).
  constexpr uint32_t SCALED_MIN_NORMAL_F = 0x0d80'0000U;
  if (FPBits<float>(res_scaled).abs().uintval() >= SCALED_MIN_NORMAL_F) {
    volatile float out = res_scaled * 0x1.0p-26f;
    return out;
  }
  volatile float out = static_cast<float>(vx);
  return out;
}

} // namespace internal
#endif // !LIBC_MATH_HAS_NO_EXCEPT && !LIBC_FPUTIL_HAS_DUMMY_FENV_IMPL

// TODO: Add optimization for known good targets with fast
// float to float16 conversion:
// https://github.com/llvm/llvm-project/issues/133517
template <typename OutType, typename InType,
          bool UnderflowAfterRounding = UNDERFLOW_AFTER_ROUNDING>
LIBC_INLINE constexpr cpp::enable_if_t<cpp::is_floating_point_v<OutType> &&
                                           cpp::is_floating_point_v<InType>,
                                       OutType>
cast(InType x) {
  // Casting to the same type is a no-op.
  if constexpr (cpp::is_same_v<InType, OutType>) {
    return x;
  } else if constexpr (cpp::is_same_v<OutType, bfloat16> ||
                       cpp::is_same_v<InType, bfloat16> ||
                       cpp::is_same_v<OutType, Float128> ||
                       cpp::is_same_v<InType, Float128> ||
                       cpp::is_same_v<OutType, Float80> ||
                       cpp::is_same_v<InType, Float80>
#if defined(LIBC_TYPES_HAS_FLOAT16) && !defined(__LIBC_USE_FLOAT16_CONVERSION)
                       || cpp::is_same_v<OutType, float16> ||
                       cpp::is_same_v<InType, float16>
#endif // LIBC_TYPES_HAS_FLOAT16 && !__LIBC_USE_FLOAT16_CONVERSION
  ) {
    using InFPBits = FPBits<InType>;
    using InStorageType = typename InFPBits::StorageType;
    using OutFPBits = FPBits<OutType>;
    using OutStorageType = typename OutFPBits::StorageType;

    InFPBits x_bits(x);

    if (x_bits.is_nan()) {
      if (x_bits.is_signaling_nan()) {
        raise_except_if_required(FE_INVALID);
        return OutFPBits::quiet_nan().get_val();
      }

      InStorageType x_mant = x_bits.get_mantissa();
      if constexpr (InFPBits::FRACTION_LEN > OutFPBits::FRACTION_LEN)
        x_mant >>= InFPBits::FRACTION_LEN - OutFPBits::FRACTION_LEN;
      return OutFPBits::quiet_nan(x_bits.sign(),
                                  static_cast<OutStorageType>(x_mant))
          .get_val();
    }

    if (x_bits.is_inf())
      return OutFPBits::inf(x_bits.sign()).get_val();

    constexpr size_t MAX_FRACTION_LEN =
        cpp::max(OutFPBits::FRACTION_LEN, InFPBits::FRACTION_LEN);
    DyadicFloat<cpp::bit_ceil(MAX_FRACTION_LEN)> xd(x);
    return xd.template as<OutType, /*ShouldSignalExceptions=*/true,
                          UnderflowAfterRounding>();
#if !defined(LIBC_MATH_HAS_NO_EXCEPT) &&                                       \
    !defined(LIBC_FPUTIL_HAS_DUMMY_FENV_IMPL)
  } else if constexpr (cpp::is_same_v<OutType, float> &&
                       cpp::is_same_v<InType, double> &&
                       (UnderflowAfterRounding !=
                        TARGET_CPU_UNDERFLOW_AFTER_ROUNDING)) {
    if (cpp::is_constant_evaluated())
      return static_cast<float>(x);

    // Float min_normal = 2^-126 in double encoding (0x3810'0000'0000'0000).
    constexpr uint64_t FLOAT_MIN_NORMAL_D = 0x3810'0000'0000'0000ULL;
    uint64_t x_abs = FPBits<double>(x).abs().uintval();

    if constexpr (!UnderflowAfterRounding &&
                  TARGET_CPU_UNDERFLOW_AFTER_ROUNDING) {
      float res = static_cast<float>(x);
      if (LIBC_UNLIKELY(x_abs < FLOAT_MIN_NORMAL_D)) {
        if (static_cast<double>(res) != x)
          raise_underflow_except_if_required<float>();
      }
      return res;
    } else {
      // UnderflowAfterRounding && !TARGET_CPU_UNDERFLOW_AFTER_ROUNDING:
      // On [2^-127, 2^-126), check if 24-bit unbounded rounding reaches 2^-126.
      // 2^-127 in double encoding (0x3800'0000'0000'0000).
      constexpr uint64_t FLOAT_HALF_MIN_NORMAL_D = 0x3800'0000'0000'0000ULL;
      if (LIBC_UNLIKELY(x_abs >= FLOAT_HALF_MIN_NORMAL_D &&
                        x_abs < FLOAT_MIN_NORMAL_D)) {
        return internal::cast_double_to_float_after_rounding_boundary(x);
      }
      return static_cast<float>(x);
    }
#endif // !LIBC_MATH_HAS_NO_EXCEPT && !LIBC_FPUTIL_HAS_DUMMY_FENV_IMPL
  } else {
    return static_cast<OutType>(x);
  }
}

} // namespace fputil
} // namespace LIBC_NAMESPACE_DECL

#endif // LLVM_LIBC_SRC___SUPPORT_FPUTIL_CAST_H
