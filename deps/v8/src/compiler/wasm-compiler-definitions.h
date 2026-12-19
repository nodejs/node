// Copyright 2022 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef V8_COMPILER_WASM_COMPILER_DEFINITIONS_H_
#define V8_COMPILER_WASM_COMPILER_DEFINITIONS_H_

#if !V8_ENABLE_WEBASSEMBLY
#error This header should only be included if WebAssembly is enabled.
#endif  // !V8_ENABLE_WEBASSEMBLY

#include <ostream>
#include <string_view>

#include "src/base/hashing.h"
#include "src/base/strong-alias.h"
#include "src/codegen/linkage-location.h"
#include "src/codegen/signature.h"
#include "src/wasm/signature-hashing.h"
#include "src/wasm/value-type.h"
#include "src/wasm/wasm-opcodes.h"
#include "src/wasm/wasm-subtyping.h"
#include "src/zone/zone.h"

namespace v8 {
namespace internal {

namespace wasm {
struct WasmModule;
class WireBytesStorage;
struct ModuleWireBytes;
}  // namespace wasm

namespace compiler {
class CallDescriptor;
enum class TrapId : int32_t;

enum SubtypeCheckExactness : uint8_t {
  kMayBeSubtype,
  kExactMatchOnly,
  kExactMatchLastSupertype,
};
V8_INLINE std::ostream& operator<<(std::ostream& os,
                                   SubtypeCheckExactness const& exactness) {
  switch (exactness) {
    case kMayBeSubtype:
      return os << "kMayBeSubtype";
    case kExactMatchOnly:
      return os << "kExactMatchOnly";
    case kExactMatchLastSupertype:
      return os << "kExactMatchLastSupertype";
  }
  UNREACHABLE();
}

SubtypeCheckExactness GetExactness(const wasm::WasmModule* module,
                                   wasm::HeapType target);

// If {to} is nullable, it means that null passes the check.
// {from} may change in compiler optimization passes as the object's type gets
// narrowed.
// TODO(12166): Add modules if we have cross-module inlining.
struct WasmTypeCheckConfig {
  wasm::ValueType from;
  const wasm::ValueType to;
  SubtypeCheckExactness exactness{kMayBeSubtype};

  bool is_valid() const {
    return from != wasm::ValueType() && from != wasm::kWasmBottom &&
           from.is_ref() && to.is_ref() &&
           wasm::IsSameTypeHierarchy(from.heap_type(), to.heap_type());
  }

  friend bool operator==(const WasmTypeCheckConfig&,
                         const WasmTypeCheckConfig&) = default;
};

V8_INLINE std::ostream& operator<<(std::ostream& os,
                                   WasmTypeCheckConfig const& p) {
  return os << p.from.name() << " -> " << p.to.name() << " @" << p.exactness;
}

V8_INLINE size_t hash_value(WasmTypeCheckConfig const& p) {
  return base::hash_combine(p.from.raw_bit_field(), p.to.raw_bit_field(),
                            p.exactness);
}

static constexpr int kCharWidthBailoutSentinel = 3;

enum class NullCheckStrategy { kExplicit, kTrapHandler };

using EnforceBoundsCheck =
    base::StrongAlias<struct EnforceBoundsCheckTag, bool>;
constexpr EnforceBoundsCheck kNeedsBoundsCheck{true};
constexpr EnforceBoundsCheck kCanOmitBoundsCheck{false};

using AlignmentCheck = base::StrongAlias<struct AlignmentCheckTag, bool>;

enum class BoundsCheckResult {
  // Dynamically checked (using 1-2 conditional branches).
  kDynamicallyChecked,
  // OOB handled via the trap handler.
  kTrapHandler,
  // Statically known to be in bounds.
  kInBounds
};

// Static knowledge about whether a wasm-gc operation, such as struct.get, needs
// a null check.
enum CheckForNull : bool { kWithoutNullCheck, kWithNullCheck };
std::ostream& operator<<(std::ostream& os, CheckForNull null_check);

V8_EXPORT_PRIVATE TrapId GetTrapIdForTrap(wasm::TrapReason reason);

std::string_view GetDebugName(Zone* zone, const wasm::WasmModule* module,
                              const wasm::WireBytesStorage* wire_bytes,
                              int index);
enum WasmCallKind {
  kWasmFunction,
  kWasmIndirectFunction,
  kWasmImportWrapper,
  kWasmCapiFunction,
  kWasmContinuation
};

template <typename T>
CallDescriptor* GetWasmCallDescriptor(Zone* zone, const Signature<T>* signature,
                                      WasmCallKind kind = kWasmFunction,
                                      bool need_frame_state = false);

extern template EXPORT_TEMPLATE_DECLARE(V8_EXPORT_PRIVATE)
    CallDescriptor* GetWasmCallDescriptor(Zone*,
                                          const Signature<wasm::ValueType>*,
                                          WasmCallKind, bool);

#if V8_TARGET_ARCH_X64
CallDescriptor* GetInlineWasmFXResumeCallDescriptor(Zone* zone);
#endif  // V8_TARGET_ARCH_X64

template <typename T>
LocationSignature* BuildLocations(Zone* zone, const Signature<T>* sig,
                                  bool extra_callable_param,
                                  int* parameter_slots, int* return_slots) {
  int extra_params = extra_callable_param ? 2 : 1;
  LocationSignature::Builder locations(zone, sig->return_count(),
                                       sig->parameter_count() + extra_params);
  wasm::IterateSignatureImpl(sig, extra_callable_param, locations,
                             nullptr /* untagged_parameter_slots */,
                             parameter_slots,
                             nullptr /* untagged_return_slots */, return_slots);
  return locations.Get();
}

class V8_EXPORT_PRIVATE V8_NODISCARD WasmDetailedTraceScope {
 public:
  explicit WasmDetailedTraceScope(const char* name);
  ~WasmDetailedTraceScope();
  WasmDetailedTraceScope(const WasmDetailedTraceScope&) = delete;
  WasmDetailedTraceScope& operator=(const WasmDetailedTraceScope&) = delete;
};
}  // namespace compiler
}  // namespace internal
}  // namespace v8

#endif  // V8_COMPILER_WASM_COMPILER_DEFINITIONS_H_
