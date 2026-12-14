// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Typed single-fault WebAssembly module edits for decoder and validator paths.
// This header uses only standard and Redline types.

#ifndef V8_EXPERIMENTAL_REDLINE_WASM_INVALID_EDIT_H_
#define V8_EXPERIMENTAL_REDLINE_WASM_INVALID_EDIT_H_

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "experimental/redline/core/random.h"
#include "experimental/redline/wasm/typing.h"

namespace redline {
namespace wasm {

enum class InvalidWasmCategory : uint8_t {
  kHeaderFraming,
  kSectionOrdering,
  kImportExportLimits,
  kCustomMetadata,
  kTypesSubtyping,
  kConstantExpressions,
  kFunctionBodies,
};

enum class InvalidWasmFault : uint8_t {
  // Header and framing faults.
  kBadMagic,
  kBadVersion,
  kTruncatedHeader,
  kTruncatedSection,
  kOverlongVarint,
  kZeroCodeWithTrailing,
  // Section ordering and count faults.
  kBadSectionOrder,
  kDuplicateSection,
  kDataCountAfterCode,
  kDataCountMismatch,
  kCodeCountMismatch,
  kMissingCodeSection,
  kBadSectionId,
  kTrailingSectionBytes,
  // Import, export, table, and memory limit faults.
  kMalformedCompactImportByModule,
  kMalformedCompactImportByModuleAndType,
  kBadImportKind,
  kImportOobType,
  kDuplicateExport,
  kBadExportKind,
  kExactExportNotEnabled,
  kExportOobIndex,
  kBadMemoryLimits,
  kTooManyMemories,
  kSharedTableNonSharedElem,
  kTableNoInitNonDefaultable,
  // Custom metadata faults.
  kBranchHintDecreasingFunc,
  kBranchHintDecreasingOffset,
  kBranchHintBadDataSize,
  kBranchHintBadDirection,
  kBranchHintTrailingBytes,
  kNameInvalidSubsectionId,
  kNameTruncatedPayload,
  kNameInvalidUtf8,
  kNameDecreasingFuncIndex,
  kStringRefNonZeroDeferred,
  kStringRefTruncatedLiteral,
  kUnknownCustomTruncatedName,
  // Type and subtyping faults.
  kBadTypeForm,
  kSupertypeOob,
  kExtendFinalType,
  kExcessiveSubtypingDepth,
  kStructSubFewerFields,
  kStructSubMutFieldMismatch,
  kStructSubMutabilityMismatch,
  kArraySubMutabilityMismatch,
  kFuncSubArityMismatch,
  kFuncSubContravariantError,
  kFuncSubCovariantError,
  kSubKindOrSharedMismatch,
  kBadDescriptorTarget,
  // Constant expression and initializer faults.
  kNonConstArrayNewData,
  kNonConstCall,
  kConstExprStackMismatch,
  kConstExprMutableGlobalGet,
  kConstExprDescriptorAllocError,
  // Function body decoding and validation faults.
  kUnflaggedWasmFxOpcode,
  kUnflaggedSharedOpcode,
  kUnflaggedFp16Opcode,
  kMemArgBadAlign,
  kMemArgAcqRelOnNonAtomic,
  kMemArgBadRmwOrder,
  kMemArgOobIndex,
  kBodyStackMergeMismatch,
  kBodyBadBrDepth,
  kBodyBadCastTarget,
  kBodyBadCastDescEq,
  kBodyLocalCountOverflow,
  kBodyBadRethrowOrDelegate,
};

struct InvalidWasmSpec {
  InvalidWasmFault fault;
  InvalidWasmCategory category;
  const char* name;
};

// Returns all named single-fault edits in declaration order.
std::span<const InvalidWasmSpec> AllInvalidWasmFaults();

// Returns the short kebab-case name of `fault`.
std::string_view InvalidWasmFaultName(InvalidWasmFault fault);

// Applies one named single-fault edit to `module_bytes`. When `analysis` is
// null, uses structural scanning or builds from a compact base module.
// Returns false with `*error` set when the result cannot fit in `max_bytes`.
bool BuildInvalidWasmModule(std::span<const uint8_t> module_bytes,
                            const ModuleAnalysis* analysis,
                            InvalidWasmFault fault, Random& rng,
                            size_t max_bytes, std::vector<uint8_t>* out_module,
                            std::string* error = nullptr);

// Picks one fault with balanced category selection and applies it to
// `module_bytes`. Sets `*out_fault` when provided.
bool MutateIntoInvalidWasmModule(std::span<const uint8_t> module_bytes,
                                 const ModuleAnalysis* analysis, Random& rng,
                                 size_t max_bytes,
                                 std::vector<uint8_t>* out_module,
                                 InvalidWasmFault* out_fault = nullptr,
                                 std::string* error = nullptr);

}  // namespace wasm
}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_WASM_INVALID_EDIT_H_
