// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/commands/selftest_wasm_js_drive.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "experimental/redline/base/log.h"
#include "experimental/redline/base/v8_runtime.h"
#include "experimental/redline/commands/selftest_wasm_helpers.h"
#include "experimental/redline/core/builder.h"
#include "experimental/redline/core/environment.h"
#include "experimental/redline/core/program.h"
#include "experimental/redline/core/random.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/exec/runner.h"
#include "experimental/redline/fast/parser.h"
#include "experimental/redline/fast/printer.h"
#include "experimental/redline/generators/generator.h"
#include "experimental/redline/generators/wasm_module.h"
#include "experimental/redline/mutators/mutator.h"
#include "experimental/redline/mutators/wasm_drive_helpers.h"
#include "experimental/redline/wasm/inline_edit.h"
#include "experimental/redline/wasm/typing.h"

namespace redline {

namespace {

ProgramPtr ParseSeed(std::string_view source, std::string* err) {
  fast::ParseError perr;
  std::unique_ptr<fast::Tree> tree =
      fast::Parser::ParseScript(source, fast::ParseOptions{}, &perr);
  if (tree == nullptr) {
    if (err != nullptr) {
      *err = perr.ToString();
    }
    return nullptr;
  }
  return Program::FromTree(std::move(tree), {});
}

// Formats raw module bytes into a plain `Uint8Array` JS literal.
std::string FormatBytesArray(const std::vector<uint8_t>& bytes) {
  std::string out = "[";
  for (size_t i = 0; i < bytes.size(); ++i) {
    if (i > 0) {
      out += ", ";
    }
    out += std::to_string(bytes[i]);
  }
  out += ']';
  return out;
}

// Hand-crafted module with imports (func, memory, table, global, tag),
// non-identifier export names, and a custom section `"meta"`.
std::vector<uint8_t> BuildInterfaceTestModule() {
  // clang-format off
  return {
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
      // Type section: type 0 `(i32) -> (i32)`, type 1 `(i32) -> ()`.
      0x01, 0x0a, 0x02, 0x60, 0x01, 0x7f, 0x01, 0x7f, 0x60, 0x01, 0x7f, 0x00,
      // Import section: 5 imports from `"mod-a"`.
      0x02, 0x44, 0x05,
      // func `"mod-a"."f-0"`
      0x05, 0x6d, 0x6f, 0x64, 0x2d, 0x61, 0x03, 0x66, 0x2d, 0x30, 0x00, 0x00,
      // table `"mod-a"."t-0"`
      0x05, 0x6d, 0x6f, 0x64, 0x2d, 0x61, 0x03, 0x74, 0x2d, 0x30, 0x01, 0x70,
      0x01, 0x02, 0x05,
      // mem `"mod-a"."m-0"`
      0x05, 0x6d, 0x6f, 0x64, 0x2d, 0x61, 0x03, 0x6d, 0x2d, 0x30, 0x02, 0x01,
      0x01, 0x04,
      // global `"mod-a"."g-0"`
      0x05, 0x6d, 0x6f, 0x64, 0x2d, 0x61, 0x03, 0x67, 0x2d, 0x30, 0x03, 0x7f,
      0x01,
      // tag `"mod-a"."e-0"`
      0x05, 0x6d, 0x6f, 0x64, 0x2d, 0x61, 0x03, 0x65, 0x2d, 0x30, 0x04, 0x00,
      0x01,
      // Function section: defined func #1 uses type 0.
      0x03, 0x02, 0x01, 0x00,
      // Export section: `"fn-1"`, `"tab-1"`, `"mem-1"`, `"glob-1"`, `"tag-1"`.
      0x07, 0x29, 0x05,
      0x04, 0x66, 0x6e, 0x2d, 0x31, 0x00, 0x01,
      0x05, 0x74, 0x61, 0x62, 0x2d, 0x31, 0x01, 0x00,
      0x05, 0x6d, 0x65, 0x6d, 0x2d, 0x31, 0x02, 0x00,
      0x06, 0x67, 0x6c, 0x6f, 0x62, 0x2d, 0x31, 0x03, 0x00,
      0x05, 0x74, 0x61, 0x67, 0x2d, 0x31, 0x04, 0x00,
      // Code section: func #1 returns param 0.
      0x0a, 0x06, 0x01, 0x04, 0x00, 0x20, 0x00, 0x0b,
      // Custom section `"meta"`.
      0x00, 0x06, 0x04, 0x6d, 0x65, 0x74, 0x61, 0x01,
  };
  // clang-format on
}

// Hand-crafted module with NUL+digit UTF-8 names, `__proto__` and
// `constructor` exports to test strict-mode string quoting and own-property
// lookup guards.
std::vector<uint8_t> BuildAdversarialUtf8Module() {
  // clang-format off
  return {
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
      // Type 0: `(i32) -> (i32)`.
      0x01, 0x06, 0x01, 0x60, 0x01, 0x7f, 0x01, 0x7f,
      // Imports: `"m\x001"."f\x009"` and `"__proto__"."__proto__"`.
      0x02, 0x21, 0x02,
      0x03, 0x6d, 0x00, 0x31, 0x03, 0x66, 0x00, 0x39, 0x00, 0x00,
      0x09, 0x5f, 0x5f, 0x70, 0x72, 0x6f, 0x74, 0x6f, 0x5f, 0x5f,
      0x09, 0x5f, 0x5f, 0x70, 0x72, 0x6f, 0x74, 0x6f, 0x5f, 0x5f, 0x00, 0x00,
      // Defined func #2 of type 0.
      0x03, 0x02, 0x01, 0x00,
      // Exports: `"a\x001"`, `"constructor"`, `"__proto__"`.
      0x07, 0x21, 0x03,
      0x03, 0x61, 0x00, 0x31, 0x00, 0x02,
      0x0b, 0x63, 0x6f, 0x6e, 0x73, 0x74, 0x72, 0x75, 0x63, 0x74, 0x6f, 0x72,
      0x00, 0x02,
      0x09, 0x5f, 0x5f, 0x70, 0x72, 0x6f, 0x74, 0x6f, 0x5f, 0x5f, 0x00, 0x02,
      // Code: func #2 returns param 0.
      0x0a, 0x06, 0x01, 0x04, 0x00, 0x20, 0x00, 0x0b,
      // Custom section `"c\x000"`.
      0x00, 0x05, 0x03, 0x63, 0x00, 0x30, 0x01,
  };
  // clang-format on
}

// Hand-crafted WasmGC module with nullable and non-nullable GC reference
// imports, parameters and results to test `SetNatives(false)` ref synthesis.
std::vector<uint8_t> BuildGcRefModule() {
  // clang-format off
  return {
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
      // Type 0: empty struct.
      // Type 1: `(structref, (ref struct), arrayref, (ref array), eqref,
      //           (ref eq), anyref, (ref any)) -> ((ref struct))`.
      // Type 2: `() -> ((ref struct))`.
      // Type 3: `() -> ((ref array))`.
      0x01, 0x1e, 0x04,
      0x5f, 0x00,
      0x60, 0x08, 0x6b, 0x64, 0x6b, 0x6a, 0x64, 0x6a, 0x6d, 0x64, 0x6d, 0x6e,
      0x64, 0x6e, 0x01, 0x64, 0x6b,
      0x60, 0x00, 0x01, 0x64, 0x6b,
      0x60, 0x00, 0x01, 0x64, 0x6a,
      // Imports: `"m"."s"` (type 2), `"m"."a"` (type 3).
      0x02, 0x0d, 0x02,
      0x01, 0x6d, 0x01, 0x73, 0x00, 0x02,
      0x01, 0x6d, 0x01, 0x61, 0x00, 0x03,
      // Defined func #2 (type 1) and #3 (type 2, zero-arg producer).
      0x03, 0x03, 0x02, 0x01, 0x02,
      // Exports: `"make"` (func #3), `"use"` (func #2).
      0x07, 0x0e, 0x02,
      0x04, 0x6d, 0x61, 0x6b, 0x65, 0x00, 0x03,
      0x03, 0x75, 0x73, 0x65, 0x00, 0x02,
      // Code: both return `struct.new_default 0`.
      0x0a, 0x0d, 0x02,
      0x05, 0x00, 0xfb, 0x01, 0x00, 0x0b,
      0x05, 0x00, 0xfb, 0x01, 0x00, 0x0b,
  };
  // clang-format on
}

void SetSingleMode(std::string_view active_weight) {
  static constexpr std::string_view kWeights[] = {
      "mutators.WasmJsDrive.opt_caller_weight",
      "mutators.WasmJsDrive.tier_drive_weight",
      "mutators.WasmJsDrive.multi_instance_weight",
      "mutators.WasmJsDrive.compile_paths_weight",
      "mutators.WasmJsDrive.jspi_weight",
      "mutators.WasmJsDrive.worker_threads_weight",
      "mutators.WasmJsDrive.memory_lifecycle_weight",
      "mutators.WasmJsDrive.module_lifecycle_weight",
      "mutators.WasmJsDrive.exceptions_stacks_weight",
      "mutators.WasmJsDrive.debugger_profiler_weight",
      "mutators.WasmJsDrive.js_inline_weight",
      "mutators.WasmJsDrive.cross_link_weight",
  };
  TunableRegistry::Instance().Reset();
  std::string err;
  for (std::string_view name : kWeights) {
    TunableRegistry::Instance().Set(name, name == active_weight ? 1.0 : 0.0,
                                    &err);
  }
}

void CheckAllModesAndSeeds(Checker* checker) {
  const Environment& env = Environment::Default();
  auto mutators = MutatorSet::CreateDefault();
  auto generators = GeneratorSet::CreateDefault();
  Mutator* mut = mutators->Find("WasmJsDrive");
  if (!checker->Check("wasm js drive: mutator registered with weight 0",
                      mut != nullptr && mut->weight() == 0.0,
                      mut == nullptr ? "not found" : "")) {
    return;
  }

  SyntaxChecker syntax;

  // Non-Wasm program must be a no-op.
  {
    std::string err;
    ProgramPtr plain = ParseSeed("const x = 1 + 2;", &err);
    Random rng(1);
    std::string detail;
    auto res =
        ApplyMutation(*mut, *plain, nullptr, rng, env, *generators, 1, &detail);
    checker->Check("wasm js drive: returns no-op on non-Wasm program",
                   plain != nullptr && res == nullptr, err);
  }

  // Build 3 seed shapes: bytes-var, inline `new WebAssembly.Module(new
  // Uint8Array(...))`, and raw array var.
  const std::vector<uint8_t> mod_bytes = BuildInterfaceTestModule();
  const std::string arr_text = FormatBytesArray(mod_bytes);
  const std::array<std::pair<const char*, std::string>, 3> seeds = {{
      {"bytes-var", "const b0 = new Uint8Array(" + arr_text + ");\n"},
      {"inline-mod", "try { new WebAssembly.Module(new Uint8Array(" + arr_text +
                         ")); } catch (e) {}\n"},
      {"array-var", "const raw0 = " + arr_text + ";\n"},
  }};

  struct ModeCheck {
    const char* name;
    const char* weight_tunable;
    const char* expected_token;
  };
  static constexpr std::array<ModeCheck, 12> kModes = {{
      {"opt-caller", "mutators.WasmJsDrive.opt_caller_weight",
       "%OptimizeFunctionOnNextCall"},
      {"tier-drive", "mutators.WasmJsDrive.tier_drive_weight",
       "%WasmTierUpFunction"},
      {"multi-instance", "mutators.WasmJsDrive.multi_instance_weight",
       "WebAssembly.Module.imports"},
      {"compile-paths", "mutators.WasmJsDrive.compile_paths_weight",
       "WebAssembly.Module.customSections"},
      {"jspi", "mutators.WasmJsDrive.jspi_weight", "WebAssembly.promising"},
      {"worker-threads", "mutators.WasmJsDrive.worker_threads_weight",
       "Atomics.notify"},
      {"memory-lifecycle", "mutators.WasmJsDrive.memory_lifecycle_weight",
       "toResizableBuffer"},
      {"module-lifecycle", "mutators.WasmJsDrive.module_lifecycle_weight",
       "%WasmTriggerCodeGC"},
      {"exceptions-stacks", "mutators.WasmJsDrive.exceptions_stacks_weight",
       "Error.prepareStackTrace"},
      {"debugger-profiler", "mutators.WasmJsDrive.debugger_profiler_weight",
       "d8.profiler.setOnProfileEndListener"},
      {"js-inline", "mutators.WasmJsDrive.js_inline_weight", "%OptimizeOsr"},
      {"cross-link", "mutators.WasmJsDrive.cross_link_weight", "Object.hasOwn"},
  }};

  int total_checked = 0;
  int total_ok = 0;
  std::string first_fail;

  for (const ModeCheck& mc : kModes) {
    SetSingleMode(mc.weight_tunable);
    for (const auto& [seed_name, seed_src] : seeds) {
      std::string parse_err;
      ProgramPtr seed = ParseSeed(seed_src, &parse_err);
      Random rng(42);
      std::string detail;
      auto tree = ApplyMutation(*mut, *seed, nullptr, rng, env, *generators, 1,
                                &detail);
      ++total_checked;
      if (tree == nullptr) {
        if (first_fail.empty()) {
          first_fail = StringPrintf("%s/%s: no-op", mc.name, seed_name);
        }
        continue;
      }
      const std::string printed = fast::Print(tree->root());
      std::string v8_err;
      const bool v8_ok = syntax.Accepts(printed, &v8_err);
      fast::ParseError rep_err;
      auto reparsed =
          fast::Parser::ParseScript(printed, fast::ParseOptions{}, &rep_err);
      const bool has_token =
          printed.find(mc.expected_token) != std::string::npos;
      if (v8_ok && reparsed != nullptr && has_token) {
        ++total_ok;
      } else if (first_fail.empty()) {
        first_fail =
            StringPrintf("%s/%s: v8=%d reparse=%d tok=%d err=%s", mc.name,
                         seed_name, v8_ok ? 1 : 0, reparsed != nullptr ? 1 : 0,
                         has_token ? 1 : 0, v8_err.c_str());
      }
    }
  }
  TunableRegistry::Instance().Reset();
  checker->Check(
      "wasm js drive: all 12 modes accept non-identifier names and 3 seed "
      "shapes",
      total_ok == total_checked,
      total_ok == total_checked
          ? StringPrintf("%d/%d mode-seed pairs valid", total_ok, total_checked)
          : first_fail);

  // Determinism check: identical seed produces identical output.
  {
    std::string err;
    ProgramPtr seed = ParseSeed(seeds[0].second, &err);
    Random r1(777);
    Random r2(777);
    std::string d1;
    std::string d2;
    auto t1 = ApplyMutation(*mut, *seed, nullptr, r1, env, *generators, 1, &d1);
    auto t2 = ApplyMutation(*mut, *seed, nullptr, r2, env, *generators, 1, &d2);
    const bool ok = t1 != nullptr && t2 != nullptr &&
                    fast::Print(t1->root()) == fast::Print(t2->root()) &&
                    d1 == d2;
    checker->Check("wasm js drive: identical seed produces identical output",
                   ok, ok ? d1 : "output mismatch");
  }

  // `SetNatives(false)` must emit zero `%` native calls across all modes on
  // both standard and WasmGC reference modules.
  {
    const std::string gc_seed_src = "const b0 = new Uint8Array(" +
                                    FormatBytesArray(BuildGcRefModule()) +
                                    ");\n";
    const std::array<std::pair<const char*, std::string>, 2> nat_seeds = {{
        {"interface", seeds[0].second},
        {"wasm-gc", gc_seed_src},
    }};
    mut->SetNatives(false);
    int clean = 0;
    int total = 0;
    std::string bad;
    for (const auto& [sname, ssrc] : nat_seeds) {
      for (const ModeCheck& mc : kModes) {
        SetSingleMode(mc.weight_tunable);
        std::string err;
        ProgramPtr seed = ParseSeed(ssrc, &err);
        Random rng(123);
        std::string detail;
        auto tree = ApplyMutation(*mut, *seed, nullptr, rng, env, *generators,
                                  1, &detail);
        ++total;
        if (tree == nullptr) {
          if (bad.empty()) {
            bad = StringPrintf("%s/%s: no-op", sname, mc.name);
          }
          continue;
        }
        const std::string printed = fast::Print(tree->root());
        std::string v8_err;
        const bool v8_ok = syntax.Accepts(printed, &v8_err);
        const bool no_pct = printed.find('%') == std::string::npos;
        if (v8_ok && no_pct) {
          ++clean;
        } else if (bad.empty()) {
          bad = StringPrintf("%s/%s: v8=%d no_pct=%d", sname, mc.name,
                             v8_ok ? 1 : 0, no_pct ? 1 : 0);
        }
      }
    }
    mut->SetNatives(true);
    TunableRegistry::Instance().Reset();
    checker->Check(
        "wasm js drive: SetNatives(false) emits valid JS with zero % natives",
        clean == total,
        clean == total
            ? StringPrintf("%d/%d mode-module pairs clean", clean, total)
            : bad);
  }

  // Strict-mode adversarial UTF-8 names (NUL followed by digits, `__proto__`,
  // `constructor`) must quote without legacy octal escapes and guard own
  // property lookup.
  {
    const std::string adv_src = "\"use strict\";\nconst b0 = new Uint8Array(" +
                                FormatBytesArray(BuildAdversarialUtf8Module()) +
                                ");\n";
    int ok_count = 0;
    int total = 0;
    std::string bad;
    for (const ModeCheck& mc : kModes) {
      SetSingleMode(mc.weight_tunable);
      std::string err;
      ProgramPtr seed = ParseSeed(adv_src, &err);
      Random rng(500);
      std::string detail;
      auto tree = ApplyMutation(*mut, *seed, nullptr, rng, env, *generators, 1,
                                &detail);
      ++total;
      if (tree == nullptr) {
        if (bad.empty()) {
          bad = StringPrintf("%s: no-op", mc.name);
        }
        continue;
      }
      const std::string printed = fast::Print(tree->root());
      std::string v8_err;
      const bool v8_ok = syntax.Accepts(printed, &v8_err);
      fast::ParseError rep_err;
      auto reparsed =
          fast::Parser::ParseScript(printed, fast::ParseOptions{}, &rep_err);
      const bool no_octal = printed.find("\\00") == std::string::npos &&
                            printed.find("\\01") == std::string::npos &&
                            printed.find("\\09") == std::string::npos;
      const bool has_hex_nul = printed.find("\\x00") != std::string::npos;
      const bool has_own = printed.find("Object.hasOwn") != std::string::npos;
      if (v8_ok && reparsed != nullptr && no_octal && has_hex_nul && has_own) {
        ++ok_count;
      } else if (bad.empty()) {
        bad = StringPrintf("%s: v8=%d rep=%d no_oct=%d hex=%d own=%d err=%s",
                           mc.name, v8_ok ? 1 : 0, reparsed != nullptr ? 1 : 0,
                           no_octal ? 1 : 0, has_hex_nul ? 1 : 0,
                           has_own ? 1 : 0, v8_err.c_str());
      }
    }
    TunableRegistry::Instance().Reset();
    checker->Check(
        "wasm js drive: strict mode NUL+digit and prototype names stay valid",
        ok_count == total,
        ok_count == total ? StringPrintf("%d/%d modes valid", ok_count, total)
                          : bad);
  }

  // Facility modes keep weight 0 for noisy threads/profiler, emit required
  // guards, and support cross-instance tables and adaptive stack overflow.
  {
    TunableRegistry::Instance().Reset();
    const Tunable* worker_t = TunableRegistry::Instance().Find(
        "mutators.WasmJsDrive.worker_threads_weight");
    const Tunable* mem_t = TunableRegistry::Instance().Find(
        "mutators.WasmJsDrive.memory_lifecycle_weight");
    const Tunable* exc_t = TunableRegistry::Instance().Find(
        "mutators.WasmJsDrive.exceptions_stacks_weight");
    const Tunable* dbg_t = TunableRegistry::Instance().Find(
        "mutators.WasmJsDrive.debugger_profiler_weight");
    const double worker_def = worker_t != nullptr ? (*worker_t)() : -1.0;
    const double mem_def = mem_t != nullptr ? (*mem_t)() : -1.0;
    const double exc_def = exc_t != nullptr ? (*exc_t)() : -1.0;
    const double dbg_def = dbg_t != nullptr ? (*dbg_t)() : -1.0;
    bool fac_ok =
        worker_def == 0.0 && mem_def == 0.0 && exc_def == 0.0 && dbg_def == 0.0;
    std::string fac_msg;
    if (!fac_ok) {
      fac_msg =
          StringPrintf("default weights worker=%.2f mem=%.2f exc=%.2f dbg=%.2f",
                       worker_def, mem_def, exc_def, dbg_def);
    }

    struct FacilityCheck {
      const char* weight;
      const char* required_a;
      const char* required_b;
    };
    static constexpr std::array<FacilityCheck, 5> kFacChecks = {{
        {"mutators.WasmJsDrive.worker_threads_weight",
         "globalThis.onmessage =", "terminateAndWait"},
        {"mutators.WasmJsDrive.memory_lifecycle_weight",
         "transferToFixedLength", "maxByteLength"},
        {"mutators.WasmJsDrive.module_lifecycle_weight", "WebAssembly.compile",
         "%FlushLiftoffCode"},
        {"mutators.WasmJsDrive.exceptions_stacks_weight",
         "Error.prepareStackTrace = undefined", "RangeError"},
        {"mutators.WasmJsDrive.debugger_profiler_weight", "debugger;",
         "console.profileEnd"},
    }};
    const std::string seed_src = "const b0 = new Uint8Array(" +
                                 FormatBytesArray(BuildInterfaceTestModule()) +
                                 ");\n";
    for (const FacilityCheck& fc : kFacChecks) {
      if (!fac_ok) {
        break;
      }
      SetSingleMode(fc.weight);
      std::string err;
      ProgramPtr seed = ParseSeed(seed_src, &err);
      Random rng(99);
      std::string detail;
      auto tree = ApplyMutation(*mut, *seed, nullptr, rng, env, *generators, 1,
                                &detail);
      if (tree == nullptr) {
        fac_ok = false;
        fac_msg = StringPrintf("%s: no-op", fc.weight);
        break;
      }
      const std::string printed = fast::Print(tree->root());
      std::string v8_err;
      const bool v8_ok = syntax.Accepts(printed, &v8_err);
      const bool has_a = printed.find(fc.required_a) != std::string::npos;
      const bool has_b = printed.find(fc.required_b) != std::string::npos;
      if (!v8_ok || !has_a || !has_b) {
        fac_ok = false;
        fac_msg =
            StringPrintf("%s: v8=%d a=%d b=%d err=%s", fc.weight, v8_ok ? 1 : 0,
                         has_a ? 1 : 0, has_b ? 1 : 0, v8_err.c_str());
        break;
      }
    }
    TunableRegistry::Instance().Reset();
    checker->Check(
        "wasm js drive: facility modes preserve noisy-mode zero weights and "
        "required guards",
        fac_ok, fac_ok ? "5/5 facility modes verified" : fac_msg);
  }

  // Check profiler setup binding and guarded Memory/Tag allocations.
  {
    const std::string seed_src = "const b0 = new Uint8Array(" +
                                 FormatBytesArray(BuildInterfaceTestModule()) +
                                 ");\n";
    auto run_mode = [&](const char* weight, std::string* printed_out) {
      SetSingleMode(weight);
      std::string err;
      ProgramPtr seed = ParseSeed(seed_src, &err);
      Random rng(99);
      std::string detail;
      auto tree = ApplyMutation(*mut, *seed, nullptr, rng, env, *generators, 1,
                                &detail);
      if (tree == nullptr) {
        return false;
      }
      *printed_out = fast::Print(tree->root());
      return true;
    };
    auto all_allocs_inside_try = [](const std::string& src,
                                    const char* needle) {
      std::vector<std::string_view> lines;
      size_t start = 0;
      while (start <= src.size()) {
        size_t nl = src.find('\n', start);
        if (nl == std::string::npos) {
          lines.push_back(std::string_view(src).substr(start));
          break;
        }
        lines.push_back(std::string_view(src).substr(start, nl - start));
        start = nl + 1;
      }
      int found = 0;
      for (size_t i = 0; i < lines.size(); ++i) {
        if (lines[i].find(needle) == std::string_view::npos) {
          continue;
        }
        ++found;
        bool has_try = false;
        for (size_t back = 1; back <= 2 && i >= back; ++back) {
          if (lines[i - back].find("try {") != std::string_view::npos) {
            has_try = true;
            break;
          }
        }
        if (!has_try) {
          return false;
        }
      }
      return found > 0;
    };

    std::string dbg_src;
    std::string mem_src;
    std::string exc_src;
    bool guard_ok =
        run_mode("mutators.WasmJsDrive.debugger_profiler_weight", &dbg_src) &&
        run_mode("mutators.WasmJsDrive.memory_lifecycle_weight", &mem_src) &&
        run_mode("mutators.WasmJsDrive.exceptions_stacks_weight", &exc_src);
    std::string guard_msg = "emit failed";
    if (guard_ok) {
      std::string stripped;
      size_t start = 0;
      bool saw_combined_listener = false;
      bool saw_prof_assign_elsewhere = false;
      while (start <= dbg_src.size()) {
        size_t nl = dbg_src.find('\n', start);
        std::string_view line =
            nl == std::string::npos
                ? std::string_view(dbg_src).substr(start)
                : std::string_view(dbg_src).substr(start, nl - start);
        if (line.find("setOnProfileEndListener") != std::string_view::npos) {
          if (line.find("wprof") != std::string_view::npos &&
              line.find("= true") != std::string_view::npos) {
            saw_combined_listener = true;
          }
        } else {
          if (line.find("wprof") != std::string_view::npos &&
              line.find("= true") != std::string_view::npos) {
            saw_prof_assign_elsewhere = true;
          }
          stripped.append(line);
          stripped.push_back('\n');
        }
        if (nl == std::string::npos) {
          break;
        }
        start = nl + 1;
      }
      std::string strip_err;
      const bool strip_valid = syntax.Accepts(stripped, &strip_err);
      const bool mem_guarded =
          all_allocs_inside_try(mem_src, "new WebAssembly.Memory");
      const bool tag_guarded =
          all_allocs_inside_try(exc_src, "new WebAssembly.Tag");
      guard_ok = saw_combined_listener && !saw_prof_assign_elsewhere &&
                 strip_valid && mem_guarded && tag_guarded;
      if (!guard_ok) {
        guard_msg = StringPrintf("comb=%d else=%d strip=%d(%s) mem=%d tag=%d",
                                 saw_combined_listener ? 1 : 0,
                                 saw_prof_assign_elsewhere ? 1 : 0,
                                 strip_valid ? 1 : 0, strip_err.c_str(),
                                 mem_guarded ? 1 : 0, tag_guarded ? 1 : 0);
      }
    }
    TunableRegistry::Instance().Reset();
    checker->Check(
        "wasm js drive: profiler readiness shares setup statement and "
        "Memory/Tag allocs stay inside try",
        guard_ok,
        guard_ok ? "combined listener-ready + guarded Memory/Tag" : guard_msg);
  }

  // Reusing a nullable or `{}` `exports` variable must normalize it and check
  // `Object.hasOwn`, and `tier_debug_chance=1` must emit paired debug natives.
  {
    const std::string null_exp_src =
        "const b0 = new Uint8Array(" +
        FormatBytesArray(BuildAdversarialUtf8Module()) +
        ");\nlet exp = null;\ntry {\n"
        "  exp = new WebAssembly.Instance(new WebAssembly.Module(b0), "
        "{}).exports;\n} catch {}\n";
    bool ok = true;
    std::string fail_msg;
    for (const char* w : {"mutators.WasmJsDrive.opt_caller_weight",
                          "mutators.WasmJsDrive.tier_drive_weight"}) {
      SetSingleMode(w);
      std::string err;
      TunableRegistry::Instance().Set("mutators.WasmJsDrive.tier_debug_chance",
                                      1.0, &err);
      ProgramPtr seed = ParseSeed(null_exp_src, &err);
      Random rng(77);
      std::string detail;
      auto tree = ApplyMutation(*mut, *seed, nullptr, rng, env, *generators, 1,
                                &detail);
      if (tree == nullptr) {
        ok = false;
        fail_msg = StringPrintf("%s: no-op", w);
        break;
      }
      const std::string printed = fast::Print(tree->root());
      std::string v8_err;
      const bool v8_ok = syntax.Accepts(printed, &v8_err);
      const bool has_norm =
          printed.find("typeof exp === \"object\"") != std::string::npos;
      const bool has_own = printed.find("Object.hasOwn") != std::string::npos;
      const bool has_debug =
          std::string_view(w) != "mutators.WasmJsDrive.tier_drive_weight" ||
          (printed.find("%WasmEnterDebugging") != std::string::npos &&
           printed.find("%WasmLeaveDebugging") != std::string::npos);
      if (!v8_ok || !has_norm || !has_own || !has_debug) {
        ok = false;
        fail_msg =
            StringPrintf("%s: v8=%d norm=%d own=%d dbg=%d err=%s", w,
                         v8_ok ? 1 : 0, has_norm ? 1 : 0, has_own ? 1 : 0,
                         has_debug ? 1 : 0, v8_err.c_str());
        break;
      }
    }
    TunableRegistry::Instance().Reset();
    checker->Check(
        "wasm js drive: guards null reused exports and emits paired debug "
        "cycle when enabled",
        ok, ok ? "opt_caller and tier_drive guarded" : fail_msg);
  }

  // `js-inline` defaults to weight 0, exercises WKI/FastAPI/GC/deopt/OSR
  // callers, and produces deterministic output.
  {
    TunableRegistry::Instance().Reset();
    const Tunable* jsi_w = TunableRegistry::Instance().Find(
        "mutators.WasmJsDrive.js_inline_weight");
    const bool def_zero = jsi_w != nullptr && (*jsi_w)() == 0.0;

    SetSingleMode("mutators.WasmJsDrive.js_inline_weight");
    const std::string seed_src = "const b0 = new Uint8Array(" +
                                 FormatBytesArray(BuildInterfaceTestModule()) +
                                 ");\n";
    std::string err;
    ProgramPtr seed = ParseSeed(seed_src, &err);
    Random rng1(2026);
    Random rng2(2026);
    std::string detail1;
    std::string detail2;
    auto t1 = ApplyMutation(*mut, *seed, nullptr, rng1, env, *generators, 1,
                            &detail1);
    auto t2 = ApplyMutation(*mut, *seed, nullptr, rng2, env, *generators, 1,
                            &detail2);
    const std::string p1 = t1 != nullptr ? fast::Print(t1->root()) : "";
    const std::string p2 = t2 != nullptr ? fast::Print(t2->root()) : "";
    std::string v8_err;
    const bool v8_ok = !p1.empty() && syntax.Accepts(p1, &v8_err);
    const bool det_ok = p1 == p2 && detail1 == detail2;
    const bool has_wki =
        p1.find("DataView.prototype") != std::string::npos &&
        p1.find("Number.prototype") != std::string::npos &&
        p1.find("String.prototype") != std::string::npos &&
        p1.find("FastCAPI") != std::string::npos &&
        p1.find("importedStringConstants") != std::string::npos;
    const bool has_osr = p1.find("%OptimizeOsr") != std::string::npos;
    const bool has_deopt3 = p1.find("valueOf") != std::string::npos;

    // Zero append probability preserves module bytes while still driving.
    TunableRegistry::Instance().Set(
        "mutators.WasmJsDrive.js_inline_append_chance", 0.0, &err);
    Random rng3(7);
    auto t_noapp =
        ApplyMutation(*mut, *seed, nullptr, rng3, env, *generators, 1, &err);
    const std::string p_noapp =
        t_noapp != nullptr ? fast::Print(t_noapp->root()) : "";
    const std::string seed_bytes_arr =
        FormatBytesArray(BuildInterfaceTestModule());
    const bool noapp_ok = !p_noapp.empty() && syntax.Accepts(p_noapp, &err) &&
                          p_noapp.find(seed_bytes_arr) != std::string::npos &&
                          p_noapp.find("inl_mks_") == std::string::npos &&
                          p_noapp.find("inl_s_") == std::string::npos;

    // Program limits cap chained `WasmJsDrive` steps and obey higher bounds.
    SetSingleMode("mutators.WasmJsDrive.js_inline_weight");
    Random r_cap(123);
    ProgramPtr cur_cap = seed;
    int cap_steps = 0;
    bool cap_stopped = false;
    bool cap_resumed = false;
    for (int step = 0; step < 12; ++step) {
      auto next = ApplyMutation(*mut, *cur_cap, nullptr, r_cap, env,
                                *generators, 1, &err);
      if (next == nullptr) {
        cap_stopped = (cap_steps >= 2);
        break;
      }
      ++cap_steps;
      cur_cap = Program::FromTree(std::move(next), {});
    }
    if (cap_stopped) {
      TunableRegistry::Instance().Set(
          "mutators.WasmJsDrive.max_program_modules", 32, &err);
      TunableRegistry::Instance().Set(
          "mutators.WasmJsDrive.max_program_wasm_bytes", 262144, &err);
      TunableRegistry::Instance().Set(
          "mutators.WasmJsDrive.max_program_drivers", 64, &err);
      auto next_high = ApplyMutation(*mut, *cur_cap, nullptr, r_cap, env,
                                     *generators, 1, &err);
      cap_resumed = (next_high != nullptr);
    }
    TunableRegistry::Instance().Reset();

    // Non-instantiation opt intrinsics and multi-instance drivers do not block
    // default `WasmJsDrive`, while true driver saturation still stops it.
    SetSingleMode("mutators.WasmJsDrive.opt_caller_weight");
    const std::string bytes_arr = FormatBytesArray(BuildInterfaceTestModule());
    std::string opt_seed_src =
        "const b0 = new Uint8Array(" + bytes_arr +
        ");\n"
        "const m0 = new WebAssembly.Module(b0);\n"
        "const i0 = new WebAssembly.Instance(m0, {'mod-a': {'f-0': x => x, "
        "'t-0': new WebAssembly.Table({initial: 2, maximum: 5, element: "
        "'anyfunc'}), 'm-0': new WebAssembly.Memory({initial: 1, maximum: 4}), "
        "'g-0': new WebAssembly.Global({value: 'i32', mutable: true}, 0), "
        "'e-0': new WebAssembly.Tag({parameters: ['i32']})}});\n"
        "const b1 = new Uint8Array(" +
        bytes_arr +
        ");\n"
        "const i1 = new WebAssembly.Instance(new WebAssembly.Module(b1), {});\n"
        "const raw = d8.wasm.serializeModule(m0);\n"
        "for (let k = 0; k < 8; ++k) {\n"
        "  function h() { return k; }\n"
        "  %PrepareFunctionForOptimization(h);\n"
        "  h(); h();\n"
        "}\n"
        "%WasmTriggerTierUpForTesting(i0.exports['fn-1']);\n";
    ProgramPtr opt_seed = ParseSeed(opt_seed_src, &err);
    Random r_opt(456);
    auto opt_mut = opt_seed != nullptr
                       ? ApplyMutation(*mut, *opt_seed, nullptr, r_opt, env,
                                       *generators, 1, &err)
                       : nullptr;
    const bool opt_not_blocked =
        opt_mut != nullptr &&
        syntax.Accepts(fast::Print(opt_mut->root()), &err);

    std::string sat_seed_src = "const b0 = new Uint8Array(" + bytes_arr +
                               ");\n"
                               "const m0 = new WebAssembly.Module(b0);\n";
    for (int i = 0; i < 12; ++i) {
      sat_seed_src +=
          StringPrintf("const i%d = new WebAssembly.Instance(m0, {});\n", i);
    }
    ProgramPtr sat_seed = ParseSeed(sat_seed_src, &err);
    Random r_sat(457);
    const bool sat_blocked = sat_seed != nullptr &&
                             ApplyMutation(*mut, *sat_seed, nullptr, r_sat, env,
                                           *generators, 1, &err) == nullptr;
    TunableRegistry::Instance().Reset();

    checker->Check(
        "wasm js drive: js-inline keeps weight 0, hits WKI/OSR/deopt3, "
        "and respects limits",
        def_zero && v8_ok && det_ok && has_wki && has_osr && has_deopt3 &&
            noapp_ok && cap_stopped && cap_resumed && opt_not_blocked &&
            sat_blocked,
        StringPrintf("def0=%d v8=%d(%s) det=%d wki=%d osr=%d d3=%d noapp=%d "
                     "cap=%d(%d) res=%d opt=%d sat=%d",
                     def_zero ? 1 : 0, v8_ok ? 1 : 0, v8_err.c_str(),
                     det_ok ? 1 : 0, has_wki ? 1 : 0, has_osr ? 1 : 0,
                     has_deopt3 ? 1 : 0, noapp_ok ? 1 : 0, cap_stopped ? 1 : 0,
                     cap_steps, cap_resumed ? 1 : 0, opt_not_blocked ? 1 : 0,
                     sat_blocked ? 1 : 0));
  }

  // Test cache-evicted deserializeModule, wrapper tier-up loops, code logging,
  // and JSPI debugger hooks (each inert by default).
  {
    TunableRegistry::Instance().Reset();
    const char* kZeroDefaults[] = {
        "mutators.WasmJsDrive.serialize_evict_cache_chance",
        "mutators.WasmJsDrive.deserialize_mismatch_chance",
        "mutators.WasmJsDrive.jspi_debug_hook_chance",
        "mutators.WasmJsDrive.wrapper_tierup_chance",
        "mutators.WasmJsDrive.code_logging_chance",
    };
    bool def_ok = true;
    for (const char* key : kZeroDefaults) {
      const Tunable* tun = TunableRegistry::Instance().Find(key);
      if (tun == nullptr || (*tun)() != 0.0) {
        def_ok = false;
      }
    }
    const Tunable* calls_tun = TunableRegistry::Instance().Find(
        "mutators.WasmJsDrive.wrapper_tierup_calls");
    def_ok = def_ok && calls_tun != nullptr && calls_tun->AsInt() == 1024;

    std::string err;
    const std::string seed_src = "const b0 = new Uint8Array(" +
                                 FormatBytesArray(BuildInterfaceTestModule()) +
                                 ");\n";
    ProgramPtr seed = ParseSeed(seed_src, &err);
    auto mutate_with =
        [&](const char* mode_weight,
            std::initializer_list<std::pair<const char*, double>> overrides,
            bool natives, uint64_t seed_val, std::string* printed) -> bool {
      SetSingleMode(mode_weight);
      for (const auto& [k, v] : overrides) {
        if (!TunableRegistry::Instance().Set(k, v, &err)) {
          return false;
        }
      }
      mut->SetNatives(natives);
      Random rng(seed_val);
      std::string detail;
      auto tree = ApplyMutation(*mut, *seed, nullptr, rng, env, *generators, 1,
                                &detail);
      mut->SetNatives(true);
      if (tree == nullptr) {
        err = "no-op";
        return false;
      }
      *printed = fast::Print(tree->root());
      fast::ParseError rep_err;
      auto rep =
          fast::Parser::ParseScript(*printed, fast::ParseOptions{}, &rep_err);
      return syntax.Accepts(*printed, &err) && rep != nullptr;
    };

    std::string cp_src;
    const bool cp_ok =
        seed != nullptr &&
        mutate_with("mutators.WasmJsDrive.compile_paths_weight",
                    {{"mutators.WasmJsDrive.serialize_chance", 1.0},
                     {"mutators.WasmJsDrive.serialize_evict_cache_chance", 1.0},
                     {"mutators.WasmJsDrive.deserialize_mismatch_chance", 1.0},
                     {"mutators.WasmJsDrive.code_logging_chance", 1.0}},
                    true, 99, &cp_src) &&
        cp_src.find("serializeModule") != std::string::npos &&
        cp_src.find("deserializeModule") != std::string::npos &&
        cp_src.find("() =>") != std::string::npos &&
        cp_src.find("gc()") != std::string::npos &&
        cp_src.find("%EnableCodeLoggingForTesting()") != std::string::npos &&
        cp_src.find("115, 109") != std::string::npos;

    std::string cp_nonat;
    const bool cp_nonat_ok =
        seed != nullptr &&
        mutate_with("mutators.WasmJsDrive.compile_paths_weight",
                    {{"mutators.WasmJsDrive.serialize_chance", 1.0},
                     {"mutators.WasmJsDrive.serialize_evict_cache_chance", 1.0},
                     {"mutators.WasmJsDrive.code_logging_chance", 1.0}},
                    false, 99, &cp_nonat) &&
        cp_nonat.find('%') == std::string::npos;

    std::string td_src;
    const bool td_ok =
        seed != nullptr &&
        mutate_with("mutators.WasmJsDrive.tier_drive_weight",
                    {{"mutators.WasmJsDrive.wrapper_tierup_chance", 1.0},
                     {"mutators.WasmJsDrive.code_logging_chance", 1.0}},
                    true, 100, &td_src) &&
        td_src.find("< 1024") != std::string::npos &&
        td_src.find("break;") != std::string::npos &&
        td_src.find("%EnableCodeLoggingForTesting()") != std::string::npos;

    std::string td_nonat;
    const bool td_nonat_ok =
        seed != nullptr &&
        mutate_with("mutators.WasmJsDrive.tier_drive_weight",
                    {{"mutators.WasmJsDrive.wrapper_tierup_chance", 1.0},
                     {"mutators.WasmJsDrive.code_logging_chance", 1.0}},
                    false, 100, &td_nonat) &&
        td_nonat.find("< 1024") != std::string::npos &&
        td_nonat.find('%') == std::string::npos;

    std::string jspi_src;
    const bool jspi_ok =
        seed != nullptr &&
        mutate_with("mutators.WasmJsDrive.jspi_weight",
                    {{"mutators.WasmJsDrive.jspi_debug_hook_chance", 1.0}},
                    false, 101, &jspi_src) &&
        jspi_src.find("d8.debugger.enable()") != std::string::npos &&
        jspi_src.find("finally") != std::string::npos &&
        jspi_src.find("d8.debugger.disable()") != std::string::npos &&
        jspi_src.find("WebAssembly.promising") != std::string::npos &&
        jspi_src.find('%') == std::string::npos;

    TunableRegistry::Instance().Reset();
    checker->Check(
        "wasm js drive: cache eviction, mismatch, wrapper tier-up, logging, "
        "and jspi debugger hook",
        def_ok && cp_ok && cp_nonat_ok && td_ok && td_nonat_ok && jspi_ok,
        StringPrintf("def=%d cp=%d cp_nn=%d td=%d td_nn=%d jspi=%d err=%s",
                     def_ok ? 1 : 0, cp_ok ? 1 : 0, cp_nonat_ok ? 1 : 0,
                     td_ok ? 1 : 0, td_nonat_ok ? 1 : 0, jspi_ok ? 1 : 0,
                     err.c_str()));

    // Check GC API probes, exception natives, extended WKI, and js-prototypes.
    std::string ext_err;
    const std::vector<uint8_t> ext_mod = wasm::BuildExtWellKnownImportsModule();
    const bool ext_mod_ok = wasm::AnalyzeModule(ext_mod, &ext_err) != nullptr;
    std::string proto_err;
    const std::vector<uint8_t> proto_mod = wasm::BuildJsPrototypesModule();
    const bool proto_mod_ok =
        wasm::AnalyzeModule(proto_mod, &proto_err) != nullptr;

    TunableRegistry::Instance().Reset();
    bool api_def_zero = true;
    for (const char* k : {"mutators.WasmJsDrive.api_probes_chance",
                          "mutators.WasmJsDrive.exception_natives_chance",
                          "mutators.WasmJsDrive.js_inline_ext_wki_chance",
                          "mutators.WasmJsDrive.js_inline_proto_chance"}) {
      const Tunable* tun = TunableRegistry::Instance().Find(k);
      if (tun == nullptr || (*tun)() != 0.0) {
        api_def_zero = false;
      }
    }

    std::string mi_src;
    const bool mi_ok =
        seed != nullptr &&
        mutate_with("mutators.WasmJsDrive.multi_instance_weight",
                    {{"mutators.WasmJsDrive.api_probes_chance", 1.0},
                     {"mutators.WasmJsDrive.exception_natives_chance", 1.0}},
                    true, 102, &mi_src) &&
        mi_src.find("i31ref") != std::string::npos &&
        mi_src.find("arrayref") != std::string::npos &&
        mi_src.find("v128") != std::string::npos &&
        mi_src.find("traceStack") != std::string::npos &&
        mi_src.find("WebAssembly.Tag") != std::string::npos &&
        mi_src.find("%GetWasmExceptionValues") != std::string::npos &&
        mi_src.find("%GetWasmExceptionTagId") != std::string::npos;

    std::string mi_nonat;
    const bool mi_nonat_ok =
        seed != nullptr &&
        mutate_with("mutators.WasmJsDrive.multi_instance_weight",
                    {{"mutators.WasmJsDrive.api_probes_chance", 1.0},
                     {"mutators.WasmJsDrive.exception_natives_chance", 1.0}},
                    false, 102, &mi_nonat) &&
        mi_nonat.find("i31ref") != std::string::npos &&
        mi_nonat.find('%') == std::string::npos;

    std::string ew_src;
    const bool ew_ok =
        seed != nullptr &&
        mutate_with("mutators.WasmJsDrive.js_inline_weight",
                    {{"mutators.WasmJsDrive.js_inline_append_chance", 0.0},
                     {"mutators.WasmJsDrive.js_inline_wki_chance", 0.0},
                     {"mutators.WasmJsDrive.js_inline_ext_wki_chance", 1.0}},
                    true, 103, &ew_src) &&
        ew_src.find("js-string") != std::string::npos &&
        ew_src.find("js-prototypes") == std::string::npos &&
        ew_src.find("Math.acos") != std::string::npos &&
        ew_src.find("setBigInt64") != std::string::npos &&
        ew_src.find("run_ext_wki") != std::string::npos;

    std::string ew_nonat;
    const bool ew_nonat_ok =
        seed != nullptr &&
        mutate_with("mutators.WasmJsDrive.js_inline_weight",
                    {{"mutators.WasmJsDrive.js_inline_append_chance", 0.0},
                     {"mutators.WasmJsDrive.js_inline_wki_chance", 0.0},
                     {"mutators.WasmJsDrive.js_inline_ext_wki_chance", 1.0}},
                    false, 103, &ew_nonat) &&
        ew_nonat.find("run_ext_wki") != std::string::npos &&
        ew_nonat.find('%') == std::string::npos;

    std::string pr_src;
    const bool pr_ok =
        seed != nullptr &&
        mutate_with("mutators.WasmJsDrive.js_inline_weight",
                    {{"mutators.WasmJsDrive.js_inline_append_chance", 0.0},
                     {"mutators.WasmJsDrive.js_inline_wki_chance", 0.0},
                     {"mutators.WasmJsDrive.js_inline_proto_chance", 1.0}},
                    true, 104, &pr_src) &&
        pr_src.find("js-prototypes") != std::string::npos &&
        pr_src.find("setup") != std::string::npos &&
        pr_src.find("P0") != std::string::npos &&
        pr_src.find("stat") != std::string::npos;

    std::string pr_nonat;
    const bool pr_nonat_ok =
        seed != nullptr &&
        mutate_with("mutators.WasmJsDrive.js_inline_weight",
                    {{"mutators.WasmJsDrive.js_inline_append_chance", 0.0},
                     {"mutators.WasmJsDrive.js_inline_wki_chance", 0.0},
                     {"mutators.WasmJsDrive.js_inline_proto_chance", 1.0}},
                    false, 104, &pr_nonat) &&
        pr_nonat.find("js-prototypes") != std::string::npos &&
        pr_nonat.find('%') == std::string::npos;

    TunableRegistry::Instance().Reset();
    checker->Check(
        "wasm js drive: GC API probes, extended WKI, and js-prototypes",
        ext_mod_ok && proto_mod_ok && api_def_zero && mi_ok && mi_nonat_ok &&
            ew_ok && ew_nonat_ok && pr_ok && pr_nonat_ok,
        StringPrintf("ext=%d(%s) proto=%d(%s) def0=%d mi=%d mi_nn=%d ew=%d "
                     "ew_nn=%d pr=%d pr_nn=%d err=%s",
                     ext_mod_ok ? 1 : 0, ext_err.c_str(), proto_mod_ok ? 1 : 0,
                     proto_err.c_str(), api_def_zero ? 1 : 0, mi_ok ? 1 : 0,
                     mi_nonat_ok ? 1 : 0, ew_ok ? 1 : 0, ew_nonat_ok ? 1 : 0,
                     pr_ok ? 1 : 0, pr_nonat_ok ? 1 : 0, err.c_str()));
  }

  // Weight-0 well_known_conflict_chance and streaming_negative_chance stay 0
  // by default and emit valid JS when enabled.
  {
    TunableRegistry& reg = TunableRegistry::Instance();
    reg.Reset();
    const Tunable* t_wki =
        reg.Find("mutators.WasmJsDrive.well_known_conflict_chance");
    const Tunable* t_str =
        reg.Find("mutators.WasmJsDrive.streaming_negative_chance");
    bool ok = t_wki != nullptr && t_str != nullptr &&
              t_wki->default_value() == 0.0 && t_str->default_value() == 0.0;
    std::string detail_err;

    SetSingleMode("mutators.WasmJsDrive.multi_instance_weight");
    ok = ok && reg.Set("mutators.WasmJsDrive.well_known_conflict_chance", 1.0,
                       &detail_err);
    const std::string bytes_arr = FormatBytesArray(BuildInterfaceTestModule());
    ProgramPtr seed = ParseSeed(
        "const b0 = new Uint8Array(" + bytes_arr + ");\n", &detail_err);
    Random r_wki(901);
    auto m_wki = seed != nullptr
                     ? ApplyMutation(*mut, *seed, nullptr, r_wki, env,
                                     *generators, 1, &detail_err)
                     : nullptr;
    const std::string p_wki =
        m_wki != nullptr ? fast::Print(m_wki->root()) : "";
    bool has_wki_alt = !p_wki.empty() && syntax.Accepts(p_wki, &detail_err) &&
                       p_wki.find("Object.assign") != std::string::npos;

    // Compile-time imports (`wasm:js-string`) are skipped when building the
    // conflicting runtime import object.
    const std::vector<uint8_t> js_str_and_rt = {
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
        // type 0: (externref) -> (i32), type 1: () -> ()
        0x01, 0x09, 0x02, 0x60, 0x01, 0x6f, 0x01, 0x7f, 0x60, 0x00, 0x00,
        // import 0: "wasm:js-string"."length" func 0
        // import 1: "mod"."fn" func 1
        0x02, 0x22, 0x02, 0x0e, 'w', 'a', 's', 'm', ':', 'j', 's', '-', 's',
        't', 'r', 'i', 'n', 'g', 0x06, 'l', 'e', 'n', 'g', 't', 'h', 0x00, 0x00,
        0x03, 'm', 'o', 'd', 0x02, 'f', 'n', 0x00, 0x01,
        // func 2 -> type 1, code -> end
        0x03, 0x02, 0x01, 0x01, 0x0a, 0x04, 0x01, 0x02, 0x00, 0x0b};
    ProgramPtr js_str_seed = ParseSeed(
        "const b0 = new Uint8Array(" + FormatBytesArray(js_str_and_rt) + ");\n",
        &detail_err);
    Random r_wki2(903);
    std::string mut_detail;
    auto m_wki2 = js_str_seed != nullptr
                      ? ApplyMutation(*mut, *js_str_seed, nullptr, r_wki2, env,
                                      *generators, 1, &mut_detail)
                      : nullptr;
    const std::string p_wki2 =
        m_wki2 != nullptr ? fast::Print(m_wki2->root()) : "";
    has_wki_alt = has_wki_alt && !p_wki2.empty() &&
                  syntax.Accepts(p_wki2, &detail_err) &&
                  p_wki2.find("Object.assign") != std::string::npos &&
                  p_wki2.find("[\"wasm:js-string\"] =") == std::string::npos;

    SetSingleMode("mutators.WasmJsDrive.compile_paths_weight");
    ok = ok &&
         reg.Set("mutators.WasmJsDrive.streaming_negative_chance", 1.0,
                 &detail_err) &&
         reg.Set("mutators.WasmJsDrive.streaming_chance", 1.0, &detail_err);
    Random r_str(902);
    auto m_str = seed != nullptr
                     ? ApplyMutation(*mut, *seed, nullptr, r_str, env,
                                     *generators, 1, &mut_detail)
                     : nullptr;
    const std::string p_str =
        m_str != nullptr ? fast::Print(m_str->root()) : "";
    const bool has_str_neg =
        !p_str.empty() && syntax.Accepts(p_str, &detail_err) &&
        p_str.find("subarray(0, 7)") != std::string::npos &&
        p_str.find("instantiateStreaming(Promise.resolve(null))") !=
            std::string::npos;
    reg.Reset();

    checker->Check(
        "wasm js drive: weight-0 WKI conflict and streaming error probes work",
        ok && has_wki_alt && has_str_neg,
        detail_err.empty() ? StringPrintf("wki=%d str=%d", has_wki_alt ? 1 : 0,
                                          has_str_neg ? 1 : 0)
                           : detail_err);
  }
}

void CheckInlineEditGuards(Checker* checker) {
  // Check that helper modules analyze, negative bounds fail, and *out stays
  // unchanged on failure.
  auto wki = wasm::BuildWellKnownImportsModule();
  auto sr_wki = wasm::BuildStringRefWkiModule();
  auto ext_wki = wasm::BuildExtWellKnownImportsModule();
  auto jsp = wasm::BuildJsPrototypesModule();
  std::string aerr;
  bool mods_ok = wasm::AnalyzeModule(wki, &aerr) != nullptr &&
                 wasm::AnalyzeModule(sr_wki, &aerr) != nullptr &&
                 wasm::AnalyzeModule(ext_wki, &aerr) != nullptr &&
                 wasm::AnalyzeModule(jsp, &aerr) != nullptr;

  const std::vector<uint8_t> base_mod = BuildInterfaceTestModule();
  auto base_a = wasm::AnalyzeModule(base_mod, &aerr);
  bool edit_ok = base_a != nullptr;
  if (edit_ok) {
    wasm::InlineEditTunables cfg;
    Random rng(42);
    std::string detail;
    if (wasm::BuildInlineCandidateEdit(*base_a, rng, cfg, nullptr, &detail)) {
      edit_ok = false;
    }
    wasm::ModuleEditPlan plan;
    wasm::InlineCandidateSpec spec;
    edit_ok = edit_ok &&
              wasm::BuildInlineCandidateEdit(*base_a, rng, cfg, &plan, &detail,
                                             &spec) &&
              !plan.appends.empty();

    wasm::InlineEditTunables neg_cfg = cfg;
    neg_cfg.max_inline_body_bytes = -1;
    neg_cfg.max_module_bytes = -1;
    neg_cfg.max_globals = -1;
    wasm::InlineSuiteResult neg_res;
    neg_res.bytes = {1, 2, 3};
    neg_res.tf_struct_export = "keep";
    const bool neg_rejected = !wasm::AppendInlineCandidateSuite(
        base_mod, *base_a, rng, neg_cfg, &neg_res);
    const bool out_preserved_neg =
        neg_res.bytes == std::vector<uint8_t>{1, 2, 3} &&
        neg_res.tf_struct_export == "keep" &&
        neg_res.gc_producer_export.empty() && neg_res.boundary_exports.empty();

    // Check that a tight byte cap that fails after building the suite leaves
    // *out unchanged.
    wasm::InlineEditTunables tight_cfg = cfg;
    tight_cfg.max_module_bytes = static_cast<int>(base_mod.size()) + 4;
    wasm::InlineSuiteResult tight_res;
    tight_res.bytes = {9, 8};
    tight_res.tf_struct_export = "keep2";
    const bool tight_rejected = !wasm::AppendInlineCandidateSuite(
        base_mod, *base_a, rng, tight_cfg, &tight_res);
    const bool out_preserved_tight =
        tight_res.bytes == std::vector<uint8_t>{9, 8} &&
        tight_res.tf_struct_export == "keep2" &&
        tight_res.gc_producer_export.empty() &&
        tight_res.boundary_exports.empty();

    wasm::InlineSuiteResult ok_res;
    const bool suite_ok = wasm::AppendInlineCandidateSuite(base_mod, *base_a,
                                                           rng, cfg, &ok_res) &&
                          !ok_res.bytes.empty() &&
                          wasm::AnalyzeModule(ok_res.bytes) != nullptr;
    edit_ok = edit_ok && neg_rejected && out_preserved_neg && tight_rejected &&
              out_preserved_tight && suite_ok;
  }
  checker->Check(
      "wasm inline edit: helper modules analyze, reject negatives, preserve "
      "*out",
      mods_ok && edit_ok,
      StringPrintf("mods=%d edit=%d err=%s", mods_ok ? 1 : 0, edit_ok ? 1 : 0,
                   aerr.c_str()));
}

void CheckDriveHelpersGuards(Checker* checker) {
  // Check compile option detection across mixed string-constant imports,
  // nullable externref globals, non-builtin imports, and bad builtin types.
  std::string aerr;
  const std::vector<uint8_t> mixed_str_mod = {
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
      0x00, 0x00,
      // 2 imports in "env": immutable `(ref extern)` global + `()->()` func.
      0x02, 0x13, 0x02, 0x03, 'e', 'n', 'v', 0x01, 's', 0x03, 0x64, 0x6f, 0x00,
      0x03, 'e', 'n', 'v', 0x01, 'f', 0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x07,
      0x05, 0x01, 0x01, 'e', 0x00, 0x01, 0x0a, 0x04, 0x01, 0x02, 0x00, 0x0b};
  const std::vector<uint8_t> nullable_str_mod = {
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
      0x00, 0x00,
      // 1 import in "c": immutable nullable `externref` global.
      0x02, 0x08, 0x01, 0x01, 'c', 0x01, 's', 0x03, 0x6f, 0x00, 0x03, 0x02,
      0x01, 0x00, 0x07, 0x05, 0x01, 0x01, 'e', 0x00, 0x00, 0x0a, 0x04, 0x01,
      0x02, 0x00, 0x0b};
  const std::vector<uint8_t> non_builtin_js_str_mod = {
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x09, 0x02,
      0x60, 0x01, 0x6f, 0x01, 0x7f, 0x60, 0x00, 0x00, 0x02, 0x31, 0x02,
      0x0e, 'w',  'a',  's',  'm',  ':',  'j',  's',  '-',  's',  't',
      'r',  'i',  'n',  'g',  0x06, 'l',  'e',  'n',  'g',  't',  'h',
      0x00, 0x00, 0x0e, 'w',  'a',  's',  'm',  ':',  'j',  's',  '-',
      's',  't',  'r',  'i',  'n',  'g',  0x06, 'c',  'u',  's',  't',
      'o',  'm',  0x00, 0x01, 0x03, 0x02, 0x01, 0x01, 0x07, 0x05, 0x01,
      0x01, 'e',  0x00, 0x02, 0x0a, 0x04, 0x01, 0x02, 0x00, 0x0b};
  const std::vector<uint8_t> wrong_sig_js_str_mod = {
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01, 0x60,
      0x00, 0x00, 0x02, 0x19, 0x01, 0x0e, 'w',  'a',  's',  'm',  ':',  'j',
      's',  '-',  's',  't',  'r',  'i',  'n',  'g',  0x06, 'l',  'e',  'n',
      'g',  't',  'h',  0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x07, 0x05, 0x01,
      0x01, 'e',  0x00, 0x01, 0x0a, 0x04, 0x01, 0x02, 0x00, 0x0b};

  auto ma_mixed = wasm::AnalyzeModule(mixed_str_mod, &aerr);
  auto ma_null = wasm::AnalyzeModule(nullable_str_mod, &aerr);
  auto ma_nonb = wasm::AnalyzeModule(non_builtin_js_str_mod, &aerr);
  auto ma_wrong = wasm::AnalyzeModule(wrong_sig_js_str_mod, &aerr);

  const wasm_drive::CompileOptionsInfo opts_mixed =
      ma_mixed != nullptr ? wasm_drive::DetectCompileOptions(*ma_mixed)
                          : wasm_drive::CompileOptionsInfo{};
  const wasm_drive::CompileOptionsInfo opts_null =
      ma_null != nullptr ? wasm_drive::DetectCompileOptions(*ma_null)
                         : wasm_drive::CompileOptionsInfo{};
  const wasm_drive::CompileOptionsInfo opts_nonb =
      ma_nonb != nullptr ? wasm_drive::DetectCompileOptions(*ma_nonb)
                         : wasm_drive::CompileOptionsInfo{};
  const wasm_drive::CompileOptionsInfo opts_wrong =
      ma_wrong != nullptr ? wasm_drive::DetectCompileOptions(*ma_wrong)
                          : wasm_drive::CompileOptionsInfo{};

  const bool mixed_ok =
      ma_mixed != nullptr && opts_mixed.string_constants_module.empty();
  const bool null_ok =
      ma_null != nullptr && opts_null.string_constants_module == "c" &&
      opts_null.IsCompileTimeImport(ma_null->imports[0], *ma_null);
  const bool nonb_ok =
      ma_nonb != nullptr && opts_nonb.needs_js_string &&
      opts_nonb.IsCompileTimeImport(ma_nonb->imports[0], *ma_nonb) &&
      !opts_nonb.IsCompileTimeImport(ma_nonb->imports[1], *ma_nonb);
  const bool wrong_ok =
      ma_wrong != nullptr && !opts_wrong.needs_js_string &&
      !opts_wrong.IsCompileTimeImport(ma_wrong->imports[0], *ma_wrong);

  checker->Check(
      "wasm drive helpers: compile options skip mixed string constants and "
      "non-builtins",
      mixed_ok && null_ok && nonb_ok && wrong_ok,
      StringPrintf("mixed=%d null=%d nonb=%d wrong=%d err=%s", mixed_ok ? 1 : 0,
                   null_ok ? 1 : 0, nonb_ok ? 1 : 0, wrong_ok ? 1 : 0,
                   aerr.c_str()));

  // Check nested binding overwrites, out-of-range indexed types, terminator
  // clone slots, and clamped negative limits.
  const std::vector<uint8_t> base_mod = BuildInterfaceTestModule();
  auto base_a = wasm::AnalyzeModule(base_mod, &aerr);
  const Environment& env = Environment::Default();
  std::unique_ptr<MutatorSet> mutators = MutatorSet::CreateDefault();
  std::unique_ptr<GeneratorSet> generators = GeneratorSet::CreateDefault();
  Mutator* mut = mutators != nullptr ? mutators->Find("WasmJsDrive") : nullptr;
  SyntaxChecker syntax;

  bool nested_write_ok = false;
  bool terminator_ok = false;
  bool bounds_ok = false;
  if (mut != nullptr && base_a != nullptr) {
    SetSingleMode("mutators.WasmJsDrive.module_lifecycle_weight");
    const std::string bytes_arr = FormatBytesArray(base_mod);
    std::string perr;
    ProgramPtr p_try = ParseSeed("let b0 = new Uint8Array(" + bytes_arr +
                                     ");\ntry { b0 = null; } catch (e) {}\n",
                                 &perr);
    ProgramPtr p_for = ParseSeed(
        "let b0 = new Uint8Array(" + bytes_arr + ");\nfor (b0 of [1]) {}\n",
        &perr);
    ProgramPtr p_destr =
        ParseSeed("let b0 = new Uint8Array(" + bytes_arr +
                      ");\ntry { [b0] = [null]; } catch (e) {}\n",
                  &perr);
    Random rng_n(55);
    auto m_try = p_try != nullptr ? ApplyMutation(*mut, *p_try, nullptr, rng_n,
                                                  env, *generators, 1, &perr)
                                  : nullptr;
    auto m_for = p_for != nullptr ? ApplyMutation(*mut, *p_for, nullptr, rng_n,
                                                  env, *generators, 1, &perr)
                                  : nullptr;
    auto m_destr = p_destr != nullptr
                       ? ApplyMutation(*mut, *p_destr, nullptr, rng_n, env,
                                       *generators, 1, &perr)
                       : nullptr;
    const std::string s_try =
        m_try != nullptr ? fast::Print(m_try->root()) : "";
    const std::string s_for =
        m_for != nullptr ? fast::Print(m_for->root()) : "";
    const std::string s_destr =
        m_destr != nullptr ? fast::Print(m_destr->root()) : "";
    const size_t try_pos = s_try.find(" b0 = null;");
    const size_t try_mod = s_try.find("WebAssembly.Module");
    const size_t for_pos = s_for.find("for (");
    const size_t for_mod = s_for.find("WebAssembly.Module");
    const size_t destr_pos = s_destr.find("[b0] = [null]");
    const size_t destr_mod = s_destr.find("WebAssembly.Module");
    nested_write_ok = !s_try.empty() && try_pos != std::string::npos &&
                      try_mod != std::string::npos && try_mod < try_pos &&
                      !s_for.empty() && for_pos != std::string::npos &&
                      for_mod != std::string::npos && for_mod < for_pos &&
                      !s_destr.empty() && destr_pos != std::string::npos &&
                      destr_mod != std::string::npos && destr_mod < destr_pos;

    ProgramPtr p_ret = ParseSeed(
        "function f() {\n  return new WebAssembly.Module(new Uint8Array(" +
            bytes_arr + "));\n}\nf();\n",
        &perr);
    auto m_ret = p_ret != nullptr ? ApplyMutation(*mut, *p_ret, nullptr, rng_n,
                                                  env, *generators, 1, &perr)
                                  : nullptr;
    const std::string s_ret =
        m_ret != nullptr ? fast::Print(m_ret->root()) : "";
    const size_t ret_pos = s_ret.find("return new WebAssembly.Module");
    const size_t inst_pos = s_ret.find("WebAssembly.Instance");
    terminator_ok = !s_ret.empty() && syntax.Accepts(s_ret, &perr) &&
                    ret_pos != std::string::npos &&
                    inst_pos != std::string::npos && inst_pos < ret_pos;

    const bool compat_oob_false = !wasm_drive::IsJsCompatibleValueType(
        wasm::ValueType::IndexedRef(9999, true), *base_a);
    fast::ParseError tmp_err;
    auto tmp_tree =
        fast::Parser::ParseScript("", fast::ParseOptions{}, &tmp_err);
    Random rng_rt(77);
    std::string rt_js;
    if (tmp_tree != nullptr) {
      Builder rt_b(tmp_tree.get(), &rng_rt, &env);
      std::vector<double> nums = {0.0, 1.0};
      wasm_drive::JsValuePool pool{*base_a, nums, true, {}, {}, {}};
      wasm_drive::RuntimeImportOptions ropts;
      ropts.max_memory_pages = -5;
      ropts.max_table_size = -5;
      ropts.grow_delta = -5;
      wasm_drive::BuiltImportObject built =
          wasm_drive::BuildRuntimeImports(rt_b, pool, {}, ropts);
      for (fast::Statement* st : built.setup_stmts) {
        rt_js += fast::Print(st) + "\n";
      }
    }
    bounds_ok = compat_oob_false &&
                rt_js.find("4294967") == std::string::npos &&
                rt_js.find("initial: 0") != std::string::npos;
    TunableRegistry::Instance().Reset();
  }
  checker->Check(
      "wasm drive helpers: catches nested writes, terminator clones, negative "
      "bounds",
      nested_write_ok && terminator_ok && bounds_ok,
      StringPrintf("nested=%d term=%d bounds=%d", nested_write_ok ? 1 : 0,
                   terminator_ok ? 1 : 0, bounds_ok ? 1 : 0));
}

void CheckDriveModeGuards(Checker* checker) {
  // Check that `exceptions_stacks` keeps non-empty `finally` blocks, guards
  // `wje.stack`, and captures exported ref globals before picking a callable.
  const std::vector<uint8_t> base_mod = BuildInterfaceTestModule();
  const Environment& env = Environment::Default();
  std::unique_ptr<MutatorSet> mutators = MutatorSet::CreateDefault();
  std::unique_ptr<GeneratorSet> generators = GeneratorSet::CreateDefault();
  Mutator* mut = mutators != nullptr ? mutators->Find("WasmJsDrive") : nullptr;
  SyntaxChecker syntax;

  bool exc_finally_ok = false;
  bool exc_stack_guard_ok = false;
  bool exc_cap_before_pick_ok = false;
  if (mut != nullptr) {
    SetSingleMode("mutators.WasmJsDrive.exceptions_stacks_weight");
    std::string perr;
    ProgramPtr seed = ParseSeed(
        "const b0 = new Uint8Array(" + FormatBytesArray(base_mod) + ");\n",
        &perr);
    Random rng_e(42);
    auto mt = seed != nullptr ? ApplyMutation(*mut, *seed, nullptr, rng_e, env,
                                              *generators, 1, &perr)
                              : nullptr;
    const std::string printed = mt != nullptr ? fast::Print(mt->root()) : "";
    const bool no_empty_fin =
        !printed.empty() && printed.find("finally {}") == std::string::npos &&
        printed.find("finally {\n}") == std::string::npos &&
        printed.find("} finally") != std::string::npos;
    size_t fin_resets = 0;
    size_t pos = 0;
    while ((pos = printed.find("finally {", pos)) != std::string::npos) {
      size_t end_b = printed.find('}', pos);
      if (end_b != std::string::npos &&
          printed.substr(pos, end_b - pos).find("= 0") != std::string::npos) {
        ++fin_resets;
      }
      pos += 9;
    }
    exc_finally_ok = no_empty_fin && fin_resets >= 3;

    const size_t wje_catch = printed.find("catch (wje");
    if (wje_catch != std::string::npos) {
      const size_t catch_end = printed.find("finally", wje_catch);
      if (catch_end != std::string::npos) {
        const std::string catch_body =
            printed.substr(wje_catch, catch_end - wje_catch);
        exc_stack_guard_ok = catch_body.find("try {") != std::string::npos &&
                             catch_body.find(".stack") != std::string::npos;
      }
    }

    // Exported global `(ref 0)` supplies the non-nullable param of `f`.
    const std::vector<uint8_t> cap_mod = {
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
        // Type 0: `()->()`, Type 1: `((ref 0))->()`.
        0x01, 0x09, 0x02, 0x60, 0x00, 0x00, 0x60, 0x01, 0x64, 0x00, 0x00,
        // Funcs: f0 (type 0), f1 (type 1).
        0x03, 0x03, 0x02, 0x00, 0x01,
        // Global 0: immutable `(ref 0)` = `ref.func 0`.
        0x06, 0x07, 0x01, 0x64, 0x00, 0x00, 0xd2, 0x00, 0x0b,
        // Exports: `"g"` global 0, `"f"` func 1.
        0x07, 0x09, 0x02, 0x01, 'g', 0x03, 0x00, 0x01, 'f', 0x00, 0x01,
        // Element declarative segment for `ref.func 0`.
        0x09, 0x05, 0x01, 0x03, 0x00, 0x01, 0x00,
        // Code: 2 empty bodies.
        0x0a, 0x07, 0x02, 0x02, 0x00, 0x0b, 0x02, 0x00, 0x0b};
    std::string cerr;
    ProgramPtr cap_seed = ParseSeed(
        "const b0 = new Uint8Array(" + FormatBytesArray(cap_mod) + ");\n",
        &cerr);
    Random rng_c(11);
    auto m_cap = cap_seed != nullptr
                     ? ApplyMutation(*mut, *cap_seed, nullptr, rng_c, env,
                                     *generators, 1, &cerr)
                     : nullptr;
    exc_cap_before_pick_ok =
        m_cap != nullptr && syntax.Accepts(fast::Print(m_cap->root()), &cerr);
    TunableRegistry::Instance().Reset();
  }
  checker->Check(
      "wasm js drive: exceptions_stacks emits non-empty finally, guards stack, "
      "captures refs",
      exc_finally_ok && exc_stack_guard_ok && exc_cap_before_pick_ok,
      StringPrintf("fin=%d guard=%d cap=%d", exc_finally_ok ? 1 : 0,
                   exc_stack_guard_ok ? 1 : 0, exc_cap_before_pick_ok ? 1 : 0));

  // Check that every WasmJsDrive mode builds a tree with unique AST node
  // pointers.
  bool unique_nodes_ok = mut != nullptr;
  std::string unique_err;
  if (unique_nodes_ok) {
    static constexpr const char* kAllModes[] = {
        "mutators.WasmJsDrive.opt_caller_weight",
        "mutators.WasmJsDrive.tier_drive_weight",
        "mutators.WasmJsDrive.multi_instance_weight",
        "mutators.WasmJsDrive.compile_paths_weight",
        "mutators.WasmJsDrive.jspi_weight",
        "mutators.WasmJsDrive.worker_threads_weight",
        "mutators.WasmJsDrive.memory_lifecycle_weight",
        "mutators.WasmJsDrive.module_lifecycle_weight",
        "mutators.WasmJsDrive.exceptions_stacks_weight",
        "mutators.WasmJsDrive.debugger_profiler_weight",
        "mutators.WasmJsDrive.js_inline_weight",
        "mutators.WasmJsDrive.cross_link_weight",
    };
    const std::string seed_src = "const b0 = new Uint8Array(" +
                                 FormatBytesArray(BuildInterfaceTestModule()) +
                                 ");\n";
    ProgramPtr seed = ParseSeed(seed_src, &unique_err);
    unique_nodes_ok = seed != nullptr;
    for (size_t mi = 0; mi < 12; ++mi) {
      SetSingleMode(kAllModes[mi]);
      if (std::string_view(kAllModes[mi]) ==
          "mutators.WasmJsDrive.js_inline_weight") {
        TunableRegistry::Instance().Set(
            "mutators.WasmJsDrive.js_inline_ext_wki_chance", 1.0, &unique_err);
        TunableRegistry::Instance().Set(
            "mutators.WasmJsDrive.js_inline_proto_chance", 1.0, &unique_err);
      }
      if (std::string_view(kAllModes[mi]) ==
          "mutators.WasmJsDrive.cross_link_weight") {
        TunableRegistry::Instance().Set(
            "mutators.WasmJsDrive.evil_import_chance", 1.0, &unique_err);
        TunableRegistry::Instance().Set(
            "mutators.WasmJsDrive.cross_link_callable_shape_chance", 1.0,
            &unique_err);
      }
      Random mrng(static_cast<uint64_t>(700 + mi));
      std::string merr;
      auto mutated =
          ApplyMutation(*mut, *seed, nullptr, mrng, env, *generators, 1, &merr);
      if (mutated == nullptr) {
        unique_nodes_ok = false;
        if (!unique_err.empty()) unique_err += "; ";
        unique_err += std::string(kAllModes[mi]) + ": no-op";
        continue;
      }
      std::unordered_set<const fast::Node*> visited;
      const fast::Node* dup = nullptr;
      fast::Walk(mutated->root(), [&](fast::Node* n) {
        if (!visited.insert(n).second) {
          dup = n;
          return false;
        }
        return true;
      });
      if (dup != nullptr) {
        unique_nodes_ok = false;
        if (!unique_err.empty()) unique_err += "; ";
        unique_err += std::string(kAllModes[mi]) + ": shared AST node";
      }
    }
    TunableRegistry::Instance().Reset();
  }
  checker->Check(
      "wasm js drive: all 12 modes produce trees with unique AST nodes",
      unique_nodes_ok, unique_nodes_ok ? "12/12 modes unique" : unique_err);
}

// Provider M1: exports `"f"` `(i32) -> (i32)` as a defined Wasm function.
std::vector<uint8_t> BuildCrossLinkProviderModule() {
  // clang-format off
  return {
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
      0x01, 0x06, 0x01, 0x60, 0x01, 0x7f, 0x01, 0x7f,
      0x03, 0x02, 0x01, 0x00,
      0x07, 0x05, 0x01, 0x01, 'f', 0x00, 0x00,
      0x0a, 0x06, 0x01, 0x04, 0x00, 0x20, 0x00, 0x0b,
  };
  // clang-format on
}

// Importer M2: imports `"m"."a"` `(i32) -> (i32)` and `"m"."b"`
// `(i32, i32) -> (i32)`, plus exports `"run"` calling `"a"`.
std::vector<uint8_t> BuildCrossLinkImporterModule() {
  // clang-format off
  return {
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
      // Type 0: `(i32)->(i32)`, Type 1: `(i32, i32)->(i32)`.
      0x01, 0x0c, 0x02,
      0x60, 0x01, 0x7f, 0x01, 0x7f,
      0x60, 0x02, 0x7f, 0x7f, 0x01, 0x7f,
      // Imports: `"m"."a"` type 0, `"m"."b"` type 1.
      0x02, 0x0d, 0x02,
      0x01, 'm', 0x01, 'a', 0x00, 0x00,
      0x01, 'm', 0x01, 'b', 0x00, 0x01,
      // Function 2: type 0.
      0x03, 0x02, 0x01, 0x00,
      // Export `"run"` -> func 2.
      0x07, 0x07, 0x01, 0x03, 'r', 'u', 'n', 0x00, 0x02,
      // Code: `local.get 0; call 0; end`.
      0x0a, 0x08, 0x01, 0x06, 0x00, 0x20, 0x00, 0x10, 0x00, 0x0b,
  };
  // clang-format on
}

// Multi-type Wasm importer covering `i32`, `i64`, `f64`, and nullable
// `externref` for testing `ComputeKind` callable shapes and evil stubs.
std::vector<uint8_t> BuildCrossLinkScalarVarietyModule() {
  // clang-format off
  return {
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
      // Type 0: `(i32)->(i32)`, Type 1: `(i64)->(i64)`,
      // Type 2: `(f64)->(f64)`, Type 3: `()->(externref)`.
      0x01, 0x14, 0x04,
      0x60, 0x01, 0x7f, 0x01, 0x7f,
      0x60, 0x01, 0x7e, 0x01, 0x7e,
      0x60, 0x01, 0x7c, 0x01, 0x7c,
      0x60, 0x00, 0x01, 0x6f,
      // Imports `"m"."fi"`, `"m"."fl"`, `"m"."fd"`, `"m"."fe"`.
      0x02, 0x1d, 0x04,
      0x01, 'm', 0x02, 'f', 'i', 0x00, 0x00,
      0x01, 'm', 0x02, 'f', 'l', 0x00, 0x01,
      0x01, 'm', 0x02, 'f', 'd', 0x00, 0x02,
      0x01, 'm', 0x02, 'f', 'e', 0x00, 0x03,
      // Defined func 4 (type 0).
      0x03, 0x02, 0x01, 0x00,
      // Table 0 (`funcref`, initial 1, max 2) exported as `"tab"`.
      0x04, 0x05, 0x01, 0x70, 0x01, 0x01, 0x02,
      // Memory 0 (initial 1, max 2) exported as `"mem"` for grow probes.
      0x05, 0x04, 0x01, 0x01, 0x01, 0x02,
      // Exports `"run"`, `"mem"`, `"tab"`.
      0x07, 0x13, 0x03,
      0x03, 'r', 'u', 'n', 0x00, 0x04,
      0x03, 'm', 'e', 'm', 0x02, 0x00,
      0x03, 't', 'a', 'b', 0x01, 0x00,
      // Code: `local.get 0; call 0; end`.
      0x0a, 0x08, 0x01, 0x06, 0x00, 0x20, 0x00, 0x10, 0x00, 0x0b,
  };
  // clang-format on
}

// JS-incompatible `v128` provider module: exports `"fv"` `(v128)->(v128)`.
std::vector<uint8_t> BuildV128ProviderModule() {
  // clang-format off
  return {
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
      0x01, 0x06, 0x01, 0x60, 0x01, 0x7b, 0x01, 0x7b,
      0x03, 0x02, 0x01, 0x00,
      0x07, 0x06, 0x01, 0x02, 'f', 'v', 0x00, 0x00,
      0x0a, 0x06, 0x01, 0x04, 0x00, 0x20, 0x00, 0x0b,
  };
  // clang-format on
}

// JS-incompatible importer module: imports `"m"."v"` `(v128)->(v128)` and
// `"m"."x"` `(exnref)->(exnref)`.
std::vector<uint8_t> BuildJsIncompatImporterModule() {
  // clang-format off
  return {
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
      0x01, 0x0b, 0x02,
      0x60, 0x01, 0x7b, 0x01, 0x7b,
      0x60, 0x01, 0x69, 0x01, 0x69,
      0x02, 0x0d, 0x02,
      0x01, 'm', 0x01, 'v', 0x00, 0x00,
      0x01, 'm', 0x01, 'x', 0x00, 0x01,
      0x03, 0x02, 0x01, 0x00,
      0x07, 0x07, 0x01, 0x03, 'r', 'u', 'n', 0x00, 0x02,
      0x0a, 0x08, 0x01, 0x06, 0x00, 0x20, 0x00, 0x10, 0x00, 0x0b,
  };
  // clang-format on
}

// Checks cross-link mode behavior across linking, epoch, and JS shapes.

void CheckCrossLinkMode(Checker* checker) {
  const Environment& env = Environment::Default();
  std::unique_ptr<MutatorSet> mutators = MutatorSet::CreateDefault();
  std::unique_ptr<GeneratorSet> generators = GeneratorSet::CreateDefault();
  Mutator* mut = mutators != nullptr ? mutators->Find("WasmJsDrive") : nullptr;
  SyntaxChecker syntax;

  // Check (iv): default `cross_link_weight` is `0.0` and keeps baseline
  // mutated output byte-for-byte identical.
  bool default_zero_ok = false;
  if (mut != nullptr) {
    TunableRegistry::Instance().Reset();
    const Tunable* cl_t = TunableRegistry::Instance().Find(
        "mutators.WasmJsDrive.cross_link_weight");
    const double def_w = cl_t != nullptr ? (*cl_t)() : -1.0;
    const std::string seed_src = "const b0 = new Uint8Array(" +
                                 FormatBytesArray(BuildInterfaceTestModule()) +
                                 ");\n";
    std::string err;
    ProgramPtr seed = ParseSeed(seed_src, &err);
    Random r1(42);
    auto m1 =
        ApplyMutation(*mut, *seed, nullptr, r1, env, *generators, 1, &err);
    TunableRegistry::Instance().Set("mutators.WasmJsDrive.cross_link_weight",
                                    5.0, &err);
    TunableRegistry::Instance().Reset();
    Random r2(42);
    auto m2 =
        ApplyMutation(*mut, *seed, nullptr, r2, env, *generators, 1, &err);
    default_zero_ok = def_w == 0.0 && m1 != nullptr && m2 != nullptr &&
                      fast::Print(m1->root()) == fast::Print(m2->root());
  }
  checker->Check(
      "wasm js drive cross-link: default weight 0 preserves determinism",
      default_zero_ok, default_zero_ok ? "weight=0.0 unchanged" : "mismatch");

  // Check (i): `M1 -> myFct -> M2` alias reuse plus `fct2 -> M2` depth-guarded
  // wiring, plus fallback `M1` instantiation when no alias exists.
  bool alias_and_fct2_ok = false;
  bool fallback_m1_ok = false;
  std::string link_err;
  if (mut != nullptr) {
    const std::vector<uint8_t> m1 = BuildCrossLinkProviderModule();
    const std::vector<uint8_t> m2 = BuildCrossLinkImporterModule();
    const std::string alias_seed =
        "const b1 = new Uint8Array(" + FormatBytesArray(m1) + ");\n" +
        "const i1 = new WebAssembly.Instance(new WebAssembly.Module(b1));\n" +
        "const myFct = i1.exports.f;\n" +
        "function fct2(x, y) { return (x | 0) + (y | 0); }\n" +
        "const b2 = new Uint8Array(" + FormatBytesArray(m2) + ");\n";
    SetSingleMode("mutators.WasmJsDrive.cross_link_weight");
    TunableRegistry::Instance().Set(
        "mutators.WasmJsDrive.cross_link_wasm_to_wasm_chance", 1.0, &link_err);
    TunableRegistry::Instance().Set(
        "mutators.WasmJsDrive.cross_link_js_func_chance", 1.0, &link_err);
    TunableRegistry::Instance().Set(
        "mutators.WasmJsDrive.cross_link_callable_shape_chance", 0.0,
        &link_err);
    ProgramPtr p = ParseSeed(alias_seed, &link_err);
    Random rng(17);
    std::string detail;
    auto mutated = p != nullptr ? ApplyMutation(*mut, *p, nullptr, rng, env,
                                                *generators, 1, &detail)
                                : nullptr;
    if (mutated != nullptr) {
      const std::string printed = fast::Print(mutated->root());
      const bool v8_ok = syntax.Accepts(printed, &link_err);
      fast::ParseError perr;
      auto reparsed =
          fast::Parser::ParseScript(printed, fast::ParseOptions{}, &perr);
      const size_t first_inst = printed.find("new WebAssembly.Instance");
      const size_t second_inst =
          first_inst != std::string::npos
              ? printed.find("new WebAssembly.Instance", first_inst + 1)
              : std::string::npos;
      const size_t third_inst =
          second_inst != std::string::npos
              ? printed.find("new WebAssembly.Instance", second_inst + 1)
              : std::string::npos;
      const bool reuses_myfct = printed.find("myFct") != std::string::npos &&
                                second_inst != std::string::npos &&
                                third_inst == std::string::npos;
      const Tunable* budget_t = TunableRegistry::Instance().Find(
          "mutators.WasmJsDrive.cross_link_call_budget");
      const bool has_fct2_guard =
          budget_t != nullptr && budget_t->default_value() == 32.0 &&
          printed.find("fct2") != std::string::npos &&
          printed.find("globalThis.wclDepth") != std::string::npos &&
          printed.find("globalThis.wclCalls") != std::string::npos &&
          printed.find("finally") != std::string::npos;
      alias_and_fct2_ok =
          v8_ok && reparsed != nullptr && reuses_myfct && has_fct2_guard;
      if (!alias_and_fct2_ok && link_err.empty()) {
        link_err = StringPrintf("v8=%d rep=%d myFct=%d fct2=%d third=%d",
                                v8_ok ? 1 : 0, reparsed != nullptr ? 1 : 0,
                                reuses_myfct ? 1 : 0, has_fct2_guard ? 1 : 0,
                                third_inst == std::string::npos ? 1 : 0);
      }
    }

    // Fallback: two raw module byte arrays without any prior M1 instance.
    const std::string raw_seed =
        "const b1 = new Uint8Array(" + FormatBytesArray(m1) + ");\n" +
        "const b2 = new Uint8Array(" + FormatBytesArray(m2) + ");\n";
    ProgramPtr p_raw = ParseSeed(raw_seed, &link_err);
    Random rng_fb(23);
    auto m_fb = p_raw != nullptr ? ApplyMutation(*mut, *p_raw, nullptr, rng_fb,
                                                 env, *generators, 1, &detail)
                                 : nullptr;
    if (m_fb != nullptr) {
      const std::string printed = fast::Print(m_fb->root());
      const size_t i1_pos = printed.find("new WebAssembly.Instance");
      const size_t i2_pos =
          i1_pos != std::string::npos
              ? printed.find("new WebAssembly.Instance", i1_pos + 1)
              : std::string::npos;
      fallback_m1_ok = syntax.Accepts(printed, &link_err) &&
                       i1_pos != std::string::npos &&
                       i2_pos != std::string::npos;
    }
    TunableRegistry::Instance().Reset();
  }
  checker->Check(
      "wasm js drive cross-link: wires M1 alias, depth-guarded fct2, and M1 "
      "fallback",
      alias_and_fct2_ok && fallback_m1_ok,
      alias_and_fct2_ok && fallback_m1_ok ? "alias + fct2 + fallback ok"
                                          : link_err);

  // Check (ii): `TypeCanonicalizer` epoch mismatch triggers re-analysis.
  bool epoch_reanalyze_ok = false;
  std::string epoch_msg;
  {
    TunableRegistry::Instance().Reset();
    wasm::TypingManager& mgr = wasm::TypingManager::Instance();
    const std::vector<uint8_t> m1 = BuildCrossLinkProviderModule();
    const std::vector<uint8_t> m2 = BuildCrossLinkImporterModule();
    std::shared_ptr<const wasm::ModuleAnalysis> a1 = wasm::AnalyzeModule(m1);
    const uint64_t epoch_before = a1 != nullptr ? a1->epoch() : mgr.Epoch();
    const size_t small_limit =
        std::max<size_t>(48, mgr.CurrentTypeCount() + 20);
    std::string terr;
    TunableRegistry::Instance().Set("wasm.typing.type_limit",
                                    static_cast<double>(small_limit), &terr);
    TunableRegistry::Instance().Set("wasm.typing.allow_reset", 1.0, &terr);
    for (int rs = 5000; rs < 5200 && mgr.Epoch() == epoch_before; ++rs) {
      Random r_rst(static_cast<uint64_t>(rs));
      WasmModule rm = RandomWasmModule(r_rst);
      wasm::AnalyzeModule(rm.bytes);
    }
    TunableRegistry::Instance().Reset();
    std::shared_ptr<const wasm::ModuleAnalysis> a2 = wasm::AnalyzeModule(m2);
    std::vector<wasm_drive::CrossLinkWasmProvider> providers;
    bool did_reanalyze = false;
    const bool matched_ok =
        a1 != nullptr && a2 != nullptr && a1->epoch() != a2->epoch() &&
        wasm_drive::MatchWasmProvidersWithEpochCheck(
            m1, &a1, m2, &a2, "wexp0", &providers, &did_reanalyze);
    epoch_reanalyze_ok = matched_ok && did_reanalyze &&
                         a1->epoch() == a2->epoch() && !providers.empty() &&
                         providers[0].export_name == "f" &&
                         providers[0].epoch == a2->epoch();
    epoch_msg = StringPrintf(
        "before=%llu after=%llu matched=%zu re=%d",
        static_cast<unsigned long long>(epoch_before),
        static_cast<unsigned long long>(a2 != nullptr ? a2->epoch() : 0),
        providers.size(), did_reanalyze ? 1 : 0);
  }
  checker->Check(
      "wasm js drive cross-link: epoch mismatch triggers re-analysis and match",
      epoch_reanalyze_ok, epoch_msg);

  // Check (iii): JS-incompatible (`v128`/`exnref`) signatures skip JS stubs
  // cleanly while still linking matching `v128` `kWasmToWasm` exports.
  bool incompat_skip_ok = false;
  bool incompat_wasm_ok = false;
  if (mut != nullptr) {
    const std::vector<uint8_t> incompat = BuildJsIncompatImporterModule();
    const std::vector<uint8_t> v128_prov = BuildV128ProviderModule();
    SetSingleMode("mutators.WasmJsDrive.cross_link_weight");
    TunableRegistry::Instance().Set("mutators.WasmJsDrive.evil_import_chance",
                                    1.0, &link_err);
    TunableRegistry::Instance().Set(
        "mutators.WasmJsDrive.cross_link_callable_shape_chance", 1.0,
        &link_err);
    TunableRegistry::Instance().Set(
        "mutators.WasmJsDrive.cross_link_js_func_chance", 1.0, &link_err);

    const std::string only_incompat_src =
        "function fct2() { return 1; }\nconst b2 = new Uint8Array(" +
        FormatBytesArray(incompat) + ");\n";
    ProgramPtr p_inc = ParseSeed(only_incompat_src, &link_err);
    Random r_inc(31);
    std::string detail;
    auto m_inc = p_inc != nullptr ? ApplyMutation(*mut, *p_inc, nullptr, r_inc,
                                                  env, *generators, 1, &detail)
                                  : nullptr;
    if (m_inc != nullptr) {
      const std::string s = fast::Print(m_inc->root());
      const size_t b2_pos = s.find("const b2");
      incompat_skip_ok = b2_pos != std::string::npos &&
                         syntax.Accepts(s, &link_err) &&
                         s.find("fct2", b2_pos) == std::string::npos &&
                         s.find("new Proxy(", b2_pos) == std::string::npos &&
                         s.find(".bind(null)", b2_pos) == std::string::npos &&
                         s.find("Realm.create", b2_pos) == std::string::npos &&
                         s.find("valueOf", b2_pos) == std::string::npos;
    }

    const std::string v128_src =
        "const b1 = new Uint8Array(" + FormatBytesArray(v128_prov) + ");\n" +
        "const i1 = new WebAssembly.Instance(new WebAssembly.Module(b1));\n" +
        "const vFct = i1.exports.fv;\n" + "const b2 = new Uint8Array(" +
        FormatBytesArray(incompat) + ");\n";
    ProgramPtr p_vw = ParseSeed(v128_src, &link_err);
    Random r_vw(37);
    auto m_vw = p_vw != nullptr ? ApplyMutation(*mut, *p_vw, nullptr, r_vw, env,
                                                *generators, 1, &detail)
                                : nullptr;
    if (m_vw != nullptr) {
      const std::string s = fast::Print(m_vw->root());
      incompat_wasm_ok = syntax.Accepts(s, &link_err) &&
                         s.find("vFct") != std::string::npos &&
                         s.find("new Proxy(") == std::string::npos &&
                         s.find("valueOf") == std::string::npos;
    }
    TunableRegistry::Instance().Reset();
  }
  checker->Check(
      "wasm js drive cross-link: skips JS stubs on v128/exnref, links "
      "kWasmToWasm",
      incompat_skip_ok && incompat_wasm_ok,
      StringPrintf("skip=%d wasm=%d", incompat_skip_ok ? 1 : 0,
                   incompat_wasm_ok ? 1 : 0));

  // Check (v): `ComputeKind` callable shapes, `BuildReexportHelperWasm`, and
  // evil boundary/coercion stubs parse cleanly with and without natives.
  bool shapes_and_evil_ok = false;
  std::string shape_msg;
  if (mut != nullptr) {
    std::vector<uint8_t> helper_i64;
    const wasm::FunctionSigInfo sig_i64{
        {wasm::ValueType::I64(),
         wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kExternRef, true)},
        {wasm::ValueType::I64()}};
    auto helper_a = wasm_drive::BuildReexportHelperWasm(sig_i64, &helper_i64)
                        ? wasm::AnalyzeModule(helper_i64)
                        : nullptr;
    std::vector<uint8_t> bad_helper;
    const wasm::FunctionSigInfo sig_idx{{wasm::ValueType::IndexedRef(0, true)},
                                        {}};
    const bool helper_ok =
        helper_a != nullptr && helper_a->num_imported_functions == 1 &&
        helper_a->num_defined_functions == 0 && helper_a->exports.size() == 1 &&
        helper_a->exports[0].name == "f" &&
        !wasm_drive::BuildReexportHelperWasm(sig_idx, &bad_helper);

    const std::string variety_seed =
        "function fct2(v) { return v; }\nconst b0 = new Uint8Array(" +
        FormatBytesArray(BuildCrossLinkScalarVarietyModule()) + ");\n";
    ProgramPtr p_var = ParseSeed(variety_seed, &link_err);

    bool seen_proxy = false;
    bool seen_bind = false;
    bool seen_realm = false;
    bool seen_reexport = false;
    bool seen_valueof = false;
    bool seen_class = false;
    bool all_valid = helper_ok && p_var != nullptr;

    for (bool use_natives : {true, false}) {
      mut->SetNatives(use_natives);
      SetSingleMode("mutators.WasmJsDrive.cross_link_weight");
      TunableRegistry::Instance().Set(
          "mutators.WasmJsDrive.cross_link_wasm_to_wasm_chance", 0.0,
          &link_err);
      TunableRegistry::Instance().Set(
          "mutators.WasmJsDrive.cross_link_callable_shape_chance", 1.0,
          &link_err);
      TunableRegistry::Instance().Set("mutators.WasmJsDrive.evil_import_chance",
                                      1.0, &link_err);
      for (uint64_t seed_id = 1; seed_id <= 24; ++seed_id) {
        Random rng_s(seed_id);
        std::string detail;
        auto m = p_var != nullptr ? ApplyMutation(*mut, *p_var, nullptr, rng_s,
                                                  env, *generators, 1, &detail)
                                  : nullptr;
        if (m == nullptr) {
          all_valid = false;
          shape_msg = "unexpected no-op";
          break;
        }
        const std::string printed = fast::Print(m->root());
        std::string verr;
        fast::ParseError perr;
        auto rep =
            fast::Parser::ParseScript(printed, fast::ParseOptions{}, &perr);
        if (!syntax.Accepts(printed, &verr) || rep == nullptr ||
            (!use_natives && printed.find('%') != std::string::npos) ||
            printed.find("BigInt(") != std::string::npos) {
          all_valid = false;
          shape_msg = StringPrintf("seed=%llu nat=%d invalid: %s",
                                   static_cast<unsigned long long>(seed_id),
                                   use_natives ? 1 : 0, verr.c_str());
          break;
        }
        std::unordered_set<const fast::Node*> seen_nodes;
        fast::Walk(m->root(), [&](fast::Node* n) {
          if (!seen_nodes.insert(n).second) {
            all_valid = false;
            shape_msg = "duplicate AST node";
            return false;
          }
          return true;
        });
        if (!all_valid) break;
        if (printed.find("new Proxy(") != std::string::npos) seen_proxy = true;
        if (printed.find(".bind(null)") != std::string::npos) seen_bind = true;
        if (printed.find("Realm.create") != std::string::npos)
          seen_realm = true;
        if (printed.find(".exports.f") != std::string::npos) {
          seen_reexport = true;
        }
        if (printed.find("valueOf()") != std::string::npos) seen_valueof = true;
        if (printed.find("class {") != std::string::npos) seen_class = true;
      }
      if (!all_valid) break;
    }
    mut->SetNatives(true);
    TunableRegistry::Instance().Reset();
    shapes_and_evil_ok = all_valid && seen_proxy && seen_bind && seen_realm &&
                         seen_reexport && seen_valueof && seen_class;
    if (shape_msg.empty()) {
      shape_msg = StringPrintf(
          "proxy=%d bind=%d realm=%d reexp=%d val=%d cls=%d",
          seen_proxy ? 1 : 0, seen_bind ? 1 : 0, seen_realm ? 1 : 0,
          seen_reexport ? 1 : 0, seen_valueof ? 1 : 0, seen_class ? 1 : 0);
    }
  }
  checker->Check(
      "wasm js drive cross-link: ComputeKind shapes and evil stubs valid",
      shapes_and_evil_ok, shape_msg);

  // Check branch-scoped visibility and standalone type gating: modules declared
  // inside a JS function never forward to enclosing or scope JS functions,
  // avoiding exponential re-instantiation loops.
  bool fn_scoped_safe_ok = false;
  std::string fn_msg;
  if (mut != nullptr) {
    const std::vector<uint8_t> m2 = BuildCrossLinkImporterModule();
    const std::string fn_seed =
        "function foo(x) {\n"
        "  const b2 = new Uint8Array(" +
        FormatBytesArray(m2) +
        ");\n"
        "  return x;\n"
        "}\n"
        "foo(1);\n";
    SetSingleMode("mutators.WasmJsDrive.cross_link_weight");
    TunableRegistry::Instance().Set(
        "mutators.WasmJsDrive.cross_link_wasm_to_wasm_chance", 0.0, &link_err);
    TunableRegistry::Instance().Set(
        "mutators.WasmJsDrive.cross_link_js_func_chance", 1.0, &link_err);
    TunableRegistry::Instance().Set(
        "mutators.WasmJsDrive.cross_link_callable_shape_chance", 0.0,
        &link_err);
    ProgramPtr p_fn = ParseSeed(fn_seed, &link_err);
    Random rng_f(91);
    std::string detail;
    auto m_fn = p_fn != nullptr ? ApplyMutation(*mut, *p_fn, nullptr, rng_f,
                                                env, *generators, 1, &detail)
                                : nullptr;
    if (m_fn != nullptr) {
      const std::string printed = fast::Print(m_fn->root());
      const size_t b2_pos = printed.find("const b2");
      const size_t foo_end = printed.find("foo(1);");
      const bool has_foo_call_inside_foo =
          b2_pos != std::string::npos && foo_end != std::string::npos &&
          printed.substr(b2_pos, foo_end - b2_pos).find("foo(") !=
              std::string::npos;
      // Check that `IsStandaloneFinalFuncType` accepts single-type explicit
      // `0x4e rec` groups and matches their implicit singleton `canonical_id`,
      // while rejecting multi-type `0x4e rec` groups.
      const std::vector<uint8_t> rec_mod = {
          0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01,
          0x08, 0x01, 0x4e, 0x01, 0x60, 0x01, 0x7f, 0x01, 0x7f,
      };
      const std::vector<uint8_t> multi_rec_mod = {
          0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x0b, 0x01,
          0x4e, 0x02, 0x60, 0x01, 0x7f, 0x01, 0x7f, 0x60, 0x00, 0x00,
      };
      auto rec_a = wasm::AnalyzeModule(rec_mod);
      auto multi_a = wasm::AnalyzeModule(multi_rec_mod);
      auto std_a = wasm::AnalyzeModule(BuildCrossLinkProviderModule());
      const bool standalone_gate_ok =
          rec_a != nullptr && rec_a->IsStandaloneFinalFuncType(0) &&
          std_a != nullptr && std_a->IsStandaloneFinalFuncType(0) &&
          rec_a->types[0].canonical_id == std_a->types[0].canonical_id &&
          multi_a != nullptr && !multi_a->IsStandaloneFinalFuncType(0) &&
          !multi_a->IsStandaloneFinalFuncType(1);
      fn_scoped_safe_ok = syntax.Accepts(printed, &link_err) &&
                          !has_foo_call_inside_foo && standalone_gate_ok;
      fn_msg = StringPrintf("no_foo_fwd=%d standalone_gate=%d",
                            !has_foo_call_inside_foo ? 1 : 0,
                            standalone_gate_ok ? 1 : 0);
    }
    TunableRegistry::Instance().Reset();
  }
  checker->Check(
      "wasm js drive cross-link: skips JS forwarding inside functions and "
      "gates standalone helper types",
      fn_scoped_safe_ok, fn_msg);

  // Check that `fct2` forwarding uses `globalThis.wclDepth` and
  // `globalThis.wclCalls` with write verification and `cross_link_call_budget`.
  bool global_guard_ok = false;
  std::string guard_msg;
  if (mut != nullptr) {
    const std::vector<uint8_t> m2 = BuildCrossLinkImporterModule();
    const std::string seed_src =
        "function fct2(x) { return x | 0; }\nconst b2 = new Uint8Array(" +
        FormatBytesArray(m2) + ");\n";
    SetSingleMode("mutators.WasmJsDrive.cross_link_weight");
    TunableRegistry::Instance().Set(
        "mutators.WasmJsDrive.cross_link_wasm_to_wasm_chance", 0.0, &guard_msg);
    TunableRegistry::Instance().Set(
        "mutators.WasmJsDrive.cross_link_js_func_chance", 1.0, &guard_msg);
    TunableRegistry::Instance().Set(
        "mutators.WasmJsDrive.cross_link_callable_shape_chance", 0.0,
        &guard_msg);
    TunableRegistry::Instance().Set("mutators.WasmJsDrive.evil_import_chance",
                                    0.0, &guard_msg);
    TunableRegistry::Instance().Set("mutators.WasmJsDrive.cross_link_max_depth",
                                    3, &guard_msg);
    TunableRegistry::Instance().Set(
        "mutators.WasmJsDrive.cross_link_call_budget", 7, &guard_msg);
    ProgramPtr p = ParseSeed(seed_src, &guard_msg);
    Random rng_g(53);
    std::string detail;
    auto m = p != nullptr ? ApplyMutation(*mut, *p, nullptr, rng_g, env,
                                          *generators, 1, &detail)
                          : nullptr;
    if (m != nullptr) {
      const std::string printed = fast::Print(m->root());
      fast::ParseError perr;
      auto rep =
          fast::Parser::ParseScript(printed, fast::ParseOptions{}, &perr);
      global_guard_ok =
          syntax.Accepts(printed, &guard_msg) && rep != nullptr &&
          printed.find("wdep") == std::string::npos &&
          printed.find("globalThis.wclDepth") != std::string::npos &&
          printed.find("globalThis.wclCalls") != std::string::npos &&
          printed.find("< 3") != std::string::npos &&
          printed.find("< 7") != std::string::npos &&
          printed.find("=== wnd") != std::string::npos &&
          printed.find("=== wnc") != std::string::npos;
      if (!global_guard_ok && guard_msg.empty()) {
        guard_msg = "missing globalThis depth/budget guard or leaked wdep";
      }
    }
    TunableRegistry::Instance().Reset();
  }
  checker->Check(
      "wasm js drive cross-link: fct2 forwarding uses globalThis depth and "
      "call budget",
      global_guard_ok, global_guard_ok ? "globalThis guard ok" : guard_msg);

  // Check that `EmitCrossLinkMode` drops stale-epoch providers before
  // checking the self-link fallback.
  bool stale_fallback_ok = false;
  std::string stale_msg;
  if (mut != nullptr) {
    // Fresh provider module with `(i32)->(i32)` export `"ep"` and no imports.
    std::vector<uint8_t> prov_mod = BuildWasmModuleHeader();
    AppendWasmSection(&prov_mod, 1, {0x01, 0x60, 0x01, 0x7f, 0x01, 0x7f});
    AppendWasmSection(&prov_mod, 3, {0x01, 0x00});
    AppendWasmSection(&prov_mod, 7, {0x01, 0x02, 'e', 'p', 0x00, 0x00});
    AppendWasmSection(&prov_mod, 10, {0x01, 0x04, 0x00, 0x20, 0x00, 0x0b});
    AppendWasmSection(&prov_mod, 0,
                      {0x09, 'e', 'p', '_', 'p', 'r', 'o', 'v', '_', 'b'});

    // Fresh filler module with 35 distinct struct types to push type count past
    // `small_limit`, followed by a fresh trigger module that hits the reset.
    auto make_struct_mod = [](int min_fields, int max_fields,
                              std::initializer_list<uint8_t> tag) {
      std::vector<uint8_t> m = BuildWasmModuleHeader();
      std::vector<uint8_t> type_sec;
      const uint32_t count = static_cast<uint32_t>(max_fields - min_fields + 1);
      type_sec.push_back(static_cast<uint8_t>(count));
      for (int k = min_fields; k <= max_fields; ++k) {
        type_sec.push_back(0x5f);
        type_sec.push_back(static_cast<uint8_t>(k));
        for (int fi = 0; fi < k; ++fi) {
          type_sec.push_back(0x7f);
          type_sec.push_back(0x00);
        }
      }
      AppendWasmSection(&m, 1, type_sec);
      AppendWasmSection(&m, 0, tag);
      return m;
    };
    const std::vector<uint8_t> fill_mod = make_struct_mod(
        1, 35, {0x09, 'e', 'p', '_', 'f', 'i', 'l', 'l', '_', 'b'});
    const std::vector<uint8_t> trigger_mod = make_struct_mod(
        36, 36, {0x09, 'e', 'p', '_', 't', 'r', 'i', 'g', '_', 'b'});

    // Fresh self-linkable importer exporting `"self_f"` matching its import.
    std::vector<uint8_t> self_mod = BuildWasmModuleHeader();
    AppendWasmSection(&self_mod, 1, {0x01, 0x60, 0x01, 0x7f, 0x01, 0x7f});
    AppendWasmSection(&self_mod, 2, {0x01, 0x01, 'm', 0x01, 'a', 0x00, 0x00});
    AppendWasmSection(&self_mod, 3, {0x02, 0x00, 0x00});
    AppendWasmSection(&self_mod, 7,
                      {0x02, 0x03, 'r', 'u', 'n', 0x00, 0x01, 0x06, 's', 'e',
                       'l', 'f', '_', 'f', 0x00, 0x02});
    AppendWasmSection(&self_mod, 10,
                      {0x02, 0x06, 0x00, 0x20, 0x00, 0x10, 0x00, 0x0b, 0x04,
                       0x00, 0x20, 0x00, 0x0b});
    AppendWasmSection(&self_mod, 0,
                      {0x09, 'e', 'p', '_', 's', 'e', 'l', 'f', '_', 'b'});

    const std::string stale_seed =
        "const b1 = new Uint8Array(" + FormatBytesArray(prov_mod) + ");\n" +
        "const bf = new Uint8Array(" + FormatBytesArray(fill_mod) + ");\n" +
        "const bt = new Uint8Array(" + FormatBytesArray(trigger_mod) + ");\n" +
        "const b2 = new Uint8Array(" + FormatBytesArray(self_mod) + ");\n";

    wasm::TypingManager& mgr = wasm::TypingManager::Instance();
    SetSingleMode("mutators.WasmJsDrive.cross_link_weight");
    TunableRegistry::Instance().Set(
        "mutators.WasmJsDrive.cross_link_wasm_to_wasm_chance", 1.0, &stale_msg);
    TunableRegistry::Instance().Set(
        "mutators.WasmJsDrive.cross_link_js_func_chance", 0.0, &stale_msg);
    TunableRegistry::Instance().Set(
        "mutators.WasmJsDrive.cross_link_callable_shape_chance", 0.0,
        &stale_msg);
    TunableRegistry::Instance().Set("mutators.WasmJsDrive.evil_import_chance",
                                    0.0, &stale_msg);
    TunableRegistry::Instance().Set(
        "mutators.WasmJsDrive.max_cross_link_providers", 4, &stale_msg);
    const size_t small_limit =
        std::max<size_t>(48, mgr.CurrentTypeCount() + 10);
    TunableRegistry::Instance().Set(
        "wasm.typing.type_limit", static_cast<double>(small_limit), &stale_msg);
    TunableRegistry::Instance().Set("wasm.typing.allow_reset", 1.0, &stale_msg);

    ProgramPtr p_stale = ParseSeed(stale_seed, &stale_msg);
    // Find the first seed that picks `self_mod` first in candidate order
    // so `prov_mod` matches before `fill_mod` and `trigger_mod` reset the
    // epoch.
    const uint64_t epoch_before = mgr.Epoch();
    for (uint64_t s = 1; s <= 32; ++s) {
      Random r_pick(s);
      size_t ord[4] = {0, 1, 2, 3};
      for (size_t i = 4; i > 1; --i) {
        std::swap(ord[i - 1], ord[r_pick.Index(i)]);
      }
      if (ord[0] != 3) {
        continue;
      }
      Random r_stale(s);
      std::string detail;
      auto m_stale = p_stale != nullptr
                         ? ApplyMutation(*mut, *p_stale, nullptr, r_stale, env,
                                         *generators, 1, &detail)
                         : nullptr;
      if (m_stale != nullptr) {
        const std::string printed = fast::Print(m_stale->root());
        stale_fallback_ok = syntax.Accepts(printed, &stale_msg) &&
                            mgr.Epoch() > epoch_before &&
                            detail.find("2 provider(s)") != std::string::npos &&
                            printed.find("self_f") != std::string::npos &&
                            printed.find(".ep") == std::string::npos;
        stale_msg = StringPrintf("epoch=%llu->%llu detail=%s",
                                 static_cast<unsigned long long>(epoch_before),
                                 static_cast<unsigned long long>(mgr.Epoch()),
                                 detail.c_str());
      } else {
        stale_msg = "ApplyMutation returned null: " + detail;
      }
      break;
    }
    TunableRegistry::Instance().Reset();
  }
  checker->Check(
      "wasm js drive cross-link: stale provider filter precedes self-link "
      "fallback",
      stale_fallback_ok, stale_msg);
}

}  // namespace

void RunWasmJsDriveChecks(Checker* checker) {
  CheckAllModesAndSeeds(checker);
  CheckInlineEditGuards(checker);
  CheckDriveHelpersGuards(checker);
  CheckDriveModeGuards(checker);
  CheckCrossLinkMode(checker);
}

void RunWasmJsDriveExecutionChecks(Checker* checker, ScriptRunner* runner) {
  if (runner == nullptr) {
    return;
  }
  const Environment& env = Environment::Default();
  std::unique_ptr<MutatorSet> mutators = MutatorSet::CreateDefault();
  std::unique_ptr<GeneratorSet> generators = GeneratorSet::CreateDefault();
  Mutator* mut = mutators != nullptr ? mutators->Find("WasmJsDrive") : nullptr;
  if (!checker->Check("wasm js drive d8: WasmJsDrive mutator available",
                      mut != nullptr)) {
    return;
  }
  ScopedTunableRestore restore;
  if (!restore.Set("mutators.WasmJsDrive.opt_caller_weight", 0.0) ||
      !restore.Set("mutators.WasmJsDrive.tier_drive_weight", 0.0) ||
      !restore.Set("mutators.WasmJsDrive.multi_instance_weight", 0.0) ||
      !restore.Set("mutators.WasmJsDrive.compile_paths_weight", 0.0) ||
      !restore.Set("mutators.WasmJsDrive.jspi_weight", 0.0) ||
      !restore.Set("mutators.WasmJsDrive.worker_threads_weight", 0.0) ||
      !restore.Set("mutators.WasmJsDrive.memory_lifecycle_weight", 0.0) ||
      !restore.Set("mutators.WasmJsDrive.module_lifecycle_weight", 0.0) ||
      !restore.Set("mutators.WasmJsDrive.exceptions_stacks_weight", 0.0) ||
      !restore.Set("mutators.WasmJsDrive.debugger_profiler_weight", 0.0) ||
      !restore.Set("mutators.WasmJsDrive.js_inline_weight", 0.0) ||
      !restore.Set("mutators.WasmJsDrive.cross_link_weight", 1.0) ||
      !restore.Set("mutators.WasmJsDrive.cross_link_wasm_to_wasm_chance",
                   0.0) ||
      !restore.Set("mutators.WasmJsDrive.cross_link_js_func_chance", 1.0) ||
      !restore.Set("mutators.WasmJsDrive.cross_link_callable_shape_chance",
                   0.0) ||
      !restore.Set("mutators.WasmJsDrive.evil_import_chance", 0.0) ||
      !restore.Set("mutators.WasmJsDrive.cross_link_max_depth", 2.0) ||
      !restore.Set("mutators.WasmJsDrive.cross_link_call_budget", 6.0)) {
    checker->Check("wasm js drive d8: configure cross-link tunables", false);
    return;
  }

  const std::vector<uint8_t> m2 = BuildCrossLinkImporterModule();
  // `fct2` mimics a moved or re-entering callback calling the module again.
  const std::string seed_src =
      "let reentryFn = null;\n"
      "function fct2(x) {\n"
      "  globalThis.fct2Calls = (globalThis.fct2Calls | 0) + 1;\n"
      "  if (typeof reentryFn === 'function') reentryFn(x);\n"
      "  return (x | 0) + 1;\n"
      "}\n"
      "const b2 = new Uint8Array(" +
      FormatBytesArray(m2) + ");\n";
  std::string err;
  ProgramPtr seed = ParseSeed(seed_src, &err);
  Random rng(59);
  auto mutated = seed != nullptr ? ApplyMutation(*mut, *seed, nullptr, rng, env,
                                                 *generators, 1, &err)
                                 : nullptr;
  bool ok = mutated != nullptr;
  std::string run_msg = err;
  if (ok) {
    std::string script = fast::Print(mutated->root());
    // Hook `reentryFn` to the exported `run` wrapper, check the budget cap at
    // 6, and check frozen `globalThis` stops in both sloppy and strict modes.
    script +=
        "\nreentryFn = function(v) { if (typeof wf0 === 'function') return "
        "wf0(v); };\n"
        "globalThis.wclDepth = 0;\n"
        "globalThis.wclCalls = 0;\n"
        "globalThis.fct2Calls = 0;\n"
        "for (let k = 0; k < 20; ++k) { if (typeof wf0 === 'function') wf0(k); "
        "}\n"
        "if (globalThis.wclDepth !== 0) throw new Error('bad depth ' + "
        "globalThis.wclDepth);\n"
        "if (globalThis.wclCalls !== 6) throw new Error('bad budget ' + "
        "globalThis.wclCalls);\n"
        "if (globalThis.fct2Calls !== 6) throw new Error('bad fct2Calls ' + "
        "globalThis.fct2Calls);\n"
        "globalThis.wclCalls = 0;\n"
        "Object.freeze(globalThis);\n"
        "if (typeof wf0 === 'function') wf0(1);\n"
        "(function() { 'use strict'; if (typeof wf0 === 'function') wf0(2); "
        "})();\n"
        "if (globalThis.fct2Calls !== 6) throw new Error('frozen bypassed');\n";
    ScriptRunner::Result res;
    if (!runner->Run(script, &res, &err)) {
      ok = false;
      run_msg = err;
    } else if (!res.execution.succeeded()) {
      ok = false;
      run_msg = StringPrintf("outcome=%s stderr=%s",
                             OutcomeName(res.execution.outcome),
                             res.execution.stderr_output.c_str());
    }
  }
  checker->Check(
      "wasm js drive d8: globalThis depth, call budget, and frozen-global "
      "guard hold at runtime",
      ok, ok ? "budget=6, depth=0, frozen ok" : run_msg);
}

}  // namespace redline
