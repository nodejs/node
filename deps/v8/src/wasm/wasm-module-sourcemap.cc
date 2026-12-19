// Copyright 2019 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/wasm/wasm-module-sourcemap.h"

#include <algorithm>
#include <iterator>
#include <limits>
#include <utility>

#include "include/v8-context.h"
#include "include/v8-exception.h"
#include "include/v8-json.h"
#include "include/v8-local-handle.h"
#include "include/v8-object.h"
#include "include/v8-primitive.h"
#include "src/base/numerics/checked_math.h"
#include "src/base/numerics/safe_conversions.h"
#include "src/base/vlq-base64.h"
#include "src/wasm/std-object-sizes.h"

namespace v8 {

class String;

namespace internal {
namespace wasm {

namespace {

bool AddDelta(size_t* value, int32_t delta) {
  // Without overflow builtins, CheckAdd can reject a negative delta before
  // adding it to an unsigned value.
  size_t magnitude = base::SafeUnsignedAbs(delta);
  return (delta < 0 ? base::CheckSub(*value, magnitude)
                    : base::CheckAdd(*value, magnitude))
      .AssignIfValid(value);
}

}  // namespace

WasmModuleSourceMap::WasmModuleSourceMap(v8::Isolate* v8_isolate,
                                         v8::Local<v8::String> src_map_str) {
  if (src_map_str.IsEmpty()) return;
  v8::HandleScope scope(v8_isolate);
  v8::TryCatch try_catch(v8_isolate);
  v8::Local<v8::Context> context = v8::Context::New(v8_isolate);
  if (context.IsEmpty()) return;

  v8::Local<v8::Value> src_map_value;
  if (!v8::JSON::Parse(context, src_map_str).ToLocal(&src_map_value) ||
      !src_map_value->IsObject()) {
    return;
  }
  v8::Local<v8::Object> src_map_obj =
      v8::Local<v8::Object>::Cast(src_map_value);

  v8::Local<v8::Value> version_value, sources_value, mappings_value;
  bool has_valid_version =
      src_map_obj
          ->Get(context, v8::String::NewFromUtf8Literal(v8_isolate, "version"))
          .ToLocal(&version_value) &&
      version_value->IsUint32();
  uint32_t version = 0;
  if (!has_valid_version || !version_value->Uint32Value(context).To(&version) ||
      version != 3u) {
    return;
  }

  bool has_valid_sources =
      src_map_obj
          ->Get(context, v8::String::NewFromUtf8Literal(v8_isolate, "sources"))
          .ToLocal(&sources_value) &&
      sources_value->IsArray();
  if (!has_valid_sources) return;

  v8::Local<v8::Object> sources_arr =
      v8::Local<v8::Object>::Cast(sources_value);
  v8::Local<v8::Value> sources_len_value;
  if (!sources_arr
           ->Get(context, v8::String::NewFromUtf8Literal(v8_isolate, "length"))
           .ToLocal(&sources_len_value)) {
    return;
  }
  uint32_t sources_len = 0;
  if (!sources_len_value->Uint32Value(context).To(&sources_len)) return;

  // NativeModule also caches invalid maps. Keep partial results local.
  std::vector<std::string> filenames;
  for (uint32_t i = 0; i < sources_len; ++i) {
    v8::Local<v8::Value> file_name_value;
    if (!sources_arr->Get(context, i).ToLocal(&file_name_value) ||
        !file_name_value->IsString()) {
      return;
    }
    v8::Local<v8::String> file_name =
        v8::Local<v8::String>::Cast(file_name_value);
    size_t file_name_sz = file_name->Utf8Length(v8_isolate) + 1;
    std::unique_ptr<char[]> file_name_buf(new char[file_name_sz]);
    file_name->WriteUtf8(v8_isolate, file_name_buf.get(), file_name_sz,
                         v8::String::WriteFlags::kNullTerminate);
    filenames.emplace_back(file_name_buf.get());
  }

  bool has_valid_mappings =
      src_map_obj
          ->Get(context, v8::String::NewFromUtf8Literal(v8_isolate, "mappings"))
          .ToLocal(&mappings_value) &&
      mappings_value->IsString();
  if (!has_valid_mappings) return;

  v8::Local<v8::String> mappings = v8::Local<v8::String>::Cast(mappings_value);
  size_t mappings_sz = mappings->Utf8Length(v8_isolate) + 1;
  std::unique_ptr<char[]> mappings_buf(new char[mappings_sz]);
  mappings->WriteUtf8(v8_isolate, mappings_buf.get(), mappings_sz,
                      v8::String::WriteFlags::kNullTerminate);

  if (!DecodeMapping(mappings_buf.get(), filenames.size())) return;
  filenames_ = std::move(filenames);
  valid_ = true;
}

const WasmModuleSourceMap::Mapping* WasmModuleSourceMap::FindMapping(
    size_t wasm_offset) const {
  auto it = std::ranges::upper_bound(mappings_, wasm_offset, {},
                                     &Mapping::generated_offset);
  return it == mappings_.begin() ? nullptr : &*std::prev(it);
}

size_t WasmModuleSourceMap::GetSourceLine(size_t wasm_offset) const {
  const Mapping* mapping = FindMapping(wasm_offset);
  CHECK_NOT_NULL(mapping);
  return mapping->source_line;
}

std::string WasmModuleSourceMap::GetFilename(size_t wasm_offset) const {
  const Mapping* mapping = FindMapping(wasm_offset);
  CHECK_NOT_NULL(mapping);
  return filenames_[mapping->file_index];
}

bool WasmModuleSourceMap::HasSource(size_t start, size_t end) const {
  return !mappings_.empty() && start <= mappings_.back().generated_offset &&
         end > mappings_.front().generated_offset;
}

bool WasmModuleSourceMap::HasValidEntry(size_t start, size_t addr) const {
  const Mapping* mapping = FindMapping(addr);
  return mapping && mapping->generated_offset >= start;
}

bool WasmModuleSourceMap::DecodeMapping(const std::string& s,
                                        size_t num_sources) {
  std::vector<Mapping> mappings;
  size_t pos = 0, gen_col = 0, file_idx = 0, ori_line = 0;
  int32_t qnt = 0;
  bool needs_sort = false;

  while (pos < s.size()) {
    // Skip redundant commas.
    if (s[pos] == ',') {
      ++pos;
      continue;
    }
    if ((qnt = base::VLQBase64Decode(s.c_str(), s.size(), &pos)) ==
        std::numeric_limits<int32_t>::min()) {
      return false;
    }
    if (!AddDelta(&gen_col, qnt)) return false;
    needs_sort |= qnt < 0;
    if ((qnt = base::VLQBase64Decode(s.c_str(), s.size(), &pos)) ==
        std::numeric_limits<int32_t>::min()) {
      return false;
    }
    if (!AddDelta(&file_idx, qnt) || file_idx >= num_sources) return false;
    if ((qnt = base::VLQBase64Decode(s.c_str(), s.size(), &pos)) ==
        std::numeric_limits<int32_t>::min()) {
      return false;
    }
    if (!AddDelta(&ori_line, qnt)) return false;
    // Column number in source file is always 0 in source map generated by
    // Emscripten. We just decode this value without further usage of it.
    if ((qnt = base::VLQBase64Decode(s.c_str(), s.size(), &pos)) ==
        std::numeric_limits<int32_t>::min()) {
      return false;
    }

    if (pos < s.size() && s[pos] != ',') return false;
    pos++;

    mappings.push_back({gen_col, file_idx, ori_line});
  }
  if (needs_sort) {
    // ECMA-426 SortMappings preserves the order of equal offsets. A lookup
    // at a repeated offset uses its last mapping.
    std::ranges::stable_sort(mappings, {}, &Mapping::generated_offset);
  }
  mappings_ = std::move(mappings);
  return true;
}

size_t WasmModuleSourceMap::EstimateCurrentMemoryConsumption() const {
  UPDATE_WHEN_CLASS_CHANGES(WasmModuleSourceMap, 56);
  size_t result = sizeof(WasmModuleSourceMap);
  result += ContentSize(mappings_);
  result += ContentSize(filenames_);
  for (const std::string& s : filenames_) {
    result += s.length();
  }
  return result;
}

}  // namespace wasm
}  // namespace internal
}  // namespace v8
