//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Implementation of memccpy.
///
//===----------------------------------------------------------------------===//

#include "src/string/memccpy.h"

#include "src/__support/common.h"
#include "src/__support/macros/config.h"
#include "src/__support/macros/null_check.h"
#include "src/string/memory_utils/inline_memcpy.h"
#include "src/string/string_utils.h"
#include <stddef.h> // For size_t.

namespace LIBC_NAMESPACE_DECL {

LLVM_LIBC_FUNCTION(void *, memccpy,
                   (void *__restrict dest, const void *__restrict src, int c,
                    size_t count)) {
  if (count) {
    LIBC_CRASH_ON_NULLPTR(dest);
    LIBC_CRASH_ON_NULLPTR(src);
  }
  unsigned char end = static_cast<unsigned char>(c);
  const unsigned char *uc_src = static_cast<const unsigned char *>(src);
  unsigned char *uc_dest = static_cast<unsigned char *>(dest);
  const unsigned char *pos = static_cast<const unsigned char *>(
      internal::find_first_character(uc_src, end, count));
  size_t copy_len =
      pos != nullptr ? static_cast<size_t>(pos - uc_src) + 1 : count;
  inline_memcpy(dest, src, copy_len);
  return pos != nullptr ? uc_dest + copy_len : nullptr;
}

} // namespace LIBC_NAMESPACE_DECL
