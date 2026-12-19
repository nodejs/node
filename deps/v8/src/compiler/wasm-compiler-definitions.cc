// Copyright 2023 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/compiler/wasm-compiler-definitions.h"

#include <array>
#include <optional>

#include "src/base/strings.h"
#include "src/builtins/builtins.h"
#include "src/codegen/interface-descriptors-inl.h"
#include "src/compiler/common-operator.h"
#include "src/compiler/linkage.h"
#include "src/tracing/trace-event.h"
#include "src/wasm/compilation-environment.h"
#include "src/wasm/wasm-linkage.h"
#include "src/wasm/wasm-module.h"
#include "src/wasm/wasm-opcodes.h"

namespace v8::internal::compiler {

SubtypeCheckExactness GetExactness(const wasm::WasmModule* module,
                                   wasm::HeapType target) {
  // For exact target types, an exact match is needed for correctness;
  // for final target types, it's a performance optimization.
  // For types with custom descriptors, we need to look at their immediate
  // supertype instead of the object's map.
  // See Liftoff's {SubtypeCheck()} for detailed explanation.
  if (!target.has_index()) {
    DCHECK(!target.is_exact());  // The spec only allows exact index types.
    return SubtypeCheckExactness::kMayBeSubtype;
  }
  const wasm::TypeDefinition& type = module->type(target.ref_index());
  if (type.is_final || target.is_exact()) {
    return type.has_descriptor()
               ? SubtypeCheckExactness::kExactMatchLastSupertype
               : SubtypeCheckExactness::kExactMatchOnly;
  }
  return SubtypeCheckExactness::kMayBeSubtype;
}

std::string_view GetDebugName(Zone* zone, const wasm::WasmModule* module,
                              const wasm::WireBytesStorage* wire_bytes,
                              int index) {
  std::optional<wasm::ModuleWireBytes> module_bytes =
      wire_bytes->GetModuleBytes();
  if (module_bytes.has_value() &&
      (v8_flags.trace_turbo || v8_flags.trace_turbo_scheduled ||
       v8_flags.trace_turbo_graph || v8_flags.print_wasm_code
#ifdef V8_ENABLE_WASM_SIMD256_REVEC
       || v8_flags.trace_wasm_revectorize
#endif  // V8_ENABLE_WASM_SIMD256_REVEC
       )) {
    wasm::WireBytesRef name = module->lazily_generated_names.LookupFunctionName(
        module_bytes.value(), index);
    if (!name.is_empty()) {
      int name_len = name.length();
      char* index_name = zone->AllocateArray<char>(name_len);
      memcpy(index_name, module_bytes->start() + name.offset(), name_len);
      return std::string_view(index_name, name_len);
    }
  }

  constexpr int kBufferLength = 24;

  std::array<char, kBufferLength> name_vector;
  int name_len = base::SNPrintF(name_vector, "wasm-function#%d", index);
  DCHECK(name_len > 0 && static_cast<size_t>(name_len) < name_vector.size());

  char* index_name = zone->AllocateArray<char>(name_len);
  memcpy(index_name, name_vector.data(), name_len);
  return std::string_view(index_name, name_len);
}

TrapId GetTrapIdForTrap(wasm::TrapReason reason) {
  switch (reason) {
#define TRAPREASON_TO_TRAPID(name)                                 \
  case wasm::k##name:                                              \
    static_assert(static_cast<int>(TrapId::k##name) ==             \
                      static_cast<int>(Builtin::kThrowWasm##name), \
                  "trap id mismatch");                             \
    return TrapId::k##name;
    FOREACH_WASM_TRAPREASON(TRAPREASON_TO_TRAPID)
#undef TRAPREASON_TO_TRAPID
    default:
      UNREACHABLE();
  }
}

namespace {
CallDescriptor* GetContinuationResumeDescriptor(Zone* zone) {
  MachineType target_type = MachineType::Pointer();
  LinkageLocation target_loc = LinkageLocation::ForAnyRegister(target_type);
  // TODO(thibaudm): Add support for arguments and return values.
  LocationSignature::Builder locations(zone, 0, 2);
  // Both Builtin::kWasmFXResume and the inlined x64 resume sequence in
  // CodeGenerator forward the stack pointer and argument buffer in
  // WasmFXResumeDescriptor's parameter registers to the target stack, so
  // expect them to be in those registers on stack entry:
  locations.AddParam(LinkageLocation(LinkageLocation::ForRegister(
      WasmFXResumeDescriptor::GetRegisterParameter(0).code(),
      MachineType::Pointer())));
  locations.AddParam(LinkageLocation(LinkageLocation::ForRegister(
      WasmFXResumeDescriptor::GetRegisterParameter(1).code(),
      MachineType::Pointer())));
  const RegList kCalleeSaveRegisters;
  const DoubleRegList kCalleeSaveFPRegisters;
  return zone->New<CallDescriptor>(                   // --
      CallDescriptor::Kind::kResumeWasmContinuation,  // kind
      kInvalidEntrypointTag,                          // tag
                              // TODO(thibaudm): Use the CPT.
      target_type,                        // target MachineType
      target_loc,                         // target location
      locations.Get(),                    // location_sig
      0,                                  // parameter slot count
      compiler::Operator::kNoProperties,  // properties
      kCalleeSaveRegisters,               // callee-saved registers
      kCalleeSaveFPRegisters,             // callee-saved fp regs
      CallDescriptor::kNoFlags,           // flags
      "wasm-resume",                      // debug name
      RegList{},                          // allocatable registers
      0,                                  // return slot count
      0);                                 // signature hash
}
}  // namespace

#if V8_TARGET_ARCH_X64
CallDescriptor* GetInlineWasmFXResumeCallDescriptor(Zone* zone) {
  MachineType target_type = MachineType::Pointer();
  LinkageLocation target_loc = LinkageLocation::ForAnyRegister(target_type);
  LocationSignature::Builder locations(zone, 1, 3);
  // WasmFXReturn jumps back to return_label with the result buffer in
  // WasmFXReturnDescriptor::GetRegisterParameter(0).
  locations.AddReturn(LinkageLocation::ForRegister(
      WasmFXReturnDescriptor::GetRegisterParameter(0).code(),
      MachineType::Pointer()));
  // Keep target_stack and arg_buffer in C-callee-saved registers (on both SysV
  // and Win64) across the inline resume_wasmfx_stack C call. Use r15 rather
  // than r12 for arg_buffer to avoid the extra SIB byte on [r12 + disp]
  // argument stores.
  locations.AddParam(
      LinkageLocation::ForRegister(rbx.code(), MachineType::Pointer()));
  locations.AddParam(
      LinkageLocation::ForRegister(r15.code(), MachineType::Pointer()));
  // effect_handlers is dead after wasm_resume_wasmfx_stack so it does not need
  // to be C-callee-saved; r9 matches kCArgRegs[5] on SysV (and is spilled to
  // the stack before kCArgRegs[3] is overwritten on Win64).
  locations.AddParam(
      LinkageLocation::ForRegister(r9.code(), MachineType::Pointer()));
  return zone->New<CallDescriptor>(             // --
      CallDescriptor::Kind::kCallWasmFunction,  // kind
      kInvalidEntrypointTag,                    // tag
      target_type,                              // target MachineType
      target_loc,                               // target location
      locations.Get(),                          // location_sig
      0,                                        // parameter slot count
      compiler::Operator::kNoProperties,        // properties
      kNoCalleeSaved,                           // callee-saved registers
      kNoCalleeSavedFp,                         // callee-saved fp regs
      CallDescriptor::kNoFlags,                 // flags
      "wasmfx-resume-inline",                   // debug name
      RegList{},                                // allocatable registers
      0,                                        // return slot count
      0);                                       // signature hash
}
#endif  // V8_TARGET_ARCH_X64

// General code uses the above configuration data.
template <typename T>
CallDescriptor* GetWasmCallDescriptor(Zone* zone, const Signature<T>* fsig,
                                      WasmCallKind call_kind,
                                      bool need_frame_state) {
  if (call_kind == kWasmContinuation) {
    return GetContinuationResumeDescriptor(zone);
  }
  // The extra here is to accommodate the instance object as first parameter
  // and, when specified, the additional callable.
  bool extra_callable_param =
      call_kind == kWasmImportWrapper || call_kind == kWasmCapiFunction;

  int parameter_slots;
  int return_slots;
  LocationSignature* location_sig = BuildLocations(
      zone, fsig, extra_callable_param, &parameter_slots, &return_slots);

  const RegList kCalleeSaveRegisters;
  const DoubleRegList kCalleeSaveFPRegisters;

  // The target for wasm calls is always a code object.
  MachineType target_type = MachineType::Pointer();
  LinkageLocation target_loc = LinkageLocation::ForAnyRegister(target_type);

  CallDescriptor::Kind descriptor_kind;
  uint64_t signature_hash = kInvalidWasmSignatureHash;

  switch (call_kind) {
    case kWasmFunction:
      descriptor_kind = CallDescriptor::kCallWasmFunction;
      break;
    case kWasmIndirectFunction:
      descriptor_kind = CallDescriptor::kCallWasmFunctionIndirect;
      signature_hash = wasm::SignatureHasher::Hash(fsig);
      break;
    case kWasmImportWrapper:
      descriptor_kind = CallDescriptor::kCallWasmImportWrapper;
      break;
    case kWasmCapiFunction:
      descriptor_kind = CallDescriptor::kCallWasmCapiFunction;
      break;
    case kWasmContinuation:
      UNREACHABLE();  // Already handled.
  }

  CallDescriptor::Flags flags = need_frame_state
                                    ? CallDescriptor::kNeedsFrameState
                                    : CallDescriptor::kNoFlags;
  return zone->New<CallDescriptor>(       // --
      descriptor_kind,                    // kind
      kWasmEntrypointTag,                 // tag
      target_type,                        // target MachineType
      target_loc,                         // target location
      location_sig,                       // location_sig
      parameter_slots,                    // parameter slot count
      compiler::Operator::kNoProperties,  // properties
      kCalleeSaveRegisters,               // callee-saved registers
      kCalleeSaveFPRegisters,             // callee-saved fp regs
      flags,                              // flags
      "wasm-call",                        // debug name
      RegList{},                          // allocatable registers
      return_slots,                       // return slot count
      signature_hash);
}

template EXPORT_TEMPLATE_DEFINE(V8_EXPORT_PRIVATE)
    CallDescriptor* GetWasmCallDescriptor(Zone*,
                                          const Signature<wasm::ValueType>*,
                                          WasmCallKind, bool);
template CallDescriptor* GetWasmCallDescriptor(
    Zone*, const Signature<wasm::CanonicalValueType>*, WasmCallKind, bool);

std::ostream& operator<<(std::ostream& os, CheckForNull null_check) {
  return os << (null_check == kWithoutNullCheck ? "no null check"
                                                : "null check");
}

WasmDetailedTraceScope::WasmDetailedTraceScope(const char* name) {
  TRACE_EVENT_BEGIN(TRACE_DISABLED_BY_DEFAULT("v8.wasm.detailed"),
                    perfetto::StaticString(name));
}

WasmDetailedTraceScope::~WasmDetailedTraceScope() {
  TRACE_EVENT_END(TRACE_DISABLED_BY_DEFAULT("v8.wasm.detailed"));
}

}  // namespace v8::internal::compiler
