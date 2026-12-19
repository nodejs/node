// Copyright 2025 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/d8/hardware-watchpoints.h"

#include "src/d8/d8.h"
#include "src/d8/memory-access-information.h"

#ifdef V8_ENABLE_HARDWARE_WATCHPOINT_SUPPORT

#include <sys/mman.h>
#undef MAP_TYPE  // Conflicts with MAP_TYPE in Torque-generated instance-types.h
#include <linux/elf.h>
#include <pthread.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/uio.h>
#include <sys/user.h>
#include <sys/wait.h>

#include <atomic>
#include <iterator>
#include <vector>

#include "src/api/api-inl.h"
#include "src/base/platform/yield-processor.h"
#include "src/diagnostics/disasm.h"
#include "src/execution/isolate.h"
#include "src/heap/heap-layout-inl.h"
#include "src/objects/js-objects-inl.h"
#include "src/sandbox/testing.h"
#include "src/utils/utils.h"

namespace v8 {

namespace {

// The hardware provides four watchpoints, set via the DR0 to DR3 registers.
static constexpr int kNumWatchpoints = 4;

struct WatchpointInfo {
  uintptr_t address = 0;
  // TODO(clemensb): Add length of the field (and pass that to DR7).
  // TODO(clemensb): Add information about how to manipulate read values.
};

struct HardwareWatchpointSupport {
  // Controls whether tracing output should be printed.
  bool tracing_enabled = false;
  // The PID of the d8 process; only used in the debugger process.
  int d8_pid = -1;

  // Initialized based on `v8_flags.random_seed`, used for random manipulation
  // of read values.
  base::RandomNumberGenerator rng{0};

  // Keep objects alive as long as they have a watchpoint. Used by the `d8`
  // process.
  std::vector<v8::Global<v8::Value>> kept_alive;

  // This part is allocated in shared space and used to communicate between the
  // two processes ("d8" and "debugger").
  struct SharedPart {
    // Written by the "d8" process to update watchpoints; read by the "debugger"
    // process which also resets `has_changed_watchpoints`.
    std::atomic<bool> has_changed_watchpoints{false};
    WatchpointInfo watchpoints[kNumWatchpoints];

    // Written by the "d8" process to signal the "debugger" process that it
    // should ignore any hit watchpoints for a while (e.g. while the d8 process
    // executes "trusted" code such as `object->Size()`).
    std::atomic<bool> ignore_watchpoints{false};

    // For coordinating initial setup between the two processes.
    std::atomic<int> initialization_step{0};
  }* shared = nullptr;
} g_support;

thread_local bool is_main_thread = false;

// Print trace output if `--trace-in-sandbox-manipulation-via-watchpoints` was
// specified.
// Note that the processes cannot really be debugged via gdb because they use
// the same kernel API that gdb would use (ptrace). Hence we need a lot of
// tracing to debug non-working watchpoints.
#define TRACE(...) \
  if (g_support.tracing_enabled) i::PrintF(__VA_ARGS__);

// RAII class to signal the debugger process to ignore watchpoint hits.
// This is not reentrant.
class IgnoreWatchpointsScope {
 public:
  V8_NODISCARD IgnoreWatchpointsScope() {
    DCHECK(
        !g_support.shared->ignore_watchpoints.load(std::memory_order_relaxed));
    g_support.shared->ignore_watchpoints.store(true, std::memory_order_relaxed);
  }
  ~IgnoreWatchpointsScope() {
    DCHECK(
        g_support.shared->ignore_watchpoints.load(std::memory_order_relaxed));
    g_support.shared->ignore_watchpoints.store(false,
                                               std::memory_order_relaxed);
  }
};

void SetNewWatchpoints() {
  WatchpointInfo* watchpoints = g_support.shared->watchpoints;
  static_assert(kNumWatchpoints == 4);
  TRACE("[debugger] Updating watchpoints to 0x%lx / 0x%lx / 0x%lx / 0x%lx\n",
        watchpoints[0].address, watchpoints[1].address, watchpoints[2].address,
        watchpoints[3].address);

  for (int i = 0; i < kNumWatchpoints; ++i) {
    // Write DR0-DR3 (watchpoint registers).
    CHECK_EQ(0, ptrace(PTRACE_POKEUSER, g_support.d8_pid,
                       offsetof(struct user, u_debugreg[i]),
                       watchpoints[i].address));
  }

  // Write DR7 (control register).
  uint64_t dr7 = 0;
  for (int i = 0; i < kNumWatchpoints; ++i) {
    if (!watchpoints[i].address) continue;  // watchpoint unused / disabled.
    dr7 |= 0x1 << (2 * i) |                 // Li=1 (activate watchpoint in DRi)
           (0b11 << (16 + 4 * i)) |         // RWi=r/w (0x11)
           (0b11 << (18 + 4 * i));          // LENi=4 (0x11) (cover 4 bytes)
  }
  CHECK_EQ(0, ptrace(PTRACE_POKEUSER, g_support.d8_pid,
                     offsetof(struct user, u_debugreg[7]), dr7));
}

uint64_t MutateValue(uint64_t val, int width) {
  // TODO(clemensb): Add API for specifying how to manipulate the value.
  // TODO(clemensb): Look into strategies used by AFL:
  // https://lcamtuf.blogspot.com/2014/08/binary-fuzzing-strategies-what-works.html.
  // TODO(clemensb): Unify with strategies used by Samuel's trap-based fuzzer
  // (https://crbug.com/361277236).
  uint64_t new_value = val;
  int bit_width = width * 8;
  switch (g_support.rng.NextInt(4)) {
    case 0:
      new_value += 10;
      break;
    case 1:
      new_value -= 10;
      break;
    case 2:
      // Random bit flip within the accessed width.
      new_value ^= uint64_t{1} << g_support.rng.NextInt(bit_width);
      break;
    case 3:
      new_value = g_support.rng.NextInt64();
      break;
  }
  uint64_t mask =
      (bit_width == 64) ? ~uint64_t{0} : ((uint64_t{1} << bit_width) - 1);
  return (val & ~mask) | (new_value & mask);
}

void MutateRegister(reg_value_type* reg_ptr,
                    const MemoryAccessInformation& access_info) {
  uint64_t read_value = static_cast<uint64_t>(*reg_ptr);
  // This function only handles general-purpose registers, which are at most 8
  // bytes on x64. Wider vector registers are handled in a separate code path.
  CHECK_LE(access_info.access_width, 8);

  uint64_t mutated_val = MutateValue(read_value, access_info.access_width);

  int bit_width = access_info.access_width * 8;
  uint64_t mask =
      (bit_width == 64) ? ~uint64_t{0} : ((uint64_t{1} << bit_width) - 1);
  uint64_t mutated_bits = mutated_val & mask;
  uint64_t new_value = mutated_val;

  if (access_info.extension == MemoryAccessInformation::kSignExtend) {
    // Sign-extend the source value up to the destination register width, then
    // zero the bits above it: a movsx into a 32-bit register (movsxbl/movsxwl)
    // sign-extends within 32 bits and zero-extends the upper half.
    int dest_bit_width = access_info.dest_width * 8;
    uint64_t dest_mask = (dest_bit_width == 64)
                             ? ~uint64_t{0}
                             : ((uint64_t{1} << dest_bit_width) - 1);
    uint64_t sign_bit = uint64_t{1} << (bit_width - 1);
    if ((mutated_bits & sign_bit) != 0) {
      mutated_bits |= (~mask & dest_mask);
    }
    new_value = mutated_bits & dest_mask;
  } else if (access_info.extension == MemoryAccessInformation::kZeroExtend) {
    new_value = mutated_bits;
  }

  TRACE("[debugger] Changing value in result register from %" PRIu64 "/%" PRIx64
        " to %" PRIu64 "/%" PRIx64 ".\n",
        read_value, read_value, new_value, new_value);
  *reg_ptr = static_cast<reg_value_type>(new_value);
}

void MutateRepMovsDestination(struct user_regs_struct& regs,
                              const MemoryAccessInformation& access_info) {
  // rep movs copied a value of size `access_info.access_width` from `[rsi]` to
  // `[rdi]`. Because watchpoints are traps, the iteration has already
  // completed. The registers rsi, rdi and rcx have been updated: rsi and rdi
  // have been incremented (or decremented) by `access_info.access_width`.
  // Therefore, the destination address of the completed write is:
  // - regs.rdi - access_info.access_width (if DF is clear, i.e., incrementing)
  // - regs.rdi + access_info.access_width (if DF is set, i.e., decrementing)

  bool df = (regs.eflags & (1 << 10)) != 0;
  uint64_t dest_addr = df ? (regs.rdi + access_info.access_width)
                          : (regs.rdi - access_info.access_width);

  // Align dest_addr to 8 bytes (sizeof(long)) for ptrace read-modify-write.
  uintptr_t aligned_addr = dest_addr & ~7;
  size_t offset = dest_addr & 7;
  bool cross_boundary = (offset + access_info.access_width) > 8;

  uint64_t data[2] = {0, 0};
  errno = 0;
  data[0] = ptrace(PTRACE_PEEKTEXT, g_support.d8_pid, aligned_addr, 0);
  CHECK_EQ(0, errno);
  if (cross_boundary) {
    errno = 0;
    data[1] = ptrace(PTRACE_PEEKTEXT, g_support.d8_pid, aligned_addr + 8, 0);
    CHECK_EQ(0, errno);
  }

  // Extract the bytes that we actually want to mutate.
  uint64_t original_val = 0;
  memcpy(&original_val, reinterpret_cast<char*>(data) + offset,
         access_info.access_width);

  // Mutate/fuzz the original_val using the shared MutateValue helper.
  uint64_t mutated_val = MutateValue(original_val, access_info.access_width);

  // Write the mutated bytes back into the 64-bit word(s).
  memcpy(reinterpret_cast<char*>(data) + offset, &mutated_val,
         access_info.access_width);

  CHECK_EQ(0, ptrace(PTRACE_POKETEXT, g_support.d8_pid, aligned_addr, data[0]));
  if (cross_boundary) {
    CHECK_EQ(0, ptrace(PTRACE_POKETEXT, g_support.d8_pid, aligned_addr + 8,
                       data[1]));
  }
  TRACE(
      "[debugger] Mutated rep movs destination memory at 0x%lx (width %d) from "
      "0x%lx to 0x%lx\n",
      dest_addr, access_info.access_width, original_val, mutated_val);
}

void DisassemblePreviousInstruction(struct user_regs_struct& regs,
                                    base::Vector<char> buffer) {
  // Set up the disassembler, ignore unknown / illegal bytes (we might start
  // decoding in the middle of an instruction).
  disasm::NameConverter disasm_name_converter;
  disasm::Disassembler disasm{
      disasm_name_converter,
      disasm::Disassembler::kContinueOnUnimplementedOpcode};

  // Read bytes around `rip`. Include the range [-16, 15], but align to whole
  // words.
  uint8_t bytes_around_rip[40];             // Five whole words.
  size_t rip_offset = 16 + (regs.rip & 7);  // Somewhere in [16, 23].
  for (size_t offset = 0; offset < std::size(bytes_around_rip);
       offset += i::kSystemPointerSize) {
    errno = 0;
    uint64_t data = ptrace(PTRACE_PEEKTEXT, g_support.d8_pid,
                           regs.rip - rip_offset + offset, 0);
    CHECK_EQ(0, errno);

    static_assert(sizeof(data) == i::kSystemPointerSize);
    memcpy(bytes_around_rip + offset, &data, i::kSystemPointerSize);
  }

  if (g_support.tracing_enabled) {
    constexpr size_t kHexDumpSize = sizeof(bytes_around_rip) * 3 + 1;
    char hex_dump[kHexDumpSize];
    int outp = 0;
    for (uint8_t b : bytes_around_rip) {
      CHECK_EQ(3,
               snprintf(hex_dump + outp, sizeof(hex_dump) - outp, " %02x", b));
      outp += 3;
    }
    TRACE("[debugger] Bytes around rip (offset %zu):%s\n", rip_offset,
          hex_dump);
  }

  // Watchpoints on repeating string instructions ('rep/repne') are
  // reported as traps, but the saved RIP points to the repeating
  // instruction itself to allow resumption.
  // Although a watchpoint on an immediately preceding memory
  // instruction would also leave RIP pointing here, in practice
  // (e.g. glibc memcpy) 'rep' is always preceded by non-memory setup/
  // alignment instructions (lea, sub, and, etc.). Thus, RIP pointing
  // to 'rep' is guaranteed to be a trigger by the 'rep' itself.
  // Check if RIP points to a repeating string instruction.
  uint8_t prefix = bytes_around_rip[rip_offset];
  uint8_t opcode = bytes_around_rip[rip_offset + 1];
  if ((prefix == 0xf3 || prefix == 0xf2) &&
      ((opcode >= 0xa4 && opcode <= 0xa7) ||
       (opcode >= 0xaa && opcode <= 0xaf))) {
    disasm.InstructionDecode(buffer, bytes_around_rip + rip_offset);
    TRACE("[debugger] Executed instruction (repeating string) was: %s\n",
          buffer.data());
    return;
  }

  // Try disassembling at increasing offsets. Eventually this should synchronize
  // with the instruction stream and find the instruction ending at `rip`.
  for (size_t start_offset = 0; start_offset < rip_offset; ++start_offset) {
    disasm.clear_hit_unimplemented_opcode();
    size_t offset = start_offset;
    while (offset < rip_offset && !disasm.hit_unimplemented_opcode()) {
      offset += disasm.InstructionDecode(buffer, bytes_around_rip + offset);
    }
    if (offset > rip_offset || disasm.hit_unimplemented_opcode()) continue;
    // Found the instruction!
    // The format is of the form: "4d637607     REX.W movsxlq r14,[r14+0x7]"
    TRACE("[debugger] Executed instruction was: %s\n", buffer.data());
    return;
  }

  FATAL("Failed to disassemble instruction before 0x%" PRIx64,
        static_cast<uint64_t>(regs.rip));
}

char* SkipToInstruction(char* disas) {
  while (isxdigit(*disas)) ++disas;
  // Skip over spaces.
  while (*disas == ' ') ++disas;
  // Skip over prefixes.
  while (true) {
    if (memcmp(disas, "REX.W ", 6) == 0) {
      disas += 6;
    } else if (memcmp(disas, "lock ", 5) == 0) {
      disas += 5;
    } else {
      break;
    }
  }
  return disas;
}

MemoryAccessInformation GetMemoryAccessInformationFromPreviousInstruction(
    struct user_regs_struct& regs) {
  // Buffer for disassembled instruction.
  char buffer[64];
  DisassemblePreviousInstruction(regs, base::VectorOf(buffer));
  char* insn_pos = SkipToInstruction(buffer);
  return ParseMemoryAccessInformationFromInstruction(insn_pos, regs);
}

void MutateReadValue(struct user_regs_struct& regs,
                     const MemoryAccessInformation& access_info) {
  DCHECK_EQ(MemoryAccessInformation::kRead, access_info.kind);

  const bool is_xmm = access_info.xmm_reg_index >= 0;
  const bool is_k_reg = access_info.k_reg_index >= 0;

  if (is_xmm || is_k_reg) {
    // Floating point and mask register values are much less interesting to
    // mutate, but for completeness we support mutating them as well. They are
    // part of the extended state (AVX/YMM/AVX-512). We use the newer
    // PTRACE_GETREGSET API to support both. Newer CPUs like Intel Sapphire
    // Rapids (or Emerald Rapids) with AMX enabled require more than 8KB for the
    // XSAVE state. AMX matrix tile registers (TMM0-TMM7) alone add 8KB of
    // state. For such CPUs, `cpuid leaf 0xD` currently reports a required size
    // of 11008 bytes. We allocate a 16KB buffer to provide some headroom for
    // future extensions. If future CPUs require even more space, this buffer
    // size can be increased accordingly.
    alignas(64) uint8_t xsave_buffer[16384];
    struct iovec iov;
    iov.iov_base = xsave_buffer;
    iov.iov_len = sizeof(xsave_buffer);

    int cpu_info[4];
    // CPUID leaf 0xD, sub-leaf 0 returns the maximum size (in bytes) required
    // by the XSAVE state for all currently enabled features in the XCR0
    // register. The size is returned in the EBX register (cpu_info[1]).
    __asm__ volatile("cpuid \n\t"
                     : "=a"(cpu_info[0]), "=b"(cpu_info[1]), "=c"(cpu_info[2]),
                       "=d"(cpu_info[3])
                     : "a"(0xD), "c"(0));
    size_t required_size = static_cast<size_t>(cpu_info[1]);
    CHECK_GE(sizeof(xsave_buffer), required_size);

    CHECK_EQ(0, ptrace(PTRACE_GETREGSET, g_support.d8_pid,
                       reinterpret_cast<void*>(NT_X86_XSTATE), &iov));

    uint64_t* target_val_ptr = nullptr;

    if (is_xmm) {
      static constexpr size_t kXmmRegistersOffset =
          offsetof(struct user_fpregs_struct, xmm_space);
      size_t reg_offset = access_info.xmm_reg_index * i::kSimd128Size;
      // Note: We currently only mutate the lower 64 bits of the YMM/XMM
      // register. This is sufficient to trigger a value change that can be
      // detected in JavaScript, but does not provide full 256-bit mutation.
      // TODO(clemensb): Mutate all bits and respect access_info.access_width.
      target_val_ptr = reinterpret_cast<uint64_t*>(
          xsave_buffer + kXmmRegistersOffset + reg_offset);
    } else {
      DCHECK(is_k_reg);
      // CPUID leaf 0xD, sub-leaf 5 returns the size and offset of the AVX-512
      // opmask state component. Offset is returned in EBX (cpu_info[1]).
      __asm__ volatile("cpuid \n\t"
                       : "=a"(cpu_info[0]), "=b"(cpu_info[1]),
                         "=c"(cpu_info[2]), "=d"(cpu_info[3])
                       : "a"(0xD), "c"(5));
      size_t k_registers_offset = static_cast<size_t>(cpu_info[1]);
      CHECK_NE(0, k_registers_offset);
      target_val_ptr = reinterpret_cast<uint64_t*>(
          xsave_buffer + k_registers_offset + access_info.k_reg_index * 8);
    }

    uint64_t read_value_u64 = *target_val_ptr;
    uint64_t new_value;

    if (is_xmm) {
      double read_value_double = base::bit_cast<double>(read_value_u64);
      double new_value_double;
      // TODO(clemensb): Same TODOs as below apply here.
      // TODO(clemensb): In particular we could / should generate special values
      // like different NaNs, denormals, +/-0, +/- inf.
      switch (g_support.rng.NextInt(4)) {
        case 0:
          new_value_double = read_value_double + 10.;
          new_value = base::bit_cast<uint64_t>(new_value_double);
          break;
        case 1:
          new_value_double = read_value_double - 10.;
          new_value = base::bit_cast<uint64_t>(new_value_double);
          break;
        case 2:
          // Random bit flip.
          new_value =
              read_value_u64 ^ (uint64_t{1} << g_support.rng.NextInt(64));
          new_value_double = base::bit_cast<double>(new_value);
          break;
        case 3:
          new_value = g_support.rng.NextInt64();
          new_value_double = base::bit_cast<double>(new_value);
          break;
      }
      TRACE(
          "[debugger] Changing value in result register from "
          "%" PRIu64 "/%" PRIx64 "/%.16g to %" PRIu64 "/%" PRIx64 "/%.16g.\n",
          read_value_u64, read_value_u64, read_value_double, new_value,
          new_value, new_value_double);
    } else {
      // Basic mutation: Flip a random bit in the lower 16 bits of the mask.
      new_value = read_value_u64 ^ (uint64_t{1} << g_support.rng.NextInt(16));
      TRACE(
          "[debugger] Changing value in mask register k%d from "
          "%" PRIu64 "/%" PRIx64 " to %" PRIu64 "/%" PRIx64 ".\n",
          access_info.k_reg_index, read_value_u64, read_value_u64, new_value,
          new_value);
    }

    *target_val_ptr = new_value;

    CHECK_EQ(0, ptrace(PTRACE_SETREGSET, g_support.d8_pid,
                       reinterpret_cast<void*>(NT_X86_XSTATE), &iov));
    return;
  }

  CHECK_NOT_NULL(access_info.result_reg);
  MutateRegister(access_info.result_reg, access_info);

  CHECK_EQ(0, ptrace(PTRACE_SETREGS, g_support.d8_pid, /* unused addr = */ 0,
                     &regs));
}

void MutateFlagsAfterCmp(struct user_regs_struct& regs) {
  reg_value_type old_flags = regs.eflags;

  // Define the specific bitmasks for the EFLAGS register
  constexpr uint32_t CF = 1 << 0;
  constexpr uint32_t PF = 1 << 2;
  constexpr uint32_t ZF = 1 << 6;
  constexpr uint32_t SF = 1 << 7;
  constexpr uint32_t OF = 1 << 11;

  // The 13 possible flag combinations generated by a 'cmp' instruction.
  constexpr std::array<uint32_t, 13> kValidCmpStates = {
      // Equal; PF set (even parity) because all bits are 0.
      ZF | PF,

      // Unsigned >=, Signed >, No Overflow
      0,   // odd parity
      PF,  // even parity

      // Unsigned >, Signed <, No Overflow
      SF,       // odd parity
      SF | PF,  // even parity

      // Unsigned >, Signed <, Overflowed into Positive
      OF,       // odd parity
      OF | PF,  // even parity

      // Unsigned <, Signed >, No Overflow
      CF,       // odd parity
      CF | PF,  // even parity

      // Unsigned <, Signed <, No Overflow
      CF | SF,       // odd parity
      CF | SF | PF,  // even parity

      // Unsigned <, Signed >, Overflowed into Negative
      CF | OF | SF,      // odd parity
      CF | OF | SF | PF  // even parity
  };

  constexpr reg_value_type kClearFlagsMask = ~(CF | PF | ZF | SF | OF);
  reg_value_type new_flags =
      (old_flags & kClearFlagsMask) |
      kValidCmpStates[g_support.rng.NextInt(kValidCmpStates.size())];

  TRACE(
      "[debugger] Changing EFLAGS from CF=%d PF=%d, ZF=%d, SF=%d, OF=%d to "
      "CF=%d PF=%d, ZF=%d, SF=%d, OF=%d.\n",
      (old_flags & CF) ? 1 : 0, (old_flags & PF) ? 1 : 0,
      (old_flags & ZF) ? 1 : 0, (old_flags & SF) ? 1 : 0,
      (old_flags & OF) ? 1 : 0, (new_flags & CF) ? 1 : 0,
      (new_flags & PF) ? 1 : 0, (new_flags & ZF) ? 1 : 0,
      (new_flags & SF) ? 1 : 0, (new_flags & OF) ? 1 : 0);

  regs.eflags = new_flags;
  CHECK_EQ(0, ptrace(PTRACE_SETREGS, g_support.d8_pid, /* unused addr = */ 0,
                     &regs));
}

void MutateCmpxchgOutcome(struct user_regs_struct& regs,
                          const MemoryAccessInformation& access_info) {
  // `cmpxchg` is an atomic compare-and-swap instruction.
  // - If [mem] == rax: ZF = 1, [mem] = src.
  // - If [mem] != rax: ZF = 0, rax = [mem].

  // We can fuzz the outcome of this instruction by simulating that it had the
  // opposite result of what actually happened, or by mutating the returned
  // register on failure while keeping the failure outcome.

  constexpr uint32_t kZF = 1 << 6;
  bool success = (regs.eflags & kZF) != 0;

  // We randomly choose one of the following:
  // - Do nothing (treat as a write or an unmodified atomic operation).
  // - Simulate the opposite outcome.
  // - On failure (ZF=0), keep ZF=0 but mutate rax.
  int strategy = g_support.rng.NextInt(3);
  if (strategy == 0) {
    TRACE("[debugger] cmpxchg: No mutation (hardware reported %s).\n",
          success ? "success" : "failure");
    return;
  }

  if (success) {
    // Hardware reported success (ZF=1), so the memory was updated.
    // We simulate a failure by flipping ZF to 0 and mutating `rax`.
    // In a real failure, `rax` would have been loaded with the current memory
    // value. By mutating it, we simulate that a different value was read.
    TRACE("[debugger] cmpxchg: Simulating failure (was success).\n");
    regs.eflags &= ~kZF;
    MutateRegister(&regs.rax, access_info);
  } else {
    if (strategy == 1) {
      // Hardware reported failure (ZF=0), so `rax` was loaded with the current
      // memory value.
      // We simulate a success by flipping ZF to 1.
      // This simulates that the comparison succeeded even though the memory
      // contained a different value.
      // Note that the memory was not actually updated by the hardware, and the
      // original `rax` value (the one we compared against) is lost because the
      // hardware already overrode it with the value from memory.
      // This can lead to unexpected crashes or failures in the calling code.
      // If this ever happens we have to revisit this mutation strategy.
      TRACE("[debugger] cmpxchg: Simulating success (was failure).\n");
      regs.eflags |= kZF;
    } else {
      // Hardware reported failure (ZF=0), so `rax` was loaded with the current
      // memory value.
      // We keep ZF=0 (failure) but mutate `rax`.
      // This simulates that the comparison failed and loaded a
      // mutated/corrupted value into `rax` from memory.
      TRACE("[debugger] cmpxchg: Mutating rax on failure (keeping ZF=0).\n");
      MutateRegister(&regs.rax, access_info);
    }
  }

  CHECK_EQ(0, ptrace(PTRACE_SETREGS, g_support.d8_pid, /* unused addr = */ 0,
                     &regs));
}

// Executed in the "debugger" process: Check if a watchpoint was hit and handle
// it.
// Return true if a watchpoint was hit, false otherwise.
bool HandleWatchpoint(struct user_regs_struct& regs) {
  errno = 0;
  uint64_t dr6 = ptrace(PTRACE_PEEKUSER, g_support.d8_pid,
                        offsetof(struct user, u_debugreg[6]), 0);
  CHECK_EQ(0, errno);
  // Check if a watchpoint was hit. Return false if not.
  // Note that more than one watchpoint may be hit for instructions that access
  // more than 4 bytes of memory (e.g. `movaps`).
  if ((dr6 & 0xf) == 0) return false;

  // Reset first four bits (B0-B3) in DR6.
  CHECK_EQ(0, ptrace(PTRACE_POKEUSER, g_support.d8_pid,
                     offsetof(struct user, u_debugreg[6]), dr6 & ~0xf));

  if (g_support.shared->ignore_watchpoints.load(std::memory_order_relaxed)) {
    TRACE("[debugger] Ignoring watchpoint as ignore_watchpoints is set.\n");
    return true;
  }

  // Disassemble the instruction that read the value (the instruction which ends
  // at the current RIP).
  MemoryAccessInformation access_info =
      GetMemoryAccessInformationFromPreviousInstruction(regs);
  switch (access_info.kind) {
    case MemoryAccessInformation::kRead:
      MutateReadValue(regs, access_info);
      break;

    case MemoryAccessInformation::kWrite:
      TRACE("[debugger] Ignoring write.\n");
      break;

    case MemoryAccessInformation::kRepMovs:
      MutateRepMovsDestination(regs, access_info);
      break;

    case MemoryAccessInformation::kCmp:
      MutateFlagsAfterCmp(regs);
      break;

    case MemoryAccessInformation::kCmpxchg:
      MutateCmpxchgOutcome(regs, access_info);
      break;
  }

  return true;
}

// This implements the main logic of the debugger; it waits until the `d8`
// process stops, then reacts by
// - stopping itself in case `d8` exited regularly or via a crash,
// - setting a new hardware watchpoint if requested, or
// - reacting to a hit watchpoint.
// Returns what's expected to happen next.
struct HowToContinueAfterWatchpoint {
  bool stop_debugger = false;
  int signal = 0;
};
HowToContinueAfterWatchpoint WaitForD8ToStopThenReact() {
  TRACE("[debugger] waiting for d8 to stop.\n");
  int status;
  waitpid(g_support.d8_pid, &status, 0);

  // Exactly one of `WIFSIGNALED`, `WIFEXITED`, and `WIFSTOPPED` is true.

  if (WIFSIGNALED(status)) {
    // Process terminated by unhandled signal.
    TRACE("[debugger] d8 crashed/killed by signal %d (%s).\n", WTERMSIG(status),
          strsignal(WTERMSIG(status)));
    return {.stop_debugger = true};
  }

  if (WIFEXITED(status)) {
    // Process terminated normally.
    TRACE("[debugger] d8 exited with status %d.\n", WEXITSTATUS(status));
    return {.stop_debugger = true};
  }

  // Process paused.
  CHECK(WIFSTOPPED(status));
  int signal = WSTOPSIG(status);

  struct user_regs_struct regs;
  CHECK_EQ(0, ptrace(PTRACE_GETREGS, g_support.d8_pid, /* unused addr = */ 0,
                     &regs));
  TRACE("[debugger] d8 stopped at 0x%" PRIx64 " (sig %d, %s).\n",
        static_cast<uint64_t>(regs.rip), signal, strsignal(signal));

  switch (signal) {
    case SIGSTOP:
      // D8 requested an update on watchpoints -> execute them.
      CHECK(g_support.shared->has_changed_watchpoints.exchange(false));
      SetNewWatchpoints();
      return {};

    case SIGTRAP: {
      // Check if a watchpoint has been hit; if so, handle it and return.
      if (HandleWatchpoint(regs)) return {};

      // Check if the process killed itself via 'int3'.
      char buffer[64];
      DisassemblePreviousInstruction(regs, base::VectorOf(buffer));
      char* insn_pos = SkipToInstruction(buffer);
      if (memcmp(insn_pos, "int3", 4) == 0) {
        TRACE("[debugger] d8 executed an int3 instruction\n");
        return {.signal = signal};
      }
    }
      [[fallthrough]];

    case SIGSEGV:
    case SIGABRT:
    case SIGILL:
      TRACE("[debugger] d8 crashed (%s)\n", strsignal(signal));
      return {.signal = signal};

    // All other signals are just forwarded to d8 unchanged.
    default:
      return {.signal = signal};
  }
}

bool IsWatchedObject(i::Tagged<i::HeapObject> object) {
  // Only the main thread can register watched objects, and fast JSArray backing
  // stores are isolate-local. Skip reading the unsynchronized `kept_alive`
  // vector on non-main threads (e.g. Worker or `--isolate` threads).
  if (!is_main_thread) return false;
  for (const v8::Global<v8::Value>& handle : g_support.kept_alive) {
    if (*Utils::OpenPersistent(handle) == object) return true;
  }
  return false;
}

}  // namespace

void SetupForHardwareWatchpoints(bool enable_tracing) {
  static std::atomic<bool> already_setup = false;
  CHECK(already_setup.exchange(true, std::memory_order_relaxed) == false);

  g_support.tracing_enabled = enable_tracing;

  // Set up shared memory for communication between the two processes.
  void* shared_mem =
      mmap(nullptr, sizeof(HardwareWatchpointSupport), PROT_READ | PROT_WRITE,
           MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (shared_mem == MAP_FAILED) {
    FATAL("mmap failed: %s", strerror(errno));
  }
  g_support.shared = new (shared_mem) HardwareWatchpointSupport::SharedPart();

  // Initialize the global RNG based on `--random-seed` or a randomly chosen
  // seed.
  g_support.rng.SetSeed(i::v8_flags.random_seed
                            ? i::v8_flags.random_seed
                            : base::RandomNumberGenerator{}.initial_seed());

  // Now fork the process; the parent will be the regular d8 process, the child
  // is the "debugger" which attaches to the parent via ptrace.
  pid_t d8_pid = getpid();
  pid_t debugger_pid = fork();
  if (debugger_pid == -1) {
    FATAL("fork failed: %s", strerror(errno));
  }

  if (debugger_pid != 0) {
    TRACE("[d8] I am the parent (d8) process!\n");

    // Allow the child (debugger) to ptrace me.
    if (prctl(PR_SET_PTRACER, debugger_pid, 0, 0, 0) == -1) {
      FATAL("PR_SET_PTRACER failed: %s", strerror(errno));
    }

    TRACE("[d8] signalling to debugger that they have permission to ptrace.\n");
    g_support.shared->initialization_step.store(1);

    TRACE("[d8] waiting for debugger to attach.\n");
    while (g_support.shared->initialization_step.load() != 2) {
      YIELD_PROCESSOR;
    }
    TRACE("[d8] debugger is attached; continuing d8 execution.\n");
    is_main_thread = true;
    // Register once before any worker or `--isolate` threads exist so
    // `SandboxTesting::is_watched_object_callback_` is never mutated
    // concurrently.
    i::SandboxTesting::SetIsWatchedObjectCallback(&IsWatchedObject);
    // Continue standard d8 execution.
    return;
  }

  TRACE("[debugger] I am the child (debugger) process!\n");
  g_support.d8_pid = d8_pid;

  // Dump the RNG seed for reproduction.
  TRACE("[debugger] RNG seed: %" PRIi64 "\n", g_support.rng.initial_seed());

  TRACE("[debugger] waiting for d8 process to signal readyness for attach.\n");
  while (g_support.shared->initialization_step.load() != 1) {
    YIELD_PROCESSOR;
  }

  TRACE("[debugger] attaching to d8 process.\n");
  if (ptrace(PTRACE_ATTACH, d8_pid, 0, 0) == -1) {
    FATAL("PTRACE_ATTACH failed: %s", strerror(errno));
  }

  TRACE("[debugger] waiting for d8 process to stop.\n");

  int status;
  waitpid(d8_pid, &status, 0);

  TRACE("[debugger] d8 stopped with status %d.\n", status);
  CHECK(WIFSTOPPED(status));

  // Kill the tracee (d8) if the tracer (debugger) is killed.
  TRACE("[debugger] setting ptrace options.\n");
  if (ptrace(PTRACE_SETOPTIONS, d8_pid, 0, PTRACE_O_EXITKILL) == -1) {
    FATAL("PTRACE_SETOPTIONS failed: %s", strerror(errno));
  }
  // Signal to d8 that it can start executing the actual JS code.
  g_support.shared->initialization_step.store(2);

  // Continuing d8 is the initial action.
  HowToContinueAfterWatchpoint how_to_continue = {};
  while (!how_to_continue.stop_debugger) {
    if (how_to_continue.signal) {
      TRACE("[debugger] continuing d8 with signal %d (%s)\n",
            how_to_continue.signal, strsignal(how_to_continue.signal));
    } else {
      TRACE("[debugger] continuing d8\n");
    }

    if (ptrace(PTRACE_CONT, d8_pid, nullptr, how_to_continue.signal) == -1) {
      FATAL("PTRACE_CONT failed: %s", strerror(errno));
    }

    how_to_continue = WaitForD8ToStopThenReact();
  }

  base::OS::ExitProcess(0);
  UNREACHABLE();
}

// Called from d8 to reset all watchpoints (e.g. after script execution or on
// exit).
void ResetAllHardwareWatchpoints() {
  if (!is_main_thread) return;

  WatchpointInfo* watchpoints = g_support.shared->watchpoints;
  bool has_hardware_watchpoint = false;
  for (int i = 0; i < kNumWatchpoints; ++i) {
    has_hardware_watchpoint |= watchpoints[i].address != 0;
  }
  if (!has_hardware_watchpoint) {
    TRACE("[d8] no hardware watchpoints to reset.\n");
    return;
  }

  TRACE("[d8] resetting all hardware watchpoints.\n");
  for (int i = 0; i < kNumWatchpoints; ++i) watchpoints[i].address = 0;
  g_support.kept_alive.clear();
  CHECK(!g_support.shared->has_changed_watchpoints.exchange(true));
  // Signal the debugger process; this pauses execution until that process
  // continues us.
  raise(SIGSTOP);
  TRACE("[d8] continuing execution.\n");
}

namespace {
void ThrowTypeError(v8::Isolate* isolate, std::string_view message) {
  isolate->ThrowException(v8::Exception::TypeError(
      v8::String::NewFromUtf8(isolate, message.data(), NewStringType::kNormal,
                              static_cast<int>(message.size()))
          .ToLocalChecked()));
}

bool ValidateWatchedObject(v8::Isolate* isolate, v8::Local<v8::Value> value,
                           i::DirectHandle<i::HeapObject>* out_object) {
  if (!i::TryCast(Utils::OpenDirectHandle(*value), out_object)) {
    ThrowTypeError(isolate, "First argument must be an object");
    return false;
  }
  if (i::HeapLayout::InReadOnlySpace(**out_object)) {
    ThrowTypeError(isolate, "First argument must not be a read-only object");
    return false;
  }
  bool is_free_space_or_filler;
  {
    IgnoreWatchpointsScope ignore_watchpoints;
    is_free_space_or_filler = i::IsFreeSpaceOrFiller(**out_object);
  }
  if (is_free_space_or_filler) {
    ThrowTypeError(isolate,
                   "First argument must not be a free-space or filler object");
    return false;
  }
  return true;
}
}  // namespace

void SetHardwareWatchpointCallback(
    const v8::FunctionCallbackInfo<v8::Value>& info) {
  Isolate* isolate = info.GetIsolate();
  if (!is_main_thread) {
    ThrowTypeError(isolate,
                   "Hardware watchpoints are only supported on the main "
                   "thread");
    return;
  }
  Local<v8::Context> context = isolate->GetCurrentContext();

  if (info.Length() < 2) {
    ThrowTypeError(isolate, "Pass two arguments: object and offset");
    return;
  }

  i::DirectHandle<i::HeapObject> object;
  if (!ValidateWatchedObject(isolate, info[0], &object)) {
    return;
  }

  int32_t offset = 0;
  std::optional<SafeUtf8Value> field_name;
  if (!info[1]->IsInt32() || !info[1]->Int32Value(context).To(&offset)) {
    field_name.emplace(isolate, info[1]);
    if (!*field_name) return;

    // String conversion may execute user JavaScript, which can left-trim the
    // object (and clear the handle slot on GC) or modify its map.
    if (!ValidateWatchedObject(isolate, info[0], &object)) {
      return;
    }
  }

  i::Isolate* i_isolate = reinterpret_cast<i::Isolate*>(isolate);
  int num_gcs = 0;
  while (i::HeapLayout::InYoungGeneration(*object)) {
    CHECK_LE(++num_gcs, 2);  // Should be promoted in <= 2 GCs.
    TRACE("[d8] Running minor GC to promote object to old space\n");
    {
      IgnoreWatchpointsScope ignore_watchpoints;
      i_isolate->heap()->PreciseCollectAllGarbage(
          i::GCFlag::kForced, i::GarbageCollectionReason::kRuntime);
    }
    // GC may shortcut strings (e.g. a ThinString to a read-only string) or
    // update the handle slot.
    if (!ValidateWatchedObject(isolate, info[0], &object)) {
      return;
    }
  }

  if (field_name.has_value()) {
    i::InstanceType instance_type;
    {
      IgnoreWatchpointsScope ignore_watchpoints;
      instance_type = object->map()->instance_type();
    }
    if (std::optional<int> offset_from_name = i::SandboxTesting::GetFieldOffset(
            isolate, instance_type, field_name->as_view())) {
      offset = offset_from_name.value();
    } else {
      DCHECK(isolate->HasPendingException());
      return;
    }
  }

  int object_size;
  {
    IgnoreWatchpointsScope ignore_watchpoints;
    object_size = object->Size();
  }
  DCHECK_EQ(0, object_size % i::kTaggedSize);
  if (offset < 0 || offset >= object_size) {
    std::ostringstream error;
    error << "Second argument (offset=" << offset << ") is "
          << "out of bounds of the given object of size " << object_size;
    ThrowTypeError(isolate, error.view());
    return;
  }
  if ((offset % i::kTaggedSize) != 0) {
    std::ostringstream error;
    error << "Second argument (offset=" << offset << ") is "
          << "not tagged-size-aligned";
    ThrowTypeError(isolate, error.view());
    return;
  }

  i::Address watch_addr = object->address() + offset;
  DCHECK_EQ(0, watch_addr % i::kTaggedSize);

  int watchpoint_idx = 0;
  while (uintptr_t address =
             g_support.shared->watchpoints[watchpoint_idx].address) {
    if (address == watch_addr) {
      TRACE("[d8] Ignoring duplicate watchpoint for addr 0x%lx\n", watch_addr);
      return;
    }
    if (++watchpoint_idx == kNumWatchpoints) {
      FATAL("Maximum number of watchpoints (%d) exceeded", kNumWatchpoints);
    }
  }
  g_support.shared->watchpoints[watchpoint_idx].address = watch_addr;

  // Keep the object alive, using the original `info[0]` Local handle.
  g_support.kept_alive.emplace_back(isolate, info[0]);

  uint32_t current_content = *reinterpret_cast<uint32_t*>(watch_addr);
  TRACE(
      "[d8] sending watch request (#%d/%d) for addr 0x%lx (current content: "
      "%u/0x%x)\n",
      watchpoint_idx, kNumWatchpoints, watch_addr, current_content,
      current_content);
  CHECK(!g_support.shared->has_changed_watchpoints.exchange(true));
  // Signal the debugger process; this pauses execution until that process
  // continues us.
  raise(SIGSTOP);
  TRACE("[d8] continuing execution.\n");
}

}  // namespace v8

#endif  // V8_ENABLE_HARDWARE_WATCHPOINT_SUPPORT
