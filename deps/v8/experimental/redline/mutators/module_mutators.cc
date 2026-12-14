// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/mutators/module_mutators.h"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_set.h"
#include "experimental/redline/core/ast_builder.h"
#include "experimental/redline/core/builder.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/fast/ast.h"
#include "experimental/redline/fast/requirements.h"
#include "experimental/redline/fast/scope.h"
#include "experimental/redline/generators/codegen.h"
#include "experimental/redline/generators/generator.h"
#include "experimental/redline/generators/module_generators.h"

namespace redline {

namespace {

using namespace fast;  // NOLINT(build/namespaces)

REDLINE_TUNABLE(kMaxModules, "mutators.ModuleGraph.max_modules", 12, 2, 32,
                "maximum BundleModule entries before module splitting stops");
REDLINE_TUNABLE(kAddEdgeWeight, "mutators.ModuleGraph.add_edge_weight", 3.0,
                0.0, 20.0, "selection weight for adding a static import edge");
REDLINE_TUNABLE(
    kSplitModuleWeight, "mutators.ModuleGraph.split_module_weight", 2.0, 0.0,
    20.0, "selection weight for adding a new helper module to the bundle");
REDLINE_TUNABLE(
    kCycleWeight, "mutators.ModuleGraph.cycle_weight", 2.0, 0.0, 20.0,
    "selection weight for creating a static 2-node or 3-node import cycle");
REDLINE_TUNABLE(kTlaWeight, "mutators.ModuleGraph.tla_weight", 2.5, 0.0, 20.0,
                "selection weight for injecting Top-Level Await in a module");
REDLINE_TUNABLE(kDeferWeight, "mutators.ModuleGraph.defer_weight", 2.5, 0.0,
                20.0, "selection weight for adding `import defer * as ns`");
REDLINE_TUNABLE(
    kReexportWeight, "mutators.ModuleGraph.reexport_weight", 2.0, 0.0, 20.0,
    "selection weight for adding `export { ... } from` or `export * "
    "as`");
REDLINE_TUNABLE(
    kLiveBindingWeight, "mutators.ModuleGraph.live_binding_weight", 2.0, 0.0,
    20.0, "selection weight for live exported binding updates and readers");
REDLINE_TUNABLE(kDynamicImportWeight,
                "mutators.ModuleGraph.dynamic_import_weight", 2.0, 0.0, 20.0,
                "selection weight for adding a dynamic import between modules");
REDLINE_TUNABLE(kImportMetaWeight, "mutators.ModuleGraph.import_meta_weight",
                1.5, 0.0, 20.0,
                "selection weight for reading or tagging `import.meta`");
REDLINE_TUNABLE(
    kJsonImportWeight, "mutators.ModuleGraph.json_import_weight", 1.5, 0.0,
    20.0, "selection weight for adding a JSON raw module and import attribute");
REDLINE_TUNABLE(
    kTlaOnNewModuleChance, "mutators.ModuleGraph.tla_on_new_module_chance",
    0.35, 0.0, 1.0,
    "probability that a newly created helper module contains Top-Level Await");
REDLINE_TUNABLE(
    kNewModulePartnerCopyChance,
    "mutators.ModuleGraph.new_module_partner_copy_chance", 0.5, 0.0, 1.0,
    "probability that a newly created module clones statements from partner");
REDLINE_TUNABLE(
    kDefaultExportChance, "mutators.ModuleGraph.default_export_chance", 0.5,
    0.0, 1.0,
    "probability that a newly created helper module adds a default export");
REDLINE_TUNABLE(
    kSynthesizeDeferChance, "mutators.ModuleGraph.synthesize_defer_chance", 0.5,
    0.0, 1.0,
    "probability that synthesized bundles import their helper with defer");

struct ModuleInfo {
  BundleModule* mod = nullptr;
  std::vector<std::string_view> named_exports;
  std::vector<std::string_view> fn_exports;
  absl::flat_hash_set<std::string_view> exported_set;
  absl::flat_hash_set<std::string_view> bound_names;
  bool has_default = false;
};

void CollectPatternNames(const Node* pattern,
                         absl::flat_hash_set<std::string_view>* out) {
  if (pattern == nullptr) {
    return;
  }
  switch (pattern->kind) {
    case NodeKind::kIdentifier:
      out->insert(pattern->Cast<Identifier>()->name);
      return;
    case NodeKind::kObjectPattern:
      for (const Node* prop : pattern->Cast<ObjectPattern>()->properties) {
        if (const auto* p = prop->As<Property>()) {
          CollectPatternNames(p->value, out);
        } else {
          CollectPatternNames(prop, out);
        }
      }
      return;
    case NodeKind::kArrayPattern:
      for (const Expression* elem : pattern->Cast<ArrayPattern>()->elements) {
        CollectPatternNames(elem, out);
      }
      return;
    case NodeKind::kAssignmentPattern:
      CollectPatternNames(pattern->Cast<AssignmentPattern>()->left, out);
      return;
    case NodeKind::kRestElement:
      CollectPatternNames(pattern->Cast<RestElement>()->argument, out);
      return;
    default:
      return;
  }
}

void RecordExport(std::string_view name, ModuleInfo* info,
                  bool is_function = false) {
  if (name == "default") {
    info->has_default = true;
    return;
  }
  if (!name.empty() && info->exported_set.insert(name).second) {
    info->named_exports.push_back(name);
    if (is_function) {
      info->fn_exports.push_back(name);
    }
  }
}

ModuleInfo InspectModule(Builder& b, BundleModule* mod) {
  ModuleInfo info;
  info.mod = mod;
  if (Scope* scope = b.scopes().ScopeOf(mod)) {
    for (const Binding* binding : scope->bindings) {
      info.bound_names.insert(binding->name);
    }
  }
  for (const Statement* stmt : mod->body) {
    switch (stmt->kind) {
      case NodeKind::kImportDeclaration:
        for (const ImportSpecifier* spec :
             stmt->Cast<ImportDeclaration>()->specifiers) {
          if (spec->local != nullptr) {
            info.bound_names.insert(spec->local->name);
          }
        }
        break;
      case NodeKind::kVariableDeclaration:
        for (const VariableDeclarator* d :
             stmt->Cast<VariableDeclaration>()->declarations) {
          CollectPatternNames(d->target, &info.bound_names);
        }
        break;
      case NodeKind::kFunctionDeclaration:
        if (const auto* fn = stmt->Cast<FunctionDeclaration>();
            fn->name != nullptr) {
          info.bound_names.insert(fn->name->name);
        }
        break;
      case NodeKind::kClassDeclaration:
        if (const auto* cls = stmt->Cast<ClassDeclaration>();
            cls->name != nullptr) {
          info.bound_names.insert(cls->name->name);
        }
        break;
      case NodeKind::kExportDefaultDeclaration:
        info.has_default = true;
        if (const auto* fn = stmt->Cast<ExportDefaultDeclaration>()
                                 ->declaration->As<FunctionDeclaration>();
            fn != nullptr && fn->name != nullptr) {
          info.bound_names.insert(fn->name->name);
        } else if (const auto* cls = stmt->Cast<ExportDefaultDeclaration>()
                                         ->declaration->As<ClassDeclaration>();
                   cls != nullptr && cls->name != nullptr) {
          info.bound_names.insert(cls->name->name);
        }
        break;
      case NodeKind::kExportNamedDeclaration: {
        const auto* decl = stmt->Cast<ExportNamedDeclaration>();
        if (decl->declaration != nullptr) {
          if (const auto* vd = decl->declaration->As<VariableDeclaration>()) {
            for (const VariableDeclarator* d : vd->declarations) {
              absl::flat_hash_set<std::string_view> names;
              CollectPatternNames(d->target, &names);
              // Collect deterministically in source order.
              std::vector<Identifier*> ordered;
              CollectBoundIdentifiers(d->target, &ordered);
              for (const Identifier* id : ordered) {
                info.bound_names.insert(id->name);
                RecordExport(id->name, &info);
              }
            }
          } else if (const auto* fn =
                         decl->declaration->As<FunctionDeclaration>();
                     fn != nullptr && fn->name != nullptr) {
            info.bound_names.insert(fn->name->name);
            RecordExport(fn->name->name, &info, /*is_function=*/true);
          } else if (const auto* cls =
                         decl->declaration->As<ClassDeclaration>();
                     cls != nullptr && cls->name != nullptr) {
            info.bound_names.insert(cls->name->name);
            RecordExport(cls->name->name, &info);
          }
        } else {
          for (const ExportSpecifier* spec : decl->specifiers) {
            const Expression* exported =
                spec->exported != nullptr ? spec->exported : spec->local;
            if (exported != nullptr && exported->Is<Identifier>()) {
              RecordExport(exported->Cast<Identifier>()->name, &info);
            } else if (exported != nullptr && exported->Is<StringLiteral>() &&
                       exported->Cast<StringLiteral>()->value == "default") {
              info.has_default = true;
            }
          }
        }
        break;
      }
      case NodeKind::kExportAllDeclaration:
        if (const auto* exp = stmt->Cast<ExportAllDeclaration>();
            exp->exported != nullptr && exp->exported->Is<Identifier>()) {
          RecordExport(exp->exported->Cast<Identifier>()->name, &info);
        }
        break;
      default:
        break;
    }
  }
  return info;
}

std::string_view FreshLocalName(
    Tree* t, std::string_view prefix, const ModuleInfo& info,
    const absl::flat_hash_set<std::string_view>* global_names = nullptr) {
  for (int i = 0;; i++) {
    std::string candidate = std::string(prefix) + std::to_string(i);
    if (!info.bound_names.count(candidate) &&
        !info.exported_set.count(candidate) &&
        (global_names == nullptr || !global_names->count(candidate))) {
      return t->Intern(candidate);
    }
  }
}

std::string_view FreshExportName(Tree* t, std::string_view prefix,
                                 const ModuleInfo& info) {
  for (int i = 0;; i++) {
    std::string candidate = std::string(prefix) + std::to_string(i);
    if (!info.exported_set.count(candidate) &&
        !info.bound_names.count(candidate)) {
      return t->Intern(candidate);
    }
  }
}

std::string_view FreshBundleFileName(Tree* t, std::string_view prefix,
                                     std::string_view ext) {
  absl::flat_hash_set<std::string_view> used;
  for (const BundleModule* mod : t->root()->modules) {
    if (!mod->name.empty()) {
      used.insert(mod->name);
    }
  }
  for (int i = 0;; i++) {
    std::string candidate =
        std::string(prefix) + std::to_string(i) + std::string(ext);
    if (!used.count(candidate)) {
      return t->Intern(candidate);
    }
  }
}

size_t IndexBeforeEntrypoints(const fast::Program* root) {
  for (size_t i = 0; i < root->modules.size(); i++) {
    if (root->modules[i]->part_kind == BundlePartKind::kEntrypoint) {
      return i;
    }
  }
  return root->modules.size();
}

size_t InsertImportAtTop(BundleModule* mod, Statement* stmt) {
  size_t pos = 0;
  while (pos < mod->body.size()) {
    if (const auto* es = mod->body[pos]->As<ExpressionStatement>();
        es != nullptr && es->is_directive) {
      pos++;
    } else {
      break;
    }
  }
  mod->body.insert(mod->body.begin() + static_cast<std::ptrdiff_t>(pos), stmt);
  return pos;
}

Statement* SafePartnerStatement(Tree* dst_tree, const ProgramPtr& partner,
                                Random& r) {
  if (partner == nullptr) {
    return nullptr;
  }
  std::unique_ptr<Tree> partner_tree = partner->CopyTree();
  std::vector<Statement*> pool;
  auto collect_from = [&](const std::vector<Statement*>& stmts) {
    for (Statement* s : stmts) {
      if (s->Is<ImportDeclaration>() || s->Is<ExportNamedDeclaration>() ||
          s->Is<ExportDefaultDeclaration>() || s->Is<ExportAllDeclaration>()) {
        continue;
      }
      if (const auto* es = s->As<ExpressionStatement>();
          es != nullptr && es->is_directive) {
        continue;
      }
      Requirements req = AnalyzeRequirements(s);
      if (req.needs_sloppy || req.needs_function || req.needs_generator ||
          req.needs_break || req.needs_continue || req.needs_arguments ||
          req.needs_super || req.needs_new_target || req.has_external_label ||
          req.needs_module_top_level) {
        continue;
      }
      pool.push_back(s);
    }
  };
  if (partner_tree->root()->is_bundle()) {
    for (const BundleModule* mod : partner_tree->root()->modules) {
      if (mod->part_kind != BundlePartKind::kRawModule) {
        collect_from(mod->body);
      }
    }
  } else {
    collect_from(partner_tree->root()->body);
  }
  if (pool.empty()) {
    return nullptr;
  }
  Builder donor_builder(partner_tree.get(), &r);
  Statement* picked = pool[r.Index(pool.size())];
  if (!donor_builder.EscapingBindings({picked}, false).empty()) {
    return nullptr;
  }
  return dst_tree->Clone(picked);
}

Expression* DefaultSafeExpr(Builder& b, MutationContext& ctx, Random& r) {
  Tree* t = b.tree();
  switch (r.Index(3)) {
    case 0:
      return mk::Num(t, static_cast<double>(r.Range(1, 100)));
    case 1:
      return mk::Object(
          t,
          {mk::Prop(t, "v", mk::Num(t, static_cast<double>(r.Range(0, 9))))});
    default:
      if (ctx.generators != nullptr && ctx.env != nullptr) {
        Builder::Slot slot = b.RandomInsertionSlot();
        if (slot.valid()) {
          GenContext gen = MakeGenContext(b, slot, *ctx.generators, *ctx.env);
          CodeGen cg(gen);
          return cg.Value();
        }
      }
      return mk::Array(t, {mk::Num(t, 1), mk::Num(t, 2)});
  }
}

void PopulateHelperModule(Builder& b, MutationContext& ctx, Random& r,
                          BundleModule* helper,
                          std::vector<std::string_view>* exported_names,
                          bool* has_default) {
  Tree* t = b.tree();
  std::string_view val_name = "m_val";
  std::string_view fn_name = "m_fn";
  Expression* init_expr = mk::Num(t, static_cast<double>(r.Range(1, 50)));
  if (ctx.partner != nullptr && r.Chance(kNewModulePartnerCopyChance())) {
    if (Statement* stmt = SafePartnerStatement(t, ctx.partner, r)) {
      // Clone standalone partner code inside a guarded try block so any
      // runtime error stays contained cleanly.
      helper->body.push_back(mk::Try(t, {stmt}, "err", {}));
    }
  }
  helper->body.push_back(mk::ExportNamed(t, mk::Let(t, val_name, init_expr)));
  exported_names->push_back(val_name);

  Statement* inc = mk::ExprStmt(
      t, mk::Assign(t, mk::Id(t, val_name),
                    mk::Binary(t, BinaryOp::kAdd, mk::Id(t, val_name),
                               mk::Num(t, 1))));
  helper->body.push_back(mk::ExportNamed(
      t, mk::FunctionDecl(t, fn_name, {"x"},
                          {inc, mk::Return(t, mk::Binary(t, BinaryOp::kAdd,
                                                         mk::Id(t, val_name),
                                                         mk::Id(t, "x")))})));
  exported_names->push_back(fn_name);

  if (r.Chance(kDefaultExportChance())) {
    helper->body.push_back(
        mk::ExportDefault(t, mk::Num(t, static_cast<double>(r.Range(1, 9)))));
    *has_default = true;
  }
  if (r.Chance(kTlaOnNewModuleChance())) {
    Expression* resolved =
        mk::CallMethod(t, mk::Id(t, "Promise"), "resolve", {mk::Num(t, 1)});
    helper->body.push_back(mk::ExprStmt(t, mk::Await(t, resolved)));
  }
}

bool EnsureExportsOnModule(Tree* t, Random& r, ModuleInfo* info,
                           std::string_view prefix) {
  if (info->named_exports.empty()) {
    std::string_view exp_name = FreshExportName(t, prefix, *info);
    Statement* exp_decl = mk::ExportNamed(
        t,
        mk::Let(t, exp_name, mk::Num(t, static_cast<double>(r.Range(1, 20)))));
    info->mod->body.push_back(exp_decl);
    info->bound_names.insert(exp_name);
    RecordExport(exp_name, info);
  }
  if (info->fn_exports.empty()) {
    std::string fn_prefix = std::string(prefix) + "_fn";
    std::string_view fn_name = FreshExportName(t, fn_prefix, *info);
    Statement* fn_decl = mk::ExportNamed(
        t,
        mk::FunctionDecl(
            t, fn_name, {"x"},
            {mk::Return(t, mk::Binary(t, BinaryOp::kAdd,
                                      mk::Binary(t, BinaryOp::kBitOr,
                                                 mk::Id(t, "x"), mk::Num(t, 0)),
                                      mk::Num(t, static_cast<double>(
                                                     r.Range(1, 9)))))}));
    info->mod->body.push_back(fn_decl);
    info->bound_names.insert(fn_name);
    RecordExport(fn_name, info, /*is_function=*/true);
  }
  return true;
}

bool AddImportEdge(Builder& b, MutationContext& ctx, Random& r, ModuleInfo* src,
                   ModuleInfo* dst, bool allow_defer_phase) {
  if (dst->mod->name.empty()) {
    return false;
  }
  Tree* t = b.tree();
  std::string rel = RelativeModuleSpecifier(src->mod->name, dst->mod->name);
  std::vector<ImportSpecifier*> specs;
  std::string_view bound_local;
  ImportPhase phase = ImportPhase::kEvaluation;
  bool is_namespace = false;

  if (allow_defer_phase && r.Coin()) {
    phase = ImportPhase::kDefer;
    bound_local = FreshLocalName(t, "def_ns", *src);
    specs.push_back(
        mk::ImportSpec(t, ImportSpecifierKind::kNamespace, bound_local));
    is_namespace = true;
  } else if (dst->has_default && r.Index(4) == 0) {
    bound_local = FreshLocalName(t, "def_v", *src);
    specs.push_back(
        mk::ImportSpec(t, ImportSpecifierKind::kDefault, bound_local));
  } else if (!dst->named_exports.empty() && r.Coin()) {
    std::string_view exp =
        dst->named_exports[r.Index(dst->named_exports.size())];
    bound_local = FreshLocalName(t, "imp", *src);
    specs.push_back(
        mk::ImportSpec(t, ImportSpecifierKind::kNamed, bound_local, exp));
  } else {
    bound_local = FreshLocalName(t, "ns", *src);
    specs.push_back(
        mk::ImportSpec(t, ImportSpecifierKind::kNamespace, bound_local));
    is_namespace = true;
  }

  Statement* decl = mk::ImportDecl(t, std::move(specs), rel, phase);
  InsertImportAtTop(src->mod, decl);
  src->bound_names.insert(bound_local);

  // Use the imported binding cleanly inside a guarded statement so cycles or
  // uninitialized TDZ reads trigger/catch safely.
  if (is_namespace) {
    Expression* probe = nullptr;
    if (!dst->fn_exports.empty() && r.Coin()) {
      std::string_view fn_exp =
          dst->fn_exports[r.Index(dst->fn_exports.size())];
      probe =
          mk::CallMethod(t, mk::Id(t, bound_local), fn_exp, {mk::Num(t, 1)});
    } else if (!dst->named_exports.empty()) {
      probe =
          mk::Member(t, mk::Id(t, bound_local),
                     dst->named_exports[r.Index(dst->named_exports.size())]);
    } else {
      probe = mk::CallMethod(t, mk::Id(t, "Object"), "keys",
                             {mk::Id(t, bound_local)});
    }
    src->mod->body.push_back(mk::Try(t, {mk::ExprStmt(t, probe)}, "e", {}));
  } else if (phase == ImportPhase::kEvaluation) {
    Statement* use_stmt = mk::ExprStmt(
        t, mk::Cond(t,
                    mk::Binary(
                        t, BinaryOp::kStrictEq,
                        mk::Unary(t, UnaryOp::kTypeof, mk::Id(t, bound_local)),
                        mk::Str(t, "function")),
                    mk::Call(t, mk::Id(t, bound_local), {mk::Num(t, 1)}),
                    mk::Id(t, bound_local)));
    src->mod->body.push_back(mk::Try(t, {use_stmt}, "e", {}));
  } else {
    (void)ctx;
  }
  return true;
}

BundleModule* CreateHelperModule(Builder& b, MutationContext& ctx, Random& r) {
  Tree* t = b.tree();
  std::string_view fname = FreshBundleFileName(t, "m", ".mjs");
  BundleModule* helper = mk::BundleMod(t, BundlePartKind::kModule, fname, {});
  std::vector<std::string_view> exported;
  bool has_default = false;
  PopulateHelperModule(b, ctx, r, helper, &exported, &has_default);
  size_t pos = IndexBeforeEntrypoints(t->root());
  t->root()->modules.insert(
      t->root()->modules.begin() + static_cast<std::ptrdiff_t>(pos), helper);
  return helper;
}

bool SynthesizeBundleFromScript(Builder& b, MutationContext& ctx) {
  Tree* t = b.tree();
  fast::Program* root = b.root();
  Random& r = b.rng();
  const auto& global_names = b.scopes().all_names();

  bool has_sloppy_req = false;
  for (Statement* s : root->body) {
    if (AnalyzeRequirements(s).needs_sloppy) {
      has_sloppy_req = true;
      break;
    }
  }

  std::string_view helper_name = t->Intern("m0.mjs");
  std::string_view entry_name = t->Intern("entry.mjs");
  BundleModule* helper =
      mk::BundleMod(t, BundlePartKind::kModule, helper_name, {});
  std::vector<std::string_view> exported;
  bool has_default = false;
  PopulateHelperModule(b, ctx, r, helper, &exported, &has_default);

  std::vector<Statement*> entry_body;
  std::string rel = RelativeModuleSpecifier(entry_name, helper_name);
  std::string_view local_ns;
  std::string_view local_val;
  std::string_view local_fn;
  for (int idx = 0;; idx++) {
    std::string c = "__m_ns_" + std::to_string(idx);
    if (!global_names.count(c)) {
      local_ns = t->Intern(c);
      break;
    }
  }
  const bool use_defer = r.Chance(kSynthesizeDeferChance());
  if (!use_defer) {
    for (int idx = 0;; idx++) {
      std::string c = "__m_v_" + std::to_string(idx);
      if (!global_names.count(c)) {
        local_val = t->Intern(c);
        break;
      }
    }
    for (int idx = 0;; idx++) {
      std::string c = "__m_f_" + std::to_string(idx);
      if (!global_names.count(c)) {
        local_fn = t->Intern(c);
        break;
      }
    }
    entry_body.push_back(mk::ImportDecl(
        t,
        {mk::ImportSpec(t, ImportSpecifierKind::kNamed, local_val, "m_val"),
         mk::ImportSpec(t, ImportSpecifierKind::kNamed, local_fn, "m_fn")},
        rel));
  }
  entry_body.push_back(mk::ImportDecl(
      t, {mk::ImportSpec(t, ImportSpecifierKind::kNamespace, local_ns)}, rel,
      use_defer ? ImportPhase::kDefer : ImportPhase::kEvaluation));

  if (has_sloppy_req) {
    BundleModule* script_mod =
        mk::BundleMod(t, BundlePartKind::kScript, "", std::move(root->body),
                      /*strict=*/false);
    root->modules.push_back(script_mod);
  } else {
    for (Statement* s : root->body) {
      if (const auto* es = s->As<ExpressionStatement>();
          es != nullptr && es->is_directive) {
        continue;
      }
      entry_body.push_back(s);
    }
  }
  root->body.clear();

  std::vector<Statement*> try_body;
  if (!use_defer) {
    try_body.push_back(mk::ExprStmt(
        t, mk::Call(t, mk::Id(t, local_fn), {mk::Id(t, local_val)})));
  }
  try_body.push_back(mk::ExprStmt(
      t, mk::CallMethod(t, mk::Id(t, local_ns), "m_fn",
                        {mk::Member(t, mk::Id(t, local_ns), "m_val")})));
  entry_body.push_back(mk::Try(t, std::move(try_body), "err", {}));
  BundleModule* entry = mk::BundleMod(t, BundlePartKind::kEntrypoint,
                                      entry_name, std::move(entry_body));
  root->modules.push_back(helper);
  root->modules.push_back(entry);
  b.Invalidate();
  ctx.detail = "synthesized 2-module bundle";
  return true;
}

enum class GraphOp {
  kAddEdge,
  kSplitModule,
  kCycle,
  kTla,
  kDefer,
  kReexport,
  kLiveBinding,
  kDynamicImport,
  kImportMeta,
  kJsonImport,
};

}  // namespace

ModuleGraphMutator::ModuleGraphMutator()
    : Mutator("ModuleGraph",
              "synthesizes and rewires ES module dependency graphs", 0.0,
              /*needs_partner=*/true) {}

bool ModuleGraphMutator::Mutate(Builder& b, MutationContext& ctx) {
  if (!b.root()->is_bundle()) {
    return SynthesizeBundleFromScript(b, ctx);
  }

  Tree* t = b.tree();
  fast::Program* root = b.root();
  Random& r = b.rng();

  std::vector<ModuleInfo> js_mods;
  std::vector<BundleModule*> raw_json_mods;
  for (BundleModule* mod : root->modules) {
    if (mod->part_kind == BundlePartKind::kRawModule) {
      if (mod->name.ends_with(".json")) {
        raw_json_mods.push_back(mod);
      }
      continue;
    }
    if (mod->part_kind != BundlePartKind::kScript) {
      js_mods.push_back(InspectModule(b, mod));
    }
  }
  if (js_mods.empty()) {
    return SynthesizeBundleFromScript(b, ctx);
  }

  std::vector<size_t> named_indices;
  for (size_t i = 0; i < js_mods.size(); i++) {
    if (!js_mods[i].mod->name.empty()) {
      named_indices.push_back(i);
    }
  }

  const size_t max_mods = static_cast<size_t>(kMaxModules.AsInt());
  std::vector<GraphOp> ops;
  std::vector<double> weights;
  auto push_op = [&](GraphOp op, double w) {
    if (w > 0.0) {
      ops.push_back(op);
      weights.push_back(w);
    }
  };
  if (!named_indices.empty()) {
    push_op(GraphOp::kAddEdge, kAddEdgeWeight());
    push_op(GraphOp::kDefer, kDeferWeight());
    push_op(GraphOp::kReexport, kReexportWeight());
    push_op(GraphOp::kLiveBinding, kLiveBindingWeight());
  }
  if (root->modules.size() < max_mods) {
    push_op(GraphOp::kSplitModule, kSplitModuleWeight());
    push_op(GraphOp::kJsonImport, kJsonImportWeight());
  } else if (!raw_json_mods.empty()) {
    push_op(GraphOp::kJsonImport, kJsonImportWeight());
  }
  if (named_indices.size() >= 2 || root->modules.size() < max_mods) {
    push_op(GraphOp::kCycle, kCycleWeight());
  }
  push_op(GraphOp::kTla, kTlaWeight());
  push_op(GraphOp::kDynamicImport, kDynamicImportWeight());
  push_op(GraphOp::kImportMeta, kImportMetaWeight());

  if (ops.empty()) {
    return false;
  }
  double total_w = 0.0;
  for (double w : weights) {
    total_w += w;
  }
  double pick = r.Double() * total_w;
  GraphOp op = ops.back();
  for (size_t i = 0; i < ops.size(); i++) {
    if (pick < weights[i]) {
      op = ops[i];
      break;
    }
    pick -= weights[i];
  }

  switch (op) {
    case GraphOp::kAddEdge: {
      ModuleInfo& src = js_mods[r.Index(js_mods.size())];
      ModuleInfo& dst = js_mods[named_indices[r.Index(named_indices.size())]];
      EnsureExportsOnModule(t, r, &dst, "exp");
      if (!AddImportEdge(b, ctx, r, &src, &dst, /*allow_defer_phase=*/false)) {
        return false;
      }
      b.Invalidate();
      ctx.detail = "added static import edge to " + std::string(dst.mod->name);
      return true;
    }

    case GraphOp::kSplitModule: {
      size_t src_idx = r.Index(js_mods.size());
      BundleModule* src_mod = js_mods[src_idx].mod;
      BundleModule* new_mod = CreateHelperModule(b, ctx, r);
      ModuleInfo src_info = InspectModule(b, src_mod);
      ModuleInfo dst_info = InspectModule(b, new_mod);
      AddImportEdge(b, ctx, r, &src_info, &dst_info,
                    /*allow_defer_phase=*/true);
      b.Invalidate();
      ctx.detail = "split out module " + std::string(new_mod->name);
      return true;
    }

    case GraphOp::kCycle: {
      if (named_indices.size() < 2) {
        size_t first_idx = r.Index(js_mods.size());
        BundleModule* first_mod = js_mods[first_idx].mod;
        if (first_mod->name.empty()) {
          first_mod->name = FreshBundleFileName(t, "entry", ".mjs");
        }
        BundleModule* second_mod = CreateHelperModule(b, ctx, r);
        ModuleInfo info_a = InspectModule(b, first_mod);
        ModuleInfo info_b = InspectModule(b, second_mod);
        EnsureExportsOnModule(t, r, &info_a, "cyca");
        EnsureExportsOnModule(t, r, &info_b, "cycb");
        AddImportEdge(b, ctx, r, &info_a, &info_b, /*allow_defer_phase=*/false);
        AddImportEdge(b, ctx, r, &info_b, &info_a, /*allow_defer_phase=*/false);
        b.Invalidate();
        ctx.detail = "introduced 2-module cycle";
        return true;
      }
      size_t pick_a = r.Index(named_indices.size());
      size_t pick_b = (pick_a + 1 + r.Index(named_indices.size() - 1)) %
                      named_indices.size();
      ModuleInfo& a = js_mods[named_indices[pick_a]];
      ModuleInfo& b_mod = js_mods[named_indices[pick_b]];
      EnsureExportsOnModule(t, r, &a, "ca");
      EnsureExportsOnModule(t, r, &b_mod, "cb");
      if (named_indices.size() >= 3 && r.Coin()) {
        size_t pick_c = named_indices.size();
        for (size_t k = 0; k < named_indices.size(); k++) {
          if (k != pick_a && k != pick_b) {
            pick_c = k;
            break;
          }
        }
        if (pick_c < named_indices.size()) {
          ModuleInfo& c_mod = js_mods[named_indices[pick_c]];
          EnsureExportsOnModule(t, r, &c_mod, "cc");
          AddImportEdge(b, ctx, r, &a, &b_mod, false);
          AddImportEdge(b, ctx, r, &b_mod, &c_mod, false);
          AddImportEdge(b, ctx, r, &c_mod, &a, false);
          b.Invalidate();
          ctx.detail = "introduced 3-module cycle";
          return true;
        }
      }
      AddImportEdge(b, ctx, r, &a, &b_mod, false);
      AddImportEdge(b, ctx, r, &b_mod, &a, false);
      b.Invalidate();
      ctx.detail = "introduced 2-module cycle";
      return true;
    }

    case GraphOp::kTla: {
      ModuleInfo& mod_info = js_mods[r.Index(js_mods.size())];
      Expression* awaited = nullptr;
      if (r.Coin()) {
        Expression* inner = DefaultSafeExpr(b, ctx, r);
        awaited = mk::CallMethod(t, mk::Id(t, "Promise"), "resolve", {inner});
      } else {
        std::string_view p = FreshLocalName(t, "res", mod_info);
        Expression* fn = mk::Function(
            t, "", {p},
            {mk::ExprStmt(t, mk::Call(t, mk::Id(t, p), {mk::Num(t, 1)}))});
        awaited = mk::New(t, mk::Id(t, "Promise"), {fn});
      }
      std::string_view tla_var = FreshLocalName(t, "tla", mod_info);
      Statement* stmt = mk::Let(t, tla_var, mk::Await(t, awaited));
      size_t pos = mod_info.mod->body.empty()
                       ? 0
                       : r.Index(mod_info.mod->body.size() + 1);
      mod_info.mod->body.insert(
          mod_info.mod->body.begin() + static_cast<std::ptrdiff_t>(pos), stmt);
      b.Invalidate();
      ctx.detail = "injected top-level await";
      return true;
    }

    case GraphOp::kDefer: {
      ModuleInfo& src = js_mods[r.Index(js_mods.size())];
      ModuleInfo& dst = js_mods[named_indices[r.Index(named_indices.size())]];
      EnsureExportsOnModule(t, r, &dst, "d");
      std::string rel = RelativeModuleSpecifier(src.mod->name, dst.mod->name);
      std::string_view ns = FreshLocalName(t, "dns", src);
      InsertImportAtTop(
          src.mod,
          mk::ImportDecl(
              t, {mk::ImportSpec(t, ImportSpecifierKind::kNamespace, ns)}, rel,
              ImportPhase::kDefer));
      if (!dst.fn_exports.empty() && r.Coin()) {
        std::string_view fn_exp =
            dst.fn_exports[r.Index(dst.fn_exports.size())];
        src.mod->body.push_back(mk::Try(
            t,
            {mk::ExprStmt(
                t, mk::CallMethod(t, mk::Id(t, ns), fn_exp, {mk::Num(t, 1)}))},
            "e", {}));
      } else if (r.Coin() && !dst.named_exports.empty()) {
        std::string_view exp =
            dst.named_exports[r.Index(dst.named_exports.size())];
        src.mod->body.push_back(mk::Try(
            t, {mk::ExprStmt(t, mk::Member(t, mk::Id(t, ns), exp))}, "e", {}));
      } else {
        src.mod->body.push_back(
            mk::Try(t,
                    {mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, "Object"),
                                                    "keys", {mk::Id(t, ns)}))},
                    "e", {}));
      }
      b.Invalidate();
      ctx.detail = "added deferred namespace import";
      return true;
    }

    case GraphOp::kReexport: {
      ModuleInfo& mid = js_mods[r.Index(js_mods.size())];
      ModuleInfo* dst_ptr =
          &js_mods[named_indices[r.Index(named_indices.size())]];
      if (dst_ptr == &mid && named_indices.size() >= 2) {
        for (size_t idx : named_indices) {
          if (&js_mods[idx] != &mid) {
            dst_ptr = &js_mods[idx];
            break;
          }
        }
      }
      EnsureExportsOnModule(t, r, dst_ptr, "re_src");
      std::string rel =
          RelativeModuleSpecifier(mid.mod->name, dst_ptr->mod->name);
      std::string_view alias = FreshExportName(t, "re", mid);
      Statement* exp_stmt = nullptr;
      if (r.Coin() && !dst_ptr->named_exports.empty()) {
        std::string_view orig =
            dst_ptr->named_exports[r.Index(dst_ptr->named_exports.size())];
        exp_stmt =
            mk::ExportNamed(t, nullptr, {mk::ExportSpec(t, orig, alias)}, rel);
      } else {
        exp_stmt = mk::ExportAll(t, alias, rel);
      }
      mid.mod->body.push_back(exp_stmt);
      b.Invalidate();
      ctx.detail = "added re-export";
      return true;
    }

    case GraphOp::kLiveBinding: {
      ModuleInfo& dst = js_mods[named_indices[r.Index(named_indices.size())]];
      size_t src_idx = r.Index(js_mods.size());
      ModuleInfo& src = js_mods[src_idx];
      std::string_view live_var = FreshExportName(t, "live_v", dst);
      std::string_view live_fn = FreshExportName(t, "live_inc", dst);
      dst.mod->body.push_back(
          mk::ExportNamed(t, mk::Let(t, live_var, mk::Num(t, 0))));
      Statement* update = mk::ExprStmt(
          t,
          mk::Assign(t, mk::Id(t, live_var),
                     mk::Binary(t, BinaryOp::kAdd,
                                mk::Binary(t, BinaryOp::kBitOr,
                                           mk::Id(t, live_var), mk::Num(t, 0)),
                                mk::Num(t, 1))));
      dst.mod->body.push_back(mk::ExportNamed(
          t, mk::FunctionDecl(t, live_fn, {},
                              {update, mk::Return(t, mk::Id(t, live_var))})));

      std::string rel = RelativeModuleSpecifier(src.mod->name, dst.mod->name);
      // Re-inspect `src` when src == dst so fresh local alias avoids live_var.
      ModuleInfo src_latest = &src == &dst ? InspectModule(b, src.mod) : src;
      std::string_view local_v = FreshLocalName(t, "lv", src_latest);
      src_latest.bound_names.insert(local_v);
      std::string_view local_f = FreshLocalName(t, "lf", src_latest);
      InsertImportAtTop(
          src.mod,
          mk::ImportDecl(t,
                         {mk::ImportSpec(t, ImportSpecifierKind::kNamed,
                                         local_v, live_var),
                          mk::ImportSpec(t, ImportSpecifierKind::kNamed,
                                         local_f, live_fn)},
                         rel));
      std::string_view loop_i = FreshLocalName(t, "li", src_latest);
      Statement* hot_loop = mk::CountedLoop(
          t, loop_i, mk::Num(t, 20),
          mk::Block(t, {mk::ExprStmt(t, mk::Call(t, mk::Id(t, local_f), {})),
                        mk::ExprStmt(t, mk::Id(t, local_v))}));
      src.mod->body.push_back(mk::Try(t, {hot_loop}, "e", {}));
      b.Invalidate();
      ctx.detail = "added live binding update loop";
      return true;
    }

    case GraphOp::kDynamicImport: {
      ModuleInfo& src = js_mods[r.Index(js_mods.size())];
      const ModuleInfo* dst_info = nullptr;
      std::string spec_str;
      if (!named_indices.empty() && r.Coin()) {
        dst_info = &js_mods[named_indices[r.Index(named_indices.size())]];
        spec_str = RelativeModuleSpecifier(src.mod->name, dst_info->mod->name);
      } else {
        spec_str = "data:text/javascript,export const dyn = 1;";
      }
      Expression* imp =
          mk::DynImport(t, mk::Str(t, spec_str), nullptr,
                        /*is_defer=*/r.Index(3) == 0, /*is_source=*/false);
      std::string_view res_name = FreshLocalName(t, "dyn_ns", src);
      if (r.Coin()) {
        Expression* guarded = mk::CallMethod(
            t, imp, "catch", {mk::ArrowExpr(t, {}, mk::Object(t, {}))});
        src.mod->body.push_back(mk::Let(t, res_name, mk::Await(t, guarded)));
        Expression* probe =
            dst_info != nullptr && !dst_info->fn_exports.empty()
                ? static_cast<Expression*>(mk::CallMethod(
                      t, mk::Id(t, res_name),
                      dst_info
                          ->fn_exports[r.Index(dst_info->fn_exports.size())],
                      {mk::Num(t, 1)}))
                : mk::CallMethod(t, mk::Id(t, "Object"), "keys",
                                 {mk::Id(t, res_name)});
        src.mod->body.push_back(mk::Try(t, {mk::ExprStmt(t, probe)}, "e", {}));
      } else {
        src.mod->body.push_back(
            mk::Let(t, res_name,
                    mk::CallMethod(t, imp, "catch",
                                   {mk::ArrowExpr(t, {}, mk::Undefined(t))})));
      }
      b.Invalidate();
      ctx.detail = "added dynamic import edge";
      return true;
    }

    case GraphOp::kImportMeta: {
      ModuleInfo& src = js_mods[r.Index(js_mods.size())];
      std::string_view meta_v = FreshLocalName(t, "meta", src);
      src.mod->body.push_back(mk::Let(t, meta_v, mk::ImportMeta(t)));
      src.mod->body.push_back(
          mk::Try(t,
                  {mk::ExprStmt(t, mk::Member(t, mk::Id(t, meta_v), "url")),
                   mk::ExprStmt(
                       t, mk::Assign(t, mk::Member(t, mk::Id(t, meta_v), "tag"),
                                     mk::Num(t, 1)))},
                  "e", {}));
      b.Invalidate();
      ctx.detail = "added import.meta access";
      return true;
    }

    case GraphOp::kJsonImport: {
      ModuleInfo& src = js_mods[r.Index(js_mods.size())];
      BundleModule* json_mod = nullptr;
      if (!raw_json_mods.empty() &&
          (root->modules.size() >= max_mods || r.Coin())) {
        json_mod = raw_json_mods[r.Index(raw_json_mods.size())];
      } else {
        std::string_view jname = FreshBundleFileName(t, "data_", ".json");
        json_mod = mk::RawBundleMod(
            t, jname, "{\"v\":1,\"items\":[1,2,3],\"nested\":{\"ok\":true}}\n");
        size_t pos = IndexBeforeEntrypoints(root);
        root->modules.insert(
            root->modules.begin() + static_cast<std::ptrdiff_t>(pos), json_mod);
      }
      std::string rel = RelativeModuleSpecifier(src.mod->name, json_mod->name);
      std::string_view j_local = FreshLocalName(t, "json_data", src);
      InsertImportAtTop(
          src.mod,
          mk::ImportDecl(
              t, {mk::ImportSpec(t, ImportSpecifierKind::kDefault, j_local)},
              rel, ImportPhase::kEvaluation,
              {mk::ImportAttr(t, "type", "json")}));
      src.mod->body.push_back(
          mk::Try(t, {mk::ExprStmt(t, mk::Member(t, mk::Id(t, j_local), "v"))},
                  "e", {}));
      b.Invalidate();
      ctx.detail = "added JSON module import";
      return true;
    }
  }
  return false;
}

}  // namespace redline
