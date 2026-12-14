// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Synthesis of typed calls to WebAssembly compile-time builtins
// (`wasm:js-string`, `wasm:text-encoder`, and `wasm:text-decoder`) and imported
// constant string globals. Callers gate pure builtins via
// `SynthContext::allow_pure_builtins` and constant globals via
// `SynthContext::allow_imported_string_constants` to match the embedder compile
// options. These pure builtins cannot call back into the module or run user
// JavaScript callbacks, so calls inside loops are safe.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "experimental/redline/base/log.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/wasm/opcodes.h"
#include "experimental/redline/wasm/synth.h"
#include "experimental/redline/wasm/synth_internal.h"
#include "experimental/redline/wasm/typing.h"
#include "experimental/redline/wasm/wire_edit.h"

namespace redline {
namespace wasm {

namespace {

REDLINE_TUNABLE(kSynthBuiltinCallWeight, "wasm.synth.builtin_call_weight", 0, 0,
                100, "weight of compile-time builtin calls in EmitValue");
REDLINE_TUNABLE(kSynthVoidBuiltinCallWeight,
                "wasm.synth.void_builtin_call_weight", 0, 0, 100,
                "weight of compile-time builtin calls in EmitVoidSequence");
REDLINE_TUNABLE(kSynthBuiltinTrapChance, "wasm.synth.builtin_trap_chance", 0.05,
                0, 1, "probability that builtin call arguments allow a trap");
REDLINE_TUNABLE(kSynthBuiltinTestNonStringChance,
                "wasm.synth.builtin_test_non_string_chance", 0.35, 0, 1,
                "probability that string.test gets null or a non-string; "
                "string.equals halves this chance per operand");
REDLINE_TUNABLE(kSynthBuiltinPipelineChance,
                "wasm.synth.builtin_pipeline_chance", 0.4, 0, 1,
                "probability of chaining another builtin call as an argument");
REDLINE_TUNABLE(kSynthBuiltinMaxArrayLen, "wasm.synth.max_builtin_array_len",
                12, 1, 64,
                "maximum array length allocated for string array arguments");
REDLINE_TUNABLE(kSynthIdiomBuiltinLoopChance,
                "wasm.synth.idiom_builtin_loop_chance", 0.35, 0, 1,
                "probability that inlining loop idioms target pure builtins");

struct ProducedStringInfo {
  uint32_t min_utf16_len = 0;
  uint32_t exact_utf8_bytes = std::numeric_limits<uint32_t>::max();
};

uint32_t MaxArrayLen() {
  return static_cast<uint32_t>(std::max(1, kSynthBuiltinMaxArrayLen.AsInt()));
}

bool FunctionHasSharedParamOrResult(const FunctionSigInfo& sig) {
  for (const ValueType& p : sig.params) {
    if (p.shared) {
      return true;
    }
  }
  for (const ValueType& r : sig.results) {
    if (r.shared) {
      return true;
    }
  }
  return false;
}

const std::vector<uint32_t>& EmptyUint32Vec() {
  static const std::vector<uint32_t>* kEmpty = new std::vector<uint32_t>();
  return *kEmpty;
}

void EnsurePureBuiltinsCache(const SynthContext& ctx,
                             detail::SynthCache* cache) {
  if (cache->has_pure_builtins_cache) {
    return;
  }
  cache->has_pure_builtins_cache = true;
  cache->first_pure_builtin[0].fill(UINT32_MAX);
  cache->first_pure_builtin[1].fill(UINT32_MAX);
  for (uint32_t fi = 0; fi < ctx.analysis.function_builtins.size(); ++fi) {
    const BuiltinImportKind kind = ctx.analysis.function_builtins[fi];
    if (!IsPureCompileTimeBuiltinKind(kind)) {
      continue;
    }
    cache->pure_builtins.push_back(fi);
    const size_t kind_idx = static_cast<size_t>(kind);
    if (kind_idx >= detail::SynthCache::kNumBuiltinKinds) {
      Fatal("EnsurePureBuiltinsCache: builtin kind out of range");
    }
    const size_t shared_idx =
        FunctionHasSharedParamOrResult(ctx.analysis.FunctionSig(fi)) ? 1 : 0;
    if (cache->first_pure_builtin[shared_idx][kind_idx] == UINT32_MAX) {
      cache->first_pure_builtin[shared_idx][kind_idx] = fi;
    }
  }
}

std::optional<uint32_t> FindPureBuiltinCached(const SynthContext& ctx,
                                              BuiltinImportKind kind,
                                              bool shared) {
  if (!ctx.allow_pure_builtins) {
    return std::nullopt;
  }
  detail::SynthCache& cache = detail::EnsureSynthCache(ctx);
  EnsurePureBuiltinsCache(ctx, &cache);
  const size_t kind_idx = static_cast<size_t>(kind);
  if (kind_idx >= detail::SynthCache::kNumBuiltinKinds) {
    return std::nullopt;
  }
  const uint32_t fi = cache.first_pure_builtin[shared ? 1 : 0][kind_idx];
  return fi == UINT32_MAX ? std::nullopt : std::optional<uint32_t>(fi);
}

const std::vector<detail::StringConstGlobal>& StringConstGlobalsCached(
    const SynthContext& ctx, bool shared) {
  detail::SynthCache& cache = detail::EnsureSynthCache(ctx);
  if (!cache.has_string_const_globals) {
    cache.has_string_const_globals = true;
    // Callers using synthesized constant globals must pass the module returned
    // by `StringConstantsModule()` in `importedStringConstants`.
    const std::string_view const_module = ctx.analysis.StringConstantsModule();
    if (!const_module.empty()) {
      for (const ImportInfo& imp : ctx.analysis.imports) {
        if (imp.kind != ImportExportKind::kGlobal ||
            imp.module_name != const_module ||
            imp.index >= ctx.analysis.globals.size()) {
          continue;
        }
        const GlobalInfo& g = ctx.analysis.globals[imp.index];
        if (g.mut || g.type.kind != ValueTypeKind::kExternRef ||
            g.type.nullable) {
          continue;
        }
        const size_t capped = std::min<size_t>(imp.field_name.size(), 1u << 20);
        const bool utf8_exact = (imp.field_name.size() <= (1u << 20));
        const bool ascii = std::ranges::all_of(
            imp.field_name, [](unsigned char c) { return c < 0x80; });
        const uint32_t utf16_max = static_cast<uint32_t>(capped);
        const uint32_t utf8_max = utf16_max;
        cache.string_const_globals[g.type.shared ? 1 : 0].push_back(
            detail::StringConstGlobal{imp.index, utf16_max, utf8_max,
                                      imp.field_name.empty(), ascii,
                                      utf8_exact});
      }
    }
  }
  return cache.string_const_globals[shared ? 1 : 0];
}

uint32_t FindArrayTypeForParam(const ModuleAnalysis& analysis,
                               const FunctionSigInfo& sig, size_t param_index,
                               ValueTypeKind elem_kind) {
  if (param_index >= sig.params.size()) {
    return std::numeric_limits<uint32_t>::max();
  }
  const ValueType& param = sig.params[param_index];
  if (!param.IsIndexedRef() || param.type_index >= analysis.types.size()) {
    return std::numeric_limits<uint32_t>::max();
  }
  const TypeDefInfo& td = analysis.types[param.type_index];
  if (td.kind != TypeDefKind::kArray || td.element_type.kind != elem_kind) {
    return std::numeric_limits<uint32_t>::max();
  }
  return param.type_index;
}

bool EmitNullExtern(SynthContext& ctx, bool shared, std::vector<uint8_t>* out) {
  std::vector<uint8_t> ht;
  const ValueType null_type =
      ValueType::AbstractRef(ValueTypeKind::kExternRef, true, shared);
  if (!EncodeHeapType(null_type, &ht, /*allow_extended=*/shared)) {
    return false;
  }
  detail::AppendOpcode(ctx, kOpRefNull, out);
  out->insert(out->end(), ht.begin(), ht.end());
  return true;
}

bool EmitCodeUnitOrByte(SynthContext& ctx, bool is_i8, bool ascii_only,
                        int depth, std::vector<uint8_t>* out) {
  if (ascii_only) {
    static constexpr std::array<int32_t, 8> kAscii = {0,   ' ', '0', 'A',
                                                      'Z', 'a', 'z', 0x7F};
    if (depth > 0 && ctx.rng.Index(3) == 0) {
      if (!EmitValue(ctx, ValueType::I32(), depth - 1, out)) {
        return false;
      }
      detail::EmitI32Const(ctx, 0x7F, out);
      detail::AppendOpcode(ctx, kOpI32And, out);
      return true;
    }
    detail::EmitI32Const(ctx,
                         ctx.rng.Coin()
                             ? kAscii[ctx.rng.Index(kAscii.size())]
                             : static_cast<int32_t>('A' + ctx.rng.Index(26)),
                         out);
    return true;
  }

  if (is_i8) {
    // Mix valid multi-byte UTF-8 fragments, ASCII and lone continuation bytes.
    static constexpr std::array<int32_t, 12> kUtf8Bytes = {
        0x00, 'A', 'z', 0x7F, 0x80, 0xA9, 0xC3, 0xE2, 0x82, 0xAC, 0xF0, 0xFF};
    if (depth > 0 && ctx.rng.Index(3) == 0) {
      if (!EmitValue(ctx, ValueType::I32(), depth - 1, out)) {
        return false;
      }
      detail::EmitI32Const(ctx, 0xFF, out);
      detail::AppendOpcode(ctx, kOpI32And, out);
      return true;
    }
    detail::EmitI32Const(ctx, kUtf8Bytes[ctx.rng.Index(kUtf8Bytes.size())],
                         out);
    return true;
  }

  static constexpr std::array<int32_t, 12> kUtf16Units = {
      0x0000, 'A',    'z',    0x007F, 0x0080, 0x00E9,
      0x20AC, 0xD800, 0xD83D, 0xDE00, 0xFFFD, 0xFFFF};
  if (depth > 0 && ctx.rng.Index(3) == 0) {
    if (!EmitValue(ctx, ValueType::I32(), depth - 1, out)) {
      return false;
    }
    detail::EmitI32Const(ctx, 0xFFFF, out);
    detail::AppendOpcode(ctx, kOpI32And, out);
    return true;
  }
  detail::EmitI32Const(ctx, kUtf16Units[ctx.rng.Index(kUtf16Units.size())],
                       out);
  return true;
}

bool EmitValidCodePoint(SynthContext& ctx, bool ascii_only, bool allow_trap,
                        int depth, std::vector<uint8_t>* out) {
  if (allow_trap) {
    return EmitValue(ctx, ValueType::I32(), depth, out);
  }
  if (ascii_only) {
    return EmitCodeUnitOrByte(ctx, /*is_i8=*/false, /*ascii_only=*/true, depth,
                              out);
  }
  static constexpr std::array<int32_t, 13> kCodePoints = {
      0x0000, 'A',    0x007F, 0x0080,  0x07FF,  0x0800,  0xD7FF,
      0xD800, 0xE000, 0xFFFD, 0x10000, 0x1F600, 0x10FFFF};
  if (depth > 0 && ctx.rng.Index(3) == 0) {
    if (!EmitValue(ctx, ValueType::I32(), depth - 1, out)) {
      return false;
    }
    // Mask to 20 bits (`<= 0xFFFFF < 0x10FFFF`) so every computed input stays
    // a valid Unicode scalar or surrogate code point without trapping.
    detail::EmitI32Const(ctx, 0xFFFFF, out);
    detail::AppendOpcode(ctx, kOpI32And, out);
    return true;
  }
  detail::EmitI32Const(ctx, kCodePoints[ctx.rng.Index(kCodePoints.size())],
                       out);
  return true;
}

bool EmitSizedScalarArray(SynthContext& ctx, uint32_t arr_ti, bool is_i8,
                          uint32_t len, bool ascii_only, int depth,
                          std::vector<uint8_t>* out) {
  if (arr_ti >= ctx.analysis.types.size()) {
    Fatal("EmitSizedScalarArray: array type index out of range");
  }
  const int sub_depth = std::max(0, depth - 1);
  detail::RollbackGuard guard(ctx, out);
  if (len == 0) {
    if (ctx.rng.Coin()) {
      detail::AppendOpcode(ctx, kOpArrayNewFixed, out);
      EncodeU32Leb(arr_ti, out);
      EncodeU32Leb(0, out);
    } else {
      detail::EmitI32Const(ctx, 0, out);
      detail::AppendOpcode(ctx, kOpArrayNewDefault, out);
      EncodeU32Leb(arr_ti, out);
    }
    guard.Commit();
    return true;
  }

  const size_t mode = len <= 8 ? ctx.rng.Index(3) : 1 + ctx.rng.Index(2);
  if (mode == 0) {
    for (uint32_t i = 0; i < len; ++i) {
      if (!EmitCodeUnitOrByte(ctx, is_i8, ascii_only, sub_depth, out)) {
        return false;
      }
    }
    detail::AppendOpcode(ctx, kOpArrayNewFixed, out);
    EncodeU32Leb(arr_ti, out);
    EncodeU32Leb(len, out);
  } else if (mode == 1) {
    if (!EmitCodeUnitOrByte(ctx, is_i8, ascii_only, sub_depth, out)) {
      return false;
    }
    detail::EmitI32Const(ctx, static_cast<int32_t>(len), out);
    detail::AppendOpcode(ctx, kOpArrayNew, out);
    EncodeU32Leb(arr_ti, out);
  } else {
    detail::EmitI32Const(ctx, static_cast<int32_t>(len), out);
    detail::AppendOpcode(ctx, kOpArrayNewDefault, out);
    EncodeU32Leb(arr_ti, out);
  }
  guard.Commit();
  return true;
}

bool EmitValidString(SynthContext& ctx, bool shared, bool require_non_empty,
                     uint32_t max_utf16_len, uint32_t max_utf8_bytes,
                     bool ascii_only, int depth, std::vector<uint8_t>* out,
                     ProducedStringInfo* info) {
  enum class ProducerKind : uint8_t {
    kConstGlobal,
    kStringRefCodePoint,
    kFromCharCode,
    kFromCodePoint,
    kFromCharCodeArray,
    kDecodeUtf8Array,
    kSubstring,
    kConcat,
  };

  std::vector<detail::StringConstGlobal> globals;
  if (ctx.allow_imported_string_constants) {
    for (const detail::StringConstGlobal& g :
         StringConstGlobalsCached(ctx, shared)) {
      if ((require_non_empty && g.empty) || g.utf16_max > max_utf16_len ||
          g.utf8_max > max_utf8_bytes || (ascii_only && !g.ascii_only)) {
        continue;
      }
      globals.push_back(g);
    }
  }

  const std::optional<uint32_t> from_char_code = FindPureBuiltinCached(
      ctx, BuiltinImportKind::kStringFromCharCode, shared);
  const std::optional<uint32_t> from_code_point = FindPureBuiltinCached(
      ctx, BuiltinImportKind::kStringFromCodePoint, shared);
  const std::optional<uint32_t> from_char_arr = FindPureBuiltinCached(
      ctx, BuiltinImportKind::kStringFromCharCodeArray, shared);
  const std::optional<uint32_t> decode_utf8_arr = FindPureBuiltinCached(
      ctx, BuiltinImportKind::kTextDecodeStringFromUtf8Array, shared);
  const std::optional<uint32_t> substring_fn =
      FindPureBuiltinCached(ctx, BuiltinImportKind::kStringSubstring, shared);
  const std::optional<uint32_t> concat_fn =
      FindPureBuiltinCached(ctx, BuiltinImportKind::kStringConcat, shared);

  std::vector<ProducerKind> producers;
  if (!globals.empty()) {
    producers.push_back(ProducerKind::kConstGlobal);
  }
  if (!shared && ctx.analysis.stringref_enabled && max_utf16_len >= 1 &&
      max_utf8_bytes >= 1) {
    producers.push_back(ProducerKind::kStringRefCodePoint);
  }
  if (from_char_code.has_value() && max_utf16_len >= 1 && max_utf8_bytes >= 1) {
    producers.push_back(ProducerKind::kFromCharCode);
  }
  if (from_code_point.has_value() && max_utf16_len >= 1 &&
      max_utf8_bytes >= 1) {
    producers.push_back(ProducerKind::kFromCodePoint);
  }
  const uint32_t min_len = require_non_empty ? 1u : 0u;
  if (depth > 0 && from_char_arr.has_value()) {
    const uint32_t max_by_u8 =
        ascii_only ? max_utf8_bytes : (max_utf8_bytes / 3u);
    if (std::min({MaxArrayLen(), max_utf16_len, max_by_u8}) >= min_len) {
      producers.push_back(ProducerKind::kFromCharCodeArray);
    }
  }
  if (depth > 0 && decode_utf8_arr.has_value()) {
    const uint32_t max_by_u8 =
        ascii_only ? max_utf8_bytes : (max_utf8_bytes / 3u);
    if (std::min({MaxArrayLen(), max_utf16_len, max_by_u8}) >= min_len) {
      producers.push_back(ProducerKind::kDecodeUtf8Array);
    }
  }
  if (depth > 0 && !require_non_empty && substring_fn.has_value() &&
      max_utf16_len >= 1 &&
      (ascii_only ? max_utf8_bytes >= 1 : max_utf8_bytes >= 3)) {
    producers.push_back(ProducerKind::kSubstring);
  }
  if (depth > 0 && concat_fn.has_value() && max_utf16_len >= 2 &&
      max_utf8_bytes >= (ascii_only ? 2u : 6u)) {
    producers.push_back(ProducerKind::kConcat);
  }

  const int sub_depth = std::max(0, depth - 1);
  while (!producers.empty()) {
    const size_t pick = ctx.rng.Index(producers.size());
    const ProducerKind kind = producers[pick];
    detail::RollbackGuard guard(ctx, out);
    ProducedStringInfo local_info;
    bool ok = false;

    switch (kind) {
      case ProducerKind::kConstGlobal: {
        const detail::StringConstGlobal g = ctx.rng.Pick(globals);
        detail::AppendOpcode(ctx, kOpGlobalGet, out);
        EncodeU32Leb(g.global_index, out);
        local_info.min_utf16_len = g.empty ? 0u : 1u;
        if (g.utf8_exact) {
          local_info.exact_utf8_bytes = g.utf8_max;
        }
        ok = true;
        break;
      }
      case ProducerKind::kStringRefCodePoint: {
        const bool force_ascii =
            ascii_only || max_utf16_len < 2 || max_utf8_bytes < 4;
        if (EmitValidCodePoint(ctx, force_ascii, /*allow_trap=*/false,
                               sub_depth, out)) {
          detail::AppendOpcode(ctx, kOpStringFromCodePoint, out);
          detail::AppendOpcode(ctx, kOpExternConvertAny, out);
          local_info.min_utf16_len = 1;
          if (force_ascii) {
            local_info.exact_utf8_bytes = 1;
          }
          ok = true;
        }
        break;
      }
      case ProducerKind::kFromCharCode: {
        const bool force_ascii = ascii_only || max_utf8_bytes < 3;
        if (EmitCodeUnitOrByte(ctx, /*is_i8=*/false, force_ascii, sub_depth,
                               out)) {
          detail::AppendOpcode(ctx, kOpCall, out);
          EncodeU32Leb(*from_char_code, out);
          local_info.min_utf16_len = 1;
          if (force_ascii) {
            local_info.exact_utf8_bytes = 1;
          }
          ok = true;
        }
        break;
      }
      case ProducerKind::kFromCodePoint: {
        const bool force_ascii =
            ascii_only || max_utf16_len < 2 || max_utf8_bytes < 4;
        if (EmitValidCodePoint(ctx, force_ascii, /*allow_trap=*/false,
                               sub_depth, out)) {
          detail::AppendOpcode(ctx, kOpCall, out);
          EncodeU32Leb(*from_code_point, out);
          local_info.min_utf16_len = 1;
          if (force_ascii) {
            local_info.exact_utf8_bytes = 1;
          }
          ok = true;
        }
        break;
      }
      case ProducerKind::kFromCharCodeArray: {
        const FunctionSigInfo& sig = ctx.analysis.FunctionSig(*from_char_arr);
        const uint32_t arr_ti =
            FindArrayTypeForParam(ctx.analysis, sig, 0, ValueTypeKind::kI16);
        const bool use_ascii =
            ascii_only || max_utf8_bytes < 3 || ctx.rng.Coin();
        const uint32_t max_slice =
            std::min({MaxArrayLen(), max_utf16_len,
                      use_ascii ? max_utf8_bytes : (max_utf8_bytes / 3u)});
        if (arr_ti != std::numeric_limits<uint32_t>::max() &&
            max_slice >= min_len) {
          const uint32_t cap = std::min(MaxArrayLen(), max_slice + 3u);
          const uint32_t len =
              min_len + static_cast<uint32_t>(ctx.rng.Index(cap - min_len + 1));
          const uint32_t slice =
              min_len + static_cast<uint32_t>(ctx.rng.Index(
                            std::min(len, max_slice) - min_len + 1));
          const uint32_t start =
              static_cast<uint32_t>(ctx.rng.Index(len - slice + 1));
          const uint32_t end = start + slice;
          if (EmitSizedScalarArray(ctx, arr_ti, /*is_i8=*/false, len, use_ascii,
                                   sub_depth, out)) {
            detail::EmitI32Const(ctx, static_cast<int32_t>(start), out);
            detail::EmitI32Const(ctx, static_cast<int32_t>(end), out);
            detail::AppendOpcode(ctx, kOpCall, out);
            EncodeU32Leb(*from_char_arr, out);
            local_info.min_utf16_len = slice;
            if (use_ascii) {
              local_info.exact_utf8_bytes = slice;
            }
            ok = true;
          }
        }
        break;
      }
      case ProducerKind::kDecodeUtf8Array: {
        const FunctionSigInfo& sig = ctx.analysis.FunctionSig(*decode_utf8_arr);
        const uint32_t arr_ti =
            FindArrayTypeForParam(ctx.analysis, sig, 0, ValueTypeKind::kI8);
        const bool use_ascii =
            ascii_only || max_utf8_bytes < 3 || ctx.rng.Coin();
        const uint32_t max_slice =
            std::min({MaxArrayLen(), max_utf16_len,
                      use_ascii ? max_utf8_bytes : (max_utf8_bytes / 3u)});
        if (arr_ti != std::numeric_limits<uint32_t>::max() &&
            max_slice >= min_len) {
          const uint32_t cap = std::min(MaxArrayLen(), max_slice + 3u);
          const uint32_t len =
              min_len + static_cast<uint32_t>(ctx.rng.Index(cap - min_len + 1));
          const uint32_t slice =
              min_len + static_cast<uint32_t>(ctx.rng.Index(
                            std::min(len, max_slice) - min_len + 1));
          const uint32_t start =
              static_cast<uint32_t>(ctx.rng.Index(len - slice + 1));
          const uint32_t end = start + slice;
          if (EmitSizedScalarArray(ctx, arr_ti, /*is_i8=*/true, len, use_ascii,
                                   sub_depth, out)) {
            detail::EmitI32Const(ctx, static_cast<int32_t>(start), out);
            detail::EmitI32Const(ctx, static_cast<int32_t>(end), out);
            detail::AppendOpcode(ctx, kOpCall, out);
            EncodeU32Leb(*decode_utf8_arr, out);
            local_info.min_utf16_len = slice > 0 ? 1u : 0u;
            if (use_ascii) {
              local_info.min_utf16_len = slice;
              local_info.exact_utf8_bytes = slice;
            }
            ok = true;
          }
        }
        break;
      }
      case ProducerKind::kSubstring: {
        const uint32_t max_sub =
            std::min({MaxArrayLen(), max_utf16_len,
                      ascii_only ? max_utf8_bytes : (max_utf8_bytes / 3u)});
        ProducedStringInfo inner_info;
        if (max_sub >= 1 &&
            EmitValidString(ctx, shared, /*require_non_empty=*/false,
                            std::numeric_limits<uint32_t>::max(),
                            std::numeric_limits<uint32_t>::max(), ascii_only,
                            sub_depth, out, &inner_info)) {
          const uint32_t end_bound =
              static_cast<uint32_t>(ctx.rng.Index(max_sub + 1));
          const uint32_t start =
              static_cast<uint32_t>(ctx.rng.Index(end_bound + 1));
          detail::EmitI32Const(ctx, static_cast<int32_t>(start), out);
          detail::EmitI32Const(ctx, static_cast<int32_t>(end_bound), out);
          detail::AppendOpcode(ctx, kOpCall, out);
          EncodeU32Leb(*substring_fn, out);
          local_info.min_utf16_len = 0;
          ok = true;
        }
        break;
      }
      case ProducerKind::kConcat: {
        // Never allow recursive `concat` nesting inside loops
        // (`child_depth=0`).
        const int child_depth = ctx.site_loop_depth > 0 ? 0 : sub_depth;
        const uint32_t half_u16 = max_utf16_len / 2u;
        const uint32_t half_u8 = max_utf8_bytes / 2u;
        ProducedStringInfo left;
        ProducedStringInfo right;
        if (EmitValidString(ctx, shared, require_non_empty, half_u16, half_u8,
                            ascii_only, child_depth, out, &left) &&
            EmitValidString(ctx, shared, /*require_non_empty=*/false, half_u16,
                            half_u8, ascii_only, child_depth, out, &right)) {
          detail::AppendOpcode(ctx, kOpCall, out);
          EncodeU32Leb(*concat_fn, out);
          local_info.min_utf16_len = left.min_utf16_len + right.min_utf16_len;
          if (left.exact_utf8_bytes != std::numeric_limits<uint32_t>::max() &&
              right.exact_utf8_bytes != std::numeric_limits<uint32_t>::max()) {
            local_info.exact_utf8_bytes =
                left.exact_utf8_bytes + right.exact_utf8_bytes;
          }
          ok = true;
        }
        break;
      }
    }

    if (ok) {
      guard.Commit();
      if (info != nullptr) {
        *info = local_info;
      }
      return true;
    }
    producers.erase(producers.begin() + static_cast<ptrdiff_t>(pick));
  }
  return false;
}

bool EmitValidStringOrFallback(SynthContext& ctx, ValueType param_type,
                               bool shared, bool require_non_empty,
                               bool allow_trap, int depth,
                               std::vector<uint8_t>* out,
                               ProducedStringInfo* info) {
  if (allow_trap && ctx.rng.Chance(kSynthBuiltinTrapChance())) {
    return EmitValue(ctx, param_type, depth, out);
  }
  if (EmitValidString(ctx, shared, require_non_empty,
                      std::numeric_limits<uint32_t>::max(),
                      std::numeric_limits<uint32_t>::max(),
                      /*ascii_only=*/false, depth, out, info)) {
    return true;
  }
  return allow_trap && EmitValue(ctx, param_type, depth, out);
}

bool EmitGenericFallbackParams(SynthContext& ctx, const FunctionSigInfo& sig,
                               int depth, std::vector<uint8_t>* out) {
  detail::RollbackGuard guard(ctx, out);
  for (const ValueType& param : sig.params) {
    if (!EmitValue(ctx, param, depth, out)) {
      return false;
    }
  }
  guard.Commit();
  return true;
}

bool EmitArrayWriteBuiltinArgs(SynthContext& ctx, const FunctionSigInfo& sig,
                               bool shared, bool is_i8, int depth,
                               std::vector<uint8_t>* out) {
  const uint32_t arr_ti = FindArrayTypeForParam(
      ctx.analysis, sig, 1, is_i8 ? ValueTypeKind::kI8 : ValueTypeKind::kI16);
  if (arr_ti == std::numeric_limits<uint32_t>::max()) {
    Fatal("EmitArrayWriteBuiltinArgs: missing expected array parameter");
  }
  const TypeDefInfo& td = ctx.analysis.types[arr_ti];
  if (!td.element_mut) {
    Fatal("EmitArrayWriteBuiltinArgs: builtin array parameter is not mutable");
  }
  const uint32_t max_arr = MaxArrayLen();
  const uint32_t start = static_cast<uint32_t>(
      ctx.rng.Index(std::max<uint32_t>(1, std::min<uint32_t>(4, max_arr))));
  const uint32_t avail = max_arr - start;
  const uint32_t max_u8 = is_i8 ? avail : std::numeric_limits<uint32_t>::max();
  detail::RollbackGuard guard(ctx, out);
  ProducedStringInfo sinfo;
  if (!EmitValidString(ctx, shared, /*require_non_empty=*/false, avail, max_u8,
                       /*ascii_only=*/false, depth, out, &sinfo)) {
    return false;
  }
  if (!EmitSizedScalarArray(ctx, arr_ti, is_i8, max_arr, /*ascii_only=*/false,
                            depth, out)) {
    return false;
  }
  detail::EmitI32Const(ctx, static_cast<int32_t>(start), out);
  guard.Commit();
  return true;
}

bool EmitArrayReadBuiltinArgs(SynthContext& ctx, const FunctionSigInfo& sig,
                              bool shared, bool is_i8, int depth,
                              std::vector<uint8_t>* out) {
  const uint32_t arr_ti = FindArrayTypeForParam(
      ctx.analysis, sig, 0, is_i8 ? ValueTypeKind::kI8 : ValueTypeKind::kI16);
  if (arr_ti == std::numeric_limits<uint32_t>::max()) {
    Fatal("EmitArrayReadBuiltinArgs: missing expected array parameter");
  }
  const uint32_t max_arr = MaxArrayLen();

  if (is_i8 && depth > 0 && ctx.rng.Chance(kSynthBuiltinPipelineChance())) {
    const std::optional<uint32_t> encode_fn = FindPureBuiltinCached(
        ctx, BuiltinImportKind::kTextEncodeStringToUtf8Array, shared);
    if (encode_fn.has_value()) {
      detail::RollbackGuard pipe_guard(ctx, out);
      ProducedStringInfo sinfo;
      if (EmitValidString(ctx, shared, /*require_non_empty=*/false, max_arr,
                          max_arr, /*ascii_only=*/true, std::max(0, depth - 1),
                          out, &sinfo) &&
          sinfo.exact_utf8_bytes != std::numeric_limits<uint32_t>::max()) {
        detail::AppendOpcode(ctx, kOpCall, out);
        EncodeU32Leb(*encode_fn, out);
        const uint32_t end =
            static_cast<uint32_t>(ctx.rng.Index(sinfo.exact_utf8_bytes + 1));
        const uint32_t start = static_cast<uint32_t>(ctx.rng.Index(end + 1));
        detail::EmitI32Const(ctx, static_cast<int32_t>(start), out);
        detail::EmitI32Const(ctx, static_cast<int32_t>(end), out);
        pipe_guard.Commit();
        return true;
      }
    }
  }

  detail::RollbackGuard guard(ctx, out);
  const uint32_t len = static_cast<uint32_t>(ctx.rng.Index(max_arr + 1));
  if (!EmitSizedScalarArray(ctx, arr_ti, is_i8, len,
                            /*ascii_only=*/ctx.rng.Coin(), depth, out)) {
    return false;
  }
  const uint32_t end = static_cast<uint32_t>(ctx.rng.Index(len + 1));
  const uint32_t start = static_cast<uint32_t>(ctx.rng.Index(end + 1));
  detail::EmitI32Const(ctx, static_cast<int32_t>(start), out);
  detail::EmitI32Const(ctx, static_cast<int32_t>(end), out);
  guard.Commit();
  return true;
}

const std::vector<uint32_t>& CollectValueBuiltinsCached(const SynthContext& ctx,
                                                        ValueType type) {
  if (!ctx.allow_pure_builtins) {
    return EmptyUint32Vec();
  }
  detail::SynthCache& cache = detail::EnsureSynthCache(ctx);
  for (const detail::SynthCache::BuiltinQuery& entry : cache.value_builtins) {
    if (entry.type == type) {
      return entry.funcs;
    }
  }
  EnsurePureBuiltinsCache(ctx, &cache);
  detail::SynthCache::BuiltinQuery& entry = cache.value_builtins.emplace_back();
  entry.type = type;
  for (uint32_t fi : cache.pure_builtins) {
    const FunctionSigInfo& sig = ctx.analysis.FunctionSig(fi);
    if (sig.results.size() == 1 &&
        ctx.analysis.IsSubtypeOf(sig.results[0], type)) {
      entry.funcs.push_back(fi);
    }
  }
  return entry.funcs;
}

const std::vector<uint32_t>& CollectAllPureBuiltinsCached(
    const SynthContext& ctx) {
  if (!ctx.allow_pure_builtins) {
    return EmptyUint32Vec();
  }
  detail::SynthCache& cache = detail::EnsureSynthCache(ctx);
  EnsurePureBuiltinsCache(ctx, &cache);
  return cache.pure_builtins;
}

bool EmitBuiltinCall(SynthContext& ctx, uint32_t callee, int depth,
                     std::vector<uint8_t>* out, bool drop_results) {
  detail::RollbackGuard guard(ctx, out);
  if (!detail::EmitBuiltinCallArgs(ctx, callee, std::max(0, depth - 1), out)) {
    return false;
  }
  detail::AppendOpcode(ctx, kOpCall, out);
  EncodeU32Leb(callee, out);
  if (drop_results) {
    detail::EmitDrops(ctx, ctx.analysis.FunctionSig(callee).results.size(),
                      out);
  }
  guard.Commit();
  return true;
}

}  // namespace

bool AreBuiltinCallsEnabled() {
  return kSynthBuiltinCallWeight() > 0.0 || kSynthVoidBuiltinCallWeight() > 0.0;
}

namespace detail {

double BuiltinCallWeight() { return kSynthBuiltinCallWeight(); }

double VoidBuiltinCallWeight() { return kSynthVoidBuiltinCallWeight(); }

double BuiltinIdiomLoopChance() { return kSynthIdiomBuiltinLoopChance(); }

bool EmitBuiltinCallArgs(SynthContext& ctx, uint32_t callee, int depth,
                         std::vector<uint8_t>* out) {
  if (!ctx.allow_pure_builtins) {
    return false;
  }
  const BuiltinImportKind kind = ctx.analysis.BuiltinKindOfFunction(callee);
  if (!IsPureCompileTimeBuiltinKind(kind)) {
    Fatal("EmitBuiltinCallArgs: callee is not a pure compile-time builtin");
  }
  const FunctionSigInfo& sig = ctx.analysis.FunctionSig(callee);
  const bool shared = FunctionHasSharedParamOrResult(sig);
  const bool allow_trap = ctx.rng.Chance(kSynthBuiltinTrapChance());
  const int sub_depth = std::max(0, depth);
  const int str_depth =
      ctx.site_loop_depth > 0 ? std::min(sub_depth, 1) : sub_depth;

  if (allow_trap && ctx.rng.Coin()) {
    return EmitGenericFallbackParams(ctx, sig, sub_depth, out);
  }

  {
    RollbackGuard guard(ctx, out);
    bool ok = false;
    switch (kind) {
      case BuiltinImportKind::kStringCast:
      case BuiltinImportKind::kStringLength:
      case BuiltinImportKind::kTextMeasureStringAsUtf8:
      case BuiltinImportKind::kTextEncodeStringToUtf8Array:
        if (sig.params.empty()) {
          Fatal("EmitBuiltinCallArgs: unary string builtin missing parameter");
        }
        ok = EmitValidStringOrFallback(ctx, sig.params[0], shared,
                                       /*require_non_empty=*/false, allow_trap,
                                       str_depth, out, nullptr);
        break;

      case BuiltinImportKind::kStringTest:
        if (sig.params.empty()) {
          Fatal("EmitBuiltinCallArgs: string.test missing parameter");
        }
        if (ctx.rng.Chance(kSynthBuiltinTestNonStringChance())) {
          ok = EmitValue(ctx, sig.params[0], str_depth, out) ||
               EmitNullExtern(ctx, shared, out);
        } else {
          ok = EmitValidStringOrFallback(ctx, sig.params[0], shared,
                                         /*require_non_empty=*/false,
                                         /*allow_trap=*/true, str_depth, out,
                                         nullptr);
        }
        break;

      case BuiltinImportKind::kStringFromCharCode:
        ok = EmitCodeUnitOrByte(ctx, /*is_i8=*/false, /*ascii_only=*/false,
                                sub_depth, out);
        break;

      case BuiltinImportKind::kStringFromCodePoint:
        ok = EmitValidCodePoint(ctx, /*ascii_only=*/false, allow_trap,
                                sub_depth, out);
        break;

      case BuiltinImportKind::kStringCharCodeAt:
      case BuiltinImportKind::kStringCodePointAt: {
        if (sig.params.size() != 2) {
          Fatal("EmitBuiltinCallArgs: string char-at builtin expects 2 params");
        }
        ProducedStringInfo sinfo;
        if (EmitValidString(ctx, shared, /*require_non_empty=*/true,
                            std::numeric_limits<uint32_t>::max(),
                            std::numeric_limits<uint32_t>::max(),
                            /*ascii_only=*/false, str_depth, out, &sinfo)) {
          if (allow_trap) {
            ok = EmitValue(ctx, ValueType::I32(), sub_depth, out);
          } else {
            const uint32_t min_len =
                std::max<uint32_t>(1u, sinfo.min_utf16_len);
            EmitI32Const(ctx, static_cast<int32_t>(ctx.rng.Index(min_len)),
                         out);
            ok = true;
          }
        } else if (allow_trap) {
          ok = EmitGenericFallbackParams(ctx, sig, sub_depth, out);
        }
        break;
      }

      case BuiltinImportKind::kStringConcat:
      case BuiltinImportKind::kStringCompare: {
        if (sig.params.size() != 2) {
          Fatal("EmitBuiltinCallArgs: binary string builtin expects 2 params");
        }
        const int concat_depth =
            kind == BuiltinImportKind::kStringConcat && ctx.site_loop_depth > 0
                ? 0
                : str_depth;
        ok = EmitValidStringOrFallback(ctx, sig.params[0], shared,
                                       /*require_non_empty=*/false, allow_trap,
                                       concat_depth, out, nullptr) &&
             EmitValidStringOrFallback(ctx, sig.params[1], shared,
                                       /*require_non_empty=*/false, allow_trap,
                                       concat_depth, out, nullptr);
        break;
      }

      case BuiltinImportKind::kStringEquals:
        if (sig.params.size() != 2) {
          Fatal("EmitBuiltinCallArgs: string.equals expects 2 params");
        }
        ok = true;
        for (const ValueType& param : sig.params) {
          if (ctx.rng.Chance(kSynthBuiltinTestNonStringChance() * 0.5)) {
            if (!EmitNullExtern(ctx, shared, out)) {
              ok = false;
              break;
            }
          } else if (!EmitValidStringOrFallback(ctx, param, shared,
                                                /*require_non_empty=*/false,
                                                allow_trap, str_depth, out,
                                                nullptr)) {
            ok = false;
            break;
          }
        }
        break;

      case BuiltinImportKind::kStringSubstring:
        if (sig.params.size() != 3) {
          Fatal("EmitBuiltinCallArgs: string.substring expects 3 params");
        }
        if (EmitValidStringOrFallback(ctx, sig.params[0], shared,
                                      /*require_non_empty=*/false, allow_trap,
                                      str_depth, out, nullptr)) {
          if (ctx.rng.Coin()) {
            const uint32_t max_sub = std::min<uint32_t>(MaxArrayLen(), 8u);
            const uint32_t end =
                static_cast<uint32_t>(ctx.rng.Index(max_sub + 1));
            const uint32_t start =
                static_cast<uint32_t>(ctx.rng.Index(end + 1));
            EmitI32Const(ctx, static_cast<int32_t>(start), out);
            EmitI32Const(ctx, static_cast<int32_t>(end), out);
            ok = true;
          } else {
            ok = EmitValue(ctx, ValueType::I32(), sub_depth, out) &&
                 EmitValue(ctx, ValueType::I32(), sub_depth, out);
          }
        }
        break;

      case BuiltinImportKind::kStringFromCharCodeArray:
        ok = EmitArrayReadBuiltinArgs(ctx, sig, shared, /*is_i8=*/false,
                                      str_depth, out);
        break;

      case BuiltinImportKind::kTextDecodeStringFromUtf8Array:
        ok = EmitArrayReadBuiltinArgs(ctx, sig, shared, /*is_i8=*/true,
                                      str_depth, out);
        break;

      case BuiltinImportKind::kStringIntoCharCodeArray:
        ok = EmitArrayWriteBuiltinArgs(ctx, sig, shared, /*is_i8=*/false,
                                       str_depth, out);
        break;

      case BuiltinImportKind::kTextEncodeStringIntoUtf8Array:
        ok = EmitArrayWriteBuiltinArgs(ctx, sig, shared, /*is_i8=*/true,
                                       str_depth, out);
        break;

      case BuiltinImportKind::kNone:
      case BuiltinImportKind::kJsPrototypesConfigureAll:
        Fatal("EmitBuiltinCallArgs: unexpected non-pure builtin kind");
    }

    if (ok) {
      guard.Commit();
      return true;
    }
  }
  if (allow_trap) {
    return EmitGenericFallbackParams(ctx, sig, sub_depth, out);
  }
  return false;
}

bool HasBuiltinValue(const SynthContext& ctx, ValueType type) {
  return !CollectValueBuiltinsCached(ctx, type).empty();
}

bool EmitInnerBuiltin(SynthContext& ctx, ValueType type, int depth,
                      std::vector<uint8_t>* out) {
  std::vector<uint32_t> cands = CollectValueBuiltinsCached(ctx, type);
  while (!cands.empty()) {
    const size_t pick = ctx.rng.Index(cands.size());
    if (EmitBuiltinCall(ctx, cands[pick], depth, out, /*drop_results=*/false)) {
      return true;
    }
    cands.erase(cands.begin() + static_cast<ptrdiff_t>(pick));
  }
  return false;
}

bool HasBuiltinVoid(const SynthContext& ctx) {
  return !CollectAllPureBuiltinsCached(ctx).empty();
}

bool EmitVoidBuiltin(SynthContext& ctx, int depth, std::vector<uint8_t>* out) {
  std::vector<uint32_t> cands = CollectAllPureBuiltinsCached(ctx);
  while (!cands.empty()) {
    const size_t pick = ctx.rng.Index(cands.size());
    if (EmitBuiltinCall(ctx, cands[pick], depth, out, /*drop_results=*/true)) {
      return true;
    }
    cands.erase(cands.begin() + static_cast<ptrdiff_t>(pick));
  }
  return false;
}

}  // namespace detail
}  // namespace wasm
}  // namespace redline
