//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Infinity and NaN floating-point converter for printf.
///
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIBC_SRC___SUPPORT_PRINTF_CORE_FLOAT_INF_NAN_CONVERTER_H
#define LLVM_LIBC_SRC___SUPPORT_PRINTF_CORE_FLOAT_INF_NAN_CONVERTER_H

#include "src/__support/CPP/type_traits.h"
#include "src/__support/FPUtil/FPBits.h"
#include "src/__support/ctype_utils.h"
#include "src/__support/macros/config.h"
#include "src/__support/printf_core/converter_utils.h"
#include "src/__support/printf_core/core_structs.h"
#include "src/__support/printf_core/writer.h"

#if !defined(LIBC_COPT_PRINTF_DISABLE_WIDE)
#include "src/__support/wctype_utils.h"
#endif // !LIBC_COPT_PRINTF_DISABLE_WIDE

#include <inttypes.h>
#include <stddef.h>

namespace LIBC_NAMESPACE_DECL {
namespace printf_core {

struct InfNanFPBitsProperties {
  bool is_negative;
  bool is_inf;
};

template <OverflowMode mode, typename CharT>
LIBC_INLINE int convert_inf_nan(Writer<mode, CharT> *writer,
                                InfNanFPBitsProperties fp_bits_properties,
                                const FormatSection<CharT> &to_conv) {
  // All of the letters will be defined relative to variable a, which will be
  // the appropriate case based on the case of the conversion.
  CharT sign_char = 0;

  if (fp_bits_properties.is_negative)
    sign_char = CharT{'-'};
  else if ((to_conv.flags & FormatFlags::FORCE_SIGN) == FormatFlags::FORCE_SIGN)
    sign_char = CharT{'+'}; // FORCE_SIGN has precedence over
                            // SPACE_PREFIX
  else if ((to_conv.flags & FormatFlags::SPACE_PREFIX) ==
           FormatFlags::SPACE_PREFIX)
    sign_char = CharT{' '};

  // Both "inf" and "nan" are the same number of characters, being 3.
  int padding = to_conv.min_width - (sign_char > 0 ? 1 : 0) - 3;

  // The right justified pattern is (spaces), (sign), inf/nan
  // The left justified pattern is  (sign), inf/nan, (spaces)

  if (padding > 0 && ((to_conv.flags & FormatFlags::LEFT_JUSTIFIED) !=
                      FormatFlags::LEFT_JUSTIFIED))
    RET_IF_RESULT_NEGATIVE(writer->write(CharT{' '}, padding));

  if (sign_char)
    RET_IF_RESULT_NEGATIVE(writer->write(sign_char));
  if (fp_bits_properties.is_inf) { // inf
    if constexpr (cpp::is_same_v<CharT, char>) {
      RET_IF_RESULT_NEGATIVE(
          writer->write(internal::islower(to_conv.conv_name) ? "inf" : "INF"));
    } else {
#if defined(LIBC_COPT_PRINTF_DISABLE_WIDE)
      static_assert(false, "wchar_t not supported.");
#else  // LIBC_COPT_PRINTF_DISABLE_WIDE
      static_assert(cpp::is_same_v<CharT, wchar_t>);
      RET_IF_RESULT_NEGATIVE(writer->write(
          internal::islower(to_conv.conv_name) ? L"inf" : L"INF"));
#endif // LIBC_COPT_PRINTF_DISABLE_WIDE
    }
  } else { // nan
    if constexpr (cpp::is_same_v<CharT, char>) {
      RET_IF_RESULT_NEGATIVE(
          writer->write(internal::islower(to_conv.conv_name) ? "nan" : "NAN"));
    } else {
#if defined(LIBC_COPT_PRINTF_DISABLE_WIDE)
      static_assert(false, "wchar_t not supported.");
#else  // LIBC_COPT_PRINTF_DISABLE_WIDE
      static_assert(cpp::is_same_v<CharT, wchar_t>);
      RET_IF_RESULT_NEGATIVE(writer->write(
          internal::islower(to_conv.conv_name) ? L"nan" : L"NAN"));
#endif // LIBC_COPT_PRINTF_DISABLE_WIDE
    }
  }

  if (padding > 0 && ((to_conv.flags & FormatFlags::LEFT_JUSTIFIED) ==
                      FormatFlags::LEFT_JUSTIFIED))
    RET_IF_RESULT_NEGATIVE(writer->write(CharT{' '}, padding));

  return WRITE_OK;
}

} // namespace printf_core
} // namespace LIBC_NAMESPACE_DECL

#endif // LLVM_LIBC_SRC___SUPPORT_PRINTF_CORE_FLOAT_INF_NAN_CONVERTER_H
