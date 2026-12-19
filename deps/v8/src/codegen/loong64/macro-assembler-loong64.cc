// Copyright 2021 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <limits.h>  // For LONG_MIN, LONG_MAX.

#if V8_TARGET_ARCH_LOONG64

#include <cstdint>
#include <optional>

#include "src/base/bits.h"
#include "src/base/division-by-constant.h"
#include "src/builtins/builtins-inl.h"
#include "src/codegen/assembler-inl.h"
#include "src/codegen/callable.h"
#include "src/codegen/code-factory.h"
#include "src/codegen/external-reference-table.h"
#include "src/codegen/interface-descriptors-inl.h"
#include "src/codegen/macro-assembler.h"
#include "src/codegen/register-configuration.h"
#include "src/debug/debug.h"
#include "src/deoptimizer/deoptimizer.h"
#include "src/execution/frames-inl.h"
#include "src/heap/mutable-page.h"
#include "src/init/bootstrapper.h"
#include "src/logging/counters.h"
#include "src/objects/heap-number.h"
#include "src/runtime/runtime.h"
#include "src/snapshot/snapshot.h"

// Satisfy cpplint check, but don't include platform-specific header. It is
// included recursively via macro-assembler.h.
#if 0
#include "src/codegen/loong64/macro-assembler-loong64.h"
#endif

#define __ ACCESS_MASM(masm)

namespace v8 {
namespace internal {

static inline bool IsZero(const Operand& rk) {
  if (rk.is_reg()) {
    return rk.rm() == zero_reg;
  } else {
    return rk.immediate() == 0;
  }
}

int MacroAssembler::RequiredStackSizeForCallerSaved(SaveFPRegsMode fp_mode,
                                                    Register exclusion1,
                                                    Register exclusion2,
                                                    Register exclusion3) const {
  int bytes = 0;

  RegList exclusions = {exclusion1, exclusion2, exclusion3};
  RegList list = kJSCallerSaved - exclusions;
  bytes += list.Count() * kSystemPointerSize;

  if (fp_mode == SaveFPRegsMode::kSave) {
#if V8_ENABLE_SIMD128
    if (options().generating_embedded_builtin ||
        CpuFeatures::SupportsSimd128()) {
      bytes += kCallerSavedVR.Count() * kSimd128Size;
    } else {
      bytes += kCallerSavedFPU.Count() * kDoubleSize;
    }
#else
    bytes += kCallerSavedFPU.Count() * kDoubleSize;
#endif  // V8_ENABLE_SIMD128
  }

  return bytes;
}

int MacroAssembler::PushCallerSaved(SaveFPRegsMode fp_mode, Register exclusion1,
                                    Register exclusion2, Register exclusion3) {
  ASM_CODE_COMMENT(this);
  int bytes = 0;

  RegList exclusions = {exclusion1, exclusion2, exclusion3};
  RegList list = kJSCallerSaved - exclusions;
  MultiPush(list);
  bytes += list.Count() * kSystemPointerSize;

  if (fp_mode == SaveFPRegsMode::kSave) {
#if V8_ENABLE_SIMD128
    if (options().generating_embedded_builtin) {
      Label no_simd, done;
      UseScratchRegisterScope temps(this);
      Register scratch = temps.Acquire();
      int vr_extrabytes = kCallerSavedVR.Count() * kSimd128Size -
                          kCallerSavedFPU.Count() * kDoubleSize;
      DCHECK_GE(vr_extrabytes, 0);

      li(scratch, ExternalReference::supports_simd_128_address());
      // If > 0 then simd is available.
      Ld_bu(scratch, MemOperand(scratch, 0));
      Branch(&no_simd, eq, scratch, Operand(zero_reg));

      // Save vector registers.
      {
        CpuFeatureScope lsx_scope(
            this, LSX, CpuFeatureScope::CheckPolicy::kDontCheckSupported);
        MultiPushLSX(kCallerSavedVR);
      }
      Branch(&done);

      bind(&no_simd);
      MultiPushFPU(kCallerSavedFPU);
      Sub_d(sp, sp, vr_extrabytes);

      bind(&done);
      bytes += kCallerSavedVR.Count() * kSimd128Size;
    } else {
      if (CpuFeatures::SupportsSimd128()) {
        MultiPushLSX(kCallerSavedVR);
        bytes += kCallerSavedVR.Count() * kSimd128Size;
      } else {
        MultiPushFPU(kCallerSavedFPU);
        bytes += kCallerSavedFPU.Count() * kDoubleSize;
      }
    }
#else
    MultiPushFPU(kCallerSavedFPU);
    bytes += kCallerSavedFPU.Count() * kDoubleSize;
#endif  // V8_ENABLE_SIMD128
  }
  return bytes;
}

int MacroAssembler::PopCallerSaved(SaveFPRegsMode fp_mode, Register exclusion1,
                                   Register exclusion2, Register exclusion3) {
  ASM_CODE_COMMENT(this);
  int bytes = 0;
  if (fp_mode == SaveFPRegsMode::kSave) {
#if V8_ENABLE_SIMD128
    if (options().generating_embedded_builtin) {
      // Check if machine has simd enabled, if so push vector registers. If not
      // then only push double registers.
      Label no_simd, done;
      UseScratchRegisterScope temps(this);
      Register scratch = temps.Acquire();
      int vr_extrabytes = kCallerSavedVR.Count() * kSimd128Size -
                          kCallerSavedFPU.Count() * kDoubleSize;
      DCHECK_GE(vr_extrabytes, 0);

      li(scratch, ExternalReference::supports_simd_128_address());
      // If > 0 then simd is available.
      Ld_bu(scratch, MemOperand(scratch, 0));
      Branch(&no_simd, eq, scratch, Operand(zero_reg));

      // Save vector registers.
      {
        CpuFeatureScope lsx_scope(
            this, LSX, CpuFeatureScope::CheckPolicy::kDontCheckSupported);
        MultiPopLSX(kCallerSavedVR);
      }
      Branch(&done);

      bind(&no_simd);
      Add_d(sp, sp, vr_extrabytes);
      MultiPopFPU(kCallerSavedFPU);

      bind(&done);
      bytes += kCallerSavedVR.Count() * kSimd128Size;
    } else {
      if (CpuFeatures::SupportsSimd128()) {
        MultiPopLSX(kCallerSavedVR);
        bytes += kCallerSavedVR.Count() * kSimd128Size;
      } else {
        MultiPopFPU(kCallerSavedFPU);
        bytes += kCallerSavedFPU.Count() * kDoubleSize;
      }
    }
#else
    MultiPopFPU(kCallerSavedFPU);
    bytes += kCallerSavedFPU.Count() * kDoubleSize;
#endif  // V8_ENABLE_SIMD128
  }

  RegList exclusions = {exclusion1, exclusion2, exclusion3};
  RegList list = kJSCallerSaved - exclusions;
  MultiPop(list);
  bytes += list.Count() * kSystemPointerSize;

  return bytes;
}

void MacroAssembler::LoadRoot(Register destination, RootIndex index) {
  if (V8_STATIC_ROOTS_BOOL && RootsTable::IsReadOnly(index) &&
      is_int12(ReadOnlyRootPtr(index))) {
    DecompressTagged(destination, ReadOnlyRootPtr(index));
    return;
  }
  // Many roots have addresses that are too large to fit into addition immediate
  // operands. Evidence suggests that the extra instruction for decompression
  // costs us more than the load.
  Ld_d(destination, MemOperand(s6, RootRegisterOffsetForRootIndex(index)));
}

void MacroAssembler::LoadTaggedRoot(Register destination, RootIndex index) {
  ASM_CODE_COMMENT(this);
  if (CanBeImmediate(index)) {
    li(destination, Operand(ReadOnlyRootPtr(index), RelocInfo::Mode::NO_INFO));
    return;
  }
  if (COMPRESS_POINTERS_BOOL) {
    Ld_w(destination, MemOperand(s6, RootRegisterOffsetForRootIndex(index)));
  } else {
    Ld_d(destination, MemOperand(s6, RootRegisterOffsetForRootIndex(index)));
  }
}

void MacroAssembler::StoreTaggedRoot(const MemOperand& destination,
                                     RootIndex index) {
  ASM_CODE_COMMENT(this);
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  LoadTaggedRoot(scratch, index);
  StoreTaggedField(scratch, destination);
}

void MacroAssembler::LoadCompressedRoot(Register destination, RootIndex index) {
  if (V8_STATIC_ROOTS_BOOL && RootsTable::IsReadOnly(index)) {
    li(destination, (int32_t)ReadOnlyRootPtr(index));
    return;
  }
  Ld_w(destination, MemOperand(s6, RootRegisterOffsetForRootIndex(index)));
}

void MacroAssembler::PushCommonFrame(Register marker_reg) {
  if (marker_reg.is_valid()) {
    Push(ra, fp, marker_reg);
    Add_d(fp, sp, Operand(kSystemPointerSize));
  } else {
    Push(ra, fp);
    mov(fp, sp);
  }
}

void MacroAssembler::PushStandardFrame(Register function_reg) {
  int offset = -StandardFrameConstants::kContextOffset;
  if (function_reg.is_valid()) {
    Push(ra, fp, cp, function_reg, kJavaScriptCallArgCountRegister);
    offset += 2 * kSystemPointerSize;
  } else {
    Push(ra, fp, cp, kJavaScriptCallArgCountRegister);
    offset += kSystemPointerSize;
  }
  Add_d(fp, sp, Operand(offset));
}

void MacroAssembler::PreCheckSkippedWriteBarrier(Register object,
                                                 Register value,
                                                 Register scratch, Label* ok) {
  ASM_CODE_COMMENT(this);
  DCHECK(!AreAliased(object, scratch));
  DCHECK(!AreAliased(value, scratch));

#if CONTIGUOUS_COMPRESSED_READ_ONLY_SPACE_BOOL
  // The value may already be decompressed. Ignore the cage base.
  And(scratch, value, Operand(kContiguousReadOnlySpaceMask));
  Branch(ok, eq, scratch, Operand(zero_reg));
#else   // !CONTIGUOUS_COMPRESSED_READ_ONLY_SPACE_BOOL
  // Write barrier can also be removed if value is in read-only space.
  CheckPageFlag(value, MemoryChunk::kIsInReadOnlyHeapMask, ne, ok);
#endif  // !CONTIGUOUS_COMPRESSED_READ_ONLY_SPACE_BOOL

  Label check_in_young;

  // The most common case: Static write barrier elimination is allowed on the
  // last young allocation.
  {
    UseScratchRegisterScope temps(this);
    Register scratch1 = temps.Acquire();
    Sub_d(scratch, object, kHeapObjectTag);
    Ld_d(scratch1, MemOperand(kRootRegister,
                              IsolateData::last_young_allocation_offset()));
    Branch(&check_in_young, Condition::kEqual, scratch, Operand(scratch1));
  }

  Label not_ok;

  // Handle allocation folding, allow WB removal if:
  //   LAB start <= last_young_allocation_ < (object address+1) < LAB top
  // Note that object has tag bit set, so object == object address+1.
  {
    UseScratchRegisterScope temps(this);
    Register scratch1 = temps.Acquire();

    // Check LAB start <= last_young_allocation_.
    Ld_d(scratch, MemOperand(kRootRegister,
                             IsolateData::new_allocation_info_start_offset()));
    Ld_d(scratch1, MemOperand(kRootRegister,
                              IsolateData::last_young_allocation_offset()));
    Branch(&not_ok, Condition::kUnsignedGreaterThan, scratch,
           Operand(scratch1));

    // Check last_young_allocation_ < (object address+1).
    Branch(&not_ok, Condition::kUnsignedGreaterThanEqual, scratch1,
           Operand(object));

    // Check (object address+1) < LAB top.
    Ld_d(scratch, MemOperand(kRootRegister,
                             IsolateData::new_allocation_info_top_offset()));
    Branch(&not_ok, Condition::kUnsignedGreaterThanEqual, object,
           Operand(scratch));
  }

  // Only skip the C++ check if the host is actually on a young-generation page
  // (when young allocations are routed to old space, last_young_allocation_ or
  // the new-space LAB may refer to a non-young page and must be checked in
  // C++).
  bind(&check_in_young);
  CheckPageFlag(object, MemoryChunk::kIsInYoungGenerationMask, ne, ok);

  // Slow path: Potentially check more cases in C++.
  bind(&not_ok);
}

void MacroAssembler::MaybeJumpIfReadOnlyOrSmallSmi(Register value,
                                                   Label* dest) {
#if V8_STATIC_ROOTS_BOOL && CONTIGUOUS_COMPRESSED_READ_ONLY_SPACE_BOOL
  // Quick check for Read-only and small Smi values.
  // This optimization requires contiguous compressed RO space to ensure RO
  // space is at the beginning of the cage; otherwise, objects from other spaces
  // could alias with low addresses.
  constexpr int kLastStaticRootPage =
      RoundUp<kRegularPageSize>(StaticReadOnlyRoot::kLastAllocatedRoot);
  static_assert(kLastStaticRootPage <= kContiguousReadOnlyReservationSize);
  JumpIfUnsignedLessThan(value, kContiguousReadOnlyReservationSize, dest);
#endif  // V8_STATIC_ROOTS_BOOL && CONTIGUOUS_COMPRESSED_READ_ONLY_SPACE_BOOL
}

// Clobbers object, dst, value, and ra, if (ra_status == kRAHasBeenSaved)
// The register 'object' contains a heap object pointer.  The heap object
// tag is shifted away.
void MacroAssembler::RecordWriteField(Register object, int offset,
                                      Register value, RAStatus ra_status,
                                      SaveFPRegsMode save_fp,
                                      SmiCheck smi_check,
                                      ReadOnlyCheck ro_check,
                                      SlotDescriptor slot) {
  ASM_CODE_COMMENT(this);
  DCHECK(!AreAliased(object, value));
  // First, check if a write barrier is even needed. The tests below
  // catch stores of Smis and read-only objects.
  Label done;

  if (ro_check == ReadOnlyCheck::kInline) {
    MaybeJumpIfReadOnlyOrSmallSmi(value, &done);
  }

  // Skip barrier if writing a smi.
  if (smi_check == SmiCheck::kInline) {
    JumpIfSmi(value, &done);
  }

  // Although the object register is tagged, the offset is relative to the start
  // of the object, so offset must be a multiple of kPointerSize.
  DCHECK(IsAligned(offset, kTaggedSize));

  if (v8_flags.slow_debug_code) {
    Label ok;
    BlockTrampolinePoolScope block_trampoline_pool(this);
    UseScratchRegisterScope temps(this);
    Register scratch = temps.Acquire();
    Add_d(scratch, object, offset - kHeapObjectTag);
    And(scratch, scratch, Operand(kTaggedSize - 1));
    Branch(&ok, eq, scratch, Operand(zero_reg));
    Abort(AbortReason::kUnalignedCellInWriteBarrier);
    bind(&ok);
  }

  RecordWrite(object, Operand(offset - kHeapObjectTag), value, ra_status,
              save_fp, SmiCheck::kOmit, ReadOnlyCheck::kOmit, slot);

  bind(&done);
}

void MacroAssembler::LoadSandboxedPointerField(Register destination,
                                               MemOperand field_operand,
                                               int* trap_pc) {
#ifdef V8_ENABLE_SANDBOX
  ASM_CODE_COMMENT(this);
  Ld_d(destination, field_operand, trap_pc);
  srli_d(destination, destination, kSandboxedPointerShift);
  Add_d(destination, kPtrComprCageBaseRegister, destination);
#else
  UNREACHABLE();
#endif
}

void MacroAssembler::StoreSandboxedPointerField(Register value,
                                                MemOperand dst_field_operand,
                                                int* trap_pc) {
#ifdef V8_ENABLE_SANDBOX
  ASM_CODE_COMMENT(this);
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  Sub_d(scratch, value, kPtrComprCageBaseRegister);
  slli_d(scratch, scratch, kSandboxedPointerShift);
  St_d(scratch, dst_field_operand, trap_pc);
#else
  UNREACHABLE();
#endif
}

void MacroAssembler::LoadExternalPointerField(Register destination,
                                              MemOperand field_operand,
                                              ExternalPointerTagRange tag_range,
                                              Register isolate_root) {
  DCHECK(!AreAliased(destination, isolate_root));
  ASM_CODE_COMMENT(this);
#ifdef V8_COMPRESS_POINTERS
  DCHECK(!tag_range.IsEmpty());
  DCHECK(!IsSharedExternalPointerType(tag_range));
  UseScratchRegisterScope temps(this);
  Register external_table = temps.Acquire();
  if (isolate_root == no_reg) {
    DCHECK(root_array_available_);
    isolate_root = kRootRegister;
  }
  Ld_d(external_table,
       MemOperand(isolate_root,
                  IsolateData::external_pointer_table_offset() +
                      Internals::kExternalEntityTableBasePointerOffset));
  Ld_wu(destination, field_operand);
  srli_d(destination, destination, kExternalPointerIndexShift);
  slli_d(destination, destination, kExternalPointerTableEntrySizeLog2);
  Ld_d(destination, MemOperand(external_table, destination));

  // We don't expect to see empty fields here. If this is ever needed, consider
  // using an dedicated empty value entry for those tags instead (i.e. an entry
  // with the right tag and nullptr payload).
  // Although interceptor callbacks can be empty in general, once we decide
  // to generate a code loading a callback value it's guaranteed that the
  // external pointer handle is not empty.
  DCHECK(!ExternalPointerCanBeEmpty(tag_range) ||
         kAnyInterceptorInfoExternalPointerTagRange.Contains(tag_range));

  // We need another scratch register for the 64-bit tag constant. Instead of
  // forcing the `And` to allocate a new temp register (which we may not have),
  // reuse the temp register that we used for the external pointer table base.
  Register scratch = external_table;
  if (tag_range.Size() == 1) {
    // The common and simple case: we expect exactly one tag.
    static_assert(kExternalPointerShiftedTagMask == 0x7f);
    bstrpick_d(scratch, destination, kExternalPointerTagShift + 6,
               kExternalPointerTagShift);
    SbxCheck(eq, AbortReason::kExternalPointerTagMismatch, scratch,
             Operand(tag_range.first));
    And(destination, destination, Operand(kExternalPointerPayloadMask));
  } else {
    // Not currently supported. Implement once needed.
    DCHECK_NE(tag_range, kAnyExternalPointerTagRange);
    UNREACHABLE();
  }
#else
  Ld_d(destination, field_operand);
#endif  // V8_COMPRESS_POINTERS
}

void MacroAssembler::LoadTrustedPointerField(Register destination,
                                             MemOperand field_operand,
                                             TrustedPointerTagRange tag_range) {
#ifdef V8_ENABLE_SANDBOX
  ASM_CODE_COMMENT(this);
  UseScratchRegisterScope temps(this);
  Register handle = temps.Acquire();
  Ld_wu(handle, field_operand);

  ResolveTrustedPointerHandle(destination, handle, tag_range);
#else
  LoadTaggedField(destination, field_operand);
#endif
}

void MacroAssembler::LoadTrustedUnknownPointerField(
    Register destination, MemOperand field_operand, Register scratch,
    const std::initializer_list<std::tuple<InstanceType, Label*>>& cases,
    Label* is_unavailable) {
  DCHECK(!AreAliased(destination, scratch));
  Label zero_and_fallthrough, done;

  // The label is_unavailable will be used if the field is null (with enabled
  // sandbox) or a Smi (with disabled sandbox). In these two cases, if the
  // label is a nullptr, then we zero the destination register and fall through.
  if (!is_unavailable) is_unavailable = &zero_and_fallthrough;

#ifdef V8_ENABLE_SANDBOX
  {
    Register handle = scratch;
    Ld_wu(handle, field_operand);

    static_assert(kNullTrustedPointerHandle == 0);
    Branch(is_unavailable, eq, handle, Operand(zero_reg));

    ResolveTrustedPointerHandle(destination, handle, kAllTrustedPointerTags);
  }
#else
  LoadTaggedField(destination, field_operand);
  JumpIfSmi(destination, is_unavailable);
#endif  // V8_ENABLE_SANDBOX

#if V8_STATIC_ROOTS_BOOL
  LoadCompressedMap(scratch, destination);
  for (auto& [type, label] : cases) {
    BranchInstanceTypeWithUniqueCompressedMap(label, eq, scratch,
                                              Register::no_reg(), type);
  }
#else
  LoadMap(scratch, destination);
  Ld_hu(scratch, FieldMemOperand(scratch, offsetof(Map, instance_type_)));
  for (auto& [type, label] : cases) {
    Branch(label, eq, scratch, Operand(type));
  }
#endif

  Branch(&done);

  bind(&zero_and_fallthrough);
  Move(destination, zero_reg);
  bind(&done);
}

void MacroAssembler::StoreTrustedPointerField(Register value,
                                              MemOperand dst_field_operand,
                                              int* trap_pc) {
#ifdef V8_ENABLE_SANDBOX
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  Ld_w(scratch, FieldMemOperand(value, offsetof(ExposedTrustedObject,
                                                self_trusted_pointer_)));
  St_w(scratch, dst_field_operand, trap_pc);
#else
  StoreTaggedField(value, dst_field_operand, trap_pc);
#endif
}

#ifdef V8_ENABLE_SANDBOX
void MacroAssembler::ResolveTrustedPointerHandle(
    Register destination, Register handle, TrustedPointerTagRange tag_range) {
  DCHECK(!AreAliased(handle, destination));

  DCHECK(root_array_available_);
  Register table = destination;
  Ld_d(table,
       MemOperand(kRootRegister, IsolateData::trusted_pointer_table_offset()));
  srli_d(handle, handle, kTrustedPointerHandleShift);
  Alsl_d(destination, handle, table, kTrustedPointerTableEntrySizeLog2);
  Ld_d(destination, MemOperand(destination, 0));

  if (IsFastTrustedPointerTagRange(tag_range)) {
    uint64_t mask = ComputeUntaggingMaskForFastTrustedPointerTag(tag_range);
    And(destination, destination, Operand(mask));
  } else {
    Register tag_reg = handle;
    srli_d(tag_reg, destination, kTrustedPointerTableTagShift);

    UseScratchRegisterScope temps(this);
    Register scratch = temps.Acquire();
    if (tag_range.Size() == 1) {
      Sub_d(scratch, tag_reg, Operand(tag_range.first));
      masknez(destination, destination, scratch);
    } else {
      Sub_d(tag_reg, tag_reg, Operand(tag_range.first));
      Sleu(scratch, tag_reg, Operand(tag_range.last - tag_range.first));
      maskeqz(destination, destination, scratch);
    }

    And(destination, destination, Operand(kTrustedPointerTablePayloadMask));
  }
}

#endif  // V8_ENABLE_SANDBOX

void MacroAssembler::LoadEntrypointFromJSDispatchTable(Register destination,
                                                       Register dispatch_handle,
                                                       Register scratch) {
  DCHECK(!AreAliased(destination, dispatch_handle, scratch));
  ASM_CODE_COMMENT(this);

  Register index = destination;
  Ld_d(scratch, ExternalReferenceAsOperand(IsolateFieldId::kJSDispatchTable));
  // JSDispatchHandle is an unsigned 32-bit value. bstrpick.d extracts bits
  // [31:kJSDispatchHandleShift], zero-extending and shifting right in a single
  // instruction, so handles with bit 31 set don't produce a negative table
  // offset.
  bstrpick_d(index, dispatch_handle, 31, kJSDispatchHandleShift);
  slli_d(destination, index, kJSDispatchTableEntrySizeLog2);
  Add_d(scratch, scratch, destination);
  Ld_d(destination, MemOperand(scratch, JSDispatchEntry::kEntrypointOffset));
}

void MacroAssembler::LoadParameterCountFromJSDispatchTable(
    Register destination, Register dispatch_handle, Register scratch) {
  DCHECK(!AreAliased(destination, dispatch_handle, scratch));
  ASM_CODE_COMMENT(this);

  Register index = destination;
  Ld_d(scratch, ExternalReferenceAsOperand(IsolateFieldId::kJSDispatchTable));
  // JSDispatchHandle is an unsigned 32-bit value. bstrpick.d extracts bits
  // [31:kJSDispatchHandleShift], zero-extending and shifting right in a single
  // instruction, so handles with bit 31 set don't produce a negative table
  // offset.
  bstrpick_d(index, dispatch_handle, 31, kJSDispatchHandleShift);
  slli_d(destination, index, kJSDispatchTableEntrySizeLog2);
  Add_d(scratch, scratch, destination);
  static_assert(JSDispatchEntry::kParameterCountMask == 0xffff);
  Ld_hu(destination, MemOperand(scratch, JSDispatchEntry::kCodeObjectOffset));
}

void MacroAssembler::LoadEntrypointAndParameterCountFromJSDispatchTable(
    Register entrypoint, Register parameter_count, Register dispatch_handle,
    Register scratch) {
  DCHECK(!AreAliased(entrypoint, parameter_count, dispatch_handle, scratch));
  ASM_CODE_COMMENT(this);

  Register index = parameter_count;
  Ld_d(scratch, ExternalReferenceAsOperand(IsolateFieldId::kJSDispatchTable));
  // JSDispatchHandle is an unsigned 32-bit value. bstrpick.d extracts bits
  // [31:kJSDispatchHandleShift], zero-extending and shifting right in a single
  // instruction, so handles with bit 31 set don't produce a negative table
  // offset.
  bstrpick_d(index, dispatch_handle, 31, kJSDispatchHandleShift);
  slli_d(parameter_count, index, kJSDispatchTableEntrySizeLog2);
  Add_d(scratch, scratch, parameter_count);
  Ld_d(entrypoint, MemOperand(scratch, JSDispatchEntry::kEntrypointOffset));
  static_assert(JSDispatchEntry::kParameterCountMask == 0xffff);
  Ld_hu(parameter_count,
        MemOperand(scratch, JSDispatchEntry::kCodeObjectOffset));
}

void MacroAssembler::PushDispatchHandle(Register dispatch_handle,
                                        Register scratch1, Register scratch2) {
  DCHECK(!AreAliased(dispatch_handle, scratch1, scratch2));
#ifdef V8_ENABLE_SANDBOX
  AssertZeroExtended(dispatch_handle);
  bstrins_d(dispatch_handle, zero_reg, kJSDispatchHandleShift - 1, 0);
  LoadParameterCountFromJSDispatchTable(scratch1, dispatch_handle, scratch2);
  bstrins_d(dispatch_handle, scratch1, 63, 32);
#endif
  Push(dispatch_handle);
  // No need to SmiTag since dispatch handles always look like Smis.
  static_assert(kJSDispatchHandleShift > 0);
  AssertSmi(dispatch_handle);
}

void MacroAssembler::PopDispatchHandle(Register dispatch_handle,
                                       Register scratch1, Register scratch2) {
  DCHECK(!AreAliased(dispatch_handle, scratch1, scratch2));
  Pop(dispatch_handle);
#ifdef V8_ENABLE_SANDBOX
  LoadParameterCountFromJSDispatchTable(scratch1, dispatch_handle, scratch2);
  bstrpick_d(scratch2, dispatch_handle, 63, 32);
  bstrpick_d(dispatch_handle, dispatch_handle, 31, 0);
  SbxCheck(eq, AbortReason::kJSSignatureMismatch, scratch1, Operand(scratch2));
#endif
}

void MacroAssembler::LoadProtectedPointerField(Register destination,
                                               MemOperand field_operand) {
  DCHECK(root_array_available());
#ifdef V8_ENABLE_SANDBOX
  DecompressProtected(destination, field_operand);
#else
  LoadTaggedField(destination, field_operand);
#endif
}

void MacroAssembler::MaybeSaveRegisters(RegList registers) {
  if (registers.is_empty()) return;
  MultiPush(registers);
}

void MacroAssembler::MaybeRestoreRegisters(RegList registers) {
  if (registers.is_empty()) return;
  MultiPop(registers);
}

void MacroAssembler::CallEphemeronKeyBarrier(Register object, Operand offset,
                                             SaveFPRegsMode fp_mode) {
  ASM_CODE_COMMENT(this);
  RegList registers = WriteBarrierDescriptor::ComputeSavedRegisters(object);
  MaybeSaveRegisters(registers);

  Register object_parameter = WriteBarrierDescriptor::ObjectRegister();
  Register slot_address_parameter =
      WriteBarrierDescriptor::SlotAddressRegister();

  MoveObjectAndSlot(object_parameter, slot_address_parameter, object, offset);

  CallBuiltin(Builtins::EphemeronKeyBarrier(fp_mode));
  MaybeRestoreRegisters(registers);
}

void MacroAssembler::CallTrustedPointerBarrier(Register object, Operand offset,
                                               SaveFPRegsMode fp_mode,
                                               TrustedPointerTag tag) {
  ASM_CODE_COMMENT(this);
  RegList registers =
      TrustedPointerWriteBarrierDescriptor::ComputeSavedRegisters(object);
  MaybeSaveRegisters(registers);

  MoveObjectAndSlot(TrustedPointerWriteBarrierDescriptor::ObjectRegister(),
                    TrustedPointerWriteBarrierDescriptor::SlotAddressRegister(),
                    object, offset);
  li(TrustedPointerWriteBarrierDescriptor::TrustedPointerTagRegister(),
     Operand(tag));

  CallBuiltin(Builtins::TrustedPointerBarrier(fp_mode));
  MaybeRestoreRegisters(registers);
}

void MacroAssembler::CallRecordWriteStubSaveRegisters(Register object,
                                                      Operand offset,
                                                      SaveFPRegsMode fp_mode,
                                                      StubCallMode mode) {
  ASM_CODE_COMMENT(this);
  RegList registers = WriteBarrierDescriptor::ComputeSavedRegisters(object);
  MaybeSaveRegisters(registers);

  Register object_parameter = WriteBarrierDescriptor::ObjectRegister();
  Register slot_address_parameter =
      WriteBarrierDescriptor::SlotAddressRegister();

  MoveObjectAndSlot(object_parameter, slot_address_parameter, object, offset);

  CallRecordWriteStub(object_parameter, slot_address_parameter, fp_mode, mode);

  MaybeRestoreRegisters(registers);
}

void MacroAssembler::CallRecordWriteStub(Register object, Register slot_address,
                                         SaveFPRegsMode fp_mode,
                                         StubCallMode mode) {
  // Use CallRecordWriteStubSaveRegisters if the object and slot registers
  // need to be caller saved.
  DCHECK_EQ(WriteBarrierDescriptor::ObjectRegister(), object);
  DCHECK_EQ(WriteBarrierDescriptor::SlotAddressRegister(), slot_address);
#if V8_ENABLE_WEBASSEMBLY
  if (mode == StubCallMode::kCallWasmRuntimeStub) {
    auto wasm_target =
        static_cast<Address>(wasm::WasmCode::GetRecordWriteBuiltin(fp_mode));
    Call(wasm_target, RelocInfo::WASM_STUB_CALL);
#else
  if (false) {
#endif
  } else {
    CallBuiltin(Builtins::RecordWrite(fp_mode));
  }
}

void MacroAssembler::CallVerifySkippedWriteBarrierStubSaveRegisters(
    Register object, Register value, SaveFPRegsMode fp_mode) {
  ASM_CODE_COMMENT(this);
  PushCallerSaved(fp_mode);
  CallVerifySkippedWriteBarrierStub(object, value);
  PopCallerSaved(fp_mode);
}

void MacroAssembler::CallVerifySkippedWriteBarrierStub(Register object,
                                                       Register value) {
  ASM_CODE_COMMENT(this);
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  PrepareCallCFunction(2, scratch);
  MovePair(kCArgRegs[0], object, kCArgRegs[1], value);
  CallCFunction(ExternalReference::verify_skipped_write_barrier(), 2,
                SetIsolateDataSlots::kNo);
}

void MacroAssembler::CallVerifySkippedTrustedWriteBarrierStubSaveRegisters(
    Register object, Register value, SaveFPRegsMode fp_mode) {
  ASM_CODE_COMMENT(this);
  PushCallerSaved(fp_mode);
  CallVerifySkippedTrustedWriteBarrierStub(object, value);
  PopCallerSaved(fp_mode);
}

void MacroAssembler::CallVerifySkippedTrustedWriteBarrierStub(Register object,
                                                              Register value) {
  ASM_CODE_COMMENT(this);
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  PrepareCallCFunction(2, scratch);
  MovePair(kCArgRegs[0], object, kCArgRegs[1], value);
  CallCFunction(ExternalReference::verify_skipped_trusted_write_barrier(), 2,
                SetIsolateDataSlots::kNo);
}

void MacroAssembler::MoveObjectAndSlot(Register dst_object, Register dst_slot,
                                       Register object, Operand offset) {
  ASM_CODE_COMMENT(this);
  DCHECK_NE(dst_object, dst_slot);
  // If `offset` is a register, it cannot overlap with `object`.
  DCHECK_IMPLIES(!offset.IsImmediate(), offset.rm() != object);

  // If the slot register does not overlap with the object register, we can
  // overwrite it.
  if (dst_slot != object) {
    Add_d(dst_slot, object, offset);
    Move(dst_object, object);
    return;
  }

  DCHECK_EQ(dst_slot, object);

  // If the destination object register does not overlap with the offset
  // register, we can overwrite it.
  if (offset.IsImmediate() || (offset.rm() != dst_object)) {
    mov(dst_object, dst_slot);
    Add_d(dst_slot, dst_slot, offset);
    return;
  }

  DCHECK_EQ(dst_object, offset.rm());

  // We only have `dst_slot` and `dst_object` left as distinct registers so we
  // have to swap them. We write this as a add+sub sequence to avoid using a
  // scratch register.
  Add_d(dst_slot, dst_slot, dst_object);
  Sub_d(dst_object, dst_slot, dst_object);
}

// If lr_status is kLRHasBeenSaved, lr will be clobbered.
// TODO(LOONG_dev): LOONG64 Check this comment
// Clobbers object, address, value, and ra, if (ra_status == kRAHasBeenSaved)
// The register 'object' contains a heap object pointer.  The heap object
// tag is shifted away.
void MacroAssembler::RecordWrite(Register object, Operand offset,
                                 Register value, RAStatus ra_status,
                                 SaveFPRegsMode fp_mode, SmiCheck smi_check,
                                 ReadOnlyCheck ro_check, SlotDescriptor slot) {
  DCHECK(!AreAliased(object, value));

  if (v8_flags.slow_debug_code) {
    UseScratchRegisterScope temps(this);
    Register scratch = temps.Acquire();
    Add_d(scratch, object, offset);
    if (slot.contains_trusted_pointer()) {
      LoadTrustedPointerField(scratch, MemOperand(scratch, 0),
                              slot.trusted_pointer_tag());
    } else {
      DCHECK(slot.contains_direct_pointer());
      LoadTaggedField(scratch, MemOperand(scratch, 0));
    }
    Assert(eq, AbortReason::kWrongAddressOrValuePassedToRecordWrite, scratch,
           Operand(value));
  }

  if (v8_flags.disable_write_barriers) {
    return;
  }

  // First, check if a write barrier is even needed. The tests below
  // catch stores of smis and read-only objects, as well as stores into the
  // young generation.
  Label done;

  if (ro_check == ReadOnlyCheck::kInline) {
    MaybeJumpIfReadOnlyOrSmallSmi(value, &done);
  }

  if (smi_check == SmiCheck::kInline) {
    DCHECK_EQ(0, kSmiTag);
    JumpIfSmi(value, &done);
  }

  if (slot.contains_trusted_pointer()) {
    // The indirect pointer write barrier is only enabled during marking.
    JumpIfNotMarking(&done);
  } else {
    CheckPageFlag(value, MemoryChunk::kPointersToHereAreInterestingMask, eq,
                  &done);

    CheckPageFlag(object, MemoryChunk::kPointersFromHereAreInterestingMask, eq,
                  &done);
  }

  // Record the actual write.
  if (ra_status == kRAHasNotBeenSaved) {
    Push(ra);
  }

  Register slot_address = WriteBarrierDescriptor::SlotAddressRegister();
  DCHECK(!AreAliased(object, slot_address, value));
  if (slot.contains_direct_pointer()) {
    DCHECK(offset.IsImmediate());
    Add_d(slot_address, object, offset);
    CallRecordWriteStub(object, slot_address, fp_mode,
                        StubCallMode::kCallBuiltinPointer);
  } else {
    DCHECK(slot.contains_trusted_pointer());
    CallTrustedPointerBarrier(object, offset, fp_mode,
                              slot.trusted_pointer_tag());
  }
  if (ra_status == kRAHasNotBeenSaved) {
    Pop(ra);
  }

  bind(&done);
}

void MacroAssembler::AdjustBaseAndOffset(MemOperand* src,
                                         UseScratchRegisterScope& temps) {
  if ((!src->hasIndexReg() && is_int12(src->offset())) || src->hasIndexReg()) {
    return;
  }
  Register base = src->base();
  Register scratch = temps.Acquire();
  li(scratch, src->offset());
  *src = MemOperand(base, scratch);
}

// ---------------------------------------------------------------------------
// Instruction macros.

void MacroAssembler::Add_w(Register rd, Register rj, const Operand& rk) {
  if (rk.is_reg()) {
    add_w(rd, rj, rk.rm());
  } else {
    if (is_int12(rk.immediate()) && !MustUseReg(rk.rmode())) {
      addi_w(rd, rj, static_cast<int32_t>(rk.immediate()));
    } else {
      // li handles the relocation.
      UseScratchRegisterScope temps(this);
      Register scratch = temps.Acquire();
      DCHECK(rj != scratch);
      li(scratch, rk);
      add_w(rd, rj, scratch);
    }
  }
}

void MacroAssembler::Add_d(Register rd, Register rj, const Operand& rk) {
  if (rk.is_reg()) {
    if (rk.rm() == zero_reg) {
      Move(rd, rj);
    } else {
      add_d(rd, rj, rk.rm());
    }
  } else {
    if (is_int12(rk.immediate()) && !MustUseReg(rk.rmode())) {
      if (rk.immediate() == 0) {
        Move(rd, rj);
      } else {
        addi_d(rd, rj, static_cast<int32_t>(rk.immediate()));
      }
    } else {
      // li handles the relocation.
      UseScratchRegisterScope temps(this);
      Register scratch = temps.Acquire();
      DCHECK(rj != scratch);
      li(scratch, rk);
      add_d(rd, rj, scratch);
    }
  }
}

void MacroAssembler::Sub_w(Register rd, Register rj, const Operand& rk) {
  if (rk.is_reg()) {
    sub_w(rd, rj, rk.rm());
  } else {
    if (is_int12(-rk.immediate()) && !MustUseReg(rk.rmode())) {
      // No subi_w instr, use addi_w(x, y, -imm).
      addi_w(rd, rj, static_cast<int32_t>(-rk.immediate()));
    } else {
      UseScratchRegisterScope temps(this);
      Register scratch = temps.Acquire();
      DCHECK(rj != scratch);
      if (-rk.immediate() >> 12 == 0 && !MustUseReg(rk.rmode())) {
        // Use load -imm and addu when loading -imm generates one instruction.
        li(scratch, -rk.immediate());
        add_w(rd, rj, scratch);
      } else if (RelocInfo::IsFullEmbeddedObject(rk.rmode())) {
        li(scratch,
           Operand(rk.immediate(), RelocInfo::COMPRESSED_EMBEDDED_OBJECT));
        sub_w(rd, rj, scratch);
      } else {
        DCHECK(is_int32(rk.immediate()));
        // li handles the relocation.
        li(scratch, rk);
        sub_w(rd, rj, scratch);
      }
    }
  }
}

void MacroAssembler::Sub_d(Register rd, Register rj, const Operand& rk) {
  if (rk.is_reg()) {
    sub_d(rd, rj, rk.rm());
  } else if (is_int12(-rk.immediate()) && !MustUseReg(rk.rmode())) {
    // No subi_d instr, use addi_d(x, y, -imm).
    addi_d(rd, rj, static_cast<int32_t>(-rk.immediate()));
  } else {
    int li_count = InstrCountForLi64Bit(rk.immediate());
    int li_neg_count = InstrCountForLi64Bit(-rk.immediate());
    if (li_neg_count < li_count && !MustUseReg(rk.rmode())) {
      // Use load -imm and add_d when loading -imm generates one instruction.
      DCHECK(rk.immediate() != std::numeric_limits<int32_t>::min());
      UseScratchRegisterScope temps(this);
      Register scratch = temps.Acquire();
      li(scratch, Operand(-rk.immediate()));
      add_d(rd, rj, scratch);
    } else {
      // li handles the relocation.
      UseScratchRegisterScope temps(this);
      Register scratch = temps.Acquire();
      li(scratch, rk);
      sub_d(rd, rj, scratch);
    }
  }
}

void MacroAssembler::Mul_w(Register rd, Register rj, const Operand& rk) {
  if (rk.is_reg()) {
    mul_w(rd, rj, rk.rm());
  } else {
    // li handles the relocation.
    UseScratchRegisterScope temps(this);
    Register scratch = temps.Acquire();
    DCHECK(rj != scratch);
    li(scratch, rk);
    mul_w(rd, rj, scratch);
  }
}

void MacroAssembler::Mulh_w(Register rd, Register rj, const Operand& rk) {
  if (rk.is_reg()) {
    mulh_w(rd, rj, rk.rm());
  } else {
    // li handles the relocation.
    UseScratchRegisterScope temps(this);
    Register scratch = temps.Acquire();
    DCHECK(rj != scratch);
    li(scratch, rk);
    mulh_w(rd, rj, scratch);
  }
}

void MacroAssembler::Mulh_wu(Register rd, Register rj, const Operand& rk) {
  if (rk.is_reg()) {
    mulh_wu(rd, rj, rk.rm());
  } else {
    // li handles the relocation.
    UseScratchRegisterScope temps(this);
    Register scratch = temps.Acquire();
    DCHECK(rj != scratch);
    li(scratch, rk);
    mulh_wu(rd, rj, scratch);
  }
}

void MacroAssembler::Mul_d(Register rd, Register rj, const Operand& rk) {
  if (rk.is_reg()) {
    mul_d(rd, rj, rk.rm());
  } else {
    // li handles the relocation.
    UseScratchRegisterScope temps(this);
    Register scratch = temps.Acquire();
    DCHECK(rj != scratch);
    li(scratch, rk);
    mul_d(rd, rj, scratch);
  }
}

void MacroAssembler::Mulh_d(Register rd, Register rj, const Operand& rk) {
  if (rk.is_reg()) {
    mulh_d(rd, rj, rk.rm());
  } else {
    // li handles the relocation.
    UseScratchRegisterScope temps(this);
    Register scratch = temps.Acquire();
    DCHECK(rj != scratch);
    li(scratch, rk);
    mulh_d(rd, rj, scratch);
  }
}

void MacroAssembler::Mulh_du(Register rd, Register rj, const Operand& rk) {
  if (rk.is_reg()) {
    mulh_du(rd, rj, rk.rm());
  } else {
    // li handles the relocation.
    UseScratchRegisterScope temps(this);
    Register scratch = temps.Acquire();
    DCHECK(rj != scratch);
    li(scratch, rk);
    mulh_du(rd, rj, scratch);
  }
}

void MacroAssembler::Div_w(Register rd, Register rj, const Operand& rk) {
  if (rk.is_reg()) {
    div_w(rd, rj, rk.rm());
  } else {
    // li handles the relocation.
    UseScratchRegisterScope temps(this);
    Register scratch = temps.Acquire();
    DCHECK(rj != scratch);
    li(scratch, rk);
    div_w(rd, rj, scratch);
  }
}

void MacroAssembler::Mod_w(Register rd, Register rj, const Operand& rk) {
  if (rk.is_reg()) {
    mod_w(rd, rj, rk.rm());
  } else {
    // li handles the relocation.
    UseScratchRegisterScope temps(this);
    Register scratch = temps.Acquire();
    DCHECK(rj != scratch);
    li(scratch, rk);
    mod_w(rd, rj, scratch);
  }
}

void MacroAssembler::Mod_wu(Register rd, Register rj, const Operand& rk) {
  if (rk.is_reg()) {
    mod_wu(rd, rj, rk.rm());
  } else {
    // li handles the relocation.
    UseScratchRegisterScope temps(this);
    Register scratch = temps.Acquire();
    DCHECK(rj != scratch);
    li(scratch, rk);
    mod_wu(rd, rj, scratch);
  }
}

void MacroAssembler::Div_d(Register rd, Register rj, const Operand& rk) {
  if (rk.is_reg()) {
    div_d(rd, rj, rk.rm());
  } else {
    // li handles the relocation.
    UseScratchRegisterScope temps(this);
    Register scratch = temps.Acquire();
    DCHECK(rj != scratch);
    li(scratch, rk);
    div_d(rd, rj, scratch);
  }
}

void MacroAssembler::Div_wu(Register rd, Register rj, const Operand& rk) {
  if (rk.is_reg()) {
    div_wu(rd, rj, rk.rm());
  } else {
    // li handles the relocation.
    UseScratchRegisterScope temps(this);
    Register scratch = temps.Acquire();
    DCHECK(rj != scratch);
    li(scratch, rk);
    div_wu(rd, rj, scratch);
  }
}

void MacroAssembler::Div_du(Register rd, Register rj, const Operand& rk) {
  if (rk.is_reg()) {
    div_du(rd, rj, rk.rm());
  } else {
    // li handles the relocation.
    UseScratchRegisterScope temps(this);
    Register scratch = temps.Acquire();
    DCHECK(rj != scratch);
    li(scratch, rk);
    div_du(rd, rj, scratch);
  }
}

void MacroAssembler::Mod_d(Register rd, Register rj, const Operand& rk) {
  if (rk.is_reg()) {
    mod_d(rd, rj, rk.rm());
  } else {
    // li handles the relocation.
    UseScratchRegisterScope temps(this);
    Register scratch = temps.Acquire();
    DCHECK(rj != scratch);
    li(scratch, rk);
    mod_d(rd, rj, scratch);
  }
}

void MacroAssembler::Mod_du(Register rd, Register rj, const Operand& rk) {
  if (rk.is_reg()) {
    mod_du(rd, rj, rk.rm());
  } else {
    // li handles the relocation.
    UseScratchRegisterScope temps(this);
    Register scratch = temps.Acquire();
    DCHECK(rj != scratch);
    li(scratch, rk);
    mod_du(rd, rj, scratch);
  }
}

void MacroAssembler::And(Register rd, Register rj, const Operand& rk) {
  if (rk.is_reg()) {
    and_(rd, rj, rk.rm());
  } else {
    if (!MustUseReg(rk.rmode())) {
      uint64_t mask = rk.immediate();
      if (is_uint12(mask)) {
        andi(rd, rj, static_cast<int32_t>(rk.immediate()));
        return;
      }
      uint64_t mask_width = base::bits::CountPopulation(mask);
      uint64_t mask_clz = base::bits::CountLeadingZeros64(mask);
      if ((mask_width != 0) && ((mask_width + mask_clz) == 64)) {
        bstrpick_d(rd, rj, mask_width - 1, 0);
        return;
      }
    }

    // li handles the relocation.
    UseScratchRegisterScope temps(this);
    Register scratch = temps.Acquire();
    DCHECK(rj != scratch);
    li(scratch, rk);
    and_(rd, rj, scratch);
  }
}

void MacroAssembler::Or(Register rd, Register rj, const Operand& rk) {
  if (rk.is_reg()) {
    or_(rd, rj, rk.rm());
  } else {
    if (is_uint12(rk.immediate()) && !MustUseReg(rk.rmode())) {
      ori(rd, rj, static_cast<int32_t>(rk.immediate()));
    } else {
      // li handles the relocation.
      UseScratchRegisterScope temps(this);
      Register scratch = temps.Acquire();
      DCHECK(rj != scratch);
      li(scratch, rk);
      or_(rd, rj, scratch);
    }
  }
}

void MacroAssembler::Xor(Register rd, Register rj, const Operand& rk) {
  if (rk.is_reg()) {
    xor_(rd, rj, rk.rm());
  } else {
    if (is_uint12(rk.immediate()) && !MustUseReg(rk.rmode())) {
      xori(rd, rj, static_cast<int32_t>(rk.immediate()));
    } else {
      // li handles the relocation.
      UseScratchRegisterScope temps(this);
      Register scratch = temps.Acquire();
      DCHECK(rj != scratch);
      li(scratch, rk);
      xor_(rd, rj, scratch);
    }
  }
}

void MacroAssembler::Nor(Register rd, Register rj, const Operand& rk) {
  if (rk.is_reg()) {
    nor(rd, rj, rk.rm());
  } else {
    // li handles the relocation.
    UseScratchRegisterScope temps(this);
    Register scratch = temps.Acquire();
    DCHECK(rj != scratch);
    li(scratch, rk);
    nor(rd, rj, scratch);
  }
}

void MacroAssembler::Andn(Register rd, Register rj, const Operand& rk) {
  if (rk.is_reg()) {
    andn(rd, rj, rk.rm());
  } else {
    // li handles the relocation.
    UseScratchRegisterScope temps(this);
    Register scratch = temps.Acquire();
    DCHECK(rj != scratch);
    li(scratch, rk);
    andn(rd, rj, scratch);
  }
}

void MacroAssembler::Orn(Register rd, Register rj, const Operand& rk) {
  if (rk.is_reg()) {
    orn(rd, rj, rk.rm());
  } else {
    // li handles the relocation.
    UseScratchRegisterScope temps(this);
    Register scratch = temps.Acquire();
    DCHECK(rj != scratch);
    li(scratch, rk);
    orn(rd, rj, scratch);
  }
}

void MacroAssembler::Neg(Register rj, const Operand& rk) {
  DCHECK(rk.is_reg());
  sub_d(rj, zero_reg, rk.rm());
}

// Performs a bitwise test on rj with mask rk.
// NOTE: When rk is an immediate exceeding uint12 range and forms a contiguous
// bitmask with trailing zeros (mask_ctz > 0), Tst() optimizes using bstrpick_d.
// In this case, the value saved to 'rd' differs from 'And':
// E.g., for rj = 0x30000 and mask rk = 0x30000 (mask_ctz = 16, > uint12):
//   - And(): rd = 0x30000 (bitwise AND value)
//   - Tst(): rd = 0x3     (extracted field value via bstrpick_d)
// Registers or uint12 immediates fall back to And(). In all cases, rd == 0 if
// and only if (rj & rk) == 0, making it safe for conditional branch testing
// (eq/ne).
void MacroAssembler::Tst(Register rd, Register rj, const Operand& rk) {
  if (rk.is_reg() || is_uint12(rk.immediate())) {
    And(rd, rj, rk);
  } else {
    uint64_t mask = rk.immediate();
    uint64_t mask_width = base::bits::CountPopulation(mask);
    uint64_t mask_clz = base::bits::CountLeadingZeros64(mask);
    uint64_t mask_ctz = base::bits::CountTrailingZeros64(mask);
    if ((mask_width != 0) && ((mask_width + mask_clz + mask_ctz) == 64)) {
      bstrpick_d(rd, rj, mask_width + mask_ctz - 1, mask_ctz);
    } else {
      And(rd, rj, rk);
    }
  }
}

void MacroAssembler::Slt(Register rd, Register rj, const Operand& rk) {
  if (rk.is_reg()) {
    slt(rd, rj, rk.rm());
  } else {
    if (is_int12(rk.immediate()) && !MustUseReg(rk.rmode())) {
      slti(rd, rj, static_cast<int32_t>(rk.immediate()));
    } else {
      // li handles the relocation.
      UseScratchRegisterScope temps(this);
      BlockTrampolinePoolScope block_trampoline_pool(this);
      Register scratch = temps.Acquire();
      DCHECK(rj != scratch);
      li(scratch, rk);
      slt(rd, rj, scratch);
    }
  }
}

void MacroAssembler::Sltu(Register rd, Register rj, const Operand& rk) {
  if (rk.is_reg()) {
    sltu(rd, rj, rk.rm());
  } else {
    if (is_int12(rk.immediate()) && !MustUseReg(rk.rmode())) {
      sltui(rd, rj, static_cast<int32_t>(rk.immediate()));
    } else {
      // li handles the relocation.
      UseScratchRegisterScope temps(this);
      BlockTrampolinePoolScope block_trampoline_pool(this);
      Register scratch = temps.Acquire();
      DCHECK(rj != scratch);
      li(scratch, rk);
      sltu(rd, rj, scratch);
    }
  }
}

void MacroAssembler::Sle(Register rd, Register rj, const Operand& rk) {
  if (rk.is_reg()) {
    slt(rd, rk.rm(), rj);
  } else {
    if (rk.immediate() == 0 && !MustUseReg(rk.rmode())) {
      slt(rd, zero_reg, rj);
    } else {
      // li handles the relocation.
      UseScratchRegisterScope temps(this);
      Register scratch = temps.Acquire();
      BlockTrampolinePoolScope block_trampoline_pool(this);
      DCHECK(rj != scratch);
      li(scratch, rk);
      slt(rd, scratch, rj);
    }
  }
  xori(rd, rd, 1);
}

void MacroAssembler::Sleu(Register rd, Register rj, const Operand& rk) {
  if (rk.is_reg()) {
    sltu(rd, rk.rm(), rj);
  } else {
    if (rk.immediate() == 0 && !MustUseReg(rk.rmode())) {
      sltu(rd, zero_reg, rj);
    } else {
      // li handles the relocation.
      UseScratchRegisterScope temps(this);
      Register scratch = temps.Acquire();
      BlockTrampolinePoolScope block_trampoline_pool(this);
      DCHECK(rj != scratch);
      li(scratch, rk);
      sltu(rd, scratch, rj);
    }
  }
  xori(rd, rd, 1);
}

void MacroAssembler::Sge(Register rd, Register rj, const Operand& rk) {
  Slt(rd, rj, rk);
  xori(rd, rd, 1);
}

void MacroAssembler::Sgeu(Register rd, Register rj, const Operand& rk) {
  Sltu(rd, rj, rk);
  xori(rd, rd, 1);
}

void MacroAssembler::Sgt(Register rd, Register rj, const Operand& rk) {
  if (rk.is_reg()) {
    slt(rd, rk.rm(), rj);
  } else {
    if (rk.immediate() == 0 && !MustUseReg(rk.rmode())) {
      slt(rd, zero_reg, rj);
    } else {
      // li handles the relocation.
      UseScratchRegisterScope temps(this);
      Register scratch = temps.Acquire();
      BlockTrampolinePoolScope block_trampoline_pool(this);
      DCHECK(rj != scratch);
      li(scratch, rk);
      slt(rd, scratch, rj);
    }
  }
}

void MacroAssembler::Sgtu(Register rd, Register rj, const Operand& rk) {
  if (rk.is_reg()) {
    sltu(rd, rk.rm(), rj);
  } else {
    if (rk.immediate() == 0 && !MustUseReg(rk.rmode())) {
      sltu(rd, zero_reg, rj);
    } else {
      // li handles the relocation.
      UseScratchRegisterScope temps(this);
      Register scratch = temps.Acquire();
      BlockTrampolinePoolScope block_trampoline_pool(this);
      DCHECK(rj != scratch);
      li(scratch, rk);
      sltu(rd, scratch, rj);
    }
  }
}

void MacroAssembler::Rotr_w(Register rd, Register rj, const Operand& rk) {
  if (rk.is_reg()) {
    rotr_w(rd, rj, rk.rm());
  } else {
    int64_t ror_value = rk.immediate() % 32;
    if (ror_value < 0) {
      ror_value += 32;
    }
    rotri_w(rd, rj, ror_value);
  }
}

void MacroAssembler::Rotr_d(Register rd, Register rj, const Operand& rk) {
  if (rk.is_reg()) {
    rotr_d(rd, rj, rk.rm());
  } else {
    int64_t dror_value = rk.immediate() % 64;
    if (dror_value < 0) dror_value += 64;
    rotri_d(rd, rj, dror_value);
  }
}

void MacroAssembler::Alsl_w(Register rd, Register rj, Register rk, uint8_t sa) {
  DCHECK(sa >= 0 && sa <= 31);
  if (sa == 0) {
    add_w(rd, rj, rk);
  } else if (sa <= 4) {
    alsl_w(rd, rj, rk, sa);
  } else {
    UseScratchRegisterScope temps(this);
    Register tmp = rd == rk ? temps.Acquire() : rd;
    DCHECK(tmp != rk);
    slli_w(tmp, rj, sa);
    add_w(rd, rk, tmp);
  }
}

void MacroAssembler::Alsl_d(Register rd, Register rj, Register rk, uint8_t sa) {
  DCHECK(sa >= 0 && sa <= 63);
  if (sa == 0) {
    add_d(rd, rj, rk);
  } else if (sa <= 4) {
    alsl_d(rd, rj, rk, sa);
  } else {
    UseScratchRegisterScope temps(this);
    Register tmp = rd == rk ? temps.Acquire() : rd;
    DCHECK(tmp != rk);
    slli_d(tmp, rj, sa);
    add_d(rd, rk, tmp);
  }
}

// ------------Pseudo-instructions-------------

// Change endianness
void MacroAssembler::ByteSwap(Register dest, Register src, int operand_size) {
  DCHECK(operand_size == 4 || operand_size == 8);
  if (operand_size == 4) {
    revb_2w(dest, src);
    slli_w(dest, dest, 0);
  } else {
    revb_d(dest, src);
  }
}

void MacroAssembler::Ld_b(Register rd, const MemOperand& rj, int* trap_pc) {
  UseScratchRegisterScope temps(this);
  MemOperand source = rj;
  AdjustBaseAndOffset(&source, temps);
  if (trap_pc != NULL) *trap_pc = pc_offset();
  if (source.hasIndexReg()) {
    ldx_b(rd, source.index(), source.base());
  } else {
    ld_b(rd, source.base(), source.offset());
  }
}

void MacroAssembler::Ld_bu(Register rd, const MemOperand& rj, int* trap_pc) {
  UseScratchRegisterScope temps(this);
  MemOperand source = rj;
  AdjustBaseAndOffset(&source, temps);
  if (trap_pc != NULL) *trap_pc = pc_offset();
  if (source.hasIndexReg()) {
    ldx_bu(rd, source.index(), source.base());
  } else {
    ld_bu(rd, source.base(), source.offset());
  }
}

void MacroAssembler::St_b(Register rd, const MemOperand& rj, int* trap_pc) {
  UseScratchRegisterScope temps(this);
  MemOperand source = rj;
  AdjustBaseAndOffset(&source, temps);
  if (trap_pc != NULL) *trap_pc = pc_offset();
  if (source.hasIndexReg()) {
    stx_b(rd, source.index(), source.base());
  } else {
    st_b(rd, source.base(), source.offset());
  }
}

void MacroAssembler::Ld_h(Register rd, const MemOperand& rj, int* trap_pc) {
  UseScratchRegisterScope temps(this);
  MemOperand source = rj;
  AdjustBaseAndOffset(&source, temps);
  if (trap_pc != NULL) *trap_pc = pc_offset();
  if (source.hasIndexReg()) {
    ldx_h(rd, source.index(), source.base());
  } else {
    ld_h(rd, source.base(), source.offset());
  }
}

void MacroAssembler::Ld_hu(Register rd, const MemOperand& rj, int* trap_pc) {
  UseScratchRegisterScope temps(this);
  MemOperand source = rj;
  AdjustBaseAndOffset(&source, temps);
  if (trap_pc != NULL) *trap_pc = pc_offset();
  if (source.hasIndexReg()) {
    ldx_hu(rd, source.index(), source.base());
  } else {
    ld_hu(rd, source.base(), source.offset());
  }
}

void MacroAssembler::St_h(Register rd, const MemOperand& rj, int* trap_pc) {
  UseScratchRegisterScope temps(this);
  MemOperand source = rj;
  AdjustBaseAndOffset(&source, temps);
  if (trap_pc != NULL) *trap_pc = pc_offset();
  if (source.hasIndexReg()) {
    stx_h(rd, source.index(), source.base());
  } else {
    st_h(rd, source.base(), source.offset());
  }
}

void MacroAssembler::Ld_w(Register rd, const MemOperand& rj, int* trap_pc) {
  MemOperand source = rj;

  if (!(source.hasIndexReg()) && is_int16(source.offset()) &&
      (source.offset() & 0b11) == 0) {
    if (trap_pc != NULL) *trap_pc = pc_offset();
    ldptr_w(rd, source.base(), source.offset());
    return;
  }

  UseScratchRegisterScope temps(this);
  AdjustBaseAndOffset(&source, temps);
  if (trap_pc != NULL) *trap_pc = pc_offset();
  if (source.hasIndexReg()) {
    ldx_w(rd, source.index(), source.base());
  } else {
    ld_w(rd, source.base(), source.offset());
  }
}

void MacroAssembler::Ld_wu(Register rd, const MemOperand& rj, int* trap_pc) {
  UseScratchRegisterScope temps(this);
  MemOperand source = rj;
  AdjustBaseAndOffset(&source, temps);

  if (trap_pc != NULL) *trap_pc = pc_offset();
  if (source.hasIndexReg()) {
    ldx_wu(rd, source.index(), source.base());
  } else {
    ld_wu(rd, source.base(), source.offset());
  }
}

void MacroAssembler::St_w(Register rd, const MemOperand& rj, int* trap_pc) {
  MemOperand source = rj;

  if (!(source.hasIndexReg()) && is_int16(source.offset()) &&
      (source.offset() & 0b11) == 0) {
    if (trap_pc != NULL) *trap_pc = pc_offset();
    stptr_w(rd, source.base(), source.offset());
    return;
  }

  UseScratchRegisterScope temps(this);
  AdjustBaseAndOffset(&source, temps);
  if (trap_pc != NULL) *trap_pc = pc_offset();
  if (source.hasIndexReg()) {
    stx_w(rd, source.index(), source.base());
  } else {
    st_w(rd, source.base(), source.offset());
  }
}

void MacroAssembler::Ld_d(Register rd, const MemOperand& rj, int* trap_pc) {
  MemOperand source = rj;

  if (!(source.hasIndexReg()) && is_int16(source.offset()) &&
      (source.offset() & 0b11) == 0) {
    if (trap_pc != NULL) *trap_pc = pc_offset();
    ldptr_d(rd, source.base(), source.offset());
    return;
  }

  UseScratchRegisterScope temps(this);
  AdjustBaseAndOffset(&source, temps);
  if (trap_pc != NULL) *trap_pc = pc_offset();
  if (source.hasIndexReg()) {
    ldx_d(rd, source.index(), source.base());
  } else {
    ld_d(rd, source.base(), source.offset());
  }
}

void MacroAssembler::St_d(Register rd, const MemOperand& rj, int* trap_pc) {
  MemOperand source = rj;

  if (!(source.hasIndexReg()) && is_int16(source.offset()) &&
      (source.offset() & 0b11) == 0) {
    if (trap_pc != NULL) *trap_pc = pc_offset();
    stptr_d(rd, source.base(), source.offset());
    return;
  }

  UseScratchRegisterScope temps(this);
  AdjustBaseAndOffset(&source, temps);
  if (trap_pc != NULL) *trap_pc = pc_offset();
  if (source.hasIndexReg()) {
    stx_d(rd, source.index(), source.base());
  } else {
    st_d(rd, source.base(), source.offset());
  }
}

void MacroAssembler::Fld_s(FPURegister fd, const MemOperand& src,
                           int* trap_pc) {
  UseScratchRegisterScope temps(this);
  MemOperand tmp = src;
  AdjustBaseAndOffset(&tmp, temps);
  if (trap_pc != NULL) *trap_pc = pc_offset();
  if (tmp.hasIndexReg()) {
    fldx_s(fd, tmp.index(), tmp.base());
  } else {
    fld_s(fd, tmp.base(), tmp.offset());
  }
}

void MacroAssembler::Fst_s(FPURegister fs, const MemOperand& src,
                           int* trap_pc) {
  UseScratchRegisterScope temps(this);
  MemOperand tmp = src;
  AdjustBaseAndOffset(&tmp, temps);
  if (trap_pc != NULL) *trap_pc = pc_offset();
  if (tmp.hasIndexReg()) {
    fstx_s(fs, tmp.index(), tmp.base());
  } else {
    fst_s(fs, tmp.base(), tmp.offset());
  }
}

void MacroAssembler::Fld_d(FPURegister fd, const MemOperand& src,
                           int* trap_pc) {
  UseScratchRegisterScope temps(this);
  MemOperand tmp = src;
  AdjustBaseAndOffset(&tmp, temps);
  if (trap_pc != NULL) *trap_pc = pc_offset();
  if (tmp.hasIndexReg()) {
    fldx_d(fd, tmp.index(), tmp.base());
  } else {
    fld_d(fd, tmp.base(), tmp.offset());
  }
}

void MacroAssembler::Fst_d(FPURegister fs, const MemOperand& src,
                           int* trap_pc) {
  UseScratchRegisterScope temps(this);
  MemOperand tmp = src;
  AdjustBaseAndOffset(&tmp, temps);
  if (trap_pc != NULL) *trap_pc = pc_offset();
  if (tmp.hasIndexReg()) {
    fstx_d(fs, tmp.index(), tmp.base());
  } else {
    fst_d(fs, tmp.base(), tmp.offset());
  }
}

void MacroAssembler::Ll_w(Register rd, const MemOperand& rj, int* trap_pc) {
  DCHECK(!rj.hasIndexReg());
  bool is_one_instruction = is_int14(rj.offset());
  if (is_one_instruction) {
    if (trap_pc != NULL) *trap_pc = pc_offset();
    ll_w(rd, rj.base(), rj.offset());
  } else {
    UseScratchRegisterScope temps(this);
    Register scratch = temps.Acquire();
    li(scratch, rj.offset());
    add_d(scratch, scratch, rj.base());
    if (trap_pc != NULL) *trap_pc = pc_offset();
    ll_w(rd, scratch, 0);
  }
}

void MacroAssembler::Ll_d(Register rd, const MemOperand& rj, int* trap_pc) {
  DCHECK(!rj.hasIndexReg());
  bool is_one_instruction = is_int14(rj.offset());
  if (is_one_instruction) {
    if (trap_pc != NULL) *trap_pc = pc_offset();
    ll_d(rd, rj.base(), rj.offset());
  } else {
    UseScratchRegisterScope temps(this);
    Register scratch = temps.Acquire();
    li(scratch, rj.offset());
    add_d(scratch, scratch, rj.base());
    if (trap_pc != NULL) *trap_pc = pc_offset();
    ll_d(rd, scratch, 0);
  }
}

void MacroAssembler::Sc_w(Register rd, const MemOperand& rj, int* trap_pc) {
  DCHECK(!rj.hasIndexReg());
  bool is_one_instruction = is_int14(rj.offset());
  if (is_one_instruction) {
    if (trap_pc != NULL) *trap_pc = pc_offset();
    sc_w(rd, rj.base(), rj.offset());
  } else {
    UseScratchRegisterScope temps(this);
    Register scratch = temps.Acquire();
    li(scratch, rj.offset());
    add_d(scratch, scratch, rj.base());
    if (trap_pc != NULL) *trap_pc = pc_offset();
    sc_w(rd, scratch, 0);
  }
}

void MacroAssembler::Sc_d(Register rd, const MemOperand& rj, int* trap_pc) {
  DCHECK(!rj.hasIndexReg());
  bool is_one_instruction = is_int14(rj.offset());
  if (is_one_instruction) {
    if (trap_pc != NULL) *trap_pc = pc_offset();
    sc_d(rd, rj.base(), rj.offset());
  } else {
    UseScratchRegisterScope temps(this);
    Register scratch = temps.Acquire();
    li(scratch, rj.offset());
    add_d(scratch, scratch, rj.base());
    if (trap_pc != NULL) *trap_pc = pc_offset();
    sc_d(rd, scratch, 0);
  }
}

void MacroAssembler::Vst(VRegister vd, const MemOperand& vj, int* trap_pc) {
  UseScratchRegisterScope temps(this);
  MemOperand source = vj;
  AdjustBaseAndOffset(&source, temps);
  if (trap_pc != NULL) *trap_pc = pc_offset();
  if (source.hasIndexReg()) {
    vstx(vd, source.index(), source.base());
  } else {
    vst(vd, source.base(), source.offset());
  }
}

void MacroAssembler::Vld(VRegister vd, const MemOperand& vj, int* trap_pc) {
  UseScratchRegisterScope temps(this);
  MemOperand source = vj;
  AdjustBaseAndOffset(&source, temps);
  if (trap_pc != NULL) *trap_pc = pc_offset();
  if (source.hasIndexReg()) {
    vldx(vd, source.index(), source.base());
  } else {
    vld(vd, source.base(), source.offset());
  }
}

void MacroAssembler::Vmove(VRegister dst, VRegister src) {
  if (dst != src) vaddi_bu(dst, src, 0);
}

void MacroAssembler::Vmove(VRegister dst, const int64_t (&vals)[2]) {
  if (const std::optional<int16_t> imm13 = EncodeVldiImmediate(vals)) {
    vldi(dst, *imm13);
    return;
  }
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  li(scratch, Operand(vals[0]));
  vreplgr2vr_d(dst, scratch);
  if (vals[0] != vals[1]) {
    li(scratch, Operand(vals[1]));
    vinsgr2vr_d(dst, scratch, 1);
  }
}

void MacroAssembler::AdjustBaseAndOffsetVldrepl(
    MemOperand* src, LSXSize sz, UseScratchRegisterScope& temps) {
  bool fit = false;
  if (!src->hasIndexReg()) {
    int32_t offset = src->offset();
    switch (sz) {
      case LSX_B:
        fit = is_int12(offset);
        break;
      case LSX_H:
        fit = offset % 2 == 0 && is_int11(offset / 2);
        break;
      case LSX_W:
        fit = offset % 4 == 0 && is_int10(offset / 4);
        break;
      case LSX_D:
        fit = offset % 8 == 0 && is_int9(offset / 8);
        break;
      default:
        UNREACHABLE();
    }
  }
  if (fit) return;

  Register scratch = temps.Acquire();
  if (src->hasIndexReg()) {
    Add_d(scratch, src->base(), src->index());
    if (src->offset() != 0) {
      Add_d(scratch, scratch, Operand(src->offset()));
    }
  } else {
    Add_d(scratch, src->base(), Operand(src->offset()));
  }
  *src = MemOperand(scratch, 0);
}

void MacroAssembler::Vldrepl_b(VRegister vd, const MemOperand& src,
                               int* trap_pc) {
  UseScratchRegisterScope temps(this);
  BlockTrampolinePoolScope block_trampoline_pool(this);
  MemOperand source = src;
  AdjustBaseAndOffsetVldrepl(&source, LSX_B, temps);
  if (trap_pc != NULL) *trap_pc = pc_offset();
  vldrepl_b(vd, source.base(), source.offset());
}

void MacroAssembler::Vldrepl_h(VRegister vd, const MemOperand& src,
                               int* trap_pc) {
  UseScratchRegisterScope temps(this);
  BlockTrampolinePoolScope block_trampoline_pool(this);
  MemOperand source = src;
  AdjustBaseAndOffsetVldrepl(&source, LSX_H, temps);
  if (trap_pc != NULL) *trap_pc = pc_offset();
  vldrepl_h(vd, source.base(), source.offset());
}

void MacroAssembler::Vldrepl_w(VRegister vd, const MemOperand& src,
                               int* trap_pc) {
  UseScratchRegisterScope temps(this);
  BlockTrampolinePoolScope block_trampoline_pool(this);
  MemOperand source = src;
  AdjustBaseAndOffsetVldrepl(&source, LSX_W, temps);
  if (trap_pc != NULL) *trap_pc = pc_offset();
  vldrepl_w(vd, source.base(), source.offset());
}

void MacroAssembler::Vldrepl_d(VRegister vd, const MemOperand& src,
                               int* trap_pc) {
  UseScratchRegisterScope temps(this);
  BlockTrampolinePoolScope block_trampoline_pool(this);
  MemOperand source = src;
  AdjustBaseAndOffsetVldrepl(&source, LSX_D, temps);
  if (trap_pc != NULL) *trap_pc = pc_offset();
  vldrepl_d(vd, source.base(), source.offset());
}

void MacroAssembler::AdjustBaseAndOffsetVstelm(MemOperand* dst, LSXSize sz,
                                               UseScratchRegisterScope& temps) {
  bool fit = false;
  if (!dst->hasIndexReg()) {
    int32_t offset = dst->offset();
    switch (sz) {
      case LSX_B:
        fit = is_int8(offset);
        break;
      case LSX_H:
        fit = offset % 2 == 0 && is_int8(offset / 2);
        break;
      case LSX_W:
        fit = offset % 4 == 0 && is_int8(offset / 4);
        break;
      case LSX_D:
        fit = offset % 8 == 0 && is_int8(offset / 8);
        break;
      default:
        UNREACHABLE();
    }
  }
  if (fit) return;

  Register scratch = temps.Acquire();
  if (dst->hasIndexReg()) {
    Add_d(scratch, dst->base(), dst->index());
    if (dst->offset() != 0) {
      Add_d(scratch, scratch, Operand(dst->offset()));
    }
  } else {
    Add_d(scratch, dst->base(), Operand(dst->offset()));
  }
  *dst = MemOperand(scratch, 0);
}

void MacroAssembler::Vstelm_b(VRegister vd, const MemOperand& dst,
                              uint8_t laneidx, int* trap_pc) {
  UseScratchRegisterScope temps(this);
  BlockTrampolinePoolScope block_trampoline_pool(this);
  MemOperand source = dst;
  AdjustBaseAndOffsetVstelm(&source, LSX_B, temps);
  if (trap_pc != NULL) *trap_pc = pc_offset();
  vstelm_b(vd, source.base(), source.offset(), laneidx);
}

void MacroAssembler::Vstelm_h(VRegister vd, const MemOperand& dst,
                              uint8_t laneidx, int* trap_pc) {
  UseScratchRegisterScope temps(this);
  BlockTrampolinePoolScope block_trampoline_pool(this);
  MemOperand source = dst;
  AdjustBaseAndOffsetVstelm(&source, LSX_H, temps);
  if (trap_pc != NULL) *trap_pc = pc_offset();
  vstelm_h(vd, source.base(), source.offset(), laneidx);
}

void MacroAssembler::Vstelm_w(VRegister vd, const MemOperand& dst,
                              uint8_t laneidx, int* trap_pc) {
  UseScratchRegisterScope temps(this);
  BlockTrampolinePoolScope block_trampoline_pool(this);
  MemOperand source = dst;
  AdjustBaseAndOffsetVstelm(&source, LSX_W, temps);
  if (trap_pc != NULL) *trap_pc = pc_offset();
  vstelm_w(vd, source.base(), source.offset(), laneidx);
}

void MacroAssembler::Vstelm_d(VRegister vd, const MemOperand& dst,
                              uint8_t laneidx, int* trap_pc) {
  UseScratchRegisterScope temps(this);
  BlockTrampolinePoolScope block_trampoline_pool(this);
  MemOperand source = dst;
  AdjustBaseAndOffsetVstelm(&source, LSX_D, temps);
  if (trap_pc != NULL) *trap_pc = pc_offset();
  vstelm_d(vd, source.base(), source.offset(), laneidx);
}

void MacroAssembler::LoadSplat(LSXSize sz, VRegister dst, MemOperand src,
                               int* trap_pc) {
  switch (sz) {
    case LSX_B:
      Vldrepl_b(dst, src, trap_pc);
      break;
    case LSX_H:
      Vldrepl_h(dst, src, trap_pc);
      break;
    case LSX_W:
      Vldrepl_w(dst, src, trap_pc);
      break;
    case LSX_D:
      Vldrepl_d(dst, src, trap_pc);
      break;
    default:
      UNREACHABLE();
  }
}

void MacroAssembler::li(Register dst, Handle<HeapObject> value,
                        RelocInfo::Mode rmode, LiFlags mode) {
  // TODO(jgruber,v8:8887): Also consider a root-relative load when generating
  // non-isolate-independent code. In many cases it might be cheaper than
  // embedding the relocatable value.
  if (root_array_available_ && options().isolate_independent_code) {
    IndirectLoadConstant(dst, value);
    return;
  }
  if (rmode == RelocInfo::COMPRESSED_EMBEDDED_OBJECT) {
    li(dst, Operand(value, rmode), mode);
  } else {
    li(dst, Operand(value), mode);
  }
}

void MacroAssembler::li(Register dst, ExternalReference reference,
                        LiFlags mode) {
  if (root_array_available()) {
    if (reference.IsIsolateFieldId()) {
      Add_d(dst, kRootRegister, Operand(reference.offset_from_root_register()));
      return;
    }
    if (options().isolate_independent_code) {
      IndirectLoadExternalReference(dst, reference);
      return;
    }
  }

  // External references should not get created with IDs if
  // `!root_array_available()`.
  CHECK(!reference.IsIsolateFieldId());
  li(dst, Operand(reference), mode);
}

static inline int InstrCountForLiLower32Bit(int64_t value) {
  if (is_int12(static_cast<int32_t>(value)) ||
      is_uint12(static_cast<int32_t>(value)) || !(value & kImm12Mask)) {
    return 1;
  } else {
    return 2;
  }
}

void MacroAssembler::LiLower32BitHelper(Register rd, Operand j) {
  if (is_int12(static_cast<int32_t>(j.immediate()))) {
    addi_d(rd, zero_reg, j.immediate());
  } else if (is_uint12(static_cast<int32_t>(j.immediate()))) {
    ori(rd, zero_reg, j.immediate() & kImm12Mask);
  } else {
    lu12i_w(rd, j.immediate() >> 12 & 0xfffff);
    if (j.immediate() & kImm12Mask) {
      ori(rd, rd, j.immediate() & kImm12Mask);
    }
  }
}

int MacroAssembler::InstrCountForLi64Bit(int64_t value) {
  if (is_int32(value)) {
    return InstrCountForLiLower32Bit(value);
  } else if (is_int52(value)) {
    return InstrCountForLiLower32Bit(value) + 1;
  } else if ((value & 0xffffffffL) == 0) {
    // 32 LSBs (Least Significant Bits) all set to zero.
    uint8_t tzc = base::bits::CountTrailingZeros32(value >> 32);
    if (tzc >= 20) {
      return 1;
    } else if (is_int20(value >> (tzc + 32))) {
      return 2;
    } else {
      return 3;
    }
  } else {
    int64_t imm21 = (value >> 31) & 0x1fffffL;
    if (imm21 != 0x1fffffL && imm21 != 0) {
      return InstrCountForLiLower32Bit(value) + 2;
    } else {
      return InstrCountForLiLower32Bit(value) + 1;
    }
  }
  UNREACHABLE();
  return INT_MAX;
}

// All changes to if...else conditions here must be added to
// InstrCountForLi64Bit as well.
void MacroAssembler::li_optimized(Register rd, Operand j, LiFlags mode) {
  DCHECK(!j.is_reg());
  DCHECK(!MustUseReg(j.rmode()));
  DCHECK(mode == OPTIMIZE_SIZE);
  int64_t imm = j.immediate();
  BlockTrampolinePoolScope block_trampoline_pool(this);
  // Normal load of an immediate value which does not need Relocation Info.
  if (is_int32(imm)) {
    LiLower32BitHelper(rd, j);
  } else if (is_int52(imm)) {
    LiLower32BitHelper(rd, j);
    lu32i_d(rd, imm >> 32 & 0xfffff);
  } else if ((imm & 0xffffffffL) == 0) {
    // 32 LSBs (Least Significant Bits) all set to zero.
    uint8_t tzc = base::bits::CountTrailingZeros32(imm >> 32);
    if (tzc >= 20) {
      lu52i_d(rd, zero_reg, imm >> 52 & kImm12Mask);
    } else if (is_int20(imm >> (tzc + 32))) {
      lu12i_w(rd, imm >> (tzc + 32));
      slli_d(rd, rd, tzc + 20);
    } else {
      xor_(rd, rd, rd);
      lu32i_d(rd, imm >> 32 & 0xfffff);
      lu52i_d(rd, rd, imm >> 52 & kImm12Mask);
    }
  } else {
    int64_t imm21 = (imm >> 31) & 0x1fffffL;
    LiLower32BitHelper(rd, j);
    if (imm21 != 0x1fffffL && imm21 != 0) lu32i_d(rd, imm >> 32 & 0xfffff);
    lu52i_d(rd, rd, imm >> 52 & kImm12Mask);
  }
}

void MacroAssembler::li(Register rd, Operand j, LiFlags mode) {
  DCHECK(!j.is_reg());
  BlockTrampolinePoolScope block_trampoline_pool(this);
  if (!MustUseReg(j.rmode()) && mode == OPTIMIZE_SIZE) {
    li_optimized(rd, j, mode);
  } else if (RelocInfo::IsCompressedEmbeddedObject(j.rmode())) {
    Handle<HeapObject> handle(reinterpret_cast<Address*>(j.immediate()));
    uint32_t immediate = AddEmbeddedObject(handle);
    RecordRelocInfo(j.rmode(), immediate);
    lu12i_w(rd, immediate >> 12 & 0xfffff);
    ori(rd, rd, immediate & kImm12Mask);
  } else if (MustUseReg(j.rmode())) {
    int64_t immediate;
    if (j.IsHeapNumberRequest()) {
      RequestHeapNumber(j.heap_number_request());
      immediate = 0;
    } else if (RelocInfo::IsFullEmbeddedObject(j.rmode())) {
      Handle<HeapObject> handle(reinterpret_cast<Address*>(j.immediate()));
      immediate = AddEmbeddedObject(handle);
    } else {
      immediate = j.immediate();
    }

    RecordRelocInfo(j.rmode(), immediate);
    lu12i_w(rd, immediate >> 12 & 0xfffff);
    ori(rd, rd, immediate & kImm12Mask);
    if (RelocInfo::IsWasmCanonicalSigId(j.rmode()) ||
        RelocInfo::IsWasmCodePointerTableEntry(j.rmode()) ||
        RelocInfo::IsJSDispatchHandle(j.rmode())) {
      // These reloc data are 32-bit values.
      DCHECK(is_int32(immediate) || is_uint32(immediate));
      return;
    }
    lu32i_d(rd, immediate >> 32 & 0xfffff);
  } else if (mode == ADDRESS_LOAD) {
    // We always need the same number of instructions as we may need to patch
    // this code to load another value which may need all 3 instructions.
    lu12i_w(rd, j.immediate() >> 12 & 0xfffff);
    ori(rd, rd, j.immediate() & kImm12Mask);
    lu32i_d(rd, j.immediate() >> 32 & 0xfffff);
  } else {  // mode == CONSTANT_SIZE - always emit the same instruction
            // sequence.
    lu12i_w(rd, j.immediate() >> 12 & 0xfffff);
    ori(rd, rd, j.immediate() & kImm12Mask);
    lu32i_d(rd, j.immediate() >> 32 & 0xfffff);
    lu52i_d(rd, rd, j.immediate() >> 52 & kImm12Mask);
  }
}

void MacroAssembler::LoadIsolateField(Register dst, IsolateFieldId id) {
  li(dst, ExternalReference::Create(id));
}

void MacroAssembler::MultiPush(RegList regs) {
  int16_t num_to_push = regs.Count();
  int16_t stack_offset = num_to_push * kSystemPointerSize;

  Sub_d(sp, sp, Operand(stack_offset));
  for (int16_t i = kNumRegisters - 1; i >= 0; i--) {
    if ((regs.bits() & (1 << i)) != 0) {
      stack_offset -= kSystemPointerSize;
      St_d(ToRegister(i), MemOperand(sp, stack_offset));
    }
  }
}

void MacroAssembler::MultiPush(RegList regs1, RegList regs2) {
  DCHECK((regs1 & regs2).is_empty());
  int16_t num_to_push = regs1.Count() + regs2.Count();
  int16_t stack_offset = num_to_push * kSystemPointerSize;

  Sub_d(sp, sp, Operand(stack_offset));
  for (int16_t i = kNumRegisters - 1; i >= 0; i--) {
    if ((regs1.bits() & (1 << i)) != 0) {
      stack_offset -= kSystemPointerSize;
      St_d(ToRegister(i), MemOperand(sp, stack_offset));
    }
  }
  for (int16_t i = kNumRegisters - 1; i >= 0; i--) {
    if ((regs2.bits() & (1 << i)) != 0) {
      stack_offset -= kSystemPointerSize;
      St_d(ToRegister(i), MemOperand(sp, stack_offset));
    }
  }
}

void MacroAssembler::MultiPush(RegList regs1, RegList regs2, RegList regs3) {
  DCHECK((regs1 & regs2).is_empty());
  DCHECK((regs1 & regs3).is_empty());
  DCHECK((regs2 & regs3).is_empty());
  int16_t num_to_push = regs1.Count() + regs2.Count() + regs3.Count();
  int16_t stack_offset = num_to_push * kSystemPointerSize;

  Sub_d(sp, sp, Operand(stack_offset));
  for (int16_t i = kNumRegisters - 1; i >= 0; i--) {
    if ((regs1.bits() & (1 << i)) != 0) {
      stack_offset -= kSystemPointerSize;
      St_d(ToRegister(i), MemOperand(sp, stack_offset));
    }
  }
  for (int16_t i = kNumRegisters - 1; i >= 0; i--) {
    if ((regs2.bits() & (1 << i)) != 0) {
      stack_offset -= kSystemPointerSize;
      St_d(ToRegister(i), MemOperand(sp, stack_offset));
    }
  }
  for (int16_t i = kNumRegisters - 1; i >= 0; i--) {
    if ((regs3.bits() & (1 << i)) != 0) {
      stack_offset -= kSystemPointerSize;
      St_d(ToRegister(i), MemOperand(sp, stack_offset));
    }
  }
}

void MacroAssembler::MultiPop(RegList regs) {
  int16_t stack_offset = 0;

  for (int16_t i = 0; i < kNumRegisters; i++) {
    if ((regs.bits() & (1 << i)) != 0) {
      Ld_d(ToRegister(i), MemOperand(sp, stack_offset));
      stack_offset += kSystemPointerSize;
    }
  }
  addi_d(sp, sp, stack_offset);
}

void MacroAssembler::MultiPop(RegList regs1, RegList regs2) {
  DCHECK((regs1 & regs2).is_empty());
  int16_t stack_offset = 0;

  for (int16_t i = 0; i < kNumRegisters; i++) {
    if ((regs2.bits() & (1 << i)) != 0) {
      Ld_d(ToRegister(i), MemOperand(sp, stack_offset));
      stack_offset += kSystemPointerSize;
    }
  }
  for (int16_t i = 0; i < kNumRegisters; i++) {
    if ((regs1.bits() & (1 << i)) != 0) {
      Ld_d(ToRegister(i), MemOperand(sp, stack_offset));
      stack_offset += kSystemPointerSize;
    }
  }
  addi_d(sp, sp, stack_offset);
}

void MacroAssembler::MultiPop(RegList regs1, RegList regs2, RegList regs3) {
  DCHECK((regs1 & regs2).is_empty());
  DCHECK((regs1 & regs3).is_empty());
  DCHECK((regs2 & regs3).is_empty());
  int16_t stack_offset = 0;

  for (int16_t i = 0; i < kNumRegisters; i++) {
    if ((regs3.bits() & (1 << i)) != 0) {
      Ld_d(ToRegister(i), MemOperand(sp, stack_offset));
      stack_offset += kSystemPointerSize;
    }
  }
  for (int16_t i = 0; i < kNumRegisters; i++) {
    if ((regs2.bits() & (1 << i)) != 0) {
      Ld_d(ToRegister(i), MemOperand(sp, stack_offset));
      stack_offset += kSystemPointerSize;
    }
  }
  for (int16_t i = 0; i < kNumRegisters; i++) {
    if ((regs1.bits() & (1 << i)) != 0) {
      Ld_d(ToRegister(i), MemOperand(sp, stack_offset));
      stack_offset += kSystemPointerSize;
    }
  }
  addi_d(sp, sp, stack_offset);
}

void MacroAssembler::MultiPushFPU(DoubleRegList regs) {
  int16_t num_to_push = regs.Count();
  int16_t stack_offset = num_to_push * kDoubleSize;

  Sub_d(sp, sp, Operand(stack_offset));
  for (int16_t i = kNumRegisters - 1; i >= 0; i--) {
    if ((regs.bits() & (1 << i)) != 0) {
      stack_offset -= kDoubleSize;
      Fst_d(FPURegister::from_code(i), MemOperand(sp, stack_offset));
    }
  }
}

void MacroAssembler::MultiPopFPU(DoubleRegList regs) {
  int16_t stack_offset = 0;

  for (int16_t i = 0; i < kNumRegisters; i++) {
    if ((regs.bits() & (1 << i)) != 0) {
      Fld_d(FPURegister::from_code(i), MemOperand(sp, stack_offset));
      stack_offset += kDoubleSize;
    }
  }
  addi_d(sp, sp, stack_offset);
}

void MacroAssembler::MultiPushLSX(DoubleRegList regs) {
  int16_t num_to_push = regs.Count();
  int16_t stack_offset = num_to_push * kSimd128Size;

  Sub_d(sp, sp, Operand(stack_offset));
  for (int16_t i = kNumRegisters - 1; i >= 0; i--) {
    if ((regs.bits() & (1 << i)) != 0) {
      stack_offset -= kSimd128Size;
      Vst(VRegister::from_code(i), MemOperand(sp, stack_offset));
    }
  }
}

void MacroAssembler::MultiPopLSX(DoubleRegList regs) {
  int16_t stack_offset = 0;

  for (int16_t i = 0; i < kNumRegisters; i++) {
    if ((regs.bits() & (1 << i)) != 0) {
      Vld(VRegister::from_code(i), MemOperand(sp, stack_offset));
      stack_offset += kSimd128Size;
    }
  }
  addi_d(sp, sp, stack_offset);
}

// This function stores the 64-bit scalar data into the lower half of the
// stack slot and steps the stack pointer by a "wide stride" of 16 bytes
// per register, leaving the remaining 64 bits of each slot uninitialized.
void MacroAssembler::MultiPushFPUWideStride(DoubleRegList regs) {
  int16_t num_to_push = regs.Count();
  int16_t stack_offset = num_to_push * kSimd128Size;

  Sub_d(sp, sp, Operand(stack_offset));
  for (int16_t i = kNumRegisters - 1; i >= 0; i--) {
    if ((regs.bits() & (1 << i)) != 0) {
      stack_offset -= kSimd128Size;
      Fst_d(FPURegister::from_code(i), MemOperand(sp, stack_offset));
    }
  }
}

void MacroAssembler::MultiPopFPUWideStride(DoubleRegList regs) {
  int16_t stack_offset = 0;

  for (int16_t i = 0; i < kNumRegisters; i++) {
    if ((regs.bits() & (1 << i)) != 0) {
      Fld_d(FPURegister::from_code(i), MemOperand(sp, stack_offset));
      stack_offset += kSimd128Size;
    }
  }
  Add_d(sp, sp, Operand(stack_offset));
}

void MacroAssembler::MultiPushFPUOrLSX(DoubleRegList regs, bool need_align) {
#if V8_ENABLE_SIMD128
  bool generating_builtins =
      isolate() && isolate()->IsGeneratingEmbeddedBuiltins();
  if (generating_builtins) {
    // Check if machine has simd enabled, if so push vector registers. If not
    // then only push double registers.
    Label no_simd, done;
    UseScratchRegisterScope temps(this);
    Register scratch = temps.Acquire();

    li(scratch, ExternalReference::supports_simd_128_address());
    // If != 0 then simd is available.
    Ld_bu(scratch, MemOperand(scratch, 0));
    Branch(&no_simd, eq, scratch, Operand(zero_reg));

    // Save vector registers.
    {
      CpuFeatureScope lsx_scope(
          this, LSX, CpuFeatureScope::CheckPolicy::kDontCheckSupported);
      MultiPushLSX(regs);
    }
    Branch(&done);

    bind(&no_simd);
    MultiPushFPU(regs);
    if (need_align) Sub_d(sp, sp, regs.Count() * kDoubleSize);

    bind(&done);
  } else {
    if (CpuFeatures::SupportsSimd128()) {
      MultiPushLSX(regs);
    } else {
      MultiPushFPU(regs);
      if (need_align) Sub_d(sp, sp, regs.Count() * kDoubleSize);
    }
  }
#else
  MultiPushFPU(regs);
  if (need_align) Sub_d(sp, sp, regs.Count() * kDoubleSize);
#endif
}

void MacroAssembler::MultiPopFPUOrLSX(DoubleRegList regs, bool need_align) {
#if V8_ENABLE_SIMD128
  bool generating_builtins =
      isolate() && isolate()->IsGeneratingEmbeddedBuiltins();
  if (generating_builtins) {
    // Check if machine has simd enabled, if so pop vector registers. If not
    // then only pop double registers.
    Label no_simd, done;
    UseScratchRegisterScope temps(this);
    Register scratch = temps.Acquire();

    li(scratch, ExternalReference::supports_simd_128_address());
    // If != 0 then simd is available.
    Ld_bu(scratch, MemOperand(scratch, 0));
    Branch(&no_simd, eq, scratch, Operand(zero_reg));

    // Restore vector registers.
    {
      CpuFeatureScope lsx_scope(
          this, LSX, CpuFeatureScope::CheckPolicy::kDontCheckSupported);
      MultiPopLSX(regs);
    }
    Branch(&done);

    bind(&no_simd);
    if (need_align) Add_d(sp, sp, regs.Count() * kDoubleSize);
    MultiPopFPU(regs);

    bind(&done);
  } else {
    if (CpuFeatures::SupportsSimd128()) {
      MultiPopLSX(regs);
    } else {
      if (need_align) Add_d(sp, sp, regs.Count() * kDoubleSize);
      MultiPopFPU(regs);
    }
  }
#else
  if (need_align) Add_d(sp, sp, regs.Count() * kDoubleSize);
  MultiPopFPU(regs);
#endif
}

void MacroAssembler::Bstrpick_w(Register rk, Register rj, uint16_t msbw,
                                uint16_t lsbw) {
  DCHECK_LT(lsbw, msbw);
  DCHECK_LT(lsbw, 32);
  DCHECK_LT(msbw, 32);
  bstrpick_w(rk, rj, msbw, lsbw);
}

void MacroAssembler::Bstrpick_d(Register rk, Register rj, uint16_t msbw,
                                uint16_t lsbw) {
  DCHECK_LE(lsbw, msbw);
  DCHECK_LT(lsbw, 64);
  DCHECK_LT(msbw, 64);
  bstrpick_d(rk, rj, msbw, lsbw);
}

void MacroAssembler::Neg_s(FPURegister fd, FPURegister fj) { fneg_s(fd, fj); }

void MacroAssembler::Neg_d(FPURegister fd, FPURegister fj) { fneg_d(fd, fj); }

void MacroAssembler::Ffint_d_uw(FPURegister fd, FPURegister fj) {
  BlockTrampolinePoolScope block_trampoline_pool(this);
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  movfr2gr_s(scratch, fj);
  Ffint_d_uw(fd, scratch);
}

void MacroAssembler::Ffint_d_uw(FPURegister fd, Register rj) {
  BlockTrampolinePoolScope block_trampoline_pool(this);
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  DCHECK(rj != scratch);

  Bstrpick_d(scratch, rj, 31, 0);
  movgr2fr_d(fd, scratch);
  ffint_d_l(fd, fd);
}

void MacroAssembler::Ffint_d_ul(FPURegister fd, FPURegister fj) {
  BlockTrampolinePoolScope block_trampoline_pool(this);
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  movfr2gr_d(scratch, fj);
  Ffint_d_ul(fd, scratch);
}

void MacroAssembler::Ffint_d_ul(FPURegister fd, Register rj) {
  BlockTrampolinePoolScope block_trampoline_pool(this);
  UseScratchRegisterScope temps(this);
  Register scratch1 = temps.Acquire();
  DCHECK(rj != scratch1);

  Label msb_clear, conversion_done;

  Branch(&msb_clear, ge, rj, Operand(zero_reg));

  // Rj >= 2^63
  {
    Register scratch2 = temps.Acquire();
    andi(scratch1, rj, 1);
    srli_d(scratch2, rj, 1);
    or_(scratch1, scratch1, scratch2);
  }
  movgr2fr_d(fd, scratch1);
  ffint_d_l(fd, fd);
  fadd_d(fd, fd, fd);
  Branch(&conversion_done);

  bind(&msb_clear);
  // Rs < 2^63, we can do simple conversion.
  movgr2fr_d(fd, rj);
  ffint_d_l(fd, fd);

  bind(&conversion_done);
}

void MacroAssembler::Ffint_s_uw(FPURegister fd, FPURegister fj) {
  BlockTrampolinePoolScope block_trampoline_pool(this);
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  movfr2gr_d(scratch, fj);
  Ffint_s_uw(fd, scratch);
}

void MacroAssembler::Ffint_s_uw(FPURegister fd, Register rj) {
  BlockTrampolinePoolScope block_trampoline_pool(this);
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  DCHECK(rj != scratch);

  bstrpick_d(scratch, rj, 31, 0);
  movgr2fr_d(fd, scratch);
  ffint_s_l(fd, fd);
}

void MacroAssembler::Ffint_s_ul(FPURegister fd, FPURegister fj) {
  BlockTrampolinePoolScope block_trampoline_pool(this);
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  movfr2gr_d(scratch, fj);
  Ffint_s_ul(fd, scratch);
}

void MacroAssembler::Ffint_s_ul(FPURegister fd, Register rj) {
  BlockTrampolinePoolScope block_trampoline_pool(this);
  UseScratchRegisterScope temps(this);
  Register scratch1 = temps.Acquire();
  DCHECK(rj != scratch1);

  Label positive, conversion_done;

  Branch(&positive, ge, rj, Operand(zero_reg));

  // Rs >= 2^31.
  {
    Register scratch2 = temps.Acquire();
    andi(scratch1, rj, 1);
    srli_d(scratch2, rj, 1);
    or_(scratch1, scratch1, scratch2);
  }
  movgr2fr_d(fd, scratch1);
  ffint_s_l(fd, fd);
  fadd_s(fd, fd, fd);
  Branch(&conversion_done);

  bind(&positive);
  // Rs < 2^31, we can do simple conversion.
  movgr2fr_d(fd, rj);
  ffint_s_l(fd, fd);

  bind(&conversion_done);
}

void MacroAssembler::Ftintrne_l_d(FPURegister fd, FPURegister fj) {
  ftintrne_l_d(fd, fj);
}

void MacroAssembler::Ftintrm_l_d(FPURegister fd, FPURegister fj) {
  ftintrm_l_d(fd, fj);
}

void MacroAssembler::Ftintrp_l_d(FPURegister fd, FPURegister fj) {
  ftintrp_l_d(fd, fj);
}

void MacroAssembler::Ftintrz_l_d(FPURegister fd, FPURegister fj) {
  ftintrz_l_d(fd, fj);
}

void MacroAssembler::Ftintrz_l_ud(FPURegister fd, FPURegister fj,
                                  FPURegister scratch) {
  fabs_d(scratch, fj);
  ftintrz_l_d(fd, scratch);
}

void MacroAssembler::Ftintrz_uw_d(FPURegister fd, FPURegister fj,
                                  FPURegister scratch) {
  UseScratchRegisterScope temps(this);
  Register scratch2 = temps.Acquire();
  Ftintrz_uw_d(scratch2, fj, scratch);
  movgr2fr_w(fd, scratch2);
}

void MacroAssembler::Ftintrz_uw_s(FPURegister fd, FPURegister fj,
                                  FPURegister scratch) {
  UseScratchRegisterScope temps(this);
  Register scratch2 = temps.Acquire();
  Ftintrz_uw_s(scratch2, fj, scratch);
  movgr2fr_w(fd, scratch2);
}

void MacroAssembler::Ftintrz_ul_d(FPURegister fd, FPURegister fj,
                                  FPURegister scratch, Register result) {
  UseScratchRegisterScope temps(this);
  Register scratch2 = temps.Acquire();
  Ftintrz_ul_d(scratch2, fj, scratch, result);
  movgr2fr_d(fd, scratch2);
}

void MacroAssembler::Ftintrz_ul_s(FPURegister fd, FPURegister fj,
                                  FPURegister scratch, Register result) {
  UseScratchRegisterScope temps(this);
  Register scratch2 = temps.Acquire();
  Ftintrz_ul_s(scratch2, fj, scratch, result);
  movgr2fr_d(fd, scratch2);
}

void MacroAssembler::Ftintrz_w_d(FPURegister fd, FPURegister fj) {
  ftintrz_w_d(fd, fj);
}

void MacroAssembler::Ftintrne_w_d(FPURegister fd, FPURegister fj) {
  ftintrne_w_d(fd, fj);
}

void MacroAssembler::Ftintrm_w_d(FPURegister fd, FPURegister fj) {
  ftintrm_w_d(fd, fj);
}

void MacroAssembler::Ftintrp_w_d(FPURegister fd, FPURegister fj) {
  ftintrp_w_d(fd, fj);
}

void MacroAssembler::Ftintrz_uw_d(Register rd, FPURegister fj,
                                  FPURegister scratch) {
  DCHECK(fj != scratch);

  {
    // Load 2^32 into scratch as its float representation.
    UseScratchRegisterScope temps(this);
    Register scratch1 = temps.Acquire();
    li(scratch1, 0x41F0000000000000);
    movgr2fr_d(scratch, scratch1);
  }
  // Test if scratch > fd.
  // If fd < 2^32 we can convert it normally.
  Label simple_convert;
  CompareF64(fj, scratch, CULT);
  BranchTrueShortF(&simple_convert);

  // If fd > 2^32, the result should be UINT_32_MAX;
  Add_w(rd, zero_reg, -1);

  Label done;
  Branch(&done);
  // Simple conversion.
  bind(&simple_convert);
  // Double -> Int64 -> Uint32;
  ftintrz_l_d(scratch, fj);
  movfr2gr_s(rd, scratch);

  bind(&done);
}

void MacroAssembler::Ftintrz_uw_s(Register rd, FPURegister fj,
                                  FPURegister scratch) {
  DCHECK(fj != scratch);
  {
    // Load 2^32 into scratch as its float representation.
    UseScratchRegisterScope temps(this);
    Register scratch1 = temps.Acquire();
    li(scratch1, 0x4F800000);
    movgr2fr_w(scratch, scratch1);
  }
  // Test if scratch > fs.
  // If fs < 2^32 we can convert it normally.
  Label simple_convert;
  CompareF32(fj, scratch, CULT);
  BranchTrueShortF(&simple_convert);

  // If fd > 2^32, the result should be UINT_32_MAX;
  Add_w(rd, zero_reg, -1);

  Label done;
  Branch(&done);
  // Simple conversion.
  bind(&simple_convert);
  // Float -> Int64 -> Uint32;
  ftintrz_l_s(scratch, fj);
  movfr2gr_s(rd, scratch);

  bind(&done);
}

void MacroAssembler::Ftintrz_ul_d(Register rd, FPURegister fj,
                                  FPURegister scratch, Register result) {
  UseScratchRegisterScope temps(this);
  Register scratch1 = temps.Acquire();
  DCHECK(fj != scratch);
  DCHECK(result.is_valid() ? !AreAliased(rd, result, scratch1)
                           : !AreAliased(rd, scratch1));

  Label simple_convert, done, fail;
  if (result.is_valid()) {
    mov(result, zero_reg);
    Move(scratch, -1.0);
    // If fd =< -1 or unordered, then the conversion fails.
    CompareF64(fj, scratch, CULE);
    BranchTrueShortF(&fail);
  }

  // Load 2^63 into scratch as its double representation.
  li(scratch1, 0x43E0000000000000);
  movgr2fr_d(scratch, scratch1);

  // Test if scratch > fs.
  // If fs < 2^63 or unordered we can convert it normally.
  CompareF64(fj, scratch, CULT);
  BranchTrueShortF(&simple_convert);

  // First we subtract 2^63 from fs, then trunc it to rd
  // and add 2^63 to rd.
  fsub_d(scratch, fj, scratch);
  ftintrz_l_d(scratch, scratch);
  movfr2gr_d(rd, scratch);
  Or(rd, rd, Operand(1UL << 63));
  Branch(&done);

  // Simple conversion.
  bind(&simple_convert);
  ftintrz_l_d(scratch, fj);
  movfr2gr_d(rd, scratch);

  bind(&done);
  if (result.is_valid()) {
    // Conversion is failed if the result is negative.
    addi_d(scratch1, zero_reg, -1);
    srli_d(scratch1, scratch1, 1);  // Load 2^62.
    movfr2gr_d(result, scratch);
    xor_(result, result, scratch1);
    Slt(result, zero_reg, result);
  }

  bind(&fail);
}

void MacroAssembler::Ftintrz_ul_s(Register rd, FPURegister fj,
                                  FPURegister scratch, Register result) {
  DCHECK(fj != scratch);
  DCHECK(result.is_valid() ? !AreAliased(rd, result, t7) : !AreAliased(rd, t7));

  Label simple_convert, done, fail;
  if (result.is_valid()) {
    mov(result, zero_reg);
    Move(scratch, -1.0f);
    // If fd =< -1 or unordered, then the conversion fails.
    CompareF32(fj, scratch, CULE);
    BranchTrueShortF(&fail);
  }

  {
    // Load 2^63 into scratch as its float representation.
    UseScratchRegisterScope temps(this);
    Register scratch1 = temps.Acquire();
    li(scratch1, 0x5F000000);
    movgr2fr_w(scratch, scratch1);
  }

  // Test if scratch > fs.
  // If fs < 2^63 or unordered, we can convert it normally.
  CompareF32(fj, scratch, CULT);
  BranchTrueShortF(&simple_convert);

  // First we subtract 2^63 from fs, then trunc it to rd
  // and add 2^63 to rd.
  fsub_s(scratch, fj, scratch);
  ftintrz_l_s(scratch, scratch);
  movfr2gr_d(rd, scratch);
  Or(rd, rd, Operand(1UL << 63));
  Branch(&done);

  // Simple conversion.
  bind(&simple_convert);
  ftintrz_l_s(scratch, fj);
  movfr2gr_d(rd, scratch);

  bind(&done);
  if (result.is_valid()) {
    // Conversion is failed if the result is negative or unordered.
    {
      UseScratchRegisterScope temps(this);
      Register scratch1 = temps.Acquire();
      addi_d(scratch1, zero_reg, -1);
      srli_d(scratch1, scratch1, 1);  // Load 2^62.
      movfr2gr_d(result, scratch);
      xor_(result, result, scratch1);
    }
    Slt(result, zero_reg, result);
  }

  bind(&fail);
}

void MacroAssembler::ExtAddPairwise(LSXDataType type, VRegister dst,
                                    VRegister src) {
  switch (type) {
    case LSXS8:
      vhaddw_h_b(dst, src, src);
      break;
    case LSXU8:
      vhaddw_hu_bu(dst, src, src);
      break;
    case LSXS16:
      vhaddw_w_h(dst, src, src);
      break;
    case LSXU16:
      vhaddw_wu_hu(dst, src, src);
      break;
    default:
      UNREACHABLE();
  }
}

void MacroAssembler::LoadLane(LSXSize sz, VRegister dst, uint8_t laneidx,
                              MemOperand src, int* trap_pc) {
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  switch (sz) {
    case LSX_B:
      Ld_bu(scratch, src, trap_pc);
      vinsgr2vr_b(dst, scratch, laneidx);
      break;
    case LSX_H:
      Ld_hu(scratch, src, trap_pc);
      vinsgr2vr_h(dst, scratch, laneidx);
      break;
    case LSX_W:
      Ld_wu(scratch, src, trap_pc);
      vinsgr2vr_w(dst, scratch, laneidx);
      break;
    case LSX_D:
      Ld_d(scratch, src, trap_pc);
      vinsgr2vr_d(dst, scratch, laneidx);
      break;
    default:
      UNREACHABLE();
  }
}

void MacroAssembler::StoreLane(LSXSize sz, VRegister src, uint8_t laneidx,
                               MemOperand dst, int* trap_pc) {
  switch (sz) {
    case LSX_B:
      Vstelm_b(src, dst, laneidx, trap_pc);
      break;
    case LSX_H:
      Vstelm_h(src, dst, laneidx, trap_pc);
      break;
    case LSX_W:
      Vstelm_w(src, dst, laneidx, trap_pc);
      break;
    case LSX_D:
      Vstelm_d(src, dst, laneidx, trap_pc);
      break;
    default:
      UNREACHABLE();
  }
}

void MacroAssembler::Dotp_w(VRegister dst, VRegister src1, VRegister src2,
                            VRegister temp) {
  vmulwev_w_h(temp, src1, src2);
  vmulwod_w_h(dst, src1, src2);
  vadd_w(dst, dst, temp);
}

void MacroAssembler::Dotp_h(VRegister dst, VRegister src1, VRegister src2,
                            VRegister temp) {
  vmulwev_h_b(temp, src1, src2);
  vmulwod_h_b(dst, src1, src2);
  vadd_h(dst, dst, temp);
}

#define EXT_MUL_BINOP(type, ilv_instr, Dotp_instr)             \
  case type:                                                   \
    vxor_v(kSimd128RegZero, kSimd128RegZero, kSimd128RegZero); \
    ilv_instr(kSimd128ScratchReg, kSimd128RegZero, src1);      \
    ilv_instr(kSimd128ScratchReg1, kSimd128RegZero, src2);     \
    Dotp_instr(dst, kSimd128ScratchReg, kSimd128ScratchReg1);  \
    break;

void MacroAssembler::ExtMulLow(LSXDataType type, VRegister dst, VRegister src1,
                               VRegister src2) {
  switch (type) {
    EXT_MUL_BINOP(LSXS8, vilvl_b, vmulwev_h_b)
    EXT_MUL_BINOP(LSXS16, vilvl_h, vmulwev_w_h)
    EXT_MUL_BINOP(LSXS32, vilvl_w, vmulwev_d_w)
    EXT_MUL_BINOP(LSXU8, vilvl_b, vmulwev_h_bu)
    EXT_MUL_BINOP(LSXU16, vilvl_h, vmulwev_w_hu)
    EXT_MUL_BINOP(LSXU32, vilvl_w, vmulwev_d_wu)
    default:
      UNREACHABLE();
  }
}

void MacroAssembler::ExtMulHigh(LSXDataType type, VRegister dst, VRegister src1,
                                VRegister src2) {
  switch (type) {
    EXT_MUL_BINOP(LSXS8, vilvh_b, vmulwev_h_b)
    EXT_MUL_BINOP(LSXS16, vilvh_h, vmulwev_w_h)
    EXT_MUL_BINOP(LSXS32, vilvh_w, vmulwev_d_w)
    EXT_MUL_BINOP(LSXU8, vilvh_b, vmulwev_h_bu)
    EXT_MUL_BINOP(LSXU16, vilvh_h, vmulwev_w_hu)
    EXT_MUL_BINOP(LSXU32, vilvh_w, vmulwev_d_wu)
    default:
      UNREACHABLE();
  }
}
#undef EXT_MUL_BINOP

void MacroAssembler::LSXRoundW(VRegister dst, VRegister src,
                               FPURoundingMode mode) {
  switch (mode) {
    case kRoundToNearest:
      vfrintrne_s(dst, src);
      break;
    case kRoundToPlusInf:
      vfrintrp_s(dst, src);
      break;
    case kRoundToMinusInf:
      vfrintrm_s(dst, src);
      break;
    case kRoundToZero:
      vfrintrz_s(dst, src);
      break;
    default:
      UNREACHABLE();
  }
}

void MacroAssembler::LSXRoundD(VRegister dst, VRegister src,
                               FPURoundingMode mode) {
  switch (mode) {
    case kRoundToNearest:
      vfrintrne_d(dst, src);
      break;
    case kRoundToPlusInf:
      vfrintrp_d(dst, src);
      break;
    case kRoundToMinusInf:
      vfrintrm_d(dst, src);
      break;
    case kRoundToZero:
      vfrintrz_d(dst, src);
      break;
    default:
      UNREACHABLE();
  }
}

void MacroAssembler::RoundDouble(FPURegister dst, FPURegister src,
                                 FPURoundingMode mode) {
  BlockTrampolinePoolScope block_trampoline_pool(this);
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  Register scratch2 = temps.Acquire();
  movfcsr2gr(scratch);
  li(scratch2, Operand(mode));
  movgr2fcsr(scratch2);
  frint_d(dst, src);
  movgr2fcsr(scratch);
}

void MacroAssembler::Floor_d(FPURegister dst, FPURegister src) {
  if (IsEnabled(LSX)) {
    vfrintrm_d(dst.toV(), src.toV());
  } else {
    RoundDouble(dst, src, mode_floor);
  }
}

void MacroAssembler::Ceil_d(FPURegister dst, FPURegister src) {
  if (IsEnabled(LSX)) {
    vfrintrp_d(dst.toV(), src.toV());
  } else {
    RoundDouble(dst, src, mode_ceil);
  }
}

void MacroAssembler::Trunc_d(FPURegister dst, FPURegister src) {
  if (IsEnabled(LSX)) {
    vfrintrz_d(dst.toV(), src.toV());
  } else {
    RoundDouble(dst, src, mode_trunc);
  }
}

void MacroAssembler::Round_d(FPURegister dst, FPURegister src) {
  if (IsEnabled(LSX)) {
    vfrintrne_d(dst.toV(), src.toV());
  } else {
    RoundDouble(dst, src, mode_round);
  }
}

void MacroAssembler::RoundFloat(FPURegister dst, FPURegister src,
                                FPURoundingMode mode) {
  BlockTrampolinePoolScope block_trampoline_pool(this);
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  Register scratch2 = temps.Acquire();
  movfcsr2gr(scratch);
  li(scratch2, Operand(mode));
  movgr2fcsr(scratch2);
  frint_s(dst, src);
  movgr2fcsr(scratch);
}

void MacroAssembler::Floor_s(FPURegister dst, FPURegister src) {
  if (IsEnabled(LSX)) {
    vfrintrm_s(dst.toV(), src.toV());
  } else {
    RoundFloat(dst, src, mode_floor);
  }
}

void MacroAssembler::Ceil_s(FPURegister dst, FPURegister src) {
  if (IsEnabled(LSX)) {
    vfrintrp_s(dst.toV(), src.toV());
  } else {
    RoundFloat(dst, src, mode_ceil);
  }
}

void MacroAssembler::Trunc_s(FPURegister dst, FPURegister src) {
  if (IsEnabled(LSX)) {
    vfrintrz_s(dst.toV(), src.toV());
  } else {
    RoundFloat(dst, src, mode_trunc);
  }
}

void MacroAssembler::Round_s(FPURegister dst, FPURegister src) {
  if (IsEnabled(LSX)) {
    vfrintrne_s(dst.toV(), src.toV());
  } else {
    RoundFloat(dst, src, mode_round);
  }
}

void MacroAssembler::CompareF(FPURegister cmp1, FPURegister cmp2,
                              FPUCondition cc, CFRegister cd, bool f32) {
  if (f32) {
    fcmp_cond_s(cc, cmp1, cmp2, cd);
  } else {
    fcmp_cond_d(cc, cmp1, cmp2, cd);
  }
}

void MacroAssembler::CompareIsNanF(FPURegister cmp1, FPURegister cmp2,
                                   CFRegister cd, bool f32) {
  CompareF(cmp1, cmp2, CUN, cd, f32);
}

void MacroAssembler::BranchTrueShortF(Label* target, CFRegister cj) {
  bcnez(cj, target);
}

void MacroAssembler::BranchFalseShortF(Label* target, CFRegister cj) {
  bceqz(cj, target);
}

void MacroAssembler::BranchTrueF(Label* target, CFRegister cj) {
  // TODO(yuyin): can be optimzed
  bool long_branch = target->is_bound()
                         ? !is_near(target, OffsetSize::kOffset21)
                         : is_trampoline_emitted();
  if (long_branch) {
    Label skip;
    BranchFalseShortF(&skip, cj);
    Branch(target);
    bind(&skip);
  } else {
    BranchTrueShortF(target, cj);
  }
}

void MacroAssembler::BranchFalseF(Label* target, CFRegister cj) {
  bool long_branch = target->is_bound()
                         ? !is_near(target, OffsetSize::kOffset21)
                         : is_trampoline_emitted();
  if (long_branch) {
    Label skip;
    BranchTrueShortF(&skip, cj);
    Branch(target);
    bind(&skip);
  } else {
    BranchFalseShortF(target, cj);
  }
}

void MacroAssembler::MovePair(Register dst0, Register src0, Register dst1,
                              Register src1) {
  DCHECK_NE(dst0, dst1);
  if (dst0 != src1) {
    Move(dst0, src0);
    Move(dst1, src1);
  } else if (dst1 != src0) {
    // Swap the order of the moves to resolve the overlap.
    Move(dst1, src1);
    Move(dst0, src0);
  } else {
    // Worse case scenario, this is a swap.
    Swap(dst0, src0);
  }
}

void MacroAssembler::BranchLSX(Label* target, LSXBranchDF df,
                               LSXBranchCondition cond, VRegister vj,
                               CFRegister cj) {
  BlockTrampolinePoolScope block_trampoline_pool(this);
  if (target) {
    bool long_branch = target->is_bound()
                           ? !is_near(target, OffsetSize::kOffset21)
                           : is_trampoline_emitted();
    if (long_branch) {
      Label skip;
      LSXBranchCondition neg_cond = NegateLSXBranchCondition(cond);
      BranchShortLSX(&skip, df, neg_cond, vj, cj);
      Branch(target);
      bind(&skip);
    } else {
      BranchShortLSX(target, df, cond, vj, cj);
    }
  }
}

void MacroAssembler::BranchShortLSX(Label* target, LSXBranchDF df,
                                    LSXBranchCondition cond, VRegister vj,
                                    CFRegister cj) {
  if (IsEnabled(LSX)) {
    BlockTrampolinePoolScope block_trampoline_pool(this);
    if (target) {
      switch (cond) {
        case all_not_zero:
          switch (df) {
            case LSX_BRANCH_D:
              vsetallnez_d(cj, vj);
              break;
            case LSX_BRANCH_W:
              vsetallnez_w(cj, vj);
              break;
            case LSX_BRANCH_H:
              vsetallnez_h(cj, vj);
              break;
            case LSX_BRANCH_B:
            default:
              vsetallnez_b(cj, vj);
              break;
          }
          break;
        case one_elem_not_zero:
          vsetnez_v(cj, vj);
          break;
        case one_elem_zero:
          switch (df) {
            case LSX_BRANCH_D:
              vsetanyeqz_d(cj, vj);
              break;
            case LSX_BRANCH_W:
              vsetanyeqz_w(cj, vj);
              break;
            case LSX_BRANCH_H:
              vsetanyeqz_h(cj, vj);
              break;
            case LSX_BRANCH_B:
            default:
              vsetanyeqz_b(cj, vj);
              break;
          }
          break;
        case all_zero:
          vseteqz_v(cj, vj);
          break;
        default:
          UNREACHABLE();
      }
      BranchTrueShortF(target, cj);
    }
  } else {
    UNREACHABLE();
  }
}

void MacroAssembler::FmoveLow(FPURegister dst, Register src_low) {
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  DCHECK(src_low != scratch);
  movfrh2gr_s(scratch, dst);
  movgr2fr_w(dst, src_low);
  movgr2frh_w(dst, scratch);
}

void MacroAssembler::Move(FPURegister dst, uint32_t src) {
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  li(scratch, Operand(static_cast<int32_t>(src)));
  movgr2fr_w(dst, scratch);
}

void MacroAssembler::Move(FPURegister dst, uint64_t src) {
  // Handle special values first.
  if (src == base::bit_cast<uint64_t>(0.0)) {
    // TODO(loong64_dev): fmov_d is better, but kDoubleRegZero is not
    // initialized in unittests, so it cannot be used directly.
    movgr2fr_d(dst, zero_reg);
  } else {
    UseScratchRegisterScope temps(this);
    Register scratch = temps.Acquire();
    li(scratch, Operand(static_cast<int64_t>(src)));
    movgr2fr_d(dst, scratch);
  }
}

void MacroAssembler::Movz(Register rd, Register rj, Register rk) {
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  masknez(scratch, rj, rk);
  maskeqz(rd, rd, rk);
  or_(rd, rd, scratch);
}

void MacroAssembler::Movn(Register rd, Register rj, Register rk) {
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  maskeqz(scratch, rj, rk);
  masknez(rd, rd, rk);
  or_(rd, rd, scratch);
}

void MacroAssembler::LoadZeroIfConditionNotZero(Register dest,
                                                Register condition) {
  masknez(dest, dest, condition);
}

void MacroAssembler::LoadZeroIfConditionZero(Register dest,
                                             Register condition) {
  maskeqz(dest, dest, condition);
}

void MacroAssembler::LoadZeroIfFPUCondition(Register dest, CFRegister cc) {
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  movcf2gr(scratch, cc);
  LoadZeroIfConditionNotZero(dest, scratch);
}

void MacroAssembler::LoadZeroIfNotFPUCondition(Register dest, CFRegister cc) {
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  movcf2gr(scratch, cc);
  LoadZeroIfConditionZero(dest, scratch);
}

void MacroAssembler::Clz_w(Register rd, Register rj) { clz_w(rd, rj); }

void MacroAssembler::Clz_d(Register rd, Register rj) { clz_d(rd, rj); }

void MacroAssembler::Ctz_w(Register rd, Register rj) { ctz_w(rd, rj); }

void MacroAssembler::Ctz_d(Register rd, Register rj) { ctz_d(rd, rj); }

void MacroAssembler::Popcnt_w(Register rd, Register rj) {
  ASM_CODE_COMMENT(this);

  if (CpuFeatures::SupportsSimd128()) {
    UseScratchRegisterScope temps(this);
    DoubleRegister scratch = temps.AcquireFp();
    vreplgr2vr_w(scratch.toV(), rj);
    vpcnt_w(scratch.toV(), scratch.toV());
    movfr2gr_s(rd, scratch);
    return;
  }

  // https://graphics.stanford.edu/~seander/bithacks.html#CountBitsSetParallel
  //
  // A generalization of the best bit counting method to integers of
  // bit-widths up to 128 (parameterized by type T) is this:
  //
  // v = v - ((v >> 1) & (T)~(T)0/3);                           // temp
  // v = (v & (T)~(T)0/15*3) + ((v >> 2) & (T)~(T)0/15*3);      // temp
  // v = (v + (v >> 4)) & (T)~(T)0/255*15;                      // temp
  // c = (T)(v * ((T)~(T)0/255)) >> (sizeof(T) - 1) * BITS_PER_BYTE; //count
  //
  // There are algorithms which are faster in the cases where very few
  // bits are set but the algorithm here attempts to minimize the total
  // number of instructions executed even when a large number of bits
  // are set.
  int32_t B0 = 0x55555555;     // (T)~(T)0/3
  int32_t B1 = 0x33333333;     // (T)~(T)0/15*3
  int32_t B2 = 0x0F0F0F0F;     // (T)~(T)0/255*15
  int32_t value = 0x01010101;  // (T)~(T)0/255
  uint32_t shift = 24;         // (sizeof(T) - 1) * BITS_PER_BYTE

  UseScratchRegisterScope temps(this);
  BlockTrampolinePoolScope block_trampoline_pool(this);
  Register scratch = temps.Acquire();
  Register scratch2 = temps.Acquire();
  srli_w(scratch, rj, 1);
  li(scratch2, B0);
  And(scratch, scratch, scratch2);
  Sub_w(scratch, rj, scratch);
  li(scratch2, B1);
  And(rd, scratch, scratch2);
  srli_w(scratch, scratch, 2);
  And(scratch, scratch, scratch2);
  Add_w(scratch, rd, scratch);
  srli_w(rd, scratch, 4);
  Add_w(rd, rd, scratch);
  li(scratch2, B2);
  And(rd, rd, scratch2);
  li(scratch, value);
  Mul_w(rd, rd, scratch);
  srli_w(rd, rd, shift);
}

void MacroAssembler::Popcnt_d(Register rd, Register rj) {
  ASM_CODE_COMMENT(this);

  if (CpuFeatures::SupportsSimd128()) {
    UseScratchRegisterScope temps(this);
    DoubleRegister scratch = temps.AcquireFp();
    vreplgr2vr_d(scratch.toV(), rj);
    vpcnt_d(scratch.toV(), scratch.toV());
    movfr2gr_d(rd, scratch);
    return;
  }

  int64_t B0 = 0x5555555555555555l;     // (T)~(T)0/3
  int64_t B1 = 0x3333333333333333l;     // (T)~(T)0/15*3
  int64_t B2 = 0x0F0F0F0F0F0F0F0Fl;     // (T)~(T)0/255*15
  int64_t value = 0x0101010101010101l;  // (T)~(T)0/255
  uint32_t shift = 56;                  // (sizeof(T) - 1) * BITS_PER_BYTE

  UseScratchRegisterScope temps(this);
  BlockTrampolinePoolScope block_trampoline_pool(this);
  Register scratch = temps.Acquire();
  Register scratch2 = temps.Acquire();
  srli_d(scratch, rj, 1);
  li(scratch2, B0);
  And(scratch, scratch, scratch2);
  Sub_d(scratch, rj, scratch);
  li(scratch2, B1);
  And(rd, scratch, scratch2);
  srli_d(scratch, scratch, 2);
  And(scratch, scratch, scratch2);
  Add_d(scratch, rd, scratch);
  srli_d(rd, scratch, 4);
  Add_d(rd, rd, scratch);
  li(scratch2, B2);
  And(rd, rd, scratch2);
  li(scratch, value);
  Mul_d(rd, rd, scratch);
  srli_d(rd, rd, shift);
}

void MacroAssembler::ExtractBits(Register dest, Register source, Register pos,
                                 int size, bool sign_extend) {
  sra_d(dest, source, pos);
  bstrpick_d(dest, dest, size - 1, 0);
  if (sign_extend) {
    switch (size) {
      case 8:
        ext_w_b(dest, dest);
        break;
      case 16:
        ext_w_h(dest, dest);
        break;
      case 32:
        // sign-extend word
        slli_w(dest, dest, 0);
        break;
      default:
        UNREACHABLE();
    }
  }
}

void MacroAssembler::InsertBits(Register dest, Register source, Register pos,
                                int size) {
  Rotr_d(dest, dest, pos);
  bstrins_d(dest, source, size - 1, 0);
  {
    UseScratchRegisterScope temps(this);
    Register scratch = temps.Acquire();
    Sub_d(scratch, zero_reg, pos);
    Rotr_d(dest, dest, scratch);
  }
}

void MacroAssembler::TryInlineTruncateDoubleToI(Register result,
                                                DoubleRegister double_input,
                                                Label* done) {
  DoubleRegister single_scratch = kScratchDoubleReg;
  BlockTrampolinePoolScope block_trampoline_pool(this);
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  Register scratch2 = temps.Acquire();

  ftintrz_l_d(single_scratch, double_input);
  movfr2gr_d(scratch2, single_scratch);
  li(scratch, 1L << 63);
  Xor(scratch, scratch, scratch2);
  rotri_d(scratch2, scratch, 1);
  movfr2gr_s(result, single_scratch);
  Branch(done, ne, scratch, Operand(scratch2));
}

void MacroAssembler::TruncateDoubleToI(Isolate* isolate, Zone* zone,
                                       Register result,
                                       DoubleRegister double_input,
                                       StubCallMode stub_mode) {
  Label done;

  TryInlineTruncateDoubleToI(result, double_input, &done);

  // If we fell through then inline version didn't succeed - call stub instead.
  Sub_d(sp, sp,
        Operand(kDoubleSize + kSystemPointerSize));  // Put input on stack.
  St_d(ra, MemOperand(sp, kSystemPointerSize));
  Fst_d(double_input, MemOperand(sp, 0));

#if V8_ENABLE_WEBASSEMBLY
  if (stub_mode == StubCallMode::kCallWasmRuntimeStub) {
    Call(static_cast<Address>(Builtin::kDoubleToI), RelocInfo::WASM_STUB_CALL);
#else
  // For balance.
  if (false) {
#endif  // V8_ENABLE_WEBASSEMBLY
  } else {
    CallBuiltin(Builtin::kDoubleToI);
  }

  Pop(ra, result);
  bind(&done);
}

void MacroAssembler::Float64Mod(DoubleRegister out, DoubleRegister left,
                                DoubleRegister right) {
  ASM_CODE_COMMENT(this);
  DCHECK_EQ(left, f0);
  DCHECK_EQ(right, f1);
  DCHECK_EQ(out, f0);

  Label slow, done_mod;
  {
    UseScratchRegisterScope temps(this);
    DoubleRegister dst_temp = temps.AcquireFp();
    DoubleRegister zero_temp = temps.AcquireFp();

    movgr2fr_d(zero_temp, zero_reg);
    // Check if left is a positive integer.
    frint_d(dst_temp, left);
    CompareF64(left, dst_temp, CUNE);
    BranchTrueShortF(&slow);
    CompareF64(left, zero_temp, CLE);
    BranchTrueShortF(&slow);

    // Check if right is a positive integer.
    frint_d(dst_temp, right);
    CompareF64(right, dst_temp, CUNE);
    BranchTrueShortF(&slow);
    CompareF64(right, zero_temp, CLE);
    BranchTrueShortF(&slow);

    // Both are positive integers. The fast path is only valid if the computed
    // remainder stays within the range [0, right).
    fdiv_d(dst_temp, left, right);
    Ftintrz_l_d(dst_temp, dst_temp);
    ffint_d_l(dst_temp, dst_temp);
    fnmsub_d(dst_temp, dst_temp, right, left);

    // If quotient rounding changed the integer truncation result, the computed
    // remainder escapes [0, right) and we must fall back to the precise slow
    // path.
    CompareF64(dst_temp, zero_temp, CULT);
    BranchTrueShortF(&slow);
    CompareF64(right, dst_temp, CLE);
    BranchTrueShortF(&slow);

    // If the remainder is in the range (0, right), result remains unchanged;
    // If the remainder is 0, the result calculated in fnmsub_d is -0.0,
    // which is changed to +0.0 here.
    fabs_d(out, dst_temp);
    Branch(&done_mod);
  }

  bind(&slow);
  {
    FrameScope assume_frame(this, StackFrame::NO_FRAME_TYPE);
    UseScratchRegisterScope temps(this);
    Register scratch = temps.Acquire();
    PrepareCallCFunction(0, 2, scratch);
    CallCFunction(ExternalReference::mod_two_doubles_operation(), 0, 2);
  }

  bind(&done_mod);
}

void MacroAssembler::SelectWord(Register result, Register cond, Register v_true,
                                Register v_false) {
  if (v_false == zero_reg) {
    maskeqz(result, v_true, cond);
  } else if (v_true == zero_reg) {
    masknez(result, v_false, cond);
  } else {
    UseScratchRegisterScope temps(this);
    Register scratch = temps.Acquire();
    maskeqz(scratch, v_true, cond);
    masknez(result, v_false, cond);
    or_(result, scratch, result);
  }
}

void MacroAssembler::CompareWord(Condition cond, Register dst, Register lhs,
                                 const Operand& rhs) {
  switch (cond) {
    case eq:
    case ne: {
      if (rhs.IsImmediate()) {
        if (rhs.immediate() == 0) {
          if (cond == eq) {
            Sltu(dst, lhs, 1);
          } else {
            Sltu(dst, zero_reg, lhs);
          }
        } else if (is_int12(-rhs.immediate())) {
          Add_d(dst, lhs, Operand(-rhs.immediate()));
          if (cond == eq) {
            Sltu(dst, dst, 1);
          } else {
            Sltu(dst, zero_reg, dst);
          }
        } else {
          Xor(dst, lhs, rhs);
          if (cond == eq) {
            Sltu(dst, dst, 1);
          } else {
            Sltu(dst, zero_reg, dst);
          }
        }
      } else {
        Xor(dst, lhs, rhs);
        if (cond == eq) {
          Sltu(dst, dst, 1);
        } else {
          Sltu(dst, zero_reg, dst);
        }
      }
      break;
    }
    case lt:
      Slt(dst, lhs, rhs);
      break;
    case gt:
      Sgt(dst, lhs, rhs);
      break;
    case le:
      Sle(dst, lhs, rhs);
      break;
    case ge:
      Sge(dst, lhs, rhs);
      break;
    case lo:
      Sltu(dst, lhs, rhs);
      break;
    case hs:
      Sgeu(dst, lhs, rhs);
      break;
    case hi:
      Sgtu(dst, lhs, rhs);
      break;
    case ls:
      Sleu(dst, lhs, rhs);
      break;
    default:
      UNREACHABLE();
  }
}

// BRANCH_ARGS_CHECK checks that conditional jump arguments are correct.
#define BRANCH_ARGS_CHECK(cond, rj, rk)                                  \
  DCHECK((cond == cc_always && rj == zero_reg && rk.rm() == zero_reg) || \
         (cond != cc_always && (rj != zero_reg || rk.rm() != zero_reg)))

void MacroAssembler::Branch(Label* L, bool need_link) {
  int offset = GetOffset(L, OffsetSize::kOffset26);
  if (need_link) {
    bl(offset);
  } else {
    b(offset);
  }
}

void MacroAssembler::Branch(Label* L, Condition cond, Register rj,
                            const Operand& rk, bool need_link) {
  if (L->is_bound()) {
    BRANCH_ARGS_CHECK(cond, rj, rk);
    if (!BranchShortOrFallback(L, cond, rj, rk, need_link)) {
      if (cond != cc_always) {
        Label skip;
        Condition neg_cond = NegateCondition(cond);
        BranchShort(&skip, neg_cond, rj, rk, need_link);
        Branch(L, need_link);
        bind(&skip);
      } else {
        Branch(L);
      }
    }
  } else {
    if (is_trampoline_emitted()) {
      if (cond != cc_always) {
        Label skip;
        Condition neg_cond = NegateCondition(cond);
        BranchShort(&skip, neg_cond, rj, rk, need_link);
        Branch(L, need_link);
        bind(&skip);
      } else {
        Branch(L);
      }
    } else {
      BranchShort(L, cond, rj, rk, need_link);
    }
  }
}

void MacroAssembler::Branch(Label* L, Condition cond, Register rj,
                            RootIndex index, bool need_sign_extend) {
  UseScratchRegisterScope temps(this);
  Register right = temps.Acquire();
  if (COMPRESS_POINTERS_BOOL) {
    Register left = rj;
    if (need_sign_extend) {
      left = temps.Acquire();
      slli_w(left, rj, 0);
    }
    LoadCompressedRoot(right, index);
    Branch(L, cond, left, Operand(right));
  } else {
    LoadRoot(right, index);
    Branch(L, cond, rj, Operand(right));
  }
}

int32_t MacroAssembler::GetOffset(Label* L, OffsetSize bits) {
  return branch_offset_helper(L, bits) >> 2;
}

Register MacroAssembler::GetRkAsRegisterHelper(const Operand& rk,
                                               UseScratchRegisterScope temps) {
  Register r2 = no_reg;
  if (rk.is_reg()) {
    r2 = rk.rm();
  } else {
    r2 = temps.Acquire();
    li(r2, rk);
  }

  return r2;
}

bool MacroAssembler::BranchShortOrFallback(Label* L, Condition cond,
                                           Register rj, const Operand& rk,
                                           bool need_link) {
  UseScratchRegisterScope temps(this);
  BlockTrampolinePoolScope block_trampoline_pool(this);
  DCHECK_NE(rj, zero_reg);

  // Be careful to always use shifted_branch_offset only just before the
  // branch instruction, as the location will be remember for patching the
  // target.
  {
    BlockTrampolinePoolScope block_trampoline_pool(this);
    int offset = 0;
    switch (cond) {
      case cc_always:
        if (L->is_bound() && !is_near(L, OffsetSize::kOffset26)) return false;
        offset = GetOffset(L, OffsetSize::kOffset26);
        if (need_link) {
          bl(offset);
        } else {
          b(offset);
        }
        break;
      case eq:
        if (rk.is_reg() && rj.code() == rk.rm().code()) {
          // beq is used here to make the code patchable. Otherwise b should
          // be used which has no condition field so is not patchable.
          if (L->is_bound() && !is_near(L, OffsetSize::kOffset16)) return false;
          if (need_link) pcaddi(ra, 2);
          offset = GetOffset(L, OffsetSize::kOffset16);
          beq(rj, rj, offset);
        } else if (IsZero(rk)) {
          if (L->is_bound() && !is_near(L, OffsetSize::kOffset21)) return false;
          if (need_link) pcaddi(ra, 2);
          offset = GetOffset(L, OffsetSize::kOffset21);
          beqz(rj, offset);
        } else {
          if (L->is_bound() && !is_near(L, OffsetSize::kOffset16)) return false;
          if (need_link) pcaddi(ra, 2);
          // We don't want any other register but scratch clobbered.
          Register sc = GetRkAsRegisterHelper(rk, temps);
          offset = GetOffset(L, OffsetSize::kOffset16);
          beq(rj, sc, offset);
        }
        break;
      case ne:
        if (rk.is_reg() && rj.code() == rk.rm().code()) {
          if (L->is_bound() && !is_near(L, OffsetSize::kOffset16)) return false;
          if (need_link) pcaddi(ra, 2);
          // bne is used here to make the code patchable. Otherwise we
          // should not generate any instruction.
          offset = GetOffset(L, OffsetSize::kOffset16);
          bne(rj, rj, offset);
        } else if (IsZero(rk)) {
          if (L->is_bound() && !is_near(L, OffsetSize::kOffset21)) return false;
          if (need_link) pcaddi(ra, 2);
          offset = GetOffset(L, OffsetSize::kOffset21);
          bnez(rj, offset);
        } else {
          if (L->is_bound() && !is_near(L, OffsetSize::kOffset16)) return false;
          if (need_link) pcaddi(ra, 2);
          // We don't want any other register but scratch clobbered.
          Register sc = GetRkAsRegisterHelper(rk, temps);
          offset = GetOffset(L, OffsetSize::kOffset16);
          bne(rj, sc, offset);
        }
        break;

      // Signed comparison.
      case greater:
        // rj > rk
        if (rk.is_reg() && rj.code() == rk.rm().code()) {
          // No code needs to be emitted.
        } else if (IsZero(rk)) {
          if (L->is_bound() && !is_near(L, OffsetSize::kOffset16)) return false;
          if (need_link) pcaddi(ra, 2);
          offset = GetOffset(L, OffsetSize::kOffset16);
          blt(zero_reg, rj, offset);
        } else {
          if (L->is_bound() && !is_near(L, OffsetSize::kOffset16)) return false;
          if (need_link) pcaddi(ra, 2);
          Register sc = GetRkAsRegisterHelper(rk, temps);
          DCHECK(rj != sc);
          offset = GetOffset(L, OffsetSize::kOffset16);
          blt(sc, rj, offset);
        }
        break;
      case greater_equal:
        // rj >= rk
        if (rk.is_reg() && rj.code() == rk.rm().code()) {
          if (L->is_bound() && !is_near(L, OffsetSize::kOffset26)) return false;
          if (need_link) pcaddi(ra, 2);
          offset = GetOffset(L, OffsetSize::kOffset26);
          b(offset);
        } else if (IsZero(rk)) {
          if (L->is_bound() && !is_near(L, OffsetSize::kOffset16)) return false;
          if (need_link) pcaddi(ra, 2);
          offset = GetOffset(L, OffsetSize::kOffset16);
          bge(rj, zero_reg, offset);
        } else {
          if (L->is_bound() && !is_near(L, OffsetSize::kOffset16)) return false;
          if (need_link) pcaddi(ra, 2);
          Register sc = GetRkAsRegisterHelper(rk, temps);
          DCHECK(rj != sc);
          offset = GetOffset(L, OffsetSize::kOffset16);
          bge(rj, sc, offset);
        }
        break;
      case less:
        // rj < rk
        if (rk.is_reg() && rj.code() == rk.rm().code()) {
          // No code needs to be emitted.
        } else if (IsZero(rk)) {
          if (L->is_bound() && !is_near(L, OffsetSize::kOffset16)) return false;
          if (need_link) pcaddi(ra, 2);
          offset = GetOffset(L, OffsetSize::kOffset16);
          blt(rj, zero_reg, offset);
        } else {
          if (L->is_bound() && !is_near(L, OffsetSize::kOffset16)) return false;
          if (need_link) pcaddi(ra, 2);
          Register sc = GetRkAsRegisterHelper(rk, temps);
          DCHECK(rj != sc);
          offset = GetOffset(L, OffsetSize::kOffset16);
          blt(rj, sc, offset);
        }
        break;
      case less_equal:
        // rj <= rk
        if (rk.is_reg() && rj.code() == rk.rm().code()) {
          if (L->is_bound() && !is_near(L, OffsetSize::kOffset26)) return false;
          if (need_link) pcaddi(ra, 2);
          offset = GetOffset(L, OffsetSize::kOffset26);
          b(offset);
        } else if (IsZero(rk)) {
          if (L->is_bound() && !is_near(L, OffsetSize::kOffset16)) return false;
          if (need_link) pcaddi(ra, 2);
          offset = GetOffset(L, OffsetSize::kOffset16);
          bge(zero_reg, rj, offset);
        } else {
          if (L->is_bound() && !is_near(L, OffsetSize::kOffset16)) return false;
          if (need_link) pcaddi(ra, 2);
          Register sc = GetRkAsRegisterHelper(rk, temps);
          DCHECK(rj != sc);
          offset = GetOffset(L, OffsetSize::kOffset16);
          bge(sc, rj, offset);
        }
        break;

      // Unsigned comparison.
      case Ugreater:
        // rj > rk
        if (rk.is_reg() && rj.code() == rk.rm().code()) {
          // No code needs to be emitted.
        } else if (IsZero(rk)) {
          if (L->is_bound() && !is_near(L, OffsetSize::kOffset21)) return false;
          if (need_link) pcaddi(ra, 2);
          offset = GetOffset(L, OffsetSize::kOffset21);
          bnez(rj, offset);
        } else {
          if (L->is_bound() && !is_near(L, OffsetSize::kOffset16)) return false;
          if (need_link) pcaddi(ra, 2);
          Register sc = GetRkAsRegisterHelper(rk, temps);
          DCHECK(rj != sc);
          offset = GetOffset(L, OffsetSize::kOffset16);
          bltu(sc, rj, offset);
        }
        break;
      case Ugreater_equal:
        // rj >= rk
        if (rk.is_reg() && rj.code() == rk.rm().code()) {
          if (L->is_bound() && !is_near(L, OffsetSize::kOffset26)) return false;
          if (need_link) pcaddi(ra, 2);
          offset = GetOffset(L, OffsetSize::kOffset26);
          b(offset);
        } else if (IsZero(rk)) {
          if (L->is_bound() && !is_near(L, OffsetSize::kOffset26)) return false;
          if (need_link) pcaddi(ra, 2);
          offset = GetOffset(L, OffsetSize::kOffset26);
          b(offset);
        } else {
          if (L->is_bound() && !is_near(L, OffsetSize::kOffset16)) return false;
          if (need_link) pcaddi(ra, 2);
          Register sc = GetRkAsRegisterHelper(rk, temps);
          DCHECK(rj != sc);
          offset = GetOffset(L, OffsetSize::kOffset16);
          bgeu(rj, sc, offset);
        }
        break;
      case Uless:
        // rj < rk
        if (rk.is_reg() && rj.code() == rk.rm().code()) {
          // No code needs to be emitted.
        } else if (IsZero(rk)) {
          // No code needs to be emitted.
        } else {
          if (L->is_bound() && !is_near(L, OffsetSize::kOffset16)) return false;
          if (need_link) pcaddi(ra, 2);
          Register sc = GetRkAsRegisterHelper(rk, temps);
          DCHECK(rj != sc);
          offset = GetOffset(L, OffsetSize::kOffset16);
          bltu(rj, sc, offset);
        }
        break;
      case Uless_equal:
        // rj <= rk
        if (rk.is_reg() && rj.code() == rk.rm().code()) {
          if (L->is_bound() && !is_near(L, OffsetSize::kOffset26)) return false;
          if (need_link) pcaddi(ra, 2);
          offset = GetOffset(L, OffsetSize::kOffset26);
          b(offset);
        } else if (IsZero(rk)) {
          if (L->is_bound() && !is_near(L, OffsetSize::kOffset21)) return false;
          if (need_link) pcaddi(ra, 2);
          beqz(rj, L);
        } else {
          if (L->is_bound() && !is_near(L, OffsetSize::kOffset16)) return false;
          if (need_link) pcaddi(ra, 2);
          Register sc = GetRkAsRegisterHelper(rk, temps);
          DCHECK(rj != sc);
          offset = GetOffset(L, OffsetSize::kOffset16);
          bgeu(sc, rj, offset);
        }
        break;
      default:
        UNREACHABLE();
    }
  }
  return true;
}

void MacroAssembler::BranchShort(Label* L, Condition cond, Register rj,
                                 const Operand& rk, bool need_link) {
  BRANCH_ARGS_CHECK(cond, rj, rk);
  bool result = BranchShortOrFallback(L, cond, rj, rk, need_link);
  DCHECK(result);
  USE(result);
}

void MacroAssembler::CompareTaggedAndBranch(Label* label, Condition cond,
                                            Register r1, const Operand& r2,
                                            bool need_link) {
  if (COMPRESS_POINTERS_BOOL) {
    UseScratchRegisterScope temps(this);
    Register scratch0 = temps.Acquire();
    if (cond == eq || cond == ne) {
      Sub_w(scratch0, r1, r2);
      Branch(label, cond, scratch0, Operand(zero_reg), need_link);
    } else {
      slli_w(scratch0, r1, 0);
      if (IsZero(r2)) {
        Branch(label, cond, scratch0, Operand(zero_reg), need_link);
      } else {
        Register scratch1 = temps.Acquire();
        if (r2.is_reg()) {
          slli_w(scratch1, r2.rm(), 0);
        } else {
          if (RelocInfo::IsFullEmbeddedObject(r2.rmode())) {
            li(scratch1,
               Operand(r2.immediate(), RelocInfo::COMPRESSED_EMBEDDED_OBJECT));
          } else if (RelocInfo::IsCompressedEmbeddedObject(r2.rmode())) {
            li(scratch1, r2);
          } else if (RelocInfo::IsNoInfo(r2.rmode())) {
            LiLower32BitHelper(scratch1, r2);
          } else {
            li(scratch1, r2);
            slli_w(scratch1, scratch1, 0);
          }
        }
        Branch(label, cond, scratch0, Operand(scratch1), need_link);
      }
    }
  } else {
    Branch(label, cond, r1, r2, need_link);
  }
}

void MacroAssembler::LoadLabelRelative(Register dest, Label* target) {
  ASM_CODE_COMMENT(this);
  // pcaddi could handle 22-bit pc offset.
  int32_t offset = branch_offset_helper(target, OffsetSize::kOffset20);
  DCHECK(is_int22(offset));
  pcaddi(dest, offset >> 2);
}

void MacroAssembler::LoadFromConstantsTable(Register destination,
                                            int constant_index) {
  ASM_CODE_COMMENT(this);
  DCHECK(RootsTable::IsImmortalImmovable(RootIndex::kBuiltinsConstantsTable));
  LoadRoot(destination, RootIndex::kBuiltinsConstantsTable);
  LoadTaggedField(destination,
                  FieldMemOperand(destination, FixedArray::OffsetOfElementAt(
                                                   constant_index)));
}

void MacroAssembler::LoadRootRelative(Register destination, int32_t offset) {
  Ld_d(destination, MemOperand(kRootRegister, offset));
}

void MacroAssembler::StoreRootRelative(int32_t offset, Register value) {
  St_d(value, MemOperand(kRootRegister, offset));
}

void MacroAssembler::LoadRootRegisterOffset(Register destination,
                                            intptr_t offset) {
  if (offset == 0) {
    Move(destination, kRootRegister);
  } else {
    Add_d(destination, kRootRegister, Operand(offset));
  }
}

MemOperand MacroAssembler::ExternalReferenceAsOperand(
    ExternalReference reference, Register scratch) {
  if (root_array_available()) {
    if (reference.IsIsolateFieldId()) {
      return MemOperand(kRootRegister, reference.offset_from_root_register());
    }
    if (options().enable_root_relative_access) {
      int64_t offset =
          RootRegisterOffsetForExternalReference(isolate(), reference);
      if (is_int32(offset)) {
        return MemOperand(kRootRegister, static_cast<int32_t>(offset));
      }
    }
    if (options().isolate_independent_code) {
      if (IsAddressableThroughRootRegister(isolate(), reference)) {
        // Some external references can be efficiently loaded as an offset from
        // kRootRegister.
        intptr_t offset =
            RootRegisterOffsetForExternalReference(isolate(), reference);
        CHECK(is_int32(offset));
        return MemOperand(kRootRegister, static_cast<int32_t>(offset));
      } else {
        // Otherwise, do a memory load from the external reference table.
        DCHECK(scratch.is_valid());
        Ld_d(scratch,
             MemOperand(kRootRegister,
                        RootRegisterOffsetForExternalReferenceTableEntry(
                            isolate(), reference)));
        return MemOperand(scratch, 0);
      }
    }
  }
  DCHECK(scratch.is_valid());
  li(scratch, reference);
  return MemOperand(scratch, 0);
}

bool MacroAssembler::IsNearCallOffset(int64_t offset) {
  return is_int28(offset);
}

// The calculated offset is either:
// * the 'target' input unmodified if this is a Wasm call, or
// * the offset of the target from the current PC, in instructions, for any
//   other type of call.
// static
int64_t MacroAssembler::CalculateTargetOffset(Address target,
                                              RelocInfo::Mode rmode,
                                              uint8_t* pc) {
  int64_t offset = static_cast<int64_t>(target);
  if (rmode == RelocInfo::WASM_CALL || rmode == RelocInfo::WASM_STUB_CALL) {
    // The target of WebAssembly calls is still an index instead of an actual
    // address at this point, and needs to be encoded as-is.
    return offset;
  }
  offset -= reinterpret_cast<int64_t>(pc);
  DCHECK_EQ(offset % kInstrSize, 0);
  return offset;
}

void MacroAssembler::Jump(Register target, Condition cond, Register rj,
                          const Operand& rk) {
  BlockTrampolinePoolScope block_trampoline_pool(this);
  if (cond == cc_always) {
    jirl(zero_reg, target, 0);
  } else {
    BRANCH_ARGS_CHECK(cond, rj, rk);
    Label skip;
    Branch(&skip, NegateCondition(cond), rj, rk);
    jirl(zero_reg, target, 0);
    bind(&skip);
  }
}

void MacroAssembler::Jump(intptr_t target, RelocInfo::Mode rmode,
                          Condition cond, Register rj, const Operand& rk) {
  Label skip;
  if (cond != cc_always) {
    Branch(&skip, NegateCondition(cond), rj, rk);
  }
  {
    BlockTrampolinePoolScope block_trampoline_pool(this);
    UseScratchRegisterScope temps(this);
    Register scratch = temps.Acquire();
    li(scratch, Operand(target, rmode));
    jirl(zero_reg, scratch, 0);
    bind(&skip);
  }
}

void MacroAssembler::Jump(Address target, RelocInfo::Mode rmode, Condition cond,
                          Register rj, const Operand& rk) {
  Jump(static_cast<intptr_t>(target), rmode, cond, rj, rk);
}

void MacroAssembler::Jump(Handle<Code> code, RelocInfo::Mode rmode,
                          Condition cond, Register rj, const Operand& rk) {
  DCHECK(RelocInfo::IsCodeTarget(rmode));
  BlockTrampolinePoolScope block_trampoline_pool(this);
  Label skip;
  if (cond != cc_always) {
    BranchShort(&skip, NegateCondition(cond), rj, rk);
  }

  Builtin builtin = Builtin::kNoBuiltinId;
  if (isolate()->builtins()->IsBuiltinHandle(code, &builtin)) {
    TailCallBuiltin(builtin);
    bind(&skip);
    return;
  }

  int32_t target_index = AddCodeTarget(code);
  Jump(static_cast<Address>(target_index), rmode, cc_always, rj, rk);
  bind(&skip);
}

void MacroAssembler::Jump(const ExternalReference& reference) {
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  li(scratch, reference);
  Jump(scratch);
}

// Note: To call gcc-compiled C code on loonarch, you must call through t[0-8].
void MacroAssembler::Call(Register target, Condition cond, Register rj,
                          const Operand& rk) {
  BlockTrampolinePoolScope block_trampoline_pool(this);
  if (cond == cc_always) {
    jirl(ra, target, 0);
  } else {
    BRANCH_ARGS_CHECK(cond, rj, rk);
    Label skip;
    Branch(&skip, NegateCondition(cond), rj, rk);
    jirl(ra, target, 0);
    bind(&skip);
  }
  set_pc_for_safepoint();
}

void MacroAssembler::CompareTaggedRootAndBranch(const Register& obj,
                                                RootIndex index, Condition cc,
                                                Label* target) {
  DCHECK(cc == eq || cc == ne);
  ASM_CODE_COMMENT(this);
  AssertSmiOrHeapObjectInMainCompressionCage(obj);
  UseScratchRegisterScope temps(this);
  if (V8_STATIC_ROOTS_BOOL && RootsTable::IsReadOnly(index)) {
    CompareTaggedAndBranch(target, cc, obj, Operand(ReadOnlyRootPtr(index)));
    return;
  }
  // Some smi roots contain system pointer size values like stack limits.
  DCHECK(base::IsInRange(index, RootIndex::kFirstStrongOrReadOnlyRoot,
                         RootIndex::kLastStrongOrReadOnlyRoot));
  Register scratch1 = temps.Acquire();
  if (COMPRESS_POINTERS_BOOL) {
    Register scratch2 = temps.Acquire();
    DCHECK(!AreAliased(obj, scratch1, scratch2));
    LoadCompressedRoot(scratch1, index);
    slli_w(scratch2, obj, 0);
    Branch(target, cc, scratch2, Operand(scratch1));
  } else {
    DCHECK(!AreAliased(obj, scratch1));
    LoadRoot(scratch1, index);
    Branch(target, cc, obj, Operand(scratch1));
  }
}

// Compare the object in a register to a value from the root list.
void MacroAssembler::CompareRootAndBranch(const Register& obj, RootIndex index,
                                          Condition cc, Label* target,
                                          ComparisonMode mode) {
  DCHECK(cc == eq || cc == ne);
  ASM_CODE_COMMENT(this);
  if (mode == ComparisonMode::kFullPointer ||
      !base::IsInRange(index, RootIndex::kFirstStrongOrReadOnlyRoot,
                       RootIndex::kLastStrongOrReadOnlyRoot)) {
    // Some smi roots contain system pointer size values like stack limits.
    UseScratchRegisterScope temps(this);
    Register temp = temps.Acquire();
    DCHECK(!AreAliased(obj, temp));
    LoadRoot(temp, index);
    Branch(target, cc, obj, Operand(temp));
    return;
  }
  CompareTaggedRootAndBranch(obj, index, cc, target);
}

void MacroAssembler::JumpIfIsInRange(Register value, unsigned lower_limit,
                                     unsigned higher_limit,
                                     Label* on_in_range) {
  ASM_CODE_COMMENT(this);
  if (lower_limit != 0) {
    UseScratchRegisterScope temps(this);
    Register scratch = temps.Acquire();
    Sub_w(scratch, value, Operand(lower_limit));
    Branch(on_in_range, kUnsignedLessThanEqual, scratch,
           Operand(higher_limit - lower_limit));
  } else {
    Branch(on_in_range, kUnsignedLessThanEqual, value, Operand(higher_limit));
  }
}

void MacroAssembler::JumpIfNotInRange(Register value, unsigned lower_limit,
                                      unsigned higher_limit,
                                      Label* on_not_in_range) {
  ASM_CODE_COMMENT(this);
  if (lower_limit != 0) {
    UseScratchRegisterScope temps(this);
    Register scratch = temps.Acquire();
    Sub_w(scratch, value, Operand(lower_limit));
    Branch(on_not_in_range, kUnsignedGreaterThan, scratch,
           Operand(higher_limit - lower_limit));
  } else {
    Branch(on_not_in_range, kUnsignedGreaterThan, value, Operand(higher_limit));
  }
}

void MacroAssembler::JumpIfMarking(Label* is_marking,
                                   Label::Distance condition_met_distance) {
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  Ld_bu(scratch,
        MemOperand(kRootRegister, IsolateData::is_marking_flag_offset()));
  Branch(is_marking, ne, scratch, Operand(zero_reg));
}

void MacroAssembler::JumpIfNotMarking(Label* not_marking,
                                      Label::Distance condition_met_distance) {
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  Ld_bu(scratch,
        MemOperand(kRootRegister, IsolateData::is_marking_flag_offset()));
  Branch(not_marking, eq, scratch, Operand(zero_reg));
}

void MacroAssembler::Call(Address target, RelocInfo::Mode rmode, Condition cond,
                          Register rj, const Operand& rk) {
  BlockTrampolinePoolScope block_trampoline_pool(this);
  Label skip;
  if (cond != cc_always) {
    BranchShort(&skip, NegateCondition(cond), rj, rk);
  }
  intptr_t offset_diff = target - pc_offset();
  if (RelocInfo::IsNoInfo(rmode) && is_int28(offset_diff)) {
    bl(offset_diff >> 2);
  } else if (RelocInfo::IsNoInfo(rmode) && is_int38(offset_diff)) {
    UseScratchRegisterScope temps(this);
    Register scratch = temps.Acquire();
    pcaddu18i(scratch, static_cast<int32_t>(offset_diff) >> 18);
    jirl(ra, scratch, (offset_diff & 0x3ffff) >> 2);
  } else {
    UseScratchRegisterScope temps(this);
    Register scratch = temps.Acquire();
    li(scratch, Operand(static_cast<int64_t>(target), rmode), ADDRESS_LOAD);
    Call(scratch, cc_always, rj, rk);
  }
  set_pc_for_safepoint();
  bind(&skip);
}

void MacroAssembler::Call(Handle<Code> code, RelocInfo::Mode rmode,
                          Condition cond, Register rj, const Operand& rk) {
  BlockTrampolinePoolScope block_trampoline_pool(this);
  Builtin builtin = Builtin::kNoBuiltinId;
  if (isolate()->builtins()->IsBuiltinHandle(code, &builtin)) {
    CallBuiltin(builtin);
    return;
  }

  DCHECK(RelocInfo::IsCodeTarget(rmode));
  int32_t target_index = AddCodeTarget(code);
  Call(static_cast<Address>(target_index), rmode, cond, rj, rk);
}

void MacroAssembler::LoadEntryFromBuiltinIndex(Register builtin_index,
                                               Register target) {
  ASM_CODE_COMMENT(this);
  static_assert(kSystemPointerSize == 8);
  static_assert(kSmiTagSize == 1);
  static_assert(kSmiTag == 0);

  // The builtin_index register contains the builtin index as a Smi.
  SmiUntag(target, builtin_index);
  Alsl_d(target, target, kRootRegister, kSystemPointerSizeLog2);
  Ld_d(target, MemOperand(target, IsolateData::builtin_entry_table_offset()));
}

void MacroAssembler::LoadEntryFromBuiltin(Builtin builtin,
                                          Register destination) {
  Ld_d(destination, EntryFromBuiltinAsOperand(builtin));
}
MemOperand MacroAssembler::EntryFromBuiltinAsOperand(Builtin builtin) {
  DCHECK(root_array_available());
  return MemOperand(kRootRegister,
                    IsolateData::BuiltinEntrySlotOffset(builtin));
}

void MacroAssembler::CallBuiltinByIndex(Register builtin_index,
                                        Register target) {
  ASM_CODE_COMMENT(this);
  LoadEntryFromBuiltinIndex(builtin_index, target);
  Call(target);
}

void MacroAssembler::CallBuiltin(Builtin builtin) {
  ASM_CODE_COMMENT_STRING(this, CommentForOffHeapTrampoline("call", builtin));
  // The trampoline pool must not be emitted between the call instruction and
  // set_pc_for_safepoint(): safepoint, lazy-deopt and handler-table entries
  // have to be recorded at the call's real return address.
  BlockTrampolinePoolScope block_trampoline_pool(this);
  UseScratchRegisterScope temps(this);
  Register temp = temps.Acquire();
  switch (options().builtin_call_jump_mode) {
    case BuiltinCallJumpMode::kAbsolute: {
      li(temp, Operand(BuiltinEntry(builtin), RelocInfo::OFF_HEAP_TARGET));
      Call(temp);
      break;
    }
    case BuiltinCallJumpMode::kPCRelative: {
      RecordRelocInfo(RelocInfo::NEAR_BUILTIN_ENTRY);
      bl(static_cast<int>(builtin));
      set_pc_for_safepoint();
      break;
    }
    case BuiltinCallJumpMode::kIndirect: {
      LoadEntryFromBuiltin(builtin, temp);
      Call(temp);
      break;
    }
    case BuiltinCallJumpMode::kForMksnapshot: {
      if (options().use_pc_relative_calls_and_jumps_for_mksnapshot) {
        Handle<Code> code = isolate()->builtins()->code_handle(builtin);
        int32_t code_target_index = AddCodeTarget(code);
        RecordRelocInfo(RelocInfo::RELATIVE_CODE_TARGET);
        bl(code_target_index);
        set_pc_for_safepoint();
      } else {
        LoadEntryFromBuiltin(builtin, temp);
        Call(temp);
      }
      break;
    }
  }
}

void MacroAssembler::TailCallBuiltin(Builtin builtin, Condition cond,
                                     Register type, Operand range) {
  if (cond != cc_always) {
    Label done;
    Branch(&done, NegateCondition(cond), type, range);
    TailCallBuiltin(builtin);
    bind(&done);
  } else {
    TailCallBuiltin(builtin);
  }
}

void MacroAssembler::TailCallBuiltin(Builtin builtin) {
  ASM_CODE_COMMENT_STRING(this,
                          CommentForOffHeapTrampoline("tail call", builtin));
  BlockTrampolinePoolScope block_trampoline_pool(this);
  UseScratchRegisterScope temps(this);
  Register temp = temps.Acquire();

  switch (options().builtin_call_jump_mode) {
    case BuiltinCallJumpMode::kAbsolute: {
      li(temp, Operand(BuiltinEntry(builtin), RelocInfo::OFF_HEAP_TARGET));
      Jump(temp);
      break;
    }
    case BuiltinCallJumpMode::kIndirect: {
      LoadEntryFromBuiltin(builtin, temp);
      Jump(temp);
      break;
    }
    case BuiltinCallJumpMode::kPCRelative: {
      RecordRelocInfo(RelocInfo::NEAR_BUILTIN_ENTRY);
      b(static_cast<int>(builtin));
      break;
    }
    case BuiltinCallJumpMode::kForMksnapshot: {
      if (options().use_pc_relative_calls_and_jumps_for_mksnapshot) {
        Handle<Code> code = isolate()->builtins()->code_handle(builtin);
        int32_t code_target_index = AddCodeTarget(code);
        RecordRelocInfo(RelocInfo::RELATIVE_CODE_TARGET);
        b(code_target_index);
      } else {
        LoadEntryFromBuiltin(builtin, temp);
        Jump(temp);
      }
      break;
    }
  }
}

void MacroAssembler::StoreReturnAddressAndCall(Register target) {
  ASM_CODE_COMMENT(this);
  // This generates the final instruction sequence for calls to C functions
  // once an exit frame has been constructed.
  //
  // Note that this assumes the caller code (i.e. the InstructionStream object
  // currently being generated) is immovable or that the callee function cannot
  // trigger GC, since the callee function will return to it.

  Assembler::BlockTrampolinePoolScope block_trampoline_pool(this);
  static constexpr int kNumInstructionsToJump = 2;
  Label find_ra;
  // Adjust the value in ra to point to the correct return location, 2nd
  // instruction past the real call into C code (the jirl)), and push it.
  // This is the return address of the exit frame.
  pcaddi(ra, kNumInstructionsToJump + 1);
  bind(&find_ra);

  // This spot was reserved in EnterExitFrame.
  St_d(ra, MemOperand(sp, 0));
  // Stack is still aligned.

  // Call the C routine.
  jirl(ra, target, 0);
  // Make sure the stored 'ra' points to this position.
  DCHECK_EQ(kNumInstructionsToJump, InstructionsGeneratedSince(&find_ra));
}

void MacroAssembler::DropArguments(Register count) {
  Alsl_d(sp, count, sp, kSystemPointerSizeLog2);
}

void MacroAssembler::DropArgumentsAndPushNewReceiver(Register argc,
                                                     Register receiver) {
  DCHECK(!AreAliased(argc, receiver));
  DropArguments(argc);
  Push(receiver);
}

void MacroAssembler::Ret(Condition cond, Register rj, const Operand& rk) {
  Jump(ra, cond, rj, rk);
}

void MacroAssembler::Drop(int count, Condition cond, Register reg,
                          const Operand& op) {
  if (count <= 0) {
    return;
  }

  Label skip;

  if (cond != al) {
    Branch(&skip, NegateCondition(cond), reg, op);
  }

  Add_d(sp, sp, Operand(count * kSystemPointerSize));

  if (cond != al) {
    bind(&skip);
  }
}

void MacroAssembler::Swap(Register reg1, Register reg2, Register scratch) {
  if (scratch == no_reg) {
    Xor(reg1, reg1, Operand(reg2));
    Xor(reg2, reg2, Operand(reg1));
    Xor(reg1, reg1, Operand(reg2));
  } else {
    mov(scratch, reg1);
    mov(reg1, reg2);
    mov(reg2, scratch);
  }
}

void MacroAssembler::Call(Label* target) {
  BlockTrampolinePoolScope block_trampoline_pool(this);
  Branch(target, true);
  set_pc_for_safepoint();
}

void MacroAssembler::Switch(Register scratch, Register value,
                            int case_value_base, Label** labels,
                            int num_labels) {
  Register table = scratch;
  Label fallthrough, jump_table;
  if (case_value_base != 0) {
    Sub_d(value, value, Operand(case_value_base));
  }
  Branch(&fallthrough, uge, value, Operand(num_labels));
  LoadLabelRelative(table, &jump_table);
  Alsl_d(table, value, table, kSystemPointerSizeLog2);
  Ld_d(table, MemOperand(table, 0));
  Jump(table);
  // Calculate label area size and let MASM know that it will be impossible to
  // create the trampoline within the range. That forces MASM to create the
  // trampoline right here if necessary, i.e. if label area is too large and
  // all unbound forward branches cannot be bound over it.

  static constexpr int mask = kInstrSize - 1;
  int aligned_label_area_size = num_labels * kUIntptrSize + kSystemPointerSize;
  int instructions_per_label_area =
      ((aligned_label_area_size + mask) & ~mask) >> kInstrSizeLog2;
  BlockTrampolinePoolFor(instructions_per_label_area);
  // Emit the jump table inline, under the assumption that it's not too big.
  Align(kSystemPointerSize);
  bind(&jump_table);
  for (int i = 0; i < num_labels; ++i) {
    dd(labels[i]);
  }
  bind(&fallthrough);
}

void MacroAssembler::Push(Tagged<Smi> smi) {
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  li(scratch, Operand(smi));
  Push(scratch);
}

void MacroAssembler::Push(Tagged<TaggedIndex> index) {
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  li(scratch, Operand(static_cast<int32_t>(index.ptr())));
  Push(scratch);
}

void MacroAssembler::Push(Handle<HeapObject> handle) {
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  li(scratch, Operand(handle));
  Push(scratch);
}

void MacroAssembler::PushArray(Register array, Register size, Register scratch,
                               Register scratch2, PushArrayOrder order) {
  DCHECK(!AreAliased(array, size, scratch, scratch2));
  Label loop, entry;
  if (order == PushArrayOrder::kReverse) {
    mov(scratch, zero_reg);
    jmp(&entry);
    bind(&loop);
    Alsl_d(scratch2, scratch, array, kSystemPointerSizeLog2);
    Ld_d(scratch2, MemOperand(scratch2, 0));
    Push(scratch2);
    Add_d(scratch, scratch, Operand(1));
    bind(&entry);
    Branch(&loop, less, scratch, Operand(size));
  } else {
    mov(scratch, size);
    jmp(&entry);
    bind(&loop);
    Alsl_d(scratch2, scratch, array, kSystemPointerSizeLog2);
    Ld_d(scratch2, MemOperand(scratch2, 0));
    Push(scratch2);
    bind(&entry);
    Add_d(scratch, scratch, Operand(-1));
    Branch(&loop, greater_equal, scratch, Operand(zero_reg));
  }
}

// ---------------------------------------------------------------------------
// Exception handling.

void MacroAssembler::PushStackHandler() {
  // Adjust this code if not the case.
  static_assert(StackHandlerConstants::kSize == 2 * kSystemPointerSize);
  static_assert(StackHandlerConstants::kNextOffset == 0 * kSystemPointerSize);

  Push(Smi::zero());  // Padding.

  // Link the current handler as the next handler.
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  Ld_d(scratch, AsMemOperand(IsolateFieldId::kHandler));
  Push(scratch);

  // Set this new handler as the current one.
  St_d(sp, AsMemOperand(IsolateFieldId::kHandler));
}

void MacroAssembler::PopStackHandler() {
  static_assert(StackHandlerConstants::kNextOffset == 0);
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  Pop(scratch);
  Add_d(sp, sp,
        Operand(static_cast<int64_t>(StackHandlerConstants::kSize -
                                     kSystemPointerSize)));
  St_d(scratch, AsMemOperand(IsolateFieldId::kHandler));
}

void MacroAssembler::FPUCanonicalizeNaN(const DoubleRegister dst,
                                        const DoubleRegister src) {
  fsub_d(dst, src, kDoubleRegZero);
}

// -----------------------------------------------------------------------------
// JavaScript invokes.

void MacroAssembler::LoadStackLimit(Register destination, StackLimitKind kind) {
  ASM_CODE_COMMENT(this);
  DCHECK(root_array_available());
  intptr_t offset = kind == StackLimitKind::kRealStackLimit
                        ? IsolateData::real_jslimit_offset()
                        : IsolateData::jslimit_offset();

  Ld_d(destination, MemOperand(kRootRegister, static_cast<int32_t>(offset)));
}

void MacroAssembler::StackOverflowCheck(Register num_args, Register scratch1,
                                        Register scratch2,
                                        Label* stack_overflow) {
  ASM_CODE_COMMENT(this);
  // Check the stack for overflow. We are not trying to catch
  // interruptions (e.g. debug break and preemption) here, so the "real stack
  // limit" is checked.

  // Check if the arguments is negative.
  slli_d(scratch2, num_args, kSystemPointerSizeLog2);
  Branch(stack_overflow, lt, scratch2, Operand(zero_reg));

  LoadStackLimit(scratch1, StackLimitKind::kRealStackLimit);
  // Make scratch1 the space we have left. The stack might already be overflowed
  // here which will cause scratch1 to become negative.
  sub_d(scratch1, sp, scratch1);
  // Check if the arguments will overflow the stack.
  // Signed comparison.
  Branch(stack_overflow, le, scratch1, Operand(scratch2));
}

void MacroAssembler::TestCodeIsMarkedForDeoptimizationAndJump(
    Register code_data_container, Register scratch, Condition cond,
    Label* target) {
  Ld_wu(scratch, FieldMemOperand(code_data_container, Code::kFlagsOffset));
  And(scratch, scratch, Operand(1 << Code::kMarkedForDeoptimizationBit));
  Branch(target, cond, scratch, Operand(zero_reg));
}

void MacroAssembler::JumpIfCodeIsTurbofanned(Register code, Register scratch,
                                             Label* if_turbofanned) {
  Ld_wu(scratch, FieldMemOperand(code, Code::kFlagsOffset));
  And(scratch, scratch, Operand(1 << Code::kIsTurbofannedBit));
  Branch(if_turbofanned, ne, scratch, Operand(zero_reg));
}

Operand MacroAssembler::ClearedValue() const {
  return Operand(static_cast<int32_t>(i::kClearedWeakValue.ptr()));
}

// Must preserve s2: InvokeFunctionCode loads the code entry point into it
// before calling this.
void MacroAssembler::InvokePrologue(Register expected_parameter_count,
                                    Register actual_parameter_count,
                                    InvokeType type) {
  ASM_CODE_COMMENT(this);
  Label regular_invoke;

  //  a0: actual arguments count
  //  a1: function (passed through to callee)
  //  a2: expected arguments count

  DCHECK_EQ(actual_parameter_count, a0);
  DCHECK_EQ(expected_parameter_count, a2);

  // If overapplication or if the actual argument count is equal to the
  // formal parameter count, no need to push extra undefined values.
  sub_d(expected_parameter_count, expected_parameter_count,
        actual_parameter_count);
  Branch(&regular_invoke, le, expected_parameter_count, Operand(zero_reg));

  Label stack_overflow;
  StackOverflowCheck(expected_parameter_count, t0, t1, &stack_overflow);
  // Underapplication. Move the arguments already in the stack, including the
  // receiver and the return address.
  {
    Label copy;
    Register src = a6, dest = a7;
    mov(src, sp);
    slli_d(t0, expected_parameter_count, kSystemPointerSizeLog2);
    Sub_d(sp, sp, Operand(t0));
    // Update stack pointer.
    mov(dest, sp);
    mov(t0, actual_parameter_count);
    bind(&copy);
    Ld_d(t1, MemOperand(src, 0));
    St_d(t1, MemOperand(dest, 0));
    Sub_d(t0, t0, Operand(1));
    Add_d(src, src, Operand(kSystemPointerSize));
    Add_d(dest, dest, Operand(kSystemPointerSize));
    Branch(&copy, gt, t0, Operand(zero_reg));
  }

  // Fill remaining expected arguments with undefined values.
  LoadRoot(t0, RootIndex::kUndefinedValue);
  {
    Label loop;
    bind(&loop);
    St_d(t0, MemOperand(a7, 0));
    Sub_d(expected_parameter_count, expected_parameter_count, Operand(1));
    Add_d(a7, a7, Operand(kSystemPointerSize));
    Branch(&loop, gt, expected_parameter_count, Operand(zero_reg));
  }
  b(&regular_invoke);

  bind(&stack_overflow);
  {
    FrameScope frame(
        this, has_frame() ? StackFrame::NO_FRAME_TYPE : StackFrame::INTERNAL);
    CallRuntime(Runtime::kThrowStackOverflow);
    break_(0xCC);
  }

  bind(&regular_invoke);
}

void MacroAssembler::CallDebugOnFunctionCall(Register fun, Register new_target,
                                             Register dispatch_handle,
                                             Register actual_parameter_count) {
  DCHECK(!AreAliased(t0, fun, new_target, dispatch_handle,
                     actual_parameter_count));
  // Load receiver to pass it later to DebugOnFunctionCall hook.
  LoadReceiver(t0);
  FrameScope frame(
      this, has_frame() ? StackFrame::NO_FRAME_TYPE : StackFrame::INTERNAL);

  // We must not Smi-tag the dispatch handle, because its top bits are
  // meaningful; and we also don't need to, because its low bits are zero.
  static_assert(kJSDispatchHandleShift >= 1);
  SmiTag(actual_parameter_count);

  if (new_target.is_valid()) {
    Push(dispatch_handle, actual_parameter_count, new_target, fun);
  } else {
    Push(dispatch_handle, actual_parameter_count, fun);
  }

  Push(fun, t0);
  CallRuntime(Runtime::kDebugOnFunctionCall);

  if (new_target.is_valid()) {
    Pop(dispatch_handle, actual_parameter_count, new_target, fun);
  } else {
    Pop(dispatch_handle, actual_parameter_count, fun);
  }

  SmiUntag(actual_parameter_count);
}

void MacroAssembler::InvokeFunction(
    Register function, Register actual_parameter_count, InvokeType type,
    ArgumentAdaptionMode argument_adaption_mode) {
  ASM_CODE_COMMENT(this);
  // You can't call a function without a valid frame.
  DCHECK(type == InvokeType::kJump || has_frame());

  // Contract with called JS functions requires that function is passed in a1.
  // (See FullCodeGenerator::Generate().)
  DCHECK_EQ(function, a1);

  // Set up the context.
  LoadTaggedField(cp,
                  FieldMemOperand(function, offsetof(JSFunction, context_)));

  InvokeFunctionCode(function, no_reg, actual_parameter_count, type,
                     argument_adaption_mode);
}

void MacroAssembler::InvokeFunctionWithNewTarget(
    Register function, Register new_target, Register actual_parameter_count,
    InvokeType type) {
  ASM_CODE_COMMENT(this);
  // You can't call a function without a valid frame.
  DCHECK(type == InvokeType::kJump || has_frame());

  // Contract with called JS functions requires that function is passed in a1.
  // (See FullCodeGenerator::Generate().)
  DCHECK_EQ(function, a1);

  LoadTaggedField(cp,
                  FieldMemOperand(function, offsetof(JSFunction, context_)));

  InvokeFunctionCode(function, new_target, actual_parameter_count, type);
}

void MacroAssembler::InvokeFunctionCode(
    Register function, Register new_target, Register actual_parameter_count,
    InvokeType type, ArgumentAdaptionMode argument_adaption_mode) {
  ASM_CODE_COMMENT(this);
  // You can't call a function without a valid frame.
  DCHECK_IMPLIES(type == InvokeType::kCall, has_frame());
  DCHECK_EQ(function, a1);
  DCHECK_IMPLIES(new_target.is_valid(), new_target == a3);

  Register dispatch_handle = kJavaScriptCallDispatchHandleRegister;
  Ld_wu(dispatch_handle,
        FieldMemOperand(function, offsetof(JSFunction, dispatch_handle_)));

  // On function call, call into the debugger if necessary.
  Label debug_hook, continue_after_hook;
  {
    li(t0, ExternalReference::debug_hook_on_function_call_address(isolate()));
    Ld_b(t0, MemOperand(t0, 0));
    BranchShort(&debug_hook, ne, t0, Operand(zero_reg));
  }
  bind(&continue_after_hook);

  // Clear the new.target register if not given.
  if (!new_target.is_valid()) {
    LoadRoot(a3, RootIndex::kUndefinedValue);
  }

  // We call indirectly through the code field in the function to
  // allow recompilation to take effect without changing any of the
  // call sites.
  Register scratch = s1;
  if (argument_adaption_mode == ArgumentAdaptionMode::kAdapt) {
    // InvokePrologue clobbers a2 but preserves s2.
    Register expected_parameter_count = a2;
    Register entrypoint = s2;
    LoadEntrypointAndParameterCountFromJSDispatchTable(
        entrypoint, expected_parameter_count, dispatch_handle, scratch);
    InvokePrologue(expected_parameter_count, actual_parameter_count, type);
    if (v8_flags.debug_code) {
      Register reloaded_entrypoint = expected_parameter_count;
      LoadEntrypointFromJSDispatchTable(reloaded_entrypoint, dispatch_handle,
                                        scratch);
      Check(eq, AbortReason::kWrongFunctionCodeStart, entrypoint,
            Operand(reloaded_entrypoint));
    }
    mov(kJavaScriptCallCodeStartRegister, entrypoint);
  } else {
    LoadEntrypointFromJSDispatchTable(kJavaScriptCallCodeStartRegister,
                                      dispatch_handle, scratch);
  }
  Label done;
  switch (type) {
    case InvokeType::kCall:
      Call(kJavaScriptCallCodeStartRegister);
      Branch(&done);
      break;
    case InvokeType::kJump:
      // The tail jump does not return, so jumping to `done` here would be
      // unreachable dead code.
      Jump(kJavaScriptCallCodeStartRegister);
      break;
  }

  // Deferred debug hook.
  bind(&debug_hook);
  CallDebugOnFunctionCall(function, new_target, dispatch_handle,
                          actual_parameter_count);
  Branch(&continue_after_hook);

  bind(&done);
}

// ---------------------------------------------------------------------------
// Support functions.

#if V8_STATIC_ROOTS_BOOL
void MacroAssembler::BranchInstanceTypeWithUniqueCompressedMap(
    Label* target, Condition cc, Register map, Register scratch,
    InstanceType type) {
  std::optional<RootIndex> expected =
      InstanceTypeChecker::UniqueMapOfInstanceType(type);
  CHECK(expected);
  Tagged_t expected_ptr = ReadOnlyRootPtr(*expected);
  UseScratchRegisterScope temps(this);
  if (scratch == Register::no_reg()) {
    scratch = temps.Acquire();
  }
  DCHECK_NE(map, scratch);
  li(scratch, Operand(expected_ptr));
  // Map and expected_ptr both are 32-bit values that are sign-extended.
  Branch(target, cc, map, Operand(scratch));
}

void MacroAssembler::BranchObjectTypeFast(Label* target, Condition cc,
                                          Register object,
                                          Register compressed_map_scratch,
                                          InstanceType type) {
  ASM_CODE_COMMENT(this);
  CHECK(InstanceTypeChecker::UniqueMapOfInstanceType(type));
  LoadCompressedMap(compressed_map_scratch, object);
  BranchInstanceTypeWithUniqueCompressedMap(target, cc, compressed_map_scratch,
                                            Register::no_reg(), type);
}
#endif  // V8_STATIC_ROOTS_BOOL

void MacroAssembler::GetObjectType(Register object, Register map,
                                   Register type_reg) {
  ASM_CODE_COMMENT(this);
  LoadMap(map, object);
  Ld_hu(type_reg, FieldMemOperand(map, offsetof(Map, instance_type_)));
}

void MacroAssembler::GetInstanceTypeRange(Register map, Register type_reg,
                                          InstanceType lower_limit,
                                          Register range) {
  Ld_hu(type_reg, FieldMemOperand(map, offsetof(Map, instance_type_)));
  if (lower_limit != 0 || type_reg != range) {
    Sub_d(range, type_reg, Operand(lower_limit));
  }
}

// -----------------------------------------------------------------------------
// Runtime calls.

void MacroAssembler::AddOverflow_d(Register dst, Register left,
                                   const Operand& right, Register overflow) {
  ASM_CODE_COMMENT(this);
  BlockTrampolinePoolScope block_trampoline_pool(this);
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  if (!right.is_reg()) {
    int64_t imm = right.immediate();
    DCHECK(!AreAliased(overflow, dst));
    if (dst == left) {
      mov(scratch, left);
      left = scratch;
    }
    Add_d(dst, left, right);
    if (imm > 0) {
      Slt(overflow, dst, left);
    } else {
      Sgt(overflow, dst, left);
    }
    return;
  }

  Register right_reg = right.rm();
  Register scratch2 = temps.Acquire();
  DCHECK(left != scratch && right_reg != scratch && dst != scratch &&
         overflow != scratch);
  DCHECK(left != scratch2 && right_reg != scratch2 && dst != scratch2 &&
         overflow != scratch2);

  if (dst != left) {
    slti(scratch, right_reg, 0);
    add_d(dst, left, right_reg);
    slt(scratch2, dst, left);
    xor_(overflow, scratch, scratch2);
  } else if (left != right_reg) {
    // dst == left
    slti(scratch, left, 0);
    add_d(dst, right_reg, left);
    slt(scratch2, dst, right_reg);
    xor_(overflow, scratch, scratch2);
  } else {
    // dst == left == right_reg
    add_d(scratch2, left, left);
    xor_(overflow, scratch2, left);
    slti(overflow, overflow, 0);
    mov(dst, scratch2);
  }
}

void MacroAssembler::SubOverflow_d(Register dst, Register left,
                                   const Operand& right, Register overflow) {
  ASM_CODE_COMMENT(this);
  BlockTrampolinePoolScope block_trampoline_pool(this);
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  if (!right.is_reg()) {
    int64_t imm = right.immediate();
    if (dst == left) {
      mov(scratch, left);
      left = scratch;
    }
    Sub_d(dst, left, right);
    if (imm < 0) {
      Slt(overflow, dst, left);
    } else {
      Sgt(overflow, dst, left);
    }
    return;
  }

  Register right_reg = right.rm();
  Register scratch2 = temps.Acquire();
  DCHECK(left != scratch2 && right_reg != scratch2 && dst != scratch2 &&
         overflow != scratch2);

  slt(scratch2, left, right_reg);
  sub_d(dst, left, right_reg);
  slti(overflow, dst, 0);
  xor_(overflow, overflow, scratch2);
}

void MacroAssembler::MulOverflow_w(Register dst, Register left,
                                   const Operand& right, Register overflow) {
  ASM_CODE_COMMENT(this);
  BlockTrampolinePoolScope block_trampoline_pool(this);
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  Register scratch2 = temps.Acquire();
  Register right_reg = no_reg;
  if (!right.is_reg()) {
    li(scratch, Operand(right));
    right_reg = scratch;
  } else {
    right_reg = right.rm();
  }

  DCHECK(dst != scratch2);

  mulw_d_w(scratch2, left, right_reg);
  slli_w(dst, scratch2, 0);
  xor_(scratch2, scratch2, dst);
  sltu(overflow, zero_reg, scratch2);
}

void MacroAssembler::MulOverflow_d(Register dst, Register left,
                                   const Operand& right, Register overflow) {
  ASM_CODE_COMMENT(this);
  BlockTrampolinePoolScope block_trampoline_pool(this);
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  Register scratch2 = temps.Acquire();
  Register right_reg = no_reg;
  if (!right.is_reg()) {
    li(scratch, Operand(right));
    right_reg = scratch;
  } else {
    right_reg = right.rm();
  }

  DCHECK(left != scratch2 && right_reg != scratch2 && dst != scratch2 &&
         overflow != scratch2);

  Mulh_d(scratch2, left, right_reg);
  Mul_d(dst, left, right_reg);

  srai_d(overflow, dst, 63);
  xor_(overflow, overflow, scratch2);
  sltu(overflow, zero_reg, overflow);
}

void MacroAssembler::CallRuntime(const Runtime::Function* f,
                                 int num_arguments) {
  ASM_CODE_COMMENT(this);
  // All parameters are on the stack. v0 has the return value after call.

  // If the expected number of arguments of the runtime function is
  // constant, we check that the actual number of arguments match the
  // expectation.
  CHECK(f->nargs < 0 || f->nargs == num_arguments);

  // TODO(1236192): Most runtime routines don't need the number of
  // arguments passed in because it is constant. At some point we
  // should remove this need and make the runtime routine entry code
  // smarter.
  PrepareCEntryArgs(num_arguments);
  PrepareCEntryFunction(ExternalReference::Create(f));
  bool switch_to_central_stack = options().is_wasm;
  CallBuiltin(Builtins::RuntimeCEntry(f->result_size, switch_to_central_stack));
}

void MacroAssembler::TailCallRuntime(Runtime::FunctionId fid) {
  ASM_CODE_COMMENT(this);
  const Runtime::Function* function = Runtime::FunctionForId(fid);
  DCHECK_EQ(1, function->result_size);
  if (function->nargs >= 0) {
    PrepareCEntryArgs(function->nargs);
  }
  JumpToExternalReference(ExternalReference::Create(fid));
}

void MacroAssembler::JumpToExternalReference(const ExternalReference& builtin,
                                             bool builtin_exit_frame) {
  PrepareCEntryFunction(builtin);
  TailCallBuiltin(Builtins::CEntry(1, ArgvMode::kStack, builtin_exit_frame));
}

void MacroAssembler::LoadWeakValue(Register out, Register in,
                                   Label* target_if_cleared) {
  CompareTaggedAndBranch(target_if_cleared, eq, in,
                         Operand(kClearedWeakHeapObjectLower32));
  And(out, in, Operand(~kWeakHeapObjectMask));
}

void MacroAssembler::EmitIncrementCounter(StatsCounter* counter, int value,
                                          Register scratch1,
                                          Register scratch2) {
  DCHECK_GT(value, 0);
  if (v8_flags.native_code_counters && counter->Enabled()) {
    ASM_CODE_COMMENT(this);
    // This operation has to be exactly 32-bit wide in case the external
    // reference table redirects the counter to a uint32_t dummy_stats_counter_
    // field.
    li(scratch2, ExternalReference::Create(counter));
    Ld_w(scratch1, MemOperand(scratch2, 0));
    Add_w(scratch1, scratch1, Operand(value));
    St_w(scratch1, MemOperand(scratch2, 0));
  }
}

void MacroAssembler::EmitDecrementCounter(StatsCounter* counter, int value,
                                          Register scratch1,
                                          Register scratch2) {
  DCHECK_GT(value, 0);
  if (v8_flags.native_code_counters && counter->Enabled()) {
    ASM_CODE_COMMENT(this);
    // This operation has to be exactly 32-bit wide in case the external
    // reference table redirects the counter to a uint32_t dummy_stats_counter_
    // field.
    li(scratch2, ExternalReference::Create(counter));
    Ld_w(scratch1, MemOperand(scratch2, 0));
    Sub_w(scratch1, scratch1, Operand(value));
    St_w(scratch1, MemOperand(scratch2, 0));
  }
}

// -----------------------------------------------------------------------------
// Debugging.

void MacroAssembler::Trap() { stop(); }
void MacroAssembler::DebugBreak() { stop(); }

void MacroAssembler::Check(Condition cc, AbortReason reason, Register rj,
                           Operand rk) {
  Label L;
  Branch(&L, cc, rj, rk);
  Abort(reason);
  // Will not return here.
  bind(&L);
}

void MacroAssembler::SbxCheck(Condition cc, AbortReason reason, Register rj,
                              Operand rk) {
  Check(cc, reason, rj, rk);
}

void MacroAssembler::Abort(AbortReason reason) {
  ASM_CODE_COMMENT(this);
  if (v8_flags.code_comments) {
    RecordComment("Abort message:", SourceLocation{});
    RecordComment(GetAbortReason(reason), SourceLocation{});
  }

  // Without debug code, save the code size and just trap.
  if (!v8_flags.debug_code || v8_flags.trap_on_abort) {
    stop();
    return;
  }

  if (should_abort_hard()) {
    // We don't care if we constructed a frame. Just pretend we did.
    FrameScope assume_frame(this, StackFrame::NO_FRAME_TYPE);
    PrepareCallCFunction(1, a0);
    li(a0, Operand(static_cast<int>(reason)));
    li(a1, ExternalReference::abort_with_reason());
    // Use Call directly to avoid any unneeded overhead. The function won't
    // return anyway.
    Call(a1);
    return;
  }

  Label abort_start;
  bind(&abort_start);

  Move(a0, Smi::FromInt(static_cast<int>(reason)));

  {
    // We don't actually want to generate a pile of code for this, so just
    // claim there is a stack frame, without generating one.
    FrameScope scope(this, StackFrame::NO_FRAME_TYPE);
    if (root_array_available()) {
      UseScratchRegisterScope temps(this);
      Register scratch = temps.Acquire();
      // Generate an indirect call via builtins entry table here in order to
      // ensure that the interpreter_entry_return_pc_offset is the same for
      // InterpreterEntryTrampoline and InterpreterEntryTrampolineForProfiling
      // when v8_flags.debug_code is enabled.
      LoadEntryFromBuiltin(Builtin::kAbort, scratch);
      Call(scratch);
    } else {
      CallBuiltin(Builtin::kAbort);
    }
  }

  // Will not return here.
  if (is_trampoline_pool_blocked()) {
    // If the calling code cares about the exact number of
    // instructions generated, we insert padding here to keep the size
    // of the Abort macro constant.
    // Currently in debug mode with debug_code enabled the number of
    // generated instructions is 10, so we use this as a maximum value.
    static const int kExpectedAbortInstructions = 10;
    int abort_instructions = InstructionsGeneratedSince(&abort_start);
    DCHECK_LE(abort_instructions, kExpectedAbortInstructions);
    while (abort_instructions++ < kExpectedAbortInstructions) {
      nop();
    }
  }
}

void MacroAssembler::LoadMap(Register destination, Register object) {
  ASM_CODE_COMMENT(this);
  LoadTaggedField(destination,
                  FieldMemOperand(object, offsetof(HeapObject, map_)));
}

void MacroAssembler::LoadCompressedMap(Register dst, Register object) {
  ASM_CODE_COMMENT(this);
  Ld_w(dst, FieldMemOperand(object, offsetof(HeapObject, map_)));
}

void MacroAssembler::LoadFeedbackCell(Register dst, Register closure) {
  LoadTaggedField(
      dst, FieldMemOperand(closure, offsetof(JSFunction, feedback_cell_)));
}

void MacroAssembler::LoadFeedbackVectorFromCell(Register dst,
                                                Register feedback_cell,
                                                Register scratch,
                                                Label* fbv_undef) {
  Label done;
  LoadTaggedField(
      dst, FieldMemOperand(feedback_cell, offsetof(FeedbackCell, value_)));

  // Check if feedback vector is valid.
  LoadTaggedField(scratch, FieldMemOperand(dst, offsetof(HeapObject, map_)));
  Ld_hu(scratch, FieldMemOperand(scratch, offsetof(Map, instance_type_)));
  Branch(&done, eq, scratch, Operand(FEEDBACK_VECTOR_TYPE));

  // Not valid, load undefined.
  LoadRoot(dst, RootIndex::kUndefinedValue);
  Branch(fbv_undef);

  bind(&done);
}

void MacroAssembler::LoadFeedbackVector(Register dst, Register closure,
                                        Register scratch, Label* fbv_undef) {
  LoadFeedbackCell(dst, closure);
  LoadFeedbackVectorFromCell(dst, dst, scratch, fbv_undef);
}

void MacroAssembler::LoadInterpreterDataBytecodeArray(
    Register destination, Register interpreter_data) {
  LoadProtectedPointerField(
      destination, FieldMemOperand(interpreter_data,
                                   offsetof(InterpreterData, bytecode_array_)));
}

void MacroAssembler::LoadInterpreterDataInterpreterTrampoline(
    Register destination, Register interpreter_data) {
  LoadProtectedPointerField(
      destination,
      FieldMemOperand(interpreter_data,
                      offsetof(InterpreterData, interpreter_trampoline_)));
}

void MacroAssembler::LoadNativeContextSlot(Register dst, int index) {
  LoadMap(dst, cp);
  LoadTaggedField(
      dst,
      FieldMemOperand(
          dst, offsetof(Map, constructor_or_back_pointer_or_native_context_)));
  LoadTaggedField(dst, MemOperand(dst, Context::SlotOffset(index)));
}

void MacroAssembler::TryLoadOptimizedOsrCode(Register scratch_and_result,
                                             CodeKind min_opt_level,
                                             Register feedback_vector,
                                             FeedbackSlot slot,
                                             Label* on_result,
                                             Label::Distance) {
  ASM_CODE_COMMENT(this);
  Label fallthrough, clear_slot;
  LoadTaggedField(
      scratch_and_result,
      FieldMemOperand(feedback_vector,
                      FeedbackVector::OffsetOfElementAt(slot.ToInt())));
  LoadWeakValue(scratch_and_result, scratch_and_result, &fallthrough);
  // Is it marked_for_deoptimization? If yes, clear the slot.
  {
    UseScratchRegisterScope temps(this);

    // The entry references a CodeWrapper object. Unwrap it now.
    LoadCodePointerField(
        scratch_and_result,
        FieldMemOperand(scratch_and_result, offsetof(CodeWrapper, code_)));

    Register scratch = temps.Acquire();
    TestCodeIsMarkedForDeoptimizationAndJump(scratch_and_result, scratch, ne,
                                             &clear_slot);
    if (min_opt_level == CodeKind::TURBOFAN_JS) {
      JumpIfCodeIsTurbofanned(scratch_and_result, scratch, on_result);
      jmp(&fallthrough);
    } else {
      DCHECK_EQ(min_opt_level, CodeKind::MAGLEV);
      jmp(on_result);
    }
  }

  bind(&clear_slot);
  li(scratch_and_result, ClearedValue());
  StoreTaggedField(
      scratch_and_result,
      FieldMemOperand(feedback_vector,
                      FeedbackVector::OffsetOfElementAt(slot.ToInt())));

  bind(&fallthrough);
  mov(scratch_and_result, zero_reg);
}

void MacroAssembler::StubPrologue(StackFrame::Type type) {
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  li(scratch, Operand(StackFrame::TypeToMarker(type)));
  PushCommonFrame(scratch);
}

void MacroAssembler::Prologue() {
#ifdef V8_ENABLE_SANDBOX
  // Ensure the pushed context is inside the pointer compression cage so an
  // uncaged Smi cannot forge a StackFrame::Type marker at kContextOffset.
  DecompressTagged(kContextRegister, kContextRegister);
#endif  // V8_ENABLE_SANDBOX
  PushStandardFrame(a1);
}

void MacroAssembler::EnterFrame(StackFrame::Type type) {
  ASM_CODE_COMMENT(this);
  BlockTrampolinePoolScope block_trampoline_pool(this);
  Push(ra, fp);
  Move(fp, sp);
  if (!StackFrame::IsJavaScript(type)) {
    li(kScratchReg, Operand(StackFrame::TypeToMarker(type)));
    Push(kScratchReg);
  }
#if V8_ENABLE_WEBASSEMBLY
  if (type == StackFrame::WASM || type == StackFrame::WASM_LIFTOFF_SETUP) {
    Push(kWasmImplicitArgRegister);
  }
#endif  // V8_ENABLE_WEBASSEMBLY
}

void MacroAssembler::LeaveFrame(StackFrame::Type type) {
  ASM_CODE_COMMENT(this);
  Move(sp, fp);
  Pop(ra, fp);
}

void MacroAssembler::EnterExitFrame(Register scratch, int stack_space,
                                    StackFrame::Type frame_type) {
  ASM_CODE_COMMENT(this);
  DCHECK(frame_type == StackFrame::EXIT ||
         frame_type == StackFrame::BUILTIN_EXIT ||
         frame_type == StackFrame::API_NAMED_ACCESSOR_EXIT ||
         frame_type == StackFrame::API_CALLBACK_EXIT);

  // Set up the frame structure on the stack.
  static_assert(2 * kSystemPointerSize ==
                ExitFrameConstants::kCallerSPDisplacement);
  static_assert(1 * kSystemPointerSize == ExitFrameConstants::kCallerPCOffset);
  static_assert(0 * kSystemPointerSize == ExitFrameConstants::kCallerFPOffset);

  // This is how the stack will look:
  // fp + 2 (==kCallerSPDisplacement) - old stack's end
  // [fp + 1 (==kCallerPCOffset)] - saved old ra
  // [fp + 0 (==kCallerFPOffset)] - saved old fp
  // [fp - 1 frame_type Smi
  // [fp - 2 (==kSPOffset)] - sp of the called function
  // fp - (2 + stack_space + alignment) == sp == [fp - kSPOffset] - top of the
  //   new stack (will contain saved ra)

  // Save registers and reserve room for saved entry sp.
  addi_d(sp, sp,
         -2 * kSystemPointerSize - ExitFrameConstants::kFixedFrameSizeFromFp);
  St_d(ra, MemOperand(sp, 3 * kSystemPointerSize));
  St_d(fp, MemOperand(sp, 2 * kSystemPointerSize));
  li(scratch, Operand(StackFrame::TypeToMarker(frame_type)));
  St_d(scratch, MemOperand(sp, 1 * kSystemPointerSize));

  // Set up new frame pointer.
  addi_d(fp, sp, ExitFrameConstants::kFixedFrameSizeFromFp);

  if (v8_flags.debug_code) {
    St_d(zero_reg, MemOperand(fp, ExitFrameConstants::kSPOffset));
  }

  // Save the frame pointer and the context in top.
  St_d(fp, AsMemOperand(IsolateFieldId::kCEntryFP));
  St_d(cp, AsMemOperand(IsolateFieldId::kContext));

  const int frame_alignment = MacroAssembler::ActivationFrameAlignment();

  // Reserve place for the return address, stack space and align the frame
  // preparing for calling the runtime function.
  DCHECK_GE(stack_space, 0);
  Sub_d(sp, sp, Operand((stack_space + 1) * kSystemPointerSize));
  if (frame_alignment > 0) {
    DCHECK(base::bits::IsPowerOfTwo(frame_alignment));
    And(sp, sp, Operand(-frame_alignment));  // Align stack.
  }

  // Set the exit frame sp value to point just before the return address
  // location.
  addi_d(scratch, sp, kSystemPointerSize);
  St_d(scratch, MemOperand(fp, ExitFrameConstants::kSPOffset));
}

void MacroAssembler::LeaveExitFrame() {
  ASM_CODE_COMMENT(this);
  BlockTrampolinePoolScope block_trampoline_pool(this);

  // Restore current context from top and clear it in debug mode.
  Ld_d(cp, AsMemOperand(IsolateFieldId::kContext));

  if (v8_flags.debug_code) {
    static_assert(Context::kNoContext == 0);
    St_d(zero_reg, AsMemOperand(IsolateFieldId::kContext));
  }

  // Clear the top frame.
  St_d(zero_reg, AsMemOperand(IsolateFieldId::kCEntryFP));

  // Pop the arguments, restore registers, and return.
  mov(sp, fp);  // Respect ABI stack constraint.
  Ld_d(fp, MemOperand(sp, ExitFrameConstants::kCallerFPOffset));
  Ld_d(ra, MemOperand(sp, ExitFrameConstants::kCallerPCOffset));
  addi_d(sp, sp, 2 * kSystemPointerSize);
}

int MacroAssembler::ActivationFrameAlignment() {
#if V8_HOST_ARCH_LOONG64
  // Running on the real platform. Use the alignment as mandated by the local
  // environment.
  // Note: This will break if we ever start generating snapshots on one LOONG64
  // platform for another LOONG64 platform with a different alignment.
  return base::OS::ActivationFrameAlignment();
#else   // V8_HOST_ARCH_LOONG64
  // If we are using the simulator then we should always align to the expected
  // alignment. As the simulator is used to generate snapshots we do not know
  // if the target platform will need alignment, so this is controlled from a
  // flag.
  return v8_flags.sim_stack_alignment;
#endif  // V8_HOST_ARCH_LOONG64
}

void MacroAssembler::SmiUntag(Register dst, const MemOperand& src) {
  if (SmiValuesAre32Bits()) {
    Ld_w(dst, MemOperand(src.base(), SmiWordOffset(src.offset())));
  } else {
    DCHECK(SmiValuesAre31Bits());
    if (COMPRESS_POINTERS_BOOL) {
      Ld_w(dst, src);
    } else {
      Ld_d(dst, src);
    }
    SmiUntag(dst);
  }
}

void MacroAssembler::SmiUntagUnsigned(Register dst, const MemOperand& src) {
  if (SmiValuesAre32Bits()) {
    Ld_wu(dst, MemOperand(src.base(), SmiWordOffset(src.offset())));
  } else {
    DCHECK(SmiValuesAre31Bits());
    if (COMPRESS_POINTERS_BOOL) {
      Ld_wu(dst, src);
    } else {
      Ld_d(dst, src);
    }
    SmiUntagUnsigned(dst);
  }
}

void MacroAssembler::JumpIfSmi(Register value, Label* smi_label) {
  DCHECK_EQ(0, kSmiTag);
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  andi(scratch, value, kSmiTagMask);
  Branch(smi_label, eq, scratch, Operand(zero_reg));
}

void MacroAssembler::JumpIfNotSmi(Register value, Label* not_smi_label) {
  DCHECK_EQ(0, kSmiTag);
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  andi(scratch, value, kSmiTagMask);
  Branch(not_smi_label, ne, scratch, Operand(zero_reg));
}

void MacroAssembler::JumpIfObjectType(Label* target, Condition cc,
                                      Register object,
                                      InstanceType instance_type,
                                      Register scratch) {
  ASM_CODE_COMMENT(this);
  DCHECK(cc == eq || cc == ne);
  UseScratchRegisterScope temps(this);
  if (scratch == no_reg) {
    scratch = temps.Acquire();
  }
  if (V8_STATIC_ROOTS_BOOL) {
    if (std::optional<RootIndex> expected =
            InstanceTypeChecker::UniqueMapOfInstanceType(instance_type)) {
      Tagged_t ptr = ReadOnlyRootPtr(*expected);
      LoadCompressedMap(scratch, object);
      Branch(target, cc, scratch, Operand(ptr));
      return;
    }
  }
  GetObjectType(object, scratch, scratch);
  Branch(target, cc, scratch, Operand(instance_type));
}

void MacroAssembler::JumpIfJSAnyIsNotPrimitive(Register heap_object,
                                               Register scratch, Label* target,
                                               Label::Distance distance,
                                               Condition cc) {
  CHECK(cc == Condition::kUnsignedLessThan ||
        cc == Condition::kUnsignedGreaterThanEqual);
  if (V8_STATIC_ROOTS_BOOL) {
#ifdef DEBUG
    Label ok;
    LoadMap(scratch, heap_object);
    GetInstanceTypeRange(scratch, scratch, FIRST_JS_RECEIVER_TYPE, scratch);
    Branch(&ok, Condition::kUnsignedLessThanEqual, scratch,
           Operand(LAST_JS_RECEIVER_TYPE - FIRST_JS_RECEIVER_TYPE));

    LoadMap(scratch, heap_object);
    GetInstanceTypeRange(scratch, scratch, FIRST_PRIMITIVE_HEAP_OBJECT_TYPE,
                         scratch);
    Branch(&ok, Condition::kUnsignedLessThanEqual, scratch,
           Operand(LAST_PRIMITIVE_HEAP_OBJECT_TYPE -
                   FIRST_PRIMITIVE_HEAP_OBJECT_TYPE));

    Abort(AbortReason::kInvalidReceiver);
    bind(&ok);
#endif  // DEBUG

    // All primitive object's maps are allocated at the start of the read only
    // heap. Thus JS_RECEIVER's must have maps with larger (compressed)
    // addresses.
    LoadCompressedMap(scratch, heap_object);
    Branch(target, cc, scratch,
           Operand(InstanceTypeChecker::kNonJsReceiverMapLimit));
  } else {
    static_assert(LAST_JS_RECEIVER_TYPE == LAST_TYPE);
    GetObjectType(heap_object, scratch, scratch);
    Branch(target, cc, scratch, Operand(FIRST_JS_RECEIVER_TYPE));
  }
}

#ifdef V8_ENABLE_DEBUG_CODE

void MacroAssembler::Assert(Condition cc, AbortReason reason, Register rs,
                            Operand rk) {
  if (v8_flags.debug_code) Check(cc, reason, rs, rk);
}

void MacroAssembler::AssertJSAny(Register object, Register map_tmp,
                                 Register tmp, AbortReason abort_reason) {
  if (!v8_flags.debug_code) return;

  ASM_CODE_COMMENT(this);
  DCHECK(!AreAliased(object, map_tmp, tmp));
  Label ok;

  JumpIfSmi(object, &ok);

  GetObjectType(object, map_tmp, tmp);

  Branch(&ok, kUnsignedLessThanEqual, tmp, Operand(LAST_NAME_TYPE));

  Branch(&ok, kUnsignedGreaterThanEqual, tmp, Operand(FIRST_JS_RECEIVER_TYPE));

  Branch(&ok, kEqual, map_tmp, RootIndex::kHeapNumberMap);

  Branch(&ok, kEqual, map_tmp, RootIndex::kBigIntMap);

  Branch(&ok, kEqual, object, RootIndex::kUndefinedValue);

  Branch(&ok, kEqual, object, RootIndex::kTrueValue);

  Branch(&ok, kEqual, object, RootIndex::kFalseValue);

  Branch(&ok, kEqual, object, RootIndex::kNullValue);

  Abort(abort_reason);
  bind(&ok);
}

void MacroAssembler::AssertNotSmi(Register object, AbortReason reason) {
  if (!v8_flags.debug_code) return;
  ASM_CODE_COMMENT(this);
  static_assert(kSmiTag == 0);
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  andi(scratch, object, kSmiTagMask);
  Check(ne, reason, scratch, Operand(zero_reg));
}

void MacroAssembler::AssertSmi(Register object, AbortReason reason) {
  if (!v8_flags.debug_code) return;
  ASM_CODE_COMMENT(this);
  static_assert(kSmiTag == 0);
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  andi(scratch, object, kSmiTagMask);
  Check(eq, reason, scratch, Operand(zero_reg));
}

void MacroAssembler::AssertZeroExtended(Register int32_register) {
  if (!v8_flags.debug_code) return;
  ASM_CODE_COMMENT(this);
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  srli_d(scratch, int32_register, 32);
  Check(eq, AbortReason::k32BitValueInRegisterIsNotZeroExtended, scratch,
        Operand(zero_reg));
}

void MacroAssembler::AssertSignExtended(Register int32_register) {
  if (!v8_flags.debug_code) return;
  ASM_CODE_COMMENT(this);
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  slli_w(scratch, int32_register, 0);
  Check(eq, AbortReason::kUint32IsNotAInt32, scratch, Operand(zero_reg));
}

void MacroAssembler::AssertMap(Register object) {
  if (!v8_flags.debug_code) return;
  ASM_CODE_COMMENT(this);
  AssertNotSmi(object, AbortReason::kOperandIsNotAMap);

  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();

  GetObjectType(object, scratch, scratch);
  Check(eq, AbortReason::kOperandIsNotAMap, scratch, Operand(MAP_TYPE));
}

void MacroAssembler::AssertStackIsAligned() {
  if (!v8_flags.debug_code) return;
  ASM_CODE_COMMENT(this);
  const int frame_alignment = ActivationFrameAlignment();
  const int frame_alignment_mask = frame_alignment - 1;

  if (frame_alignment > kSystemPointerSize) {
    Label alignment_as_expected;
    DCHECK(base::bits::IsPowerOfTwo(frame_alignment));
    {
      UseScratchRegisterScope temps(this);
      Register scratch = temps.Acquire();
      andi(scratch, sp, frame_alignment_mask);
      Branch(&alignment_as_expected, eq, scratch, Operand(zero_reg));
    }
    // Don't use Check here, as it will call Runtime_Abort re-entering here.
    stop();
    bind(&alignment_as_expected);
  }
}

void MacroAssembler::AssertConstructor(Register object) {
  if (!v8_flags.debug_code) return;
  ASM_CODE_COMMENT(this);
  BlockTrampolinePoolScope block_trampoline_pool(this);
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  static_assert(kSmiTag == 0);
  SmiTst(object, scratch);
  Check(ne, AbortReason::kOperandIsASmiAndNotAConstructor, scratch,
        Operand(zero_reg));

  LoadMap(scratch, object);
  Ld_bu(scratch, FieldMemOperand(scratch, offsetof(Map, bit_field_)));
  And(scratch, scratch, Operand(Map::Bits1::IsConstructorBit::kMask));
  Check(ne, AbortReason::kOperandIsNotAConstructor, scratch, Operand(zero_reg));
}

void MacroAssembler::AssertFunction(Register object) {
  if (!v8_flags.debug_code) return;
  ASM_CODE_COMMENT(this);
  BlockTrampolinePoolScope block_trampoline_pool(this);
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  static_assert(kSmiTag == 0);
  SmiTst(object, scratch);
  Check(ne, AbortReason::kOperandIsASmiAndNotAFunction, scratch,
        Operand(zero_reg));
  Push(object);
  LoadMap(object, object);
  GetInstanceTypeRange(object, object, FIRST_JS_FUNCTION_TYPE, scratch);
  Check(ls, AbortReason::kOperandIsNotAFunction, scratch,
        Operand(LAST_JS_FUNCTION_TYPE - FIRST_JS_FUNCTION_TYPE));
  Pop(object);
}

void MacroAssembler::AssertCallableFunction(Register object) {
  if (!v8_flags.debug_code) return;
  ASM_CODE_COMMENT(this);
  BlockTrampolinePoolScope block_trampoline_pool(this);
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  static_assert(kSmiTag == 0);
  SmiTst(object, scratch);
  Check(ne, AbortReason::kOperandIsASmiAndNotAFunction, scratch,
        Operand(zero_reg));
  Push(object);
  LoadMap(object, object);
  GetInstanceTypeRange(object, object, FIRST_CALLABLE_JS_FUNCTION_TYPE,
                       scratch);
  Check(ls, AbortReason::kOperandIsNotACallableFunction, scratch,
        Operand(LAST_CALLABLE_JS_FUNCTION_TYPE -
                FIRST_CALLABLE_JS_FUNCTION_TYPE));
  Pop(object);
}

void MacroAssembler::AssertBoundFunction(Register object) {
  if (!v8_flags.debug_code) return;
  ASM_CODE_COMMENT(this);
  BlockTrampolinePoolScope block_trampoline_pool(this);
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  static_assert(kSmiTag == 0);
  SmiTst(object, scratch);
  Check(ne, AbortReason::kOperandIsASmiAndNotABoundFunction, scratch,
        Operand(zero_reg));
  GetObjectType(object, scratch, scratch);
  Check(eq, AbortReason::kOperandIsNotABoundFunction, scratch,
        Operand(JS_BOUND_FUNCTION_TYPE));
}

void MacroAssembler::AssertSmiOrHeapObjectInMainCompressionCage(
    Register object) {
  if (!PointerCompressionIsEnabled()) return;
  if (!v8_flags.debug_code) return;
  ASM_CODE_COMMENT(this);
  Label ok;
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  static_assert(kSmiTag == 0);
  SmiTst(object, scratch);
  BranchShort(&ok, kEqual, scratch, Operand(zero_reg));
  // Clear the lower 32 bits.
  bstrins_d(scratch, zero_reg, 31, 0);
  // Either the value is now equal to the pointer compression cage base or it's
  // zero if we got a compressed pointer register as input.
  BranchShort(&ok, kEqual, scratch, Operand(zero_reg));
  Check(kEqual, AbortReason::kObjectNotTagged, scratch,
        Operand(kPtrComprCageBaseRegister));
  bind(&ok);
}

void MacroAssembler::AssertGeneratorObject(Register object) {
  if (!v8_flags.debug_code) return;
  ASM_CODE_COMMENT(this);
  BlockTrampolinePoolScope block_trampoline_pool(this);
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  static_assert(kSmiTag == 0);
  SmiTst(object, scratch);
  Check(ne, AbortReason::kOperandIsASmiAndNotAGeneratorObject, scratch,
        Operand(zero_reg));
  GetObjectType(object, scratch, scratch);
  Sub_d(scratch, scratch, Operand(FIRST_JS_GENERATOR_OBJECT_TYPE));
  Check(
      ls, AbortReason::kOperandIsNotAGeneratorObject, scratch,
      Operand(LAST_JS_GENERATOR_OBJECT_TYPE - FIRST_JS_GENERATOR_OBJECT_TYPE));
}

void MacroAssembler::AssertInRange(Register heap_object, Tagged_t lower_limit,
                                   Tagged_t higher_limit, AbortReason reason) {
  if (!v8_flags.debug_code) return;
  ASM_CODE_COMMENT(this);
  DCHECK_LT(lower_limit, higher_limit);
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  Sub_w(scratch, heap_object, Operand(lower_limit));
  Assert(le, reason, scratch, Operand(higher_limit - lower_limit));
}

void MacroAssembler::AssertUnreachable(AbortReason reason) {
  if (v8_flags.debug_code) Abort(reason);
}

void MacroAssembler::AssertUndefinedOrAllocationSite(Register object,
                                                     Register scratch) {
  if (!v8_flags.debug_code) return;
  ASM_CODE_COMMENT(this);
  Label done_checking;
  AssertNotSmi(object);
  LoadRoot(scratch, RootIndex::kUndefinedValue);
  Branch(&done_checking, eq, object, Operand(scratch));
  GetObjectType(object, scratch, scratch);
  Assert(eq, AbortReason::kExpectedUndefinedOrCell, scratch,
         Operand(ALLOCATION_SITE_TYPE));
  bind(&done_checking);
}

#endif  // V8_ENABLE_DEBUG_CODE

void MacroAssembler::Float32Max(FPURegister dst, FPURegister src1,
                                FPURegister src2, Label* out_of_line) {
  ASM_CODE_COMMENT(this);
  if (src1 == src2) {
    Move_s(dst, src1);
    return;
  }

  // Check if one of operands is NaN.
  CompareIsNanF32(src1, src2);
  BranchTrueF(out_of_line);

  fmax_s(dst, src1, src2);
}

void MacroAssembler::Float32MaxOutOfLine(FPURegister dst, FPURegister src1,
                                         FPURegister src2) {
  fadd_s(dst, src1, src2);
}

void MacroAssembler::Float32Min(FPURegister dst, FPURegister src1,
                                FPURegister src2, Label* out_of_line) {
  ASM_CODE_COMMENT(this);
  if (src1 == src2) {
    Move_s(dst, src1);
    return;
  }

  // Check if one of operands is NaN.
  CompareIsNanF32(src1, src2);
  BranchTrueF(out_of_line);

  fmin_s(dst, src1, src2);
}

void MacroAssembler::Float32MinOutOfLine(FPURegister dst, FPURegister src1,
                                         FPURegister src2) {
  fadd_s(dst, src1, src2);
}

void MacroAssembler::Float64Max(FPURegister dst, FPURegister src1,
                                FPURegister src2, Label* out_of_line) {
  ASM_CODE_COMMENT(this);
  if (src1 == src2) {
    Move_d(dst, src1);
    return;
  }

  // Check if one of operands is NaN.
  CompareIsNanF64(src1, src2);
  BranchTrueF(out_of_line);

  fmax_d(dst, src1, src2);
}

void MacroAssembler::Float64MaxOutOfLine(FPURegister dst, FPURegister src1,
                                         FPURegister src2) {
  fadd_d(dst, src1, src2);
}

void MacroAssembler::Float64Min(FPURegister dst, FPURegister src1,
                                FPURegister src2, Label* out_of_line) {
  ASM_CODE_COMMENT(this);
  if (src1 == src2) {
    Move_d(dst, src1);
    return;
  }

  // Check if one of operands is NaN.
  CompareIsNanF64(src1, src2);
  BranchTrueF(out_of_line);

  fmin_d(dst, src1, src2);
}

void MacroAssembler::Float64MinOutOfLine(FPURegister dst, FPURegister src1,
                                         FPURegister src2) {
  fadd_d(dst, src1, src2);
}

int MacroAssembler::CalculateStackPassedWords(int num_reg_arguments,
                                              int num_double_arguments) {
  int stack_passed_words = 0;

  // Up to eight simple arguments are passed in registers a0..a7.
  if (num_reg_arguments > kRegisterPassedArguments) {
    stack_passed_words += num_reg_arguments - kRegisterPassedArguments;
  }
  if (num_double_arguments > kFPRegisterPassedArguments) {
    int num_count = num_double_arguments - kFPRegisterPassedArguments;
    if (num_reg_arguments >= kRegisterPassedArguments) {
      stack_passed_words += num_count;
    } else if (num_count > kRegisterPassedArguments - num_reg_arguments) {
      stack_passed_words +=
          num_count - (kRegisterPassedArguments - num_reg_arguments);
    }
  }
  return stack_passed_words;
}

void MacroAssembler::PrepareCallCFunction(int num_reg_arguments,
                                          int num_double_arguments,
                                          Register scratch) {
  ASM_CODE_COMMENT(this);
  int frame_alignment = ActivationFrameAlignment();

  // Up to eight simple arguments in a0..a3, a4..a7, No argument slots.
  // Remaining arguments are pushed on the stack.
  int stack_passed_arguments =
      CalculateStackPassedWords(num_reg_arguments, num_double_arguments);
  if (frame_alignment > kSystemPointerSize) {
    // Make stack end at alignment and make room for num_arguments - 4 words
    // and the original value of sp.
    mov(scratch, sp);
    Sub_d(sp, sp, Operand((stack_passed_arguments + 1) * kSystemPointerSize));
    DCHECK(base::bits::IsPowerOfTwo(frame_alignment));
    bstrins_d(sp, zero_reg, std::log2(frame_alignment) - 1, 0);
    St_d(scratch, MemOperand(sp, stack_passed_arguments * kSystemPointerSize));
  } else {
    Sub_d(sp, sp, Operand(stack_passed_arguments * kSystemPointerSize));
  }
}

void MacroAssembler::PrepareCallCFunction(int num_reg_arguments,
                                          Register scratch) {
  PrepareCallCFunction(num_reg_arguments, 0, scratch);
}

int MacroAssembler::CallCFunction(ExternalReference function,
                                  int num_reg_arguments,
                                  int num_double_arguments,
                                  SetIsolateDataSlots set_isolate_data_slots,
                                  Label* return_location) {
  ASM_CODE_COMMENT(this);
  BlockTrampolinePoolScope block_trampoline_pool(this);
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  li(scratch, function);
  return CallCFunctionHelper(scratch, num_reg_arguments, num_double_arguments,
                             set_isolate_data_slots, return_location);
}

int MacroAssembler::CallCFunction(Register function, int num_reg_arguments,
                                  int num_double_arguments,
                                  SetIsolateDataSlots set_isolate_data_slots,
                                  Label* return_location) {
  ASM_CODE_COMMENT(this);
  return CallCFunctionHelper(function, num_reg_arguments, num_double_arguments,
                             set_isolate_data_slots, return_location);
}

int MacroAssembler::CallCFunction(ExternalReference function, int num_arguments,
                                  SetIsolateDataSlots set_isolate_data_slots,
                                  Label* return_location) {
  return CallCFunction(function, num_arguments, 0, set_isolate_data_slots,
                       return_location);
}

int MacroAssembler::CallCFunction(Register function, int num_arguments,
                                  SetIsolateDataSlots set_isolate_data_slots,
                                  Label* return_location) {
  return CallCFunction(function, num_arguments, 0, set_isolate_data_slots,
                       return_location);
}

int MacroAssembler::CallCFunctionHelper(
    Register function, int num_reg_arguments, int num_double_arguments,
    SetIsolateDataSlots set_isolate_data_slots, Label* return_location) {
  DCHECK_LE(num_reg_arguments + num_double_arguments, kMaxCParameters);
  DCHECK(has_frame());

  Label get_pc;
  UseScratchRegisterScope temps(this);
  // We're doing a C call, which means non-parameter caller-saved registers
  // (a0-a7, t0-t8) will be clobbered and so are available to use as scratches.
  // In the worst-case scenario, we'll need 2 scratch registers. We pick 3
  // registers minus the `function` register, in case `function` aliases with
  // any of the registers.
  temps.Include({t0, t1, t2, function});
  temps.Exclude(function);

  // Make sure that the stack is aligned before calling a C function unless
  // running in the simulator. The simulator has its own alignment check which
  // provides more information.
#if V8_HOST_ARCH_LOONG64
  if (v8_flags.debug_code) {
    int frame_alignment = base::OS::ActivationFrameAlignment();
    int frame_alignment_mask = frame_alignment - 1;
    if (frame_alignment > kSystemPointerSize) {
      DCHECK(base::bits::IsPowerOfTwo(frame_alignment));
      Label alignment_as_expected;
      {
        UseScratchRegisterScope temps(this);
        Register scratch = temps.Acquire();
        And(scratch, sp, Operand(frame_alignment_mask));
        Branch(&alignment_as_expected, eq, scratch, Operand(zero_reg));
      }
      // Don't use Check here, as it will call Runtime_Abort possibly
      // re-entering here.
      stop();
      bind(&alignment_as_expected);
    }
  }
#endif  // V8_HOST_ARCH_LOONG64

  // Just call directly. The function called cannot cause a GC, or
  // allow preemption, so the return address in the link register
  // stays correct.
  {
    BlockTrampolinePoolScope block_trampoline_pool(this);
    if (set_isolate_data_slots == SetIsolateDataSlots::kYes) {
      // Save the frame pointer and PC so that the stack layout remains
      // iterable, even without an ExitFrame which normally exists between JS
      // and C frames.
      UseScratchRegisterScope temps(this);
      Register pc_scratch = temps.Acquire();
      DCHECK(!AreAliased(pc_scratch, function));
      CHECK(root_array_available());

      LoadLabelRelative(pc_scratch, &get_pc);

      St_d(pc_scratch,
           ExternalReferenceAsOperand(IsolateFieldId::kFastCCallCallerPC));
      St_d(fp, ExternalReferenceAsOperand(IsolateFieldId::kFastCCallCallerFP));
    }

    int call_pc_offset;
    {
      BlockTrampolinePoolScope block_trampoline_pool(this);
      Call(function);
      call_pc_offset = pc_offset();
      bind(&get_pc);
      if (return_location) bind(return_location);

      int before_offset = pc_offset();
      int stack_passed_arguments =
          CalculateStackPassedWords(num_reg_arguments, num_double_arguments);

      if (base::OS::ActivationFrameAlignment() > kSystemPointerSize) {
        Ld_d(sp, MemOperand(sp, stack_passed_arguments * kSystemPointerSize));
      } else {
        Add_d(sp, sp, Operand(stack_passed_arguments * kSystemPointerSize));
      }

      if (kMaxSizeOfMoveAfterFastCall > pc_offset() - before_offset) {
        nop();
      }
      // We assume that with the nop padding, the move instruction uses
      // kMaxSizeOfMoveAfterFastCall bytes. When we patch in the deopt
      // trampoline, we patch it in after the move instruction, so that the
      // stack has been restored correctly.
      CHECK_EQ(kMaxSizeOfMoveAfterFastCall, pc_offset() - before_offset);
    }

    if (set_isolate_data_slots == SetIsolateDataSlots::kYes) {
      // We don't unset the PC; the FP is the source of truth.
      St_d(zero_reg,
           ExternalReferenceAsOperand(IsolateFieldId::kFastCCallCallerFP));
    }

    set_pc_for_safepoint();

    return call_pc_offset;
  }
}

#undef BRANCH_ARGS_CHECK

void MacroAssembler::CheckPageFlag(Register object, int mask, Condition cc,
                                   Label* condition_met) {
  ASM_CODE_COMMENT(this);
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  And(scratch, object, Operand(~MemoryChunk::GetAlignmentMaskForAssembler()));
  Ld_d(scratch, MemOperand(scratch, MemoryChunk::FlagsOffset()));
  And(scratch, scratch, Operand(mask));
  Branch(condition_met, cc, scratch, Operand(zero_reg));
}

Register GetRegisterThatIsNotOneOf(Register reg1, Register reg2, Register reg3,
                                   Register reg4, Register reg5,
                                   Register reg6) {
  RegList regs = {reg1, reg2, reg3, reg4, reg5, reg6};

  const RegisterConfiguration* config = RegisterConfiguration::Default();
  for (int i = 0; i < config->num_allocatable_general_registers(); ++i) {
    int code = config->GetAllocatableGeneralCode(i);
    Register candidate = Register::from_code(code);
    if (regs.has(candidate)) continue;
    return candidate;
  }
  UNREACHABLE();
}

void MacroAssembler::ComputeCodeStartAddress(Register dst) {
  // TODO(LOONG_dev): range check, add Pcadd macro function?
  pcaddi(dst, -pc_offset() >> 2);
}

void MacroAssembler::AssertNotDeoptimized() {
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  int offset = InstructionStream::kCodeOffset - InstructionStream::kHeaderSize;
  LoadProtectedPointerField(
      scratch, MemOperand(kJavaScriptCallCodeStartRegister, offset));
  Ld_wu(scratch, FieldMemOperand(scratch, Code::kFlagsOffset));
  Label not_deoptimized;
  And(scratch, scratch, Operand(1 << Code::kMarkedForDeoptimizationBit));
  Branch(&not_deoptimized, eq, scratch, Operand(zero_reg));
  Abort(AbortReason::kInvalidDeoptimizedCode);
  bind(&not_deoptimized);
}

void MacroAssembler::CallForDeoptimization(
    Builtin target, int, Label* exit, DeoptimizeKind kind, Label* ret,
    Label* jump_deoptimization_entry_label) {
  ASM_CODE_COMMENT(this);
  // make sure the label is within bl's 26 bit range(near)
  DCHECK_WITH_MSG(
      is_near(jump_deoptimization_entry_label, OffsetSize::kOffset26),
      "deopt exit is too far from deopt entry jump");
  Call(jump_deoptimization_entry_label);
  DCHECK_EQ(SizeOfCodeGeneratedSince(exit),
            (kind == DeoptimizeKind::kLazy) ? Deoptimizer::kLazyDeoptExitSize
                                            : Deoptimizer::kEagerDeoptExitSize);
}

void MacroAssembler::LoadCodeInstructionStart(Register destination,
                                              Register code_object,
                                              CodeEntrypointTag tag) {
  ASM_CODE_COMMENT(this);
  Ld_d(destination,
       FieldMemOperand(code_object, Code::kInstructionStartOffset));
#ifdef V8_ENABLE_SANDBOX
  if (tag != 0) {
    UseScratchRegisterScope temps(this);
    Register scratch = temps.Acquire();
    li(scratch, Operand(tag));
    xor_(destination, destination, scratch);
  }
#endif
}

void MacroAssembler::CallCodeObject(Register code_object,
                                    CodeEntrypointTag tag) {
  ASM_CODE_COMMENT(this);
  LoadCodeInstructionStart(code_object, code_object, tag);
  Call(code_object);
}

void MacroAssembler::JumpCodeObject(Register code_object, CodeEntrypointTag tag,
                                    JumpMode jump_mode) {
  // TODO(saelo): can we avoid using this for JavaScript functions
  // (kJSEntrypointTag) and instead use a variant that ensures that the caller
  // and callee agree on the signature (i.e. parameter count)?
  ASM_CODE_COMMENT(this);
  DCHECK_EQ(JumpMode::kJump, jump_mode);
  LoadCodeInstructionStart(code_object, code_object, tag);
  Jump(code_object);
}

void MacroAssembler::CallJSFunction(Register function_object,
                                    uint16_t expected_parameter_count) {
  Register code = kJavaScriptCallCodeStartRegister;
  Register dispatch_handle = kJavaScriptCallDispatchHandleRegister;
  Register parameter_count = s1;
  Register scratch = s2;

  Ld_wu(
      dispatch_handle,
      FieldMemOperand(function_object, offsetof(JSFunction, dispatch_handle_)));
  LoadEntrypointAndParameterCountFromJSDispatchTable(code, parameter_count,
                                                     dispatch_handle, scratch);

  // Force a safe crash if the parameter count doesn't match the expected count
  // assumed at the call site, which would corrupt the stack on underapplication
  // (caller pushes max(actual_argc, expected) slots; callee pops
  // max(actual_argc, parameter_count) slots).
  if (expected_parameter_count <= 1) {
    // Both kDontAdaptArgumentsSentinel (0) and JSParameterCount(0) (1) are
    // valid here: since actual_argc >= 1 (includes receiver), neither pads
    // arguments and both pop actual_argc slots upon return. We cannot use an
    // exact equality check because WasmToJS wrappers compute expected_arity
    // via SFI::internal_formal_parameter_count_without_receiver(), which maps
    // both cases to JSParameterCount(0) (1).
    SbxCheck(le, AbortReason::kJSSignatureMismatch, parameter_count,
             Operand(1));
  } else {
    SbxCheck(eq, AbortReason::kJSSignatureMismatch, parameter_count,
             Operand(expected_parameter_count));
  }
  Call(code);
}

void MacroAssembler::CallJSDispatchEntry(JSDispatchHandle dispatch_handle,
                                         uint16_t argument_count) {
  Register code = kJavaScriptCallCodeStartRegister;
  Register scratch = s1;
  li(kJavaScriptCallDispatchHandleRegister,
     Operand(dispatch_handle.value(), RelocInfo::JS_DISPATCH_HANDLE));
  bstrpick_d(kJavaScriptCallDispatchHandleRegister,
             kJavaScriptCallDispatchHandleRegister, 31, 0);
  LoadEntrypointFromJSDispatchTable(code, kJavaScriptCallDispatchHandleRegister,
                                    scratch);
  CHECK_EQ(argument_count,
           isolate()->js_dispatch_table().GetParameterCount(dispatch_handle));
  Call(code);
}

void MacroAssembler::JumpJSFunction(Register function_object,
                                    JumpMode jump_mode) {
  CHECK(!V8_ENABLE_SANDBOX_BOOL);
  // This implementation is not currently used because callers usually need
  // to load both entry point and parameter count and then do something with
  // the latter before the actual call.
  UNREACHABLE();
}

#ifdef V8_ENABLE_WEBASSEMBLY

void MacroAssembler::ResolveWasmCodePointer(Register target,
                                            uint64_t signature_hash) {
  ASM_CODE_COMMENT(this);
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  li(scratch, ExternalReference::wasm_code_pointer_table());
#ifdef V8_ENABLE_SANDBOX
  static constexpr int kNumRelevantBits =
      base::bits::WhichPowerOfTwo(WasmCodePointer::kIndexSpaceSize);
  static constexpr int kLeftShift =
      base::bits::WhichPowerOfTwo(sizeof(wasm::WasmCodePointerTableEntry));
  // Only keep `kNumRelevantBits` bits (to avoid OOB access to the table),
  Bstrpick_d(target, target, kNumRelevantBits - 1, 0);
  // Shift to multiply by `sizeof(WasmCodePointerTableEntry)`.
  Alsl_d(target, target, scratch, kLeftShift);

  Ld_d(scratch,
       MemOperand(target, wasm::WasmCodePointerTable::kOffsetOfSignatureHash));
  bool has_second_tmp = temps.hasAvailable();
  Register signature_hash_register = has_second_tmp ? temps.Acquire() : target;
  if (!has_second_tmp) {
    Push(signature_hash_register);
  }
  li(signature_hash_register, Operand(signature_hash));
  SbxCheck(Condition::kEqual, AbortReason::kWasmSignatureMismatch, scratch,
           Operand(signature_hash_register));
  if (!has_second_tmp) {
    Pop(signature_hash_register);
  }
#else
  static_assert(sizeof(wasm::WasmCodePointerTableEntry) == 8);
  Alsl_d(target, target, scratch, 3);
#endif

  Ld_d(target, MemOperand(target, 0));
}

void MacroAssembler::CallWasmCodePointer(Register target,
                                         uint64_t signature_hash,
                                         CallJumpMode call_jump_mode) {
  ResolveWasmCodePointer(target, signature_hash);
  if (call_jump_mode == CallJumpMode::kTailCall) {
    Jump(target);
  } else {
    Call(target);
  }
}

void MacroAssembler::CallWasmCodePointerNoSignatureCheck(Register target) {
  ASM_CODE_COMMENT(this);
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  li(scratch, ExternalReference::wasm_code_pointer_table());

  static constexpr int kNumRelevantBits =
      base::bits::WhichPowerOfTwo(WasmCodePointer::kIndexSpaceSize);
  static constexpr int kLeftShift =
      base::bits::WhichPowerOfTwo(sizeof(wasm::WasmCodePointerTableEntry));
  // Only keep `kNumRelevantBits` bits (to avoid OOB access to the table),
  Bstrpick_d(target, target, kNumRelevantBits - 1, 0);
  // Shift to multiply by `sizeof(WasmCodePointerTableEntry)`.
  Alsl_d(target, target, scratch, kLeftShift);

  Ld_d(target, MemOperand(target, 0));

  Call(target);
}

void MacroAssembler::LoadWasmCodePointer(Register dst, MemOperand src) {
  static_assert(sizeof(WasmCodePointer) == 4);
  Ld_w(dst, src);
}

#endif

#ifdef V8_ENABLE_DEBUG_CODE
void MacroAssembler::AssertFeedbackCell(Register object, Register scratch) {
  if (v8_flags.debug_code) {
    GetObjectType(object, scratch, scratch);
    Assert(eq, AbortReason::kExpectedFeedbackCell, scratch,
           Operand(FEEDBACK_CELL_TYPE));
  }
}
void MacroAssembler::AssertFeedbackVector(Register object, Register scratch) {
  ASM_CODE_COMMENT(this);
  if (v8_flags.debug_code) {
    GetObjectType(object, scratch, scratch);
    Assert(eq, AbortReason::kExpectedFeedbackVector, scratch,
           Operand(FEEDBACK_VECTOR_TYPE));
  }
}
#endif  // V8_ENABLE_DEBUG_CODE

void MacroAssembler::GenerateTailCallToReturnedCode(
    Runtime::FunctionId function_id) {
  ASM_CODE_COMMENT(this);
  // ----------- S t a t e -------------
  //  -- a0 : actual argument count (preserved for callee)
  //  -- a1 : target function (preserved for callee)
  //  -- a3 : new target (preserved for callee)
  //  -- a4 : dispatch handle (preserved for callee)
  // -----------------------------------
  {
    FrameScope scope(this, StackFrame::INTERNAL);
    // Push a copy of the target function, the new target, the actual
    // argument count, and the dispatch handle.
    // Push function as parameter to the runtime call.
    SmiTag(kJavaScriptCallArgCountRegister);
    Push(kJavaScriptCallTargetRegister, kJavaScriptCallNewTargetRegister,
         kJavaScriptCallArgCountRegister);
#ifdef V8_JS_LINKAGE_INCLUDES_DISPATCH_HANDLE
    PushDispatchHandle(kJavaScriptCallDispatchHandleRegister, a5, a6);
#endif
    // Function is also the parameter to the runtime call.
    Push(kJavaScriptCallTargetRegister);

    CallRuntime(function_id, 1);

    // Restore target function, new target, actual argument count and dispatch
    // handle.
#ifdef V8_JS_LINKAGE_INCLUDES_DISPATCH_HANDLE
    PopDispatchHandle(kJavaScriptCallDispatchHandleRegister, a5, a6);
#endif
    Pop(kJavaScriptCallTargetRegister, kJavaScriptCallNewTargetRegister,
        kJavaScriptCallArgCountRegister);
    SmiUntag(kJavaScriptCallArgCountRegister);
  }

  static_assert(kJavaScriptCallCodeStartRegister == a2, "ABI mismatch");
#ifndef V8_JS_LINKAGE_INCLUDES_DISPATCH_HANDLE
  Ld_wu(kJavaScriptCallDispatchHandleRegister,
        FieldMemOperand(kJavaScriptCallTargetRegister,
                        offsetof(JSFunction, dispatch_handle_)));
#endif
  LoadEntrypointFromJSDispatchTable(a2, kJavaScriptCallDispatchHandleRegister,
                                    a5);
  Jump(a2);
}

void MacroAssembler::LoadTaggedField(Register destination,
                                     const MemOperand& field_operand,
                                     int* trap_pc) {
  if (COMPRESS_POINTERS_BOOL) {
    DecompressTagged(destination, field_operand, trap_pc);
  } else {
    Ld_d(destination, field_operand, trap_pc);
  }
}

void MacroAssembler::LoadTaggedFieldWithoutDecompressing(
    const Register& destination, const MemOperand& field_operand) {
  if (COMPRESS_POINTERS_BOOL) {
    Ld_w(destination, field_operand);
  } else {
    Ld_d(destination, field_operand);
  }
}

void MacroAssembler::LoadTaggedSignedField(Register destination,
                                           const MemOperand& field_operand) {
  if (COMPRESS_POINTERS_BOOL) {
    DecompressTaggedSigned(destination, field_operand);
  } else {
    Ld_d(destination, field_operand);
  }
}

void MacroAssembler::SmiUntagField(Register dst, const MemOperand& src) {
  SmiUntag(dst, src);
}

void MacroAssembler::SmiUntagFieldUnsigned(Register dst,
                                           const MemOperand& src) {
  SmiUntagUnsigned(dst, src);
}

void MacroAssembler::StoreTaggedField(Register src, const MemOperand& dst,
                                      int* trap_pc) {
  if (COMPRESS_POINTERS_BOOL) {
    St_w(src, dst, trap_pc);
  } else {
    St_d(src, dst, trap_pc);
  }
}

void MacroAssembler::AtomicStoreTaggedField(Register src, const MemOperand& dst,
                                            int* trap_pc) {
  UseScratchRegisterScope temps(this);
  // Use the base register directly when it already holds the address, but not
  // when it aliases {src}, which is an input of the swap.
  Register addr = dst.base();
  if (dst.hasIndexReg() || dst.offset() != 0 || addr == src) {
    addr = temps.Acquire();
    if (dst.hasIndexReg()) {
      Add_d(addr, dst.base(), dst.index());
    } else {
      Add_d(addr, dst.base(), dst.offset());
    }
  }
  if (trap_pc != NULL) *trap_pc = pc_offset();
  if (COMPRESS_POINTERS_BOOL) {
    amswap_db_w(zero_reg, src, addr);
  } else {
    amswap_db_d(zero_reg, src, addr);
  }
}

void MacroAssembler::AtomicStoreTaggedField(Register src, const MemOperand& dst,
                                            AtomicMemoryOrder order,
                                            int* trap_pc) {
  if (order == AtomicMemoryOrder::kSeqCst) {
    AtomicStoreTaggedField(src, dst, trap_pc);
    return;
  }
  DCHECK_EQ(order, AtomicMemoryOrder::kAcqRel);
  // A release store needs the previous accesses ordered before it, but
  // nothing after it; this avoids the read-modify-write above.
  dbar(kDbarStoreRelease);
  StoreTaggedField(src, dst, trap_pc);
}

void MacroAssembler::DecompressTaggedSigned(Register dst, const MemOperand& src,
                                            int* trap_pc) {
  ASM_CODE_COMMENT(this);
  Ld_wu(dst, src, trap_pc);
  if (v8_flags.slow_debug_code) {
    //  Corrupt the top 32 bits. Made up of 16 fixed bits and 16 pc offset bits.
    Add_d(dst, dst, ((kDebugZapValue << 16) | (pc_offset() & 0xffff)) << 32);
  }
}

void MacroAssembler::DecompressTagged(Register dst, const MemOperand& src,
                                      int* trap_pc) {
  ASM_CODE_COMMENT(this);
  Ld_wu(dst, src, trap_pc);
  or_(dst, kPtrComprCageBaseRegister, dst);
}

void MacroAssembler::DecompressTagged(Register dst, Register src) {
  ASM_CODE_COMMENT(this);
  Bstrpick_d(dst, src, 31, 0);
  or_(dst, kPtrComprCageBaseRegister, dst);
}

void MacroAssembler::DecompressTagged(Register dst, Tagged_t immediate) {
  ASM_CODE_COMMENT(this);
  Or(dst, kPtrComprCageBaseRegister, Operand(immediate));
}

void MacroAssembler::DecompressProtected(const Register& destination,
                                         const MemOperand& field_operand,
                                         int* trap_pc) {
#if V8_ENABLE_SANDBOX
  ASM_CODE_COMMENT(this);
  UseScratchRegisterScope temps(this);
  Register scratch = temps.Acquire();
  Ld_wu(destination, field_operand, trap_pc);
  Ld_d(scratch,
       MemOperand(kRootRegister, IsolateData::trusted_cage_base_offset()));
  Or(destination, destination, scratch);
#else
  UNREACHABLE();
#endif  // V8_ENABLE_SANDBOX
}

void MacroAssembler::AtomicDecompressTaggedSigned(Register dst,
                                                  const MemOperand& src,
                                                  int* trap_pc) {
  BlockTrampolinePoolScope block_trampoline_pool(this);
  ASM_CODE_COMMENT(this);
  Ld_wu(dst, src, trap_pc);
  dbar(kDbarFull);
  if (v8_flags.slow_debug_code) {
    // Corrupt the top 32 bits. Made up of 16 fixed bits and 16 pc offset bits.
    Add_d(dst, dst, ((kDebugZapValue << 16) | (pc_offset() & 0xffff)) << 32);
  }
}

void MacroAssembler::AtomicDecompressTagged(Register dst, const MemOperand& src,
                                            int* trap_pc) {
  BlockTrampolinePoolScope block_trampoline_pool(this);
  ASM_CODE_COMMENT(this);
  Ld_wu(dst, src, trap_pc);
  dbar(kDbarFull);
  or_(dst, kPtrComprCageBaseRegister, dst);
}

// Calls an API function. Allocates HandleScope, extracts returned value
// from handle and propagates exceptions. Clobbers C argument registers
// and C caller-saved registers. Restores context. On return removes
//   (*argc_operand + slots_to_drop_on_return) * kSystemPointerSize
// (GCed, includes the call JS arguments space and the additional space
// allocated for the fast call).
void CallApiFunctionAndReturn(MacroAssembler* masm, bool with_profiling,
                              Register function_address,
                              ExternalReference thunk_ref, Register thunk_arg,
                              int slots_to_drop_on_return,
                              MemOperand* argc_operand,
                              MemOperand return_value_operand,
                              bool handle_interceptor_result) {
  using ER = ExternalReference;

  MemOperand next_mem_op = __ AsMemOperand(IsolateFieldId::kHandleScopeNext);
  MemOperand limit_mem_op = __ AsMemOperand(IsolateFieldId::kHandleScopeLimit);
  MemOperand level_mem_op = __ AsMemOperand(IsolateFieldId::kHandleScopeLevel);

  Register return_value = a0;
  Register scratch = a5;
  Register scratch2 = a6;

  // Allocate HandleScope in callee-saved registers.
  // We will need to restore the HandleScope after the call to the API function,
  // by allocating it in callee-saved registers it'll be preserved by C code.
  Register prev_next_address_reg = s0;
  Register prev_limit_reg = s1;
  Register prev_level_reg = s2;

  // C arguments (kCArgRegs[0/1/2]) are expected to be initialized outside, so
  // this function must not corrupt them (return_value overlaps with
  // kCArgRegs[0] but that's ok because we start using it only after the C
  // call).
  DCHECK(!AreAliased(kCArgRegs[0], kCArgRegs[1], kCArgRegs[2],  // C args
                     scratch, scratch2, prev_next_address_reg, prev_limit_reg));
  // function_address and thunk_arg might overlap but this function must not
  // corrupt them until the call is made (i.e. overlap with return_value is
  // fine).
  DCHECK(!AreAliased(function_address,  // incoming parameters
                     scratch, scratch2, prev_next_address_reg, prev_limit_reg));
  DCHECK(!AreAliased(thunk_arg,  // incoming parameters
                     scratch, scratch2, prev_next_address_reg, prev_limit_reg));
  {
    ASM_CODE_COMMENT_STRING(masm,
                            "Allocate HandleScope in callee-save registers.");
    __ Ld_d(prev_next_address_reg, next_mem_op);
    __ Ld_d(prev_limit_reg, limit_mem_op);
    __ Ld_w(prev_level_reg, level_mem_op);
    __ Add_w(scratch, prev_level_reg, Operand(1));
    __ St_w(scratch, level_mem_op);
  }

  Label profiler_or_side_effects_check_enabled, done_api_call,
      done_reading_result;
  if (with_profiling) {
    __ RecordComment("Check if profiler or side effects check is enabled");
    __ Ld_b(scratch, __ AsMemOperand(IsolateFieldId::kExecutionMode));
    __ Branch(&profiler_or_side_effects_check_enabled, ne, scratch,
              Operand(zero_reg));
#ifdef V8_RUNTIME_CALL_STATS
    __ RecordComment("Check if RCS is enabled");
    __ li(scratch, ER::address_of_runtime_stats_flag());
    __ Ld_w(scratch, MemOperand(scratch, 0));
    __ Branch(&profiler_or_side_effects_check_enabled, ne, scratch,
              Operand(zero_reg));
#endif  // V8_RUNTIME_CALL_STATS
  }

  __ RecordComment("Call the api function directly.");
  __ StoreReturnAddressAndCall(function_address);
  __ bind(&done_api_call);

  if (handle_interceptor_result) {
    // Skip reading return value if the callback returned kInterceptedNo,
    // this would make the builtin return kNotInterceptedSentinel value.
    // Size is important here, otherwise the C++ function could have returned
    // one- or two-byte value with junk in the upper part.
    static_assert(kInterceptedNo == 1 && kInterceptedSize == 4);
    static_assert(kInterceptedNo == kNotInterceptedSentinel);
    static_assert(kInterceptedYes == 0);
    __ Branch(&done_reading_result, ne, return_value, Operand(zero_reg));
  }

  Label propagate_exception;
  Label delete_allocated_handles;
  Label leave_exit_frame;

  __ RecordComment("Load the value from ReturnValue");
  __ Ld_d(return_value, return_value_operand);
  __ bind(&done_reading_result);

  {
    ASM_CODE_COMMENT_STRING(
        masm,
        "No more valid handles (the result handle was the last one)."
        "Restore previous handle scope.");
    __ St_d(prev_next_address_reg, next_mem_op);
    if (v8_flags.debug_code) {
      __ Ld_w(scratch, level_mem_op);
      __ Sub_w(scratch, scratch, Operand(1));
      __ Check(eq, AbortReason::kUnexpectedLevelAfterReturnFromApiCall, scratch,
               Operand(prev_level_reg));
    }
    __ St_w(prev_level_reg, level_mem_op);
    __ Ld_d(scratch, limit_mem_op);
    __ Branch(&delete_allocated_handles, ne, prev_limit_reg, Operand(scratch));
  }

  __ RecordComment("Leave the API exit frame.");
  __ bind(&leave_exit_frame);

  Register argc_reg = prev_limit_reg;
  if (argc_operand != nullptr) {
    // Load the number of stack slots to drop before LeaveExitFrame modifies sp.
    __ Ld_d(argc_reg, *argc_operand);
  }

  __ LeaveExitFrame();

  {
    ASM_CODE_COMMENT_STRING(masm,
                            "Check if the function scheduled an exception.");
    __ LoadRoot(scratch, RootIndex::kTheHoleValue);
    __ Ld_d(scratch2, __ AsMemOperand(IsolateFieldId::kException));
    __ Branch(&propagate_exception, ne, scratch, Operand(scratch2));
  }

#ifndef V8_ENABLE_MEMORY_CORRUPTION_API
  // This check doesn't make sense for sandbox testing since
  // Sandbox.getObjectAt(..) might legitimately return non-JSAny values
  // and this check just hinders debugging.
  if (v8_flags.debug_code) {
    Label ok;
    if (handle_interceptor_result) {
      __ Branch(&ok, eq, return_value, Operand(kNotInterceptedSentinel));
    }
    __ AssertJSAny(return_value, scratch, scratch2,
                   AbortReason::kAPICallReturnedInvalidObject);
    __ bind(&ok);
  }
#endif  // V8_ENABLE_MEMORY_CORRUPTION_API

  if (argc_operand == nullptr) {
    DCHECK_NE(slots_to_drop_on_return, 0);
    __ Add_d(sp, sp, Operand(slots_to_drop_on_return * kSystemPointerSize));
  } else {
    // {argc_operand} was loaded into {argc_reg} above.
    if (slots_to_drop_on_return != 0) {
      __ Add_d(sp, sp, Operand(slots_to_drop_on_return * kSystemPointerSize));
    }
    __ Alsl_d(sp, argc_reg, sp, kSystemPointerSizeLog2);
  }

  __ Ret();

  if (with_profiling) {
    ASM_CODE_COMMENT_STRING(masm, "Call the api function via thunk wrapper.");
    __ bind(&profiler_or_side_effects_check_enabled);
    // Additional parameter if provided.
    if (thunk_arg.is_valid()) {
      __ St_d(thunk_arg,
              __ AsMemOperand(IsolateFieldId::kApiCallbackThunkArgument));
    }
    __ li(scratch, thunk_ref);
    __ StoreReturnAddressAndCall(scratch);
    __ Branch(&done_api_call);
  }

  __ RecordComment("An exception was thrown. Propagate it.");
  __ bind(&propagate_exception);
  __ TailCallRuntime(Runtime::kPropagateException);

  {
    ASM_CODE_COMMENT_STRING(
        masm, "HandleScope limit has changed. Delete allocated extensions.");
    __ bind(&delete_allocated_handles);
    __ St_d(prev_limit_reg, limit_mem_op);
    // Save the return value in a callee-save register.
    Register saved_result = prev_limit_reg;
    __ mov(saved_result, a0);
    __ PrepareCallCFunction(1, prev_level_reg);
    __ li(kCArgRegs[0], ER::isolate_address());
    __ CallCFunction(ER::delete_handle_scope_extensions(), 1);
    __ mov(kCArgRegs[0], saved_result);
    __ jmp(&leave_exit_frame);
  }
}

}  // namespace internal
}  // namespace v8

#undef __

#endif  // V8_TARGET_ARCH_LOONG64
