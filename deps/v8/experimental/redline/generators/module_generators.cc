// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/generators/module_generators.h"

#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <vector>

#include "experimental/redline/core/ast_builder.h"
#include "experimental/redline/core/builder.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/generators/codegen.h"
#include "experimental/redline/generators/generator.h"

namespace redline {

namespace {

using namespace fast;  // NOLINT(build/namespaces)

REDLINE_TUNABLE(
    kDynamicImportDataUrlChance, "generators.DynamicImport.data_url_chance",
    0.55, 0.0, 1.0,
    "probability that DynamicImport emits an inline data URL instead of a "
    "bundle module specifier");
REDLINE_TUNABLE(kDynamicImportDeferChance,
                "generators.DynamicImport.defer_chance", 0.25, 0.0, 1.0,
                "probability that DynamicImport emits `import.defer(...)`");
REDLINE_TUNABLE(
    kDynamicImportAwaitChance, "generators.DynamicImport.await_chance", 0.5,
    0.0, 1.0,
    "probability that DynamicImport awaits the import in async contexts");
REDLINE_TUNABLE(
    kDynamicImportCatchChance, "generators.DynamicImport.catch_chance", 0.65,
    0.0, 1.0,
    "probability that DynamicImport guards rejection with try/catch or "
    "`.then(..., () => {})`");
REDLINE_TUNABLE(
    kDynamicImportWithAttrChance, "generators.DynamicImport.with_attr_chance",
    0.15, 0.0, 1.0,
    "probability that DynamicImport passes a `with: { type: \"json\" }` "
    "options bag");
REDLINE_TUNABLE(
    kDynamicImportInvalidSpecifierChance,
    "generators.DynamicImport.invalid_specifier_chance", 0.1, 0.0, 1.0,
    "probability that DynamicImport passes a missing or computed specifier");

constexpr std::array<std::string_view, 5> kDataUrlModules = {
    "data:text/javascript,export default 42;",
    "data:text/javascript,export const x = 1; export function f() { return x; "
    "}",
    "data:text/javascript,export let c = 0; export function inc() { return "
    "++c; }",
    "data:text/javascript,await Promise.resolve(); export const ready = true;",
    "data:text/javascript,export * from 'data:text/javascript,export const "
    "nested = 7;';",
};

std::vector<std::string_view> SplitDirSegments(std::string_view path) {
  std::vector<std::string_view> segs;
  size_t slash = path.rfind('/');
  if (slash == std::string_view::npos) {
    return segs;
  }
  std::string_view dir = path.substr(0, slash);
  size_t i = 0;
  while (i < dir.size()) {
    while (i < dir.size() && dir[i] == '/') {
      i++;
    }
    size_t start = i;
    while (i < dir.size() && dir[i] != '/') {
      i++;
    }
    if (i > start) {
      segs.push_back(dir.substr(start, i - start));
    }
  }
  return segs;
}

bool EndsWith(std::string_view text, std::string_view suffix) {
  return text.size() >= suffix.size() &&
         text.substr(text.size() - suffix.size()) == suffix;
}

std::string_view EnclosingBundleModuleName(Builder& b, Node* owner) {
  for (Node* n = owner; n != nullptr; n = b.ParentOf(n)) {
    if (auto* mod = n->As<BundleModule>()) {
      return mod->name;
    }
  }
  return "";
}

Expression* MakeJsonOptions(Tree* t) {
  return mk::Object(
      t, {mk::Prop(t, "with",
                   mk::Object(t, {mk::Prop(t, "type", mk::Str(t, "json"))}))});
}

}  // namespace

std::string RelativeModuleSpecifier(std::string_view from_name,
                                    std::string_view to_name) {
  if (to_name.empty()) {
    return "./";
  }
  if (from_name.empty()) {
    return to_name.starts_with("./") || to_name.starts_with("../") ||
                   to_name.starts_with('/')
               ? std::string(to_name)
               : "./" + std::string(to_name);
  }
  std::vector<std::string_view> from_dir = SplitDirSegments(from_name);
  std::vector<std::string_view> to_dir = SplitDirSegments(to_name);
  size_t common = 0;
  while (common < from_dir.size() && common < to_dir.size() &&
         from_dir[common] == to_dir[common]) {
    common++;
  }
  std::string rel;
  if (common == from_dir.size()) {
    rel = "./";
  } else {
    for (size_t i = common; i < from_dir.size(); i++) {
      rel += "../";
    }
  }
  for (size_t i = common; i < to_dir.size(); i++) {
    rel.append(to_dir[i]);
    rel.push_back('/');
  }
  size_t slash = to_name.rfind('/');
  std::string_view base =
      slash == std::string_view::npos ? to_name : to_name.substr(slash + 1);
  rel.append(base);
  return rel;
}

bool GenDynamicImport(GenContext& ctx, CodeGen& cg,
                      std::vector<fast::Statement*>* out) {
  Tree* t = ctx.tree();
  Random& r = ctx.rng();
  Expression* spec = nullptr;
  Expression* opts = nullptr;
  bool allow_defer = true;

  if (ctx.builder.root()->is_bundle()) {
    std::vector<const BundleModule*> candidates;
    for (const BundleModule* mod : ctx.builder.root()->modules) {
      if (mod->name.empty()) {
        continue;
      }
      if (mod->part_kind == BundlePartKind::kModule ||
          mod->part_kind == BundlePartKind::kEntrypoint ||
          (mod->part_kind == BundlePartKind::kRawModule &&
           EndsWith(mod->name, ".json"))) {
        candidates.push_back(mod);
      }
    }
    if (!candidates.empty() && !r.Chance(kDynamicImportDataUrlChance())) {
      const BundleModule* target = candidates[r.Index(candidates.size())];
      std::string_view from_name =
          EnclosingBundleModuleName(ctx.builder, ctx.slot.owner);
      spec = mk::Str(t, RelativeModuleSpecifier(from_name, target->name));
      if (target->part_kind == BundlePartKind::kRawModule) {
        opts = MakeJsonOptions(t);
        allow_defer = false;
      }
    }
  }

  if (spec == nullptr) {
    if (!ctx.cannot_throw && r.Chance(kDynamicImportInvalidSpecifierChance())) {
      spec = r.Coin() ? mk::Str(t, "nonexistent_dynamic_module.mjs")
                      : cg.Value(JsType::kString);
    } else if (r.Chance(kDynamicImportWithAttrChance())) {
      spec = mk::Str(t, "data:application/json,{\"k\":1}");
      opts = MakeJsonOptions(t);
      allow_defer = false;
    } else {
      spec = mk::Str(t, kDataUrlModules[r.Index(kDataUrlModules.size())]);
    }
  }

  const bool is_defer = allow_defer && r.Chance(kDynamicImportDeferChance());
  ImportExpression* imp =
      mk::DynImport(t, spec, opts, is_defer, /*is_source=*/false);

  if (ctx.syntax.in_async && !ctx.syntax.in_static_block && !ctx.cannot_throw &&
      r.Chance(kDynamicImportAwaitChance())) {
    std::string_view ns_name = ctx.builder.FreshName("ns");
    Statement* await_stmt = mk::Let(t, ns_name, mk::Await(t, imp));
    if (r.Chance(kDynamicImportCatchChance())) {
      out->push_back(mk::Try(t, {await_stmt}, ctx.builder.FreshName("e"), {}));
    } else {
      ctx.Declare(ns_name, JsType::kObject, /*is_constant=*/false,
                  /*is_namespace=*/true);
      out->push_back(await_stmt);
    }
    return true;
  }

  Expression* expr = imp;
  if (r.Chance(kDynamicImportCatchChance())) {
    Expression* on_ok = mk::ArrowExpr(
        t, {"ns"},
        mk::Cond(t, mk::Id(t, "ns"), mk::Member(t, mk::Id(t, "ns"), "default"),
                 mk::Undefined(t)));
    Expression* on_err = mk::ArrowExpr(t, {}, mk::Undefined(t));
    expr = mk::CallMethod(t, imp, "then", {on_ok, on_err});
  }
  out->push_back(cg.Declare(expr, JsType::kPromise, "mod"));
  return true;
}

}  // namespace redline
