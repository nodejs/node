// Copyright 2011 the V8 project authors. All rights reserved.
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions are
// met:
//
//     * Redistributions of source code must retain the above copyright
//       notice, this list of conditions and the following disclaimer.
//     * Redistributions in binary form must reproduce the above
//       copyright notice, this list of conditions and the following
//       disclaimer in the documentation and/or other materials provided
//       with the distribution.
//     * Neither the name of Google Inc. nor the names of its
//       contributors may be used to endorse or promote products derived
//       from this software without specific prior written permission.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
// "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
// LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
// A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
// OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
// SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
// LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
// DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
// THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
// (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
// OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

#include <stdlib.h>

#include <array>
#include <string>
#include <vector>

#include "src/base/vector.h"
#include "src/codegen/code-factory.h"
#include "src/codegen/macro-assembler.h"
#include "src/debug/debug.h"
#include "src/diagnostics/disasm.h"
#include "src/diagnostics/disassembler.h"
#include "src/execution/frames-inl.h"
#include "src/init/v8.h"
#include "src/objects/objects-inl.h"
#include "src/utils/ostreams.h"
#include "test/unittests/test-utils.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace v8 {
namespace internal {

using DisasmX64Test = TestWithIsolate;

#define __ assm.

namespace {

Handle<Code> CreateDummyCode(Isolate* isolate) {
  uint8_t buffer[128];
  Assembler assm(AssemblerOptions{},
                 ExternalAssemblerBuffer(buffer, sizeof(buffer)));
  __ nop();

  CodeDesc desc;
  assm.GetCode(isolate, &desc);
  Handle<Code> code =
      Factory::CodeBuilder(isolate, desc, CodeKind::FOR_TESTING).Build();
  return code;
}

}  // namespace

TEST_F(DisasmX64Test, AVX512) {
  uint8_t buffer[128];
  // vpcmpb $0,(%rdi),%ymm16,%k0         -> 62 f3 7d 20 3f 07 00
  // kmovd  %k0,%eax                    -> c5 fb 93 c0
  // kmovd  %k0,%eax (malformed vex ~R) -> c5 7b 93 c0
  // vpcmpb $0,%ymm17,%ymm16,%k0         -> 62 b3 7d 20 3f c1 00
  memcpy(buffer,
         "\x62\xf3\x7d\x20\x3f\x07\x00"
         "\xc5\xfb\x93\xc0"
         "\xc5\x7b\x93\xc0"
         "\x62\xb3\x7d\x20\x3f\xc1\x00",
         22);

  disasm::NameConverter converter;
  disasm::Disassembler d(converter);
  std::array<char, 128> out_buffer;

  uint8_t* pc = buffer;
  int len = d.InstructionDecode(out_buffer, pc);
  EXPECT_EQ(len, 7);
  EXPECT_STREQ(out_buffer.data(),
               "62f37d203f0700       vpcmpb k0,ymm16,[rdi],0x0");

  pc += len;
  len = d.InstructionDecode(out_buffer, pc);
  EXPECT_EQ(len, 4);
  EXPECT_STREQ(out_buffer.data(), "c5fb93c0             kmovd rax,k0");

  // Verify resilient decoding of malformed vex prefix (prevent out of bounds
  // read).
  pc += len;
  len = d.InstructionDecode(out_buffer, pc);
  EXPECT_EQ(len, 4);
  EXPECT_STREQ(out_buffer.data(), "c57b93c0             kmovd rax,k0");

  // Verify decoding of upper EVEX AVX-512 register (ymm17) and vector width.
  pc += len;
  len = d.InstructionDecode(out_buffer, pc);
  EXPECT_EQ(len, 7);
  EXPECT_STREQ(out_buffer.data(),
               "62b37d203fc100       vpcmpb k0,ymm16,ymm17,0x0");
}

TEST_F(DisasmX64Test, EVEXVectorW) {
  uint8_t buffer[] = {
      0x62, 0xf1, 0x7e, 0x08, 0x2a, 0xc0,  // vcvtlsi2ss xmm0,xmm0,rax
      0x62, 0xf1, 0xfe, 0x08, 0x2a, 0xc0,  // vcvtqsi2ss xmm0,xmm0,rax
  };

  disasm::NameConverter converter;
  disasm::Disassembler disassembler(converter);
  std::array<char, 128> out_buffer;

  uint8_t* pc = buffer;
  int len = disassembler.InstructionDecode(out_buffer, pc);
  EXPECT_EQ(len, 6);
  EXPECT_STREQ(out_buffer.data(),
               "62f17e082ac0         vcvtlsi2ss xmm0,xmm0,rax");

  pc += len;
  len = disassembler.InstructionDecode(out_buffer, pc);
  EXPECT_EQ(len, 6);
  EXPECT_STREQ(out_buffer.data(),
               "62f1fe082ac0         vcvtqsi2ss xmm0,xmm0,rax");
}

// REX2 is decoded in every build, not just with V8_ENABLE_APX_F, so these raw
// encodings are covered by the default configuration too.
TEST_F(DisasmX64Test, REX2ExtendedGPRs) {
  struct {
    std::vector<uint8_t> bytes;
    const char* expected;
  } cases[] = {
      // push/pop: REX2.W selects the PPX hint.
      {{0xd5, 0x10, 0x50}, "pushq r16"},
      {{0xd5, 0x19, 0x57}, "pushpq r31"},
      {{0xd5, 0x11, 0x58}, "popq r24"},
      // Register-direct mov, R4/R3/B4/B3 combinations.
      {{0xd5, 0x49, 0x8b, 0xc0}, "movq r16,r8"},
      {{0xd5, 0x55, 0x8b, 0xf8}, "movl r31,r24"},
      {{0xd5, 0x10, 0x8b, 0xc0}, "movl rax,r16"},
      // 0x66 selects a 16-bit operand size.
      {{0x66, 0xd5, 0x40, 0x8b, 0xc8}, "movw r17,rax"},
      // Memory operands: B4 extends the base, X4 the index. r20 is a valid
      // index even though it shares rsp's encoding.
      {{0xd5, 0x78, 0x8b, 0x44, 0xa1, 0x08}, "movq r16,[r17+r20*4+0x8]"},
      {{0xd5, 0x5d, 0x89, 0x38}, "movq [r24],r31"},
      // Other map 0 opcodes go through the legacy decoder.
      {{0xd5, 0x58, 0x03, 0xc1}, "addq r16,r17"},
      // Opcodes that encode the register in their low bits.
      {{0xd5, 0x18, 0x90}, "xchgq rax,r16"},
      {{0xd5, 0x10, 0xb0, 0x05}, "movb r16l,5"},
      // Map 1: REX2.M0 replaces the 0x0F escape byte.
      {{0xd5, 0xd0, 0xb6, 0xc1}, "movzxbl r16,r17"},
      {{0xd5, 0x98, 0xc8}, "bswapq r16"},
      {{0xd5, 0x90, 0x94, 0xc0}, "setzl r16l"},
      // R4/B4 only extend GPRs; legacy SSE xmm operands ignore them.
      {{0x66, 0xd5, 0xc0, 0x6f, 0xc1}, "movdqa xmm0,xmm1"},
      {{0xd5, 0x90, 0x28, 0xc1}, "movaps xmm0,xmm1"},
      // R4 is ignored where ModRM.reg is an opcode extension.
      {{0xd5, 0x40, 0x8f, 0x00}, "pop [rax]"},
      {{0x66, 0xd5, 0xc0, 0x71, 0xd0, 0x05}, "psrlw xmm0,5"},
      {{0xd5, 0x48, 0xf7, 0xd0}, "notq rax"},
      {{0xd5, 0x48, 0x83, 0xc0, 0x05}, "addq rax,0x5"},
      {{0xd5, 0x40, 0xff, 0xc0}, "incl rax"},
      {{0xd5, 0x40, 0xfe, 0xc8}, "decb al"},
      {{0xd5, 0xc8, 0xba, 0xe8, 0x05}, "bts rax,5"},
      // Memory-operand setcc consumes the whole operand.
      {{0xd5, 0x80, 0x94, 0x05, 0x11, 0x22, 0x33, 0x44},
       "setzl [rip+0x44332211]"},
      // JMPABS ignores all REX2 payload bits but M0 and W.
      {{0xd5, 0x10, 0xa1, 0xf0, 0xde, 0xbc, 0x9a, 0x78, 0x56, 0x34, 0x12},
       "jmpabs 0x123456789abcdef0"},
  };

  disasm::NameConverter converter;
  disasm::Disassembler disassembler(converter);
  std::array<char, 128> out_buffer;
  for (auto& c : cases) {
    int len = disassembler.InstructionDecode(out_buffer, c.bytes.data());
    EXPECT_EQ(len, static_cast<int>(c.bytes.size())) << c.expected;
    std::string actual(out_buffer.data());
    // Skip the hex dump and its padding; it is longer than the usual 20
    // characters for instructions over 10 bytes (e.g. jmpabs).
    size_t text = actual.find_first_not_of(' ', actual.find(' '));
    EXPECT_EQ(actual.substr(text), c.expected);
  }
  // Opcodes that are #UD with REX2 are reported as unimplemented.
  std::vector<uint8_t> undefined[] = {
      {0xd5, 0x00, 0x0f, 0x38, 0x00, 0xc0},        // map 0 0x0F escape
      {0xd5, 0x00, 0x40},                          // map 0 row 4
      {0xd5, 0x00, 0x74, 0x00},                    // map 0 row 7 (jcc rel8)
      {0xd5, 0x80, 0x84, 0x00, 0x00, 0x00, 0x00},  // map 1 row 8 (jcc rel32)
      {0xd5, 0x80, 0x38, 0x00, 0xc0},              // map 1 row 3
      {0xd5, 0x00, 0x66, 0x90},                    // prefix after REX2
      {0xd5, 0x00, 0xc5, 0xf8, 0x77},              // VEX after REX2
      {0xd5, 0x00, 0xd5, 0x00, 0x90},              // REX2 after REX2
      // JMPABS with W=1, or with a 66/67/F2/F3 prefix.
      {0xd5, 0x08, 0xa1, 0, 0, 0, 0, 0, 0, 0, 0},
      {0x66, 0xd5, 0x00, 0xa1, 0, 0, 0, 0, 0, 0, 0, 0},
      {0xf3, 0xd5, 0x00, 0xa1, 0, 0, 0, 0, 0, 0, 0, 0},
      // F7 /1 is undefined; must not print a null mnemonic.
      {0xf7, 0xc8, 0x00, 0x00, 0x00, 0x00},
  };
  for (std::vector<uint8_t>& bytes : undefined) {
    disasm::Disassembler d(
        converter, disasm::Disassembler::kContinueOnUnimplementedOpcode);
    d.InstructionDecode(out_buffer, bytes.data());
    EXPECT_TRUE(d.hit_unimplemented_opcode()) << out_buffer.data();
  }
}

TEST_F(DisasmX64Test, DisasmX64) {
  HandleScope handle_scope(isolate());
  uint8_t buffer[8192];
  Assembler assm(AssemblerOptions{},
                 ExternalAssemblerBuffer(buffer, sizeof buffer));
  // Some instructions are tested in DisasmX64CheckOutput.

  // Calls

  Label L1, L2;
  __ bind(&L1);
  __ nop();
  __ call(&L1);
  __ call(&L2);
  __ nop();
  __ bind(&L2);
  __ call(rcx);
  __ nop();
  Handle<Code> ic = CreateDummyCode(isolate());
  __ call(ic, RelocInfo::CODE_TARGET);
  __ nop();

  __ jmp(&L1);
  __ jmp(Operand(rbx, rcx, times_4, 10000));
  __ jmp(ic, RelocInfo::CODE_TARGET);
  __ nop();

  Label Ljcc;
  __ nop();
  // long jumps
  __ j(overflow, &Ljcc);
  __ j(no_overflow, &Ljcc);
  __ j(below, &Ljcc);
  __ j(above_equal, &Ljcc);
  __ j(equal, &Ljcc);
  __ j(not_equal, &Ljcc);
  __ j(below_equal, &Ljcc);
  __ j(above, &Ljcc);
  __ j(sign, &Ljcc);
  __ j(not_sign, &Ljcc);
  __ j(parity_even, &Ljcc);
  __ j(parity_odd, &Ljcc);
  __ j(less, &Ljcc);
  __ j(greater_equal, &Ljcc);
  __ j(less_equal, &Ljcc);
  __ j(greater, &Ljcc);
  __ nop();
  __ bind(&Ljcc);
  // short jumps
  __ j(overflow, &Ljcc);
  __ j(no_overflow, &Ljcc);
  __ j(below, &Ljcc);
  __ j(above_equal, &Ljcc);
  __ j(equal, &Ljcc);
  __ j(not_equal, &Ljcc);
  __ j(below_equal, &Ljcc);
  __ j(above, &Ljcc);
  __ j(sign, &Ljcc);
  __ j(not_sign, &Ljcc);
  __ j(parity_even, &Ljcc);
  __ j(parity_odd, &Ljcc);
  __ j(less, &Ljcc);
  __ j(greater_equal, &Ljcc);
  __ j(less_equal, &Ljcc);
  __ j(greater, &Ljcc);

  // AVX2 instruction
  {
    if (CpuFeatures::IsSupported(AVX2)) {
      CpuFeatureScope scope(&assm, AVX2);
      __ vbroadcastss(xmm1, xmm2);
#define EMIT_AVX2_BROADCAST(instruction, notUsed1, notUsed2, notUsed3, \
                            notUsed4)                                  \
  __ instruction(xmm0, xmm1);                                          \
  __ instruction(xmm0, Operand(rbx, rcx, times_4, 10000));
      AVX2_BROADCAST_LIST(EMIT_AVX2_BROADCAST)
    }
  }

  // FMA3 instruction
  {
    if (CpuFeatures::IsSupported(FMA3)) {
      CpuFeatureScope scope(&assm, FMA3);
#define EMIT_FMA(instr, notUsed1, notUsed2, notUsed3, notUsed4, notUsed5) \
  __ instr(xmm9, xmm10, xmm11);                                           \
  __ instr(xmm9, xmm10, Operand(rbx, rcx, times_4, 10000));
      FMA_INSTRUCTION_LIST(EMIT_FMA)
#undef EMIT_FMA
    }
  }

  // F16C instruction
  {
    if (CpuFeatures::IsSupported(F16C)) {
      CpuFeatureScope scope(&assm, F16C);
      __ vcvtph2ps(ymm0, xmm1);
      __ vcvtph2ps(xmm2, xmm3);
      __ vcvtps2ph(xmm4, ymm5, 0);
      __ vcvtps2ph(xmm6, xmm7, 0);
    }
  }

  // BMI1 instructions
  {
    if (CpuFeatures::IsSupported(BMI1)) {
      CpuFeatureScope scope(&assm, BMI1);
      __ andnq(rax, rbx, rcx);
      __ andnq(rax, rbx, Operand(rbx, rcx, times_4, 10000));
      __ andnl(rax, rbx, rcx);
      __ andnl(rax, rbx, Operand(rbx, rcx, times_4, 10000));
      __ bextrq(rax, rbx, rcx);
      __ bextrq(rax, Operand(rbx, rcx, times_4, 10000), rbx);
      __ bextrl(rax, rbx, rcx);
      __ bextrl(rax, Operand(rbx, rcx, times_4, 10000), rbx);
      __ blsiq(rax, rbx);
      __ blsiq(rax, Operand(rbx, rcx, times_4, 10000));
      __ blsil(rax, rbx);
      __ blsil(rax, Operand(rbx, rcx, times_4, 10000));
      __ blsmskq(rax, rbx);
      __ blsmskq(rax, Operand(rbx, rcx, times_4, 10000));
      __ blsmskl(rax, rbx);
      __ blsmskl(rax, Operand(rbx, rcx, times_4, 10000));
      __ blsrq(rax, rbx);
      __ blsrq(rax, Operand(rbx, rcx, times_4, 10000));
      __ blsrl(rax, rbx);
      __ blsrl(rax, Operand(rbx, rcx, times_4, 10000));
      __ tzcntq(rax, rbx);
      __ tzcntq(rax, Operand(rbx, rcx, times_4, 10000));
      __ tzcntl(rax, rbx);
      __ tzcntl(rax, Operand(rbx, rcx, times_4, 10000));
    }
  }

  // LZCNT instructions
  {
    if (CpuFeatures::IsSupported(LZCNT)) {
      CpuFeatureScope scope(&assm, LZCNT);
      __ lzcntq(rax, rbx);
      __ lzcntq(rax, Operand(rbx, rcx, times_4, 10000));
      __ lzcntl(rax, rbx);
      __ lzcntl(rax, Operand(rbx, rcx, times_4, 10000));
    }
  }

  // POPCNT instructions
  {
    if (CpuFeatures::IsSupported(POPCNT)) {
      CpuFeatureScope scope(&assm, POPCNT);
      __ popcntq(rax, rbx);
      __ popcntq(rax, Operand(rbx, rcx, times_4, 10000));
      __ popcntl(rax, rbx);
      __ popcntl(rax, Operand(rbx, rcx, times_4, 10000));
    }
  }

  // BMI2 instructions
  {
    if (CpuFeatures::IsSupported(BMI2)) {
      CpuFeatureScope scope(&assm, BMI2);
      __ bzhiq(rax, rbx, rcx);
      __ bzhiq(rax, Operand(rbx, rcx, times_4, 10000), rbx);
      __ bzhil(rax, rbx, rcx);
      __ bzhil(rax, Operand(rbx, rcx, times_4, 10000), rbx);
      __ mulxq(rax, rbx, rcx);
      __ mulxq(rax, rbx, Operand(rbx, rcx, times_4, 10000));
      __ mulxl(rax, rbx, rcx);
      __ mulxl(rax, rbx, Operand(rbx, rcx, times_4, 10000));
      __ pdepq(rax, rbx, rcx);
      __ pdepq(rax, rbx, Operand(rbx, rcx, times_4, 10000));
      __ pdepl(rax, rbx, rcx);
      __ pdepl(rax, rbx, Operand(rbx, rcx, times_4, 10000));
      __ pextq(rax, rbx, rcx);
      __ pextq(rax, rbx, Operand(rbx, rcx, times_4, 10000));
      __ pextl(rax, rbx, rcx);
      __ pextl(rax, rbx, Operand(rbx, rcx, times_4, 10000));
      __ sarxq(rax, rbx, rcx);
      __ sarxq(rax, Operand(rbx, rcx, times_4, 10000), rbx);
      __ sarxl(rax, rbx, rcx);
      __ sarxl(rax, Operand(rbx, rcx, times_4, 10000), rbx);
      __ shlxq(rax, rbx, rcx);
      __ shlxq(rax, Operand(rbx, rcx, times_4, 10000), rbx);
      __ shlxl(rax, rbx, rcx);
      __ shlxl(rax, Operand(rbx, rcx, times_4, 10000), rbx);
      __ shrxq(rax, rbx, rcx);
      __ shrxq(rax, Operand(rbx, rcx, times_4, 10000), rbx);
      __ shrxl(rax, rbx, rcx);
      __ shrxl(rax, Operand(rbx, rcx, times_4, 10000), rbx);
      __ rorxq(rax, rbx, 63);
      __ rorxq(rax, Operand(rbx, rcx, times_4, 10000), 63);
      __ rorxl(rax, rbx, 31);
      __ rorxl(rax, Operand(rbx, rcx, times_4, 10000), 31);
    }
  }

  // xchg.
  {
    __ xchgb(rax, Operand(rax, 8));
    __ xchgw(rax, Operand(rbx, 8));
    __ xchgq(rax, rax);
    __ xchgq(rax, rbx);
    __ xchgq(rbx, rbx);
    __ xchgq(rbx, Operand(rsp, 12));
  }

  // cmpxchg.
  {
    __ cmpxchgb(Operand(rsp, 12), rax);
    __ cmpxchgw(Operand(rbx, rcx, times_4, 10000), rax);
    __ cmpxchgl(Operand(rbx, rcx, times_4, 10000), rax);
    __ cmpxchgq(Operand(rbx, rcx, times_4, 10000), rax);
  }

  // xadd.
  {
    __ xaddb(Operand(rsp, 12), rax);
    __ xaddw(Operand(rsp, 12), rax);
    __ xaddl(Operand(rsp, 12), rax);
    __ xaddq(Operand(rsp, 12), rax);
    __ xaddb(Operand(rbx, rcx, times_4, 10000), rax);
    __ xaddw(Operand(rbx, rcx, times_4, 10000), rax);
    __ xaddl(Operand(rbx, rcx, times_4, 10000), rax);
    __ xaddq(Operand(rbx, rcx, times_4, 10000), rax);
  }

  // lock prefix.
  {
    __ lock();
    __ cmpxchgl(Operand(rsp, 12), rbx);

    __ lock();
    __ xchgw(rax, Operand(rcx, 8));
  }

  // Nop instructions
  for (int i = 0; i < 16; i++) {
    __ Nop(i);
  }

  __ mfence();
  __ lfence();
  __ pause();
  __ stmxcsr(Operand(rsp, 0));
  __ ret(0);

  CodeDesc desc;
  assm.GetCode(isolate(), &desc);
  Handle<Code> code =
      Factory::CodeBuilder(isolate(), desc, CodeKind::FOR_TESTING).Build();
  USE(code);
#ifdef OBJECT_PRINT
  StdoutStream os;
  Print(*code, os);
  Address begin = code->instruction_start();
  Address end = code->instruction_start();
  disasm::Disassembler::Disassemble(stdout, reinterpret_cast<uint8_t*>(begin),
                                    reinterpret_cast<uint8_t*>(end));
#endif
}

constexpr int kAssemblerBufferSize = 8192;

// Helper to package up all the required classes for disassembling into a
// buffer using |InstructionDecode|.
struct DisassemblerTester {
  DisassemblerTester()
      : assm_(AssemblerOptions{},
              ExternalAssemblerBuffer(buffer_, sizeof(buffer_))),
        disasm(converter_) {}

  std::string InstructionDecode() {
    disasm.InstructionDecode(disasm_buffer, buffer_ + prev_offset);
    return std::string{disasm_buffer.data()};
  }

  int pc_offset() { return assm_.pc_offset(); }

  Assembler* assm() { return &assm_; }

  uint8_t buffer_[kAssemblerBufferSize];
  Assembler assm_;
  disasm::NameConverter converter_;
  disasm::Disassembler disasm;
  std::array<char, 128> disasm_buffer;
  int prev_offset = 0;
};

// Helper macro to compare the disassembly of an assembler function call with
// the expected disassembly output. We reuse |Assembler|, so we need to keep
// track of the offset into |buffer| which the Assembler has used, and
// disassemble the instruction at that offset.
// Requires a DisassemblerTester named t.
#define COMPARE(str, ASM)        \
  t.prev_offset = t.pc_offset(); \
  t.assm_.ASM;                   \
  CHECK_EQ(str, t.InstructionDecode());

// Tests that compares the checks the disassembly output with an expected
// string.
TEST_F(DisasmX64Test, DisasmX64CheckOutput) {
  DisassemblerTester t;

  // Short immediate instructions
  COMPARE("48054e61bc00         REX.W add rax,0xbc614e",
          addq(rax, Immediate(12345678)));
  COMPARE("480d4e61bc00         REX.W or rax,0xbc614e",
          orq(rax, Immediate(12345678)));
  COMPARE("482d4e61bc00         REX.W sub rax,0xbc614e",
          subq(rax, Immediate(12345678)));
  COMPARE("48354e61bc00         REX.W xor rax,0xbc614e",
          xorq(rax, Immediate(12345678)));
  COMPARE("48254e61bc00         REX.W and rax,0xbc614e",
          andq(rax, Immediate(12345678)));
  COMPARE("488b1c4c             REX.W movq rbx,[rsp+rcx*2]",
          movq(rbx, Operand(rsp, rcx, times_2, 0)));  // [rsp+rcx*2);
  COMPARE("4803d3               REX.W addq rdx,rbx", addq(rdx, rbx));
  COMPARE("480313               REX.W addq rdx,[rbx]",
          addq(rdx, Operand(rbx, 0)));
  COMPARE("48035310             REX.W addq rdx,[rbx+0x10]",
          addq(rdx, Operand(rbx, 16)));
  COMPARE("480393cf070000       REX.W addq rdx,[rbx+0x7cf]",
          addq(rdx, Operand(rbx, 1999)));
  COMPARE("480353fc             REX.W addq rdx,[rbx-0x4]",
          addq(rdx, Operand(rbx, -4)));
  COMPARE("48039331f8ffff       REX.W addq rdx,[rbx-0x7cf]",
          addq(rdx, Operand(rbx, -1999)));
  COMPARE("48031424             REX.W addq rdx,[rsp]",
          addq(rdx, Operand(rsp, 0)));
  COMPARE("4803542410           REX.W addq rdx,[rsp+0x10]",
          addq(rdx, Operand(rsp, 16)));
  COMPARE("48039424cf070000     REX.W addq rdx,[rsp+0x7cf]",
          addq(rdx, Operand(rsp, 1999)));
  COMPARE("48035424fc           REX.W addq rdx,[rsp-0x4]",
          addq(rdx, Operand(rsp, -4)));
  COMPARE("4803942431f8ffff     REX.W addq rdx,[rsp-0x7cf]",
          addq(rdx, Operand(rsp, -1999)));
  COMPARE("4803348d00000000     REX.W addq rsi,[rcx*4+0x0]",
          addq(rsi, Operand(rcx, times_4, 0)));
  COMPARE("4803348d18000000     REX.W addq rsi,[rcx*4+0x18]",
          addq(rsi, Operand(rcx, times_4, 24)));
  COMPARE("4803348dfcffffff     REX.W addq rsi,[rcx*4-0x4]",
          addq(rsi, Operand(rcx, times_4, -4)));
  COMPARE("4803348d31f8ffff     REX.W addq rsi,[rcx*4-0x7cf]",
          addq(rsi, Operand(rcx, times_4, -1999)));
  COMPARE("48037c8d00           REX.W addq rdi,[rbp+rcx*4+0x0]",
          addq(rdi, Operand(rbp, rcx, times_4, 0)));
  COMPARE("48037c8d0c           REX.W addq rdi,[rbp+rcx*4+0xc]",
          addq(rdi, Operand(rbp, rcx, times_4, 12)));
  COMPARE("48037c8df8           REX.W addq rdi,[rbp+rcx*4-0x8]",
          addq(rdi, Operand(rbp, rcx, times_4, -8)));
  COMPARE("4803bc8d61f0ffff     REX.W addq rdi,[rbp+rcx*4-0xf9f]",
          addq(rdi, Operand(rbp, rcx, times_4, -3999)));
  COMPARE("4883448d0c0c         REX.W addq [rbp+rcx*4+0xc],0xc",
          addq(Operand(rbp, rcx, times_4, 12), Immediate(12)));

  COMPARE("0fc8                 bswapl rax", bswapl(rax));
  COMPARE("410fc8               bswapl r8", bswapl(r8));
  COMPARE("480fcf               REX.W bswapq rdi", bswapq(rdi));
  COMPARE("410fbdc7             bsrl rax,r15", bsrl(rax, r15));
  COMPARE("440fbd0ccd0f670100   bsrl r9,[rcx*8+0x1670f]",
          bsrl(r9, Operand(rcx, times_8, 91919)));

  COMPARE("90                   nop", nop());
  COMPARE("4883c30c             REX.W addq rbx,0xc", addq(rbx, Immediate(12)));
  COMPARE("4883e203             REX.W andq rdx,0x3", andq(rdx, Immediate(3)));
  COMPARE("4823542404           REX.W andq rdx,[rsp+0x4]",
          andq(rdx, Operand(rsp, 4)));
  COMPARE("4883fa03             REX.W cmpq rdx,0x3", cmpq(rdx, Immediate(3)));
  COMPARE("483b542404           REX.W cmpq rdx,[rsp+0x4]",
          cmpq(rdx, Operand(rsp, 4)));
  COMPARE("48817c8d00e8030000   REX.W cmpq [rbp+rcx*4+0x0],0x3e8",
          cmpq(Operand(rbp, rcx, times_4, 0), Immediate(1000)));
  COMPARE("3a5c4d00             cmpb bl,[rbp+rcx*2+0x0]",
          cmpb(rbx, Operand(rbp, rcx, times_2, 0)));
  COMPARE("385c4d00             cmpb [rbp+rcx*2+0x0],bl",
          cmpb(Operand(rbp, rcx, times_2, 0), rbx));
  COMPARE("4883ca03             REX.W orq rdx,0x3", orq(rdx, Immediate(3)));
  COMPARE("4883f203             REX.W xorq rdx,0x3", xorq(rdx, Immediate(3)));
  COMPARE("90                   nop", nop());
  COMPARE("0fa2                 cpuid", cpuid());
  COMPARE("0fbe11               movsxbl rdx,[rcx]",
          movsxbl(rdx, Operand(rcx, 0)));
  COMPARE("480fbe11             REX.W movsxbq rdx,[rcx]",
          movsxbq(rdx, Operand(rcx, 0)));
  COMPARE("0fbf11               movsxwl rdx,[rcx]",
          movsxwl(rdx, Operand(rcx, 0)));
  COMPARE("480fbf11             REX.W movsxwq rdx,[rcx]",
          movsxwq(rdx, Operand(rcx, 0)));
  COMPARE("0fb611               movzxbl rdx,[rcx]",
          movzxbl(rdx, Operand(rcx, 0)));
  COMPARE("0fb711               movzxwl rdx,[rcx]",
          movzxwl(rdx, Operand(rcx, 0)));
  COMPARE("0fb611               movzxbl rdx,[rcx]",
          movzxbq(rdx, Operand(rcx, 0)));
  COMPARE("0fb711               movzxwl rdx,[rcx]",
          movzxwq(rdx, Operand(rcx, 0)));

  COMPARE("480fafd1             REX.W imulq rdx,rcx", imulq(rdx, rcx));
  COMPARE("480fa5ca             REX.W shld rdx,rcx,cl", shld(rdx, rcx));
  COMPARE("480fadca             REX.W shrd rdx,rcx,cl", shrd(rdx, rcx));
  COMPARE("48d1648764           REX.W shlq [rdi+rax*4+0x64],1",
          shlq(Operand(rdi, rax, times_4, 100), Immediate(1)));
  COMPARE("48c164876406         REX.W shlq [rdi+rax*4+0x64],6",
          shlq(Operand(rdi, rax, times_4, 100), Immediate(6)));
  COMPARE("49d127               REX.W shlq [r15],1",
          shlq(Operand(r15, 0), Immediate(1)));
  COMPARE("49c12706             REX.W shlq [r15],6",
          shlq(Operand(r15, 0), Immediate(6)));
  COMPARE("49d327               REX.W shlq [r15],cl", shlq_cl(Operand(r15, 0)));
  COMPARE("49d327               REX.W shlq [r15],cl", shlq_cl(Operand(r15, 0)));
  COMPARE("48d3648764           REX.W shlq [rdi+rax*4+0x64],cl",
          shlq_cl(Operand(rdi, rax, times_4, 100)));
  COMPARE("48d3648764           REX.W shlq [rdi+rax*4+0x64],cl",
          shlq_cl(Operand(rdi, rax, times_4, 100)));
  COMPARE("48d1e2               REX.W shlq rdx,1", shlq(rdx, Immediate(1)));
  COMPARE("48c1e206             REX.W shlq rdx,6", shlq(rdx, Immediate(6)));
  COMPARE("d1648764             shll [rdi+rax*4+0x64],1",
          shll(Operand(rdi, rax, times_4, 100), Immediate(1)));
  COMPARE("c164876406           shll [rdi+rax*4+0x64],6",
          shll(Operand(rdi, rax, times_4, 100), Immediate(6)));
  COMPARE("41d127               shll [r15],1",
          shll(Operand(r15, 0), Immediate(1)));
  COMPARE("41c12706             shll [r15],6",
          shll(Operand(r15, 0), Immediate(6)));
  COMPARE("41d327               shll [r15],cl", shll_cl(Operand(r15, 0)));
  COMPARE("41d327               shll [r15],cl", shll_cl(Operand(r15, 0)));
  COMPARE("d3648764             shll [rdi+rax*4+0x64],cl",
          shll_cl(Operand(rdi, rax, times_4, 100)));
  COMPARE("d3648764             shll [rdi+rax*4+0x64],cl",
          shll_cl(Operand(rdi, rax, times_4, 100)));
  COMPARE("d1e2                 shll rdx,1", shll(rdx, Immediate(1)));
  COMPARE("c1e206               shll rdx,6", shll(rdx, Immediate(6)));
  COMPARE("480fa30a             REX.W bt [rdx],rcx", btq(Operand(rdx, 0), rcx));
  COMPARE("490fa3cb             REX.W bt r11,rcx", btq(r11, rcx));
  COMPARE("0fa3c8               bt rax,rcx", btl(rax, rcx));
  COMPARE("480fab0a             REX.W bts [rdx],rcx",
          btsq(Operand(rdx, 0), rcx));
  COMPARE("480fab0c8b           REX.W bts [rbx+rcx*4],rcx",
          btsq(Operand(rbx, rcx, times_4, 0), rcx));
  COMPARE("480fbae90d           REX.W bts rcx,13", btsq(rcx, Immediate(13)));
  COMPARE("480fbaf10d           REX.W btr rcx,13", btrq(rcx, Immediate(13)));
  COMPARE("6a0c                 push 0xc", pushq(Immediate(12)));
  COMPARE("68a05b0000           push 0x5ba0", pushq(Immediate(23456)));
  COMPARE("51                   push rcx", pushq(rcx));
  COMPARE("56                   push rsi", pushq(rsi));
  COMPARE("ff75f0               push [rbp-0x10]",
          pushq(Operand(rbp, StandardFrameConstants::kFunctionOffset)));
  COMPARE("ff348b               push [rbx+rcx*4]",
          pushq(Operand(rbx, rcx, times_4, 0)));
  COMPARE("ff348b               push [rbx+rcx*4]",
          pushq(Operand(rbx, rcx, times_4, 0)));
  COMPARE("ffb48b10270000       push [rbx+rcx*4+0x2710]",
          pushq(Operand(rbx, rcx, times_4, 10000)));
  COMPARE("5a                   pop rdx", popq(rdx));
  COMPARE("58                   pop rax", popq(rax));
  COMPARE("8f048b               pop [rbx+rcx*4]",
          popq(Operand(rbx, rcx, times_4, 0)));

  COMPARE("4803542410           REX.W addq rdx,[rsp+0x10]",
          addq(rdx, Operand(rsp, 16)));
  COMPARE("4803d1               REX.W addq rdx,rcx", addq(rdx, rcx));
  COMPARE("8a11                 movb dl,[rcx]", movb(rdx, Operand(rcx, 0)));
  COMPARE("b106                 movb cl,6", movb(rcx, Immediate(6)));
  COMPARE("88542410             movb [rsp+0x10],dl",
          movb(Operand(rsp, 16), rdx));
  COMPARE("6689542410           movw [rsp+0x10],rdx",
          movw(Operand(rsp, 16), rdx));
  COMPARE("90                   nop", nop());
  COMPARE("480fbf54240c         REX.W movsxwq rdx,[rsp+0xc]",
          movsxwq(rdx, Operand(rsp, 12)));
  COMPARE("480fbe54240c         REX.W movsxbq rdx,[rsp+0xc]",
          movsxbq(rdx, Operand(rsp, 12)));
  COMPARE("486354240c           REX.W movsxlq rdx,[rsp+0xc]",
          movsxlq(rdx, Operand(rsp, 12)));
  COMPARE("0fb754240c           movzxwl rdx,[rsp+0xc]",
          movzxwq(rdx, Operand(rsp, 12)));
  COMPARE("0fb654240c           movzxbl rdx,[rsp+0xc]",
          movzxbq(rdx, Operand(rsp, 12)));
  COMPARE("90                   nop", nop());
  COMPARE("48c7c287d61200       REX.W movq rdx,0x12d687",
          movq(rdx, Immediate(1234567)));
  COMPARE("488b54240c           REX.W movq rdx,[rsp+0xc]",
          movq(rdx, Operand(rsp, 12)));
  COMPARE("48c7848b1027000039300000 REX.W movq [rbx+rcx*4+0x2710],0x3039",
          movq(Operand(rbx, rcx, times_4, 10000), Immediate(12345)));
  COMPARE("4889948b10270000     REX.W movq [rbx+rcx*4+0x2710],rdx",
          movq(Operand(rbx, rcx, times_4, 10000), rdx));
  COMPARE("90                   nop", nop());
  COMPARE("feca                 decb dl", decb(rdx));
  COMPARE("fe480a               decb [rax+0xa]", decb(Operand(rax, 10)));
  COMPARE("fe8c8b10270000       decb [rbx+rcx*4+0x2710]",
          decb(Operand(rbx, rcx, times_4, 10000)));
  COMPARE("48ffca               REX.W decq rdx", decq(rdx));
  COMPARE("99                   cdql", cdq());

  COMPARE("f3ab                 rep stosl", repstosl());
  COMPARE("f348ab               REX.W rep stosq", repstosq());

  COMPARE("48f7fa               REX.W idivq rdx", idivq(rdx));
  COMPARE("f7e2                 mull rdx", mull(rdx));
  COMPARE("48f7e2               REX.W mulq rdx", mulq(rdx));

  COMPARE("f6da                 negb rdx", negb(rdx));
  COMPARE("41f6da               negb r10", negb(r10));
  COMPARE("66f7da               negw rdx", negw(rdx));
  COMPARE("f7da                 negl rdx", negl(rdx));
  COMPARE("48f7da               REX.W negq rdx", negq(rdx));
  COMPARE("f65c240c             negb [rsp+0xc]", negb(Operand(rsp, 12)));
  COMPARE("66f75c240c           negw [rsp+0xc]", negw(Operand(rsp, 12)));
  COMPARE("f75c240c             negl [rsp+0xc]", negl(Operand(rsp, 12)));
  COMPARE("f65c240c             negb [rsp+0xc]", negb(Operand(rsp, 12)));

  COMPARE("48f7d2               REX.W notq rdx", notq(rdx));
  COMPARE("4885948b10270000     REX.W testq rdx,[rbx+rcx*4+0x2710]",
          testq(Operand(rbx, rcx, times_4, 10000), rdx));

  COMPARE("48f7ac8b10270000     REX.W imulq [rbx+rcx*4+0x2710]",
          imulq(Operand(rbx, rcx, times_4, 10000)));
  Label imul_rip;
  t.assm_.bind(&imul_rip);
  COMPARE("48f72df9ffffff       REX.W imulq [rip+0xfffffff9]",
          imulq(Operand(&imul_rip)));
  COMPARE("48f729               REX.W imulq [rcx]", imulq(Operand(rcx, 0)));
  COMPARE("48f72c24             REX.W imulq [rsp]", imulq(Operand(rsp, 0)));
  COMPARE("48f72c39             REX.W imulq [rcx+rdi*1]",
          imulq(Operand(rcx, rdi, times_1, 0)));
  COMPARE("48f72c7d00000000     REX.W imulq [rdi*2+0x0]",
          imulq(Operand(rdi, times_2, 0)));
  COMPARE("486bd10c             REX.W imulq rdx,rcx,0xc",
          imulq(rdx, rcx, Immediate(12)));
  COMPARE("4869d1e8030000       REX.W imulq rdx,rcx,0x3e8",
          imulq(rdx, rcx, Immediate(1000)));
  COMPARE("480faf948b10270000   REX.W imulq rdx,[rbx+rcx*4+0x2710]",
          imulq(rdx, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("486b948b102700000c   REX.W imulq rdx,[rbx+rcx*4+0x2710],0xc",
          imulq(rdx, Operand(rbx, rcx, times_4, 10000), Immediate(12)));
  COMPARE("4869948b10270000e8030000 REX.W imulq rdx,[rbx+rcx*4+0x2710],0x3e8",
          imulq(rdx, Operand(rbx, rcx, times_4, 10000), Immediate(1000)));
  COMPARE("446bf90c             imull r15,rcx,0xc",
          imull(r15, rcx, Immediate(12)));
  COMPARE("4469f9e8030000       imull r15,rcx,0x3e8",
          imull(r15, rcx, Immediate(1000)));
  COMPARE("440fafbc8b10270000   imull r15,[rbx+rcx*4+0x2710]",
          imull(r15, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("446bbc8b102700000c   imull r15,[rbx+rcx*4+0x2710],0xc",
          imull(r15, Operand(rbx, rcx, times_4, 10000), Immediate(12)));
  COMPARE("4469bc8b10270000e8030000 imull r15,[rbx+rcx*4+0x2710],0x3e8",
          imull(r15, Operand(rbx, rcx, times_4, 10000), Immediate(1000)));

  COMPARE("48ffc2               REX.W incq rdx", incq(rdx));
  COMPARE("48ff848b10270000     REX.W incq [rbx+rcx*4+0x2710]",
          incq(Operand(rbx, rcx, times_4, 10000)));
  COMPARE("ffb48b10270000       push [rbx+rcx*4+0x2710]",
          pushq(Operand(rbx, rcx, times_4, 10000)));
  COMPARE("8f848b10270000       pop [rbx+rcx*4+0x2710]",
          popq(Operand(rbx, rcx, times_4, 10000)));
  COMPARE("ffa48b10270000       jmp [rbx+rcx*4+0x2710]",
          jmp(Operand(rbx, rcx, times_4, 10000)));

  COMPARE("488d948b10270000     REX.W leaq rdx,[rbx+rcx*4+0x2710]",
          leaq(rdx, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("4881ca39300000       REX.W orq rdx,0x3039",
          orq(rdx, Immediate(12345)));
  COMPARE("480b948b10270000     REX.W orq rdx,[rbx+rcx*4+0x2710]",
          orq(rdx, Operand(rbx, rcx, times_4, 10000)));

  COMPARE("48d1d2               REX.W rclq rdx,1", rclq(rdx, Immediate(1)));
  COMPARE("48c1d207             REX.W rclq rdx,7", rclq(rdx, Immediate(7)));
  COMPARE("48d1da               REX.W rcrq rdx,1", rcrq(rdx, Immediate(1)));
  COMPARE("48c1da07             REX.W rcrq rdx,7", rcrq(rdx, Immediate(7)));
  COMPARE("48d1fa               REX.W sarq rdx,1", sarq(rdx, Immediate(1)));
  COMPARE("48c1fa06             REX.W sarq rdx,6", sarq(rdx, Immediate(6)));
  COMPARE("48d3fa               REX.W sarq rdx,cl", sarq_cl(rdx));
  COMPARE("481bd3               REX.W sbbq rdx,rbx", sbbq(rdx, rbx));
  COMPARE("480fa5da             REX.W shld rdx,rbx,cl", shld(rdx, rbx));
  COMPARE("48d1e2               REX.W shlq rdx,1", shlq(rdx, Immediate(1)));
  COMPARE("48c1e206             REX.W shlq rdx,6", shlq(rdx, Immediate(6)));
  COMPARE("48d3e2               REX.W shlq rdx,cl", shlq_cl(rdx));
  COMPARE("480fadda             REX.W shrd rdx,rbx,cl", shrd(rdx, rbx));
  COMPARE("48d1ea               REX.W shrq rdx,1", shrq(rdx, Immediate(1)));
  COMPARE("48c1ea07             REX.W shrq rdx,7", shrq(rdx, Immediate(7)));
  COMPARE("48d3ea               REX.W shrq rdx,cl", shrq_cl(rdx));

  COMPARE("4883c30c             REX.W addq rbx,0xc", addq(rbx, Immediate(12)));
  COMPARE("4883848a102700000c   REX.W addq [rdx+rcx*4+0x2710],0xc",
          addq(Operand(rdx, rcx, times_4, 10000), Immediate(12)));
  COMPARE("4881e339300000       REX.W andq rbx,0x3039",
          andq(rbx, Immediate(12345)));

  COMPARE("4881fb39300000       REX.W cmpq rbx,0x3039",
          cmpq(rbx, Immediate(12345)));
  COMPARE("4883fb0c             REX.W cmpq rbx,0xc", cmpq(rbx, Immediate(12)));
  COMPARE("4883bc8a102700000c   REX.W cmpq [rdx+rcx*4+0x2710],0xc",
          cmpq(Operand(rdx, rcx, times_4, 10000), Immediate(12)));
  COMPARE("3c64                 cmpb al,0x64", cmpb(rax, Immediate(100)));

  COMPARE("4881cb39300000       REX.W orq rbx,0x3039",
          orq(rbx, Immediate(12345)));
  COMPARE("4883eb0c             REX.W subq rbx,0xc", subq(rbx, Immediate(12)));
  COMPARE("4883ac8a102700000c   REX.W subq [rdx+rcx*4+0x2710],0xc",
          subq(Operand(rdx, rcx, times_4, 10000), Immediate(12)));
  COMPARE("2c80                 subb al,0x80", subb(rax, Immediate(128)));
  COMPARE("4881f339300000       REX.W xorq rbx,0x3039",
          xorq(rbx, Immediate(12345)));
  COMPARE("486bd10c             REX.W imulq rdx,rcx,0xc",
          imulq(rdx, rcx, Immediate(12)));
  COMPARE("4869d1e8030000       REX.W imulq rdx,rcx,0x3e8",
          imulq(rdx, rcx, Immediate(1000)));

  COMPARE("fc                   cldl", cld());

  COMPARE("482b948b10270000     REX.W subq rdx,[rbx+rcx*4+0x2710]",
          subq(rdx, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("482bd3               REX.W subq rdx,rbx", subq(rdx, rbx));

  COMPARE("66f7c23930           testw rdx,0x3039",
          testq(rdx, Immediate(12345)));
  COMPARE("488594cb10270000     REX.W testq rdx,[rbx+rcx*8+0x2710]",
          testq(Operand(rbx, rcx, times_8, 10000), rdx));
  COMPARE("849459e8030000       testb dl,[rcx+rbx*2+0x3e8]",
          testb(Operand(rcx, rbx, times_2, 1000), rdx));
  COMPARE("f640ec9a             testb [rax-0x14],0x9a",
          testb(Operand(rax, -20), Immediate(0x9A)));

  COMPARE("4881f239300000       REX.W xorq rdx,0x3039",
          xorq(rdx, Immediate(12345)));
  COMPARE("483394cb10270000     REX.W xorq rdx,[rbx+rcx*8+0x2710]",
          xorq(rdx, Operand(rbx, rcx, times_8, 10000)));
  COMPARE("f4                   hltl", hlt());
  COMPARE("cc                   int3l", int3());
  COMPARE("c3                   retl", ret(0));
  COMPARE("c20800               ret 0x8", ret(8));

  // 0xD9 instructions
  COMPARE("d9c1                 fld st1", fld(1));
  COMPARE("d9e8                 fld1", fld1());
  COMPARE("d9ee                 fldz", fldz());
  COMPARE("d9eb                 fldpi", fldpi());
  COMPARE("d9e1                 fabs", fabs());
  COMPARE("d9e0                 fchs", fchs());
  COMPARE("d9f8                 fprem", fprem());
  COMPARE("d9f5                 fprem1", fprem1());
  COMPARE("d9f7                 fincstp", fincstp());
  COMPARE("d9e4                 ftst", ftst());
  COMPARE("d9cb                 fxch st3", fxch(3));
  COMPARE("d9848b10270000       fld_s [rbx+rcx*4+0x2710]",
          fld_s(Operand(rbx, rcx, times_4, 10000)));
  COMPARE("d99c8b10270000       fstp_s [rbx+rcx*4+0x2710]",
          fstp_s(Operand(rbx, rcx, times_4, 10000)));
  COMPARE("ddc3                 ffree st3", ffree(3));
  COMPARE("dd848b10270000       fld_d [rbx+rcx*4+0x2710]",
          fld_d(Operand(rbx, rcx, times_4, 10000)));
  COMPARE("dd9c8b10270000       fstp_d [rbx+rcx*4+0x2710]",
          fstp_d(Operand(rbx, rcx, times_4, 10000)));
  COMPARE("db848b10270000       fild_s [rbx+rcx*4+0x2710]",
          fild_s(Operand(rbx, rcx, times_4, 10000)));
  COMPARE("db9c8b10270000       fistp_s [rbx+rcx*4+0x2710]",
          fistp_s(Operand(rbx, rcx, times_4, 10000)));
  COMPARE("dfac8b10270000       fild_d [rbx+rcx*4+0x2710]",
          fild_d(Operand(rbx, rcx, times_4, 10000)));
  COMPARE("dfbc8b10270000       fistp_d [rbx+rcx*4+0x2710]",
          fistp_d(Operand(rbx, rcx, times_4, 10000)));
  COMPARE("dfe0                 fnstsw_ax", fnstsw_ax());
  COMPARE("0fae1c24             stmxcsr [rsp]", stmxcsr(Operand(rsp, 0)));
  COMPARE("dcc3                 fadd st3", fadd(3));
  COMPARE("dceb                 fsub st3", fsub(3));
  COMPARE("dccb                 fmul st3", fmul(3));
  COMPARE("dcfb                 fdiv st3", fdiv(3));
  COMPARE("dec3                 faddp st3", faddp(3));
  COMPARE("deeb                 fsubp st3", fsubp(3));
  COMPARE("decb                 fmulp st3", fmulp(3));
  COMPARE("defb                 fdivp st3", fdivp(3));
  COMPARE("ded9                 fcompp", fcompp());
  COMPARE("9b                   fwaitl", fwait());
  COMPARE("d9fc                 frndint", frndint());
  COMPARE("dbe3                 fninit", fninit());

  COMPARE("480f4000             REX.W cmovoq rax,[rax]",
          cmovq(overflow, rax, Operand(rax, 0)));
  COMPARE("480f414001           REX.W cmovnoq rax,[rax+0x1]",
          cmovq(no_overflow, rax, Operand(rax, 1)));
  COMPARE("480f424002           REX.W cmovcq rax,[rax+0x2]",
          cmovq(below, rax, Operand(rax, 2)));
  COMPARE("480f434003           REX.W cmovncq rax,[rax+0x3]",
          cmovq(above_equal, rax, Operand(rax, 3)));
  COMPARE("480f4403             REX.W cmovzq rax,[rbx]",
          cmovq(equal, rax, Operand(rbx, 0)));
  COMPARE("480f454301           REX.W cmovnzq rax,[rbx+0x1]",
          cmovq(not_equal, rax, Operand(rbx, 1)));
  COMPARE("480f464302           REX.W cmovnaq rax,[rbx+0x2]",
          cmovq(below_equal, rax, Operand(rbx, 2)));
  COMPARE("480f474303           REX.W cmovaq rax,[rbx+0x3]",
          cmovq(above, rax, Operand(rbx, 3)));
  COMPARE("480f4801             REX.W cmovsq rax,[rcx]",
          cmovq(sign, rax, Operand(rcx, 0)));
  COMPARE("480f494101           REX.W cmovnsq rax,[rcx+0x1]",
          cmovq(not_sign, rax, Operand(rcx, 1)));
  COMPARE("480f4a4102           REX.W cmovpeq rax,[rcx+0x2]",
          cmovq(parity_even, rax, Operand(rcx, 2)));
  COMPARE("480f4b4103           REX.W cmovpoq rax,[rcx+0x3]",
          cmovq(parity_odd, rax, Operand(rcx, 3)));
  COMPARE("480f4c02             REX.W cmovlq rax,[rdx]",
          cmovq(less, rax, Operand(rdx, 0)));
  COMPARE("480f4d4201           REX.W cmovgeq rax,[rdx+0x1]",
          cmovq(greater_equal, rax, Operand(rdx, 1)));
  COMPARE("480f4e4202           REX.W cmovleq rax,[rdx+0x2]",
          cmovq(less_equal, rax, Operand(rdx, 2)));
  COMPARE("480f4f4203           REX.W cmovgq rax,[rdx+0x3]",
          cmovq(greater, rax, Operand(rdx, 3)));
  COMPARE("4180f803             cmpb r8l,0x3", cmpb(r8, Immediate(0x3)));
  COMPARE("6681fa1008           cmpw rdx,0x810", cmpw(rdx, Immediate(0x810)));
  COMPARE("4180e208             andb r10l,0x8", andb(r10, Immediate(0x8)));
  COMPARE("4181e1ff3f0000       andl r9,0x3fff", andl(r9, Immediate(0x3fff)));
  COMPARE("4183e30f             andl r11,0xf", andl(r11, Immediate(0xf)));
  COMPARE("4883c418             REX.W addq rsp,0x18",
          addq(rsp, Immediate(0x18)));
  COMPARE("4881c1cd000000       REX.W addq rcx,0xcd",
          addq(rcx, Immediate(0xcd)));
}

// This compares just the disassemble instruction (without the hex).
// Requires a |std::string actual| to be in scope.
// Hard coded offset of 21, the hex part is 20 bytes, plus a space. If and when
// the padding changes, this should be adjusted.
constexpr int kHexOffset = 21;
#define COMPARE_INSTR(str, ASM)                                         \
  t.prev_offset = t.pc_offset();                                        \
  t.assm_.ASM;                                                          \
  actual = t.InstructionDecode();                                       \
  actual = std::string(actual, kHexOffset, actual.size() - kHexOffset); \
  CHECK_EQ(str, actual);

TEST_F(DisasmX64Test, DisasmX64CheckOutputSSE) {
  DisassemblerTester t;
  std::string actual;

  COMPARE("f30f2c948b10270000   cvttss2sil rdx,[rbx+rcx*4+0x2710]",
          cvttss2si(rdx, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("f30f2cd1             cvttss2sil rdx,xmm1", cvttss2si(rdx, xmm1));
  COMPARE("f3480f2a8c8b10270000 REX.W cvtsi2ss xmm1,[rbx+rcx*4+0x2710]",
          cvtqsi2ss(xmm1, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("f3480f2aca           REX.W cvtsi2ss xmm1,rdx", cvtqsi2ss(xmm1, rdx));
  COMPARE("f30f5bc1             cvttps2dq xmm0,xmm1", cvttps2dq(xmm0, xmm1));
  COMPARE("f30f5b848b10270000   cvttps2dq xmm0,[rbx+rcx*4+0x2710]",
          cvttps2dq(xmm0, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("0f28c1               movaps xmm0,xmm1", movaps(xmm0, xmm1));
  COMPARE("0f28848b10270000     movaps xmm0,[rbx+rcx*4+0x2710]",
          movaps(xmm0, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("660f6f44240c         movdqa xmm0,[rsp+0xc]",
          movdqa(xmm0, Operand(rsp, 12)));
  COMPARE("660f7f44240c         movdqa [rsp+0xc],xmm0",
          movdqa(Operand(rsp, 12), xmm0));
  COMPARE("f30f6f44240c         movdqu xmm0,[rsp+0xc]",
          movdqu(xmm0, Operand(rsp, 12)));
  COMPARE("f30f7f44240c         movdqu [rsp+0xc],xmm0",
          movdqu(Operand(rsp, 12), xmm0));
  COMPARE("f30f6fc8             movdqu xmm1,xmm0", movdqu(xmm1, xmm0));
  COMPARE("f3440f6fc1           movdqu xmm8,xmm1", movdqu(xmm8, xmm1));
  COMPARE("f3410f6f4108         movdqu xmm0,[r9+0x8]",
          movdqu(xmm0, Operand(r9, 8)));
  COMPARE("f3450f5b08           cvttps2dq xmm9,[r8]",
          cvttps2dq(xmm9, Operand(r8, 0)));
  COMPARE("f3440f5bc1           cvttps2dq xmm8,xmm1", cvttps2dq(xmm8, xmm1));
  COMPARE("0f12e9               movhlps xmm5,xmm1", movhlps(xmm5, xmm1));
  COMPARE("440f12848b10270000   movlps xmm8,[rbx+rcx*4+0x2710]",
          movlps(xmm8, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("440f138c8b10270000   movlps [rbx+rcx*4+0x2710],xmm9",
          movlps(Operand(rbx, rcx, times_4, 10000), xmm9));
  COMPARE("0f16e9               movlhps xmm5,xmm1", movlhps(xmm5, xmm1));
  COMPARE("440f16848b10270000   movhps xmm8,[rbx+rcx*4+0x2710]",
          movhps(xmm8, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("440f178c8b10270000   movhps [rbx+rcx*4+0x2710],xmm9",
          movhps(Operand(rbx, rcx, times_4, 10000), xmm9));
  COMPARE("410fc6c100           shufps xmm0,xmm9,0", shufps(xmm0, xmm9, 0x0));
  COMPARE("410fc6faff           shufps xmm7,xmm10,255",
          shufps(xmm7, xmm10, 0xff));
  COMPARE("f30fc2c100           cmpeqss xmm0,xmm1", cmpeqss(xmm0, xmm1));
  COMPARE("f20fc2c100           cmpeqsd xmm0,xmm1", cmpeqsd(xmm0, xmm1));
  COMPARE("0f2ec1               ucomiss xmm0,xmm1", ucomiss(xmm0, xmm1));
  COMPARE("0f2e848b10270000     ucomiss xmm0,[rbx+rcx*4+0x2710]",
          ucomiss(xmm0, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("410f50d1             movmskps rdx,xmm9", movmskps(rdx, xmm9));

  std::string exp;

#define COMPARE_SSE_INSTR(instruction, _, __)    \
  exp = #instruction " xmm1,xmm0";               \
  COMPARE_INSTR(exp, instruction(xmm1, xmm0));   \
  exp = #instruction " xmm1,[rbx+rcx*4+0x2710]"; \
  COMPARE_INSTR(exp, instruction(xmm1, Operand(rbx, rcx, times_4, 10000)));
  SSE_BINOP_INSTRUCTION_LIST(COMPARE_SSE_INSTR)
  SSE_UNOP_INSTRUCTION_LIST(COMPARE_SSE_INSTR)
#undef COMPARE_SSE_INSTR

#define COMPARE_SSE_INSTR(instruction, _, __, ___) \
  exp = #instruction " xmm1,xmm0";                 \
  COMPARE_INSTR(exp, instruction(xmm1, xmm0));     \
  exp = #instruction " xmm1,[rbx+rcx*4+0x2710]";   \
  COMPARE_INSTR(exp, instruction(xmm1, Operand(rbx, rcx, times_4, 10000)));
  SSE_INSTRUCTION_LIST_SS(COMPARE_SSE_INSTR)
#undef COMPARE_SSE_INSTR
}

TEST_F(DisasmX64Test, DisasmX64CheckOutputSSE2) {
  DisassemblerTester t;
  std::string actual, exp;

  COMPARE("f30fe6dc             cvtdq2pd xmm3,xmm4", cvtdq2pd(xmm3, xmm4));
  COMPARE("f20f2c948b10270000   cvttsd2sil rdx,[rbx+rcx*4+0x2710]",
          cvttsd2si(rdx, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("f20f2cd1             cvttsd2sil rdx,xmm1", cvttsd2si(rdx, xmm1));
  COMPARE("f2480f2cd1           REX.W cvttsd2siq rdx,xmm1",
          cvttsd2siq(rdx, xmm1));
  COMPARE("f2480f2c948b10270000 REX.W cvttsd2siq rdx,[rbx+rcx*4+0x2710]",
          cvttsd2siq(rdx, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("f20f2a8c8b10270000   cvtsi2sd xmm1,[rbx+rcx*4+0x2710]",
          cvtlsi2sd(xmm1, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("f20f2aca             cvtsi2sd xmm1,rdx", cvtlsi2sd(xmm1, rdx));
  COMPARE("f2480f2a8c8b10270000 REX.W cvtsi2sd xmm1,[rbx+rcx*4+0x2710]",
          cvtqsi2sd(xmm1, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("f2480f2aca           REX.W cvtsi2sd xmm1,rdx", cvtqsi2sd(xmm1, rdx));
  COMPARE("f3410f5ac9           cvtss2sd xmm1,xmm9", cvtss2sd(xmm1, xmm9));
  COMPARE("f30f5a8c8b10270000   cvtss2sd xmm1,[rbx+rcx*4+0x2710]",
          cvtss2sd(xmm1, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("f2410f2dd1           cvtsd2sil rdx,xmm9", cvtsd2si(rdx, xmm9));
  COMPARE("f2490f2dd1           REX.W cvtsd2siq rdx,xmm9",
          cvtsd2siq(rdx, xmm9););

  COMPARE("f20f108c8b10270000   movsd xmm1,[rbx+rcx*4+0x2710]",
          movsd(xmm1, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("f20f118c8b10270000   movsd [rbx+rcx*4+0x2710],xmm1",
          movsd(Operand(rbx, rcx, times_4, 10000), xmm1));
  COMPARE("660f10848b10270000   movupd xmm0,[rbx+rcx*4+0x2710]",
          movupd(xmm0, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("660f11848b10270000   movupd [rbx+rcx*4+0x2710],xmm0",
          movupd(Operand(rbx, rcx, times_4, 10000), xmm0));
  COMPARE("660f6f848b10270000   movdqa xmm0,[rbx+rcx*4+0x2710]",
          movdqa(xmm0, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("660f7f848b10270000   movdqa [rbx+rcx*4+0x2710],xmm0",
          movdqa(Operand(rbx, rcx, times_4, 10000), xmm0));
  COMPARE("660f7fc8             movdqa xmm0,xmm1", movdqa(xmm0, xmm1));
  COMPARE("66440f7fc9           movdqa xmm1,xmm9", movdqa(xmm1, xmm9));
  COMPARE("66410f7f410c         movdqa [r9+0xc],xmm0",
          movdqa(Operand(r9, 12), xmm0));
  COMPARE("660f2ec1             ucomisd xmm0,xmm1", ucomisd(xmm0, xmm1));
  COMPARE("66440f2e849310270000 ucomisd xmm8,[rbx+rdx*4+0x2710]",
          ucomisd(xmm8, Operand(rbx, rdx, times_4, 10000)));
  COMPARE("f2410fc2db01         cmpltsd xmm3,xmm11", cmpltsd(xmm3, xmm11));
  COMPARE("66410f50d1           movmskpd rdx,xmm9", movmskpd(rdx, xmm9));
  COMPARE("66410fd7d1           pmovmskb r9,xmm2", pmovmskb(rdx, xmm9));
  COMPARE("660f76c8             pcmpeqd xmm1,xmm0", pcmpeqd(xmm1, xmm0));
  COMPARE("66410f62cb           punpckldq xmm1,xmm11", punpckldq(xmm1, xmm11));
  COMPARE("660f626a04           punpckldq xmm5,[rdx+0x4]",
          punpckldq(xmm5, Operand(rdx, 4)));
  COMPARE("66450f6ac7           punpckhdq xmm8,xmm15", punpckhdq(xmm8, xmm15));
  COMPARE("f20f70d403           pshuflw xmm2,xmm4,3", pshuflw(xmm2, xmm4, 3));
  COMPARE("f20f70948b10270000ff pshuflw xmm2,[rbx+rcx*4+0x2710],255",
          pshuflw(xmm2, Operand(rbx, rcx, times_4, 10000), 0xff));
  COMPARE("f3410f70c906         pshufhw xmm1,xmm9,6", pshufhw(xmm1, xmm9, 6));
  COMPARE("f30f708c8b10270000ff pshufhw xmm1,[rbx+rcx*4+0x2710],255",
          pshufhw(xmm1, Operand(rbx, rcx, times_4, 10000), 0xff));
  COMPARE("660fc4d101           pinsrw xmm2,rcx,0x1", pinsrw(xmm2, rcx, 1));

#define COMPARE_SSE2_INSTR(instruction, _, __, ___) \
  exp = #instruction " xmm1,xmm0";                  \
  COMPARE_INSTR(exp, instruction(xmm1, xmm0));      \
  exp = #instruction " xmm1,[rbx+rcx*4+0x2710]";    \
  COMPARE_INSTR(exp, instruction(xmm1, Operand(rbx, rcx, times_4, 10000)));
  SSE2_INSTRUCTION_LIST(COMPARE_SSE2_INSTR)
  SSE2_UNOP_INSTRUCTION_LIST(COMPARE_SSE2_INSTR)
  SSE2_INSTRUCTION_LIST_SD(COMPARE_SSE2_INSTR)
#undef COMPARE_SSE2_INSTR

#define COMPARE_SSE2_SHIFT_IMM(instruction, _, __, ___, ____) \
  exp = #instruction " xmm3,35";                              \
  COMPARE_INSTR(exp, instruction(xmm3, 0xA3));
  SSE2_INSTRUCTION_LIST_SHIFT_IMM(COMPARE_SSE2_SHIFT_IMM)
#undef COMPARE_SSE2_SHIFT_IMM
}

TEST_F(DisasmX64Test, DisasmX64CheckOutputSSE3) {
  if (!CpuFeatures::IsSupported(SSE3)) {
    return;
  }

  DisassemblerTester t;
  CpuFeatureScope scope(&t.assm_, SSE3);

  COMPARE("f20f7cc8             haddps xmm1,xmm0", haddps(xmm1, xmm0));
  COMPARE("f20f7c8c8b10270000   haddps xmm1,[rbx+rcx*4+0x2710]",
          haddps(xmm1, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("f20ff04a04           lddqu xmm1,[rdx+0x4]",
          lddqu(xmm1, Operand(rdx, 4)));
  COMPARE("f20f124805           movddup xmm1,[rax+0x5]",
          movddup(xmm1, Operand(rax, 5)));
  COMPARE("f20f12ca             movddup xmm1,xmm2", movddup(xmm1, xmm2));
  COMPARE("f30f16ca             movshdup xmm1,xmm2", movshdup(xmm1, xmm2));
}

TEST_F(DisasmX64Test, DisasmX64CheckOutputSSSE3) {
  if (!CpuFeatures::IsSupported(SSSE3)) {
    return;
  }

  DisassemblerTester t;
  std::string actual, exp;
  CpuFeatureScope scope(&t.assm_, SSSE3);

  COMPARE("660f3a0fe905         palignr xmm5,xmm1,0x5", palignr(xmm5, xmm1, 5));
  COMPARE("660f3a0f6a0405       palignr xmm5,[rdx+0x4],0x5",
          palignr(xmm5, Operand(rdx, 4), 5));

#define COMPARE_SSSE3_INSTR(instruction, _, __, ___, ____) \
  exp = #instruction " xmm5,xmm1";                         \
  COMPARE_INSTR(exp, instruction(xmm5, xmm1));             \
  exp = #instruction " xmm5,[rbx+rcx*4+0x2710]";           \
  COMPARE_INSTR(exp, instruction(xmm5, Operand(rbx, rcx, times_4, 10000)));
  SSSE3_INSTRUCTION_LIST(COMPARE_SSSE3_INSTR)
  SSSE3_UNOP_INSTRUCTION_LIST(COMPARE_SSSE3_INSTR)
#undef COMPARE_SSSE3_INSTR
}

TEST_F(DisasmX64Test, DisasmX64CheckOutputSSE4_1) {
  if (!CpuFeatures::IsSupported(SSE4_1)) {
    return;
  }

  DisassemblerTester t;
  std::string actual, exp;
  CpuFeatureScope scope(&t.assm_, SSE4_1);

  COMPARE("660f3a21e97b         insertps xmm5,xmm1,0x7b",
          insertps(xmm5, xmm1, 123));
  COMPARE("66490f3a16c401       REX.W pextrq r12,xmm0,1", pextrq(r12, xmm0, 1));
  COMPARE("66450f3a20c90f       pinsrb xmm9,r9,15", pinsrb(xmm9, r9, 0xf));
  COMPARE("66440f3a208c8b102700000f pinsrb xmm9,[rbx+rcx*4+0x2710],15",
          pinsrb(xmm9, Operand(rbx, rcx, times_4, 10000), 0xf));
  COMPARE("66450f3a22c900       pinsrd xmm9,r9,0", pinsrd(xmm9, r9, 0));
  COMPARE("660f3a22680401       pinsrd xmm5,[rax+0x4],1",
          pinsrd(xmm5, Operand(rax, 4), 1));
  COMPARE("664d0f3a22c900       REX.W pinsrq xmm9,r9,0", pinsrq(xmm9, r9, 0));
  COMPARE("66480f3a22680401     REX.W pinsrq xmm5,[rax+0x4],1",
          pinsrq(xmm5, Operand(rax, 4), 1));
  COMPARE("660f3a0ee901         pblendw xmm5,xmm1,0x1", pblendw(xmm5, xmm1, 1));
  COMPARE("66440f3a0e480401     pblendw xmm9,[rax+0x4],0x1",
          pblendw(xmm9, Operand(rax, 4), 1));
  COMPARE("0fc2e901             cmpps xmm5,xmm1,lt", cmpps(xmm5, xmm1, 1));
  COMPARE("0fc2ac8b1027000001   cmpps xmm5,[rbx+rcx*4+0x2710],lt",
          cmpps(xmm5, Operand(rbx, rcx, times_4, 10000), 1));
  COMPARE("0fc2e900             cmpps xmm5,xmm1,eq", cmpeqps(xmm5, xmm1));
  COMPARE("0fc2ac8b1027000000   cmpps xmm5,[rbx+rcx*4+0x2710],eq",
          cmpeqps(xmm5, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("0fc2e901             cmpps xmm5,xmm1,lt", cmpltps(xmm5, xmm1));
  COMPARE("0fc2ac8b1027000001   cmpps xmm5,[rbx+rcx*4+0x2710],lt",
          cmpltps(xmm5, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("0fc2e902             cmpps xmm5,xmm1,le", cmpleps(xmm5, xmm1));
  COMPARE("0fc2ac8b1027000002   cmpps xmm5,[rbx+rcx*4+0x2710],le",
          cmpleps(xmm5, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("0fc2e903             cmpps xmm5,xmm1,unord", cmpunordps(xmm5, xmm1));
  COMPARE("0fc2ac8b1027000003   cmpps xmm5,[rbx+rcx*4+0x2710],unord",
          cmpunordps(xmm5, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("0fc2e904             cmpps xmm5,xmm1,neq", cmpneqps(xmm5, xmm1));
  COMPARE("0fc2ac8b1027000004   cmpps xmm5,[rbx+rcx*4+0x2710],neq",
          cmpneqps(xmm5, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("0fc2e905             cmpps xmm5,xmm1,nlt", cmpnltps(xmm5, xmm1));
  COMPARE("0fc2ac8b1027000005   cmpps xmm5,[rbx+rcx*4+0x2710],nlt",
          cmpnltps(xmm5, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("0fc2e906             cmpps xmm5,xmm1,nle", cmpnleps(xmm5, xmm1));
  COMPARE("0fc2ac8b1027000006   cmpps xmm5,[rbx+rcx*4+0x2710],nle",
          cmpnleps(xmm5, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("660fc2e901           cmppd xmm5,xmm1,(lt)", cmppd(xmm5, xmm1, 1));
  COMPARE("660fc2ac8b1027000001 cmppd xmm5,[rbx+rcx*4+0x2710],(lt)",
          cmppd(xmm5, Operand(rbx, rcx, times_4, 10000), 1));
  COMPARE("660fc2e900           cmppd xmm5,xmm1,(eq)", cmpeqpd(xmm5, xmm1));
  COMPARE("660fc2ac8b1027000000 cmppd xmm5,[rbx+rcx*4+0x2710],(eq)",
          cmpeqpd(xmm5, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("660fc2e901           cmppd xmm5,xmm1,(lt)", cmpltpd(xmm5, xmm1));
  COMPARE("660fc2ac8b1027000001 cmppd xmm5,[rbx+rcx*4+0x2710],(lt)",
          cmpltpd(xmm5, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("660fc2e902           cmppd xmm5,xmm1,(le)", cmplepd(xmm5, xmm1));
  COMPARE("660fc2ac8b1027000002 cmppd xmm5,[rbx+rcx*4+0x2710],(le)",
          cmplepd(xmm5, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("660fc2e903           cmppd xmm5,xmm1,(unord)",
          cmpunordpd(xmm5, xmm1));
  COMPARE("660fc2ac8b1027000003 cmppd xmm5,[rbx+rcx*4+0x2710],(unord)",
          cmpunordpd(xmm5, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("660fc2e904           cmppd xmm5,xmm1,(neq)", cmpneqpd(xmm5, xmm1));
  COMPARE("660fc2ac8b1027000004 cmppd xmm5,[rbx+rcx*4+0x2710],(neq)",
          cmpneqpd(xmm5, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("660fc2e905           cmppd xmm5,xmm1,(nlt)", cmpnltpd(xmm5, xmm1));
  COMPARE("660fc2ac8b1027000005 cmppd xmm5,[rbx+rcx*4+0x2710],(nlt)",
          cmpnltpd(xmm5, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("660fc2e906           cmppd xmm5,xmm1,(nle)", cmpnlepd(xmm5, xmm1));
  COMPARE("660fc2ac8b1027000006 cmppd xmm5,[rbx+rcx*4+0x2710],(nle)",
          cmpnlepd(xmm5, Operand(rbx, rcx, times_4, 10000)));

  COMPARE("0f10e9               movups xmm5,xmm1", movups(xmm5, xmm1));
  COMPARE("0f106a04             movups xmm5,[rdx+0x4]",
          movups(xmm5, Operand(rdx, 4)));
  COMPARE("0f116a04             movups [rdx+0x4],xmm5",
          movups(Operand(rdx, 4), xmm5));
  COMPARE("660f3840e9           pmulld xmm5,xmm1", pmulld(xmm5, xmm1));
  COMPARE("660f38406a04         pmulld xmm5,[rdx+0x4]",
          pmulld(xmm5, Operand(rdx, 4)));
  COMPARE("660fd5e9             pmullw xmm5,xmm1", pmullw(xmm5, xmm1));
  COMPARE("660fd56a04           pmullw xmm5,[rdx+0x4]",
          pmullw(xmm5, Operand(rdx, 4)));
  COMPARE("660ff4e9             pmuludq xmm5,xmm1", pmuludq(xmm5, xmm1));
  COMPARE("660ff46a04           pmuludq xmm5,[rdx+0x4]",
          pmuludq(xmm5, Operand(rdx, 4)));
  COMPARE("660f73dd7b           psrlq xmm5,123", psrldq(xmm5, 123));
  COMPARE("660f70e903           pshufd xmm5,xmm1,0x3", pshufd(xmm5, xmm1, 3));
  COMPARE("660f5be9             cvtps2dq xmm5,xmm1", cvtps2dq(xmm5, xmm1));
  COMPARE("660f5b6a04           cvtps2dq xmm5,[rdx+0x4]",
          cvtps2dq(xmm5, Operand(rdx, 4)));
  COMPARE("0f5be9               cvtdq2ps xmm5,xmm1", cvtdq2ps(xmm5, xmm1));
  COMPARE("0f5b6a04             cvtdq2ps xmm5,[rdx+0x4]",
          cvtdq2ps(xmm5, Operand(rdx, 4)));
  COMPARE("660f3810e9           pblendvb xmm5,xmm1,<xmm0>",
          pblendvb(xmm5, xmm1));
  COMPARE("660f3814e9           blendvps xmm5,xmm1,<xmm0>",
          blendvps(xmm5, xmm1));
  COMPARE("660f38146a04         blendvps xmm5,[rdx+0x4],<xmm0>",
          blendvps(xmm5, Operand(rdx, 4)));
  COMPARE("660f3815e9           blendvpd xmm5,xmm1,<xmm0>",
          blendvpd(xmm5, xmm1));
  COMPARE("660f38156a04         blendvpd xmm5,[rdx+0x4],<xmm0>",
          blendvpd(xmm5, Operand(rdx, 4)));
  COMPARE("66440f3a08c30a       roundps xmm8,xmm3,0x2",
          roundps(xmm8, xmm3, kRoundUp));
  COMPARE("66440f3a09c308       roundpd xmm8,xmm3,0x0",
          roundpd(xmm8, xmm3, kRoundToNearest));
  COMPARE("66440f3a0ac309       roundss xmm8,xmm3,0x1",
          roundss(xmm8, xmm3, kRoundDown));
  COMPARE("66440f3a0a420b09     roundss xmm8,[rdx+0xb],0x1",
          roundss(xmm8, Operand(rdx, 11), kRoundDown));
  COMPARE("66440f3a0bc309       roundsd xmm8,xmm3,0x1",
          roundsd(xmm8, xmm3, kRoundDown));
  COMPARE("66440f3a0b420b09     roundsd xmm8,[rdx+0xb],0x1",
          roundsd(xmm8, Operand(rdx, 11), kRoundDown));

#define COMPARE_SSE4_1_INSTR(instruction, _, __, ___, ____) \
  exp = #instruction " xmm5,xmm1";                          \
  COMPARE_INSTR(exp, instruction(xmm5, xmm1));              \
  exp = #instruction " xmm5,[rbx+rcx*4+0x2710]";            \
  COMPARE_INSTR(exp, instruction(xmm5, Operand(rbx, rcx, times_4, 10000)));
  SSE4_INSTRUCTION_LIST(COMPARE_SSE4_1_INSTR)
  SSE4_UNOP_INSTRUCTION_LIST(COMPARE_SSE4_1_INSTR)
#undef COMPARE_SSSE3_INSTR

#define COMPARE_SSE4_EXTRACT_INSTR(instruction, _, __, ___, ____) \
  exp = #instruction " rbx,xmm15,3";                              \
  COMPARE_INSTR(exp, instruction(rbx, xmm15, 3));                 \
  exp = #instruction " [rax+0xa],xmm0,1";                         \
  COMPARE_INSTR(exp, instruction(Operand(rax, 10), xmm0, 1));
  SSE4_EXTRACT_INSTRUCTION_LIST(COMPARE_SSE4_EXTRACT_INSTR)
#undef COMPARE_SSE4_EXTRACT_INSTR
}

TEST_F(DisasmX64Test, DisasmX64CheckOutputSSE4_2) {
  if (!CpuFeatures::IsSupported(SSE4_2)) {
    return;
  }

  DisassemblerTester t;
  std::string actual, exp;
  CpuFeatureScope scope(&t.assm_, SSE4_2);

#define COMPARE_SSE4_2_INSTR(instruction, _, __, ___, ____) \
  exp = #instruction " xmm5,xmm1";                          \
  COMPARE_INSTR(exp, instruction(xmm5, xmm1));              \
  exp = #instruction " xmm5,[rbx+rcx*4+0x2710]";            \
  COMPARE_INSTR(exp, instruction(xmm5, Operand(rbx, rcx, times_4, 10000)));
  SSE4_2_INSTRUCTION_LIST(COMPARE_SSE4_2_INSTR)
#undef COMPARE_SSE4_2_INSTR
}

TEST_F(DisasmX64Test, DisasmX64CheckOutputAVX) {
  if (!CpuFeatures::IsSupported(AVX)) {
    return;
  }

  DisassemblerTester t;
  std::string actual, exp;
  CpuFeatureScope scope(&t.assm_, AVX);

#define COMPARE_AVX_INSTR(instruction, _, __)                                  \
  exp = "v" #instruction " xmm9,xmm5";                                         \
  COMPARE_INSTR(exp, v##instruction(xmm9, xmm5));                              \
  exp = "v" #instruction " xmm9,[rbx+rcx*4+0x2710]";                           \
  COMPARE_INSTR(exp, v##instruction(xmm9, Operand(rbx, rcx, times_4, 10000))); \
  exp = "v" #instruction " ymm9,ymm5";                                         \
  COMPARE_INSTR(exp, v##instruction(ymm9, ymm5));                              \
  exp = "v" #instruction " ymm9,[rbx+rcx*4+0x2710]";                           \
  COMPARE_INSTR(exp, v##instruction(ymm9, Operand(rbx, rcx, times_4, 10000)));
  SSE_UNOP_INSTRUCTION_LIST(COMPARE_AVX_INSTR)
#undef COMPARE_AVX_INSTR

#define COMPARE_AVX_INSTR(instruction, _, __)                              \
  exp = "v" #instruction " xmm9,xmm5,xmm2";                                \
  COMPARE_INSTR(exp, v##instruction(xmm9, xmm5, xmm2));                    \
  exp = "v" #instruction " xmm9,xmm5,[rbx+rcx*4+0x2710]";                  \
  COMPARE_INSTR(                                                           \
      exp, v##instruction(xmm9, xmm5, Operand(rbx, rcx, times_4, 10000))); \
  exp = "v" #instruction " ymm9,ymm5,ymm2";                                \
  COMPARE_INSTR(exp, v##instruction(ymm9, ymm5, ymm2));                    \
  exp = "v" #instruction " ymm9,ymm5,[rbx+rcx*4+0x2710]";                  \
  COMPARE_INSTR(                                                           \
      exp, v##instruction(ymm9, ymm5, Operand(rbx, rcx, times_4, 10000)));
  SSE_BINOP_INSTRUCTION_LIST(COMPARE_AVX_INSTR)
#undef COMPARE_AVX_INSTR

#define COMPARE_AVX_INSTR(instruction, _, __, ___)   \
  exp = "v" #instruction " xmm9,xmm2";               \
  COMPARE_INSTR(exp, v##instruction(xmm9, xmm2));    \
  exp = "v" #instruction " xmm9,[rbx+rcx*4+0x2710]"; \
  COMPARE_INSTR(exp, v##instruction(xmm9, Operand(rbx, rcx, times_4, 10000)));
  SSE2_UNOP_INSTRUCTION_LIST(COMPARE_AVX_INSTR)
#undef COMPARE_AVX_INSTR

#define COMPARE_AVX_INSTR(instruction, _, __, ___)        \
  exp = "v" #instruction " xmm9,xmm5,xmm2";               \
  COMPARE_INSTR(exp, v##instruction(xmm9, xmm5, xmm2));   \
  exp = "v" #instruction " xmm9,xmm5,[rbx+rcx*4+0x2710]"; \
  COMPARE_INSTR(                                          \
      exp, v##instruction(xmm9, xmm5, Operand(rbx, rcx, times_4, 10000)));
  SSE_INSTRUCTION_LIST_SS(COMPARE_AVX_INSTR)
  SSE2_INSTRUCTION_LIST(COMPARE_AVX_INSTR)
  SSE2_INSTRUCTION_LIST_SD(COMPARE_AVX_INSTR)
#undef COMPARE_AVX_INSTR

#define COMPARE_AVX_INSTR(instruction, _, __, ___, ____)  \
  exp = "v" #instruction " xmm9,xmm5,xmm2";               \
  COMPARE_INSTR(exp, v##instruction(xmm9, xmm5, xmm2));   \
  exp = "v" #instruction " xmm9,xmm5,[rbx+rcx*4+0x2710]"; \
  COMPARE_INSTR(                                          \
      exp, v##instruction(xmm9, xmm5, Operand(rbx, rcx, times_4, 10000)));
  SSSE3_INSTRUCTION_LIST(COMPARE_AVX_INSTR)
  SSE4_INSTRUCTION_LIST(COMPARE_AVX_INSTR)
  SSE4_2_INSTRUCTION_LIST(COMPARE_AVX_INSTR)
#undef COMPARE_AVX_INSTR

#define COMPARE_AVX_INSTR(instruction, _, __, ___, ____) \
  exp = "v" #instruction " xmm9,xmm2";                   \
  COMPARE_INSTR(exp, v##instruction(xmm9, xmm2));        \
  exp = "v" #instruction " xmm9,[rbx+rcx*4+0x2710]";     \
  COMPARE_INSTR(exp, v##instruction(xmm9, Operand(rbx, rcx, times_4, 10000)));
  SSSE3_UNOP_INSTRUCTION_LIST(COMPARE_AVX_INSTR)
  SSE4_UNOP_INSTRUCTION_LIST(COMPARE_AVX_INSTR)
#undef COMPARE_AVX_INSTR

#define COMPARE_AVX_INSTR(instruction, _, __, ___, ____) \
  exp = "v" #instruction " xmm9,xmm2,21";                \
  COMPARE_INSTR(exp, v##instruction(xmm9, xmm2, 21));
  SSE2_INSTRUCTION_LIST_SHIFT_IMM(COMPARE_AVX_INSTR)
#undef COMPARE_AVX_INSTR

#define COMPARE_AVX_INSTR(instruction, reg)          \
  exp = "v" #instruction " " #reg ",xmm15,0x3";      \
  COMPARE_INSTR(exp, v##instruction(rbx, xmm15, 3)); \
  exp = "v" #instruction " [rax+0xa],xmm15,0x3";     \
  COMPARE_INSTR(exp, v##instruction(Operand(rax, 10), xmm15, 3));
  COMPARE_AVX_INSTR(extractps, rbx)
  COMPARE_AVX_INSTR(pextrb, bl)
  COMPARE_AVX_INSTR(pextrw, rbx)
  COMPARE_INSTR("vpextrq rbx,xmm15,0x3", vpextrq(rbx, xmm15, 3));
#undef COMPARE_AVX_INSTR

  COMPARE("c58a10f2             vmovss xmm6,xmm14,xmm2",
          vmovss(xmm6, xmm14, xmm2));
  COMPARE("c57a108c8b10270000   vmovss xmm9,[rbx+rcx*4+0x2710]",
          vmovss(xmm9, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("c5fa11848b10270000   vmovss [rbx+rcx*4+0x2710],xmm0",
          vmovss(Operand(rbx, rcx, times_4, 10000), xmm0));
  COMPARE("c4417a108ccbf0d8ffff vmovss xmm9,[r11+rcx*8-0x2710]",
          vmovss(xmm9, Operand(r11, rcx, times_8, -10000)));
  COMPARE("c4a17a118c8b10270000 vmovss [rbx+r9*4+0x2710],xmm1",
          vmovss(Operand(rbx, r9, times_4, 10000), xmm1));
  COMPARE("c532c2c900           vcmpss xmm9,xmm9,xmm1,(eq)",
          vcmpeqss(xmm9, xmm1));
  COMPARE("c533c2c900           vcmpsd xmm9,xmm9,xmm1,(eq)",
          vcmpeqsd(xmm9, xmm1));
  COMPARE("c5782ec9             vucomiss xmm9,xmm1", vucomiss(xmm9, xmm1));
  COMPARE("c5782e8453e52a0000   vucomiss xmm8,[rbx+rdx*2+0x2ae5]",
          vucomiss(xmm8, Operand(rbx, rdx, times_2, 10981)));
  COMPARE("c5f96eef             vmovd xmm5,rdi", vmovd(xmm5, rdi));
  COMPARE("c5796e8c8b10270000   vmovd xmm9,[rbx+rcx*4+0x2710]",
          vmovd(xmm9, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("c4c1797ef1           vmovd r9,xmm6", vmovd(r9, xmm6));
  COMPARE("c4e1f96eef           vmovq xmm5,rdi", vmovq(xmm5, rdi));
  COMPARE("c461f96e8c8b10270000 vmovq xmm9,[rbx+rcx*4+0x2710]",
          vmovq(xmm9, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("c4c1f97ef1           vmovq r9,xmm6", vmovq(r9, xmm6));
  COMPARE("c58b10f2             vmovsd xmm6,xmm14,xmm2",
          vmovsd(xmm6, xmm14, xmm2));
  COMPARE("c57b108c8b10270000   vmovsd xmm9,[rbx+rcx*4+0x2710]",
          vmovsd(xmm9, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("c5fb11848b10270000   vmovsd [rbx+rcx*4+0x2710],xmm0",
          vmovsd(Operand(rbx, rcx, times_4, 10000), xmm0));
  COMPARE("c5f96fe5             vmovdqa xmm4,xmm5", vmovdqa(xmm4, xmm5));
  COMPARE("c5f96fa48b10270000   vmovdqa xmm4,[rbx+rcx*4+0x2710]",
          vmovdqa(xmm4, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("c5fd6fe5             vmovdqa ymm4,ymm5", vmovdqa(ymm4, ymm5));
  COMPARE("c5f96fa48b10270000   vmovdqa xmm4,[rbx+rcx*4+0x2710]",
          vmovdqa(xmm4, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("c57a6f8c8b10270000   vmovdqu xmm9,[rbx+rcx*4+0x2710]",
          vmovdqu(xmm9, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("c5fa7f848b10270000   vmovdqu [rbx+rcx*4+0x2710],xmm0",
          vmovdqu(Operand(rbx, rcx, times_4, 10000), xmm0));
  COMPARE("c5fa7fec             vmovdqu xmm4,xmm5", vmovdqu(xmm4, xmm5));
  COMPARE("c57e6f8c8b10270000   vmovdqu ymm9,[rbx+rcx*4+0x2710]",
          vmovdqu(ymm9, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("c5fe7f848b10270000   vmovdqu [rbx+rcx*4+0x2710],ymm0",
          vmovdqu(Operand(rbx, rcx, times_4, 10000), ymm0));
  COMPARE("c5fe7fec             vmovdqu ymm4,ymm5", vmovdqu(ymm4, ymm5));
  COMPARE("c5f877               vzeroupper", vzeroupper());
  COMPARE("c5e012cd             vmovhlps xmm1,xmm3,xmm5",
          vmovhlps(xmm1, xmm3, xmm5));
  COMPARE("c53012848b10270000   vmovlps xmm8,xmm9,[rbx+rcx*4+0x2710]",
          vmovlps(xmm8, xmm9, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("c578138c8b10270000   vmovlps [rbx+rcx*4+0x2710],xmm9",
          vmovlps(Operand(rbx, rcx, times_4, 10000), xmm9));
  COMPARE("c5e016cd             vmovlhps xmm1,xmm3,xmm5",
          vmovlhps(xmm1, xmm3, xmm5));
  COMPARE("c53016848b10270000   vmovhps xmm8,xmm9,[rbx+rcx*4+0x2710]",
          vmovhps(xmm8, xmm9, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("c57817a48b10270000   vmovhps [rbx+rcx*4+0x2710],xmm12",
          vmovhps(Operand(rbx, rcx, times_4, 10000), xmm12));
  COMPARE("c4637908ca0a         vroundps xmm9,xmm2,0xa",
          vroundps(xmm9, xmm2, kRoundUp));
  COMPARE("c4637909ca08         vroundpd xmm9,xmm2,0x8",
          vroundpd(xmm9, xmm2, kRoundToNearest));
  COMPARE("c463710aca09         vroundss xmm9,xmm1,xmm2,0x9",
          vroundss(xmm9, xmm1, xmm2, kRoundDown));
  COMPARE("c463610bc009         vroundsd xmm8,xmm3,xmm0,0x9",
          vroundsd(xmm8, xmm3, xmm0, kRoundDown));
  COMPARE("c5792ec9             vucomisd xmm9,xmm1", vucomisd(xmm9, xmm1));
  COMPARE("c5792e8453e52a0000   vucomisd xmm8,[rbx+rdx*2+0x2ae5]",
          vucomisd(xmm8, Operand(rbx, rdx, times_2, 10981)));
  COMPARE("c4417ae6cb           vcvtdq2pd xmm9,xmm11", vcvtdq2pd(xmm9, xmm11));
  COMPARE("c4c1325ae3           vcvtss2sd xmm4,xmm9,xmm11",
          vcvtss2sd(xmm4, xmm9, xmm11));
  COMPARE("c5b25aa40b10270000   vcvtss2sd xmm4,xmm9,[rbx+rcx*1+0x2710]",
          vcvtss2sd(xmm4, xmm9, Operand(rbx, rcx, times_1, 10000)));
  COMPARE("c4c17a5be3           vcvttps2dq xmm4,xmm11",
          vcvttps2dq(xmm4, xmm11));
  COMPARE("c5b32ae9             vcvtlsi2sd xmm5,xmm9,rcx",
          vcvtlsi2sd(xmm5, xmm9, rcx));
  COMPARE("c421632a8c8b10270000 vcvtlsi2sd xmm9,xmm3,[rbx+r9*4+0x2710]",
          vcvtlsi2sd(xmm9, xmm3, Operand(rbx, r9, times_4, 10000)));
  COMPARE("c4c1b32aeb           vcvtqsi2sd xmm5,xmm9,r11",
          vcvtqsi2sd(xmm5, xmm9, r11));
  COMPARE("c57b2cce             vcvttsd2si r9,xmm6", vcvttsd2si(r9, xmm6));
  COMPARE("c4a17b2c848b10270000 vcvttsd2si rax,[rbx+r9*4+0x2710]",
          vcvttsd2si(rax, Operand(rbx, r9, times_4, 10000)));
  COMPARE("c4c1fb2cf9           vcvttsd2siq rdi,xmm9", vcvttsd2siq(rdi, xmm9));
  COMPARE("c441fb2c849910270000 vcvttsd2siq r8,[r9+rbx*4+0x2710]",
          vcvttsd2siq(r8, Operand(r9, rbx, times_4, 10000)));
  COMPARE("c4c17b2df9           vcvtsd2si rdi,xmm9", vcvtsd2si(rdi, xmm9));
  COMPARE("c4417828d3           vmovaps xmm10,xmm11", vmovaps(xmm10, xmm11));
  COMPARE("c5f828848b10270000   vmovaps xmm0,[rbx+rcx*4+0x2710]",
          vmovaps(xmm0, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("c5f928f8             vmovapd xmm7,xmm0", vmovapd(xmm7, xmm0));
  COMPARE("c5f910848b10270000   vmovupd xmm0,[rbx+rcx*4+0x2710]",
          vmovupd(xmm0, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("c5f911848b10270000   vmovupd [rbx+rcx*4+0x2710],xmm0",
          vmovupd(Operand(rbx, rcx, times_4, 10000), xmm0));
  COMPARE("c57950cc             vmovmskpd r9,xmm4", vmovmskpd(r9, xmm4));
  COMPARE("c44179d7d1           vpmovmskb r10,xmm9", vpmovmskb(r10, xmm9));
  COMPARE("c5f810e9             vmovups xmm5,xmm1", vmovups(xmm5, xmm1));
  COMPARE("c5f8106a04           vmovups xmm5,[rdx+0x4]",
          vmovups(xmm5, Operand(rdx, 4)));
  COMPARE("c5f8116a04           vmovups [rdx+0x4],xmm5",
          vmovups(Operand(rdx, 4), xmm5));
  COMPARE("c4c1737cc1           vhaddps xmm0,xmm1,xmm9",
          vhaddps(xmm0, xmm1, xmm9));
  COMPARE("c5f37c848b10270000   vhaddps xmm0,xmm1,[rbx+rcx*4+0x2710]",
          vhaddps(xmm0, xmm1, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("c5f77cc2             vhaddps ymm0,ymm1,ymm2",
          vhaddps(ymm0, ymm1, ymm2));
  COMPARE("c5f77c848b10270000   vhaddps ymm0,ymm1,[rbx+rcx*4+0x2710]",
          vhaddps(ymm0, ymm1, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("c58176c5             vpcmpeqd xmm0,xmm15,xmm5",
          vpcmpeqd(xmm0, xmm15, xmm5));
  COMPARE("c57976bc8b10270000   vpcmpeqd xmm15,xmm0,[rbx+rcx*4+0x2710]",
          vpcmpeqd(xmm15, xmm0, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("c5d8c2e901           vcmpps xmm5,xmm4,xmm1,(lt)",
          vcmpps(xmm5, xmm4, xmm1, 1));
  COMPARE("c5d8c2ac8b1027000001 vcmpps xmm5,xmm4,[rbx+rcx*4+0x2710],(lt)",
          vcmpps(xmm5, xmm4, Operand(rbx, rcx, times_4, 10000), 1));
  COMPARE("c5d8c2e900           vcmpps xmm5,xmm4,xmm1,(eq)",
          vcmpeqps(xmm5, xmm4, xmm1));
  COMPARE("c5d8c2ac8b1027000000 vcmpps xmm5,xmm4,[rbx+rcx*4+0x2710],(eq)",
          vcmpeqps(xmm5, xmm4, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("c5d8c2e901           vcmpps xmm5,xmm4,xmm1,(lt)",
          vcmpltps(xmm5, xmm4, xmm1));
  COMPARE("c5d8c2ac8b1027000001 vcmpps xmm5,xmm4,[rbx+rcx*4+0x2710],(lt)",
          vcmpltps(xmm5, xmm4, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("c5d8c2e902           vcmpps xmm5,xmm4,xmm1,(le)",
          vcmpleps(xmm5, xmm4, xmm1));
  COMPARE("c5d8c2ac8b1027000002 vcmpps xmm5,xmm4,[rbx+rcx*4+0x2710],(le)",
          vcmpleps(xmm5, xmm4, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("c5d8c2e903           vcmpps xmm5,xmm4,xmm1,(unord)",
          vcmpunordps(xmm5, xmm4, xmm1));
  COMPARE("c5d8c2ac8b1027000003 vcmpps xmm5,xmm4,[rbx+rcx*4+0x2710],(unord)",
          vcmpunordps(xmm5, xmm4, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("c5d8c2e904           vcmpps xmm5,xmm4,xmm1,(neq)",
          vcmpneqps(xmm5, xmm4, xmm1));
  COMPARE("c5d8c2ac8b1027000004 vcmpps xmm5,xmm4,[rbx+rcx*4+0x2710],(neq)",
          vcmpneqps(xmm5, xmm4, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("c5d8c2e905           vcmpps xmm5,xmm4,xmm1,(nlt)",
          vcmpnltps(xmm5, xmm4, xmm1));
  COMPARE("c5d8c2ac8b1027000005 vcmpps xmm5,xmm4,[rbx+rcx*4+0x2710],(nlt)",
          vcmpnltps(xmm5, xmm4, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("c5d8c2e906           vcmpps xmm5,xmm4,xmm1,(nle)",
          vcmpnleps(xmm5, xmm4, xmm1));
  COMPARE("c5d8c2ac8b1027000006 vcmpps xmm5,xmm4,[rbx+rcx*4+0x2710],(nle)",
          vcmpnleps(xmm5, xmm4, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("c5d8c2e90d           vcmpps xmm5,xmm4,xmm1,(ge)",
          vcmpgeps(xmm5, xmm4, xmm1));
  COMPARE("c5d8c2ac8b102700000d vcmpps xmm5,xmm4,[rbx+rcx*4+0x2710],(ge)",
          vcmpgeps(xmm5, xmm4, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("c5d9c2e901           vcmppd xmm5,xmm4,xmm1,(lt)",
          vcmppd(xmm5, xmm4, xmm1, 1));
  COMPARE("c5d9c2ac8b1027000001 vcmppd xmm5,xmm4,[rbx+rcx*4+0x2710],(lt)",
          vcmppd(xmm5, xmm4, Operand(rbx, rcx, times_4, 10000), 1));
  COMPARE("c5d9c2e900           vcmppd xmm5,xmm4,xmm1,(eq)",
          vcmpeqpd(xmm5, xmm4, xmm1));
  COMPARE("c5d9c2ac8b1027000000 vcmppd xmm5,xmm4,[rbx+rcx*4+0x2710],(eq)",
          vcmpeqpd(xmm5, xmm4, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("c5d9c2e901           vcmppd xmm5,xmm4,xmm1,(lt)",
          vcmpltpd(xmm5, xmm4, xmm1));
  COMPARE("c5d9c2ac8b1027000001 vcmppd xmm5,xmm4,[rbx+rcx*4+0x2710],(lt)",
          vcmpltpd(xmm5, xmm4, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("c5d9c2e902           vcmppd xmm5,xmm4,xmm1,(le)",
          vcmplepd(xmm5, xmm4, xmm1));
  COMPARE("c5d9c2ac8b1027000002 vcmppd xmm5,xmm4,[rbx+rcx*4+0x2710],(le)",
          vcmplepd(xmm5, xmm4, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("c5d9c2e903           vcmppd xmm5,xmm4,xmm1,(unord)",
          vcmpunordpd(xmm5, xmm4, xmm1));
  COMPARE("c5d9c2ac8b1027000003 vcmppd xmm5,xmm4,[rbx+rcx*4+0x2710],(unord)",
          vcmpunordpd(xmm5, xmm4, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("c5d9c2e904           vcmppd xmm5,xmm4,xmm1,(neq)",
          vcmpneqpd(xmm5, xmm4, xmm1));
  COMPARE("c5d9c2ac8b1027000004 vcmppd xmm5,xmm4,[rbx+rcx*4+0x2710],(neq)",
          vcmpneqpd(xmm5, xmm4, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("c5d9c2e905           vcmppd xmm5,xmm4,xmm1,(nlt)",
          vcmpnltpd(xmm5, xmm4, xmm1));
  COMPARE("c5d9c2ac8b1027000005 vcmppd xmm5,xmm4,[rbx+rcx*4+0x2710],(nlt)",
          vcmpnltpd(xmm5, xmm4, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("c5d9c2e906           vcmppd xmm5,xmm4,xmm1,(nle)",
          vcmpnlepd(xmm5, xmm4, xmm1));
  COMPARE("c5d9c2ac8b1027000006 vcmppd xmm5,xmm4,[rbx+rcx*4+0x2710],(nle)",
          vcmpnlepd(xmm5, xmm4, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("c4e36921cb01         vinsertps xmm1,xmm2,xmm3,0x1",
          vinsertps(xmm1, xmm2, xmm3, 1));
  COMPARE("c4e369218c8b1027000001 vinsertps xmm1,xmm2,[rbx+rcx*4+0x2710],0x1",
          vinsertps(xmm1, xmm2, Operand(rbx, rcx, times_4, 10000), 1));
  COMPARE("c5fbf08c8b10270000   vlddqu xmm1,[rbx+rcx*4+0x2710]",
          vlddqu(xmm1, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("c4e36920c80c         vpinsrb xmm1,xmm2,al,0xc",
          vpinsrb(xmm1, xmm2, rax, 12));
  COMPARE("c4e369208c8b102700000c vpinsrb xmm1,xmm2,[rbx+rcx*4+0x2710],0xc",
          vpinsrb(xmm1, xmm2, Operand(rbx, rcx, times_4, 10000), 12));
  COMPARE("c5e9c4c805           vpinsrw xmm1,xmm2,rax,0x5",
          vpinsrw(xmm1, xmm2, rax, 5));
  COMPARE("c5e9c48c8b1027000005 vpinsrw xmm1,xmm2,[rbx+rcx*4+0x2710],0x5",
          vpinsrw(xmm1, xmm2, Operand(rbx, rcx, times_4, 10000), 5));
  COMPARE("c4e36922c802         vpinsrd xmm1,xmm2,rax,0x2",
          vpinsrd(xmm1, xmm2, rax, 2));
  COMPARE("c4e369228c8b1027000002 vpinsrd xmm1,xmm2,[rbx+rcx*4+0x2710],0x2",
          vpinsrd(xmm1, xmm2, Operand(rbx, rcx, times_4, 10000), 2));
  COMPARE("c4e3e922c809         vpinsrq xmm1,xmm2,rax,0x9",
          vpinsrq(xmm1, xmm2, rax, 9));
  COMPARE("c4e3e9228c8b1027000009 vpinsrq xmm1,xmm2,[rbx+rcx*4+0x2710],0x9",
          vpinsrq(xmm1, xmm2, Operand(rbx, rcx, times_4, 10000), 9));
  COMPARE("c5f970ca55           vpshufd xmm1,xmm2,0x55",
          vpshufd(xmm1, xmm2, 85));
  COMPARE("c5f9708c8b1027000055 vpshufd xmm1,[rbx+rcx*4+0x2710],0x55",
          vpshufd(xmm1, Operand(rbx, rcx, times_4, 10000), 85));
  COMPARE("c5fb70ca55           vpshuflw xmm1,xmm2,0x55",
          vpshuflw(xmm1, xmm2, 85));
  COMPARE("c5fb708c8b1027000055 vpshuflw xmm1,[rbx+rcx*4+0x2710],0x55",
          vpshuflw(xmm1, Operand(rbx, rcx, times_4, 10000), 85));
  COMPARE("c5fa70ca55           vpshufhw xmm1,xmm2,0x55",
          vpshufhw(xmm1, xmm2, 85));
  COMPARE("c5fa708c8b1027000055 vpshufhw xmm1,[rbx+rcx*4+0x2710],0x55",
          vpshufhw(xmm1, Operand(rbx, rcx, times_4, 10000), 85));
  COMPARE("c5e8c6db03           vshufps xmm3,xmm2,xmm3,0x3",
          vshufps(xmm3, xmm2, xmm3, 3));
  COMPARE("c4e3690ecb17         vpblendw xmm1,xmm2,xmm3,0x17",
          vpblendw(xmm1, xmm2, xmm3, 23));
  COMPARE("c4e3690e8c8b1027000017 vpblendw xmm1,xmm2,[rbx+rcx*4+0x2710],0x17",
          vpblendw(xmm1, xmm2, Operand(rbx, rcx, times_4, 10000), 23));
  COMPARE("c4e3690fcb04         vpalignr xmm1,xmm2,xmm3,0x4",
          vpalignr(xmm1, xmm2, xmm3, 4));
  COMPARE("c4e3690f8c8b1027000004 vpalignr xmm1,xmm2,[rbx+rcx*4+0x2710],0x4",
          vpalignr(xmm1, xmm2, Operand(rbx, rcx, times_4, 10000), 4));
  COMPARE("c4e3694ccb40         vpblendvb xmm1,xmm2,xmm3,xmm4",
          vpblendvb(xmm1, xmm2, xmm3, xmm4));
  COMPARE("c4e3694acb40         vblendvps xmm1,xmm2,xmm3,xmm4",
          vblendvps(xmm1, xmm2, xmm3, xmm4));
  COMPARE("c4e3694bcb40         vblendvpd xmm1,xmm2,xmm3,xmm4",
          vblendvpd(xmm1, xmm2, xmm3, xmm4));
  COMPARE("c5fb12ca             vmovddup xmm1,xmm2", vmovddup(xmm1, xmm2));
  COMPARE("c5fb128c8b10270000   vmovddup xmm1,[rbx+rcx*4+0x2710]",
          vmovddup(xmm1, Operand(rbx, rcx, times_4, 10000)));
  COMPARE("c5fa16ca             vmovshdup xmm1,xmm2", vmovshdup(xmm1, xmm2));
  COMPARE("c4e279188c8b10270000 vbroadcastss xmm1,[rbx+rcx*4+0x2710]",
          vbroadcastss(xmm1, Operand(rbx, rcx, times_4, 10000)));
}

TEST_F(DisasmX64Test, DisasmX64CheckOutputVNNI) {
  if (!CpuFeatures::IsSupported(AVX_VNNI)) {
    return;
  }

  DisassemblerTester t;
  CpuFeatureScope scope(&t.assm_, AVX_VNNI);
  COMPARE("c4e26950cb           vpdpbusd xmm1,xmm2,xmm3",
          vpdpbusd(xmm1, xmm2, xmm3));
  COMPARE("c4622550c7           vpdpbusd ymm8,ymm11,ymm7",
          vpdpbusd(ymm8, ymm11, ymm7));
}

TEST_F(DisasmX64Test, DisasmX64CheckOutputF16C) {
  if (!CpuFeatures::IsSupported(F16C)) {
    return;
  }

  DisassemblerTester t;
  CpuFeatureScope scope(&t.assm_, F16C);

  COMPARE("c4e27d13c1           vcvtph2ps ymm0,xmm1", vcvtph2ps(ymm0, xmm1));
  COMPARE("c4e27913d3           vcvtph2ps xmm2,xmm3", vcvtph2ps(xmm2, xmm3));
  COMPARE("c4e37d1dec00         vcvtps2ph xmm4,ymm5,0x0",
          vcvtps2ph(xmm4, ymm5, 0));
  COMPARE("c4e3791dfe00         vcvtps2ph xmm6,xmm7,0x0",
          vcvtps2ph(xmm6, xmm7, 0));
}

TEST_F(DisasmX64Test, DisasmX64YMMRegister) {
  if (!CpuFeatures::IsSupported(AVX)) return;
  DisassemblerTester t;

  {
    CpuFeatureScope fscope(t.assm(), FMA3);
    COMPARE("c4e26d98cc           vfmadd132ps ymm1,ymm2,ymm4",
            vfmadd132ps(ymm1, ymm2, ymm4));
    COMPARE("c4c255a8d9           vfmadd213ps ymm3,ymm5,ymm9",
            vfmadd213ps(ymm3, ymm5, ymm9));
    COMPARE("c4e265b8cd           vfmadd231ps ymm1,ymm3,ymm5",
            vfmadd231ps(ymm1, ymm3, ymm5));
    COMPARE("c4e26d9ccc           vfnmadd132ps ymm1,ymm2,ymm4",
            vfnmadd132ps(ymm1, ymm2, ymm4));
    COMPARE("c4c255acd9           vfnmadd213ps ymm3,ymm5,ymm9",
            vfnmadd213ps(ymm3, ymm5, ymm9));
    COMPARE("c4e265bccd           vfnmadd231ps ymm1,ymm3,ymm5",
            vfnmadd231ps(ymm1, ymm3, ymm5));
    COMPARE("c4e2ed98cc           vfmadd132pd ymm1,ymm2,ymm4",
            vfmadd132pd(ymm1, ymm2, ymm4));
    COMPARE("c4c2d5a8d9           vfmadd213pd ymm3,ymm5,ymm9",
            vfmadd213pd(ymm3, ymm5, ymm9));
    COMPARE("c4e2e5b8cd           vfmadd231pd ymm1,ymm3,ymm5",
            vfmadd231pd(ymm1, ymm3, ymm5));
    COMPARE("c4e2ed9ccc           vfnmadd132pd ymm1,ymm2,ymm4",
            vfnmadd132pd(ymm1, ymm2, ymm4));
    COMPARE("c4c2d5acd9           vfnmadd213pd ymm3,ymm5,ymm9",
            vfnmadd213pd(ymm3, ymm5, ymm9));
    COMPARE("c4e2e5bccd           vfnmadd231pd ymm1,ymm3,ymm5",
            vfnmadd231pd(ymm1, ymm3, ymm5));
  }

  {
    CpuFeatureScope fscope(t.assm(), AVX);

    // Short immediate instructions
    COMPARE("c5fd6fc1             vmovdqa ymm0,ymm1", vmovdqa(ymm0, ymm1));
    COMPARE("c5f77cc2             vhaddps ymm0,ymm1,ymm2",
            vhaddps(ymm0, ymm1, ymm2));
    COMPARE("c5f77c848b10270000   vhaddps ymm0,ymm1,[rbx+rcx*4+0x2710]",
            vhaddps(ymm0, ymm1, Operand(rbx, rcx, times_4, 10000)));
    COMPARE("c4e27d18bc8b10270000 vbroadcastss ymm7,[rbx+rcx*4+0x2710]",
            vbroadcastss(ymm7, Operand(rbx, rcx, times_4, 10000)));
    COMPARE("c4e27d19b48b10270000 vbroadcastsd ymm6,[rbx+rcx*4+0x2710]",
            vbroadcastsd(ymm6, Operand(rbx, rcx, times_4, 10000)));
    COMPARE("c5ff12da             vmovddup ymm3,ymm2", vmovddup(ymm3, ymm2));
    COMPARE("c5ff12a48b10270000   vmovddup ymm4,[rbx+rcx*4+0x2710]",
            vmovddup(ymm4, Operand(rbx, rcx, times_4, 10000)));
    COMPARE("c5fe16ca             vmovshdup ymm1,ymm2", vmovshdup(ymm1, ymm2));
    COMPARE("c5f4c6da73           vshufps ymm3,ymm1,ymm2,0x73",
            vshufps(ymm3, ymm1, ymm2, 115));
    COMPARE("c5fee6ca             vcvtdq2pd ymm1,xmm2", vcvtdq2pd(ymm1, xmm2));
    COMPARE("c5fee68c8b10270000   vcvtdq2pd ymm1,[rbx+rcx*4+0x2710]",
            vcvtdq2pd(ymm1, Operand(rbx, rcx, times_4, 10000)));
    COMPARE("c5fe5bda             vcvttps2dq ymm3,ymm2",
            vcvttps2dq(ymm3, ymm2));
    COMPARE("c5fe5b9c8b10270000   vcvttps2dq ymm3,[rbx+rcx*4+0x2710]",
            vcvttps2dq(ymm3, Operand256(rbx, rcx, times_4, 10000)));
    COMPARE("c4e36d06cb02         vperm2f128 ymm1,ymm2,ymm3,0x2",
            vperm2f128(ymm1, ymm2, ymm3, 2));

    // vcmp
    COMPARE("c5dcc2e900           vcmpps ymm5,ymm4,ymm1,(eq)",
            vcmpeqps(ymm5, ymm4, ymm1));
    COMPARE("c5ddc2ac8b1027000001 vcmppd ymm5,ymm4,[rbx+rcx*4+0x2710],(lt)",
            vcmpltpd(ymm5, ymm4, Operand(rbx, rcx, times_4, 10000)));
    COMPARE("c5ddc2e902           vcmppd ymm5,ymm4,ymm1,(le)",
            vcmplepd(ymm5, ymm4, ymm1));
    COMPARE("c5dcc2ac8b1027000003 vcmpps ymm5,ymm4,[rbx+rcx*4+0x2710],(unord)",
            vcmpunordps(ymm5, ymm4, Operand(rbx, rcx, times_4, 10000)));
    COMPARE("c5dcc2e904           vcmpps ymm5,ymm4,ymm1,(neq)",
            vcmpneqps(ymm5, ymm4, ymm1));
    COMPARE("c5ddc2ac8b1027000005 vcmppd ymm5,ymm4,[rbx+rcx*4+0x2710],(nlt)",
            vcmpnltpd(ymm5, ymm4, Operand(rbx, rcx, times_4, 10000)));
    COMPARE("c5ddc2ac8b1027000006 vcmppd ymm5,ymm4,[rbx+rcx*4+0x2710],(nle)",
            vcmpnlepd(ymm5, ymm4, Operand(rbx, rcx, times_4, 10000)));
    COMPARE("c5dcc2e90d           vcmpps ymm5,ymm4,ymm1,(ge)",
            vcmpgeps(ymm5, ymm4, ymm1));
    COMPARE("c4e27d17f9           vptest ymm7,ymm1", vptest(ymm7, ymm1));
    COMPARE("c4627d17948b10270000 vptest ymm10,[rbx+rcx*4+0x2710]",
            vptest(ymm10, Operand(rbx, rcx, times_4, 10000)));

    // SSE2_UNOP
    COMPARE("c5fd51ca             vsqrtpd ymm1,ymm2", vsqrtpd(ymm1, ymm2));
    COMPARE("c5fd518c8b10270000   vsqrtpd ymm1,[rbx+rcx*4+0x2710]",
            vsqrtpd(ymm1, Operand(rbx, rcx, times_4, 10000)));
    COMPARE("c5fd5adc             vcvtpd2ps xmm3,ymm4", vcvtpd2ps(xmm3, ymm4));
    COMPARE("c5fd5aa48b10270000   vcvtpd2ps xmm4,[rbx+rcx*4+0x2710]",
            vcvtpd2ps(xmm4, Operand256(rbx, rcx, times_4, 10000)));
    COMPARE("c5fd5bdc             vcvtps2dq ymm3,ymm4", vcvtps2dq(ymm3, ymm4));
    COMPARE("c5fd5bac8b10270000   vcvtps2dq ymm5,[rbx+rcx*4+0x2710]",
            vcvtps2dq(ymm5, Operand(rbx, rcx, times_4, 10000)));
    COMPARE("c4c17de6f8           vcvttpd2dq xmm7,ymm8",
            vcvttpd2dq(xmm7, ymm8));
    COMPARE("c57de68c8b10270000   vcvttpd2dq xmm9,[rbx+rcx*4+0x2710]",
            vcvttpd2dq(xmm9, Operand256(rbx, rcx, times_4, 10000)));
  }

  if (!CpuFeatures::IsSupported(AVX2)) return;
  {
    CpuFeatureScope fscope(t.assm(), AVX2);

    // Short immediate instructions
    COMPARE("c4e27d18d1           vbroadcastss ymm2,xmm1",
            vbroadcastss(ymm2, xmm1));
    COMPARE("c4e27d19f1           vbroadcastsd ymm6,xmm1",
            vbroadcastsd(ymm6, xmm1));
    COMPARE("c4e27d789c8b10270000 vpbroadcastb ymm3,[rbx+rcx*4+0x2710]",
            vpbroadcastb(ymm3, Operand(rbx, rcx, times_4, 10000)));
    COMPARE("c4e27d79d3           vpbroadcastw ymm2,xmm3",
            vpbroadcastw(ymm2, xmm3));
    COMPARE("c4c27d58f8           vpbroadcastd ymm7,xmm8",
            vpbroadcastd(ymm7, xmm8));
    COMPARE("c4627d588c8b10270000 vpbroadcastd ymm9,[rbx+rcx*4+0x2710]",
            vpbroadcastd(ymm9, Operand(rbx, rcx, times_4, 10000)));
    COMPARE("c4e27d1cca           vpabsb ymm1,ymm2", vpabsb(ymm1, ymm2));
    COMPARE("c4e27d1c9c8b10270000 vpabsb ymm3,[rbx+rcx*4+0x2710]",
            vpabsb(ymm3, Operand(rbx, rcx, times_4, 10000)));
    COMPARE("c4e27d1df5           vpabsw ymm6,ymm5", vpabsw(ymm6, ymm5));
    COMPARE("c4c27d1efa           vpabsd ymm7,ymm10", vpabsd(ymm7, ymm10));
    COMPARE("c4e3fd00ebd8         vpermq ymm5,ymm3,0xd8",
            vpermq(ymm5, ymm3, 0xD8));
    COMPARE("c463fd00848b102700001e vpermq ymm8,[rbx+rcx*4+0x2710],0x1e",
            vpermq(ymm8, Operand(rbx, rcx, times_4, 10000), 0x1E));

    // SSE4_UNOP
    COMPARE("c4e27d20f5           vpmovsxbw ymm6,ymm5", vpmovsxbw(ymm6, ymm5));
    COMPARE("c4e27d238c8b10270000 vpmovsxwd ymm1,[rbx+rcx*4+0x2710]",
            vpmovsxwd(ymm1, Operand(rbx, rcx, times_4, 10000)));
    COMPARE("c4627d25f6           vpmovsxdq ymm14,ymm6",
            vpmovsxdq(ymm14, ymm6));
    COMPARE("c4e27d30848b10270000 vpmovzxbw ymm0,[rbx+rcx*4+0x2710]",
            vpmovzxbw(ymm0, Operand(rbx, rcx, times_4, 10000)));
    COMPARE("c4627d31f6           vpmovzxbd ymm14,ymm6",
            vpmovzxbd(ymm14, ymm6));
    COMPARE("c4e27d33bc8b10270000 vpmovzxwd ymm7,[rbx+rcx*4+0x2710]",
            vpmovzxwd(ymm7, Operand(rbx, rcx, times_4, 10000)));
    COMPARE("c4627d35c6           vpmovzxdq ymm8,ymm6", vpmovzxdq(ymm8, ymm6));
  }
}

#ifdef V8_ENABLE_APX_F
TEST_F(DisasmX64Test, DisasmX64CheckOutputAPX) {
  DisassemblerTester t;
  std::string actual;

  // --- REX2-based instructions ---

  // pushpq / poppq
  COMPARE_INSTR("pushpq rax", pushpq(rax));
  COMPARE_INSTR("pushpq rbx", pushpq(rbx));
  COMPARE_INSTR("poppq rax", poppq(rax));
  COMPARE_INSTR("poppq rcx", poppq(rcx));

  // pushq/popq of EGPRs use REX2 with W=0 (no PPX hint).
  COMPARE("d51050               pushq r16", pushq(r16));
  COMPARE("d51150               pushq r24", pushq(r24));
  COMPARE("d51058               popq r16", popq(r16));
  COMPARE("d5115f               popq r31", popq(r31));
  COMPARE("d51850               pushpq r16", pushpq(r16));
  COMPARE("d5195f               poppq r31", poppq(r31));

  // mov between base GPRs and EGPRs (register-direct form)
  COMPARE("d5498bc0             movq r16,r8", movq(r16, r8));
  COMPARE("d5488bc0             movq r16,rax", movq(r16, rax));
  COMPARE("d5188bd0             movq rdx,r16", movq(rdx, r16));
  COMPARE("d55d8bfc             movq r31,r28", movq(r31, r28));
  COMPARE("d5408bc8             movl r17,rax", movl(r17, rax));
  COMPARE("d5108bc0             movl rax,r16", movl(rax, r16));
  COMPARE("d5558bf8             movl r31,r24", movl(r31, r24));

  // mov with EGPRs in memory operands
  COMPARE("d5788b44a108         movq r16,[r17+r20*4+0x8]",
          movq(r16, Operand(r17, r20, times_4, 8)));
  COMPARE("d55d8938             movq [r24],r31", movq(Operand(r24, 0), r31));

  // Map 1 opcodes with EGPRs
  COMPARE("d598c8               bswapq r16", bswapq(r16));
  COMPARE("d59094c0             setzl r16l", setcc(equal, r16));

  // jmpabs (11 bytes, exceeds kHexOffset, use COMPARE with hex)
  COMPARE("d500a1f0debc9a78563412 jmpabs 0x123456789abcdef0",
          jmpabs(Immediate64(0x123456789abcdef0)));

  // --- EVEX-based push2/pop2 ---

  // push2q / push2pq
  COMPARE_INSTR("push2q rbx,rcx", push2q(rbx, rcx));
  COMPARE_INSTR("push2pq rbx,rcx", push2pq(rbx, rcx));

  // pop2q / pop2pq
  COMPARE_INSTR("pop2q rbx,rcx", pop2q(rbx, rcx));
  COMPARE_INSTR("pop2pq rbx,rcx", pop2pq(rbx, rcx));

  // --- CCMP ---

  // ccmpq reg, reg
  COMPARE_INSTR("ccmpzq rdx,rcx", ccmpq(rdx, rcx, {}, equal));
  COMPARE_INSTR("ccmplq rdx,rcx", ccmpq(rdx, rcx, {}, less));

  // ccmpq reg, imm8 (sign-extended)
  COMPARE_INSTR("ccmpzq rdx,0xc", ccmpq(rdx, Immediate(12), {}, equal));

  // ccmpq reg, imm32
  COMPARE_INSTR("ccmpzq rdx,0x3039", ccmpq(rdx, Immediate(12345), {}, equal));

  // ccmpl reg, reg
  COMPARE_INSTR("ccmpzl rdx,rcx", ccmpl(rdx, rcx, {}, equal));

  // ccmpq Operand, reg
  COMPARE_INSTR("ccmpzq [rbx],rcx", ccmpq(Operand(rbx, 0), rcx, {}, equal));

  // --- CTEST ---

  // ctestq reg, reg (disasm prints rm,reg order for opcode 0x85)
  COMPARE_INSTR("ctestzq rcx,rdx", ctestq(rdx, rcx, {}, equal));

  // ctestq reg, imm32
  COMPARE_INSTR("ctestzq rdx,0x3039", ctestq(rdx, Immediate(12345), {}, equal));

  // ctestl reg, reg (disasm prints rm,reg order for opcode 0x85)
  COMPARE_INSTR("ctestzl rcx,rdx", ctestl(rdx, rcx, {}, equal));

  // --- SETZUCC ---

  COMPARE_INSTR("setzuz rdx", setzucc(equal, rdx));
  COMPARE_INSTR("setzul rdx", setzucc(less, rdx));

  // --- CMOVcc NDD (3-operand) ---

  // cmovq with NDD: cmovzq ndd, reg, rm (ND=1, NF=0)
  COMPARE("62f4fc1844d1         cmovzq rax,rdx,rcx",
          cmovq(equal, rax, rdx, rcx));
  COMPARE_INSTR("cmovlq rax,rdx,rcx", cmovq(less, rax, rdx, rcx));
  // cmovl with NDD
  COMPARE_INSTR("cmovzl rax,rdx,rcx", cmovl(equal, rax, rdx, rcx));
  // cmovq with NDD and Operand
  COMPARE_INSTR("cmovzq rax,rdx,[rbx]",
                cmovq(equal, rax, rdx, Operand(rbx, 0)));

  // --- CFCMOVcc ---

  // cfcmov 2-operand (reg, reg): ND=0, NF=0
  COMPARE_INSTR("cfcmovzq rdx,rcx", cfcmovq(equal, rdx, rcx));
  COMPARE_INSTR("cfcmovlq rdx,rcx", cfcmovq(less, rdx, rcx));

  // cfcmov 2-operand (reg, Operand): ND=0, NF=0
  COMPARE_INSTR("cfcmovzq rdx,[rbx]", cfcmovq(equal, rdx, Operand(rbx, 0)));

  // cfcmov 2-operand (Operand, reg): ND=0, NF=1
  COMPARE("62f4fc0c4413         cfcmovzq [rbx],rdx",
          cfcmovq(equal, Operand(rbx, 0), rdx));

  // cfcmov 3-operand NDD (ndd, reg, reg): ND=1, NF=1
  COMPARE_INSTR("cfcmovzq rax,rdx,rcx", cfcmovq(equal, rax, rdx, rcx));

  // cfcmov 3-operand NDD (ndd, reg, Operand): ND=1, NF=1
  COMPARE_INSTR("cfcmovzq rax,rdx,[rbx]",
                cfcmovq(equal, rax, rdx, Operand(rbx, 0)));

  // cfcmovl variants
  COMPARE_INSTR("cfcmovzl rdx,rcx", cfcmovl(equal, rdx, rcx));

  // --- NDD Arithmetic ---

  // addq NDD: 3-operand (dst, src1, src2)
  COMPARE_INSTR("addq rax,rdx,rcx", addq(rax, rdx, rcx));
  COMPARE_INSTR("addl rax,rdx,rcx", addl(rax, rdx, rcx));

  // addq NDD with Operand
  COMPARE_INSTR("addq rax,rdx,[rbx]", addq(rax, rdx, Operand(rbx, 0)));

  // subq NDD
  COMPARE_INSTR("subq rax,rdx,rcx", subq(rax, rdx, rcx));

  // andq NDD
  COMPARE_INSTR("andq rax,rdx,rcx", andq(rax, rdx, rcx));

  // orq NDD
  COMPARE_INSTR("orq rax,rdx,rcx", orq(rax, rdx, rcx));

  // xorq NDD
  COMPARE_INSTR("xorq rax,rdx,rcx", xorq(rax, rdx, rcx));

  // --- NDD Immediate Arithmetic ---

  // addq NDD with imm8
  COMPARE_INSTR("addq rax,rdx,0xc", addq(rax, rdx, Immediate(12)));

  // addq NDD with imm32
  COMPARE_INSTR("addq rax,rdx,0x3039", addq(rax, rdx, Immediate(12345)));

  // subq NDD with imm8
  COMPARE_INSTR("subq rax,rdx,0xc", subq(rax, rdx, Immediate(12)));

  // andq NDD with imm8
  COMPARE_INSTR("andq rax,rdx,0x3", andq(rax, rdx, Immediate(3)));

  // orq NDD with imm8
  COMPARE_INSTR("orq rax,rdx,0x3", orq(rax, rdx, Immediate(3)));

  // xorq NDD with imm8
  COMPARE_INSTR("xorq rax,rdx,0x3", xorq(rax, rdx, Immediate(3)));

  // --- NDD IMUL ---

  // imulq NDD: 3-operand (dst, src1, src2)
  COMPARE_INSTR("imulq rax,rdx,rcx", imulq(rax, rdx, rcx));
  COMPARE_INSTR("imull rax,rdx,rcx", imull(rax, rdx, rcx));

  // imulq NDD with Operand
  COMPARE_INSTR("imulq rax,rdx,[rbx]", imulq(rax, rdx, Operand(rbx, 0)));
  COMPARE_INSTR("imull rax,rdx,[rbx]", imull(rax, rdx, Operand(rbx, 0)));

  // --- NDD NOT / NEG ---

  // notq NDD
  COMPARE_INSTR("notq rax,rdx", notq(rax, rdx));
  COMPARE_INSTR("notl rax,rdx", notl(rax, rdx));
  // notq NDD with Operand
  COMPARE_INSTR("notq rax,[rbx]", notq(rax, Operand(rbx, 0)));

  // negq NDD
  COMPARE_INSTR("negq rax,rdx", negq(rax, rdx));
  COMPARE_INSTR("negl rax,rdx", negl(rax, rdx));
  // negq NDD with Operand
  COMPARE_INSTR("negq rax,[rbx]", negq(rax, Operand(rbx, 0)));

  // --- NDD Shift ---

  // shlq NDD with immediate
  COMPARE_INSTR("shlq rax,rdx,0x6", shlq(rax, rdx, Immediate(6)));
  // shlq NDD with immediate 1 (special encoding)
  COMPARE_INSTR("shlq rax,rdx,1", shlq(rax, rdx, Immediate(1)));
  // shlq NDD with cl
  COMPARE_INSTR("shlq rax,rdx,cl", shlq_cl(rax, rdx));
  // shll NDD
  COMPARE_INSTR("shll rax,rdx,0x6", shll(rax, rdx, Immediate(6)));

  // shrq NDD
  COMPARE_INSTR("shrq rax,rdx,0x7", shrq(rax, rdx, Immediate(7)));
  COMPARE_INSTR("shrq rax,rdx,1", shrq(rax, rdx, Immediate(1)));
  COMPARE_INSTR("shrq rax,rdx,cl", shrq_cl(rax, rdx));

  // sarq NDD
  COMPARE_INSTR("sarq rax,rdx,0x6", sarq(rax, rdx, Immediate(6)));
  COMPARE_INSTR("sarq rax,rdx,1", sarq(rax, rdx, Immediate(1)));
  COMPARE_INSTR("sarq rax,rdx,cl", sarq_cl(rax, rdx));

  // rolq NDD
  COMPARE_INSTR("rolq rax,rdx,0x3", rolq(rax, rdx, Immediate(3)));

  // rorq NDD
  COMPARE_INSTR("rorq rax,rdx,0x3", rorq(rax, rdx, Immediate(3)));

  // Shift NDD with Operand
  COMPARE_INSTR("shlq rax,[rbx],0x6", shlq(rax, Operand(rbx, 0), Immediate(6)));
  COMPARE_INSTR("shlq rax,[rbx],cl", shlq_cl(rax, Operand(rbx, 0)));

  // --- EVEX map 4 with r8..r15 (REX-range registers, no R4/X4/B4/V4) ---

  COMPARE_INSTR("push2q r8,r15", push2q(r8, r15));
  COMPARE_INSTR("pop2q r15,r8", pop2q(r15, r8));
  COMPARE_INSTR("ccmpzq r9,r10", ccmpq(r9, r10, {}, equal));
  COMPARE_INSTR("ccmpzq r11,[r12+r13*4+0x8]",
                ccmpq(r11, Operand(r12, r13, times_4, 8), {}, equal));
  COMPARE_INSTR("ctestzq r14,r8", ctestq(r8, r14, {}, equal));
  COMPARE_INSTR("cmovzq r8,r9,r10", cmovq(equal, r8, r9, r10));
  COMPARE_INSTR("addq r15,r14,r13", addq(r15, r14, r13));
  COMPARE_INSTR("addq r8,rax,[r9+r12*2+0x8]",
                addq(r8, rax, Operand(r9, r12, times_2, 8)));
  COMPARE_INSTR("subq rax,r12,[rsp+r13*1+0x10]",
                subq(rax, r12, Operand(rsp, r13, times_1, 16)));
  COMPARE_INSTR("shlq r11,r12,0x6", shlq(r11, r12, Immediate(6)));

  // --- EVEX map 4 with r16..r31 ---
  // Register operands use R4 (reg), B4 (rm) and V4 (ndd); memory operands use
  // B4 for the base and X4 (~EVEX.U) for the index.

  COMPARE_INSTR("push2q r16,r17", push2q(r16, r17));
  COMPARE_INSTR("push2pq r31,rcx", push2pq(r31, rcx));
  COMPARE_INSTR("pop2q r16,r17", pop2q(r16, r17));
  COMPARE_INSTR("pop2pq rbx,r31", pop2pq(rbx, r31));

  COMPARE_INSTR("ccmpzq r16,r17", ccmpq(r16, r17, {}, equal));
  COMPARE_INSTR("ccmpzq r24,0xc", ccmpq(r24, Immediate(12), {}, equal));
  COMPARE_INSTR("ccmpzq r16,[r17+r20*4+0x8]",
                ccmpq(r16, Operand(r17, r20, times_4, 8), {}, equal));
  COMPARE_INSTR("ccmpzq [r25+r12*1+0x10],rcx",
                ccmpq(Operand(r25, r12, times_1, 16), rcx, {}, equal));
  COMPARE_INSTR("ctestzq r17,r31", ctestq(r31, r17, {}, equal));

  COMPARE_INSTR("setzuz r16", setzucc(equal, r16));

  COMPARE_INSTR("cmovzq r16,r17,r18", cmovq(equal, r16, r17, r18));
  COMPARE_INSTR("cmovzq r31,rdx,[r24+r20*8+0x8]",
                cmovq(equal, r31, rdx, Operand(r24, r20, times_8, 8)));
  COMPARE_INSTR("cfcmovzq r16,r17", cfcmovq(equal, r16, r17));
  COMPARE_INSTR("cfcmovzq [r17],r18", cfcmovq(equal, Operand(r17, 0), r18));

  COMPARE_INSTR("addq r16,r17,r18", addq(r16, r17, r18));
  COMPARE_INSTR("addq r31,r30,[r29+r28*2+0x8]",
                addq(r31, r30, Operand(r29, r28, times_2, 8)));
  COMPARE_INSTR("subl r20,rdx,r23", subl(r20, rdx, r23));
  COMPARE_INSTR("andq rax,r19,rcx", andq(rax, r19, rcx));
  COMPARE_INSTR("orq r16,rdx,r17", orq(r16, rdx, r17));
  COMPARE_INSTR("xorq r16,r17,0x3", xorq(r16, r17, Immediate(3)));
  COMPARE_INSTR("addq r24,[r16+0x8],0x3",
                addq(r24, Operand(r16, 8), Immediate(3)));
  COMPARE_INSTR("imulq r16,r17,r18", imulq(r16, r17, r18));
  COMPARE_INSTR("negq r16,r17", negq(r16, r17));
  COMPARE_INSTR("notq r31,[r20]", notq(r31, Operand(r20, 0)));
  COMPARE_INSTR("shlq r16,r17,0x6", shlq(r16, r17, Immediate(6)));
  COMPARE_INSTR("sarq r16,r17,cl", sarq_cl(r16, r17));
}
#endif  // V8_ENABLE_APX_F

#ifdef V8_ENABLE_AVX10_1
TEST_F(DisasmX64Test, DisasmX64CheckOutputAVX10FP16) {
  DisassemblerTester t;
  std::string actual;
  CpuFeatureScope fscope(&t.assm_, AVX10_1,
                         CpuFeatureScope::kDontCheckSupported);

  COMPARE_INSTR("vaddph xmm3,xmm2,xmm1", vaddph(xmm3, xmm2, xmm1));
  COMPARE_INSTR("vaddph ymm3,ymm2,ymm1", vaddph(ymm3, ymm2, ymm1));
  COMPARE_INSTR("vaddph xmm19,xmm18,xmm17", vaddph(xmm19, xmm18, xmm17));
  COMPARE_INSTR("vaddph ymm31,ymm30,ymm29", vaddph(ymm31, ymm30, ymm29));
  COMPARE_INSTR("vaddph xmm3,xmm3,xmm1", vaddph(xmm3, xmm3, xmm1));
  COMPARE_INSTR("vaddph xmm3,xmm2,xmm3", vaddph(xmm3, xmm2, xmm3));
  COMPARE_INSTR("vaddph xmm3,xmm3,xmm3", vaddph(xmm3, xmm3, xmm3));
  COMPARE_INSTR("vaddph ymm3,ymm3,ymm1", vaddph(ymm3, ymm3, ymm1));
  COMPARE_INSTR("vaddph ymm3,ymm2,ymm3", vaddph(ymm3, ymm2, ymm3));
  COMPARE_INSTR("vaddph ymm3,ymm3,ymm3", vaddph(ymm3, ymm3, ymm3));
  COMPARE_INSTR("vaddph xmm3,xmm2,[rbx+0x40]",
                vaddph(xmm3, xmm2, Operand(rbx, 64)));
  COMPARE_INSTR("vaddph ymm3,ymm2,[rbx+0x80]",
                vaddph(ymm3, ymm2, Operand(rbx, 128)));
  COMPARE_INSTR("vaddph xmm3,xmm2,[rbx-0x10]",
                vaddph(xmm3, xmm2, Operand(rbx, -16)));
  COMPARE_INSTR("vaddph ymm3,ymm2,[rbx-0x20]",
                vaddph(ymm3, ymm2, Operand(rbx, -32)));
  COMPARE_INSTR("vaddph xmm3,xmm2,[rbx+0x14]",
                vaddph(xmm3, xmm2, Operand(rbx, 20)));
  COMPARE_INSTR("vaddph ymm3,ymm2,[rbx+0x24]",
                vaddph(ymm3, ymm2, Operand(rbx, 36)));
  COMPARE_INSTR("vaddph xmm3,xmm2,[rbx+0x800]",
                vaddph(xmm3, xmm2, Operand(rbx, 2048)));
  COMPARE_INSTR("vaddph ymm3,ymm2,[rbx+0x1000]",
                vaddph(ymm3, ymm2, Operand(rbx, 4096)));
  COMPARE_INSTR("vaddph xmm19,xmm18,[r12+r13*2+0x40]",
                vaddph(xmm19, xmm18, Operand(r12, r13, times_2, 64)));
  COMPARE_INSTR("vaddph ymm19,ymm18,[r12+r13*2+0x80]",
                vaddph(ymm19, ymm18, Operand(r12, r13, times_2, 128)));
#ifdef V8_ENABLE_APX_F
  // EGPR base/index: EVEX.B4 (byte1 bit 3) and EVEX.X4 (~EVEX.U).
  COMPARE_INSTR("vaddph xmm3,xmm2,[r17+r20*4+0x40]",
                vaddph(xmm3, xmm2, Operand(r17, r20, times_4, 64)));
  COMPARE_INSTR("vaddph ymm19,ymm18,[r31+0x80]",
                vaddph(ymm19, ymm18, Operand(r31, 128)));
  COMPARE_INSTR("vaddph xmm3,xmm2,[rbx+r28*2+0x40]",
                vaddph(xmm3, xmm2, Operand(rbx, r28, times_2, 64)));
#endif  // V8_ENABLE_APX_F
  Label xmm_label, ymm_label;
  t.assm_.bind(&xmm_label);
  COMPARE_INSTR("vaddph xmm3,xmm2,[rip+0xfffffff6]",
                vaddph(xmm3, xmm2, Operand(&xmm_label)));
  t.assm_.bind(&ymm_label);
  COMPARE_INSTR("vaddph ymm3,ymm2,[rip+0xfffffff6]",
                vaddph(ymm3, ymm2, Operand(&ymm_label)));
}

TEST_F(DisasmX64Test, DisasmX64CheckOutputAVX10Vsubph) {
  DisassemblerTester t;
  std::string actual;
  CpuFeatureScope fscope(&t.assm_, AVX10_1,
                         CpuFeatureScope::kDontCheckSupported);

  COMPARE_INSTR("vsubph xmm3,xmm2,xmm1", vsubph(xmm3, xmm2, xmm1));
  COMPARE_INSTR("vsubph ymm3,ymm2,ymm1", vsubph(ymm3, ymm2, ymm1));
  COMPARE_INSTR("vsubph xmm19,xmm18,xmm17", vsubph(xmm19, xmm18, xmm17));
  COMPARE_INSTR("vsubph ymm31,ymm30,ymm29", vsubph(ymm31, ymm30, ymm29));
  COMPARE_INSTR("vsubph xmm3,xmm3,xmm1", vsubph(xmm3, xmm3, xmm1));
  COMPARE_INSTR("vsubph xmm3,xmm2,xmm3", vsubph(xmm3, xmm2, xmm3));
  COMPARE_INSTR("vsubph xmm3,xmm3,xmm3", vsubph(xmm3, xmm3, xmm3));
  COMPARE_INSTR("vsubph ymm3,ymm3,ymm1", vsubph(ymm3, ymm3, ymm1));
  COMPARE_INSTR("vsubph ymm3,ymm2,ymm3", vsubph(ymm3, ymm2, ymm3));
  COMPARE_INSTR("vsubph ymm3,ymm3,ymm3", vsubph(ymm3, ymm3, ymm3));
  COMPARE_INSTR("vsubph xmm3,xmm2,[rbx+0x7f0]",
                vsubph(xmm3, xmm2, Operand(rbx, 2032)));
  COMPARE_INSTR("vsubph ymm3,ymm2,[rbx+0xfe0]",
                vsubph(ymm3, ymm2, Operand(rbx, 4064)));
  COMPARE_INSTR("vsubph xmm3,xmm2,[rbx-0x800]",
                vsubph(xmm3, xmm2, Operand(rbx, -2048)));
  COMPARE_INSTR("vsubph ymm3,ymm2,[rbx-0x1000]",
                vsubph(ymm3, ymm2, Operand(rbx, -4096)));
  COMPARE_INSTR("vsubph xmm3,xmm2,[rbx+0x14]",
                vsubph(xmm3, xmm2, Operand(rbx, 20)));
  COMPARE_INSTR("vsubph ymm3,ymm2,[rbx+0x24]",
                vsubph(ymm3, ymm2, Operand(rbx, 36)));
  COMPARE_INSTR("vsubph xmm3,xmm2,[rbx+0x800]",
                vsubph(xmm3, xmm2, Operand(rbx, 2048)));
  COMPARE_INSTR("vsubph ymm3,ymm2,[rbx+0x1000]",
                vsubph(ymm3, ymm2, Operand(rbx, 4096)));
  COMPARE_INSTR("vsubph xmm19,xmm18,[r12+r13*2+0x40]",
                vsubph(xmm19, xmm18, Operand(r12, r13, times_2, 64)));
  COMPARE_INSTR("vsubph ymm19,ymm18,[r12+r13*2+0x80]",
                vsubph(ymm19, ymm18, Operand(r12, r13, times_2, 128)));
  Label xmm_label, ymm_label;
  t.assm_.bind(&xmm_label);
  COMPARE_INSTR("vsubph xmm3,xmm2,[rip+0xfffffff6]",
                vsubph(xmm3, xmm2, Operand(&xmm_label)));
  t.assm_.bind(&ymm_label);
  COMPARE_INSTR("vsubph ymm3,ymm2,[rip+0xfffffff6]",
                vsubph(ymm3, ymm2, Operand(&ymm_label)));
}

TEST_F(DisasmX64Test, DisasmX64CheckOutputAVX10MinMaxPh) {
  for (bool is_min : {true, false}) {
    DisassemblerTester tester;
    CpuFeatureScope scope(&tester.assm_, AVX10_1,
                          CpuFeatureScope::kDontCheckSupported);
    auto compare = [&](const char* operands, auto dst, auto src1, auto src2) {
      tester.prev_offset = tester.pc_offset();
      if (is_min) {
        tester.assm_.vminph(dst, src1, src2);
      } else {
        tester.assm_.vmaxph(dst, src1, src2);
      }
      std::string actual = tester.InstructionDecode();
      std::string expected = is_min ? "vminph " : "vmaxph ";
      CHECK_EQ(expected + operands, actual.substr(kHexOffset));
    };

    compare("xmm3,xmm2,xmm1", xmm3, xmm2, xmm1);
    compare("ymm3,ymm2,ymm1", ymm3, ymm2, ymm1);
    compare("xmm19,xmm18,xmm17", xmm19, xmm18, xmm17);
    compare("ymm31,ymm30,ymm29", ymm31, ymm30, ymm29);
    compare("xmm3,xmm3,xmm1", xmm3, xmm3, xmm1);
    compare("xmm3,xmm2,xmm3", xmm3, xmm2, xmm3);
    compare("xmm3,xmm3,xmm3", xmm3, xmm3, xmm3);
    compare("ymm3,ymm3,ymm1", ymm3, ymm3, ymm1);
    compare("ymm3,ymm2,ymm3", ymm3, ymm2, ymm3);
    compare("ymm3,ymm3,ymm3", ymm3, ymm3, ymm3);
    compare("xmm3,xmm2,[rbx+0x7f0]", xmm3, xmm2, Operand(rbx, 2032));
    compare("ymm3,ymm2,[rbx+0xfe0]", ymm3, ymm2, Operand(rbx, 4064));
    compare("xmm3,xmm2,[rbx-0x800]", xmm3, xmm2, Operand(rbx, -2048));
    compare("ymm3,ymm2,[rbx-0x1000]", ymm3, ymm2, Operand(rbx, -4096));
    compare("xmm3,xmm2,[rbx+0x14]", xmm3, xmm2, Operand(rbx, 20));
    compare("ymm3,ymm2,[rbx+0x24]", ymm3, ymm2, Operand(rbx, 36));
    compare("xmm3,xmm2,[rbx+0x800]", xmm3, xmm2, Operand(rbx, 2048));
    compare("ymm3,ymm2,[rbx+0x1000]", ymm3, ymm2, Operand(rbx, 4096));
    compare("xmm19,xmm18,[r12+r13*2+0x40]", xmm19, xmm18,
            Operand(r12, r13, times_2, 64));
    compare("ymm19,ymm18,[r12+r13*2+0x80]", ymm19, ymm18,
            Operand(r12, r13, times_2, 128));
    Label xmm_label, ymm_label;
    tester.assm_.bind(&xmm_label);
    compare("xmm3,xmm2,[rip+0xfffffff6]", xmm3, xmm2, Operand(&xmm_label));
    tester.assm_.bind(&ymm_label);
    compare("ymm3,ymm2,[rip+0xfffffff6]", ymm3, ymm2, Operand(&ymm_label));
  }
}

TEST_F(DisasmX64Test, DisasmX64CheckOutputAVX10Vmulph) {
  DisassemblerTester t;
  std::string actual;
  CpuFeatureScope fscope(&t.assm_, AVX10_1,
                         CpuFeatureScope::kDontCheckSupported);

  COMPARE_INSTR("vmulph xmm3,xmm2,xmm1", vmulph(xmm3, xmm2, xmm1));
  COMPARE_INSTR("vmulph ymm3,ymm2,ymm1", vmulph(ymm3, ymm2, ymm1));
  COMPARE_INSTR("vmulph xmm19,xmm18,xmm17", vmulph(xmm19, xmm18, xmm17));
  COMPARE_INSTR("vmulph ymm31,ymm30,ymm29", vmulph(ymm31, ymm30, ymm29));
  COMPARE_INSTR("vmulph xmm3,xmm3,xmm1", vmulph(xmm3, xmm3, xmm1));
  COMPARE_INSTR("vmulph xmm3,xmm2,xmm3", vmulph(xmm3, xmm2, xmm3));
  COMPARE_INSTR("vmulph xmm3,xmm3,xmm3", vmulph(xmm3, xmm3, xmm3));
  COMPARE_INSTR("vmulph ymm3,ymm3,ymm1", vmulph(ymm3, ymm3, ymm1));
  COMPARE_INSTR("vmulph ymm3,ymm2,ymm3", vmulph(ymm3, ymm2, ymm3));
  COMPARE_INSTR("vmulph ymm3,ymm3,ymm3", vmulph(ymm3, ymm3, ymm3));
  COMPARE_INSTR("vmulph xmm3,xmm2,[rbx+0x7f0]",
                vmulph(xmm3, xmm2, Operand(rbx, 2032)));
  COMPARE_INSTR("vmulph ymm3,ymm2,[rbx+0xfe0]",
                vmulph(ymm3, ymm2, Operand(rbx, 4064)));
  COMPARE_INSTR("vmulph xmm3,xmm2,[rbx-0x800]",
                vmulph(xmm3, xmm2, Operand(rbx, -2048)));
  COMPARE_INSTR("vmulph ymm3,ymm2,[rbx-0x1000]",
                vmulph(ymm3, ymm2, Operand(rbx, -4096)));
  COMPARE_INSTR("vmulph xmm3,xmm2,[rbx+0x14]",
                vmulph(xmm3, xmm2, Operand(rbx, 20)));
  COMPARE_INSTR("vmulph ymm3,ymm2,[rbx+0x24]",
                vmulph(ymm3, ymm2, Operand(rbx, 36)));
  COMPARE_INSTR("vmulph xmm3,xmm2,[rbx+0x800]",
                vmulph(xmm3, xmm2, Operand(rbx, 2048)));
  COMPARE_INSTR("vmulph ymm3,ymm2,[rbx+0x1000]",
                vmulph(ymm3, ymm2, Operand(rbx, 4096)));
  COMPARE_INSTR("vmulph xmm19,xmm18,[r12+r13*2+0x40]",
                vmulph(xmm19, xmm18, Operand(r12, r13, times_2, 64)));
  COMPARE_INSTR("vmulph ymm19,ymm18,[r12+r13*2+0x80]",
                vmulph(ymm19, ymm18, Operand(r12, r13, times_2, 128)));
  Label xmm_label, ymm_label;
  t.assm_.bind(&xmm_label);
  COMPARE_INSTR("vmulph xmm3,xmm2,[rip+0xfffffff6]",
                vmulph(xmm3, xmm2, Operand(&xmm_label)));
  t.assm_.bind(&ymm_label);
  COMPARE_INSTR("vmulph ymm3,ymm2,[rip+0xfffffff6]",
                vmulph(ymm3, ymm2, Operand(&ymm_label)));
}

TEST_F(DisasmX64Test, DisasmX64CheckOutputAVX10Vdivph) {
  DisassemblerTester tester;
  CpuFeatureScope fscope(&tester.assm_, AVX10_1,
                         CpuFeatureScope::kDontCheckSupported);
  auto compare = [&](const char* expected, auto dst, auto lhs, auto rhs) {
    tester.prev_offset = tester.pc_offset();
    tester.assm_.vdivph(dst, lhs, rhs);
    std::string actual = tester.InstructionDecode();
    CHECK_EQ(expected, actual.substr(kHexOffset));
  };

  compare("vdivph xmm3,xmm2,xmm1", xmm3, xmm2, xmm1);
  compare("vdivph ymm3,ymm2,ymm1", ymm3, ymm2, ymm1);
  compare("vdivph xmm19,xmm18,xmm17", xmm19, xmm18, xmm17);
  compare("vdivph ymm31,ymm30,ymm29", ymm31, ymm30, ymm29);
  compare("vdivph xmm3,xmm3,xmm1", xmm3, xmm3, xmm1);
  compare("vdivph xmm3,xmm2,xmm3", xmm3, xmm2, xmm3);
  compare("vdivph xmm3,xmm3,xmm3", xmm3, xmm3, xmm3);
  compare("vdivph ymm3,ymm3,ymm1", ymm3, ymm3, ymm1);
  compare("vdivph ymm3,ymm2,ymm3", ymm3, ymm2, ymm3);
  compare("vdivph ymm3,ymm3,ymm3", ymm3, ymm3, ymm3);
  compare("vdivph xmm3,xmm2,[rbx+0x7f0]", xmm3, xmm2, Operand(rbx, 2032));
  compare("vdivph ymm3,ymm2,[rbx+0xfe0]", ymm3, ymm2, Operand(rbx, 4064));
  compare("vdivph xmm3,xmm2,[rbx-0x800]", xmm3, xmm2, Operand(rbx, -2048));
  compare("vdivph ymm3,ymm2,[rbx-0x1000]", ymm3, ymm2, Operand(rbx, -4096));
  compare("vdivph xmm3,xmm2,[rbx+0x14]", xmm3, xmm2, Operand(rbx, 20));
  compare("vdivph ymm3,ymm2,[rbx+0x24]", ymm3, ymm2, Operand(rbx, 36));
  compare("vdivph xmm3,xmm2,[rbx+0x800]", xmm3, xmm2, Operand(rbx, 2048));
  compare("vdivph ymm3,ymm2,[rbx+0x1000]", ymm3, ymm2, Operand(rbx, 4096));
  compare("vdivph xmm19,xmm18,[r12+r13*2+0x40]", xmm19, xmm18,
          Operand(r12, r13, times_2, 64));
  compare("vdivph ymm19,ymm18,[r12+r13*2+0x80]", ymm19, ymm18,
          Operand(r12, r13, times_2, 128));
  Label xmm_label, ymm_label;
  tester.assm_.bind(&xmm_label);
  compare("vdivph xmm3,xmm2,[rip+0xfffffff6]", xmm3, xmm2, Operand(&xmm_label));
  tester.assm_.bind(&ymm_label);
  compare("vdivph ymm3,ymm2,[rip+0xfffffff6]", ymm3, ymm2, Operand(&ymm_label));
}

TEST_F(DisasmX64Test, DisasmX64CheckOutputAVX10Vsqrtph) {
  DisassemblerTester tester;
  CpuFeatureScope fscope(&tester.assm_, AVX10_1,
                         CpuFeatureScope::kDontCheckSupported);
  auto compare = [&](const char* expected, auto dst, auto src) {
    tester.prev_offset = tester.pc_offset();
    tester.assm_.vsqrtph(dst, src);
    std::string actual = tester.InstructionDecode();
    CHECK_EQ(expected, actual.substr(kHexOffset));
  };

  compare("vsqrtph xmm3,xmm1", xmm3, xmm1);
  compare("vsqrtph ymm3,ymm1", ymm3, ymm1);
  compare("vsqrtph xmm19,xmm17", xmm19, xmm17);
  compare("vsqrtph ymm31,ymm29", ymm31, ymm29);
  compare("vsqrtph xmm3,xmm3", xmm3, xmm3);
  compare("vsqrtph ymm3,ymm3", ymm3, ymm3);
  compare("vsqrtph xmm3,[rbx+0x7f0]", xmm3, Operand(rbx, 2032));
  compare("vsqrtph ymm3,[rbx+0xfe0]", ymm3, Operand(rbx, 4064));
  compare("vsqrtph xmm3,[rbx-0x800]", xmm3, Operand(rbx, -2048));
  compare("vsqrtph ymm3,[rbx-0x1000]", ymm3, Operand(rbx, -4096));
  compare("vsqrtph xmm3,[rbx+0x14]", xmm3, Operand(rbx, 20));
  compare("vsqrtph ymm3,[rbx+0x24]", ymm3, Operand(rbx, 36));
  compare("vsqrtph xmm3,[rbx+0x800]", xmm3, Operand(rbx, 2048));
  compare("vsqrtph ymm3,[rbx+0x1000]", ymm3, Operand(rbx, 4096));
  compare("vsqrtph xmm19,[r12+r13*2+0x40]", xmm19,
          Operand(r12, r13, times_2, 64));
  compare("vsqrtph ymm19,[r12+r13*2+0x80]", ymm19,
          Operand(r12, r13, times_2, 128));
  Label xmm_label, ymm_label;
  tester.assm_.bind(&xmm_label);
  compare("vsqrtph xmm3,[rip+0xfffffff6]", xmm3, Operand(&xmm_label));
  tester.assm_.bind(&ymm_label);
  compare("vsqrtph ymm3,[rip+0xfffffff6]", ymm3, Operand(&ymm_label));
}

TEST_F(DisasmX64Test, DisasmX64CheckOutputAVX10Vrndscaleph) {
  for (RoundingMode mode :
       {kRoundToNearest, kRoundDown, kRoundUp, kRoundToZero}) {
    DisassemblerTester tester;
    CpuFeatureScope fscope(&tester.assm_, AVX10_1,
                           CpuFeatureScope::kDontCheckSupported);
    auto compare = [&](const char* operands, auto dst, auto src) {
      tester.prev_offset = tester.pc_offset();
      tester.assm_.vrndscaleph(dst, src, mode);
      std::string actual = tester.InstructionDecode();
      std::string expected = std::string("vrndscaleph ") + operands + ",0x";
      expected += "89ab"[mode];
      CHECK_EQ(expected, actual.substr(kHexOffset));
    };

    compare("xmm3,xmm1", xmm3, xmm1);
    compare("ymm3,ymm1", ymm3, ymm1);
    compare("xmm19,xmm17", xmm19, xmm17);
    compare("ymm31,ymm29", ymm31, ymm29);
    compare("xmm3,xmm3", xmm3, xmm3);
    compare("ymm3,ymm3", ymm3, ymm3);
  }
}

TEST_F(DisasmX64Test, DisasmX64CheckOutputAVX10FmaPh) {
  DisassemblerTester t;
  std::string actual;
  CpuFeatureScope fscope(&t.assm_, AVX10_1,
                         CpuFeatureScope::kDontCheckSupported);

  COMPARE_INSTR("vfmadd213ph xmm3,xmm2,xmm1", vfmadd213ph(xmm3, xmm2, xmm1));
  COMPARE_INSTR("vfmadd213ph ymm3,ymm2,ymm1", vfmadd213ph(ymm3, ymm2, ymm1));
  COMPARE_INSTR("vfmadd213ph xmm19,xmm18,xmm17",
                vfmadd213ph(xmm19, xmm18, xmm17));
  COMPARE_INSTR("vfmadd213ph ymm31,ymm30,ymm29",
                vfmadd213ph(ymm31, ymm30, ymm29));
  COMPARE_INSTR("vfmadd213ph xmm3,xmm3,xmm1", vfmadd213ph(xmm3, xmm3, xmm1));
  COMPARE_INSTR("vfmadd213ph xmm3,xmm2,xmm3", vfmadd213ph(xmm3, xmm2, xmm3));
  COMPARE_INSTR("vfmadd213ph xmm3,xmm3,xmm3", vfmadd213ph(xmm3, xmm3, xmm3));
  COMPARE_INSTR("vfmadd213ph ymm3,ymm3,ymm1", vfmadd213ph(ymm3, ymm3, ymm1));
  COMPARE_INSTR("vfmadd213ph ymm3,ymm2,ymm3", vfmadd213ph(ymm3, ymm2, ymm3));
  COMPARE_INSTR("vfmadd213ph ymm3,ymm3,ymm3", vfmadd213ph(ymm3, ymm3, ymm3));
  COMPARE_INSTR("vfmadd213ph xmm3,xmm2,[rbx+0x7f0]",
                vfmadd213ph(xmm3, xmm2, Operand(rbx, 2032)));
  COMPARE_INSTR("vfmadd213ph ymm3,ymm2,[rbx+0xfe0]",
                vfmadd213ph(ymm3, ymm2, Operand(rbx, 4064)));
  COMPARE_INSTR("vfmadd213ph xmm3,xmm2,[rbx-0x800]",
                vfmadd213ph(xmm3, xmm2, Operand(rbx, -2048)));
  COMPARE_INSTR("vfmadd213ph ymm3,ymm2,[rbx-0x1000]",
                vfmadd213ph(ymm3, ymm2, Operand(rbx, -4096)));
  COMPARE_INSTR("vfmadd213ph xmm3,xmm2,[rbx+0x14]",
                vfmadd213ph(xmm3, xmm2, Operand(rbx, 20)));
  COMPARE_INSTR("vfmadd213ph ymm3,ymm2,[rbx+0x24]",
                vfmadd213ph(ymm3, ymm2, Operand(rbx, 36)));
  COMPARE_INSTR("vfmadd213ph xmm3,xmm2,[rbx+0x800]",
                vfmadd213ph(xmm3, xmm2, Operand(rbx, 2048)));
  COMPARE_INSTR("vfmadd213ph ymm3,ymm2,[rbx+0x1000]",
                vfmadd213ph(ymm3, ymm2, Operand(rbx, 4096)));
  COMPARE_INSTR("vfmadd213ph xmm19,xmm18,[r12+r13*2+0x40]",
                vfmadd213ph(xmm19, xmm18, Operand(r12, r13, times_2, 64)));
  COMPARE_INSTR("vfmadd213ph ymm19,ymm18,[r12+r13*2+0x80]",
                vfmadd213ph(ymm19, ymm18, Operand(r12, r13, times_2, 128)));
  Label add_xmm, add_ymm, nadd_xmm, nadd_ymm;
  t.assm_.bind(&add_xmm);
  COMPARE_INSTR("vfmadd213ph xmm3,xmm2,[rip+0xfffffff6]",
                vfmadd213ph(xmm3, xmm2, Operand(&add_xmm)));
  t.assm_.bind(&add_ymm);
  COMPARE_INSTR("vfmadd213ph ymm3,ymm2,[rip+0xfffffff6]",
                vfmadd213ph(ymm3, ymm2, Operand(&add_ymm)));

  COMPARE_INSTR("vfnmadd213ph xmm3,xmm2,xmm1", vfnmadd213ph(xmm3, xmm2, xmm1));
  COMPARE_INSTR("vfnmadd213ph ymm3,ymm2,ymm1", vfnmadd213ph(ymm3, ymm2, ymm1));
  COMPARE_INSTR("vfnmadd213ph xmm19,xmm18,xmm17",
                vfnmadd213ph(xmm19, xmm18, xmm17));
  COMPARE_INSTR("vfnmadd213ph ymm31,ymm30,ymm29",
                vfnmadd213ph(ymm31, ymm30, ymm29));
  COMPARE_INSTR("vfnmadd213ph xmm3,xmm3,xmm1", vfnmadd213ph(xmm3, xmm3, xmm1));
  COMPARE_INSTR("vfnmadd213ph xmm3,xmm2,xmm3", vfnmadd213ph(xmm3, xmm2, xmm3));
  COMPARE_INSTR("vfnmadd213ph xmm3,xmm3,xmm3", vfnmadd213ph(xmm3, xmm3, xmm3));
  COMPARE_INSTR("vfnmadd213ph ymm3,ymm3,ymm1", vfnmadd213ph(ymm3, ymm3, ymm1));
  COMPARE_INSTR("vfnmadd213ph ymm3,ymm2,ymm3", vfnmadd213ph(ymm3, ymm2, ymm3));
  COMPARE_INSTR("vfnmadd213ph ymm3,ymm3,ymm3", vfnmadd213ph(ymm3, ymm3, ymm3));
  COMPARE_INSTR("vfnmadd213ph xmm3,xmm2,[rbx+0x7f0]",
                vfnmadd213ph(xmm3, xmm2, Operand(rbx, 2032)));
  COMPARE_INSTR("vfnmadd213ph ymm3,ymm2,[rbx+0xfe0]",
                vfnmadd213ph(ymm3, ymm2, Operand(rbx, 4064)));
  COMPARE_INSTR("vfnmadd213ph xmm3,xmm2,[rbx-0x800]",
                vfnmadd213ph(xmm3, xmm2, Operand(rbx, -2048)));
  COMPARE_INSTR("vfnmadd213ph ymm3,ymm2,[rbx-0x1000]",
                vfnmadd213ph(ymm3, ymm2, Operand(rbx, -4096)));
  COMPARE_INSTR("vfnmadd213ph xmm3,xmm2,[rbx+0x14]",
                vfnmadd213ph(xmm3, xmm2, Operand(rbx, 20)));
  COMPARE_INSTR("vfnmadd213ph ymm3,ymm2,[rbx+0x24]",
                vfnmadd213ph(ymm3, ymm2, Operand(rbx, 36)));
  COMPARE_INSTR("vfnmadd213ph xmm3,xmm2,[rbx+0x800]",
                vfnmadd213ph(xmm3, xmm2, Operand(rbx, 2048)));
  COMPARE_INSTR("vfnmadd213ph ymm3,ymm2,[rbx+0x1000]",
                vfnmadd213ph(ymm3, ymm2, Operand(rbx, 4096)));
  COMPARE_INSTR("vfnmadd213ph xmm19,xmm18,[r12+r13*2+0x40]",
                vfnmadd213ph(xmm19, xmm18, Operand(r12, r13, times_2, 64)));
  COMPARE_INSTR("vfnmadd213ph ymm19,ymm18,[r12+r13*2+0x80]",
                vfnmadd213ph(ymm19, ymm18, Operand(r12, r13, times_2, 128)));
  t.assm_.bind(&nadd_xmm);
  COMPARE_INSTR("vfnmadd213ph xmm3,xmm2,[rip+0xfffffff6]",
                vfnmadd213ph(xmm3, xmm2, Operand(&nadd_xmm)));
  t.assm_.bind(&nadd_ymm);
  COMPARE_INSTR("vfnmadd213ph ymm3,ymm2,[rip+0xfffffff6]",
                vfnmadd213ph(ymm3, ymm2, Operand(&nadd_ymm)));
}

TEST_F(DisasmX64Test, DisasmX64CheckOutputAVX10) {
  DisassemblerTester t;
  std::string actual;
  CpuFeatureScope fscope(&t.assm_, AVX10_1,
                         CpuFeatureScope::kDontCheckSupported);

  // vpmullq: reg-reg, high registers (R'/V'/B'), and reg-mem exercising the
  // compressed-displacement (disp8*N) paths.
  COMPARE_INSTR("vpmullq xmm3,xmm2,xmm1", vpmullq(xmm3, xmm2, xmm1));
  COMPARE_INSTR("vpmullq xmm19,xmm18,xmm17", vpmullq(xmm19, xmm18, xmm17));
  COMPARE_INSTR("vpmullq xmm3,xmm2,[rbx+0x40]",
                vpmullq(xmm3, xmm2, Operand(rbx, 64)));
  COMPARE_INSTR("vpmullq ymm3,ymm2,ymm1", vpmullq(ymm3, ymm2, ymm1));
  COMPARE_INSTR("vpmullq ymm3,ymm2,[rbx+0x80]",
                vpmullq(ymm3, ymm2, Operand(rbx, 128)));
  COMPARE_INSTR(
      "vpmullq xmm3,xmm2,[rbx+0x10]",  // divisible -> compressed disp8
      vpmullq(xmm3, xmm2, Operand(rbx, 16)));
  COMPARE_INSTR("vpmullq xmm3,xmm2,[rbx+0x14]",  // not divisible -> disp32
                vpmullq(xmm3, xmm2, Operand(rbx, 20)));
  COMPARE_INSTR("vpmullq xmm3,xmm2,[rbx+0xc80]",  // out of int8 -> disp32
                vpmullq(xmm3, xmm2, Operand(rbx, 3200)));
  COMPARE_INSTR("vpmullq xmm3,xmm2,[rbx+rcx*1+0x40]",  // SIB; CD8 64/16 = 4
                vpmullq(xmm3, xmm2, Operand(rbx, rcx, times_1, 64)));

  // vpsraq: variable count (xmm/m128) and imm8 (destination in EVEX.vvvv).
  COMPARE_INSTR("vpsraq xmm3,xmm2,xmm1", vpsraq(xmm3, xmm2, xmm1));
  COMPARE_INSTR("vpsraq xmm3,xmm2,[rbx+0x40]",
                vpsraq(xmm3, xmm2, Operand(rbx, 64)));
  COMPARE_INSTR("vpsraq xmm3,xmm2,5", vpsraq(xmm3, xmm2, uint8_t{5}));
  COMPARE_INSTR("vpsraq ymm3,ymm2,5", vpsraq(ymm3, ymm2, uint8_t{5}));
  COMPARE_INSTR("vpsraq xmm3,[rbx+0x40],5",
                vpsraq(xmm3, Operand(rbx, 64), uint8_t{5}));

  // vpabsq: unary.
  COMPARE_INSTR("vpabsq xmm2,xmm1", vpabsq(xmm2, xmm1));
  COMPARE_INSTR("vpabsq ymm2,ymm1", vpabsq(ymm2, ymm1));
  COMPARE_INSTR("vpabsq xmm2,[rbx+0x40]", vpabsq(xmm2, Operand(rbx, 64)));

  // vpminsq: binary.
  COMPARE_INSTR("vpminsq xmm3,xmm2,xmm1", vpminsq(xmm3, xmm2, xmm1));
  COMPARE_INSTR("vpminsq ymm3,ymm2,ymm1", vpminsq(ymm3, ymm2, ymm1));
  COMPARE_INSTR("vpminsq xmm3,xmm2,[rbx+0x40]",
                vpminsq(xmm3, xmm2, Operand(rbx, 64)));

  // vpopcntb: unary (W0), including a high-register and a reg-mem case.
  COMPARE_INSTR("vpopcntb xmm2,xmm1", vpopcntb(xmm2, xmm1));
  COMPARE_INSTR("vpopcntb ymm18,ymm17", vpopcntb(ymm18, ymm17));
  COMPARE_INSTR("vpopcntb xmm2,[rbx+0x20]", vpopcntb(xmm2, Operand(rbx, 32)));

  // vpternlogd/q: reg-reg, high registers, reg-mem, imm8, and masking suffix.
  COMPARE_INSTR("vpternlogd xmm3,xmm2,xmm1,0x33",
                vpternlogd(xmm3, xmm2, xmm1, 0x33));
  COMPARE_INSTR("vpternlogd xmm19,xmm18,xmm17,0x33",
                vpternlogd(xmm19, xmm18, xmm17, 0x33));
  COMPARE_INSTR("vpternlogd xmm3,xmm2,[rbx+0x40],0x33",
                vpternlogd(xmm3, xmm2, Operand(rbx, 64), 0x33));
  COMPARE_INSTR("vpternlogd ymm3,ymm2,ymm1,0x33",
                vpternlogd(ymm3, ymm2, ymm1, 0x33));
  COMPARE_INSTR("vpternlogq xmm3,xmm2,xmm1,0xca",
                vpternlogq(xmm3, xmm2, xmm1, 0xca));
  COMPARE_INSTR("vpternlogq ymm19,ymm18,ymm17,0xca",
                vpternlogq(ymm19, ymm18, ymm17, 0xca));
  COMPARE_INSTR("vpternlogd xmm3{k1},xmm2,xmm1,0x33",
                vpternlogd(xmm3, xmm2, xmm1, 0x33, KRegister::k1));
  COMPARE_INSTR(
      "vpternlogd xmm3{k1}{z},xmm2,xmm1,0x33",
      vpternlogd(xmm3, xmm2, xmm1, 0x33, KRegister::k1, Assembler::kZeroing));

  // vcmpph: opmask destination, high registers, reg-mem, and an imm8 >= 16
  // that has no pseudo-op name.
  COMPARE_INSTR("vcmpph k1,xmm2,xmm1,(eq)",
                vcmpph(KRegister::k1, xmm2, xmm1, 0x00));
  COMPARE_INSTR("vcmpph k7,ymm18,ymm17,(le)",
                vcmpph(KRegister::k7, ymm18, ymm17, 0x02));
  COMPARE_INSTR("vcmpph k1,xmm2,[rbx+0x40],(lt)",
                vcmpph(KRegister::k1, xmm2, Operand(rbx, 64), 0x01));
  COMPARE_INSTR("vcmpph k1,xmm2,xmm1,0x1d",
                vcmpph(KRegister::k1, xmm2, xmm1, 0x1d));

  // vpmovm2w: low and high destination registers.
  COMPARE_INSTR("vpmovm2w xmm2,k1", vpmovm2w(xmm2, KRegister::k1));
  COMPARE_INSTR("vpmovm2w ymm18,k7", vpmovm2w(ymm18, KRegister::k7));
}
#endif  // V8_ENABLE_AVX10_1

#undef __

}  // namespace internal
}  // namespace v8
