// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/commands/selftest_wasm_opcov.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "experimental/redline/base/log.h"
#include "experimental/redline/base/v8_runtime.h"
#include "experimental/redline/commands/selftest_wasm_helpers.h"
#include "experimental/redline/core/random.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/engine/config.h"
#include "experimental/redline/wasm/body_edit.h"
#include "experimental/redline/wasm/opcodes.h"
#include "experimental/redline/wasm/synth.h"
#include "experimental/redline/wasm/typing.h"
#include "experimental/redline/wasm/wire_edit.h"

namespace redline {

namespace {

// Builds a rich valid module with numeric, SIMD, memory32, shared memory32,
// memory64, tables, globals, tags, passive segments, and GC types.
std::vector<uint8_t> BuildCoverageFixtureModule() {
  std::vector<uint8_t> mod = BuildWasmModuleHeader();

  // Type section: 1 recursive group of 8 types.
  AppendWasmSection(&mod, 1,
                    {
                        0x01,  // 1 type entry (rec group)
                        0x4e,  // rec
                        0x08,  // 8 types in group
                        // type 0: sub () (struct (mut i32) (const i8))
                        0x50,
                        0x00,
                        0x5f,
                        0x02,
                        0x7f,
                        0x01,
                        0x78,
                        0x00,
                        // type 1: sub final (0) (struct (mut i32) (const i8)
                        //                               (mut (ref null 0)))
                        0x4f,
                        0x01,
                        0x00,
                        0x5f,
                        0x03,
                        0x7f,
                        0x01,
                        0x78,
                        0x00,
                        0x63,
                        0x00,
                        0x01,
                        // type 2: array (mut i16)
                        0x5e,
                        0x77,
                        0x01,
                        // type 3: array (mut anyref)
                        0x5e,
                        0x6e,
                        0x01,
                        // type 4: func () -> ()
                        0x60,
                        0x00,
                        0x00,
                        // type 5: func (i32) -> (i32)
                        0x60,
                        0x01,
                        0x7f,
                        0x01,
                        0x7f,
                        // type 6: func (i32, i64, f32, f64, v128, funcref,
                        //               externref, anyref, eqref, i31ref,
                        //               (ref null 0), (ref null 2),
                        //               (ref null 3)) -> (i32)
                        0x60,
                        0x0d,
                        0x7f,
                        0x7e,
                        0x7d,
                        0x7c,
                        0x7b,
                        0x70,
                        0x6f,
                        0x6e,
                        0x6d,
                        0x6c,
                        0x63,
                        0x00,
                        0x63,
                        0x02,
                        0x63,
                        0x03,
                        0x01,
                        0x7f,
                        // type 7: array (mut funcref)
                        0x5e,
                        0x70,
                        0x01,
                    });

  // Function section: func #0 (type 4), func #1 (type 5), func #2 (type 6).
  AppendWasmSection(&mod, 3, {0x03, 0x04, 0x05, 0x06});

  // Table section: funcref table and externref table.
  AppendWasmSection(&mod, 4,
                    {0x02, 0x70, 0x01, 0x04, 0x10, 0x6f, 0x01, 0x04, 0x10});

  // Memory section: memory32, shared memory32, and memory64.
  AppendWasmSection(&mod, 5, {0x03, 0x00, 0x01, 0x03, 0x01, 0x02, 0x04, 0x01});

  // Tag section: 1 tag of type 4.
  AppendWasmSection(&mod, 13, {0x01, 0x00, 0x04});

  // Global section: mut i32, mut i64, mut f32, mut anyref.
  AppendWasmSection(&mod, 6, {0x04, 0x7f, 0x01, 0x41, 0x07, 0x0b, 0x7e, 0x01,
                              0x42, 0x00, 0x0b, 0x7d, 0x01, 0x43, 0x00, 0x00,
                              0x00, 0x00, 0x0b, 0x6e, 0x01, 0xd0, 0x6e, 0x0b});

  // Element section: active table-0 segment (func #0, func #1), declarative
  // ref.func list, and passive funcref segment.
  AppendWasmSection(&mod, 9,
                    {0x03, 0x00, 0x41, 0x00, 0x0b, 0x02, 0x00, 0x01, 0x03, 0x00,
                     0x02, 0x00, 0x01, 0x01, 0x00, 0x02, 0x00, 0x01});

  // DataCount section: 1 passive data segment.
  AppendWasmSection(&mod, 12, {0x01});

  // Code section.
  std::vector<uint8_t> code_sec = {0x03};
  AppendWasmCodeBody(&code_sec, {0x00, 0x0b});
  AppendWasmCodeBody(&code_sec, {0x00, 0x20, 0x00, 0x0b});
  AppendWasmCodeBody(&code_sec, {0x00, 0x20, 0x00, 0x0b});
  AppendWasmSection(&mod, 10, code_sec);

  // Data section: 1 passive 4-byte segment.
  AppendWasmSection(&mod, 11, {0x01, 0x01, 0x04, 0x01, 0x02, 0x03, 0x04});

  return mod;
}

// Builds a minimal module that uses `f16x8.splat` so `analysis->fp16_enabled`
// is true when probing FP16 synthesis.
std::vector<uint8_t> BuildFp16FixtureModule() {
  std::vector<uint8_t> mod = BuildWasmModuleHeader();
  // Type 0: func (i32, f32, v128) -> (f32).
  AppendWasmSection(&mod, 1, {0x01, 0x60, 0x03, 0x7f, 0x7d, 0x7b, 0x01, 0x7d});
  AppendWasmSection(&mod, 3, {0x01, 0x00});
  AppendWasmSection(&mod, 5, {0x01, 0x00, 0x01});
  std::vector<uint8_t> code_sec = {0x01};
  // Body: local.get 1, f16x8.splat (0xfd 0x120), drop, local.get 1, end.
  AppendWasmCodeBody(
      &code_sec, {0x00, 0x20, 0x01, 0xfd, 0xa0, 0x02, 0x1a, 0x20, 0x01, 0x0b});
  AppendWasmSection(&mod, 10, code_sec);
  return mod;
}

// Builds a minimal module with custom descriptor struct types and descriptor
// locals so custom-descriptors opcodes are reachable.
std::vector<uint8_t> BuildCustomDescFixtureModule() {
  std::vector<uint8_t> mod = BuildWasmModuleHeader();

  // Type section: 2 rec groups of descriptor/described structs plus 1 func sig.
  AppendWasmSection(
      &mod, 1,
      {
          0x03,  // 3 type entries
          // rec group 1: type 0 (descriptor 1 struct (mut i32)),
          //              type 1 (describes 0 struct ())
          0x4e,
          0x02,
          0x4d,
          0x01,
          0x5f,
          0x01,
          0x7f,
          0x01,
          0x4c,
          0x00,
          0x5f,
          0x00,
          // rec group 2: type 2 (descriptor 3 struct (mut i32) (mut i64)),
          //              type 3 (describes 2 struct ())
          0x4e,
          0x02,
          0x4d,
          0x03,
          0x5f,
          0x02,
          0x7f,
          0x01,
          0x7e,
          0x01,
          0x4c,
          0x02,
          0x5f,
          0x00,
          // type 4: func ((ref null exact 1), (ref null 0)) -> (i32)
          0x60,
          0x02,
          0x63,
          0x62,
          0x01,
          0x63,
          0x00,
          0x01,
          0x7f,
      });

  // Function section: func #0 uses type 4.
  AppendWasmSection(&mod, 3, {0x01, 0x04});

  // Code section: func #0 returns 0 with no extra non-parameter locals.
  AppendWasmSection(&mod, 10, {0x01, 0x04, 0x00, 0x41, 0x00, 0x0b});
  return mod;
}

// Builds a legacy-EH module (`try`/`catch_all`) with tags so synthesis uses
// legacy EH while `has_exnref` stays false.
std::vector<uint8_t> BuildLegacyEhFixtureModule() {
  std::vector<uint8_t> mod = BuildWasmModuleHeader();
  AppendWasmSection(&mod, 1,
                    {
                        0x03,
                        0x60,
                        0x00,
                        0x00,  // type 0: () -> ()
                        0x60,
                        0x01,
                        0x7f,
                        0x01,
                        0x7f,  // type 1: (i32) -> (i32)
                        0x60,
                        0x01,
                        0x7f,
                        0x00,  // type 2: (i32) -> ()
                    });
  AppendWasmSection(&mod, 3, {0x01, 0x01});
  AppendWasmSection(&mod, 13, {0x02, 0x00, 0x00, 0x00, 0x02});
  // Body: `try (result i32) i32.const 1 catch_all i32.const 0 end`.
  AppendWasmSection(
      &mod, 10,
      {0x01, 0x0a, 0x00, 0x06, 0x7f, 0x41, 0x01, 0x19, 0x41, 0x00, 0x0b, 0x0b});
  return mod;
}

// Builds a stringref-enabled module with string literals, linear memory, and
// mutable `i8` / `i16` arrays so stringref opcodes are reachable.
std::vector<uint8_t> BuildStringRefFixtureModule() {
  std::vector<uint8_t> mod = BuildWasmModuleHeader();
  AppendWasmSection(&mod, 1,
                    {
                        0x03,
                        // type 0: array (mut i8)
                        0x5e,
                        0x78,
                        0x01,
                        // type 1: array (mut i16)
                        0x5e,
                        0x77,
                        0x01,
                        // type 2: func (i32, stringref, (ref string),
                        //               stringview_wtf8, stringview_wtf16,
                        //               stringview_iter, (ref null 0),
                        //               (ref null 1)) -> (i32)
                        0x60,
                        0x08,
                        0x7f,
                        0x67,
                        0x64,
                        0x67,
                        0x66,
                        0x60,
                        0x61,
                        0x63,
                        0x00,
                        0x63,
                        0x01,
                        0x01,
                        0x7f,
                    });
  AppendWasmSection(&mod, 3, {0x01, 0x02});
  AppendWasmSection(&mod, 5, {0x01, 0x00, 0x01});
  // Stringref section (14): deferred=0, 2 literals ("foo", "bar").
  AppendWasmSection(&mod, 14,
                    {0x00, 0x02, 0x03, 'f', 'o', 'o', 0x03, 'b', 'a', 'r'});
  AppendWasmSection(&mod, 10, {0x01, 0x04, 0x00, 0x20, 0x00, 0x0b});
  return mod;
}

// Returns true if `opcodes` contains any stringref opcode (`0xfb80..0xfbb8`).
bool ContainsStringRefOpcode(const std::unordered_set<uint32_t>& opcodes) {
  for (const wasm::SynthStringRefOpcode& info :
       wasm::AllSynthStringRefOpcodes()) {
    if (opcodes.contains(info.opcode)) {
      return true;
    }
  }
  return false;
}

bool ZeroAllVoidWeights(ScopedTunableRestore* restore) {
  bool ok = true;
  for (const char* name : {
           "wasm.synth.void_drop_weight",
           "wasm.synth.void_local_set_weight",
           "wasm.synth.void_global_set_weight",
           "wasm.synth.void_store_weight",
           "wasm.synth.void_call_weight",
           "wasm.synth.void_builtin_call_weight",
           "wasm.synth.void_call_ref_weight",
           "wasm.synth.void_call_indirect_weight",
           "wasm.synth.void_return_call_weight",
           "wasm.synth.void_if_weight",
           "wasm.synth.void_block_weight",
           "wasm.synth.void_loop_weight",
           "wasm.synth.void_branch_weight",
           "wasm.synth.void_multivalue_weight",
           "wasm.synth.void_return_weight",
           "wasm.synth.void_ref_branch_weight",
           "wasm.synth.void_try_table_weight",
           "wasm.synth.void_legacy_try_weight",
           "wasm.synth.void_gc_set_weight",
           "wasm.synth.void_gc_array_bulk_weight",
           "wasm.synth.void_gc_array_seg_weight",
           "wasm.synth.void_atomic_weight",
           "wasm.synth.void_bulk_memory_weight",
           "wasm.synth.void_table_weight",
           "wasm.synth.void_wide_weight",
           "wasm.synth.void_unreachable_weight",
           "wasm.synth.void_nop_weight",
           "wasm.synth.void_throw_ref_weight",
           "wasm.synth.void_custom_desc_weight",
           "wasm.synth.void_stringref_weight",
       }) {
    ok = ok && restore->Set(name, 0.0);
  }
  return ok;
}

bool ZeroAllValueAndLeafWeights(ScopedTunableRestore* restore) {
  bool ok = true;
  for (const char* name : {
           "wasm.synth.leaf_chance",
           "wasm.synth.leaf_const_weight",
           "wasm.synth.leaf_local_weight",
           "wasm.synth.leaf_global_weight",
           "wasm.synth.leaf_null_weight",
           "wasm.synth.leaf_ref_func_weight",
           "wasm.synth.leaf_gc_default_weight",
           "wasm.synth.leaf_stringref_weight",
           "wasm.synth.inner_opcode_weight",
           "wasm.synth.inner_load_weight",
           "wasm.synth.inner_call_weight",
           "wasm.synth.builtin_call_weight",
           "wasm.synth.inner_select_weight",
           "wasm.synth.inner_block_weight",
           "wasm.synth.inner_if_weight",
           "wasm.synth.inner_loop_weight",
           "wasm.synth.inner_branch_weight",
           "wasm.synth.inner_ref_branch_weight",
           "wasm.synth.inner_call_ref_weight",
           "wasm.synth.inner_call_indirect_weight",
           "wasm.synth.inner_try_table_weight",
           "wasm.synth.inner_legacy_try_weight",
           "wasm.synth.inner_gc_alloc_weight",
           "wasm.synth.inner_gc_i31_weight",
           "wasm.synth.inner_gc_convert_weight",
           "wasm.synth.inner_gc_cast_weight",
           "wasm.synth.inner_gc_non_null_weight",
           "wasm.synth.inner_gc_get_weight",
           "wasm.synth.inner_gc_test_weight",
           "wasm.synth.inner_atomic_weight",
           "wasm.synth.inner_memory_weight",
           "wasm.synth.inner_table_weight",
           "wasm.synth.inner_wide_weight",
           "wasm.synth.inner_gc_array_seg_weight",
           "wasm.synth.inner_simd_lane_weight",
           "wasm.synth.inner_custom_desc_weight",
           "wasm.synth.inner_stringref_weight",
       }) {
    ok = ok && restore->Set(name, 0.0);
  }
  return ok;
}

// Runs regression tests for table.copy cycle avoidance, atomic wait timeout
// protection in loop-free modules, bulk memory bounds, and EH or local guards.
void CheckSynthSafetyRegressions(Checker* checker) {
  // Funcref `table.copy` must always emit length 0.
  {
    std::vector<uint8_t> mod = BuildWasmModuleHeader();
    AppendWasmSection(&mod, 1, {0x01, 0x60, 0x00, 0x00});
    AppendWasmSection(&mod, 3, {0x02, 0x00, 0x00});
    AppendWasmSection(&mod, 4, {0x01, 0x70, 0x00, 0x02});
    AppendWasmSection(&mod, 9,
                      {0x01, 0x00, 0x41, 0x00, 0x0b, 0x02, 0x00, 0x01});
    AppendWasmSection(&mod, 10, {0x02, 0x02, 0x00, 0x0b, 0x02, 0x00, 0x0b});

    std::string err;
    std::shared_ptr<const wasm::ModuleAnalysis> a =
        wasm::AnalyzeModule(mod, &err);
    bool copy_ok = a != nullptr && !a->functions.empty();
    bool saw_table_copy = false;
    bool all_zero_len = true;
    if (copy_ok) {
      ScopedTunableRestore restore;
      copy_ok = ZeroAllVoidWeights(&restore) &&
                restore.Set("wasm.synth.void_table_weight", 100.0) &&
                restore.Set("wasm.synth.table_set_weight", 0.0) &&
                restore.Set("wasm.synth.table_grow_weight", 0.0) &&
                restore.Set("wasm.synth.table_fill_weight", 0.0) &&
                restore.Set("wasm.synth.table_copy_weight", 100.0) &&
                restore.Set("wasm.synth.table_init_weight", 0.0) &&
                restore.Set("wasm.synth.elem_drop_weight", 0.0);

      Random rng(0x7ab1e001ull);
      uint32_t extra = 0;
      wasm::SynthContext ctx{*a, a->functions[0], rng, {}, nullptr, 0, &extra};
      for (int i = 0; i < 40 && copy_ok; ++i) {
        std::vector<uint8_t> seq;
        if (wasm::EmitVoidSequence(ctx, /*depth=*/1, &seq) && seq.size() >= 6) {
          for (size_t k = 0; k + 3 < seq.size(); ++k) {
            if (seq[k] == 0xfc && seq[k + 1] == 0x0e) {
              saw_table_copy = true;
              if (k < 2 || seq[k - 2] != 0x41 || seq[k - 1] != 0x00) {
                all_zero_len = false;
              }
            }
          }
        }
      }
    }
    checker->Check("wasm opcov: funcref table.copy always emits length 0",
                   copy_ok && saw_table_copy && all_zero_len,
                   !saw_table_copy ? "table.copy not emitted" : "ok");
  }

  // Loop-free atomic wait timeout slices stay protected.
  {
    std::vector<uint8_t> mod = BuildWasmModuleHeader();
    AppendWasmSection(&mod, 1, {0x01, 0x60, 0x00, 0x00});
    AppendWasmSection(&mod, 3, {0x01, 0x00});
    // Shared memory32 min 1 page, max 1 page (0x03 0x01 0x01).
    AppendWasmSection(&mod, 5, {0x01, 0x03, 0x01, 0x01});
    // Body runs `memory.atomic.wait32` with `i64.and` timeout masking and
    // `drop`.
    AppendWasmSection(&mod, 10,
                      {0x01, 0x10, 0x00, 0x41, 0x00, 0x41, 0x00, 0x42, 0x00,
                       0x42, 0x00, 0x83, 0xfe, 0x01, 0x02, 0x00, 0x1a, 0x0b});
    std::string err;
    std::shared_ptr<const wasm::ModuleAnalysis> a =
        wasm::AnalyzeModule(mod, &err);
    bool wait_ok = a != nullptr && a->functions.size() == 1 &&
                   a->functions[0].instructions.size() == 8;
    if (wait_ok) {
      const auto& insts = a->functions[0].instructions;
      wait_ok =
          !insts[0].protected_loop_control &&
          !insts[1].protected_loop_control && insts[2].protected_loop_control &&
          insts[3].protected_loop_control && insts[4].protected_loop_control &&
          insts[5].top_feeds_loop_control &&
          insts[5].frame_feeds_loop_control && !insts[5].protected_loop_control;
    }
    checker->Check(
        "wasm opcov: loop-free atomic wait timeout slice is protected", wait_ok,
        err);
  }

  // `wasm.synth.max_memory_bulk_bytes` rejects values above its bound.
  {
    std::string bound_err;
    const bool rejected_17 = TunableRegistry::Instance().Set(
        "wasm.synth.max_memory_bulk_bytes", 17.0, &bound_err);
    checker->Check("wasm opcov: max_memory_bulk_bytes rejects values above 16",
                   !rejected_17, rejected_17 ? "accepted 17" : bound_err);
  }

  // `IsUsableTag` rejects tags with non-empty results in `EmitVoidThrowRef`.
  {
    std::vector<uint8_t> mod = BuildWasmModuleHeader();
    AppendWasmSection(&mod, 1, {0x01, 0x60, 0x00, 0x01, 0x7f});  // () -> i32
    AppendWasmSection(&mod, 3, {0x01, 0x00});
    AppendWasmSection(&mod, 13, {0x01, 0x00, 0x00});  // tag 0: () -> (i32)
    AppendWasmSection(&mod, 10, {0x01, 0x04, 0x00, 0x41, 0x00, 0x0b});
    auto a = wasm::AnalyzeModule(mod);
    bool ok = a != nullptr && a->functions.size() == 1;
    uint64_t invalid_before =
        wasm::TypingManager::Instance().Stats().body_checks_invalid;
    if (ok) {
      ScopedTunableRestore restore;
      ok = ZeroAllVoidWeights(&restore) &&
           restore.Set("wasm.synth.void_throw_ref_weight", 100.0);
      Random rng(0x7a901u);
      const uint32_t off = a->functions[0].instructions.back().offset;
      for (int i = 0; i < 20 && ok; ++i) {
        std::vector<uint8_t> seq;
        wasm::SynthContext ctx{*a, a->functions[0], rng, {}};
        if (!wasm::EmitVoidSequence(ctx, /*depth=*/2, &seq)) {
          continue;
        }
        std::shared_ptr<const wasm::ModuleAnalysis> check_a = a;
        wasm::BodyEditResult res = wasm::CheckAndApplyBodyEdit(
            mod, &check_a, a->functions[0].index, off, 0, seq);
        if (!res.applied()) {
          ok = false;
        }
      }
    }
    const uint64_t inv_delta =
        wasm::TypingManager::Instance().Stats().body_checks_invalid -
        invalid_before;
    checker->Check("wasm opcov: throw_ref ignores tags with non-empty results",
                   ok && inv_delta == 0,
                   StringPrintf("invalid=%llu",
                                static_cast<unsigned long long>(inv_delta)));
  }

  // `MatchingReadableLocals` ignores uninitialized non-defaultable locals.
  {
    std::vector<uint8_t> mod = BuildWasmModuleHeader();
    AppendWasmSection(&mod, 1,
                      {
                          0x02,
                          0x4e,
                          0x02,
                          0x4d,
                          0x01,
                          0x5f,
                          0x01,
                          0x7f,
                          0x01,
                          0x4c,
                          0x00,
                          0x5f,
                          0x00,
                          0x60,
                          0x00,
                          0x00,  // type 2: () -> ()
                      });
    AppendWasmSection(&mod, 3, {0x01, 0x02});
    // Non-parameter uninitialized local `(ref 0)` (described struct, index 0).
    AppendWasmSection(&mod, 10,
                      {0x01, 0x06, 0x01, 0x01, 0x64, 0x00, 0x01, 0x0b});
    auto a = wasm::AnalyzeModule(mod);
    bool ok = a != nullptr && a->functions.size() == 1;
    const uint64_t invalid_before =
        wasm::TypingManager::Instance().Stats().body_checks_invalid;
    int applied_count = 0;
    if (ok) {
      ScopedTunableRestore restore;
      ok = ZeroAllVoidWeights(&restore) &&
           restore.Set("wasm.synth.void_custom_desc_weight", 100.0) &&
           restore.Set("wasm.synth.desc_struct_new_weight", 0.0) &&
           restore.Set("wasm.synth.desc_ref_get_weight", 0.0) &&
           restore.Set("wasm.synth.desc_br_on_cast_weight", 0.0) &&
           restore.Set("wasm.synth.desc_cast_eq_weight", 100.0) &&
           restore.Set("wasm.synth.desc_exact_cast_chance", 0.0);
      Random rng(0xde5c01u);
      const uint32_t off = a->functions[0].instructions.back().offset;
      for (int i = 0; i < 20 && ok; ++i) {
        std::vector<uint8_t> seq;
        wasm::SynthContext ctx{*a, a->functions[0], rng, {}};
        if (!wasm::EmitVoidSequence(ctx, /*depth=*/2, &seq)) {
          continue;
        }
        std::shared_ptr<const wasm::ModuleAnalysis> check_a = a;
        wasm::BodyEditResult res = wasm::CheckAndApplyBodyEdit(
            mod, &check_a, a->functions[0].index, off, 0, seq);
        if (!res.applied()) {
          ok = false;
        } else {
          ++applied_count;
        }
      }
    }
    const uint64_t inv_delta =
        wasm::TypingManager::Instance().Stats().body_checks_invalid -
        invalid_before;
    checker->Check(
        "wasm opcov: custom descriptors ignore uninitialized non-defaultable "
        "locals",
        ok && applied_count > 0 && inv_delta == 0,
        StringPrintf("applied=%d invalid=%llu", applied_count,
                     static_cast<unsigned long long>(inv_delta)));
  }

  // `EmitVoidLegacyTry` keeps `preferred_tag` when an earlier tag fails
  // `ValidExceptionTags`.
  {
    std::vector<uint8_t> mod = BuildWasmModuleHeader();
    AppendWasmSection(&mod, 1,
                      {
                          0x02,
                          0x60,
                          0x00,
                          0x01,
                          0x7f,  // type 0: () -> (i32)
                          0x60,
                          0x00,
                          0x00,  // type 1: () -> ()
                      });
    AppendWasmSection(&mod, 3, {0x01, 0x01});
    // Tag 0 has a result (excluded), tags 1 and 2 are valid `() -> ()`.
    AppendWasmSection(&mod, 13, {0x03, 0x00, 0x00, 0x00, 0x01, 0x00, 0x01});
    AppendWasmSection(&mod, 10,
                      {0x01, 0x06, 0x00, 0x06, 0x40, 0x01, 0x0b, 0x0b});
    auto a = wasm::AnalyzeModule(mod);
    bool ok = a != nullptr && a->functions.size() == 1;
    int catch2_seen = 0;
    int tag_mismatch = 0;
    if (ok) {
      ScopedTunableRestore restore;
      ok = ZeroAllVoidWeights(&restore) &&
           restore.Set("wasm.synth.void_legacy_try_weight", 100.0) &&
           restore.Set("wasm.synth.legacy_catch_weight", 100.0) &&
           restore.Set("wasm.synth.legacy_catch_all_weight", 0.0) &&
           restore.Set("wasm.synth.legacy_delegate_weight", 0.0) &&
           restore.Set("wasm.synth.legacy_try_throw_chance", 1.0);
      Random rng(0x1e6a02u);
      const uint32_t off = a->functions[0].instructions.back().offset;
      for (int i = 0; i < 40 && ok; ++i) {
        std::vector<uint8_t> seq;
        wasm::SynthContext ctx{*a, a->functions[0], rng, {}};
        if (!wasm::EmitVoidSequence(ctx, /*depth=*/1, &seq)) {
          ok = false;
          break;
        }
        std::shared_ptr<const wasm::ModuleAnalysis> check_a = a;
        wasm::BodyEditResult res = wasm::CheckAndApplyBodyEdit(
            mod, &check_a, a->functions[0].index, off, 0, seq);
        if (!res.applied()) {
          ok = false;
          break;
        }
        auto edited_a = wasm::AnalyzeModule(res.new_module);
        if (edited_a == nullptr || edited_a->functions.empty()) {
          ok = false;
          break;
        }
        uint32_t thrown_tag = 999;
        uint32_t caught_tag = 999;
        for (const wasm::InstructionRecord& inst :
             edited_a->functions[0].instructions) {
          if (inst.offset < off || inst.length <= 1 ||
              static_cast<uint64_t>(inst.offset) + inst.length >
                  res.new_module.size()) {
            continue;
          }
          size_t pos = 1;
          uint32_t imm = 0;
          if (!wasm::DecodeU32Leb(std::span<const uint8_t>(res.new_module)
                                      .subspan(inst.offset, inst.length),
                                  &pos, &imm)) {
            continue;
          }
          if (inst.opcode == wasm::kOpThrow) {
            thrown_tag = imm;
          } else if (inst.opcode == wasm::kOpCatch) {
            caught_tag = imm;
          }
        }
        if (caught_tag == 2) {
          ++catch2_seen;
          if (thrown_tag != 2) {
            ++tag_mismatch;
          }
        }
      }
    }
    checker->Check(
        "wasm opcov: EmitVoidLegacyTry keeps preferred tag when earlier tag is "
        "invalid",
        ok && catch2_seen > 0 && tag_mismatch == 0,
        StringPrintf("catch2=%d mismatch=%d", catch2_seen, tag_mismatch));
  }

  // Single synthesis call never mixes legacy `try` and `try_table`/`throw_ref`.
  {
    std::vector<uint8_t> mod = BuildWasmModuleHeader();
    AppendWasmSection(&mod, 1, {0x01, 0x60, 0x00, 0x00});
    AppendWasmSection(&mod, 3, {0x01, 0x00});
    AppendWasmSection(&mod, 13, {0x01, 0x00, 0x00});
    AppendWasmSection(&mod, 10, {0x01, 0x03, 0x00, 0x01, 0x0b});
    auto a = wasm::AnalyzeModule(mod);
    bool ok = a != nullptr && !a->has_legacy_eh && !a->has_exnref;
    int legacy_seen = 0;
    int exnref_seen = 0;
    int mixed_seen = 0;
    if (ok) {
      ScopedTunableRestore restore;
      ok = ZeroAllVoidWeights(&restore) &&
           restore.Set("wasm.synth.void_try_table_weight", 50.0) &&
           restore.Set("wasm.synth.void_throw_ref_weight", 50.0) &&
           restore.Set("wasm.synth.void_legacy_try_weight", 50.0) &&
           restore.Set("wasm.synth.void_if_weight", 40.0) &&
           restore.Set("wasm.synth.void_block_weight", 20.0) &&
           restore.Set("wasm.synth.inner_try_table_weight", 50.0) &&
           restore.Set("wasm.synth.inner_legacy_try_weight", 50.0);
      Random rng(0xe401u);
      const uint32_t off = a->functions[0].instructions.back().offset;
      for (int i = 0; i < 60 && ok; ++i) {
        std::vector<uint8_t> seq;
        wasm::SynthContext ctx{*a, a->functions[0], rng, {}};
        if (!wasm::EmitVoidSequence(ctx, /*depth=*/3, &seq)) {
          continue;
        }
        std::shared_ptr<const wasm::ModuleAnalysis> check_a = a;
        wasm::BodyEditResult res = wasm::CheckAndApplyBodyEdit(
            mod, &check_a, a->functions[0].index, off, 0, seq);
        if (!res.applied()) {
          ok = false;
          break;
        }
        auto edited_a = wasm::AnalyzeModule(res.new_module);
        if (edited_a == nullptr) {
          ok = false;
          break;
        }
        if (edited_a->has_legacy_eh && edited_a->has_exnref) {
          ++mixed_seen;
        } else if (edited_a->has_legacy_eh) {
          ++legacy_seen;
        } else if (edited_a->has_exnref) {
          ++exnref_seen;
        }
      }
    }
    checker->Check(
        "wasm opcov: single synthesis call never mixes legacy try and "
        "try_table",
        ok && mixed_seen == 0 && legacy_seen > 0 && exnref_seen > 0,
        StringPrintf("legacy=%d exnref=%d mixed=%d", legacy_seen, exnref_seen,
                     mixed_seen));
  }

  // `EmitStringRefOpcode` aborts cleanly when `EmitBoundedIndex` fails on a
  // memory64 module with an `i64` parameter and no `i32` leaves.
  {
    std::vector<uint8_t> sr_mod = BuildWasmModuleHeader();
    AppendWasmSection(&sr_mod, 1, {0x01, 0x60, 0x01, 0x7e, 0x01, 0x67});
    AppendWasmSection(&sr_mod, 3, {0x01, 0x00});
    AppendWasmSection(&sr_mod, 5, {0x01, 0x04, 0x01});  // memory64, min 1 page
    AppendWasmSection(&sr_mod, 10, {0x01, 0x04, 0x00, 0xd0, 0x67, 0x0b});
    auto a = wasm::AnalyzeModule(sr_mod);
    bool ok = a != nullptr && !a->functions.empty() && a->stringref_enabled;
    const uint64_t invalid_before =
        wasm::TypingManager::Instance().Stats().body_checks_invalid;
    int applied_count = 0;
    if (ok) {
      ScopedTunableRestore restore;
      ok = ZeroAllVoidWeights(&restore) &&
           ZeroAllValueAndLeafWeights(&restore) &&
           restore.Set("wasm.synth.void_stringref_weight", 100.0) &&
           restore.Set("wasm.synth.leaf_local_weight", 100.0) &&
           restore.Set("wasm.synth.leaf_chance", 1.0);
      Random rng(0x5712u);
      const uint32_t off = a->functions[0].instructions.back().offset;
      for (int i = 0; i < 60 && ok; ++i) {
        std::vector<uint8_t> seq;
        wasm::SynthContext ctx{*a, a->functions[0], rng, {}};
        if (!wasm::EmitVoidSequence(ctx, /*depth=*/2, &seq)) {
          continue;
        }
        std::shared_ptr<const wasm::ModuleAnalysis> check_a = a;
        wasm::BodyEditResult res = wasm::CheckAndApplyBodyEdit(
            sr_mod, &check_a, a->functions[0].index, off, 0, seq);
        if (!res.applied()) {
          ok = false;
        } else {
          ++applied_count;
        }
      }
    }
    const uint64_t inv_delta =
        wasm::TypingManager::Instance().Stats().body_checks_invalid -
        invalid_before;
    checker->Check(
        "wasm opcov: stringref aborts cleanly when EmitBoundedIndex fails",
        ok && applied_count > 0 && inv_delta == 0,
        StringPrintf("applied=%d invalid=%llu", applied_count,
                     static_cast<unsigned long long>(inv_delta)));
  }
}

// Wraps synthesized void code bytes into a full body for `func_index`, checks
// the body with V8, patches the module, and counts all decoded opcodes.
bool ValidateAndCountBatch(const std::vector<uint8_t>& module_bytes,
                           const wasm::ModuleAnalysis& analysis,
                           uint32_t func_index, uint32_t extra_i32_locals,
                           const std::vector<uint8_t>& body_code,
                           const std::vector<uint8_t>& epilogue,
                           std::unordered_set<uint32_t>* seen,
                           std::string* err) {
  std::vector<uint8_t> full_body;
  full_body.reserve(8 + body_code.size() + epilogue.size() + 1);
  if (extra_i32_locals == 0) {
    full_body.push_back(0x00);
  } else {
    full_body.push_back(0x01);
    wasm::EncodeU32Leb(extra_i32_locals, &full_body);
    full_body.push_back(0x7f);  // i32
  }
  full_body.insert(full_body.end(), body_code.begin(), body_code.end());
  full_body.insert(full_body.end(), epilogue.begin(), epilogue.end());
  full_body.push_back(static_cast<uint8_t>(wasm::kOpEnd));

  const wasm::BodyCheckResult check =
      wasm::CheckFunctionBody(analysis, func_index, full_body);
  if (!check.ok()) {
    *err = check.error;
    return false;
  }
  std::vector<uint8_t> patched;
  const uint32_t indices[1] = {func_index};
  if (!wasm::ReplaceFunctionBodies(module_bytes, analysis, indices, full_body,
                                   &patched, err)) {
    return false;
  }
  std::unordered_map<uint32_t, uint64_t> counts;
  if (!wasm::CountModuleOpcodes(patched, &counts, nullptr, err)) {
    return false;
  }
  for (const auto& [op, c] : counts) {
    if (c > 0) {
      seen->insert(op);
    }
  }
  return true;
}

// Runs the synthesizer across value types, void sequences, and top transforms,
// validating every batch with V8 and recording all decoded opcodes.
bool HarvestSynthOpcodes(const std::vector<uint8_t>& module_bytes,
                         const wasm::ModuleAnalysis& analysis,
                         uint32_t func_index,
                         const std::vector<wasm::ValueType>& value_types,
                         const std::vector<uint8_t>& epilogue,
                         int value_trials_per_type, int void_trials,
                         int transform_trials_per_type,
                         std::unordered_set<uint32_t>* seen, std::string* err) {
  const wasm::FunctionAnalysis* fn = analysis.FindDefinedFunction(func_index);
  if (fn == nullptr) {
    *err = "function index not found";
    return false;
  }
  Random rng(0x0bc0de01ull + func_index);
  uint32_t extra_i32_locals = 0;
  wasm::SynthContext ctx{analysis, *fn, rng, {}, nullptr, 0, &extra_i32_locals};
  const std::vector<uint8_t> drop_bytes = wasm::EncodeOpcode(wasm::kOpDrop);

  std::vector<uint8_t> batch;
  constexpr size_t kFlushBytes = 8192;
  auto flush = [&]() -> bool {
    if (batch.empty()) {
      return true;
    }
    if (!ValidateAndCountBatch(module_bytes, analysis, func_index,
                               extra_i32_locals, batch, epilogue, seen, err)) {
      return false;
    }
    batch.clear();
    extra_i32_locals = 0;
    return true;
  };

  for (const wasm::ValueType& type : value_types) {
    const int trials = type == wasm::ValueType::V128()
                           ? value_trials_per_type * 8
                           : value_trials_per_type;
    for (int i = 0; i < trials; ++i) {
      const size_t saved = batch.size();
      if (wasm::EmitValue(ctx, type, /*depth=*/2, &batch)) {
        batch.insert(batch.end(), drop_bytes.begin(), drop_bytes.end());
      } else {
        batch.resize(saved);
      }
      if (batch.size() >= kFlushBytes && !flush()) {
        return false;
      }
    }
  }

  for (int i = 0; i < void_trials; ++i) {
    const size_t saved = batch.size();
    if (!wasm::EmitVoidSequence(ctx, /*depth=*/2, &batch)) {
      batch.resize(saved);
    }
    if (batch.size() >= kFlushBytes && !flush()) {
      return false;
    }
  }

  for (const wasm::ValueType& type : value_types) {
    for (int i = 0; i < transform_trials_per_type; ++i) {
      const size_t saved = batch.size();
      if (wasm::EmitValue(ctx, type, /*depth=*/0, &batch) &&
          wasm::EmitTopTransform(ctx, type, /*depth=*/1, &batch)) {
        batch.insert(batch.end(), drop_bytes.begin(), drop_bytes.end());
      } else {
        batch.resize(saved);
      }
      if (batch.size() >= kFlushBytes && !flush()) {
        return false;
      }
    }
  }

  return flush();
}

}  // namespace

void RunWasmOpcodeCoverageChecks(Checker* checker) {
  std::string v8_err;
  if (!InitializeV8(FuzzConfig().v8_flags, &v8_err)) {
    checker->Check("wasm opcov: V8 initializes", false, v8_err);
    return;
  }

  // Check 1: Every V8 opcode in FOREACH_OPCODE has a known proposal and flag.
  const std::vector<wasm::OpcodeInfo>& all_ops = wasm::AllV8Opcodes();
  std::unordered_map<uint32_t, const wasm::OpcodeInfo*> by_code;
  std::string unknown_ops;
  for (const wasm::OpcodeInfo& info : all_ops) {
    by_code.emplace(info.opcode, &info);
    if (std::strcmp(info.proposal, "unknown") == 0 ||
        std::strcmp(info.flag, "unknown") == 0 || info.name[0] == '\0') {
      if (!unknown_ops.empty()) {
        unknown_ops += ", ";
      }
      unknown_ops += StringPrintf("0x%x(%s)", info.opcode, info.name);
    }
  }
  checker->Check(
      "wasm opcov: every FOREACH_OPCODE entry has a proposal and flag",
      !all_ops.empty() && unknown_ops.empty(),
      unknown_ops.empty() ? StringPrintf("%zu opcodes", all_ops.size())
                          : "unclassified: " + unknown_ops);

  // Check 2: CountModuleOpcodes decodes a known module accurately.
  const std::vector<uint8_t> fixture = BuildCoverageFixtureModule();
  std::string count_err;
  std::unordered_map<uint32_t, uint64_t> counts;
  std::unordered_map<uint32_t, uint64_t> hits;
  const bool counted =
      wasm::CountModuleOpcodes(fixture, &counts, &hits, &count_err);
  const bool counts_exact =
      counted && counts[wasm::kOpLocalGet] == 2 && counts[wasm::kOpEnd] == 3 &&
      hits[wasm::kOpLocalGet] == 1 && hits[wasm::kOpEnd] == 1;
  checker->Check(
      "wasm opcov: CountModuleOpcodes decodes fixture counts accurately",
      counts_exact,
      counted ? StringPrintf(
                    "local.get=%llu end=%llu",
                    static_cast<unsigned long long>(counts[wasm::kOpLocalGet]),
                    static_cast<unsigned long long>(counts[wasm::kOpEnd]))
              : count_err);

  // Check 3: Exclusion list integrity (valid opcodes, non-empty reasons, no
  // duplicates).
  const std::vector<wasm::ExcludedSynthOpcode>& excluded =
      wasm::AllExcludedSynthOpcodes();
  std::unordered_map<uint32_t, const char*> excluded_map;
  std::string excl_err;
  for (const wasm::ExcludedSynthOpcode& entry : excluded) {
    if (!by_code.contains(entry.opcode)) {
      excl_err += StringPrintf("unknown opcode 0x%x; ", entry.opcode);
    }
    if (entry.reason == nullptr || entry.reason[0] == '\0') {
      excl_err += StringPrintf("empty reason for 0x%x; ", entry.opcode);
    }
    if (!excluded_map.emplace(entry.opcode, entry.reason).second) {
      excl_err += StringPrintf("duplicate 0x%x; ", entry.opcode);
    }
  }
  checker->Check("wasm opcov: exclusion list entries are valid and reasoned",
                 excl_err.empty(),
                 excl_err.empty()
                     ? StringPrintf("%zu excluded opcodes", excluded.size())
                     : excl_err);

  // Check 4: Empirically harvest every opcode the synthesizer produces across
  // the standard fixture and the FP16 fixture, validating every batch with V8.
  std::string err;
  std::shared_ptr<const wasm::ModuleAnalysis> std_analysis =
      wasm::AnalyzeModule(fixture, &err);
  if (std_analysis == nullptr) {
    checker->Check("wasm opcov: standard fixture analyzes", false, err);
    return;
  }

  const std::vector<uint8_t> fp16_fixture = BuildFp16FixtureModule();
  std::shared_ptr<const wasm::ModuleAnalysis> fp16_analysis =
      wasm::AnalyzeModule(fp16_fixture, &err);
  if (fp16_analysis == nullptr || !fp16_analysis->fp16_enabled) {
    checker->Check("wasm opcov: fp16 fixture analyzes with fp16 enabled", false,
                   fp16_analysis == nullptr ? err : "fp16_enabled=false");
    return;
  }

  const std::vector<uint8_t> desc_fixture = BuildCustomDescFixtureModule();
  std::shared_ptr<const wasm::ModuleAnalysis> desc_analysis =
      wasm::AnalyzeModule(desc_fixture, &err);
  if (desc_analysis == nullptr || desc_analysis->functions.empty()) {
    checker->Check("wasm opcov: custom-desc fixture analyzes", false, err);
    return;
  }

  const std::vector<uint8_t> legacy_fixture = BuildLegacyEhFixtureModule();
  std::shared_ptr<const wasm::ModuleAnalysis> legacy_analysis =
      wasm::AnalyzeModule(legacy_fixture, &err);
  if (legacy_analysis == nullptr || !legacy_analysis->has_legacy_eh ||
      legacy_analysis->has_exnref) {
    checker->Check("wasm opcov: legacy-EH fixture analyzes cleanly", false,
                   legacy_analysis == nullptr ? err : "unexpected EH flags");
    return;
  }

  const std::vector<uint8_t> stringref_fixture = BuildStringRefFixtureModule();
  std::shared_ptr<const wasm::ModuleAnalysis> stringref_analysis =
      wasm::AnalyzeModule(stringref_fixture, &err);
  if (stringref_analysis == nullptr || !stringref_analysis->stringref_enabled ||
      stringref_analysis->num_stringref_literals != 2) {
    checker->Check(
        "wasm opcov: stringref fixture analyzes cleanly", false,
        stringref_analysis == nullptr ? err : "stringref_enabled=false");
    return;
  }

  std::unordered_set<uint32_t> produced;
  const std::vector<wasm::ValueType> std_types = {
      wasm::ValueType::I32(),
      wasm::ValueType::I64(),
      wasm::ValueType::F32(),
      wasm::ValueType::F64(),
      wasm::ValueType::V128(),
      wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kFuncRef, true),
      wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kExternRef, true),
      wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kAnyRef, true),
      wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kAnyRef, false),
      wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kEqRef, true),
      wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kI31Ref, true),
      wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kStructRef, true),
      wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kArrayRef, true),
      wasm::ValueType::IndexedRef(0, true),
      wasm::ValueType::IndexedRef(0, false),
      wasm::ValueType::IndexedRef(1, false),
      wasm::ValueType::IndexedRef(2, true),
      wasm::ValueType::IndexedRef(2, false),
      wasm::ValueType::IndexedRef(3, true),
      wasm::ValueType::IndexedRef(7, false),
  };
  const std::vector<uint8_t> std_epilogue = {0x20, 0x00};  // local.get 0 (i32)

  // Run a default pass and a short pass with `trap_convert_chance=1` so the
  // selftest covers rare trapping float-to-int opcodes quickly.
  bool harvest_ok =
      HarvestSynthOpcodes(fixture, *std_analysis, /*func_index=*/2, std_types,
                          std_epilogue, /*value_trials_per_type=*/3000,
                          /*void_trials=*/4000,
                          /*transform_trials_per_type=*/300, &produced, &err);
  if (!harvest_ok) {
    err = "std: " + err;
  }
  if (harvest_ok) {
    ScopedTunableRestore trap_conv;
    harvest_ok =
        trap_conv.Set("wasm.synth.trap_convert_chance", 1.0) &&
        HarvestSynthOpcodes(fixture, *std_analysis, /*func_index=*/2,
                            {wasm::ValueType::I32(), wasm::ValueType::I64()},
                            std_epilogue,
                            /*value_trials_per_type=*/3000, /*void_trials=*/0,
                            /*transform_trials_per_type=*/0, &produced, &err);
    if (!harvest_ok) {
      err = "std_conv: " + err;
    }
  }
  if (harvest_ok) {
    const std::vector<wasm::ValueType> fp16_types = {
        wasm::ValueType::F32(),
        wasm::ValueType::V128(),
    };
    // Epilogue: local.get 1 (f32).
    harvest_ok = HarvestSynthOpcodes(
        fp16_fixture, *fp16_analysis, /*func_index=*/0, fp16_types,
        {0x20, 0x01}, /*value_trials_per_type=*/2000, /*void_trials=*/800,
        /*transform_trials_per_type=*/200, &produced, &err);
    if (!harvest_ok) {
      err = "fp16: " + err;
    }
  }
  if (harvest_ok) {
    const std::vector<wasm::ValueType> desc_types = {
        wasm::ValueType::IndexedRef(0, false, true),
        wasm::ValueType::IndexedRef(0, true, false),
        wasm::ValueType::IndexedRef(1, false, true),
        wasm::ValueType::IndexedRef(1, true, false),
        wasm::ValueType::IndexedRef(2, false, true),
        wasm::ValueType::IndexedRef(3, true, true),
        wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kAnyRef, true),
    };
    harvest_ok = HarvestSynthOpcodes(
        desc_fixture, *desc_analysis, /*func_index=*/0, desc_types,
        {0x41, 0x00}, /*value_trials_per_type=*/1200, /*void_trials=*/1500,
        /*transform_trials_per_type=*/100, &produced, &err);
    if (!harvest_ok) {
      err = "desc: " + err;
    }
  }
  if (harvest_ok) {
    const std::vector<wasm::ValueType> legacy_types = {
        wasm::ValueType::I32(),
    };
    harvest_ok = HarvestSynthOpcodes(
        legacy_fixture, *legacy_analysis, /*func_index=*/0, legacy_types,
        {0x20, 0x00}, /*value_trials_per_type=*/1200, /*void_trials=*/1200,
        /*transform_trials_per_type=*/0, &produced, &err);
    if (!harvest_ok) {
      err = "legacy: " + err;
    }
  }
  const bool non_stringref_clean = !ContainsStringRefOpcode(produced);
  checker->Check(
      "wasm opcov: non-stringref modules emit zero stringref opcodes",
      non_stringref_clean,
      non_stringref_clean ? "0 stringref opcodes" : "stringref opcode leaked");

  if (harvest_ok) {
    const std::vector<wasm::ValueType> stringref_types = {
        wasm::ValueType::I32(),
        wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kStringRef, true),
        wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kStringRef, false),
        wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kStringViewWtf8,
                                     false),
        wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kStringViewWtf16,
                                     false),
        wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kStringViewIter,
                                     false),
        wasm::ValueType::IndexedRef(0, true),
        wasm::ValueType::IndexedRef(1, true),
    };
    harvest_ok = HarvestSynthOpcodes(
        stringref_fixture, *stringref_analysis, /*func_index=*/0,
        stringref_types, {0x20, 0x00}, /*value_trials_per_type=*/2000,
        /*void_trials=*/2500, /*transform_trials_per_type=*/200, &produced,
        &err);
    if (!harvest_ok) {
      err = "stringref: " + err;
    }
  }
  checker->Check(
      "wasm opcov: synthesizer harvest batches pass CheckFunctionBody",
      harvest_ok,
      harvest_ok ? StringPrintf("%zu distinct opcodes decoded", produced.size())
                 : err);
  if (!harvest_ok) {
    return;
  }

  // Check 5: Every FOREACH_OPCODE entry is either produced by the synthesizer
  // or listed in AllExcludedSynthOpcodes() with a reason.
  std::string uncovered;
  size_t uncovered_count = 0;
  std::string stale_excluded;
  size_t stale_count = 0;
  for (const wasm::OpcodeInfo& info : all_ops) {
    const bool is_produced = produced.contains(info.opcode);
    const bool is_excluded = excluded_map.contains(info.opcode);
    if (!is_produced && !is_excluded) {
      uncovered_count++;
      if (uncovered_count <= 20) {
        if (!uncovered.empty()) {
          uncovered += ", ";
        }
        uncovered += StringPrintf("%s(0x%x)", info.name, info.opcode);
      }
    } else if (is_produced && is_excluded) {
      stale_count++;
      if (stale_count <= 20) {
        if (!stale_excluded.empty()) {
          stale_excluded += ", ";
        }
        stale_excluded += StringPrintf("%s(0x%x)", info.name, info.opcode);
      }
    }
  }
  checker->Check(
      "wasm opcov: every V8 FOREACH_OPCODE is produced or explicitly excluded",
      uncovered_count == 0,
      uncovered_count == 0
          ? StringPrintf("%zu produced + %zu excluded = %zu total",
                         produced.size(), excluded.size(), all_ops.size())
          : StringPrintf("%zu uncovered: %s", uncovered_count,
                         uncovered.c_str()));
  checker->Check(
      "wasm opcov: no excluded opcode is produced by the synthesizer",
      stale_count == 0,
      stale_count == 0 ? StringPrintf("%zu exclusions clean", excluded.size())
                       : StringPrintf("%zu stale exclusions: %s", stale_count,
                                      stale_excluded.c_str()));

  CheckSynthSafetyRegressions(checker);
}

}  // namespace redline
