// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/mutators/self_diff.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "experimental/redline/base/json_parser.h"
#include "experimental/redline/base/log.h"
#include "experimental/redline/core/ast_builder.h"
#include "experimental/redline/core/builder.h"
#include "experimental/redline/core/program.h"
#include "experimental/redline/core/random.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/fast/printer.h"

namespace redline {
namespace {

using fast::AssignOp;
using fast::BinaryOp;
using fast::Binding;
using fast::BindingKind;
using fast::Expression;
using fast::FunctionData;
using fast::Identifier;
using fast::LogicalOp;
using fast::Node;
using fast::NodeKind;
using fast::Scope;
using fast::ScopeAnalysis;
using fast::Statement;
using fast::Tree;
using fast::UnaryOp;
using fast::UpdateOp;

REDLINE_TUNABLE(kMaxCandidates, "selfdiff.max_candidates", 8, 1, 64,
                "most functions that one call of InsertSelfDiffHarness "
                "examines");
REDLINE_TUNABLE(kMaxBodyNodes, "selfdiff.max_body_nodes", 300, 1, 100000,
                "most AST nodes of a function and of the functions that it "
                "calls");
REDLINE_TUNABLE(kMaxLoops, "selfdiff.max_loops", 2, 0, 64,
                "most loops in a function and in the functions that it calls");
REDLINE_TUNABLE(kMaxLoopDepth, "selfdiff.max_loop_depth", 1, 0, 8,
                "largest nesting depth of the loops");
REDLINE_TUNABLE(kMaxLoopBound, "selfdiff.max_loop_bound", 1000, 1, 1000000,
                "largest literal limit of a counted loop");
REDLINE_TUNABLE(kMaxCalleeDepth, "selfdiff.max_callee_depth", 2, 0, 8,
                "largest depth of the calls to functions of the program");
REDLINE_TUNABLE(kMaxArgNodes, "selfdiff.max_arg_nodes", 40, 0, 1000,
                "most AST nodes of an argument list that the harness copies");
REDLINE_TUNABLE(kWarmupCalls, "selfdiff.warmup_calls", 2, 0, 100,
                "unoptimized calls between the reference run and the "
                "optimization request");
REDLINE_TUNABLE(kMaxCompareDepth, "selfdiff.max_compare_depth", 3, 1, 16,
                "largest nesting depth that the harness compares");
REDLINE_TUNABLE(kMaxCompareElems, "selfdiff.max_compare_elems", 64, 1, 65536,
                "most elements, entries, keys or characters that the harness "
                "compares in one value");
REDLINE_TUNABLE(kMaxCloneBytes, "selfdiff.max_clone_bytes", 65536, 1, 16777216,
                "largest serialized size of an argument list");
REDLINE_TUNABLE(kMaxReportChars, "selfdiff.max_report_chars", 200, 1, 65536,
                "most characters of each result in a sentinel line");
REDLINE_TUNABLE(kMaxSaved, "selfdiff.max_saved", 500, 0, 1000000,
                "most diff files that redline selfdiff saves");
REDLINE_TUNABLE(kMaxSavedPerKey, "selfdiff.max_saved_per_key", 10, 0, 1000000,
                "most diff files that redline selfdiff saves for one report");

// The prefix of the names that the harness declares.
constexpr std::string_view kNamePrefix = "sd";

// Globals that make a result depend on time, on the garbage collector, on the
// tier or on state outside the function.
constexpr std::string_view kDeniedGlobals[] = {
    "eval",
    "Function",
    "Date",
    "performance",
    "WeakRef",
    "FinalizationRegistry",
    "WeakMap",
    "WeakSet",
    "Error",
    "Proxy",
    "Reflect",
    "Atomics",
    "SharedArrayBuffer",
    "Worker",
    "Realm",
    "d8",
    "redline",
    "fuzzilli",
    "gc",
    "globalThis",
};

// Property names that reach the Function constructor, a prototype, a stack
// trace or the frame of a caller.
constexpr std::string_view kDeniedProperties[] = {
    "constructor",
    "prototype",
    "__proto__",
    "call",
    "apply",
    "bind",
    "caller",
    "callee",
    "stack",
    "stackTraceLimit",
    "prepareStackTrace",
    "captureStackTrace",
    "__defineGetter__",
    "__defineSetter__",
    "__lookupGetter__",
    "__lookupSetter__",
};

// Global functions without side effects.
constexpr std::string_view kPureGlobalFunctions[] = {
    "parseInt",
    "parseFloat",
    "isNaN",
    "isFinite",
    "String",
    "Number",
    "Boolean",
    "BigInt",
    "Array",
    "Object",
    "Symbol",
    "encodeURI",
    "decodeURI",
    "encodeURIComponent",
    "decodeURIComponent",
    "escape",
    "unescape",
};

constexpr std::string_view kTypedArrays[] = {
    "Int8Array",    "Uint8Array",   "Uint8ClampedArray", "Int16Array",
    "Uint16Array",  "Int32Array",   "Uint32Array",       "Float16Array",
    "Float32Array", "Float64Array", "BigInt64Array",     "BigUint64Array",
};

// Constructors whose instances hold only local state.
constexpr std::string_view kPureConstructors[] = {
    "Array",       "Object",         "Map",       "Set",
    "String",      "Number",         "Boolean",   "RegExp",
    "ArrayBuffer", "DataView",       "TypeError", "RangeError",
    "SyntaxError", "ReferenceError", "EvalError", "URIError",
};

// Static methods without side effects, as "Namespace.method".
constexpr std::string_view kPureStatics[] = {
    "JSON.stringify",
    "JSON.parse",
    "Number.isInteger",
    "Number.isSafeInteger",
    "Number.isFinite",
    "Number.isNaN",
    "Number.parseFloat",
    "Number.parseInt",
    "String.fromCharCode",
    "String.fromCodePoint",
    "String.raw",
    "Array.isArray",
    "Array.of",
    "Array.from",
    "ArrayBuffer.isView",
    "BigInt.asIntN",
    "BigInt.asUintN",
    "Symbol.for",
    "Symbol.keyFor",
    "Object.keys",
    "Object.values",
    "Object.entries",
    "Object.is",
    "Object.create",
    "Object.fromEntries",
    "Object.hasOwn",
    "Object.getPrototypeOf",
    "Object.getOwnPropertyNames",
    "Object.getOwnPropertySymbols",
    "Object.getOwnPropertyDescriptor",
    "Object.getOwnPropertyDescriptors",
    "Object.isFrozen",
    "Object.isSealed",
    "Object.isExtensible",
};

// Static methods that change their first argument. They are without side
// effects outside the function only if this argument is a local variable or a
// parameter.
constexpr std::string_view kLocalTargetStatics[] = {
    "Object.assign",
    "Object.setPrototypeOf",
    "Object.defineProperty",
    "Object.defineProperties",
    "Object.freeze",
    "Object.seal",
    "Object.preventExtensions",
};

// Globals that the harness reads. A program that declares one of these names
// gets no harness.
constexpr std::string_view kHarnessGlobals[] = {
    "redline",     "fuzzilli",   "print", "JSON",
    "Object",      "Array",      "Map",   "Set",
    "ArrayBuffer", "Uint8Array", "d8",    "structuredClone",
};

template <size_t N>
bool Contains(const std::string_view (&list)[N], std::string_view name) {
  return std::find(std::begin(list), std::end(list), name) != std::end(list);
}

// True if `name` has `kNamePrefix` and then only digits: a name of a harness.
bool IsHarnessName(std::string_view name) {
  if (!name.starts_with(kNamePrefix) || name.size() == kNamePrefix.size()) {
    return false;
  }
  return std::all_of(name.begin() + static_cast<ptrdiff_t>(kNamePrefix.size()),
                     name.end(), [](char c) { return c >= '0' && c <= '9'; });
}

bool IsLoop(NodeKind kind) {
  return kind == NodeKind::kForStatement || kind == NodeKind::kForInStatement ||
         kind == NodeKind::kForOfStatement ||
         kind == NodeKind::kWhileStatement ||
         kind == NodeKind::kDoWhileStatement;
}

// True if `binding` is in `scope` or in a scope inside it.
bool IsLocalTo(const Binding* binding, const Scope* scope) {
  for (const Scope* s = binding->scope; s != nullptr; s = s->parent) {
    if (s == scope) {
      return true;
    }
  }
  return false;
}

// The function that `binding` always holds, or nullptr: a function
// declaration, or the function of `const f = function() {}`.
Node* FunctionOfBinding(const Binding* binding) {
  if (binding->declaration == nullptr || binding->declarations.size() != 1 ||
      binding->assigned || binding->pinned || binding->has_dynamic_reference) {
    return nullptr;
  }
  if (binding->declaration->Is<fast::FunctionDeclaration>()) {
    return binding->kind == BindingKind::kFunction ? binding->declaration
                                                   : nullptr;
  }
  auto* declarator = binding->declaration->As<fast::VariableDeclarator>();
  if (declarator == nullptr || declarator->init == nullptr ||
      declarator->target != binding->identifier) {
    return nullptr;
  }
  if (binding->kind != BindingKind::kVar &&
      binding->kind != BindingKind::kLet &&
      binding->kind != BindingKind::kConst) {
    return nullptr;
  }
  return declarator->init->IsFunction() ? declarator->init : nullptr;
}

// The expression at the start of a member chain: `a` for `a.b[c].d`.
Expression* ChainRoot(Expression* expression) {
  while (true) {
    if (auto* member = expression->As<fast::MemberExpression>()) {
      expression = member->object;
    } else if (auto* chain = expression->As<fast::ChainExpression>()) {
      expression = chain->expression;
    } else {
      return expression;
    }
  }
}

// The name of a property that the source text gives: `p` of `o.p` and of
// `o["p"]`. Empty for a computed name.
std::string_view StaticPropertyName(const fast::MemberExpression* member) {
  if (member->property == nullptr) {
    return {};
  }
  if (!member->computed) {
    if (auto* id = member->property->As<Identifier>()) {
      return id->name;
    }
    return {};
  }
  if (auto* literal = member->property->As<fast::StringLiteral>()) {
    return literal->value;
  }
  return {};
}

// A function that `SelfDiff` can compare.
struct Candidate {
  Node* fn = nullptr;
  FunctionData* data = nullptr;
  Binding* binding = nullptr;
  // The statement that declares the function.
  Statement* declaration = nullptr;
};

// Describes `fn` as a candidate. Returns the reason if `fn` is not a named
// function declaration or the function of one unassigned variable.
const char* DescribeCandidate(Builder& b, Node* fn, Candidate* out) {
  FunctionData* data = fast::AsFunctionData(fn);
  if (data == nullptr || data->is_async || data->is_generator) {
    return "shape";
  }
  Identifier* name = nullptr;
  Statement* declaration = nullptr;
  if (auto* decl = fn->As<fast::FunctionDeclaration>()) {
    name = decl->name;
    declaration = decl;
  } else {
    Node* parent = b.ParentOf(fn);
    auto* declarator =
        parent != nullptr ? parent->As<fast::VariableDeclarator>() : nullptr;
    if (declarator == nullptr || declarator->init != fn ||
        declarator->target == nullptr) {
      return "shape";
    }
    Node* list = b.ParentOf(declarator);
    auto* variables =
        list != nullptr ? list->As<fast::VariableDeclaration>() : nullptr;
    if (variables == nullptr || variables->declarations.size() != 1) {
      return "shape";
    }
    name = declarator->target->As<Identifier>();
    declaration = variables;
  }
  if (name == nullptr) {
    return "shape";
  }
  Binding* binding = b.scopes().BindingOf(name);
  if (binding == nullptr || binding->identifier != name ||
      FunctionOfBinding(binding) != fn) {
    return "binding";
  }
  if (IsHarnessName(binding->name)) {
    return "harness";
  }
  for (Identifier* reference : binding->references) {
    Node* parent = b.ParentOf(reference);
    if (parent == nullptr) {
      continue;
    }
    // The program decided the tier of the function.
    if (auto* native = parent->As<fast::NativeCallExpression>()) {
      if (native->name == "NeverOptimizeFunction") {
        return "tier";
      }
    }
    // A worker runs the function in another isolate.
    Expression* callee = nullptr;
    if (auto* call = parent->As<fast::CallExpression>()) {
      callee = call->callee;
    } else if (auto* construct = parent->As<fast::NewExpression>()) {
      callee = construct->callee;
    }
    if (callee != nullptr && callee != reference) {
      if (auto* id = callee->As<Identifier>();
          id != nullptr && id->name == "Worker") {
        return "worker";
      }
    }
  }
  out->fn = fn;
  out->data = data;
  out->binding = binding;
  out->declaration = declaration;
  return nullptr;
}

// The static purity filter. It accepts a function that changes only its
// local state and whose loops have a limit. The same rules apply to the
// functions of the program that it calls. The filter is an approximation: a
// getter, a conversion or an alias can still have a side effect. The harness
// finds these cases when it runs the function 2 times without optimization.
class PurityChecker {
 public:
  PurityChecker(Builder& b, const Candidate& candidate)
      : b_(b), scopes_(b.scopes()), candidate_(candidate) {}

  // Returns nullptr if the filter accepts the function, or the reason.
  const char* Check() {
    const Scope* scope = FunctionScope(candidate_.fn);
    if (scope == nullptr) {
      return "dynamic-scope";
    }
    root_scope_ = scope;
    stack_.push_back({candidate_.fn, scope});
    const bool ok = VisitChildren(candidate_.fn, 0, /*nested=*/false);
    stack_.pop_back();
    if (!ok) {
      return reason_;
    }
    // The harness compares the result, thus the function must return a value.
    if (candidate_.data->expression_body == nullptr && !has_value_return_) {
      return "no-return";
    }
    return nullptr;
  }

  // The number of loops in the function and in the functions that it calls.
  int loops() const { return loops_; }

 private:
  struct Frame {
    Node* fn;
    const Scope* scope;
  };

  bool Fail(const char* reason) {
    if (reason_ == nullptr) {
      reason_ = reason;
    }
    return false;
  }

  // The scope of the function `fn`, or nullptr if `with` or a direct `eval`
  // can change how its names resolve.
  const Scope* FunctionScope(Node* fn) const {
    const Scope* scope = scopes_.ScopeOf(fn);
    if (scope == nullptr || scope->is_dynamic() || scope->dynamic_inside) {
      return nullptr;
    }
    return scope;
  }

  // True if `binding` is a variable or a parameter of the candidate or of
  // the function that the checker examines now.
  bool IsLocal(const Binding* binding) const {
    return IsLocalTo(binding, root_scope_) ||
           IsLocalTo(binding, stack_.back().scope);
  }

  // True if a write to a property of the value of `binding` stays local. The
  // harness clones the arguments of the candidate, thus a write through its
  // parameters is local. A parameter of a called function of the program can
  // hold a value from outside.
  bool IsLocalObject(const Binding* binding) const {
    if (binding == nullptr || binding->kind == BindingKind::kImplicit) {
      return false;
    }
    if (IsLocalTo(binding, root_scope_)) {
      return true;
    }
    return IsLocalTo(binding, stack_.back().scope) &&
           binding->kind != BindingKind::kParameter;
  }

  // Checks the target of an assignment, an update, a `delete` or a loop
  // header.
  bool CheckWriteTarget(Node* target) {
    if (target == nullptr) {
      return true;
    }
    switch (target->kind) {
      case NodeKind::kIdentifier: {
        const Binding* binding = scopes_.BindingOf(target->Cast<Identifier>());
        if (binding == nullptr || binding->kind == BindingKind::kImplicit ||
            !IsLocal(binding)) {
          return Fail("free-write");
        }
        return true;
      }
      case NodeKind::kMemberExpression: {
        Expression* root = ChainRoot(target->Cast<Expression>());
        auto* id = root->As<Identifier>();
        if (id == nullptr || !IsLocalObject(scopes_.BindingOf(id))) {
          return Fail("free-write");
        }
        return true;
      }
      case NodeKind::kObjectPattern:
        for (Node* property : target->Cast<fast::ObjectPattern>()->properties) {
          Node* value = property;
          if (auto* p = property->As<fast::Property>()) {
            value = p->value;
          }
          if (!CheckWriteTarget(value)) {
            return false;
          }
        }
        return true;
      case NodeKind::kArrayPattern:
        for (Expression* element :
             target->Cast<fast::ArrayPattern>()->elements) {
          if (!CheckWriteTarget(element)) {
            return false;
          }
        }
        return true;
      case NodeKind::kRestElement:
        return CheckWriteTarget(target->Cast<fast::RestElement>()->argument);
      case NodeKind::kAssignmentPattern:
        return CheckWriteTarget(target->Cast<fast::AssignmentPattern>()->left);
      default:
        return Fail("free-write");
    }
  }

  // True if `loop` is `for (let i = A; i < B; i++)` in one of its forms: the
  // limit is a number of at most `max_loop_bound`, or a `length` property.
  // The body does not write the counter.
  bool IsBoundedFor(fast::ForStatement* loop) {
    auto* test = loop->test != nullptr
                     ? loop->test->As<fast::BinaryExpression>()
                     : nullptr;
    if (test == nullptr || loop->update == nullptr) {
      return false;
    }
    bool up = false;
    switch (test->op) {
      case BinaryOp::kLessThan:
      case BinaryOp::kLessThanEq:
        up = true;
        break;
      case BinaryOp::kGreaterThan:
      case BinaryOp::kGreaterThanEq:
        break;
      default:
        return false;
    }
    auto* counter = test->left->As<Identifier>();
    const Binding* binding =
        counter != nullptr ? scopes_.BindingOf(counter) : nullptr;
    if (binding == nullptr || !IsLocal(binding)) {
      return false;
    }
    // The limit.
    const double max_bound = kMaxLoopBound();
    if (auto* number = test->right->As<fast::NumericLiteral>()) {
      if (!(number->value >= -max_bound && number->value <= max_bound)) {
        return false;
      }
    } else if (auto* member = test->right->As<fast::MemberExpression>()) {
      if (!up || StaticPropertyName(member) != "length") {
        return false;
      }
    } else {
      return false;
    }
    // The start value: a number in the limits.
    Expression* start = nullptr;
    if (loop->init != nullptr) {
      if (auto* variables = loop->init->As<fast::VariableDeclaration>()) {
        for (fast::VariableDeclarator* declarator : variables->declarations) {
          if (declarator->target == binding->identifier) {
            start = declarator->init;
          }
        }
      } else if (auto* assignment =
                     loop->init->As<fast::AssignmentExpression>()) {
        auto* left = assignment->left->As<Identifier>();
        if (left != nullptr && scopes_.BindingOf(left) == binding &&
            assignment->op == AssignOp::kAssign) {
          start = assignment->right;
        }
      }
    }
    auto* start_number =
        start != nullptr ? start->As<fast::NumericLiteral>() : nullptr;
    if (start_number == nullptr || !(start_number->value >= -max_bound &&
                                     start_number->value <= max_bound)) {
      return false;
    }
    // The step: it moves the counter to the limit by 1 or more.
    bool step_up = false;
    Identifier* stepped = nullptr;
    if (auto* update = loop->update->As<fast::UpdateExpression>()) {
      stepped = update->argument->As<Identifier>();
      step_up = update->op == UpdateOp::kIncrement;
    } else if (auto* assignment =
                   loop->update->As<fast::AssignmentExpression>()) {
      stepped = assignment->left->As<Identifier>();
      auto* amount = assignment->right->As<fast::NumericLiteral>();
      if (amount == nullptr || !(amount->value >= 1)) {
        return false;
      }
      if (assignment->op == AssignOp::kAddAssign) {
        step_up = true;
      } else if (assignment->op != AssignOp::kSubAssign) {
        return false;
      }
    }
    if (stepped == nullptr || scopes_.BindingOf(stepped) != binding ||
        step_up != up) {
      return false;
    }
    // Only the step writes the counter.
    for (Identifier* reference : binding->references) {
      if (reference != stepped && IsWrite(reference, loop->init)) {
        return false;
      }
    }
    return true;
  }

  // True if the reference `id` can write its binding. The assignment
  // `allowed` does not count.
  bool IsWrite(Identifier* id, const Node* allowed) {
    Node* parent = b_.ParentOf(id);
    if (parent == nullptr) {
      return true;
    }
    switch (parent->kind) {
      case NodeKind::kAssignmentExpression:
        return parent->Cast<fast::AssignmentExpression>()->left == id &&
               parent != allowed;
      case NodeKind::kUpdateExpression:
      case NodeKind::kArrayPattern:
      case NodeKind::kRestElement:
        return true;
      case NodeKind::kAssignmentPattern:
        return parent->Cast<fast::AssignmentPattern>()->left == id;
      case NodeKind::kForInStatement:
        return parent->Cast<fast::ForInStatement>()->left == id;
      case NodeKind::kForOfStatement:
        return parent->Cast<fast::ForOfStatement>()->left == id;
      case NodeKind::kProperty: {
        // `{a: id} = value` writes `id`. `{a: id}` reads it.
        Node* holder = b_.ParentOf(parent);
        return holder == nullptr || holder->Is<fast::ObjectPattern>();
      }
      default:
        return false;
    }
  }

  // Checks a call of a static method: `Math.max(...)`.
  bool CheckStaticCall(std::string_view holder, std::string_view method,
                       const std::vector<Expression*>& arguments) {
    if (Contains(kDeniedGlobals, holder)) {
      return Fail("global");
    }
    if (holder == "Math") {
      return method != "random" || Fail("global");
    }
    if (Contains(kTypedArrays, holder)) {
      return method == "from" || method == "of" || Fail("callee");
    }
    const std::string name = std::string(holder) + "." + std::string(method);
    if (Contains(kPureStatics, name)) {
      return true;
    }
    if (Contains(kLocalTargetStatics, name)) {
      auto* target =
          arguments.empty() ? nullptr : arguments[0]->As<Identifier>();
      if (target != nullptr && IsLocalObject(scopes_.BindingOf(target))) {
        return true;
      }
      return Fail("free-write");
    }
    return Fail("callee");
  }

  bool CheckCall(fast::CallExpression* call, int loop_depth) {
    Expression* callee = call->callee;
    if (auto* chain = callee->As<fast::ChainExpression>()) {
      callee = chain->expression;
    }
    if (auto* id = callee->As<Identifier>()) {
      const Binding* binding = scopes_.BindingOf(id);
      if (binding == nullptr) {
        if (Contains(kDeniedGlobals, id->name)) {
          return Fail("global");
        }
        return Contains(kPureGlobalFunctions, id->name) || Fail("callee");
      }
      Node* fn = FunctionOfBinding(binding);
      if (fn == nullptr) {
        return Fail("callee");
      }
      return WalkCallee(fn, loop_depth);
    }
    if (auto* member = callee->As<fast::MemberExpression>()) {
      const std::string_view method = StaticPropertyName(member);
      if (method.empty()) {
        return Fail("callee");
      }
      Expression* root = ChainRoot(member->object);
      auto* id = root->As<Identifier>();
      if (id == nullptr) {
        // A literal or the result of an expression: a local value.
        return true;
      }
      const Binding* binding = scopes_.BindingOf(id);
      if (binding == nullptr) {
        if (root != member->object) {
          return Fail("callee");
        }
        return CheckStaticCall(id->name, method, call->arguments);
      }
      // A method of a value outside the function can change this value.
      // A parameter of a called function can alias an argument from outside.
      return IsLocalObject(binding) || Fail("callee");
    }
    // The body of a function expression is a part of the function.
    return callee->IsFunction() || Fail("callee");
  }

  // Examines the function `fn` of the program that the candidate calls.
  bool WalkCallee(Node* fn, int loop_depth) {
    for (const Frame& frame : stack_) {
      if (frame.fn == fn) {
        return Fail("recursion");
      }
    }
    if (static_cast<int>(stack_.size()) > kMaxCalleeDepth.AsInt()) {
      return Fail("callee-depth");
    }
    const FunctionData* data = fast::AsFunctionData(fn);
    if (data->is_async || data->is_generator) {
      return Fail("syntax");
    }
    const Scope* scope = FunctionScope(fn);
    if (scope == nullptr) {
      return Fail("dynamic-scope");
    }
    stack_.push_back({fn, scope});
    const bool ok = VisitChildren(fn, loop_depth, /*nested=*/true);
    stack_.pop_back();
    return ok;
  }

  bool VisitChildren(Node* node, int loop_depth, bool nested) {
    bool ok = true;
    fast::ForEachChild(node, [&](Node* child) {
      ok = ok && Visit(child, loop_depth, nested);
    });
    return ok;
  }

  // `nested` is true in a function inside the candidate and in a called
  // function: a `return` there is not a `return` of the candidate.
  bool Visit(Node* node, int loop_depth, bool nested) {
    if (++nodes_ > kMaxBodyNodes.AsInt()) {
      return Fail("size");
    }
    switch (node->kind) {
      case NodeKind::kWithStatement:
      case NodeKind::kThisExpression:
      case NodeKind::kSuper:
      case NodeKind::kMetaProperty:
      case NodeKind::kImportExpression:
      case NodeKind::kAwaitExpression:
      case NodeKind::kYieldExpression:
      case NodeKind::kClassDeclaration:
      case NodeKind::kClassExpression:
      case NodeKind::kTaggedTemplateExpression:
        return Fail("syntax");
      case NodeKind::kNativeCallExpression:
        // A runtime function can read or change the tier and the heap.
        return Fail("native");
      case NodeKind::kWhileStatement:
      case NodeKind::kDoWhileStatement:
        return Fail("loop");
      case NodeKind::kForStatement:
      case NodeKind::kForInStatement:
      case NodeKind::kForOfStatement: {
        if (auto* loop = node->As<fast::ForStatement>()) {
          if (!IsBoundedFor(loop)) {
            return Fail("loop");
          }
        } else if (auto* for_in = node->As<fast::ForInStatement>()) {
          if (!for_in->left->Is<fast::VariableDeclaration>() &&
              !CheckWriteTarget(for_in->left)) {
            return false;
          }
        } else {
          auto* for_of = node->Cast<fast::ForOfStatement>();
          if (for_of->is_await) {
            return Fail("syntax");
          }
          if (!for_of->left->Is<fast::VariableDeclaration>() &&
              !CheckWriteTarget(for_of->left)) {
            return false;
          }
        }
        if (++loops_ > kMaxLoops.AsInt() ||
            loop_depth + 1 > kMaxLoopDepth.AsInt()) {
          return Fail("loop");
        }
        return VisitChildren(node, loop_depth + 1, nested);
      }
      case NodeKind::kFunctionDeclaration:
      case NodeKind::kFunctionExpression:
      case NodeKind::kArrowFunctionExpression: {
        const FunctionData* data = fast::AsFunctionData(node);
        if (data->is_async || data->is_generator) {
          return Fail("syntax");
        }
        if (FunctionScope(node) == nullptr) {
          return Fail("dynamic-scope");
        }
        return VisitChildren(node, loop_depth, /*nested=*/true);
      }
      case NodeKind::kReturnStatement:
        if (!nested &&
            node->Cast<fast::ReturnStatement>()->argument != nullptr) {
          has_value_return_ = true;
        }
        break;
      case NodeKind::kAssignmentExpression:
        if (!CheckWriteTarget(node->Cast<fast::AssignmentExpression>()->left)) {
          return false;
        }
        break;
      case NodeKind::kUpdateExpression:
        if (!CheckWriteTarget(node->Cast<fast::UpdateExpression>()->argument)) {
          return false;
        }
        break;
      case NodeKind::kUnaryExpression: {
        auto* unary = node->Cast<fast::UnaryExpression>();
        if (unary->op == UnaryOp::kDelete &&
            (!unary->argument->Is<fast::MemberExpression>() ||
             !CheckWriteTarget(unary->argument))) {
          return Fail("free-write");
        }
        break;
      }
      case NodeKind::kIdentifier: {
        auto* id = node->Cast<Identifier>();
        if (!scopes_.IsReference(id)) {
          break;
        }
        const Binding* binding = scopes_.BindingOf(id);
        if (binding == nullptr) {
          if (Contains(kDeniedGlobals, id->name)) {
            return Fail("global");
          }
          break;
        }
        if (!IsLocal(binding)) {
          // A direct call checks its callee in CheckCall(). Any other read of
          // a function can pass it as a callback.
          Node* parent = b_.ParentOf(id);
          if (auto* chain = parent != nullptr
                                ? parent->As<fast::ChainExpression>()
                                : nullptr) {
            parent = b_.ParentOf(chain);
          }
          auto* call =
              parent != nullptr ? parent->As<fast::CallExpression>() : nullptr;
          const bool is_direct_callee =
              call != nullptr &&
              (call->callee == id ||
               (call->callee->Is<fast::ChainExpression>() &&
                call->callee->Cast<fast::ChainExpression>()->expression == id));
          if (!is_direct_callee) {
            if (Node* fn = FunctionOfBinding(binding)) {
              if (!WalkCallee(fn, loop_depth)) {
                return false;
              }
            } else if (binding->kind == BindingKind::kFunction ||
                       binding->kind == BindingKind::kClass) {
              return Fail("callee");
            }
          }
        }
        break;
      }
      case NodeKind::kMemberExpression: {
        auto* member = node->Cast<fast::MemberExpression>();
        const std::string_view name = StaticPropertyName(member);
        if (Contains(kDeniedProperties, name)) {
          return Fail("property");
        }
        if (auto* object = member->object->As<Identifier>()) {
          if (scopes_.BindingOf(object) == nullptr) {
            // `Math.random` gives a new value in each call. The static
            // properties of `RegExp` hold the last match of the isolate.
            if ((object->name == "Math" && name == "random") ||
                object->name == "RegExp") {
              return Fail("global");
            }
          }
        }
        break;
      }
      case NodeKind::kCallExpression:
        if (!CheckCall(node->Cast<fast::CallExpression>(), loop_depth)) {
          return false;
        }
        break;
      case NodeKind::kNewExpression: {
        auto* callee =
            node->Cast<fast::NewExpression>()->callee->As<Identifier>();
        if (callee == nullptr || scopes_.BindingOf(callee) != nullptr) {
          return Fail("callee");
        }
        if (Contains(kDeniedGlobals, callee->name)) {
          return Fail("global");
        }
        if (!Contains(kPureConstructors, callee->name) &&
            !Contains(kTypedArrays, callee->name)) {
          return Fail("callee");
        }
        break;
      }
      default:
        break;
    }
    return VisitChildren(node, loop_depth, nested);
  }

  Builder& b_;
  ScopeAnalysis& scopes_;
  const Candidate& candidate_;
  const Scope* root_scope_ = nullptr;
  // The candidate, and the called functions that the checker examines now.
  std::vector<Frame> stack_;
  const char* reason_ = nullptr;
  int nodes_ = 0;
  int loops_ = 0;
  bool has_value_return_ = false;
};

// True if the harness can evaluate a copy of `expression` again: the
// expression has no call, no assignment and no function. `nodes` counts the
// AST nodes.
bool CanCopy(Builder& b, const Expression* expression, int* nodes) {
  if (expression == nullptr) {
    return true;
  }
  if (++*nodes > kMaxArgNodes.AsInt()) {
    return false;
  }
  switch (expression->kind) {
    case NodeKind::kNullLiteral:
    case NodeKind::kBooleanLiteral:
    case NodeKind::kNumericLiteral:
    case NodeKind::kBigIntLiteral:
    case NodeKind::kStringLiteral:
    case NodeKind::kRegExpLiteral:
      return true;
    case NodeKind::kIdentifier: {
      auto* id = expression->Cast<Identifier>();
      if (id->name == "arguments" || id->name == "eval") {
        return false;
      }
      // The harness cannot clone a function or a class.
      const Binding* binding = b.scopes().BindingOf(id);
      return binding == nullptr || (binding->kind != BindingKind::kFunction &&
                                    binding->kind != BindingKind::kClass &&
                                    FunctionOfBinding(binding) == nullptr);
    }
    case NodeKind::kUnaryExpression: {
      auto* unary = expression->Cast<fast::UnaryExpression>();
      return unary->op != UnaryOp::kDelete &&
             CanCopy(b, unary->argument, nodes);
    }
    case NodeKind::kBinaryExpression: {
      auto* binary = expression->Cast<fast::BinaryExpression>();
      return CanCopy(b, binary->left, nodes) &&
             CanCopy(b, binary->right, nodes);
    }
    case NodeKind::kLogicalExpression: {
      auto* logical = expression->Cast<fast::LogicalExpression>();
      return CanCopy(b, logical->left, nodes) &&
             CanCopy(b, logical->right, nodes);
    }
    case NodeKind::kConditionalExpression: {
      auto* conditional = expression->Cast<fast::ConditionalExpression>();
      return CanCopy(b, conditional->test, nodes) &&
             CanCopy(b, conditional->consequent, nodes) &&
             CanCopy(b, conditional->alternate, nodes);
    }
    case NodeKind::kMemberExpression: {
      auto* member = expression->Cast<fast::MemberExpression>();
      if (member->optional || member->object->Is<fast::Super>()) {
        return false;
      }
      if (member->computed) {
        return CanCopy(b, member->object, nodes) &&
               CanCopy(b, member->property, nodes);
      }
      return member->property->Is<Identifier>() &&
             CanCopy(b, member->object, nodes);
    }
    case NodeKind::kArrayExpression:
      for (const Expression* element :
           expression->Cast<fast::ArrayExpression>()->elements) {
        if (!CanCopy(b, element, nodes)) {
          return false;
        }
      }
      return true;
    case NodeKind::kObjectExpression:
      for (const Node* entry :
           expression->Cast<fast::ObjectExpression>()->properties) {
        auto* property = entry->As<fast::Property>();
        if (property == nullptr ||
            property->property_kind != fast::PropertyKind::kInit ||
            property->method || property->computed ||
            !CanCopy(b, property->value, nodes)) {
          return false;
        }
      }
      return true;
    default:
      return false;
  }
}

// True if code after `statement` runs 1 time at most, at the top level of the
// script. `slot` gets the position after `statement`.
bool IsAnchor(Builder& b, Statement* statement, Builder::Slot* slot) {
  switch (statement->kind) {
    case NodeKind::kReturnStatement:
    case NodeKind::kThrowStatement:
    case NodeKind::kBreakStatement:
    case NodeKind::kContinueStatement:
      return false;
    default:
      break;
  }
  for (Node* n = b.ParentOf(statement); n != nullptr; n = b.ParentOf(n)) {
    switch (n->kind) {
      case NodeKind::kProgram:
      case NodeKind::kBlockStatement:
      case NodeKind::kIfStatement:
      case NodeKind::kTryStatement:
      case NodeKind::kCatchClause:
      case NodeKind::kLabeledStatement:
        break;
      default:
        return false;
    }
  }
  *slot = b.SlotOf(statement);
  if (!slot->valid() || !(slot->owner->Is<fast::Program>() ||
                          slot->owner->Is<fast::BlockStatement>())) {
    return false;
  }
  slot->index++;
  // The harness reads some globals. The program must not declare them.
  for (const Variable& variable : b.VisibleAtSlot(*slot)) {
    if (Contains(kHarnessGlobals, variable.name)) {
      return false;
    }
  }
  return true;
}

// A call of the candidate whose arguments the harness can copy.
struct CallSite {
  fast::CallExpression* call = nullptr;
  Builder::Slot slot;
};

// The calls `f(a, b)` of the candidate at the top level of the script.
std::vector<CallSite> CollectCallSites(Builder& b, const Candidate& candidate) {
  std::vector<CallSite> sites;
  for (Identifier* reference : candidate.binding->references) {
    Node* parent = b.ParentOf(reference);
    auto* call =
        parent != nullptr ? parent->As<fast::CallExpression>() : nullptr;
    if (call == nullptr || call->callee != reference || call->optional) {
      continue;
    }
    int nodes = 0;
    bool copyable = true;
    for (const Expression* argument : call->arguments) {
      copyable = copyable && CanCopy(b, argument, &nodes);
    }
    if (!copyable) {
      continue;
    }
    // No node between the call and its statement is a function or a class.
    // Then the statement runs the call.
    Statement* statement = nullptr;
    bool direct = true;
    for (Node* n = call; n != nullptr; n = b.ParentOf(n)) {
      if (n->IsFunction() || n->IsClass() || n->Is<fast::ClassBody>() ||
          n->Is<fast::PropertyDefinition>() || n->Is<fast::StaticBlock>()) {
        direct = false;
        break;
      }
      if (n->IsStatement()) {
        statement = n->Cast<Statement>();
        break;
      }
    }
    CallSite site;
    site.call = call;
    if (!direct || statement == nullptr || IsLoop(statement->kind) ||
        !IsAnchor(b, statement, &site.slot)) {
      continue;
    }
    sites.push_back(site);
  }
  return sites;
}

// --- the harness -------------------------------------------------------------

// The names of the harness. FreshName() makes each one, thus they do not
// hide a name of the program.
struct Names {
  // The helper functions.
  std::string_view out, bail, canon, js_clone, clone, run, key, cmp;
  // The values of the harness.
  std::string_view a0, a1, a2, a3, r1, r2, ro, k1, k2, ko, tier, kind, warm;
  // The parameters and the variables of the helper functions.
  std::string_view v, d, t, g, s, i, k, p, x, y, r, e;
};

Names MakeNames(Builder& b) {
  Names n;
  for (std::string_view* name :
       {&n.out, &n.bail, &n.canon, &n.js_clone, &n.clone, &n.run,  &n.key,
        &n.cmp, &n.a0,   &n.a1,    &n.a2,       &n.a3,    &n.r1,   &n.r2,
        &n.ro,  &n.k1,   &n.k2,    &n.ko,       &n.tier,  &n.kind, &n.warm,
        &n.v,   &n.d,    &n.t,     &n.g,        &n.s,     &n.i,    &n.k,
        &n.p,   &n.x,    &n.y,     &n.r,        &n.e}) {
    *name = b.FreshName(kNamePrefix);
  }
  return n;
}

// Short forms of the `mk::` functions for the code of the harness.
class Emitter {
 public:
  Emitter(Tree* tree, const Names& names) : t(tree), n(names) {}

  Identifier* Id(std::string_view name) const { return mk::Id(t, name); }
  Expression* Num(double value) const { return mk::Num(t, value); }
  Expression* Str(std::string_view text) const { return mk::Str(t, text); }
  Expression* Eq(Expression* a, Expression* b) const {
    return mk::Binary(t, BinaryOp::kStrictEq, a, b);
  }
  Expression* Ne(Expression* a, Expression* b) const {
    return mk::Binary(t, BinaryOp::kStrictNotEq, a, b);
  }
  Expression* Lt(Expression* a, Expression* b) const {
    return mk::Binary(t, BinaryOp::kLessThan, a, b);
  }
  Expression* Gt(Expression* a, Expression* b) const {
    return mk::Binary(t, BinaryOp::kGreaterThan, a, b);
  }
  Expression* Ge(Expression* a, Expression* b) const {
    return mk::Binary(t, BinaryOp::kGreaterThanEq, a, b);
  }
  Expression* Add(Expression* a, Expression* b) const {
    return mk::Binary(t, BinaryOp::kAdd, a, b);
  }
  Expression* And(Expression* a, Expression* b) const {
    return mk::Logical(t, LogicalOp::kAnd, a, b);
  }
  Expression* Or(Expression* a, Expression* b) const {
    return mk::Logical(t, LogicalOp::kOr, a, b);
  }
  Expression* Typeof(Expression* value) const {
    return mk::Unary(t, UnaryOp::kTypeof, value);
  }
  // `typeof name === "type"`
  Expression* TypeofIs(std::string_view name, std::string_view type) const {
    return Eq(Typeof(Id(name)), Str(type));
  }
  Expression* Member(Expression* object, std::string_view name) const {
    return mk::Member(t, object, name);
  }
  Expression* At(Expression* object, Expression* index) const {
    return mk::Index(t, object, index);
  }
  Expression* At(std::string_view object, double index) const {
    return mk::Index(t, Id(object), Num(index));
  }
  Expression* Call(std::string_view function,
                   std::vector<Expression*> arguments) const {
    return mk::Call(t, Id(function), std::move(arguments));
  }
  Expression* Method(Expression* object, std::string_view name,
                     std::vector<Expression*> arguments) const {
    return mk::CallMethod(t, object, name, std::move(arguments));
  }
  // Global.name(arguments)
  Expression* Static(std::string_view global, std::string_view name,
                     std::vector<Expression*> arguments) const {
    return Method(Id(global), name, std::move(arguments));
  }
  Expression* Native(std::string_view name, std::string_view argument) const {
    return mk::Native(t, name, {Id(argument)});
  }
  // `s += value`
  Statement* Append(std::string_view variable, Expression* value) const {
    return mk::ExprStmt(
        t, mk::Assign(t, Id(variable), value, AssignOp::kAddAssign));
  }
  Statement* Stmt(Expression* expression) const {
    return mk::ExprStmt(t, expression);
  }
  Statement* Const(std::string_view name, Expression* value) const {
    return mk::Const(t, name, value);
  }
  Statement* Return(Expression* value) const { return mk::Return(t, value); }
  // `if (test) { return value; }`
  Statement* ReturnIf(Expression* test, Expression* value) const {
    return mk::If(t, test, mk::Block(t, {Return(value)}));
  }
  // `if (test) { throw bail; }`
  Statement* BailIf(Expression* test) const {
    return mk::If(t, test, mk::Block(t, {mk::Throw(t, Id(n.bail))}));
  }
  // `for (let i = 0; i < count && i < limit; i++) { body }`
  Statement* Loop(Expression* count, Expression* limit,
                  std::vector<Statement*> body) const {
    Expression* test = Lt(Id(n.i), count);
    if (limit != nullptr) {
      test = And(test, Lt(Id(n.i), limit));
    }
    return mk::For(t, mk::Let(t, n.i, Num(0)), test,
                   mk::Update(t, UpdateOp::kIncrement, false, Id(n.i)),
                   mk::Block(t, std::move(body)));
  }
  // `Object.prototype.toString.call(v)`
  Expression* ClassTag() const {
    return Method(Member(Member(Id("Object"), "prototype"), "toString"), "call",
                  {Id(n.v)});
  }
  // g === "[object Name]"
  Expression* TagIs(std::string_view name) const {
    return Eq(Id(n.g), Str("[object " + std::string(name) + "]"));
  }
  // `Array.isArray(v)`
  Expression* IsArray() const { return Static("Array", "isArray", {Id(n.v)}); }
  // `ArrayBuffer.isView(v) && g !== "[object DataView]"`
  Expression* IsTypedArray() const {
    return And(Static("ArrayBuffer", "isView", {Id(n.v)}),
               Ne(Id(n.g), Str("[object DataView]")));
  }

  Tree* const t;
  const Names& n;
};

// `const out = (s) => { if (typeof redline === "function") { ... } ... };`
// Writes one line to fuzzout. A d8 without the fuzzer builtins prints it.
Statement* BuildOut(const Emitter& m) {
  const Names& n = m.n;
  Statement* print = m.Stmt(m.Call("print", {m.Id(n.s)}));
  Statement* fuzzilli = mk::If(
      m.t, m.TypeofIs("fuzzilli", "function"),
      mk::Block(m.t, {m.Stmt(m.Call("fuzzilli",
                                    {m.Str("FUZZILLI_PRINT"), m.Id(n.s)}))}),
      mk::Block(m.t, {print}));
  Statement* redline = mk::If(
      m.t, m.TypeofIs("redline", "function"),
      mk::Block(m.t, {m.Stmt(m.Call("redline",
                                    {m.Str("REDLINE_PRINT"), m.Id(n.s)}))}),
      fuzzilli);
  return m.Const(n.out, mk::Arrow(m.t, {n.s}, {redline}));
}

// `const canon = (v, d) => { ... };`
// Returns the canonical text of `v`. Two values are equal for the harness if
// their texts are equal. The text keeps -0 apart from 0 and has one form for
// each NaN. It reads at most `max_compare_elems` parts of a value and
// `max_compare_depth` levels.
Statement* BuildCanon(const Emitter& m) {
  const Names& n = m.n;
  Tree* t = m.t;
  const double depth = kMaxCompareDepth.AsInt();
  const double elems = kMaxCompareElems.AsInt();
  auto canon = [&](Expression* value, Expression* level) {
    return m.Call(n.canon, {value, level});
  };
  auto deeper = [&] { return m.Add(m.Id(n.d), m.Num(1)); };
  std::vector<Statement*> body;
  // `const t = typeof v;`
  body.push_back(m.Const(n.t, m.Typeof(m.Id(n.v))));
  // `if (t === "number") { return v === 0 && 1 / v < 0 ? "-0" : "" + v; }`
  body.push_back(m.ReturnIf(
      m.Eq(m.Id(n.t), m.Str("number")),
      mk::Cond(t,
               m.And(m.Eq(m.Id(n.v), m.Num(0)),
                     m.Lt(mk::Binary(t, BinaryOp::kDiv, m.Num(1), m.Id(n.v)),
                          m.Num(0))),
               m.Str("-0"), m.Add(m.Str(""), m.Id(n.v)))));
  // `if (t === "string") {`
  //   `return JSON.stringify(v.slice(0, E)) +`
  //          `(v.length > E ? "+" + (v.length - E) : "");`
  // `}`
  body.push_back(m.ReturnIf(
      m.Eq(m.Id(n.t), m.Str("string")),
      m.Add(m.Static("JSON", "stringify",
                     {m.Method(m.Id(n.v), "slice", {m.Num(0), m.Num(elems)})}),
            mk::Cond(t, m.Gt(m.Member(m.Id(n.v), "length"), m.Num(elems)),
                     m.Add(m.Str("+"), mk::Binary(t, BinaryOp::kSub,
                                                  m.Member(m.Id(n.v), "length"),
                                                  m.Num(elems))),
                     m.Str("")))));
  // `if (t === "bigint") { return v + "n"; }`
  body.push_back(m.ReturnIf(m.Eq(m.Id(n.t), m.Str("bigint")),
                            m.Add(m.Id(n.v), m.Str("n"))));
  // `if (t === "function" || t === "symbol") { return t; }`
  body.push_back(m.ReturnIf(m.Or(m.Eq(m.Id(n.t), m.Str("function")),
                                 m.Eq(m.Id(n.t), m.Str("symbol"))),
                            m.Id(n.t)));
  // `if (t !== "object" || v === null) { return "" + v; }`
  body.push_back(m.ReturnIf(
      m.Or(m.Ne(m.Id(n.t), m.Str("object")), m.Eq(m.Id(n.v), mk::Null(t))),
      m.Add(m.Str(""), m.Id(n.v))));
  // `if (d >= D) { return "..."; }`
  body.push_back(m.ReturnIf(m.Ge(m.Id(n.d), m.Num(depth)), m.Str("...")));
  // `const g = Object.prototype.toString.call(v);`
  body.push_back(m.Const(n.g, m.ClassTag()));
  // `let s = g.slice(8, -1);`
  body.push_back(mk::Let(
      t, n.s,
      m.Method(m.Id(n.g), "slice",
               {m.Num(static_cast<double>(std::string_view("[object ").size())),
                mk::Unary(t, UnaryOp::kMinus, m.Num(1))})));
  // `if (g === "[object ArrayBuffer]") { return s + canon(new Uint8Array(v),
  // d);`
  // `}`
  body.push_back(m.ReturnIf(
      m.TagIs("ArrayBuffer"),
      m.Add(m.Id(n.s),
            canon(mk::New(t, m.Id("Uint8Array"), {m.Id(n.v)}), m.Id(n.d)))));
  // `if (Array.isArray(v) ||`
  //     `ArrayBuffer.isView(v) && g !== "[object DataView]") {`
  //   `s += v.length + "[";`
  //   `for (let i = 0; i < v.length && i < E; i++) {`
  //     `s += (i in v ? canon(v[i], d + 1) : "") + ",";`
  //   `}`
  //   `return s + "]";`
  // `}`
  body.push_back(mk::If(
      t, m.Or(m.IsArray(), m.IsTypedArray()),
      mk::Block(
          t, {m.Append(n.s, m.Add(m.Member(m.Id(n.v), "length"), m.Str("["))),
              m.Loop(m.Member(m.Id(n.v), "length"), m.Num(elems),
                     {m.Append(
                         n.s, m.Add(mk::Cond(t,
                                             mk::Binary(t, BinaryOp::kIn,
                                                        m.Id(n.i), m.Id(n.v)),
                                             canon(m.At(m.Id(n.v), m.Id(n.i)),
                                                   deeper()),
                                             m.Str("")),
                                    m.Str(",")))}),
              m.Return(m.Add(m.Id(n.s), m.Str("]")))})));
  // `if (g === "[object Map]" || g === "[object Set]") {`
  //   `let i = 0;`
  //   `s += v.size + "{";`
  //   `v.forEach((x, k) => {`
  //     `if (i++ < E) { s += canon(k, d + 1) + ":" + canon(x, d + 1) + ","; }`
  //   `});`
  //   `return s + "}";`
  // `}`
  body.push_back(mk::If(
      t, m.Or(m.TagIs("Map"), m.TagIs("Set")),
      mk::Block(
          t,
          {mk::Let(t, n.i, m.Num(0)),
           m.Append(n.s, m.Add(m.Member(m.Id(n.v), "size"), m.Str("{"))),
           m.Stmt(m.Method(
               m.Id(n.v), "forEach",
               {mk::Arrow(
                   t, {n.x, n.k},
                   {mk::If(
                       t,
                       m.Lt(mk::Update(
                                t, UpdateOp::kIncrement, false, m.Id(n.i)),
                            m.Num(elems)),
                       mk::Block(
                           t, {m.Append(
                                  n.s,
                                  m.Add(m.Add(m.Add(canon(m.Id(n.k), deeper()),
                                                    m.Str(":")),
                                              canon(m.Id(n.x), deeper())),
                                        m.Str(",")))}))})})),
           m.Return(m.Add(m.Id(n.s), m.Str("}")))})));
  // `const k = Object.keys(v).sort();`
  body.push_back(m.Const(
      n.k, m.Method(m.Static("Object", "keys", {m.Id(n.v)}), "sort", {})));
  // `s += (Object.getPrototypeOf(v) === Object.prototype ? "" : "^") +`
  //      `k.length + "{";`
  body.push_back(m.Append(
      n.s,
      m.Add(
          m.Add(mk::Cond(t,
                         m.Eq(m.Static("Object", "getPrototypeOf", {m.Id(n.v)}),
                              m.Member(m.Id("Object"), "prototype")),
                         m.Str(""), m.Str("^")),
                m.Member(m.Id(n.k), "length")),
          m.Str("{"))));
  // `for (let i = 0; i < k.length && i < E; i++) {`
  //   `const p = Object.getOwnPropertyDescriptor(v, k[i]);`
  //   `s += canon(k[i], d) + ":" +`
  //        `(p && "value" in p ? canon(p.value, d + 1) : "?") + ",";`
  // `}`
  body.push_back(m.Loop(
      m.Member(m.Id(n.k), "length"), m.Num(elems),
      {m.Const(n.p, m.Static("Object", "getOwnPropertyDescriptor",
                             {m.Id(n.v), m.At(m.Id(n.k), m.Id(n.i))})),
       m.Append(
           n.s,
           m.Add(m.Add(m.Add(canon(m.At(m.Id(n.k), m.Id(n.i)), m.Id(n.d)),
                             m.Str(":")),
                       mk::Cond(t,
                                m.And(m.Id(n.p),
                                      mk::Binary(t, BinaryOp::kIn,
                                                 m.Str("value"), m.Id(n.p))),
                                canon(m.Member(m.Id(n.p), "value"), deeper()),
                                m.Str("?"))),
                 m.Str(",")))}));
  // `return s + "}";`
  body.push_back(m.Return(m.Add(m.Id(n.s), m.Str("}"))));
  return m.Const(n.canon, mk::Arrow(t, {n.v, n.d}, std::move(body)));
}

// `const js_clone = (v, d) => { ... };`
// The clone function for a shell without `d8.serializer` and without
// `structuredClone`. It copies primitives, arrays, typed arrays, maps, sets
// and plain objects. For each other value, and for a value above the limits,
// it throws `bail`.
Statement* BuildJsClone(const Emitter& m) {
  const Names& n = m.n;
  Tree* t = m.t;
  const double depth = kMaxCompareDepth.AsInt();
  const double elems = kMaxCompareElems.AsInt();
  auto clone = [&](Expression* value) {
    return m.Call(n.js_clone, {value, m.Add(m.Id(n.d), m.Num(1))});
  };
  std::vector<Statement*> body;
  // `if (v === null || typeof v !== "object") {`
  //   `if (typeof v === "function" || typeof v === "symbol") { throw bail; }`
  //   `return v;`
  // `}`
  body.push_back(mk::If(t,
                        m.Or(m.Eq(m.Id(n.v), mk::Null(t)),
                             m.Ne(m.Typeof(m.Id(n.v)), m.Str("object"))),
                        mk::Block(t, {m.BailIf(m.Or(m.TypeofIs(n.v, "function"),
                                                    m.TypeofIs(n.v, "symbol"))),
                                      m.Return(m.Id(n.v))})));
  // `if (d >= D) { throw bail; }`
  body.push_back(m.BailIf(m.Ge(m.Id(n.d), m.Num(depth))));
  // `const g = Object.prototype.toString.call(v);`
  body.push_back(m.Const(n.g, m.ClassTag()));
  // `if (Array.isArray(v)) {`
  //   `if (v.length > E) { throw bail; }`
  //   `const r = [];`
  //   `for (let i = 0; i < v.length; i++) {`
  //     `if (i in v) { r[i] = js_clone(v[i], d + 1); }`
  //   `}`
  //   `r.length = v.length;`
  //   `return r;`
  // `}`
  body.push_back(mk::If(
      t, m.IsArray(),
      mk::Block(
          t,
          {m.BailIf(m.Gt(m.Member(m.Id(n.v), "length"), m.Num(elems))),
           m.Const(n.r, mk::Array(t, {})),
           m.Loop(m.Member(m.Id(n.v), "length"), nullptr,
                  {mk::If(
                      t, mk::Binary(t, BinaryOp::kIn, m.Id(n.i), m.Id(n.v)),
                      mk::Block(t, {m.Stmt(mk::Assign(
                                       t, m.At(m.Id(n.r), m.Id(n.i)),
                                       clone(m.At(m.Id(n.v), m.Id(n.i)))))}))}),
           m.Stmt(mk::Assign(t, m.Member(m.Id(n.r), "length"),
                             m.Member(m.Id(n.v), "length"))),
           m.Return(m.Id(n.r))})));
  // `if (ArrayBuffer.isView(v) && g !== "[object DataView]") {`
  //   `if (v.length > E) { throw bail; }`
  //   `return v.slice();`
  // `}`
  body.push_back(mk::If(
      t, m.IsTypedArray(),
      mk::Block(t, {m.BailIf(m.Gt(m.Member(m.Id(n.v), "length"), m.Num(elems))),
                    m.Return(m.Method(m.Id(n.v), "slice", {}))})));
  // `if (g === "[object Map]" || g === "[object Set]") {`
  //   `if (v.size > E) { throw bail; }`
  //   `const r = g === "[object Map]" ? new Map() : new Set();`
  //   `v.forEach((x, k) => {`
  //     `if (g === "[object Map]") {`
  //       `r.set(js_clone(k, d + 1), js_clone(x, d + 1));`
  //     `} else {`
  //       `r.add(js_clone(x, d + 1));`
  //     `}`
  //   `});`
  //   `return r;`
  // `}`
  body.push_back(mk::If(
      t, m.Or(m.TagIs("Map"), m.TagIs("Set")),
      mk::Block(
          t,
          {m.BailIf(m.Gt(m.Member(m.Id(n.v), "size"), m.Num(elems))),
           m.Const(n.r, mk::Cond(t, m.TagIs("Map"), mk::New(t, m.Id("Map"), {}),
                                 mk::New(t, m.Id("Set"), {}))),
           m.Stmt(m.Method(
               m.Id(n.v), "forEach",
               {mk::Arrow(
                   t, {n.x, n.k},
                   {mk::If(t, m.TagIs("Map"),
                           mk::Block(t, {m.Stmt(m.Method(m.Id(n.r), "set",
                                                         {clone(m.Id(n.k)),
                                                          clone(m.Id(n.x))}))}),
                           mk::Block(
                               t, {m.Stmt(m.Method(m.Id(n.r), "add",
                                                   {clone(m.Id(n.x))}))}))})})),
           m.Return(m.Id(n.r))})));
  // `const p = Object.getPrototypeOf(v);`
  body.push_back(
      m.Const(n.p, m.Static("Object", "getPrototypeOf", {m.Id(n.v)})));
  // `const k = Object.getOwnPropertyNames(v);`
  body.push_back(
      m.Const(n.k, m.Static("Object", "getOwnPropertyNames", {m.Id(n.v)})));
  // `if (g !== "[object Object]" || p !== Object.prototype && p !== null ||`
  //     `k.length > E || Object.getOwnPropertySymbols(v).length > 0) {`
  //   `throw bail;`
  // `}`
  body.push_back(m.BailIf(m.Or(
      m.Or(m.Or(m.Ne(m.Id(n.g), m.Str("[object Object]")),
                m.And(m.Ne(m.Id(n.p), m.Member(m.Id("Object"), "prototype")),
                      m.Ne(m.Id(n.p), mk::Null(t)))),
           m.Gt(m.Member(m.Id(n.k), "length"), m.Num(elems))),
      m.Gt(m.Member(m.Static("Object", "getOwnPropertySymbols", {m.Id(n.v)}),
                    "length"),
           m.Num(0)))));
  // `const r = Object.create(p);`
  body.push_back(m.Const(n.r, m.Static("Object", "create", {m.Id(n.p)})));
  // `for (let i = 0; i < k.length; i++) {`
  //   `const y = Object.getOwnPropertyDescriptor(v, k[i]);`
  //   `if (!("value" in y)) { throw bail; }`
  //   `y.value = js_clone(y.value, d + 1);`
  //   `Object.defineProperty(r, k[i], y);`
  // `}`
  body.push_back(m.Loop(
      m.Member(m.Id(n.k), "length"), nullptr,
      {m.Const(n.y, m.Static("Object", "getOwnPropertyDescriptor",
                             {m.Id(n.v), m.At(m.Id(n.k), m.Id(n.i))})),
       m.BailIf(
           mk::Unary(t, UnaryOp::kNot,
                     mk::Binary(t, BinaryOp::kIn, m.Str("value"), m.Id(n.y)))),
       m.Stmt(mk::Assign(t, m.Member(m.Id(n.y), "value"),
                         clone(m.Member(m.Id(n.y), "value")))),
       m.Stmt(m.Static("Object", "defineProperty",
                       {m.Id(n.r), m.At(m.Id(n.k), m.Id(n.i)), m.Id(n.y)}))}));
  // `return r;`
  body.push_back(m.Return(m.Id(n.r)));
  return m.Const(n.js_clone, mk::Arrow(t, {n.v, n.d}, std::move(body)));
}

// `const clone = (v) => {`
//   `try {`
//     `if (typeof d8 === "object" && d8 !== null && d8.serializer) {`
//       `const s = d8.serializer.serialize(v);`
//       `return s.byteLength > M ? bail : d8.serializer.deserialize(s);`
//     `}`
//     `return typeof structuredClone === "function" ? structuredClone(v)`
//                                                  `: js_clone(v, 0);`
//   `} catch (e) {`
//     `return bail;`
//   `}`
// `};`
// Returns a clone of `v`, or `bail`.
Statement* BuildClone(const Emitter& m) {
  const Names& n = m.n;
  Tree* t = m.t;
  auto serializer = [&] { return m.Member(m.Id("d8"), "serializer"); };
  Statement* fast_path = mk::If(
      t,
      m.And(m.And(m.TypeofIs("d8", "object"), m.Ne(m.Id("d8"), mk::Null(t))),
            serializer()),
      mk::Block(t,
                {m.Const(n.s, m.Method(serializer(), "serialize", {m.Id(n.v)})),
                 m.Return(mk::Cond(
                     t,
                     m.Gt(m.Member(m.Id(n.s), "byteLength"),
                          m.Num(kMaxCloneBytes.AsInt())),
                     m.Id(n.bail),
                     m.Method(serializer(), "deserialize", {m.Id(n.s)})))}));
  Statement* slow_path =
      m.Return(mk::Cond(t, m.TypeofIs("structuredClone", "function"),
                        m.Call("structuredClone", {m.Id(n.v)}),
                        m.Call(n.js_clone, {m.Id(n.v), m.Num(0)})));
  return m.Const(n.clone, mk::Arrow(t, {n.v},
                                    {mk::Try(t, {fast_path, slow_path}, n.e,
                                             {m.Return(m.Id(n.bail))})}));
}

// `const run = (v) => {`
//   `try {`
//     `return [1, fn(v[0], v[1]), ""];`
//   `} catch (e) {`
//     `let g = typeof e;`
//     `if (e !== null && g === "object") {`
//       `try {`
//         `const t = e.name;`
//         `if (typeof t === "string" && t.length > 0) { g = t; }`
//       `} catch {}`
//       `if (g === "RangeError") {`
//         `try {`
//           `const s = e.message;`
//           `if (typeof s === "string" && s.length > 0) { g += ": " + s; }`
//         `} catch {}`
//       `}`
//     `}`
//     `return [0, void 0, g];`
//   `}`
// `};`
// Calls the function with the arguments `v`. Returns the result, or the name
// of the exception. For `RangeError`, adds the message when it is a string.
Statement* BuildRun(const Emitter& m, std::string_view fn, size_t argc) {
  const Names& n = m.n;
  Tree* t = m.t;
  std::vector<Expression*> arguments;
  for (size_t i = 0; i < argc; i++) {
    arguments.push_back(m.At(n.v, static_cast<double>(i)));
  }
  Statement* read_name = mk::Try(
      t,
      {m.Const(n.t, m.Member(m.Id(n.e), "name")),
       mk::If(t,
              m.And(m.TypeofIs(n.t, "string"),
                    m.Gt(m.Member(m.Id(n.t), "length"), m.Num(0))),
              mk::Block(t, {m.Stmt(mk::Assign(t, m.Id(n.g), m.Id(n.t)))}))},
      "", {});
  Statement* read_message = mk::If(
      t, m.Eq(m.Id(n.g), m.Str("RangeError")),
      mk::Block(
          t,
          {mk::Try(t,
                   {m.Const(n.s, m.Member(m.Id(n.e), "message")),
                    mk::If(t,
                           m.And(m.TypeofIs(n.s, "string"),
                                 m.Gt(m.Member(m.Id(n.s), "length"), m.Num(0))),
                           mk::Block(t, {m.Append(n.g, m.Add(m.Str(": "),
                                                             m.Id(n.s)))}))},
                   "", {})}));
  Statement* inspect_object = mk::If(
      t, m.And(m.Ne(m.Id(n.e), mk::Null(t)), m.Eq(m.Id(n.g), m.Str("object"))),
      mk::Block(t, {read_name, read_message}));
  return m.Const(
      n.run,
      mk::Arrow(
          t, {n.v},
          {mk::Try(
              t,
              {m.Return(mk::Array(
                  t, {m.Num(1), m.Call(fn, std::move(arguments)), m.Str("")}))},
              n.e,
              {mk::Let(t, n.g, m.Typeof(m.Id(n.e))), inspect_object,
               m.Return(mk::Array(
                   t, {m.Num(0), mk::Unary(t, UnaryOp::kVoid, m.Num(0)),
                       m.Id(n.g)}))})}));
}

// `const key = (r, v) =>`
//     `[r[0] ? "return" : "throw " + r[2], canon(r[1], 0), canon(v, 0)];`
// The 3 texts that the harness compares: the exception, the result and the
// arguments after the call.
Statement* BuildKey(const Emitter& m) {
  const Names& n = m.n;
  Tree* t = m.t;
  return m.Const(
      n.key, mk::ArrowExpr(
                 t, {n.r, n.v},
                 mk::Array(t, {mk::Cond(t, m.At(n.r, 0), m.Str("return"),
                                        m.Add(m.Str("throw "), m.At(n.r, 2))),
                               m.Call(n.canon, {m.At(n.r, 1), m.Num(0)}),
                               m.Call(n.canon, {m.Id(n.v), m.Num(0)})})));
}

// `const cmp = (x, y) =>`
//     `x[0] !== y[0] ? 0 : x[1] !== y[1] ? 1 : x[2] !== y[2] ? 2 : 3;`
// Returns the index of the first text that differs in 2 results of `key`, or
// 3 if the results are equal. The harness uses it for the 2 unoptimized runs
// and for the optimized run.
Statement* BuildCmp(const Emitter& m) {
  const Names& n = m.n;
  Tree* t = m.t;
  auto differs = [&](double i) { return m.Ne(m.At(n.x, i), m.At(n.y, i)); };
  return m.Const(
      n.cmp,
      mk::ArrowExpr(
          t, {n.x, n.y},
          mk::Cond(t, differs(0), m.Num(0),
                   mk::Cond(t, differs(1), m.Num(1),
                            mk::Cond(t, differs(2), m.Num(2), m.Num(3))))));
}

// The text that identifies a harness: the hash of its printed block. The
// block has its own id in a string literal. The hash is for the block with
// an empty literal.
std::string HarnessId(const fast::BlockStatement* block) {
  return StringPrintf("%016llx", static_cast<unsigned long long>(
                                     Program::HashSource(fast::Print(block))));
}

// What the harness compares, and how.
struct Plan {
  std::string_view fn;
  // The expressions of the arguments. The harness owns them.
  std::vector<Expression*> arguments;
  bool maglev = false;
};

// Builds the harness statement:
//   `try { <helpers> <compare> } catch {}`
Statement* BuildHarness(Builder& b, const Plan& plan) {
  Tree* t = b.tree();
  const Names n = MakeNames(b);
  const Emitter m(t, n);
  auto report = [&](std::string_view outcome) -> Statement* {
    return m.Stmt(m.Call(n.out, {m.Str(std::string(kSelfDiffBailSentinel) +
                                       std::string(outcome))}));
  };
  // The else branch of an `if` statement: a report of `outcome`.
  auto bail = [&](SelfDiffOutcome outcome) -> Statement* {
    return mk::Block(t, {report(SelfDiffOutcomeName(outcome))});
  };

  std::vector<Statement*> body = {
      BuildOut(m),
      m.Const(n.bail, mk::Object(t, {})),
      BuildCanon(m),
      BuildJsClone(m),
      BuildClone(m),
      BuildRun(m, plan.fn, plan.arguments.size()),
      BuildKey(m),
      BuildCmp(m),
      // `const a0 = [arguments];` The values of the program. No call gets
      // them.
      m.Const(n.a0, mk::Array(t, plan.arguments)),
      // `const a1 = clone(a0);` and the same for `a2` and `a3`.
      m.Const(n.a1, m.Call(n.clone, {m.Id(n.a0)})),
      m.Const(n.a2, m.Call(n.clone, {m.Id(n.a0)})),
      m.Const(n.a3, m.Call(n.clone, {m.Id(n.a0)})),
  };

  // The optimized run and the comparison.
  std::vector<Statement*> compare;
  // `for (let i = 0; i < W; i++) {`
  //   `const warm = clone(a0);`
  //   `if (warm !== bail) { run(warm); }`
  // `}`
  compare.push_back(
      m.Loop(m.Num(kWarmupCalls.AsInt()), nullptr,
             {m.Const(n.warm, m.Call(n.clone, {m.Id(n.a0)})),
              mk::If(t, m.Ne(m.Id(n.warm), m.Id(n.bail)),
                     mk::Block(t, {m.Stmt(m.Call(n.run, {m.Id(n.warm)}))}))}));
  // `%OptimizeMaglevOnNextCall(fn);` or `%OptimizeFunctionOnNextCall(fn);`
  compare.push_back(m.Stmt(m.Native(
      plan.maglev ? "OptimizeMaglevOnNextCall" : "OptimizeFunctionOnNextCall",
      plan.fn)));
  // `const ro = run(a3);`
  // This call also runs with `--jitless`. Then no optimized code runs, and a
  // difference shows a function that is not pure.
  compare.push_back(m.Const(n.ro, m.Call(n.run, {m.Id(n.a3)})));
  // `const tier = %ActiveTierIsMaglev(fn) ? "maglev" :`
  //              `%ActiveTierIsTurbofan(fn) ? "turbofan" : "unopt";`
  compare.push_back(m.Const(
      n.tier,
      mk::Cond(t, m.Native("ActiveTierIsMaglev", plan.fn), m.Str("maglev"),
               mk::Cond(t, m.Native("ActiveTierIsTurbofan", plan.fn),
                        m.Str("turbofan"), m.Str("unopt")))));
  // `const ko = key(ro, a3);`
  compare.push_back(m.Const(n.ko, m.Call(n.key, {m.Id(n.ro), m.Id(n.a3)})));
  // `const kind = cmp(k1, ko);`
  compare.push_back(m.Const(n.kind, m.Call(n.cmp, {m.Id(n.k1), m.Id(n.ko)})));
  // `if (kind < 3) {`
  //   `out("__SELFDIFF__ " + JSON.stringify({`
  //       `fn: "f", tier: tier, kind: ["exc", "ret", "arg"][kind],`
  //       `ref: k1[kind].slice(0, L), opt: ko[kind].slice(0, L), id: "..."}));`
  // `}`
  auto result = [&](std::string_view keys) {
    return m.Method(m.At(m.Id(keys), m.Id(n.kind)), "slice",
                    {m.Num(0), m.Num(kMaxReportChars.AsInt())});
  };
  fast::StringLiteral* id = mk::Str(t, "");
  Expression* fields = mk::Object(
      t,
      {mk::Prop(t, "fn", m.Str(plan.fn)), mk::Prop(t, "tier", m.Id(n.tier)),
       mk::Prop(t, "kind",
                m.At(mk::Array(t, {m.Str("exc"), m.Str("ret"), m.Str("arg")}),
                     m.Id(n.kind))),
       mk::Prop(t, "ref", result(n.k1)), mk::Prop(t, "opt", result(n.ko)),
       mk::Prop(t, "id", id)});
  compare.push_back(mk::If(
      t, m.Lt(m.Id(n.kind), m.Num(3)),
      mk::Block(t, {m.Stmt(m.Call(n.out, {m.Add(m.Str(kSelfDiffSentinel),
                                                m.Static("JSON", "stringify",
                                                         {fields}))}))})));
  // `out("__SELFDIFF_BAIL__ " + (tier === "unopt" ? "unopt" : (r1[0] ? "ok" :`
  // `"throw")));`
  compare.push_back(m.Stmt(m.Call(
      n.out,
      {m.Add(m.Str(kSelfDiffBailSentinel),
             mk::Cond(t, m.Eq(m.Id(n.tier), m.Str("unopt")),
                      m.Str(SelfDiffOutcomeName(SelfDiffOutcome::kUnopt)),
                      mk::Cond(t, m.At(n.r1, 0),
                               m.Str(SelfDiffOutcomeName(SelfDiffOutcome::kOk)),
                               m.Str(SelfDiffOutcomeName(
                                   SelfDiffOutcome::kThrow)))))})));

  // The 2 unoptimized runs.
  std::vector<Statement*> baseline = {
      // An earlier optimization of the program must not run here.
      m.Stmt(m.Native("DeoptimizeFunction", plan.fn)),
      m.Stmt(m.Native("PrepareFunctionForOptimization", plan.fn)),
      m.Const(n.r1, m.Call(n.run, {m.Id(n.a1)})),
      m.Const(n.r2, m.Call(n.run, {m.Id(n.a2)})),
      m.Const(n.k1, m.Call(n.key, {m.Id(n.r1), m.Id(n.a1)})),
      m.Const(n.k2, m.Call(n.key, {m.Id(n.r2), m.Id(n.a2)})),
  };
  // `if (cmp(k1, k2) === 3) {`
  //   `if (!(%ActiveTierIsMaglev(fn) || %ActiveTierIsTurbofan(fn))) {`
  //     `<compare>`
  //   `} else { out("__SELFDIFF_BAIL__ early_tier"); }`
  // `} else { out("__SELFDIFF_BAIL__ impure"); }`
  Statement* tier_check = mk::If(
      t,
      mk::Unary(t, UnaryOp::kNot,
                m.Or(m.Native("ActiveTierIsMaglev", plan.fn),
                     m.Native("ActiveTierIsTurbofan", plan.fn))),
      mk::Block(t, std::move(compare)), bail(SelfDiffOutcome::kEarlyTier));
  baseline.push_back(
      mk::If(t, m.Eq(m.Call(n.cmp, {m.Id(n.k1), m.Id(n.k2)}), m.Num(3)),
             mk::Block(t, {tier_check}), bail(SelfDiffOutcome::kImpure)));

  // `if (a1 !== bail && a2 !== bail && a3 !== bail &&`
  //     `canon(a1, 0) === canon(a0, 0)) {`
  //   `<baseline>`
  // `} else { out("__SELFDIFF_BAIL__ clone"); }`
  // A clone that does not have the text of the original lost a part of it.
  auto cloned = [&](std::string_view name) {
    return m.Ne(m.Id(name), m.Id(n.bail));
  };
  body.push_back(
      mk::If(t,
             m.And(m.And(m.And(cloned(n.a1), cloned(n.a2)), cloned(n.a3)),
                   m.Eq(m.Call(n.canon, {m.Id(n.a1), m.Num(0)}),
                        m.Call(n.canon, {m.Id(n.a0), m.Num(0)}))),
             mk::Block(t, std::move(baseline)), bail(SelfDiffOutcome::kClone)));
  // An exception in the harness must not change the result of the program.
  fast::TryStatement* harness = mk::Try(t, std::move(body), "", {});
  id->value = HarnessId(harness->block);
  return harness;
}

// Finds the block of the harness with the id `id` below `root`. Returns
// nullptr if the tree has no such block, or if the text of the block
// changed after SelfDiff made it.
fast::BlockStatement* FindIntactHarness(Node* root, const std::string& id) {
  std::vector<fast::BlockStatement*> blocks;
  fast::BlockStatement* found = nullptr;
  auto visit = [&](auto& self, Node* node) -> void {
    if (found != nullptr) {
      return;
    }
    auto* block = node->As<fast::BlockStatement>();
    if (block != nullptr) {
      blocks.push_back(block);
    }
    auto* literal = node->As<fast::StringLiteral>();
    if (literal != nullptr && literal->value == id) {
      // The hash is for the block with an empty literal. A parsed literal
      // also has its source text.
      const std::string_view raw = literal->raw;
      literal->value.clear();
      literal->raw = {};
      for (auto it = blocks.rbegin(); it != blocks.rend(); ++it) {
        if (HarnessId(*it) == id) {
          found = *it;
          break;
        }
      }
      literal->value = id;
      literal->raw = raw;
    }
    fast::ForEachChild(node, [&](Node* child) { self(self, child); });
    if (block != nullptr) {
      blocks.pop_back();
    }
  };
  visit(visit, root);
  return found;
}

// A small argument for a function without a call that the harness can copy.
Expression* LiteralArgument(Tree* t, Random& rng) {
  switch (rng.Index(6)) {
    case 0:
      return mk::Num(t, 0);
    case 1:
      return mk::Unary(t, UnaryOp::kMinus, mk::Num(t, 0));
    case 2:
      return mk::Num(t, 1.5);
    case 3:
      return mk::Str(t, "");
    case 4:
      return mk::Array(t, {mk::Num(t, 1), mk::Num(t, 2)});
    default:
      return mk::Object(t, {mk::Prop(t, "a", mk::Num(t, 1))});
  }
}

// Returns the reason if `SelfDiff` cannot use `fn`. Else fills `candidate`
// and `loops`.
const char* Examine(Builder& b, Node* fn, Candidate* candidate, int* loops) {
  if (const char* reason = DescribeCandidate(b, fn, candidate)) {
    return reason;
  }
  PurityChecker checker(b, *candidate);
  const char* reason = checker.Check();
  *loops = checker.loops();
  return reason;
}

// Exact V8 stack-limit and allocation-limit `RangeError` messages from
// `src/common/message-template.h` and `src/wasm/wasm-js.cc`. Keep this list
// equal to `KNOWN_RANGE_ERROR_MESSAGES` in `tools/confirm_self_diff.py`.
constexpr std::string_view kKnownRangeErrorMessages[] = {
    "Maximum call stack size exceeded",
    "Array buffer allocation failed",
    "could not allocate memory",
    "Unable to grow instance memory",
};

bool IsKnownRangeErrorText(std::string_view text) {
  constexpr std::string_view kPrefix = "throw RangeError: ";
  if (!text.starts_with(kPrefix)) {
    return false;
  }
  const std::string_view message = text.substr(kPrefix.size());
  for (std::string_view known : kKnownRangeErrorMessages) {
    if (message.find(known) != std::string_view::npos) {
      return true;
    }
  }
  return false;
}

}  // namespace

const char* SelfDiffOutcomeName(SelfDiffOutcome outcome) {
  switch (outcome) {
    case SelfDiffOutcome::kImpure:
      return "impure";
    case SelfDiffOutcome::kClone:
      return "clone";
    case SelfDiffOutcome::kEarlyTier:
      return "early_tier";
    case SelfDiffOutcome::kThrow:
      return "throw";
    case SelfDiffOutcome::kOk:
      return "ok";
    case SelfDiffOutcome::kUnopt:
      return "unopt";
  }
  return "";
}

std::string SelfDiffReport::Key() const {
  return tier + "|" + kind + "|" + fn + "|" + ref + "|" + opt;
}

bool IsKnownSelfDiff(const SelfDiffReport& report) {
  // Keep this rule equal to `is_known_diff` in `tools/confirm_self_diff.py`.
  return report.kind == "exc" && (IsKnownRangeErrorText(report.ref) ||
                                  IsKnownRangeErrorText(report.opt));
}

void ScanSelfDiffOutput(std::string_view fuzzout,
                        std::vector<SelfDiffReport>* reports,
                        uint64_t* outcomes, uint64_t* unopt_diffs) {
  size_t start = 0;
  while (start < fuzzout.size()) {
    size_t end = fuzzout.find('\n', start);
    if (end == std::string_view::npos) {
      end = fuzzout.size();
    }
    std::string_view line = fuzzout.substr(start, end - start);
    start = end + 1;
    if (line.starts_with(kSelfDiffBailSentinel)) {
      line.remove_prefix(kSelfDiffBailSentinel.size());
      for (int i = 0; i < kNumSelfDiffOutcomes; i++) {
        if (line == SelfDiffOutcomeName(static_cast<SelfDiffOutcome>(i))) {
          outcomes[i]++;
        }
      }
      continue;
    }
    if (!line.starts_with(kSelfDiffSentinel)) {
      continue;
    }
    line.remove_prefix(kSelfDiffSentinel.size());
    JsonValue json;
    std::string error;
    if (!JsonValue::Parse(line, &json, &error) || !json.is_object()) {
      continue;
    }
    SelfDiffReport report;
    report.fn = json.GetString("fn", "");
    report.tier = json.GetString("tier", "");
    report.kind = json.GetString("kind", "");
    report.ref = json.GetString("ref", "");
    report.opt = json.GetString("opt", "");
    report.id = json.GetString("id", "");
    const bool optimized = report.tier == "maglev" || report.tier == "turbofan";
    const bool known_kind =
        report.kind == "exc" || report.kind == "ret" || report.kind == "arg";
    // The program can write any text to fuzzout. Keep only a report that a
    // harness can write.
    const size_t limit = static_cast<size_t>(kMaxReportChars.max());
    const bool valid_shape =
        known_kind && !report.fn.empty() && report.fn.size() <= limit &&
        report.ref.size() <= limit && report.opt.size() <= limit;
    if (optimized && valid_shape) {
      reports->push_back(std::move(report));
    } else if (report.tier == "unopt" && valid_shape &&
               unopt_diffs != nullptr) {
      (*unopt_diffs)++;
    }
  }
}

bool VerifySelfDiffReport(fast::Tree* tree, const SelfDiffReport& report) {
  if (report.id.empty()) {
    return false;
  }
  fast::BlockStatement* harness = FindIntactHarness(tree->root(), report.id);
  if (harness == nullptr) {
    return false;
  }
  // The function of the harness: the argument of `%DeoptimizeFunction`.
  Identifier* name = nullptr;
  fast::Walk(harness, [&](Node* node) {
    auto* native = node->As<fast::NativeCallExpression>();
    if (name == nullptr && native != nullptr &&
        native->name == "DeoptimizeFunction" && native->arguments.size() == 1) {
      name = native->arguments[0]->As<Identifier>();
    }
    return name == nullptr;
  });
  if (name == nullptr || name->name != report.fn) {
    return false;
  }
  // A light mutation of `redline selfdiff` can change the function of a
  // harness that a corpus file already had, or a function that it calls.
  // It can also add a dynamic scope or shadow a harness global.
  Random rng(0);
  Builder b(tree, &rng);
  const Scope* harness_scope = b.scopes().ScopeOf(harness);
  if (harness_scope == nullptr || harness_scope->is_dynamic()) {
    return false;
  }
  for (std::string_view global : kHarnessGlobals) {
    if (harness_scope->Lookup(global) != nullptr) {
      return false;
    }
  }
  const Binding* binding = b.scopes().BindingOf(name);
  Node* fn = binding != nullptr ? FunctionOfBinding(binding) : nullptr;
  Candidate candidate;
  int loops = 0;
  return fn != nullptr && Examine(b, fn, &candidate, &loops) == nullptr;
}

std::string SelfDiffClaimer::Claim(const SelfDiffReport& report,
                                   const std::string& source) {
  const std::string key = report.Key();
  const std::string name = StringPrintf(
      "diff_%016llx.js", static_cast<unsigned long long>(
                             Program::HashSource(key + "\n" + source)));
  std::scoped_lock<std::mutex> lock(mutex_);
  if (claimed_ >= kMaxSaved.AsInt() || kMaxSavedPerKey.AsInt() <= 0 ||
      seen_.contains(name)) {
    return "";
  }
  int& count = key_counts_[key];
  if (count >= kMaxSavedPerKey.AsInt()) {
    return "";
  }
  count++;
  claimed_++;
  seen_.insert(name);
  return name;
}

bool InsertSelfDiffHarness(Builder& b, SelfDiffTier tier) {
  std::vector<Node*> functions =
      b.Collect([](Node* n) { return n->IsFunction(); });
  Random& rng = b.rng();
  for (int tries = kMaxCandidates.AsInt(); tries > 0 && !functions.empty();
       tries--) {
    const size_t pick = rng.Index(functions.size());
    Node* fn = functions[pick];
    functions[pick] = functions.back();
    functions.pop_back();

    Candidate candidate;
    int loops = 0;
    if (Examine(b, fn, &candidate, &loops) != nullptr) {
      continue;
    }
    Plan plan;
    plan.fn = candidate.binding->name;
    Builder::Slot slot;
    std::vector<CallSite> sites = CollectCallSites(b, candidate);
    if (!sites.empty()) {
      // The arguments of a call that the program makes.
      const CallSite& site = sites[rng.Index(sites.size())];
      for (const Expression* argument : site.call->arguments) {
        plan.arguments.push_back(b.tree()->Clone(argument));
      }
      slot = site.slot;
    } else if (loops == 0 && IsAnchor(b, candidate.declaration, &slot)) {
      // No call gives arguments. New arguments can make a loop long, thus
      // only a function without a loop gets them.
      for (size_t i = 0; i < candidate.data->params.size(); i++) {
        plan.arguments.push_back(LiteralArgument(b.tree(), rng));
      }
    } else {
      continue;
    }
    plan.maglev = tier == SelfDiffTier::kMaglev;
    b.Insert(slot, BuildHarness(b, plan));
    return true;
  }
  return false;
}

std::string SelfDiffRejectReasonForTest(Builder& b, std::string_view name) {
  const Binding* binding = b.scopes().root()->Lookup(name);
  Node* fn = binding != nullptr ? FunctionOfBinding(binding) : nullptr;
  if (fn == nullptr) {
    return "binding";
  }
  Candidate candidate;
  int loops = 0;
  const char* reason = Examine(b, fn, &candidate, &loops);
  return reason != nullptr ? reason : "";
}

}  // namespace redline
