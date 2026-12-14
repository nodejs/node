// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/core/known_keys.h"

#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "experimental/redline/base/json_parser.h"
#include "experimental/redline/core/tunable.h"

namespace redline {

using namespace fast;  // NOLINT(build/namespaces)

REDLINE_TUNABLE(kKnownKeysMaxClassDepth, "codegen.known_keys.max_class_depth",
                8, 0, 64,
                "most superclasses whose members count as known keys of a "
                "class and of its instances");
REDLINE_TUNABLE(kKnownKeysMaxModuleDepth, "codegen.known_keys.max_module_depth",
                8, 0, 64,
                "most module re-export hops followed when deriving keys and "
                "types");
REDLINE_TUNABLE(kKnownKeysMaxJsonBytes, "codegen.known_keys.max_json_bytes",
                4096, 0, 65536,
                "most bytes parsed from a raw JSON module to derive keys");
REDLINE_TUNABLE(kKnownKeysMaxJsonKeys, "codegen.known_keys.max_json_keys", 64,
                0, 1024, "most top-level keys extracted from a JSON module");

namespace {

enum class LookupStatus : uint8_t {
  kNotFound,
  kFound,
  kAmbiguous,
};

struct ModuleExportEntry {
  enum class Kind : uint8_t {
    kDefaultDecl,
    kLocalBinding,
    kReexportNamed,
    kReexportNamespace,
  };
  Kind kind = Kind::kLocalBinding;
  const fast::Node* decl_node = nullptr;
  const fast::Binding* local_binding = nullptr;
  const fast::BundleModule* reexport_mod = nullptr;
  std::string_view reexport_local;
};

struct ModuleExports {
  std::vector<std::pair<std::string_view, ModuleExportEntry>> explicit_list;
  absl::flat_hash_map<std::string_view, size_t> explicit_index;
  std::vector<const fast::BundleModule*> star_sources;
  bool is_json_raw = false;
  JsType json_type = JsType::kUnknown;
  bool keys_computed = false;
  std::vector<KnownKey> cached_keys;
};

using LookupKey = std::pair<const fast::BundleModule*, std::string_view>;

struct CachedLookup {
  LookupStatus status = LookupStatus::kNotFound;
  ResolvedExport resolved;
  bool truncated = false;
};

struct LookupState {
  absl::flat_hash_set<LookupKey> active;
  absl::flat_hash_map<LookupKey, CachedLookup> query_memo;
};

}  // namespace

struct ModuleIndex {
  bool paths_built = false;
  absl::flat_hash_map<std::string, const fast::BundleModule*> by_path;
  absl::flat_hash_map<const fast::BundleModule*, std::string> dir_prefix;
  // Node-based map keeps `ModuleExports` references valid across insertions.
  std::unordered_map<const fast::BundleModule*, ModuleExports> exports;
  absl::flat_hash_map<LookupKey, CachedLookup> lookup_cache;
  absl::flat_hash_map<const fast::Binding*, std::optional<ResolvedExport>>
      import_cache;
  absl::flat_hash_set<const fast::Binding*> resolving_imports;
};

void ModuleIndexDeleter::operator()(ModuleIndex* index) const { delete index; }

std::unique_ptr<ModuleIndex, ModuleIndexDeleter> NewModuleIndex() {
  return std::unique_ptr<ModuleIndex, ModuleIndexDeleter>(new ModuleIndex());
}

namespace {

// The number of parameters before a rest parameter, capped at
// `Builder::kMaxRecordedParameters`.
int Arity(const FunctionData* fn) {
  if (fn == nullptr) {
    return -1;
  }
  int n = 0;
  for (const Expression* param : fn->params) {
    if (param->Is<RestElement>() ||
        static_cast<size_t>(n) >= Builder::kMaxRecordedParameters) {
      break;
    }
    n++;
  }
  return n;
}

// Adds the keys of the `this.<name> = value` statements at the top level of
// the body of `fn`.
void AddThisStores(Tree* tree, const FunctionData* fn, bool on_instance,
                   std::vector<KnownKey>* keys, const Environment* env) {
  if (fn == nullptr || fn->body == nullptr) {
    return;
  }
  for (const Statement* statement : fn->body->body) {
    const auto* expression = statement->As<ExpressionStatement>();
    if (expression == nullptr) {
      continue;
    }
    const auto* assign = expression->expression->As<AssignmentExpression>();
    if (assign == nullptr || assign->op != AssignOp::kAssign) {
      continue;
    }
    const auto* member = assign->left->As<MemberExpression>();
    if (member == nullptr || !member->object->Is<ThisExpression>()) {
      continue;
    }
    std::string_view name = KeyName(tree, member->property, member->computed);
    if (!name.empty()) {
      AddKnownKey(keys, {name, Builder::GuessType(assign->right, env), -1,
                         on_instance});
    }
  }
}

// The class that `binding` names, or nullptr.
const ClassData* ClassOfBinding(const Binding* binding) {
  Node* declaration = binding->declaration;
  if (declaration == nullptr) {
    return nullptr;
  }
  if (auto* cls = declaration->As<ClassDeclaration>()) {
    return cls;
  }
  if (auto* cls = declaration->As<ClassExpression>()) {
    return cls;
  }
  if (auto* declarator = declaration->As<VariableDeclarator>()) {
    if (declarator->target == binding->identifier &&
        declarator->init != nullptr) {
      return declarator->init->As<ClassExpression>();
    }
  }
  return nullptr;
}

// Adds the keys of `cls` and of its superclasses that the program declares.
// The keys of a subclass replace the keys of its superclasses.
void AddClassChainKeys(Builder& builder, const ClassData* cls,
                       std::vector<KnownKey>* keys) {
  for (int depth = 0;
       cls != nullptr && depth <= kKnownKeysMaxClassDepth.AsInt(); depth++) {
    std::vector<KnownKey> own;
    AddClassKeys(builder.tree(), cls->body, &own, builder.env());
    for (const KnownKey& key : own) {
      bool shadowed = false;
      for (const KnownKey& known : *keys) {
        shadowed = shadowed || (known.name == key.name &&
                                known.on_instance == key.on_instance);
      }
      if (!shadowed) {
        keys->push_back(key);
      }
    }
    const auto* super_name = cls->super_class != nullptr
                                 ? cls->super_class->As<Identifier>()
                                 : nullptr;
    const Binding* super_binding = super_name != nullptr
                                       ? builder.scopes().BindingOf(super_name)
                                       : nullptr;
    cls = super_binding != nullptr ? ClassOfBinding(super_binding) : nullptr;
  }
}

std::optional<std::string> NormalizeModulePath(std::string_view path) {
  std::vector<std::string_view> parts;
  size_t i = 0;
  while (i < path.size()) {
    while (i < path.size() && path[i] == '/') {
      i++;
    }
    const size_t start = i;
    while (i < path.size() && path[i] != '/') {
      i++;
    }
    if (i == start) {
      continue;
    }
    std::string_view seg = path.substr(start, i - start);
    if (seg == ".") {
      continue;
    }
    if (seg == "..") {
      if (parts.empty()) {
        return std::nullopt;
      }
      parts.pop_back();
      continue;
    }
    parts.push_back(seg);
  }
  std::string out;
  for (size_t j = 0; j < parts.size(); j++) {
    if (j > 0) {
      out.push_back('/');
    }
    out.append(parts[j]);
  }
  return out;
}

std::string_view ExportNameText(const Expression* expr,
                                bool* is_interned = nullptr) {
  if (expr == nullptr) {
    return {};
  }
  if (const auto* id = expr->As<Identifier>()) {
    if (is_interned != nullptr) {
      *is_interned = true;
    }
    return id->name;
  }
  if (const auto* lit = expr->As<StringLiteral>()) {
    if (is_interned != nullptr) {
      *is_interned = false;
    }
    return lit->value;
  }
  return {};
}

const FunctionData* FunctionDataOf(const Binding* binding) {
  if (binding == nullptr || binding->declaration == nullptr) {
    return nullptr;
  }
  const Node* decl = binding->declaration;
  if (const auto* declarator = decl->As<VariableDeclarator>()) {
    if (declarator->target != binding->identifier ||
        declarator->init == nullptr) {
      return nullptr;
    }
    decl = declarator->init;
  }
  return AsFunctionData(decl);
}

JsType InferJsonValueType(const JsonValue& val) {
  switch (val.type()) {
    case JsonValue::Type::kNull:
      return JsType::kNullish;
    case JsonValue::Type::kBool:
      return JsType::kBoolean;
    case JsonValue::Type::kNumber:
      return JsType::kNumber;
    case JsonValue::Type::kString:
      return JsType::kString;
    case JsonValue::Type::kArray:
      return JsType::kArray;
    case JsonValue::Type::kObject:
      return JsType::kObject;
  }
  return JsType::kUnknown;
}

JsType InferRawJsonModuleType(std::string_view raw) {
  size_t i = 0;
  while (i < raw.size() && (raw[i] == ' ' || raw[i] == '\t' || raw[i] == '\n' ||
                            raw[i] == '\r')) {
    i++;
  }
  if (i >= raw.size()) {
    return JsType::kUnknown;
  }
  const char ch = raw[i];
  if (ch == '{') {
    return JsType::kObject;
  }
  if (ch == '[') {
    return JsType::kArray;
  }
  if (ch == '"') {
    return JsType::kString;
  }
  if (ch == 't' || ch == 'f') {
    return JsType::kBoolean;
  }
  if (ch == 'n') {
    return JsType::kNullish;
  }
  if ((ch >= '0' && ch <= '9') || ch == '-') {
    return JsType::kNumber;
  }
  return JsType::kUnknown;
}

void AddJsonObjectKeys(Tree* tree, std::string_view raw_json,
                       std::vector<KnownKey>* keys) {
  const size_t max_bytes = static_cast<size_t>(kKnownKeysMaxJsonBytes.AsInt());
  const size_t max_keys = static_cast<size_t>(kKnownKeysMaxJsonKeys.AsInt());
  if (raw_json.empty() || raw_json.size() > max_bytes || max_keys == 0) {
    return;
  }
  JsonValue parsed;
  std::string error;
  if (!JsonValue::Parse(raw_json, &parsed, &error) || !parsed.is_object()) {
    return;
  }
  size_t count = 0;
  for (const auto& [member_name, member_val] : parsed.as_object()) {
    if (member_name.empty()) {
      continue;
    }
    AddKnownKey(keys, {tree->Intern(member_name),
                       InferJsonValueType(member_val), -1, false});
    if (++count >= max_keys) {
      break;
    }
  }
}

bool SameExportTarget(const ResolvedExport& a, const ResolvedExport& b) {
  return a.module == b.module && a.binding == b.binding &&
         a.declaration == b.declaration && a.is_namespace == b.is_namespace;
}

void EnsureModulePaths(Builder& builder) {
  ModuleIndex& idx = builder.module_index();
  if (idx.paths_built) {
    return;
  }
  idx.paths_built = true;
  const Program* root = builder.root();
  if (root == nullptr || !root->is_bundle()) {
    return;
  }
  for (const BundleModule* mod : root->modules) {
    if (mod->part_kind == BundlePartKind::kScript || mod->name.empty()) {
      continue;
    }
    if (std::optional<std::string> norm = NormalizeModulePath(mod->name);
        norm.has_value() && !norm->empty()) {
      idx.by_path.try_emplace(std::move(*norm), mod);
    }
    size_t slash = mod->name.rfind('/');
    if (slash != std::string_view::npos) {
      idx.dir_prefix.emplace(mod, std::string(mod->name.substr(0, slash + 1)));
    }
  }
}

ModuleExports& GetModuleExports(Builder& builder, const BundleModule* mod) {
  ModuleIndex& idx = builder.module_index();
  auto it = idx.exports.find(mod);
  if (it != idx.exports.end()) {
    return it->second;
  }
  ModuleExports& me = idx.exports[mod];
  if (mod->part_kind == BundlePartKind::kRawModule) {
    if (mod->name.ends_with(".json")) {
      me.is_json_raw = true;
      me.json_type = InferRawJsonModuleType(mod->raw_text);
    }
    return me;
  }
  Tree* tree = builder.tree();
  auto add_explicit = [&](std::string_view name, bool is_interned,
                          ModuleExportEntry entry) {
    if (name.empty()) {
      return;
    }
    auto eit = me.explicit_index.find(name);
    if (eit != me.explicit_index.end()) {
      me.explicit_list[eit->second].second = entry;
      return;
    }
    std::string_view stable = is_interned ? name : tree->Intern(name);
    me.explicit_index.emplace(stable, me.explicit_list.size());
    me.explicit_list.emplace_back(stable, entry);
  };

  for (const Statement* stmt : mod->body) {
    if (stmt == nullptr) {
      continue;
    }
    if (const auto* exp_def = stmt->As<ExportDefaultDeclaration>()) {
      ModuleExportEntry entry;
      entry.kind = ModuleExportEntry::Kind::kDefaultDecl;
      entry.decl_node = exp_def->declaration;
      add_explicit("default", /*is_interned=*/true, entry);
      continue;
    }
    if (const auto* exp_named = stmt->As<ExportNamedDeclaration>()) {
      if (exp_named->declaration != nullptr) {
        if (const auto* vd =
                exp_named->declaration->As<VariableDeclaration>()) {
          for (VariableDeclarator* d : vd->declarations) {
            std::vector<Identifier*> ids;
            CollectBoundIdentifiers(d->target, &ids);
            for (const Identifier* id : ids) {
              ModuleExportEntry entry;
              entry.kind = ModuleExportEntry::Kind::kLocalBinding;
              entry.local_binding = builder.scopes().BindingOf(id);
              add_explicit(id->name, /*is_interned=*/true, entry);
            }
          }
        } else if (const auto* fn =
                       exp_named->declaration->As<FunctionDeclaration>();
                   fn != nullptr && fn->name != nullptr) {
          ModuleExportEntry entry;
          entry.kind = ModuleExportEntry::Kind::kLocalBinding;
          entry.local_binding = builder.scopes().BindingOf(fn->name);
          add_explicit(fn->name->name, /*is_interned=*/true, entry);
        } else if (const auto* cls =
                       exp_named->declaration->As<ClassDeclaration>();
                   cls != nullptr && cls->name != nullptr) {
          ModuleExportEntry entry;
          entry.kind = ModuleExportEntry::Kind::kLocalBinding;
          entry.local_binding = builder.scopes().BindingOf(cls->name);
          add_explicit(cls->name->name, /*is_interned=*/true, entry);
        }
        continue;
      }
      if (exp_named->source == nullptr) {
        for (const ExportSpecifier* spec : exp_named->specifiers) {
          bool is_interned = false;
          const std::string_view exported = ExportNameText(
              spec->exported != nullptr ? spec->exported : spec->local,
              &is_interned);
          const auto* local_id =
              spec->local != nullptr ? spec->local->As<Identifier>() : nullptr;
          ModuleExportEntry entry;
          entry.kind = ModuleExportEntry::Kind::kLocalBinding;
          entry.local_binding = local_id != nullptr
                                    ? builder.scopes().BindingOf(local_id)
                                    : nullptr;
          add_explicit(exported, is_interned, entry);
        }
      } else {
        const BundleModule* sub =
            ResolveBundleModule(builder, mod, exp_named->source->value);
        for (const ExportSpecifier* spec : exp_named->specifiers) {
          bool exp_interned = false;
          const std::string_view exported = ExportNameText(
              spec->exported != nullptr ? spec->exported : spec->local,
              &exp_interned);
          bool loc_interned = false;
          std::string_view local_name =
              ExportNameText(spec->local, &loc_interned);
          ModuleExportEntry entry;
          entry.kind = ModuleExportEntry::Kind::kReexportNamed;
          entry.reexport_mod = sub;
          entry.reexport_local = (!local_name.empty() && !loc_interned)
                                     ? tree->Intern(local_name)
                                     : local_name;
          add_explicit(exported, exp_interned, entry);
        }
      }
      continue;
    }
    if (const auto* exp_all = stmt->As<ExportAllDeclaration>()) {
      const BundleModule* sub =
          exp_all->source != nullptr
              ? ResolveBundleModule(builder, mod, exp_all->source->value)
              : nullptr;
      if (exp_all->exported != nullptr) {
        bool is_interned = false;
        const std::string_view exported =
            ExportNameText(exp_all->exported, &is_interned);
        ModuleExportEntry entry;
        entry.kind = ModuleExportEntry::Kind::kReexportNamespace;
        entry.decl_node = exp_all;
        entry.reexport_mod = sub;
        add_explicit(exported, is_interned, entry);
      } else if (sub != nullptr) {
        me.star_sources.push_back(sub);
      }
    }
  }
  return me;
}

LookupStatus LookupExportInModule(Builder& builder, const BundleModule* mod,
                                  std::string_view export_name,
                                  LookupState* state, int depth,
                                  ResolvedExport* out, bool* truncated);

bool ResolveImportedExportInternal(Builder& builder, const Binding* binding,
                                   LookupState* state, ResolvedExport* out,
                                   int depth, bool* truncated);

// Resolves a local `binding` (possibly another `kImport`) exported by `mod`.
bool ResolveLocalExportTarget(Builder& builder, const BundleModule* mod,
                              const Binding* target_binding, LookupState* state,
                              int depth, ResolvedExport* out, bool* truncated) {
  if (target_binding == nullptr) {
    out->module = mod;
    return true;
  }
  if (target_binding->kind == BindingKind::kImport) {
    if (ResolveImportedExportInternal(builder, target_binding, state, out,
                                      depth + 1, truncated)) {
      return true;
    }
    out->module = mod;
    out->binding = target_binding;
    return true;
  }
  out->module = mod;
  out->binding = target_binding;
  out->declaration = target_binding->declaration;
  out->type = builder.GuessType(target_binding, depth + 1);
  if (const FunctionData* fn = FunctionDataOf(target_binding)) {
    out->arity = Arity(fn);
  }
  return true;
}

LookupStatus ResolveExportEntry(Builder& builder, const BundleModule* mod,
                                const ModuleExportEntry& entry,
                                LookupState* state, int depth,
                                ResolvedExport* out, bool* truncated) {
  switch (entry.kind) {
    case ModuleExportEntry::Kind::kDefaultDecl: {
      const Node* decl_node = entry.decl_node;
      if (decl_node == nullptr) {
        return LookupStatus::kNotFound;
      }
      if (const auto* fn = decl_node->As<FunctionDeclaration>()) {
        out->module = mod;
        out->binding = fn->name != nullptr
                           ? builder.scopes().BindingOf(fn->name)
                           : nullptr;
        out->declaration = fn;
        out->type = JsType::kFunction;
        out->arity = Arity(fn);
        return LookupStatus::kFound;
      }
      if (const auto* cls = decl_node->As<ClassDeclaration>()) {
        out->module = mod;
        out->binding = cls->name != nullptr
                           ? builder.scopes().BindingOf(cls->name)
                           : nullptr;
        out->declaration = cls;
        out->type = JsType::kClass;
        return LookupStatus::kFound;
      }
      if (decl_node->IsExpression()) {
        const auto* expr = decl_node->Cast<Expression>();
        out->module = mod;
        out->declaration = expr;
        out->type = builder.GuessExpressionType(expr, depth + 1);
        if (const FunctionData* fn_data = AsFunctionData(expr)) {
          out->arity = Arity(fn_data);
        }
        return LookupStatus::kFound;
      }
      return LookupStatus::kNotFound;
    }
    case ModuleExportEntry::Kind::kLocalBinding:
      return ResolveLocalExportTarget(builder, mod, entry.local_binding, state,
                                      depth, out, truncated)
                 ? LookupStatus::kFound
                 : LookupStatus::kNotFound;
    case ModuleExportEntry::Kind::kReexportNamed:
      if (entry.reexport_mod == nullptr || entry.reexport_local.empty()) {
        return LookupStatus::kNotFound;
      }
      return LookupExportInModule(builder, entry.reexport_mod,
                                  entry.reexport_local, state, depth + 1, out,
                                  truncated);
    case ModuleExportEntry::Kind::kReexportNamespace:
      out->module = entry.reexport_mod;
      out->declaration = entry.decl_node;
      out->type = JsType::kObject;
      out->is_namespace = true;
      return LookupStatus::kFound;
  }
  return LookupStatus::kNotFound;
}

LookupStatus LookupExportInModule(Builder& builder, const BundleModule* mod,
                                  std::string_view export_name,
                                  LookupState* state, int depth,
                                  ResolvedExport* out, bool* truncated) {
  if (mod == nullptr || export_name.empty()) {
    return LookupStatus::kNotFound;
  }
  ModuleIndex& idx = builder.module_index();
  const LookupKey key{mod, export_name};
  if (auto cit = idx.lookup_cache.find(key); cit != idx.lookup_cache.end()) {
    *out = cit->second.resolved;
    return cit->second.status;
  }
  if (state->active.contains(key)) {
    *truncated = true;
    return LookupStatus::kNotFound;
  }
  if (auto qit = state->query_memo.find(key); qit != state->query_memo.end()) {
    *truncated = *truncated || qit->second.truncated;
    *out = qit->second.resolved;
    return qit->second.status;
  }
  if (depth > kKnownKeysMaxModuleDepth.AsInt()) {
    *truncated = true;
    return LookupStatus::kNotFound;
  }

  state->active.insert(key);
  bool local_truncated = false;
  LookupStatus status = LookupStatus::kNotFound;
  ResolvedExport resolved;

  const ModuleExports& me = GetModuleExports(builder, mod);
  if (me.is_json_raw) {
    if (export_name == "default") {
      resolved.module = mod;
      resolved.type = me.json_type;
      status = LookupStatus::kFound;
    }
  } else if (auto it = me.explicit_index.find(export_name);
             it != me.explicit_index.end()) {
    status =
        ResolveExportEntry(builder, mod, me.explicit_list[it->second].second,
                           state, depth, &resolved, &local_truncated);
  } else if (export_name != "default") {
    // `export * from "..."` forwards named exports other than `default`.
    bool found = false;
    ResolvedExport match;
    for (const BundleModule* sub : me.star_sources) {
      ResolvedExport cand;
      const LookupStatus st = LookupExportInModule(
          builder, sub, export_name, state, depth + 1, &cand, &local_truncated);
      if (st == LookupStatus::kNotFound) {
        continue;
      }
      if (st == LookupStatus::kAmbiguous) {
        status = LookupStatus::kAmbiguous;
        found = false;
        break;
      }
      if (!found) {
        match = cand;
        found = true;
      } else if (!SameExportTarget(match, cand)) {
        status = LookupStatus::kAmbiguous;
        found = false;
        break;
      }
    }
    if (found) {
      resolved = match;
      status = LookupStatus::kFound;
    }
  }

  state->active.erase(key);
  if (status != LookupStatus::kFound) {
    resolved = ResolvedExport();
  }
  CachedLookup entry{status, resolved, local_truncated};
  state->query_memo.insert_or_assign(key, entry);
  if (!local_truncated) {
    idx.lookup_cache.try_emplace(key, entry);
  } else {
    *truncated = true;
  }
  *out = resolved;
  return status;
}

bool ResolveImportedExportInternal(Builder& builder, const Binding* binding,
                                   LookupState* state, ResolvedExport* out,
                                   int depth, bool* truncated) {
  if (binding == nullptr || out == nullptr ||
      binding->kind != BindingKind::kImport ||
      binding->declaration == nullptr) {
    return false;
  }
  *out = ResolvedExport();
  ModuleIndex& idx = builder.module_index();
  if (auto cit = idx.import_cache.find(binding);
      cit != idx.import_cache.end()) {
    if (!cit->second.has_value()) {
      return false;
    }
    *out = *cit->second;
    return true;
  }
  if (!idx.resolving_imports.insert(binding).second) {
    *truncated = true;
    return false;
  }
  if (depth > kKnownKeysMaxModuleDepth.AsInt()) {
    idx.resolving_imports.erase(binding);
    *truncated = true;
    return false;
  }

  bool local_truncated = false;
  auto finish = [&](bool ok) {
    idx.resolving_imports.erase(binding);
    if (!local_truncated) {
      if (ok) {
        idx.import_cache.try_emplace(binding, *out);
      } else {
        idx.import_cache.try_emplace(binding, std::nullopt);
      }
    } else {
      *truncated = true;
    }
    return ok;
  };

  const auto* spec = binding->declaration->As<ImportSpecifier>();
  if (spec == nullptr) {
    return finish(false);
  }
  Node* parent = builder.ParentOf(binding->declaration);
  const auto* decl =
      parent != nullptr ? parent->As<ImportDeclaration>() : nullptr;
  if (decl == nullptr || decl->source == nullptr ||
      decl->phase == ImportPhase::kSource) {
    return finish(false);
  }
  const BundleModule* from_mod = EnclosingBundleModule(builder, decl);
  const BundleModule* target_mod =
      ResolveBundleModule(builder, from_mod, decl->source->value);
  if (target_mod == nullptr) {
    return finish(false);
  }
  if (spec->spec_kind == ImportSpecifierKind::kNamespace) {
    out->module = target_mod;
    out->type = JsType::kObject;
    out->is_namespace = true;
    return finish(true);
  }
  std::string_view lookup_name;
  if (spec->spec_kind == ImportSpecifierKind::kDefault) {
    lookup_name = "default";
  } else {
    lookup_name = ExportNameText(spec->imported);
    if (lookup_name.empty() && spec->local != nullptr) {
      lookup_name = spec->local->name;
    }
  }
  if (LookupExportInModule(builder, target_mod, lookup_name, state, depth, out,
                           &local_truncated) != LookupStatus::kFound) {
    *out = ResolvedExport();
    return finish(false);
  }
  return finish(true);
}

void AppendModuleExportKeys(Builder& builder, const BundleModule* mod,
                            std::vector<KnownKey>* keys) {
  if (mod == nullptr) {
    return;
  }
  ModuleExports& me = GetModuleExports(builder, mod);
  if (!me.keys_computed) {
    me.cached_keys.clear();
    if (me.is_json_raw) {
      me.cached_keys.push_back({"default", me.json_type, -1, false});
    } else {
      const int max_depth = kKnownKeysMaxModuleDepth.AsInt();
      // Collect candidate star-exported names iteratively with one visited set
      // so cyclic or deep `export *` graphs stay linear.
      absl::flat_hash_set<std::string_view> own_explicit;
      own_explicit.reserve(me.explicit_list.size());
      for (const auto& [name, entry] : me.explicit_list) {
        own_explicit.insert(name);
      }

      struct StarCandidate {
        const BundleModule* source_mod = nullptr;
        int dist = 0;
        bool multi_source = false;
      };
      std::vector<std::string_view> star_order;
      absl::flat_hash_map<std::string_view, StarCandidate> star_candidates;
      absl::flat_hash_set<const BundleModule*> visited_mods;
      std::vector<std::pair<const BundleModule*, int>> queue;
      visited_mods.insert(mod);
      queue.emplace_back(mod, 0);
      for (size_t qi = 0; qi < queue.size(); ++qi) {
        const BundleModule* cur = queue[qi].first;
        const int dist = queue[qi].second;
        const ModuleExports& cur_me = GetModuleExports(builder, cur);
        if (cur != mod && !cur_me.is_json_raw) {
          for (const auto& [name, entry] : cur_me.explicit_list) {
            if (name == "default" || own_explicit.contains(name)) {
              continue;
            }
            auto [sit, inserted] = star_candidates.try_emplace(
                name, StarCandidate{cur, dist, false});
            if (inserted) {
              star_order.push_back(name);
            } else if (sit->second.source_mod != cur) {
              sit->second.multi_source = true;
            }
          }
        }
        if (dist < max_depth) {
          for (const BundleModule* sub : cur_me.star_sources) {
            if (visited_mods.insert(sub).second) {
              queue.emplace_back(sub, dist + 1);
            }
          }
        }
      }

      me.cached_keys.reserve(me.explicit_list.size() + star_order.size());
      LookupState state;
      for (const auto& [name, entry] : me.explicit_list) {
        ResolvedExport resolved;
        bool truncated = false;
        const LookupStatus st = LookupExportInModule(builder, mod, name, &state,
                                                     0, &resolved, &truncated);
        if (st != LookupStatus::kAmbiguous) {
          me.cached_keys.push_back(
              {name, resolved.type, resolved.arity, false});
        }
      }
      for (std::string_view name : star_order) {
        const StarCandidate& cand = star_candidates.at(name);
        ResolvedExport resolved;
        bool truncated = false;
        // Resolve unique defining modules directly, and run full ambiguity
        // checking only when multiple reachable modules export `name`.
        const LookupStatus st =
            cand.multi_source
                ? LookupExportInModule(builder, mod, name, &state, 0, &resolved,
                                       &truncated)
                : LookupExportInModule(builder, cand.source_mod, name, &state,
                                       cand.dist, &resolved, &truncated);
        if (st == LookupStatus::kFound) {
          me.cached_keys.push_back(
              {name, resolved.type, resolved.arity, false});
        }
      }
    }
    me.keys_computed = true;
  }
  if (keys->empty()) {
    keys->insert(keys->end(), me.cached_keys.begin(), me.cached_keys.end());
    return;
  }
  absl::flat_hash_map<std::string_view, size_t> existing;
  existing.reserve(keys->size());
  for (size_t i = 0; i < keys->size(); ++i) {
    if (!(*keys)[i].on_instance) {
      existing.try_emplace((*keys)[i].name, i);
    }
  }
  for (const KnownKey& k : me.cached_keys) {
    auto [it, inserted] = existing.try_emplace(k.name, keys->size());
    if (inserted) {
      keys->push_back(k);
    } else {
      (*keys)[it->second] = k;
    }
  }
}

}  // namespace

std::string_view KeyName(Tree* tree, const Expression* key, bool computed) {
  if (key == nullptr) {
    return {};
  }
  if (const auto* id = key->As<Identifier>()) {
    return computed ? std::string_view() : id->name;
  }
  if (const auto* text = key->As<StringLiteral>()) {
    return tree->Intern(text->value);
  }
  if (const auto* number = key->As<NumericLiteral>()) {
    const double value = number->value;
    // Integers only: they are the names that the printer and the parser
    // agree on without a number-to-string conversion.
    if (value >= 0 && value < 1e15 && value == std::floor(value)) {
      return tree->Intern(std::to_string(static_cast<int64_t>(value)));
    }
  }
  return {};
}

void AddKnownKey(std::vector<KnownKey>* keys, const KnownKey& key) {
  for (KnownKey& known : *keys) {
    if (known.name == key.name && known.on_instance == key.on_instance) {
      known.type = key.type;
      known.arity = key.arity;
      return;
    }
  }
  keys->push_back(key);
}

void AddObjectLiteralKeys(Tree* tree, const ObjectExpression* object,
                          std::vector<KnownKey>* keys, const Environment* env) {
  for (const Node* node : object->properties) {
    const auto* property = node->As<Property>();
    if (property == nullptr) {
      continue;  // a spread
    }
    std::string_view name = KeyName(tree, property->key, property->computed);
    // `__proto__: v` sets the prototype and makes no property.
    if (name.empty() || (name == "__proto__" && !property->computed)) {
      continue;
    }
    if (property->method) {
      AddKnownKey(keys,
                  {name, JsType::kFunction,
                   Arity(property->value->As<FunctionExpression>()), false});
    } else if (property->property_kind != PropertyKind::kInit) {
      AddKnownKey(keys, {name, JsType::kUnknown, -1, false});
    } else {
      AddKnownKey(keys,
                  {name, Builder::GuessType(property->value, env), -1, false});
    }
  }
}

void AddClassKeys(Tree* tree, const ClassBody* body,
                  std::vector<KnownKey>* keys, const Environment* env) {
  for (const Node* member : body->members) {
    if (const auto* field = member->As<PropertyDefinition>()) {
      std::string_view name = KeyName(tree, field->key, field->computed);
      if (!name.empty()) {
        // A field without an initializer holds undefined.
        AddKnownKey(keys, {name,
                           field->value != nullptr
                               ? Builder::GuessType(field->value, env)
                               : JsType::kNullish,
                           -1, !field->is_static});
      }
      continue;
    }
    const auto* method = member->As<MethodDefinition>();
    if (method == nullptr) {
      continue;  // a static block
    }
    if (method->method_kind == MethodKind::kConstructor) {
      AddThisStores(tree, method->value, true, keys, env);
      continue;
    }
    std::string_view name = KeyName(tree, method->key, method->computed);
    if (name.empty()) {
      continue;
    }
    if (method->method_kind == MethodKind::kMethod) {
      AddKnownKey(keys, {name, JsType::kFunction, Arity(method->value),
                         !method->is_static});
    } else {
      AddKnownKey(keys, {name, JsType::kUnknown, -1, !method->is_static});
    }
  }
}

void AddInstanceKeys(const std::vector<KnownKey>& class_keys,
                     std::vector<KnownKey>* keys) {
  for (const KnownKey& key : class_keys) {
    if (key.on_instance) {
      KnownKey own = key;
      own.on_instance = false;
      AddKnownKey(keys, own);
    }
  }
}

const BundleModule* ResolveBundleModule(Builder& builder,
                                        const BundleModule* from,
                                        std::string_view specifier) {
  if (specifier.empty() || specifier.starts_with('/') ||
      specifier.find(':') != std::string_view::npos) {
    return nullptr;
  }
  EnsureModulePaths(builder);
  const ModuleIndex& idx = builder.module_index();
  if (idx.by_path.empty()) {
    return nullptr;
  }
  std::string combined;
  if (from != nullptr) {
    if (auto dit = idx.dir_prefix.find(from); dit != idx.dir_prefix.end()) {
      combined = dit->second;
    }
  }
  combined.append(specifier);
  std::optional<std::string> target_path = NormalizeModulePath(combined);
  if (!target_path.has_value() || target_path->empty()) {
    return nullptr;
  }
  auto it = idx.by_path.find(*target_path);
  return it != idx.by_path.end() ? it->second : nullptr;
}

const BundleModule* EnclosingBundleModule(Builder& builder, const Node* node) {
  for (Node* n = const_cast<Node*>(node); n != nullptr;
       n = builder.ParentOf(n)) {
    if (auto* mod = n->As<BundleModule>()) {
      return mod;
    }
  }
  return nullptr;
}

bool ResolveImportedExport(Builder& builder, const Binding* binding,
                           ResolvedExport* out, int depth) {
  LookupState state;
  bool truncated = false;
  return ResolveImportedExportInternal(builder, binding, &state, out, depth,
                                       &truncated);
}

const ImportExpression* UnwrapDynamicImport(const Expression* expr) {
  const auto* aw = expr != nullptr ? expr->As<AwaitExpression>() : nullptr;
  if (aw == nullptr || aw->argument == nullptr) {
    return nullptr;
  }
  if (const auto* imp = aw->argument->As<ImportExpression>()) {
    return imp;
  }
  const auto* call = aw->argument->As<CallExpression>();
  if (call == nullptr || call->callee == nullptr) {
    return nullptr;
  }
  const auto* member = call->callee->As<MemberExpression>();
  if (member == nullptr || member->computed || member->object == nullptr ||
      member->property == nullptr) {
    return nullptr;
  }
  const auto* prop = member->property->As<Identifier>();
  if (prop == nullptr || (prop->name != "catch" && prop->name != "finally")) {
    return nullptr;
  }
  return member->object->As<ImportExpression>();
}

void DeriveKnownKeys(Builder& builder, const Binding* binding,
                     std::vector<KnownKey>* keys, int depth) {
  if (binding == nullptr || depth > kKnownKeysMaxModuleDepth.AsInt()) {
    return;
  }
  Tree* tree = builder.tree();
  bool is_namespace = false;
  if (binding->kind == BindingKind::kImport) {
    if (binding->declaration != nullptr) {
      if (const auto* spec = binding->declaration->As<ImportSpecifier>();
          spec != nullptr &&
          spec->spec_kind == ImportSpecifierKind::kNamespace) {
        is_namespace = true;
      }
    }
    ResolvedExport resolved;
    if (ResolveImportedExport(builder, binding, &resolved, depth)) {
      if (resolved.is_namespace) {
        is_namespace = true;
        if (resolved.module != nullptr) {
          AppendModuleExportKeys(builder, resolved.module, keys);
        }
      } else if (resolved.module != nullptr &&
                 resolved.module->part_kind == BundlePartKind::kRawModule &&
                 resolved.module->name.ends_with(".json")) {
        AddJsonObjectKeys(tree, resolved.module->raw_text, keys);
      } else if (resolved.binding != nullptr) {
        DeriveKnownKeys(builder, resolved.binding, keys, depth + 1);
      } else if (resolved.declaration != nullptr) {
        if (const auto* obj = resolved.declaration->As<ObjectExpression>()) {
          AddObjectLiteralKeys(tree, obj, keys, builder.env());
        } else if (const auto* cls = AsClassData(resolved.declaration)) {
          AddClassChainKeys(builder, cls, keys);
        }
      }
    }
  } else if (const ClassData* cls = ClassOfBinding(binding)) {
    AddClassChainKeys(builder, cls, keys);
  } else if (binding->declaration != nullptr) {
    const auto* declarator = binding->declaration->As<VariableDeclarator>();
    const Expression* init =
        declarator != nullptr && declarator->target == binding->identifier
            ? declarator->init
            : nullptr;
    if (init != nullptr) {
      if (const auto* object = init->As<ObjectExpression>()) {
        AddObjectLiteralKeys(tree, object, keys, builder.env());
      } else if (const ImportExpression* imp = UnwrapDynamicImport(init);
                 imp != nullptr && !imp->is_source) {
        is_namespace = true;
        if (imp->source != nullptr && imp->source->Is<StringLiteral>()) {
          const BundleModule* from_mod =
              EnclosingBundleModule(builder, declarator);
          const BundleModule* target_mod = ResolveBundleModule(
              builder, from_mod, imp->source->Cast<StringLiteral>()->value);
          if (target_mod != nullptr) {
            AppendModuleExportKeys(builder, target_mod, keys);
          }
        }
      } else if (const auto* construct = init->As<NewExpression>()) {
        const auto* callee = construct->callee->As<Identifier>();
        const Binding* target =
            callee != nullptr ? builder.scopes().BindingOf(callee) : nullptr;
        if (target != nullptr) {
          if (const ClassData* target_class = ClassOfBinding(target)) {
            std::vector<KnownKey> class_keys;
            AddClassChainKeys(builder, target_class, &class_keys);
            AddInstanceKeys(class_keys, keys);
          } else if (target->declaration != nullptr) {
            // A constructor function: its `this.x = v` stores.
            AddThisStores(tree, target->declaration->As<FunctionDeclaration>(),
                          false, keys, builder.env());
          }
        }
      }
    }
  }
  // Module namespace objects reject property writes, so skip the store scan to
  // keep exported function keys and arities intact.
  if (is_namespace) {
    return;
  }
  // The stores `binding.p = v` anywhere in the program.
  for (Identifier* reference : binding->references) {
    Node* parent = builder.ParentOf(reference);
    auto* member = parent != nullptr ? parent->As<MemberExpression>() : nullptr;
    if (member == nullptr || member->object != reference) {
      continue;
    }
    Node* grandparent = builder.ParentOf(member);
    auto* assign = grandparent != nullptr
                       ? grandparent->As<AssignmentExpression>()
                       : nullptr;
    if (assign == nullptr || assign->left != member) {
      continue;
    }
    std::string_view name = KeyName(tree, member->property, member->computed);
    if (!name.empty()) {
      AddKnownKey(keys, {name,
                         assign->op == AssignOp::kAssign
                             ? builder.GuessExpressionType(assign->right)
                             : JsType::kUnknown,
                         -1, false});
    }
  }
}

}  // namespace redline
