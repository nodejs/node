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

#if defined(ABSL_INTERNAL_CPU_DETECT_ARM)

#include <cstdint>  // IWYU pragma: keep

#if defined(__APPLE__)
#ifdef __has_include
#if __has_include(<arm/cpu_capabilities_public.h>)
#include <arm/cpu_capabilities_public.h>
#endif
#endif
#include <sys/sysctl.h>
#include <sys/types.h>

#include <cerrno>
#include <cstddef>
#elif defined(__Fuchsia__) && (defined(__aarch64__) || defined(__arm64__))
#include <zircon/features.h>
#include <zircon/syscalls.h>
#include <zircon/types.h>
#elif defined(_WIN32) && \
    (defined(__aarch64__) || defined(__arm64__) || defined(_M_ARM64))
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#ifndef PF_ARM_NEON_INSTRUCTIONS_AVAILABLE
#define PF_ARM_NEON_INSTRUCTIONS_AVAILABLE 19
#endif
#ifndef PF_ARM_V8_CRYPTO_INSTRUCTIONS_AVAILABLE
#define PF_ARM_V8_CRYPTO_INSTRUCTIONS_AVAILABLE 30
#endif
#ifndef PF_ARM_V8_CRC32_INSTRUCTIONS_AVAILABLE
#define PF_ARM_V8_CRC32_INSTRUCTIONS_AVAILABLE 31
#endif
#ifndef PF_ARM_SVE_INSTRUCTIONS_AVAILABLE
#define PF_ARM_SVE_INSTRUCTIONS_AVAILABLE 46
#endif
#ifndef PF_ARM_SVE2_INSTRUCTIONS_AVAILABLE
#define PF_ARM_SVE2_INSTRUCTIONS_AVAILABLE 47
#endif
#ifndef PF_ARM_SHA3_INSTRUCTIONS_AVAILABLE
#define PF_ARM_SHA3_INSTRUCTIONS_AVAILABLE 64
#endif
#endif

#include "absl/base/config.h"
#if defined(__linux__) || defined(__ANDROID__) || \
    (defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__)))
#include "absl/base/internal/cpu_detect_internal.h"
#endif
#if defined(__APPLE__)
#include "absl/base/internal/errno_saver.h"
#endif

namespace absl {
ABSL_NAMESPACE_BEGIN
namespace base_internal {
namespace {

#if defined(__linux__) || defined(__ANDROID__)
#if (defined(__aarch64__) || defined(__arm64__)) && \
    (defined(__GNUC__) || defined(__clang__))
// MIDR_EL1 is trapped at EL0 and emulated by Linux when AT_HWCAP advertises
// HWCAP_CPUID (1 << 11). Note: on heterogeneous (big.LITTLE) SoCs, MIDR_EL1
// reflects the core executing the calling thread; all enumerated CpuType
// entries below share a uniform MIDR_EL1 implementer and part number across
// cores on each SoC.
CpuType DetectArm64CpuType(
    unsigned long hwcap) noexcept {                 // NOLINT(runtime/int)
  constexpr unsigned long kHwcapCpuid = 1UL << 11;  // NOLINT(runtime/int)
  if ((hwcap & kHwcapCpuid) == 0) return CpuType::kUnknown;

  uint64_t midr = 0;
  // NOLINTNEXTLINE
  __asm__ volatile("mrs %0, MIDR_EL1" : "=r"(midr));
  const uint32_t implementer = static_cast<uint32_t>((midr >> 24) & 0xffU);
  const uint32_t part_number = static_cast<uint32_t>((midr >> 4) & 0xfffU);
  switch (implementer) {
    case 0x41:  // ARM
      switch (part_number) {
        case 0xd0c:
          return CpuType::kArmNeoverseN1;
        case 0xd40:
          return CpuType::kArmNeoverseV1;
        case 0xd49:
          return CpuType::kArmNeoverseN2;
        case 0xd4f: {
          // NVIDIA Grace uses Neoverse V2 cores configured without FEAT_RNG
          // (ID_AA64ISAR0_EL1.RNDR == 0 in bits [63:60]).
          uint64_t isar0 = 0;
          // NOLINTNEXTLINE
          __asm__ volatile("mrs %0, ID_AA64ISAR0_EL1" : "=r"(isar0));
          return ((isar0 >> 60) & 0xfU) == 0 ? CpuType::kNvidiaGrace
                                             : CpuType::kArmNeoverseV2;
        }
        case 0xd84:
          return CpuType::kArmNeoverseV3;
        case 0xd8e:
          return CpuType::kArmNeoverseN3;
        case 0xd94:
          return CpuType::kArmNeoverseN4;
        default:
          return CpuType::kUnknown;
      }
    case 0x4e:  // NVIDIA
      return part_number == 0x010 ? CpuType::kNvidiaVera : CpuType::kUnknown;
    case 0x51:  // Qualcomm
      switch (part_number) {
        case 0x001:
          return CpuType::kQualcommOryon;
        case 0x002:
          return CpuType::kQualcommOryonV3;
        case 0x003:
          return CpuType::kQualcommOryonV4;
        default:
          return CpuType::kUnknown;
      }
    case 0xc0:  // Ampere
      return part_number == 0xac3 ? CpuType::kAmpereSiryn : CpuType::kUnknown;
    default:
      return CpuType::kUnknown;
  }
}
#endif
#endif  // defined(__linux__) || defined(__ANDROID__)

#if defined(__APPLE__)
bool ReadSysctlBool(const char* name,
                    bool default_if_missing = false) noexcept {
  int value = 0;
  size_t size = sizeof(value);
  errno = 0;
  if (sysctlbyname(name, &value, &size, nullptr, 0) != 0) {
    return default_if_missing && errno == ENOENT;
  }
  return size == sizeof(value) && value != 0;
}

#if (defined(__aarch64__) || defined(__arm64__)) && defined(CAP_BIT_AdvSIMD)
// XNU's hw.optional.arm.caps is a multi-byte bitvector (CAP_BIT_NB > 64 bits,
// so reading into uint64_t fails with ENOMEM). Read into a byte buffer to
// query all capabilities in one sysctlbyname call on macOS 13+ / iOS 16+.
bool PopulateFromAppleArmCaps(CpuFeatures* f) noexcept {
  uint8_t caps[128] = {};
  size_t caps_size = sizeof(caps);
  if (sysctlbyname("hw.optional.arm.caps", caps, &caps_size, nullptr, 0) != 0) {
    return false;
  }
  cpu_detect_internal::AppleArmCapBits bits;
  bits.adv_simd = CAP_BIT_AdvSIMD;
#if defined(CAP_BIT_FEAT_CRC32)
  bits.crc32 = CAP_BIT_FEAT_CRC32;
#elif defined(CAP_BIT_CRC32)
  bits.crc32 = CAP_BIT_CRC32;
#endif
#ifdef CAP_BIT_FEAT_AES
  bits.aes = CAP_BIT_FEAT_AES;
#endif
#ifdef CAP_BIT_FEAT_PMULL
  bits.pmull = CAP_BIT_FEAT_PMULL;
#endif
#ifdef CAP_BIT_FEAT_SHA3
  bits.sha3 = CAP_BIT_FEAT_SHA3;
#endif
  return cpu_detect_internal::DecodeAppleArmCaps(
      caps, caps_size, bits, &f->has_neon, &f->has_crc32, &f->has_aes,
      &f->has_pmull, &f->has_sha3);
}
#endif
#endif  // defined(__APPLE__)

CpuFeatures DetectCpuFeatures() noexcept {
  CpuFeatures f;
#if defined(__aarch64__) || defined(__arm64__) || defined(_M_ARM64)
#if defined(__linux__) || defined(__ANDROID__)
  unsigned long hwcap = 0;   // NOLINT(runtime/int)
  unsigned long hwcap2 = 0;  // NOLINT(runtime/int)
  cpu_detect_internal::QueryLinuxAuxv(&hwcap, &hwcap2);
#if defined(__GNUC__) || defined(__clang__)
  f.type = DetectArm64CpuType(hwcap);
#endif
  cpu_detect_internal::DecodeArm64LinuxHwcap(
      hwcap, hwcap2, &f.has_neon, &f.has_crc32, &f.has_aes, &f.has_pmull,
      &f.has_sha3, &f.has_sve2);
#elif defined(__APPLE__)
  const ErrnoSaver errno_saver;
  bool caps_ok = false;
#if defined(CAP_BIT_AdvSIMD)
  caps_ok = PopulateFromAppleArmCaps(&f);
#endif
  if (!caps_ok) {
    // https://developer.apple.com/documentation/kernel/1387446-sysctlbyname/determining_instruction_set_characteristics#3915619
    if (ReadSysctlBool("hw.optional.armv8_crc32") ||
        ReadSysctlBool("hw.optional.arm.FEAT_CRC32")) {
      f.has_crc32 = true;
    }
    // Older XNU kernels (such as macOS 11 on Apple M1) predate
    // hw.optional.arm.caps, hw.optional.arm.FEAT_AES, and
    // hw.optional.arm.FEAT_PMULL even though all Darwin arm64 hardware mandates
    // FEAT_AES and FEAT_PMULL; treat ENOENT as supported once AdvSIMD is
    // present.
    // https://developer.apple.com/documentation/kernel/1387446-sysctlbyname/determining_instruction_set_characteristics#overview
    if (ReadSysctlBool("hw.optional.AdvSIMD")) {
      f.has_neon = true;
      // https://developer.apple.com/documentation/kernel/1387446-sysctlbyname/determining_instruction_set_characteristics#3918855
      f.has_aes = ReadSysctlBool("hw.optional.arm.FEAT_AES",
                                 /*default_if_missing=*/true);
      f.has_pmull = ReadSysctlBool("hw.optional.arm.FEAT_PMULL",
                                   /*default_if_missing=*/true);
      if (ReadSysctlBool("hw.optional.armv8_2_sha3") ||
          ReadSysctlBool("hw.optional.arm.FEAT_SHA3")) {
        f.has_sha3 = true;
      }
    }
  }
  // M1-M3 lack SVE/SVE2, and M4 implements SME2 (streaming mode only, not
  // non-streaming FEAT_SVE2); query FEAT_SVE2 for future Apple chips.
  if (f.has_neon && ReadSysctlBool("hw.optional.arm.FEAT_SVE2")) {
    f.has_sve2 = true;
  }
#elif defined(__Fuchsia__)
  uint32_t hwcap = 0;
  if (zx_system_get_features(ZX_FEATURE_KIND_CPU, &hwcap) == ZX_OK) {
    if ((hwcap & ZX_ARM64_FEATURE_ISA_CRC32) != 0) f.has_crc32 = true;
    if ((hwcap & ZX_ARM64_FEATURE_ISA_ASIMD) != 0) {
      f.has_neon = true;
      if ((hwcap & ZX_ARM64_FEATURE_ISA_AES) != 0) f.has_aes = true;
      if ((hwcap & ZX_ARM64_FEATURE_ISA_PMULL) != 0) f.has_pmull = true;
#ifdef ZX_ARM64_FEATURE_ISA_SHA3
      if ((hwcap & ZX_ARM64_FEATURE_ISA_SHA3) != 0) f.has_sha3 = true;
#endif
#if defined(ZX_FEATURE_KIND_CPU_SVE) && defined(ZX_ARM64_FEATURE_ISA_SVE) && \
    defined(ZX_ARM64_FEATURE_ISA_SVE2)
      uint32_t sve_hwcap = 0;
      if ((hwcap & ZX_ARM64_FEATURE_ISA_SVE) != 0 &&
          zx_system_get_features(ZX_FEATURE_KIND_CPU_SVE, &sve_hwcap) ==
              ZX_OK &&
          (sve_hwcap & ZX_ARM64_FEATURE_ISA_SVE2) != 0) {
        f.has_sve2 = true;
      }
#endif
    }
  }
#elif defined(_WIN32)
  if (IsProcessorFeaturePresent(PF_ARM_V8_CRC32_INSTRUCTIONS_AVAILABLE) != 0) {
    f.has_crc32 = true;
  }
  if (IsProcessorFeaturePresent(PF_ARM_NEON_INSTRUCTIONS_AVAILABLE) != 0) {
    f.has_neon = true;
    if (IsProcessorFeaturePresent(PF_ARM_V8_CRYPTO_INSTRUCTIONS_AVAILABLE) !=
        0) {
      f.has_aes = true;
      f.has_pmull = true;
    }
    if (IsProcessorFeaturePresent(PF_ARM_SHA3_INSTRUCTIONS_AVAILABLE) != 0) {
      f.has_sha3 = true;
    }
    if (IsProcessorFeaturePresent(PF_ARM_SVE_INSTRUCTIONS_AVAILABLE) != 0 &&
        IsProcessorFeaturePresent(PF_ARM_SVE2_INSTRUCTIONS_AVAILABLE) != 0) {
      f.has_sve2 = true;
    }
  }
#else
#if defined(__ARM_NEON)
  f.has_neon = true;
#endif
#if defined(__ARM_FEATURE_CRC32)
  f.has_crc32 = true;
#endif
#if defined(__ARM_FEATURE_AES) || defined(__ARM_FEATURE_CRYPTO)
  f.has_aes = f.has_neon;
#endif
#if defined(__ARM_FEATURE_CRYPTO)
  f.has_pmull = f.has_neon;
#endif
#if defined(__ARM_FEATURE_SHA3)
  f.has_sha3 = f.has_neon;
#endif
#if defined(__ARM_FEATURE_SVE2)
  f.has_sve2 = f.has_neon;
#endif
#endif
#else  // 32-bit ARM
#if defined(__linux__) || defined(__ANDROID__)
  unsigned long hwcap = 0;   // NOLINT(runtime/int)
  unsigned long hwcap2 = 0;  // NOLINT(runtime/int)
  cpu_detect_internal::QueryLinuxAuxv(&hwcap, &hwcap2);
  cpu_detect_internal::DecodeArm32LinuxHwcap(
      hwcap, hwcap2, &f.has_neon, &f.has_crc32, &f.has_aes, &f.has_pmull);
#elif defined(__APPLE__)
  const ErrnoSaver errno_saver;
  if (ReadSysctlBool("hw.optional.armv8_crc32")) {
    f.has_crc32 = true;
  }
  if (ReadSysctlBool("hw.optional.neon")) {
    f.has_neon = true;
    f.has_aes = ReadSysctlBool("hw.optional.arm.FEAT_AES");
    f.has_pmull = ReadSysctlBool("hw.optional.arm.FEAT_PMULL");
  }
#else
#if defined(__ARM_NEON)
  f.has_neon = true;
#endif
#if defined(__ARM_FEATURE_CRC32)
  f.has_crc32 = true;
#endif
#if defined(__ARM_NEON) && \
    (defined(__ARM_FEATURE_AES) || defined(__ARM_FEATURE_CRYPTO))
  f.has_aes = true;
#endif
#if defined(__ARM_NEON) && defined(__ARM_FEATURE_CRYPTO)
  f.has_pmull = true;
#endif
#endif
#endif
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

#endif  // defined(ABSL_INTERNAL_CPU_DETECT_ARM)
