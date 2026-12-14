// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/generators/v8_wasm_generator.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "experimental/redline/core/ast_builder.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/generators/wasm_module.h"
#include "experimental/redline/wasm/typing.h"
#include "experimental/redline/wasm/v8_random_module.h"

namespace redline {

namespace {

using fast::BinaryOp;
using fast::Expression;
using fast::Node;
using fast::Statement;
using fast::Tree;
using fast::UnaryOp;

REDLINE_TUNABLE(kMinInputBytes, "generators.V8WasmModule.min_input_bytes", 32,
                1, 4096, "minimum random input bytes for V8's Wasm generator");
REDLINE_TUNABLE(kMaxInputBytes, "generators.V8WasmModule.max_input_bytes", 512,
                1, 4096, "maximum random input bytes for V8's Wasm generator");
REDLINE_TUNABLE(kInitExprProb, "generators.V8WasmModule.init_expr_chance", 0.10,
                0, 1,
                "probability of using GenerateWasmModuleForInitExpressions");
REDLINE_TUNABLE(kDeoptProb, "generators.V8WasmModule.deopt_chance", 0.15, 0, 1,
                "probability of using GenerateWasmModuleForDeopt");
REDLINE_TUNABLE(kRevecProb, "generators.V8WasmModule.revec_chance", 0.10, 0, 1,
                "probability of using GenerateWasmModuleForRevec");
REDLINE_TUNABLE(kWeightMvp, "generators.V8WasmModule.mvp_weight", 1, 0, 100,
                "selection weight for MVP options");
REDLINE_TUNABLE(kWeightSimd, "generators.V8WasmModule.simd_weight", 1, 0, 100,
                "selection weight for Simd options");
REDLINE_TUNABLE(kWeightWasmGc, "generators.V8WasmModule.wasmgc_weight", 2, 0,
                100, "selection weight for WasmGC options");
REDLINE_TUNABLE(kWeightAll, "generators.V8WasmModule.all_weight", 4, 0, 100,
                "selection weight for All options");
REDLINE_TUNABLE(kImportProb, "generators.V8WasmModule.import_chance", 0.5, 0, 1,
                "probability of adding JS function imports");
REDLINE_TUNABLE(kMaxImports, "generators.V8WasmModule.max_imports", 3, 0, 16,
                "maximum JS functions passed as imports");
REDLINE_TUNABLE(kMaxImportParams, "generators.V8WasmModule.max_import_params",
                3, 0, 8, "maximum parameters of one imported JS function");
REDLINE_TUNABLE(kMaxImportResults, "generators.V8WasmModule.max_import_results",
                2, 0, 4, "maximum results of one imported JS function");
REDLINE_TUNABLE(kLoopProb, "generators.V8WasmModule.loop_chance", 0.75, 0, 1,
                "probability of calling exports inside a tier-up loop");
REDLINE_TUNABLE(kLoopMinIters, "generators.V8WasmModule.loop_min_iterations", 4,
                1, 200, "minimum loop iterations for export calls");
REDLINE_TUNABLE(kLoopMaxIters, "generators.V8WasmModule.max_loop_iterations",
                16, 1, 500, "maximum loop iterations for export calls");
REDLINE_TUNABLE(kTierUpProb, "generators.V8WasmModule.tier_up_chance", 0.75, 0,
                1, "probability of calling %WasmTierUpFunction on an export");
REDLINE_TUNABLE(kDeoptMainProb, "generators.V8WasmModule.deopt_main_chance",
                0.5, 0, 1,
                "probability of tiering up main instead of the outer inlinee");
REDLINE_TUNABLE(kEdgeArgProb, "generators.V8WasmModule.edge_arg_chance", 0.3, 0,
                1, "probability of passing an edge literal as an argument");
REDLINE_TUNABLE(kArgRange, "generators.V8WasmModule.arg_range", 100, 1, 10000,
                "magnitude limit for random numeric export arguments");
REDLINE_TUNABLE(kNullRefProb, "generators.V8WasmModule.null_ref_chance", 0.5, 0,
                1, "probability of passing null for a nullable reference");
REDLINE_TUNABLE(kMaxSeededTypeRetries,
                "generators.V8WasmModule.max_seeded_type_retries", 4, 0, 16,
                "maximum retries when a seeded import uses a multi-type group");

std::vector<uint8_t> DrawSeedBytes(Random& r, int min_len, int max_len) {
  const size_t byte_len = static_cast<size_t>(r.Range(min_len, max_len));
  std::vector<uint8_t> seed_bytes(byte_len);
  for (size_t i = 0; i < byte_len; ++i) {
    seed_bytes[i] = static_cast<uint8_t>(r.Next() & 0xffu);
  }
  return seed_bytes;
}

bool AllRuntimeImportsStandalone(const wasm::ModuleAnalysis& analysis) {
  for (const wasm::ImportInfo& imp : analysis.imports) {
    if (imp.kind != wasm::ImportExportKind::kFunction ||
        imp.builtin_kind != wasm::BuiltinImportKind::kNone) {
      continue;
    }
    if (imp.index >= analysis.function_sig_indices.size() ||
        !analysis.IsStandaloneFinalFuncType(
            analysis.function_sig_indices[imp.index])) {
      return false;
    }
  }
  return true;
}

Statement* GuardedStmt(GenContext& ctx, std::vector<Statement*> body) {
  return mk::Try(ctx.tree(), std::move(body), ctx.builder.FreshName("e"), {});
}

// Builds a non-negative `NumericLiteral`, wrapping negative values in unary `-`
// so printed output matches the parsed AST on round-trip.
Expression* MakeNum(Tree* t, double value) {
  if (value < 0.0) {
    return mk::Unary(t, UnaryOp::kMinus, mk::Num(t, -value));
  }
  return mk::Num(t, value);
}

Statement* GuardedTierUp(GenContext& ctx, CodeGen& cg,
                         std::string_view fn_name) {
  Tree* t = ctx.tree();
  Expression* is_fn =
      mk::Binary(t, BinaryOp::kStrictEq,
                 mk::Unary(t, UnaryOp::kTypeof, mk::Id(t, fn_name)),
                 mk::Str(t, "function"));
  return mk::If(t, is_fn,
                mk::Block(t, {cg.Stmt(mk::Native(t, "WasmTierUpFunction",
                                                 {mk::Id(t, fn_name)}))}));
}

bool IsJsCompatibleValueType(const wasm::ValueType& vt) {
  if (vt.shared) {
    return false;
  }
  using K = wasm::ValueTypeKind;
  switch (vt.kind) {
    case K::kV128:
    case K::kI8:
    case K::kI16:
    case K::kF16:
    case K::kExnRef:
    case K::kNoExnRef:
    case K::kContRef:
    case K::kNoContRef:
    case K::kWaitqueueRef:
    case K::kNoWaitqueueRef:
    case K::kStringViewWtf8:
    case K::kStringViewWtf16:
    case K::kStringViewIter:
    case K::kVoid:
    case K::kTop:
    case K::kBottom:
      return false;
    default:
      return true;
  }
}

bool CanPassFromJs(const wasm::ValueType& vt, bool allow_natives,
                   bool has_func_ref) {
  if (!IsJsCompatibleValueType(vt)) {
    return false;
  }
  using K = wasm::ValueTypeKind;
  if (!vt.IsRef() || vt.nullable) {
    return true;
  }
  switch (vt.kind) {
    case K::kExternRef:
    case K::kAnyRef:
    case K::kEqRef:
    case K::kI31Ref:
    case K::kStringRef:
    case K::kExternString:
      return true;
    case K::kStructRef:
    case K::kArrayRef:
      return allow_natives;
    case K::kFuncRef:
      return has_func_ref;
    default:
      return false;
  }
}

bool IsJsCallableSignature(const wasm::FunctionSignature& sig,
                           bool allow_natives, bool has_func_ref) {
  for (const wasm::ValueType& r : sig.results) {
    if (!IsJsCompatibleValueType(r)) {
      return false;
    }
  }
  for (const wasm::ValueType& p : sig.params) {
    if (!CanPassFromJs(p, allow_natives, has_func_ref)) {
      return false;
    }
  }
  return true;
}

JsType JsTypeForWasm(const wasm::ValueType& vt) {
  if (vt.kind == wasm::ValueTypeKind::kI64) {
    return JsType::kBigInt;
  }
  if (vt.IsRef()) {
    return JsType::kObject;
  }
  return JsType::kNumber;
}

// Builds a JavaScript value that satisfies `vt` as a return value from an
// imported JavaScript function.
Expression* DefaultJsResultForType(GenContext& ctx, const wasm::ValueType& vt) {
  Tree* t = ctx.tree();
  using K = wasm::ValueTypeKind;
  if (vt.kind == K::kI64) {
    return mk::BigInt(t, "0");
  }
  if (vt.IsNumeric()) {
    return mk::Num(t, 0);
  }
  if (vt.nullable) {
    return mk::Null(t);
  }
  switch (vt.kind) {
    case K::kExternRef:
    case K::kStringRef:
    case K::kExternString:
      return mk::Str(t, "wasm");
    case K::kAnyRef:
    case K::kEqRef:
    case K::kI31Ref:
      return mk::Num(t, 0);
    case K::kStructRef:
      return ctx.natives
                 ? static_cast<Expression*>(mk::Native(t, "WasmStruct", {}))
                 : static_cast<Expression*>(mk::Null(t));
    case K::kArrayRef:
      return ctx.natives
                 ? static_cast<Expression*>(mk::Native(t, "WasmArray", {}))
                 : static_cast<Expression*>(mk::Null(t));
    default:
      return mk::Null(t);
  }
}

// Builds a JavaScript arrow function matching one imported Wasm signature.
Expression* BuildImportFunction(GenContext& ctx,
                                const wasm::FunctionSignature& sig) {
  Tree* t = ctx.tree();
  std::vector<std::string_view> params;
  params.reserve(sig.params.size());
  for (size_t i = 0; i < sig.params.size(); ++i) {
    params.push_back(ctx.builder.FreshName("p"));
  }
  std::vector<Statement*> body;
  if (sig.results.size() == 1) {
    body.push_back(
        mk::Return(t, DefaultJsResultForType(ctx, sig.results.front())));
  } else if (sig.results.size() > 1) {
    std::vector<Expression*> elements;
    elements.reserve(sig.results.size());
    for (const wasm::ValueType& r : sig.results) {
      elements.push_back(DefaultJsResultForType(ctx, r));
    }
    body.push_back(mk::Return(t, mk::Array(t, std::move(elements))));
  }
  return mk::Arrow(t, std::move(params), std::move(body));
}

// Builds a JavaScript argument that fits `vt` for calling an exported Wasm
// function.
Expression* JsArgForType(GenContext& ctx, const wasm::ValueType& vt,
                         std::string_view fallback_wasm_fn) {
  Tree* t = ctx.tree();
  Random& r = ctx.rng();
  using K = wasm::ValueTypeKind;

  if (vt.IsRef()) {
    if (vt.nullable && r.Chance(kNullRefProb())) {
      return mk::Null(t);
    }
    switch (vt.kind) {
      case K::kFuncRef:
        return !fallback_wasm_fn.empty()
                   ? static_cast<Expression*>(mk::Id(t, fallback_wasm_fn))
                   : static_cast<Expression*>(mk::Null(t));
      case K::kStructRef:
        return ctx.natives
                   ? static_cast<Expression*>(mk::Native(t, "WasmStruct", {}))
                   : static_cast<Expression*>(mk::Null(t));
      case K::kArrayRef:
        return ctx.natives
                   ? static_cast<Expression*>(mk::Native(t, "WasmArray", {}))
                   : static_cast<Expression*>(mk::Null(t));
      case K::kI31Ref:
        return MakeNum(t, static_cast<double>(
                              r.Range(-kArgRange.AsInt(), kArgRange.AsInt())));
      case K::kEqRef: {
        const size_t k = r.Index(ctx.natives ? 3 : 1);
        if (k == 1) {
          return mk::Native(t, "WasmStruct", {});
        }
        if (k == 2) {
          return mk::Native(t, "WasmArray", {});
        }
        return MakeNum(t, static_cast<double>(
                              r.Range(-kArgRange.AsInt(), kArgRange.AsInt())));
      }
      case K::kStringRef:
      case K::kExternString:
        return mk::Str(t, r.Pick({"", "wasm", "redline"}));
      case K::kExternRef:
      case K::kAnyRef: {
        const size_t k = r.Index(ctx.natives ? 6 : 4);
        if (k == 0) {
          return MakeNum(t, static_cast<double>(r.Range(-kArgRange.AsInt(),
                                                        kArgRange.AsInt())));
        }
        if (k == 1) {
          return mk::Str(t, r.Pick({"wasm", "redline"}));
        }
        if (k == 2) {
          return mk::Object(t, {mk::Prop(t, "x", mk::Num(t, 1))});
        }
        if (k == 3) {
          return mk::Array(t, {mk::Num(t, 1), mk::Num(t, 2)});
        }
        if (k == 4) {
          return mk::Native(t, "WasmStruct", {});
        }
        return mk::Native(t, "WasmArray", {});
      }
      default:
        return mk::Null(t);
    }
  }

  const int bound = kArgRange.AsInt();
  if (vt.kind == K::kI64) {
    if (r.Chance(kEdgeArgProb())) {
      static constexpr const char* kPos[] = {
          "0", "1", "42", "2147483647", "4294967296", "9007199254740992"};
      static constexpr const char* kNeg[] = {"1", "42", "2147483648",
                                             "9007199254740992"};
      if (r.Coin()) {
        return mk::BigInt(t, kPos[r.Index(std::size(kPos))]);
      }
      return mk::Unary(t, UnaryOp::kMinus,
                       mk::BigInt(t, kNeg[r.Index(std::size(kNeg))]));
    }
    const int64_t val = r.Range(-bound, bound);
    if (val < 0) {
      return mk::Unary(t, UnaryOp::kMinus, mk::BigInt(t, std::to_string(-val)));
    }
    return mk::BigInt(t, std::to_string(val));
  }

  if (vt.kind == K::kI32) {
    if (r.Chance(kEdgeArgProb())) {
      static constexpr double kEdges[] = {0,  1,     -1,         7,
                                          16, 65535, 2147483647, -2147483648.0};
      return MakeNum(t, kEdges[r.Index(std::size(kEdges))]);
    }
    return MakeNum(t, static_cast<double>(r.Range(-bound, bound)));
  }

  if (r.Chance(kEdgeArgProb())) {
    const size_t k = r.Index(5);
    if (k == 0) {
      return mk::Id(t, "NaN");
    }
    if (k == 1) {
      return mk::Id(t, "Infinity");
    }
    if (k == 2) {
      return mk::Unary(t, UnaryOp::kMinus, mk::Id(t, "Infinity"));
    }
    if (k == 3) {
      return mk::Unary(t, UnaryOp::kMinus, mk::Num(t, 0));
    }
    return mk::Num(t, 1.5);
  }
  return mk::Num(t, r.Double() * static_cast<double>(bound));
}

wasm::ValueType PickImportValueType(Random& r, wasm::V8GenOptions options) {
  static constexpr wasm::ValueType kNumericTypes[] = {
      wasm::ValueType::I32(),
      wasm::ValueType::I64(),
      wasm::ValueType::F32(),
      wasm::ValueType::F64(),
  };
  if (options != wasm::V8GenOptions::kWasmGc &&
      options != wasm::V8GenOptions::kAll) {
    return kNumericTypes[r.Index(std::size(kNumericTypes))];
  }
  static constexpr wasm::ValueType kGcTypes[] = {
      wasm::ValueType::I32(),
      wasm::ValueType::I64(),
      wasm::ValueType::F32(),
      wasm::ValueType::F64(),
      wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kExternRef, true),
      wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kAnyRef, true),
      wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kEqRef, true),
      wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kI31Ref, true),
      wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kFuncRef, true),
  };
  return kGcTypes[r.Index(std::size(kGcTypes))];
}

std::vector<wasm::FunctionPort> MakeRandomImports(Random& r,
                                                  wasm::V8GenOptions options) {
  std::vector<wasm::FunctionPort> imports;
  const int max_imports = kMaxImports.AsInt();
  if (max_imports <= 0 || !r.Chance(kImportProb())) {
    return imports;
  }
  const int count =
      1 + static_cast<int>(r.Index(static_cast<size_t>(max_imports)));
  const int max_params = kMaxImportParams.AsInt();
  const int max_results = kMaxImportResults.AsInt();
  imports.reserve(static_cast<size_t>(count));
  for (int i = 0; i < count; ++i) {
    wasm::FunctionPort port;
    port.module_name = "m";
    port.name = "f" + std::to_string(i);
    const int n_params =
        static_cast<int>(r.Range(0, static_cast<int64_t>(max_params)));
    const int n_results =
        static_cast<int>(r.Range(0, static_cast<int64_t>(max_results)));
    port.sig.params.reserve(static_cast<size_t>(n_params));
    for (int p = 0; p < n_params; ++p) {
      port.sig.params.push_back(PickImportValueType(r, options));
    }
    port.sig.results.reserve(static_cast<size_t>(n_results));
    for (int res = 0; res < n_results; ++res) {
      port.sig.results.push_back(PickImportValueType(r, options));
    }
    imports.push_back(std::move(port));
  }
  return imports;
}

bool TryMapV8SeedValType(const wasm::ValueType& vt, bool allow_gc,
                         wasm::ValueType* out) {
  if (vt.shared || vt.exact || vt.IsIndexedRef()) {
    return false;
  }
  using K = wasm::ValueTypeKind;
  switch (vt.kind) {
    case K::kI32:
    case K::kI64:
    case K::kF32:
    case K::kF64:
      *out = vt;
      return true;
    case K::kFuncRef:
      if (!allow_gc || !vt.nullable) {
        return false;
      }
      *out = wasm::ValueType::AbstractRef(vt.kind, true);
      return true;
    case K::kExternRef:
    case K::kAnyRef:
    case K::kEqRef:
    case K::kI31Ref:
    case K::kStructRef:
    case K::kArrayRef:
      if (!allow_gc) {
        return false;
      }
      *out = wasm::ValueType::AbstractRef(vt.kind, vt.nullable);
      return true;
    default:
      return false;
  }
}

bool TryMapV8SeedSig(const wasm::FunctionSigInfo& info, bool allow_gc,
                     size_t max_params, size_t max_results,
                     wasm::FunctionSignature* out) {
  if (info.params.size() > max_params || info.results.size() > max_results) {
    return false;
  }
  wasm::FunctionSignature sig;
  sig.params.reserve(info.params.size());
  for (const wasm::ValueType& pt : info.params) {
    wasm::ValueType mapped;
    if (!TryMapV8SeedValType(pt, allow_gc, &mapped)) {
      return false;
    }
    sig.params.push_back(mapped);
  }
  sig.results.reserve(info.results.size());
  for (const wasm::ValueType& rt : info.results) {
    wasm::ValueType mapped;
    if (!TryMapV8SeedValType(rt, allow_gc, &mapped)) {
      return false;
    }
    sig.results.push_back(mapped);
  }
  *out = std::move(sig);
  return true;
}

// Builds `{ modA: { f0: ..., ... }, ... }` in deterministic order from
// `imports`.
Expression* BuildImportObject(GenContext& ctx,
                              const std::vector<wasm::FunctionPort>& imports) {
  Tree* t = ctx.tree();
  if (imports.empty()) {
    return mk::Object(t, {});
  }
  std::vector<std::pair<std::string_view, std::vector<size_t>>> by_module;
  for (size_t i = 0; i < imports.size(); ++i) {
    const std::string_view mod_name =
        imports[i].module_name.empty()
            ? std::string_view("m")
            : std::string_view(imports[i].module_name);
    auto it = std::ranges::find_if(
        by_module, [&](const auto& entry) { return entry.first == mod_name; });
    if (it == by_module.end()) {
      by_module.emplace_back(mod_name, std::vector<size_t>{i});
    } else {
      it->second.push_back(i);
    }
  }
  std::vector<Node*> top_props;
  top_props.reserve(by_module.size());
  for (const auto& [mod_name, indices] : by_module) {
    std::vector<Node*> mod_props;
    mod_props.reserve(indices.size());
    for (size_t idx : indices) {
      Expression* fn = BuildImportFunction(ctx, imports[idx].sig);
      mod_props.push_back(mk::Prop(t, imports[idx].name, fn));
    }
    top_props.push_back(
        mk::Prop(t, mod_name, mk::Object(t, std::move(mod_props))));
  }
  return mk::Object(t, std::move(top_props));
}

Expression* MakeStringBuiltinOptions(Tree* t) {
  return mk::Object(t, {mk::Prop(t, "builtins",
                                 mk::Array(t, {mk::Str(t, "js-string"),
                                               mk::Str(t, "text-decoder"),
                                               mk::Str(t, "text-encoder")}))});
}

int DrawLoopIterations(Random& r) {
  const int lo = kLoopMinIters.AsInt();
  const int hi = std::max(lo, kLoopMaxIters.AsInt());
  return static_cast<int>(r.Range(lo, hi));
}

// Emits a `typeof fn === "function"` guard around `body`.
Statement* IfExportFunction(Tree* t, std::string_view fn_name,
                            std::vector<Statement*> body) {
  Expression* is_fn =
      mk::Binary(t, BinaryOp::kStrictEq,
                 mk::Unary(t, UnaryOp::kTypeof, mk::Id(t, fn_name)),
                 mk::Str(t, "function"));
  return mk::If(t, is_fn, mk::Block(t, std::move(body)));
}

void EmitStandardExportCalls(GenContext& ctx, CodeGen& cg,
                             const wasm::V8GenModule& mod,
                             std::string_view exports_name,
                             std::vector<Statement*>* out) {
  Tree* t = ctx.tree();
  Random& r = ctx.rng();

  // Bind the first export first so `(ref func)` parameters can pass it.
  std::string_view first_fn_name;
  for (const wasm::FunctionPort& exp : mod.exports) {
    if (!IsJsCallableSignature(exp.sig, ctx.natives, !first_fn_name.empty())) {
      continue;
    }
    Expression* load = mk::Member(t, mk::Id(t, exports_name), exp.name);
    std::string_view fn_name = ctx.builder.FreshName("f");
    out->push_back(mk::Const(t, fn_name, load));
    ctx.Declare(fn_name, JsType::kFunction, true);
    if (first_fn_name.empty()) {
      first_fn_name = fn_name;
    }

    BindingInfo& info = ctx.builder.RecordInfo(fn_name);
    info.parameters.clear();
    for (const wasm::ValueType& p : exp.sig.params) {
      info.parameters.push_back(JsTypeForWasm(p));
    }

    auto make_args = [&] {
      std::vector<Expression*> args;
      args.reserve(exp.sig.params.size());
      for (const wasm::ValueType& p : exp.sig.params) {
        args.push_back(JsArgForType(ctx, p, first_fn_name));
      }
      return args;
    };

    std::vector<Statement*> body;
    if (r.Chance(kLoopProb())) {
      const int iters = DrawLoopIterations(r);
      std::string_view iter_name = ctx.builder.FreshName("i");
      Statement* call = GuardedStmt(
          ctx, {mk::ExprStmt(t, mk::Call(t, mk::Id(t, fn_name), make_args()))});
      body.push_back(mk::CountedLoop(t, iter_name,
                                     mk::Num(t, static_cast<double>(iters)),
                                     mk::Block(t, {call})));
    } else {
      body.push_back(GuardedStmt(
          ctx,
          {mk::ExprStmt(t, mk::Call(t, mk::Id(t, fn_name), make_args()))}));
    }
    if (ctx.natives && r.Chance(kTierUpProb())) {
      body.push_back(
          cg.Stmt(mk::Native(t, "WasmTierUpFunction", {mk::Id(t, fn_name)})));
      body.push_back(GuardedStmt(
          ctx,
          {mk::ExprStmt(t, mk::Call(t, mk::Id(t, fn_name), make_args()))}));
    }
    out->push_back(IfExportFunction(t, fn_name, std::move(body)));
  }

  // No extra globals for standard `GenerateRandomWasmModule` / `Revec`.
}

void EmitInitExprExportCalls(GenContext& ctx, CodeGen& cg,
                             const wasm::V8GenModule& mod,
                             std::string_view exports_name,
                             std::vector<Statement*>* out) {
  Tree* t = ctx.tree();
  Random& r = ctx.rng();
  const size_t count = mod.exported_globals.size();
  if (count == 0) {
    return;
  }

  // Loop over `f0..f{count-1}` and `g0..g{count-1}` in one compact loop so
  // large init-expression modules keep a small AST.
  std::string_view idx_name = ctx.builder.FreshName("i");
  std::string_view fn_name = ctx.builder.FreshName("f");
  Expression* fn_key =
      mk::Binary(t, BinaryOp::kAdd, mk::Str(t, "f"), mk::Id(t, idx_name));
  Expression* glob_key =
      mk::Binary(t, BinaryOp::kAdd, mk::Str(t, "g"), mk::Id(t, idx_name));

  std::vector<Statement*> fn_body;
  if (r.Chance(kLoopProb())) {
    const int iters = DrawLoopIterations(r);
    std::string_view inner_idx = ctx.builder.FreshName("j");
    Statement* call = GuardedStmt(
        ctx, {mk::ExprStmt(t, mk::Call(t, mk::Id(t, fn_name), {}))});
    fn_body.push_back(mk::CountedLoop(t, inner_idx,
                                      mk::Num(t, static_cast<double>(iters)),
                                      mk::Block(t, {call})));
  } else {
    fn_body.push_back(GuardedStmt(
        ctx, {mk::ExprStmt(t, mk::Call(t, mk::Id(t, fn_name), {}))}));
  }
  if (ctx.natives && r.Chance(kTierUpProb())) {
    fn_body.push_back(
        cg.Stmt(mk::Native(t, "WasmTierUpFunction", {mk::Id(t, fn_name)})));
    fn_body.push_back(GuardedStmt(
        ctx, {mk::ExprStmt(t, mk::Call(t, mk::Id(t, fn_name), {}))}));
  }

  std::vector<Statement*> loop_body = {
      mk::Const(t, fn_name, mk::Index(t, mk::Id(t, exports_name), fn_key)),
      IfExportFunction(t, fn_name, std::move(fn_body)),
      GuardedStmt(
          ctx,
          {mk::ExprStmt(
              t, mk::Member(t, mk::Index(t, mk::Id(t, exports_name), glob_key),
                            "value"))}),
  };
  out->push_back(mk::CountedLoop(t, idx_name,
                                 mk::Num(t, static_cast<double>(count)),
                                 mk::Block(t, std::move(loop_body))));
}

void EmitDeoptExportCalls(GenContext& ctx, CodeGen& cg,
                          const wasm::V8GenModule& mod,
                          std::string_view exports_name,
                          std::vector<Statement*>* out) {
  Tree* t = ctx.tree();
  Random& r = ctx.rng();

  std::string_view main_name = ctx.builder.FreshName("f");
  out->push_back(
      mk::Const(t, main_name, mk::Member(t, mk::Id(t, exports_name), "main")));
  ctx.Declare(main_name, JsType::kFunction, true);
  ctx.builder.RecordInfo(main_name).parameters = {JsType::kNumber};

  std::string_view tier_target = main_name;
  if (!mod.deopt_inlinees.empty() && !r.Chance(kDeoptMainProb())) {
    tier_target = ctx.builder.FreshName("in");
    out->push_back(mk::Const(
        t, tier_target,
        mk::Member(t, mk::Id(t, exports_name), mod.deopt_inlinees.back())));
    ctx.Declare(tier_target, JsType::kFunction, true);
  }

  const size_t num_callees = std::max<size_t>(mod.deopt_callees.size(), 2);
  std::vector<Statement*> body;
  const bool use_loop = r.Chance(kLoopProb());
  const int iters = use_loop ? DrawLoopIterations(r) : 1;
  for (size_t c = 0; c < num_callees; ++c) {
    Expression* arg = mk::Num(t, static_cast<double>(c));
    Statement* call = GuardedStmt(
        ctx, {mk::ExprStmt(t, mk::Call(t, mk::Id(t, main_name), {arg}))});
    if (use_loop && c == 0) {
      std::string_view iter_name = ctx.builder.FreshName("i");
      body.push_back(mk::CountedLoop(t, iter_name,
                                     mk::Num(t, static_cast<double>(iters)),
                                     mk::Block(t, {call})));
    } else {
      body.push_back(call);
    }
    if (ctx.natives && r.Chance(kTierUpProb())) {
      if (tier_target == main_name) {
        body.push_back(cg.Stmt(
            mk::Native(t, "WasmTierUpFunction", {mk::Id(t, tier_target)})));
      } else {
        body.push_back(GuardedTierUp(ctx, cg, tier_target));
      }
    }
  }
  out->push_back(IfExportFunction(t, main_name, std::move(body)));
}

}  // namespace

bool GenV8WasmModule(GenContext& ctx, CodeGen& cg,
                     std::vector<Statement*>* out) {
  if (!wasm::HasV8RandomModuleGenerator()) {
    return false;
  }

  Random& r = ctx.rng();
  const int min_len = kMinInputBytes.AsInt();
  const int max_len = std::max(min_len, kMaxInputBytes.AsInt());
  std::vector<uint8_t> seed_bytes = DrawSeedBytes(r, min_len, max_len);

  wasm::V8GenRequest req;
  req.data = seed_bytes;

  bool seeded_ok = false;
  const double p_init = kInitExprProb();
  const double p_deopt = p_init + kDeoptProb();
  const double p_revec = p_deopt + kRevecProb();
  const double u = r.Double() * std::max(1.0, p_revec);
  if (u < p_init) {
    req.entry_point = wasm::V8GenEntryPoint::kInitExpressions;
  } else if (u < p_deopt) {
    req.entry_point = wasm::V8GenEntryPoint::kDeopt;
  } else if (u < p_revec) {
    req.entry_point = wasm::V8GenEntryPoint::kRevec;
  } else {
    req.entry_point = wasm::V8GenEntryPoint::kRandom;
    const size_t choice = r.Weighted(
        {kWeightMvp(), kWeightSimd(), kWeightWasmGc(), kWeightAll()});
    static constexpr wasm::V8GenOptions kOptTable[] = {
        wasm::V8GenOptions::kMvp,
        wasm::V8GenOptions::kSimd,
        wasm::V8GenOptions::kWasmGc,
        wasm::V8GenOptions::kAll,
    };
    req.options = kOptTable[choice];
    const double seed_chance = WasmSeedImportsFromExportsChance();
    if (seed_chance > 0.0 && kMaxImports.AsInt() > 0) {
      const std::vector<wasm::FunctionSigInfo> visible_sigs =
          CollectVisibleStandaloneWasmExportSigs(ctx);
      const bool allow_gc = (req.options == wasm::V8GenOptions::kWasmGc ||
                             req.options == wasm::V8GenOptions::kAll);
      const size_t max_params =
          static_cast<size_t>(std::max(1, kMaxImportParams.AsInt()));
      const size_t max_results =
          static_cast<size_t>(std::max(1, kMaxImportResults.AsInt()));
      std::vector<wasm::FunctionSignature> eligible;
      for (const wasm::FunctionSigInfo& s : visible_sigs) {
        wasm::FunctionSignature mapped;
        if (TryMapV8SeedSig(s, allow_gc, max_params, max_results, &mapped)) {
          eligible.push_back(std::move(mapped));
        }
      }
      if (!eligible.empty() && r.Chance(seed_chance)) {
        const size_t cap =
            std::min<size_t>(2, static_cast<size_t>(kMaxImports.AsInt()));
        const size_t count = 1 + r.Index(cap);
        req.imports.reserve(count);
        for (size_t i = 0; i < count; ++i) {
          wasm::FunctionPort port;
          port.module_name = "m";
          port.name = "f" + std::to_string(i);
          port.sig = eligible[r.Index(eligible.size())];
          req.imports.push_back(std::move(port));
        }
        seeded_ok = true;
      }
    }
    if (!seeded_ok) {
      req.imports = MakeRandomImports(r, req.options);
    }
  }

  wasm::V8GenModule mod;
  if (!wasm::GenerateV8WasmModule(req, &mod)) {
    return false;
  }

  if (seeded_ok) {
    // Retry seeded GC modules when V8 binds an import to a multi-type group.
    std::shared_ptr<const wasm::ModuleAnalysis> analysis =
        wasm::AnalyzeModule(mod.bytes);
    const int max_retries = std::max(0, kMaxSeededTypeRetries.AsInt());
    for (int retry = 0; retry < max_retries && analysis != nullptr &&
                        !AllRuntimeImportsStandalone(*analysis);
         ++retry) {
      seed_bytes = DrawSeedBytes(r, min_len, max_len);
      req.data = seed_bytes;
      wasm::V8GenModule retry_mod;
      if (!wasm::GenerateV8WasmModule(req, &retry_mod)) {
        break;
      }
      mod = std::move(retry_mod);
      analysis = wasm::AnalyzeModule(mod.bytes);
    }
  }

  Tree* t = ctx.tree();
  Expression* bytes_lit = mk::WasmBytes(t, std::move(mod.bytes));
  Expression* typed_arr = mk::New(t, mk::Id(t, "Uint8Array"), {bytes_lit});
  std::string_view bytes_name = ctx.builder.FreshName("bytes");
  out->push_back(mk::Const(t, bytes_name, typed_arr));
  ctx.Declare(bytes_name, JsType::kObject, true);

  Expression* import_obj = BuildImportObject(ctx, mod.imports);
  std::string_view imports_name;
  if (!mod.imports.empty()) {
    imports_name = ctx.builder.FreshName("imports");
    out->push_back(mk::Const(t, imports_name, import_obj));
    ctx.Declare(imports_name, JsType::kObject, true);
  }

  std::string_view exports_name = ctx.builder.FreshName("exports");
  out->push_back(mk::Let(t, exports_name, mk::Object(t, {})));
  ctx.Declare(exports_name, JsType::kObject, false);
  {
    std::string_view module_name = ctx.builder.FreshName("module");
    std::string_view instance_name = ctx.builder.FreshName("instance");
    std::vector<Expression*> mod_args = {mk::Id(t, bytes_name)};
    if (mod.uses_string_builtins) {
      mod_args.push_back(MakeStringBuiltinOptions(t));
    }
    Expression* mod_expr =
        mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Module"),
                std::move(mod_args));
    Expression* inst_import =
        imports_name.empty()
            ? import_obj
            : static_cast<Expression*>(mk::Id(t, imports_name));
    Expression* inst_expr =
        mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Instance"),
                {mk::Id(t, module_name), inst_import});
    Expression* assign_exports =
        mk::Assign(t, mk::Id(t, exports_name),
                   mk::Member(t, mk::Id(t, instance_name), "exports"));
    out->push_back(GuardedStmt(ctx, {mk::Const(t, module_name, mod_expr),
                                     mk::Const(t, instance_name, inst_expr),
                                     mk::ExprStmt(t, assign_exports)}));
  }

  if (mod.entry_point == wasm::V8GenEntryPoint::kDeopt) {
    EmitDeoptExportCalls(ctx, cg, mod, exports_name, out);
  } else if (mod.entry_point == wasm::V8GenEntryPoint::kInitExpressions) {
    EmitInitExprExportCalls(ctx, cg, mod, exports_name, out);
  } else {
    EmitStandardExportCalls(ctx, cg, mod, exports_name, out);
  }
  return true;
}

}  // namespace redline
