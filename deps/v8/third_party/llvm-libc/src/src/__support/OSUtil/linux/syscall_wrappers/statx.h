//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// ErrorOr-returning syscall wrapper for statx.
///
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIBC_SRC___SUPPORT_OSUTIL_SYSCALL_WRAPPERS_STATX_H
#define LLVM_LIBC_SRC___SUPPORT_OSUTIL_SYSCALL_WRAPPERS_STATX_H

#include "src/__support/OSUtil/linux/syscall.h" // syscall_checked
#include "src/__support/common.h"
#include "src/__support/error_or.h"
#include "src/__support/macros/config.h"
#include <sys/syscall.h> // For syscall numbers

namespace LIBC_NAMESPACE_DECL {
namespace linux_syscalls {

LIBC_INLINE ErrorOr<int> statx(int dirfd, const char *path, int flags,
                               unsigned int mask, void *statxbuf) {
  // The statx sanitizer syscall hooks were added in LLVM 24; guard their use
  // so builds with older supported compilers (Clang 11+ / GCC 12.2+) whose
  // <sanitizer/linux_syscall_hooks.h> lacks them still compile.
#ifdef __sanitizer_syscall_pre_statx
  LIBC_SANITIZER_SYSCALL_PRE(statx, dirfd, path, flags, mask, statxbuf);
#endif
  auto syscall_ret =
      syscall_checked<int>(SYS_statx, dirfd, path, flags, mask, statxbuf);
#ifdef __sanitizer_syscall_post_statx
  LIBC_SANITIZER_SYSCALL_POST(statx, syscall_result_to_long(syscall_ret), dirfd,
                              path, flags, mask, statxbuf);
#endif
  return syscall_ret;
}

} // namespace linux_syscalls
} // namespace LIBC_NAMESPACE_DECL

#endif // LLVM_LIBC_SRC___SUPPORT_OSUTIL_SYSCALL_WRAPPERS_STATX_H
