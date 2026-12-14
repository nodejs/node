// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/mutators/wasm_insert.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "experimental/redline/base/log.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/fast/ast.h"
#include "experimental/redline/wasm/body_edit.h"
#include "experimental/redline/wasm/opcodes.h"
#include "experimental/redline/wasm/synth.h"
#include "experimental/redline/wasm/typing.h"
#include "experimental/redline/wasm/values.h"
#include "experimental/redline/wasm/wire_edit.h"

namespace redline {

namespace {

using fast::Node;
using fast::WasmBytesLiteral;
using wasm::kOpF32Const;
using wasm::kOpF64Const;
using wasm::kOpI32Const;
using wasm::kOpI64Const;
using wasm::kOpLocalGet;
using wasm::kOpV128Const;

using wasm::kWasmHeaderSize;
constexpr size_t kNumInsertKinds = 4;

REDLINE_TUNABLE(kWasmInsertMaxAttempts, "mutators.WasmInsert.max_attempts", 8,
                1, 64, "most candidate edits that WasmInsert checks per call");
REDLINE_TUNABLE(kWasmInsertMaxBodyBytes, "mutators.WasmInsert.max_body_bytes",
                4096, 64, 65536,
                "largest function body size in bytes that WasmInsert edits");
REDLINE_TUNABLE(
    kWasmInsertLoopEditChance, "mutators.WasmInsert.loop_edit_chance", 0.25, 0,
    1, "probability that WasmInsert keeps a candidate site inside a loop");
REDLINE_TUNABLE(kWasmInsertVoidWeight, "mutators.WasmInsert.void_weight", 1, 0,
                100, "weight of void sequence inserts in WasmInsert");
REDLINE_TUNABLE(kWasmInsertTransformWeight,
                "mutators.WasmInsert.transform_weight", 1, 0, 100,
                "weight of stack-top transforms in WasmInsert");
REDLINE_TUNABLE(kWasmInsertReplaceWeight, "mutators.WasmInsert.replace_weight",
                1, 0, 100, "weight of leaf replacements in WasmInsert");
REDLINE_TUNABLE(kWasmInsertWrapWeight, "mutators.WasmInsert.wrap_weight", 1, 0,
                100, "weight of span wrapping in WasmInsert");
REDLINE_TUNABLE(kWasmInsertMaxWrapSpan, "mutators.WasmInsert.max_wrap_span", 8,
                1, 32, "most instructions in one wrapped span in WasmInsert");
REDLINE_TUNABLE(kWasmInsertMaxDepth, "mutators.WasmInsert.max_depth", 2, 0, 6,
                "maximum expression depth synthesized by WasmInsert");

enum class InsertKind : uint8_t {
  kVoid = 0,
  kTopTransform = 1,
  kLeafReplace = 2,
  kWrapSpan = 3,
};

struct CandidateSite {
  size_t func_idx = 0;
  size_t inst_idx = 0;
};

bool HasInstWireBytes(std::span<const uint8_t> wire_bytes,
                      const wasm::InstructionRecord& inst) {
  return static_cast<uint64_t>(inst.offset) + inst.length <= wire_bytes.size();
}

uint64_t PackValueType(const wasm::ValueType& t) {
  return (static_cast<uint64_t>(t.kind) << 35) |
         (static_cast<uint64_t>(t.nullable ? 1 : 0) << 34) |
         (static_cast<uint64_t>(t.exact ? 1 : 0) << 33) |
         (static_cast<uint64_t>(t.shared ? 1 : 0) << 32) |
         static_cast<uint64_t>(t.type_index);
}

struct BlockSigView {
  std::span<const wasm::ValueType> params;
  std::span<const wasm::ValueType> results;

  bool operator==(const BlockSigView& other) const {
    return params.size() == other.params.size() &&
           results.size() == other.results.size() &&
           std::equal(params.begin(), params.end(), other.params.begin()) &&
           std::equal(results.begin(), results.end(), other.results.begin());
  }
};

struct BlockSigHash {
  size_t operator()(const BlockSigView& sig) const {
    auto mix = [](uint64_t acc, uint64_t v) {
      return acc ^ (v + 0x9e3779b97f4a7c15ull + (acc << 6) + (acc >> 2));
    };
    uint64_t h = mix(sig.params.size(), sig.results.size());
    for (const wasm::ValueType& p : sig.params) {
      h = mix(h, PackValueType(p));
    }
    for (const wasm::ValueType& r : sig.results) {
      h = mix(h, PackValueType(r));
    }
    return static_cast<size_t>(h);
  }
};

// Indexes non-shared module function types once to look up block-type
// signatures in O(arity) instead of scanning all types.
class ModuleBlockTypeIndex {
 public:
  explicit ModuleBlockTypeIndex(const wasm::ModuleAnalysis& analysis) {
    for (size_t ti = 0; ti < analysis.types.size(); ++ti) {
      const wasm::TypeDefInfo& td = analysis.types[ti];
      if (td.kind == wasm::TypeDefKind::kFunction && !td.is_shared &&
          ti <= 0x7fffffffu) {
        sig_map_.emplace(BlockSigView{td.params, td.results},
                         static_cast<uint32_t>(ti));
      }
    }
  }

  bool CanEncode(std::span<const wasm::ValueType> params,
                 std::span<const wasm::ValueType> results,
                 std::vector<uint8_t>* scratch) const {
    if (params.empty()) {
      if (results.empty()) {
        return true;
      }
      if (results.size() == 1) {
        scratch->clear();
        if (wasm::EncodeBlockType(results[0], scratch)) {
          return true;
        }
      }
    }
    return !sig_map_.empty() &&
           sig_map_.contains(BlockSigView{params, results});
  }

 private:
  std::unordered_map<BlockSigView, uint32_t, BlockSigHash> sig_map_;
};

// Returns the number of stack values popped by `inst`, or `-1` if unknown.
int KnownPopCount(const wasm::ModuleAnalysis& analysis,
                  std::span<const uint8_t> wire_bytes,
                  const wasm::InstructionRecord& inst) {
  const int fixed_params = wasm::FixedOpcodeParamCount(inst.opcode);
  if (fixed_params >= 0) {
    return fixed_params;
  }
  const uint32_t op = inst.opcode;
  if (op == wasm::kOpNop || op == kOpI32Const || op == kOpI64Const ||
      op == kOpF32Const || op == kOpF64Const || op == kOpV128Const ||
      op == kOpLocalGet || op == wasm::kOpGlobalGet || op == wasm::kOpRefNull ||
      op == wasm::kOpRefFunc || op == wasm::kOpStructNewDefault) {
    return 0;
  }
  if (op == wasm::kOpDrop || op == wasm::kOpLocalSet ||
      op == wasm::kOpLocalTee || op == wasm::kOpGlobalSet ||
      op == wasm::kOpRefIsNull || op == wasm::kOpRefAsNonNull ||
      op == wasm::kOpRefTest || op == wasm::kOpRefTestNull ||
      op == wasm::kOpRefCast || op == wasm::kOpRefCastNull ||
      op == wasm::kOpAnyConvertExtern || op == wasm::kOpExternConvertAny ||
      op == wasm::kOpRefI31 || op == wasm::kOpI31GetS ||
      op == wasm::kOpI31GetU || op == wasm::kOpStructGet ||
      op == wasm::kOpStructGetS || op == wasm::kOpStructGetU ||
      op == wasm::kOpArrayLen) {
    return 1;
  }
  if (op == wasm::kOpStructSet || op == wasm::kOpArrayGet ||
      op == wasm::kOpArrayGetS || op == wasm::kOpArrayGetU ||
      op == wasm::kOpArrayNew || op == wasm::kOpRefEq) {
    return 2;
  }
  if (op == wasm::kOpSelect || op == wasm::kOpSelectWithType ||
      op == wasm::kOpArraySet) {
    return 3;
  }
  if (op == wasm::kOpCall && inst.length > 1 &&
      HasInstWireBytes(wire_bytes, inst)) {
    const std::span<const uint8_t> bytes =
        wire_bytes.subspan(inst.offset, inst.length);
    size_t pos = 1;
    uint32_t callee = 0;
    if (wasm::DecodeU32Leb(bytes, &pos, &callee) &&
        callee < analysis.num_functions) {
      return static_cast<int>(analysis.FunctionSig(callee).params.size());
    }
  }
  return -1;
}

// Returns true when `inst` is a `local.set` or `local.tee` targeting a
// non-parameter, non-defaultable local. Wrapping such a write in a control
// block hides its initialization after the block ends.
bool WritesNonDefaultableLocal(const wasm::FunctionAnalysis& fn,
                               std::span<const uint8_t> wire_bytes,
                               const wasm::InstructionRecord& inst) {
  if (inst.opcode != wasm::kOpLocalSet && inst.opcode != wasm::kOpLocalTee) {
    return false;
  }
  if (inst.length <= 1 || !HasInstWireBytes(wire_bytes, inst)) {
    return true;
  }
  const std::span<const uint8_t> bytes =
      wire_bytes.subspan(inst.offset, inst.length);
  size_t pos = 1;
  uint32_t local_idx = 0;
  if (!wasm::DecodeU32Leb(bytes, &pos, &local_idx) ||
      local_idx >= fn.NumLocals()) {
    return true;
  }
  return local_idx >= fn.params.size() &&
         !fn.LocalType(local_idx).IsDefaultable();
}

bool IsNonBuiltinLoopOrCall(const wasm::ModuleAnalysis& analysis,
                            std::span<const uint8_t> wire_bytes,
                            const wasm::InstructionRecord& inst) {
  if (inst.opcode == wasm::kOpLoop || inst.opcode == wasm::kOpCallIndirect ||
      inst.opcode == wasm::kOpCallRef) {
    return true;
  }
  if (inst.opcode != wasm::kOpCall) {
    return false;
  }
  if (!wasm::AreBuiltinCallsEnabled() || inst.length <= 1 ||
      !HasInstWireBytes(wire_bytes, inst)) {
    return true;
  }
  const std::span<const uint8_t> bytes =
      wire_bytes.subspan(inst.offset, inst.length);
  size_t pos = 1;
  uint32_t callee = 0;
  return !wasm::DecodeU32Leb(bytes, &pos, &callee) ||
         !analysis.IsPureCompileTimeBuiltin(callee);
}

void CollectWasmWrapSpansForFunctionImpl(
    const wasm::ModuleAnalysis& analysis,
    const ModuleBlockTypeIndex& block_types,
    std::span<const uint8_t> wire_bytes, size_t fi, size_t max_span,
    const std::vector<bool>& skip_inst, std::vector<WasmWrapSpanSite>* out) {
  if (out == nullptr || max_span == 0 || fi >= analysis.functions.size()) {
    return;
  }
  const wasm::FunctionAnalysis& fn = analysis.functions[fi];
  if (fn.instructions.size() < 2) {
    return;
  }
  std::vector<uint8_t> bt_scratch;
  const size_t last_body_inst = fn.instructions.size() - 2;
  for (size_t start = 0; start <= last_body_inst; ++start) {
    if (start < skip_inst.size() && skip_inst[start]) {
      continue;
    }
    const wasm::InstructionRecord& s_inst = fn.instructions[start];
    if (s_inst.protected_loop_control ||
        wasm::IsFrameSplitOpcode(s_inst.opcode) ||
        wasm::IsSpanForbiddenOpcode(s_inst.opcode)) {
      continue;
    }
    const uint32_t d_in = s_inst.control_depth;
    const uint32_t h_in = s_inst.stack_height;
    const uint32_t f_in = s_inst.frame_stack_height;
    const std::span<const wasm::ValueType> s_in = fn.StackBefore(s_inst);
    bool zero_param_ok = true;
    bool contains_loop_or_call = false;
    const size_t max_end =
        start + std::min(max_span - 1, last_body_inst - start);

    for (size_t end = start; end <= max_end; ++end) {
      const wasm::InstructionRecord& cur = fn.instructions[end];
      if (end > start) {
        const wasm::InstructionRecord& prev = fn.instructions[end - 1];
        if (cur.offset != prev.offset + prev.length) {
          break;
        }
      }
      if (cur.control_depth < d_in) {
        break;
      }
      if (cur.control_depth == d_in && wasm::IsFrameSplitOpcode(cur.opcode)) {
        break;
      }
      if (cur.protected_loop_control ||
          wasm::IsSpanForbiddenOpcode(cur.opcode) ||
          WritesNonDefaultableLocal(fn, wire_bytes, cur)) {
        break;
      }
      if (IsNonBuiltinLoopOrCall(analysis, wire_bytes, cur)) {
        contains_loop_or_call = true;
      }
      if (zero_param_ok && f_in > 0) {
        if (cur.stack_height < h_in) {
          zero_param_ok = false;
        } else if (cur.control_depth == d_in) {
          const int pops = KnownPopCount(analysis, wire_bytes, cur);
          if (pops < 0 ||
              cur.stack_height < h_in + static_cast<uint32_t>(pops)) {
            zero_param_ok = false;
          }
        }
      }

      const wasm::InstructionRecord& next = fn.instructions[end + 1];
      if (next.offset != cur.offset + cur.length) {
        break;
      }
      if (next.control_depth != d_in) {
        continue;
      }
      const std::span<const wasm::ValueType> s_out = fn.StackBefore(next);
      if (zero_param_ok && next.stack_height >= h_in &&
          std::equal(s_in.begin(), s_in.end(), s_out.begin())) {
        const std::span<const wasm::ValueType> results = s_out.subspan(h_in);
        if (block_types.CanEncode({}, results, &bt_scratch)) {
          out->push_back(
              WasmWrapSpanSite{fi, start, end, true, contains_loop_or_call});
          continue;
        }
      }
      if (!s_inst.frame_feeds_loop_control && f_in > 0 && h_in >= f_in &&
          next.stack_height >= next.frame_stack_height) {
        const std::span<const wasm::ValueType> params =
            s_in.subspan(h_in - f_in, f_in);
        const std::span<const wasm::ValueType> results =
            s_out.subspan(next.stack_height - next.frame_stack_height,
                          next.frame_stack_height);
        if (block_types.CanEncode(params, results, &bt_scratch)) {
          out->push_back(
              WasmWrapSpanSite{fi, start, end, false, contains_loop_or_call});
        }
      }
    }
  }
}

}  // namespace

void CollectWasmWrapSpansForFunction(const wasm::ModuleAnalysis& analysis,
                                     std::span<const uint8_t> wire_bytes,
                                     size_t fi, size_t max_span,
                                     const std::vector<bool>& skip_inst,
                                     std::vector<WasmWrapSpanSite>* out) {
  if (out == nullptr || max_span == 0 || fi >= analysis.functions.size()) {
    return;
  }
  const ModuleBlockTypeIndex block_types(analysis);
  CollectWasmWrapSpansForFunctionImpl(analysis, block_types, wire_bytes, fi,
                                      max_span, skip_inst, out);
}

namespace {

bool LeafValueType(const wasm::FunctionAnalysis& fn,
                   std::span<const uint8_t> module_bytes,
                   const wasm::InstructionRecord& inst,
                   wasm::ValueType* out_type) {
  if (inst.opcode == kOpI32Const) {
    *out_type = wasm::ValueType::I32();
    return true;
  }
  if (inst.opcode == kOpI64Const) {
    *out_type = wasm::ValueType::I64();
    return true;
  }
  if (inst.opcode == kOpF32Const) {
    *out_type = wasm::ValueType::F32();
    return true;
  }
  if (inst.opcode == kOpF64Const) {
    *out_type = wasm::ValueType::F64();
    return true;
  }
  if (inst.opcode == kOpV128Const) {
    *out_type = wasm::ValueType::V128();
    return true;
  }
  if (inst.opcode == kOpLocalGet) {
    if (inst.length <= 1 || !HasInstWireBytes(module_bytes, inst)) {
      return false;
    }
    const std::span<const uint8_t> inst_bytes =
        module_bytes.subspan(inst.offset, inst.length);
    size_t pos = 1;
    uint32_t local_idx = 0;
    if (!wasm::DecodeU32Leb(inst_bytes, &pos, &local_idx) ||
        local_idx >= fn.NumLocals()) {
      Fatal(
          "WasmInsert: local.get at +%u in func #%u did not decode a valid "
          "local index (%u locals)",
          inst.offset, fn.index, fn.NumLocals());
    }
    *out_type = fn.LocalType(local_idx);
    return true;
  }
  return false;
}

bool CanTransformTop(const wasm::ModuleAnalysis& analysis,
                     const wasm::FunctionAnalysis& fn,
                     wasm::ValueType top_type) {
  if (top_type.kind == wasm::ValueTypeKind::kI32 ||
      top_type.kind == wasm::ValueTypeKind::kI64 ||
      top_type.kind == wasm::ValueTypeKind::kF32 ||
      top_type.kind == wasm::ValueTypeKind::kF64 ||
      top_type.kind == wasm::ValueTypeKind::kV128) {
    return true;
  }
  if (top_type.kind == wasm::ValueTypeKind::kVoid ||
      top_type.kind == wasm::ValueTypeKind::kTop ||
      top_type.kind == wasm::ValueTypeKind::kBottom) {
    return false;
  }
  if (analysis.IsClassifiableRef(top_type)) {
    return true;
  }
  const uint32_t count = fn.NumLocals();
  for (uint32_t i = 0; i < count; ++i) {
    if (!fn.IsProtectedLocal(i) && fn.LocalType(i) == top_type) {
      return true;
    }
  }
  return false;
}

std::string FormatOpcodeList(std::span<const uint32_t> opcodes) {
  std::string out;
  for (size_t i = 0; i < opcodes.size(); ++i) {
    if (i > 0) {
      out += ", ";
    }
    out += wasm::OpcodeName(opcodes[i]);
  }
  return out;
}

}  // namespace

WasmInsertMutator::WasmInsertMutator()
    : Mutator(
          "WasmInsert",
          "typed insertion of new instructions in one WasmBytesLiteral body", 0,
          false) {}

bool WasmInsertMutator::Mutate(Builder& b, MutationContext& ctx) {
  const std::array<double, kNumInsertKinds> raw_weights = {
      kWasmInsertVoidWeight(),
      kWasmInsertTransformWeight(),
      kWasmInsertReplaceWeight(),
      kWasmInsertWrapWeight(),
  };
  auto kind_enabled = [&](InsertKind kind) {
    return raw_weights[static_cast<size_t>(kind)] > 0.0;
  };
  if (std::ranges::none_of(raw_weights, [](double w) { return w > 0.0; })) {
    return false;
  }

  std::vector<Node*> candidates = b.Collect([](Node* n) {
    return n->Is<WasmBytesLiteral>() &&
           n->Cast<WasmBytesLiteral>()->bytes.size() >= kWasmHeaderSize;
  });
  if (candidates.empty()) {
    return false;
  }
  Random& r = b.rng();
  auto* target =
      candidates[r.Index(candidates.size())]->Cast<WasmBytesLiteral>();

  std::shared_ptr<const wasm::ModuleAnalysis> analysis =
      wasm::AnalyzeModule(target->bytes);
  if (analysis == nullptr || analysis->functions.empty()) {
    return false;
  }

  const uint32_t max_body_bytes =
      static_cast<uint32_t>(kWasmInsertMaxBodyBytes.AsInt());
  const double loop_edit_chance = kWasmInsertLoopEditChance();
  const std::span<const uint8_t> wire_bytes(target->bytes);
  const size_t max_wrap_span =
      static_cast<size_t>(std::max(1, kWasmInsertMaxWrapSpan.AsInt()));
  const bool void_enabled = kind_enabled(InsertKind::kVoid);
  const bool transform_enabled = kind_enabled(InsertKind::kTopTransform);
  const bool replace_enabled = kind_enabled(InsertKind::kLeafReplace);
  const bool wrap_enabled = kind_enabled(InsertKind::kWrapSpan);
  const bool scan_insts = void_enabled || transform_enabled || replace_enabled;

  // Collect reachable insertion sites only. Never touch `unreachable_gaps`.
  // Defer wrap-span collection so at most one eligible function runs per pick.
  std::array<std::vector<CandidateSite>, 3> buckets;
  std::vector<size_t> pending_wrap_funcs;
  for (size_t fi = 0; fi < analysis->functions.size(); ++fi) {
    const wasm::FunctionAnalysis& fn = analysis->functions[fi];
    if (fn.body_size >= max_body_bytes) {
      continue;
    }
    if (wrap_enabled && fn.instructions.size() >= 2) {
      pending_wrap_funcs.push_back(fi);
    }
    if (!scan_insts) {
      continue;
    }
    for (size_t ii = 0; ii < fn.instructions.size(); ++ii) {
      const wasm::InstructionRecord& inst = fn.instructions[ii];
      if (!HasInstWireBytes(wire_bytes, inst)) {
        Fatal(
            "WasmInsert: instruction +%u len %u in func #%u exceeds module "
            "size %zu",
            inst.offset, inst.length, fn.index, wire_bytes.size());
      }
      if (inst.protected_loop_control) {
        continue;
      }
      if (inst.loop_depth > 0 && !r.Chance(loop_edit_chance)) {
        continue;
      }
      const CandidateSite site{fi, ii};
      if (void_enabled) {
        buckets[static_cast<size_t>(InsertKind::kVoid)].push_back(site);
      }
      if (transform_enabled && !inst.top_feeds_loop_control &&
          inst.frame_stack_height > 0 && inst.stack_height > 0) {
        const std::span<const wasm::ValueType> stack = fn.StackBefore(inst);
        if (!stack.empty() && CanTransformTop(*analysis, fn, stack.back())) {
          buckets[static_cast<size_t>(InsertKind::kTopTransform)].push_back(
              site);
        }
      }
      if (replace_enabled) {
        wasm::ValueType leaf_type;
        if (LeafValueType(fn, wire_bytes, inst, &leaf_type)) {
          buckets[static_cast<size_t>(InsertKind::kLeafReplace)].push_back(
              site);
        }
      }
    }
  }

  std::vector<double> active_weights(kNumInsertKinds, 0.0);
  double total_weight = 0.0;
  for (size_t k = 0; k < 3; ++k) {
    if (!buckets[k].empty() && raw_weights[k] > 0.0) {
      active_weights[k] = raw_weights[k];
      total_weight += raw_weights[k];
    }
  }
  if (wrap_enabled && !pending_wrap_funcs.empty()) {
    const size_t wk = static_cast<size_t>(InsertKind::kWrapSpan);
    active_weights[wk] = raw_weights[wk];
    total_weight += raw_weights[wk];
  }
  if (total_weight <= 0.0) {
    return false;
  }

  std::vector<WasmWrapSpanSite> wrap_sites;
  size_t wrap_cursor = 0;
  bool wrap_shuffled = false;
  std::optional<ModuleBlockTypeIndex> bt_index;
  const wasm::ModuleAnalysis* bt_owner = nullptr;
  std::vector<bool> skip_inst_scratch;

  auto ensure_wrap_sites = [&]() -> bool {
    if (!wrap_sites.empty()) {
      return true;
    }
    if (!bt_index.has_value() || bt_owner != analysis.get()) {
      bt_index.emplace(*analysis);
      bt_owner = analysis.get();
    }
    if (!wrap_shuffled) {
      for (size_t i = pending_wrap_funcs.size(); i > 1; --i) {
        std::swap(pending_wrap_funcs[i - 1], pending_wrap_funcs[r.Index(i)]);
      }
      wrap_shuffled = true;
    }
    while (wrap_sites.empty() && wrap_cursor < pending_wrap_funcs.size()) {
      const size_t fi = pending_wrap_funcs[wrap_cursor++];
      const wasm::FunctionAnalysis& fn = analysis->functions[fi];
      skip_inst_scratch.assign(fn.instructions.size(), false);
      for (size_t ii = 0; ii < fn.instructions.size(); ++ii) {
        const wasm::InstructionRecord& inst = fn.instructions[ii];
        if (!HasInstWireBytes(wire_bytes, inst)) {
          Fatal(
              "WasmInsert: instruction +%u len %u in func #%u exceeds module "
              "size %zu",
              inst.offset, inst.length, fn.index, wire_bytes.size());
        }
        if (inst.protected_loop_control ||
            (inst.loop_depth > 0 && !r.Chance(loop_edit_chance))) {
          skip_inst_scratch[ii] = true;
        }
      }
      CollectWasmWrapSpansForFunctionImpl(*analysis, *bt_index, wire_bytes, fi,
                                          max_wrap_span, skip_inst_scratch,
                                          &wrap_sites);
    }
    return !wrap_sites.empty();
  };

  const std::vector<double>& numbers = wasm::InterestingNumbers(ctx.env);
  const int max_attempts = kWasmInsertMaxAttempts.AsInt();
  const int max_depth = kWasmInsertMaxDepth.AsInt();
  bool reanalyzed = false;
  std::vector<uint8_t> replacement;
  std::vector<uint32_t> emitted_opcodes;

  for (int attempt = 0; attempt < max_attempts; ++attempt) {
    InsertKind chosen_kind =
        static_cast<InsertKind>(r.Weighted(active_weights));
    if (chosen_kind == InsertKind::kWrapSpan && !ensure_wrap_sites()) {
      const size_t wk = static_cast<size_t>(InsertKind::kWrapSpan);
      total_weight -= active_weights[wk];
      active_weights[wk] = 0.0;
      if (total_weight <= 0.0) {
        return false;
      }
      chosen_kind = static_cast<InsertKind>(r.Weighted(active_weights));
    }
    replacement.clear();
    emitted_opcodes.clear();
    uint32_t extra_i32_locals = 0;
    uint32_t func_index = 0;
    uint32_t edit_offset = 0;
    uint32_t edit_length = 0;
    const char* inst_opcode_name = "";
    bool built = false;
    size_t wrap_pick = 0;

    if (chosen_kind == InsertKind::kWrapSpan) {
      wrap_pick = r.Index(wrap_sites.size());
      const WasmWrapSpanSite span = wrap_sites[wrap_pick];
      const wasm::FunctionAnalysis& fn = analysis->functions[span.func_idx];
      const wasm::InstructionRecord& first = fn.instructions[span.start_inst];
      const wasm::InstructionRecord& last = fn.instructions[span.end_inst];
      const wasm::InstructionRecord& next = fn.instructions[span.end_inst + 1];
      func_index = fn.index;
      edit_offset = first.offset;
      edit_length = (last.offset + last.length) - first.offset;
      const std::span<const uint8_t> span_bytes =
          wire_bytes.subspan(edit_offset, edit_length);
      const std::span<const wasm::ValueType> s_in = fn.StackBefore(first);
      const std::span<const wasm::ValueType> s_out = fn.StackBefore(next);
      std::span<const wasm::ValueType> params;
      std::span<const wasm::ValueType> results;
      if (span.zero_params) {
        results = s_out.subspan(first.stack_height);
      } else {
        params = s_in.subspan(first.stack_height - first.frame_stack_height,
                              first.frame_stack_height);
        results = s_out.subspan(next.stack_height - next.frame_stack_height,
                                next.frame_stack_height);
      }
      wasm::SynthContext sctx{
          *analysis,        fn, r, numbers, &emitted_opcodes, first.loop_depth,
          &extra_i32_locals};
      built = wasm::EmitWrapSpan(sctx, span_bytes, params, results,
                                 span.contains_loop_or_call, max_depth,
                                 &replacement);
    } else {
      const auto& bucket = buckets[static_cast<size_t>(chosen_kind)];
      const CandidateSite site = bucket[r.Index(bucket.size())];
      const wasm::FunctionAnalysis& fn = analysis->functions[site.func_idx];
      const wasm::InstructionRecord& inst = fn.instructions[site.inst_idx];
      func_index = fn.index;
      edit_offset = inst.offset;
      inst_opcode_name = inst.opcode_name;
      wasm::SynthContext sctx{
          *analysis,        fn, r, numbers, &emitted_opcodes, inst.loop_depth,
          &extra_i32_locals};
      switch (chosen_kind) {
        case InsertKind::kVoid:
          built = wasm::EmitVoidSequence(sctx, max_depth, &replacement);
          break;
        case InsertKind::kTopTransform: {
          const wasm::ValueType top_type = fn.StackBefore(inst).back();
          built =
              wasm::EmitTopTransform(sctx, top_type, max_depth, &replacement);
          break;
        }
        case InsertKind::kLeafReplace: {
          edit_length = inst.length;
          wasm::ValueType leaf_type;
          if (LeafValueType(fn, wire_bytes, inst, &leaf_type)) {
            built = wasm::EmitValue(sctx, leaf_type, max_depth, &replacement);
          }
          break;
        }
        case InsertKind::kWrapSpan:
          break;
      }
    }
    auto drop_failed_wrap_site = [&]() {
      if (chosen_kind == InsertKind::kWrapSpan &&
          wrap_pick < wrap_sites.size()) {
        wrap_sites[wrap_pick] = wrap_sites.back();
        wrap_sites.pop_back();
      }
    };
    if (!built || replacement.empty()) {
      drop_failed_wrap_site();
      continue;
    }

    if (edit_length > 0 && extra_i32_locals == 0) {
      const std::span<const uint8_t> orig_slice =
          wire_bytes.subspan(edit_offset, edit_length);
      if (replacement.size() == orig_slice.size() &&
          std::equal(orig_slice.begin(), orig_slice.end(),
                     replacement.begin())) {
        drop_failed_wrap_site();
        continue;
      }
    }

    wasm::BodyEditResult edit = wasm::CheckAndApplyBodyEdit(
        wire_bytes, &analysis, func_index, edit_offset, edit_length,
        replacement, &reanalyzed, max_body_bytes, extra_i32_locals);
    if (edit.stale()) {
      return false;
    }
    if (!edit.applied()) {
      drop_failed_wrap_site();
      continue;
    }

    const std::string ops_text = FormatOpcodeList(emitted_opcodes);
    switch (chosen_kind) {
      case InsertKind::kVoid:
        ctx.detail = StringPrintf("func #%u +%u: insert-void [%s]", func_index,
                                  edit_offset, ops_text.c_str());
        break;
      case InsertKind::kTopTransform:
        ctx.detail = StringPrintf("func #%u +%u: insert-top [%s]", func_index,
                                  edit_offset, ops_text.c_str());
        break;
      case InsertKind::kLeafReplace:
        ctx.detail =
            StringPrintf("func #%u +%u: replace-leaf %s -> [%s]", func_index,
                         edit_offset, inst_opcode_name, ops_text.c_str());
        break;
      case InsertKind::kWrapSpan:
        ctx.detail =
            StringPrintf("func #%u +%u: wrap-span (%u bytes) [%s]", func_index,
                         edit_offset, edit_length, ops_text.c_str());
        break;
    }
    target->bytes = std::move(edit.new_module);
    return true;
  }

  return false;
}

}  // namespace redline
