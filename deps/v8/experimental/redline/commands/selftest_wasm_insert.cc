// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/commands/selftest_wasm_insert.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <unordered_set>
#include <utility>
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
#include "experimental/redline/generators/generator.h"
#include "experimental/redline/generators/wasm_module.h"
#include "experimental/redline/mutators/mutator.h"
#include "experimental/redline/mutators/wasm_insert.h"
#include "experimental/redline/wasm/body_edit.h"
#include "experimental/redline/wasm/opcodes.h"
#include "experimental/redline/wasm/synth.h"
#include "experimental/redline/wasm/typing.h"
#include "experimental/redline/wasm/wire_edit.h"

namespace redline {

namespace {

// Builds a test module with 1 memory (1 page), 2 globals (mut i32, const f64),
// and 3 defined functions:
//   func #0: `() -> ()`
//   func #1: `(i32) -> (i32)`
//   func #2: `(i32, f32, funcref) -> (i32)` with locals `i64, f64, v128,
//   anyref`
// Func #2 contains an outer value on the stack around an inner `block` so tests
// can check `frame_stack_height`.
std::vector<uint8_t> BuildRichSynthModule() {
  std::vector<uint8_t> mod = BuildWasmModuleHeader();

  // Type section:
  //   type 0: () -> ()
  //   type 1: (i32) -> (i32)
  //   type 2: (i32, f32, funcref) -> (i32)
  AppendWasmSection(&mod, 1,
                    {0x03, 0x60, 0x00, 0x00, 0x60, 0x01, 0x7f, 0x01, 0x7f, 0x60,
                     0x03, 0x7f, 0x7d, 0x70, 0x01, 0x7f});

  // Function section: types 0, 1, 2.
  AppendWasmSection(&mod, 3, {0x03, 0x00, 0x01, 0x02});

  // Memory section: 1 memory, min 1 page (65536 bytes).
  AppendWasmSection(&mod, 5, {0x01, 0x00, 0x01});

  // Global section: mut i32 = 7, const f64 = 0.0.
  AppendWasmSection(&mod, 6,
                    {0x02, 0x7f, 0x01, 0x41, 0x07, 0x0b, 0x7c, 0x00, 0x44, 0x00,
                     0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0b});

  // Code section.
  std::vector<uint8_t> code_sec = {0x03};
  // func #0: 0 locals, nop, end.
  AppendWasmCodeBody(&code_sec, {0x00, 0x01, 0x0b});
  // func #1: 0 locals, local.get 0, end.
  AppendWasmCodeBody(&code_sec, {0x00, 0x20, 0x00, 0x0b});
  // func #2: 4 local groups (1 i64, 1 f64, 1 v128, 1 anyref):
  //   local.get 0          (outer stack_height=0, frame_stack_height=0)
  //   block                (outer stack_height=1, frame_stack_height=1)
  //     nop                (inner stack_height=1, frame_stack_height=0)
  //   end
  //   end
  AppendWasmCodeBody(
      &code_sec, {0x04, 0x01, 0x7e, 0x01, 0x7c, 0x01, 0x7b, 0x01, 0x6e, 0x20,
                  0x00, 0x02, 0x40, 0x01, 0x0b, 0x0b});
  AppendWasmSection(&mod, 10, code_sec);
  return mod;
}

void CheckMetadataAndSynthTables(Checker* checker) {
  const std::vector<uint8_t> mod = BuildRichSynthModule();
  std::string err;
  auto a = wasm::AnalyzeModule(mod, &err);
  bool meta_ok =
      a != nullptr && a->globals.size() == 2 &&
      a->globals[0].type == wasm::ValueType::I32() && a->globals[0].mut &&
      a->globals[1].type == wasm::ValueType::F64() && !a->globals[1].mut &&
      a->memories.size() == 1 && !a->memories[0].is_memory64 &&
      a->memories[0].min_size_bytes == 65536 && a->functions.size() == 3 &&
      a->FunctionSig(0).results.empty() &&
      a->FunctionSig(1).results.size() == 1 &&
      a->FunctionSig(1).results[0] == wasm::ValueType::I32();
  // Check that `frame_stack_height` resets inside the inner `block` while
  // `stack_height` still reflects the outer value.
  bool frame_ok = false;
  if (meta_ok && a->functions[2].instructions.size() == 5) {
    const auto& ins = a->functions[2].instructions;
    // ins[2] is `nop` inside `block`: total stack has 1 i32, frame stack has 0.
    frame_ok = ins[1].stack_height == 1 && ins[1].frame_stack_height == 1 &&
               ins[2].stack_height == 1 && ins[2].frame_stack_height == 0;
  }
  checker->Check(
      "wasm typing: records globals, memory sizes, signatures and frame stack "
      "height",
      meta_ok && frame_ok, err);

  const auto& val_ops = wasm::AllSynthValueOpcodes();
  const auto& load_ops = wasm::AllSynthLoadOpcodes();
  const auto& store_ops = wasm::AllSynthStoreOpcodes();
  bool tables_ok = !val_ops.empty() && !load_ops.empty() && !store_ops.empty();
  std::unordered_set<uint32_t> seen;
  auto check_list = [&](const std::vector<wasm::SynthOpcode>& list) {
    for (const wasm::SynthOpcode& op : list) {
      if (!seen.insert(op.opcode).second ||
          wasm::EncodeOpcode(op.opcode).empty()) {
        tables_ok = false;
        break;
      }
      const char* name = wasm::OpcodeName(op.opcode);
      if (name == nullptr || name[0] == '\0' ||
          std::strcmp(name, "invalid opcode") == 0) {
        tables_ok = false;
        break;
      }
    }
  };
  check_list(val_ops);
  check_list(load_ops);
  check_list(store_ops);
  checker->Check(
      "wasm synth: opcode tables derived from V8 macros are non-empty and "
      "valid",
      tables_ok,
      StringPrintf("%zu value, %zu load, %zu store opcodes", val_ops.size(),
                   load_ops.size(), store_ops.size()));
}

void CheckSynthSequences(Checker* checker) {
  const std::vector<uint8_t> mod = BuildRichSynthModule();
  auto analysis = wasm::AnalyzeModule(mod);
  if (!checker->Check("wasm synth: test module analyzes",
                      analysis != nullptr && analysis->functions.size() == 3)) {
    return;
  }
  const wasm::FunctionAnalysis& fn = analysis->functions[2];
  const std::vector<double>& numbers = Environment::Default().numbers();
  // Local declarations prefix of func #2: 9 bytes (`0x04 0x01 0x7e ... 0x6e`).
  const std::vector<uint8_t> local_decls(
      mod.begin() + static_cast<ptrdiff_t>(fn.body_offset),
      mod.begin() + static_cast<ptrdiff_t>(fn.code_offset));

  // 1. `EmitValue` produces valid sequences for numeric, v128 and nullable ref
  // types.
  {
    const std::vector<wasm::ValueType> types = {
        wasm::ValueType::I32(),
        wasm::ValueType::I64(),
        wasm::ValueType::F32(),
        wasm::ValueType::F64(),
        wasm::ValueType::V128(),
        wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kFuncRef, true),
        wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kAnyRef, true),
    };
    int checked = 0;
    bool ok = true;
    std::string detail;
    Random rng(101);
    for (const wasm::ValueType& type : types) {
      for (int i = 0; i < 12 && ok; ++i) {
        std::vector<uint8_t> seq;
        std::vector<uint32_t> ops;
        wasm::SynthContext sctx{*analysis, fn, rng, numbers, &ops};
        if (!wasm::EmitValue(sctx, type, /*depth=*/2, &seq) || seq.empty() ||
            ops.empty()) {
          ok = false;
          detail = "EmitValue failed for " + type.ToString();
          break;
        }
        std::vector<uint8_t> body = local_decls;
        body.insert(body.end(), seq.begin(), seq.end());
        body.push_back(static_cast<uint8_t>(wasm::kOpDrop));
        body.push_back(static_cast<uint8_t>(wasm::kOpI32Const));
        body.push_back(0x00);
        body.push_back(static_cast<uint8_t>(wasm::kOpEnd));
        const wasm::BodyCheckResult res =
            wasm::CheckFunctionBody(*analysis, fn.index, body);
        if (!res.ok()) {
          ok = false;
          detail = type.ToString() + ": " + res.error;
          break;
        }
        checked++;
      }
    }
    checker->Check(
        "wasm synth: EmitValue outputs pass CheckFunctionBody across value "
        "types",
        ok, ok ? StringPrintf("%d sequences checked", checked) : detail);
  }

  // 2. `EmitVoidSequence` produces valid net-zero sequences covering all forms.
  {
    int checked = 0;
    bool ok = true;
    std::string detail;
    std::unordered_set<uint32_t> seen_ops;
    Random rng(202);
    for (int i = 0; i < 80 && ok; ++i) {
      std::vector<uint8_t> seq;
      std::vector<uint32_t> ops;
      wasm::SynthContext sctx{*analysis, fn, rng, numbers, &ops};
      if (!wasm::EmitVoidSequence(sctx, /*depth=*/2, &seq) || seq.empty()) {
        ok = false;
        detail = "EmitVoidSequence returned empty";
        break;
      }
      for (uint32_t op : ops) {
        seen_ops.insert(op);
      }
      std::vector<uint8_t> body = local_decls;
      body.insert(body.end(), seq.begin(), seq.end());
      body.push_back(static_cast<uint8_t>(wasm::kOpI32Const));
      body.push_back(0x00);
      body.push_back(static_cast<uint8_t>(wasm::kOpEnd));
      const wasm::BodyCheckResult res =
          wasm::CheckFunctionBody(*analysis, fn.index, body);
      if (!res.ok()) {
        ok = false;
        detail = res.error;
        break;
      }
      checked++;
    }
    const bool forms_seen = seen_ops.count(wasm::kOpDrop) > 0 &&
                            seen_ops.count(wasm::kOpLocalSet) > 0 &&
                            seen_ops.count(wasm::kOpGlobalSet) > 0 &&
                            seen_ops.count(wasm::kOpCall) > 0 &&
                            seen_ops.count(wasm::kOpIf) > 0 &&
                            seen_ops.count(wasm::kOpBlock) > 0;
    checker->Check(
        "wasm synth: EmitVoidSequence passes CheckFunctionBody and hits all "
        "statement forms",
        ok && forms_seen,
        ok ? StringPrintf("%d sequences, %zu distinct opcodes", checked,
                          seen_ops.size())
           : detail);
  }

  // 3. `EmitTopTransform` keeps the stack top type across numeric, v128 and
  // funcref values.
  {
    const std::vector<wasm::ValueType> types = {
        wasm::ValueType::I32(),
        wasm::ValueType::I64(),
        wasm::ValueType::F32(),
        wasm::ValueType::F64(),
        wasm::ValueType::V128(),
        wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kFuncRef, true),
    };
    int checked = 0;
    bool ok = true;
    std::string detail;
    Random rng(303);
    for (const wasm::ValueType& type : types) {
      for (int i = 0; i < 12 && ok; ++i) {
        std::vector<uint8_t> init_val;
        wasm::SynthContext init_ctx{*analysis, fn, rng, numbers, nullptr};
        std::vector<uint8_t> xform;
        std::vector<uint32_t> ops;
        wasm::SynthContext xform_ctx{*analysis, fn, rng, numbers, &ops};
        if (!wasm::EmitValue(init_ctx, type, /*depth=*/0, &init_val) ||
            !wasm::EmitTopTransform(xform_ctx, type, /*depth=*/2, &xform) ||
            xform.empty()) {
          ok = false;
          detail = "EmitTopTransform failed for " + type.ToString();
          break;
        }
        std::vector<uint8_t> body = local_decls;
        body.insert(body.end(), init_val.begin(), init_val.end());
        body.insert(body.end(), xform.begin(), xform.end());
        body.push_back(static_cast<uint8_t>(wasm::kOpDrop));
        body.push_back(static_cast<uint8_t>(wasm::kOpI32Const));
        body.push_back(0x00);
        body.push_back(static_cast<uint8_t>(wasm::kOpEnd));
        const wasm::BodyCheckResult res =
            wasm::CheckFunctionBody(*analysis, fn.index, body);
        if (!res.ok()) {
          ok = false;
          detail = type.ToString() + ": " + res.error;
          break;
        }
        checked++;
      }
    }
    checker->Check(
        "wasm synth: EmitTopTransform outputs pass CheckFunctionBody across "
        "types",
        ok, ok ? StringPrintf("%d transforms checked", checked) : detail);
  }
}

void CheckWasmInsertMutator(Checker* checker) {
  std::unique_ptr<MutatorSet> mutators = MutatorSet::CreateDefault();
  std::unique_ptr<GeneratorSet> generators = GeneratorSet::CreateDefault();
  const Environment& env = Environment::Default();
  Mutator* wasm_ins =
      mutators != nullptr ? mutators->Find("WasmInsert") : nullptr;
  if (!checker->Check("WasmInsert: registered with default weight 0",
                      wasm_ins != nullptr && wasm_ins->weight() == 0.0)) {
    return;
  }

  // 1. No-op without `WasmBytesLiteral` and on damaged bytes.
  {
    std::string err;
    auto plain = Program::Parse("let x = 1 + 2;\n", Lineage{}, &err);
    Random rng(7);
    std::string detail;
    auto res_plain = ApplyMutation(*wasm_ins, *plain, nullptr, rng, env,
                                   *generators, 1, &detail);
    const std::vector<uint8_t> damaged = BuildDamagedWasmModule();
    auto bad_prog = WrapWasmBytesProgram(damaged);
    auto res_bad = ApplyMutation(*wasm_ins, *bad_prog, nullptr, rng, env,
                                 *generators, 1, &detail);
    checker->Check(
        "WasmInsert: returns no-op without WasmBytesLiteral or on invalid "
        "module",
        res_plain == nullptr && res_bad == nullptr);
  }

  // 2. All 4 insert kinds fire on `RandomWasmModule` seeds and 100% of
  // accepted outputs re-analyze as valid.
  {
    constexpr int kSeeds = 60;
    constexpr int kSamplesPerSeed = 5;
    int accepted = 0;
    int valid_after = 0;
    int bad_detail = 0;
    int unchanged = 0;
    std::array<int, 4> kind_counts{};
    std::string first_error;

    for (int s = 1; s <= kSeeds; ++s) {
      Random mod_rng(static_cast<uint64_t>(s));
      WasmModule mod = RandomWasmModule(mod_rng);
      auto prog = WrapWasmBytesProgram(mod.bytes);
      if (prog == nullptr) {
        first_error = StringPrintf("seed %d failed to wrap", s);
        break;
      }
      for (int k = 0; k < kSamplesPerSeed; ++k) {
        Random mut_rng(static_cast<uint64_t>(s) * 1009 +
                       static_cast<uint64_t>(k) * 7919);
        std::string detail;
        auto out = ApplyMutation(*wasm_ins, *prog, nullptr, mut_rng, env,
                                 *generators, 1, &detail);
        if (out == nullptr) {
          continue;
        }
        accepted++;
        const fast::WasmBytesLiteral* lit = FindFirstWasmLiteral(out.get());
        if (lit == nullptr || lit->bytes == mod.bytes) {
          unchanged++;
          if (first_error.empty()) {
            first_error =
                StringPrintf("seed %d sample %d bytes unchanged", s, k);
          }
          continue;
        }
        const bool header_ok = detail.starts_with("func #") &&
                               detail.find(" +") != std::string::npos &&
                               detail.find('[') != std::string::npos &&
                               detail.find(']') != std::string::npos;
        if (header_ok && detail.find(": insert-void [") != std::string::npos) {
          kind_counts[0]++;
        } else if (header_ok &&
                   detail.find(": insert-top [") != std::string::npos) {
          kind_counts[1]++;
        } else if (header_ok &&
                   detail.find(": replace-leaf ") != std::string::npos) {
          kind_counts[2]++;
        } else if (header_ok &&
                   detail.find(": wrap-span ") != std::string::npos) {
          kind_counts[3]++;
        } else {
          bad_detail++;
        }
        std::string aerr;
        if (wasm::AnalyzeModule(lit->bytes, &aerr) != nullptr) {
          valid_after++;
        } else if (first_error.empty()) {
          first_error = StringPrintf("seed %d sample %d (%s) invalid: %s", s, k,
                                     detail.c_str(), aerr.c_str());
        }
      }
    }
    const bool all_kinds = kind_counts[0] > 0 && kind_counts[1] > 0 &&
                           kind_counts[2] > 0 && kind_counts[3] > 0;
    const bool ok = first_error.empty() && accepted > 0 &&
                    valid_after == accepted && bad_detail == 0 &&
                    unchanged == 0 && all_kinds;
    checker->Check(
        "WasmInsert: all 4 kinds fire and 100% of outputs re-analyze valid", ok,
        ok ? StringPrintf("%d/%d valid (void=%d top=%d replace=%d wrap=%d)",
                          valid_after, accepted, kind_counts[0], kind_counts[1],
                          kind_counts[2], kind_counts[3])
           : StringPrintf("accepted=%d valid=%d bad_detail=%d unchanged=%d "
                          "kinds=[%d,%d,%d,%d] %s",
                          accepted, valid_after, bad_detail, unchanged,
                          kind_counts[0], kind_counts[1], kind_counts[2],
                          kind_counts[3], first_error.c_str()));
  }

  // 3. Determinism for a fixed seed.
  {
    constexpr int kSeeds = 20;
    bool det_ok = true;
    int matched = 0;
    std::string det_detail;
    for (int s = 1; s <= kSeeds && det_ok; ++s) {
      Random mod_rng(static_cast<uint64_t>(200 + s));
      WasmModule mod = RandomWasmModule(mod_rng);
      auto prog = WrapWasmBytesProgram(mod.bytes);
      if (prog == nullptr) {
        det_ok = false;
        break;
      }
      const uint64_t seed = 17000 + static_cast<uint64_t>(s) * 41;
      Random r1(seed);
      Random r2(seed);
      std::string d1;
      std::string d2;
      auto out1 = ApplyMutation(*wasm_ins, *prog, nullptr, r1, env, *generators,
                                1, &d1);
      auto out2 = ApplyMutation(*wasm_ins, *prog, nullptr, r2, env, *generators,
                                1, &d2);
      if ((out1 == nullptr) != (out2 == nullptr) || d1 != d2) {
        det_ok = false;
        det_detail = StringPrintf("seed %d diverged (%s vs %s)", s, d1.c_str(),
                                  d2.c_str());
        break;
      }
      if (out1 != nullptr) {
        const fast::WasmBytesLiteral* l1 = FindFirstWasmLiteral(out1.get());
        const fast::WasmBytesLiteral* l2 = FindFirstWasmLiteral(out2.get());
        if (l1 == nullptr || l2 == nullptr || l1->bytes != l2->bytes) {
          det_ok = false;
          det_detail = StringPrintf("seed %d bytes diverged", s);
          break;
        }
        matched++;
      }
    }
    checker->Check(
        "WasmInsert: deterministic for a fixed seed", det_ok && matched > 0,
        det_ok
            ? StringPrintf("%d/%d mutated deterministically", matched, kSeeds)
            : det_detail);
  }

  // 4. Never edits bytes of an `UnreachableGap`.
  {
    const std::vector<uint8_t> mod = BuildUnreachableGapI32Module();
    const std::vector<uint8_t> gap_bytes = {0x41, 0x07, 0x01, 0x0b};
    auto a0 = wasm::AnalyzeModule(mod);
    auto prog = WrapWasmBytesProgram(mod);
    bool ok = a0 != nullptr && a0->functions.size() == 1 &&
              a0->functions[0].unreachable_gaps.size() == 1 && prog != nullptr;
    int edited = 0;
    for (int i = 0; i < 40 && ok; ++i) {
      Random mut_rng(static_cast<uint64_t>(600 + i));
      std::string detail;
      auto out = ApplyMutation(*wasm_ins, *prog, nullptr, mut_rng, env,
                               *generators, 1, &detail);
      if (out == nullptr) {
        continue;
      }
      edited++;
      const fast::WasmBytesLiteral* lit = FindFirstWasmLiteral(out.get());
      auto a1 = lit != nullptr ? wasm::AnalyzeModule(lit->bytes) : nullptr;
      if (a1 == nullptr || a1->functions.size() != 1) {
        ok = false;
        break;
      }
      const bool gap_preserved = std::ranges::any_of(
          a1->functions[0].unreachable_gaps,
          [&](const wasm::UnreachableGap& g) {
            return g.size == gap_bytes.size() &&
                   g.offset + g.size <= lit->bytes.size() &&
                   std::equal(
                       gap_bytes.begin(), gap_bytes.end(),
                       lit->bytes.begin() + static_cast<ptrdiff_t>(g.offset));
          });
      if (!gap_preserved) {
        ok = false;
        break;
      }
    }
    checker->Check("WasmInsert: never edits bytes of an UnreachableGap",
                   ok && edited > 0, StringPrintf("%d edits checked", edited));
  }

  // 5. Enforces `mutators.WasmInsert.max_body_bytes`.
  {
    const std::vector<uint8_t> mod = {
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01,
        0x05, 0x01, 0x60, 0x00, 0x01, 0x7f, 0x03, 0x02, 0x01,
        0x00, 0x0a, 0x06, 0x01, 0x04, 0x00, 0x41, 0x01, 0x0b,
    };
    ScopedTunableRestore restore;
    std::string tun_err;
    constexpr uint32_t kCap = 64;
    bool cap_ok =
        restore.Set("mutators.WasmInsert.max_body_bytes", kCap, &tun_err);
    std::vector<uint8_t> current = mod;
    int edits = 0;
    for (int step = 0; step < 30 && cap_ok; ++step) {
      auto prog = WrapWasmBytesProgram(current);
      if (prog == nullptr) {
        cap_ok = false;
        break;
      }
      Random mut_rng(static_cast<uint64_t>(900 + step));
      std::string detail;
      auto out = ApplyMutation(*wasm_ins, *prog, nullptr, mut_rng, env,
                               *generators, 1, &detail);
      if (out == nullptr) {
        continue;
      }
      const fast::WasmBytesLiteral* lit = FindFirstWasmLiteral(out.get());
      auto a = lit != nullptr ? wasm::AnalyzeModule(lit->bytes) : nullptr;
      if (a == nullptr || a->functions.size() != 1 ||
          a->functions[0].body_size > kCap) {
        cap_ok = false;
        break;
      }
      current = lit->bytes;
      edits++;
    }
    // Also check that a body already at the cap returns no-op.
    std::vector<uint8_t> big_body(61, 0x01);  // 61 `nop` bytes.
    big_body.insert(big_body.begin(), 0x00);  // 0 locals.
    big_body.push_back(0x41);
    big_body.push_back(0x01);
    big_body.push_back(0x0b);  // Total body_size = 65 > 64.
    std::vector<uint8_t> big_mod =
        BuildSingleFuncWasmModule({0x60, 0x00, 0x01, 0x7f}, big_body);
    auto big_prog = WrapWasmBytesProgram(big_mod);
    Random big_rng(77);
    std::string big_detail;
    auto big_out = big_prog != nullptr
                       ? ApplyMutation(*wasm_ins, *big_prog, nullptr, big_rng,
                                       env, *generators, 1, &big_detail)
                       : nullptr;
    checker->Check(
        "WasmInsert: enforces max_body_bytes cap across repeated inserts",
        cap_ok && edits > 0 && big_out == nullptr,
        StringPrintf("%d capped edits checked", edits));
  }

  // 6. `loop_edit_chance=0` skips instructions with `loop_depth > 0`.
  {
    const std::vector<uint8_t> mod = BuildNestedLoopI32Module();
    auto a0 = wasm::AnalyzeModule(mod);
    std::unordered_set<uint32_t> loop_offsets;
    if (a0 != nullptr && !a0->functions.empty()) {
      for (const wasm::InstructionRecord& inst :
           a0->functions[0].instructions) {
        if (inst.loop_depth > 0) {
          loop_offsets.insert(inst.offset);
        }
      }
    }
    ScopedTunableRestore restore;
    std::string tun_err;
    bool gate_ok =
        !loop_offsets.empty() &&
        restore.Set("mutators.WasmInsert.loop_edit_chance", 0.0, &tun_err);
    auto prog = WrapWasmBytesProgram(mod);
    int edited = 0;
    for (int i = 0; i < 50 && gate_ok; ++i) {
      Random mut_rng(static_cast<uint64_t>(800 + i));
      std::string detail;
      auto out = ApplyMutation(*wasm_ins, *prog, nullptr, mut_rng, env,
                               *generators, 1, &detail);
      if (out == nullptr) {
        continue;
      }
      edited++;
      const size_t plus = detail.find(" +");
      const size_t colon = detail.find(": ");
      if (plus == std::string::npos || colon == std::string::npos ||
          colon <= plus + 2) {
        gate_ok = false;
        break;
      }
      const uint32_t off = static_cast<uint32_t>(
          std::strtoul(detail.c_str() + plus + 2, nullptr, 10));
      if (loop_offsets.count(off) > 0) {
        gate_ok = false;
        break;
      }
    }
    checker->Check("WasmInsert: loop_edit_chance=0 skips loop instructions",
                   gate_ok && edited > 0,
                   StringPrintf("%d non-loop edits checked", edited));
  }

  // 7. Zero weights skip `AnalyzeModule`, fallback from empty wrap candidates
  // preserves remaining edit kinds, and parameterized block types work.
  {
    ScopedTunableRestore restore;
    std::string tun_err;
    bool zero_ok =
        restore.Set("mutators.WasmInsert.void_weight", 0.0, &tun_err) &&
        restore.Set("mutators.WasmInsert.transform_weight", 0.0, &tun_err) &&
        restore.Set("mutators.WasmInsert.replace_weight", 0.0, &tun_err) &&
        restore.Set("mutators.WasmInsert.wrap_weight", 0.0, &tun_err);
    const std::vector<uint8_t> damaged = BuildDamagedWasmModule();
    auto bad_prog = WrapWasmBytesProgram(damaged);
    const wasm::TypingStats before = wasm::TypingManager::Instance().Stats();
    Random rng(901);
    std::string detail;
    auto out = bad_prog != nullptr
                   ? ApplyMutation(*wasm_ins, *bad_prog, nullptr, rng, env,
                                   *generators, 1, &detail)
                   : nullptr;
    const wasm::TypingStats after = wasm::TypingManager::Instance().Stats();
    zero_ok = zero_ok && bad_prog != nullptr && out == nullptr &&
              after.analyses == before.analyses &&
              after.failures == before.failures &&
              after.cache_hits == before.cache_hits;

    // 2-instruction body (`unreachable, end`) enters `pending_wrap_funcs` with
    // zero wrap spans, so `wrap_weight=10` must trigger the empty-wrap
    // fallback and fall back to `void_weight=1`.
    bool wrap_fallback_ok =
        restore.Set("mutators.WasmInsert.void_weight", 1.0, &tun_err) &&
        restore.Set("mutators.WasmInsert.wrap_weight", 10.0, &tun_err);
    const std::vector<uint8_t> empty_fn =
        BuildSingleFuncWasmModule({0x60, 0x00, 0x00}, {0x00, 0x00, 0x0b});
    auto empty_prog = WrapWasmBytesProgram(empty_fn);
    int void_fallbacks = 0;
    for (int i = 0; i < 10 && wrap_fallback_ok && empty_prog != nullptr; ++i) {
      Random frng(static_cast<uint64_t>(910 + i));
      std::string fd;
      auto fout = ApplyMutation(*wasm_ins, *empty_prog, nullptr, frng, env,
                                *generators, 1, &fd);
      if (fout != nullptr && fd.find(": insert-void [") != std::string::npos) {
        void_fallbacks++;
      }
    }

    // Parameterized `i32 -> i32` wrap via `ModuleBlockTypeIndex`: wrap
    // `i32.const 1, i32.add` in a module that defines `(func (param i32)
    // (result i32))`.
    bool param_wrap_ok =
        restore.Set("mutators.WasmInsert.void_weight", 0.0, &tun_err) &&
        restore.Set("mutators.WasmInsert.wrap_weight", 10.0, &tun_err);
    const std::vector<uint8_t> param_mod =
        BuildSingleFuncWasmModule({0x60, 0x01, 0x7f, 0x01, 0x7f},
                                  {0x00, 0x20, 0x00, 0x41, 0x01, 0x6a, 0x0b});
    auto param_a = wasm::AnalyzeModule(param_mod);
    std::vector<WasmWrapSpanSite> param_spans;
    if (param_a != nullptr) {
      CollectWasmWrapSpansForFunction(*param_a, param_mod, 0, 8, {},
                                      &param_spans);
    }
    const bool has_non_zero_param_span = std::ranges::any_of(
        param_spans,
        [](const WasmWrapSpanSite& sp) { return !sp.zero_params; });
    param_wrap_ok = param_wrap_ok && has_non_zero_param_span;
    auto param_prog = WrapWasmBytesProgram(param_mod);
    int param_wraps = 0;
    for (int i = 0; i < 20 && param_wrap_ok && param_prog != nullptr; ++i) {
      Random prng(static_cast<uint64_t>(930 + i));
      std::string pd;
      auto pout = ApplyMutation(*wasm_ins, *param_prog, nullptr, prng, env,
                                *generators, 1, &pd);
      if (pout != nullptr) {
        const fast::WasmBytesLiteral* lit = FindFirstWasmLiteral(pout.get());
        if (lit == nullptr || wasm::AnalyzeModule(lit->bytes) == nullptr) {
          param_wrap_ok = false;
          break;
        }
        if (pd.find(": wrap-span ") != std::string::npos) {
          param_wraps++;
        }
      }
    }
    checker->Check(
        "WasmInsert: zero weights skip AnalyzeModule and lazy wrap handles "
        "fallbacks and param sigs",
        zero_ok && wrap_fallback_ok && void_fallbacks > 0 && param_wrap_ok &&
            param_wraps > 0,
        StringPrintf("zero=%d fallback=%d param_wraps=%d", zero_ok ? 1 : 0,
                     void_fallbacks, param_wraps));
  }
}

void CheckBodyEditAndTypingCounters(Checker* checker) {
  const std::vector<uint8_t> mod = BuildRichSynthModule();
  auto analysis = wasm::AnalyzeModule(mod);
  if (!checker->Check("wasm body_edit: test module analyzes",
                      analysis != nullptr && analysis->functions.size() == 3)) {
    return;
  }
  const wasm::FunctionAnalysis& fn = analysis->functions[1];
  // func #1 is `local.get 0`, `end`.
  const wasm::InstructionRecord& inst = fn.instructions[0];
  const wasm::TypingStats before = wasm::TypingManager::Instance().Stats();

  // 1. Valid edit: replace `local.get 0` with `i32.const 42`.
  const std::vector<uint8_t> valid_repl = {0x41, 0x2a};
  const wasm::BodyEditResult applied = wasm::CheckAndApplyBodyEdit(
      mod, &analysis, fn.index, inst.offset, inst.length, valid_repl);
  const wasm::TypingStats after_valid = wasm::TypingManager::Instance().Stats();

  // 2. Type-invalid edit: replace `local.get 0` with `i64.const 1`.
  const std::vector<uint8_t> bad_repl = {0x42, 0x01};
  const wasm::BodyEditResult invalid = wasm::CheckAndApplyBodyEdit(
      mod, &analysis, fn.index, inst.offset, inst.length, bad_repl);
  const wasm::TypingStats after_invalid =
      wasm::TypingManager::Instance().Stats();

  // 3. Size-cap rejection happens before calling `CheckFunctionBody`.
  const std::vector<uint8_t> long_repl(20, 0x01);
  const wasm::BodyEditResult capped = wasm::CheckAndApplyBodyEdit(
      mod, &analysis, fn.index, inst.offset, 0, long_repl, nullptr,
      /*max_body_bytes=*/8);
  const wasm::TypingStats after_cap = wasm::TypingManager::Instance().Stats();

  const bool ok =
      applied.applied() && wasm::AnalyzeModule(applied.new_module) != nullptr &&
      invalid.invalid() && capped.invalid() &&
      after_valid.body_checks == before.body_checks + 1 &&
      after_valid.body_checks_invalid == before.body_checks_invalid &&
      after_invalid.body_checks == after_valid.body_checks + 1 &&
      after_invalid.body_checks_invalid ==
          after_valid.body_checks_invalid + 1 &&
      after_cap.body_checks == after_invalid.body_checks &&
      after_cap.body_checks_invalid == after_invalid.body_checks_invalid;
  checker->Check(
      "wasm body_edit: applies valid edits, rejects invalid ones and updates "
      "typing counters",
      ok);
}

}  // namespace

void RunWasmInsertChecks(Checker* checker) {
  std::string v8_err;
  if (!checker->Check("WasmInsert: V8 initializes",
                      InitializeV8(FuzzConfig().v8_flags, &v8_err), v8_err)) {
    return;
  }
  CheckMetadataAndSynthTables(checker);
  CheckBodyEditAndTypingCounters(checker);
  CheckSynthSequences(checker);
  CheckWasmInsertMutator(checker);
}

}  // namespace redline
