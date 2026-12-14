// Copyright 2013 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#if V8_TARGET_ARCH_ARM64

#include "src/regexp/arm64/regexp-macro-assembler-arm64.h"

#include "src/base/bits.h"
#include "src/codegen/arm64/macro-assembler-arm64-inl.h"
#include "src/codegen/macro-assembler.h"
#include "src/logging/log.h"
#include "src/objects/objects-inl.h"
#include "src/regexp/regexp-compiler.h"
#include "src/regexp/regexp-macro-assembler.h"
#include "src/regexp/regexp-stack.h"
#include "src/snapshot/embedded/embedded-data.h"
#include "src/strings/unicode.h"

namespace v8 {
namespace internal {
namespace regexp {

/*
 * This assembler uses the following register assignment convention:
 * - x19     : Address of the regexp stack's thread-local block, which holds
 *             the stack limit, memory top and saved stack pointer.
 * - x20     : Pointer to the current InstructionStream object,
 *             it includes the heap object tag.
 * - w21     : Current position in input, as negative offset from
 *             the end of the string. Please notice that this is
 *             the byte offset, not the character offset!
 * - w22     : Currently loaded character. Must be loaded using
 *             LoadCurrentCharacter before using any of the dispatch methods.
 * - x23     : Points to tip of backtrack stack.
 * - w24     : Position of the first character minus one: non_position_value.
 *             Used to initialize capture registers.
 * - x25     : Address at the end of the input string: input_end.
 *             Points to byte after last character in input.
 * - x26     : Address at the start of the input string: input_start.
 * - w27     : Where to start in the input string.
 * - x28     : Output array pointer.
 * - x29/fp  : Frame pointer. Used to access arguments, local variables and
 *             RegExp registers.
 * - x16/x17 : IP registers, used by assembler. Very volatile.
 * - sp      : Points to tip of C stack.
 *
 * - x0-x7   : Used as a cache to store 32 bit capture registers. These
 *             registers need to be retained every time a call to C code
 *             is done.
 *
 * The remaining registers are free for computations.
 * Each call to a public method should retain this convention.
 *
 * The stack will have the following structure:
 *
 *  Location     Name               Description
 *               (as referred to
 *               in the code)
 *
 *  - fp[104]    Address regexp     Address of the JSRegExp object. Unused in
 *                                  native code, passed to match signature of
 *                                  the interpreter.
 *  - fp[96]     isolate            Address of the current isolate.
 *  ^^^^^^^^^ sp when called ^^^^^^^^^
 *  - fp[16..88] r19-r28            Backup of CalleeSaved registers.
 *  - fp[8]      lr                 Return from the RegExp code.
 *  - fp[0]      fp                 Old frame pointer.
 *  ^^^^^^^^^ fp ^^^^^^^^^
 *  - fp[-8]     frame marker
 *  - fp[-16]    isolate
 *  - fp[-24]    direct_call        1 => Direct call from JavaScript code.
 *                                  0 => Call through the runtime system.
 *  - fp[-32]    output_size        Output may fit multiple sets of matches.
 *  - fp[-40]    input              Handle containing the input string.
 *  - fp[-48]    success_counter
 *  ^^^^^^^^^^^^^ From here and downwards we store 32 bit values ^^^^^^^^^^^^^
 *  - fp[-56]    register N         Capture registers initialized with
 *  - fp[-60]    register N + 1     non_position_value.
 *               ...                The first kNumCachedRegisters (N) registers
 *               ...                are cached in x0 to x7.
 *               ...                Only positions must be stored in the first
 *  -            ...                num_saved_registers_ registers.
 *  -            ...
 *  -            register N + num_registers - 1
 *  ^^^^^^^^^ sp ^^^^^^^^^
 *
 * The first num_saved_registers_ registers are initialized to point to
 * "character -1" in the string (i.e., char_size() bytes before the first
 * character of the string). The remaining registers start out as garbage.
 *
 * The data up to the return address must be placed there by the calling
 * code and the remaining arguments are passed in registers, e.g. by calling the
 * code entry as cast to a function with the signature:
 * int (*match)(String input_string,
 *              int start_index,
 *              Address start,
 *              Address end,
 *              int* capture_output_array,
 *              int num_capture_registers,
 *              bool direct_call = false,
 *              Isolate* isolate,
 *              Address regexp);
 * The call is performed by NativeRegExpMacroAssembler::Execute()
 * (in regexp-macro-assembler.cc) via the GeneratedCode wrapper.
 */

#define __ ACCESS_MASM(masm_)

RegExpMacroAssemblerARM64::RegExpMacroAssemblerARM64(Isolate* isolate,
                                                     Zone* zone, Mode mode,
                                                     int registers_to_save)
    : NativeRegExpMacroAssembler(isolate, zone, mode),
      masm_(std::make_unique<MacroAssembler>(
          isolate, zone, CodeObjectRequired{false},
          NewAssemblerBuffer(kInitialBufferSize))),
      no_root_array_scope_(masm_.get()),
      num_registers_(registers_to_save),
      num_saved_registers_(registers_to_save),
      entry_label_(),
      start_label_(),
      success_label_(),
      backtrack_label_(),
      exit_label_(),
      backtrack_fixups_(zone) {
  DCHECK_EQ(0, registers_to_save % 2);
  // We can cache at most 16 W registers in x0-x7.
  static_assert(kNumCachedRegisters <= 16);
  static_assert((kNumCachedRegisters % 2) == 0);
  __ CallTarget();

  __ B(&entry_label_);   // We'll write the entry code later.
  __ Bind(&start_label_);  // And then continue from here.
}

RegExpMacroAssemblerARM64::~RegExpMacroAssemblerARM64() = default;

void RegExpMacroAssemblerARM64::AbortedCodeGeneration() {
  masm_->AbortedCodeGeneration();
  entry_label_.Unuse();
  start_label_.Unuse();
  success_label_.Unuse();
  backtrack_label_.Unuse();
  exit_label_.Unuse();
  check_preempt_label_.Unuse();
  stack_overflow_label_.Unuse();
  fallback_label_.Unuse();
}

void RegExpMacroAssemblerARM64::AdvanceCurrentPosition(int by) {
  if (by != 0) {
    __ Add(current_input_offset(),
           current_input_offset(), by * char_size());
  }
}

void RegExpMacroAssemblerARM64::AdvanceRegister(int reg, int by) {
  DCHECK((reg >= 0) && (reg < num_registers_));
  if (by != 0) {
    RegisterState register_state = GetRegisterState(reg);
    switch (register_state) {
      case STACKED:
        __ Ldr(w10, register_location(reg));
        __ Add(w10, w10, by);
        __ Str(w10, register_location(reg));
        break;
      case CACHED_LSW: {
        Register to_advance = GetCachedRegister(reg);
        __ Add(to_advance, to_advance, by);
        break;
      }
      case CACHED_MSW: {
        Register to_advance = GetCachedRegister(reg);
        // Sign-extend to int64, shift as uint64, cast back to int64.
        __ Add(
            to_advance, to_advance,
            static_cast<int64_t>(static_cast<uint64_t>(static_cast<int64_t>(by))
                                 << kWRegSizeInBits));
        break;
      }
      default:
        UNREACHABLE();
    }
  }
}

void RegExpMacroAssemblerARM64::Backtrack() {
  // Defer to the shared backtrack block bound in GetCode: only there, with
  // the body fully emitted, is it known whether anything was ever pushed.
  // If nothing was, the only value a pop could yield is the fail label,
  // so the block reduces to Fail() and the backtrack stack (including the
  // fail label itself) is elided entirely.
  __ B(&backtrack_label_);
}

void RegExpMacroAssemblerARM64::EmitBacktrack() {
  CheckPreemption();
  if (has_backtrack_limit()) {
    Label next;
    UseScratchRegisterScope temps(masm_.get());
    Register scratch = temps.AcquireW();
    __ Ldr(scratch, MemOperand(frame_pointer(), kBacktrackCountOffset));
    __ Add(scratch, scratch, 1);
    __ Str(scratch, MemOperand(frame_pointer(), kBacktrackCountOffset));
    __ Cmp(scratch, Operand(backtrack_limit()));
    __ B(ne, &next);

    // Backtrack limit exceeded.
    if (can_fallback()) {
      __ B(&fallback_label_);
    } else {
      // Can't fallback, so we treat it as a failed match.
      Fail();
    }

    __ bind(&next);
  }
  Pop(w10);
  __ Add(x10, code_pointer(), Operand(w10, UXTW));
  __ Br(x10);
}

void RegExpMacroAssemblerARM64::Bind(Label* label) {
  // Backtrack targets are bound with BindJumpTarget.
  DCHECK(!backtrack_fixups_.contains(label));
  __ Bind(label);
}

void RegExpMacroAssemblerARM64::BindJumpTarget(Label* label) {
  __ BindJumpTarget(label);
  PatchBacktrackFixups(label);
}

void RegExpMacroAssemblerARM64::PatchBacktrackFixups(Label* label) {
  auto range = backtrack_fixups_.equal_range(label);
  if (range.first == range.second) return;
  DCHECK(label->is_bound());
  uint32_t target = static_cast<uint32_t>(
      label->pos() + InstructionStream::kHeaderSize - kHeapObjectTag);
  for (auto it = range.first; it != range.second; ++it) {
#ifdef DEBUG
    Instruction* movz = masm_->InstructionAt(it->second);
    Instruction* movk = movz->following();
    DCHECK(movz->IsMovz());
    DCHECK_EQ(movz->ShiftMoveWide(), 0);
    DCHECK_EQ(movz->ImmMoveWide(), 0);
    DCHECK_EQ(movz->Rd(), w10.code());
    DCHECK(movk->IsMovk());
    DCHECK_EQ(movk->ShiftMoveWide(), 1);
    DCHECK_EQ(movk->ImmMoveWide(), 0);
    DCHECK_EQ(movk->Rd(), w10.code());
#endif
    PatchingAssembler patcher(zone(), masm_->options(),
                              masm_->buffer_start() + it->second,
                              kBacktrackFixupInstructions);
    patcher.movz(w10, target & 0xFFFF);
    patcher.movk(w10, target >> 16, 16);
  }
  backtrack_fixups_.erase(range.first, range.second);
}

void RegExpMacroAssemblerARM64::CheckCharacter(uint32_t c, Label* on_equal) {
  CompareAndBranchOrBacktrack(current_character(), c, eq, on_equal);
}

void RegExpMacroAssemblerARM64::CheckCharacterGT(base::uc16 limit,
                                                 Label* on_greater) {
  CompareAndBranchOrBacktrack(current_character(), limit, hi, on_greater);
}

void RegExpMacroAssemblerARM64::CheckAtStart(int cp_offset,
                                             Label* on_at_start) {
  __ Add(w10, current_input_offset(),
         Operand(-char_size() + cp_offset * char_size()));
  __ Cmp(w10, string_start_minus_one());
  BranchOrBacktrack(eq, on_at_start);
}

void RegExpMacroAssemblerARM64::CheckNotAtStart(int cp_offset,
                                                Label* on_not_at_start) {
  __ Add(w10, current_input_offset(),
         Operand(-char_size() + cp_offset * char_size()));
  __ Cmp(w10, string_start_minus_one());
  BranchOrBacktrack(ne, on_not_at_start);
}

void RegExpMacroAssemblerARM64::CheckCharacterLT(base::uc16 limit,
                                                 Label* on_less) {
  CompareAndBranchOrBacktrack(current_character(), limit, lo, on_less);
}

void RegExpMacroAssemblerARM64::CheckCharacters(
    base::Vector<const base::uc16> str, int cp_offset, Label* on_failure,
    bool check_end_of_string) {
  // This method is only ever called from the unittests.

  if (check_end_of_string) {
    // Is last character of required match inside string.
    CheckPosition(cp_offset + str.length() - 1, on_failure);
  }

  Register characters_address = x11;

  __ Add(characters_address,
         input_end(),
         Operand(current_input_offset(), SXTW));
  if (cp_offset != 0) {
    __ Add(characters_address, characters_address, cp_offset * char_size());
  }

  for (int i = 0; i < str.length(); i++) {
    if (mode() == LATIN1) {
      __ Ldrb(w10, MemOperand(characters_address, 1, PostIndex));
      DCHECK_GE(String::kMaxOneByteCharCode, str[i]);
    } else {
      __ Ldrh(w10, MemOperand(characters_address, 2, PostIndex));
    }
    CompareAndBranchOrBacktrack(w10, str[i], ne, on_failure);
  }
}

void RegExpMacroAssemblerARM64::CheckFixedLengthLoop(Label* on_equal) {
  set_backtrack_stack_used();
  __ Ldr(w10, MemOperand(backtrack_stackpointer()));
  __ Cmp(current_input_offset(), w10);
  __ Cset(x11, eq);
  __ Add(backtrack_stackpointer(),
         backtrack_stackpointer(), Operand(x11, LSL, kWRegSizeLog2));
  BranchOrBacktrack(eq, on_equal);
}

void RegExpMacroAssemblerARM64::PushCachedRegisters() {
  CPURegList cached_registers(CPURegister::kRegister, kXRegSizeInBits, 0, 7);
  DCHECK_EQ(kNumCachedRegisters, cached_registers.Count() * 2);
  __ PushCPURegList(cached_registers);
}

void RegExpMacroAssemblerARM64::PopCachedRegisters() {
  CPURegList cached_registers(CPURegister::kRegister, kXRegSizeInBits, 0, 7);
  DCHECK_EQ(kNumCachedRegisters, cached_registers.Count() * 2);
  __ PopCPURegList(cached_registers);
}

void RegExpMacroAssemblerARM64::CheckNotBackReferenceIgnoreCase(
    int start_reg, bool read_backward, bool unicode, Label* on_no_match) {
  Label fallthrough;

  Register capture_start_offset = w10;
  // The capture length is pushed around the call to the C helper below.
  Register capture_length = w15;

  // Find length of back-referenced capture.
  DCHECK_EQ(0, start_reg % 2);
  if (start_reg < kNumCachedRegisters) {
    __ Mov(capture_start_offset.X(), GetCachedRegister(start_reg));
    __ Lsr(x11, GetCachedRegister(start_reg), kWRegSizeInBits);
  } else {
    __ Ldp(w11, capture_start_offset, capture_location(start_reg, x10));
  }
  __ Sub(capture_length, w11, capture_start_offset);  // Length to check.

  // At this point, the capture registers are either both set or both cleared.
  // If the capture length is zero, then the capture is either empty or cleared.
  // Fall through in both cases.
  __ CompareAndBranch(capture_length, Operand(0), eq, &fallthrough);

  // Check that there are enough characters left in the input.
  if (read_backward) {
    __ Add(w12, string_start_minus_one(), capture_length);
    __ Cmp(current_input_offset(), w12);
    BranchOrBacktrack(le, on_no_match);
  } else {
    __ Cmn(capture_length, current_input_offset());
    BranchOrBacktrack(gt, on_no_match);
  }

  if (mode() == LATIN1) {
    Label success;
    Label fail;
    Label loop_check;

    Register capture_start_address = x12;
    Register capture_end_address = x13;
    Register current_position_address = x14;

    __ Add(capture_start_address,
           input_end(),
           Operand(capture_start_offset, SXTW));
    __ Add(capture_end_address, capture_start_address,
           Operand(capture_length, SXTW));
    __ Add(current_position_address,
           input_end(),
           Operand(current_input_offset(), SXTW));
    if (read_backward) {
      // Offset by length when matching backwards.
      __ Sub(current_position_address, current_position_address,
             Operand(capture_length, SXTW));
    }

    Label loop;
    __ Bind(&loop);
    __ Ldrb(w10, MemOperand(capture_start_address, 1, PostIndex));
    __ Ldrb(w11, MemOperand(current_position_address, 1, PostIndex));
    __ Cmp(w10, w11);
    __ B(eq, &loop_check);

    // Mismatch, try case-insensitive match (converting letters to lower-case).
    __ Orr(w10, w10, 0x20);  // Convert capture character to lower-case.
    __ Orr(w11, w11, 0x20);  // Also convert input character.
    __ Cmp(w11, w10);
    __ B(ne, &fail);
    __ Sub(w10, w10, 'a');
    __ Cmp(w10, 'z' - 'a');  // Is w10 a lowercase letter?
    __ B(ls, &loop_check);  // In range 'a'-'z'.
    // Latin-1: Check for values in range [224,254] but not 247.
    __ Sub(w10, w10, 224 - 'a');
    __ Cmp(w10, 254 - 224);
    __ Ccmp(w10, 247 - 224, ZFlag, ls);  // Check for 247.
    __ B(eq, &fail);  // Weren't Latin-1 letters.

    __ Bind(&loop_check);
    __ Cmp(capture_start_address, capture_end_address);
    __ B(lo, &loop);
    __ B(&success);

    __ Bind(&fail);
    BranchOrBacktrack(al, on_no_match);

    __ Bind(&success);
    // Compute new value of character position after the matched part.
    __ Sub(current_input_offset().X(), current_position_address, input_end());
    if (read_backward) {
      __ Sub(current_input_offset().X(), current_input_offset().X(),
             Operand(capture_length, SXTW));
    }
    if (v8_flags.debug_code) {
      __ Cmp(current_input_offset().X(), Operand(current_input_offset(), SXTW));
      __ Ccmp(current_input_offset(), 0, NoFlag, eq);
      // The current input offset should be <= 0, and fit in a W register.
      __ Check(le, AbortReason::kOffsetOutOfRange);
    }
  } else {
    DCHECK(mode() == UC16);
    int argument_count = 4;

    PushCachedRegisters();
    __ Push(padreg, capture_length.X());

    // Put arguments into arguments registers.
    // Parameters are
    //   x0: Address byte_offset1 - Address captured substring's start.
    //   x1: Address byte_offset2 - Address of current character position.
    //   w2: size_t byte_length - length of capture in bytes(!)
    //   x3: Isolate* isolate.

    // Address of start of capture.
    __ Add(x0, input_end(), Operand(capture_start_offset, SXTW));
    // Length of capture.
    __ Mov(w2, capture_length);
    // Address of current input position.
    __ Add(x1, input_end(), Operand(current_input_offset(), SXTW));
    if (read_backward) {
      __ Sub(x1, x1, Operand(capture_length, SXTW));
    }
    // Isolate.
    __ Mov(x3, ExternalReference::isolate_address(isolate()));

    {
      AllowExternalCallThatCantCauseGC scope(masm_.get());
      ExternalReference function =
          unicode
              ? ExternalReference::re_case_insensitive_compare_unicode()
              : ExternalReference::re_case_insensitive_compare_non_unicode();
      CallCFunctionFromIrregexpCode(function, argument_count);
    }

    // Check if function returned non-zero for success or zero for failure.
    // x0 is one of the registers used as a cache so it must be tested before
    // the cache is restored.
    __ Cmp(x0, 0);
    __ Pop(capture_length.X(), padreg);
    PopCachedRegisters();
    BranchOrBacktrack(eq, on_no_match);

    // On success, advance position by length of capture.
    if (read_backward) {
      __ Sub(current_input_offset(), current_input_offset(), capture_length);
    } else {
      __ Add(current_input_offset(), current_input_offset(), capture_length);
    }
  }

  __ Bind(&fallthrough);
}

void RegExpMacroAssemblerARM64::CheckNotBackReference(int start_reg,
                                                      bool read_backward,
                                                      Label* on_no_match) {
  Label fallthrough;

  Register capture_start_address = x12;
  Register capture_end_address = x13;
  Register current_position_address = x14;
  Register capture_length = w15;

  // Find length of back-referenced capture.
  DCHECK_EQ(0, start_reg % 2);
  if (start_reg < kNumCachedRegisters) {
    __ Mov(x10, GetCachedRegister(start_reg));
    __ Lsr(x11, GetCachedRegister(start_reg), kWRegSizeInBits);
  } else {
    __ Ldp(w11, w10, capture_location(start_reg, x10));
  }
  __ Sub(capture_length, w11, w10);  // Length to check.

  // At this point, the capture registers are either both set or both cleared.
  // If the capture length is zero, then the capture is either empty or cleared.
  // Fall through in both cases.
  __ CompareAndBranch(capture_length, Operand(0), eq, &fallthrough);

  // Check that there are enough characters left in the input.
  if (read_backward) {
    __ Add(w12, string_start_minus_one(), capture_length);
    __ Cmp(current_input_offset(), w12);
    BranchOrBacktrack(le, on_no_match);
  } else {
    __ Cmn(capture_length, current_input_offset());
    BranchOrBacktrack(gt, on_no_match);
  }

  // Compute pointers to match string and capture string
  __ Add(capture_start_address, input_end(), Operand(w10, SXTW));
  __ Add(capture_end_address,
         capture_start_address,
         Operand(capture_length, SXTW));
  __ Add(current_position_address,
         input_end(),
         Operand(current_input_offset(), SXTW));
  if (read_backward) {
    // Offset by length when matching backwards.
    __ Sub(current_position_address, current_position_address,
           Operand(capture_length, SXTW));
  }

  Label loop;
  __ Bind(&loop);
  if (mode() == LATIN1) {
    __ Ldrb(w10, MemOperand(capture_start_address, 1, PostIndex));
    __ Ldrb(w11, MemOperand(current_position_address, 1, PostIndex));
  } else {
    DCHECK(mode() == UC16);
    __ Ldrh(w10, MemOperand(capture_start_address, 2, PostIndex));
    __ Ldrh(w11, MemOperand(current_position_address, 2, PostIndex));
  }
  __ Cmp(w10, w11);
  BranchOrBacktrack(ne, on_no_match);
  __ Cmp(capture_start_address, capture_end_address);
  __ B(lo, &loop);

  // Move current character position to position after match.
  __ Sub(current_input_offset().X(), current_position_address, input_end());
  if (read_backward) {
    __ Sub(current_input_offset().X(), current_input_offset().X(),
           Operand(capture_length, SXTW));
  }

  if (v8_flags.debug_code) {
    __ Cmp(current_input_offset().X(), Operand(current_input_offset(), SXTW));
    __ Ccmp(current_input_offset(), 0, NoFlag, eq);
    // The current input offset should be <= 0, and fit in a W register.
    __ Check(le, AbortReason::kOffsetOutOfRange);
  }
  __ Bind(&fallthrough);
}

void RegExpMacroAssemblerARM64::CheckNotCharacter(unsigned c,
                                                  Label* on_not_equal) {
  CompareAndBranchOrBacktrack(current_character(), c, ne, on_not_equal);
}

void RegExpMacroAssemblerARM64::CheckCharacterAfterAnd(uint32_t c,
                                                       uint32_t mask,
                                                       Label* on_equal) {
  // A single-bit mask compared against zero or itself tests one bit of the
  // current character, which tbz/tbnz do without the And.
  if (base::bits::IsPowerOfTwo(mask) && (c == 0 || c == mask)) {
    TestBitAndBranchOrBacktrack(current_character(),
                                base::bits::CountTrailingZeros(mask),
                                /*jump_if_set=*/c == mask, on_equal);
    return;
  }
  __ And(w10, current_character(), mask);
  CompareAndBranchOrBacktrack(w10, c, eq, on_equal);
}

void RegExpMacroAssemblerARM64::CheckNotCharacterAfterAnd(unsigned c,
                                                          unsigned mask,
                                                          Label* on_not_equal) {
  // As in CheckCharacterAfterAnd, with the branch sense inverted.
  if (base::bits::IsPowerOfTwo(mask) && (c == 0 || c == mask)) {
    TestBitAndBranchOrBacktrack(current_character(),
                                base::bits::CountTrailingZeros(mask),
                                /*jump_if_set=*/c == 0, on_not_equal);
    return;
  }
  __ And(w10, current_character(), mask);
  CompareAndBranchOrBacktrack(w10, c, ne, on_not_equal);
}

void RegExpMacroAssemblerARM64::CheckNotCharacterAfterMinusAnd(
    base::uc16 c, base::uc16 minus, base::uc16 mask, Label* on_not_equal) {
  DCHECK_GT(String::kMaxUtf16CodeUnit, minus);
  __ Sub(w10, current_character(), minus);
  __ And(w10, w10, mask);
  CompareAndBranchOrBacktrack(w10, c, ne, on_not_equal);
}

void RegExpMacroAssemblerARM64::CheckCharacterInRange(base::uc16 from,
                                                      base::uc16 to,
                                                      Label* on_in_range) {
  __ Sub(w10, current_character(), from);
  // Unsigned lower-or-same condition.
  CompareAndBranchOrBacktrack(w10, to - from, ls, on_in_range);
}

void RegExpMacroAssemblerARM64::CheckCharacterNotInRange(
    base::uc16 from, base::uc16 to, Label* on_not_in_range) {
  __ Sub(w10, current_character(), from);
  // Unsigned higher condition.
  CompareAndBranchOrBacktrack(w10, to - from, hi, on_not_in_range);
}

void RegExpMacroAssemblerARM64::CallIsCharacterInRangeArray(
    const ZoneList<CharacterRange>* ranges) {
  static const int kNumArguments = 2;
  __ Mov(w0, current_character());
  __ Mov(x1, GetOrAddRangeArray(ranges));

  {
    // We have a frame (set up in GetCode), but the assembler doesn't know.
    FrameScope scope(masm_.get(), StackFrame::MANUAL);
    CallCFunctionFromIrregexpCode(
        ExternalReference::re_is_character_in_range_array(), kNumArguments);
  }
}

bool RegExpMacroAssemblerARM64::CheckCharacterInRangeArray(
    const ZoneList<CharacterRange>* ranges, Label* on_in_range) {
  // Note: due to the arm64 oddity of x0 being a 'cached register',
  // pushing/popping registers must happen outside of CallIsCharacterInRange
  // s.t. we can compare the return value to 0 before popping x0.
  PushCachedRegisters();
  CallIsCharacterInRangeArray(ranges);
  __ Cmp(x0, 0);
  PopCachedRegisters();
  BranchOrBacktrack(ne, on_in_range);
  return true;
}

bool RegExpMacroAssemblerARM64::CheckCharacterNotInRangeArray(
    const ZoneList<CharacterRange>* ranges, Label* on_not_in_range) {
  // Note: due to the arm64 oddity of x0 being a 'cached register',
  // pushing/popping registers must happen outside of CallIsCharacterInRange
  // s.t. we can compare the return value to 0 before popping x0.
  PushCachedRegisters();
  CallIsCharacterInRangeArray(ranges);
  __ Cmp(x0, 0);
  PopCachedRegisters();
  BranchOrBacktrack(eq, on_not_in_range);
  return true;
}

void RegExpMacroAssemblerARM64::CheckBitInTable(Handle<ByteArray> table,
                                                Label* on_bit_set) {
  __ Mov(x11, Operand(table));
  if ((mode() != LATIN1) || (kTableMask != String::kMaxOneByteCharCode)) {
    __ And(w10, current_character(), kTableMask);
    __ Add(w10, w10, OFFSET_OF_DATA_START(ByteArray) - kHeapObjectTag);
  } else {
    __ Add(w10, current_character(),
           OFFSET_OF_DATA_START(ByteArray) - kHeapObjectTag);
  }
  __ Ldrb(w11, MemOperand(x11, w10, UXTW));
  CompareAndBranchOrBacktrack(w11, 0, ne, on_bit_set);
}

void RegExpMacroAssemblerARM64::EmitSkipUntilBitInTableSimdHelper(
    int cp_offset, int advance_by, Handle<ByteArray> nibble_table_handle,
    int bounds_check_offset, Label* scalar_fallback,
    base::FunctionRef<void(Register, Register)> on_match) {
  // This function uses x8, x9, x10, x11 as scratch, and v0-v7 for simd.

  DCHECK(!nibble_table_handle.is_null());

  Label simd_loop, advance_vector, process_next_bit;
  static constexpr int kVectorSize = 16;
  // Currently this helper is only used for LATIN1.
  DCHECK_EQ(mode(), RegExpMacroAssembler::LATIN1);
  const int kCharsPerVector = kVectorSize / char_size();

  // Hoist the bounds check, there is one more copy before the loop backedge.
  //
  // Fallback to scalar version if there are less than kCharsPerVector chars
  // left in the subject. We subtract 1 because CheckPosition assumes we are
  // reading 1 character plus cp_offset. So the -1 is the character that is
  // assumed to be read by default.
  static constexpr int kCheckPositionOffset = -1;
  CheckPosition(bounds_check_offset + kCharsPerVector + kCheckPositionOffset,
                scalar_fallback);

  // Hoist constants.
  //
  // Load table and mask constants.
  // For a description of the table layout, check the comment on
  // BoyerMooreLookahead::GetSkipTable in regexp-compiler.cc.
  VRegister nibble_table = v0;
  __ Mov(x8, Operand(nibble_table_handle));
  __ Add(x8, x8, OFFSET_OF_DATA_START(ByteArray) - kHeapObjectTag);
  __ Ld1(nibble_table.V16B(), MemOperand(x8));
  VRegister nibble_mask = v1;
  const uint64_t nibble_mask_imm = 0x0f0f0f0f'0f0f0f0f;
  __ Movi(nibble_mask.V16B(), nibble_mask_imm, nibble_mask_imm);
  VRegister hi_nibble_lookup_mask = v2;
  const uint64_t hi_nibble_mask_imm = 0x80402010'08040201;
  __ Movi(hi_nibble_lookup_mask.V16B(), hi_nibble_mask_imm, hi_nibble_mask_imm);

  __ Bind(&simd_loop);
  // Load next characters into vector.
  VRegister input_vec = v3;
  __ Add(x8, input_end(), Operand(current_input_offset(), SXTW));
  __ Add(x8, x8, cp_offset * char_size());
  __ Ld1(input_vec.V16B(), MemOperand(x8));

  // Extract low nibbles.
  // lo_nibbles = input & 0x0f
  VRegister lo_nibbles = v4;
  __ And(lo_nibbles.V16B(), nibble_mask.V16B(), input_vec.V16B());
  // Extract high nibbles.
  // hi_nibbles = (input >> 4) & 0x0f
  VRegister hi_nibbles = v5;
  __ Ushr(hi_nibbles.V16B(), input_vec.V16B(), 4);
  __ And(hi_nibbles.V16B(), hi_nibbles.V16B(), nibble_mask.V16B());

  // Get rows of nibbles table based on low nibbles.
  // row = nibble_table[lo_nibbles]
  VRegister row = v6;
  __ Tbl(row.V16B(), nibble_table.V16B(), lo_nibbles.V16B());

  // Check if high nibble is set in row.
  // bitmask = 1 << (hi_nibbles & 0x7)
  //         = hi_nibbles_lookup_mask[hi_nibbles] & 0x7
  // Note: The hi_nibbles & 0x7 part is implicitly executed, because the
  // input table contains two repeats of the 0x80402010'08040201 pattern.
  VRegister bitmask = v7;
  __ Tbl(bitmask.V16B(), hi_nibble_lookup_mask.V16B(), hi_nibbles.V16B());

  // result = row & bitmask != 0
  VRegister result = ReassignRegister(lo_nibbles);
  __ Cmtst(result.V16B(), row.V16B(), bitmask.V16B());

  // Narrow the result to 64 bit.
  __ Shrn(result.V8B(), result.V8H(), 4);
  __ Umov(x9, result.V1D(), 0);
  __ Cbz(x9, &advance_vector);

  __ Bind(&process_next_bit);
  CountTrailingZeros(x8, x9);

  // Calculate character index = bit index / 4.
  __ Lsr(x8, x8, 2);
  if (mode() == RegExpMacroAssembler::UC16) {
    // Make sure that we skip an even number of bytes in 2-byte subjects.  Odd
    // skips can happen if the higher byte produced a match.  False positives
    // should be rare and are no problem in general, as the following
    // instructions will check for an exact match.
    __ And(x8, x8, Immediate(0xfffe));
  }

  // We've found a match and loaded the bit position into w8. x9 MUST be
  // preserved across this call if execution continues in the fallthrough path.
  on_match(w8, x9);

  // Clear the lowest set nibble.
  CountTrailingZeros(x8, x9);
  __ Mov(x10, 0xF);
  __ Lsl(x10, x10, x8);
  __ Bic(x9, x9, x10);
  __ Cbnz(x9, &process_next_bit);

  // The maximum lookahead for boyer moore is less than vector size, so we can
  // ignore advance_by in the vectorized version.
  DCHECK_LE(advance_by, compiler_constants::kMaxLookaheadForBoyerMoore);
  DCHECK_LT(compiler_constants::kMaxLookaheadForBoyerMoore, kCharsPerVector);

  __ Bind(&advance_vector);
  AdvanceCurrentPosition(kCharsPerVector);
  CheckPosition(bounds_check_offset + kCharsPerVector + kCheckPositionOffset,
                scalar_fallback);
  __ B(&simd_loop);
}

void RegExpMacroAssemblerARM64::SkipUntilBitInTable(
    int cp_offset, Handle<ByteArray> table,
    Handle<ByteArray> nibble_table_array, int advance_by,
    int bounds_check_offset, Label* on_match, Label* on_no_match) {
  Label scalar_repeat;

  Register table_reg = x13;
  __ Mov(table_reg, Operand(table));

  auto emit_scalar_check = [&]() {
    CheckPosition(bounds_check_offset, on_no_match);
    LoadCurrentCharacterUnchecked(cp_offset, 1);
    Register index = w10;
    if ((mode() != LATIN1) || (kTableMask != String::kMaxOneByteCharCode)) {
      __ And(index, current_character(), kTableMask);
      __ Add(index, index, OFFSET_OF_DATA_START(ByteArray) - kHeapObjectTag);
    } else {
      __ Add(index, current_character(),
             OFFSET_OF_DATA_START(ByteArray) - kHeapObjectTag);
    }
    Register found_in_table = w11;
    __ Ldrb(found_in_table, MemOperand(table_reg, index, UXTW));
    __ Cbnz(found_in_table, on_match);
    AdvanceCurrentPosition(advance_by);
  };

  if (SkipUntilBitInTableUseSimd(advance_by)) {
    // Scalar check for the first position to avoid SIMD setup overhead if we
    // find a potential match immediately.
    emit_scalar_check();

    DCHECK(!nibble_table_array.is_null());
    Label scalar;
    EmitSkipUntilBitInTableSimdHelper(
        cp_offset, advance_by, nibble_table_array, bounds_check_offset, &scalar,
        [&](Register index, Register callee_saved) {
          // No need to push callee_saved since we never fall through.
          __ Add(current_input_offset(), current_input_offset(), index);
          LoadCurrentCharacterUnchecked(cp_offset, 1);
          __ B(on_match);
        });
    Bind(&scalar);
  }

  // Scalar version.
  Bind(&scalar_repeat);
  emit_scalar_check();
  __ B(&scalar_repeat);
}

bool RegExpMacroAssemblerARM64::SkipUntilBitInTableUseSimd(int advance_by) {
  // We only use SIMD instead of the scalar version if we advance by 1 byte
  // in each iteration. For higher values the scalar version performs better.
  // We only implemented the SIMD version in one-byte mode.
  return v8_flags.regexp_simd && advance_by * char_size() == 1;
}

bool RegExpMacroAssemblerARM64::SkipUntilCharAndUseSimd(int advance_by) {
  return v8_flags.regexp_simd && advance_by == 1;
}

void RegExpMacroAssemblerARM64::SkipUntilCharAndSimd(
    int cp_offset, int advance_by, unsigned character, unsigned mask,
    int bounds_check_offset, Label* on_match, Label* on_no_match) {
  Label scalar, simd_loop, found;
  static constexpr int kVectorSize = 16;
  const int kCharsPerVector = kVectorSize / char_size();

  // Hoist bounds check.
  static constexpr int kCheckPositionOffset = -1;
  const int check_offset =
      bounds_check_offset + kCharsPerVector + kCheckPositionOffset;
  CheckPosition(check_offset, &scalar);

  // Load constants.
  VRegister char_vec = v0;
  VRegister mask_vec = v1;
  if (char_size() == 1) {
    __ Movi(char_vec.V16B(), character & char_mask());
    __ Movi(mask_vec.V16B(), mask & char_mask());
  } else {
    __ Movi(char_vec.V8H(), character & char_mask());
    __ Movi(mask_vec.V8H(), mask & char_mask());
  }

  __ Bind(&simd_loop);
  // Load next characters into vector.
  VRegister input_vec = v2;
  __ Add(x8, input_end(), Operand(current_input_offset(), SXTW));
  __ Add(x8, x8, cp_offset * char_size());
  __ Ld1(input_vec.V16B(), MemOperand(x8));

  // Extract matched characters using mask.
  VRegister temp_vec = v3;
  __ And(temp_vec.V16B(), mask_vec.V16B(), input_vec.V16B());

  // Compare characters.
  if (char_size() == 1) {
    __ Cmeq(temp_vec.V16B(), temp_vec.V16B(), char_vec.V16B());
  } else {
    __ Cmeq(temp_vec.V8H(), temp_vec.V8H(), char_vec.V8H());
  }

  // Narrow the result to 64 bit.
  VRegister result_vec = v4;
  __ Shrn(result_vec.V8B(), temp_vec.V8H(), 4 * char_size());
  __ Umov(x9, result_vec.V1D(), 0);
  __ Cbnz(x9, &found);

  AdvanceCurrentPosition(kCharsPerVector);
  CheckPosition(check_offset, &scalar);
  __ B(&simd_loop);

  // Match found. Calculate index and jump to on_match.
  __ Bind(&found);
  CountTrailingZeros(x8, x9);
  __ Lsr(x8, x8, 2);
  __ Add(current_input_offset(), current_input_offset(), w8);
  LoadCurrentCharacterUnchecked(cp_offset, 1);
  __ B(on_match);

  __ Bind(&scalar);
}

bool RegExpMacroAssemblerARM64::SkipUntilCharUseSimd(int advance_by) {
  return v8_flags.regexp_simd && advance_by == 1;
}

void RegExpMacroAssemblerARM64::SkipUntilCharSimd(int cp_offset, int advance_by,
                                                  unsigned character,
                                                  int bounds_check_offset,
                                                  Label* on_match,
                                                  Label* on_no_match) {
  Label scalar, simd_loop, found;
  static constexpr int kVectorSize = 16;
  const int kCharsPerVector = kVectorSize / char_size();

  static constexpr int kCheckPositionOffset = -1;
  const int check_offset =
      bounds_check_offset + kCharsPerVector + kCheckPositionOffset;
  DCHECK_GE(check_offset, 0);
  CheckPosition(check_offset, &scalar);

  VRegister char_vec = v0;
  __ Mov(w11, character);
  if (char_size() == 1) {
    __ Dup(char_vec.V16B(), w11);
  } else {
    __ Dup(char_vec.V8H(), w11);
  }

  __ Bind(&simd_loop);
  // Load next characters into vector.
  VRegister input_vec = v1;
  __ Add(x8, input_end(), Operand(current_input_offset(), SXTW));
  __ Add(x8, x8, cp_offset * char_size());
  __ Ld1(input_vec.V16B(), MemOperand(x8));

  VRegister eq = v2;
  if (char_size() == 1) {
    __ Cmeq(eq.V16B(), input_vec.V16B(), char_vec.V16B());
  } else {
    __ Cmeq(eq.V8H(), input_vec.V8H(), char_vec.V8H());
  }

  // Narrow to 64 bits.
  __ Shrn(eq.V8B(), eq.V8H(), 4 * char_size());
  __ Umov(x9, eq.V1D(), 0);
  __ Cbnz(x9, &found);

  AdvanceCurrentPosition(kCharsPerVector);
  CheckPosition(check_offset, &scalar);
  __ B(&simd_loop);

  __ Bind(&found);
  CountTrailingZeros(x8, x9);
  __ Lsr(x8, x8, 2);

  __ Add(current_input_offset(), current_input_offset(), w8);
  LoadCurrentCharacterUnchecked(cp_offset, 1);
  __ B(on_match);

  __ Bind(&scalar);
}

bool RegExpMacroAssemblerARM64::SkipUntilCharOrCharUseSimd(int advance_by) {
  return v8_flags.regexp_simd && advance_by == 1;
}

void RegExpMacroAssemblerARM64::SkipUntilCharOrCharSimd(
    int cp_offset, int advance_by, unsigned char1, unsigned char2,
    int bounds_check_offset, Label* on_match, Label* on_no_match) {
  Label scalar, simd_loop, found;
  static constexpr int kVectorSize = 16;
  const int kCharsPerVector = kVectorSize / char_size();

  static constexpr int kCheckPositionOffset = -1;
  const int check_offset =
      bounds_check_offset + kCharsPerVector + kCheckPositionOffset;
  CheckPosition(check_offset, &scalar);

  VRegister char1_vec = v0;
  VRegister char2_vec = v1;

  __ Mov(w11, char1);
  __ Mov(w12, char2);
  if (char_size() == 1) {
    __ Dup(char1_vec.V16B(), w11);
    __ Dup(char2_vec.V16B(), w12);
  } else {
    __ Dup(char1_vec.V8H(), w11);
    __ Dup(char2_vec.V8H(), w12);
  }

  __ Bind(&simd_loop);
  // Load next characters into vector.
  VRegister input_vec = v2;
  __ Add(x8, input_end(), Operand(current_input_offset(), SXTW));
  __ Add(x8, x8, cp_offset * char_size());
  __ Ld1(input_vec.V16B(), MemOperand(x8));

  VRegister eq1 = v4;
  VRegister eq2 = v3;

  if (char_size() == 1) {
    __ Cmeq(eq1.V16B(), input_vec.V16B(), char1_vec.V16B());
    __ Cmeq(eq2.V16B(), input_vec.V16B(), char2_vec.V16B());
  } else {
    __ Cmeq(eq1.V8H(), input_vec.V8H(), char1_vec.V8H());
    __ Cmeq(eq2.V8H(), input_vec.V8H(), char2_vec.V8H());
  }
  __ Orr(eq1.V16B(), eq1.V16B(), eq2.V16B());

  // Narrow to 64 bits.
  __ Shrn(eq1.V8B(), eq1.V8H(), 4 * char_size());
  __ Umov(x9, eq1.V1D(), 0);
  __ Cbnz(x9, &found);

  AdvanceCurrentPosition(kCharsPerVector);
  CheckPosition(check_offset, &scalar);
  __ B(&simd_loop);

  __ Bind(&found);
  CountTrailingZeros(x8, x9);
  __ Lsr(x8, x8, 2);

  __ Add(current_input_offset(), current_input_offset(), w8);
  LoadCurrentCharacterUnchecked(cp_offset, 1);
  __ B(on_match);

  __ Bind(&scalar);
}

void RegExpMacroAssemblerARM64::SkipUntilOneOfMasked(
    int cp_offset, int advance_by, unsigned both_chars, unsigned both_mask,
    int max_offset, unsigned chars1, unsigned mask1, unsigned chars2,
    unsigned mask2, Label* on_match1, Label* on_match2, Label* on_failure) {
  Label scalar_repeat;
  const bool use_simd = SkipUntilOneOfMaskedUseSimd(advance_by);
  // Number of characters loaded and width of mask/chars to check.
  // TODO(pthier): Support/optimize other variants.
  static constexpr int character_count = 4;
  DCHECK_EQ(mode(), LATIN1);  // TODO(pthier): Support 2-byte.
  if (use_simd) {
    // We load the 16 characters from the subject into 4 different vector
    // registers, each offset by 1. This is required as we want to check 4
    // contiguous characters.
    // E.g. "This is a sample subject" will be loaded as:
    // input_vec1 = "This is a sample"
    // input_vec2 = "his is a sample "
    // input_vec3 = "is is a sample s"
    // input_vec4 = "s is a sample su"
    // We then check each of these vectors against both_mask and both_chars
    // (each containing 4 characters). Whenever we find a match, we simply
    // delegate the task of finding the exact match index to the scalar version
    // (getting the correct index from vector registers is complicated and
    // slower).
    Label simd_repeat, found, scalar;
    static constexpr int kVectorSize = kQRegSize;
    const int kCharsPerVector = kVectorSize / char_size();

    // Fallback to scalar version if there are less than kCharsPerVector +
    // character_count - 1 chars left in the subject. We subtract 1 from
    // kCharsPerVector because CheckPosition assumes we are reading 1 character
    // plus max_offset. So the -1 is the character that is assumed to be
    // read by default.
    const int max_stride_offset =
        max_offset + kCharsPerVector - 1 + character_count - 1;
    CheckPosition(max_stride_offset, &scalar);

    // Load constants.
    VRegister both_chars_vec = v0;
    VRegister both_mask_vec = v1;
    VRegister chars1_vec = v2;
    VRegister mask1_vec = v3;
    VRegister chars2_vec = v4;
    VRegister mask2_vec = v5;
    VRegister combine_result_mask = v6;
    __ Movi(both_chars_vec.V4S(), both_chars);
    __ Movi(both_mask_vec.V4S(), both_mask);
    __ Movi(chars1_vec.V4S(), chars1);
    __ Movi(mask1_vec.V4S(), mask1);
    __ Movi(chars2_vec.V4S(), chars2);
    __ Movi(mask2_vec.V4S(), mask2);
    // Lookup mask to extract 1 byte from each word.
    // It doesn't matter which byte we take, as all words are either 0xFFFF or
    // 0x0000.
    const uint64_t combine_result_mask_imm = 0x1c181410'0c080400;
    __ Movi(combine_result_mask.V1D(), combine_result_mask_imm);

    Bind(&simd_repeat);

    // Load next characters into vectors.
    VRegister input_vec1 = v20;
    VRegister input_vec2 = v21;
    VRegister input_vec3 = v22;
    VRegister input_vec4 = v23;

    Register input_index = x8;
    __ Add(input_index, input_end(), Operand(current_input_offset(), SXTW));
    __ Add(input_index, input_index, cp_offset * char_size());
    __ Ldr(input_vec1.V16B(), MemOperand(input_index));
    __ Ldr(input_vec2.V16B(), MemOperand(input_index, 1));
    __ Ldr(input_vec3.V16B(), MemOperand(input_index, 2));
    __ Ldr(input_vec4.V16B(), MemOperand(input_index, 3));

    // Helper to check if any of 4 input vectors matches. I.e. computes (input &
    // mask) == characters for each input. If any input matched, |result| is set
    // to a value != 0. We don't try to compute the exact match index, as this
    // is rather expensive on ARM64. Instead we use the scalar version to find
    // the exact match index within a block.
    VRegister tmp_vec1 = v24;
    VRegister tmp_vec2 = v25;
    VRegister tmp_vec3 = v26;
    VRegister tmp_vec4 = v27;
    auto AndCheck4CharsSimd = [&](Register result, VRegister characters,
                                  VRegister mask) {
      __ And(tmp_vec1.V16B(), mask.V16B(), input_vec1.V16B());
      __ And(tmp_vec2.V16B(), mask.V16B(), input_vec2.V16B());
      __ And(tmp_vec3.V16B(), mask.V16B(), input_vec3.V16B());
      __ And(tmp_vec4.V16B(), mask.V16B(), input_vec4.V16B());

      // Compare each word (4 characters).
      // This will result in either FFFFFFFF or 00000000 for each word.
      __ Cmeq(tmp_vec1.V4S(), characters.V4S(), tmp_vec1.V4S());
      __ Cmeq(tmp_vec2.V4S(), characters.V4S(), tmp_vec2.V4S());
      __ Cmeq(tmp_vec3.V4S(), characters.V4S(), tmp_vec3.V4S());
      __ Cmeq(tmp_vec4.V4S(), characters.V4S(), tmp_vec4.V4S());

      // Combine all results into a single vector.
      __ Orr(tmp_vec1.V16B(), tmp_vec1.V16B(), tmp_vec2.V16B());
      __ Orr(tmp_vec2.V16B(), tmp_vec3.V16B(), tmp_vec4.V16B());
      // Extract 1 byte from each word in tmp_vec1 and tmp_vec2.
      VRegister combined_result = tmp_vec3;
      __ Tbl(combined_result.V8B(), tmp_vec1.V16B(), tmp_vec2.V16B(),
             combine_result_mask.V8B());

      // Move the lower 64 bits into a general purpose register.
      __ Fmov(result, combined_result.D());
    };

    Register result = ReassignRegister(input_index);
    // Check both_chars with both_mask.
    AndCheck4CharsSimd(result, both_chars_vec, both_mask_vec);
    __ Cbnz(result, &found);
    AdvanceCurrentPosition(kCharsPerVector);
    CheckPosition(max_stride_offset, &scalar);
    __ B(&simd_repeat);

    Bind(&found);
    // Check chars1 with mask1.
    AndCheck4CharsSimd(result, chars1_vec, mask1_vec);
    __ Cbnz(result, &scalar);
    // Check chars2 with mask2.
    AndCheck4CharsSimd(result, chars2_vec, mask2_vec);
    __ Cbnz(result, &scalar);

    AdvanceCurrentPosition(kCharsPerVector);
    CheckPosition(max_stride_offset, &scalar);
    __ B(&simd_repeat);

    Bind(&scalar);
  }

  // Scalar version.
  {
    Label found;
    Bind(&scalar_repeat);
    DCHECK_GE(max_offset, cp_offset + character_count - 1);
    CheckPosition(max_offset, on_failure);
    LoadCurrentCharacterUnchecked(cp_offset, character_count);
    __ And(w10, current_character(), both_mask);
    __ Cmp(w10, both_chars);
    __ B(eq, &found);
    AdvanceCurrentPosition(advance_by);
    __ B(&scalar_repeat);

    Bind(&found);
    __ And(w10, current_character(), mask1);
    __ Cmp(w10, chars1);
    __ B(eq, on_match1);
    __ And(w10, current_character(), mask2);
    __ Cmp(w10, chars2);
    __ B(eq, on_match2);
    AdvanceCurrentPosition(advance_by);
    __ B(&scalar_repeat);
  }
}

bool RegExpMacroAssemblerARM64::SkipUntilOneOfMaskedUseSimd(int advance_by) {
  // We only use SIMD instead of the scalar version if we advance by 1 byte
  // in each iteration. For higher values the scalar version performs better.
  return v8_flags.regexp_simd && advance_by * char_size() == 1;
}

bool RegExpMacroAssemblerARM64::SkipUntilOneOfMasked3UseSimd(
    const SkipUntilOneOfMasked3Args& args) {
  return v8_flags.regexp_simd && char_size() == 1;
}

void RegExpMacroAssemblerARM64::SkipUntilOneOfMasked3(
    const SkipUntilOneOfMasked3Args& args) {
  if (!SkipUntilOneOfMasked3UseSimd(args)) {
    RegExpMacroAssembler::SkipUntilOneOfMasked3(args);
    return;
  }

  DCHECK(!args.bc0_nibble_table.is_null());
  DCHECK(!args.bc0_table.is_null());

  Label scalar_fallback;

  // We need to load 4 chars at bc1 and bc4.
  static constexpr int kCharsPerLoad = 4;
  int bounds_check_offset =
      std::max(args.bc1_bounds_check_offset, args.bc4_bounds_check_offset);
  DCHECK_LE(args.bc0_cp_offset, bounds_check_offset);

  EmitSkipUntilBitInTableSimdHelper(
      args.bc0_cp_offset, args.bc0_advance_by, args.bc0_nibble_table,
      bounds_check_offset, &scalar_fallback,
      [&](Register index, Register callee_saved) {
        // SkipUntilBitInTable has matched at offset `index`. Bounds checks
        // have ensured we can safely perform the below loads without checks.
        //
        // The following inner checks are done using simple scalar code.
        Label bc4_load, continue_outer_loop, pop_and_goto_bc5_on_equal,
            pop_and_goto_bc6_on_equal;

        // The current position is temporarily advanced for this inner block.
        // If no match is found, it is reverted to the previous state before
        // returning to simd code for the next loop iteration.
        // We use free scratch registers x14 and x15 to save
        // current_input_offset and callee_saved, avoiding slow stack push/pop
        // memory operations on the mismatch path.
        __ Mov(x14, current_input_offset().X());
        __ Mov(x15, callee_saved);
        __ Add(current_input_offset(), current_input_offset(),
               Operand(index, SXTW));

        // bc1: Load.
        LoadCurrentCharacter(args.bc1_cp_offset, nullptr, false, kCharsPerLoad);

        // bc2: Check.
        CheckCharacterAfterAnd(args.bc2_characters, args.bc2_mask, &bc4_load);
        GoTo(&continue_outer_loop);

        Bind(&bc4_load);
        // bc4: Load.
        LoadCurrentCharacter(args.bc4_cp_offset, nullptr, false, kCharsPerLoad);

        // bc5, bc6, bc7.
        CheckCharacterAfterAnd(args.bc5_characters, args.bc5_mask,
                               &pop_and_goto_bc5_on_equal);
        CheckCharacterAfterAnd(args.bc6_characters, args.bc6_mask,
                               &pop_and_goto_bc6_on_equal);
        CheckNotCharacterAfterAnd(args.bc7_characters, args.bc7_mask,
                                  &continue_outer_loop);

        // Success cases:
        GoTo(args.fallthrough_jump_target);

        Bind(&pop_and_goto_bc5_on_equal);
        GoTo(args.bc5_on_equal);

        Bind(&pop_and_goto_bc6_on_equal);
        GoTo(args.bc6_on_equal);

        Bind(&continue_outer_loop);
        // Restore the previous current position before continuing.
        __ Mov(callee_saved, x15);
        __ Mov(current_input_offset().X(), x14);
      });

  Bind(&scalar_fallback);
  // TODO(jgruber): The fallback is only reached when close to the end of the
  // subject string, and simd can no longer be used. Jump directly to the scalar
  // path.
  RegExpMacroAssembler::SkipUntilOneOfMasked3(args);
}

void RegExpMacroAssemblerARM64::CheckSpecialClassRanges(
    StandardCharacterSet type, Label* on_no_match) {
  DCHECK(CanOptimizeSpecialClassRanges(type));
  // Range checks (c in min..max) are generally implemented by an unsigned
  // (c - min) <= (max - min) check
  // TODO(jgruber): No custom implementation (yet): s(UC16), S(UC16).
  switch (type) {
    case StandardCharacterSet::kWhitespace: {
      // Match space-characters.
      DCHECK_EQ(mode(), LATIN1);
      // One byte space characters are '\t'..'\r', ' ' and \u00a0.
      Label success;
      // Check for ' ' or 0x00A0.
      __ Cmp(current_character(), ' ');
      __ Ccmp(current_character(), 0x00A0, ZFlag, ne);
      __ B(eq, &success);
      // Check range 0x09..0x0D.
      __ Sub(w10, current_character(), '\t');
      CompareAndBranchOrBacktrack(w10, '\r' - '\t', hi, on_no_match);
      __ Bind(&success);
      break;
    }
    case StandardCharacterSet::kNotWhitespace:
      UNREACHABLE();
    case StandardCharacterSet::kDigit:
      // Match ASCII digits ('0'..'9').
      __ Sub(w10, current_character(), '0');
      CompareAndBranchOrBacktrack(w10, '9' - '0', hi, on_no_match);
      break;
    case StandardCharacterSet::kNotDigit:
      // Match ASCII non-digits.
      __ Sub(w10, current_character(), '0');
      CompareAndBranchOrBacktrack(w10, '9' - '0', ls, on_no_match);
      break;
    case StandardCharacterSet::kNotLineTerminator: {
      // Match non-newlines (not 0x0A('\n'), 0x0D('\r'), 0x2028 and 0x2029)
      // Here we emit the conditional branch only once at the end to make branch
      // prediction more efficient, even though we could branch out of here
      // as soon as a character matches.
      __ Cmp(current_character(), 0x0A);
      __ Ccmp(current_character(), 0x0D, ZFlag, ne);
      if (mode() == UC16) {
        __ Sub(w10, current_character(), 0x2028);
        // If the Z flag was set we clear the flags to force a branch.
        __ Ccmp(w10, 0x2029 - 0x2028, NoFlag, ne);
        // ls -> !((C==1) && (Z==0))
        BranchOrBacktrack(ls, on_no_match);
      } else {
        BranchOrBacktrack(eq, on_no_match);
      }
      break;
    }
    case StandardCharacterSet::kLineTerminator: {
      // Match newlines (0x0A('\n'), 0x0D('\r'), 0x2028 and 0x2029)
      // We have to check all 4 newline characters before emitting
      // the conditional branch.
      __ Cmp(current_character(), 0x0A);
      __ Ccmp(current_character(), 0x0D, ZFlag, ne);
      if (mode() == UC16) {
        __ Sub(w10, current_character(), 0x2028);
        // If the Z flag was set we clear the flags to force a fall-through.
        __ Ccmp(w10, 0x2029 - 0x2028, NoFlag, ne);
        // hi -> (C==1) && (Z==0)
        BranchOrBacktrack(hi, on_no_match);
      } else {
        BranchOrBacktrack(ne, on_no_match);
      }
      break;
    }
    case StandardCharacterSet::kWord: {
      if (mode() != LATIN1) {
        // Table is 256 entries, so all Latin1 characters can be tested.
        CompareAndBranchOrBacktrack(current_character(), 'z', hi, on_no_match);
      }
      ExternalReference map = ExternalReference::re_word_character_map();
      __ Mov(x10, map);
      __ Ldrb(w10, MemOperand(x10, current_character(), UXTW));
      CompareAndBranchOrBacktrack(w10, 0, eq, on_no_match);
      break;
    }
    case StandardCharacterSet::kNotWord: {
      Label done;
      if (mode() != LATIN1) {
        // Table is 256 entries, so all Latin1 characters can be tested.
        __ Cmp(current_character(), 'z');
        __ B(hi, &done);
      }
      ExternalReference map = ExternalReference::re_word_character_map();
      __ Mov(x10, map);
      __ Ldrb(w10, MemOperand(x10, current_character(), UXTW));
      CompareAndBranchOrBacktrack(w10, 0, ne, on_no_match);
      __ Bind(&done);
      break;
    }
    case StandardCharacterSet::kEverything:
      // Match any character.
      break;
  }
}

bool RegExpMacroAssemblerARM64::CanTableSwitchOnBits() { return true; }

void RegExpMacroAssemblerARM64::TableSwitchOnBits(int shift, int table_size,
                                                  Label* table) {
  DCHECK(base::bits::IsPowerOfTwo(table_size));
  const int index_bits = base::bits::WhichPowerOfTwo(table_size);
  // Extract the index window (current_character >> shift) & (table_size - 1)
  // and load the table-relative target offset the table holds for it. The
  // offsets are table-relative (target minus the table's own position, as
  // written by WriteJumpTableEntry), so the target is reconstructed by adding
  // the table's runtime address, still held in x11 from the Adr above.
  __ Ubfx(w10, current_character(), shift, index_bits);
  __ Adr(x11, table, MacroAssembler::kAdrFar);
  // Scale the index by kInt32Size (the entry size) to address the table.
  __ Ldrsw(x10, MemOperand(x11, x10, LSL, 2));
  __ Add(x10, x11, x10);
  __ Br(x10);
}

void RegExpMacroAssemblerARM64::EmitTableSwitchTable(
    Label* table, base::Vector<Label* const> targets) {
  // The table is emitted straight into the instruction stream, so keep the
  // constant and veneer pools out of the entries and align for the word loads
  // in TableSwitchOnBits. The caller guarantees the preceding code ends with
  // an unconditional control transfer and that every target is bound.
  //
  // The entries are raw offset words, not instructions. Bracket them with
  // traps so that a stray fall-through or a jump into the data (rather than
  // through the indirect dispatch) faults instead of executing the offsets
  // as code. Both traps are kept inside the pool scope so nothing is inserted
  // between them and the table.
  const int table_size_in_bytes = static_cast<int>(targets.size()) * kInt32Size;
  MacroAssembler::BlockPoolsScope no_pools(
      masm_.get(), table_size_in_bytes + 2 * kInstrSize);
  __ Brk(0);
  __ Align(kInt32Size);
  __ Bind(table);
  // WriteJumpTableEntry emits each table-relative offset and records it in the
  // jump table info, which lets the generated-code validator skip the data
  // instead of decoding it as instructions.
  const int table_pos = table->pos();
  for (Label* target : targets) {
    DCHECK(target->is_bound());
    __ WriteJumpTableEntry(target, table_pos);
  }
  __ Brk(0);
}

void RegExpMacroAssemblerARM64::Fail() {
  __ Mov(w0, FAILURE);
  __ B(&exit_label_);
}

void RegExpMacroAssemblerARM64::LoadRegExpStackPointerFromMemory(Register dst) {
  __ Ldr(dst, MemOperand(regexp_stack(), Stack::kStackPointerOffset));
}

void RegExpMacroAssemblerARM64::StoreRegExpStackPointerToMemory(Register src) {
  __ Str(src, MemOperand(regexp_stack(), Stack::kStackPointerOffset));
}

void RegExpMacroAssemblerARM64::PushRegExpBasePointer(Register stack_pointer,
                                                      Register scratch) {
  __ Ldr(scratch, MemOperand(regexp_stack(), Stack::kMemoryTopOffset));
  __ Sub(scratch, stack_pointer, scratch);
  __ Str(scratch, MemOperand(frame_pointer(), kRegExpStackBasePointerOffset));
}

void RegExpMacroAssemblerARM64::PopRegExpBasePointer(Register stack_pointer_out,
                                                     Register scratch) {
  __ Ldr(stack_pointer_out,
         MemOperand(frame_pointer(), kRegExpStackBasePointerOffset));
  __ Ldr(scratch, MemOperand(regexp_stack(), Stack::kMemoryTopOffset));
  __ Add(stack_pointer_out, stack_pointer_out, scratch);
  StoreRegExpStackPointerToMemory(stack_pointer_out);
}

DirectHandle<HeapObject> RegExpMacroAssemblerARM64::GetCode(
    DirectHandle<RegExpData> re_data, Flags flags) {
  Label return_w0;
  // Finalize code - write the entry point code now we know how many
  // registers we need.

  // Entry code:
  __ Bind(&entry_label_);

  // Arguments on entry:
  // x0:  String   input
  // x1:  int      start_offset
  // x2:  uint8_t*    input_start
  // x3:  uint8_t*    input_end
  // x4:  int*     output array
  // x5:  int      output array size
  // x6:  int      direct_call
  // x7:  Isolate* isolate
  //
  // sp[0]:  secondary link/return address used by native call

  // Tell the system that we have a stack frame.  Because the type is MANUAL, no
  // code is generated.
  FrameScope scope(masm_.get(), StackFrame::MANUAL);

  // Stack frame setup.
  // Push callee-saved registers.
  const CPURegList registers_to_retain = kCalleeSaved;
  DCHECK_EQ(registers_to_retain.Count(), kNumCalleeSavedRegisters);
  __ PushCPURegList(registers_to_retain);
  static_assert(kFrameTypeOffset == kFramePointerOffset - kSystemPointerSize);
  __ EnterFrame(StackFrame::IRREGEXP);
  // Only push the argument registers that we need.
  static_assert(kIsolateOffset ==
                kFrameTypeOffset - kPaddingAfterFrameType - kSystemPointerSize);
  static_assert(kDirectCallOffset == kIsolateOffset - kSystemPointerSize);
  static_assert(kNumOutputRegistersOffset ==
                kDirectCallOffset - kSystemPointerSize);
  static_assert(kInputStringOffset ==
                kNumOutputRegistersOffset - kSystemPointerSize);
  __ PushCPURegList(CPURegList{x0, x5, x6, x7});

  // Initialize callee-saved registers.
  __ Mov(start_offset(), w1);
  __ Mov(input_start(), x2);
  __ Mov(input_end(), x3);
  __ Mov(output_array(), x4);

  // Make sure the stack alignment will be respected.
  const int alignment = masm_->ActivationFrameAlignment();
  DCHECK_EQ(alignment % 16, 0);
  const int align_mask = (alignment / kWRegSize) - 1;

  // Make room for stack locals.
  static constexpr int kWRegPerXReg = kXRegSize / kWRegSize;
  DCHECK_EQ(kNumberOfStackLocals * kWRegPerXReg,
            ((kNumberOfStackLocals * kWRegPerXReg) + align_mask) & ~align_mask);
  __ Claim(kNumberOfStackLocals * kWRegPerXReg);

  // The body has been fully emitted, so backtrack_stack_used() is now final: it
  // is true iff some op pushed, popped, or transferred the backtrack stack
  // pointer. Patterns that never do skip the backtrack stack setup, the fail
  // label, and the teardown below.
  if (backtrack_stack_used()) {
    __ Mov(regexp_stack(),
           ExternalReference::address_of_regexp_stack_thread_local(isolate()));

    // Initialize backtrack stack pointer. It must not be clobbered from here
    // on. Note the backtrack_stackpointer is callee-saved.
    static_assert(backtrack_stackpointer() == x23);
    LoadRegExpStackPointerFromMemory(backtrack_stackpointer());

    // Store the regexp base pointer - we'll later restore it / write it to
    // memory when returning from this irregexp code object. Captured with an
    // empty stack (delta 0), before the fail label is pushed below, so the
    // teardown on exit and between global iterations restores to the same
    // point (regexp::StackScope verifies this delta is unchanged).
    PushRegExpBasePointer(backtrack_stackpointer(), x11);
  }

  // Set the number of registers we will need to allocate, that is:
  //   - (num_registers_ - kNumCachedRegisters) (W registers)
  const int num_stack_registers =
      std::max(0, num_registers_ - kNumCachedRegisters);
  const int num_wreg_to_allocate =
      (num_stack_registers + align_mask) & ~align_mask;

  // Skip the JS stack guard check for patterns whose register file fits within
  // the stack limit's guaranteed slack: allocating it then can never push the
  // stack past the point the check would catch, so the check is pure overhead
  // on every match. This is the same slack that lets optimized JS elide the
  // entry stack check for small leaf frames (see the static_assert and
  // CodeGenerator::ShouldApplyOffsetToStackCheck).
  static constexpr int kMaxRegistersWithoutStackCheck = 32;
  static_assert(kMaxRegistersWithoutStackCheck * kWRegSize <=
                kStackLimitSlackForDeoptimizationInBytes);
  if (num_registers_ > kMaxRegistersWithoutStackCheck) {
    // Check if we have space on the stack.
    Label stack_limit_hit, stack_ok;

    ExternalReference stack_limit =
        ExternalReference::address_of_jslimit(isolate());
    __ Mov(x10, stack_limit);
    __ Ldr(x10, MemOperand(x10));
    __ Subs(x10, sp, x10);
    Operand extra_space_for_variables(num_wreg_to_allocate * kWRegSize);

    // Handle it if the stack pointer is already below the stack limit.
    __ B(ls, &stack_limit_hit);

    // Check if there is room for the variable number of registers above
    // the stack limit.
    __ Cmp(x10, extra_space_for_variables);
    __ B(hs, &stack_ok);

    // Exit with OutOfMemory exception. There is not enough space on the stack
    // for our working registers.
    __ Mov(w0, EXCEPTION);
    __ B(&return_w0);

    __ Bind(&stack_limit_hit);
    // Without a backtrack stack, backtrack_stackpointer() was never
    // initialized above; storing it would corrupt the saved stack pointer
    // (regexp::StackScope verifies it is unchanged across the exec call).
    if (backtrack_stack_used()) {
      StoreRegExpStackPointerToMemory(backtrack_stackpointer());
    }
    CallCheckStackGuardState(x10, extra_space_for_variables);
    // If returned value is non-zero, we exit with the returned value as result.
    __ Cbnz(w0, &return_w0);
    if (backtrack_stack_used()) {
      LoadRegExpStackPointerFromMemory(backtrack_stackpointer());
    }

    __ Bind(&stack_ok);
  }

  // Allocate space on stack.
  __ Claim(num_wreg_to_allocate, kWRegSize);

  // Initialize success_counter and kBacktrackCountOffset with 0.
  __ Str(wzr, MemOperand(frame_pointer(), kSuccessfulCapturesOffset));
  __ Str(wzr, MemOperand(frame_pointer(), kBacktrackCountOffset));

  // Find negative length (offset of start relative to end).
  __ Sub(x10, input_start(), input_end());
  if (v8_flags.debug_code) {
    // Check that the size of the input string chars is in range.
    __ Neg(x11, x10);
    __ Cmp(x11, SeqTwoByteString::kMaxCharsSize);
    __ Check(ls, AbortReason::kInputStringTooLong);
  }
  __ Mov(current_input_offset(), w10);

  // The non-position value is used as a clearing value for the
  // capture registers, it corresponds to the position of the first character
  // minus one.
  __ Sub(string_start_minus_one(), current_input_offset(), char_size());
  __ Sub(string_start_minus_one(), string_start_minus_one(),
         Operand(start_offset(), LSL, (mode() == UC16) ? 1 : 0));
  // We can store this value twice in an X register for initializing
  // on-stack registers later.
  __ Orr(twice_non_position_value(), string_start_minus_one().X(),
         Operand(string_start_minus_one().X(), LSL, kWRegSizeInBits));

  // Initialize code pointer register. Only backtracking reads it.
  if (backtrack_stack_used()) {
    LoadCodeObject(code_pointer());
  }

  Label load_char_start_regexp;
  {
    Label start_regexp;
    // Load newline if index is at start, previous character otherwise.
    __ Cbnz(start_offset(), &load_char_start_regexp);
    __ Mov(current_character(), '\n');
    __ B(&start_regexp);

    // Global regexp restarts matching here.
    __ Bind(&load_char_start_regexp);
    // Load previous char as initial value of current character register.
    LoadCurrentCharacterUnchecked(-1, 1);
    __ Bind(&start_regexp);
  }

  // Initialize on-stack registers.
  if (num_saved_registers_ > 0) {
    ClearRegisters(0, num_saved_registers_ - 1);
  }

  if (backtrack_stack_used() && fail_label() != nullptr) {
    // Push the fail label (see set_fail_label / prologue_pushes_fail_label).
    // Global matches re-enter here per iteration, each having restored the
    // stack to base via PopRegExpBasePointer first, so it is refreshed.
    PushBacktrack(fail_label());
  }

  // Execute.
  __ B(&start_label_);

  if (backtrack_label_.is_linked()) {
    __ Bind(&backtrack_label_);
    if (backtrack_stack_used()) {
      EmitBacktrack();
    } else {
      // Nothing was pushed, so the only possible backtrack target is the fail
      // label. Fail directly instead of popping a stack that was never set
      // up. Reached e.g. by the bounds check of a single character class like
      // /[abc]/.
      Fail();
    }
  }

  if (success_label_.is_linked()) {
    Register first_capture_start = w15;

    // Save captures when successful.
    __ Bind(&success_label_);

    if (num_saved_registers_ > 0) {
      // V8 expects the output to be an int32_t array.
      Register capture_start = w12;
      Register capture_end = w13;
      Register input_length = w14;

      // Copy captures to output.

      // Get string length.
      __ Sub(x10, input_end(), input_start());
      if (v8_flags.debug_code) {
        // Check that the size of the input string chars is in range.
        __ Cmp(x10, SeqTwoByteString::kMaxCharsSize);
        __ Check(ls, AbortReason::kInputStringTooLong);
      }
      // input_start has a start_offset offset on entry. We need to include
      // it when computing the length of the whole string.
      if (mode() == UC16) {
        __ Add(input_length, start_offset(), Operand(w10, LSR, 1));
      } else {
        __ Add(input_length, start_offset(), w10);
      }

      // Copy the results to the output array from the cached registers first.
      for (int i = 0; (i < num_saved_registers_) && (i < kNumCachedRegisters);
           i += 2) {
        __ Mov(capture_start.X(), GetCachedRegister(i));
        __ Lsr(capture_end.X(), capture_start.X(), kWRegSizeInBits);
        if ((i == 0) && global_with_zero_length_check()) {
          // Keep capture start for the zero-length check later.
          // Note this only works when we have at least one cached register
          // pair (otherwise we'd never reach this branch).
          static_assert(kNumCachedRegisters > 0);
          __ Mov(first_capture_start, capture_start);
        }
        // Offsets need to be relative to the start of the string.
        if (mode() == UC16) {
          __ Add(capture_start, input_length, Operand(capture_start, ASR, 1));
          __ Add(capture_end, input_length, Operand(capture_end, ASR, 1));
        } else {
          __ Add(capture_start, input_length, capture_start);
          __ Add(capture_end, input_length, capture_end);
        }
        // The output pointer advances for a possible global match.
        __ Stp(capture_start, capture_end,
               MemOperand(output_array(), kSystemPointerSize, PostIndex));
      }

      // Only carry on if there are more than kNumCachedRegisters capture
      // registers.
      int num_registers_left_on_stack =
          num_saved_registers_ - kNumCachedRegisters;
      if (num_registers_left_on_stack > 0) {
        Register base = x10;
        // There are always an even number of capture registers. A couple of
        // registers determine one match with two offsets.
        DCHECK_EQ(0, num_registers_left_on_stack % 2);
        __ Add(base, frame_pointer(), kFirstCaptureOnStackOffset);

        // We can unroll the loop here, we should not unroll for less than 2
        // registers.
        static_assert(kNumRegistersToUnroll > 2);
        if (num_registers_left_on_stack <= kNumRegistersToUnroll) {
          for (int i = 0; i < num_registers_left_on_stack / 2; i++) {
            __ Ldp(capture_end, capture_start,
                   MemOperand(base, -kSystemPointerSize, PostIndex));
            // Offsets need to be relative to the start of the string.
            if (mode() == UC16) {
              __ Add(capture_start, input_length,
                     Operand(capture_start, ASR, 1));
              __ Add(capture_end, input_length, Operand(capture_end, ASR, 1));
            } else {
              __ Add(capture_start, input_length, capture_start);
              __ Add(capture_end, input_length, capture_end);
            }
            // The output pointer advances for a possible global match.
            __ Stp(capture_start, capture_end,
                   MemOperand(output_array(), kSystemPointerSize, PostIndex));
          }
        } else {
          Label loop;
          __ Mov(x11, num_registers_left_on_stack);

          __ Bind(&loop);
          __ Ldp(capture_end, capture_start,
                 MemOperand(base, -kSystemPointerSize, PostIndex));
          if (mode() == UC16) {
            __ Add(capture_start, input_length, Operand(capture_start, ASR, 1));
            __ Add(capture_end, input_length, Operand(capture_end, ASR, 1));
          } else {
            __ Add(capture_start, input_length, capture_start);
            __ Add(capture_end, input_length, capture_end);
          }
          // The output pointer advances for a possible global match.
          __ Stp(capture_start, capture_end,
                 MemOperand(output_array(), kSystemPointerSize, PostIndex));
          __ Sub(x11, x11, 2);
          __ Cbnz(x11, &loop);
        }
      }
    }

    if (global()) {
      Register success_counter = w0;
      Register output_size = x10;
      // Restart matching if the regular expression is flagged as global.

      // Increment success counter.
      __ Ldr(success_counter,
             MemOperand(frame_pointer(), kSuccessfulCapturesOffset));
      __ Add(success_counter, success_counter, 1);
      __ Str(success_counter,
             MemOperand(frame_pointer(), kSuccessfulCapturesOffset));

      // Capture results have been stored, so the number of remaining global
      // output registers is reduced by the number of stored captures.
      __ Ldr(output_size,
             MemOperand(frame_pointer(), kNumOutputRegistersOffset));
      __ Sub(output_size, output_size, num_saved_registers_);
      // Check whether we have enough room for another set of capture results.
      __ Cmp(output_size, num_saved_registers_);
      __ B(lt, &return_w0);

      // The output pointer is already set to the next field in the output
      // array.
      // Update output size on the frame before we restart matching.
      __ Str(output_size,
             MemOperand(frame_pointer(), kNumOutputRegistersOffset));

      if (backtrack_stack_used()) {
        // Restore the original regexp stack pointer value (effectively, pop the
        // stored base pointer).
        PopRegExpBasePointer(backtrack_stackpointer(), x11);
      }

      if (global_with_zero_length_check()) {
        // Special case for zero-length matches.
        __ Cmp(current_input_offset(), first_capture_start);
        // Not a zero-length match, restart.
        __ B(ne, &load_char_start_regexp);
        // Offset from the end is zero if we already reached the end.
        __ Cbz(current_input_offset(), &return_w0);
        // Advance current position after a zero-length match.
        Label advance;
        __ bind(&advance);
        __ Add(current_input_offset(), current_input_offset(),
               Operand((mode() == UC16) ? 2 : 1));
        if (global_unicode()) CheckNotInSurrogatePair(0, &advance);
      }

      __ B(&load_char_start_regexp);
    } else {
      __ Mov(w0, SUCCESS);
    }
  }

  if (exit_label_.is_linked()) {
    // Exit and return w0.
    __ Bind(&exit_label_);
    if (global()) {
      __ Ldr(w0, MemOperand(frame_pointer(), kSuccessfulCapturesOffset));
    }
  }

  __ Bind(&return_w0);
  if (backtrack_stack_used()) {
    // Restore the original regexp stack pointer value (effectively, pop the
    // stored base pointer).
    PopRegExpBasePointer(backtrack_stackpointer(), x11);
  }

  __ LeaveFrame(StackFrame::IRREGEXP);
  __ PopCPURegList(registers_to_retain);
  __ Ret();

  Label exit_with_exception;
  if (check_preempt_label_.is_linked()) {
    __ Bind(&check_preempt_label_);

    // Only EmitBacktrack() (which pops the backtrack stack) links this label,
    // so a linked preempt target implies the backtrack stack is live and its
    // pointer is initialized for the store/reload below.
    DCHECK(backtrack_stack_used());
    StoreRegExpStackPointerToMemory(backtrack_stackpointer());

    SaveLinkRegister();
    PushCachedRegisters();
    CallCheckStackGuardState(x10);
    // Returning from the regexp code restores the stack (sp <- fp)
    // so we don't need to drop the link register from it before exiting.
    __ Cbnz(w0, &return_w0);
    // The code may have moved.
    LoadCodeObject(code_pointer());
    // Reset the cached registers.
    PopCachedRegisters();

    LoadRegExpStackPointerFromMemory(backtrack_stackpointer());

    RestoreLinkRegister();
    __ Ret();
  }

  if (stack_overflow_label_.is_linked()) {
    __ Bind(&stack_overflow_label_);

    StoreRegExpStackPointerToMemory(backtrack_stackpointer());

    SaveLinkRegister();
    PushCachedRegisters();
    // Call GrowStack(isolate).
    static constexpr int kNumArguments = 1;
    __ Mov(x0, ExternalReference::isolate_address(isolate()));
    CallCFunctionFromIrregexpCode(ExternalReference::re_grow_stack(),
                                  kNumArguments);
    // If return nullptr, we have failed to grow the stack, and must exit with
    // a stack-overflow exception.  Returning from the regexp code restores the
    // stack (sp <- fp) so we don't need to drop the link register from it
    // before exiting.
    __ Cbz(w0, &exit_with_exception);
    // Otherwise use return value as new stack pointer.
    __ Mov(backtrack_stackpointer(), x0);
    PopCachedRegisters();
    RestoreLinkRegister();
    __ Ret();
  }

  if (exit_with_exception.is_linked()) {
    __ Bind(&exit_with_exception);
    __ Mov(w0, EXCEPTION);
    __ B(&return_w0);
  }

  if (fallback_label_.is_linked()) {
    __ Bind(&fallback_label_);
    __ Mov(w0, FALLBACK_TO_EXPERIMENTAL);
    __ B(&return_w0);
  }

  DCHECK(backtrack_fixups_.empty());

  CodeDesc code_desc;
  masm_->GetCode(isolate(), &code_desc);
  Handle<Code> code =
      Factory::CodeBuilder(isolate(), code_desc, CodeKind::REGEXP)
          .set_empty_source_position_table()
          .Build();
  LogCode(masm_->isolate(), code, re_data, flags);
  return Cast<HeapObject>(code);
}

void RegExpMacroAssemblerARM64::GoTo(Label* to) { BranchOrBacktrack(al, to); }

void RegExpMacroAssemblerARM64::IfRegisterGE(int reg, int comparand,
                                             Label* if_ge) {
  Register to_compare = GetRegister(reg, w10);
  CompareAndBranchOrBacktrack(to_compare, comparand, ge, if_ge);
}

void RegExpMacroAssemblerARM64::IfRegisterLT(int reg, int comparand,
                                             Label* if_lt) {
  Register to_compare = GetRegister(reg, w10);
  CompareAndBranchOrBacktrack(to_compare, comparand, lt, if_lt);
}

void RegExpMacroAssemblerARM64::IfRegisterEqPos(int reg, Label* if_eq) {
  Register to_compare = GetRegister(reg, w10);
  __ Cmp(to_compare, current_input_offset());
  BranchOrBacktrack(eq, if_eq);
}

RegExpMacroAssembler::IrregexpImplementation
RegExpMacroAssemblerARM64::Implementation() {
  return kARM64Implementation;
}

void RegExpMacroAssemblerARM64::PopCurrentPosition() {
  Pop(current_input_offset());
}

void RegExpMacroAssemblerARM64::PopRegister(int register_index) {
  Pop(w10);
  StoreRegister(register_index, w10);
}

void RegExpMacroAssemblerARM64::PushBacktrack(Label* label) {
  if (label->is_bound()) {
    int target = label->pos();
    __ Mov(w10, target + InstructionStream::kHeaderSize - kHeapObjectTag);
  } else {
    // Reserve a movz/movk pair for the label's offset; BindJumpTarget
    // patches it in.
    InstructionAccurateScope scope(masm_.get(), kBacktrackFixupInstructions);
    backtrack_fixups_.emplace(label, masm_->pc_offset());
    __ movz(w10, 0);
    __ movk(w10, 0, 16);
  }
  Push(w10);
  CheckStackLimit();
}

void RegExpMacroAssemblerARM64::PushCurrentPosition() {
  Push(current_input_offset());
  CheckStackLimit();
}

void RegExpMacroAssemblerARM64::PushRegister(int register_index,
                                             StackCheckFlag check_stack_limit) {
  Register to_push = GetRegister(register_index, w10);
  Push(to_push);
  if (check_stack_limit == StackCheckFlag::kCheckStackLimit) {
    CheckStackLimit();
  } else if (V8_UNLIKELY(v8_flags.slow_debug_code)) {
    AssertAboveStackLimitMinusSlack();
  }
}

void RegExpMacroAssemblerARM64::ReadCurrentPositionFromRegister(int reg) {
  RegisterState register_state = GetRegisterState(reg);
  switch (register_state) {
    case STACKED:
      __ Ldr(current_input_offset(), register_location(reg));
      break;
    case CACHED_LSW:
      __ Mov(current_input_offset(), GetCachedRegister(reg).W());
      break;
    case CACHED_MSW:
      __ Lsr(current_input_offset().X(), GetCachedRegister(reg),
             kWRegSizeInBits);
      break;
    default:
      UNREACHABLE();
  }
}

void RegExpMacroAssemblerARM64::WriteStackPointerToRegister(int reg) {
  set_backtrack_stack_used();
  __ Ldr(x10, MemOperand(regexp_stack(), Stack::kMemoryTopOffset));
  __ Sub(x10, backtrack_stackpointer(), x10);
  if (v8_flags.debug_code) {
    __ Cmp(x10, Operand(w10, SXTW));
    // The stack offset needs to fit in a W register.
    __ Check(eq, AbortReason::kOffsetOutOfRange);
  }
  StoreRegister(reg, w10);
}

void RegExpMacroAssemblerARM64::ReadStackPointerFromRegister(int reg) {
  set_backtrack_stack_used();
  Register read_from = GetRegister(reg, w10);
  __ Ldr(x11, MemOperand(regexp_stack(), Stack::kMemoryTopOffset));
  __ Add(backtrack_stackpointer(), x11, Operand(read_from, SXTW));
}

void RegExpMacroAssemblerARM64::SetCurrentPositionFromEnd(int by) {
  Label after_position;
  __ Cmp(current_input_offset(), -by * char_size());
  __ B(ge, &after_position);
  __ Mov(current_input_offset(), -by * char_size());
  // On RegExp code entry (where this operation is used), the character before
  // the current position is expected to be already loaded.
  // We have advanced the position, so it's safe to read backwards.
  LoadCurrentCharacterUnchecked(-1, 1);
  __ Bind(&after_position);
}

void RegExpMacroAssemblerARM64::SetRegister(int register_index, int to) {
  DCHECK(register_index >= num_saved_registers_);  // Reserved for positions!
  Register set_to = wzr;
  if (to != 0) {
    set_to = w10;
    __ Mov(set_to, to);
  }
  StoreRegister(register_index, set_to);
}

bool RegExpMacroAssemblerARM64::Succeed() {
  __ B(&success_label_);
  return global();
}

void RegExpMacroAssemblerARM64::WriteCurrentPositionToRegister(int reg,
                                                               int cp_offset) {
  Register position = current_input_offset();
  if (cp_offset != 0) {
    position = w10;
    __ Add(position, current_input_offset(), cp_offset * char_size());
  }
  StoreRegister(reg, position);
}

void RegExpMacroAssemblerARM64::ClearRegisters(int reg_from, int reg_to) {
  DCHECK(reg_from <= reg_to);
  int num_registers = reg_to - reg_from + 1;

  // If the first capture register is cached in a hardware register but not
  // aligned on a 64-bit one, we need to clear the first one specifically.
  if ((reg_from < kNumCachedRegisters) && ((reg_from % 2) != 0)) {
    StoreRegister(reg_from, string_start_minus_one());
    num_registers--;
    reg_from++;
  }

  // Clear cached registers in pairs as far as possible.
  while ((num_registers >= 2) && (reg_from < kNumCachedRegisters)) {
    DCHECK(GetRegisterState(reg_from) == CACHED_LSW);
    __ Mov(GetCachedRegister(reg_from), twice_non_position_value());
    reg_from += 2;
    num_registers -= 2;
  }

  if ((num_registers % 2) == 1) {
    StoreRegister(reg_from, string_start_minus_one());
    num_registers--;
    reg_from++;
  }

  if (num_registers > 0) {
    // If there are some remaining registers, they are stored on the stack.
    DCHECK_LE(kNumCachedRegisters, reg_from);
    DCHECK_EQ(num_registers % 2, 0);

    // Move down the indexes of the registers on stack to get the correct offset
    // in memory.
    reg_from -= kNumCachedRegisters;
    reg_to -= kNumCachedRegisters;
    // The loop below handles 8 registers per iteration; ensure the unroll
    // threshold is high enough that after aligning to 8 there is still work.
    static_assert(kNumRegistersToUnroll >= 8);
    // We position the base pointer to (reg_from + 1).
    int base_offset =
        kFirstRegisterOnStackOffset - kWRegSize - (kWRegSize * reg_from);
    if (num_registers > kNumRegistersToUnroll) {
      Register base = x10;
      __ Add(base, frame_pointer(), base_offset);

      // Align to a multiple of 8 with individual stores.
      while (num_registers % 8 != 0) {
        __ Str(twice_non_position_value(),
               MemOperand(base, -kSystemPointerSize, PostIndex));
        num_registers -= 2;
      }
      DCHECK_EQ(num_registers % 8, 0);
      DCHECK_GT(num_registers, 0);

      Label loop;
      __ Mov(x11, num_registers);
      __ Bind(&loop);
      __ Stp(twice_non_position_value(), twice_non_position_value(),
             MemOperand(base, -kSystemPointerSize));
      __ Stp(twice_non_position_value(), twice_non_position_value(),
             MemOperand(base, -3 * kSystemPointerSize));
      __ Sub(base, base, 4 * kSystemPointerSize);
      __ Sub(x11, x11, 8);
      __ Cbnz(x11, &loop);
    } else {
      // Unroll with Stp where possible, Str for the tail.
      while (num_registers >= 4) {
        __ Stp(twice_non_position_value(), twice_non_position_value(),
               MemOperand(frame_pointer(), base_offset - kSystemPointerSize));
        base_offset -= 2 * kSystemPointerSize;
        num_registers -= 4;
      }
      if (num_registers > 0) {
        DCHECK_EQ(num_registers, 2);
        __ Str(twice_non_position_value(),
               MemOperand(frame_pointer(), base_offset));
      }
    }
  }
}

// Helper function for reading a value out of a stack frame.
template <typename T>
static T& frame_entry(Address re_frame, int frame_offset) {
  return *reinterpret_cast<T*>(re_frame + frame_offset);
}


template <typename T>
static T* frame_entry_address(Address re_frame, int frame_offset) {
  return reinterpret_cast<T*>(re_frame + frame_offset);
}

int RegExpMacroAssemblerARM64::CheckStackGuardState(
    Address* return_address, Address raw_code, Address re_frame,
    int start_index, const uint8_t** input_start, const uint8_t** input_end,
    uintptr_t extra_space) {
  Tagged<InstructionStream> re_code = SbxCast<InstructionStream>(
      TrustedCast<TrustedObject>(Tagged<Object>(raw_code)));
  return NativeRegExpMacroAssembler::CheckStackGuardState(
      frame_entry<Isolate*>(re_frame, kIsolateOffset), start_index,
      static_cast<RegExp::CallOrigin>(
          frame_entry<int>(re_frame, kDirectCallOffset)),
      return_address, re_code,
      frame_entry_address<Address>(re_frame, kInputStringOffset), input_start,
      input_end, extra_space);
}

void RegExpMacroAssemblerARM64::CheckPosition(int cp_offset,
                                              Label* on_outside_input) {
  if (cp_offset >= 0) {
    CompareAndBranchOrBacktrack(current_input_offset(),
                                -cp_offset * char_size(), ge, on_outside_input);
  } else {
    __ Add(w12, current_input_offset(), Operand(cp_offset * char_size()));
    __ Cmp(w12, string_start_minus_one());
    BranchOrBacktrack(le, on_outside_input);
  }
}

// Private methods:

void RegExpMacroAssemblerARM64::CallCheckStackGuardState(Register scratch,
                                                         Operand extra_space) {
  DCHECK(!isolate()->IsGeneratingEmbeddedBuiltins());
  DCHECK(!masm_->options().isolate_independent_code);

  // Allocate space on the stack to store the return address. The
  // CheckStackGuardState C++ function will override it if the code
  // moved. Allocate extra space for 2 arguments passed by pointers.
  // AAPCS64 requires the stack to be 16 byte aligned.
  int alignment = masm_->ActivationFrameAlignment();
  DCHECK_EQ(alignment % 16, 0);
  int align_mask = (alignment / kXRegSize) - 1;
  int xreg_to_claim = (3 + align_mask) & ~align_mask;

  __ Claim(xreg_to_claim);

  __ Mov(x6, extra_space);
  // CheckStackGuardState needs the end and start addresses of the input string.
  __ Poke(input_end(), 2 * kSystemPointerSize);
  __ Add(x5, sp, 2 * kSystemPointerSize);
  __ Poke(input_start(), kSystemPointerSize);
  __ Add(x4, sp, kSystemPointerSize);

  __ Mov(w3, start_offset());
  // RegExp code frame pointer.
  __ Mov(x2, frame_pointer());
  // InstructionStream of self.
  LoadCodeObject(x1);

  // We need to pass a pointer to the return address as first argument.
  // DirectCEntry will place the return address on the stack before calling so
  // the stack pointer will point to it.
  __ Mov(x0, sp);

  DCHECK_EQ(scratch, x10);
  ExternalReference check_stack_guard_state =
      ExternalReference::re_check_stack_guard_state();
  __ Mov(scratch, check_stack_guard_state);

  __ CallBuiltin(Builtin::kDirectCEntry);

  // The input string may have been moved in memory, we need to reload it.
  __ Peek(input_start(), kSystemPointerSize);
  __ Peek(input_end(), 2 * kSystemPointerSize);

  __ Drop(xreg_to_claim);
}

void RegExpMacroAssemblerARM64::BranchOrBacktrack(Condition condition,
                                                  Label* to) {
  if (condition == al) {  // Unconditional.
    if (to == nullptr) {
      Backtrack();
      return;
    }
    __ B(to);
    return;
  }
  if (to == nullptr) {
    to = &backtrack_label_;
  }
  __ B(condition, to);
}

void RegExpMacroAssemblerARM64::CompareAndBranchOrBacktrack(Register reg,
                                                            int immediate,
                                                            Condition condition,
                                                            Label* to) {
  DCHECK_NE(condition, al);
  if (to == nullptr) {
    to = &backtrack_label_;
  }
  __ CompareAndBranch(reg, immediate, condition, to);
}

void RegExpMacroAssemblerARM64::TestBitAndBranchOrBacktrack(Register reg,
                                                            int bit,
                                                            bool jump_if_set,
                                                            Label* to) {
  if (to == nullptr) {
    to = &backtrack_label_;
  }
  if (jump_if_set) {
    __ Tbnz(reg, bit, to);
  } else {
    __ Tbz(reg, bit, to);
  }
}

void RegExpMacroAssemblerARM64::CountTrailingZeros(Register dst, Register src) {
  if (CpuFeatures::IsSupported(CSSC)) {
    CpuFeatureScope scope(masm_.get(), CSSC);
    __ Ctz(dst, src);
  } else {
    // Reverse the bit order and count leading zeroes.
    __ Rbit(dst, src);
    __ Clz(dst, dst);
  }
}

void RegExpMacroAssemblerARM64::CallCFunctionFromIrregexpCode(
    ExternalReference function, int num_arguments) {
  // Irregexp code must not set fast_c_call_caller_fp and fast_c_call_caller_pc
  // since
  //
  // 1. it may itself have been called using CallCFunction and nested calls are
  //    unsupported, and
  // 2. it may itself have been called directly from C where the frame pointer
  //    might not be set (-fomit-frame-pointer), and thus frame iteration would
  //    fail.
  //
  // See also: crbug.com/v8/12670#c17.
  __ CallCFunction(function, num_arguments, SetIsolateDataSlots::kNo);
}

void RegExpMacroAssemblerARM64::CheckPreemption() {
  // Check for preemption.
  ExternalReference stack_limit =
      ExternalReference::address_of_jslimit(isolate());
  __ Mov(x10, stack_limit);
  __ Ldr(x10, MemOperand(x10));
  __ Cmp(sp, x10);
  CallIf(&check_preempt_label_, ls);
}

void RegExpMacroAssemblerARM64::CheckStackLimit() {
  DCHECK(backtrack_stack_used());
  __ Ldr(x10, MemOperand(regexp_stack(), Stack::kLimitOffset));
  __ Cmp(backtrack_stackpointer(), x10);
  CallIf(&stack_overflow_label_, ls);
}

void RegExpMacroAssemblerARM64::AssertAboveStackLimitMinusSlack() {
  DCHECK(backtrack_stack_used());
  DCHECK(v8_flags.slow_debug_code);
  Label no_stack_overflow;
  ASM_CODE_COMMENT_STRING(masm_.get(), "AssertAboveStackLimitMinusSlack");
  __ Ldr(x10, MemOperand(regexp_stack(), Stack::kLimitOffset));
  __ Sub(x10, x10, Stack::kStackLimitSlackSize);
  __ Cmp(backtrack_stackpointer(), x10);
  __ B(hi, &no_stack_overflow);
  __ DebugBreak();
  __ bind(&no_stack_overflow);
}

void RegExpMacroAssemblerARM64::Push(Register source) {
  DCHECK(source.Is32Bits());
  DCHECK_NE(source, backtrack_stackpointer());
  set_backtrack_stack_used();
  __ Str(source,
         MemOperand(backtrack_stackpointer(),
                    -static_cast<int>(kWRegSize),
                    PreIndex));
}

void RegExpMacroAssemblerARM64::Pop(Register target) {
  DCHECK(target.Is32Bits());
  DCHECK_NE(target, backtrack_stackpointer());
  set_backtrack_stack_used();
  __ Ldr(target,
         MemOperand(backtrack_stackpointer(), kWRegSize, PostIndex));
}

Register RegExpMacroAssemblerARM64::GetCachedRegister(int register_index) {
  DCHECK_GT(kNumCachedRegisters, register_index);
  return Register::Create(register_index / 2, kXRegSizeInBits);
}

Register RegExpMacroAssemblerARM64::GetRegister(int register_index,
                                                Register maybe_result) {
  DCHECK(maybe_result.Is32Bits());
  DCHECK_LE(0, register_index);
  if (num_registers_ <= register_index) {
    num_registers_ = register_index + 1;
  }
  Register result = NoReg;
  RegisterState register_state = GetRegisterState(register_index);
  switch (register_state) {
    case STACKED:
      __ Ldr(maybe_result, register_location(register_index));
      result = maybe_result;
      break;
    case CACHED_LSW:
      result = GetCachedRegister(register_index).W();
      break;
    case CACHED_MSW:
      __ Lsr(maybe_result.X(), GetCachedRegister(register_index),
             kWRegSizeInBits);
      result = maybe_result;
      break;
    default:
      UNREACHABLE();
  }
  DCHECK(result.Is32Bits());
  return result;
}

void RegExpMacroAssemblerARM64::StoreRegister(int register_index,
                                              Register source) {
  DCHECK(source.Is32Bits());
  DCHECK_LE(0, register_index);
  if (num_registers_ <= register_index) {
    num_registers_ = register_index + 1;
  }

  RegisterState register_state = GetRegisterState(register_index);
  switch (register_state) {
    case STACKED:
      __ Str(source, register_location(register_index));
      break;
    case CACHED_LSW: {
      Register cached_register = GetCachedRegister(register_index);
      if (source != cached_register.W()) {
        __ Bfi(cached_register, source.X(), 0, kWRegSizeInBits);
      }
      break;
    }
    case CACHED_MSW: {
      Register cached_register = GetCachedRegister(register_index);
      __ Bfi(cached_register, source.X(), kWRegSizeInBits, kWRegSizeInBits);
      break;
    }
    default:
      UNREACHABLE();
  }
}

void RegExpMacroAssemblerARM64::CallIf(Label* to, Condition condition) {
  Label skip_call;
  if (condition != al) __ B(&skip_call, NegateCondition(condition));
  __ Call(to);
  __ Bind(&skip_call);
}

void RegExpMacroAssemblerARM64::RestoreLinkRegister() {
  // TODO(v8:10026): Remove when we stop compacting for code objects that are
  // active on the call stack.
  DCHECK(backtrack_stack_used());
  __ Pop<MacroAssembler::kAuthLR>(padreg, lr);
  __ Add(lr, lr, code_pointer());
}

void RegExpMacroAssemblerARM64::SaveLinkRegister() {
  DCHECK(backtrack_stack_used());
  __ Sub(lr, lr, code_pointer());
  __ Push<MacroAssembler::kSignLR>(lr, padreg);
}

void RegExpMacroAssemblerARM64::LoadCodeObject(Register dst) {
  // The InstructionStream header directly precedes the instructions.
  int offset =
      -(masm_->pc_offset() + InstructionStream::kHeaderSize - kHeapObjectTag);
  if (Instruction::IsValidPCRelOffset(offset)) {
    __ adr(dst, offset);
  } else {
    int min_adr_offset = -(1 << (Instruction::ImmPCRelRangeBitwidth - 1));
    __ adr(dst, min_adr_offset);
    __ Add(dst, dst, offset - min_adr_offset);
  }
}

MemOperand RegExpMacroAssemblerARM64::register_location(int register_index) {
  DCHECK(register_index < (1<<30));
  DCHECK_LE(kNumCachedRegisters, register_index);
  if (num_registers_ <= register_index) {
    num_registers_ = register_index + 1;
  }
  register_index -= kNumCachedRegisters;
  int offset = kFirstRegisterOnStackOffset - register_index * kWRegSize;
  return MemOperand(frame_pointer(), offset);
}

MemOperand RegExpMacroAssemblerARM64::capture_location(int register_index,
                                                       Register scratch) {
  DCHECK(register_index < (1<<30));
  DCHECK(register_index < num_saved_registers_);
  DCHECK_LE(kNumCachedRegisters, register_index);
  DCHECK_EQ(register_index % 2, 0);
  register_index -= kNumCachedRegisters;
  int offset = kFirstCaptureOnStackOffset - register_index * kWRegSize;
  // capture_location is used with Stp instructions to load/store 2 registers.
  // The immediate field in the encoding is limited to 7 bits (signed).
  if (is_int7(offset)) {
    return MemOperand(frame_pointer(), offset);
  } else {
    __ Add(scratch, frame_pointer(), offset);
    return MemOperand(scratch);
  }
}

void RegExpMacroAssemblerARM64::LoadCurrentCharacterUnchecked(int cp_offset,
                                                              int characters) {
  Register offset = current_input_offset();

  // The ldr, str, ldrh, strh instructions can do unaligned accesses, if the CPU
  // and the operating system running on the target allow it.
  // If unaligned load/stores are not supported then this function must only
  // be used to load a single character at a time.

  // ARMv8 supports unaligned accesses but V8 or the kernel can decide to
  // disable it.
  // TODO(pielan): See whether or not we should disable unaligned accesses.
  if (!CanReadUnaligned()) {
    DCHECK_EQ(1, characters);
  }

  if (cp_offset != 0) {
    if (v8_flags.debug_code) {
      __ Mov(x10, cp_offset * char_size());
      __ Add(x10, x10, Operand(current_input_offset(), SXTW));
      __ Cmp(x10, Operand(w10, SXTW));
      // The offset needs to fit in a W register.
      __ Check(eq, AbortReason::kOffsetOutOfRange);
    } else {
      __ Add(w10, current_input_offset(), cp_offset * char_size());
    }
    offset = w10;
  }

  if (mode() == LATIN1) {
    if (characters == 4) {
      __ Ldr(current_character(), MemOperand(input_end(), offset, SXTW));
    } else if (characters == 2) {
      __ Ldrh(current_character(), MemOperand(input_end(), offset, SXTW));
    } else {
      DCHECK_EQ(1, characters);
      __ Ldrb(current_character(), MemOperand(input_end(), offset, SXTW));
    }
  } else {
    DCHECK(mode() == UC16);
    if (characters == 2) {
      __ Ldr(current_character(), MemOperand(input_end(), offset, SXTW));
    } else {
      DCHECK_EQ(1, characters);
      __ Ldrh(current_character(), MemOperand(input_end(), offset, SXTW));
    }
  }
}

}  // namespace regexp
}  // namespace internal
}  // namespace v8

#undef __

#endif  // V8_TARGET_ARCH_ARM64
