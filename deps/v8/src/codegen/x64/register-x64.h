// Copyright 2018 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_CODEGEN_X64_REGISTER_X64_H_
#define V8_CODEGEN_X64_REGISTER_X64_H_

#include <iterator>

#include "src/codegen/register-base.h"

namespace v8 {
namespace internal {

#define BASE_GENERAL_REGISTERS(V) \
  V(rax)                          \
  V(rcx)                          \
  V(rdx)                          \
  V(rbx)                          \
  V(rsp)                          \
  V(rbp)                          \
  V(rsi)                          \
  V(rdi)                          \
  V(r8)                           \
  V(r9)                           \
  V(r10)                          \
  V(r11)                          \
  V(r12)                          \
  V(r13)                          \
  V(r14)                          \
  V(r15)

#define EXTENDED_GENERAL_REGISTERS(V) \
  V(r16)                              \
  V(r17)                              \
  V(r18)                              \
  V(r19)                              \
  V(r20)                              \
  V(r21)                              \
  V(r22)                              \
  V(r23)                              \
  V(r24)                              \
  V(r25)                              \
  V(r26)                              \
  V(r27)                              \
  V(r28)                              \
  V(r29)                              \
  V(r30)                              \
  V(r31)

#define GENERAL_REGISTERS_APX(V) \
  BASE_GENERAL_REGISTERS(V)      \
  EXTENDED_GENERAL_REGISTERS(V)

#ifdef V8_ENABLE_APX_F
#define GENERAL_REGISTERS(V) GENERAL_REGISTERS_APX(V)
#else
#define GENERAL_REGISTERS(V) BASE_GENERAL_REGISTERS(V)
#endif  // V8_ENABLE_APX_F

// The register allocator breaks ties in this order. R12 comes last because
// a memory operand with R12 as its base and no index needs a SIB byte (R12
// shares RSP's r/m encoding), which no other allocatable register does.
#define ALWAYS_ALLOCATABLE_GENERAL_REGISTERS(V) \
  V(rax)                                        \
  V(rbx)                                        \
  V(rdx)                                        \
  V(rcx)                                        \
  V(rsi)                                        \
  V(rdi)                                        \
  V(r8)                                         \
  V(r9)                                         \
  V(r11)                                        \
  V(r15)                                        \
  V(r12)

#ifdef V8_COMPRESS_POINTERS
#define MAYBE_ALLOCATABLE_GENERAL_REGISTERS(V)
#else
#define MAYBE_ALLOCATABLE_GENERAL_REGISTERS(V) V(r14)
#endif

#define ALLOCATABLE_GENERAL_REGISTERS(V)  \
  ALWAYS_ALLOCATABLE_GENERAL_REGISTERS(V) \
  MAYBE_ALLOCATABLE_GENERAL_REGISTERS(V)

enum RegisterCode {
#define REGISTER_CODE(R) kRegCode_##R,
  GENERAL_REGISTERS(REGISTER_CODE)
#undef REGISTER_CODE
      kRegAfterLast
};

class Register : public RegisterBase<Register, kRegAfterLast> {
 public:
  constexpr bool is_byte_register() const { return code() <= 3; }
  // Return the fifth bit of the register code as a 0 or 1.  Used often
  // when constructing the REX2 prefix byte.
  constexpr int bit4() const { return (code() >> 4) & 0x1; }
#ifdef V8_ENABLE_APX_F
  // Return the high bit of the register code as a 0 or 1.  Used often
  // when constructing the REX prefix byte.
  constexpr int high_bit() const { return (code() >> 3) & 0x1; }
#else
  constexpr int high_bit() const { return code() >> 3; }
#endif
  // Return the 3 low bits of the register code.  Used when encoding registers
  // in modR/M, SIB, and opcode bytes.
  constexpr int low_bits() const { return code() & 0x7; }

 private:
  friend class RegisterBase<Register, kRegAfterLast>;
  explicit constexpr Register(int code) : RegisterBase(code) {}
};

// Register that store tagged value. Tagged value is in compressed form when
// pointer compression is enabled.
class TaggedRegister {
 public:
  explicit TaggedRegister(Register reg) : reg_(reg) {}
  Register reg() { return reg_; }

 private:
  Register reg_;
};

ASSERT_TRIVIALLY_COPYABLE(Register);
static_assert(sizeof(Register) <= sizeof(int),
              "Register can efficiently be passed by value");

// Assign |source| value to |no_reg| and return the |source|'s previous value.
template <typename RegT>
inline RegT ReassignRegister(RegT& source) {
  RegT result = source;
  source = RegT::no_reg();
  return result;
}

#define DECLARE_REGISTER(R) \
  constexpr Register R = Register::from_code(kRegCode_##R);
GENERAL_REGISTERS(DECLARE_REGISTER)
#undef DECLARE_REGISTER
constexpr Register no_reg = Register::no_reg();

// Number of base general purpose registers, rax..r15. With APX_F
// the Register code space grows to 32 (r16..r31), but code that must run on
// non-APX CPUs (e.g. the deoptimizer entry builtins in the snapshot) only
// saves/restores these base registers.
constexpr int kNumBaseRegs = 16;
static_assert(kNumBaseRegs <= Register::kNumRegisters);

#ifdef V8_TARGET_OS_WIN
// Windows calling convention
constexpr Register kCArgRegs[] = {rcx, rdx, r8, r9};

// The Windows 64 ABI always reserves spill slots on the stack for the four
// register arguments even if the function takes fewer than four arguments.
// These stack slots are sometimes called 'home space', sometimes 'shadow
// store' in Microsoft documentation, see
// https://learn.microsoft.com/en-us/cpp/build/x64-calling-convention.
constexpr int kWindowsHomeStackSlots = 4;
#else
// AMD64 calling convention
constexpr Register kCArgRegs[] = {rdi, rsi, rdx, rcx, r8, r9};
#endif  // V8_TARGET_OS_WIN

constexpr int kRegisterPassedArguments = std::size(kCArgRegs);

#define DOUBLE_REGISTERS(V) \
  V(xmm0)                   \
  V(xmm1)                   \
  V(xmm2)                   \
  V(xmm3)                   \
  V(xmm4)                   \
  V(xmm5)                   \
  V(xmm6)                   \
  V(xmm7)                   \
  V(xmm8)                   \
  V(xmm9)                   \
  V(xmm10)                  \
  V(xmm11)                  \
  V(xmm12)                  \
  V(xmm13)                  \
  V(xmm14)                  \
  V(xmm15)

#define EXTENDED_XMM_REGISTERS(V) \
  V(xmm16)                        \
  V(xmm17)                        \
  V(xmm18)                        \
  V(xmm19)                        \
  V(xmm20)                        \
  V(xmm21)                        \
  V(xmm22)                        \
  V(xmm23)                        \
  V(xmm24)                        \
  V(xmm25)                        \
  V(xmm26)                        \
  V(xmm27)                        \
  V(xmm28)                        \
  V(xmm29)                        \
  V(xmm30)                        \
  V(xmm31)

#define DOUBLE_REGISTERS_AVX512(V) \
  DOUBLE_REGISTERS(V)              \
  EXTENDED_XMM_REGISTERS(V)

#ifdef V8_ENABLE_AVX10_1
#define ALL_XMM_REGISTERS(V) DOUBLE_REGISTERS_AVX512(V)
#else
#define ALL_XMM_REGISTERS(V) DOUBLE_REGISTERS(V)
#endif  // V8_ENABLE_AVX10_1

#define FLOAT_REGISTERS ALL_XMM_REGISTERS
#define SIMD128_REGISTERS ALL_XMM_REGISTERS

#define ALLOCATABLE_DOUBLE_REGISTERS(V) \
  V(xmm0)                               \
  V(xmm1)                               \
  V(xmm2)                               \
  V(xmm3)                               \
  V(xmm4)                               \
  V(xmm5)                               \
  V(xmm6)                               \
  V(xmm7)                               \
  V(xmm8)                               \
  V(xmm9)                               \
  V(xmm10)                              \
  V(xmm11)                              \
  V(xmm12)                              \
  V(xmm13)                              \
  V(xmm14)

#define YMM_REGISTERS(V) \
  V(ymm0)                \
  V(ymm1)                \
  V(ymm2)                \
  V(ymm3)                \
  V(ymm4)                \
  V(ymm5)                \
  V(ymm6)                \
  V(ymm7)                \
  V(ymm8)                \
  V(ymm9)                \
  V(ymm10)               \
  V(ymm11)               \
  V(ymm12)               \
  V(ymm13)               \
  V(ymm14)               \
  V(ymm15)

#define EXTENDED_YMM_REGISTERS(V) \
  V(ymm16)                        \
  V(ymm17)                        \
  V(ymm18)                        \
  V(ymm19)                        \
  V(ymm20)                        \
  V(ymm21)                        \
  V(ymm22)                        \
  V(ymm23)                        \
  V(ymm24)                        \
  V(ymm25)                        \
  V(ymm26)                        \
  V(ymm27)                        \
  V(ymm28)                        \
  V(ymm29)                        \
  V(ymm30)                        \
  V(ymm31)

#define YMM_REGISTERS_AVX512(V) \
  YMM_REGISTERS(V)              \
  EXTENDED_YMM_REGISTERS(V)

#ifdef V8_ENABLE_AVX10_1
#define ALL_YMM_REGISTERS(V) YMM_REGISTERS_AVX512(V)
#else
#define ALL_YMM_REGISTERS(V) YMM_REGISTERS(V)
#endif  // V8_ENABLE_AVX10_1

// AVX-512/AVX10 opmask registers.
#define OPMASK_REGISTERS(V) \
  V(k0)                     \
  V(k1)                     \
  V(k2)                     \
  V(k3)                     \
  V(k4)                     \
  V(k5)                     \
  V(k6)                     \
  V(k7)

#ifdef V8_TARGET_OS_WIN
#define C_CALL_CALLEE_SAVE_REGISTERS rbx, rdi, rsi, r12, r13, r14, r15
#define C_CALL_CALLEE_SAVE_FP_REGISTERS \
  xmm6, xmm7, xmm8, xmm9, xmm10, xmm11, xmm12, xmm13, xmm14, xmm15

#else  // V8_TARGET_OS_WIN
#define C_CALL_CALLEE_SAVE_REGISTERS rbx, r12, r13, r14, r15
#define C_CALL_CALLEE_SAVE_FP_REGISTERS
#endif  // V8_TARGET_OS_WIN

// Returns the number of padding slots needed for stack pointer alignment.
constexpr int ArgumentPaddingSlots(int argument_count) {
  return V8_X64_16BYTE_STACK_ALIGNMENT_BOOL ? (argument_count & 1) : 0;
}

constexpr AliasingKind kFPAliasing = AliasingKind::kOverlap;
constexpr bool kSimdMaskRegisters = false;

enum DoubleRegisterCode {
#define REGISTER_CODE(R) kDoubleCode_##R,
  ALL_XMM_REGISTERS(REGISTER_CODE)
#undef REGISTER_CODE
      kDoubleAfterLast
};

enum YMMRegisterCode {
#define REGISTER_CODE(R) kYMMCode_##R,
  ALL_YMM_REGISTERS(REGISTER_CODE)
#undef REGISTER_CODE
      kYMMAfterLast
};
static_assert(static_cast<int>(kDoubleAfterLast) ==
                  static_cast<int>(kYMMAfterLast),
              "The number of XMM register codes must match the number of YMM "
              "register codes");

enum OpMaskRegisterCode {
#define REGISTER_CODE(R) kOpMaskCode_##R,
  OPMASK_REGISTERS(REGISTER_CODE)
#undef REGISTER_CODE
      kOpMaskAfterLast
};

// AVX-512/AVX10 opmask register (k0-k7). An opmask register holds one bit per
// vector lane. It is written by EVEX compare instructions (e.g. vcmpph), read
// by mask-expansion instructions (e.g. vpmovm2w), and encoded in the EVEX.aaa
// field to predicate a masked instruction, where k0 means "no masking".
class KRegister : public RegisterBase<KRegister, kOpMaskAfterLast> {
 public:
  // Scoped as KRegister::k0..k7 rather than bare names in v8::internal, since
  // k1, k2, ... are common local names and would trigger -Wshadow.
#define DECLARE_REGISTER(R) static const KRegister R;
  OPMASK_REGISTERS(DECLARE_REGISTER)
#undef DECLARE_REGISTER

 protected:
  friend class RegisterBase<KRegister, kOpMaskAfterLast>;
  explicit constexpr KRegister(int code) : RegisterBase(code) {}
};

ASSERT_TRIVIALLY_COPYABLE(KRegister);
static_assert(sizeof(KRegister) <= sizeof(int),
              "KRegister can efficiently be passed by value");

class XMMRegister : public RegisterBase<XMMRegister, kDoubleAfterLast> {
 public:
  // Return the fifth bit of the register code as a 0 or 1. Used together with
  // high_bit() to encode xmm16-31 in the EVEX prefix.
  int bit4() const { return (code() >> 4) & 0x1; }
#if defined(V8_ENABLE_AVX10_1) || defined(V8_ENABLE_APX_F)
  // Return the high bit of the register code as a 0 or 1.  Used often
  // when constructing the REX prefix byte.
  int high_bit() const { return (code() >> 3) & 0x1; }
#else
  // Return the high bit of the register code as a 0 or 1.  Used often
  // when constructing the REX prefix byte.
  int high_bit() const { return code() >> 3; }
#endif  // V8_ENABLE_AVX10_1 || V8_ENABLE_APX_F
  // Return the 3 low bits of the register code.  Used when encoding registers
  // in modR/M, SIB, and opcode bytes.
  int low_bits() const { return code() & 0x7; }

 protected:
  friend class RegisterBase<XMMRegister, kDoubleAfterLast>;
  explicit constexpr XMMRegister(int code) : RegisterBase(code) {}
};

ASSERT_TRIVIALLY_COPYABLE(XMMRegister);
static_assert(sizeof(XMMRegister) <= sizeof(int),
              "XMMRegister can efficiently be passed by value");

class YMMRegister : public XMMRegister {
 public:
  static constexpr YMMRegister no_reg() {
    return YMMRegister(XMMRegister::no_reg());
  }

  static constexpr YMMRegister from_code(int code) {
    V8_ASSUME(code >= 0 && code < XMMRegister::kNumRegisters);
    return YMMRegister(code);
  }

  static constexpr YMMRegister from_xmm(XMMRegister xmm) {
    return YMMRegister(xmm.code());
  }

 private:
  friend class XMMRegister;
  explicit constexpr YMMRegister(XMMRegister reg) : XMMRegister(reg) {}
  explicit constexpr YMMRegister(int code) : XMMRegister(code) {}
};

ASSERT_TRIVIALLY_COPYABLE(YMMRegister);
static_assert(sizeof(YMMRegister) <= sizeof(int),
              "YMMRegister can efficiently be passed by value");

using FloatRegister = XMMRegister;

using DoubleRegister = XMMRegister;

using Simd128Register = XMMRegister;

using Simd256Register = YMMRegister;

#define DECLARE_REGISTER(R) \
  constexpr DoubleRegister R = DoubleRegister::from_code(kDoubleCode_##R);
ALL_XMM_REGISTERS(DECLARE_REGISTER)
#undef DECLARE_REGISTER
constexpr DoubleRegister no_dreg = DoubleRegister::no_reg();

#define DECLARE_REGISTER(R) \
  constexpr YMMRegister R = YMMRegister::from_code(kYMMCode_##R);
ALL_YMM_REGISTERS(DECLARE_REGISTER)
#undef DECLARE_REGISTER

#define DECLARE_REGISTER(R)                 \
  inline constexpr KRegister KRegister::R = \
      KRegister::from_code(kOpMaskCode_##R);
OPMASK_REGISTERS(DECLARE_REGISTER)
#undef DECLARE_REGISTER

// Define {RegisterName} methods for the register types.
DEFINE_REGISTER_NAMES(Register, GENERAL_REGISTERS)
DEFINE_REGISTER_NAMES(XMMRegister, ALL_XMM_REGISTERS)
DEFINE_REGISTER_NAMES(YMMRegister, ALL_YMM_REGISTERS)
DEFINE_REGISTER_NAMES(KRegister, OPMASK_REGISTERS)

// Give alias names to registers for calling conventions.
constexpr Register kStackPointerRegister = rsp;
constexpr Register kReturnRegister0 = rax;
constexpr Register kReturnRegister1 = rdx;
constexpr Register kReturnRegister2 = r8;
constexpr Register kJSFunctionRegister = rdi;
constexpr Register kContextRegister = rsi;
constexpr Register kAllocateSizeRegister = rdx;
constexpr Register kInterpreterAccumulatorRegister = rax;
constexpr Register kInterpreterBytecodeOffsetRegister = r9;
constexpr Register kInterpreterBytecodeArrayRegister = r12;
constexpr Register kInterpreterDispatchTableRegister = r15;

constexpr Register kJavaScriptCallArgCountRegister = rax;
constexpr Register kJavaScriptCallCodeStartRegister = rcx;
constexpr Register kJavaScriptCallTargetRegister = kJSFunctionRegister;
constexpr Register kJavaScriptCallNewTargetRegister = rdx;
constexpr Register kJavaScriptCallExtraArg1Register = rbx;
constexpr Register kJavaScriptCallDispatchHandleRegister = r15;

constexpr Register kRuntimeCallFunctionRegister = rbx;
constexpr Register kRuntimeCallArgCountRegister = rax;
constexpr Register kRuntimeCallArgvRegister = r15;
constexpr Register kWasmImplicitArgRegister = rsi;
constexpr Register kWasmTrapHandlerFaultAddressRegister = r10;

// Default scratch register used by MacroAssembler (and other code that needs
// a spare register). The register isn't callee save, and not used by the
// function calling convention.
constexpr Register kScratchRegister = r10;
constexpr XMMRegister kScratchDoubleReg = xmm15;
constexpr YMMRegister kScratchSimd256Reg = ymm15;
constexpr Register kRootRegister = r13;  // callee save
#ifdef V8_COMPRESS_POINTERS
constexpr Register kPtrComprCageBaseRegister = r14;  // callee save
#else
constexpr Register kPtrComprCageBaseRegister = no_reg;
#endif

constexpr DoubleRegister kFPReturnRegister0 = xmm0;

}  // namespace internal
}  // namespace v8

#endif  // V8_CODEGEN_X64_REGISTER_X64_H_
