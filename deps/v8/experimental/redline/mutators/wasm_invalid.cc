// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/mutators/wasm_invalid.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

#include "experimental/redline/core/ast_builder.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/fast/ast.h"
#include "experimental/redline/mutators/wasm_drive_helpers.h"
#include "experimental/redline/wasm/invalid_edit.h"
#include "experimental/redline/wasm/typing.h"

namespace redline {

namespace {

using fast::Expression;
using fast::Node;
using fast::Statement;
using fast::Tree;
using fast::WasmBytesLiteral;
using wasm_drive::CollectWasmProgramStats;
using wasm_drive::ExceedsWasmProgramLimits;
using wasm_drive::GuardedTry;
using wasm_drive::IsInsideWorkerCallback;
using wasm_drive::IsTerminatorStatement;
using wasm_drive::WasmProgramLimits;
using wasm_drive::WasmProgramStats;

REDLINE_TUNABLE(kMaxAttempts, "mutators.WasmInvalid.max_attempts", 8, 1, 64,
                "maximum seed retries inside one WasmInvalid call");
REDLINE_TUNABLE(kMaxModuleBytes, "mutators.WasmInvalid.max_module_bytes", 16384,
                256, 262144,
                "maximum byte length of one WasmInvalid output module");
REDLINE_TUNABLE(kMaxProgramModules, "mutators.WasmInvalid.max_program_modules",
                4, 1, 32,
                "maximum WasmBytesLiteral modules allowed before mutating");
REDLINE_TUNABLE(kMaxProgramWasmBytes,
                "mutators.WasmInvalid.max_program_wasm_bytes", 65536, 512,
                1048576,
                "maximum total WasmBytesLiteral bytes allowed before mutating");
REDLINE_TUNABLE(kMaxProgramDrivers, "mutators.WasmInvalid.max_program_drivers",
                4, 1, 16,
                "maximum existing driver blocks allowed before mutating");
REDLINE_TUNABLE(kAsyncChance, "mutators.WasmInvalid.async_chance", 0.35, 0.0,
                1.0,
                "probability of emitting async compile or instantiate calls");
REDLINE_TUNABLE(kStreamingChance, "mutators.WasmInvalid.streaming_chance", 0.25,
                0.0, 1.0,
                "probability of emitting compileStreaming or "
                "instantiateStreaming");
REDLINE_TUNABLE(kInstantiateChance, "mutators.WasmInvalid.instantiate_chance",
                0.35, 0.0, 1.0,
                "probability of attempting Instance or instantiate on the "
                "module");

Statement* BuildSafeErrorTouch(Builder& b, std::string_view err_name) {
  Tree* t = b.tree();
  return GuardedTry(
      b,
      {mk::ExprStmt(t, mk::Call(t, mk::Id(t, "String"), {mk::Id(t, err_name)})),
       mk::If(t, mk::Id(t, err_name),
              mk::ExprStmt(
                  t, mk::Call(t, mk::Id(t, "String"),
                              {mk::Member(t, mk::Id(t, err_name), "stack")})),
              nullptr)});
}

Expression* BuildCatchHandler(Builder& b) {
  Tree* t = b.tree();
  std::string_view err_var = b.FreshName("we");
  return mk::Arrow(t, {err_var}, {BuildSafeErrorTouch(b, err_var)});
}

}  // namespace

WasmInvalidMutator::WasmInvalidMutator()
    : Mutator("WasmInvalid",
              "inserts a typed invalid WebAssembly module inside a guarded try "
              "block",
              0, false) {}

bool WasmInvalidMutator::Mutate(Builder& b, MutationContext& ctx) {
  const WasmProgramLimits limits{kMaxProgramModules.AsInt(),
                                 kMaxProgramWasmBytes.AsInt(),
                                 kMaxProgramDrivers.AsInt()};
  const WasmProgramStats stats = CollectWasmProgramStats(b);
  if (ExceedsWasmProgramLimits(stats, limits)) {
    return false;
  }

  std::vector<Node*> candidates = b.Collect([&](Node* n) {
    auto* lit = n->As<WasmBytesLiteral>();
    if (lit == nullptr || lit->bytes.size() < wasm::kWasmHeaderSize) {
      return false;
    }
    Statement* stmt = b.EnclosingStatement(lit);
    return stmt != nullptr && b.SlotOf(stmt).valid() &&
           !IsInsideWorkerCallback(b, stmt);
  });
  if (candidates.empty()) {
    return false;
  }

  Random& rng = b.rng();
  const size_t max_bytes = static_cast<size_t>(kMaxModuleBytes.AsInt());
  const int attempts = kMaxAttempts.AsInt();

  WasmBytesLiteral* chosen_lit = nullptr;
  std::vector<uint8_t> out_bytes;
  wasm::InvalidWasmFault chosen_fault = wasm::InvalidWasmFault::kBadMagic;
  for (int i = 0; i < attempts; ++i) {
    auto* lit =
        candidates[rng.Index(candidates.size())]->Cast<WasmBytesLiteral>();
    std::shared_ptr<const wasm::ModuleAnalysis> analysis =
        wasm::AnalyzeModule(lit->bytes);
    if (wasm::MutateIntoInvalidWasmModule(lit->bytes, analysis.get(), rng,
                                          max_bytes, &out_bytes,
                                          &chosen_fault) &&
        out_bytes != lit->bytes) {
      chosen_lit = lit;
      break;
    }
  }
  if (chosen_lit == nullptr) {
    return false;
  }

  Statement* anchor_stmt = b.EnclosingStatement(chosen_lit);
  Builder::Slot slot = b.SlotOf(anchor_stmt);
  if (!slot.valid()) {
    return false;
  }
  size_t ins_idx = slot.index + 1;
  for (size_t i = 0; i < slot.list->size() && i <= slot.index; ++i) {
    if (IsTerminatorStatement((*slot.list)[i])) {
      ins_idx = i;
      break;
    }
  }
  slot.index = ins_idx;

  Tree* t = b.tree();
  std::string_view bytes_var = b.FreshName("wb");
  std::string_view mod_var = b.FreshName("wm");
  std::string_view inst_var = b.FreshName("wi");
  std::string_view catch_var = b.FreshName("e");

  const bool call_trap_export =
      chosen_fault == wasm::InvalidWasmFault::kNameInvalidUtf8 ||
      chosen_fault == wasm::InvalidWasmFault::kNameDecreasingFuncIndex;

  // Run non-throwing checks and async Promise calls before synchronous
  // `new WebAssembly.Module` so a synchronous CompileError does not skip them.
  std::vector<Statement*> try_body;
  try_body.push_back(
      mk::Const(t, bytes_var,
                mk::New(t, mk::Id(t, "Uint8Array"),
                        {mk::WasmBytes(t, std::move(out_bytes))})));
  try_body.push_back(
      mk::ExprStmt(t, mk::CallMethod(t, mk::Id(t, "WebAssembly"), "validate",
                                     {mk::Id(t, bytes_var)})));
  if (rng.Chance(kAsyncChance())) {
    const bool use_inst = rng.Chance(kInstantiateChance());
    const char* method = use_inst ? "instantiate" : "compile";
    std::vector<Expression*> args = {mk::Id(t, bytes_var)};
    if (use_inst) {
      args.push_back(mk::Object(t, {}));
    }
    Expression* call =
        mk::CallMethod(t, mk::Id(t, "WebAssembly"), method, std::move(args));
    try_body.push_back(mk::ExprStmt(
        t, mk::CallMethod(t, call, "then",
                          {mk::Undefined(t), BuildCatchHandler(b)})));
  }
  if (rng.Chance(kStreamingChance())) {
    const bool use_inst = rng.Chance(kInstantiateChance());
    const char* method = use_inst ? "instantiateStreaming" : "compileStreaming";
    Expression* resolved = mk::CallMethod(t, mk::Id(t, "Promise"), "resolve",
                                          {mk::Id(t, bytes_var)});
    std::vector<Expression*> args = {resolved};
    if (use_inst) {
      args.push_back(mk::Object(t, {}));
    }
    Expression* call =
        mk::CallMethod(t, mk::Id(t, "WebAssembly"), method, std::move(args));
    try_body.push_back(mk::ExprStmt(
        t, mk::CallMethod(t, call, "then",
                          {mk::Undefined(t), BuildCatchHandler(b)})));
  }
  try_body.push_back(
      mk::Const(t, mod_var,
                mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Module"),
                        {mk::Id(t, bytes_var)})));
  if (call_trap_export || rng.Chance(kInstantiateChance())) {
    try_body.push_back(mk::Const(
        t, inst_var,
        mk::New(t, mk::Member(t, mk::Id(t, "WebAssembly"), "Instance"),
                {mk::Id(t, mod_var), mk::Object(t, {})})));
    if (call_trap_export) {
      Expression* exp_f =
          mk::Member(t, mk::Member(t, mk::Id(t, inst_var), "exports"), "f");
      try_body.push_back(mk::If(
          t, exp_f,
          mk::ExprStmt(t, mk::CallMethod(
                              t, mk::Member(t, mk::Id(t, inst_var), "exports"),
                              "f", {})),
          nullptr));
    }
  }

  Statement* guarded = mk::Try(t, std::move(try_body), catch_var,
                               {BuildSafeErrorTouch(b, catch_var)});
  b.Insert(slot, guarded);
  ctx.detail = std::string(wasm::InvalidWasmFaultName(chosen_fault));
  return true;
}

}  // namespace redline
