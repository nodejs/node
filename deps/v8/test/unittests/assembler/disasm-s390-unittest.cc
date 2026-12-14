// Copyright 2014 the V8 project authors. All rights reserved.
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
//

#include <stdlib.h>

#include <array>

#include "src/codegen/macro-assembler.h"
#include "src/debug/debug.h"
#include "src/diagnostics/disasm.h"
#include "src/diagnostics/disassembler.h"
#include "src/execution/frames-inl.h"
#include "src/init/v8.h"
#include "test/unittests/test-utils.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace v8 {
namespace internal {

using DisasmS390Test = TestWithIsolate;

bool DisassembleAndCompare(uint8_t* pc, const char* compare_string) {
  disasm::NameConverter converter;
  disasm::Disassembler disasm(converter);
  std::array<char, 128> disasm_buffer;

  disasm.InstructionDecode(disasm_buffer, pc);

  if (strcmp(compare_string, disasm_buffer.data()) != 0) {
    fprintf(stderr,
            "expected: \n"
            "%s\n"
            "disassembled: \n"
            "%s\n\n",
            compare_string, disasm_buffer.data());
    return false;
  }
  return true;
}

// Set up V8 to a state where we can at least run the assembler and
// disassembler. Declare the variables and allocate the data structures used
// in the rest of the macros.
#define SET_UP()                                                  \
  HandleScope scope(isolate());                                   \
  uint8_t* buffer = reinterpret_cast<uint8_t*>(malloc(4 * 1024)); \
  Assembler assm(AssemblerOptions{},                              \
                 ExternalAssemblerBuffer(buffer, 4 * 1024));      \
  bool failure = false;

// This macro assembles one instruction using the preallocated assembler and
// disassembles the generated instruction, comparing the output to the expected
// value. If the comparison fails an error message is printed, but the test
// continues to run until the end.
#define COMPARE(asm_, compare_string)                                        \
  {                                                                          \
    int pc_offset = assm.pc_offset();                                        \
    uint8_t* progcounter = &buffer[pc_offset];                               \
    assm.asm_;                                                               \
    if (!DisassembleAndCompare(progcounter, compare_string)) failure = true; \
  }

// Force emission of any pending literals into a pool.
#define EMIT_PENDING_LITERALS() assm.CheckConstPool(true, false)

// Verify that all invocations of the COMPARE macro passed successfully.
// Exit with a failure if at least one of the tests failed.
#define VERIFY_RUN()                            \
  if (failure) {                                \
    FATAL("S390 Disassembler tests failed.\n"); \
  }

TEST_F(DisasmS390Test, TwoBytes) {
  SET_UP();

  COMPARE(ar(r3, r10), "1a3a           ar\tr3,r10");
  COMPARE(sr(r8, ip), "1b8c           sr\tr8,ip");
  COMPARE(mr_z(r0, r6), "1c06           mr\tr0,r6");
  COMPARE(dr(r0, r5), "1d05           dr\tr0,r5");
  COMPARE(or_z(r4, r2), "1642           or\tr4,r2");
  COMPARE(nr(fp, r9), "14b9           nr\tfp,r9");
  COMPARE(xr(r10, ip), "17ac           xr\tr10,ip");
  COMPARE(lr(r2, r13), "182d           lr\tr2,r13");
  COMPARE(cr_z(r9, r3), "1993           cr\tr9,r3");
  COMPARE(clr(sp, r4), "15f4           clr\tsp,r4");
  COMPARE(bcr(eq, r8), "0788           bcr\t0x8,r8");
  COMPARE(ltr(r10, r1), "12a1           ltr\tr10,r1");
  COMPARE(alr(r6, r8), "1e68           alr\tr6,r8");
  COMPARE(slr(r3, ip), "1f3c           slr\tr3,ip");
  COMPARE(lnr(r4, r1), "1141           lnr\tr4,r1");
  COMPARE(lcr(r0, r3), "1303           lcr\tr0,r3");
  COMPARE(basr(r14, r7), "0de7           basr\tr14,r7");
  COMPARE(ldr(d4, d6), "2846           ldr\td4,d6");

  VERIFY_RUN();
}

TEST_F(DisasmS390Test, FourBytes) {
  SET_UP();

  COMPARE(aghi(r5, Operand(1)), "a75b0001       aghi\tr5,1");
  COMPARE(lghi(r6, Operand(8)), "a7690008       lghi\tr6,8");
  COMPARE(mghi(r1, Operand(2)), "a71d0002       mghi\tr1,2");
  COMPARE(cghi(r3, Operand(7)), "a73f0007       cghi\tr3,7");
  COMPARE(iihh(r10, Operand(8)), "a5a00008       iihh\tr10,8");
  COMPARE(iihl(r9, Operand(10)), "a591000a       iihl\tr9,10");
  COMPARE(iilh(r0, Operand(40)), "a5020028       iilh\tr0,40");
  COMPARE(iill(r6, Operand(19)), "a5630013       iill\tr6,19");
  COMPARE(oill(r9, Operand(9)), "a59b0009       oill\tr9,9");
  COMPARE(tmll(r4, Operand(7)), "a7410007       tmll\tr4,7");
  COMPARE(stm(r2, r5, MemOperand(r9, 44)), "9025902c       stm\tr2,r5,44(r9)");
  COMPARE(lm(r8, r0, MemOperand(sp, 88)), "9880f058       lm\tr8,r0,88(sp)");
  COMPARE(nill(r7, Operand(30)), "a577001e       nill\tr7,30");
  COMPARE(nilh(r8, Operand(4)), "a5860004       nilh\tr8,4");
  COMPARE(ah(r9, MemOperand(r5, r4, 4)), "4a954004       ah\tr9,4(r5,r4)");
  COMPARE(sh(r8, MemOperand(r1, r2, 6)), "4b812006       sh\tr8,6(r1,r2)");
  COMPARE(mh(r5, MemOperand(r9, r8, 7)), "4c598007       mh\tr5,7(r9,r8)");

  VERIFY_RUN();
}

TEST_F(DisasmS390Test, SixBytes) {
  SET_UP();

  COMPARE(llihf(ip, Operand(90000)), "c0ce00015f90   llihf\tip,90000");
  COMPARE(agsi(MemOperand(r9, 1000), Operand(70)),
          "eb4693e8007a   agsi\t1000(r9),70");
  COMPARE(clgfi(r7, Operand(80)), "c27e00000050   clgfi\tr7,80");
  COMPARE(cgfi(r8, Operand(10)), "c28c0000000a   cgfi\tr8,10");
  COMPARE(xihf(fp, Operand(8)), "c0b600000008   xihf\tfp,8");
  COMPARE(sllg(r0, r1, r2), "eb012000000d   sllg\tr0,r1,0(r2)");
  COMPARE(sllg(r0, r1, Operand(10)), "eb01000a000d   sllg\tr0,r1,10(r0)");
  COMPARE(srlg(r1, r3, Operand(10)), "eb13000a000c   srlg\tr1,r3,10(r0)");
  COMPARE(srlg(r1, r3, r10), "eb13a000000c   srlg\tr1,r3,0(r10)");
  COMPARE(slag(r1, r3, Operand(2)), "eb130002000b   slag\tr1,r3,2(r0)");
  COMPARE(slag(r1, r3, r2), "eb132000000b   slag\tr1,r3,0(r2)");
  COMPARE(srag(r1, r3, r2), "eb132000000a   srag\tr1,r3,0(r2)");
  COMPARE(srag(r1, r3, Operand(2)), "eb130002000a   srag\tr1,r3,2(r0)");
  COMPARE(risbg(r1, r2, Operand(3), Operand(5), Operand(2)),
          "ec1203050255   risbg\tr1,r2,3,5,2");
  COMPARE(risbgn(r1, r2, Operand(3), Operand(5), Operand(2)),
          "ec1203050259   risbgn\tr1,r2,3,5,2");
  COMPARE(stmg(r3, r4, MemOperand(sp, 10)),
          "eb34f00a0024   stmg\tr3,r4,10(sp)");
  COMPARE(ltg(r1, MemOperand(r4, sp, 10)), "e314f00a0002   ltg\tr1,10(r4,sp)");
  COMPARE(lgh(r8, MemOperand(r1, 8888)), "e38012b80215   lgh\tr8,8888(r1)");
  COMPARE(ag(r4, MemOperand(r9, r4, 2046)),
          "e34947fe0008   ag\tr4,2046(r9,r4)");
  COMPARE(agf(r1, MemOperand(r3, sp, 9)), "e313f0090018   agf\tr1,9(r3,sp)");
  COMPARE(sg(r9, MemOperand(r5, 15)), "e390500f0009   sg\tr9,15(r5)");
  COMPARE(ng(r7, MemOperand(r5, r6, 1000)),
          "e37563e80080   ng\tr7,1000(r5,r6)");
  COMPARE(og(r2, MemOperand(r8, r0, 1000)),
          "e32803e80081   og\tr2,1000(r8,r0)");
  COMPARE(xg(r9, MemOperand(r3, 8888)), "e39032b80282   xg\tr9,8888(r3)");
  COMPARE(ng(r0, MemOperand(r9, r3, 900)), "e30933840080   ng\tr0,900(r9,r3)");
  COMPARE(og(r3, MemOperand(r8, r2, 8888)),
          "e33822b80281   og\tr3,8888(r8,r2)");
  COMPARE(xg(r9, MemOperand(r3, 15)), "e390300f0082   xg\tr9,15(r3)");
  COMPARE(cg(r0, MemOperand(r5, r4, 4)), "e30540040020   cg\tr0,4(r5,r4)");
  COMPARE(lg(r1, MemOperand(r7, r8, 90)), "e317805a0004   lg\tr1,90(r7,r8)");
  COMPARE(lgf(r1, MemOperand(sp, 15)), "e310f00f0014   lgf\tr1,15(sp)");
  COMPARE(llgf(r0, MemOperand(r3, r4, 8)), "e30340080016   llgf\tr0,8(r3,r4)");
  COMPARE(alg(r8, MemOperand(r4, 11)), "e380400b000a   alg\tr8,11(r4)");
  COMPARE(slg(r1, MemOperand(r5, r6, 11)), "e315600b000b   slg\tr1,11(r5,r6)");
  COMPARE(sgf(r0, MemOperand(r4, r5, 8888)),
          "e30452b80219   sgf\tr0,8888(r4,r5)");
  COMPARE(llgh(r4, MemOperand(r1, 8000)), "e3401f400191   llgh\tr4,8000(r1)");
  COMPARE(llgc(r0, MemOperand(r4, r5, 30)),
          "e304501e0090   llgc\tr0,30(r4,r5)");
  COMPARE(lgb(r9, MemOperand(r8, r7, 10)), "e398700a0077   lgb\tr9,10(r8,r7)");
  COMPARE(stg(r0, MemOperand(r9, 10)), "e300900a0024   stg\tr0,10(r9)");
  COMPARE(mvghi(MemOperand(r7, 25), Operand(100)),
          "e54870190064   mvghi\t25(r7),100");
  COMPARE(algfi(r1, Operand(34250)), "c21a000085ca   algfi\tr1,34250");
  COMPARE(slgfi(r1, Operand(87654321)), "c21405397fb1   slgfi\tr1,87654321");
  COMPARE(nihf(r2, Operand(8888)), "c02a000022b8   nihf\tr2,8888");
  COMPARE(oihf(r6, Operand(9000)), "c06c00002328   oihf\tr6,9000");
  COMPARE(msgfi(r6, Operand(90000)), "c26000015f90   msgfi\tr6,90000");
  COMPARE(iihf(r6, Operand(9)), "c06800000009   iihf\tr6,9");
  COMPARE(srlk(r1, r3, r2), "eb13200000de   srlk\tr1,r3,0(r2)");
  COMPARE(srlk(r1, r3, Operand(2)), "eb13000200de   srlk\tr1,r3,2(r0)");
  COMPARE(lmy(r9, r10, MemOperand(r8, 100)),
          "eb9a80640098   lmy\tr9,r10,100(r8)");
  COMPARE(lmg(r7, r8, MemOperand(r9, 100)),
          "eb7890640004   lmg\tr7,r8,100(r9)");
  COMPARE(lay(fp, MemOperand(sp, 8000)), "e3b0ff400171   lay\tfp,8000(sp)");
  COMPARE(cliy(MemOperand(sp, 80), Operand(80)),
          "eb50f0500055   cliy\t80(sp),80");
  COMPARE(tmy(MemOperand(r0, 20), Operand(10)),
          "eb0a00140051   tmy\t20(r0),10");
  COMPARE(clg(r9, MemOperand(r6, r7, 19)), "e39670130021   clg\tr9,19(r6,r7)");
  COMPARE(bctg(r8, MemOperand(sp, 10)), "e380f00a0046   bctg\tr8,10(sp)");
  COMPARE(icy(r2, MemOperand(r3, 2)), "e32030020073   icy\tr2,2(r3)");
  COMPARE(mvc(MemOperand(r9, 9), MemOperand(r3, 15), Operand(10)),
          "d20a9009300f   mvc\t9(10,r9),15(r3)");
  COMPARE(nilf(r0, Operand(8000)), "c00b00001f40   nilf\tr0,8000");
  COMPARE(oilf(r9, Operand(1000)), "c09d000003e8   oilf\tr9,1000");

  VERIFY_RUN();
}

TEST_F(DisasmS390Test, AddRegister) {
  SET_UP();

  // RR format.
  COMPARE(ar(r1, r2), "1a12           ar\tr1,r2");
  COMPARE(ar(fp, ip), "1abc           ar\tfp,ip");
  COMPARE(ar(sp, r0), "1af0           ar\tsp,r0");
  COMPARE(alr(r2, r3), "1e23           alr\tr2,r3");
  COMPARE(alr(r13, r14), "1ede           alr\tr13,r14");
  // RRE format.
  COMPARE(agr(r1, r2), "b9080012       agr\tr1,r2");
  COMPARE(agr(sp, r0), "b90800f0       agr\tsp,r0");
  COMPARE(agfr(r5, r6), "b9180056       agfr\tr5,r6");
  COMPARE(algr(r7, r8), "b90a0078       algr\tr7,r8");
  COMPARE(algfr(r9, r10), "b91a009a       algfr\tr9,r10");
  COMPARE(alcr(r1, r2), "b9980012       alcr\tr1,r2");
  COMPARE(alcgr(r3, r4), "b9880034       alcgr\tr3,r4");
  // RRF-a format.
  COMPARE(ark(r1, r2, r3), "b9f83012       ark\tr1,r2,r3");
  COMPARE(ark(sp, fp, ip), "b9f8c0fb       ark\tsp,fp,ip");
  COMPARE(agrk(r7, r8, r9), "b9e89078       agrk\tr7,r8,r9");
  COMPARE(alrk(r10, r9, r8), "b9fa80a9       alrk\tr10,r9,r8");
  COMPARE(algrk(r1, r2, r3), "b9ea3012       algrk\tr1,r2,r3");

  VERIFY_RUN();
}

TEST_F(DisasmS390Test, SubRegister) {
  SET_UP();

  // RR format.
  COMPARE(sr(r1, r2), "1b12           sr\tr1,r2");
  COMPARE(sr(fp, ip), "1bbc           sr\tfp,ip");
  COMPARE(sr(sp, r0), "1bf0           sr\tsp,r0");
  COMPARE(slr(r2, r3), "1f23           slr\tr2,r3");
  COMPARE(slr(r13, r14), "1fde           slr\tr13,r14");
  // RRE format.
  COMPARE(sgr(r1, r2), "b9090012       sgr\tr1,r2");
  COMPARE(sgr(sp, r0), "b90900f0       sgr\tsp,r0");
  COMPARE(sgfr(r5, r6), "b9190056       sgfr\tr5,r6");
  COMPARE(slgr(r7, r8), "b90b0078       slgr\tr7,r8");
  COMPARE(slgfr(r9, r10), "b91b009a       slgfr\tr9,r10");
  COMPARE(slbr(r1, r2), "b9990012       slbr\tr1,r2");
  COMPARE(slbgr(r3, r4), "b9890034       slbgr\tr3,r4");
  // RRF-a format.
  COMPARE(srk(r1, r2, r3), "b9f93012       srk\tr1,r2,r3");
  COMPARE(srk(sp, fp, ip), "b9f9c0fb       srk\tsp,fp,ip");
  COMPARE(sgrk(r7, r8, r9), "b9e99078       sgrk\tr7,r8,r9");
  COMPARE(slrk(r10, r9, r8), "b9fb80a9       slrk\tr10,r9,r8");
  COMPARE(slgrk(r1, r2, r3), "b9eb3012       slgrk\tr1,r2,r3");

  VERIFY_RUN();
}

TEST_F(DisasmS390Test, AddImmediate) {
  SET_UP();

  // RI-a format.
  COMPARE(ahi(r1, Operand(10)), "a71a000a       ahi\tr1,10");
  COMPARE(ahi(r2, Operand(-1)), "a72affff       ahi\tr2,-1");
  COMPARE(aghi(r3, Operand(-8)), "a73bfff8       aghi\tr3,-8");
  // RIL-a format.
  COMPARE(afi(r4, Operand(100000)), "c249000186a0   afi\tr4,100000");
  COMPARE(afi(r5, Operand(-100000)), "c259fffe7960   afi\tr5,-100000");
  COMPARE(agfi(r6, Operand(70000)), "c26800011170   agfi\tr6,70000");
  COMPARE(agfi(r7, Operand(-70000)), "c278fffeee90   agfi\tr7,-70000");
  // RIL-a format (logical immediate, printed unsigned).
  COMPARE(alfi(r1, Operand(100000)), "c21b000186a0   alfi\tr1,100000");
  COMPARE(algfi(r2, Operand(70000)), "c22a00011170   algfi\tr2,70000");
  // RIE-d format.
  COMPARE(ahik(r1, r2, Operand(5)), "ec12000500d8   ahik\tr1,r2,5");
  COMPARE(aghik(r3, r4, Operand(-2)), "ec34fffe00d9   aghik\tr3,r4,-2");
  COMPARE(alhsik(r1, r2, Operand(5)), "ec12000500da   alhsik\tr1,r2,5");
  COMPARE(alhsik(r5, r6, Operand(-3)), "ec56fffd00da   alhsik\tr5,r6,-3");
  COMPARE(alghsik(r3, r4, Operand(7)), "ec34000700db   alghsik\tr3,r4,7");
  COMPARE(alghsik(r7, r8, Operand(-2)), "ec78fffe00db   alghsik\tr7,r8,-2");
  // SIY format (memory-immediate, logical).
  COMPARE(alsi(MemOperand(r9, 16), Operand(5)),
          "eb059010006e   alsi\t16(r9),5");
  COMPARE(algsi(MemOperand(r1, -8), Operand(5)),
          "eb051ff8ff7e   algsi\t-8(r1),5");
  COMPARE(alsi(MemOperand(r1, 8), Operand(-3)),
          "ebfd1008006e   alsi\t8(r1),-3");
  COMPARE(algsi(MemOperand(r2, 8), Operand(-3)),
          "ebfd2008007e   algsi\t8(r2),-3");

  VERIFY_RUN();
}

TEST_F(DisasmS390Test, AddMemory) {
  SET_UP();

  // RX-a format.
  COMPARE(a(r1, MemOperand(r2, 100)), "5a102064       a\tr1,100(r2)");
  COMPARE(a(r3, MemOperand(r4, r5, 4095)), "5a345fff       a\tr3,4095(r4,r5)");
  COMPARE(ah(r1, MemOperand(r2, 6)), "4a102006       ah\tr1,6(r2)");
  COMPARE(ah(r2, MemOperand(r3, r4, 100)), "4a234064       ah\tr2,100(r3,r4)");
  COMPARE(al_z(r1, MemOperand(r2, 100)), "5e102064       al\tr1,100(r2)");
  COMPARE(al_z(r3, MemOperand(r4, r5, 4095)),
          "5e345fff       al\tr3,4095(r4,r5)");
  // RXY-a format.
  COMPARE(ay(r1, MemOperand(r2, 4096)), "e3102000015a   ay\tr1,4096(r2)");
  COMPARE(ay(r4, MemOperand(r5, -8)), "e3405ff8ff5a   ay\tr4,-8(r5)");
  COMPARE(ag(r1, MemOperand(r2, 8)), "e31020080008   ag\tr1,8(r2)");
  COMPARE(agf(r5, MemOperand(r6, 16)), "e35060100018   agf\tr5,16(r6)");
  COMPARE(ahy(r3, MemOperand(r4, -2)), "e3304ffeff7a   ahy\tr3,-2(r4)");
  COMPARE(ag(r2, MemOperand(r3, r4, -16)),
          "e3234ff0ff08   ag\tr2,-16(r3,r4)");
  COMPARE(alg(r1, MemOperand(r2, 8)), "e3102008000a   alg\tr1,8(r2)");
  COMPARE(alg(r3, MemOperand(r4, r5, -8)),
          "e3345ff8ff0a   alg\tr3,-8(r4,r5)");
  COMPARE(algf(r5, MemOperand(r6, r7, 16)),
          "e3567010001a   algf\tr5,16(r6,r7)");
  COMPARE(aly(r3, MemOperand(r4, -2)), "e3304ffeff5e   aly\tr3,-2(r4)");
  // SIY format (memory-immediate).
  COMPARE(asi(MemOperand(r9, 16), Operand(5)), "eb059010006a   asi\t16(r9),5");
  COMPARE(agsi(MemOperand(r1, -8), Operand(-1)),
          "ebff1ff8ff7a   agsi\t-8(r1),-1");

  VERIFY_RUN();
}

TEST_F(DisasmS390Test, SubImmediateMemory) {
  SET_UP();

  // RIL-a format (logical immediate).
  COMPARE(slfi(r1, Operand(1000)), "c215000003e8   slfi\tr1,1000");
  COMPARE(slgfi(r2, Operand(70000)), "c22400011170   slgfi\tr2,70000");
  // RX-a format.
  COMPARE(s(r1, MemOperand(r2, 100)), "5b102064       s\tr1,100(r2)");
  COMPARE(s(r3, MemOperand(r4, r5, 4095)), "5b345fff       s\tr3,4095(r4,r5)");
  COMPARE(sh(r1, MemOperand(r2, 6)), "4b102006       sh\tr1,6(r2)");
  COMPARE(sh(r2, MemOperand(r3, r4, 100)), "4b234064       sh\tr2,100(r3,r4)");
  COMPARE(sl(r1, MemOperand(r2, 100)), "5f102064       sl\tr1,100(r2)");
  COMPARE(sl(r3, MemOperand(r4, r5, 4095)),
          "5f345fff       sl\tr3,4095(r4,r5)");
  // RXY-a format.
  COMPARE(sy(r3, MemOperand(r4, 4096)), "e3304000015b   sy\tr3,4096(r4)");
  COMPARE(sy(r3, MemOperand(r4, r5, -8)), "e3345ff8ff5b   sy\tr3,-8(r4,r5)");
  COMPARE(sg(r5, MemOperand(r6, r7, 24)), "e35670180009   sg\tr5,24(r6,r7)");
  COMPARE(sg(r1, MemOperand(r2, -8)), "e3102ff8ff09   sg\tr1,-8(r2)");
  COMPARE(sgf(r8, MemOperand(r9, -16)), "e3809ff0ff19   sgf\tr8,-16(r9)");
  COMPARE(slg(r2, MemOperand(r3, -16)), "e3203ff0ff0b   slg\tr2,-16(r3)");
  COMPARE(slgf(r4, MemOperand(r5, r6, 24)),
          "e3456018001b   slgf\tr4,24(r5,r6)");
  COMPARE(sly(r7, MemOperand(r8, -8)), "e3708ff8ff5f   sly\tr7,-8(r8)");
  COMPARE(shy(r3, MemOperand(r4, -2)), "e3304ffeff7b   shy\tr3,-2(r4)");

  VERIFY_RUN();
}

TEST_F(DisasmS390Test, MulRegisterImmediate) {
  SET_UP();

  // RR format.
  COMPARE(mr_z(r1, r2), "1c12           mr\tr1,r2");
  COMPARE(mr_z(fp, ip), "1cbc           mr\tfp,ip");
  COMPARE(mr_z(sp, r0), "1cf0           mr\tsp,r0");
  // RRE format.
  COMPARE(msr(r1, r2), "b2520012       msr\tr1,r2");
  COMPARE(msgr(r1, r2), "b90c0012       msgr\tr1,r2");
  COMPARE(msgr(sp, r0), "b90c00f0       msgr\tsp,r0");
  COMPARE(msgfr(r5, r6), "b91c0056       msgfr\tr5,r6");
  COMPARE(mlr(r7, r8), "b9960078       mlr\tr7,r8");
  COMPARE(mlgr(r9, r10), "b986009a       mlgr\tr9,r10");
  // RRF-a format.
  COMPARE(mgrk(r1, r2, r3), "b9ec3012       mgrk\tr1,r2,r3");
  COMPARE(mgrk(sp, fp, ip), "b9ecc0fb       mgrk\tsp,fp,ip");
  COMPARE(msrkc(r7, r8, r9), "b9fd9078       msrkc\tr7,r8,r9");
  COMPARE(msgrkc(r10, r9, r8), "b9ed80a9       msgrkc\tr10,r9,r8");
  // RI-a format.
  COMPARE(mhi(r1, Operand(10)), "a71c000a       mhi\tr1,10");
  COMPARE(mhi(r2, Operand(-1)), "a72cffff       mhi\tr2,-1");
  COMPARE(mghi(r3, Operand(-8)), "a73dfff8       mghi\tr3,-8");
  COMPARE(mghi(r4, Operand(123)), "a74d007b       mghi\tr4,123");
  // int16 limits.
  COMPARE(mhi(r3, Operand(32767)), "a73c7fff       mhi\tr3,32767");
  COMPARE(mhi(r4, Operand(-32768)), "a74c8000       mhi\tr4,-32768");
  COMPARE(mghi(r5, Operand(32767)), "a75d7fff       mghi\tr5,32767");
  COMPARE(mghi(r6, Operand(-32768)), "a76d8000       mghi\tr6,-32768");
  // RIL-a format.
  COMPARE(msfi(r4, Operand(100000)), "c241000186a0   msfi\tr4,100000");
  COMPARE(msfi(r5, Operand(-100000)), "c251fffe7960   msfi\tr5,-100000");
  COMPARE(msgfi(r6, Operand(70000)), "c26000011170   msgfi\tr6,70000");
  COMPARE(msgfi(r7, Operand(-70000)), "c270fffeee90   msgfi\tr7,-70000");
  // int32 limits.
  COMPARE(msfi(r1, Operand(kMaxInt)), "c2117fffffff   msfi\tr1,2147483647");
  COMPARE(msfi(r2, Operand(kMinInt)), "c22180000000   msfi\tr2,-2147483648");
  COMPARE(msgfi(r1, Operand(kMaxInt)), "c2107fffffff   msgfi\tr1,2147483647");
  COMPARE(msgfi(r2, Operand(kMinInt)), "c22080000000   msgfi\tr2,-2147483648");

  VERIFY_RUN();
}

TEST_F(DisasmS390Test, MulMemory) {
  SET_UP();

  // RX-a format.
  COMPARE(ms(r1, MemOperand(r2, 100)), "71102064       ms\tr1,100(r2)");
  COMPARE(ms(r3, MemOperand(r4, r5, 4095)),
          "71345fff       ms\tr3,4095(r4,r5)");
  COMPARE(mh(r1, MemOperand(r2, 6)), "4c102006       mh\tr1,6(r2)");
  COMPARE(mh(r2, MemOperand(r3, r4, 100)), "4c234064       mh\tr2,100(r3,r4)");
  COMPARE(m(r1, MemOperand(r2, 100)), "5c102064       m\tr1,100(r2)");
  COMPARE(m(r3, MemOperand(r4, r5, 4095)), "5c345fff       m\tr3,4095(r4,r5)");
  // RXY-a format.
  COMPARE(msy(r1, MemOperand(r2, 4096)), "e31020000151   msy\tr1,4096(r2)");
  COMPARE(msy(r4, MemOperand(r5, -8)), "e3405ff8ff51   msy\tr4,-8(r5)");
  COMPARE(msg(r1, MemOperand(r2, 8)), "e3102008000c   msg\tr1,8(r2)");
  COMPARE(msg(r2, MemOperand(r3, r4, -16)),
          "e3234ff0ff0c   msg\tr2,-16(r3,r4)");
  COMPARE(msgf(r5, MemOperand(r6, 16)), "e3506010001c   msgf\tr5,16(r6)");
  COMPARE(msgf(r5, MemOperand(r6, r7, -8)),
          "e3567ff8ff1c   msgf\tr5,-8(r6,r7)");
  COMPARE(mhy(r3, MemOperand(r4, -2)), "e3304ffeff7c   mhy\tr3,-2(r4)");
  COMPARE(mhy(r1, MemOperand(r2, r3, 4096)),
          "e3123000017c   mhy\tr1,4096(r2,r3)");
  COMPARE(ml(r1, MemOperand(r2, 8)), "e31020080096   ml\tr1,8(r2)");
  COMPARE(ml(r3, MemOperand(r4, r5, -8)), "e3345ff8ff96   ml\tr3,-8(r4,r5)");
  COMPARE(mlg(r1, MemOperand(r2, 8)), "e31020080086   mlg\tr1,8(r2)");
  COMPARE(mlg(r3, MemOperand(r4, r5, -16)),
          "e3345ff0ff86   mlg\tr3,-16(r4,r5)");
  COMPARE(mg(r5, MemOperand(r6, 24)), "e35060180084   mg\tr5,24(r6)");
  COMPARE(mg(r7, MemOperand(r8, r9, -8)), "e3789ff8ff84   mg\tr7,-8(r8,r9)");
  COMPARE(mfy(r8, MemOperand(r9, -16)), "e3809ff0ff5c   mfy\tr8,-16(r9)");
  COMPARE(mfy(r1, MemOperand(r2, r3, 16)), "e3123010005c   mfy\tr1,16(r2,r3)");
  COMPARE(msc(r1, MemOperand(r3, 16)), "e31030100053   msc\tr1,16(r3)");
  COMPARE(msc(r4, MemOperand(r6, -8)), "e3406ff8ff53   msc\tr4,-8(r6)");
  COMPARE(msgc(r1, MemOperand(r3, -16)), "e3103ff0ff83   msgc\tr1,-16(r3)");
  COMPARE(msgc(r7, MemOperand(r9, 24)), "e37090180083   msgc\tr7,24(r9)");
  // 20-bit displacement limits.
  COMPARE(msy(r1, MemOperand(r2, 524287)), "e3102fff7f51   msy\tr1,524287(r2)");
  COMPARE(msy(r3, MemOperand(r4, -524288)),
          "e33040008051   msy\tr3,-524288(r4)");
  COMPARE(msg(r1, MemOperand(r2, 524287)), "e3102fff7f0c   msg\tr1,524287(r2)");
  COMPARE(msg(r3, MemOperand(r4, -524288)),
          "e3304000800c   msg\tr3,-524288(r4)");

  VERIFY_RUN();
}

TEST_F(DisasmS390Test, DivideRegister) {
  SET_UP();

  // RR format.
  COMPARE(dr(r1, r2), "1d12           dr\tr1,r2");
  COMPARE(dr(fp, ip), "1dbc           dr\tfp,ip");
  COMPARE(dr(sp, r0), "1df0           dr\tsp,r0");
  // RRE format.
  COMPARE(dsgr(r1, r2), "b90d0012       dsgr\tr1,r2");
  COMPARE(dsgr(sp, r0), "b90d00f0       dsgr\tsp,r0");
  COMPARE(dsgfr(r5, r6), "b91d0056       dsgfr\tr5,r6");
  COMPARE(dlr(r7, r8), "b9970078       dlr\tr7,r8");
  COMPARE(dlgr(r9, r10), "b987009a       dlgr\tr9,r10");

  VERIFY_RUN();
}

TEST_F(DisasmS390Test, DivideMemory) {
  SET_UP();

  // RX-a format.
  COMPARE(d(r1, MemOperand(r2, 100)), "5d102064       d\tr1,100(r2)");
  COMPARE(d(r3, MemOperand(r4, r5, 4095)), "5d345fff       d\tr3,4095(r4,r5)");
  // RXY-a format.
  COMPARE(dsg(r1, MemOperand(r2, 8)), "e3102008000d   dsg\tr1,8(r2)");
  COMPARE(dsg(r2, MemOperand(r3, r4, -16)),
          "e3234ff0ff0d   dsg\tr2,-16(r3,r4)");
  COMPARE(dsg(r4, MemOperand(r5, 4096)), "e3405000010d   dsg\tr4,4096(r5)");
  COMPARE(dsgf(r5, MemOperand(r6, 16)), "e3506010001d   dsgf\tr5,16(r6)");
  COMPARE(dsgf(r8, MemOperand(r9, r10, -24)),
          "e389afe8ff1d   dsgf\tr8,-24(r9,r10)");
  COMPARE(dl(r1, MemOperand(r2, 100)), "e31020640097   dl\tr1,100(r2)");
  COMPARE(dl(r3, MemOperand(r4, r5, -8)), "e3345ff8ff97   dl\tr3,-8(r4,r5)");
  COMPARE(dlg(r1, MemOperand(r2, 8)), "e31020080087   dlg\tr1,8(r2)");
  COMPARE(dlg(r3, MemOperand(r4, r5, -16)),
          "e3345ff0ff87   dlg\tr3,-16(r4,r5)");
  // 20-bit displacement limits.
  COMPARE(dsg(r1, MemOperand(r2, 524287)), "e3102fff7f0d   dsg\tr1,524287(r2)");
  COMPARE(dsg(r3, MemOperand(r4, -524288)),
          "e3304000800d   dsg\tr3,-524288(r4)");
  COMPARE(dlg(r1, MemOperand(r2, 524287)), "e3102fff7f87   dlg\tr1,524287(r2)");
  COMPARE(dlg(r3, MemOperand(r4, -524288)),
          "e33040008087   dlg\tr3,-524288(r4)");

  VERIFY_RUN();
}

#undef SET_UP
#undef COMPARE
#undef EMIT_PENDING_LITERALS
#undef VERIFY_RUN

}  // namespace internal
}  // namespace v8
