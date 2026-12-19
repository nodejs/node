// Copyright 2026 The Abseil Authors
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      https://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "absl/base/internal/cpu_detect.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>
#include <utility>
#include <vector>

#include "gtest/gtest.h"
#include "absl/base/config.h"
#include "absl/base/internal/cpu_detect_internal.h"

#if defined(__linux__) || defined(__ANDROID__)
#include <cerrno>
#endif
#if defined(ABSL_INTERNAL_CPU_DETECT_HAVE_GETAUXVAL)
#include <sys/auxv.h>
#endif

namespace absl {
ABSL_NAMESPACE_BEGIN
namespace base_internal {
namespace {

static_assert(std::is_trivially_copyable_v<CpuFeatures>);
static_assert(std::is_trivially_destructible_v<CpuFeatures>);
static_assert(noexcept(GetCpuFeatures()));
static_assert(noexcept(GetCpuType()));
static_assert(noexcept(NumContextsPerCPU()));
static_assert(noexcept(IsSMTEnabled()));
static_assert(noexcept(SupportsAvx2()));
static_assert(noexcept(SupportsBmi2()));
static_assert(noexcept(SupportsArmCRC32PMULL()));
static_assert(noexcept(SupportsArmSHA3()));
static_assert(noexcept(SupportsRandenHwAes()));

TEST(CpuDetectTest, GetCpuFeaturesIsConsistentAcrossCalls) {
  const CpuFeatures a = GetCpuFeatures();
  const CpuFeatures b = GetCpuFeatures();

  EXPECT_EQ(a.type, b.type);
  EXPECT_EQ(a.type, GetCpuType());
  EXPECT_EQ(a.num_contexts_per_cpu, b.num_contexts_per_cpu);
  EXPECT_EQ(a.num_contexts_per_cpu, NumContextsPerCPU());

#if defined(ABSL_INTERNAL_CPU_DETECT_X86)
  EXPECT_EQ(a.has_ssse3, b.has_ssse3);
  EXPECT_EQ(a.has_aes, b.has_aes);
  EXPECT_EQ(a.has_avx2, b.has_avx2);
  EXPECT_EQ(a.has_bmi2, b.has_bmi2);
  EXPECT_EQ(a.has_vaes, b.has_vaes);
  EXPECT_EQ(a.has_avx512f, b.has_avx512f);
  EXPECT_EQ(a.has_avx512bw, b.has_avx512bw);
  EXPECT_EQ(a.has_avx512vl, b.has_avx512vl);
  EXPECT_EQ(SupportsAvx2(), a.has_avx2);
  EXPECT_EQ(SupportsBmi2(), a.has_bmi2);
  EXPECT_EQ(SupportsRandenHwAes(), a.has_aes);
#elif defined(ABSL_INTERNAL_CPU_DETECT_ARM)
  EXPECT_EQ(a.has_neon, b.has_neon);
  EXPECT_EQ(a.has_crc32, b.has_crc32);
  EXPECT_EQ(a.has_aes, b.has_aes);
  EXPECT_EQ(a.has_pmull, b.has_pmull);
  EXPECT_EQ(a.has_sha3, b.has_sha3);
  EXPECT_EQ(a.has_sve2, b.has_sve2);
  EXPECT_EQ(SupportsRandenHwAes(), a.has_neon && a.has_aes);
#if defined(__aarch64__) || defined(__arm64__) || defined(_M_ARM64)
  EXPECT_EQ(SupportsArmCRC32PMULL(), a.has_neon && a.has_crc32 && a.has_pmull);
  EXPECT_EQ(SupportsArmSHA3(), a.has_sha3);
#endif
#elif defined(ABSL_INTERNAL_CPU_DETECT_PPC)
  EXPECT_EQ(a.has_vsx, b.has_vsx);
  EXPECT_EQ(a.has_vcrypto, b.has_vcrypto);
  EXPECT_EQ(SupportsRandenHwAes(), a.has_vcrypto);
#endif
}

TEST(CpuDetectTest, SmtEnabledMatchesMultipleContextsPerCpu) {
  const CpuFeatures f = GetCpuFeatures();
  EXPECT_GE(f.num_contexts_per_cpu, 1);
  EXPECT_EQ(IsSMTEnabled(), f.num_contexts_per_cpu > 1);
}

TEST(CpuDetectTest, ForeignArchitectureFeaturesAreUnsupported) {
#if defined(ABSL_INTERNAL_CPU_DETECT_X86)
  EXPECT_FALSE(SupportsArmCRC32PMULL());
  EXPECT_FALSE(SupportsArmSHA3());
#elif defined(ABSL_INTERNAL_CPU_DETECT_ARM)
  EXPECT_FALSE(SupportsAvx2());
  EXPECT_FALSE(SupportsBmi2());
#if !defined(__aarch64__) && !defined(__arm64__) && !defined(_M_ARM64)
  EXPECT_FALSE(SupportsArmCRC32PMULL());
  EXPECT_FALSE(SupportsArmSHA3());
#endif
#elif defined(ABSL_INTERNAL_CPU_DETECT_PPC)
  EXPECT_FALSE(SupportsAvx2());
  EXPECT_FALSE(SupportsBmi2());
  EXPECT_FALSE(SupportsArmCRC32PMULL());
  EXPECT_FALSE(SupportsArmSHA3());
#else
  EXPECT_FALSE(SupportsAvx2());
  EXPECT_FALSE(SupportsBmi2());
  EXPECT_FALSE(SupportsArmCRC32PMULL());
  EXPECT_FALSE(SupportsArmSHA3());
  EXPECT_FALSE(SupportsRandenHwAes());
#endif
}

TEST(CpuDetectTest, BaselineArchitectureFeaturesAndImplicationsHold) {
#if defined(ABSL_INTERNAL_CPU_DETECT_X86)
  const CpuFeatures f = GetCpuFeatures();
  EXPECT_TRUE(f.has_avx512f || (!f.has_avx512bw && !f.has_avx512vl));
#elif defined(ABSL_INTERNAL_CPU_DETECT_ARM)
  const CpuFeatures f = GetCpuFeatures();
#if defined(__aarch64__) || defined(__arm64__) || defined(_M_ARM64)
  EXPECT_TRUE(f.has_neon);
#if defined(__APPLE__)
  EXPECT_TRUE(f.has_aes);
  EXPECT_TRUE(f.has_pmull);
  EXPECT_TRUE(f.has_crc32);
#endif
#endif
  EXPECT_TRUE(f.has_neon ||
              (!f.has_aes && !f.has_pmull && !f.has_sha3 && !f.has_sve2));
#elif defined(ABSL_INTERNAL_CPU_DETECT_PPC)
  const CpuFeatures f = GetCpuFeatures();
  EXPECT_TRUE(!f.has_vcrypto || f.has_vsx);
#else
  GTEST_SKIP();
#endif
}

TEST(CpuDetectTest, MatchesCompilerBuiltinCpuSupportsOnLinuxX86) {
#if defined(ABSL_INTERNAL_CPU_DETECT_X86) && defined(__linux__) && \
    (defined(__GNUC__) || ABSL_HAVE_BUILTIN(__builtin_cpu_supports))
  const CpuFeatures f = GetCpuFeatures();
  EXPECT_EQ(f.has_ssse3, __builtin_cpu_supports("ssse3") != 0);
  EXPECT_EQ(SupportsRandenHwAes(), __builtin_cpu_supports("aes") != 0);
  EXPECT_EQ(SupportsAvx2(), __builtin_cpu_supports("avx2") != 0);
  EXPECT_EQ(SupportsBmi2(), __builtin_cpu_supports("bmi2") != 0);
#if (defined(__clang__) && __clang_major__ >= 12) || \
    (!defined(__clang__) && defined(__GNUC__) && __GNUC__ >= 11)
  EXPECT_EQ(f.has_vaes, __builtin_cpu_supports("vaes") != 0);
#endif
  EXPECT_EQ(f.has_avx512f, __builtin_cpu_supports("avx512f") != 0);
  EXPECT_EQ(f.has_avx512bw, __builtin_cpu_supports("avx512bw") != 0);
  EXPECT_EQ(f.has_avx512vl, __builtin_cpu_supports("avx512vl") != 0);
#else
  GTEST_SKIP();
#endif
}

TEST(CpuDetectTest, MatchesCompilerBuiltinCpuSupportsOnLinuxPpc) {
  // glibc 2.23 added PowerPC __builtin_cpu_supports() AT_HWCAP2 support.
  // Skip on Clang: Clang emits a relocation against
  // __parse_hwcap_and_convert_at_platform in .note.GNU-stack that fails to link
  // with GNU ld >= 2.44 (https://github.com/llvm/llvm-project/issues/251206).
#if defined(ABSL_INTERNAL_CPU_DETECT_PPC) && defined(__linux__) &&  \
    defined(__GLIBC__) &&                                           \
    (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 23)) && \
    !defined(__clang__) && defined(__BUILTIN_CPU_SUPPORTS__)
  const CpuFeatures f = GetCpuFeatures();
  const bool builtin_vsx = __builtin_cpu_supports("vsx") != 0;
  const bool builtin_vcrypto = builtin_vsx &&
                               __builtin_cpu_supports("arch_2_07") != 0 &&
                               __builtin_cpu_supports("vcrypto") != 0;
  EXPECT_EQ(f.has_vsx, builtin_vsx);
  EXPECT_EQ(f.has_vcrypto, builtin_vcrypto);
  EXPECT_EQ(SupportsRandenHwAes(), builtin_vcrypto);
#else
  GTEST_SKIP();
#endif
}

template <typename Word>
std::vector<uint8_t> EncodeAuxvEntries(
    const std::vector<std::pair<Word, Word>>& entries) {
  std::vector<uint8_t> bytes(entries.size() * 2 * sizeof(Word));
  for (size_t i = 0; i < entries.size(); ++i) {
    const size_t offset = i * 2 * sizeof(Word);
    std::memcpy(bytes.data() + offset, &entries[i].first, sizeof(Word));
    std::memcpy(bytes.data() + offset + sizeof(Word), &entries[i].second,
                sizeof(Word));
  }
  return bytes;
}

struct SliceReader {
  const std::vector<uint8_t>* stream;
  size_t chunk_size;
  size_t pos;
};

std::ptrdiff_t ReadSliceChunk(void* ctx, uint8_t* dst,
                              size_t max_bytes) noexcept {
  auto* reader = static_cast<SliceReader*>(ctx);
  if (reader->pos >= reader->stream->size()) return 0;
  const size_t n = std::min(
      {reader->chunk_size, max_bytes, reader->stream->size() - reader->pos});
  std::memcpy(dst, reader->stream->data() + reader->pos, n);
  reader->pos += n;
  return static_cast<std::ptrdiff_t>(n);
}

template <typename Word>
void CheckAuxvChunkedParsing() {
  const std::vector<uint8_t> stream = EncodeAuxvEntries<Word>({
      {6, 4096},          // AT_PAGESZ (ignored)
      {16, 0x12345678U},  // AT_HWCAP
      {26, 0x82000001U},  // AT_HWCAP2
      {0, 0},             // AT_NULL
      {16, 0xdeadbeefU},  // Must be ignored after AT_NULL
      {26, 0xfeedfaceU},  // Must be ignored after AT_NULL
  });
  for (size_t chunk_size : {size_t{1}, size_t{3}, size_t{7}, size_t{16},
                            size_t{64}, size_t{1024}}) {
    SliceReader reader{&stream, chunk_size, 0};
    Word hwcap = 0;
    Word hwcap2 = 0;
    cpu_detect_internal::ParseAuxvStream(&ReadSliceChunk, &reader, &hwcap,
                                         &hwcap2);
    EXPECT_EQ(hwcap, Word{0x12345678U}) << "chunk_size=" << chunk_size;
    EXPECT_EQ(hwcap2, Word{0x82000001U}) << "chunk_size=" << chunk_size;

    reader.pos = 0;
    Word hwcap_only = 0;
    cpu_detect_internal::ParseAuxvStream(&ReadSliceChunk, &reader, &hwcap_only,
                                         nullptr);
    EXPECT_EQ(hwcap_only, Word{0x12345678U}) << "chunk_size=" << chunk_size;
  }
}

TEST(CpuDetectTest, ParseAuxvStreamHandles32And64BitChunkedReads) {
  CheckAuxvChunkedParsing<uint32_t>();
  CheckAuxvChunkedParsing<uint64_t>();
}

TEST(CpuDetectTest, ParseAuxvStreamHandlesErrorsAndTruncation) {
  auto read_error = [](void*, uint8_t*, size_t) noexcept -> std::ptrdiff_t {
    return -1;
  };
  uint64_t hwcap = 99;
  uint64_t hwcap2 = 99;
  cpu_detect_internal::ParseAuxvStream(read_error, nullptr, &hwcap, &hwcap2);
  EXPECT_EQ(hwcap, 0U);
  EXPECT_EQ(hwcap2, 0U);

  // Truncated trailing bytes (fewer than one entry) must not crash or corrupt.
  std::vector<uint8_t> truncated = EncodeAuxvEntries<uint32_t>({
      {16, 0x55U},
  });
  truncated.push_back(16);
  truncated.push_back(0);
  SliceReader reader{&truncated, truncated.size(), 0};
  uint32_t hwcap32 = 0;
  uint32_t hwcap2_32 = 0;
  cpu_detect_internal::ParseAuxvStream(&ReadSliceChunk, &reader, &hwcap32,
                                       &hwcap2_32);
  EXPECT_EQ(hwcap32, 0x55U);
  EXPECT_EQ(hwcap2_32, 0U);
}

TEST(CpuDetectTest, ReadProcSelfAuxvReadsKernelAuxvOnLinux) {
#if defined(__linux__) || defined(__ANDROID__)
  unsigned long proc_hwcap = 0;   // NOLINT(runtime/int)
  unsigned long proc_hwcap2 = 0;  // NOLINT(runtime/int)
  errno = EINVAL;
  const bool opened =
      cpu_detect_internal::ReadProcSelfAuxv(&proc_hwcap, &proc_hwcap2);
  EXPECT_EQ(errno, EINVAL);
  if (!opened) {
    GTEST_SKIP() << "/proc/self/auxv is unavailable in this environment";
  }
#if defined(ABSL_INTERNAL_CPU_DETECT_HAVE_GETAUXVAL)
#if defined(ABSL_INTERNAL_CPU_DETECT_ARM) || \
    defined(ABSL_INTERNAL_CPU_DETECT_PPC)
  EXPECT_EQ(proc_hwcap, getauxval(AT_HWCAP));
#elif defined(ABSL_INTERNAL_CPU_DETECT_X86) && \
    (defined(__x86_64__) || defined(__x86_64))
  // Older glibc (< 2.34) reuses GLRO(dl_hwcap) for internal x86 flags, so
  // getauxval(AT_HWCAP) differs from kernel /proc/self/auxv on x86_64. Kernel
  // AT_HWCAP on x86_64 mirrors CPUID.1:EDX, where SSE (bit 25) and SSE2
  // (bit 26) are architecturally mandatory.
  EXPECT_NE(proc_hwcap & (1UL << 25), 0UL);
  EXPECT_NE(proc_hwcap & (1UL << 26), 0UL);
#endif
#ifdef AT_HWCAP2
  EXPECT_EQ(proc_hwcap2, getauxval(AT_HWCAP2));
#endif
#endif
#else
  GTEST_SKIP();
#endif
}

TEST(CpuDetectTest, DecodeAppleArmCapsMultiWordBitVector) {
  auto set_bit = [](uint8_t* caps, size_t bit) {
    caps[bit / 8] |= static_cast<uint8_t>(1U << (bit % 8));
  };

  // Matches XNU <arm/cpu_capabilities_public.h> bit indices (CAP_BIT_NB = 92).
  cpu_detect_internal::AppleArmCapBits bits;
  bits.sha3 = 4;
  bits.aes = 10;
  bits.pmull = 11;
  bits.adv_simd = 49;
  bits.crc32 = 51;

  uint8_t caps[12] = {};
  set_bit(caps, bits.sha3);
  set_bit(caps, bits.aes);
  set_bit(caps, bits.pmull);
  set_bit(caps, bits.adv_simd);
  set_bit(caps, bits.crc32);

  // Buffer too short to contain CAP_BIT_AdvSIMD (byte 6) triggers fallback.
  bool neon = false;
  bool crc32 = false;
  bool aes = false;
  bool pmull = false;
  bool sha3 = false;
  EXPECT_FALSE(cpu_detect_internal::DecodeAppleArmCaps(
      caps, 6, bits, &neon, &crc32, &aes, &pmull, &sha3));
  EXPECT_FALSE(neon);
  EXPECT_FALSE(crc32);

  // Full 12-byte (> 64-bit) vector decodes all bits.
  EXPECT_TRUE(cpu_detect_internal::DecodeAppleArmCaps(
      caps, sizeof(caps), bits, &neon, &crc32, &aes, &pmull, &sha3));
  EXPECT_TRUE(neon);
  EXPECT_TRUE(crc32);
  EXPECT_TRUE(aes);
  EXPECT_TRUE(pmull);
  EXPECT_TRUE(sha3);

  // Bits beyond 64 (byte >= 8) work without uint64_t overflow.
  uint8_t high_caps[12] = {};
  cpu_detect_internal::AppleArmCapBits high_bits;
  high_bits.adv_simd = 70;
  high_bits.crc32 = 71;
  high_bits.aes = 75;
  high_bits.pmull = 76;
  high_bits.sha3 = 77;
  set_bit(high_caps, high_bits.adv_simd);
  set_bit(high_caps, high_bits.aes);
  neon = crc32 = aes = pmull = sha3 = false;
  // Buffer too short for a non-adv_simd bit (aes=75 requires byte 9) triggers
  // fallback even when adv_simd (byte 8) fits.
  EXPECT_FALSE(cpu_detect_internal::DecodeAppleArmCaps(
      high_caps, 9, high_bits, &neon, &crc32, &aes, &pmull, &sha3));
  EXPECT_TRUE(cpu_detect_internal::DecodeAppleArmCaps(
      high_caps, sizeof(high_caps), high_bits, &neon, &crc32, &aes, &pmull,
      &sha3));
  EXPECT_TRUE(neon);
  EXPECT_TRUE(aes);
  EXPECT_FALSE(crc32);
  EXPECT_FALSE(pmull);
  EXPECT_FALSE(sha3);

  // Any missing CAP_BIT_* macro (kNoCapBit) triggers fallback.
  for (const cpu_detect_internal::AppleArmCapBits& partial_bits : {
           cpu_detect_internal::AppleArmCapBits{cpu_detect_internal::kNoCapBit,
                                                bits.crc32, bits.aes,
                                                bits.pmull, bits.sha3},
           cpu_detect_internal::AppleArmCapBits{
               bits.adv_simd, cpu_detect_internal::kNoCapBit, bits.aes,
               bits.pmull, bits.sha3},
           cpu_detect_internal::AppleArmCapBits{bits.adv_simd, bits.crc32,
                                                cpu_detect_internal::kNoCapBit,
                                                bits.pmull, bits.sha3},
           cpu_detect_internal::AppleArmCapBits{
               bits.adv_simd, bits.crc32, bits.aes,
               cpu_detect_internal::kNoCapBit, bits.sha3},
           cpu_detect_internal::AppleArmCapBits{bits.adv_simd, bits.crc32,
                                                bits.aes, bits.pmull,
                                                cpu_detect_internal::kNoCapBit},
       }) {
    neon = crc32 = aes = pmull = sha3 = false;
    EXPECT_FALSE(cpu_detect_internal::DecodeAppleArmCaps(
        caps, sizeof(caps), partial_bits, &neon, &crc32, &aes, &pmull, &sha3));
  }

  // Without AdvSIMD, CRC32 is reported and stale AES/PMULL/SHA3 are cleared.
  uint8_t no_neon_caps[12] = {};
  set_bit(no_neon_caps, bits.crc32);
  set_bit(no_neon_caps, bits.aes);
  set_bit(no_neon_caps, bits.pmull);
  set_bit(no_neon_caps, bits.sha3);
  neon = crc32 = aes = pmull = sha3 = true;
  EXPECT_TRUE(cpu_detect_internal::DecodeAppleArmCaps(
      no_neon_caps, sizeof(no_neon_caps), bits, &neon, &crc32, &aes, &pmull,
      &sha3));
  EXPECT_FALSE(neon);
  EXPECT_TRUE(crc32);
  EXPECT_FALSE(aes);
  EXPECT_FALSE(pmull);
  EXPECT_FALSE(sha3);
}

TEST(CpuDetectTest, DecodeArmLinuxHwcapBits) {
  // AArch64: without ASIMD, CRC32 is reported and stale true flags are cleared.
  bool neon = true;
  bool crc32 = false;
  bool aes = true;
  bool pmull = true;
  bool sha3 = true;
  bool sve2 = true;
  cpu_detect_internal::DecodeArm64LinuxHwcap(
      (1UL << 3) | (1UL << 4) | (1UL << 7) | (1UL << 17) | (1UL << 22),
      1UL << 1, &neon, &crc32, &aes, &pmull, &sha3, &sve2);
  EXPECT_FALSE(neon);
  EXPECT_TRUE(crc32);
  EXPECT_FALSE(aes);
  EXPECT_FALSE(pmull);
  EXPECT_FALSE(sha3);
  EXPECT_FALSE(sve2);

  // AArch64: HWCAP2_SVE2 without HWCAP_SVE leaves has_sve2 false.
  sve2 = true;
  cpu_detect_internal::DecodeArm64LinuxHwcap(1UL << 1, 1UL << 1, &neon, &crc32,
                                             &aes, &pmull, &sha3, &sve2);
  EXPECT_TRUE(neon);
  EXPECT_FALSE(sve2);

  // AArch64: with ASIMD and SVE, all bits are decoded.
  neon = crc32 = aes = pmull = sha3 = sve2 = false;
  cpu_detect_internal::DecodeArm64LinuxHwcap(
      (1UL << 1) | (1UL << 3) | (1UL << 4) | (1UL << 7) | (1UL << 17) |
          (1UL << 22),
      1UL << 1, &neon, &crc32, &aes, &pmull, &sha3, &sve2);
  EXPECT_TRUE(neon);
  EXPECT_TRUE(crc32);
  EXPECT_TRUE(aes);
  EXPECT_TRUE(pmull);
  EXPECT_TRUE(sha3);
  EXPECT_TRUE(sve2);

  // AArch32: NEON gates AES/PMULL in hwcap2 and clears stale true flags.
  neon = aes = pmull = true;
  crc32 = false;
  cpu_detect_internal::DecodeArm32LinuxHwcap(
      0UL, (1UL << 0) | (1UL << 1) | (1UL << 4), &neon, &crc32, &aes, &pmull);
  EXPECT_FALSE(neon);
  EXPECT_TRUE(crc32);
  EXPECT_FALSE(aes);
  EXPECT_FALSE(pmull);

  neon = crc32 = aes = pmull = false;
  cpu_detect_internal::DecodeArm32LinuxHwcap(
      1UL << 12, (1UL << 0) | (1UL << 1) | (1UL << 4), &neon, &crc32, &aes,
      &pmull);
  EXPECT_TRUE(neon);
  EXPECT_TRUE(crc32);
  EXPECT_TRUE(aes);
  EXPECT_TRUE(pmull);
}

TEST(CpuDetectTest, DecodePpcLinuxHwcapBits) {
  constexpr unsigned long kVsx = 0x00000080UL;        // NOLINT(runtime/int)
  constexpr unsigned long kArch207 = 0x80000000UL;    // NOLINT(runtime/int)
  constexpr unsigned long kVecCrypto = 0x02000000UL;  // NOLINT(runtime/int)

  // Missing VSX clears both vsx and vcrypto even when ARCH_2_07 and VEC_CRYPTO
  // are set (runtime auxv is authoritative over any prior flag state).
  bool vsx = true;
  bool vcrypto = true;
  cpu_detect_internal::DecodePpcLinuxHwcap(0UL, kArch207 | kVecCrypto, &vsx,
                                           &vcrypto);
  EXPECT_FALSE(vsx);
  EXPECT_FALSE(vcrypto);

  // Missing ARCH_2_07 clears vcrypto even with VSX and VEC_CRYPTO.
  vsx = vcrypto = true;
  cpu_detect_internal::DecodePpcLinuxHwcap(kVsx, kVecCrypto, &vsx, &vcrypto);
  EXPECT_TRUE(vsx);
  EXPECT_FALSE(vcrypto);

  // Missing VEC_CRYPTO clears vcrypto even with VSX and ARCH_2_07.
  vsx = vcrypto = true;
  cpu_detect_internal::DecodePpcLinuxHwcap(kVsx, kArch207, &vsx, &vcrypto);
  EXPECT_TRUE(vsx);
  EXPECT_FALSE(vcrypto);

  // All three bits enable both vsx and vcrypto.
  vsx = vcrypto = false;
  cpu_detect_internal::DecodePpcLinuxHwcap(kVsx, kArch207 | kVecCrypto, &vsx,
                                           &vcrypto);
  EXPECT_TRUE(vsx);
  EXPECT_TRUE(vcrypto);
}

TEST(CpuDetectTest, DarwinKernelVersionAtLeast) {
  EXPECT_TRUE(cpu_detect_internal::DarwinKernelVersionAtLeast("21.3.0", 21, 3));
  EXPECT_TRUE(cpu_detect_internal::DarwinKernelVersionAtLeast("21.3", 21, 3));
  EXPECT_TRUE(cpu_detect_internal::DarwinKernelVersionAtLeast("21.4.0", 21, 3));
  EXPECT_TRUE(
      cpu_detect_internal::DarwinKernelVersionAtLeast("21.10.0", 21, 3));
  EXPECT_TRUE(cpu_detect_internal::DarwinKernelVersionAtLeast("22.0.0", 21, 3));
  EXPECT_TRUE(cpu_detect_internal::DarwinKernelVersionAtLeast("24.1.0", 21, 3));

  EXPECT_FALSE(
      cpu_detect_internal::DarwinKernelVersionAtLeast("21.2.0", 21, 3));
  EXPECT_FALSE(
      cpu_detect_internal::DarwinKernelVersionAtLeast("21.2.9", 21, 3));
  EXPECT_FALSE(cpu_detect_internal::DarwinKernelVersionAtLeast("21.2", 21, 3));
  EXPECT_FALSE(
      cpu_detect_internal::DarwinKernelVersionAtLeast("19.6.0", 21, 3));
  EXPECT_FALSE(
      cpu_detect_internal::DarwinKernelVersionAtLeast("20.6.0", 21, 3));
  EXPECT_FALSE(cpu_detect_internal::DarwinKernelVersionAtLeast("0.0.0", 21, 3));

  // Malformed and overflowing inputs return false.
  EXPECT_FALSE(cpu_detect_internal::DarwinKernelVersionAtLeast(nullptr, 21, 3));
  EXPECT_FALSE(cpu_detect_internal::DarwinKernelVersionAtLeast("", 21, 3));
  EXPECT_FALSE(cpu_detect_internal::DarwinKernelVersionAtLeast("21", 21, 3));
  EXPECT_FALSE(cpu_detect_internal::DarwinKernelVersionAtLeast("21.", 21, 3));
  EXPECT_FALSE(cpu_detect_internal::DarwinKernelVersionAtLeast(".3.0", 21, 3));
  EXPECT_FALSE(cpu_detect_internal::DarwinKernelVersionAtLeast("abc", 21, 3));
  EXPECT_FALSE(
      cpu_detect_internal::DarwinKernelVersionAtLeast("21.3foo", 21, 3));
  EXPECT_FALSE(cpu_detect_internal::DarwinKernelVersionAtLeast(
      "99999999999999.0.0", 21, 3));
  EXPECT_FALSE(cpu_detect_internal::DarwinKernelVersionAtLeast(
      "21.99999999999999.0", 21, 3));
}

}  // namespace
}  // namespace base_internal
ABSL_NAMESPACE_END
}  // namespace absl
