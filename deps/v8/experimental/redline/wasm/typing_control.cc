// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <algorithm>
#include <cstdint>
#include <queue>
#include <span>
#include <utility>
#include <vector>

#include "experimental/redline/wasm/typing.h"
#include "experimental/redline/wasm/typing_v8_internal.h"
#include "src/base/vector.h"
#include "src/wasm/decoder.h"
#include "src/wasm/function-body-decoder-impl.h"
#include "src/wasm/struct-types.h"
#include "src/wasm/wasm-constants.h"
#include "src/wasm/wasm-module.h"
#include "src/wasm/wasm-opcodes-inl.h"
#include "src/wasm/wasm-opcodes.h"

namespace redline {
namespace wasm {

namespace {

namespace iw = v8::internal::wasm;

uint32_t BlockParamCount(v8::base::Vector<const uint8_t> wire_bytes,
                         const iw::WasmModule& v8_module,
                         const InstructionRecord& inst) {
  if (inst.length < 2) {
    return 0;
  }
  const uint8_t* const pc = wire_bytes.begin() + inst.offset;
  const uint8_t* const end = pc + inst.length;
  iw::Decoder dec(pc + 1, end);
  const auto [val, len] = dec.read_i33v<iw::Decoder::NoValidationTag>(pc + 1);
  if (len == 0 || val < 0) {
    return 0;
  }
  const uint32_t ti = static_cast<uint32_t>(val);
  if (ti < v8_module.types.size() &&
      v8_module.has_signature(iw::ModuleTypeIndex{ti})) {
    return static_cast<uint32_t>(
        v8_module.signature(iw::ModuleTypeIndex{ti})->parameter_count());
  }
  return 0;
}

bool DecodeBranchDepths(v8::base::Vector<const uint8_t> wire_bytes,
                        const InstructionRecord& inst,
                        std::vector<uint32_t>* out_depths) {
  out_depths->clear();
  const auto op = static_cast<iw::WasmOpcode>(inst.opcode);
  const uint8_t* const pc = wire_bytes.begin() + inst.offset;
  const uint8_t* const end = pc + inst.length;
  const uint32_t op_len = detail::OpcodePrefixLen(pc, end);
  if (op_len >= inst.length) {
    return false;
  }
  iw::Decoder dec(pc, end);
  switch (op) {
    case iw::kExprBr:
    case iw::kExprBrIf:
    case iw::kExprBrOnNull:
    case iw::kExprBrOnNonNull: {
      iw::BranchDepthImmediate imm(&dec, pc + op_len,
                                   iw::Decoder::NoValidationTag{});
      out_depths->push_back(imm.depth);
      return true;
    }
    case iw::kExprBrTable: {
      iw::BranchTableImmediate imm(&dec, pc + op_len,
                                   iw::Decoder::NoValidationTag{});
      iw::BranchTableIterator<iw::Decoder::NoValidationTag> it(&dec, imm);
      while (it.has_next()) {
        out_depths->push_back(it.next());
      }
      return !out_depths->empty();
    }
    case iw::kExprBrOnCast:
    case iw::kExprBrOnCastFail:
    case iw::kExprBrOnCastDescEq:
    case iw::kExprBrOnCastDescEqFail: {
      iw::BrOnCastImmediate flags(&dec, pc + op_len,
                                  iw::Decoder::NoValidationTag{});
      iw::BranchDepthImmediate imm(&dec, pc + op_len + flags.length,
                                   iw::Decoder::NoValidationTag{});
      out_depths->push_back(imm.depth);
      return true;
    }
    default:
      return false;
  }
}

uint32_t InstructionPopCount(v8::base::Vector<const uint8_t> wire_bytes,
                             const iw::WasmModule& v8_module,
                             const FunctionAnalysis& func,
                             const InstructionRecord& inst, uint32_t h_after) {
  const auto op = static_cast<iw::WasmOpcode>(inst.opcode);
  const uint8_t prefix = iw::WasmOpcodes::ExtractPrefix(op);
  if (prefix == 0 || prefix == iw::kSimdPrefix ||
      prefix == iw::kNumericPrefix) {
    if (const iw::FunctionSig* sig = iw::WasmOpcodes::Signature(op);
        sig != nullptr) {
      return static_cast<uint32_t>(sig->parameter_count());
    }
  } else if (prefix == iw::kAtomicPrefix) {
    if (const iw::FunctionSig* sig =
            iw::WasmOpcodes::SignatureForAtomicOp(op, false);
        sig != nullptr) {
      return static_cast<uint32_t>(sig->parameter_count());
    }
  }
  switch (op) {
    case iw::kExprUnreachable:
    case iw::kExprNop:
    case iw::kExprBlock:
    case iw::kExprLoop:
    case iw::kExprTry:
    case iw::kExprTryTable:
    case iw::kExprElse:
    case iw::kExprEnd:
    case iw::kExprCatch:
    case iw::kExprCatchAll:
    case iw::kExprDelegate:
    case iw::kExprRethrow:
    case iw::kExprBr:
    case iw::kExprI32Const:
    case iw::kExprI64Const:
    case iw::kExprF32Const:
    case iw::kExprF64Const:
    case iw::kExprS128Const:
    case iw::kExprLocalGet:
    case iw::kExprGlobalGet:
    case iw::kExprRefNull:
    case iw::kExprRefFunc:
    case iw::kExprMemorySize:
    case iw::kExprTableSize:
    case iw::kExprStructNewDefault:
    case iw::kExprDataDrop:
    case iw::kExprElemDrop:
    case iw::kExprStringConst:
      return 0;
    case iw::kExprDrop:
    case iw::kExprLocalSet:
    case iw::kExprLocalTee:
    case iw::kExprGlobalSet:
    case iw::kExprIf:
    case iw::kExprBrIf:
    case iw::kExprBrTable:
    case iw::kExprBrOnNull:
    case iw::kExprBrOnNonNull:
    case iw::kExprBrOnCast:
    case iw::kExprBrOnCastFail:
    case iw::kExprMemoryGrow:
    case iw::kExprTableGet:
    case iw::kExprRefIsNull:
    case iw::kExprRefAsNonNull:
    case iw::kExprRefTest:
    case iw::kExprRefTestNull:
    case iw::kExprRefCast:
    case iw::kExprRefCastNull:
    case iw::kExprRefI31:
    case iw::kExprI31GetS:
    case iw::kExprI31GetU:
    case iw::kExprAnyConvertExtern:
    case iw::kExprExternConvertAny:
    case iw::kExprStructGet:
    case iw::kExprStructGetS:
    case iw::kExprStructGetU:
    case iw::kExprStructNewDefaultDesc:
    case iw::kExprRefGetDesc:
    case iw::kExprArrayLen:
    case iw::kExprArrayNewDefault:
    case iw::kExprThrowRef:
    case iw::kExprStringMeasureUtf8:
    case iw::kExprStringMeasureWtf8:
    case iw::kExprStringMeasureWtf16:
    case iw::kExprStringIsUSVSequence:
    case iw::kExprStringAsWtf8:
    case iw::kExprStringAsWtf16:
    case iw::kExprStringViewWtf16Length:
    case iw::kExprStringAsIter:
    case iw::kExprStringViewIterNext:
    case iw::kExprStringFromCodePoint:
    case iw::kExprStringHash:
#define CASE_LOAD_MEM(name, ...) case iw::kExpr##name:
      FOREACH_LOAD_MEM_OPCODE(CASE_LOAD_MEM)
#undef CASE_LOAD_MEM
    case iw::kExprS128LoadMem:
    case iw::kExprS128Load8x8S:
    case iw::kExprS128Load8x8U:
    case iw::kExprS128Load16x4S:
    case iw::kExprS128Load16x4U:
    case iw::kExprS128Load32x2S:
    case iw::kExprS128Load32x2U:
    case iw::kExprS128Load8Splat:
    case iw::kExprS128Load16Splat:
    case iw::kExprS128Load32Splat:
    case iw::kExprS128Load64Splat:
    case iw::kExprS128Load32Zero:
    case iw::kExprS128Load64Zero:
      return 1;
    case iw::kExprRefCastDescEq:
    case iw::kExprRefCastDescEqNull:
    case iw::kExprBrOnCastDescEq:
    case iw::kExprBrOnCastDescEqFail:
    case iw::kExprS128Load8Lane:
    case iw::kExprS128Load16Lane:
    case iw::kExprS128Load32Lane:
    case iw::kExprS128Load64Lane:
    case iw::kExprTableSet:
    case iw::kExprTableGrow:
    case iw::kExprStructSet:
    case iw::kExprArrayGet:
    case iw::kExprArrayGetS:
    case iw::kExprArrayGetU:
    case iw::kExprArrayNew:
    case iw::kExprArrayNewData:
    case iw::kExprArrayNewElem:
    case iw::kExprI64MulWideS:
    case iw::kExprI64MulWideU:
    case iw::kExprStringNewUtf8:
    case iw::kExprStringNewWtf16:
    case iw::kExprStringNewLossyUtf8:
    case iw::kExprStringNewWtf8:
    case iw::kExprStringNewUtf8Try:
    case iw::kExprStringEncodeUtf8:
    case iw::kExprStringEncodeWtf16:
    case iw::kExprStringEncodeLossyUtf8:
    case iw::kExprStringEncodeWtf8:
    case iw::kExprStringConcat:
    case iw::kExprStringEq:
    case iw::kExprStringCompare:
    case iw::kExprStringViewWtf16GetCodeunit:
    case iw::kExprStringViewIterAdvance:
    case iw::kExprStringViewIterRewind:
    case iw::kExprStringViewIterSlice:
    case iw::kExprRefEq:
      return 2;
    case iw::kExprSelect:
    case iw::kExprSelectWithType:
    case iw::kExprTableFill:
    case iw::kExprTableCopy:
    case iw::kExprTableInit:
    case iw::kExprArraySet:
    case iw::kExprMemoryCopy:
    case iw::kExprMemoryFill:
    case iw::kExprMemoryInit:
    case iw::kExprStringViewWtf8Advance:
    case iw::kExprStringViewWtf8Slice:
    case iw::kExprStringViewWtf16Slice:
    case iw::kExprStringNewUtf8Array:
    case iw::kExprStringNewWtf16Array:
    case iw::kExprStringNewLossyUtf8Array:
    case iw::kExprStringNewWtf8Array:
    case iw::kExprStringNewUtf8ArrayTry:
    case iw::kExprStringEncodeUtf8Array:
    case iw::kExprStringEncodeWtf16Array:
    case iw::kExprStringEncodeLossyUtf8Array:
    case iw::kExprStringEncodeWtf8Array:
      return 3;
    case iw::kExprArrayFill:
    case iw::kExprArrayInitData:
    case iw::kExprArrayInitElem:
    case iw::kExprI64Add128:
    case iw::kExprI64Sub128:
    case iw::kExprStringViewWtf8EncodeUtf8:
    case iw::kExprStringViewWtf8EncodeLossyUtf8:
    case iw::kExprStringViewWtf8EncodeWtf8:
    case iw::kExprStringViewWtf16Encode:
      return 4;
    case iw::kExprArrayCopy:
      return 5;
    case iw::kExprReturn:
      return static_cast<uint32_t>(func.results.size());
    case iw::kExprCallFunction:
    case iw::kExprReturnCall: {
      uint32_t fi = 0;
      if (detail::DecodeSingleU32Imm(wire_bytes, inst, &fi) &&
          fi < v8_module.functions.size()) {
        return static_cast<uint32_t>(
            v8_module.functions[fi].sig->parameter_count());
      }
      return 0;
    }
    case iw::kExprCallIndirect:
    case iw::kExprReturnCallIndirect:
    case iw::kExprCallRef:
    case iw::kExprReturnCallRef: {
      uint32_t si = 0;
      if (detail::DecodeSingleU32Imm(wire_bytes, inst, &si) &&
          si < v8_module.types.size() &&
          v8_module.has_signature(iw::ModuleTypeIndex{si})) {
        return static_cast<uint32_t>(
                   v8_module.signature(iw::ModuleTypeIndex{si})
                       ->parameter_count()) +
               1;
      }
      return 1;
    }
    case iw::kExprThrow: {
      uint32_t ti = 0;
      if (detail::DecodeSingleU32Imm(wire_bytes, inst, &ti) &&
          ti < v8_module.tags.size() && v8_module.tags[ti].sig != nullptr) {
        return static_cast<uint32_t>(v8_module.tags[ti].sig->parameter_count());
      }
      return 0;
    }
    case iw::kExprStructNew:
    case iw::kExprStructNewDesc: {
      uint32_t ti = 0;
      if (detail::DecodeSingleU32Imm(wire_bytes, inst, &ti) &&
          ti < v8_module.types.size() &&
          v8_module.has_struct(iw::ModuleTypeIndex{ti})) {
        const uint32_t fields =
            v8_module.struct_type(iw::ModuleTypeIndex{ti})->field_count();
        return op == iw::kExprStructNewDesc ? fields + 1 : fields;
      }
      return 0;
    }
    case iw::kExprArrayNewFixed: {
      const uint8_t* const pc = wire_bytes.begin() + inst.offset;
      const uint8_t* const end = pc + inst.length;
      const uint32_t op_len = detail::OpcodePrefixLen(pc, end);
      if (op_len < inst.length) {
        iw::Decoder dec(pc + op_len, end);
        const auto [ti, ti_len] =
            dec.read_u32v<iw::Decoder::NoValidationTag>(pc + op_len);
        (void)ti;
        if (op_len + ti_len < inst.length) {
          const auto [arr_len, arr_len_bytes] =
              dec.read_u32v<iw::Decoder::NoValidationTag>(pc + op_len + ti_len);
          if (arr_len_bytes > 0) {
            return arr_len;
          }
        }
      }
      return 0;
    }
    default:
      return inst.stack_height > h_after ? inst.stack_height - h_after : 0;
  }
}

void AppendUniqueU32(uint32_t value, std::vector<uint32_t>* out) {
  if (out->size() < 16) {
    if (std::ranges::find(*out, value) == out->end()) {
      out->push_back(value);
    }
    return;
  }
  if (out->back() != value) {
    out->push_back(value);
  }
}

void SortAndDedupLargeVectors(std::vector<std::vector<uint32_t>>* lists) {
  for (std::vector<uint32_t>& vec : *lists) {
    if (vec.size() >= 16) {
      std::sort(vec.begin(), vec.end());
      vec.erase(std::unique(vec.begin(), vec.end()), vec.end());
    }
  }
}

struct FunctionControlData {
  static constexpr uint32_t kNone = UINT32_MAX;

  struct OpenFrame {
    uint32_t open_idx = 0;
    uint32_t body_depth = 0;
    uint32_t base_height = 0;
    uint32_t entry_height = 0;
    std::vector<uint32_t> entry_producers;
    bool is_loop = false;
    bool is_if = false;
  };
  struct LoopRange {
    uint32_t open_idx = 0;
    uint32_t end_idx = 0;
    uint32_t body_depth = 0;
  };
  struct SliceRange {
    uint32_t offset = 0;
    uint32_t count = 0;
  };

  std::vector<LoopRange> loops;
  std::vector<uint32_t> enclosing_frame;
  std::vector<uint8_t> is_if_frame;
  std::vector<uint8_t> is_loop_frame;
  std::vector<std::vector<uint32_t>> inputs;
  std::vector<std::vector<uint32_t>> block_producers;
  std::vector<std::vector<uint32_t>> block_exits;
  std::vector<std::vector<uint32_t>> local_writes;
  std::vector<std::vector<uint32_t>> global_writes;
  std::vector<uint32_t> frame_prod_pool;
  std::vector<SliceRange> frame_prods;
  std::vector<uint32_t> wait_timeout_prods;
  std::vector<uint8_t> visited;
  std::vector<uint8_t> local_done;
  std::vector<uint8_t> global_done;
  std::vector<uint8_t> if_enqueued_upward;
  std::vector<uint32_t> block_exits_pos;
  std::vector<uint32_t> first_exit_ancestor;
  std::vector<uint32_t> active_exit_node;
};

void BuildFunctionControlData(v8::base::Vector<const uint8_t> wire_bytes,
                              const iw::WasmModule& v8_module,
                              FunctionAnalysis* func, size_t num_globals,
                              FunctionControlData* data) {
  const uint32_t num_locals = func->NumLocals();
  func->protected_locals.assign(num_locals, 0);
  const uint32_t n = static_cast<uint32_t>(func->instructions.size());
  if (n == 0) {
    return;
  }

  constexpr uint32_t kNone = FunctionControlData::kNone;
  data->enclosing_frame.assign(n, kNone);
  data->is_if_frame.assign(n, 0);
  data->is_loop_frame.assign(n, 0);
  data->inputs.resize(n);
  data->block_producers.resize(n);
  data->block_exits.resize(n);
  data->local_writes.resize(num_locals);
  data->global_writes.resize(num_globals);
  data->frame_prods.resize(n);
  data->visited.assign(n, 0);
  data->local_done.assign(num_locals, 0);
  data->global_done.assign(num_globals, 0);

  std::vector<FunctionControlData::OpenFrame> frames;
  std::vector<uint32_t> prod_stack;
  std::vector<uint32_t> branch_depths;

  auto close_frame = [&](uint32_t end_idx) {
    const FunctionControlData::OpenFrame f = std::move(frames.back());
    frames.pop_back();
    if (f.is_loop) {
      data->loops.push_back(
          FunctionControlData::LoopRange{f.open_idx, end_idx, f.body_depth});
    }
    return f;
  };

  for (uint32_t i = 0; i < n; ++i) {
    const InstructionRecord& inst = func->instructions[i];
    const auto op = static_cast<iw::WasmOpcode>(inst.opcode);

    if (op == iw::kExprLocalSet || op == iw::kExprLocalTee) {
      uint32_t idx = 0;
      if (detail::DecodeSingleU32Imm(wire_bytes, inst, &idx) &&
          idx < num_locals) {
        data->local_writes[idx].push_back(i);
      }
    } else if (op == iw::kExprGlobalSet) {
      uint32_t idx = 0;
      if (detail::DecodeSingleU32Imm(wire_bytes, inst, &idx) &&
          idx < num_globals) {
        data->global_writes[idx].push_back(i);
      }
    }

    // Close frames whose `end` fell inside an unreachable gap and attach the
    // outermost closed block as the producer of its result values.
    bool closed_unreachable = false;
    FunctionControlData::OpenFrame outer_closed;
    while (!frames.empty() && frames.back().body_depth > inst.control_depth) {
      outer_closed = close_frame(i > 0 ? i - 1 : 0);
      closed_unreachable = true;
    }
    if (closed_unreachable) {
      prod_stack.resize(
          std::min<size_t>(prod_stack.size(), outer_closed.base_height));
      if (prod_stack.size() < inst.stack_height) {
        prod_stack.resize(inst.stack_height, outer_closed.open_idx);
      }
    }

    if (!frames.empty()) {
      data->enclosing_frame[i] = frames.back().open_idx;
    }

    if (prod_stack.size() > inst.stack_height) {
      prod_stack.resize(inst.stack_height);
    } else if (prod_stack.size() < inst.stack_height) {
      prod_stack.resize(inst.stack_height, kNone);
    }

    const uint32_t frame_count = std::min<uint32_t>(
        inst.frame_stack_height, static_cast<uint32_t>(prod_stack.size()));
    if (frame_count > 0) {
      const uint32_t pool_off =
          static_cast<uint32_t>(data->frame_prod_pool.size());
      const size_t start = prod_stack.size() - frame_count;
      data->frame_prod_pool.insert(
          data->frame_prod_pool.end(),
          prod_stack.begin() + static_cast<std::ptrdiff_t>(start),
          prod_stack.end());
      data->frame_prods[i] =
          FunctionControlData::SliceRange{pool_off, frame_count};
    }

    const bool has_next_same_depth =
        (i + 1 < n) &&
        func->instructions[i + 1].offset == inst.offset + inst.length &&
        func->instructions[i + 1].control_depth == inst.control_depth;
    const uint32_t h_after = has_next_same_depth
                                 ? func->instructions[i + 1].stack_height
                                 : inst.stack_height;

    if (op == iw::kExprElse || op == iw::kExprCatch ||
        op == iw::kExprCatchAll) {
      if (!frames.empty() && frames.back().body_depth == inst.control_depth) {
        const FunctionControlData::OpenFrame& f = frames.back();
        for (size_t s = f.base_height; s < prod_stack.size(); ++s) {
          if (prod_stack[s] != kNone) {
            AppendUniqueU32(prod_stack[s], &data->block_producers[f.open_idx]);
          }
        }
        prod_stack.resize(std::min<size_t>(prod_stack.size(), f.base_height));
        if (op == iw::kExprElse) {
          prod_stack.insert(prod_stack.end(), f.entry_producers.begin(),
                            f.entry_producers.end());
        } else if (has_next_same_depth) {
          while (prod_stack.size() < h_after) {
            prod_stack.push_back(i);
          }
        }
      }
      continue;
    }

    if (op == iw::kExprEnd || op == iw::kExprDelegate) {
      if (!frames.empty() && frames.back().body_depth == inst.control_depth) {
        const FunctionControlData::OpenFrame f = close_frame(i);
        for (size_t s = f.base_height; s < prod_stack.size(); ++s) {
          if (prod_stack[s] != kNone) {
            AppendUniqueU32(prod_stack[s], &data->block_producers[f.open_idx]);
          }
        }
        prod_stack.resize(std::min<size_t>(prod_stack.size(), f.base_height));
        if (i + 1 < n &&
            func->instructions[i + 1].control_depth == inst.control_depth - 1) {
          const uint32_t next_h = func->instructions[i + 1].stack_height;
          if (prod_stack.size() < next_h) {
            prod_stack.resize(next_h, f.open_idx);
          }
        }
      }
      continue;
    }

    // Record values forwarded by a branch into a target block's results.
    if (DecodeBranchDepths(wire_bytes, inst, &branch_depths)) {
      const uint32_t cond_pops =
          (op == iw::kExprBrIf || op == iw::kExprBrTable ||
           op == iw::kExprBrOnNull || op == iw::kExprBrOnCastDescEq ||
           op == iw::kExprBrOnCastDescEqFail)
              ? 1u
              : 0u;
      const size_t val_end =
          prod_stack.size() >= cond_pops ? prod_stack.size() - cond_pops : 0;
      for (uint32_t d : branch_depths) {
        if (d < inst.control_depth) {
          const uint32_t target_depth = inst.control_depth - d;
          auto record_target =
              [&](const FunctionControlData::OpenFrame& frame) {
                if (!frame.is_loop) {
                  std::vector<uint32_t>& exits =
                      data->block_exits[frame.open_idx];
                  if (exits.empty() || exits.back() != i) {
                    exits.push_back(i);
                  }
                }
                for (size_t s = frame.base_height; s < val_end; ++s) {
                  if (prod_stack[s] != kNone) {
                    AppendUniqueU32(prod_stack[s],
                                    &data->block_producers[frame.open_idx]);
                  }
                }
              };
          const size_t direct_fi = target_depth >= 2
                                       ? static_cast<size_t>(target_depth - 2)
                                       : frames.size();
          if (direct_fi < frames.size() &&
              frames[direct_fi].body_depth == target_depth) {
            record_target(frames[direct_fi]);
          } else {
            for (size_t fi = frames.size(); fi-- > 0;) {
              if (frames[fi].body_depth == target_depth) {
                record_target(frames[fi]);
                break;
              }
            }
          }
        }
      }
    }

    const uint32_t pop =
        InstructionPopCount(wire_bytes, v8_module, *func, inst, h_after);
    const size_t actual_pop = std::min<size_t>(pop, prod_stack.size());
    for (size_t k = 0; k < actual_pop; ++k) {
      const uint32_t p = prod_stack[prod_stack.size() - 1 - k];
      if (p != kNone) {
        AppendUniqueU32(p, &data->inputs[i]);
      }
    }
    if ((op == iw::kExprI32AtomicWait || op == iw::kExprI64AtomicWait) &&
        actual_pop >= 1) {
      const uint32_t timeout_prod = prod_stack.back();
      if (timeout_prod != kNone) {
        data->wait_timeout_prods.push_back(timeout_prod);
      }
    }
    prod_stack.resize(prod_stack.size() - actual_pop);

    if (op == iw::kExprBlock || op == iw::kExprLoop || op == iw::kExprIf ||
        op == iw::kExprTry || op == iw::kExprTryTable) {
      const uint32_t param_count = BlockParamCount(wire_bytes, v8_module, inst);
      const uint32_t entry_height = static_cast<uint32_t>(prod_stack.size());
      const uint32_t base_height =
          entry_height >= param_count ? entry_height - param_count : 0u;
      std::vector<uint32_t> entry_prods(
          prod_stack.begin() + static_cast<std::ptrdiff_t>(base_height),
          prod_stack.end());
      const bool is_loop = (op == iw::kExprLoop);
      const bool is_if = (op == iw::kExprIf);
      data->is_if_frame[i] = is_if ? 1 : 0;
      data->is_loop_frame[i] = is_loop ? 1 : 0;
      if (is_loop && param_count > 0) {
        for (size_t s = base_height; s < entry_height; ++s) {
          if (prod_stack[s] != kNone) {
            AppendUniqueU32(prod_stack[s], &data->block_producers[i]);
          }
          prod_stack[s] = i;
        }
      }
      frames.push_back(FunctionControlData::OpenFrame{
          i, inst.control_depth + 1, base_height, entry_height,
          std::move(entry_prods), is_loop, is_if});
      continue;
    }

    if (has_next_same_depth) {
      if (prod_stack.size() > h_after) {
        prod_stack.resize(h_after);
      } else {
        while (prod_stack.size() < h_after) {
          prod_stack.push_back(i);
        }
      }
    }
  }
  while (!frames.empty()) {
    close_frame(n - 1);
  }
  SortAndDedupLargeVectors(&data->inputs);
  SortAndDedupLargeVectors(&data->block_producers);
}

void DrainLoopControlSlice(v8::base::Vector<const uint8_t> wire_bytes,
                           FunctionAnalysis* func, FunctionControlData* data,
                           std::vector<uint32_t>* worklist,
                           std::vector<uint8_t>* protected_globals,
                           bool* globals_changed) {
  const uint32_t n = static_cast<uint32_t>(func->instructions.size());
  if (data->if_enqueued_upward.empty()) {
    data->if_enqueued_upward.assign(n, 0);
    data->block_exits_pos.assign(n, 0);
    data->first_exit_ancestor.assign(n, FunctionControlData::kNone);
    data->active_exit_node.assign(n, FunctionControlData::kNone);
    for (uint32_t idx = 0; idx < n; ++idx) {
      const uint32_t enc = data->enclosing_frame[idx];
      if (enc != FunctionControlData::kNone) {
        if (data->is_if_frame[enc] == 0 && data->is_loop_frame[enc] == 0 &&
            !data->block_exits[enc].empty()) {
          data->first_exit_ancestor[idx] = enc;
        } else {
          data->first_exit_ancestor[idx] = data->first_exit_ancestor[enc];
        }
      }
      if (data->is_if_frame[idx] == 0 && data->is_loop_frame[idx] == 0 &&
          !data->block_exits[idx].empty()) {
        data->active_exit_node[idx] = idx;
      } else {
        data->active_exit_node[idx] = data->first_exit_ancestor[idx];
      }
    }
  }
  auto find_active_exit_node = [&](uint32_t node) -> uint32_t {
    uint32_t root = node;
    while (root != FunctionControlData::kNone &&
           data->active_exit_node[root] != root) {
      root = data->active_exit_node[root];
    }
    while (node != root) {
      const uint32_t next = data->active_exit_node[node];
      data->active_exit_node[node] = root;
      node = next;
    }
    return root;
  };

  const uint32_t num_locals = func->NumLocals();
  auto enqueue = [&](uint32_t idx) {
    if (idx < n && data->visited[idx] == 0) {
      data->visited[idx] = 1;
      worklist->push_back(idx);
    }
  };

  while (!worklist->empty()) {
    const uint32_t k = worklist->back();
    worklist->pop_back();
    func->instructions[k].protected_loop_control = true;

    for (uint32_t p : data->inputs[k]) {
      enqueue(p);
    }
    for (uint32_t p : data->block_producers[k]) {
      enqueue(p);
    }
    for (uint32_t b : data->block_exits[k]) {
      enqueue(b);
    }

    const InstructionRecord& inst = func->instructions[k];
    const auto op = static_cast<iw::WasmOpcode>(inst.opcode);
    const bool is_control_sensitive =
        (op == iw::kExprLocalSet || op == iw::kExprLocalTee ||
         op == iw::kExprGlobalSet || op == iw::kExprBr || op == iw::kExprBrIf ||
         op == iw::kExprBrTable || op == iw::kExprBrOnNull ||
         op == iw::kExprBrOnNonNull || op == iw::kExprBrOnCast ||
         op == iw::kExprBrOnCastFail || op == iw::kExprBrOnCastDescEq ||
         op == iw::kExprBrOnCastDescEqFail);
    if (is_control_sensitive) {
      for (uint32_t cur = data->enclosing_frame[k];
           cur != FunctionControlData::kNone &&
           data->if_enqueued_upward[cur] == 0;
           cur = data->enclosing_frame[cur]) {
        data->if_enqueued_upward[cur] = 1;
        if (data->is_if_frame[cur] != 0) {
          enqueue(cur);
        }
      }
      for (uint32_t cur = find_active_exit_node(data->first_exit_ancestor[k]);
           cur != FunctionControlData::kNone;
           cur = find_active_exit_node(data->first_exit_ancestor[cur])) {
        const auto& exits = data->block_exits[cur];
        uint32_t& pos = data->block_exits_pos[cur];
        while (pos < exits.size() && exits[pos] < k) {
          enqueue(exits[pos]);
          ++pos;
        }
        if (pos == exits.size()) {
          data->active_exit_node[cur] = data->first_exit_ancestor[cur];
        }
      }
    }

    if (op == iw::kExprLocalGet || op == iw::kExprLocalTee ||
        op == iw::kExprLocalSet) {
      uint32_t lidx = 0;
      if (detail::DecodeSingleU32Imm(wire_bytes, inst, &lidx) &&
          lidx < num_locals && data->local_done[lidx] == 0) {
        data->local_done[lidx] = 1;
        func->protected_locals[lidx] = 1;
        for (uint32_t w : data->local_writes[lidx]) {
          enqueue(w);
        }
      }
    } else if (op == iw::kExprGlobalGet || op == iw::kExprGlobalSet) {
      uint32_t gidx = 0;
      if (detail::DecodeSingleU32Imm(wire_bytes, inst, &gidx) &&
          gidx < protected_globals->size() && data->global_done[gidx] == 0) {
        data->global_done[gidx] = 1;
        if ((*protected_globals)[gidx] == 0) {
          (*protected_globals)[gidx] = 1;
          *globals_changed = true;
        }
        for (uint32_t w : data->global_writes[gidx]) {
          enqueue(w);
        }
      }
    }
  }
}

// Marks loop-control branches, tests, updates, initializations and live
// operand-stack feeds across the module, and records protected locals and
// globals.
}  // namespace

namespace detail {

void AnalyzeModuleLoopControl(v8::base::Vector<const uint8_t> wire_bytes,
                              const iw::WasmModule& v8_module,
                              ModuleAnalysis* result) {
  const size_t num_funcs = result->functions.size();
  const size_t num_globals = result->globals.size();
  bool has_control_or_wait = false;
  for (FunctionAnalysis& fn : result->functions) {
    fn.protected_locals.assign(fn.NumLocals(), 0);
    if (!has_control_or_wait) {
      for (const InstructionRecord& inst : fn.instructions) {
        if (inst.opcode == static_cast<uint32_t>(iw::kExprLoop) ||
            inst.opcode == static_cast<uint32_t>(iw::kExprI32AtomicWait) ||
            inst.opcode == static_cast<uint32_t>(iw::kExprI64AtomicWait)) {
          has_control_or_wait = true;
          break;
        }
      }
    }
  }
  if (!has_control_or_wait) {
    return;
  }

  std::vector<FunctionControlData> func_data(num_funcs);
  for (size_t fi = 0; fi < num_funcs; ++fi) {
    BuildFunctionControlData(wire_bytes, v8_module, &result->functions[fi],
                             num_globals, &func_data[fi]);
  }

  std::vector<uint8_t> protected_globals(num_globals, 0);
  bool globals_changed = false;
  std::vector<uint32_t> worklist;
  std::vector<uint32_t> branch_depths;

  for (size_t fi = 0; fi < num_funcs; ++fi) {
    FunctionAnalysis& fn = result->functions[fi];
    FunctionControlData& data = func_data[fi];
    if (data.loops.empty() && data.wait_timeout_prods.empty()) {
      continue;
    }
    const uint32_t n = static_cast<uint32_t>(fn.instructions.size());
    worklist.clear();
    auto enqueue = [&](uint32_t idx) {
      if (idx < n && data.visited[idx] == 0) {
        data.visited[idx] = 1;
        worklist.push_back(idx);
      }
    };

    if (!data.loops.empty()) {
      struct SweepFrame {
        uint32_t open_idx = 0;
        uint32_t body_depth = 0;
        bool is_loop = false;
        bool is_if = false;
        bool has_guard = false;
        bool if_untriggered = false;
        std::vector<uint32_t> untriggered_exits;
      };
      struct ActiveLoop {
        uint32_t open_idx = 0;
        uint32_t body_depth = 0;
        bool has_uncond_back_edge = false;
        bool has_cond_back_edge = false;
        uint32_t min_cond_exit_target = UINT32_MAX;
      };
      struct HeapGuardRef {
        uint32_t open_idx = 0;
        uint32_t frame_pos = 0;
        bool operator<(const HeapGuardRef& other) const {
          return open_idx < other.open_idx;
        }
      };

      std::vector<SweepFrame> frames;
      std::vector<ActiveLoop> active_loops;
      std::vector<uint32_t> loop_pos_by_depth;
      std::priority_queue<HeapGuardRef> active_guard_heap;
      std::priority_queue<HeapGuardRef> dirty_frame_heap;
      std::vector<int32_t> protect_diff(n + 1, 0);

      auto pop_stale = [&](std::priority_queue<HeapGuardRef>* heap) {
        while (!heap->empty()) {
          const HeapGuardRef top = heap->top();
          if (top.frame_pos < frames.size() &&
              frames[top.frame_pos].open_idx == top.open_idx) {
            break;
          }
          heap->pop();
        }
      };

      auto close_loop = [&](uint32_t end_idx) {
        const ActiveLoop top = active_loops.back();
        active_loops.pop_back();
        loop_pos_by_depth[top.body_depth] = UINT32_MAX;
        const bool has_cond_exit = top.min_cond_exit_target < top.body_depth;
        if (!active_loops.empty()) {
          active_loops.back().min_cond_exit_target =
              std::min(active_loops.back().min_cond_exit_target,
                       top.min_cond_exit_target);
        }
        // Protect the full body of a loop with an unconditional back-edge and
        // no conditional exit. Such loops can exit only through a trap or
        // throw.
        if (top.has_uncond_back_edge && !top.has_cond_back_edge &&
            !has_cond_exit) {
          protect_diff[top.open_idx] += 1;
          protect_diff[end_idx + 1] -= 1;
        }
      };

      for (uint32_t i = 0; i < n; ++i) {
        const InstructionRecord& inst = fn.instructions[i];
        const auto op = static_cast<iw::WasmOpcode>(inst.opcode);

        while (!frames.empty() &&
               frames.back().body_depth > inst.control_depth) {
          if (frames.back().is_loop) {
            close_loop(i > 0 ? i - 1 : 0);
          }
          frames.pop_back();
        }

        bool has_branches = false;
        if (!active_loops.empty()) {
          bool exits_loop =
              (op == iw::kExprReturn || op == iw::kExprReturnCall ||
               op == iw::kExprReturnCallIndirect ||
               op == iw::kExprReturnCallRef);
          uint32_t min_uncond_exit_target = exits_loop ? 0u : UINT32_MAX;
          uint32_t min_cond_exit_target = UINT32_MAX;
          const uint32_t inner_loop_depth = active_loops.back().body_depth;

          has_branches = DecodeBranchDepths(wire_bytes, inst, &branch_depths);
          if (has_branches) {
            const bool is_uncond = (op == iw::kExprBr);
            for (uint32_t d : branch_depths) {
              if (d >= inst.control_depth) {
                if (!is_uncond) {
                  min_cond_exit_target = 0;
                } else {
                  exits_loop = true;
                  min_uncond_exit_target = 0;
                }
                continue;
              }
              const uint32_t target_depth = inst.control_depth - d;
              if (target_depth < loop_pos_by_depth.size() &&
                  loop_pos_by_depth[target_depth] != UINT32_MAX) {
                ActiveLoop& target_loop =
                    active_loops[loop_pos_by_depth[target_depth]];
                enqueue(i);
                if (is_uncond) {
                  target_loop.has_uncond_back_edge = true;
                } else {
                  target_loop.has_cond_back_edge = true;
                }
              }
              if (target_depth < inner_loop_depth) {
                if (!is_uncond) {
                  min_cond_exit_target =
                      std::min(min_cond_exit_target, target_depth);
                } else {
                  exits_loop = true;
                  min_uncond_exit_target =
                      std::min(min_uncond_exit_target, target_depth);
                }
              }
            }
            if (min_cond_exit_target < inner_loop_depth) {
              enqueue(i);
              active_loops.back().min_cond_exit_target =
                  std::min(active_loops.back().min_cond_exit_target,
                           min_cond_exit_target);
            }
          }

          if (exits_loop && min_uncond_exit_target < inner_loop_depth) {
            auto outer_it =
                std::upper_bound(active_loops.begin(), active_loops.end(),
                                 min_uncond_exit_target,
                                 [](uint32_t val, const ActiveLoop& loop) {
                                   return val < loop.body_depth;
                                 });
            if (outer_it != active_loops.end()) {
              const uint32_t outer_open = outer_it->open_idx;
              while (true) {
                pop_stale(&dirty_frame_heap);
                if (dirty_frame_heap.empty() ||
                    dirty_frame_heap.top().open_idx <= outer_open) {
                  break;
                }
                const uint32_t fp = dirty_frame_heap.top().frame_pos;
                dirty_frame_heap.pop();
                SweepFrame& gf = frames[fp];
                if (gf.is_if && gf.if_untriggered) {
                  enqueue(gf.open_idx);
                  gf.if_untriggered = false;
                }
                for (uint32_t b : gf.untriggered_exits) {
                  enqueue(b);
                }
                gf.untriggered_exits.clear();
              }

              pop_stale(&active_guard_heap);
              if (!active_guard_heap.empty() &&
                  active_guard_heap.top().open_idx > outer_open) {
                const uint32_t max_guard_open =
                    active_guard_heap.top().open_idx;
                auto guard_it = std::lower_bound(
                    active_loops.begin(), active_loops.end(), max_guard_open,
                    [](const ActiveLoop& loop, uint32_t guard_open) {
                      return loop.open_idx < guard_open;
                    });
                if (guard_it != active_loops.begin()) {
                  --guard_it;
                  guard_it->min_cond_exit_target = std::min(
                      guard_it->min_cond_exit_target, min_uncond_exit_target);
                }
              }
            }
          }
        }

        // Record `i` as a conditional exit guard on ancestor blocks for later
        // instructions (`b < next_i`).
        if (!active_loops.empty() && has_branches) {
          const uint32_t root_loop_open = active_loops[0].open_idx;
          auto add_guard_exit = [&](size_t frame_idx) {
            SweepFrame& tf = frames[frame_idx];
            if (tf.is_loop || tf.is_if || tf.open_idx <= root_loop_open) {
              return;
            }
            if (!tf.has_guard) {
              tf.has_guard = true;
              active_guard_heap.push(
                  {tf.open_idx, static_cast<uint32_t>(frame_idx)});
            }
            if (tf.untriggered_exits.empty()) {
              dirty_frame_heap.push(
                  {tf.open_idx, static_cast<uint32_t>(frame_idx)});
              tf.untriggered_exits.push_back(i);
            } else if (tf.untriggered_exits.back() != i) {
              tf.untriggered_exits.push_back(i);
            }
          };
          for (uint32_t d : branch_depths) {
            if (d < inst.control_depth) {
              const uint32_t target_depth = inst.control_depth - d;
              const size_t direct_fi =
                  target_depth >= 2 ? static_cast<size_t>(target_depth - 2)
                                    : frames.size();
              if (direct_fi < frames.size() &&
                  frames[direct_fi].body_depth == target_depth) {
                add_guard_exit(direct_fi);
              } else {
                for (size_t frame_idx = frames.size(); frame_idx-- > 0;) {
                  if (frames[frame_idx].body_depth == target_depth) {
                    add_guard_exit(frame_idx);
                    break;
                  }
                }
              }
            }
          }
        }

        if (op == iw::kExprEnd || op == iw::kExprDelegate) {
          if (!frames.empty() &&
              frames.back().body_depth == inst.control_depth) {
            if (frames.back().is_loop) {
              close_loop(i);
            }
            frames.pop_back();
          }
        } else if (op == iw::kExprBlock || op == iw::kExprLoop ||
                   op == iw::kExprIf || op == iw::kExprTry ||
                   op == iw::kExprTryTable) {
          const uint32_t body_depth = inst.control_depth + 1;
          const bool is_loop = (op == iw::kExprLoop);
          const bool is_if = (op == iw::kExprIf);
          const uint32_t fp = static_cast<uint32_t>(frames.size());
          SweepFrame nf;
          nf.open_idx = i;
          nf.body_depth = body_depth;
          nf.is_loop = is_loop;
          nf.is_if = is_if;
          if (is_if && !active_loops.empty()) {
            nf.has_guard = true;
            nf.if_untriggered = true;
            active_guard_heap.push({i, fp});
            dirty_frame_heap.push({i, fp});
          }
          frames.push_back(std::move(nf));
          if (is_loop) {
            if (body_depth >= loop_pos_by_depth.size()) {
              loop_pos_by_depth.resize(body_depth + 1, UINT32_MAX);
            }
            loop_pos_by_depth[body_depth] =
                static_cast<uint32_t>(active_loops.size());
            active_loops.push_back(ActiveLoop{i, body_depth});
          }
        }
      }

      while (!frames.empty()) {
        if (frames.back().is_loop) {
          close_loop(n - 1);
        }
        frames.pop_back();
      }

      int32_t protect_active = 0;
      for (uint32_t i = 0; i < n; ++i) {
        protect_active += protect_diff[i];
        if (protect_active > 0) {
          enqueue(i);
        }
      }
    }

    if (!worklist.empty()) {
      DrainLoopControlSlice(wire_bytes, &fn, &data, &worklist,
                            &protected_globals, &globals_changed);
    }
    if (!data.wait_timeout_prods.empty()) {
      worklist.clear();
      for (uint32_t prod : data.wait_timeout_prods) {
        enqueue(prod);
      }
      if (!worklist.empty()) {
        DrainLoopControlSlice(wire_bytes, &fn, &data, &worklist,
                              &protected_globals, &globals_changed);
      }
    }
  }

  // Propagate protected loop-control globals to writes in all functions.
  while (globals_changed) {
    globals_changed = false;
    for (size_t fi = 0; fi < num_funcs; ++fi) {
      FunctionControlData& data = func_data[fi];
      worklist.clear();
      for (size_t gi = 0; gi < num_globals; ++gi) {
        if (protected_globals[gi] != 0 && data.global_done[gi] == 0) {
          data.global_done[gi] = 1;
          for (uint32_t w : data.global_writes[gi]) {
            if (data.visited[w] == 0) {
              data.visited[w] = 1;
              worklist.push_back(w);
            }
          }
        }
      }
      if (!worklist.empty()) {
        DrainLoopControlSlice(wire_bytes, &result->functions[fi], &data,
                              &worklist, &protected_globals, &globals_changed);
      }
    }
  }

  for (size_t gi = 0; gi < num_globals; ++gi) {
    result->globals[gi].is_protected_loop_control =
        (protected_globals[gi] != 0);
  }

  // Flag instructions whose frame operand stack holds a live value produced by
  // a protected loop-control instruction.
  for (size_t fi = 0; fi < num_funcs; ++fi) {
    FunctionAnalysis& fn = result->functions[fi];
    const FunctionControlData& data = func_data[fi];
    const uint32_t n = static_cast<uint32_t>(fn.instructions.size());
    for (uint32_t i = 0; i < n; ++i) {
      const FunctionControlData::SliceRange slice = data.frame_prods[i];
      if (slice.count == 0) {
        continue;
      }
      const uint32_t top_p =
          data.frame_prod_pool[slice.offset + slice.count - 1];
      if (top_p < n && fn.instructions[top_p].protected_loop_control) {
        fn.instructions[i].top_feeds_loop_control = true;
      }
      for (uint32_t j = 0; j < slice.count; ++j) {
        const uint32_t p = data.frame_prod_pool[slice.offset + j];
        if (p < n && fn.instructions[p].protected_loop_control) {
          fn.instructions[i].frame_feeds_loop_control = true;
          break;
        }
      }
    }
  }
}
}  // namespace detail

}  // namespace wasm
}  // namespace redline
