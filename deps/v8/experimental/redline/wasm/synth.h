// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Typed WebAssembly instruction sequence synthesizer driven by V8's opcode
// table. This header exposes only standard and Redline types.

#ifndef V8_EXPERIMENTAL_REDLINE_WASM_SYNTH_H_
#define V8_EXPERIMENTAL_REDLINE_WASM_SYNTH_H_

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "experimental/redline/core/random.h"
#include "experimental/redline/wasm/typing.h"

namespace redline {
namespace wasm {

namespace detail {
struct SynthCache;
}  // namespace detail

// Active exception-handling flavor within one top-level synthesis call.
enum class EhFlavor : uint8_t {
  kNone = 0,
  kLegacy = 1,
  kExnRef = 2,
};

// Inputs and optional opcode log for one synthesis call.
struct SynthContext {
  const ModuleAnalysis& analysis;
  const FunctionAnalysis& fn;
  Random& rng;
  std::span<const double> interesting_numbers;
  // Optional list that records each emitted opcode in wire order.
  std::vector<uint32_t>* emitted_opcodes = nullptr;
  // Number of enclosing `loop` blocks at the insertion site.
  uint32_t site_loop_depth = 0;
  // Optional count of extra `i32` locals appended at indices
  // `fn.NumLocals() + k` for bounded synthesized loops. When null, loop
  // synthesis is skipped.
  uint32_t* extra_i32_locals = nullptr;
  // Internal EH tracking shared across one top-level synthesis invocation.
  EhFlavor eh_flavor = EhFlavor::kNone;
  uint32_t eh_scope_depth = 0;
  // Allows calls to pure compile-time builtins (`wasm:js-string`,
  // `wasm:text-encoder`, `wasm:text-decoder`). Set to false when the
  // embedder compiles the module without `builtins`.
  bool allow_pure_builtins = true;
  // Allows `global.get` on imported constant string globals. Set to false
  // when the embedder compiles the module without `importedStringConstants`.
  bool allow_imported_string_constants = true;
  // Shared lazy cache reused across nested synthesis calls in one function.
  mutable std::shared_ptr<detail::SynthCache> cache = nullptr;
};

// Appends instructions that push one value of `type`.
// Returns false and leaves `*out` unchanged when no sequence fits.
bool EmitValue(SynthContext& ctx, ValueType type, int depth,
               std::vector<uint8_t>* out);

// Appends a sequence with no net effect on the operand stack.
// Returns false and leaves `*out` unchanged when no sequence fits.
bool EmitVoidSequence(SynthContext& ctx, int depth, std::vector<uint8_t>* out);

// Appends a sequence that consumes one value of `top_type` and pushes one
// value of the same type. Returns false and leaves `*out` unchanged when no
// transform fits.
bool EmitTopTransform(SynthContext& ctx, ValueType top_type, int depth,
                      std::vector<uint8_t>* out);

// Wraps `span_bytes` (with net stack effect `params -> results`) in a
// `block`, `if`/`else`, bounded `loop`, or `try_table`. Callers must ensure
// `span_bytes` does not branch to an enclosing label, throw with legacy EH,
// or write a non-defaultable local across loop iterations. Returns false and
// leaves `*out` unchanged when no wrapper fits.
bool EmitWrapSpan(SynthContext& ctx, std::span<const uint8_t> span_bytes,
                  std::span<const ValueType> params,
                  std::span<const ValueType> results,
                  bool span_contains_loop_or_call, int depth,
                  std::vector<uint8_t>* out);

// Returns true when any compile-time builtin call weight is positive.
bool AreBuiltinCallsEnabled();

}  // namespace wasm
}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_WASM_SYNTH_H_
