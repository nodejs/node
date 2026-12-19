// Copyright 2018 The Abseil Authors.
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
//
// An open-addressing
// [https://en.wikipedia.org/wiki/Open_addressing]
// hashtable with quadratic probing.
//
// This is a low level hashtable on top of which different interfaces can be
// implemented, like flat_hash_set, node_hash_set, string_hash_set, etc.
//
// The table interface is similar to that of std::unordered_set. Notable
// differences are that most member functions support heterogeneous keys when
// BOTH the hash and eq functions are marked as transparent. They do so by
// providing a typedef called `is_transparent`.
//
// When heterogeneous lookup is enabled, functions that take key_type act as if
// they have an overload set like:
//
//   iterator find(const key_type& key);
//   template <class K>
//   iterator find(const K& key);
//
//   size_type erase(const key_type& key);
//   template <class K>
//   size_type erase(const K& key);
//
//   std::pair<iterator, iterator> equal_range(const key_type& key);
//   template <class K>
//   std::pair<iterator, iterator> equal_range(const K& key);
//
// When heterogeneous lookup is disabled, only the explicit `key_type` overloads
// exist.
//
// In addition the pointer to element and iterator stability guarantees are
// weaker: all iterators and pointers are invalidated after a new element is
// inserted.
//
// IMPLEMENTATION DETAILS
//
// # Table Layout
//
// A raw_hash_set's backing array consists of control bytes followed by slots
// that may or may not contain objects.
//
// The layout of the backing array, for `capacity` slots, is thus, as a
// pseudo-struct:
//
//   struct BackingArray {
//     // Sampling handler. This field isn't present when the sampling is
//     // disabled or this allocation hasn't been selected for sampling.
//     HashtablezInfoHandle infoz_;  // optional
//     // High bits of growth_left (in units of 64) and size (in units of
//     // 2^kSizeHiShift), packed into a single 8-byte word. Present for tables
//     // with capacity >= kMinCapacityWithSizeHi, and for sampled tables so
//     // access to infoz_ is branchless.
//     uint32_t growth_left_overflow;  // optional
//     uint32_t size_hi;               // optional
//     // Control bytes for the "real" slots.
//     ctrl_t ctrl[capacity];
//     // Always `ctrl_t::kSentinel`. This is used by iterators to find when to
//     // stop and serves no other purpose.
//     ctrl_t sentinel;
//     // A copy of the first `kWidth - 1` elements of `ctrl`. This is used so
//     // that if a probe sequence picks a value near the end of `ctrl`,
//     // `Group` will have valid control bytes to look at.
//     ctrl_t clones[kWidth - 1];
//     // The actual slot data.
//     slot_type slots[capacity];
//   };
//
// The length of this array is computed by `RawHashSetLayout::alloc_size` below.
//
// Control bytes (`ctrl_t`) are bytes (collected into groups of a
// platform-specific size) that define the state of the corresponding slot in
// the slot array. Group manipulation is tightly optimized to be as efficient
// as possible: SSE and friends on x86, clever bit operations on other arches.
//
//      Group 1         Group 2        Group 3
// +---------------+---------------+---------------+
// | | | | | | | | | | | | | | | | | | | | | | | | |
// +---------------+---------------+---------------+
//
// Each control byte is either a special value for empty slots, deleted slots
// (sometimes called *tombstones*), and a special end-of-table marker used by
// iterators, or, if occupied, seven bits (H2) from the hash of the value in the
// corresponding slot.
//
// Storing control bytes in a separate array also has beneficial cache effects,
// since more logical slots will fit into a cache line.
//
// # Small Object Optimization (SOO)
//
// When the size/alignment of the value_type and the capacity of the table are
// small, we enable small object optimization and store the values inline in
// the raw_hash_set object. This optimization allows us to avoid
// allocation/deallocation as well as cache/dTLB misses.
//
// # Hashing
//
// We compute two separate hashes, `H1` and `H2`, from the hash of an object.
// `H1(hash(x))` is an index into `slots`, and essentially the starting point
// for the probe sequence. `H2(hash(x))` is a 7-bit value used to filter out
// objects that cannot possibly be the one we are looking for.
//
// # Table operations.
//
// The key operations are `insert`, `find`, and `erase`.
//
// Since `insert` and `erase` are implemented in terms of `find`, we describe
// `find` first. To `find` a value `x`, we compute `hash(x)`. From
// `H1(hash(x))` and the capacity, we construct a `probe_seq` that visits every
// group of slots in some interesting order.
//
// We now walk through these indices. At each index, we select the entire group
// starting with that index and extract potential candidates: occupied slots
// with a control byte equal to `H2(hash(x))`. If we find an empty slot in the
// group, we stop and return an error. Each candidate slot `y` is compared with
// `x`; if `x == y`, we are done and return `&y`; otherwise we continue to the
// next probe index. Tombstones effectively behave like full slots that never
// match the value we're looking for.
//
// The `H2` bits ensure when we compare a slot to an object with `==`, we are
// likely to have actually found the object.  That is, the chance is low that
// `==` is called and returns `false`.  Thus, when we search for an object, we
// are unlikely to call `==` many times.  This likelyhood can be analyzed as
// follows (assuming that H2 is a random enough hash function).
//
// Let's assume that there are `k` "wrong" objects that must be examined in a
// probe sequence.  For example, when doing a `find` on an object that is in the
// table, `k` is the number of objects between the start of the probe sequence
// and the final found object (not including the final found object).  The
// expected number of objects with an H2 match is then `k/128`.  Measurements
// and analysis indicate that even at high load factors, `k` is less than 32,
// meaning that the number of "false positive" comparisons we must perform is
// less than 1/8 per `find`.

// `insert` is implemented in terms of `unchecked_insert`, which inserts a
// value presumed to not be in the table (violating this requirement will cause
// the table to behave erratically). Given `x` and its hash `hash(x)`, to insert
// it, we construct a `probe_seq` once again, and use it to find the first
// group with an unoccupied (empty *or* deleted) slot. We place `x` into the
// first such slot in the group and mark it as full with `x`'s H2.
//
// To `insert`, we compose `unchecked_insert` with `find`. We compute `h(x)` and
// perform a `find` to see if it's already present; if it is, we're done. If
// it's not, we may decide the table is getting overcrowded (i.e. the load
// factor is greater than 7/8 for big tables; tables smaller than one probing
// group use a max load factor of 1); in this case, we allocate a bigger array,
// `unchecked_insert` each element of the table into the new array (we know that
// no insertion here will insert an already-present value), and discard the old
// backing array. At this point, we may `unchecked_insert` the value `x`.
//
// Below, `unchecked_insert` is partly implemented by `prepare_insert`, which
// presents a viable, initialized slot pointee to the caller.
//
// `erase` is implemented in terms of `erase_at`, which takes an index to a
// slot. Given an offset, we simply create a tombstone and destroy its contents.
// If we can prove that the slot would not appear in a probe sequence, we can
// make the slot as empty, instead. We can prove this by observing that if a
// group has any empty slots, it has never been full (assuming we never create
// an empty slot in a group with no empties, which this heuristic guarantees we
// never do) and find would stop at this group anyways (since it does not probe
// beyond groups with empties).
//
// `erase` is `erase_at` composed with `find`: if we
// have a value `x`, we can perform a `find`, and then `erase_at` the resulting
// slot.
//
// To iterate, we simply traverse the array, skipping empty and deleted slots
// and stopping when we hit a `kSentinel`.

#ifndef ABSL_CONTAINER_INTERNAL_RAW_HASH_SET_H_
#define ABSL_CONTAINER_INTERNAL_RAW_HASH_SET_H_

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <typeindex>
#include <utility>
#include <variant>

#include "absl/base/attributes.h"
#include "absl/base/casts.h"
#include "absl/base/config.h"
#include "absl/base/internal/endian.h"
#include "absl/base/internal/iterator_traits.h"
#include "absl/base/internal/raw_logging.h"
#include "absl/base/internal/unaligned_access.h"
#include "absl/base/macros.h"
#include "absl/base/optimization.h"
#include "absl/base/options.h"
#include "absl/base/port.h"
#include "absl/base/prefetch.h"
#include "absl/container/internal/common.h"  // IWYU pragma: export // for node_handle
#include "absl/container/internal/common_policy_traits.h"
#include "absl/container/internal/container_memory.h"
#include "absl/container/internal/hash_function_defaults.h"
#include "absl/container/internal/hash_policy_traits.h"
#include "absl/container/internal/hashtable_control_bytes.h"
#include "absl/container/internal/hashtable_debug_hooks.h"
#include "absl/container/internal/hashtablez_sampler.h"
#include "absl/functional/function_ref.h"
#include "absl/hash/hash.h"
#include "absl/hash/internal/weakly_mixed_integer.h"
#include "absl/memory/memory.h"
#include "absl/meta/type_traits.h"
#include "absl/numeric/bits.h"
#include "absl/numeric/int128.h"
#include "absl/utility/utility.h"

#if ABSL_INTERNAL_CPLUSPLUS_LANG >= 202002L
#include <ranges>  // NOLINT(build/c++20)
#endif

namespace absl {
ABSL_NAMESPACE_BEGIN
namespace container_internal {

#ifdef ABSL_SWISSTABLE_ENABLE_GENERATIONS
#error ABSL_SWISSTABLE_ENABLE_GENERATIONS cannot be directly set
#elif (defined(ABSL_HAVE_ADDRESS_SANITIZER) ||   \
       defined(ABSL_HAVE_HWADDRESS_SANITIZER) || \
       defined(ABSL_HAVE_MEMORY_SANITIZER)) &&   \
    !defined(NDEBUG_SANITIZER)  // If defined, performance is important.
// When compiled in sanitizer mode, we add generation integers to the backing
// array and iterators. In the backing array, we store the generation between
// the control bytes and the slots. When iterators are dereferenced, we assert
// that the container has not been mutated in a way that could cause iterator
// invalidation since the iterator was initialized.
#define ABSL_SWISSTABLE_ENABLE_GENERATIONS
#endif

#ifdef ABSL_SWISSTABLE_ASSERT
#error ABSL_SWISSTABLE_ASSERT cannot be directly set
#else
// We use this macro for assertions that users may see when the table is in an
// invalid state that sanitizers may help diagnose.
#define ABSL_SWISSTABLE_ASSERT(CONDITION) \
  assert((CONDITION) && "Try enabling sanitizers.")
#endif

// ABSL_SWISSTABLE_ASSUME_SEPARATE_STORAGE(a, b)
//
// Informs the compiler that the two pointer arguments point into separately
// allocated storage (either different variable definitions or different dynamic
// storage allocations), allowing the compiler to assume they do not alias for
// optimization purposes. Differences from __restrict:
//  - __restrict only applies to the pointer itself, not the pointed-to object.
//  - This macro allows the compiler to optimize caller code, not just the
//    pointer dereferences of a function argument within that function.
//
// WARNING: If the arguments point into the same storage, the program has
// undefined behavior. Note that the definition of "storage" here refers to the
// outermost enclosing allocation of any particular object (for example, it is
// never correct to call this macro passing the addresses of fields in the same
// struct, elements of the same array, objects on the same arena block, etc.).
// Note that in the example below, the annotation will affect callers of
// SetFirstAndGetSize as well (they may be mis-compiled if the arguments are not
// from separate allocations).
//
// See
// https://clang.llvm.org/docs/LanguageExtensions.html#builtin-assume-separate-storage
//
// Example:
//
//   class Buffer {
//    public:
//     size_t* data() {
//       // Safe because `data_` is allocated via `::operator new`, so it is
//       // guaranteed to be in a separate allocation from `*this`.
//       ABSL_SWISSTABLE_ASSUME_SEPARATE_STORAGE(data_, this);
//       return data_;
//     }
//     size_t size() const { return size_; }
//
//    private:
//     size_t* data_ = new size_t[10];
//     size_t size_ = 10;
//   };
//
//   size_t SetFirstAndGetSize(Buffer& buf) {
//     size_t n = buf.size();
//     buf.data()[0] = n;
//     // After inlining, the compiler knows storing to `buf.data()[0]` cannot
//     // clobber `buf.size_`, and can return `n` without reloading `buf.size_`.
//     return buf.size();
//   }
#if ABSL_HAVE_BUILTIN(__builtin_assume_separate_storage)
#define ABSL_SWISSTABLE_ASSUME_SEPARATE_STORAGE(a, b) \
  __builtin_assume_separate_storage(a, b)
#elif ABSL_INTERNAL_CPLUSPLUS_LANG >= 202002L
#define ABSL_SWISSTABLE_ASSUME_SEPARATE_STORAGE(a, b) \
  (decltype((void)(a), (void)(b))())
#else
#define ABSL_SWISSTABLE_ASSUME_SEPARATE_STORAGE(a, b) \
  (false ? ((void)(a), (void)(b)) : void())
#endif

// We use uint8_t so we don't need to worry about padding.
using GenerationType = uint8_t;

// A sentinel value for empty generations. Using 0 makes it easy to constexpr
// initialize an array of this value.
constexpr GenerationType SentinelEmptyGeneration() { return 0; }

constexpr GenerationType NextGeneration(GenerationType generation) {
  return ++generation == SentinelEmptyGeneration() ? ++generation : generation;
}

#ifdef NDEBUG
inline constexpr bool kIsDebug = false;
#else
inline constexpr bool kIsDebug = true;
#endif

constexpr bool SwisstableDebugEnabled() {
#if defined(ABSL_SWISSTABLE_ENABLE_GENERATIONS) || ABSL_OPTION_HARDENED == 1
  return true;
#else
  return kIsDebug;
#endif
}

#ifdef ABSL_SWISSTABLE_ENABLE_GENERATIONS
constexpr bool SwisstableGenerationsEnabled() { return true; }
constexpr size_t NumGenerationBytes() { return sizeof(GenerationType); }
#else
constexpr bool SwisstableGenerationsEnabled() { return false; }
constexpr size_t NumGenerationBytes() { return 0; }
#endif

constexpr bool SwisstableGenerationsOrDebugEnabled() {
  if constexpr (kIsDebug) {
    return true;
  } else {
    return SwisstableGenerationsEnabled();
  }
}

template <typename T, template <typename...> class Template>
struct is_instance_of : std::false_type {};
template <template <typename...> class Template, typename... Args>
struct is_instance_of<Template<Args...>, Template> : std::true_type {};

ABSL_DLL extern char kDefaultIterSlot;

// Returns a pointer to a control byte that can be used by default-constructed
// iterators. We don't expect this pointer to be dereferenced.
inline void* DefaultIterSlot() { return &kDefaultIterSlot; }

// For use in SOO iterators.
// TODO(b/289225379): we could potentially get rid of this by adding an is_soo
// bit in iterators. This would add branches but reduce cache misses.
ABSL_DLL extern const ctrl_t kSooControl[2];

// Returns a pointer to a full byte followed by a sentinel byte.
inline ctrl_t* SooControl() {
  // Const must be cast away here; no uses of this function will actually write
  // to it because it is only used for SOO iterators.
  return const_cast<ctrl_t*>(kSooControl);
}
// Whether ctrl is from the SooControl array.
inline bool IsSooControl(const ctrl_t* ctrl) { return ctrl == SooControl(); }

// For use in iterators returned by `insert` and similar.
ABSL_DLL extern const ctrl_t kInsertIteratorControl[2];

// Returns a pointer to a full byte followed by a sentinel byte.
inline ctrl_t* InsertIteratorControl() {
  // Const must be cast away here; no uses of this function will actually write
  // to it because it is only used for iterators returned by `insert` and
  // similar.
  return const_cast<ctrl_t*>(kInsertIteratorControl);
}
// Whether ctrl is special value for iterators returned by `insert` and similar.
inline bool IsInsertIteratorControl(const ctrl_t* ctrl) {
  return ctrl == InsertIteratorControl();
}

// Returns a pointer to a generation to use for an empty hashtable.
GenerationType* EmptyGeneration();

// Returns whether `generation` is a generation for an empty hashtable that
// could be returned by EmptyGeneration().
inline bool IsEmptyGeneration(const GenerationType* generation) {
  return *generation == SentinelEmptyGeneration();
}

constexpr size_t SooCapacity() { return HashtableSooCapacity(); }
// Maximum capacity of a table where we don't need to hash any keys.
inline constexpr size_t kMaxSmallCapacity = 1;
// The number of probe positions is `capacity + 1`.
inline constexpr size_t kMaxSmallNumPositions = kMaxSmallCapacity + 1;
// Sentinel type to indicate SOO CommonFields construction.
struct soo_tag_t {};
// Sentinel type to indicate SOO CommonFields construction with full size.
struct full_soo_tag_t {};
// Sentinel type to indicate non-SOO CommonFields construction.
struct non_soo_tag_t {};
// Sentinel value to indicate an uninitialized value explicitly.
struct uninitialized_tag_t {};
// Sentinel value to indicate creation of an empty table without a seed.
struct no_seed_empty_tag_t {};

// Returns whether `n` is a valid capacity (i.e., number of slots).
//
// A valid capacity is a non-zero integer `n` such that `num_positions = n + 1`
// (the slots plus the sentinel) is either a power of two, or a multiple of 16.
// For `num_positions >= Group::kWidth`, the control bytes plus sentinel form
// whole groups on both 8-wide and 16-wide platforms. Non-power-of-two
// capacities are only used for reserved/rehashed tables above
// `kNonPowerOfTwoReserveThreshold`.
constexpr bool IsValidCapacity(size_t n) {
  const size_t num = n + 1;
  return num > 1 &&
         (absl::has_single_bit(num) || (num >= 32 && (num & 15) == 0));
}

// Whether a table is small enough that we don't need to hash any keys.
constexpr bool IsSmallCapacity(size_t capacity) {
  return capacity <= kMaxSmallCapacity;
}

// Whether a table fits entirely into a probing group.
// Arbitrary order of elements in such tables is correct.
constexpr bool is_single_group(size_t capacity) {
  return capacity <= Group::kWidth;
}

// Whether `cap` is a valid capacity for a table that can store blocked
// elements.
constexpr bool IsCapacityValidForBlockedElements(size_t cap) {
  return !IsSmallCapacity(cap);
}

// Converts `n` into the next valid capacity, per `IsValidCapacity`.
constexpr size_t NormalizeCapacity(size_t n) {
  return n ? ~size_t{} >> countl_zero(n) : 1;
}

// Returns the next valid capacity after `n`.
constexpr size_t NextCapacity(size_t n) {
  ABSL_SWISSTABLE_ASSERT(IsValidCapacity(n) || n == 0);
  return n * 2 + 1;
}

// Returns the previous valid capacity before `n`.
constexpr size_t PreviousCapacity(size_t n) {
  ABSL_SWISSTABLE_ASSERT(IsValidCapacity(n));
  return n / 2;
}

// General notes on capacity/growth methods below:
// - We use 7/8th as maximum load factor. For 16-wide groups, that gives an
//   average of two empty slots per group.
// - For (capacity+1) < Group::kWidth, growth == capacity. In this case, we
//   never need to probe (the whole table fits in one group) so we don't need a
//   load factor less than 1.
// - For tables with capacity <= kMaxCapacityForLoadFactorOne, we leave one
//   empty slot.
// - For capacity > kMaxCapacityForLoadFactorOne, growth is 7/8*capacity.
constexpr inline size_t kMaxCapacityForLoadFactorOne = Group::kWidth * 4 - 1;

// Given `capacity`, applies the load factor; i.e., it returns the maximum
// number of values we should put into the table before a resizing rehash.
constexpr size_t CapacityToGrowth(size_t capacity) {
  ABSL_SWISSTABLE_ASSERT(IsValidCapacity(capacity));
  // `capacity*7/8`
  if (capacity <= kMaxCapacityForLoadFactorOne) {
    // For small capacities we leave at most one empty slot.
    return capacity - (capacity >= Group::kWidth - 1);
  }
  return capacity - capacity / 8;
}

// Given `size`, "unapplies" the load factor to find how large the capacity
// should be to stay within the load factor.
//
// For size == 0, returns 0.
// For other values, returns the same as `NormalizeCapacity(size*8/7)`.
constexpr size_t SizeToCapacity(size_t size) {
  if (size == 0) {
    return 0;
  }
  // The minimum possible capacity is NormalizeCapacity(size).
  // Shifting right `~size_t{}` by `leading_zeros` yields
  // NormalizeCapacity(size).
  int leading_zeros = absl::countl_zero(
      size +
      // Tables larger than half a group require at least one empty slot.
      (size >= Group::kWidth / 2));
  if (size < kMaxCapacityForLoadFactorOne) {
    return (~size_t{}) >> leading_zeros;
  }
  constexpr size_t kLast3Bits = size_t{7} << (sizeof(size_t) * 8 - 3);
  // max_size_for_next_capacity = max_load_factor * next_capacity
  //                            = (7/8) * (~size_t{} >> leading_zeros)
  //                            = (7/8*~size_t{}) >> leading_zeros
  //                            = kLast3Bits >> leading_zeros
  size_t max_size_for_next_capacity = kLast3Bits >> leading_zeros;
  // Decrease shift if size is too big for the minimum capacity.
  leading_zeros -= static_cast<int>(size > max_size_for_next_capacity);
  return (~size_t{}) >> leading_zeros;
}

// Reserved/rehashed tables can have a non-power-of-two capacity only if the
// required capacity exceeds this threshold (matching
// kMaxCapacityForLoadFactorOne on 16-wide platforms). Non-reserved tables
// always have `2^k - 1` capacities.
inline constexpr size_t kNonPowerOfTwoReserveThreshold = 63;

// Rounds `n` up to the smallest valid capacity `>= n`.
constexpr size_t RoundUpToValidCapacity(size_t n) {
  ABSL_SWISSTABLE_ASSERT(n > 15);
  return ((n + 16) & ~size_t{15}) - 1;
}

// Returns the smallest valid capacity `>= n` if larger than
// `kNonPowerOfTwoReserveThreshold`, and `NormalizeCapacity(n)` otherwise.
constexpr size_t NormalizeReservedCapacity(size_t n) {
  if (n <= kNonPowerOfTwoReserveThreshold) return NormalizeCapacity(n);
  return RoundUpToValidCapacity(n);
}

// Given the `size` a table is reserved for, returns the target capacity.
// Above `kNonPowerOfTwoReserveThreshold`, targets a slightly-below-max load
// factor (~16/19 ~= 84.2% with 1 slot of headroom, capped at
// `SizeToCapacity(size)`) to keep probing short and avoid immediate growth on
// slight reservation overshoot.
constexpr size_t ReservedSizeToCapacity(size_t size) {
  const size_t pow2_cap = SizeToCapacity(size);
  if (pow2_cap <= kNonPowerOfTwoReserveThreshold) return pow2_cap;
  // 19/16 = 1 + 1/8 + 1/16 > 8/7, so this avoids runtime division while always
  // satisfying `CapacityToGrowth(cap) >= size`.
  const size_t target_size = size + 1;
  const size_t target_cap =
      target_size + (target_size >> 3) + (target_size >> 4);
  if (target_cap >= pow2_cap) return pow2_cap;
  return RoundUpToValidCapacity(target_cap);
}

// The largest valid `num_positions` (`capacity + 1`). Larger values are debug
// sentinels of `HashtableCapacity`. `num_positions` occupies the top 38 bits
// of `HashtableInlineData`.
inline constexpr uint64_t kMaxNumPositions = uint64_t{1} << 37;

// The number of slots in the backing array.
class HashtableCapacity {
 public:
  static constexpr HashtableCapacity CreateDestroyed() {
    return HashtableCapacity(kDestroyed);
  }
  static constexpr HashtableCapacity CreateReentrance() {
    return HashtableCapacity(kReentrance);
  }
  static constexpr HashtableCapacity CreateMovedFrom() {
    return HashtableCapacity(kMovedFrom);
  }
  static constexpr HashtableCapacity CreateSelfMovedFrom() {
    return HashtableCapacity(kSelfMovedFrom);
  }

  explicit HashtableCapacity(uninitialized_tag_t) {}
  explicit constexpr HashtableCapacity(size_t capacity)
      : num_positions_(uint64_t{capacity} + 1) {
    ABSL_SWISSTABLE_ASSERT(capacity == 0 || IsValidCapacity(capacity));
    ABSL_SWISSTABLE_ASSERT(IsValid());
  }

  // Creates capacity from the value that was returned by `ToRawData()`.
  static constexpr HashtableCapacity FromRawData(uint64_t num_positions) {
    return HashtableCapacity(raw_tag_t{}, num_positions);
  }
  constexpr uint64_t ToRawData() const { return num_positions_; }

  constexpr bool IsValid() const {
    return num_positions_ > 0 && num_positions_ <= kMaxNumPositions;
  }

  constexpr bool IsDestroyed() const { return num_positions_ == kDestroyed; }
  constexpr bool IsReentrance() const { return num_positions_ == kReentrance; }
  // Returns true if the table is moved-from including self moved-from.
  constexpr bool IsMovedFrom() const { return num_positions_ >= kMovedFrom; }
  constexpr bool IsSelfMovedFrom() const {
    return num_positions_ == kSelfMovedFrom;
  }

  // Returns the number of probe positions (`capacity + 1`).
  constexpr size_t num_positions() const {
    ABSL_SWISSTABLE_ASSERT(IsValid());
    return static_cast<size_t>(num_positions_);
  }

  constexpr size_t capacity() const { return num_positions() - 1; }

 private:
  // We use these sentinel capacity values in debug mode to indicate different
  // classes of bugs.
  enum InvalidCapacity : uint64_t {
    kReentrance = kMaxNumPositions + 1,
    kDestroyed,

    // These two must be last because we use `>= kMovedFrom` to mean moved-from.
    kMovedFrom,
    kSelfMovedFrom,
  };

  struct raw_tag_t {};
  explicit constexpr HashtableCapacity(InvalidCapacity capacity)
      : num_positions_(capacity) {
    ABSL_SWISSTABLE_ASSERT(num_positions_ > kMaxNumPositions);
  }
  constexpr HashtableCapacity(raw_tag_t, uint64_t num_positions)
      : num_positions_(num_positions) {}

  // The number of probe positions (`capacity + 1`).
  uint64_t num_positions_;
};

// Returns next per-table seed.
uint8_t NextHashTableSeed();

// Per-table hash salt XORed into the top bits of H1 (above H2) to randomize
// iteration order per table without re-running the hash function on growth.
class PerTableSeed {
 public:
  // Returns the pre-shifted seed word (occupying the top `kSeedBitCount` bits).
  size_t seed() const { return seed_; }

 private:
  friend class HashtableInlineData;

  explicit PerTableSeed(size_t seed) : seed_(seed) {}

  const size_t seed_;
};

// Represents blocked elements info: log2_period and tail_blocked.
// Every `2**log2_period` is a blocked slot. The first blocked slot is at
// index `2**log2_period-1`. E.g. if log2_period is 2, then every 4th slot
// is blocked: 0, 1, 2, X, 4, 5, 6, X, ...
//
// tail_blocked is the number of blocked slots at the end in addition.
// E.g., log2_period = 2 and tail_blocked = 3, then there are 6 blocked for
// capacity = 15.
// slots: 0, 1, 2, X, 4, 5, 6, X, 8, 9, 10, X, X, X, X, S. (S = sentinel)
class BlockedInfo {
 public:
  constexpr BlockedInfo(uint8_t log2_period, uint8_t tail_blocked)
      : log2_period_(log2_period), tail_blocked_(tail_blocked) {
    ABSL_ASSUME(log2_period < 64);
  }

  // Returns the log2 of the period for blocked elements.
  // Every `2**K` element is blocked starting from index `2**K - 1`.
  constexpr uint8_t log2_period() const { return log2_period_; }
  // Returns the number of blocked elements at the end of the table.
  constexpr uint8_t tail_blocked() const { return tail_blocked_; }

  // Returns the number of blocked elements before the given index.
  // Doesn't account for tail_blocked because there are no useful indices in
  // the blocked tail.
  constexpr size_t blocked_before(size_t index) const {
    return index >> log2_period();
  }

  // Returns the number of blocked elements in the table.
  constexpr size_t total_blocked_count(size_t capacity) const {
    return blocked_before(capacity) + tail_blocked();
  }

 private:
  uint8_t log2_period_;
  uint8_t tail_blocked_;
};

// Stored the information regarding number of slots we can still fill
// without needing to rehash.
//
// We want to ensure sufficient number of empty slots in the table in order
// to keep probe sequences relatively short. Empty slot in the probe group
// is required to stop probing.
//
// Tombstones (kDeleted slots) are not included in the growth capacity,
// because we'd like to rehash when the table is filled with tombstones and/or
// full slots.
//
// GrowthInfo also stores a bit that encodes whether table may have any
// deleted slots.
// Most of the tables (>95%) have no deleted slots, so some functions can
// be more efficient with this information.
//
// Callers can also force a rehash via the standard `rehash(0)`,
// which will recompute this value as a side-effect.
//
// See also `CapacityToGrowth()`.
//
// GrowthInfoLowerBound is stored as 8 bits in HashtableInlineData.
// Storing GrowthInfoLowerBound inline avoids branching in the hottest code
// accessing GrowthInfo. It uses 7 bits for the growth left lower bound (0..127)
// and 1 bit to track whether the table may have deleted slots. For tables with
// capacity > kMaxGrowthLeftLowerBound, the remaining growth left is stored in
// units of 64 as an unaligned uint32_t in the backing array, packed alongside
// uint32_t size_hi in a single 8-byte word.

// One byte encoding of lower bound GrowthInfo.
// It encodes number of growth left from 0 to kMaxGrowthLeftLowerBound and
// whether the table has any deleted slots.
class GrowthInfoLowerBound {
 public:
  static constexpr uint8_t kGrowthLeftMask = 0x7Fu;
  static constexpr uint8_t kDeletedBit = 0x80u;
  static constexpr size_t kMaxGrowthLeftLowerBound = 127;
  static_assert(kMaxGrowthLeftLowerBound == kGrowthLeftMask);

  explicit constexpr GrowthInfoLowerBound(uint8_t growth_left)
      : growth_left_(growth_left) {}

  // Returns the raw one byte encoded value of the GrowthInfoLowerBound.
  uint8_t ToRawData() const { return growth_left_; }

  // Returns true if table satisfies two properties:
  // 1. Guaranteed to have no kDeleted slots.
  // 2. There is a place for at least one element to grow.
  constexpr bool HasNoDeletedAndGrowthLeft() const {
    return static_cast<int8_t>(growth_left_) > 0;
  }

  // Returns true if table satisfies two properties:
  // 1. May have kDeleted slots (kDeletedBit == 1).
  // 2. There is a place for at least one element to grow.
  constexpr bool HasDeletedAndGrowthLeft() const {
    return growth_left_ > kDeletedBit;
  }

  // Returns true if the table satisfies two properties:
  // 1. Guaranteed to have no kDeleted slots.
  // 2. There is no growth left.
  constexpr bool HasNoGrowthLeftAndNoDeleted() const {
    return growth_left_ == 0;
  }

  // Returns true if GetGrowthLeft() == 0 and HasNoDeleted() is false.
  // It is slightly more efficient.
  constexpr bool HasNoGrowthLeftAndHaveDeleted() const {
    return growth_left_ == kDeletedBit;
  }

  // Returns true if table guaranteed to have no kDeleted slots.
  constexpr bool HasNoDeleted() const {
    return (growth_left_ & kDeletedBit) == 0;
  }

  // Returns the minimum number of elements left to grow.
  // Use GrowthInfoView::GetGrowthLeftTotal() to get the total number of
  // elements left to grow. For tables with capacity <=
  // kMaxGrowthLeftLowerBound, this is the same as GetGrowthLeftTotal().
  constexpr uint8_t GetGrowthLeft() const {
    return growth_left_ & kGrowthLeftMask;
  }

 private:
  uint8_t growth_left_;
};

// Tables with at least this capacity store the high part of their size,
// `size_hi`, in the backing array (see `CommonFields::size()`). The low bits of
// `size` are stored in `HashtableInlineData`.
inline constexpr size_t kMinCapacityWithSizeHi = 64;

// Stores `num_positions` (`capacity + 1`), `size_lo`, `has_infoz`,
// `blocked_element_count`, `seed`, and `growth_info_lower_bound` packed into a
// single `uint64_t`.
class HashtableInlineData {
 public:
  // The seed occupies the lowest 8 bits of `data_` and is shifted into the top
  // 8 bits of `size_t` when returned by `seed()`.
  static constexpr size_t kSeedBitCount = 8;
  static constexpr size_t kGrowthInfoLowerBoundBitCount = 8;
  static constexpr size_t kBlockedElementBitCount = 3;
  static constexpr size_t kMaxBlockedElementCount =
      (uint64_t{1} << kBlockedElementBitCount) - 1;
  static constexpr size_t kSizeLoBitCount = 6;
  static constexpr size_t kMaxSizeLo = (uint64_t{1} << kSizeLoBitCount) - 1;
  // Tables with capacity >= kMinCapacityWithSizeHi also store `size_hi` in the
  // backing array, with `size = (size_hi << kSizeHiShift) + size_lo`. Debugger
  // pretty printers read these constants.
  static constexpr size_t kSizeHiShift = kSizeLoBitCount - 1;
  static constexpr size_t kSizeLoShift = kSeedBitCount;
  static constexpr uint64_t kSizeLoMask = uint64_t{kMaxSizeLo} << kSizeLoShift;
  static constexpr size_t kHasInfozShift = kSizeLoShift + kSizeLoBitCount;
  static constexpr size_t kNumPositionsShift =
      kHasInfozShift + /*has_infoz*/ 1 + kBlockedElementBitCount +
      kGrowthInfoLowerBoundBitCount;
  static constexpr uint64_t kMinNumPositionsWithSizeHi =
      kMinCapacityWithSizeHi + 1;
  static constexpr uint64_t kMinDataWithSizeHi =
      kMinNumPositionsWithSizeHi << kNumPositionsShift;
  static constexpr uint64_t kMaxNumPositions =
      container_internal::kMaxNumPositions;

  explicit HashtableInlineData(uninitialized_tag_t) {}
  explicit HashtableInlineData(HashtableCapacity capacity, no_seed_empty_tag_t)
      : data_(CapacityBits(capacity)) {}
  HashtableInlineData(HashtableCapacity capacity, full_soo_tag_t,
                      bool has_tried_sampling)
      : data_(CapacityBits(capacity) | kSizeLoOne |
              (has_tried_sampling ? kSooHasTriedSamplingMask : 0)) {}

  HashtableCapacity capacity() const {
    return HashtableCapacity::FromRawData(data_ >> kNumPositionsShift);
  }
  bool is_small() const {
    constexpr uint64_t kMinLargeNumPositions = kMaxSmallNumPositions + 1;
    return data_ < (kMinLargeNumPositions << kNumPositionsShift);
  }
  bool has_size_hi() const { return data_ >= kMinDataWithSizeHi; }

  void set_capacity(HashtableCapacity c) {
    data_ = (data_ & kNonCapacityMask) | CapacityBits(c);
  }
  // Allow for preventing the compiler from optimizing away the store.
  void set_capacity(HashtableCapacity c) volatile {
    data_ = (data_ & kNonCapacityMask) | CapacityBits(c);
  }
  void set_capacity(size_t c) { set_capacity(HashtableCapacity(c)); }

  size_t size_lo() const {
    return static_cast<size_t>((data_ & kSizeLoMask) >> kSizeLoShift);
  }
  void set_size_lo(size_t size_lo) {
    ABSL_SWISSTABLE_ASSERT(size_lo <= kMaxSizeLo);
    data_ = (data_ & ~kSizeLoMask) | (uint64_t{size_lo} << kSizeLoShift);
  }
  void increment_size_lo() {
    ABSL_SWISSTABLE_ASSERT(size_lo() < kMaxSizeLo);
    data_ += kSizeLoOne;
  }
  // Increments `size_lo` by 1. If `size_lo` was `kMaxSizeLo`, resets it to
  // `1 << kSizeHiShift` and returns false so the caller increments `size_hi`.
  bool increment_size_lo_with_carry() {
    return increment_size_lo_with_delta(kSizeLoOne);
  }
  void decrement_size_lo() {
    ABSL_SWISSTABLE_ASSERT(size_lo() > 0);
    data_ -= kSizeLoOne;
  }
  // Returns true if `size_lo` is zero (which implies the table is empty, since
  // `CommonFields` maintains `size_lo > 0` whenever `size() > 0`).
  bool empty() const { return (data_ & kSizeLoMask) == 0; }
  // Returns true if a small table (capacity <= 1) is empty. Note: this is
  // beneficial (compared to empty()) on ARM because kSizeLoOne is a single bit.
  bool empty_when_small() const {
    ABSL_SWISSTABLE_ASSERT(is_small());
    ABSL_SWISSTABLE_ASSERT(size_lo() <= 1);
    return (data_ & kSizeLoOne) == 0;
  }

  // Returns true if an empty SOO table has already queried should_sample_soo().
  bool soo_has_tried_sampling() const {
    return (data_ & kSooHasTriedSamplingMask) != 0;
  }

  // Records that an empty SOO table has tried sampling.
  void set_soo_has_tried_sampling() { data_ |= kSooHasTriedSamplingMask; }

  // Returns the seed shifted into the top `kSeedBitCount` bits of `size_t`.
  PerTableSeed seed() const {
    return PerTableSeed(static_cast<size_t>(data_)
                        << (sizeof(size_t) * 8 - kSeedBitCount));
  }

  void generate_new_seed() { set_seed(NextHashTableSeed()); }

  // We need to use a constant seed when the table is sampled so that sampled
  // hashes use the same seed and can e.g. identify stuck bits accurately.
  void set_sampled_seed() { set_seed(kSampledSeed); }

  bool is_sampled_seed() const { return (data_ & kSeedMask) == kSampledSeed; }

  // Returns true if the table has infoz.
  bool has_infoz() const {
    return ABSL_PREDICT_FALSE((data_ & kHasInfozMask) != 0);
  }

  // Sets the has_infoz bit.
  void set_has_infoz() { data_ |= kHasInfozMask; }

  // Returns the number of blocked elements in the table.
  size_t blocked_element_count() const {
    return (data_ & kBlockedElementMask) >> kBlockedElementsShift;
  }
  // Initializes the number of blocked elements in the table.
  // Requires:
  //   1. `blocked_element_count() == 0`.
  //   2. `count <= kMaxBlockedElementCount`.
  void init_blocked_element_count(uint64_t count) {
    ABSL_SWISSTABLE_ASSERT(blocked_element_count() == 0);
    ABSL_SWISSTABLE_ASSERT(count <= kMaxBlockedElementCount);
    data_ |= count << kBlockedElementsShift;
  }
  void set_blocked_element_count_to_zero() { data_ &= ~kBlockedElementMask; }

  GrowthInfoLowerBound growth_info_lower_bound() const {
    ABSL_SWISSTABLE_ASSERT(!is_small() &&
                           "we do not track growth for small tables");
    return GrowthInfoLowerBound(static_cast<uint8_t>(
        (data_ & kGrowthInfoLowerBoundMask) >> kGrowthInfoLowerBoundShift));
  }

  void set_growth_info_lower_bound(
      GrowthInfoLowerBound growth_info_lower_bound) {
    data_ = (data_ & ~kGrowthInfoLowerBoundMask) |
            (uint64_t{growth_info_lower_bound.ToRawData()}
             << kGrowthInfoLowerBoundShift);
  }

  // Overwrites single empty slot with a full slot.
  // Must be called when growth left lower bound is positive.
  void overwrite_empty_as_full() {
    ABSL_SWISSTABLE_ASSERT(growth_info_lower_bound().GetGrowthLeft() > 0);
    data_ -= kGrowthInfoLowerBoundOne;
  }

  // Same as `increment_size_lo_with_carry()` followed by
  // `overwrite_empty_as_full()`, with a single addition.
  bool increment_size_lo_and_overwrite_empty_as_full() {
    ABSL_SWISSTABLE_ASSERT(growth_info_lower_bound().GetGrowthLeft() > 0);
    return increment_size_lo_with_delta(kSizeLoOne - kGrowthInfoLowerBoundOne);
  }

  // Overwrites single full slot with an empty slot.
  // Must be called when growth left lower bound is less than
  // kMaxGrowthLeftLowerBound.
  void overwrite_full_as_empty_in_lower_bound() {
    increment_growth_info_lower_bound(1);
  }

  // Increments the growth left lower bound by the given increment.
  // Must be called when the growth left lower bound + increment does not exceed
  // kMaxGrowthLeftLowerBound.
  void increment_growth_info_lower_bound(size_t increment) {
    ABSL_SWISSTABLE_ASSERT(growth_info_lower_bound().GetGrowthLeft() +
                               increment <=
                           GrowthInfoLowerBound::kMaxGrowthLeftLowerBound);
    data_ += uint64_t{increment} << kGrowthInfoLowerBoundShift;
  }

  // Decrements the growth left lower bound by the given decrement.
  // Must be called when the growth left lower bound is at least decrement.
  void decrement_growth_info_lower_bound(size_t decrement) {
    ABSL_SWISSTABLE_ASSERT(growth_info_lower_bound().GetGrowthLeft() >=
                           decrement);
    data_ -= uint64_t{decrement} << kGrowthInfoLowerBoundShift;
  }

  // Overwrites specified control element with full slot.
  // Must be called when growth left lower bound is >= IsEmpty(ctrl).
  void overwrite_control_as_full(ctrl_t ctrl) {
    ABSL_SWISSTABLE_ASSERT(growth_info_lower_bound().GetGrowthLeft() >=
                           static_cast<size_t>(IsEmpty(ctrl)));
    data_ -= static_cast<size_t>(IsEmpty(ctrl)) << kGrowthInfoLowerBoundShift;
  }

  // Overwrites single full slot with a deleted slot.
  void overwrite_full_as_deleted() {
    data_ |= (GrowthInfoLowerBound::kDeletedBit << kGrowthInfoLowerBoundShift);
  }

  void set_no_seed_for_testing() { data_ &= ~kSeedMask; }

 private:
  // Bit layout of `data_` from MSB to LSB:
  // (38 bits)      : num_positions (`capacity + 1`)
  // (8 bits)       : growth_info_lower_bound
  // (3 bits)       : blocked_element_count
  // (1 bit)        : has_infoz
  // (6 bits)       : size_lo (`size_hi` is in the backing array for
  //                  capacity >= kMinCapacityWithSizeHi)
  // (8 bits)       : seed (in the lowest bits so `seed()` is a single shift)
  static constexpr uint64_t kSeedMask = (uint64_t{1} << kSeedBitCount) - 1;
  static constexpr uint64_t kSizeLoOne = uint64_t{1} << kSizeLoShift;
  static constexpr uint64_t kHasInfozMask = uint64_t{1} << kHasInfozShift;
  // TODO(b/187512498): get rid of blocked elements now that we have
  // non-power-of-2 capacities.
  static constexpr size_t kBlockedElementsShift =
      kHasInfozShift + /*has_infoz*/ 1;
  static constexpr uint64_t kBlockedElementMask =
      uint64_t{kMaxBlockedElementCount} << kBlockedElementsShift;
  static constexpr size_t kGrowthInfoLowerBoundShift =
      kBlockedElementsShift + kBlockedElementBitCount;
  static constexpr uint64_t kGrowthInfoLowerBoundOne =
      uint64_t{1} << kGrowthInfoLowerBoundShift;
  static constexpr uint64_t kGrowthInfoLowerBoundMask =
      uint64_t{0xff} << kGrowthInfoLowerBoundShift;
  static_assert(kGrowthInfoLowerBoundShift + kGrowthInfoLowerBoundBitCount ==
                kNumPositionsShift);
  static constexpr uint64_t kNonCapacityMask =
      (uint64_t{1} << kNumPositionsShift) - 1;
  static_assert(kMinCapacityWithSizeHi <= kMaxSizeLo + 1);
  // For SOO tables, the seed is unused, and its lowest bit is repurposed to
  // track whether the table has already queried should_sample_soo().
  static constexpr uint64_t kSooHasTriedSamplingMask = 1;

  // We need to use a constant seed when the table is sampled so that sampled
  // hashes use the same seed and can e.g. identify stuck bits accurately.
  static constexpr uint8_t kSampledSeed = (1 << kSeedBitCount) - 1;

  // Returns the bits of `data_` that encode `capacity`.
  static uint64_t CapacityBits(HashtableCapacity capacity) {
    ABSL_SWISSTABLE_ASSERT(capacity.ToRawData() <
                           (uint64_t{1} << (64 - kNumPositionsShift)));
    return capacity.ToRawData() << kNumPositionsShift;
  }

  void set_seed(uint8_t seed) { data_ = (data_ & ~kSeedMask) | seed; }

  // Adds `delta` (which must increment `size_lo` by 1) to `data_`. When
  // `size_lo` wraps past `kMaxSizeLo` and carries into `has_infoz`, subtracts
  // half the carry to undo it and reset `size_lo` to `1 << kSizeHiShift`,
  // returning false.
  bool increment_size_lo_with_delta(uint64_t delta) {
    data_ += delta;
    if (ABSL_PREDICT_TRUE((data_ & kSizeLoMask) != 0)) {
      return true;
    }
    data_ -= kSizeLoOne << (kSizeLoBitCount - 1);
    return false;
  }

  uint64_t data_;
};

static_assert(sizeof(HashtableCapacity) == 8);
static_assert(sizeof(HashtableInlineData) == 8);

// For large tables, we limit the number of blocked elements to maintain O(1)
// average case lookup complexity.
constexpr size_t kMaxBlockedElementsForLargeTables = 5;
static_assert(kMaxBlockedElementsForLargeTables <=
              HashtableInlineData::kMaxBlockedElementCount);

// H1 determines the initial probe offset via `ProbeCapacity::H1ToOffset` (using
// the high bits of H1, where the per-table seed is XORed).
inline size_t H1(size_t hash) { return hash; }

// Returns the high `sizeof(size_t) * 8` bits of the full product `a * b`.
inline size_t MultiplyHigh(size_t a, size_t b) {
  if constexpr (sizeof(size_t) == 8) {
    return static_cast<size_t>(absl::Uint128High64(absl::uint128{a} * b));
  } else {
    return static_cast<size_t>((uint64_t{a} * b) >> 32);
  }
}

// Extracts the H2 portion of a hash: the 7 least significant bits.
//
// These are used as an occupied control byte.
inline h2_t H2(size_t hash) { return hash & 0x7f; }

// Returns a bitmask of the hash bits used by H2(). For testing only.
size_t TestOnlyH2Mask();

// Returns a bitmask of hash bits unused by SwissTable (ignored when computing
// stuck bits). For testing only.
size_t TestOnlyIgnoredBitsMask();

// Returns a bitmask of the hash bits in `info` that were stuck (always 0 or
// always 1 across all sampled insertions), ignoring TestOnlyIgnoredBitsMask().
// For testing only.
size_t TestOnlyStuckBits(const HashtablezInfo& info);

// When there is an insertion with no reserved growth, we rehash with
// probability `min(1, RehashProbabilityConstant() / capacity())`. Using a
// constant divided by capacity ensures that inserting N elements is still O(N)
// in the average case. Using the constant 16 means that we expect to rehash ~8
// times more often than when generations are disabled. We are adding expected
// rehash_probability * #insertions/capacity_growth = 16/capacity * ((7/8 -
// 7/16) * capacity)/capacity_growth = ~7 extra rehashes per capacity growth.
inline size_t RehashProbabilityConstant() { return 16; }

class CommonFieldsGenerationInfoEnabled {
  // A sentinel value for reserved_growth_ indicating that we just ran out of
  // reserved growth on the last insertion. When reserve is called and then
  // insertions take place, reserved_growth_'s state machine is N, ..., 1,
  // kReservedGrowthJustRanOut, 0.
  static constexpr size_t kReservedGrowthJustRanOut =
      (std::numeric_limits<size_t>::max)();

 public:
  CommonFieldsGenerationInfoEnabled() = default;
  CommonFieldsGenerationInfoEnabled(CommonFieldsGenerationInfoEnabled&& that)
      : reserved_growth_(that.reserved_growth_),
        reservation_size_(that.reservation_size_),
        generation_(that.generation_) {
    that.reserved_growth_ = 0;
    that.reservation_size_ = 0;
    that.generation_ = EmptyGeneration();
  }
  CommonFieldsGenerationInfoEnabled& operator=(
      CommonFieldsGenerationInfoEnabled&&) = default;

  // Whether we should rehash on insert in order to detect bugs of using invalid
  // references. We rehash on the first insertion after reserved_growth_ reaches
  // 0 after a call to reserve. We also do a rehash with low probability
  // whenever reserved_growth_ is zero.
  bool should_rehash_for_bug_detection_on_insert(size_t capacity) const;
  void maybe_increment_generation_on_insert() {
    if (reserved_growth_ == kReservedGrowthJustRanOut) reserved_growth_ = 0;

    if (reserved_growth_ > 0) {
      if (--reserved_growth_ == 0) reserved_growth_ = kReservedGrowthJustRanOut;
    } else {
      increment_generation();
    }
  }
  void increment_generation() { *generation_ = NextGeneration(*generation_); }
  void reset_reserved_growth(size_t reservation, size_t size) {
    reserved_growth_ = reservation - size;
  }
  void update_for_reserve(size_t reservation, size_t size) {
    const size_t current =
        reserved_growth_ == kReservedGrowthJustRanOut ? 0 : reserved_growth_;
    if (reservation > size) {
      reserved_growth_ = (std::max)(current, reservation - size);
    }
    reservation_size_ = (std::max)(reservation_size_, reservation);
  }
  void clear_reservation() {
    reserved_growth_ = 0;
    reservation_size_ = 0;
  }
  size_t reserved_growth() const { return reserved_growth_; }
  void set_reserved_growth(size_t r) { reserved_growth_ = r; }
  size_t reservation_size() const { return reservation_size_; }
  void set_reservation_size(size_t r) { reservation_size_ = r; }
  GenerationType generation() const { return *generation_; }
  void set_generation(GenerationType g) { *generation_ = g; }
  GenerationType* generation_ptr() const { return generation_; }
  void set_generation_ptr(GenerationType* g) { generation_ = g; }

 private:
  // The number of insertions remaining that are guaranteed to not rehash due to
  // a prior call to reserve. Note: we store reserved growth in addition to
  // reservation size because calls to erase() decrease size_ but don't decrease
  // reserved growth.
  size_t reserved_growth_ = 0;
  // The maximum argument to reserve() since the container was cleared. We need
  // to keep track of this, in addition to reserved growth, because we reset
  // reserved growth to this when erase(begin(), end()) is called.
  size_t reservation_size_ = 0;
  // Pointer to the generation counter, which is used to validate iterators and
  // is stored in the backing array between the control bytes and the slots.
  // Note that we can't store the generation inside the container itself and
  // keep a pointer to the container in the iterators because iterators must
  // remain valid when the container is moved.
  // Note: we could derive this pointer from the control pointer, but it makes
  // the code more complicated, and there's a benefit in having the sizes of
  // raw_hash_set in sanitizer mode and non-sanitizer mode a bit more different,
  // which is that tests are less likely to rely on the size remaining the same.
  GenerationType* generation_ = EmptyGeneration();
};

class CommonFieldsGenerationInfoDisabled {
 public:
  CommonFieldsGenerationInfoDisabled() = default;
  CommonFieldsGenerationInfoDisabled(CommonFieldsGenerationInfoDisabled&&) =
      default;
  CommonFieldsGenerationInfoDisabled& operator=(
      CommonFieldsGenerationInfoDisabled&&) = default;

  bool should_rehash_for_bug_detection_on_insert(size_t) const { return false; }
  void maybe_increment_generation_on_insert() {}
  void increment_generation() {}
  void reset_reserved_growth(size_t, size_t) {}
  void update_for_reserve(size_t, size_t) {}
  void clear_reservation() {}
  size_t reserved_growth() const { return 0; }
  void set_reserved_growth(size_t) {}
  size_t reservation_size() const { return 0; }
  void set_reservation_size(size_t) {}
  GenerationType generation() const { return 0; }
  void set_generation(GenerationType) {}
  GenerationType* generation_ptr() const { return nullptr; }
  void set_generation_ptr(GenerationType*) {}
};

class HashSetIteratorGenerationInfoEnabled {
 public:
  HashSetIteratorGenerationInfoEnabled() = default;
  explicit HashSetIteratorGenerationInfoEnabled(
      const GenerationType* generation_ptr)
      : generation_ptr_(generation_ptr), generation_(*generation_ptr) {}

  GenerationType generation() const { return generation_; }
  void reset_generation() { generation_ = *generation_ptr_; }
  const GenerationType* generation_ptr() const { return generation_ptr_; }
  void set_generation_ptr(const GenerationType* ptr) { generation_ptr_ = ptr; }

 private:
  const GenerationType* generation_ptr_ = EmptyGeneration();
  GenerationType generation_ = *generation_ptr_;
};

class HashSetIteratorGenerationInfoDisabled {
 public:
  HashSetIteratorGenerationInfoDisabled() = default;
  explicit HashSetIteratorGenerationInfoDisabled(const GenerationType*) {}

  GenerationType generation() const { return 0; }
  void reset_generation() {}
  const GenerationType* generation_ptr() const { return nullptr; }
  void set_generation_ptr(const GenerationType*) {}
};

#ifdef ABSL_SWISSTABLE_ENABLE_GENERATIONS
using CommonFieldsGenerationInfo = CommonFieldsGenerationInfoEnabled;
using HashSetIteratorGenerationInfo = HashSetIteratorGenerationInfoEnabled;
#else
using CommonFieldsGenerationInfo = CommonFieldsGenerationInfoDisabled;
using HashSetIteratorGenerationInfo = HashSetIteratorGenerationInfoDisabled;
#endif

// Returns the number of "cloned control bytes".
//
// This is the number of control bytes that are present both at the beginning
// of the control byte array and at the end, such that we can create a
// `Group::kWidth`-width probe window starting from any control byte.
constexpr size_t NumClonedBytes() { return Group::kWidth - 1; }

// Returns the number of control bytes including cloned assuming large table.
constexpr size_t NumControlBytesForLargeTable(size_t capacity) {
  ABSL_SWISSTABLE_ASSERT(!IsSmallCapacity(capacity));
  return capacity + 1 + NumClonedBytes();
}
// Returns the number of control bytes including cloned.
constexpr size_t NumControlBytes(size_t capacity) {
  return IsSmallCapacity(capacity) ? 0 : NumControlBytesForLargeTable(capacity);
}

// Returns the size in bytes a table with the given capacity uses for
// backing-array overflow metadata (growth_left_overflow and size_hi packed as
// two uint32_ts). Returns 0 for smaller tables whose size and growth info fit
// inline.
constexpr size_t OverflowMetadataSizeForCapacity(size_t capacity) {
  static_assert(kMinCapacityWithSizeHi <=
                GrowthInfoLowerBound::kMaxGrowthLeftLowerBound + 1);
  return capacity >= kMinCapacityWithSizeHi ? sizeof(uint64_t) : 0;
}

// Computes the size of the metadata before the control bytes. infoz,
// growth_left_overflow, size_hi, and generation are stored at the beginning of
// the backing array.
constexpr size_t MetadataBeforeControlSize(bool has_infoz, size_t capacity) {
  if (ABSL_PREDICT_FALSE(has_infoz)) {
    // Always allocate the 8-byte overflow word for sampled tables to allow
    // branchless access to the infoz pointer.
    return sizeof(HashtablezInfoHandle) + sizeof(uint64_t) +
           NumGenerationBytes();
  }
  return OverflowMetadataSizeForCapacity(capacity) + NumGenerationBytes();
}

// Returns the offset of the next item after `offset` that is aligned to `align`
// bytes. `align` must be a power of two.
constexpr size_t AlignUpTo(size_t offset, size_t align) {
  return (offset + align - 1) & (~align + 1);
}

// Same as `AlignUpTo(offset, align_mask + 1)`. `align_mask` must be one less
// than a power of two. Taking the mask avoids negating the alignment (and with
// BMI1 the computation is just `add` + `andn`).
constexpr size_t AlignUpToMask(size_t offset, size_t align_mask) {
  return (offset + align_mask) & ~align_mask;
}

// Helper class for computing offsets and allocation size of hash set fields.
class RawHashSetLayout {
 public:
  // `slot_align_mask` is `alignof(slot_type) - 1`.
  explicit RawHashSetLayout(size_t capacity, size_t slot_size,
                            size_t slot_align_mask, bool has_infoz,
                            size_t blocked_element_count) {
    ABSL_SWISSTABLE_ASSERT(IsValidCapacity(capacity));
    const size_t metadata_size = MetadataBeforeControlSize(has_infoz, capacity);
    const size_t num_control_bytes = NumControlBytes(capacity);
    slot_offset_ =
        AlignUpToMask(metadata_size + num_control_bytes, slot_align_mask);
    ABSL_SWISSTABLE_ASSERT(
        slot_size <=
        ((std::numeric_limits<size_t>::max)() - slot_offset_) / capacity);
    control_offset_ = slot_offset_ - num_control_bytes;
    generation_offset_ = control_offset_ - NumGenerationBytes();
    ABSL_SWISSTABLE_ASSERT(!IsSmallCapacity(capacity) ||
                           control_offset_ == slot_offset_);
    alloc_size_ = slot_offset_ + (capacity - blocked_element_count) * slot_size;
  }

  // Creates a layout for a small non-SOO table growing from capacity
  // 0 -> 1 (`size == 0`) or 1 -> 3 (`size == 1`).
  static RawHashSetLayout CreateForSmallNonSooGrowth(size_t size,
                                                     size_t slot_size,
                                                     size_t slot_align_mask,
                                                     bool has_infoz);

  // Returns precomputed offset from the start of the backing allocation of
  // control.
  size_t control_offset() const { return control_offset_; }

  // Given the capacity of a table, computes the offset (from the start of the
  // backing allocation) of the generation counter (if it exists).
  size_t generation_offset() const { return generation_offset_; }

  // Given the capacity of a table, computes the offset (from the start of the
  // backing allocation) at which the slots begin.
  size_t slot_offset() const { return slot_offset_; }

  // Given the capacity of a table, computes the total size of the backing
  // array.
  size_t alloc_size() const { return alloc_size_; }

  // Returns the largest multiple of 16 additional slots that fit within
  // `max_alloc_bytes` beyond `alloc_size()`.
  //
  // Requires:
  //   - `this` was constructed with
  //     `capacity > kNonPowerOfTwoReserveThreshold`, `slot_align_mask < 16`,
  //     `blocked_element_count == 0`, and the same `slot_size`.
  //   - `max_alloc_bytes >= alloc_size()`.
  size_t MaxExtraCapacityForAllocatedBytes(size_t max_alloc_bytes,
                                           size_t slot_size) const {
    static_assert(kNonPowerOfTwoReserveThreshold + 1 >= kMinCapacityWithSizeHi);
    ABSL_SWISSTABLE_ASSERT(max_alloc_bytes >= alloc_size_);
    const size_t extra_bytes = max_alloc_bytes - alloc_size_;
    const size_t bytes_per_group = 16 * (slot_size + 1);
    if (extra_bytes < bytes_per_group) return 0;
    return 16 * (extra_bytes / bytes_per_group);
  }

  // Expands the layout in place by `extra_capacity` (a multiple of 16).
  //
  // Requires the same preconditions as `MaxExtraCapacityForAllocatedBytes`, and
  // `alloc_size() + extra_capacity * (slot_size + 1)` must not overflow. Above
  // `kNonPowerOfTwoReserveThreshold`, `MetadataBeforeControlSize` is constant
  // and `slot_align_mask + 1` divides 16, so adding `extra_capacity` slots
  // leaves `control_offset_` and `generation_offset_` unchanged while shifting
  // `slot_offset_` by `extra_capacity` and growing `alloc_size_` by
  // `extra_capacity * (slot_size + 1)`.
  void AddCapacity(size_t extra_capacity, size_t slot_size) {
    ABSL_SWISSTABLE_ASSERT((extra_capacity & 15) == 0);
    slot_offset_ += extra_capacity;
    alloc_size_ += extra_capacity * (slot_size + 1);
  }

 private:
  explicit RawHashSetLayout(uninitialized_tag_t) {}

  size_t control_offset_;
  size_t generation_offset_;
  size_t slot_offset_;
  size_t alloc_size_;
};

struct HashtableFreeFunctionsAccess;

// This allows us to work around an uninitialized memory warning when
// constructing begin() iterators in empty hashtables.
template <typename T>
union MaybeInitializedPtr {
  T* get() const { ABSL_SWISSTABLE_IGNORE_UNINITIALIZED_RETURN(p); }
  void set(T* ptr) { p = ptr; }

  T* p;
};

struct HeapPtrs {
  // The control bytes (and, also, a pointer near to the base of the backing
  // array).
  //
  // This contains `capacity + 1 + NumClonedBytes()` entries.
  //
  // Note that growth_info is stored immediately before this pointer.
  // May be uninitialized for small tables.
  MaybeInitializedPtr<ctrl_t> control;
};

// Returns the maximum size of the SOO slot.
constexpr size_t MaxSooSlotSize() { return sizeof(HeapPtrs); }

// Manages the backing array pointers or the SOO slot. When raw_hash_set::is_soo
// is true, the SOO slot is stored in `soo_data`. Otherwise, we use `heap`.
union HeapOrSoo {
  MaybeInitializedPtr<ctrl_t>& control() {
    ABSL_SWISSTABLE_IGNORE_UNINITIALIZED_RETURN(heap.control);
  }
  MaybeInitializedPtr<ctrl_t> control() const {
    ABSL_SWISSTABLE_IGNORE_UNINITIALIZED_RETURN(heap.control);
  }
  void* get_soo_data() {
    ABSL_SWISSTABLE_IGNORE_UNINITIALIZED_RETURN(soo_data);
  }
  const void* get_soo_data() const {
    ABSL_SWISSTABLE_IGNORE_UNINITIALIZED_RETURN(soo_data);
  }

  HeapPtrs heap;
  unsigned char soo_data[MaxSooSlotSize()];
};

// Returns true if a slot with the given size and alignment can be stored inline
// in `HeapOrSoo`, i.e. small object optimization (SOO) is used for it.
constexpr bool FitsInSooSlot(size_t slot_size, size_t slot_align) {
  return slot_size <= sizeof(HeapOrSoo) && slot_align <= alignof(HeapOrSoo);
}

class CommonFields;
struct PolicyFunctions;

// RAII object that guards against reentrant calls to hash table methods in
// debug mode.
class ReentranceGuard {
 public:
#ifdef NDEBUG
  explicit ReentranceGuard(CommonFields&) {}
#else   // NDEBUG
  explicit ReentranceGuard(CommonFields& common);
  ~ReentranceGuard();

 private:
  CommonFields& common_;
  HashtableCapacity capacity_;
#endif  // NDEBUG
};

// CommonFields hold the fields in raw_hash_set that do not depend
// on template parameters. This allows us to conveniently pass all
// of this state to helper functions as a single argument.
class CommonFields : public CommonFieldsGenerationInfo {
 public:
  explicit CommonFields(soo_tag_t)
      : inline_data_(HashtableCapacity(SooCapacity()), no_seed_empty_tag_t{}) {}
  explicit CommonFields(full_soo_tag_t, bool has_tried_sampling)
      : inline_data_(HashtableCapacity(SooCapacity()), full_soo_tag_t{},
                     has_tried_sampling) {}
  explicit CommonFields(non_soo_tag_t)
      : inline_data_(HashtableCapacity(0), no_seed_empty_tag_t{}) {}
  // For use in swapping.
  explicit CommonFields(uninitialized_tag_t)
      : inline_data_(uninitialized_tag_t{}) {}

  // Not copyable
  CommonFields(const CommonFields&) = delete;
  CommonFields& operator=(const CommonFields&) = delete;

  // Copy with guarantee that it is not SOO.
  CommonFields(non_soo_tag_t, const CommonFields& that)
      : inline_data_(that.inline_data_), heap_or_soo_(that.heap_or_soo_) {}

  // Movable
  CommonFields(CommonFields&& that) = default;
  CommonFields& operator=(CommonFields&&) = default;

  template <bool kSooEnabled>
  static CommonFields CreateDefault() {
    return kSooEnabled ? CommonFields{soo_tag_t{}}
                       : CommonFields{non_soo_tag_t{}};
  }

  // The inline data for SOO is written on top of control_/slots_.
  const void* soo_data() const { return heap_or_soo_.get_soo_data(); }
  void* soo_data() { return heap_or_soo_.get_soo_data(); }

  ctrl_t* control() const {
    ABSL_SWISSTABLE_ASSERT(capacity() > 0);
    ctrl_t* ctrl = heap_or_soo_.control().get();
    ABSL_SWISSTABLE_IGNORE_UNINITIALIZED(ABSL_ASSUME(ctrl != nullptr));
    ABSL_SWISSTABLE_IGNORE_UNINITIALIZED_RETURN(ctrl);
  }

  void set_control(ctrl_t* c) { heap_or_soo_.control().set(c); }

  // Returns pointer to the slots of a table with explicit capacity that must be
  // equal to the actual capacity of the table.
  // Table must be large.
  // Note: we can't use `slots()` because Qt defines `slots` as a macro.
  // Note: we take `ctrl` as a parameter so that raw_hash_set can benefit from
  // the separate storage assumption.
  ABSL_ATTRIBUTE_ALWAYS_INLINE void* slot_array(ctrl_t* ctrl,
                                                size_t capacity) const {
    ABSL_SWISSTABLE_ASSERT(ctrl == this->control());
    ABSL_ASSUME(capacity > kMaxSmallCapacity);
    return ctrl + NumControlBytesForLargeTable(capacity);
  }
  ABSL_ATTRIBUTE_ALWAYS_INLINE void* slot_array(size_t cap) const {
    return slot_array(control(), cap);
  }
  // Returns pointer to the single slot of a table with capacity 1.
  void* single_non_soo_slot() const {
    ABSL_SWISSTABLE_ASSERT(capacity() == 1);
    return control();
  }

  // The number of filled slots: `size_lo` inline, plus
  // `size_hi << kSizeHiShift` from the backing array for capacity >=
  // kMinCapacityWithSizeHi. We maintain `size_lo > 0` whenever `size() > 0` so
  // `empty()` only needs to inspect `inline_data_`. Because `size_lo` spans
  // `[1, (2 << kSizeHiShift) - 1]` for non-empty tables, carries and borrows
  // both reset `size_lo` to `1 << kSizeHiShift`, providing hysteresis so
  // alternating insertions and erasures do not thrash `size_hi`.
  size_t size() const {
    const size_t lo = inline_data_.size_lo();
    if (!inline_data_.has_size_hi()) return lo;
    const size_t hi = GetSizeHi();
    ABSL_SWISSTABLE_ASSERT(lo > 0 || hi == 0);
    return (hi << HashtableInlineData::kSizeHiShift) + lo;
  }
  void set_size(size_t size) {
    if (size == 0) {
      set_size_to_zero();
      return;
    }
    if (inline_data_.has_size_hi()) {
      constexpr size_t kSizeHiShift = HashtableInlineData::kSizeHiShift;
      inline_data_.set_size_lo(
          ((size - 1) & ((size_t{1} << kSizeHiShift) - 1)) + 1);
      SetSizeHi((size - 1) >> kSizeHiShift);
    } else {
      ABSL_SWISSTABLE_ASSERT(size <= HashtableInlineData::kMaxSizeLo);
      inline_data_.set_size_lo(size);
    }
  }
  // Sets the size to zero, but keeps hashinfoz bit and seed.
  void set_size_to_zero() {
    inline_data_.set_size_lo(0);
    if (inline_data_.has_size_hi()) SetSizeHi(0);
  }
  void set_empty_soo() {
    AssertInSooMode();
    inline_data_.set_size_lo(0);
  }
  void set_full_soo() {
    AssertInSooMode();
    ABSL_SWISSTABLE_ASSERT(empty());
    inline_data_.increment_size_lo();
  }
  void increment_size() {
    ABSL_SWISSTABLE_ASSERT(size() < capacity());
    if (ABSL_PREDICT_FALSE(!inline_data_.increment_size_lo_with_carry())) {
      SetSizeHi(GetSizeHi() + 1);
    }
  }
  void decrement_size() {
    ABSL_SWISSTABLE_ASSERT(!empty());
    inline_data_.decrement_size_lo();
    if (ABSL_PREDICT_FALSE(inline_data_.empty())) {
      if (!inline_data_.has_size_hi()) return;
      const size_t size_hi = GetSizeHi();
      if (size_hi == 0) return;
      inline_data_.set_size_lo(size_t{1} << HashtableInlineData::kSizeHiShift);
      SetSizeHi(size_hi - 1);
    }
  }
  void decrement_small_size() {
    ABSL_SWISSTABLE_ASSERT(is_small());
    ABSL_SWISSTABLE_ASSERT(!empty_when_small());
    inline_data_.decrement_size_lo();
  }
  bool empty() const {
    ABSL_SWISSTABLE_ASSERT(!inline_data_.empty() ||
                           !inline_data_.has_size_hi() || GetSizeHi() == 0);
    return inline_data_.empty();
  }
  bool empty_when_small() const { return inline_data_.empty_when_small(); }
  void set_soo_has_tried_sampling() {
    inline_data_.set_soo_has_tried_sampling();
  }
  bool soo_has_tried_sampling() const {
    return inline_data_.soo_has_tried_sampling();
  }

  // The seed used for the hash function.
  PerTableSeed seed() const { return inline_data_.seed(); }
  // Generates a new seed the hash function.
  // The table will be invalidated if `!empty()` because hash is being changed.
  // In such cases, we will need to rehash the table.
  void generate_new_seed(bool has_infoz) {
    // Note: we can't use has_infoz() here because we set has_infoz later than
    // we generate the seed.
    if (ABSL_PREDICT_FALSE(has_infoz)) {
      inline_data_.set_sampled_seed();
      return;
    }
    inline_data_.generate_new_seed();
  }
  void set_no_seed_for_testing() {
    ABSL_SWISSTABLE_ASSERT(!has_infoz());
    inline_data_.set_no_seed_for_testing();
  }

  HashtableCapacity capacity_impl() const {
    HashtableCapacity cap = inline_data_.capacity();
    ABSL_SWISSTABLE_ASSERT(cap.IsValid());
    return cap;
  }
  size_t capacity() const { return capacity_impl().capacity(); }
  // We have a separate alias for callsites in which the capacity may be
  // invalid.
  HashtableCapacity maybe_invalid_capacity() const {
    return inline_data_.capacity();
  }
  void set_capacity(HashtableCapacity c) { inline_data_.set_capacity(c); }
  // Allow for preventing the compiler from optimizing away the store.
  void set_capacity(HashtableCapacity c) volatile {
    inline_data_.set_capacity(c);
  }
  void set_capacity(size_t c) {
    set_capacity(HashtableCapacity(c));
  }
  bool is_small() const { return inline_data_.is_small(); }

  // Returns the GrowthInfoLowerBound of the table.
  // This value is used to determine the minimum number of elements that can be
  // inserted into the table before a rehash is required.
  GrowthInfoLowerBound GetGrowthInfoLowerBound() const {
    return inline_data_.growth_info_lower_bound();
  }

  // Returns the number of growth left in the lower bound of the table.
  size_t GetGrowthLeftLowerBound() const {
    return inline_data_.growth_info_lower_bound().GetGrowthLeft();
  }

  // The number of slots we can still fill without needing to rehash.
  // Hot code paths should try to work with GetGrowthLeftLowerBound() instead.
  size_t GetGrowthLeftTotalSlow(size_t capacity) const;

  // Initializes the GrowthInfo assuming we can grow `growth_left` elements
  // and there are no kDeleted slots in the table.
  void InitGrowthLeftNoDeleted(size_t growth_left, size_t capacity);

  // Modifies the GrowthInfo to mark full element as deleted.
  void OverwriteFullAsDeleted() { inline_data_.overwrite_full_as_deleted(); }

  // Modifies the GrowthInfo to mark empty element as full.
  // Requires: GetGrowthLeftLowerBound() > 0.
  void OverwriteEmptyAsFull() { inline_data_.overwrite_empty_as_full(); }

  // Same as `increment_size()` followed by `OverwriteEmptyAsFull()`, with a
  // single update of `inline_data_` in the common case.
  void IncrementSizeAndOverwriteEmptyAsFull() {
    ABSL_SWISSTABLE_ASSERT(size() < capacity());
    if (ABSL_PREDICT_FALSE(
            !inline_data_.increment_size_lo_and_overwrite_empty_as_full())) {
      SetSizeHi(GetSizeHi() + 1);
    }
  }

  // Modifies the control byte to mark the element as full.
  // Requires: GetGrowthLeftLowerBound() > IsEmpty(ctrl).
  void OverwriteControlAsFull(ctrl_t ctrl) {
    inline_data_.overwrite_control_as_full(ctrl);
  }

  // Modifies the GrowthInfo to mark full element as empty.
  void OverwriteFullAsEmpty();

  // Returns a GrowthInfoLowerBound object containing the information
  // about minimum growth left.
  // It guarantees that GetGrowthLeft() will be > 0 if GetGrowthLeftTotal() > 0.
  // It may optionally borrow some growth left from the full_growth_info.
  GrowthInfoLowerBound RebalanceGrowthLeftLowerBound(size_t capacity);

  bool has_infoz() const { return inline_data_.has_infoz(); }
  void set_has_infoz() {
    ABSL_SWISSTABLE_ASSERT(inline_data_.is_sampled_seed());
    inline_data_.set_has_infoz();
  }

  HashtablezInfoHandle infoz_from_control(ctrl_t* ctrl) const;
  HashtablezInfoHandle infoz_ptr() const;

  HashtablezInfoHandle infoz() {
    return has_infoz() ? infoz_ptr() : HashtablezInfoHandle();
  }
  void set_infoz(HashtablezInfoHandle infoz);

  bool should_rehash_for_bug_detection_on_insert() const {
    return CommonFieldsGenerationInfo::
        should_rehash_for_bug_detection_on_insert(capacity());
  }
  void annotate_for_bug_detection_on_move(CommonFields& that,
                                          const PolicyFunctions& policy);
  void reset_reserved_growth(size_t reservation) {
    CommonFieldsGenerationInfo::reset_reserved_growth(reservation, size());
  }
  void update_for_reserve(size_t reservation) {
    CommonFieldsGenerationInfo::update_for_reserve(reservation, size());
  }

  // Returns the number of blocked elements in the table.
  // Blocked elements are located at the end of the table and do not have
  // corresponding slots.
  // Control bytes are set to kSentinel for blocked elements.
  size_t blocked_element_count() const {
    return inline_data_.blocked_element_count();
  }
  // Initializes the number of blocked elements in the table.
  // Requires:
  //   1. `blocked_element_count() == 0`.
  //   2. `count <= kMaxBlockedElementCount`.
  void init_blocked_element_count(size_t count) {
    inline_data_.init_blocked_element_count(count);
  }
  void set_blocked_element_count_to_zero() {
    inline_data_.set_blocked_element_count_to_zero();
  }

  // The size of the backing array allocation.
  size_t alloc_size(size_t slot_size, size_t slot_align) const {
    return RawHashSetLayout(capacity(), slot_size,
                            /*slot_align_mask=*/slot_align - 1, has_infoz(),
                            blocked_element_count())
        .alloc_size();
  }

  // Move fields other than heap_or_soo_.
  void move_non_heap_or_soo_fields(CommonFields& that) {
    static_cast<CommonFieldsGenerationInfo&>(*this) =
        std::move(static_cast<CommonFieldsGenerationInfo&>(that));
    inline_data_ = that.inline_data_;
  }

  // Returns the number of control bytes set to kDeleted. For testing only.
  size_t TombstonesCount() const {
    return static_cast<size_t>(
        std::count(control(), control() + capacity(), ctrl_t::kDeleted));
  }

  const HashtableInlineData& inline_data_for_testing() const {
    return inline_data_;
  }
  size_t size_hi_for_testing() const { return GetSizeHi(); }

  // Asserts that the capacity is not a sentinel invalid value.
  void AssertNotDebugCapacity() const {
    if constexpr (SwisstableGenerationsOrDebugEnabled()) {
      if (ABSL_PREDICT_FALSE(!maybe_invalid_capacity().IsValid())) {
        AssertNotDebugCapacityImpl();
      }
    }
  }

 private:
  // Tables with capacity >= kMinCapacityWithSizeHi store size_hi as an
  // unaligned uint32_t kSizeHiOffset bytes before the control bytes (right
  // before the generation bytes), immediately preceded by an unaligned
  // uint32_t growth_left_overflow in units of kGrowthLeftOverflowUnit.
  // Debugger pretty printers read kSizeHiOffset.
  static constexpr size_t kSizeHiOffset =
      sizeof(uint32_t) + NumGenerationBytes();
  static constexpr size_t kGrowthLeftOverflowOffset =
      sizeof(uint32_t) + kSizeHiOffset;
  static constexpr size_t kGrowthLeftOverflowShift = 6;
  static constexpr size_t kGrowthLeftOverflowUnit =
      size_t{1} << kGrowthLeftOverflowShift;
  static_assert(kGrowthLeftOverflowUnit * 2 - 1 ==
                GrowthInfoLowerBound::kMaxGrowthLeftLowerBound);
  static_assert(((kMaxNumPositions - 1) >> HashtableInlineData::kSizeHiShift) <=
                (std::numeric_limits<uint32_t>::max)());
  static_assert(((kMaxNumPositions - 1) >> kGrowthLeftOverflowShift) <=
                (std::numeric_limits<uint32_t>::max)());

  void* GrowthInfoOverflowAddress() const {
    static_assert(GrowthInfoLowerBound::kMaxGrowthLeftLowerBound + 1 >=
                  kMinCapacityWithSizeHi);
    return reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(control()) -
                                   kGrowthLeftOverflowOffset);
  }

  void* SizeHiAddress() const {
    ABSL_SWISSTABLE_ASSERT(inline_data_.has_size_hi());
    return reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(control()) -
                                   kSizeHiOffset);
  }
  size_t GetSizeHi() const {
    return static_cast<size_t>(base_internal::UnalignedLoad32(SizeHiAddress()));
  }
  void SetSizeHi(size_t size_hi) {
    ABSL_SWISSTABLE_ASSERT(size_hi <= (std::numeric_limits<uint32_t>::max)());
    base_internal::UnalignedStore32(SizeHiAddress(),
                                    static_cast<uint32_t>(size_hi));
  }

  size_t GetOverflowGrowthLeft() const {
    ABSL_SWISSTABLE_ASSERT(capacity() >
                           GrowthInfoLowerBound::kMaxGrowthLeftLowerBound);
    return static_cast<size_t>(
        base_internal::UnalignedLoad32(GrowthInfoOverflowAddress()));
  }

  void SetGrowthInfoOverflow(size_t overflow) {
    ABSL_SWISSTABLE_ASSERT(capacity() >
                           GrowthInfoLowerBound::kMaxGrowthLeftLowerBound);
    ABSL_SWISSTABLE_ASSERT(overflow <= (std::numeric_limits<uint32_t>::max)());
    base_internal::UnalignedStore32(GrowthInfoOverflowAddress(),
                                    static_cast<uint32_t>(overflow));
  }

  GrowthInfoLowerBound RebalanceGrowthLeftLowerBoundLargeCapacity();

  // We can't assert that SOO is enabled because we don't have SooEnabled(), but
  // we assert what we can.
  void AssertInSooMode() const {
    if constexpr (kIsDebug) {
      AssertInSooModeImpl();
    }
  }

  void AssertInSooModeImpl() const;
  void AssertNotDebugCapacityImpl() const;

  HashtableInlineData inline_data_;

  // Either the heap pointer or the SOO slot.
  HeapOrSoo heap_or_soo_;
};

template <class Policy, class... Params>
class raw_hash_set;

// Applies the following mapping to every byte in the control array:
//   * kDeleted -> kEmpty
//   * kEmpty -> kEmpty
//   * _ -> kDeleted
// PRECONDITION:
//   IsValidCapacity(capacity)
//   ctrl[capacity] == ctrl_t::kSentinel
//   ctrl[i] != ctrl_t::kSentinel for all i < capacity
void ConvertDeletedToEmptyAndFullToDeleted(ctrl_t* ctrl, size_t capacity);

template <class InputIter>
size_t SelectReservationSizeForIterRange(InputIter first, InputIter last,
                                         size_t reservation_size) {
  if (reservation_size != 0) {
    return reservation_size;
  }
  if (base_internal::IsAtLeastIterator<std::random_access_iterator_tag,
                                       InputIter>()) {
    return static_cast<size_t>(std::distance(first, last));
  }
  return 0;
}

// Dereferences `ptr`. The function is named in order to provide a helpful error
// message when users see crashing stack traces. Note that this function is not
// guaranteed to crash when `ptr` is invalid if sanitizer mode is not enabled.
template <typename T>
T CrashIfIteratorIsInvalid(const T* ptr) {
  // If the following line(s) crash, then it's likely that `ptr` is from a
  // backing array that has been deallocated. If you see a crash here, it likely
  // means that you are comparing an invalid iterator from a table that has
  // rehashed, moved, or been destroyed. In such cases, it is often helpful to
  // reproduce the issue with --config=asan and (assuming there's a crash here)
  // examine the corresponding deallocation stack trace.
  T ret = *ptr;
  // Force a read with inline asm to make sure that a crash happens here, rather
  // than later when the value is used.
#ifdef __clang__
  asm("" : "+r"(ret));
#endif
  return ret;
}

// Note: we take control pointers by reference in a few Assert* functions below
// so that it's not UB if they're uninitialized as long as we don't read them
// (when slot is null).

template <typename = void>
inline void AssertIsFull(const ctrl_t* const& ctrl, const void* slot,
                         GenerationType generation,
                         const GenerationType* generation_ptr,
                         const char* operation) {
  if (!SwisstableDebugEnabled()) return;
  // `SwisstableDebugEnabled()` is also true for release builds with hardening
  // enabled. To minimize their impact in those builds:
  // - use `ABSL_PREDICT_FALSE()` to provide a compiler hint for code layout
  // - use `ABSL_RAW_LOG()` with a format string to reduce code size and improve
  //   the chances that the hot paths will be inlined.
  if (ABSL_PREDICT_FALSE(slot == nullptr)) {
    ABSL_RAW_LOG(FATAL, "%s called on end() iterator.", operation);
  }
  if (ABSL_PREDICT_FALSE(slot == DefaultIterSlot())) {
    ABSL_RAW_LOG(FATAL, "%s called on default-constructed iterator.",
                 operation);
  }
  if (SwisstableGenerationsEnabled()) {
    if (ABSL_PREDICT_FALSE(generation !=
                           CrashIfIteratorIsInvalid(generation_ptr))) {
      ABSL_RAW_LOG(FATAL,
                   "%s called on invalid iterator. The table could have "
                   "rehashed or moved since this iterator was initialized.",
                   operation);
    }
    if (ABSL_PREDICT_FALSE(!IsFull(CrashIfIteratorIsInvalid(ctrl)))) {
      ABSL_RAW_LOG(
          FATAL,
          "%s called on invalid iterator. The element was likely erased.",
          operation);
    }
  } else {
    if (ABSL_PREDICT_FALSE(!IsFull(CrashIfIteratorIsInvalid(ctrl)))) {
      ABSL_RAW_LOG(
          FATAL,
          "%s called on invalid iterator. The element might have been erased "
          "or the table might have rehashed. Consider running with "
          "--config=asan to diagnose rehashing issues.",
          operation);
    }
  }
}

// Note that for comparisons, null/end iterators are valid.
template <typename = void>
inline void AssertIsValidForComparison(const ctrl_t* const& ctrl,
                                       const void* slot,
                                       GenerationType generation,
                                       const GenerationType* generation_ptr) {
  if (!SwisstableDebugEnabled()) return;
  const bool ctrl_is_valid_for_comparison =
      slot == nullptr || slot == DefaultIterSlot() ||
      IsFull(CrashIfIteratorIsInvalid(ctrl));
  if (SwisstableGenerationsEnabled()) {
    if (ABSL_PREDICT_FALSE(generation !=
                           CrashIfIteratorIsInvalid(generation_ptr))) {
      // Note: in the case of a rehash, we would expect to see a sanitizer crash
      // in CrashIfIteratorIsInvalid so this assertion will only catch moved
      // table cases, unless we're using a custom allocator that does not
      // deallocate the old backing array (e.g. an arena allocator).
      ABSL_RAW_LOG(
          FATAL,
          "Invalid iterator comparison. The table was likely moved (or "
          "possibly rehashed) since this iterator was initialized.");
    }
    if (ABSL_PREDICT_FALSE(!ctrl_is_valid_for_comparison)) {
      ABSL_RAW_LOG(
          FATAL, "Invalid iterator comparison. The element was likely erased.");
    }
  } else {
    ABSL_HARDENING_ASSERT_SLOW(
        ctrl_is_valid_for_comparison &&
        "Invalid iterator comparison. The element might have been erased or "
        "the table might have rehashed. Consider running with --config=asan to "
        "diagnose rehashing issues.");
  }
}

// If the two iterators come from the same container, then their pointers will
// interleave such that ctrl_a <= ctrl_b < slot_a <= slot_b or vice/versa.
template <typename = void>
inline bool AreItersFromSameContainer(const ctrl_t* const& ctrl_a,
                                      const ctrl_t* const& ctrl_b,
                                      const void* slot_a, const void* slot_b) {
  // If either slot is null, then we can't tell.
  if (slot_a == nullptr || slot_b == nullptr) return true;
  // If either slot is iterator returned by insert, then we can't tell.
  if (IsInsertIteratorControl(ctrl_a) || IsInsertIteratorControl(ctrl_b)) {
    return true;
  }
  const bool a_is_soo = IsSooControl(ctrl_a);
  if (a_is_soo != IsSooControl(ctrl_b)) return false;
  if (a_is_soo) return slot_a == slot_b;

  const void* low_ctrl = ctrl_a;
  const void* hi_ctrl = ctrl_b;
  if (ctrl_a > ctrl_b) {
    std::swap(low_ctrl, hi_ctrl);
    std::swap(slot_a, slot_b);
  }
  return hi_ctrl < slot_a && slot_a <= slot_b;
}

// Asserts that two iterators come from the same container.
// Note: we take slots by reference so that it's not UB if they're uninitialized
// as long as we don't read them (when ctrl is null).
template <typename = void>
inline void AssertSameContainer(const ctrl_t* const& ctrl_a,
                                const ctrl_t* const& ctrl_b, const void* slot_a,
                                const void* slot_b,
                                const GenerationType* generation_ptr_a,
                                const GenerationType* generation_ptr_b) {
  if (!SwisstableDebugEnabled()) return;
  // `SwisstableDebugEnabled()` is also true for release builds with hardening
  // enabled. To minimize their impact in those builds:
  // - use `ABSL_PREDICT_FALSE()` to provide a compiler hint for code layout
  // - use `ABSL_RAW_LOG()` with a format string to reduce code size and improve
  //   the chances that the hot paths will be inlined.

  // fail_if(is_invalid, message) crashes when is_invalid is true and provides
  // an error message based on `message`.
  const auto fail_if = [](bool is_invalid, const char* message) {
    if (ABSL_PREDICT_FALSE(is_invalid)) {
      ABSL_RAW_LOG(FATAL, "Invalid iterator comparison. %s", message);
    }
  };

  const bool a_is_default = slot_a == DefaultIterSlot();
  const bool b_is_default = slot_b == DefaultIterSlot();
  if (a_is_default && b_is_default) return;
  fail_if(a_is_default != b_is_default,
          "Comparing default-constructed hashtable iterator with a "
          "non-default-constructed hashtable iterator.");

  if (SwisstableGenerationsEnabled()) {
    if (ABSL_PREDICT_TRUE(generation_ptr_a == generation_ptr_b)) return;
    const bool a_is_empty = IsEmptyGeneration(generation_ptr_a);
    const bool b_is_empty = IsEmptyGeneration(generation_ptr_b);
    fail_if(a_is_empty != b_is_empty,
            "Comparing an iterator from an empty hashtable with an iterator "
            "from a non-empty hashtable.");
    fail_if(a_is_empty && b_is_empty,
            "Comparing iterators from different empty hashtables.");

    const bool a_is_end = slot_a == nullptr;
    const bool b_is_end = slot_b == nullptr;
    fail_if(a_is_end || b_is_end,
            "Comparing iterator with an end() iterator from a different "
            "hashtable.");
    fail_if(true, "Comparing non-end() iterators from different hashtables.");
  } else {
    ABSL_HARDENING_ASSERT_SLOW(
        AreItersFromSameContainer(ctrl_a, ctrl_b, slot_a, slot_b) &&
        "Invalid iterator comparison. The iterators may be from different "
        "containers or the container might have rehashed or moved. Consider "
        "running with --config=asan to diagnose issues.");
  }
}

// Base class for iterators that stores type-erased control and slot pointers
// and implements operations that do not depend on the slot type.
// Slot-size-dependent operations (increment, skip_empty_or_deleted) are member
// function templates rather than a derived class template so that instantiating
// raw_hash_set::iterator does not evaluate sizeof(slot_type) when the value
// type is incomplete (b/299109480).
class HashSetIteratorBase : private HashSetIteratorGenerationInfo {
  friend class raw_hash_set_base;

 public:
  // We use DefaultIterSlot() for default-constructed iterators so that
  // they can be distinguished from end iterators, which have nullptr slot_.
  HashSetIteratorBase() : slot_(DefaultIterSlot()) {}

 protected:
  HashSetIteratorBase(ctrl_t* ctrl, void* slot,
                      const GenerationType* generation_ptr)
      : HashSetIteratorGenerationInfo(generation_ptr),
        ctrl_(ctrl),
        slot_(slot) {
    // This assumption helps the compiler know that any non-end iterator is
    // not equal to any end iterator.
    ABSL_ASSUME(slot != nullptr);
  }
  // For end() iterators.
  explicit HashSetIteratorBase(const GenerationType* generation_ptr)
      : HashSetIteratorGenerationInfo(generation_ptr), slot_(nullptr) {}

  void assert_is_full(const char* operation) const {
    AssertIsFull(ctrl_, slot_, generation(), generation_ptr(), operation);
  }
  void* deref_slot() const {
    assert_is_full("operator*()");
    return slot_;
  }
  void* arrow_slot() const {
    assert_is_full("operator->");
    return slot_;
  }

  template <size_t kSlotSize>
  ABSL_ATTRIBUTE_ALWAYS_INLINE void increment() {
    assert_is_full("operator++");
    ++ctrl_;
    slot_ = static_cast<char*>(slot_) + kSlotSize;
    skip_empty_or_deleted<kSlotSize>();
    if (ABSL_PREDICT_FALSE(*ctrl_ == ctrl_t::kSentinel)) slot_ = nullptr;
  }

  // Fixes up `ctrl_` to point to a full or sentinel by advancing `ctrl_` and
  // `slot_` until they reach one.
  template <size_t kSlotSize>
  ABSL_ATTRIBUTE_ALWAYS_INLINE void skip_empty_or_deleted() {
    while (IsEmptyOrDeleted(*ctrl_)) {
      ++ctrl_;
      slot_ = static_cast<char*>(slot_) + kSlotSize;
    }
  }

  bool equals(const HashSetIteratorBase& b) const {
    if constexpr (SwisstableDebugEnabled()) {
      AssertIsValidForComparison(ctrl_, slot_, generation(), generation_ptr());
      AssertIsValidForComparison(b.ctrl_, b.slot_, b.generation(),
                                 b.generation_ptr());
      AssertSameContainer(ctrl_, b.ctrl_, slot_, b.slot_, generation_ptr(),
                          b.generation_ptr());
    }
    return slot_ == b.slot_;
  }

  // Returns true if this iterator is at the end sentinel, skipping hardening
  // iterator invalidation checks when iterator lifetimes are known to be valid.
  ABSL_ATTRIBUTE_ALWAYS_INLINE bool unchecked_is_end() const {
    return slot_ == nullptr;
  }

  ctrl_t* control() const { return ctrl_; }

  // To avoid uninitialized member warnings, put ctrl_ in an anonymous union.
  // The member is not initialized on singleton and end iterators.
  union {
    ctrl_t* ctrl_;
  };
  void* slot_;
};

struct FindInfo {
  size_t offset;
  size_t probe_length;
};

// Returns `pos % num_positions` for `pos < 2 * num_positions`.
inline size_t WrapOnce(size_t pos, size_t num_positions) {
  ABSL_SWISSTABLE_ASSERT(pos < 2 * num_positions);
#if ABSL_HAVE_BUILTIN(__builtin_sub_overflow)
  size_t wrapped;
  return __builtin_sub_overflow(pos, num_positions, &wrapped) ? pos : wrapped;
#else
  return pos >= num_positions ? pos - num_positions : pos;
#endif
}

// Encapsulates capacity-dependent probe indexing operations: initial probe
// offset, modular wrap, and probe distance.
class ProbeCapacity {
 public:
  explicit constexpr ProbeCapacity(size_t capacity)
      : num_positions_(capacity + 1) {}
  explicit constexpr ProbeCapacity(HashtableCapacity c)
      : num_positions_(c.num_positions()) {}

  constexpr size_t num_positions() const { return num_positions_; }
  constexpr size_t capacity() const { return num_positions_ - 1; }

  // Maps `h1` to the initial probe offset in `[0, num_positions)` via the high
  // word of `h1 * num_positions`.
  size_t H1ToOffset(size_t h1) const {
    return MultiplyHigh(h1, num_positions_);
  }

  // Wraps `pos < 2 * num_positions` into `[0, num_positions)`.
  size_t Wrap(size_t pos) const { return WrapOnce(pos, num_positions_); }

  // Returns `(pos - from) % num_positions` for `pos, from < num_positions`.
  size_t Distance(size_t from, size_t pos) const {
    ABSL_SWISSTABLE_ASSERT(from < num_positions_ && pos < num_positions_);
    return pos >= from ? pos - from : pos + num_positions_ - from;
  }

 private:
  size_t num_positions_;
};

// The state for a probe sequence:
//   p(0) := H1ToOffset(h1)
//   p(i) := (p(i - 1) + step(i)) mod num_positions
// where step(i) = min(i * Width, num_positions - Width). While
// i * Width < num_positions, this is standard triangular probing (which visits
// every group for power-of-two num_positions). Once step reaches
// num_positions - Width (congruent to -Width mod num_positions), it falls back
// to reverse linear probing so non-power-of-two num_positions (always a
// multiple of 16 >= Width) visits every group in at most
// 2 * num_positions / Width steps.
template <size_t Width>
class probe_seq {
 public:
  // Creates a new probe sequence starting at initial probe offset `offset`.
  probe_seq(ProbeCapacity capacity, size_t offset)
      : capacity_(capacity), offset_(offset) {
    ABSL_SWISSTABLE_ASSERT(offset < capacity_.num_positions());
  }

  // The offset within the table, i.e., the value `p(i)` above.
  size_t offset() const { return offset_; }
  size_t offset(size_t i) const { return capacity_.Wrap(offset_ + i); }

  ABSL_ATTRIBUTE_ALWAYS_INLINE void next() {
    ABSL_SWISSTABLE_ASSERT(index_ < 2 * capacity_.num_positions() &&
                           "full table!");
    offset_ = capacity_.Wrap(offset_ + step_);
    const size_t next_step = step_ + Width;
    // In bad probing cases, step_ reaches `num_positions - Width` and then
    // stops increasing. At that point, we do reverse linear probing.
    if (next_step < capacity_.num_positions()) step_ = next_step;
    index_ += Width;
  }
  // 0-based probe index, a multiple of `Width`.
  size_t index() const { return index_; }

 private:
  ProbeCapacity capacity_;
  size_t offset_;
  size_t step_ = Width;
  size_t index_ = 0;
};

// Begins a probing operation on `common.control`, starting at `offset` (see
// `ProbeCapacity::H1ToOffset`) or using `hash`.
inline probe_seq<Group::kWidth> probe_from_offset(ProbeCapacity capacity,
                                                  size_t offset) {
  return probe_seq<Group::kWidth>(capacity, offset);
}
inline probe_seq<Group::kWidth> probe(ProbeCapacity capacity,
                                      size_t hash) {
  return probe_from_offset(capacity, capacity.H1ToOffset(H1(hash)));
}
inline probe_seq<Group::kWidth> probe(const CommonFields& common, size_t hash) {
  return probe(ProbeCapacity(common.capacity_impl()), hash);
}

constexpr size_t kProbedElementIndexSentinel = ~size_t{};

// Implementation detail of TransferUnprobedElementsToNextCapacity.
// Finds the new index of the element at `old_index` during growth that doubles
// the number of probe positions (`new_offset == 2 * old_offset + b`, where `b`
// is 0 or 1), tracking occupied slots around the current group in `occupied`
// (used as a bitset) so unprobed elements do not read newly written control
// bytes. Returns `kProbedElementIndexSentinel` if full probing is required.
template <typename = void>
inline size_t TryFindNewIndexInWindow(size_t new_offset, size_t old_index,
                                      size_t group_index,
                                      const ctrl_t* new_ctrl,
                                      uint64_t& occupied) {
  constexpr size_t kGrowthWindowOffset = 2 * Group::kWidth - 2;
  static_assert(4 * Group::kWidth - 3 < 63,
                "the window must fit in occupied, without bit 63");
  const size_t max_new_index = 2 * old_index + 1;
  if (ABSL_PREDICT_TRUE(max_new_index - new_offset < 2 * Group::kWidth)) {
    const size_t shift = new_offset + kGrowthWindowOffset - 2 * group_index;
    ABSL_SWISSTABLE_ASSERT(shift < 64);
    const uint64_t not_occupied = ~(occupied >> shift);
    ABSL_ASSUME(not_occupied != 0);
    const size_t i = static_cast<size_t>(absl::countr_zero(not_occupied));
    if (ABSL_PREDICT_FALSE(i >= Group::kWidth)) {
      return kProbedElementIndexSentinel;
    }
    occupied |= uint64_t{1} << (shift + i);
    const size_t result = new_offset + i;
    ABSL_SWISSTABLE_ASSERT(result <= max_new_index);
    ABSL_ASSUME(result != kProbedElementIndexSentinel);
    return result;
  }
  if (new_offset > max_new_index) {
    return kProbedElementIndexSentinel;
  }
  ABSL_SWISSTABLE_ASSERT(new_offset + Group::kWidth <=
                         max_new_index - Group::kWidth);
  const auto mask = Group(new_ctrl + new_offset).MaskNonFull();
  if (!mask) return kProbedElementIndexSentinel;
  const size_t result = new_offset + mask.LowestBitSet();
  const size_t bit = result + kGrowthWindowOffset - 2 * group_index;
  if (bit < 64) occupied |= uint64_t{1} << bit;
  ABSL_SWISSTABLE_ASSERT(result <= max_new_index);
  ABSL_ASSUME(result != kProbedElementIndexSentinel);
  return result;
}

// The HashtablezInfoHandle is stored before the control bytes.
// NOTE: The growth_info is also stored before the backing array, but it doesn't
// have alignment requirements. For small tables it is 1 byte, for larger tables
// it is 8 bytes, but we use unaligned load.
constexpr size_t BackingArrayAlignment(size_t align_of_slot) {
  return (std::max)(align_of_slot, alignof(HashtablezInfoHandle));
}

// Iterates over all full slots and calls `cb(const ctrl_t*, void*)`.
// No insertion to the table is allowed during `cb` call.
// Erasure is allowed only for the element passed to the callback.
// The table must not be in SOO mode.
void IterateOverFullSlots(const CommonFields& c, size_t slot_size,
                          absl::FunctionRef<void(const ctrl_t*, void*)> cb);

template <typename CharAlloc>
constexpr bool ShouldSampleHashtablezInfoForAlloc() {
  // Folks with custom allocators often make unwarranted assumptions about the
  // behavior of their classes vis-a-vis trivial destructability and what
  // calls they will or won't make.  Avoid sampling for people with custom
  // allocators to get us out of this mess.  This is not a hard guarantee but
  // a workaround while we plan the exact guarantee we want to provide.
  return std::is_same_v<CharAlloc, std::allocator<char>>;
}

constexpr size_t kStandardBackingArrayAlignment =
    BackingArrayAlignment(alignof(size_t));

// Allocates `n` bytes for a backing array.
template <size_t AlignOfBackingArray, typename Alloc>
void* AllocateBackingArray(void* alloc, size_t n) {
  return Allocate<AlignOfBackingArray>(static_cast<Alloc*>(alloc), n);
}

template <size_t AlignOfBackingArray, typename Alloc>
void DeallocateBackingArray(void* alloc, void* backing_array, size_t n) {
  Deallocate<AlignOfBackingArray>(static_cast<Alloc*>(alloc), backing_array, n);
}

using DeallocBackingArrayFn =
    decltype(&DeallocateBackingArray<kStandardBackingArrayAlignment,
                                     std::allocator<char>>);
inline constexpr DeallocBackingArrayFn kStandardDeallocBackingArrayFn =
    &DeallocateBackingArray<kStandardBackingArrayAlignment,
                            std::allocator<char>>;

// AllocPolicy bundles layout and allocation information for a
// raw_hash_set<T, ...> instantiation. Numeric properties are inherited from
// `HashtableTypeInfo` (defined in container_memory.h). In the common case
// (standard allocator and standard backing array alignment), instances are
// shared across all tables with the same
// (slot_size, slot_align, key_size, value_size), and `is_custom_alloc` is
// false. When `is_custom_alloc` is true, the object is an instance of
// `CustomAllocPolicy`.
struct AllocPolicy : HashtableTypeInfo {
  // TODO(b/382423690): Consider removing `value_size` from hashtablez
  // sampling. It would shrink this struct by 4 bytes and reduce the number of
  // shared instances (`kValueSize` would no longer be a template parameter).
  template <uint32_t kSlotSize, uint16_t kSlotAlign, uint32_t kKeySize,
            uint32_t kValueSize>
  static constexpr const AllocPolicy& GetNormalRef() {
    static_assert(BackingArrayAlignment(kSlotAlign) ==
                  kStandardBackingArrayAlignment);
    return P<kSlotSize, kSlotAlign, kKeySize, kValueSize>::kP;
  }

  template <typename SetType>
  static constexpr const AllocPolicy& GetRef() {
    return S<SetType>::kP;
  }

 private:
  // Short names are used below to minimize the mangled name length of static
  // variables and reduce linker input size.
  template <uint32_t kSlotSize, uint16_t kSlotAlign, uint32_t kKeySize,
            uint32_t kValueSize>
  struct P;
  template <typename SetType>
  struct S;
};

struct CustomAllocPolicy : AllocPolicy {
  uint32_t alloc_offset;

  // Allocates n bytes for the backing store for common.
  void* (*alloc)(void* alloc, size_t n);

  // Deallocates the backing store from common.
  DeallocBackingArrayFn dealloc;

  // Returns the pointer to the CharAlloc stored in the set.
  void* get_char_alloc(CommonFields& common) const {
    return reinterpret_cast<char*>(&common) + alloc_offset;
  }
};

template <uint32_t kSlotSize, uint16_t kSlotAlign, uint32_t kKeySize,
          uint32_t kValueSize>
struct AllocPolicy::P {
  static constexpr AllocPolicy kP = {
      {
          kSlotSize,
          /*slot_align_mask=*/static_cast<uint16_t>(kSlotAlign - 1),
          FitsInSooSlot(kSlotSize, kSlotAlign),
#if defined(ABSL_INTERNAL_HASHTABLEZ_SAMPLE)
          /*is_hashtablez_enabled=*/true,
#else
          /*is_hashtablez_enabled=*/false,
#endif
          /*is_custom_alloc=*/false,
          kKeySize,
          kValueSize,
      },
  };
};

template <typename SetType>
struct AllocPolicy::S {
  static constexpr CustomAllocPolicy kP = {
      {
          {
              static_cast<uint32_t>(sizeof(typename SetType::slot_type)),
              /*slot_align_mask=*/static_cast<uint16_t>(
                  alignof(typename SetType::slot_type) - 1),
              SetType::SooEnabled(),
              SetType::HashtablezForTableEnabled(),
              /*is_custom_alloc=*/true,
              static_cast<uint32_t>(sizeof(typename SetType::key_type)),
              static_cast<uint32_t>(sizeof(typename SetType::value_type)),
          },
      },
      static_cast<uint32_t>(SetType::AllocOffset()),
      &AllocateBackingArray<
          BackingArrayAlignment(alignof(typename SetType::slot_type)),
          typename SetType::CharAlloc>,
      SetType::get_dealloc_backing_array_fn(),
  };
};

// Transfers the contents of `count` slots from src_slot to dst_slot.
using TransferNFn = void (*)(void* set, void* dst_slot, void* src_slot,
                             size_t count);

// Outlined callback wrapper for probed elements during growth. Passes
// `probed_storage` and `encode_probed_element` via a single pointer so
// `TransferUnprobedElementsToNextCapacity` keeps only one pointer live across
// the hot loop while sharing one outlined stub across all instantiations.
struct ProbedElementEncoderRef {
  void* probed_storage;
  void (*encode_probed_element)(void* probed_storage, h2_t h2,
                                size_t source_offset, size_t new_offset);

  ABSL_ATTRIBUTE_NOINLINE void operator()(h2_t h2, size_t source_offset,
                                          size_t new_offset) const {
    encode_probed_element(probed_storage, h2, source_offset, new_offset);
  }
};

// PolicyFunctions bundles together some information for a particular
// raw_hash_set<T, ...> instantiation. This information is passed to
// type-erased functions that want to do small amounts of type-specific
// work.
struct PolicyFunctions {
  // Duplicated from `AllocPolicy` to avoid an extra pointer
  // indirection in hot functions (such as `PrepareInsertLarge`).
  uint32_t slot_size;
  uint32_t hasher_offset;

  // Returns the hash of the pointed-to slot.
  HashSlotFn hash_slot;

  // Transfers the contents of `count` slots from src_slot to dst_slot.
  // `nullptr` when slots are trivially relocatable (`memcpy` is used directly).
  TransferNFn transfer_n;

  const AllocPolicy* alloc_policy;

  // Implementation detail of GrowToNextCapacity.
  // Iterates over all full slots and transfers unprobed elements.
  // Initializes the new control bytes except mirrored bytes and kSentinel.
  // Caller must finish the initialization.
  // All slots corresponding to the full control bytes are transferred.
  // Probed elements are reported via `encode_probed_element`.
  // `encode_probed_element` may overwrite old_ctrl buffer till source_offset.
  // Different encoding is used depending on the capacity of the table.
  // See ProbedItem*Bytes classes for details.
  void (*transfer_unprobed_elements_to_next_capacity)(
      CommonFields& common, const ctrl_t* old_ctrl, void* old_slots,
      size_t old_capacity,
      const ProbedElementEncoderRef& encode_probed_element);

  // Returns the pointer to the hash function stored in the set.
  const void* hash_fn(const CommonFields& common) const {
    return reinterpret_cast<const char*>(&common) + hasher_offset;
  }

  // Returns the `PolicyFunctions` instance for tables with trivially
  // relocatable slots. All function pointers are independent of the
  // `raw_hash_set` type, so the instance is shared across all `raw_hash_set`
  // instantiations with the same slot size, hasher offset, type erased slot
  // hash function and `AllocPolicy` (which is itself shared for the default
  // allocator).
  template <uint32_t kSlotSize, uint32_t kHasherOffset, HashSlotFn kHashSlot,
            const AllocPolicy* kAllocPolicy>
  static constexpr const PolicyFunctions& GetRelocatableRef() {
    return P<kSlotSize, kHasherOffset, kHashSlot, kAllocPolicy>::kP;
  }

 private:
  // Short name is used to minimize the mangled name length of static variables
  // and reduce linker input size.
  template <uint32_t kSlotSize, uint32_t kHasherOffset, HashSlotFn kHashSlot,
            const AllocPolicy* kAllocPolicy>
  struct P;
};

using DestroySlotFn = void (*)(void* set, void* slot);

// DtorPolicy bundles information for a particular
// raw_hash_set<T, ...> instantiation that is needed to destroy the set.
// This is a subset of the fields in PolicyFunctions to avoid bloat of linker
// input size. Destructor is being instantiated way more often than other
// functions, so we do not want to include non-destructor related fields.
struct DtorPolicy {
  uint32_t slot_size;
  // `alignof(slot_type) - 1`. See `HashtableTypeInfo::slot_align_mask`.
  uint16_t slot_align_mask;
  DestroySlotFn destroy_slot;

  template <uint32_t kSlotSize, uint16_t kSlotAlign>
  static const DtorPolicy& GetTrivialDestructRef() {
    return R<kSlotSize, kSlotAlign>();
  }

  template <typename SetType>
  static const DtorPolicy& GetRef() {
    return R<SetType>();
  }

 private:
  // Code below is aimed to optimize linker input size. Destructors are being
  // instantiated way more often than other functions, so we make a small effort
  // to minimize the name length of static variables.
  template <uint32_t kSlotSize, uint16_t kSlotAlign>
  static const DtorPolicy& R() {
    static constexpr DtorPolicy p = {
        kSlotSize,
        /*slot_align_mask=*/static_cast<uint16_t>(kSlotAlign - 1),
        /*destroy_slot=*/nullptr};
    return p;
  }
  template <typename SetType>
  static const DtorPolicy& R() {
    static constexpr DtorPolicy p = {
        sizeof(typename SetType::slot_type),
        /*slot_align_mask=*/alignof(typename SetType::slot_type) - 1,
        SetType::get_destroy_slot_fn(),
    };
    return p;
  }
};

// The following functions are used for calculating the max valid size of the
// table. This is important for security to avoid overflowing size_t when
// calculating the allocation size of the backing array
// (https://nvd.nist.gov/vuln/detail/CVE-2025-0838). We also limit the max valid
// size based on the size of the key_type, and this is an optimization because
// we ABSL_ASSUME that the size is less than MaxValidSize, which can enable
// other optimizations for tables with small keys.

template <size_t kSizeOfSizeT = sizeof(size_t)>
constexpr size_t MaxValidCapacity() {
  using SizeT = std::conditional_t<kSizeOfSizeT == 4, uint32_t, uint64_t>;
  // We shift right by 2 for a safe margin against overflow.
  return ~SizeT{} >> 2;
}

template <size_t kSizeOfSizeT = sizeof(size_t)>
constexpr size_t MaxSizeAtMaxValidCapacity(size_t slot_size) {
  return CapacityToGrowth(MaxValidCapacity<kSizeOfSizeT>()) / slot_size;
}

constexpr size_t MaxStorableSize() {
  if constexpr (sizeof(size_t) >= 8) {
    return CapacityToGrowth(static_cast<size_t>(kMaxNumPositions - 1));
  } else {
    return ~size_t{};
  }
}

// There are no more than 2^sizeof(key_type) unique key_types (and hashtable
// keys must be unique) so we can't have a hashtable with more than
// 2^sizeof(key_type) elements.
template <size_t kSizeOfSizeT = sizeof(size_t)>
constexpr size_t MaxValidSizeForKeySize(size_t key_size) {
  if (key_size < kSizeOfSizeT) return size_t{1} << 8 * key_size;
  return (std::numeric_limits<size_t>::max)();
}

template <size_t kSizeOfSizeT = sizeof(size_t)>
constexpr size_t MaxValidSizeForSlotSize(size_t slot_size) {
  if constexpr (kSizeOfSizeT == 8) {
    // For small slot sizes we are limited by `MaxStorableSize()`.
    constexpr size_t kMaxSlotSizeForMaxStorableSize =
        CapacityToGrowth(MaxValidCapacity<kSizeOfSizeT>()) / MaxStorableSize();
    if (ABSL_PREDICT_TRUE(slot_size <= kMaxSlotSizeForMaxStorableSize)) {
      return MaxStorableSize();
    }
  }
  return MaxSizeAtMaxValidCapacity<kSizeOfSizeT>(slot_size);
}

// Returns the maximum valid size for a table, given the key size and slot size.
// Template parameter is only used to enable testing.
template <size_t kSizeOfSizeT = sizeof(size_t)>
constexpr size_t MaxValidSize(size_t key_size, size_t slot_size) {
  return (std::min)(MaxValidSizeForKeySize<kSizeOfSizeT>(key_size),
                    MaxValidSizeForSlotSize<kSizeOfSizeT>(slot_size));
}

// Returns the index of the SOO slot when growing from SOO to non-SOO in a
// single group. See also InitializeSmallControlBytesAfterSoo(). It's important
// to use index 1 so that when resizing from capacity 1 to 3, we can still have
// random iteration order between the first two inserted elements.
// I.e. it allows inserting the second element at either index 0 or 2.
constexpr size_t SooSlotIndex() { return 1; }

// Type erased version of raw_hash_set::reserve. Requires:
//   1. `new_size > policy.soo_capacity`.
//   2. `new_size <= kMaxValidSize`.
void ReserveTableToFitNewSize(CommonFields& common,
                              const PolicyFunctions& policy, size_t new_size);

// Type erased version of raw_hash_set::rehash.
// Requires: `n <= MaxValidCapacity()`.
void Rehash(CommonFields& common, const PolicyFunctions& policy, size_t n);

// Type erased version of GtlReclaimExcessCapacity.
void ReclaimExcessCapacityImpl(CommonFields& common,
                               const PolicyFunctions& policy);

// Type erased version of copy constructor.
void Copy(CommonFields& common, const PolicyFunctions& policy,
          const CommonFields& other,
          void (*copy_fn)(void* set, void* dst, const void* src));

// Returns the optimal size for memcpy when transferring SOO slot.
// Otherwise, returns the optimal size for memcpy SOO slot transfer
// to SooSlotIndex().
// At the destination we are allowed to copy upto twice more bytes,
// because there is at least one more slot after SooSlotIndex().
// The result must not exceed MaxSooSlotSize().
// Some of the cases are merged to minimize the number of function
// instantiations.
constexpr size_t OptimalMemcpySizeForSooSlotTransfer(
    size_t slot_size, size_t max_soo_slot_size = MaxSooSlotSize()) {
  static_assert(MaxSooSlotSize() >= 4, "unexpectedly small SOO slot size");
  static_assert(MaxSooSlotSize() <= 8, "unexpectedly large SOO slot size");
  if (slot_size == 1) {
    return 1;
  }
  if (slot_size <= 3) {
    return 4;
  }
  if (slot_size == max_soo_slot_size) {
    return max_soo_slot_size;
  }
  // We are merging 4 and 8 into one case because we expect them to be the
  // hottest cases. Copying 8 bytes is as fast on common architectures.
  return 8;
}

// Resizes SOO table to the NextCapacity(SooCapacity()) and prepares insert for
// the given new_hash. Returns the new slot.
// All possible template combinations are defined in cc file to improve
// compilation time.
template <size_t SooSlotMemcpySize, bool TransferUsesMemcpy>
void* GrowSooTableToNextCapacityAndPrepareInsert(CommonFields& common,
                                                 const PolicyFunctions& policy,
                                                 EncodedHashKey hasher,
                                                 HashForKeyFn get_hash,
                                                 bool force_sampling);

// PrepareInsert for small tables (is_small()==true).
// Returns the new slot.
// Hash is only computed if the table is sampled or grew to large size
// (is_small()==false).
void* PrepareInsertSmallNonSoo(CommonFields& common,
                               const PolicyFunctions& policy,
                               EncodedHashKey hasher, HashForKeyFn get_hash);

// Resizes table with allocated slots and change the table seed.
// Tables with SOO enabled must have capacity > policy.soo_capacity.
// No sampling will be performed since table is already allocated.
void ResizeAllocatedTableWithSeedChange(CommonFields& common,
                                        const PolicyFunctions& policy,
                                        size_t new_capacity);

// Clears the backing array, either modifying it in place, or creating a new one
// based on the value of "reuse". REQUIRES: c.capacity > MaxSmallCapacity().
void ClearBackingArray(CommonFields& c, const AllocPolicy& policy, bool reuse);

// Destroys all full slots in the backing array.
// REQUIRES: !is_small(c.capacity()).
// REQUIRES: destroy_slot != nullptr.
ABSL_ATTRIBUTE_NOINLINE void DestroySlots(CommonFields& c, size_t slot_size,
                                          DestroySlotFn destroy_slot);

// Deallocates the backing array and unregister infoz if necessary.
// REQUIRES: c.capacity > raw_hash_set::DefaultCapacity().
void UnregisterAndDeallocBackingArray(CommonFields& c, const DtorPolicy& policy,
                                      DeallocBackingArrayFn dealloc,
                                      void* alloc);

// Type erased version of raw_hash_set::clear.
template <bool kSooEnabled>
void Clear(CommonFields& c, const AllocPolicy& policy,
           DestroySlotFn destroy_slot);

// Destructs all elements and deallocates the backing array tables.
// For kSooEnabled = true:
// REQUIRES: !c.is_small || !c.empty()
// REQUIRES: !c.is_small || policy.destroy_slot != nullptr
// For kSooEnabled = false:
// REQUIRES: c.capacity > 0.
template <bool kSooEnabled>
void Destruct(CommonFields& c, const DtorPolicy& policy,
              DeallocBackingArrayFn dealloc, void* alloc);
// REQUIRES: std::is_empty_v<Alloc>
template <bool kSooEnabled>
void Destruct(CommonFields& c, const DtorPolicy& policy,
              DeallocBackingArrayFn dealloc);
// REQUIRES: std::is_empty_v<Alloc> && dealloc == kStandardDeallocBackingArrayFn
template <bool kSooEnabled>
void Destruct(CommonFields& c, const DtorPolicy& policy);

using EqualToKeyFn = bool (*)(void* set, const void* key, void* slot);

// Asserts that hash and equal functors provided by the user are consistent,
// meaning that `eq(k1, k2)` implies `hash(k1)==hash(k2)`.
void AssertHashEqConsistentImpl(CommonFields& common, const void* hash_fn,
                                HashSlotFn hash_slot, size_t slot_size,
                                bool soo_enabled, size_t hash, const void* key,
                                EqualToKeyFn equal);

// Type-erased versions of raw_hash_set::erase_meta_only_{small,large}.
void EraseMetaOnlySmall(CommonFields& c, bool soo_enabled, size_t slot_size);
void EraseMetaOnlyLarge(CommonFields& c, size_t index, size_t slot_size);

// Implementation of
// `PolicyFunctions::transfer_unprobed_elements_to_next_capacity`.
// `Traits` describes the slot layout and operations:
//   static constexpr size_t kSlotSize;
//   // Returns the hash of the slot.
//   static size_t HashSlot(CommonFields& common, void* slot, size_t seed);
//   // Transfers `src_slot` into `dst_slot`.
//   static void TransferSlot(CommonFields& common, void* dst_slot,
//                            void* src_slot);
// See `RelocatableSlotTransferTraits` (shared across tables with trivially
// relocatable slots) and `raw_hash_set::TransferTraits`.
template <class Traits>
void TransferUnprobedElementsToNextCapacity(
    CommonFields& __restrict common, const ctrl_t* old_ctrl,
    void* __restrict old_slots, size_t old_capacity,
    const ProbedElementEncoderRef& encode_probed_element) {
  constexpr size_t kSlotSize = Traits::kSlotSize;
  ABSL_ASSUME(old_capacity + 1 >= Group::kWidth);
  ABSL_ASSUME((old_capacity + 1) % Group::kWidth == 0);
  const size_t new_capacity = NextCapacity(old_capacity);
  ABSL_ASSUME(new_capacity > kMaxSmallCapacity);
  ABSL_SWISSTABLE_ASSERT(common.capacity() == new_capacity);
  const ProbeCapacity new_probe_cap(new_capacity);
  ABSL_SWISSTABLE_ASSERT(new_probe_cap.num_positions() ==
                         2 * (old_capacity + 1));

  const size_t seed = common.seed().seed();
  ctrl_t* new_ctrl = common.control();
  char* new_slots = static_cast<char*>(common.slot_array(new_capacity));
  char* old_slots_ptr = static_cast<char*>(old_slots);
  uint64_t occupied = 0;

  for (size_t group_index = 0; group_index < old_capacity;
       group_index += Group::kWidth) {
    GroupFullEmptyOrDeleted old_g(old_ctrl + group_index);
    std::memset(new_ctrl + 2 * group_index, static_cast<int8_t>(ctrl_t::kEmpty),
                2 * Group::kWidth);
    // TODO(b/382423690): try to type erase everything outside of the loop.
    // We will share a lot of code in expense of one function call per group.
    for (auto in_fixed_group_index : old_g.MaskFull()) {
      size_t old_index = group_index + in_fixed_group_index;
      char* old_slot = old_slots_ptr + old_index * kSlotSize;
      const size_t hash = Traits::HashSlot(common, old_slot, seed);
      const h2_t h2 = H2(hash);
      const size_t new_offset = new_probe_cap.H1ToOffset(H1(hash));
      const size_t new_index = TryFindNewIndexInWindow(
          new_offset, old_index, group_index, new_ctrl, occupied);
      // Note that encode_probed_element is allowed to use old_ctrl buffer
      // till and included the old_index.
      if (ABSL_PREDICT_FALSE(new_index == kProbedElementIndexSentinel)) {
        encode_probed_element(h2, old_index, new_offset);
        continue;
      }
      ABSL_SWISSTABLE_ASSERT(new_index < 2 * group_index + 2 * Group::kWidth);
      ABSL_SWISSTABLE_ASSERT(IsEmpty(new_ctrl[new_index]));
      new_ctrl[new_index] = static_cast<ctrl_t>(h2);
      char* new_slot = new_slots + new_index * kSlotSize;
      SanitizerUnpoisonMemoryRegion(new_slot, kSlotSize);
      Traits::TransferSlot(common, new_slot, old_slot);
      SanitizerPoisonMemoryRegion(old_slot, kSlotSize);
    }
    occupied >>= 2 * Group::kWidth;
  }
}

// `Traits` for `TransferUnprobedElementsToNextCapacity` for trivially
// relocatable slots. Slots are transferred with memcpy and hashed with the type
// erased `kHashSlot`, so the same instantiation is shared by all tables with
// the same slot size, hasher offset and type erased slot hash function.
template <size_t kSize, uint32_t kHasherOffset, HashSlotFn kHashSlot>
struct RelocatableSlotTransferTraits {
  static constexpr size_t kSlotSize = kSize;
  static size_t HashSlot(CommonFields& common, void* slot, size_t seed) {
    return kHashSlot(reinterpret_cast<const char*>(&common) + kHasherOffset,
                     slot, seed);
  }
  static void TransferSlot(CommonFields&, void* dst_slot, void* src_slot) {
    std::memcpy(dst_slot, src_slot, kSlotSize);
  }
};

template <uint32_t kSlotSize, uint32_t kHasherOffset, HashSlotFn kHashSlot,
          const AllocPolicy* kAllocPolicy>
struct PolicyFunctions::P {
  static constexpr PolicyFunctions kP = {
      kSlotSize,
      kHasherOffset,
      kHashSlot,
      /*transfer_n=*/nullptr,
      kAllocPolicy,
      &TransferUnprobedElementsToNextCapacity<
          RelocatableSlotTransferTraits<kSlotSize, kHasherOffset, kHashSlot>>,
  };
};

// Given the hash of a value not currently in the table and the first group with
// an empty slot in the probe sequence, finds a viable slot to insert it at.
//
// In case there's no space left, the table can be resized or rehashed
// (for tables with deleted slots, see FindInsertPositionWithGrowthOrRehash).
//
// In the case of absence of deleted slots and positive growth_left, the element
// can be inserted in one of the empty slots in the provided `target_group`.
//
// When the table has deleted slots (according to GrowthInfo), the target
// position will be searched one more time using `find_first_non_full`.
//
// REQUIRES: `!common.is_small()`.
// REQUIRES: At least one non-full slot available.
// REQUIRES: `mask_empty` is a mask containing empty slots for the
//           `target_group`.
// REQUIRES: `target_group` is a starting position for the group that has
//            at least one empty slot.
void* PrepareInsertLarge(CommonFields& common, const PolicyFunctions& policy,
                         size_t hash, Group::NonIterableBitMaskType mask_empty,
                         size_t target_group_offset);

// Same as above, but with generations enabled, we may end up changing the seed,
// which means we need to be able to recompute the hash.
void* PrepareInsertLargeGenerationsEnabled(
    CommonFields& common, const PolicyFunctions& policy, size_t hash,
    Group::NonIterableBitMaskType mask_empty, size_t target_group_offset,
    EncodedHashKey hasher, HashForKeyFn recompute_hash);

template <typename Policy, typename Hash, typename Eq, typename Alloc>
struct InstantiateRawHashSet {
  using type = typename ApplyWithoutDefaultSuffix<
      raw_hash_set,
      TypeList<void, typename Policy::DefaultHash, typename Policy::DefaultEq,
               typename Policy::DefaultAlloc>,
      TypeList<Policy, Hash, Eq, Alloc>>::type;
};

// This is a 'struct' instead of 'using' in order to avoid eager evaluation for
// callers that may be passing incomplete types.
template <class T>
struct AddConstRefIfExpensiveToMove
    : std::conditional_t<
          type_traits_internal::ShouldPreferPassByValueOverRRef<T>::value,
          type_identity<T>, std::add_lvalue_reference<std::add_const_t<T>>> {
  static_assert(std::is_same_v<remove_cvref_t<T>, T>,
                "passed types must be unqualified");
};

// The dummy parameter is to delay the evaluation of the alias so that it does
// not require the type to be complete at the point of class definition.
template <class T, class Alloc, std::nullptr_t Dummy = nullptr>
using PreferredMoveParamType = typename std::conditional_t<
    type_traits_internal::IsAllocMoveSameAsCopy<
        T, std::enable_if_t<!static_cast<bool>(Dummy), Alloc>>::value,
    AddConstRefIfExpensiveToMove<T>, std::add_rvalue_reference<T>>::type;

// Base class of raw_hash_set for operations that only depend on CommonFields.
//
// Note: kSooEnabled/kSlotSize are function template parameters to support
// incomplete `mapped_type`s (b/299109480).
class raw_hash_set_base {
  template <class Container, typename Enabler>
  friend struct absl::container_internal::hashtable_debug_internal::
      HashtableDebugAccess;
  friend struct absl::container_internal::HashtableFreeFunctionsAccess;
  friend struct RawHashSetTestOnlyAccess;

 public:
  using size_type = size_t;
  using difference_type = ptrdiff_t;

  bool empty() const {
    AssertNotDebugCapacity();
    return common().empty();
  }
  size_t bucket_count() const {
    AssertNotDebugCapacity();
    return common().capacity();
  }
  float load_factor() const {
    AssertNotDebugCapacity();
    const size_t cap = common().capacity();
    return cap ? static_cast<float>(common().size()) / static_cast<float>(cap)
               : 0.0f;
  }
  float max_load_factor() const { return 1.0f; }
  void max_load_factor(float) {
    // Does nothing.
  }

 protected:
  // `raw_hash_set` stores `common_` at offset 0 for standard-layout while
  // `raw_hash_set_base` accesses `CommonFields` by casting `this`.
  CommonFields& common() { return *reinterpret_cast<CommonFields*>(this); }
  const CommonFields& common() const {
    return *reinterpret_cast<const CommonFields*>(this);
  }

  // For use when the capacity is potentially invalid we return
  // HashtableCapacity directly.
  HashtableCapacity maybe_invalid_capacity() const {
    return common().maybe_invalid_capacity();
  }

  bool is_small() const { return common().is_small(); }
  bool empty_when_small() const { return common().empty_when_small(); }

  // Asserts that the capacity is not a sentinel invalid value.
  void AssertNotDebugCapacity() const { common().AssertNotDebugCapacity(); }

  ABSL_ATTRIBUTE_ALWAYS_INLINE HashSetIteratorBase
  iterator_at_ptr(ctrl_t* ctrl, void* slot) ABSL_ATTRIBUTE_LIFETIME_BOUND {
    return {ctrl, slot, common().generation_ptr()};
  }
  ABSL_ATTRIBUTE_ALWAYS_INLINE HashSetIteratorBase iterator_base_end()
      ABSL_ATTRIBUTE_LIFETIME_BOUND {
    AssertNotDebugCapacity();
    return HashSetIteratorBase(common().generation_ptr());
  }

  template <bool kIsDefaultAlloc>
  ctrl_t* control() const {
    ctrl_t* ctrl = common().control();
    if constexpr (kIsDefaultAlloc) {
      // Assume that the control bytes don't alias `this`. Example benefit: when
      // a caller mutates an element via an iterator returned by find(), the
      // compiler can now prove that the store to the slot does not clobber
      // CommonFields metadata (size, capacity, etc.).
      // Example of benefitting user code:
      //   if (auto it = m.find(k1); it != m.end()) it->second = v;
      //   if (auto it = m.find(k2); it != m.end()) it->second = v;
      // With this assumption, the second lookup avoids reloading capacity.
      // Note: for custom allocators, `this` may be part of the same allocation
      // as the control bytes so we cannot make this assumption.
      // Note: we could move this assumption into CommonFields::control()
      // if we template the type-erased functions on whether the allocator is
      // default or not, but it adds a lot of complexity, and we can avoid
      // reloads in raw_hash_set.cc functions in other ways.
      ABSL_SWISSTABLE_ASSUME_SEPARATE_STORAGE(ctrl, this);
    }
    return ctrl;
  }

  template <bool kIsDefaultAlloc>
  ABSL_ATTRIBUTE_ALWAYS_INLINE void* slot_array(size_t capacity) const {
    // Note: we don't use common().slot_array(capacity) here because it misses
    // the separate storage assumption in control().
    return common().slot_array(control<kIsDefaultAlloc>(), capacity);
  }
  template <size_t kSlotSize, bool kIsDefaultAlloc>
  ABSL_ATTRIBUTE_ALWAYS_INLINE auto* sized_slot_array(size_t capacity) const {
    using SlotBytes = char[kSlotSize];
    return static_cast<SlotBytes*>(slot_array<kIsDefaultAlloc>(capacity));
  }

  // Prefetch the heap-allocated memory region to resolve potential TLB and
  // cache misses. This is intended to overlap with execution of calculating the
  // hash for a key.
  template <bool kIsDefaultAlloc>
  void prefetch_heap_block() const {
    ABSL_SWISSTABLE_ASSERT(!is_small());
#if ABSL_HAVE_BUILTIN(__builtin_prefetch) || defined(__GNUC__)
    __builtin_prefetch(control<kIsDefaultAlloc>(), 0, 1);
#endif
  }

  ABSL_ATTRIBUTE_ALWAYS_INLINE static void prefetch_slot(const void* slot) {
#ifndef ABSL_HAVE_MEMORY_SANITIZER
    absl::PrefetchToLocalCache(slot);
#endif
  }

  // Whether this table is in SOO mode or non-SOO mode.
  template <bool kSooEnabled>
  bool is_soo() const {
    static_assert(SooCapacity() == kMaxSmallCapacity);
    return kSooEnabled && is_small();
  }
  template <bool kSooEnabled>
  bool is_full_soo() const {
    return is_soo<kSooEnabled>() && !empty_when_small();
  }

  template <bool kSooEnabled, bool kIsDefaultAlloc>
  void* single_slot() {
    ABSL_SWISSTABLE_ASSERT(is_small());
    // Note: we don't use common().single_non_soo_slot() here because it misses
    // the separate storage assumption in control().
    ABSL_SWISSTABLE_IGNORE_UNINITIALIZED_RETURN(
        kSooEnabled ? common().soo_data() : control<kIsDefaultAlloc>());
  }
  template <bool kSooEnabled, bool kIsDefaultAlloc>
  const void* single_slot() const {
    return const_cast<raw_hash_set_base*>(this)
        ->single_slot<kSooEnabled, kIsDefaultAlloc>();
  }

  // Erases, but does not destroy, the value pointed to by `it`.
  //
  // This merely updates the pertinent control byte. This can be used in
  // conjunction with Policy::transfer to move the object to another slot.
  template <bool kSooEnabled, size_t kSlotSize, bool kIsDefaultAlloc>
  void erase_meta_only(const HashSetIteratorBase& it) {
    if (is_small()) {
      erase_meta_only_small<kSooEnabled, kSlotSize>();
      return;
    }
    erase_meta_only_large<kSlotSize, kIsDefaultAlloc>(it);
  }
  template <bool kSooEnabled, size_t kSlotSize>
  void erase_meta_only_small() {
    EraseMetaOnlySmall(common(), kSooEnabled, kSlotSize);
  }
  template <size_t kSlotSize, bool kIsDefaultAlloc>
  void erase_meta_only_large(const HashSetIteratorBase& it) {
    const size_t cap = common().capacity();
    const auto* slot_ptr = sized_slot_array<kSlotSize, kIsDefaultAlloc>(cap);
    // `it` can be non-iterable iterator, so we can't use it.control().
    const size_t index = static_cast<size_t>(
        static_cast<decltype(slot_ptr)>(it.slot_) - slot_ptr);
    EraseMetaOnlyLarge(common(), index, kSlotSize);
  }

  template <class Hash, class KeyType>
  static constexpr bool IsAbslHash() {
    // Strip `const` so const slot key types match non-const `absl::Hash<K>`.
    using NonConstKey = std::remove_const_t<KeyType>;
    return std::is_same_v<Hash, absl::Hash<NonConstKey>> ||
           (!HasAbslContainerHash<NonConstKey>::value &&
            std::is_same_v<Hash, typename absl::container_internal::HashEq<
                                     NonConstKey>::Hash>) ||
           // Note: this is useful (in addition to the above case) for cases of
           // `absl_container_hash =
           // DefaultHashContainerHash<absl::string_view>`.
           std::is_same_v<Hash, absl::container_internal::StringHash> ||
           // TODO(b/384509507): resolve `no header providing
           // "absl::hash_internal::TransparentHash" is directly included`.
           // Maybe we should make "internal/hash.h" be a separate library.
           is_instance_of<Hash, absl::hash_internal::TransparentHash>::value;
  }

  // Hashing parameters shared by `raw_hash_set` and the type-erased
  // `find_or_prepare_insert_large`.
  template <class Hash, class SlotKey>
  struct HashParams {
    static constexpr bool kIsAbsl = IsAbslHash<Hash, SlotKey>();
    // `PerTableSeed::seed()` is already shifted into the top `kSeedBitCount`
    // bits of H1 (above H2), and is XORed into the hash output for both
    // `absl::Hash` (invoked with seed 0) and custom hashers.
    static_assert(sizeof(size_t) * 8 - HashtableInlineData::kSeedBitCount >= 7,
                  "Seed bits must not overlap H2");
    // TODO(b/187512498): clean up kSeedShift.
    static constexpr size_t kSeedShift = 0;
    // When `kIsAbsl` is true, `Hash` hashes `SlotKey` identically to
    // `absl::Hash<SlotKey>` (see `GetTypeErasedApplyToSlotFn`), but may convert
    // other lookup keys first (e.g. `const char*` for `StringHash`).
    template <class K>
    using HashKeyFor =
        HashKey<Hash, absl::remove_cvref_t<K>, kIsAbsl, kSeedShift,
                /*kUseCanonical=*/kIsAbsl &&
                    std::is_same_v<absl::remove_cvref_t<K>,
                                   absl::remove_cvref_t<SlotKey>>>;
  };

  template <class SlotKey, class Hash, size_t kHasherOffset, class K>
  ABSL_ATTRIBUTE_ALWAYS_INLINE size_t hash_of(const K& key) const {
    using Params = HashParams<Hash, SlotKey>;
    const Hash& hash_ref = *reinterpret_cast<const Hash*>(
        reinterpret_cast<const char*>(this) + kHasherOffset);
    // Compute the unseeded hash before loading `common().seed()` so the seed is
    // not kept live across out-of-line hash calls and shares the `inline_data_`
    // load with `capacity_impl()`.
    const size_t unseeded =
        HashElement<Hash, Params::kIsAbsl, Params::kSeedShift>{hash_ref,
                                                               0}(key);
    return unseeded ^ common().seed().seed();
  }

  template <class Key, size_t kSlotSize, bool kIsDefaultAlloc, class Hash,
            size_t kHasherOffset, class Eq, size_t kEqOffset, class SlotEq>
  HashSetIteratorBase find_large(Key key) {
    prefetch_heap_block<kIsDefaultAlloc>();
    const Eq& eq_ref = *reinterpret_cast<const Eq*>(
        reinterpret_cast<const char*>(this) + kEqOffset);
    const size_t hash =
        hash_of<typename SlotEq::SlotKeyType, Hash, kHasherOffset>(key);
    const ProbeCapacity probe_capacity(common().capacity_impl());
    const size_t cap = probe_capacity.capacity();
    ABSL_ASSUME(cap > kMaxSmallCapacity);
    auto seq = probe(probe_capacity, hash);
    const h2_t h2 = H2(hash);
    ctrl_t* ctrl = control<kIsDefaultAlloc>();
    auto* slot_array = sized_slot_array<kSlotSize, kIsDefaultAlloc>(cap);
    while (true) {
      // Loading the group before slot prefetch decreases critical path latency.
      Group g{ctrl + seq.offset()};
      prefetch_slot(slot_array + seq.offset());
      // Predict one iteration (common case for find-hit).
      if (auto match = g.Match(h2); ABSL_PREDICT_TRUE(match)) {
        do {
          const size_t offset = seq.offset(*match);
          if (ABSL_PREDICT_TRUE(SlotEq{}(eq_ref, slot_array + offset, key)))
            return iterator_at_ptr(ctrl + offset, slot_array + offset);
        } while (ABSL_PREDICT_FALSE(++match));
      }
      if (ABSL_PREDICT_TRUE(g.MaskEmpty())) return iterator_base_end();
      seq.next();
    }
  }

  // `policy` is a runtime argument so that tables that differ only in other
  // policy functions share one instantiation.
  template <class Key, size_t kSlotSize, bool kIsDefaultAlloc, class Hash,
            size_t kHasherOffset, class Eq, size_t kEqOffset, class SlotEq>
  std::pair<void*, bool> find_or_prepare_insert_large(
      const PolicyFunctions& policy, Key key) {
    using SlotKeyType = typename SlotEq::SlotKeyType;

    prefetch_heap_block<kIsDefaultAlloc>();
    const Eq& eq_ref = *reinterpret_cast<const Eq*>(
        reinterpret_cast<const char*>(this) + kEqOffset);
    const size_t hash = hash_of<SlotKeyType, Hash, kHasherOffset>(key);
    const ProbeCapacity probe_capacity(common().capacity_impl());
    const size_t cap = probe_capacity.capacity();
    ABSL_ASSUME(cap > kMaxSmallCapacity);
    auto seq = probe(probe_capacity, hash);
    const h2_t h2 = H2(hash);
    const ctrl_t* ctrl = control<kIsDefaultAlloc>();
    auto* slot_array = sized_slot_array<kSlotSize, kIsDefaultAlloc>(cap);
    while (true) {
      // Loading the group before slot prefetch decreases critical path latency.
      Group g{ctrl + seq.offset()};
      prefetch_slot(slot_array + seq.offset());
      // Predict one iteration (common case for insert-hit).
      if (auto match = g.Match(h2); ABSL_PREDICT_TRUE(match)) {
        do {
          void* slot = slot_array + seq.offset(*match);
          if (ABSL_PREDICT_TRUE(SlotEq{}(eq_ref, slot, key)))
            return {slot, false};
        } while (ABSL_PREDICT_FALSE(++match));
      }
      auto mask_empty = g.MaskEmpty();
      if (ABSL_PREDICT_TRUE(mask_empty)) {
        size_t target_group_offset = seq.offset();
        void* slot;
        if constexpr (SwisstableGenerationsEnabled()) {
          using Hasher =
              typename HashParams<Hash, SlotKeyType>::template HashKeyFor<Key>;
          const Hash& hash_ref = *reinterpret_cast<const Hash*>(
              reinterpret_cast<const char*>(this) + kHasherOffset);
          Hasher hash_key{hash_ref, key};
          slot = PrepareInsertLargeGenerationsEnabled(
              common(), policy, hash, mask_empty, target_group_offset,
              hash_key.data(), Hasher::get_hash_fn());
        } else {
          slot = PrepareInsertLarge(common(), policy, hash, mask_empty,
                                    target_group_offset);
        }
        return {slot, true};
      }
      seq.next();
    }
  }
};

// A SwissTable.
//
// Policy: a policy defines how to perform different operations on
// the slots of the hashtable (see hash_policy_traits.h for the full interface
// of policy).
//
// Params...: a variadic list of parameters that allows us to omit default
//            types. This reduces the mangled name of the class and the size of
//            debug strings like __PRETTY_FUNCTION__. Default types do not give
//            any new information.
//
// Hash: a (possibly polymorphic) functor that hashes keys of the hashtable. The
// functor should accept a key and return size_t as hash. For best performance
// it is important that the hash function provides high entropy across all bits
// of the hash.
// This is the first element in `Params...` if it exists, or Policy::DefaultHash
// otherwise.
//
// Eq: a (possibly polymorphic) functor that compares two keys for equality. It
// should accept two (of possibly different type) keys and return a bool: true
// if they are equal, false if they are not. If two keys compare equal, then
// their hash values as defined by Hash MUST be equal.
// This is the second element in `Params...` if it exists, or Policy::DefaultEq
// otherwise.
//
// Allocator: an Allocator
// [https://en.cppreference.com/w/cpp/named_req/Allocator] with which
// the storage of the hashtable will be allocated and the elements will be
// constructed and destroyed.
// This is the third element in `Params...` if it exists, or
// Policy::DefaultAlloc otherwise.
template <class Policy, class... Params>
class raw_hash_set : public raw_hash_set_base {
  using PolicyTraits = hash_policy_traits<Policy>;
  using Hash = GetFromListOr<typename Policy::DefaultHash, 0, Params...>;
  using Eq = GetFromListOr<typename Policy::DefaultEq, 1, Params...>;
  using Alloc = GetFromListOr<typename Policy::DefaultAlloc, 2, Params...>;
  using KeyArgImpl =
      KeyArg<IsTransparent<Eq>::value && IsTransparent<Hash>::value>;

  static_assert(
      std::is_same_v<
          typename InstantiateRawHashSet<Policy, Hash, Eq, Alloc>::type,
          raw_hash_set>,
      "Redundant template parameters were passed. Use InstantiateRawHashSet<> "
      "instead");

 public:
  using init_type = typename PolicyTraits::init_type;
  using key_type = typename PolicyTraits::key_type;
  using allocator_type = Alloc;
  using hasher = Hash;
  using key_equal = Eq;
  using policy_type = Policy;
  using value_type = typename PolicyTraits::value_type;
  using reference = value_type&;
  using const_reference = const value_type&;
  using pointer = typename std::allocator_traits<
      allocator_type>::template rebind_traits<value_type>::pointer;
  using const_pointer = typename std::allocator_traits<
      allocator_type>::template rebind_traits<value_type>::const_pointer;

 private:
  // Alias used for heterogeneous lookup functions.
  // `const_key_arg<K>` evaluates to `const K&` when the functors are
  // transparent and to `AddConstRefIfExpensiveToCopy<key_type>` otherwise. It
  // permits template argument deduction on `K` for the transparent case.
  template <class K>
  using const_key_arg =
      typename KeyArgImpl::template SelectReadOnly<K, key_type>;

  using slot_type = typename PolicyTraits::slot_type;

  using HashParams = raw_hash_set_base::HashParams<hasher, key_type>;
  constexpr static bool kIsAbslHash = HashParams::kIsAbsl;
  constexpr static size_t kSeedShift = HashParams::kSeedShift;
  template <class K>
  using HashKeyFor = typename HashParams::template HashKeyFor<K>;

  constexpr static bool SooEnabled() {
    return FitsInSooSlot(sizeof(slot_type), alignof(slot_type));
  }

  constexpr static bool HashtablezForTableEnabled() {
#if defined(ABSL_INTERNAL_HASHTABLEZ_SAMPLE)
    return ShouldSampleHashtablezInfoForAlloc<CharAlloc>();
#else
    return false;
#endif
  }

  constexpr static size_t DefaultCapacity() {
    return SooEnabled() ? SooCapacity() : 0;
  }
  constexpr static size_t MaxValidSize() {
    return container_internal::MaxValidSize(sizeof(key_type),
                                            sizeof(slot_type));
  }
  constexpr static size_t MaxValidCapacity() {
    return SizeToCapacity(MaxValidSize());
  }

  // Give an early error when key_type is not hashable/eq.
  auto KeyTypeCanBeHashed(const Hash& h, const key_type& k) -> decltype(h(k));
  auto KeyTypeCanBeEq(const Eq& eq, const key_type& k) -> decltype(eq(k, k));

  // Try to be helpful when the hasher returns an unreasonable type.
  using key_hash_result =
      absl::remove_cvref_t<decltype(std::declval<const Hash&>()(
          std::declval<const key_type&>()))>;
  static_assert(sizeof(key_hash_result) >= sizeof(size_t),
                "`Hash::operator()` should return a `size_t`");

  using AllocTraits = std::allocator_traits<allocator_type>;
  // People are often sloppy with the exact type of their allocator (sometimes
  // it has an extra const or is missing the pair, but rebinds made it work
  // anyway).
  using CharAlloc =
      typename std::allocator_traits<Alloc>::template rebind_alloc<char>;
  constexpr static bool kIsDefaultAlloc =
      std::is_same_v<CharAlloc, std::allocator<char>>;

  static_assert(std::is_lvalue_reference_v<reference>,
                "Policy::element() must return a reference");

  // An enabler for insert(T&&): T must be convertible to init_type or be the
  // same as [cv] value_type [ref].
  template <class T>
  using Insertable = std::disjunction<
      std::is_same<absl::remove_cvref_t<reference>, absl::remove_cvref_t<T>>,
      std::is_convertible<T, init_type>>;

  // Bit-fields cannot be moved, and types with trivial copy and move
  // constructors should also not be moved.
  template <class T>
  using EnableElementMoveFrom = std::bool_constant<
      std::is_pointer_v<T*> &&
      !type_traits_internal::IsAllocMoveSameAsCopy<T, Alloc>::value>;

  template <class... Ts>
  using IsDecomposable = IsDecomposable<void, PolicyTraits, Hash, Eq, Ts...>;

  template <class T, class ParamTypeToExclude>
  using IsDecomposableAndInsertableImpl = std::bool_constant<
      // Make sure that T isn't convertible to the preferred-qualified version
      // of init_type itself, or otherwise we'll have ambiguous overloads.
      !std::conjunction_v<
          std::is_same<remove_cvref_t<T>, remove_cvref_t<ParamTypeToExclude>>,
          std::is_convertible<T, ParamTypeToExclude>> &&
      IsDecomposable<std::enable_if_t<Insertable<T>::value, T>>::value>;

  template <class T>
  using IsDecomposableAndInsertable = IsDecomposableAndInsertableImpl<
      T,
      PreferredMoveParamType<init_type, Alloc,
                             (std::conditional_t<false, T, std::nullptr_t>())>>;

  // Evaluates to true if an assignment from the given type would require the
  // source object to remain alive for the life of the element.
  template <class U>
  using IsLifetimeBoundAssignmentFrom = std::conditional_t<
      policy_trait_element_is_owner<Policy>::value, std::false_type,
      type_traits_internal::IsLifetimeBoundAssignment<init_type, U>>;

 public:
  static_assert(std::is_same_v<pointer, value_type*>,
                "Allocators with custom pointer types are not supported");
  static_assert(std::is_same_v<const_pointer, const value_type*>,
                "Allocators with custom pointer types are not supported");

  class iterator : private HashSetIteratorBase {
    using Base = HashSetIteratorBase;
    friend class raw_hash_set;
    friend struct HashtableFreeFunctionsAccess;

   public:
    using iterator_category = std::forward_iterator_tag;
    using value_type = typename raw_hash_set::value_type;
    using reference =
        std::conditional_t<PolicyTraits::constant_iterators::value,
                            const value_type&, value_type&>;
    using pointer = std::remove_reference_t<reference>*;
    using difference_type = typename raw_hash_set::difference_type;

    iterator() = default;

    // PRECONDITION: not an end() iterator.
    reference operator*() const {
      return PolicyTraits::element(to_slot(this->deref_slot()));
    }

    // PRECONDITION: not an end() iterator.
    pointer operator->() const {
      return &PolicyTraits::element(to_slot(this->arrow_slot()));
    }

    // PRECONDITION: not an end() iterator.
    ABSL_ATTRIBUTE_ALWAYS_INLINE iterator& operator++() {
      this->increment<sizeof(slot_type)>();
      return *this;
    }
    // PRECONDITION: not an end() iterator.
    iterator operator++(int) {
      auto tmp = *this;
      ++*this;
      return tmp;
    }

    friend bool operator==(const iterator& a, const iterator& b) {
      return a.equals(b);
    }
    friend bool operator!=(const iterator& a, const iterator& b) {
      return !(a == b);
    }

   private:
    using Base::Base;
    using Base::unchecked_is_end;
    ABSL_ATTRIBUTE_ALWAYS_INLINE explicit iterator(const Base& b) : Base(b) {}

    // Dereferences the iterator without ABSL Hardening iterator invalidation
    // checks.
    ABSL_ATTRIBUTE_ALWAYS_INLINE reference unchecked_deref() const {
      return PolicyTraits::element(slot());
    }

    ABSL_ATTRIBUTE_ALWAYS_INLINE slot_type* slot() const {
      return to_slot(this->slot_);
    }
  };

  class const_iterator {
    friend class raw_hash_set;
    template <class Container, typename Enabler>
    friend struct absl::container_internal::hashtable_debug_internal::
        HashtableDebugAccess;

   public:
    using iterator_category = typename iterator::iterator_category;
    using value_type = typename raw_hash_set::value_type;
    using reference = typename raw_hash_set::const_reference;
    using pointer = typename raw_hash_set::const_pointer;
    using difference_type = typename raw_hash_set::difference_type;

    const_iterator() = default;
    // Implicit construction from iterator.
    const_iterator(iterator i) : inner_(std::move(i)) {}  // NOLINT

    reference operator*() const { return *inner_; }
    pointer operator->() const { return inner_.operator->(); }

    ABSL_ATTRIBUTE_ALWAYS_INLINE const_iterator& operator++() {
      ++inner_;
      return *this;
    }
    const_iterator operator++(int) { return inner_++; }

    friend bool operator==(const const_iterator& a, const const_iterator& b) {
      return a.inner_ == b.inner_;
    }
    friend bool operator!=(const const_iterator& a, const const_iterator& b) {
      return !(a == b);
    }

   private:
    ABSL_ATTRIBUTE_ALWAYS_INLINE bool unchecked_is_end() const {
      return inner_.unchecked_is_end();
    }
    ABSL_ATTRIBUTE_ALWAYS_INLINE reference unchecked_deref() const {
      return inner_.unchecked_deref();
    }
    ABSL_ATTRIBUTE_ALWAYS_INLINE slot_type* slot() const {
      return inner_.slot();
    }

    iterator inner_;
  };

  using node_type = node_handle<Policy, hash_policy_traits<Policy>, Alloc>;
  using insert_return_type = InsertReturnType<iterator, node_type>;

  // Note: can't use `= default` due to non-default noexcept (causes
  // problems for some compilers). NOLINTNEXTLINE
  raw_hash_set() noexcept(
      std::is_nothrow_default_constructible_v<hasher> &&
      std::is_nothrow_default_constructible_v<key_equal> &&
      std::is_nothrow_default_constructible_v<allocator_type>)
      : hash_(), eq_(), alloc_() {}

  explicit raw_hash_set(size_t reservation_size, const hasher& hash = hasher(),
                        const key_equal& eq = key_equal(),
                        const allocator_type& alloc = allocator_type())
      : common_(CommonFields::CreateDefault<SooEnabled()>()),
        hash_(hash),
        eq_(eq),
        alloc_(alloc) {
    if (reservation_size > DefaultCapacity()) {
      ReserveTableToFitNewSize(common(), GetPolicyFunctions(),
                               reservation_size);
    }
  }

  raw_hash_set(size_t reservation_size, const hasher& hash,
               const allocator_type& alloc)
      : raw_hash_set(reservation_size, hash, key_equal(), alloc) {}

  raw_hash_set(size_t reservation_size, const allocator_type& alloc)
      : raw_hash_set(reservation_size, hasher(), key_equal(), alloc) {}

  explicit raw_hash_set(const allocator_type& alloc)
      : raw_hash_set(0, hasher(), key_equal(), alloc) {}

  template <class InputIter>
  raw_hash_set(InputIter first, InputIter last, size_t reservation_size = 0,
               const hasher& hash = hasher(), const key_equal& eq = key_equal(),
               const allocator_type& alloc = allocator_type())
      : raw_hash_set(
            SelectReservationSizeForIterRange(first, last, reservation_size),
            hash, eq, alloc) {
    insert(first, last);
  }

  template <class InputIter>
  raw_hash_set(InputIter first, InputIter last, size_t reservation_size,
               const hasher& hash, const allocator_type& alloc)
      : raw_hash_set(first, last, reservation_size, hash, key_equal(), alloc) {}

  template <class InputIter>
  raw_hash_set(InputIter first, InputIter last, size_t reservation_size,
               const allocator_type& alloc)
      : raw_hash_set(first, last, reservation_size, hasher(), key_equal(),
                     alloc) {}

#if defined(__cpp_lib_containers_ranges) && \
    __cpp_lib_containers_ranges >= 202202L
  template <typename R>
  raw_hash_set(std::from_range_t, R&& rg, size_type reservation_size = 0,
               const hasher& hash = hasher(), const key_equal& eq = key_equal(),
               const allocator_type& alloc = allocator_type())
      : raw_hash_set(std::begin(rg), std::end(rg), reservation_size, hash, eq,
                     alloc) {}

  template <typename R>
  raw_hash_set(std::from_range_t, R&& rg, size_type reservation_size,
               const allocator_type& alloc)
      : raw_hash_set(std::from_range, std::forward<R>(rg), reservation_size,
                     hasher(), key_equal(), alloc) {}

  template <typename R>
  raw_hash_set(std::from_range_t, R&& rg, size_type reservation_size,
               const hasher& hash, const allocator_type& alloc)
      : raw_hash_set(std::from_range, std::forward<R>(rg), reservation_size,
                     hash, key_equal(), alloc) {}
#endif

  template <class InputIter>
  raw_hash_set(InputIter first, InputIter last, const allocator_type& alloc)
      : raw_hash_set(first, last, 0, hasher(), key_equal(), alloc) {}

  // Instead of accepting std::initializer_list<value_type> as the first
  // argument like std::unordered_set<value_type> does, we have two overloads
  // that accept std::initializer_list<T> and std::initializer_list<init_type>.
  // This is advantageous for performance.
  //
  //   // Turns {"abc", "def"} into std::initializer_list<std::string>, then
  //   // copies the strings into the set.
  //   std::unordered_set<std::string> s = {"abc", "def"};
  //
  //   // Turns {"abc", "def"} into std::initializer_list<const char*>, then
  //   // copies the strings into the set.
  //   absl::flat_hash_set<std::string> s = {"abc", "def"};
  //
  // The same trick is used in insert().
  //
  // The enabler is necessary to prevent this constructor from triggering where
  // the copy constructor is meant to be called.
  //
  //   absl::flat_hash_set<int> a, b{a};
  template <class T, std::enable_if_t<Insertable<T>::value, int> = 0>
  raw_hash_set(std::initializer_list<T> init, size_t reservation_size = 0,
               const hasher& hash = hasher(), const key_equal& eq = key_equal(),
               const allocator_type& alloc = allocator_type())
      : raw_hash_set(init.begin(), init.end(), reservation_size, hash, eq,
                     alloc) {}

  raw_hash_set(std::initializer_list<init_type> init,
               size_t reservation_size = 0, const hasher& hash = hasher(),
               const key_equal& eq = key_equal(),
               const allocator_type& alloc = allocator_type())
      : raw_hash_set(init.begin(), init.end(), reservation_size, hash, eq,
                     alloc) {}

  template <class T, std::enable_if_t<Insertable<T>::value, int> = 0>
  raw_hash_set(std::initializer_list<T> init, size_t reservation_size,
               const hasher& hash, const allocator_type& alloc)
      : raw_hash_set(init, reservation_size, hash, key_equal(), alloc) {}

  raw_hash_set(std::initializer_list<init_type> init, size_t reservation_size,
               const hasher& hash, const allocator_type& alloc)
      : raw_hash_set(init, reservation_size, hash, key_equal(), alloc) {}

  template <class T, std::enable_if_t<Insertable<T>::value, int> = 0>
  raw_hash_set(std::initializer_list<T> init, size_t reservation_size,
               const allocator_type& alloc)
      : raw_hash_set(init, reservation_size, hasher(), key_equal(), alloc) {}

  raw_hash_set(std::initializer_list<init_type> init, size_t reservation_size,
               const allocator_type& alloc)
      : raw_hash_set(init, reservation_size, hasher(), key_equal(), alloc) {}

  template <class T, std::enable_if_t<Insertable<T>::value, int> = 0>
  raw_hash_set(std::initializer_list<T> init, const allocator_type& alloc)
      : raw_hash_set(init, 0, hasher(), key_equal(), alloc) {}

  raw_hash_set(std::initializer_list<init_type> init,
               const allocator_type& alloc)
      : raw_hash_set(init, 0, hasher(), key_equal(), alloc) {}

  raw_hash_set(const raw_hash_set& that)
      : raw_hash_set(that, AllocTraits::select_on_container_copy_construction(
                               allocator_type(that.char_alloc_ref()))) {}

  raw_hash_set(const raw_hash_set& that, const allocator_type& a)
      : raw_hash_set(0, that.hash_ref(), that.eq_ref(), a) {
    Copy(common(), GetPolicyFunctions(), that.common(), &copy_slot_fn);
  }

  ABSL_ATTRIBUTE_NOINLINE raw_hash_set(raw_hash_set&& that) noexcept(
      std::is_nothrow_copy_constructible_v<hasher> &&
      std::is_nothrow_copy_constructible_v<key_equal> &&
      std::is_nothrow_copy_constructible_v<allocator_type>)
      :  // Hash, equality and allocator are copied instead of moved because
         // `that` must be left valid. If Hash is std::function<Key>, moving it
         // would create a nullptr functor that cannot be called.
         // Note: we avoid using exchange for better generated code.
        common_(PolicyTraits::transfer_uses_memcpy() || !that.is_full_soo()
                    ? std::move(that.common())
                    : CommonFields{full_soo_tag_t{},
                                   that.common().soo_has_tried_sampling()}),
        hash_(that.hash_ref()),
        eq_(that.eq_ref()),
        alloc_(that.char_alloc_ref()) {
    if constexpr (SooEnabled() && !PolicyTraits::transfer_uses_memcpy()) {
      if (that.is_full_soo()) {
        transfer(soo_slot(), that.soo_slot());
      }
    }
    that.common() = CommonFields::CreateDefault<SooEnabled()>();
    annotate_for_bug_detection_on_move(that);
  }

  raw_hash_set(raw_hash_set&& that, const allocator_type& a)
      : common_(CommonFields::CreateDefault<SooEnabled()>()),
        hash_(that.hash_ref()),
        eq_(that.eq_ref()),
        alloc_(a) {
    if (CharAlloc(a) == that.char_alloc_ref()) {
      swap_common(that);
      annotate_for_bug_detection_on_move(that);
    } else {
      move_elements_allocs_unequal(std::move(that));
    }
  }

  raw_hash_set& operator=(const raw_hash_set& that) {
    that.AssertNotDebugCapacity();
    if (ABSL_PREDICT_FALSE(this == &that)) return *this;
    constexpr bool propagate_alloc =
        AllocTraits::propagate_on_container_copy_assignment::value;
    // TODO(ezb): maybe avoid allocating a new backing array if this->capacity()
    // is an exact match for that.size(). If this->capacity() is too big, then
    // it would make iteration very slow to reuse the allocation. Maybe we can
    // do the same heuristic as clear() and reuse if it's small enough.
    allocator_type alloc(propagate_alloc ? that.char_alloc_ref()
                                         : char_alloc_ref());
    raw_hash_set tmp(that, alloc);
    // NOLINTNEXTLINE: not returning *this for performance.
    return assign_impl<propagate_alloc>(std::move(tmp));
  }

  raw_hash_set& operator=(raw_hash_set&& that) noexcept(
      AllocTraits::is_always_equal::value &&
      std::is_nothrow_move_assignable_v<hasher> &&
      std::is_nothrow_move_assignable_v<key_equal>) {
    // TODO(sbenza): We should only use the operations from the noexcept clause
    // to make sure we actually adhere to that contract.
    // NOLINTNEXTLINE: not returning *this for performance.
    return move_assign(std::move(that));
  }

  ~raw_hash_set() {
    destructor_impl();
    if constexpr (SwisstableGenerationsOrDebugEnabled()) {
      // Prevent the compiler from optimizing away the store.
      const_cast<volatile CommonFields&>(common()).set_capacity(
          HashtableCapacity::CreateDestroyed());
    }
  }

  iterator begin() ABSL_ATTRIBUTE_LIFETIME_BOUND {
    if (ABSL_PREDICT_FALSE(empty())) return end();
    if (is_small()) return single_iterator();
    iterator it = {control(), slot_array(capacity()),
                   common().generation_ptr()};
    it.template skip_empty_or_deleted<sizeof(slot_type)>();
    ABSL_SWISSTABLE_ASSERT(IsFull(*it.control()));
    return it;
  }
  iterator end() ABSL_ATTRIBUTE_LIFETIME_BOUND {
    return iterator(iterator_base_end());
  }

  const_iterator begin() const ABSL_ATTRIBUTE_LIFETIME_BOUND {
    return const_cast<raw_hash_set*>(this)->begin();
  }
  const_iterator end() const ABSL_ATTRIBUTE_LIFETIME_BOUND {
    return const_cast<raw_hash_set*>(this)->end();
  }
  const_iterator cbegin() const ABSL_ATTRIBUTE_LIFETIME_BOUND {
    return begin();
  }
  const_iterator cend() const ABSL_ATTRIBUTE_LIFETIME_BOUND { return end(); }

  size_t size() const {
    AssertNotDebugCapacity();
    const size_t size = common().size();
    [[maybe_unused]] const size_t kMaxValidSize = MaxValidSize();
    ABSL_ASSUME(size <= kMaxValidSize);
    return size;
  }
  size_t capacity() const {
    const size_t cap = common().capacity();
    // Compiler complains when using functions in ASSUME so use local variables.
    [[maybe_unused]] const bool kIsValid = IsValidCapacity(cap);
    [[maybe_unused]] constexpr size_t kDefaultCapacity = DefaultCapacity();
    [[maybe_unused]] const size_t kMaxValidCapacity = MaxValidCapacity();
    ABSL_ASSUME(kIsValid || cap == 0);
    ABSL_ASSUME(cap >= kDefaultCapacity);
    ABSL_ASSUME(cap <= kMaxValidCapacity);
    return cap;
  }
  size_t max_size() const { return MaxValidSize(); }

  ABSL_ATTRIBUTE_REINITIALIZES void clear() {
    Clear<SooEnabled()>(common(), GetAllocPolicy(), get_destroy_slot_fn());
  }

  // This overload kicks in when the argument is an rvalue of insertable and
  // decomposable type other than init_type.
  //
  //   flat_hash_map<std::string, int> m;
  //   m.insert(std::make_pair("abc", 42));
  template <class T,
            int = std::enable_if_t<IsDecomposableAndInsertable<T>::value &&
                                       EnableElementMoveFrom<T>::value &&
                                       !IsLifetimeBoundAssignmentFrom<T>::value,
                                   int>()>
  std::pair<iterator, bool> insert(T&& value) ABSL_ATTRIBUTE_LIFETIME_BOUND {
    return emplace(std::forward<T>(value));
  }

  template <class T, int&...,
            std::enable_if_t<IsDecomposableAndInsertable<T>::value &&
                                 EnableElementMoveFrom<T>::value &&
                                 IsLifetimeBoundAssignmentFrom<T>::value,
                             int> = 0>
  std::pair<iterator, bool> insert(
      T&& value ABSL_INTERNAL_ATTRIBUTE_CAPTURED_BY_THIS)
      ABSL_ATTRIBUTE_LIFETIME_BOUND {
    return this->template insert<T, 0>(std::forward<T>(value));
  }

  // This overload kicks in when the argument is a bitfield or an lvalue of
  // insertable and decomposable type.
  //
  //   union { int n : 1; };
  //   flat_hash_set<int> s;
  //   s.insert(n);
  //
  //   flat_hash_set<std::string> s;
  //   const char* p = "hello";
  //   s.insert(p);
  //
  template <class T, int = std::enable_if_t<
                         IsDecomposableAndInsertable<const T&>::value &&
                             !IsLifetimeBoundAssignmentFrom<const T&>::value,
                         int>()>
  std::pair<iterator, bool> insert(const T& value)
      ABSL_ATTRIBUTE_LIFETIME_BOUND {
    return emplace(value);
  }
  template <class T, int&...,
            std::enable_if_t<IsDecomposableAndInsertable<const T&>::value &&
                                 IsLifetimeBoundAssignmentFrom<const T&>::value,
                             int> = 0>
  std::pair<iterator, bool> insert(
      const T& value ABSL_INTERNAL_ATTRIBUTE_CAPTURED_BY_THIS)
      ABSL_ATTRIBUTE_LIFETIME_BOUND {
    return this->template insert<T, 0>(value);
  }

  // This overload kicks in when the argument is an rvalue of init_type. Its
  // purpose is to handle brace-init-list arguments.
  //
  //   flat_hash_map<std::string, int> s;
  //   s.insert({"abc", 42});
  template <std::nullptr_t Dummy = nullptr>
  std::pair<iterator, bool> insert(
      PreferredMoveParamType<init_type, Alloc, Dummy> value)
      ABSL_ATTRIBUTE_LIFETIME_BOUND
#if ABSL_INTERNAL_CPLUSPLUS_LANG >= 202002L
    requires(!IsLifetimeBoundAssignmentFrom<init_type>::value)
#endif
  {
    return emplace(std::move(value));
  }
#if ABSL_INTERNAL_CPLUSPLUS_LANG >= 202002L
  template <std::nullptr_t Dummy = nullptr>
  std::pair<iterator, bool> insert(
      PreferredMoveParamType<init_type, Alloc, Dummy> value
          ABSL_INTERNAL_ATTRIBUTE_CAPTURED_BY_THIS)
      ABSL_ATTRIBUTE_LIFETIME_BOUND
    requires(IsLifetimeBoundAssignmentFrom<init_type>::value)
  {
    return emplace(std::move(value));
  }
#endif

  template <class T,
            int = std::enable_if_t<IsDecomposableAndInsertable<T>::value &&
                                       EnableElementMoveFrom<T>::value &&
                                       !IsLifetimeBoundAssignmentFrom<T>::value,
                                   int>()>
  iterator insert(const_iterator, T&& value) ABSL_ATTRIBUTE_LIFETIME_BOUND {
    return insert(std::forward<T>(value)).first;
  }
  template <class T, int&...,
            std::enable_if_t<IsDecomposableAndInsertable<T>::value &&
                                 EnableElementMoveFrom<T>::value &&
                                 IsLifetimeBoundAssignmentFrom<T>::value,
                             int> = 0>
  iterator insert(const_iterator hint,
                  T&& value ABSL_INTERNAL_ATTRIBUTE_CAPTURED_BY_THIS)
      ABSL_ATTRIBUTE_LIFETIME_BOUND {
    return this->template insert<T, 0>(hint, std::forward<T>(value));
  }

  template <class T, std::enable_if_t<
                         IsDecomposableAndInsertable<const T&>::value, int> = 0>
  iterator insert(const_iterator,
                  const T& value) ABSL_ATTRIBUTE_LIFETIME_BOUND {
    return insert(value).first;
  }

  template <std::nullptr_t Dummy = nullptr>
  iterator insert(const_iterator,
                  PreferredMoveParamType<init_type, Alloc, Dummy> value)
      ABSL_ATTRIBUTE_LIFETIME_BOUND {
    return insert(std::move(value)).first;
  }

  template <class InputIt>
  void insert(InputIt first, InputIt last) {
    insert_range(first, last);
  }

  template <class T, std::enable_if_t<Insertable<const T&>::value, int> = 0>
  void insert(std::initializer_list<T> ilist) {
    insert_range(ilist.begin(), ilist.end());
  }

  void insert(std::initializer_list<init_type> ilist) {
    insert_range(ilist.begin(), ilist.end());
  }

  insert_return_type insert(node_type&& node) ABSL_ATTRIBUTE_LIFETIME_BOUND {
    if (!node) return {end(), false, node_type()};
    const auto& elem = PolicyTraits::element(CommonAccess::GetSlot(node));
    auto res = PolicyTraits::apply(
        InsertSlot<false>{*this, std::move(*CommonAccess::GetSlot(node))},
        elem);
    if (res.second) {
      CommonAccess::Reset(&node);
      return {res.first, true, node_type()};
    } else {
      return {res.first, false, std::move(node)};
    }
  }

  iterator insert(const_iterator,
                  node_type&& node) ABSL_ATTRIBUTE_LIFETIME_BOUND {
    auto res = insert(std::move(node));
    node = std::move(res.node);
    return res.position;
  }

  // This overload kicks in if we can deduce the key from args. This enables us
  // to avoid constructing value_type if an entry with the same key already
  // exists.
  //
  // For example:
  //
  //   flat_hash_map<std::string, std::string> m = {{"abc", "def"}};
  //   // Creates no std::string copies and makes no heap allocations.
  //   m.emplace("abc", "xyz");
  template <class... Args,
            std::enable_if_t<IsDecomposable<Args...>::value, int> = 0>
  std::pair<iterator, bool> emplace(Args&&... args)
      ABSL_ATTRIBUTE_LIFETIME_BOUND {
    return PolicyTraits::apply(EmplaceDecomposable{*this},
                               std::forward<Args>(args)...);
  }

  // This overload kicks in if we cannot deduce the key from args. It constructs
  // value_type unconditionally and then either moves it into the table or
  // destroys.
  template <class... Args,
            std::enable_if_t<!IsDecomposable<Args...>::value, int> = 0>
  std::pair<iterator, bool> emplace(Args&&... args)
      ABSL_ATTRIBUTE_LIFETIME_BOUND {
    alignas(slot_type) unsigned char raw[sizeof(slot_type)];
    slot_type* slot = to_slot(&raw);

    construct(slot, std::forward<Args>(args)...);
    const auto& elem = PolicyTraits::element(slot);
    return PolicyTraits::apply(InsertSlot<true>{*this, std::move(*slot)}, elem);
  }

  template <class... Args>
  iterator emplace_hint(const_iterator,
                        Args&&... args) ABSL_ATTRIBUTE_LIFETIME_BOUND {
    return emplace(std::forward<Args>(args)...).first;
  }

  // Extension API: support for lazy emplace.
  //
  // Looks up key in the table. If found, returns the iterator to the element.
  // Otherwise calls `f` with one argument of type `raw_hash_set::constructor`,
  // and returns an iterator to the new element.
  //
  // `f` must abide by several restrictions:
  //  - it MUST call `raw_hash_set::constructor` with arguments as if a
  //    `raw_hash_set::value_type` is constructed,
  //  - it MUST NOT access the container before the call to
  //    `raw_hash_set::constructor`, and
  //  - it MUST NOT erase the lazily emplaced element.
  // Doing any of these is undefined behavior.
  //
  // For example:
  //
  //   std::unordered_set<ArenaString> s;
  //   // Makes ArenaStr even if "abc" is in the map.
  //   s.insert(ArenaString(&arena, "abc"));
  //
  //   flat_hash_set<ArenaStr> s;
  //   // Makes ArenaStr only if "abc" is not in the map.
  //   s.lazy_emplace("abc", [&](const constructor& ctor) {
  //     ctor(&arena, "abc");
  //   });
  //
  // WARNING: This API is currently experimental. If there is a way to implement
  // the same thing with the rest of the API, prefer that.
  class constructor {
    friend class raw_hash_set;

   public:
    template <class... Args>
    void operator()(Args&&... args) const {
      ABSL_SWISSTABLE_ASSERT(*slot_);
      PolicyTraits::construct(alloc_, *slot_, std::forward<Args>(args)...);
      *slot_ = nullptr;
    }

   private:
    constructor(allocator_type* a, slot_type** slot) : alloc_(a), slot_(slot) {}

    allocator_type* alloc_;
    slot_type** slot_;
  };

  template <class K = key_type, class F>
  iterator lazy_emplace(const_key_arg<K> key,
                        F&& f) ABSL_ATTRIBUTE_LIFETIME_BOUND {
    auto res = find_or_prepare_insert<KeyParam<const_key_arg<K>>>(key);
    if (res.second) {
      slot_type* slot = res.first;
      allocator_type alloc(char_alloc_ref());
      std::forward<F>(f)(constructor(&alloc, &slot));
      ABSL_SWISSTABLE_ASSERT(!slot);
    }
    return non_iterable_iterator_at_slot(res.first);
  }

  // Extension API: support for heterogeneous keys.
  //
  //   std::unordered_set<std::string> s;
  //   // Turns "abc" into std::string.
  //   s.erase("abc");
  //
  //   flat_hash_set<std::string> s;
  //   // Uses "abc" directly without copying it into std::string.
  //   s.erase("abc");
  template <class K = key_type>
  size_type erase(const_key_arg<K> key) {
    auto it = find(key);
    if (it.unchecked_is_end()) return 0;
    erase(it);
    return 1;
  }

  // Erases the element pointed to by `it`. Unlike `std::unordered_set::erase`,
  // this method returns void to reduce algorithmic complexity to O(1). The
  // iterator is invalidated so any increment should be done before calling
  // erase (e.g. `erase(it++)`).
  void erase(const_iterator cit) { erase(cit.inner_); }

  // This overload is necessary because otherwise erase<K>(const K&) would be
  // a better match if non-const iterator is passed as an argument.
  void erase(iterator it) {
    ABSL_SWISSTABLE_ASSERT(capacity() > 0);
    AssertNotDebugCapacity();
    it.assert_is_full("erase()");
    destroy(it.slot());
    erase_meta_only<SooEnabled(), sizeof(slot_type), kIsDefaultAlloc>(it);
  }

  // TODO(b/515666499): Type erase entire function or begin/end case.
  iterator erase(const_iterator first,
                 const_iterator last) ABSL_ATTRIBUTE_LIFETIME_BOUND {
    AssertNotDebugCapacity();
    // We check for empty and for is_small because clear_backing_array requires
    // that capacity() > MaxSmallCapacity() as a precondition.
    if (empty()) return end();
    if (first == last) return last.inner_;
    if (is_small()) {
      destroy(single_slot());
      erase_meta_only_small<SooEnabled(), sizeof(slot_type)>();
      return end();
    }
    if (first == begin() && last == end()) {
      // TODO(ezb): we access control bytes in destroy_slots so it could make
      // sense to combine destroy_slots and clear_backing_array to avoid cache
      // misses when the table is large. Note that we also do this in clear().
      destroy_slots();
      clear_backing_array(/*reuse=*/true);
      common().set_reserved_growth(common().reservation_size());
      return end();
    }
    while (first != last) {
      erase(first++);
    }
    return last.inner_;
  }

  // Moves elements from `src` into `this`.
  // If the element already exists in `this`, it is left unmodified in `src`.
  template <
      typename... Params2,
      typename = std::enable_if_t<std::is_same_v<
          Alloc, typename raw_hash_set<Policy, Params2...>::allocator_type>>>
  void merge(raw_hash_set<Policy, Params2...>& src) {  // NOLINT
    AssertNotDebugCapacity();
    src.AssertNotDebugCapacity();
    assert(this != &src);
    // Returns whether insertion took place.
    const auto insert_slot = [this](slot_type* src_slot) {
      return PolicyTraits::apply(InsertSlot<false>{*this, std::move(*src_slot)},
                                 PolicyTraits::element(src_slot))
          .second;
    };

    if (src.is_small()) {
      if (src.empty_when_small()) return;
      if (insert_slot(src.single_slot()))
        src.template erase_meta_only_small<SooEnabled(), sizeof(slot_type)>();
      return;
    }
    for (auto it = src.begin(); !it.unchecked_is_end();) {
      auto next = std::next(it);
      if (insert_slot(it.slot()))
        src.template erase_meta_only_large<sizeof(slot_type),
                                           kIsDefaultAlloc>(it);
      it = next;
    }
  }

  template <
      typename... Params2,
      typename = std::enable_if_t<std::is_same_v<
          Alloc, typename raw_hash_set<Policy, Params2...>::allocator_type>>>
  void merge(raw_hash_set<Policy, Params2...>&& src) {  // NOLINT
    merge(src);
  }

  node_type extract(const_iterator position) {
    AssertNotDebugCapacity();
    position.inner_.assert_is_full("extract()");
    allocator_type alloc(char_alloc_ref());
    auto node = CommonAccess::Transfer<node_type>(alloc, position.slot());
    erase_meta_only<SooEnabled(), sizeof(slot_type), kIsDefaultAlloc>(
        position.inner_);
    return node;
  }

  template <class K = key_type,
            std::enable_if_t<!std::is_same_v<K, iterator>, int> = 0>
  node_type extract(const_key_arg<K> key) {
    auto it = find(key);
    return it.unchecked_is_end() ? node_type() : extract(const_iterator{it});
  }

  void swap(raw_hash_set& that) noexcept(
      AllocTraits::is_always_equal::value &&
      std::is_nothrow_swappable_v<hasher> &&
      std::is_nothrow_swappable_v<key_equal>) {
    AssertNotDebugCapacity();
    that.AssertNotDebugCapacity();
    using std::swap;
    swap_common(that);
    swap(hash_ref(), that.hash_ref());
    swap(eq_ref(), that.eq_ref());
    if constexpr (AllocTraits::propagate_on_container_swap::value) {
      swap(char_alloc_ref(), that.char_alloc_ref());
    } else {
      assert(char_alloc_ref() == that.char_alloc_ref() &&
             "It's UB to call swap with unequal non-propagating allocators.");
    }
  }

  void rehash(size_t n) {
    Rehash(common(), GetPolicyFunctions(), (std::min)(n, MaxValidCapacity()));
  }

  void reserve(size_t n) {
    if (ABSL_PREDICT_TRUE(n > DefaultCapacity())) {
      ReserveTableToFitNewSize(common(), GetPolicyFunctions(), n);
    }
  }

  // Customization point for `gtl::ReclaimExcessCapacity`. Do not call this
  // function directly; call `gtl::ReclaimExcessCapacity(container)` instead.
  friend void GtlReclaimExcessCapacity(raw_hash_set& container) {
    ReclaimExcessCapacityImpl(container.common(),
                              container.GetPolicyFunctions());
  }

  // Extension API: support for heterogeneous keys.
  //
  //   std::unordered_set<std::string> s;
  //   // Turns "abc" into std::string.
  //   s.count("abc");
  //
  //   ch_set<std::string> s;
  //   // Uses "abc" directly without copying it into std::string.
  //   s.count("abc");
  template <class K = key_type>
  size_t count(const_key_arg<K> key) const {
    return contains(key) ? 1 : 0;
  }

  // Issues CPU prefetch instructions for the memory needed to find or insert
  // a key.  Like all lookup functions, this support heterogeneous keys.
  //
  // NOTE: This is a very low level operation and should not be used without
  // specific benchmarks indicating its importance.
  template <class K = key_type>
  void prefetch([[maybe_unused]] const_key_arg<K> key) const {
    if (is_small()) return;
    // Avoid probing if we won't be able to prefetch the addresses received.
#ifdef ABSL_HAVE_PREFETCH
    prefetch_heap_block();
    auto seq = probe(common(), hash_of(key));
    PrefetchToLocalCache(control() + seq.offset());
    PrefetchToLocalCache(slot_array(capacity()) + seq.offset());
#endif  // ABSL_HAVE_PREFETCH
  }

  template <class K = key_type>
  ABSL_DEPRECATE_AND_INLINE()
  iterator find(const_key_arg<K> key, size_t) ABSL_ATTRIBUTE_LIFETIME_BOUND {
    return find(key);
  }
  // The API of find() has one extension: the type of the key argument doesn't
  // have to be key_type. This is so called heterogeneous key support.
  template <class K = key_type>
  iterator find(const_key_arg<K> key) ABSL_ATTRIBUTE_LIFETIME_BOUND {
    AssertOnFind<KeyParam<const_key_arg<K>>>(key);
    if (is_small()) return find_small<KeyParam<const_key_arg<K>>>(key);
    return find_large<FindLargeKey<const_key_arg<K>>>(key);
  }

  template <class K = key_type>
  ABSL_DEPRECATE_AND_INLINE()
  const_iterator
      find(const_key_arg<K> key, size_t) const ABSL_ATTRIBUTE_LIFETIME_BOUND {
    return find(key);
  }
  template <class K = key_type>
  const_iterator find(const_key_arg<K> key) const
      ABSL_ATTRIBUTE_LIFETIME_BOUND {
    return const_cast<raw_hash_set*>(this)->find(key);
  }

  template <class K = key_type>
  bool contains(const_key_arg<K> key) const {
    return !find(key).unchecked_is_end();
  }

  template <class K = key_type>
  std::pair<iterator, iterator> equal_range(const_key_arg<K> key)
      ABSL_ATTRIBUTE_LIFETIME_BOUND {
    auto it = find(key);
    if (!it.unchecked_is_end()) return {it, std::next(it)};
    return {it, it};
  }
  template <class K = key_type>
  std::pair<const_iterator, const_iterator> equal_range(
      const_key_arg<K> key) const ABSL_ATTRIBUTE_LIFETIME_BOUND {
    return const_cast<raw_hash_set*>(this)->equal_range(key);
  }

  hasher hash_function() const { return hash_ref(); }
  key_equal key_eq() const { return eq_ref(); }
  allocator_type get_allocator() const {
    return allocator_type(char_alloc_ref());
  }

  friend bool operator==(const raw_hash_set& a, const raw_hash_set& b) {
    if (a.size() != b.size()) return false;
    const bool a_is_larger = a.capacity() > b.capacity();
    const raw_hash_set* outer = a_is_larger ? &b : &a;
    const raw_hash_set* inner = a_is_larger ? &a : &b;
    for (const value_type& elem : *outer) {
      auto it = PolicyTraits::apply(FindElement{*inner}, elem);
      if (unchecked_is_end(it)) return false;
      // Note: we used key_equal to check for key equality in FindElement, but
      // we may need to do an additional comparison using
      // value_type::operator==. E.g. the keys could be equal and the
      // mapped_types could be unequal in a map or even in a set, key_equal
      // could ignore some fields that aren't ignored by operator==.
      static constexpr bool kKeyEqIsValueEq =
          std::is_same_v<key_type, value_type> &&
          !HasAbslContainerEq<key_type>::value &&
          std::is_same_v<key_equal, hash_default_eq<key_type>>;
      if (!kKeyEqIsValueEq && !(unchecked_deref(it) == elem)) return false;
    }
    return true;
  }

  friend bool operator!=(const raw_hash_set& a, const raw_hash_set& b) {
    return !(a == b);
  }

  template <typename H>
  friend std::enable_if_t<H::template is_hashable<value_type>::value, H>
  AbslHashValue(H h, const raw_hash_set& s) {
    return H::combine(H::combine_unordered(std::move(h), s.begin(), s.end()),
                      hash_internal::WeaklyMixedInteger{s.size()});
  }

  friend void swap(raw_hash_set& a,
                   raw_hash_set& b) noexcept(noexcept(a.swap(b))) {
    a.swap(b);
  }

 private:
  template <class Container, typename Enabler>
  friend struct absl::container_internal::hashtable_debug_internal::
      HashtableDebugAccess;

  friend struct absl::container_internal::HashtableFreeFunctionsAccess;
  friend DtorPolicy;
  friend AllocPolicy;

  struct FindElement {
    template <class K, class... Args>
    const_iterator operator()(const K& key, Args&&...) const {
      return s.find(key);
    }
    const raw_hash_set& s;
  };

  struct EmplaceDecomposable {
    template <class K, class... Args>
    std::pair<iterator, bool> operator()(const K& key, Args&&... args) const {
      using Param = KeyParam<std::conditional_t<
          std::is_convertible_v<const K&, KeyParam<const_key_arg<K>>>,
          // Convert once when implicitly convertible.
          const_key_arg<K>,
          // Otherwise pass through as is, since it cannot convert implicitly.
          K>>;
      auto res = s.find_or_prepare_insert<Param>(static_cast<Param>(key));
      if (res.second) {
        s.emplace_at(res.first, std::forward<Args>(args)...);
      }
      return {s.non_iterable_iterator_at_slot(res.first), res.second};
    }
    raw_hash_set& s;
  };

  template <bool do_destroy>
  struct InsertSlot {
    template <class K, class... Args>
    std::pair<iterator, bool> operator()(const K& key, Args&&...) && {
      auto res = s.find_or_prepare_insert<KeyParam<K>>(key);
      if (res.second) {
        s.transfer(res.first, &slot);
      } else if (do_destroy) {
        s.destroy(&slot);
      }
      return {s.non_iterable_iterator_at_slot(res.first), res.second};
    }
    raw_hash_set& s;
    // Constructed slot. Either moved into place or destroyed.
    slot_type&& slot;
  };

  template <typename... Args>
  void construct(slot_type* __restrict slot, Args&&... args) {
    ReentranceGuard guard(common());
    allocator_type alloc(char_alloc_ref());
    PolicyTraits::construct(&alloc, slot, std::forward<Args>(args)...);
  }
  void destroy(slot_type* __restrict slot) {
    ReentranceGuard guard(common());
    allocator_type alloc(char_alloc_ref());
    PolicyTraits::destroy(&alloc, slot);
  }
  void transfer(slot_type* __restrict to, slot_type* __restrict from) {
    ReentranceGuard guard(common());
    allocator_type alloc(char_alloc_ref());
    PolicyTraits::transfer(&alloc, to, from);
  }

  // TODO(b/289225379): consider having a helper class that has the impls for
  // SOO functionality.
  template <class K>
  ABSL_ATTRIBUTE_ALWAYS_INLINE iterator
  find_small(absl::type_identity_t<K> key) {
    static_assert(std::is_same_v<K, KeyParam<K>>);
    return empty_when_small() || !equal_to<K>(key, single_slot())
               ? end()
               : single_iterator();
  }

  template <class K>
  iterator find_large(absl::type_identity_t<K> key) {
    static_assert(std::is_same_v<K, FindLargeKey<K>>);
    return iterator(
        raw_hash_set_base::find_large<K, sizeof(slot_type), kIsDefaultAlloc,
                                      hasher, HasherOffset(), key_equal,
                                      EqOffset(),
                                      typename PolicyTraits::SlotEq>(key));
  }

  // Returns true if the table needs to be sampled. This keeps track of whether
  // sampling has already been evaluated and ensures that it can only return
  // true on its first evaluation. All subsequent calls will return false.
  //
  // This should be called on insertion into an empty SOO table and in copy
  // construction when the size can fit in SOO capacity.
  bool should_sample_soo() {
    ABSL_SWISSTABLE_ASSERT(is_soo());
    if constexpr (!HashtablezForTableEnabled()) {
      return false;
    }
    if (common().soo_has_tried_sampling()) {
      // Already evaluated sampling on this SOO table; do not re-evaluate
      // sampling each time it transitions from empty to full SOO state.
      return false;
    }
    // TODO: b/396049910 -- consider managing this flag on the 1->0 size
    // transition of SOO tables rather than the 0->1 transition.
    common().set_soo_has_tried_sampling();
    return ABSL_PREDICT_FALSE(ShouldSampleNextTable());
  }

  void clear_backing_array(bool reuse) {
    ABSL_SWISSTABLE_ASSERT(capacity() > kMaxSmallCapacity);
    ClearBackingArray(common(), GetAllocPolicy(), reuse);
  }

  void destroy_slots() {
    ABSL_SWISSTABLE_ASSERT(!is_small());
    if (PolicyTraits::template destroy_is_trivial<Alloc>()) return;
    DestroySlots(common(), sizeof(slot_type), get_destroy_slot_fn());
  }

  void destructor_impl() {
    if (SwisstableGenerationsEnabled() &&
        maybe_invalid_capacity().IsMovedFrom()) {
      return;
    }
    constexpr bool kIsStandardBackingArrayAlignment =
        kIsDefaultAlloc && BackingArrayAlignment(alignof(slot_type)) ==
                               kStandardBackingArrayAlignment;
    if constexpr (SooEnabled()) {
      if (is_small() && (PolicyTraits::template destroy_is_trivial<Alloc>() ||
                         empty_when_small())) {
        return;
      }
    } else {
      if (capacity() == 0) return;
    }
    if constexpr (std::is_empty_v<Alloc>) {
      if constexpr (kIsStandardBackingArrayAlignment) {
        Destruct<SooEnabled()>(common(), GetDtorPolicy());
      } else {
        Destruct<SooEnabled()>(common(), GetDtorPolicy(),
                               get_dealloc_backing_array_fn());
      }
    } else {
      Destruct<SooEnabled()>(common(), GetDtorPolicy(),
                             get_dealloc_backing_array_fn(), &char_alloc_ref());
    }
  }

  template <class K>
  ABSL_ATTRIBUTE_ALWAYS_INLINE bool equal_to(absl::type_identity_t<K> key,
                                             slot_type* slot) const {
    static_assert(std::is_same_v<K, KeyParam<K>>);
    return PolicyTraits::apply(
        EqualElement<absl::remove_cvref_t<K>, key_equal>{key, eq_ref()},
        PolicyTraits::element(slot));
  }
  template <class K>
  ABSL_ATTRIBUTE_ALWAYS_INLINE size_t hash_of(const K& key) const {
    return raw_hash_set_base::hash_of<key_type, hasher, HasherOffset()>(key);
  }
  ABSL_ATTRIBUTE_ALWAYS_INLINE size_t hash_of(slot_type* slot,
                                              size_t seed) const {
    return PolicyTraits::apply(
        HashElement<hasher, kIsAbslHash, kSeedShift>{hash_ref(), seed},
        PolicyTraits::element(slot));
  }

  // Casting directly from e.g. char* to slot_type* can cause compilation errors
  // on objective-C. This function converts to void* first, avoiding the issue.
  ABSL_ATTRIBUTE_ALWAYS_INLINE static slot_type* to_slot(void* buf) {
    return static_cast<slot_type*>(buf);
  }

  // Requires that lhs does not have a full SOO slot.
  static void move_common(bool rhs_is_full_soo, CharAlloc& rhs_alloc,
                          CommonFields& lhs, CommonFields&& rhs) {
    if (PolicyTraits::transfer_uses_memcpy() || !rhs_is_full_soo) {
      lhs = std::move(rhs);
    } else if constexpr (!PolicyTraits::transfer_uses_memcpy()) {
      lhs.move_non_heap_or_soo_fields(rhs);
      ReentranceGuard lhs_guard(lhs);
      ReentranceGuard rhs_guard(rhs);
      PolicyTraits::transfer(&rhs_alloc, to_slot(lhs.soo_data()),
                             to_slot(rhs.soo_data()));
    }
  }

  // Swaps common fields making sure to avoid memcpy'ing a full SOO slot if we
  // aren't allowed to do so.
  void swap_common(raw_hash_set& that) {
    using std::swap;
    if constexpr (!SooEnabled() || PolicyTraits::transfer_uses_memcpy()) {
      swap(common(), that.common());
    } else {
      if (ABSL_PREDICT_FALSE(this == &that)) return;
      CommonFields tmp = CommonFields(uninitialized_tag_t{});
      const bool that_is_full_soo = that.is_full_soo();
      move_common(that_is_full_soo, that.char_alloc_ref(), tmp,
                  std::move(that.common()));
      move_common(is_full_soo(), char_alloc_ref(), that.common(),
                  std::move(common()));
      move_common(that_is_full_soo, that.char_alloc_ref(), common(),
                  std::move(tmp));
    }
  }

  // We only enable moved-from validation when generations are enabled (rather
  // than using NDEBUG) to avoid issues in which NDEBUG is enabled in some
  // translation units but not in others. Guarding here also avoids referencing
  // `GetPolicyFunctions()` when generations are disabled.
  void annotate_for_bug_detection_on_move(raw_hash_set& that) {
    if constexpr (SwisstableGenerationsEnabled()) {
      common().annotate_for_bug_detection_on_move(that.common(),
                                                  GetPolicyFunctions());
    }
  }

  template <bool propagate_alloc>
  raw_hash_set& assign_impl(raw_hash_set&& that) {
    // We don't bother checking for this/that aliasing unless move_common()
    // could transfer the inline SOO slot that destructor_impl() just destroyed.
    // Otherwise, we just need to avoid breaking the invariants in that case.
    destructor_impl();
    bool that_is_full_soo = that.is_full_soo();
    if constexpr (SooEnabled() && !PolicyTraits::transfer_uses_memcpy()) {
      that_is_full_soo = that_is_full_soo && ABSL_PREDICT_TRUE(this != &that);
    }
    move_common(that_is_full_soo, that.char_alloc_ref(), common(),
                std::move(that.common()));
    hash_ref() = that.hash_ref();
    eq_ref() = that.eq_ref();
    if constexpr (propagate_alloc) {
      char_alloc_ref() = that.char_alloc_ref();
    }
    that.common() = CommonFields::CreateDefault<SooEnabled()>();
    annotate_for_bug_detection_on_move(that);
    return *this;
  }

  raw_hash_set& move_elements_allocs_unequal(raw_hash_set&& that) {
    const size_t size = that.size();
    if (size == 0) return *this;
    reserve(size);
    for (iterator it = that.begin(); !it.unchecked_is_end(); ++it) {
      insert(std::move(PolicyTraits::element(it.slot())));
      that.destroy(it.slot());
    }
    if (!that.is_soo()) {
      UnregisterAndDeallocBackingArray(that.common(), that.GetDtorPolicy(),
                                       that.get_dealloc_backing_array_fn(),
                                       &that.char_alloc_ref());
    }
    that.common() = CommonFields::CreateDefault<SooEnabled()>();
    annotate_for_bug_detection_on_move(that);
    return *this;
  }

  raw_hash_set& move_assign(raw_hash_set&& that) {
    if constexpr (AllocTraits::propagate_on_container_move_assignment::value) {
      return assign_impl<true>(std::move(that));
    } else {
      if (char_alloc_ref() == that.char_alloc_ref()) {
        return assign_impl<false>(std::move(that));
      }
      // Aliasing can't happen here because allocs would compare equal above.
      assert(this != &that);
      destructor_impl();
      // destructor_impl() leaves common() pointing at the freed backing array
      // (or at the stale small-table state), so reset it to the default state
      // before re-inserting elements.
      common() = CommonFields::CreateDefault<SooEnabled()>();
      // We can't take over that's memory so we need to move each element.
      // While moving elements, this should have that's hash/eq so copy hash/eq
      // before moving elements.
      hash_ref() = that.hash_ref();
      eq_ref() = that.eq_ref();
      return move_elements_allocs_unequal(std::move(that));
    }
  }

  template <class K>
  ABSL_ATTRIBUTE_ALWAYS_INLINE std::pair<slot_type*, bool>
  find_or_prepare_insert_soo(absl::type_identity_t<K> key) {
    static_assert(std::is_same_v<K, KeyParam<K>>);
    bool force_sampling;
    slot_type* slot = single_slot();
    if (empty_when_small()) {
      if (!should_sample_soo()) {
        common().set_full_soo();
        return {slot, true};
      }
      force_sampling = true;
    } else if (equal_to<K>(key, slot)) {
      return {slot, false};
    } else {
      force_sampling = false;
    }
    constexpr bool kUseMemcpy =
        PolicyTraits::transfer_uses_memcpy() && SooEnabled();
    using Hasher = HashKeyFor<K>;
    Hasher hash_key{hash_ref(), key};
    slot = to_slot(
        GrowSooTableToNextCapacityAndPrepareInsert<
            kUseMemcpy ? OptimalMemcpySizeForSooSlotTransfer(sizeof(slot_type))
                       : 0,
            kUseMemcpy>(common(), GetPolicyFunctions(), hash_key.data(),
                        Hasher::get_hash_fn(), force_sampling));
    return {slot, true};
  }

  template <class K>
  ABSL_ATTRIBUTE_ALWAYS_INLINE std::pair<slot_type*, bool>
  find_or_prepare_insert_small(absl::type_identity_t<K> key) {
    static_assert(std::is_same_v<K, KeyParam<K>>);
    if constexpr (SooEnabled()) {
      return find_or_prepare_insert_soo<K>(key);
    } else {
      if (!empty_when_small()) {
        if (equal_to<K>(key, single_slot())) {
          return {single_slot(), false};
        }
      }
      using Hasher = HashKeyFor<K>;
      Hasher hash_key{hash_ref(), key};
      return {to_slot(PrepareInsertSmallNonSoo(common(), GetPolicyFunctions(),
                                               hash_key.data(),
                                               Hasher::get_hash_fn())),
              true};
    }
  }

  template <class K>
  std::pair<slot_type*, bool> find_or_prepare_insert_large(
      absl::type_identity_t<K> key) {
    static_assert(std::is_same_v<K, FindLargeKey<K>>);
    auto [slot, inserted] = raw_hash_set_base::find_or_prepare_insert_large<
        K, sizeof(slot_type), kIsDefaultAlloc, hasher, HasherOffset(),
        key_equal, EqOffset(), typename PolicyTraits::SlotEq>(
        GetPolicyFunctions(), key);
    return {to_slot(slot), inserted};
  }

  template <class InputIt>
  void insert_range(InputIt first, InputIt last) {
    for (; first != last; ++first) emplace(*first);
  }

 protected:
  template <class K>
  using KeyParam = type_traits_internal::AddConstRefIfExpensiveToCopy<
      absl::remove_cvref_t<K>>;

  // Asserts for correctness that we run on find/find_or_prepare_insert.
  template <class K>
  void AssertOnFind([[maybe_unused]] absl::type_identity_t<K> key) {
    static_assert(std::is_same_v<K, KeyParam<K>>);
    AssertHashEqConsistent<K>(key);
    AssertNotDebugCapacity();
  }

  template <class K>
  static bool equal_to_key_fn(void* set, const void* key, void* slot) {
    static_assert(std::is_same_v<K, KeyParam<K>>);
    return static_cast<const raw_hash_set*>(set)->equal_to<K>(
        *static_cast<const absl::remove_cvref_t<K>*>(key), to_slot(slot));
  }

  // Asserts that hash and equal functors provided by the user are consistent,
  // meaning that `eq(k1, k2)` implies `hash(k1)==hash(k2)`.
  template <class K>
  void AssertHashEqConsistent(absl::type_identity_t<K> key) {
    static_assert(std::is_same_v<K, KeyParam<K>>);
    // If the hash/eq functors are known to be consistent, then skip
    // validation. This improves debug performance, but also is important for
    // correctness of the *ConversionCount tests, which fail if we call hash/eq
    // on the lookup keys extra times (which triggers additional conversions).
    constexpr bool kIsStringAbslHashEq =
        std::is_same_v<hasher, absl::container_internal::StringHash> &&
        std::is_same_v<key_equal, absl::container_internal::StringEq>;
    constexpr bool kIsScalarAbslHashEq =
        std::is_scalar_v<key_type> &&
        std::is_same_v<hasher, typename HashEq<key_type>::Hash> &&
        std::is_same_v<key_equal, typename HashEq<key_type>::Eq>;
    if constexpr (kIsDebug && !kIsStringAbslHashEq && !kIsScalarAbslHashEq) {
      if (empty()) return;
      AssertHashEqConsistentImpl(common(), &hash_ref(), get_hash_slot_fn(),
                                 sizeof(slot_type), SooEnabled(), hash_of(key),
                                 &key, &equal_to_key_fn<K>);
    }
  }

  // Attempts to find `key` in the table; if it isn't found, returns an iterator
  // where the value can be inserted into, with the control byte already set to
  // `key`'s H2. Returns a bool indicating whether an insertion can take place.
  template <class K>
  std::pair<slot_type*, bool> find_or_prepare_insert(
      absl::type_identity_t<K> key) {
    static_assert(std::is_same_v<K, KeyParam<K>>);
    AssertOnFind<K>(key);
    if (is_small()) return find_or_prepare_insert_small<K>(key);
    auto res = find_or_prepare_insert_large<FindLargeKey<K>>(key);
    ABSL_ASSUME(res.first != nullptr);
    return res;
  }

  // Constructs the value in the space pointed by the iterator. This only works
  // after an unsuccessful find_or_prepare_insert() and before any other
  // modifications happen in the raw_hash_set.
  //
  // PRECONDITION: iter was returned from find_or_prepare_insert(k), where k is
  // the key decomposed from `forward<Args>(args)...`, and the bool returned by
  // find_or_prepare_insert(k) was true.
  // POSTCONDITION: *m.iterator_at(i) == value_type(forward<Args>(args)...).
  template <class... Args>
  void emplace_at(slot_type* slot, Args&&... args) {
    construct(slot, std::forward<Args>(args)...);

    // When is_small, find calls find_small and if size is 0, then it will
    // return an end iterator. This can happen in the raw_hash_set copy ctor.
    assert((is_small() ||
            PolicyTraits::apply(FindElement{*this}, PolicyTraits::element(slot))
                    .slot() == slot) &&
           "constructed value does not match the lookup key");
  }

  // Special iterator that can be returned by insert/emplace functions.
  // It is non-iterable, meaning that std::next(it) always points to end().
  iterator non_iterable_iterator_at_slot(slot_type* slot)
      ABSL_ATTRIBUTE_LIFETIME_BOUND {
    if constexpr (!SooEnabled() && kIsDefaultAlloc) {
      // Assume that `slot` doesn't alias `this`. Example benefit: when a caller
      // mutates an element via an iterator/reference returned by insert() or
      // operator[], the compiler can prove that the store to the slot does not
      // clobber CommonFields metadata (size, capacity, etc.) for subsequent
      // operations on the same container.
      // Example of benefitting user code:
      //   m[k1] = v;
      //   m[k2] = v;
      // With this assumption, when the first lookup hits, the second lookup
      // avoids reloading capacity after storing to `m[k1]`.
      ABSL_SWISSTABLE_ASSUME_SEPARATE_STORAGE(slot, this);
    }
    return {InsertIteratorControl(), slot, common().generation_ptr()};
  }

  // For use in raw_hash_map and friend functions.
  ABSL_ATTRIBUTE_ALWAYS_INLINE static decltype(auto) unchecked_deref(
      iterator it) {
    return it.unchecked_deref();
  }
  ABSL_ATTRIBUTE_ALWAYS_INLINE static const_reference unchecked_deref(
      const_iterator it) {
    return it.unchecked_deref();
  }
  template <class Iter>
  ABSL_ATTRIBUTE_ALWAYS_INLINE static bool unchecked_is_end(const Iter& it) {
    return it.unchecked_is_end();
  }

 private:
  friend struct RawHashSetTestOnlyAccess;

  // For string-like keys, we convert to string_view when calling find*_large()
  // operations to (a) avoid repeatedly (i) branching on SSO or (ii) calling
  // strlen(), (b) share code between the string-like types. For pointer keys,
  // we similarly convert to `const T*` to share code between `T*`, `const T*`,
  // and derived-pointer lookups. Note that we avoid passing FindLargeKey to
  // find*_small() to avoid unnecessarily constructing string_view for small
  // empty tables. Note: we use type_identity_t and static_asserts to ensure
  // that the key type in find*_large is FindLargeKey. (type_identity_t ensures
  // that the template argument is not deduced and must be specified
  // explicitly.)
  template <class K, class RemoveCvrefK = absl::remove_cvref_t<K>,
            bool IsStringHashEqAndConvertibleToStringView =
                std::is_same_v<hasher, absl::container_internal::StringHash> &&
                std::is_same_v<key_equal, absl::container_internal::StringEq> &&
                std::is_convertible_v<const RemoveCvrefK&, std::string_view>,
            class Ptr = std::remove_pointer_t<key_type>*,
            class ConstPtr = const std::remove_pointer_t<key_type>*,
            bool IsPointerHashEqAndConvertibleToPtr =
                std::is_pointer_v<key_type> &&
                std::is_same_v<hasher, typename HashEq<Ptr>::Hash> &&
                std::is_same_v<key_equal, typename HashEq<Ptr>::Eq> &&
                std::is_convertible_v<const RemoveCvrefK&, ConstPtr>>
  using FindLargeKey = KeyParam<std::conditional_t<
      IsStringHashEqAndConvertibleToStringView, std::string_view,
      std::conditional_t<IsPointerHashEqAndConvertibleToPtr, ConstPtr,
                         RemoveCvrefK>>>;

  bool is_soo() const { return raw_hash_set_base::is_soo<SooEnabled()>(); }
  bool is_full_soo() const {
    return raw_hash_set_base::is_full_soo<SooEnabled()>();
  }
  void prefetch_heap_block() const {
    raw_hash_set_base::prefetch_heap_block<kIsDefaultAlloc>();
  }

  ctrl_t* control() const {
    ABSL_SWISSTABLE_ASSERT(!is_soo());
    return raw_hash_set_base::control<kIsDefaultAlloc>();
  }
  ABSL_ATTRIBUTE_ALWAYS_INLINE slot_type* slot_array(size_t capacity) const {
    return to_slot(raw_hash_set_base::slot_array<kIsDefaultAlloc>(capacity));
  }
  slot_type* soo_slot() {
    ABSL_SWISSTABLE_ASSERT(is_soo());
    ABSL_SWISSTABLE_IGNORE_UNINITIALIZED_RETURN(
        static_cast<slot_type*>(common().soo_data()));
  }
  slot_type* single_slot() {
    return to_slot(
        raw_hash_set_base::single_slot<SooEnabled(), kIsDefaultAlloc>());
  }
  const slot_type* single_slot() const {
    return const_cast<raw_hash_set*>(this)->single_slot();
  }
  iterator single_iterator() {
    return {SooControl(), single_slot(), common().generation_ptr()};
  }
  const_iterator single_iterator() const {
    return const_cast<raw_hash_set*>(this)->single_iterator();
  }

  hasher& hash_ref() { return hash_; }
  const hasher& hash_ref() const { return hash_; }
  key_equal& eq_ref() { return eq_; }
  const key_equal& eq_ref() const { return eq_; }
  CharAlloc& char_alloc_ref() { return alloc_; }
  const CharAlloc& char_alloc_ref() const { return alloc_; }

  // Offsets of `hash_` and `alloc_` relative to `common_`. They are stored in
  // `PolicyFunctions` so that type erased functions can access the hasher and
  // the allocator given only a `CommonFields&`.
  // `offsetof` on a non-standard-layout type (e.g. when `hasher` is
  // not standard-layout) is conditionally-supported, but all the compilers we
  // care about support it for direct non-static data members. Hence, we
  // suppress the corresponding warning.
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
#endif
  static constexpr size_t HasherOffset() {
    static_assert(offsetof(raw_hash_set, common_) == 0);
    return offsetof(raw_hash_set, hash_) - offsetof(raw_hash_set, common_);
  }
  static constexpr size_t EqOffset() {
    static_assert(offsetof(raw_hash_set, common_) == 0);
    return offsetof(raw_hash_set, eq_) - offsetof(raw_hash_set, common_);
  }
  static constexpr size_t AllocOffset() {
    static_assert(offsetof(raw_hash_set, common_) == 0);
    return offsetof(raw_hash_set, alloc_) - offsetof(raw_hash_set, common_);
  }
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

  static constexpr HashSlotFn get_hash_slot_fn() {
    return PolicyTraits::template get_hash_slot_fn<hasher, kIsAbslHash,
                                                   kSeedShift>();
  }

  static void transfer_n_slots_fn(void* set, void* __restrict dst,
                                  void* __restrict src, size_t count) {
    auto* src_slot = to_slot(src);
    auto* dst_slot = to_slot(dst);

    auto* h = static_cast<raw_hash_set*>(set);
    for (; count > 0; --count, ++src_slot, ++dst_slot) {
      h->transfer(dst_slot, src_slot);
    }
  }

  // `if constexpr` avoids instantiating the unused function.
  static constexpr TransferNFn get_transfer_n_slots_fn() {
    if constexpr (PolicyTraits::transfer_uses_memcpy()) {
      return nullptr;
    } else {
      return &raw_hash_set::transfer_n_slots_fn;
    }
  }

  static void copy_slot_fn(void* set, void* dst, const void* src) {
    // TODO(b/413598253): type erase for trivially copyable types via
    // PolicyTraits.
    static_cast<raw_hash_set*>(set)->construct(
        to_slot(dst),
        PolicyTraits::element(static_cast<slot_type*>(const_cast<void*>(src))));
  }

  static void destroy_slot_fn_impl(void* set, void* __restrict slot) {
    auto* h = static_cast<raw_hash_set*>(set);
    h->destroy(to_slot(slot));
  }
  static constexpr DestroySlotFn get_destroy_slot_fn() {
    if constexpr (PolicyTraits::template destroy_is_trivial<Alloc>()) {
      return nullptr;
    } else {
      return &raw_hash_set::destroy_slot_fn_impl;
    }
  }

  static constexpr DeallocBackingArrayFn get_dealloc_backing_array_fn() {
    return &DeallocateBackingArray<BackingArrayAlignment(alignof(slot_type)),
                                   CharAlloc>;
  }

  static const DtorPolicy& GetDtorPolicy() {
    static_assert(sizeof(slot_type) <= (std::numeric_limits<uint32_t>::max)(),
                  "Slot size is too large. Use std::unique_ptr for value type "
                  "or use absl::node_hash_{map,set}.");
    static_assert(alignof(slot_type) <=
                  size_t{(std::numeric_limits<uint16_t>::max)()});
    if constexpr (PolicyTraits::template destroy_is_trivial<Alloc>()) {
      return DtorPolicy::GetTrivialDestructRef<
          static_cast<uint32_t>(sizeof(slot_type)),
          static_cast<uint16_t>(alignof(slot_type))>();
    } else {
      return DtorPolicy::GetRef<raw_hash_set>();
    }
  }

  static constexpr bool HasSharedAllocPolicy() {
    return BackingArrayAlignment(alignof(slot_type)) ==
               kStandardBackingArrayAlignment &&
           kIsDefaultAlloc;
  }

  static constexpr const AllocPolicy& GetAllocPolicy() {
    static_assert(sizeof(slot_type) <= (std::numeric_limits<uint32_t>::max)(),
                  "Slot size is too large. Use std::unique_ptr for value type "
                  "or use absl::node_hash_{map,set}.");
    static_assert(sizeof(key_type) <= (std::numeric_limits<uint32_t>::max)(),
                  "Key size is too large.");
    static_assert(sizeof(value_type) <= (std::numeric_limits<uint32_t>::max)(),
                  "Value size is too large. Use std::unique_ptr for value type "
                  "or use absl::node_hash_map.");
    static_assert(alignof(slot_type) <=
                  size_t{(std::numeric_limits<uint16_t>::max)()});
    static_assert(AllocOffset() <=
                  size_t{(std::numeric_limits<uint32_t>::max)()});
    if constexpr (HasSharedAllocPolicy()) {
      return AllocPolicy::GetNormalRef<
          static_cast<uint32_t>(sizeof(slot_type)),
          static_cast<uint16_t>(alignof(slot_type)),
          static_cast<uint32_t>(sizeof(key_type)),
          static_cast<uint32_t>(sizeof(value_type))>();
    } else {
      return AllocPolicy::GetRef<raw_hash_set>();
    }
  }

  // `Traits` for `TransferUnprobedElementsToNextCapacity` for slots that are
  // not trivially relocatable.
  struct TransferTraits {
    static constexpr size_t kSlotSize = sizeof(slot_type);
    static size_t HashSlot(CommonFields& common, void* slot, size_t seed) {
      return reinterpret_cast<raw_hash_set&>(common).hash_of(to_slot(slot),
                                                             seed);
    }
    static void TransferSlot(CommonFields& common, void* dst_slot,
                             void* src_slot) {
      reinterpret_cast<raw_hash_set&>(common).transfer(to_slot(dst_slot),
                                                       to_slot(src_slot));
    }
  };

  static const PolicyFunctions& GetPolicyFunctions() {
    static_assert(HasherOffset() <=
                  size_t{(std::numeric_limits<uint32_t>::max)()});
    if constexpr (PolicyTraits::transfer_uses_memcpy() &&
                  HasSharedAllocPolicy()) {
      // All function pointers and `AllocPolicy` are independent of the
      // `raw_hash_set` type, so the instance is shared with other tables with
      // the same slot size, hasher offset, slot hash function and
      // `AllocPolicy`.
      return PolicyFunctions::GetRelocatableRef<
          static_cast<uint32_t>(sizeof(slot_type)),
          static_cast<uint32_t>(HasherOffset()), get_hash_slot_fn(),
          &GetAllocPolicy()>();
    } else {
      using Traits = std::conditional_t<
          PolicyTraits::transfer_uses_memcpy(),
          RelocatableSlotTransferTraits<
              sizeof(slot_type), static_cast<uint32_t>(HasherOffset()),
              get_hash_slot_fn()>,
          TransferTraits>;
      static constexpr PolicyFunctions value = {
          static_cast<uint32_t>(sizeof(slot_type)),
          static_cast<uint32_t>(HasherOffset()),
          get_hash_slot_fn(),
          get_transfer_n_slots_fn(),
          &GetAllocPolicy(),
          &TransferUnprobedElementsToNextCapacity<Traits>};
      return value;
    }
  }

  // `common_` must be the first member: type erased functions cast
  // `CommonFields*` to `raw_hash_set*`.
  CommonFields common_ = CommonFields::CreateDefault<SooEnabled()>();
  // ABSL_ATTRIBUTE_NO_UNIQUE_ADDRESS ensures that sizeof is not affected by any
  // of the fields below if they are empty.
  //
  // Note: these members must not have default member initializers and must be
  // initialized in the constructor mem-initializer lists instead. MSVC
  // miscompiles `[[msvc::no_unique_address]]` members with default member
  // initializers and overwrites bytes of the overlapping `common_`:
  // https://developercommunity.visualstudio.com/t/miscompilation-with-msvcno-unique-address-and-defa/1699750
  ABSL_ATTRIBUTE_NO_UNIQUE_ADDRESS hasher hash_;
  ABSL_ATTRIBUTE_NO_UNIQUE_ADDRESS key_equal eq_;
  ABSL_ATTRIBUTE_NO_UNIQUE_ADDRESS CharAlloc alloc_;
};

// Friend access for free functions in raw_hash_set.h.
struct HashtableFreeFunctionsAccess {
  template <class Predicate, typename Set>
  static typename Set::size_type EraseIf(Predicate& pred, Set* c) {
    if (c->empty()) {
      return 0;
    }
    if (c->is_small()) {
      auto it = c->single_iterator();
      if (!pred(*it)) {
        ABSL_SWISSTABLE_ASSERT(c->size() == 1 &&
                               "hash table was modified unexpectedly");
        return 0;
      }
      c->destroy(it.slot());
      c->template erase_meta_only_small<Set::SooEnabled(),
                                        sizeof(typename Set::slot_type)>();
      return 1;
    }
    [[maybe_unused]] const size_t original_size_for_assert = c->size();
    size_t num_deleted = 0;
    using SlotType = typename Set::slot_type;
    IterateOverFullSlots(
        c->common(), sizeof(SlotType),
        [&](const ctrl_t* ctrl, void* slot_void) {
          auto* slot = static_cast<SlotType*>(slot_void);
          if (pred(Set::PolicyTraits::element(slot))) {
            c->destroy(slot);
            EraseMetaOnlyLarge(c->common(),
                               static_cast<size_t>(ctrl - c->control()),
                               sizeof(*slot));
            ++num_deleted;
          }
        });
    // NOTE: IterateOverFullSlots allow removal of the current element, so we
    // verify the size additionally here.
    ABSL_SWISSTABLE_ASSERT(original_size_for_assert - num_deleted ==
                               c->size() &&
                           "hash table was modified unexpectedly");
    return num_deleted;
  }

  template <class Callback, typename Set>
  static void ForEach(Callback& cb, Set* c) {
    if (c->empty()) {
      return;
    }
    if (c->is_small()) {
      cb(*c->single_iterator());
      return;
    }
    using SlotType = typename Set::slot_type;
    using ElementTypeWithConstness = decltype(*c->begin());
    IterateOverFullSlots(
        c->common(), sizeof(SlotType), [&cb](const ctrl_t*, void* slot) {
          ElementTypeWithConstness& element =
              Set::PolicyTraits::element(static_cast<SlotType*>(slot));
          cb(element);
        });
  }
};

// Erases all elements that satisfy the predicate `pred` from the container `c`.
template <typename P, typename... Params, typename Predicate>
typename raw_hash_set<P, Params...>::size_type EraseIf(
    Predicate& pred, raw_hash_set<P, Params...>* c) {
  return HashtableFreeFunctionsAccess::EraseIf(pred, c);
}

// Calls `cb` for all elements in the container `c`.
template <typename P, typename... Params, typename Callback>
void ForEach(Callback& cb, raw_hash_set<P, Params...>* c) {
  return HashtableFreeFunctionsAccess::ForEach(cb, c);
}
template <typename P, typename... Params, typename Callback>
void ForEach(Callback& cb, const raw_hash_set<P, Params...>* c) {
  return HashtableFreeFunctionsAccess::ForEach(cb, c);
}

namespace hashtable_debug_internal {
template <typename Set>
struct HashtableDebugAccess<Set, std::void_t<typename Set::raw_hash_set>> {
  using Traits = typename Set::PolicyTraits;
  using Slot = typename Traits::slot_type;
  using KeyParam =
      typename Set::raw_hash_set::template KeyParam<typename Set::key_type>;

  constexpr static bool kIsAbslHash = Set::kIsAbslHash;

  static size_t GetNumProbes(const Set& set, KeyParam key) {
    if (set.is_small()) return 0;
    size_t num_probes = 0;
    const size_t hash = set.hash_of(key);
    auto seq = probe(set.common(), hash);
    const h2_t h2 = H2(hash);
    const ctrl_t* ctrl = set.control();
    while (true) {
      container_internal::Group g{ctrl + seq.offset()};
      for (uint32_t i : g.Match(h2)) {
        if (set.template equal_to<KeyParam>(
                key, set.slot_array(set.capacity()) + seq.offset(i)))
          return num_probes;
        ++num_probes;
      }
      if (g.MaskEmpty()) return num_probes;
      seq.next();
      ++num_probes;
    }
  }

  static size_t AllocatedByteSize(const Set& c) {
    size_t capacity = c.capacity();
    if (capacity == 0) return 0;
    size_t m =
        c.is_soo() ? 0 : c.common().alloc_size(sizeof(Slot), alignof(Slot));

    size_t per_slot = Traits::space_used(static_cast<const Slot*>(nullptr));
    if (per_slot != ~size_t{}) {
      m += per_slot * c.size();
    } else {
      for (auto it = c.begin(); !it.unchecked_is_end(); ++it) {
        m += Traits::space_used(it.slot());
      }
    }
    return m;
  }
};

}  // namespace hashtable_debug_internal

// Extern template instantiations reduce binary size and linker input size.
// Function definition is in raw_hash_set.cc.
extern template void* GrowSooTableToNextCapacityAndPrepareInsert<0, false>(
    CommonFields&, const PolicyFunctions&, EncodedHashKey, HashForKeyFn, bool);
extern template void* GrowSooTableToNextCapacityAndPrepareInsert<1, true>(
    CommonFields&, const PolicyFunctions&, EncodedHashKey, HashForKeyFn, bool);
extern template void* GrowSooTableToNextCapacityAndPrepareInsert<4, true>(
    CommonFields&, const PolicyFunctions&, EncodedHashKey, HashForKeyFn, bool);
#if UINTPTR_MAX == UINT64_MAX
extern template void* GrowSooTableToNextCapacityAndPrepareInsert<8, true>(
    CommonFields&, const PolicyFunctions&, EncodedHashKey, HashForKeyFn, bool);
#endif

extern template void
DeallocateBackingArray<kStandardBackingArrayAlignment, std::allocator<char>>(
    void* alloc, void* backing_array, size_t n);

extern template void Clear</*kSooEnabled=*/true>(
    CommonFields& c, const AllocPolicy& policy, DestroySlotFn destroy_slot);
extern template void Clear</*kSooEnabled=*/false>(
    CommonFields& c, const AllocPolicy& policy, DestroySlotFn destroy_slot);

extern template void Destruct</*kSooEnabled=*/true>(
    CommonFields& c, const DtorPolicy& policy, DeallocBackingArrayFn dealloc,
    void* alloc);
extern template void Destruct</*kSooEnabled=*/true>(
    CommonFields& c, const DtorPolicy& policy, DeallocBackingArrayFn dealloc);
extern template void Destruct</*kSooEnabled=*/true>(CommonFields& c,
                                                    const DtorPolicy& policy);
extern template void Destruct</*kSooEnabled=*/false>(
    CommonFields& c, const DtorPolicy& policy, DeallocBackingArrayFn dealloc,
    void* alloc);
extern template void Destruct</*kSooEnabled=*/false>(
    CommonFields& c, const DtorPolicy& policy, DeallocBackingArrayFn dealloc);
extern template void Destruct</*kSooEnabled=*/false>(CommonFields& c,
                                                     const DtorPolicy& policy);

// Extern template for inline function keeps possibility of inlining.
// When compiler decided to not inline, no symbols will be added to the
// corresponding translation unit.
extern template size_t TryFindNewIndexInWindow(size_t new_offset,
                                               size_t old_index,
                                               size_t group_index,
                                               const ctrl_t* new_ctrl,
                                               uint64_t& occupied);
extern template void AssertIsFull(const ctrl_t* const& ctrl, const void* slot,
                                  GenerationType generation,
                                  const GenerationType* generation_ptr,
                                  const char* operation);
extern template void AssertIsValidForComparison(
    const ctrl_t* const& ctrl, const void* slot, GenerationType generation,
    const GenerationType* generation_ptr);
extern template bool AreItersFromSameContainer(const ctrl_t* const& ctrl_a,
                                               const ctrl_t* const& ctrl_b,
                                               const void* slot_a,
                                               const void* slot_b);
extern template void AssertSameContainer(
    const ctrl_t* const& ctrl_a, const ctrl_t* const& ctrl_b,
    const void* slot_a, const void* slot_b,
    const GenerationType* generation_ptr_a,
    const GenerationType* generation_ptr_b);

}  // namespace container_internal
ABSL_NAMESPACE_END
}  // namespace absl

#undef ABSL_SWISSTABLE_ENABLE_GENERATIONS
#undef ABSL_SWISSTABLE_ASSERT
#undef ABSL_SWISSTABLE_ASSUME_SEPARATE_STORAGE

#endif  // ABSL_CONTAINER_INTERNAL_RAW_HASH_SET_H_
