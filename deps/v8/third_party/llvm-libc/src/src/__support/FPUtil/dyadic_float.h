//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Arbitrary-precision binary floating-point type DyadicFloat<Bits>.
///
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIBC_SRC___SUPPORT_FPUTIL_DYADIC_FLOAT_H
#define LLVM_LIBC_SRC___SUPPORT_FPUTIL_DYADIC_FLOAT_H

#include "hdr/errno_macros.h"
#include "hdr/fenv_macros.h"
#include "src/__support/CPP/type_traits.h"
#include "src/__support/FPUtil/FEnvImpl.h"
#include "src/__support/FPUtil/FPBits.h"
#include "src/__support/FPUtil/multiply_add.h"
#include "src/__support/FPUtil/rounding_mode.h"
#include "src/__support/big_int.h"
#include "src/__support/common.h"
#include "src/__support/macros/attributes.h"
#include "src/__support/macros/config.h"
#include "src/__support/macros/optimization.h" // LIBC_UNLIKELY
#include "src/__support/macros/properties/types.h"

namespace LIBC_NAMESPACE_DECL {
namespace fputil {

// Decide whether to round a UInt up, down or not at all at a given bit
// position, based on the current rounding mode. The assumption is that the
// caller is going to make the integer `value >> rshift`, and then might need
// to round it up by 1 depending on the value of the bits shifted off the
// bottom.
//
// `logical_sign` causes the behavior of FE_DOWNWARD and FE_UPWARD to
// be reversed, which is what you'd want if this is the mantissa of a
// negative floating-point number.
//
// Return value is +1 if the value should be rounded up; -1 if it should be
// rounded down; 0 if it's exact and needs no rounding.
template <size_t Bits>
LIBC_INLINE LIBC_CONSTEXPR_DEFAULT int
rounding_direction(const LIBC_NAMESPACE::UInt<Bits> &value, size_t rshift,
                   [[maybe_unused]] Sign logical_sign) {
  // logical_sign only affects FE_DOWNWARD and FE_UPWARD rounding modes. In the
  // case of LIBC_MATH_HAS_ASSUME_ROUND_NEAREST_ONLY being enabled, this option
  // is no-op

  if (rshift == 0 || (rshift < Bits && (value << (Bits - rshift)) == 0) ||
      (rshift >= Bits && value == 0))
    return 0; // exact

#ifdef LIBC_MATH_HAS_ASSUME_ROUND_NEAREST_ONLY
  if (rshift > 0 && rshift <= Bits && value.get_bit(rshift - 1)) {
    // We round up, unless the value is an exact halfway case and
    // the bit that will end up in the units place is 0, in which
    // case tie-break-to-even says round down.
    bool round_bit = rshift < Bits ? value.get_bit(rshift) : 0;
    return round_bit != 0 || (value << (Bits - rshift + 1)) != 0 ? +1 : -1;
  } else {
    return -1;
  }
#else  // !LIBC_MATH_HAS_ASSUME_ROUND_NEAREST_ONLY
  switch (quick_get_round()) {
  case FE_TONEAREST:
    if (rshift > 0 && rshift <= Bits && value.get_bit(rshift - 1)) {
      // We round up, unless the value is an exact halfway case and
      // the bit that will end up in the units place is 0, in which
      // case tie-break-to-even says round down.
      bool round_bit = rshift < Bits ? value.get_bit(rshift) : 0;
      return round_bit != 0 || (value << (Bits - rshift + 1)) != 0 ? +1 : -1;
    } else {
      return -1;
    }
  case FE_TOWARDZERO:
    return -1;
  case FE_DOWNWARD:
    return logical_sign.is_neg() ? +1 : -1;
  case FE_UPWARD:
    return logical_sign.is_pos() ? +1 : -1;
  default:
    __builtin_unreachable();
  }
#endif // LIBC_MATH_HAS_ASSUME_ROUND_NEAREST_ONLY
}

// A generic class to perform computations of high precision floating points.
// We store the value in dyadic format, including 3 fields:
//   sign    : boolean value - false means positive, true means negative
//   exponent: the exponent value of the least significant bit of the mantissa.
//   mantissa: unsigned integer of length `Bits`.
// So the real value that is stored is:
//   real value = (-1)^sign * 2^exponent * (mantissa as unsigned integer)
// The stored data is normal if for non-zero mantissa, the leading bit is 1.
// The outputs of the constructors and most functions will be normalized.
// To simplify and improve the efficiency, many functions will assume that the
// inputs are normal.
template <size_t Bits> struct DyadicFloat {
  using MantissaType = LIBC_NAMESPACE::UInt<Bits>;

  Sign sign = Sign::POS;
  int exponent = 0;
  MantissaType mantissa = MantissaType(0);

  LIBC_INLINE constexpr DyadicFloat() = default;

  template <typename T, cpp::enable_if_t<cpp::is_floating_point_v<T>, int> = 0>
  LIBC_INLINE LIBC_BIT_CAST_CONSTEXPR DyadicFloat(T x) {
    static_assert(FPBits<T>::FRACTION_LEN < Bits);
    FPBits<T> x_bits(x);
    sign = x_bits.sign();
    exponent = x_bits.get_explicit_exponent() - FPBits<T>::FRACTION_LEN;
    mantissa = MantissaType(x_bits.get_explicit_mantissa());
    normalize();
  }

  LIBC_INLINE constexpr DyadicFloat(Sign s, int e, const MantissaType &m)
      : sign(s), exponent(e), mantissa(m) {
    normalize();
  }

  // Normalizing the mantissa, bringing the leading 1 bit to the most
  // significant bit.
  LIBC_INLINE constexpr DyadicFloat &normalize() {
    if (!mantissa.is_zero()) {
      int shift_length = cpp::countl_zero(mantissa);
      exponent -= shift_length;
      mantissa <<= static_cast<size_t>(shift_length);
    }
    return *this;
  }

  // Used for aligning exponents.  Output might not be normalized.
  LIBC_INLINE constexpr DyadicFloat &shift_left(unsigned shift_length) {
    exponent -= static_cast<int>(shift_length);
    if (shift_length < Bits)
      mantissa <<= shift_length;
    else
      mantissa = MantissaType(0);
    return *this;
  }

  // Used for aligning exponents.  Output might not be normalized.
  LIBC_INLINE constexpr DyadicFloat &shift_right(unsigned shift_length) {
    exponent += static_cast<int>(shift_length);
    if (shift_length < Bits)
      mantissa >>= shift_length;
    else
      mantissa = MantissaType(0);
    return *this;
  }

  // Assume that it is already normalized.  Output the unbiased exponent.
  LIBC_INLINE constexpr int get_unbiased_exponent() const {
    return exponent + (Bits - 1);
  }

  // Produce a correctly rounded DyadicFloat from a too-large mantissa,
  // by shifting it down and rounding if necessary.
  template <size_t MantissaBits>
  LIBC_INLINE LIBC_CONSTEXPR_DEFAULT static DyadicFloat<Bits>
  round(Sign result_sign, int result_exponent,
        const LIBC_NAMESPACE::UInt<MantissaBits> &input_mantissa,
        size_t rshift) {
    MantissaType result_mantissa(input_mantissa >> rshift);
    if (rounding_direction(input_mantissa, rshift, result_sign) > 0) {
      ++result_mantissa;
      if (result_mantissa == 0) {
        // Rounding up made the mantissa integer wrap round to 0,
        // carrying a bit off the top. So we've rounded up to the next
        // exponent.
        result_mantissa.set_bit(Bits - 1);
        ++result_exponent;
      }
    }
    return DyadicFloat(result_sign, result_exponent, result_mantissa);
  }

  // The integer core of generic_as().  The destination is named by FPType, so
  // it also covers formats with no usable native type (float16 without
  // _Float16).
  template <FPType DstType, bool ShouldSignalExceptions,
            bool UnderflowAfterRounding = UNDERFLOW_AFTER_ROUNDING>
  LIBC_INLINE LIBC_CONSTEXPR_DEFAULT typename FPRep<DstType>::StorageType
  generic_as_bits() const {
    using DstRep = FPRep<DstType>;
    using StorageType = typename DstRep::StorageType;
    // Native type used to pick the exception-raising specialization; formats
    // without one fall back to the generic version.
    using ExceptT = cpp::conditional_t<
        DstType == FPType::IEEE754_Binary32, float,
        cpp::conditional_t<DstType == FPType::IEEE754_Binary64, double, void>>;
    static_assert(DstRep::FRACTION_LEN < Bits);

    constexpr int EXTRA_FRACTION_LEN = Bits - 1 - DstRep::FRACTION_LEN;

    if (mantissa == 0)
      return DstRep::zero(sign).uintval();

    int unbiased_exp = get_unbiased_exponent();

    if (unbiased_exp + DstRep::EXP_BIAS >= DstRep::MAX_BIASED_EXPONENT) {
      if (!cpp::is_constant_evaluated()) {
#if !(defined(LIBC_MATH_HAS_NO_EXCEPT) &&                                      \
      defined(LIBC_MATH_HAS_ASSUME_ROUND_NEAREST_ONLY))
        if constexpr (ShouldSignalExceptions && internal::HAS_HW_FPU<ExceptT>) {
          set_errno_if_required(ERANGE);
          ExceptT r = internal::OVERFLOW_FACTOR<ExceptT> *
                      internal::OVERFLOW_VAL<ExceptT>[sign.is_neg()];
          return FPBits<ExceptT>(r).uintval();
        }
#endif
      }
      if constexpr (ShouldSignalExceptions) {
        set_errno_if_required(ERANGE);
        raise_overflow_except_if_required<ExceptT>();
      }

#ifdef LIBC_MATH_HAS_ASSUME_ROUND_NEAREST_ONLY
      return DstRep::inf(sign).uintval();
#else  // !LIBC_MATH_HAS_ASSUME_ROUND_NEAREST_ONLY
      switch (quick_get_round()) {
      case FE_TONEAREST:
        return DstRep::inf(sign).uintval();
      case FE_TOWARDZERO:
        return DstRep::max_normal(sign).uintval();
      case FE_DOWNWARD:
        if (sign.is_pos())
          return DstRep::max_normal(Sign::POS).uintval();
        return DstRep::inf(Sign::NEG).uintval();
      case FE_UPWARD:
        if (sign.is_neg())
          return DstRep::max_normal(Sign::NEG).uintval();
        return DstRep::inf(Sign::POS).uintval();
      default:
        __builtin_unreachable();
      }
#endif // LIBC_MATH_HAS_ASSUME_ROUND_NEAREST_ONLY
    }

    StorageType out_biased_exp = 0;
    StorageType out_mantissa = 0;
    bool round = false;
    bool half_round = false;
    bool sticky = false;
    bool underflow = false;

    if (unbiased_exp < -DstRep::EXP_BIAS - DstRep::FRACTION_LEN) {
      sticky = true;
      underflow = true;
    } else if (unbiased_exp == -DstRep::EXP_BIAS - DstRep::FRACTION_LEN) {
      round = true;
      underflow = true;
      MantissaType sticky_mask = (MantissaType(1) << (Bits - 1)) - 1;
      sticky = (mantissa & sticky_mask) != 0;
    } else {
      int extra_fraction_len = EXTRA_FRACTION_LEN;

      if (unbiased_exp < 1 - DstRep::EXP_BIAS) {
        underflow = true;
        extra_fraction_len += 1 - DstRep::EXP_BIAS - unbiased_exp;
      } else {
        out_biased_exp =
            static_cast<StorageType>(unbiased_exp + DstRep::EXP_BIAS);
      }

      if (extra_fraction_len > 0) {
        MantissaType round_mask = MantissaType(1) << (extra_fraction_len - 1);
        round = (mantissa & round_mask) != 0;
        half_round = (mantissa & (round_mask >> 1)) != 0;
        MantissaType sticky_mask = round_mask - 1;
        sticky = (mantissa & sticky_mask) != 0;
      }

      out_mantissa = static_cast<StorageType>(mantissa >> extra_fraction_len);
    }

    bool lsb = (out_mantissa & 1) != 0;

    DstRep result = DstRep::create_value(sign, out_biased_exp, out_mantissa);

    // Skip rounding-mode detection on exact conversions: quick_get_round()
    // performs inexact float arithmetic and would spuriously raise FE_INEXACT.
    if (round || sticky) {
#ifdef LIBC_MATH_HAS_ASSUME_ROUND_NEAREST_ONLY
      if (round && (lsb || sticky))
        result = result.next_toward_inf();
#else
      int rounding = quick_get_round();
      if ((rounding == FE_TONEAREST && round && (lsb || sticky)) ||
          (rounding == FE_DOWNWARD && sign.is_neg()) ||
          (rounding == FE_UPWARD && sign.is_pos()))
        result = result.next_toward_inf();
#endif // LIBC_MATH_HAS_ASSUME_ROUND_NEAREST_ONLY

      if constexpr (ShouldSignalExceptions) {
        if (result.is_inf()) {
          set_errno_if_required(ERANGE);
          raise_overflow_except_if_required<ExceptT>();
        } else {
          // When subnormal rounding carries up to min_normal, p-bit unbounded
          // rounding also reaches min_normal iff round == 1 and either
          // half_round == 1 (FE_TONEAREST) or sticky != 0 (away from zero).
          if constexpr (UnderflowAfterRounding) {
            if (underflow && result.is_normal()) {
#ifdef LIBC_MATH_HAS_ASSUME_ROUND_NEAREST_ONLY
              underflow = !(round && half_round);
#else
              bool next_bit = (rounding == FE_TONEAREST) ? half_round : sticky;
              underflow = !(round && next_bit);
#endif // LIBC_MATH_HAS_ASSUME_ROUND_NEAREST_ONLY
            }
          }
          if (underflow) {
            set_errno_if_required(ERANGE);
            raise_underflow_except_if_required<ExceptT>();
          } else {
            raise_except_if_required(FE_INEXACT);
          }
        }
      }
    }

    return result.uintval();
  }

  template <typename T, bool ShouldSignalExceptions,
            bool UnderflowAfterRounding = UNDERFLOW_AFTER_ROUNDING>
  LIBC_INLINE LIBC_CONSTEXPR_DEFAULT cpp::enable_if_t<
      cpp::is_floating_point_v<T> && (FPBits<T>::FRACTION_LEN < Bits), T>
  generic_as() const {
    return FPBits<T>(generic_as_bits<get_fp_type<T>(), ShouldSignalExceptions,
                                     UnderflowAfterRounding>())
        .get_val();
  }

  template <typename T, bool ShouldSignalExceptions = true,
            bool UnderflowAfterRounding = UNDERFLOW_AFTER_ROUNDING,
            typename = cpp::enable_if_t<cpp::is_floating_point_v<T> &&
                                            (FPBits<T>::FRACTION_LEN < Bits),
                                        void>>
  LIBC_INLINE LIBC_CONSTEXPR_DEFAULT T fast_as() const {
    if (LIBC_UNLIKELY(mantissa.is_zero()))
      return FPBits<T>::zero(sign).get_val();

    // Assume that it is normalized, and output is also normal.
    constexpr uint32_t PRECISION = FPBits<T>::FRACTION_LEN + 1;
    using output_bits_t = typename FPBits<T>::StorageType;
    constexpr output_bits_t IMPLICIT_MASK =
        FPBits<T>::SIG_MASK - FPBits<T>::FRACTION_MASK;

    int exp_hi = exponent + static_cast<int>((Bits - 1) + FPBits<T>::EXP_BIAS);

    if (LIBC_UNLIKELY(exp_hi > 2 * FPBits<T>::EXP_BIAS)) {
      // Results overflow.
      if (cpp::is_constant_evaluated())
        return FPBits<T>::inf(sign).get_val();

      if constexpr (ShouldSignalExceptions)
        set_errno_if_required(ERANGE);

#if defined(LIBC_MATH_HAS_NO_EXCEPT) &&                                        \
    defined(LIBC_MATH_HAS_ASSUME_ROUND_NEAREST_ONLY)
      return FPBits<T>::inf(sign).get_val();
#else
      if constexpr (ShouldSignalExceptions && internal::HAS_HW_FPU<T>) {
        return internal::OVERFLOW_FACTOR<T> *
               internal::OVERFLOW_VAL<T>[sign.is_neg()];
      } else {
        if constexpr (ShouldSignalExceptions)
          raise_overflow_except_if_required<T>();
#ifndef LIBC_MATH_HAS_ASSUME_ROUND_NEAREST_ONLY
        int rounding = quick_get_round();
        if (rounding == FE_TOWARDZERO ||
            (rounding == FE_DOWNWARD && sign.is_pos()) ||
            (rounding == FE_UPWARD && sign.is_neg()))
          return FPBits<T>::max_normal(sign).get_val();
#endif // !LIBC_MATH_HAS_ASSUME_ROUND_NEAREST_ONLY
        return FPBits<T>::inf(sign).get_val();
      }
#endif
    }

    bool denorm = false;
    uint32_t shift = Bits - PRECISION;
    if (LIBC_UNLIKELY(exp_hi <= 0)) {
      // Output is denormal.
      denorm = true;
      shift = (Bits - PRECISION) + static_cast<uint32_t>(1 - exp_hi);

      exp_hi = FPBits<T>::EXP_BIAS;
    }

    int exp_lo = exp_hi - static_cast<int>(PRECISION) - 1;

    MantissaType m_hi =
        shift >= MantissaType::BITS ? MantissaType(0) : mantissa >> shift;

    T d_hi = FPBits<T>::create_value(
                 sign, static_cast<output_bits_t>(exp_hi),
                 (static_cast<output_bits_t>(m_hi) & FPBits<T>::SIG_MASK) |
                     IMPLICIT_MASK)
                 .get_val();

    MantissaType round_mask =
        shift - 1 >= MantissaType::BITS ? 0 : MantissaType(1) << (shift - 1);
    MantissaType sticky_mask = round_mask - MantissaType(1);

    bool round_bit = !(mantissa & round_mask).is_zero();
    bool sticky_bit = !(mantissa & sticky_mask).is_zero();
    int round_and_sticky = int(round_bit) * 2 + int(sticky_bit);

    T d_lo{};

    if (LIBC_UNLIKELY(exp_lo <= 0)) {
      // d_lo is denormal, but the output is normal.
      int scale_up_exponent = 1 - exp_lo;
      T scale_up_factor =
          FPBits<T>::create_value(Sign::POS,
                                  static_cast<output_bits_t>(
                                      FPBits<T>::EXP_BIAS + scale_up_exponent),
                                  IMPLICIT_MASK)
              .get_val();
      T scale_down_factor =
          FPBits<T>::create_value(Sign::POS,
                                  static_cast<output_bits_t>(
                                      FPBits<T>::EXP_BIAS - scale_up_exponent),
                                  IMPLICIT_MASK)
              .get_val();

      d_lo = FPBits<T>::create_value(
                 sign, static_cast<output_bits_t>(exp_lo + scale_up_exponent),
                 IMPLICIT_MASK)
                 .get_val();

      return multiply_add(d_lo, T(round_and_sticky), d_hi * scale_up_factor) *
             scale_down_factor;
    }

    d_lo = FPBits<T>::create_value(sign, static_cast<output_bits_t>(exp_lo),
                                   IMPLICIT_MASK)
               .get_val();

    // Still correct without FMA instructions if `d_lo` is not underflow.
    T r = multiply_add(d_lo, T(round_and_sticky), d_hi);

    if (LIBC_UNLIKELY(denorm)) {
      // Exponent before rounding is in denormal range, simply clear the
      // exponent field.
      output_bits_t clear_exp = static_cast<output_bits_t>(
          output_bits_t(exp_hi) << FPBits<T>::SIG_LEN);
      output_bits_t r_bits = FPBits<T>(r).uintval() - clear_exp;

      if (!(r_bits & FPBits<T>::EXP_MASK)) {
        // Output is denormal after rounding, clear the implicit bit for
        // 80-bit long double.
        r_bits -= IMPLICIT_MASK;
      }

      if (ShouldSignalExceptions && round_and_sticky) {
        bool underflow = true;
        if constexpr (UnderflowAfterRounding) {
          if (r_bits & FPBits<T>::EXP_MASK) {
            bool half_round_bit = !(mantissa & (round_mask >> 1)).is_zero();
#ifdef LIBC_MATH_HAS_ASSUME_ROUND_NEAREST_ONLY
            underflow = !(round_bit && half_round_bit);
#else
            bool next_bit = (quick_get_round() == FE_TONEAREST) ? half_round_bit
                                                                : sticky_bit;
            underflow = !(round_bit && next_bit);
#endif // LIBC_MATH_HAS_ASSUME_ROUND_NEAREST_ONLY
          }
        }
        if (underflow) {
          set_errno_if_required(ERANGE);
          raise_underflow_except_if_required<T>();
        } else {
          raise_except_if_required(FE_INEXACT);
        }
      }

      return FPBits<T>(r_bits).get_val();
    }

    return r;
  }

  // Assume that it is already normalized.
  // Output is rounded correctly with respect to the current rounding mode.
  template <typename T, bool ShouldSignalExceptions = true,
            bool UnderflowAfterRounding = UNDERFLOW_AFTER_ROUNDING,
            typename = cpp::enable_if_t<cpp::is_floating_point_v<T> &&
                                            (FPBits<T>::FRACTION_LEN < Bits),
                                        void>>
  LIBC_INLINE LIBC_CONSTEXPR_DEFAULT T as() const {
    if constexpr (cpp::is_same_v<T, bfloat16> || cpp::is_same_v<T, Float128> ||
                  cpp::is_same_v<T, Float80>
#if defined(LIBC_TYPES_HAS_FLOAT16) && !defined(__LIBC_USE_FLOAT16_CONVERSION)
                  || cpp::is_same_v<T, float16>
#endif
#if defined(LIBC_TYPES_HAS_NATIVE_FLOAT128)
                  || cpp::is_same_v<T, float128>
#endif
    )
      return generic_as<T, ShouldSignalExceptions, UnderflowAfterRounding>();
    else
      return fast_as<T, ShouldSignalExceptions, UnderflowAfterRounding>();
  }

  template <typename T,
            typename = cpp::enable_if_t<cpp::is_floating_point_v<T> &&
                                            (FPBits<T>::FRACTION_LEN < Bits),
                                        void>>
  LIBC_INLINE explicit constexpr operator T() const {
    return as<T, /*ShouldSignalExceptions=*/true>();
  }

  LIBC_INLINE constexpr MantissaType as_mantissa_type() const {
    if (mantissa.is_zero())
      return 0;

    MantissaType new_mant = mantissa;
    if (exponent > 0) {
      new_mant <<= exponent;
    } else {
      // Cast the exponent to size_t before negating it, rather than after,
      // to avoid undefined behavior negating INT_MIN as an integer (although
      // exponents coming in to this function _shouldn't_ be that large). The
      // result should always end up as a positive size_t.
      size_t shift = -static_cast<size_t>(exponent);
      size_t limit = cpp::numeric_limits<MantissaType>::digits;
      if (shift >= limit)
        new_mant = 0;
      else
        new_mant >>= shift;
    }

    if (sign.is_neg()) {
      new_mant = (~new_mant) + 1;
    }

    return new_mant;
  }

  LIBC_INLINE LIBC_CONSTEXPR_DEFAULT MantissaType
  as_mantissa_type_rounded(int *round_dir_out = nullptr) const {
    int round_dir = 0;
    MantissaType new_mant;
    if (mantissa.is_zero()) {
      new_mant = 0;
    } else {
      new_mant = mantissa;
      if (exponent > 0) {
        new_mant <<= exponent;
      } else if (exponent < 0) {
        // Cast the exponent to size_t before negating it, rather than after,
        // to avoid undefined behavior negating INT_MIN as an integer
        // (although exponents coming in to this function _shouldn't_ be that
        // large). The result should always end up as a positive size_t.
        size_t shift = -static_cast<size_t>(exponent);
        if (shift >= Bits)
          new_mant = 0;
        else
          new_mant >>= shift;
        round_dir = rounding_direction(mantissa, shift, sign);
        if (round_dir > 0)
          ++new_mant;
      }

      if (sign.is_neg()) {
        new_mant = (~new_mant) + 1;
      }
    }

    if (round_dir_out)
      *round_dir_out = round_dir;

    return new_mant;
  }

  LIBC_INLINE constexpr DyadicFloat operator-() const {
    return DyadicFloat(sign.negate(), exponent, mantissa);
  }
};

// Quick add - Add 2 dyadic floats with rounding toward 0 and then normalize
// the output:
//   - Align the exponents so that:
//     new a.exponent = new b.exponent = max(a.exponent, b.exponent)
//   - Add or subtract the mantissas depending on the signs.
//   - Normalize the result.
// The absolute errors compared to the mathematical sum is bounded by:
//   | quick_add(a, b) - (a + b) | < MSB(a + b) * 2^(-Bits + 2),
// i.e., errors are up to 2 ULPs.
// Assume inputs are normalized (by constructors or other functions) so that
// we don't need to normalize the inputs again in this function.  If the
// inputs are not normalized, the results might lose precision significantly.
template <size_t Bits>
LIBC_INLINE constexpr DyadicFloat<Bits> quick_add(DyadicFloat<Bits> a,
                                                  DyadicFloat<Bits> b) {
  if (LIBC_UNLIKELY(a.mantissa.is_zero()))
    return b;
  if (LIBC_UNLIKELY(b.mantissa.is_zero()))
    return a;

  // Align exponents
  if (a.exponent > b.exponent)
    b.shift_right(static_cast<unsigned>(a.exponent - b.exponent));
  else if (b.exponent > a.exponent)
    a.shift_right(static_cast<unsigned>(b.exponent - a.exponent));

  DyadicFloat<Bits> result;

  if (a.sign == b.sign) {
    // Addition
    result.sign = a.sign;
    result.exponent = a.exponent;
    result.mantissa = a.mantissa;
    if (result.mantissa.add_overflow(b.mantissa)) {
      // Mantissa addition overflow.
      result.shift_right(1);
      result.mantissa.val[DyadicFloat<Bits>::MantissaType::WORD_COUNT - 1] |=
          (uint64_t(1) << 63);
    }
    // Result is already normalized.
    return result;
  }

  // Subtraction
  if (a.mantissa >= b.mantissa) {
    result.sign = a.sign;
    result.exponent = a.exponent;
    result.mantissa = a.mantissa - b.mantissa;
  } else {
    result.sign = b.sign;
    result.exponent = b.exponent;
    result.mantissa = b.mantissa - a.mantissa;
  }

  return result.normalize();
}

template <size_t Bits>
LIBC_INLINE constexpr DyadicFloat<Bits> quick_sub(DyadicFloat<Bits> a,
                                                  DyadicFloat<Bits> b) {
  return quick_add(a, -b);
}

// Quick Mul - Slightly less accurate but efficient multiplication of 2 dyadic
// floats with rounding toward 0 and then normalize the output:
//   result.exponent = a.exponent + b.exponent + Bits,
//   result.mantissa = quick_mul_hi(a.mantissa + b.mantissa)
//                   ~ (full product a.mantissa * b.mantissa) >> Bits.
// The errors compared to the mathematical product is bounded by:
//   2 * errors of quick_mul_hi = 2 * (UInt<Bits>::WORD_COUNT - 1) in ULPs.
// Assume inputs are normalized (by constructors or other functions) so that
// we don't need to normalize the inputs again in this function.  If the
// inputs are not normalized, the results might lose precision significantly.
template <size_t Bits>
LIBC_INLINE constexpr DyadicFloat<Bits> quick_mul(const DyadicFloat<Bits> &a,
                                                  const DyadicFloat<Bits> &b) {
  DyadicFloat<Bits> result;
  result.sign = (a.sign != b.sign) ? Sign::NEG : Sign::POS;
  result.exponent = a.exponent + b.exponent + static_cast<int>(Bits);

  if (!(a.mantissa.is_zero() || b.mantissa.is_zero())) {
    result.mantissa = a.mantissa.quick_mul_hi(b.mantissa);
    // Check the leading bit directly, should be faster than using clz in
    // normalize().
    if (result.mantissa.val[DyadicFloat<Bits>::MantissaType::WORD_COUNT - 1] >>
            (DyadicFloat<Bits>::MantissaType::WORD_SIZE - 1) ==
        0)
      result.shift_left(1);
  } else {
    result.mantissa = (typename DyadicFloat<Bits>::MantissaType)(0);
  }
  return result;
}

// Correctly rounded multiplication of 2 dyadic floats, assuming the
// exponent remains within range.
template <size_t Bits>
LIBC_INLINE constexpr DyadicFloat<Bits>
rounded_mul(const DyadicFloat<Bits> &a, const DyadicFloat<Bits> &b) {
  using DblMant = LIBC_NAMESPACE::UInt<(2 * Bits)>;
  Sign result_sign = (a.sign != b.sign) ? Sign::NEG : Sign::POS;
  int result_exponent = a.exponent + b.exponent + static_cast<int>(Bits);
  auto product = DblMant(a.mantissa) * DblMant(b.mantissa);
  // As in quick_mul(), renormalize by 1 bit manually rather than countl_zero
  if (product.get_bit(2 * Bits - 1) == 0) {
    product <<= 1;
    result_exponent -= 1;
  }

  return DyadicFloat<Bits>::round(result_sign, result_exponent, product, Bits);
}

// Approximate reciprocal - given a nonzero a, make a good approximation to
// 1/a. The method is Newton-Raphson iteration, based on quick_mul.
template <size_t Bits, typename = cpp::enable_if_t<(Bits >= 32)>>
LIBC_INLINE constexpr DyadicFloat<Bits>
approx_reciprocal(const DyadicFloat<Bits> &a) {
  // Given an approximation x to 1/a, a better one is x' = x(2-ax).
  //
  // You can derive this by using the Newton-Raphson formula with the function
  // f(x) = 1/x - a. But another way to see that it works is to say: suppose
  // that ax = 1-e for some small error e. Then ax' = ax(2-ax) = (1-e)(1+e) =
  // 1-e^2. So the error in x' is the square of the error in x, i.e. the
  // number of correct bits in x' is double the number in x.

  // An initial approximation to the reciprocal
  DyadicFloat<Bits> x(Sign::POS, -32 - a.exponent - int(Bits),
                      uint64_t(0xFFFFFFFFFFFFFFFF) /
                          static_cast<uint64_t>(a.mantissa >> (Bits - 32)));

  // The constant 2, which we'll need in every iteration
  DyadicFloat<Bits> two(Sign::POS, 1, 1);

  // We expect at least 31 correct bits from our 32-bit starting approximation
  size_t ok_bits = 31;

  // The number of good bits doubles in each iteration, except that rounding
  // errors introduce a little extra each time. Subtract a bit from our
  // accuracy assessment to account for that.
  while (ok_bits < Bits) {
    x = quick_mul(x, quick_sub(two, quick_mul(a, x)));
    ok_bits = 2 * ok_bits - 1;
  }

  return x;
}

// Correctly rounded division of 2 dyadic floats, assuming the
// exponent remains within range.
template <size_t Bits>
LIBC_INLINE constexpr DyadicFloat<Bits>
rounded_div(const DyadicFloat<Bits> &af, const DyadicFloat<Bits> &bf) {
  using DblMant = LIBC_NAMESPACE::UInt<(Bits * 2 + 64)>;

  // Make an approximation to the quotient as a * (1/b). Both the
  // multiplication and the reciprocal are a bit sloppy, which doesn't
  // matter, because we're going to correct for that below.
  auto qf = fputil::quick_mul(af, fputil::approx_reciprocal(bf));

  // Switch to BigInt and stop using quick_add and quick_mul: now
  // we're working in exact integers so as to get the true remainder.
  DblMant a = af.mantissa, b = bf.mantissa, q = qf.mantissa;
  q <<= 2; // leave room for a round bit, even if exponent decreases
  a <<= af.exponent - bf.exponent - qf.exponent + 2;
  DblMant qb = q * b;
  if (qb < a) {
    DblMant too_small = a - b;
    while (qb <= too_small) {
      qb += b;
      ++q;
    }
  } else {
    while (qb > a) {
      qb -= b;
      --q;
    }
  }

  DyadicFloat<(Bits * 2)> qbig(qf.sign, qf.exponent - 2, q);
  return DyadicFloat<Bits>::round(qbig.sign, qbig.exponent + Bits,
                                  qbig.mantissa, Bits);
}

// Simple polynomial approximation.
template <size_t Bits>
LIBC_INLINE constexpr DyadicFloat<Bits>
multiply_add(const DyadicFloat<Bits> &a, const DyadicFloat<Bits> &b,
             const DyadicFloat<Bits> &c) {
  return quick_add(c, quick_mul(a, b));
}

template <size_t Bits>
LIBC_INLINE constexpr DyadicFloat<Bits>
multiply_sub(const DyadicFloat<Bits> &a, const DyadicFloat<Bits> &b,
             const DyadicFloat<Bits> &c) {
  return quick_sub(quick_mul(a, b), c);
}

template <size_t Bits>
LIBC_INLINE constexpr DyadicFloat<Bits>
sub_multiply(const DyadicFloat<Bits> &a, const DyadicFloat<Bits> &b,
             const DyadicFloat<Bits> &c) {
  return quick_sub(a, quick_mul(b, c));
}

// Simple exponentiation implementation for printf. Only handles positive
// exponents, since division isn't implemented.
template <size_t Bits>
LIBC_INLINE constexpr DyadicFloat<Bits> pow_n(const DyadicFloat<Bits> &a,
                                              uint32_t power) {
  DyadicFloat<Bits> result = 1.0;
  DyadicFloat<Bits> cur_power = a;

  while (power > 0) {
    if ((power % 2) > 0) {
      result = quick_mul(result, cur_power);
    }
    power = power >> 1;
    cur_power = quick_mul(cur_power, cur_power);
  }
  return result;
}

template <size_t Bits>
LIBC_INLINE constexpr DyadicFloat<Bits> mul_pow_2(const DyadicFloat<Bits> &a,
                                                  int32_t pow_2) {
  DyadicFloat<Bits> result = a;
  result.exponent += pow_2;
  return result;
}

} // namespace fputil
} // namespace LIBC_NAMESPACE_DECL

#endif // LLVM_LIBC_SRC___SUPPORT_FPUTIL_DYADIC_FLOAT_H
