#include "env-inl.h"
#include "node_binding.h"
#include "node_debug.h"
#include "node_errors.h"
#include "node_external_reference.h"
#include "util-inl.h"
#include "uv.h"
#include "v8.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>

#if defined(__x86_64__) || defined(_M_X64)
#define NODE_RANDOM_X64 1
#include <immintrin.h>
#ifdef _WIN32
#include <intrin.h>
#endif
#endif

namespace node {
namespace random {

using v8::ArrayBuffer;
using v8::ArrayBufferView;
using v8::BigInt;
using v8::CFunction;
using v8::CFunctionInfo;
using v8::Context;
using v8::FastApiCallbackOptions;
using v8::Float64Array;
using v8::Function;
using v8::FunctionCallbackInfo;
using v8::HandleScope;
using v8::Isolate;
using v8::Local;
using v8::Number;
using v8::Object;
using v8::Uint32;
using v8::Uint8Array;
using v8::Undefined;
using v8::Value;

#define RANDOM_KINDS(V)                                                        \
  V(Uniform)                                                                   \
  V(Int)                                                                       \
  V(Normal)                                                                    \
  V(LogNormal)                                                                 \
  V(Exponential)                                                               \
  V(Pareto)                                                                    \
  V(Weibull)                                                                   \
  V(Cauchy)                                                                    \
  V(Logistic)                                                                  \
  V(Laplace)                                                                   \
  V(Gumbel)                                                                    \
  V(Rayleigh)                                                                  \
  V(Triangular)                                                                \
  V(Bernoulli)                                                                 \
  V(Geometric)                                                                 \
  V(Gamma)                                                                     \
  V(LogGamma)                                                                  \
  V(ChiSquared)                                                                \
  V(Beta)                                                                      \
  V(StudentT)                                                                  \
  V(FisherF)                                                                   \
  V(Poisson)                                                                   \
  V(Binomial)                                                                  \
  V(NegativeBinomial)                                                          \
  V(Zipf)                                                                      \
  V(VonMises)                                                                  \
  V(Hypergeometric)                                                            \
  V(Multinomial)                                                               \
  V(Empirical)                                                                 \
  V(Mapped)                                                                    \
  V(IrwinHall)                                                                 \
  V(Table)                                                                     \
  V(ZipfStripTable)

enum Kind : uint32_t {
#define V(name) k##name,
  RANDOM_KINDS(V)
#undef V
      kKindCount
};

// Samples are always generated in multiples of this.
constexpr size_t kBlock = 16;

// Lives in a Uint8Array that is owned by the JavaScript sampler.
struct SamplerState {
  uint32_t key[8];
  uint64_t stream;
  // The number of the next block.
  uint64_t counter;
  double params[3];
  uint32_t kind;
  uint32_t reserved;
};
// JavaScript places doubles behind it.
static_assert(sizeof(SamplerState) % sizeof(double) == 0);

static uint64_t Mix(uint64_t z) {
  z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
  z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
  return z ^ (z >> 31);
}

// The upper half of the product.
static inline uint64_t MultiplyHigh(uint64_t a, uint64_t b) {
  const uint64_t a0 = a & 0xffffffff;
  const uint64_t a1 = a >> 32;
  const uint64_t b0 = b & 0xffffffff;
  const uint64_t b1 = b >> 32;
  const uint64_t middle = a1 * b0 + ((a0 * b0) >> 32);
  const uint64_t other = a0 * b1 + (middle & 0xffffffff);
  return a1 * b1 + (middle >> 32) + (other >> 32);
}

static uint8_t* ViewData(Local<Value> value) {
  Local<ArrayBufferView> view = value.As<ArrayBufferView>();
  return static_cast<uint8_t*>(view->GetBuffer()->Data()) + view->ByteOffset();
}

// The number of values that are requested from a JavaScript source at once.
constexpr size_t kSourceValues = 64;

// Provides random words that come from a JavaScript function. The values array
// holds kSourceValues values followed by the position of the next one, so that
// nothing is lost between calls.
class WordSource {
 public:
  WordSource(Isolate* isolate,
             Local<Float64Array> values,
             Local<Function> refill)
      : isolate_(isolate),
        array_(values),
        refill_(refill),
        values_(reinterpret_cast<double*>(ViewData(values))) {}

  const uint64_t* Take() {
    if (!failed_ && values_[kSourceValues] >= kSourceValues) Refill();
    if (failed_) {
      // The position does not change, so the next call starts with a refill.
      for (uint64_t& word : words_) {
        word = Mix(++fallback_ * 0x9e3779b97f4a7c15ull);
      }
      return words_;
    }
    size_t position = static_cast<size_t>(values_[kSourceValues]);
    for (size_t i = 0; i < 8; i++) {
      words_[i] = static_cast<uint64_t>(values_[position + i] * 0x1p53) << 11;
    }
    values_[kSourceValues] = static_cast<double>(position + 8);
    return words_;
  }

  bool failed() const { return failed_; }

 private:
  // The array remains empty until the function has returned, which matters if
  // it throws or uses the same sampler.
  void Refill() {
    HandleScope handle_scope(isolate_);
    Local<Value> argument = array_;
    // The kernels cannot be interrupted. After an exception, they run to
    // completion using other words, and the caller discards the result.
    failed_ = refill_
                  ->Call(isolate_->GetCurrentContext(),
                         Undefined(isolate_),
                         1,
                         &argument)
                  .IsEmpty();
    if (!failed_) values_[kSourceValues] = 0;
  }

  Isolate* isolate_;
  Local<Float64Array> array_;
  Local<Function> refill_;
  double* values_;
  uint64_t words_[8];
  uint64_t fallback_ = 0;
  bool failed_ = false;
};

struct SourceState : SamplerState {
  WordSource* source;
};

// Larger alias tables take more than 1 MiB, and too long to build.
constexpr size_t kMaxTableEntries = 1 << 16;
// There is no other algorithm for hypergeometric distributions. This is enough
// for populations of up to 2^31.
constexpr size_t kMaxHypergeometricEntries = 1 << 19;

// Zipf distributions with more ranks than this use a table of strips instead of
// ranks. The first ranks have strips of their own. After that, the number of
// ranks per strip doubles whenever the rank does, and there are kZipfStrips
// strips until that happens.
constexpr size_t kMaxZipfEntries = kMaxTableEntries;
constexpr uint32_t kZipfStrips = 128;

struct ZipfStrip {
  // The number of the strip that contains a rank.
  static size_t Find(double rank) {
    size_t octave = 0;
    for (; rank >= 2 * kZipfStrips; rank /= 2) octave++;
    return octave * kZipfStrips + static_cast<size_t>(rank) - 1;
  }
  explicit ZipfStrip(size_t index) {
    const size_t i = index + 1;
    const size_t octave = i < kZipfStrips ? 0 : i / kZipfStrips - 1;
    width = static_cast<double>(uint64_t{1} << octave);
    first = static_cast<double>(i - octave * kZipfStrips) * width;
  }
  double first;
  double width;
};

// Tables for the ziggurat method. Layer 0 is the one with the tail. Layer i is
// between edge[i] and zero, and between density[i] and density[i + 1].
constexpr int kZigguratBits = 10;
constexpr int kZigguratLayers = 1 << kZigguratBits;
struct Ziggurat {
  double edge[kZigguratLayers + 1];
  double density[kZigguratLayers + 1];
};
static Ziggurat normal_ziggurat;
static Ziggurat exponential_ziggurat;
// Where the tail begins, and the area of each layer. These are the solutions
// for which the last layer ends at a density of 1.
constexpr double kNormalEdge = 4.0388498461095045227144;
constexpr double kNormalArea = 0.001226324646353088072885;
constexpr double kExponentialEdge = 9.2561645442655436866975;
constexpr double kExponentialArea = 0.000979678990662020916836;

// The output has to be the same with and without FMA instructions.
#if defined(__clang__)
#pragma clang fp contract(off)
#elif defined(__GNUC__)
#pragma GCC push_options
#pragma GCC optimize("O3", "fp-contract=off")
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpsabi"
#endif

#define INL_MEMBER inline __attribute__((always_inline))
#define INL_LAMBDA __attribute__((always_inline))

namespace baseline {
#define NODE_RANDOM_MULTINOMIAL
#define NODE_RANDOM_VECTOR_BYTES 16
#include "node_random_kernels.h"  // NOLINT(build/include)
#undef NODE_RANDOM_VECTOR_BYTES
#undef NODE_RANDOM_MULTINOMIAL
}  // namespace baseline

// The time is spent in the JavaScript function, so one instruction set will do,
// and it is optimized for size.
#undef INL_MEMBER
#undef INL_LAMBDA
#define INL_MEMBER inline
#define INL_LAMBDA
#if !defined(__clang__) && defined(__GNUC__)
#pragma GCC push_options
#pragma GCC optimize("Os", "fp-contract=off")
#endif
namespace source {
#define NODE_RANDOM_MULTINOMIAL
#define NODE_RANDOM_SOURCE
#define NODE_RANDOM_VECTOR_BYTES 16
#include "node_random_kernels.h"  // NOLINT(build/include)
#undef NODE_RANDOM_VECTOR_BYTES
#undef NODE_RANDOM_SOURCE
#undef NODE_RANDOM_MULTINOMIAL
}  // namespace source
#if !defined(__clang__) && defined(__GNUC__)
#pragma GCC pop_options
#endif
#undef INL_MEMBER
#undef INL_LAMBDA
#define INL_MEMBER inline __attribute__((always_inline))
#define INL_LAMBDA __attribute__((always_inline))

// The code that builds tables has to be reproducible as well, which is why it
// is here and does not use libm.

template <typename Density, typename Inverse>
static void BuildZiggurat(Ziggurat* ziggurat,
                          double edge,
                          double area,
                          const Density& density,
                          const Inverse& inverse) {
  double y = density(edge);
  ziggurat->edge[0] = area / y;
  ziggurat->density[0] = 0;
  for (int i = 1; i < kZigguratLayers; i++) {
    ziggurat->edge[i] = edge;
    ziggurat->density[i] = y;
    y += area / edge;
    if (i + 1 < kZigguratLayers) edge = inverse(y);
  }
  ziggurat->edge[kZigguratLayers] = 0;
  ziggurat->density[kZigguratLayers] = 1;
}

static bool BuildZiggurats() {
  BuildZiggurat(
      &normal_ziggurat,
      kNormalEdge,
      kNormalArea,
      [](double x) { return baseline::Exp(baseline::D(-0.5 * x * x))[0]; },
      [](double y) {
        return baseline::Sqrt(-2.0 * baseline::Log(baseline::D(y)))[0];
      });
  BuildZiggurat(
      &exponential_ziggurat,
      kExponentialEdge,
      kExponentialArea,
      [](double x) { return baseline::Exp(baseline::D(-x))[0]; },
      [](double y) { return -baseline::Log(baseline::D(y))[0]; });
  return true;
}

// Vose's alias method.
static void BuildAliasTable(std::vector<double>* weights, double* table) {
  const size_t n = weights->size();
  double sum = 0;
  for (double weight : *weights) sum += weight;
  std::vector<uint32_t> stack(n);
  size_t small = 0;
  size_t large = n;
  for (size_t i = 0; i < n; i++) {
    double& weight = (*weights)[i];
    weight = weight / sum * static_cast<double>(n);
    // What is not assigned below differs from 1 only by rounding errors.
    table[2 * i] = 1;
    table[2 * i + 1] = 0;
    stack[weight < 1 ? small++ : --large] = i;
  }
  while (small > 0 && large < n) {
    const uint32_t low = stack[--small];
    const uint32_t high = stack[large];
    table[2 * low] = (*weights)[low];
    table[2 * low + 1] = high;
    (*weights)[high] -= 1 - (*weights)[low];
    if ((*weights)[high] < 1) {
      large++;
      stack[small++] = high;
    }
  }
}

// Collects the weights of a unimodal distribution relative to that of its mode,
// up(k) being p(k + 1) / p(k). Stops where the weights are far below the
// resolution of the generator. Returns false if there are too many of them.
template <typename Up>
static bool CollectWeights(double mode,
                           double last,
                           const Up& up,
                           double* first,
                           std::vector<double>* weights,
                           size_t limit = kMaxTableEntries) {
  constexpr double kNegligible = 0x1p-70;
  double p = 1;
  double k = mode;
  while (k > 0) {
    p /= up(k - 1);
    if (p < kNegligible) break;
    k--;
    weights->push_back(p);
    if (weights->size() > limit) return false;
  }
  *first = k;
  std::reverse(weights->begin(), weights->end());
  weights->push_back(1);
  p = 1;
  for (k = mode; k < last; k++) {
    p *= up(k);
    if (p < kNegligible) break;
    weights->push_back(p);
    if (weights->size() > limit) return false;
  }
  return true;
}

static bool GetWeights(const SamplerState& state,
                       double* first,
                       std::vector<double>* weights) {
  constexpr double kNoLimit = 0x1p53;
  const double a = state.params[0];
  const double b = state.params[1];
  switch (state.kind) {
    case kPoisson:
      return CollectWeights(
          std::floor(a),
          kNoLimit,
          [&](double k) { return a / (k + 1); },
          first,
          weights);
    case kBinomial: {
      const bool flip = b > 0.5;
      const double p = flip ? 1 - b : b;
      const double odds = p / (1 - p);
      if (!CollectWeights(
              std::min(a, std::floor((a + 1) * p)),
              a,
              [&](double k) { return (a - k) / (k + 1) * odds; },
              first,
              weights)) {
        return false;
      }
      if (flip) {
        *first = a - (*first + static_cast<double>(weights->size() - 1));
        std::reverse(weights->begin(), weights->end());
      }
      return true;
    }
    case kNegativeBinomial:
      return CollectWeights(
          a > 1 ? std::floor((a - 1) * (1 - b) / b) : 0,
          kNoLimit,
          [&](double k) { return (k + a) / (k + 1) * (1 - b); },
          first,
          weights);
    case kHypergeometric: {
      // a is the population, b the successes in it, and n the draws.
      const double n = state.params[2];
      return CollectWeights(
          std::floor((n + 1) * (b + 1) / (a + 2)),
          std::min(b, n),
          [&](double k) {
            return (b - k) * (n - k) / ((k + 1) * (a - b - n + k + 1));
          },
          first,
          weights,
          kMaxHypergeometricEntries);
    }
    case kZipf: {
      const bool strips = a > static_cast<double>(kMaxZipfEntries);
      const size_t n = strips ? ZipfStrip::Find(a) + 1 : static_cast<size_t>(a);
      weights->resize((n + 7) / 8 * 8);
      for (size_t i = 0; i < n; i += 8) {
        double ranks[8];
        double widths[8];
        for (size_t j = 0; j < 8; j++) {
          ranks[j] = static_cast<double>(i + j + 1);
          widths[j] = 1;
          if (strips) {
            const ZipfStrip strip(i + j);
            ranks[j] = strip.first;
            // The last strip can be incomplete.
            widths[j] = std::min(strip.width, a - strip.first + 1);
          }
        }
        baseline::D rank;
        baseline::D width;
        memcpy(&rank, ranks, sizeof(ranks));
        memcpy(&width, widths, sizeof(widths));
        const baseline::D weight =
            width * baseline::Exp(-b * baseline::Log(rank));
        memcpy(weights->data() + i, &weight, sizeof(ranks));
      }
      weights->resize(n);
      *first = 1;
      return true;
    }
    default:
      UNREACHABLE();
  }
}

#ifdef NODE_RANDOM_X64
#if defined(__clang__)
#pragma clang attribute push(__attribute__((target("avx2"))),                  \
                             apply_to = function)
#else
#pragma GCC push_options
#pragma GCC target("avx2")
#endif
namespace avx2 {
#define NODE_RANDOM_VECTOR_BYTES 32
#include "node_random_kernels.h"  // NOLINT(build/include)
#undef NODE_RANDOM_VECTOR_BYTES
}  // namespace avx2
#if defined(__clang__)
#pragma clang attribute pop
#pragma clang attribute push(                                                  \
    __attribute__((target("avx512f,avx512dq,avx512vl"))), apply_to = function)
#else
#pragma GCC pop_options
#pragma GCC push_options
#pragma GCC target("avx512f,avx512dq,avx512vl")
#endif
namespace avx512 {
#define NODE_RANDOM_VECTOR_BYTES 64
#include "node_random_kernels.h"  // NOLINT(build/include)
#undef NODE_RANDOM_VECTOR_BYTES
}  // namespace avx512
#if defined(__clang__)
#pragma clang attribute pop
#else
#pragma GCC pop_options
#endif
#endif  // x64

#if !defined(__clang__) && defined(__GNUC__)
#pragma GCC diagnostic pop
#pragma GCC pop_options
#endif

using FillFunction =
    void (*)(SamplerState*, const double*, size_t, double*, size_t);

enum class Isa : uint32_t { kBaseline, kAvx2, kAvx512 };

#if defined(NODE_RANDOM_X64) && defined(_WIN32)
// __builtin_cpu_supports() needs compiler-rt, which clang-cl does not link.
static Isa DetectIsa() {
  int info[4];  // eax, ebx, ecx, edx
  __cpuid(info, 0);
  if (info[0] < 7) return Isa::kBaseline;
  __cpuid(info, 1);
  constexpr int kOsxsaveAndAvx = (1 << 27) | (1 << 28);
  if ((info[2] & kOsxsaveAndAvx) != kOsxsaveAndAvx) return Isa::kBaseline;
  // The operating system has to save the wide registers as well.
  const uint64_t xcr0 = _xgetbv(0);
  if ((xcr0 & 0x06) != 0x06) return Isa::kBaseline;
  __cpuidex(info, 7, 0);
  const uint32_t features = static_cast<uint32_t>(info[1]);
  constexpr uint32_t kAvx2 = 1u << 5;
  constexpr uint32_t kAvx512 = (1u << 16) | (1u << 17) | (1u << 31);  // F DQ VL
  if ((xcr0 & 0xe6) == 0xe6 && (features & kAvx512) == kAvx512) {
    return Isa::kAvx512;
  }
  return (features & kAvx2) != 0 ? Isa::kAvx2 : Isa::kBaseline;
}
#else
static Isa DetectIsa() {
#ifdef NODE_RANDOM_X64
  __builtin_cpu_init();
  if (__builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512dq") &&
      __builtin_cpu_supports("avx512vl")) {
    return Isa::kAvx512;
  }
  if (__builtin_cpu_supports("avx2")) return Isa::kAvx2;
#endif
  return Isa::kBaseline;
}
#endif

static FillFunction GetFill(Isa isa) {
  // Built when they are needed for the first time, on any thread.
  [[maybe_unused]] static const bool has_ziggurats = BuildZiggurats();
#ifdef NODE_RANDOM_X64
  if (isa == Isa::kAvx512) return avx512::Fill;
  if (isa == Isa::kAvx2) return avx2::Fill;
#endif
  return baseline::Fill;
}

// The key is the seed as a big-endian integer of 256 bits.
static void SeedEngine(SamplerState* state, uint64_t seed, uint64_t stream) {
  memset(state->key, 0, sizeof(state->key));
  state->key[6] = __builtin_bswap32(static_cast<uint32_t>(seed >> 32));
  state->key[7] = __builtin_bswap32(static_cast<uint32_t>(seed));
  state->stream = stream;
  state->counter = 0;
}

static void InitImpl(Local<Value> target,
                     uint32_t kind,
                     uint64_t seed,
                     double stream_value,
                     double a,
                     double b,
                     double c) {
  CHECK(target->IsUint8Array());
  CHECK_EQ(target.As<Uint8Array>()->ByteLength(), sizeof(SamplerState));
  CHECK_LT(kind, kKindCount);
  CHECK_GE(stream_value, 0);
  const uint64_t stream = static_cast<uint64_t>(stream_value);
  SamplerState state{};
  state.kind = kind;
  state.params[0] = a;
  state.params[1] = b;
  state.params[2] = c;
  SeedEngine(&state, seed, stream);
  memcpy(ViewData(target), &state, sizeof(state));
}

// init(state, kind, seed, stream, a, b, c)
static void Init(const FunctionCallbackInfo<Value>& args) {
  CHECK_EQ(args.Length(), 7);
  CHECK(args[1]->IsUint32());
  CHECK(args[2]->IsBigInt());
  CHECK(args[3]->IsNumber());
  CHECK(args[4]->IsNumber());
  CHECK(args[5]->IsNumber());
  CHECK(args[6]->IsNumber());
  InitImpl(args[0],
           args[1].As<Uint32>()->Value(),
           args[2].As<BigInt>()->Uint64Value(),
           args[3].As<Number>()->Value(),
           args[4].As<Number>()->Value(),
           args[5].As<Number>()->Value(),
           args[6].As<Number>()->Value());
}

static void FastInit(Local<Value> receiver,
                     Local<Value> state,
                     uint32_t kind,
                     uint64_t seed,
                     double stream,
                     double a,
                     double b,
                     double c,
                     // NOLINTNEXTLINE(runtime/references)
                     FastApiCallbackOptions& options) {
  TRACK_V8_FAST_API_CALL("random.init");
  HandleScope handle_scope(options.isolate);
  InitImpl(state, kind, seed, stream, a, b, c);
}

// The seed is passed as a BigInt.
static CFunction fast_init(
    CFunction::Make(FastInit, CFunctionInfo::Int64Representation::kBigInt));

static Isa active_isa = DetectIsa();

static void FillImpl(Isolate* isolate,
                     Local<Value> sampler,
                     Local<Value> alias_table,
                     Local<Value> out,
                     double offset_value,
                     double count_value,
                     Isa isa) {
  CHECK(sampler->IsUint8Array());
  CHECK_EQ(sampler.As<Uint8Array>()->ByteLength(), sizeof(SamplerState));
  CHECK(out->IsFloat64Array());
  // Checked before anything is generated, so that the sampler does not advance.
  if (out.As<ArrayBufferView>()->GetBuffer()->IsImmutable()) [[unlikely]] {
    return THROW_ERR_INVALID_ARG_VALUE(
        isolate,
        "The 'array' argument must not be backed by an immutable ArrayBuffer");
  }
  const double* table = nullptr;
  size_t table_size = 0;
  if (alias_table->IsFloat64Array()) {
    table = reinterpret_cast<const double*>(ViewData(alias_table));
    table_size = alias_table.As<Float64Array>()->Length();
  }
  CHECK_GE(offset_value, 0);
  CHECK_GE(count_value, 0);
  const size_t offset = static_cast<size_t>(offset_value);
  const size_t count = static_cast<size_t>(count_value);
  const size_t length = out.As<Float64Array>()->Length();
  CHECK_EQ(count % kBlock, 0);
  CHECK_LE(offset, length);
  CHECK_LE(count, length - offset);
  SamplerState state;
  uint8_t* data = ViewData(sampler);
  memcpy(&state, data, sizeof(state));
  CHECK(state.kind < kEmpirical || state.kind == kIrwinHall || table_size > 0);
  GetFill(isa)(&state,
               table,
               table_size,
               reinterpret_cast<double*>(ViewData(out)) + offset,
               count);
  memcpy(data, &state, sizeof(state));
}

// fill(state, table, out, offset, count)
static void Fill(const FunctionCallbackInfo<Value>& args) {
  CHECK_EQ(args.Length(), 5);
  CHECK(args[3]->IsNumber());
  CHECK(args[4]->IsNumber());
  FillImpl(args.GetIsolate(),
           args[0],
           args[1],
           args[2],
           args[3].As<Number>()->Value(),
           args[4].As<Number>()->Value(),
           active_isa);
}

static void FastFill(Local<Value> receiver,
                     Local<Value> state,
                     Local<Value> table,
                     Local<Value> out,
                     double offset,
                     double count,
                     // NOLINTNEXTLINE(runtime/references)
                     FastApiCallbackOptions& options) {
  TRACK_V8_FAST_API_CALL("random.fill");
  HandleScope handle_scope(options.isolate);
  FillImpl(options.isolate, state, table, out, offset, count, active_isa);
}

static CFunction fast_fill(CFunction::Make(FastFill));

// fillWithIsa(state, table, out, offset, count, isa), for tests.
static void FillWithIsa(const FunctionCallbackInfo<Value>& args) {
  CHECK_EQ(args.Length(), 6);
  CHECK(args[3]->IsNumber());
  CHECK(args[4]->IsNumber());
  CHECK(args[5]->IsUint32());
  // Never select something that the CPU does not support.
  const Isa isa =
      std::min(active_isa, static_cast<Isa>(args[5].As<Uint32>()->Value()));
  FillImpl(args.GetIsolate(),
           args[0],
           args[1],
           args[2],
           args[3].As<Number>()->Value(),
           args[4].As<Number>()->Value(),
           isa);
}

// fillFromSource(state, table, out, count, values, refill). The refill function
// runs arbitrary code, so out has to be an array that is not accessible to it.
static void FillFromSource(const FunctionCallbackInfo<Value>& args) {
  CHECK_EQ(args.Length(), 6);
  CHECK(args[0]->IsUint8Array());
  CHECK_EQ(args[0].As<Uint8Array>()->ByteLength(), sizeof(SamplerState));
  CHECK(args[2]->IsFloat64Array());
  CHECK(args[3]->IsUint32());
  CHECK(args[4]->IsFloat64Array());
  CHECK_EQ(args[4].As<Float64Array>()->Length(), kSourceValues + 1);
  CHECK(args[5]->IsFunction());
  const double* table = nullptr;
  size_t table_size = 0;
  if (args[1]->IsFloat64Array()) {
    table = reinterpret_cast<const double*>(ViewData(args[1]));
    table_size = args[1].As<Float64Array>()->Length();
  }
  const size_t count = args[3].As<Uint32>()->Value();
  CHECK_EQ(count % kBlock, 0);
  CHECK_LE(count, args[2].As<Float64Array>()->Length());
  WordSource words(
      args.GetIsolate(), args[4].As<Float64Array>(), args[5].As<Function>());
  SourceState state;
  memcpy(static_cast<SamplerState*>(&state),
         ViewData(args[0]),
         sizeof(SamplerState));
  state.source = &words;
  CHECK(state.kind < kEmpirical || state.kind == kIrwinHall || table_size > 0);
  source::Fill(&state,
               table,
               table_size,
               reinterpret_cast<double*>(ViewData(args[2])),
               count);
}

// Compressible bytes end with zeros in every group of this size. That is small
// enough for short messages, and large enough for compression to be effective.
constexpr size_t kByteGroup = 256;

// fillBytes(view, seedHigh, seedLow, zeros[, isa]). The last argument is for
// tests.
static void FillBytes(const FunctionCallbackInfo<Value>& args) {
  CHECK_GE(args.Length(), 4);
  CHECK(args[0]->IsArrayBufferView());
  CHECK(args[1]->IsUint32());
  CHECK(args[2]->IsUint32());
  CHECK(args[3]->IsUint32());
  Isolate* isolate = args.GetIsolate();
  Local<ArrayBufferView> view = args[0].As<ArrayBufferView>();
  if (view->GetBuffer()->IsImmutable()) [[unlikely]] {
    return THROW_ERR_INVALID_ARG_VALUE(
        isolate,
        "The 'buffer' argument must not be backed by an immutable ArrayBuffer");
  }
  const size_t zeros = args[3].As<Uint32>()->Value();
  CHECK_LE(zeros, kByteGroup);
  Isa isa = active_isa;
  if (args[4]->IsUint32()) {
    isa = std::min(isa, static_cast<Isa>(args[4].As<Uint32>()->Value()));
  }
  const size_t size = view->ByteLength();
  if (size == 0) return;
  uint8_t* data = ViewData(view);
  SamplerState state{};
  // JavaScript never counts up to this stream.
  SeedEngine(&state,
             uint64_t{args[1].As<Uint32>()->Value()} << 32 |
                 args[2].As<Uint32>()->Value(),
             uint64_t{1} << 63);
#ifdef NODE_RANDOM_X64
  if (isa == Isa::kAvx512) {
    avx512::FillBytes(&state, data, size);
  } else if (isa == Isa::kAvx2) {
    avx2::FillBytes(&state, data, size);
  } else {
    baseline::FillBytes(&state, data, size);
  }
#else
  baseline::FillBytes(&state, data, size);
#endif
  if (zeros == 0) return;
  for (size_t i = 0; i < size; i += kByteGroup) {
    // The last group may be shorter.
    const size_t group = std::min(kByteGroup, size - i);
    const size_t count = group * zeros / kByteGroup;
    memset(data + i + group - count, 0, count);
  }
}

// multinomial(state, probabilities, trials, out[, values, refill])
static void Multinomial(const FunctionCallbackInfo<Value>& args) {
  CHECK_EQ(args.Length(), 6);
  CHECK(args[0]->IsUint8Array());
  CHECK_EQ(args[0].As<Uint8Array>()->ByteLength(), sizeof(SamplerState));
  CHECK(args[1]->IsFloat64Array());
  CHECK(args[2]->IsNumber());
  CHECK(args[3]->IsFloat64Array());
  const double* probabilities =
      reinterpret_cast<const double*>(ViewData(args[1]));
  const size_t n = args[3].As<Float64Array>()->Length();
  CHECK_EQ(args[1].As<Float64Array>()->Length(), 2 * n);
  const double trials = args[2].As<Number>()->Value();
  double* out = reinterpret_cast<double*>(ViewData(args[3]));
  SourceState state;
  uint8_t* data = ViewData(args[0]);
  memcpy(static_cast<SamplerState*>(&state), data, sizeof(SamplerState));
  if (args[5]->IsFunction()) {
    CHECK(args[4]->IsFloat64Array());
    CHECK_EQ(args[4].As<Float64Array>()->Length(), kSourceValues + 1);
    WordSource words(
        args.GetIsolate(), args[4].As<Float64Array>(), args[5].As<Function>());
    state.source = &words;
    source::Multinomial(&state, probabilities, n, trials, out);
    return;
  }
  baseline::Multinomial(&state, probabilities, n, trials, out);
  memcpy(data, static_cast<SamplerState*>(&state), sizeof(SamplerState));
}

// normalizeLogs(array). Replaces logarithms by the values that they belong to,
// divided by the sum of these. The largest one must be finite.
static void NormalizeLogs(const FunctionCallbackInfo<Value>& args) {
  CHECK(args[0]->IsFloat64Array());
  double* data = reinterpret_cast<double*>(ViewData(args[0]));
  const size_t n = args[0].As<Float64Array>()->Length();
  CHECK_GT(n, 0);
  const double max = *std::max_element(data, data + n);
  double sum = 0;
  for (size_t i = 0; i < n; i += 8) {
    const size_t count = std::min<size_t>(8, n - i);
    double lanes[8] = {};
    for (size_t j = 0; j < count; j++) lanes[j] = data[i + j] - max;
    baseline::D x;
    memcpy(&x, lanes, sizeof(lanes));
    x = baseline::Exp(x);
    memcpy(data + i, &x, count * sizeof(double));
    for (size_t j = 0; j < count; j++) sum += data[i + j];
  }
  for (size_t i = 0; i < n; i++) data[i] /= sum;
}

// hashSeed(string[, seed]). The result must never change. Works on UTF-16 code
// units, so that it does not depend on how V8 stores the string.
static void HashSeed(const FunctionCallbackInfo<Value>& args) {
  CHECK(args[0]->IsString());
  Isolate* isolate = args.GetIsolate();
  TwoByteValue value(isolate, args[0]);
  uint64_t hash = 0xcbf29ce484222325ull;
  if (args[1]->IsBigInt()) {
    hash ^= Mix(args[1].As<BigInt>()->Uint64Value() + 0x9e3779b97f4a7c15ull);
  }
  for (size_t i = 0; i < value.length(); i++) {
    hash = (hash ^ (*value)[i]) * 0x100000001b3ull;
  }
  args.GetReturnValue().Set(
      BigInt::NewFromUnsigned(isolate, Mix(hash ^ value.length())));
}

static Local<Float64Array> NewAliasTable(Isolate* isolate,
                                         std::vector<double>* weights) {
  const size_t length = 2 * weights->size();
  Local<ArrayBuffer> buffer =
      ArrayBuffer::New(isolate, length * sizeof(double));
  BuildAliasTable(weights, static_cast<double*>(buffer->Data()));
  return Float64Array::New(buffer, 0, length);
}

// createTable(weights)
static void CreateTable(const FunctionCallbackInfo<Value>& args) {
  CHECK(args[0]->IsFloat64Array());
  const size_t length = args[0].As<Float64Array>()->Length();
  CHECK_GT(length, 0);
  CHECK_LE(length, std::numeric_limits<uint32_t>::max());
  const double* data = reinterpret_cast<const double*>(ViewData(args[0]));
  std::vector<double> weights(data, data + length);
  args.GetReturnValue().Set(NewAliasTable(args.GetIsolate(), &weights));
}

// tabulate(state). Turns a sampler of a discrete distribution into one that
// uses the returned table. Returns undefined if the table would be too large.
static void Tabulate(const FunctionCallbackInfo<Value>& args) {
  CHECK(args[0]->IsUint8Array());
  CHECK_EQ(args[0].As<Uint8Array>()->ByteLength(), sizeof(SamplerState));
  SamplerState state;
  uint8_t* data = ViewData(args[0]);
  memcpy(&state, data, sizeof(state));
  double first;
  std::vector<double> weights;
  if (!GetWeights(state, &first, &weights)) return;
  args.GetReturnValue().Set(NewAliasTable(args.GetIsolate(), &weights));
  if (state.kind == kZipf &&
      state.params[0] > static_cast<double>(kMaxZipfEntries)) {
    state.kind = kZipfStripTable;
  } else {
    state.kind = kTable;
    state.params[0] = first;
  }
  memcpy(data, &state, sizeof(state));
}

static void GenerateSeed(const FunctionCallbackInfo<Value>& args) {
  uint64_t seed;
  Environment* env = Environment::GetCurrent(args);
  int err = uv_random(nullptr, nullptr, &seed, sizeof(seed), 0, nullptr);
  if (err != 0) return env->ThrowUVException(err, "uv_random");
  args.GetReturnValue().Set(BigInt::NewFromUnsigned(env->isolate(), seed));
}

static void Initialize(Local<Object> target,
                       Local<Value> unused,
                       Local<Context> context,
                       void* priv) {
  SetFastMethod(context, target, "init", Init, &fast_init);
  SetFastMethod(context, target, "fill", Fill, &fast_fill);
  SetMethod(context, target, "fillWithIsa", FillWithIsa);
  SetMethod(context, target, "fillFromSource", FillFromSource);
  SetMethod(context, target, "fillBytes", FillBytes);
  SetMethod(context, target, "hashSeed", HashSeed);
  SetMethod(context, target, "multinomial", Multinomial);
  SetMethod(context, target, "normalizeLogs", NormalizeLogs);
  SetMethod(context, target, "createTable", CreateTable);
  SetMethod(context, target, "tabulate", Tabulate);
  SetMethod(context, target, "generateSeed", GenerateSeed);
#define V(name) NODE_DEFINE_CONSTANT(target, k##name);
  RANDOM_KINDS(V)
#undef V
  constexpr int kStateSize = sizeof(SamplerState);
  constexpr int kBlockSize = kBlock;
  constexpr int kByteGroupSize = kByteGroup;
  const int kIsa = static_cast<int>(active_isa);
  constexpr int kMaxTableSize = kMaxTableEntries;
  constexpr int kMaxZipfTableSize = kMaxZipfEntries;
  constexpr int kZipfStripCount = kZipfStrips;
  constexpr int kSourceSize = kSourceValues;
  NODE_DEFINE_CONSTANT(target, kMaxTableSize);
  NODE_DEFINE_CONSTANT(target, kMaxZipfTableSize);
  NODE_DEFINE_CONSTANT(target, kZipfStripCount);
  NODE_DEFINE_CONSTANT(target, kSourceSize);
  NODE_DEFINE_CONSTANT(target, kStateSize);
  NODE_DEFINE_CONSTANT(target, kBlockSize);
  NODE_DEFINE_CONSTANT(target, kByteGroupSize);
  NODE_DEFINE_CONSTANT(target, kIsa);
}

static void RegisterExternalReferences(ExternalReferenceRegistry* registry) {
  registry->Register(Init);
  registry->Register(fast_init);
  registry->Register(Fill);
  registry->Register(fast_fill);
  registry->Register(FillWithIsa);
  registry->Register(FillFromSource);
  registry->Register(FillBytes);
  registry->Register(HashSeed);
  registry->Register(Multinomial);
  registry->Register(NormalizeLogs);
  registry->Register(CreateTable);
  registry->Register(Tabulate);
  registry->Register(GenerateSeed);
}

}  // namespace random
}  // namespace node

NODE_BINDING_CONTEXT_AWARE_INTERNAL(random, node::random::Initialize)
NODE_BINDING_EXTERNAL_REFERENCE(random,
                                node::random::RegisterExternalReferences)
