//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Implementation of strcasestr.
///
//===----------------------------------------------------------------------===//

#include "src/string/strcasestr.h"

#include "src/__support/common.h"
#include "src/__support/ctype_utils.h"
#include "src/__support/macros/config.h"
#include "src/__support/macros/null_check.h"
#include "src/string/memory_utils/inline_strstr.h"

namespace LIBC_NAMESPACE_DECL {

LLVM_LIBC_FUNCTION(char *, strcasestr,
                   (const char *haystack, const char *needle)) {
  constexpr auto CASE_CMP = [](char lhs, char rhs) -> int {
    return static_cast<int>(internal::tolower(lhs)) -
           static_cast<int>(internal::tolower(rhs));
  };

  LIBC_CRASH_ON_NULLPTR(haystack);
  LIBC_CRASH_ON_NULLPTR(needle);
  return inline_strstr(haystack, needle, CASE_CMP);
}

} // namespace LIBC_NAMESPACE_DECL
