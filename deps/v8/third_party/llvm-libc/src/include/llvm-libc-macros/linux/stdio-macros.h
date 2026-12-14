//===-- Definition of Linux-specific stdio macros -----------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIBC_MACROS_LINUX_STDIO_MACROS_H
#define LLVM_LIBC_MACROS_LINUX_STDIO_MACROS_H

#define RENAME_NOREPLACE (1 << 0)
#define RENAME_EXCHANGE (1 << 1)
#define RENAME_WHITEOUT (1 << 2)

#endif // LLVM_LIBC_MACROS_LINUX_STDIO_MACROS_H
