// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/commands/selftest_wasm_invalid.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <vector>

#include "experimental/redline/base/log.h"
#include "experimental/redline/core/environment.h"
#include "experimental/redline/core/program.h"
#include "experimental/redline/core/random.h"
#include "experimental/redline/fast/ast.h"
#include "experimental/redline/fast/ast_visit.h"
#include "experimental/redline/fast/parser.h"
#include "experimental/redline/fast/printer.h"
#include "experimental/redline/mutators/mutator.h"
#include "experimental/redline/mutators/wasm_invalid.h"
#include "experimental/redline/wasm/invalid_edit.h"
#include "experimental/redline/wasm/typing.h"
#include "experimental/redline/wasm/v8_random_module.h"

namespace redline {

namespace {

bool IsCustomSectionOnlyFault(wasm::InvalidWasmFault fault) {
  switch (fault) {
    case wasm::InvalidWasmFault::kBranchHintDecreasingFunc:
    case wasm::InvalidWasmFault::kBranchHintDecreasingOffset:
    case wasm::InvalidWasmFault::kBranchHintBadDataSize:
    case wasm::InvalidWasmFault::kBranchHintBadDirection:
    case wasm::InvalidWasmFault::kBranchHintTrailingBytes:
    case wasm::InvalidWasmFault::kNameInvalidSubsectionId:
    case wasm::InvalidWasmFault::kNameTruncatedPayload:
    case wasm::InvalidWasmFault::kNameInvalidUtf8:
    case wasm::InvalidWasmFault::kNameDecreasingFuncIndex:
    case wasm::InvalidWasmFault::kUnknownCustomTruncatedName:
      return true;
    default:
      return false;
  }
}

void CheckAllInvalidFaults(Checker* checker) {
  const std::vector<uint8_t> header_only = {0x00, 0x61, 0x73, 0x6d,
                                            0x01, 0x00, 0x00, 0x00};
  const std::vector<uint8_t> seed_data = {42, 7, 13, 99, 5, 11, 23, 31};
  wasm::V8GenRequest v8_req;
  v8_req.options = wasm::V8GenOptions::kWasmGc;
  v8_req.data = seed_data;
  wasm::V8GenModule v8_mod;
  const bool have_v8_seed = wasm::GenerateV8WasmModule(v8_req, &v8_mod);
  const std::vector<uint8_t>& v8_bytes = v8_mod.bytes;
  std::shared_ptr<const wasm::ModuleAnalysis> v8_analysis =
      have_v8_seed ? wasm::AnalyzeModule(v8_bytes) : nullptr;

  size_t built = 0;
  size_t non_custom_rejected = 0;
  size_t non_custom_total = 0;
  bool ok = have_v8_seed && v8_analysis != nullptr;
  std::string detail;

  for (const wasm::InvalidWasmSpec& spec : wasm::AllInvalidWasmFaults()) {
    for (int pass = 0; pass < 2 && ok; ++pass) {
      std::span<const uint8_t> src = pass == 0
                                         ? std::span<const uint8_t>(header_only)
                                         : std::span<const uint8_t>(v8_bytes);
      const wasm::ModuleAnalysis* src_analysis =
          pass == 0 ? nullptr : v8_analysis.get();
      Random rng(9001u + built * 131u + static_cast<uint64_t>(pass));
      std::vector<uint8_t> out;
      std::string err;
      if (!wasm::BuildInvalidWasmModule(src, src_analysis, spec.fault, rng,
                                        16384, &out, &err)) {
        ok = false;
        detail = StringPrintf("fault %s pass %d failed: %s", spec.name, pass,
                              err.c_str());
        break;
      }
      if (out.size() > 16384) {
        ok = false;
        detail = StringPrintf("fault %s exceeded max bytes", spec.name);
        break;
      }
      const std::vector<uint8_t>& src_vec = pass == 0 ? header_only : v8_bytes;
      if (out == src_vec) {
        ok = false;
        detail = StringPrintf("fault %s made no byte change", spec.name);
        break;
      }
      ++built;
      if (!IsCustomSectionOnlyFault(spec.fault)) {
        ++non_custom_total;
        std::string v_err;
        if (wasm::AnalyzeModule(out, &v_err) == nullptr && !v_err.empty()) {
          ++non_custom_rejected;
        } else {
          ok = false;
          detail = StringPrintf("fault %s pass %d unexpectedly validated",
                                spec.name, pass);
          break;
        }
      }
    }
  }
  checker->Check(
      "WasmInvalid: all named fault builders produce bounded invalid modules",
      ok && non_custom_rejected == non_custom_total && built > 0,
      ok ? StringPrintf("built=%zu rejected=%zu/%zu", built,
                        non_custom_rejected, non_custom_total)
         : detail);
}

void CheckFaultEdgeCases(Checker* checker) {
  // 1. `kUnflaggedFp16Opcode` must fail type validation even when the seed's
  //    only defined function returns `v128`.
  const std::vector<uint8_t> v128_only_mod = {
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
      // type 0: () -> (v128)
      0x01, 0x05, 0x01, 0x60, 0x00, 0x01, 0x7b,
      // func 0 -> type 0
      0x03, 0x02, 0x01, 0x00,
      // export "f" -> func 0
      0x07, 0x05, 0x01, 0x01, 'f', 0x00, 0x00,
      // code 0: v128.const 0, end
      0x0a, 0x16, 0x01, 0x14, 0x00, 0xfd, 0x0c, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0b};
  std::string err;
  auto v128_an = wasm::AnalyzeModule(v128_only_mod, &err);
  bool fp16_ok = v128_an != nullptr;
  std::string fp16_detail;
  for (uint64_t seed = 1; seed <= 8 && fp16_ok; ++seed) {
    Random rng(seed);
    std::vector<uint8_t> fp16_out;
    if (!wasm::BuildInvalidWasmModule(
            v128_only_mod, v128_an.get(),
            wasm::InvalidWasmFault::kUnflaggedFp16Opcode, rng, 16384, &fp16_out,
            &err)) {
      fp16_ok = false;
      fp16_detail = "build failed: " + err;
      break;
    }
    std::string v_err;
    if (wasm::AnalyzeModule(fp16_out, &v_err) != nullptr || v_err.empty()) {
      fp16_ok = false;
      fp16_detail =
          "v128-returning module validated after kUnflaggedFp16Opcode";
      break;
    }
  }
  checker->Check(
      "WasmInvalid: kUnflaggedFp16Opcode rejects v128-returning seed", fp16_ok,
      fp16_detail);

  // 2. `kTruncatedSection` must remain invalid even with a 3-byte trailing
  //    custom section.
  const std::vector<uint8_t> small_tail_mod = {
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
      // type 0: () -> ()
      0x01, 0x04, 0x01, 0x60, 0x00, 0x00,
      // func 0 -> type 0
      0x03, 0x02, 0x01, 0x00,
      // code 0: end
      0x0a, 0x04, 0x01, 0x02, 0x00, 0x0b,
      // custom section with empty name (3 bytes total)
      0x00, 0x01, 0x00};
  bool trunc_ok = wasm::AnalyzeModule(small_tail_mod, &err) != nullptr;
  std::string trunc_detail;
  for (uint64_t seed = 1; seed <= 20 && trunc_ok; ++seed) {
    Random rng(seed);
    std::vector<uint8_t> trunc_out;
    if (!wasm::BuildInvalidWasmModule(small_tail_mod, nullptr,
                                      wasm::InvalidWasmFault::kTruncatedSection,
                                      rng, 16384, &trunc_out, &err)) {
      trunc_ok = false;
      trunc_detail = "build failed: " + err;
      break;
    }
    std::string v_err;
    if (wasm::AnalyzeModule(trunc_out, &v_err) != nullptr || v_err.empty()) {
      trunc_ok = false;
      trunc_detail = StringPrintf("seed %llu dropped entire trailing section",
                                  static_cast<unsigned long long>(seed));
      break;
    }
  }
  checker->Check(
      "WasmInvalid: kTruncatedSection does not drop small custom section",
      trunc_ok, trunc_detail);

  // 3. `kNameInvalidUtf8` and `kNameDecreasingFuncIndex` must reference
  //    function index 0 on `force_throw_minimal` modules even when the seed has
  //    imported functions (`analysis->functions[0].index > 0`).
  const std::vector<uint8_t> imported_seed = {
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00,
      // type 0: () -> ()
      0x01, 0x04, 0x01, 0x60, 0x00, 0x00,
      // import "m" "g" (func 0) -> defined func index starts at 1
      0x02, 0x07, 0x01, 0x01, 'm', 0x01, 'g', 0x00, 0x00,
      // func 1, 2 -> type 0
      0x03, 0x03, 0x02, 0x00, 0x00,
      // code 1, 2: end
      0x0a, 0x07, 0x02, 0x02, 0x00, 0x0b, 0x02, 0x00, 0x0b};
  auto imp_an = wasm::AnalyzeModule(imported_seed, &err);
  bool name_ok = imp_an != nullptr && !imp_an->functions.empty() &&
                 imp_an->functions[0].index == 1;
  auto has_name_func0_first = [](std::span<const uint8_t> mod,
                                 uint32_t expected) {
    // Trailing name custom section ends with payload containing
    // `\x04name\x01...`.
    const std::array<uint8_t, 6> marker = {0x04, 'n', 'a', 'm', 'e', 0x01};
    auto it = std::search(mod.begin(), mod.end(), marker.begin(), marker.end());
    if (it == mod.end()) {
      return false;
    }
    // Skip marker + subsection byte length + entry count -> first func index.
    const size_t offset =
        static_cast<size_t>(it - mod.begin()) + marker.size() + 2;
    return offset < mod.size() && mod[offset] == expected;
  };
  if (name_ok) {
    Random rng_utf8(31);
    Random rng_dec(32);
    std::vector<uint8_t> utf8_out;
    std::vector<uint8_t> dec_out;
    name_ok =
        wasm::BuildInvalidWasmModule(imported_seed, imp_an.get(),
                                     wasm::InvalidWasmFault::kNameInvalidUtf8,
                                     rng_utf8, 16384, &utf8_out, &err) &&
        wasm::BuildInvalidWasmModule(
            imported_seed, imp_an.get(),
            wasm::InvalidWasmFault::kNameDecreasingFuncIndex, rng_dec, 16384,
            &dec_out, &err) &&
        has_name_func0_first(utf8_out, 0) && has_name_func0_first(dec_out, 1);
  }
  checker->Check(
      "WasmInvalid: name faults use minimal fn0=0 despite seed imports",
      name_ok);
}

void CheckWasmInvalidMutator(Checker* checker) {
  Environment env = Environment::Default();
  WasmInvalidMutator mutator;

  fast::ParseError perr;
  std::unique_ptr<fast::Tree> no_wasm = fast::Parser::ParseScript(
      "let x = 1 + 2;\n", fast::ParseOptions{}, &perr);
  bool noop_ok = no_wasm != nullptr;
  if (noop_ok) {
    Random rng(17);
    Builder b(no_wasm.get(), &rng, &env);
    MutationContext ctx;
    noop_ok = !mutator.Mutate(b, ctx);
  }
  checker->Check("WasmInvalid: skips programs without WasmBytesLiteral",
                 noop_ok);

  const std::vector<uint8_t> mod_bytes = {
      0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, 0x01, 0x04, 0x01,
      0x60, 0x00, 0x00, 0x03, 0x02, 0x01, 0x00, 0x07, 0x05, 0x01, 0x01,
      'f',  0x00, 0x00, 0x0a, 0x04, 0x01, 0x02, 0x00, 0x0b};
  const std::string seed_src =
      "const b0 = new Uint8Array([0, 97, 115, 109, 1, 0, 0, 0, 1, 4, 1, 96, 0, "
      "0, 3, 2, 1, 0, 7, 5, 1, 1, 102, 0, 0, 10, 4, 1, 2, 0, 11]);\n"
      "const m0 = new WebAssembly.Module(b0);\n";
  std::string parse_err;
  std::shared_ptr<Program> seed =
      Program::Parse(seed_src, Lineage{}, &parse_err);
  bool mut_ok = seed != nullptr;

  int mutated = 0;
  std::string detail;
  std::set<wasm::InvalidWasmCategory> seen_cats;
  for (int i = 0; i < 60 && mut_ok; ++i) {
    Random rng(5000u + static_cast<uint64_t>(i));
    std::unique_ptr<fast::Tree> copy = seed->CopyTree();
    Builder b(copy.get(), &rng, &env);
    MutationContext ctx;
    if (!mutator.Mutate(b, ctx)) {
      continue;
    }
    if (ctx.detail.empty()) {
      mut_ok = false;
      detail = StringPrintf("seed %d left MutationContext::detail empty", i);
      break;
    }
    ++mutated;
    const std::string printed = fast::Print(copy->root());
    fast::ParseError reparse_err;
    std::unique_ptr<fast::Tree> reparsed =
        fast::Parser::ParseScript(printed, fast::ParseOptions{}, &reparse_err);
    if (reparsed == nullptr) {
      mut_ok = false;
      detail = StringPrintf("seed %d unparseable: %s", i,
                            reparse_err.message.c_str());
      break;
    }
    const std::vector<fast::WasmBytesLiteral*> lits =
        fast::CollectWasmBytesLiterals(reparsed->root());
    // TruncatedHeader emits fewer than 8 bytes, so reparsing treats the new
    // Uint8Array literal as a plain ArrayExpression while keeping `lits[0]`.
    if (lits.empty() || lits[0]->bytes != mod_bytes ||
        (lits.size() >= 2 && lits[1]->bytes.size() > 16384) ||
        printed.find("WebAssembly.validate") == std::string::npos) {
      mut_ok = false;
      detail = StringPrintf("seed %d unexpected WasmBytesLiteral count=%zu", i,
                            lits.size());
      break;
    }
  }
  for (int i = 0; i < 60; ++i) {
    Random rng(7000u + static_cast<uint64_t>(i));
    std::vector<uint8_t> out;
    wasm::InvalidWasmFault fault{};
    if (wasm::MutateIntoInvalidWasmModule(mod_bytes, nullptr, rng, 16384, &out,
                                          &fault)) {
      for (const wasm::InvalidWasmSpec& spec : wasm::AllInvalidWasmFaults()) {
        if (spec.fault == fault) {
          seen_cats.insert(spec.category);
          break;
        }
      }
    }
  }
  // Inserting after a `return` anchor must place the try block before `return`.
  std::string ret_err;
  const std::string ret_src =
      "function wrap() {\n"
      "  return new Uint8Array([0, 97, 115, 109, 1, 0, 0, 0, 1, 4, 1, 96, 0, "
      "0, 3, 2, 1, 0, 7, 5, 1, 1, 102, 0, 0, 10, 4, 1, 2, 0, 11]);\n"
      "}\n"
      "wrap();\n";
  std::shared_ptr<Program> ret_seed =
      Program::Parse(ret_src, Lineage{}, &ret_err);
  bool ret_ok = ret_seed != nullptr;
  if (ret_ok) {
    Random rng(8888);
    std::unique_ptr<fast::Tree> copy = ret_seed->CopyTree();
    Builder b(copy.get(), &rng, &env);
    MutationContext ctx;
    ret_ok = mutator.Mutate(b, ctx) && !ctx.detail.empty();
    if (ret_ok) {
      const std::string printed = fast::Print(copy->root());
      const size_t try_pos = printed.find("try {");
      const size_t ret_pos = printed.find("return new Uint8Array");
      ret_ok = try_pos != std::string::npos && ret_pos != std::string::npos &&
               try_pos < ret_pos;
    }
  }
  checker->Check(
      "WasmInvalid: mutates inside guarded try preserving parent and all 7 "
      "categories",
      mut_ok && ret_ok && mutated >= 50 && seen_cats.size() == 7,
      mut_ok ? StringPrintf("mutated=%d/60 cats=%zu/7 ret=%d", mutated,
                            seen_cats.size(), ret_ok ? 1 : 0)
             : detail);
}

}  // namespace

void RunWasmInvalidChecks(Checker* checker) {
  CheckAllInvalidFaults(checker);
  CheckFaultEdgeCases(checker);
  CheckWasmInvalidMutator(checker);
}

}  // namespace redline
