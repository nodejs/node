// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_EXPERIMENTAL_REDLINE_CORE_KNOWN_KEYS_H_
#define V8_EXPERIMENTAL_REDLINE_CORE_KNOWN_KEYS_H_

#include <memory>
#include <string_view>
#include <vector>

#include "experimental/redline/core/builder.h"

// The property keys that the program text gives a value: the keys of an
// object literal, the members of a class and the stores `x.p = v`. The
// Builder derives BindingInfo::keys with these functions, and generators
// record the keys of the values that they declare.
namespace redline {

class Environment;

// The name of a property key that is not computed or that is a literal: an
// identifier, a string or an integer. Empty for other keys, for example
// private names. Interns the name in `tree`.
std::string_view KeyName(fast::Tree* tree, const fast::Expression* key,
                         bool computed);
// Adds `key` to `keys`. A key that is already there takes the type of the
// later fact: the type of the last store is the type of the property.
void AddKnownKey(std::vector<KnownKey>* keys, const KnownKey& key);
// Adds the keys of an object literal.
void AddObjectLiteralKeys(fast::Tree* tree,
                          const fast::ObjectExpression* object,
                          std::vector<KnownKey>* keys,
                          const Environment* env = nullptr);
// Adds the public keys of a class: static keys, and the keys of its
// instances (on_instance), with the `this.x = v` stores of its constructor.
void AddClassKeys(fast::Tree* tree, const fast::ClassBody* body,
                  std::vector<KnownKey>* keys,
                  const Environment* env = nullptr);
// Adds to `keys` the keys of the instances of a class. These are the keys
// of `class_keys` that are on_instance. The copies are not on_instance.
void AddInstanceKeys(const std::vector<KnownKey>& class_keys,
                     std::vector<KnownKey>* keys);
// A resolved intra-bundle export target for an imported binding or re-export.
struct ResolvedExport {
  const fast::BundleModule* module = nullptr;
  const fast::Binding* binding = nullptr;
  const fast::Node* declaration = nullptr;
  JsType type = JsType::kUnknown;
  int arity = -1;
  bool is_namespace = false;
};

// Allocates an empty epoch-scoped module path, export, and import cache.
std::unique_ptr<ModuleIndex, ModuleIndexDeleter> NewModuleIndex();

// Resolves `specifier` relative to `from` against `builder.root()->modules`.
// Returns nullptr for URL specifiers or when no matching module exists.
const fast::BundleModule* ResolveBundleModule(Builder& builder,
                                              const fast::BundleModule* from,
                                              std::string_view specifier);

// The enclosing `BundleModule` of `node`, or nullptr outside bundles.
const fast::BundleModule* EnclosingBundleModule(Builder& builder,
                                                const fast::Node* node);

// Resolves a `BindingKind::kImport` binding within the bundle, with cycle and
// depth guards. Returns false when the target cannot be resolved.
bool ResolveImportedExport(Builder& builder, const fast::Binding* binding,
                           ResolvedExport* out, int depth = 0);

// Returns the underlying `ImportExpression` from `await import(...)` or a
// chained `.catch`/`.finally` wrapper, or nullptr otherwise.
const fast::ImportExpression* UnwrapDynamicImport(const fast::Expression* expr);

// The keys of the value of `binding`, derived from the program text. They
// come from its initializer (an object literal, a class or `new C(...)` of
// a known class), intra-bundle imports and exports, and stores `binding.p = v`.
void DeriveKnownKeys(Builder& builder, const fast::Binding* binding,
                     std::vector<KnownKey>* keys, int depth = 0);

}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_CORE_KNOWN_KEYS_H_
