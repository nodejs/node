// This file is included several times by node_random.cc, once per instruction
// set, each time inside a different namespace. It has no include guard.
// NOLINT(build/header_guard)
//
// Everything operates on eight lanes at once. Only integer operations and
// + - * / sqrt are used, and FP contraction is disabled by the includer, so
// the output is bit-identical for every instruction set. In particular libm
// must not be used here, because its results differ between platforms.

// The includer defines NODE_RANDOM_VECTOR_BYTES as the width of the registers.
// Vectors of exactly that width are used, because GCC falls back to scalar code
// for comparisons of vectors that are wider than the registers.

#ifdef NODE_RANDOM_SOURCE
#define INL static inline
#else
#define INL static inline __attribute__((always_inline))
#endif

typedef uint64_t NativeU __attribute__((vector_size(NODE_RANDOM_VECTOR_BYTES)));
typedef int64_t NativeM __attribute__((vector_size(NODE_RANDOM_VECTOR_BYTES)));
typedef double NativeD __attribute__((vector_size(NODE_RANDOM_VECTOR_BYTES)));

#if NODE_RANDOM_VECTOR_BYTES == 64
#define EACH_PART(V) V(0)
#elif NODE_RANDOM_VECTOR_BYTES == 32
#define EACH_PART(V) V(0) V(1)
#else
#define EACH_PART(V) V(0) V(1) V(2) V(3)
#endif

// Eight lanes. Separate members instead of an array, so that compilers keep
// them in registers.
template <typename Native, typename Scalar>
struct Lanes {
#define V(i) Native v##i;
  EACH_PART(V)
#undef V
  Lanes() = default;
  INL_MEMBER Lanes(Scalar x) {  // NOLINT(runtime/explicit)
#define V(i) v##i = x - Native{};
    EACH_PART(V)
#undef V
  }
  // Reinterprets the bits.
  template <typename N, typename S>
  explicit INL_MEMBER Lanes(const Lanes<N, S>& x) {
#define V(i) v##i = (Native)x.v##i;
    EACH_PART(V)
#undef V
  }
  INL_MEMBER Scalar operator[](int i) const {
    Scalar lanes[8];
    __builtin_memcpy(lanes, this, 64);
    return lanes[i];
  }
};
using U = Lanes<NativeU, uint64_t>;
using M = Lanes<NativeM, int64_t>;
using D = Lanes<NativeD, double>;

#define OPERATOR(T, R, op)                                                     \
  INL R operator op(T a, T b) {                                                \
    R r;                                                                       \
    EACH_PART(V)                                                               \
    return r;                                                                  \
  }
#define V(i) r.v##i = a.v##i + b.v##i;
OPERATOR(D, D, +)
OPERATOR(U, U, +)
#undef V
#define V(i) r.v##i = a.v##i - b.v##i;
OPERATOR(D, D, -)
OPERATOR(U, U, -)
#undef V
#define V(i) r.v##i = a.v##i * b.v##i;
OPERATOR(D, D, *)
#undef V
#define V(i) r.v##i = a.v##i / b.v##i;
OPERATOR(D, D, /)
#undef V
#define V(i) r.v##i = a.v##i & b.v##i;
OPERATOR(U, U, &)
OPERATOR(M, M, &)
#undef V
#define V(i) r.v##i = a.v##i | b.v##i;
OPERATOR(U, U, |)
OPERATOR(M, M, |)
#undef V
#define V(i) r.v##i = a.v##i ^ b.v##i;
OPERATOR(U, U, ^)
#undef V
#define V(i) r.v##i = (NativeM)(a.v##i < b.v##i);
OPERATOR(D, M, <)
#undef V
#define V(i) r.v##i = (NativeM)(a.v##i <= b.v##i);
OPERATOR(D, M, <=)
#undef V
#define V(i) r.v##i = (NativeM)(a.v##i > b.v##i);
OPERATOR(D, M, >)
#undef V
#define V(i) r.v##i = (NativeM)(a.v##i >= b.v##i);
OPERATOR(D, M, >=)
#undef V
#define V(i) r.v##i = (NativeM)(a.v##i == b.v##i);
OPERATOR(D, M, ==)
#undef V
#undef OPERATOR

INL D operator-(D a) {
#define V(i) a.v##i = -a.v##i;
  EACH_PART(V)
#undef V
  return a;
}
INL U operator~(U a) {
#define V(i) a.v##i = ~a.v##i;
  EACH_PART(V)
#undef V
  return a;
}
INL M operator~(M a) {
#define V(i) a.v##i = ~a.v##i;
  EACH_PART(V)
#undef V
  return a;
}
INL U operator<<(U a, int k) {
#define V(i) a.v##i = a.v##i << k;
  EACH_PART(V)
#undef V
  return a;
}
INL U operator>>(U a, int k) {
#define V(i) a.v##i = a.v##i >> k;
  EACH_PART(V)
#undef V
  return a;
}
INL U& operator^=(U& a, U b) {
  return a = a ^ b;
}
INL M& operator&=(M& a, M b) {
  return a = a & b;
}
INL M& operator|=(M& a, M b) {
  return a = a | b;
}

INL D Splat(double x) {
  return D(x);
}
INL M None() {
  return M(int64_t{0});
}
INL D Select(M m, D a, D b) {
#define V(i)                                                                   \
  a.v##i = (NativeD)(((NativeM)a.v##i & m.v##i) | ((NativeM)b.v##i & ~m.v##i));
  EACH_PART(V)
#undef V
  return a;
}
INL bool Any(M m) {
  NativeM r{};
#define V(i) r |= m.v##i;
  EACH_PART(V)
#undef V
#if defined(NODE_RANDOM_X64) && NODE_RANDOM_VECTOR_BYTES == 64
  return _mm512_test_epi64_mask((__m512i)r, (__m512i)r) != 0;
#elif defined(NODE_RANDOM_X64) && NODE_RANDOM_VECTOR_BYTES == 32
  return _mm256_movemask_pd((__m256d)r) != 0;
#elif defined(NODE_RANDOM_X64)
  return _mm_movemask_pd((__m128d)r) != 0;
#else
  return (r[0] | r[1]) != 0;
#endif
}
// Unsigned a < b, for a and b below 2^63. SSE2 has no 64-bit comparison.
INL M Less(U a, U b) {
  return M(U(uint64_t{0}) - ((a - b) >> 63));
}
// a * b for a and b below 2^32.
INL U Multiply32(U a, U b) {
#if defined(NODE_RANDOM_X64) && NODE_RANDOM_VECTOR_BYTES == 64
#define V(i)                                                                   \
  a.v##i = (NativeU)_mm512_mul_epu32((__m512i)a.v##i, (__m512i)b.v##i);
#elif defined(NODE_RANDOM_X64) && NODE_RANDOM_VECTOR_BYTES == 32
#define V(i)                                                                   \
  a.v##i = (NativeU)_mm256_mul_epu32((__m256i)a.v##i, (__m256i)b.v##i);
#elif defined(NODE_RANDOM_X64)
#define V(i) a.v##i = (NativeU)_mm_mul_epu32((__m128i)a.v##i, (__m128i)b.v##i);
#else
#define V(i) a.v##i = a.v##i * b.v##i;
#endif
  EACH_PART(V)
#undef V
  return a;
}

#ifdef NODE_RANDOM_SOURCE
// Takes everything from a JavaScript function. Only the upper 53 bits of each
// word are random, the others are zero.
struct Engine {
  explicit INL_MEMBER Engine(const SamplerState* state)
      : source(static_cast<const SourceState*>(state)->source) {}
  INL_MEMBER void Save(SamplerState* state) const {}
  WordSource* source;
};
INL U Next(Engine* e) {
  U result;
  __builtin_memcpy(&result, e->source->Take(), 64);
  return result;
}
#else
// ChaCha12, with the 64-bit block counter and the 64-bit nonce of the original
// design. The nonce is the number of the stream. Next() returns one block, so
// the output does not depend on how many blocks are computed at once.
typedef uint32_t Native32
    __attribute__((vector_size(NODE_RANDOM_VECTOR_BYTES)));

template <int k>
INL Native32 Rotl32(Native32 x) {
#if defined(NODE_RANDOM_X64) && NODE_RANDOM_VECTOR_BYTES == 32
  // There is no instruction for this, but these two can move bytes instead.
  if constexpr (k == 16 || k == 8) {
    const __m256i order = _mm256_broadcastsi128_si256(
        k == 16 ? _mm_setr_epi8(
                      2, 3, 0, 1, 6, 7, 4, 5, 10, 11, 8, 9, 14, 15, 12, 13)
                : _mm_setr_epi8(
                      3, 0, 1, 2, 7, 4, 5, 6, 11, 8, 9, 10, 15, 12, 13, 14));
    return (Native32)_mm256_shuffle_epi8((__m256i)x, order);
  }
#endif
  return (x << k) | (x >> (32 - k));
}
INL void QuarterRound(Native32* x, int a, int b, int c, int d) {
  x[a] += x[b];
  x[d] = Rotl32<16>(x[d] ^ x[a]);
  x[c] += x[d];
  x[b] = Rotl32<12>(x[b] ^ x[c]);
  x[a] += x[b];
  x[d] = Rotl32<8>(x[d] ^ x[a]);
  x[c] += x[d];
  x[b] = Rotl32<7>(x[b] ^ x[c]);
}
// Transposes a square of 64-bit values. The rows are stride vectors apart.
INL void StoreColumns(const NativeU* x, NativeU* out, int stride) {
#if defined(NODE_RANDOM_X64) && NODE_RANDOM_VECTOR_BYTES == 64
  __m512i a[8], b[8];
  for (int i = 0; i < 8; i += 2) {
    a[i] = _mm512_unpacklo_epi64((__m512i)x[i], (__m512i)x[i + 1]);
    a[i + 1] = _mm512_unpackhi_epi64((__m512i)x[i], (__m512i)x[i + 1]);
  }
  for (int i = 0; i < 2; i++) {
    b[i] = _mm512_shuffle_i64x2(a[i], a[i + 2], 0x88);
    b[i + 2] = _mm512_shuffle_i64x2(a[i], a[i + 2], 0xdd);
    b[i + 4] = _mm512_shuffle_i64x2(a[i + 4], a[i + 6], 0x88);
    b[i + 6] = _mm512_shuffle_i64x2(a[i + 4], a[i + 6], 0xdd);
  }
  for (int i = 0; i < 4; i++) {
    out[i * stride] = (NativeU)_mm512_shuffle_i64x2(b[i], b[i + 4], 0x88);
    out[(i + 4) * stride] = (NativeU)_mm512_shuffle_i64x2(b[i], b[i + 4], 0xdd);
  }
#elif defined(NODE_RANDOM_X64) && NODE_RANDOM_VECTOR_BYTES == 32
  const __m256i a = _mm256_unpacklo_epi64((__m256i)x[0], (__m256i)x[1]);
  const __m256i b = _mm256_unpackhi_epi64((__m256i)x[0], (__m256i)x[1]);
  const __m256i c = _mm256_unpacklo_epi64((__m256i)x[2], (__m256i)x[3]);
  const __m256i d = _mm256_unpackhi_epi64((__m256i)x[2], (__m256i)x[3]);
  out[0] = (NativeU)_mm256_permute2x128_si256(a, c, 0x20);
  out[stride] = (NativeU)_mm256_permute2x128_si256(b, d, 0x20);
  out[2 * stride] = (NativeU)_mm256_permute2x128_si256(a, c, 0x31);
  out[3 * stride] = (NativeU)_mm256_permute2x128_si256(b, d, 0x31);
#else
  out[0] = NativeU{x[0][0], x[1][0]};
  out[stride] = NativeU{x[0][1], x[1][1]};
#endif
}

struct Engine {
  // The number of blocks that are computed at once.
  static constexpr int kBlocks = NODE_RANDOM_VECTOR_BYTES / 4;
  // The number of 64-bit values in a register, and of registers in a block.
  static constexpr int kWidth = NODE_RANDOM_VECTOR_BYTES / 8;
  static constexpr int kParts = 8 / kWidth;

  explicit INL_MEMBER Engine(const SamplerState* state)
      : key(state->key),
        stream(state->stream),
        first(state->counter - kBlocks),
        position(kBlocks) {}
  // Blocks that were computed but not used are computed again next time.
  INL_MEMBER void Save(SamplerState* state) const {
    state->counter = first + position;
  }

  const uint32_t* key;
  uint64_t stream;
  // The number of the first block in the buffer.
  uint64_t first;
  size_t position;
  NativeU blocks[kBlocks * kParts];
};

static __attribute__((noinline)) void ComputeBlocks(Engine* e) {
  static constexpr uint32_t kIndices[] = {
      0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
  e->first += Engine::kBlocks;
  e->position = 0;
  auto splat = [](uint32_t x) INL_LAMBDA { return x - Native32{}; };
  Native32 input[16] = {splat(0x61707865),
                        splat(0x3320646e),
                        splat(0x79622d32),
                        splat(0x6b206574)};
  for (int i = 0; i < 8; i++) input[4 + i] = splat(e->key[i]);
  Native32 indices;
  __builtin_memcpy(&indices, kIndices, sizeof(indices));
  const Native32 low = splat(static_cast<uint32_t>(e->first));
  input[12] = low + indices;
  // Comparisons result in -1 for true, which is the carry.
  input[13] = splat(static_cast<uint32_t>(e->first >> 32)) -
              (Native32)(input[12] < low);
  input[14] = splat(static_cast<uint32_t>(e->stream));
  input[15] = splat(static_cast<uint32_t>(e->stream >> 32));

  Native32 x[16];
  for (int i = 0; i < 16; i++) x[i] = input[i];
  for (int i = 0; i < 6; i++) {
    QuarterRound(x, 0, 4, 8, 12);
    QuarterRound(x, 1, 5, 9, 13);
    QuarterRound(x, 2, 6, 10, 14);
    QuarterRound(x, 3, 7, 11, 15);
    QuarterRound(x, 0, 5, 10, 15);
    QuarterRound(x, 1, 6, 11, 12);
    QuarterRound(x, 2, 7, 8, 13);
    QuarterRound(x, 3, 4, 9, 14);
  }

  // Combines pairs of words to 64-bit values, separately for the blocks with
  // even and with odd numbers.
  NativeU even[8];
  NativeU odd[8];
  for (int i = 0; i < 8; i++) {
    const NativeU a = (NativeU)(x[2 * i] + input[2 * i]);
    const NativeU b = (NativeU)(x[2 * i + 1] + input[2 * i + 1]);
    const NativeU lower = (a & 0xffffffffull) | (b << 32);
    const NativeU upper = (a >> 32) | (b & 0xffffffff00000000ull);
    even[i] = IsBigEndian() ? upper : lower;
    odd[i] = IsBigEndian() ? lower : upper;
  }
  constexpr int kStride = 2 * Engine::kParts;
  for (int i = 0; i < Engine::kParts; i++) {
    StoreColumns(even + i * Engine::kWidth, e->blocks + i, kStride);
    StoreColumns(
        odd + i * Engine::kWidth, e->blocks + Engine::kParts + i, kStride);
  }
}

INL U Next(Engine* e) {
  if (e->position == Engine::kBlocks) [[unlikely]]
    ComputeBlocks(e);
  U result;
  __builtin_memcpy(&result, e->blocks + Engine::kParts * e->position++, 64);
  return result;
}
#endif  // NODE_RANDOM_SOURCE

// [0, 1), 52 bits.
INL D HalfOpen(U x) {
  return (D)((x >> 12) | 0x3ff0000000000000ull) - 1.0;
}
// [0, 1), 53 bits.
INL D HalfOpen53(U x) {
  const U last = U(uint64_t{0}) - ((x >> 11) & uint64_t{1});
  return HalfOpen(x) + (D)(last & 0x3ca0000000000000ull);
}
// (0, 1), 52 bits, symmetric around 0.5.
INL D Open(U x) {
  return (D)((x >> 12) | 0x3ff0000000000000ull) - (1.0 - 0x1p-53);
}
// Exact for x < 2^52.
INL D SmallToDouble(U x) {
  return (D)(x | 0x4330000000000000ull) - 0x1p52;
}
// Exact for x < 2^53.
INL D ToDouble(U x) {
  return ((D)((x >> 32) | 0x4530000000000000ull) - (0x1p84 + 0x1p52)) +
         (D)((x & 0xffffffffull) | 0x4330000000000000ull);
}
INL D Abs(D x) {
  return (D)((U)x & 0x7fffffffffffffffull);
}
INL D Sqrt(D x) {
#if defined(NODE_RANDOM_X64) && NODE_RANDOM_VECTOR_BYTES == 64
#define V(i) x.v##i = (NativeD)_mm512_sqrt_pd((__m512d)x.v##i);
#elif defined(NODE_RANDOM_X64) && NODE_RANDOM_VECTOR_BYTES == 32
#define V(i) x.v##i = (NativeD)_mm256_sqrt_pd((__m256d)x.v##i);
#elif defined(NODE_RANDOM_X64)
#define V(i) x.v##i = (NativeD)_mm_sqrt_pd((__m128d)x.v##i);
#elif defined(__clang__)
#define V(i) x.v##i = __builtin_elementwise_sqrt(x.v##i);
#else
#define V(i)                                                                   \
  x.v##i = NativeD{__builtin_sqrt(x.v##i[0]), __builtin_sqrt(x.v##i[1])};
#endif
  EACH_PART(V)
#undef V
  return x;
}
INL D Floor(D x) {
#if defined(NODE_RANDOM_X64) && NODE_RANDOM_VECTOR_BYTES == 64
  constexpr int kFloor = _MM_FROUND_TO_NEG_INF | _MM_FROUND_NO_EXC;
  x.v0 = (NativeD)_mm512_roundscale_pd((__m512d)x.v0, kFloor);
  return x;
#elif defined(NODE_RANDOM_X64) && NODE_RANDOM_VECTOR_BYTES == 32
  x.v0 = (NativeD)_mm256_floor_pd((__m256d)x.v0);
  x.v1 = (NativeD)_mm256_floor_pd((__m256d)x.v1);
  return x;
#else
  // Rounds the absolute value. Everything from 2^52 is an integer already.
  D y = Abs(x);
  D t = (y + 0x1p52) - 0x1p52;
  t = (D)((U)t | ((U)x & 0x8000000000000000ull));
  t = t - Select(t > x, Splat(1), Splat(0));
  return Select(y < 0x1p52, t, x);
#endif
}
// Loads base[stride * index] and the double behind it. Building the vectors
// from pairs avoids the stall when scalars that were just stored are loaded as
// a vector, and is not affected by the mitigations that make gather
// instructions slow on many CPUs.
struct Pair {
  D a;
  D b;
};
template <int stride>
INL Pair LoadPairs(const double* base, U index) {
  uint64_t lanes[8];
  __builtin_memcpy(lanes, &index, 64);
  auto at = [&](int i) INL_LAMBDA {
    return base + stride * static_cast<size_t>(lanes[i]);
  };
  Pair r;
#if defined(NODE_RANDOM_X64) && NODE_RANDOM_VECTOR_BYTES == 64
  auto four = [&](int i) INL_LAMBDA {
    __m512d x = _mm512_castpd128_pd512(_mm_loadu_pd(at(i)));
    x = _mm512_insertf64x2(x, _mm_loadu_pd(at(i + 2)), 1);
    x = _mm512_insertf64x2(x, _mm_loadu_pd(at(i + 4)), 2);
    return _mm512_insertf64x2(x, _mm_loadu_pd(at(i + 6)), 3);
  };
  const __m512d even = four(0);
  const __m512d odd = four(1);
  r.a.v0 = (NativeD)_mm512_unpacklo_pd(even, odd);
  r.b.v0 = (NativeD)_mm512_unpackhi_pd(even, odd);
#elif defined(NODE_RANDOM_X64) && NODE_RANDOM_VECTOR_BYTES == 32
  auto two = [&](int i) INL_LAMBDA {
    return _mm256_insertf128_pd(_mm256_castpd128_pd256(_mm_loadu_pd(at(i))),
                                _mm_loadu_pd(at(i + 2)),
                                1);
  };
#define V(i)                                                                   \
  {                                                                            \
    const __m256d even = two(4 * i);                                           \
    const __m256d odd = two(4 * i + 1);                                        \
    r.a.v##i = (NativeD)_mm256_unpacklo_pd(even, odd);                         \
    r.b.v##i = (NativeD)_mm256_unpackhi_pd(even, odd);                         \
  }
  EACH_PART(V)
#undef V
#else
#define V(i)                                                                   \
  r.a.v##i = NativeD{at(2 * i)[0], at(2 * i + 1)[0]};                          \
  r.b.v##i = NativeD{at(2 * i)[1], at(2 * i + 1)[1]};
  EACH_PART(V)
#undef V
#endif
  return r;
}
// Loads base[index].
INL D LoadValues(const double* base, U index) {
  uint64_t lanes[8];
  __builtin_memcpy(lanes, &index, 64);
  auto at = [&](int i)
                INL_LAMBDA { return base + static_cast<size_t>(lanes[i]); };
  D r;
#if defined(NODE_RANDOM_X64) && NODE_RANDOM_VECTOR_BYTES > 16
  auto two = [&](int i) INL_LAMBDA {
    return _mm_loadh_pd(_mm_load_sd(at(i)), at(i + 1));
  };
#endif
#if defined(NODE_RANDOM_X64) && NODE_RANDOM_VECTOR_BYTES == 64
  __m512d x = _mm512_castpd128_pd512(two(0));
  x = _mm512_insertf64x2(x, two(2), 1);
  x = _mm512_insertf64x2(x, two(4), 2);
  r.v0 = (NativeD)_mm512_insertf64x2(x, two(6), 3);
#elif defined(NODE_RANDOM_X64) && NODE_RANDOM_VECTOR_BYTES == 32
#define V(i)                                                                   \
  r.v##i = (NativeD)_mm256_insertf128_pd(                                      \
      _mm256_castpd128_pd256(two(4 * i)), two(4 * i + 2), 1);
  EACH_PART(V)
#undef V
#else
#define V(i) r.v##i = NativeD{*at(2 * i), *at(2 * i + 1)};
  EACH_PART(V)
#undef V
#endif
  return r;
}
// For integers from 0 to 2^52 - 1.
INL U ToIndex(D x) {
  return (U)(x + 0x1p52) & 0xfffffffffffffull;
}

// The polynomials below are those of FreeBSD's msun (fdlibm).

// Finite, normal, positive arguments only.
INL D Log(D x) {
  U t = (U)x + (0x3ff0000000000000ull - 0x3fe6a09e00000000ull);
  D k = (D)((t >> 52) | 0x4330000000000000ull) - (0x1p52 + 1023.0);
  D f = (D)((t & 0xfffffffffffffull) + 0x3fe6a09e00000000ull) - 1.0;
  D s = f / (2.0 + f);
  D z = s * s;
  D w = z * z;
  D t1 = w * (3.999999999940941908e-01 +
              w * (2.222219843214978396e-01 + w * 1.531383769920937332e-01));
  D t2 =
      z * (6.666666666666735130e-01 +
           w * (2.857142874366239149e-01 +
                w * (1.818357216161805012e-01 + w * 1.479819860511658591e-01)));
  D h = 0.5 * f * f;
  return s * (h + (t1 + t2)) + k * 1.90821492927058770002e-10 - h + f +
         k * 6.93147180369123816490e-01;
}
// Overflows to infinity. Results that would be subnormal become zero.
INL D Exp(D a) {
  D x = Select(a < -708.0, Splat(-708), a);
  const M large = a > 709.0;
  const bool any_large = Any(large);
  if (any_large) [[unlikely]] {
    // The exponent of 2 would be out of range, exp(a) = e * exp(a - 1) is not.
    D y = Select(a < 710.0, a - 1.0, Splat(709));
    x = Select(large, y, x);
  }
  D t = x * 1.44269504088896338700e+00 + 0x1.8p52;
  D k = t - 0x1.8p52;
  D hi = x - k * 6.93147180369123816490e-01;
  D lo = k * 1.90821492927058770002e-10;
  D r = hi - lo;
  D z = r * r;
  D c = r - z * (1.66666666666666019037e-01 +
                 z * (-2.77777777770155933842e-03 +
                      z * (6.61375632143793436117e-05 +
                           z * (-1.65339022054652515390e-06 +
                                z * 4.13813679705723846039e-08))));
  D y = 1.0 + (r * c / (2.0 - c) - lo + hi);
  y = (D)((U)y + ((U)t << 52));
  if (any_large) [[unlikely]] {
    D z = Select(a > 709.782712893383973096,
                 Splat(__builtin_inf()),
                 y * 2.71828182845904523536);
    y = Select(large, z, y);
  }
  return Select(a < -708.0, Splat(0), y);
}
// scale * exp(x), also where exp(x) alone would overflow or underflow.
INL D ScaledExp(double scale, D x) {
  D r = scale * Exp(x);
  M extreme = Abs(x) > 700.0;
  if (Any(extreme)) [[unlikely]] {
    D y = Exp(0.25 * x);
    r = Select(extreme, scale * y * y * y * y, r);
  }
  return r;
}
// log(1 + x) / x for x > -1.
INL D Log1pOverX(D x) {
  M tiny = Abs(x) < 1e-8;
  D safe = Select(tiny, Splat(1), x);
  D u = 1.0 + safe;
  D r = (Log(u) - ((u - 1.0) - safe) / u) / safe;
  return Select(tiny, 1.0 - 0.5 * x, r);
}
// (exp(x) - 1) / x.
INL D Expm1OverX(D x) {
  M small = Abs(x) < 0.35;
  D s = Splat(1.0 / 14);
  for (int i = 13; i >= 2; i--) s = (1.0 + x * s) / static_cast<double>(i);
  D safe = Select(small, Splat(1), x);
  return Select(small, 1.0 + x * s, (Exp(safe) - 1.0) / safe);
}
// log(Gamma(x)) for x >= 1.
INL D LogGamma(D x) {
  M small = x < 8.0;
  D p = x * (x + 1.0) * (x + 2.0) * (x + 3.0) * (x + 4.0) * (x + 5.0) *
        (x + 6.0) * (x + 7.0);
  D y = Select(small, x + 8.0, x);
  D shift = Any(small)
                ? Select(small, Log(Select(small, p, Splat(1))), Splat(0))
                : Splat(0);
  D i = 1.0 / y;
  D z = i * i;
  D c =
      i *
      (1.0 / 12 +
       z * (-1.0 / 360 +
            z * (1.0 / 1260 + z * (-1.0 / 1680 +
                                   z * (1.0 / 1188 + z * (-691.0 / 360360))))));
  return (y - 0.5) * Log(y) - y + 0.91893853320467274178 + c - shift;
}
// sin and cos of 2 * pi * v for v in [0, 1).
INL void SinCos2Pi(D v, D* sine, D* cosine) {
  D t = v * 4.0 + 0x1.8p52;
  U j = (U)t;
  D x = (v - (t - 0x1.8p52) * 0.25) * 6.28318530717958647693;
  D z = x * x;
  D s = x + x * z *
                (-1.66666666666666324348e-01 +
                 z * (8.33333333332248946124e-03 +
                      z * (-1.98412698298579493134e-04 +
                           z * (2.75573137070700676789e-06 +
                                z * (-2.50507602534068634195e-08 +
                                     z * 1.58969099521155010221e-10)))));
  D c = 1.0 - 0.5 * z +
        z * z *
            (4.16666666666666019037e-02 +
             z * (-1.38888888888741095749e-03 +
                  z * (2.48015872894767294178e-05 +
                       z * (-2.75573143513906633035e-07 +
                            z * (2.08757232129817482790e-09 +
                                 z * -1.13596475577881948265e-11)))));
  U m = U(uint64_t{0}) - (j & 1);
  *sine = (D)((((U)c & m) | ((U)s & ~m)) ^ ((j & 2) << 62));
  *cosine = (D)((((U)s & m) | ((U)c & ~m)) ^ (((j + 1) & 2) << 62));
}

// The lower tail of the word r, with additional bits.
INL D TinyTail(Engine* e, U r) {
  return HalfOpen(r) + 0x1p-52 * Open(Next(e));
}
// (0, 1) from the word r. Values close to zero get additional bits from another
// word. Without them, the tails of distributions would end at a probability of
// 2^-53, for example at 8.6 standard deviations of a normal distribution.
INL D OpenTail(Engine* e, U r) {
  D u = Open(r);
  M tiny = u < 0x1p-12;
  if (Any(tiny)) [[unlikely]] {
    u = Select(tiny, TinyTail(e, r), u);
  }
  return u;
}
INL D ExponentialByInversion(Engine* e) {
  return -Log(OpenTail(e, Next(e)));
}
#ifdef NODE_RANDOM_SOURCE
INL D Exponential(Engine* e) {
  return ExponentialByInversion(e);
}
// With a high resolution close to zero.
INL D PreciseExponential(Engine* e) {
  U r = Next(e);
  D u = Open(r);
  D x = -Log(u);
  M tiny = u > 1.0 - 0x1p-12;
  if (Any(tiny)) {
    // This is 1 - u.
    D t = TinyTail(e, ~r);
    x = Select(tiny, t * Log1pOverX(-t), x);
  }
  return x;
}
#else
// Marsaglia and Tsang, "The ziggurat method for generating random variables".
// The area below a density is divided into layers of the same size. Nearly all
// points in these can be accepted with a single comparison. The position within
// a layer has 52 random bits, others select the layer and the sign.
struct ExponentialDensity {
  static INL_MEMBER D Position(Engine* e, U r) { return Open(r); }
  static INL_MEMBER const Ziggurat& Table() { return exponential_ziggurat; }
  static INL_MEMBER D Get(D x) { return Exp(-x); }
  static INL_MEMBER D Tail(Engine* e, M needed) {
    return kExponentialEdge + ExponentialByInversion(e);
  }
};
// With additional bits for values close to zero.
struct PreciseExponentialDensity : ExponentialDensity {
  static INL_MEMBER D Position(Engine* e, U r) { return OpenTail(e, r); }
};
struct NormalDensity {
  static INL_MEMBER D Position(Engine* e, U r) { return Open(r); }
  static INL_MEMBER const Ziggurat& Table() { return normal_ziggurat; }
  static INL_MEMBER D Get(D x) { return Exp(-0.5 * x * x); }
  static INL_MEMBER D Tail(Engine* e, M needed) {
    D result = Splat(0);
    do {
      D x = ExponentialByInversion(e) / Splat(kNormalEdge);
      M ok = (2.0 * ExponentialByInversion(e) > x * x) & needed;
      result = Select(ok, kNormalEdge + x, result);
      needed &= ~ok;
    } while (Any(needed));
    return result;
  }
};
// Continues where the first attempt was not successful.
template <typename Density>
static __attribute__((noinline)) D ZigguratSlow(Engine* e, U r, D x, M done) {
  const Ziggurat& z = Density::Table();
  D result = x;
  while (true) {
    U layer = r & uint64_t{kZigguratLayers - 1};
    M tail = (SmallToDouble(layer) == 0.0) & ~done;
    if (Any(tail)) {
      result = Select(tail, Density::Tail(e, tail), result);
      done |= tail;
    }
    Pair f = LoadPairs<1>(z.density, layer);
    M ok = (f.a + Open(Next(e)) * (f.b - f.a) < Density::Get(x)) & ~done;
    result = Select(ok, x, result);
    done |= ok;
    if (!Any(~done)) return result;
    r = Next(e);
    Pair edges = LoadPairs<1>(z.edge, r & uint64_t{kZigguratLayers - 1});
    x = Density::Position(e, r) * edges.a;
    ok = (x < edges.b) & ~done;
    result = Select(ok, x, result);
    done |= ok;
    if (!Any(~done)) return result;
  }
}
template <typename Density>
INL D ZigguratPositive(Engine* e, U r) {
  Pair edges =
      LoadPairs<1>(Density::Table().edge, r & uint64_t{kZigguratLayers - 1});
  D x = Density::Position(e, r) * edges.a;
  M ok = x < edges.b;
  if (Any(~ok)) [[unlikely]] {
    x = ZigguratSlow<Density>(e, r, x, ok);
  }
  return x;
}
INL D Exponential(Engine* e) {
  return ZigguratPositive<ExponentialDensity>(e, Next(e));
}
// With a high resolution close to zero.
INL D PreciseExponential(Engine* e) {
  return ZigguratPositive<PreciseExponentialDensity>(e, Next(e));
}
// The bit above those that select the layer.
INL D WithSign(D x, U r) {
  return (D)((U)x ^ ((r << (63 - kZigguratBits)) & 0x8000000000000000ull));
}
#endif
#ifdef NODE_RANDOM_SOURCE
// Box-Muller. Has no rejections, which could be endless if a source always
// returns the same value.
INL Pair Normals(Engine* e) {
  D r = Sqrt(2.0 * Exponential(e));
  D s, c;
  SinCos2Pi(HalfOpen(Next(e)), &s, &c);
  return {r * c, r * s};
}
#else
INL D Normal(Engine* e) {
  U r = Next(e);
  return WithSign(ZigguratPositive<NormalDensity>(e, r), r);
}
INL Pair Normals(Engine* e) {
  D a = Normal(e);
  D b = Normal(e);
  return {a, b};
}
#endif

// Counts how often a value was rejected.
struct Attempts {
#ifdef NODE_RANDOM_SOURCE
  // Sources that always return the same value are common in tests. They must
  // not lead to endless rejections. The most likely value is used instead. With
  // a source that is random, this many rejections in a row never happen.
  INL_MEMBER bool Exhausted() { return ++count == 128; }
  int count = 0;
#else
  INL_MEMBER bool Exhausted() { return false; }
#endif
};

// Marsaglia and Tsang, "A simple method for generating gamma variables".
struct GammaParams {
  explicit INL_MEMBER GammaParams(double shape)
      : boost(shape < 1), inverse(1.0 / shape) {
    d = Splat((boost ? shape + 1 : shape) - 1.0 / 3);
    c = 1.0 / Sqrt(9.0 * d);
  }
  bool boost;
  double inverse;
  D d;
  D c;
};
INL M GammaAttempt(Engine* e, const GammaParams& g, D x, D* out) {
  D v = 1.0 + g.c * x;
  M positive = v > 0.0;
  v = Select(positive, v * v * v, Splat(1));
  D u = Open(Next(e));
  D x2 = x * x;
  M ok = u < 1.0 - 0.0331 * x2 * x2;
  if (Any(~ok)) ok |= Log(u) < 0.5 * x2 + g.d * (1.0 - v + Log(v));
  *out = g.d * v;
  return ok & positive;
}
// The value is the result times exp(exponent). Without the exponent, values can
// be too small for a double if the shape is.
struct GammaParts {
  D value;
  D exponent;
};
INL GammaParts GammaFinishParts(Engine* e, const GammaParams& g, D x) {
  D result;
  M done = GammaAttempt(e, g, x, &result);
  Attempts attempts;
  while (Any(~done)) {
    if (attempts.Exhausted()) {
      result = Select(done, result, g.d);
      break;
    }
    D candidate;
    M ok = GammaAttempt(e, g, Normals(e).a, &candidate);
    result = Select(done, result, candidate);
    done |= ok;
  }
  D exponent = Splat(0);
  if (g.boost) exponent = -Exponential(e) * g.inverse;
  return {result, exponent};
}
// What gamma values with tiny shapes are proportional to depends on nothing but
// the ratio of the shapes. Avoids shapes with an inverse that is infinite.
INL void ScaleTiny(double* a, double* b) {
  while (*a < 0x1p-600 && *b < 0x1p-600) {
    *a *= 0x1p400;
    *b *= 0x1p400;
  }
  if (*a < 0x1p-900) *a = 0x1p-900;
  if (*b < 0x1p-900) *b = 0x1p-900;
}
INL D GammaFinish(Engine* e, const GammaParams& g, D x) {
  GammaParts parts = GammaFinishParts(e, g, x);
  return g.boost ? parts.value * Exp(parts.exponent) : parts.value;
}
INL Pair Gammas(Engine* e, const GammaParams& g) {
  Pair n = Normals(e);
  D a = GammaFinish(e, g, n.a);
  D b = GammaFinish(e, g, n.b);
  return {a, b};
}

// The logarithm of the probability of k in a Poisson distribution. The usual
// formula subtracts numbers that are much larger than the result, which is not
// accurate for large means. Loader, "Fast and accurate computation of binomial
// probabilities", has one that is.
constexpr double kLargeMean = 0x1p28;
// Below this, inversion would need more than 52 bits. The mean is then the
// probability of 1, and larger values are negligible.
constexpr double kTinyMean = 0x1p-40;
constexpr double kHalfLog2Pi = 0.91893853320467274178;
INL D LogPoissonSmall(D k, D mean, D log_mean) {
  return k * log_mean - mean - LogGamma(k + 1.0);
}
INL D LogPoissonLarge(D k, D mean) {
  D difference = k - mean;
  D v = difference / (k + mean);
  D z = v * v;
  // k * log(k / mean) + mean - k as a series. It is only accurate close to the
  // mean. Elsewhere, it is large enough for a probability of zero.
  D deviance = difference * v +
               2.0 * k * v * z *
                   (1.0 / 3 + z * (1.0 / 5 + z * (1.0 / 7 + z * (1.0 / 9))));
  D safe = Select(k < 1.0, Splat(1), k);
  return -deviance - 0.5 * Log(safe) - 1.0 / (12.0 * safe) - kHalfLog2Pi;
}

// Inversion for means below 10. Above that, PTRS from Hormann, "The
// transformed rejection method for generating Poisson random variables".
struct PoissonParams {
  explicit INL_MEMBER PoissonParams(D mean) {
    small = mean < 10.0;
    any_small = Any(small);
    any_large = Any(~small);
    huge = None();
    any_huge = false;
    if (any_small) {
      low = Select(small, mean, Splat(0));
      p0 = Exp(-low);
    }
    if (any_large) {
      mu = Select(small, Splat(10), mean);
      log_mu = Log(mu);
      b = 0.931 + 2.53 * Sqrt(mu);
      a = -0.059 + 0.02483 * b;
      log_inv_alpha = Log(1.1239 + 1.1328 / (b - 3.4));
      vr = 0.9277 - 3.6224 / (b - 2.0);
      huge = mu >= kLargeMean;
      any_huge = Any(huge);
    }
  }
  INL_MEMBER D LogProbability(D k) const {
    D result = LogPoissonSmall(k, mu, log_mu);
    if (any_huge) result = Select(huge, LogPoissonLarge(k, mu), result);
    return result;
  }
  M small;
  M huge;
  bool any_small;
  bool any_large;
  bool any_huge;
  D low, p0, mu, log_mu, a, b, log_inv_alpha, vr;
};
INL D Poisson(Engine* e, const PoissonParams& q) {
  D result = Splat(0);
  if (q.any_small) {
    U r = Next(e);
    D u = HalfOpen(r);
    D p = q.p0;
    M active = (u >= p) & q.small;
    M tiny = (q.low < kTinyMean) & q.small;
    if (Any(tiny)) {
      result = Select(tiny & (OpenTail(e, r) < q.low), Splat(1), result);
      active &= ~tiny;
    }
    for (double k = 1; k < 128 && Any(active); k++) {
      result = Select(active, Splat(k), result);
      u = u - p;
      p = p * q.low / k;
      active &= u >= p;
    }
  }
  if (q.any_large) {
    M done = q.small;
    Attempts attempts;
    do {
      if (attempts.Exhausted()) {
        result = Select(done, result, Floor(q.mu));
        break;
      }
      D u = Open(Next(e)) - 0.5;
      D v = Open(Next(e));
      D us = 0.5 - Abs(u);
      D k = Floor((2.0 * q.a / us + q.b) * u + q.mu + 0.43);
      M in_range = k >= 0.0;
      M ok = (us >= 0.07) & (v <= q.vr);
      if (Any(~(ok | done))) {
        D kk = Select(in_range, k, Splat(0));
        ok |= ~((us < 0.013) & (v > us)) &
              (Log(v) + q.log_inv_alpha - Log(q.a / (us * us) + q.b) <=
               q.LogProbability(kk));
      }
      ok &= in_range & ~done;
      result = Select(ok, k, result);
      done |= ok;
    } while (Any(~done));
  }
  return result;
}

// Inversion for n * p < 10, otherwise BTRS from Hormann, "The generation of
// binomial random variates".
struct BinomialParams {
  // The probabilities of successes and failures. Calculating the second one
  // here would not be accurate if it is tiny.
  INL_MEMBER BinomialParams(double trials, double success, double failure)
      : n(trials), flip(success > 0.5) {
    p = flip ? failure : success;
    odds = p / (1 - p);
    invert = n * p < 10;
    if (invert) {
      p0 = Exp(-n * p * Log1pOverX(Splat(-p)));
      return;
    }
    double spq = Sqrt(Splat(n * p * (1 - p)))[0];
    b = 1.15 + 2.53 * spq;
    a = -0.0873 + 0.0248 * b + 0.01 * p;
    c = n * p + 0.5;
    vr = 0.92 - 4.2 / b;
    alpha = (2.83 + 5.1 / b) * spq;
    log_odds = Log(Splat(odds))[0];
    m = Floor(Splat((n + 1) * p))[0];
    huge = n >= 2 * kLargeMean;
    if (huge) {
      // The number of successes and the number of failures as if both had a
      // Poisson distribution. Their sum is constant.
      mean = n * p;
      log_mean = Log(Splat(mean));
      h = LogProduct(Splat(m));
    } else {
      h = LogGamma(Splat(m + 1)) + LogGamma(Splat(n - m + 1));
    }
  }
  INL_MEMBER D LogProduct(D k) const {
    return (mean < kLargeMean ? LogPoissonSmall(k, Splat(mean), log_mean)
                              : LogPoissonLarge(k, Splat(mean))) +
           LogPoissonLarge(n - k, Splat(n * (1 - p)));
  }
  // Relative to the most likely value.
  INL_MEMBER D LogProbability(D k) const {
    if (huge) return LogProduct(k) - h;
    return h - LogGamma(k + 1.0) - LogGamma(n - k + 1.0) + (k - m) * log_odds;
  }
  double n;
  bool flip;
  bool invert;
  bool huge;
  double p, odds, a, b, c, vr, alpha, log_odds, m, mean;
  D p0, h, log_mean;
};
INL D Binomial(Engine* e, const BinomialParams& q) {
  D result = Splat(0);
  if (q.invert) {
    if (q.n * q.p < kTinyMean) {
      result = Select(OpenTail(e, Next(e)) < q.n * q.p, Splat(1), Splat(0));
      return q.flip ? q.n - result : result;
    }
    D u = HalfOpen(Next(e));
    D p = q.p0;
    M active = u >= p;
    for (double k = 1; k <= q.n && k < 128 && Any(active); k++) {
      result = Select(active, Splat(k), result);
      u = u - p;
      p = p * (q.odds * (q.n - k + 1) / k);
      active &= u >= p;
    }
  } else {
    M done = None();
    Attempts attempts;
    do {
      if (attempts.Exhausted()) {
        result = Select(done, result, Splat(q.m));
        break;
      }
      D u = Open(Next(e)) - 0.5;
      D v = Open(Next(e));
      D us = 0.5 - Abs(u);
      D k = Floor((2.0 * q.a / us + q.b) * u + q.c);
      M in_range = (k >= 0.0) & (k <= q.n);
      M ok = (us >= 0.07) & (v <= q.vr);
      if (Any(~(ok | done))) {
        D kk = Select(in_range, k, Splat(0));
        ok |=
            Log(v * q.alpha / (q.a / (us * us) + q.b)) <= q.LogProbability(kk);
      }
      ok &= in_range & ~done;
      result = Select(ok, k, result);
      done |= ok;
    } while (Any(~done));
  }
  return q.flip ? q.n - result : result;
}

// Hormann and Derflinger, "Rejection-inversion to generate variates from
// monotone discrete distributions".
struct ZipfParams {
  INL_MEMBER ZipfParams(double count, double exponent) : n(count), s(exponent) {
    x1 = Integral(Splat(1.5))[0] - 1;
    xn = Integral(Splat(n + 0.5))[0];
    cut = 2 - Inverse(Integral(Splat(2.5)) - Density(Splat(2)))[0];
    // Rounded up from e / 24.
    squeeze = 0.115 * s * (s + 1);
  }
  INL_MEMBER D Integral(D x) const {
    D l = Log(x);
    return Expm1OverX((1 - s) * l) * l;
  }
  INL_MEMBER D Density(D x) const { return Exp(-s * Log(x)); }
  INL_MEMBER D Inverse(D x) const {
    D t = x * (1 - s);
    t = Select(t < -1.0 + 0x1p-53, Splat(-1.0 + 0x1p-53), t);
    return Exp(Log1pOverX(t) * x);
  }
  double n, s, x1, xn, cut, squeeze;
};
INL D Zipf(Engine* e, const ZipfParams& q) {
  D result = Splat(1);
  M done = None();
  Attempts attempts;
  do {
    if (attempts.Exhausted()) break;
    D u = q.xn + Open(Next(e)) * (q.x1 - q.xn);
    D x = q.Inverse(u);
    D k = Floor(x + 0.5);
    k = Select(k < 1.0, Splat(1), Select(k > q.n, Splat(q.n), k));
    M ok = k - x <= q.cut;
    // The exact condition below is expensive. It rejects no more than the
    // lowest squeeze / (k - 0.5)^2 of [k - 0.5, k + 0.5] if k > s, which
    // follows from the error of the midpoint rule.
    D low = k - 0.5;
    ok |= (k >= q.s + 1.0) & ((0.5 - (k - x)) * low * low >= q.squeeze);
    if (Any(~(ok | done))) {
      // For large ranks, rounding errors would decide. The probability of a
      // rejection is negligible there.
      ok |= (k >= 0x1p32) | (u >= q.Integral(k + 0.5) - q.Density(k));
    }
    ok &= ~done;
    result = Select(ok, k, result);
    done |= ok;
  } while (Any(~done));
  return result;
}

// The same as Pick(), with more than 100 bits.
static __attribute__((noinline)) D PickExact(Engine* e,
                                             U r,
                                             const double* table,
                                             size_t n) {
  const U more = Next(e);
  double lanes[8];
  for (int i = 0; i < 8; i++) {
    const uint64_t high = (r[i] & ~uint64_t{0xfff}) | (more[i] >> 52);
    const uint64_t low = more[i] << 12;
    const uint64_t carry = MultiplyHigh(low, n);
    const uint64_t upper = high * n + carry;
    const uint64_t index = MultiplyHigh(high, n) + (upper < carry);
    const double position = static_cast<double>(upper) * 0x1p-64 +
                            static_cast<double>(low * n) * 0x1p-128;
    const double threshold = table[2 * index];
    // Rounding can result in a position of 1.
    lanes[i] = position < threshold || threshold >= 1
                   ? static_cast<double>(index)
                   : table[2 * index + 1];
  }
  D result;
  __builtin_memcpy(&result, lanes, sizeof(lanes));
  return result;
}
// Selects an index with the alias method. The table holds {threshold, alias}
// for each of them.
INL D Pick(Engine* e, const double* table, size_t n) {
  U r = Next(e);
  D x = HalfOpen(r) * static_cast<double>(n);
  D index = Floor(x);
  D position = x - index;
  Pair entry = LoadPairs<2>(table, ToIndex(index));
  // The resolution of the position is too low for tiny probabilities. All of
  // these have a threshold close to zero.
  M close = Abs(position - 0.5) > 0.5 - 0x1p-20;
  if (Any(close)) [[unlikely]] {
    return PickExact(e, r, table, n);
  }
  return Select(position < entry.a, index, entry.b);
}

#ifndef NODE_RANDOM_SOURCE
// For Zipf distributions with many ranks. These are divided into strips, see
// ZipfStrip. An alias table selects one of them as if all of its ranks were as
// likely as the first one. A rank within it is then accepted with a probability
// of (rank / first) ** -s, which is always close to 1.
struct ZipfStripParams {
  INL_MEMBER ZipfStripParams(double count, double exponent)
      : n(count), s(exponent) {
    // Less than the probability for any rank. Avoids most calls of Exp().
    squeeze = Exp(-s * Log(Splat(1 + 1.0 / kZipfStrips)))[0] * (1 - 1e-12);
  }
  double n, s, squeeze;
};
INL D ZipfStrips(Engine* e,
                 const ZipfStripParams& q,
                 const double* table,
                 size_t size) {
  constexpr int kBits = __builtin_ctz(kZipfStrips);
  // Except for the first ones, the numbers of the strips are the upper bits of
  // their first ranks, offset by a constant.
  constexpr uint64_t kOffset = uint64_t{1022 + kBits} * kZipfStrips + 1;
  D result = Splat(1);
  M done = None();
  do {
    D strip = Pick(e, table, size);
    U bits = ((U)(strip + 0x1p52) << (52 - kBits)) + (kOffset << (52 - kBits));
    U exponent = bits & 0x7ff0000000000000ull;
    M first = strip < kZipfStrips - 1.0;
    D low = Select(first, strip + 1.0, (D)bits);
    D width = Select(first, Splat(1), (D)(exponent - (uint64_t{kBits} << 52)));
    D rest = q.n - low + 1.0;
    width = Select(width < rest, width, rest);
    D k = low + Floor(HalfOpen(Next(e)) * width);
    D v = HalfOpen(Next(e));
    M ok = (v < q.squeeze) | (k == low);
    if (Any(~(ok | done))) ok |= v < Exp(-q.s * Log(k / low));
    ok &= ~done;
    result = Select(ok, k, result);
    done |= ok;
  } while (Any(~done));
  return result;
}
#endif

// For x in [-1, 1].
INL D Acos(D x) {
  constexpr double kPi = 3.14159265358979323846;
  D y = Abs(x);
  M large = y >= 0.5;
  D z = Select(large, 0.5 * (1.0 - y), x * x);
  D s = Select(large, Sqrt(z), x);
  D p = z * (1.66666666666666657415e-01 +
             z * (-3.25565818622400915405e-01 +
                  z * (2.01212532134862925881e-01 +
                       z * (-4.00555345006794114027e-02 +
                            z * (7.91534994289814532176e-04 +
                                 z * 3.47933107596021167570e-05)))));
  D q = 1.0 + z * (-2.40339491173441421878e+00 +
                   z * (2.02094576023350569471e+00 +
                        z * (-6.88283971605453293030e-01 +
                             z * 7.70381505559019352791e-02)));
  D r = s + s * (p / q);
  D outer = 2.0 * r;
  outer = Select(x < 0.0, kPi - outer, outer);
  return Select(large, outer, 0.5 * kPi - r);
}

// Best and Fisher, "Efficient simulation of the von Mises distribution".
struct VonMisesParams {
  explicit INL_MEMBER VonMisesParams(double concentration) : k(concentration) {
    if (k < 1e-5) {
      // The formula below suffers from cancellation.
      r = 1 / k + k;
      return;
    }
    const double tau = 1 + Sqrt(Splat(1 + 4 * k * k))[0];
    const double rho = (tau - Sqrt(Splat(2 * tau))[0]) / (2 * k);
    r = (1 + rho * rho) / (2 * rho);
  }
  double k;
  double r;
};
INL D VonMises(Engine* e, const VonMisesParams& q) {
  D cosine = Splat(1);
  U sign{uint64_t{0}};
  M done = None();
  Attempts attempts;
  do {
    if (attempts.Exhausted()) break;
    D s, z;
    U word = Next(e);
    SinCos2Pi(0.5 * Open(word << 1), &s, &z);
    D f = (1.0 + q.r * z) / (q.r + z);
    f = Select(f > 1.0, Splat(1), Select(f < -1.0, Splat(-1), f));
    D c = q.k * (q.r - f);
    D u = Open(Next(e));
    M ok = c * (2.0 - c) > u;
    if (Any(~(ok | done))) ok |= Log(c / u) + 1.0 >= c;
    ok &= ~done;
    cosine = Select(ok, f, cosine);
    sign = (U)Select(ok, (D)word, (D)sign);
    done |= ok;
  } while (Any(~done));
  return (D)((U)Acos(cosine) ^ ((sign >> 63) << 63));
}

// Uniform integers in [0, range), without bias.
INL D SmallInt(Engine* e, uint64_t range, uint64_t threshold) {
#ifdef NODE_RANDOM_SOURCE
  // Without rejections, see Attempts. The bias is less than 2^-20.
  return Floor(ToDouble(Next(e) >> 11) * 0x1p-53 * static_cast<double>(range));
#else
  // Lemire, "Fast random integer generation in an interval".
  U m = Multiply32(Next(e) >> 32, range);
  M bad = Less(m & 0xffffffffull, threshold);
  while (Any(bad)) {
    U r = Multiply32(Next(e) >> 32, range);
    m = (U)Select(bad, (D)r, (D)m);
    bad = Less(m & 0xffffffffull, threshold);
  }
  return SmallToDouble(m >> 32);
#endif
}
INL D LargeInt(Engine* e, uint64_t range, int shift) {
#ifdef NODE_RANDOM_SOURCE
  // Without rejections, see Attempts. Multiplies the range with a fraction of
  // 106 bits, the bias is less than 2^-52.
  const U high = Next(e);
  const U low = Next(e);
  uint64_t lanes[8];
  for (int i = 0; i < 8; i++) {
    const uint64_t word = high[i] | (low[i] >> 53);
    const uint64_t carry = MultiplyHigh(low[i] << 11, range);
    lanes[i] = MultiplyHigh(word, range) + (word * range + carry < carry);
  }
  U v;
  __builtin_memcpy(&v, lanes, sizeof(lanes));
  return ToDouble(v);
#else
  U v = Next(e) >> shift;
  M bad = ~Less(v, range);
  while (Any(bad)) {
    v = (U)Select(bad, (D)(Next(e) >> shift), (D)v);
    bad = ~Less(v, range);
  }
  return ToDouble(v);
#endif
}

template <typename F>
INL void Loop(SamplerState* state, double* out, size_t count, F&& f) {
  Engine e(state);
  for (size_t i = 0; i < count; i += kBlock) {
    Pair p = f(&e);
    __builtin_memcpy(out + i, &p.a, 64);
    __builtin_memcpy(out + i + 8, &p.b, 64);
  }
  e.Save(state);
}

// The function calls are sequenced, unlike function arguments.
#define EACH(expr)                                                             \
  Loop(state, out, count, [&](Engine* e) INL_LAMBDA -> Pair {                  \
    D first = (expr);                                                          \
    D second = (expr);                                                         \
    return {first, second};                                                    \
  })
#define PAIR(pair, x_expr)                                                     \
  Loop(state, out, count, [&](Engine* e) INL_LAMBDA -> Pair {                  \
    Pair n = (pair);                                                           \
    auto f = [&](D x) INL_LAMBDA -> D { return (x_expr); };                    \
    return {f(n.a), f(n.b)};                                                   \
  })

void Fill(SamplerState* state,
          const double* table,
          size_t table_size,
          double* out,
          size_t count) {
  const double a = state->params[0];
  const double b = state->params[1];
  const double c = state->params[2];
  switch (state->kind) {
    case kUniform: {
      const double width = b - a;
      if (a == 0 && b == 1) {
        EACH(HalfOpen53(Next(e)));
      } else {
        // Rounding can produce b itself. In narrow ranges that is common, and
        // half as likely as each value between a and b. So is a, for which only
        // values above it are rounded. Together they are as likely as others.
        const D lowest = Splat(a);
        EACH(({
          D x = a + width * HalfOpen53(Next(e));
          Select(x < b, x, lowest);
        }));
      }
      break;
    }
    case kInt: {
      const uint64_t range = static_cast<uint64_t>(b - a) + 1;
      if (range <= 0xffffffffull) {
        const uint64_t threshold = (uint64_t{1} << 32) % range;
        EACH(a + SmallInt(e, range, threshold));
      } else {
        const int shift = __builtin_clzll(range - 1);
        EACH(a + LargeInt(e, range, shift));
      }
      break;
    }
    case kNormal:
      PAIR(Normals(e), a + b * x);
      break;
    case kLogNormal:
      PAIR(Normals(e), Exp(a + b * x));
      break;
    case kExponential: {
      const double scale = 1 / a;
      // The inverse of a subnormal number can be infinite.
      if (a < 0x1p-1022) {
        EACH(Exponential(e) / a);
      } else {
        EACH(scale * Exponential(e));
      }
      break;
    }
    case kPareto: {
      const double inverse = 1 / b;
      EACH(ScaledExp(a, inverse * Exponential(e)));
      break;
    }
    case kWeibull: {
      const double inverse = 1 / b;
      EACH(ScaledExp(a, inverse * Log(PreciseExponential(e))));
      break;
    }
    case kCauchy:
      EACH(({
        D s, t;
        SinCos2Pi(0.5 * Open(Next(e)), &s, &t);
        a + b*(s / t);
      }));
      break;
    case kLogistic:
      EACH(({
        U r = Next(e);
        D u = Open(r);
        D x = Log(u / (1.0 - u));
        // The same as OpenTail(), but for both sides.
        M tiny = Abs(u - 0.5) > 0.5 - 0x1p-12;
        if (Any(tiny)) [[unlikely]] {
          D t = TinyTail(e, (U)Select(u < 0.5, (D)r, (D)~r));
          t = Log(t / (1.0 - t));
          x = Select(tiny, Select(u < 0.5, t, -t), x);
        }
        a + b* x;
      }));
      break;
    case kLaplace:
      EACH(({
        U r = Next(e);
#ifdef NODE_RANDOM_SOURCE
        a + b*(D)((U)Log(OpenTail(e, r << 1)) ^ ((r >> 63) << 63));
#else
        a + b* WithSign(ZigguratPositive<ExponentialDensity>(e, r), r);
#endif
      }));
      break;
    case kGumbel:
      // The long tail is where the exponential value is close to zero.
      EACH(a - b * Log(PreciseExponential(e)));
      break;
    case kRayleigh:
      EACH(a * Sqrt(2.0 * Exponential(e)));
      break;
    case kTriangular: {
      const double width = b - a;
      const double cut = (c - a) / width;
      const double rest = (b - c) / width;
      EACH(({
        D u = HalfOpen(Next(e));
        M lower = u < cut;
        D r = width * Sqrt(Select(lower, u * cut, (1.0 - u) * rest));
        Select(lower, a + r, b - r);
      }));
      break;
    }
    case kBernoulli:
      if (a < 0x1p-12) {
        // Tiny probabilities need more than 52 bits.
        EACH(Select(OpenTail(e, Next(e)) < a, Splat(1), Splat(0)));
      } else {
        EACH(Select(HalfOpen(Next(e)) < a, Splat(1), Splat(0)));
      }
      break;
    case kGeometric: {
      const double rate = a == 1 ? 0 : a * Log1pOverX(Splat(-a))[0];
      const double inverse = a == 1 ? 0 : 1 / rate;
      if (a < 0x1p-1022) {
        EACH(Floor(Exponential(e) / rate));
      } else {
        EACH(Floor(inverse * Exponential(e)));
      }
      break;
    }
    case kGamma: {
      const GammaParams g(a);
      if (g.boost && b > 1) {
        // The scale can make up for values that are too small for a double.
        Loop(state, out, count, [&](Engine* e) INL_LAMBDA -> Pair {
          Pair n = Normals(e);
          auto f = [&](D x) INL_LAMBDA -> D {
            GammaParts parts = GammaFinishParts(e, g, x);
            return Select(parts.exponent < -700.0,
                          parts.value * ScaledExp(b, parts.exponent),
                          b * (parts.value * Exp(parts.exponent)));
          };
          D first = f(n.a);
          D second = f(n.b);
          return {first, second};
        });
        break;
      }
      PAIR(Gammas(e, g), b * x);
      break;
    }
    case kLogGamma: {
      const GammaParams g(a);
      Loop(state, out, count, [&](Engine* e) INL_LAMBDA -> Pair {
        Pair n = Normals(e);
        auto f = [&](D x) INL_LAMBDA -> D {
          GammaParts parts = GammaFinishParts(e, g, x);
          return Log(parts.value) + parts.exponent;
        };
        D first = f(n.a);
        D second = f(n.b);
        return {first, second};
      });
      break;
    }
    case kChiSquared: {
      const GammaParams g(0.5 * a);
      PAIR(Gammas(e, g), 2.0 * x);
      break;
    }
    case kBeta: {
      if (a < 1 && b < 1) {
        // Both values can be too small for a double, their ratio is not.
        double alpha = a;
        double beta = b;
        ScaleTiny(&alpha, &beta);
        const GammaParams g(alpha);
        const GammaParams h(beta);
        Loop(state, out, count, [&](Engine* e) INL_LAMBDA -> Pair {
          Pair n = Normals(e);
          GammaParts x1 = GammaFinishParts(e, g, n.a);
          GammaParts x2 = GammaFinishParts(e, g, n.b);
          Pair m = Normals(e);
          GammaParts y1 = GammaFinishParts(e, h, m.a);
          GammaParts y2 = GammaFinishParts(e, h, m.b);
          auto f = [&](GammaParts x, GammaParts y) INL_LAMBDA -> D {
            return 1.0 /
                   (1.0 + y.value / x.value * Exp(y.exponent - x.exponent));
          };
          return {f(x1, y1), f(x2, y2)};
        });
        break;
      }
      const GammaParams g(a);
      const GammaParams h(b);
      // The sum could be too large for a double.
      const double scale = a > 1e300 || b > 1e300 ? 0x1p-8 : 1;
      Loop(state, out, count, [&](Engine* e) INL_LAMBDA -> Pair {
        Pair x = Gammas(e, g);
        Pair y = Gammas(e, h);
        if (scale != 1) {
          x = {scale * x.a, scale * x.b};
          y = {scale * y.a, scale * y.b};
        }
        return {x.a / (x.a + y.a), x.b / (x.b + y.b)};
      });
      break;
    }
    case kStudentT: {
      // Less than this makes no difference, all values are infinite.
      const double freedom = a > 0x1p-900 ? a : 0x1p-900;
      const GammaParams g(0.5 * freedom);
      if (g.boost) {
        Loop(state, out, count, [&](Engine* e) INL_LAMBDA -> Pair {
          Pair n = Normals(e);
          Pair m = Normals(e);
          auto f = [&](D n, D m) INL_LAMBDA -> D {
            GammaParts x = GammaFinishParts(e, g, m);
            return n * Sqrt(0.5 / x.value) *
                   Exp(-0.5 * x.exponent + 0.5 * Log(Splat(freedom)));
          };
          D first = f(n.a, m.a);
          D second = f(n.b, m.b);
          return {first, second};
        });
        break;
      }
      Loop(state, out, count, [&](Engine* e) INL_LAMBDA -> Pair {
        Pair n = Normals(e);
        Pair x = Gammas(e, g);
        return {n.a * Sqrt(0.5 * a / x.a), n.b * Sqrt(0.5 * a / x.b)};
      });
      break;
    }
    case kFisherF: {
      double freedom1 = a;
      double freedom2 = b;
      // With tiny parameters, all values are zero or infinite. How many of each
      // there are depends on nothing but the ratio of the parameters.
      ScaleTiny(&freedom1, &freedom2);
      const GammaParams g(0.5 * freedom1);
      const GammaParams h(0.5 * freedom2);
      if (g.boost || h.boost) {
        // Divides by the degrees of freedom, where it cannot overflow.
        auto divide = [&](GammaParts x, const GammaParams& g, double freedom)
                          INL_LAMBDA -> GammaParts {
          if (g.boost) return {x.value, x.exponent - Log(Splat(freedom))};
          return {x.value / freedom, x.exponent};
        };
        Loop(state, out, count, [&](Engine* e) INL_LAMBDA -> Pair {
          Pair n = Normals(e);
          GammaParts x1 = GammaFinishParts(e, g, n.a);
          GammaParts x2 = GammaFinishParts(e, g, n.b);
          Pair m = Normals(e);
          GammaParts y1 = GammaFinishParts(e, h, m.a);
          GammaParts y2 = GammaFinishParts(e, h, m.b);
          auto f = [&](GammaParts x, GammaParts y) INL_LAMBDA -> D {
            x = divide(x, g, freedom1);
            y = divide(y, h, freedom2);
            return x.value / y.value * Exp(x.exponent - y.exponent);
          };
          return {f(x1, y1), f(x2, y2)};
        });
        break;
      }
      if (a > 1e300 || b > 1e300) {
        // The ratio below, or its product with a value, could overflow.
        Loop(state, out, count, [&](Engine* e) INL_LAMBDA -> Pair {
          Pair x = Gammas(e, g);
          Pair y = Gammas(e, h);
          return {(x.a / a) / (y.a / b), (x.b / a) / (y.b / b)};
        });
        break;
      }
      const double ratio = b / a;
      Loop(state, out, count, [&](Engine* e) INL_LAMBDA -> Pair {
        Pair x = Gammas(e, g);
        Pair y = Gammas(e, h);
        return {ratio * x.a / y.a, ratio * x.b / y.b};
      });
      break;
    }
    case kPoisson: {
      const PoissonParams q(Splat(a));
      EACH(Poisson(e, q));
      break;
    }
    case kBinomial: {
      const BinomialParams q(a, b, 1 - b);
      EACH(Binomial(e, q));
      break;
    }
    case kNegativeBinomial: {
      const GammaParams g(a);
      Loop(state, out, count, [&](Engine* e) INL_LAMBDA -> Pair {
        Pair x = Gammas(e, g);
        auto f = [&](D x) INL_LAMBDA -> D {
          D mean = x * (1 - b) / b;
          // The standard deviation is much less than the precision of the mean.
          M exact = mean < 0x1p120;
          D count = Poisson(e, PoissonParams(Select(exact, mean, Splat(0))));
          return Select(exact, count, mean);
        };
        D first = f(x.a);
        D second = f(x.b);
        return {first, second};
      });
      break;
    }
    case kZipf: {
      const ZipfParams q(a, b);
      EACH(Zipf(e, q));
      break;
    }
    case kVonMises: {
      constexpr double kTwoPi = 6.28318530717958647693;
      const VonMisesParams q(b);
      auto wrap = [&](D x) INL_LAMBDA -> D {
        x = a + x;
        return x - kTwoPi * Floor(x / kTwoPi + 0.5);
      };
      if (b < 1e-8) {
        EACH(wrap(kTwoPi * (Open(Next(e)) - 0.5)));
      } else if (b > 1e6) {
        const double deviation = (1.0 / Sqrt(Splat(b)))[0];
        PAIR(Normals(e), wrap(deviation * x));
      } else {
        EACH(wrap(VonMises(e, q)));
      }
      break;
    }
    case kEmpirical: {
      // The table holds the values, which are sorted if a is not zero.
      const size_t n = table_size;
      const double last = static_cast<double>(n - 1);
      if (a != 0 && n > 1) {
        EACH(({
          D x = HalfOpen(Next(e)) * last;
          D index = Floor(x);
          Pair p = LoadPairs<1>(table, ToIndex(index));
          p.a + (x - index) * (p.b - p.a);
        }));
      } else {
        EACH(LoadValues(
            table, ToIndex(Floor(HalfOpen(Next(e)) * static_cast<double>(n)))));
      }
      break;
    }
    case kMapped: {
      // An alias table, followed by the values that the indexes stand for.
      const size_t n = table_size / 3;
      EACH(LoadValues(table + 2 * n, ToIndex(Pick(e, table, n))));
      break;
    }
    case kIrwinHall: {
      // The sum of a uniform values divided by b. A fractional part of a is the
      // weight of one more value.
      const double whole = Floor(Splat(a))[0];
      const double fraction = a - whole;
      EACH(({
        D sum = Splat(0);
        for (double i = 0; i < whole; i++) sum = sum + HalfOpen(Next(e));
        if (fraction > 0) sum = sum + fraction * HalfOpen(Next(e));
        sum / b;
      }));
      break;
    }
    case kTable: {
      // The value of index 0 is a.
      const size_t n = table_size / 2;
      EACH(a + Pick(e, table, n));
      break;
    }
#ifndef NODE_RANDOM_SOURCE
    case kZipfStripTable: {
      const ZipfStripParams q(a, b);
      const size_t n = table_size / 2;
      EACH(ZipfStrips(e, q, table, n));
      break;
    }
#endif
    default:
      UNREACHABLE();
  }
}

#ifndef NODE_RANDOM_SOURCE
// Random bytes. The words are little-endian on every platform.
void FillBytes(SamplerState* state, uint8_t* out, size_t size) {
  Engine e(state);
  while (size > 0) {
    U words = Next(&e);
    if constexpr (IsBigEndian()) {
      uint64_t lanes[8];
      __builtin_memcpy(lanes, &words, 64);
      for (uint64_t& lane : lanes) lane = __builtin_bswap64(lane);
      __builtin_memcpy(&words, lanes, 64);
    }
    if (size < 64) {
      __builtin_memcpy(out, &words, size);
      break;
    }
    __builtin_memcpy(out, &words, 64);
    out += 64;
    size -= 64;
  }
  e.Save(state);
}
#endif

#ifdef NODE_RANDOM_MULTINOMIAL
// Generates n counts. There are two probabilities for each of them, one for the
// category and one for all of those behind it. They add up to 1.
void Multinomial(SamplerState* state,
                 const double* probabilities,
                 size_t n,
                 double trials,
                 double* out) {
  Engine e(state);
  for (size_t i = 0; i < n; i++) {
    const double p = probabilities[2 * i];
    const double rest = probabilities[2 * i + 1];
    double count = 0;
    if (p > 0 && rest == 0) {
      count = trials;
    } else if (p > 0 && trials > 0) {
      count = Binomial(&e, BinomialParams(trials, p, rest))[0];
    }
    out[i] = count;
    trials -= count;
  }
  e.Save(state);
}
#endif

#undef EACH_PART
#undef EACH
#undef PAIR
#undef INL
