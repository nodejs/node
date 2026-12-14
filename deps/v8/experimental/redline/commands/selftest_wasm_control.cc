// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/commands/selftest_wasm_control.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <unordered_set>
#include <vector>

#include "experimental/redline/base/log.h"
#include "experimental/redline/base/v8_runtime.h"
#include "experimental/redline/commands/selftest_wasm_helpers.h"
#include "experimental/redline/core/environment.h"
#include "experimental/redline/core/program.h"
#include "experimental/redline/core/random.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/engine/config.h"
#include "experimental/redline/exec/runner.h"
#include "experimental/redline/fast/ast.h"
#include "experimental/redline/generators/generator.h"
#include "experimental/redline/generators/wasm_module.h"
#include "experimental/redline/mutators/mutator.h"
#include "experimental/redline/mutators/wasm_insert.h"
#include "experimental/redline/wasm/body_edit.h"
#include "experimental/redline/wasm/opcodes.h"
#include "experimental/redline/wasm/synth.h"
#include "experimental/redline/wasm/synth_internal.h"
#include "experimental/redline/wasm/typing.h"
#include "experimental/redline/wasm/v8_random_module.h"
#include "experimental/redline/wasm/wire_edit.h"

namespace redline {

namespace {

std::vector<uint32_t> RequiredControlOpcodes() {
  return {
      wasm::kOpBlock,
      wasm::kOpIf,
      wasm::kOpElse,
      wasm::kOpLoop,
      wasm::kOpBr,
      wasm::kOpBrIf,
      wasm::kOpBrTable,
      wasm::kOpReturn,
      wasm::kOpSelect,
      wasm::kOpSelectWithType,
      wasm::kOpBrOnNull,
      wasm::kOpBrOnNonNull,
      wasm::kOpBrOnCast,
      wasm::kOpBrOnCastFail,
      wasm::kOpCall,
      wasm::kOpCallRef,
      wasm::kOpCallIndirect,
      wasm::kOpReturnCall,
      wasm::kOpReturnCallRef,
      wasm::kOpReturnCallIndirect,
      wasm::kOpThrow,
      wasm::kOpTryTable,
  };
}

// Scans a valid sequence for `try_table` instructions and marks which catch
// kinds appear. Uses V8's `AnalyzeModule` records on the edited module so
// immediate parsing stays exact.
void RecordTryTableCatchKinds(const std::vector<uint8_t>& module_bytes,
                              const wasm::ModuleAnalysis& analysis,
                              std::array<bool, 4>* seen_catch_kinds) {
  for (const wasm::FunctionAnalysis& fn : analysis.functions) {
    for (const wasm::InstructionRecord& inst : fn.instructions) {
      if (inst.opcode != wasm::kOpTryTable || inst.length < 3) {
        continue;
      }
      const std::span<const uint8_t> bytes(module_bytes.data() + inst.offset,
                                           inst.length);
      size_t pos = 1;  // skip `0x1f`
      int64_t bt = 0;
      if (!wasm::DecodeI64Leb(bytes, &pos, &bt)) {
        continue;
      }
      uint32_t count = 0;
      if (!wasm::DecodeU32Leb(bytes, &pos, &count)) {
        continue;
      }
      for (uint32_t c = 0; c < count && pos < bytes.size(); ++c) {
        const uint8_t kind = bytes[pos++];
        if (kind < 4) {
          (*seen_catch_kinds)[kind] = true;
        }
        if (kind == wasm::kCatchKindCatch || kind == wasm::kCatchKindCatchRef) {
          uint32_t tag = 0;
          if (!wasm::DecodeU32Leb(bytes, &pos, &tag)) {
            break;
          }
        }
        uint32_t label = 0;
        if (!wasm::DecodeU32Leb(bytes, &pos, &label)) {
          break;
        }
      }
    }
  }
}

// Builds a hand-crafted module covering control flow, multi-value types, GC
// subtyping, function tables, declared function refs and exception tags.
// Types:
//   type 0: sub () (struct (mut i32))
//   type 1: sub final (0) (struct (mut i32) (mut i64))
//   type 2: func () -> ()
//   type 3: func (i32) -> ()
//   type 4: func (i32) -> (i32)
//   type 5: func () -> (i32, i32)
//   type 6: func (i32, (ref null 4), (ref null 0), anyref) -> (i32)
//   type 7: func () -> ((ref null 0))
//   type 8: func () -> (i32, exnref)
// Functions:
//   func #0: type 2  () -> ().
//   func #1: type 4  (i32) -> (i32).
//   func #2: type 5  () -> (i32, i32).
//   func #3: type 6  (i32, (ref null 4), (ref null 0), anyref) -> (i32).
// Table #0: funcref, min 4, active elem segment at slot 0 with [0, 1, 2].
// Tags: tag #0 (type 2: void), tag #1 (type 3: i32).
std::vector<uint8_t> BuildControlTestModule() {
  std::vector<uint8_t> mod = BuildWasmModuleHeader();

  AppendWasmSection(
      &mod, 1,
      {
          0x01,  // 1 rec group
          0x4e,  // rec
          0x09,  // 9 types
          // type 0: sub () (struct (mut i32))
          0x50,
          0x00,
          0x5f,
          0x01,
          0x7f,
          0x01,
          // type 1: sub final (0) (struct (mut i32) (mut i64))
          0x4f,
          0x01,
          0x00,
          0x5f,
          0x02,
          0x7f,
          0x01,
          0x7e,
          0x01,
          // type 2: func () -> ()
          0x60,
          0x00,
          0x00,
          // type 3: func (i32) -> ()
          0x60,
          0x01,
          0x7f,
          0x00,
          // type 4: func (i32) -> (i32)
          0x60,
          0x01,
          0x7f,
          0x01,
          0x7f,
          // type 5: func () -> (i32, i32)
          0x60,
          0x00,
          0x02,
          0x7f,
          0x7f,
          // type 6: func (i32, (ref null 4), (ref null 0), anyref) -> (i32)
          0x60,
          0x04,
          0x7f,
          0x63,
          0x04,
          0x63,
          0x00,
          0x6e,
          0x01,
          0x7f,
          // type 7: func () -> ((ref null 0))
          0x60,
          0x00,
          0x01,
          0x63,
          0x00,
          // type 8: func () -> (i32, exnref)
          0x60,
          0x00,
          0x02,
          0x7f,
          0x69,
      });

  // Function section: funcs 0..3 -> types 2, 4, 5, 6.
  AppendWasmSection(&mod, 3, {0x04, 0x02, 0x04, 0x05, 0x06});

  // Table section: 1 funcref table with min size 4.
  AppendWasmSection(&mod, 4, {0x01, 0x70, 0x00, 0x04});

  // Tag section (id 13): tag 0 (type 2), tag 1 (type 3).
  AppendWasmSection(&mod, 13, {0x02, 0x00, 0x02, 0x00, 0x03});

  // Element section: 1 active segment on table 0, offset i32.const 0,
  // function indices [0, 1, 2].
  AppendWasmSection(&mod, 9,
                    {0x01, 0x00, 0x41, 0x00, 0x0b, 0x03, 0x00, 0x01, 0x02});

  // Code section.
  std::vector<uint8_t> code_sec = {0x04};
  // func #0: nop, end.
  AppendWasmCodeBody(&code_sec, {0x00, 0x01, 0x0b});
  // func #1: local.get 0, end.
  AppendWasmCodeBody(&code_sec, {0x00, 0x20, 0x00, 0x0b});
  // func #2: i32.const 1, i32.const 2, end.
  AppendWasmCodeBody(&code_sec, {0x00, 0x41, 0x01, 0x41, 0x02, 0x0b});
  // func #3: 1 i32 local (#4), then nop, i32.const 1, i32.const 2, i32.add,
  // local.set 4, local.get 0, local.get 4, i32.add, end.
  AppendWasmCodeBody(
      &code_sec, {0x01, 0x01, 0x7f, 0x01, 0x41, 0x01, 0x41, 0x02, 0x6a, 0x21,
                  0x04, 0x20, 0x00, 0x20, 0x04, 0x6a, 0x0b});
  AppendWasmSection(&mod, 10, code_sec);
  return mod;
}

// Builds a minimal module that uses legacy `try`/`catch_all`/`end`.
std::vector<uint8_t> BuildLegacyEhModule() {
  std::vector<uint8_t> mod = BuildWasmModuleHeader();
  AppendWasmSection(&mod, 1, {0x01, 0x60, 0x00, 0x00});
  AppendWasmSection(&mod, 3, {0x01, 0x00});
  AppendWasmSection(&mod, 13, {0x01, 0x00, 0x00});
  // func #0: try (void) nop catch_all nop end end
  AppendWasmSection(
      &mod, 10, {0x01, 0x08, 0x00, 0x06, 0x40, 0x01, 0x19, 0x01, 0x0b, 0x0b});
  return mod;
}

void CheckMetadataBlockTypesAndExtraLocals(Checker* checker) {
  const std::vector<uint8_t> mod = BuildControlTestModule();
  std::string err;
  auto a = wasm::AnalyzeModule(mod, &err);
  if (!checker->Check("wasm control: hand-crafted control module analyzes",
                      a != nullptr && a->functions.size() == 4, err)) {
    return;
  }

  const bool table_ok =
      a->tables.size() == 1 && a->tables[0].initial_size == 4 &&
      !a->tables[0].is_table64 && !a->tables[0].is_shared &&
      a->tables[0].element_type ==
          wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kFuncRef, true) &&
      a->tables[0].known_func_slots.size() == 3 &&
      a->tables[0].known_func_slots[0].slot == 0 &&
      a->tables[0].known_func_slots[0].func_index == 0 &&
      a->tables[0].known_func_slots[1].slot == 1 &&
      a->tables[0].known_func_slots[1].func_index == 1 &&
      a->tables[0].known_func_slots[2].slot == 2 &&
      a->tables[0].known_func_slots[2].func_index == 2;

  const bool tag_ok = a->tags.size() == 2 && a->tags[0].params.empty() &&
                      a->tags[0].results.empty() &&
                      a->tags[1].params.size() == 1 &&
                      a->tags[1].params[0] == wasm::ValueType::I32() &&
                      a->tags[1].results.empty() && !a->has_legacy_eh;

  // Legacy EH detection prevents the synthesizer from emitting `try_table`.
  const std::vector<uint8_t> legacy_mod = BuildLegacyEhModule();
  auto legacy_a = wasm::AnalyzeModule(legacy_mod, &err);
  bool legacy_ok = legacy_a != nullptr && legacy_a->has_legacy_eh &&
                   legacy_a->functions.size() == 1;
  if (legacy_ok) {
    const std::vector<double>& numbers = Environment::Default().numbers();
    const std::vector<uint8_t> nop_span = {static_cast<uint8_t>(wasm::kOpNop)};
    const wasm::ValueType i32_t = wasm::ValueType::I32();
    Random legacy_rng(88);
    int void_ok = 0;
    int wrap_ok_cnt = 0;
    int val_ok = 0;
    for (int i = 0; i < 40 && legacy_ok; ++i) {
      std::vector<uint8_t> seq;
      std::vector<uint32_t> ops;
      wasm::SynthContext sctx{*legacy_a, legacy_a->functions[0], legacy_rng,
                              numbers, &ops};
      if (wasm::EmitVoidSequence(sctx, /*depth=*/2, &seq) && !seq.empty()) {
        void_ok++;
      }
      if (std::ranges::find(ops, wasm::kOpTryTable) != ops.end()) {
        legacy_ok = false;
      }
      seq.clear();
      ops.clear();
      if (wasm::EmitValue(sctx, i32_t, /*depth=*/2, &seq) && !seq.empty()) {
        val_ok++;
      }
      if (std::ranges::find(ops, wasm::kOpTryTable) != ops.end()) {
        legacy_ok = false;
      }
      seq.clear();
      ops.clear();
      if (wasm::EmitWrapSpan(sctx, nop_span, {}, {}, false, /*depth=*/2,
                             &seq) &&
          !seq.empty()) {
        wrap_ok_cnt++;
      }
      if (std::ranges::find(ops, wasm::kOpTryTable) != ops.end()) {
        legacy_ok = false;
      }
    }
    legacy_ok = legacy_ok && void_ok > 0 && val_ok > 0 && wrap_ok_cnt > 0;
  }

  // `EncodeModuleBlockType` emits single-byte encodings and type indices.
  std::vector<uint8_t> bt_void;
  std::vector<uint8_t> bt_mv;
  std::vector<uint8_t> bt_ref;
  std::vector<uint8_t> bt_param;
  const std::array<wasm::ValueType, 2> mv_res = {wasm::ValueType::I32(),
                                                 wasm::ValueType::I32()};
  const wasm::ValueType ref0_null = wasm::ValueType::IndexedRef(0, true);
  const wasm::ValueType i32 = wasm::ValueType::I32();
  const bool bt_ok =
      wasm::EncodeModuleBlockType(*a, {}, {}, &bt_void) &&
      bt_void == std::vector<uint8_t>{0x40} &&
      wasm::EncodeModuleBlockType(*a, {}, mv_res, &bt_mv) &&
      bt_mv == std::vector<uint8_t>{0x05} &&
      wasm::EncodeModuleBlockType(*a, {}, std::span(&ref0_null, 1), &bt_ref) &&
      bt_ref == std::vector<uint8_t>{0x07} &&
      wasm::EncodeModuleBlockType(*a, std::span(&i32, 1), std::span(&i32, 1),
                                  &bt_param) &&
      bt_param == std::vector<uint8_t>{0x04};

  // Extra `i32` local rewriting works on func #0 (0 locals, earliest function)
  // and func #3, keeping later function bodies and trailing custom sections
  // identical. Also check 127 -> 128 LEB128 local group count growth.
  std::vector<uint8_t> mod_with_tail = mod;
  const std::vector<uint8_t> tail_payload = {0x04, 't',  'a',  'i', 'l',
                                             0xde, 0xad, 0xbe, 0xef};
  AppendWasmSection(&mod_with_tail, 0, tail_payload);
  auto a_tail = wasm::AnalyzeModule(mod_with_tail);
  bool local_ok = a_tail != nullptr && a_tail->functions.size() == 4;
  if (local_ok) {
    // 1. Earliest function (#0, 0 existing locals).
    const wasm::FunctionAnalysis& fn0 = a_tail->functions[0];
    const std::vector<uint8_t> use_local0 = {0x41, 0x07, 0x21, 0x00};
    std::shared_ptr<const wasm::ModuleAnalysis> a_cur = a_tail;
    const wasm::BodyEditResult edit0 = wasm::CheckAndApplyBodyEdit(
        mod_with_tail, &a_cur, fn0.index, fn0.instructions[0].offset, 0,
        use_local0, nullptr, 0, /*extra_i32_locals=*/1);
    auto a_after0 =
        edit0.applied() ? wasm::AnalyzeModule(edit0.new_module) : nullptr;
    if (a_after0 == nullptr || a_after0->functions.size() != 4 ||
        a_after0->functions[0].NumLocals() != 1 ||
        a_after0->functions[0].LocalType(0) != wasm::ValueType::I32()) {
      local_ok = false;
    } else {
      for (size_t fi = 1; fi < 4; ++fi) {
        const auto& old_f = a_tail->functions[fi];
        const auto& new_f = a_after0->functions[fi];
        if (old_f.body_size != new_f.body_size ||
            !std::equal(mod_with_tail.begin() +
                            static_cast<ptrdiff_t>(old_f.body_offset),
                        mod_with_tail.begin() +
                            static_cast<ptrdiff_t>(old_f.body_offset) +
                            static_cast<ptrdiff_t>(old_f.body_size),
                        edit0.new_module.begin() +
                            static_cast<ptrdiff_t>(new_f.body_offset))) {
          local_ok = false;
        }
      }
      if (edit0.new_module.size() < tail_payload.size() ||
          !std::equal(tail_payload.begin(), tail_payload.end(),
                      edit0.new_module.end() -
                          static_cast<ptrdiff_t>(tail_payload.size()))) {
        local_ok = false;
      }
    }

    // 2. Last function (#3, existing locals 5 -> 6).
    const wasm::FunctionAnalysis& fn3 = a_tail->functions[3];
    const std::vector<uint8_t> use_local5 = {0x41, 0x03, 0x21, 0x05};
    a_cur = a_tail;
    const wasm::BodyEditResult edit3 = wasm::CheckAndApplyBodyEdit(
        mod_with_tail, &a_cur, fn3.index, fn3.instructions[0].offset, 0,
        use_local5, nullptr, 0, /*extra_i32_locals=*/1);
    auto a_after3 =
        edit3.applied() ? wasm::AnalyzeModule(edit3.new_module) : nullptr;
    if (a_after3 == nullptr || a_after3->functions.size() != 4 ||
        a_after3->functions[3].NumLocals() != fn3.NumLocals() + 1 ||
        a_after3->functions[3].LocalType(fn3.NumLocals()) !=
            wasm::ValueType::I32()) {
      local_ok = false;
    }

    // 3. Function with 127 local groups crossing 127 -> 128 LEB128 boundary.
    std::vector<uint8_t> mod_127 = BuildWasmModuleHeader();
    AppendWasmSection(&mod_127, 1, {0x01, 0x60, 0x00, 0x00});
    AppendWasmSection(&mod_127, 3, {0x02, 0x00, 0x00});
    std::vector<uint8_t> body127;
    body127.push_back(0x7f);  // 127 local groups (1-byte LEB128)
    for (int g = 0; g < 127; ++g) {
      body127.push_back(0x01);
      body127.push_back(0x7f);
    }
    body127.push_back(0x01);  // nop
    body127.push_back(0x0b);  // end
    std::vector<uint8_t> code127 = {0x02};
    AppendWasmCodeBody(&code127, body127);
    code127.insert(code127.end(), {0x03, 0x00, 0x01, 0x0b});
    AppendWasmSection(&mod_127, 10, code127);
    AppendWasmSection(&mod_127, 0, tail_payload);
    auto a_127 = wasm::AnalyzeModule(mod_127);
    if (a_127 == nullptr || a_127->functions.size() != 2) {
      local_ok = false;
    } else {
      std::vector<uint8_t> use127 = {0x41, 0x01, 0x21};
      wasm::EncodeU32Leb(127, &use127);
      auto a_127_cur = a_127;
      const wasm::BodyEditResult edit127 = wasm::CheckAndApplyBodyEdit(
          mod_127, &a_127_cur, 0, a_127->functions[0].instructions[0].offset, 0,
          use127, nullptr, 0, /*extra_i32_locals=*/1);
      auto a_after127 =
          edit127.applied() ? wasm::AnalyzeModule(edit127.new_module) : nullptr;
      if (a_after127 == nullptr || a_after127->functions.size() != 2 ||
          a_after127->functions[0].NumLocals() != 128 ||
          a_after127->functions[1].body_size != a_127->functions[1].body_size ||
          !std::equal(tail_payload.begin(), tail_payload.end(),
                      edit127.new_module.end() -
                          static_cast<ptrdiff_t>(tail_payload.size()))) {
        local_ok = false;
      }
    }
  }

  checker->Check(
      "wasm control: records tables, tags, legacy EH, block types and added "
      "locals",
      table_ok && tag_ok && legacy_ok && bt_ok && local_ok,
      StringPrintf("table=%d tag=%d legacy=%d bt=%d local=%d", table_ok ? 1 : 0,
                   tag_ok ? 1 : 0, legacy_ok ? 1 : 0, bt_ok ? 1 : 0,
                   local_ok ? 1 : 0));
}

void CheckDirectControlSynth(Checker* checker) {
  const std::vector<uint8_t> mod = BuildControlTestModule();
  auto analysis = wasm::AnalyzeModule(mod);
  if (analysis == nullptr || analysis->functions.size() < 4) {
    checker->Check("wasm control: direct synth module analyzes", false);
    return;
  }
  const wasm::FunctionAnalysis& fn = analysis->functions[3];
  const std::vector<double>& numbers = Environment::Default().numbers();

  std::unordered_set<uint32_t> seen_ops;
  std::array<bool, 4> seen_catch_kinds{};
  int checked = 0;
  bool ok = true;
  std::string detail;
  Random rng(707);

  // Check `EmitValue` across numeric and reference types with loop locals on.
  const std::vector<wasm::ValueType> value_types = {
      wasm::ValueType::I32(),
      wasm::ValueType::IndexedRef(0, true),
      wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kAnyRef, true),
      wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kFuncRef, true),
  };
  for (const wasm::ValueType& type : value_types) {
    const int iters = (type == wasm::ValueType::I32()) ? 160 : 50;
    for (int i = 0; i < iters && ok; ++i) {
      std::vector<uint8_t> seq;
      std::vector<uint32_t> ops;
      uint32_t extra_locals = 0;
      wasm::SynthContext sctx{*analysis, fn, rng,          numbers,
                              &ops,      0,  &extra_locals};
      if (!wasm::EmitValue(sctx, type, /*depth=*/2, &seq) || seq.empty()) {
        ok = false;
        detail = "EmitValue failed for " + type.ToString();
        break;
      }
      for (uint32_t op : ops) {
        seen_ops.insert(op);
      }
      // Splice `<seq> drop` at the start of func #3 with `extra_locals`.
      seq.push_back(static_cast<uint8_t>(wasm::kOpDrop));
      std::shared_ptr<const wasm::ModuleAnalysis> a_cur = analysis;
      const wasm::BodyEditResult res = wasm::CheckAndApplyBodyEdit(
          mod, &a_cur, fn.index, fn.instructions[0].offset, 0, seq, nullptr, 0,
          extra_locals);
      if (!res.applied()) {
        ok = false;
        detail = "EmitValue(" + type.ToString() + "): " + res.error;
        break;
      }
      if (std::ranges::find(ops, wasm::kOpTryTable) != ops.end()) {
        auto a_new = wasm::AnalyzeModule(res.new_module);
        if (a_new != nullptr) {
          RecordTryTableCatchKinds(res.new_module, *a_new, &seen_catch_kinds);
        }
      }
      checked++;
    }
  }

  // Check `EmitVoidSequence` with loop locals enabled.
  for (int i = 0; i < 360 && ok; ++i) {
    std::vector<uint8_t> seq;
    std::vector<uint32_t> ops;
    uint32_t extra_locals = 0;
    wasm::SynthContext sctx{*analysis, fn, rng,          numbers,
                            &ops,      0,  &extra_locals};
    if (!wasm::EmitVoidSequence(sctx, /*depth=*/2, &seq) || seq.empty()) {
      ok = false;
      detail = "EmitVoidSequence failed";
      break;
    }
    for (uint32_t op : ops) {
      seen_ops.insert(op);
    }
    std::shared_ptr<const wasm::ModuleAnalysis> a_cur = analysis;
    const wasm::BodyEditResult res = wasm::CheckAndApplyBodyEdit(
        mod, &a_cur, fn.index, fn.instructions[0].offset, 0, seq, nullptr, 0,
        extra_locals);
    if (!res.applied()) {
      ok = false;
      detail = "EmitVoidSequence: " + res.error;
      break;
    }
    if (std::ranges::find(ops, wasm::kOpTryTable) != ops.end()) {
      auto a_new = wasm::AnalyzeModule(res.new_module);
      if (a_new != nullptr) {
        RecordTryTableCatchKinds(res.new_module, *a_new, &seen_catch_kinds);
      }
    }
    checked++;
  }

  // Check that bounded loops are never synthesized when `site_loop_depth > 0`.
  bool nested_loop_blocked = true;
  {
    std::vector<uint8_t> dummy_span = {static_cast<uint8_t>(wasm::kOpNop)};
    const wasm::ValueType i32_t = wasm::ValueType::I32();
    int void_ok = 0;
    int val_ok = 0;
    int wrap_ok_cnt = 0;
    for (int i = 0; i < 60 && nested_loop_blocked; ++i) {
      std::vector<uint8_t> seq;
      std::vector<uint32_t> ops;
      uint32_t extra_locals = 0;
      wasm::SynthContext sctx{*analysis,
                              fn,
                              rng,
                              numbers,
                              &ops,
                              /*site_loop_depth=*/1,
                              &extra_locals};
      if (wasm::EmitVoidSequence(sctx, /*depth=*/2, &seq) && !seq.empty()) {
        void_ok++;
      }
      if (std::ranges::find(ops, wasm::kOpLoop) != ops.end() ||
          extra_locals != 0) {
        nested_loop_blocked = false;
      }
      seq.clear();
      ops.clear();
      extra_locals = 0;
      if (wasm::EmitValue(sctx, i32_t, /*depth=*/2, &seq) && !seq.empty()) {
        val_ok++;
      }
      if (std::ranges::find(ops, wasm::kOpLoop) != ops.end() ||
          extra_locals != 0) {
        nested_loop_blocked = false;
      }
      seq.clear();
      ops.clear();
      extra_locals = 0;
      if (wasm::EmitWrapSpan(sctx, dummy_span, {}, {}, false, /*depth=*/2,
                             &seq) &&
          !seq.empty()) {
        wrap_ok_cnt++;
      }
      if (std::ranges::find(ops, wasm::kOpLoop) != ops.end() ||
          extra_locals != 0) {
        nested_loop_blocked = false;
      }
    }
    nested_loop_blocked =
        nested_loop_blocked && void_ok > 0 && val_ok > 0 && wrap_ok_cnt > 0;
  }

  // Check `EmitWrapSpan` hits all 4 wrappers (`block`, `if`, `loop`,
  // `try_table`) on void and valued spans, plus parameterized `(i32) -> (i32)`.
  bool wrap_ok = true;
  std::unordered_set<uint32_t> wrap_ops;
  {
    // Void span: `nop` (inst 0 in func #3).
    const wasm::InstructionRecord& nop_inst = fn.instructions[0];
    const std::span<const uint8_t> void_span(mod.data() + nop_inst.offset,
                                             nop_inst.length);
    // Valued span: `i32.const 1; i32.const 2; i32.add` (insts 1..3 in func #3).
    const uint32_t val_off = fn.instructions[1].offset;
    const uint32_t val_len =
        (fn.instructions[3].offset + fn.instructions[3].length) - val_off;
    const std::span<const uint8_t> val_span(mod.data() + val_off, val_len);
    const wasm::ValueType i32 = wasm::ValueType::I32();

    for (int i = 0; i < 60 && wrap_ok; ++i) {
      const bool is_void = (i % 2) == 0;
      std::vector<uint8_t> seq;
      std::vector<uint32_t> ops;
      uint32_t extra_locals = 0;
      wasm::SynthContext sctx{*analysis, fn, rng,          numbers,
                              &ops,      0,  &extra_locals};
      const bool built =
          is_void ? wasm::EmitWrapSpan(sctx, void_span, {}, {}, false, 2, &seq)
                  : wasm::EmitWrapSpan(sctx, val_span, {}, std::span(&i32, 1),
                                       false, 2, &seq);
      if (!built || seq.empty()) {
        wrap_ok = false;
        detail = "EmitWrapSpan failed";
        break;
      }
      for (uint32_t op : ops) {
        wrap_ops.insert(op);
      }
      std::shared_ptr<const wasm::ModuleAnalysis> a_cur = analysis;
      const wasm::BodyEditResult res = wasm::CheckAndApplyBodyEdit(
          mod, &a_cur, fn.index, is_void ? nop_inst.offset : val_off,
          is_void ? nop_inst.length : val_len, seq, nullptr, 0, extra_locals);
      if (!res.applied()) {
        wrap_ok = false;
        detail = "EmitWrapSpan invalid: " + res.error;
        break;
      }
    }

    // Parameterized span `(i32) -> (i32)` using type 4 (`local.get 4; i32.add`
    // at insts 6..7 in func #3, with `local.get 0` already on the stack).
    const uint32_t p_off = fn.instructions[6].offset;
    const uint32_t p_len =
        (fn.instructions[7].offset + fn.instructions[7].length) - p_off;
    const std::span<const uint8_t> p_span(mod.data() + p_off, p_len);
    for (int i = 0; i < 12 && wrap_ok; ++i) {
      std::vector<uint8_t> seq;
      std::vector<uint32_t> ops;
      uint32_t extra_locals = 0;
      wasm::SynthContext sctx{*analysis, fn, rng,          numbers,
                              &ops,      0,  &extra_locals};
      if (!wasm::EmitWrapSpan(sctx, p_span, std::span(&i32, 1),
                              std::span(&i32, 1), false, 2, &seq)) {
        wrap_ok = false;
        detail = "parameterized EmitWrapSpan failed";
        break;
      }
      std::shared_ptr<const wasm::ModuleAnalysis> a_cur = analysis;
      const wasm::BodyEditResult res = wasm::CheckAndApplyBodyEdit(
          mod, &a_cur, fn.index, p_off, p_len, seq, nullptr, 0, extra_locals);
      if (!res.applied()) {
        wrap_ok = false;
        detail = "parameterized EmitWrapSpan invalid: " + res.error;
        break;
      }
    }
  }

  const bool all_wrappers = wrap_ops.count(wasm::kOpBlock) > 0 &&
                            wrap_ops.count(wasm::kOpIf) > 0 &&
                            wrap_ops.count(wasm::kOpLoop) > 0 &&
                            wrap_ops.count(wasm::kOpTryTable) > 0;
  const bool all_catches = seen_catch_kinds[0] && seen_catch_kinds[1] &&
                           seen_catch_kinds[2] && seen_catch_kinds[3];
  const std::string missing =
      FormatMissingOpcodes(RequiredControlOpcodes(), seen_ops);

  checker->Check(
      "wasm control: direct synth emits every control, call, ref-branch, "
      "exception and wrap form with 100% valid outputs",
      ok && wrap_ok && nested_loop_blocked && all_wrappers && all_catches &&
          missing.empty(),
      ok && wrap_ok && nested_loop_blocked && all_wrappers && all_catches &&
              missing.empty()
          ? StringPrintf("%d sequences checked, %zu distinct opcodes", checked,
                         seen_ops.size())
          : StringPrintf(
                "detail=%s missing=[%s] catches=[%d,%d,%d,%d] "
                "wrappers=%d nested_blocked=%d",
                detail.c_str(), missing.c_str(), seen_catch_kinds[0] ? 1 : 0,
                seen_catch_kinds[1] ? 1 : 0, seen_catch_kinds[2] ? 1 : 0,
                seen_catch_kinds[3] ? 1 : 0, all_wrappers ? 1 : 0,
                nested_loop_blocked ? 1 : 0));
}

void CheckControlMutateAndSeeds(Checker* checker) {
  std::unique_ptr<MutatorSet> mutators = MutatorSet::CreateDefault();
  std::unique_ptr<GeneratorSet> generators = GeneratorSet::CreateDefault();
  const Environment& env = Environment::Default();
  Mutator* wasm_ins =
      mutators != nullptr ? mutators->Find("WasmInsert") : nullptr;
  if (wasm_ins == nullptr) {
    checker->Check("wasm control: WasmInsert is registered", false);
    return;
  }

  // 1. `WasmInsert` on the hand-crafted control module: 100% valid, all 4
  // kinds fire, loop local addition occurs, and mutations are deterministic.
  {
    const std::vector<uint8_t> mod = BuildControlTestModule();
    auto prog = WrapWasmBytesProgram(mod);
    auto a0 = wasm::AnalyzeModule(mod);
    int accepted = 0;
    int valid_after = 0;
    int wraps = 0;
    int added_local_edits = 0;
    std::string first_error;
    for (int i = 0; i < 120 && prog != nullptr; ++i) {
      Random r(static_cast<uint64_t>(4000 + i));
      std::string detail;
      auto out = ApplyMutation(*wasm_ins, *prog, nullptr, r, env, *generators,
                               1, &detail);
      if (out == nullptr) {
        continue;
      }
      accepted++;
      if (detail.find(": wrap-span ") != std::string::npos) {
        wraps++;
      }
      const fast::WasmBytesLiteral* lit = FindFirstWasmLiteral(out.get());
      std::string aerr;
      auto a1 =
          lit != nullptr ? wasm::AnalyzeModule(lit->bytes, &aerr) : nullptr;
      if (a1 != nullptr) {
        valid_after++;
        if (a0 != nullptr && a1->functions.size() == a0->functions.size()) {
          for (size_t fi = 0; fi < a1->functions.size(); ++fi) {
            if (a1->functions[fi].NumLocals() > a0->functions[fi].NumLocals()) {
              added_local_edits++;
              break;
            }
          }
        }
      } else if (first_error.empty()) {
        first_error = StringPrintf("step %d (%s) invalid: %s", i,
                                   detail.c_str(), aerr.c_str());
      }
    }
    bool det_ok = prog != nullptr;
    for (int i = 0; i < 20 && det_ok; ++i) {
      const uint64_t seed = 55000 + static_cast<uint64_t>(i) * 37;
      Random r1(seed);
      Random r2(seed);
      std::string d1;
      std::string d2;
      auto o1 = ApplyMutation(*wasm_ins, *prog, nullptr, r1, env, *generators,
                              1, &d1);
      auto o2 = ApplyMutation(*wasm_ins, *prog, nullptr, r2, env, *generators,
                              1, &d2);
      if ((o1 == nullptr) != (o2 == nullptr) || d1 != d2) {
        det_ok = false;
        break;
      }
      if (o1 != nullptr) {
        const fast::WasmBytesLiteral* l1 = FindFirstWasmLiteral(o1.get());
        const fast::WasmBytesLiteral* l2 = FindFirstWasmLiteral(o2.get());
        if (l1 == nullptr || l2 == nullptr || l1->bytes != l2->bytes) {
          det_ok = false;
          break;
        }
      }
    }
    checker->Check(
        "wasm control: WasmInsert wraps spans, adds loop locals and stays "
        "deterministic with 100% valid outputs",
        first_error.empty() && accepted > 0 && valid_after == accepted &&
            wraps > 0 && added_local_edits > 0 && det_ok,
        first_error.empty()
            ? StringPrintf("%d/%d valid, %d wraps, %d loop-local edits, det=%d",
                           valid_after, accepted, wraps, added_local_edits,
                           det_ok ? 1 : 0)
            : first_error);
  }

  // 2. `WasmInsert` on `V8WasmModule` seeds: 100% valid and `wrap-span` fires.
  if (wasm::HasV8RandomModuleGenerator()) {
    int seeds = 0;
    int accepted = 0;
    int valid_after = 0;
    int wraps = 0;
    std::string first_error;
    for (int s = 1; s <= 60 && seeds < 30; ++s) {
      Random seed_rng(static_cast<uint64_t>(9000 + s));
      std::vector<uint8_t> raw(256);
      for (uint8_t& b : raw) {
        b = static_cast<uint8_t>(seed_rng.Index(256));
      }
      wasm::V8GenRequest req;
      req.entry_point = wasm::V8GenEntryPoint::kRandom;
      req.options = wasm::V8GenOptions::kWasmGc;
      req.data = raw;
      wasm::V8GenModule gen;
      if (!wasm::GenerateV8WasmModule(req, &gen) || gen.bytes.empty()) {
        continue;
      }
      auto a0 = wasm::AnalyzeModule(gen.bytes);
      if (a0 == nullptr || a0->functions.empty()) {
        continue;
      }
      seeds++;
      auto prog = WrapWasmBytesProgram(gen.bytes);
      if (prog == nullptr) {
        continue;
      }
      for (int k = 0; k < 10; ++k) {
        Random mut_rng(static_cast<uint64_t>(s) * 4099 +
                       static_cast<uint64_t>(k) * 7919);
        std::string detail;
        auto out = ApplyMutation(*wasm_ins, *prog, nullptr, mut_rng, env,
                                 *generators, 1, &detail);
        if (out == nullptr) {
          continue;
        }
        accepted++;
        if (detail.find(": wrap-span ") != std::string::npos) {
          wraps++;
        }
        const fast::WasmBytesLiteral* lit = FindFirstWasmLiteral(out.get());
        std::string aerr;
        if (lit != nullptr &&
            wasm::AnalyzeModule(lit->bytes, &aerr) != nullptr) {
          valid_after++;
        } else if (first_error.empty()) {
          first_error = StringPrintf("v8 seed %d sample %d (%s) invalid: %s", s,
                                     k, detail.c_str(), aerr.c_str());
        }
      }
    }
    checker->Check(
        "wasm control: WasmInsert wraps spans on V8WasmModule seeds with 100% "
        "valid outputs",
        first_error.empty() && accepted > 0 && valid_after == accepted &&
            wraps > 0,
        first_error.empty()
            ? StringPrintf("%d/%d valid across %d seeds (%d wraps)",
                           valid_after, accepted, seeds, wraps)
            : first_error);
  }
  // 3. Unit tests for `CollectWasmWrapSpansForFunction` filtering: forbidden
  // opcodes (`br`, `br_if`, `try_table`, WasmFX `suspend`/`resume`),
  // non-defaultable local writes, unbalanced frames, unreachable gaps, and
  // `contains_loop_or_call`.
  {
    // (a) WasmFX `suspend` and `resume` must never appear in any wrap span.
    const std::vector<uint8_t> wasmfx_mod = {
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
        // Type section: type 0 `func ()->()`, type 1 `cont 0`,
        // type 2 `func ()->((ref null 1))`.
        0x01, 0x0b, 0x03, 0x60, 0x00, 0x00, 0x5d, 0x00, 0x60, 0x00, 0x01, 0x63,
        0x01,
        // Function section: func 0 (type 0), func 1 (type 0).
        0x03, 0x03, 0x02, 0x00, 0x00,
        // Tag section: tag 0 (type 0).
        0x0d, 0x03, 0x01, 0x00, 0x00,
        // Declarative elem for func 0.
        0x09, 0x05, 0x01, 0x03, 0x00, 0x01, 0x00,
        // Code: func 0 does `suspend 0`. Func 1 does `block (type 2) ref.func 0
        // cont.new 1 resume 1 (on 0 0) ref.null 1 end drop`.
        0x0a, 0x19, 0x02, 0x04, 0x00, 0xe2, 0x00, 0x0b, 0x12, 0x00, 0x02, 0x02,
        0xd2, 0x00, 0xe0, 0x01, 0xe3, 0x01, 0x01, 0x00, 0x00, 0x00, 0xd0, 0x01,
        0x0b, 0x1a, 0x0b};
    auto fx_a = wasm::AnalyzeModule(wasmfx_mod);
    bool fx_ok = fx_a != nullptr && fx_a->functions.size() == 2;
    constexpr uint32_t kOpContNew = 0xe0;
    constexpr uint32_t kOpSuspend = 0xe2;
    constexpr uint32_t kOpResume = 0xe3;
    constexpr uint32_t kOpResumeThrow = 0xe4;
    constexpr uint32_t kOpSwitch = 0xe5;
    constexpr uint32_t kOpContBind = 0xe6;
    if (fx_ok) {
      const bool has_suspend = std::ranges::any_of(
          fx_a->functions[0].instructions,
          [](const auto& inst) { return inst.opcode == kOpSuspend; });
      const bool has_resume = std::ranges::any_of(
          fx_a->functions[1].instructions,
          [](const auto& inst) { return inst.opcode == kOpResume; });
      fx_ok = has_suspend && has_resume;
      for (size_t fi = 0; fi < 2 && fx_ok; ++fi) {
        std::vector<WasmWrapSpanSite> spans;
        CollectWasmWrapSpansForFunction(*fx_a, wasmfx_mod, fi, 8, {}, &spans);
        for (const WasmWrapSpanSite& sp : spans) {
          for (size_t ii = sp.start_inst; ii <= sp.end_inst; ++ii) {
            const uint32_t op = fx_a->functions[fi].instructions[ii].opcode;
            if (op == kOpSuspend || op == kOpResume || op == kOpContNew ||
                op == kOpResumeThrow || op == kOpSwitch || op == kOpContBind) {
              fx_ok = false;
            }
          }
        }
      }
    }

    // (b) Forbidden `br`/`try_table`, non-defaultable local write, unbalanced
    // `if`/`else`/`end`, unreachable gap, and `contains_loop_or_call` flag.
    std::vector<uint8_t> span_mod = BuildWasmModuleHeader();
    AppendWasmSection(&span_mod, 1, {0x01, 0x60, 0x00, 0x00});
    AppendWasmSection(&span_mod, 3, {0x02, 0x00, 0x00});
    AppendWasmSection(&span_mod, 13, {0x01, 0x00, 0x00});
    AppendWasmSection(&span_mod, 9, {0x01, 0x03, 0x00, 0x01, 0x00});
    // func 0: nop, end.
    // func 1: 1 non-defaultable local `(ref 0)` with non-defaultable write,
    // call, unreachable gap after `br 0`, `try_table` and `if`/`else`.
    std::vector<uint8_t> f1_body = {
        0x01, 0x01, 0x64, 0x00,              // 1 local of `(ref 0)`
        0xd2, 0x00, 0x21, 0x00,              // ref.func 0, local.set 0
        0x10, 0x00,                          // call 0
        0x02, 0x40, 0x0c, 0x00, 0x01, 0x0b,  // block br 0 nop end
        0x02, 0x40, 0x1f, 0x40, 0x01, 0x02, 0x00, 0x01, 0x0b, 0x0b,
        0x41, 0x01, 0x04, 0x40, 0x01, 0x05, 0x01, 0x0b,  // if nop else nop end
        0x0b,
    };
    std::vector<uint8_t> span_code = {0x02, 0x03, 0x00, 0x01, 0x0b};
    AppendWasmCodeBody(&span_code, f1_body);
    AppendWasmSection(&span_mod, 10, span_code);
    auto sp_a = wasm::AnalyzeModule(span_mod);
    bool span_filter_ok = sp_a != nullptr && sp_a->functions.size() == 2 &&
                          !sp_a->functions[1].unreachable_gaps.empty();
    bool saw_call_flag = false;
    bool saw_plain_nop = false;
    if (span_filter_ok) {
      const auto& fn1 = sp_a->functions[1];
      auto fn1_has = [&](uint32_t target_op) {
        return std::ranges::any_of(fn1.instructions, [&](const auto& inst) {
          return inst.opcode == target_op;
        });
      };
      if (!fn1_has(wasm::kOpBr) || !fn1_has(wasm::kOpTryTable) ||
          !fn1_has(wasm::kOpLocalSet) || !fn1_has(wasm::kOpIf) ||
          !fn1_has(wasm::kOpElse)) {
        span_filter_ok = false;
      }
      std::vector<WasmWrapSpanSite> spans;
      CollectWasmWrapSpansForFunction(*sp_a, span_mod, 1, 8, {}, &spans);
      for (const WasmWrapSpanSite& sp : spans) {
        const uint32_t start_off = fn1.instructions[sp.start_inst].offset;
        const uint32_t end_off = fn1.instructions[sp.end_inst].offset +
                                 fn1.instructions[sp.end_inst].length;
        for (const auto& gap : fn1.unreachable_gaps) {
          if (gap.offset >= start_off && gap.offset < end_off) {
            span_filter_ok = false;
          }
        }
        bool has_call = false;
        for (size_t ii = sp.start_inst; ii <= sp.end_inst; ++ii) {
          const uint32_t op = fn1.instructions[ii].opcode;
          if (op == wasm::kOpBr || op == wasm::kOpTryTable ||
              op == wasm::kOpLocalSet ||
              (ii == sp.start_inst &&
               (op == wasm::kOpElse || op == wasm::kOpEnd))) {
            span_filter_ok = false;
          }
          if (op == wasm::kOpCall) {
            has_call = true;
          }
        }
        if (has_call) {
          if (!sp.contains_loop_or_call) {
            span_filter_ok = false;
          }
          saw_call_flag = true;
        }
        if (sp.start_inst == sp.end_inst &&
            fn1.instructions[sp.start_inst].opcode == wasm::kOpNop &&
            !sp.contains_loop_or_call) {
          saw_plain_nop = true;
        }
      }
      if (spans.empty() || !saw_call_flag || !saw_plain_nop) {
        span_filter_ok = false;
      }
      // Check invalid arguments (`max_span == 0`, out-of-range `fi`, `out ==
      // nullptr`) return safely without underflow or out-of-bounds access.
      std::vector<WasmWrapSpanSite> empty_spans;
      CollectWasmWrapSpansForFunction(*sp_a, span_mod, 1, /*max_span=*/0, {},
                                      &empty_spans);
      CollectWasmWrapSpansForFunction(*sp_a, span_mod, sp_a->functions.size(),
                                      8, {}, &empty_spans);
      CollectWasmWrapSpansForFunction(*sp_a, span_mod, 1, 8, {}, nullptr);
      if (!empty_spans.empty()) {
        span_filter_ok = false;
      }
      // `SIZE_MAX` `max_span` must not overflow `start + max_span - 1`.
      std::vector<WasmWrapSpanSite> max_spans;
      CollectWasmWrapSpansForFunction(*sp_a, span_mod, 1,
                                      std::numeric_limits<size_t>::max(), {},
                                      &max_spans);
      if (max_spans.size() < spans.size()) {
        span_filter_ok = false;
      }
    }

    checker->Check(
        "wasm control: CollectWasmWrapSpansForFunction rejects forbidden "
        "opcodes, WasmFX, non-defaultable writes and gaps",
        fx_ok && span_filter_ok,
        StringPrintf("wasmfx=%d filter=%d call_flag=%d nop=%d", fx_ok ? 1 : 0,
                     span_filter_ok ? 1 : 0, saw_call_flag ? 1 : 0,
                     saw_plain_nop ? 1 : 0));
  }

  // 4. Loop-control protection, static call graph, canonical `call_ref`
  // subtyping and mutable-table rejection.
  {
    // (a) Countdown loop in func #1. Only `call 0` is unprotected, so
    // `CollectWasmWrapSpansForFunction` returns only that span.
    std::vector<uint8_t> loop_mod = BuildWasmModuleHeader();
    AppendWasmSection(&loop_mod, 1, {0x01, 0x60, 0x00, 0x00});
    AppendWasmSection(&loop_mod, 3, {0x02, 0x00, 0x00});
    AppendWasmSection(&loop_mod, 13, {0x01, 0x00, 0x00});
    AppendWasmSection(
        &loop_mod, 10,
        {0x02, 0x04, 0x00, 0x08, 0x00, 0x0b, 0x16, 0x01, 0x01, 0x7f,
         0x41, 0x03, 0x21, 0x00, 0x03, 0x40, 0x10, 0x00, 0x20, 0x00,
         0x41, 0x01, 0x6b, 0x22, 0x00, 0x0d, 0x00, 0x0b, 0x0b});
    auto la = wasm::AnalyzeModule(loop_mod);
    bool loop_prot_ok = la != nullptr && la->functions.size() == 2 &&
                        la->functions[1].IsProtectedLocal(0);
    if (loop_prot_ok) {
      const auto& f1 = la->functions[1];
      // Check protected flags on init (0, 1), body call (3), update (4..7),
      // and back-edge branch (8).
      if (f1.instructions.size() != 11 ||
          !f1.instructions[0].protected_loop_control ||
          !f1.instructions[1].protected_loop_control ||
          f1.instructions[3].protected_loop_control ||
          !f1.instructions[4].protected_loop_control ||
          !f1.instructions[5].protected_loop_control ||
          !f1.instructions[6].protected_loop_control ||
          !f1.instructions[7].protected_loop_control ||
          !f1.instructions[8].protected_loop_control) {
        loop_prot_ok = false;
      }
      std::vector<WasmWrapSpanSite> spans;
      CollectWasmWrapSpansForFunction(*la, loop_mod, 1, 8, {}, &spans);
      if (spans.size() != 1 || spans[0].start_inst != 3 ||
          spans[0].end_inst != 3) {
        loop_prot_ok = false;
      }
    }

    // (b) Synthesized loop uses unsigned count-up (`i32.add` + `i32.lt_u`) and
    // its counter local is protected when re-analyzed.
    bool synth_loop_ok = false;
    {
      const std::vector<uint8_t> mod = BuildControlTestModule();
      auto a0 = wasm::AnalyzeModule(mod);
      if (a0 != nullptr && a0->functions.size() == 4) {
        const auto& fn3 = a0->functions[3];
        const std::vector<double>& numbers = env.numbers();
        Random lrng(99);
        for (int i = 0; i < 80 && !synth_loop_ok; ++i) {
          std::vector<uint8_t> seq;
          std::vector<uint32_t> ops;
          uint32_t extra = 0;
          wasm::SynthContext sctx{*a0, fn3, lrng, numbers, &ops, 0, &extra};
          if (!wasm::EmitVoidSequence(sctx, /*depth=*/2, &seq) || extra == 0) {
            continue;
          }
          const bool has_add =
              std::ranges::find(ops, wasm::kOpI32Add) != ops.end();
          const bool has_ltu =
              std::ranges::find(ops, wasm::kOpI32LtU) != ops.end();
          auto a_cur = a0;
          const wasm::BodyEditResult res = wasm::CheckAndApplyBodyEdit(
              mod, &a_cur, fn3.index, fn3.instructions[0].offset, 0, seq,
              nullptr, 0, extra);
          auto a1 =
              res.applied() ? wasm::AnalyzeModule(res.new_module) : nullptr;
          if (has_add && has_ltu && a1 != nullptr &&
              a1->functions[3].IsProtectedLocal(fn3.NumLocals())) {
            synth_loop_ok = true;
          }
        }
      }
    }

    // (c) Canonical type equivalence blocks `return_call_ref` cycle.
    std::vector<uint8_t> canon_mod = BuildWasmModuleHeader();
    AppendWasmSection(&canon_mod, 1,
                      {0x02, 0x60, 0x00, 0x00, 0x60, 0x00, 0x00});
    AppendWasmSection(&canon_mod, 3, {0x02, 0x00, 0x01});
    AppendWasmSection(&canon_mod, 6,
                      {0x01, 0x63, 0x00, 0x01, 0xd0, 0x00, 0x0b});
    AppendWasmSection(&canon_mod, 9, {0x01, 0x03, 0x00, 0x01, 0x01});
    AppendWasmSection(&canon_mod, 10,
                      {0x02, 0x03, 0x00, 0x01, 0x0b, 0x08, 0x00, 0xd2, 0x01,
                       0x24, 0x00, 0x01, 0x01, 0x0b});
    auto ca = wasm::AnalyzeModule(canon_mod);
    bool canon_ok = ca != nullptr &&
                    ca->IsSubtypeOf(wasm::ValueType::IndexedRef(1, false),
                                    wasm::ValueType::IndexedRef(0, false)) &&
                    ca->IsSubtypeOf(wasm::ValueType::IndexedRef(0, false),
                                    wasm::ValueType::IndexedRef(1, false));
    if (canon_ok) {
      const std::vector<double>& numbers = env.numbers();
      Random crng(17);
      for (int i = 0; i < 40 && canon_ok; ++i) {
        std::vector<uint8_t> seq;
        std::vector<uint32_t> ops;
        wasm::SynthContext sctx{*ca, ca->functions[1], crng, numbers, &ops};
        wasm::EmitVoidSequence(sctx, /*depth=*/2, &seq);
        if (std::ranges::find(ops, wasm::kOpCallRef) != ops.end() ||
            std::ranges::find(ops, wasm::kOpReturnCallRef) != ops.end()) {
          canon_ok = false;
        }
      }
    }

    // (d) Static call graph detects `func 0 -> return_call 1` cycle.
    std::vector<uint8_t> cycle_mod = BuildWasmModuleHeader();
    AppendWasmSection(&cycle_mod, 1, {0x01, 0x60, 0x00, 0x00});
    AppendWasmSection(&cycle_mod, 3, {0x02, 0x00, 0x00});
    AppendWasmSection(
        &cycle_mod, 10,
        {0x02, 0x04, 0x00, 0x12, 0x01, 0x0b, 0x03, 0x00, 0x01, 0x0b});
    auto cya = wasm::AnalyzeModule(cycle_mod);
    bool cycle_ok = cya != nullptr && cya->CanFunctionReach(0, 1) &&
                    !cya->CanFunctionReach(1, 0);
    if (cycle_ok) {
      const std::vector<double>& numbers = env.numbers();
      Random cyrng(23);
      for (int i = 0; i < 40 && cycle_ok; ++i) {
        std::vector<uint8_t> seq;
        std::vector<uint32_t> ops;
        wasm::SynthContext sctx{*cya, cya->functions[1], cyrng, numbers, &ops};
        wasm::EmitVoidSequence(sctx, /*depth=*/2, &seq);
        if (std::ranges::find(ops, wasm::kOpCall) != ops.end() ||
            std::ranges::find(ops, wasm::kOpReturnCall) != ops.end()) {
          cycle_ok = false;
        }
      }
    }

    // (e) Mutable table (`table.set`), exported table, and unparsed active
    // elem segment all mark `slots_immutable() == false` and block indirect
    // calls.
    std::vector<uint8_t> tset_mod = BuildWasmModuleHeader();
    AppendWasmSection(&tset_mod, 1, {0x01, 0x60, 0x00, 0x00});
    AppendWasmSection(&tset_mod, 3, {0x02, 0x00, 0x00});
    AppendWasmSection(&tset_mod, 4, {0x01, 0x70, 0x00, 0x02});
    AppendWasmSection(
        &tset_mod, 9,
        {0x02, 0x00, 0x41, 0x00, 0x0b, 0x01, 0x00, 0x03, 0x00, 0x01, 0x01});
    AppendWasmSection(&tset_mod, 10,
                      {0x02, 0x03, 0x00, 0x01, 0x0b, 0x0a, 0x00, 0x41, 0x00,
                       0xd2, 0x01, 0x26, 0x00, 0x01, 0x01, 0x0b});
    auto tsa = wasm::AnalyzeModule(tset_mod);
    bool table_mut_ok = tsa != nullptr && tsa->tables.size() == 1 &&
                        tsa->tables[0].is_mutated_by_code &&
                        !tsa->tables[0].slots_immutable();
    if (table_mut_ok) {
      const std::vector<double>& numbers = env.numbers();
      Random trng(29);
      for (int i = 0; i < 40 && table_mut_ok; ++i) {
        std::vector<uint8_t> seq;
        std::vector<uint32_t> ops;
        wasm::SynthContext sctx{*tsa, tsa->functions[1], trng, numbers, &ops};
        wasm::EmitVoidSequence(sctx, /*depth=*/2, &seq);
        if (std::ranges::find(ops, wasm::kOpCallIndirect) != ops.end() ||
            std::ranges::find(ops, wasm::kOpReturnCallIndirect) != ops.end()) {
          table_mut_ok = false;
        }
      }
    }

    // Active element segment with `global.get 0` offset invalidates earlier
    // recorded slots and blocks later active segments on the same table.
    std::vector<uint8_t> unparsed_elem_mod = BuildWasmModuleHeader();
    AppendWasmSection(&unparsed_elem_mod, 1, {0x01, 0x60, 0x00, 0x00});
    AppendWasmSection(&unparsed_elem_mod, 2,
                      {0x01, 0x01, 'm', 0x01, 'g', 0x03, 0x7f, 0x00});
    AppendWasmSection(&unparsed_elem_mod, 3, {0x01, 0x00});
    AppendWasmSection(&unparsed_elem_mod, 4, {0x01, 0x70, 0x00, 0x02});
    AppendWasmSection(&unparsed_elem_mod, 9,
                      {0x03,
                       // Active seg 0: offset i32.const 0 -> [func 0]
                       0x00, 0x41, 0x00, 0x0b, 0x01, 0x00,
                       // Active seg 1: offset global.get 0 -> [func 0]
                       0x00, 0x23, 0x00, 0x0b, 0x01, 0x00,
                       // Active seg 2: offset i32.const 1 -> [func 0] (must
                       // stay ignored after seg 1 invalidated the table)
                       0x00, 0x41, 0x01, 0x0b, 0x01, 0x00});
    AppendWasmSection(&unparsed_elem_mod, 10, {0x01, 0x03, 0x00, 0x01, 0x0b});
    auto uea = wasm::AnalyzeModule(unparsed_elem_mod);
    const bool unparsed_ok = uea != nullptr && uea->tables.size() == 1 &&
                             uea->tables[0].has_unparsed_active_elem &&
                             uea->tables[0].known_func_slots.empty() &&
                             !uea->tables[0].slots_immutable();

    checker->Check(
        "wasm control: loop protection, static call graph, canonical subtyping "
        "and mutable table checks enforce termination rules",
        loop_prot_ok && synth_loop_ok && canon_ok && cycle_ok && table_mut_ok &&
            unparsed_ok,
        StringPrintf("loop=%d synth_loop=%d canon=%d cycle=%d table_mut=%d "
                     "unparsed_elem=%d",
                     loop_prot_ok ? 1 : 0, synth_loop_ok ? 1 : 0,
                     canon_ok ? 1 : 0, cycle_ok ? 1 : 0, table_mut_ok ? 1 : 0,
                     unparsed_ok ? 1 : 0));
  }

  // 5. Regression unit tests for protected `local.tee`, live loop-control
  // stack feeds, loop-invariant step locals, cross-function protected globals
  // and `externref` / tag external funcref sources.
  {
    // (a) `EmitTopTransform` must not emit `local.tee` into a protected local.
    std::vector<uint8_t> tee_mod = BuildSingleFuncWasmModule(
        {0x60, 0x00, 0x00},
        {0x01, 0x01, 0x7f, 0x41, 0x00, 0x21, 0x00, 0x03, 0x40,
         0x41, 0x00, 0x1a, 0x20, 0x00, 0x41, 0x01, 0x6a, 0x22,
         0x00, 0x41, 0x04, 0x49, 0x0d, 0x00, 0x0b, 0x0b});
    auto ta = wasm::AnalyzeModule(tee_mod);
    bool tee_ok = ta != nullptr && ta->functions.size() == 1 &&
                  ta->functions[0].IsProtectedLocal(0);
    if (tee_ok) {
      const std::vector<double>& numbers = env.numbers();
      Random trng(101);
      int transforms_emitted = 0;
      for (int i = 0; i < 60 && tee_ok; ++i) {
        std::vector<uint8_t> seq;
        std::vector<uint32_t> ops;
        wasm::SynthContext sctx{*ta, ta->functions[0], trng, numbers, &ops};
        if (wasm::EmitTopTransform(sctx, wasm::ValueType::I32(), /*depth=*/1,
                                   &seq)) {
          ++transforms_emitted;
        }
        if (std::ranges::find(ops, wasm::kOpLocalTee) != ops.end()) {
          tee_ok = false;
        }
      }
      if (transforms_emitted == 0) {
        tee_ok = false;
      }
    }

    // (b) Live loop-control values on the operand stack at `end`, `br` and
    // `nop` set `top_feeds_loop_control` and `frame_feeds_loop_control`.
    std::vector<uint8_t> bend_mod = BuildSingleFuncWasmModule(
        {0x60, 0x00, 0x00},
        {0x01, 0x01, 0x7f, 0x41, 0x00, 0x21, 0x00, 0x03, 0x40,
         0x20, 0x00, 0x02, 0x7f, 0x41, 0x01, 0x0b, 0x6a, 0x22,
         0x00, 0x41, 0x04, 0x49, 0x0d, 0x00, 0x0b, 0x0b});
    auto bea = wasm::AnalyzeModule(bend_mod);
    const bool bend_ok =
        bea != nullptr && bea->functions.size() == 1 &&
        bea->functions[0].instructions.size() == 14 &&
        bea->functions[0].instructions[4].protected_loop_control &&
        bea->functions[0].instructions[5].protected_loop_control &&
        bea->functions[0].instructions[6].opcode == wasm::kOpEnd &&
        bea->functions[0].instructions[6].top_feeds_loop_control &&
        bea->functions[0].instructions[6].frame_feeds_loop_control;

    std::vector<uint8_t> bbr_mod = BuildSingleFuncWasmModule(
        {0x60, 0x00, 0x00},
        {0x01, 0x01, 0x7f, 0x41, 0x00, 0x21, 0x00, 0x03, 0x40, 0x20,
         0x00, 0x02, 0x7f, 0x41, 0x01, 0x0c, 0x00, 0x0b, 0x6a, 0x22,
         0x00, 0x41, 0x04, 0x49, 0x0d, 0x00, 0x0b, 0x0b});
    auto bba = wasm::AnalyzeModule(bbr_mod);
    const bool bbr_ok =
        bba != nullptr && bba->functions.size() == 1 &&
        bba->functions[0].instructions.size() == 14 &&
        bba->functions[0].instructions[4].protected_loop_control &&
        bba->functions[0].instructions[5].protected_loop_control &&
        bba->functions[0].instructions[6].opcode == wasm::kOpBr &&
        bba->functions[0].instructions[6].protected_loop_control &&
        bba->functions[0].instructions[6].top_feeds_loop_control;

    std::vector<uint8_t> nop_mod = BuildSingleFuncWasmModule(
        {0x60, 0x00, 0x00}, {0x01, 0x01, 0x7f, 0x41, 0x00, 0x21, 0x00, 0x03,
                             0x40, 0x20, 0x00, 0x01, 0x41, 0x01, 0x6a, 0x22,
                             0x00, 0x41, 0x04, 0x49, 0x0d, 0x00, 0x0b, 0x0b});
    auto na = wasm::AnalyzeModule(nop_mod);
    bool nop_ok = na != nullptr && na->functions.size() == 1 &&
                  na->functions[0].instructions.size() == 13 &&
                  !na->functions[0].instructions[4].protected_loop_control &&
                  na->functions[0].instructions[4].opcode == wasm::kOpNop &&
                  na->functions[0].instructions[4].top_feeds_loop_control &&
                  na->functions[0].instructions[4].frame_feeds_loop_control;
    if (nop_ok) {
      std::vector<WasmWrapSpanSite> spans;
      CollectWasmWrapSpansForFunction(*na, nop_mod, 0, 8, {}, &spans);
      for (const WasmWrapSpanSite& sp : spans) {
        if (sp.start_inst == 4 && !sp.zero_params) {
          nop_ok = false;
        }
      }
      auto nop_prog = WrapWasmBytesProgram(nop_mod);
      nop_ok = nop_ok && nop_prog != nullptr;
      for (int i = 0; i < 30 && nop_ok; ++i) {
        Random nrng(static_cast<uint64_t>(2000 + i));
        std::string detail;
        auto out = ApplyMutation(*wasm_ins, *nop_prog, nullptr, nrng, env,
                                 *generators, 1, &detail);
        if (out != nullptr &&
            detail.find(": insert-top ") != std::string::npos) {
          nop_ok = false;
        }
      }
    }

    // (c) Loop-invariant step local with pre-loop guarding `if`, plus
    // post-loop and cross-function writes to a protected loop-control global.
    std::vector<uint8_t> step_mod = BuildSingleFuncWasmModule(
        {0x60, 0x00, 0x00},
        {0x01, 0x02, 0x7f, 0x41, 0x01, 0x04, 0x40, 0x41, 0x01, 0x21, 0x01,
         0x0b, 0x41, 0x00, 0x21, 0x00, 0x03, 0x40, 0x20, 0x00, 0x20, 0x01,
         0x6a, 0x22, 0x00, 0x41, 0x04, 0x49, 0x0d, 0x00, 0x0b, 0x0b});
    auto sa = wasm::AnalyzeModule(step_mod);
    const bool step_ok =
        sa != nullptr && sa->functions.size() == 1 &&
        sa->functions[0].instructions.size() == 17 &&
        sa->functions[0].IsProtectedLocal(0) &&
        sa->functions[0].IsProtectedLocal(1) &&
        sa->functions[0].instructions[0].protected_loop_control &&
        sa->functions[0].instructions[1].protected_loop_control &&
        sa->functions[0].instructions[2].protected_loop_control &&
        sa->functions[0].instructions[3].protected_loop_control &&
        sa->functions[0].instructions[5].protected_loop_control &&
        sa->functions[0].instructions[6].protected_loop_control;

    std::vector<uint8_t> gmod = BuildWasmModuleHeader();
    AppendWasmSection(&gmod, 1, {0x01, 0x60, 0x00, 0x00});
    AppendWasmSection(&gmod, 3, {0x02, 0x00, 0x00});
    AppendWasmSection(&gmod, 6, {0x01, 0x7f, 0x01, 0x41, 0x01, 0x0b});
    AppendWasmSection(
        &gmod, 10,
        {0x02,
         // func 0: loop reading global 0, then post-loop global.set 0
         0x1b, 0x01, 0x01, 0x7f, 0x41, 0x00, 0x21, 0x00, 0x03, 0x40, 0x20, 0x00,
         0x23, 0x00, 0x6a, 0x22, 0x00, 0x41, 0x04, 0x49, 0x0d, 0x00, 0x0b, 0x41,
         0x01, 0x24, 0x00, 0x0b,
         // func 1: cross-function write to global 0 through local 0
         0x0c, 0x01, 0x01, 0x7f, 0x41, 0x01, 0x21, 0x00, 0x20, 0x00, 0x24, 0x00,
         0x0b});
    auto ga = wasm::AnalyzeModule(gmod);
    const bool gmod_ok =
        ga != nullptr && ga->globals.size() == 1 &&
        ga->globals[0].is_protected_loop_control && ga->functions.size() == 2 &&
        ga->functions[0].instructions.size() == 14 &&
        ga->functions[0].instructions[11].protected_loop_control &&
        ga->functions[0].instructions[12].protected_loop_control &&
        ga->functions[1].instructions.size() == 5 &&
        ga->functions[1].IsProtectedLocal(0) &&
        ga->functions[1].instructions[0].protected_loop_control &&
        ga->functions[1].instructions[1].protected_loop_control &&
        ga->functions[1].instructions[2].protected_loop_control &&
        ga->functions[1].instructions[3].protected_loop_control;

    // (d) Exported `externref` parameter and imported/exported tags set
    // `has_external_funcref_source` and block `return_call_ref` on globals.
    std::vector<uint8_t> ext_mod = BuildWasmModuleHeader();
    AppendWasmSection(&ext_mod, 1,
                      {0x03, 0x60, 0x01, 0x7f, 0x01, 0x7f, 0x60, 0x01, 0x6f,
                       0x00, 0x60, 0x00, 0x01, 0x7f});
    AppendWasmSection(&ext_mod, 3, {0x02, 0x01, 0x02});
    AppendWasmSection(&ext_mod, 6, {0x01, 0x63, 0x00, 0x01, 0xd0, 0x00, 0x0b});
    AppendWasmSection(&ext_mod, 7,
                      {0x02, 0x01, 's', 0x00, 0x00, 0x01, 'f', 0x00, 0x01});
    AppendWasmSection(
        &ext_mod, 10,
        {0x02, 0x03, 0x00, 0x01, 0x0b, 0x04, 0x00, 0x41, 0x2a, 0x0b});
    auto ea = wasm::AnalyzeModule(ext_mod);
    bool ext_ok = ea != nullptr && ea->has_external_funcref_source &&
                  ea->functions.size() == 2;
    if (ext_ok) {
      const std::vector<double>& numbers = env.numbers();
      Random erng(131);
      for (int i = 0; i < 40 && ext_ok; ++i) {
        std::vector<uint8_t> seq;
        std::vector<uint32_t> ops;
        wasm::SynthContext sctx{*ea, ea->functions[1], erng, numbers, &ops};
        wasm::EmitVoidSequence(sctx, /*depth=*/2, &seq);
        if (std::ranges::find(ops, wasm::kOpReturnCallRef) != ops.end()) {
          ext_ok = false;
        }
      }
    }

    std::vector<uint8_t> exp_tag_mod = BuildWasmModuleHeader();
    AppendWasmSection(&exp_tag_mod, 1, {0x01, 0x60, 0x00, 0x00});
    AppendWasmSection(&exp_tag_mod, 3, {0x01, 0x00});
    AppendWasmSection(&exp_tag_mod, 13, {0x01, 0x00, 0x00});
    AppendWasmSection(&exp_tag_mod, 7, {0x01, 0x01, 't', 0x04, 0x00});
    AppendWasmSection(&exp_tag_mod, 10, {0x01, 0x03, 0x00, 0x01, 0x0b});
    auto eta = wasm::AnalyzeModule(exp_tag_mod);

    std::vector<uint8_t> imp_tag_mod = BuildWasmModuleHeader();
    AppendWasmSection(&imp_tag_mod, 1, {0x01, 0x60, 0x00, 0x00});
    AppendWasmSection(&imp_tag_mod, 2,
                      {0x01, 0x01, 'm', 0x01, 't', 0x04, 0x00, 0x00});
    AppendWasmSection(&imp_tag_mod, 3, {0x01, 0x00});
    AppendWasmSection(&imp_tag_mod, 10, {0x01, 0x03, 0x00, 0x01, 0x0b});
    auto ita = wasm::AnalyzeModule(imp_tag_mod);
    const bool tag_ext_ok = eta != nullptr &&
                            eta->has_external_funcref_source &&
                            ita != nullptr && ita->has_external_funcref_source;

    checker->Check(
        "wasm control: protected tee, stack feeds, invariant locals, global "
        "slices and external ref sources hold",
        tee_ok && bend_ok && bbr_ok && nop_ok && step_ok && gmod_ok && ext_ok &&
            tag_ext_ok,
        StringPrintf("tee=%d bend=%d bbr=%d nop=%d step=%d gmod=%d ext=%d "
                     "tag=%d",
                     tee_ok ? 1 : 0, bend_ok ? 1 : 0, bbr_ok ? 1 : 0,
                     nop_ok ? 1 : 0, step_ok ? 1 : 0, gmod_ok ? 1 : 0,
                     ext_ok ? 1 : 0, tag_ext_ok ? 1 : 0));
  }
}

std::vector<uint8_t> BuildCallRefParamNullOrderModule() {
  std::vector<uint8_t> mod = BuildWasmModuleHeader();
  // type 0: (i32) -> i32, type 1: () -> i32
  AppendWasmSection(
      &mod, 1, {0x02, 0x60, 0x01, 0x7f, 0x01, 0x7f, 0x60, 0x00, 0x01, 0x7f});
  // func 0: type 0, func 1: type 1, func 2: type 1, func 3: type 1
  AppendWasmSection(&mod, 3, {0x04, 0x00, 0x01, 0x01, 0x01});
  AppendWasmSection(&mod, 7,
                    {0x03, 0x02, 'f', '1', 0x00, 0x01, 0x02, 'f', '2', 0x00,
                     0x02, 0x02, 'f', '3', 0x00, 0x03});
  // Declarative elem segment declaring func 0.
  AppendWasmSection(&mod, 9, {0x01, 0x03, 0x00, 0x01, 0x00});
  std::vector<uint8_t> code_payload = {0x04};
  // func 0: local.get 0, i32.const 1, i32.add, end.
  AppendWasmCodeBody(&code_payload, {0x00, 0x20, 0x00, 0x41, 0x01, 0x6a, 0x0b});
  // func 1..3: ref.func 0, local.set 0, i32.const 7, end.
  for (int i = 0; i < 3; ++i) {
    AppendWasmCodeBody(&code_payload, {0x01, 0x01, 0x63, 0x00, 0xd2, 0x00, 0x21,
                                       0x00, 0x41, 0x07, 0x0b});
  }
  AppendWasmSection(&mod, 10, code_payload);
  return mod;
}

bool ConfigureParamWriteBeforeNullCheckTunables(ScopedTunableRestore* restore,
                                                std::string* err) {
  static constexpr const char* kZeroTunables[] = {
      "wasm.synth.leaf_chance",
      "wasm.synth.trap_call_null_chance",
      "wasm.synth.trap_div_chance",
      "wasm.synth.trap_throw_chance",
      "wasm.synth.leaf_local_weight",
      "wasm.synth.leaf_global_weight",
      "wasm.synth.leaf_ref_func_weight",
      "wasm.synth.leaf_gc_default_weight",
      "wasm.synth.leaf_stringref_weight",
      "wasm.synth.inner_opcode_weight",
      "wasm.synth.inner_load_weight",
      "wasm.synth.inner_call_weight",
      "wasm.synth.inner_select_weight",
      "wasm.synth.inner_if_weight",
      "wasm.synth.inner_loop_weight",
      "wasm.synth.inner_branch_weight",
      "wasm.synth.inner_ref_branch_weight",
      "wasm.synth.inner_call_ref_weight",
      "wasm.synth.inner_call_indirect_weight",
      "wasm.synth.inner_try_table_weight",
      "wasm.synth.inner_gc_alloc_weight",
      "wasm.synth.inner_gc_i31_weight",
      "wasm.synth.inner_gc_convert_weight",
      "wasm.synth.inner_gc_cast_weight",
      "wasm.synth.inner_gc_non_null_weight",
      "wasm.synth.inner_gc_get_weight",
      "wasm.synth.inner_gc_test_weight",
      "wasm.synth.inner_atomic_weight",
      "wasm.synth.inner_memory_weight",
      "wasm.synth.inner_table_weight",
      "wasm.synth.inner_wide_weight",
      "wasm.synth.inner_gc_array_seg_weight",
      "wasm.synth.inner_simd_lane_weight",
      "wasm.synth.inner_custom_desc_weight",
      "wasm.synth.inner_legacy_try_weight",
      "wasm.synth.inner_stringref_weight",
      "wasm.synth.void_drop_weight",
      "wasm.synth.void_global_set_weight",
      "wasm.synth.void_store_weight",
      "wasm.synth.void_call_weight",
      "wasm.synth.void_if_weight",
      "wasm.synth.void_block_weight",
      "wasm.synth.void_loop_weight",
      "wasm.synth.void_branch_weight",
      "wasm.synth.void_multivalue_weight",
      "wasm.synth.void_return_weight",
      "wasm.synth.void_ref_branch_weight",
      "wasm.synth.void_call_ref_weight",
      "wasm.synth.void_call_indirect_weight",
      "wasm.synth.void_return_call_weight",
      "wasm.synth.void_try_table_weight",
      "wasm.synth.void_gc_set_weight",
      "wasm.synth.void_gc_array_bulk_weight",
      "wasm.synth.void_atomic_weight",
      "wasm.synth.void_bulk_memory_weight",
      "wasm.synth.void_table_weight",
      "wasm.synth.void_wide_weight",
      "wasm.synth.void_gc_array_seg_weight",
      "wasm.synth.void_unreachable_weight",
      "wasm.synth.void_nop_weight",
      "wasm.synth.void_throw_ref_weight",
      "wasm.synth.void_custom_desc_weight",
      "wasm.synth.void_legacy_try_weight",
      "wasm.synth.void_stringref_weight",
  };
  for (const char* name : kZeroTunables) {
    if (!restore->Set(name, 0.0, err)) {
      return false;
    }
  }
  return restore->Set("wasm.synth.leaf_const_weight", 10.0, err) &&
         restore->Set("wasm.synth.leaf_null_weight", 100.0, err) &&
         restore->Set("wasm.synth.inner_block_weight", 100.0, err) &&
         restore->Set("wasm.synth.block_stmt_chance", 1.0, err) &&
         restore->Set("wasm.synth.void_local_set_weight", 100.0, err);
}

void CheckSingleResultRefAndCallRefOrder(Checker* checker) {
  static constexpr std::array<double, 4> numbers = {0.0, 1.0, 65.0, -1.0};

  // 1. `EncodeSingleResultBlockType` emits multi-byte `(ref $t)` block types
  // directly even when no matching `() -> (ref $t)` function signature exists.
  {
    std::vector<uint8_t> ref_mod = BuildWasmModuleHeader();
    // type 0: struct { mut i32 }, type 1: (i32) -> (ref 0)
    AppendWasmSection(
        &ref_mod, 1,
        {0x02, 0x5f, 0x01, 0x7f, 0x01, 0x60, 0x01, 0x7f, 0x01, 0x64, 0x00});
    AppendWasmSection(&ref_mod, 3, {0x01, 0x01});
    std::vector<uint8_t> code_payload = {0x01};
    AppendWasmCodeBody(&code_payload,
                       {0x00, 0x41, 0x01, 0x1a, 0xfb, 0x01, 0x00, 0x0b});
    AppendWasmSection(&ref_mod, 10, code_payload);

    std::string err;
    std::shared_ptr<const wasm::ModuleAnalysis> ref_a =
        wasm::AnalyzeModule(ref_mod, &err);
    const wasm::ValueType ref0 = wasm::ValueType::IndexedRef(0, false);
    std::vector<uint8_t> mod_bt;
    std::vector<uint8_t> single_bt;
    bool ok =
        ref_a != nullptr && ref_a->functions.size() == 1 &&
        !wasm::EncodeModuleBlockType(*ref_a, {}, std::span(&ref0, 1),
                                     &mod_bt) &&
        wasm::detail::EncodeSingleResultBlockType(*ref_a, ref0, &single_bt) &&
        single_bt.size() >= 2 && single_bt[0] == 0x64;
    if (ok) {
      ScopedTunableRestore restore;
      ok = restore.Set("wasm.synth.leaf_chance", 0.0, &err) &&
           restore.Set("wasm.synth.inner_branch_weight", 0.0, &err) &&
           restore.Set("wasm.synth.inner_ref_branch_weight", 0.0, &err) &&
           restore.Set("wasm.synth.inner_loop_weight", 0.0, &err) &&
           restore.Set("wasm.synth.inner_gc_alloc_weight", 0.0, &err) &&
           restore.Set("wasm.synth.inner_gc_cast_weight", 0.0, &err) &&
           restore.Set("wasm.synth.inner_gc_non_null_weight", 0.0, &err) &&
           restore.Set("wasm.synth.leaf_const_weight", 10.0, &err) &&
           restore.Set("wasm.synth.leaf_gc_default_weight", 10.0, &err);
      const wasm::FunctionAnalysis& fn = ref_a->functions[0];
      const uint32_t repl_off = fn.instructions[2].offset;
      const uint32_t repl_len = fn.instructions[2].length;
      for (int mode = 0; mode < 2 && ok; ++mode) {
        ok = restore.Set("wasm.synth.inner_block_weight",
                         mode == 0 ? 100.0 : 0.0, &err) &&
             restore.Set("wasm.synth.inner_if_weight", mode == 1 ? 100.0 : 0.0,
                         &err);
        std::vector<uint8_t> seq;
        std::vector<uint32_t> ops;
        Random rng(900 + static_cast<uint64_t>(mode));
        wasm::SynthContext ctx{*ref_a, fn, rng, numbers, &ops};
        ok = ok && wasm::EmitValue(ctx, ref0, /*depth=*/1, &seq) &&
             std::ranges::find(ops, mode == 0 ? wasm::kOpBlock : wasm::kOpIf) !=
                 ops.end();
        std::shared_ptr<const wasm::ModuleAnalysis> ta = ref_a;
        const wasm::BodyEditResult res = wasm::CheckAndApplyBodyEdit(
            ref_mod, &ta, fn.index, repl_off, repl_len, seq);
        ok = ok && res.applied();
      }
    }
    checker->Check(
        "wasm control: EncodeSingleResultBlockType supports concrete (ref $t) "
        "blocks and ifs",
        ok, err);
  }

  // 2. Null-guarded `call_ref` and `return_call_ref` evaluate parameters before
  // `ref.is_null` so parameter side effects on nullable callees cannot trap.
  {
    const std::vector<uint8_t> mod = BuildCallRefParamNullOrderModule();
    std::string err;
    std::shared_ptr<const wasm::ModuleAnalysis> analysis =
        wasm::AnalyzeModule(mod, &err);
    ScopedTunableRestore restore;
    bool ok = analysis != nullptr && analysis->functions.size() == 4 &&
              ConfigureParamWriteBeforeNullCheckTunables(&restore, &err);
    int inner_checked = 0;
    int void_checked = 0;
    int tail_checked = 0;
    Random rng(777);
    const auto check_order = [&](const std::vector<uint32_t>& ops, bool* hit) {
      const auto set_it = std::ranges::find(ops, wasm::kOpLocalSet);
      const auto null_it = std::ranges::find(ops, wasm::kOpRefIsNull);
      if (null_it == ops.end()) {
        return true;
      }
      if (set_it == ops.end() || set_it > null_it) {
        return false;
      }
      *hit = true;
      return true;
    };
    if (ok) {
      const wasm::FunctionAnalysis& fn = analysis->functions[1];
      const uint32_t const_off = fn.instructions[2].offset;
      const uint32_t const_len = fn.instructions[2].length;
      for (int i = 0; i < 40 && ok; ++i) {
        std::vector<uint8_t> seq;
        std::vector<uint32_t> ops;
        wasm::SynthContext ctx{*analysis, fn, rng, numbers, &ops};
        ok = wasm::detail::EmitInnerCallRef(ctx, wasm::ValueType::I32(), 3,
                                            &seq);
        bool hit = false;
        ok = ok && check_order(ops, &hit);
        if (hit) {
          std::shared_ptr<const wasm::ModuleAnalysis> ta = analysis;
          const auto res = wasm::CheckAndApplyBodyEdit(
              mod, &ta, fn.index, const_off, const_len, seq);
          ok = res.applied();
          ++inner_checked;
        }
      }
      for (int i = 0; i < 40 && ok; ++i) {
        std::vector<uint8_t> seq;
        std::vector<uint32_t> ops;
        wasm::SynthContext ctx{*analysis, fn, rng, numbers, &ops};
        ok = wasm::detail::EmitVoidCallRef(ctx, 3, &seq);
        bool hit = false;
        ok = ok && check_order(ops, &hit);
        if (hit) {
          std::shared_ptr<const wasm::ModuleAnalysis> ta = analysis;
          const auto res = wasm::CheckAndApplyBodyEdit(mod, &ta, fn.index,
                                                       const_off, 0, seq);
          ok = res.applied();
          ++void_checked;
        }
      }
      for (int i = 0; i < 40 && ok; ++i) {
        std::vector<uint8_t> seq;
        std::vector<uint32_t> ops;
        wasm::SynthContext ctx{*analysis, fn, rng, numbers, &ops};
        ok = wasm::detail::EmitVoidReturnCall(ctx, 3, &seq);
        bool hit = false;
        ok = ok && check_order(ops, &hit);
        if (hit &&
            std::ranges::find(ops, wasm::kOpReturnCallRef) != ops.end()) {
          std::shared_ptr<const wasm::ModuleAnalysis> ta = analysis;
          const auto res = wasm::CheckAndApplyBodyEdit(mod, &ta, fn.index,
                                                       const_off, 0, seq);
          ok = res.applied();
          ++tail_checked;
        }
      }
    }
    checker->Check(
        "wasm control: call_ref and return_call_ref evaluate parameters before "
        "ref.is_null",
        ok && inner_checked > 0 && void_checked > 0 && tail_checked > 0,
        ok ? StringPrintf("inner=%d void=%d tail=%d", inner_checked,
                          void_checked, tail_checked)
           : err);
  }
}

}  // namespace

void RunWasmControlChecks(Checker* checker) {
  std::string v8_err;
  if (!checker->Check("wasm control: V8 initializes",
                      InitializeV8(FuzzConfig().v8_flags, &v8_err), v8_err)) {
    return;
  }
  CheckMetadataBlockTypesAndExtraLocals(checker);
  CheckDirectControlSynth(checker);
  CheckControlMutateAndSeeds(checker);
  CheckSingleResultRefAndCallRefOrder(checker);
}

void RunWasmControlExecutionChecks(Checker* checker, ScriptRunner* runner) {
  if (runner == nullptr) {
    return;
  }
  std::vector<uint8_t> mod = BuildCallRefParamNullOrderModule();
  std::shared_ptr<const wasm::ModuleAnalysis> analysis =
      wasm::AnalyzeModule(mod);
  ScopedTunableRestore restore;
  std::string err;
  bool ok = analysis != nullptr && analysis->functions.size() == 4 &&
            ConfigureParamWriteBeforeNullCheckTunables(&restore, &err);
  static constexpr std::array<double, 4> numbers = {0.0, 1.0, 65.0, -1.0};
  Random rng(888);

  const auto apply_nullable_edit = [&](uint32_t fn_idx, bool is_inner,
                                       bool is_tail) -> bool {
    int built_cnt = 0;
    int null_cnt = 0;
    std::string last_err;
    for (int i = 0; i < 80; ++i) {
      const wasm::FunctionAnalysis& fn = analysis->functions[fn_idx];
      const uint32_t off = fn.instructions[2].offset;
      const uint32_t len = is_inner ? fn.instructions[2].length : 0;
      std::vector<uint8_t> seq;
      std::vector<uint32_t> ops;
      wasm::SynthContext ctx{*analysis, fn, rng, numbers, &ops};
      const bool built = is_inner ? wasm::detail::EmitInnerCallRef(
                                        ctx, wasm::ValueType::I32(), 3, &seq)
                         : is_tail
                             ? wasm::detail::EmitVoidReturnCall(ctx, 3, &seq)
                             : wasm::detail::EmitVoidCallRef(ctx, 3, &seq);
      if (built) {
        ++built_cnt;
      }
      if (!built || std::ranges::find(ops, wasm::kOpRefIsNull) == ops.end() ||
          std::ranges::find(ops, wasm::kOpLocalSet) == ops.end()) {
        continue;
      }
      if (is_tail &&
          std::ranges::find(ops, wasm::kOpReturnCallRef) == ops.end()) {
        continue;
      }
      ++null_cnt;
      const auto res =
          wasm::CheckAndApplyBodyEdit(mod, &analysis, fn.index, off, len, seq);
      if (res.applied()) {
        mod = res.new_module;
        analysis = wasm::AnalyzeModule(mod, &last_err);
        return analysis != nullptr;
      }
      last_err = res.error;
    }
    err = StringPrintf("fn=%u built=%d null=%d err=%s", fn_idx, built_cnt,
                       null_cnt, last_err.c_str());
    return false;
  };

  ok = ok && apply_nullable_edit(1, /*is_inner=*/true, /*is_tail=*/false) &&
       apply_nullable_edit(2, /*is_inner=*/false, /*is_tail=*/false) &&
       apply_nullable_edit(3, /*is_inner=*/false, /*is_tail=*/true);

  std::string src = FormatWasmBytesProgram(mod, "bytes");
  src +=
      "const mod = new WebAssembly.Module(bytes);\n"
      "const inst = new WebAssembly.Instance(mod);\n"
      "for (let i = 0; i < 20; ++i) {\n"
      "  inst.exports.f1();\n"
      "  inst.exports.f2();\n"
      "  inst.exports.f3();\n"
      "}\n";
  ScriptRunner::Result result;
  const bool ran = ok && runner->Run(src, &result, &err);
  checker->Check(
      "wasm control d8: null-guarded call_ref and return_call_ref survive "
      "parameter nullification",
      ok && ran && result.execution.succeeded(),
      ran ? OutcomeName(result.execution.outcome) : err);
}

}  // namespace redline
