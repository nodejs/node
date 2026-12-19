//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Implementation of inline_strstr.
///
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIBC_SRC_STRING_MEMORY_UTILS_INLINE_STRSTR_H
#define LLVM_LIBC_SRC_STRING_MEMORY_UTILS_INLINE_STRSTR_H

#include "src/__support/macros/attributes.h" // LIBC_INLINE
#include "src/__support/macros/config.h"     // LIBC_NAMESPACE_DECL
#include "src/string/memory_utils/inline_memmem.h"
#include "src/string/string_utils.h"

namespace LIBC_NAMESPACE_DECL {

// TODO: Avoid scanning the entire haystack upfront via string_length so early
// matches do not traverse the rest of the haystack.
template <typename Comp>
LIBC_INLINE constexpr char *
inline_strstr(const char *haystack, const char *needle, const Comp &comp) {
  if (*needle == '\0')
    return const_cast<char *>(haystack);
  void *result = inline_memmem(
      static_cast<const void *>(haystack), internal::string_length(haystack),
      static_cast<const void *>(needle), internal::string_length(needle), comp);
  return static_cast<char *>(result);
}

} // namespace LIBC_NAMESPACE_DECL

#endif // LLVM_LIBC_SRC_STRING_MEMORY_UTILS_INLINE_STRSTR_H
