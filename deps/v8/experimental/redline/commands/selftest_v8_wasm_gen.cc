// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/commands/selftest_v8_wasm_gen.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "experimental/redline/base/log.h"
#include "experimental/redline/base/v8_runtime.h"
#include "experimental/redline/commands/selftest_wasm_helpers.h"
#include "experimental/redline/core/builder.h"
#include "experimental/redline/core/environment.h"
#include "experimental/redline/core/program.h"
#include "experimental/redline/core/random.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/engine/config.h"
#include "experimental/redline/exec/runner.h"
#include "experimental/redline/fast/ast.h"
#include "experimental/redline/fast/ast_visit.h"
#include "experimental/redline/fast/parser.h"
#include "experimental/redline/fast/printer.h"
#include "experimental/redline/fast/tree.h"
#include "experimental/redline/generators/generator.h"
#include "experimental/redline/generators/wasm_module.h"
#include "experimental/redline/mutators/mutator.h"
#include "experimental/redline/wasm/typing.h"
#include "experimental/redline/wasm/v8_random_module.h"

namespace redline {

namespace {

constexpr uint64_t kSeedBase = 20261127;

std::vector<std::vector<uint8_t>> CollectWasmBytes(fast::Node* root) {
  std::vector<std::vector<uint8_t>> out;
  fast::Walk(root, [&](fast::Node* n) {
    if (auto* w = n->As<fast::WasmBytesLiteral>()) {
      out.push_back(w->bytes);
    }
    return true;
  });
  return out;
}

bool HasMixedEh(const wasm::ModuleAnalysis& analysis) {
  bool saw_legacy_try = false;
  bool saw_try_table = false;
  for (const wasm::FunctionAnalysis& fn : analysis.functions) {
    for (const wasm::InstructionRecord& inst : fn.instructions) {
      const std::string_view name(inst.opcode_name);
      if (name == "try") {
        saw_legacy_try = true;
      } else if (name == "try_table") {
        saw_try_table = true;
      }
    }
  }
  return saw_legacy_try && saw_try_table;
}

struct GeneratedProgram {
  std::string source;
  std::vector<std::vector<uint8_t>> modules;
};

bool GenerateOne(Generator* gen, const GeneratorSet& generators,
                 const Environment& env, uint64_t seed, bool allow_natives,
                 GeneratedProgram* out) {
  *out = GeneratedProgram{};
  Random rng(seed);
  auto tree = std::make_unique<fast::Tree>();
  tree->set_root(tree->New<fast::Program>());
  Builder builder(tree.get(), &rng, &env);
  GenContext ctx(builder, generators, env);
  ctx.natives = allow_natives;
  std::vector<fast::Statement*> stmts;
  ctx.out = &stmts;
  if (!gen->Generate(ctx, &stmts) || stmts.empty()) {
    return false;
  }
  auto* root = tree->root()->Cast<fast::Program>();
  root->body.insert(root->body.end(), stmts.begin(), stmts.end());
  out->modules = CollectWasmBytes(tree->root());
  out->source = fast::Print(tree->root());
  return true;
}

bool ApplyTunables(const std::vector<std::pair<const char*, double>>& pairs,
                   std::string* err) {
  TunableRegistry& reg = TunableRegistry::Instance();
  reg.Reset();
  for (const auto& [name, value] : pairs) {
    if (!reg.Set(name, value, err)) {
      return false;
    }
  }
  return true;
}

struct ModeCase {
  const char* label;
  std::optional<wasm::V8GenEntryPoint> expected_mode;
  std::vector<std::pair<const char*, double>> tunables;
  bool expect_builtins;
  bool expect_imports;
};

std::optional<std::string_view> PropKeyName(fast::Expression* key) {
  if (key == nullptr) {
    return std::nullopt;
  }
  if (const auto* id = key->As<fast::Identifier>()) {
    return id->name;
  }
  if (const auto* str = key->As<fast::StringLiteral>()) {
    return str->value;
  }
  return std::nullopt;
}

bool CheckImportObjectMatches(const fast::Node* root,
                              const wasm::ModuleAnalysis& analysis,
                              std::string* error) {
  std::map<std::string, std::set<std::string>> expected;
  for (const wasm::ImportInfo& imp : analysis.imports) {
    if (imp.builtin_kind == wasm::BuiltinImportKind::kNone) {
      expected[imp.module_name].insert(imp.field_name);
    }
  }
  if (expected.empty()) {
    return true;
  }
  std::map<std::string, std::set<std::string>> emitted;
  bool found_decl = false;
  fast::Walk(const_cast<fast::Node*>(root), [&](fast::Node* node) {
    const auto* decl = node->As<fast::VariableDeclarator>();
    if (decl == nullptr || decl->target == nullptr || decl->init == nullptr) {
      return true;
    }
    const auto* id = decl->target->As<fast::Identifier>();
    if (id == nullptr || id->name != "imports0") {
      return true;
    }
    found_decl = true;
    const auto* obj = decl->init->As<fast::ObjectExpression>();
    if (obj == nullptr) {
      return true;
    }
    for (fast::Node* mnode : obj->properties) {
      const auto* mprop = mnode->As<fast::Property>();
      const auto mod_name =
          mprop != nullptr ? PropKeyName(mprop->key) : std::nullopt;
      const auto* inner = mprop != nullptr && mprop->value != nullptr
                              ? mprop->value->As<fast::ObjectExpression>()
                              : nullptr;
      if (!mod_name.has_value() || inner == nullptr) {
        continue;
      }
      auto& fields = emitted[std::string(*mod_name)];
      for (fast::Node* fnode : inner->properties) {
        const auto* fprop = fnode->As<fast::Property>();
        const auto fname =
            fprop != nullptr ? PropKeyName(fprop->key) : std::nullopt;
        if (fname.has_value()) {
          fields.insert(std::string(*fname));
        }
      }
    }
    return false;
  });
  if (!found_decl) {
    *error = "missing imports0 declaration";
    return false;
  }
  if (emitted != expected) {
    *error = "imports0 does not match module non-builtin imports";
    return false;
  }
  return true;
}

bool HasFuncExportSig(const wasm::ModuleAnalysis& analysis,
                      std::string_view name,
                      std::initializer_list<wasm::ValueTypeKind> params,
                      std::initializer_list<wasm::ValueTypeKind> results) {
  for (const wasm::ExportInfo& exp : analysis.exports) {
    if (exp.kind != wasm::ImportExportKind::kFunction || exp.name != name) {
      continue;
    }
    const wasm::FunctionSigInfo& sig = analysis.FunctionSig(exp.index);
    if (sig.params.size() != params.size() ||
        sig.results.size() != results.size()) {
      return false;
    }
    size_t idx = 0;
    for (wasm::ValueTypeKind k : params) {
      if (sig.params[idx++].kind != k) {
        return false;
      }
    }
    idx = 0;
    for (wasm::ValueTypeKind k : results) {
      if (sig.results[idx++].kind != k) {
        return false;
      }
    }
    return true;
  }
  return false;
}

bool HasExportKind(const wasm::ModuleAnalysis& analysis, std::string_view name,
                   wasm::ImportExportKind kind) {
  return std::ranges::any_of(analysis.exports, [&](const wasm::ExportInfo& e) {
    return e.kind == kind && e.name == name;
  });
}

}  // namespace

void RunV8WasmGenChecks(Checker* checker) {
  TunableRegistry& reg = TunableRegistry::Instance();
  reg.Reset();

  std::unique_ptr<GeneratorSet> generators = GeneratorSet::CreateDefault();
  Generator* gen = generators->Find("V8WasmModule");

  if (!wasm::HasV8RandomModuleGenerator()) {
    wasm::V8GenRequest req;
    const uint8_t bytes[4] = {1, 2, 3, 4};
    req.data = bytes;
    wasm::V8GenModule mod;
    Random rng(kSeedBase);
    fast::Tree tree;
    tree.set_root(tree.New<fast::Program>());
    const Environment& env = Environment::Default();
    Builder builder(&tree, &rng, &env);
    GenContext ctx(builder, *generators, env);
    GeneratedProgram prog;
    const bool ok =
        gen != nullptr && gen->weight() == 0.0 && !gen->Applicable(ctx) &&
        !GenerateOne(gen, *generators, env, kSeedBase, true, &prog) &&
        !wasm::GenerateV8WasmModule(req, &mod);
    checker->Check(
        "V8WasmModule: inapplicable when V8_WASM_RANDOM_FUZZERS is undefined",
        ok, ok ? "registered at weight 0, inapplicable" : "unexpected state");
    return;
  }

  checker->Check(
      "V8WasmModule: registered with default weight 0",
      gen != nullptr && gen->weight() == 0.0,
      gen != nullptr ? StringPrintf("weight=%.1f", gen->weight()) : "missing");
  if (gen == nullptr) {
    return;
  }

  std::string v8_err;
  if (!checker->Check("V8WasmModule: V8 initializes with mixed EH",
                      InitializeV8(FuzzConfig().v8_flags, &v8_err), v8_err)) {
    return;
  }
  SyntaxChecker syntax;
  const Environment& env = Environment::Default();

  const std::vector<ModeCase> cases = {
      {"Random(MVP)",
       wasm::V8GenEntryPoint::kRandom,
       {{"generators.V8WasmModule.init_expr_chance", 0},
        {"generators.V8WasmModule.deopt_chance", 0},
        {"generators.V8WasmModule.revec_chance", 0},
        {"generators.V8WasmModule.mvp_weight", 1},
        {"generators.V8WasmModule.simd_weight", 0},
        {"generators.V8WasmModule.wasmgc_weight", 0},
        {"generators.V8WasmModule.all_weight", 0},
        {"generators.V8WasmModule.import_chance", 1}},
       false,
       true},
      {"Random(Simd)",
       wasm::V8GenEntryPoint::kRandom,
       {{"generators.V8WasmModule.init_expr_chance", 0},
        {"generators.V8WasmModule.deopt_chance", 0},
        {"generators.V8WasmModule.revec_chance", 0},
        {"generators.V8WasmModule.mvp_weight", 0},
        {"generators.V8WasmModule.simd_weight", 1},
        {"generators.V8WasmModule.wasmgc_weight", 0},
        {"generators.V8WasmModule.all_weight", 0},
        {"generators.V8WasmModule.import_chance", 0}},
       false,
       false},
      {"Random(WasmGC)",
       wasm::V8GenEntryPoint::kRandom,
       {{"generators.V8WasmModule.init_expr_chance", 0},
        {"generators.V8WasmModule.deopt_chance", 0},
        {"generators.V8WasmModule.revec_chance", 0},
        {"generators.V8WasmModule.mvp_weight", 0},
        {"generators.V8WasmModule.simd_weight", 0},
        {"generators.V8WasmModule.wasmgc_weight", 1},
        {"generators.V8WasmModule.all_weight", 0},
        {"generators.V8WasmModule.import_chance", 1}},
       true,
       true},
      {"Random(All)",
       wasm::V8GenEntryPoint::kRandom,
       {{"generators.V8WasmModule.init_expr_chance", 0},
        {"generators.V8WasmModule.deopt_chance", 0},
        {"generators.V8WasmModule.revec_chance", 0},
        {"generators.V8WasmModule.mvp_weight", 0},
        {"generators.V8WasmModule.simd_weight", 0},
        {"generators.V8WasmModule.wasmgc_weight", 0},
        {"generators.V8WasmModule.all_weight", 1},
        {"generators.V8WasmModule.import_chance", 0}},
       true,
       false},
      {"InitExpressions",
       wasm::V8GenEntryPoint::kInitExpressions,
       {{"generators.V8WasmModule.init_expr_chance", 1},
        {"generators.V8WasmModule.deopt_chance", 0},
        {"generators.V8WasmModule.revec_chance", 0}},
       false,
       false},
      {"Deopt",
       wasm::V8GenEntryPoint::kDeopt,
       {{"generators.V8WasmModule.init_expr_chance", 0},
        {"generators.V8WasmModule.deopt_chance", 1},
        {"generators.V8WasmModule.revec_chance", 0}},
       true,
       false},
      {"Revec",
       wasm::V8GenEntryPoint::kRevec,
       {{"generators.V8WasmModule.init_expr_chance", 0},
        {"generators.V8WasmModule.deopt_chance", 0},
        {"generators.V8WasmModule.revec_chance", 1}},
       true,
       false},
  };

  constexpr int kSamplesPerMode = 20;
  int total_modules = 0;
  int analyzed_ok = 0;
  int mixed_eh_modules = 0;
  bool all_modes_ok = true;
  bool all_roundtrip_ok = true;
  bool all_syntax_ok = true;
  std::string detail;

  for (size_t c = 0; c < cases.size(); ++c) {
    const ModeCase& mc = cases[c];
    std::string terr;
    if (!ApplyTunables(mc.tunables, &terr)) {
      all_modes_ok = false;
      detail = StringPrintf("%s: tunable error: %s", mc.label, terr.c_str());
      break;
    }
    for (int i = 0; i < kSamplesPerMode; ++i) {
      const uint64_t seed = kSeedBase + static_cast<uint64_t>(c) * 1000 +
                            static_cast<uint64_t>(i);
      GeneratedProgram prog;
      if (!GenerateOne(gen, *generators, env, seed, /*allow_natives=*/true,
                       &prog)) {
        all_modes_ok = false;
        detail = StringPrintf("%s sample %d produced no output", mc.label, i);
        break;
      }
      if (prog.modules.size() != 1 || prog.modules[0].size() < 8) {
        all_modes_ok = false;
        detail = StringPrintf("%s sample %d had %zu WasmBytesLiteral nodes",
                              mc.label, i, prog.modules.size());
        break;
      }
      const bool has_builtins =
          prog.source.find("\"js-string\"") != std::string::npos;
      if (has_builtins != mc.expect_builtins) {
        all_modes_ok = false;
        detail =
            StringPrintf("%s sample %d builtins=%d expected=%d", mc.label, i,
                         has_builtins ? 1 : 0, mc.expect_builtins ? 1 : 0);
        break;
      }
      const bool has_imports_obj =
          prog.source.find("imports0") != std::string::npos;
      if (mc.expect_imports && !has_imports_obj) {
        all_modes_ok = false;
        detail =
            StringPrintf("%s sample %d missing import object", mc.label, i);
        break;
      }
      if (!mc.expect_imports && has_imports_obj) {
        all_modes_ok = false;
        detail = StringPrintf("%s sample %d unexpectedly emitted imports0",
                              mc.label, i);
        break;
      }

      ++total_modules;
      std::string analyze_err;
      std::shared_ptr<const wasm::ModuleAnalysis> analysis =
          wasm::AnalyzeModule(prog.modules[0], &analyze_err);
      if (analysis == nullptr) {
        all_modes_ok = false;
        detail = StringPrintf("%s sample %d AnalyzeModule failed: %s", mc.label,
                              i, analyze_err.c_str());
        break;
      }
      if (mc.expected_mode == wasm::V8GenEntryPoint::kInitExpressions) {
        if (!HasExportKind(*analysis, "f0",
                           wasm::ImportExportKind::kFunction) ||
            !HasExportKind(*analysis, "g0", wasm::ImportExportKind::kGlobal) ||
            prog.source.find(".value") == std::string::npos) {
          all_modes_ok = false;
          detail = StringPrintf("%s sample %d missing f0/g0 init-expr exports",
                                mc.label, i);
          break;
        }
      } else if (mc.expected_mode == wasm::V8GenEntryPoint::kDeopt) {
        if (!HasFuncExportSig(*analysis, "main", {wasm::ValueTypeKind::kI32},
                              {wasm::ValueTypeKind::kI32}) ||
            !HasExportKind(*analysis, "call_target_index",
                           wasm::ImportExportKind::kGlobal) ||
            prog.source.find(".main") == std::string::npos) {
          all_modes_ok = false;
          detail =
              StringPrintf("%s sample %d failed Deopt mode check", mc.label, i);
          break;
        }
      } else if (mc.expected_mode == wasm::V8GenEntryPoint::kRevec) {
        if (!HasFuncExportSig(
                *analysis, "main",
                {wasm::ValueTypeKind::kI32, wasm::ValueTypeKind::kI32,
                 wasm::ValueTypeKind::kI32},
                {wasm::ValueTypeKind::kI32}) ||
            HasExportKind(*analysis, "call_target_index",
                          wasm::ImportExportKind::kGlobal) ||
            prog.source.find(".main") == std::string::npos) {
          all_modes_ok = false;
          detail =
              StringPrintf("%s sample %d failed Revec mode check", mc.label, i);
          break;
        }
      }
      ++analyzed_ok;
      if (HasMixedEh(*analysis)) {
        ++mixed_eh_modules;
      }

      std::string parse_err;
      std::shared_ptr<Program> parsed =
          Program::Parse(prog.source, Lineage{}, &parse_err);
      if (parsed == nullptr) {
        all_roundtrip_ok = false;
        detail = StringPrintf("%s sample %d Program::Parse failed: %s",
                              mc.label, i, parse_err.c_str());
        break;
      }
      std::unique_ptr<fast::Tree> reparsed_tree = parsed->CopyTree();
      if (mc.expect_imports &&
          !CheckImportObjectMatches(reparsed_tree->root(), *analysis,
                                    &parse_err)) {
        all_modes_ok = false;
        detail =
            StringPrintf("%s sample %d: %s", mc.label, i, parse_err.c_str());
        break;
      }
      const std::string reprinted = fast::Print(reparsed_tree->root());
      const auto reparsed_bytes = CollectWasmBytes(reparsed_tree->root());
      if (reprinted != prog.source || reparsed_bytes != prog.modules) {
        all_roundtrip_ok = false;
        detail = StringPrintf("%s sample %d round-trip mismatch", mc.label, i);
        break;
      }

      std::string syntax_err;
      if (!syntax.Accepts(prog.source, &syntax_err)) {
        all_syntax_ok = false;
        detail = StringPrintf("%s sample %d V8 SyntaxChecker rejected: %s",
                              mc.label, i, syntax_err.c_str());
        break;
      }
    }
    if (!all_modes_ok || !all_roundtrip_ok || !all_syntax_ok) {
      break;
    }
  }

  checker->Check(
      "V8WasmModule: all entry points produce modules accepted by "
      "AnalyzeModule",
      all_modes_ok &&
          total_modules == static_cast<int>(cases.size()) * kSamplesPerMode &&
          analyzed_ok == total_modules && mixed_eh_modules > 0,
      all_modes_ok ? StringPrintf("%d/%d valid (%d mixed-EH)", analyzed_ok,
                                  total_modules, mixed_eh_modules)
                   : detail);

  checker->Check(
      "V8WasmModule: output parses, round-trips through Program and passes V8",
      all_roundtrip_ok && all_syntax_ok,
      (all_roundtrip_ok && all_syntax_ok)
          ? StringPrintf("%d/%d round-tripped and V8-accepted", total_modules,
                         total_modules)
          : detail);

  // Determinism: the same seed produces the exact same program in one build.
  bool det_ok = true;
  std::string det_detail;
  for (size_t c = 0; c < cases.size(); ++c) {
    const ModeCase& mc = cases[c];
    std::string terr;
    if (!ApplyTunables(mc.tunables, &terr)) {
      det_ok = false;
      det_detail = terr;
      break;
    }
    const uint64_t seed = kSeedBase + 90000 + static_cast<uint64_t>(c);
    GeneratedProgram a;
    GeneratedProgram b;
    if (!GenerateOne(gen, *generators, env, seed, /*allow_natives=*/true, &a) ||
        !GenerateOne(gen, *generators, env, seed, /*allow_natives=*/true, &b) ||
        a.source != b.source || a.modules != b.modules) {
      det_ok = false;
      det_detail = StringPrintf("%s differed for identical seed", mc.label);
      break;
    }
  }
  checker->Check("V8WasmModule: same seed gives the same program", det_ok,
                 det_ok ? StringPrintf("%zu modes deterministic", cases.size())
                        : det_detail);

  // Gating: `natives = false` emits no `%` runtime calls.
  reg.Reset();
  bool no_natives_ok = true;
  std::string natives_detail;
  for (int i = 0; i < 20; ++i) {
    GeneratedProgram prog;
    if (!GenerateOne(gen, *generators, env,
                     kSeedBase + 50000 + static_cast<uint64_t>(i),
                     /*allow_natives=*/false, &prog)) {
      no_natives_ok = false;
      natives_detail = "generation failed with natives=false";
      break;
    }
    if (prog.source.find('%') != std::string::npos) {
      no_natives_ok = false;
      natives_detail = "emitted native call when natives=false";
      break;
    }
  }
  checker->Check("V8WasmModule: natives=false emits no runtime calls",
                 no_natives_ok, no_natives_ok ? "20/20 clean" : natives_detail);

  // Normalized entry-point selection when probabilities exceed 1.0:
  // `init_expr_chance + deopt_chance > 1.0` must still leave weight for
  // `revec_chance`.
  {
    std::string norm_err;
    bool norm_ok =
        ApplyTunables({{"generators.V8WasmModule.init_expr_chance", 0.6},
                       {"generators.V8WasmModule.deopt_chance", 0.6},
                       {"generators.V8WasmModule.revec_chance", 0.6}},
                      &norm_err);
    bool saw_init = false;
    bool saw_deopt = false;
    bool saw_revec = false;
    for (int i = 0; i < 60 && norm_ok; ++i) {
      GeneratedProgram prog;
      if (!GenerateOne(gen, *generators, env,
                       kSeedBase + 80000 + static_cast<uint64_t>(i), true,
                       &prog) ||
          prog.modules.size() != 1) {
        norm_ok = false;
        break;
      }
      auto a = wasm::AnalyzeModule(prog.modules[0], &norm_err);
      if (a == nullptr) {
        norm_ok = false;
        break;
      }
      if (HasExportKind(*a, "g0", wasm::ImportExportKind::kGlobal) &&
          HasExportKind(*a, "f0", wasm::ImportExportKind::kFunction)) {
        saw_init = true;
      } else if (HasExportKind(*a, "call_target_index",
                               wasm::ImportExportKind::kGlobal)) {
        saw_deopt = true;
      } else if (HasFuncExportSig(
                     *a, "main",
                     {wasm::ValueTypeKind::kI32, wasm::ValueTypeKind::kI32,
                      wasm::ValueTypeKind::kI32},
                     {wasm::ValueTypeKind::kI32})) {
        saw_revec = true;
      }
    }
    checker->Check(
        "V8WasmModule: normalized chances fire all entry points above 1.0",
        norm_ok && saw_init && saw_deopt && saw_revec,
        StringPrintf("ok=%d init=%d deopt=%d revec=%d err=%s", norm_ok,
                     saw_init, saw_deopt, saw_revec, norm_err.c_str()));
  }

  // `GenerateV8WasmModule` rejects bad import types and non-kRandom imports,
  // normalizes empty `module_name` to `"m"`, and avoids empty
  // `kInitExpressions` signatures.
  {
    const std::array<uint8_t, 16> seed = {1, 2,  3,  4,  5,  6,  7,  8,
                                          9, 10, 11, 12, 13, 14, 15, 16};
    auto reject_import = [&](wasm::ValueType bad_type) {
      wasm::V8GenRequest req;
      req.entry_point = wasm::V8GenEntryPoint::kRandom;
      req.options = wasm::V8GenOptions::kAll;
      req.data = seed;
      req.imports.push_back(wasm::FunctionPort{
          "m", "f0", wasm::FunctionSignature{{bad_type}, {}}});
      wasm::V8GenModule mod;
      return !wasm::GenerateV8WasmModule(req, &mod) && mod.bytes.empty();
    };
    const wasm::ValueType shared_any{wasm::ValueTypeKind::kAnyRef, true, false,
                                     true};
    const wasm::ValueType exact_any{wasm::ValueTypeKind::kAnyRef, true, true,
                                    false};
    const bool rejects_bad_types =
        reject_import(wasm::ValueType::V128()) &&
        reject_import(wasm::ValueType::IndexedRef(0, true)) &&
        reject_import(wasm::ValueType{wasm::ValueTypeKind::kStringRef, true}) &&
        reject_import(shared_any) && reject_import(exact_any);

    bool rejects_non_random_imports = true;
    for (wasm::V8GenEntryPoint ep :
         {wasm::V8GenEntryPoint::kInitExpressions,
          wasm::V8GenEntryPoint::kDeopt, wasm::V8GenEntryPoint::kRevec}) {
      wasm::V8GenRequest req;
      req.entry_point = ep;
      req.data = seed;
      req.imports.push_back(wasm::FunctionPort{
          "m", "f0", wasm::FunctionSignature{{wasm::ValueType::I32()}, {}}});
      wasm::V8GenModule mod;
      if (wasm::GenerateV8WasmModule(req, &mod)) {
        rejects_non_random_imports = false;
      }
    }

    wasm::V8GenRequest norm_req;
    norm_req.entry_point = wasm::V8GenEntryPoint::kRandom;
    norm_req.options = wasm::V8GenOptions::kMvp;
    norm_req.data = seed;
    norm_req.imports.push_back(
        wasm::FunctionPort{"", "f0",
                           wasm::FunctionSignature{{wasm::ValueType::I32()},
                                                   {wasm::ValueType::I32()}}});
    wasm::V8GenModule norm_mod;
    std::string emp_err;
    auto norm_analysis = wasm::GenerateV8WasmModule(norm_req, &norm_mod)
                             ? wasm::AnalyzeModule(norm_mod.bytes, &emp_err)
                             : nullptr;
    const bool normalized_empty_mod =
        norm_analysis != nullptr && norm_mod.imports.size() == 1 &&
        norm_mod.imports[0].module_name == "m" &&
        !norm_analysis->imports.empty() &&
        norm_analysis->imports[0].module_name == "m";

    wasm::V8GenRequest init_req;
    init_req.entry_point = wasm::V8GenEntryPoint::kInitExpressions;
    init_req.data = seed;
    wasm::V8GenModule init_mod;
    const bool init_exports_ok =
        wasm::GenerateV8WasmModule(init_req, &init_mod) &&
        init_mod.exports.empty() && !init_mod.exported_globals.empty();

    checker->Check(
        "V8WasmModule: GenerateV8WasmModule checks inputs and init outputs",
        rejects_bad_types && rejects_non_random_imports &&
            normalized_empty_mod && init_exports_ok &&
            !wasm::GenerateV8WasmModule(init_req, nullptr),
        StringPrintf("bad=%d nonrand=%d norm=%d init=%d", rejects_bad_types,
                     rejects_non_random_imports, normalized_empty_mod,
                     init_exports_ok));
  }

  // `generators.WasmModule.seed_imports_from_exports_chance` defaults to 0.0
  // and seeds exact `canonical_id` imports from visible exports when enabled.
  {
    reg.Reset();
    const Tunable* seed_t =
        reg.Find("generators.WasmModule.seed_imports_from_exports_chance");
    const double def_chance = seed_t != nullptr ? (*seed_t)() : -1.0;

    // Provider M1 exporting `"f_num"` `(i32, i64) -> (f64)` and `"f_ref"`
    // `(i32, externref) -> (i32)`.
    // clang-format off
    const std::vector<uint8_t> m1_bytes = {
        0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
        // Type section: 2 standalone function signatures.
        0x01, 0x0d, 0x02,
        0x60, 0x02, 0x7f, 0x7e, 0x01, 0x7c,
        0x60, 0x02, 0x7f, 0x6f, 0x01, 0x7f,
        // Function section: func 0 (type 0), func 1 (type 1).
        0x03, 0x03, 0x02, 0x00, 0x01,
        // Export section: `"f_num"` -> 0, `"f_ref"` -> 1.
        0x07, 0x11, 0x02,
        0x05, 'f', '_', 'n', 'u', 'm', 0x00, 0x00,
        0x05, 'f', '_', 'r', 'e', 'f', 0x00, 0x01,
        // Code section: f0 pushes `0.0`, f1 pushes `local.get 0`.
        0x0a, 0x12, 0x02,
        0x0b, 0x00, 0x44, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0b,
        0x04, 0x00, 0x20, 0x00, 0x0b,
    };
    // clang-format on
    std::string err;
    auto m1_analysis = wasm::AnalyzeModule(m1_bytes);
    std::string m1_src = "const b0 = new Uint8Array([";
    for (size_t i = 0; i < m1_bytes.size(); ++i) {
      if (i > 0) m1_src += ", ";
      m1_src += std::to_string(m1_bytes[i]);
    }
    m1_src += "]);\n";

    auto has_exact_canon_match = [&](const wasm::ModuleAnalysis& a1,
                                     const wasm::ModuleAnalysis& a2) -> bool {
      if (a1.epoch() != a2.epoch()) {
        return false;
      }
      for (const wasm::ImportInfo& imp : a2.imports) {
        if (imp.kind != wasm::ImportExportKind::kFunction ||
            imp.index >= a2.function_sig_indices.size()) {
          continue;
        }
        const uint32_t s2 = a2.function_sig_indices[imp.index];
        if (s2 >= a2.types.size()) continue;
        const uint32_t cid2 = a2.types[s2].canonical_id;
        for (const wasm::ExportInfo& exp : a1.exports) {
          if (exp.kind != wasm::ImportExportKind::kFunction ||
              exp.index >= a1.function_sig_indices.size()) {
            continue;
          }
          const uint32_t s1 = a1.function_sig_indices[exp.index];
          if (s1 < a1.types.size() && a1.types[s1].canonical_id == cid2) {
            return true;
          }
        }
      }
      return false;
    };

    auto run_gen_once = [&](const char* gen_name, uint64_t rseed,
                            std::string* out_src,
                            std::vector<uint8_t>* m2_bytes_out) -> bool {
      fast::ParseError perr;
      auto tree =
          fast::Parser::ParseScript(m1_src, fast::ParseOptions{}, &perr);
      if (tree == nullptr) return false;
      Random lrng(rseed);
      Builder b(tree.get(), &lrng, &env);
      const auto slots = b.InsertionSlots();
      if (slots.empty()) return false;
      GenContext ctx = MakeGenContext(b, slots.back(), *generators, env);
      std::vector<fast::Statement*> stmts;
      Generator* g = generators->Find(gen_name);
      if (g == nullptr || !g->Generate(ctx, &stmts) || stmts.empty()) {
        return false;
      }
      b.InsertAll(slots.back(), stmts);
      *out_src = fast::Print(tree->root());
      std::string verr;
      if (!syntax.Accepts(*out_src, &verr)) return false;
      auto lits = CollectWasmBytes(tree->root());
      if (lits.size() < 2) return false;
      *m2_bytes_out = lits.back();
      return true;
    };

    // Baseline unchanged at default 0.0 after toggle + Reset().
    std::string base_wm;
    std::string reset_wm;
    std::vector<uint8_t> dummy_bytes;
    bool seed_det_ok = run_gen_once("WasmModule", 77, &base_wm, &dummy_bytes);
    reg.Set("generators.WasmModule.seed_imports_from_exports_chance", 1.0,
            &err);
    reg.Reset();
    seed_det_ok = seed_det_ok &&
                  run_gen_once("WasmModule", 77, &reset_wm, &dummy_bytes) &&
                  base_wm == reset_wm;

    // Seeded `WasmModule` and `V8WasmModule` match `M1` `canonical_id` and
    // emit valid modules.
    bool wm_ok = false;
    bool v8_ok = false;
    if (m1_analysis != nullptr) {
      reg.Reset();
      reg.Set("generators.WasmModule.seed_imports_from_exports_chance", 1.0,
              &err);
      std::string src;
      std::vector<uint8_t> m2b;
      if (run_gen_once("WasmModule", 101, &src, &m2b)) {
        auto m1_cur = wasm::AnalyzeModule(m1_bytes);
        auto m2_cur = wasm::AnalyzeModule(m2b);
        wm_ok = m1_cur != nullptr && m2_cur != nullptr &&
                has_exact_canon_match(*m1_cur, *m2_cur);
      }

      reg.Set("generators.V8WasmModule.init_expr_chance", 0.0, &err);
      reg.Set("generators.V8WasmModule.deopt_chance", 0.0, &err);
      reg.Set("generators.V8WasmModule.revec_chance", 0.0, &err);
      for (uint64_t s = 1; s <= 5 && !v8_ok; ++s) {
        if (run_gen_once("V8WasmModule", s, &src, &m2b)) {
          auto m1_cur = wasm::AnalyzeModule(m1_bytes);
          auto m2_cur = wasm::AnalyzeModule(m2b);
          if (m1_cur != nullptr && m2_cur != nullptr &&
              has_exact_canon_match(*m1_cur, *m2_cur)) {
            v8_ok = true;
          }
        }
      }
      reg.Reset();
    }

    checker->Check(
        "Wasm import seeding: default 0 keeps baseline, seeded WasmModule and "
        "V8WasmModule match canonical_id",
        def_chance == 0.0 && seed_det_ok && wm_ok && v8_ok,
        StringPrintf("def=%.2f det=%d wm=%d v8=%d", def_chance,
                     seed_det_ok ? 1 : 0, wm_ok ? 1 : 0, v8_ok ? 1 : 0));
  }

  // Retry seeded WasmGC modules up to 4 times when V8 binds an import into a
  // multi-type group.
  {
    reg.Reset();
    const Tunable* retry_t =
        reg.Find("generators.V8WasmModule.max_seeded_type_retries");
    const double def_retry = retry_t != nullptr ? (*retry_t)() : -1.0;

    std::vector<uint8_t> m1_main = BuildWasmModuleHeader();
    AppendWasmSection(&m1_main, 1,
                      {0x01, 0x60, 0x03, 0x7f, 0x7f, 0x7f, 0x01, 0x7f});
    AppendWasmSection(&m1_main, 3, {0x01, 0x00});
    AppendWasmSection(&m1_main, 7,
                      {0x01, 0x06, 'f', '_', 'm', 'a', 'i', 'n', 0x00, 0x00});
    AppendWasmSection(&m1_main, 10, {0x01, 0x04, 0x00, 0x20, 0x00, 0x0b});
    std::string m1_src = FormatWasmBytesProgram(m1_main, "b0", ", ");

    auto gen_seeded_m2 = [&](uint64_t rseed, double retries,
                             std::shared_ptr<const wasm::ModuleAnalysis>* a_m1,
                             std::shared_ptr<const wasm::ModuleAnalysis>* a_m2,
                             bool* all_standalone, bool* canon_match) -> bool {
      std::string err;
      if (!ApplyTunables(
              {{"generators.WasmModule.seed_imports_from_exports_chance", 1.0},
               {"generators.V8WasmModule.init_expr_chance", 0.0},
               {"generators.V8WasmModule.deopt_chance", 0.0},
               {"generators.V8WasmModule.revec_chance", 0.0},
               {"generators.V8WasmModule.mvp_weight", 0.0},
               {"generators.V8WasmModule.simd_weight", 0.0},
               {"generators.V8WasmModule.wasmgc_weight", 1.0},
               {"generators.V8WasmModule.all_weight", 0.0},
               {"generators.V8WasmModule.max_imports", 1.0},
               {"generators.V8WasmModule.max_seeded_type_retries", retries}},
              &err)) {
        return false;
      }
      fast::ParseError perr;
      auto tree =
          fast::Parser::ParseScript(m1_src, fast::ParseOptions{}, &perr);
      if (tree == nullptr) {
        return false;
      }
      Random lrng(rseed);
      Builder b(tree.get(), &lrng, &env);
      const auto slots = b.InsertionSlots();
      if (slots.empty()) {
        return false;
      }
      GenContext ctx = MakeGenContext(b, slots.back(), *generators, env);
      std::vector<fast::Statement*> stmts;
      if (!gen->Generate(ctx, &stmts) || stmts.empty()) {
        return false;
      }
      b.InsertAll(slots.back(), stmts);
      auto lits = CollectWasmBytes(tree->root());
      if (lits.size() < 2) {
        return false;
      }
      *a_m1 = wasm::AnalyzeModule(m1_main);
      *a_m2 = wasm::AnalyzeModule(lits.back());
      if (*a_m1 == nullptr || *a_m2 == nullptr ||
          (*a_m1)->epoch() != (*a_m2)->epoch()) {
        return false;
      }
      const uint32_t m1_cid = (*a_m1)->types[0].canonical_id;
      bool saw_runtime = false;
      *all_standalone = true;
      *canon_match = false;
      for (const wasm::ImportInfo& imp : (*a_m2)->imports) {
        if (imp.kind != wasm::ImportExportKind::kFunction ||
            imp.builtin_kind != wasm::BuiltinImportKind::kNone) {
          continue;
        }
        saw_runtime = true;
        const uint32_t sig_idx = (*a_m2)->function_sig_indices[imp.index];
        if (!(*a_m2)->IsStandaloneFinalFuncType(sig_idx)) {
          *all_standalone = false;
        }
        if (sig_idx < (*a_m2)->types.size() &&
            (*a_m2)->types[sig_idx].canonical_id == m1_cid) {
          *canon_match = true;
        }
      }
      return saw_runtime;
    };

    bool found_multi_rec_seed = false;
    bool retry_fixed_ok = false;
    uint64_t bad_seed = 0;
    for (uint64_t s = 1; s <= 40; ++s) {
      std::shared_ptr<const wasm::ModuleAnalysis> a1;
      std::shared_ptr<const wasm::ModuleAnalysis> a2;
      bool standalone0 = false;
      bool match0 = false;
      if (!gen_seeded_m2(s, 0.0, &a1, &a2, &standalone0, &match0)) {
        continue;
      }
      if (!standalone0) {
        found_multi_rec_seed = true;
        bad_seed = s;
        bool standalone4 = false;
        bool match4 = false;
        if (gen_seeded_m2(s, 4.0, &a1, &a2, &standalone4, &match4) &&
            standalone4 && match4) {
          retry_fixed_ok = true;
          break;
        }
      }
    }
    checker->Check(
        "V8WasmModule: seeded GC rec-group retry restores standalone import "
        "type",
        def_retry == 4.0 && found_multi_rec_seed && retry_fixed_ok,
        StringPrintf("def=%.1f found_bad=%d seed=%llu fixed=%d", def_retry,
                     found_multi_rec_seed ? 1 : 0,
                     static_cast<unsigned long long>(bad_seed),
                     retry_fixed_ok ? 1 : 0));
  }

  reg.Reset();
}

void RunV8WasmGenExecutionChecks(Checker* checker, ScriptRunner* runner) {
  if (runner == nullptr || !wasm::HasV8RandomModuleGenerator()) {
    return;
  }
  const Environment& env = Environment::Default();
  std::unique_ptr<GeneratorSet> generators = GeneratorSet::CreateDefault();
  std::unique_ptr<MutatorSet> mutators = MutatorSet::CreateDefault();
  Generator* gen =
      generators != nullptr ? generators->Find("V8WasmModule") : nullptr;
  Mutator* drive =
      mutators != nullptr ? mutators->Find("WasmJsDrive") : nullptr;
  if (!checker->Check("V8WasmModule d8: generator and WasmJsDrive available",
                      gen != nullptr && drive != nullptr)) {
    return;
  }

  ScopedTunableRestore restore;
  bool cross_exec_ok = false;
  std::string cross_msg;
  const bool weights_ok =
      restore.Set("generators.WasmModule.seed_imports_from_exports_chance",
                  1.0) &&
      restore.Set("generators.V8WasmModule.init_expr_chance", 0.0) &&
      restore.Set("generators.V8WasmModule.deopt_chance", 0.0) &&
      restore.Set("generators.V8WasmModule.revec_chance", 0.0) &&
      restore.Set("generators.V8WasmModule.import_chance", 1.0) &&
      restore.Set("generators.V8WasmModule.mvp_weight", 0.0) &&
      restore.Set("generators.V8WasmModule.simd_weight", 0.0) &&
      restore.Set("generators.V8WasmModule.wasmgc_weight", 1.0) &&
      restore.Set("generators.V8WasmModule.all_weight", 0.0) &&
      restore.Set("generators.V8WasmModule.max_imports", 1.0) &&
      restore.Set("mutators.WasmJsDrive.opt_caller_weight", 0.0) &&
      restore.Set("mutators.WasmJsDrive.tier_drive_weight", 0.0) &&
      restore.Set("mutators.WasmJsDrive.multi_instance_weight", 0.0) &&
      restore.Set("mutators.WasmJsDrive.compile_paths_weight", 0.0) &&
      restore.Set("mutators.WasmJsDrive.jspi_weight", 0.0) &&
      restore.Set("mutators.WasmJsDrive.worker_threads_weight", 0.0) &&
      restore.Set("mutators.WasmJsDrive.memory_lifecycle_weight", 0.0) &&
      restore.Set("mutators.WasmJsDrive.module_lifecycle_weight", 0.0) &&
      restore.Set("mutators.WasmJsDrive.exceptions_stacks_weight", 0.0) &&
      restore.Set("mutators.WasmJsDrive.debugger_profiler_weight", 0.0) &&
      restore.Set("mutators.WasmJsDrive.js_inline_weight", 0.0) &&
      restore.Set("mutators.WasmJsDrive.cross_link_weight", 1.0) &&
      restore.Set("mutators.WasmJsDrive.cross_link_wasm_to_wasm_chance", 1.0) &&
      restore.Set("mutators.WasmJsDrive.cross_link_js_func_chance", 0.0) &&
      restore.Set("mutators.WasmJsDrive.cross_link_callable_shape_chance",
                  0.0) &&
      restore.Set("mutators.WasmJsDrive.evil_import_chance", 0.0);
  if (weights_ok) {
    std::vector<uint8_t> m1 = BuildWasmModuleHeader();
    AppendWasmSection(&m1, 1, {0x01, 0x60, 0x03, 0x7f, 0x7f, 0x7f, 0x01, 0x7f});
    AppendWasmSection(&m1, 3, {0x01, 0x00});
    AppendWasmSection(&m1, 7,
                      {0x01, 0x06, 'f', '_', 'm', 'a', 'i', 'n', 0x00, 0x00});
    AppendWasmSection(&m1, 10,
                      {0x01, 0x08, 0x00, 0x20, 0x00, 0x20, 0x01, 0x6a, 0x0b});
    const std::string m1_src = FormatWasmBytesProgram(m1, "b0", ", ");
    std::shared_ptr<Program> p1 = ParseSelftestProgram(m1_src, &cross_msg);
    if (p1 != nullptr) {
      drive->SetNatives(false);
      for (uint64_t gs = 1; gs <= 20 && !cross_exec_ok; ++gs) {
        auto tree = p1->CopyTree();
        Random lrng(gs);
        Builder b(tree.get(), &lrng, &env);
        const auto slots = b.InsertionSlots();
        if (slots.empty()) {
          continue;
        }
        GenContext ctx = MakeGenContext(b, slots.back(), *generators, env);
        ctx.natives = false;
        std::vector<fast::Statement*> stmts;
        if (!gen->Generate(ctx, &stmts) || stmts.empty()) {
          continue;
        }
        b.InsertAll(slots.back(), stmts);
        const std::string mid_src = fast::Print(tree->root());
        std::shared_ptr<Program> p2 = ParseSelftestProgram(mid_src, &cross_msg);
        if (p2 == nullptr) {
          continue;
        }
        for (uint64_t ds = 1; ds <= 16 && !cross_exec_ok; ++ds) {
          Random drng(ds);
          std::string detail;
          auto driven = ApplyMutation(*drive, *p2, nullptr, drng, env,
                                      *generators, 1, &detail);
          if (driven == nullptr ||
              detail.find("WasmJsDrive cross-link") == std::string::npos ||
              detail.find("0 provider(s)") != std::string::npos) {
            continue;
          }
          const std::string full_src = fast::Print(driven->root());
          ScriptRunner::Result res;
          if (runner->Run(full_src, &res, &cross_msg)) {
            cross_exec_ok = res.execution.succeeded() &&
                            full_src.find("wlk") != std::string::npos;
            cross_msg = StringPrintf("gs=%llu ds=%llu outcome=%s detail=%s",
                                     static_cast<unsigned long long>(gs),
                                     static_cast<unsigned long long>(ds),
                                     OutcomeName(res.execution.outcome),
                                     detail.c_str());
            break;
          }
        }
      }
      drive->SetNatives(true);
    }
  }
  checker->Check(
      "V8WasmModule d8: seeded WasmGC import and cross-link run cleanly",
      cross_exec_ok, cross_msg);
}

}  // namespace redline
