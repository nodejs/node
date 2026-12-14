// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/wasm/opcodes.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "experimental/redline/base/log.h"
#include "experimental/redline/wasm/v8_value_type.h"
#include "experimental/redline/wasm/values.h"
#include "experimental/redline/wasm/wire_edit.h"
#include "src/wasm/decoder.h"
#include "src/wasm/function-body-decoder-impl.h"
#include "src/wasm/function-body-decoder.h"
#include "src/wasm/value-type.h"
#include "src/wasm/wasm-constants.h"
#include "src/wasm/wasm-features.h"
#include "src/wasm/wasm-opcodes-inl.h"
#include "src/wasm/wasm-opcodes.h"

namespace redline {
namespace wasm {

namespace {

namespace iw = v8::internal::wasm;

// Flag bits in the `flags_and_align` LEB128 of `MemoryAccessImmediate`
// (`src/wasm/function-body-decoder-impl.h`).
constexpr uint32_t kMemArgHasMemoryIndex = 0x40u;
constexpr uint32_t kMemArgHasMemoryOrder = 0x10u;

const iw::FunctionSig* SafeFixedSignature(uint32_t opcode) {
  switch (opcode) {
    case static_cast<uint32_t>(iw::kExprI32SExtendI8):
    case static_cast<uint32_t>(iw::kExprI32SExtendI16):
      return &iw::impl::kSig_i_i;
    case static_cast<uint32_t>(iw::kExprI64SExtendI8):
    case static_cast<uint32_t>(iw::kExprI64SExtendI16):
    case static_cast<uint32_t>(iw::kExprI64SExtendI32):
      return &iw::impl::kSig_l_l;
    default:
      break;
  }
  // `WasmOpcodes::Signature` only accepts unprefixed, numeric, and SIMD
  // opcodes. Check the full `uint32_t` range so upper bits do not alias
  // prefix 0 in `WasmOpcodes::ExtractPrefix`.
  const bool in_sig_range = opcode <= 0xffu ||
                            (opcode >= 0xfc00u && opcode <= 0xfcffu) ||
                            (opcode >= 0xfd00u && opcode <= 0xfdffu) ||
                            (opcode >= 0xfd100u && opcode <= 0xfd1ffu);
  if (!in_sig_range) {
    return nullptr;
  }
  return iw::WasmOpcodes::Signature(static_cast<iw::WasmOpcode>(opcode));
}

enum class MemArgKind : uint8_t {
  kNone,
  kPlain,
  kSimdLane,
  kAtomic,
};

MemArgKind ClassifyMemArg(uint32_t opcode) {
  switch (static_cast<iw::WasmOpcode>(opcode)) {
#define CASE_PLAIN(name, ...) case iw::kExpr##name:
    FOREACH_LOAD_MEM_OPCODE(CASE_PLAIN)
    FOREACH_STORE_MEM_OPCODE(CASE_PLAIN)
    FOREACH_SIMD_MEM_OPCODE(CASE_PLAIN)
    return MemArgKind::kPlain;
#undef CASE_PLAIN
#define CASE_LANE(name, ...) case iw::kExpr##name:
    FOREACH_SIMD_MEM_1_OPERAND_OPCODE(CASE_LANE)
    return MemArgKind::kSimdLane;
#undef CASE_LANE
#define CASE_ATOMIC(name, ...) case iw::kExpr##name:
    FOREACH_ATOMIC_OPCODE(CASE_ATOMIC)
    return MemArgKind::kAtomic;
#undef CASE_ATOMIC
    default:
      return MemArgKind::kNone;
  }
}

struct OpcodeTable {
  std::vector<OpcodeClass> classes;
  std::unordered_map<uint32_t, size_t> class_by_opcode;
};

OpcodeTable* BuildOpcodeTable() {
  auto* table = new OpcodeTable();
  std::unordered_set<uint32_t> seen;

  auto consider = [&](iw::WasmOpcode op) {
    const uint32_t code = static_cast<uint32_t>(op);
    if (!seen.insert(code).second) {
      return;
    }
    const iw::FunctionSig* sig = SafeFixedSignature(op);
    if (sig == nullptr) {
      return;
    }
    if (!OpcodeHasNoImmediates(code)) {
      return;
    }
    std::vector<ValueType> params;
    params.reserve(sig->parameter_count());
    for (iw::ValueType p : sig->parameters()) {
      params.push_back(ConvertV8ValueType(p));
    }
    std::vector<ValueType> results;
    results.reserve(sig->return_count());
    for (iw::ValueType r : sig->returns()) {
      results.push_back(ConvertV8ValueType(r));
    }
    size_t class_idx = table->classes.size();
    for (size_t i = 0; i < table->classes.size(); ++i) {
      if (table->classes[i].params == params &&
          table->classes[i].results == results) {
        class_idx = i;
        break;
      }
    }
    if (class_idx == table->classes.size()) {
      table->classes.push_back(
          OpcodeClass{std::move(params), std::move(results), {}});
    }
    table->classes[class_idx].opcodes.push_back(code);
    table->class_by_opcode.emplace(code, class_idx);
  };

#define CONSIDER_OPCODE(name, ...) consider(iw::kExpr##name);
  FOREACH_OPCODE(CONSIDER_OPCODE)
#undef CONSIDER_OPCODE

  return table;
}

const OpcodeTable& Table() {
  static const OpcodeTable* kTable = BuildOpcodeTable();
  return *kTable;
}

bool IsDivOrRemOpcode(iw::WasmOpcode op) {
  switch (op) {
    case iw::kExprI32DivS:
    case iw::kExprI32DivU:
    case iw::kExprI32RemS:
    case iw::kExprI32RemU:
    case iw::kExprI64DivS:
    case iw::kExprI64DivU:
    case iw::kExprI64RemS:
    case iw::kExprI64RemU:
      return true;
    default:
      return false;
  }
}

bool IsTrappingTruncOpcode(iw::WasmOpcode op) {
  switch (op) {
    case iw::kExprI32SConvertF32:
    case iw::kExprI32UConvertF32:
    case iw::kExprI32SConvertF64:
    case iw::kExprI32UConvertF64:
    case iw::kExprI64SConvertF32:
    case iw::kExprI64UConvertF32:
    case iw::kExprI64SConvertF64:
    case iw::kExprI64UConvertF64:
      return true;
    default:
      return false;
  }
}

struct SynthOpcodeTable {
  std::vector<SynthOpcode> value_ops;
  std::vector<SynthOpcode> load_ops;
  std::vector<SynthOpcode> store_ops;
  std::vector<SynthAtomicOpcode> atomic_ops;
  std::vector<SynthSimdLaneOpcode> simd_lane_ops;
  std::vector<SynthStringRefOpcode> stringref_ops;
};

uint32_t AtomicAccessSizeLog2(iw::WasmOpcode op) {
  switch (op) {
    case iw::kExprI32AtomicLoad8U:
    case iw::kExprI64AtomicLoad8U:
    case iw::kExprI32AtomicStore8U:
    case iw::kExprI64AtomicStore8U:
    case iw::kExprI32AtomicAdd8U:
    case iw::kExprI64AtomicAdd8U:
    case iw::kExprI32AtomicSub8U:
    case iw::kExprI64AtomicSub8U:
    case iw::kExprI32AtomicAnd8U:
    case iw::kExprI64AtomicAnd8U:
    case iw::kExprI32AtomicOr8U:
    case iw::kExprI64AtomicOr8U:
    case iw::kExprI32AtomicXor8U:
    case iw::kExprI64AtomicXor8U:
    case iw::kExprI32AtomicExchange8U:
    case iw::kExprI64AtomicExchange8U:
    case iw::kExprI32AtomicCompareExchange8U:
    case iw::kExprI64AtomicCompareExchange8U:
      return 0;
    case iw::kExprI32AtomicLoad16U:
    case iw::kExprI64AtomicLoad16U:
    case iw::kExprI32AtomicStore16U:
    case iw::kExprI64AtomicStore16U:
    case iw::kExprI32AtomicAdd16U:
    case iw::kExprI64AtomicAdd16U:
    case iw::kExprI32AtomicSub16U:
    case iw::kExprI64AtomicSub16U:
    case iw::kExprI32AtomicAnd16U:
    case iw::kExprI64AtomicAnd16U:
    case iw::kExprI32AtomicOr16U:
    case iw::kExprI64AtomicOr16U:
    case iw::kExprI32AtomicXor16U:
    case iw::kExprI64AtomicXor16U:
    case iw::kExprI32AtomicExchange16U:
    case iw::kExprI64AtomicExchange16U:
    case iw::kExprI32AtomicCompareExchange16U:
    case iw::kExprI64AtomicCompareExchange16U:
      return 1;
    case iw::kExprAtomicNotify:
    case iw::kExprI32AtomicWait:
    case iw::kExprI32AtomicLoad:
    case iw::kExprI64AtomicLoad32U:
    case iw::kExprI32AtomicStore:
    case iw::kExprI64AtomicStore32U:
    case iw::kExprI32AtomicAdd:
    case iw::kExprI64AtomicAdd32U:
    case iw::kExprI32AtomicSub:
    case iw::kExprI64AtomicSub32U:
    case iw::kExprI32AtomicAnd:
    case iw::kExprI64AtomicAnd32U:
    case iw::kExprI32AtomicOr:
    case iw::kExprI64AtomicOr32U:
    case iw::kExprI32AtomicXor:
    case iw::kExprI64AtomicXor32U:
    case iw::kExprI32AtomicExchange:
    case iw::kExprI64AtomicExchange32U:
    case iw::kExprI32AtomicCompareExchange:
    case iw::kExprI64AtomicCompareExchange32U:
      return 2;
    case iw::kExprI64AtomicWait:
    case iw::kExprI64AtomicLoad:
    case iw::kExprI64AtomicStore:
    case iw::kExprI64AtomicAdd:
    case iw::kExprI64AtomicSub:
    case iw::kExprI64AtomicAnd:
    case iw::kExprI64AtomicOr:
    case iw::kExprI64AtomicXor:
    case iw::kExprI64AtomicExchange:
    case iw::kExprI64AtomicCompareExchange:
      return 3;
    default:
      Fatal("wasm opcodes: unhandled atomic opcode 0x%x",
            static_cast<uint32_t>(op));
  }
}

SynthSimdLaneOpcode MakeSimdLaneOpcode(iw::WasmOpcode op, bool is_replace) {
  SynthSimdLaneOpcode entry;
  entry.opcode = static_cast<uint32_t>(op);
  entry.is_replace = is_replace;
  entry.requires_fp16 = iw::WasmOpcodes::IsFP16SimdOpcode(op);
  switch (op) {
    case iw::kExprI8x16ExtractLaneS:
    case iw::kExprI8x16ExtractLaneU:
    case iw::kExprI8x16ReplaceLane:
      entry.lane_type = ValueType::I32();
      entry.num_lanes = 16;
      break;
    case iw::kExprI16x8ExtractLaneS:
    case iw::kExprI16x8ExtractLaneU:
    case iw::kExprI16x8ReplaceLane:
      entry.lane_type = ValueType::I32();
      entry.num_lanes = 8;
      break;
    case iw::kExprI32x4ExtractLane:
    case iw::kExprI32x4ReplaceLane:
      entry.lane_type = ValueType::I32();
      entry.num_lanes = 4;
      break;
    case iw::kExprI64x2ExtractLane:
    case iw::kExprI64x2ReplaceLane:
      entry.lane_type = ValueType::I64();
      entry.num_lanes = 2;
      break;
    case iw::kExprF32x4ExtractLane:
    case iw::kExprF32x4ReplaceLane:
      entry.lane_type = ValueType::F32();
      entry.num_lanes = 4;
      break;
    case iw::kExprF64x2ExtractLane:
    case iw::kExprF64x2ReplaceLane:
      entry.lane_type = ValueType::F64();
      entry.num_lanes = 2;
      break;
    case iw::kExprF16x8ExtractLane:
    case iw::kExprF16x8ReplaceLane:
      entry.lane_type = ValueType::F32();
      entry.num_lanes = 8;
      break;
    default:
      Fatal("wasm opcodes: unhandled SIMD lane opcode 0x%x",
            static_cast<uint32_t>(op));
  }
  return entry;
}

SynthOpcode MakeSynthOpcode(iw::WasmOpcode op, const iw::FunctionSig* sig,
                            SynthOpKind kind) {
  SynthOpcode entry;
  entry.opcode = static_cast<uint32_t>(op);
  entry.kind = kind;
  entry.requires_fp16 = iw::WasmOpcodes::IsFP16SimdOpcode(op) ||
                        op == iw::kExprF32LoadMemF16 ||
                        op == iw::kExprF32StoreMemF16;
  entry.is_div_or_rem = IsDivOrRemOpcode(op);
  entry.is_trapping_trunc = IsTrappingTruncOpcode(op);
  entry.params.reserve(sig->parameter_count());
  for (iw::ValueType p : sig->parameters()) {
    entry.params.push_back(ConvertV8ValueType(p));
  }
  entry.results.reserve(sig->return_count());
  for (iw::ValueType r : sig->returns()) {
    entry.results.push_back(ConvertV8ValueType(r));
  }
  return entry;
}

SynthOpcodeTable* BuildSynthOpcodeTable() {
  auto* table = new SynthOpcodeTable();
  std::unordered_set<uint32_t> seen;

  auto add_value = [&](iw::WasmOpcode op, const iw::FunctionSig* sig,
                       SynthOpKind kind, bool require_zero_imm) {
    const uint32_t code = static_cast<uint32_t>(op);
    if (!seen.insert(code).second) {
      return;
    }
    if (require_zero_imm && !OpcodeHasNoImmediates(code)) {
      return;
    }
    if (sig->return_count() != 1) {
      return;
    }
    table->value_ops.push_back(MakeSynthOpcode(op, sig, kind));
  };

  auto add_mem = [&](iw::WasmOpcode op, const iw::FunctionSig* sig,
                     SynthOpKind kind) {
    const uint32_t code = static_cast<uint32_t>(op);
    if (!seen.insert(code).second) {
      return;
    }
    SynthOpcode entry = MakeSynthOpcode(op, sig, kind);
    if (entry.results.size() == 1) {
      table->load_ops.push_back(std::move(entry));
    } else if (entry.results.empty()) {
      table->store_ops.push_back(std::move(entry));
    }
  };

#define ADD_ZERO_IMM(name, binary, sig, ...)                               \
  add_value(iw::kExpr##name, &iw::impl::kSig_##sig, SynthOpKind::kZeroImm, \
            false);
  FOREACH_SIMPLE_OPCODE(ADD_ZERO_IMM)
  FOREACH_SIGN_EXTENSION_OPCODE(ADD_ZERO_IMM)
  FOREACH_SIMD_0_OPERAND_OPCODE(ADD_ZERO_IMM)
#undef ADD_ZERO_IMM

#define ADD_NUMERIC_ZERO_IMM(name, binary, sig, ...)                       \
  add_value(iw::kExpr##name, &iw::impl::kSig_##sig, SynthOpKind::kZeroImm, \
            true);
  FOREACH_NUMERIC_OPCODE_WITH_SIG(ADD_NUMERIC_ZERO_IMM)
#undef ADD_NUMERIC_ZERO_IMM

#define ADD_SHUFFLE(name, binary, sig, ...)                                    \
  add_value(iw::kExpr##name, &iw::impl::kSig_##sig, SynthOpKind::kSimdShuffle, \
            false);
  FOREACH_SIMD_MASK_OPERAND_OPCODE(ADD_SHUFFLE)
#undef ADD_SHUFFLE

#define ADD_MEM(name, binary, sig, ...) \
  add_mem(iw::kExpr##name, &iw::impl::kSig_##sig, SynthOpKind::kMemArg);
  FOREACH_LOAD_MEM_OPCODE(ADD_MEM)
  FOREACH_STORE_MEM_OPCODE(ADD_MEM)
  FOREACH_SIMD_MEM_OPCODE(ADD_MEM)
#undef ADD_MEM

#define ADD_MEM_LANE(name, binary, sig, ...) \
  add_mem(iw::kExpr##name, &iw::impl::kSig_##sig, SynthOpKind::kMemArgLane);
  FOREACH_SIMD_MEM_1_OPERAND_OPCODE(ADD_MEM_LANE)
#undef ADD_MEM_LANE

  auto add_atomic = [&](iw::WasmOpcode op) {
    const iw::FunctionSig* sig32 =
        iw::WasmOpcodes::SignatureForAtomicOp(op, false);
    const iw::FunctionSig* sig64 =
        iw::WasmOpcodes::SignatureForAtomicOp(op, true);
    if (sig32 == nullptr || sig64 == nullptr) {
      return;
    }
    SynthAtomicOpcode entry;
    entry.opcode = static_cast<uint32_t>(op);
    entry.access_size_log2 = AtomicAccessSizeLog2(op);
    entry.is_wait =
        (op == iw::kExprI32AtomicWait || op == iw::kExprI64AtomicWait);
    entry.is_notify = (op == iw::kExprAtomicNotify);
    entry.is_store = (sig32->return_count() == 0);
    for (iw::ValueType p : sig32->parameters()) {
      entry.params32.push_back(ConvertV8ValueType(p));
    }
    for (iw::ValueType p : sig64->parameters()) {
      entry.params64.push_back(ConvertV8ValueType(p));
    }
    for (iw::ValueType r : sig32->returns()) {
      entry.results.push_back(ConvertV8ValueType(r));
    }
    table->atomic_ops.push_back(std::move(entry));
  };
#define ADD_ATOMIC(name, ...) add_atomic(iw::kExpr##name);
  FOREACH_ATOMIC_OPCODE(ADD_ATOMIC)
#undef ADD_ATOMIC

#define ADD_SIMD_EXTRACT(name, ...) \
  table->simd_lane_ops.push_back(MakeSimdLaneOpcode(iw::kExpr##name, false));
  FOREACH_SIMD_1_OPERAND_1_PARAM_OPCODE(ADD_SIMD_EXTRACT)
#undef ADD_SIMD_EXTRACT

#define ADD_SIMD_REPLACE(name, ...) \
  table->simd_lane_ops.push_back(MakeSimdLaneOpcode(iw::kExpr##name, true));
  FOREACH_SIMD_1_OPERAND_2_PARAM_OPCODE(ADD_SIMD_REPLACE)
#undef ADD_SIMD_REPLACE

  const ValueType kStrNull =
      ValueType::AbstractRef(ValueTypeKind::kStringRef, true);
  const ValueType kStrNonNull =
      ValueType::AbstractRef(ValueTypeKind::kStringRef, false);
  const ValueType kViewWtf8 =
      ValueType::AbstractRef(ValueTypeKind::kStringViewWtf8, false);
  const ValueType kViewWtf16 =
      ValueType::AbstractRef(ValueTypeKind::kStringViewWtf16, false);
  const ValueType kViewIter =
      ValueType::AbstractRef(ValueTypeKind::kStringViewIter, false);
  const ValueType kArrRef =
      ValueType::AbstractRef(ValueTypeKind::kArrayRef, false);
  const ValueType kI32 = ValueType::I32();

  auto push_str = [&](iw::WasmOpcode op, StringRefImmKind imm,
                      StringRefArrayKind arr, bool arr_write, bool trap_utf8,
                      bool nullable_res, bool two_i32, int8_t mem_param,
                      int8_t arr_param, std::vector<ValueType> params,
                      std::vector<ValueType> results) {
    table->stringref_ops.push_back(SynthStringRefOpcode{
        static_cast<uint32_t>(op), imm, arr, arr_write, trap_utf8, nullable_res,
        two_i32, mem_param, arr_param, std::move(params), std::move(results)});
  };
  auto push_str_mem_new = [&](iw::WasmOpcode op, bool trap_utf8,
                              bool nullable_res) {
    push_str(op, StringRefImmKind::kMemory, StringRefArrayKind::kNone, false,
             trap_utf8, nullable_res, false, 0, -1, {kI32, kI32},
             {nullable_res ? kStrNull : kStrNonNull});
  };
  auto push_str_mem_enc = [&](iw::WasmOpcode op) {
    push_str(op, StringRefImmKind::kMemory, StringRefArrayKind::kNone, false,
             false, false, false, 1, -1, {kStrNull, kI32}, {kI32});
  };
  auto push_str_view_enc = [&](iw::WasmOpcode op) {
    push_str(op, StringRefImmKind::kMemory, StringRefArrayKind::kNone, false,
             false, false, true, 1, -1, {kViewWtf8, kI32, kI32, kI32},
             {kI32, kI32});
  };
  auto push_str_arr_new = [&](iw::WasmOpcode op, StringRefArrayKind arr,
                              bool trap_utf8, bool nullable_res) {
    push_str(op, StringRefImmKind::kNone, arr, false, trap_utf8, nullable_res,
             false, -1, 0, {kArrRef, kI32, kI32},
             {nullable_res ? kStrNull : kStrNonNull});
  };
  auto push_str_arr_enc = [&](iw::WasmOpcode op, StringRefArrayKind arr) {
    push_str(op, StringRefImmKind::kNone, arr, true, false, false, false, -1, 1,
             {kStrNull, kArrRef, kI32}, {kI32});
  };

  push_str_mem_new(iw::kExprStringNewUtf8, true, false);
  push_str_mem_new(iw::kExprStringNewUtf8Try, false, true);
  push_str_mem_new(iw::kExprStringNewLossyUtf8, false, false);
  push_str_mem_new(iw::kExprStringNewWtf8, true, false);
  push_str_mem_new(iw::kExprStringNewWtf16, false, false);
  push_str(iw::kExprStringConst, StringRefImmKind::kStringConst,
           StringRefArrayKind::kNone, false, false, false, false, -1, -1, {},
           {kStrNonNull});
  push_str(iw::kExprStringMeasureUtf8, StringRefImmKind::kNone,
           StringRefArrayKind::kNone, false, false, false, false, -1, -1,
           {kStrNull}, {kI32});
  push_str(iw::kExprStringMeasureWtf8, StringRefImmKind::kNone,
           StringRefArrayKind::kNone, false, false, false, false, -1, -1,
           {kStrNull}, {kI32});
  push_str(iw::kExprStringMeasureWtf16, StringRefImmKind::kNone,
           StringRefArrayKind::kNone, false, false, false, false, -1, -1,
           {kStrNull}, {kI32});
  push_str_mem_enc(iw::kExprStringEncodeUtf8);
  push_str_mem_enc(iw::kExprStringEncodeLossyUtf8);
  push_str_mem_enc(iw::kExprStringEncodeWtf8);
  push_str_mem_enc(iw::kExprStringEncodeWtf16);
  push_str(iw::kExprStringConcat, StringRefImmKind::kNone,
           StringRefArrayKind::kNone, false, false, false, false, -1, -1,
           {kStrNull, kStrNull}, {kStrNonNull});
  push_str(iw::kExprStringEq, StringRefImmKind::kNone,
           StringRefArrayKind::kNone, false, false, false, false, -1, -1,
           {kStrNull, kStrNull}, {kI32});
  push_str(iw::kExprStringIsUSVSequence, StringRefImmKind::kNone,
           StringRefArrayKind::kNone, false, false, false, false, -1, -1,
           {kStrNull}, {kI32});
  push_str(iw::kExprStringAsWtf8, StringRefImmKind::kNone,
           StringRefArrayKind::kNone, false, false, false, false, -1, -1,
           {kStrNull}, {kViewWtf8});
  push_str(iw::kExprStringViewWtf8Advance, StringRefImmKind::kNone,
           StringRefArrayKind::kNone, false, false, false, false, -1, -1,
           {kViewWtf8, kI32, kI32}, {kI32});
  push_str_view_enc(iw::kExprStringViewWtf8EncodeUtf8);
  push_str_view_enc(iw::kExprStringViewWtf8EncodeLossyUtf8);
  push_str_view_enc(iw::kExprStringViewWtf8EncodeWtf8);
  push_str(iw::kExprStringViewWtf8Slice, StringRefImmKind::kNone,
           StringRefArrayKind::kNone, false, false, false, false, -1, -1,
           {kViewWtf8, kI32, kI32}, {kStrNonNull});
  push_str(iw::kExprStringAsWtf16, StringRefImmKind::kNone,
           StringRefArrayKind::kNone, false, false, false, false, -1, -1,
           {kStrNull}, {kViewWtf16});
  push_str(iw::kExprStringViewWtf16Length, StringRefImmKind::kNone,
           StringRefArrayKind::kNone, false, false, false, false, -1, -1,
           {kViewWtf16}, {kI32});
  push_str(iw::kExprStringViewWtf16GetCodeunit, StringRefImmKind::kNone,
           StringRefArrayKind::kNone, false, false, false, false, -1, -1,
           {kViewWtf16, kI32}, {kI32});
  push_str(iw::kExprStringViewWtf16Encode, StringRefImmKind::kMemory,
           StringRefArrayKind::kNone, false, false, false, false, 1, -1,
           {kViewWtf16, kI32, kI32, kI32}, {kI32});
  push_str(iw::kExprStringViewWtf16Slice, StringRefImmKind::kNone,
           StringRefArrayKind::kNone, false, false, false, false, -1, -1,
           {kViewWtf16, kI32, kI32}, {kStrNonNull});
  push_str(iw::kExprStringAsIter, StringRefImmKind::kNone,
           StringRefArrayKind::kNone, false, false, false, false, -1, -1,
           {kStrNull}, {kViewIter});
  push_str(iw::kExprStringViewIterNext, StringRefImmKind::kNone,
           StringRefArrayKind::kNone, false, false, false, false, -1, -1,
           {kViewIter}, {kI32});
  push_str(iw::kExprStringViewIterAdvance, StringRefImmKind::kNone,
           StringRefArrayKind::kNone, false, false, false, false, -1, -1,
           {kViewIter, kI32}, {kI32});
  push_str(iw::kExprStringViewIterRewind, StringRefImmKind::kNone,
           StringRefArrayKind::kNone, false, false, false, false, -1, -1,
           {kViewIter, kI32}, {kI32});
  push_str(iw::kExprStringViewIterSlice, StringRefImmKind::kNone,
           StringRefArrayKind::kNone, false, false, false, false, -1, -1,
           {kViewIter, kI32}, {kStrNonNull});
  push_str(iw::kExprStringCompare, StringRefImmKind::kNone,
           StringRefArrayKind::kNone, false, false, false, false, -1, -1,
           {kStrNull, kStrNull}, {kI32});
  push_str(iw::kExprStringFromCodePoint, StringRefImmKind::kNone,
           StringRefArrayKind::kNone, false, false, false, false, -1, -1,
           {kI32}, {kStrNonNull});
  push_str(iw::kExprStringHash, StringRefImmKind::kNone,
           StringRefArrayKind::kNone, false, false, false, false, -1, -1,
           {kStrNull}, {kI32});
  push_str_arr_new(iw::kExprStringNewUtf8Array, StringRefArrayKind::kI8, true,
                   false);
  push_str_arr_new(iw::kExprStringNewWtf16Array, StringRefArrayKind::kI16,
                   false, false);
  push_str_arr_new(iw::kExprStringNewLossyUtf8Array, StringRefArrayKind::kI8,
                   false, false);
  push_str_arr_new(iw::kExprStringNewWtf8Array, StringRefArrayKind::kI8, true,
                   false);
  push_str_arr_new(iw::kExprStringNewUtf8ArrayTry, StringRefArrayKind::kI8,
                   false, true);
  push_str_arr_enc(iw::kExprStringEncodeUtf8Array, StringRefArrayKind::kI8);
  push_str_arr_enc(iw::kExprStringEncodeWtf16Array, StringRefArrayKind::kI16);
  push_str_arr_enc(iw::kExprStringEncodeLossyUtf8Array,
                   StringRefArrayKind::kI8);
  push_str_arr_enc(iw::kExprStringEncodeWtf8Array, StringRefArrayKind::kI8);

  return table;
}

const SynthOpcodeTable& SynthTable() {
  static const SynthOpcodeTable* kSynthTable = BuildSynthOpcodeTable();
  return *kSynthTable;
}

bool SupportsSharedAbstractHeap(ValueTypeKind kind) {
  switch (kind) {
    case ValueTypeKind::kAnyRef:
    case ValueTypeKind::kEqRef:
    case ValueTypeKind::kI31Ref:
    case ValueTypeKind::kStructRef:
    case ValueTypeKind::kArrayRef:
    case ValueTypeKind::kNoneRef:
    case ValueTypeKind::kExternRef:
    case ValueTypeKind::kNoExternRef:
    case ValueTypeKind::kWaitqueueRef:
    case ValueTypeKind::kNoWaitqueueRef:
      return true;
    default:
      return false;
  }
}

bool AbstractHeapTypeCode(ValueTypeKind kind, uint8_t* code,
                          bool allow_extended = false) {
  switch (kind) {
    case ValueTypeKind::kFuncRef:
      *code = iw::kFuncRefCode;
      return true;
    case ValueTypeKind::kExternRef:
      *code = iw::kExternRefCode;
      return true;
    case ValueTypeKind::kAnyRef:
      *code = iw::kAnyRefCode;
      return true;
    case ValueTypeKind::kEqRef:
      *code = iw::kEqRefCode;
      return true;
    case ValueTypeKind::kI31Ref:
      *code = iw::kI31RefCode;
      return true;
    case ValueTypeKind::kStructRef:
      *code = iw::kStructRefCode;
      return true;
    case ValueTypeKind::kArrayRef:
      *code = iw::kArrayRefCode;
      return true;
    case ValueTypeKind::kExnRef:
      *code = iw::kExnRefCode;
      return true;
    case ValueTypeKind::kNoneRef:
      *code = iw::kNoneCode;
      return true;
    case ValueTypeKind::kNoFuncRef:
      *code = iw::kNoFuncCode;
      return true;
    case ValueTypeKind::kNoExternRef:
      *code = iw::kNoExternCode;
      return true;
    case ValueTypeKind::kNoExnRef:
      *code = iw::kNoExnCode;
      return true;
    case ValueTypeKind::kStringRef:
      *code = iw::kStringRefCode;
      return true;
    case ValueTypeKind::kContRef:
      if (!allow_extended) return false;
      *code = iw::kContRefCode;
      return true;
    case ValueTypeKind::kNoContRef:
      if (!allow_extended) return false;
      *code = iw::kNoContCode;
      return true;
    case ValueTypeKind::kWaitqueueRef:
      if (!allow_extended) return false;
      *code = iw::kWaitqueueRefCode;
      return true;
    case ValueTypeKind::kNoWaitqueueRef:
      if (!allow_extended) return false;
      *code = iw::kNoWaitqueueCode;
      return true;
    default:
      return false;
  }
}

bool StringViewValueTypeCode(ValueTypeKind kind, uint8_t* code) {
  switch (kind) {
    case ValueTypeKind::kStringViewWtf8:
      *code = iw::kStringViewWtf8Code;
      return true;
    case ValueTypeKind::kStringViewWtf16:
      *code = iw::kStringViewWtf16Code;
      return true;
    case ValueTypeKind::kStringViewIter:
      *code = iw::kStringViewIterCode;
      return true;
    default:
      return false;
  }
}

bool NumericValueTypeCode(ValueTypeKind kind, uint8_t* code) {
  switch (kind) {
    case ValueTypeKind::kI32:
      *code = iw::kI32Code;
      return true;
    case ValueTypeKind::kI64:
      *code = iw::kI64Code;
      return true;
    case ValueTypeKind::kF32:
      *code = iw::kF32Code;
      return true;
    case ValueTypeKind::kF64:
      *code = iw::kF64Code;
      return true;
    case ValueTypeKind::kV128:
      *code = iw::kS128Code;
      return true;
    default:
      return false;
  }
}

}  // namespace

const uint32_t kOpUnreachable = static_cast<uint32_t>(iw::kExprUnreachable);
const uint32_t kOpNop = static_cast<uint32_t>(iw::kExprNop);
const uint32_t kOpBlock = static_cast<uint32_t>(iw::kExprBlock);
const uint32_t kOpLoop = static_cast<uint32_t>(iw::kExprLoop);
const uint32_t kOpIf = static_cast<uint32_t>(iw::kExprIf);
const uint32_t kOpElse = static_cast<uint32_t>(iw::kExprElse);
const uint32_t kOpEnd = static_cast<uint32_t>(iw::kExprEnd);
const uint32_t kOpBr = static_cast<uint32_t>(iw::kExprBr);
const uint32_t kOpBrIf = static_cast<uint32_t>(iw::kExprBrIf);
const uint32_t kOpBrTable = static_cast<uint32_t>(iw::kExprBrTable);
const uint32_t kOpReturn = static_cast<uint32_t>(iw::kExprReturn);
const uint32_t kOpCall = static_cast<uint32_t>(iw::kExprCallFunction);
const uint32_t kOpCallIndirect = static_cast<uint32_t>(iw::kExprCallIndirect);
const uint32_t kOpReturnCall = static_cast<uint32_t>(iw::kExprReturnCall);
const uint32_t kOpReturnCallIndirect =
    static_cast<uint32_t>(iw::kExprReturnCallIndirect);
const uint32_t kOpCallRef = static_cast<uint32_t>(iw::kExprCallRef);
const uint32_t kOpReturnCallRef = static_cast<uint32_t>(iw::kExprReturnCallRef);
const uint32_t kOpThrow = static_cast<uint32_t>(iw::kExprThrow);
const uint32_t kOpThrowRef = static_cast<uint32_t>(iw::kExprThrowRef);
const uint32_t kOpTryTable = static_cast<uint32_t>(iw::kExprTryTable);
const uint32_t kOpTry = static_cast<uint32_t>(iw::kExprTry);
const uint32_t kOpCatch = static_cast<uint32_t>(iw::kExprCatch);
const uint32_t kOpCatchAll = static_cast<uint32_t>(iw::kExprCatchAll);
const uint32_t kOpDelegate = static_cast<uint32_t>(iw::kExprDelegate);
const uint32_t kOpRethrow = static_cast<uint32_t>(iw::kExprRethrow);
const uint32_t kOpBrOnNull = static_cast<uint32_t>(iw::kExprBrOnNull);
const uint32_t kOpBrOnNonNull = static_cast<uint32_t>(iw::kExprBrOnNonNull);
const uint32_t kOpDrop = static_cast<uint32_t>(iw::kExprDrop);
const uint32_t kOpSelect = static_cast<uint32_t>(iw::kExprSelect);
const uint32_t kOpSelectWithType =
    static_cast<uint32_t>(iw::kExprSelectWithType);
const uint32_t kOpLocalGet = static_cast<uint32_t>(iw::kExprLocalGet);
const uint32_t kOpLocalSet = static_cast<uint32_t>(iw::kExprLocalSet);
const uint32_t kOpLocalTee = static_cast<uint32_t>(iw::kExprLocalTee);
const uint32_t kOpGlobalGet = static_cast<uint32_t>(iw::kExprGlobalGet);
const uint32_t kOpGlobalSet = static_cast<uint32_t>(iw::kExprGlobalSet);
const uint32_t kOpI32Const = static_cast<uint32_t>(iw::kExprI32Const);
const uint32_t kOpI64Const = static_cast<uint32_t>(iw::kExprI64Const);
const uint32_t kOpF32Const = static_cast<uint32_t>(iw::kExprF32Const);
const uint32_t kOpF64Const = static_cast<uint32_t>(iw::kExprF64Const);
const uint32_t kOpV128Const = static_cast<uint32_t>(iw::kExprS128Const);
const uint32_t kOpRefNull = static_cast<uint32_t>(iw::kExprRefNull);
const uint32_t kOpRefIsNull = static_cast<uint32_t>(iw::kExprRefIsNull);
const uint32_t kOpRefFunc = static_cast<uint32_t>(iw::kExprRefFunc);
const uint32_t kOpRefEq = static_cast<uint32_t>(iw::kExprRefEq);
const uint32_t kOpRefAsNonNull = static_cast<uint32_t>(iw::kExprRefAsNonNull);
const uint32_t kOpI32Eqz = static_cast<uint32_t>(iw::kExprI32Eqz);
const uint32_t kOpI32Eq = static_cast<uint32_t>(iw::kExprI32Eq);
const uint32_t kOpI32Ne = static_cast<uint32_t>(iw::kExprI32Ne);
const uint32_t kOpI32LtS = static_cast<uint32_t>(iw::kExprI32LtS);
const uint32_t kOpI32LtU = static_cast<uint32_t>(iw::kExprI32LtU);
const uint32_t kOpI32GtS = static_cast<uint32_t>(iw::kExprI32GtS);
const uint32_t kOpI32GtU = static_cast<uint32_t>(iw::kExprI32GtU);
const uint32_t kOpI32LeS = static_cast<uint32_t>(iw::kExprI32LeS);
const uint32_t kOpI32LeU = static_cast<uint32_t>(iw::kExprI32LeU);
const uint32_t kOpI32GeS = static_cast<uint32_t>(iw::kExprI32GeS);
const uint32_t kOpI32GeU = static_cast<uint32_t>(iw::kExprI32GeU);
const uint32_t kOpI32Clz = static_cast<uint32_t>(iw::kExprI32Clz);
const uint32_t kOpI32Add = static_cast<uint32_t>(iw::kExprI32Add);
const uint32_t kOpI32Sub = static_cast<uint32_t>(iw::kExprI32Sub);
const uint32_t kOpI32Mul = static_cast<uint32_t>(iw::kExprI32Mul);
const uint32_t kOpI32DivS = static_cast<uint32_t>(iw::kExprI32DivS);
const uint32_t kOpI32RemU = static_cast<uint32_t>(iw::kExprI32RemU);
const uint32_t kOpI32And = static_cast<uint32_t>(iw::kExprI32And);
const uint32_t kOpI32Or = static_cast<uint32_t>(iw::kExprI32Ior);
const uint32_t kOpI32Xor = static_cast<uint32_t>(iw::kExprI32Xor);
const uint32_t kOpI32Shl = static_cast<uint32_t>(iw::kExprI32Shl);
const uint32_t kOpI32ShrS = static_cast<uint32_t>(iw::kExprI32ShrS);
const uint32_t kOpI32ShrU = static_cast<uint32_t>(iw::kExprI32ShrU);
const uint32_t kOpI64Add = static_cast<uint32_t>(iw::kExprI64Add);
const uint32_t kOpI64Sub = static_cast<uint32_t>(iw::kExprI64Sub);
const uint32_t kOpI64Mul = static_cast<uint32_t>(iw::kExprI64Mul);
const uint32_t kOpI64DivS = static_cast<uint32_t>(iw::kExprI64DivS);
const uint32_t kOpI64RemS = static_cast<uint32_t>(iw::kExprI64RemS);
const uint32_t kOpI64And = static_cast<uint32_t>(iw::kExprI64And);
const uint32_t kOpI64Or = static_cast<uint32_t>(iw::kExprI64Ior);
const uint32_t kOpI64Xor = static_cast<uint32_t>(iw::kExprI64Xor);
const uint32_t kOpI64Shl = static_cast<uint32_t>(iw::kExprI64Shl);
const uint32_t kOpI64ShrS = static_cast<uint32_t>(iw::kExprI64ShrS);
const uint32_t kOpI64ShrU = static_cast<uint32_t>(iw::kExprI64ShrU);
const uint32_t kOpI64Rol = static_cast<uint32_t>(iw::kExprI64Rol);
const uint32_t kOpI64Ror = static_cast<uint32_t>(iw::kExprI64Ror);
const uint32_t kOpI32LoadMem = static_cast<uint32_t>(iw::kExprI32LoadMem);
const uint32_t kOpI32LoadMem8U = static_cast<uint32_t>(iw::kExprI32LoadMem8U);
const uint32_t kOpI64LoadMem = static_cast<uint32_t>(iw::kExprI64LoadMem);
const uint32_t kOpF64LoadMem = static_cast<uint32_t>(iw::kExprF64LoadMem);
const uint32_t kOpI32StoreMem = static_cast<uint32_t>(iw::kExprI32StoreMem);
const uint32_t kOpI32StoreMem8 = static_cast<uint32_t>(iw::kExprI32StoreMem8);
const uint32_t kOpI32StoreMem16 = static_cast<uint32_t>(iw::kExprI32StoreMem16);
const uint32_t kOpI64StoreMem = static_cast<uint32_t>(iw::kExprI64StoreMem);
const uint32_t kOpI64StoreMem8 = static_cast<uint32_t>(iw::kExprI64StoreMem8);
const uint32_t kOpI64StoreMem16 = static_cast<uint32_t>(iw::kExprI64StoreMem16);
const uint32_t kOpI64StoreMem32 = static_cast<uint32_t>(iw::kExprI64StoreMem32);
const uint32_t kOpF32StoreMem = static_cast<uint32_t>(iw::kExprF32StoreMem);
const uint32_t kOpF64StoreMem = static_cast<uint32_t>(iw::kExprF64StoreMem);
const uint32_t kOpS128LoadMem = static_cast<uint32_t>(iw::kExprS128LoadMem);
const uint32_t kOpS128Load8x8S = static_cast<uint32_t>(iw::kExprS128Load8x8S);
const uint32_t kOpS128Load32Splat =
    static_cast<uint32_t>(iw::kExprS128Load32Splat);
const uint32_t kOpS128StoreMem = static_cast<uint32_t>(iw::kExprS128StoreMem);
const uint32_t kOpS128And = static_cast<uint32_t>(iw::kExprS128And);
const uint32_t kOpS128Xor = static_cast<uint32_t>(iw::kExprS128Xor);
const uint32_t kOpI16x8Add = static_cast<uint32_t>(iw::kExprI16x8Add);
const uint32_t kOpI32x4Add = static_cast<uint32_t>(iw::kExprI32x4Add);
const uint32_t kOpF32x4Add = static_cast<uint32_t>(iw::kExprF32x4Add);
const uint32_t kOpI8x16Shuffle = static_cast<uint32_t>(iw::kExprI8x16Shuffle);
const uint32_t kOpI32x4ExtractLane =
    static_cast<uint32_t>(iw::kExprI32x4ExtractLane);
const uint32_t kOpI16x8SConvertI8x16Low =
    static_cast<uint32_t>(iw::kExprI16x8SConvertI8x16Low);
const uint32_t kOpI32x4ExtMulLowI16x8S =
    static_cast<uint32_t>(iw::kExprI32x4ExtMulLowI16x8S);
const uint32_t kOpF32Abs = static_cast<uint32_t>(iw::kExprF32Abs);
const uint32_t kOpF32Mul = static_cast<uint32_t>(iw::kExprF32Mul);
const uint32_t kOpF64Abs = static_cast<uint32_t>(iw::kExprF64Abs);
const uint32_t kOpF64Add = static_cast<uint32_t>(iw::kExprF64Add);
const uint32_t kOpF64Mul = static_cast<uint32_t>(iw::kExprF64Mul);
const uint32_t kOpI32ConvertI64 = static_cast<uint32_t>(iw::kExprI32ConvertI64);
const uint32_t kOpI32ReinterpretF32 =
    static_cast<uint32_t>(iw::kExprI32ReinterpretF32);
const uint32_t kOpI64SConvertI32 =
    static_cast<uint32_t>(iw::kExprI64SConvertI32);
const uint32_t kOpI64ReinterpretF64 =
    static_cast<uint32_t>(iw::kExprI64ReinterpretF64);
const uint32_t kOpF64SConvertI32 =
    static_cast<uint32_t>(iw::kExprF64SConvertI32);
const uint32_t kOpF64SConvertI64 =
    static_cast<uint32_t>(iw::kExprF64SConvertI64);
const uint32_t kOpF64ConvertF32 = static_cast<uint32_t>(iw::kExprF64ConvertF32);
const uint32_t kOpStructNew = static_cast<uint32_t>(iw::kExprStructNew);
const uint32_t kOpStructNewDefault =
    static_cast<uint32_t>(iw::kExprStructNewDefault);
const uint32_t kOpStructGet = static_cast<uint32_t>(iw::kExprStructGet);
const uint32_t kOpStructGetS = static_cast<uint32_t>(iw::kExprStructGetS);
const uint32_t kOpStructGetU = static_cast<uint32_t>(iw::kExprStructGetU);
const uint32_t kOpStructSet = static_cast<uint32_t>(iw::kExprStructSet);
const uint32_t kOpArrayNew = static_cast<uint32_t>(iw::kExprArrayNew);
const uint32_t kOpArrayNewDefault =
    static_cast<uint32_t>(iw::kExprArrayNewDefault);
const uint32_t kOpArrayNewFixed = static_cast<uint32_t>(iw::kExprArrayNewFixed);
const uint32_t kOpArrayGet = static_cast<uint32_t>(iw::kExprArrayGet);
const uint32_t kOpArrayGetS = static_cast<uint32_t>(iw::kExprArrayGetS);
const uint32_t kOpArrayGetU = static_cast<uint32_t>(iw::kExprArrayGetU);
const uint32_t kOpArraySet = static_cast<uint32_t>(iw::kExprArraySet);
const uint32_t kOpArrayLen = static_cast<uint32_t>(iw::kExprArrayLen);
const uint32_t kOpArrayFill = static_cast<uint32_t>(iw::kExprArrayFill);
const uint32_t kOpArrayCopy = static_cast<uint32_t>(iw::kExprArrayCopy);
const uint32_t kOpRefTest = static_cast<uint32_t>(iw::kExprRefTest);
const uint32_t kOpRefTestNull = static_cast<uint32_t>(iw::kExprRefTestNull);
const uint32_t kOpRefCast = static_cast<uint32_t>(iw::kExprRefCast);
const uint32_t kOpRefCastNull = static_cast<uint32_t>(iw::kExprRefCastNull);
const uint32_t kOpBrOnCast = static_cast<uint32_t>(iw::kExprBrOnCast);
const uint32_t kOpBrOnCastFail = static_cast<uint32_t>(iw::kExprBrOnCastFail);
const uint32_t kOpAnyConvertExtern =
    static_cast<uint32_t>(iw::kExprAnyConvertExtern);
const uint32_t kOpExternConvertAny =
    static_cast<uint32_t>(iw::kExprExternConvertAny);
const uint32_t kOpRefI31 = static_cast<uint32_t>(iw::kExprRefI31);
const uint32_t kOpI31GetS = static_cast<uint32_t>(iw::kExprI31GetS);
const uint32_t kOpI31GetU = static_cast<uint32_t>(iw::kExprI31GetU);
const uint32_t kOpMemorySize = static_cast<uint32_t>(iw::kExprMemorySize);
const uint32_t kOpMemoryGrow = static_cast<uint32_t>(iw::kExprMemoryGrow);
const uint32_t kOpMemoryInit = static_cast<uint32_t>(iw::kExprMemoryInit);
const uint32_t kOpMemoryCopy = static_cast<uint32_t>(iw::kExprMemoryCopy);
const uint32_t kOpMemoryFill = static_cast<uint32_t>(iw::kExprMemoryFill);
const uint32_t kOpDataDrop = static_cast<uint32_t>(iw::kExprDataDrop);
const uint32_t kOpTableGet = static_cast<uint32_t>(iw::kExprTableGet);
const uint32_t kOpTableSet = static_cast<uint32_t>(iw::kExprTableSet);
const uint32_t kOpTableSize = static_cast<uint32_t>(iw::kExprTableSize);
const uint32_t kOpTableGrow = static_cast<uint32_t>(iw::kExprTableGrow);
const uint32_t kOpTableFill = static_cast<uint32_t>(iw::kExprTableFill);
const uint32_t kOpTableInit = static_cast<uint32_t>(iw::kExprTableInit);
const uint32_t kOpTableCopy = static_cast<uint32_t>(iw::kExprTableCopy);
const uint32_t kOpElemDrop = static_cast<uint32_t>(iw::kExprElemDrop);
const uint32_t kOpAtomicFence = static_cast<uint32_t>(iw::kExprAtomicFence);
const uint32_t kOpI64Add128 = static_cast<uint32_t>(iw::kExprI64Add128);
const uint32_t kOpI64Sub128 = static_cast<uint32_t>(iw::kExprI64Sub128);
const uint32_t kOpI64MulWideS = static_cast<uint32_t>(iw::kExprI64MulWideS);
const uint32_t kOpI64MulWideU = static_cast<uint32_t>(iw::kExprI64MulWideU);
const uint32_t kOpArrayNewData = static_cast<uint32_t>(iw::kExprArrayNewData);
const uint32_t kOpArrayNewElem = static_cast<uint32_t>(iw::kExprArrayNewElem);
const uint32_t kOpArrayInitData = static_cast<uint32_t>(iw::kExprArrayInitData);
const uint32_t kOpArrayInitElem = static_cast<uint32_t>(iw::kExprArrayInitElem);
const uint32_t kOpStructNewDesc = static_cast<uint32_t>(iw::kExprStructNewDesc);
const uint32_t kOpStructNewDefaultDesc =
    static_cast<uint32_t>(iw::kExprStructNewDefaultDesc);
const uint32_t kOpRefGetDesc = static_cast<uint32_t>(iw::kExprRefGetDesc);
const uint32_t kOpRefCastDescEq = static_cast<uint32_t>(iw::kExprRefCastDescEq);
const uint32_t kOpRefCastDescEqNull =
    static_cast<uint32_t>(iw::kExprRefCastDescEqNull);
const uint32_t kOpBrOnCastDescEq =
    static_cast<uint32_t>(iw::kExprBrOnCastDescEq);
const uint32_t kOpBrOnCastDescEqFail =
    static_cast<uint32_t>(iw::kExprBrOnCastDescEqFail);
const uint32_t kOpRefCastNop = static_cast<uint32_t>(iw::kExprRefCastNop);
const uint32_t kOpStructAtomicGet =
    static_cast<uint32_t>(iw::kExprStructAtomicGet);
const uint32_t kOpContNew = static_cast<uint32_t>(iw::kExprContNew);
const uint32_t kOpContBind = static_cast<uint32_t>(iw::kExprContBind);
const uint32_t kOpResume = static_cast<uint32_t>(iw::kExprResume);
const uint32_t kOpResumeThrow = static_cast<uint32_t>(iw::kExprResumeThrow);
const uint32_t kOpResumeThrowRef =
    static_cast<uint32_t>(iw::kExprResumeThrowRef);
const uint32_t kOpSwitch = static_cast<uint32_t>(iw::kExprSwitch);
const uint32_t kOpStringConst = static_cast<uint32_t>(iw::kExprStringConst);
const uint32_t kOpStringAsWtf8 = static_cast<uint32_t>(iw::kExprStringAsWtf8);
const uint32_t kOpStringAsWtf16 = static_cast<uint32_t>(iw::kExprStringAsWtf16);
const uint32_t kOpStringAsIter = static_cast<uint32_t>(iw::kExprStringAsIter);
const uint32_t kOpStringFromCodePoint =
    static_cast<uint32_t>(iw::kExprStringFromCodePoint);
const uint32_t kOpStringEncodeUtf8Array =
    static_cast<uint32_t>(iw::kExprStringEncodeUtf8Array);
const uint32_t kOpStringEncodeWtf16Array =
    static_cast<uint32_t>(iw::kExprStringEncodeWtf16Array);
const uint32_t kOpStringEncodeLossyUtf8Array =
    static_cast<uint32_t>(iw::kExprStringEncodeLossyUtf8Array);
const uint32_t kOpStringEncodeWtf8Array =
    static_cast<uint32_t>(iw::kExprStringEncodeWtf8Array);

const uint8_t kCatchKindCatch = static_cast<uint8_t>(iw::kCatch);
const uint8_t kCatchKindCatchRef = static_cast<uint8_t>(iw::kCatchRef);
const uint8_t kCatchKindCatchAll = static_cast<uint8_t>(iw::kCatchAll);
const uint8_t kCatchKindCatchAllRef = static_cast<uint8_t>(iw::kCatchAllRef);

bool IsFrameSplitOpcode(uint32_t opcode) {
  switch (static_cast<iw::WasmOpcode>(opcode)) {
    case iw::kExprElse:
    case iw::kExprEnd:
    case iw::kExprCatch:
    case iw::kExprCatchAll:
    case iw::kExprDelegate:
      return true;
    default:
      return false;
  }
}

bool IsSpanForbiddenOpcode(uint32_t opcode) {
  switch (static_cast<iw::WasmOpcode>(opcode)) {
    case iw::kExprUnreachable:
    case iw::kExprBr:
    case iw::kExprBrIf:
    case iw::kExprBrTable:
    case iw::kExprReturn:
    case iw::kExprReturnCall:
    case iw::kExprReturnCallIndirect:
    case iw::kExprReturnCallRef:
    case iw::kExprBrOnNull:
    case iw::kExprBrOnNonNull:
    case iw::kExprBrOnCast:
    case iw::kExprBrOnCastFail:
    case iw::kExprBrOnCastDescEq:
    case iw::kExprBrOnCastDescEqFail:
    case iw::kExprTry:
    case iw::kExprCatch:
    case iw::kExprCatchAll:
    case iw::kExprDelegate:
    case iw::kExprRethrow:
    case iw::kExprTryTable:
    case iw::kExprThrow:
    case iw::kExprThrowRef:
    case iw::kExprSuspend:
    case iw::kExprResume:
    case iw::kExprResumeThrow:
    case iw::kExprResumeThrowRef:
    case iw::kExprSwitch:
      return true;
    default:
      return false;
  }
}

bool IsGcOpcode(uint32_t opcode) {
  const auto op = static_cast<iw::WasmOpcode>(opcode);
  if (iw::WasmOpcodes::ExtractPrefix(op) == iw::kGCPrefix) {
    return true;
  }
  return op == iw::kExprRefNull || op == iw::kExprRefIsNull ||
         op == iw::kExprRefFunc || op == iw::kExprRefEq ||
         op == iw::kExprRefAsNonNull;
}

namespace {

bool DecodePrefixedOpcodeLen(uint32_t expected_opcode,
                             std::span<const uint8_t> inst_bytes,
                             size_t* op_len) {
  if (inst_bytes.empty()) {
    return false;
  }
  if (expected_opcode <= 0xffu) {
    if (inst_bytes[0] != static_cast<uint8_t>(expected_opcode)) {
      return false;
    }
    *op_len = 1;
    return true;
  }
  const iw::WasmOpcode first = static_cast<iw::WasmOpcode>(inst_bytes[0]);
  if (!iw::WasmOpcodes::IsPrefixOpcode(first)) {
    return false;
  }
  iw::Decoder decoder(inst_bytes.data(), inst_bytes.data() + inst_bytes.size());
  const auto [decoded_op, len] =
      decoder.read_prefixed_opcode<iw::Decoder::FullValidationTag>(
          inst_bytes.data());
  if (decoder.failed() ||
      static_cast<uint32_t>(decoded_op) != expected_opcode ||
      len > inst_bytes.size()) {
    return false;
  }
  *op_len = len;
  return true;
}

}  // namespace

bool DecodeStructFieldInstruction(uint32_t opcode,
                                  std::span<const uint8_t> inst_bytes,
                                  uint32_t* type_index, uint32_t* field_index) {
  if (opcode != kOpStructGet && opcode != kOpStructGetS &&
      opcode != kOpStructGetU && opcode != kOpStructSet) {
    return false;
  }
  size_t pos = 0;
  if (!DecodePrefixedOpcodeLen(opcode, inst_bytes, &pos)) {
    return false;
  }
  uint32_t ti = 0;
  uint32_t fi = 0;
  if (!DecodeU32Leb(inst_bytes, &pos, &ti) ||
      !DecodeU32Leb(inst_bytes, &pos, &fi) || pos != inst_bytes.size()) {
    return false;
  }
  *type_index = ti;
  *field_index = fi;
  return true;
}

std::vector<uint8_t> EncodeStructFieldInstruction(uint32_t opcode,
                                                  uint32_t type_index,
                                                  uint32_t field_index) {
  std::vector<uint8_t> out = EncodeOpcode(opcode);
  EncodeU32Leb(type_index, &out);
  EncodeU32Leb(field_index, &out);
  return out;
}

bool DecodeArrayTypeInstruction(uint32_t opcode,
                                std::span<const uint8_t> inst_bytes,
                                uint32_t* type_index) {
  if (opcode != kOpArrayGet && opcode != kOpArrayGetS &&
      opcode != kOpArrayGetU) {
    return false;
  }
  size_t pos = 0;
  if (!DecodePrefixedOpcodeLen(opcode, inst_bytes, &pos)) {
    return false;
  }
  uint32_t ti = 0;
  if (!DecodeU32Leb(inst_bytes, &pos, &ti) || pos != inst_bytes.size()) {
    return false;
  }
  *type_index = ti;
  return true;
}

std::vector<uint8_t> EncodeArrayTypeInstruction(uint32_t opcode,
                                                uint32_t type_index) {
  std::vector<uint8_t> out = EncodeOpcode(opcode);
  EncodeU32Leb(type_index, &out);
  return out;
}

GcAccessKind DecodeGcAtomicOrWaitInstruction(
    uint32_t opcode, std::span<const uint8_t> inst_bytes, uint32_t* type_index,
    uint32_t* field_index) {
  if (type_index == nullptr || field_index == nullptr) {
    return GcAccessKind::kNone;
  }
  bool has_mem_order = true;
  GcAccessKind kind = GcAccessKind::kNone;
  switch (static_cast<iw::WasmOpcode>(opcode)) {
    case iw::kExprStructWait:
      has_mem_order = false;
      kind = GcAccessKind::kStructRead;
      break;
    case iw::kExprArrayWait:
      has_mem_order = false;
      kind = GcAccessKind::kArrayRead;
      break;
    case iw::kExprStructAtomicGet:
    case iw::kExprStructAtomicGetS:
    case iw::kExprStructAtomicGetU:
      kind = GcAccessKind::kStructRead;
      break;
    case iw::kExprStructAtomicSet:
    case iw::kExprStructAtomicAdd:
    case iw::kExprStructAtomicSub:
    case iw::kExprStructAtomicAnd:
    case iw::kExprStructAtomicOr:
    case iw::kExprStructAtomicXor:
    case iw::kExprStructAtomicExchange:
    case iw::kExprStructAtomicCompareExchange:
      kind = GcAccessKind::kStructWrite;
      break;
    case iw::kExprArrayAtomicGet:
    case iw::kExprArrayAtomicGetS:
    case iw::kExprArrayAtomicGetU:
      kind = GcAccessKind::kArrayRead;
      break;
    case iw::kExprArrayAtomicSet:
    case iw::kExprArrayAtomicAdd:
    case iw::kExprArrayAtomicSub:
    case iw::kExprArrayAtomicAnd:
    case iw::kExprArrayAtomicOr:
    case iw::kExprArrayAtomicXor:
    case iw::kExprArrayAtomicExchange:
    case iw::kExprArrayAtomicCompareExchange:
      kind = GcAccessKind::kArrayWrite;
      break;
    default:
      return GcAccessKind::kNone;
  }
  size_t pos = 0;
  if (!DecodePrefixedOpcodeLen(opcode, inst_bytes, &pos)) {
    return GcAccessKind::kNone;
  }
  if (has_mem_order) {
    if (pos >= inst_bytes.size()) {
      return GcAccessKind::kNone;
    }
    // Atomic GC instructions encode a 1-byte memory ordering before type and
    // field indices.
    ++pos;
  }
  uint32_t ti = 0;
  if (!DecodeU32Leb(inst_bytes, &pos, &ti)) {
    return GcAccessKind::kNone;
  }
  uint32_t fi = 0;
  if (kind == GcAccessKind::kStructRead || kind == GcAccessKind::kStructWrite) {
    if (!DecodeU32Leb(inst_bytes, &pos, &fi)) {
      return GcAccessKind::kNone;
    }
  }
  if (pos != inst_bytes.size()) {
    return GcAccessKind::kNone;
  }
  *type_index = ti;
  *field_index = fi;
  return kind;
}

bool DecodeWasmFxTypeIndices(uint32_t opcode,
                             std::span<const uint8_t> inst_bytes,
                             uint32_t* first_type, bool* has_second,
                             uint32_t* second_type) {
  if (first_type == nullptr || has_second == nullptr ||
      second_type == nullptr) {
    return false;
  }
  const iw::WasmOpcode op = static_cast<iw::WasmOpcode>(opcode);
  const bool is_fx = op == iw::kExprContNew || op == iw::kExprContBind ||
                     op == iw::kExprResume || op == iw::kExprResumeThrow ||
                     op == iw::kExprResumeThrowRef || op == iw::kExprSwitch;
  if (!is_fx || inst_bytes.size() < 2 ||
      inst_bytes[0] != static_cast<uint8_t>(opcode)) {
    return false;
  }
  size_t pos = 1;
  if (!DecodeU32Leb(inst_bytes, &pos, first_type)) {
    return false;
  }
  if (op == iw::kExprContBind) {
    if (!DecodeU32Leb(inst_bytes, &pos, second_type) ||
        pos != inst_bytes.size()) {
      return false;
    }
    *has_second = true;
    return true;
  }
  *has_second = false;
  *second_type = 0;
  return op != iw::kExprContNew || pos == inst_bytes.size();
}

const std::vector<SynthOpcode>& AllSynthValueOpcodes() {
  return SynthTable().value_ops;
}

const std::vector<SynthOpcode>& AllSynthLoadOpcodes() {
  return SynthTable().load_ops;
}

const std::vector<SynthOpcode>& AllSynthStoreOpcodes() {
  return SynthTable().store_ops;
}

const std::vector<SynthAtomicOpcode>& AllSynthAtomicOpcodes() {
  return SynthTable().atomic_ops;
}

const std::vector<SynthSimdLaneOpcode>& AllSynthSimdLaneOpcodes() {
  return SynthTable().simd_lane_ops;
}

const std::vector<SynthStringRefOpcode>& AllSynthStringRefOpcodes() {
  return SynthTable().stringref_ops;
}

bool EncodeHeapType(ValueType type, std::vector<uint8_t>* out,
                    bool allow_extended) {
  if (out == nullptr || !type.IsRef()) {
    return false;
  }
  if (type.IsIndexedRef()) {
    if (type.shared && !allow_extended) {
      return false;
    }
    if (type.exact) {
      out->push_back(iw::kExactCode);
      EncodeU32Leb(type.type_index, out);
      return true;
    }
    if (type.type_index > 0x7fffffffu) {
      return false;
    }
    EncodeI64Leb(static_cast<int64_t>(type.type_index), out);
    return true;
  }
  if (type.exact) {
    return false;
  }
  if (type.shared) {
    if (!allow_extended || !SupportsSharedAbstractHeap(type.kind)) {
      return false;
    }
    uint8_t code = 0;
    if (!AbstractHeapTypeCode(type.kind, &code, /*allow_extended=*/true)) {
      return false;
    }
    out->push_back(iw::kSharedFlagCode);
    out->push_back(code);
    return true;
  }
  uint8_t code = 0;
  if (AbstractHeapTypeCode(type.kind, &code, allow_extended)) {
    out->push_back(code);
    return true;
  }
  if (allow_extended && StringViewValueTypeCode(type.kind, &code)) {
    out->push_back(code);
    return true;
  }
  return false;
}

bool EncodeValueType(ValueType type, std::vector<uint8_t>* out,
                     bool allow_extended) {
  if (out == nullptr) {
    return false;
  }
  uint8_t code = 0;
  if (NumericValueTypeCode(type.kind, &code)) {
    out->push_back(code);
    return true;
  }
  if (!type.IsRef()) {
    return false;
  }
  if (type.shared && !allow_extended) {
    return false;
  }
  if (!type.IsIndexedRef() && !type.exact && !type.shared && !type.nullable &&
      StringViewValueTypeCode(type.kind, &code)) {
    out->push_back(code);
    return true;
  }
  if (StringViewValueTypeCode(type.kind, &code)) {
    return false;
  }
  if (!type.IsIndexedRef() && !type.exact && !type.shared && type.nullable &&
      AbstractHeapTypeCode(type.kind, &code, allow_extended)) {
    out->push_back(code);
    return true;
  }
  const size_t saved = out->size();
  out->push_back(type.nullable ? iw::kRefNullCode : iw::kRefCode);
  if (!EncodeHeapType(type, out, allow_extended)) {
    out->resize(saved);
    return false;
  }
  return true;
}

bool EncodeStorageType(ValueType type, std::vector<uint8_t>* out,
                       bool allow_extended) {
  if (out == nullptr) {
    return false;
  }
  if (type.kind == ValueTypeKind::kI8) {
    out->push_back(iw::kI8Code);
    return true;
  }
  if (type.kind == ValueTypeKind::kI16) {
    out->push_back(iw::kI16Code);
    return true;
  }
  return EncodeValueType(type, out, allow_extended);
}

bool DecodeHeapType(std::span<const uint8_t> bytes, size_t* pos,
                    ValueType* out) {
  if (pos == nullptr || out == nullptr || *pos >= bytes.size()) {
    return false;
  }
  const uint8_t* const pc = bytes.data() + *pos;
  iw::Decoder decoder(pc, bytes.data() + bytes.size());
  iw::WasmDetectedFeatures detected;
  auto [ht, len] =
      iw::value_type_reader::read_heap_type<iw::Decoder::FullValidationTag>(
          &decoder, pc, iw::WasmEnabledFeatures::All(), &detected);
  if (decoder.failed() || len == 0 || *pos + len > bytes.size() ||
      ht.is_bottom()) {
    return false;
  }
  *out = ConvertV8ValueType(iw::ValueType::Ref(ht));
  *pos += len;
  return true;
}

bool DecodeValueType(std::span<const uint8_t> bytes, size_t* pos,
                     ValueType* out) {
  if (pos == nullptr || out == nullptr || *pos >= bytes.size()) {
    return false;
  }
  const uint8_t* const pc = bytes.data() + *pos;
  iw::Decoder decoder(pc, bytes.data() + bytes.size());
  iw::WasmDetectedFeatures detected;
  auto [vt, len] =
      iw::value_type_reader::read_value_type<iw::Decoder::FullValidationTag>(
          &decoder, pc, iw::WasmEnabledFeatures::All(), &detected);
  if (decoder.failed() || len == 0 || *pos + len > bytes.size() ||
      vt.is_bottom()) {
    return false;
  }
  *out = ConvertV8ValueType(vt);
  *pos += len;
  return true;
}

bool DecodeStorageType(std::span<const uint8_t> bytes, size_t* pos,
                       ValueType* out) {
  if (pos == nullptr || out == nullptr || *pos >= bytes.size()) {
    return false;
  }
  const uint8_t code = bytes[*pos];
  if (code == iw::kI8Code) {
    *out = ValueType{ValueTypeKind::kI8};
    *pos += 1;
    return true;
  }
  if (code == iw::kI16Code) {
    *out = ValueType{ValueTypeKind::kI16};
    *pos += 1;
    return true;
  }
  return DecodeValueType(bytes, pos, out);
}

bool SkipConstExpr(std::span<const uint8_t> bytes, size_t* pos) {
  if (pos == nullptr || *pos >= bytes.size()) {
    return false;
  }
  iw::WasmDetectedFeatures detected;
  iw::WasmDecoder<iw::Decoder::FullValidationTag> decoder(
      nullptr, nullptr, iw::WasmEnabledFeatures::All(), &detected, nullptr,
      bytes.data(), bytes.data() + bytes.size(), 0);
  size_t cursor = *pos;
  uint32_t depth = 0;
  while (cursor < bytes.size()) {
    const uint8_t* const pc = bytes.data() + cursor;
    const uint8_t op = *pc;
    const uint32_t len =
        iw::WasmDecoder<iw::Decoder::FullValidationTag>::OpcodeLength(&decoder,
                                                                      pc);
    if (decoder.failed() || len == 0 || cursor + len > bytes.size()) {
      return false;
    }
    cursor += len;
    if (op == iw::kExprBlock || op == iw::kExprLoop || op == iw::kExprIf ||
        op == iw::kExprTry || op == iw::kExprTryTable) {
      ++depth;
    } else if (op == iw::kExprDelegate) {
      if (depth > 0) {
        --depth;
      }
    } else if (op == iw::kExprEnd) {
      if (depth == 0) {
        *pos = cursor;
        return true;
      }
      --depth;
    }
  }
  return false;
}

bool ScanConstExpr(std::span<const uint8_t> expr_bytes, ConstExprRefs* out) {
  if (out == nullptr || expr_bytes.empty()) {
    return false;
  }
  *out = ConstExprRefs{};
  iw::WasmDetectedFeatures detected;
  iw::WasmDecoder<iw::Decoder::FullValidationTag> decoder(
      nullptr, nullptr, iw::WasmEnabledFeatures::All(), &detected, nullptr,
      expr_bytes.data(), expr_bytes.data() + expr_bytes.size(), 0);
  size_t cursor = 0;
  uint32_t depth = 0;
  uint32_t top_count = 0;
  bool have_single = false;
  bool single_i32 = false;
  int32_t single_i32_val = 0;
  bool single_i64 = false;
  int64_t single_i64_val = 0;
  uint32_t single_op = 0;
  uint32_t single_idx = 0;
  ValueType single_ref_null;

  while (cursor < expr_bytes.size()) {
    const uint8_t* const pc = expr_bytes.data() + cursor;
    const uint8_t op = *pc;
    const uint32_t len =
        iw::WasmDecoder<iw::Decoder::FullValidationTag>::OpcodeLength(&decoder,
                                                                      pc);
    if (decoder.failed() || len == 0 || cursor + len > expr_bytes.size()) {
      return false;
    }
    const size_t op_start = cursor;
    cursor += len;
    if (op == iw::kExprDelegate) {
      if (depth > 0) {
        --depth;
      }
      continue;
    }
    if (op == iw::kExprEnd) {
      if (depth == 0) {
        if (top_count == 1 && have_single) {
          out->is_single_op = true;
          out->is_i32_const = single_i32;
          out->i32_value = single_i32_val;
          out->is_i64_const = single_i64;
          out->i64_value = single_i64_val;
          out->single_opcode = single_op;
          out->single_index = single_idx;
          out->ref_null_type = single_ref_null;
        }
        return cursor == expr_bytes.size();
      }
      --depth;
      continue;
    }
    if (depth == 0) {
      ++top_count;
    }

    iw::WasmOpcode full_op = static_cast<iw::WasmOpcode>(op);
    size_t pref_len = 1;
    if (iw::WasmOpcodes::IsPrefixOpcode(full_op)) {
      iw::Decoder pref_dec(pc, expr_bytes.data() + expr_bytes.size());
      auto [decoded_op, plen] =
          pref_dec.read_prefixed_opcode<iw::Decoder::FullValidationTag>(pc);
      if (pref_dec.failed() || plen == 0 || plen > len) {
        return false;
      }
      full_op = decoded_op;
      pref_len = plen;
    }

    const std::span<const uint8_t> imm =
        expr_bytes.subspan(op_start + pref_len, len - pref_len);
    size_t ipos = 0;
    switch (full_op) {
      case iw::kExprBlock:
      case iw::kExprLoop:
      case iw::kExprIf:
      case iw::kExprTry:
      case iw::kExprTryTable: {
        BlockTypeImmediate bimm;
        if (DecodeBlockTypeImmediate(expr_bytes.subspan(op_start, len),
                                     &bimm)) {
          if (bimm.is_sig_index) {
            out->types.push_back(bimm.sig_index);
          } else if (bimm.single_type.IsIndexedRef()) {
            out->types.push_back(bimm.single_type.type_index);
          }
        }
        ++depth;
        break;
      }
      case iw::kExprI32Const: {
        int32_t v = 0;
        if (DecodeI32Leb(imm, &ipos, &v) && ipos == imm.size() &&
            top_count == 1 && depth == 0) {
          have_single = true;
          single_i32 = true;
          single_i32_val = v;
        }
        break;
      }
      case iw::kExprI64Const: {
        int64_t v = 0;
        if (DecodeI64Leb(imm, &ipos, &v) && ipos == imm.size() &&
            top_count == 1 && depth == 0) {
          have_single = true;
          single_i64 = true;
          single_i64_val = v;
        }
        break;
      }
      case iw::kExprGlobalGet: {
        uint32_t gi = 0;
        if (DecodeU32Leb(imm, &ipos, &gi)) {
          out->globals.push_back(gi);
          if (top_count == 1 && depth == 0) {
            have_single = true;
            single_op = kOpGlobalGet;
            single_idx = gi;
          }
        }
        break;
      }
      case iw::kExprRefFunc: {
        uint32_t fi = 0;
        if (DecodeU32Leb(imm, &ipos, &fi)) {
          out->funcs.push_back(fi);
          if (top_count == 1 && depth == 0) {
            have_single = true;
            single_op = kOpRefFunc;
            single_idx = fi;
          }
        }
        break;
      }
      case iw::kExprRefNull: {
        ValueType vt;
        if (DecodeHeapType(imm, &ipos, &vt)) {
          vt.nullable = true;
          if (vt.IsIndexedRef()) {
            out->types.push_back(vt.type_index);
          }
          if (top_count == 1 && depth == 0) {
            have_single = true;
            single_op = kOpRefNull;
            single_ref_null = vt;
          }
        }
        break;
      }
      case iw::kExprStructNewDefault:
      case iw::kExprArrayNewDefault:
      case iw::kExprStructNewDefaultDesc: {
        uint32_t ti = 0;
        if (DecodeU32Leb(imm, &ipos, &ti)) {
          out->types.push_back(ti);
          out->default_alloc_types.push_back(ti);
        }
        break;
      }
      case iw::kExprStructNew:
      case iw::kExprStructNewDesc:
      case iw::kExprArrayNew:
      case iw::kExprArrayNewFixed:
      case iw::kExprArrayNewData:
      case iw::kExprArrayNewElem: {
        uint32_t ti = 0;
        if (DecodeU32Leb(imm, &ipos, &ti)) {
          out->types.push_back(ti);
        }
        break;
      }
      default:
        break;
    }
  }
  return false;
}

bool ScanConstExprRefs(std::span<const uint8_t> expr_bytes,
                       std::vector<uint32_t>* out_funcs,
                       std::vector<uint32_t>* out_globals,
                       std::vector<uint32_t>* out_types) {
  ConstExprRefs refs;
  if (!ScanConstExpr(expr_bytes, &refs)) {
    return false;
  }
  if (out_funcs != nullptr) {
    out_funcs->insert(out_funcs->end(), refs.funcs.begin(), refs.funcs.end());
  }
  if (out_globals != nullptr) {
    out_globals->insert(out_globals->end(), refs.globals.begin(),
                        refs.globals.end());
  }
  if (out_types != nullptr) {
    out_types->insert(out_types->end(), refs.types.begin(), refs.types.end());
  }
  return true;
}

bool ScanRawInstructions(std::span<const uint8_t> wire_bytes,
                         uint32_t start_offset, uint32_t size,
                         std::vector<RawInstructionRef>* out) {
  if (out == nullptr ||
      static_cast<uint64_t>(start_offset) + size > wire_bytes.size()) {
    return false;
  }
  out->clear();
  if (size == 0) {
    return true;
  }
  const uint8_t* const base = wire_bytes.data() + start_offset;
  iw::WasmDetectedFeatures detected;
  iw::WasmDecoder<iw::Decoder::FullValidationTag> decoder(
      nullptr, nullptr, iw::WasmEnabledFeatures::All(), &detected, nullptr,
      base, base + size, start_offset);
  uint32_t cursor = 0;
  while (cursor < size) {
    const uint8_t* const pc = base + cursor;
    const uint32_t len =
        iw::WasmDecoder<iw::Decoder::FullValidationTag>::OpcodeLength(&decoder,
                                                                      pc);
    if (decoder.failed() || len == 0 || cursor + len > size) {
      return false;
    }
    iw::WasmOpcode full_op = static_cast<iw::WasmOpcode>(*pc);
    if (iw::WasmOpcodes::IsPrefixOpcode(full_op)) {
      iw::Decoder pref_dec(pc, base + size);
      auto [decoded_op, plen] =
          pref_dec.read_prefixed_opcode<iw::Decoder::FullValidationTag>(pc);
      if (pref_dec.failed() || plen == 0 || plen > len) {
        return false;
      }
      full_op = decoded_op;
    }
    out->push_back(RawInstructionRef{start_offset + cursor, len,
                                     static_cast<uint32_t>(full_op)});
    cursor += len;
  }
  return true;
}
bool DecodeHeapTypeInstruction(uint32_t opcode,
                               std::span<const uint8_t> inst_bytes,
                               HeapTypeInstruction* out) {
  if (out == nullptr) {
    return false;
  }
  const bool is_heap_op = opcode == kOpRefNull || opcode == kOpRefTest ||
                          opcode == kOpRefTestNull || opcode == kOpRefCast ||
                          opcode == kOpRefCastNull;
  if (!is_heap_op) {
    return false;
  }
  size_t pos = 0;
  if (!DecodePrefixedOpcodeLen(opcode, inst_bytes, &pos)) {
    return false;
  }
  ValueType target;
  if (!DecodeHeapType(inst_bytes, &pos, &target) || pos != inst_bytes.size()) {
    return false;
  }
  target.nullable = (opcode == kOpRefNull || opcode == kOpRefTestNull ||
                     opcode == kOpRefCastNull);
  out->opcode = opcode;
  out->target = target;
  return true;
}

bool EncodeHeapTypeInstruction(const HeapTypeInstruction& inst,
                               std::vector<uint8_t>* out, bool allow_extended) {
  if (out == nullptr) {
    return false;
  }
  const bool is_heap_op =
      inst.opcode == kOpRefNull || inst.opcode == kOpRefTest ||
      inst.opcode == kOpRefTestNull || inst.opcode == kOpRefCast ||
      inst.opcode == kOpRefCastNull;
  if (!is_heap_op) {
    return false;
  }
  std::vector<uint8_t> buf = EncodeOpcode(inst.opcode);
  if (!EncodeHeapType(inst.target, &buf, allow_extended)) {
    return false;
  }
  out->insert(out->end(), buf.begin(), buf.end());
  return true;
}

bool DecodeBrOnCastInstruction(uint32_t opcode,
                               std::span<const uint8_t> inst_bytes,
                               BrOnCastInstruction* out) {
  if (out == nullptr ||
      (opcode != kOpBrOnCast && opcode != kOpBrOnCastFail &&
       opcode != kOpBrOnCastDescEq && opcode != kOpBrOnCastDescEqFail)) {
    return false;
  }
  size_t pos = 0;
  if (!DecodePrefixedOpcodeLen(opcode, inst_bytes, &pos) ||
      pos >= inst_bytes.size()) {
    return false;
  }
  const uint8_t flags = inst_bytes[pos++];
  if (flags > (kBrOnCastSrcNullable | kBrOnCastResNullable)) {
    return false;
  }
  uint32_t label = 0;
  ValueType src;
  ValueType dst;
  if (!DecodeU32Leb(inst_bytes, &pos, &label) ||
      !DecodeHeapType(inst_bytes, &pos, &src) ||
      !DecodeHeapType(inst_bytes, &pos, &dst) || pos != inst_bytes.size()) {
    return false;
  }
  src.nullable = (flags & kBrOnCastSrcNullable) != 0;
  dst.nullable = (flags & kBrOnCastResNullable) != 0;
  out->opcode = opcode;
  out->label_depth = label;
  out->src_type = src;
  out->target_type = dst;
  return true;
}

bool EncodeBrOnCastInstruction(const BrOnCastInstruction& inst,
                               std::vector<uint8_t>* out, bool allow_extended) {
  if (out == nullptr ||
      (inst.opcode != kOpBrOnCast && inst.opcode != kOpBrOnCastFail &&
       inst.opcode != kOpBrOnCastDescEq &&
       inst.opcode != kOpBrOnCastDescEqFail)) {
    return false;
  }
  const uint8_t flags = (inst.src_type.nullable ? kBrOnCastSrcNullable : 0u) |
                        (inst.target_type.nullable ? kBrOnCastResNullable : 0u);
  std::vector<uint8_t> buf = EncodeOpcode(inst.opcode);
  buf.push_back(flags);
  EncodeU32Leb(inst.label_depth, &buf);
  if (!EncodeHeapType(inst.src_type, &buf, allow_extended) ||
      !EncodeHeapType(inst.target_type, &buf, allow_extended)) {
    return false;
  }
  out->insert(out->end(), buf.begin(), buf.end());
  return true;
}

bool DecodeTypeIndexInstruction(uint32_t opcode,
                                std::span<const uint8_t> inst_bytes,
                                TypeIndexInstruction* out) {
  if (out == nullptr) {
    return false;
  }
  bool has_second = false;
  if (opcode == kOpStructNew || opcode == kOpStructNewDefault ||
      opcode == kOpArrayNew || opcode == kOpArrayNewDefault ||
      opcode == kOpArrayGet || opcode == kOpArrayGetS ||
      opcode == kOpArrayGetU || opcode == kOpArraySet ||
      opcode == kOpArrayFill || opcode == kOpCallRef ||
      opcode == kOpReturnCallRef) {
    has_second = false;
  } else if (opcode == kOpCallIndirect || opcode == kOpReturnCallIndirect ||
             opcode == kOpArrayNewFixed || opcode == kOpArrayNewData ||
             opcode == kOpArrayNewElem || opcode == kOpArrayCopy ||
             opcode == kOpArrayInitData || opcode == kOpArrayInitElem) {
    has_second = true;
  } else {
    return false;
  }
  size_t pos = 0;
  if (!DecodePrefixedOpcodeLen(opcode, inst_bytes, &pos)) {
    return false;
  }
  uint32_t ti = 0;
  if (!DecodeU32Leb(inst_bytes, &pos, &ti)) {
    return false;
  }
  uint32_t second = 0;
  if (has_second && !DecodeU32Leb(inst_bytes, &pos, &second)) {
    return false;
  }
  if (pos != inst_bytes.size()) {
    return false;
  }
  out->opcode = opcode;
  out->type_index = ti;
  out->has_second_index = has_second;
  out->second_index = second;
  return true;
}

std::vector<uint8_t> EncodeTypeIndexInstruction(
    const TypeIndexInstruction& inst) {
  std::vector<uint8_t> out = EncodeOpcode(inst.opcode);
  EncodeU32Leb(inst.type_index, &out);
  if (inst.has_second_index) {
    EncodeU32Leb(inst.second_index, &out);
  }
  return out;
}

bool DecodeBlockTypeImmediate(std::span<const uint8_t> inst_bytes,
                              BlockTypeImmediate* out) {
  if (out == nullptr || inst_bytes.size() < 2) {
    return false;
  }
  const uint8_t op = inst_bytes[0];
  if (op != iw::kExprBlock && op != iw::kExprLoop && op != iw::kExprIf &&
      op != iw::kExprTry && op != iw::kExprTryTable) {
    return false;
  }
  const uint8_t* const pc = inst_bytes.data() + 1;
  iw::Decoder decoder(pc, inst_bytes.data() + inst_bytes.size());
  iw::WasmDetectedFeatures detected;
  iw::BlockTypeImmediate imm(iw::WasmEnabledFeatures::All(), &detected,
                             &decoder, pc, iw::Decoder::kFullValidation);
  if (decoder.failed() || imm.length == 0 ||
      1 + imm.length > inst_bytes.size()) {
    return false;
  }
  if (op != iw::kExprTryTable && 1 + imm.length != inst_bytes.size()) {
    return false;
  }
  out->imm_length = imm.length;
  if (imm.sig_index.valid()) {
    out->is_sig_index = true;
    out->sig_index = imm.sig_index.index;
    out->single_type = ValueType{};
  } else {
    out->is_sig_index = false;
    out->sig_index = 0;
    out->single_type = imm.out_arity() == 0
                           ? ValueType{ValueTypeKind::kVoid}
                           : ConvertV8ValueType(imm.out_type(0));
  }
  return true;
}

bool EncodeBlockTypeImmediate(const BlockTypeImmediate& imm,
                              std::vector<uint8_t>* out) {
  if (out == nullptr) {
    return false;
  }
  if (imm.is_sig_index) {
    if (imm.sig_index > 0x7fffffffu) {
      return false;
    }
    EncodeI64Leb(static_cast<int64_t>(imm.sig_index), out);
    return true;
  }
  if (imm.single_type.kind == ValueTypeKind::kVoid) {
    out->push_back(iw::kVoidCode);
    return true;
  }
  return EncodeValueType(imm.single_type, out, /*allow_extended=*/true);
}

bool EncodeBlockType(ValueType type, std::vector<uint8_t>* out) {
  if (type.kind == ValueTypeKind::kVoid) {
    out->push_back(iw::kVoidCode);
    return true;
  }
  uint8_t code = 0;
  if (NumericValueTypeCode(type.kind, &code)) {
    out->push_back(code);
    return true;
  }
  if (type.IsRef() && !type.IsIndexedRef() && !type.exact && !type.shared) {
    if (!type.nullable && StringViewValueTypeCode(type.kind, &code)) {
      out->push_back(code);
      return true;
    }
    if (type.nullable && AbstractHeapTypeCode(type.kind, &code)) {
      out->push_back(code);
      return true;
    }
  }
  return false;
}

bool EncodeModuleBlockType(const ModuleAnalysis& analysis,
                           std::span<const ValueType> params,
                           std::span<const ValueType> results,
                           std::vector<uint8_t>* out) {
  if (params.empty()) {
    if (results.empty()) {
      out->push_back(iw::kVoidCode);
      return true;
    }
    if (results.size() == 1 && EncodeBlockType(results[0], out)) {
      return true;
    }
  }
  for (size_t ti = 0; ti < analysis.types.size(); ++ti) {
    const TypeDefInfo& td = analysis.types[ti];
    if (td.kind != TypeDefKind::kFunction || td.is_shared) {
      continue;
    }
    if (td.params.size() == params.size() &&
        td.results.size() == results.size() &&
        std::equal(params.begin(), params.end(), td.params.begin()) &&
        std::equal(results.begin(), results.end(), td.results.begin()) &&
        ti <= 0x7fffffffu) {
      EncodeI64Leb(static_cast<int64_t>(ti), out);
      return true;
    }
  }
  return false;
}

bool IsBlockBoundaryOpcode(uint32_t opcode) {
  switch (static_cast<iw::WasmOpcode>(opcode)) {
    case iw::kExprElse:
    case iw::kExprCatch:
    case iw::kExprCatchAll:
    case iw::kExprDelegate:
    case iw::kExprEnd:
      return true;
    default:
      return false;
  }
}

bool IsConstOpcode(uint32_t opcode) {
  return opcode == kOpI32Const || opcode == kOpI64Const ||
         opcode == kOpF32Const || opcode == kOpF64Const ||
         opcode == kOpV128Const;
}

std::vector<uint8_t> ZeroConstBytes(uint32_t opcode) {
  std::vector<uint8_t> out = EncodeOpcode(opcode);
  if (opcode == kOpI32Const || opcode == kOpI64Const) {
    out.push_back(0x00);
  } else if (opcode == kOpF32Const) {
    out.insert(out.end(), 4, 0x00);
  } else if (opcode == kOpF64Const) {
    out.insert(out.end(), 8, 0x00);
  } else if (opcode == kOpV128Const) {
    out.insert(out.end(), kV128Bytes, 0x00);
  } else {
    out.clear();
  }
  return out;
}

const std::vector<OpcodeClass>& AllOpcodeClasses() { return Table().classes; }

const OpcodeClass* OpcodeClassFor(uint32_t opcode) {
  const OpcodeTable& table = Table();
  auto it = table.class_by_opcode.find(opcode);
  if (it == table.class_by_opcode.end()) {
    return nullptr;
  }
  return &table.classes[it->second];
}

const char* OpcodeName(uint32_t opcode) {
  return iw::WasmOpcodes::OpcodeName(static_cast<iw::WasmOpcode>(opcode));
}

std::vector<uint8_t> EncodeOpcode(uint32_t opcode) {
  std::vector<uint8_t> out;
  if (opcode <= 0xffu) {
    out.push_back(static_cast<uint8_t>(opcode));
    return out;
  }
  uint8_t prefix = 0;
  uint32_t sub = 0;
  if (opcode > 0xffffu) {
    prefix = static_cast<uint8_t>(opcode >> 12);
    sub = opcode & 0xfffu;
  } else {
    prefix = static_cast<uint8_t>(opcode >> 8);
    sub = opcode & 0xffu;
  }
  out.push_back(prefix);
  EncodeU32Leb(sub, &out);
  return out;
}

bool FixedOpcodeSignature(uint32_t opcode, std::vector<ValueType>* params,
                          std::vector<ValueType>* results) {
  const iw::FunctionSig* sig = SafeFixedSignature(opcode);
  if (sig == nullptr) {
    return false;
  }
  params->clear();
  params->reserve(sig->parameter_count());
  for (iw::ValueType p : sig->parameters()) {
    params->push_back(ConvertV8ValueType(p));
  }
  results->clear();
  results->reserve(sig->return_count());
  for (iw::ValueType r : sig->returns()) {
    results->push_back(ConvertV8ValueType(r));
  }
  return true;
}

int FixedOpcodeParamCount(uint32_t opcode) {
  const iw::FunctionSig* sig = SafeFixedSignature(opcode);
  return sig != nullptr ? static_cast<int>(sig->parameter_count()) : -1;
}

bool OpcodeHasNoImmediates(uint32_t opcode) {
  const bool in_valid_range =
      opcode <= 0xffu ||
      (((opcode >> 8) >= 0xfbu && (opcode >> 8) <= 0xfeu) &&
       opcode <= 0xffffu) ||
      (opcode >= 0xfd100u && opcode <= 0xfd1ffu);
  if (!in_valid_range) {
    return false;
  }
  const std::vector<uint8_t> encoded = EncodeOpcode(opcode);
  // Zero-padded buffer larger than any Wasm instruction with fixed immediates.
  std::array<uint8_t, 32> probe{};
  if (encoded.empty() || encoded.size() > probe.size()) {
    return false;
  }
  std::memcpy(probe.data(), encoded.data(), encoded.size());
  iw::WasmDetectedFeatures detected;
  iw::WasmDecoder<iw::Decoder::FullValidationTag> decoder(
      nullptr, nullptr, iw::WasmEnabledFeatures::All(), &detected, nullptr,
      probe.data(), probe.data() + probe.size(), 0);
  const unsigned total_len =
      iw::WasmDecoder<iw::Decoder::FullValidationTag>::OpcodeLength(
          &decoder, probe.data());
  return !decoder.failed() && total_len == encoded.size();
}

bool OpcodeRequiresFp16(uint32_t opcode) {
  const iw::WasmOpcode op = static_cast<iw::WasmOpcode>(opcode);
  return iw::WasmOpcodes::IsFP16SimdOpcode(op) ||
         op == iw::kExprF32LoadMemF16 || op == iw::kExprF32StoreMemF16;
}

bool IsMemArgOpcode(uint32_t opcode) {
  return ClassifyMemArg(opcode) != MemArgKind::kNone;
}

bool MemArgAlignmentInfo(uint32_t opcode, uint32_t* max_align_log2,
                         bool* fixed_align) {
  const MemArgKind kind = ClassifyMemArg(opcode);
  if (kind == MemArgKind::kNone) {
    return false;
  }
  const iw::WasmOpcode op = static_cast<iw::WasmOpcode>(opcode);
  uint32_t max_log2 = 0;
  bool is_fixed = false;
  if (kind == MemArgKind::kAtomic) {
    max_log2 = AtomicAccessSizeLog2(op);
    is_fixed = true;
  } else {
    switch (op) {
      case iw::kExprI32LoadMem8S:
      case iw::kExprI32LoadMem8U:
      case iw::kExprI64LoadMem8S:
      case iw::kExprI64LoadMem8U:
      case iw::kExprI32StoreMem8:
      case iw::kExprI64StoreMem8:
      case iw::kExprS128Load8Splat:
      case iw::kExprS128Load8Lane:
      case iw::kExprS128Store8Lane:
        max_log2 = 0;
        break;
      case iw::kExprI32LoadMem16S:
      case iw::kExprI32LoadMem16U:
      case iw::kExprI64LoadMem16S:
      case iw::kExprI64LoadMem16U:
      case iw::kExprI32StoreMem16:
      case iw::kExprI64StoreMem16:
      case iw::kExprF32LoadMemF16:
      case iw::kExprF32StoreMemF16:
      case iw::kExprS128Load16Splat:
      case iw::kExprS128Load16Lane:
      case iw::kExprS128Store16Lane:
        max_log2 = 1;
        break;
      case iw::kExprI32LoadMem:
      case iw::kExprF32LoadMem:
      case iw::kExprI64LoadMem32S:
      case iw::kExprI64LoadMem32U:
      case iw::kExprI32StoreMem:
      case iw::kExprF32StoreMem:
      case iw::kExprI64StoreMem32:
      case iw::kExprS128Load32Splat:
      case iw::kExprS128Load32Zero:
      case iw::kExprS128Load32Lane:
      case iw::kExprS128Store32Lane:
        max_log2 = 2;
        break;
      case iw::kExprI64LoadMem:
      case iw::kExprF64LoadMem:
      case iw::kExprI64StoreMem:
      case iw::kExprF64StoreMem:
      case iw::kExprS128Load8x8S:
      case iw::kExprS128Load8x8U:
      case iw::kExprS128Load16x4S:
      case iw::kExprS128Load16x4U:
      case iw::kExprS128Load32x2S:
      case iw::kExprS128Load32x2U:
      case iw::kExprS128Load64Splat:
      case iw::kExprS128Load64Zero:
      case iw::kExprS128Load64Lane:
      case iw::kExprS128Store64Lane:
        max_log2 = 3;
        break;
      case iw::kExprS128LoadMem:
      case iw::kExprS128StoreMem:
        max_log2 = 4;
        break;
      default:
        Fatal("wasm opcodes: unhandled memarg alignment opcode 0x%x", opcode);
    }
  }
  if (max_align_log2 != nullptr) {
    *max_align_log2 = max_log2;
  }
  if (fixed_align != nullptr) {
    *fixed_align = is_fixed;
  }
  return true;
}

bool DecodeMemArgInstruction(uint32_t opcode,
                             std::span<const uint8_t> inst_bytes,
                             MemArgInstruction* out) {
  const MemArgKind kind = ClassifyMemArg(opcode);
  if (kind == MemArgKind::kNone || inst_bytes.empty()) {
    return false;
  }
  size_t op_len = 0;
  if (!DecodePrefixedOpcodeLen(opcode, inst_bytes, &op_len)) {
    return false;
  }

  size_t pos = op_len;
  uint32_t raw_flags = 0;
  if (!DecodeU32Leb(inst_bytes, &pos, &raw_flags)) {
    return false;
  }
  MemArgInstruction parsed;
  parsed.opcode_bytes.assign(
      inst_bytes.begin(), inst_bytes.begin() + static_cast<ptrdiff_t>(op_len));
  parsed.has_mem_index = (raw_flags & kMemArgHasMemoryIndex) != 0;
  parsed.has_memory_order = (raw_flags & kMemArgHasMemoryOrder) != 0;
  parsed.align_log2 =
      raw_flags & ~(kMemArgHasMemoryIndex | kMemArgHasMemoryOrder);

  if (parsed.has_mem_index &&
      !DecodeU32Leb(inst_bytes, &pos, &parsed.mem_index)) {
    return false;
  }
  if (parsed.has_memory_order) {
    if (pos >= inst_bytes.size()) {
      return false;
    }
    parsed.memory_order = inst_bytes[pos++];
  }
  if (!DecodeU64Leb(inst_bytes, &pos, &parsed.offset)) {
    return false;
  }
  if (kind == MemArgKind::kSimdLane) {
    if (pos >= inst_bytes.size()) {
      return false;
    }
    parsed.has_lane = true;
    parsed.lane = inst_bytes[pos++];
  }
  if (pos != inst_bytes.size()) {
    return false;
  }
  *out = std::move(parsed);
  return true;
}

// Encodes a `MemArgInstruction` back to WebAssembly wire bytes.
std::vector<uint8_t> EncodeMemArgInstruction(const MemArgInstruction& inst) {
  std::vector<uint8_t> out = inst.opcode_bytes;
  uint32_t flags = inst.align_log2;
  if (inst.has_mem_index || inst.mem_index != 0) {
    flags |= kMemArgHasMemoryIndex;
  }
  if (inst.has_memory_order) {
    flags |= kMemArgHasMemoryOrder;
  }
  EncodeU32Leb(flags, &out);
  if ((flags & kMemArgHasMemoryIndex) != 0) {
    EncodeU32Leb(inst.mem_index, &out);
  }
  if ((flags & kMemArgHasMemoryOrder) != 0) {
    out.push_back(inst.memory_order);
  }
  EncodeU64Leb(inst.offset, &out);
  if (inst.has_lane) {
    out.push_back(inst.lane);
  }
  return out;
}

namespace {

struct ProposalTag {
  const char* proposal;
  const char* flag;
};

// Maps each V8 opcode to its WebAssembly proposal and its status under the
// base flags of `presets/wasm.json`.
ProposalTag ClassifyOpcode(iw::WasmOpcode op) {
  if (iw::WasmOpcodes::IsFP16SimdOpcode(op) || op == iw::kExprF32LoadMemF16 ||
      op == iw::kExprF32StoreMemF16) {
    return {"fp16", "--wasm-fp16 (off)"};
  }
  if (iw::WasmOpcodes::IsRelaxedSimdOpcode(op)) {
    return {"relaxed-simd", "always-on"};
  }
  switch (op) {
    case iw::kExprUnreachable:
    case iw::kExprNop:
    case iw::kExprBlock:
    case iw::kExprLoop:
    case iw::kExprIf:
    case iw::kExprElse:
    case iw::kExprEnd:
    case iw::kExprBr:
    case iw::kExprBrIf:
    case iw::kExprBrTable:
    case iw::kExprReturn:
    case iw::kExprCallFunction:
    case iw::kExprCallIndirect:
    case iw::kExprDrop:
    case iw::kExprSelect:
    case iw::kExprLocalGet:
    case iw::kExprLocalSet:
    case iw::kExprLocalTee:
    case iw::kExprGlobalGet:
    case iw::kExprGlobalSet:
    case iw::kExprI32Const:
    case iw::kExprI64Const:
    case iw::kExprF32Const:
    case iw::kExprF64Const:
    case iw::kExprMemorySize:
    case iw::kExprMemoryGrow:
      return {"mvp", "always-on"};
#define CASE_MVP(name, ...) case iw::kExpr##name:
      FOREACH_SIMPLE_OPCODE(CASE_MVP)
      return {"mvp", "always-on"};
#undef CASE_MVP
    case iw::kExprI32LoadMem:
    case iw::kExprI64LoadMem:
    case iw::kExprF32LoadMem:
    case iw::kExprF64LoadMem:
    case iw::kExprI32LoadMem8S:
    case iw::kExprI32LoadMem8U:
    case iw::kExprI32LoadMem16S:
    case iw::kExprI32LoadMem16U:
    case iw::kExprI64LoadMem8S:
    case iw::kExprI64LoadMem8U:
    case iw::kExprI64LoadMem16S:
    case iw::kExprI64LoadMem16U:
    case iw::kExprI64LoadMem32S:
    case iw::kExprI64LoadMem32U:
    case iw::kExprI32StoreMem:
    case iw::kExprI64StoreMem:
    case iw::kExprF32StoreMem:
    case iw::kExprF64StoreMem:
    case iw::kExprI32StoreMem8:
    case iw::kExprI32StoreMem16:
    case iw::kExprI64StoreMem8:
    case iw::kExprI64StoreMem16:
    case iw::kExprI64StoreMem32:
      return {"mvp", "always-on"};
#define CASE_SIGN_EXT(name, ...) case iw::kExpr##name:
      FOREACH_SIGN_EXTENSION_OPCODE(CASE_SIGN_EXT)
      return {"sign-extension", "always-on"};
#undef CASE_SIGN_EXT
    case iw::kExprI32SConvertSatF32:
    case iw::kExprI32UConvertSatF32:
    case iw::kExprI32SConvertSatF64:
    case iw::kExprI32UConvertSatF64:
    case iw::kExprI64SConvertSatF32:
    case iw::kExprI64UConvertSatF32:
    case iw::kExprI64SConvertSatF64:
    case iw::kExprI64UConvertSatF64:
      return {"non-trapping-f2i", "always-on"};
    case iw::kExprMemoryInit:
    case iw::kExprDataDrop:
    case iw::kExprMemoryCopy:
    case iw::kExprMemoryFill:
    case iw::kExprTableInit:
    case iw::kExprElemDrop:
    case iw::kExprTableCopy:
      return {"bulk-memory", "always-on"};
    case iw::kExprSelectWithType:
    case iw::kExprTableGet:
    case iw::kExprTableSet:
    case iw::kExprTableGrow:
    case iw::kExprTableSize:
    case iw::kExprTableFill:
    case iw::kExprRefNull:
    case iw::kExprRefIsNull:
    case iw::kExprRefFunc:
      return {"reference-types", "always-on"};
    case iw::kExprReturnCall:
    case iw::kExprReturnCallIndirect:
      return {"tail-call", "always-on"};
    case iw::kExprCallRef:
    case iw::kExprReturnCallRef:
    case iw::kExprRefAsNonNull:
    case iw::kExprBrOnNull:
    case iw::kExprBrOnNonNull:
      return {"typed-funcref", "always-on"};
    case iw::kExprTry:
    case iw::kExprCatch:
    case iw::kExprCatchAll:
    case iw::kExprDelegate:
    case iw::kExprRethrow:
      return {"legacy-eh", "default (--wasm-legacy-eh)"};
    case iw::kExprThrow:
    case iw::kExprTryTable:
    case iw::kExprThrowRef:
      return {"exnref", "always-on"};
#define CASE_SIMD_MVP(name, ...) case iw::kExpr##name:
      FOREACH_SIMD_MVP_0_OPERAND_OPCODE(CASE_SIMD_MVP)
      FOREACH_SIMD_MASK_OPERAND_OPCODE(CASE_SIMD_MVP)
      FOREACH_SIMD_MEM_OPCODE(CASE_SIMD_MVP)
      FOREACH_SIMD_MEM_1_OPERAND_OPCODE(CASE_SIMD_MVP)
      FOREACH_SIMD_CONST_OPCODE(CASE_SIMD_MVP)
      return {"simd", "always-on"};
#undef CASE_SIMD_MVP
    case iw::kExprI8x16ExtractLaneS:
    case iw::kExprI8x16ExtractLaneU:
    case iw::kExprI16x8ExtractLaneS:
    case iw::kExprI16x8ExtractLaneU:
    case iw::kExprI32x4ExtractLane:
    case iw::kExprI64x2ExtractLane:
    case iw::kExprF32x4ExtractLane:
    case iw::kExprF64x2ExtractLane:
    case iw::kExprI8x16ReplaceLane:
    case iw::kExprI16x8ReplaceLane:
    case iw::kExprI32x4ReplaceLane:
    case iw::kExprI64x2ReplaceLane:
    case iw::kExprF32x4ReplaceLane:
    case iw::kExprF64x2ReplaceLane:
      return {"simd", "always-on"};
#define CASE_ATOMIC(name, ...) case iw::kExpr##name:
      FOREACH_ATOMIC_OPCODE(CASE_ATOMIC)
      FOREACH_ATOMIC_0_OPERAND_OPCODE(CASE_ATOMIC)
      return {"threads", "always-on"};
#undef CASE_ATOMIC
    case iw::kExprRefEq:
    case iw::kExprStructNew:
    case iw::kExprStructNewDefault:
    case iw::kExprStructGet:
    case iw::kExprStructGetS:
    case iw::kExprStructGetU:
    case iw::kExprStructSet:
    case iw::kExprArrayNew:
    case iw::kExprArrayNewDefault:
    case iw::kExprArrayNewFixed:
    case iw::kExprArrayNewData:
    case iw::kExprArrayNewElem:
    case iw::kExprArrayGet:
    case iw::kExprArrayGetS:
    case iw::kExprArrayGetU:
    case iw::kExprArraySet:
    case iw::kExprArrayLen:
    case iw::kExprArrayFill:
    case iw::kExprArrayCopy:
    case iw::kExprArrayInitData:
    case iw::kExprArrayInitElem:
    case iw::kExprRefTest:
    case iw::kExprRefTestNull:
    case iw::kExprRefCast:
    case iw::kExprRefCastNull:
    case iw::kExprBrOnCast:
    case iw::kExprBrOnCastFail:
    case iw::kExprAnyConvertExtern:
    case iw::kExprExternConvertAny:
    case iw::kExprRefI31:
    case iw::kExprI31GetS:
    case iw::kExprI31GetU:
      return {"gc", "always-on"};
#define CASE_WIDE(name, ...) case iw::kExpr##name:
      FOREACH_NUMERIC_OPCODE_WIDE(CASE_WIDE)
      return {"wide-arithmetic", "--wasm-staging (on)"};
#undef CASE_WIDE
    case iw::kExprStructNewDesc:
    case iw::kExprStructNewDefaultDesc:
    case iw::kExprRefGetDesc:
    case iw::kExprRefCastDescEq:
    case iw::kExprRefCastDescEqNull:
    case iw::kExprBrOnCastDescEq:
    case iw::kExprBrOnCastDescEqFail:
      return {"custom-descriptors", "--wasm-staging (on)"};
    case iw::kExprStringNewUtf8:
    case iw::kExprStringNewWtf16:
    case iw::kExprStringConst:
    case iw::kExprStringMeasureUtf8:
    case iw::kExprStringMeasureWtf8:
    case iw::kExprStringMeasureWtf16:
    case iw::kExprStringEncodeUtf8:
    case iw::kExprStringEncodeWtf16:
    case iw::kExprStringConcat:
    case iw::kExprStringEq:
    case iw::kExprStringIsUSVSequence:
    case iw::kExprStringNewLossyUtf8:
    case iw::kExprStringNewWtf8:
    case iw::kExprStringEncodeLossyUtf8:
    case iw::kExprStringEncodeWtf8:
    case iw::kExprStringNewUtf8Try:
    case iw::kExprStringAsWtf8:
    case iw::kExprStringViewWtf8Advance:
    case iw::kExprStringViewWtf8EncodeUtf8:
    case iw::kExprStringViewWtf8Slice:
    case iw::kExprStringViewWtf8EncodeLossyUtf8:
    case iw::kExprStringViewWtf8EncodeWtf8:
    case iw::kExprStringAsWtf16:
    case iw::kExprStringViewWtf16Length:
    case iw::kExprStringViewWtf16GetCodeunit:
    case iw::kExprStringViewWtf16Encode:
    case iw::kExprStringViewWtf16Slice:
    case iw::kExprStringAsIter:
    case iw::kExprStringViewIterNext:
    case iw::kExprStringViewIterAdvance:
    case iw::kExprStringViewIterRewind:
    case iw::kExprStringViewIterSlice:
    case iw::kExprStringCompare:
    case iw::kExprStringFromCodePoint:
    case iw::kExprStringHash:
    case iw::kExprStringNewUtf8Array:
    case iw::kExprStringNewWtf16Array:
    case iw::kExprStringEncodeUtf8Array:
    case iw::kExprStringEncodeWtf16Array:
    case iw::kExprStringNewLossyUtf8Array:
    case iw::kExprStringNewWtf8Array:
    case iw::kExprStringEncodeLossyUtf8Array:
    case iw::kExprStringEncodeWtf8Array:
    case iw::kExprStringNewUtf8ArrayTry:
      return {"stringref", "--experimental-fuzzing (on)"};
    case iw::kExprRefI31Shared:
#define CASE_ATOMIC_GC(name, ...) case iw::kExpr##name:
      FOREACH_ATOMIC_GC_OPCODE(CASE_ATOMIC_GC)
      return {"shared-everything", "--wasm-shared (off)"};
#undef CASE_ATOMIC_GC
#define CASE_WASMFX(name, ...) case iw::kExpr##name:
      FOREACH_WASMFX_OPCODE(CASE_WASMFX)
      return {"wasmfx", "--wasm-wasmfx (off)"};
#undef CASE_WASMFX
    case iw::kExprRefCastNop:
      return {"non-standard", "--wasm-ref-cast-nop (off)"};
    case iw::kExprNopForTestingUnsupportedInLiftoff:
      return {"testing", "--enable-testing-opcode-in-wasm (off)"};
    default:
      return {"unknown", "unknown"};
  }
}

std::vector<OpcodeInfo>* BuildAllV8Opcodes() {
  auto* list = new std::vector<OpcodeInfo>();
  std::unordered_set<uint32_t> seen;
  auto add = [&](iw::WasmOpcode op) {
    const uint32_t code = static_cast<uint32_t>(op);
    if (!seen.insert(code).second) {
      return;
    }
    const ProposalTag tag = ClassifyOpcode(op);
    list->push_back(OpcodeInfo{code, iw::WasmOpcodes::OpcodeName(op),
                               tag.proposal, tag.flag});
  };
#define ADD_V8_OPCODE(name, ...) add(iw::kExpr##name);
  FOREACH_OPCODE(ADD_V8_OPCODE)
#undef ADD_V8_OPCODE
  return list;
}

std::vector<ExcludedSynthOpcode>* BuildExcludedSynthOpcodes() {
  auto* list = new std::vector<ExcludedSynthOpcode>();
  auto add = [&](iw::WasmOpcode op, const char* reason) {
    list->push_back(ExcludedSynthOpcode{static_cast<uint32_t>(op), reason});
  };

  // Off-by-default V8 testing and non-standard experiment opcodes.
  add(iw::kExprNopForTestingUnsupportedInLiftoff,
      "testing opcode behind --enable-testing-opcode-in-wasm (off)");
  add(iw::kExprRefCastNop,
      "non-standard experiment behind --wasm-ref-cast-nop (off)");

  // Experimental proposals disabled in presets/wasm.json.
  constexpr const char* kWasmFxReason =
      "experimental wasmfx proposal behind --wasm-wasmfx (off)";
#define ADD_WASMFX(name, ...) add(iw::kExpr##name, kWasmFxReason);
  FOREACH_WASMFX_OPCODE(ADD_WASMFX)
#undef ADD_WASMFX

  constexpr const char* kSharedReason =
      "experimental shared-everything proposal behind "
      "--wasm-shared (off)";
  add(iw::kExprRefI31Shared, kSharedReason);
#define ADD_SHARED(name, ...) add(iw::kExpr##name, kSharedReason);
  FOREACH_ATOMIC_GC_OPCODE(ADD_SHARED)
#undef ADD_SHARED

  return list;
}

const std::unordered_map<uint32_t, size_t>& OpcodeIndexMap() {
  static const auto* kIndex = [] {
    auto* map = new std::unordered_map<uint32_t, size_t>();
    const std::vector<OpcodeInfo>& all = AllV8Opcodes();
    map->reserve(all.size());
    for (size_t i = 0; i < all.size(); ++i) {
      map->emplace(all[i].opcode, i);
    }
    return map;
  }();
  return *kIndex;
}

const char* ClassifySemanticFamily(const OpcodeInfo& info) {
  const iw::WasmOpcode op = static_cast<iw::WasmOpcode>(info.opcode);
  switch (op) {
    case iw::kExprCallFunction:
      return "call_direct";
    case iw::kExprCallIndirect:
      return "call_indirect";
    case iw::kExprCallRef:
      return "call_ref";
    case iw::kExprReturnCall:
    case iw::kExprReturnCallIndirect:
    case iw::kExprReturnCallRef:
      return "return_call";
    case iw::kExprBrTable:
      return "br_table";
    case iw::kExprUnreachable:
    case iw::kExprNop:
    case iw::kExprBlock:
    case iw::kExprLoop:
    case iw::kExprIf:
    case iw::kExprElse:
    case iw::kExprEnd:
    case iw::kExprBr:
    case iw::kExprBrIf:
    case iw::kExprReturn:
    case iw::kExprDrop:
    case iw::kExprSelect:
    case iw::kExprSelectWithType:
      return "control";
    case iw::kExprLocalGet:
    case iw::kExprLocalSet:
    case iw::kExprLocalTee:
    case iw::kExprGlobalGet:
    case iw::kExprGlobalSet:
      return "locals_globals";
    case iw::kExprMemorySize:
    case iw::kExprMemoryGrow:
    case iw::kExprI32LoadMem:
    case iw::kExprI64LoadMem:
    case iw::kExprF32LoadMem:
    case iw::kExprF64LoadMem:
    case iw::kExprI32LoadMem8S:
    case iw::kExprI32LoadMem8U:
    case iw::kExprI32LoadMem16S:
    case iw::kExprI32LoadMem16U:
    case iw::kExprI64LoadMem8S:
    case iw::kExprI64LoadMem8U:
    case iw::kExprI64LoadMem16S:
    case iw::kExprI64LoadMem16U:
    case iw::kExprI64LoadMem32S:
    case iw::kExprI64LoadMem32U:
    case iw::kExprI32StoreMem:
    case iw::kExprI64StoreMem:
    case iw::kExprF32StoreMem:
    case iw::kExprF64StoreMem:
    case iw::kExprI32StoreMem8:
    case iw::kExprI32StoreMem16:
    case iw::kExprI64StoreMem8:
    case iw::kExprI64StoreMem16:
    case iw::kExprI64StoreMem32:
      return "memory";
    case iw::kExprStructNew:
    case iw::kExprStructNewDefault:
    case iw::kExprStructGet:
    case iw::kExprStructGetS:
    case iw::kExprStructGetU:
    case iw::kExprStructSet:
      return "gc_structs";
    case iw::kExprArrayNew:
    case iw::kExprArrayNewDefault:
    case iw::kExprArrayNewFixed:
    case iw::kExprArrayNewData:
    case iw::kExprArrayNewElem:
    case iw::kExprArrayGet:
    case iw::kExprArrayGetS:
    case iw::kExprArrayGetU:
    case iw::kExprArraySet:
    case iw::kExprArrayLen:
    case iw::kExprArrayFill:
    case iw::kExprArrayCopy:
    case iw::kExprArrayInitData:
    case iw::kExprArrayInitElem:
      return "gc_arrays";
    case iw::kExprRefTest:
    case iw::kExprRefTestNull:
    case iw::kExprRefCast:
    case iw::kExprRefCastNull:
    case iw::kExprBrOnCast:
    case iw::kExprBrOnCastFail:
    case iw::kExprAnyConvertExtern:
    case iw::kExprExternConvertAny:
    case iw::kExprRefI31:
    case iw::kExprI31GetS:
    case iw::kExprI31GetU:
      return "gc_casts";
    case iw::kExprRefEq:
    case iw::kExprRefNull:
    case iw::kExprRefIsNull:
    case iw::kExprRefFunc:
    case iw::kExprRefAsNonNull:
    case iw::kExprBrOnNull:
    case iw::kExprBrOnNonNull:
    case iw::kExprTableGet:
    case iw::kExprTableSet:
    case iw::kExprTableGrow:
    case iw::kExprTableSize:
    case iw::kExprTableFill:
      return "tables_refs";
    default:
      break;
  }
  const std::string_view prop = info.proposal;
  if (prop == "mvp") {
    const std::string_view name = info.name;
    if (name.starts_with("f32.") || name.starts_with("f64.") ||
        name.find("trunc_f") != std::string_view::npos ||
        name.find("reinterpret_f") != std::string_view::npos) {
      return "float";
    }
    if (name.starts_with("i64.")) {
      return "int64";
    }
    if (name.starts_with("i32.")) {
      return "int32";
    }
    return "other";
  }
  if (prop == "sign-extension" || prop == "non-trapping-f2i") {
    return "sign_and_sat";
  }
  if (prop == "bulk-memory") {
    return "bulk_memory";
  }
  if (prop == "simd" || prop == "relaxed-simd") {
    return "simd";
  }
  if (prop == "threads") {
    return "atomics";
  }
  if (prop == "exnref") {
    return "eh_exnref";
  }
  if (prop == "legacy-eh") {
    return "eh_legacy";
  }
  if (prop == "stringref") {
    return "stringref";
  }
  if (prop == "custom-descriptors") {
    return "custom_descriptors";
  }
  if (prop == "wide-arithmetic") {
    return "wide_arithmetic";
  }
  return "experimental_or_other";
}

}  // namespace

const std::vector<OpcodeInfo>& AllV8Opcodes() {
  static const std::vector<OpcodeInfo>* kAll = BuildAllV8Opcodes();
  return *kAll;
}

const std::vector<ExcludedSynthOpcode>& AllExcludedSynthOpcodes() {
  static const std::vector<ExcludedSynthOpcode>* kExcluded =
      BuildExcludedSynthOpcodes();
  return *kExcluded;
}

const OpcodeInfo* FindOpcodeInfo(uint32_t opcode) {
  const auto& map = OpcodeIndexMap();
  auto it = map.find(opcode);
  if (it == map.end()) {
    return nullptr;
  }
  return &AllV8Opcodes()[it->second];
}

const char* OpcodeFamilyName(uint32_t opcode) {
  const OpcodeInfo* info = FindOpcodeInfo(opcode);
  if (info == nullptr) {
    return "other";
  }
  return ClassifySemanticFamily(*info);
}

const std::vector<const char*>& AllOpcodeFamilies() {
  static const auto* kFamilies = new std::vector<const char*>({
      "control",
      "br_table",
      "call_direct",
      "call_indirect",
      "call_ref",
      "return_call",
      "locals_globals",
      "int32",
      "int64",
      "float",
      "sign_and_sat",
      "memory",
      "bulk_memory",
      "tables_refs",
      "gc_structs",
      "gc_arrays",
      "gc_casts",
      "simd",
      "atomics",
      "eh_exnref",
      "eh_legacy",
      "stringref",
      "custom_descriptors",
      "wide_arithmetic",
      "experimental_or_other",
      "other",
  });
  return *kFamilies;
}

bool CountModuleOpcodes(std::span<const uint8_t> bytes,
                        std::unordered_map<uint32_t, uint64_t>* counts,
                        std::unordered_map<uint32_t, uint64_t>* module_hits,
                        std::string* error) {
  std::shared_ptr<const ModuleAnalysis> analysis = AnalyzeModule(bytes, error);
  if (analysis == nullptr) {
    return false;
  }
  std::unordered_set<uint32_t> module_seen;
  for (const FunctionAnalysis& fn : analysis->functions) {
    const uint64_t body_end_u64 =
        static_cast<uint64_t>(fn.body_offset) + fn.body_size;
    if (fn.code_offset > body_end_u64 || body_end_u64 > bytes.size()) {
      if (error != nullptr) {
        *error = "function body bounds exceed module size";
      }
      return false;
    }
    const uint32_t body_end_offset = static_cast<uint32_t>(body_end_u64);
    const uint8_t* const body_end = bytes.data() + body_end_offset;
    uint32_t offset = fn.code_offset;
    while (offset < body_end_offset) {
      const uint8_t* const pc = bytes.data() + offset;
      const uint32_t len = iw::OpcodeLength(pc, body_end);
      if (len == 0 || offset + len > body_end_offset) {
        if (error != nullptr) {
          *error = "invalid instruction length in function body";
        }
        return false;
      }
      const iw::WasmOpcode first = static_cast<iw::WasmOpcode>(*pc);
      iw::WasmOpcode full_op = first;
      if (iw::WasmOpcodes::IsPrefixOpcode(first)) {
        iw::Decoder op_decoder(pc, body_end);
        full_op =
            op_decoder.read_prefixed_opcode<iw::Decoder::NoValidationTag>(pc)
                .first;
      }
      const uint32_t code = static_cast<uint32_t>(full_op);
      if (counts != nullptr) {
        (*counts)[code]++;
      }
      module_seen.insert(code);
      offset += len;
    }
  }
  if (module_hits != nullptr) {
    for (uint32_t code : module_seen) {
      (*module_hits)[code]++;
    }
  }
  return true;
}

}  // namespace wasm
}  // namespace redline
