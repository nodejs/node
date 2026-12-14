// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/commands/selftest_wasm_gc.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <unordered_set>
#include <vector>

#include "experimental/redline/base/log.h"
#include "experimental/redline/base/v8_runtime.h"
#include "experimental/redline/commands/selftest_wasm_helpers.h"
#include "experimental/redline/core/environment.h"
#include "experimental/redline/core/program.h"
#include "experimental/redline/core/random.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/engine/config.h"
#include "experimental/redline/fast/ast.h"
#include "experimental/redline/generators/generator.h"
#include "experimental/redline/generators/wasm_module.h"
#include "experimental/redline/mutators/mutator.h"
#include "experimental/redline/wasm/body_edit.h"
#include "experimental/redline/wasm/opcodes.h"
#include "experimental/redline/wasm/synth.h"
#include "experimental/redline/wasm/synth_internal.h"
#include "experimental/redline/wasm/typing.h"
#include "experimental/redline/wasm/v8_random_module.h"
#include "experimental/redline/wasm/wire_edit.h"

namespace redline {

namespace {

void RecordOpcodesFromDetail(const std::string& detail,
                             std::unordered_set<std::string>* seen) {
  const size_t open = detail.find('[');
  const size_t close = detail.rfind(']');
  if (open == std::string::npos || close == std::string::npos ||
      close <= open + 1) {
    return;
  }
  size_t pos = open + 1;
  while (pos < close) {
    while (pos < close && detail[pos] == ' ') {
      pos++;
    }
    size_t comma = detail.find(',', pos);
    if (comma == std::string::npos || comma > close) {
      comma = close;
    }
    size_t end = comma;
    while (end > pos && detail[end - 1] == ' ') {
      end--;
    }
    if (end > pos) {
      seen->insert(detail.substr(pos, end - pos));
    }
    pos = comma + 1;
  }
}

std::vector<uint32_t> RequiredGcOpcodes() {
  return {
      wasm::kOpStructNew,        wasm::kOpStructNewDefault,
      wasm::kOpStructGet,        wasm::kOpStructGetS,
      wasm::kOpStructGetU,       wasm::kOpStructSet,
      wasm::kOpArrayNew,         wasm::kOpArrayNewDefault,
      wasm::kOpArrayNewFixed,    wasm::kOpArrayGet,
      wasm::kOpArrayGetS,        wasm::kOpArrayGetU,
      wasm::kOpArraySet,         wasm::kOpArrayLen,
      wasm::kOpArrayFill,        wasm::kOpArrayCopy,
      wasm::kOpRefI31,           wasm::kOpI31GetS,
      wasm::kOpI31GetU,          wasm::kOpRefFunc,
      wasm::kOpAnyConvertExtern, wasm::kOpExternConvertAny,
      wasm::kOpRefCast,          wasm::kOpRefCastNull,
      wasm::kOpRefAsNonNull,     wasm::kOpRefTest,
      wasm::kOpRefTestNull,      wasm::kOpRefEq,
      wasm::kOpRefIsNull,
  };
}

std::string FormatMissingNames(const std::vector<uint32_t>& required,
                               const std::unordered_set<std::string>& seen) {
  std::string missing;
  for (uint32_t op : required) {
    const char* name = wasm::OpcodeName(op);
    if (seen.count(name) == 0) {
      if (!missing.empty()) {
        missing += ", ";
      }
      missing += name;
    }
  }
  return missing;
}

std::vector<uint8_t> BuildGcTestModule() {
  std::vector<uint8_t> mod = BuildWasmModuleHeader();

  // Type section: 1 recursive group of 6 types.
  AppendWasmSection(&mod, 1,
                    {
                        0x01,  // 1 type entry (rec group)
                        0x4e,  // rec
                        0x06,  // 6 types in group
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
                        // type 4: func () -> (i32)
                        0x60,
                        0x00,
                        0x01,
                        0x7f,
                        // type 5: func ((ref null 0), (ref null 2), anyref,
                        //               externref, i31ref) -> (i32)
                        0x60,
                        0x05,
                        0x63,
                        0x00,
                        0x63,
                        0x02,
                        0x6e,
                        0x6f,
                        0x6c,
                        0x01,
                        0x7f,
                    });

  // Function section: func #0 (type 4), func #1 (type 5).
  AppendWasmSection(&mod, 3, {0x02, 0x04, 0x05});

  // Element section: 1 declarative segment declaring func #0 for `ref.func`.
  AppendWasmSection(&mod, 9, {0x01, 0x03, 0x00, 0x01, 0x00});

  // Code section: func #0 returns 7, func #1 returns 0.
  AppendWasmSection(
      &mod, 10,
      {0x02, 0x04, 0x00, 0x41, 0x07, 0x0b, 0x04, 0x00, 0x41, 0x00, 0x0b});
  return mod;
}

void CheckModuleTypeMetadata(Checker* checker) {
  const std::vector<uint8_t> mod = BuildGcTestModule();
  std::string err;
  auto a = wasm::AnalyzeModule(mod, &err);
  if (!checker->Check("wasm gc: hand-crafted GC module analyzes",
                      a != nullptr && a->types.size() == 6, err)) {
    return;
  }

  const wasm::TypeDefInfo& t0 = a->types[0];
  const wasm::TypeDefInfo& t1 = a->types[1];
  const wasm::TypeDefInfo& t2 = a->types[2];
  const wasm::TypeDefInfo& t3 = a->types[3];
  const wasm::TypeDefInfo& t4 = a->types[4];
  const bool types_ok =
      t0.kind == wasm::TypeDefKind::kStruct &&
      t0.supertype == wasm::TypeDefInfo::kNoSupertype && !t0.is_final &&
      !t0.is_shared && t0.fields.size() == 2 &&
      t0.fields[0].type == wasm::ValueType::I32() && t0.fields[0].mut &&
      t0.fields[1].type.kind == wasm::ValueTypeKind::kI8 &&
      t0.fields[1].type.IsPacked() &&
      t0.fields[1].type.Unpacked() == wasm::ValueType::I32() &&
      !t0.fields[1].mut && t1.kind == wasm::TypeDefKind::kStruct &&
      t1.supertype == 0 && t1.is_final && t1.fields.size() == 3 &&
      t1.fields[2].type == wasm::ValueType::IndexedRef(0, true) &&
      t1.fields[2].mut && t2.kind == wasm::TypeDefKind::kArray &&
      t2.element_type.kind == wasm::ValueTypeKind::kI16 &&
      t2.element_type.IsPacked() && t2.element_mut &&
      t3.kind == wasm::TypeDefKind::kArray &&
      t3.element_type ==
          wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kAnyRef, true) &&
      t3.element_mut && t4.kind == wasm::TypeDefKind::kFunction &&
      t4.params.empty() && t4.results.size() == 1 &&
      t4.results[0] == wasm::ValueType::I32() &&
      a->declared_func_refs.size() == 1 && a->declared_func_refs[0] == 0;

  const wasm::ValueType ref0 = wasm::ValueType::IndexedRef(0, false);
  const wasm::ValueType ref0_null = wasm::ValueType::IndexedRef(0, true);
  const wasm::ValueType ref1 = wasm::ValueType::IndexedRef(1, false);
  const wasm::ValueType ref1_null = wasm::ValueType::IndexedRef(1, true);
  const wasm::ValueType ref2 = wasm::ValueType::IndexedRef(2, false);
  const wasm::ValueType ref4 = wasm::ValueType::IndexedRef(4, false);
  const wasm::ValueType structref =
      wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kStructRef, true);
  const wasm::ValueType arrayref =
      wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kArrayRef, true);
  const wasm::ValueType eqref =
      wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kEqRef, true);
  const wasm::ValueType anyref =
      wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kAnyRef, true);
  const wasm::ValueType funcref =
      wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kFuncRef, true);
  const wasm::ValueType externref =
      wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kExternRef, true);
  const wasm::ValueType exact0 =
      wasm::ValueType::IndexedRef(0, false, /*is_exact=*/true);

  const bool sub_ok =
      a->IsSubtypeOf(ref1, ref0) && a->IsSubtypeOf(ref1, ref0_null) &&
      !a->IsSubtypeOf(ref1_null, ref0) && !a->IsSubtypeOf(ref0, ref1) &&
      a->IsSubtypeOf(ref1, structref) && a->IsSubtypeOf(ref1, eqref) &&
      a->IsSubtypeOf(ref1, anyref) && a->IsSubtypeOf(ref2, arrayref) &&
      a->IsSubtypeOf(ref4, funcref) && !a->IsSubtypeOf(ref4, anyref) &&
      a->SameRefHierarchy(ref1, anyref) &&
      !a->SameRefHierarchy(ref1, funcref) &&
      a->SameRefHierarchy(ref4, funcref) &&
      !a->SameRefHierarchy(externref, anyref) && a->IsClassifiableRef(ref1) &&
      a->IsClassifiableRef(anyref) && a->IsClassifiableRef(funcref) &&
      !a->IsClassifiableRef(wasm::ValueType::I32()) &&
      !a->IsClassifiableRef(exact0);

  checker->Check(
      "wasm gc: ModuleAnalysis records struct, array, func types, declared "
      "func refs and subtyping",
      types_ok && sub_ok);
}

void CheckDirectGcSynth(Checker* checker) {
  const std::vector<uint8_t> mod = BuildGcTestModule();
  auto analysis = wasm::AnalyzeModule(mod);
  if (analysis == nullptr || analysis->functions.size() < 2) {
    checker->Check("wasm gc: direct synth test module analyzes", false);
    return;
  }
  const wasm::FunctionAnalysis& fn = analysis->functions[1];
  const std::vector<double>& numbers = Environment::Default().numbers();
  const std::vector<uint8_t> local_decls = {0x00};

  // Exercise `EmitValue`, `EmitVoidSequence` and `EmitTopTransform` with all
  // GC trap chances set to 0 and check that 100% pass `CheckFunctionBody` and
  // all required GC opcodes appear.
  ScopedTunableRestore restore;
  std::string tun_err;
  bool ok = restore.Set("wasm.synth.trap_gc_null_chance", 0.0, &tun_err) &&
            restore.Set("wasm.synth.trap_gc_cast_chance", 0.0, &tun_err) &&
            restore.Set("wasm.synth.trap_gc_oob_chance", 0.0, &tun_err);

  std::unordered_set<uint32_t> seen_ops;
  int checked = 0;
  std::string detail = tun_err;
  Random rng(404);

  const std::vector<wasm::ValueType> value_types = {
      wasm::ValueType::I32(),
      wasm::ValueType::IndexedRef(0, false),
      wasm::ValueType::IndexedRef(0, true),
      wasm::ValueType::IndexedRef(1, false),
      wasm::ValueType::IndexedRef(2, false),
      wasm::ValueType::IndexedRef(2, true),
      wasm::ValueType::IndexedRef(3, false),
      wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kAnyRef, true),
      wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kAnyRef, false),
      wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kExternRef, true),
      wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kExternRef, false),
      wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kI31Ref, false),
      wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kFuncRef, true),
      wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kFuncRef, false),
  };

  for (const wasm::ValueType& type : value_types) {
    const int iters = (type == wasm::ValueType::I32()) ? 240 : 40;
    for (int i = 0; i < iters && ok; ++i) {
      std::vector<uint8_t> seq;
      std::vector<uint32_t> ops;
      wasm::SynthContext sctx{*analysis, fn, rng, numbers, &ops};
      if (!wasm::EmitValue(sctx, type, /*depth=*/2, &seq) || seq.empty()) {
        ok = false;
        detail = "EmitValue failed for " + type.ToString();
        break;
      }
      for (uint32_t op : ops) {
        seen_ops.insert(op);
      }
      std::vector<uint8_t> body = local_decls;
      body.insert(body.end(), seq.begin(), seq.end());
      body.push_back(static_cast<uint8_t>(wasm::kOpDrop));
      body.push_back(static_cast<uint8_t>(wasm::kOpI32Const));
      body.push_back(0x00);
      body.push_back(static_cast<uint8_t>(wasm::kOpEnd));
      const wasm::BodyCheckResult res =
          wasm::CheckFunctionBody(*analysis, fn.index, body);
      if (!res.ok()) {
        ok = false;
        detail = "EmitValue(" + type.ToString() + "): " + res.error;
        break;
      }
      checked++;
    }
  }

  for (int i = 0; i < 160 && ok; ++i) {
    std::vector<uint8_t> seq;
    std::vector<uint32_t> ops;
    wasm::SynthContext sctx{*analysis, fn, rng, numbers, &ops};
    if (!wasm::EmitVoidSequence(sctx, /*depth=*/2, &seq) || seq.empty()) {
      ok = false;
      detail = "EmitVoidSequence failed";
      break;
    }
    for (uint32_t op : ops) {
      seen_ops.insert(op);
    }
    std::vector<uint8_t> body = local_decls;
    body.insert(body.end(), seq.begin(), seq.end());
    body.push_back(static_cast<uint8_t>(wasm::kOpI32Const));
    body.push_back(0x00);
    body.push_back(static_cast<uint8_t>(wasm::kOpEnd));
    const wasm::BodyCheckResult res =
        wasm::CheckFunctionBody(*analysis, fn.index, body);
    if (!res.ok()) {
      ok = false;
      detail = "EmitVoidSequence: " + res.error;
      break;
    }
    checked++;
  }

  const std::vector<wasm::ValueType> top_types = {
      wasm::ValueType::IndexedRef(1, false),
      wasm::ValueType::IndexedRef(0, true),
      wasm::ValueType::IndexedRef(2, false),
      wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kAnyRef, true),
      wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kI31Ref, false),
  };
  for (const wasm::ValueType& type : top_types) {
    for (int i = 0; i < 20 && ok; ++i) {
      std::vector<uint8_t> init_val;
      wasm::SynthContext init_ctx{*analysis, fn, rng, numbers, nullptr};
      std::vector<uint8_t> xform;
      std::vector<uint32_t> ops;
      wasm::SynthContext xform_ctx{*analysis, fn, rng, numbers, &ops};
      if (!wasm::EmitValue(init_ctx, type, /*depth=*/1, &init_val) ||
          !wasm::EmitTopTransform(xform_ctx, type, /*depth=*/2, &xform) ||
          xform.empty()) {
        ok = false;
        detail = "EmitTopTransform failed for " + type.ToString();
        break;
      }
      for (uint32_t op : ops) {
        seen_ops.insert(op);
      }
      std::vector<uint8_t> body = local_decls;
      body.insert(body.end(), init_val.begin(), init_val.end());
      body.insert(body.end(), xform.begin(), xform.end());
      body.push_back(static_cast<uint8_t>(wasm::kOpDrop));
      body.push_back(static_cast<uint8_t>(wasm::kOpI32Const));
      body.push_back(0x00);
      body.push_back(static_cast<uint8_t>(wasm::kOpEnd));
      const wasm::BodyCheckResult res =
          wasm::CheckFunctionBody(*analysis, fn.index, body);
      if (!res.ok()) {
        ok = false;
        detail = "EmitTopTransform(" + type.ToString() + "): " + res.error;
        break;
      }
      checked++;
    }
  }

  const std::string missing =
      FormatMissingOpcodes(RequiredGcOpcodes(), seen_ops);
  checker->Check(
      "wasm gc: direct synth passes CheckFunctionBody and emits every GC "
      "instruction",
      ok && missing.empty(),
      ok && missing.empty()
          ? StringPrintf("%d sequences checked, %zu distinct opcodes", checked,
                         seen_ops.size())
          : (detail.empty() ? "missing: " + missing : detail));
}

void CheckGcMutateSeeds(Checker* checker) {
  std::unique_ptr<MutatorSet> mutators = MutatorSet::CreateDefault();
  std::unique_ptr<GeneratorSet> generators = GeneratorSet::CreateDefault();
  const Environment& env = Environment::Default();
  Mutator* wasm_ins =
      mutators != nullptr ? mutators->Find("WasmInsert") : nullptr;
  if (wasm_ins == nullptr) {
    checker->Check("wasm gc: WasmInsert mutator is registered", false);
    return;
  }
  const std::vector<uint32_t> required = RequiredGcOpcodes();

  // 1. `RandomWasmModule` GC seeds: 100% valid outputs and all GC opcodes hit.
  {
    int gc_seeds = 0;
    int accepted = 0;
    int valid_after = 0;
    std::unordered_set<std::string> seen_names;
    std::string first_error;

    for (int s = 1; s <= 120 && gc_seeds < 60; ++s) {
      Random mod_rng(static_cast<uint64_t>(s));
      WasmModule mod = RandomWasmModule(mod_rng);
      if (!mod.has_gc) {
        continue;
      }
      gc_seeds++;
      auto prog = WrapWasmBytesProgram(mod.bytes);
      if (prog == nullptr) {
        first_error = StringPrintf("seed %d failed to wrap", s);
        break;
      }
      for (int k = 0; k < 20; ++k) {
        Random mut_rng(static_cast<uint64_t>(s) * 2027 +
                       static_cast<uint64_t>(k) * 7919);
        std::string detail;
        auto out = ApplyMutation(*wasm_ins, *prog, nullptr, mut_rng, env,
                                 *generators, 1, &detail);
        if (out == nullptr) {
          continue;
        }
        accepted++;
        RecordOpcodesFromDetail(detail, &seen_names);
        const fast::WasmBytesLiteral* lit = FindFirstWasmLiteral(out.get());
        std::string aerr;
        if (lit != nullptr &&
            wasm::AnalyzeModule(lit->bytes, &aerr) != nullptr) {
          valid_after++;
        } else if (first_error.empty()) {
          first_error = StringPrintf("seed %d sample %d (%s) invalid: %s", s, k,
                                     detail.c_str(), aerr.c_str());
        }
      }
    }
    const std::string missing = FormatMissingNames(required, seen_names);
    const bool ok = first_error.empty() && accepted > 0 &&
                    valid_after == accepted && missing.empty();
    checker->Check(
        "wasm gc: WasmInsert emits every GC instruction on RandomWasmModule GC "
        "seeds with 100% valid outputs",
        ok,
        ok ? StringPrintf("%d/%d valid across %d GC seeds", valid_after,
                          accepted, gc_seeds)
           : (first_error.empty() ? "missing: " + missing : first_error));
  }

  // 2. `V8WasmModule` GC seeds (when `V8_WASM_RANDOM_FUZZERS` is built).
  if (wasm::HasV8RandomModuleGenerator()) {
    int v8_seeds = 0;
    int accepted = 0;
    int valid_after = 0;
    std::unordered_set<std::string> seen_names;
    std::string first_error;

    for (int s = 1; s <= 120 && v8_seeds < 60; ++s) {
      Random seed_rng(static_cast<uint64_t>(5000 + s));
      std::vector<uint8_t> raw(256);
      for (uint8_t& b : raw) {
        b = static_cast<uint8_t>(seed_rng.Index(256));
      }
      wasm::V8GenRequest req;
      req.entry_point = wasm::V8GenEntryPoint::kRandom;
      req.options = wasm::V8GenOptions::kWasmGc;
      req.data = raw;
      wasm::V8GenModule gen;
      if (!wasm::GenerateV8WasmModule(req, &gen) || gen.bytes.empty()) {
        continue;
      }
      auto a0 = wasm::AnalyzeModule(gen.bytes);
      if (a0 == nullptr || a0->functions.empty()) {
        continue;
      }
      v8_seeds++;
      auto prog = WrapWasmBytesProgram(gen.bytes);
      if (prog == nullptr) {
        first_error = StringPrintf("v8 seed %d failed to wrap", s);
        break;
      }
      for (int k = 0; k < 20; ++k) {
        Random mut_rng(static_cast<uint64_t>(s) * 3037 +
                       static_cast<uint64_t>(k) * 7919);
        std::string detail;
        auto out = ApplyMutation(*wasm_ins, *prog, nullptr, mut_rng, env,
                                 *generators, 1, &detail);
        if (out == nullptr) {
          continue;
        }
        accepted++;
        RecordOpcodesFromDetail(detail, &seen_names);
        const fast::WasmBytesLiteral* lit = FindFirstWasmLiteral(out.get());
        std::string aerr;
        if (lit != nullptr &&
            wasm::AnalyzeModule(lit->bytes, &aerr) != nullptr) {
          valid_after++;
        } else if (first_error.empty()) {
          first_error = StringPrintf("v8 seed %d sample %d (%s) invalid: %s", s,
                                     k, detail.c_str(), aerr.c_str());
        }
      }
    }
    const std::string missing = FormatMissingNames(required, seen_names);
    const bool ok = first_error.empty() && accepted > 0 &&
                    valid_after == accepted && missing.empty();
    checker->Check(
        "wasm gc: WasmInsert emits every GC instruction on V8WasmModule GC "
        "seeds with 100% valid outputs",
        ok,
        ok ? StringPrintf("%d/%d valid across %d V8 GC seeds", valid_after,
                          accepted, v8_seeds)
           : (first_error.empty() ? "missing: " + missing : first_error));
  }

  // 3. Determinism on GC modules.
  {
    const std::vector<uint8_t> mod = BuildGcTestModule();
    auto prog = WrapWasmBytesProgram(mod);
    bool det_ok = prog != nullptr;
    int matched = 0;
    std::string det_detail;
    for (int i = 0; i < 20 && det_ok; ++i) {
      const uint64_t seed = 31000 + static_cast<uint64_t>(i) * 53;
      Random r1(seed);
      Random r2(seed);
      std::string d1;
      std::string d2;
      auto out1 = ApplyMutation(*wasm_ins, *prog, nullptr, r1, env, *generators,
                                1, &d1);
      auto out2 = ApplyMutation(*wasm_ins, *prog, nullptr, r2, env, *generators,
                                1, &d2);
      if ((out1 == nullptr) != (out2 == nullptr) || d1 != d2) {
        det_ok = false;
        det_detail = StringPrintf("step %d diverged (%s vs %s)", i, d1.c_str(),
                                  d2.c_str());
        break;
      }
      if (out1 != nullptr) {
        const fast::WasmBytesLiteral* l1 = FindFirstWasmLiteral(out1.get());
        const fast::WasmBytesLiteral* l2 = FindFirstWasmLiteral(out2.get());
        if (l1 == nullptr || l2 == nullptr || l1->bytes != l2->bytes) {
          det_ok = false;
          det_detail = StringPrintf("step %d bytes diverged", i);
          break;
        }
        matched++;
      }
    }
    checker->Check(
        "wasm gc: WasmInsert is deterministic on GC modules",
        det_ok && matched > 0,
        det_ok ? StringPrintf("%d/20 matched", matched) : det_detail);
  }
}

void CheckLoopControlProtectionAndSingleResultRef(Checker* checker) {
  static constexpr std::array<double, 4> numbers = {0.0, 1.0, 65.0, -1.0};
  std::string err;

  // 1. Inside loops (`site_loop_depth > 0`), `EmitVoidGcSet` and
  // `EmitVoidGcArrayBulk` write only to fresh objects (avoiding existing refs)
  // while permitting existing-ref writes at loop depth 0.
  {
    std::vector<uint8_t> mod = BuildWasmModuleHeader();
    // Types: 0 struct { mut i32 }, 1 array (mut i32), 2 void fn with ref
    // params.
    AppendWasmSection(&mod, 1,
                      {0x03, 0x5f, 0x01, 0x7f, 0x01, 0x5e, 0x7f, 0x01, 0x60,
                       0x02, 0x63, 0x00, 0x63, 0x01, 0x00});
    AppendWasmSection(&mod, 3, {0x01, 0x02});
    std::vector<uint8_t> code_payload = {0x01};
    // func 0: nop, end.
    AppendWasmCodeBody(&code_payload, {0x00, 0x01, 0x0b});
    AppendWasmSection(&mod, 10, code_payload);

    std::shared_ptr<const wasm::ModuleAnalysis> pa =
        wasm::AnalyzeModule(mod, &err);
    ScopedTunableRestore restore;
    bool guard_ok =
        pa != nullptr && pa->functions.size() == 1 &&
        restore.Set("wasm.synth.leaf_chance", 1.0, &err) &&
        restore.Set("wasm.synth.gc_existing_ref_chance", 1.0, &err) &&
        restore.Set("wasm.synth.trap_gc_null_chance", 0.0, &err) &&
        restore.Set("wasm.synth.trap_gc_oob_chance", 0.0, &err);

    Random rng(501);
    bool saw_depth0_existing_set = false;
    bool saw_depth0_existing_bulk = false;
    if (guard_ok) {
      const wasm::FunctionAnalysis& fn0 = pa->functions[0];
      for (int i = 0; i < 20 && guard_ok; ++i) {
        std::vector<uint8_t> seq;
        std::vector<uint32_t> ops;
        wasm::SynthContext loop_ctx{*pa, fn0, rng, numbers, &ops};
        loop_ctx.site_loop_depth = 1;
        // Loop bodies allow fresh writes and reject existing local writes.
        if (!wasm::detail::EmitVoidGcSet(loop_ctx, 2, &seq) ||
            std::ranges::find(ops, wasm::kOpLocalGet) != ops.end()) {
          guard_ok = false;
          err = "EmitVoidGcSet wrote to existing local inside loop";
          break;
        }
        ops.clear();
        seq.clear();
        if (!wasm::detail::EmitVoidGcArrayBulk(loop_ctx, 2, &seq) ||
            std::ranges::find(ops, wasm::kOpLocalGet) != ops.end()) {
          guard_ok = false;
          err = "EmitVoidGcArrayBulk wrote to existing array inside loop";
          break;
        }
        ops.clear();
        seq.clear();
        wasm::SynthContext outer_ctx{*pa, fn0, rng, numbers, &ops};
        if (wasm::detail::EmitVoidGcSet(outer_ctx, 2, &seq) &&
            std::ranges::find(ops, wasm::kOpLocalGet) != ops.end()) {
          saw_depth0_existing_set = true;
        }
        ops.clear();
        seq.clear();
        if (wasm::detail::EmitVoidGcArrayBulk(outer_ctx, 2, &seq) &&
            std::ranges::find(ops, wasm::kOpLocalGet) != ops.end()) {
          saw_depth0_existing_bulk = true;
        }
      }
    }
    checker->Check(
        "wasm gc: loop depth > 0 restricts GC writes to fresh objects only",
        guard_ok && saw_depth0_existing_set && saw_depth0_existing_bulk, err);
  }

  // 2. `EmitNullGuardedValue` and `EmitInnerArrayGet` handle concrete `(ref
  // $t)` single-result block types without matching `() -> (ref $t)`
  // signatures, and `EmitArrayLen` handles abstract `arrayref` locals with zero
  // array types.
  {
    std::vector<uint8_t> ref_mod = BuildWasmModuleHeader();
    // type 0: struct { i32 }, type 1: array (ref 0),
    // type 2: (param (ref null 1), i32) -> (ref 0)
    AppendWasmSection(&ref_mod, 1,
                      {0x03, 0x5f, 0x01, 0x7f, 0x00, 0x5e, 0x64, 0x00, 0x00,
                       0x60, 0x02, 0x63, 0x01, 0x7f, 0x01, 0x64, 0x00});
    AppendWasmSection(&ref_mod, 3, {0x01, 0x02});
    std::vector<uint8_t> code_payload = {0x01};
    AppendWasmCodeBody(&code_payload,
                       {0x00, 0x41, 0x00, 0xfb, 0x00, 0x00, 0x0b});
    AppendWasmSection(&ref_mod, 10, code_payload);
    std::shared_ptr<const wasm::ModuleAnalysis> ra =
        wasm::AnalyzeModule(ref_mod, &err);
    bool ok = ra != nullptr && ra->functions.size() == 1;
    if (ok) {
      ScopedTunableRestore restore;
      ok = restore.Set("wasm.synth.gc_existing_ref_chance", 1.0, &err) &&
           restore.Set("wasm.synth.trap_gc_null_chance", 0.0, &err) &&
           restore.Set("wasm.synth.trap_gc_oob_chance", 0.0, &err);
      std::vector<uint8_t> seq;
      std::vector<uint32_t> ops;
      Random rng(612);
      const wasm::FunctionAnalysis& fn = ra->functions[0];
      wasm::SynthContext ctx{*ra, fn, rng, numbers, &ops};
      const wasm::ValueType ref0 = wasm::ValueType::IndexedRef(0, false);
      ok = ok && wasm::detail::EmitInnerGcGet(ctx, ref0, 1, &seq) &&
           std::ranges::find(ops, wasm::kOpArrayGet) != ops.end();
      if (ok) {
        std::shared_ptr<const wasm::ModuleAnalysis> ta = ra;
        const uint32_t off = fn.instructions[0].offset;
        const uint32_t len =
            (fn.instructions[1].offset + fn.instructions[1].length) - off;
        const auto res =
            wasm::CheckAndApplyBodyEdit(ref_mod, &ta, fn.index, off, len, seq);
        ok = res.applied();
      }
    }

    // `EmitArrayLen` with zero concrete array types and one `arrayref` param.
    std::vector<uint8_t> abs_mod = BuildWasmModuleHeader();
    std::vector<uint8_t> arr_vt;
    wasm::EncodeValueType(
        wasm::ValueType::AbstractRef(wasm::ValueTypeKind::kArrayRef, true),
        &arr_vt);
    std::vector<uint8_t> type_sec = {0x01, 0x60, 0x01};
    type_sec.insert(type_sec.end(), arr_vt.begin(), arr_vt.end());
    type_sec.push_back(0x01);
    type_sec.push_back(0x7f);
    AppendWasmSection(&abs_mod, 1, type_sec);
    AppendWasmSection(&abs_mod, 3, {0x01, 0x00});
    std::vector<uint8_t> abs_code = {0x01};
    AppendWasmCodeBody(&abs_code, {0x00, 0x41, 0x00, 0x0b});
    AppendWasmSection(&abs_mod, 10, abs_code);
    std::shared_ptr<const wasm::ModuleAnalysis> aa =
        wasm::AnalyzeModule(abs_mod, &err);
    if (ok && aa != nullptr && aa->functions.size() == 1) {
      ScopedTunableRestore restore;
      ok = restore.Set("wasm.synth.gc_existing_ref_chance", 1.0, &err) &&
           restore.Set("wasm.synth.trap_gc_null_chance", 0.0, &err);
      std::vector<uint8_t> lseq;
      std::vector<uint32_t> lops;
      Random rng(613);
      const wasm::FunctionAnalysis& fn = aa->functions[0];
      wasm::SynthContext ctx{*aa, fn, rng, numbers, &lops};
      // `EmitInnerGcGet` for i32 picks array.len via existing `arrayref`.
      bool saw_len = false;
      for (int i = 0; i < 20 && !saw_len; ++i) {
        lseq.clear();
        lops.clear();
        if (wasm::detail::EmitInnerGcGet(ctx, wasm::ValueType::I32(), 1,
                                         &lseq) &&
            std::ranges::find(lops, wasm::kOpArrayLen) != lops.end()) {
          std::shared_ptr<const wasm::ModuleAnalysis> ta = aa;
          const auto res = wasm::CheckAndApplyBodyEdit(
              abs_mod, &ta, fn.index, fn.instructions[0].offset,
              fn.instructions[0].length, lseq);
          saw_len = res.applied();
        }
      }
      ok = saw_len;
    } else {
      ok = false;
    }

    checker->Check(
        "wasm gc: concrete (ref $t) array.get and arrayref-only array.len "
        "validate",
        ok, err);
  }
}

}  // namespace

void RunWasmGcChecks(Checker* checker) {
  std::string v8_err;
  if (!checker->Check("wasm gc: V8 initializes",
                      InitializeV8(FuzzConfig().v8_flags, &v8_err), v8_err)) {
    return;
  }
  CheckModuleTypeMetadata(checker);
  CheckDirectGcSynth(checker);
  CheckGcMutateSeeds(checker);
  CheckLoopControlProtectionAndSingleResultRef(checker);
}

}  // namespace redline
