// Copyright 2026 The Abseil Authors
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     https://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "absl/base/internal/cpu_detect.h"  // IWYU pragma: keep

#if defined(ABSL_INTERNAL_CPU_DETECT_X86)

#include <cstdint>
#include <cstring>

#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <cpuid.h>
#endif
#if defined(__APPLE__)
#include <sys/sysctl.h>

#include <cstddef>
#endif

#include "absl/base/config.h"
#if defined(__APPLE__)
#include "absl/base/internal/cpu_detect_internal.h"
#include "absl/base/internal/errno_saver.h"
#endif

namespace absl {
ABSL_NAMESPACE_BEGIN
namespace base_internal {
namespace {

// Issues CPUID with the given leaf (eax) and subleaf (ecx).
// https://learn.microsoft.com/en-us/cpp/intrinsics/cpuid-cpuidex
void Cpuid(uint32_t leaf, uint32_t subleaf, uint32_t* eax, uint32_t* ebx,
           uint32_t* ecx, uint32_t* edx) noexcept {
#if defined(_MSC_VER)
  int info[4];
  __cpuidex(info, static_cast<int>(leaf), static_cast<int>(subleaf));
  *eax = static_cast<uint32_t>(info[0]);
  *ebx = static_cast<uint32_t>(info[1]);
  *ecx = static_cast<uint32_t>(info[2]);
  *edx = static_cast<uint32_t>(info[3]);
#else
  __cpuid_count(leaf, subleaf, *eax, *ebx, *ecx, *edx);
#endif
}

#if defined(__APPLE__)
bool SysctlBool(const char* name) noexcept {
  const ErrnoSaver errno_saver;
  int value = 0;
  size_t size = sizeof(value);
  return sysctlbyname(name, &value, &size, nullptr, 0) == 0 &&
         size == sizeof(value) && value != 0;
}

bool DarwinAvx512KernelSafe() noexcept {
  const ErrnoSaver errno_saver;
  char release[64];
  size_t size = sizeof(release);
  if (sysctlbyname("kern.osrelease", release, &size, nullptr, 0) != 0 ||
      size == 0) {
    return false;
  }
  release[size < sizeof(release) ? size : sizeof(release) - 1] = '\0';
  // XNU kernels prior to 21.3.0 (macOS 12.2) fail to preserve AVX-512 opmask
  // (k0-k7) and upper ZMM state across signal return.
  return cpu_detect_internal::DarwinKernelVersionAtLeast(release, 21, 3);
}
#endif

// Reads extended control register 0 (XCR0). The caller must verify via CPUID
// that the CPU and OS support OSXSAVE before calling this function.
uint64_t ReadXcr0() noexcept {
#if defined(_MSC_VER)
  return _xgetbv(0);
#elif defined(__GNUC__) || defined(__clang__)
  uint32_t eax = 0;
  uint32_t edx = 0;
  // Use the raw opcode for xgetbv (0F 01 D0) so this compiles without -mxsave
  // and on assemblers that do not recognize the xgetbv mnemonic.
  // NOLINTNEXTLINE
  __asm__ volatile(".byte 0x0f, 0x01, 0xd0" : "=a"(eax), "=d"(edx) : "c"(0));
  return (static_cast<uint64_t>(edx) << 32) | eax;
#else
  return 0;
#endif
}

// Decodes Intel CPUID leaf 1 (eax = 1, ecx = 0) into a CpuType.
// See Intel 64 and IA-32 Architectures Software Developer's Manual
// Volume 2A: Instruction Set Reference, A-M CPUID:
// https://www.intel.com/content/www/us/en/architecture-and-technology/64-ia-32-architectures-software-developer-vol-2a-manual.html
CpuType DetectIntelCpuType(uint32_t eax, uint32_t ebx) noexcept {
  // No brand ID (ebx[7:0] == 0), so parse CPU family/model.
  if ((ebx & 0xffU) != 0) return CpuType::kUnknown;

  // Response in eax bits as follows:
  // 0-3 (stepping id),
  // 4-7 (model number),
  // 8-11 (family code),
  // 12-13 (processor type),
  // 16-19 (extended model),
  // 20-27 (extended family).
  const uint32_t stepping = eax & 0x0fU;
  const uint32_t base_model = (eax >> 4) & 0x0fU;
  const uint32_t base_family = (eax >> 8) & 0x0fU;
  const uint32_t ext_model = (eax >> 16) & 0x0fU;
  const uint32_t ext_family = (eax >> 20) & 0xffU;

  // Process the extended family and model info if necessary.
  const uint32_t family =
      (base_family == 0x0fU) ? (base_family + ext_family) : base_family;
  const uint32_t model = (base_family == 0x0fU || base_family == 0x06U)
                             ? (base_model + (ext_model << 4))
                             : base_model;
  switch (family) {
    case 0x06U:  // Most PentiumIII processors are in this category.
      switch (model) {
        case 0x2c:  // Westmere: Gulftown
          return CpuType::kIntelWestmere;
        case 0x2d:  // Sandybridge
          return CpuType::kIntelSandybridge;
        case 0x3e:  // Ivybridge
          return CpuType::kIntelIvybridge;
        case 0x3c:  // Haswell (client)
        case 0x3f:  // Haswell
          return CpuType::kIntelHaswell;
        case 0x4f:  // Broadwell
        case 0x56:  // BroadwellDE
          return CpuType::kIntelBroadwell;
        case 0x55:  // Skylake Xeon (stepping < 5) / Cascade Lake Xeon (>= 5)
          return stepping < 5 ? CpuType::kIntelSkylakeXeon
                              : CpuType::kIntelCascadelakeXeon;
        case 0x5e:  // Skylake (client)
          return CpuType::kIntelSkylake;
        case 0x6a:  // Ice Lake
          return CpuType::kIntelIcelake;
        case 0x8f:  // Sapphire Rapids
          return CpuType::kIntelSapphirerapids;
        case 0xad:  // Granite Rapids
          return CpuType::kIntelGraniterapids;
        case 0xcf:  // Emerald Rapids
          return CpuType::kIntelEmeraldrapids;
        default:
          return CpuType::kUnknown;
      }
    case 0x13U:
      // Model 0x01: Diamond Rapids.
      return model == 0x01 ? CpuType::kIntelDiamondrapids : CpuType::kUnknown;
    default:
      return CpuType::kUnknown;
  }
}

// Decodes AMD CPUID leaf 1 (eax = 1, ecx = 0) into a CpuType.
CpuType DetectAmdCpuType(uint32_t eax) noexcept {
  // Response in eax bits as follows:
  // 0-3 (stepping id),
  // 4-7 (model number),
  // 8-11 (family code),
  // 12-13 (processor type),
  // 16-19 (extended model),
  // 20-27 (extended family).
  uint32_t model = (eax >> 4) & 0x0fU;
  uint32_t family = (eax >> 8) & 0x0fU;
  const uint32_t ext_model = (eax >> 16) & 0x0fU;
  const uint32_t ext_family = (eax >> 20) & 0xffU;
  if (family == 0x0fU) {
    family += ext_family;
    model += (ext_model << 4);
  }
  switch (family) {
    case 0x17:
      switch (model) {
        case 0x00:  // Stepping Ax
        case 0x01:  // Stepping Bx
          return CpuType::kAmdNaples;
        case 0x30:  // Stepping Ax
        case 0x31:  // Stepping Bx
          return CpuType::kAmdRome;
        default:
          return CpuType::kUnknown;
      }
    case 0x19:
      switch (model) {
        case 0x00:  // Stepping Ax
        case 0x01:  // Stepping B0
          return CpuType::kAmdMilan;
        case 0x10:  // Stepping A0
        case 0x11:  // Stepping B0
          return CpuType::kAmdGenoa;
        case 0x44:  // Stepping A0
          return CpuType::kAmdRyzenV3000;
        case 0xa0:  // Stepping A0
          return CpuType::kAmdSiena;
        default:
          return CpuType::kUnknown;
      }
    case 0x1a:
      if (model >= 0x50 && model <= 0x5f) return CpuType::kAmdVenice;
      return model == 0x02 ? CpuType::kAmdTurin : CpuType::kUnknown;
    default:
      return CpuType::kUnknown;
  }
}

// Returns how many hardware contexts per CPU exist via CPUID leaf 0xb.
// Note: AMD CPUs prior to Zen 2 (Rome, 2019) do not support CPUID leaf 0xb.
// We intentionally avoid falling back to leaf 1 ebx[23:16] because it reports
// total logical processors per package (not threads per core), which risks
// false positives on older multi-core non-SMT chips. Pre-Zen 2 AMD safely
// defaults to 1.
int DetectNumContextsPerCpu(uint32_t max_leaf, uint32_t leaf1_edx) noexcept {
  if (max_leaf < 0xbU || (leaf1_edx & (1U << 28)) == 0) return 1;
  for (uint32_t subleaf = 0; subleaf < 4; ++subleaf) {
    uint32_t eax = 0;
    uint32_t ebx = 0;
    uint32_t ecx = 0;
    uint32_t edx = 0;
    Cpuid(0xbU, subleaf, &eax, &ebx, &ecx, &edx);
    const uint32_t level_type = (ecx >> 8) & 0xffU;
    if (level_type == 0) break;
    if (level_type == 1) {
      const int num_threads = static_cast<int>(ebx & 0xffffU);
      if (num_threads >= 1) return num_threads;
    }
  }
  return 1;
}

// Query CPUID and XCR0 directly instead of using __builtin_cpu_supports(),
// which pulls in a static initializer (__cpu_indicator_init) from the
// compiler runtime.
CpuFeatures DetectCpuFeatures() noexcept {
  CpuFeatures f;
#if !defined(_MSC_VER) && (defined(__i386__) || defined(__i386))
  // Guard against pre-CPUID 32-bit x86 processors via EFLAGS.ID.
  if (__get_cpuid_max(0, nullptr) < 1) return f;
#endif
  // Get the highest supported leaf and vendor string (CPUID with eax = 0).
  uint32_t eax = 0;
  uint32_t ebx = 0;
  uint32_t ecx = 0;
  uint32_t edx = 0;
  Cpuid(0, 0, &eax, &ebx, &ecx, &edx);
  const uint32_t max_leaf = eax;
  if (max_leaf < 1) return f;
  char vendor[12];
  std::memcpy(vendor, &ebx, 4);
  std::memcpy(vendor + 4, &edx, 4);
  std::memcpy(vendor + 8, &ecx, 4);
  const bool is_intel = std::memcmp(vendor, "GenuineIntel", 12) == 0;
  const bool is_amd = std::memcmp(vendor, "AuthenticAMD", 12) == 0;

  Cpuid(1, 0, &eax, &ebx, &ecx, &edx);
  if (is_intel) {
    f.type = DetectIntelCpuType(eax, ebx);
  } else if (is_amd) {
    f.type = DetectAmdCpuType(eax);
  }
  f.num_contexts_per_cpu = DetectNumContextsPerCpu(max_leaf, edx);

  f.has_ssse3 = (ecx & (1U << 9)) != 0;
  f.has_aes = (ecx & (1U << 25)) != 0;

  const bool osxsave = (ecx & (1U << 27)) != 0;
  const bool avx_bit = (ecx & (1U << 28)) != 0;
  bool ymm_ok = false;
  bool zmm_ok = false;
  if (osxsave && avx_bit) {
    const uint64_t xcr0 = ReadXcr0();
    // Check that the OS saves both XMM (bit 1) and YMM (bit 2) state
    // (XCR0[2:1]).
    ymm_ok = (xcr0 & 0x6U) == 0x6U;
    if (ymm_ok) {
#if defined(__APPLE__)
      // On Darwin, XNU enables ZMM state lazily on first AVX-512 instruction
      // (leaving XCR0[7:5] clear prior to use), and kernels prior to 21.3.0
      // (macOS 12.2) fail to preserve opmask (k0-k7) and upper ZMM state
      // across signal return.
      zmm_ok = DarwinAvx512KernelSafe() &&
               ((xcr0 & 0xe6U) == 0xe6U || SysctlBool("hw.optional.avx512f"));
#else
      // Check that the OS also saves opmask (bit 5), ZMM_Hi256 (bit 6), and
      // Hi16_ZMM (bit 7) state (XCR0[7:5] plus XCR0[2:1]).
      zmm_ok = (xcr0 & 0xe6U) == 0xe6U;
#endif
    }
  }

  if (max_leaf < 7) return f;
  Cpuid(7, 0, &eax, &ebx, &ecx, &edx);
  // BMI2 operates on GPRs and does not require OSXSAVE or YMM state.
  f.has_bmi2 = (ebx & (1U << 8)) != 0;
  if (ymm_ok) {
    f.has_avx2 = (ebx & (1U << 5)) != 0;
    f.has_vaes = (ecx & (1U << 9)) != 0;
    if (zmm_ok && (ebx & (1U << 16)) != 0) {
      f.has_avx512f = true;
      f.has_avx512bw = (ebx & (1U << 30)) != 0;
      f.has_avx512vl = (ebx & (1U << 31)) != 0;
    }
  }
  return f;
}

}  // namespace

CpuFeatures GetCpuFeatures() noexcept {
  static const CpuFeatures kFeatures = DetectCpuFeatures();
  return kFeatures;
}

}  // namespace base_internal
ABSL_NAMESPACE_END
}  // namespace absl

#endif  // defined(ABSL_INTERNAL_CPU_DETECT_X86)
