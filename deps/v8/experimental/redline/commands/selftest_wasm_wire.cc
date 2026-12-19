// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/commands/selftest_wasm_wire.h"

#include <array>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "experimental/redline/base/log.h"
#include "experimental/redline/commands/selftest_wasm_helpers.h"
#include "experimental/redline/core/random.h"
#include "experimental/redline/wasm/body_edit.h"
#include "experimental/redline/wasm/module_edit.h"
#include "experimental/redline/wasm/opcodes.h"
#include "experimental/redline/wasm/typing.h"
#include "experimental/redline/wasm/values.h"
#include "experimental/redline/wasm/wire_builder.h"
#include "experimental/redline/wasm/wire_edit.h"

namespace redline {
namespace {

using wasm::ValueType;
using wasm::ValueTypeKind;

void CheckLebAndBuilderRollback(Checker* checker) {
  // Boundary round-trips for signed and unsigned LEB128 helpers.
  bool leb_ok = true;
  for (uint32_t v : {0u, 1u, 127u, 128u, 0x7fffffffu, 0xffffffffu}) {
    std::vector<uint8_t> buf;
    wasm::EncodeU32Leb(v, &buf);
    size_t pos = 0;
    uint32_t decoded = 0;
    if (!wasm::DecodeU32Leb(buf, &pos, &decoded) || pos != buf.size() ||
        decoded != v) {
      leb_ok = false;
    }
  }
  for (int32_t v : {0, -1, 1, std::numeric_limits<int32_t>::min(),
                    std::numeric_limits<int32_t>::max()}) {
    std::vector<uint8_t> buf;
    wasm::EncodeI32Leb(v, &buf);
    size_t pos = 0;
    int32_t decoded = 0;
    if (!wasm::DecodeI32Leb(buf, &pos, &decoded) || pos != buf.size() ||
        decoded != v) {
      leb_ok = false;
    }
  }
  for (int64_t v : {int64_t{0}, int64_t{-1}, int64_t{1},
                    std::numeric_limits<int64_t>::min(),
                    std::numeric_limits<int64_t>::max()}) {
    std::vector<uint8_t> buf;
    wasm::EncodeI64Leb(v, &buf);
    size_t pos = 0;
    int64_t decoded = 0;
    if (!wasm::DecodeI64Leb(buf, &pos, &decoded) || pos != buf.size() ||
        decoded != v) {
      leb_ok = false;
    }
  }
  checker->Check("wasm wire: LEB128 boundary round-trips succeed", leb_ok, "");

  // Reject partial writes when type body encoding fails.
  const std::vector<uint8_t> prefix = {0xaa, 0xbb};
  std::vector<uint8_t> func_buf = prefix;
  const std::array<ValueType, 1> bad_params = {ValueType{ValueTypeKind::kTop}};
  const bool func_failed =
      !wasm::EncodeFuncTypeBody(bad_params, {}, &func_buf) &&
      func_buf == prefix;
  std::vector<uint8_t> struct_buf = prefix;
  const std::array<wasm::StructFieldInfo, 1> bad_fields = {
      wasm::StructFieldInfo{ValueType{ValueTypeKind::kVoid}, false}};
  const bool struct_failed =
      !wasm::EncodeStructTypeBody(bad_fields, &struct_buf) &&
      struct_buf == prefix;
  checker->Check(
      "wasm wire: EncodeFuncTypeBody and EncodeStructTypeBody roll back on err",
      func_failed && struct_failed, "");
}

void CheckBoundedParsersAndValues(Checker* checker) {
  // Reject huge counts in tiny payloads before allocating.
  const std::vector<uint8_t> huge_count = {0xff, 0xff, 0xff, 0x7f};
  wasm::ParsedTypeSection tsec;
  std::vector<wasm::ParsedGlobalEntry> gsec;
  std::vector<wasm::ParsedTableEntry> tabsec;
  std::vector<wasm::ParsedMemoryEntry> msec;
  std::string err;
  const bool parse_rejected =
      !wasm::ParseTypeSection(huge_count, &tsec, &err) &&
      !wasm::ParseGlobalSection(huge_count, &gsec, &err) &&
      !wasm::ParseTableSection(huge_count, &tabsec, &err) &&
      !wasm::ParseMemorySection(huge_count, &msec, &err);

  // Reject huge `body_count` in `ReplaceFunctionBodies` without OOM.
  std::vector<uint8_t> overlong_mod = BuildWasmModuleHeader();
  AppendWasmSection(&overlong_mod, wasm::kSectionType,
                    {0x01, 0x60, 0x00, 0x00});
  AppendWasmSection(&overlong_mod, wasm::kSectionFunction, {0x01, 0x00});
  // Code section with 5-byte overlong LEB128 count (= 1) so patching the
  // count to `0x7fffffff` keeps `module_bytes.size() == analysis.wire_size`.
  AppendWasmSection(&overlong_mod, wasm::kSectionCode,
                    {0x81, 0x80, 0x80, 0x80, 0x00, 0x03, 0x00, 0x01, 0x0b});
  std::shared_ptr<const wasm::ModuleAnalysis> base_analysis =
      wasm::AnalyzeModule(overlong_mod, &err);
  bool replace_rejected = false;
  if (base_analysis != nullptr) {
    std::vector<uint8_t> mutated_mod = overlong_mod;
    for (const wasm::SectionInfo& sec : base_analysis->sections) {
      if (sec.id == wasm::kSectionCode && sec.payload_size >= 5) {
        mutated_mod[sec.payload_offset + 0] = 0xff;
        mutated_mod[sec.payload_offset + 1] = 0xff;
        mutated_mod[sec.payload_offset + 2] = 0xff;
        mutated_mod[sec.payload_offset + 3] = 0xff;
        mutated_mod[sec.payload_offset + 4] = 0x07;
      }
    }
    const std::array<uint32_t, 1> fn_ids = {0};
    const std::array<uint8_t, 2> repl = {0x00, 0x0b};
    std::vector<uint8_t> out_mod;
    replace_rejected = !wasm::ReplaceFunctionBodies(
        mutated_mod, *base_analysis, fn_ids, repl, &out_mod, &err);
  }
  checker->Check(
      "wasm wire: section parsers and ReplaceFunctionBodies reject bad counts",
      parse_rejected && replace_rejected, err);

  // Exercise interesting numeric helpers deterministically.
  Random rng(12345);
  const std::array<double, 4> numbers = {-1.0, 0.0, 42.0, 1e18};
  int32_t saw_i32 = wasm::PickInterestingI32(rng, numbers);
  int64_t saw_i64 = wasm::PickInterestingI64(rng, numbers);
  std::array<uint8_t, wasm::kV128Bytes> v128{};
  bool saw_v128_nonzero = false;
  for (int i = 0; i < 16; ++i) {
    wasm::FillInterestingV128(rng, numbers, &v128);
    for (uint8_t b : v128) {
      if (b != 0) {
        saw_v128_nonzero = true;
      }
    }
  }
  const std::array<uint8_t, 8> le_bytes = {1, 2, 3, 4, 5, 6, 7, 8};
  const uint32_t u32 = wasm::ReadU32Le(std::span(le_bytes).first<4>());
  const uint64_t u64 = wasm::ReadU64Le(std::span<const uint8_t, 8>(le_bytes));
  const bool i64_valid = saw_i64 == -1 || saw_i64 == 0 || saw_i64 == 42 ||
                         saw_i64 <= -0x100000000LL || saw_i64 >= 0xffffffffLL;
  checker->Check("wasm wire: interesting-value pickers and LE readers work",
                 (saw_i32 == -1 || saw_i32 == 0 || saw_i32 == 42) &&
                     saw_v128_nonzero && u32 == 0x04030201u &&
                     u64 == 0x0807060504030201ull && i64_valid,
                 "");
}

void CheckMinKeptTypeRecGroupsCases(Checker* checker) {
  std::string err;
  // Build base types shared across subcases:
  //   0: func () -> ()
  //   1: struct { i32 }
  //   2: func () -> () (trailing unused group)
  auto make_type_sec = [](bool add_cont_type) {
    std::vector<uint8_t> sec;
    wasm::EncodeU32Leb(add_cont_type ? 4u : 3u, &sec);
    wasm::EncodeFuncTypeBody({}, {}, &sec);
    const std::array<wasm::StructFieldInfo, 1> sf = {
        wasm::StructFieldInfo{ValueType::I32(), false}};
    wasm::EncodeStructTypeBody(sf, &sec);
    if (add_cont_type) {
      // Group 2: `cont 0` (type index 2).
      sec.push_back(wasm::kTypeCodeCont);
      wasm::EncodeU32Leb(0, &sec);
    }
    // Trailing unused group.
    wasm::EncodeFuncTypeBody({}, {}, &sec);
    return sec;
  };

  auto build_with_body_and_elem = [&](std::span<const uint8_t> body_ops,
                                      std::span<const uint8_t> elem_payload,
                                      bool add_cont_type) {
    std::vector<uint8_t> mod = BuildWasmModuleHeader();
    AppendWasmSection(&mod, wasm::kSectionType, make_type_sec(add_cont_type));
    AppendWasmSection(&mod, wasm::kSectionFunction, {0x01, 0x00});
    if (!elem_payload.empty()) {
      AppendWasmSection(&mod, wasm::kSectionElement, elem_payload);
    }
    std::vector<uint8_t> code_sec;
    std::vector<uint8_t> entry;
    wasm::EncodeCodeEntry({}, body_ops, &entry);
    wasm::EncodeU32Leb(1, &code_sec);
    code_sec.insert(code_sec.end(), entry.begin(), entry.end());
    AppendWasmSection(&mod, wasm::kSectionCode, code_sec);
    return mod;
  };

  // Case A: single-result indexed-ref block type `(result (ref null 1))`.
  std::vector<uint8_t> bt_body;
  wasm::AppendOp(wasm::kOpBlock, &bt_body);
  wasm::BlockTypeImmediate bt_imm;
  bt_imm.is_sig_index = false;
  bt_imm.single_type = ValueType::IndexedRef(1, true);
  wasm::EncodeBlockTypeImmediate(bt_imm, &bt_body);
  wasm::AppendOp(wasm::kOpUnreachable, &bt_body);
  wasm::AppendEnd(&bt_body);
  wasm::AppendOp(wasm::kOpDrop, &bt_body);
  wasm::AppendEnd(&bt_body);
  const std::vector<uint8_t> mod_bt =
      build_with_body_and_elem(bt_body, {}, false);
  auto a_bt = wasm::AnalyzeModule(mod_bt, &err);
  const uint32_t keep_bt =
      a_bt != nullptr ? wasm::MinKeptTypeRecGroups(mod_bt, *a_bt) : 0;
  std::vector<uint8_t> trunc_bt;
  const bool bt_trunc_ok =
      keep_bt == 2 &&
      wasm::TruncateTypeRecGroups(mod_bt, *a_bt, keep_bt, &trunc_bt, &err) &&
      wasm::AnalyzeModule(trunc_bt, &err) != nullptr;

  // Case B: element item init expression referencing `(struct.new_default 1)`.
  std::vector<uint8_t> elem_pl;
  wasm::EncodeU32Leb(1, &elem_pl);
  elem_pl.push_back(0x05);  // passive segment with expression items
  wasm::EncodeValueType(ValueType::AbstractRef(ValueTypeKind::kAnyRef, true),
                        &elem_pl);
  wasm::EncodeU32Leb(1, &elem_pl);
  wasm::AppendOp(wasm::kOpStructNewDefault, &elem_pl);
  wasm::EncodeU32Leb(1, &elem_pl);
  wasm::AppendEnd(&elem_pl);
  const std::array<uint8_t, 1> nop_body = {0x0b};
  const std::vector<uint8_t> mod_elem =
      build_with_body_and_elem(nop_body, elem_pl, false);
  auto a_elem = wasm::AnalyzeModule(mod_elem, &err);
  const uint32_t keep_elem =
      a_elem != nullptr ? wasm::MinKeptTypeRecGroups(mod_elem, *a_elem) : 0;
  std::vector<uint8_t> trunc_elem;
  const bool elem_trunc_ok =
      keep_elem == 2 &&
      wasm::TruncateTypeRecGroups(mod_elem, *a_elem, keep_elem, &trunc_elem,
                                  &err) &&
      wasm::AnalyzeModule(trunc_elem, &err) != nullptr;

  // Case C: unreachable gap referencing type 1 via `struct.new_default 1`.
  std::vector<uint8_t> gap_body;
  wasm::AppendOp(wasm::kOpUnreachable, &gap_body);
  wasm::AppendOp(wasm::kOpStructNewDefault, &gap_body);
  wasm::EncodeU32Leb(1, &gap_body);
  wasm::AppendOp(wasm::kOpDrop, &gap_body);
  wasm::AppendEnd(&gap_body);
  const std::vector<uint8_t> mod_gap =
      build_with_body_and_elem(gap_body, {}, false);
  auto a_gap = wasm::AnalyzeModule(mod_gap, &err);
  const uint32_t keep_gap =
      a_gap != nullptr ? wasm::MinKeptTypeRecGroups(mod_gap, *a_gap) : 0;
  std::vector<uint8_t> trunc_gap;
  const bool gap_trunc_ok = keep_gap == 2 &&
                            wasm::TruncateTypeRecGroups(
                                mod_gap, *a_gap, keep_gap, &trunc_gap, &err) &&
                            wasm::AnalyzeModule(trunc_gap, &err) != nullptr;

  // Case D: corrupted global section falls back to `total_groups`.
  bool bad_sec_fallback = false;
  std::vector<uint8_t> good_glob_mod = BuildWasmModuleHeader();
  AppendWasmSection(&good_glob_mod, wasm::kSectionType, make_type_sec(false));
  AppendWasmSection(&good_glob_mod, wasm::kSectionFunction, {0x01, 0x00});
  AppendWasmSection(&good_glob_mod, wasm::kSectionGlobal,
                    {0x01, 0x7f, 0x00, 0x41, 0x00, 0x0b});
  AppendWasmSection(&good_glob_mod, wasm::kSectionCode,
                    {0x01, 0x02, 0x00, 0x0b});
  auto a_good_glob = wasm::AnalyzeModule(good_glob_mod, &err);
  if (a_good_glob != nullptr) {
    std::vector<uint8_t> corrupt_glob_mod = good_glob_mod;
    for (const wasm::SectionInfo& s : a_good_glob->sections) {
      if (s.id == wasm::kSectionGlobal && s.payload_size >= 3) {
        // Corrupt the global mutability/shared flag byte to force parse
        // failure.
        corrupt_glob_mod[s.payload_offset + 2] = 0x7f;
      }
    }
    bad_sec_fallback =
        wasm::MinKeptTypeRecGroups(corrupt_glob_mod, *a_good_glob) ==
        static_cast<uint32_t>(a_good_glob->rec_groups.size());
  }

  // Case E: `ref.cast_nop`, GC atomic `struct.atomic.get`, and WasmFX
  // `cont.new` keep referenced types. Build with `ref.cast` (`0xfb 0x16`) in
  // the unreachable gap first so `AnalyzeModule` runs with default flags.
  // Then scan the gap for `kOpRefCast`, patch its wire byte to `0x4c`, and
  // check both unreachable-gap and instruction-record paths for
  // `kOpRefCastNop`.
  std::vector<uint8_t> rcn_body;
  wasm::AppendOp(wasm::kOpUnreachable, &rcn_body);
  const std::vector<uint8_t> rcn_op = wasm::EncodeOpcode(wasm::kOpRefCast);
  rcn_body.insert(rcn_body.end(), rcn_op.begin(), rcn_op.end());
  wasm::EncodeHeapType(ValueType::IndexedRef(1, false), &rcn_body);
  wasm::AppendOp(wasm::kOpDrop, &rcn_body);
  wasm::AppendEnd(&rcn_body);
  std::vector<uint8_t> mod_rcn = build_with_body_and_elem(rcn_body, {}, false);
  auto a_rcn = wasm::AnalyzeModule(mod_rcn, &err);
  bool patched_rcn = false;
  uint32_t keep_rcn_gap = 0;
  uint32_t keep_rcn_inst = 0;
  if (a_rcn != nullptr && !a_rcn->functions.empty()) {
    wasm::ModuleAnalysis rcn_analysis;
    rcn_analysis.sections = a_rcn->sections;
    rcn_analysis.types = a_rcn->types;
    rcn_analysis.rec_groups = a_rcn->rec_groups;
    rcn_analysis.function_sig_indices = a_rcn->function_sig_indices;
    rcn_analysis.functions = a_rcn->functions;
    std::vector<wasm::RawInstructionRef> gap_raw;
    wasm::InstructionRecord rcn_inst;
    for (const wasm::UnreachableGap& gap :
         rcn_analysis.functions[0].unreachable_gaps) {
      if (wasm::ScanRawInstructions(mod_rcn, gap.offset, gap.size, &gap_raw)) {
        for (const wasm::RawInstructionRef& raw : gap_raw) {
          if (raw.opcode == wasm::kOpRefCast &&
              static_cast<size_t>(raw.offset) + 1 < mod_rcn.size() &&
              mod_rcn[raw.offset] == 0xfbu &&
              mod_rcn[raw.offset + 1] == 0x16u) {
            mod_rcn[raw.offset + 1] = 0x4cu;
            patched_rcn = true;
            rcn_inst.opcode = wasm::kOpRefCastNop;
            rcn_inst.offset = raw.offset;
            rcn_inst.length = raw.length;
            break;
          }
        }
      }
      if (patched_rcn) {
        break;
      }
    }
    keep_rcn_gap = wasm::MinKeptTypeRecGroups(mod_rcn, rcn_analysis);
    if (patched_rcn) {
      rcn_analysis.functions[0].unreachable_gaps.clear();
      rcn_analysis.functions[0].instructions.push_back(rcn_inst);
      keep_rcn_inst = wasm::MinKeptTypeRecGroups(mod_rcn, rcn_analysis);
    }
  }

  std::vector<uint8_t> fx_body;
  wasm::AppendOp(wasm::kOpUnreachable, &fx_body);
  wasm::AppendOp(wasm::kOpContNew, &fx_body);
  wasm::EncodeU32Leb(2, &fx_body);
  wasm::AppendOp(wasm::kOpDrop, &fx_body);
  wasm::AppendEnd(&fx_body);
  const std::vector<uint8_t> mod_fx =
      build_with_body_and_elem(fx_body, {}, true);
  auto a_fx = wasm::AnalyzeModule(mod_fx, &err);
  const uint32_t keep_fx =
      a_fx != nullptr ? wasm::MinKeptTypeRecGroups(mod_fx, *a_fx) : 0;

  // Shared struct (type 1) + trailing unused type (type 2) for
  // `struct.atomic.get`.
  std::vector<uint8_t> mod_gc_at = BuildWasmModuleHeader();
  std::vector<uint8_t> gc_at_types;
  wasm::EncodeU32Leb(3, &gc_at_types);
  wasm::EncodeFuncTypeBody({}, {}, &gc_at_types);
  gc_at_types.push_back(wasm::kTypeCodeShared);
  const std::array<wasm::StructFieldInfo, 1> gc_at_sf = {
      wasm::StructFieldInfo{ValueType::I32(), true}};
  wasm::EncodeStructTypeBody(gc_at_sf, &gc_at_types);
  wasm::EncodeFuncTypeBody({}, {}, &gc_at_types);
  AppendWasmSection(&mod_gc_at, wasm::kSectionType, gc_at_types);
  AppendWasmSection(&mod_gc_at, wasm::kSectionFunction, {0x01, 0x00});
  std::vector<uint8_t> gc_at_body;
  wasm::AppendOp(wasm::kOpUnreachable, &gc_at_body);
  const std::vector<uint8_t> gat_op =
      wasm::EncodeOpcode(wasm::kOpStructAtomicGet);
  gc_at_body.insert(gc_at_body.end(), gat_op.begin(), gat_op.end());
  gc_at_body.push_back(0x00);  // memory order
  wasm::EncodeU32Leb(1, &gc_at_body);
  wasm::EncodeU32Leb(0, &gc_at_body);
  wasm::AppendOp(wasm::kOpDrop, &gc_at_body);
  wasm::AppendEnd(&gc_at_body);
  std::vector<uint8_t> gc_at_code;
  wasm::EncodeU32Leb(1, &gc_at_code);
  wasm::EncodeCodeEntry({}, gc_at_body, &gc_at_code);
  AppendWasmSection(&mod_gc_at, wasm::kSectionCode, gc_at_code);
  auto a_gc_at = wasm::AnalyzeModule(mod_gc_at, &err);
  const uint32_t keep_gc_at =
      a_gc_at != nullptr ? wasm::MinKeptTypeRecGroups(mod_gc_at, *a_gc_at) : 0;

  checker->Check(
      "wasm wire: MinKeptTypeRecGroups handles block, elem, gap, fallback",
      a_bt != nullptr && bt_trunc_ok && a_elem != nullptr && elem_trunc_ok &&
          a_gap != nullptr && gap_trunc_ok && bad_sec_fallback &&
          a_rcn != nullptr && patched_rcn && keep_rcn_gap == 2 &&
          keep_rcn_inst == 2 && a_fx != nullptr && keep_fx == 3 &&
          a_gc_at != nullptr && keep_gc_at == 2,
      StringPrintf(
          "bt=%u/%d elem=%u/%d gap=%u/%d fb=%d rcn=%d/%u/%u fx=%u gcat=%u",
          keep_bt, bt_trunc_ok, keep_elem, elem_trunc_ok, keep_gap,
          gap_trunc_ok, bad_sec_fallback, patched_rcn, keep_rcn_gap,
          keep_rcn_inst, keep_fx, keep_gc_at));
}

void CheckMinKeptGlobalsAndFunctionsCases(Checker* checker) {
  std::string err;

  // Globals referenced by active Data offset (`g0`), active Element offset
  // (`g1`), and unused trailing `g2`.
  std::vector<uint8_t> gmod = BuildWasmModuleHeader();
  AppendWasmSection(&gmod, wasm::kSectionType, {0x01, 0x60, 0x00, 0x00});
  AppendWasmSection(&gmod, wasm::kSectionFunction, {0x01, 0x00});
  AppendWasmSection(&gmod, wasm::kSectionTable, {0x01, 0x70, 0x00, 0x04});
  AppendWasmSection(&gmod, wasm::kSectionMemory, {0x01, 0x00, 0x01});
  std::vector<uint8_t> gsec;
  wasm::EncodeU32Leb(3, &gsec);
  for (int i = 0; i < 3; ++i) {
    gsec.push_back(0x7f);  // i32 immutable
    gsec.push_back(0x00);
    wasm::AppendI32Const(i, &gsec);
    wasm::AppendEnd(&gsec);
  }
  AppendWasmSection(&gmod, wasm::kSectionGlobal, gsec);
  // Export only func 0 so globals are kept only via segment offsets.
  AppendWasmSection(&gmod, wasm::kSectionExport,
                    {0x01, 0x02, 'f', '0', 0x00, 0x00});
  // Active elem segment on table 0 with offset `(global.get 1)` and 0 elems.
  std::vector<uint8_t> esec;
  wasm::EncodeU32Leb(1, &esec);
  esec.push_back(0x00);  // active table 0, func indices
  wasm::AppendOp(wasm::kOpGlobalGet, &esec);
  wasm::EncodeU32Leb(1, &esec);
  wasm::AppendEnd(&esec);
  wasm::EncodeU32Leb(0, &esec);
  AppendWasmSection(&gmod, wasm::kSectionElement, esec);
  AppendWasmSection(&gmod, wasm::kSectionDataCount, {0x01});
  AppendWasmSection(&gmod, wasm::kSectionCode, {0x01, 0x02, 0x00, 0x0b});
  // Active data segment on mem 0 with offset `(global.get 0)`.
  std::vector<uint8_t> dsec;
  wasm::EncodeU32Leb(1, &dsec);
  dsec.push_back(0x00);
  wasm::AppendOp(wasm::kOpGlobalGet, &dsec);
  wasm::EncodeU32Leb(0, &dsec);
  wasm::AppendEnd(&dsec);
  wasm::EncodeU32Leb(1, &dsec);
  dsec.push_back('a');
  AppendWasmSection(&gmod, wasm::kSectionData, dsec);

  auto ga = wasm::AnalyzeModule(gmod, &err);
  const uint32_t keep_g =
      ga != nullptr ? wasm::MinKeptDefinedGlobals(gmod, *ga) : 0;
  std::vector<uint8_t> gtrunc;
  const bool g_trunc_ok =
      keep_g == 2 &&
      wasm::TruncateDefinedGlobals(gmod, *ga, keep_g, &gtrunc, &err) &&
      wasm::AnalyzeModule(gtrunc, &err) != nullptr;

  // Functions: `f0` exported, `f1` middle filler, `f2` called only inside
  // `f0`'s unreachable gap, `f3` trailing unused.
  std::vector<uint8_t> fmod = BuildWasmModuleHeader();
  AppendWasmSection(&fmod, wasm::kSectionType, {0x01, 0x60, 0x00, 0x00});
  AppendWasmSection(&fmod, wasm::kSectionFunction,
                    {0x04, 0x00, 0x00, 0x00, 0x00});
  AppendWasmSection(&fmod, wasm::kSectionExport,
                    {0x01, 0x02, 'f', '0', 0x00, 0x00});
  std::vector<uint8_t> fcode;
  wasm::EncodeU32Leb(4, &fcode);
  std::vector<uint8_t> f0_ops;
  wasm::AppendOp(wasm::kOpUnreachable, &f0_ops);
  wasm::AppendOp(wasm::kOpCall, &f0_ops);
  wasm::EncodeU32Leb(2, &f0_ops);
  wasm::AppendEnd(&f0_ops);
  wasm::EncodeCodeEntry({}, f0_ops, &fcode);
  const std::array<uint8_t, 1> ret_only = {0x0b};
  for (int i = 1; i < 4; ++i) {
    wasm::EncodeCodeEntry({}, ret_only, &fcode);
  }
  AppendWasmSection(&fmod, wasm::kSectionCode, fcode);
  auto fa = wasm::AnalyzeModule(fmod, &err);
  const uint32_t keep_f =
      fa != nullptr ? wasm::MinKeptDefinedFunctions(fmod, *fa) : 0;
  std::vector<uint8_t> ftrunc;
  const bool f_trunc_ok =
      keep_f == 3 &&
      wasm::TruncateDefinedFunctions(fmod, *fa, keep_f, &ftrunc, &err) &&
      wasm::AnalyzeModule(ftrunc, &err) != nullptr;

  checker->Check(
      "wasm wire: MinKeptDefinedGlobals/Functions keep segment and gap refs",
      ga != nullptr && g_trunc_ok && fa != nullptr && f_trunc_ok,
      StringPrintf("keep_g=%u/%d keep_f=%u/%d (%s)", keep_g, g_trunc_ok, keep_f,
                   f_trunc_ok, err.c_str()));
}

void CheckOpcodeFlagsAndSafety(Checker* checker) {
  // Check V8 flag strings contain no nonexistent `--experimental-wasm-*` names.
  bool bad_flag = false;
  bool saw_fp16 = false;
  bool saw_shared = false;
  bool saw_wasmfx = false;
  auto check_str = [&](std::string_view text) {
    if (text.find("--experimental-wasm-fp16") != std::string_view::npos ||
        text.find("--experimental-wasm-shared") != std::string_view::npos ||
        text.find("--experimental-wasm-wasmfx") != std::string_view::npos) {
      bad_flag = true;
    }
    if (text.find("--wasm-fp16") != std::string_view::npos) {
      saw_fp16 = true;
    }
    if (text.find("--wasm-shared") != std::string_view::npos) {
      saw_shared = true;
    }
    if (text.find("--wasm-wasmfx") != std::string_view::npos) {
      saw_wasmfx = true;
    }
  };
  for (const wasm::OpcodeInfo& info : wasm::AllV8Opcodes()) {
    check_str(info.flag);
  }
  for (const wasm::ExcludedSynthOpcode& ex : wasm::AllExcludedSynthOpcodes()) {
    check_str(ex.reason);
  }
  checker->Check("wasm wire: opcode tables use real V8 Wasm flag names",
                 !bad_flag && saw_fp16 && saw_shared && saw_wasmfx, "");

  // Check `OpcodeHasNoImmediates` and `FixedOpcodeSignature` bounds.
  const bool zero_imm_ok = wasm::OpcodeHasNoImmediates(wasm::kOpUnreachable) &&
                           wasm::OpcodeHasNoImmediates(wasm::kOpNop) &&
                           wasm::OpcodeHasNoImmediates(wasm::kOpI32Add) &&
                           wasm::OpcodeHasNoImmediates(wasm::kOpDrop) &&
                           wasm::OpcodeHasNoImmediates(0xfd100u) &&
                           !wasm::OpcodeHasNoImmediates(wasm::kOpI32Const) &&
                           !wasm::OpcodeHasNoImmediates(wasm::kOpBlock) &&
                           !wasm::OpcodeHasNoImmediates(wasm::kOpCall) &&
                           !wasm::OpcodeHasNoImmediates(wasm::kOpBrOnCast) &&
                           !wasm::OpcodeHasNoImmediates(0x06u) &&
                           !wasm::OpcodeHasNoImmediates(0x17u) &&
                           !wasm::OpcodeHasNoImmediates(0xc5u) &&
                           !wasm::OpcodeHasNoImmediates(0xfbffu) &&
                           !wasm::OpcodeHasNoImmediates(0xfcffu) &&
                           !wasm::OpcodeHasNoImmediates(0xfd200u) &&
                           !wasm::OpcodeHasNoImmediates(0xfeffu) &&
                           !wasm::OpcodeHasNoImmediates(0x141000u);
  checker->Check("wasm wire: OpcodeHasNoImmediates handles valid and bad ops",
                 zero_imm_ok, "");

  std::vector<ValueType> params;
  std::vector<ValueType> results;
  const bool valid_sig =
      wasm::FixedOpcodeSignature(wasm::kOpI32Add, &params, &results) &&
      params.size() == 2 && results.size() == 1 &&
      wasm::FixedOpcodeParamCount(wasm::kOpI32Add) == 2;
  const bool oob_safe =
      !wasm::FixedOpcodeSignature(0x100000u, &params, &results) &&
      !wasm::FixedOpcodeSignature(0x100045u, &params, &results) &&
      !wasm::FixedOpcodeSignature(0x10fc00u, &params, &results) &&
      !wasm::FixedOpcodeSignature(0x10fd00u, &params, &results) &&
      !wasm::FixedOpcodeSignature(0x10fd100u, &params, &results) &&
      !wasm::FixedOpcodeSignature(0xffffffffu, &params, &results) &&
      wasm::FixedOpcodeParamCount(0x100000u) == -1 &&
      wasm::FixedOpcodeParamCount(0x100045u) == -1;
  checker->Check(
      "wasm wire: FixedOpcodeSignature rejects out-of-range uint32 opcodes",
      valid_sig && oob_safe, "");

  // Check `BrOnCastInstruction` encodes wire flags strictly from
  // `src_type.nullable` and `target_type.nullable` and round-trips cleanly.
  bool boc_ok = true;
  for (bool src_null : {false, true}) {
    for (bool dst_null : {false, true}) {
      wasm::BrOnCastInstruction boc;
      boc.opcode = wasm::kOpBrOnCast;
      boc.label_depth = 2;
      boc.src_type = ValueType::IndexedRef(3, src_null);
      boc.target_type = ValueType::IndexedRef(5, dst_null);
      std::vector<uint8_t> enc;
      wasm::BrOnCastInstruction dec;
      if (!wasm::EncodeBrOnCastInstruction(boc, &enc) || enc.size() < 3 ||
          enc[2] != ((src_null ? 1u : 0u) | (dst_null ? 2u : 0u)) ||
          !wasm::DecodeBrOnCastInstruction(wasm::kOpBrOnCast, enc, &dec) ||
          dec.label_depth != 2 || dec.src_type != boc.src_type ||
          dec.target_type != boc.target_type) {
        boc_ok = false;
      }
    }
  }
  checker->Check(
      "wasm wire: BrOnCastInstruction derives flags from type nullability",
      boc_ok, "");
}

}  // namespace

void RunWasmWireChecks(Checker* checker) {
  CheckLebAndBuilderRollback(checker);
  CheckBoundedParsersAndValues(checker);
  CheckMinKeptTypeRecGroupsCases(checker);
  CheckMinKeptGlobalsAndFunctionsCases(checker);
  CheckOpcodeFlagsAndSafety(checker);
}

}  // namespace redline
