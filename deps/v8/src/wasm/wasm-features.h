// Copyright 2018 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_WASM_WASM_FEATURES_H_
#define V8_WASM_WASM_FEATURES_H_

#if !V8_ENABLE_WEBASSEMBLY
#error This header should only be included if WebAssembly is enabled.
#endif  // !V8_ENABLE_WEBASSEMBLY

#include <compare>
#include <iosfwd>
#include <span>
#include <string>

#include "src/base/logging.h"
#include "src/common/globals.h"
// The feature flags are declared in their own header.
#include "src/flags/feature-flags.h"

// Features that are always enabled and do not have a flag.
#define FOREACH_WASM_NON_FLAG_FEATURE(V) \
  V(shared_memory)                       \
  V(reftypes)                            \
  V(simd)                                \
  V(threads)                             \
  V(return_call)                         \
  V(extended_const)                      \
  V(relaxed_simd)                        \
  V(gc)                                  \
  V(imported_strings)                    \
  V(typed_funcref)                       \
  V(multi_memory)                        \
  V(multi_value)                         \
  V(memory64)                            \
  V(bulk_memory)                         \
  V(mutable_globals)                     \
  V(non_trapping_float_to_int)           \
  V(sign_extension_ops)                  \
  V(jspi)                                \
  V(exnref)                              \
  V(branch_hinting)                      \
  V(gc_allocation)

#define IGNORE_NON_WASM_FEATURE(feat, ...)
#define FOREACH_WASM_FEATURE_FLAG(V)                            \
  FOREACH_EXPERIMENTAL_FEATURE_FLAG(IGNORE_NON_WASM_FEATURE, V, \
                                    IGNORE_NON_WASM_FEATURE)    \
  FOREACH_PRE_STAGED_FEATURE_FLAG(IGNORE_NON_WASM_FEATURE, V,   \
                                  IGNORE_NON_WASM_FEATURE)      \
  FOREACH_STAGED_FEATURE_FLAG(IGNORE_NON_WASM_FEATURE, V,       \
                              IGNORE_NON_WASM_FEATURE)          \
  FOREACH_SHIPPED_FEATURE_FLAG(IGNORE_NON_WASM_FEATURE, V,      \
                               IGNORE_NON_WASM_FEATURE)

// All features, including features that do not have flags.
#define FOREACH_WASM_FEATURE(V) \
  FOREACH_WASM_FEATURE_FLAG(V)  \
  FOREACH_WASM_NON_FLAG_FEATURE(V)

namespace v8::internal::wasm {

enum class WasmEnabledFeature {
#define DECL_FEATURE_ENUM(feat, ...) feat,
  FOREACH_WASM_FEATURE_FLAG(DECL_FEATURE_ENUM)
#undef DECL_FEATURE_ENUM
};

enum class WasmDetectedFeature {
#define DECL_FEATURE_ENUM(feat, ...) feat,
  FOREACH_WASM_FEATURE(DECL_FEATURE_ENUM)
#undef DECL_FEATURE_ENUM
};

// Set of enabled features. This only includes features that have a flag.
class WasmEnabledFeatures : public base::EnumSet<WasmEnabledFeature> {
 public:
  constexpr WasmEnabledFeatures() = default;
  explicit constexpr WasmEnabledFeatures(
      std::initializer_list<WasmEnabledFeature> features)
      : EnumSet(features) {}

  // Simplified getters. Use {has_foo()} instead of
  // {contains(WasmEnabledFeature::foo)}.
#define DECL_FEATURE_GETTER(feat, ...)         \
  constexpr bool has_##feat() const {          \
    return contains(WasmEnabledFeature::feat); \
  }
  FOREACH_WASM_FEATURE_FLAG(DECL_FEATURE_GETTER)
#undef DECL_FEATURE_GETTER

  static inline constexpr WasmEnabledFeatures All() {
#define LIST_FEATURE(feat, ...) WasmEnabledFeature::feat,
    return WasmEnabledFeatures({FOREACH_WASM_FEATURE_FLAG(LIST_FEATURE)});
#undef LIST_FEATURE
  }
  static inline constexpr WasmEnabledFeatures None() { return {}; }
  // Retuns optional features that are enabled by flags, plus features that are
  // not enabled by a flag and are always on.
  static V8_EXPORT_PRIVATE WasmEnabledFeatures FromFlags();
  static V8_EXPORT_PRIVATE WasmEnabledFeatures FromIsolate(Isolate*);
  static V8_EXPORT_PRIVATE WasmEnabledFeatures
  FromContext(Isolate*, DirectHandle<NativeContext>);
};

// Set of detected features. This includes features that have a flag plus
// features in FOREACH_WASM_NON_FLAG_FEATURE.
class WasmDetectedFeatures
    : public base::EnumSet<WasmDetectedFeature, uint64_t> {
 public:
  constexpr WasmDetectedFeatures() = default;
  // Construct from an enum set.
  // NOLINTNEXTLINE(runtime/explicit)
  constexpr WasmDetectedFeatures(
      base::EnumSet<WasmDetectedFeature, uint64_t> features)
      : base::EnumSet<WasmDetectedFeature, uint64_t>(features) {}

  // Simplified getters and setters. Use {add_foo()} and {has_foo()} instead of
  // {Add(WasmDetectedFeature::foo)} or {contains(WasmDetectedFeature::foo)}.
#define DECL_FEATURE_GETTER(feat, ...)                            \
  constexpr void add_##feat() { Add(WasmDetectedFeature::feat); } \
  constexpr bool has_##feat() const {                             \
    return contains(WasmDetectedFeature::feat);                   \
  }
  FOREACH_WASM_FEATURE(DECL_FEATURE_GETTER)
#undef DECL_FEATURE_GETTER

  // The fixed set of features that are permitted to be used together with
  // legacy exception handling (`legacy_eh`): `legacy_eh` itself,
  // `custom_descriptors` (temporary exception only expected to last until OT
  // users have switched to standard EH; will be removed before
  // `custom_descriptors` ships), and the already-shipped legacy-compatible
  // features. `exnref` and all other experimental, pre-staged, staged, and
  // future shipped features are disallowed alongside `legacy_eh` (do not add
  // newly shipped features here when removing their flag).
  static constexpr WasmDetectedFeatures LegacyEHCompatibleFeatures() {
    return WasmDetectedFeatures({
        WasmDetectedFeature::legacy_eh,
        WasmDetectedFeature::custom_descriptors,
        WasmDetectedFeature::shared_memory,
        WasmDetectedFeature::reftypes,
        WasmDetectedFeature::simd,
        WasmDetectedFeature::threads,
        WasmDetectedFeature::return_call,
        WasmDetectedFeature::extended_const,
        WasmDetectedFeature::relaxed_simd,
        WasmDetectedFeature::gc,
        WasmDetectedFeature::imported_strings,
        WasmDetectedFeature::typed_funcref,
        WasmDetectedFeature::multi_memory,
        WasmDetectedFeature::multi_value,
        WasmDetectedFeature::memory64,
        WasmDetectedFeature::bulk_memory,
        WasmDetectedFeature::mutable_globals,
        WasmDetectedFeature::non_trapping_float_to_int,
        WasmDetectedFeature::sign_extension_ops,
        WasmDetectedFeature::jspi,
        WasmDetectedFeature::branch_hinting,
        WasmDetectedFeature::gc_allocation,
    });
  }

  // Returns the subset of features in {this} that are incompatible with
  // `legacy_eh`. Empty if `legacy_eh` is not detected or all detected features
  // are compatible with `legacy_eh`.
  constexpr WasmDetectedFeatures LegacyEHIncompatibleFeatures() const {
    if (!has_legacy_eh()) return {};
    return *this - LegacyEHCompatibleFeatures();
  }
};

// Verify that `exnref` and all flag-gated Wasm features (except `legacy_eh`
// and the temporary `custom_descriptors` exception) are disallowed with
// `legacy_eh`.
static_assert(!WasmDetectedFeatures::LegacyEHCompatibleFeatures().has_exnref());
#define ASSERT_NOT_LEGACY_EH_COMPATIBLE(feat, ...)                            \
  static_assert(                                                              \
      WasmDetectedFeature::feat == WasmDetectedFeature::legacy_eh ||          \
      WasmDetectedFeature::feat == WasmDetectedFeature::custom_descriptors || \
      !WasmDetectedFeatures::LegacyEHCompatibleFeatures().has_##feat());
FOREACH_WASM_FEATURE_FLAG(ASSERT_NOT_LEGACY_EH_COMPATIBLE)
#undef ASSERT_NOT_LEGACY_EH_COMPATIBLE

inline constexpr const char* name(WasmEnabledFeature feature) {
  switch (feature) {
#define NAME(feat, ...)          \
  case WasmEnabledFeature::feat: \
    return #feat;
    FOREACH_WASM_FEATURE_FLAG(NAME)
  }
  UNREACHABLE();
#undef NAME
}

inline std::ostream& operator<<(std::ostream& os, WasmEnabledFeature feature) {
  return os << name(feature);
}

inline constexpr const char* name(WasmDetectedFeature feature) {
  switch (feature) {
#define NAME(feat, ...)           \
  case WasmDetectedFeature::feat: \
    return #feat;
    FOREACH_WASM_FEATURE(NAME)
  }
  UNREACHABLE();
#undef NAME
}

inline std::ostream& operator<<(std::ostream& os, WasmDetectedFeature feature) {
  return os << name(feature);
}

enum class CompileTimeImport {
  kJsString,
  kStringConstants,
  kTextEncoder,
  kTextDecoder,
  kJsPrototypes,
};

inline std::ostream& operator<<(std::ostream& os, CompileTimeImport imp) {
  return os << static_cast<int>(imp);
}

using CompileTimeImportFlags = base::EnumSet<CompileTimeImport, int>;

class CompileTimeImports {
 public:
  CompileTimeImports() = default;

  CompileTimeImports(const CompileTimeImports& other) V8_NOEXCEPT = default;
  CompileTimeImports& operator=(const CompileTimeImports& other)
      V8_NOEXCEPT = default;
  CompileTimeImports(CompileTimeImports&& other) V8_NOEXCEPT {
    *this = std::move(other);
  }
  CompileTimeImports& operator=(CompileTimeImports&& other) V8_NOEXCEPT {
    bits_ = other.bits_;
    constants_module_ = std::move(other.constants_module_);
#if DEBUG
    // Leaving {other} noticeably unusable can flush out bugs.
    other.bits_.RemoveAll();
#endif  // DEBUG
    return *this;
  }

  bool empty() const { return bits_.empty(); }
  bool has_string_constants(std::span<const uint8_t> name) const {
    return bits_.contains(CompileTimeImport::kStringConstants) &&
           constants_module_.size() == name.size() &&
           std::equal(name.begin(), name.end(), constants_module_.begin());
  }
  bool contains(CompileTimeImport imp) const { return bits_.contains(imp); }

  auto operator<=>(const CompileTimeImports& other) const = default;

  void Add(CompileTimeImport imp) { bits_.Add(imp); }

  std::string& constants_module() { return constants_module_; }
  const std::string& constants_module() const { return constants_module_; }

  CompileTimeImportFlags flags() const { return bits_; }

 private:
  CompileTimeImportFlags bits_;
  std::string constants_module_;
};

inline std::ostream& operator<<(std::ostream& os,
                                const CompileTimeImports& imports) {
  return os << imports.flags() << " ['" << imports.constants_module() << "']";
}

}  // namespace v8::internal::wasm

#endif  // V8_WASM_WASM_FEATURES_H_
