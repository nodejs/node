// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/commands/selftest_wasm_helpers.h"

#include "experimental/redline/core/program.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/fast/ast.h"
#include "experimental/redline/fast/ast_visit.h"
#include "experimental/redline/fast/parser.h"
#include "experimental/redline/fast/tree.h"
#include "experimental/redline/wasm/module_edit.h"
#include "experimental/redline/wasm/opcodes.h"
#include "experimental/redline/wasm/wire_builder.h"
#include "experimental/redline/wasm/wire_edit.h"

namespace redline {

ScopedTunableRestore::~ScopedTunableRestore() {
  std::string err;
  TunableRegistry& reg = TunableRegistry::Instance();
  for (auto it = saved_.rbegin(); it != saved_.rend(); ++it) {
    reg.Set(it->first, it->second, &err);
  }
}

bool ScopedTunableRestore::Set(std::string_view name, double value,
                               std::string* error) {
  TunableRegistry& reg = TunableRegistry::Instance();
  const Tunable* t = reg.Find(name);
  if (t == nullptr) {
    if (error != nullptr) {
      *error = std::string("unknown tunable: ") + std::string(name);
    }
    return false;
  }
  saved_.emplace_back(std::string(name), (*t)());
  return reg.Set(name, value, error);
}

std::vector<uint8_t> BuildWasmModuleHeader() {
  return std::vector<uint8_t>(wasm::kWasmModuleHeaderBytes.begin(),
                              wasm::kWasmModuleHeaderBytes.end());
}

void AppendWasmSection(std::vector<uint8_t>* out, uint8_t id,
                       std::span<const uint8_t> payload) {
  wasm::AppendSection(id, payload, out);
}

void AppendWasmCodeBody(std::vector<uint8_t>* code_payload,
                        std::span<const uint8_t> raw_body) {
  wasm::EncodeU32Leb(static_cast<uint32_t>(raw_body.size()), code_payload);
  wasm::AppendBytes(raw_body, code_payload);
}

std::vector<uint8_t> BuildSingleFuncWasmModule(
    std::span<const uint8_t> func_type, std::span<const uint8_t> raw_body) {
  std::vector<uint8_t> mod = BuildWasmModuleHeader();
  std::vector<uint8_t> type_sec = {0x01};
  wasm::AppendBytes(func_type, &type_sec);
  AppendWasmSection(&mod, wasm::kSectionType, type_sec);
  AppendWasmSection(&mod, wasm::kSectionFunction, {0x01, 0x00});
  std::vector<uint8_t> code_sec = {0x01};
  AppendWasmCodeBody(&code_sec, raw_body);
  AppendWasmSection(&mod, wasm::kSectionCode, code_sec);
  return mod;
}

std::vector<uint8_t> BuildDamagedWasmModule() {
  std::vector<uint8_t> mod = BuildWasmModuleHeader();
  mod.push_back(0xff);
  mod.push_back(0xff);
  return mod;
}

std::vector<uint8_t> BuildUnreachableGapI32Module() {
  // Single `() -> i32` body: `block (result i32) i32.const 1 br 0` followed
  // by unreachable gap `i32.const 7 nop end`, then `i32.const 2 i32.add end`.
  return BuildSingleFuncWasmModule(
      {0x60, 0x00, 0x01, 0x7f}, {0x00, 0x02, 0x7f, 0x41, 0x01, 0x0c, 0x00, 0x41,
                                 0x07, 0x01, 0x0b, 0x41, 0x02, 0x6a, 0x0b});
}

std::vector<uint8_t> BuildNestedLoopI32Module() {
  // Single `() -> i32` body with outer and inner loops (`loop_depth` 0..2).
  return BuildSingleFuncWasmModule(
      {0x60, 0x00, 0x01, 0x7f},
      {0x00, 0x41, 0x01, 0x03, 0x40, 0x41, 0x02, 0x1a, 0x03, 0x40, 0x41, 0x03,
       0x1a, 0x0b, 0x0b, 0x41, 0x04, 0x6a, 0x0b});
}

void AppendCommaSeparatedBytes(std::span<const uint8_t> bytes,
                               std::string_view separator, std::string* out) {
  for (size_t i = 0; i < bytes.size(); ++i) {
    if (i > 0) {
      out->append(separator);
    }
    *out += std::to_string(bytes[i]);
  }
}

std::string FormatWasmBytesProgram(std::span<const uint8_t> bytes,
                                   std::string_view var_name,
                                   std::string_view separator) {
  std::string source = "const ";
  source.append(var_name);
  source += " = new Uint8Array([";
  AppendCommaSeparatedBytes(bytes, separator, &source);
  source += "]);\n";
  return source;
}

std::shared_ptr<Program> ParseSelftestProgram(std::string_view source,
                                              std::string* err) {
  Lineage lineage;
  lineage.origin = "selftest";
  return Program::Parse(source, lineage, err);
}

std::shared_ptr<Program> WrapWasmBytesProgram(std::span<const uint8_t> bytes) {
  std::string err;
  return ParseSelftestProgram(FormatWasmBytesProgram(bytes), &err);
}

const fast::WasmBytesLiteral* FindFirstWasmLiteral(fast::Tree* tree) {
  if (tree == nullptr) {
    return nullptr;
  }
  const std::vector<fast::WasmBytesLiteral*> lits =
      fast::CollectWasmBytesLiterals(tree->root());
  return lits.empty() ? nullptr : lits[0];
}

size_t CountWasmLiterals(fast::Tree* tree) {
  if (tree == nullptr) {
    return 0;
  }
  return fast::CollectWasmBytesLiterals(tree->root()).size();
}

std::vector<std::vector<uint8_t>> ExtractWasmModules(fast::Node* root) {
  std::vector<std::vector<uint8_t>> out;
  for (const fast::WasmBytesLiteral* lit :
       fast::CollectWasmBytesLiterals(root)) {
    out.push_back(lit->bytes);
  }
  return out;
}

std::vector<std::vector<uint8_t>> ExtractWasmModules(
    const std::string& source) {
  fast::ParseOptions opts;
  opts.allow_natives_syntax = true;
  fast::ParseError err;
  std::unique_ptr<fast::Tree> tree =
      fast::Parser::ParseScript(source, opts, &err);
  if (tree == nullptr) {
    return {};
  }
  return ExtractWasmModules(tree->root());
}

std::string FormatMissingOpcodes(std::span<const uint32_t> required,
                                 const std::unordered_set<uint32_t>& seen) {
  std::string missing;
  for (uint32_t op : required) {
    if (seen.count(op) == 0) {
      if (!missing.empty()) {
        missing += ", ";
      }
      missing += wasm::OpcodeName(op);
    }
  }
  return missing;
}

}  // namespace redline
