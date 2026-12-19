// Copyright 2015 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/wasm/function-body-decoder.h"

#include "src/flags/flags.h"
#include "src/utils/ostreams.h"
#include "src/wasm/decoder.h"
#include "src/wasm/function-body-decoder-impl.h"
#include "src/wasm/wasm-limits.h"
#include "src/wasm/wasm-linkage.h"
#include "src/wasm/wasm-module.h"
#include "src/wasm/wasm-opcodes-inl.h"

namespace v8 {
namespace internal {
namespace wasm {

template <typename ValidationTag>
bool DecodeLocalDecls(WasmEnabledFeatures enabled, BodyLocalDecls* decls,
                      const WasmModule* module, const uint8_t* start,
                      const uint8_t* end, Zone* zone) {
  if constexpr (ValidationTag::validate) DCHECK_NOT_NULL(module);
  WasmDetectedFeatures unused_detected_features;
  constexpr FixedSizeSignature<ValueType, 0, 0> kNoSig;
  WasmDecoder<ValidationTag> decoder(
      zone, module, enabled, &unused_detected_features, &kNoSig, start, end);
  decls->encoded_size = decoder.DecodeLocals(decoder.pc());
  if (ValidationTag::validate && decoder.failed()) {
    DCHECK_EQ(0, decls->encoded_size);
    return false;
  }
  DCHECK(decoder.ok());
  // Copy the decoded locals types into {decls->local_types}.
  DCHECK_NULL(decls->local_types);
  decls->num_locals = decoder.num_locals_;
  decls->local_types = decoder.local_types_;
  return true;
}

void DecodeLocalDecls(WasmEnabledFeatures enabled, BodyLocalDecls* decls,
                      const uint8_t* start, const uint8_t* end, Zone* zone) {
  constexpr WasmModule* kNoModule = nullptr;
  DecodeLocalDecls<Decoder::NoValidationTag>(enabled, decls, kNoModule, start,
                                             end, zone);
}

bool ValidateAndDecodeLocalDeclsForTesting(WasmEnabledFeatures enabled,
                                           BodyLocalDecls* decls,
                                           const WasmModule* module,
                                           const uint8_t* start,
                                           const uint8_t* end, Zone* zone) {
  return DecodeLocalDecls<Decoder::FullValidationTag>(enabled, decls, module,
                                                      start, end, zone);
}

BytecodeIterator::BytecodeIterator(const uint8_t* start, const uint8_t* end)
    : Decoder(start, end) {}

BytecodeIterator::BytecodeIterator(const uint8_t* start, const uint8_t* end,
                                   BodyLocalDecls* decls, Zone* zone)
    : Decoder(start, end) {
  DCHECK_NOT_NULL(decls);
  DCHECK_NOT_NULL(zone);
  DecodeLocalDecls(WasmEnabledFeatures::All(), decls, start, end, zone);
  pc_ += decls->encoded_size;
  if (pc_ > end_) pc_ = end_;
}

namespace {

// Lightweight interface piggybacked onto mandatory upfront validation to
// record compact `FunctionBodyHints` bits. Constant and simple stack callbacks
// remain empty no-ops; calls inside loops, `UnOp`/`BinOp` builtin/C-call
// fallbacks, loop-nested `local.get`s, and loop-nested linear memory accesses
// update `hints_`.
class ValidationHintsInterface
    : public EmptyInterfaceBase<ValidationHintsInterface> {
 public:
  using Base = EmptyInterfaceBase<ValidationHintsInterface>;
  using FullDecoder = typename Base::FullDecoder;
  using Value = typename Base::Value;
  using Control = typename Base::Control;

  FunctionBodyHints hints() const {
    DCHECK_EQ(loop_depth_, 0u);
    return FunctionBodyHints(hints_ | FunctionBodyHints::kValid);
  }

  // Loop structure, loop-read locals, and loop linear memory accesses.
  void Loop(FullDecoder*, Control*) { ++loop_depth_; }
  void PopControl(FullDecoder*, Control* c) {
    if (V8_UNLIKELY(c->is_loop())) {
      DCHECK_GT(loop_depth_, 0u);
      --loop_depth_;
    }
  }
  void LocalGet(FullDecoder*, Value*, const IndexImmediate& imm) {
    if (V8_LIKELY(imm.index < FunctionBodyHints::kMaxTrackedLoopLocals)) {
      hints_ |= static_cast<uint32_t>(loop_depth_ > 0)
                << (FunctionBodyHints::kLoopReadLocalsShift + imm.index);
    }
  }
  void LoadMem(FullDecoder*, LoadType, const MemoryAccessImmediate&,
               const Value&, Value*) {
    RecordMemAccessInLoop();
  }
  void StoreMem(FullDecoder*, StoreType, const MemoryAccessImmediate&,
                const Value&, const Value&) {
    RecordMemAccessInLoop();
  }
  void LoadTransform(FullDecoder*, LoadType, LoadTransformationKind,
                     const MemoryAccessImmediate&, const Value&, Value*) {
    RecordMemAccessInLoop();
  }
  void LoadLane(FullDecoder*, LoadType, const Value&, const Value&,
                const MemoryAccessImmediate&, const uint8_t, Value*) {
    RecordMemAccessInLoop();
  }
  void StoreLane(FullDecoder*, StoreType, const MemoryAccessImmediate&,
                 const Value&, const Value&, const uint8_t) {
    RecordMemAccessInLoop();
  }

  // Wasm calls.
  void CallDirect(FullDecoder*, const CallFunctionImmediate&, const Value[],
                  Value[]) {
    RecordCallInLoop();
  }
  void CallIndirect(FullDecoder*, const Value&, const CallIndirectImmediate&,
                    const Value[], Value[]) {
    RecordCallInLoop();
  }
  void CallRef(FullDecoder*, const Value&, const FunctionSig*, const Value[],
               Value[]) {
    RecordCallInLoop();
  }
  void ReturnCall(FullDecoder*, const CallFunctionImmediate&, const Value[]) {
    RecordCallInLoop();
  }
  void ReturnCallIndirect(FullDecoder*, const Value&,
                          const CallIndirectImmediate&, const Value[]) {
    RecordCallInLoop();
  }
  void ReturnCallRef(FullDecoder*, const Value&, const FunctionSig*,
                     const Value[]) {
    RecordCallInLoop();
  }

  // Exception throws and catch handlers (call runtime/builtins).
  void Throw(FullDecoder*, const TagIndexImmediate&, const Value[]) {
    RecordCallInLoop();
  }
  void ThrowRef(FullDecoder*, Value*) { RecordCallInLoop(); }
  void Rethrow(FullDecoder*, Control*, RethrowKind) { RecordCallInLoop(); }
  void CatchException(FullDecoder*, const TagIndexImmediate&, Control*,
                      base::Vector<Value>) {
    RecordCallInLoop();
  }
  void CatchCase(FullDecoder*, Control*, const struct CatchCase& catch_case,
                 base::Vector<Value>) {
    if (catch_case.kind != kCatchAll && catch_case.kind != kCatchAllRef) {
      RecordCallInLoop();
    }
  }
  // Operations that fall back to builtin or C calls in `LiftoffCompiler`
  // (keep in sync with `src/wasm/baseline/liftoff-compiler.cc`).
  void UnOp(FullDecoder*, WasmOpcode opcode, const Value&, Value*) {
    switch (opcode) {
      case kExprAnyConvertExtern:
      case kExprExternConvertAny:
#if !V8_TARGET_ARCH_64_BIT
      case kExprI64SConvertF32:
      case kExprI64UConvertF32:
      case kExprI64SConvertF64:
      case kExprI64UConvertF64:
      case kExprF32SConvertI64:
      case kExprF32UConvertI64:
      case kExprF64SConvertI64:
      case kExprF64UConvertI64:
      case kExprI64SConvertSatF32:
      case kExprI64UConvertSatF32:
      case kExprI64SConvertSatF64:
      case kExprI64UConvertSatF64:
#endif
        RecordCallInLoop();
        break;
      default:
        break;
    }
  }
  void BinOp(FullDecoder*, WasmOpcode opcode, const Value&, const Value&,
             Value*) {
    switch (opcode) {
      case kExprI32Rol:
      case kExprI32Ror:
#if !(V8_TARGET_ARCH_X64 || V8_TARGET_ARCH_ARM64 || V8_TARGET_ARCH_LOONG64 || \
      V8_TARGET_ARCH_MIPS64 || V8_TARGET_ARCH_S390X)
      case kExprI64Rol:
      case kExprI64Ror:
#endif
#if !V8_TARGET_ARCH_64_BIT
      case kExprI64DivS:
      case kExprI64DivU:
      case kExprI64RemS:
      case kExprI64RemU:
#endif
        RecordCallInLoop();
        break;
      default:
        break;
    }
  }
#if V8_TARGET_ARCH_32_BIT
  void WideOp2(FullDecoder*, WasmOpcode, const Value&, const Value&, Value*,
               Value*) {
    RecordCallInLoop();
  }
#endif
#if V8_TARGET_ARCH_32_BIT || V8_TARGET_ARCH_PPC64 || V8_TARGET_ARCH_S390X
  void WideOp4(FullDecoder*, WasmOpcode, const Value&, const Value&,
               const Value&, const Value&, Value*, Value*) {
    RecordCallInLoop();
  }
#endif

  // Atomic operations: wait/notify call builtins/runtime, while atomic
  // loads/stores/RMW/cmpxchg are emitted inline and access linear memory.
  void AtomicOp(FullDecoder*, WasmOpcode opcode, const Value[], const size_t,
                const MemoryAccessImmediate&, Value*) {
    if (opcode == kExprI32AtomicWait || opcode == kExprI64AtomicWait ||
        opcode == kExprAtomicNotify) {
      RecordCallInLoop();
    } else {
      RecordMemAccessInLoop();
    }
  }
  // Testing opcode that always bails out of Liftoff.
  void NopForTestingUnsupportedInLiftoff(FullDecoder*) { RecordCallInLoop(); }

  // Memory / table bulk & runtime operations.
  void MemoryGrow(FullDecoder*, const MemoryIndexImmediate&, const Value&,
                  Value*) {
    RecordCallInLoop();
  }
  void MemoryInit(FullDecoder*, const MemoryInitImmediate&, const Value&,
                  const Value&, const Value&) {
    RecordCallInLoop();
  }
  void DataDrop(FullDecoder*, const IndexImmediate&) { RecordCallInLoop(); }
  void MemoryCopy(FullDecoder*, const MemoryCopyImmediate&, const Value&,
                  const Value&, const Value&) {
    RecordCallInLoop();
  }
  void MemoryFill(FullDecoder*, const MemoryIndexImmediate&, const Value&,
                  const Value&, const Value&) {
    RecordCallInLoop();
  }
  void TableGet(FullDecoder*, const Value&, Value*, const IndexImmediate&) {
    RecordCallInLoop();
  }
  void TableSet(FullDecoder*, const Value&, const Value&,
                const IndexImmediate&) {
    RecordCallInLoop();
  }
  void TableInit(FullDecoder*, const TableInitImmediate&, const Value&,
                 const Value&, const Value&) {
    RecordCallInLoop();
  }
  void TableCopy(FullDecoder*, const TableCopyImmediate&, const Value&,
                 const Value&, const Value&) {
    RecordCallInLoop();
  }
  void TableGrow(FullDecoder*, const IndexImmediate&, const Value&,
                 const Value&, Value*) {
    RecordCallInLoop();
  }
  void TableFill(FullDecoder*, const IndexImmediate&, const Value&,
                 const Value&, const Value&) {
    RecordCallInLoop();
  }

  // Function refs and WasmGC allocations/operations that unconditionally call
  // builtins in Liftoff (spilling all registers).
  void RefFunc(FullDecoder*, uint32_t, Value*) { RecordCallInLoop(); }
  void StructNew(FullDecoder*, const StructIndexImmediate&, const Value&,
                 const Value[], Value*) {
    RecordCallInLoop();
  }
  void StructNewDefault(FullDecoder*, const StructIndexImmediate&, const Value&,
                        Value*) {
    RecordCallInLoop();
  }
  void ArrayNew(FullDecoder*, const ArrayIndexImmediate&, const Value&,
                const Value&, Value*) {
    RecordCallInLoop();
  }
  void ArrayNewDefault(FullDecoder*, const ArrayIndexImmediate&, const Value&,
                       Value*) {
    RecordCallInLoop();
  }
  void ArrayNewFixed(FullDecoder*, const ArrayIndexImmediate&,
                     const IndexImmediate&, const Value[], Value*) {
    RecordCallInLoop();
  }
  void ArrayNewSegment(FullDecoder*, const ArrayIndexImmediate&,
                       const IndexImmediate&, const Value&, const Value&,
                       Value*) {
    RecordCallInLoop();
  }
  void StructWait(FullDecoder*, const Value&, const FieldImmediate&,
                  const Value&, const Value&, const Value&, Value*) {
    RecordCallInLoop();
  }
  void ArrayWait(FullDecoder*, const Value&, const ArrayIndexImmediate&,
                 const Value&, const Value&, const Value&, const Value&,
                 Value*) {
    RecordCallInLoop();
  }
  void WaitqueueNew(FullDecoder*, Value*) { RecordCallInLoop(); }
  void WaitqueueNotify(FullDecoder*, const Value&, const Value&, Value*) {
    RecordCallInLoop();
  }
  void ArrayCopy(FullDecoder*, const Value&, const Value&, const Value&,
                 const Value&, const ArrayIndexImmediate&, const Value&) {
    RecordCallInLoop();
  }
  void ArrayInitSegment(FullDecoder*, const ArrayIndexImmediate&,
                        const IndexImmediate&, const Value&, const Value&,
                        const Value&, const Value&) {
    RecordCallInLoop();
  }

  // WasmGC abstract type checks/casts have inline fast paths in Liftoff except
  // unshared checks from `any` when `--wasm-shared` is enabled.
  void RefTestAbstract(FullDecoder*, const Value& obj, HeapType type, Value*,
                       bool) {
    if (IsUnsharedAbstractCheckFromAny(obj, type)) {
      RecordCallInLoop();
    }
  }
  void RefCastAbstract(FullDecoder*, const Value& obj, HeapType type, Value*,
                       bool) {
    if (IsUnsharedAbstractCheckFromAny(obj, type)) {
      RecordCallInLoop();
    }
  }
  void BrOnCastAbstract(FullDecoder*, const Value& obj, HeapType type, Value*,
                        uint32_t, bool) {
    if (IsUnsharedAbstractCheckFromAny(obj, type)) {
      RecordCallInLoop();
    }
  }
  void BrOnCastFailAbstract(FullDecoder*, const Value& obj, HeapType type,
                            Value*, uint32_t, bool) {
    if (IsUnsharedAbstractCheckFromAny(obj, type)) {
      RecordCallInLoop();
    }
  }

  // Stack switching / continuations.
  void ContNew(FullDecoder*, const ContIndexImmediate&, const Value&, Value*) {
    RecordCallInLoop();
  }
  void ContBind(FullDecoder*, const ContIndexImmediate&, Value, const Value[],
                const ContIndexImmediate&, Value*) {
    RecordCallInLoop();
  }
  void Resume(FullDecoder*, const ContIndexImmediate&,
              base::Vector<HandlerCase>, const Value&, const Value[],
              const Value[]) {
    RecordCallInLoop();
  }
  void ResumeThrow(FullDecoder*, const ContIndexImmediate&,
                   const TagIndexImmediate&, base::Vector<HandlerCase>,
                   const Value&, const Value[], const Value[]) {
    RecordCallInLoop();
  }
  void ResumeThrowRef(FullDecoder*, const ContIndexImmediate&,
                      base::Vector<HandlerCase>, const Value&, const Value&,
                      const Value[]) {
    RecordCallInLoop();
  }
  void Suspend(FullDecoder*, const TagIndexImmediate&, const Value[],
               const Value[]) {
    RecordCallInLoop();
  }
  void Switch(FullDecoder*, const TagIndexImmediate&, const ContIndexImmediate&,
              const Value&, const Value[], Value[]) {
    RecordCallInLoop();
  }

  // Stringref operations (all call builtins/runtime).
  void StringConst(FullDecoder*, const StringConstImmediate&, Value*) {
    RecordCallInLoop();
  }
  void StringNewWtf8(FullDecoder*, const MemoryIndexImmediate&,
                     const unibrow::Utf8Variant, const Value&, const Value&,
                     Value*) {
    RecordCallInLoop();
  }
  void StringNewWtf8Array(FullDecoder*, const unibrow::Utf8Variant,
                          const Value&, const Value&, const Value&, Value*) {
    RecordCallInLoop();
  }
  void StringNewWtf16(FullDecoder*, const MemoryIndexImmediate&, const Value&,
                      const Value&, Value*) {
    RecordCallInLoop();
  }
  void StringNewWtf16Array(FullDecoder*, const Value&, const Value&,
                           const Value&, Value*) {
    RecordCallInLoop();
  }
  void StringMeasureWtf8(FullDecoder*, const unibrow::Utf8Variant, const Value&,
                         Value*) {
    RecordCallInLoop();
  }
  void StringMeasureWtf16(FullDecoder*, const Value&, Value*) {
    RecordCallInLoop();
  }
  void StringEncodeWtf8(FullDecoder*, const MemoryIndexImmediate&,
                        const unibrow::Utf8Variant, const Value&, const Value&,
                        Value*) {
    RecordCallInLoop();
  }
  void StringEncodeWtf8Array(FullDecoder*, const unibrow::Utf8Variant,
                             const Value&, const Value&, const Value&, Value*) {
    RecordCallInLoop();
  }
  void StringEncodeWtf16(FullDecoder*, const MemoryIndexImmediate&,
                         const Value&, const Value&, Value*) {
    RecordCallInLoop();
  }
  void StringEncodeWtf16Array(FullDecoder*, const Value&, const Value&,
                              const Value&, Value*) {
    RecordCallInLoop();
  }
  void StringConcat(FullDecoder*, const Value&, const Value&, Value*) {
    RecordCallInLoop();
  }
  void StringEq(FullDecoder*, const Value&, const Value&, Value*) {
    RecordCallInLoop();
  }
  void StringIsUSVSequence(FullDecoder*, const Value&, Value*) {
    RecordCallInLoop();
  }
  void StringAsWtf8(FullDecoder*, const Value&, Value*) { RecordCallInLoop(); }
  void StringViewWtf8Advance(FullDecoder*, const Value&, const Value&,
                             const Value&, Value*) {
    RecordCallInLoop();
  }
  void StringViewWtf8Encode(FullDecoder*, const MemoryIndexImmediate&,
                            const unibrow::Utf8Variant, const Value&,
                            const Value&, const Value&, const Value&, Value*,
                            Value*) {
    RecordCallInLoop();
  }
  void StringViewWtf8Slice(FullDecoder*, const Value&, const Value&,
                           const Value&, Value*) {
    RecordCallInLoop();
  }
  void StringAsWtf16(FullDecoder*, const Value&, Value*) { RecordCallInLoop(); }
  void StringViewWtf16GetCodeUnit(FullDecoder*, const Value&, const Value&,
                                  Value*) {
    RecordCallInLoop();
  }
  void StringViewWtf16Encode(FullDecoder*, const MemoryIndexImmediate&,
                             const Value&, const Value&, const Value&,
                             const Value&, Value*) {
    RecordCallInLoop();
  }
  void StringViewWtf16Slice(FullDecoder*, const Value&, const Value&,
                            const Value&, Value*) {
    RecordCallInLoop();
  }
  void StringAsIter(FullDecoder*, const Value&, Value*) { RecordCallInLoop(); }
  void StringViewIterNext(FullDecoder*, const Value&, Value*) {
    RecordCallInLoop();
  }
  void StringViewIterAdvance(FullDecoder*, const Value&, const Value&, Value*) {
    RecordCallInLoop();
  }
  void StringViewIterRewind(FullDecoder*, const Value&, const Value&, Value*) {
    RecordCallInLoop();
  }
  void StringViewIterSlice(FullDecoder*, const Value&, const Value&, Value*) {
    RecordCallInLoop();
  }
  void StringCompare(FullDecoder*, const Value&, const Value&, Value*) {
    RecordCallInLoop();
  }
  void StringFromCodePoint(FullDecoder*, const Value&, Value*) {
    RecordCallInLoop();
  }
  void StringHash(FullDecoder*, const Value&, Value*) { RecordCallInLoop(); }

 private:
  static bool IsUnsharedAbstractCheckFromAny(const Value& obj, HeapType type) {
    if (!v8_flags.wasm_shared || type.is_shared() ||
        obj.type.AsNullable() != wasm::kWasmAnyRef) {
      return false;
    }
    GenericKind kind = type.generic_kind();
    return kind == GenericKind::kEq || kind == GenericKind::kStruct ||
           kind == GenericKind::kArray;
  }

  V8_INLINE void RecordCallInLoop() {
    hints_ |= loop_depth_ > 0 ? FunctionBodyHints::kHasCallsInLoop : 0;
  }
  V8_INLINE void RecordMemAccessInLoop() {
    hints_ |= loop_depth_ > 0 ? FunctionBodyHints::kHasMemAccessInLoop : 0;
  }

  uint32_t hints_ = 0;
  uint32_t loop_depth_ = 0;
};

}  // namespace

DecodeResult ValidateFunctionBody(Zone* zone, WasmEnabledFeatures enabled,
                                  const WasmModule* module,
                                  WasmDetectedFeatures* detected,
                                  const FunctionBody& body,
                                  FunctionBodyHints* hints_out) {
  WasmFullDecoder<Decoder::FullValidationTag, ValidationHintsInterface> decoder(
      zone, module, enabled, detected, body);
  decoder.Decode();
  if (hints_out != nullptr && decoder.ok()) {
    *hints_out = decoder.interface().hints();
  }
  return decoder.toResult(nullptr);
}

unsigned OpcodeLength(const uint8_t* pc, const uint8_t* end) {
  WasmDetectedFeatures unused_detected_features;
  Zone* no_zone = nullptr;
  WasmModule* no_module = nullptr;
  FunctionSig* no_sig = nullptr;
  WasmDecoder<Decoder::NoValidationTag> decoder(
      no_zone, no_module, WasmEnabledFeatures::All(), &unused_detected_features,
      no_sig, pc, end, 0);
  return WasmDecoder<Decoder::NoValidationTag>::OpcodeLength(&decoder, pc);
}

bool CheckHardwareSupportsSimd() { return CpuFeatures::SupportsSimd128(); }

BitVector* AnalyzeLoopAssignmentForTesting(Zone* zone, uint32_t num_locals,
                                           const uint8_t* start,
                                           const uint8_t* end) {
  WasmEnabledFeatures no_features = WasmEnabledFeatures::None();
  WasmDetectedFeatures unused_detected_features;
  // TODO(14616): Extend this to shared functions.
  WasmDecoder<Decoder::FullValidationTag> decoder(zone, nullptr, no_features,
                                                  &unused_detected_features,
                                                  nullptr, start, end, 0);
  return WasmDecoder<Decoder::FullValidationTag>::AnalyzeLoopAssignment(
      &decoder, start, num_locals, zone);
}

}  // namespace wasm
}  // namespace internal
}  // namespace v8
