// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/commands/selftest_modules.h"

#include <unistd.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <vector>

#include "experimental/redline/base/file_util.h"
#include "experimental/redline/base/log.h"
#include "experimental/redline/base/v8_runtime.h"
#include "experimental/redline/core/ast_builder.h"
#include "experimental/redline/core/builder.h"
#include "experimental/redline/core/environment.h"
#include "experimental/redline/core/known_keys.h"
#include "experimental/redline/core/program.h"
#include "experimental/redline/core/random.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/engine/flag_minimizer.h"
#include "experimental/redline/engine/importer.h"
#include "experimental/redline/engine/prelude.h"
#include "experimental/redline/engine/salvage.h"
#include "experimental/redline/exec/runner.h"
#include "experimental/redline/exec/target_options.h"
#include "experimental/redline/fast/ast.h"
#include "experimental/redline/fast/parser.h"
#include "experimental/redline/fast/printer.h"
#include "experimental/redline/fast/requirements.h"
#include "experimental/redline/fast/scope.h"
#include "experimental/redline/generators/codegen.h"
#include "experimental/redline/generators/generator.h"
#include "experimental/redline/minimizer/minimizer.h"
#include "experimental/redline/mutators/explore.h"
#include "experimental/redline/mutators/mutator.h"
#include "experimental/redline/mutators/probing.h"

namespace redline {

namespace {

std::string MakeTempDir() {
  char tmpl[] = "/tmp/redline-selftest-modules.XXXXXX";
  char* dir = mkdtemp(tmpl);
  return dir == nullptr ? "" : std::string(dir);
}

void RemoveFileQuiet(const std::string& path) { std::remove(path.c_str()); }

}  // namespace

void RunModulesOfflineChecks(Checker* checker) {
  SyntaxChecker syntax;
  std::string msg;

  // 1. Parser / printer roundtrip for module syntax & --bundle parts.
  const std::string bundle_src =
      "// JS_BUNDLE_SCRIPT\n"
      "var from_script = 1;\n"
      "// JS_BUNDLE_MODULE:data.json\n"
      "{\"ok\":true,\"n\":7}\n"
      "// JS_BUNDLE_MODULE:dep.mjs\n"
      "import defer * as self_ns from './entry.mjs';\n"
      "import data from './data.json' with { type: 'json' };\n"
      "export let count = data.n;\n"
      "export function inc() { return ++count; }\n"
      "export default function () { return import.meta.url; }\n"
      "// JS_BUNDLE_MODULE_ENTRYPOINT:entry.mjs\n"
      "import defFn, { count, inc as step } from './dep.mjs';\n"
      "import * as dep_ns from './dep.mjs';\n"
      "export * as reexported from './dep.mjs';\n"
      "export { count as exposed };\n"
      "export default (function () { return step(); })();\n"
      "await Promise.resolve(defFn());\n"
      "const dyn = await import.defer('./dep.mjs');\n"
      "if (dyn.count !== 8) throw new Error('bad count');\n";

  fast::ParseError parse_err;
  std::unique_ptr<fast::Tree> parsed =
      fast::Parser::ParseBundle(bundle_src, fast::ParseOptions(), &parse_err);
  std::string printed =
      parsed != nullptr ? fast::Print(parsed->root()) : std::string();
  std::unique_ptr<fast::Tree> reparsed =
      !printed.empty()
          ? fast::Parser::ParseBundle(printed, fast::ParseOptions(), &parse_err)
          : nullptr;
  const bool rt_ok = parsed != nullptr && reparsed != nullptr &&
                     syntax.Accepts(printed, &msg) &&
                     parsed->root()->modules.size() == 4 &&
                     reparsed->root()->modules.size() == 4;
  checker->Check("modules: parser/printer/syntax-check bundle roundtrip", rt_ok,
                 rt_ok ? "" : (parse_err.message + " / " + msg));

  // Source-phase import syntax check (parsed + printed cleanly).
  const std::string src_phase =
      "// JS_BUNDLE_MODULE_ENTRYPOINT:sp.mjs\n"
      "import source wmod from './w.wasm';\n"
      "const dyn_src = import.source('./w.wasm');\n"
      "export { wmod, dyn_src };\n";
  std::unique_ptr<fast::Tree> sp_tree =
      fast::Parser::ParseBundle(src_phase, fast::ParseOptions(), &parse_err);
  std::string sp_printed =
      sp_tree != nullptr ? fast::Print(sp_tree->root()) : std::string();
  std::unique_ptr<fast::Tree> sp_reparsed =
      !sp_printed.empty() ? fast::Parser::ParseBundle(
                                sp_printed, fast::ParseOptions(), &parse_err)
                          : nullptr;
  checker->Check(
      "modules: import.source / import source roundtrip",
      sp_tree != nullptr && sp_reparsed != nullptr &&
          sp_printed.find("import source wmod") != std::string::npos &&
          sp_printed.find("import.source(") != std::string::npos,
      parse_err.message);

  // 2. Scope isolation, BindingKind::kImport, and Requirements / Builder.
  bool scope_ok = false;
  bool ctx_ok = false;
  if (parsed != nullptr) {
    Random rng(1);
    Builder builder(parsed.get(), &rng);
    fast::ScopeAnalysis& scopes = builder.scopes();
    fast::BundleModule* dep_mod = parsed->root()->modules[2];
    fast::BundleModule* entry_mod = parsed->root()->modules[3];
    fast::Scope* dep_scope = scopes.ScopeOf(dep_mod);
    fast::Scope* entry_scope = scopes.ScopeOf(entry_mod);
    fast::Binding* count_imp =
        entry_scope != nullptr ? entry_scope->Lookup("count") : nullptr;
    scope_ok = dep_scope != nullptr && entry_scope != nullptr &&
               dep_scope->kind == fast::ScopeKind::kModule &&
               entry_scope->kind == fast::ScopeKind::kModule &&
               dep_scope->parent == nullptr && entry_scope->parent == nullptr &&
               count_imp != nullptr &&
               count_imp->kind == fast::BindingKind::kImport &&
               count_imp->is_constant() && !count_imp->safe_to_rename();

    fast::Statement* first_import = entry_mod->body[0];
    fast::Statement* tla_stmt = entry_mod->body[5];
    fast::Requirements imp_req = fast::AnalyzeRequirements(first_import);
    fast::Requirements dep_req = fast::AnalyzeRequirements(dep_mod);
    Builder::Slot mod_slot{&entry_mod->body, entry_mod->body.size(), entry_mod};
    Builder::Context mod_ctx = builder.ContextAtSlot(mod_slot);
    Builder::Context stmt_ctx = builder.ContextAt(first_import);
    fast::Requirements tla_req = fast::AnalyzeRequirements(tla_stmt);
    ctx_ok = imp_req.needs_module_top_level && dep_req.needs_module &&
             mod_ctx.in_module && mod_ctx.in_module_top_level &&
             mod_ctx.in_async && stmt_ctx.in_module_top_level &&
             tla_req.needs_async;
  }
  checker->Check("modules: isolated scopes and kImport binding invariants",
                 scope_ok, "");
  checker->Check("modules: Requirements and Builder::Context", ctx_ok, "");

  // 3. Recursive .mjs bundling (with cyclic import and JSON asset).
  const std::string tmp_dir = MakeTempDir();
  bool imp_ok = false;
  if (!tmp_dir.empty()) {
    const std::string entry_path = tmp_dir + "/entry.mjs";
    const std::string dep_path = tmp_dir + "/dep.mjs";
    const std::string json_path = tmp_dir + "/cfg.json";
    std::string err;
    bool wrote =
        WriteStringToFile(
            entry_path,
            "// Flags: --js-staging\n"
            "import defer * as ns from './dep.mjs';\n"
            "import cfg from './cfg.json' with { type: 'json' };\n"
            "export const root_v = cfg.x + ns.d_val;\n",
            &err) &&
        WriteStringToFile(dep_path,
                          "import { root_v } from './entry.mjs';\n"
                          "export const d_val = 2;\n"
                          "export function readRoot() { return root_v; }\n",
                          &err) &&
        WriteStringToFile(json_path, "{\"x\":3}\n", &err);
    std::string entry_src;
    ImportInfo info;
    ImportOptions opts;
    opts.allow_modules = false;
    bool rejected_without_flag =
        wrote && ReadFileToString(entry_path, &entry_src, &err) &&
        ImportSource(entry_src, entry_path, opts, &info, &err) == nullptr;

    opts.allow_modules = true;
    info = ImportInfo();
    std::unique_ptr<fast::Tree> imp_tree =
        wrote ? ImportSource(entry_src, entry_path, opts, &info, &err)
              : nullptr;
    imp_ok = rejected_without_flag && imp_tree != nullptr &&
             imp_tree->root()->is_bundle() &&
             imp_tree->root()->modules.size() == 3 && info.flags.size() == 1 &&
             info.flags[0] == "--js-staging";
    RemoveFileQuiet(entry_path);
    RemoveFileQuiet(dep_path);
    RemoveFileQuiet(json_path);
    rmdir(tmp_dir.c_str());
  }
  checker->Check("modules: recursive cyclic .mjs bundler in ImportSource",
                 imp_ok, "");

  // 4. Prelude, ScriptTree, Salvage, Minimizer, KeepReproFlag.
  const std::string with_prelude = PrependPrelude("var p = 1;", bundle_src);
  bool prelude_ok =
      with_prelude.starts_with("// JS_BUNDLE_SCRIPT\nvar p = 1;\n");
  std::string err;
  std::unique_ptr<ScriptTree> stree =
      ScriptTree::Parse("var p = 1;", bundle_src, &err);
  prelude_ok = prelude_ok && stree != nullptr &&
               stree->prelude_statements() == 1 &&
               stree->PreludeStatementsNow() == 1 &&
               KeepReproFlag("--bundle", false, true) &&
               !KeepReproFlag("--bundle", false, false);
  if (stree != nullptr) {
    Minimizer minimizer;
    MinimizationOracle accept_entry = [](const std::string& cand) {
      return cand.find("JS_BUNDLE_MODULE_ENTRYPOINT") != std::string::npos &&
             cand.find("from_script") != std::string::npos;
    };
    MinimizationResult mres =
        minimizer.Minimize(stree->tree(), accept_entry, &syntax);
    (void)mres;
    prelude_ok = prelude_ok && !stree->PrintProgram().empty();
  }
  checker->Check(
      "modules: PrependPrelude, ScriptTree, Minimizer, KeepReproFlag",
      prelude_ok, err);

  // 5. Salvage wraps throwing statement without touching imports/exports.
  bool salvage_ok = false;
  if (parsed != nullptr) {
    std::unique_ptr<fast::Tree> clone = parsed->Copy();
    std::string printed_clone = fast::Print(clone->root());
    int throw_line = 0;
    size_t pos = printed_clone.find("throw new Error");
    if (pos != std::string::npos) {
      throw_line = 1;
      for (size_t k = 0; k < pos; k++) {
        if (printed_clone[k] == '\n') {
          throw_line++;
        }
      }
    }
    ExceptionLines lines;
    lines.innermost = throw_line;
    lines.outermost = throw_line;
    if (SalvageException(clone.get(), lines, /*prefer_top_level=*/true)) {
      std::string salvaged = fast::Print(clone->root());
      salvage_ok = syntax.Accepts(salvaged, &msg) &&
                   salvaged.find("import defFn") != std::string::npos;
    }
  }
  checker->Check("modules: SalvageException preserves imports/exports",
                 salvage_ok, "");

  // 6. DynamicImport generator + ModuleGraph mutator 100% syntax validity.
  std::unique_ptr<GeneratorSet> generators = GeneratorSet::CreateDefault();
  std::unique_ptr<MutatorSet> mutators = MutatorSet::CreateDefault();
  Generator* dyn_gen = generators->Find("DynamicImport");
  Mutator* mg_mut = mutators->Find("ModuleGraph");
  const Environment& env = Environment::Default();
  std::shared_ptr<Program> script_prog = Program::Parse(
      "let a = 1; function f(x) { return x + a; }\n", {}, nullptr);
  std::shared_ptr<Program> bundle_prog =
      Program::Parse(bundle_src, {}, nullptr);

  int gen_ok = 0;
  constexpr int kGenTrials = 50;
  if (dyn_gen != nullptr && bundle_prog != nullptr) {
    for (int i = 0; i < kGenTrials; i++) {
      std::unique_ptr<fast::Tree> copy = bundle_prog->CopyTree();
      Random rng(1000 + static_cast<uint64_t>(i));
      Builder b(copy.get(), &rng, &env);
      Builder::Slot slot = b.RandomInsertionSlot();
      GenContext ctx = MakeGenContext(b, slot, *generators, env);
      std::vector<fast::Statement*> stmt_out;
      ctx.out = &stmt_out;
      if (dyn_gen->Generate(ctx, &stmt_out) && !stmt_out.empty()) {
        b.InsertAll(slot, stmt_out);
        if (syntax.Accepts(fast::Print(copy->root()), &msg)) {
          gen_ok++;
        }
      }
    }
  }
  checker->Check(
      "modules: DynamicImport 50/50 valid on bundles", gen_ok == kGenTrials,
      StringPrintf("%d/%d valid (%s)", gen_ok, kGenTrials, msg.c_str()));

  int mut_ok = 0;
  constexpr int kMutTrials = 50;
  if (mg_mut != nullptr && script_prog != nullptr && bundle_prog != nullptr) {
    std::shared_ptr<Program> current = script_prog;
    for (int i = 0; i < kMutTrials; i++) {
      Random rng(2000 + static_cast<uint64_t>(i));
      std::string detail;
      std::unique_ptr<fast::Tree> mutated = ApplyMutation(
          *mg_mut, *current, bundle_prog, rng, env, *generators, 1, &detail);
      if (mutated != nullptr) {
        std::string out_src = fast::Print(mutated->root());
        if (syntax.Accepts(out_src, &msg)) {
          mut_ok++;
          current = Program::FromTree(std::move(mutated), {});
        }
      }
    }
  }
  checker->Check(
      "modules: ModuleGraph 50/50 chained script+bundle validity",
      mut_ok == kMutTrials,
      StringPrintf("%d/%d valid (%s)", mut_ok, kMutTrials, msg.c_str()));

  // Cross-module export keys, import types, and Explore/Probing sites.
  {
    const std::string ns_bundle =
        "// JS_BUNDLE_SCRIPT\n"
        "var s_root = 1;\n"
        "// JS_BUNDLE_MODULE:data.json\n"
        "{\"flag\":true,\"items\":[1,2],\"meta\":{\"nested\":1}}\n"
        "// JS_BUNDLE_MODULE:lib.mjs\n"
        "export function lib_fn(a, b) { return a + b; }\n"
        "export class Box { method(x) { return x; } }\n"
        "export default function def_fn(x) { return x; }\n"
        "// JS_BUNDLE_MODULE:mid.mjs\n"
        "export * from './lib.mjs';\n"
        "export * as sub from './lib.mjs';\n"
        "export { lib_fn as renamed_fn } from './lib.mjs';\n"
        "export default { alpha: 1 };\n"
        "// JS_BUNDLE_MODULE:cyc_a.mjs\n"
        "export * from './cyc_b.mjs';\n"
        "export function ca() { return 1; }\n"
        "// JS_BUNDLE_MODULE:cyc_b.mjs\n"
        "export * from './cyc_a.mjs';\n"
        "export function cb(x) { return x; }\n"
        "// JS_BUNDLE_MODULE_ENTRYPOINT:main.mjs\n"
        "import * as ns from './mid.mjs';\n"
        "import defer * as dns from './lib.mjs';\n"
        "import def_obj, { renamed_fn, Box } from './mid.mjs';\n"
        "import * as cyc from './cyc_a.mjs';\n"
        "import json_data from './data.json' with { type: 'json' };\n"
        "const dyn = await import('./lib.mjs');\n"
        "const dyn_caught = await import('./lib.mjs').catch(() => ({}));\n"
        "export const exp_val = ns.lib_fn(1, 2);\n"
        "export function exp_fn(x) { return x; }\n"
        "renamed_fn(1, 2);\n"
        "new Box();\n"
        "print(dns, cyc, dyn, dyn_caught, def_obj, json_data, exp_val, "
        "exp_fn);\n";
    fast::ParseError ns_err;
    std::unique_ptr<fast::Tree> ns_tree =
        fast::Parser::ParseBundle(ns_bundle, fast::ParseOptions(), &ns_err);
    bool info_ok = ns_tree != nullptr;
    bool explore_sites_ok = false;
    bool explore_flags_ok = false;
    bool probing_skips_ns = false;
    std::string detail;
    Random ns_rng(1);
    if (info_ok) {
      Builder b(ns_tree.get(), &ns_rng, &env);
      auto has_key = [](const BindingInfo* info, std::string_view name,
                        JsType type, int arity, bool on_instance = false) {
        if (info == nullptr) return false;
        for (const KnownKey& k : info->keys) {
          if (k.name == name && k.on_instance == on_instance &&
              k.type == type && (arity < -1 || k.arity == arity)) {
            return true;
          }
        }
        return false;
      };
      const BindingInfo* ns_info = b.InfoOf("ns");
      const BindingInfo* dns_info = b.InfoOf("dns");
      const BindingInfo* dyn_info = b.InfoOf("dyn");
      const BindingInfo* dyn_caught_info = b.InfoOf("dyn_caught");
      const BindingInfo* cyc_info = b.InfoOf("cyc");
      const BindingInfo* json_info = b.InfoOf("json_data");
      const BindingInfo* def_obj_info = b.InfoOf("def_obj");
      const BindingInfo* renamed_info = b.InfoOf("renamed_fn");
      const BindingInfo* box_info = b.InfoOf("Box");

      const fast::Binding* renamed_binding = nullptr;
      const fast::Binding* box_binding = nullptr;
      const fast::Binding* dyn_binding = nullptr;
      const fast::Binding* dyn_caught_binding = nullptr;
      const fast::Binding* json_binding = nullptr;
      const fast::Binding* def_obj_binding = nullptr;
      for (const fast::Binding* binding : b.scopes().bindings()) {
        if (binding->name == "renamed_fn") renamed_binding = binding;
        if (binding->name == "Box") box_binding = binding;
        if (binding->name == "dyn") dyn_binding = binding;
        if (binding->name == "dyn_caught") dyn_caught_binding = binding;
        if (binding->name == "json_data") json_binding = binding;
        if (binding->name == "def_obj") def_obj_binding = binding;
      }

      info_ok = has_key(ns_info, "lib_fn", JsType::kFunction, 2) &&
                has_key(ns_info, "Box", JsType::kClass, -2) &&
                has_key(ns_info, "sub", JsType::kObject, -1) &&
                has_key(ns_info, "renamed_fn", JsType::kFunction, 2) &&
                has_key(ns_info, "default", JsType::kObject, -1) &&
                has_key(dns_info, "lib_fn", JsType::kFunction, 2) &&
                has_key(dns_info, "default", JsType::kFunction, 1) &&
                has_key(dyn_info, "lib_fn", JsType::kFunction, 2) &&
                has_key(dyn_caught_info, "lib_fn", JsType::kFunction, 2) &&
                has_key(cyc_info, "ca", JsType::kFunction, 0) &&
                has_key(cyc_info, "cb", JsType::kFunction, 1) &&
                has_key(json_info, "flag", JsType::kBoolean, -1) &&
                has_key(json_info, "items", JsType::kArray, -1) &&
                has_key(json_info, "meta", JsType::kObject, -1) &&
                has_key(def_obj_info, "alpha", JsType::kNumber, -1) &&
                has_key(box_info, "method", JsType::kFunction, 1,
                        /*on_instance=*/true) &&
                renamed_info != nullptr &&
                renamed_info->parameters.size() == 2 &&
                b.GuessType(renamed_binding) == JsType::kFunction &&
                b.GuessType(box_binding) == JsType::kClass &&
                b.GuessType(dyn_binding) == JsType::kObject &&
                b.GuessType(dyn_caught_binding) == JsType::kObject &&
                b.GuessType(json_binding) == JsType::kObject &&
                b.GuessType(def_obj_binding) == JsType::kObject;
      if (!info_ok) {
        detail = StringPrintf(
            "ns=%zu dns=%zu dyn=%zu cyc=%zu json=%zu def=%zu box=%zu",
            ns_info != nullptr ? ns_info->keys.size() : 0,
            dns_info != nullptr ? dns_info->keys.size() : 0,
            dyn_info != nullptr ? dyn_info->keys.size() : 0,
            cyc_info != nullptr ? cyc_info->keys.size() : 0,
            json_info != nullptr ? json_info->keys.size() : 0,
            def_obj_info != nullptr ? def_obj_info->keys.size() : 0,
            box_info != nullptr ? box_info->keys.size() : 0);
      }

      std::vector<RuntimeAssistedMutator::DefinitionSite> sites =
          RuntimeAssistedMutator::DefinitionSites(b);
      bool saw_ns = false;
      bool saw_renamed = false;
      bool saw_exp_val = false;
      bool saw_exp_fn = false;
      for (const auto& site : sites) {
        if (site.variable.name == "ns") saw_ns = true;
        if (site.variable.name == "renamed_fn") saw_renamed = true;
        if (site.variable.name == "exp_val") saw_exp_val = true;
        if (site.variable.name == "exp_fn") saw_exp_fn = true;
      }
      explore_sites_ok = saw_ns && saw_renamed && saw_exp_val && saw_exp_fn;
    }

    // `Explore` instruments static namespaces with strict flag bit 4 while
    // skipping `import defer` namespaces at their import site by default.
    // `Probing` skips all module namespaces because `Object.setPrototypeOf`
    // throws on them.
    const std::string ns_only_bundle =
        "// JS_BUNDLE_MODULE:empty.mjs\n"
        "export {};\n"
        "// JS_BUNDLE_MODULE_ENTRYPOINT:main.mjs\n"
        "import * as ns from './empty.mjs';\n"
        "import defer * as dns from './empty.mjs';\n"
        "print(ns, dns);\n";
    bool defer_explore_skipped = true;
    std::unique_ptr<fast::Tree> probe_tree = fast::Parser::ParseBundle(
        ns_only_bundle, fast::ParseOptions(), &ns_err);
    if (probe_tree != nullptr) {
      ExploreMutator explore;
      for (int seed = 1; seed <= 12; ++seed) {
        std::unique_ptr<fast::Tree> explore_tree = fast::Parser::ParseBundle(
            ns_only_bundle, fast::ParseOptions(), &ns_err);
        if (explore_tree == nullptr) {
          break;
        }
        Random erng(static_cast<uint64_t>(seed));
        Builder eb(explore_tree.get(), &erng, &env);
        MutationContext ectx;
        ectx.env = &env;
        ectx.generators = generators.get();
        if (explore.Mutate(eb, ectx)) {
          for (const ExploreProbe& probe : ectx.probes) {
            if (probe.variable == "dns") {
              defer_explore_skipped = false;
            }
          }
          const std::string out = fast::Print(explore_tree->root());
          std::string parse_check;
          if (syntax.Accepts(out, &parse_check) &&
              (out.find("], 4, ") != std::string::npos ||
               out.find("], 5, ") != std::string::npos)) {
            explore_flags_ok = true;
          }
        }
      }

      ProbingMutator probing;
      Builder pb(probe_tree.get(), &ns_rng, &env);
      MutationContext pctx;
      pctx.env = &env;
      pctx.generators = generators.get();
      probing_skips_ns = !probing.Mutate(pb, pctx) && pctx.probes.empty();
    }

    checker->Check("modules: cross-module KnownKey and JsType inference",
                   info_ok, detail);
    checker->Check(
        "modules: Explore instruments static namespaces, skips defer "
        "namespaces, and Probing skips namespaces",
        explore_sites_ok && explore_flags_ok && defer_explore_skipped &&
            probing_skips_ns,
        StringPrintf("sites=%d flags=%d defer_skip=%d probing_skip=%d",
                     explore_sites_ok, explore_flags_ok, defer_explore_skipped,
                     probing_skips_ns));
  }

  // `TypedReceiver` and `PropertyLoad` target module namespaces only,
  // `MethodCall` keeps a small fallback tail, and mutating generators keep
  // a try-guarded tail on strict-mode namespaces.
  {
    const std::string call_bundle =
        "// JS_BUNDLE_MODULE:fn.mjs\n"
        "export let val = 1;\n"
        "export function fn(x) { return x; }\n"
        "// JS_BUNDLE_MODULE_ENTRYPOINT:entry.mjs\n"
        "import * as ns from './fn.mjs';\n"
        "print(ns.fn(ns.val));\n";
    std::shared_ptr<Program> call_prog =
        Program::Parse(call_bundle, {}, nullptr);
    Generator* method_gen = generators->Find("MethodCall");
    Generator* load_gen = generators->Find("PropertyLoad");
    Generator* store_gen = generators->Find("PropertyStore");
    Generator* del_gen = generators->Find("PropertyDelete");
    Generator* upd_gen = generators->Find("Update");
    Generator* assign_gen = generators->Find("Assignment");
    Generator* elem_gen = generators->Find("ElementStore");
    Generator* def_gen = generators->Find("DefineProperty");
    Generator* shape_gen = generators->Find("ShapeChange");
    Generator* valof_gen = generators->Find("ValueOfOverride");
    Generator* proto_gen = generators->Find("PrototypeSet");
    Generator* freeze_gen = generators->Find("FreezeSeal");
    bool receiver_ok = false;
    bool plain_receiver_excluded = false;
    bool plain_load_untyped = true;
    int fn_calls = 0;
    int ns_fallback_guarded = 0;
    bool ns_fallback_unguarded = false;
    bool load_typed = false;
    int del_skipped = 0;
    int del_guarded = 0;
    bool del_unguarded = false;
    int store_ns_guarded = 0;
    bool store_ns_unguarded = false;
    bool aux_unguarded = false;
    bool valof_scope_ok = true;
    if (call_prog != nullptr && method_gen != nullptr && load_gen != nullptr &&
        store_gen != nullptr && del_gen != nullptr && upd_gen != nullptr &&
        assign_gen != nullptr && elem_gen != nullptr && def_gen != nullptr &&
        shape_gen != nullptr && valof_gen != nullptr && proto_gen != nullptr &&
        freeze_gen != nullptr) {
      std::unique_ptr<fast::Tree> call_tree = call_prog->CopyTree();
      fast::BundleModule* entry = call_tree->root()->modules[1];
      Random gen_rng(7);
      Builder b(call_tree.get(), &gen_rng, &env);
      Builder::Slot slot{&entry->body, entry->body.size(), entry};
      GenContext ctx = MakeGenContext(b, slot, *generators, env);
      CodeGen cg(ctx);
      fast::Identifier* recv = cg.TypedReceiver();
      receiver_ok = recv != nullptr && recv->name == "ns";

      // Plain non-namespace objects stay outside `TypedReceiver` and typed
      // `PropertyLoad` so non-module code generation stays unchanged.
      std::shared_ptr<Program> plain_prog =
          Program::Parse("let obj = { m(x) { return x; } };\n", {}, nullptr);
      if (plain_prog != nullptr) {
        std::unique_ptr<fast::Tree> pt = plain_prog->CopyTree();
        Random prng(3);
        Builder pb(pt.get(), &prng, &env);
        Builder::Slot ps{&pt->root()->body, pt->root()->body.size(),
                         pt->root()};
        GenContext pctx = MakeGenContext(pb, ps, *generators, env);
        CodeGen pcg(pctx);
        plain_receiver_excluded = (pcg.TypedReceiver() == nullptr);
        for (int i = 0; i < 20; ++i) {
          std::unique_ptr<fast::Tree> pt_i = plain_prog->CopyTree();
          Random pr_i(static_cast<uint64_t>(200 + i));
          Builder pbi(pt_i.get(), &pr_i, &env);
          Builder::Slot psi{&pt_i->root()->body, pt_i->root()->body.size(),
                            pt_i->root()};
          GenContext pci = MakeGenContext(pbi, psi, *generators, env);
          std::vector<fast::Statement*> pstmts;
          pci.out = &pstmts;
          if (load_gen->Generate(pci, &pstmts) && !pci.visible.empty() &&
              pci.visible.front().type != JsType::kUnknown) {
            plain_load_untyped = false;
          }
        }
      }

      for (int i = 0; i < 160; ++i) {
        std::unique_ptr<fast::Tree> c = call_prog->CopyTree();
        Random r_i(static_cast<uint64_t>(i + 1));
        Builder bi(c.get(), &r_i, &env);
        fast::BundleModule* e_i = c->root()->modules[1];
        Builder::Slot si{&e_i->body, e_i->body.size(), e_i};
        GenContext ci = MakeGenContext(bi, si, *generators, env);
        std::vector<fast::Statement*> stmts;
        ci.out = &stmts;
        if (method_gen->Generate(ci, &stmts) && !stmts.empty()) {
          std::string gen_str;
          for (fast::Statement* st : stmts) {
            gen_str += fast::Print(st);
          }
          if (gen_str.find("ns.fn(") != std::string::npos ||
              gen_str.find("\"fn\"") != std::string::npos) {
            fn_calls++;
          } else if (gen_str.find("ns.") != std::string::npos ||
                     gen_str.find("ns[") != std::string::npos) {
            if (gen_str.find("try {") != std::string::npos) {
              ns_fallback_guarded++;
            } else {
              ns_fallback_unguarded = true;
            }
          }
        }
      }

      for (int i = 0; i < 20 && !load_typed; ++i) {
        std::unique_ptr<fast::Tree> c = call_prog->CopyTree();
        Random r_i(static_cast<uint64_t>(100 + i));
        Builder bi(c.get(), &r_i, &env);
        fast::BundleModule* e_i = c->root()->modules[1];
        Builder::Slot si{&e_i->body, e_i->body.size(), e_i};
        GenContext ci = MakeGenContext(bi, si, *generators, env);
        std::vector<fast::Statement*> stmts;
        ci.out = &stmts;
        if (load_gen->Generate(ci, &stmts) && !ci.visible.empty() &&
            (ci.visible.front().type == JsType::kFunction ||
             ci.visible.front().type == JsType::kNumber)) {
          load_typed = true;
        }
      }

      for (int i = 0; i < 100; ++i) {
        std::unique_ptr<fast::Tree> c = call_prog->CopyTree();
        Random r_i(static_cast<uint64_t>(300 + i));
        Builder bi(c.get(), &r_i, &env);
        fast::BundleModule* e_i = c->root()->modules[1];
        Builder::Slot si{&e_i->body, e_i->body.size(), e_i};
        GenContext ci = MakeGenContext(bi, si, *generators, env);
        std::vector<fast::Statement*> stmts;
        ci.out = &stmts;
        if (!del_gen->Generate(ci, &stmts)) {
          del_skipped++;
        } else if (!stmts.empty()) {
          if (stmts[0]->Is<fast::TryStatement>()) {
            del_guarded++;
          } else {
            del_unguarded = true;
          }
        }
      }

      for (int i = 0; i < 120; ++i) {
        std::unique_ptr<fast::Tree> c = call_prog->CopyTree();
        Random r_i(static_cast<uint64_t>(500 + i));
        Builder bi(c.get(), &r_i, &env);
        fast::BundleModule* e_i = c->root()->modules[1];
        Builder::Slot si{&e_i->body, e_i->body.size(), e_i};
        GenContext ci = MakeGenContext(bi, si, *generators, env);
        std::vector<fast::Statement*> stmts;
        ci.out = &stmts;
        if (store_gen->Generate(ci, &stmts) && !stmts.empty()) {
          const std::string stmt_str = fast::Print(stmts.back());
          const bool touches_ns = stmt_str.find("ns.") != std::string::npos ||
                                  stmt_str.find("ns[") != std::string::npos;
          if (touches_ns) {
            if (stmts.back()->Is<fast::TryStatement>()) {
              store_ns_guarded++;
            } else {
              store_ns_unguarded = true;
            }
          }
        }
      }

      for (int i = 0; i < 60; ++i) {
        for (Generator* g : {upd_gen, assign_gen, elem_gen, def_gen, shape_gen,
                             valof_gen, proto_gen, freeze_gen}) {
          std::unique_ptr<fast::Tree> c = call_prog->CopyTree();
          Random r_i(static_cast<uint64_t>(800 + i));
          Builder bi(c.get(), &r_i, &env);
          fast::BundleModule* e_i = c->root()->modules[1];
          Builder::Slot si{&e_i->body, e_i->body.size(), e_i};
          GenContext ci = MakeGenContext(bi, si, *generators, env);
          std::vector<fast::Statement*> stmts;
          ci.out = &stmts;
          if (g->Generate(ci, &stmts)) {
            for (fast::Statement* st : stmts) {
              if (st->Is<fast::TryStatement>()) {
                continue;
              }
              const auto* es = st->As<fast::ExpressionStatement>();
              if (es == nullptr) {
                continue;
              }
              if (const auto* assign =
                      es->expression->As<fast::AssignmentExpression>()) {
                const auto* mem = assign->left->As<fast::MemberExpression>();
                const auto* obj = mem != nullptr
                                      ? mem->object->As<fast::Identifier>()
                                      : nullptr;
                if (obj != nullptr && obj->name == "ns") {
                  aux_unguarded = true;
                }
              } else if (const auto* upd =
                             es->expression->As<fast::UpdateExpression>()) {
                const auto* mem = upd->argument->As<fast::MemberExpression>();
                const auto* obj = mem != nullptr
                                      ? mem->object->As<fast::Identifier>()
                                      : nullptr;
                if (obj != nullptr && obj->name == "ns") {
                  aux_unguarded = true;
                }
              } else if (const auto* unary =
                             es->expression->As<fast::UnaryExpression>();
                         unary != nullptr &&
                         unary->op == fast::UnaryOp::kDelete) {
                const auto* mem = unary->argument->As<fast::MemberExpression>();
                const auto* obj = mem != nullptr
                                      ? mem->object->As<fast::Identifier>()
                                      : nullptr;
                if (obj != nullptr && obj->name == "ns") {
                  aux_unguarded = true;
                }
              } else if (const auto* call =
                             es->expression->As<fast::CallExpression>()) {
                const auto* cmem = call->callee->As<fast::MemberExpression>();
                const auto* cprop = cmem != nullptr
                                        ? cmem->property->As<fast::Identifier>()
                                        : nullptr;
                const bool throws_on_ns =
                    cprop != nullptr && (cprop->name == "setPrototypeOf" ||
                                         cprop->name == "defineProperty" ||
                                         cprop->name == "freeze");
                if (throws_on_ns && !call->arguments.empty()) {
                  const auto* arg0 = call->arguments[0]->As<fast::Identifier>();
                  if (arg0 != nullptr && arg0->name == "ns") {
                    aux_unguarded = true;
                  }
                }
              }
            }
          }
        }
      }

      // `ValueOfOverride` in its try-guarded tail never registers a try-scoped
      // binding in outer `ctx.visible`.
      std::string terr;
      const bool tuned = TunableRegistry::Instance().Set(
          "codegen.namespace.mutation_tail_chance", 1.0, &terr);
      valof_scope_ok = tuned;
      for (int i = 0; valof_scope_ok && i < 40; ++i) {
        std::unique_ptr<fast::Tree> c = call_prog->CopyTree();
        Random r_i(static_cast<uint64_t>(1400 + i));
        Builder bi(c.get(), &r_i, &env);
        fast::BundleModule* e_i = c->root()->modules[1];
        Builder::Slot si{&e_i->body, e_i->body.size(), e_i};
        GenContext ci = MakeGenContext(bi, si, *generators, env);
        const size_t before_vis = ci.visible.size();
        std::vector<fast::Statement*> stmts;
        ci.out = &stmts;
        if (valof_gen->Generate(ci, &stmts) && stmts.size() == 1 &&
            stmts[0]->Is<fast::TryStatement>() &&
            ci.visible.size() != before_vis) {
          valof_scope_ok = false;
        }
      }
      TunableRegistry::Instance().Reset();
    }
    const bool calls_ok =
        fn_calls >= 80 && ns_fallback_guarded > 0 && !ns_fallback_unguarded;
    const bool del_ok = del_skipped > 0 && del_guarded > 0 && !del_unguarded;
    const bool store_ok = store_ns_guarded > 0 && !store_ns_unguarded;
    checker->Check(
        "modules: namespace-scoped TypedReceiver/PropertyLoad and guarded "
        "mutation/call tails",
        receiver_ok && plain_receiver_excluded && plain_load_untyped &&
            calls_ok && load_typed && del_ok && store_ok && !aux_unguarded &&
            valof_scope_ok,
        StringPrintf("recv=%d plain_excl=%d plain_load=%d fn=%d fb=%d/%d "
                     "typed=%d del=%d/%d/%d store=%d/%d aux=%d valof=%d",
                     receiver_ok, plain_receiver_excluded, plain_load_untyped,
                     fn_calls, ns_fallback_guarded, ns_fallback_unguarded,
                     load_typed, del_skipped, del_guarded, del_unguarded,
                     store_ns_guarded, store_ns_unguarded, aux_unguarded,
                     valof_scope_ok));
  }

  // Binding-keyed `InfoOf` isolates same-named namespaces across modules.
  {
    const std::string dup_bundle =
        "// JS_BUNDLE_MODULE:a.mjs\n"
        "export function fa(x) { return x; }\n"
        "// JS_BUNDLE_MODULE:b.mjs\n"
        "export function fb(x) { return x + 1; }\n"
        "// JS_BUNDLE_MODULE:c.mjs\n"
        "import * as ns0 from './a.mjs';\n"
        "print(ns0.fa(1));\n"
        "// JS_BUNDLE_MODULE_ENTRYPOINT:main.mjs\n"
        "import * as ns0 from './b.mjs';\n"
        "print(ns0.fb(1));\n";
    fast::ParseError dup_err;
    std::unique_ptr<fast::Tree> dup_tree =
        fast::Parser::ParseBundle(dup_bundle, fast::ParseOptions(), &dup_err);
    bool iso_ok = false;
    std::string iso_detail;
    if (dup_tree != nullptr) {
      Random dup_rng(11);
      Builder db(dup_tree.get(), &dup_rng, &env);
      fast::BundleModule* main_mod = dup_tree->root()->modules[3];
      Builder::Slot slot{&main_mod->body, main_mod->body.size(), main_mod};
      std::vector<Variable> vis = db.VisibleAtSlot(slot);
      const BindingInfo* main_ns_info = nullptr;
      bool main_is_ns = false;
      for (const Variable& v : vis) {
        if (v.name == "ns0") {
          main_ns_info = db.InfoOf(v);
          main_is_ns = v.is_namespace;
          break;
        }
      }
      bool has_fb = false;
      bool has_fa = false;
      if (main_ns_info != nullptr) {
        for (const KnownKey& k : main_ns_info->keys) {
          if (k.name == "fb") has_fb = true;
          if (k.name == "fa") has_fa = true;
        }
      }
      iso_ok = main_is_ns && has_fb && !has_fa;
      iso_detail =
          StringPrintf("is_ns=%d fb=%d fa=%d", main_is_ns, has_fb, has_fa);
    }
    checker->Check("modules: binding-keyed InfoOf isolates duplicate ns0",
                   iso_ok, iso_detail);
  }

  // Export precedence, star ambiguity, renamed diamonds, external `export *
  // as`, `import source`, and `Variable::is_namespace` unification.
  {
    const std::string edge_bundle =
        "// JS_BUNDLE_MODULE:leaf.mjs\n"
        "export function f(x) { return x; }\n"
        "export const g = 1;\n"
        "// JS_BUNDLE_MODULE:left.mjs\n"
        "export { f as h } from './leaf.mjs';\n"
        "// JS_BUNDLE_MODULE:right.mjs\n"
        "export { g as f } from './leaf.mjs';\n"
        "// JS_BUNDLE_MODULE:dia1.mjs\n"
        "export * from './left.mjs';\n"
        "export * from './right.mjs';\n"
        "// JS_BUNDLE_MODULE:dia2.mjs\n"
        "export * from './right.mjs';\n"
        "export * from './left.mjs';\n"
        "// JS_BUNDLE_MODULE:star_a.mjs\n"
        "export const k = 1;\n"
        "export const dup = 1;\n"
        "export const only_a = 1;\n"
        "// JS_BUNDLE_MODULE:star_b.mjs\n"
        "export const dup = 2;\n"
        "export const only_b = 2;\n"
        "// JS_BUNDLE_MODULE:override.mjs\n"
        "export function k(x) { return x; }\n"
        "export * from './star_a.mjs';\n"
        "export * from './star_b.mjs';\n"
        "// JS_BUNDLE_MODULE:ext_reexp.mjs\n"
        "export const local_secret = 7;\n"
        "export * as ext_ns from 'data:text/javascript,export const z = 2;';\n"
        "export * as leaf_ns from './leaf.mjs';\n"
        "// JS_BUNDLE_MODULE:src_mod.mjs\n"
        "export default { hidden: 1 };\n"
        "// JS_BUNDLE_MODULE_ENTRYPOINT:main.mjs\n"
        "import * as ov from './override.mjs';\n"
        "import { dup } from './override.mjs';\n"
        "import { h as h1, f as f1 } from './dia1.mjs';\n"
        "import { h as h2, f as f2 } from './dia2.mjs';\n"
        "import { ext_ns, leaf_ns } from './ext_reexp.mjs';\n"
        "import source src_val from './src_mod.mjs';\n"
        "const dyn_ns = await import('./leaf.mjs');\n"
        "print(ov, dup, h1, f1, h2, f2, ext_ns, leaf_ns, src_val, dyn_ns);\n";
    fast::ParseError edge_err;
    std::unique_ptr<fast::Tree> edge_tree =
        fast::Parser::ParseBundle(edge_bundle, fast::ParseOptions(), &edge_err);
    bool edge_ok = false;
    std::string edge_detail;
    if (edge_tree != nullptr) {
      Random edge_rng(13);
      Builder eb(edge_tree.get(), &edge_rng, &env);
      fast::BundleModule* main_mod = edge_tree->root()->modules.back();
      Builder::Slot slot{&main_mod->body, main_mod->body.size(), main_mod};
      std::vector<Variable> vis = eb.VisibleAtSlot(slot);
      auto find_var = [&](std::string_view n) -> const Variable* {
        for (const Variable& v : vis) {
          if (v.name == n) return &v;
        }
        return nullptr;
      };
      auto has_named = [](const BindingInfo* info, std::string_view name,
                          JsType type) {
        if (info == nullptr) return false;
        for (const KnownKey& k : info->keys) {
          if (k.name == name && k.type == type) return true;
        }
        return false;
      };
      auto any_named = [](const BindingInfo* info, std::string_view name) {
        if (info == nullptr) return false;
        for (const KnownKey& k : info->keys) {
          if (k.name == name) return true;
        }
        return false;
      };
      const Variable* ov = find_var("ov");
      const Variable* dup = find_var("dup");
      const Variable* h1 = find_var("h1");
      const Variable* f1 = find_var("f1");
      const Variable* h2 = find_var("h2");
      const Variable* f2 = find_var("f2");
      const Variable* ext_ns = find_var("ext_ns");
      const Variable* leaf_ns = find_var("leaf_ns");
      const Variable* src_val = find_var("src_val");
      const Variable* dyn_ns = find_var("dyn_ns");

      const BindingInfo* ov_info = ov != nullptr ? eb.InfoOf(*ov) : nullptr;
      const BindingInfo* ext_info =
          ext_ns != nullptr ? eb.InfoOf(*ext_ns) : nullptr;
      const BindingInfo* leaf_info =
          leaf_ns != nullptr ? eb.InfoOf(*leaf_ns) : nullptr;
      const BindingInfo* src_info =
          src_val != nullptr ? eb.InfoOf(*src_val) : nullptr;

      const bool prec_ok = has_named(ov_info, "k", JsType::kFunction) &&
                           has_named(ov_info, "only_a", JsType::kNumber) &&
                           has_named(ov_info, "only_b", JsType::kNumber) &&
                           !any_named(ov_info, "dup") && dup != nullptr &&
                           dup->type == JsType::kUnknown;
      const bool dia_ok = h1 != nullptr && h1->type == JsType::kFunction &&
                          f1 != nullptr && f1->type == JsType::kNumber &&
                          h2 != nullptr && h2->type == JsType::kFunction &&
                          f2 != nullptr && f2->type == JsType::kNumber;
      const bool ext_ok = ext_ns != nullptr && ext_ns->is_namespace &&
                          ext_ns->type == JsType::kObject &&
                          !any_named(ext_info, "local_secret") &&
                          leaf_ns != nullptr && leaf_ns->is_namespace &&
                          has_named(leaf_info, "f", JsType::kFunction);
      const bool src_ok = src_val != nullptr && !src_val->is_namespace &&
                          src_val->type == JsType::kUnknown &&
                          src_info == nullptr;
      const bool dyn_ok = dyn_ns != nullptr && dyn_ns->is_namespace;
      edge_ok = prec_ok && dia_ok && ext_ok && src_ok && dyn_ok;
      edge_detail = StringPrintf("prec=%d dia=%d ext=%d src=%d dyn=%d", prec_ok,
                                 dia_ok, ext_ok, src_ok, dyn_ok);
    } else {
      edge_detail = edge_err.message;
    }
    checker->Check(
        "modules: export precedence, ambiguity, diamonds, and import source",
        edge_ok, edge_detail);
  }

  // Fallback non-namespace object selection skips `arguments` inside class
  // static blocks where `arguments` is a SyntaxError.
  {
    const std::string sb_bundle =
        "// JS_BUNDLE_MODULE:a.mjs\n"
        "export const x = 1;\n"
        "// JS_BUNDLE_MODULE_ENTRYPOINT:main.mjs\n"
        "import * as ns from './a.mjs';\n"
        "function outer() {\n"
        "  class C {\n"
        "    static {\n"
        "      let y = 1;\n"
        "    }\n"
        "  }\n"
        "  return C;\n"
        "}\n"
        "outer();\n";
    std::shared_ptr<Program> sb_prog = Program::Parse(sb_bundle, {}, nullptr);
    Generator* ps_gen = generators->Find("PropertyStore");
    Generator* pd_gen = generators->Find("PropertyDelete");
    Generator* es_gen = generators->Find("ElementStore");
    bool sb_ok = sb_prog != nullptr && ps_gen != nullptr && pd_gen != nullptr &&
                 es_gen != nullptr;
    std::string sb_detail;
    for (int i = 0; sb_ok && i < 60; ++i) {
      for (Generator* g : {ps_gen, pd_gen, es_gen}) {
        std::unique_ptr<fast::Tree> t = sb_prog->CopyTree();
        Random r_i(static_cast<uint64_t>(1000 + i));
        Builder bi(t.get(), &r_i, &env);
        fast::BundleModule* entry = t->root()->modules[1];
        auto* fn = entry->body[1]->Cast<fast::FunctionDeclaration>();
        auto* cls = fn->body->body[0]->Cast<fast::ClassDeclaration>();
        auto* sb = cls->body->members[0]->Cast<fast::StaticBlock>();
        Builder::Slot slot{&sb->body, sb->body.size(), sb};
        GenContext ci = MakeGenContext(bi, slot, *generators, env);
        std::vector<fast::Statement*> stmts;
        ci.out = &stmts;
        if (g->Generate(ci, &stmts) && !stmts.empty()) {
          bi.InsertAll(slot, stmts);
          const std::string sb_printed = fast::Print(t->root());
          std::string perr;
          if (!syntax.Accepts(sb_printed, &perr)) {
            sb_ok = false;
            sb_detail = perr;
            break;
          }
        }
      }
    }
    checker->Check(
        "modules: strict namespace fallback never emits arguments in static "
        "block",
        sb_ok, sb_detail);
  }

  // Indexed module export lookup handles large export/import barrels cleanly.
  {
    std::string big = "// JS_BUNDLE_MODULE:a.mjs\n";
    for (int i = 0; i < 400; ++i) {
      big += StringPrintf("export function f%d() { return %d; }\n", i, i);
    }
    big += "// JS_BUNDLE_MODULE:barrel.mjs\nexport { ";
    for (int i = 0; i < 400; ++i) {
      if (i > 0) big += ", ";
      big += StringPrintf("f%d", i);
    }
    big +=
        " } from './a.mjs';\n"
        "// JS_BUNDLE_MODULE_ENTRYPOINT:main.mjs\n"
        "import * as bns from './barrel.mjs';\n"
        "import { ";
    for (int i = 0; i < 400; ++i) {
      if (i > 0) big += ", ";
      big += StringPrintf("f%d", i);
    }
    big += " } from './barrel.mjs';\nprint(bns.f0(), f399());\n";
    fast::ParseError big_err;
    std::unique_ptr<fast::Tree> big_tree =
        fast::Parser::ParseBundle(big, fast::ParseOptions(), &big_err);
    bool big_ok = false;
    if (big_tree != nullptr) {
      Random big_rng(17);
      Builder bb(big_tree.get(), &big_rng, &env);
      fast::BundleModule* main_mod = big_tree->root()->modules[2];
      Builder::Slot slot{&main_mod->body, main_mod->body.size(), main_mod};
      std::vector<Variable> vis = bb.VisibleAtSlot(slot);
      int fn_count = 0;
      const BindingInfo* bns_info = nullptr;
      for (const Variable& v : vis) {
        if (v.name == "bns") bns_info = bb.InfoOf(v);
        if (v.type == JsType::kFunction) fn_count++;
      }
      big_ok = fn_count == 400 && bns_info != nullptr &&
               bns_info->keys.size() == 400;
    }
    checker->Check("modules: cached ModuleIndex resolves 400-export barrel",
                   big_ok, big_ok ? "" : big_err.message);
  }

  // Stores to a module namespace never erase its exported function keys, and
  // `ResolveBundleModule` rejects absolute and root-escaping paths like d8.
  {
    const std::string store_bundle =
        "// JS_BUNDLE_MODULE:a.mjs\n"
        "export function fn(x) { return x; }\n"
        "// JS_BUNDLE_MODULE_ENTRYPOINT:main.mjs\n"
        "import * as ns from './a.mjs';\n"
        "try { ns.fn = 5; } catch (e) {}\n"
        "print(ns.fn(1));\n";
    fast::ParseError serr;
    std::unique_ptr<fast::Tree> store_tree =
        fast::Parser::ParseBundle(store_bundle, fast::ParseOptions(), &serr);
    bool keep_fn_ok = false;
    bool path_reject_ok = false;
    if (store_tree != nullptr) {
      Random srng(19);
      Builder sb(store_tree.get(), &srng, &env);
      fast::BundleModule* main_mod = store_tree->root()->modules[1];
      Builder::Slot slot{&main_mod->body, main_mod->body.size(), main_mod};
      for (const Variable& v : sb.VisibleAtSlot(slot)) {
        if (v.name == "ns") {
          if (const BindingInfo* info = sb.InfoOf(v)) {
            for (const KnownKey& k : info->keys) {
              if (k.name == "fn" && k.type == JsType::kFunction &&
                  k.arity == 1) {
                keep_fn_ok = true;
              }
            }
          }
        }
      }
      path_reject_ok =
          ResolveBundleModule(sb, main_mod, "./a.mjs") != nullptr &&
          ResolveBundleModule(sb, main_mod, "/a.mjs") == nullptr &&
          ResolveBundleModule(sb, main_mod, "../a.mjs") == nullptr;
    }
    checker->Check(
        "modules: namespace stores keep export arity and paths match d8",
        keep_fn_ok && path_reject_ok,
        StringPrintf("keep_fn=%d path_reject=%d", keep_fn_ok, path_reject_ok));
  }

  // Cyclic all-pairs and deep lattice `export *` graphs, plus multi-level
  // star-then-import re-exports, stay linear without exponential blow-up.
  {
    constexpr int kClique = 16;
    std::string cyc;
    for (int i = 0; i < kClique; ++i) {
      cyc += StringPrintf("// JS_BUNDLE_MODULE:m%d.mjs\n", i);
      for (int j = 0; j < kClique; ++j) {
        if (j != i) {
          cyc += StringPrintf("export * from './m%d.mjs';\n", j);
        }
      }
      for (int e = 0; e < 4; ++e) {
        cyc += StringPrintf("export function f%d_%d(x) { return x + %d; }\n", i,
                            e, e);
      }
    }
    cyc +=
        "// JS_BUNDLE_MODULE_ENTRYPOINT:main.mjs\n"
        "import * as ns from './m0.mjs';\n"
        "print(ns.f0_0(1));\n";
    fast::ParseError cerr;
    std::unique_ptr<fast::Tree> ctree =
        fast::Parser::ParseBundle(cyc, fast::ParseOptions(), &cerr);
    bool clique_ok = false;
    if (ctree != nullptr) {
      Random crng(23);
      Builder cb(ctree.get(), &crng, &env);
      fast::BundleModule* main_mod = ctree->root()->modules.back();
      Builder::Slot slot{&main_mod->body, main_mod->body.size(), main_mod};
      for (const Variable& v : cb.VisibleAtSlot(slot)) {
        if (v.name == "ns") {
          const BindingInfo* info = cb.InfoOf(v);
          clique_ok = info != nullptr && info->keys.size() == kClique * 4;
        }
      }
    }

    constexpr int kLayers = 12;
    constexpr int kWidth = 5;
    std::string lat;
    for (int l = 0; l < kLayers; ++l) {
      for (int w = 0; w < kWidth; ++w) {
        lat += StringPrintf("// JS_BUNDLE_MODULE:l%d_%d.mjs\n", l, w);
        if (l + 1 < kLayers) {
          for (int nw = 0; nw < kWidth; ++nw) {
            lat += StringPrintf("export * from './l%d_%d.mjs';\n", l + 1, nw);
          }
        } else {
          lat += StringPrintf("export const leaf%d = %d;\n", w, w);
        }
      }
    }
    lat +=
        "// JS_BUNDLE_MODULE_ENTRYPOINT:main.mjs\n"
        "import * as lns from './l0_0.mjs';\n"
        "print(lns);\n";
    fast::ParseError lerr;
    std::unique_ptr<fast::Tree> ltree =
        fast::Parser::ParseBundle(lat, fast::ParseOptions(), &lerr);
    bool lattice_ok = false;
    if (ltree != nullptr) {
      Random lrng(29);
      Builder lb(ltree.get(), &lrng, &env);
      fast::BundleModule* main_mod = ltree->root()->modules.back();
      Builder::Slot slot{&main_mod->body, main_mod->body.size(), main_mod};
      for (const Variable& v : lb.VisibleAtSlot(slot)) {
        if (v.name == "lns") {
          (void)lb.InfoOf(v);
          lattice_ok = true;
        }
      }
    }

    constexpr int kFan = 64;
    std::string fan =
        "// JS_BUNDLE_MODULE:leaf.mjs\n"
        "export function target(x) { return x; }\n";
    for (int i = 0; i < kFan; ++i) {
      fan += StringPrintf(
          "// JS_BUNDLE_MODULE:mid%d.mjs\n"
          "import { target } from './leaf.mjs';\n"
          "export { target };\n",
          i);
    }
    fan += "// JS_BUNDLE_MODULE:top.mjs\n";
    for (int i = 0; i < kFan; ++i) {
      fan += StringPrintf("export * from './mid%d.mjs';\n", i);
    }
    fan +=
        "// JS_BUNDLE_MODULE_ENTRYPOINT:main.mjs\n"
        "import * as tns from './top.mjs';\n"
        "print(tns.target(1));\n";
    fast::ParseError ferr;
    std::unique_ptr<fast::Tree> ftree =
        fast::Parser::ParseBundle(fan, fast::ParseOptions(), &ferr);
    bool fan_ok = false;
    if (ftree != nullptr) {
      Random frng(31);
      Builder fb(ftree.get(), &frng, &env);
      fast::BundleModule* main_mod = ftree->root()->modules.back();
      Builder::Slot slot{&main_mod->body, main_mod->body.size(), main_mod};
      for (const Variable& v : fb.VisibleAtSlot(slot)) {
        if (v.name == "tns") {
          if (const BindingInfo* info = fb.InfoOf(v)) {
            fan_ok = info->keys.size() == 1 && info->keys[0].name == "target" &&
                     info->keys[0].type == JsType::kFunction;
          }
        }
      }
    }

    checker->Check(
        "modules: cyclic clique, deep lattice, and fan-out star graphs stay "
        "bounded",
        clique_ok && lattice_ok && fan_ok,
        StringPrintf("clique=%d lattice=%d fan=%d", clique_ok, lattice_ok,
                     fan_ok));
  }
}

void RunModulesExecutionChecks(Checker* checker, const TargetOptions& target) {
  TargetOptions mod_target = target;
  mod_target.args.push_back("--bundle");
  mod_target.args.push_back("--js-defer-import-eval");
  mod_target.args.push_back("--js-import-bytes");
  mod_target.args.push_back("--future");

  std::string error;
  std::unique_ptr<ScriptRunner> runner =
      ScriptRunner::Create(mod_target, 0, &error);
  const bool started = runner != nullptr && runner->Initialize(&error);
  checker->Check("modules target: start d8 with --bundle and staged flags",
                 started, error);
  if (!started) {
    return;
  }

  // Cyclic TLA + deferred namespace + live binding update + dynamic import.
  const std::string exec_bundle =
      "// JS_BUNDLE_MODULE:data.json\n"
      "{\"base\":10}\n"
      "// JS_BUNDLE_MODULE:c.mjs\n"
      "export let live = 1;\n"
      "export function inc() { return ++live; }\n"
      "// JS_BUNDLE_MODULE:a.mjs\n"
      "import { b_val } from './b.mjs';\n"
      "await Promise.resolve();\n"
      "export function readB() { return b_val; }\n"
      "// JS_BUNDLE_MODULE:b.mjs\n"
      "import * as a_ns from './a.mjs';\n"
      "import defer * as c_ns from './c.mjs';\n"
      "export const b_val = 20;\n"
      "export function bump() { return c_ns.inc(); }\n"
      "export function pingA() { return typeof a_ns.readB; }\n"
      "// JS_BUNDLE_MODULE_ENTRYPOINT:main.mjs\n"
      "import cfg from './data.json' with { type: 'json' };\n"
      "import { readB } from './a.mjs';\n"
      "import { live } from './c.mjs';\n"
      "import { bump, pingA } from './b.mjs';\n"
      "if (pingA() !== 'function') throw new Error('ping');\n"
      "if (cfg.base + readB() + live !== 31) throw new Error('sum');\n"
      "if (bump() !== 2 || live !== 2) throw new Error('live');\n"
      "const dyn = await import('data:text/javascript,export default 5;');\n"
      "if (dyn.default !== 5 || !import.meta.url) throw new Error('dyn');\n";

  ScriptRunner::Result res;
  const bool ran =
      runner->Run(exec_bundle, &res, &error) && res.execution.succeeded();
  checker->Check("modules target: cyclic TLA + defer + live binding succeeds",
                 ran, ran ? "" : (error + " / " + res.execution.stderr_output));

  // Check that a ModuleGraph mutant runs without SyntaxError or REPRL crash.
  std::shared_ptr<Program> base = Program::Parse(exec_bundle, {}, nullptr);
  std::unique_ptr<GeneratorSet> generators = GeneratorSet::CreateDefault();
  std::unique_ptr<MutatorSet> mutators = MutatorSet::CreateDefault();
  Mutator* mg_mut = mutators->Find("ModuleGraph");
  const Environment& env = Environment::Default();
  bool mg_ran = false;
  if (base != nullptr && mg_mut != nullptr) {
    Random rng(42);
    std::unique_ptr<fast::Tree> mutated =
        ApplyMutation(*mg_mut, *base, base, rng, env, *generators, 2, nullptr);
    if (mutated != nullptr) {
      mg_ran = runner->Run(fast::Print(mutated->root()), &res, &error) &&
               !res.execution.crashed() && !res.execution.timed_out();
    }
  }
  checker->Check("modules target: ModuleGraph mutant executes cleanly in REPRL",
                 mg_ran, error);

  // `Explore` on static namespaces and frozen objects produces zero strict
  // `TypeError`s, mutates sealed objects, reads absent keys on non-empty
  // namespaces, and leaves `import defer` namespaces unevaluated by default.
  {
    const std::string explore_bundle =
        "// JS_BUNDLE_MODULE:ro.mjs\n"
        "export const c = 42;\n"
        "// JS_BUNDLE_MODULE:rw.mjs\n"
        "globalThis.__defer_eval = true;\n"
        "export function add(a, b) { return a + b; }\n"
        "// JS_BUNDLE_MODULE_ENTRYPOINT:entry.mjs\n"
        "import * as ro_ns from './ro.mjs';\n"
        "import defer * as defer_ns from './rw.mjs';\n"
        "const sealed_obj = Object.seal({ a: 1, b: 2 });\n"
        "const frozen_obj = Object.freeze({ x: 3 });\n"
        "if (globalThis.__defer_eval) throw new Error('defer evaluated');\n"
        "print(ro_ns.c, typeof defer_ns, typeof sealed_obj.a, "
        "typeof frozen_obj.x);\n";
    ExploreMutator explore;
    int instrumented = 0;
    int applied_runs = 0;
    int succeeded_runs = 0;
    int sealed_set_props = 0;
    int absent_ns_reads = 0;
    std::string run_err;
    for (int seed = 1; started && seed <= 60; ++seed) {
      fast::ParseError parse_err;
      std::unique_ptr<fast::Tree> tree = fast::Parser::ParseBundle(
          explore_bundle, fast::ParseOptions(), &parse_err);
      if (tree == nullptr) {
        run_err = parse_err.message;
        break;
      }
      Random trial_rng(static_cast<uint64_t>(seed));
      Builder b(tree.get(), &trial_rng, &env);
      MutationContext ctx;
      ctx.env = &env;
      ctx.generators = generators.get();
      if (!explore.Mutate(b, ctx)) {
        continue;
      }
      instrumented++;
      const std::string inst_src =
          PrependPrelude(explore.runtime(), fast::Print(tree->root()));
      ScriptRunner::Result inst_res;
      std::string exec_err;
      if (!runner->Run(inst_src, &inst_res, &exec_err) ||
          !inst_res.execution.succeeded()) {
        run_err = exec_err.empty() ? inst_res.execution.ExceptionSignature()
                                   : exec_err;
        break;
      }
      std::string apply_detail;
      const int applied = ApplyExploreActions(
          b, ctx.probes, inst_res.execution.fuzzout, &apply_detail);
      if (applied <= 0) {
        continue;
      }
      applied_runs++;
      ScriptRunner::Result final_res;
      const std::string final_src = fast::Print(tree->root());
      if (final_src.find("sealed_obj.a =") != std::string::npos ||
          final_src.find("sealed_obj.b =") != std::string::npos) {
        sealed_set_props++;
      }
      size_t pos = 0;
      while ((pos = final_src.find("ro_ns", pos)) != std::string::npos) {
        pos += 5;
        if (pos < final_src.size() && final_src[pos] == '[') {
          absent_ns_reads++;
          break;
        }
        if (pos + 1 < final_src.size() && final_src[pos] == '.' &&
            !(final_src[pos + 1] == 'c' &&
              (pos + 2 >= final_src.size() ||
               !(std::isalnum(static_cast<unsigned char>(final_src[pos + 2])) ||
                 final_src[pos + 2] == '_')))) {
          absent_ns_reads++;
          break;
        }
      }
      if (!runner->Run(final_src, &final_res, &exec_err) ||
          !final_res.execution.succeeded()) {
        run_err = StringPrintf(
            "seed %d (%s): %s", seed, apply_detail.c_str(),
            (exec_err.empty() ? final_res.execution.ExceptionSignature()
                              : exec_err)
                .c_str());
        break;
      }
      succeeded_runs++;
    }
    const bool explore_ok = started && instrumented > 0 && applied_runs > 0 &&
                            succeeded_runs == applied_runs &&
                            sealed_set_props > 0 && absent_ns_reads > 0 &&
                            run_err.empty();
    checker->Check(
        "modules target: Explore handles namespaces/frozen cleanly, mutates "
        "sealed objects, reads absent keys, and keeps defer unevaluated",
        explore_ok,
        explore_ok
            ? StringPrintf("%d/%d clean, %d sealed setProp, %d absent ns read",
                           succeeded_runs, applied_runs, sealed_set_props,
                           absent_ns_reads)
            : (run_err.empty()
                   ? StringPrintf("instrumented=%d applied=%d succeeded=%d "
                                  "sealed=%d absent=%d",
                                  instrumented, applied_runs, succeeded_runs,
                                  sealed_set_props, absent_ns_reads)
                   : run_err));
  }
}

}  // namespace redline
