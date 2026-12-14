// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/commands/selftest_wasm_module_edit.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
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
#include "experimental/redline/mutators/mutator.h"
#include "experimental/redline/wasm/module_edit.h"
#include "experimental/redline/wasm/typing.h"

namespace redline {

namespace {

// Builds a minimal module with no table, no memory, no tag, one non-final
// struct, one non-final array, one immutable imported global and one function.
// Types:
//   type 0: sub () (struct (mut i32)).
//   type 1: sub () (array (mut i32)).
//   type 2: sub () (func (i32) -> (i32)).
// Import: global #0 `m.g0` (const i32).
// Defined function #0: type 2, returns param 0.
// Export: `f0` -> func #0.
std::vector<uint8_t> BuildModuleEditSeed() {
  std::vector<uint8_t> mod = BuildWasmModuleHeader();

  AppendWasmSection(&mod, 1,
                    {0x03,
                     // type 0: sub () (struct (mut i32))
                     0x50, 0x00, 0x5f, 0x01, 0x7f, 0x01,
                     // type 1: sub () (array (mut i32))
                     0x50, 0x00, 0x5e, 0x7f, 0x01,
                     // type 2: sub () (func (i32) -> (i32))
                     0x50, 0x00, 0x60, 0x01, 0x7f, 0x01, 0x7f});

  // Import section: 1 immutable i32 global `m.g0`.
  AppendWasmSection(&mod, 2,
                    {0x01, 0x01, 'm', 0x02, 'g', '0', 0x03, 0x7f, 0x00});

  // Function section: func #0 uses type 2.
  AppendWasmSection(&mod, 3, {0x01, 0x02});

  // Export section: export func #0 as `f0`.
  AppendWasmSection(&mod, 7, {0x01, 0x02, 'f', '0', 0x00, 0x00});

  // Code section: func #0 is `local.get 0, end`.
  AppendWasmSection(&mod, 10, {0x01, 0x04, 0x00, 0x20, 0x00, 0x0b});

  // Trailing custom section to check preservation.
  AppendWasmSection(&mod, 0, {0x03, 't', 'a', 'g', 0x42});
  return mod;
}

void CheckGapEdits(Checker* checker) {
  TunableRegistry& reg = TunableRegistry::Instance();
  reg.Reset();
  bool def_zero = true;
  for (const char* tname : {"mutators.WasmModuleEdit.custom_section_weight",
                            "mutators.WasmModuleEdit.stringref_weight",
                            "mutators.WasmModuleEdit.subtype_gap_weight"}) {
    const Tunable* tun = reg.Find(tname);
    if (tun == nullptr || tun->default_value() != 0.0) {
      def_zero = false;
    }
  }

  auto mutators = MutatorSet::CreateDefault();
  auto generators = GeneratorSet::CreateDefault();
  const Environment& env = Environment::Default();
  Mutator* mut = mutators->Find("WasmModuleEdit");
  const std::vector<uint8_t> mod = BuildModuleEditSeed();
  auto a0 = wasm::AnalyzeModule(mod);
  wasm::ModuleEditPlan setup;
  setup.appends.push_back(
      wasm::VectorSectionAppend{wasm::kSectionTable, 1, {0x70, 0x00, 0x04}});
  setup.appends.push_back(
      wasm::VectorSectionAppend{wasm::kSectionMemory, 1, {0x00, 0x01}});
  std::vector<uint8_t> rich_mod;
  bool ok = def_zero && mut != nullptr && a0 != nullptr &&
            wasm::ApplyModuleSectionEdits(mod, *a0, setup, &rich_mod);
  auto prog = ok ? WrapWasmBytesProgram(rich_mod) : nullptr;
  ok = ok && prog != nullptr;

  bool seen_bh = false;
  bool seen_name = false;
  bool seen_debug = false;
  bool seen_str = false;
  bool seen_sub = false;
  bool seen_eh = false;
  bool seen_gc = false;
  std::string err;

  auto run_mode = [&](const char* only_weight, int steps, int seed_base) {
    reg.Reset();
    for (const char* w : {"mutators.WasmModuleEdit.custom_section_weight",
                          "mutators.WasmModuleEdit.stringref_weight",
                          "mutators.WasmModuleEdit.subtype_gap_weight"}) {
      ok = ok && reg.Set(w, 0.0, &err);
    }
    ok = ok && reg.Set(only_weight, 10.0, &err);
    for (int i = 0; i < steps && ok; ++i) {
      Random rng(static_cast<uint64_t>(seed_base + i));
      std::string detail;
      auto out = ApplyMutation(*mut, *prog, nullptr, rng, env, *generators, 1,
                               &detail);
      if (out == nullptr) {
        continue;
      }
      const fast::WasmBytesLiteral* lit = FindFirstWasmLiteral(out.get());
      auto analyzed =
          lit != nullptr ? wasm::AnalyzeModule(lit->bytes, &err) : nullptr;
      if (analyzed == nullptr) {
        ok = false;
        break;
      }
      if (detail.find("branch_hints") != std::string::npos &&
          std::ranges::find(analyzed->custom_section_names,
                            "metadata.code.branch_hint") !=
              analyzed->custom_section_names.end()) {
        seen_bh = true;
      }
      if (detail.find("add-custom name") != std::string::npos &&
          std::ranges::find(analyzed->custom_section_names, "name") !=
              analyzed->custom_section_names.end()) {
        seen_name = true;
      }
      if (detail.find("add-custom debug") != std::string::npos) {
        seen_debug = true;
      }
      if (detail.find("add-stringref") != std::string::npos &&
          analyzed->num_stringref_literals > 0) {
        seen_str = true;
      }
      if (detail.find("add-subtype-variance") != std::string::npos) {
        seen_sub = true;
      }
      if (detail.find("add-legacy-eh-rethrow-delegate") != std::string::npos) {
        seen_eh = true;
      }
      if (detail.find("add-constexpr-gc-seg-numeric") != std::string::npos) {
        seen_gc = true;
      }
    }
  };

  run_mode("mutators.WasmModuleEdit.custom_section_weight", 25, 41000);
  run_mode("mutators.WasmModuleEdit.stringref_weight", 15, 42000);
  run_mode("mutators.WasmModuleEdit.subtype_gap_weight", 30, 43000);
  reg.Reset();

  const bool all_hit = ok && seen_bh && seen_name && seen_debug && seen_str &&
                       seen_sub && seen_eh && seen_gc;
  checker->Check(
      "WasmModuleEdit: weight-0 gap modes stay valid and cover all shapes",
      all_hit,
      err.empty() ? StringPrintf("bh=%d nm=%d dbg=%d str=%d sub=%d eh=%d gc=%d",
                                 seen_bh, seen_name, seen_debug, seen_str,
                                 seen_sub, seen_eh, seen_gc)
                  : err);

  // Check that `ref.cast_desc_eq` encodes multi-byte `s33` heap types at
  // index >= 64.
  auto a_rich = wasm::AnalyzeModule(rich_mod, &err);
  std::vector<uint8_t> pad_types;
  for (int i = 0; i < 64; ++i) {
    pad_types.push_back(0x60);
    pad_types.push_back(0x00);
    pad_types.push_back(0x00);
  }
  wasm::ModuleEditPlan setup_64;
  setup_64.appends.push_back(
      wasm::VectorSectionAppend{wasm::kSectionType, 64, std::move(pad_types)});
  std::vector<uint8_t> mod_64;
  bool ok_64 =
      a_rich != nullptr &&
      wasm::ApplyModuleSectionEdits(rich_mod, *a_rich, setup_64, &mod_64, &err);
  auto prog_64 = ok_64 ? WrapWasmBytesProgram(mod_64) : nullptr;
  ok_64 = ok_64 && prog_64 != nullptr;
  bool seen_gc_64 = false;
  if (ok_64) {
    reg.Reset();
    for (const char* w : {"mutators.WasmModuleEdit.custom_section_weight",
                          "mutators.WasmModuleEdit.stringref_weight"}) {
      ok_64 = ok_64 && reg.Set(w, 0.0, &err);
    }
    ok_64 = ok_64 &&
            reg.Set("mutators.WasmModuleEdit.subtype_gap_weight", 10.0, &err);
    for (int i = 0; i < 20 && ok_64; ++i) {
      Random rng(static_cast<uint64_t>(44000 + i));
      std::string detail;
      auto out = ApplyMutation(*mut, *prog_64, nullptr, rng, env, *generators,
                               1, &detail);
      if (out == nullptr) {
        continue;
      }
      const fast::WasmBytesLiteral* lit = FindFirstWasmLiteral(out.get());
      auto analyzed =
          lit != nullptr ? wasm::AnalyzeModule(lit->bytes, &err) : nullptr;
      if (analyzed == nullptr || analyzed->num_types <= 64) {
        ok_64 = false;
        break;
      }
      if (detail.find("add-constexpr-gc-seg-numeric") != std::string::npos) {
        seen_gc_64 = true;
      }
    }
    reg.Reset();
  }
  checker->Check(
      "WasmModuleEdit: subtype_gap_weight validates s33 heap types at >= 64",
      ok_64 && seen_gc_64, err);

  // Zero edit weights must return no-op before calling AnalyzeModule.
  const std::vector<uint8_t> damaged_bytes = {
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x21, 0x01, 0x00,
  };
  auto damaged_prog = WrapWasmBytesProgram(damaged_bytes);
  bool zero_weight_ok =
      mut != nullptr && damaged_prog != nullptr &&
      reg.Set("mutators.WasmModuleEdit.custom_section_weight", 0.0, &err) &&
      reg.Set("mutators.WasmModuleEdit.stringref_weight", 0.0, &err) &&
      reg.Set("mutators.WasmModuleEdit.subtype_gap_weight", 0.0, &err);
  uint64_t zero_fail_delta = 0;
  if (zero_weight_ok) {
    const wasm::TypingStats before = wasm::TypingManager::Instance().Stats();
    Random zrng(51001);
    std::string zdetail;
    auto out = ApplyMutation(*mut, *damaged_prog, nullptr, zrng, env,
                             *generators, 1, &zdetail);
    const wasm::TypingStats after = wasm::TypingManager::Instance().Stats();
    zero_fail_delta = after.failures - before.failures;
    zero_weight_ok = out == nullptr && zero_fail_delta == 0;
  }
  reg.Reset();
  checker->Check(
      "WasmModuleEdit: zero edit weights skip AnalyzeModule", zero_weight_ok,
      StringPrintf("ok=%d dfail=%llu", zero_weight_ok ? 1 : 0,
                   static_cast<unsigned long long>(zero_fail_delta)));
}

}  // namespace

void RunWasmModuleEditChecks(Checker* checker) {
  std::string v8_err;
  if (!checker->Check("WasmModuleEdit: V8 initializes",
                      InitializeV8(FuzzConfig().v8_flags, &v8_err), v8_err)) {
    return;
  }
  CheckGapEdits(checker);
}

}  // namespace redline
