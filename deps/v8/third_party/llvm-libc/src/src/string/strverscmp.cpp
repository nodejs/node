//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Implementation of strverscmp.
///
//===----------------------------------------------------------------------===//

#include "src/string/strverscmp.h"

#include "src/__support/common.h"
#include "src/__support/ctype_utils.h"
#include "src/__support/macros/attributes.h"
#include "src/__support/macros/config.h"
#include "src/__support/macros/null_check.h"

namespace LIBC_NAMESPACE_DECL {

namespace {

// The kind of digit sequence that the common prefix of the two strings ends
// in, if any.
enum class DigitRun {
  NONE,       // Not in a digit sequence.
  INTEGRAL,   // In a digit sequence that began with a nonzero digit.
  ZEROS,      // In a digit sequence consisting entirely of zeros so far.
  FRACTIONAL, // In a digit sequence that began with zero, then had nonzero.
};

LIBC_INLINE DigitRun next_run(DigitRun run, char c) {
  if (!internal::isdigit(c))
    return DigitRun::NONE;
  switch (run) {
  case DigitRun::NONE:
    return c == '0' ? DigitRun::ZEROS : DigitRun::INTEGRAL;
  case DigitRun::ZEROS:
    return c == '0' ? DigitRun::ZEROS : DigitRun::FRACTIONAL;
  case DigitRun::INTEGRAL:
  case DigitRun::FRACTIONAL:
    return run;
  }
  __builtin_unreachable();
}

// Compares two integral digit sequences that first differ at the start of
// s1 and s2: the longer one is greater, else the first differing digit decides.
LIBC_INLINE int compare_integral(const unsigned char *s1,
                                 const unsigned char *s2, int diff) {
  for (; internal::isdigit(static_cast<char>(*s1)); ++s1, ++s2) {
    if (!internal::isdigit(static_cast<char>(*s2)))
      return 1;
  }
  return internal::isdigit(static_cast<char>(*s2)) ? -1 : diff;
}

} // namespace

LLVM_LIBC_FUNCTION(int, strverscmp, (const char *s1, const char *s2)) {
  LIBC_CRASH_ON_NULLPTR(s1);
  LIBC_CRASH_ON_NULLPTR(s2);

  const unsigned char *p1 = reinterpret_cast<const unsigned char *>(s1);
  const unsigned char *p2 = reinterpret_cast<const unsigned char *>(s2);

  // Scan the common prefix, tracking what kind of digit sequence it ends in.
  DigitRun run = DigitRun::NONE;
  for (; *p1 == *p2; ++p1, ++p2) {
    if (*p1 == '\0')
      return 0;
    run = next_run(run, static_cast<char>(*p1));
  }

  const char c1 = static_cast<char>(*p1);
  const char c2 = static_cast<char>(*p2);
  const int diff = static_cast<int>(*p1) - static_cast<int>(*p2);
  const bool digit1 = internal::isdigit(c1);
  const bool digit2 = internal::isdigit(c2);

  switch (run) {
  case DigitRun::NONE:
    // Two numbers that both start here and have no leading zeros compare
    // numerically.  Anything else compares as bytes.
    if (digit1 && digit2 && c1 != '0' && c2 != '0')
      return compare_integral(p1, p2, diff);
    return diff;

  case DigitRun::INTEGRAL:
    // Within a number without leading zeros, a number that ends sooner is
    // smaller, and otherwise the longer number is greater.
    if (digit1 && digit2)
      return compare_integral(p1, p2, diff);
    if (digit1)
      return 1;
    if (digit2)
      return -1;
    return diff;

  case DigitRun::ZEROS:
    // After only leading zeros, more digits mean a smaller fraction, so a
    // digit sorts before anything else.
    if (digit1 && !digit2)
      return -1;
    if (digit2 && !digit1)
      return 1;
    return diff;

  case DigitRun::FRACTIONAL:
    // A fractional part compares as bytes.
    return diff;
  }
  __builtin_unreachable();
}

} // namespace LIBC_NAMESPACE_DECL
