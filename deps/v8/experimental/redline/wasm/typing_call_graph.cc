// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <algorithm>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

#include "experimental/redline/wasm/typing.h"
#include "experimental/redline/wasm/typing_v8_internal.h"
#include "src/base/vector.h"
#include "src/wasm/canonical-types.h"
#include "src/wasm/decoder.h"
#include "src/wasm/function-body-decoder-impl.h"
#include "src/wasm/value-type.h"
#include "src/wasm/wasm-constants.h"
#include "src/wasm/wasm-module.h"
#include "src/wasm/wasm-opcodes-inl.h"
#include "src/wasm/wasm-opcodes.h"

namespace redline {
namespace wasm {

namespace {

namespace iw = v8::internal::wasm;

bool CanHoldExternalFuncRef(ValueType t) {
  if (!t.IsRef()) {
    return false;
  }
  switch (t.kind) {
    case ValueTypeKind::kI31Ref:
    case ValueTypeKind::kNoneRef:
    case ValueTypeKind::kNoFuncRef:
    case ValueTypeKind::kNoExternRef:
    case ValueTypeKind::kNoExnRef:
    case ValueTypeKind::kNoContRef:
    case ValueTypeKind::kNoWaitqueueRef:
      return false;
    default:
      return true;
  }
}

void PropagateReachBackward(uint32_t nf,
                            const std::vector<std::vector<uint32_t>>& rev_adj,
                            std::vector<uint8_t>* reaches) {
  std::vector<uint32_t> stack;
  for (uint32_t u = 0; u < nf; ++u) {
    if ((*reaches)[u] != 0) {
      stack.push_back(u);
    }
  }
  while (!stack.empty()) {
    const uint32_t v = stack.back();
    stack.pop_back();
    for (uint32_t u : rev_adj[v]) {
      if ((*reaches)[u] == 0) {
        (*reaches)[u] = 1;
        stack.push_back(u);
      }
    }
  }
}

// Populates export/mutability flags on tables and globals, detects external
// funcref sources, and builds the static call graph for `result`.
}  // namespace

namespace detail {

BuiltinImportKind ClassifyBuiltinImport(const iw::WasmModule& v8_module,
                                        std::string_view module_name,
                                        std::string_view field_name,
                                        uint32_t func_index) {
  if (func_index >= v8_module.functions.size()) {
    return BuiltinImportKind::kNone;
  }
  const iw::ModuleTypeIndex sig_idx = v8_module.functions[func_index].sig_index;
  if (!v8_module.has_signature(sig_idx)) {
    return BuiltinImportKind::kNone;
  }
  constexpr std::string_view kWasmPrefix = "wasm:";
  if (!module_name.starts_with(kWasmPrefix)) {
    return BuiltinImportKind::kNone;
  }
  const std::string_view collection = module_name.substr(kWasmPrefix.size());
  const iw::CanonicalTypeIndex sig = v8_module.canonical_sig_id(sig_idx);

  struct BuiltinSpec {
    std::string_view field;
    iw::CanonicalTypeIndex sig;
    iw::CanonicalTypeIndex shared_sig;
    BuiltinImportKind kind;
  };
  using TC = iw::TypeCanonicalizer;

  static constexpr BuiltinSpec kJsStringSpecs[] = {
      {"cast", TC::kPredefinedSigIndex_e_r, TC::kPredefinedSigIndex_t_s,
       BuiltinImportKind::kStringCast},
      {"test", TC::kPredefinedSigIndex_i_r, TC::kPredefinedSigIndex_i_s,
       BuiltinImportKind::kStringTest},
      {"fromCharCode", TC::kPredefinedSigIndex_e_i, TC::kPredefinedSigIndex_t_i,
       BuiltinImportKind::kStringFromCharCode},
      {"fromCodePoint", TC::kPredefinedSigIndex_e_i,
       TC::kPredefinedSigIndex_t_i, BuiltinImportKind::kStringFromCodePoint},
      {"charCodeAt", TC::kPredefinedSigIndex_i_ri, TC::kPredefinedSigIndex_i_si,
       BuiltinImportKind::kStringCharCodeAt},
      {"codePointAt", TC::kPredefinedSigIndex_i_ri,
       TC::kPredefinedSigIndex_i_si, BuiltinImportKind::kStringCodePointAt},
      {"length", TC::kPredefinedSigIndex_i_r, TC::kPredefinedSigIndex_i_s,
       BuiltinImportKind::kStringLength},
      {"concat", TC::kPredefinedSigIndex_e_rr, TC::kPredefinedSigIndex_t_ss,
       BuiltinImportKind::kStringConcat},
      {"substring", TC::kPredefinedSigIndex_e_rii,
       TC::kPredefinedSigIndex_t_sii, BuiltinImportKind::kStringSubstring},
      {"equals", TC::kPredefinedSigIndex_i_rr, TC::kPredefinedSigIndex_i_ss,
       BuiltinImportKind::kStringEquals},
      {"compare", TC::kPredefinedSigIndex_i_rr, TC::kPredefinedSigIndex_i_ss,
       BuiltinImportKind::kStringCompare},
      {"fromCharCodeArray", TC::kPredefinedSigIndex_e_a16ii,
       TC::kPredefinedSigIndex_t_as16ii,
       BuiltinImportKind::kStringFromCharCodeArray},
      {"intoCharCodeArray", TC::kPredefinedSigIndex_i_ra16i,
       TC::kPredefinedSigIndex_i_sas16i,
       BuiltinImportKind::kStringIntoCharCodeArray},
  };
  static constexpr BuiltinSpec kTextEncoderSpecs[] = {
      {"measureStringAsUTF8", TC::kPredefinedSigIndex_i_r,
       TC::kPredefinedSigIndex_i_s,
       BuiltinImportKind::kTextMeasureStringAsUtf8},
      {"encodeStringIntoUTF8Array", TC::kPredefinedSigIndex_i_ra8i,
       TC::kPredefinedSigIndex_i_sas8i,
       BuiltinImportKind::kTextEncodeStringIntoUtf8Array},
      {"encodeStringToUTF8Array", TC::kPredefinedSigIndex_n8_r,
       TC::kPredefinedSigIndex_ns8_s,
       BuiltinImportKind::kTextEncodeStringToUtf8Array},
  };
  static constexpr BuiltinSpec kTextDecoderSpecs[] = {
      {"decodeStringFromUTF8Array", TC::kPredefinedSigIndex_e_a8ii,
       TC::kPredefinedSigIndex_t_as8ii,
       BuiltinImportKind::kTextDecodeStringFromUtf8Array},
  };

  auto match_specs = [&](std::span<const BuiltinSpec> specs) {
    for (const BuiltinSpec& spec : specs) {
      if (field_name == spec.field &&
          (sig == spec.sig || sig == spec.shared_sig)) {
        return spec.kind;
      }
    }
    return BuiltinImportKind::kNone;
  };

  if (collection == "js-string") {
    return match_specs(kJsStringSpecs);
  }
  if (collection == "text-encoder") {
    return match_specs(kTextEncoderSpecs);
  }
  if (collection == "text-decoder") {
    return match_specs(kTextDecoderSpecs);
  }
  if (collection == "js-prototypes" && field_name == "configureAll" &&
      sig == TC::kPredefinedSigIndex_configureAll) {
    return BuiltinImportKind::kJsPrototypesConfigureAll;
  }
  return BuiltinImportKind::kNone;
}

void AnalyzeCallGraphAndTableWrites(v8::base::Vector<const uint8_t> wire_bytes,
                                    const iw::WasmModule& v8_module,
                                    ModuleAnalysis* result) {
  if (result->num_imported_functions > 0) {
    result->has_external_funcref_source = true;
  }
  for (const iw::WasmImport& imp : v8_module.import_table) {
    if (imp.kind == iw::kExternalTag) {
      result->has_external_funcref_source = true;
    }
  }
  for (const TableInfo& tab : result->tables) {
    if (tab.is_imported) {
      result->has_external_funcref_source = true;
    }
  }
  for (const GlobalInfo& g : result->globals) {
    if (g.is_imported) {
      result->has_external_funcref_source = true;
    }
  }
  for (const iw::WasmExport& exp : v8_module.export_table) {
    if (exp.kind == iw::kExternalTable && exp.index < result->tables.size()) {
      result->tables[exp.index].is_exported = true;
      result->has_external_funcref_source = true;
    } else if (exp.kind == iw::kExternalGlobal &&
               exp.index < result->globals.size()) {
      result->globals[exp.index].is_exported = true;
      result->has_external_funcref_source = true;
    } else if (exp.kind == iw::kExternalTag) {
      result->has_external_funcref_source = true;
    } else if ((exp.kind == iw::kExternalFunction ||
                exp.kind == iw::kExternalExactFunction) &&
               exp.index < result->num_functions) {
      const FunctionSigInfo& sig = result->FunctionSig(exp.index);
      for (const ValueType& p : sig.params) {
        if (CanHoldExternalFuncRef(p)) {
          result->has_external_funcref_source = true;
        }
      }
      for (const ValueType& r : sig.results) {
        if (CanHoldExternalFuncRef(r)) {
          result->has_external_funcref_source = true;
        }
      }
    }
  }

  const uint32_t nf = result->num_functions;
  result->func_reaches_all.assign(nf, 0);
  result->func_reaches_untrusted.assign(nf, 0);
  for (uint32_t u = 0; u < result->num_imported_functions && u < nf; ++u) {
    result->func_reaches_all[u] = 1;
    if (!result->IsPureCompileTimeBuiltin(u)) {
      result->func_reaches_untrusted[u] = 1;
    }
  }

  std::vector<std::vector<uint32_t>> adj(nf);
  std::vector<std::vector<uint32_t>> rev_adj(nf);
  std::vector<uint32_t> seen_callee_from(nf, UINT32_MAX);

  for (const FunctionAnalysis& fn : result->functions) {
    const uint32_t u = fn.index;
    if (u >= nf) {
      continue;
    }
    for (const InstructionRecord& inst : fn.instructions) {
      const auto op = static_cast<iw::WasmOpcode>(inst.opcode);
      const uint8_t* const pc = wire_bytes.begin() + inst.offset;
      const uint8_t* const end = pc + inst.length;
      switch (op) {
        case iw::kExprCallFunction:
        case iw::kExprReturnCall:
        case iw::kExprRefFunc: {
          uint32_t callee = 0;
          if (detail::DecodeSingleU32Imm(wire_bytes, inst, &callee) &&
              callee < nf && seen_callee_from[callee] != u) {
            seen_callee_from[callee] = u;
            adj[u].push_back(callee);
            rev_adj[callee].push_back(u);
          }
          break;
        }
        case iw::kExprCallRef:
        case iw::kExprReturnCallRef:
        case iw::kExprCallIndirect:
        case iw::kExprReturnCallIndirect:
        case iw::kExprResume:
        case iw::kExprResumeThrow:
        case iw::kExprResumeThrowRef:
        case iw::kExprSwitch:
          result->func_reaches_all[u] = 1;
          result->func_reaches_untrusted[u] = 1;
          break;
        case iw::kExprTableSet:
        case iw::kExprTableFill:
        case iw::kExprTableGrow: {
          uint32_t ti = 0;
          if (detail::DecodeSingleU32Imm(wire_bytes, inst, &ti) &&
              ti < result->tables.size()) {
            result->tables[ti].is_mutated_by_code = true;
          }
          break;
        }
        case iw::kExprTableCopy: {
          const uint32_t op_len = detail::OpcodePrefixLen(pc, end);
          if (op_len < inst.length) {
            iw::Decoder dec(pc, end);
            iw::TableCopyImmediate imm(&dec, pc + op_len,
                                       iw::Decoder::NoValidationTag{});
            if (imm.table_dst.index < result->tables.size()) {
              result->tables[imm.table_dst.index].is_mutated_by_code = true;
            }
          }
          break;
        }
        case iw::kExprTableInit: {
          const uint32_t op_len = detail::OpcodePrefixLen(pc, end);
          if (op_len < inst.length) {
            iw::Decoder dec(pc, end);
            iw::TableInitImmediate imm(&dec, pc + op_len,
                                       iw::Decoder::NoValidationTag{});
            if (imm.table.index < result->tables.size()) {
              result->tables[imm.table.index].is_mutated_by_code = true;
            }
          }
          break;
        }
        default:
          break;
      }
    }
  }

  PropagateReachBackward(nf, rev_adj, &result->func_reaches_all);
  PropagateReachBackward(nf, rev_adj, &result->func_reaches_untrusted);

  // Store the adjacency lists in compact CSR layout.
  result->call_graph_offsets.resize(static_cast<size_t>(nf) + 1, 0);
  uint32_t total_edges = 0;
  for (uint32_t u = 0; u < nf; ++u) {
    result->call_graph_offsets[u] = total_edges;
    total_edges += static_cast<uint32_t>(adj[u].size());
  }
  result->call_graph_offsets[nf] = total_edges;
  result->call_graph_edges.reserve(total_edges);
  for (uint32_t u = 0; u < nf; ++u) {
    result->call_graph_edges.insert(result->call_graph_edges.end(),
                                    adj[u].begin(), adj[u].end());
  }
}
}  // namespace detail

bool ModuleAnalysis::CanFunctionReach(uint32_t from_func, uint32_t to_func,
                                      bool allow_pure_builtins) const {
  if (from_func == to_func || from_func >= num_functions) {
    return true;
  }
  const std::vector<uint8_t>& reaches =
      allow_pure_builtins ? func_reaches_untrusted : func_reaches_all;
  if (from_func >= reaches.size() || reaches[from_func] != 0 ||
      call_graph_offsets.size() <= num_functions) {
    return true;
  }
  // A function with `reaches == 0` calls no disallowed external target and
  // cannot reach a newly appended function index.
  if (to_func >= num_functions) {
    return false;
  }
  std::vector<uint8_t> visited(num_functions, 0);
  std::vector<uint32_t> stack = {from_func};
  visited[from_func] = 1;
  while (!stack.empty()) {
    const uint32_t u = stack.back();
    stack.pop_back();
    const uint32_t begin = call_graph_offsets[u];
    const uint32_t end = call_graph_offsets[u + 1];
    for (uint32_t e = begin; e < end; ++e) {
      const uint32_t v = call_graph_edges[e];
      if (v == to_func) {
        return true;
      }
      if (v < num_functions && visited[v] == 0) {
        visited[v] = 1;
        stack.push_back(v);
      }
    }
  }
  return false;
}

std::string_view ModuleAnalysis::StringConstantsModule() const {
  // V8 checks that every import from `importedStringConstants` is an
  // immutable non-shared `externref` global (and skips `wasm:*` namespaces).
  for (size_t i = 0; i < imports.size(); ++i) {
    const std::string& mod = imports[i].module_name;
    if (mod.empty() || mod == "wasm:js-string" || mod == "wasm:text-decoder" ||
        mod == "wasm:text-encoder" || mod == "wasm:js-prototypes") {
      continue;
    }
    bool seen = false;
    for (size_t prev = 0; prev < i; ++prev) {
      if (imports[prev].module_name == mod) {
        seen = true;
        break;
      }
    }
    if (seen) {
      continue;
    }
    bool all_str_const = true;
    for (const ImportInfo& other : imports) {
      if (other.module_name != mod) {
        continue;
      }
      if (other.kind != ImportExportKind::kGlobal ||
          other.index >= globals.size()) {
        all_str_const = false;
        break;
      }
      const GlobalInfo& g = globals[other.index];
      if (g.mut || g.type.kind != ValueTypeKind::kExternRef || g.type.shared) {
        all_str_const = false;
        break;
      }
    }
    if (all_str_const) {
      return mod;
    }
  }
  return {};
}

}  // namespace wasm
}  // namespace redline
