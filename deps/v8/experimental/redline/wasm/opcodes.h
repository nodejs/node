// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// WebAssembly opcode classes and instruction immediate helpers derived from
// V8's opcode table. This header exposes only standard and Redline types.

#ifndef V8_EXPERIMENTAL_REDLINE_WASM_OPCODES_H_
#define V8_EXPERIMENTAL_REDLINE_WASM_OPCODES_H_

#include <cstdint>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "experimental/redline/wasm/typing.h"

namespace redline {
namespace wasm {

// All fixed-signature, zero-immediate opcodes that share one value signature.
struct OpcodeClass {
  std::vector<ValueType> params;
  std::vector<ValueType> results;
  // Full V8 opcode values (`InstructionRecord::opcode`), in deterministic
  // order.
  std::vector<uint32_t> opcodes;
};

// Standard WebAssembly opcodes used by Wasm mutators and reducers, defined
// from V8's `kExpr*` values in `opcodes.cc`.
extern const uint32_t kOpUnreachable;
extern const uint32_t kOpNop;
extern const uint32_t kOpBlock;
extern const uint32_t kOpLoop;
extern const uint32_t kOpIf;
extern const uint32_t kOpElse;
extern const uint32_t kOpEnd;
extern const uint32_t kOpBr;
extern const uint32_t kOpBrIf;
extern const uint32_t kOpBrTable;
extern const uint32_t kOpReturn;
extern const uint32_t kOpCall;
extern const uint32_t kOpCallIndirect;
extern const uint32_t kOpReturnCall;
extern const uint32_t kOpReturnCallIndirect;
extern const uint32_t kOpCallRef;
extern const uint32_t kOpReturnCallRef;
extern const uint32_t kOpThrow;
extern const uint32_t kOpThrowRef;
extern const uint32_t kOpTryTable;
extern const uint32_t kOpTry;
extern const uint32_t kOpCatch;
extern const uint32_t kOpCatchAll;
extern const uint32_t kOpDelegate;
extern const uint32_t kOpRethrow;
extern const uint32_t kOpBrOnNull;
extern const uint32_t kOpBrOnNonNull;
extern const uint32_t kOpDrop;
extern const uint32_t kOpSelect;
extern const uint32_t kOpSelectWithType;
extern const uint32_t kOpLocalGet;
extern const uint32_t kOpLocalSet;
extern const uint32_t kOpLocalTee;
extern const uint32_t kOpGlobalGet;
extern const uint32_t kOpGlobalSet;
extern const uint32_t kOpI32Const;
extern const uint32_t kOpI64Const;
extern const uint32_t kOpF32Const;
extern const uint32_t kOpF64Const;
extern const uint32_t kOpV128Const;
extern const uint32_t kOpRefNull;
extern const uint32_t kOpRefIsNull;
extern const uint32_t kOpRefFunc;
extern const uint32_t kOpRefEq;
extern const uint32_t kOpRefAsNonNull;
extern const uint32_t kOpI32Eqz;
extern const uint32_t kOpI32Eq;
extern const uint32_t kOpI32Ne;
extern const uint32_t kOpI32LtS;
extern const uint32_t kOpI32LtU;
extern const uint32_t kOpI32GtS;
extern const uint32_t kOpI32GtU;
extern const uint32_t kOpI32LeS;
extern const uint32_t kOpI32LeU;
extern const uint32_t kOpI32GeS;
extern const uint32_t kOpI32GeU;
extern const uint32_t kOpI32Clz;
extern const uint32_t kOpI32Add;
extern const uint32_t kOpI32Sub;
extern const uint32_t kOpI32Mul;
extern const uint32_t kOpI32DivS;
extern const uint32_t kOpI32RemU;
extern const uint32_t kOpI32And;
extern const uint32_t kOpI32Or;
extern const uint32_t kOpI32Xor;
extern const uint32_t kOpI32Shl;
extern const uint32_t kOpI32ShrS;
extern const uint32_t kOpI32ShrU;
extern const uint32_t kOpI64Add;
extern const uint32_t kOpI64Sub;
extern const uint32_t kOpI64Mul;
extern const uint32_t kOpI64DivS;
extern const uint32_t kOpI64RemS;
extern const uint32_t kOpI64And;
extern const uint32_t kOpI64Or;
extern const uint32_t kOpI64Xor;
extern const uint32_t kOpI64Shl;
extern const uint32_t kOpI64ShrS;
extern const uint32_t kOpI64ShrU;
extern const uint32_t kOpI64Rol;
extern const uint32_t kOpI64Ror;
extern const uint32_t kOpI32LoadMem;
extern const uint32_t kOpI32LoadMem8U;
extern const uint32_t kOpI64LoadMem;
extern const uint32_t kOpF64LoadMem;
extern const uint32_t kOpI32StoreMem;
extern const uint32_t kOpI32StoreMem8;
extern const uint32_t kOpI32StoreMem16;
extern const uint32_t kOpI64StoreMem;
extern const uint32_t kOpI64StoreMem8;
extern const uint32_t kOpI64StoreMem16;
extern const uint32_t kOpI64StoreMem32;
extern const uint32_t kOpF32StoreMem;
extern const uint32_t kOpF64StoreMem;
extern const uint32_t kOpS128LoadMem;
extern const uint32_t kOpS128Load8x8S;
extern const uint32_t kOpS128Load32Splat;
extern const uint32_t kOpS128StoreMem;
extern const uint32_t kOpS128And;
extern const uint32_t kOpS128Xor;
extern const uint32_t kOpI16x8Add;
extern const uint32_t kOpI32x4Add;
extern const uint32_t kOpF32x4Add;
extern const uint32_t kOpI8x16Shuffle;
extern const uint32_t kOpI32x4ExtractLane;
extern const uint32_t kOpI16x8SConvertI8x16Low;
extern const uint32_t kOpI32x4ExtMulLowI16x8S;
extern const uint32_t kOpF32Abs;
extern const uint32_t kOpF32Mul;
extern const uint32_t kOpF64Abs;
extern const uint32_t kOpF64Add;
extern const uint32_t kOpF64Mul;
extern const uint32_t kOpI32ConvertI64;
extern const uint32_t kOpI32ReinterpretF32;
extern const uint32_t kOpI64SConvertI32;
extern const uint32_t kOpI64ReinterpretF64;
extern const uint32_t kOpF64SConvertI32;
extern const uint32_t kOpF64SConvertI64;
extern const uint32_t kOpF64ConvertF32;
extern const uint32_t kOpStructNew;
extern const uint32_t kOpStructNewDefault;
extern const uint32_t kOpStructGet;
extern const uint32_t kOpStructGetS;
extern const uint32_t kOpStructGetU;
extern const uint32_t kOpStructSet;
extern const uint32_t kOpArrayNew;
extern const uint32_t kOpArrayNewDefault;
extern const uint32_t kOpArrayNewFixed;
extern const uint32_t kOpArrayGet;
extern const uint32_t kOpArrayGetS;
extern const uint32_t kOpArrayGetU;
extern const uint32_t kOpArraySet;
extern const uint32_t kOpArrayLen;
extern const uint32_t kOpArrayFill;
extern const uint32_t kOpArrayCopy;
extern const uint32_t kOpRefTest;
extern const uint32_t kOpRefTestNull;
extern const uint32_t kOpRefCast;
extern const uint32_t kOpRefCastNull;
extern const uint32_t kOpBrOnCast;
extern const uint32_t kOpBrOnCastFail;
extern const uint32_t kOpAnyConvertExtern;
extern const uint32_t kOpExternConvertAny;
extern const uint32_t kOpRefI31;
extern const uint32_t kOpI31GetS;
extern const uint32_t kOpI31GetU;
extern const uint32_t kOpMemorySize;
extern const uint32_t kOpMemoryGrow;
extern const uint32_t kOpMemoryInit;
extern const uint32_t kOpMemoryCopy;
extern const uint32_t kOpMemoryFill;
extern const uint32_t kOpDataDrop;
extern const uint32_t kOpTableGet;
extern const uint32_t kOpTableSet;
extern const uint32_t kOpTableSize;
extern const uint32_t kOpTableGrow;
extern const uint32_t kOpTableFill;
extern const uint32_t kOpTableInit;
extern const uint32_t kOpTableCopy;
extern const uint32_t kOpElemDrop;
extern const uint32_t kOpAtomicFence;
extern const uint32_t kOpI64Add128;
extern const uint32_t kOpI64Sub128;
extern const uint32_t kOpI64MulWideS;
extern const uint32_t kOpI64MulWideU;
extern const uint32_t kOpArrayNewData;
extern const uint32_t kOpArrayNewElem;
extern const uint32_t kOpArrayInitData;
extern const uint32_t kOpArrayInitElem;
extern const uint32_t kOpStructNewDesc;
extern const uint32_t kOpStructNewDefaultDesc;
extern const uint32_t kOpRefGetDesc;
extern const uint32_t kOpRefCastDescEq;
extern const uint32_t kOpRefCastDescEqNull;
extern const uint32_t kOpBrOnCastDescEq;
extern const uint32_t kOpBrOnCastDescEqFail;
extern const uint32_t kOpRefCastNop;
extern const uint32_t kOpStructAtomicGet;
extern const uint32_t kOpContNew;
extern const uint32_t kOpContBind;
extern const uint32_t kOpResume;
extern const uint32_t kOpResumeThrow;
extern const uint32_t kOpResumeThrowRef;
extern const uint32_t kOpSwitch;
extern const uint32_t kOpStringConst;
extern const uint32_t kOpStringAsWtf8;
extern const uint32_t kOpStringAsWtf16;
extern const uint32_t kOpStringAsIter;
extern const uint32_t kOpStringFromCodePoint;
extern const uint32_t kOpStringEncodeUtf8Array;
extern const uint32_t kOpStringEncodeWtf16Array;
extern const uint32_t kOpStringEncodeLossyUtf8Array;
extern const uint32_t kOpStringEncodeWtf8Array;

// Catch clause kind bytes for `try_table`, defined from V8's `CatchKind`.
extern const uint8_t kCatchKindCatch;
extern const uint8_t kCatchKindCatchRef;
extern const uint8_t kCatchKindCatchAll;
extern const uint8_t kCatchKindCatchAllRef;

// Flag bits for `br_on_cast` and `br_on_cast_fail` immediates.
inline constexpr uint8_t kBrOnCastSrcNullable = 0x01;
inline constexpr uint8_t kBrOnCastResNullable = 0x02;

// Returns true when `opcode` closes or splits an enclosing control frame
// (`else`, `end`, `catch`, `catch_all`, `delegate`).
bool IsFrameSplitOpcode(uint32_t opcode);

// Returns true when `opcode` carries a relative control-depth immediate or
// ends control unconditionally, so wrapping a span that contains it would
// shift labels or change reachability.
bool IsSpanForbiddenOpcode(uint32_t opcode);

// Returns true when `opcode` is a GC or reference-type opcode.
bool IsGcOpcode(uint32_t opcode);

// Decodes a `struct.get*` or `struct.set` instruction into type and field
// indices. Returns false if the bytes do not match `opcode`.
bool DecodeStructFieldInstruction(uint32_t opcode,
                                  std::span<const uint8_t> inst_bytes,
                                  uint32_t* type_index, uint32_t* field_index);

// Encodes a `struct.get*` or `struct.set` instruction.
std::vector<uint8_t> EncodeStructFieldInstruction(uint32_t opcode,
                                                  uint32_t type_index,
                                                  uint32_t field_index);

// Decodes an `array.get*` instruction into its array type index.
bool DecodeArrayTypeInstruction(uint32_t opcode,
                                std::span<const uint8_t> inst_bytes,
                                uint32_t* type_index);

// Encodes an `array.get*` instruction with its array type index.
std::vector<uint8_t> EncodeArrayTypeInstruction(uint32_t opcode,
                                                uint32_t type_index);

// Access classification returned by `DecodeGcAtomicOrWaitInstruction`.
enum class GcAccessKind : uint8_t {
  kNone,
  kStructRead,
  kStructWrite,
  kArrayRead,
  kArrayWrite,
};

// Decodes a `struct.atomic.*`, `array.atomic.*`, `struct.wait` or
// `array.wait` instruction into its target type index, optional struct field
// index, and read/write kind.
GcAccessKind DecodeGcAtomicOrWaitInstruction(
    uint32_t opcode, std::span<const uint8_t> inst_bytes, uint32_t* type_index,
    uint32_t* field_index);

// Decodes the continuation type index immediates of a WasmFX instruction
// (`cont.new`, `cont.bind`, `resume`, `resume_throw`, `resume_throw_ref`,
// `switch`). Sets `*has_second` and `*second_type` only for `cont.bind`.
bool DecodeWasmFxTypeIndices(uint32_t opcode,
                             std::span<const uint8_t> inst_bytes,
                             uint32_t* first_type, bool* has_second,
                             uint32_t* second_type);

// Immediate shape of one opcode in the synthesis tables.
enum class SynthOpKind : uint8_t {
  kZeroImm,
  kSimdShuffle,
  kMemArg,
  kMemArgLane,
};

// One fixed-signature opcode derived from V8's opcode table for synthesis.
struct SynthOpcode {
  uint32_t opcode = 0;
  SynthOpKind kind = SynthOpKind::kZeroImm;
  bool requires_fp16 = false;
  bool is_div_or_rem = false;
  bool is_trapping_trunc = false;
  std::vector<ValueType> params;
  std::vector<ValueType> results;
};

// Returns all fixed-signature value opcodes (`kZeroImm` and `kSimdShuffle`)
// derived from V8's opcode macros.
const std::vector<SynthOpcode>& AllSynthValueOpcodes();

// Returns all memory load opcodes (`kMemArg` and `kMemArgLane`) derived from
// V8's opcode macros.
const std::vector<SynthOpcode>& AllSynthLoadOpcodes();

// Returns all memory store opcodes (`kMemArg` and `kMemArgLane`) derived from
// V8's opcode macros.
const std::vector<SynthOpcode>& AllSynthStoreOpcodes();

// One atomic memory opcode derived from V8's `FOREACH_ATOMIC_OPCODE` macro.
struct SynthAtomicOpcode {
  uint32_t opcode = 0;
  uint32_t access_size_log2 = 0;
  bool is_wait = false;
  bool is_notify = false;
  bool is_store = false;
  std::vector<ValueType> params32;
  std::vector<ValueType> params64;
  std::vector<ValueType> results;
};

// Returns all atomic memory opcodes derived from `FOREACH_ATOMIC_OPCODE`.
const std::vector<SynthAtomicOpcode>& AllSynthAtomicOpcodes();

// One SIMD 1-operand lane opcode derived from `FOREACH_SIMD_1_OPERAND_OPCODE`.
struct SynthSimdLaneOpcode {
  uint32_t opcode = 0;
  ValueType lane_type;
  uint8_t num_lanes = 0;
  bool is_replace = false;
  bool requires_fp16 = false;
};

// Returns all SIMD extract_lane and replace_lane opcodes from V8's macros.
const std::vector<SynthSimdLaneOpcode>& AllSynthSimdLaneOpcodes();

// Immediate kind of one stringref opcode in the synthesis table.
enum class StringRefImmKind : uint8_t {
  kNone,
  kMemory,
  kStringConst,
};

// Element type of a packed array operand for stringref array opcodes.
enum class StringRefArrayKind : uint8_t {
  kNone,
  kI8,
  kI16,
};

// One stringref opcode derived from V8's opcode table for synthesis.
struct SynthStringRefOpcode {
  uint32_t opcode = 0;
  StringRefImmKind imm = StringRefImmKind::kNone;
  StringRefArrayKind array_kind = StringRefArrayKind::kNone;
  bool array_write = false;
  bool is_trapping_utf8 = false;
  bool nullable_result = false;
  bool produces_two_i32 = false;
  // Index in `params` that carries the memory address (`i32` or `i64`), or -1
  // when `imm != kMemory`.
  int8_t mem_addr_param_index = -1;
  int8_t array_param_index = -1;
  std::vector<ValueType> params;
  std::vector<ValueType> results;
};

// Returns the stringref opcodes (`0xfb80..0xfbb8`).
const std::vector<SynthStringRefOpcode>& AllSynthStringRefOpcodes();

// Appends the wire encoding of a reference heap type for `ref.null`.
// Returns false when `type` is not an encodable non-shared reference type.
// When `allow_extended` is true, also encodes `shared` abstract heap types and
// `cont` / `waitqueue` / `stringview` heap types.
bool EncodeHeapType(ValueType type, std::vector<uint8_t>* out,
                    bool allow_extended = false);

// Appends the wire encoding of a value type for typed `select`, locals,
// globals and signatures. Returns false when `type` is not encodable.
// When `allow_extended` is true, also allows `shared` abstract refs and
// experimental `cont` / `waitqueue` reference types.
bool EncodeValueType(ValueType type, std::vector<uint8_t>* out,
                     bool allow_extended = false);

// Appends the wire encoding of a struct or array storage type (`i8`, `i16`, or
// any encodable value type). Returns false when `type` is not encodable.
bool EncodeStorageType(ValueType type, std::vector<uint8_t>* out,
                       bool allow_extended = false);

// Decodes one WebAssembly heap type, value type or storage type starting at
// `*pos` and advances `*pos` on success.
bool DecodeHeapType(std::span<const uint8_t> bytes, size_t* pos,
                    ValueType* out);
bool DecodeValueType(std::span<const uint8_t> bytes, size_t* pos,
                     ValueType* out);
bool DecodeStorageType(std::span<const uint8_t> bytes, size_t* pos,
                       ValueType* out);

// Walks one constant expression starting at `*pos` through its terminating
// `end` byte (`0x0b`) using V8's `OpcodeLength` and advances `*pos` past it.
bool SkipConstExpr(std::span<const uint8_t> bytes, size_t* pos);

// References and constant literal classification extracted from one Wasm
// constant expression (including trailing `end`).
struct ConstExprRefs {
  std::vector<uint32_t> globals;
  std::vector<uint32_t> funcs;
  std::vector<uint32_t> types;
  std::vector<uint32_t> default_alloc_types;
  bool is_i32_const = false;
  int32_t i32_value = 0;
  bool is_i64_const = false;
  int64_t i64_value = 0;
  bool is_single_op = false;
  uint32_t single_opcode = 0;
  ValueType ref_null_type;
  uint32_t single_index = 0;
};

// Scans one encoded Wasm constant expression in `expr_bytes` (up to its
// top-level `end` opcode) and records referenced indices and single-op form.
bool ScanConstExpr(std::span<const uint8_t> expr_bytes, ConstExprRefs* out);

// Scans a constant expression byte range and appends referenced function,
// global, and type indices.
bool ScanConstExprRefs(std::span<const uint8_t> expr_bytes,
                       std::vector<uint32_t>* out_funcs,
                       std::vector<uint32_t>* out_globals,
                       std::vector<uint32_t>* out_types);

// Minimal decoded instruction record for scanning unreached function body gaps.
struct RawInstructionRef {
  uint32_t offset = 0;
  uint32_t length = 0;
  uint32_t opcode = 0;
};

// Scans `[start_offset, start_offset + size)` in `wire_bytes` using V8's
// instruction length decoder and appends decoded instruction headers to `out`.
bool ScanRawInstructions(std::span<const uint8_t> wire_bytes,
                         uint32_t start_offset, uint32_t size,
                         std::vector<RawInstructionRef>* out);

// Instruction taking a single heap-type immediate (`ref.null`, `ref.test*`,
// `ref.cast*`).
struct HeapTypeInstruction {
  uint32_t opcode = 0;
  ValueType target;
};

bool DecodeHeapTypeInstruction(uint32_t opcode,
                               std::span<const uint8_t> inst_bytes,
                               HeapTypeInstruction* out);
bool EncodeHeapTypeInstruction(const HeapTypeInstruction& inst,
                               std::vector<uint8_t>* out,
                               bool allow_extended = false);

// Instruction taking `br_on_cast*` label depth, src heap type, and target heap
// type. Wire flags derive from `src_type.nullable` and `target_type.nullable`.
struct BrOnCastInstruction {
  uint32_t opcode = 0;
  uint32_t label_depth = 0;
  ValueType src_type;
  ValueType target_type;
};

bool DecodeBrOnCastInstruction(uint32_t opcode,
                               std::span<const uint8_t> inst_bytes,
                               BrOnCastInstruction* out);
bool EncodeBrOnCastInstruction(const BrOnCastInstruction& inst,
                               std::vector<uint8_t>* out,
                               bool allow_extended = false);

// Instruction taking one type index immediate (`struct.new*`, `array.new`,
// `array.new_default`, `array.get*`, `array.set`, `array.fill`, `call_ref` and
// `return_call_ref`).
// Also covers two-immediate opcodes starting with a type index
// (`call_indirect`, `return_call_indirect`, `array.new_fixed`,
// `array.new_data`, `array.new_elem`, `array.copy`, `array.init_data` and
// `array.init_elem`).
struct TypeIndexInstruction {
  uint32_t opcode = 0;
  uint32_t type_index = 0;
  bool has_second_index = false;
  uint32_t second_index = 0;
};

bool DecodeTypeIndexInstruction(uint32_t opcode,
                                std::span<const uint8_t> inst_bytes,
                                TypeIndexInstruction* out);
std::vector<uint8_t> EncodeTypeIndexInstruction(
    const TypeIndexInstruction& inst);

// Decoded block type immediate after a 1-byte block-opening opcode
// (`block`, `loop`, `if`, `try`, `try_table`).
struct BlockTypeImmediate {
  bool is_sig_index = false;
  uint32_t sig_index = 0;
  ValueType single_type;
  uint32_t imm_length = 0;
};

bool DecodeBlockTypeImmediate(std::span<const uint8_t> inst_bytes,
                              BlockTypeImmediate* out);
bool EncodeBlockTypeImmediate(const BlockTypeImmediate& imm,
                              std::vector<uint8_t>* out);

// Appends the single-byte block type for `type` (or `kVoid`).
// Returns false when `type` needs a type-section index.
bool EncodeBlockType(ValueType type, std::vector<uint8_t>* out);

// Appends a block type for `(params) -> (results)`, using a single byte when
// possible or an `s33` function type index from `analysis.types` otherwise.
// Returns false when no encoding exists in `analysis`.
bool EncodeModuleBlockType(const ModuleAnalysis& analysis,
                           std::span<const ValueType> params,
                           std::span<const ValueType> results,
                           std::vector<uint8_t>* out);

// Returns true for opcodes that close or switch a control block (`else`,
// `catch`, `catch_all`, `delegate`, `end`).
bool IsBlockBoundaryOpcode(uint32_t opcode);

// Returns true for `i32.const`, `i64.const`, `f32.const`, `f64.const`, and
// `v128.const`.
bool IsConstOpcode(uint32_t opcode);

// Returns the minimal zero wire encoding for a constant opcode, or empty when
// `opcode` is not a numeric or `v128` constant.
std::vector<uint8_t> ZeroConstBytes(uint32_t opcode);

// Returns all opcode classes computed once from V8's opcode table.
const std::vector<OpcodeClass>& AllOpcodeClasses();

// Returns the opcode class for `opcode`, or `nullptr` if `opcode` has no
// fixed signature or takes an immediate.
const OpcodeClass* OpcodeClassFor(uint32_t opcode);

// Returns the static mnemonic name for `opcode` from V8's opcode table.
const char* OpcodeName(uint32_t opcode);

// Encodes `opcode` (without immediates) to its WebAssembly wire bytes.
std::vector<uint8_t> EncodeOpcode(uint32_t opcode);

// Queries V8's opcode table for the fixed signature of `opcode`.
// Returns false when `opcode` has no fixed signature.
bool FixedOpcodeSignature(uint32_t opcode, std::vector<ValueType>* params,
                          std::vector<ValueType>* results);
// Returns the parameter count of `opcode`'s fixed signature, or -1 if none.
int FixedOpcodeParamCount(uint32_t opcode);

// Returns true when V8's `OpcodeLength` reports zero immediate bytes for
// `opcode`.
bool OpcodeHasNoImmediates(uint32_t opcode);

// Returns true when `opcode` requires `--wasm-fp16`.
bool OpcodeRequiresFp16(uint32_t opcode);

// Decoded fields of a load, store, SIMD memory, or atomic memory instruction.
struct MemArgInstruction {
  // Original opcode prefix bytes (1 to 3 bytes).
  std::vector<uint8_t> opcode_bytes;
  uint32_t align_log2 = 0;
  uint32_t mem_index = 0;
  uint64_t offset = 0;
  bool has_mem_index = false;
  bool has_memory_order = false;
  uint8_t memory_order = 0;
  bool has_lane = false;
  uint8_t lane = 0;
};

// Returns true when `opcode` takes a WebAssembly `memarg` immediate.
bool IsMemArgOpcode(uint32_t opcode);

// Sets `*max_align_log2` to the largest alignment exponent valid for `opcode`,
// and sets `*fixed_align` when V8 requires the alignment exponent to equal
// `*max_align_log2`. Returns false when `opcode` is not a `memarg` opcode.
bool MemArgAlignmentInfo(uint32_t opcode, uint32_t* max_align_log2,
                         bool* fixed_align);

// Decodes one `memarg` instruction from its full instruction wire bytes.
bool DecodeMemArgInstruction(uint32_t opcode,
                             std::span<const uint8_t> inst_bytes,
                             MemArgInstruction* out);

// Encodes a `MemArgInstruction` back to WebAssembly wire bytes.
std::vector<uint8_t> EncodeMemArgInstruction(const MemArgInstruction& inst);

// Metadata for one WebAssembly opcode from V8's opcode table.
struct OpcodeInfo {
  uint32_t opcode = 0;
  const char* name = "";
  const char* proposal = "";
  const char* flag = "";
};

// One V8 opcode intentionally not emitted by the synthesizer, with a reason.
struct ExcludedSynthOpcode {
  uint32_t opcode = 0;
  const char* reason = "";
};

// Returns every opcode in V8's `FOREACH_OPCODE` table in deterministic order,
// tagged with its proposal and enabling flag in `presets/wasm.json`.
const std::vector<OpcodeInfo>& AllV8Opcodes();

// Returns every V8 opcode intentionally excluded from the synthesizer, each
// paired with the reason for excluding it.
const std::vector<ExcludedSynthOpcode>& AllExcludedSynthOpcodes();

// Returns every V8 opcode in `AllV8Opcodes()` by its full opcode value, or
// nullptr if `opcode` is not in the table.
const OpcodeInfo* FindOpcodeInfo(uint32_t opcode);

// Returns the semantic opcode family name for `opcode` (such as "control",
// "memory", "gc_structs", or "simd"). Always returns a non-null string.
const char* OpcodeFamilyName(uint32_t opcode);

// Returns the fixed list of semantic opcode family names in display order.
const std::vector<const char*>& AllOpcodeFamilies();

// Decodes `bytes` with V8's module and instruction decoders and counts every
// instruction opcode inside defined function bodies. Adds instruction counts
// into `*counts` and adds 1 to `*module_hits` for each distinct opcode in this
// module. Returns false with `*error` set when decoding fails.
bool CountModuleOpcodes(std::span<const uint8_t> bytes,
                        std::unordered_map<uint32_t, uint64_t>* counts,
                        std::unordered_map<uint32_t, uint64_t>* module_hits,
                        std::string* error = nullptr);

}  // namespace wasm
}  // namespace redline

#endif  // V8_EXPERIMENTAL_REDLINE_WASM_OPCODES_H_
