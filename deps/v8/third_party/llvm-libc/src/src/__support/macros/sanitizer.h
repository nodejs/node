//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Sanitizer detection and annotation macros for internal libc use.
///
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIBC_SRC___SUPPORT_MACROS_SANITIZER_H
#define LLVM_LIBC_SRC___SUPPORT_MACROS_SANITIZER_H

#include "src/__support/macros/attributes.h" // __has_attribute
#include "src/__support/macros/config.h"     // LIBC_HAS_FEATURE
#include "src/__support/macros/properties/compiler.h"

//-----------------------------------------------------------------------------
// Functions to unpoison memory
//-----------------------------------------------------------------------------

#if LIBC_HAS_FEATURE(address_sanitizer) || defined(__SANITIZE_ADDRESS__)
#define LIBC_HAS_ADDRESS_SANITIZER
#endif

#if LIBC_HAS_FEATURE(memory_sanitizer)
#define LIBC_HAS_MEMORY_SANITIZER
#endif

#if LIBC_HAS_FEATURE(thread_sanitizer) || defined(__SANITIZE_THREAD__)
#define LIBC_HAS_THREAD_SANITIZER
#endif

#if LIBC_HAS_FEATURE(hwaddress_sanitizer) || defined(__SANITIZE_HWADDRESS__)
#define LIBC_HAS_HWADDRESS_SANITIZER
#endif

// Shadow-memory sanitizers (ASan, MSan, TSan, HWASan).
#if defined(LIBC_HAS_ADDRESS_SANITIZER) ||                                     \
    defined(LIBC_HAS_MEMORY_SANITIZER) ||                                      \
    defined(LIBC_HAS_THREAD_SANITIZER) ||                                      \
    defined(LIBC_HAS_HWADDRESS_SANITIZER)
#define LIBC_HAS_SANITIZER
#endif

#ifdef LIBC_HAS_MEMORY_SANITIZER
// Only perform MSAN unpoison in non-constexpr context.
#include <sanitizer/msan_interface.h>
#define LIBC_MSAN_UNPOISON(addr, size)                                         \
  do {                                                                         \
    if (!__builtin_is_constant_evaluated())                                    \
      __msan_unpoison(addr, size);                                             \
  } while (0)
#else
#define LIBC_MSAN_UNPOISON(ptr, size)                                          \
  do {                                                                         \
    (void)(ptr);                                                               \
    (void)(size);                                                              \
  } while (0)
#endif

#ifdef LIBC_HAS_ADDRESS_SANITIZER
#include <sanitizer/asan_interface.h>
#define LIBC_ASAN_POISON_MEMORY_REGION(addr, size)                             \
  __asan_poison_memory_region((addr), (size))
#define LIBC_ASAN_UNPOISON_MEMORY_REGION(addr, size)                           \
  __asan_unpoison_memory_region((addr), (size))
#else
#define LIBC_ASAN_POISON_MEMORY_REGION(addr, size) ((void)(addr), (void)(size))
#define LIBC_ASAN_UNPOISON_MEMORY_REGION(addr, size)                           \
  ((void)(addr), (void)(size))
#endif

// Suppress indirect-call sanitizer checks (cfi-icall, kcfi on Clang 16+, and
// UBSan function) for functions that invoke external code lacking compiler
// type hashes, such as kernel vDSO symbols.  Guarded on LIBC_COMPILER_IS_CLANG
// because GCC supports __has_attribute(no_sanitize) but rejects "cfi-icall"
// and "function" under -Werror=attributes.
#if defined(LIBC_COMPILER_IS_CLANG) && __has_attribute(no_sanitize)
#if LIBC_COMPILER_CLANG_VER >= 1600
#define LIBC_NO_SANITIZE_CFI_FUNCTION                                          \
  __attribute__((no_sanitize("cfi-icall", "kcfi", "function")))
#else
#define LIBC_NO_SANITIZE_CFI_FUNCTION                                          \
  __attribute__((no_sanitize("cfi-icall", "function")))
#endif
#else
#define LIBC_NO_SANITIZE_CFI_FUNCTION
#endif

//-----------------------------------------------------------------------------
// Linux syscall sanitizer hooks
//-----------------------------------------------------------------------------

#if (defined(LIBC_HAS_ADDRESS_SANITIZER) ||                                    \
     defined(LIBC_HAS_MEMORY_SANITIZER) ||                                     \
     LIBC_HAS_FEATURE(hwaddress_sanitizer) ||                                  \
     LIBC_HAS_FEATURE(thread_sanitizer) || defined(__SANITIZE_THREAD__)) &&    \
    defined(__linux__) && __has_include(<sanitizer/linux_syscall_hooks.h>)
#include <sanitizer/linux_syscall_hooks.h>
#define LIBC_SANITIZER_SYSCALL_PRE(name, ...)                                  \
  __sanitizer_syscall_pre_##name(__VA_ARGS__)
#define LIBC_SANITIZER_SYSCALL_PRE_0(name) __sanitizer_syscall_pre_##name()
#define LIBC_SANITIZER_SYSCALL_POST(name, ...)                                 \
  __sanitizer_syscall_post_##name(__VA_ARGS__)
#else
#define LIBC_SANITIZER_SYSCALL_PRE(name, ...)                                  \
  do {                                                                         \
  } while (0)
#define LIBC_SANITIZER_SYSCALL_PRE_0(name)                                     \
  do {                                                                         \
  } while (0)
#define LIBC_SANITIZER_SYSCALL_POST(name, ...)                                 \
  do {                                                                         \
  } while (0)
#endif

#endif // LLVM_LIBC_SRC___SUPPORT_MACROS_SANITIZER_H
