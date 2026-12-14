// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/wasm/wire_builder.h"

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "experimental/redline/wasm/opcodes.h"
#include "experimental/redline/wasm/values.h"
#include "experimental/redline/wasm/wire_edit.h"

namespace redline {
namespace wasm {

void AppendBytes(std::span<const uint8_t> bytes, std::vector<uint8_t>* out) {
  out->insert(out->end(), bytes.begin(), bytes.end());
}

void AppendOp(uint32_t opcode, std::vector<uint8_t>* out) {
  AppendBytes(EncodeOpcode(opcode), out);
}

void AppendEnd(std::vector<uint8_t>* out) { AppendOp(kOpEnd, out); }

void AppendI32Const(int32_t value, std::vector<uint8_t>* out) {
  AppendOp(kOpI32Const, out);
  EncodeI32Leb(value, out);
}

void AppendI64Const(int64_t value, std::vector<uint8_t>* out) {
  AppendOp(kOpI64Const, out);
  EncodeI64Leb(value, out);
}

void AppendF32Const(float value, std::vector<uint8_t>* out) {
  AppendOp(kOpF32Const, out);
  AppendU32Le(F32ToBits(value), out);
}

void AppendF64Const(double value, std::vector<uint8_t>* out) {
  AppendOp(kOpF64Const, out);
  AppendU64Le(F64ToBits(value), out);
}

void AppendZeroV128Const(std::vector<uint8_t>* out) {
  AppendOp(kOpV128Const, out);
  out->insert(out->end(), kV128Bytes, 0x00);
}

void AppendV128Const(Random& rng, std::span<const double> numbers,
                     std::vector<uint8_t>* out) {
  std::array<uint8_t, kV128Bytes> payload{};
  FillInterestingV128(rng, numbers, &payload);
  AppendOp(kOpV128Const, out);
  AppendBytes(payload, out);
}

void AppendV128ConstI64Pair(Random& rng, std::span<const double> numbers,
                            std::vector<uint8_t>* out) {
  AppendOp(kOpV128Const, out);
  const uint64_t lo = static_cast<uint64_t>(PickInterestingI64(rng, numbers));
  const uint64_t hi = static_cast<uint64_t>(PickInterestingI64(rng, numbers));
  AppendU64Le(lo, out);
  AppendU64Le(hi, out);
}

void AppendMemArgOpcode(uint32_t opcode, uint32_t align_log2,
                        uint32_t mem_index, uint64_t offset,
                        std::vector<uint8_t>* out) {
  MemArgInstruction inst;
  inst.opcode_bytes = EncodeOpcode(opcode);
  inst.align_log2 = align_log2;
  inst.mem_index = mem_index;
  inst.has_mem_index = (mem_index != 0);
  inst.offset = offset;
  AppendBytes(EncodeMemArgInstruction(inst), out);
}

void EncodeUtf8Name(std::string_view name, std::vector<uint8_t>* out) {
  EncodeU32Leb(static_cast<uint32_t>(name.size()), out);
  out->insert(out->end(), name.begin(), name.end());
}

void EncodeExportEntry(std::string_view name, uint8_t kind, uint32_t index,
                       std::vector<uint8_t>* out) {
  EncodeUtf8Name(name, out);
  out->push_back(kind);
  EncodeU32Leb(index, out);
}

void EncodeLimits(bool has_maximum, bool is_shared, bool is_64bit,
                  uint64_t initial, uint64_t maximum,
                  std::vector<uint8_t>* out) {
  const uint8_t flags = (has_maximum ? 0x01u : 0x00u) |
                        (is_shared ? 0x02u : 0x00u) |
                        (is_64bit ? 0x04u : 0x00u);
  out->push_back(flags);
  if (is_64bit) {
    EncodeU64Leb(initial, out);
    if (has_maximum) {
      EncodeU64Leb(maximum, out);
    }
  } else {
    EncodeU32Leb(static_cast<uint32_t>(initial), out);
    if (has_maximum) {
      EncodeU32Leb(static_cast<uint32_t>(maximum), out);
    }
  }
}

void AppendLimits(uint64_t initial, std::optional<uint64_t> maximum,
                  bool is_64bit, bool is_shared, std::vector<uint8_t>* out) {
  EncodeLimits(maximum.has_value(), is_shared, is_64bit, initial,
               maximum.value_or(0), out);
}

bool EncodeFuncTypeBody(std::span<const ValueType> params,
                        std::span<const ValueType> results,
                        std::vector<uint8_t>* out, bool allow_extended) {
  if (out == nullptr) {
    return false;
  }
  const size_t saved = out->size();
  out->push_back(kTypeCodeFunc);
  EncodeU32Leb(static_cast<uint32_t>(params.size()), out);
  for (const ValueType& p : params) {
    if (!EncodeValueType(p, out, allow_extended)) {
      out->resize(saved);
      return false;
    }
  }
  EncodeU32Leb(static_cast<uint32_t>(results.size()), out);
  for (const ValueType& r : results) {
    if (!EncodeValueType(r, out, allow_extended)) {
      out->resize(saved);
      return false;
    }
  }
  return true;
}

bool EncodeStructTypeBody(std::span<const StructFieldInfo> fields,
                          std::vector<uint8_t>* out, bool allow_extended) {
  if (out == nullptr) {
    return false;
  }
  const size_t saved = out->size();
  out->push_back(kTypeCodeStruct);
  EncodeU32Leb(static_cast<uint32_t>(fields.size()), out);
  for (const StructFieldInfo& f : fields) {
    if (!EncodeStorageType(f.type, out, allow_extended)) {
      out->resize(saved);
      return false;
    }
    out->push_back(f.mut ? 0x01 : 0x00);
  }
  return true;
}

bool EncodeCodeEntry(std::span<const ValueType> locals,
                     std::span<const uint8_t> code,
                     std::vector<uint8_t>* out_entry, bool allow_extended) {
  if (out_entry == nullptr) {
    return false;
  }
  std::vector<uint8_t> body;
  EncodeU32Leb(static_cast<uint32_t>(locals.size()), &body);
  for (const ValueType& lt : locals) {
    EncodeU32Leb(1, &body);
    if (!EncodeValueType(lt, &body, allow_extended)) {
      return false;
    }
  }
  AppendBytes(code, &body);
  EncodeU32Leb(static_cast<uint32_t>(body.size()), out_entry);
  AppendBytes(body, out_entry);
  return true;
}

void AppendSection(uint8_t id, std::span<const uint8_t> payload,
                   std::vector<uint8_t>* mod) {
  mod->push_back(id);
  EncodeU32Leb(static_cast<uint32_t>(payload.size()), mod);
  AppendBytes(payload, mod);
}

void AppendCountedSection(uint8_t section_id, uint32_t count,
                          std::span<const uint8_t> body,
                          std::vector<uint8_t>* out) {
  if (count == 0) {
    return;
  }
  std::vector<uint8_t> payload;
  EncodeU32Leb(count, &payload);
  AppendBytes(body, &payload);
  AppendSection(section_id, payload, out);
}

}  // namespace wasm
}  // namespace redline
