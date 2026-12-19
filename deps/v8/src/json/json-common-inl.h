// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_JSON_JSON_COMMON_INL_H_
#define V8_JSON_JSON_COMMON_INL_H_

#include <limits>

#include "src/base/memory.h"
#include "src/common/assert-scope.h"
#include "src/common/globals.h"
#include "src/objects/instance-type-inl.h"
#include "src/objects/string-inl.h"

namespace v8 {
namespace internal {
namespace json {

// LINT.IfChange(StringDoesNotContainEscapeCharacters)
inline constexpr bool DoNotEscapeFlagTable[] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
};

template <typename Char>
constexpr bool DoNotEscape(Char c);

template <>
constexpr bool DoNotEscape(uint8_t c) {
  // https://tc39.es/ecma262/#table-json-single-character-escapes
  return DoNotEscapeFlagTable[c];
}

template <>
constexpr bool DoNotEscape(uint16_t c) {
  // https://tc39.es/ecma262/#table-json-single-character-escapes
  return (c >= 0x20 && c <= 0x21) ||
         (c >= 0x23 && c != 0x5C && (c < 0xD800 || c > 0xDFFF));
}

// Checks if characters need escaping in a packed input.
template <typename SrcChar, typename PackedT>
constexpr bool NeedsEscape(PackedT input) {
  static_assert(sizeof(PackedT) == sizeof(SrcChar) * 4);
  constexpr PackedT mask_0x01 =
      std::numeric_limits<PackedT>::max() / std::numeric_limits<SrcChar>::max();
  constexpr PackedT mask_0x20 = mask_0x01 * 0x20;
  constexpr PackedT mask_0x22 = mask_0x01 * 0x22;
  constexpr PackedT mask_0x5c = mask_0x01 * 0x5c;
  constexpr PackedT mask_msb = mask_0x01
                               << (sizeof(SrcChar) * kBitsPerByte - 1);
  // Escape control characters (< 0x20).
  const PackedT has_lt_0x20 = input - mask_0x20;
  // Escape double quotation mark (0x22).
  const PackedT has_0x22 = (input ^ mask_0x22) - mask_0x01;
  // Escape backslash (0x5C).
  const PackedT has_0x5c = (input ^ mask_0x5c) - mask_0x01;
  // Chars with MSB set don't match ASCII escape characters.
  const PackedT result_mask = ~input & mask_msb;
  PackedT result = (has_lt_0x20 | has_0x22 | has_0x5c) & result_mask;
  if constexpr (sizeof(SrcChar) == sizeof(base::uc16)) {
    // Escape UTF-16 surrogates (0xD800 <= c <= 0xDFFF).
    constexpr PackedT mask_0xd800 = mask_0x01 * 0xd800;
    constexpr PackedT mask_0xf800 = mask_0x01 * 0xf800;
    const PackedT has_surrogate =
        (((input & mask_0xf800) ^ mask_0xd800) - mask_0x01) & input & mask_msb;
    result |= has_surrogate;
  }
  return result != 0;
}
// LINT.ThenChange(/src/objects/string.cc:StringDoesNotContainEscapeCharacters)

V8_INLINE bool DoNotEscape(const uint8_t* chars, size_t length,
                           const DisallowGarbageCollection& no_gc) {
  using PackedT = uint32_t;
  static constexpr size_t stride = sizeof(PackedT);
  size_t i = 0;
  for (; i + (stride - 1) < length; i += stride) {
    PackedT packed =
        base::ReadUnalignedValue<PackedT>(reinterpret_cast<Address>(chars + i));
    if (V8_UNLIKELY(NeedsEscape<uint8_t>(packed))) return false;
  }
  for (; i < length; i++) {
    if (V8_UNLIKELY(!DoNotEscape(chars[i]))) return false;
  }
  return true;
}

// Fast JSON key serialization appends optional comma + 2x double quote + colon.
inline constexpr uint32_t kJsonFastKeyExtraChars = 4;
inline constexpr uint32_t kMaxFastJsonKeyLength =
    String::kMaxLength - kJsonFastKeyExtraChars;

// Returns raw one-byte characters for a direct one-byte property key, using
// static-roots map-range checks when available rather than dereferencing `map`.
V8_INLINE const uint8_t* GetOneByteKeyChars(
    Tagged<String> key, Tagged<Map> map,
    const DisallowGarbageCollection& no_gc V8_LIFETIME_BOUND) {
  DCHECK(InstanceTypeChecker::IsDirectString(map));
  DCHECK(InstanceTypeChecker::IsOneByteString(map));
  if (V8_LIKELY(InstanceTypeChecker::IsSeqString(map))) {
    return Cast<SeqOneByteString>(key)->GetChars(no_gc);
  }
  return Cast<ExternalOneByteString>(key)->GetChars();
}

V8_INLINE const uint8_t* GetOneByteKeyChars(
    Tagged<String> key,
    const DisallowGarbageCollection& no_gc V8_LIFETIME_BOUND) {
  return GetOneByteKeyChars(key, key->map(), no_gc);
}

// Checks whether `key` satisfies `FastIterableState::kJsonFast` string
// requirements: direct one-byte representation, `length <=
// kMaxFastJsonKeyLength`, and no characters requiring JSON escaping.
V8_INLINE bool IsFastKey(Tagged<String> key,
                         const DisallowGarbageCollection& no_gc) {
  uint32_t length = key->length();
  if (V8_UNLIKELY(length > kMaxFastJsonKeyLength)) return false;
  Tagged<Map> map = key->map();
  if (V8_UNLIKELY(!InstanceTypeChecker::IsDirectString(map) ||
                  !InstanceTypeChecker::IsOneByteString(map))) {
    return false;
  }
  return DoNotEscape(GetOneByteKeyChars(key, map, no_gc), length, no_gc);
}

}  // namespace json
}  // namespace internal
}  // namespace v8

#endif  // V8_JSON_JSON_COMMON_INL_H_
