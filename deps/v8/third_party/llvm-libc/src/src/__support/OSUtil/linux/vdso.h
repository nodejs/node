//===----------------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// \file
/// Linux vDSO symbol lookup and typed invocation helpers.
///
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIBC_SRC___SUPPORT_OSUTIL_LINUX_VDSO_H
#define LLVM_LIBC_SRC___SUPPORT_OSUTIL_LINUX_VDSO_H

#include "src/__support/CPP/array.h"
#include "src/__support/CPP/bit.h"
#include "src/__support/CPP/cstddef/nullptr_t.h"
#include "src/__support/CPP/utility.h"
#include "src/__support/common.h"
#include "src/__support/macros/attributes.h"
#include "src/__support/macros/properties/architectures.h"
#include "src/__support/macros/sanitizer.h"
#include "src/__support/threads/callonce.h"

#if defined(LIBC_TARGET_ARCH_IS_X86)
#include "x86_64/vdso.h"
#elif defined(LIBC_TARGET_ARCH_IS_AARCH64)
#include "aarch64/vdso.h"
#elif defined(LIBC_TARGET_ARCH_IS_ARM)
#include "arm/vdso.h"
#elif defined(LIBC_TARGET_ARCH_IS_ANY_RISCV)
#include "riscv/vdso.h"
#else
#error "unknown arch"
#endif

namespace LIBC_NAMESPACE_DECL {
namespace vdso {

class Symbol {
  VDSOSym sym;

public:
  LIBC_INLINE_VAR static constexpr size_t COUNT =
      static_cast<size_t>(VDSOSym::VDSOSymCount);
  LIBC_INLINE constexpr explicit Symbol(VDSOSym sym) : sym(sym) {}
  LIBC_INLINE constexpr Symbol(size_t idx) : sym(static_cast<VDSOSym>(idx)) {}
  LIBC_INLINE constexpr cpp::string_view name() const {
    return symbol_name(sym);
  }
  LIBC_INLINE constexpr cpp::string_view version() const {
    return symbol_version(sym);
  }
  LIBC_INLINE constexpr operator size_t() const {
    return static_cast<size_t>(sym);
  }
  LIBC_INLINE constexpr bool is_valid() const {
    return *this < Symbol::global_cache.size();
  }
  using VDSOArray = cpp::array<void *, Symbol::COUNT>;

private:
  static CallOnceFlag once_flag;
  static VDSOArray global_cache;
  static void initialize_vdso_global_cache();

  LIBC_INLINE void *get() const {
    if (name().empty() || !is_valid())
      return nullptr;

    callonce(&once_flag, Symbol::initialize_vdso_global_cache);
    return (global_cache[*this]);
  }
  template <VDSOSym sym> friend struct TypedSymbol;
};

// Resolves and caches the vDSO symbol pointer on construction.  Must be
// constructed at the point of use (not stored in globals or statics, which
// could run before auxv/vDSO initialization and permanently cache nullptr).
// Callable symbols intentionally do not expose the raw function pointer so all
// indirect calls go through LIBC_NO_SANITIZE_CFI_FUNCTION operator().
template <VDSOSym sym> struct TypedSymbol {
private:
  VDSOSymType<sym> ptr;

public:
  LIBC_INLINE TypedSymbol()
      : ptr(cpp::bit_cast<VDSOSymType<sym>>(Symbol{sym}.get())) {}
  LIBC_INLINE explicit operator bool() const { return ptr != nullptr; }
  // Kernel vDSO functions do not carry compiler CFI/kCFI type hashes.
  template <typename... Args>
  LIBC_NO_SANITIZE_CFI_FUNCTION LIBC_INLINE auto
  operator()(Args &&...args) const {
    return ptr(cpp::forward<Args>(args)...);
  }
};

// RTSigReturn is passed to the kernel via sigaction::sa_restorer rather than
// invoked from userspace, so expose its raw pointer without operator().
template <> struct TypedSymbol<VDSOSym::RTSigReturn> {
private:
  VDSOSymType<VDSOSym::RTSigReturn> ptr;

public:
  LIBC_INLINE TypedSymbol()
      : ptr(cpp::bit_cast<VDSOSymType<VDSOSym::RTSigReturn>>(
            Symbol{VDSOSym::RTSigReturn}.get())) {}
  LIBC_INLINE explicit operator bool() const { return ptr != nullptr; }
  LIBC_INLINE VDSOSymType<VDSOSym::RTSigReturn> get() const { return ptr; }
};

template <VDSOSym sym>
LIBC_INLINE bool operator==(const TypedSymbol<sym> &lhs, cpp::nullptr_t) {
  return !lhs;
}
template <VDSOSym sym>
LIBC_INLINE bool operator==(cpp::nullptr_t, const TypedSymbol<sym> &rhs) {
  return !rhs;
}
template <VDSOSym sym>
LIBC_INLINE bool operator!=(const TypedSymbol<sym> &lhs, cpp::nullptr_t) {
  return static_cast<bool>(lhs);
}
template <VDSOSym sym>
LIBC_INLINE bool operator!=(cpp::nullptr_t, const TypedSymbol<sym> &rhs) {
  return static_cast<bool>(rhs);
}

} // namespace vdso

} // namespace LIBC_NAMESPACE_DECL
#endif // LLVM_LIBC_SRC___SUPPORT_OSUTIL_LINUX_VDSO_H
