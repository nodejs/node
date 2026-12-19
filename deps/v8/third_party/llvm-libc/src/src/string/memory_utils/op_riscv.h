//===-- RISC-V implementation of memory function building blocks ----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file provides x86 specific building blocks to compose memory functions.
//
//===----------------------------------------------------------------------===//
#ifndef LLVM_LIBC_SRC_STRING_MEMORY_UTILS_OP_RISCV_H
#define LLVM_LIBC_SRC_STRING_MEMORY_UTILS_OP_RISCV_H

#include "src/__support/macros/attributes.h" // LIBC_INLINE
#include "src/__support/macros/config.h"     // LIBC_NAMESPACE_DECL
#include "src/__support/macros/properties/architectures.h"

#if defined(LIBC_TARGET_ARCH_IS_ANY_RISCV)

#include "src/__support/common.h"
#include "src/string/memory_utils/op_generic.h"

#if defined(__riscv_vector)
#include <riscv_vector.h>
#endif

namespace LIBC_NAMESPACE_DECL {

#if defined(__riscv_vector)
namespace riscv {

struct RVV {
  LIBC_INLINE static long block(CPtr p1, CPtr p2, size_t count, size_t &vl) {
    const uint8_t *a = reinterpret_cast<const uint8_t *>(p1);
    const uint8_t *b = reinterpret_cast<const uint8_t *>(p2);
    vl = __riscv_vsetvl_e8m8(count);
    vuint8m8_t va = __riscv_vle8_v_u8m8(a, vl);
    vuint8m8_t vb = __riscv_vle8_v_u8m8(b, vl);
    vbool1_t ne = __riscv_vmsne_vv_u8m8_b1(va, vb, vl);
    return __riscv_vfirst_m_b1(ne, vl);
  }
};

struct Bcmp {
  // This is inspired by AArch64's loop_and_tail with the block length chosen
  // by hardware.  But the last strip is simply shorter, so there is no
  // overlapping tail block.  As vl is the result of vsetvl, LSR can't handle it
  // so we advance the pointers manually.
  LIBC_INLINE static BcmpReturnType loop_no_tail(CPtr p1, CPtr p2,
                                                 size_t count) {
    while (count) {
      size_t vl;
      if (riscv::RVV::block(p1, p2, count, vl) >= 0)
        return BcmpReturnType::nonzero();
      p1 += vl;
      p2 += vl;
      count -= vl;
    }
    return BcmpReturnType::zero();
  }
};

struct Memcmp {
  // Similar to the Bcmp function, but uses the vfirst index to compute the
  // difference.
  LIBC_INLINE static MemcmpReturnType loop_no_tail(CPtr p1, CPtr p2,
                                                   size_t count) {
    while (count) {
      size_t vl;
      auto index = riscv::RVV::block(p1, p2, count, vl);
      if (index >= 0) {
        return static_cast<int32_t>(static_cast<uint8_t>(p1[index])) -
               static_cast<int32_t>(static_cast<uint8_t>(p2[index]));
      }
      p1 += vl;
      p2 += vl;
      count -= vl;
    }
    return MemcmpReturnType::zero();
  }
};

} // namespace riscv
#endif // __riscv_vector

namespace generic {

///////////////////////////////////////////////////////////////////////////////
// Specializations for uint16_t
template <> struct cmp_is_expensive<uint16_t> : public cpp::false_type {};
template <> LIBC_INLINE bool eq<uint16_t>(CPtr p1, CPtr p2, size_t offset) {
  return load<uint16_t>(p1, offset) == load<uint16_t>(p2, offset);
}
template <>
LIBC_INLINE uint32_t neq<uint16_t>(CPtr p1, CPtr p2, size_t offset) {
  return load<uint16_t>(p1, offset) ^ load<uint16_t>(p2, offset);
}
template <>
LIBC_INLINE MemcmpReturnType cmp<uint16_t>(CPtr p1, CPtr p2, size_t offset) {
  return static_cast<int32_t>(load_be<uint16_t>(p1, offset)) -
         static_cast<int32_t>(load_be<uint16_t>(p2, offset));
}
template <>
LIBC_INLINE MemcmpReturnType cmp_neq<uint16_t>(CPtr p1, CPtr p2, size_t offset);

///////////////////////////////////////////////////////////////////////////////
// Specializations for uint32_t
template <> struct cmp_is_expensive<uint32_t> : public cpp::false_type {};
template <> LIBC_INLINE bool eq<uint32_t>(CPtr p1, CPtr p2, size_t offset) {
  return load<uint32_t>(p1, offset) == load<uint32_t>(p2, offset);
}
template <>
LIBC_INLINE uint32_t neq<uint32_t>(CPtr p1, CPtr p2, size_t offset) {
  return load<uint32_t>(p1, offset) ^ load<uint32_t>(p2, offset);
}
template <>
LIBC_INLINE MemcmpReturnType cmp<uint32_t>(CPtr p1, CPtr p2, size_t offset) {
  const auto a = load_be<uint32_t>(p1, offset);
  const auto b = load_be<uint32_t>(p2, offset);
  return cmp_uint32_t(a, b);
}
template <>
LIBC_INLINE MemcmpReturnType cmp_neq<uint32_t>(CPtr p1, CPtr p2, size_t offset);

///////////////////////////////////////////////////////////////////////////////
// Specializations for uint64_t
template <> struct cmp_is_expensive<uint64_t> : public cpp::true_type {};
template <> LIBC_INLINE bool eq<uint64_t>(CPtr p1, CPtr p2, size_t offset) {
  return load<uint64_t>(p1, offset) == load<uint64_t>(p2, offset);
}
template <>
LIBC_INLINE uint32_t neq<uint64_t>(CPtr p1, CPtr p2, size_t offset) {
  return !eq<uint64_t>(p1, p2, offset);
}
template <>
LIBC_INLINE MemcmpReturnType cmp<uint64_t>(CPtr p1, CPtr p2, size_t offset);
template <>
LIBC_INLINE MemcmpReturnType cmp_neq<uint64_t>(CPtr p1, CPtr p2,
                                               size_t offset) {
  const auto a = load_be<uint64_t>(p1, offset);
  const auto b = load_be<uint64_t>(p2, offset);
  return cmp_neq_uint64_t(a, b);
}

} // namespace generic
} // namespace LIBC_NAMESPACE_DECL

#endif // LIBC_TARGET_ARCH_IS_ANY_RISCV
#endif // LLVM_LIBC_SRC_STRING_MEMORY_UTILS_OP_RISCV_H
