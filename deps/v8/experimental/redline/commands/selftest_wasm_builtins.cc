// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/commands/selftest_wasm_builtins.h"

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "experimental/redline/base/log.h"
#include "experimental/redline/commands/selftest_wasm_helpers.h"
#include "experimental/redline/core/builder.h"
#include "experimental/redline/core/program.h"
#include "experimental/redline/core/random.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/exec/runner.h"
#include "experimental/redline/fast/ast.h"
#include "experimental/redline/mutators/mutator.h"
#include "experimental/redline/mutators/wasm_drive_helpers.h"
#include "experimental/redline/mutators/wasm_insert.h"
#include "experimental/redline/wasm/body_edit.h"
#include "experimental/redline/wasm/opcodes.h"
#include "experimental/redline/wasm/synth.h"
#include "experimental/redline/wasm/synth_internal.h"
#include "experimental/redline/wasm/typing.h"
#include "experimental/redline/wasm/wire_builder.h"
#include "experimental/redline/wasm/wire_edit.h"

namespace redline {

namespace {

void AppendFuncImport(std::vector<uint8_t>* sec, std::string_view mod,
                      std::string_view field, uint32_t sig_idx) {
  wasm::EncodeUtf8Name(mod, sec);
  wasm::EncodeUtf8Name(field, sec);
  sec->push_back(0x00);
  wasm::EncodeU32Leb(sig_idx, sec);
}

void AppendGlobalImportNonNullExtern(std::vector<uint8_t>* sec,
                                     std::string_view mod,
                                     std::string_view field) {
  wasm::EncodeUtf8Name(mod, sec);
  wasm::EncodeUtf8Name(field, sec);
  sec->push_back(0x03);
  sec->push_back(0x64);
  sec->push_back(0x6f);
  sec->push_back(0x00);
}

std::vector<uint8_t> BuildBuiltinsFixture(bool include_utf8_and_proto) {
  std::vector<uint8_t> m = BuildWasmModuleHeader();

  // Types 0..18.
  std::vector<uint8_t> types = {
      19,
      // 0: array (mut i8)
      0x5e,
      0x78,
      0x01,
      // 1: array (mut i16)
      0x5e,
      0x77,
      0x01,
      // 2: array (mut externref)
      0x5e,
      0x6f,
      0x01,
      // 3: array (mut funcref)
      0x5e,
      0x70,
      0x01,
      // 4: () -> ()
      0x60,
      0x00,
      0x00,
      // 5: (externref) -> (ref extern)
      0x60,
      0x01,
      0x6f,
      0x01,
      0x64,
      0x6f,
      // 6: (externref) -> i32
      0x60,
      0x01,
      0x6f,
      0x01,
      0x7f,
      // 7: (i32) -> (ref extern)
      0x60,
      0x01,
      0x7f,
      0x01,
      0x64,
      0x6f,
      // 8: (externref, i32) -> i32
      0x60,
      0x02,
      0x6f,
      0x7f,
      0x01,
      0x7f,
      // 9: (externref, externref) -> (ref extern)
      0x60,
      0x02,
      0x6f,
      0x6f,
      0x01,
      0x64,
      0x6f,
      // 10: (externref, i32, i32) -> (ref extern)
      0x60,
      0x03,
      0x6f,
      0x7f,
      0x7f,
      0x01,
      0x64,
      0x6f,
      // 11: (externref, externref) -> i32
      0x60,
      0x02,
      0x6f,
      0x6f,
      0x01,
      0x7f,
      // 12: ((ref null 1), i32, i32) -> (ref extern)
      0x60,
      0x03,
      0x63,
      0x01,
      0x7f,
      0x7f,
      0x01,
      0x64,
      0x6f,
      // 13: (externref, (ref null 1), i32) -> i32
      0x60,
      0x03,
      0x6f,
      0x63,
      0x01,
      0x7f,
      0x01,
      0x7f,
      // 14: (externref, (ref null 0), i32) -> i32
      0x60,
      0x03,
      0x6f,
      0x63,
      0x00,
      0x7f,
      0x01,
      0x7f,
      // 15: (externref) -> (ref 0)
      0x60,
      0x01,
      0x6f,
      0x01,
      0x64,
      0x00,
      // 16: ((ref null 0), i32, i32) -> (ref extern)
      0x60,
      0x03,
      0x63,
      0x00,
      0x7f,
      0x7f,
      0x01,
      0x64,
      0x6f,
      // 17: configureAll
      0x60,
      0x04,
      0x63,
      0x02,
      0x63,
      0x03,
      0x63,
      0x00,
      0x6f,
      0x00,
      // 18: (i32) -> i32 (mismatched builtin test / generic helper)
      0x60,
      0x01,
      0x7f,
      0x01,
      0x7f,
  };
  AppendWasmSection(&m, 1, types);

  // Imports.
  std::vector<uint8_t> imports;
  const uint32_t import_count = include_utf8_and_proto ? 22 : 15;
  wasm::EncodeU32Leb(import_count, &imports);
  // 0..12: all 13 wasm:js-string functions.
  AppendFuncImport(&imports, "wasm:js-string", "cast", 5);
  AppendFuncImport(&imports, "wasm:js-string", "test", 6);
  AppendFuncImport(&imports, "wasm:js-string", "fromCharCode", 7);
  AppendFuncImport(&imports, "wasm:js-string", "fromCodePoint", 7);
  AppendFuncImport(&imports, "wasm:js-string", "charCodeAt", 8);
  AppendFuncImport(&imports, "wasm:js-string", "codePointAt", 8);
  AppendFuncImport(&imports, "wasm:js-string", "length", 6);
  AppendFuncImport(&imports, "wasm:js-string", "concat", 9);
  AppendFuncImport(&imports, "wasm:js-string", "substring", 10);
  AppendFuncImport(&imports, "wasm:js-string", "equals", 11);
  AppendFuncImport(&imports, "wasm:js-string", "compare", 11);
  AppendFuncImport(&imports, "wasm:js-string", "fromCharCodeArray", 12);
  AppendFuncImport(&imports, "wasm:js-string", "intoCharCodeArray", 13);
  if (include_utf8_and_proto) {
    // 13..16: text-encoder and text-decoder.
    AppendFuncImport(&imports, "wasm:text-encoder", "measureStringAsUTF8", 6);
    AppendFuncImport(&imports, "wasm:text-encoder", "encodeStringIntoUTF8Array",
                     14);
    AppendFuncImport(&imports, "wasm:text-encoder", "encodeStringToUTF8Array",
                     15);
    AppendFuncImport(&imports, "wasm:text-decoder", "decodeStringFromUTF8Array",
                     16);
    // 17: configureAll (must NOT be classified as pure).
    AppendFuncImport(&imports, "wasm:js-prototypes", "configureAll", 17);
    // 18: wrong-signature js-string import (must NOT be pure).
    AppendFuncImport(&imports, "wasm:js-string", "cast", 18);
    // 19: generic JS callback import.
    AppendFuncImport(&imports, "env", "js_cb", 4);
  }
  // String constant globals.
  AppendGlobalImportNonNullExtern(&imports, "s", "hello");
  AppendGlobalImportNonNullExtern(&imports, "s", "");
  AppendWasmSection(&m, 2, imports);

  const uint32_t base_def = include_utf8_and_proto ? 20 : 13;
  // Defined functions:
  //   def 0 (base_def + 0): () -> ()      (calls fromCharCode + length)
  //   def 1 (base_def + 1): (externref) -> (ref extern)
  //   def 2 (base_def + 2): (externref) -> i32
  //   def 3 (base_def + 3): (i32) -> i32
  //   def 4 (base_def + 4, when full): () -> () (calls env.js_cb)
  //   def 5 (base_def + 5, when full): () -> () (calls configureAll)
  std::vector<uint8_t> funcs;
  const uint32_t num_def = include_utf8_and_proto ? 6 : 4;
  wasm::EncodeU32Leb(num_def, &funcs);
  funcs.push_back(4);
  funcs.push_back(5);
  funcs.push_back(6);
  funcs.push_back(18);
  if (include_utf8_and_proto) {
    funcs.push_back(4);
    funcs.push_back(4);
  }
  AppendWasmSection(&m, 3, funcs);

  // Table 0: immutable funcref of size 3.
  AppendWasmSection(&m, 4, {0x01, 0x70, 0x00, 0x03});

  // Exports.
  std::vector<uint8_t> exps;
  wasm::EncodeU32Leb(4, &exps);
  wasm::EncodeUtf8Name("f0", &exps);
  exps.push_back(0x00);
  wasm::EncodeU32Leb(base_def + 0, &exps);
  wasm::EncodeUtf8Name("f1", &exps);
  exps.push_back(0x00);
  wasm::EncodeU32Leb(base_def + 1, &exps);
  wasm::EncodeUtf8Name("f2", &exps);
  exps.push_back(0x00);
  wasm::EncodeU32Leb(base_def + 2, &exps);
  wasm::EncodeUtf8Name("f3", &exps);
  exps.push_back(0x00);
  wasm::EncodeU32Leb(base_def + 3, &exps);
  AppendWasmSection(&m, 7, exps);

  // Elements: active table 0 slots + declarative segment for `call_ref`.
  std::vector<uint8_t> elems;
  wasm::EncodeU32Leb(2, &elems);
  // Segment 0: active table 0 at i32.const 0: [fromCharCode=2, length=6,
  // intoCharCodeArray=12].
  elems.push_back(0x00);
  elems.push_back(0x41);
  elems.push_back(0x00);
  elems.push_back(0x0b);
  wasm::EncodeU32Leb(3, &elems);
  wasm::EncodeU32Leb(2, &elems);
  wasm::EncodeU32Leb(6, &elems);
  wasm::EncodeU32Leb(12, &elems);
  // Segment 1: declarative funcref: [fromCharCode=2, fromCodePoint=3,
  // length=6].
  elems.push_back(0x03);
  elems.push_back(0x00);
  wasm::EncodeU32Leb(3, &elems);
  wasm::EncodeU32Leb(2, &elems);
  wasm::EncodeU32Leb(3, &elems);
  wasm::EncodeU32Leb(6, &elems);
  AppendWasmSection(&m, 9, elems);

  // Code section.
  std::vector<uint8_t> code;
  wasm::EncodeU32Leb(num_def, &code);
  // def 0: calls fromCharCode(65) then length, drops, returns.
  AppendWasmCodeBody(&code,
                     {0x00, 0x41, 0x41, 0x10, 0x02, 0x10, 0x06, 0x1a, 0x0b});
  // def 1: (externref) -> (ref extern)
  AppendWasmCodeBody(&code, {0x00, 0x41, 0x42, 0x10, 0x02, 0x0b});
  // def 2: (externref) -> i32
  AppendWasmCodeBody(&code, {0x00, 0x41, 0x43, 0x10, 0x02, 0x10, 0x06, 0x0b});
  // def 3: (i32) -> i32
  AppendWasmCodeBody(&code, {0x00, 0x41, 0x00, 0x0b});
  if (include_utf8_and_proto) {
    // def 4: call env.js_cb (19)
    AppendWasmCodeBody(&code, {0x00, 0x10, 19, 0x0b});
    // def 5: call configureAll (17)
    AppendWasmCodeBody(&code, {0x00, 0xd0, 0x02, 0xd0, 0x03, 0xd0, 0x00, 0xd0,
                               0x6f, 0x10, 17, 0x0b});
  }
  AppendWasmSection(&m, 10, code);
  return m;
}

std::shared_ptr<Program> WrapWasmProgram(std::span<const uint8_t> bytes,
                                         bool with_calls) {
  std::string js = FormatWasmBytesProgram(bytes);
  if (with_calls) {
    js +=
        "const mod = new WebAssembly.Module(bytes, {builtins: ['js-string'], "
        "importedStringConstants: 's'});\n"
        "const inst = new WebAssembly.Instance(mod);\n"
        "for (let i = 0; i < 50; ++i) {\n"
        "  inst.exports.f0();\n"
        "  inst.exports.f1('ok');\n"
        "  inst.exports.f2('ok');\n"
        "  inst.exports.f3(i);\n"
        "}\n";
  }
  std::string err;
  return ParseSelftestProgram(js, &err);
}

void CollectPureBuiltinCallsFromFunction(const wasm::ModuleAnalysis& analysis,
                                         const wasm::FunctionAnalysis& fn,
                                         std::span<const uint8_t> wire_bytes,
                                         std::array<int, 20>* all_calls,
                                         std::array<int, 20>* loop_calls,
                                         int* total_pure_calls) {
  for (const wasm::InstructionRecord& inst : fn.instructions) {
    if (inst.opcode != wasm::kOpCall || inst.length <= 1 ||
        static_cast<uint64_t>(inst.offset) + inst.length > wire_bytes.size()) {
      continue;
    }
    size_t pos = 1;
    uint32_t callee = 0;
    if (!wasm::DecodeU32Leb(wire_bytes.subspan(inst.offset, inst.length), &pos,
                            &callee) ||
        !analysis.IsPureCompileTimeBuiltin(callee)) {
      continue;
    }
    if (total_pure_calls != nullptr) {
      (*total_pure_calls)++;
    }
    if (all_calls != nullptr && callee < all_calls->size()) {
      (*all_calls)[callee]++;
    }
    if (inst.loop_depth > 0 && loop_calls != nullptr &&
        callee < loop_calls->size()) {
      (*loop_calls)[callee]++;
    }
  }
}

}  // namespace

void RunWasmBuiltinsChecks(Checker* checker) {
  auto& mgr = wasm::TypingManager::Instance();
  const std::vector<uint8_t> full_mod = BuildBuiltinsFixture(true);
  std::string err;
  std::shared_ptr<const wasm::ModuleAnalysis> analysis =
      mgr.Analyze(full_mod, &err);
  if (!checker->Check("wasm builtins: analyze full builtins fixture",
                      analysis != nullptr, err)) {
    return;
  }

  // 1. Typing classification and call-graph reachability.
  {
    using BK = wasm::BuiltinImportKind;
    static constexpr std::array<BK, 20> kExpected = {
        BK::kStringCast,
        BK::kStringTest,
        BK::kStringFromCharCode,
        BK::kStringFromCodePoint,
        BK::kStringCharCodeAt,
        BK::kStringCodePointAt,
        BK::kStringLength,
        BK::kStringConcat,
        BK::kStringSubstring,
        BK::kStringEquals,
        BK::kStringCompare,
        BK::kStringFromCharCodeArray,
        BK::kStringIntoCharCodeArray,
        BK::kTextMeasureStringAsUtf8,
        BK::kTextEncodeStringIntoUtf8Array,
        BK::kTextEncodeStringToUtf8Array,
        BK::kTextDecodeStringFromUtf8Array,
        BK::kJsPrototypesConfigureAll,
        BK::kNone,
        BK::kNone,
    };
    bool kinds_ok = analysis->function_builtins.size() == 20;
    for (size_t i = 0; i < kExpected.size() && kinds_ok; ++i) {
      if (analysis->BuiltinKindOfFunction(static_cast<uint32_t>(i)) !=
          kExpected[i]) {
        kinds_ok = false;
      }
      const bool expect_pure = i < 17;
      if (analysis->IsPureCompileTimeBuiltin(static_cast<uint32_t>(i)) !=
          expect_pure) {
        kinds_ok = false;
      }
    }
    checker->Check(
        "wasm builtins: classify 17 pure builtins vs configureAll and JS",
        kinds_ok);

    // base_def = 20: def 0 calls pure builtins, def 4 calls env.js_cb,
    // def 5 calls configureAll.
    const bool reach_ok =
        analysis->CanFunctionReach(2, 20, /*allow_pure_builtins=*/false) &&
        !analysis->CanFunctionReach(2, 20, /*allow_pure_builtins=*/true) &&
        analysis->CanFunctionReach(20, 21, /*allow_pure_builtins=*/false) &&
        !analysis->CanFunctionReach(20, 21, /*allow_pure_builtins=*/true) &&
        analysis->CanFunctionReach(17, 21, /*allow_pure_builtins=*/true) &&
        analysis->CanFunctionReach(24, 21, /*allow_pure_builtins=*/true) &&
        analysis->CanFunctionReach(25, 21, /*allow_pure_builtins=*/true);
    checker->Check(
        "wasm builtins: allow_pure_builtins isolates non-reentrant "
        "imports and callers",
        reach_ok);
  }

  // 2. Default tunables remain inert (`AreBuiltinCallsEnabled() == false`).
  {
    // Non-call payload byte `0x10` in `i32.const 16` must not count as `call`.
    std::array<int, 20> imm_calls{};
    int imm_total = 0;
    const wasm::FunctionAnalysis& def3 = analysis->functions[3];
    std::shared_ptr<const wasm::ModuleAnalysis> imm_a = analysis;
    const std::vector<uint8_t> imm_seq = {0x41, 0x10, 0x01, 0x1a};
    const wasm::BodyEditResult imm_edit = wasm::CheckAndApplyBodyEdit(
        full_mod, &imm_a, def3.index, def3.instructions.back().offset, 0,
        imm_seq, nullptr, 0, 0);
    std::shared_ptr<const wasm::ModuleAnalysis> edited_imm =
        imm_edit.applied() ? mgr.Analyze(imm_edit.new_module) : nullptr;
    const wasm::FunctionAnalysis* edited_def3 =
        edited_imm != nullptr ? edited_imm->DefinedFunction(def3.index)
                              : nullptr;
    bool imm_ok = imm_edit.applied() && edited_def3 != nullptr;
    if (imm_ok) {
      CollectPureBuiltinCallsFromFunction(*edited_imm, *edited_def3,
                                          imm_edit.new_module, &imm_calls,
                                          nullptr, &imm_total);
    }
    int false_imm_hits = imm_total;
    for (int count : imm_calls) {
      false_imm_hits += count;
    }
    checker->Check(
        "wasm builtins: immediate 0x10 byte does not count as builtin call",
        imm_ok && false_imm_hits == 0,
        StringPrintf("ok=%d false_hits=%d", imm_ok ? 1 : 0, false_imm_hits));

    const bool default_inert = !wasm::AreBuiltinCallsEnabled();
    std::vector<WasmWrapSpanSite> wrap_spans;
    CollectWasmWrapSpansForFunction(*analysis, full_mod, 0, 8, {}, &wrap_spans);
    bool no_wrap_across_call = true;
    for (const WasmWrapSpanSite& span : wrap_spans) {
      // Instruction 1 in def 0 is `call 2 (fromCharCode)`, instruction 2 is
      // `call 6 (length)`. Neither may be marked loop-wrappable by default.
      if (!span.contains_loop_or_call) {
        for (size_t inst_idx = span.start_inst; inst_idx <= span.end_inst;
             ++inst_idx) {
          if (analysis->functions[0].instructions[inst_idx].opcode ==
              wasm::kOpCall) {
            no_wrap_across_call = false;
          }
        }
      }
    }
    checker->Check("wasm builtins: weight 0 defaults stay inert",
                   default_inert && no_wrap_across_call);
  }

  // 3. Enabled tunables synthesize valid typed calls to all 17 builtins, both
  // directly and inside loops, with 100% V8 body validation.
  {
    ScopedTunableRestore restore;
    checker->Check(
        "wasm builtins: set synthesis tunables",
        restore.Set("wasm.synth.builtin_call_weight", 10.0) &&
            restore.Set("wasm.synth.void_builtin_call_weight", 10.0) &&
            restore.Set("wasm.synth.builtin_trap_chance", 0.0));
    checker->Check("wasm builtins: AreBuiltinCallsEnabled becomes true",
                   wasm::AreBuiltinCallsEnabled());

    const wasm::FunctionAnalysis& def0 = analysis->functions[0];
    const wasm::FunctionAnalysis& def1 = analysis->functions[1];
    const wasm::FunctionAnalysis& def3 = analysis->functions[3];
    const uint32_t insert_off = def0.instructions.back().offset;

    std::array<std::array<int, 20>, 3> host_baselines{};
    const std::array<const wasm::FunctionAnalysis*, 3> hosts = {&def0, &def1,
                                                                &def3};
    for (size_t hi = 0; hi < hosts.size(); ++hi) {
      CollectPureBuiltinCallsFromFunction(*analysis, *hosts[hi], full_mod,
                                          &host_baselines[hi], nullptr,
                                          nullptr);
    }

    const std::array<double, 4> kInteresting = {0.0, 1.0, 65.0, -1.0};
    Random rng(42);
    int total_trials = 0;
    int valid_trials = 0;
    std::array<int, 20> seen_any{};
    std::array<int, 20> seen_loop{};

    for (int t = 0; t < 180; ++t) {
      std::vector<uint8_t> seq;
      uint32_t extra_locals = 0;
      const size_t host_slot = static_cast<size_t>(t % 3);
      const wasm::FunctionAnalysis& host = *hosts[host_slot];
      const uint32_t host_off = host.instructions.back().offset;
      wasm::SynthContext ctx{*analysis, host, rng,          kInteresting,
                             nullptr,   0,    &extra_locals};

      bool emitted = false;
      if (t % 3 == 0) {
        // Void loops calling builtins cleanly via `EmitVoidLoop`
        // (`site_loop_depth > 0`) or direct void sequences.
        if (t % 2 == 0) {
          emitted = wasm::detail::EmitVoidLoop(ctx, 3, &seq);
        } else {
          emitted = wasm::EmitVoidSequence(ctx, 3, &seq);
        }
      } else if (t % 3 == 1) {
        // Valued expression returning `(ref extern)` via builtins inside loops.
        emitted = wasm::EmitValue(ctx,
                                  wasm::ValueType::AbstractRef(
                                      wasm::ValueTypeKind::kExternRef, false),
                                  3, &seq);
        if (emitted) {
          seq.push_back(static_cast<uint8_t>(wasm::kOpDrop));
        }
      } else {
        // Valued expression returning `i32` via builtins inside loops.
        emitted = wasm::EmitValue(ctx, wasm::ValueType::I32(), 3, &seq);
        if (emitted) {
          seq.push_back(static_cast<uint8_t>(wasm::kOpDrop));
        }
      }
      if (!emitted) {
        continue;
      }

      ++total_trials;
      std::shared_ptr<const wasm::ModuleAnalysis> check_a = analysis;
      wasm::BodyEditResult res =
          wasm::CheckAndApplyBodyEdit(full_mod, &check_a, host.index, host_off,
                                      0, seq, nullptr, 0, extra_locals);
      if (res.applied()) {
        ++valid_trials;
        std::shared_ptr<const wasm::ModuleAnalysis> edited_a =
            mgr.Analyze(res.new_module);
        if (edited_a != nullptr) {
          const wasm::FunctionAnalysis* edited_fn =
              edited_a->DefinedFunction(host.index);
          if (edited_fn != nullptr) {
            std::array<int, 20> after_calls{};
            CollectPureBuiltinCallsFromFunction(*edited_a, *edited_fn,
                                                res.new_module, &after_calls,
                                                &seen_loop, nullptr);
            for (size_t c = 0; c < 17; ++c) {
              if (after_calls[c] > host_baselines[host_slot][c]) {
                seen_any[c] += after_calls[c] - host_baselines[host_slot][c];
              }
            }
          }
        }
      }
    }

    int all_17_seen = 0;
    for (size_t i = 0; i < 17; ++i) {
      if (seen_any[i] > 0) {
        ++all_17_seen;
      }
    }
    int loop_calls_total = 0;
    for (size_t i = 0; i < 17; ++i) {
      loop_calls_total += seen_loop[i];
    }
    checker->Check(
        "wasm builtins: all 17 pure builtins emitted with 100% V8 validation",
        total_trials > 0 && valid_trials == total_trials && all_17_seen == 17,
        StringPrintf("valid=%d/%d, covered=%d/17, loop_calls=%d", valid_trials,
                     total_trials, all_17_seen, loop_calls_total));
    checker->Check(
        "wasm builtins: pure builtins placed inside synthesized loops",
        loop_calls_total > 0, StringPrintf("loop_calls=%d", loop_calls_total));

    // Exercise `WasmInsert` wrap-spans allowing bounded loops over builtin
    // calls.
    std::vector<WasmWrapSpanSite> enabled_spans;
    CollectWasmWrapSpansForFunction(*analysis, full_mod, 0, 8, {},
                                    &enabled_spans);
    bool found_unblocked_builtin_span = false;
    for (const WasmWrapSpanSite& span : enabled_spans) {
      if (!span.contains_loop_or_call) {
        for (size_t inst_idx = span.start_inst; inst_idx <= span.end_inst;
             ++inst_idx) {
          if (def0.instructions[inst_idx].opcode == wasm::kOpCall) {
            found_unblocked_builtin_span = true;
          }
        }
      }
    }
    checker->Check(
        "wasm builtins: CollectWasmWrapSpansForFunction wraps builtin calls",
        found_unblocked_builtin_span);

    // Exercise `EmitVoidReturnCall` and `EmitInnerCallRef` /
    // `EmitInnerCallIndirect`.
    {
      const wasm::FunctionAnalysis& def2 = analysis->functions[2];
      uint32_t extra = 0;
      wasm::SynthContext rc_ctx{*analysis, def2, rng,   kInteresting,
                                nullptr,   0,    &extra};
      std::vector<uint8_t> rc_seq;
      const bool rc_emitted =
          wasm::detail::EmitVoidReturnCall(rc_ctx, 2, &rc_seq);
      std::shared_ptr<const wasm::ModuleAnalysis> rc_a = analysis;
      const wasm::BodyEditResult rc_res = wasm::CheckAndApplyBodyEdit(
          full_mod, &rc_a, def2.index, def2.instructions.back().offset, 0,
          rc_seq, nullptr, 0, extra);
      checker->Check(
          "wasm builtins: EmitVoidReturnCall validates with pure builtins",
          rc_emitted && rc_res.applied(), rc_res.error);

      std::vector<uint8_t> cr_seq;
      extra = 0;
      const bool cr_emitted = wasm::detail::EmitInnerCallRef(
          rc_ctx, wasm::ValueType::I32(), 2, &cr_seq);
      cr_seq.push_back(static_cast<uint8_t>(wasm::kOpDrop));
      const wasm::BodyEditResult cr_res = wasm::CheckAndApplyBodyEdit(
          full_mod, &rc_a, def2.index, def2.instructions.back().offset, 0,
          cr_seq, nullptr, 0, extra);
      checker->Check(
          "wasm builtins: EmitInnerCallRef validates with pure builtins",
          cr_emitted && cr_res.applied(), cr_res.error);

      std::vector<uint8_t> ci_seq;
      extra = 0;
      const bool ci_emitted = wasm::detail::EmitInnerCallIndirect(
          rc_ctx, wasm::ValueType::I32(), 2, &ci_seq);
      ci_seq.push_back(static_cast<uint8_t>(wasm::kOpDrop));
      const wasm::BodyEditResult ci_res = wasm::CheckAndApplyBodyEdit(
          full_mod, &rc_a, def2.index, def2.instructions.back().offset, 0,
          ci_seq, nullptr, 0, extra);
      checker->Check(
          "wasm builtins: EmitInnerCallIndirect validates with pure builtins",
          ci_emitted && ci_res.applied(), ci_res.error);
    }

    // Exercise full `WasmInsertMutator::Mutate` end-to-end.
    {
      std::shared_ptr<Program> prog = WrapWasmProgram(full_mod, false);
      std::unique_ptr<fast::Tree> mut_tree =
          prog != nullptr ? prog->CopyTree() : nullptr;
      WasmInsertMutator mutator;
      int mutated = 0;
      for (int i = 0; i < 6 && mut_tree != nullptr; ++i) {
        Builder b(mut_tree.get(), &rng);
        MutationContext mctx;
        if (mutator.Mutate(b, mctx)) {
          ++mutated;
        }
      }
      const fast::WasmBytesLiteral* lit =
          mut_tree != nullptr ? FindFirstWasmLiteral(mut_tree.get()) : nullptr;
      const auto post_a = lit != nullptr ? mgr.Analyze(lit->bytes) : nullptr;
      checker->Check(
          "wasm builtins: WasmInsertMutator validates chained mutations",
          mutated == 6 && post_a != nullptr);
    }

    // Exercise rollback safety when `builtin_trap_chance` rejects a string arg
    // and falls back cleanly without leaving partial bytes on the stack.
    {
      restore.Set("wasm.synth.builtin_trap_chance", 0.5);
      int trap_valid = 0;
      int trap_total = 0;
      for (int t = 0; t < 80; ++t) {
        std::vector<uint8_t> seq;
        uint32_t extra = 0;
        wasm::SynthContext tctx{*analysis, def0, rng,   kInteresting,
                                nullptr,   0,    &extra};
        if (!wasm::EmitVoidSequence(tctx, 3, &seq)) {
          continue;
        }
        ++trap_total;
        std::shared_ptr<const wasm::ModuleAnalysis> ta = analysis;
        wasm::BodyEditResult res = wasm::CheckAndApplyBodyEdit(
            full_mod, &ta, def0.index, insert_off, 0, seq, nullptr, 0, extra);
        if (res.applied()) {
          ++trap_valid;
        }
      }
      checker->Check(
          "wasm builtins: trap fallback rollback preserves 100% V8 validity",
          trap_total == 80 && trap_valid == 80,
          StringPrintf("valid=%d/%d", trap_valid, trap_total));
    }

    // Regression checks for StringConstantsModule(), non-ASCII UTF-8 sizing,
    // allow_pure_builtins / allow_imported_string_constants gates, and
    // str_depth bounding.
    {
      // Build a module with `wasm:*` externref global imports before the real
      // constant string module (`str_consts`), non-ASCII `"caf\xc3\xa9"`, and
      // `text.encodeStringIntoUTF8Array` / `string.length`.
      std::vector<uint8_t> mod = BuildWasmModuleHeader();
      // Types: 0 mut i8 array, 1 encodeInto, 2 length, 3 void.
      AppendWasmSection(&mod, 1, {0x04, 0x5e, 0x78, 0x01, 0x60, 0x03, 0x6f,
                                  0x63, 0x00, 0x7f, 0x01, 0x7f, 0x60, 0x01,
                                  0x6f, 0x01, 0x7f, 0x60, 0x00, 0x00});
      std::vector<uint8_t> imp_sec = {0x07};
      AppendFuncImport(&imp_sec, "wasm:text-encoder",
                       "encodeStringIntoUTF8Array", 1);
      AppendFuncImport(&imp_sec, "wasm:js-string", "length", 2);
      auto append_nonnull_extern_global = [&](std::string_view m,
                                              std::string_view f) {
        wasm::EncodeUtf8Name(m, &imp_sec);
        wasm::EncodeUtf8Name(f, &imp_sec);
        imp_sec.push_back(0x03);
        imp_sec.push_back(0x64);
        imp_sec.push_back(0x6f);
        imp_sec.push_back(0x00);
      };
      append_nonnull_extern_global("wasm:js-string", "x0");
      append_nonnull_extern_global("wasm:text-decoder", "x1");
      append_nonnull_extern_global("wasm:text-encoder", "x2");
      append_nonnull_extern_global("wasm:js-prototypes", "x3");
      append_nonnull_extern_global("str_consts", "caf\xc3\xa9");
      AppendWasmSection(&mod, 2, imp_sec);
      AppendWasmSection(&mod, 3, {0x01, 0x03});
      std::vector<uint8_t> code_sec = {0x01};
      AppendWasmCodeBody(&code_sec, {0x00, 0x01, 0x0b});
      AppendWasmSection(&mod, 10, code_sec);

      std::shared_ptr<const wasm::ModuleAnalysis> ma = mgr.Analyze(mod);
      const bool str_mod_ok =
          ma != nullptr && ma->functions.size() == 1 &&
          ma->StringConstantsModule() == "str_consts" &&
          wasm_drive::DetectCompileOptions(*ma).string_constants_module ==
              "str_consts";
      checker->Check(
          "wasm builtins: StringConstantsModule skips wasm:* builtin "
          "namespaces",
          str_mod_ok,
          ma != nullptr ? std::string(ma->StringConstantsModule()) : "null");

      bool gates_ok = str_mod_ok;
      if (gates_ok) {
        const wasm::FunctionAnalysis& fn = ma->functions[0];
        // Non-ASCII constant `"café"` uses 5 UTF-8 bytes.
        // With `max_builtin_array_len=5`, it fits when `start == 0`.
        gates_ok = restore.Set("wasm.synth.builtin_trap_chance", 0.0) &&
                   restore.Set("wasm.synth.max_builtin_array_len", 5.0) &&
                   restore.Set("wasm.synth.builtin_call_weight", 40.0) &&
                   restore.Set("wasm.synth.void_builtin_call_weight", 40.0);
        bool saw_non_ascii_write = false;
        for (int i = 0; i < 40 && !saw_non_ascii_write && gates_ok; ++i) {
          std::vector<uint8_t> seq;
          std::vector<uint32_t> ops;
          wasm::SynthContext ctx{*ma, fn, rng, kInteresting, &ops};
          if (wasm::detail::EmitBuiltinCallArgs(ctx, /*callee=*/0, 2, &seq) &&
              std::ranges::find(ops, wasm::kOpGlobalGet) != ops.end()) {
            saw_non_ascii_write = true;
          }
        }

        // Disabling `allow_imported_string_constants` blocks `kConstGlobal`.
        std::vector<uint8_t> seq_no_const;
        wasm::SynthContext ctx_no_const{*ma, fn, rng, kInteresting};
        ctx_no_const.allow_imported_string_constants = false;
        const bool const_blocked = !wasm::detail::EmitBuiltinCallArgs(
            ctx_no_const, /*callee=*/1, 2, &seq_no_const);

        // Disabling `allow_pure_builtins` disables builtin helpers and gates
        // pure calls in `EmitVoidSequence`.
        wasm::SynthContext ctx_no_builtins{*analysis, def0, rng, kInteresting};
        ctx_no_builtins.allow_pure_builtins = false;
        std::vector<uint8_t> seq_nb;
        const bool builtins_blocked =
            !wasm::detail::HasBuiltinValue(
                ctx_no_builtins, wasm::ValueType::AbstractRef(
                                     wasm::ValueTypeKind::kExternRef, true)) &&
            !wasm::detail::HasBuiltinVoid(ctx_no_builtins) &&
            !wasm::detail::EmitInnerBuiltin(
                ctx_no_builtins,
                wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kExternRef,
                                             true),
                2, &seq_nb) &&
            !wasm::detail::EmitVoidBuiltin(ctx_no_builtins, 2, &seq_nb) &&
            !wasm::detail::EmitBuiltinCallArgs(ctx_no_builtins, 0, 2, &seq_nb);

        gates_ok = gates_ok && saw_non_ascii_write && const_blocked &&
                   builtins_blocked;
      }
      checker->Check(
          "wasm builtins: non-ASCII utf8_max and allow_pure_builtins / "
          "allow_imported_string_constants gates work",
          gates_ok);
    }
  }
}

void RunWasmBuiltinsExecutionChecks(Checker* checker, ScriptRunner* runner) {
  if (runner == nullptr) {
    return;
  }
  ScopedTunableRestore restore;
  if (!restore.Set("wasm.synth.builtin_call_weight", 40.0) ||
      !restore.Set("wasm.synth.void_builtin_call_weight", 80.0) ||
      !restore.Set("wasm.synth.builtin_trap_chance", 0.0) ||
      !restore.Set("wasm.synth.trap_call_null_chance", 0.0) ||
      !restore.Set("wasm.synth.trap_throw_chance", 0.0) ||
      !restore.Set("wasm.synth.void_unreachable_weight", 0.0) ||
      !restore.Set("wasm.synth.string_trap_codepoint_chance", 0.0)) {
    checker->Check("wasm builtins d8: configure non-trapping tunables", false);
    return;
  }

  std::vector<uint8_t> mod_bytes =
      BuildBuiltinsFixture(/*include_utf8_and_proto=*/false);
  auto& mgr = wasm::TypingManager::Instance();
  std::shared_ptr<const wasm::ModuleAnalysis> analysis = mgr.Analyze(mod_bytes);
  if (!checker->Check("wasm builtins d8: analyze shipped fixture",
                      analysis != nullptr)) {
    return;
  }

  // Synthesize safe loop-wrapped builtin sequences directly into each exported
  // function with `trap_chance = 0`, then execute each export 50 times in d8.
  const std::array<double, 4> kInteresting = {0.0, 1.0, 65.0, -1.0};
  Random rng(123);
  int edits_applied = 0;
  for (uint32_t def_i = 0; def_i < 4 && analysis != nullptr; ++def_i) {
    if (def_i >= analysis->functions.size()) {
      break;
    }
    for (int iter = 0; iter < 5 && analysis != nullptr; ++iter) {
      const wasm::FunctionAnalysis& fn = analysis->functions[def_i];
      std::vector<uint8_t> seq;
      uint32_t extra_locals = 0;
      wasm::SynthContext ctx{*analysis, fn, rng,          kInteresting,
                             nullptr,   0,  &extra_locals};
      const bool ok = wasm::detail::EmitVoidLoop(ctx, 2, &seq) ||
                      wasm::detail::EmitVoidBuiltin(ctx, 2, &seq);
      if (!ok) {
        continue;
      }
      wasm::BodyEditResult res = wasm::CheckAndApplyBodyEdit(
          mod_bytes, &analysis, fn.index, fn.instructions.back().offset, 0, seq,
          nullptr, 0, extra_locals);
      if (res.applied()) {
        mod_bytes = std::move(res.new_module);
        analysis = mgr.Analyze(mod_bytes);
        if (analysis == nullptr) {
          break;
        }
        ++edits_applied;
      }
    }
  }

  std::array<int, 20> loop_calls{};
  int total_pure = 0;
  if (analysis != nullptr) {
    for (const wasm::FunctionAnalysis& fn : analysis->functions) {
      CollectPureBuiltinCallsFromFunction(*analysis, fn, mod_bytes, nullptr,
                                          &loop_calls, &total_pure);
    }
  }

  std::shared_ptr<Program> prog = WrapWasmProgram(mod_bytes, true);
  ScriptRunner::Result result;
  std::string err;
  const bool ran =
      prog != nullptr && runner->Run(prog->source(), &result, &err);
  checker->Check(
      "wasm builtins d8: loop-synthesized js-string builtins execute 50x with "
      "0 traps",
      analysis != nullptr && edits_applied >= 12 && total_pure > 0 && ran &&
          result.execution.succeeded(),
      StringPrintf("edits=%d, pure_calls=%d, outcome=%s", edits_applied,
                   total_pure,
                   ran ? OutcomeName(result.execution.outcome) : err.c_str()));
}

}  // namespace redline
