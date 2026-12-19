//===-- Detection of _Complex _Float16 compiler builtin type --------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIBC_MACROS_CFLOAT16_MACROS_H
#define LLVM_LIBC_MACROS_CFLOAT16_MACROS_H

// RISC-V requires Clang >= 20 or GCC >= 13.
#if defined(__FLT16_MANT_DIG__) &&                                             \
    (!defined(__GNUC__) || __GNUC__ >= 13 ||                                   \
     (defined(__clang__) && __clang_major__ >= 14)) &&                         \
    !defined(__arm__) && !defined(_M_ARM) &&                                   \
    (!defined(__riscv) || !defined(__clang__) || __clang_major__ >= 20) &&     \
    !defined(_WIN32)
#define LIBC_TYPES_HAS_CFLOAT16
#endif

#endif // LLVM_LIBC_MACROS_CFLOAT16_MACROS_H
