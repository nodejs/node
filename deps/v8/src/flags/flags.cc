// Copyright 2006-2008 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/flags/flags.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cinttypes>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iomanip>
#include <iterator>
#include <limits>
#include <optional>
#include <set>
#include <sstream>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "src/base/hashing.h"
#include "src/base/lazy-instance.h"
#include "src/base/logging.h"
#include "src/base/platform/platform.h"
#include "src/base/unique-array.h"
#include "src/codegen/cpu-features.h"
#include "src/flags/flags-impl.h"
#include "src/logging/tracing-flags.h"
#include "src/tracing/tracing-category-observer.h"
#include "src/utils/allocation.h"
#include "src/utils/memcopy.h"
#include "src/utils/ostreams.h"
#include "src/utils/utils.h"

#if V8_ENABLE_WEBASSEMBLY
#include "src/wasm/wasm-limits.h"
#endif  // V8_ENABLE_WEBASSEMBLY

namespace v8::internal {

// Define {v8_flags}, declared in flags.h.
FlagValues v8_flags PERMISSION_MUTABLE_SECTION;

// {v8_flags} needs to be aligned to a memory page, and the size needs to be a
// multiple of a page size. This is required for memory-protection of the memory
// holding the {v8_flags} struct.
// Both is guaranteed by the {alignas(kMinimumOSPageSize)} annotation on
// {FlagValues}.
static_assert(alignof(FlagValues) == kMinimumOSPageSize);
static_assert(sizeof(FlagValues) % kMinimumOSPageSize == 0);

// Define all of our flags default values.
#define FLAG_MODE_DEFINE_DEFAULTS
#include "src/flags/flag-definitions.h"  // NOLINT(build/include)
#undef FLAG_MODE_DEFINE_DEFAULTS



// Checks if two flag names are equal, allowing for the second name to have a
// suffix starting with a white space character, e.g. "max_opt < 3". This is
// used in flag implications.
bool FlagHelpers::EqualNameWithSuffix(const char* a, const char* b) {
  char ac, bc;
  for (int i = 0; true; ++i) {
    ac = NormalizeChar(a[i]);
    bc = NormalizeChar(b[i]);
    if (ac == '\0') break;
    if (ac != bc) return false;
  }
  return bc == '\0' || std::isspace(bc);
}

std::ostream& operator<<(std::ostream& os, FlagName flag_name) {
  os << (flag_name.negated ? "--no-" : "--");
  for (const char* p = flag_name.name; *p; ++p) {
    os << FlagHelpers::NormalizeChar(*p);
  }
  return os;
}

void Flag::set_string_value(const char* new_value, bool owns_new_value,
                            SetBy set_by) {
  DCHECK_EQ(TYPE_STRING, type_);
  DCHECK_IMPLIES(owns_new_value, new_value != nullptr);
  const char* old_value = string_value();
  DCHECK_IMPLIES(owns_ptr_, old_value != nullptr);
  bool change_flag = old_value
                         ? !new_value || std::strcmp(old_value, new_value) != 0
                         : !!new_value;
  change_flag = CheckFlagChange(set_by, change_flag);
  if (change_flag) {
    DCHECK(!IsReadOnly());
    if (owns_ptr_) DeleteArray(old_value);
    reinterpret_cast<FlagValue<const char*>*>(valptr_)->Overwrite(new_value);
    owns_ptr_ = owns_new_value;
  } else {
    if (owns_new_value) DeleteArray(new_value);
  }
}

FlagProcessingMode FlagList::GetFlagProcessingMode() {
  // The default processing mode is "ignore-contradictions" (mostly for
  // historical reasons). However, certain testing tools like d8 and
  // inspector-test explicitly set it to "abort-on-error".
  if (v8_flags.flag_processing_mode != nullptr) {
    if (strcmp(v8_flags.flag_processing_mode, "exit-on-error") == 0) {
      return FlagProcessingMode::kExitOnError;
    } else if (strcmp(v8_flags.flag_processing_mode, "abort-on-error") == 0) {
      // Legacy behavior: --fuzzing disables flag contradiction checking in the
      // default configuration.
      // TODO(500181840): avoid the need for this workaround by having fuzzers
      // (that pass random flags) explicitly set the flag processing mode.
      if (v8_flags.fuzzing) {
        return FlagProcessingMode::kIgnoreContradictions;
      } else {
        return FlagProcessingMode::kAbortOnError;
      }
    } else if (strcmp(v8_flags.flag_processing_mode, "ignore-contradictions") ==
               0) {
      return FlagProcessingMode::kIgnoreContradictions;
    } else {
      base::FatalNoSecurityImpact(
          "Invalid value for --flag-processing-mode: %s\n",
          v8_flags.flag_processing_mode.value());
    }
  }

  return FlagProcessingMode::kIgnoreContradictions;
}

bool Flag::ShouldCheckFlagContradictions() {
  return FlagList::GetFlagProcessingMode() !=
         FlagProcessingMode::kIgnoreContradictions;
}

namespace {

struct FlagError : public std::ostringstream {
  static constexpr const char kHint[] =
      "If a test variant caused this, it might be necessary to specify "
      "additional contradictory flags in "
      "tools/testrunner/local/variants.py.";
  // MSVC complains about non-returning destructor; disable that.
  MSVC_SUPPRESS_WARNING(4722)
  [[noreturn]] ~FlagError() {
    base::OS::PrintError("Flag processing error: %s.\n", str().c_str());
    base::OS::PrintError("%s\n", kHint);
    base::PrintStackTraceIfAvailable();

    FlagProcessingMode mode = FlagList::GetFlagProcessingMode();
    if (mode == FlagProcessingMode::kExitOnError ||
        base::FatalErrorsWithNoSecurityImpactShouldExit()) {
      base::OS::ExitProcess(-1);
    } else {
      base::OS::Abort();
    }
  }
};

}  // namespace

bool Flag::CheckFlagChange(SetBy new_set_by, bool change_flag,
                           const char* implied_by) {
  CHECK_NE(SetBy::kDefault, new_set_by);
  if (new_set_by == SetBy::kWeakImplication &&
      (set_by_ == SetBy::kImplication || set_by_ == SetBy::kCommandLine)) {
    return false;
  }
  if (ShouldCheckFlagContradictions()) {
    // Readonly flags cannot change value.
    if (change_flag && IsReadOnly()) {
      if (implied_by == nullptr) {
        FlagError{} << "Contradictory value for readonly flag "
                    << FlagName{name()};
      } else {
        DCHECK(IsAnyImplication(new_set_by));
        FlagError{} << "Contradictory value for readonly flag "
                    << FlagName{name()} << " implied by " << implied_by;
      }
    }
    // For bool flags, we only check for a conflict if the value actually
    // changes. So specifying the same flag with the same value multiple times
    // is allowed.
    // For other flags, we disallow specifying them explicitly or in the
    // presence of an implication if the value is not the same.
    // This is to simplify the rules describing conflicts in variants.py: A
    // repeated non-boolean flag is considered an error.
    bool is_bool_flag = type_ == TYPE_MAYBE_BOOL || type_ == TYPE_BOOL;
    bool check_implications = change_flag;
    switch (set_by_) {
      case SetBy::kDefault:
        break;
      case SetBy::kWeakImplication:
        if (new_set_by == SetBy::kWeakImplication && check_implications) {
          FlagError{} << "Contradictory weak flag implications from "
                      << FlagName{implied_by_} << " and "
                      << FlagName{implied_by} << " for flag "
                      << FlagName{name()};
        }
        break;
      case SetBy::kImplication:
        if (new_set_by == SetBy::kImplication && check_implications) {
          FlagError{} << "Contradictory flag implications from "
                      << FlagName{implied_by_} << " and "
                      << FlagName{implied_by} << " for flag "
                      << FlagName{name()};
        }
        break;
      case SetBy::kCommandLine:
        if (new_set_by == SetBy::kImplication && check_implications) {
          if (is_bool_flag) {
            FlagError{} << "Flag " << FlagName{name()} << ": value implied by "
                        << FlagName{implied_by}
                        << " conflicts with explicit specification";
          } else if (FlagHelpers::EqualNameWithSuffix(name(), implied_by)) {
            // Self-implication from DEFINE_{MIN,MAX}_VALUE_IMPLICATION: print
            // the normalized flag name followed by the " < min" / " > max"
            // suffix.
            FlagError{} << "Invalid value for flag: " << FlagName{name()}
                        << (implied_by + strlen(name()));
          } else {
            FlagError{} << "Flag " << FlagName{name()} << " is implied by "
                        << FlagName{implied_by}
                        << " but also specified explicitly";
          }
        } else if (new_set_by == SetBy::kCommandLine && check_implications) {
          if (is_bool_flag) {
            FlagError{} << "Command-line provided flag " << FlagName{name()}
                        << " specified as both true and false";
          } else {
            FlagError{} << "Command-line provided flag " << FlagName{name()}
                        << " specified multiple times";
          }
        }
        break;
    }
  }
  if (change_flag && IsReadOnly()) {
    // Readonly flags must never change value.
    return false;
  }
  set_by_ = new_set_by;
  if (IsAnyImplication(new_set_by)) {
    DCHECK_NOT_NULL(implied_by);
    implied_by_ = implied_by;
#ifdef DEBUG
    implied_by_ptr_ = FindImplicationFlagByName(
        implied_by[0] == '!' ? implied_by + 1 : implied_by);
    // DEFINE_{MIN,MAX}_VALUE_IMPLICATION implies a flag from itself; don't
    // record a self-edge.
    if (implied_by_ptr_ == this) implied_by_ptr_ = nullptr;
#endif
  }
  return change_flag;
}

bool Flag::IsDefault() const {
  switch (type_) {
    case TYPE_BOOL:
      return bool_variable() == bool_default();
    case TYPE_MAYBE_BOOL:
      return maybe_bool_variable().has_value() == false;
    case TYPE_INT:
      return int_variable() == int_default();
    case TYPE_UINT:
      return uint_variable() == uint_default();
    case TYPE_UINT64:
      return uint64_variable() == uint64_default();
    case TYPE_FLOAT:
      return float_variable() == float_default();
    case TYPE_SIZE_T:
      return size_t_variable() == size_t_default();
    case TYPE_STRING: {
      const char* str1 = string_value();
      const char* str2 = string_default();
      if (str2 == nullptr) return str1 == nullptr;
      if (str1 == nullptr) return str2 == nullptr;
      return strcmp(str1, str2) == 0;
    }
  }
  UNREACHABLE();
}

void Flag::ReleaseDynamicAllocations() {
  if (type_ != TYPE_STRING) return;
  if (owns_ptr_) {
    DeleteArray(string_value());
    owns_ptr_ = false;
  }
}

void Flag::Reset() {
  set_by_ = SetBy::kDefault;
  implied_by_ = nullptr;
#ifdef DEBUG
  implied_by_ptr_ = nullptr;
#endif
  if (IsReadOnly()) return;
  switch (type_) {
    case TYPE_BOOL:
      reinterpret_cast<FlagValue<bool>*>(valptr_)->Overwrite(bool_default());
      break;
    case TYPE_MAYBE_BOOL:
      reinterpret_cast<FlagValue<std::optional<bool>>*>(valptr_)->Overwrite(
          std::nullopt);
      break;
    case TYPE_INT:
      reinterpret_cast<FlagValue<int>*>(valptr_)->Overwrite(int_default());
      break;
    case TYPE_UINT:
      reinterpret_cast<FlagValue<unsigned int>*>(valptr_)->Overwrite(
          uint_default());
      break;
    case TYPE_UINT64:
      reinterpret_cast<FlagValue<uint64_t>*>(valptr_)->Overwrite(
          uint64_default());
      break;
    case TYPE_FLOAT:
      reinterpret_cast<FlagValue<double>*>(valptr_)->Overwrite(float_default());
      break;
    case TYPE_SIZE_T:
      reinterpret_cast<FlagValue<size_t>*>(valptr_)->Overwrite(
          size_t_default());
      break;
    case TYPE_STRING:
      ReleaseDynamicAllocations();
      reinterpret_cast<FlagValue<const char*>*>(valptr_)->Overwrite(
          string_default());
      break;
  }
}

Flag flags[] = {
#define FLAG_MODE_META
#include "src/flags/flag-definitions.h"  // NOLINT(build/include)
#undef FLAG_MODE_META
};

constexpr size_t kNumFlags = std::size(flags);

base::Vector<Flag> Flags() { return base::ArrayVector(flags); }

namespace {

// Pack NUL-terminated `name\0comment\0` pairs into `kFlagsStringPool` and use
// offsets into it within `kFlagsMetadata`.
// The string pool is more efficient than raw strings (by avoiding pointers).
// `ComputeFlagsMetadata()` is `consteval`, so raw pointer tables are never
// emitted into the binary.
struct RawFlagMetadata {
  std::string_view name;
  std::string_view primary;
  std::string_view comment;
};

// `comment ? comment : ""` normalizes null descriptions so every entry maps to
// a valid NUL-terminated string in `kFlagsStringPool`.
consteval auto MakeRawFlagsMetadata() {
  return std::to_array<RawFlagMetadata>({
#define FLAG_MODE_APPLY(ctype, nam, primary, cmt)                   \
  [] {                                                              \
    static_assert(#nam[0] != 'n' || #nam[1] != 'o',                 \
                  "Flags must not start with 'no'");                \
    const char* comment = cmt;                                      \
    return RawFlagMetadata{#nam, #primary, comment ? comment : ""}; \
  }(),
#define FLAG_MODE_INCLUDE_READONLY
#define FLAG_MODE_INCLUDE_ALIASES
#include "src/flags/flag-definitions.h"  // NOLINT(build/include)
#undef FLAG_MODE_INCLUDE_ALIASES
#undef FLAG_MODE_INCLUDE_READONLY
#undef FLAG_MODE_APPLY
  });
}

// Number of flags plus aliases.
constexpr size_t kNumAllFlags =
    std::tuple_size<decltype(MakeRawFlagsMetadata())>::value;
static_assert(kNumFlags <= kNumAllFlags);
static_assert(kNumAllFlags <= std::numeric_limits<int16_t>::max());

// Metadata for every flag (including aliases). Each entry's `name\0comment\0`
// pair is packed into `kFlagsStringPool` at `name_offset`, so this table
// contains no pointers and needs no dynamic relocations.
struct CompactFlagMetadata {
  constexpr const char* name() const;
  constexpr const char* comment() const;

  uint32_t name_offset;
  // Index of the primary flag in the global 'flags' array (skipping aliases).
  int16_t flag_index;
  // Index of the primary flag in this 'kFlagsMetadata' array.
  int16_t canonical_index;
};
static_assert(sizeof(CompactFlagMetadata) == 8);

// Holds both the offset table and required pool byte count because
// `kFlagsStringPool`'s `std::array<char, N>` length must be a compile-time
// constant known before copying the strings into the buffer.
struct ComputedFlagsMetadata {
  std::array<CompactFlagMetadata, kNumAllFlags> metadata;
  size_t string_pool_bytes;
};

consteval ComputedFlagsMetadata ComputeFlagsMetadata() {
  auto raw = MakeRawFlagsMetadata();
  ComputedFlagsMetadata result{};
  int16_t next_flag_index = 0;

  // First pass: assign string offsets and initialize primary flags.
  for (size_t i = 0; i < kNumAllFlags; ++i) {
    result.metadata[i].name_offset =
        static_cast<uint32_t>(result.string_pool_bytes);
    result.string_pool_bytes +=
        raw[i].name.size() + 1 + raw[i].comment.size() + 1;
    if (raw[i].primary.empty()) {
      result.metadata[i].flag_index = next_flag_index++;
      result.metadata[i].canonical_index = static_cast<int16_t>(i);
    }
  }

  // Second pass: initialize aliases by finding their primary flag.
  for (size_t i = 0; i < kNumAllFlags; ++i) {
    if (raw[i].primary.empty()) continue;
    int16_t primary_index = -1;
    for (size_t j = 0; j < kNumAllFlags; ++j) {
      if (!raw[j].primary.empty()) continue;
      if (FlagHelpers::FlagNamesCmp(raw[j].name.data(),
                                    raw[i].primary.data()) == 0) {
        primary_index = static_cast<int16_t>(j);
        break;
      }
    }
    DCHECK_NE(int16_t{-1}, primary_index);
    result.metadata[i].flag_index = result.metadata[primary_index].flag_index;
    result.metadata[i].canonical_index = primary_index;
  }

  return result;
}

constexpr ComputedFlagsMetadata kComputedFlagsMetadata = ComputeFlagsMetadata();
constexpr auto kFlagsMetadata = kComputedFlagsMetadata.metadata;
constexpr size_t kFlagsStringPoolBytes =
    kComputedFlagsMetadata.string_pool_bytes;

// Value-initializing `pool{}` fills every byte with '\0', so copying
// `name.size()` / `comment.size()` characters leaves every string
// NUL-terminated without writing terminators explicitly.
constexpr auto kFlagsStringPool = []() consteval {
  static_assert(uint64_t{kFlagsStringPoolBytes} <=
                std::numeric_limits<uint32_t>::max());
  auto raw = MakeRawFlagsMetadata();
  std::array<char, kFlagsStringPoolBytes> pool{};
  for (size_t i = 0; i < kNumAllFlags; ++i) {
    char* dst = pool.data() + kFlagsMetadata[i].name_offset;
    raw[i].name.copy(dst, raw[i].name.size());
    raw[i].comment.copy(dst + raw[i].name.size() + 1, raw[i].comment.size());
  }
  return pool;
}();

constexpr const char* CompactFlagMetadata::name() const {
  return &kFlagsStringPool[name_offset];
}

constexpr const char* CompactFlagMetadata::comment() const {
  const char* n = name();
  return n + std::char_traits<char>::length(n) + 1;
}

// Pre-computed tables for efficient flag management.
constexpr std::array<int, kNumAllFlags> kSortedFlagIndices = []() {
  std::array<int, kNumAllFlags> indices{};
  // Pre-populating `names` avoids repeated `CompactFlagMetadata::name()` calls
  // inside the `std::sort` comparator during `constexpr` evaluation.
  std::array<const char*, kNumAllFlags> names{};
  for (size_t i = 0; i < kNumAllFlags; ++i) {
    indices[i] = static_cast<int>(i);
    names[i] = kFlagsMetadata[i].name();
  }
  std::sort(indices.begin(), indices.end(), [&](int i, int j) {
    return FlagHelpers::FlagNamesCmp(names[i], names[j]) < 0;
  });
  return indices;
}();

// Maps a primary flag's index in the 'flags' array to its index in the
// 'kFlagsMetadata' array.
constexpr std::array<int, kNumFlags> kPrimaryToAllIndices = []() {
  std::array<int, kNumFlags> indices{};
  for (size_t i = 0; i < kNumAllFlags; ++i) {
    if (static_cast<int>(i) == kFlagsMetadata[i].canonical_index) {
      indices[kFlagsMetadata[i].flag_index] = static_cast<int>(i);
    }
  }
  return indices;
}();

// Crashes for not existing names.
constexpr int FindFlagIndexByName(const char* name) {
  for (size_t i = 0; i < kNumAllFlags; ++i) {
    if (FlagHelpers::EqualNames(kFlagsMetadata[i].name(), name)) {
      return kFlagsMetadata[i].flag_index;
    }
  }
  UNREACHABLE();
}

}  // namespace

const char* Flag::name() const {
  size_t index = this - flags;
  DCHECK_LT(index, kNumFlags);
  return kFlagsMetadata[kPrimaryToAllIndices[index]].name();
}

const char* Flag::comment() const {
  size_t index = this - flags;
  DCHECK_LT(index, kNumFlags);
  return kFlagsMetadata[kPrimaryToAllIndices[index]].comment();
}

// Optimized look-up of flags by name using binary search. Returns the canonical
// flag for a given name, or nullptr if no flag matches. If 'allow_suffix' is
// true, it allows for suffixes as used in implications, e.g. "max_opt < 3".
Flag* GetFlagByName(const char* name, bool allow_suffix) {
  auto it = std::upper_bound(
      kSortedFlagIndices.begin(), kSortedFlagIndices.end(), name,
      [](const char* name, int idx) {
        return FlagHelpers::FlagNamesCmp(name, kFlagsMetadata[idx].name()) < 0;
      });
  if (it == kSortedFlagIndices.begin()) return nullptr;
  int idx = *(--it);
  const char* found_name = kFlagsMetadata[idx].name();
  if (allow_suffix) {
    if (!FlagHelpers::EqualNameWithSuffix(found_name, name)) return nullptr;
  } else {
    if (!FlagHelpers::EqualNames(found_name, name)) return nullptr;
  }
  return &flags[kFlagsMetadata[idx].flag_index];
}

// This should be used to look up flags that we know were defined.
// It allows for suffixes used in implications, e.g. "max_opt < 3",
Flag* FindImplicationFlagByName(const char* name) {
  Flag* flag = GetFlagByName(name, true);
  CHECK_NOT_NULL(flag);
  return flag;
}

// This can be used to look up flags that might not exist (e.g. invalid command
// line flags).
Flag* FindFlagByName(const char* name) { return GetFlagByName(name, false); }

// Optimized look-up of flags by pointer using binary search. The mutable
// entries in 'flags' are in the exact declaration order of 'FlagValues'
// ('v8_flags'), so their 'valptr_' addresses are strictly increasing.
Flag* FindFlagByPointer(const void* ptr) {
  DCHECK_LE(&v8_flags, ptr);
  DCHECK_LT(ptr, &v8_flags + 1);
  Flag* flag = std::lower_bound(std::begin(flags), std::end(flags), ptr,
                                [](const Flag& flag, const void* ptr) {
                                  // Read-only flags have a null 'valptr_'; scan
                                  // back to the preceding mutable flag to
                                  // preserve the monotonic pointer order.
                                  const Flag* f = &flag;
                                  while (f->IsReadOnly()) {
                                    if (f == std::begin(flags)) return true;
                                    --f;
                                  }
                                  return f->valptr_ < ptr;
                                });
  DCHECK_NE(flag, std::end(flags));
  DCHECK(flag->PointsTo(ptr));
  return flag;
}

template <typename T>
void FlagValue<T>::Set(T new_value) {
  Flag* flag = FindFlagByPointer(this);
  // {size_t} may alias {unsigned int} or {uint64_t} depending on the platform,
  // so check the runtime {Flag::FlagType} first.
  if constexpr (std::is_same_v<T, size_t>) {
    if (flag->type() == Flag::TYPE_SIZE_T) {
      flag->set_size_t_variable(new_value, Flag::SetBy::kCommandLine);
      return;
    }
  }
  if constexpr (std::is_same_v<T, bool>) {
    flag->set_bool_variable(new_value, Flag::SetBy::kCommandLine);
  } else if constexpr (std::is_same_v<T, std::optional<bool>>) {
    flag->set_maybe_bool_variable(new_value, Flag::SetBy::kCommandLine);
  } else if constexpr (std::is_same_v<T, int>) {
    flag->set_int_variable(new_value, Flag::SetBy::kCommandLine);
  } else if constexpr (std::is_same_v<T, unsigned int>) {
    flag->set_uint_variable(new_value, Flag::SetBy::kCommandLine);
  } else if constexpr (std::is_same_v<T, uint64_t>) {
    flag->set_uint64_variable(new_value, Flag::SetBy::kCommandLine);
  } else if constexpr (std::is_same_v<T, double>) {
    flag->set_float_variable(new_value, Flag::SetBy::kCommandLine);
  } else if constexpr (std::is_same_v<T, const char*>) {
    flag->set_string_value(new_value ? StrDup(new_value) : nullptr,
                           new_value != nullptr, Flag::SetBy::kCommandLine);
  } else {
    UNREACHABLE();
  }
}

#define INSTANTIATE_FLAG_VALUE_SET(type) \
  template EXPORT_TEMPLATE_DEFINE(       \
      V8_EXPORT_PRIVATE) void FlagValue<type>::Set(type);
INSTANTIATE_FLAG_VALUE_SET(bool)
INSTANTIATE_FLAG_VALUE_SET(std::optional<bool>)
INSTANTIATE_FLAG_VALUE_SET(int)
INSTANTIATE_FLAG_VALUE_SET(unsigned int)
INSTANTIATE_FLAG_VALUE_SET(unsigned long)       // NOLINT(runtime/int)
INSTANTIATE_FLAG_VALUE_SET(unsigned long long)  // NOLINT(runtime/int)
INSTANTIATE_FLAG_VALUE_SET(double)
INSTANTIATE_FLAG_VALUE_SET(const char*)
#undef INSTANTIATE_FLAG_VALUE_SET

static const char* Type2String(Flag::FlagType type) {
  switch (type) {
    case Flag::TYPE_BOOL:
      return "bool";
    case Flag::TYPE_MAYBE_BOOL:
      return "maybe_bool";
    case Flag::TYPE_INT:
      return "int";
    case Flag::TYPE_UINT:
      return "uint";
    case Flag::TYPE_UINT64:
      return "uint64";
    case Flag::TYPE_FLOAT:
      return "float";
    case Flag::TYPE_SIZE_T:
      return "size_t";
    case Flag::TYPE_STRING:
      return "string";
  }
  UNREACHABLE();
}

// Helper for printing flag values.
struct PrintFlagValue {
  const Flag& flag;
};

std::ostream& operator<<(std::ostream& os, PrintFlagValue flag_value) {
  const Flag& flag = flag_value.flag;
  switch (flag.type()) {
    case Flag::TYPE_BOOL:
      os << (flag.bool_variable() ? "true" : "false");
      break;
    case Flag::TYPE_MAYBE_BOOL:
      os << (flag.maybe_bool_variable().has_value()
                 ? (flag.maybe_bool_variable().value() ? "true" : "false")
                 : "unset");
      break;
    case Flag::TYPE_INT:
      os << flag.int_variable();
      break;
    case Flag::TYPE_UINT:
      os << flag.uint_variable();
      break;
    case Flag::TYPE_UINT64:
      os << flag.uint64_variable();
      break;
    case Flag::TYPE_FLOAT:
      os << flag.float_variable();
      break;
    case Flag::TYPE_SIZE_T:
      os << flag.size_t_variable();
      break;
    case Flag::TYPE_STRING: {
      const char* str = flag.string_value();
      os << std::quoted(str ? str : "");
      break;
    }
  }
  return os;
}

std::ostream& operator<<(std::ostream& os, const Flag& flag) {
  if (flag.type() == Flag::TYPE_BOOL) {
    os << FlagName{flag.name(), !flag.bool_variable()};
  } else {
    os << FlagName{flag.name()} << "=" << PrintFlagValue{flag};
  }
  return os;
}

static std::atomic<uint32_t> flag_hash{0};
static std::atomic<bool> flags_frozen{false};

uint32_t ComputeFlagListHash() {
  std::ostringstream modified_args_as_string;
  if (COMPRESS_POINTERS_BOOL) modified_args_as_string << "ptr-compr";
  if (DEBUG_BOOL) modified_args_as_string << "debug";
  if (V8_X64_16BYTE_STACK_ALIGNMENT_BOOL) {
    modified_args_as_string << "x64-stack-16";
  }

#ifdef DEBUG
  // These two sets are used to check that we don't leave out any flags
  // implied by --predictable in the list below.
  std::set<const char*> flags_implied_by_predictable;
  std::set<const char*> flags_ignored_because_of_predictable;
#endif

  for (const Flag& flag : flags) {
    if (flag.IsDefault()) continue;
#ifdef DEBUG
    if (flag.ImpliedBy(&v8_flags.predictable) &&
        // Ignore --random-seed, which is implied by predictable but also just
        // its own thing.
        !flag.PointsTo(&v8_flags.random_seed)) {
      flags_implied_by_predictable.insert(flag.name());
    }
#endif
    // We want to be able to flip --profile-deserialization without
    // causing the code cache to get invalidated by this hash.
    if (flag.PointsTo(&v8_flags.profile_deserialization)) continue;
    // Skip v8_flags.random_seed and v8_flags.predictable to allow predictable
    // code caching.
    if (flag.PointsTo(&v8_flags.random_seed)) continue;
    if (flag.PointsTo(&v8_flags.predictable)) continue;
    // --expose-gc only adds the gc() extension and permits testing GCs.
    if (flag.PointsTo(&v8_flags.expose_gc)) continue;
    if (flag.PointsTo(&v8_flags.expose_gc_as)) continue;

    // These flags are not relevant for code caching and are often set by
    // embedders to tune memory usage.
    if (flag.PointsTo(&v8_flags.min_old_space_size) ||
        flag.PointsTo(&v8_flags.max_old_space_size) ||
        flag.PointsTo(&v8_flags.min_semi_space_size) ||
        flag.PointsTo(&v8_flags.max_semi_space_size) ||
        flag.PointsTo(&v8_flags.max_heap_size) ||
        flag.PointsTo(&v8_flags.initial_old_space_size) ||
        flag.PointsTo(&v8_flags.initial_heap_size)) {
      continue;
    }

    // The following flags are implied by --predictable (some negated).
    if (flag.PointsTo(&v8_flags.concurrent_sparkplug) ||
        flag.PointsTo(&v8_flags.concurrent_recompilation) ||
        flag.PointsTo(&v8_flags.concurrent_cache_deserialization) ||
        flag.PointsTo(&v8_flags.lazy_feedback_allocation) ||
#ifdef V8_ENABLE_MAGLEV
        flag.PointsTo(&v8_flags.maglev_deopt_data_on_background) ||
        flag.PointsTo(&v8_flags.maglev_build_code_on_background) ||
        flag.PointsTo(&v8_flags.maglev_destroy_on_background) ||
#endif
#if V8_ENABLE_WEBASSEMBLY
        flag.PointsTo(&v8_flags.wasm_sync_tier_up) ||
        flag.PointsTo(&v8_flags.wasm_test_streaming) ||
#endif
        flag.PointsTo(&v8_flags.parallel_scavenge) ||
        flag.PointsTo(&v8_flags.concurrent_marking) ||
        flag.PointsTo(&v8_flags.concurrent_array_buffer_sweeping) ||
        flag.PointsTo(&v8_flags.parallel_marking) ||
        flag.PointsTo(&v8_flags.concurrent_sweeping) ||
        flag.PointsTo(&v8_flags.parallel_compaction) ||
        flag.PointsTo(&v8_flags.parallel_pointer_update) ||
        flag.PointsTo(&v8_flags.parallel_gc_clearing) ||
        flag.PointsTo(&v8_flags.memory_reducer) ||
        flag.PointsTo(&v8_flags.cppheap_concurrent_marking) ||
        flag.PointsTo(&v8_flags.cppheap_incremental_marking) ||
        flag.PointsTo(&v8_flags.single_threaded_gc) ||
        flag.PointsTo(&v8_flags.fuzzing_and_concurrent_recompilation)) {
#ifdef DEBUG
      if (flag.ImpliedBy(&v8_flags.predictable)) {
        flags_ignored_because_of_predictable.insert(flag.name());
      }
#endif
      continue;
    }
    modified_args_as_string << flag;
  }

#ifdef DEBUG
  // Disable the check for fuzzing. This check is only here
  // to ensure that we can generate reproducible code cache
  // for production builds, we don't care as much about the
  // reproducibility in the case of fuzzing.
  if (!v8_flags.fuzzing) {
    for (const char* name : flags_implied_by_predictable) {
      if (flags_ignored_because_of_predictable.find(name) ==
          flags_ignored_because_of_predictable.end()) {
        PrintF(
            "%s should be added to the list of "
            "flags_ignored_because_of_predictable\n",
            name);
        UNREACHABLE();
      }
    }
  }
#endif

  std::string args(modified_args_as_string.str());
  // Generate a hash that is not 0.
  uint32_t hash = static_cast<uint32_t>(base::hash_range(
                      args.c_str(), args.c_str() + args.length())) |
                  1;
  DCHECK_NE(hash, 0);
  return hash;
}

// Helper function to parse flags: Takes an argument arg and splits it into
// a flag name and flag value (or nullptr if they are missing). negated is set
// if the arg started with "-no" or "--no". The buffer may be used to NUL-
// terminate the name, it must be large enough to hold any possible name.
static void SplitArgument(const char* arg, char* buffer, int buffer_size,
                          const char** name, const char** value,
                          bool* negated) {
  const char* orig_arg = arg;
  *name = nullptr;
  *value = nullptr;
  *negated = false;

  if (arg[0] != '-') return;

  // Find the begin of the flag name.
  arg++;  // remove 1st '-'
  if (*arg == '-') {
    arg++;                    // remove 2nd '-'
    DCHECK_NE('\0', arg[0]);  // '--' arguments are handled in the caller.
  }
  if (arg[0] == 'n' && arg[1] == 'o') {
    arg += 2;  // remove "no"
    if (FlagHelpers::NormalizeChar(arg[0]) == '-') {
      arg++;  // remove dash after "no".
    }
    *negated = true;
  }
  *name = arg;

  // Find the end of the flag name.
  while (*arg != '\0' && *arg != '=') arg++;

  // Get the value if any.
  if (*arg == '=') {
    // Make a copy so we can NUL-terminate the flag name.
    size_t n = arg - *name;
    if (n >= static_cast<size_t>(buffer_size)) {
      FlagError{} << "Flag name is too long: " << orig_arg;
    }
    MemCopy(buffer, *name, n);
    buffer[n] = '\0';
    *name = buffer;
    *value = arg + 1;
  }
}

template <typename T>
bool TryParseUnsigned(Flag* flag, const char* arg, const char* value,
                      char** endp, T* out_val) {
  // We do not use strtoul because it accepts negative numbers.
  // Rejects values >= 2**63 when T is 64 bits wide but that
  // seems like an acceptable trade-off.
  uint64_t max = static_cast<uint64_t>(std::numeric_limits<T>::max());
  errno = 0;
  int64_t val = static_cast<int64_t>(strtoll(value, endp, 10));
  if (val < 0 || static_cast<uint64_t>(val) > max || errno != 0) {
    PrintF(stderr,
           "Error: Value for flag %s of type %s is out of bounds "
           "[0-%" PRIu64 "]\n",
           arg, Type2String(flag->type()), max);
    return false;
  }
  *out_val = static_cast<T>(val);
  return true;
}

// static
int FlagList::SetFlagsFromCommandLine(int* argc, char** argv, bool remove_flags,
                                      HelpOptions help_options) {
  int return_code = 0;

  // TODO(jgruber): Since ShouldCheckFlagContradictions looks at v8_flags
  // values to determine whether to check for contradictions, these flag values
  // must be available before the check returns a consistent value. That means
  // we'd really have to add a preprocessing pass that only considers these
  // flags (e.g. --fuzzing). Otherwise, they are position-sensitive and only
  // disable contradiction checks for flags that come after. This is pretty
  // surprising since no other v8 flags have such positional behavior.

  // Parse arguments.
  for (int i = 1; i < *argc;) {
    int j = i;  // j > 0
    const char* arg = argv[i++];
    if (arg == nullptr) continue;

    // Stop processing flags on '--'.
    if (arg[0] == '-' && arg[1] == '-' && arg[2] == '\0') break;

    // Split arg into flag components.
    char buffer[1 * KB];
    const char* name;
    const char* value;
    bool negated;
    SplitArgument(arg, buffer, sizeof buffer, &name, &value, &negated);

    if (name == nullptr) continue;

    // Lookup the flag.
    Flag* flag = FindFlagByName(name);
    if (flag == nullptr) {
      if (remove_flags) {
        // We don't recognize this flag but since we're removing
        // the flags we recognize we assume that the remaining flags
        // will be processed somewhere else so this flag might make
        // sense there.
        continue;
      } else {
        PrintF(stderr, "Error: unrecognized flag %s\n", arg);
        return_code = j;
        break;
      }
    }

    // If we still need a flag value, use the next argument if available.
    if (flag->type() != Flag::TYPE_BOOL &&
        flag->type() != Flag::TYPE_MAYBE_BOOL && value == nullptr) {
      if (i < *argc) {
        value = argv[i++];
      }
      if (!value) {
        PrintF(stderr, "Error: missing value for flag %s of type %s\n", arg,
               Type2String(flag->type()));
        return_code = j;
        break;
      }
    }

    // Set the flag.
    char* endp = const_cast<char*>("");  // *endp is only read
    switch (flag->type()) {
      case Flag::TYPE_BOOL:
        flag->set_bool_variable(!negated, Flag::SetBy::kCommandLine);
        break;
      case Flag::TYPE_MAYBE_BOOL:
        flag->set_maybe_bool_variable(!negated, Flag::SetBy::kCommandLine);
        break;
      case Flag::TYPE_INT:
        flag->set_int_variable(static_cast<int>(strtol(value, &endp, 10)),
                               Flag::SetBy::kCommandLine);
        break;
      case Flag::TYPE_UINT: {
        unsigned int parsed_value;
        if (TryParseUnsigned(flag, arg, value, &endp, &parsed_value)) {
          flag->set_uint_variable(parsed_value, Flag::SetBy::kCommandLine);
        } else {
          return_code = j;
        }
        break;
      }
      case Flag::TYPE_UINT64: {
        uint64_t parsed_value;
        if (TryParseUnsigned(flag, arg, value, &endp, &parsed_value)) {
          flag->set_uint64_variable(parsed_value, Flag::SetBy::kCommandLine);
        } else {
          return_code = j;
        }
        break;
      }
      case Flag::TYPE_FLOAT:
        flag->set_float_variable(strtod(value, &endp),
                                 Flag::SetBy::kCommandLine);
        break;
      case Flag::TYPE_SIZE_T: {
        size_t parsed_value;
        if (TryParseUnsigned(flag, arg, value, &endp, &parsed_value)) {
          flag->set_size_t_variable(parsed_value, Flag::SetBy::kCommandLine);
        } else {
          return_code = j;
        }
        break;
      }
      case Flag::TYPE_STRING:
        flag->set_string_value(value ? StrDup(value) : nullptr, true,
                               Flag::SetBy::kCommandLine);
        break;
    }

    // Handle errors.
    bool is_bool_type = flag->type() == Flag::TYPE_BOOL ||
                        flag->type() == Flag::TYPE_MAYBE_BOOL;
    if ((is_bool_type && value != nullptr) || (!is_bool_type && negated) ||
        *endp != '\0') {
      // TODO(neis): TryParseUnsigned may return with {*endp == '\0'} even in
      // an error case.
      PrintF(stderr, "Error: illegal value for flag %s of type %s\n", arg,
             Type2String(flag->type()));
      if (is_bool_type) {
        PrintF(stderr,
               "To set or unset a boolean flag, use --flag or --no-flag.\n");
      }
      return_code = j;
      break;
    }

    // Remove the flag & value from the command.
    if (remove_flags) {
      while (j < i) {
        argv[j++] = nullptr;
      }
    }
  }

  if (v8_flags.help) {
    if (help_options.HasUsage()) {
      PrintF(stdout, "%s", help_options.usage());
    }
    PrintHelp();
    if (help_options.ShouldExit()) {
      exit(0);
    }
  }

  if (v8_flags.print_feature_flags_json) {
    PrintFeatureFlagsJSON();
    if (help_options.ShouldExit()) {
      exit(0);
    }
  }

  if (remove_flags) {
    // Shrink the argument list.
    int j = 1;
    for (int i = 1; i < *argc; i++) {
      if (argv[i] != nullptr) argv[j++] = argv[i];
    }
    *argc = j;
  } else if (return_code != 0) {
    if (return_code + 1 < *argc) {
      PrintF(stderr, "The remaining arguments were ignored:");
      for (int i = return_code + 1; i < *argc; ++i) {
        PrintF(stderr, " %s", argv[i]);
      }
      PrintF(stderr, "\n");
    }
  }
  if (return_code != 0) PrintF(stderr, "Try --help for options\n");

  return return_code;
}

static char* SkipWhiteSpace(char* p) {
  while (*p != '\0' && isspace(*p) != 0) p++;
  return p;
}

static char* SkipBlackSpace(char* p) {
  while (*p != '\0' && isspace(*p) == 0) p++;
  return p;
}

// static
int FlagList::SetFlagsFromString(const char* str, size_t len) {
  // Make a 0-terminated copy of str.
  std::unique_ptr<char[]> copy0{NewArray<char>(len + 1)};
  MemCopy(copy0.get(), str, len);
  copy0[len] = '\0';

  // Strip leading white space.
  char* copy = SkipWhiteSpace(copy0.get());

  // Count the number of 'arguments'.
  int argc = 1;  // be compatible with SetFlagsFromCommandLine()
  for (char* p = copy; *p != '\0'; argc++) {
    p = SkipBlackSpace(p);
    p = SkipWhiteSpace(p);
  }

  // Allocate argument array.
  auto argv = base::UniqueArray<char*>::NewForOverwrite(argc);

  // Split the flags string into arguments.
  argc = 1;  // be compatible with SetFlagsFromCommandLine()
  for (char* p = copy; *p != '\0'; argc++) {
    argv[argc] = p;
    p = SkipBlackSpace(p);
    if (*p != '\0') *p++ = '\0';  // 0-terminate argument
    p = SkipWhiteSpace(p);
  }

  return SetFlagsFromCommandLine(&argc, argv.begin(), false);
}

// static
void FlagList::FreezeFlags() {
  // Disallow changes via the API by setting {flags_frozen}.
  flags_frozen.store(true, std::memory_order_relaxed);
  // Also memory-protect the memory that holds the flag values. This makes it
  // impossible for attackers to overwrite values, except if they find a way to
  // first unprotect the memory again.
  // Note that for string flags we only protect the pointer itself, but not the
  // string storage. TODO(12887): Fix this.
  base::OS::SetDataReadOnly(&v8_flags, sizeof(v8_flags));
}

// static
bool FlagList::IsFrozen() {
  return flags_frozen.load(std::memory_order_relaxed);
}

// static
void FlagList::ReleaseDynamicAllocations() {
  flag_hash = 0;
  for (size_t i = 0; i < kNumFlags; ++i) {
    flags[i].ReleaseDynamicAllocations();
  }
}

// static
void FlagList::PrintHelp() {
  CpuFeatures::PrintInformation();

  StdoutStream os;
  os << "The following syntax for options is accepted (both '-' and '--' are "
        "ok):\n"
        "  --flag        (bool flags only)\n"
        "  --no-flag     (bool flags only)\n"
        "  --flag=value  (non-bool flags only, no spaces around '=')\n"
        "  --flag value  (non-bool flags only)\n"
        "  --            (captures all remaining args in JavaScript)\n\n";
  os << "Options:\n";

  for (const CompactFlagMetadata& entry : kFlagsMetadata) {
    Flag* f = &flags[entry.flag_index];
    os << "  " << FlagName{entry.name()};
    const CompactFlagMetadata& canonical_entry =
        kFlagsMetadata[entry.canonical_index];
    const char* comment = entry.comment();
    if (&entry != &canonical_entry) {
      os << " (alias for " << FlagName{canonical_entry.name()};
      if (comment[0] != '\0') {
        os << ", " << comment;
      }
      os << ")\n";
    } else {
      if (comment[0] != '\0') {
        os << " (" << comment << ")";
      }
      os << "\n        type: " << Type2String(f->type()) << "  default: " << *f
         << "\n";
    }
  }
  os.flush();
}

// static
void FlagList::PrintValues() {
  StdoutStream os;
  for (const Flag& f : flags) {
    os << f << "\n";
  }
  os.flush();
}

namespace {

void PrintFlagsJSONArray(std::ostream& os,
                         const std::vector<const char*>& flags) {
  if (flags.empty()) {
    os << "[]";
  } else {
    os << "[\n";
    bool first = true;
    for (const auto& flag : flags) {
      if (!first) os << ",\n";
      os << "      \"" << flag << "\"";
      first = false;
    }
    os << "\n" << "    ]";
  }
}

void PrintFeatureFlagsJSONObject(
    std::ostream& os, const std::vector<const char*>& inprogress_flags,
    const std::vector<const char*>& staged_flags,
    const std::vector<const char*>& shipping_flags) {
  os << "{\n";

  os << "    \"in-progress\": ";
  PrintFlagsJSONArray(os, inprogress_flags);
  os << ",\n";

  os << "    \"staged\": ";
  PrintFlagsJSONArray(os, staged_flags);
  os << ",\n";

  os << "    \"shipping\": ";
  PrintFlagsJSONArray(os, shipping_flags);
  os << "\n";

  os << "  }";
}

}  // namespace

// static
void FlagList::PrintFeatureFlagsJSON() {
  StdoutStream os;

  os << "{\n";

  {
    std::vector<const char*> inprogress_flags;
    std::vector<const char*> inprogress_harmony_flags;
    std::vector<const char*> staged_flags;
    std::vector<const char*> staged_harmony_flags;
    std::vector<const char*> shipping_flags;
    std::vector<const char*> shipping_harmony_flags;

#define IGNORE_FEATURE(name, desc)

#define ADD_JS_INPROGRESS_FLAG(name, desc)     \
  if (strncmp("harmony_", #name, 8) == 0) {    \
    inprogress_harmony_flags.push_back(#name); \
  } else {                                     \
    inprogress_flags.push_back(#name);         \
  }
#define ADD_JS_STAGED_FLAG(name, desc)      \
  if (strncmp("harmony_", #name, 8) == 0) { \
    staged_harmony_flags.push_back(#name);  \
  } else {                                  \
    staged_flags.push_back(#name);          \
  }
#define ADD_JS_SHIPPING_FLAG(name, desc)     \
  if (strncmp("harmony_", #name, 8) == 0) {  \
    shipping_harmony_flags.push_back(#name); \
  } else {                                   \
    shipping_flags.push_back(#name);         \
  }

    FOREACH_EXPERIMENTAL_FEATURE_FLAG(ADD_JS_INPROGRESS_FLAG, IGNORE_FEATURE,
                                      IGNORE_FEATURE)
    FOREACH_PRE_STAGED_FEATURE_FLAG(ADD_JS_INPROGRESS_FLAG, IGNORE_FEATURE,
                                    IGNORE_FEATURE)
    FOREACH_STAGED_FEATURE_FLAG(ADD_JS_STAGED_FLAG, IGNORE_FEATURE,
                                IGNORE_FEATURE)
    FOREACH_SHIPPED_FEATURE_FLAG(ADD_JS_SHIPPING_FLAG, IGNORE_FEATURE,
                                 IGNORE_FEATURE)

    os << "  \"js\": ";
    PrintFeatureFlagsJSONObject(os, inprogress_flags, staged_flags,
                                shipping_flags);
    os << ",\n";

    os << "  \"harmony\": ";
    PrintFeatureFlagsJSONObject(os, inprogress_harmony_flags,
                                staged_harmony_flags, shipping_harmony_flags);
    os << ",\n";
  }

#if V8_ENABLE_WEBASSEMBLY
  {
    std::vector<const char*> inprogress_flags;
    std::vector<const char*> staged_flags;
    std::vector<const char*> shipping_flags;

#define ADD_WASM_INPROGRESS_FLAG(name, desc) \
  inprogress_flags.push_back("wasm_" #name);
#define ADD_WASM_STAGED_FLAG(name, desc) staged_flags.push_back("wasm_" #name);
#define ADD_WASM_SHIPPED_FLAG(name, desc) \
  shipping_flags.push_back("wasm_" #name);

    FOREACH_EXPERIMENTAL_FEATURE_FLAG(IGNORE_FEATURE, ADD_WASM_INPROGRESS_FLAG,
                                      IGNORE_FEATURE)
    FOREACH_PRE_STAGED_FEATURE_FLAG(IGNORE_FEATURE, ADD_WASM_INPROGRESS_FLAG,
                                    IGNORE_FEATURE)
    FOREACH_STAGED_FEATURE_FLAG(IGNORE_FEATURE, ADD_WASM_STAGED_FLAG,
                                IGNORE_FEATURE)
    FOREACH_SHIPPED_FEATURE_FLAG(IGNORE_FEATURE, ADD_WASM_SHIPPED_FLAG,
                                 IGNORE_FEATURE)

    os << "  \"wasm\": ";
    PrintFeatureFlagsJSONObject(os, inprogress_flags, staged_flags,
                                shipping_flags);
    os << "\n";
  }
#endif  // V8_ENABLE_WEBASSEMBLY

  os << "}\n";
  os.flush();

#undef ADD_JS_INPROGRESS_FLAG
#undef ADD_JS_STAGED_FLAG
#undef ADD_JS_SHIPPING_FLAG
#undef ADD_WASM_INPROGRESS_FLAG
#undef ADD_WASM_STAGED_FLAG
#undef ADD_WASM_SHIPPED_FLAG
#undef IGNORE_FEATURE
}

namespace {

template <typename T>
bool FlagValueEquals(T a, T b) {
  return a == b;
}
bool FlagValueEquals(const char* a, const char* b) {
  if (a == b) return true;
  if (a == nullptr || b == nullptr) return false;
  return std::strcmp(a, b) == 0;
}

template <typename T>
constexpr const char* NegValuePremiseName(T when_val, const char* name,
                                          const char* neg_name) {
  if constexpr (std::is_same_v<T, bool>) {
    return when_val ? neg_name : name;
  } else {
    return name;
  }
}

class ImplicationProcessor {
 public:
  // Returns {true} if any flag value was changed.
  bool EnforceImplications() {
    bool changed = false;

    // For each flag, alias with a mutable reference so that implications don't
    // need the v8_flags prefix.
#define FLAG_MODE_APPLY(ctype, nam, primary, cmt) \
  auto& nam = v8_flags.nam;                       \
  USE(nam);
#define FLAG_MODE_INCLUDE_READONLY
#include "src/flags/flag-definitions.h"  // NOLINT(build/include)
#undef FLAG_MODE_INCLUDE_READONLY
#undef FLAG_MODE_APPLY
#define FLAG_MODE_DEFINE_IMPLICATIONS
#include "src/flags/flag-definitions.h"  // NOLINT(build/include)
#undef FLAG_MODE_DEFINE_IMPLICATIONS
    CheckForCycle();
    return changed;
  }

 private:
  void ResetFlagsImpliedBy(const Flag* implier_flag) {
    const char* implier_flag_name = FlagName{implier_flag->name()}.name;
    for (Flag* flag : implied_by_map_[implier_flag_name]) {
      if (flag->IsDefault()) {
        continue;
      }
      flag->Reset();
      ResetFlagsImpliedBy(flag);
    }
    implied_by_map_.erase(implier_flag_name);
  }

  enum ImplicationStrength { kStrongImplication, kWeakImplication };

  // Called from {DEFINE_*_IMPLICATION} in flag-definitions.h.
  template <class T>
  bool TriggerImplication(bool premise, const char* premise_name,
                          FlagValue<T>* conclusion_value,
                          const char* conclusion_name, T value,
                          ImplicationStrength strength) {
    if (!premise) return false;
    Flag* conclusion_flag = FindImplicationFlagByName(conclusion_name);
    const bool is_conclusion_value_change =
        !FlagValueEquals(conclusion_value->value(), value);
    if (!conclusion_flag->CheckFlagChange(
            strength == kWeakImplication ? Flag::SetBy::kWeakImplication
                                         : Flag::SetBy::kImplication,
            is_conclusion_value_change, premise_name)) {
      return false;
    }
    if (V8_UNLIKELY(num_iterations_ >= kMaxNumIterations)) {
      cycle_ << "\n" << FlagName{premise_name} << " -> ";
      if constexpr (std::is_same_v<T, bool>) {
        cycle_ << FlagName{conclusion_flag->name(), !value};
      } else {
        cycle_ << FlagName{conclusion_flag->name()} << " = " << value;
      }
    }
    if (is_conclusion_value_change) {
      if constexpr (std::is_same_v<T, const char*>) {
        if (conclusion_flag->owns_ptr_) {
          DeleteArray(conclusion_value->value());
          conclusion_flag->owns_ptr_ = false;
        }
      }
      conclusion_value->Overwrite(value);
      // Any implications by the conclusion flag are now invalid. Reset the
      // flags previously implied by the conclusion flag. If they were also
      // implied by some other flag, they will be reimplied in the next
      // implication iteration.
      ResetFlagsImpliedBy(conclusion_flag);
      implied_by_map_[FlagName{premise_name}.name].push_back(conclusion_flag);
    }
    return true;
  }

  // Called from {DEFINE_*_IMPLICATION} in flag-definitions.h, when the
  // conclusion flag is read-only.
  template <class ReadOnlyFlag>
    requires requires { typename ReadOnlyFlag::is_readonly_flag; }
  bool TriggerImplication(bool premise, const char* premise_name,
                          const ReadOnlyFlag* conclusion_value,
                          const char* conclusion_name,
                          typename ReadOnlyFlag::underlying_type value,
                          ImplicationStrength strength) {
    if (!premise) return false;
    Flag* conclusion_flag = FindImplicationFlagByName(conclusion_name);
    // Because this is the read-only flag overload:
    DCHECK(conclusion_flag->IsReadOnly());
    if (!conclusion_flag->CheckFlagChange(
            strength == kWeakImplication ? Flag::SetBy::kWeakImplication
                                         : Flag::SetBy::kImplication,
            !FlagValueEquals(conclusion_value->value(), value), premise_name)) {
      return false;
    }
    // Must equal the default value, otherwise CheckFlagChange should've
    // returned false.
    DCHECK(FlagValueEquals(
        value,
        conclusion_flag
            ->GetDefaultValue<typename ReadOnlyFlag::underlying_type>()));
    return true;
  }

  void CheckForCycle() {
    // Make sure flag implications reach a fixed point within
    // {kMaxNumIterations} iterations.
    if (++num_iterations_ < kMaxNumIterations) return;

    if (num_iterations_ == kMaxNumIterations) {
      // Start cycle detection.
      DCHECK(cycle_.str().empty());
      cycle_start_hash_ = ComputeFlagListHash();
      return;
    }

    DCHECK_NE(0, cycle_start_hash_);
    // We accept spurious but highly unlikely hash collisions here. This is
    // only a debug output anyway.
    if (ComputeFlagListHash() == cycle_start_hash_) {
      DCHECK(!cycle_.str().empty());
      // {cycle_} starts with a newline.
      base::FatalNoSecurityImpact("Cycle in flag implications:%s",
                                  cycle_.str().c_str());
    }
    // We must have found a cycle within another {kMaxNumIterations}.
    DCHECK_GE(2 * kMaxNumIterations, num_iterations_);
  }

  static constexpr size_t kMaxNumIterations = kNumFlags;
  size_t num_iterations_ = 0;
  // After {kMaxNumIterations} we use the following two fields for finding
  // cycles in flags.
  uint32_t cycle_start_hash_;
  std::ostringstream cycle_;

  std::unordered_map<std::string, std::vector<Flag*>> implied_by_map_;
};

}  // namespace

// Defines a contradiction and adds it to the 'contradictions' vector if at
// least one of the two flags is set. We currently don't handle contradictions
// when two default-on flags are turned off, because there are none.
#define CONTRADICTION(flag1, flag2)                              \
  if (v8_flags.flag1 || v8_flags.flag2) {                        \
    static constexpr int index1 = FindFlagIndexByName(#flag1);   \
    static constexpr int index2 = FindFlagIndexByName(#flag2);   \
    contradictions.emplace_back(&flags[index1], &flags[index2]); \
  }

#define RESET_WHEN_FUZZING(flag) CONTRADICTION(flag, fuzzing)
#define RESET_WHEN_CORRECTNESS_FUZZING(flag) \
  CONTRADICTION(flag, correctness_fuzzer_suppressions)

// static
void FlagList::ResolveContradictionsWhenFuzzing() {
  if (!i::v8_flags.fuzzing) return;

  std::vector<std::tuple<Flag*, Flag*>> contradictions;

  // List of flags that lead to known contradictory cycles when both
  // deviate from their defaults. One of them will be reset with precedence
  // left to right.
  CONTRADICTION(always_osr_from_maglev, disable_optimizing_compilers);
  CONTRADICTION(always_osr_from_maglev, jitless);
  CONTRADICTION(always_osr_from_maglev, lite_mode);
  CONTRADICTION(always_osr_from_maglev, turbofan);
  CONTRADICTION(always_osr_from_maglev, turboshaft);
  CONTRADICTION(osr_from_maglev, disable_optimizing_compilers);
  CONTRADICTION(osr_from_maglev, jitless);
  CONTRADICTION(osr_from_maglev, lite_mode);
  CONTRADICTION(osr_from_maglev, turbofan);
  CONTRADICTION(osr_from_maglev, turboshaft);
  CONTRADICTION(assert_types, stress_concurrent_inlining);
  CONTRADICTION(assert_types, stress_concurrent_inlining_attach_code);
  CONTRADICTION(disable_optimizing_compilers, maglev_future);
  CONTRADICTION(disable_optimizing_compilers, stress_concurrent_inlining);
  CONTRADICTION(disable_optimizing_compilers,
                stress_concurrent_inlining_attach_code);
  CONTRADICTION(disable_optimizing_compilers, stress_maglev);
  CONTRADICTION(disable_optimizing_compilers, wasm_in_js_inlining_body);
  CONTRADICTION(disable_optimizing_compilers, turbolev_future);
  CONTRADICTION(disable_optimizing_compilers, wasm_in_js_inlining_wrapper);
  CONTRADICTION(empty_shared_heap, shared_strings)
  CONTRADICTION(empty_shared_heap, shared_string_table)
#if V8_ENABLE_WEBASSEMBLY
  CONTRADICTION(empty_shared_heap, wasm_shared)
#endif
  CONTRADICTION(jit_fuzzing, max_lazy);
  CONTRADICTION(jitless, maglev_as_top_tier);
  CONTRADICTION(jitless, maglev_future);
  CONTRADICTION(jitless, stress_concurrent_inlining);
  CONTRADICTION(jitless, stress_concurrent_inlining_attach_code);
  CONTRADICTION(jitless, stress_maglev);
  CONTRADICTION(jitless, turbolev_future);
  CONTRADICTION(jitless, wasm_in_js_inlining_wrapper);
  CONTRADICTION(jitless, wasm_in_js_inlining_body);
  CONTRADICTION(jitless, verify_turboshaft);
#if V8_ENABLE_WEBASSEMBLY
  CONTRADICTION(wasm_jitless_if_available_for_testing, turbolev);
  CONTRADICTION(wasm_jitless_if_available_for_testing, turbolev_future);
  CONTRADICTION(wasm_jitless_if_available_for_testing,
                wasm_in_js_inlining_wrapper);
#endif  // V8_ENABLE_WEBASSEMBLY
  CONTRADICTION(lite_mode, maglev_as_top_tier);
  CONTRADICTION(lite_mode, maglev_future);
  CONTRADICTION(lite_mode, predictable_gc_schedule);
  CONTRADICTION(lite_mode, stress_concurrent_inlining);
  CONTRADICTION(lite_mode, stress_concurrent_inlining_attach_code);
  CONTRADICTION(lite_mode, stress_maglev);
  CONTRADICTION(lite_mode, turbolev_future);
  CONTRADICTION(lite_mode, wasm_in_js_inlining_body);
  CONTRADICTION(lite_mode, verify_turboshaft);
  CONTRADICTION(maglev_as_top_tier, stress_concurrent_inlining);
  CONTRADICTION(maglev_as_top_tier, stress_concurrent_inlining_attach_code);
  CONTRADICTION(maglev_as_top_tier, turbolev_future);
  CONTRADICTION(optimize_for_size, predictable_gc_schedule);
  CONTRADICTION(predictable, stress_concurrent_inlining_attach_code);
  CONTRADICTION(predictable_gc_schedule, stress_compaction);
  CONTRADICTION(stress_scavenger_conservative_object_pinning,
                predictable_gc_schedule);
  CONTRADICTION(stress_scavenger_conservative_object_pinning_random,
                predictable_gc_schedule);
  CONTRADICTION(single_threaded, stress_concurrent_inlining_attach_code);
#if V8_ENABLE_WEBASSEMBLY
  CONTRADICTION(wasm_test_streaming, predictable);
#endif  // V8_ENABLE_WEBASSEMBLY
  CONTRADICTION(stress_concurrent_inlining, turboshaft_assert_types);
  CONTRADICTION(stress_concurrent_inlining_attach_code,
                turboshaft_assert_types);
  CONTRADICTION(turboshaft, stress_concurrent_inlining);
  CONTRADICTION(turboshaft, stress_concurrent_inlining_attach_code);

  // These stresses enable additional CHECKs that are classified as
  // non-issues by the sandbox fuzzer crash filters, and hence may result in
  // masking real issues from the fuzzer.
  CONTRADICTION(stress_lazy_source_positions, sandbox_fuzzing);
  CONTRADICTION(stress_lazy_source_positions, sandbox_testing);
  CONTRADICTION(stress_lazy, sandbox_fuzzing);
  CONTRADICTION(stress_lazy, sandbox_testing);

  // --hole-fuzzing intentionally leaks Hole values into JS expressions,
  // violating the type invariants checked by --assert-types and
  // --maglev-assert-types.
  CONTRADICTION(assert_types, hole_fuzzing);
  CONTRADICTION(maglev_assert_types, hole_fuzzing);

  // List of flags that shouldn't be used when --fuzzing or
  // --correctness-fuzzer-suppressions is passed. These flags will be reset
  // to their defaults.

  // https://crbug.com/419424082
  RESET_WHEN_CORRECTNESS_FUZZING(default_to_experimental_regexp_engine);
  RESET_WHEN_CORRECTNESS_FUZZING(enable_experimental_regexp_engine);
  RESET_WHEN_CORRECTNESS_FUZZING(experimental_regexp_engine_capture_group_opt);

  // https://crbug.com/369652671
  RESET_WHEN_CORRECTNESS_FUZZING(stress_lazy_compilation);

  // https://crbug.com/380327159
  RESET_WHEN_CORRECTNESS_FUZZING(turbo_stats);
  RESET_WHEN_CORRECTNESS_FUZZING(turbo_stats_nvp);
  RESET_WHEN_CORRECTNESS_FUZZING(turbo_stats_wasm);

  // Don't use any asserting modes with differential fuzzing as it ignores
  // crashes anyways and sometimes can't digest the output from these
  // flags.
  RESET_WHEN_CORRECTNESS_FUZZING(assert_types);
  RESET_WHEN_CORRECTNESS_FUZZING(maglev_assert_types);
  RESET_WHEN_CORRECTNESS_FUZZING(turboshaft_assert_types);
  RESET_WHEN_CORRECTNESS_FUZZING(verify_bytecode_full);
  RESET_WHEN_CORRECTNESS_FUZZING(verify_bytecode_light);
#if V8_ENABLE_WEBASSEMBLY
  RESET_WHEN_CORRECTNESS_FUZZING(wasm_assert_types);
#endif  // V8_ENABLE_WEBASSEMBLY

  // Not useful for differential fuzzing: https://crbug.com/496356383
  RESET_WHEN_CORRECTNESS_FUZZING(heap_snapshot_on_gc);

  // https://crbug.com/369974230
  RESET_WHEN_FUZZING(expose_async_hooks);

  // https://crbug.com/366671002
  RESET_WHEN_FUZZING(stress_snapshot);

  // https://crbug.com/393401455
  RESET_WHEN_FUZZING(turboshaft);

  for (auto [flag1, flag2] : contradictions) {
    if (!flag1 || !flag2) continue;
    if (flag1->IsDefault() || flag2->IsDefault()) continue;

    // Ensure we never reset the fuzzing or POC verification flags.
    CHECK(!flag1->PointsTo(&v8_flags.fuzzing));
    CHECK(!flag1->PointsTo(&v8_flags.correctness_fuzzer_suppressions));
    CHECK(
        !flag1->PointsTo(&v8_flags.correctness_fuzzer_cross_arch_suppressions));
    CHECK(!flag1->PointsTo(&v8_flags.hole_fuzzing));
    CHECK(!flag1->PointsTo(&v8_flags.sandbox_fuzzing));
    CHECK(!flag1->PointsTo(&v8_flags.sandbox_testing));
    CHECK(!flag1->PointsTo(&v8_flags.run_as_security_poc));
    CHECK(!flag1->PointsTo(&v8_flags.run_as_sandbox_security_poc));

    std::cerr << "Warning: resetting flag --" << flag1->name()
              << " due to conflicting flags" << std::endl;
    flag1->Reset();
  }
  if (!base::bits::IsPowerOfTwo(v8_flags.homomorphic_ic_count.value())) {
    static constexpr int homomorphic_ic_count_index =
        FindFlagIndexByName("homomorphic-ic-count");
    std::cerr << "Warning: resetting flag --homomorphic-ic-count due to "
                 "invalid value\n";
    flags[homomorphic_ic_count_index].Reset();
  }
  if ((v8_flags.trace_turbo || v8_flags.trace_turbo_graph) &&
      v8_flags.fuzzing_and_concurrent_recompilation) {
    std::cerr
        << "Use --nofuzzing-and-concurrent-recompilation to force "
           "enable --trace-turbo, and friends. This is not thread-safe.\n";
  }
}

#undef CONTRADICTION

// static
void FlagList::EnforceFlagImplications() {
  for (ImplicationProcessor proc; proc.EnforceImplications();) {
    // Continue processing (recursive) implications. The processor has an
    // internal limit to avoid endless recursion.
  }
}

// static
uint32_t FlagList::Hash() {
  if (uint32_t hash = flag_hash.load(std::memory_order_relaxed)) return hash;
  uint32_t hash = ComputeFlagListHash();
  flag_hash.store(hash, std::memory_order_relaxed);
  return hash;
}

// static
void FlagList::ResetFlagHash() {
  // If flags are frozen, we should not need to reset the hash since we cannot
  // change flag values anyway.
  CHECK(!IsFrozen());
  flag_hash = 0;
}

}  // namespace v8::internal
