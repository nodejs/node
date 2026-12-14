// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/wasm/wire_edit.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "experimental/redline/base/log.h"
#include "experimental/redline/wasm/opcodes.h"

namespace redline {
namespace wasm {

namespace {

bool SetError(std::string* error, std::string message) {
  if (error != nullptr) {
    *error = std::move(message);
  }
  return false;
}

bool BuildLocalDeclsWithExtraLocals(std::span<const uint8_t> module_bytes,
                                    const FunctionAnalysis& fn,
                                    std::span<const ValueType> extra_locals,
                                    std::vector<uint8_t>* out_decls,
                                    std::string* error) {
  const uint64_t body_end =
      static_cast<uint64_t>(fn.body_offset) + fn.body_size;
  if (fn.code_offset < fn.body_offset || fn.code_offset > body_end ||
      body_end > module_bytes.size()) {
    return SetError(error, "function local declarations fall outside body");
  }
  const std::span<const uint8_t> orig_decls =
      module_bytes.subspan(fn.body_offset, fn.code_offset - fn.body_offset);
  size_t pos = 0;
  uint32_t orig_groups = 0;
  if (!DecodeU32Leb(orig_decls, &pos, &orig_groups)) {
    return SetError(error, "failed to decode function local group count");
  }

  std::vector<uint8_t> extra_bytes;
  uint32_t extra_groups = 0;
  size_t i = 0;
  while (i < extra_locals.size()) {
    const ValueType t = extra_locals[i];
    size_t run = 1;
    while (i + run < extra_locals.size() && extra_locals[i + run] == t) {
      ++run;
    }
    if (run > std::numeric_limits<uint32_t>::max()) {
      return SetError(error, "local group count overflows uint32");
    }
    EncodeU32Leb(static_cast<uint32_t>(run), &extra_bytes);
    if (!EncodeValueType(t, &extra_bytes, /*allow_extended=*/true)) {
      return SetError(error, "failed to encode extra local value type");
    }
    if (extra_groups == std::numeric_limits<uint32_t>::max()) {
      return SetError(error, "local group count overflows uint32");
    }
    ++extra_groups;
    i += run;
  }
  if (orig_groups > std::numeric_limits<uint32_t>::max() - extra_groups) {
    return SetError(error, "total local group count overflows uint32");
  }

  out_decls->clear();
  out_decls->reserve(orig_decls.size() + extra_bytes.size() + 4);
  EncodeU32Leb(orig_groups + extra_groups, out_decls);
  out_decls->insert(out_decls->end(),
                    orig_decls.begin() + static_cast<ptrdiff_t>(pos),
                    orig_decls.end());
  out_decls->insert(out_decls->end(), extra_bytes.begin(), extra_bytes.end());
  return true;
}

}  // namespace

void EncodeU32Leb(uint32_t value, std::vector<uint8_t>* out) {
  do {
    uint8_t byte = static_cast<uint8_t>(value & 0x7fu);
    value >>= 7;
    if (value != 0) {
      byte |= 0x80u;
    }
    out->push_back(byte);
  } while (value != 0);
}

void EncodeU64Leb(uint64_t value, std::vector<uint8_t>* out) {
  do {
    uint8_t byte = static_cast<uint8_t>(value & 0x7fu);
    value >>= 7;
    if (value != 0) {
      byte |= 0x80u;
    }
    out->push_back(byte);
  } while (value != 0);
}

void EncodeI32Leb(int32_t value, std::vector<uint8_t>* out) {
  bool more = true;
  while (more) {
    uint8_t byte = static_cast<uint8_t>(value & 0x7f);
    value >>= 7;
    const bool sign_bit = (byte & 0x40u) != 0;
    if ((value == 0 && !sign_bit) || (value == -1 && sign_bit)) {
      more = false;
    } else {
      byte |= 0x80u;
    }
    out->push_back(byte);
  }
}

void EncodeI64Leb(int64_t value, std::vector<uint8_t>* out) {
  bool more = true;
  while (more) {
    uint8_t byte = static_cast<uint8_t>(value & 0x7f);
    value >>= 7;
    const bool sign_bit = (byte & 0x40u) != 0;
    if ((value == 0 && !sign_bit) || (value == -1 && sign_bit)) {
      more = false;
    } else {
      byte |= 0x80u;
    }
    out->push_back(byte);
  }
}

bool DecodeU32Leb(std::span<const uint8_t> bytes, size_t* pos, uint32_t* out) {
  uint32_t result = 0;
  uint32_t shift = 0;
  size_t cursor = *pos;
  for (int i = 0; i < 5; ++i) {
    if (cursor >= bytes.size()) {
      return false;
    }
    const uint8_t byte = bytes[cursor++];
    if (i == 4 && (byte & 0xf0u) != 0) {
      return false;
    }
    result |= static_cast<uint32_t>(byte & 0x7fu) << shift;
    if ((byte & 0x80u) == 0) {
      *pos = cursor;
      *out = result;
      return true;
    }
    shift += 7;
  }
  return false;
}

bool DecodeU64Leb(std::span<const uint8_t> bytes, size_t* pos, uint64_t* out) {
  uint64_t result = 0;
  uint32_t shift = 0;
  size_t cursor = *pos;
  for (int i = 0; i < 10; ++i) {
    if (cursor >= bytes.size()) {
      return false;
    }
    const uint8_t byte = bytes[cursor++];
    if (i == 9 && (byte & 0xfeu) != 0) {
      return false;
    }
    result |= static_cast<uint64_t>(byte & 0x7fu) << shift;
    if ((byte & 0x80u) == 0) {
      *pos = cursor;
      *out = result;
      return true;
    }
    shift += 7;
  }
  return false;
}

bool DecodeI32Leb(std::span<const uint8_t> bytes, size_t* pos, int32_t* out) {
  uint64_t result = 0;
  uint32_t shift = 0;
  size_t cursor = *pos;
  for (int i = 0; i < 5; ++i) {
    if (cursor >= bytes.size()) {
      return false;
    }
    const uint8_t byte = bytes[cursor++];
    if (i == 4) {
      if ((byte & 0x80u) != 0) {
        return false;
      }
      // Bits 4..6 of the 5th byte must match bit 3 (the sign bit of int32).
      const uint8_t sign_ext = (byte & 0x08u) != 0 ? 0x70u : 0x00u;
      if ((byte & 0x70u) != sign_ext) {
        return false;
      }
    }
    result |= static_cast<uint64_t>(byte & 0x7fu) << shift;
    shift += 7;
    if ((byte & 0x80u) == 0) {
      if (shift < 32 && (byte & 0x40u) != 0) {
        result |= (~uint64_t{0}) << shift;
      }
      *pos = cursor;
      *out = static_cast<int32_t>(static_cast<uint32_t>(result));
      return true;
    }
  }
  return false;
}

bool DecodeI64Leb(std::span<const uint8_t> bytes, size_t* pos, int64_t* out) {
  uint64_t result = 0;
  uint32_t shift = 0;
  size_t cursor = *pos;
  for (int i = 0; i < 10; ++i) {
    if (cursor >= bytes.size()) {
      return false;
    }
    const uint8_t byte = bytes[cursor++];
    if (i == 9) {
      if ((byte & 0x80u) != 0) {
        return false;
      }
      // Bits 1..6 of the 10th byte must match bit 0 (the sign bit of int64).
      const uint8_t sign_ext = (byte & 0x01u) != 0 ? 0x7eu : 0x00u;
      if ((byte & 0x7eu) != sign_ext) {
        return false;
      }
    }
    result |= static_cast<uint64_t>(byte & 0x7fu) << shift;
    shift += 7;
    if ((byte & 0x80u) == 0) {
      if (shift < 64 && (byte & 0x40u) != 0) {
        result |= (~uint64_t{0}) << shift;
      }
      *pos = cursor;
      *out = static_cast<int64_t>(result);
      return true;
    }
  }
  return false;
}

bool BuildEditedFunctionBody(std::span<const uint8_t> module_bytes,
                             const FunctionAnalysis& fn, uint32_t edit_offset,
                             uint32_t edit_length,
                             std::span<const uint8_t> replacement,
                             std::vector<uint8_t>* out_body,
                             std::span<const ValueType> extra_locals,
                             std::string* error) {
  if (error != nullptr) {
    error->clear();
  }
  const uint64_t body_end =
      static_cast<uint64_t>(fn.body_offset) + fn.body_size;
  if (body_end > module_bytes.size()) {
    return SetError(error, "function body falls outside module bytes");
  }
  const uint64_t edit_end = static_cast<uint64_t>(edit_offset) + edit_length;
  if (edit_offset < fn.body_offset || edit_end > body_end) {
    return SetError(
        error,
        StringPrintf("edit range +%u..+%llu falls outside func #%u body "
                     "+%u..+%llu",
                     edit_offset, static_cast<unsigned long long>(edit_end),
                     fn.index, fn.body_offset,
                     static_cast<unsigned long long>(body_end)));
  }

  std::vector<uint8_t> new_local_decls;
  uint32_t prefix_start = fn.body_offset;
  if (!extra_locals.empty()) {
    if (edit_offset < fn.code_offset) {
      return SetError(error,
                      "cannot add locals when edit overlaps local header");
    }
    if (!BuildLocalDeclsWithExtraLocals(module_bytes, fn, extra_locals,
                                        &new_local_decls, error)) {
      return false;
    }
    prefix_start = fn.code_offset;
  }

  const uint64_t orig_decl_len = prefix_start - fn.body_offset;
  const uint64_t new_body_size =
      new_local_decls.size() +
      static_cast<uint64_t>(fn.body_size - orig_decl_len - edit_length) +
      replacement.size();
  if (new_body_size > std::numeric_limits<uint32_t>::max()) {
    return SetError(error, "edited function body exceeds 32-bit size limit");
  }

  std::vector<uint8_t> body;
  body.reserve(static_cast<size_t>(new_body_size));
  const auto prefix =
      module_bytes.subspan(prefix_start, edit_offset - prefix_start);
  const auto suffix = module_bytes.subspan(
      static_cast<size_t>(edit_end), static_cast<size_t>(body_end - edit_end));
  body.insert(body.end(), new_local_decls.begin(), new_local_decls.end());
  body.insert(body.end(), prefix.begin(), prefix.end());
  body.insert(body.end(), replacement.begin(), replacement.end());
  body.insert(body.end(), suffix.begin(), suffix.end());
  *out_body = std::move(body);
  return true;
}

bool BuildEditedFunctionBody(std::span<const uint8_t> module_bytes,
                             const FunctionAnalysis& fn, uint32_t edit_offset,
                             uint32_t edit_length,
                             std::span<const uint8_t> replacement,
                             std::vector<uint8_t>* out_body, std::string* error,
                             uint32_t extra_i32_locals) {
  std::vector<ValueType> extra_locals(extra_i32_locals, ValueType::I32());
  return BuildEditedFunctionBody(module_bytes, fn, edit_offset, edit_length,
                                 replacement, out_body, extra_locals, error);
}

bool ReplaceFunctionBodyRange(
    std::span<const uint8_t> module_bytes, const ModuleAnalysis& analysis,
    uint32_t function_index, uint32_t edit_offset, uint32_t edit_length,
    std::span<const uint8_t> replacement, std::vector<uint8_t>* out_module,
    std::span<const ValueType> extra_locals, std::string* error) {
  if (error != nullptr) {
    error->clear();
  }
  if (module_bytes.size() != analysis.wire_size) {
    return SetError(
        error,
        StringPrintf("module size %zu does not match analysis wire_size %u",
                     module_bytes.size(), analysis.wire_size));
  }
  const FunctionAnalysis* fn = analysis.FindDefinedFunction(function_index);
  if (fn == nullptr) {
    return SetError(
        error,
        StringPrintf("function #%u is not a defined function", function_index));
  }
  const uint64_t body_end =
      static_cast<uint64_t>(fn->body_offset) + fn->body_size;
  const uint64_t edit_end = static_cast<uint64_t>(edit_offset) + edit_length;
  if (edit_offset < fn->body_offset || edit_end > body_end) {
    return SetError(
        error,
        StringPrintf("edit range +%u..+%llu falls outside func #%u body "
                     "+%u..+%llu",
                     edit_offset, static_cast<unsigned long long>(edit_end),
                     fn->index, fn->body_offset,
                     static_cast<unsigned long long>(body_end)));
  }

  std::vector<uint8_t> new_local_decls;
  uint32_t prefix_start = fn->body_offset;
  if (!extra_locals.empty()) {
    if (edit_offset < fn->code_offset) {
      return SetError(error,
                      "cannot add locals when edit overlaps local header");
    }
    if (!BuildLocalDeclsWithExtraLocals(module_bytes, *fn, extra_locals,
                                        &new_local_decls, error)) {
      return false;
    }
    prefix_start = fn->code_offset;
  }

  // Locate the code section that contains this function body.
  const SectionInfo* code_sec = nullptr;
  for (const SectionInfo& sec : analysis.sections) {
    if (sec.id == kCodeSectionId) {
      const uint64_t sec_payload_end =
          static_cast<uint64_t>(sec.payload_offset) + sec.payload_size;
      if (fn->body_offset >= sec.payload_offset &&
          body_end <= sec_payload_end) {
        code_sec = &sec;
        break;
      }
    }
  }
  if (code_sec == nullptr) {
    return SetError(error, "module has no code section containing the body");
  }
  const size_t sec_payload_end =
      static_cast<size_t>(code_sec->payload_offset) + code_sec->payload_size;
  if (sec_payload_end > module_bytes.size() ||
      code_sec->offset + 1 >= code_sec->payload_offset) {
    return SetError(error, "code section offsets fall outside module bytes");
  }

  // Walk body headers in the code section to locate this body's size LEB128.
  // This handles modules that use padded LEB128 bytes.
  const uint32_t def_idx = function_index - analysis.num_imported_functions;
  size_t cursor = code_sec->payload_offset;
  uint32_t body_count = 0;
  if (!DecodeU32Leb(module_bytes, &cursor, &body_count) ||
      def_idx >= body_count) {
    return SetError(error, "failed to read code section body count");
  }
  size_t old_body_leb_start = 0;
  size_t old_body_leb_end = 0;
  for (uint32_t i = 0; i <= def_idx; ++i) {
    const size_t leb_start = cursor;
    uint32_t declared_size = 0;
    if (!DecodeU32Leb(module_bytes, &cursor, &declared_size)) {
      return SetError(error, "failed to read function body size LEB128");
    }
    if (cursor + declared_size > sec_payload_end) {
      return SetError(error, "function body overflows code section");
    }
    if (i == def_idx) {
      if (cursor != fn->body_offset || declared_size != fn->body_size) {
        return SetError(error,
                        "code section entry does not match analyzed body");
      }
      old_body_leb_start = leb_start;
      old_body_leb_end = cursor;
      break;
    }
    cursor += declared_size;
  }

  const uint64_t orig_decl_len = prefix_start - fn->body_offset;
  const uint64_t new_body_size =
      new_local_decls.size() +
      static_cast<uint64_t>(fn->body_size - orig_decl_len - edit_length) +
      replacement.size();
  if (new_body_size > std::numeric_limits<uint32_t>::max()) {
    return SetError(error, "edited function body exceeds 32-bit size limit");
  }
  std::vector<uint8_t> new_body_leb;
  EncodeU32Leb(static_cast<uint32_t>(new_body_size), &new_body_leb);

  const uint64_t old_entry_bytes =
      static_cast<uint64_t>(old_body_leb_end - old_body_leb_start) +
      fn->body_size;
  const uint64_t new_entry_bytes = new_body_leb.size() + new_body_size;
  if (code_sec->payload_size < old_entry_bytes) {
    return SetError(error, "code section payload smaller than body entry");
  }
  const uint64_t new_sec_payload_size =
      (code_sec->payload_size - old_entry_bytes) + new_entry_bytes;
  if (new_sec_payload_size > std::numeric_limits<uint32_t>::max()) {
    return SetError(error, "edited code section exceeds 32-bit size limit");
  }
  std::vector<uint8_t> new_sec_leb;
  EncodeU32Leb(static_cast<uint32_t>(new_sec_payload_size), &new_sec_leb);

  const size_t old_sec_leb_len =
      code_sec->payload_offset - (code_sec->offset + 1);
  const uint64_t new_total_size =
      (module_bytes.size() - old_sec_leb_len - code_sec->payload_size) +
      new_sec_leb.size() + new_sec_payload_size;
  std::vector<uint8_t> result;
  result.reserve(static_cast<size_t>(new_total_size));

  auto append = [&result](std::span<const uint8_t> slice) {
    result.insert(result.end(), slice.begin(), slice.end());
  };

  // Header, earlier sections, and the code section id byte (`0x0a`).
  append(module_bytes.subspan(0, code_sec->offset + 1));
  // Updated code section payload size LEB128.
  append(new_sec_leb);
  // Code section payload before this body's size LEB128.
  append(module_bytes.subspan(code_sec->payload_offset,
                              old_body_leb_start - code_sec->payload_offset));
  // Updated body size LEB128.
  append(new_body_leb);
  // Updated local declarations when extra locals are appended.
  append(new_local_decls);
  // Function body bytes before the edited range.
  append(module_bytes.subspan(prefix_start, edit_offset - prefix_start));
  // Replacement bytes.
  append(replacement);
  // Remaining bytes of this body, later bodies, and any trailing sections.
  append(module_bytes.subspan(static_cast<size_t>(edit_end)));

  *out_module = std::move(result);
  return true;
}

bool ReplaceFunctionBodyRange(std::span<const uint8_t> module_bytes,
                              const ModuleAnalysis& analysis,
                              uint32_t function_index, uint32_t edit_offset,
                              uint32_t edit_length,
                              std::span<const uint8_t> replacement,
                              std::vector<uint8_t>* out_module,
                              std::string* error, uint32_t extra_i32_locals) {
  std::vector<ValueType> extra_locals(extra_i32_locals, ValueType::I32());
  return ReplaceFunctionBodyRange(module_bytes, analysis, function_index,
                                  edit_offset, edit_length, replacement,
                                  out_module, extra_locals, error);
}

bool ReplaceFunctionBodies(std::span<const uint8_t> module_bytes,
                           const ModuleAnalysis& analysis,
                           std::span<const uint32_t> function_indices,
                           std::span<const uint8_t> replacement,
                           std::vector<uint8_t>* out_module,
                           std::string* error) {
  if (error != nullptr) {
    error->clear();
  }
  if (module_bytes.size() != analysis.wire_size) {
    return SetError(
        error,
        StringPrintf("module size %zu does not match analysis wire_size %u",
                     module_bytes.size(), analysis.wire_size));
  }
  if (function_indices.empty()) {
    return SetError(error, "function_indices is empty");
  }
  if (replacement.size() > std::numeric_limits<uint32_t>::max()) {
    return SetError(error, "replacement body exceeds 32-bit size limit");
  }
  const SectionInfo* code_sec = nullptr;
  for (const SectionInfo& sec : analysis.sections) {
    if (sec.id == kCodeSectionId) {
      code_sec = &sec;
      break;
    }
  }
  if (code_sec == nullptr) {
    return SetError(error, "module has no code section");
  }
  const size_t sec_payload_end =
      static_cast<size_t>(code_sec->payload_offset) + code_sec->payload_size;
  if (sec_payload_end > module_bytes.size() ||
      code_sec->offset + 1 >= code_sec->payload_offset) {
    return SetError(error, "code section offsets fall outside module bytes");
  }

  size_t cursor = code_sec->payload_offset;
  uint32_t body_count = 0;
  if (cursor > sec_payload_end ||
      !DecodeU32Leb(module_bytes, &cursor, &body_count)) {
    return SetError(error, "failed to read code section body count");
  }
  if (body_count != analysis.num_defined_functions ||
      body_count > sec_payload_end - cursor) {
    return SetError(error, "code section body count exceeds remaining bytes");
  }
  std::vector<bool> replace_def(body_count, false);
  for (uint32_t func_index : function_indices) {
    if (analysis.FindDefinedFunction(func_index) == nullptr) {
      return SetError(
          error,
          StringPrintf("function #%u is not a defined function", func_index));
    }
    const uint32_t def_idx = func_index - analysis.num_imported_functions;
    if (def_idx >= body_count) {
      return SetError(error, "defined function index exceeds code body count");
    }
    replace_def[def_idx] = true;
  }

  std::vector<uint8_t> repl_leb;
  EncodeU32Leb(static_cast<uint32_t>(replacement.size()), &repl_leb);

  std::vector<uint8_t> new_payload;
  new_payload.reserve(code_sec->payload_size);
  EncodeU32Leb(body_count, &new_payload);
  for (uint32_t i = 0; i < body_count; ++i) {
    const size_t leb_start = cursor;
    uint32_t declared_size = 0;
    if (!DecodeU32Leb(module_bytes, &cursor, &declared_size)) {
      return SetError(error, "failed to read function body size LEB128");
    }
    if (cursor + declared_size > sec_payload_end) {
      return SetError(error, "function body overflows code section");
    }
    if (replace_def[i]) {
      new_payload.insert(new_payload.end(), repl_leb.begin(), repl_leb.end());
      new_payload.insert(new_payload.end(), replacement.begin(),
                         replacement.end());
    } else {
      const auto entry =
          module_bytes.subspan(leb_start, (cursor - leb_start) + declared_size);
      new_payload.insert(new_payload.end(), entry.begin(), entry.end());
    }
    cursor += declared_size;
  }
  if (cursor != sec_payload_end) {
    return SetError(error, "trailing bytes in code section");
  }
  if (new_payload.size() > std::numeric_limits<uint32_t>::max()) {
    return SetError(error, "edited code section exceeds 32-bit size limit");
  }

  std::vector<uint8_t> new_sec_leb;
  EncodeU32Leb(static_cast<uint32_t>(new_payload.size()), &new_sec_leb);

  std::vector<uint8_t> result;
  result.reserve(code_sec->offset + 1 + new_sec_leb.size() +
                 new_payload.size() + (module_bytes.size() - sec_payload_end));
  auto append = [&result](std::span<const uint8_t> slice) {
    result.insert(result.end(), slice.begin(), slice.end());
  };
  append(module_bytes.subspan(0, code_sec->offset + 1));
  append(new_sec_leb);
  append(new_payload);
  append(module_bytes.subspan(sec_payload_end));

  *out_module = std::move(result);
  return true;
}

bool RemoveSection(std::span<const uint8_t> module_bytes,
                   const ModuleAnalysis& analysis, size_t section_index,
                   std::vector<uint8_t>* out_module, std::string* error) {
  if (error != nullptr) {
    error->clear();
  }
  if (module_bytes.size() != analysis.wire_size) {
    return SetError(
        error,
        StringPrintf("module size %zu does not match analysis wire_size %u",
                     module_bytes.size(), analysis.wire_size));
  }
  if (section_index >= analysis.sections.size()) {
    return SetError(error,
                    StringPrintf("section index %zu out of range (%zu)",
                                 section_index, analysis.sections.size()));
  }
  const SectionInfo& sec = analysis.sections[section_index];
  const uint64_t sec_end = static_cast<uint64_t>(sec.offset) + sec.size;
  if (sec.offset < kWasmHeaderSize || sec.size == 0 ||
      sec_end > module_bytes.size()) {
    return SetError(
        error,
        StringPrintf("section %zu range +%u..+%llu falls outside module bytes",
                     section_index, sec.offset,
                     static_cast<unsigned long long>(sec_end)));
  }

  std::vector<uint8_t> result;
  result.reserve(module_bytes.size() - sec.size);
  result.insert(result.end(), module_bytes.begin(),
                module_bytes.begin() + static_cast<ptrdiff_t>(sec.offset));
  result.insert(result.end(),
                module_bytes.begin() + static_cast<ptrdiff_t>(sec_end),
                module_bytes.end());
  *out_module = std::move(result);
  return true;
}

}  // namespace wasm
}  // namespace redline
