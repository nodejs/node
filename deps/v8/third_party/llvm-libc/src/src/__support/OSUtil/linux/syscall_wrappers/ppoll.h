//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Syscall wrapper for ppoll.
///
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIBC_SRC___SUPPORT_OSUTIL_SYSCALL_WRAPPERS_PPOLL_H
#define LLVM_LIBC_SRC___SUPPORT_OSUTIL_SYSCALL_WRAPPERS_PPOLL_H

#include "hdr/errno_macros.h"
#include "hdr/signal_macros.h"
#include "hdr/types/nfds_t.h"
#include "hdr/types/sigset_t.h"
#include "hdr/types/struct_pollfd.h"
#include "hdr/types/struct_timespec.h"
#include "src/__support/OSUtil/linux/syscall.h" // syscall_checked
#include "src/__support/common.h"
#include "src/__support/error_or.h"
#include "src/__support/macros/config.h"
#include <sys/syscall.h>

namespace LIBC_NAMESPACE_DECL {
namespace linux_syscalls {

// Note: On Linux, the raw ppoll syscall modifies its timeout argument to
// return the remaining time if interrupted. Therefore, this wrapper accepts
// a mutable timespec pointer. The POSIX ppoll entrypoint is responsible for
// making a copy to prevent mutating the user's const timeout argument.
LIBC_INLINE ErrorOr<int> ppoll(struct pollfd *fds, nfds_t nfds,
                               struct timespec *__restrict tmo_p,
                               const sigset_t *__restrict sigmask) {
  // The kernel expects the signal mask size in bytes, not the number of
  // signals. NSIG is the signal count, so NSIG / 8 gives the byte size.
  const size_t SIGSETSIZE = NSIG / 8;

#if !defined(SYS_ppoll) && !defined(SYS_ppoll_time64)
#error "ppoll and ppoll_time64 syscalls not available."
#endif

  // Both syscalls can exist (e.g. arm32), so pick by timespec layout and fall
  // through to the next one when it does not match.
#if defined(SYS_ppoll_time64)
  if constexpr (sizeof(time_t) == sizeof(int64_t))
    return syscall_checked<int>(SYS_ppoll_time64, fds, nfds, tmo_p, sigmask,
                                SIGSETSIZE);
#endif
#if defined(SYS_ppoll)
  if constexpr (sizeof(time_t) == sizeof(long)) {
    LIBC_SANITIZER_SYSCALL_PRE(ppoll, fds, nfds, tmo_p, sigmask, SIGSETSIZE);
    auto syscall_ret =
        syscall_checked<int>(SYS_ppoll, fds, nfds, tmo_p, sigmask, SIGSETSIZE);
    LIBC_SANITIZER_SYSCALL_POST(ppoll, syscall_result_to_long(syscall_ret), fds,
                                nfds, tmo_p, sigmask, SIGSETSIZE);
    return syscall_ret;
  }
#endif
  // No syscall matches our timespec.
  return Error(ENOSYS);
}

} // namespace linux_syscalls
} // namespace LIBC_NAMESPACE_DECL

#endif // LLVM_LIBC_SRC___SUPPORT_OSUTIL_SYSCALL_WRAPPERS_PPOLL_H
