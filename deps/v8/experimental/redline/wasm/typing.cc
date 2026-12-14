// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/wasm/typing.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "experimental/redline/base/log.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/wasm/typing_internal.h"
#include "experimental/redline/wasm/typing_v8_internal.h"
#include "experimental/redline/wasm/v8_value_type.h"
#include "src/base/vector.h"
#include "src/wasm/canonical-types.h"
#include "src/wasm/decoder.h"
#include "src/wasm/function-body-decoder-impl.h"
#include "src/wasm/function-body-decoder.h"
#include "src/wasm/module-decoder.h"
#include "src/wasm/struct-types.h"
#include "src/wasm/value-type.h"
#include "src/wasm/wasm-constants.h"
#include "src/wasm/wasm-engine.h"
#include "src/wasm/wasm-features.h"
#include "src/wasm/wasm-module.h"
#include "src/wasm/wasm-opcodes-inl.h"
#include "src/wasm/wasm-opcodes.h"
#include "src/zone/accounting-allocator.h"
#include "src/zone/zone.h"

namespace redline {
namespace wasm {

namespace {

// Caps the canonical type count well below V8's `kMaxCanonicalTypes` (2 *
// kV8MaxWasmTypes). Small type sections run under a shared lock inside this
// headroom, while larger type sections serialize under an exclusive lock.
REDLINE_TUNABLE(kTypeLimit, "wasm.typing.type_limit", 100000, 32, 500000,
                "canonical type count limit before reset or refusal");
REDLINE_TUNABLE(kAllowReset, "wasm.typing.allow_reset", 1, 0, 1,
                "allow resetting V8 type canonicalizer at the limit (0 or 1)");
REDLINE_TUNABLE(kCacheEntries, "wasm.typing.max_cache_entries", 256, 0, 65536,
                "maximum cached Wasm module analyses (0 disables cache)");
REDLINE_TUNABLE(kMaxCacheBytes, "wasm.typing.max_cache_bytes", 64000000, 0,
                500000000,
                "maximum cached Wasm module analysis bytes (0 disables cache)");
REDLINE_TUNABLE(kMaxStackPoolEntries, "wasm.typing.max_stack_pool_entries",
                1000000, 256, 16000000,
                "maximum operand stack pool entries per Wasm module analysis");
REDLINE_TUNABLE(kMaxKnownTableSlots, "wasm.typing.max_known_table_slots", 256,
                1, 4096, "maximum known function slots tracked per table");
REDLINE_TUNABLE(kMaxInitTableSlots, "wasm.typing.max_init_table_slots", 16, 1,
                256, "maximum table initializer slots recorded per table");

constexpr uint32_t kSmallTypeSectionBound = 1024;

std::atomic<int> g_force_recgroup_mismatch_depth{0};

uint64_t HashStack(const std::vector<ValueType>& stack) {
  uint64_t h = 14695981039346656037ull;
  auto mix = [&h](uint64_t v) {
    h ^= v;
    h *= 1099511628211ull;
  };
  mix(stack.size());
  for (const ValueType& t : stack) {
    uint64_t packed = static_cast<uint64_t>(t.kind) |
                      (static_cast<uint64_t>(t.nullable ? 1u : 0u) << 8) |
                      (static_cast<uint64_t>(t.exact ? 1u : 0u) << 9) |
                      (static_cast<uint64_t>(t.shared ? 1u : 0u) << 10) |
                      (static_cast<uint64_t>(t.type_index) << 16);
    mix(packed);
  }
  return h;
}

struct StackSlice {
  uint32_t offset = 0;
  uint32_t height = 0;
};

// Interns operand stack snapshots into `FunctionAnalysis::stack_pool` so
// repeated stack shapes share one contiguous slice.
class StackInterner {
 public:
  explicit StackInterner(std::vector<ValueType>* pool) : pool_(pool) {}

  void Reset(std::vector<ValueType>* pool) {
    pool_ = pool;
    by_hash_.clear();
    has_last_ = false;
  }

  bool TryIntern(const std::vector<ValueType>& stack, size_t max_pool_entries,
                 uint32_t* out_offset) {
    const uint32_t height = static_cast<uint32_t>(stack.size());
    if (height == 0) {
      *out_offset = 0;
      return true;
    }
    if (has_last_ && last_.height == height && Matches(last_.offset, stack)) {
      *out_offset = last_.offset;
      return true;
    }
    const uint64_t hash = HashStack(stack);
    auto it = by_hash_.find(hash);
    if (it != by_hash_.end() && it->second.height == height &&
        Matches(it->second.offset, stack)) {
      last_ = it->second;
      has_last_ = true;
      *out_offset = it->second.offset;
      return true;
    }
    if (height > max_pool_entries ||
        pool_->size() > max_pool_entries - height) {
      return false;
    }
    const uint32_t offset = static_cast<uint32_t>(pool_->size());
    pool_->insert(pool_->end(), stack.begin(), stack.end());
    const StackSlice slice{offset, height};
    if (it == by_hash_.end()) {
      by_hash_.emplace(hash, slice);
    }
    last_ = slice;
    has_last_ = true;
    *out_offset = offset;
    return true;
  }

 private:
  bool Matches(uint32_t offset, const std::vector<ValueType>& stack) const {
    return std::equal(stack.begin(), stack.end(),
                      pool_->begin() + static_cast<ptrdiff_t>(offset));
  }

  std::vector<ValueType>* pool_;
  absl::flat_hash_map<uint64_t, StackSlice> by_hash_;
  StackSlice last_;
  bool has_last_ = false;
};

struct RecordingState {
  FunctionAnalysis* func = nullptr;
  StackInterner* interner = nullptr;
  std::vector<ValueType>* scratch_stack = nullptr;
  size_t max_stack_pool_entries = 0;
  size_t max_stack_work = 0;
  size_t stack_work_used = 0;
  bool budget_exceeded = false;
};

}  // namespace
}  // namespace wasm
}  // namespace redline

// V8's `INTERFACE_*_FUNCTIONS` macros refer to unqualified `v8::internal::wasm`
// types, so `RecordingInterface` lives in `v8::internal::wasm`.
namespace v8::internal::wasm {

namespace {

class RecordingInterface {
 public:
  using ValidationTag = Decoder::FullValidationTag;
  static constexpr DecodingMode decoding_mode = kFunctionBody;
  static constexpr bool kUsesPoppedArgs = false;
  using Value = ValueBase<ValidationTag>;
  using Control = ControlBase<Value, ValidationTag>;
  using FullDecoder =
      WasmFullDecoder<ValidationTag, RecordingInterface, decoding_mode>;

  explicit RecordingInterface(redline::wasm::RecordingState* state)
      : state_(state) {}

  void TraceInstruction(FullDecoder*, uint32_t) {}
  void StartFunction(FullDecoder*) {}

  void StartFunctionBody(FullDecoder* decoder, Control*) {
    redline::wasm::FunctionAnalysis* func = state_->func;
    func->code_offset = decoder->pc_offset();
    const base::Vector<ValueType> all_locals = decoder->local_types();
    const size_t param_count = func->params.size();
    if (all_locals.size() > param_count) {
      func->locals.reserve(all_locals.size() - param_count);
      for (size_t i = param_count; i < all_locals.size(); ++i) {
        func->locals.push_back(
            redline::wasm::ConvertV8ValueType(all_locals[i]));
      }
    }
  }

  void FinishFunction(FullDecoder*) {}
  void OnFirstError(FullDecoder*) {}

  void NextInstruction(FullDecoder* decoder, WasmOpcode) {
    if (state_->budget_exceeded) {
      return;
    }
    redline::wasm::InstructionRecord rec;
    rec.offset = decoder->pc_offset();
    const uint32_t depth = decoder->control_depth();
    rec.control_depth = depth;
    const uint32_t height = decoder->stack_size();
    rec.stack_height = height;
    const uint32_t frame_base =
        depth > 0 ? decoder->control_at(0)->stack_depth : 0;
    rec.frame_stack_height = height >= frame_base ? height - frame_base : 0;
    if (height > 0) {
      if (height > state_->max_stack_work - state_->stack_work_used) {
        state_->budget_exceeded = true;
        decoder->DecodeError("wasm typing: operand stack work budget exceeded");
        return;
      }
      state_->stack_work_used += height;
      std::vector<redline::wasm::ValueType>& scratch = *state_->scratch_stack;
      scratch.resize(height);
      for (uint32_t i = 0; i < height; ++i) {
        scratch[i] = redline::wasm::ConvertV8ValueType(
            decoder->stack_value(height - i)->type);
      }
      if (!state_->interner->TryIntern(scratch, state_->max_stack_pool_entries,
                                       &rec.stack_offset)) {
        state_->budget_exceeded = true;
        decoder->DecodeError("wasm typing: operand stack pool budget exceeded");
        return;
      }
    }
    state_->func->instructions.push_back(rec);
  }

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#define DEFINE_EMPTY_CALLBACK(name, ...) \
  void name(FullDecoder* __VA_OPT__(, ) __VA_ARGS__) {}
  INTERFACE_CONSTANT_FUNCTIONS(DEFINE_EMPTY_CALLBACK)
  INTERFACE_NON_CONSTANT_FUNCTIONS(DEFINE_EMPTY_CALLBACK)
#undef DEFINE_EMPTY_CALLBACK
#pragma GCC diagnostic pop

 private:
  redline::wasm::RecordingState* state_;
};

}  // namespace

}  // namespace v8::internal::wasm

namespace redline {
namespace wasm {

namespace iw = v8::internal::wasm;

namespace {

// Upper bound on worker threads reading small type sections under the shared
// lock at the same time. This reserve keeps V8 below `iw::kMaxCanonicalTypes`.
constexpr size_t kAssumedMaxSharedWorkers = 64;

static_assert(iw::kMaxCanonicalTypes >= 1000000);
static_assert(500000 + kAssumedMaxSharedWorkers * kSmallTypeSectionBound <
              iw::kMaxCanonicalTypes);
static_assert(500000 + iw::kV8MaxWasmTypes < iw::kMaxCanonicalTypes);
static_assert(iw::TypeCanonicalizer::kNumberOfPredefinedTypes < 32);

// Scans the section table of a decoded module's wire bytes.
void ScanSections(v8::base::Vector<const uint8_t> wire_bytes,
                  std::vector<SectionInfo>* out) {
  out->clear();
  if (wire_bytes.size() < kWasmHeaderSize) {
    return;
  }
  iw::Decoder decoder(wire_bytes);
  decoder.consume_bytes(kWasmHeaderSize, "wasm header");
  while (decoder.ok() && decoder.more()) {
    const uint32_t section_start = decoder.pc_offset();
    const uint8_t section_id = decoder.consume_u8("section id");
    const uint32_t payload_size = decoder.consume_u32v("section size");
    const uint32_t payload_offset = decoder.pc_offset();
    decoder.consume_bytes(payload_size, "section payload");
    if (!decoder.ok()) {
      break;
    }
    SectionInfo info;
    info.id = section_id;
    info.offset = section_start;
    info.payload_offset = payload_offset;
    info.payload_size = payload_size;
    info.size = (payload_offset - section_start) + payload_size;
    out->push_back(info);
  }
}

void FinalizeInstructions(v8::base::Vector<const uint8_t> wire_bytes,
                          const iw::WasmFunction& v8_func,
                          FunctionAnalysis* func) {
  const uint32_t body_end_offset = v8_func.code.end_offset();
  const uint8_t* const body_end = wire_bytes.begin() + body_end_offset;
  uint32_t cursor = func->code_offset;
  // Track open control frames to derive `loop_depth` in O(N) total time.
  std::vector<uint8_t> loop_stack = {0};
  uint32_t active_loops = 0;
  for (uint32_t i = 0; i < func->instructions.size(); ++i) {
    InstructionRecord& inst = func->instructions[i];
    if (inst.offset > cursor) {
      func->unreachable_gaps.push_back(
          UnreachableGap{cursor, inst.offset - cursor, i});
    }
    const uint8_t* const pc = wire_bytes.begin() + inst.offset;
    const uint32_t len = iw::OpcodeLength(pc, body_end);
    if (len == 0 || inst.offset + len > body_end_offset) {
      Fatal(
          "wasm typing: OpcodeLength returned %u at offset %u (body end %u) "
          "for func #%u",
          len, inst.offset, body_end_offset, v8_func.func_index);
    }
    const iw::WasmOpcode first = static_cast<iw::WasmOpcode>(*pc);
    iw::WasmOpcode full_op = first;
    if (iw::WasmOpcodes::IsPrefixOpcode(first)) {
      iw::Decoder op_decoder(pc, body_end);
      full_op =
          op_decoder.read_prefixed_opcode<iw::Decoder::NoValidationTag>(pc)
              .first;
    }
    while (loop_stack.size() > inst.control_depth) {
      active_loops -= loop_stack.back();
      loop_stack.pop_back();
    }
    while (loop_stack.size() < inst.control_depth) {
      loop_stack.push_back(0);
    }
    inst.loop_depth = active_loops;
    if (full_op == iw::kExprBlock || full_op == iw::kExprLoop ||
        full_op == iw::kExprIf || full_op == iw::kExprTry ||
        full_op == iw::kExprTryTable) {
      const uint8_t is_loop = (full_op == iw::kExprLoop) ? 1 : 0;
      loop_stack.push_back(is_loop);
      active_loops += is_loop;
    }
    inst.length = len;
    inst.opcode = static_cast<uint32_t>(full_op);
    inst.opcode_name = iw::WasmOpcodes::OpcodeName(full_op);
    cursor = inst.offset + inst.length;
  }
  if (cursor < body_end_offset) {
    func->unreachable_gaps.push_back(
        UnreachableGap{cursor, body_end_offset - cursor,
                       static_cast<uint32_t>(func->instructions.size())});
  }
}

bool FindTypeSectionPayload(v8::base::Vector<const uint8_t> wire_bytes,
                            std::span<const uint8_t>* out_payload) {
  *out_payload = {};
  if (wire_bytes.size() < 8) {
    return false;
  }
  static constexpr uint8_t kWasmMagic[8] = {0x00, 0x61, 0x73, 0x6d,
                                            0x01, 0x00, 0x00, 0x00};
  if (memcmp(wire_bytes.begin(), kWasmMagic, sizeof(kWasmMagic)) != 0) {
    return false;
  }
  iw::Decoder dec(wire_bytes.begin() + 8, wire_bytes.end(), 8);
  while (dec.ok() && dec.more()) {
    const uint8_t section_id = dec.consume_u8("section id");
    const uint32_t payload_size = dec.consume_u32v("section size");
    if (!dec.ok() || payload_size > dec.available_bytes()) {
      return false;
    }
    if (section_id == static_cast<uint8_t>(iw::kTypeSectionCode)) {
      *out_payload = std::span<const uint8_t>(dec.pc(), payload_size);
      return true;
    }
    if (section_id > static_cast<uint8_t>(iw::kTypeSectionCode)) {
      return false;
    }
    dec.consume_bytes(payload_size, "section payload");
  }
  return false;
}

// Returns a lower-bound byte estimate for the analysis and decoded V8 metadata.
size_t EstimateAnalysisBytes(const ModuleAnalysis& a) {
  size_t bytes = sizeof(ModuleAnalysis) + sizeof(iw::WasmModule) + a.wire_size;
  bytes += a.sections.capacity() * sizeof(SectionInfo);
  bytes +=
      a.types.capacity() * (sizeof(TypeDefInfo) + sizeof(iw::TypeDefinition));
  for (const TypeDefInfo& td : a.types) {
    bytes += (td.params.capacity() + td.results.capacity()) * sizeof(ValueType);
    bytes += td.fields.capacity() * sizeof(StructFieldInfo);
  }
  bytes += a.sig_groups.capacity() * sizeof(FunctionSigInfo);
  for (const FunctionSigInfo& sg : a.sig_groups) {
    bytes += (sg.params.capacity() + sg.results.capacity()) * sizeof(ValueType);
  }
  bytes += a.functions.capacity() *
           (sizeof(FunctionAnalysis) + sizeof(iw::WasmFunction));
  for (const FunctionAnalysis& fn : a.functions) {
    bytes += (fn.params.capacity() + fn.results.capacity() +
              fn.locals.capacity() + fn.stack_pool.capacity()) *
             sizeof(ValueType);
    bytes += fn.instructions.capacity() * sizeof(InstructionRecord);
    bytes += fn.unreachable_gaps.capacity() * sizeof(UnreachableGap);
    bytes += fn.protected_locals.capacity();
  }
  bytes += a.imports.capacity() * (sizeof(ImportInfo) + sizeof(iw::WasmImport));
  bytes += a.exports.capacity() * (sizeof(ExportInfo) + sizeof(iw::WasmExport));
  bytes += a.globals.capacity() * (sizeof(GlobalInfo) + sizeof(iw::WasmGlobal));
  bytes += a.tables.capacity() * (sizeof(TableInfo) + sizeof(iw::WasmTable));
  bytes +=
      a.memories.capacity() * (sizeof(MemoryInfo) + sizeof(iw::WasmMemory));
  bytes += a.tags.capacity() * (sizeof(TagInfo) + sizeof(iw::WasmTag));
  bytes += a.elem_segments.capacity() *
           (sizeof(ElemSegmentInfo) + sizeof(iw::WasmElemSegment));
  bytes += a.data_segments.capacity() *
           (sizeof(DataSegmentInfo) + sizeof(iw::WasmDataSegment));
  bytes += (a.call_graph_offsets.capacity() + a.call_graph_edges.capacity()) *
           sizeof(uint32_t);
  return bytes;
}

uint64_t HashFunctionSig(const FunctionSigInfo& sig) {
  uint64_t h = 14695981039346656037ull;
  auto mix = [&h](uint64_t v) {
    h ^= v;
    h *= 1099511628211ull;
  };
  auto mix_list = [&](const std::vector<ValueType>& types) {
    mix(types.size());
    for (const ValueType& t : types) {
      const uint64_t packed =
          static_cast<uint64_t>(t.kind) |
          (static_cast<uint64_t>(t.nullable ? 1u : 0u) << 8) |
          (static_cast<uint64_t>(t.exact ? 1u : 0u) << 9) |
          (static_cast<uint64_t>(t.shared ? 1u : 0u) << 10) |
          (static_cast<uint64_t>(t.type_index) << 16);
      mix(packed);
    }
  };
  mix_list(sig.params);
  mix_list(sig.results);
  return h;
}

void FormatTypeList(std::span<const ValueType> types, std::string* out) {
  for (size_t i = 0; i < types.size(); ++i) {
    if (i > 0) {
      *out += ", ";
    }
    *out += types[i].ToString();
  }
}

}  // namespace

namespace detail {

ScopedForceRecGroupMismatchForTest::ScopedForceRecGroupMismatchForTest() {
  g_force_recgroup_mismatch_depth.fetch_add(1, std::memory_order_relaxed);
}

ScopedForceRecGroupMismatchForTest::~ScopedForceRecGroupMismatchForTest() {
  g_force_recgroup_mismatch_depth.fetch_sub(1, std::memory_order_relaxed);
}

uint32_t OpcodePrefixLen(const uint8_t* pc, const uint8_t* end) {
  const iw::WasmOpcode first = static_cast<iw::WasmOpcode>(*pc);
  if (!iw::WasmOpcodes::IsPrefixOpcode(first)) {
    return 1;
  }
  iw::Decoder dec(pc, end);
  return dec.read_prefixed_opcode<iw::Decoder::NoValidationTag>(pc).second;
}

bool DecodeSingleU32Imm(v8::base::Vector<const uint8_t> wire_bytes,
                        const InstructionRecord& inst, uint32_t* out) {
  const uint8_t* const pc = wire_bytes.begin() + inst.offset;
  const uint8_t* const end = pc + inst.length;
  const uint32_t op_len = OpcodePrefixLen(pc, end);
  if (op_len >= inst.length) {
    return false;
  }
  iw::Decoder dec(pc + op_len, end);
  const auto [val, len] =
      dec.read_u32v<iw::Decoder::NoValidationTag>(pc + op_len);
  if (len == 0 || op_len + len > inst.length) {
    return false;
  }
  *out = val;
  return true;
}

}  // namespace detail

const char* SectionName(uint8_t section_id) {
  switch (section_id) {
    case 0:
      return "custom";
    case 1:
      return "type";
    case 2:
      return "import";
    case 3:
      return "function";
    case 4:
      return "table";
    case 5:
      return "memory";
    case 6:
      return "global";
    case 7:
      return "export";
    case 8:
      return "start";
    case 9:
      return "element";
    case 10:
      return "code";
    case 11:
      return "data";
    case 12:
      return "datacount";
    case 13:
      return "tag";
    case 14:
      return "stringref";
    default:
      return "unknown";
  }
}

struct ModuleAnalysis::DecodedState {
  std::shared_ptr<iw::WasmModule> module;
  iw::WasmDetectedFeatures detected;
  iw::WasmEnabledFeatures check_features;
};

namespace {

iw::WasmEnabledFeatures BaseCheckFeatures() {
  iw::WasmEnabledFeatures features = iw::WasmEnabledFeatures::All();
#define REMOVE_FEATURE(feat, ...) features.Remove(iw::WasmEnabledFeature::feat);
  FOREACH_EXPERIMENTAL_FEATURE_FLAG(IGNORE_NON_WASM_FEATURE, REMOVE_FEATURE,
                                    IGNORE_NON_WASM_FEATURE)
  FOREACH_PRE_STAGED_FEATURE_FLAG(IGNORE_NON_WASM_FEATURE, REMOVE_FEATURE,
                                  IGNORE_NON_WASM_FEATURE)
#undef REMOVE_FEATURE
  return features;
}

iw::WasmEnabledFeatures CheckFeaturesForModule(
    iw::WasmDetectedFeatures detected) {
  iw::WasmEnabledFeatures features = BaseCheckFeatures();
#define ADD_DETECTED(feat, ...)                 \
  if (detected.has_##feat()) {                  \
    features.Add(iw::WasmEnabledFeature::feat); \
  }
  FOREACH_WASM_FEATURE_FLAG(ADD_DETECTED)
#undef ADD_DETECTED
  return features;
}

bool IsStringRefValueType(const ValueType& t) {
  return t.kind == ValueTypeKind::kStringRef ||
         t.kind == ValueTypeKind::kStringViewWtf8 ||
         t.kind == ValueTypeKind::kStringViewWtf16 ||
         t.kind == ValueTypeKind::kStringViewIter ||
         t.kind == ValueTypeKind::kExternString;
}

bool ContainsStringRefType(std::span<const ValueType> types) {
  return std::ranges::any_of(types, IsStringRefValueType);
}

bool ModuleUsesStringRef(const iw::WasmModule& v8_module,
                         const ModuleAnalysis& analysis) {
  if (!v8_module.stringref_literals.empty()) {
    return true;
  }
  for (const TypeDefInfo& td : analysis.types) {
    if (ContainsStringRefType(td.params) || ContainsStringRefType(td.results) ||
        IsStringRefValueType(td.element_type)) {
      return true;
    }
    for (const StructFieldInfo& f : td.fields) {
      if (IsStringRefValueType(f.type)) {
        return true;
      }
    }
  }
  for (const GlobalInfo& g : analysis.globals) {
    if (IsStringRefValueType(g.type)) {
      return true;
    }
  }
  for (const TableInfo& t : analysis.tables) {
    if (IsStringRefValueType(t.element_type)) {
      return true;
    }
  }
  for (const ElemSegmentInfo& s : analysis.elem_segments) {
    if (IsStringRefValueType(s.type)) {
      return true;
    }
  }
  for (const TagInfo& tag : analysis.tags) {
    if (ContainsStringRefType(tag.params) ||
        ContainsStringRefType(tag.results)) {
      return true;
    }
  }
  for (const FunctionSigInfo& sg : analysis.sig_groups) {
    if (ContainsStringRefType(sg.params) || ContainsStringRefType(sg.results)) {
      return true;
    }
  }
  for (const FunctionAnalysis& fn : analysis.functions) {
    if (ContainsStringRefType(fn.params) || ContainsStringRefType(fn.results) ||
        ContainsStringRefType(fn.locals)) {
      return true;
    }
  }
  return false;
}

}  // namespace

ModuleAnalysis::ModuleAnalysis() = default;
ModuleAnalysis::~ModuleAnalysis() = default;

struct TypingManager::Impl {
  static constexpr uint32_t kInvalidSlot = ~uint32_t{0};

  struct CacheKey {
    uint64_t hash = 0;
    const uint8_t* data = nullptr;
    size_t size = 0;
  };

  struct CacheKeyHash {
    size_t operator()(const CacheKey& k) const {
      return static_cast<size_t>(k.hash);
    }
  };

  struct CacheKeyEq {
    bool operator()(const CacheKey& a, const CacheKey& b) const {
      return a.hash == b.hash && a.size == b.size &&
             (a.size == 0 || memcmp(a.data, b.data, a.size) == 0);
    }
  };

  struct CacheSlot {
    uint64_t hash = 0;
    std::unique_ptr<uint8_t[]> key_data;
    size_t key_size = 0;
    size_t key_cap = 0;
    size_t approx_bytes = 0;
    std::shared_ptr<const ModuleAnalysis> value;
    uint32_t prev = kInvalidSlot;
    uint32_t next = kInvalidSlot;
    bool occupied = false;

    CacheKey key() const { return CacheKey{hash, key_data.get(), key_size}; }
  };

  struct ZoneScratch {
    v8::internal::AccountingAllocator allocator;
    v8::internal::Zone zone{&allocator, "redline-wasm-typing"};
  };

  class ScopedZone {
   public:
    explicit ScopedZone(TypingManager::Impl* impl)
        : impl_(impl), scratch_(impl_->BorrowZone()) {}
    ~ScopedZone() { impl_->ReturnZone(std::move(scratch_)); }
    ScopedZone(const ScopedZone&) = delete;
    ScopedZone& operator=(const ScopedZone&) = delete;

    v8::internal::Zone* zone() const { return &scratch_->zone; }

   private:
    TypingManager::Impl* impl_;
    std::unique_ptr<ZoneScratch> scratch_;
  };

  // Lock order: always take `epoch_mutex` before `cache_mutex`.
  mutable std::shared_mutex epoch_mutex;
  mutable std::mutex cache_mutex;
  std::mutex zone_pool_mutex;

  std::vector<CacheSlot> slots;
  std::vector<uint32_t> free_slots;
  absl::flat_hash_map<CacheKey, uint32_t, CacheKeyHash, CacheKeyEq> index;
  uint32_t lru_head = kInvalidSlot;
  uint32_t lru_tail = kInvalidSlot;
  size_t cache_bytes = 0;
  std::vector<std::unique_ptr<ZoneScratch>> zone_pool;

  std::unique_ptr<ZoneScratch> BorrowZone() {
    std::unique_ptr<ZoneScratch> s;
    {
      std::scoped_lock<std::mutex> lock(zone_pool_mutex);
      if (!zone_pool.empty()) {
        s = std::move(zone_pool.back());
        zone_pool.pop_back();
      }
    }
    if (s == nullptr) {
      s = std::make_unique<ZoneScratch>();
    }
    s->zone.Reset();
    return s;
  }

  void ReturnZone(std::unique_ptr<ZoneScratch> s) {
    s->zone.Reset();
    std::scoped_lock<std::mutex> lock(zone_pool_mutex);
    if (zone_pool.size() < 32) {
      zone_pool.push_back(std::move(s));
    }
  }

  std::atomic<uint64_t> epoch{0};
  std::atomic<uint64_t> analyses{0};
  std::atomic<uint64_t> failures{0};
  std::atomic<uint64_t> cache_hits{0};
  std::atomic<uint64_t> resets{0};
  std::atomic<uint64_t> refusals{0};
  std::atomic<uint64_t> body_checks{0};
  std::atomic<uint64_t> body_checks_invalid{0};

  static uint64_t HashWireBytes(std::span<const uint8_t> bytes) {
    uint64_t h = 0x9e3779b97f4a7c15ull ^ static_cast<uint64_t>(bytes.size());
    const uint8_t* p = bytes.data();
    size_t n = bytes.size();
    while (n >= 8) {
      uint64_t w;
      memcpy(&w, p, 8);
      h ^= w;
      h *= 0xbf58476d1ce4e5b9ull;
      h ^= h >> 30;
      p += 8;
      n -= 8;
    }
    uint64_t tail = 0;
    for (size_t i = 0; i < n; ++i) {
      tail |= static_cast<uint64_t>(p[i]) << (i * 8);
    }
    h ^= tail;
    h *= 0x94d049bb133111ebull;
    return h ^ (h >> 31);
  }

  void Unlink(uint32_t s) {
    CacheSlot& slot = slots[s];
    if (slot.prev != kInvalidSlot) {
      slots[slot.prev].next = slot.next;
    } else {
      lru_head = slot.next;
    }
    if (slot.next != kInvalidSlot) {
      slots[slot.next].prev = slot.prev;
    } else {
      lru_tail = slot.prev;
    }
    slot.prev = kInvalidSlot;
    slot.next = kInvalidSlot;
  }

  void PushFront(uint32_t s) {
    CacheSlot& slot = slots[s];
    slot.prev = kInvalidSlot;
    slot.next = lru_head;
    if (lru_head != kInvalidSlot) {
      slots[lru_head].prev = s;
    } else {
      lru_tail = s;
    }
    lru_head = s;
  }

  void MoveToFront(uint32_t s) {
    if (s != lru_head) {
      Unlink(s);
      PushFront(s);
    }
  }

  void SetSlotKey(CacheSlot& slot, uint64_t hash,
                  std::span<const uint8_t> bytes) {
    slot.hash = hash;
    slot.key_size = bytes.size();
    if (!bytes.empty()) {
      if (slot.key_cap < bytes.size()) {
        slot.key_data = std::make_unique_for_overwrite<uint8_t[]>(bytes.size());
        slot.key_cap = bytes.size();
      }
      memcpy(slot.key_data.get(), bytes.data(), bytes.size());
    }
  }

  void EvictOne() {
    const uint32_t victim = lru_tail;
    if (victim == kInvalidSlot) {
      return;
    }
    cache_bytes -= std::min(cache_bytes, slots[victim].approx_bytes);
    slots[victim].approx_bytes = 0;
    index.erase(slots[victim].key());
    Unlink(victim);
    slots[victim].value.reset();
    slots[victim].occupied = false;
    free_slots.push_back(victim);
  }

  void ClearCacheUnlocked() {
    index.clear();
    cache_bytes = 0;
    for (uint32_t i = 0; i < static_cast<uint32_t>(slots.size()); ++i) {
      if (slots[i].occupied) {
        slots[i].occupied = false;
        slots[i].approx_bytes = 0;
        slots[i].value.reset();
        slots[i].prev = kInvalidSlot;
        slots[i].next = kInvalidSlot;
        free_slots.push_back(i);
      }
    }
    lru_head = kInvalidSlot;
    lru_tail = kInvalidSlot;
  }

  std::shared_ptr<const ModuleAnalysis> CacheLookupLocked(
      std::span<const uint8_t> bytes, uint64_t key_hash) {
    if (kCacheEntries.AsInt() <= 0 || kMaxCacheBytes.AsInt() <= 0) {
      return nullptr;
    }
    const CacheKey needle{key_hash, bytes.data(), bytes.size()};
    std::scoped_lock<std::mutex> lock(cache_mutex);
    auto it = index.find(needle);
    if (it == index.end()) {
      return nullptr;
    }
    const uint32_t s = it->second;
    MoveToFront(s);
    return slots[s].value;
  }

  std::shared_ptr<const ModuleAnalysis> CacheInsertLocked(
      std::span<const uint8_t> bytes, uint64_t key_hash,
      std::shared_ptr<const ModuleAnalysis> result) {
    const size_t cap = static_cast<size_t>(std::max(0, kCacheEntries.AsInt()));
    const size_t byte_cap =
        static_cast<size_t>(std::max(0, kMaxCacheBytes.AsInt()));
    const size_t entry_bytes =
        result != nullptr ? EstimateAnalysisBytes(*result) : 0;
    std::scoped_lock<std::mutex> lock(cache_mutex);
    if (cap == 0 || byte_cap == 0) {
      ClearCacheUnlocked();
      return result;
    }
    const CacheKey needle{key_hash, bytes.data(), bytes.size()};
    auto existing = index.find(needle);
    if (existing != index.end()) {
      const uint32_t s = existing->second;
      MoveToFront(s);
      return slots[s].value;
    }
    if (entry_bytes > byte_cap) {
      while (cache_bytes > byte_cap && lru_tail != kInvalidSlot) {
        EvictOne();
      }
      return result;
    }
    while ((index.size() >= cap || cache_bytes + entry_bytes > byte_cap) &&
           lru_tail != kInvalidSlot) {
      EvictOne();
    }
    uint32_t s = 0;
    if (!free_slots.empty()) {
      s = free_slots.back();
      free_slots.pop_back();
    } else {
      s = static_cast<uint32_t>(slots.size());
      slots.emplace_back();
    }
    CacheSlot& slot = slots[s];
    SetSlotKey(slot, key_hash, bytes);
    slot.approx_bytes = entry_bytes;
    slot.value = result;
    slot.occupied = true;
    cache_bytes += entry_bytes;
    PushFront(s);
    index.emplace(slot.key(), s);
    return result;
  }

  void ClearCacheLocked() {
    std::scoped_lock<std::mutex> lock(cache_mutex);
    ClearCacheUnlocked();
  }

  bool TryResetAtLimitLocked(size_t limit, std::string* error) {
    iw::TypeCanonicalizer* canon = iw::GetTypeCanonicalizer();
    const size_t current = canon->GetCurrentNumberOfTypes();
    if (current < limit ||
        current <= iw::TypeCanonicalizer::kNumberOfPredefinedTypes) {
      return true;
    }
    if (kAllowReset.AsInt() == 0) {
      if (error != nullptr) {
        *error = StringPrintf(
            "Wasm type canonicalizer reached limit (%zu >= %zu) and reset is "
            "disabled",
            current, limit);
      }
      return false;
    }
    const size_t native_modules = iw::GetWasmEngine()->NativeModuleCount();
    if (native_modules > 0) {
      if (error != nullptr) {
        *error = StringPrintf(
            "Wasm type canonicalizer reached limit (%zu >= %zu) and cannot "
            "reset while %zu native module(s) exist",
            current, limit, native_modules);
      }
      return false;
    }
    // Empty the cache before resetting V8's type table so cached decoded
    // modules drop before the new epoch starts.
    ClearCacheLocked();
    canon->EmptyStorageForTesting();
    epoch.fetch_add(1, std::memory_order_release);
    resets.fetch_add(1, std::memory_order_relaxed);
    return true;
  }

  bool TryResetAtLimit(size_t limit, std::string* error) {
    std::unique_lock<std::shared_mutex> exclusive(epoch_mutex);
    return TryResetAtLimitLocked(limit, error);
  }
};

// static
TypingManager& TypingManager::Instance() {
  static TypingManager* instance = new TypingManager();
  return *instance;
}

TypingManager::TypingManager() : impl_(std::make_unique<Impl>()) {}
TypingManager::~TypingManager() = default;

std::shared_ptr<const ModuleAnalysis> TypingManager::Analyze(
    std::span<const uint8_t> bytes, std::string* error) {
  if (error != nullptr) {
    error->clear();
  }
  impl_->analyses.fetch_add(1, std::memory_order_relaxed);

  const size_t limit = static_cast<size_t>(std::max(1, kTypeLimit.AsInt()));
  const uint64_t key_hash = Impl::HashWireBytes(bytes);
  static constexpr uint8_t kEmptyByte = 0;
  const uint8_t* const data_ptr = bytes.empty() ? &kEmptyByte : bytes.data();
  const v8::base::Vector<const uint8_t> wire_bytes(data_ptr, bytes.size());

  std::span<const uint8_t> type_payload;
  const bool has_type_sec = FindTypeSectionPayload(wire_bytes, &type_payload);
  const size_t type_upper_bound = has_type_sec ? type_payload.size() / 2 : 0;
  const bool large_type_section =
      has_type_sec && (type_upper_bound > kSmallTypeSectionBound);

  std::shared_lock<std::shared_mutex> shared;
  std::unique_lock<std::shared_mutex> exclusive;
  if (!large_type_section) {
    shared = std::shared_lock<std::shared_mutex>(impl_->epoch_mutex);
    if (auto cached = impl_->CacheLookupLocked(bytes, key_hash)) {
      impl_->cache_hits.fetch_add(1, std::memory_order_relaxed);
      return cached;
    }
    // Reset if canonical types hit the threshold. Concurrent small modules
    // stay bounded inside V8's headroom above `limit`.
    if (iw::GetTypeCanonicalizer()->GetCurrentNumberOfTypes() >= limit) {
      shared.unlock();
      if (!impl_->TryResetAtLimit(limit, error)) {
        impl_->refusals.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
      }
      shared.lock();
      if (auto cached = impl_->CacheLookupLocked(bytes, key_hash)) {
        impl_->cache_hits.fetch_add(1, std::memory_order_relaxed);
        return cached;
      }
    }
  } else {
    // Bound added canonical types from payload size and V8's per-module cap
    // instead of parsing unvalidated Type section bytes here.
    const size_t decl_types =
        std::min<size_t>(iw::kV8MaxWasmTypes, type_upper_bound);
    exclusive = std::unique_lock<std::shared_mutex>(impl_->epoch_mutex);
    if (auto cached = impl_->CacheLookupLocked(bytes, key_hash)) {
      impl_->cache_hits.fetch_add(1, std::memory_order_relaxed);
      return cached;
    }
    size_t current = iw::GetTypeCanonicalizer()->GetCurrentNumberOfTypes();
    if (current >= limit) {
      if (!impl_->TryResetAtLimitLocked(limit, error)) {
        impl_->refusals.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
      }
      current = iw::GetTypeCanonicalizer()->GetCurrentNumberOfTypes();
    }
    constexpr size_t kHardCap = iw::kMaxCanonicalTypes;
    if (decl_types >= kHardCap || current + decl_types >= kHardCap) {
      if (current > iw::TypeCanonicalizer::kNumberOfPredefinedTypes) {
        std::string ignore_err;
        impl_->TryResetAtLimitLocked(current, &ignore_err);
        current = iw::GetTypeCanonicalizer()->GetCurrentNumberOfTypes();
      }
      if (decl_types >= kHardCap || current + decl_types >= kHardCap) {
        impl_->refusals.fetch_add(1, std::memory_order_relaxed);
        if (error != nullptr) {
          *error = StringPrintf(
              "Wasm type canonicalizer capacity exceeded (%zu + %zu >= %zu)",
              current, decl_types, kHardCap);
        }
        return nullptr;
      }
    }
  }

  const uint64_t current_epoch = impl_->epoch.load(std::memory_order_acquire);

  const iw::WasmEnabledFeatures features = iw::WasmEnabledFeatures::All();
  iw::WasmDetectedFeatures detected;
  iw::ModuleResult decoded = iw::DecodeWasmModule(
      features, wire_bytes, /*validate_functions=*/false, &detected);
  if (decoded.failed()) {
    impl_->failures.fetch_add(1, std::memory_order_relaxed);
    if (error != nullptr) {
      *error = StringPrintf("module decode error at offset %u: %s",
                            decoded.error().offset(),
                            decoded.error().message().c_str());
    }
    return nullptr;
  }

  std::shared_ptr<iw::WasmModule> v8_module = std::move(decoded).value();
  auto result = std::make_shared<ModuleAnalysis>();
  result->epoch_ = current_epoch;
  result->wire_size = static_cast<uint32_t>(bytes.size());
  ScanSections(wire_bytes, &result->sections);
  result->num_types = static_cast<uint32_t>(v8_module->types.size());
  result->num_imports = static_cast<uint32_t>(v8_module->import_table.size());
  result->num_functions = static_cast<uint32_t>(v8_module->functions.size());
  result->num_imported_functions = v8_module->num_imported_functions;
  result->num_defined_functions = v8_module->num_defined_functions;
  result->num_globals = static_cast<uint32_t>(v8_module->globals.size());
  result->num_tables = static_cast<uint32_t>(v8_module->tables.size());
  result->num_memories = static_cast<uint32_t>(v8_module->memories.size());
  result->num_tags = static_cast<uint32_t>(v8_module->tags.size());
  result->num_elem_segments =
      static_cast<uint32_t>(v8_module->elem_segments.size());
  result->num_data_segments =
      static_cast<uint32_t>(v8_module->data_segments.size());
  result->export_names.reserve(v8_module->export_table.size());
  for (const iw::WasmExport& exp : v8_module->export_table) {
    if (exp.name.end_offset() <= wire_bytes.size()) {
      result->export_names.emplace_back(
          reinterpret_cast<const char*>(wire_bytes.begin() + exp.name.offset()),
          exp.name.length());
    }
  }

  std::vector<detail::DecodedTypeHeader> decoded_headers;
  std::string rec_err;
  const bool force_mismatch =
      g_force_recgroup_mismatch_depth.load(std::memory_order_relaxed) > 0;
  if (force_mismatch) {
    rec_err = "forced Type section scan mismatch for test";
  }
  if (force_mismatch ||
      !detail::ScanTypeSectionRecGroups(bytes, result->sections,
                                        result->num_types, &result->rec_groups,
                                        &decoded_headers, &rec_err) ||
      !detail::VerifyRecGroupsMatchV8Module(*v8_module, decoded_headers,
                                            &rec_err)) {
    impl_->failures.fetch_add(1, std::memory_order_relaxed);
    if (error != nullptr) {
      *error = StringPrintf("type section analysis unsupported: %s",
                            rec_err.c_str());
    }
    return nullptr;
  }
  size_t cur_rg = 0;
  result->types.reserve(v8_module->types.size());
  for (uint32_t ti = 0; ti < v8_module->types.size(); ++ti) {
    while (cur_rg + 1 < result->rec_groups.size() &&
           ti >= result->rec_groups[cur_rg].start +
                     result->rec_groups[cur_rg].count) {
      ++cur_rg;
    }
    const iw::TypeDefinition& td = v8_module->types[ti];
    TypeDefInfo info;
    info.supertype =
        td.supertype.valid() ? td.supertype.index : TypeDefInfo::kNoSupertype;
    info.canonical_id =
        v8_module->canonical_type_id(iw::ModuleTypeIndex{ti}).index;
    info.subtyping_depth = td.subtyping_depth;
    info.is_final = td.is_final;
    info.is_shared = static_cast<bool>(td.is_shared);
    info.has_descriptor = td.has_descriptor();
    info.is_descriptor = td.is_descriptor();
    info.descriptor_index =
        td.has_descriptor() ? td.descriptor.index : TypeDefInfo::kNoTypeIndex;
    info.describes_index =
        td.is_descriptor() ? td.describes.index : TypeDefInfo::kNoTypeIndex;
    if (cur_rg < result->rec_groups.size()) {
      info.rec_group_index = static_cast<uint32_t>(cur_rg);
    }
    switch (td.kind) {
      case iw::TypeDefinition::kFunction:
        info.kind = TypeDefKind::kFunction;
        if (td.function_sig != nullptr) {
          info.params.reserve(td.function_sig->parameter_count());
          for (iw::ValueType p : td.function_sig->parameters()) {
            info.params.push_back(ConvertV8ValueType(p));
          }
          info.results.reserve(td.function_sig->return_count());
          for (iw::ValueType r : td.function_sig->returns()) {
            info.results.push_back(ConvertV8ValueType(r));
          }
        }
        break;
      case iw::TypeDefinition::kStruct:
        info.kind = TypeDefKind::kStruct;
        if (td.struct_type != nullptr) {
          const uint32_t n = td.struct_type->field_count();
          info.fields.reserve(n);
          for (uint32_t i = 0; i < n; ++i) {
            info.fields.push_back(
                StructFieldInfo{ConvertV8ValueType(td.struct_type->field(i)),
                                td.struct_type->mutability(i)});
          }
        }
        break;
      case iw::TypeDefinition::kArray:
        info.kind = TypeDefKind::kArray;
        if (td.array_type != nullptr) {
          info.element_type = ConvertV8ValueType(td.array_type->element_type());
          info.element_mut = td.array_type->mutability();
        }
        break;
      case iw::TypeDefinition::kCont:
        info.kind = TypeDefKind::kCont;
        if (td.cont_type != nullptr) {
          info.cont_sig_index = td.cont_type->contfun_typeindex().index;
        }
        break;
    }
    result->types.push_back(std::move(info));
  }

  result->function_sig_indices.reserve(v8_module->functions.size());
  result->function_sig_groups.reserve(v8_module->functions.size());
  std::vector<uint32_t> sig_index_to_group(v8_module->types.size(), UINT32_MAX);
  absl::flat_hash_map<uint64_t, uint32_t> sig_bucket_head;
  std::vector<uint32_t> next_sig_in_bucket;
  for (const iw::WasmFunction& v8_func : v8_module->functions) {
    if (v8_func.declared_for_ref) {
      result->declared_func_refs.push_back(v8_func.func_index);
    }
    const uint32_t sig_idx = v8_func.sig_index.index;
    result->function_sig_indices.push_back(sig_idx);
    if (sig_idx < sig_index_to_group.size() &&
        sig_index_to_group[sig_idx] != UINT32_MAX) {
      result->function_sig_groups.push_back(sig_index_to_group[sig_idx]);
      continue;
    }
    FunctionSigInfo key;
    key.params.reserve(v8_func.sig->parameter_count());
    for (iw::ValueType p : v8_func.sig->parameters()) {
      key.params.push_back(ConvertV8ValueType(p));
    }
    key.results.reserve(v8_func.sig->return_count());
    for (iw::ValueType r : v8_func.sig->returns()) {
      key.results.push_back(ConvertV8ValueType(r));
    }
    const uint64_t sig_hash = HashFunctionSig(key);
    uint32_t group_id = UINT32_MAX;
    auto head_it = sig_bucket_head.find(sig_hash);
    if (head_it != sig_bucket_head.end()) {
      for (uint32_t cand = head_it->second; cand != UINT32_MAX;
           cand = next_sig_in_bucket[cand]) {
        if (result->sig_groups[cand] == key) {
          group_id = cand;
          break;
        }
      }
    }
    if (group_id == UINT32_MAX) {
      group_id = static_cast<uint32_t>(result->sig_groups.size());
      result->sig_groups.push_back(std::move(key));
      const uint32_t prev_head =
          head_it != sig_bucket_head.end() ? head_it->second : UINT32_MAX;
      next_sig_in_bucket.push_back(prev_head);
      sig_bucket_head[sig_hash] = group_id;
    }
    if (sig_idx < sig_index_to_group.size()) {
      sig_index_to_group[sig_idx] = group_id;
    }
    result->function_sig_groups.push_back(group_id);
  }
  result->globals.reserve(v8_module->globals.size());
  for (const iw::WasmGlobal& g : v8_module->globals) {
    result->globals.push_back(GlobalInfo{
        ConvertV8ValueType(g.type), g.mutability, g.imported, false, false});
  }
  result->memories.reserve(v8_module->memories.size());
  for (const iw::WasmMemory& mem : v8_module->memories) {
    const uint64_t min_bytes =
        mem.min_memory_size != 0
            ? static_cast<uint64_t>(mem.min_memory_size)
            : static_cast<uint64_t>(mem.initial_pages) * iw::kWasmPageSize;
    result->memories.push_back(
        MemoryInfo{mem.is_memory64(), static_cast<bool>(mem.is_shared),
                   min_bytes, mem.initial_pages, mem.maximum_pages,
                   mem.has_maximum_pages, mem.imported});
  }
  result->num_declared_data_segments = v8_module->num_declared_data_segments;
  result->data_segments.reserve(v8_module->data_segments.size());
  for (const iw::WasmDataSegment& seg : v8_module->data_segments) {
    result->data_segments.push_back(DataSegmentInfo{
        seg.source.length(), !seg.active, static_cast<bool>(seg.shared)});
  }
  result->elem_segments.reserve(v8_module->elem_segments.size());
  for (const iw::WasmElemSegment& seg : v8_module->elem_segments) {
    result->elem_segments.push_back(
        ElemSegmentInfo{ConvertV8ValueType(seg.type), seg.element_count,
                        seg.status == iw::WasmElemSegment::kStatusPassive,
                        static_cast<bool>(seg.shared)});
  }

  // Record tables and slots known to hold functions from table initializers
  // and active element segments. Clear recorded slots if an active segment
  // cannot be parsed completely.
  const uint32_t max_known_slots =
      static_cast<uint32_t>(std::max(1, kMaxKnownTableSlots.AsInt()));
  const uint32_t max_init_slots =
      static_cast<uint32_t>(std::max(1, kMaxInitTableSlots.AsInt()));
  result->tables.reserve(v8_module->tables.size());
  std::vector<std::map<uint32_t, uint32_t>> table_slots(
      v8_module->tables.size());
  for (size_t ti = 0; ti < v8_module->tables.size(); ++ti) {
    const iw::WasmTable& t = v8_module->tables[ti];
    TableInfo info;
    info.element_type = ConvertV8ValueType(t.type);
    info.initial_size = t.initial_size;
    info.maximum_size = t.maximum_size;
    info.has_maximum_size = t.has_maximum_size;
    info.is_table64 = t.is_table64();
    info.is_shared = static_cast<bool>(t.shared);
    info.is_imported = t.imported;
    if (!t.imported &&
        t.initial_value.kind() != iw::ConstantExpression::Kind::kEmpty &&
        t.initial_value.kind() != iw::ConstantExpression::Kind::kRefNull) {
      info.has_non_null_initializer = true;
    }
    if (!t.imported &&
        t.initial_value.kind() == iw::ConstantExpression::Kind::kRefFunc &&
        t.initial_value.index() < v8_module->functions.size()) {
      const uint32_t fill = std::min(t.initial_size, max_init_slots);
      const uint32_t fi = t.initial_value.index();
      for (uint32_t slot = 0; slot < fill; ++slot) {
        table_slots[ti][slot] = fi;
      }
    }
    result->tables.push_back(std::move(info));
  }
  for (const iw::WasmElemSegment& seg : v8_module->elem_segments) {
    if (seg.status != iw::WasmElemSegment::kStatusActive ||
        seg.table_index >= result->tables.size()) {
      continue;
    }
    TableInfo& table = result->tables[seg.table_index];
    if (table.has_unparsed_active_elem) {
      continue;
    }
    std::map<uint32_t, uint32_t>& slots = table_slots[seg.table_index];
    auto invalidate_table = [&] {
      table.has_unparsed_active_elem = true;
      slots.clear();
    };
    if (seg.elements_wire_bytes_offset > wire_bytes.size() ||
        seg.element_count > max_known_slots) {
      invalidate_table();
      continue;
    }
    uint64_t base_offset = 0;
    if (seg.offset.kind() == iw::ConstantExpression::Kind::kI32Const) {
      base_offset = static_cast<uint32_t>(seg.offset.i32_value());
    } else if (seg.offset.kind() ==
               iw::ConstantExpression::Kind::kWireBytesRef) {
      const iw::WireBytesRef ref = seg.offset.wire_bytes_ref();
      if (ref.end_offset() > wire_bytes.size() || ref.length() < 2 ||
          wire_bytes[ref.offset()] != static_cast<uint8_t>(iw::kExprI64Const)) {
        invalidate_table();
        continue;
      }
      iw::Decoder off_dec(wire_bytes.begin() + ref.offset() + 1,
                          wire_bytes.begin() + ref.end_offset());
      const auto [val, len] =
          off_dec.read_i64v<iw::Decoder::NoValidationTag>(off_dec.pc());
      if (val < 0 || ref.offset() + 1 + len >= ref.end_offset() ||
          wire_bytes[ref.offset() + 1 + len] !=
              static_cast<uint8_t>(iw::kExprEnd)) {
        invalidate_table();
        continue;
      }
      base_offset = static_cast<uint64_t>(val);
    } else {
      invalidate_table();
      continue;
    }

    iw::Decoder elem_dec(wire_bytes.begin() + seg.elements_wire_bytes_offset,
                         wire_bytes.end());
    if (seg.element_type == iw::WasmElemSegment::kFunctionIndexElements) {
      for (uint32_t i = 0; i < seg.element_count; ++i) {
        if (!elem_dec.ok() || !elem_dec.more()) {
          invalidate_table();
          break;
        }
        const uint32_t fi = elem_dec.consume_u32v("elem func idx");
        if (!elem_dec.ok() || fi >= v8_module->functions.size()) {
          invalidate_table();
          break;
        }
        const uint64_t slot = base_offset + i;
        if (slot < table.initial_size) {
          if (slots.size() < max_known_slots ||
              slots.count(static_cast<uint32_t>(slot)) > 0) {
            slots[static_cast<uint32_t>(slot)] = fi;
          } else {
            table.known_slots_truncated = true;
          }
        }
      }
    } else {
      for (uint32_t i = 0; i < seg.element_count; ++i) {
        if (!elem_dec.ok() || !elem_dec.more()) {
          invalidate_table();
          break;
        }
        const uint8_t op = elem_dec.consume_u8("elem expr op");
        const uint64_t slot = base_offset + i;
        if (op == static_cast<uint8_t>(iw::kExprRefFunc)) {
          const uint32_t fi = elem_dec.consume_u32v("elem ref.func idx");
          const uint8_t end_op = elem_dec.consume_u8("elem expr end");
          if (!elem_dec.ok() || end_op != static_cast<uint8_t>(iw::kExprEnd) ||
              fi >= v8_module->functions.size()) {
            invalidate_table();
            break;
          }
          if (slot < table.initial_size) {
            if (slots.size() < max_known_slots ||
                slots.count(static_cast<uint32_t>(slot)) > 0) {
              slots[static_cast<uint32_t>(slot)] = fi;
            } else {
              table.known_slots_truncated = true;
            }
          }
        } else if (op == static_cast<uint8_t>(iw::kExprRefNull)) {
          if (!elem_dec.more() || *elem_dec.pc() == iw::kSharedFlagCode) {
            invalidate_table();
            break;
          }
          const auto [ht_val, ht_len] =
              elem_dec.read_i33v<iw::Decoder::FullValidationTag>(elem_dec.pc());
          (void)ht_val;
          elem_dec.consume_bytes(ht_len, "elem ref.null ht");
          const uint8_t end_op = elem_dec.consume_u8("elem expr end");
          if (!elem_dec.ok() || end_op != static_cast<uint8_t>(iw::kExprEnd)) {
            invalidate_table();
            break;
          }
          if (slot < table.initial_size) {
            slots.erase(static_cast<uint32_t>(slot));
          }
        } else {
          invalidate_table();
          break;
        }
      }
    }
  }
  for (size_t ti = 0; ti < result->tables.size(); ++ti) {
    result->tables[ti].known_func_slots.reserve(table_slots[ti].size());
    for (const auto& [slot, fi] : table_slots[ti]) {
      result->tables[ti].known_func_slots.push_back(TableSlotInfo{slot, fi});
    }
  }

  result->tags.reserve(v8_module->tags.size());
  for (const iw::WasmTag& tag : v8_module->tags) {
    TagInfo info;
    info.sig_index = tag.sig_index.index;
    if (tag.sig != nullptr) {
      info.params.reserve(tag.sig->parameter_count());
      for (iw::ValueType p : tag.sig->parameters()) {
        info.params.push_back(ConvertV8ValueType(p));
      }
      info.results.reserve(tag.sig->return_count());
      for (iw::ValueType r : tag.sig->returns()) {
        info.results.push_back(ConvertV8ValueType(r));
      }
    }
    result->tags.push_back(std::move(info));
  }

  auto convert_kind = [](iw::ImportExportKindCode kind) -> ImportExportKind {
    switch (kind) {
      case iw::kExternalFunction:
      case iw::kExternalExactFunction:
        return ImportExportKind::kFunction;
      case iw::kExternalTable:
        return ImportExportKind::kTable;
      case iw::kExternalMemory:
        return ImportExportKind::kMemory;
      case iw::kExternalGlobal:
        return ImportExportKind::kGlobal;
      case iw::kExternalTag:
        return ImportExportKind::kTag;
    }
    return ImportExportKind::kFunction;
  };
  auto slice_name = [&wire_bytes](iw::WireBytesRef ref) -> std::string {
    if (ref.offset() > wire_bytes.size() ||
        ref.length() > wire_bytes.size() - ref.offset()) {
      return {};
    }
    return std::string(
        reinterpret_cast<const char*>(wire_bytes.begin() + ref.offset()),
        ref.length());
  };

  result->imports.reserve(v8_module->import_table.size());
  result->function_builtins.assign(result->num_imported_functions,
                                   BuiltinImportKind::kNone);
  for (const iw::WasmImport& imp : v8_module->import_table) {
    std::string mod = slice_name(imp.module_name);
    std::string field = slice_name(imp.field_name);
    const ImportExportKind kind = convert_kind(imp.kind);
    BuiltinImportKind builtin_kind = BuiltinImportKind::kNone;
    if (kind == ImportExportKind::kFunction) {
      builtin_kind =
          detail::ClassifyBuiltinImport(*v8_module, mod, field, imp.index);
      if (imp.index < result->function_builtins.size()) {
        result->function_builtins[imp.index] = builtin_kind;
      }
    }
    result->imports.push_back(
        ImportInfo{std::move(mod), std::move(field), kind, imp.index,
                   imp.kind == iw::kExternalExactFunction, builtin_kind});
  }
  result->exports.reserve(v8_module->export_table.size());
  for (const iw::WasmExport& exp : v8_module->export_table) {
    result->exports.push_back(
        ExportInfo{slice_name(exp.name), convert_kind(exp.kind), exp.index,
                   exp.kind == iw::kExternalExactFunction});
  }
  for (const SectionInfo& sec : result->sections) {
    if (sec.id != 0 || sec.payload_offset > wire_bytes.size() ||
        sec.payload_size > wire_bytes.size() - sec.payload_offset) {
      continue;
    }
    iw::Decoder name_dec(
        wire_bytes.begin() + sec.payload_offset,
        wire_bytes.begin() + sec.payload_offset + sec.payload_size);
    const uint32_t name_len = name_dec.consume_u32v("custom section name len");
    const uint32_t name_start = name_dec.pc_offset();
    name_dec.consume_bytes(name_len, "custom section name");
    if (name_dec.ok() && name_start <= sec.payload_size &&
        name_len <= sec.payload_size - name_start) {
      result->custom_section_names.emplace_back(
          reinterpret_cast<const char*>(wire_bytes.begin() +
                                        sec.payload_offset + name_start),
          name_len);
    }
  }

  const v8::base::Vector<const iw::WasmFunction> defined =
      v8_module->defined_functions();
  result->functions.reserve(defined.size());

  Impl::ScopedZone scoped_zone(impl_.get());
  std::vector<ValueType> scratch_stack;
  StackInterner interner(nullptr);
  size_t remaining_pool_budget =
      static_cast<size_t>(std::max(1, kMaxStackPoolEntries.AsInt()));
  size_t remaining_work_budget =
      std::max<size_t>(65536, 4 * remaining_pool_budget);

  for (const iw::WasmFunction& v8_func : defined) {
    scoped_zone.zone()->Reset();
    FunctionAnalysis fn;
    fn.index = v8_func.func_index;
    fn.sig_index = v8_func.sig_index.index;
    fn.body_offset = v8_func.code.offset();
    fn.body_size = v8_func.code.length();
    fn.code_offset = v8_func.code.offset();

    fn.params.reserve(v8_func.sig->parameter_count());
    for (iw::ValueType p : v8_func.sig->parameters()) {
      fn.params.push_back(ConvertV8ValueType(p));
    }
    fn.results.reserve(v8_func.sig->return_count());
    for (iw::ValueType r : v8_func.sig->returns()) {
      fn.results.push_back(ConvertV8ValueType(r));
    }

    const size_t init_inst_reserve =
        std::min<size_t>(std::max<size_t>(4, v8_func.code.length()), 4096);
    fn.instructions.reserve(init_inst_reserve);
    interner.Reset(&fn.stack_pool);
    RecordingState state{&fn, &interner, &scratch_stack, remaining_pool_budget,
                         remaining_work_budget};
    iw::FunctionBody body(v8_func.sig, v8_func.code.offset(),
                          wire_bytes.begin() + v8_func.code.offset(),
                          wire_bytes.begin() + v8_func.code.end_offset());
    iw::WasmFullDecoder<iw::Decoder::FullValidationTag, iw::RecordingInterface,
                        iw::RecordingInterface::decoding_mode>
        decoder(scoped_zone.zone(), v8_module.get(), features, &detected, body,
                &state);
    decoder.Decode();
    if (state.budget_exceeded) {
      impl_->refusals.fetch_add(1, std::memory_order_relaxed);
      if (error != nullptr) {
        *error =
            decoder.failed()
                ? decoder.error().message()
                : std::string("wasm typing: operand stack budget exceeded");
      }
      return nullptr;
    }
    if (decoder.failed()) {
      impl_->failures.fetch_add(1, std::memory_order_relaxed);
      if (error != nullptr) {
        *error = StringPrintf("func #%u validation error at offset %u: %s",
                              v8_func.func_index, decoder.error().offset(),
                              decoder.error().message().c_str());
      }
      return nullptr;
    }
    FinalizeInstructions(wire_bytes, v8_func, &fn);
    fn.instructions.shrink_to_fit();
    fn.stack_pool.shrink_to_fit();
    remaining_pool_budget -=
        std::min(remaining_pool_budget, fn.stack_pool.size());
    remaining_work_budget -=
        std::min(remaining_work_budget, state.stack_work_used);
    result->functions.push_back(std::move(fn));
  }

  detail::AnalyzeModuleLoopControl(wire_bytes, *v8_module, result.get());
  detail::AnalyzeCallGraphAndTableWrites(wire_bytes, *v8_module, result.get());

  result->num_stringref_literals =
      static_cast<uint32_t>(v8_module->stringref_literals.size());
  // V8 sets `detected.add_stringref()` only on bodies with stringref opcodes.
  // Mark it here for literal sections or types so `CheckFunctionBody` allows
  // them.
  if (!detected.has_stringref() && ModuleUsesStringRef(*v8_module, *result)) {
    detected.add_stringref();
  }

  result->decoded_ = std::make_unique<ModuleAnalysis::DecodedState>();
  result->decoded_->module = std::move(v8_module);
  result->decoded_->detected = detected;
  result->decoded_->check_features = CheckFeaturesForModule(detected);
  result->fp16_enabled = result->decoded_->check_features.has_fp16();
  result->has_legacy_eh = detected.has_legacy_eh();
  result->has_exnref = detected.has_exnref();
  result->stringref_enabled = result->decoded_->check_features.has_stringref();

  return impl_->CacheInsertLocked(bytes, key_hash, std::move(result));
}

BodyCheckResult TypingManager::CheckFunctionBody(
    const ModuleAnalysis& analysis, uint32_t function_index,
    std::span<const uint8_t> body_bytes) const {
  impl_->body_checks.fetch_add(1, std::memory_order_relaxed);
  std::shared_lock<std::shared_mutex> shared(impl_->epoch_mutex);
  const uint64_t current_epoch = impl_->epoch.load(std::memory_order_acquire);
  if (analysis.epoch_ != current_epoch) {
    return BodyCheckResult{
        BodyCheckStatus::kStale,
        StringPrintf("module analysis from epoch %llu is stale (current %llu)",
                     static_cast<unsigned long long>(analysis.epoch_),
                     static_cast<unsigned long long>(current_epoch)),
        0};
  }
  if (analysis.decoded_ == nullptr || analysis.decoded_->module == nullptr) {
    impl_->body_checks_invalid.fetch_add(1, std::memory_order_relaxed);
    return BodyCheckResult{BodyCheckStatus::kInvalid,
                           "module analysis has no decoded V8 module", 0};
  }
  const iw::WasmModule* module = analysis.decoded_->module.get();
  if (function_index >= module->functions.size()) {
    impl_->body_checks_invalid.fetch_add(1, std::memory_order_relaxed);
    return BodyCheckResult{
        BodyCheckStatus::kInvalid,
        StringPrintf("function index %u is out of range (%zu functions)",
                     function_index, module->functions.size()),
        0};
  }
  if (function_index < module->num_imported_functions) {
    impl_->body_checks_invalid.fetch_add(1, std::memory_order_relaxed);
    return BodyCheckResult{
        BodyCheckStatus::kInvalid,
        StringPrintf("function %u is an import and has no body",
                     function_index),
        0};
  }

  const iw::WasmFunction& v8_func = module->functions[function_index];
  static constexpr uint8_t kEmptyByte = 0;
  const uint8_t* const data_ptr =
      body_bytes.empty() ? &kEmptyByte : body_bytes.data();
  iw::FunctionBody body(v8_func.sig, /*offset=*/0, data_ptr,
                        data_ptr + body_bytes.size());

  Impl::ScopedZone scoped_zone(impl_.get());
  iw::WasmDetectedFeatures detected;
  if (analysis.has_legacy_eh) {
    detected.add_legacy_eh();
  }
  iw::DecodeResult res = iw::ValidateFunctionBody(
      scoped_zone.zone(), analysis.decoded_->check_features, module, &detected,
      body);
  if (res.failed()) {
    impl_->body_checks_invalid.fetch_add(1, std::memory_order_relaxed);
    return BodyCheckResult{BodyCheckStatus::kInvalid, res.error().message(),
                           res.error().offset()};
  }
  return BodyCheckResult{BodyCheckStatus::kValid, "", 0};
}

TypingStats TypingManager::Stats() const {
  TypingStats stats;
  stats.analyses = impl_->analyses.load(std::memory_order_relaxed);
  stats.failures = impl_->failures.load(std::memory_order_relaxed);
  stats.cache_hits = impl_->cache_hits.load(std::memory_order_relaxed);
  stats.resets = impl_->resets.load(std::memory_order_relaxed);
  stats.refusals = impl_->refusals.load(std::memory_order_relaxed);
  stats.body_checks = impl_->body_checks.load(std::memory_order_relaxed);
  stats.body_checks_invalid =
      impl_->body_checks_invalid.load(std::memory_order_relaxed);
  stats.epoch = impl_->epoch.load(std::memory_order_acquire);
  stats.current_type_count = CurrentTypeCount();
  {
    std::shared_lock<std::shared_mutex> shared(impl_->epoch_mutex);
    std::scoped_lock<std::mutex> lock(impl_->cache_mutex);
    stats.cache_size = impl_->index.size();
  }
  return stats;
}

size_t TypingManager::CurrentTypeCount() const {
  std::shared_lock<std::shared_mutex> shared(impl_->epoch_mutex);
  return iw::GetTypeCanonicalizer()->GetCurrentNumberOfTypes();
}

size_t TypingManager::NativeModuleCount() const {
  return iw::GetWasmEngine()->NativeModuleCount();
}

uint64_t TypingManager::Epoch() const {
  return impl_->epoch.load(std::memory_order_acquire);
}

void TypingManager::ClearCache() {
  std::shared_lock<std::shared_mutex> shared(impl_->epoch_mutex);
  impl_->ClearCacheLocked();
}

bool TypingManager::WithCanonicalizerLock(const std::function<bool()>& fn,
                                          std::string* error) {
  if (error != nullptr) {
    error->clear();
  }
  const size_t limit = static_cast<size_t>(std::max(1, kTypeLimit.AsInt()));
  std::unique_lock<std::shared_mutex> exclusive(impl_->epoch_mutex);
  if (iw::GetTypeCanonicalizer()->GetCurrentNumberOfTypes() >= limit &&
      !impl_->TryResetAtLimitLocked(limit, error)) {
    impl_->refusals.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  return fn();
}

std::shared_ptr<const ModuleAnalysis> AnalyzeModule(
    std::span<const uint8_t> bytes, std::string* error) {
  return TypingManager::Instance().Analyze(bytes, error);
}

BodyCheckResult CheckFunctionBody(const ModuleAnalysis& analysis,
                                  uint32_t function_index,
                                  std::span<const uint8_t> body_bytes) {
  return TypingManager::Instance().CheckFunctionBody(analysis, function_index,
                                                     body_bytes);
}

std::string FormatAnalysis(const ModuleAnalysis& analysis) {
  std::string out;
  out += StringPrintf(
      "counts: types=%u imports=%u functions=%u (imported=%u defined=%u) "
      "globals=%u tables=%u memories=%u tags=%u\n",
      analysis.num_types, analysis.num_imports, analysis.num_functions,
      analysis.num_imported_functions, analysis.num_defined_functions,
      analysis.num_globals, analysis.num_tables, analysis.num_memories,
      analysis.num_tags);
  out += StringPrintf("sections (%zu):\n", analysis.sections.size());
  for (size_t i = 0; i < analysis.sections.size(); ++i) {
    const SectionInfo& sec = analysis.sections[i];
    out += StringPrintf(
        "  [%zu] %s (id=%u) offset=%u size=%u (payload offset=%u size=%u)\n", i,
        SectionName(sec.id), sec.id, sec.offset, sec.size, sec.payload_offset,
        sec.payload_size);
  }
  for (const FunctionAnalysis& fn : analysis.functions) {
    std::string params;
    std::string results;
    std::string locals;
    FormatTypeList(fn.params, &params);
    FormatTypeList(fn.results, &results);
    FormatTypeList(fn.locals, &locals);
    out += StringPrintf(
        "func #%u (type %u): (%s) -> (%s) locals=[%s] body=+%u..+%u (%u "
        "bytes)\n",
        fn.index, fn.sig_index, params.c_str(), results.c_str(), locals.c_str(),
        fn.body_offset, fn.body_offset + fn.body_size, fn.body_size);

    size_t gap_idx = 0;
    for (uint32_t i = 0; i < fn.instructions.size(); ++i) {
      while (gap_idx < fn.unreachable_gaps.size() &&
             fn.unreachable_gaps[gap_idx].before_instruction == i) {
        const UnreachableGap& gap = fn.unreachable_gaps[gap_idx++];
        out += StringPrintf("  +%u (%u) <unreachable gap>\n", gap.offset,
                            gap.size);
      }
      const InstructionRecord& inst = fn.instructions[i];
      std::string stack_text;
      FormatTypeList(fn.StackBefore(inst), &stack_text);
      out += StringPrintf("  +%u (%u) [d=%u] %-24s stack=[%s]\n", inst.offset,
                          inst.length, inst.control_depth, inst.opcode_name,
                          stack_text.c_str());
    }
    while (gap_idx < fn.unreachable_gaps.size()) {
      const UnreachableGap& gap = fn.unreachable_gaps[gap_idx++];
      out +=
          StringPrintf("  +%u (%u) <unreachable gap>\n", gap.offset, gap.size);
    }
  }
  return out;
}

}  // namespace wasm
}  // namespace redline
