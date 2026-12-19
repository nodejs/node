// Copyright 2012 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_CODEGEN_X64_ASSEMBLER_X64_INL_H_
#define V8_CODEGEN_X64_ASSEMBLER_X64_INL_H_

#include "src/codegen/x64/assembler-x64.h"
// Include the non-inl header before the rest of the headers.

#include "src/base/cpu/cpu.h"
#include "src/base/memory.h"
#include "src/codegen/flush-instruction-cache.h"
#include "src/debug/debug.h"
#include "src/heap/heap-layout-inl.h"
#include "src/objects/objects-inl.h"

namespace v8 {
namespace internal {

bool CpuFeatures::SupportsOptimizer() { return true; }

// -----------------------------------------------------------------------------
// Implementation of Assembler

// The legacy REX helpers below cannot encode r16-r31. Instructions that may
// see an extended GPR must go through emit_rex2_or_rex*() instead.
void Assembler::emit_rex_64(Register reg, Register rm_reg) {
  DCheckNotExtendedGpr(reg);
  DCheckNotExtendedGpr(rm_reg);
  emit(0x48 | reg.high_bit() << 2 | rm_reg.high_bit());
}

void Assembler::emit_rex_64(XMMRegister reg, Register rm_reg) {
  // Legacy REX cannot encode xmm16-31.
  DCHECK(!reg.bit4());
  DCheckNotExtendedGpr(rm_reg);
  emit(0x48 | (reg.code() & 0x8) >> 1 | rm_reg.code() >> 3);
}

void Assembler::emit_rex_64(Register reg, XMMRegister rm_reg) {
  DCheckNotExtendedGpr(reg);
  // Legacy REX cannot encode xmm16-31.
  DCHECK(!rm_reg.bit4());
  emit(0x48 | (reg.code() & 0x8) >> 1 | rm_reg.code() >> 3);
}

void Assembler::emit_rex_64(XMMRegister reg, XMMRegister rm_reg) {
  // Legacy REX cannot encode xmm16-31.
  DCHECK(!reg.bit4());
  DCHECK(!rm_reg.bit4());
  emit(0x48 | (reg.code() & 0x8) >> 1 | rm_reg.code() >> 3);
}

void Assembler::emit_rex_64(Register reg, Operand op) {
  DCheckNotExtendedGpr(reg);
  DCheckNotExtendedGpr(op);
  emit(0x48 | reg.high_bit() << 2 | op.rex());
}

void Assembler::emit_rex_64(XMMRegister reg, Operand op) {
  // Legacy REX cannot encode xmm16-31.
  DCHECK(!reg.bit4());
  DCheckNotExtendedGpr(op);
  emit(0x48 | (reg.code() & 0x8) >> 1 | op.rex());
}

void Assembler::emit_rex_64(Register rm_reg) {
  DCheckNotExtendedGpr(rm_reg);
  emit(0x48 | rm_reg.high_bit());
}

void Assembler::emit_rex_64(Operand op) {
  DCheckNotExtendedGpr(op);
  emit(0x48 | op.rex());
}

void Assembler::emit_rex_32(Register reg, Register rm_reg) {
  DCheckNotExtendedGpr(reg);
  DCheckNotExtendedGpr(rm_reg);
  emit(0x40 | reg.high_bit() << 2 | rm_reg.high_bit());
}

void Assembler::emit_rex_32(Register reg, Operand op) {
  DCheckNotExtendedGpr(reg);
  DCheckNotExtendedGpr(op);
  emit(0x40 | reg.high_bit() << 2 | op.rex());
}

void Assembler::emit_rex_32(Register rm_reg) {
  DCheckNotExtendedGpr(rm_reg);
  emit(0x40 | rm_reg.high_bit());
}

void Assembler::emit_rex_32(Operand op) {
  DCheckNotExtendedGpr(op);
  emit(0x40 | op.rex());
}

void Assembler::emit_optional_rex_32(Register reg, Register rm_reg) {
  DCheckNotExtendedGpr(reg);
  DCheckNotExtendedGpr(rm_reg);
  uint8_t rex_bits = reg.high_bit() << 2 | rm_reg.high_bit();
  if (rex_bits != 0) emit(0x40 | rex_bits);
}

void Assembler::emit_optional_rex_32(Register reg, Operand op) {
  DCheckNotExtendedGpr(reg);
  DCheckNotExtendedGpr(op);
  uint8_t rex_bits = reg.high_bit() << 2 | op.rex();
  if (rex_bits != 0) emit(0x40 | rex_bits);
}

void Assembler::emit_optional_rex_32(XMMRegister reg, Operand op) {
  // Legacy REX cannot encode xmm16-31.
  DCHECK(!reg.bit4());
  DCheckNotExtendedGpr(op);
  uint8_t rex_bits = (reg.code() & 0x8) >> 1 | op.rex();
  if (rex_bits != 0) emit(0x40 | rex_bits);
}

void Assembler::emit_optional_rex_32(XMMRegister reg, XMMRegister base) {
  // Legacy REX cannot encode xmm16-31.
  DCHECK(!reg.bit4());
  DCHECK(!base.bit4());
  uint8_t rex_bits = (reg.code() & 0x8) >> 1 | (base.code() & 0x8) >> 3;
  if (rex_bits != 0) emit(0x40 | rex_bits);
}

void Assembler::emit_optional_rex_32(XMMRegister reg, Register base) {
  // Legacy REX cannot encode xmm16-31.
  DCHECK(!reg.bit4());
  DCheckNotExtendedGpr(base);
  uint8_t rex_bits = (reg.code() & 0x8) >> 1 | (base.code() & 0x8) >> 3;
  if (rex_bits != 0) emit(0x40 | rex_bits);
}

void Assembler::emit_optional_rex_32(Register reg, XMMRegister base) {
  DCheckNotExtendedGpr(reg);
  // Legacy REX cannot encode xmm16-31.
  DCHECK(!base.bit4());
  uint8_t rex_bits = (reg.code() & 0x8) >> 1 | (base.code() & 0x8) >> 3;
  if (rex_bits != 0) emit(0x40 | rex_bits);
}

void Assembler::emit_optional_rex_32(Register rm_reg) {
  DCheckNotExtendedGpr(rm_reg);
  if (rm_reg.high_bit()) emit(0x41);
}

void Assembler::emit_optional_rex_32(XMMRegister rm_reg) {
  // Legacy REX cannot encode xmm16-31.
  DCHECK(!rm_reg.bit4());
  if (rm_reg.high_bit()) emit(0x41);
}

void Assembler::emit_optional_rex_32(Operand op) {
  DCheckNotExtendedGpr(op);
  if (op.rex() != 0) emit(0x40 | op.rex());
}

void Assembler::emit_optional_rex_8(Register reg) {
  DCheckNotExtendedGpr(reg);
  if (!reg.is_byte_register()) {
    // Register is not one of al, bl, cl, dl.  Its encoding needs REX.
    emit_rex_32(reg);
  }
}

void Assembler::emit_optional_rex_8(Register reg, Operand op) {
  DCheckNotExtendedGpr(reg);
  DCheckNotExtendedGpr(op);
  if (!reg.is_byte_register()) {
    // Register is not one of al, bl, cl, dl.  Its encoding needs REX.
    emit_rex_32(reg, op);
  } else {
    emit_optional_rex_32(reg, op);
  }
}

void Assembler::emit_rex2_prefix(Register reg, Register rm_reg, Rex2MapID m,
                                 Rex2W w) {
  emit(0xD5);
  emit(m | reg.bit4() << 6 | rm_reg.bit4() << 4 | w | reg.high_bit() << 2 |
       rm_reg.high_bit());
}

void Assembler::emit_rex2_prefix(Register reg, Operand op, Rex2MapID m,
                                 Rex2W w) {
  emit(0xD5);
  emit(m | reg.bit4() << 6 | op.rex2() << 4 | w | reg.high_bit() << 2 |
       op.rex());
}

void Assembler::emit_rex2_64(Register reg, Register rm_reg, Rex2MapID m) {
  emit_rex2_prefix(reg, rm_reg, m, kRex2W1);
}

void Assembler::emit_rex2_64(Register reg, Operand op, Rex2MapID m) {
  emit_rex2_prefix(reg, op, m, kRex2W1);
}

void Assembler::emit_rex2_64(Register reg, Rex2MapID m) {
  emit_rex2_prefix(rax, reg, m, kRex2W1);
}

void Assembler::emit_rex2_64(Operand op, Rex2MapID m) {
  emit_rex2_prefix(rax, op, m, kRex2W1);
}

void Assembler::emit_rex2_32(Register reg, Register rm_reg, Rex2MapID m) {
  emit_rex2_prefix(reg, rm_reg, m, kRex2W0);
}

void Assembler::emit_rex2_32(Register reg, Operand op, Rex2MapID m) {
  emit_rex2_prefix(reg, op, m, kRex2W0);
}

void Assembler::emit_rex2_32(Register reg, Rex2MapID m) {
  emit_rex2_prefix(rax, reg, m, kRex2W0);
}

void Assembler::emit_rex2_32(Operand op, Rex2MapID m) {
  emit_rex2_prefix(rax, op, m, kRex2W0);
}

void Assembler::emit_rex2_prefix(XMMRegister reg, Register rm_reg, Rex2MapID m,
                                 Rex2W w) {
  // REX2 cannot encode xmm16-31.
  DCHECK(!reg.bit4());
  emit(0xD5);
  emit(m | rm_reg.bit4() << 4 | w | reg.high_bit() << 2 | rm_reg.high_bit());
}

void Assembler::emit_rex2_prefix(Register reg, XMMRegister rm_reg, Rex2MapID m,
                                 Rex2W w) {
  // REX2 cannot encode xmm16-31.
  DCHECK(!rm_reg.bit4());
  emit(0xD5);
  emit(m | reg.bit4() << 6 | w | reg.high_bit() << 2 | rm_reg.high_bit());
}

void Assembler::emit_rex2_prefix(XMMRegister reg, Operand op, Rex2MapID m,
                                 Rex2W w) {
  // REX2 cannot encode xmm16-31.
  DCHECK(!reg.bit4());
  emit(0xD5);
  emit(m | op.rex2() << 4 | w | reg.high_bit() << 2 | op.rex());
}

void Assembler::emit_rex2_64(XMMRegister reg, Register rm_reg, Rex2MapID m) {
  emit_rex2_prefix(reg, rm_reg, m, kRex2W1);
}

void Assembler::emit_rex2_64(Register reg, XMMRegister rm_reg, Rex2MapID m) {
  emit_rex2_prefix(reg, rm_reg, m, kRex2W1);
}

void Assembler::emit_rex2_64(XMMRegister reg, Operand op, Rex2MapID m) {
  emit_rex2_prefix(reg, op, m, kRex2W1);
}

void Assembler::emit_rex2_32(XMMRegister reg, Register rm_reg, Rex2MapID m) {
  emit_rex2_prefix(reg, rm_reg, m, kRex2W0);
}

void Assembler::emit_rex2_32(Register reg, XMMRegister rm_reg, Rex2MapID m) {
  emit_rex2_prefix(reg, rm_reg, m, kRex2W0);
}

void Assembler::emit_rex2_32(XMMRegister reg, Operand op, Rex2MapID m) {
  emit_rex2_prefix(reg, op, m, kRex2W0);
}

void Assembler::emit_rex2_or_optional_rex_8(Register byte_reg, Rex2MapID m) {
  if (!byte_reg.is_byte_register()) {
    // Register is not one of al, bl, cl, dl.  Its encoding needs REX.
    emit_rex2_or_rex_32(byte_reg, m);
  } else {
    // The only operand is one of al, bl, cl, dl: no REX/REX2 prefix is needed.
    emit_legacy_map_escape(m);
  }
}

void Assembler::emit_rex2_or_optional_rex_8(Register byte_reg, Operand op,
                                            Rex2MapID m) {
  if (!byte_reg.is_byte_register()) {
    // Register is not one of al, bl, cl, dl.  Its encoding needs REX.
    emit_rex2_or_rex_32(byte_reg, op, m);
  } else {
    emit_optional_rex2_or_rex_32(byte_reg, op, m);
  }
}

void Assembler::emit_rex2_or_optional_rex_8(Register byte_reg,
                                            Register byte_rm_reg, Rex2MapID m) {
  if (!byte_reg.is_byte_register() || !byte_rm_reg.is_byte_register()) {
    // Register is not one of al, bl, cl, dl.  Its encoding needs REX.
    emit_rex2_or_rex_32(byte_reg, byte_rm_reg, m);
  } else {
    // Both operands are one of al, bl, cl, dl: no REX/REX2 prefix is needed.
    emit_legacy_map_escape(m);
  }
}

void Assembler::emit_rex2_or_optional_rex_8_rm(Register reg,
                                               Register byte_rm_reg,
                                               Rex2MapID m) {
  if (!byte_rm_reg.is_byte_register()) {
    // Register is not one of al, bl, cl, dl.  Its encoding needs REX.
    emit_rex2_or_rex_32(reg, byte_rm_reg, m);
  } else {
    emit_optional_rex2_or_rex_32(reg, byte_rm_reg, m);
  }
}

// Legacy extended evex
void Assembler::emit_legacy_extended_evex_prefix(Register dst, Register src1,
                                                 Register src2, SIMDPrefix pp,
                                                 VexW w,
                                                 EvexStatusFlagUpdate nf,
                                                 EvexNewDataDestination nd) {
  emit_evex_byte0();
  emit_legacy_extended_evex_byte1(src1, src2);
  emit_legacy_extended_evex_byte2(dst, w, pp);
  emit_legacy_extended_evex_byte3(dst, nd, nf);
}

void Assembler::emit_legacy_extended_evex_prefix(Register dst, Register src1,
                                                 Operand src2, SIMDPrefix pp,
                                                 VexW w,
                                                 EvexStatusFlagUpdate nf,
                                                 EvexNewDataDestination nd) {
  emit_evex_byte0();
  emit_legacy_extended_evex_byte1(src1, src2);
  emit_legacy_extended_evex_byte2(dst, src2, w, pp);
  emit_legacy_extended_evex_byte3(dst, nd, nf);
}

void Assembler::emit_legacy_extended_evex_byte1(Register src1, Register src2) {
  uint8_t mm = 4;
  uint8_t rxb =
      static_cast<uint8_t>(~((src1.high_bit() << 2) | src2.high_bit())) << 5;
  uint8_t r4 = static_cast<uint8_t>((~src1.bit4()) & 0x1);
  uint8_t b4 = static_cast<uint8_t>(src2.bit4() & 0x1);
  emit(rxb | (r4 << 4) | (b4 << 3) | mm);
}

void Assembler::emit_legacy_extended_evex_byte1(Register src1, Operand src2) {
  uint8_t mm = 4;
  uint8_t r3 = static_cast<uint8_t>((~src1.high_bit()) & 0x1);
  uint8_t x3b3 = (~src2.rex()) & 0x3;
  uint8_t r4 = static_cast<uint8_t>((~src1.bit4()) & 0x1);
  uint8_t b4 = src2.rex2() & 0x1;
  emit((r3 << 7) | (x3b3 << 5) | (r4 << 4) | (b4 << 3) | mm);
}

void Assembler::emit_legacy_extended_evex_byte2(Register dst, VexW w,
                                                SIMDPrefix pp) {
  uint8_t x4 = 1;
  emit(w | ((~dst.code() & 0xf) << 3) | (x4 << 2) | pp);
}

void Assembler::emit_legacy_extended_evex_byte2(Register dst, Operand src2,
                                                VexW w, SIMDPrefix pp) {
  uint8_t x4 = (~src2.rex2() & 0x2) >> 1;
  emit(w | ((~dst.code() & 0xf) << 3) | (x4 << 2) | pp);
}

void Assembler::emit_legacy_extended_evex_byte3(Register dst,
                                                EvexNewDataDestination nd,
                                                EvexStatusFlagUpdate nf) {
  uint8_t v4 = (dst.code() < 16) ? 0x8 : 0;
  emit(nd | v4 | nf);
}

// byte 1 of 3-byte VEX
void Assembler::emit_vex3_byte1(XMMRegister reg, XMMRegister rm,
                                LeadingOpcode m) {
  uint8_t rxb = static_cast<uint8_t>(~((reg.high_bit() << 2) | rm.high_bit()))
                << 5;
  emit(rxb | m);
}

// byte 1 of 3-byte VEX
void Assembler::emit_vex3_byte1(XMMRegister reg, Operand rm, LeadingOpcode m) {
  uint8_t rxb = static_cast<uint8_t>(~((reg.high_bit() << 2) | rm.rex())) << 5;
  emit(rxb | m);
}

// byte 1 of 2-byte VEX
void Assembler::emit_vex2_byte1(XMMRegister reg, XMMRegister v, VectorLength l,
                                SIMDPrefix pp) {
  // The 2-byte VEX prefix encodes can only address xmm0-15.
  DCHECK_EQ(v.code() & 0xf, v.code());
#ifdef DEBUG
  if (l == kL256) emitted_ymm_instruction_ = true;
#endif
  uint8_t rv = static_cast<uint8_t>(~((reg.high_bit() << 4) | v.code())) << 3;
  emit(rv | l | pp);
}

// byte 2 of 3-byte VEX
void Assembler::emit_vex3_byte2(VexW w, XMMRegister v, VectorLength l,
                                SIMDPrefix pp) {
#ifdef DEBUG
  if (l == kL256) emitted_ymm_instruction_ = true;
#endif
  emit(w | ((~v.code() & 0xf) << 3) | l | pp);
}

void Assembler::emit_vex_prefix(XMMRegister reg, XMMRegister vreg,
                                XMMRegister rm, VectorLength l, SIMDPrefix pp,
                                LeadingOpcode mm, VexW w) {
  // VEX can only encode registers 0-15. Instructions with a GPR operand
  // convert it to an XMMRegister and come here directly, so this also catches
  // r16-r31 (and xmm16-31, which need EVEX).
  DCHECK(!reg.bit4());
  DCHECK(!vreg.bit4());
  DCHECK(!rm.bit4());
  if (rm.high_bit() || mm != k0F || w != kW0) {
    emit_vex3_byte0();
    emit_vex3_byte1(reg, rm, mm);
    emit_vex3_byte2(w, vreg, l, pp);
  } else {
    emit_vex2_byte0();
    emit_vex2_byte1(reg, vreg, l, pp);
  }
}

void Assembler::emit_vex_prefix(Register reg, Register vreg, Register rm,
                                VectorLength l, SIMDPrefix pp, LeadingOpcode mm,
                                VexW w) {
  DCheckNotExtendedGpr(reg);
  DCheckNotExtendedGpr(vreg);
  DCheckNotExtendedGpr(rm);
  XMMRegister ireg = XMMRegister::from_code(reg.code());
  XMMRegister ivreg = XMMRegister::from_code(vreg.code());
  XMMRegister irm = XMMRegister::from_code(rm.code());
  emit_vex_prefix(ireg, ivreg, irm, l, pp, mm, w);
}

void Assembler::emit_vex_prefix(XMMRegister reg, XMMRegister vreg, Operand rm,
                                VectorLength l, SIMDPrefix pp, LeadingOpcode mm,
                                VexW w) {
  // See the register-only overload above.
  DCHECK(!reg.bit4());
  DCHECK(!vreg.bit4());
  // Operand::rex() drops REX2.B4/X4, so an EGPR base or index would silently
  // be encoded as rax..r15.
  DCheckNotExtendedGpr(rm);
  if (rm.rex() || mm != k0F || w != kW0) {
    emit_vex3_byte0();
    emit_vex3_byte1(reg, rm, mm);
    emit_vex3_byte2(w, vreg, l, pp);
  } else {
    emit_vex2_byte0();
    emit_vex2_byte1(reg, vreg, l, pp);
  }
}

void Assembler::emit_vex_prefix(Register reg, Register vreg, Operand rm,
                                VectorLength l, SIMDPrefix pp, LeadingOpcode mm,
                                VexW w) {
  DCheckNotExtendedGpr(reg);
  DCheckNotExtendedGpr(vreg);
  XMMRegister ireg = XMMRegister::from_code(reg.code());
  XMMRegister ivreg = XMMRegister::from_code(vreg.code());
  emit_vex_prefix(ireg, ivreg, rm, l, pp, mm, w);
}

// Vector-form EVEX prefix, shared by AVX10.1 and APX.
void Assembler::emit_evex_byte1(XMMRegister reg, XMMRegister rm,
                                LeadingOpcode m) {
  uint8_t rxb = static_cast<uint8_t>(
                    ~((reg.high_bit() << 2) | (rm.bit4() << 1) | rm.high_bit()))
                << 5;
  uint8_t r1 = reg.bit4() ? 0 : 0x10;
  emit(rxb | r1 | m);
}

void Assembler::emit_evex_byte1(XMMRegister reg, Operand rm, LeadingOpcode m) {
  // Same base/index EGPR routing as the APX legacy-extended EVEX prefix; the
  // only vector-specific field here is the 3-bit map id (m).
  uint8_t r3 = (~reg.high_bit()) & 0x1;
  uint8_t x3b3 = (~rm.rex()) & 0x3;
  uint8_t r4 = (~reg.bit4()) & 0x1;
#ifdef V8_ENABLE_APX_F
  // EVEX.B4: fifth bit of the r/m base register for EGPR (r16-31) addressing.
  uint8_t b4 = rm.rex2() & 0x1;
#else
  uint8_t b4 = 0;
#endif
  emit((r3 << 7) | (x3b3 << 5) | (r4 << 4) | (b4 << 3) | m);
}

void Assembler::emit_evex_byte2(VexW w, XMMRegister v, SIMDPrefix pp) {
  // Register-direct r/m (ModRM.Mod == 3): EVEX.U must be 1.
  emit(w | ((~v.code() & 0xf) << 3) | 0x4 | pp);
}

void Assembler::emit_evex_byte2(VexW w, XMMRegister v, Operand rm,
                                SIMDPrefix pp) {
#ifdef V8_ENABLE_APX_F
  // EVEX.U carries ~X4: fifth bit of the index register for EGPR addressing.
  uint8_t u = (~rm.rex2() & 0x2) >> 1;
#else
  uint8_t u = 1;
#endif
  emit(w | ((~v.code() & 0xf) << 3) | (u << 2) | pp);
}

// TODO(fanchen): support b(broadcast).
void Assembler::emit_evex_byte3(VectorLength l, XMMRegister v, KRegister aaa,
                                MaskingType z) {
  // Zeroing-masking with k0 (no mask) is an invalid encoding and raises #UD.
  DCHECK_IMPLIES(z == kZeroing, aaa != KRegister::k0);
#ifdef DEBUG
  if (l == kL256) emitted_ymm_instruction_ = true;
#endif
  uint8_t v1 = v.bit4() ? 0 : 0x8;
  emit(z | (l << 3) | v1 | aaa.code());
}

void Assembler::emit_evex_prefix(XMMRegister reg, XMMRegister vreg,
                                 XMMRegister rm, VectorLength l, SIMDPrefix pp,
                                 LeadingOpcode mm, VexW w, KRegister aaa,
                                 MaskingType z) {
  emit_evex_byte0();
  emit_evex_byte1(reg, rm, mm);
  emit_evex_byte2(w, vreg, pp);
  emit_evex_byte3(l, vreg, aaa, z);
}

void Assembler::emit_evex_prefix(XMMRegister reg, XMMRegister vreg, Operand rm,
                                 VectorLength l, SIMDPrefix pp,
                                 LeadingOpcode mm, VexW w, KRegister aaa,
                                 MaskingType z) {
  emit_evex_byte0();
  emit_evex_byte1(reg, rm, mm);
  emit_evex_byte2(w, vreg, rm, pp);
  emit_evex_byte3(l, vreg, aaa, z);
}

Address Assembler::target_address_at(Address pc, Address constant_pool) {
  return ReadUnalignedValue<int32_t>(pc) + pc + 4;
}

void Assembler::set_target_address_at(Address pc, Address constant_pool,
                                      Address target,
                                      WritableJitAllocation* jit_allocation,
                                      ICacheFlushMode icache_flush_mode) {
  if (jit_allocation) {
    jit_allocation->WriteUnalignedValue(pc, relative_target_offset(target, pc));
  } else {
    WriteUnalignedValue(pc, relative_target_offset(target, pc));
  }
  if (icache_flush_mode != SKIP_ICACHE_FLUSH) {
    FlushInstructionCache(pc, sizeof(int32_t));
  }
}

int32_t Assembler::relative_target_offset(Address target, Address pc) {
  Address offset = target - pc - 4;
  DCHECK(is_int32(offset));
  return static_cast<int32_t>(offset);
}

void Assembler::deserialization_set_target_internal_reference_at(
    Address pc, Address target, WritableJitAllocation& jit_allocation,
    RelocInfo::Mode mode) {
  jit_allocation.WriteUnalignedValue(pc, target);
}

int Assembler::deserialization_special_target_size(
    Address instruction_payload) {
  return kSpecialTargetSize;
}

DirectHandle<Code> Assembler::code_target_object_handle_at(Address pc) {
  return GetCodeTarget(ReadUnalignedValue<int32_t>(pc));
}

DirectHandle<HeapObject> Assembler::compressed_embedded_object_handle_at(
    Address pc) {
  return GetEmbeddedObject(ReadUnalignedValue<uint32_t>(pc));
}

Builtin Assembler::target_builtin_at(Address pc) {
  int32_t builtin_id = ReadUnalignedValue<int32_t>(pc);
  DCHECK(Builtins::IsBuiltinId(builtin_id));
  return static_cast<Builtin>(builtin_id);
}

uint32_t Assembler::uint32_constant_at(Address pc, Address constant_pool) {
  return ReadUnalignedValue<uint32_t>(pc);
}

void Assembler::set_uint32_constant_at(Address pc, Address constant_pool,
                                       uint32_t new_constant,
                                       WritableJitAllocation* jit_allocation,
                                       ICacheFlushMode icache_flush_mode) {
  if (jit_allocation) {
    jit_allocation->WriteUnalignedValue<uint32_t>(pc, new_constant);
  } else {
    WriteUnalignedValue<uint32_t>(pc, new_constant);
  }
  if (icache_flush_mode != SKIP_ICACHE_FLUSH) {
    FlushInstructionCache(pc, sizeof(uint32_t));
  }
}

// -----------------------------------------------------------------------------
// Implementation of RelocInfo

// The modes possibly affected by apply must be in kApplyMask.
void WritableRelocInfo::apply(intptr_t delta) {
  if (IsCodeTarget(rmode_) || IsNearBuiltinEntry(rmode_) ||
      IsWasmStubCall(rmode_)) {
    jit_allocation_.WriteUnalignedValue(
        pc_, ReadUnalignedValue<int32_t>(pc_) - static_cast<int32_t>(delta));
  } else if (IsInternalReference(rmode_)) {
    // Absolute code pointer inside code object moves with the code object.
    jit_allocation_.WriteUnalignedValue(
        pc_, ReadUnalignedValue<Address>(pc_) + delta);
  }
}

Address RelocInfo::target_address() {
  DCHECK(IsCodeTarget(rmode_) || IsNearBuiltinEntry(rmode_) ||
         IsWasmCall(rmode_) || IsWasmStubCall(rmode_));
  return Assembler::target_address_at(pc_, constant_pool_);
}

Address RelocInfo::target_address_address() {
  DCHECK(IsCodeTarget(rmode_) || IsWasmCall(rmode_) || IsWasmStubCall(rmode_) ||
         IsFullEmbeddedObject(rmode_) || IsCompressedEmbeddedObject(rmode_) ||
         IsExternalReference(rmode_) || IsOffHeapTarget(rmode_));
  return pc_;
}

Address RelocInfo::constant_pool_entry_address() { UNREACHABLE(); }

int RelocInfo::target_address_size() {
  if (IsCodedSpecially()) {
    return Assembler::kSpecialTargetSize;
  } else {
    return IsCompressedEmbeddedObject(rmode_) ? kTaggedSize
                                              : kSystemPointerSize;
  }
}

Tagged<HeapObject> RelocInfo::target_object() {
  DCHECK(IsCodeTarget(rmode_) || IsEmbeddedObjectMode(rmode_));
  if (IsCompressedEmbeddedObject(rmode_)) {
    Tagged_t compressed = ReadUnalignedValue<Tagged_t>(pc_);
    DCHECK(!HAS_SMI_TAG(compressed));
    Tagged<Object> obj(V8HeapCompressionScheme::DecompressTagged(compressed));
    return Cast<HeapObject>(obj);
  }
  DCHECK(IsFullEmbeddedObject(rmode_));
  return Cast<HeapObject>(Tagged<Object>(ReadUnalignedValue<Address>(pc_)));
}

DirectHandle<HeapObject> RelocInfo::target_object_handle(Assembler* origin) {
  DCHECK(IsCodeTarget(rmode_) || IsEmbeddedObjectMode(rmode_));
  if (IsCodeTarget(rmode_)) {
    return origin->code_target_object_handle_at(pc_);
  } else {
    if (IsCompressedEmbeddedObject(rmode_)) {
      return origin->compressed_embedded_object_handle_at(pc_);
    }
    DCHECK(IsFullEmbeddedObject(rmode_));
    return Cast<HeapObject>(ReadUnalignedValue<IndirectHandle<Object>>(pc_));
  }
}

Address RelocInfo::target_external_reference() {
  DCHECK(rmode_ == RelocInfo::EXTERNAL_REFERENCE);
  return ReadUnalignedValue<Address>(pc_);
}

void WritableRelocInfo::set_target_external_reference(
    Address target, ICacheFlushMode icache_flush_mode) {
  DCHECK(rmode_ == RelocInfo::EXTERNAL_REFERENCE);
  jit_allocation_.WriteUnalignedValue(pc_, target);
  if (icache_flush_mode != SKIP_ICACHE_FLUSH) {
    FlushInstructionCache(pc_, sizeof(Address));
  }
}

Address RelocInfo::wasm_effect_handler_slice() const {
  DCHECK(rmode_ == RelocInfo::WASM_EFFECT_HANDLER_SLICE);
  return ReadUnalignedValue<Address>(pc_);
}

void WritableRelocInfo::set_wasm_effect_handler_slice(Address target) {
  DCHECK(rmode_ == RelocInfo::WASM_EFFECT_HANDLER_SLICE);
  jit_allocation_.WriteUnalignedValue(pc_, target);
}

WasmCodePointer RelocInfo::wasm_code_pointer_table_entry() const {
  DCHECK(rmode_ == RelocInfo::WASM_CODE_POINTER_TABLE_ENTRY);
  return WasmCodePointer{ReadUnalignedValue<uint32_t>(pc_)};
}

void WritableRelocInfo::set_wasm_code_pointer_table_entry(
    WasmCodePointer target, ICacheFlushMode icache_flush_mode) {
  DCHECK(rmode_ == RelocInfo::WASM_CODE_POINTER_TABLE_ENTRY);
  jit_allocation_.WriteUnalignedValue(pc_, target.value());
  if (icache_flush_mode != SKIP_ICACHE_FLUSH) {
    FlushInstructionCache(pc_, sizeof(Address));
  }
}

Address RelocInfo::target_internal_reference() {
  DCHECK(rmode_ == INTERNAL_REFERENCE);
  return ReadUnalignedValue<Address>(pc_);
}

Address RelocInfo::target_internal_reference_address() {
  DCHECK(rmode_ == INTERNAL_REFERENCE);
  return pc_;
}

JSDispatchHandle RelocInfo::js_dispatch_handle() {
  DCHECK(rmode_ == JS_DISPATCH_HANDLE);
  return ReadUnalignedValue<JSDispatchHandle>(pc_);
}

void WritableRelocInfo::set_target_object(Tagged<HeapObject> target,
                                          ICacheFlushMode icache_flush_mode) {
  DCHECK(IsCodeTarget(rmode_) || IsEmbeddedObjectMode(rmode_));
  if (IsCompressedEmbeddedObject(rmode_)) {
    DCHECK(COMPRESS_POINTERS_BOOL);
    // We must not compress pointers to objects outside of the main pointer
    // compression cage as we wouldn't be able to decompress them with the
    // correct cage base.
    DCHECK_IMPLIES(V8_ENABLE_SANDBOX_BOOL,
                   !TrustedHeapLayout::InTrustedSpace(target));
    DCHECK_IMPLIES(V8_EXTERNAL_CODE_SPACE_BOOL,
                   !TrustedHeapLayout::InCodeSpace(target));
    Tagged_t tagged = V8HeapCompressionScheme::CompressObject(target.ptr());
    jit_allocation_.WriteUnalignedValue(pc_, tagged);
  } else {
    DCHECK(IsFullEmbeddedObject(rmode_));
    jit_allocation_.WriteUnalignedValue(pc_, target.ptr());
  }
  if (icache_flush_mode != SKIP_ICACHE_FLUSH) {
    FlushInstructionCache(pc_, sizeof(Address));
  }
}

Builtin RelocInfo::target_builtin_at(Assembler* origin) {
  DCHECK(IsNearBuiltinEntry(rmode_));
  return Assembler::target_builtin_at(pc_);
}

Address RelocInfo::target_off_heap_target() {
  DCHECK(IsOffHeapTarget(rmode_));
  return ReadUnalignedValue<Address>(pc_);
}

}  // namespace internal
}  // namespace v8

#endif  // V8_CODEGEN_X64_ASSEMBLER_X64_INL_H_
