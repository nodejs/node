//===-- Memmove implementation for aarch64 ----------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
#ifndef LIBC_SRC_STRING_MEMORY_UTILS_AARCH64_INLINE_MEMMOVE_H
#define LIBC_SRC_STRING_MEMORY_UTILS_AARCH64_INLINE_MEMMOVE_H

#include "src/__support/CPP/array.h"           // cpp::array
#include "src/__support/macros/attributes.h"   // LIBC_INLINE
#include "src/__support/macros/optimization.h" // LIBC_LIKELY
#include "src/__support/macros/properties/cpu_features.h"
#include "src/string/memory_utils/aarch64/inline_memcpy.h"
#include "src/string/memory_utils/op_builtin.h"
#include "src/string/memory_utils/op_generic.h"
#include "src/string/memory_utils/utils.h"

#include <stddef.h> // size_t

namespace LIBC_NAMESPACE_DECL {

LIBC_INLINE bool inline_memmove_small_size_aarch64(Ptr dst, CPtr src,
                                                   size_t count) {
#if !defined(LIBC_TARGET_CPU_HAS_ARM_UNALIGNED)
  constexpr size_t MAX_SMALL_SIZE = 16;
  using Block16 = cpp::array<uint64_t, 2>;
  using Block32 = cpp::array<uint64_t, 4>;
#elif defined(LIBC_TARGET_CPU_HAS_ARM_NEON)
  constexpr size_t MAX_SMALL_SIZE = 128;
  using Block16 = generic_v128;
  using Block32 = generic_v256;
#else
  constexpr size_t MAX_SMALL_SIZE = 64;
  using Block16 = cpp::array<uint64_t, 2>;
  using Block32 = cpp::array<uint64_t, 4>;
#endif

  if (LIBC_LIKELY(count <= 16)) {
    if (count <= 4) {
      if (count == 4) {
        generic::Memmove<uint32_t>::block(dst, src);
        return true;
      }
      if (count > 1) {
        generic::Memmove<uint16_t>::head_tail(dst, src, count);
        return true;
      }
      if (count != 0)
        generic::Memmove<uint8_t>::block(dst, src);
      return true;
    }
    if (count <= 8) {
      generic::Memmove<uint32_t>::head_tail(dst, src, count);
      return true;
    }
    generic::Memmove<uint64_t>::head_tail(dst, src, count);
    return true;
  }

  if constexpr (MAX_SMALL_SIZE >= 32) {
    if (count <= 32) {
      generic::Memmove<Block16>::head_tail(dst, src, count);
      return true;
    }
  }
  if constexpr (MAX_SMALL_SIZE >= 64) {
    if (count <= 64) {
      generic::Memmove<Block32>::head_tail(dst, src, count);
      return true;
    }
  }
  if constexpr (MAX_SMALL_SIZE >= 128) {
    if (count <= 128) {
      generic::Memmove<generic_v512>::head_tail(dst, src, count);
      return true;
    }
  }
  return false;
}

LIBC_INLINE void loop_and_tail_pipelined_backward_aarch64(Ptr dst, CPtr src,
                                                          size_t count) {
  CPtr src_end = src + count;
  Ptr dst_end = dst + count;
  auto b = generic::load<generic_v256>(src_end - 32);
  auto a = generic::load<generic_v256>(src_end - 64);
  src_end -= 64;
  for (size_t iters = (count - 65) / 64; iters != 0; --iters) {
    generic::store<generic_v256>(dst_end - 32, b);
    b = generic::load<generic_v256>(src_end - 32);
    generic::store<generic_v256>(dst_end - 64, a);
    a = generic::load<generic_v256>(src_end - 64);
    dst_end -= 64;
    src_end -= 64;
  }
  auto head_a = generic::load<generic_v256>(src);
  auto head_b = generic::load<generic_v256>(src + 32);
  generic::store<generic_v256>(dst_end - 32, b);
  generic::store<generic_v256>(dst_end - 64, a);
  generic::store<generic_v256>(dst, head_a);
  generic::store<generic_v256>(dst + 32, head_b);
}

struct PipelinedLoop {
  static LIBC_INLINE void loop_and_tail_forward(Ptr dst, CPtr src,
                                                size_t count) {
    loop_and_tail_pipelined_forward_aarch64(dst, src, count);
  }
  static LIBC_INLINE void loop_and_tail_backward(Ptr dst, CPtr src,
                                                 size_t count) {
    loop_and_tail_pipelined_backward_aarch64(dst, src, count);
  }
};

LIBC_INLINE void inline_memmove_follow_up_aarch64(Ptr dst, CPtr src,
                                                  size_t count) {
#if !defined(LIBC_TARGET_CPU_HAS_ARM_UNALIGNED)
  using AlignType = uint32_t;
  using Loop = generic::Memmove<uint32_t>;
#elif defined(LIBC_TARGET_CPU_HAS_ARM_NEON)
  using AlignType = generic_v256;
  using Loop = PipelinedLoop;
#else
  using AlignType = cpp::array<uint64_t, 2>;
  using Loop = generic::Memmove<cpp::array<uint64_t, 4>>;
#endif

#if defined(LIBC_TARGET_CPU_HAS_SVE) &&                                        \
    defined(LIBC_TARGET_CPU_HAS_ARM_UNALIGNED)
  if (inline_memmove_small_size_aarch64(dst, src, count))
    return;
#endif

  if (dst < src) {
    generic::Memmove<AlignType>::align_forward<Arg::Src>(dst, src, count);
    return Loop::loop_and_tail_forward(dst, src, count);
  } else {
    generic::Memmove<AlignType>::align_backward<Arg::Src>(dst, src, count);
    return Loop::loop_and_tail_backward(dst, src, count);
  }
}

} // namespace LIBC_NAMESPACE_DECL

#endif // LIBC_SRC_STRING_MEMORY_UTILS_AARCH64_INLINE_MEMMOVE_H
