// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "experimental/redline/base/log.h"
#include "experimental/redline/core/ast_builder.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/fast/ast.h"
#include "experimental/redline/mutators/wasm_drive_helpers.h"
#include "experimental/redline/mutators/wasm_js_drive_internal.h"
#include "experimental/redline/wasm/typing.h"

namespace redline {

namespace {

using fast::AssignmentExpression;
using fast::AssignOp;
using fast::BlockStatement;
using fast::BundleModule;
using fast::ConditionalExpression;
using fast::DoWhileStatement;
using fast::Expression;
using fast::ExpressionStatement;
using fast::ForInStatement;
using fast::ForOfStatement;
using fast::ForStatement;
using fast::Identifier;
using fast::IfStatement;
using fast::LabeledStatement;
using fast::MemberExpression;
using fast::NewExpression;
using fast::Node;
using fast::Program;
using fast::Statement;
using fast::StringLiteral;
using fast::SwitchCase;
using fast::SwitchStatement;
using fast::Tree;
using fast::TryStatement;
using fast::UnaryOp;
using fast::VariableDeclaration;
using fast::VariableDeclarator;
using fast::WasmBytesLiteral;
using fast::WhileStatement;
using fast::WithStatement;
using wasm_drive::BuiltImportObject;
using wasm_drive::CollectWasmProgramStats;
using wasm_drive::CompileOptionsInfo;
using wasm_drive::CrossLinkOptions;
using wasm_drive::CrossLinkWasmProvider;
using wasm_drive::DetectCompileOptions;
using wasm_drive::IfFunctionGuard;
using wasm_drive::IsInsideWorkerCallback;
using wasm_drive::MakeSafeExportsVar;
using wasm_drive::MatchWasmProvidersWithEpochCheck;
using wasm_drive::MaybeGcStmt;
using wasm_drive::OwnPropAccess;
using wasm_drive::TargetBinding;
using wasm_drive::WasmProgramStats;
using wasm_js_drive::BindExportedFunctions;
using wasm_js_drive::BoundFuncExport;
using wasm_js_drive::BuildRuntimeImports;
using wasm_js_drive::CaptureExportedRefGlobals;
using wasm_js_drive::CollectExportedFunctions;
using wasm_js_drive::DriveState;
using wasm_js_drive::EmitFreshInstance;
using wasm_js_drive::EmitGcObjectJsOps;
using wasm_js_drive::GcChance;
using wasm_js_drive::ImportBuildOptions;
using wasm_js_drive::MakeCallFnStmt;
using wasm_js_drive::MaxExports;
using wasm_js_drive::MaxProgramModules;
using wasm_js_drive::PickPreferredCallable;

REDLINE_TUNABLE(kCrossLinkWasmToWasmChance,
                "mutators.WasmJsDrive.cross_link_wasm_to_wasm_chance", 0.75,
                0.0, 1.0,
                "probability to link matching imports to Wasm exports");
REDLINE_TUNABLE(kCrossLinkJsFuncChance,
                "mutators.WasmJsDrive.cross_link_js_func_chance", 0.65, 0.0,
                1.0, "probability to forward imports to visible JS functions");
REDLINE_TUNABLE(kCrossLinkCallableShapeChance,
                "mutators.WasmJsDrive.cross_link_callable_shape_chance", 0.45,
                0.0, 1.0,
                "probability to wrap JS imports with special callable shapes");
REDLINE_TUNABLE(
    kEvilImportChance, "mutators.WasmJsDrive.evil_import_chance", 0.45, 0.0,
    1.0, "probability to return evil boundary or coercion values from imports");
REDLINE_TUNABLE(kCrossLinkWarmupCalls,
                "mutators.WasmJsDrive.cross_link_warmup_calls", 3, 1, 16,
                "warmup call count for driven Wasm exports in cross-link mode");
REDLINE_TUNABLE(kCrossLinkMaxProviders,
                "mutators.WasmJsDrive.max_cross_link_providers", 3, 1, 8,
                "maximum provider modules inspected per cross-link mutation");
REDLINE_TUNABLE(kCrossLinkMaxCloneBytes,
                "mutators.WasmJsDrive.cross_link_max_clone_bytes", 16384, 64,
                131072,
                "maximum byte size cloned for fallback provider literals");
REDLINE_TUNABLE(kCrossLinkMaxDepth, "mutators.WasmJsDrive.cross_link_max_depth",
                2, 1, 8, "maximum call depth inside cross-link JS wrappers");
REDLINE_TUNABLE(kCrossLinkCallBudget,
                "mutators.WasmJsDrive.cross_link_call_budget", 32, 1, 1024,
                "maximum forwarded calls across cross-link JS wrappers");

enum class VarFactKind : uint8_t {
  kNone = 0,
  kRawBytes,
  kBytesVar,
  kModuleVar,
  kInstanceVar,
  kExportsVar,
  kExportAlias,
};

struct VarFact {
  VarFactKind kind = VarFactKind::kNone;
  const WasmBytesLiteral* lit = nullptr;
  std::string export_name;
};

struct RecordedAlias {
  std::string_view var_name;
  const WasmBytesLiteral* lit = nullptr;
  std::string export_name;
};

struct RecordedExportsVar {
  std::string_view var_name;
  const WasmBytesLiteral* lit = nullptr;
};

struct RecordedBytesVar {
  std::string_view var_name;
  const WasmBytesLiteral* lit = nullptr;
};

bool IsMemberNamed(const MemberExpression* mem, std::string_view prop) {
  return mem != nullptr && !mem->computed && mem->property != nullptr &&
         mem->property->Is<Identifier>() &&
         mem->property->Cast<Identifier>()->name == prop;
}

bool IsIdentifierNamed(const Expression* expr, std::string_view name) {
  return expr != nullptr && expr->Is<Identifier>() &&
         expr->Cast<Identifier>()->name == name;
}

bool IsWebAssemblyNew(const NewExpression* nw, std::string_view member_name) {
  if (nw == nullptr || nw->callee == nullptr) {
    return false;
  }
  const auto* mem = nw->callee->As<MemberExpression>();
  return IsMemberNamed(mem, member_name) &&
         IsIdentifierNamed(mem->object, "WebAssembly");
}

bool ExtractMemberPropName(const MemberExpression* mem, std::string* out) {
  if (mem == nullptr || mem->property == nullptr || out == nullptr) {
    return false;
  }
  if (!mem->computed) {
    if (const auto* id = mem->property->As<Identifier>()) {
      *out = std::string(id->name);
      return true;
    }
    return false;
  }
  if (const auto* str = mem->property->As<StringLiteral>()) {
    *out = str->value;
    return true;
  }
  return false;
}

VarFact ClassifyWasmChainExpr(
    const Expression* expr,
    const absl::flat_hash_map<std::string_view, VarFact>& facts) {
  if (expr == nullptr) {
    return {};
  }
  if (const auto* ch = expr->As<fast::ChainExpression>()) {
    return ClassifyWasmChainExpr(ch->expression, facts);
  }
  if (const auto* lit = expr->As<WasmBytesLiteral>()) {
    if (lit->bytes.size() >= wasm::kWasmHeaderSize) {
      return VarFact{VarFactKind::kRawBytes, lit, {}};
    }
    return {};
  }
  if (const auto* id = expr->As<Identifier>()) {
    auto it = facts.find(id->name);
    if (it != facts.end()) {
      return it->second;
    }
    return {};
  }
  if (const auto* cond = expr->As<ConditionalExpression>()) {
    VarFact cf = ClassifyWasmChainExpr(cond->consequent, facts);
    if (cf.kind == VarFactKind::kExportAlias) {
      return cf;
    }
    return {};
  }
  if (const auto* nw = expr->As<NewExpression>()) {
    if (IsIdentifierNamed(nw->callee, "Uint8Array") && !nw->arguments.empty()) {
      VarFact arg0 = ClassifyWasmChainExpr(nw->arguments[0], facts);
      if (arg0.kind == VarFactKind::kRawBytes) {
        return VarFact{VarFactKind::kBytesVar, arg0.lit, {}};
      }
      return {};
    }
    if (IsWebAssemblyNew(nw, "Module") && !nw->arguments.empty()) {
      VarFact arg0 = ClassifyWasmChainExpr(nw->arguments[0], facts);
      if (arg0.kind == VarFactKind::kBytesVar ||
          arg0.kind == VarFactKind::kRawBytes) {
        return VarFact{VarFactKind::kModuleVar, arg0.lit, {}};
      }
      return {};
    }
    if (IsWebAssemblyNew(nw, "Instance") && !nw->arguments.empty()) {
      VarFact arg0 = ClassifyWasmChainExpr(nw->arguments[0], facts);
      if (arg0.kind == VarFactKind::kModuleVar) {
        return VarFact{VarFactKind::kInstanceVar, arg0.lit, {}};
      }
      return {};
    }
    return {};
  }
  if (const auto* mem = expr->As<MemberExpression>()) {
    VarFact obj_fact = ClassifyWasmChainExpr(mem->object, facts);
    if (obj_fact.kind == VarFactKind::kInstanceVar &&
        IsMemberNamed(mem, "exports")) {
      return VarFact{VarFactKind::kExportsVar, obj_fact.lit, {}};
    }
    if (obj_fact.kind == VarFactKind::kExportsVar) {
      std::string prop;
      if (ExtractMemberPropName(mem, &prop)) {
        return VarFact{VarFactKind::kExportAlias, obj_fact.lit,
                       std::move(prop)};
      }
    }
    return {};
  }
  return {};
}

class WasmBindingTracer {
 public:
  WasmBindingTracer(const Builder::Slot& stop_slot,
                    const absl::flat_hash_set<std::string_view>& visible_names)
      : stop_slot_(stop_slot), visible_names_(visible_names) {}

  void TraceRoot(const Program* root) {
    if (root == nullptr) {
      return;
    }
    if (root->is_bundle()) {
      for (const BundleModule* bm : root->modules) {
        if (bm != nullptr && !stopped_) {
          ScanList(bm, bm->body);
        }
      }
      return;
    }
    ScanList(root, root->body);
  }

  // Deterministic snapshots filtered against bindings visible at the slot.
  std::vector<RecordedAlias> VisibleAliases() const {
    std::vector<RecordedAlias> out;
    for (std::string_view name : ordered_vars_) {
      if (!visible_names_.contains(name)) {
        continue;
      }
      auto it = facts_.find(name);
      if (it != facts_.end() && it->second.kind == VarFactKind::kExportAlias &&
          it->second.lit != nullptr) {
        out.push_back(
            RecordedAlias{name, it->second.lit, it->second.export_name});
      }
    }
    return out;
  }

  std::vector<RecordedExportsVar> VisibleExportsVars() const {
    std::vector<RecordedExportsVar> out;
    for (std::string_view name : ordered_vars_) {
      if (!visible_names_.contains(name)) {
        continue;
      }
      auto it = facts_.find(name);
      if (it != facts_.end() && it->second.kind == VarFactKind::kExportsVar &&
          it->second.lit != nullptr) {
        out.push_back(RecordedExportsVar{name, it->second.lit});
      }
    }
    return out;
  }

  std::vector<RecordedBytesVar> VisibleBytesVars() const {
    std::vector<RecordedBytesVar> out;
    for (std::string_view name : ordered_vars_) {
      if (!visible_names_.contains(name)) {
        continue;
      }
      auto it = facts_.find(name);
      if (it != facts_.end() && it->second.kind == VarFactKind::kBytesVar &&
          it->second.lit != nullptr) {
        out.push_back(RecordedBytesVar{name, it->second.lit});
      }
    }
    return out;
  }

 private:
  void RecordVar(std::string_view name, const Expression* rhs) {
    VarFact fact = ClassifyWasmChainExpr(rhs, facts_);
    if (fact.kind == VarFactKind::kNone) {
      facts_.erase(name);
      return;
    }
    if (!facts_.contains(name)) {
      ordered_vars_.push_back(name);
    }
    facts_[name] = std::move(fact);
  }

  void ScanExprForAssigns(const Expression* expr) {
    if (expr == nullptr) {
      return;
    }
    if (const auto* assign = expr->As<AssignmentExpression>()) {
      if (assign->op == AssignOp::kAssign && assign->left != nullptr &&
          assign->left->Is<Identifier>()) {
        RecordVar(assign->left->Cast<Identifier>()->name, assign->right);
      }
    }
  }

  void ScanStmt(const Statement* stmt) {
    if (stmt == nullptr || stopped_) {
      return;
    }
    if (const auto* vd = stmt->As<VariableDeclaration>()) {
      for (const VariableDeclarator* decl : vd->declarations) {
        if (decl != nullptr && decl->target != nullptr &&
            decl->target->Is<Identifier>()) {
          RecordVar(decl->target->Cast<Identifier>()->name, decl->init);
        }
      }
      return;
    }
    if (const auto* es = stmt->As<ExpressionStatement>()) {
      ScanExprForAssigns(es->expression);
      return;
    }
    if (const auto* blk = stmt->As<BlockStatement>()) {
      ScanList(blk, blk->body);
      return;
    }
    if (const auto* tr = stmt->As<TryStatement>()) {
      if (tr->block != nullptr) {
        ScanList(tr->block, tr->block->body);
      }
      if (!stopped_ && tr->handler != nullptr && tr->handler->body != nullptr) {
        ScanList(tr->handler->body, tr->handler->body->body);
      }
      if (!stopped_ && tr->finalizer != nullptr) {
        ScanList(tr->finalizer, tr->finalizer->body);
      }
      return;
    }
    if (const auto* ifs = stmt->As<IfStatement>()) {
      ScanStmt(ifs->consequent);
      ScanStmt(ifs->alternate);
      return;
    }
    if (const auto* sw = stmt->As<SwitchStatement>()) {
      for (const SwitchCase* sc : sw->cases) {
        if (sc != nullptr && !stopped_) {
          ScanList(sc, sc->consequent);
        }
      }
      return;
    }
    if (const auto* lbl = stmt->As<LabeledStatement>()) {
      ScanStmt(lbl->body);
      return;
    }
    if (const auto* wh = stmt->As<WhileStatement>()) {
      ScanStmt(wh->body);
      return;
    }
    if (const auto* dwh = stmt->As<DoWhileStatement>()) {
      ScanStmt(dwh->body);
      return;
    }
    if (const auto* fr = stmt->As<ForStatement>()) {
      if (const auto* iv = fr->init != nullptr
                               ? fr->init->As<VariableDeclaration>()
                               : nullptr) {
        ScanStmt(iv);
      }
      ScanStmt(fr->body);
      return;
    }
    if (const auto* fi = stmt->As<ForInStatement>()) {
      ScanStmt(fi->body);
      return;
    }
    if (const auto* fo = stmt->As<ForOfStatement>()) {
      ScanStmt(fo->body);
      return;
    }
    if (const auto* wi = stmt->As<WithStatement>()) {
      ScanStmt(wi->body);
      return;
    }
  }

  void ScanList(const Node* owner, const std::vector<Statement*>& list) {
    if (stopped_) {
      return;
    }
    const bool at_stop_owner = (owner == stop_slot_.owner);
    const size_t limit =
        at_stop_owner ? std::min(stop_slot_.index, list.size()) : list.size();
    for (size_t i = 0; i < limit && !stopped_; ++i) {
      ScanStmt(list[i]);
    }
    if (at_stop_owner) {
      stopped_ = true;
    }
  }

  Builder::Slot stop_slot_;
  const absl::flat_hash_set<std::string_view>& visible_names_;
  absl::flat_hash_map<std::string_view, VarFact> facts_;
  std::vector<std::string_view> ordered_vars_;
  bool stopped_ = false;
};

}  // namespace

namespace wasm_js_drive {

bool EmitCrossLinkMode(DriveState& ds, const TargetBinding& binding,
                       const CompileOptionsInfo& compile_opts,
                       std::vector<Statement*>* out, std::string* detail) {
  Tree* t = ds.tree();
  Random& r = ds.rng();

  std::shared_ptr<const wasm::ModuleAnalysis> m2_analysis =
      wasm::AnalyzeModule(binding.lit->bytes);
  if (m2_analysis == nullptr) {
    return false;
  }

  const bool has_runtime_func_imports = std::ranges::any_of(
      m2_analysis->imports, [&](const wasm::ImportInfo& imp) {
        return imp.kind == wasm::ImportExportKind::kFunction &&
               !compile_opts.IsCompileTimeImport(imp, *m2_analysis);
      });
  if (!has_runtime_func_imports) {
    return false;
  }

  const std::vector<Variable> visible = ds.b.VisibleAtSlot(binding.insert_slot);
  absl::flat_hash_set<std::string_view> visible_names;
  for (const Variable& v : visible) {
    visible_names.insert(v.name);
  }

  WasmBindingTracer tracer(binding.insert_slot, visible_names);
  tracer.TraceRoot(ds.b.root());
  const std::vector<RecordedAlias> visible_aliases = tracer.VisibleAliases();
  const std::vector<RecordedExportsVar> visible_exports =
      tracer.VisibleExportsVars();
  const std::vector<RecordedBytesVar> visible_bytes = tracer.VisibleBytesVars();

  absl::flat_hash_set<std::string_view> wasm_var_names;
  for (const RecordedAlias& a : visible_aliases) {
    wasm_var_names.insert(a.var_name);
  }
  for (const RecordedExportsVar& e : visible_exports) {
    wasm_var_names.insert(e.var_name);
  }
  for (const RecordedBytesVar& bv : visible_bytes) {
    wasm_var_names.insert(bv.var_name);
  }

  // Collect candidate provider literals in program order.
  std::vector<Node*> all_lits = ds.b.Collect([&ds](Node* n) {
    return n->Is<WasmBytesLiteral>() &&
           n->Cast<WasmBytesLiteral>()->bytes.size() >= wasm::kWasmHeaderSize &&
           !IsInsideWorkerCallback(ds.b, n);
  });
  std::vector<const WasmBytesLiteral*> other_lits;
  for (Node* n : all_lits) {
    const auto* lit = n->Cast<WasmBytesLiteral>();
    if (lit != binding.lit) {
      other_lits.push_back(lit);
    }
  }

  const WasmProgramStats stats = CollectWasmProgramStats(ds.b);
  int remaining_helpers =
      std::min(1, std::max(0, MaxProgramModules() -
                                  static_cast<int>(stats.module_literals)));

  CrossLinkOptions cl_opts;
  cl_opts.enabled = true;
  cl_opts.wasm_to_wasm_chance = kCrossLinkWasmToWasmChance();
  cl_opts.js_func_chance = kCrossLinkJsFuncChance();
  cl_opts.callable_shape_chance = kCrossLinkCallableShapeChance();
  cl_opts.evil_import_chance = kEvilImportChance();
  cl_opts.max_depth = kCrossLinkMaxDepth.AsInt();
  cl_opts.call_budget = kCrossLinkCallBudget.AsInt();
  cl_opts.remaining_helper_modules = &remaining_helpers;

  // Cascade (a): match other Wasm modules first by `canonical_id` in one epoch.
  int fallback_instances_built = 0;
  const size_t max_providers =
      static_cast<size_t>(kCrossLinkMaxProviders.AsInt());
  size_t inspected = 0;
  for (const WasmBytesLiteral* m1_lit : other_lits) {
    if (inspected >= max_providers) {
      break;
    }
    ++inspected;
    std::shared_ptr<const wasm::ModuleAnalysis> m1_analysis =
        wasm::AnalyzeModule(m1_lit->bytes);
    if (m1_analysis == nullptr) {
      continue;
    }
    std::vector<CrossLinkWasmProvider> matched;
    const bool match_ok = MatchWasmProvidersWithEpochCheck(
        m1_lit->bytes, &m1_analysis, binding.lit->bytes, &m2_analysis,
        "__m1exp__", &matched);
    if (m2_analysis == nullptr) {
      return false;
    }
    if (!match_ok || matched.empty() || m1_analysis == nullptr) {
      continue;
    }

    bool found_live_binding = false;
    for (const RecordedAlias& alias : visible_aliases) {
      if (alias.lit != m1_lit) {
        continue;
      }
      for (const CrossLinkWasmProvider& mp : matched) {
        if (mp.export_name == alias.export_name) {
          CrossLinkWasmProvider p;
          p.canonical_id = mp.canonical_id;
          p.epoch = mp.epoch;
          p.var_name = std::string(alias.var_name);
          p.is_alias = true;
          cl_opts.wasm_providers.push_back(std::move(p));
          found_live_binding = true;
        }
      }
    }
    for (const RecordedExportsVar& ev : visible_exports) {
      if (ev.lit != m1_lit) {
        continue;
      }
      for (const CrossLinkWasmProvider& mp : matched) {
        CrossLinkWasmProvider p = mp;
        p.var_name = std::string(ev.var_name);
        p.is_alias = false;
        cl_opts.wasm_providers.push_back(std::move(p));
        found_live_binding = true;
      }
    }

    if (!found_live_binding && fallback_instances_built < 1) {
      std::string_view m1_bytes_var;
      for (const RecordedBytesVar& bv : visible_bytes) {
        if (bv.lit == m1_lit) {
          m1_bytes_var = bv.var_name;
          break;
        }
      }
      if (m1_bytes_var.empty() &&
          m1_lit->bytes.size() <=
              static_cast<size_t>(kCrossLinkMaxCloneBytes.AsInt()) &&
          remaining_helpers > 0) {
        remaining_helpers -= 1;
        m1_bytes_var = ds.b.FreshName("wcb");
        out->push_back(mk::Const(t, m1_bytes_var,
                                 mk::New(t, mk::Id(t, "Uint8Array"),
                                         {mk::WasmBytes(t, m1_lit->bytes)})));
      }
      if (!m1_bytes_var.empty()) {
        ++fallback_instances_built;
        const CompileOptionsInfo co1 = DetectCompileOptions(*m1_analysis);
        DriveState ds1{ds.b, *m1_analysis, ds.numbers, ds.natives, {}, {}, {}};
        BuiltImportObject imp1 = BuildRuntimeImports(ds1, co1, {});
        out->insert(out->end(), imp1.setup_stmts.begin(),
                    imp1.setup_stmts.end());
        std::string_view m1_mod;
        std::string_view m1_exp_raw;
        EmitFreshInstance(ds1, m1_bytes_var, co1, false, imp1.import_obj_var,
                          &m1_mod, &m1_exp_raw, out);
        std::string_view m1_exp = MakeSafeExportsVar(ds.b, m1_exp_raw, out);
        for (const CrossLinkWasmProvider& mp : matched) {
          CrossLinkWasmProvider p = mp;
          p.var_name = std::string(m1_exp);
          p.is_alias = false;
          cl_opts.wasm_providers.push_back(std::move(p));
        }
      }
    }
  }

  // Drop stale providers before checking the self-link fallback.
  const uint64_t m2_epoch_after_providers = m2_analysis->epoch();
  std::erase_if(cl_opts.wasm_providers, [&](const CrossLinkWasmProvider& p) {
    return p.epoch != m2_epoch_after_providers;
  });

  // Self-link fallback: build one baseline instance of M2 if no other module
  // supplied a matching export.
  if (cl_opts.wasm_providers.empty() && !binding.bytes_var.empty()) {
    std::vector<CrossLinkWasmProvider> self_matched;
    std::shared_ptr<const wasm::ModuleAnalysis> m2_copy = m2_analysis;
    const bool self_ok = MatchWasmProvidersWithEpochCheck(
        binding.lit->bytes, &m2_copy, binding.lit->bytes, &m2_analysis,
        "__self__", &self_matched);
    if (m2_analysis == nullptr) {
      return false;
    }
    if (self_ok && !self_matched.empty()) {
      DriveState ds_self{ds.b, *m2_analysis, ds.numbers, ds.natives,
                         {},   {},           {}};
      BuiltImportObject imp_self =
          BuildRuntimeImports(ds_self, compile_opts, {});
      out->insert(out->end(), imp_self.setup_stmts.begin(),
                  imp_self.setup_stmts.end());
      std::string_view self_mod;
      std::string_view self_exp_raw;
      EmitFreshInstance(ds_self, binding.bytes_var, compile_opts, false,
                        imp_self.import_obj_var, &self_mod, &self_exp_raw, out);
      std::string_view self_exp = MakeSafeExportsVar(ds.b, self_exp_raw, out);
      for (const CrossLinkWasmProvider& mp : self_matched) {
        CrossLinkWasmProvider p = mp;
        p.var_name = std::string(self_exp);
        p.is_alias = false;
        cl_opts.wasm_providers.push_back(std::move(p));
      }
    }
  }

  // Cascade (b): collect visible top-level JS functions (`fct2`).
  // Function-scoped drivers skip JS function forwarding so repeated calls
  // cannot re-instantiate exponentially past per-snippet depth counters.
  if (binding.insert_slot.owner != nullptr &&
      ds.b.EnclosingFunction(binding.insert_slot.owner) == nullptr) {
    for (const Variable& v : visible) {
      if (v.binding != nullptr && v.type == JsType::kFunction &&
          !wasm_var_names.contains(v.name) && v.name != binding.bytes_var &&
          v.name != binding.existing_exports_var) {
        cl_opts.visible_js_funcs.push_back(v.name);
      }
    }
  }

  if (!m2_analysis->memories.empty()) {
    cl_opts.grow_memory_var = ds.b.FreshName("wclMem");
    out->push_back(mk::Let(t, cl_opts.grow_memory_var, mk::Null(t)));
  }
  if (!m2_analysis->tables.empty()) {
    cl_opts.grow_table_var = ds.b.FreshName("wclTab");
    out->push_back(mk::Let(t, cl_opts.grow_table_var, mk::Null(t)));
  }

  DriveState cl_ds{ds.b, *m2_analysis, ds.numbers, ds.natives, {}, {}, {}};
  ImportBuildOptions imp_opts;
  imp_opts.cross_link = &cl_opts;
  BuiltImportObject imp = BuildRuntimeImports(cl_ds, compile_opts, imp_opts);
  out->insert(out->end(), imp.setup_stmts.begin(), imp.setup_stmts.end());

  if (!cl_opts.grow_memory_var.empty() && !imp.shared_memories.empty()) {
    out->push_back(mk::ExprStmt(
        t, mk::Assign(t, mk::Id(t, cl_opts.grow_memory_var),
                      mk::Id(t, imp.shared_memories[0].var_name))));
  }
  if (!cl_opts.grow_table_var.empty() && !imp.shared_tables.empty()) {
    out->push_back(
        mk::ExprStmt(t, mk::Assign(t, mk::Id(t, cl_opts.grow_table_var),
                                   mk::Id(t, imp.shared_tables[0].var_name))));
  }

  std::string_view mod_var;
  std::string_view exports_var;
  EmitFreshInstance(cl_ds, binding.bytes_var, compile_opts,
                    /*force_extra_builtins=*/false, imp.import_obj_var,
                    &mod_var, &exports_var, out);
  std::string_view safe_exp = MakeSafeExportsVar(ds.b, exports_var, out);

  if (!cl_opts.grow_memory_var.empty()) {
    for (const wasm::ExportInfo& exp : m2_analysis->exports) {
      if (exp.kind == wasm::ImportExportKind::kMemory) {
        out->push_back(mk::If(
            t, mk::Unary(t, UnaryOp::kNot, mk::Id(t, cl_opts.grow_memory_var)),
            mk::Block(
                t, {mk::ExprStmt(
                       t, mk::Assign(t, mk::Id(t, cl_opts.grow_memory_var),
                                     OwnPropAccess(t, safe_exp, exp.name)))})));
        break;
      }
    }
  }
  if (!cl_opts.grow_table_var.empty()) {
    for (const wasm::ExportInfo& exp : m2_analysis->exports) {
      if (exp.kind == wasm::ImportExportKind::kTable) {
        out->push_back(mk::If(
            t, mk::Unary(t, UnaryOp::kNot, mk::Id(t, cl_opts.grow_table_var)),
            mk::Block(
                t, {mk::ExprStmt(
                       t, mk::Assign(t, mk::Id(t, cl_opts.grow_table_var),
                                     OwnPropAccess(t, safe_exp, exp.name)))})));
        break;
      }
    }
  }

  CaptureExportedRefGlobals(cl_ds, safe_exp, out);
  std::vector<BoundFuncExport> funcs = CollectExportedFunctions(*m2_analysis);
  BindExportedFunctions(cl_ds, safe_exp, &funcs, out);

  // Drive callable exports, favoring functions that can reach imports.
  std::vector<size_t> driven_indices;
  for (size_t i = 0; i < funcs.size(); ++i) {
    if (!cl_ds.IsCallableSignature(funcs[i].sig)) {
      continue;
    }
    const bool reaches_imp =
        funcs[i].func_index < m2_analysis->func_reaches_all.size() &&
        m2_analysis->func_reaches_all[funcs[i].func_index] != 0;
    if (reaches_imp) {
      driven_indices.push_back(i);
    }
  }
  for (size_t i = 0; i < funcs.size(); ++i) {
    if (!cl_ds.IsCallableSignature(funcs[i].sig)) {
      continue;
    }
    const bool reaches_imp =
        funcs[i].func_index < m2_analysis->func_reaches_all.size() &&
        m2_analysis->func_reaches_all[funcs[i].func_index] != 0;
    if (!reaches_imp) {
      driven_indices.push_back(i);
    }
  }

  size_t driven_count = 0;
  const size_t max_driven = static_cast<size_t>(MaxExports());
  for (size_t idx : driven_indices) {
    if (driven_count >= max_driven) {
      break;
    }
    const BoundFuncExport& bf = funcs[idx];
    std::vector<Statement*> steps;
    const int warm_calls = kCrossLinkWarmupCalls.AsInt();
    for (int c = 0; c < warm_calls; ++c) {
      steps.push_back(
          MakeCallFnStmt(cl_ds, bf.var_name, bf.sig, /*prefer_alt=*/c > 0));
    }
    if (cl_ds.natives && bf.is_defined && r.Coin()) {
      steps.push_back(mk::ExprStmt(
          t, mk::Native(t, "WasmTierUpFunction", {mk::Id(t, bf.var_name)})));
      steps.push_back(
          MakeCallFnStmt(cl_ds, bf.var_name, bf.sig, /*prefer_alt=*/true));
    }
    out->push_back(IfFunctionGuard(t, bf.var_name, std::move(steps)));
    ++driven_count;
  }

  if (driven_count == 0) {
    if (const BoundFuncExport* primary =
            PickPreferredCallable(cl_ds, funcs, /*prefer_import_reach=*/true,
                                  /*prefer_throw_reach=*/false)) {
      out->push_back(IfFunctionGuard(
          t, primary->var_name,
          {MakeCallFnStmt(cl_ds, primary->var_name, primary->sig)}));
      ++driven_count;
    }
  }

  EmitGcObjectJsOps(cl_ds, out);
  if (r.Chance(GcChance())) {
    out->push_back(MaybeGcStmt(cl_ds.b));
  }

  *detail = StringPrintf(
      "WasmJsDrive cross-link (%zu provider(s), %zu js fn(s), %zu export(s))",
      cl_opts.wasm_providers.size(), cl_opts.visible_js_funcs.size(),
      driven_count);
  return true;
}

}  // namespace wasm_js_drive
}  // namespace redline
