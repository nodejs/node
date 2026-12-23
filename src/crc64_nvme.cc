#include "crc64_nvme.h"

#include <array>
#include <bit>
#include <cstring>

#if (defined(__x86_64__) || defined(_M_X64)) && !defined(_M_ARM64EC)
#define NODE_CRC64_NVME_X64 1
#include <emmintrin.h>
#include <wmmintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <cpuid.h>
#endif
#elif (defined(__aarch64__) || defined(_M_ARM64)) && !defined(__AARCH64EB__)
#define NODE_CRC64_NVME_ARM64 1
#include <arm_neon.h>
#if defined(__linux__)
#include <sys/auxv.h>
#elif defined(_WIN32)
#include <windows.h>
#endif
#endif

// The accelerated functions are compiled for a CPU that has carry-less
// multiplication regardless of the flags used for the rest of the file, and
// are only called after checking for it at runtime. MSVC needs no attribute.
#if defined(NODE_CRC64_NVME_X64) && (defined(__clang__) || defined(__GNUC__))
#define NODE_CRC64_NVME_TARGET __attribute__((target("pclmul")))
#elif defined(NODE_CRC64_NVME_ARM64) && defined(__clang__)
#define NODE_CRC64_NVME_TARGET __attribute__((target("aes")))
#elif defined(NODE_CRC64_NVME_ARM64) && defined(__GNUC__)
#define NODE_CRC64_NVME_TARGET __attribute__((target("+aes")))
#else
#define NODE_CRC64_NVME_TARGET
#endif

namespace node {
namespace crc64nvme {

namespace {

// The generator polynomial P, without its x^64 term. Bit i is the
// coefficient of x^i.
constexpr uint64_t kPoly = 0xad93d23594c93659;

// The CRC is reflected: the least significant bit of every byte is the
// coefficient of the highest power of x. A 64-bit value in this form has the
// coefficient of x^(63 - i) in bit i.
constexpr uint64_t Reflect(uint64_t value) {
  uint64_t result = 0;
  for (int i = 0; i < 64; i++) {
    result = (result << 1) | ((value >> i) & 1);
  }
  return result;
}

constexpr uint64_t kPolyReflected = Reflect(kPoly);

// kTable[0][b] is the CRC of the byte b. kTable[k][b] is the CRC of the byte
// b followed by k zero bytes, which allows processing 16 bytes per step.
constexpr std::array<std::array<uint64_t, 256>, 16> MakeTable() {
  std::array<std::array<uint64_t, 256>, 16> table{};
  for (uint64_t i = 0; i < 256; i++) {
    uint64_t crc = i;
    for (int bit = 0; bit < 8; bit++) {
      crc = (crc >> 1) ^ ((crc & 1) ? kPolyReflected : 0);
    }
    table[0][i] = crc;
  }
  for (size_t k = 1; k < 16; k++) {
    for (size_t i = 0; i < 256; i++) {
      uint64_t crc = table[k - 1][i];
      table[k][i] = (crc >> 8) ^ table[0][crc & 0xff];
    }
  }
  return table;
}

constexpr std::array<std::array<uint64_t, 256>, 16> kTable = MakeTable();

inline uint64_t LoadLittleEndian64(const uint8_t* data) {
  uint64_t value;
  memcpy(&value, data, sizeof(value));
  if constexpr (std::endian::native == std::endian::big) {
    value = ((value & 0x00000000000000ffull) << 56) |
            ((value & 0x000000000000ff00ull) << 40) |
            ((value & 0x0000000000ff0000ull) << 24) |
            ((value & 0x00000000ff000000ull) << 8) |
            ((value & 0x000000ff00000000ull) >> 8) |
            ((value & 0x0000ff0000000000ull) >> 24) |
            ((value & 0x00ff000000000000ull) >> 40) |
            ((value & 0xff00000000000000ull) >> 56);
  }
  return value;
}

// Works on the internal state, which is the complement of the checksum.
inline uint64_t UpdateTable(uint64_t state, const uint8_t* data, size_t size) {
  while (size >= 16) {
    uint64_t a = state ^ LoadLittleEndian64(data);
    uint64_t b = LoadLittleEndian64(data + 8);
    state = kTable[15][a & 0xff] ^ kTable[14][(a >> 8) & 0xff] ^
            kTable[13][(a >> 16) & 0xff] ^ kTable[12][(a >> 24) & 0xff] ^
            kTable[11][(a >> 32) & 0xff] ^ kTable[10][(a >> 40) & 0xff] ^
            kTable[9][(a >> 48) & 0xff] ^ kTable[8][a >> 56] ^
            kTable[7][b & 0xff] ^ kTable[6][(b >> 8) & 0xff] ^
            kTable[5][(b >> 16) & 0xff] ^ kTable[4][(b >> 24) & 0xff] ^
            kTable[3][(b >> 32) & 0xff] ^ kTable[2][(b >> 40) & 0xff] ^
            kTable[1][(b >> 48) & 0xff] ^ kTable[0][b >> 56];
    data += 16;
    size -= 16;
  }
  while (size >= 8) {
    state ^= LoadLittleEndian64(data);
    state = kTable[7][state & 0xff] ^ kTable[6][(state >> 8) & 0xff] ^
            kTable[5][(state >> 16) & 0xff] ^ kTable[4][(state >> 24) & 0xff] ^
            kTable[3][(state >> 32) & 0xff] ^ kTable[2][(state >> 40) & 0xff] ^
            kTable[1][(state >> 48) & 0xff] ^ kTable[0][state >> 56];
    data += 8;
    size -= 8;
  }
  while (size > 0) {
    state = (state >> 8) ^ kTable[0][(state ^ data[0]) & 0xff];
    data++;
    size--;
  }
  return state;
}

#if defined(NODE_CRC64_NVME_X64) || defined(NODE_CRC64_NVME_ARM64)

// The accelerated implementation follows "Fast CRC Computation for Generic
// Polynomials Using PCLMULQDQ Instruction" (Gopal et al., Intel, 2009).
//
// The data is a polynomial over GF(2) and its CRC is the remainder of the
// division by P. A 128-bit block B followed by n more bits of data
// contributes B * x^n to that polynomial, and
//
//   B * x^n = (H * x^64 + L) * x^n
//           = H * (x^(n + 64) mod P) + L * (x^n mod P)   (mod P)
//
// where H and L are the two 64-bit halves of B. The right-hand side takes two
// carry-less multiplications and fits in 128 bits, so a block can be folded
// into the data that follows it without changing the remainder. Blocks that
// are far enough apart do not depend on each other, so eight of them are
// folded at a time to keep the CPU busy. Once a single block is left, it is
// reduced to the 64-bit remainder with a Barrett reduction.
//
// The carry-less product of two reflected 64-bit values is 127 bits long, so
// in a reflected 128-bit register it is the product of the two polynomials
// multiplied by x. All the constants account for that extra factor.

// x^n mod P, reflected.
constexpr uint64_t XPowModP(int n) {
  uint64_t remainder = 1;
  for (int i = 0; i < n; i++) {
    remainder = (remainder << 1) ^ ((remainder >> 63) ? kPoly : 0);
  }
  return Reflect(remainder);
}

// floor(x^127 / P), reflected. This is floor(x^128 / P) / x.
constexpr uint64_t BarrettQuotient() {
  uint64_t remainder = 1;
  uint64_t quotient = 0;
  for (int i = 0; i < 127; i++) {
    uint64_t carry = remainder >> 63;
    remainder = (remainder << 1) ^ (carry ? kPoly : 0);
    quotient = (quotient << 1) | carry;
  }
  return Reflect(quotient);
}

constexpr size_t kBlockSize = 16;
// Number of blocks that are folded independently of each other.
constexpr size_t kLanes = 8;

// Multipliers for the halves of a block that is folded into the block
// kLanes blocks after it, or into the next one.
constexpr int kLaneBits = kLanes * kBlockSize * 8;
constexpr uint64_t kFoldLanesHigh = XPowModP(kLaneBits + 63);
constexpr uint64_t kFoldLanesLow = XPowModP(kLaneBits - 1);
constexpr uint64_t kFold128High = XPowModP(128 + 63);
constexpr uint64_t kFold128Low = XPowModP(128 - 1);
// Multiplier that folds the high half of the last block 64 bits ahead, which
// is where the CRC appends 64 zero bits to the data.
constexpr uint64_t kFoldFinal = XPowModP(128 - 1);
constexpr uint64_t kBarrettQuotient = BarrettQuotient();
// floor(P / x), reflected. P includes its x^64 term here.
constexpr uint64_t kBarrettPoly = Reflect((kPoly >> 1) | (uint64_t{1} << 63));

// Folding is only worth it when there is more than one block.
constexpr size_t kMinAcceleratedSize = 2 * kBlockSize;

#endif  // defined(NODE_CRC64_NVME_X64) || defined(NODE_CRC64_NVME_ARM64)

#if defined(NODE_CRC64_NVME_X64)

bool DetectAcceleration() {
#if defined(__PCLMUL__)
  return true;
#elif defined(_MSC_VER)
  int info[4];
  __cpuid(info, 1);
  return (info[2] & (1 << 1)) != 0;
#else
  unsigned int eax, ebx, ecx, edx;
  if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx)) return false;
  return (ecx & (1u << 1)) != 0;
#endif
}

using Block = __m128i;

NODE_CRC64_NVME_TARGET inline Block Load(const uint8_t* data) {
  return _mm_loadu_si128(reinterpret_cast<const __m128i*>(data));
}

NODE_CRC64_NVME_TARGET inline Block MakeBlock(uint64_t low, uint64_t high) {
  return _mm_set_epi64x(static_cast<int64_t>(high), static_cast<int64_t>(low));
}

NODE_CRC64_NVME_TARGET inline Block Xor(Block a, Block b) {
  return _mm_xor_si128(a, b);
}

// The low half of `a` times the low half of `b`.
NODE_CRC64_NVME_TARGET inline Block MultiplyLow(Block a, Block b) {
  return _mm_clmulepi64_si128(a, b, 0x00);
}

// The high half of `a` times the high half of `b`.
NODE_CRC64_NVME_TARGET inline Block MultiplyHigh(Block a, Block b) {
  return _mm_clmulepi64_si128(a, b, 0x11);
}

// The low half of `a` times the high half of `b`.
NODE_CRC64_NVME_TARGET inline Block MultiplyLowHigh(Block a, Block b) {
  return _mm_clmulepi64_si128(a, b, 0x10);
}

// Moves the high half of `a` to the low half, and clears the high half.
NODE_CRC64_NVME_TARGET inline Block HighToLow(Block a) {
  return _mm_srli_si128(a, 8);
}

NODE_CRC64_NVME_TARGET inline uint64_t Low(Block a) {
  return static_cast<uint64_t>(_mm_cvtsi128_si64(a));
}

NODE_CRC64_NVME_TARGET inline uint64_t High(Block a) {
  return Low(HighToLow(a));
}

#elif defined(NODE_CRC64_NVME_ARM64)

bool DetectAcceleration() {
#if defined(__ARM_FEATURE_AES) || defined(__APPLE__)
  // All the arm64 CPUs made by Apple have PMULL.
  return true;
#elif defined(__linux__)
  // HWCAP_PMULL, which is not defined by all the C libraries.
  return (getauxval(AT_HWCAP) & (1 << 4)) != 0;
#elif defined(_WIN32)
  return IsProcessorFeaturePresent(PF_ARM_V8_CRYPTO_INSTRUCTIONS_AVAILABLE);
#else
  return false;
#endif
}

using Block = uint64x2_t;

NODE_CRC64_NVME_TARGET inline Block Load(const uint8_t* data) {
  return vreinterpretq_u64_u8(vld1q_u8(data));
}

NODE_CRC64_NVME_TARGET inline Block MakeBlock(uint64_t low, uint64_t high) {
  return vcombine_u64(vcreate_u64(low), vcreate_u64(high));
}

NODE_CRC64_NVME_TARGET inline Block Xor(Block a, Block b) {
  return veorq_u64(a, b);
}

// The low half of `a` times the low half of `b`.
NODE_CRC64_NVME_TARGET inline Block MultiplyLow(Block a, Block b) {
  return vreinterpretq_u64_p128(
      vmull_p64(vgetq_lane_p64(vreinterpretq_p64_u64(a), 0),
                vgetq_lane_p64(vreinterpretq_p64_u64(b), 0)));
}

// The high half of `a` times the high half of `b`.
NODE_CRC64_NVME_TARGET inline Block MultiplyHigh(Block a, Block b) {
  return vreinterpretq_u64_p128(
      vmull_high_p64(vreinterpretq_p64_u64(a), vreinterpretq_p64_u64(b)));
}

// The low half of `a` times the high half of `b`.
NODE_CRC64_NVME_TARGET inline Block MultiplyLowHigh(Block a, Block b) {
  return vreinterpretq_u64_p128(
      vmull_p64(vgetq_lane_p64(vreinterpretq_p64_u64(a), 0),
                vgetq_lane_p64(vreinterpretq_p64_u64(b), 1)));
}

// Moves the high half of `a` to the low half, and clears the high half.
NODE_CRC64_NVME_TARGET inline Block HighToLow(Block a) {
  return vextq_u64(a, vdupq_n_u64(0), 1);
}

NODE_CRC64_NVME_TARGET inline uint64_t Low(Block a) {
  return vgetq_lane_u64(a, 0);
}

NODE_CRC64_NVME_TARGET inline uint64_t High(Block a) {
  return vgetq_lane_u64(a, 1);
}

#endif  // defined(NODE_CRC64_NVME_X64)

#if defined(NODE_CRC64_NVME_X64) || defined(NODE_CRC64_NVME_ARM64)

// Folds `block` into `next`, the data that follows it at the distance that
// `multipliers` was computed for.
NODE_CRC64_NVME_TARGET inline Block Fold(Block block,
                                         Block multipliers,
                                         Block next) {
  return Xor(
      Xor(MultiplyLow(block, multipliers), MultiplyHigh(block, multipliers)),
      next);
}

// Works on the internal state, which is the complement of the checksum.
// `size` must be at least kBlockSize.
NODE_CRC64_NVME_TARGET uint64_t UpdateAccelerated(uint64_t state,
                                                  const uint8_t* data,
                                                  size_t size) {
  // The state is combined with the first 64 bits of the data.
  Block x0 = Xor(Load(data), MakeBlock(state, 0));
  data += kBlockSize;
  size -= kBlockSize;

  const Block fold128 = MakeBlock(kFold128High, kFold128Low);

  if (size >= (2 * kLanes - 1) * kBlockSize) {
    Block lanes[kLanes];
    lanes[0] = x0;
    for (size_t i = 1; i < kLanes; i++) {
      lanes[i] = Load(data + (i - 1) * kBlockSize);
    }
    data += (kLanes - 1) * kBlockSize;
    size -= (kLanes - 1) * kBlockSize;

    const Block fold_lanes = MakeBlock(kFoldLanesHigh, kFoldLanesLow);
    do {
      for (size_t i = 0; i < kLanes; i++) {
        lanes[i] = Fold(lanes[i], fold_lanes, Load(data + i * kBlockSize));
      }
      data += kLanes * kBlockSize;
      size -= kLanes * kBlockSize;
    } while (size >= kLanes * kBlockSize);

    // Fold every lane into the one after it.
    for (size_t i = 1; i < kLanes; i++) {
      lanes[i] = Fold(lanes[i - 1], fold128, lanes[i]);
    }
    x0 = lanes[kLanes - 1];
  }

  while (size >= kBlockSize) {
    x0 = Fold(x0, fold128, Load(data));
    data += kBlockSize;
    size -= kBlockSize;
  }

  // Append the 64 zero bits of the CRC, which leaves the high half of the
  // block in place and folds the low half, then reduce 128 bits to 64.
  const Block reduce = MakeBlock(kBarrettQuotient, kBarrettPoly);
  x0 = Xor(MultiplyLow(x0, MakeBlock(kFoldFinal, 0)), HighToLow(x0));
  Block quotient = MultiplyLow(x0, reduce);
  state = High(Xor(x0, MultiplyLowHigh(quotient, reduce))) ^ Low(quotient);

  // Less than a block is left.
  return UpdateTable(state, data, size);
}

#endif  // defined(NODE_CRC64_NVME_X64) || defined(NODE_CRC64_NVME_ARM64)

}  // anonymous namespace

uint64_t ExtendPortable(uint64_t crc, const uint8_t* data, size_t size) {
  return ~UpdateTable(~crc, data, size);
}

#if defined(NODE_CRC64_NVME_X64) || defined(NODE_CRC64_NVME_ARM64)

bool IsAccelerated() {
  static const bool accelerated = DetectAcceleration();
  return accelerated;
}

uint64_t Extend(uint64_t crc, const uint8_t* data, size_t size) {
  if (size >= kMinAcceleratedSize && IsAccelerated()) {
    return ~UpdateAccelerated(~crc, data, size);
  }
  return ExtendPortable(crc, data, size);
}

#else

bool IsAccelerated() {
  return false;
}

uint64_t Extend(uint64_t crc, const uint8_t* data, size_t size) {
  return ExtendPortable(crc, data, size);
}

#endif  // defined(NODE_CRC64_NVME_X64) || defined(NODE_CRC64_NVME_ARM64)

}  // namespace crc64nvme
}  // namespace node
