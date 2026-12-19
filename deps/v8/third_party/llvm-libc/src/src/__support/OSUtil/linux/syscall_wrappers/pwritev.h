//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIBC_SRC___SUPPORT_OSUTIL_SYSCALL_WRAPPERS_PWRITEV_H
#define LLVM_LIBC_SRC___SUPPORT_OSUTIL_SYSCALL_WRAPPERS_PWRITEV_H

#include "hdr/stdint_proxy.h"
#include "hdr/types/off_t.h"
#include "hdr/types/ssize_t.h"
#include "hdr/types/struct_iovec.h"
#include "src/__support/CPP/bit.h"
#include "src/__support/OSUtil/linux/syscall.h" // syscall_checked
#include "src/__support/common.h"
#include "src/__support/error_or.h"
#include "src/__support/macros/config.h"
#include <sys/syscall.h> // For syscall numbers.

namespace LIBC_NAMESPACE_DECL {
namespace linux_syscalls {

LIBC_INLINE ErrorOr<ssize_t> pwritev(int fd, const struct iovec *iov,
                                     int iovcnt, off_t offset) {
  if constexpr (sizeof(long) == sizeof(uint32_t)) {
    const uint64_t bits = cpp::bit_cast<uint64_t>(static_cast<int64_t>(offset));
    const unsigned long pos_l = static_cast<unsigned long>(bits & UINT32_MAX);
    const unsigned long pos_h = static_cast<unsigned long>(bits >> 32);
    return syscall_checked<ssize_t>(SYS_pwritev, fd, iov, iovcnt, pos_l, pos_h);
  } else {
    return syscall_checked<ssize_t>(SYS_pwritev, fd, iov, iovcnt, offset);
  }
}

} // namespace linux_syscalls
} // namespace LIBC_NAMESPACE_DECL

#endif // LLVM_LIBC_SRC___SUPPORT_OSUTIL_SYSCALL_WRAPPERS_PWRITEV_H
