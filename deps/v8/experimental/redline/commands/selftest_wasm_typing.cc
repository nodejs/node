// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/commands/selftest_wasm_typing.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "experimental/redline/base/log.h"
#include "experimental/redline/base/v8_runtime.h"
#include "experimental/redline/commands/selftest_wasm_helpers.h"
#include "experimental/redline/core/environment.h"
#include "experimental/redline/core/program.h"
#include "experimental/redline/core/random.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/engine/config.h"
#include "experimental/redline/fast/ast.h"
#include "experimental/redline/fast/ast_visit.h"
#include "experimental/redline/fast/parser.h"
#include "experimental/redline/fast/tree.h"
#include "experimental/redline/generators/generator.h"
#include "experimental/redline/generators/wasm_module.h"
#include "experimental/redline/mutators/mutator.h"
#include "experimental/redline/wasm/module_edit.h"
#include "experimental/redline/wasm/typing.h"
#include "experimental/redline/wasm/typing_internal.h"
#include "experimental/redline/wasm/wire_edit.h"

namespace redline {

namespace {

// Small hand-crafted WebAssembly module with 3 functions:
//   func #0 (i32) -> (i32), local i64:
//     local.get 0, f32.const 1.0, i32.trunc_sat_f32_s, i32.add, end
//   func #1 (i32) -> (i32):
//     block (result i32), local.get 0, br 0,
//     [unreachable: i32.const 7, nop, end],
//     i32.const 1, i32.add, end
//   func #2 () -> ():
//     unreachable, [unreachable: nop, end]
std::vector<uint8_t> BuildHandcraftedModule() {
  return {
      // Header: magic "\0asm" and version 1 (offsets 0..7).
      0x00,
      0x61,
      0x73,
      0x6d,
      0x01,
      0x00,
      0x00,
      0x00,
      // Type section (id=1, offset=8, size=11, payload offset=10 size=9):
      //   type 0: (param i32) (result i32)
      //   type 1: () -> ()
      0x01,
      0x09,
      0x02,
      0x60,
      0x01,
      0x7f,
      0x01,
      0x7f,
      0x60,
      0x00,
      0x00,
      // Function section (id=3, offset=19, size=6, payload offset=21 size=4):
      //   func 0 -> type 0, func 1 -> type 0, func 2 -> type 1
      0x03,
      0x04,
      0x03,
      0x00,
      0x00,
      0x01,
      // Code section (id=10, offset=25, size=39, payload offset=27 size=37):
      0x0a,
      0x25,
      0x03,
      // Func 0 body (size=14, offset=29..43, code_offset=32):
      //   1 local of i64 (offsets 29..31)
      //   offset 32 (2): local.get 0
      //   offset 34 (5): f32.const 1.0
      //   offset 39 (2): i32.trunc_sat_f32_s (0xfc 0x00)
      //   offset 41 (1): i32.add
      //   offset 42 (1): end
      0x0e,
      0x01,
      0x01,
      0x7e,
      0x20,
      0x00,
      0x43,
      0x00,
      0x00,
      0x80,
      0x3f,
      0xfc,
      0x00,
      0x6a,
      0x0b,
      // Func 1 body (size=15, offset=44..59, code_offset=45):
      //   0 locals (offset 44)
      //   offset 45 (2): block (result i32)
      //   offset 47 (2): local.get 0
      //   offset 49 (2): br 0
      //   offset 51 (4): unreachable gap (i32.const 7, nop, end)
      //   offset 55 (2): i32.const 1
      //   offset 57 (1): i32.add
      //   offset 58 (1): end
      0x0f,
      0x00,
      0x02,
      0x7f,
      0x20,
      0x00,
      0x0c,
      0x00,
      0x41,
      0x07,
      0x01,
      0x0b,
      0x41,
      0x01,
      0x6a,
      0x0b,
      // Func 2 body (size=4, offset=60..64, code_offset=61):
      //   0 locals (offset 60)
      //   offset 61 (1): unreachable
      //   offset 62 (2): trailing unreachable gap (nop, end)
      0x04,
      0x00,
      0x00,
      0x01,
      0x0b,
  };
}

bool CheckSpanEquals(std::span<const wasm::ValueType> got,
                     const std::vector<wasm::ValueType>& expected) {
  return got.size() == expected.size() &&
         std::equal(got.begin(), got.end(), expected.begin());
}

void CheckHandcraftedModule(Checker* checker) {
  const std::vector<uint8_t> bytes = BuildHandcraftedModule();
  std::string err;
  std::shared_ptr<const wasm::ModuleAnalysis> analysis =
      wasm::AnalyzeModule(bytes, &err);
  if (!checker->Check("wasm typing: hand-crafted module analyzes",
                      analysis != nullptr, err)) {
    return;
  }

  bool meta_ok = analysis->wire_size == 64 && analysis->num_types == 2 &&
                 analysis->num_imports == 0 && analysis->num_functions == 3 &&
                 analysis->num_imported_functions == 0 &&
                 analysis->num_defined_functions == 3 &&
                 analysis->num_globals == 0 && analysis->num_tables == 0 &&
                 analysis->num_memories == 0 && analysis->num_tags == 0 &&
                 analysis->sections.size() == 3 &&
                 analysis->functions.size() == 3;
  if (meta_ok) {
    const auto& s = analysis->sections;
    meta_ok = s[0].id == 1 && s[0].offset == 8 && s[0].size == 11 &&
              s[0].payload_offset == 10 && s[0].payload_size == 9 &&
              s[1].id == 3 && s[1].offset == 19 && s[1].size == 6 &&
              s[1].payload_offset == 21 && s[1].payload_size == 4 &&
              s[2].id == 10 && s[2].offset == 25 && s[2].size == 39 &&
              s[2].payload_offset == 27 && s[2].payload_size == 37;
  }
  checker->Check("wasm typing: hand-crafted sections and counts match",
                 meta_ok);

  const wasm::ValueType kI32 = wasm::ValueType::I32();
  const wasm::ValueType kI64 = wasm::ValueType::I64();
  const wasm::ValueType kF32 = wasm::ValueType::F32();

  // Check value type equality and text printing.
  const wasm::ValueType ref0 = wasm::ValueType::IndexedRef(0, false);
  const wasm::ValueType ref0_null = wasm::ValueType::IndexedRef(0, true);
  const wasm::ValueType funcref =
      wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kFuncRef, true);
  const bool types_ok =
      kI32 == wasm::ValueType::I32() && kI32 != kI64 && ref0 != ref0_null &&
      kI32.ToString() == "i32" && kI64.ToString() == "i64" &&
      kF32.ToString() == "f32" && ref0.ToString() == "(ref 0)" &&
      ref0_null.ToString() == "(ref null 0)" && funcref.ToString() == "funcref";
  checker->Check("wasm typing: value types compare and print", types_ok);

  // Check func #0 exact records (including prefixed opcode `0xfc00`).
  struct ExpectedInst {
    uint32_t offset;
    uint32_t length;
    uint32_t opcode;
    const char* name;
    uint32_t depth;
    std::vector<wasm::ValueType> stack;
  };
  auto check_func = [](const wasm::FunctionAnalysis& fn,
                       const std::vector<ExpectedInst>& expected,
                       std::string* detail) -> bool {
    if (fn.instructions.size() != expected.size()) {
      *detail = StringPrintf("expected %zu instructions, got %zu",
                             expected.size(), fn.instructions.size());
      return false;
    }
    for (size_t i = 0; i < expected.size(); ++i) {
      const wasm::InstructionRecord& got = fn.instructions[i];
      const ExpectedInst& exp = expected[i];
      if (got.offset != exp.offset || got.length != exp.length ||
          got.opcode != exp.opcode || strcmp(got.opcode_name, exp.name) != 0 ||
          got.control_depth != exp.depth ||
          !CheckSpanEquals(fn.StackBefore(got), exp.stack)) {
        *detail = StringPrintf(
            "inst %zu: got (+%u len=%u op=0x%x %s d=%u h=%u), expected (+%u "
            "len=%u op=0x%x %s d=%u h=%zu)",
            i, got.offset, got.length, got.opcode, got.opcode_name,
            got.control_depth, got.stack_height, exp.offset, exp.length,
            exp.opcode, exp.name, exp.depth, exp.stack.size());
        return false;
      }
    }
    return true;
  };

  const wasm::FunctionAnalysis& f0 = analysis->functions[0];
  std::string f0_detail;
  bool f0_ok =
      f0.index == 0 && f0.sig_index == 0 && f0.body_offset == 29 &&
      f0.body_size == 14 && f0.code_offset == 32 &&
      f0.params == std::vector<wasm::ValueType>{kI32} &&
      f0.results == std::vector<wasm::ValueType>{kI32} &&
      f0.locals == std::vector<wasm::ValueType>{kI64} && f0.NumLocals() == 2 &&
      f0.LocalType(0) == kI32 && f0.LocalType(1) == kI64 &&
      f0.unreachable_gaps.empty() &&
      check_func(f0,
                 {
                     {32, 2, 0x20, "local.get", 1, {}},
                     {34, 5, 0x43, "f32.const", 1, {kI32}},
                     {39, 2, 0xfc00, "i32.trunc_sat_f32_s", 1, {kI32, kF32}},
                     {41, 1, 0x6a, "i32.add", 1, {kI32, kI32}},
                     {42, 1, 0x0b, "end", 1, {kI32}},
                 },
                 &f0_detail);
  checker->Check("wasm typing: func #0 exact records and prefixed opcode",
                 f0_ok, f0_detail);

  // Check func #1 exact records and interior unreachable gap.
  const wasm::FunctionAnalysis& f1 = analysis->functions[1];
  std::string f1_detail;
  bool f1_ok = f1.index == 1 && f1.body_offset == 44 && f1.body_size == 15 &&
               f1.code_offset == 45 && f1.locals.empty() &&
               f1.unreachable_gaps.size() == 1 &&
               f1.unreachable_gaps[0].offset == 51 &&
               f1.unreachable_gaps[0].size == 4 &&
               f1.unreachable_gaps[0].before_instruction == 3 &&
               check_func(f1,
                          {
                              {45, 2, 0x02, "block", 1, {}},
                              {47, 2, 0x20, "local.get", 2, {}},
                              {49, 2, 0x0c, "br", 2, {kI32}},
                              {55, 2, 0x41, "i32.const", 1, {kI32}},
                              {57, 1, 0x6a, "i32.add", 1, {kI32, kI32}},
                              {58, 1, 0x0b, "end", 1, {kI32}},
                          },
                          &f1_detail);
  checker->Check("wasm typing: func #1 exact records and unreachable gap",
                 f1_ok, f1_detail);

  // Check func #2 trailing unreachable gap.
  const wasm::FunctionAnalysis& f2 = analysis->functions[2];
  std::string f2_detail;
  bool f2_ok =
      f2.index == 2 && f2.body_offset == 60 && f2.body_size == 4 &&
      f2.code_offset == 61 && f2.params.empty() && f2.results.empty() &&
      f2.unreachable_gaps.size() == 1 && f2.unreachable_gaps[0].offset == 62 &&
      f2.unreachable_gaps[0].size == 2 &&
      f2.unreachable_gaps[0].before_instruction == 1 &&
      check_func(f2, {{61, 1, 0x00, "unreachable", 1, {}}}, &f2_detail);
  checker->Check("wasm typing: func #2 trailing unreachable gap", f2_ok,
                 f2_detail);
}

void CheckRandomWasmModules(Checker* checker) {
  constexpr int kSeeds = 150;
  uint64_t total_funcs = 0;
  uint64_t total_insts = 0;
  std::string detail;
  bool ok = true;

  for (int s = 1; s <= kSeeds && ok; ++s) {
    Random rng(static_cast<uint64_t>(s));
    WasmModule mod = RandomWasmModule(rng);
    std::string err;
    std::shared_ptr<const wasm::ModuleAnalysis> analysis =
        wasm::AnalyzeModule(mod.bytes, &err);
    if (analysis == nullptr) {
      ok = false;
      detail = StringPrintf("seed %d failed: %s", s, err.c_str());
      break;
    }
    // Sections must partition the module bytes after the 8-byte header.
    uint32_t sec_cursor = 8;
    for (const wasm::SectionInfo& sec : analysis->sections) {
      if (sec.offset != sec_cursor || sec.size == 0 ||
          sec.offset + sec.size > analysis->wire_size) {
        ok = false;
        detail = StringPrintf("seed %d bad section id=%u off=%u size=%u", s,
                              sec.id, sec.offset, sec.size);
        break;
      }
      sec_cursor = sec.offset + sec.size;
    }
    if (ok && sec_cursor != analysis->wire_size) {
      ok = false;
      detail = StringPrintf("seed %d sections ended at %u != %u", s, sec_cursor,
                            analysis->wire_size);
      break;
    }

    for (const wasm::FunctionAnalysis& fn : analysis->functions) {
      total_funcs++;
      if (fn.instructions.empty()) {
        ok = false;
        detail =
            StringPrintf("seed %d func #%u has no instructions", s, fn.index);
        break;
      }
      if (fn.instructions[0].offset != fn.code_offset ||
          fn.instructions[0].stack_height != 0) {
        ok = false;
        detail = StringPrintf(
            "seed %d func #%u first inst offset=%u (code=%u) stack_height=%u",
            s, fn.index, fn.instructions[0].offset, fn.code_offset,
            fn.instructions[0].stack_height);
        break;
      }
      // Check strictly rising offsets and exact partition with gaps.
      uint32_t cursor = fn.code_offset;
      size_t gap_idx = 0;
      for (uint32_t i = 0; i < fn.instructions.size(); ++i) {
        while (gap_idx < fn.unreachable_gaps.size() &&
               fn.unreachable_gaps[gap_idx].before_instruction == i) {
          const wasm::UnreachableGap& gap = fn.unreachable_gaps[gap_idx++];
          if (gap.offset != cursor || gap.size == 0) {
            ok = false;
            detail = StringPrintf("seed %d func #%u bad gap at %u (cursor %u)",
                                  s, fn.index, gap.offset, cursor);
            break;
          }
          cursor += gap.size;
        }
        if (!ok) {
          break;
        }
        const wasm::InstructionRecord& inst = fn.instructions[i];
        if (inst.offset != cursor || inst.length == 0 ||
            inst.opcode_name == nullptr || inst.opcode_name[0] == '\0' ||
            strcmp(inst.opcode_name, "invalid opcode") == 0) {
          ok = false;
          detail = StringPrintf(
              "seed %d func #%u inst %u bad offset=%u (cursor=%u) len=%u op=%s",
              s, fn.index, i, inst.offset, cursor, inst.length,
              inst.opcode_name ? inst.opcode_name : "<null>");
          break;
        }
        if (i > 0 && inst.offset <= fn.instructions[i - 1].offset) {
          ok = false;
          detail =
              StringPrintf("seed %d func #%u non-rising offset", s, fn.index);
          break;
        }
        for (const wasm::ValueType& vt : fn.StackBefore(inst)) {
          if (vt.ToString().empty()) {
            ok = false;
            detail =
                StringPrintf("seed %d func #%u empty type text", s, fn.index);
            break;
          }
        }
        if (!ok) {
          break;
        }
        cursor = inst.offset + inst.length;
        total_insts++;
      }
      while (ok && gap_idx < fn.unreachable_gaps.size()) {
        const wasm::UnreachableGap& gap = fn.unreachable_gaps[gap_idx++];
        if (gap.before_instruction != fn.instructions.size() ||
            gap.offset != cursor || gap.size == 0) {
          ok = false;
          detail =
              StringPrintf("seed %d func #%u bad trailing gap", s, fn.index);
          break;
        }
        cursor += gap.size;
      }
      if (ok && cursor != fn.body_offset + fn.body_size) {
        ok = false;
        detail = StringPrintf("seed %d func #%u cursor %u != body end %u", s,
                              fn.index, cursor, fn.body_offset + fn.body_size);
        break;
      }
    }
  }

  checker->Check(
      "wasm typing: RandomWasmModule seeds analyze with rising offsets and "
      "empty first stack",
      ok && total_funcs > 0 && total_insts > 0,
      ok ? StringPrintf("%d modules, %llu funcs, %llu insts", kSeeds,
                        static_cast<unsigned long long>(total_funcs),
                        static_cast<unsigned long long>(total_insts))
         : detail);
}

void CheckDamagedBytes(Checker* checker) {
  const std::vector<uint8_t> good = BuildHandcraftedModule();
  // Copy `good` and replace func #0's `i32.add` with `i64.add` (type error).
  std::vector<uint8_t> bad_type = good;
  bad_type[41] = 0x7c;  // i64.add on two i32 values.
  // Copy `good` and replace func #0's `i32.add` with invalid opcode `0xff`.
  std::vector<uint8_t> bad_op = good;
  bad_op[41] = 0xff;

  const std::vector<std::vector<uint8_t>> cases = {
      {},
      {0x00, 0x61, 0x73},
      {0xff, 0xff, 0xff, 0xff, 0x01, 0x00, 0x00, 0x00},
      std::vector<uint8_t>(good.begin(), good.begin() + 12),
      std::vector<uint8_t>(good.begin(), good.end() - 1),
      bad_type,
      bad_op,
  };

  wasm::TypingManager& mgr = wasm::TypingManager::Instance();
  const uint64_t failures_before = mgr.Stats().failures;
  bool ok = true;
  std::string detail;
  for (size_t i = 0; i < cases.size(); ++i) {
    std::string err;
    std::shared_ptr<const wasm::ModuleAnalysis> res =
        wasm::AnalyzeModule(cases[i], &err);
    if (res != nullptr || err.empty()) {
      ok = false;
      detail = StringPrintf("case %zu returned %s with err='%s'", i,
                            res ? "non-null" : "null", err.c_str());
      break;
    }
  }
  const uint64_t failures_after = mgr.Stats().failures;
  if (ok && failures_after != failures_before + cases.size()) {
    ok = false;
    detail = StringPrintf(
        "failures delta %llu != %zu",
        static_cast<unsigned long long>(failures_after - failures_before),
        cases.size());
  }
  checker->Check(
      "wasm typing: damaged bytes fail cleanly with an error text", ok,
      ok ? StringPrintf("%zu damaged cases rejected", cases.size()) : detail);
}

void CheckCache(Checker* checker) {
  wasm::TypingManager& mgr = wasm::TypingManager::Instance();
  TunableRegistry::Instance().Reset();
  mgr.ClearCache();

  const std::vector<uint8_t> bytes = BuildHandcraftedModule();
  const uint64_t hits_before = mgr.Stats().cache_hits;
  std::string err;
  std::shared_ptr<const wasm::ModuleAnalysis> first =
      wasm::AnalyzeModule(bytes, &err);
  std::shared_ptr<const wasm::ModuleAnalysis> second =
      wasm::AnalyzeModule(bytes, &err);
  const uint64_t hits_after = mgr.Stats().cache_hits;

  bool ok = first != nullptr && second != nullptr &&
            first.get() == second.get() && hits_after == hits_before + 1;
  std::string detail;
  if (!ok) {
    detail = StringPrintf(
        "same_ptr=%d hits_delta=%llu", first.get() == second.get() ? 1 : 0,
        static_cast<unsigned long long>(hits_after - hits_before));
  }

  // Check bounded cache eviction with `wasm.typing.max_cache_entries=2`.
  if (ok) {
    ScopedTunableRestore restore;
    std::string tun_err;
    ok = restore.Set("wasm.typing.max_cache_entries", 2, &tun_err);
    mgr.ClearCache();
    Random r1(901), r2(902), r3(903);
    const std::vector<uint8_t> m1 = RandomWasmModule(r1).bytes;
    const std::vector<uint8_t> m2 = RandomWasmModule(r2).bytes;
    const std::vector<uint8_t> m3 = RandomWasmModule(r3).bytes;
    auto a1 = wasm::AnalyzeModule(m1, &err);
    auto a2 = wasm::AnalyzeModule(m2, &err);
    auto a3 = wasm::AnalyzeModule(m3, &err);
    const uint64_t hits_mid = mgr.Stats().cache_hits;
    auto a3_hit = wasm::AnalyzeModule(m3, &err);
    auto a1_miss = wasm::AnalyzeModule(m1, &err);
    const uint64_t hits_end = mgr.Stats().cache_hits;
    const bool bound_ok =
        a1 != nullptr && a2 != nullptr && a3 != nullptr &&
        a3_hit.get() == a3.get() && a1_miss.get() != a1.get() &&
        hits_end == hits_mid + 1 && mgr.Stats().cache_size <= 2;
    if (!bound_ok) {
      ok = false;
      detail = StringPrintf("cache bound check failed (cache_size=%zu)",
                            mgr.Stats().cache_size);
    }
  }
  // Check byte-bounded cache eviction with `wasm.typing.max_cache_bytes`.
  if (ok) {
    ScopedTunableRestore restore;
    std::string tun_err;
    const std::vector<uint8_t> empty_mod = BuildWasmModuleHeader();
    const std::vector<uint8_t> large_mod =
        BuildSingleFuncWasmModule({0x60, 0x00, 0x00}, []() {
          std::vector<uint8_t> b = {0x00};
          for (int i = 0; i < 64; ++i) {
            b.push_back(0x01);  // nop
          }
          b.push_back(0x0b);
          return b;
        }());
    const uint64_t h0 = mgr.Stats().cache_hits;
    ok = restore.Set("wasm.typing.max_cache_entries", 256, &tun_err) &&
         restore.Set("wasm.typing.max_cache_bytes", 1500, &tun_err);
    mgr.ClearCache();
    auto e1 = wasm::AnalyzeModule(empty_mod, &err);
    auto l1 = wasm::AnalyzeModule(large_mod, &err);
    auto l2 = wasm::AnalyzeModule(large_mod, &err);
    const bool byte_bound_ok =
        e1 != nullptr && l1 != nullptr && l2.get() != l1.get() &&
        mgr.Stats().cache_hits == h0 && mgr.Stats().cache_size <= 1 &&
        restore.Set("wasm.typing.max_cache_bytes", 0, &tun_err) &&
        wasm::AnalyzeModule(empty_mod, &err) != nullptr &&
        mgr.Stats().cache_size == 0;
    if (!byte_bound_ok) {
      ok = false;
      detail = StringPrintf("cache byte bound check failed (cache_size=%zu)",
                            mgr.Stats().cache_size);
    }
  }
  checker->Check("wasm typing: cache returns same result and enforces bound",
                 ok, detail);
}

void CheckBodyValidation(Checker* checker) {
  wasm::TypingManager& mgr = wasm::TypingManager::Instance();
  const std::vector<uint8_t> bytes = BuildHandcraftedModule();
  std::string err;
  std::shared_ptr<const wasm::ModuleAnalysis> analysis =
      wasm::AnalyzeModule(bytes, &err);
  if (analysis == nullptr) {
    checker->Check("wasm typing: body check setup", false, err);
    return;
  }

  const size_t types_before = mgr.CurrentTypeCount();
  const wasm::FunctionAnalysis& f0 = analysis->functions[0];
  const std::span<const uint8_t> orig_body(bytes.data() + f0.body_offset,
                                           f0.body_size);
  const wasm::BodyCheckResult orig_res =
      wasm::CheckFunctionBody(*analysis, f0.index, orig_body);

  // Replacement valid body for `(i32) -> (i32)`: `0 locals, i32.const 42, end`.
  const std::vector<uint8_t> valid_alt = {0x00, 0x41, 0x2a, 0x0b};
  const wasm::BodyCheckResult alt_res =
      wasm::CheckFunctionBody(*analysis, f0.index, valid_alt);

  // Replacement body with a type error: returns `i64` instead of `i32`.
  const std::vector<uint8_t> bad_type_body = {0x00, 0x42, 0x2a, 0x0b};
  const wasm::BodyCheckResult bad_res =
      wasm::CheckFunctionBody(*analysis, f0.index, bad_type_body);

  // Out-of-range function index.
  const wasm::BodyCheckResult oob_res =
      wasm::CheckFunctionBody(*analysis, 99, orig_body);

  const size_t types_after = mgr.CurrentTypeCount();
  const bool ok = orig_res.ok() && alt_res.ok() &&
                  bad_res.status == wasm::BodyCheckStatus::kInvalid &&
                  !bad_res.error.empty() &&
                  oob_res.status == wasm::BodyCheckStatus::kInvalid &&
                  !oob_res.error.empty() && types_after == types_before;
  checker->Check(
      "wasm typing: body check accepts valid bodies, rejects type errors and "
      "adds 0 types",
      ok,
      ok ? StringPrintf("types=%zu (unchanged)", types_after)
         : StringPrintf("orig=%d alt=%d bad=%d oob=%d types=%zu->%zu",
                        static_cast<int>(orig_res.status),
                        static_cast<int>(alt_res.status),
                        static_cast<int>(bad_res.status),
                        static_cast<int>(oob_res.status), types_before,
                        types_after));
}

void CheckLimitAndReset(Checker* checker) {
  wasm::TypingManager& mgr = wasm::TypingManager::Instance();
  TunableRegistry::Instance().Reset();
  mgr.ClearCache();

  // Precondition: no check before this one compiled Wasm through the public
  // API, so `NativeModuleCount()` is 0 and V8 allows a canonicalizer reset.
  const size_t native_count = mgr.NativeModuleCount();
  if (!checker->Check("wasm typing: no native modules before reset check",
                      native_count == 0,
                      StringPrintf("native_modules=%zu", native_count))) {
    return;
  }

  // 1. Limit with reset allowed: trigger a reset, check the stale old result,
  // check that the reset emptied the cache, and check a new analysis works.
  const std::vector<uint8_t> saved_bytes = BuildHandcraftedModule();
  std::string err;
  std::shared_ptr<const wasm::ModuleAnalysis> old_analysis =
      wasm::AnalyzeModule(saved_bytes, &err);
  const uint64_t old_epoch =
      old_analysis != nullptr ? old_analysis->epoch() : 0;
  const uint64_t resets_before = mgr.Stats().resets;

  const size_t small_limit = std::max<size_t>(48, mgr.CurrentTypeCount() + 20);
  ScopedTunableRestore restore;
  std::string tun_err;
  bool tun_ok = restore.Set("wasm.typing.type_limit",
                            static_cast<double>(small_limit), &tun_err) &&
                restore.Set("wasm.typing.allow_reset", 1, &tun_err);

  bool triggered_reset = false;
  for (int s = 5000; tun_ok && s < 5200; ++s) {
    Random rng(static_cast<uint64_t>(s));
    WasmModule m = RandomWasmModule(rng);
    auto a = wasm::AnalyzeModule(m.bytes, &err);
    if (a == nullptr) {
      break;
    }
    if (mgr.Stats().resets > resets_before) {
      triggered_reset = true;
      break;
    }
  }

  bool reset_ok = old_analysis != nullptr && tun_ok && triggered_reset &&
                  mgr.Epoch() > old_epoch;
  std::string reset_detail = err;
  if (reset_ok) {
    // Old result stays readable after reset.
    const bool readable = old_analysis->functions.size() == 3 &&
                          old_analysis->functions[0].instructions.size() == 5 &&
                          old_analysis->epoch() == old_epoch;
    // Body check on old result reports stale.
    const wasm::FunctionAnalysis& old_f0 = old_analysis->functions[0];
    const std::span<const uint8_t> body(saved_bytes.data() + old_f0.body_offset,
                                        old_f0.body_size);
    const wasm::BodyCheckResult stale_res =
        wasm::CheckFunctionBody(*old_analysis, old_f0.index, body);
    // Re-analyzing the old bytes after reset misses the emptied cache and
    // produces a fresh result at the new epoch.
    std::shared_ptr<const wasm::ModuleAnalysis> fresh =
        wasm::AnalyzeModule(saved_bytes, &err);
    const wasm::BodyCheckResult fresh_res =
        fresh != nullptr ? wasm::CheckFunctionBody(*fresh, old_f0.index, body)
                         : wasm::BodyCheckResult{};
    reset_ok = readable && stale_res.stale() && !stale_res.error.empty() &&
               fresh != nullptr && fresh.get() != old_analysis.get() &&
               fresh->epoch() == mgr.Epoch() && fresh_res.ok();
    if (!reset_ok) {
      reset_detail = StringPrintf(
          "readable=%d stale=%d fresh=%d new_ptr=%d fresh_body=%d err=%s",
          readable ? 1 : 0, stale_res.stale() ? 1 : 0, fresh != nullptr ? 1 : 0,
          fresh.get() != old_analysis.get() ? 1 : 0, fresh_res.ok() ? 1 : 0,
          err.c_str());
    }
  }
  checker->Check(
      "wasm typing: limit with reset allowed resets table, marks old result "
      "stale and keeps analyzing",
      reset_ok,
      reset_ok
          ? StringPrintf("epoch %llu -> %llu, resets=%llu",
                         static_cast<unsigned long long>(old_epoch),
                         static_cast<unsigned long long>(mgr.Epoch()),
                         static_cast<unsigned long long>(mgr.Stats().resets))
          : reset_detail);

  // 2. Limit with reset disabled: analysis refuses with a reason.
  // Make sure at least 32 canonical types exist (the tunable minimum).
  if (mgr.CurrentTypeCount() < 32) {
    Random rng(7777);
    WasmModule m = RandomWasmModule(rng);
    wasm::AnalyzeModule(m.bytes, &err);
  }
  const size_t refuse_limit = std::max<size_t>(32, mgr.CurrentTypeCount());
  const uint64_t refusals_before = mgr.Stats().refusals;
  const uint64_t resets_mid = mgr.Stats().resets;
  tun_ok = restore.Set("wasm.typing.type_limit",
                       static_cast<double>(refuse_limit), &tun_err) &&
           restore.Set("wasm.typing.allow_reset", 0, &tun_err);
  mgr.ClearCache();
  Random r_refuse(8888);
  const WasmModule refuse_mod = RandomWasmModule(r_refuse);
  std::string refuse_err;
  auto refused = wasm::AnalyzeModule(refuse_mod.bytes, &refuse_err);
  const bool refuse_ok = tun_ok && refused == nullptr && !refuse_err.empty() &&
                         mgr.Stats().refusals == refusals_before + 1 &&
                         mgr.Stats().resets == resets_mid;
  checker->Check("wasm typing: limit with reset disabled refuses analysis",
                 refuse_ok, refuse_ok ? refuse_err : tun_err);

  // 3. `WithCanonicalizerLock` resets under exclusive lock at `type_limit`
  // when reset is allowed, and refuses without running `fn` when disabled.
  TunableRegistry::Instance().Reset();
  mgr.ClearCache();
  if (mgr.CurrentTypeCount() < 32) {
    Random rng(7778);
    wasm::AnalyzeModule(RandomWasmModule(rng).bytes, &err);
  }
  const size_t lock_limit = std::max<size_t>(32, mgr.CurrentTypeCount());
  const bool lock_tun_reset =
      restore.Set("wasm.typing.type_limit", static_cast<double>(lock_limit),
                  &tun_err) &&
      restore.Set("wasm.typing.allow_reset", 1, &tun_err);
  const uint64_t lock_resets_before = mgr.Stats().resets;
  bool lock_cb_ran = false;
  std::string lock_err;
  const bool lock_reset_ok = mgr.WithCanonicalizerLock(
                                 [&]() {
                                   lock_cb_ran = true;
                                   return true;
                                 },
                                 &lock_err) &&
                             lock_cb_ran &&
                             mgr.Stats().resets == lock_resets_before + 1;

  if (mgr.CurrentTypeCount() < 32) {
    Random rng(7779);
    wasm::AnalyzeModule(RandomWasmModule(rng).bytes, &err);
  }
  const size_t lock_refuse_limit = std::max<size_t>(32, mgr.CurrentTypeCount());
  const bool lock_tun_refuse =
      restore.Set("wasm.typing.type_limit",
                  static_cast<double>(lock_refuse_limit), &tun_err) &&
      restore.Set("wasm.typing.allow_reset", 0, &tun_err);
  const uint64_t lock_refusals_before = mgr.Stats().refusals;
  bool refuse_cb_ran = false;
  std::string lock_refuse_err;
  const bool lock_refuse_ok = !mgr.WithCanonicalizerLock(
                                  [&]() {
                                    refuse_cb_ran = true;
                                    return true;
                                  },
                                  &lock_refuse_err) &&
                              !refuse_cb_ran && !lock_refuse_err.empty() &&
                              mgr.Stats().refusals == lock_refusals_before + 1;

  checker->Check(
      "wasm typing: WithCanonicalizerLock resets or refuses exclusively",
      lock_tun_reset && lock_reset_ok && lock_tun_refuse && lock_refuse_ok,
      StringPrintf("reset=%d refuse=%d err=%s", lock_reset_ok ? 1 : 0,
                   lock_refuse_ok ? 1 : 0, lock_refuse_err.c_str()));
}

void CheckConcurrentThreads(Checker* checker) {
  wasm::TypingManager& mgr = wasm::TypingManager::Instance();
  TunableRegistry::Instance().Reset();
  mgr.ClearCache();

  constexpr size_t kThreads = 8;
  constexpr size_t kModulesPerThread = 24;
  std::vector<std::vector<uint8_t>> pool;
  pool.reserve(kThreads * kModulesPerThread);
  for (size_t i = 0; i < kThreads * kModulesPerThread; ++i) {
    Random rng(static_cast<uint64_t>(20000 + i));
    pool.push_back(RandomWasmModule(rng).bytes);
  }

  // Set a tight limit with reset allowed so concurrent threads exercise both
  // shared-lock decoding, cache hits and exclusive-lock resets together.
  const size_t conc_limit = std::max<size_t>(120, mgr.CurrentTypeCount() + 60);
  ScopedTunableRestore restore;
  std::string tun_err;
  const bool tun_ok = restore.Set("wasm.typing.type_limit",
                                  static_cast<double>(conc_limit), &tun_err) &&
                      restore.Set("wasm.typing.allow_reset", 1, &tun_err);

  std::atomic<size_t> ready{0};
  std::atomic<bool> go{false};
  std::atomic<int> errors{0};
  std::atomic<uint64_t> analyzed{0};
  std::vector<std::string> thread_errors(kThreads);
  std::vector<std::thread> workers;
  workers.reserve(kThreads);

  for (size_t t = 0; t < kThreads; ++t) {
    workers.emplace_back([&, t] {
      ready.fetch_add(1, std::memory_order_release);
      while (!go.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      for (size_t iter = 0; iter < kModulesPerThread * 2; ++iter) {
        // Mix per-thread modules with shared modules across threads.
        const size_t idx =
            (iter % 2 == 0)
                ? (t * kModulesPerThread + (iter / 2) % kModulesPerThread)
                : ((iter / 2) % kModulesPerThread);
        const std::vector<uint8_t>& bytes = pool[idx];
        std::string err;
        std::shared_ptr<const wasm::ModuleAnalysis> a =
            wasm::AnalyzeModule(bytes, &err);
        if (a == nullptr) {
          if (errors.fetch_add(1, std::memory_order_relaxed) == 0) {
            thread_errors[t] =
                StringPrintf("thread %zu iter %zu: %s", t, iter, err.c_str());
          }
          return;
        }
        analyzed.fetch_add(1, std::memory_order_relaxed);
        if (!a->functions.empty()) {
          const wasm::FunctionAnalysis& fn = a->functions[0];
          const std::span<const uint8_t> body(bytes.data() + fn.body_offset,
                                              fn.body_size);
          const wasm::BodyCheckResult check =
              wasm::CheckFunctionBody(*a, fn.index, body);
          // Concurrent resets can mark a result stale, which is valid.
          if (check.status == wasm::BodyCheckStatus::kInvalid) {
            if (errors.fetch_add(1, std::memory_order_relaxed) == 0) {
              thread_errors[t] = StringPrintf(
                  "thread %zu body check failed: %s", t, check.error.c_str());
            }
            return;
          }
        }
      }
    });
  }

  while (ready.load(std::memory_order_acquire) < kThreads) {
    std::this_thread::yield();
  }
  go.store(true, std::memory_order_release);
  for (std::thread& w : workers) {
    w.join();
  }

  std::string first_err;
  for (const std::string& e : thread_errors) {
    if (!e.empty()) {
      first_err = e;
      break;
    }
  }
  const wasm::TypingStats stats = mgr.Stats();
  const uint64_t expected_total =
      static_cast<uint64_t>(kThreads) * kModulesPerThread * 2;
  checker->Check(
      "wasm typing: 8 threads analyze concurrently without error",
      tun_ok && errors.load() == 0 && analyzed.load() == expected_total,
      errors.load() == 0
          ? StringPrintf("%llu analyses, %llu cache hits, %llu resets",
                         static_cast<unsigned long long>(analyzed.load()),
                         static_cast<unsigned long long>(stats.cache_hits),
                         static_cast<unsigned long long>(stats.resets))
          : first_err);
}

void CheckModuleInterfaceMetadata(Checker* checker) {
  // Hand-crafted module with 5 imports (func, table, memory, global, tag),
  // 1 defined function, 5 matching exports, and 1 custom section `"meta"`.
  const std::vector<uint8_t> bytes = {
      0x00,
      0x61,
      0x73,
      0x6d,
      0x01,
      0x00,
      0x00,
      0x00,
      // Type section: type 0 `(i32) -> (i32)`, type 1 `(i32) -> ()`.
      0x01,
      0x0a,
      0x02,
      0x60,
      0x01,
      0x7f,
      0x01,
      0x7f,
      0x60,
      0x01,
      0x7f,
      0x00,
      // Import section: 5 imports from `"env"`.
      0x02,
      0x30,
      0x05,
      0x03,
      0x65,
      0x6e,
      0x76,
      0x01,
      0x66,
      0x00,
      0x00,
      0x03,
      0x65,
      0x6e,
      0x76,
      0x01,
      0x74,
      0x01,
      0x70,
      0x01,
      0x02,
      0x05,
      0x03,
      0x65,
      0x6e,
      0x76,
      0x01,
      0x6d,
      0x02,
      0x01,
      0x01,
      0x04,
      0x03,
      0x65,
      0x6e,
      0x76,
      0x01,
      0x67,
      0x03,
      0x7f,
      0x01,
      0x03,
      0x65,
      0x6e,
      0x76,
      0x01,
      0x65,
      0x04,
      0x00,
      0x01,
      // Function section: defined func #1 uses type 0.
      0x03,
      0x02,
      0x01,
      0x00,
      // Export section: `"ef"`, `"et"`, `"em"`, `"eg"`, `"ee"`.
      0x07,
      0x1a,
      0x05,
      0x02,
      0x65,
      0x66,
      0x00,
      0x01,
      0x02,
      0x65,
      0x74,
      0x01,
      0x00,
      0x02,
      0x65,
      0x6d,
      0x02,
      0x00,
      0x02,
      0x65,
      0x67,
      0x03,
      0x00,
      0x02,
      0x65,
      0x65,
      0x04,
      0x00,
      // Code section: func #1 returns param 0.
      0x0a,
      0x06,
      0x01,
      0x04,
      0x00,
      0x20,
      0x00,
      0x0b,
      // Custom section `"meta"` with 2 payload bytes.
      0x00,
      0x07,
      0x04,
      0x6d,
      0x65,
      0x74,
      0x61,
      0x01,
      0x02,
  };
  std::string err;
  std::shared_ptr<const wasm::ModuleAnalysis> a =
      wasm::AnalyzeModule(bytes, &err);
  bool ok = a != nullptr && a->imports.size() == 5 && a->exports.size() == 5 &&
            a->custom_section_names.size() == 1 &&
            a->custom_section_names[0] == "meta";
  if (ok) {
    using K = wasm::ImportExportKind;
    ok = a->imports[0].module_name == "env" &&
         a->imports[0].field_name == "f" &&
         a->imports[0].kind == K::kFunction && a->imports[0].index == 0 &&
         a->imports[1].field_name == "t" && a->imports[1].kind == K::kTable &&
         a->imports[1].index == 0 && a->imports[2].field_name == "m" &&
         a->imports[2].kind == K::kMemory && a->imports[2].index == 0 &&
         a->imports[3].field_name == "g" && a->imports[3].kind == K::kGlobal &&
         a->imports[3].index == 0 && a->imports[4].field_name == "e" &&
         a->imports[4].kind == K::kTag && a->imports[4].index == 0;
  }
  if (ok) {
    using K = wasm::ImportExportKind;
    ok = a->exports[0].name == "ef" && a->exports[0].kind == K::kFunction &&
         a->exports[0].index == 1 && a->exports[1].name == "et" &&
         a->exports[1].kind == K::kTable && a->exports[1].index == 0 &&
         a->exports[2].name == "em" && a->exports[2].kind == K::kMemory &&
         a->exports[2].index == 0 && a->exports[3].name == "eg" &&
         a->exports[3].kind == K::kGlobal && a->exports[3].index == 0 &&
         a->exports[4].name == "ee" && a->exports[4].kind == K::kTag &&
         a->exports[4].index == 0;
  }
  if (ok) {
    ok = a->memories.size() == 1 && a->memories[0].initial_pages == 1 &&
         a->memories[0].has_maximum_pages &&
         a->memories[0].maximum_pages == 4 && a->memories[0].is_imported &&
         a->tables.size() == 1 && a->tables[0].initial_size == 2 &&
         a->tables[0].has_maximum_size && a->tables[0].maximum_size == 5 &&
         a->tables[0].is_imported && a->globals.size() == 1 &&
         a->globals[0].is_imported && a->globals[0].mut &&
         a->DefinedFunction(0) == nullptr &&
         a->DefinedFunction(1) == &a->functions[0] &&
         a->DefinedFunction(2) == nullptr;
  }

  // Check consistency on 16 random modules.
  for (uint64_t seed = 1; ok && seed <= 16; ++seed) {
    Random rng(seed);
    WasmModule m = RandomWasmModule(rng);
    auto ra = wasm::AnalyzeModule(m.bytes, &err);
    if (ra == nullptr || ra->imports.size() != ra->num_imports) {
      ok = false;
      break;
    }
    for (const wasm::ExportInfo& exp : ra->exports) {
      if (exp.name.empty()) {
        ok = false;
        break;
      }
      if (exp.kind == wasm::ImportExportKind::kFunction &&
          exp.index >= ra->num_functions) {
        ok = false;
        break;
      }
    }
  }
  checker->Check(
      "wasm typing: records imports, exports, memory/table limits and custom "
      "section names",
      ok,
      ok ? "5 imports, 5 exports, limits and custom section verified"
         : (err.empty() ? "metadata mismatch" : err));
}

}  // namespace

void CheckRecGroupScanner(Checker* checker) {
  auto encode_u32 = [](uint32_t v, std::vector<uint8_t>* out) {
    do {
      uint8_t b = v & 0x7fu;
      v >>= 7;
      if (v != 0) {
        b |= 0x80u;
      }
      out->push_back(b);
    } while (v != 0);
  };
  auto build_module_with_type_payload = [&](const std::vector<uint8_t>& sec) {
    std::vector<uint8_t> mod = {0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00};
    mod.push_back(0x01);
    encode_u32(static_cast<uint32_t>(sec.size()), &mod);
    mod.insert(mod.end(), sec.begin(), sec.end());
    return mod;
  };

  // Positive case covers complex type encodings. It includes a singleton func,
  // a shared group, an open supertype, a descriptor pair and a continuation.
  const std::vector<uint8_t> complex_type_payload = {
      0x05,  // 5 Type-section entries -> 8 types total:
      // #0: implicit singleton final func () -> ()
      0x60,
      0x00,
      0x00,
      // #1: explicit rec group of 2:
      //   type 1: sub final shared struct (i32 mut)
      //   type 2: final shared array (mut i8)
      0x4e,
      0x02,
      0x4f,
      0x00,
      0x65,
      0x5f,
      0x01,
      0x7f,
      0x01,
      0x65,
      0x5e,
      0x78,
      0x01,
      // #2: explicit rec group of 2:
      //   type 3: sub extensible () struct ()
      //   type 4: sub final (3) struct (i32 imm)
      0x4e,
      0x02,
      0x50,
      0x00,
      0x5f,
      0x00,
      0x4f,
      0x01,
      0x03,
      0x5f,
      0x01,
      0x7f,
      0x00,
      // #3: explicit rec group of 2:
      //   type 5: sub final () descriptor 6 struct ()
      //   type 6: sub final () describes 5 struct ()
      0x4e,
      0x02,
      0x4f,
      0x00,
      0x4d,
      0x06,
      0x5f,
      0x00,
      0x4f,
      0x00,
      0x4c,
      0x05,
      0x5f,
      0x00,
      // #4: implicit singleton final cont 0
      0x5d,
      0x00,
  };
  const std::vector<uint8_t> valid_mod =
      build_module_with_type_payload(complex_type_payload);
  std::string aerr;
  auto analysis = wasm::AnalyzeModule(valid_mod, &aerr);
  bool ok = analysis != nullptr && analysis->num_types == 8 &&
            analysis->rec_groups.size() == 5;
  if (ok) {
    const auto& g = analysis->rec_groups;
    const auto& t = analysis->types;
    ok = g[0].start == 0 && g[0].count == 1 && !g[0].explicit_rec &&
         g[1].start == 1 && g[1].count == 2 && g[1].explicit_rec &&
         g[2].start == 3 && g[2].count == 2 && g[2].explicit_rec &&
         g[3].start == 5 && g[3].count == 2 && g[3].explicit_rec &&
         g[4].start == 7 && g[4].count == 1 && !g[4].explicit_rec &&
         t.size() == 8 && t[1].is_shared && t[2].is_shared &&
         t[2].kind == wasm::TypeDefKind::kArray && !t[3].is_final &&
         t[4].supertype == 3 && t[5].has_descriptor &&
         t[5].descriptor_index == 6 && t[6].is_descriptor &&
         t[6].describes_index == 5 && t[7].kind == wasm::TypeDefKind::kCont &&
         t[7].cont_sig_index == 0;
  }

  // Negative cases: malformed encodings return false cleanly without fallback.
  auto expect_scan_fail = [&](uint32_t num_types,
                              const std::vector<uint8_t>& wire,
                              const char* label) {
    std::vector<wasm::SectionInfo> secs;
    if (wire.size() > 10 && wire[8] == 1) {
      wasm::SectionInfo s;
      s.id = 1;
      s.offset = 8;
      s.size = static_cast<uint32_t>(wire.size() - 8);
      s.payload_offset = 10;
      s.payload_size = static_cast<uint32_t>(wire.size() - 10);
      secs.push_back(s);
    }
    std::vector<wasm::RecGroupInfo> groups = {wasm::RecGroupInfo{99, 1, false}};
    std::vector<wasm::detail::DecodedTypeHeader> hdrs = {
        wasm::detail::DecodedTypeHeader{}};
    std::string err;
    const bool parsed = wasm::detail::ScanTypeSectionRecGroups(
        wire, secs, num_types, &groups, &hdrs, &err);
    if (parsed || !groups.empty() || !hdrs.empty() || err.empty()) {
      ok = false;
      aerr =
          StringPrintf("%s: parsed=%d groups=%zu hdrs=%zu err=%s", label,
                       parsed ? 1 : 0, groups.size(), hdrs.size(), err.c_str());
    }
  };

  expect_scan_fail(1, {0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00},
                   "missing-type-sec");
  expect_scan_fail(1, build_module_with_type_payload({0x01, 0x7f}),
                   "unknown-base-code");
  expect_scan_fail(1,
                   build_module_with_type_payload(
                       {0x01, 0x50, 0x02, 0x00, 0x00, 0x60, 0x00, 0x00}),
                   "too-many-supertypes");
  expect_scan_fail(
      3, build_module_with_type_payload({0x01, 0x4e, 0x03, 0x60, 0x00, 0x00}),
      "truncated-rec-group");
  expect_scan_fail(
      1, build_module_with_type_payload({0x01, 0x60, 0x00, 0x00, 0x00}),
      "trailing-bytes");
  expect_scan_fail(
      1, build_module_with_type_payload({0x01, 0x4d, 0x00, 0x60, 0x00, 0x00}),
      "descriptor-on-func");
  expect_scan_fail(0, build_module_with_type_payload({0x01, 0x60, 0x00, 0x00}),
                   "zero-types-with-entries");

  checker->Check(
      "wasm typing: ScanTypeSectionRecGroups validates complex recgroups and "
      "rejects malformed encodings",
      ok, ok ? "5 recgroups, 8 types matched; 7 malformed rejected" : aerr);
}

void CheckRecGroupMismatchFailsWithoutFatal(Checker* checker) {
  wasm::TypingManager& mgr = wasm::TypingManager::Instance();
  mgr.ClearCache();
  const std::vector<uint8_t> mod = BuildHandcraftedModule();
  std::shared_ptr<Program> prog = WrapWasmBytesProgram(mod);
  std::unique_ptr<MutatorSet> mutators = MutatorSet::CreateDefault();
  std::unique_ptr<GeneratorSet> generators = GeneratorSet::CreateDefault();
  const Environment& env = Environment::Default();

  const uint64_t fails_before = mgr.Stats().failures;
  const size_t cache_before = mgr.Stats().cache_size;
  std::string mismatch_err;
  bool mutators_skipped = true;
  std::shared_ptr<const wasm::ModuleAnalysis> failed_analysis;
  {
    wasm::detail::ScopedForceRecGroupMismatchForTest force_mismatch;
    failed_analysis = wasm::AnalyzeModule(mod, &mismatch_err);
    for (const char* name : {"WasmInsert"}) {
      Mutator* mut = mutators != nullptr ? mutators->Find(name) : nullptr;
      if (mut == nullptr || prog == nullptr) {
        mutators_skipped = false;
        break;
      }
      Random rng(777);
      std::string detail;
      if (ApplyMutation(*mut, *prog, nullptr, rng, env, *generators, 1,
                        &detail) != nullptr) {
        mutators_skipped = false;
      }
    }
  }
  const uint64_t fails_after = mgr.Stats().failures;
  const size_t cache_after = mgr.Stats().cache_size;

  std::string ok_err;
  auto recovered = wasm::AnalyzeModule(mod, &ok_err);
  const bool ok = prog != nullptr && failed_analysis == nullptr &&
                  mismatch_err.find("type section analysis unsupported") !=
                      std::string::npos &&
                  fails_after == fails_before + 2 &&
                  cache_after == cache_before && mutators_skipped &&
                  recovered != nullptr && ok_err.empty();
  checker->Check(
      "wasm typing: Type section scan mismatch counts failure without Fatal",
      ok,
      ok ? mismatch_err
         : StringPrintf(
               "failed=%d err=%s dfail=%llu mut_skip=%d rec=%d",
               failed_analysis == nullptr ? 1 : 0, mismatch_err.c_str(),
               static_cast<unsigned long long>(fails_after - fails_before),
               mutators_skipped ? 1 : 0, recovered != nullptr ? 1 : 0));
}

void CheckStackPoolBudget(Checker* checker) {
  wasm::TypingManager& mgr = wasm::TypingManager::Instance();
  mgr.ClearCache();
  // Staircase stack depth 32000 (32000 pushes and 32000 drops). Naive
  // stack_pool storage would exceed 1e9 entries (~8 GB) without budgeting.
  constexpr size_t kDepth = 32000;
  std::vector<uint8_t> body;
  body.reserve(1 + kDepth * 3 + 1);
  body.push_back(0x00);
  for (size_t i = 0; i < kDepth; ++i) {
    body.push_back(0x41);
    body.push_back(0x00);
  }
  for (size_t i = 0; i < kDepth; ++i) {
    body.push_back(0x1a);
  }
  body.push_back(0x0b);
  const std::vector<uint8_t> bytes =
      BuildSingleFuncWasmModule({0x60, 0x00, 0x00}, body);

  const uint64_t pool_ref_before = mgr.Stats().refusals;
  const uint64_t pool_fail_before = mgr.Stats().failures;
  std::string err;
  std::shared_ptr<const wasm::ModuleAnalysis> analysis =
      wasm::AnalyzeModule(bytes, &err);
  const bool aborted = analysis == nullptr && !err.empty() &&
                       err.find("budget") != std::string::npos &&
                       mgr.Stats().refusals == pool_ref_before + 1 &&
                       mgr.Stats().failures == pool_fail_before;

  // A wide stack (1400 pushes, 4000 nops, 1400 drops) fits in the pool
  // budget (~980k entries). It hits the work budget and counts as a refusal.
  std::vector<uint8_t> wide_nop_body;
  wide_nop_body.push_back(0x00);
  for (size_t i = 0; i < 1400; ++i) {
    wide_nop_body.push_back(0x41);
    wide_nop_body.push_back(0x00);
  }
  for (size_t i = 0; i < 4000; ++i) {
    wide_nop_body.push_back(0x01);  // nop
  }
  for (size_t i = 0; i < 1400; ++i) {
    wide_nop_body.push_back(0x1a);
  }
  wide_nop_body.push_back(0x0b);
  const uint64_t work_ref_before = mgr.Stats().refusals;
  const uint64_t work_fail_before = mgr.Stats().failures;
  std::string wide_err;
  auto wide_res = wasm::AnalyzeModule(
      BuildSingleFuncWasmModule({0x60, 0x00, 0x00}, wide_nop_body), &wide_err);
  const bool wide_aborted = wide_res == nullptr &&
                            wide_err.find("work budget") != std::string::npos &&
                            mgr.Stats().refusals == work_ref_before + 1 &&
                            mgr.Stats().failures == work_fail_before;

  // A 1000-element `array.new_fixed` push sequence fits inside the module-wide
  // budget (~500k pool entries) without any per-function byte-length cap.
  std::vector<uint8_t> arr1000_mod = BuildWasmModuleHeader();
  AppendWasmSection(&arr1000_mod, wasm::kSectionType,
                    {0x02, 0x5e, 0x7f, 0x00, 0x60, 0x00, 0x00});
  AppendWasmSection(&arr1000_mod, wasm::kSectionFunction, {0x01, 0x01});
  std::vector<uint8_t> arr1000_body;
  arr1000_body.reserve(1 + 2000 + 7);
  arr1000_body.push_back(0x00);
  for (size_t i = 0; i < 1000; ++i) {
    arr1000_body.push_back(0x41);
    arr1000_body.push_back(0x00);
  }
  arr1000_body.push_back(0xfb);
  arr1000_body.push_back(0x08);  // array.new_fixed
  arr1000_body.push_back(0x00);
  arr1000_body.push_back(0xe8);
  arr1000_body.push_back(0x07);  // 1000 in U32LEB
  arr1000_body.push_back(0x1a);  // drop
  arr1000_body.push_back(0x0b);  // end
  std::vector<uint8_t> arr1000_code = {0x01};
  AppendWasmCodeBody(&arr1000_code, arr1000_body);
  AppendWasmSection(&arr1000_mod, wasm::kSectionCode, arr1000_code);
  std::string arr_err;
  auto arr1000_res = wasm::AnalyzeModule(arr1000_mod, &arr_err);
  const bool arr1000_ok =
      arr1000_res != nullptr && arr1000_res->functions.size() == 1;

  // Check `wasm.typing.max_stack_pool_entries` tunable refusal at a small cap.
  std::vector<uint8_t> med_body;
  med_body.push_back(0x00);
  for (size_t i = 0; i < 300; ++i) {
    med_body.push_back(0x41);
    med_body.push_back(0x00);
  }
  for (size_t i = 0; i < 300; ++i) {
    med_body.push_back(0x1a);
  }
  med_body.push_back(0x0b);
  const std::vector<uint8_t> med_mod =
      BuildSingleFuncWasmModule({0x60, 0x00, 0x00}, med_body);
  mgr.ClearCache();
  std::string tun_err;
  auto med_ok = wasm::AnalyzeModule(med_mod, &err);
  ScopedTunableRestore restore;
  mgr.ClearCache();
  std::string small_cap_err;
  const bool small_cap_aborted =
      restore.Set("wasm.typing.max_stack_pool_entries", 512, &tun_err) &&
      wasm::AnalyzeModule(med_mod, &small_cap_err) == nullptr &&
      small_cap_err.find("budget") != std::string::npos;

  checker->Check(
      "wasm typing: huge operand stack pool aborts cleanly within budget",
      aborted && wide_aborted && arr1000_ok && med_ok != nullptr &&
          small_cap_aborted,
      StringPrintf("pool=%d work=%d arr1k=%d med=%d small=%d (%s)",
                   aborted ? 1 : 0, wide_aborted ? 1 : 0, arr1000_ok ? 1 : 0,
                   med_ok != nullptr ? 1 : 0, small_cap_aborted ? 1 : 0,
                   arr_err.c_str()));
}

void CheckControlCallGraphSubtypingAndBuiltins(Checker* checker) {
  // 1. Direct loop-control slicing, nested loops, protected locals/globals,
  //    live frame feeds, and `i32.atomic.wait` timeout protection.
  std::vector<uint8_t> ctrl_mod = BuildWasmModuleHeader();
  // Types: (0) () -> ()
  AppendWasmSection(&ctrl_mod, wasm::kSectionType, {0x01, 0x60, 0x00, 0x00});
  // Functions: func 0..2 all type 0
  AppendWasmSection(&ctrl_mod, wasm::kSectionFunction,
                    {0x03, 0x00, 0x00, 0x00});
  // Memory: 1 shared memory (min 1, max 1) for `memory.atomic.wait32`.
  AppendWasmSection(&ctrl_mod, wasm::kSectionMemory, {0x01, 0x03, 0x01, 0x01});
  // Global 0: mut i32 = 3 (used in loop condition). Global 1: mut i32 = 0.
  AppendWasmSection(
      &ctrl_mod, wasm::kSectionGlobal,
      {0x02, 0x7f, 0x01, 0x41, 0x03, 0x0b, 0x7f, 0x01, 0x41, 0x00, 0x0b});
  std::vector<uint8_t> ctrl_code = {0x03};
  // func 0 uses local 0 (i32), an unrelated dead calc, and a counted loop
  // reading local 0 and global 0 across the condition test.
  AppendWasmCodeBody(
      &ctrl_code,
      {0x01, 0x01, 0x7f,              // 1 local i32
       0x41, 0x09, 0x1a,              // `i32.const 9` and `drop` (unprotected)
       0x41, 0x02, 0x21, 0x00,        // `i32.const 2` and `local.set 0`
       0x03, 0x40,                    // loop
       0x41, 0x01, 0x20, 0x00, 0x6b,  // `i32.const 1`, `local.get 0`, `i32.sub`
       0x22, 0x00,                    // `local.tee 0` (`frame_feeds` check)
       0x23, 0x00, 0x6a,              // `global.get 0` and `i32.add`
       0x41, 0x00, 0x49,              // `i32.const 0` and `i32.lt_u`
       0x0d, 0x00,                    // br_if 0
       0x0b,                          // end loop
       0x0b});                        // end func
  // func 1: unguarded infinite loop (`loop br 0 end`).
  AppendWasmCodeBody(
      &ctrl_code, {0x00, 0x03, 0x40, 0x41, 0x01, 0x1a, 0x0c, 0x00, 0x0b, 0x0b});
  // func 2: `memory.atomic.wait32` timeout producer protection (`i64.const 5`).
  AppendWasmCodeBody(&ctrl_code, {0x00, 0x41, 0x00, 0x41, 0x00, 0x42, 0x05,
                                  0xfe, 0x01, 0x02, 0x00, 0x1a, 0x0b});
  AppendWasmSection(&ctrl_mod, wasm::kSectionCode, ctrl_code);

  std::string ctrl_err;
  auto ctrl_res = wasm::AnalyzeModule(ctrl_mod, &ctrl_err);
  std::string err;
  bool ctrl_ok = ctrl_res != nullptr && ctrl_res->functions.size() == 3 &&
                 ctrl_res->globals.size() == 2;
  if (ctrl_ok) {
    const auto& f0 = ctrl_res->functions[0];
    const auto& f1 = ctrl_res->functions[1];
    const auto& f2 = ctrl_res->functions[2];
    const bool unrelated_free = !f0.instructions[0].protected_loop_control &&
                                !f0.instructions[1].protected_loop_control;
    const bool local_global_prot =
        !f0.protected_locals.empty() && f0.protected_locals[0] == 1 &&
        ctrl_res->globals[0].is_protected_loop_control &&
        !ctrl_res->globals[1].is_protected_loop_control;
    bool saw_frame_feed = false;
    bool saw_top_feed = false;
    for (const wasm::InstructionRecord& inst : f0.instructions) {
      saw_frame_feed |= inst.frame_feeds_loop_control;
      saw_top_feed |= inst.top_feeds_loop_control;
    }
    // `br 0` skips trailing `end`s into an unreachable gap, leaving 4 insts.
    const bool inf_loop_prot = f1.instructions.size() == 4 &&
                               f1.instructions[0].protected_loop_control &&
                               f1.instructions[1].protected_loop_control &&
                               f1.instructions[2].protected_loop_control &&
                               f1.instructions[3].protected_loop_control;
    const bool wait_timeout_prot = f2.instructions.size() >= 4 &&
                                   !f2.instructions[0].protected_loop_control &&
                                   f2.instructions[2].protected_loop_control;
    ctrl_ok = unrelated_free && local_global_prot && saw_frame_feed &&
              saw_top_feed && inf_loop_prot && wait_timeout_prot;
    if (!ctrl_ok) {
      ctrl_err = StringPrintf(
          "unrel=%d lg=%d frm=%d top=%d inf=%d(n=%zu) wait=%d",
          unrelated_free ? 1 : 0, local_global_prot ? 1 : 0,
          saw_frame_feed ? 1 : 0, saw_top_feed ? 1 : 0, inf_loop_prot ? 1 : 0,
          f1.instructions.size(), wait_timeout_prot ? 1 : 0);
    }
  }

  // Nested loops keep `br 0` in the inner loop while another branch exits to
  // the outer loop (`br_if 1` or `if { br 2 }`). Leave the unrelated prefix
  // (`i32.const 9; drop`) unprotected.
  std::vector<uint8_t> outer_exit_mod = BuildWasmModuleHeader();
  AppendWasmSection(&outer_exit_mod, wasm::kSectionType,
                    {0x01, 0x60, 0x00, 0x00});
  AppendWasmSection(&outer_exit_mod, wasm::kSectionFunction,
                    {0x02, 0x00, 0x00});
  std::vector<uint8_t> outer_exit_code = {0x02};
  AppendWasmCodeBody(&outer_exit_code,
                     {0x00, 0x03, 0x40, 0x03, 0x40, 0x41, 0x09, 0x1a, 0x41,
                      0x01, 0x0d, 0x01, 0x0c, 0x00, 0x0b, 0x0b, 0x0b});
  AppendWasmCodeBody(&outer_exit_code,
                     {0x00, 0x02, 0x40, 0x03, 0x40, 0x41, 0x01, 0x0d, 0x01,
                      0x03, 0x40, 0x41, 0x09, 0x1a, 0x41, 0x01, 0x04, 0x40,
                      0x0c, 0x02, 0x0b, 0x0c, 0x00, 0x0b, 0x0b, 0x0b, 0x0b});
  AppendWasmSection(&outer_exit_mod, wasm::kSectionCode, outer_exit_code);
  auto outer_exit_res = wasm::AnalyzeModule(outer_exit_mod, &err);
  bool outer_exit_ok =
      outer_exit_res != nullptr && outer_exit_res->functions.size() == 2;
  if (outer_exit_ok) {
    const auto& of0 = outer_exit_res->functions[0];
    const auto& of1 = outer_exit_res->functions[1];
    outer_exit_ok = of0.instructions.size() == 7 &&
                    !of0.instructions[2].protected_loop_control &&
                    !of0.instructions[3].protected_loop_control &&
                    of0.instructions[5].protected_loop_control &&
                    of1.instructions.size() >= 12 &&
                    !of1.instructions[5].protected_loop_control &&
                    !of1.instructions[6].protected_loop_control &&
                    of1.instructions[8].protected_loop_control &&
                    of1.instructions[9].protected_loop_control;
  }

  // 2. Deep nested loops + large type section (>1024 canonical types).
  std::vector<uint8_t> deep_loop_body = {0x01, 0x01, 0x7f};  // 1 local i32
  for (int i = 0; i < 600; ++i) {
    deep_loop_body.push_back(0x03);  // loop
    deep_loop_body.push_back(0x40);
  }
  for (int i = 0; i < 600; ++i) {
    deep_loop_body.push_back(0x20);  // local.get 0
    deep_loop_body.push_back(0x00);
    deep_loop_body.push_back(0x0d);  // br_if 0
    deep_loop_body.push_back(0x00);
    deep_loop_body.push_back(0x0b);  // end
  }
  deep_loop_body.push_back(0x0b);
  auto deep_res = wasm::AnalyzeModule(
      BuildSingleFuncWasmModule({0x60, 0x00, 0x00}, deep_loop_body), &err);
  const bool deep_ok =
      deep_res != nullptr && deep_res->functions.size() == 1 &&
      deep_res->functions[0].instructions.size() > 2400 &&
      deep_res->functions[0].instructions[600].loop_depth == 600;

  // Build a module with 1200 canonical types above the small-module bound
  // for the exclusive path. Also check capacity refusal at
  // `kMaxCanonicalTypes`.
  std::vector<uint8_t> big_types_mod = BuildWasmModuleHeader();
  std::vector<uint8_t> big_type_sec;
  wasm::EncodeU32Leb(1, &big_type_sec);
  big_type_sec.push_back(0x4e);
  wasm::EncodeU32Leb(1200, &big_type_sec);
  for (uint32_t i = 0; i < 1200; ++i) {
    big_type_sec.push_back(0x60);
    big_type_sec.push_back(0x00);
    big_type_sec.push_back(0x00);
  }
  AppendWasmSection(&big_types_mod, wasm::kSectionType, big_type_sec);
  auto big_types_ok_res = wasm::AnalyzeModule(big_types_mod, &err);

  std::vector<uint8_t> huge_cap_mod = BuildWasmModuleHeader();
  std::vector<uint8_t> huge_type_sec;
  wasm::EncodeU32Leb(1, &huge_type_sec);
  huge_type_sec.push_back(0x4e);
  wasm::EncodeU32Leb(2000000, &huge_type_sec);
  huge_type_sec.reserve(huge_type_sec.size() + 4000000);
  for (uint32_t i = 0; i < 2000000; ++i) {
    huge_type_sec.push_back(0x5f);  // empty struct
    huge_type_sec.push_back(0x00);
  }
  AppendWasmSection(&huge_cap_mod, wasm::kSectionType, huge_type_sec);
  const uint64_t cap_failures_before =
      wasm::TypingManager::Instance().Stats().failures;
  std::string huge_cap_err;
  auto huge_cap_res = wasm::AnalyzeModule(huge_cap_mod, &huge_cap_err);

  // Large type sections (>1024 entries) with malformed bytes after 1100 valid
  // entries must fail cleanly via V8's decoder without crashing.
  auto make_bad_large_types = [](std::vector<uint8_t> tail) {
    std::vector<uint8_t> mod = BuildWasmModuleHeader();
    std::vector<uint8_t> sec;
    wasm::EncodeU32Leb(1101, &sec);
    for (uint32_t i = 0; i < 1100; ++i) {
      sec.push_back(0x60);
      sec.push_back(0x00);
      sec.push_back(0x00);
    }
    sec.insert(sec.end(), tail.begin(), tail.end());
    AppendWasmSection(&mod, wasm::kSectionType, sec);
    return mod;
  };
  std::string bad_heap_err;
  std::string trunc_rec_err;
  std::string trunc_leb_err;
  auto bad_heap_res = wasm::AnalyzeModule(
      make_bad_large_types({0x60, 0x01, 0x63, 0x7f, 0x00}), &bad_heap_err);
  auto trunc_rec_res = wasm::AnalyzeModule(
      make_bad_large_types({0x4e, 0x05, 0x60, 0x00, 0x00}), &trunc_rec_err);
  auto trunc_leb_res =
      wasm::AnalyzeModule(make_bad_large_types({0x60, 0x80}), &trunc_leb_err);
  const bool big_types_ok =
      big_types_ok_res != nullptr && big_types_ok_res->num_types == 1200 &&
      huge_cap_res == nullptr && !huge_cap_err.empty() &&
      wasm::TypingManager::Instance().Stats().failures >=
          cap_failures_before + 1 &&
      bad_heap_res == nullptr && !bad_heap_err.empty() &&
      trunc_rec_res == nullptr && !trunc_rec_err.empty() &&
      trunc_leb_res == nullptr && !trunc_leb_err.empty();

  // 3. Call graph, builtins, table slots, DefinedFunction /
  // FindDefinedFunction.
  std::vector<uint8_t> cg_mod = BuildWasmModuleHeader();
  // Types: (0) () -> (), (1) (externref) -> i32, (2) (externref) -> ()
  AppendWasmSection(&cg_mod, wasm::kSectionType,
                    {0x03, 0x60, 0x00, 0x00, 0x60, 0x01, 0x6f, 0x01, 0x7f, 0x60,
                     0x01, 0x6f, 0x00});
  // Imports: func 0 `"wasm:js-string" "length"` (pure),
  //          func 1 `"wasm:js-prototypes" "configureAll"` (not pure) -> skip,
  //          use regular `"env" "f"` for func 1 (untrusted).
  auto push_name = [](std::string_view s, std::vector<uint8_t>* out) {
    out->push_back(static_cast<uint8_t>(s.size()));
    out->insert(out->end(), s.begin(), s.end());
  };
  std::vector<uint8_t> imp_sec = {0x02};
  push_name("wasm:js-string", &imp_sec);
  push_name("length", &imp_sec);
  imp_sec.push_back(0x00);
  imp_sec.push_back(0x01);
  push_name("env", &imp_sec);
  push_name("ext", &imp_sec);
  imp_sec.push_back(0x00);
  imp_sec.push_back(0x00);
  AppendWasmSection(&cg_mod, wasm::kSectionImport, imp_sec);
  // Defined functions 2..5 (type 0):
  //   func 2 calls pure builtin 0 (`ref.null extern`, `call 0`, `drop`),
  //   func 3 calls func 2 (`call 2`),
  //   func 4 calls untrusted import 1 (`call 1`),
  //   func 5 uses `call_indirect` into table 0 (`i32.const 0`, `call_indirect
  //   0`).
  AppendWasmSection(&cg_mod, wasm::kSectionFunction,
                    {0x04, 0x00, 0x00, 0x00, 0x00});
  // Table 0: funcref min 2 (immutable slots: no table.set)
  AppendWasmSection(&cg_mod, wasm::kSectionTable, {0x01, 0x70, 0x00, 0x02});
  // Element section: active entry at table 0 offset 0 with func 3 and
  // declarative entry 2.
  AppendWasmSection(
      &cg_mod, wasm::kSectionElement,
      {0x02, 0x00, 0x41, 0x00, 0x0b, 0x01, 0x03, 0x03, 0x00, 0x01, 0x02});
  std::vector<uint8_t> cg_code = {0x04};
  AppendWasmCodeBody(&cg_code, {0x00, 0xd0, 0x6f, 0x10, 0x00, 0x1a, 0x0b});
  AppendWasmCodeBody(&cg_code, {0x00, 0x10, 0x02, 0x0b});
  AppendWasmCodeBody(&cg_code, {0x00, 0x10, 0x01, 0x0b});
  AppendWasmCodeBody(&cg_code, {0x00, 0x41, 0x00, 0x11, 0x00, 0x00, 0x0b});
  AppendWasmSection(&cg_mod, wasm::kSectionCode, cg_code);

  auto cg_res = wasm::AnalyzeModule(cg_mod, &err);
  bool cg_ok = cg_res != nullptr && cg_res->functions.size() == 4 &&
               cg_res->tables.size() == 1;
  if (cg_ok) {
    cg_ok = cg_res->BuiltinKindOfFunction(0) ==
                wasm::BuiltinImportKind::kStringLength &&
            cg_res->IsPureCompileTimeBuiltin(0) &&
            !cg_res->IsPureCompileTimeBuiltin(1) &&
            cg_res->DefinedFunction(0) == nullptr &&
            cg_res->FindDefinedFunction(0) == nullptr &&
            cg_res->DefinedFunction(3) == &cg_res->functions[1] &&
            cg_res->FindDefinedFunction(3) == &cg_res->functions[1] &&
            !cg_res->CanFunctionReach(3, 5, /*allow_pure_builtins=*/true) &&
            cg_res->CanFunctionReach(3, 5, /*allow_pure_builtins=*/false) &&
            cg_res->CanFunctionReach(3, 2, true) &&
            !cg_res->CanFunctionReach(2, 3, true) &&
            cg_res->CanFunctionReach(4, 3, true) &&
            cg_res->CanFunctionReach(5, 3, true) &&
            cg_res->has_external_funcref_source &&
            cg_res->tables[0].slots_immutable() &&
            cg_res->tables[0].known_func_slots.size() == 1 &&
            cg_res->tables[0].known_func_slots[0].slot == 0 &&
            cg_res->tables[0].known_func_slots[0].func_index == 3;
  }

  // 4. Subtyping & hierarchy helpers (`IsSubtypeOf`, `SameRefHierarchy`,
  //    `IsClassifiableRef`).
  std::vector<uint8_t> sub_mod = BuildWasmModuleHeader();
  // Types: 0 = non-final struct{}, 1 = final struct{} sub 0,
  //        2 = array(mut i32), 3 = func () -> ()
  AppendWasmSection(&sub_mod, wasm::kSectionType,
                    {0x04, 0x50, 0x00, 0x5f, 0x00, 0x4f, 0x01, 0x00, 0x5f, 0x00,
                     0x5e, 0x7f, 0x01, 0x60, 0x00, 0x00});
  auto sub_res = wasm::AnalyzeModule(sub_mod, &err);
  bool sub_ok = sub_res != nullptr && sub_res->types.size() == 4;
  if (sub_ok) {
    const auto r0 = wasm::ValueType::IndexedRef(0, false);
    const auto r0_null = wasm::ValueType::IndexedRef(0, true);
    const auto r1 = wasm::ValueType::IndexedRef(1, false);
    const auto r1_null = wasm::ValueType::IndexedRef(1, true);
    const auto r2 = wasm::ValueType::IndexedRef(2, false);
    const auto r1_exact = wasm::ValueType::IndexedRef(1, false, true);
    const auto none_ref =
        wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kNoneRef, true);
    const auto any_ref =
        wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kAnyRef, true);
    sub_ok =
        sub_res->IsSubtypeOf(r1, r0_null) &&
        !sub_res->IsSubtypeOf(r1_null, r0) &&
        sub_res->IsSubtypeOf(r1, any_ref) &&
        sub_res->IsSubtypeOf(none_ref, r1_null) &&
        !sub_res->IsSubtypeOf(r1, r2) && sub_res->SameRefHierarchy(r1, r2) &&
        !sub_res->SameRefHierarchy(r1, wasm::ValueType::IndexedRef(3, true)) &&
        sub_res->IsClassifiableRef(r0) &&
        !sub_res->IsClassifiableRef(r1_exact) &&
        !sub_res->IsClassifiableRef(wasm::ValueType::I32());
  }

  checker->Check(
      "wasm typing: loop control, call graph, builtins and subtyping APIs",
      ctrl_ok && outer_exit_ok && deep_ok && big_types_ok && cg_ok && sub_ok,
      StringPrintf("ctrl=%d(%s) outer=%d deep=%d big=%d cg=%d sub=%d (%s)",
                   ctrl_ok ? 1 : 0, ctrl_err.c_str(), outer_exit_ok ? 1 : 0,
                   deep_ok ? 1 : 0, big_types_ok ? 1 : 0, cg_ok ? 1 : 0,
                   sub_ok ? 1 : 0, err.c_str()));
}

void RunWasmTypingChecks(Checker* checker) {
  std::string v8_err;
  if (!checker->Check("wasm typing: V8 initializes",
                      InitializeV8(FuzzConfig().v8_flags, &v8_err), v8_err)) {
    return;
  }
  CheckHandcraftedModule(checker);
  CheckModuleInterfaceMetadata(checker);
  CheckRandomWasmModules(checker);
  CheckDamagedBytes(checker);
  CheckCache(checker);
  CheckBodyValidation(checker);
  CheckLimitAndReset(checker);
  CheckConcurrentThreads(checker);
  CheckRecGroupScanner(checker);
  CheckRecGroupMismatchFailsWithoutFatal(checker);
  CheckStackPoolBudget(checker);
  CheckControlCallGraphSubtypingAndBuiltins(checker);
  TunableRegistry::Instance().Reset();
}

void RunWasmTypingBlockedResetCheck(Checker* checker) {
  wasm::TypingManager& mgr = wasm::TypingManager::Instance();
  ScopedTunableRestore restore;
  TunableRegistry::Instance().Reset();
  mgr.ClearCache();

  // Keep a live `SyntaxChecker` that compiles one module via the public API,
  // leaving a live native module in V8's `WasmEngine`.
  SyntaxChecker syntax;
  const std::vector<uint8_t> mod_bytes = BuildHandcraftedModule();
  std::string compile_err;
  const bool compiled =
      syntax.ValidateWasm(mod_bytes.data(), mod_bytes.size(), &compile_err);
  const size_t native_count = mgr.NativeModuleCount();

  // Ensure the canonicalizer is at or above the tunable minimum (32).
  if (mgr.CurrentTypeCount() < 32) {
    std::string err;
    wasm::AnalyzeModule(mod_bytes, &err);
  }
  const size_t limit = std::max<size_t>(32, mgr.CurrentTypeCount());
  std::string tun_err;
  const bool tun_ok = restore.Set("wasm.typing.type_limit",
                                  static_cast<double>(limit), &tun_err) &&
                      restore.Set("wasm.typing.allow_reset", 1, &tun_err);

  mgr.ClearCache();
  const uint64_t resets_before = mgr.Stats().resets;
  const uint64_t refusals_before = mgr.Stats().refusals;
  Random rng(9999);
  const WasmModule fresh_mod = RandomWasmModule(rng);
  std::string refuse_err;
  auto res = wasm::AnalyzeModule(fresh_mod.bytes, &refuse_err);

  const bool ok = compiled && native_count > 0 && tun_ok && res == nullptr &&
                  refuse_err.find("native module") != std::string::npos &&
                  mgr.Stats().resets == resets_before &&
                  mgr.Stats().refusals == refusals_before + 1;
  checker->Check(
      "wasm typing: live native module blocks reset and refuses cleanly", ok,
      ok ? refuse_err
         : StringPrintf("compiled=%d native=%zu res=%d err=%s",
                        compiled ? 1 : 0, native_count, res != nullptr ? 1 : 0,
                        refuse_err.c_str()));
}

}  // namespace redline
