// Copyright 2015 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/wasm/function-body-decoder.h"

#include <sstream>

#include "src/flags/flags.h"
#include "src/utils/ostreams.h"
#include "src/wasm/canonical-types.h"
#include "src/wasm/function-body-decoder-impl.h"
#include "src/wasm/leb-helper.h"
#include "src/wasm/local-decl-encoder.h"
#include "src/wasm/wasm-limits.h"
#include "src/wasm/wasm-module.h"
#include "src/wasm/wasm-opcodes-inl.h"
#include "src/wasm/wasm-subtyping.h"
#include "src/zone/zone.h"
#include "test/common/flag-utils.h"
#include "test/common/wasm/flag-utils.h"
#include "test/common/wasm/test-signatures.h"
#include "test/common/wasm/wasm-macro-gen.h"
#include "test/unittests/test-utils.h"
#include "testing/gmock-support.h"

namespace v8::internal::wasm {

#define B1(a) WASM_BLOCK(a)
#define B2(a, b) WASM_BLOCK(a, b)
#define B3(a, b, c) WASM_BLOCK(a, b, c)

#define WASM_IF_OP kExprIf, kVoidCode
#define WASM_LOOP_OP kExprLoop, kVoidCode

#define EXPECT_OK(result)                                        \
  do {                                                           \
    if (!result.ok()) {                                          \
      GTEST_NONFATAL_FAILURE_(result.error().message().c_str()); \
      return;                                                    \
    }                                                            \
  } while (false)

static const uint8_t kCodeGetLocal0[] = {kExprLocalGet, 0};
static const uint8_t kCodeGetLocal1[] = {kExprLocalGet, 1};
static const uint8_t kCodeSetLocal0[] = {WASM_LOCAL_SET(0, WASM_ZERO)};
static const uint8_t kCodeTeeLocal0[] = {WASM_LOCAL_TEE(0, WASM_ZERO)};

static const ValueType kValueTypes[] = {kWasmI32, kWasmI64, kWasmF32, kWasmF64,
                                        kWasmExternRef};
static const MachineType machineTypes[] = {
    MachineType::Int8(),   MachineType::Uint8(),  MachineType::Int16(),
    MachineType::Uint16(), MachineType::Int32(),  MachineType::Uint32(),
    MachineType::Int64(),  MachineType::Uint64(), MachineType::Float32(),
    MachineType::Float64()};

static const WasmOpcode kInt32BinopOpcodes[] = {
    kExprI32Add,  kExprI32Sub,  kExprI32Mul,  kExprI32DivS, kExprI32DivU,
    kExprI32RemS, kExprI32RemU, kExprI32And,  kExprI32Ior,  kExprI32Xor,
    kExprI32Shl,  kExprI32ShrU, kExprI32ShrS, kExprI32Eq,   kExprI32LtS,
    kExprI32LeS,  kExprI32LtU,  kExprI32LeU};

#define WASM_BRV_IF_ZERO(depth, val) \
  val, WASM_ZERO, kExprBrIf, static_cast<uint8_t>(depth)

constexpr size_t kMaxByteSizedLeb128 = 127;

HeapType FuncHeapType(ModuleTypeIndex index) {
  return HeapType::Index(index, SharedFlag{false}, RefTypeKind::kFunction);
}

HeapType ContHeapType(ModuleTypeIndex index) {
  return HeapType::Index(index, SharedFlag{false}, RefTypeKind::kCont);
}

using F = std::pair<ValueType, bool>;

// Used to construct fixed-size signatures: MakeSig::Returns(...).Params(...);
using MakeSig = FixedSizeSignature<ValueType>;

// A helper for tests that require a module environment for functions,
// globals, or memories.
class TestModuleBuilder {
 public:
  explicit TestModuleBuilder() { mod.num_defined_functions = 1; }
  uint8_t AddGlobal(ValueType type, bool mutability = true) {
    // TODO(14616): Extend this to shared globals.
    mod.globals.push_back(
        {type, mutability, {}, {0}, SharedFlag{false}, false, false});
    CHECK_LE(mod.globals.size(), kMaxByteSizedLeb128);
    return static_cast<uint8_t>(mod.globals.size() - 1);
  }
  ModuleTypeIndex AddSignature(const FunctionSig* sig,
                               ModuleTypeIndex supertype = kNoSuperType) {
    const bool is_final = true;
    mod.AddSignatureForTesting(sig, supertype, is_final, SharedFlag{false});
    CHECK_LE(mod.types.size(), kMaxByteSizedLeb128);
    GetTypeCanonicalizer()->AddRecursiveSingletonGroup(module());
    return ModuleTypeIndex{static_cast<uint8_t>(mod.types.size() - 1)};
  }
  ModuleTypeIndex AddCont(const FunctionSig* sig) {
    const bool is_final = true;
    ModuleTypeIndex funIndex = AddSignature(sig);
    mod.AddContTypeForTesting(mod.signature_storage.New<ContType>(funIndex),
                              kNoSuperType, is_final, SharedFlag{false});
    GetTypeCanonicalizer()->AddRecursiveSingletonGroup(module());
    return ModuleTypeIndex{static_cast<uint8_t>(mod.types.size() - 1)};
  }
  uint8_t AddFunction(const FunctionSig* sig, bool declared_for_ref = true) {
    ModuleTypeIndex sig_index = AddSignature(sig);
    return AddFunctionImpl(sig, sig_index, declared_for_ref);
  }
  uint8_t AddFunction(ModuleTypeIndex sig_index, bool declared_for_ref = true) {
    DCHECK(mod.has_signature(sig_index));
    return AddFunctionImpl(mod.type(sig_index).function_sig, sig_index,
                           declared_for_ref);
  }
  uint8_t AddImport(const FunctionSig* sig) {
    uint8_t result = AddFunction(sig);
    mod.functions[result].imported = true;
    return result;
  }
  uint8_t AddTag(WasmTagSig* sig) {
    mod.tags.emplace_back(sig, AddSignature(sig));
    CHECK_LE(mod.types.size(), kMaxByteSizedLeb128);
    return static_cast<uint8_t>(mod.tags.size() - 1);
  }

  uint8_t AddTable(ValueType type, uint32_t initial_size, bool has_maximum_size,
                   uint32_t maximum_size,
                   AddressType address_type = AddressType::kI32) {
    CHECK(type.is_ref());
    mod.tables.emplace_back();
    WasmTable& table = mod.tables.back();
    table.type = type;
    table.initial_size = initial_size;
    table.has_maximum_size = has_maximum_size;
    table.maximum_size = maximum_size;
    table.address_type = address_type;
    return static_cast<uint8_t>(mod.tables.size() - 1);
  }

  HeapType AddStruct(std::initializer_list<F> fields,
                     ModuleTypeIndex supertype = kNoSuperType,
                     SharedFlag is_shared = SharedFlag{false}) {
    StructType::Builder<WasmModuleSignatureStorage> type_builder(
        &mod.signature_storage, static_cast<uint32_t>(fields.size()), false,
        is_shared);
    for (F field : fields) {
      type_builder.AddField(field.first, field.second);
    }
    const bool is_final = true;
    mod.AddStructTypeForTesting(type_builder.Build(), supertype, is_final,
                                is_shared);
    GetTypeCanonicalizer()->AddRecursiveSingletonGroup(module());
    ModuleTypeIndex index{static_cast<uint8_t>(mod.types.size() - 1)};
    return HeapType::Index(index, is_shared, RefTypeKind::kStruct);
  }
  HeapType AddStruct(std::initializer_list<F> fields, HeapType supertype) {
    return AddStruct(fields, supertype.ref_index());
  }

  HeapType AddArray(ValueType type, bool mutability,
                    SharedFlag is_shared = SharedFlag{false}) {
    ArrayType* array =
        mod.signature_storage.New<ArrayType>(type, mutability, is_shared);
    const bool is_final = true;
    mod.AddArrayTypeForTesting(array, kNoSuperType, is_final, is_shared);
    GetTypeCanonicalizer()->AddRecursiveSingletonGroup(module());
    ModuleTypeIndex index{static_cast<uint8_t>(mod.types.size() - 1)};
    return HeapType::Index(index, is_shared, RefTypeKind::kArray);
  }

  uint8_t AddMemory(AddressType address_type = AddressType::kI32) {
    mod.memories.push_back(WasmMemory{.initial_pages = 1,
                                      .maximum_pages = 100,
                                      .address_type = address_type});
    CHECK_GE(kMaxUInt8, mod.memories.size());
    return static_cast<uint8_t>(mod.memories.size() - 1);
  }

  uint8_t AddTable(wasm::ValueType type,
                   AddressType address_type = AddressType::kI32) {
    mod.tables.push_back(WasmTable{.type = type, .address_type = address_type});
    CHECK_GE(kMaxUInt8, mod.tables.size());
    return static_cast<uint8_t>(mod.tables.size() - 1);
  }

  uint8_t AddPassiveElementSegment(wasm::ValueType type) {
    // TODO(14616): Extend this to shared segments.
    mod.elem_segments.emplace_back(WasmElemSegment::kStatusPassive,
                                   SharedFlag{false}, type,
                                   WasmElemSegment::kExpressionElements, 0, 0);
    return static_cast<uint8_t>(mod.elem_segments.size() - 1);
  }

  uint8_t AddDeclarativeElementSegment() {
    // TODO(14616): Extend this to shared segments.
    mod.elem_segments.emplace_back(WasmElemSegment::kStatusDeclarative,
                                   SharedFlag{false}, kWasmFuncRef,
                                   WasmElemSegment::kExpressionElements, 0, 0);
    return static_cast<uint8_t>(mod.elem_segments.size() - 1);
  }

  // Set the number of data segments as declared by the DataCount section.
  void SetDataSegmentCount(uint32_t data_segment_count) {
    // The Data section occurs after the Code section, so we don't need to
    // update mod.data_segments, as it is always empty.
    mod.num_declared_data_segments = data_segment_count;
  }

  WasmModule* module() { return &mod; }

 private:
  uint8_t AddFunctionImpl(const FunctionSig* sig, ModuleTypeIndex sig_index,
                          bool declared_for_ref) {
    mod.functions.push_back(WasmFunction{
        .sig = sig,
        .func_index = static_cast<uint32_t>(mod.functions.size()),
        .sig_index = sig_index,
        .declared_for_ref = declared_for_ref,
    });
    CHECK_LE(mod.functions.size(), kMaxByteSizedLeb128);
    return static_cast<uint8_t>(mod.functions.size() - 1);
  }

  WasmModule mod;
};

template <class BaseTest>
class FunctionBodyDecoderTestBase : public WithZoneMixin<BaseTest> {
 public:
  using LocalsDecl = std::pair<uint32_t, ValueType>;
  // All features are disabled by default and must be activated with
  // a WASM_FEATURE_SCOPE in individual tests.
  WasmEnabledFeatures enabled_features_ = WasmEnabledFeatures::None();

  TestModuleBuilder builder;
  WasmModule* module = builder.module();
  LocalDeclEncoder local_decls{this->zone()};

  void AddLocals(ValueType type, uint32_t count) {
    local_decls.AddLocals(count, type);
  }

  enum AppendEnd : bool { kAppendEnd, kOmitEnd };

  base::Vector<const uint8_t> PrepareBytecode(base::Vector<const uint8_t> code,
                                              AppendEnd append_end) {
    size_t locals_size = local_decls.Size();
    size_t total_size =
        code.size() + locals_size + (append_end == kAppendEnd ? 1 : 0);
    uint8_t* buffer = this->zone()->template AllocateArray<uint8_t>(total_size);
    // Prepend the local decls to the code.
    local_decls.Emit(buffer);
    // Emit the code.
    if (code.size() > 0) {
      memcpy(buffer + locals_size, code.begin(), code.size());
    }
    if (append_end == kAppendEnd) {
      // Append an extra end opcode.
      buffer[total_size - 1] = kExprEnd;
    }

    return {buffer, total_size};
  }

  template <size_t N>
  base::Vector<const uint8_t> CodeToVector(const uint8_t (&code)[N]) {
    return base::ArrayVector(code);
  }

  base::Vector<const uint8_t> CodeToVector(
      const std::initializer_list<const uint8_t>& code) {
    return base::VectorOf(&*code.begin(), code.size());
  }

  base::Vector<const uint8_t> CodeToVector(base::Vector<const uint8_t> vec) {
    return vec;
  }

  // Prepends local variable declarations and renders nice error messages for
  // verification failures.
  template <typename Code = std::initializer_list<const uint8_t>>
  void Validate(bool expected_success, const FunctionSig* sig, Code&& raw_code,
                AppendEnd append_end = kAppendEnd,
                const char* message = nullptr) {
    base::Vector<const uint8_t> code =
        PrepareBytecode(CodeToVector(std::forward<Code>(raw_code)), append_end);

    // Validate the code.
    FunctionBody body(sig, 0, code.begin(), code.end());
    WasmDetectedFeatures unused_detected_features;
    DecodeResult result =
        ValidateFunctionBody(this->zone(), enabled_features_, module,
                             &unused_detected_features, body);

    std::ostringstream str;
    if (result.failed()) {
      str << "Verification failed: pc = +" << result.error().offset()
          << ", msg = " << result.error().message();
    } else {
      str << "Verification succeeded, expected failure";
    }
    EXPECT_EQ(result.ok(), expected_success) << str.str();
    if (result.failed() && message) {
      EXPECT_THAT(result.error().message(), ::testing::HasSubstr(message));
    }
  }

  template <typename Code = std::initializer_list<const uint8_t>>
  void ExpectValidates(const FunctionSig* sig, Code&& raw_code,
                       AppendEnd append_end = kAppendEnd,
                       const char* message = nullptr) {
    Validate(true, sig, std::forward<Code>(raw_code), append_end, message);
  }

  template <typename Code = std::initializer_list<const uint8_t>>
  void ExpectFailure(const FunctionSig* sig, Code&& raw_code,
                     AppendEnd append_end = kAppendEnd,
                     const char* message = nullptr) {
    Validate(false, sig, std::forward<Code>(raw_code), append_end, message);
  }

  void TestBinop(WasmOpcode opcode, const FunctionSig* success) {
    // op(local[0], local[1])
    uint8_t code[] = {WASM_BINOP(opcode, WASM_LOCAL_GET(0), WASM_LOCAL_GET(1))};
    ExpectValidates(success, code);

    // Try all combinations of return and parameter types.
    for (size_t i = 0; i < arraysize(kValueTypes); i++) {
      for (size_t j = 0; j < arraysize(kValueTypes); j++) {
        for (size_t k = 0; k < arraysize(kValueTypes); k++) {
          ValueType types[] = {kValueTypes[i], kValueTypes[j], kValueTypes[k]};
          if (types[0] != success->GetReturn(0) ||
              types[1] != success->GetParam(0) ||
              types[2] != success->GetParam(1)) {
            // Test signature mismatch.
            FunctionSig sig(1, 2, types);
            ExpectFailure(&sig, code);
          }
        }
      }
    }
  }

  void TestUnop(WasmOpcode opcode, const FunctionSig* success) {
    TestUnop(opcode, success->GetReturn(), success->GetParam(0));
  }

  void TestUnop(WasmOpcode opcode, ValueType ret_type, ValueType param_type) {
    // Return(op(local[0]))
    uint8_t code[] = {WASM_UNOP(opcode, WASM_LOCAL_GET(0))};
    {
      ValueType types[] = {ret_type, param_type};
      FunctionSig sig(1, 1, types);
      ExpectValidates(&sig, code);
    }

    // Try all combinations of return and parameter types.
    for (size_t i = 0; i < arraysize(kValueTypes); i++) {
      for (size_t j = 0; j < arraysize(kValueTypes); j++) {
        ValueType types[] = {kValueTypes[i], kValueTypes[j]};
        if (types[0] != ret_type || types[1] != param_type) {
          // Test signature mismatch.
          FunctionSig sig(1, 1, types);
          ExpectFailure(&sig, code);
        }
      }
    }
  }
};

using FunctionBodyDecoderTest = FunctionBodyDecoderTestBase<TestWithPlatform>;

TEST_F(FunctionBodyDecoderTest, Int32Const1) {
  uint8_t code[] = {kExprI32Const, 0};
  for (int i = -64; i <= 63; i++) {
    code[1] = static_cast<uint8_t>(i & 0x7F);
    ExpectValidates(TestSignatures::i_i(), code);
  }
}

TEST_F(FunctionBodyDecoderTest, RefFunc) {
  builder.AddFunction(TestSignatures::v_ii());
  builder.AddFunction(TestSignatures::ii_v());
  ExpectValidates(TestSignatures::c_v(), {kExprRefFunc, 1});
}

TEST_F(FunctionBodyDecoderTest, EmptyFunction) {
  ExpectValidates(TestSignatures::v_v(), {});
  ExpectFailure(TestSignatures::i_i(), {});
}

TEST_F(FunctionBodyDecoderTest, IncompleteIf1) {
  uint8_t code[] = {kExprIf};
  ExpectFailure(TestSignatures::v_v(), code);
  ExpectFailure(TestSignatures::i_i(), code);
}

TEST_F(FunctionBodyDecoderTest, Int32Const_fallthru) {
  ExpectValidates(TestSignatures::i_i(), {WASM_I32V_1(0)});
}

TEST_F(FunctionBodyDecoderTest, Int32Const_fallthru2) {
  ExpectFailure(TestSignatures::i_i(), {WASM_I32V_1(0), WASM_I32V_1(1)});
}

TEST_F(FunctionBodyDecoderTest, Int32Const) {
  const int kInc = 4498211;
  for (int32_t i = kMinInt; i < kMaxInt - kInc; i = i + kInc) {
    // TODO(binji): expand test for other sized int32s; 1 through 5 bytes.
    ExpectValidates(TestSignatures::i_i(), {WASM_I32V(i)});
  }
}

TEST_F(FunctionBodyDecoderTest, Int64Const) {
  const int kInc = 4498211;
  for (int32_t i = kMinInt; i < kMaxInt - kInc; i = i + kInc) {
    ExpectValidates(TestSignatures::l_l(),
                    {WASM_I64V((static_cast<uint64_t>(i) << 32) | i)});
  }
}

TEST_F(FunctionBodyDecoderTest, Float32Const) {
  uint8_t code[] = {kExprF32Const, 0, 0, 0, 0};
  Address ptr = reinterpret_cast<Address>(code + 1);
  for (int i = 0; i < 30; i++) {
    base::WriteLittleEndianValue<float>(ptr, i * -7.75f);
    ExpectValidates(TestSignatures::f_ff(), code);
  }
}

TEST_F(FunctionBodyDecoderTest, Float64Const) {
  uint8_t code[] = {kExprF64Const, 0, 0, 0, 0, 0, 0, 0, 0};
  Address ptr = reinterpret_cast<Address>(code + 1);
  for (int i = 0; i < 30; i++) {
    base::WriteLittleEndianValue<double>(ptr, i * 33.45);
    ExpectValidates(TestSignatures::d_dd(), code);
  }
}

TEST_F(FunctionBodyDecoderTest, Int32Const_off_end) {
  uint8_t code[] = {kExprI32Const, 0xAA, 0xBB, 0xCC, 0x44};

  for (size_t size = 1; size <= 4; ++size) {
    ExpectFailure(TestSignatures::i_i(), base::VectorOf(code, size),
                  kAppendEnd);
    // Should also fail without the trailing 'end' opcode.
    ExpectFailure(TestSignatures::i_i(), base::VectorOf(code, size), kOmitEnd);
  }
}

TEST_F(FunctionBodyDecoderTest, GetLocal0_param) {
  ExpectValidates(TestSignatures::i_i(), kCodeGetLocal0);
}

TEST_F(FunctionBodyDecoderTest, GetLocal0_local) {
  AddLocals(kWasmI32, 1);
  ExpectValidates(TestSignatures::i_v(), kCodeGetLocal0);
}

TEST_F(FunctionBodyDecoderTest, TooManyLocals) {
  AddLocals(kWasmI32, 4034986500);
  ExpectFailure(TestSignatures::i_v(), kCodeGetLocal0);
}

TEST_F(FunctionBodyDecoderTest, GetLocal0_param_n) {
  for (const FunctionSig* sig : {TestSignatures::i_i(), TestSignatures::i_ii(),
                                 TestSignatures::i_iii()}) {
    ExpectValidates(sig, kCodeGetLocal0);
  }
}

TEST_F(FunctionBodyDecoderTest, GetLocalN_local) {
  for (uint8_t i = 1; i < 8; i++) {
    AddLocals(kWasmI32, 1);
    for (uint8_t j = 0; j < i; j++) {
      ExpectValidates(TestSignatures::i_v(), {kExprLocalGet, j});
    }
  }
}

TEST_F(FunctionBodyDecoderTest, GetLocal0_fail_no_params) {
  ExpectFailure(TestSignatures::i_v(), kCodeGetLocal0);
}

TEST_F(FunctionBodyDecoderTest, GetLocal1_fail_no_locals) {
  ExpectFailure(TestSignatures::i_i(), kCodeGetLocal1);
}

TEST_F(FunctionBodyDecoderTest, GetLocal_off_end) {
  ExpectFailure(TestSignatures::i_i(), {kExprLocalGet});
}

TEST_F(FunctionBodyDecoderTest, NumLocalBelowLimit) {
  AddLocals(kWasmI32, kV8MaxWasmFunctionLocals - 1);
  ExpectValidates(TestSignatures::v_v(), {WASM_NOP});
}

TEST_F(FunctionBodyDecoderTest, NumLocalAtLimit) {
  AddLocals(kWasmI32, kV8MaxWasmFunctionLocals);
  ExpectValidates(TestSignatures::v_v(), {WASM_NOP});
}

TEST_F(FunctionBodyDecoderTest, NumLocalAboveLimit) {
  AddLocals(kWasmI32, kV8MaxWasmFunctionLocals + 1);
  ExpectFailure(TestSignatures::v_v(), {WASM_NOP});
}

TEST_F(FunctionBodyDecoderTest, GetLocal_varint) {
  const int kMaxLocals = kV8MaxWasmFunctionLocals - 1;
  AddLocals(kWasmI32, kMaxLocals);

  ExpectValidates(TestSignatures::i_i(), {kExprLocalGet, U32V_1(66)});
  ExpectValidates(TestSignatures::i_i(), {kExprLocalGet, U32V_2(7777)});
  ExpectValidates(TestSignatures::i_i(), {kExprLocalGet, U32V_3(8888)});
  ExpectValidates(TestSignatures::i_i(), {kExprLocalGet, U32V_4(9999)});

  ExpectValidates(TestSignatures::i_i(),
                  {kExprLocalGet, U32V_5(kMaxLocals - 1)});

  ExpectFailure(TestSignatures::i_i(),
                {kExprLocalGet, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF});

  ExpectValidates(TestSignatures::i_i(),
                  {kExprLocalGet, U32V_4(kMaxLocals - 1)});
  ExpectValidates(TestSignatures::i_i(), {kExprLocalGet, U32V_4(kMaxLocals)});
  ExpectFailure(TestSignatures::i_i(), {kExprLocalGet, U32V_4(kMaxLocals + 1)});

  ExpectFailure(TestSignatures::i_v(), {kExprLocalGet, U32V_4(kMaxLocals)});
  ExpectFailure(TestSignatures::i_v(), {kExprLocalGet, U32V_4(kMaxLocals + 1)});
}

TEST_F(FunctionBodyDecoderTest, GetLocal_toomany) {
  AddLocals(kWasmI32, kV8MaxWasmFunctionLocals - 100);
  AddLocals(kWasmI32, 100);

  ExpectValidates(TestSignatures::i_v(), {kExprLocalGet, U32V_1(66)});
  ExpectFailure(TestSignatures::i_i(), {kExprLocalGet, U32V_1(66)});
}

TEST_F(FunctionBodyDecoderTest, Binops_off_end) {
  uint8_t code1[] = {0};  // [opcode]
  for (size_t i = 0; i < arraysize(kInt32BinopOpcodes); i++) {
    code1[0] = kInt32BinopOpcodes[i];
    ExpectFailure(TestSignatures::i_i(), code1);
  }

  uint8_t code3[] = {kExprLocalGet, 0, 0};  // [expr] [opcode]
  for (size_t i = 0; i < arraysize(kInt32BinopOpcodes); i++) {
    code3[2] = kInt32BinopOpcodes[i];
    ExpectFailure(TestSignatures::i_i(), code3);
  }

  uint8_t code4[] = {kExprLocalGet, 0, 0, 0};  // [expr] [opcode] [opcode]
  for (size_t i = 0; i < arraysize(kInt32BinopOpcodes); i++) {
    code4[2] = kInt32BinopOpcodes[i];
    code4[3] = kInt32BinopOpcodes[i];
    ExpectFailure(TestSignatures::i_i(), code4);
  }
}

TEST_F(FunctionBodyDecoderTest, BinopsAcrossBlock1) {
  ExpectFailure(TestSignatures::i_i(), {WASM_ZERO, kExprBlock, kI32Code,
                                        WASM_ZERO, kExprI32Add, kExprEnd});
}

TEST_F(FunctionBodyDecoderTest, BinopsAcrossBlock2) {
  ExpectFailure(TestSignatures::i_i(), {WASM_ZERO, WASM_ZERO, kExprBlock,
                                        kI32Code, kExprI32Add, kExprEnd});
}

TEST_F(FunctionBodyDecoderTest, BinopsAcrossBlock3) {
  ExpectFailure(TestSignatures::i_i(),
                {WASM_ZERO, WASM_ZERO, kExprIf, kI32Code, kExprI32Add,
                 kExprElse, kExprI32Add, kExprEnd});
}

TEST_F(FunctionBodyDecoderTest, Nop) {
  ExpectValidates(TestSignatures::v_v(), {kExprNop});
}

TEST_F(FunctionBodyDecoderTest, SetLocal0_void) {
  ExpectFailure(TestSignatures::i_i(), {WASM_LOCAL_SET(0, WASM_ZERO)});
}

TEST_F(FunctionBodyDecoderTest, SetLocal0_param) {
  ExpectFailure(TestSignatures::i_i(), kCodeSetLocal0);
  ExpectFailure(TestSignatures::f_ff(), kCodeSetLocal0);
  ExpectFailure(TestSignatures::d_dd(), kCodeSetLocal0);
}

TEST_F(FunctionBodyDecoderTest, TeeLocal0_param) {
  ExpectValidates(TestSignatures::i_i(), kCodeTeeLocal0);
  ExpectFailure(TestSignatures::f_ff(), kCodeTeeLocal0);
  ExpectFailure(TestSignatures::d_dd(), kCodeTeeLocal0);
}

TEST_F(FunctionBodyDecoderTest, SetLocal0_local) {
  ExpectFailure(TestSignatures::i_v(), kCodeSetLocal0);
  ExpectFailure(TestSignatures::v_v(), kCodeSetLocal0);
  AddLocals(kWasmI32, 1);
  ExpectFailure(TestSignatures::i_v(), kCodeSetLocal0);
  ExpectValidates(TestSignatures::v_v(), kCodeSetLocal0);
}

TEST_F(FunctionBodyDecoderTest, TeeLocal0_local) {
  ExpectFailure(TestSignatures::i_v(), kCodeTeeLocal0);
  AddLocals(kWasmI32, 1);
  ExpectValidates(TestSignatures::i_v(), kCodeTeeLocal0);
}

TEST_F(FunctionBodyDecoderTest, TeeLocalN_local) {
  for (uint8_t i = 1; i < 8; i++) {
    AddLocals(kWasmI32, 1);
    for (uint8_t j = 0; j < i; j++) {
      ExpectFailure(TestSignatures::v_v(), {WASM_LOCAL_TEE(j, WASM_I32V_1(i))});
      ExpectValidates(TestSignatures::i_i(),
                      {WASM_LOCAL_TEE(j, WASM_I32V_1(i))});
    }
  }
}

TEST_F(FunctionBodyDecoderTest, BlockN) {
  constexpr size_t kMaxSize = 200;
  uint8_t buffer[kMaxSize + 3];

  for (size_t i = 0; i <= kMaxSize; i++) {
    memset(buffer, kExprNop, sizeof(buffer));
    buffer[0] = kExprBlock;
    buffer[1] = kVoidCode;
    buffer[i + 2] = kExprEnd;
    ExpectValidates(TestSignatures::v_i(), base::VectorOf(buffer, i + 3),
                    kAppendEnd);
  }
}

#define WASM_EMPTY_BLOCK kExprBlock, kVoidCode, kExprEnd

TEST_F(FunctionBodyDecoderTest, Block0) {
  ExpectValidates(TestSignatures::v_v(), {WASM_EMPTY_BLOCK});
  ExpectFailure(TestSignatures::i_i(), {WASM_EMPTY_BLOCK});
}

TEST_F(FunctionBodyDecoderTest, Block0_fallthru1) {
  ExpectValidates(TestSignatures::v_v(), {WASM_BLOCK(WASM_EMPTY_BLOCK)});
  ExpectFailure(TestSignatures::i_i(), {WASM_BLOCK(WASM_EMPTY_BLOCK)});
}

TEST_F(FunctionBodyDecoderTest, Block0Block0) {
  ExpectValidates(TestSignatures::v_v(), {WASM_EMPTY_BLOCK, WASM_EMPTY_BLOCK});
  ExpectFailure(TestSignatures::i_i(), {WASM_EMPTY_BLOCK, WASM_EMPTY_BLOCK});
}

TEST_F(FunctionBodyDecoderTest, Block0_end) {
  ExpectFailure(TestSignatures::v_v(), {WASM_EMPTY_BLOCK, kExprEnd});
}

#undef WASM_EMPTY_BLOCK

TEST_F(FunctionBodyDecoderTest, Block1) {
  uint8_t code[] = {WASM_BLOCK_I(WASM_LOCAL_GET(0))};
  ExpectValidates(TestSignatures::i_i(), code);
  ExpectFailure(TestSignatures::v_i(), code);
  ExpectFailure(TestSignatures::d_dd(), code);
  ExpectFailure(TestSignatures::i_f(), code);
  ExpectFailure(TestSignatures::i_d(), code);
}

TEST_F(FunctionBodyDecoderTest, Block1_i) {
  uint8_t code[] = {WASM_BLOCK_I(WASM_ZERO)};
  ExpectValidates(TestSignatures::i_i(), code);
  ExpectFailure(TestSignatures::f_ff(), code);
  ExpectFailure(TestSignatures::d_dd(), code);
  ExpectFailure(TestSignatures::l_ll(), code);
}

TEST_F(FunctionBodyDecoderTest, Block1_f) {
  uint8_t code[] = {WASM_BLOCK_F(WASM_F32(0))};
  ExpectFailure(TestSignatures::i_i(), code);
  ExpectValidates(TestSignatures::f_ff(), code);
  ExpectFailure(TestSignatures::d_dd(), code);
  ExpectFailure(TestSignatures::l_ll(), code);
}

TEST_F(FunctionBodyDecoderTest, Block1_continue) {
  ExpectValidates(TestSignatures::v_v(), {WASM_LOOP(WASM_BR(0))});
}

TEST_F(FunctionBodyDecoderTest, Block1_br) {
  ExpectValidates(TestSignatures::v_v(), {B1(WASM_BR(0))});
  ExpectValidates(TestSignatures::v_v(), {B1(WASM_BR(1))});
  ExpectFailure(TestSignatures::v_v(), {B1(WASM_BR(2))});
}

TEST_F(FunctionBodyDecoderTest, Block2_br) {
  ExpectValidates(TestSignatures::v_v(), {B2(WASM_NOP, WASM_BR(0))});
  ExpectValidates(TestSignatures::v_v(), {B2(WASM_BR(0), WASM_NOP)});
  ExpectValidates(TestSignatures::v_v(), {B2(WASM_BR(0), WASM_BR(0))});
}

TEST_F(FunctionBodyDecoderTest, Block2) {
  ExpectFailure(TestSignatures::i_i(), {WASM_BLOCK(WASM_NOP, WASM_NOP)});
  ExpectFailure(TestSignatures::i_i(), {WASM_BLOCK_I(WASM_NOP, WASM_NOP)});
  ExpectValidates(TestSignatures::i_i(), {WASM_BLOCK_I(WASM_NOP, WASM_ZERO)});
  ExpectValidates(TestSignatures::i_i(), {WASM_BLOCK_I(WASM_ZERO, WASM_NOP)});
  ExpectFailure(TestSignatures::i_i(), {WASM_BLOCK_I(WASM_ZERO, WASM_ZERO)});
}

TEST_F(FunctionBodyDecoderTest, Block2b) {
  uint8_t code[] = {WASM_BLOCK_I(WASM_LOCAL_SET(0, WASM_ZERO), WASM_ZERO)};
  ExpectValidates(TestSignatures::i_i(), code);
  ExpectFailure(TestSignatures::v_v(), code);
  ExpectFailure(TestSignatures::f_ff(), code);
}

TEST_F(FunctionBodyDecoderTest, Block2_fallthru) {
  ExpectValidates(TestSignatures::i_i(), {B2(WASM_LOCAL_SET(0, WASM_ZERO),
                                             WASM_LOCAL_SET(0, WASM_ZERO)),
                                          WASM_I32V_1(23)});
}

TEST_F(FunctionBodyDecoderTest, Block3) {
  ExpectValidates(
      TestSignatures::i_i(),
      {WASM_BLOCK_I(WASM_LOCAL_SET(0, WASM_ZERO), WASM_LOCAL_SET(0, WASM_ZERO),
                    WASM_I32V_1(11))});
}

TEST_F(FunctionBodyDecoderTest, Block5) {
  ExpectFailure(TestSignatures::v_i(), {WASM_BLOCK(WASM_ZERO)});

  ExpectFailure(TestSignatures::v_i(), {WASM_BLOCK(WASM_ZERO, WASM_ZERO)});

  ExpectFailure(TestSignatures::v_i(),
                {WASM_BLOCK(WASM_ZERO, WASM_ZERO, WASM_ZERO)});

  ExpectFailure(TestSignatures::v_i(),
                {WASM_BLOCK(WASM_ZERO, WASM_ZERO, WASM_ZERO, WASM_ZERO)});

  ExpectFailure(
      TestSignatures::v_i(),
      {WASM_BLOCK(WASM_ZERO, WASM_ZERO, WASM_ZERO, WASM_ZERO, WASM_ZERO)});
}

TEST_F(FunctionBodyDecoderTest, BlockType) {
  ExpectValidates(TestSignatures::i_i(), {WASM_BLOCK_I(WASM_LOCAL_GET(0))});
  ExpectValidates(TestSignatures::l_l(), {WASM_BLOCK_L(WASM_LOCAL_GET(0))});
  ExpectValidates(TestSignatures::f_f(), {WASM_BLOCK_F(WASM_LOCAL_GET(0))});
  ExpectValidates(TestSignatures::d_d(), {WASM_BLOCK_D(WASM_LOCAL_GET(0))});
}

TEST_F(FunctionBodyDecoderTest, BlockType_fail) {
  ExpectFailure(TestSignatures::i_i(), {WASM_BLOCK_L(WASM_I64V_1(0))},
                kAppendEnd, "type error in fallthru[0]");
  ExpectFailure(TestSignatures::i_i(), {WASM_BLOCK_F(WASM_F32(0.0))},
                kAppendEnd, "type error in fallthru[0]");
  ExpectFailure(TestSignatures::i_i(), {WASM_BLOCK_D(WASM_F64(1.1))},
                kAppendEnd, "type error in fallthru[0]");

  ExpectFailure(TestSignatures::l_l(), {WASM_BLOCK_I(WASM_ZERO)}, kAppendEnd,
                "type error in fallthru[0]");
  ExpectFailure(TestSignatures::l_l(), {WASM_BLOCK_F(WASM_F32(0.0))},
                kAppendEnd, "type error in fallthru[0]");
  ExpectFailure(TestSignatures::l_l(), {WASM_BLOCK_D(WASM_F64(1.1))},
                kAppendEnd, "type error in fallthru[0]");

  ExpectFailure(TestSignatures::f_ff(), {WASM_BLOCK_I(WASM_ZERO)}, kAppendEnd,
                "type error in fallthru[0]");
  ExpectFailure(TestSignatures::f_ff(), {WASM_BLOCK_L(WASM_I64V_1(0))},
                kAppendEnd, "type error in fallthru[0]");
  ExpectFailure(TestSignatures::f_ff(), {WASM_BLOCK_D(WASM_F64(1.1))},
                kAppendEnd, "type error in fallthru[0]");

  ExpectFailure(TestSignatures::d_dd(), {WASM_BLOCK_I(WASM_ZERO)}, kAppendEnd,
                "type error in fallthru[0]");
  ExpectFailure(TestSignatures::d_dd(), {WASM_BLOCK_L(WASM_I64V_1(0))},
                kAppendEnd, "type error in fallthru[0]");
  ExpectFailure(TestSignatures::d_dd(), {WASM_BLOCK_F(WASM_F32(0.0))},
                kAppendEnd, "type error in fallthru[0]");
}

TEST_F(FunctionBodyDecoderTest, BlockF32) {
  static const uint8_t code[] = {WASM_BLOCK_F(kExprF32Const, 0, 0, 0, 0)};
  ExpectValidates(TestSignatures::f_ff(), code);
  ExpectFailure(TestSignatures::i_i(), code);
  ExpectFailure(TestSignatures::d_dd(), code);
}

TEST_F(FunctionBodyDecoderTest, BlockN_off_end) {
  uint8_t code[] = {WASM_BLOCK(kExprNop, kExprNop, kExprNop, kExprNop)};
  ExpectValidates(TestSignatures::v_v(), code);
  for (size_t i = 1; i < arraysize(code); i++) {
    ExpectFailure(TestSignatures::v_v(), base::VectorOf(code, i), kAppendEnd);
    ExpectFailure(TestSignatures::v_v(), base::VectorOf(code, i), kOmitEnd);
  }
}

TEST_F(FunctionBodyDecoderTest, Block2_continue) {
  ExpectValidates(TestSignatures::v_v(), {WASM_LOOP(WASM_NOP, WASM_BR(0))});
  ExpectValidates(TestSignatures::v_v(), {WASM_LOOP(WASM_NOP, WASM_BR(1))});
  ExpectFailure(TestSignatures::v_v(), {WASM_LOOP(WASM_NOP, WASM_BR(2))});
}

TEST_F(FunctionBodyDecoderTest, Block3_continue) {
  ExpectValidates(TestSignatures::v_v(), {B1(WASM_LOOP(WASM_NOP, WASM_BR(0)))});
  ExpectValidates(TestSignatures::v_v(), {B1(WASM_LOOP(WASM_NOP, WASM_BR(1)))});
  ExpectValidates(TestSignatures::v_v(), {B1(WASM_LOOP(WASM_NOP, WASM_BR(2)))});
  ExpectFailure(TestSignatures::v_v(), {B1(WASM_LOOP(WASM_NOP, WASM_BR(3)))});
}

TEST_F(FunctionBodyDecoderTest, NestedBlock_return) {
  ExpectValidates(TestSignatures::i_i(),
                  {B1(B1(WASM_RETURN(WASM_ZERO))), WASM_ZERO});
}

TEST_F(FunctionBodyDecoderTest, BlockBrBinop) {
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_I32_AND(WASM_BLOCK_I(WASM_BRV(0, WASM_I32V_1(1))),
                                WASM_I32V_1(2))});
}

TEST_F(FunctionBodyDecoderTest, VoidBlockTypeVariants) {
  // Single-byte kVoidCode is valid.
  ExpectValidates(TestSignatures::v_v(), {kExprBlock, kVoidCode, kExprEnd});
  // Multi-byte s33 encodings of kVoidCode (-64) are invalid.
  ExpectFailure(TestSignatures::v_v(),
                {kExprBlock, kVoidCode | 0x80, 0x7F, kExprEnd}, kAppendEnd,
                "invalid block type -64");
  ExpectFailure(TestSignatures::v_v(),
                {kExprBlock, kVoidCode | 0x80, 0xFF, 0x7F, kExprEnd},
                kAppendEnd, "invalid block type -64");
  ExpectFailure(
      TestSignatures::v_v(),
      {kExprBlock, kVoidCode | 0x80, 0xFF, 0xFF, 0xFF, 0x7F, kExprEnd},
      kAppendEnd, "invalid block type -64");
  // Multi-byte s33 encodings of value type opcodes (e.g. kI32Code = -1) are
  // invalid.
  ExpectFailure(TestSignatures::i_v(),
                {kExprBlock, kI32Code | 0x80, 0x7F, WASM_ZERO, kExprEnd},
                kAppendEnd, "invalid block type -1");
  // Invalid code, whose last 7 bits coincide with kVoidCode.
  ExpectFailure(TestSignatures::v_v(),
                {kExprBlock, kVoidCode | 0x80, 0x45, kExprEnd}, kAppendEnd,
                "invalid block type");
  // Concrete signature indices (non-negative s33) can use 1- to 5-byte LEB128.
  ModuleTypeIndex sig_index = builder.AddSignature(TestSignatures::v_v());
  ASSERT_EQ(0u, sig_index.index);
  ExpectValidates(TestSignatures::v_v(), {kExprBlock, 0x00, kExprEnd});
  ExpectValidates(TestSignatures::v_v(), {kExprBlock, 0x80, 0x00, kExprEnd});
  ExpectValidates(TestSignatures::v_v(),
                  {kExprBlock, 0x80, 0x80, 0x80, 0x80, 0x00, kExprEnd});
}

TEST_F(FunctionBodyDecoderTest, If_empty1) {
  ExpectValidates(TestSignatures::v_v(), {WASM_ZERO, WASM_IF_OP, kExprEnd});
}

TEST_F(FunctionBodyDecoderTest, If_empty2) {
  ExpectValidates(TestSignatures::v_v(),
                  {WASM_ZERO, WASM_IF_OP, kExprElse, kExprEnd});
}

TEST_F(FunctionBodyDecoderTest, If_empty3) {
  ExpectValidates(TestSignatures::v_v(),
                  {WASM_ZERO, WASM_IF_OP, WASM_NOP, kExprElse, kExprEnd});
  ExpectFailure(TestSignatures::v_v(),
                {WASM_ZERO, WASM_IF_OP, WASM_ZERO, kExprElse, kExprEnd});
}

TEST_F(FunctionBodyDecoderTest, If_empty4) {
  ExpectValidates(TestSignatures::v_v(),
                  {WASM_ZERO, WASM_IF_OP, kExprElse, WASM_NOP, kExprEnd});
  ExpectFailure(TestSignatures::v_v(),
                {WASM_ZERO, WASM_IF_OP, kExprElse, WASM_ZERO, kExprEnd});
}

TEST_F(FunctionBodyDecoderTest, If_empty_stack) {
  uint8_t code[] = {kExprIf};
  ExpectFailure(TestSignatures::v_v(), code);
  ExpectFailure(TestSignatures::i_i(), code);
}

TEST_F(FunctionBodyDecoderTest, If_incomplete1) {
  uint8_t code[] = {kExprI32Const, 0, kExprIf};
  ExpectFailure(TestSignatures::v_v(), code);
  ExpectFailure(TestSignatures::i_i(), code);
}

TEST_F(FunctionBodyDecoderTest, If_incomplete2) {
  uint8_t code[] = {kExprI32Const, 0, kExprIf, kExprNop};
  ExpectFailure(TestSignatures::v_v(), code);
  ExpectFailure(TestSignatures::i_i(), code);
}

TEST_F(FunctionBodyDecoderTest, If_else_else) {
  uint8_t code[] = {kExprI32Const, 0,         WASM_IF_OP,
                    kExprElse,     kExprElse, kExprEnd};
  ExpectFailure(TestSignatures::v_v(), code);
  ExpectFailure(TestSignatures::i_i(), code);
}

TEST_F(FunctionBodyDecoderTest, IfEmpty) {
  ExpectValidates(TestSignatures::v_i(),
                  {kExprLocalGet, 0, WASM_IF_OP, kExprEnd});
}

TEST_F(FunctionBodyDecoderTest, IfSet) {
  ExpectValidates(TestSignatures::v_i(),
                  {WASM_IF(WASM_LOCAL_GET(0), WASM_LOCAL_SET(0, WASM_ZERO))});
  ExpectValidates(TestSignatures::v_i(),
                  {WASM_IF_ELSE(WASM_LOCAL_GET(0), WASM_LOCAL_SET(0, WASM_ZERO),
                                WASM_NOP)});
}

TEST_F(FunctionBodyDecoderTest, IfElseEmpty) {
  ExpectValidates(TestSignatures::v_i(),
                  {WASM_LOCAL_GET(0), WASM_IF_OP, kExprElse, kExprEnd});
  ExpectValidates(TestSignatures::v_i(),
                  {WASM_IF_ELSE(WASM_LOCAL_GET(0), WASM_NOP, WASM_NOP)});
}

TEST_F(FunctionBodyDecoderTest, IfElseUnreachable1) {
  ExpectValidates(
      TestSignatures::i_i(),
      {WASM_IF_ELSE_I(WASM_LOCAL_GET(0), WASM_UNREACHABLE, WASM_LOCAL_GET(0))});
  ExpectValidates(
      TestSignatures::i_i(),
      {WASM_IF_ELSE_I(WASM_LOCAL_GET(0), WASM_LOCAL_GET(0), WASM_UNREACHABLE)});
}

TEST_F(FunctionBodyDecoderTest, IfElseUnreachable2) {
  static const uint8_t code[] = {
      WASM_IF_ELSE_I(WASM_LOCAL_GET(0), WASM_UNREACHABLE, WASM_LOCAL_GET(0))};

  for (size_t i = 0; i < arraysize(kValueTypes); i++) {
    ValueType types[] = {kWasmI32, kValueTypes[i]};
    FunctionSig sig(1, 1, types);

    Validate(kValueTypes[i] == kWasmI32, &sig, code);
  }
}

TEST_F(FunctionBodyDecoderTest, OneArmedIfWithArity) {
  static const uint8_t code[] = {WASM_ZERO, kExprIf, kI32Code, WASM_ONE,
                                 kExprEnd};
  ExpectFailure(TestSignatures::i_v(), code, kAppendEnd,
                "start-arity and end-arity of one-armed if must match");
}

TEST_F(FunctionBodyDecoderTest, IfBreak) {
  ExpectValidates(TestSignatures::v_i(),
                  {WASM_IF(WASM_LOCAL_GET(0), WASM_BR(0))});
  ExpectValidates(TestSignatures::v_i(),
                  {WASM_IF(WASM_LOCAL_GET(0), WASM_BR(1))});
  ExpectFailure(TestSignatures::v_i(),
                {WASM_IF(WASM_LOCAL_GET(0), WASM_BR(2))});
}

TEST_F(FunctionBodyDecoderTest, IfElseBreak) {
  ExpectValidates(TestSignatures::v_i(),
                  {WASM_IF_ELSE(WASM_LOCAL_GET(0), WASM_NOP, WASM_BR(0))});
  ExpectValidates(TestSignatures::v_i(),
                  {WASM_IF_ELSE(WASM_LOCAL_GET(0), WASM_NOP, WASM_BR(1))});
  ExpectFailure(TestSignatures::v_i(),
                {WASM_IF_ELSE(WASM_LOCAL_GET(0), WASM_NOP, WASM_BR(2))});
}

TEST_F(FunctionBodyDecoderTest, Block_else) {
  uint8_t code[] = {kExprI32Const, 0, kExprBlock, kExprElse, kExprEnd};
  ExpectFailure(TestSignatures::v_v(), code);
  ExpectFailure(TestSignatures::i_i(), code);
}

TEST_F(FunctionBodyDecoderTest, IfNop) {
  ExpectValidates(TestSignatures::v_i(),
                  {WASM_IF(WASM_LOCAL_GET(0), WASM_NOP)});
  ExpectValidates(TestSignatures::v_i(),
                  {WASM_IF_ELSE(WASM_LOCAL_GET(0), WASM_NOP, WASM_NOP)});
}

TEST_F(FunctionBodyDecoderTest, If_end) {
  ExpectValidates(TestSignatures::v_i(),
                  {kExprLocalGet, 0, WASM_IF_OP, kExprEnd});
  ExpectFailure(TestSignatures::v_i(),
                {kExprLocalGet, 0, WASM_IF_OP, kExprEnd, kExprEnd});
}

TEST_F(FunctionBodyDecoderTest, If_falloff1) {
  ExpectFailure(TestSignatures::v_i(), {kExprLocalGet, 0, kExprIf});
  ExpectFailure(TestSignatures::v_i(), {kExprLocalGet, 0, WASM_IF_OP});
  ExpectFailure(TestSignatures::v_i(),
                {kExprLocalGet, 0, WASM_IF_OP, kExprNop, kExprElse});
}

TEST_F(FunctionBodyDecoderTest, IfElseNop) {
  ExpectValidates(TestSignatures::v_i(),
                  {WASM_IF_ELSE(WASM_LOCAL_GET(0), WASM_LOCAL_SET(0, WASM_ZERO),
                                WASM_NOP)});
}

TEST_F(FunctionBodyDecoderTest, IfBlock1) {
  ExpectValidates(TestSignatures::v_i(),
                  {WASM_IF_ELSE(WASM_LOCAL_GET(0),
                                B1(WASM_LOCAL_SET(0, WASM_ZERO)), WASM_NOP)});
}

TEST_F(FunctionBodyDecoderTest, IfBlock1b) {
  ExpectValidates(
      TestSignatures::v_i(),
      {WASM_IF(WASM_LOCAL_GET(0), B1(WASM_LOCAL_SET(0, WASM_ZERO)))});
}

TEST_F(FunctionBodyDecoderTest, IfBlock2a) {
  ExpectValidates(
      TestSignatures::v_i(),
      {WASM_IF(WASM_LOCAL_GET(0), B2(WASM_LOCAL_SET(0, WASM_ZERO),
                                     WASM_LOCAL_SET(0, WASM_ZERO)))});
}

TEST_F(FunctionBodyDecoderTest, IfBlock2b) {
  ExpectValidates(TestSignatures::v_i(),
                  {WASM_IF_ELSE(WASM_LOCAL_GET(0),
                                B2(WASM_LOCAL_SET(0, WASM_ZERO),
                                   WASM_LOCAL_SET(0, WASM_ZERO)),
                                WASM_NOP)});
}

TEST_F(FunctionBodyDecoderTest, IfElseSet) {
  ExpectValidates(TestSignatures::v_i(),
                  {WASM_IF_ELSE(WASM_LOCAL_GET(0), WASM_LOCAL_SET(0, WASM_ZERO),
                                WASM_LOCAL_SET(0, WASM_I32V_1(1)))});
}

TEST_F(FunctionBodyDecoderTest, Loop0) {
  ExpectValidates(TestSignatures::v_v(), {WASM_LOOP_OP, kExprEnd});
}

TEST_F(FunctionBodyDecoderTest, Loop1) {
  static const uint8_t code[] = {WASM_LOOP(WASM_LOCAL_SET(0, WASM_ZERO))};
  ExpectValidates(TestSignatures::v_i(), code);
  ExpectFailure(TestSignatures::v_v(), code);
  ExpectFailure(TestSignatures::f_ff(), code);
}

TEST_F(FunctionBodyDecoderTest, Loop2) {
  ExpectValidates(
      TestSignatures::v_i(),
      {WASM_LOOP(WASM_LOCAL_SET(0, WASM_ZERO), WASM_LOCAL_SET(0, WASM_ZERO))});
}

TEST_F(FunctionBodyDecoderTest, Loop1_continue) {
  ExpectValidates(TestSignatures::v_v(), {WASM_LOOP(WASM_BR(0))});
}

TEST_F(FunctionBodyDecoderTest, Loop1_break) {
  ExpectValidates(TestSignatures::v_v(), {WASM_LOOP(WASM_BR(1))});
}

TEST_F(FunctionBodyDecoderTest, Loop2_continue) {
  ExpectValidates(TestSignatures::v_i(),
                  {WASM_LOOP(WASM_LOCAL_SET(0, WASM_ZERO), WASM_BR(0))});
}

TEST_F(FunctionBodyDecoderTest, Loop2_break) {
  ExpectValidates(TestSignatures::v_i(),
                  {WASM_LOOP(WASM_LOCAL_SET(0, WASM_ZERO), WASM_BR(1))});
}

TEST_F(FunctionBodyDecoderTest, InfiniteLoop1) {
  ExpectValidates(TestSignatures::i_i(), {WASM_LOOP(WASM_BR(0)), WASM_ZERO});
  ExpectValidates(TestSignatures::i_i(), {WASM_LOOP(WASM_BR(0)), WASM_ZERO});
  ExpectValidates(TestSignatures::i_i(), {WASM_LOOP_I(WASM_BRV(1, WASM_ZERO))});
}

TEST_F(FunctionBodyDecoderTest, InfiniteLoop2) {
  ExpectFailure(TestSignatures::i_i(),
                {WASM_LOOP(WASM_BR(0), WASM_ZERO), WASM_ZERO});
}

TEST_F(FunctionBodyDecoderTest, Loop2_unreachable) {
  ExpectValidates(TestSignatures::i_i(), {WASM_LOOP_I(WASM_BR(0), WASM_NOP)});
}

TEST_F(FunctionBodyDecoderTest, LoopType) {
  ExpectValidates(TestSignatures::i_i(), {WASM_LOOP_I(WASM_LOCAL_GET(0))});
  ExpectValidates(TestSignatures::l_l(), {WASM_LOOP_L(WASM_LOCAL_GET(0))});
  ExpectValidates(TestSignatures::f_f(), {WASM_LOOP_F(WASM_LOCAL_GET(0))});
  ExpectValidates(TestSignatures::d_d(), {WASM_LOOP_D(WASM_LOCAL_GET(0))});
}

TEST_F(FunctionBodyDecoderTest, LoopType_void) {
  ExpectFailure(TestSignatures::v_v(), {WASM_LOOP_I(WASM_ZERO)});
  ExpectFailure(TestSignatures::v_v(), {WASM_LOOP_L(WASM_I64V_1(0))});
  ExpectFailure(TestSignatures::v_v(), {WASM_LOOP_F(WASM_F32(0.0))});
  ExpectFailure(TestSignatures::v_v(), {WASM_LOOP_D(WASM_F64(1.1))});
}

TEST_F(FunctionBodyDecoderTest, LoopType_fail) {
  ExpectFailure(TestSignatures::i_i(), {WASM_LOOP_L(WASM_I64V_1(0))});
  ExpectFailure(TestSignatures::i_i(), {WASM_LOOP_F(WASM_F32(0.0))});
  ExpectFailure(TestSignatures::i_i(), {WASM_LOOP_D(WASM_F64(1.1))});

  ExpectFailure(TestSignatures::l_l(), {WASM_LOOP_I(WASM_ZERO)});
  ExpectFailure(TestSignatures::l_l(), {WASM_LOOP_F(WASM_F32(0.0))});
  ExpectFailure(TestSignatures::l_l(), {WASM_LOOP_D(WASM_F64(1.1))});

  ExpectFailure(TestSignatures::f_ff(), {WASM_LOOP_I(WASM_ZERO)});
  ExpectFailure(TestSignatures::f_ff(), {WASM_LOOP_L(WASM_I64V_1(0))});
  ExpectFailure(TestSignatures::f_ff(), {WASM_LOOP_D(WASM_F64(1.1))});

  ExpectFailure(TestSignatures::d_dd(), {WASM_LOOP_I(WASM_ZERO)});
  ExpectFailure(TestSignatures::d_dd(), {WASM_LOOP_L(WASM_I64V_1(0))});
  ExpectFailure(TestSignatures::d_dd(), {WASM_LOOP_F(WASM_F32(0.0))});
}

TEST_F(FunctionBodyDecoderTest, ReturnVoid1) {
  static const uint8_t code[] = {kExprNop};
  ExpectValidates(TestSignatures::v_v(), code);
  ExpectFailure(TestSignatures::i_i(), code);
  ExpectFailure(TestSignatures::i_f(), code);
}

TEST_F(FunctionBodyDecoderTest, ReturnVoid2) {
  static const uint8_t code[] = {WASM_BLOCK(WASM_BR(0))};
  ExpectValidates(TestSignatures::v_v(), code);
  ExpectFailure(TestSignatures::i_i(), code);
  ExpectFailure(TestSignatures::i_f(), code);
}

TEST_F(FunctionBodyDecoderTest, ReturnVoid3) {
  ExpectFailure(TestSignatures::v_v(), {kExprI32Const, 0});
  ExpectFailure(TestSignatures::v_v(), {kExprI64Const, 0});
  ExpectFailure(TestSignatures::v_v(), {kExprF32Const, 0, 0, 0, 0});
  ExpectFailure(TestSignatures::v_v(), {kExprF64Const, 0, 0, 0, 0, 0, 0, 0, 0});
  ExpectFailure(TestSignatures::v_v(), {kExprRefNull});
  ExpectFailure(TestSignatures::v_v(), {kExprRefFunc, 0});

  ExpectFailure(TestSignatures::v_i(), {kExprLocalGet, 0});
}

TEST_F(FunctionBodyDecoderTest, Unreachable1) {
  ExpectValidates(TestSignatures::v_v(), {WASM_UNREACHABLE});
  ExpectValidates(TestSignatures::v_v(), {WASM_UNREACHABLE, WASM_UNREACHABLE});
  ExpectValidates(TestSignatures::i_i(), {WASM_UNREACHABLE, WASM_ZERO});
}

TEST_F(FunctionBodyDecoderTest, Unreachable2) {
  ExpectFailure(TestSignatures::v_v(), {B2(WASM_UNREACHABLE, WASM_ZERO)});
  ExpectFailure(TestSignatures::v_v(), {B2(WASM_BR(0), WASM_ZERO)});
}

TEST_F(FunctionBodyDecoderTest, UnreachableLoop1) {
  ExpectFailure(TestSignatures::v_v(),
                {WASM_LOOP(WASM_UNREACHABLE, WASM_ZERO)});
  ExpectFailure(TestSignatures::v_v(), {WASM_LOOP(WASM_BR(0), WASM_ZERO)});
  ExpectValidates(TestSignatures::v_v(),
                  {WASM_LOOP(WASM_UNREACHABLE, WASM_NOP)});
  ExpectValidates(TestSignatures::v_v(), {WASM_LOOP(WASM_BR(0), WASM_NOP)});
}

TEST_F(FunctionBodyDecoderTest, Unreachable_binop1) {
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_I32_AND(WASM_ZERO, WASM_UNREACHABLE)});
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_I32_AND(WASM_UNREACHABLE, WASM_ZERO)});
}

TEST_F(FunctionBodyDecoderTest, Unreachable_binop2) {
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_I32_AND(WASM_F32(0.0), WASM_UNREACHABLE)});
  ExpectFailure(TestSignatures::i_i(),
                {WASM_I32_AND(WASM_UNREACHABLE, WASM_F32(0.0))});
}

TEST_F(FunctionBodyDecoderTest, Unreachable_select1) {
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_SELECT(WASM_UNREACHABLE, WASM_ZERO, WASM_ZERO)});
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_SELECT(WASM_ZERO, WASM_UNREACHABLE, WASM_ZERO)});
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_SELECT(WASM_ZERO, WASM_ZERO, WASM_UNREACHABLE)});
}

TEST_F(FunctionBodyDecoderTest, Unreachable_select2) {
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_SELECT(WASM_F32(0.0), WASM_UNREACHABLE, WASM_ZERO)});
  ExpectFailure(TestSignatures::i_i(),
                {WASM_SELECT(WASM_UNREACHABLE, WASM_F32(0.0), WASM_ZERO)});
  ExpectFailure(TestSignatures::i_i(),
                {WASM_SELECT(WASM_UNREACHABLE, WASM_ZERO, WASM_F32(0.0))});
}

TEST_F(FunctionBodyDecoderTest, UnreachableRefTypes) {
  ModuleTypeIndex sig_index = builder.AddSignature(TestSignatures::i_ii());
  uint8_t function_index = builder.AddFunction(sig_index);
  HeapType struct_heaptype =
      builder.AddStruct({F(kWasmI32, true), F(kWasmI64, true)});
  ModuleTypeIndex struct_index = struct_heaptype.ref_index();
  ModuleTypeIndex array_index = builder.AddArray(kWasmI32, true).ref_index();

  ValueType struct_type = ValueType::Ref(struct_heaptype);
  ValueType struct_type_null = ValueType::RefNull(struct_heaptype);
  FunctionSig sig_v_s(0, 1, &struct_type);
  uint8_t struct_consumer = builder.AddFunction(&sig_v_s);
  uint8_t struct_consumer2 = builder.AddFunction(
      FunctionSig::Build(zone(), {kWasmI32}, {struct_type, struct_type}));

  ExpectValidates(TestSignatures::i_v(), {WASM_UNREACHABLE, kExprRefIsNull});
  ExpectValidates(TestSignatures::v_v(),
                  {WASM_UNREACHABLE, kExprRefAsNonNull, kExprDrop});

  ExpectValidates(TestSignatures::i_v(),
                  {WASM_UNREACHABLE, kExprCallRef, ToByte(sig_index)});
  ExpectValidates(TestSignatures::i_v(),
                  {WASM_UNREACHABLE, WASM_REF_FUNC(function_index),
                   kExprCallRef, ToByte(sig_index)});
  ExpectValidates(TestSignatures::i_v(),
                  {WASM_UNREACHABLE, kExprReturnCallRef, ToByte(sig_index)});

  ExpectValidates(TestSignatures::v_v(),
                  {WASM_UNREACHABLE, WASM_GC_OP(kExprStructNew),
                   ToByte(struct_index), kExprCallFunction, struct_consumer});
  ExpectValidates(TestSignatures::v_v(),
                  {WASM_UNREACHABLE, WASM_I64V(42), WASM_GC_OP(kExprStructNew),
                   ToByte(struct_index), kExprCallFunction, struct_consumer});
  ExpectValidates(TestSignatures::v_v(),
                  {WASM_UNREACHABLE, WASM_GC_OP(kExprStructNewDefault),
                   ToByte(struct_index), kExprDrop});
  ExpectValidates(TestSignatures::v_v(),
                  {WASM_UNREACHABLE, WASM_GC_OP(kExprStructNewDefault),
                   ToByte(struct_index), kExprCallFunction, struct_consumer});

  ExpectValidates(TestSignatures::v_v(),
                  {WASM_UNREACHABLE, WASM_GC_OP(kExprArrayNew),
                   ToByte(array_index), kExprDrop});
  ExpectValidates(TestSignatures::v_v(),
                  {WASM_UNREACHABLE, WASM_I32V(42), WASM_GC_OP(kExprArrayNew),
                   ToByte(array_index), kExprDrop});
  ExpectValidates(TestSignatures::v_v(),
                  {WASM_UNREACHABLE, WASM_GC_OP(kExprArrayNewDefault),
                   ToByte(array_index), kExprDrop});

  ExpectValidates(
      TestSignatures::i_v(),
      {WASM_UNREACHABLE, WASM_GC_OP(kExprRefTest), ToByte(struct_index)});
  ExpectValidates(TestSignatures::i_v(),
                  {WASM_UNREACHABLE, WASM_GC_OP(kExprRefTest), kEqRefCode});

  ExpectValidates(TestSignatures::v_v(),
                  {WASM_UNREACHABLE, WASM_GC_OP(kExprRefCast),
                   ToByte(struct_index), kExprDrop});

  ExpectValidates(TestSignatures::v_v(),
                  {WASM_UNREACHABLE, kExprBrOnNull, 0, WASM_DROP});

  ExpectValidates(&sig_v_s, {WASM_UNREACHABLE, WASM_LOCAL_GET(0), kExprBrOnNull,
                             0, kExprCallFunction, struct_consumer});

  ExpectValidates(
      FunctionSig::Build(zone(), {struct_type}, {}),
      {WASM_UNREACHABLE, WASM_GC_OP(kExprRefCast), ToByte(struct_index)});

  ExpectValidates(FunctionSig::Build(zone(), {kWasmStructRef}, {}),
                  {WASM_UNREACHABLE, WASM_GC_OP(kExprRefCast), kStructRefCode});

  ExpectValidates(FunctionSig::Build(zone(), {}, {struct_type_null}),
                  {WASM_UNREACHABLE, WASM_LOCAL_GET(0), kExprBrOnNull, 0,
                   kExprCallFunction, struct_consumer});

  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_UNREACHABLE, WASM_I32V(42), kExprBrOnNull, 0}, kAppendEnd,
      "br_on_null[0] expected object reference, found i32.const of type i32");

  // This tests for a bug where {TypeCheckStackAgainstMerge} did not insert
  // unreachable values into the stack correctly.
  ExpectValidates(FunctionSig::Build(zone(), {kWasmI32}, {struct_type_null}),
                  {WASM_BLOCK_R(struct_type_null, kExprUnreachable,   // --
                                kExprLocalGet, 0, kExprRefAsNonNull,  // --
                                kExprLocalGet, 0, kExprBrOnNull, 0,   // --
                                kExprCallFunction, struct_consumer2,  // --
                                kExprBr, 1),
                   kExprDrop, WASM_I32V(1)});
}

TEST_F(FunctionBodyDecoderTest, If1) {
  ExpectValidates(
      TestSignatures::i_i(),
      {WASM_IF_ELSE_I(WASM_LOCAL_GET(0), WASM_I32V_1(9), WASM_I32V_1(8))});
  ExpectValidates(
      TestSignatures::i_i(),
      {WASM_IF_ELSE_I(WASM_LOCAL_GET(0), WASM_I32V_1(9), WASM_LOCAL_GET(0))});
  ExpectValidates(
      TestSignatures::i_i(),
      {WASM_IF_ELSE_I(WASM_LOCAL_GET(0), WASM_LOCAL_GET(0), WASM_I32V_1(8))});
}

TEST_F(FunctionBodyDecoderTest, If_off_end) {
  static const uint8_t kCode[] = {
      WASM_IF_ELSE(WASM_LOCAL_GET(0), WASM_LOCAL_GET(0), WASM_LOCAL_GET(0))};
  for (size_t len = 3; len < arraysize(kCode); len++) {
    ExpectFailure(TestSignatures::i_i(), base::VectorOf(kCode, len),
                  kAppendEnd);
    ExpectFailure(TestSignatures::i_i(), base::VectorOf(kCode, len), kOmitEnd);
  }
}

TEST_F(FunctionBodyDecoderTest, If_type1) {
  // float|double ? 1 : 2
  static const uint8_t kCode[] = {
      WASM_IF_ELSE_I(WASM_LOCAL_GET(0), WASM_I32V_1(0), WASM_I32V_1(2))};
  ExpectValidates(TestSignatures::i_i(), kCode);
  ExpectFailure(TestSignatures::i_f(), kCode);
  ExpectFailure(TestSignatures::i_d(), kCode);
}

TEST_F(FunctionBodyDecoderTest, If_type2) {
  // 1 ? float|double : 2
  static const uint8_t kCode[] = {
      WASM_IF_ELSE_I(WASM_I32V_1(1), WASM_LOCAL_GET(0), WASM_I32V_1(1))};
  ExpectValidates(TestSignatures::i_i(), kCode);
  ExpectFailure(TestSignatures::i_f(), kCode);
  ExpectFailure(TestSignatures::i_d(), kCode);
}

TEST_F(FunctionBodyDecoderTest, If_type3) {
  // stmt ? 0 : 1
  static const uint8_t kCode[] = {
      WASM_IF_ELSE_I(WASM_NOP, WASM_I32V_1(0), WASM_I32V_1(1))};
  ExpectFailure(TestSignatures::i_i(), kCode);
  ExpectFailure(TestSignatures::i_f(), kCode);
  ExpectFailure(TestSignatures::i_d(), kCode);
}

TEST_F(FunctionBodyDecoderTest, If_type4) {
  // 0 ? stmt : 1
  static const uint8_t kCode[] = {
      WASM_IF_ELSE_I(WASM_LOCAL_GET(0), WASM_NOP, WASM_I32V_1(1))};
  ExpectFailure(TestSignatures::i_i(), kCode);
  ExpectFailure(TestSignatures::i_f(), kCode);
  ExpectFailure(TestSignatures::i_d(), kCode);
}

TEST_F(FunctionBodyDecoderTest, If_type5) {
  // 0 ? 1 : stmt
  static const uint8_t kCode[] = {
      WASM_IF_ELSE_I(WASM_ZERO, WASM_I32V_1(1), WASM_NOP)};
  ExpectFailure(TestSignatures::i_i(), kCode);
  ExpectFailure(TestSignatures::i_f(), kCode);
  ExpectFailure(TestSignatures::i_d(), kCode);
}

TEST_F(FunctionBodyDecoderTest, Int64Local_param) {
  ExpectValidates(TestSignatures::l_l(), kCodeGetLocal0);
}

TEST_F(FunctionBodyDecoderTest, Int64Locals) {
  for (uint8_t i = 1; i < 8; i++) {
    AddLocals(kWasmI64, 1);
    for (uint8_t j = 0; j < i; j++) {
      ExpectValidates(TestSignatures::l_v(), {WASM_LOCAL_GET(j)});
    }
  }
}

TEST_F(FunctionBodyDecoderTest, Int32Binops) {
  TestBinop(kExprI32Add, TestSignatures::i_ii());
  TestBinop(kExprI32Sub, TestSignatures::i_ii());
  TestBinop(kExprI32Mul, TestSignatures::i_ii());
  TestBinop(kExprI32DivS, TestSignatures::i_ii());
  TestBinop(kExprI32DivU, TestSignatures::i_ii());
  TestBinop(kExprI32RemS, TestSignatures::i_ii());
  TestBinop(kExprI32RemU, TestSignatures::i_ii());
  TestBinop(kExprI32And, TestSignatures::i_ii());
  TestBinop(kExprI32Ior, TestSignatures::i_ii());
  TestBinop(kExprI32Xor, TestSignatures::i_ii());
  TestBinop(kExprI32Shl, TestSignatures::i_ii());
  TestBinop(kExprI32ShrU, TestSignatures::i_ii());
  TestBinop(kExprI32ShrS, TestSignatures::i_ii());
  TestBinop(kExprI32Eq, TestSignatures::i_ii());
  TestBinop(kExprI32LtS, TestSignatures::i_ii());
  TestBinop(kExprI32LeS, TestSignatures::i_ii());
  TestBinop(kExprI32LtU, TestSignatures::i_ii());
  TestBinop(kExprI32LeU, TestSignatures::i_ii());
}

TEST_F(FunctionBodyDecoderTest, DoubleBinops) {
  TestBinop(kExprF64Add, TestSignatures::d_dd());
  TestBinop(kExprF64Sub, TestSignatures::d_dd());
  TestBinop(kExprF64Mul, TestSignatures::d_dd());
  TestBinop(kExprF64Div, TestSignatures::d_dd());

  TestBinop(kExprF64Eq, TestSignatures::i_dd());
  TestBinop(kExprF64Lt, TestSignatures::i_dd());
  TestBinop(kExprF64Le, TestSignatures::i_dd());
}

TEST_F(FunctionBodyDecoderTest, FloatBinops) {
  TestBinop(kExprF32Add, TestSignatures::f_ff());
  TestBinop(kExprF32Sub, TestSignatures::f_ff());
  TestBinop(kExprF32Mul, TestSignatures::f_ff());
  TestBinop(kExprF32Div, TestSignatures::f_ff());

  TestBinop(kExprF32Eq, TestSignatures::i_ff());
  TestBinop(kExprF32Lt, TestSignatures::i_ff());
  TestBinop(kExprF32Le, TestSignatures::i_ff());
}

TEST_F(FunctionBodyDecoderTest, TypeConversions) {
  TestUnop(kExprI32SConvertF32, kWasmI32, kWasmF32);
  TestUnop(kExprI32SConvertF64, kWasmI32, kWasmF64);
  TestUnop(kExprI32UConvertF32, kWasmI32, kWasmF32);
  TestUnop(kExprI32UConvertF64, kWasmI32, kWasmF64);
  TestUnop(kExprF64SConvertI32, kWasmF64, kWasmI32);
  TestUnop(kExprF64UConvertI32, kWasmF64, kWasmI32);
  TestUnop(kExprF64ConvertF32, kWasmF64, kWasmF32);
  TestUnop(kExprF32SConvertI32, kWasmF32, kWasmI32);
  TestUnop(kExprF32UConvertI32, kWasmF32, kWasmI32);
  TestUnop(kExprF32ConvertF64, kWasmF32, kWasmF64);
}

TEST_F(FunctionBodyDecoderTest, MacrosVoid) {
  builder.AddMemory();
  ExpectValidates(TestSignatures::v_i(),
                  {WASM_LOCAL_SET(0, WASM_I32V_3(87348))});
  ExpectValidates(
      TestSignatures::v_i(),
      {WASM_STORE_MEM(MachineType::Int32(), WASM_I32V_1(24), WASM_I32V_1(40))});
  ExpectValidates(TestSignatures::v_i(),
                  {WASM_IF(WASM_LOCAL_GET(0), WASM_NOP)});
  ExpectValidates(TestSignatures::v_i(),
                  {WASM_IF_ELSE(WASM_LOCAL_GET(0), WASM_NOP, WASM_NOP)});
  ExpectValidates(TestSignatures::v_v(), {WASM_NOP});
  ExpectValidates(TestSignatures::v_v(), {B1(WASM_NOP)});
  ExpectValidates(TestSignatures::v_v(), {WASM_LOOP(WASM_NOP)});
  ExpectValidates(TestSignatures::v_v(), {WASM_LOOP(WASM_BR(0))});
}

TEST_F(FunctionBodyDecoderTest, MacrosContinue) {
  ExpectValidates(TestSignatures::v_v(), {WASM_LOOP(WASM_CONTINUE(0))});
}

TEST_F(FunctionBodyDecoderTest, MacrosVariadic) {
  ExpectValidates(TestSignatures::v_v(), {B2(WASM_NOP, WASM_NOP)});
  ExpectValidates(TestSignatures::v_v(), {B3(WASM_NOP, WASM_NOP, WASM_NOP)});
  ExpectValidates(TestSignatures::v_v(), {WASM_LOOP(WASM_NOP, WASM_NOP)});
  ExpectValidates(TestSignatures::v_v(),
                  {WASM_LOOP(WASM_NOP, WASM_NOP, WASM_NOP)});
}

TEST_F(FunctionBodyDecoderTest, MacrosNestedBlocks) {
  ExpectValidates(TestSignatures::v_v(),
                  {B2(WASM_NOP, B2(WASM_NOP, WASM_NOP))});
  ExpectValidates(TestSignatures::v_v(), {B3(WASM_NOP,                   // --
                                             B2(WASM_NOP, WASM_NOP),     // --
                                             B2(WASM_NOP, WASM_NOP))});  // --
  ExpectValidates(TestSignatures::v_v(), {B1(B1(B2(WASM_NOP, WASM_NOP)))});
}

TEST_F(FunctionBodyDecoderTest, MultipleReturn) {
  static ValueType kIntTypes5[] = {kWasmI32, kWasmI32, kWasmI32, kWasmI32,
                                   kWasmI32};
  FunctionSig sig_ii_v(2, 0, kIntTypes5);
  ExpectValidates(&sig_ii_v, {WASM_RETURN(WASM_ZERO, WASM_ONE)});
  ExpectFailure(&sig_ii_v, {WASM_RETURN(WASM_ZERO)});

  FunctionSig sig_iii_v(3, 0, kIntTypes5);
  ExpectValidates(&sig_iii_v,
                  {WASM_RETURN(WASM_ZERO, WASM_ONE, WASM_I32V_1(44))});
  ExpectFailure(&sig_iii_v, {WASM_RETURN(WASM_ZERO, WASM_ONE)});
}

TEST_F(FunctionBodyDecoderTest, MultipleReturn_fallthru) {
  static ValueType kIntTypes5[] = {kWasmI32, kWasmI32, kWasmI32, kWasmI32,
                                   kWasmI32};
  FunctionSig sig_ii_v(2, 0, kIntTypes5);

  ExpectValidates(&sig_ii_v, {WASM_ZERO, WASM_ONE});
  ExpectFailure(&sig_ii_v, {WASM_ZERO});

  FunctionSig sig_iii_v(3, 0, kIntTypes5);
  ExpectValidates(&sig_iii_v, {WASM_ZERO, WASM_ONE, WASM_I32V_1(44)});
  ExpectFailure(&sig_iii_v, {WASM_ZERO, WASM_ONE});
}

TEST_F(FunctionBodyDecoderTest, MacrosInt32) {
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_I32_ADD(WASM_LOCAL_GET(0), WASM_I32V_1(12))});
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_I32_SUB(WASM_LOCAL_GET(0), WASM_I32V_1(13))});
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_I32_MUL(WASM_LOCAL_GET(0), WASM_I32V_1(14))});
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_I32_DIVS(WASM_LOCAL_GET(0), WASM_I32V_1(15))});
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_I32_DIVU(WASM_LOCAL_GET(0), WASM_I32V_1(16))});
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_I32_REMS(WASM_LOCAL_GET(0), WASM_I32V_1(17))});
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_I32_REMU(WASM_LOCAL_GET(0), WASM_I32V_1(18))});
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_I32_AND(WASM_LOCAL_GET(0), WASM_I32V_1(19))});
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_I32_IOR(WASM_LOCAL_GET(0), WASM_I32V_1(20))});
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_I32_XOR(WASM_LOCAL_GET(0), WASM_I32V_1(21))});
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_I32_SHL(WASM_LOCAL_GET(0), WASM_I32V_1(22))});
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_I32_SHR(WASM_LOCAL_GET(0), WASM_I32V_1(23))});
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_I32_SAR(WASM_LOCAL_GET(0), WASM_I32V_1(24))});
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_I32_ROR(WASM_LOCAL_GET(0), WASM_I32V_1(24))});
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_I32_ROL(WASM_LOCAL_GET(0), WASM_I32V_1(24))});
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_I32_EQ(WASM_LOCAL_GET(0), WASM_I32V_1(25))});
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_I32_NE(WASM_LOCAL_GET(0), WASM_I32V_1(25))});

  ExpectValidates(TestSignatures::i_i(),
                  {WASM_I32_LTS(WASM_LOCAL_GET(0), WASM_I32V_1(26))});
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_I32_LES(WASM_LOCAL_GET(0), WASM_I32V_1(27))});
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_I32_LTU(WASM_LOCAL_GET(0), WASM_I32V_1(28))});
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_I32_LEU(WASM_LOCAL_GET(0), WASM_I32V_1(29))});

  ExpectValidates(TestSignatures::i_i(),
                  {WASM_I32_GTS(WASM_LOCAL_GET(0), WASM_I32V_1(26))});
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_I32_GES(WASM_LOCAL_GET(0), WASM_I32V_1(27))});
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_I32_GTU(WASM_LOCAL_GET(0), WASM_I32V_1(28))});
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_I32_GEU(WASM_LOCAL_GET(0), WASM_I32V_1(29))});
}

TEST_F(FunctionBodyDecoderTest, MacrosInt64) {
  ExpectValidates(TestSignatures::l_ll(),
                  {WASM_I64_ADD(WASM_LOCAL_GET(0), WASM_I64V_1(12))});
  ExpectValidates(TestSignatures::l_ll(),
                  {WASM_I64_SUB(WASM_LOCAL_GET(0), WASM_I64V_1(13))});
  ExpectValidates(TestSignatures::l_ll(),
                  {WASM_I64_MUL(WASM_LOCAL_GET(0), WASM_I64V_1(14))});
  ExpectValidates(TestSignatures::l_ll(),
                  {WASM_I64_DIVS(WASM_LOCAL_GET(0), WASM_I64V_1(15))});
  ExpectValidates(TestSignatures::l_ll(),
                  {WASM_I64_DIVU(WASM_LOCAL_GET(0), WASM_I64V_1(16))});
  ExpectValidates(TestSignatures::l_ll(),
                  {WASM_I64_REMS(WASM_LOCAL_GET(0), WASM_I64V_1(17))});
  ExpectValidates(TestSignatures::l_ll(),
                  {WASM_I64_REMU(WASM_LOCAL_GET(0), WASM_I64V_1(18))});
  ExpectValidates(TestSignatures::l_ll(),
                  {WASM_I64_AND(WASM_LOCAL_GET(0), WASM_I64V_1(19))});
  ExpectValidates(TestSignatures::l_ll(),
                  {WASM_I64_IOR(WASM_LOCAL_GET(0), WASM_I64V_1(20))});
  ExpectValidates(TestSignatures::l_ll(),
                  {WASM_I64_XOR(WASM_LOCAL_GET(0), WASM_I64V_1(21))});

  ExpectValidates(TestSignatures::l_ll(),
                  {WASM_I64_SHL(WASM_LOCAL_GET(0), WASM_I64V_1(22))});
  ExpectValidates(TestSignatures::l_ll(),
                  {WASM_I64_SHR(WASM_LOCAL_GET(0), WASM_I64V_1(23))});
  ExpectValidates(TestSignatures::l_ll(),
                  {WASM_I64_SAR(WASM_LOCAL_GET(0), WASM_I64V_1(24))});
  ExpectValidates(TestSignatures::l_ll(),
                  {WASM_I64_ROR(WASM_LOCAL_GET(0), WASM_I64V_1(24))});
  ExpectValidates(TestSignatures::l_ll(),
                  {WASM_I64_ROL(WASM_LOCAL_GET(0), WASM_I64V_1(24))});

  ExpectValidates(TestSignatures::i_ll(),
                  {WASM_I64_LTS(WASM_LOCAL_GET(0), WASM_I64V_1(26))});
  ExpectValidates(TestSignatures::i_ll(),
                  {WASM_I64_LES(WASM_LOCAL_GET(0), WASM_I64V_1(27))});
  ExpectValidates(TestSignatures::i_ll(),
                  {WASM_I64_LTU(WASM_LOCAL_GET(0), WASM_I64V_1(28))});
  ExpectValidates(TestSignatures::i_ll(),
                  {WASM_I64_LEU(WASM_LOCAL_GET(0), WASM_I64V_1(29))});

  ExpectValidates(TestSignatures::i_ll(),
                  {WASM_I64_GTS(WASM_LOCAL_GET(0), WASM_I64V_1(26))});
  ExpectValidates(TestSignatures::i_ll(),
                  {WASM_I64_GES(WASM_LOCAL_GET(0), WASM_I64V_1(27))});
  ExpectValidates(TestSignatures::i_ll(),
                  {WASM_I64_GTU(WASM_LOCAL_GET(0), WASM_I64V_1(28))});
  ExpectValidates(TestSignatures::i_ll(),
                  {WASM_I64_GEU(WASM_LOCAL_GET(0), WASM_I64V_1(29))});

  ExpectValidates(TestSignatures::i_ll(),
                  {WASM_I64_EQ(WASM_LOCAL_GET(0), WASM_I64V_1(25))});
  ExpectValidates(TestSignatures::i_ll(),
                  {WASM_I64_NE(WASM_LOCAL_GET(0), WASM_I64V_1(25))});
}

TEST_F(FunctionBodyDecoderTest, AllSimpleExpressions) {
// Test all simple expressions which are described by a signature.
#define DECODE_TEST(name, opcode, sig, ...)                       \
  {                                                               \
    const FunctionSig* sig = WasmOpcodes::Signature(kExpr##name); \
    if (sig->parameter_count() == 1) {                            \
      TestUnop(kExpr##name, sig);                                 \
    } else {                                                      \
      TestBinop(kExpr##name, sig);                                \
    }                                                             \
  }

  FOREACH_SIMPLE_OPCODE(DECODE_TEST);

#undef DECODE_TEST
}

TEST_F(FunctionBodyDecoderTest, MemorySize) {
  builder.AddMemory();
  uint8_t code[] = {kExprMemorySize, 0};
  ExpectValidates(TestSignatures::i_i(), code);
  ExpectFailure(TestSignatures::f_ff(), code);
}

TEST_F(FunctionBodyDecoderTest, LoadMemOffset) {
  builder.AddMemory();
  for (int offset = 0; offset < 128; offset += 7) {
    uint8_t code[] = {kExprI32Const, 0, kExprI32LoadMem, ZERO_ALIGNMENT,
                      static_cast<uint8_t>(offset)};
    ExpectValidates(TestSignatures::i_i(), code);
  }
}

TEST_F(FunctionBodyDecoderTest, LoadMemAlignment) {
  builder.AddMemory();
  struct {
    WasmOpcode instruction;
    uint32_t maximum_aligment;
  } values[] = {
      {kExprI32LoadMem8U, 0},   // --
      {kExprI32LoadMem8S, 0},   // --
      {kExprI32LoadMem16U, 1},  // --
      {kExprI32LoadMem16S, 1},  // --
      {kExprI64LoadMem8U, 0},   // --
      {kExprI64LoadMem8S, 0},   // --
      {kExprI64LoadMem16U, 1},  // --
      {kExprI64LoadMem16S, 1},  // --
      {kExprI64LoadMem32U, 2},  // --
      {kExprI64LoadMem32S, 2},  // --
      {kExprI32LoadMem, 2},     // --
      {kExprI64LoadMem, 3},     // --
      {kExprF32LoadMem, 2},     // --
      {kExprF64LoadMem, 3},     // --
  };

  for (size_t i = 0; i < arraysize(values); i++) {
    for (uint8_t alignment = 0; alignment <= 4; alignment++) {
      uint8_t code[] = {WASM_ZERO, static_cast<uint8_t>(values[i].instruction),
                        alignment, ZERO_OFFSET, WASM_DROP};
      Validate(alignment <= values[i].maximum_aligment, TestSignatures::v_i(),
               code);
    }
  }
}

TEST_F(FunctionBodyDecoderTest, StoreMemOffset) {
  builder.AddMemory();
  for (uint8_t offset = 0; offset < 128; offset += 7) {
    uint8_t code[] = {WASM_STORE_MEM_OFFSET(MachineType::Int32(), offset,
                                            WASM_ZERO, WASM_ZERO)};
    ExpectValidates(TestSignatures::v_i(), code);
  }
}

TEST_F(FunctionBodyDecoderTest, StoreMemOffset_void) {
  builder.AddMemory();
  ExpectFailure(
      TestSignatures::i_i(),
      {WASM_STORE_MEM_OFFSET(MachineType::Int32(), 0, WASM_ZERO, WASM_ZERO)});
}

TEST_F(FunctionBodyDecoderTest, LoadMemOffset_varint) {
  builder.AddMemory();
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_ZERO, kExprI32LoadMem, ZERO_ALIGNMENT, U32V_1(0x45)});
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_ZERO, kExprI32LoadMem, ZERO_ALIGNMENT, U32V_2(0x3999)});
  ExpectValidates(TestSignatures::i_i(), {WASM_ZERO, kExprI32LoadMem,
                                          ZERO_ALIGNMENT, U32V_3(0x344445)});
  ExpectValidates(TestSignatures::i_i(), {WASM_ZERO, kExprI32LoadMem,
                                          ZERO_ALIGNMENT, U32V_4(0x36666667)});
}

TEST_F(FunctionBodyDecoderTest, StoreMemOffset_varint) {
  builder.AddMemory();
  ExpectValidates(
      TestSignatures::v_i(),
      {WASM_ZERO, WASM_ZERO, kExprI32StoreMem, ZERO_ALIGNMENT, U32V_1(0x33)});
  ExpectValidates(
      TestSignatures::v_i(),
      {WASM_ZERO, WASM_ZERO, kExprI32StoreMem, ZERO_ALIGNMENT, U32V_2(0x1111)});
  ExpectValidates(TestSignatures::v_i(),
                  {WASM_ZERO, WASM_ZERO, kExprI32StoreMem, ZERO_ALIGNMENT,
                   U32V_3(0x222222)});
  ExpectValidates(TestSignatures::v_i(),
                  {WASM_ZERO, WASM_ZERO, kExprI32StoreMem, ZERO_ALIGNMENT,
                   U32V_4(0x44444444)});
}

TEST_F(FunctionBodyDecoderTest, AllLoadMemCombinations) {
  builder.AddMemory();
  for (size_t i = 0; i < arraysize(kValueTypes); i++) {
    ValueType local_type = kValueTypes[i];
    for (size_t j = 0; j < arraysize(machineTypes); j++) {
      MachineType mem_type = machineTypes[j];
      uint8_t code[] = {WASM_LOAD_MEM(mem_type, WASM_ZERO)};
      FunctionSig sig(1, 0, &local_type);
      Validate(local_type == ValueType::For(mem_type), &sig, code);
    }
  }
}

TEST_F(FunctionBodyDecoderTest, AllStoreMemCombinations) {
  builder.AddMemory();
  for (size_t i = 0; i < arraysize(kValueTypes); i++) {
    ValueType local_type = kValueTypes[i];
    for (size_t j = 0; j < arraysize(machineTypes); j++) {
      MachineType mem_type = machineTypes[j];
      uint8_t code[] = {WASM_STORE_MEM(mem_type, WASM_ZERO, WASM_LOCAL_GET(0))};
      FunctionSig sig(0, 1, &local_type);
      Validate(local_type == ValueType::For(mem_type), &sig, code);
    }
  }
}

TEST_F(FunctionBodyDecoderTest, SimpleCalls) {
  const FunctionSig* sig = TestSignatures::i_i();

  builder.AddFunction(TestSignatures::i_v());
  builder.AddFunction(TestSignatures::i_i());
  builder.AddFunction(TestSignatures::i_ii());

  ExpectValidates(sig, {WASM_CALL_FUNCTION0(0)});
  ExpectValidates(sig, {WASM_CALL_FUNCTION(1, WASM_I32V_1(27))});
  ExpectValidates(sig,
                  {WASM_CALL_FUNCTION(2, WASM_I32V_1(37), WASM_I32V_2(77))});
}

TEST_F(FunctionBodyDecoderTest, CallsWithTooFewArguments) {
  const FunctionSig* sig = TestSignatures::i_i();

  builder.AddFunction(TestSignatures::i_i());
  builder.AddFunction(TestSignatures::i_ii());
  builder.AddFunction(TestSignatures::f_ff());

  ExpectFailure(sig, {WASM_CALL_FUNCTION0(0)});
  ExpectFailure(sig, {WASM_CALL_FUNCTION(1, WASM_ZERO)});
  ExpectFailure(sig, {WASM_CALL_FUNCTION(2, WASM_LOCAL_GET(0))});
}

TEST_F(FunctionBodyDecoderTest, CallsWithMismatchedSigs2) {
  const FunctionSig* sig = TestSignatures::i_i();

  builder.AddFunction(TestSignatures::i_i());

  ExpectFailure(sig, {WASM_CALL_FUNCTION(0, WASM_I64V_1(17))});
  ExpectFailure(sig, {WASM_CALL_FUNCTION(0, WASM_F32(17.1))});
  ExpectFailure(sig, {WASM_CALL_FUNCTION(0, WASM_F64(17.1))});
}

TEST_F(FunctionBodyDecoderTest, CallsWithMismatchedSigs3) {
  const FunctionSig* sig = TestSignatures::i_i();

  builder.AddFunction(TestSignatures::i_f());

  ExpectFailure(sig, {WASM_CALL_FUNCTION(0, WASM_I32V_1(17))});
  ExpectFailure(sig, {WASM_CALL_FUNCTION(0, WASM_I64V_1(27))});
  ExpectFailure(sig, {WASM_CALL_FUNCTION(0, WASM_F64(37.2))});

  builder.AddFunction(TestSignatures::i_d());

  ExpectFailure(sig, {WASM_CALL_FUNCTION(1, WASM_I32V_1(16))});
  ExpectFailure(sig, {WASM_CALL_FUNCTION(1, WASM_I64V_1(16))});
  ExpectFailure(sig, {WASM_CALL_FUNCTION(1, WASM_F32(17.6))});
}

TEST_F(FunctionBodyDecoderTest, SimpleReturnCalls) {
  const FunctionSig* sig = TestSignatures::i_i();

  builder.AddFunction(TestSignatures::i_v());
  builder.AddFunction(TestSignatures::i_i());
  builder.AddFunction(TestSignatures::i_ii());

  ExpectValidates(sig, {WASM_RETURN_CALL_FUNCTION0(0)});
  ExpectValidates(sig, {WASM_RETURN_CALL_FUNCTION(1, WASM_I32V_1(27))});
  ExpectValidates(
      sig, {WASM_RETURN_CALL_FUNCTION(2, WASM_I32V_1(37), WASM_I32V_2(77))});
}

TEST_F(FunctionBodyDecoderTest, ReturnCallsWithTooFewArguments) {
  const FunctionSig* sig = TestSignatures::i_i();

  builder.AddFunction(TestSignatures::i_i());
  builder.AddFunction(TestSignatures::i_ii());
  builder.AddFunction(TestSignatures::f_ff());

  ExpectFailure(sig, {WASM_RETURN_CALL_FUNCTION0(0)});
  ExpectFailure(sig, {WASM_RETURN_CALL_FUNCTION(1, WASM_ZERO)});
  ExpectFailure(sig, {WASM_RETURN_CALL_FUNCTION(2, WASM_LOCAL_GET(0))});
}

TEST_F(FunctionBodyDecoderTest, ReturnCallWithSubtype) {
  auto sig = MakeSig::Returns(kWasmAnyRef);
  auto callee_sig = MakeSig::Returns(kWasmAnyRef.AsNonNull());
  builder.AddFunction(&callee_sig);

  ExpectValidates(&sig, {WASM_RETURN_CALL_FUNCTION0(0)});
}

TEST_F(FunctionBodyDecoderTest, ReturnCallsWithMismatchedSigs) {
  const FunctionSig* sig = TestSignatures::i_i();

  builder.AddFunction(TestSignatures::i_f());
  builder.AddFunction(TestSignatures::f_f());

  ExpectFailure(sig, {WASM_RETURN_CALL_FUNCTION(0, WASM_I32V_1(17))});
  ExpectFailure(sig, {WASM_RETURN_CALL_FUNCTION(0, WASM_I64V_1(27))});
  ExpectFailure(sig, {WASM_RETURN_CALL_FUNCTION(0, WASM_F64(37.2))});

  ExpectFailure(sig, {WASM_RETURN_CALL_FUNCTION(1, WASM_F64(37.2))});
  ExpectFailure(sig, {WASM_RETURN_CALL_FUNCTION(1, WASM_F32(37.2))});
  ExpectFailure(sig, {WASM_RETURN_CALL_FUNCTION(1, WASM_I32V_1(17))});
}

TEST_F(FunctionBodyDecoderTest, SimpleIndirectReturnCalls) {
  const FunctionSig* sig = TestSignatures::i_i();
  builder.AddTable(kWasmFuncRef, 20, true, 30);

  ModuleTypeIndex sig0 = builder.AddSignature(TestSignatures::i_v());
  ModuleTypeIndex sig1 = builder.AddSignature(TestSignatures::i_i());
  ModuleTypeIndex sig2 = builder.AddSignature(TestSignatures::i_ii());

  ExpectValidates(sig, {WASM_RETURN_CALL_INDIRECT(sig0, WASM_ZERO)});
  ExpectValidates(
      sig, {WASM_RETURN_CALL_INDIRECT(sig1, WASM_I32V_1(22), WASM_ZERO)});
  ExpectValidates(sig, {WASM_RETURN_CALL_INDIRECT(sig2, WASM_I32V_1(32),
                                                  WASM_I32V_2(72), WASM_ZERO)});
}

TEST_F(FunctionBodyDecoderTest, IndirectReturnCallsOutOfBounds) {
  const FunctionSig* sig = TestSignatures::i_i();
  builder.AddTable(kWasmFuncRef, 20, false, 20);

  ExpectFailure(sig, {WASM_RETURN_CALL_INDIRECT(0, WASM_ZERO)});
  builder.AddSignature(TestSignatures::i_v());
  ExpectValidates(sig, {WASM_RETURN_CALL_INDIRECT(0, WASM_ZERO)});

  ExpectFailure(sig,
                {WASM_RETURN_CALL_INDIRECT(1, WASM_I32V_1(22), WASM_ZERO)});
  builder.AddSignature(TestSignatures::i_i());
  ExpectValidates(sig,
                  {WASM_RETURN_CALL_INDIRECT(1, WASM_I32V_1(27), WASM_ZERO)});

  ExpectFailure(sig,
                {WASM_RETURN_CALL_INDIRECT(2, WASM_I32V_1(27), WASM_ZERO)});
}

TEST_F(FunctionBodyDecoderTest, IndirectReturnCallsWithMismatchedSigs3) {
  const FunctionSig* sig = TestSignatures::i_i();
  builder.AddTable(wasm::kWasmVoid);

  ModuleTypeIndex sig0 = builder.AddSignature(TestSignatures::i_f());

  ExpectFailure(sig,
                {WASM_RETURN_CALL_INDIRECT(sig0, WASM_I32V_1(17), WASM_ZERO)});
  ExpectFailure(sig,
                {WASM_RETURN_CALL_INDIRECT(sig0, WASM_I64V_1(27), WASM_ZERO)});
  ExpectFailure(sig,
                {WASM_RETURN_CALL_INDIRECT(sig0, WASM_F64(37.2), WASM_ZERO)});

  ExpectFailure(sig, {WASM_RETURN_CALL_INDIRECT(sig0, WASM_I32V_1(17))});
  ExpectFailure(sig, {WASM_RETURN_CALL_INDIRECT(sig0, WASM_I64V_1(27))});
  ExpectFailure(sig, {WASM_RETURN_CALL_INDIRECT(sig0, WASM_F64(37.2))});

  ModuleTypeIndex sig1 = builder.AddSignature(TestSignatures::i_d());

  ExpectFailure(sig,
                {WASM_RETURN_CALL_INDIRECT(sig1, WASM_I32V_1(16), WASM_ZERO)});
  ExpectFailure(sig,
                {WASM_RETURN_CALL_INDIRECT(sig1, WASM_I64V_1(16), WASM_ZERO)});
  ExpectFailure(sig,
                {WASM_RETURN_CALL_INDIRECT(sig1, WASM_F32(17.6), WASM_ZERO)});
}

TEST_F(FunctionBodyDecoderTest, IndirectReturnCallsWithoutTableCrash) {
  const FunctionSig* sig = TestSignatures::i_i();

  ModuleTypeIndex sig0 = builder.AddSignature(TestSignatures::i_v());
  ModuleTypeIndex sig1 = builder.AddSignature(TestSignatures::i_i());
  ModuleTypeIndex sig2 = builder.AddSignature(TestSignatures::i_ii());

  ExpectFailure(sig, {WASM_RETURN_CALL_INDIRECT(sig0, WASM_ZERO)});
  ExpectFailure(sig,
                {WASM_RETURN_CALL_INDIRECT(sig1, WASM_I32V_1(22), WASM_ZERO)});
  ExpectFailure(sig, {WASM_RETURN_CALL_INDIRECT(sig2, WASM_I32V_1(32),
                                                WASM_I32V_2(72), WASM_ZERO)});
}

TEST_F(FunctionBodyDecoderTest, IncompleteIndirectReturnCall) {
  const FunctionSig* sig = TestSignatures::i_i();
  builder.AddTable(wasm::kWasmVoid);

  static uint8_t code[] = {kExprReturnCallIndirect};
  ExpectFailure(sig, base::ArrayVector(code), kOmitEnd);
}

TEST_F(FunctionBodyDecoderTest, MultiReturn) {
  ValueType storage[] = {kWasmI32, kWasmI32};
  FunctionSig sig_ii_v(2, 0, storage);
  FunctionSig sig_v_ii(0, 2, storage);

  builder.AddFunction(&sig_v_ii);
  builder.AddFunction(&sig_ii_v);

  ExpectValidates(&sig_ii_v, {WASM_CALL_FUNCTION0(1)});
  ExpectValidates(TestSignatures::v_v(),
                  {WASM_CALL_FUNCTION0(1), WASM_DROP, WASM_DROP});
  ExpectValidates(TestSignatures::v_v(),
                  {WASM_CALL_FUNCTION0(1), kExprCallFunction, 0});
}

TEST_F(FunctionBodyDecoderTest, MultiReturnType) {
  for (size_t a = 0; a < arraysize(kValueTypes); a++) {
    for (size_t b = 0; b < arraysize(kValueTypes); b++) {
      for (size_t c = 0; c < arraysize(kValueTypes); c++) {
        for (size_t d = 0; d < arraysize(kValueTypes); d++) {
          ValueType storage_ab[] = {kValueTypes[a], kValueTypes[b]};
          FunctionSig sig_ab_v(2, 0, storage_ab);
          ValueType storage_cd[] = {kValueTypes[c], kValueTypes[d]};
          FunctionSig sig_cd_v(2, 0, storage_cd);

          TestModuleBuilder builder;
          module = builder.module();
          builder.AddFunction(&sig_cd_v);

          ExpectValidates(&sig_cd_v, {WASM_CALL_FUNCTION0(0)});

          if (IsSubtypeOf(kValueTypes[c], kValueTypes[a], module) &&
              IsSubtypeOf(kValueTypes[d], kValueTypes[b], module)) {
            ExpectValidates(&sig_ab_v, {WASM_CALL_FUNCTION0(0)});
          } else {
            ExpectFailure(&sig_ab_v, {WASM_CALL_FUNCTION0(0)});
          }
        }
      }
    }
  }
}

TEST_F(FunctionBodyDecoderTest, SimpleIndirectCalls) {
  const FunctionSig* sig = TestSignatures::i_i();
  builder.AddTable(kWasmFuncRef, 20, false, 20);

  ModuleTypeIndex sig0 = builder.AddSignature(TestSignatures::i_v());
  ModuleTypeIndex sig1 = builder.AddSignature(TestSignatures::i_i());
  ModuleTypeIndex sig2 = builder.AddSignature(TestSignatures::i_ii());

  ExpectValidates(sig, {WASM_CALL_INDIRECT(sig0, WASM_ZERO)});
  ExpectValidates(sig, {WASM_CALL_INDIRECT(sig1, WASM_I32V_1(22), WASM_ZERO)});
  ExpectValidates(sig, {WASM_CALL_INDIRECT(sig2, WASM_I32V_1(32),
                                           WASM_I32V_2(72), WASM_ZERO)});
}

TEST_F(FunctionBodyDecoderTest, IndirectCallsOutOfBounds) {
  const FunctionSig* sig = TestSignatures::i_i();
  builder.AddTable(kWasmFuncRef, 20, false, 20);

  ExpectFailure(sig, {WASM_CALL_INDIRECT(0, WASM_ZERO)});
  builder.AddSignature(TestSignatures::i_v());
  ExpectValidates(sig, {WASM_CALL_INDIRECT(0, WASM_ZERO)});

  ExpectFailure(sig, {WASM_CALL_INDIRECT(1, WASM_I32V_1(22), WASM_ZERO)});
  builder.AddSignature(TestSignatures::i_i());
  ExpectValidates(sig, {WASM_CALL_INDIRECT(1, WASM_I32V_1(27), WASM_ZERO)});

  ExpectFailure(sig, {WASM_CALL_INDIRECT(2, WASM_I32V_1(27), WASM_ZERO)});
}

TEST_F(FunctionBodyDecoderTest, IndirectCallsWithMismatchedSigs1) {
  const FunctionSig* sig = TestSignatures::i_i();
  builder.AddTable(wasm::kWasmVoid);

  ModuleTypeIndex sig0 = builder.AddSignature(TestSignatures::i_f());

  ExpectFailure(sig, {WASM_CALL_INDIRECT(sig0, WASM_I32V_1(17), WASM_ZERO)});
  ExpectFailure(sig, {WASM_CALL_INDIRECT(sig0, WASM_I64V_1(27), WASM_ZERO)});
  ExpectFailure(sig, {WASM_CALL_INDIRECT(sig0, WASM_F64(37.2), WASM_ZERO)});

  ExpectFailure(sig, {WASM_CALL_INDIRECT(sig0, WASM_I32V_1(17))});
  ExpectFailure(sig, {WASM_CALL_INDIRECT(sig0, WASM_I64V_1(27))});
  ExpectFailure(sig, {WASM_CALL_INDIRECT(sig0, WASM_F64(37.2))});

  uint8_t sig1 = builder.AddFunction(TestSignatures::i_d());

  ExpectFailure(sig, {WASM_CALL_INDIRECT(sig1, WASM_I32V_1(16), WASM_ZERO)});
  ExpectFailure(sig, {WASM_CALL_INDIRECT(sig1, WASM_I64V_1(16), WASM_ZERO)});
  ExpectFailure(sig, {WASM_CALL_INDIRECT(sig1, WASM_F32(17.6), WASM_ZERO)});
}

TEST_F(FunctionBodyDecoderTest, IndirectCallsWithMismatchedSigs2) {
  ModuleTypeIndex table_type_index =
      builder.AddSignature(TestSignatures::i_i());
  uint8_t table_index =
      builder.AddTable(ValueType::RefNull(FuncHeapType(table_type_index)));

  ExpectValidates(TestSignatures::i_v(),
                  {WASM_CALL_INDIRECT_TABLE(table_index, table_type_index,
                                            WASM_I32V_1(42), WASM_ZERO)});

  ModuleTypeIndex wrong_type_index =
      builder.AddSignature(TestSignatures::i_ii());
  // Note: this would trap at runtime, but does validate.
  ExpectValidates(
      TestSignatures::i_v(),
      {WASM_CALL_INDIRECT_TABLE(table_index, wrong_type_index, WASM_I32V_1(41),
                                WASM_I32V_1(42), WASM_ZERO)});

  uint8_t non_function_table_index = builder.AddTable(kWasmExternRef);
  ExpectFailure(
      TestSignatures::i_v(),
      {WASM_CALL_INDIRECT_TABLE(non_function_table_index, table_type_index,
                                WASM_I32V_1(42), WASM_ZERO)},
      kAppendEnd,
      "call_indirect: immediate table #1 is not of a function type");
}

TEST_F(FunctionBodyDecoderTest, TablesWithFunctionSubtyping) {
  HeapType empty_struct = builder.AddStruct({});
  HeapType super_struct = builder.AddStruct({F(kWasmI32, true)}, empty_struct);
  HeapType sub_struct =
      builder.AddStruct({F(kWasmI32, true), F(kWasmF64, true)}, super_struct);
  ModuleTypeIndex super_struct_index = super_struct.ref_index();

  ModuleTypeIndex table_supertype_index = builder.AddSignature(
      FunctionSig::Build(zone(), {ValueType::RefNull(empty_struct)},
                         {ValueType::RefNull(sub_struct)}));
  ModuleTypeIndex table_type_index = builder.AddSignature(
      FunctionSig::Build(zone(), {ValueType::RefNull(super_struct)},
                         {ValueType::RefNull(sub_struct)}),
      table_supertype_index);
  HeapType table_supertype = FuncHeapType(table_supertype_index);
  HeapType table_type = FuncHeapType(table_type_index);
  auto function_sig =
      FunctionSig::Build(zone(), {ValueType::RefNull(sub_struct)},
                         {ValueType::RefNull(super_struct)});
  ModuleTypeIndex function_type =
      builder.AddSignature(function_sig, table_type_index);

  uint8_t function = builder.AddFunction(function_type);

  uint8_t table = builder.AddTable(ValueType::RefNull(table_type));

  // We can call-indirect from a typed function table with an immediate type
  // that is a subtype of the table type.
  ExpectValidates(
      FunctionSig::Build(zone(), {ValueType::RefNull(sub_struct)}, {}),
      {WASM_CALL_INDIRECT_TABLE(table, function_type,
                                WASM_STRUCT_NEW_DEFAULT(super_struct_index),
                                WASM_ZERO)});

  // table.set's subtyping works as expected.
  ExpectValidates(
      TestSignatures::v_i(),
      {WASM_TABLE_SET(0, WASM_LOCAL_GET(0), WASM_REF_FUNC(function))});
  // table.get's subtyping works as expected.
  ExpectValidates(
      FunctionSig::Build(zone(), {ValueType::RefNull(table_supertype)},
                         {kWasmI32}),
      {WASM_TABLE_GET(0, WASM_LOCAL_GET(0))});
}

TEST_F(FunctionBodyDecoderTest, IndirectCallsWithoutTableCrash) {
  const FunctionSig* sig = TestSignatures::i_i();

  ModuleTypeIndex sig0 = builder.AddSignature(TestSignatures::i_v());
  ModuleTypeIndex sig1 = builder.AddSignature(TestSignatures::i_i());
  ModuleTypeIndex sig2 = builder.AddSignature(TestSignatures::i_ii());

  ExpectFailure(sig, {WASM_CALL_INDIRECT(sig0, WASM_ZERO)});
  ExpectFailure(sig, {WASM_CALL_INDIRECT(sig1, WASM_I32V_1(22), WASM_ZERO)});
  ExpectFailure(sig, {WASM_CALL_INDIRECT(sig2, WASM_I32V_1(32), WASM_I32V_2(72),
                                         WASM_ZERO)});
}

TEST_F(FunctionBodyDecoderTest, IncompleteIndirectCall) {
  const FunctionSig* sig = TestSignatures::i_i();
  builder.AddTable(wasm::kWasmVoid);

  static uint8_t code[] = {kExprCallIndirect};
  ExpectFailure(sig, base::ArrayVector(code), kOmitEnd);
}

TEST_F(FunctionBodyDecoderTest, IncompleteStore) {
  const FunctionSig* sig = TestSignatures::i_i();
  builder.AddMemory();
  builder.AddTable(wasm::kWasmVoid);

  static uint8_t code[] = {kExprI32StoreMem};
  ExpectFailure(sig, base::ArrayVector(code), kOmitEnd);
}

TEST_F(FunctionBodyDecoderTest, IncompleteI8x16Shuffle) {
  const FunctionSig* sig = TestSignatures::i_i();
  builder.AddMemory();
  builder.AddTable(wasm::kWasmVoid);

  static uint8_t code[] = {kSimdPrefix,
                           static_cast<uint8_t>(kExprI8x16Shuffle & 0xff)};
  ExpectFailure(sig, base::ArrayVector(code), kOmitEnd);
}

TEST_F(FunctionBodyDecoderTest, SimpleImportCalls) {
  const FunctionSig* sig = TestSignatures::i_i();

  uint8_t f0 = builder.AddImport(TestSignatures::i_v());
  uint8_t f1 = builder.AddImport(TestSignatures::i_i());
  uint8_t f2 = builder.AddImport(TestSignatures::i_ii());

  ExpectValidates(sig, {WASM_CALL_FUNCTION0(f0)});
  ExpectValidates(sig, {WASM_CALL_FUNCTION(f1, WASM_I32V_1(22))});
  ExpectValidates(sig,
                  {WASM_CALL_FUNCTION(f2, WASM_I32V_1(32), WASM_I32V_2(72))});
}

TEST_F(FunctionBodyDecoderTest, ImportCallsWithMismatchedSigs3) {
  const FunctionSig* sig = TestSignatures::i_i();

  uint8_t f0 = builder.AddImport(TestSignatures::i_f());

  ExpectFailure(sig, {WASM_CALL_FUNCTION0(f0)});
  ExpectFailure(sig, {WASM_CALL_FUNCTION(f0, WASM_I32V_1(17))});
  ExpectFailure(sig, {WASM_CALL_FUNCTION(f0, WASM_I64V_1(27))});
  ExpectFailure(sig, {WASM_CALL_FUNCTION(f0, WASM_F64(37.2))});

  uint8_t f1 = builder.AddImport(TestSignatures::i_d());

  ExpectFailure(sig, {WASM_CALL_FUNCTION0(f1)});
  ExpectFailure(sig, {WASM_CALL_FUNCTION(f1, WASM_I32V_1(16))});
  ExpectFailure(sig, {WASM_CALL_FUNCTION(f1, WASM_I64V_1(16))});
  ExpectFailure(sig, {WASM_CALL_FUNCTION(f1, WASM_F32(17.6))});
}

TEST_F(FunctionBodyDecoderTest, Int32Globals) {
  const FunctionSig* sig = TestSignatures::i_i();

  builder.AddGlobal(kWasmI32);

  ExpectValidates(sig, {WASM_GLOBAL_GET(0)});
  ExpectFailure(sig, {WASM_GLOBAL_SET(0, WASM_LOCAL_GET(0))});
  ExpectValidates(sig, {WASM_GLOBAL_SET(0, WASM_LOCAL_GET(0)), WASM_ZERO});
}

TEST_F(FunctionBodyDecoderTest, ImmutableGlobal) {
  const FunctionSig* sig = TestSignatures::v_v();

  uint32_t g0 = builder.AddGlobal(kWasmI32, true);
  uint32_t g1 = builder.AddGlobal(kWasmI32, false);

  ExpectValidates(sig, {WASM_GLOBAL_SET(g0, WASM_ZERO)});
  ExpectFailure(sig, {WASM_GLOBAL_SET(g1, WASM_ZERO)});
}

TEST_F(FunctionBodyDecoderTest, Int32Globals_fail) {
  const FunctionSig* sig = TestSignatures::i_i();

  builder.AddGlobal(kWasmI64);
  builder.AddGlobal(kWasmI64);
  builder.AddGlobal(kWasmF32);
  builder.AddGlobal(kWasmF64);

  ExpectFailure(sig, {WASM_GLOBAL_GET(0)});
  ExpectFailure(sig, {WASM_GLOBAL_GET(1)});
  ExpectFailure(sig, {WASM_GLOBAL_GET(2)});
  ExpectFailure(sig, {WASM_GLOBAL_GET(3)});

  ExpectFailure(sig, {WASM_GLOBAL_SET(0, WASM_LOCAL_GET(0)), WASM_ZERO});
  ExpectFailure(sig, {WASM_GLOBAL_SET(1, WASM_LOCAL_GET(0)), WASM_ZERO});
  ExpectFailure(sig, {WASM_GLOBAL_SET(2, WASM_LOCAL_GET(0)), WASM_ZERO});
  ExpectFailure(sig, {WASM_GLOBAL_SET(3, WASM_LOCAL_GET(0)), WASM_ZERO});
}

TEST_F(FunctionBodyDecoderTest, Int64Globals) {
  const FunctionSig* sig = TestSignatures::l_l();

  builder.AddGlobal(kWasmI64);
  builder.AddGlobal(kWasmI64);

  ExpectValidates(sig, {WASM_GLOBAL_GET(0)});
  ExpectValidates(sig, {WASM_GLOBAL_GET(1)});

  ExpectValidates(sig,
                  {WASM_GLOBAL_SET(0, WASM_LOCAL_GET(0)), WASM_LOCAL_GET(0)});
  ExpectValidates(sig,
                  {WASM_GLOBAL_SET(1, WASM_LOCAL_GET(0)), WASM_LOCAL_GET(0)});
}

TEST_F(FunctionBodyDecoderTest, Float32Globals) {
  const FunctionSig* sig = TestSignatures::f_ff();

  builder.AddGlobal(kWasmF32);

  ExpectValidates(sig, {WASM_GLOBAL_GET(0)});
  ExpectValidates(sig,
                  {WASM_GLOBAL_SET(0, WASM_LOCAL_GET(0)), WASM_LOCAL_GET(0)});
}

TEST_F(FunctionBodyDecoderTest, Float64Globals) {
  const FunctionSig* sig = TestSignatures::d_dd();

  builder.AddGlobal(kWasmF64);

  ExpectValidates(sig, {WASM_GLOBAL_GET(0)});
  ExpectValidates(sig,
                  {WASM_GLOBAL_SET(0, WASM_LOCAL_GET(0)), WASM_LOCAL_GET(0)});
}

TEST_F(FunctionBodyDecoderTest, NullRefGlobals) {
  ValueType nullRefs[] = {kWasmNullRef, kWasmNullRef, kWasmNullRef};
  FunctionSig sig(1, 2, nullRefs);
  builder.AddGlobal(kWasmNullRef);
  ExpectValidates(&sig, {WASM_GLOBAL_GET(0)});
  ExpectValidates(&sig,
                  {WASM_GLOBAL_SET(0, WASM_LOCAL_GET(0)), WASM_LOCAL_GET(0)});
  ExpectValidates(
      &sig, {WASM_GLOBAL_SET(0, WASM_REF_NULL(kNoneCode)), WASM_LOCAL_GET(0)});
}

TEST_F(FunctionBodyDecoderTest, NullExternRefGlobals) {
  ValueType nullExternRefs[] = {kWasmNullExternRef, kWasmNullExternRef,
                                kWasmNullExternRef};
  FunctionSig sig(1, 2, nullExternRefs);
  builder.AddGlobal(kWasmNullExternRef);
  ExpectValidates(&sig, {WASM_GLOBAL_GET(0)});
  ExpectValidates(&sig,
                  {WASM_GLOBAL_SET(0, WASM_LOCAL_GET(0)), WASM_LOCAL_GET(0)});
  ExpectValidates(&sig, {WASM_GLOBAL_SET(0, WASM_REF_NULL(kNoExternCode)),
                         WASM_LOCAL_GET(0)});
}

TEST_F(FunctionBodyDecoderTest, NullFuncRefGlobals) {
  ValueType nullFuncRefs[] = {kWasmNullFuncRef, kWasmNullFuncRef,
                              kWasmNullFuncRef};
  FunctionSig sig(1, 2, nullFuncRefs);
  builder.AddGlobal(kWasmNullFuncRef);
  ExpectValidates(&sig, {WASM_GLOBAL_GET(0)});
  ExpectValidates(&sig,
                  {WASM_GLOBAL_SET(0, WASM_LOCAL_GET(0)), WASM_LOCAL_GET(0)});
  ExpectValidates(&sig, {WASM_GLOBAL_SET(0, WASM_REF_NULL(kNoFuncCode)),
                         WASM_LOCAL_GET(0)});
}

TEST_F(FunctionBodyDecoderTest, NullExnRefGlobals) {
  ValueType nullFuncRefs[] = {kWasmNullExnRef, kWasmNullExnRef,
                              kWasmNullExnRef};
  FunctionSig sig(1, 2, nullFuncRefs);
  builder.AddGlobal(kWasmNullExnRef);
  ExpectValidates(&sig, {WASM_GLOBAL_GET(0)});
  ExpectValidates(&sig,
                  {WASM_GLOBAL_SET(0, WASM_LOCAL_GET(0)), WASM_LOCAL_GET(0)});
  ExpectValidates(
      &sig, {WASM_GLOBAL_SET(0, WASM_REF_NULL(kNoExnCode)), WASM_LOCAL_GET(0)});
}

TEST_F(FunctionBodyDecoderTest, AllGetGlobalCombinations) {
  for (size_t i = 0; i < arraysize(kValueTypes); i++) {
    ValueType local_type = kValueTypes[i];
    for (size_t j = 0; j < arraysize(kValueTypes); j++) {
      ValueType global_type = kValueTypes[j];
      FunctionSig sig(1, 0, &local_type);
      TestModuleBuilder builder;
      module = builder.module();
      builder.AddGlobal(global_type);
      Validate(IsSubtypeOf(global_type, local_type, module), &sig,
               {WASM_GLOBAL_GET(0)});
    }
  }
}

TEST_F(FunctionBodyDecoderTest, AllSetGlobalCombinations) {
  for (size_t i = 0; i < arraysize(kValueTypes); i++) {
    ValueType local_type = kValueTypes[i];
    for (size_t j = 0; j < arraysize(kValueTypes); j++) {
      ValueType global_type = kValueTypes[j];
      FunctionSig sig(0, 1, &local_type);
      TestModuleBuilder builder;
      module = builder.module();
      builder.AddGlobal(global_type);
      Validate(IsSubtypeOf(local_type, global_type, module), &sig,
               {WASM_GLOBAL_SET(0, WASM_LOCAL_GET(0))});
    }
  }
}

TEST_F(FunctionBodyDecoderTest, TableSet) {
  ModuleTypeIndex tab_type = builder.AddSignature(TestSignatures::i_i());
  uint8_t tab_ref1 = builder.AddTable(kWasmExternRef, 10, true, 20);
  uint8_t tab_func1 = builder.AddTable(kWasmFuncRef, 20, true, 30);
  uint8_t tab_func2 = builder.AddTable(kWasmFuncRef, 10, false, 20);
  uint8_t tab_ref2 = builder.AddTable(kWasmExternRef, 10, false, 20);
  HeapType tab_heaptype = FuncHeapType(tab_type);
  uint8_t tab_typed_func =
      builder.AddTable(ValueType::RefNull(tab_heaptype), 10, false, 20);

  ValueType sig_types[]{kWasmExternRef, kWasmFuncRef, kWasmI32,
                        ValueType::Ref(tab_heaptype)};
  FunctionSig sig(0, 4, sig_types);
  uint8_t local_ref = 0;
  uint8_t local_func = 1;
  uint8_t local_int = 2;
  uint8_t local_typed_func = 3;

  ExpectValidates(&sig, {WASM_TABLE_SET(tab_ref1, WASM_I32V(6),
                                        WASM_LOCAL_GET(local_ref))});
  ExpectValidates(&sig, {WASM_TABLE_SET(tab_func1, WASM_I32V(5),
                                        WASM_LOCAL_GET(local_func))});
  ExpectValidates(&sig, {WASM_TABLE_SET(tab_func2, WASM_I32V(7),
                                        WASM_LOCAL_GET(local_func))});
  ExpectValidates(&sig, {WASM_TABLE_SET(tab_ref2, WASM_I32V(8),
                                        WASM_LOCAL_GET(local_ref))});
  ExpectValidates(&sig, {WASM_TABLE_SET(tab_typed_func, WASM_I32V(8),
                                        WASM_LOCAL_GET(local_typed_func))});
  ExpectValidates(&sig, {WASM_TABLE_SET(tab_func1, WASM_I32V(8),
                                        WASM_LOCAL_GET(local_typed_func))});

  // Only values of the correct type can be set to a table.
  ExpectFailure(&sig, {WASM_TABLE_SET(tab_ref1, WASM_I32V(4),
                                      WASM_LOCAL_GET(local_func))});
  ExpectFailure(&sig, {WASM_TABLE_SET(tab_func1, WASM_I32V(9),
                                      WASM_LOCAL_GET(local_ref))});
  ExpectFailure(&sig, {WASM_TABLE_SET(tab_func2, WASM_I32V(3),
                                      WASM_LOCAL_GET(local_ref))});
  ExpectFailure(&sig, {WASM_TABLE_SET(tab_ref2, WASM_I32V(2),
                                      WASM_LOCAL_GET(local_func))});
  ExpectFailure(&sig, {WASM_TABLE_SET(tab_ref1, WASM_I32V(9),
                                      WASM_LOCAL_GET(local_int))});
  ExpectFailure(&sig, {WASM_TABLE_SET(tab_func1, WASM_I32V(3),
                                      WASM_LOCAL_GET(local_int))});
  ExpectFailure(&sig, {WASM_TABLE_SET(tab_typed_func, WASM_I32V(3),
                                      WASM_LOCAL_GET(local_func))});

  // Out-of-bounds table index should fail.
  uint8_t oob_tab = 37;
  ExpectFailure(
      &sig, {WASM_TABLE_SET(oob_tab, WASM_I32V(9), WASM_LOCAL_GET(local_ref))});
  ExpectFailure(&sig, {WASM_TABLE_SET(oob_tab, WASM_I32V(3),
                                      WASM_LOCAL_GET(local_func))});
}

TEST_F(FunctionBodyDecoderTest, TableGet) {
  ModuleTypeIndex tab_type = builder.AddSignature(TestSignatures::i_i());
  uint8_t tab_ref1 = builder.AddTable(kWasmExternRef, 10, true, 20);
  uint8_t tab_func1 = builder.AddTable(kWasmFuncRef, 20, true, 30);
  uint8_t tab_func2 = builder.AddTable(kWasmFuncRef, 10, false, 20);
  uint8_t tab_ref2 = builder.AddTable(kWasmExternRef, 10, false, 20);
  HeapType tab_heaptype = FuncHeapType(tab_type);
  uint8_t tab_typed_func =
      builder.AddTable(ValueType::RefNull(tab_heaptype), 10, false, 20);

  ValueType sig_types[]{kWasmExternRef, kWasmFuncRef, kWasmI32,
                        ValueType::RefNull(tab_heaptype)};
  FunctionSig sig(0, 4, sig_types);
  uint8_t local_ref = 0;
  uint8_t local_func = 1;
  uint8_t local_int = 2;
  uint8_t local_typed_func = 3;

  ExpectValidates(
      &sig,
      {WASM_LOCAL_SET(local_ref, WASM_TABLE_GET(tab_ref1, WASM_I32V(6)))});
  ExpectValidates(
      &sig,
      {WASM_LOCAL_SET(local_ref, WASM_TABLE_GET(tab_ref2, WASM_I32V(8)))});
  ExpectValidates(
      &sig,
      {WASM_LOCAL_SET(local_func, WASM_TABLE_GET(tab_func1, WASM_I32V(5)))});
  ExpectValidates(
      &sig,
      {WASM_LOCAL_SET(local_func, WASM_TABLE_GET(tab_func2, WASM_I32V(7)))});
  ExpectValidates(
      &sig, {WASM_LOCAL_SET(local_ref, WASM_SEQ(WASM_I32V(6), kExprTableGet,
                                                U32V_2(tab_ref1)))});
  ExpectValidates(
      &sig, {WASM_LOCAL_SET(local_func,
                            WASM_TABLE_GET(tab_typed_func, WASM_I32V(7)))});
  ExpectValidates(
      &sig, {WASM_LOCAL_SET(local_typed_func,
                            WASM_TABLE_GET(tab_typed_func, WASM_I32V(7)))});

  // We cannot store references as any other type.
  ExpectFailure(&sig, {WASM_LOCAL_SET(local_func,
                                      WASM_TABLE_GET(tab_ref1, WASM_I32V(4)))});
  ExpectFailure(&sig, {WASM_LOCAL_SET(
                          local_ref, WASM_TABLE_GET(tab_func1, WASM_I32V(9)))});
  ExpectFailure(&sig, {WASM_LOCAL_SET(
                          local_ref, WASM_TABLE_GET(tab_func2, WASM_I32V(3)))});
  ExpectFailure(&sig, {WASM_LOCAL_SET(local_func,
                                      WASM_TABLE_GET(tab_ref2, WASM_I32V(2)))});

  ExpectFailure(&sig, {WASM_LOCAL_SET(local_int,
                                      WASM_TABLE_GET(tab_ref1, WASM_I32V(9)))});
  ExpectFailure(&sig, {WASM_LOCAL_SET(
                          local_int, WASM_TABLE_GET(tab_func1, WASM_I32V(3)))});
  ExpectFailure(&sig,
                {WASM_LOCAL_SET(local_typed_func,
                                WASM_TABLE_GET(tab_func1, WASM_I32V(3)))});

  // Out-of-bounds table index should fail.
  uint8_t oob_tab = 37;
  ExpectFailure(
      &sig, {WASM_LOCAL_SET(local_ref, WASM_TABLE_GET(oob_tab, WASM_I32V(9)))});
  ExpectFailure(&sig, {WASM_LOCAL_SET(local_func,
                                      WASM_TABLE_GET(oob_tab, WASM_I32V(3)))});
}

TEST_F(FunctionBodyDecoderTest, MultiTableCallIndirect) {
  uint8_t tab_ref = builder.AddTable(kWasmExternRef, 10, true, 20);
  uint8_t tab_func = builder.AddTable(kWasmFuncRef, 20, true, 30);

  ValueType sig_types[]{kWasmExternRef, kWasmFuncRef, kWasmI32};
  FunctionSig sig(0, 3, sig_types);
  uint8_t sig_index = builder.AddSignature(TestSignatures::i_v()).index;

  // We can store funcref values as externref, but not the other way around.
  ExpectValidates(TestSignatures::i_v(),
                  {kExprI32Const, 0, kExprCallIndirect, sig_index, tab_func});

  ExpectFailure(TestSignatures::i_v(),
                {kExprI32Const, 0, kExprCallIndirect, sig_index, tab_ref});
}

TEST_F(FunctionBodyDecoderTest, WasmMemoryGrow) {
  builder.AddMemory();

  uint8_t code[] = {WASM_LOCAL_GET(0), kExprMemoryGrow, 0};
  ExpectValidates(TestSignatures::i_i(), code);
  ExpectFailure(TestSignatures::i_d(), code);
}

TEST_F(FunctionBodyDecoderTest, BreakEnd) {
  ExpectValidates(
      TestSignatures::i_i(),
      {WASM_BLOCK_I(WASM_I32_ADD(WASM_BRV(0, WASM_ZERO), WASM_ZERO))});
  ExpectValidates(
      TestSignatures::i_i(),
      {WASM_BLOCK_I(WASM_I32_ADD(WASM_ZERO, WASM_BRV(0, WASM_ZERO)))});
}

TEST_F(FunctionBodyDecoderTest, BreakIfBinop) {
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_BLOCK_I(WASM_I32_ADD(
                      WASM_BRV_IF(0, WASM_ZERO, WASM_ZERO), WASM_ZERO))});
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_BLOCK_I(WASM_I32_ADD(
                      WASM_ZERO, WASM_BRV_IF(0, WASM_ZERO, WASM_ZERO)))});
  ExpectValidates(
      TestSignatures::f_ff(),
      {WASM_BLOCK_F(WASM_F32_ABS(WASM_BRV_IF(0, WASM_F32(0.0f), WASM_ZERO)))});
}

TEST_F(FunctionBodyDecoderTest, BreakIfBinop_fail) {
  ExpectFailure(
      TestSignatures::f_ff(),
      {WASM_BLOCK_F(WASM_F32_ABS(WASM_BRV_IF(0, WASM_ZERO, WASM_ZERO)))});
  ExpectFailure(
      TestSignatures::i_i(),
      {WASM_BLOCK_I(WASM_F32_ABS(WASM_BRV_IF(0, WASM_F32(0.0f), WASM_ZERO)))});
}

TEST_F(FunctionBodyDecoderTest, BreakIfUnrNarrow) {
  ExpectFailure(
      TestSignatures::f_ff(),
      {WASM_BLOCK_I(WASM_BRV_IF(0, WASM_UNREACHABLE, WASM_UNREACHABLE),
                    WASM_RETURN0),
       WASM_F32(0.0)});
}

TEST_F(FunctionBodyDecoderTest, BreakNesting1) {
  for (int i = 0; i < 5; i++) {
    // (block[2] (loop[2] (if (get p) break[N]) (set p 1)) p)
    uint8_t code[] = {WASM_BLOCK_I(
        WASM_LOOP(WASM_IF(WASM_LOCAL_GET(0), WASM_BRV(i + 1, WASM_ZERO)),
                  WASM_LOCAL_SET(0, WASM_I32V_1(1))),
        WASM_ZERO)};
    Validate(i < 3, TestSignatures::i_i(), code);
  }
}

TEST_F(FunctionBodyDecoderTest, BreakNesting2) {
  for (int i = 0; i < 7; i++) {
    uint8_t code[] = {B1(WASM_LOOP(WASM_IF(WASM_ZERO, WASM_BR(i)), WASM_NOP))};
    Validate(i <= 3, TestSignatures::v_v(), code);
  }
}

TEST_F(FunctionBodyDecoderTest, BreakNesting3) {
  for (int i = 0; i < 7; i++) {
    // (block[1] (loop[1] (block[1] (if 0 break[N])
    uint8_t code[] = {
        WASM_BLOCK(WASM_LOOP(B1(WASM_IF(WASM_ZERO, WASM_BR(i + 1)))))};
    Validate(i < 4, TestSignatures::v_v(), code);
  }
}

TEST_F(FunctionBodyDecoderTest, BreaksWithMultipleTypes) {
  ExpectFailure(TestSignatures::i_i(),
                {B2(WASM_BRV_IF_ZERO(0, WASM_I32V_1(7)), WASM_F32(7.7))});

  ExpectFailure(TestSignatures::i_i(),
                {B2(WASM_BRV_IF_ZERO(0, WASM_I32V_1(7)),
                    WASM_BRV_IF_ZERO(0, WASM_F32(7.7)))});
  ExpectFailure(TestSignatures::i_i(),
                {B3(WASM_BRV_IF_ZERO(0, WASM_I32V_1(8)),
                    WASM_BRV_IF_ZERO(0, WASM_I32V_1(0)),
                    WASM_BRV_IF_ZERO(0, WASM_F32(7.7)))});
  ExpectFailure(TestSignatures::i_i(),
                {B3(WASM_BRV_IF_ZERO(0, WASM_I32V_1(9)),
                    WASM_BRV_IF_ZERO(0, WASM_F32(7.7)),
                    WASM_BRV_IF_ZERO(0, WASM_I32V_1(11)))});
}

TEST_F(FunctionBodyDecoderTest, BreakNesting_6_levels) {
  for (int mask = 0; mask < 64; mask++) {
    for (int i = 0; i < 14; i++) {
      uint8_t code[] = {WASM_BLOCK(WASM_BLOCK(
          WASM_BLOCK(WASM_BLOCK(WASM_BLOCK(WASM_BLOCK(WASM_BR(i)))))))};

      int depth = 6;
      int m = mask;
      for (size_t pos = 0; pos < sizeof(code) - 1; pos++) {
        if (code[pos] != kExprBlock) continue;
        if (m & 1) {
          code[pos] = kExprLoop;
          code[pos + 1] = kVoidCode;
        }
        m >>= 1;
      }

      Validate(i <= depth, TestSignatures::v_v(), code);
    }
  }
}

TEST_F(FunctionBodyDecoderTest, Break_TypeCheck) {
  for (const FunctionSig* sig :
       {TestSignatures::i_i(), TestSignatures::l_l(), TestSignatures::f_ff(),
        TestSignatures::d_dd()}) {
    // unify X and X => OK
    uint8_t code[] = {WASM_BLOCK_T(
        sig->GetReturn(), WASM_IF(WASM_ZERO, WASM_BRV(0, WASM_LOCAL_GET(0))),
        WASM_LOCAL_GET(0))};
    ExpectValidates(sig, code);
  }

  // unify i32 and f32 => fail
  ExpectFailure(TestSignatures::i_i(),
                {WASM_BLOCK_I(WASM_IF(WASM_ZERO, WASM_BRV(0, WASM_ZERO)),
                              WASM_F32(1.2))});

  // unify f64 and f64 => OK
  ExpectValidates(
      TestSignatures::d_dd(),
      {WASM_BLOCK_D(WASM_IF(WASM_ZERO, WASM_BRV(0, WASM_LOCAL_GET(0))),
                    WASM_F64(1.2))});
}

TEST_F(FunctionBodyDecoderTest, Break_TypeCheckAll1) {
  for (size_t i = 0; i < arraysize(kValueTypes); i++) {
    for (size_t j = 0; j < arraysize(kValueTypes); j++) {
      ValueType storage[] = {kValueTypes[i], kValueTypes[i], kValueTypes[j]};
      FunctionSig sig(1, 2, storage);
      uint8_t code[] = {WASM_BLOCK_T(
          sig.GetReturn(), WASM_IF(WASM_ZERO, WASM_BRV(0, WASM_LOCAL_GET(0))),
          WASM_LOCAL_GET(1))};

      Validate(IsSubtypeOf(kValueTypes[j], kValueTypes[i], module), &sig, code);
    }
  }
}

TEST_F(FunctionBodyDecoderTest, Break_TypeCheckAll2) {
  for (size_t i = 0; i < arraysize(kValueTypes); i++) {
    for (size_t j = 0; j < arraysize(kValueTypes); j++) {
      ValueType storage[] = {kValueTypes[i], kValueTypes[i], kValueTypes[j]};
      FunctionSig sig(1, 2, storage);
      uint8_t code[] = {WASM_IF_ELSE_T(sig.GetReturn(0), WASM_ZERO,
                                       WASM_BRV_IF_ZERO(0, WASM_LOCAL_GET(0)),
                                       WASM_LOCAL_GET(1))};

      Validate(IsSubtypeOf(kValueTypes[j], kValueTypes[i], module), &sig, code);
    }
  }
}

TEST_F(FunctionBodyDecoderTest, Break_TypeCheckAll3) {
  for (size_t i = 0; i < arraysize(kValueTypes); i++) {
    for (size_t j = 0; j < arraysize(kValueTypes); j++) {
      ValueType storage[] = {kValueTypes[i], kValueTypes[i], kValueTypes[j]};
      FunctionSig sig(1, 2, storage);
      uint8_t code[] = {WASM_IF_ELSE_T(sig.GetReturn(), WASM_ZERO,
                                       WASM_LOCAL_GET(1),
                                       WASM_BRV_IF_ZERO(0, WASM_LOCAL_GET(0)))};

      Validate(IsSubtypeOf(kValueTypes[j], kValueTypes[i], module), &sig, code);
    }
  }
}

TEST_F(FunctionBodyDecoderTest, Break_Unify) {
  for (int which = 0; which < 2; which++) {
    for (size_t i = 0; i < arraysize(kValueTypes); i++) {
      ValueType type = kValueTypes[i];
      ValueType storage[] = {kWasmI32, kWasmI32, type};
      FunctionSig sig(1, 2, storage);

      uint8_t code1[] = {WASM_BLOCK_T(
          type, WASM_IF(WASM_ZERO, WASM_BRV(1, WASM_LOCAL_GET(which))),
          WASM_LOCAL_GET(which ^ 1))};

      Validate(type == kWasmI32, &sig, code1);
    }
  }
}

TEST_F(FunctionBodyDecoderTest, BreakIf_cond_type) {
  for (size_t i = 0; i < arraysize(kValueTypes); i++) {
    for (size_t j = 0; j < arraysize(kValueTypes); j++) {
      ValueType types[] = {kValueTypes[i], kValueTypes[i], kValueTypes[j]};
      FunctionSig sig(1, 2, types);
      uint8_t code[] = {WASM_BLOCK_T(
          types[0], WASM_BRV_IF(0, WASM_LOCAL_GET(0), WASM_LOCAL_GET(1)))};

      Validate(types[2] == kWasmI32, &sig, code);
    }
  }
}

TEST_F(FunctionBodyDecoderTest, BreakIf_val_type) {
  for (size_t i = 0; i < arraysize(kValueTypes); i++) {
    for (size_t j = 0; j < arraysize(kValueTypes); j++) {
      ValueType types[] = {kValueTypes[i], kValueTypes[i], kValueTypes[j],
                           kWasmI32};
      FunctionSig sig(1, 3, types);
      uint8_t code[] = {WASM_BLOCK_T(
          types[1], WASM_BRV_IF(0, WASM_LOCAL_GET(1), WASM_LOCAL_GET(2)),
          WASM_DROP, WASM_LOCAL_GET(0))};

      Validate(IsSubtypeOf(kValueTypes[j], kValueTypes[i], module), &sig, code);
    }
  }
}

TEST_F(FunctionBodyDecoderTest, BreakIf_Unify) {
  for (int which = 0; which < 2; which++) {
    for (size_t i = 0; i < arraysize(kValueTypes); i++) {
      ValueType type = kValueTypes[i];
      ValueType storage[] = {kWasmI32, kWasmI32, type};
      FunctionSig sig(1, 2, storage);
      uint8_t code[] = {WASM_BLOCK_I(WASM_BRV_IF_ZERO(0, WASM_LOCAL_GET(which)),
                                     WASM_DROP, WASM_LOCAL_GET(which ^ 1))};

      Validate(type == kWasmI32, &sig, code);
    }
  }
}

TEST_F(FunctionBodyDecoderTest, BrTable0) {
  ExpectFailure(TestSignatures::v_v(), {kExprBrTable, 0, BR_TARGET(0)});
}

TEST_F(FunctionBodyDecoderTest, BrTable0b) {
  static uint8_t code[] = {kExprI32Const, 11, kExprBrTable, 0, BR_TARGET(0)};
  ExpectValidates(TestSignatures::v_v(), code);
  ExpectFailure(TestSignatures::i_i(), code);
}

TEST_F(FunctionBodyDecoderTest, BrTable0c) {
  static uint8_t code[] = {kExprI32Const, 11, kExprBrTable, 0, BR_TARGET(1)};
  ExpectFailure(TestSignatures::v_v(), code);
  ExpectFailure(TestSignatures::i_i(), code);
}

TEST_F(FunctionBodyDecoderTest, BrTable1a) {
  ExpectValidates(TestSignatures::v_v(),
                  {B1(WASM_BR_TABLE(WASM_I32V_2(67), 0, BR_TARGET(0)))});
}

TEST_F(FunctionBodyDecoderTest, BrTable1b) {
  static uint8_t code[] = {B1(WASM_BR_TABLE(WASM_ZERO, 0, BR_TARGET(0)))};
  ExpectValidates(TestSignatures::v_v(), code);
  ExpectFailure(TestSignatures::i_i(), code);
  ExpectFailure(TestSignatures::f_ff(), code);
  ExpectFailure(TestSignatures::d_dd(), code);
}

TEST_F(FunctionBodyDecoderTest, BrTable2a) {
  ExpectValidates(
      TestSignatures::v_v(),
      {B1(WASM_BR_TABLE(WASM_I32V_2(67), 1, BR_TARGET(0), BR_TARGET(0)))});
}

TEST_F(FunctionBodyDecoderTest, BrTable2b) {
  ExpectValidates(TestSignatures::v_v(),
                  {WASM_BLOCK(WASM_BLOCK(WASM_BR_TABLE(
                      WASM_I32V_2(67), 1, BR_TARGET(0), BR_TARGET(1))))});
}

TEST_F(FunctionBodyDecoderTest, BrTableSubtyping) {
  HeapType supertype1 = builder.AddStruct({F(kWasmI8, true)});
  HeapType supertype2 =
      builder.AddStruct({F(kWasmI8, true), F(kWasmI16, false)}, supertype1);
  HeapType sub_heaptype = builder.AddStruct(
      {F(kWasmI8, true), F(kWasmI16, false), F(kWasmI32, true)}, supertype2);
  ModuleTypeIndex subtype = sub_heaptype.ref_index();
  ExpectValidates(
      TestSignatures::v_v(),
      {WASM_BLOCK_R(wasm::ValueType::Ref(supertype1),
                    WASM_BLOCK_R(wasm::ValueType::Ref(supertype2),
                                 WASM_STRUCT_NEW(subtype, WASM_I32V(10),
                                                 WASM_I32V(20), WASM_I32V(30)),
                                 WASM_BR_TABLE(WASM_I32V(5), 1, BR_TARGET(0),
                                               BR_TARGET(1))),
                    WASM_UNREACHABLE),
       WASM_DROP});
}

TEST_F(FunctionBodyDecoderTest, BrTable_off_end) {
  static uint8_t code[] = {
      B1(WASM_BR_TABLE(WASM_LOCAL_GET(0), 0, BR_TARGET(0)))};
  for (size_t len = 1; len < sizeof(code); len++) {
    ExpectFailure(TestSignatures::i_i(), base::VectorOf(code, len), kAppendEnd);
    ExpectFailure(TestSignatures::i_i(), base::VectorOf(code, len), kOmitEnd);
  }
}

TEST_F(FunctionBodyDecoderTest, BrTable_invalid_br1) {
  for (int depth = 0; depth < 4; depth++) {
    uint8_t code[] = {
        B1(WASM_BR_TABLE(WASM_LOCAL_GET(0), 0, BR_TARGET(depth)))};
    Validate(depth <= 1, TestSignatures::v_i(), code);
  }
}

TEST_F(FunctionBodyDecoderTest, BrTable_invalid_br2) {
  for (int depth = 0; depth < 7; depth++) {
    uint8_t code[] = {
        WASM_LOOP(WASM_BR_TABLE(WASM_LOCAL_GET(0), 0, BR_TARGET(depth)))};
    Validate(depth < 2, TestSignatures::v_i(), code);
  }
}

TEST_F(FunctionBodyDecoderTest, BrTable_arity_mismatch1) {
  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_BLOCK(WASM_BLOCK_I(
          WASM_ONE, WASM_BR_TABLE(WASM_ONE, 1, BR_TARGET(0), BR_TARGET(1))))});
}

TEST_F(FunctionBodyDecoderTest, BrTable_arity_mismatch2) {
  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_BLOCK_I(WASM_BLOCK(
          WASM_ONE, WASM_BR_TABLE(WASM_ONE, 1, BR_TARGET(0), BR_TARGET(1))))});
}

TEST_F(FunctionBodyDecoderTest, BrTable_arity_mismatch_loop1) {
  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_LOOP(WASM_BLOCK_I(
          WASM_ONE, WASM_BR_TABLE(WASM_ONE, 1, BR_TARGET(0), BR_TARGET(1))))});
}

TEST_F(FunctionBodyDecoderTest, BrTable_arity_mismatch_loop2) {
  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_BLOCK_I(WASM_LOOP(
          WASM_ONE, WASM_BR_TABLE(WASM_ONE, 1, BR_TARGET(0), BR_TARGET(1))))});
}

TEST_F(FunctionBodyDecoderTest, BrTable_loop_block) {
  ExpectValidates(
      TestSignatures::v_v(),
      {WASM_LOOP(WASM_BLOCK(
          WASM_ONE, WASM_BR_TABLE(WASM_ONE, 1, BR_TARGET(0), BR_TARGET(1))))});
}

TEST_F(FunctionBodyDecoderTest, BrTable_block_loop) {
  ExpectValidates(
      TestSignatures::v_v(),
      {WASM_LOOP(WASM_BLOCK(
          WASM_ONE, WASM_BR_TABLE(WASM_ONE, 1, BR_TARGET(0), BR_TARGET(1))))});
}

TEST_F(FunctionBodyDecoderTest, BrTable_type_mismatch1) {
  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_BLOCK_I(WASM_BLOCK_F(
          WASM_ONE, WASM_BR_TABLE(WASM_ONE, 1, BR_TARGET(0), BR_TARGET(1))))});
}

TEST_F(FunctionBodyDecoderTest, BrTable_type_mismatch2) {
  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_BLOCK_F(WASM_BLOCK_I(
          WASM_ONE, WASM_BR_TABLE(WASM_ONE, 1, BR_TARGET(0), BR_TARGET(1))))});
}

TEST_F(FunctionBodyDecoderTest, BrTable_type_mismatch_unreachable) {
  ExpectFailure(TestSignatures::v_v(),
                {WASM_BLOCK_F(WASM_BLOCK_I(
                    WASM_UNREACHABLE,
                    WASM_BR_TABLE(WASM_ONE, 1, BR_TARGET(0), BR_TARGET(1))))});
}

TEST_F(FunctionBodyDecoderTest, BrUnreachable1) {
  ExpectValidates(TestSignatures::v_i(),
                  {WASM_LOCAL_GET(0), kExprBrTable, 0, BR_TARGET(0)});
}

TEST_F(FunctionBodyDecoderTest, BrUnreachable2) {
  ExpectValidates(TestSignatures::v_i(),
                  {WASM_LOCAL_GET(0), kExprBrTable, 0, BR_TARGET(0), WASM_NOP});
  ExpectFailure(TestSignatures::v_i(),
                {WASM_LOCAL_GET(0), kExprBrTable, 0, BR_TARGET(0), WASM_ZERO});
}

TEST_F(FunctionBodyDecoderTest, Brv1) {
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_BLOCK_I(WASM_BRV(0, WASM_ZERO))});
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_BLOCK_I(WASM_LOOP_I(WASM_BRV(2, WASM_ZERO)))});
}

TEST_F(FunctionBodyDecoderTest, Brv1_type) {
  ExpectValidates(TestSignatures::i_ii(),
                  {WASM_BLOCK_I(WASM_BRV(0, WASM_LOCAL_GET(0)))});
  ExpectValidates(TestSignatures::l_ll(),
                  {WASM_BLOCK_L(WASM_BRV(0, WASM_LOCAL_GET(0)))});
  ExpectValidates(TestSignatures::f_ff(),
                  {WASM_BLOCK_F(WASM_BRV(0, WASM_LOCAL_GET(0)))});
  ExpectValidates(TestSignatures::d_dd(),
                  {WASM_BLOCK_D(WASM_BRV(0, WASM_LOCAL_GET(0)))});
}

TEST_F(FunctionBodyDecoderTest, Brv1_type_n) {
  ExpectFailure(TestSignatures::i_f(),
                {WASM_BLOCK_I(WASM_BRV(0, WASM_LOCAL_GET(0)))});
  ExpectFailure(TestSignatures::i_d(),
                {WASM_BLOCK_I(WASM_BRV(0, WASM_LOCAL_GET(0)))});
}

TEST_F(FunctionBodyDecoderTest, BrvIf1) {
  ExpectValidates(TestSignatures::i_v(),
                  {WASM_BLOCK_I(WASM_BRV_IF_ZERO(0, WASM_ZERO))});
}

TEST_F(FunctionBodyDecoderTest, BrvIf1_type) {
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_BLOCK_I(WASM_BRV_IF_ZERO(0, WASM_LOCAL_GET(0)))});
  ExpectValidates(TestSignatures::l_l(),
                  {WASM_BLOCK_L(WASM_BRV_IF_ZERO(0, WASM_LOCAL_GET(0)))});
  ExpectValidates(TestSignatures::f_ff(),
                  {WASM_BLOCK_F(WASM_BRV_IF_ZERO(0, WASM_LOCAL_GET(0)))});
  ExpectValidates(TestSignatures::d_dd(),
                  {WASM_BLOCK_D(WASM_BRV_IF_ZERO(0, WASM_LOCAL_GET(0)))});
}

TEST_F(FunctionBodyDecoderTest, BrvIf1_type_n) {
  ExpectFailure(TestSignatures::i_f(),
                {WASM_BLOCK_I(WASM_BRV_IF_ZERO(0, WASM_LOCAL_GET(0)))});
  ExpectFailure(TestSignatures::i_d(),
                {WASM_BLOCK_I(WASM_BRV_IF_ZERO(0, WASM_LOCAL_GET(0)))});
}

TEST_F(FunctionBodyDecoderTest, Select) {
  ExpectValidates(
      TestSignatures::i_i(),
      {WASM_SELECT(WASM_LOCAL_GET(0), WASM_LOCAL_GET(0), WASM_ZERO)});
  ExpectValidates(TestSignatures::f_ff(),
                  {WASM_SELECT(WASM_F32(0.0), WASM_F32(0.0), WASM_ZERO)});
  ExpectValidates(TestSignatures::d_dd(),
                  {WASM_SELECT(WASM_F64(0.0), WASM_F64(0.0), WASM_ZERO)});
  ExpectValidates(TestSignatures::l_l(),
                  {WASM_SELECT(WASM_I64V_1(0), WASM_I64V_1(0), WASM_ZERO)});
}

TEST_F(FunctionBodyDecoderTest, Select_needs_value_type) {
  ExpectFailure(TestSignatures::a_a(),
                {WASM_SELECT(WASM_LOCAL_GET(0), WASM_LOCAL_GET(0), WASM_ZERO)});
  ExpectFailure(TestSignatures::c_c(),
                {WASM_SELECT(WASM_LOCAL_GET(0), WASM_LOCAL_GET(0), WASM_ZERO)});
}

TEST_F(FunctionBodyDecoderTest, Select_fail1) {
  ExpectFailure(
      TestSignatures::i_i(),
      {WASM_SELECT(WASM_F32(0.0), WASM_LOCAL_GET(0), WASM_LOCAL_GET(0))});
  ExpectFailure(
      TestSignatures::i_i(),
      {WASM_SELECT(WASM_LOCAL_GET(0), WASM_F32(0.0), WASM_LOCAL_GET(0))});
  ExpectFailure(
      TestSignatures::i_i(),
      {WASM_SELECT(WASM_LOCAL_GET(0), WASM_LOCAL_GET(0), WASM_F32(0.0))});
}

TEST_F(FunctionBodyDecoderTest, Select_fail2) {
  for (size_t i = 0; i < arraysize(kValueTypes); i++) {
    ValueType type = kValueTypes[i];
    if (type == kWasmI32) continue;
    // Select without specified type is only allowed for number types.
    if (type == kWasmExternRef) continue;

    ValueType types[] = {type, kWasmI32, type};
    FunctionSig sig(1, 2, types);

    ExpectValidates(&sig, {WASM_SELECT(WASM_LOCAL_GET(1), WASM_LOCAL_GET(1),
                                       WASM_LOCAL_GET(0))});

    ExpectFailure(&sig, {WASM_SELECT(WASM_LOCAL_GET(1), WASM_LOCAL_GET(0),
                                     WASM_LOCAL_GET(0))});

    ExpectFailure(&sig, {WASM_SELECT(WASM_LOCAL_GET(0), WASM_LOCAL_GET(1),
                                     WASM_LOCAL_GET(0))});

    ExpectFailure(&sig, {WASM_SELECT(WASM_LOCAL_GET(0), WASM_LOCAL_GET(0),
                                     WASM_LOCAL_GET(1))});
  }
}

TEST_F(FunctionBodyDecoderTest, Select_TypeCheck) {
  ExpectFailure(
      TestSignatures::i_i(),
      {WASM_SELECT(WASM_F32(9.9), WASM_LOCAL_GET(0), WASM_LOCAL_GET(0))});

  ExpectFailure(
      TestSignatures::i_i(),
      {WASM_SELECT(WASM_LOCAL_GET(0), WASM_F64(0.25), WASM_LOCAL_GET(0))});

  ExpectFailure(
      TestSignatures::i_i(),
      {WASM_SELECT(WASM_F32(9.9), WASM_LOCAL_GET(0), WASM_I64V_1(0))});
}

TEST_F(FunctionBodyDecoderTest, SelectWithType) {
  ExpectValidates(
      TestSignatures::i_i(),
      {WASM_SELECT_I(WASM_LOCAL_GET(0), WASM_LOCAL_GET(0), WASM_ZERO)});
  ExpectValidates(TestSignatures::f_ff(),
                  {WASM_SELECT_F(WASM_F32(0.0), WASM_F32(0.0), WASM_ZERO)});
  ExpectValidates(TestSignatures::d_dd(),
                  {WASM_SELECT_D(WASM_F64(0.0), WASM_F64(0.0), WASM_ZERO)});
  ExpectValidates(TestSignatures::l_l(),
                  {WASM_SELECT_L(WASM_I64V_1(0), WASM_I64V_1(0), WASM_ZERO)});
  ExpectValidates(TestSignatures::a_a(),
                  {WASM_SELECT_R(WASM_REF_NULL(kExternRefCode),
                                 WASM_REF_NULL(kExternRefCode), WASM_ZERO)});
  ExpectValidates(TestSignatures::c_c(),
                  {WASM_SELECT_A(WASM_REF_NULL(kFuncRefCode),
                                 WASM_REF_NULL(kFuncRefCode), WASM_ZERO)});
}

TEST_F(FunctionBodyDecoderTest, SelectWithType_fail) {
  ExpectFailure(
      TestSignatures::i_i(),
      {WASM_SELECT_F(WASM_LOCAL_GET(0), WASM_LOCAL_GET(0), WASM_ZERO)});
  ExpectFailure(TestSignatures::f_ff(),
                {WASM_SELECT_D(WASM_F32(0.0), WASM_F32(0.0), WASM_ZERO)});
  ExpectFailure(TestSignatures::d_dd(),
                {WASM_SELECT_L(WASM_F64(0.0), WASM_F64(0.0), WASM_ZERO)});
  ExpectFailure(TestSignatures::l_l(),
                {WASM_SELECT_I(WASM_I64V_1(0), WASM_I64V_1(0), WASM_ZERO)});
  // Select with type count > 255 whose low byte is 1 (e.g. 257 = 0x81, 0x02).
  ExpectFailure(TestSignatures::i_i(),
                {WASM_LOCAL_GET(0), WASM_LOCAL_GET(0), WASM_ZERO,
                 kExprSelectWithType, U32V_2(257), kI32Code},
                kAppendEnd,
                "Invalid number of types. Select accepts exactly one type");
}

TEST_F(FunctionBodyDecoderTest, Throw) {
  uint8_t ex1 = builder.AddTag(TestSignatures::v_v());
  uint8_t ex2 = builder.AddTag(TestSignatures::v_i());
  uint8_t ex3 = builder.AddTag(TestSignatures::v_ii());
  ExpectValidates(TestSignatures::v_v(), {kExprThrow, ex1});
  ExpectValidates(TestSignatures::v_v(), {WASM_I32V(0), kExprThrow, ex2});
  ExpectFailure(TestSignatures::v_v(), {WASM_F32(0.0), kExprThrow, ex2});
  ExpectValidates(TestSignatures::v_v(),
                  {WASM_I32V(0), WASM_I32V(0), kExprThrow, ex3});
  ExpectFailure(TestSignatures::v_v(),
                {WASM_F32(0.0), WASM_I32V(0), kExprThrow, ex3});
  ExpectFailure(TestSignatures::v_v(), {kExprThrow, 99});
}

TEST_F(FunctionBodyDecoderTest, ThrowUnreachable) {
  uint8_t ex1 = builder.AddTag(TestSignatures::v_v());
  uint8_t ex2 = builder.AddTag(TestSignatures::v_i());
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_LOCAL_GET(0), kExprThrow, ex1, WASM_NOP});
  ExpectValidates(TestSignatures::v_i(),
                  {WASM_LOCAL_GET(0), kExprThrow, ex2, WASM_NOP});
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_LOCAL_GET(0), kExprThrow, ex1, WASM_ZERO});
  ExpectFailure(TestSignatures::v_i(),
                {WASM_LOCAL_GET(0), kExprThrow, ex2, WASM_ZERO});
  ExpectFailure(TestSignatures::i_i(),
                {WASM_LOCAL_GET(0), kExprThrow, ex1, WASM_F32(0.0)});
  ExpectFailure(TestSignatures::v_i(),
                {WASM_LOCAL_GET(0), kExprThrow, ex2, WASM_F32(0.0)});
}

#define WASM_TRY_OP kExprTry, kVoidCode

TEST_F(FunctionBodyDecoderTest, TryCatch) {
  WASM_FEATURE_SCOPE(legacy_eh);
  uint8_t ex = builder.AddTag(TestSignatures::v_v());
  ExpectValidates(TestSignatures::v_v(),
                  {WASM_TRY_OP, kExprCatch, ex, kExprEnd});
  ExpectValidates(TestSignatures::v_v(),
                  {WASM_TRY_OP, kExprCatch, ex, kExprCatchAll, kExprEnd});
  ExpectValidates(TestSignatures::v_v(), {WASM_TRY_OP, kExprEnd}, kAppendEnd);
  ExpectFailure(TestSignatures::v_v(),
                {WASM_TRY_OP, kExprCatchAll, kExprCatch, ex, kExprEnd},
                kAppendEnd, "catch after catch-all for try");
  ExpectFailure(TestSignatures::v_v(),
                {WASM_TRY_OP, kExprCatchAll, kExprCatchAll, kExprEnd},
                kAppendEnd, "catch-all already present for try");
  ExpectFailure(TestSignatures::v_v(), {kExprCatch, ex, kExprEnd}, kAppendEnd,
                "catch does not match a try");
}

TEST_F(FunctionBodyDecoderTest, Rethrow) {
  WASM_FEATURE_SCOPE(legacy_eh);

  ExpectValidates(TestSignatures::v_v(),
                  {WASM_TRY_OP, kExprCatchAll, kExprRethrow, 0, kExprEnd});
  ExpectFailure(TestSignatures::v_v(),
                {WASM_TRY_OP, kExprRethrow, 0, kExprCatch, kExprEnd},
                kAppendEnd, "rethrow not targeting catch or catch-all");
  ExpectFailure(TestSignatures::v_v(), {WASM_BLOCK(kExprRethrow, 0)},
                kAppendEnd, "rethrow not targeting catch or catch-all");
  ExpectFailure(TestSignatures::v_v(), {kExprRethrow, 0}, kAppendEnd,
                "rethrow not targeting catch or catch-all");
}

TEST_F(FunctionBodyDecoderTest, TryDelegate) {
  WASM_FEATURE_SCOPE(legacy_eh);
  uint8_t ex = builder.AddTag(TestSignatures::v_v());

  ExpectValidates(
      TestSignatures::v_v(),
      {WASM_TRY_OP, WASM_TRY_DELEGATE(WASM_STMTS(kExprThrow, ex), 0),
       kExprCatch, ex, kExprEnd});
  ExpectValidates(
      TestSignatures::v_v(),
      {WASM_BLOCK(WASM_TRY_OP, WASM_TRY_DELEGATE(WASM_STMTS(kExprThrow, ex), 2),
                  kExprCatch, ex, kExprEnd)});
  ExpectValidates(TestSignatures::v_v(),
                  {WASM_TRY_OP, kExprCatch, ex,
                   WASM_TRY_DELEGATE(WASM_STMTS(kExprThrow, ex), 0), kExprEnd},
                  kAppendEnd);
  ExpectValidates(TestSignatures::v_v(),
                  {WASM_TRY_OP,
                   WASM_BLOCK(WASM_TRY_DELEGATE(WASM_STMTS(kExprThrow, ex), 0)),
                   kExprCatch, ex, kExprEnd},
                  kAppendEnd);

  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_BLOCK(WASM_TRY_OP, WASM_TRY_DELEGATE(WASM_STMTS(kExprThrow, ex), 3),
                  kExprCatch, ex, kExprEnd)},
      kAppendEnd, "invalid branch depth: 3");
  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_TRY_OP, WASM_TRY_OP, kExprCatch, ex, kExprDelegate, 0, kExprEnd},
      kAppendEnd, "delegate does not match a try");
  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_TRY_OP, WASM_TRY_OP, kExprCatchAll, kExprDelegate, 1, kExprEnd},
      kAppendEnd, "delegate does not match a try");
}

#undef WASM_TRY_OP

#define WASM_TRY_TABLE_OP kExprTryTable, kVoidCode

TEST_F(FunctionBodyDecoderTest, ThrowRef) {
  ExpectValidates(TestSignatures::v_v(),
                  {kExprBlock, kExnRefCode, WASM_TRY_TABLE_OP, U32V_1(1),
                   CatchKind::kCatchAllRef, 0, kExprEnd, kExprBr, 1, kExprEnd,
                   kExprThrowRef});
  ExpectValidates(
      TestSignatures::v_v(),
      {kExprBlock, kVoidCode, kExprUnreachable, kExprThrowRef, kExprEnd});
  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_REF_NULL(WASM_HEAP_TYPE(HeapType(kWasmExternRef))), kExprThrowRef},
      kAppendEnd,
      "throw_ref[0] expected type exnref, found ref.null of type externref");
}

TEST_F(FunctionBodyDecoderTest, TryTable) {
  uint8_t ex = builder.AddTag(TestSignatures::v_v());
  ExpectValidates(TestSignatures::v_v(),
                  {WASM_TRY_TABLE_OP, U32V_1(1), CatchKind::kCatch, ex,
                   U32V_1(0), kExprEnd},
                  kAppendEnd);
  ExpectValidates(TestSignatures::v_v(),
                  {kExprBlock, kExnRefCode, WASM_TRY_TABLE_OP, U32V_1(1),
                   CatchKind::kCatchRef, ex, U32V_1(0), kExprEnd,
                   kExprUnreachable, kExprEnd, kExprDrop},
                  kAppendEnd);
  ExpectValidates(TestSignatures::v_v(),
                  {WASM_TRY_TABLE_OP, U32V_1(1), CatchKind::kCatchAll,
                   U32V_1(0), kExprEnd, kExprUnreachable},
                  kAppendEnd);
  ExpectValidates(TestSignatures::v_v(),
                  {kExprBlock, kExnRefCode, WASM_TRY_TABLE_OP, U32V_1(1),
                   CatchKind::kCatchAllRef, U32V_1(0), kExprEnd,
                   kExprUnreachable, kExprEnd, kExprDrop},
                  kAppendEnd);
  // All catch kinds at the same time.
  ExpectValidates(
      TestSignatures::v_v(),
      {kExprBlock, kExnRefCode, WASM_TRY_TABLE_OP, U32V_1(4), CatchKind::kCatch,
       ex, U32V_1(1), CatchKind::kCatchRef, ex, U32V_1(0), CatchKind::kCatchAll,
       U32V_1(1), CatchKind::kCatchAllRef, U32V_1(0), kExprEnd,
       kExprUnreachable, kExprEnd, kExprDrop},
      kAppendEnd);
  // Duplicate catch-all.
  ExpectValidates(
      TestSignatures::v_v(),
      {kExprBlock, kExnRefCode, WASM_TRY_TABLE_OP, U32V_1(4),
       CatchKind::kCatchAll, U32V_1(1), CatchKind::kCatchAll, U32V_1(1),
       CatchKind::kCatchAllRef, U32V_1(0), CatchKind::kCatchAllRef, U32V_1(0),
       kExprEnd, kExprUnreachable, kExprEnd, kExprDrop},
      kAppendEnd);
  // Catch-all before catch.
  ExpectValidates(
      TestSignatures::v_v(),
      {WASM_TRY_TABLE_OP, U32V_1(2), CatchKind::kCatchAll, U32V_1(0),
       CatchKind::kCatch, ex, U32V_1(0), kExprEnd, kExprUnreachable},
      kAppendEnd);
  // Non-nullable exnref.
  ValueType kNonNullableExnRef = ValueType::Ref(kWasmExnRef);
  auto sig = FixedSizeSignature<ValueType>::Returns(kNonNullableExnRef);
  ModuleTypeIndex sig_id = builder.AddSignature(&sig);
  ExpectValidates(TestSignatures::v_v(),
                  {kExprBlock, ToByte(sig_id), WASM_TRY_TABLE_OP, U32V_1(1),
                   CatchKind::kCatchRef, ex, U32V_1(0), kExprEnd,
                   kExprUnreachable, kExprEnd, kExprDrop},
                  kAppendEnd);

  constexpr uint8_t kInvalidCatchKind = kLastCatchKind + 1;
  ExpectFailure(TestSignatures::v_v(),
                {WASM_TRY_TABLE_OP, U32V_1(1), kInvalidCatchKind, ex, U32V_1(0),
                 kExprEnd},
                kAppendEnd, "invalid catch kind in try table");
  // Branching to an exnref block with ref-less catch.
  ExpectFailure(TestSignatures::v_v(),
                {kExprBlock, kExnRefCode, WASM_TRY_TABLE_OP, U32V_1(1), kCatch,
                 ex, U32V_1(0), kExprEnd, kExprUnreachable, kExprEnd},
                kAppendEnd,
                "catch kind generates 0 operands, target block expects 1");
  // Branching to a void block with catch-ref.
  ExpectFailure(TestSignatures::v_v(),
                {kExprBlock, kVoidCode, WASM_TRY_TABLE_OP, U32V_1(1), kCatchRef,
                 ex, U32V_1(0), kExprEnd, kExprUnreachable, kExprEnd},
                kAppendEnd,
                "catch kind generates 1 operand, target block expects 0");
  // Branch depth out of bounds.
  ExpectFailure(TestSignatures::v_v(),
                {WASM_TRY_TABLE_OP, U32V_1(1), kCatchAll, U32V_1(1), kExprEnd},
                kAppendEnd, "invalid branch depth: 1");
  // Branch depth that would wrap uint32_t to 0 if incremented before
  // validation.
  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_TRY_TABLE_OP, U32V_1(1), kCatchAll, U32V_5(kMaxUInt32), kExprEnd},
      kAppendEnd, "invalid branch depth: 4294967295");
}

TEST_F(FunctionBodyDecoderTest, BadTryTable) {
  WASM_FEATURE_SCOPE(wasmfx);
  uint8_t ex = builder.AddTag(TestSignatures::v_v());
  uint8_t bd = builder.AddTag(TestSignatures::i_i());
  ExpectValidates(TestSignatures::v_v(),
                  {WASM_TRY_TABLE_OP, U32V_1(1), CatchKind::kCatch, ex,
                   U32V_1(0), kExprEnd},
                  kAppendEnd);
  // Using a handler tag for the exception tag
  ExpectFailure(TestSignatures::v_v(),
                {WASM_TRY_TABLE_OP, U32V_1(1), CatchKind::kCatch, bd, U32V_1(0),
                 kExprEnd},
                kAppendEnd, "tag signature 1 has non-void return");
}

TEST_F(FunctionBodyDecoderTest, MultiValBlock1) {
  ModuleTypeIndex sig0 = builder.AddSignature(TestSignatures::ii_v());
  ExpectValidates(
      TestSignatures::i_ii(),
      {WASM_BLOCK_X(sig0, WASM_LOCAL_GET(0), WASM_LOCAL_GET(1)), kExprI32Add});
  ExpectFailure(TestSignatures::i_ii(),
                {WASM_BLOCK_X(sig0, WASM_NOP), kExprI32Add}, kAppendEnd,
                "expected 2 elements on the stack for fallthru, found 0");
  ExpectFailure(TestSignatures::i_ii(),
                {WASM_BLOCK_X(sig0, WASM_LOCAL_GET(0)), kExprI32Add},
                kAppendEnd,
                "expected 2 elements on the stack for fallthru, found 1");
  ExpectFailure(TestSignatures::i_ii(),
                {WASM_BLOCK_X(sig0, WASM_LOCAL_GET(0), WASM_LOCAL_GET(1),
                              WASM_LOCAL_GET(0)),
                 kExprI32Add},
                kAppendEnd,
                "expected 2 elements on the stack for fallthru, found 3");
  ExpectFailure(
      TestSignatures::i_ii(),
      {WASM_BLOCK_X(sig0, WASM_LOCAL_GET(0), WASM_LOCAL_GET(1)), kExprF32Add},
      kAppendEnd, "f32.add[0] expected type f32, found block of type i32");

  ModuleTypeIndex sig1 = builder.AddSignature(TestSignatures::v_i());
  ExpectFailure(
      TestSignatures::v_i(),
      {WASM_LOCAL_GET(0), WASM_BLOCK(WASM_BLOCK_X(sig1, WASM_UNREACHABLE))},
      kAppendEnd,
      "not enough arguments on the stack for block (need 1, got 0)");
}

TEST_F(FunctionBodyDecoderTest, MultiValBlock2) {
  ModuleTypeIndex sig0 = builder.AddSignature(TestSignatures::ii_v());
  ExpectValidates(TestSignatures::i_ii(),
                  {WASM_BLOCK_X(sig0, WASM_LOCAL_GET(0), WASM_LOCAL_GET(1)),
                   WASM_I32_ADD(WASM_NOP, WASM_NOP)});
  ExpectFailure(TestSignatures::i_ii(), {WASM_BLOCK_X(sig0, WASM_NOP),
                                         WASM_I32_ADD(WASM_NOP, WASM_NOP)});
  ExpectFailure(TestSignatures::i_ii(), {WASM_BLOCK_X(sig0, WASM_LOCAL_GET(0)),
                                         WASM_I32_ADD(WASM_NOP, WASM_NOP)});
  ExpectFailure(TestSignatures::i_ii(),
                {WASM_BLOCK_X(sig0, WASM_LOCAL_GET(0), WASM_LOCAL_GET(1),
                              WASM_LOCAL_GET(0)),
                 WASM_I32_ADD(WASM_NOP, WASM_NOP)});
  ExpectFailure(TestSignatures::i_ii(),
                {WASM_BLOCK_X(sig0, WASM_LOCAL_GET(0), WASM_LOCAL_GET(1)),
                 WASM_F32_ADD(WASM_NOP, WASM_NOP)});
}

TEST_F(FunctionBodyDecoderTest, MultiValBlockBr) {
  ModuleTypeIndex sig0 = builder.AddSignature(TestSignatures::ii_v());
  ExpectFailure(
      TestSignatures::i_ii(),
      {WASM_BLOCK_X(sig0, WASM_LOCAL_GET(0), WASM_BR(0)), kExprI32Add});
  ExpectValidates(
      TestSignatures::i_ii(),
      {WASM_BLOCK_X(sig0, WASM_LOCAL_GET(0), WASM_LOCAL_GET(1), WASM_BR(0)),
       kExprI32Add});
}

TEST_F(FunctionBodyDecoderTest, MultiValLoop1) {
  ModuleTypeIndex sig0 = builder.AddSignature(TestSignatures::ii_v());
  ExpectValidates(
      TestSignatures::i_ii(),
      {WASM_LOOP_X(sig0, WASM_LOCAL_GET(0), WASM_LOCAL_GET(1)), kExprI32Add});
  ExpectFailure(TestSignatures::i_ii(),
                {WASM_LOOP_X(sig0, WASM_NOP), kExprI32Add});
  ExpectFailure(TestSignatures::i_ii(),
                {WASM_LOOP_X(sig0, WASM_LOCAL_GET(0)), kExprI32Add});
  ExpectFailure(TestSignatures::i_ii(),
                {WASM_LOOP_X(sig0, WASM_LOCAL_GET(0), WASM_LOCAL_GET(1),
                             WASM_LOCAL_GET(0)),
                 kExprI32Add});
  ExpectFailure(
      TestSignatures::i_ii(),
      {WASM_LOOP_X(sig0, WASM_LOCAL_GET(0), WASM_LOCAL_GET(1)), kExprF32Add},
      kAppendEnd, "f32.add[0] expected type f32, found loop of type i32");
}

TEST_F(FunctionBodyDecoderTest, MultiValIf) {
  ModuleTypeIndex sig0 = builder.AddSignature(TestSignatures::ii_v());
  ExpectValidates(
      TestSignatures::i_ii(),
      {WASM_IF_ELSE_X(sig0, WASM_LOCAL_GET(0),
                      WASM_SEQ(WASM_LOCAL_GET(0), WASM_LOCAL_GET(1)),
                      WASM_SEQ(WASM_LOCAL_GET(1), WASM_LOCAL_GET(0))),
       kExprI32Add});
  ExpectFailure(TestSignatures::i_ii(),
                {WASM_IF_ELSE_X(sig0, WASM_LOCAL_GET(0), WASM_NOP, WASM_NOP),
                 kExprI32Add});
  ExpectFailure(TestSignatures::i_ii(),
                {WASM_IF_ELSE_X(sig0, WASM_LOCAL_GET(0), WASM_NOP,
                                WASM_SEQ(WASM_LOCAL_GET(1), WASM_LOCAL_GET(0))),
                 kExprI32Add});
  ExpectFailure(
      TestSignatures::i_ii(),
      {WASM_IF_ELSE_X(sig0, WASM_LOCAL_GET(0),
                      WASM_SEQ(WASM_LOCAL_GET(0), WASM_LOCAL_GET(1)), WASM_NOP),
       kExprI32Add});
  ExpectFailure(TestSignatures::i_ii(),
                {WASM_IF_ELSE_X(sig0, WASM_LOCAL_GET(0), WASM_LOCAL_GET(0),
                                WASM_LOCAL_GET(1)),
                 kExprI32Add});
  ExpectFailure(TestSignatures::i_ii(),
                {WASM_IF_ELSE_X(sig0, WASM_LOCAL_GET(0), WASM_LOCAL_GET(0),
                                WASM_SEQ(WASM_LOCAL_GET(1), WASM_LOCAL_GET(0))),
                 kExprI32Add});
  ExpectFailure(TestSignatures::i_ii(),
                {WASM_IF_ELSE_X(sig0, WASM_LOCAL_GET(0),
                                WASM_SEQ(WASM_LOCAL_GET(0), WASM_LOCAL_GET(1)),
                                WASM_LOCAL_GET(1)),
                 kExprI32Add});
  ExpectFailure(
      TestSignatures::i_ii(),
      {WASM_IF_ELSE_X(
           sig0, WASM_LOCAL_GET(0),
           WASM_SEQ(WASM_LOCAL_GET(0), WASM_LOCAL_GET(0), WASM_LOCAL_GET(0)),
           WASM_SEQ(WASM_LOCAL_GET(1), WASM_LOCAL_GET(0), WASM_LOCAL_GET(0))),
       kExprI32Add});
  ExpectFailure(TestSignatures::i_ii(),
                {WASM_IF_ELSE_X(sig0, WASM_LOCAL_GET(0),
                                WASM_SEQ(WASM_LOCAL_GET(0), WASM_LOCAL_GET(0),
                                         WASM_LOCAL_GET(0)),
                                WASM_SEQ(WASM_LOCAL_GET(0), WASM_LOCAL_GET(1))),
                 kExprI32Add});
  ExpectFailure(TestSignatures::i_ii(),
                {WASM_IF_ELSE_X(sig0, WASM_LOCAL_GET(0),
                                WASM_SEQ(WASM_LOCAL_GET(0), WASM_LOCAL_GET(1)),
                                WASM_SEQ(WASM_LOCAL_GET(1), WASM_LOCAL_GET(1),
                                         WASM_LOCAL_GET(1))),
                 kExprI32Add});
  ExpectFailure(TestSignatures::i_ii(),
                {WASM_IF_ELSE_X(sig0, WASM_LOCAL_GET(0),
                                WASM_SEQ(WASM_LOCAL_GET(0), WASM_LOCAL_GET(1)),
                                WASM_SEQ(WASM_LOCAL_GET(1), WASM_LOCAL_GET(0))),
                 kExprF32Add});
}

TEST_F(FunctionBodyDecoderTest, BlockParam) {
  ModuleTypeIndex sig1 = builder.AddSignature(TestSignatures::i_i());
  ModuleTypeIndex sig2 = builder.AddSignature(TestSignatures::i_ii());
  ExpectValidates(
      TestSignatures::i_ii(),
      {WASM_LOCAL_GET(0), WASM_BLOCK_X(sig1, WASM_LOCAL_GET(1),
                                       WASM_I32_ADD(WASM_NOP, WASM_NOP))});
  ExpectValidates(TestSignatures::i_ii(),
                  {WASM_LOCAL_GET(0), WASM_LOCAL_GET(1),
                   WASM_BLOCK_X(sig2, WASM_I32_ADD(WASM_NOP, WASM_NOP))});
  ExpectValidates(TestSignatures::i_ii(), {WASM_LOCAL_GET(0), WASM_LOCAL_GET(1),
                                           WASM_BLOCK_X(sig1, WASM_NOP),
                                           WASM_I32_ADD(WASM_NOP, WASM_NOP)});
  ExpectFailure(TestSignatures::i_ii(),
                {WASM_BLOCK_X(sig1, WASM_NOP), WASM_RETURN(WASM_LOCAL_GET(0))});
  ExpectFailure(TestSignatures::i_ii(), {WASM_BLOCK_X(sig1, WASM_LOCAL_GET(0)),
                                         WASM_RETURN(WASM_LOCAL_GET(0))});
  ExpectFailure(
      TestSignatures::i_ii(),
      {WASM_LOCAL_GET(0), WASM_BLOCK_X(sig2, WASM_I32_ADD(WASM_NOP, WASM_NOP)),
       WASM_RETURN(WASM_LOCAL_GET(0))});
  ExpectFailure(TestSignatures::i_ii(),
                {WASM_LOCAL_GET(0), WASM_BLOCK_X(sig1, WASM_F32_NEG(WASM_NOP)),
                 WASM_RETURN(WASM_LOCAL_GET(0))});
}

TEST_F(FunctionBodyDecoderTest, LoopParam) {
  ModuleTypeIndex sig1 = builder.AddSignature(TestSignatures::i_i());
  ModuleTypeIndex sig2 = builder.AddSignature(TestSignatures::i_ii());
  ExpectValidates(
      TestSignatures::i_ii(),
      {WASM_LOCAL_GET(0),
       WASM_LOOP_X(sig1, WASM_LOCAL_GET(1), WASM_I32_ADD(WASM_NOP, WASM_NOP))});
  ExpectValidates(TestSignatures::i_ii(),
                  {WASM_LOCAL_GET(0), WASM_LOCAL_GET(1),
                   WASM_LOOP_X(sig2, WASM_I32_ADD(WASM_NOP, WASM_NOP))});
  ExpectValidates(TestSignatures::i_ii(), {WASM_LOCAL_GET(0), WASM_LOCAL_GET(1),
                                           WASM_LOOP_X(sig1, WASM_NOP),
                                           WASM_I32_ADD(WASM_NOP, WASM_NOP)});
  ExpectFailure(TestSignatures::i_ii(),
                {WASM_LOOP_X(sig1, WASM_NOP), WASM_RETURN(WASM_LOCAL_GET(0))});
  ExpectFailure(TestSignatures::i_ii(), {WASM_LOOP_X(sig1, WASM_LOCAL_GET(0)),
                                         WASM_RETURN(WASM_LOCAL_GET(0))});
  ExpectFailure(
      TestSignatures::i_ii(),
      {WASM_LOCAL_GET(0), WASM_LOOP_X(sig2, WASM_I32_ADD(WASM_NOP, WASM_NOP)),
       WASM_RETURN(WASM_LOCAL_GET(0))});
  ExpectFailure(TestSignatures::i_ii(),
                {WASM_LOCAL_GET(0), WASM_LOOP_X(sig1, WASM_F32_NEG(WASM_NOP)),
                 WASM_RETURN(WASM_LOCAL_GET(0))});
}

TEST_F(FunctionBodyDecoderTest, LoopParamBr) {
  ModuleTypeIndex sig1 = builder.AddSignature(TestSignatures::i_i());
  ModuleTypeIndex sig2 = builder.AddSignature(TestSignatures::i_ii());
  ExpectValidates(TestSignatures::i_ii(),
                  {WASM_LOCAL_GET(0), WASM_LOOP_X(sig1, WASM_BR(0))});
  ExpectValidates(
      TestSignatures::i_ii(),
      {WASM_LOCAL_GET(0), WASM_LOOP_X(sig1, WASM_BRV(0, WASM_LOCAL_GET(1)))});
  ExpectValidates(TestSignatures::i_ii(), {WASM_LOCAL_GET(0), WASM_LOCAL_GET(1),
                                           WASM_LOOP_X(sig2, WASM_BR(0))});
  ExpectValidates(
      TestSignatures::i_ii(),
      {WASM_LOCAL_GET(0), WASM_LOOP_X(sig1, WASM_BLOCK_X(sig1, WASM_BR(1)))});
  ExpectFailure(TestSignatures::i_ii(),
                {WASM_LOCAL_GET(0), WASM_LOOP_X(sig1, WASM_BLOCK(WASM_BR(1))),
                 WASM_RETURN(WASM_LOCAL_GET(0))});
  ExpectFailure(TestSignatures::i_ii(),
                {WASM_LOCAL_GET(0), WASM_LOCAL_GET(1),
                 WASM_LOOP_X(sig2, WASM_BLOCK_X(sig1, WASM_BR(1))),
                 WASM_RETURN(WASM_LOCAL_GET(0))});
}

TEST_F(FunctionBodyDecoderTest, IfParam) {
  ModuleTypeIndex sig1 = builder.AddSignature(TestSignatures::i_i());
  ModuleTypeIndex sig2 = builder.AddSignature(TestSignatures::i_ii());
  ExpectValidates(TestSignatures::i_ii(),
                  {WASM_LOCAL_GET(0),
                   WASM_IF_X(sig1, WASM_LOCAL_GET(0),
                             WASM_I32_ADD(WASM_NOP, WASM_LOCAL_GET(1)))});
  ExpectValidates(TestSignatures::i_ii(),
                  {WASM_LOCAL_GET(0),
                   WASM_IF_ELSE_X(sig1, WASM_LOCAL_GET(0),
                                  WASM_I32_ADD(WASM_NOP, WASM_LOCAL_GET(1)),
                                  WASM_I32_EQZ(WASM_NOP))});
  ExpectValidates(
      TestSignatures::i_ii(),
      {WASM_LOCAL_GET(0), WASM_LOCAL_GET(1),
       WASM_IF_ELSE_X(sig2, WASM_LOCAL_GET(0), WASM_I32_ADD(WASM_NOP, WASM_NOP),
                      WASM_I32_MUL(WASM_NOP, WASM_NOP))});
  ExpectValidates(TestSignatures::i_ii(),
                  {WASM_LOCAL_GET(0), WASM_LOCAL_GET(1),
                   WASM_IF_X(sig1, WASM_LOCAL_GET(0), WASM_NOP),
                   WASM_I32_ADD(WASM_NOP, WASM_NOP)});
  ExpectValidates(TestSignatures::i_ii(),
                  {WASM_LOCAL_GET(0), WASM_LOCAL_GET(1),
                   WASM_IF_ELSE_X(sig1, WASM_LOCAL_GET(0), WASM_NOP,
                                  WASM_I32_EQZ(WASM_NOP)),
                   WASM_I32_ADD(WASM_NOP, WASM_NOP)});
}

TEST_F(FunctionBodyDecoderTest, Regression709741) {
  AddLocals(kWasmI32, kV8MaxWasmFunctionLocals - 1);
  ExpectValidates(TestSignatures::v_v(), {WASM_NOP});
  uint8_t code[] = {WASM_NOP, WASM_END};

  for (size_t i = 0; i < arraysize(code); ++i) {
    FunctionBody body(TestSignatures::v_v(), 0, code, code + i);
    WasmDetectedFeatures unused_detected_features;
    DecodeResult result =
        ValidateFunctionBody(this->zone(), WasmEnabledFeatures::All(), module,
                             &unused_detected_features, body);
    if (result.ok()) {
      std::ostringstream str;
      str << "Expected verification to fail";
    }
  }
}

TEST_F(FunctionBodyDecoderTest, MemoryInit) {
  builder.AddMemory();
  builder.SetDataSegmentCount(1);

  ExpectValidates(TestSignatures::v_v(),
                  {WASM_MEMORY_INIT(0, WASM_ZERO, WASM_ZERO, WASM_ZERO)});
  ExpectFailure(TestSignatures::v_v(),
                {WASM_TABLE_INIT(0, 1, WASM_ZERO, WASM_ZERO, WASM_ZERO)});
}

TEST_F(FunctionBodyDecoderTest, MemoryInitInvalid) {
  builder.AddMemory();
  builder.SetDataSegmentCount(1);

  uint8_t code[] = {WASM_MEMORY_INIT(0, WASM_ZERO, WASM_ZERO, WASM_ZERO),
                    WASM_END};
  for (size_t i = 0; i <= arraysize(code); ++i) {
    Validate(i == arraysize(code), TestSignatures::v_v(),
             base::VectorOf(code, i), kOmitEnd);
  }
}

TEST_F(FunctionBodyDecoderTest, DataDrop) {
  builder.AddMemory();
  builder.SetDataSegmentCount(1);

  ExpectValidates(TestSignatures::v_v(), {WASM_DATA_DROP(0)});
  ExpectFailure(TestSignatures::v_v(), {WASM_DATA_DROP(1)});
}

TEST_F(FunctionBodyDecoderTest, DataSegmentIndexUnsigned) {
  builder.AddMemory();
  builder.SetDataSegmentCount(65);

  // Make sure that the index is interpreted as an unsigned number; 64 is
  // interpreted as -64 when decoded as a signed LEB.
  ExpectValidates(TestSignatures::v_v(),
                  {WASM_MEMORY_INIT(64, WASM_ZERO, WASM_ZERO, WASM_ZERO)});
  ExpectValidates(TestSignatures::v_v(), {WASM_DATA_DROP(64)});
}

TEST_F(FunctionBodyDecoderTest, MemoryCopy) {
  builder.AddMemory();

  ExpectValidates(TestSignatures::v_v(),
                  {WASM_MEMORY0_COPY(WASM_ZERO, WASM_ZERO, WASM_ZERO)});
}

TEST_F(FunctionBodyDecoderTest, MemoryFill) {
  builder.AddMemory();

  ExpectValidates(TestSignatures::v_v(),
                  {WASM_MEMORY_FILL(WASM_ZERO, WASM_ZERO, WASM_ZERO)});
}

TEST_F(FunctionBodyDecoderTest, BulkMemoryOpsWithoutMemory) {
  ExpectFailure(TestSignatures::v_v(),
                {WASM_MEMORY_INIT(0, WASM_ZERO, WASM_ZERO, WASM_ZERO)});
  ExpectFailure(TestSignatures::v_v(),
                {WASM_MEMORY0_COPY(WASM_ZERO, WASM_ZERO, WASM_ZERO)});
  ExpectFailure(TestSignatures::v_v(),
                {WASM_MEMORY_FILL(WASM_ZERO, WASM_ZERO, WASM_ZERO)});
}

TEST_F(FunctionBodyDecoderTest, TableInit) {
  builder.AddTable(wasm::kWasmFuncRef);
  builder.AddPassiveElementSegment(wasm::kWasmFuncRef);

  ExpectValidates(TestSignatures::v_v(),
                  {WASM_TABLE_INIT(0, 0, WASM_ZERO, WASM_ZERO, WASM_ZERO)});
  ExpectFailure(TestSignatures::v_v(),
                {WASM_TABLE_INIT(0, 1, WASM_ZERO, WASM_ZERO, WASM_ZERO)});
}

TEST_F(FunctionBodyDecoderTest, TableInitWrongType) {
  uint32_t table_index = builder.AddTable(wasm::kWasmFuncRef);
  uint32_t element_index =
      builder.AddPassiveElementSegment(wasm::kWasmExternRef);
  ExpectFailure(TestSignatures::v_v(),
                {WASM_TABLE_INIT(table_index, element_index, WASM_ZERO,
                                 WASM_ZERO, WASM_ZERO)});
}

TEST_F(FunctionBodyDecoderTest, TableInitInvalid) {
  builder.AddTable(wasm::kWasmFuncRef);
  builder.AddPassiveElementSegment(wasm::kWasmFuncRef);

  uint8_t code[] = {WASM_TABLE_INIT(0, 0, WASM_ZERO, WASM_ZERO, WASM_ZERO),
                    WASM_END};
  for (size_t i = 0; i <= arraysize(code); ++i) {
    Validate(i == arraysize(code), TestSignatures::v_v(),
             base::VectorOf(code, i), kOmitEnd);
  }
}

TEST_F(FunctionBodyDecoderTest, ElemDrop) {
  builder.AddTable(wasm::kWasmFuncRef);
  builder.AddPassiveElementSegment(wasm::kWasmFuncRef);

  ExpectValidates(TestSignatures::v_v(), {WASM_ELEM_DROP(0)});
  ExpectFailure(TestSignatures::v_v(), {WASM_ELEM_DROP(1)});
}

TEST_F(FunctionBodyDecoderTest, TableInitDeclarativeElem) {
  builder.AddTable(wasm::kWasmFuncRef);
  builder.AddDeclarativeElementSegment();
  uint8_t code[] = {WASM_TABLE_INIT(0, 0, WASM_ZERO, WASM_ZERO, WASM_ZERO),
                    WASM_END};
  for (size_t i = 0; i <= arraysize(code); ++i) {
    Validate(i == arraysize(code), TestSignatures::v_v(),
             base::VectorOf(code, i), kOmitEnd);
  }
}

TEST_F(FunctionBodyDecoderTest, DeclarativeElemDrop) {
  builder.AddTable(wasm::kWasmFuncRef);
  builder.AddDeclarativeElementSegment();
  ExpectValidates(TestSignatures::v_v(), {WASM_ELEM_DROP(0)});
  ExpectFailure(TestSignatures::v_v(), {WASM_ELEM_DROP(1)});
}

TEST_F(FunctionBodyDecoderTest, RefFuncDeclared) {
  uint8_t function_index = builder.AddFunction(TestSignatures::v_i());
  ExpectValidates(TestSignatures::c_v(), {WASM_REF_FUNC(function_index)});
}

TEST_F(FunctionBodyDecoderTest, RefFuncUndeclared) {
  uint8_t function_index = builder.AddFunction(TestSignatures::v_i(), false);
  ExpectFailure(TestSignatures::c_v(), {WASM_REF_FUNC(function_index)});
}

TEST_F(FunctionBodyDecoderTest, ElemSegmentIndexUnsigned) {
  builder.AddTable(wasm::kWasmFuncRef);
  for (int i = 0; i < 65; ++i) {
    builder.AddPassiveElementSegment(wasm::kWasmFuncRef);
  }

  // Make sure that the index is interpreted as an unsigned number; 64 is
  // interpreted as -64 when decoded as a signed LEB.
  ExpectValidates(TestSignatures::v_v(),
                  {WASM_TABLE_INIT(0, 64, WASM_ZERO, WASM_ZERO, WASM_ZERO)});
  ExpectValidates(TestSignatures::v_v(), {WASM_ELEM_DROP(64)});
}

TEST_F(FunctionBodyDecoderTest, TableCopy) {
  uint8_t table_index = builder.AddTable(wasm::kWasmVoid);

  ExpectValidates(TestSignatures::v_v(),
                  {WASM_TABLE_COPY(table_index, table_index, WASM_ZERO,
                                   WASM_ZERO, WASM_ZERO)});
}

TEST_F(FunctionBodyDecoderTest, TableCopyWrongType) {
  uint8_t dst_table_index = builder.AddTable(wasm::kWasmFuncRef);
  uint8_t src_table_index = builder.AddTable(wasm::kWasmExternRef);
  ExpectFailure(TestSignatures::v_v(),
                {WASM_TABLE_COPY(dst_table_index, src_table_index, WASM_ZERO,
                                 WASM_ZERO, WASM_ZERO)});
}

TEST_F(FunctionBodyDecoderTest, TableGrow) {
  uint8_t tab_func = builder.AddTable(kWasmFuncRef, 10, true, 20);
  uint8_t tab_ref = builder.AddTable(kWasmExternRef, 10, true, 20);

  ExpectValidates(
      TestSignatures::i_c(),
      {WASM_TABLE_GROW(tab_func, WASM_REF_NULL(kFuncRefCode), WASM_ONE)});
  ExpectValidates(
      TestSignatures::i_a(),
      {WASM_TABLE_GROW(tab_ref, WASM_REF_NULL(kExternRefCode), WASM_ONE)});
  // FuncRef table cannot be initialized with an ExternRef value.
  ExpectFailure(TestSignatures::i_a(),
                {WASM_TABLE_GROW(tab_func, WASM_LOCAL_GET(0), WASM_ONE)});
  // ExternRef table cannot be initialized with a FuncRef value.
  ExpectFailure(TestSignatures::i_c(),
                {WASM_TABLE_GROW(tab_ref, WASM_LOCAL_GET(0), WASM_ONE)});
  // Check that the table index gets verified.
  ExpectFailure(
      TestSignatures::i_a(),
      {WASM_TABLE_GROW(tab_ref + 2, WASM_REF_NULL(kExternRefCode), WASM_ONE)});
}

TEST_F(FunctionBodyDecoderTest, TableSize) {
  int tab = builder.AddTable(kWasmFuncRef, 10, true, 20);
  ExpectValidates(TestSignatures::i_v(), {WASM_TABLE_SIZE(tab)});
  ExpectFailure(TestSignatures::i_v(), {WASM_TABLE_SIZE(tab + 2)});
}

TEST_F(FunctionBodyDecoderTest, TableFill) {
  uint8_t tab_func = builder.AddTable(kWasmFuncRef, 10, true, 20);
  uint8_t tab_ref = builder.AddTable(kWasmExternRef, 10, true, 20);
  ExpectValidates(TestSignatures::v_c(),
                  {WASM_TABLE_FILL(tab_func, WASM_ONE,
                                   WASM_REF_NULL(kFuncRefCode), WASM_ONE)});
  ExpectValidates(TestSignatures::v_a(),
                  {WASM_TABLE_FILL(tab_ref, WASM_ONE,
                                   WASM_REF_NULL(kExternRefCode), WASM_ONE)});
  // FuncRef table cannot be initialized with an ExternRef value.
  ExpectFailure(
      TestSignatures::v_a(),
      {WASM_TABLE_FILL(tab_func, WASM_ONE, WASM_LOCAL_GET(0), WASM_ONE)});
  // ExternRef table cannot be initialized with a FuncRef value.
  ExpectFailure(
      TestSignatures::v_c(),
      {WASM_TABLE_FILL(tab_ref, WASM_ONE, WASM_LOCAL_GET(0), WASM_ONE)});
  // Check that the table index gets verified.
  ExpectFailure(TestSignatures::v_a(),
                {WASM_TABLE_FILL(tab_ref + 2, WASM_ONE,
                                 WASM_REF_NULL(kExternRefCode), WASM_ONE)});
}

TEST_F(FunctionBodyDecoderTest, TableOpsWithoutTable) {
  ExpectFailure(TestSignatures::i_v(),
                {WASM_TABLE_GROW(0, WASM_REF_NULL(kExternRefCode), WASM_ONE)});
  ExpectFailure(TestSignatures::i_v(), {WASM_TABLE_SIZE(0)});
  ExpectFailure(
      TestSignatures::i_a(),
      {WASM_TABLE_FILL(0, WASM_ONE, WASM_REF_NULL(kExternRefCode), WASM_ONE)});
  builder.AddPassiveElementSegment(wasm::kWasmFuncRef);
  ExpectFailure(TestSignatures::v_v(),
                {WASM_TABLE_INIT(0, 0, WASM_ZERO, WASM_ZERO, WASM_ZERO)});
  ExpectFailure(TestSignatures::v_v(),
                {WASM_TABLE_COPY(0, 0, WASM_ZERO, WASM_ZERO, WASM_ZERO)});
}

TEST_F(FunctionBodyDecoderTest, TableCopyMultiTable) {
  {
    TestModuleBuilder builder;
    builder.AddTable(kWasmExternRef, 10, true, 20);
    builder.AddPassiveElementSegment(wasm::kWasmFuncRef);
    module = builder.module();
    // We added one table, therefore table.copy on table 0 should work.
    int table_src = 0;
    int table_dst = 0;
    ExpectValidates(TestSignatures::v_v(),
                    {WASM_TABLE_COPY(table_dst, table_src, WASM_ZERO, WASM_ZERO,
                                     WASM_ZERO)});
    // There is only one table, so table.copy on table 1 should fail.
    table_src = 0;
    table_dst = 1;
    ExpectFailure(TestSignatures::v_v(),
                  {WASM_TABLE_COPY(table_dst, table_src, WASM_ZERO, WASM_ZERO,
                                   WASM_ZERO)});
    table_src = 1;
    table_dst = 0;
    ExpectFailure(TestSignatures::v_v(),
                  {WASM_TABLE_COPY(table_dst, table_src, WASM_ZERO, WASM_ZERO,
                                   WASM_ZERO)});
  }
  {
    TestModuleBuilder builder;
    builder.AddTable(kWasmExternRef, 10, true, 20);
    builder.AddTable(kWasmExternRef, 10, true, 20);
    builder.AddPassiveElementSegment(wasm::kWasmFuncRef);
    module = builder.module();
    // We added two tables, therefore table.copy on table 0 should work.
    int table_src = 0;
    int table_dst = 0;
    ExpectValidates(TestSignatures::v_v(),
                    {WASM_TABLE_COPY(table_dst, table_src, WASM_ZERO, WASM_ZERO,
                                     WASM_ZERO)});
    // Also table.copy on table 1 should work now.
    table_src = 1;
    table_dst = 0;
    ExpectValidates(TestSignatures::v_v(),
                    {WASM_TABLE_COPY(table_dst, table_src, WASM_ZERO, WASM_ZERO,
                                     WASM_ZERO)});
    table_src = 0;
    table_dst = 1;
    ExpectValidates(TestSignatures::v_v(),
                    {WASM_TABLE_COPY(table_dst, table_src, WASM_ZERO, WASM_ZERO,
                                     WASM_ZERO)});
  }
}

TEST_F(FunctionBodyDecoderTest, TableInitMultiTable) {
  {
    TestModuleBuilder builder;
    builder.AddTable(kWasmExternRef, 10, true, 20);
    builder.AddPassiveElementSegment(wasm::kWasmExternRef);
    module = builder.module();
    // We added one table, therefore table.init on table 0 should work.
    int table_index = 0;
    ExpectValidates(
        TestSignatures::v_v(),
        {WASM_TABLE_INIT(table_index, 0, WASM_ZERO, WASM_ZERO, WASM_ZERO)});
    // There is only one table, so table.init on table 1 should fail.
    table_index = 1;
    ExpectFailure(
        TestSignatures::v_v(),
        {WASM_TABLE_INIT(table_index, 0, WASM_ZERO, WASM_ZERO, WASM_ZERO)});
  }
  {
    TestModuleBuilder builder;
    builder.AddTable(kWasmExternRef, 10, true, 20);
    builder.AddTable(kWasmExternRef, 10, true, 20);
    builder.AddPassiveElementSegment(wasm::kWasmExternRef);
    module = builder.module();
    // We added two tables, therefore table.init on table 0 should work.
    int table_index = 0;
    ExpectValidates(
        TestSignatures::v_v(),
        {WASM_TABLE_INIT(table_index, 0, WASM_ZERO, WASM_ZERO, WASM_ZERO)});
    // Also table.init on table 1 should work now.
    table_index = 1;
    ExpectValidates(
        TestSignatures::v_v(),
        {WASM_TABLE_INIT(table_index, 0, WASM_ZERO, WASM_ZERO, WASM_ZERO)});
  }
}

TEST_F(FunctionBodyDecoderTest, UnpackPackedTypes) {
  {
    TestModuleBuilder builder;
    ModuleTypeIndex type_index =
        builder.AddStruct({F(kWasmI8, true), F(kWasmI16, false)}).ref_index();
    module = builder.module();
    ExpectValidates(TestSignatures::v_v(),
                    {WASM_STRUCT_SET(type_index, 0,
                                     WASM_STRUCT_NEW(type_index, WASM_I32V(1),
                                                     WASM_I32V(42)),
                                     WASM_I32V(-1))});
  }
  {
    TestModuleBuilder builder;
    ModuleTypeIndex type_index = builder.AddArray(kWasmI8, true).ref_index();
    module = builder.module();
    ExpectValidates(
        TestSignatures::v_v(),
        {WASM_ARRAY_SET(type_index,
                        WASM_ARRAY_NEW(type_index, WASM_I32V(10), WASM_I32V(5)),
                        WASM_I32V(3), WASM_I32V(12345678))});
  }
}

ValueType ref(HeapType type) { return ValueType::Ref(type); }
ValueType refNull(HeapType type) { return ValueType::RefNull(type); }
ValueType shRef(GenericKind kind) {
  return ValueType::Generic(kind, kNonNullable, SharedFlag{true});
}
ValueType shRefNull(GenericKind kind) {
  return ValueType::Generic(kind, kNullable, SharedFlag{true});
}

TEST_F(FunctionBodyDecoderTest, StructOrArrayNewDefault) {
  TestModuleBuilder builder;
  HeapType struct_type = builder.AddStruct({F(kWasmI32, true)});
  ModuleTypeIndex struct_index = struct_type.ref_index();
  ModuleTypeIndex struct_non_def_index =
      builder.AddStruct({F(ref(struct_type), true)}).ref_index();
  ModuleTypeIndex struct_immutable_index =
      builder.AddStruct({F(kWasmI32, false)}).ref_index();

  HeapType array = builder.AddArray(kWasmI32, true);
  ModuleTypeIndex array_index = array.ref_index();
  ModuleTypeIndex array_non_def_index =
      builder.AddArray(ref(array), true).ref_index();
  ModuleTypeIndex array_immutable_index =
      builder.AddArray(kWasmI32, false).ref_index();

  module = builder.module();

  ExpectValidates(TestSignatures::v_v(),
                  {WASM_STRUCT_NEW_DEFAULT(struct_index), WASM_DROP});
  ExpectFailure(TestSignatures::v_v(),
                {WASM_STRUCT_NEW_DEFAULT(struct_non_def_index), WASM_DROP},
                kAppendEnd,
                "struct.new_default: struct type 1 has field 0 of "
                "non-defaultable type (ref 0)");
  ExpectValidates(TestSignatures::v_v(),
                  {WASM_STRUCT_NEW_DEFAULT(struct_immutable_index), WASM_DROP});
  ExpectValidates(
      TestSignatures::v_v(),
      {WASM_ARRAY_NEW_DEFAULT(array_index, WASM_I32V(3)), WASM_DROP});
  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_ARRAY_NEW_DEFAULT(array_non_def_index, WASM_I32V(3)), WASM_DROP},
      kAppendEnd,
      "array.new_default: array type 4 has non-defaultable element type (ref "
      "3)");
  ExpectValidates(
      TestSignatures::v_v(),
      {WASM_ARRAY_NEW_DEFAULT(array_immutable_index, WASM_I32V(3)), WASM_DROP});
}

TEST_F(FunctionBodyDecoderTest, DefaultableLocal) {
  AddLocals(kWasmExternRef, 1);
  ExpectValidates(TestSignatures::v_v(), {});
}

TEST_F(FunctionBodyDecoderTest, NonDefaultableLocals) {
  WASM_FEATURE_SCOPE(legacy_eh);
  HeapType struct_type = builder.AddStruct({F(kWasmI32, true)});
  ModuleTypeIndex struct_type_index = struct_type.ref_index();
  ValueType rep = ref(struct_type);
  FunctionSig sig(0, 1, &rep);
  AddLocals(rep, 2);
  uint8_t ex = builder.AddTag(TestSignatures::v_v());
  // Declaring non-defaultable locals is fine.
  ExpectValidates(&sig, {});
  // Loading from an uninitialized non-defaultable local fails.
  ExpectFailure(&sig, {WASM_LOCAL_GET(1), WASM_DROP}, kAppendEnd,
                "uninitialized non-defaultable local: 1");
  // Loading from an initialized local is fine.
  ExpectValidates(&sig, {WASM_LOCAL_SET(1, WASM_LOCAL_GET(0)),
                         WASM_LOCAL_GET(1), WASM_DROP});
  ExpectValidates(&sig, {WASM_LOCAL_TEE(1, WASM_LOCAL_GET(0)),
                         WASM_LOCAL_GET(1), WASM_DROP, WASM_DROP});
  // Non-nullable locals must be initialized with non-null values.
  ExpectFailure(&sig, {WASM_LOCAL_SET(1, WASM_REF_NULL(struct_type_index))},
                kAppendEnd,
                "expected type (ref 0), found ref.null of type (ref null 0)");
  // Initialization is propagated into inner blocks.
  ExpectValidates(
      &sig,
      {WASM_LOCAL_SET(1, WASM_LOCAL_GET(0)),
       WASM_BLOCK(WASM_LOCAL_GET(1), WASM_DROP),
       WASM_LOOP(WASM_LOCAL_GET(1), WASM_DROP),
       WASM_IF_ELSE(WASM_ZERO, WASM_SEQ(WASM_LOCAL_GET(1), WASM_DROP),
                    WASM_SEQ(WASM_LOCAL_GET(1), WASM_DROP)),
       kExprTry, kVoidCode, WASM_LOCAL_GET(1), WASM_DROP, kExprCatch, ex,
       WASM_LOCAL_GET(1), WASM_DROP, kExprEnd, WASM_LOCAL_GET(1), WASM_DROP});
  // Initialization is forgotten at the end of a block.
  ExpectFailure(&sig,
                {WASM_LOCAL_SET(1, WASM_LOCAL_GET(0)),
                 WASM_BLOCK(WASM_LOCAL_SET(2, WASM_LOCAL_GET(0))),
                 WASM_LOCAL_GET(1), WASM_DROP,   // OK
                 WASM_LOCAL_GET(2), WASM_DROP},  // Error
                kAppendEnd, "uninitialized non-defaultable local: 2");
  // Initialization is forgotten at the end of if/else, even if both
  // branches initialized the local.
  ExpectFailure(&sig,
                {WASM_IF_ELSE(WASM_ZERO, WASM_LOCAL_SET(1, WASM_LOCAL_GET(0)),
                              WASM_LOCAL_SET(1, WASM_LOCAL_GET(0))),
                 WASM_LOCAL_GET(1), WASM_DROP},
                kAppendEnd, "uninitialized non-defaultable local: 1");
  // Initialization does not carry from the "then" branch to the "else" branch.
  ExpectFailure(&sig,
                {WASM_IF_ELSE(WASM_ONE, WASM_LOCAL_SET(1, WASM_LOCAL_GET(0)),
                              WASM_SEQ(WASM_LOCAL_GET(1), WASM_DROP))},
                kAppendEnd, "uninitialized non-defaultable local: 1");
  // Initialization is forgotten at the end of a loop.
  ExpectFailure(&sig,
                {WASM_LOOP(WASM_LOCAL_SET(1, WASM_LOCAL_GET(0))),
                 WASM_LOCAL_GET(1), WASM_DROP},
                kAppendEnd, "uninitialized non-defaultable local: 1");
  // Initialization is forgotten at the end of a try, with or without catch.
  ExpectFailure(&sig,
                {kExprTry, kVoidCode, WASM_LOCAL_SET(1, WASM_LOCAL_GET(0)),
                 kExprEnd, WASM_LOCAL_GET(1), WASM_DROP},
                kAppendEnd, "uninitialized non-defaultable local: 1");
  ExpectFailure(&sig,
                {kExprTry, kVoidCode, WASM_LOCAL_SET(1, WASM_LOCAL_GET(0)),
                 kExprCatch, ex, WASM_LOCAL_SET(1, WASM_LOCAL_GET(0)), kExprEnd,
                 WASM_LOCAL_GET(1), WASM_DROP},
                kAppendEnd, "uninitialized non-defaultable local: 1");
  ExpectFailure(&sig,
                {kExprTry, kVoidCode, WASM_LOCAL_SET(1, WASM_LOCAL_GET(0)),
                 kExprCatchAll, WASM_LOCAL_SET(1, WASM_LOCAL_GET(0)), kExprEnd,
                 WASM_LOCAL_GET(1), WASM_DROP},
                kAppendEnd, "uninitialized non-defaultable local: 1");
  // Initialization does not carry from a "try" block to its "catch" block.
  ExpectFailure(&sig,
                {kExprTry, kVoidCode, WASM_LOCAL_SET(1, WASM_LOCAL_GET(0)),
                 kExprCatch, ex, WASM_LOCAL_GET(1), WASM_DROP, kExprEnd},
                kAppendEnd, "uninitialized non-defaultable local: 1");
}

TEST_F(FunctionBodyDecoderTest, RefEqUnreachable) {
  ValueType reps[] = {kWasmI32, kWasmEqRef, shRefNull(GenericKind::kEq)};
  FunctionSig sig(1, 2, reps);

  // Missing operands in unreachable code are bottom, which matches anything.
  ExpectValidates(&sig, {WASM_UNREACHABLE, kExprRefEq});
  ExpectValidates(&sig, {WASM_UNREACHABLE, WASM_LOCAL_GET(0), kExprRefEq});
  ExpectValidates(&sig, {WASM_UNREACHABLE, WASM_LOCAL_GET(1), kExprRefEq});

  // Operands that were pushed explicitly are still type-checked.
  ExpectFailure(&sig, {WASM_UNREACHABLE, WASM_I32V(3), kExprRefEq}, kAppendEnd,
                "ref.eq[1] expected either eqref or (ref null shared eq), "
                "found i32.const of type i32");
  ExpectFailure(&sig,
                {WASM_UNREACHABLE, WASM_I32V(3), WASM_LOCAL_GET(0), kExprRefEq},
                kAppendEnd,
                "ref.eq[0] expected either eqref or (ref null shared eq), "
                "found i32.const of type i32");
  ExpectFailure(
      &sig,
      {WASM_UNREACHABLE, WASM_LOCAL_GET(0), WASM_LOCAL_GET(1), kExprRefEq},
      kAppendEnd, "sharedness of both operands must match");
}

TEST_F(FunctionBodyDecoderTest, RefEq) {
  HeapType struct_type = builder.AddStruct({F(kWasmI32, true)});
  ValueType eqref_subtypes[] = {kWasmEqRef,
                                kWasmI31Ref,
                                kWasmI31Ref.AsNonNull(),
                                kWasmEqRef.AsNonNull(),
                                kWasmStructRef,
                                kWasmArrayRef,
                                shRefNull(GenericKind::kEq),
                                shRefNull(GenericKind::kI31),
                                shRef(GenericKind::kStruct),
                                shRef(GenericKind::kArray),
                                ref(struct_type),
                                refNull(struct_type)};
  ValueType non_eqref_subtypes[] = {kWasmI32,
                                    kWasmI64,
                                    kWasmF32,
                                    kWasmF64,
                                    kWasmS128,
                                    kWasmFuncRef,
                                    kWasmExternRef,
                                    kWasmAnyRef,
                                    kWasmExnRef,
                                    ref(kWasmExternRef),
                                    ref(kWasmAnyRef),
                                    ref(kWasmFuncRef),
                                    ref(kWasmExnRef),
                                    shRefNull(GenericKind::kExtern),
                                    shRefNull(GenericKind::kAny),
                                    shRefNull(GenericKind::kFunc),
                                    shRefNull(GenericKind::kExn)};

  for (ValueType type1 : eqref_subtypes) {
    for (ValueType type2 : eqref_subtypes) {
      ValueType reps[] = {kWasmI32, type1, type2};
      FunctionSig sig(1, 2, reps);
      if (type1.is_shared() == type2.is_shared()) {
        ExpectValidates(&sig,
                        {WASM_REF_EQ(WASM_LOCAL_GET(0), WASM_LOCAL_GET(1))});
      } else {
        ExpectFailure(&sig, {WASM_REF_EQ(WASM_LOCAL_GET(0), WASM_LOCAL_GET(1))},
                      kAppendEnd, "sharedness of both operands must match");
      }
    }
  }

  for (ValueType type1 : eqref_subtypes) {
    for (ValueType type2 : non_eqref_subtypes) {
      ValueType reps[] = {kWasmI32, type1, type2};
      FunctionSig sig(1, 2, reps);
      ExpectFailure(&sig, {WASM_REF_EQ(WASM_LOCAL_GET(0), WASM_LOCAL_GET(1))},
                    kAppendEnd,
                    "expected either eqref or (ref null shared eq), found "
                    "local.get of type");
      ExpectFailure(&sig, {WASM_REF_EQ(WASM_LOCAL_GET(1), WASM_LOCAL_GET(0))},
                    kAppendEnd,
                    "expected either eqref or (ref null shared eq), found "
                    "local.get of type");
    }
  }
}

// TODO(jkummerow): Drop these.
using HeapRep = HeapType;
HeapRep Repr(HeapType type) { return type; }

TEST_F(FunctionBodyDecoderTest, RefAsNonNull) {
  HeapRep struct_type_index = Repr(builder.AddStruct({F(kWasmI32, true)}));
  HeapRep array_type_index = Repr(builder.AddArray(kWasmI32, true));
  HeapRep heap_types[] = {struct_type_index, array_type_index, kWasmExnRef,
                          kWasmFuncRef,      kWasmEqRef,       kWasmExternRef,
                          kWasmAnyRef,       kWasmI31Ref};

  ValueType non_compatible_types[] = {kWasmI32, kWasmI64, kWasmF32, kWasmF64,
                                      kWasmS128};

  // It works with nullable types.
  for (HeapRep heap_type : heap_types) {
    ValueType reprs[] = {ValueType::Ref(heap_type),
                         ValueType::RefNull(heap_type)};
    FunctionSig sig(1, 1, reprs);
    ExpectValidates(&sig, {WASM_REF_AS_NON_NULL(WASM_LOCAL_GET(0))});
  }

  // It works with non-nullable types.
  for (HeapRep heap_type : heap_types) {
    ValueType reprs[] = {ValueType::Ref(heap_type), ValueType::Ref(heap_type)};
    FunctionSig sig(1, 1, reprs);
    ExpectValidates(&sig, {WASM_REF_AS_NON_NULL(WASM_LOCAL_GET(0))});
  }

  // It fails with other types.
  for (ValueType type : non_compatible_types) {
    FunctionSig sig(0, 1, &type);
    ExpectFailure(
        &sig, {WASM_REF_AS_NON_NULL(WASM_LOCAL_GET(0)), kExprDrop}, kAppendEnd,
        "ref.as_non_null[0] expected reference type, found local.get of type");
  }
}

TEST_F(FunctionBodyDecoderTest, RefNull) {
  HeapRep struct_type_index = Repr(builder.AddStruct({F(kWasmI32, true)}));
  HeapRep array_type_index = Repr(builder.AddArray(kWasmI32, true));
  HeapRep type_reprs[] = {struct_type_index, array_type_index, kWasmExnRef,
                          kWasmFuncRef,      kWasmEqRef,       kWasmExternRef,
                          kWasmAnyRef,       kWasmI31Ref,      kWasmNullRef};
  // It works with heap types.
  for (HeapRep type_repr : type_reprs) {
    const ValueType type = ValueType::RefNull(type_repr);
    const FunctionSig sig(1, 0, &type);
    ExpectValidates(&sig, {WASM_REF_NULL(WASM_HEAP_TYPE(HeapType(type_repr)))});
  }
  // It fails for undeclared types.
  ExpectFailure(TestSignatures::v_v(), {WASM_REF_NULL(42), kExprDrop},
                kAppendEnd, "Type index 42 is out of bounds");
}

TEST_F(FunctionBodyDecoderTest, ExactHeapTypeEncoding) {
  WASM_FEATURE_SCOPE(custom_descriptors);
  WASM_FEATURE_SCOPE(shared);
  HeapType struct_heap_type = builder.AddStruct({F(kWasmI32, true)});
  uint8_t struct_index = struct_heap_type.ref_index().index;
  const ValueType exact_type = ValueType::RefNull(struct_heap_type.AsExact());
  const FunctionSig sig(1, 0, &exact_type);

  // 1-byte kExactCode followed by 1-byte or multi-byte u32v type index.
  ExpectValidates(&sig, {kExprRefNull, kExactCode, struct_index});
  ExpectValidates(&sig, {kExprRefNull, kExactCode, U32V_2(struct_index)});

  // Multi-byte encodings of kExactCode (0x62 = -30) are invalid.
  ExpectFailure(
      TestSignatures::v_v(),
      {kExprRefNull, kExactCode | 0x80, 0x7f, struct_index, kExprDrop},
      kAppendEnd, "Unknown heap type -30");
  ExpectFailure(TestSignatures::v_v(),
                {kExprRefNull, kExactCode | 0x80, 0xff, 0xff, 0xff, 0x7f,
                 struct_index, kExprDrop},
                kAppendEnd, "Unknown heap type -30");

  // 'shared' prefix before 'exact' is invalid.
  ExpectFailure(
      TestSignatures::v_v(),
      {kExprRefNull, kSharedFlagCode, kExactCode, struct_index, kExprDrop},
      kAppendEnd, "invalid heap type 'shared exact'");
}

TEST_F(FunctionBodyDecoderTest, RefIsNull) {
  ExpectValidates(TestSignatures::i_i(),
                  {WASM_REF_IS_NULL(WASM_REF_NULL(kExternRefCode))});
  ExpectFailure(
      TestSignatures::i_i(), {WASM_REF_IS_NULL(WASM_LOCAL_GET(0))}, kAppendEnd,
      "ref.is_null[0] expected reference type, found local.get of type i32");

  HeapRep struct_type_index = Repr(builder.AddStruct({F(kWasmI32, true)}));
  HeapRep array_type_index = Repr(builder.AddArray(kWasmI32, true));
  HeapRep heap_types[] = {struct_type_index, array_type_index, kWasmFuncRef,
                          kWasmEqRef,        kWasmExternRef,   kWasmAnyRef,
                          kWasmI31Ref};

  for (HeapRep heap_type : heap_types) {
    const ValueType types[] = {kWasmI32, ValueType::RefNull(heap_type)};
    const FunctionSig sig(1, 1, types);
    // It works for nullable references.
    ExpectValidates(&sig, {WASM_REF_IS_NULL(WASM_LOCAL_GET(0))});
    // It works for non-nullable references.
    ExpectValidates(
        &sig, {WASM_REF_IS_NULL(WASM_REF_AS_NON_NULL(WASM_LOCAL_GET(0)))});
  }

  // It fails if the argument type is not a reference type.
  ExpectFailure(
      TestSignatures::v_v(), {WASM_REF_IS_NULL(WASM_I32V(0)), kExprDrop},
      kAppendEnd,
      "ref.is_null[0] expected reference type, found i32.const of type i32");
}

TEST_F(FunctionBodyDecoderTest, BrOnNull) {
  HeapRep struct_type_index = Repr(builder.AddStruct({F(kWasmI32, true)}));
  HeapRep array_type_index = Repr(builder.AddArray(kWasmI32, true));
  HeapRep type_reprs[] = {struct_type_index, array_type_index, kWasmFuncRef,
                          kWasmEqRef,        kWasmExternRef,   kWasmAnyRef,
                          kWasmI31Ref,       kWasmNullRef};

  for (HeapRep type_repr : type_reprs) {
    const ValueType reps[] = {ValueType::Ref(type_repr),
                              ValueType::RefNull(type_repr)};
    const FunctionSig sig(1, 1, reps);
    ExpectValidates(
        &sig, {WASM_BLOCK_R(reps[0], WASM_REF_AS_NON_NULL(WASM_LOCAL_GET(0)),
                            WASM_BR_ON_NULL(0, WASM_LOCAL_GET(0)), WASM_I32V(0),
                            kExprSelectWithType, 1, WASM_REF_TYPE(reps[0]))});
    // Should have block return value on stack before calling br_on_null.
    ExpectFailure(&sig,
                  {WASM_BLOCK_R(reps[0], WASM_BR_ON_NULL(0, WASM_LOCAL_GET(0)),
                                WASM_I32V(0), kExprSelectWithType, 1,
                                WASM_REF_TYPE(reps[0]))},
                  kAppendEnd,
                  "expected 1 elements on the stack for branch, found 0");
  }
}

TEST_F(FunctionBodyDecoderTest, BrOnNonNull) {
  HeapRep struct_type_index = Repr(builder.AddStruct({F(kWasmI32, true)}));
  HeapRep array_type_index = Repr(builder.AddArray(kWasmI32, true));
  HeapRep type_reprs[] = {struct_type_index, array_type_index, kWasmFuncRef,
                          kWasmEqRef,        kWasmExternRef,   kWasmAnyRef,
                          kWasmI31Ref};

  for (HeapRep type_repr : type_reprs) {
    const ValueType reps[] = {ValueType::Ref(type_repr),
                              ValueType::RefNull(type_repr)};
    const FunctionSig sig(1, 1, reps);
    ExpectValidates(
        &sig,
        {WASM_BLOCK_R(reps[0], WASM_BR_ON_NON_NULL(0, WASM_LOCAL_GET(0)),
                      WASM_RETURN(WASM_REF_AS_NON_NULL(WASM_LOCAL_GET(0))))});

    // Wrong branch type.
    ExpectFailure(
        &sig,
        {WASM_BLOCK_I(WASM_BR_ON_NON_NULL(0, WASM_LOCAL_GET(0)),
                      WASM_RETURN(WASM_REF_AS_NON_NULL(WASM_LOCAL_GET(0))))},
        kAppendEnd,
        ("type error in branch[0] (expected i32, got " + reps[0].name() + ")")
            .c_str());

    // br_on_non_null does not leave a value on the stack.
    ExpectFailure(&sig, {WASM_BR_ON_NON_NULL(0, WASM_LOCAL_GET(0))}, kAppendEnd,
                  "expected 1 elements on the stack for fallthru, found 0");

    // Target branch must have arity >= 1.
    ExpectFailure(FunctionSig::Build(this->zone(), {}, {reps[1]}),
                  {WASM_BR_ON_NON_NULL(0, WASM_LOCAL_GET(0))}, kAppendEnd,
                  "br_on_non_null must target a branch of arity at least 1");
  }
}

TEST_F(FunctionBodyDecoderTest, GCStruct) {
  HeapType struct_heaptype = builder.AddStruct({F(kWasmI32, true)});
  ModuleTypeIndex struct_type_index = struct_heaptype.ref_index();
  HeapType array_type = builder.AddArray(kWasmI32, true);
  ModuleTypeIndex array_type_index = array_type.ref_index();
  HeapType immutable_struct_type = builder.AddStruct({F(kWasmI32, false)});
  ModuleTypeIndex immutable_struct_type_index =
      immutable_struct_type.ref_index();
  uint8_t field_index = 0;

  ValueType struct_type = ValueType::Ref(struct_heaptype);
  ValueType reps_i_r[] = {kWasmI32, struct_type};
  ValueType reps_f_r[] = {kWasmF32, struct_type};
  const FunctionSig sig_i_r(1, 1, reps_i_r);
  const FunctionSig sig_v_r(0, 1, &struct_type);
  const FunctionSig sig_r_v(1, 0, &struct_type);
  const FunctionSig sig_f_r(1, 1, reps_f_r);

  /** struct.new **/
  ExpectValidates(&sig_r_v, {WASM_STRUCT_NEW(struct_type_index, WASM_I32V(0))});
  // Too few arguments.
  ExpectFailure(&sig_r_v,
                {WASM_GC_OP(kExprStructNew), ToByte(struct_type_index)},
                kAppendEnd,
                "not enough arguments on the stack for struct.new "
                "(need 1, got 0)");
  // Too many arguments.
  ExpectFailure(
      &sig_r_v,
      {WASM_STRUCT_NEW(struct_type_index, WASM_I32V(0), WASM_I32V(1))},
      kAppendEnd, "expected 1 elements on the stack for fallthru, found 2");
  // Mistyped arguments.
  ExpectFailure(&sig_v_r,
                {WASM_STRUCT_NEW(struct_type_index, WASM_LOCAL_GET(0))},
                kAppendEnd,
                "struct.new[0] expected type i32, found local.get of "
                "type (ref 0)");
  // Wrongly typed index.
  ExpectFailure(TestSignatures::v_v(),
                {WASM_STRUCT_NEW(array_type_index, WASM_I32V(0)), kExprDrop},
                kAppendEnd, "invalid struct index: 1");
  // Out-of-bounds index.
  ExpectFailure(TestSignatures::v_v(),
                {WASM_STRUCT_NEW(42, WASM_I32V(0)), kExprDrop}, kAppendEnd,
                "invalid struct index: 42");

  /** struct.get **/
  ExpectValidates(&sig_i_r, {WASM_STRUCT_GET(struct_type_index, field_index,
                                             WASM_LOCAL_GET(0))});
  // With non-nullable struct.
  ExpectValidates(&sig_i_r,
                  {WASM_STRUCT_GET(struct_type_index, field_index,
                                   WASM_REF_AS_NON_NULL(WASM_LOCAL_GET(0)))});
  // Wrong index.
  ExpectFailure(
      &sig_v_r,
      {WASM_STRUCT_GET(struct_type_index, field_index + 1, WASM_LOCAL_GET(0)),
       kExprDrop},
      kAppendEnd, "invalid field index: 1");
  // Mistyped expected type.
  ExpectFailure(
      &sig_f_r,
      {WASM_STRUCT_GET(struct_type_index, field_index, WASM_LOCAL_GET(0))},
      kAppendEnd, "type error in fallthru[0] (expected f32, got i32)");

  /** struct.set **/
  ExpectValidates(&sig_v_r, {WASM_STRUCT_SET(struct_type_index, field_index,
                                             WASM_LOCAL_GET(0), WASM_I32V(0))});
  // Non-nullable struct.
  ExpectValidates(
      &sig_v_r,
      {WASM_STRUCT_SET(struct_type_index, field_index,
                       WASM_REF_AS_NON_NULL(WASM_LOCAL_GET(0)), WASM_I32V(0))});
  // Wrong index.
  ExpectFailure(&sig_v_r,
                {WASM_STRUCT_SET(struct_type_index, field_index + 1,
                                 WASM_LOCAL_GET(0), WASM_I32V(0))},
                kAppendEnd, "invalid field index: 1");
  // Mistyped input.
  ExpectFailure(&sig_v_r,
                {WASM_STRUCT_SET(struct_type_index, field_index,
                                 WASM_LOCAL_GET(0), WASM_I64V(0))},
                kAppendEnd,
                "struct.set[1] expected type i32, found i64.const of type i64");
  // Expecting output.
  ExpectFailure(&sig_i_r,
                {WASM_STRUCT_SET(struct_type_index, field_index,
                                 WASM_LOCAL_GET(0), WASM_I32V(0))},
                kAppendEnd,
                "expected 1 elements on the stack for fallthru, found 0");
  // Setting immutable field.
  ExpectFailure(TestSignatures::v_v(),
                {WASM_STRUCT_SET(
                    immutable_struct_type_index, field_index,
                    WASM_STRUCT_NEW(immutable_struct_type_index, WASM_I32V(42)),
                    WASM_I32V(0))},
                kAppendEnd, "struct.set: Field 0 of type 2 is immutable.");

  // struct.get_s/u fail
  ExpectFailure(
      &sig_i_r,
      {WASM_STRUCT_GET_S(struct_type_index, field_index, WASM_LOCAL_GET(0))},
      kAppendEnd,
      "struct.get_s: Field 0 of type 0 has type i32. Use struct.get instead.");

  ExpectFailure(
      &sig_i_r,
      {WASM_STRUCT_GET_U(struct_type_index, field_index, WASM_LOCAL_GET(0))},
      kAppendEnd,
      "struct.get_u: Field 0 of type 0 has type i32. Use struct.get instead.");
}

TEST_F(FunctionBodyDecoderTest, GCArray) {
  HeapType array_heaptype = builder.AddArray(kWasmFuncRef, true);
  ModuleTypeIndex array_type_index = array_heaptype.ref_index();
  HeapType struct_type = builder.AddStruct({F(kWasmI32, false)});
  ModuleTypeIndex struct_type_index = struct_type.ref_index();
  HeapType immutable_array_heap = builder.AddArray(kWasmI32, false);
  ModuleTypeIndex immutable_array_type_index = immutable_array_heap.ref_index();

  ValueType array_type = ValueType::Ref(array_heaptype);
  ValueType immutable_array_type = ValueType::Ref(immutable_array_heap);
  ValueType reps_c_r[] = {kWasmFuncRef, array_type};
  ValueType reps_f_r[] = {kWasmF32, array_type};
  ValueType reps_i_r[] = {kWasmI32, array_type};
  ValueType reps_i_a[] = {kWasmI32, kWasmArrayRef};
  ValueType reps_i_s[] = {kWasmI32, ValueType::Ref(struct_type)};
  const FunctionSig sig_c_r(1, 1, reps_c_r);
  const FunctionSig sig_v_r(0, 1, &array_type);
  const FunctionSig sig_v_r2(0, 1, &immutable_array_type);
  const FunctionSig sig_r_v(1, 0, &array_type);
  const FunctionSig sig_f_r(1, 1, reps_f_r);
  const FunctionSig sig_v_cr(0, 2, reps_c_r);
  const FunctionSig sig_i_r(1, 1, reps_i_r);
  const FunctionSig sig_i_a(1, 1, reps_i_a);
  const FunctionSig sig_i_s(1, 1, reps_i_s);

  /** array.new **/
  ExpectValidates(&sig_r_v,
                  {WASM_ARRAY_NEW(array_type_index, WASM_REF_NULL(kFuncRefCode),
                                  WASM_I32V(10))});
  // Too few arguments.
  ExpectFailure(
      &sig_r_v,
      {WASM_I32V(10), WASM_GC_OP(kExprArrayNew), ToByte(array_type_index)},
      kAppendEnd,
      "not enough arguments on the stack for array.new "
      "(need 2, got 1)");
  // Mistyped initializer.
  ExpectFailure(&sig_r_v,
                {WASM_ARRAY_NEW(array_type_index, WASM_REF_NULL(kExternRefCode),
                                WASM_I32V(10))},
                kAppendEnd,
                "array.new[0] expected type funcref, found ref.null "
                "of type externref");
  // Mistyped length.
  ExpectFailure(&sig_r_v,
                {WASM_ARRAY_NEW(array_type_index, WASM_REF_NULL(kFuncRefCode),
                                WASM_I64V(5))},
                kAppendEnd,
                "array.new[1] expected type i32, found i64.const of type i64");
  // Wrong type index.
  ExpectFailure(TestSignatures::v_v(),
                {WASM_ARRAY_NEW(struct_type_index, WASM_REF_NULL(kFuncRefCode),
                                WASM_I32V(10)),
                 kExprDrop},
                kAppendEnd, "invalid array index: 1");

  /** array.get **/
  ExpectValidates(&sig_c_r, {WASM_ARRAY_GET(array_type_index, WASM_LOCAL_GET(0),
                                            WASM_I32V(5))});
  // With non-nullable array type.
  ExpectValidates(
      &sig_c_r,
      {WASM_ARRAY_GET(array_type_index, WASM_REF_AS_NON_NULL(WASM_LOCAL_GET(0)),
                      WASM_I32V(5))});
  // Wrongly typed index.
  ExpectFailure(
      &sig_v_r,
      {WASM_ARRAY_GET(array_type_index, WASM_LOCAL_GET(0), WASM_I64V(5)),
       kExprDrop},
      kAppendEnd,
      "array.get[1] expected type i32, found i64.const of type i64");
  // Mistyped expected type.
  ExpectFailure(
      &sig_f_r,
      {WASM_ARRAY_GET(array_type_index, WASM_LOCAL_GET(0), WASM_I32V(5))},
      kAppendEnd, "type error in fallthru[0] (expected f32, got funcref)");

  // array.get_s/u fail.
  ExpectFailure(
      &sig_c_r,
      {WASM_ARRAY_GET_S(array_type_index, WASM_LOCAL_GET(0), WASM_I32V(5))},
      kAppendEnd,
      "array.get_s: Array type 0 has type funcref. Use array.get instead.");
  ExpectFailure(
      &sig_c_r,
      {WASM_ARRAY_GET_U(array_type_index, WASM_LOCAL_GET(0), WASM_I32V(5))},
      kAppendEnd,
      "array.get_u: Array type 0 has type funcref. Use array.get instead.");

  /** array.set **/
  ExpectValidates(&sig_v_r,
                  {WASM_ARRAY_SET(array_type_index, WASM_LOCAL_GET(0),
                                  WASM_I32V(42), WASM_REF_NULL(kFuncRefCode))});
  // With non-nullable array type.
  ExpectValidates(
      &sig_v_cr,
      {WASM_ARRAY_SET(array_type_index, WASM_LOCAL_GET(1), WASM_I32V(42),
                      WASM_REF_AS_NON_NULL(WASM_LOCAL_GET(0)))});
  // Non-array type index.
  ExpectFailure(&sig_v_cr,
                {WASM_ARRAY_SET(struct_type_index, WASM_LOCAL_GET(1),
                                WASM_I32V(42), WASM_LOCAL_GET(0))},
                kAppendEnd, "invalid array index: 1");
  // Wrongly typed index.
  ExpectFailure(&sig_v_cr,
                {WASM_ARRAY_SET(array_type_index, WASM_LOCAL_GET(1),
                                WASM_I64V(42), WASM_LOCAL_GET(0))},
                kAppendEnd,
                "array.set[1] expected type i32, found i64.const of type i64");
  // Wrongly typed value.
  ExpectFailure(
      &sig_v_cr,
      {WASM_ARRAY_SET(array_type_index, WASM_LOCAL_GET(1), WASM_I32V(42),
                      WASM_I64V(0))},
      kAppendEnd,
      "array.set[2] expected type funcref, found i64.const of type i64");

  /** array.len **/
  // Works both with conrete array types and arrayref.
  ExpectValidates(&sig_i_r, {WASM_ARRAY_LEN(WASM_LOCAL_GET(0))});
  ExpectValidates(&sig_i_a, {WASM_ARRAY_LEN(WASM_LOCAL_GET(0))});
  // Wrong return type.
  ExpectFailure(&sig_f_r, {WASM_ARRAY_LEN(WASM_LOCAL_GET(0))}, kAppendEnd,
                "type error in fallthru[0] (expected f32, got i32)");
  // Non-array argument.
  ExpectFailure(
      &sig_i_s, {WASM_ARRAY_LEN(WASM_LOCAL_GET(0))}, kAppendEnd,
      "array.len[0] expected type arrayref, found local.get of type (ref 1)");

  // Immutable array.
  // Allocating and reading is OK:
  ExpectValidates(
      TestSignatures::i_v(),
      {WASM_ARRAY_GET(
          immutable_array_type_index,
          WASM_ARRAY_NEW_FIXED(immutable_array_type_index, 1, WASM_I32V(42)),
          WASM_I32V(0))});
  // Writing fails:
  ExpectFailure(&sig_v_r2,
                {WASM_ARRAY_SET(immutable_array_type_index, WASM_LOCAL_GET(0),
                                WASM_I32V(0), WASM_I32V(42))},
                kAppendEnd, "array.set: Array type 2 is immutable");
}

TEST_F(FunctionBodyDecoderTest, PackedFields) {
  ModuleTypeIndex array_type_index =
      builder.AddArray(kWasmI8, true).ref_index();
  ModuleTypeIndex struct_type_index =
      builder.AddStruct({F(kWasmI16, true)}).ref_index();
  uint8_t field_index = 0;

  // *.new with packed fields works.
  ExpectValidates(TestSignatures::v_v(),
                  {WASM_ARRAY_NEW(array_type_index, WASM_I32V(0), WASM_I32V(5)),
                   kExprDrop});
  ExpectValidates(
      TestSignatures::v_v(),
      {WASM_STRUCT_NEW(struct_type_index, WASM_I32V(42)), kExprDrop});
  // It can't unpack types other than i32.
  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_ARRAY_NEW(array_type_index, WASM_I64V(0), WASM_I32V(5)), kExprDrop},
      kAppendEnd,
      "array.new[0] expected type i32, found i64.const of type i64");
  ExpectFailure(TestSignatures::v_v(),
                {WASM_STRUCT_NEW(struct_type_index, WASM_I64V(42)), kExprDrop},
                kAppendEnd,
                "struct.new[0] expected type i32, found i64.const of type i64");

  // *.set with packed fields works.
  ExpectValidates(
      TestSignatures::v_v(),
      {WASM_ARRAY_SET(array_type_index, WASM_REF_NULL(array_type_index),
                      WASM_I32V(0), WASM_I32V(5))});
  ExpectValidates(
      TestSignatures::v_v(),
      {WASM_STRUCT_SET(struct_type_index, field_index,
                       WASM_REF_NULL(struct_type_index), WASM_I32V(42))});
  // It can't unpack into types other than i32.
  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_ARRAY_SET(array_type_index, WASM_REF_NULL(array_type_index),
                      WASM_I32V(0), WASM_I64V(5))},
      kAppendEnd,
      "array.set[2] expected type i32, found i64.const of type i64");
  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_STRUCT_NEW(struct_type_index, field_index,
                       WASM_REF_NULL(struct_type_index), WASM_I64V(42))},
      kAppendEnd,
      "struct.new[0] expected type i32, found i64.const of type i64");

  // *.get_s/u works.
  ExpectValidates(
      TestSignatures::i_v(),
      {WASM_ARRAY_GET_S(array_type_index, WASM_REF_NULL(array_type_index),
                        WASM_I32V(0))});
  ExpectValidates(
      TestSignatures::i_v(),
      {WASM_ARRAY_GET_U(array_type_index, WASM_REF_NULL(array_type_index),
                        WASM_I32V(0))});
  ExpectValidates(TestSignatures::i_v(),
                  {WASM_STRUCT_GET_S(struct_type_index, field_index,
                                     WASM_REF_NULL(struct_type_index))});
  ExpectValidates(TestSignatures::i_v(),
                  {WASM_STRUCT_GET_U(struct_type_index, field_index,
                                     WASM_REF_NULL(struct_type_index))});

  // *.get fails.
  ExpectFailure(TestSignatures::i_v(),
                {WASM_ARRAY_GET(array_type_index,
                                WASM_REF_NULL(array_type_index), WASM_I32V(0))},
                kAppendEnd,
                "array.get: Array type 0 has type i8. Use array.get_s or "
                "array.get_u instead.");
  ExpectFailure(TestSignatures::i_v(),
                {WASM_STRUCT_GET(struct_type_index, field_index,
                                 WASM_REF_NULL(struct_type_index))},
                kAppendEnd,
                "struct.get: Field 0 of type 1 has type i16. Use struct.get_s "
                "or struct.get_u instead.");
}

TEST_F(FunctionBodyDecoderTest, PackedTypesAsLocals) {
  AddLocals(kWasmI8, 1);
  ExpectFailure(TestSignatures::v_v(), {}, kAppendEnd, "invalid value type");
}

TEST_F(FunctionBodyDecoderTest, RefTestCast) {
  WASM_FEATURE_SCOPE(wasmfx);

  HeapType array_heap = HeapType(builder.AddArray(kWasmI8, true));
  HeapType super_struct_heap = HeapType(builder.AddStruct({F(kWasmI16, true)}));

  HeapType sub_struct_heap =
      HeapType(builder.AddStruct({F(kWasmI16, true), F(kWasmI32, false)}));

  HeapType func_heap_1 =
      FuncHeapType(builder.AddSignature(TestSignatures::i_i()));
  HeapType func_heap_2 =
      FuncHeapType(builder.AddSignature(TestSignatures::i_v()));

  ModuleTypeIndex cont_index_1 = builder.AddCont(TestSignatures::i_i());
  ModuleTypeIndex cont_index_2 = builder.AddCont(TestSignatures::i_v());

  HeapType cont_type_1 = ContHeapType(cont_index_1);
  HeapType cont_type_2 = ContHeapType(cont_index_2);

  std::tuple<HeapType, HeapType, bool> tests[] = {
      std::make_tuple(kWasmArrayRef, array_heap, true),
      std::make_tuple(kWasmStructRef, super_struct_heap, true),
      std::make_tuple(kWasmFuncRef, func_heap_1, true),
      std::make_tuple(func_heap_1, func_heap_1, true),
      std::make_tuple(func_heap_1, func_heap_2, true),
      std::make_tuple(super_struct_heap, sub_struct_heap, true),
      std::make_tuple(array_heap, sub_struct_heap, true),
      std::make_tuple(super_struct_heap, func_heap_1, false),
      std::make_tuple(kWasmEqRef, super_struct_heap, true),
      std::make_tuple(kWasmExternRef, func_heap_1, false),
      std::make_tuple(kWasmAnyRef, array_heap, true),
      std::make_tuple(kWasmI31Ref, array_heap, true),
      std::make_tuple(kWasmNullRef, array_heap, true),
      std::make_tuple(kWasmNullRef, func_heap_1, false),
      std::make_tuple(kWasmExnRef, kWasmExternRef, false),
      std::make_tuple(kWasmExnRef, kWasmAnyRef, false),
  };

  for (auto [from_heap, to_heap, should_pass] : tests) {
    SCOPED_TRACE("from_heap = " + from_heap.name() +
                 ", to_heap = " + to_heap.name());

    ValueType test_reps[] = {kWasmI32, ValueType::RefNull(from_heap)};
    FunctionSig test_sig(1, 1, test_reps);

    ValueType cast_reps[] = {ValueType::RefNull(to_heap),
                             ValueType::RefNull(from_heap)};
    FunctionSig cast_sig(1, 1, cast_reps);

    if (should_pass) {
      ExpectValidates(&test_sig, {WASM_REF_TEST(WASM_LOCAL_GET(0),
                                                WASM_HEAP_TYPE(to_heap))});
      ExpectValidates(&cast_sig, {WASM_REF_CAST(WASM_LOCAL_GET(0),
                                                WASM_HEAP_TYPE(to_heap))});
      ExpectValidates(&test_sig, {WASM_REF_TEST_NULL(WASM_LOCAL_GET(0),
                                                     WASM_HEAP_TYPE(to_heap))});
      ExpectValidates(&cast_sig, {WASM_REF_CAST_NULL(WASM_LOCAL_GET(0),
                                                     WASM_HEAP_TYPE(to_heap))});
    } else {
      std::string error_message =
          "local.get of type " + cast_reps[1].name() +
          " has to be in the same reference type hierarchy as " +
          ValueType::Ref(to_heap).name();
      ExpectFailure(&test_sig,
                    {WASM_REF_TEST(WASM_LOCAL_GET(0), WASM_HEAP_TYPE(to_heap))},
                    kAppendEnd,
                    ("Invalid types for ref.test: " + error_message).c_str());
      ExpectFailure(&cast_sig,
                    {WASM_REF_CAST(WASM_LOCAL_GET(0), WASM_HEAP_TYPE(to_heap))},
                    kAppendEnd,
                    ("Invalid types for ref.cast: " + error_message).c_str());
      ExpectFailure(
          &test_sig,
          {WASM_REF_TEST_NULL(WASM_LOCAL_GET(0), WASM_HEAP_TYPE(to_heap))},
          kAppendEnd,
          ("Invalid types for ref.test null: " + error_message).c_str());
      ExpectFailure(
          &cast_sig,
          {WASM_REF_CAST_NULL(WASM_LOCAL_GET(0), WASM_HEAP_TYPE(to_heap))},
          kAppendEnd,
          ("Invalid types for ref.cast null: " + error_message).c_str());
    }
  }

  // Trivial type error.
  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_REF_TEST(WASM_I32V(1), array_heap.ref_index()), kExprDrop},
      kAppendEnd,
      "Invalid types for ref.test: i32.const of type i32 has to be "
      "in the same reference type hierarchy as (ref 0)");
  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_REF_CAST(WASM_I32V(1), array_heap.ref_index()), kExprDrop},
      kAppendEnd,
      "Invalid types for ref.cast: i32.const of type i32 has to be "
      "in the same reference type hierarchy as (ref 0)");

  // No casting of cont types
  std::tuple<HeapType, HeapType> cont_tests[] = {
      std::make_tuple(cont_type_1, kWasmContRef),
      std::make_tuple(kWasmContRef, cont_type_1),
      std::make_tuple(cont_type_1, cont_type_1),
      std::make_tuple(cont_type_1, cont_type_2),
      std::make_tuple(cont_type_2, cont_type_1),
      std::make_tuple(kWasmNullContRef, kWasmContRef),
  };

  for (auto [from_heap, to_heap] : cont_tests) {
    SCOPED_TRACE("from_heap = " + from_heap.name() +
                 ", to_heap = " + to_heap.name());

    ValueType test_reps[] = {kWasmI32, ValueType::RefNull(from_heap)};
    FunctionSig test_sig(1, 1, test_reps);

    ValueType cast_reps[] = {ValueType::RefNull(to_heap),
                             ValueType::RefNull(from_heap)};
    FunctionSig cast_sig(1, 1, cast_reps);

    std::string error_message = "may not cast";
    ExpectFailure(
        &test_sig, {WASM_REF_TEST(WASM_LOCAL_GET(0), WASM_HEAP_TYPE(to_heap))},
        kAppendEnd, ("Invalid type for ref.test: " + error_message).c_str());
    ExpectFailure(
        &cast_sig, {WASM_REF_CAST(WASM_LOCAL_GET(0), WASM_HEAP_TYPE(to_heap))},
        kAppendEnd, ("Invalid type for ref.cast: " + error_message).c_str());
    ExpectFailure(
        &test_sig,
        {WASM_REF_TEST_NULL(WASM_LOCAL_GET(0), WASM_HEAP_TYPE(to_heap))},
        kAppendEnd,
        ("Invalid type for ref.test null: " + error_message).c_str());
    ExpectFailure(
        &cast_sig,
        {WASM_REF_CAST_NULL(WASM_LOCAL_GET(0), WASM_HEAP_TYPE(to_heap))},
        kAppendEnd,
        ("Invalid type for ref.cast null: " + error_message).c_str());
  }
}

TEST_F(FunctionBodyDecoderTest, BrOnCastOrCastFail) {
  WASM_FEATURE_SCOPE(wasmfx);

  HeapType super_struct_type = builder.AddStruct({F(kWasmI16, true)});
  ModuleTypeIndex super_struct = super_struct_type.ref_index();
  HeapType sub_struct_type =
      builder.AddStruct({F(kWasmI16, true), F(kWasmI32, false)}, super_struct);
  ModuleTypeIndex sub_struct = sub_struct_type.ref_index();

  ValueType supertype = ValueType::RefNull(super_struct_type);
  ValueType subtype = ValueType::RefNull(sub_struct_type);

  ModuleTypeIndex cont_index_1 = builder.AddCont(TestSignatures::i_i());
  ModuleTypeIndex cont_index_2 = builder.AddCont(TestSignatures::i_v());

  ValueType cont_type_1 = ValueType::RefNull(ContHeapType(cont_index_1));
  ValueType cont_type_2 = ValueType::RefNull(ContHeapType(cont_index_2));

  ExpectValidates(
      FunctionSig::Build(this->zone(), {kWasmI32, subtype}, {supertype}),
      {WASM_I32V(42), WASM_LOCAL_GET(0),
       WASM_BR_ON_CAST(0, super_struct, sub_struct), WASM_GC_OP(kExprRefCast),
       ToByte(sub_struct)});
  ExpectValidates(
      FunctionSig::Build(this->zone(), {kWasmI32, subtype}, {supertype}),
      {WASM_I32V(42), WASM_LOCAL_GET(0),
       WASM_BR_ON_CAST(0, super_struct, sub_struct), WASM_GC_OP(kExprRefCast),
       ToByte(sub_struct)});
  ExpectValidates(
      FunctionSig::Build(this->zone(), {kWasmI32, supertype}, {supertype}),
      {WASM_I32V(42), WASM_LOCAL_GET(0),
       WASM_BR_ON_CAST_FAIL(0, super_struct, sub_struct)});
  ExpectValidates(
      FunctionSig::Build(this->zone(), {kWasmI32, supertype}, {supertype}),
      {WASM_I32V(42), WASM_LOCAL_GET(0),
       WASM_BR_ON_CAST_FAIL_NULL(0, super_struct, sub_struct)});

  // Wrong branch type.
  ExpectFailure(
      FunctionSig::Build(this->zone(), {}, {supertype}),
      {WASM_LOCAL_GET(0), WASM_BR_ON_CAST(0, super_struct, sub_struct),
       WASM_UNREACHABLE},
      kAppendEnd, "br_on_cast must target a branch of arity at least 1");
  ExpectFailure(
      FunctionSig::Build(this->zone(), {subtype}, {supertype}),
      {WASM_I32V(42), WASM_LOCAL_GET(0),
       WASM_BR_ON_CAST_FAIL(0, super_struct, sub_struct)},
      kAppendEnd,
      "type error in branch[0] (expected (ref null 1), got (ref null 0))");
  ExpectFailure(FunctionSig::Build(this->zone(), {subtype}, {supertype}),
                {WASM_I32V(42), WASM_LOCAL_GET(0),
                 WASM_BR_ON_CAST_FAIL_NULL(0, super_struct, sub_struct)},
                kAppendEnd,
                "type error in branch[0] (expected (ref null 1), got (ref 0))");

  // Wrong fallthrough type.
  ExpectFailure(
      FunctionSig::Build(this->zone(), {subtype}, {supertype}),
      {WASM_LOCAL_GET(0), WASM_BR_ON_CAST(0, super_struct, sub_struct)},
      kAppendEnd,
      "type error in fallthru[0] (expected (ref null 1), got (ref null 0))");
  ExpectFailure(
      FunctionSig::Build(this->zone(), {subtype}, {subtype}),
      {WASM_BLOCK_R(supertype, WASM_LOCAL_GET(0),
                    WASM_BR_ON_CAST_FAIL_NULL(0, super_struct, super_struct),
                    WASM_RETURN0)},
      kAppendEnd,
      "type error in return[0] (expected (ref null 1), got (ref null 0))");
  ExpectFailure(
      FunctionSig::Build(this->zone(), {subtype}, {subtype.AsNonNull()}),
      {WASM_BLOCK_R(supertype, WASM_LOCAL_GET(0),
                    WASM_BR_ON_CAST_FAIL(0, super_struct, super_struct),
                    WASM_RETURN0)},
      kAppendEnd,
      "type error in return[0] (expected (ref null 1), got (ref 0))");
  ExpectFailure(
      FunctionSig::Build(this->zone(), {supertype}, {supertype}),
      {WASM_BLOCK_I(WASM_LOCAL_GET(0),
                    WASM_BR_ON_CAST_FAIL(0, super_struct, sub_struct))},
      kAppendEnd, "type error in branch[0] (expected i32, got (ref null 0))");
  ExpectFailure(
      FunctionSig::Build(this->zone(), {supertype}, {supertype}),
      {WASM_BLOCK_I(WASM_LOCAL_GET(0),
                    WASM_BR_ON_CAST_FAIL_NULL(0, super_struct, sub_struct))},
      kAppendEnd, "type error in branch[0] (expected i32, got (ref 0))");

  // Wrong argument type.
  ExpectFailure(
      FunctionSig::Build(this->zone(), {subtype}, {kWasmExternRef}),
      {WASM_LOCAL_GET(0), WASM_BR_ON_CAST(0, super_struct, sub_struct),
       WASM_GC_OP(kExprRefCast), ToByte(sub_struct)},
      kAppendEnd,
      "br_on_cast[0] expected type (ref null 0), found local.get of type "
      "externref");
  ExpectFailure(
      FunctionSig::Build(this->zone(), {subtype}, {kWasmExternRef}),
      {WASM_LOCAL_GET(0), WASM_BR_ON_CAST_NULL(0, super_struct, sub_struct),
       WASM_GC_OP(kExprRefCast), ToByte(sub_struct)},
      kAppendEnd,
      "br_on_cast[0] expected type (ref null 0), found local.get of type "
      "externref");
  ExpectFailure(
      FunctionSig::Build(this->zone(), {supertype}, {kWasmExternRef}),
      {WASM_LOCAL_GET(0), WASM_BR_ON_CAST_FAIL(0, super_struct, sub_struct)},
      kAppendEnd,
      "br_on_cast_fail[0] expected type (ref null 0), found local.get of type "
      "externref");
  ExpectFailure(
      FunctionSig::Build(this->zone(), {supertype}, {kWasmExternRef}),
      {WASM_LOCAL_GET(0),
       WASM_BR_ON_CAST_FAIL_NULL(0, super_struct, sub_struct)},
      kAppendEnd,
      "br_on_cast_fail[0] expected type (ref null 0), found local.get of "
      "type externref");

  // Wrong immediate type.
  ExpectFailure(
      FunctionSig::Build(this->zone(), {subtype}, {kWasmExternRef}),
      {WASM_LOCAL_GET(0), WASM_BR_ON_CAST(0, kExternRefCode, sub_struct),
       WASM_GC_OP(kExprRefCast), ToByte(sub_struct)},
      kAppendEnd,
      "invalid types for br_on_cast: (ref 1) is not a subtype of externref");
  ExpectFailure(
      FunctionSig::Build(this->zone(), {subtype}, {kWasmExternRef}),
      {WASM_LOCAL_GET(0), WASM_BR_ON_CAST_NULL(0, kExternRefCode, sub_struct),
       WASM_GC_OP(kExprRefCast), ToByte(sub_struct)},
      kAppendEnd,
      "invalid types for br_on_cast: (ref null 1) is not a subtype of "
      "externref");
  ExpectFailure(
      FunctionSig::Build(this->zone(), {supertype}, {kWasmExternRef}),
      {WASM_LOCAL_GET(0), WASM_BR_ON_CAST_FAIL(0, kExternRefCode, sub_struct)},
      kAppendEnd,
      "invalid types for br_on_cast_fail: (ref 1) is not a subtype of "
      "externref");
  ExpectFailure(
      FunctionSig::Build(this->zone(), {supertype}, {kWasmExternRef}),
      {WASM_LOCAL_GET(0),
       WASM_BR_ON_CAST_FAIL_NULL(0, kExternRefCode, sub_struct)},
      kAppendEnd,
      "invalid types for br_on_cast_fail: (ref null 1) is not a subtype "
      "of externref");
  // Not permitted to cast continuation types
  ExpectFailure(FunctionSig::Build(this->zone(), {}, {cont_type_1}),
                {WASM_LOCAL_GET(0),
                 WASM_BR_ON_CAST_FAIL_NULL(0, cont_index_1, cont_index_1)},
                kAppendEnd, "continuation type");
  ExpectFailure(
      FunctionSig::Build(this->zone(), {cont_type_2}, {kWasmNullContRef}),
      {WASM_LOCAL_GET(0),
       WASM_BR_ON_CAST_FAIL_NULL(0, cont_index_2, cont_index_2)},
      kAppendEnd, "continuation type");
}

TEST_F(FunctionBodyDecoderTest, BrOnAbstractType) {
  WASM_FEATURE_SCOPE(wasmfx);

  ValueType kNonNullableFunc = kWasmFuncRef.AsNonNull();

  ExpectValidates(
      FunctionSig::Build(this->zone(), {kWasmStructRef}, {kWasmAnyRef}),
      {WASM_LOCAL_GET(0), WASM_BR_ON_CAST(0, kAnyRefCode, kStructRefCode),
       WASM_GC_OP(kExprRefCast), kStructRefCode});
  ExpectValidates(
      FunctionSig::Build(this->zone(), {kWasmAnyRef}, {kWasmAnyRef}),
      {WASM_LOCAL_GET(0),
       WASM_BR_ON_CAST_FAIL(0, kAnyRefCode, kStructRefCode)});
  ExpectValidates(
      FunctionSig::Build(this->zone(), {kWasmI31Ref}, {kWasmAnyRef}),
      {WASM_LOCAL_GET(0), WASM_BR_ON_CAST(0, kAnyRefCode, kI31RefCode),
       WASM_GC_OP(kExprRefCast), kI31RefCode});
  ExpectValidates(
      FunctionSig::Build(this->zone(), {kWasmAnyRef}, {kWasmAnyRef}),
      {WASM_LOCAL_GET(0), WASM_BR_ON_CAST_FAIL(0, kAnyRefCode, kI31RefCode)});

  // Wrong branch type.
  ExpectFailure(
      FunctionSig::Build(this->zone(), {}, {kWasmAnyRef}),
      {WASM_LOCAL_GET(0), WASM_BR_ON_CAST(0, kAnyRefCode, kStructRefCode),
       WASM_UNREACHABLE},
      kAppendEnd, "br_on_cast must target a branch of arity at least 1");
  ExpectFailure(
      FunctionSig::Build(this->zone(), {kNonNullableFunc}, {kWasmAnyRef}),
      {WASM_LOCAL_GET(0), WASM_BR_ON_CAST_FAIL(0, kAnyRefCode, kStructRefCode)},
      kAppendEnd, "type error in branch[0] (expected (ref func), got anyref)");

  // Wrong fallthrough type.
  ExpectFailure(
      FunctionSig::Build(this->zone(), {kWasmStructRef}, {kWasmAnyRef}),
      {WASM_LOCAL_GET(0), WASM_BR_ON_CAST(0, kAnyRefCode, kStructRefCode)},
      kAppendEnd, "type error in fallthru[0] (expected structref, got anyref)");
  ExpectFailure(
      FunctionSig::Build(this->zone(), {kWasmAnyRef}, {kWasmAnyRef}),
      {WASM_BLOCK_I(WASM_LOCAL_GET(0),
                    WASM_BR_ON_CAST_FAIL(0, kAnyRefCode, kStructRefCode))},
      kAppendEnd, "type error in branch[0] (expected i32, got anyref)");

  // Argument type error.
  ExpectFailure(
      FunctionSig::Build(this->zone(), {kWasmI31Ref}, {kWasmI32}),
      {WASM_LOCAL_GET(0), WASM_BR_ON_CAST(0, kAnyRefCode, kI31RefCode),
       WASM_GC_OP(kExprRefCast), kI31RefCode},
      kAppendEnd,
      "br_on_cast[0] expected type anyref, found local.get of type i32");

  // May not cast to an abstract continuation type
  ExpectFailure(
      FunctionSig::Build(this->zone(), {}, {kWasmContRef}),
      {WASM_LOCAL_GET(0), WASM_BR_ON_CAST(0, kContRefCode, kContRefCode)},
      kAppendEnd,
      "Invalid type for br_on_cast: may not cast contref continuation type");
}

TEST_F(FunctionBodyDecoderTest, BrWithBottom) {
  // Merging an unsatisfiable non-nullable (ref none) into a target that
  // expects a non-null struct is OK.
  ExpectValidates(
      FunctionSig::Build(this->zone(), {ValueType::Ref(kWasmStructRef)},
                         {ValueType::Ref(kWasmStructRef)}),
      {WASM_BR_ON_NON_NULL(0, WASM_REF_NULL(ValueTypeCode::kNoneCode)),
       WASM_LOCAL_GET(0)});
  // Merging the same value into a target that expects a value outside
  // the "anyref" hierarchy is invalid...
  ExpectFailure(
      FunctionSig::Build(this->zone(), {kWasmFuncRef}, {kWasmFuncRef}),
      {WASM_BR_ON_NON_NULL(0, WASM_REF_NULL(ValueTypeCode::kNoneCode)),
       WASM_LOCAL_GET(0)},
      kAppendEnd, "type error in branch[0] (expected funcref, got (ref none))");
  // ...because it would have to be a (ref nofunc) in that case.
  ExpectValidates(
      FunctionSig::Build(this->zone(), {kWasmFuncRef}, {kWasmFuncRef}),
      {WASM_BR_ON_NON_NULL(0, WASM_REF_NULL(ValueTypeCode::kNoFuncCode)),
       WASM_LOCAL_GET(0)});
  // (ref nofunc) in turn doesn't match anyref.
  ExpectFailure(
      FunctionSig::Build(this->zone(), {kWasmAnyRef}, {kWasmAnyRef}),
      {WASM_BR_ON_NON_NULL(0, WASM_REF_NULL(ValueTypeCode::kNoFuncCode)),
       WASM_LOCAL_GET(0)},
      kAppendEnd,
      "type error in branch[0] (expected anyref, got (ref nofunc))");
}

TEST_F(FunctionBodyDecoderTest, LocalTeeTyping) {
  HeapType array_type = builder.AddArray(kWasmI8, true);

  ValueType types[] = {ValueType::Ref(array_type)};
  FunctionSig sig(1, 0, types);

  AddLocals(ValueType::RefNull(array_type), 1);

  ExpectFailure(&sig,
                {WASM_LOCAL_TEE(0, WASM_ARRAY_NEW_DEFAULT(
                                       array_type.ref_index(), WASM_I32V(5)))},
                kAppendEnd, "expected (ref 0), got (ref null 0)");
}

TEST_F(FunctionBodyDecoderTest, MergeNullableTypes) {
  HeapType struct_heap = builder.AddStruct({F(kWasmI32, true)});
  ModuleTypeIndex struct_type_index = struct_heap.ref_index();
  ValueType struct_type = refNull(struct_heap);
  FunctionSig loop_sig(0, 1, &struct_type);
  ModuleTypeIndex loop_sig_index = builder.AddSignature(&loop_sig);
  // Verifies that when a loop consuming a nullable type is entered with a
  // statically known non-null value on the stack, its {start_merge_} can
  // consume null values later.
  // Regression test for crbug.com/1234453.
  ExpectValidates(TestSignatures::v_v(),
                  {WASM_GC_OP(kExprStructNewDefault), ToByte(struct_type_index),
                   WASM_LOOP_X(loop_sig_index, kExprDrop, kExprRefNull,
                               ToByte(struct_type_index), kExprBr, 0)});
}

// This tests that num_locals_ in decoder remains consistent, even if we fail
// mid-DecodeLocals().
TEST_F(FunctionBodyDecoderTest, Regress_1154439) {
  AddLocals(kWasmI32, 1);
  AddLocals(kWasmI64, 1000000);
  ExpectFailure(TestSignatures::v_v(), {}, kAppendEnd, "local count too large");
}

TEST_F(FunctionBodyDecoderTest, DropOnEmptyStack) {
  // Valid code:
  ExpectValidates(TestSignatures::v_v(), {kExprI32Const, 1, kExprDrop},
                  kAppendEnd);
  // Invalid code (dropping from empty stack):
  ExpectFailure(TestSignatures::v_v(), {kExprDrop}, kAppendEnd,
                "not enough arguments on the stack for drop");
  // Valid code (dropping from empty stack in unreachable code):
  ExpectValidates(TestSignatures::v_v(), {kExprUnreachable, kExprDrop},
                  kAppendEnd);
}

TEST_F(FunctionBodyDecoderTest, AnyConvertExtern) {
  ExpectValidates(FunctionSig::Build(zone(), {kWasmAnyRef}, {}),
                  {WASM_GC_ANY_CONVERT_EXTERN(WASM_REF_NULL(kNoExternCode))});
  ExpectValidates(FunctionSig::Build(zone(), {kWasmAnyRef}, {kWasmExternRef}),
                  {WASM_GC_ANY_CONVERT_EXTERN(WASM_LOCAL_GET(0))});
  ExpectValidates(
      FunctionSig::Build(zone(), {kWasmAnyRef}, {kWasmExternRef.AsNonNull()}),
      {WASM_GC_ANY_CONVERT_EXTERN(WASM_LOCAL_GET(0))});
  ExpectFailure(FunctionSig::Build(zone(), {kWasmAnyRef}, {}),
                {WASM_GC_ANY_CONVERT_EXTERN(kExprNop)}, kAppendEnd,
                "not enough arguments on the stack for any.convert_extern "
                "(need 1, got 0)");
  ExpectFailure(
      FunctionSig::Build(zone(), {kWasmAnyRef.AsNonNull()}, {kWasmExternRef}),
      {WASM_GC_ANY_CONVERT_EXTERN(WASM_LOCAL_GET(0))}, kAppendEnd,
      "type error in fallthru[0] (expected (ref any), got anyref)");
  ExpectFailure(FunctionSig::Build(zone(), {kWasmAnyRef}, {kWasmAnyRef}),
                {WASM_GC_ANY_CONVERT_EXTERN(WASM_LOCAL_GET(0))}, kAppendEnd,
                "any.convert_extern[0] expected type externref, found "
                "local.get of type anyref");
}

TEST_F(FunctionBodyDecoderTest, ExternConvertAny) {
  ExpectValidates(FunctionSig::Build(zone(), {kWasmExternRef}, {}),
                  {WASM_GC_EXTERN_CONVERT_ANY(WASM_REF_NULL(kNoneCode))});
  ExpectValidates(FunctionSig::Build(zone(), {kWasmExternRef}, {kWasmAnyRef}),
                  {WASM_GC_EXTERN_CONVERT_ANY(WASM_LOCAL_GET(0))});
  ExpectValidates(
      FunctionSig::Build(zone(), {kWasmExternRef}, {kWasmAnyRef.AsNonNull()}),
      {WASM_GC_EXTERN_CONVERT_ANY(WASM_LOCAL_GET(0))});
  ExpectFailure(FunctionSig::Build(zone(), {kWasmExternRef}, {}),
                {WASM_GC_EXTERN_CONVERT_ANY(kExprNop)}, kAppendEnd,
                "not enough arguments on the stack for extern.convert_any "
                "(need 1, got 0)");
  ExpectFailure(
      FunctionSig::Build(zone(), {kWasmExternRef.AsNonNull()}, {kWasmAnyRef}),
      {WASM_GC_EXTERN_CONVERT_ANY(WASM_LOCAL_GET(0))}, kAppendEnd,
      "type error in fallthru[0] (expected (ref extern), got externref)");
  ExpectFailure(FunctionSig::Build(zone(), {kWasmExternRef}, {kWasmExternRef}),
                {WASM_GC_EXTERN_CONVERT_ANY(WASM_LOCAL_GET(0))}, kAppendEnd,
                "extern.convert_any[0] expected type anyref, found "
                "local.get of type externref");
}

TEST_F(FunctionBodyDecoderTest, AtomicMemoryOrderValid) {
  WASM_FEATURE_SCOPE(shared);
  WASM_FEATURE_SCOPE(acquire_release);
  builder.AddMemory();

  for (uint8_t order :
       {static_cast<uint8_t>(AtomicMemoryOrder::kSeqCst),
        static_cast<uint8_t>(AtomicMemoryOrder::kAcqRel)}) {
    const uint8_t kAlignment = 2;
    const uint8_t kOffset = 0;
    const uint8_t kMemAccess = kAlignment | 0x10;
    const uint8_t code[] = {
      WASM_LOCAL_GET(0),
      kAtomicPrefix, U32V_1(kExprI32AtomicLoad), kMemAccess, order, kOffset,
      kExprDrop,
      WASM_LOCAL_GET(0),
      WASM_I32V_1(42),
      kAtomicPrefix, U32V_1(kExprI32AtomicStore), kMemAccess, order, kOffset,
    };
    ExpectValidates(TestSignatures::v_i(), code);
  }
}

TEST_F(FunctionBodyDecoderTest, AtomicMemoryOrderSeqCstImplicit) {
  WASM_FEATURE_SCOPE(shared);
  WASM_FEATURE_SCOPE(acquire_release);
  builder.AddMemory();

  const uint8_t kAlignment = 2;
  const uint8_t kOffset = 0;
  const uint8_t code[] = {
    WASM_LOCAL_GET(0),
    kAtomicPrefix, U32V_1(kExprI32AtomicLoad), kAlignment, kOffset, kExprDrop,
    WASM_LOCAL_GET(0),
    WASM_I32V_1(42),
    kAtomicPrefix, U32V_1(kExprI32AtomicStore), kAlignment, kOffset,
  };
  ExpectValidates(TestSignatures::v_i(), code);
}

TEST_F(FunctionBodyDecoderTest, AtomicMemoryOrderInvalid) {
  WASM_FEATURE_SCOPE(shared);
  WASM_FEATURE_SCOPE(acquire_release);
  builder.AddMemory();

  uint8_t order = static_cast<uint8_t>(AtomicMemoryOrder::kAcqRel) + 1;
  const uint8_t kAlignment = 2;
  const uint8_t kOffset = 0;
  const uint8_t kMemAccess = kAlignment | 0x10;
  const char* error_msg = "invalid memory ordering";
  {
    const uint8_t code[] = {
      WASM_LOCAL_GET(0),
      kAtomicPrefix, U32V_1(kExprI32AtomicLoad), kMemAccess, order,  kOffset,
      kExprDrop,
    };
    ExpectFailure(TestSignatures::v_i(), code, kAppendEnd, error_msg);
  }
  {
    const uint8_t code[] = {
      WASM_LOCAL_GET(0),
      WASM_I32V_1(42),
      kAtomicPrefix, U32V_1(kExprI32AtomicStore), kMemAccess, order, kOffset,
    };
    ExpectFailure(TestSignatures::v_i(), code, kAppendEnd, error_msg);
  }
}

TEST_F(FunctionBodyDecoderTest, AtomicMemoryOrderInvalidImmediate) {
  WASM_FEATURE_SCOPE(shared);
  WASM_FEATURE_SCOPE(acquire_release);
  builder.AddMemory();

  // Test invalid memory order immediate with upper bits set.
  uint8_t order = 16;
  const uint8_t kAlignment = 2;
  const uint8_t kOffset = 0;
  const uint8_t kMemAccess = kAlignment | 0x10;
  const char* error_msg = "invalid memory ordering immediate";
  {
    const uint8_t code[] = {
      WASM_LOCAL_GET(0),
      kAtomicPrefix, U32V_1(kExprI32AtomicLoad), kMemAccess, order, kOffset,
      kExprDrop,
  };
    ExpectFailure(TestSignatures::v_i(), code, kAppendEnd, error_msg);
  }
  {
    const uint8_t code[] = {
      WASM_LOCAL_GET(0),
      WASM_I32V_1(42),
      kAtomicPrefix, U32V_1(kExprI32AtomicStore), kMemAccess, order, kOffset,
    };
    ExpectFailure(TestSignatures::v_i(), code, kAppendEnd, error_msg);
  }
}

TEST_F(FunctionBodyDecoderTest, AtomicMemoryOrderAcqRelFeatureGated) {
  WASM_FEATURE_SCOPE(shared);
  enabled_features_.Remove(WasmEnabledFeature::acquire_release);
  builder.AddMemory();

  const uint8_t kAlignment = 2;
  const uint8_t kOffset = 0;
  const uint8_t kMemAccess = kAlignment | 0x10;
  const uint8_t order = static_cast<uint8_t>(AtomicMemoryOrder::kAcqRel);
  const char* error_msg =
      "invalid memory ordering: acquire-release requires "
      "--wasm-acquire-release flag";
  {
    const uint8_t code[] = {
      WASM_LOCAL_GET(0),
      kAtomicPrefix, U32V_1(kExprI32AtomicLoad), kMemAccess, order,  kOffset,
      kExprDrop,
    };
    ExpectFailure(TestSignatures::v_i(), code, kAppendEnd, error_msg);
  }
  {
    const uint8_t code[] = {
      WASM_LOCAL_GET(0),
      WASM_I32V_1(42),
      kAtomicPrefix, U32V_1(kExprI32AtomicStore), kMemAccess, order, kOffset,
    };
    ExpectFailure(TestSignatures::v_i(), code, kAppendEnd, error_msg);
  }
  {
    const uint8_t code[] = {
        kAtomicPrefix,
        U32V_1(kExprAtomicFence),
        order,
    };
    ExpectFailure(TestSignatures::v_v(), code, kAppendEnd, error_msg);
  }
}

TEST_F(FunctionBodyDecoderTest, AtomicFenceValidation) {
  WASM_FEATURE_SCOPE(acquire_release);

  for (uint8_t order : {static_cast<uint8_t>(AtomicMemoryOrder::kSeqCst),
                        static_cast<uint8_t>(AtomicMemoryOrder::kAcqRel)}) {
    const uint8_t code[] = {
        kAtomicPrefix,
        U32V_1(kExprAtomicFence),
        order,
    };
    ExpectValidates(TestSignatures::v_v(), code);
  }
}

TEST_F(FunctionBodyDecoderTest, AtomicMemoryOrderInvalidOnNonAtomic) {
  if (!CpuFeatures::SupportsSimd128()) {
    return;
  }
  WASM_FEATURE_SCOPE(acquire_release);
  WASM_FEATURE_SCOPE(fp16);
  builder.AddMemory();

  auto TestOpcodeError = [&](uint32_t opcode, bool has_lane = false) {
    std::vector<uint8_t> code;
    code.push_back(kExprLocalGet);
    code.push_back(0);
    code.push_back(kExprLocalGet);
    code.push_back(1);
    code.push_back(kExprLocalGet);
    code.push_back(2);
    if (opcode > 0xff) {
      code.push_back(opcode >> 8);
      code.push_back(opcode & 0xff);
    } else {
      code.push_back(static_cast<uint8_t>(opcode));
    }
    code.push_back(0x10);  // Alignment + memory order bit
    code.push_back(0);     // sequential consistency
    code.push_back(0);     // offset
    if (has_lane) code.push_back(0);
    ExpectFailure(TestSignatures::i_iii(), base::VectorOf(code), kAppendEnd,
                  "memory ordering immediate invalid on non-atomic operation");
  };

#define TEST_LOAD(name, opcode, sig, ...) TestOpcodeError(opcode);
  FOREACH_LOAD_MEM_OPCODE(TEST_LOAD)
#undef TEST_LOAD

#define TEST_STORE(name, opcode, sig, ...) TestOpcodeError(opcode);
  FOREACH_STORE_MEM_OPCODE(TEST_STORE)
#undef TEST_STORE

#define TEST_SIMD(name, opcode, sig, ...) TestOpcodeError(opcode);
  FOREACH_SIMD_MEM_OPCODE(TEST_SIMD)
#undef TEST_SIMD

#define TEST_SIMD_LANE(name, opcode, sig, ...) TestOpcodeError(opcode, true);
  FOREACH_SIMD_MEM_1_OPERAND_OPCODE(TEST_SIMD_LANE)
#undef TEST_SIMD_LANE
}

TEST_F(FunctionBodyDecoderTest, AtomicRMWMemoryOrderValid) {
  WASM_FEATURE_SCOPE(shared);
  WASM_FEATURE_SCOPE(acquire_release);
  builder.AddMemory();

  const uint8_t kAlignment = 2;
  const uint8_t kOffset = 0;
  const uint8_t kMemAccess = kAlignment | 0x10;

  // seqcst read, seqcst write
  uint8_t order_seqcst =
      (static_cast<uint8_t>(AtomicMemoryOrder::kSeqCst) << 4) |
      static_cast<uint8_t>(AtomicMemoryOrder::kSeqCst);
  const uint8_t code_seqcst[] = {
      WASM_LOCAL_GET(0), WASM_LOCAL_GET(1),
      kAtomicPrefix,     U32V_1(kExprI32AtomicAdd),
      kMemAccess,        order_seqcst,
      kOffset,           kExprDrop,
  };
  ExpectValidates(TestSignatures::v_ii(), code_seqcst);

  // acqrel read, acqrel write
  uint8_t order_acqrel =
      (static_cast<uint8_t>(AtomicMemoryOrder::kAcqRel) << 4) |
      static_cast<uint8_t>(AtomicMemoryOrder::kAcqRel);
  const uint8_t code_acqrel[] = {
      WASM_LOCAL_GET(0), WASM_LOCAL_GET(1),
      kAtomicPrefix,     U32V_1(kExprI32AtomicAdd),
      kMemAccess,        order_acqrel,
      kOffset,           kExprDrop,
  };
  ExpectValidates(TestSignatures::v_ii(), code_acqrel);
}

TEST_F(FunctionBodyDecoderTest, AtomicRMWMemoryOrderSeqCstImplicit) {
  WASM_FEATURE_SCOPE(shared);
  WASM_FEATURE_SCOPE(acquire_release);
  builder.AddMemory();

  const uint8_t kAlignment = 2;
  const uint8_t kOffset = 0;
  const uint8_t code[] = {
      WASM_LOCAL_GET(0), WASM_LOCAL_GET(1),
      kAtomicPrefix,     U32V_1(kExprI32AtomicAdd),
      kAlignment,        kOffset,
      kExprDrop,
  };
  ExpectValidates(TestSignatures::v_ii(), code);
}

TEST_F(FunctionBodyDecoderTest, AtomicRMWMemoryOrderInvalid) {
  WASM_FEATURE_SCOPE(shared);
  WASM_FEATURE_SCOPE(acquire_release);
  builder.AddMemory();

  const uint8_t kAlignment = 2;
  const uint8_t kOffset = 0;
  const uint8_t kMemAccess = kAlignment | 0x10;
  const char* error_msg = "mismatched read and write memory ordering";

  // Mismatched orderings.
  uint8_t order = (static_cast<uint8_t>(AtomicMemoryOrder::kAcqRel) << 4) |
                  static_cast<uint8_t>(AtomicMemoryOrder::kSeqCst);
  const uint8_t code[] = {
      WASM_LOCAL_GET(0), WASM_LOCAL_GET(1),
      kAtomicPrefix,     U32V_1(kExprI32AtomicAdd),
      kMemAccess,        order,
      kOffset,           kExprDrop,
  };
  ExpectFailure(TestSignatures::v_ii(), code, kAppendEnd, error_msg);
}

TEST_F(FunctionBodyDecoderTest, AtomicRMWMemoryOrderInvalidImmediate) {
  WASM_FEATURE_SCOPE(shared);
  WASM_FEATURE_SCOPE(acquire_release);
  builder.AddMemory();

  // Test invalid memory order immediate with an invalid ordering value.
  uint8_t order = 0x22;
  const uint8_t kAlignment = 2;
  const uint8_t kOffset = 0;
  const uint8_t kMemAccess = kAlignment | 0x10;
  const char* error_msg = "invalid memory ordering";
  const uint8_t code[] = {
      WASM_LOCAL_GET(0), WASM_LOCAL_GET(1),
      kAtomicPrefix,     U32V_1(kExprI32AtomicAdd),
      kMemAccess,        order,
      kOffset,           kExprDrop,
  };
  ExpectFailure(TestSignatures::v_ii(), code, kAppendEnd, error_msg);
}

TEST_F(FunctionBodyDecoderTest, AtomicRMWMemoryOrderAcqRelFeatureGated) {
  WASM_FEATURE_SCOPE(shared);
  enabled_features_.Remove(WasmEnabledFeature::acquire_release);
  builder.AddMemory();

  const uint8_t kAlignment = 2;
  const uint8_t kOffset = 0;
  const uint8_t kMemAccess = kAlignment | 0x10;
  const char* error_msg =
      "invalid memory ordering: acquire-release requires "
      "--wasm-acquire-release flag";

  uint8_t order = (static_cast<uint8_t>(AtomicMemoryOrder::kAcqRel) << 4) |
                  static_cast<uint8_t>(AtomicMemoryOrder::kAcqRel);
  const uint8_t code[] = {
      WASM_LOCAL_GET(0), WASM_LOCAL_GET(1),
      kAtomicPrefix,     U32V_1(kExprI32AtomicAdd),
      kMemAccess,        order,
      kOffset,           kExprDrop,
  };
  ExpectFailure(TestSignatures::v_ii(), code, kAppendEnd, error_msg);
}

class BranchTableIteratorTest : public TestWithZone {
 public:
  BranchTableIteratorTest() : TestWithZone() {}
  void CheckBrTableSize(const uint8_t* start, const uint8_t* end) {
    Decoder decoder(start, end);
    BranchTableImmediate operand(&decoder, start + 1, Decoder::kFullValidation);
    BranchTableIterator<Decoder::FullValidationTag> iterator(&decoder, operand);
    while (iterator.has_next()) iterator.next();
    EXPECT_EQ(end - start - 1u, iterator.length());
    EXPECT_OK(decoder);
  }
  void CheckBrTableError(const uint8_t* start, const uint8_t* end) {
    Decoder decoder(start, end);
    BranchTableImmediate operand(&decoder, start + 1, Decoder::kFullValidation);
    BranchTableIterator<Decoder::FullValidationTag> iterator(&decoder, operand);
    while (iterator.has_next()) iterator.next();
    iterator.length();
    EXPECT_FALSE(decoder.ok());
  }
};

#define CHECK_BR_TABLE_LENGTH(...)                       \
  {                                                      \
    static uint8_t code[] = {kExprBrTable, __VA_ARGS__}; \
    CheckBrTableSize(code, code + sizeof(code));         \
  }

#define CHECK_BR_TABLE_ERROR(...)                        \
  {                                                      \
    static uint8_t code[] = {kExprBrTable, __VA_ARGS__}; \
    CheckBrTableError(code, code + sizeof(code));        \
  }

TEST_F(BranchTableIteratorTest, count0) {
  CHECK_BR_TABLE_LENGTH(0, U32V_1(1));
  CHECK_BR_TABLE_LENGTH(0, U32V_2(200));
  CHECK_BR_TABLE_LENGTH(0, U32V_3(30000));
  CHECK_BR_TABLE_LENGTH(0, U32V_4(400000));

  CHECK_BR_TABLE_LENGTH(0, U32V_1(2));
  CHECK_BR_TABLE_LENGTH(0, U32V_2(300));
  CHECK_BR_TABLE_LENGTH(0, U32V_3(40000));
  CHECK_BR_TABLE_LENGTH(0, U32V_4(500000));
}

TEST_F(BranchTableIteratorTest, count1) {
  CHECK_BR_TABLE_LENGTH(1, U32V_1(1), U32V_1(6));
  CHECK_BR_TABLE_LENGTH(1, U32V_2(200), U32V_1(8));
  CHECK_BR_TABLE_LENGTH(1, U32V_3(30000), U32V_1(9));
  CHECK_BR_TABLE_LENGTH(1, U32V_4(400000), U32V_1(11));

  CHECK_BR_TABLE_LENGTH(1, U32V_1(2), U32V_2(6));
  CHECK_BR_TABLE_LENGTH(1, U32V_2(300), U32V_2(7));
  CHECK_BR_TABLE_LENGTH(1, U32V_3(40000), U32V_2(8));
  CHECK_BR_TABLE_LENGTH(1, U32V_4(500000), U32V_2(9));
}

TEST_F(BranchTableIteratorTest, error0) {
  CHECK_BR_TABLE_ERROR(0);
  CHECK_BR_TABLE_ERROR(1, U32V_1(33));
}

#undef CHECK_BR_TABLE_LENGTH
#undef CHECK_BR_TABLE_ERROR

struct PrintOpcodes {
  const uint8_t* start;
  const uint8_t* end;
};
std::ostream& operator<<(std::ostream& out, const PrintOpcodes& range) {
  out << "First opcode: \""
      << WasmOpcodes::OpcodeName(static_cast<WasmOpcode>(*range.start))
      << "\"\nall bytes: [";
  for (const uint8_t* b = range.start; b < range.end; ++b) {
    out << (b == range.start ? "" : ", ") << uint32_t{*b} << "/"
        << AsHex(*b, 2, true);
  }
  return out << "]";
}

class WasmOpcodeLengthTest : public TestWithZone {
 public:
  WasmOpcodeLengthTest() : TestWithZone() {}

  template <typename... Bytes>
  void ExpectLength(unsigned expected, Bytes... bytes) {
    const uint8_t code[] = {
        static_cast<uint8_t>(bytes)..., 0, 0, 0, 0, 0, 0, 0, 0};
    EXPECT_EQ(expected, OpcodeLength(code, code + sizeof(code)))
        << PrintOpcodes{code, code + sizeof...(bytes)};
  }

  // Helper to check for prefixed opcodes, which can have multiple bytes.
  void ExpectLengthPrefixed(unsigned operands, WasmOpcode opcode) {
    uint8_t prefix = WasmOpcodes::ExtractPrefix(opcode);
    DCHECK(WasmOpcodes::IsPrefixOpcode(static_cast<WasmOpcode>(prefix)));
    uint16_t index = ExtractPrefixedOpcodeBytes(opcode);
    uint8_t encoded[2] = {0, 0};
    uint8_t* p = encoded;
    unsigned len = static_cast<unsigned>(LEBHelper::sizeof_u32v(index));
    DCHECK_GE(2, len);
    LEBHelper::write_u32v(&p, index);
    // length of index, + number of operands + prefix bye
    ExpectLength(len + operands + 1, prefix, encoded[0], encoded[1]);
  }

  template <typename... Bytes>
  void ExpectFailure(Bytes... bytes) {
    const uint8_t code[] = {
        static_cast<uint8_t>(bytes)..., 0, 0, 0, 0, 0, 0, 0, 0};
    WasmDetectedFeatures detected_features;
    WasmDecoder<Decoder::FullValidationTag> decoder(
        this->zone(), nullptr, WasmEnabledFeatures::None(), &detected_features,
        nullptr, code, code + sizeof(code), 0);
    WasmDecoder<Decoder::FullValidationTag>::OpcodeLength(&decoder, code);
    EXPECT_TRUE(decoder.failed());
  }

  void ExpectNonFailure(WasmOpcode opcode) {
    uint8_t maybe_prefix = WasmOpcodes::ExtractPrefix(opcode);
    uint8_t bytes[32]{0};
    if (WasmOpcodes::IsPrefixOpcode(static_cast<WasmOpcode>(maybe_prefix))) {
      bytes[0] = maybe_prefix;
      uint16_t index = ExtractPrefixedOpcodeBytes(opcode);
      uint8_t* p = &bytes[1];
      LEBHelper::write_u32v(&p, index);
    } else {
      DCHECK_LE(static_cast<uint32_t>(opcode), 0xFF);
      bytes[0] = static_cast<uint8_t>(opcode);
      // Special case: select_with_type insists on a {1} immediate.
      if (opcode == kExprSelectWithType) {
        bytes[1] = 1;
        bytes[2] = kAnyRefCode;
      }
    }
    WasmDetectedFeatures detected;
    WasmDecoder<Decoder::FullValidationTag> decoder(
        this->zone(), nullptr, WasmEnabledFeatures::All(), &detected, nullptr,
        bytes, bytes + sizeof(bytes), 0);
    WasmDecoder<Decoder::FullValidationTag>::OpcodeLength(&decoder, bytes);
    EXPECT_TRUE(decoder.ok())
        << opcode << " aka " << WasmOpcodes::OpcodeName(opcode) << ": "
        << decoder.error().message();
  }
};

TEST_F(WasmOpcodeLengthTest, AllOpcodesImplemented) {
  // Make sure we didn't forget to add an opcode to the switch statements
  // in the {OpcodeLength} function. Due to nested handling of prefixed
  // opcodes, and the desire to support invalid modules, we can't rely on
  // compiler warnings for non-exhaustive cases lists here.
#define OPCODE(opcode, ...) ExpectNonFailure(kExpr##opcode);
  FOREACH_OPCODE(OPCODE)
#undef OPCODE
}

TEST_F(WasmOpcodeLengthTest, Statements) {
  ExpectLength(1, kExprNop);
  ExpectLength(1, kExprElse);
  ExpectLength(1, kExprEnd);
  ExpectLength(1, kExprSelect);
  ExpectLength(2, kExprCatch);
  ExpectLength(2, kExprDelegate);
  ExpectLength(2, kExprRethrow);
  ExpectLength(2, kExprBr);
  ExpectLength(2, kExprBrIf);
  ExpectLength(2, kExprThrow);
  ExpectLength(2, kExprBlock, kI32Code);
  ExpectLength(2, kExprLoop, kI32Code);
  ExpectLength(2, kExprIf, kI32Code);
  ExpectLength(2, kExprTry, kI32Code);
}

TEST_F(WasmOpcodeLengthTest, MiscExpressions) {
  ExpectLength(5, kExprF32Const);
  ExpectLength(9, kExprF64Const);
  ExpectLength(2, kExprRefNull);
  ExpectLength(2, kExprLocalGet);
  ExpectLength(2, kExprLocalSet);
  ExpectLength(2, kExprGlobalGet);
  ExpectLength(2, kExprGlobalSet);
  ExpectLength(2, kExprCallFunction);
  ExpectLength(3, kExprCallIndirect);
  ExpectLength(3, kExprSelectWithType, 1, kI32Code);
}

TEST_F(WasmOpcodeLengthTest, I32Const) {
  ExpectLength(2, kExprI32Const, U32V_1(1));
  ExpectLength(3, kExprI32Const, U32V_2(999));
  ExpectLength(4, kExprI32Const, U32V_3(9999));
  ExpectLength(5, kExprI32Const, U32V_4(999999));
  ExpectLength(6, kExprI32Const, U32V_5(99999999));
}

TEST_F(WasmOpcodeLengthTest, I64Const) {
  ExpectLength(2, kExprI64Const, U32V_1(1));
  ExpectLength(3, kExprI64Const, U32V_2(99));
  ExpectLength(4, kExprI64Const, U32V_3(9999));
  ExpectLength(5, kExprI64Const, U32V_4(99999));
  ExpectLength(6, kExprI64Const, U32V_5(9999999));
  ExpectLength(7, WASM_I64V_6(777777));
  ExpectLength(8, WASM_I64V_7(7777777));
  ExpectLength(9, WASM_I64V_8(77777777));
  ExpectLength(10, WASM_I64V_9(777777777));
}

TEST_F(WasmOpcodeLengthTest, VariableLength) {
  ExpectLength(2, kExprGlobalGet, U32V_1(1));
  ExpectLength(3, kExprGlobalGet, U32V_2(33));
  ExpectLength(4, kExprGlobalGet, U32V_3(44));
  ExpectLength(5, kExprGlobalGet, U32V_4(66));
  ExpectLength(6, kExprGlobalGet, U32V_5(77));

  ExpectLength(2, kExprRefFunc, U32V_1(1));
  ExpectLength(3, kExprRefFunc, U32V_2(33));
  ExpectLength(4, kExprRefFunc, U32V_3(44));
  ExpectLength(5, kExprRefFunc, U32V_4(66));
  ExpectLength(6, kExprRefFunc, U32V_5(77));

  ExpectLength(2, kExprTableGet, U32V_1(1));
  ExpectLength(3, kExprTableGet, U32V_2(33));
  ExpectLength(4, kExprTableGet, U32V_3(44));
  ExpectLength(5, kExprTableGet, U32V_4(66));
  ExpectLength(6, kExprTableGet, U32V_5(77));

  ExpectLength(2, kExprTableSet, U32V_1(1));
  ExpectLength(3, kExprTableSet, U32V_2(33));
  ExpectLength(4, kExprTableSet, U32V_3(44));
  ExpectLength(5, kExprTableSet, U32V_4(66));
  ExpectLength(6, kExprTableSet, U32V_5(77));

  ExpectLength(3, kExprCallIndirect, U32V_1(1), U32V_1(1));
  ExpectLength(4, kExprCallIndirect, U32V_1(1), U32V_2(33));
  ExpectLength(5, kExprCallIndirect, U32V_1(1), U32V_3(44));
  ExpectLength(6, kExprCallIndirect, U32V_1(1), U32V_4(66));
  ExpectLength(7, kExprCallIndirect, U32V_1(1), U32V_5(77));
}

TEST_F(WasmOpcodeLengthTest, LoadsAndStores) {
  ExpectLength(3, kExprI32LoadMem8S);
  ExpectLength(3, kExprI32LoadMem8U);
  ExpectLength(3, kExprI32LoadMem16S);
  ExpectLength(3, kExprI32LoadMem16U);
  ExpectLength(3, kExprI32LoadMem);
  ExpectLength(3, kExprI64LoadMem8S);
  ExpectLength(3, kExprI64LoadMem8U);
  ExpectLength(3, kExprI64LoadMem16S);
  ExpectLength(3, kExprI64LoadMem16U);
  ExpectLength(3, kExprI64LoadMem32S);
  ExpectLength(3, kExprI64LoadMem32U);
  ExpectLength(3, kExprI64LoadMem);
  ExpectLength(3, kExprF32LoadMem);
  ExpectLength(3, kExprF64LoadMem);

  ExpectLength(3, kExprI32StoreMem8);
  ExpectLength(3, kExprI32StoreMem16);
  ExpectLength(3, kExprI32StoreMem);
  ExpectLength(3, kExprI64StoreMem8);
  ExpectLength(3, kExprI64StoreMem16);
  ExpectLength(3, kExprI64StoreMem32);
  ExpectLength(3, kExprI64StoreMem);
  ExpectLength(3, kExprF32StoreMem);
  ExpectLength(3, kExprF64StoreMem);
}

TEST_F(WasmOpcodeLengthTest, MiscMemExpressions) {
  ExpectLength(2, kExprMemorySize);
  ExpectLength(2, kExprMemoryGrow);
}

TEST_F(WasmOpcodeLengthTest, SimpleExpressions) {
#define SIMPLE_OPCODE(name, byte, ...) byte,
  static constexpr uint8_t kSimpleOpcodes[] = {
      FOREACH_SIMPLE_OPCODE(SIMPLE_OPCODE)};
#undef SIMPLE_OPCODE
  for (uint8_t simple_opcode : kSimpleOpcodes) {
    ExpectLength(1, simple_opcode);
  }
}

TEST_F(WasmOpcodeLengthTest, SimdExpressions) {
#define TEST_SIMD(name, ...) ExpectLengthPrefixed(0, kExpr##name);
  FOREACH_SIMD_0_OPERAND_OPCODE(TEST_SIMD)
#undef TEST_SIMD
#define TEST_SIMD(name, ...) ExpectLengthPrefixed(1, kExpr##name);
  FOREACH_SIMD_1_OPERAND_OPCODE(TEST_SIMD)
#undef TEST_SIMD
  ExpectLengthPrefixed(16, kExprI8x16Shuffle);
  // test for bad simd opcode, 0xFF is encoded in two bytes.
  ExpectLength(3, kSimdPrefix, 0xFF, 0x1);
}

TEST_F(WasmOpcodeLengthTest, IllegalRefIndices) {
  ExpectFailure(kExprBlock, kRefNullCode, U32V_3(kV8MaxWasmTypes + 1));
  ExpectFailure(kExprBlock, kRefNullCode, U32V_4(0x01000000));
}

TEST_F(WasmOpcodeLengthTest, GCOpcodes) {
  // br_on_cast[_fail]: prefix + opcode + flags + br_depth + source_type +
  //                    target_type
  ExpectLength(6, 0xfb, kExprBrOnCast & 0xFF);
  ExpectLength(6, 0xfb, kExprBrOnCastFail & 0xFF);

  // struct.new, with leb immediate operand.
  ExpectLength(3, 0xfb, 0x07, 0x42);
  ExpectLength(4, 0xfb, 0x07, 0x80, 0x00);

  // string.new_utf8 with $mem=0.
  ExpectLength(4, 0xfb, 0x80, 0x01, 0x00);

  // string.as_wtf8.
  ExpectLength(3, 0xfb, 0x90, 0x01);
}

TEST_F(WasmOpcodeLengthTest, PrefixedOpcodesLEB) {
  // kExprI8x16Splat with a 3-byte LEB-encoded opcode.
  ExpectLength(4, 0xfd, 0x8f, 0x80, 0x00);

  // kExprI32SConvertSatF32 with a 4-byte LEB-encoded opcode.
  ExpectLength(5, 0xfc, 0x80, 0x80, 0x80, 0x00);

  // kExprAtomicNotify with a 2-byte LEB-encoded opcode, and 2 i32 imm for
  // memarg.
  ExpectLength(5, 0xfe, 0x80, 0x00, 0x00, 0x00);
}

TEST_F(WasmOpcodeLengthTest, Atomics) {
  // kExprI32AtomicLoad: prefix + opcode + align + offset.
  ExpectLength(4, kAtomicPrefix, kExprI32AtomicLoad & 0xFF, 0x02, 0x00);
  // kExprI32AtomicLoad with explicit memory order:
  // prefix + opcode + align|0x10 + order + offset.
  ExpectLength(5, kAtomicPrefix, kExprI32AtomicLoad & 0xFF, 0x12, 0x01, 0x00);

  // kExprI32AtomicAdd: prefix + opcode + align + offset.
  ExpectLength(4, kAtomicPrefix, kExprI32AtomicAdd & 0xFF, 0x02, 0x00);
  // kExprI32AtomicAdd with explicit memory order:
  // prefix + opcode + align|0x10 + order + offset.
  ExpectLength(5, kAtomicPrefix, kExprI32AtomicAdd & 0xFF, 0x12, 0x11, 0x00);

  // kExprAtomicNotify: prefix + opcode + align + offset.
  ExpectLength(4, kAtomicPrefix, kExprAtomicNotify & 0xFF, 0x02, 0x00);

  // kExprPublish: prefix + opcode.
  ExpectLength(2, kAtomicPrefix, static_cast<uint8_t>(kExprPublish));
}

class TypeReaderTest : public TestWithZone {
 public:
  HeapType DecodeHeapType(const uint8_t* start, const uint8_t* end) {
    Decoder decoder(start, end);
    auto [heap_type, length] =
        value_type_reader::read_heap_type<Decoder::FullValidationTag>(
            &decoder, start, enabled_features_, &detected_features_);
    return heap_type;
  }

  // This variable is modified by WASM_FEATURE_SCOPE.
  WasmEnabledFeatures enabled_features_;
  WasmDetectedFeatures detected_features_;
};

TEST_F(TypeReaderTest, HeapTypeDecodingTest) {
  HeapType heap_func = kWasmFuncRef;
  HeapType heap_bottom = kWasmBottom;
  HeapType heap_index_0 =
      HeapType::Index(ModuleTypeIndex{0}, SharedFlag{false},
                      RefTypeKind::kOther, Exactness::kAnySubtype);

  // Abstract heap types must be encoded as a single byte; multi-byte s33
  // encodings of kFuncRefCode are invalid.
  {
    const uint8_t data[] = {kFuncRefCode};
    HeapType result = DecodeHeapType(data, data + sizeof(data));
    EXPECT_EQ(result, heap_func);
  }
  {
    const uint8_t data[] = {kFuncRefCode | 0x80, 0x7F};
    HeapType result = DecodeHeapType(data, data + sizeof(data));
    EXPECT_EQ(result, heap_bottom);
  }
  {
    const uint8_t data[] = {kFuncRefCode | 0x80, 0xFF, 0x7F};
    HeapType result = DecodeHeapType(data, data + sizeof(data));
    EXPECT_EQ(result, heap_bottom);
  }
  {
    const uint8_t data[] = {kFuncRefCode | 0x80, 0xFF, 0xFF, 0x7F};
    HeapType result = DecodeHeapType(data, data + sizeof(data));
    EXPECT_EQ(result, heap_bottom);
  }
  {
    const uint8_t data[] = {kFuncRefCode | 0x80, 0xFF, 0xFF, 0xFF, 0x7F};
    HeapType result = DecodeHeapType(data, data + sizeof(data));
    EXPECT_EQ(result, heap_bottom);
  }

  // Concrete type indices (non-negative s33) can use 1- to 5-byte LEB128.
  {
    const uint8_t data[] = {0x00};
    HeapType result = DecodeHeapType(data, data + sizeof(data));
    EXPECT_EQ(result, heap_index_0);
  }
  {
    const uint8_t data[] = {0x80, 0x00};
    HeapType result = DecodeHeapType(data, data + sizeof(data));
    EXPECT_EQ(result, heap_index_0);
  }
  {
    const uint8_t data[] = {0x80, 0x80, 0x80, 0x80, 0x00};
    HeapType result = DecodeHeapType(data, data + sizeof(data));
    EXPECT_EQ(result, heap_index_0);
  }

  {
    // Some negative number.
    const uint8_t data[] = {0xB4, 0x7F};
    HeapType result = DecodeHeapType(data, data + sizeof(data));
    EXPECT_EQ(result, heap_bottom);
  }

  {
    // This differs from kFuncRefCode by one bit outside the 1-byte LEB128
    // range. This should therefore NOT be decoded as HeapType::kFunc and
    // instead fail.
    const uint8_t data[] = {kFuncRefCode | 0x80, 0x6F};
    HeapType result = DecodeHeapType(data, data + sizeof(data));
    EXPECT_EQ(result, heap_bottom);
  }
}

class LocalDeclDecoderTest : public TestWithZone {
 public:
  WasmEnabledFeatures enabled_features_;

  size_t ExpectRun(ValueType* local_types, size_t pos, ValueType expected,
                   size_t count) {
    for (size_t i = 0; i < count; i++) {
      EXPECT_EQ(expected, local_types[pos++]);
    }
    return pos;
  }

  bool DecodeLocalDecls(BodyLocalDecls* decls, const uint8_t* start,
                        const uint8_t* end) {
    WasmModule module;
    return ValidateAndDecodeLocalDeclsForTesting(enabled_features_, decls,
                                                 &module, start, end, zone());
  }
};

TEST_F(LocalDeclDecoderTest, EmptyLocals) {
  BodyLocalDecls decls;
  bool result = DecodeLocalDecls(&decls, nullptr, nullptr);
  EXPECT_FALSE(result);
}

TEST_F(LocalDeclDecoderTest, NoLocals) {
  static const uint8_t data[] = {0};
  BodyLocalDecls decls;
  bool result = DecodeLocalDecls(&decls, data, data + sizeof(data));
  EXPECT_TRUE(result);
  EXPECT_EQ(0u, decls.num_locals);
}

TEST_F(LocalDeclDecoderTest, WrongLocalDeclsCount1) {
  static const uint8_t data[] = {1};
  BodyLocalDecls decls;
  bool result = DecodeLocalDecls(&decls, data, data + sizeof(data));
  EXPECT_FALSE(result);
}

TEST_F(LocalDeclDecoderTest, WrongLocalDeclsCount2) {
  static const uint8_t data[] = {
      2, 1, static_cast<uint8_t>(kWasmI32.value_type_code())};
  BodyLocalDecls decls;
  bool result = DecodeLocalDecls(&decls, data, data + sizeof(data));
  EXPECT_FALSE(result);
}

TEST_F(LocalDeclDecoderTest, OneLocal) {
  for (size_t i = 0; i < arraysize(kValueTypes); i++) {
    ValueType type = kValueTypes[i];
    const uint8_t data[] = {1, 1, static_cast<uint8_t>(type.value_type_code())};
    BodyLocalDecls decls;
    bool result = DecodeLocalDecls(&decls, data, data + sizeof(data));
    EXPECT_TRUE(result);
    EXPECT_EQ(1u, decls.num_locals);

    EXPECT_EQ(type, decls.local_types[0]);
  }
}

TEST_F(LocalDeclDecoderTest, FiveLocals) {
  for (size_t i = 0; i < arraysize(kValueTypes); i++) {
    ValueType type = kValueTypes[i];
    const uint8_t data[] = {1, 5, static_cast<uint8_t>(type.value_type_code())};
    BodyLocalDecls decls;
    bool result = DecodeLocalDecls(&decls, data, data + sizeof(data));
    EXPECT_TRUE(result);
    EXPECT_EQ(sizeof(data), decls.encoded_size);
    EXPECT_EQ(5u, decls.num_locals);
    ExpectRun(decls.local_types, 0, type, 5);
  }
}

TEST_F(LocalDeclDecoderTest, MixedLocals) {
  for (uint8_t a = 0; a < 3; a++) {
    for (uint8_t b = 0; b < 3; b++) {
      for (uint8_t c = 0; c < 3; c++) {
        for (uint8_t d = 0; d < 3; d++) {
          const uint8_t data[] = {4, a,        kI32Code, b,       kI64Code,
                                  c, kF32Code, d,        kF64Code};
          BodyLocalDecls decls;
          bool result = DecodeLocalDecls(&decls, data, data + sizeof(data));
          EXPECT_TRUE(result);
          EXPECT_EQ(sizeof(data), decls.encoded_size);
          EXPECT_EQ(static_cast<uint32_t>(a + b + c + d), decls.num_locals);

          size_t pos = 0;
          pos = ExpectRun(decls.local_types, pos, kWasmI32, a);
          pos = ExpectRun(decls.local_types, pos, kWasmI64, b);
          pos = ExpectRun(decls.local_types, pos, kWasmF32, c);
          pos = ExpectRun(decls.local_types, pos, kWasmF64, d);
        }
      }
    }
  }
}

TEST_F(LocalDeclDecoderTest, UseEncoder) {
  LocalDeclEncoder local_decls(zone());

  local_decls.AddLocals(5, kWasmF32);
  local_decls.AddLocals(1337, kWasmI32);
  local_decls.AddLocals(212, kWasmI64);

  size_t size = local_decls.Size();
  uint8_t* buffer = zone()->AllocateArray<uint8_t>(size);
  local_decls.Emit(buffer);
  const uint8_t* data = buffer;
  const uint8_t* end = data + size;

  BodyLocalDecls decls;
  bool result = DecodeLocalDecls(&decls, data, end);
  EXPECT_TRUE(result);
  EXPECT_EQ(5u + 1337u + 212u, decls.num_locals);

  size_t pos = 0;
  pos = ExpectRun(decls.local_types, pos, kWasmF32, 5);
  pos = ExpectRun(decls.local_types, pos, kWasmI32, 1337);
  pos = ExpectRun(decls.local_types, pos, kWasmI64, 212);
}

TEST_F(LocalDeclDecoderTest, ExnRef) {
  const uint8_t data[] = {1, 1,
                          static_cast<uint8_t>(kWasmExnRef.value_type_code())};
  BodyLocalDecls decls;
  bool result = DecodeLocalDecls(&decls, data, data + sizeof(data));
  EXPECT_TRUE(result);
  EXPECT_EQ(1u, decls.num_locals);
  EXPECT_EQ(decls.local_types[0], kWasmExnRef);
}

TEST_F(LocalDeclDecoderTest, InvalidTypeIndex) {
  const uint8_t* data = nullptr;
  const uint8_t* end = nullptr;
  LocalDeclEncoder local_decls(zone());

  local_decls.AddLocals(
      1, ValueType::RefNull(ModuleTypeIndex{0}, SharedFlag{false},
                            RefTypeKind::kStruct));
  BodyLocalDecls decls;
  bool result = DecodeLocalDecls(&decls, data, end);
  EXPECT_FALSE(result);
}

class BytecodeIteratorTest : public TestWithZone {};

TEST_F(BytecodeIteratorTest, SimpleForeach) {
  uint8_t code[] = {WASM_IF_ELSE(WASM_ZERO, WASM_ZERO, WASM_ZERO)};
  BytecodeIterator iter(code, code + sizeof(code));
  WasmOpcode expected[] = {kExprI32Const, kExprIf,       kExprI32Const,
                           kExprElse,     kExprI32Const, kExprEnd};
  size_t pos = 0;
  for (WasmOpcode opcode : iter.opcodes()) {
    if (pos >= arraysize(expected)) {
      EXPECT_TRUE(false);
      break;
    }
    EXPECT_EQ(expected[pos++], opcode);
  }
  EXPECT_EQ(arraysize(expected), pos);
}

TEST_F(BytecodeIteratorTest, ForeachTwice) {
  uint8_t code[] = {WASM_IF_ELSE(WASM_ZERO, WASM_ZERO, WASM_ZERO)};
  BytecodeIterator iter(code, code + sizeof(code));
  int count = 0;

  count = 0;
  for (WasmOpcode opcode : iter.opcodes()) {
    USE(opcode);
    count++;
  }
  EXPECT_EQ(6, count);

  count = 0;
  for (WasmOpcode opcode : iter.opcodes()) {
    USE(opcode);
    count++;
  }
  EXPECT_EQ(6, count);
}

TEST_F(BytecodeIteratorTest, ForeachOffset) {
  uint8_t code[] = {WASM_IF_ELSE(WASM_ZERO, WASM_ZERO, WASM_ZERO)};
  BytecodeIterator iter(code, code + sizeof(code));
  int count = 0;

  count = 0;
  for (auto offset : iter.offsets()) {
    USE(offset);
    count++;
  }
  EXPECT_EQ(6, count);

  count = 0;
  for (auto offset : iter.offsets()) {
    USE(offset);
    count++;
  }
  EXPECT_EQ(6, count);
}

TEST_F(BytecodeIteratorTest, WithLocalDecls) {
  uint8_t code[] = {1, 1, kI32Code, WASM_I32V_1(9), WASM_I32V_1(11)};
  BodyLocalDecls decls;
  BytecodeIterator iter(code, code + sizeof(code), &decls, zone());

  EXPECT_EQ(3u, decls.encoded_size);
  EXPECT_EQ(3u, iter.pc_offset());
  EXPECT_TRUE(iter.has_next());
  EXPECT_EQ(kExprI32Const, iter.current());
  iter.next();
  EXPECT_TRUE(iter.has_next());
  EXPECT_EQ(kExprI32Const, iter.current());
  iter.next();
  EXPECT_FALSE(iter.has_next());
}

/*******************************************************************************
 * Memory64 tests.
 ******************************************************************************/

class FunctionBodyDecoderTestOnBothMemoryTypes
    : public FunctionBodyDecoderTestBase<
          WithDefaultPlatformMixin<::testing::TestWithParam<AddressType>>> {
 public:
  bool is_memory32() const { return GetParam() == AddressType::kI32; }
  bool is_memory64() const { return GetParam() == AddressType::kI64; }
};

std::string PrintAddressType(::testing::TestParamInfo<AddressType> info) {
  return AddressTypeToStr(info.param);
}

INSTANTIATE_TEST_SUITE_P(MemoryTypes, FunctionBodyDecoderTestOnBothMemoryTypes,
                         ::testing::Values(AddressType::kI32,
                                           AddressType::kI64),
                         PrintAddressType);

TEST_P(FunctionBodyDecoderTestOnBothMemoryTypes, AddressTypes) {
  builder.AddMemory(GetParam());
  Validate(!is_memory64(), TestSignatures::i_v(),
           {WASM_LOAD_MEM(MachineType::Int32(), WASM_ZERO)});
  Validate(is_memory64(), TestSignatures::i_v(),
           {WASM_LOAD_MEM(MachineType::Int32(), WASM_ZERO64)});
  Validate(!is_memory64(), TestSignatures::v_v(),
           {WASM_STORE_MEM(MachineType::Int32(), WASM_ZERO, WASM_ZERO)});
  Validate(is_memory64(), TestSignatures::v_v(),
           {WASM_STORE_MEM(MachineType::Int32(), WASM_ZERO64, WASM_ZERO)});
}

TEST_P(FunctionBodyDecoderTestOnBothMemoryTypes, 64BitOffsetOnMemory32) {
  // Check that with memory64 enabled, the offset is always decoded as u64, even
  // if the memory is declared as 32-bit memory.
  builder.AddMemory(AddressType::kI32);
  // Offset is zero encoded in 5 bytes (always works).
  Validate(true, TestSignatures::i_v(),
           {WASM_LOAD_MEM_OFFSET(MachineType::Int32(), U64V_5(0), WASM_ZERO)});
  // Offset is zero encoded in 6 bytes.
  Validate(true, TestSignatures::i_v(),
           {WASM_LOAD_MEM_OFFSET(MachineType::Int32(), U64V_6(0), WASM_ZERO)});
  // Same with store.
  Validate(true, TestSignatures::v_v(),
           {WASM_STORE_MEM_OFFSET(MachineType::Int32(), U64V_5(0), WASM_ZERO,
                                  WASM_ZERO)});
  Validate(true, TestSignatures::v_v(),
           {WASM_STORE_MEM_OFFSET(MachineType::Int32(), U64V_6(0), WASM_ZERO,
                                  WASM_ZERO)});
  // Offset is 2^32+2 (fails validation on memory32).
  Validate(false, TestSignatures::i_v(),
           {WASM_LOAD_MEM_OFFSET(MachineType::Int32(),
                                 U64V_6((uint64_t{1} << 32) + 2), WASM_ZERO)});
  Validate(false, TestSignatures::v_v(),
           {WASM_STORE_MEM_OFFSET(MachineType::Int32(),
                                  U64V_6((uint64_t{1} << 32) + 2), WASM_ZERO,
                                  WASM_ZERO)});
}

TEST_P(FunctionBodyDecoderTestOnBothMemoryTypes, 64BitOffsetOnMemory64) {
  // Same as above, but on a 64-bit memory.
  builder.AddMemory(AddressType::kI64);
  // Offset is zero encoded in 5 bytes.
  Validate(
      true, TestSignatures::i_v(),
      {WASM_LOAD_MEM_OFFSET(MachineType::Int32(), U64V_5(0), WASM_ZERO64)});
  // Offset is zero encoded in 6 bytes.
  Validate(
      true, TestSignatures::i_v(),
      {WASM_LOAD_MEM_OFFSET(MachineType::Int32(), U64V_6(0), WASM_ZERO64)});
  // Same with store.
  Validate(true, TestSignatures::v_v(),
           {WASM_STORE_MEM_OFFSET(MachineType::Int32(), U64V_5(0), WASM_ZERO64,
                                  WASM_ZERO)});
  Validate(true, TestSignatures::v_v(),
           {WASM_STORE_MEM_OFFSET(MachineType::Int32(), U64V_6(0), WASM_ZERO64,
                                  WASM_ZERO)});
  // Offset is 2^32+2.
  Validate(
      true, TestSignatures::i_v(),
      {WASM_LOAD_MEM_OFFSET(MachineType::Int32(),
                            U64V_6((uint64_t{1} << 32) + 2), WASM_ZERO64)});
  Validate(true, TestSignatures::v_v(),
           {WASM_STORE_MEM_OFFSET(MachineType::Int32(),
                                  U64V_6((uint64_t{1} << 32) + 2), WASM_ZERO64,
                                  WASM_ZERO)});
}

TEST_P(FunctionBodyDecoderTestOnBothMemoryTypes, MemorySize) {
  builder.AddMemory(GetParam());
  // memory.size returns i32 on memory32.
  Validate(!is_memory64(), TestSignatures::v_v(),
           {WASM_MEMORY_SIZE, kExprI32Eqz, kExprDrop});
  // memory.size returns i64 on memory64.
  Validate(is_memory64(), TestSignatures::v_v(),
           {WASM_MEMORY_SIZE, kExprI64Eqz, kExprDrop});
}

TEST_P(FunctionBodyDecoderTestOnBothMemoryTypes, MemoryGrow) {
  builder.AddMemory(GetParam());
  // memory.grow is i32->i32 memory32.
  Validate(!is_memory64(), TestSignatures::i_i(),
           {WASM_MEMORY_GROW(WASM_LOCAL_GET(0))});
  // memory.grow is i64->i64 memory32.
  Validate(is_memory64(), TestSignatures::l_l(),
           {WASM_MEMORY_GROW(WASM_LOCAL_GET(0))});
  // any other combination always fails.
  auto sig_l_i = MakeSig::Returns(kWasmI64).Params(kWasmI32);
  ExpectFailure(&sig_l_i, {WASM_MEMORY_GROW(WASM_LOCAL_GET(0))});
  auto sig_i_l = MakeSig::Returns(kWasmI32).Params(kWasmI64);
  ExpectFailure(&sig_i_l, {WASM_MEMORY_GROW(WASM_LOCAL_GET(0))});
}

TEST_P(FunctionBodyDecoderTestOnBothMemoryTypes, CopyDifferentMemTypes) {
  AddressType mem_type = GetParam();
  AddressType other_mem_type =
      is_memory64() ? AddressType::kI32 : AddressType::kI64;
  uint8_t memory0 = builder.AddMemory(mem_type);
  uint8_t memory1 = builder.AddMemory(other_mem_type);

  // Copy from memory0 to memory1 with types i32/i64/i32. Valid if memory0 is
  // 64-bit.
  Validate(
      is_memory64(), TestSignatures::v_v(),
      {WASM_MEMORY_COPY(memory1, memory0, WASM_ZERO, WASM_ZERO64, WASM_ZERO)},
      kAppendEnd);
  // Copy from memory0 to memory1 with types i64/i32/i32. Valid if memory0 is
  // 32-bit.
  Validate(
      is_memory32(), TestSignatures::v_v(),
      {WASM_MEMORY_COPY(memory1, memory0, WASM_ZERO64, WASM_ZERO, WASM_ZERO)},
      kAppendEnd);
  // Passing the size as i64 is always invalid because one memory is always
  // 32-bit.
  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_MEMORY_COPY(memory1, memory0, WASM_ZERO, WASM_ZERO64, WASM_ZERO64)},
      kAppendEnd,
      is_memory32()
          ? "memory.copy[0] expected type i64, found i32.const of type i32"
          : "memory.copy[2] expected type i32, found i64.const of type i64");
  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_MEMORY_COPY(memory1, memory0, WASM_ZERO64, WASM_ZERO, WASM_ZERO64)},
      kAppendEnd,
      is_memory32()
          ? "memory.copy[2] expected type i32, found i64.const of type i64"
          : "memory.copy[0] expected type i32, found i64.const of type i64");
}

/*******************************************************************************
 * Multi-memory tests.
 ******************************************************************************/

TEST_F(FunctionBodyDecoderTest, ExtendedMemoryAccessImmediate) {
  builder.AddMemory();
  // The memory index can be encoded in a separate field, after a 0x40
  // alignment. For now, only memory index 0 is allowed.
  ExpectValidates(TestSignatures::i_v(),
                  {WASM_ZERO, kExprI32LoadMem, 0x40 /* alignment */,
                   0 /* memory index */, 0 /* offset */});
  // The memory index is LEB-encoded, so index 0 can also be store in 5 bytes.
  ExpectValidates(TestSignatures::i_v(),
                  {WASM_ZERO, kExprI32LoadMem, 0x40 /* alignment */,
                   U32V_5(0) /* memory index */, 0 /* offset */});
  // Memory index 1 is invalid.
  ExpectFailure(TestSignatures::i_v(),
                {WASM_ZERO, kExprI32LoadMem, 0x40 /* alignment */,
                 1 /* memory index */, 0 /* offset */});
  // Add another memory; memory index 1 should be valid then.
  builder.AddMemory();
  ExpectValidates(TestSignatures::i_v(),
                  {WASM_ZERO, kExprI32LoadMem, 0x40 /* alignment */,
                   1 /* memory index */, 0 /* offset */});
  // Memory index 2 is still invalid.
  ExpectFailure(TestSignatures::i_v(),
                {WASM_ZERO, kExprI32LoadMem, 0x40 /* alignment */,
                 2 /* memory index */, 0 /* offset */});
}

TEST_F(FunctionBodyDecoderTest, MemoryAccessImmediateOffsetLengthsAndBounds) {
  builder.AddMemory();

  // Direct unit checks across 1-, 2-, 3-, 4-, 5-, and 10-byte offset encodings
  // for both FullValidationTag and NoValidationTag, including exact-length
  // buffers with no trailing bytes.
  auto check_direct = [](base::Vector<const uint8_t> bytes,
                         uint32_t expected_align, uint64_t expected_offset,
                         uint32_t expected_len) {
    Decoder full_decoder(bytes);
    MemoryAccessImmediate imm_full(&full_decoder, bytes.begin(), 2, false,
                                   MemoryAccessImmediate::kNonAtomic,
                                   Decoder::FullValidationTag{});
    EXPECT_TRUE(full_decoder.ok());
    EXPECT_EQ(expected_align, imm_full.alignment);
    EXPECT_EQ(0u, imm_full.mem_index);
    EXPECT_EQ(AtomicMemoryOrder::kSeqCst, imm_full.memory_order);
    EXPECT_EQ(expected_offset, imm_full.offset);
    EXPECT_EQ(expected_len, imm_full.length);

    Decoder no_val_decoder(bytes);
    MemoryAccessImmediate imm_no_val(&no_val_decoder, bytes.begin(), 2, false,
                                     MemoryAccessImmediate::kNonAtomic,
                                     Decoder::NoValidationTag{});
    EXPECT_EQ(expected_align, imm_no_val.alignment);
    EXPECT_EQ(0u, imm_no_val.mem_index);
    EXPECT_EQ(AtomicMemoryOrder::kSeqCst, imm_no_val.memory_order);
    EXPECT_EQ(expected_offset, imm_no_val.offset);
    EXPECT_EQ(expected_len, imm_no_val.length);
  };

  const uint8_t kOff1Min[] = {0x02, U64V_1(0)};
  const uint8_t kOff1Max[] = {0x02, U64V_1(0x7f)};
  const uint8_t kOff2Pad[] = {0x02, U64V_2(0)};
  const uint8_t kOff2Min[] = {0x02, U64V_2(0x80)};
  const uint8_t kOff2Max[] = {0x02, U64V_2(0x3fff)};
  const uint8_t kOff3Pad[] = {0x02, U64V_3(42)};
  const uint8_t kOff3Min[] = {0x02, U64V_3(0x4000)};
  const uint8_t kOff3Max[] = {0x02, U64V_3(0x1fffff)};
  const uint8_t kOff4Pad[] = {0x02, U64V_4(42)};
  const uint8_t kOff4Min[] = {0x02, U64V_4(0x200000)};
  const uint8_t kOff4Max[] = {0x02, U64V_4(0xfffffff)};
  const uint8_t kOff5Max[] = {0x02, U64V_5(0xffffffffu)};
  const uint8_t kOff10[] = {0x02, U64V_10(0x12345678u)};

  check_direct(base::ArrayVector(kOff1Min), 2, 0, 2);
  check_direct(base::ArrayVector(kOff1Max), 2, 0x7f, 2);
  check_direct(base::ArrayVector(kOff2Pad), 2, 0, 3);
  check_direct(base::ArrayVector(kOff2Min), 2, 0x80, 3);
  check_direct(base::ArrayVector(kOff2Max), 2, 0x3fff, 3);
  check_direct(base::ArrayVector(kOff3Pad), 2, 42, 4);
  check_direct(base::ArrayVector(kOff3Min), 2, 0x4000, 4);
  check_direct(base::ArrayVector(kOff3Max), 2, 0x1fffff, 4);
  check_direct(base::ArrayVector(kOff4Pad), 2, 42, 5);
  check_direct(base::ArrayVector(kOff4Min), 2, 0x200000, 5);
  check_direct(base::ArrayVector(kOff4Max), 2, 0xfffffff, 5);
  check_direct(base::ArrayVector(kOff5Max), 2, 0xffffffffu, 6);
  check_direct(base::ArrayVector(kOff10), 2, 0x12345678u, 11);

  // Full function validation across 1..10-byte offsets and multi-byte
  // alignments.
  ExpectValidates(TestSignatures::i_v(),
                  {WASM_ZERO, kExprI32LoadMem, 0x02, U64V_1(127)});
  ExpectValidates(TestSignatures::i_v(),
                  {WASM_ZERO, kExprI32LoadMem, 0x02, U64V_2(128)});
  ExpectValidates(TestSignatures::i_v(),
                  {WASM_ZERO, kExprI32LoadMem, 0x02, U64V_2(16383)});
  ExpectValidates(TestSignatures::i_v(),
                  {WASM_ZERO, kExprI32LoadMem, 0x02, U64V_3(16384)});
  ExpectValidates(TestSignatures::i_v(),
                  {WASM_ZERO, kExprI32LoadMem, 0x02, U64V_4(0x200000)});
  ExpectValidates(TestSignatures::i_v(),
                  {WASM_ZERO, kExprI32LoadMem, 0x02, U64V_5(0xffffffffu)});
  ExpectValidates(TestSignatures::i_v(),
                  {WASM_ZERO, kExprI32LoadMem, 0x02, U64V_10(4096)});
  ExpectValidates(TestSignatures::i_v(),
                  {WASM_ZERO, kExprI32LoadMem, U32V_2(2), U64V_2(256)});

  // Memory32 rejects offsets > kMaxUInt32.
  ExpectFailure(TestSignatures::i_v(), {WASM_ZERO, kExprI32LoadMem, 0x02,
                                        U64V_5(uint64_t{kMaxUInt32} + 1)});

  // Invalid alignments (> max_alignment, including bit 0x20) must fail across
  // both inline fast paths (1- and 2-byte offsets) and ConstructSlow (3+
  // bytes).
  ExpectFailure(TestSignatures::i_v(),
                {WASM_ZERO, kExprI32LoadMem, 0x03, U64V_1(0)}, kAppendEnd,
                "invalid alignment");
  ExpectFailure(TestSignatures::i_v(),
                {WASM_ZERO, kExprI32LoadMem, 0x03, U64V_2(256)}, kAppendEnd,
                "invalid alignment");
  ExpectFailure(TestSignatures::i_v(),
                {WASM_ZERO, kExprI32LoadMem, 0x03, U64V_3(32768)}, kAppendEnd,
                "invalid alignment");
  ExpectFailure(TestSignatures::i_v(),
                {WASM_ZERO, kExprI32LoadMem, 0x20, U64V_4(0x200000)},
                kAppendEnd, "invalid alignment");

  // Acquire-release bit (0x10) on non-atomic load must not take fast path.
  ExpectFailure(TestSignatures::i_v(),
                {WASM_ZERO, kExprI32LoadMem, 0x12, 0x00, 0x00}, kAppendEnd,
                "invalid memory ordering");

  // Truncated immediates right at end_ (with kOmitEnd) across fast- and
  // slow-path byte boundaries.
  ExpectFailure(TestSignatures::i_v(), {WASM_ZERO, kExprI32LoadMem}, kOmitEnd,
                "reached end while decoding alignment");
  ExpectFailure(TestSignatures::i_v(), {WASM_ZERO, kExprI32LoadMem, 0x02},
                kOmitEnd, "reached end while decoding offset");
  ExpectFailure(TestSignatures::i_v(), {WASM_ZERO, kExprI32LoadMem, 0x02, 0x80},
                kOmitEnd, "reached end while decoding offset");
  ExpectFailure(TestSignatures::i_v(),
                {WASM_ZERO, kExprI32LoadMem, 0x02, 0x80, 0x80}, kOmitEnd,
                "reached end while decoding offset");
  ExpectFailure(TestSignatures::i_v(),
                {WASM_ZERO, kExprI32LoadMem, 0x02, 0x80, 0x80, 0x80}, kOmitEnd,
                "reached end while decoding offset");
  ExpectFailure(TestSignatures::i_v(),
                {WASM_ZERO, kExprI32LoadMem, 0x02, 0x80, 0x80, 0x80, 0x80},
                kOmitEnd, "reached end while decoding offset");
}

/*******************************************************************************
 * Table64.
 ******************************************************************************/

class FunctionBodyDecoderTestTable64
    : public FunctionBodyDecoderTestBase<
          WithDefaultPlatformMixin<::testing::TestWithParam<AddressType>>> {
 public:
  bool is_table32() const { return GetParam() == AddressType::kI32; }
  bool is_table64() const { return GetParam() == AddressType::kI64; }
};

INSTANTIATE_TEST_SUITE_P(Table64Tests, FunctionBodyDecoderTestTable64,
                         ::testing::Values(AddressType::kI32,
                                           AddressType::kI64),
                         PrintAddressType);

TEST_P(FunctionBodyDecoderTestTable64, Table64Set) {
  AddressType address_type = GetParam();
  uint8_t tab_ref1 =
      builder.AddTable(kWasmExternRef, 10, true, 20, address_type);
  uint8_t tab_func1 =
      builder.AddTable(kWasmFuncRef, 20, true, 30, address_type);

  ValueType sig_types[]{kWasmExternRef, kWasmFuncRef};
  FunctionSig sig(0, 2, sig_types);
  uint8_t local_ref = 0;
  uint8_t local_func = 1;

  Validate(is_table64(), &sig,
           {WASM_TABLE_SET(tab_ref1, WASM_I64V(6), WASM_LOCAL_GET(local_ref))});
  Validate(
      is_table64(), &sig,
      {WASM_TABLE_SET(tab_func1, WASM_I64V(7), WASM_LOCAL_GET(local_func))});
}

TEST_P(FunctionBodyDecoderTestTable64, Table64Get) {
  AddressType address_type = GetParam();
  uint8_t tab_ref1 =
      builder.AddTable(kWasmExternRef, 10, true, 20, address_type);
  uint8_t tab_func1 =
      builder.AddTable(kWasmFuncRef, 20, true, 30, address_type);

  ValueType sig_types[]{kWasmExternRef, kWasmFuncRef};
  FunctionSig sig(0, 2, sig_types);
  uint8_t local_ref = 0;
  uint8_t local_func = 1;

  Validate(is_table64(), &sig,
           {WASM_LOCAL_SET(local_ref, WASM_TABLE_GET(tab_ref1, WASM_I64V(6)))});
  Validate(
      is_table64(), &sig,
      {WASM_LOCAL_SET(local_func, WASM_TABLE_GET(tab_func1, WASM_I64V(5)))});
}

TEST_P(FunctionBodyDecoderTestTable64, Table64CallIndirect) {
  AddressType address_type = GetParam();
  const FunctionSig* sig = TestSignatures::i_i();
  builder.AddTable(kWasmFuncRef, 20, false, 20, address_type);

  ModuleTypeIndex sig0 = builder.AddSignature(TestSignatures::i_v());
  ModuleTypeIndex sig1 = builder.AddSignature(TestSignatures::i_i());
  ModuleTypeIndex sig2 = builder.AddSignature(TestSignatures::i_ii());

  Validate(is_table64(), sig, {WASM_CALL_INDIRECT(sig0, WASM_ZERO64)});
  Validate(is_table64(), sig,
           {WASM_CALL_INDIRECT(sig1, WASM_I32V_1(22), WASM_ZERO64)});
  Validate(is_table64(), sig,
           {WASM_CALL_INDIRECT(sig2, WASM_I32V_1(32), WASM_I32V_2(72),
                               WASM_ZERO64)});
}

TEST_P(FunctionBodyDecoderTestTable64, Table64ReturnCallIndirect) {
  AddressType address_type = GetParam();
  const FunctionSig* sig = TestSignatures::i_i();
  builder.AddTable(kWasmFuncRef, 20, true, 30, address_type);

  ModuleTypeIndex sig0 = builder.AddSignature(TestSignatures::i_v());
  ModuleTypeIndex sig1 = builder.AddSignature(TestSignatures::i_i());
  ModuleTypeIndex sig2 = builder.AddSignature(TestSignatures::i_ii());

  Validate(is_table64(), sig, {WASM_RETURN_CALL_INDIRECT(sig0, WASM_ZERO64)});
  Validate(is_table64(), sig,
           {WASM_RETURN_CALL_INDIRECT(sig1, WASM_I32V_1(22), WASM_ZERO64)});
  Validate(is_table64(), sig,
           {WASM_RETURN_CALL_INDIRECT(sig2, WASM_I32V_1(32), WASM_I32V_2(72),
                                      WASM_ZERO64)});
}

TEST_P(FunctionBodyDecoderTestTable64, Table64Grow) {
  AddressType address_type = GetParam();
  uint8_t tab_func = builder.AddTable(kWasmFuncRef, 10, true, 20, address_type);
  uint8_t tab_ref =
      builder.AddTable(kWasmExternRef, 10, true, 20, address_type);

  Validate(
      is_table64(), TestSignatures::l_c(),
      {WASM_TABLE_GROW(tab_func, WASM_REF_NULL(kFuncRefCode), WASM_ONE64)});
  Validate(
      is_table64(), TestSignatures::l_a(),
      {WASM_TABLE_GROW(tab_ref, WASM_REF_NULL(kExternRefCode), WASM_ONE64)});
}

TEST_P(FunctionBodyDecoderTestTable64, Table64Size) {
  AddressType address_type = GetParam();
  int tab = builder.AddTable(kWasmFuncRef, 10, true, 20, address_type);
  Validate(is_table64(), TestSignatures::l_v(), {WASM_TABLE_SIZE(tab)});
}

TEST_P(FunctionBodyDecoderTestTable64, Table64Fill) {
  AddressType address_type = GetParam();
  uint8_t tab_func = builder.AddTable(kWasmFuncRef, 10, true, 20, address_type);
  uint8_t tab_ref =
      builder.AddTable(kWasmExternRef, 10, true, 20, address_type);
  Validate(is_table64(), TestSignatures::v_c(),
           {WASM_TABLE_FILL(tab_func, WASM_ONE64, WASM_REF_NULL(kFuncRefCode),
                            WASM_ONE64)});
  Validate(is_table64(), TestSignatures::v_a(),
           {WASM_TABLE_FILL(tab_ref, WASM_ONE64, WASM_REF_NULL(kExternRefCode),
                            WASM_ONE64)});
}

TEST_P(FunctionBodyDecoderTestTable64, Table64Init) {
  AddressType address_type = GetParam();
  uint8_t tab_func = builder.AddTable(kWasmFuncRef, address_type);
  uint8_t elem_seg = builder.AddPassiveElementSegment(wasm::kWasmFuncRef);

  Validate(
      is_table64(), TestSignatures::v_v(),
      {WASM_TABLE_INIT(tab_func, elem_seg, WASM_ZERO64, WASM_ZERO, WASM_ZERO)});
}

TEST_P(FunctionBodyDecoderTestTable64, Table64Copy) {
  AddressType address_type = GetParam();
  uint8_t table = builder.AddTable(wasm::kWasmVoid, address_type);

  Validate(
      is_table64(), TestSignatures::v_v(),
      {WASM_TABLE_COPY(table, table, WASM_ZERO64, WASM_ZERO64, WASM_ZERO64)});
}

TEST_P(FunctionBodyDecoderTestTable64, Table64CopyDifferentTypes) {
  AddressType address_type = GetParam();
  AddressType other_table_type =
      is_table64() ? AddressType::kI32 : AddressType::kI64;
  uint8_t table = builder.AddTable(wasm::kWasmVoid, address_type);
  uint8_t other_table = builder.AddTable(wasm::kWasmVoid, other_table_type);

  // Copy from `table` to `other_table` with types i32/i64/i32. Valid if `table`
  // is table64 (and hence `other_table` is table32).
  Validate(
      is_table64(), TestSignatures::v_v(),
      {WASM_TABLE_COPY(other_table, table, WASM_ZERO, WASM_ZERO64, WASM_ZERO)},
      kAppendEnd);
  // Copy from `table` to `other_table` with types i64/i32/i32. Valid if `table`
  // is table32 (and hence `other_table` is table64).
  Validate(
      is_table32(), TestSignatures::v_v(),
      {WASM_TABLE_COPY(other_table, table, WASM_ZERO64, WASM_ZERO, WASM_ZERO)},
      kAppendEnd);
  // Passing the size as i64 is always invalid because one table is always 32
  // bit.
  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_TABLE_COPY(other_table, table, WASM_ZERO, WASM_ZERO64,
                       WASM_ZERO64)},
      kAppendEnd,
      is_table64()
          ? "table.copy[2] expected type i32, found i64.const of type i64"
          : "table.copy[0] expected type i64, found i32.const of type i32");
  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_TABLE_COPY(other_table, table, WASM_ZERO64, WASM_ZERO,
                       WASM_ZERO64)},
      kAppendEnd,
      is_table32()
          ? "table.copy[2] expected type i32, found i64.const of type i64"
          : "table.copy[0] expected type i32, found i64.const of type i64");
}

/*******************************************************************************
 * WasmFx
 ******************************************************************************/

TEST_F(FunctionBodyDecoderTest, WasmContNew) {
  WASM_FEATURE_SCOPE(wasmfx);
  ModuleTypeIndex cont_index = builder.AddCont(TestSignatures::i_i());
  ModuleTypeIndex sig_index = builder.AddSignature(TestSignatures::i_i());
  ModuleTypeIndex void_index = builder.AddSignature(TestSignatures::v_v());
  uint8_t func_index = builder.AddFunction(sig_index);
  uint8_t bad_func_index = builder.AddFunction(void_index);

  ExpectValidates(TestSignatures::v_v(),
                  {WASM_REF_FUNC(func_index), WASM_CONT_NEW(ToByte(cont_index)),
                   WASM_DROP});

  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_REF_FUNC(func_index), WASM_CONT_NEW(ToByte(sig_index)), WASM_DROP},
      kAppendEnd, "invalid cont index: 2");
  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_REF_FUNC(bad_func_index), WASM_CONT_NEW(ToByte(cont_index)),
       WASM_DROP},
      kAppendEnd,
      "cont.new[0] expected type (ref null 0), found ref.func of type (ref 3)");
}

TEST_F(FunctionBodyDecoderTest, WasmContBind) {
  WASM_FEATURE_SCOPE(wasmfx);
  ModuleTypeIndex i_di_cont = builder.AddCont(TestSignatures::i_di());
  ModuleTypeIndex i_i_cont = builder.AddCont(TestSignatures::i_i());
  ModuleTypeIndex i_di_sig = builder.AddSignature(TestSignatures::i_di());
  uint8_t i_di_func = builder.AddFunction(i_di_sig);

  ExpectValidates(
      TestSignatures::v_v(),
      {WASM_F64(42.0), WASM_REF_FUNC(i_di_func),
       WASM_CONT_NEW(ToByte(i_di_cont)),
       WASM_CONT_BIND(ToByte(i_di_cont), ToByte(i_i_cont)), WASM_DROP});

  ExpectValidates(
      TestSignatures::v_v(),
      {WASM_REF_FUNC(i_di_func), WASM_CONT_NEW(ToByte(i_di_cont)),
       WASM_CONT_BIND(ToByte(i_di_cont), ToByte(i_di_cont)), WASM_DROP});
}

TEST_F(FunctionBodyDecoderTest, WasmContBindNegative) {
  WASM_FEATURE_SCOPE(wasmfx);
  ModuleTypeIndex i_di_cont = builder.AddCont(TestSignatures::i_di());
  ModuleTypeIndex i_i_cont = builder.AddCont(TestSignatures::i_i());
  ModuleTypeIndex d_i_cont = builder.AddCont(TestSignatures::d_i());
  ModuleTypeIndex i_d_cont = builder.AddCont(TestSignatures::i_d());
  ModuleTypeIndex i_di_sig = builder.AddSignature(TestSignatures::i_di());
  uint8_t i_di_func = builder.AddFunction(i_di_sig);

  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_REF_FUNC(i_di_func), WASM_CONT_NEW(ToByte(i_di_cont)),
       WASM_CONT_BIND(ToByte(i_i_cont), ToByte(i_di_cont)), WASM_DROP},
      kAppendEnd, "source cont type 3 has fewer parameters than target 1");

  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_I32V(42.0), WASM_REF_FUNC(i_di_func),
       WASM_CONT_NEW(ToByte(i_di_cont)),
       WASM_CONT_BIND(ToByte(i_di_cont), ToByte(i_i_cont)), WASM_DROP},
      kAppendEnd, "expected type f64, found i32.const of type i32");

  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_F64(42.0), WASM_REF_FUNC(i_di_func),
       WASM_CONT_NEW(ToByte(i_di_cont)),
       WASM_CONT_BIND(ToByte(i_di_cont), ToByte(d_i_cont)), WASM_DROP},
      kAppendEnd, "expecting returns of 1 to match returns of 5");

  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_F64(42.0), WASM_REF_FUNC(i_di_func),
       WASM_CONT_NEW(ToByte(i_di_cont)),
       WASM_CONT_BIND(ToByte(i_di_cont), ToByte(i_d_cont)), WASM_DROP},
      kAppendEnd,
      "parameters of new continuation 7 should be subtypes of parameters of "
      "input continuation 1");
}

TEST_F(FunctionBodyDecoderTest, WasmResume) {
  WASM_FEATURE_SCOPE(wasmfx);
  ModuleTypeIndex cont_i_i_index = builder.AddCont(TestSignatures::i_i());
  ModuleTypeIndex cont_i_v_index = builder.AddCont(TestSignatures::i_v());
  ModuleTypeIndex sig_index = builder.AddSignature(TestSignatures::i_i());
  // sig1: [] -> [ref $ct] where $ct : cont [] -> [i32]
  FunctionSig* sig1 = FunctionSig::Build(
      zone(),
      {ValueType::Ref(cont_i_v_index, SharedFlag{false}, RefTypeKind::kCont)},
      {});
  ModuleTypeIndex sig1_index = builder.AddSignature(sig1);
  // sig2: [] -> [i32, ref null $ct] where $ct : cont [i32] -> [i32]
  FunctionSig* sig2 = FunctionSig::Build(
      zone(),
      {kWasmI32,
       ValueType::Ref(cont_i_i_index, SharedFlag{false}, RefTypeKind::kCont)},
      {});
  ModuleTypeIndex sig2_index = builder.AddSignature(sig2);
  uint8_t func_index = builder.AddFunction(sig_index);

  uint8_t tag_v_v = builder.AddTag(TestSignatures::v_v());
  uint8_t tag_i_v = builder.AddTag(TestSignatures::i_v());
  uint8_t tag_i_i = builder.AddTag(TestSignatures::i_i());

  ExpectValidates(TestSignatures::v_v(),
                  {WASM_I32V(42), WASM_REF_FUNC(func_index),
                   WASM_CONT_NEW(ToByte(cont_i_i_index)),
                   WASM_RESUME(ToByte(cont_i_i_index), 0), WASM_DROP});

  ExpectValidates(
      TestSignatures::v_v(),
      {WASM_BLOCK_X(
           sig2_index, WASM_I32V(43), WASM_REF_FUNC(func_index),
           WASM_CONT_NEW(ToByte(cont_i_i_index)),
           WASM_RESUME(ToByte(cont_i_i_index), 1, WASM_ON_TAG(tag_i_i, 0)),
           WASM_RETURN0),
       WASM_DROP, WASM_DROP});

  ExpectValidates(
      TestSignatures::v_v(),
      {WASM_BLOCK_X(
           sig1_index,
           WASM_BLOCK_X(
               sig2_index, WASM_I32V(43), WASM_REF_FUNC(func_index),
               WASM_CONT_NEW(ToByte(cont_i_i_index)),
               WASM_RESUME(ToByte(cont_i_i_index), 2, WASM_ON_TAG(tag_i_i, 0),
                           WASM_ON_TAG(tag_v_v, 1)),
               WASM_RETURN0),
           WASM_DROP, WASM_DROP, WASM_RETURN0),
       WASM_DROP, WASM_RETURN0});

  ExpectValidates(
      TestSignatures::v_v(),
      {WASM_BLOCK_X(
           sig2_index, WASM_I32V(43), WASM_REF_FUNC(func_index),
           WASM_CONT_NEW(ToByte(cont_i_i_index)),
           WASM_RESUME(ToByte(cont_i_i_index), 2, WASM_ON_TAG(tag_i_i, 0),
                       WASM_SWITCH_TAG(tag_i_v)),
           WASM_RETURN0),
       WASM_DROP, WASM_DROP});
}

TEST_F(FunctionBodyDecoderTest, WasmResumeNegative) {
  WASM_FEATURE_SCOPE(wasmfx);
  ModuleTypeIndex cont_index = builder.AddCont(TestSignatures::i_i());
  ModuleTypeIndex cont_index_bad_return =
      builder.AddCont(TestSignatures::f_v());
  ModuleTypeIndex sig_index = builder.AddSignature(TestSignatures::i_i());
  // sig1: [] -> [ref $ct] where $ct : cont [i32] -> [i32]
  FunctionSig* sig1 = FunctionSig::Build(
      zone(),
      {ValueType::Ref(cont_index, SharedFlag{false}, RefTypeKind::kCont)}, {});
  ModuleTypeIndex sig1_index = builder.AddSignature(sig1);
  // sig2: [] -> [f64, ref $ct] where $ct : cont [i32] -> [i32]
  FunctionSig* sig2 = FunctionSig::Build(
      zone(),
      {kWasmF64,
       ValueType::Ref(cont_index, SharedFlag{false}, RefTypeKind::kCont)},
      {});
  ModuleTypeIndex sig2_index = builder.AddSignature(sig2);
  // sig3: [] -> [ref $ct] where $ct : cont [] -> [f32]
  FunctionSig* sig3 = FunctionSig::Build(
      zone(),
      {ValueType::Ref(cont_index_bad_return, SharedFlag{false},
                      RefTypeKind::kCont)},
      {});
  ModuleTypeIndex sig3_index = builder.AddSignature(sig3);
  uint8_t func_index = builder.AddFunction(sig_index);

  uint8_t tag_i_i = builder.AddTag(TestSignatures::i_i());
  uint8_t tag_v_v = builder.AddTag(TestSignatures::v_v());

  ExpectFailure(TestSignatures::v_v(),
                {WASM_I32V(42), WASM_REF_FUNC(func_index),
                 WASM_CONT_NEW(ToByte(cont_index)),
                 WASM_RESUME(ToByte(cont_index), 1), WASM_DROP},
                kAppendEnd, "Invalid tag index");

  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_BLOCK(WASM_I32V(43), WASM_REF_FUNC(func_index),
                  WASM_CONT_NEW(ToByte(cont_index)),
                  WASM_RESUME(ToByte(cont_index), 1, WASM_ON_TAG(tag_i_i, 0)),
                  WASM_RETURN0),
       WASM_DROP},
      kAppendEnd,
      "expected (ref null? cont) as last return type of target block"
      " for handler 0, no return type found");

  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_BLOCK_X(sig1_index, WASM_I32V(0), WASM_REF_FUNC(func_index),
                    WASM_CONT_NEW(ToByte(cont_index)),
                    WASM_RESUME(ToByte(cont_index), 1, WASM_ON_TAG(tag_v_v, 0)),
                    WASM_RETURN0),
       WASM_DROP},
      kAppendEnd,
      "Type mismatch between cont parameters and tag returns for"
      " handler 0");

  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_BLOCK_X(sig3_index, WASM_I32V(0), WASM_REF_FUNC(func_index),
                    WASM_CONT_NEW(ToByte(cont_index)),
                    WASM_RESUME(ToByte(cont_index), 1, WASM_ON_TAG(tag_v_v, 0)),
                    WASM_RETURN0),
       WASM_DROP},
      kAppendEnd,
      "Type mismatch between old and new cont returns for handler 0");

  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_BLOCK_I(WASM_I32V(43), WASM_REF_FUNC(func_index),
                    WASM_CONT_NEW(ToByte(cont_index)),
                    WASM_RESUME(ToByte(cont_index), 1, WASM_ON_TAG(tag_i_i, 0)),
                    WASM_RETURN0),
       WASM_DROP},
      kAppendEnd,
      "expected (ref null? cont) as last return type of target block"
      " for handler 0, got i32");

  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_BLOCK_X(sig1_index, WASM_I32V(43), WASM_REF_FUNC(func_index),
                    WASM_CONT_NEW(ToByte(cont_index)),
                    WASM_RESUME(ToByte(cont_index), 1, WASM_ON_TAG(tag_i_i, 0)),
                    WASM_RETURN0),
       WASM_DROP},
      kAppendEnd, "handler generates 2 operands, target block returns 1");

  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_BLOCK_X(sig2_index, WASM_I32V(43), WASM_REF_FUNC(func_index),
                    WASM_CONT_NEW(ToByte(cont_index)),
                    WASM_RESUME(ToByte(cont_index), 1, WASM_ON_TAG(tag_i_i, 0)),
                    WASM_RETURN0),
       WASM_DROP},
      kAppendEnd, "type error in branch[0] (expected f64, got i32)");

  ExpectFailure(TestSignatures::v_v(),
                {WASM_F64(42.0), WASM_REF_FUNC(func_index),
                 WASM_CONT_NEW(ToByte(cont_index)),
                 WASM_RESUME(ToByte(cont_index), 0), WASM_DROP},
                kAppendEnd,
                "resume[0] expected type i32, found f64.const of type f64");

  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_BLOCK_I(WASM_I32V(43), WASM_REF_FUNC(func_index),
                    WASM_CONT_NEW(ToByte(cont_index)),
                    WASM_RESUME(ToByte(cont_index), 1, WASM_ON_TAG(tag_i_i, 2)),
                    WASM_RETURN0),
       WASM_DROP},
      kAppendEnd, "invalid branch depth: 2");
}

TEST_F(FunctionBodyDecoderTest, WasmResumeThrow) {
  WASM_FEATURE_SCOPE(wasmfx);
  ModuleTypeIndex cont1_index = builder.AddCont(TestSignatures::i_i());
  ModuleTypeIndex cont2_index = builder.AddCont(TestSignatures::i_v());
  ModuleTypeIndex sig_index = builder.AddSignature(TestSignatures::i_i());
  // sig1: [] -> [i32, ref $ct] where $ct : cont [i32] -> [i32]
  FunctionSig* sig1 = FunctionSig::Build(
      zone(),
      {kWasmI32,
       ValueType::Ref(cont1_index, SharedFlag{false}, RefTypeKind::kCont)},
      {});
  ModuleTypeIndex sig1_index = builder.AddSignature(sig1);
  // sig2: [] -> [ref $ct] where $ct : cont [] -> [i32]
  FunctionSig* sig2 = FunctionSig::Build(
      zone(),
      {ValueType::Ref(cont2_index, SharedFlag{false}, RefTypeKind::kCont)}, {});
  ModuleTypeIndex sig2_index = builder.AddSignature(sig2);
  uint8_t ex_tag = builder.AddTag(TestSignatures::v_i());
  uint8_t func_index = builder.AddFunction(sig_index);

  uint8_t tag_v_v = builder.AddTag(TestSignatures::v_v());
  uint8_t tag_i_i = builder.AddTag(TestSignatures::i_i());
  uint8_t tag_i_v = builder.AddTag(TestSignatures::i_v());

  ExpectValidates(
      TestSignatures::v_v(),
      {WASM_I32V(42), WASM_REF_FUNC(func_index),
       WASM_CONT_NEW(ToByte(cont1_index)),
       WASM_RESUME_THROW(ToByte(cont1_index), ex_tag, 0), WASM_DROP});

  ExpectValidates(
      TestSignatures::v_v(),
      {WASM_BLOCK_X(sig1_index, WASM_I32V(43), WASM_REF_FUNC(func_index),
                    WASM_CONT_NEW(ToByte(cont1_index)),
                    WASM_RESUME_THROW(ToByte(cont1_index), ex_tag, 1,
                                      WASM_ON_TAG(tag_i_i, 0)),
                    WASM_RETURN0),
       WASM_DROP, WASM_DROP});

  ExpectValidates(
      TestSignatures::v_v(),
      {WASM_BLOCK_X(
           sig2_index,
           WASM_BLOCK_X(sig1_index, WASM_I32V(43), WASM_REF_FUNC(func_index),
                        WASM_CONT_NEW(ToByte(cont1_index)),
                        WASM_RESUME_THROW(ToByte(cont1_index), ex_tag, 2,
                                          WASM_ON_TAG(tag_i_i, 0),
                                          WASM_ON_TAG(tag_v_v, 1)),
                        WASM_RETURN0),
           WASM_DROP, WASM_DROP, WASM_RETURN0),
       WASM_DROP});

  ExpectValidates(
      TestSignatures::v_v(),
      {WASM_BLOCK_X(
           sig1_index, WASM_I32V(43), WASM_REF_FUNC(func_index),
           WASM_CONT_NEW(ToByte(cont1_index)),
           WASM_RESUME_THROW(ToByte(cont1_index), ex_tag, 2,
                             WASM_ON_TAG(tag_i_i, 0), WASM_SWITCH_TAG(tag_i_v)),
           WASM_RETURN0),
       WASM_DROP, WASM_DROP});
}

#define WASM_GEN_EXNREF(ex)                                       \
  kExprBlock, kExnRefCode, kExprTryTable, kExnRefCode, U32V_1(1), \
      CatchKind::kCatchAllRef, 0, kExprThrow, ex, kExprEnd, kExprEnd

TEST_F(FunctionBodyDecoderTest, WasmResumeThrowRef) {
  WASM_FEATURE_SCOPE(wasmfx);

  ModuleTypeIndex cont1_index = builder.AddCont(TestSignatures::i_i());
  ModuleTypeIndex cont2_index = builder.AddCont(TestSignatures::i_v());
  ModuleTypeIndex sig_index = builder.AddSignature(TestSignatures::i_i());
  // sig1: [] -> [i32, ref $ct] where $ct : cont [i32] -> [i32]
  FunctionSig* sig1 = FunctionSig::Build(
      zone(),
      {kWasmI32,
       ValueType::Ref(cont1_index, SharedFlag{false}, RefTypeKind::kCont)},
      {});
  ModuleTypeIndex sig1_index = builder.AddSignature(sig1);
  // sig2: [] -> [ref $ct] where $ct : cont [] -> [i32]
  FunctionSig* sig2 = FunctionSig::Build(
      zone(),
      {ValueType::Ref(cont2_index, SharedFlag{false}, RefTypeKind::kCont)}, {});
  ModuleTypeIndex sig2_index = builder.AddSignature(sig2);
  uint8_t func_index = builder.AddFunction(sig_index);

  uint8_t tag_v_v = builder.AddTag(TestSignatures::v_v());
  uint8_t tag_i_i = builder.AddTag(TestSignatures::i_i());

  ExpectValidates(TestSignatures::v_v(),
                  {WASM_GEN_EXNREF(tag_v_v), WASM_REF_FUNC(func_index),
                   WASM_CONT_NEW(ToByte(cont1_index)),
                   WASM_RESUME_THROW_REF(ToByte(cont1_index), 0), WASM_DROP});

  ExpectValidates(
      TestSignatures::v_v(),
      {WASM_BLOCK_X(sig1_index, WASM_I32V(43), WASM_GEN_EXNREF(tag_v_v),
                    WASM_REF_FUNC(func_index),
                    WASM_CONT_NEW(ToByte(cont1_index)),
                    WASM_RESUME_THROW_REF(ToByte(cont1_index), 1,
                                          WASM_ON_TAG(tag_i_i, 0)),
                    WASM_RETURN0),
       WASM_DROP, WASM_DROP});

  ExpectValidates(
      TestSignatures::v_v(),
      {WASM_BLOCK_X(
           sig2_index,
           WASM_BLOCK_X(sig1_index, WASM_I32V(43), WASM_GEN_EXNREF(tag_v_v),
                        WASM_REF_FUNC(func_index),
                        WASM_CONT_NEW(ToByte(cont1_index)),
                        WASM_RESUME_THROW_REF(ToByte(cont1_index), 2,
                                              WASM_ON_TAG(tag_i_i, 0),
                                              WASM_ON_TAG(tag_v_v, 1)),
                        WASM_RETURN0),
           WASM_DROP, WASM_DROP, WASM_RETURN0),
       WASM_DROP});
}

TEST_F(FunctionBodyDecoderTest, WasmResumeThrowNegative) {
  WASM_FEATURE_SCOPE(wasmfx);
  ModuleTypeIndex cont_index = builder.AddCont(TestSignatures::i_i());
  ModuleTypeIndex sig_index = builder.AddSignature(TestSignatures::i_i());
  uint8_t ex_tag = builder.AddTag(TestSignatures::v_i());
  uint8_t d_tag = builder.AddTag(TestSignatures::v_d());
  uint8_t func_index = builder.AddFunction(sig_index);
  uint8_t tag_i_i = builder.AddTag(TestSignatures::i_i());
  // sig1: [] -> [ref $ct] where $ct : cont [i32] -> [i32]
  FunctionSig* sig1 = FunctionSig::Build(
      zone(),
      {ValueType::Ref(cont_index, SharedFlag{false}, RefTypeKind::kCont)}, {});
  ModuleTypeIndex sig1_index = builder.AddSignature(sig1);
  // sig2: [] -> [f64, ref $ct] where $ct : cont [i32] -> [i32]
  FunctionSig* sig2 = FunctionSig::Build(
      zone(),
      {kWasmF64,
       ValueType::Ref(cont_index, SharedFlag{false}, RefTypeKind::kCont)},
      {});
  ModuleTypeIndex sig2_index = builder.AddSignature(sig2);

  ExpectFailure(TestSignatures::v_v(),
                {WASM_I32V(42), WASM_REF_FUNC(func_index),
                 WASM_CONT_NEW(ToByte(cont_index)),
                 WASM_RESUME_THROW(ToByte(cont_index), 10, 0), WASM_DROP},
                kAppendEnd, "Invalid tag index");

  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_BLOCK_X(sig1_index, WASM_I32V(43), WASM_REF_FUNC(func_index),
                    WASM_CONT_NEW(ToByte(cont_index)),
                    WASM_RESUME_THROW(ToByte(cont_index), tag_i_i, 1,
                                      WASM_ON_TAG(tag_i_i, 0)),
                    WASM_RETURN0),
       WASM_DROP},
      kAppendEnd, "tag signature 2 has non-void return");

  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_BLOCK_X(sig1_index, WASM_I32V(43), WASM_REF_FUNC(func_index),
                    WASM_CONT_NEW(ToByte(cont_index)),
                    WASM_RESUME_THROW(ToByte(cont_index), ex_tag, 1,
                                      WASM_ON_TAG(tag_i_i, 0)),
                    WASM_RETURN0),
       WASM_DROP},
      kAppendEnd, "handler generates 2 operands, target block returns 1");

  ExpectFailure(TestSignatures::v_v(),
                {WASM_I32V(42.0), WASM_REF_FUNC(func_index),
                 WASM_CONT_NEW(ToByte(cont_index)),
                 WASM_RESUME_THROW(ToByte(cont_index), d_tag, 0), WASM_DROP},
                kAppendEnd, "expected type f64, found i32.const of type i32");

  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_BLOCK_X(sig2_index, WASM_I32V(43), WASM_REF_FUNC(func_index),
                    WASM_CONT_NEW(ToByte(cont_index)),
                    WASM_RESUME_THROW(ToByte(cont_index), ex_tag, 1,
                                      WASM_ON_TAG(tag_i_i, 0)),
                    WASM_RETURN0),
       WASM_DROP},
      kAppendEnd, "type error in branch[0] (expected f64, got i32)");

  ExpectFailure(TestSignatures::v_v(),
                {WASM_BLOCK_I(WASM_I32V(43), WASM_REF_FUNC(func_index),
                              WASM_CONT_NEW(ToByte(cont_index)),
                              WASM_RESUME_THROW(ToByte(cont_index), ex_tag, 1,
                                                WASM_ON_TAG(tag_i_i, 2)),
                              WASM_RETURN0),
                 WASM_DROP},
                kAppendEnd, "invalid branch depth: 2");
}

TEST_F(FunctionBodyDecoderTest, WasmResumeThrowRefNegative) {
  WASM_FEATURE_SCOPE(wasmfx);

  ModuleTypeIndex cont_index = builder.AddCont(TestSignatures::i_i());
  ModuleTypeIndex sig_index = builder.AddSignature(TestSignatures::i_i());
  uint8_t vd_tag = builder.AddTag(TestSignatures::v_v());
  uint8_t func_index = builder.AddFunction(sig_index);
  uint8_t tag_i_i = builder.AddTag(TestSignatures::i_i());
  // sig1: [] -> [ref $ct] where $ct : cont [i32] -> [i32]
  FunctionSig* sig1 = FunctionSig::Build(
      zone(),
      {ValueType::Ref(cont_index, SharedFlag{false}, RefTypeKind::kCont)}, {});
  ModuleTypeIndex sig1_index = builder.AddSignature(sig1);

  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_BLOCK_X(sig1_index, WASM_I32V(43), WASM_GEN_EXNREF(vd_tag),
                    WASM_REF_FUNC(func_index),
                    WASM_CONT_NEW(ToByte(cont_index)),
                    WASM_RESUME_THROW_REF(ToByte(cont_index), 1,
                                          WASM_ON_TAG(tag_i_i, 0)),
                    WASM_RETURN0),
       WASM_DROP},
      kAppendEnd, "handler generates 2 operands, target block returns 1");

  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_BLOCK_X(sig1_index, WASM_I32V(43), WASM_REF_FUNC(func_index),
                    WASM_CONT_NEW(ToByte(cont_index)), WASM_GEN_EXNREF(vd_tag),
                    WASM_RESUME_THROW_REF(ToByte(cont_index), 1,
                                          WASM_ON_TAG(tag_i_i, 0)),
                    WASM_RETURN0),
       WASM_DROP},
      kAppendEnd, "expected type (ref null 1), found block of type exnref");
}

TEST_F(FunctionBodyDecoderTest, WasmSuspend) {
  WASM_FEATURE_SCOPE(wasmfx);

  uint8_t tag_v_v = builder.AddTag(TestSignatures::v_v());
  uint8_t tag_i_i = builder.AddTag(TestSignatures::i_i());

  ExpectValidates(TestSignatures::v_v(),
                  {WASM_I32V(42), WASM_SUSPEND(tag_i_i), WASM_DROP});
  ExpectValidates(TestSignatures::v_v(),
                  {WASM_I32V(42), WASM_SUSPEND(tag_v_v), WASM_DROP});
  ExpectValidates(TestSignatures::v_v(), {WASM_SUSPEND(tag_v_v)});

  ExpectFailure(TestSignatures::v_v(),
                {WASM_I32V(42), WASM_SUSPEND(12), WASM_DROP}, kAppendEnd,
                "Invalid tag index: 12");
  ExpectFailure(
      TestSignatures::v_v(), {WASM_SUSPEND(tag_i_i), WASM_DROP}, kAppendEnd,
      "not enough arguments on the stack for suspend (need 1, got 0)");
  ExpectFailure(TestSignatures::v_v(), {WASM_I32V(42), WASM_SUSPEND(tag_i_i)},
                kAppendEnd,
                "expected 0 elements on the stack for fallthru, found 1");
  ExpectFailure(TestSignatures::v_v(), {WASM_F64(42.0), WASM_SUSPEND(tag_i_i)},
                kAppendEnd,
                "suspend[0] expected type i32, found f64.const of type f64");
}

TEST_F(FunctionBodyDecoderTest, WasmSwitch) {
  WASM_FEATURE_SCOPE(wasmfx);

  TestModuleBuilder builder;
  uint8_t tag_d_v = builder.AddTag(TestSignatures::d_v());
  ModuleTypeIndex ct2_index = builder.AddCont(TestSignatures::d_ii());

  FunctionSig* ct1_sig = FunctionSig::Build(
      zone(), {kWasmF64},
      {kWasmI32,
       ValueType::RefNull(ct2_index, SharedFlag{false}, RefTypeKind::kCont)});

  ModuleTypeIndex ct1_index = builder.AddCont(ct1_sig);

  uint8_t func_index = builder.AddFunction(ct1_sig);

  module = builder.module();

  ExpectValidates(
      TestSignatures::v_v(),
      {WASM_I32V(42), WASM_REF_FUNC(func_index),
       WASM_CONT_NEW(ToByte(ct1_index)),
       WASM_SWITCH(ToByte(ct1_index), tag_d_v), WASM_DROP, WASM_DROP});
}

TEST_F(FunctionBodyDecoderTest, WasmSwitchNegative) {
  WASM_FEATURE_SCOPE(wasmfx);

  TestModuleBuilder builder;
  uint8_t tag_d_v = builder.AddTag(TestSignatures::d_v());
  uint8_t tag_i_v = builder.AddTag(TestSignatures::i_v());
  uint8_t tag_f_v = builder.AddTag(TestSignatures::f_v());
  ModuleTypeIndex ct2_index = builder.AddCont(TestSignatures::d_ii());

  FunctionSig* ct1_sig = FunctionSig::Build(
      zone(), {kWasmF64},
      {kWasmI32,
       ValueType::RefNull(ct2_index, SharedFlag{false}, RefTypeKind::kCont)});

  ModuleTypeIndex ct1_index = builder.AddCont(ct1_sig);
  ModuleTypeIndex ct3_index = builder.AddCont(FunctionSig::Build(
      zone(), {kWasmI32},
      {kWasmI32,
       ValueType::RefNull(ct1_index, SharedFlag{false}, RefTypeKind::kCont)}));
  uint8_t func_index = builder.AddFunction(ct1_sig);

  module = builder.module();

  ExpectFailure(TestSignatures::v_v(),
                {WASM_F64(42.0), WASM_REF_FUNC(func_index),
                 WASM_CONT_NEW(ToByte(ct1_index)),
                 WASM_SWITCH(ToByte(ct1_index), tag_d_v), WASM_DROP, WASM_DROP},
                kAppendEnd, "switch[0] expected type i32, found f64.const");

  ExpectFailure(TestSignatures::v_v(),
                {WASM_I32V(42), WASM_REF_FUNC(func_index),
                 WASM_CONT_NEW(ToByte(ct1_index)),
                 WASM_SWITCH(ToByte(ct2_index), tag_d_v), WASM_DROP, WASM_DROP},
                kAppendEnd,
                "expecting a (ref null? cont) as last parameter of type 4");

  ExpectFailure(TestSignatures::v_v(),
                {WASM_I32V(42), WASM_REF_FUNC(func_index),
                 WASM_CONT_NEW(ToByte(ct1_index)),
                 WASM_SWITCH(ToByte(ct1_index), tag_i_v), WASM_DROP, WASM_DROP},
                kAppendEnd, "return(s) from continuation 6 do not match tag 1");

  ExpectFailure(TestSignatures::v_v(),
                {WASM_I32V(42), WASM_REF_FUNC(func_index),
                 WASM_CONT_NEW(ToByte(ct1_index)),
                 WASM_SWITCH(ToByte(ct3_index), tag_d_v), WASM_DROP, WASM_DROP},
                kAppendEnd, "return(s) from continuation 8 do not match tag 0");

  ExpectFailure(TestSignatures::v_v(),
                {WASM_I32V(42), WASM_REF_FUNC(func_index),
                 WASM_CONT_NEW(ToByte(ct1_index)),
                 WASM_SWITCH(ToByte(ct3_index), tag_f_v), WASM_DROP, WASM_DROP},
                kAppendEnd, "return(s) from continuation 8 do not match tag 2");

  ExpectFailure(TestSignatures::v_v(),
                {WASM_I32V(42), WASM_REF_FUNC(func_index),
                 WASM_CONT_NEW(ToByte(ct1_index)),
                 WASM_SWITCH(ToByte(ct3_index), tag_i_v), WASM_DROP, WASM_DROP},
                kAppendEnd,
                "tag 1's return types should be a subtype of return "
                "continuation 6's return types");
}

TEST_F(FunctionBodyDecoderTest, WasmNoWasmFx) {
  ModuleTypeIndex cont_index = builder.AddCont(TestSignatures::i_i());
  ModuleTypeIndex sig_index = builder.AddSignature(TestSignatures::i_i());
  uint8_t func_index = builder.AddFunction(sig_index);
  uint8_t tag_i_i = builder.AddTag(TestSignatures::i_i());

  ExpectFailure(TestSignatures::v_v(),
                {WASM_I32V(42), WASM_REF_FUNC(func_index),
                 WASM_CONT_NEW(ToByte(cont_index)),
                 WASM_RESUME(ToByte(cont_index), 0), WASM_DROP},
                kAppendEnd, "Invalid opcode 0xe0 (enable with --wasm-wasmfx)");

  ExpectFailure(TestSignatures::v_v(),
                {WASM_RESUME(ToByte(cont_index), 0), WASM_DROP}, kAppendEnd,
                "Invalid opcode 0xe3 (enable with --wasm-wasmfx)");

  ExpectFailure(TestSignatures::v_v(),
                {WASM_RESUME_THROW_REF(ToByte(cont_index), 0), WASM_DROP},
                kAppendEnd, "Invalid opcode 0xe5 (enable with --wasm-wasmfx)");

  ExpectFailure(
      TestSignatures::v_v(),
      {WASM_SWITCH(ToByte(cont_index), tag_i_i), WASM_DROP, WASM_DROP},
      kAppendEnd, "Invalid opcode 0xe6 (enable with --wasm-wasmfx)");
}

/*******************************************************************************
 * Shared everything threads.
 ******************************************************************************/
using TestAtomicParamT = std::tuple<ValueType, bool /*mutability*/, SharedFlag>;

class FunctionBodyDecoderTestAtomicInvalid
    : public FunctionBodyDecoderTestBase<WithDefaultPlatformMixin<
          ::testing::TestWithParam<TestAtomicParamT>>> {};

std::string PrintAtomicGetInvalidParams(
    ::testing::TestParamInfo<TestAtomicParamT> info) {
  const auto [element_type, mutability, shared] = info.param;
  std::string elem_type_name = element_type.is_ref()
                                   ? element_type.generic_heaptype_name()
                                   : element_type.name();
  std::replace(elem_type_name.begin(), elem_type_name.end(), ' ', '_');
  return std::string(mutability ? "mutable_" : "immutable_") +
         (shared ? "shared_" : "unshared_") + elem_type_name;
}

INSTANTIATE_TEST_SUITE_P(
    SharedAtomicsTest, FunctionBodyDecoderTestAtomicInvalid,
    ::testing::Combine(
        ::testing::Values(kWasmF32, kWasmF64, kWasmS128, kWasmI8, kWasmI16,
                          IndependentHeapType{GenericKind::kExtern, kNullable,
                                              SharedFlag{true}},
                          IndependentHeapType{GenericKind::kFunc, kNullable,
                                              SharedFlag{true}},
                          IndependentHeapType{GenericKind::kNoCont, kNullable,
                                              SharedFlag{true}},
                          IndependentHeapType{GenericKind::kExn, kNonNullable,
                                              SharedFlag{true}}),
        ::testing::Values(true, false), ::testing::Values(true, false)),
    PrintAtomicGetInvalidParams);

TEST_P(FunctionBodyDecoderTestAtomicInvalid, Struct) {
  WASM_FEATURE_SCOPE(shared);
  const auto [element_type, mutability, shared] = GetParam();
  HeapType struct_heaptype =
      builder.AddStruct({F(element_type, mutability)}, kNoSuperType, shared);
  ModuleTypeIndex struct_type_index = struct_heaptype.ref_index();
  ValueType struct_type = ValueType::Ref(struct_heaptype);
  WasmModuleSignatureStorage* storage = &builder.module()->signature_storage;
  FunctionSig* sig_get =
      FunctionSig::Build(storage, {element_type.Unpacked()}, {struct_type});
  FunctionSig* sig_set =
      FunctionSig::Build(storage, {}, {struct_type, element_type.Unpacked()});

  ExpectFailure(
      sig_get,
      {WASM_STRUCT_ATOMIC_GET(0, struct_type_index, 0, WASM_LOCAL_GET(0))},
      kAppendEnd, "struct.atomic.get: Field 0 of type 0 has invalid type");
  if (mutability) {
    const bool set_is_valid =
        element_type == kWasmI8 || element_type == kWasmI16;
    Validate(set_is_valid, sig_set,
             {WASM_STRUCT_ATOMIC_SET(0, struct_type_index, 0, WASM_LOCAL_GET(0),
                                     WASM_LOCAL_GET(1))},
             kAppendEnd,
             "struct.atomic.set: Field 0 of type 0 has invalid type");
  } else {
    ExpectFailure(
        sig_set,
        {WASM_STRUCT_ATOMIC_SET(0, struct_type_index, 0, WASM_LOCAL_GET(0),
                                WASM_LOCAL_GET(1))},
        kAppendEnd, "struct.atomic.set: Field 0 of type 0 is immutable");
  }
}

TEST_P(FunctionBodyDecoderTestAtomicInvalid, Array) {
  WASM_FEATURE_SCOPE(shared);
  const auto [element_type, mutability, shared] = GetParam();
  HeapType array_heaptype = builder.AddArray(element_type, mutability, shared);
  ModuleTypeIndex array_type_index = array_heaptype.ref_index();
  ValueType array_type = ValueType::Ref(array_heaptype);
  WasmModuleSignatureStorage* storage = &builder.module()->signature_storage;

  FunctionSig* sig_get = FunctionSig::Build(storage, {element_type.Unpacked()},
                                            {array_type, kWasmI32});
  FunctionSig* sig_set = FunctionSig::Build(
      storage, {}, {array_type, kWasmI32, element_type.Unpacked()});
  ExpectFailure(sig_get,
                {WASM_ARRAY_ATOMIC_GET(0, array_type_index, WASM_LOCAL_GET(0),
                                       WASM_LOCAL_GET(1))},
                kAppendEnd,
                "array.atomic.get: Array 0 has invalid element type");

  if (mutability) {
    const bool set_is_valid =
        element_type == kWasmI8 || element_type == kWasmI16;
    Validate(set_is_valid, sig_set,
             {WASM_ARRAY_ATOMIC_SET(0, array_type_index, WASM_LOCAL_GET(0),
                                    WASM_LOCAL_GET(1), WASM_LOCAL_GET(2))},
             kAppendEnd, "Array type 0 has invalid type");
  } else {
    ExpectFailure(sig_set,
                  {WASM_ARRAY_ATOMIC_SET(0, array_type_index, WASM_LOCAL_GET(0),
                                         WASM_LOCAL_GET(1), WASM_LOCAL_GET(2))},
                  kAppendEnd, "Array type 0 is immutable");
  }
}

class FunctionBodyDecoderTestAtomicInvalidPacked
    : public FunctionBodyDecoderTestBase<WithDefaultPlatformMixin<
          ::testing::TestWithParam<std::tuple<ValueType, SharedFlag>>>> {};

std::string PrintAtomicGetPackedInvalidParams(
    ::testing::TestParamInfo<std::tuple<ValueType, SharedFlag>> info) {
  const auto [element_type, shared] = info.param;
  std::string elem_type_name = element_type.is_ref()
                                   ? element_type.generic_heaptype_name()
                                   : element_type.name();
  std::replace(elem_type_name.begin(), elem_type_name.end(), ' ', '_');
  return (shared ? "shared_" : "unshared_") + elem_type_name;
}

INSTANTIATE_TEST_SUITE_P(
    SharedAtomicsTest, FunctionBodyDecoderTestAtomicInvalidPacked,
    ::testing::Combine(
        ::testing::Values(kWasmF32, kWasmF64, kWasmS128, kWasmI32, kWasmI64,
                          IndependentHeapType{GenericKind::kAny, kNullable,
                                              SharedFlag{true}},
                          IndependentHeapType{GenericKind::kExtern, kNullable,
                                              SharedFlag{true}},
                          IndependentHeapType{GenericKind::kFunc, kNullable,
                                              SharedFlag{true}},
                          IndependentHeapType{GenericKind::kNoCont, kNullable,
                                              SharedFlag{true}},
                          IndependentHeapType{GenericKind::kExn, kNonNullable,
                                              SharedFlag{true}},
                          IndependentHeapType{GenericKind::kI31, kNullable,
                                              SharedFlag{true}}),
        ::testing::Values(SharedFlag{true}, SharedFlag{false})),
    PrintAtomicGetPackedInvalidParams);

TEST_P(FunctionBodyDecoderTestAtomicInvalidPacked, Struct) {
  WASM_FEATURE_SCOPE(shared);
  ValueType element_type = std::get<0>(GetParam());
  const SharedFlag shared = std::get<1>(GetParam());
  HeapType struct_heaptype =
      builder.AddStruct({F(element_type, true)}, kNoSuperType, shared);
  ModuleTypeIndex struct_type_index = struct_heaptype.ref_index();
  ValueType struct_type = ValueType::Ref(struct_heaptype);
  WasmModuleSignatureStorage* storage = &builder.module()->signature_storage;
  FunctionSig* sig_get =
      FunctionSig::Build(storage, {element_type.Unpacked()}, {struct_type});

  ExpectFailure(
      sig_get,
      {WASM_STRUCT_ATOMIC_GET_S(0, struct_type_index, 0, WASM_LOCAL_GET(0))},
      kAppendEnd, "struct.atomic.get_s: Field 0 of type 0 has type");
  ExpectFailure(
      sig_get,
      {WASM_STRUCT_ATOMIC_GET_U(0, struct_type_index, 0, WASM_LOCAL_GET(0))},
      kAppendEnd, "struct.atomic.get_u: Field 0 of type 0 has type");
}

TEST_P(FunctionBodyDecoderTestAtomicInvalidPacked, Array) {
  WASM_FEATURE_SCOPE(shared);
  ValueType element_type = std::get<0>(GetParam());
  const SharedFlag shared = std::get<1>(GetParam());
  HeapType array_heaptype = builder.AddArray(element_type, true, shared);
  ModuleTypeIndex array_type_index = array_heaptype.ref_index();
  ValueType array_type = ValueType::Ref(array_heaptype);
  WasmModuleSignatureStorage* storage = &builder.module()->signature_storage;

  FunctionSig* sig_get = FunctionSig::Build(storage, {element_type.Unpacked()},
                                            {array_type, kWasmI32});

  ExpectFailure(sig_get,
                {WASM_ARRAY_ATOMIC_GET_S(0, array_type_index, WASM_LOCAL_GET(0),
                                         WASM_LOCAL_GET(1))},
                kAppendEnd, "array.atomic.get_s: Array type 0 has type");
  ExpectFailure(sig_get,
                {WASM_ARRAY_ATOMIC_GET_U(0, array_type_index, WASM_LOCAL_GET(0),
                                         WASM_LOCAL_GET(1))},
                kAppendEnd, "array.atomic.get_u: Array type 0 has type");
}

class FunctionBodyDecoderTestAtomicRMWInvalid
    : public FunctionBodyDecoderTestBase<WithDefaultPlatformMixin<
          ::testing::TestWithParam<TestAtomicParamT>>> {};

INSTANTIATE_TEST_SUITE_P(
    SharedAtomicsTest, FunctionBodyDecoderTestAtomicRMWInvalid,
    ::testing::Combine(
        ::testing::Values(
            kWasmF32, kWasmF64, kWasmS128, kWasmI8, kWasmI16,
            IndependentHeapType{GenericKind::kExtern, kNullable,
                                SharedFlag{true}},
            IndependentHeapType{GenericKind::kEq, kNonNullable,
                                SharedFlag{true}},
            IndependentHeapType{GenericKind::kAny, kNullable, SharedFlag{true}},
            IndependentHeapType{GenericKind::kFunc, kNullable,
                                SharedFlag{true}},
            IndependentHeapType{GenericKind::kNoCont, kNullable,
                                SharedFlag{true}},
            IndependentHeapType{GenericKind::kExn, kNullable, SharedFlag{true}},
            IndependentHeapType{GenericKind::kI31, kNullable,
                                SharedFlag{true}}),
        ::testing::Values(true, false), ::testing::Values(true, false)),
    PrintAtomicGetInvalidParams);

TEST_P(FunctionBodyDecoderTestAtomicRMWInvalid, Struct) {
  WASM_FEATURE_SCOPE(shared);
  const auto [element_type, mutability, shared] = GetParam();
  HeapType struct_heaptype =
      builder.AddStruct({F(element_type, mutability)}, kNoSuperType, shared);
  ModuleTypeIndex struct_type_index = struct_heaptype.ref_index();
  ValueType struct_type = ValueType::Ref(struct_heaptype);
  WasmModuleSignatureStorage* storage = &builder.module()->signature_storage;

  const FunctionSig* sig =
      FunctionSig::Build(storage, {element_type.Unpacked()},
                         {struct_type, element_type.Unpacked()});
  const FunctionSig* sig_cmpxchg = FunctionSig::Build(
      storage, {element_type.Unpacked()},
      {struct_type, element_type.Unpacked(), element_type.Unpacked()});

  const char* error_msg = mutability ? "Field 0 of type 0 has invalid type"
                                     : "Field 0 of type 0 is immutable";
  ExpectFailure(sig,
                {WASM_STRUCT_ATOMIC_ADD(0, struct_type_index, 0,
                                        WASM_LOCAL_GET(0), WASM_LOCAL_GET(1))},
                kAppendEnd, error_msg);
  ExpectFailure(sig,
                {WASM_STRUCT_ATOMIC_SUB(0, struct_type_index, 0,
                                        WASM_LOCAL_GET(0), WASM_LOCAL_GET(1))},
                kAppendEnd, error_msg);
  ExpectFailure(sig,
                {WASM_STRUCT_ATOMIC_AND(0, struct_type_index, 0,
                                        WASM_LOCAL_GET(0), WASM_LOCAL_GET(1))},
                kAppendEnd, error_msg);
  ExpectFailure(sig,
                {WASM_STRUCT_ATOMIC_OR(0, struct_type_index, 0,
                                       WASM_LOCAL_GET(0), WASM_LOCAL_GET(1))},
                kAppendEnd, error_msg);
  ExpectFailure(sig,
                {WASM_STRUCT_ATOMIC_XOR(0, struct_type_index, 0,
                                        WASM_LOCAL_GET(0), WASM_LOCAL_GET(1))},
                kAppendEnd, error_msg);
  const bool exchange_valid =
      IsSubtypeOf(element_type.AsNonShared(), kWasmAnyRef, builder.module()) &&
      mutability;
  Validate(exchange_valid, sig,
           {WASM_STRUCT_ATOMIC_EXCHANGE(0, struct_type_index, 0,
                                        WASM_LOCAL_GET(0), WASM_LOCAL_GET(1))},
           kAppendEnd, error_msg);
  const bool compare_exchange_valid =
      IsSubtypeOf(element_type.AsNonShared(), kWasmEqRef, builder.module()) &&
      mutability;
  Validate(compare_exchange_valid, sig_cmpxchg,
           {WASM_STRUCT_ATOMIC_COMPARE_EXCHANGE(
               0, struct_type_index, 0, WASM_LOCAL_GET(0), WASM_LOCAL_GET(1),
               WASM_LOCAL_GET(2))},
           kAppendEnd, error_msg);
}

TEST_P(FunctionBodyDecoderTestAtomicRMWInvalid, Array) {
  WASM_FEATURE_SCOPE(shared);
  const auto [element_type, mutability, shared] = GetParam();
  HeapType array_heaptype = builder.AddArray(element_type, mutability, shared);
  ModuleTypeIndex array_type_index = array_heaptype.ref_index();
  ValueType array_type = ValueType::Ref(array_heaptype);
  WasmModuleSignatureStorage* storage = &builder.module()->signature_storage;

  const FunctionSig* sig =
      FunctionSig::Build(storage, {element_type.Unpacked()},
                         {array_type, kWasmI32, element_type.Unpacked()});
  const FunctionSig* sig_cmpxchg = FunctionSig::Build(
      storage, {element_type.Unpacked()},
      {array_type, kWasmI32, element_type.Unpacked(), element_type.Unpacked()});

  const char* error_msg = mutability ? "Array type 0 has invalid type"
                                     : "Array type 0 is immutable";
  ExpectFailure(sig,
                {WASM_ARRAY_ATOMIC_ADD(0, array_type_index, WASM_LOCAL_GET(0),
                                       WASM_LOCAL_GET(1), WASM_LOCAL_GET(2))},
                kAppendEnd, error_msg);
  ExpectFailure(sig,
                {WASM_ARRAY_ATOMIC_SUB(0, array_type_index, WASM_LOCAL_GET(0),
                                       WASM_LOCAL_GET(1), WASM_LOCAL_GET(2))},
                kAppendEnd, error_msg);
  ExpectFailure(sig,
                {WASM_ARRAY_ATOMIC_AND(0, array_type_index, WASM_LOCAL_GET(0),
                                       WASM_LOCAL_GET(1), WASM_LOCAL_GET(2))},
                kAppendEnd, error_msg);
  ExpectFailure(sig,
                {WASM_ARRAY_ATOMIC_OR(0, array_type_index, WASM_LOCAL_GET(0),
                                      WASM_LOCAL_GET(1), WASM_LOCAL_GET(2))},
                kAppendEnd, error_msg);
  ExpectFailure(sig,
                {WASM_ARRAY_ATOMIC_XOR(0, array_type_index, WASM_LOCAL_GET(0),
                                       WASM_LOCAL_GET(1), WASM_LOCAL_GET(2))},
                kAppendEnd, error_msg);
  const bool exchange_valid =
      IsSubtypeOf(element_type.AsNonShared(), kWasmAnyRef, builder.module()) &&
      mutability;
  Validate(exchange_valid, sig,
           {WASM_ARRAY_ATOMIC_EXCHANGE(0, array_type_index, WASM_LOCAL_GET(0),
                                       WASM_LOCAL_GET(1), WASM_LOCAL_GET(2))},
           kAppendEnd, error_msg);
  const bool compare_exchange_valid =
      IsSubtypeOf(element_type.AsNonShared(), kWasmEqRef, builder.module()) &&
      mutability;
  Validate(compare_exchange_valid, sig_cmpxchg,
           {WASM_ARRAY_ATOMIC_COMPARE_EXCHANGE(
               0, array_type_index, WASM_LOCAL_GET(0), WASM_LOCAL_GET(1),
               WASM_LOCAL_GET(2), WASM_LOCAL_GET(3))},
           kAppendEnd, error_msg);
}

TEST_F(FunctionBodyDecoderTest, MemoryOrder) {
  WASM_FEATURE_SCOPE(shared);

  HeapType struct_i32_heaptype =
      builder.AddStruct({F(kWasmI32, true)}, kNoSuperType, SharedFlag{true});
  ModuleTypeIndex struct_i32_index = struct_i32_heaptype.ref_index();
  ValueType struct_i32 = ValueType::Ref(struct_i32_heaptype);
  HeapType struct_i16_heaptype =
      builder.AddStruct({F(kWasmI16, true)}, kNoSuperType, SharedFlag{true});
  ModuleTypeIndex struct_i16_index = struct_i16_heaptype.ref_index();
  ValueType struct_i16 = ValueType::Ref(struct_i16_heaptype);

  HeapType array_i32_heaptype =
      builder.AddArray(kWasmI32, true, SharedFlag{true});
  ModuleTypeIndex array_i32_index = array_i32_heaptype.ref_index();
  ValueType array_i32 = ValueType::Ref(array_i32_heaptype);
  HeapType array_i16_heaptype =
      builder.AddArray(kWasmI16, true, SharedFlag{true});
  ModuleTypeIndex array_i16_index = array_i16_heaptype.ref_index();
  ValueType array_i16 = ValueType::Ref(array_i16_heaptype);

  const char* error = "invalid memory ordering 2";
  WasmModuleSignatureStorage* storage = &builder.module()->signature_storage;

  FunctionSig* sig_struct_load_i32 =
      FunctionSig::Build(storage, {kWasmI32}, {struct_i32});
  FunctionSig* sig_struct_load_i16 =
      FunctionSig::Build(storage, {kWasmI32}, {struct_i16});
  FunctionSig* sig_struct_store_i32 =
      FunctionSig::Build(storage, {}, {struct_i32, kWasmI32});
  FunctionSig* sig_struct_rmw_i32 =
      FunctionSig::Build(storage, {kWasmI32}, {struct_i32, kWasmI32});
  FunctionSig* sig_array_load_i32 =
      FunctionSig::Build(storage, {kWasmI32}, {array_i32, kWasmI32});
  FunctionSig* sig_array_load_i16 =
      FunctionSig::Build(storage, {kWasmI32}, {array_i16, kWasmI32});
  FunctionSig* sig_array_store_i32 =
      FunctionSig::Build(storage, {}, {array_i32, kWasmI32, kWasmI32});
  FunctionSig* sig_array_rmw_i32 =
      FunctionSig::Build(storage, {kWasmI32}, {array_i32, kWasmI32, kWasmI32});

  for (uint8_t memory_order = 0; memory_order < 3; ++memory_order) {
    // TODO(c++20): Replace with std::format once available on all compilers
    // and build configurations.
    std::stringstream str;
    str << "memory_order = " << int{memory_order};
    SCOPED_TRACE(str.str());
    const bool valid = memory_order < 2;
    // struct.atomic.get
    Validate(valid, sig_struct_load_i32,
             {WASM_STRUCT_ATOMIC_GET(memory_order, struct_i32_index, 0,
                                     WASM_LOCAL_GET(0))},
             kAppendEnd, error);
    // struct.atomic.get_s
    Validate(valid, sig_struct_load_i16,
             {WASM_STRUCT_ATOMIC_GET_S(memory_order, struct_i16_index, 0,
                                       WASM_LOCAL_GET(0))},
             kAppendEnd, error);
    // struct.atomic.get_u
    Validate(valid, sig_struct_load_i16,
             {WASM_STRUCT_ATOMIC_GET_U(memory_order, struct_i16_index, 0,
                                       WASM_LOCAL_GET(0))},
             kAppendEnd, error);
    // struct.atomic.set
    Validate(valid, sig_struct_store_i32,
             {WASM_STRUCT_ATOMIC_SET(memory_order, struct_i32_index, 0,
                                     WASM_LOCAL_GET(0), WASM_LOCAL_GET(1))},
             kAppendEnd, error);
    // array.atomic.get
    Validate(valid, sig_array_load_i32,
             {WASM_ARRAY_ATOMIC_GET(memory_order, array_i32_index,
                                    WASM_LOCAL_GET(0), WASM_LOCAL_GET(1))},
             kAppendEnd, error);
    // array.atomic.get_s
    Validate(valid, sig_array_load_i16,
             {WASM_ARRAY_ATOMIC_GET_S(memory_order, array_i16_index,
                                      WASM_LOCAL_GET(0), WASM_LOCAL_GET(1))},
             kAppendEnd, error);
    // array.atomic.get_u
    Validate(valid, sig_array_load_i16,
             {WASM_ARRAY_ATOMIC_GET_U(memory_order, array_i16_index,
                                      WASM_LOCAL_GET(0), WASM_LOCAL_GET(1))},
             kAppendEnd, error);
    // array.atomic.set
    Validate(
        valid, sig_array_store_i32,
        {WASM_ARRAY_ATOMIC_SET(memory_order, array_i32_index, WASM_LOCAL_GET(0),
                               WASM_LOCAL_GET(1), WASM_LOCAL_GET(2))},
        kAppendEnd, error);
    // struct.atomic.rmw.add
    Validate(valid, sig_struct_rmw_i32,
             {WASM_STRUCT_ATOMIC_ADD(memory_order, struct_i32_index, 0,
                                     WASM_LOCAL_GET(0), WASM_LOCAL_GET(1))},
             kAppendEnd, error);
    // struct.atomic.rmw.sub
    Validate(valid, sig_struct_rmw_i32,
             {WASM_STRUCT_ATOMIC_SUB(memory_order, struct_i32_index, 0,
                                     WASM_LOCAL_GET(0), WASM_LOCAL_GET(1))},
             kAppendEnd, error);
    // struct.atomic.rmw.and
    Validate(valid, sig_struct_rmw_i32,
             {WASM_STRUCT_ATOMIC_AND(memory_order, struct_i32_index, 0,
                                     WASM_LOCAL_GET(0), WASM_LOCAL_GET(1))},
             kAppendEnd, error);
    // struct.atomic.rmw.or
    Validate(valid, sig_struct_rmw_i32,
             {WASM_STRUCT_ATOMIC_OR(memory_order, struct_i32_index, 0,
                                    WASM_LOCAL_GET(0), WASM_LOCAL_GET(1))},
             kAppendEnd, error);
    // struct.atomic.rmw.xor
    Validate(valid, sig_struct_rmw_i32,
             {WASM_STRUCT_ATOMIC_XOR(memory_order, struct_i32_index, 0,
                                     WASM_LOCAL_GET(0), WASM_LOCAL_GET(1))},
             kAppendEnd, error);
    // array.atomic.rmw.add
    Validate(
        valid, sig_array_rmw_i32,
        {WASM_ARRAY_ATOMIC_ADD(memory_order, array_i32_index, WASM_LOCAL_GET(0),
                               WASM_LOCAL_GET(1), WASM_LOCAL_GET(2))},
        kAppendEnd, error);
    // array.atomic.rmw.sub
    Validate(
        valid, sig_array_rmw_i32,
        {WASM_ARRAY_ATOMIC_SUB(memory_order, array_i32_index, WASM_LOCAL_GET(0),
                               WASM_LOCAL_GET(1), WASM_LOCAL_GET(2))},
        kAppendEnd, error);
    // array.atomic.rmw.and
    Validate(
        valid, sig_array_rmw_i32,
        {WASM_ARRAY_ATOMIC_AND(memory_order, array_i32_index, WASM_LOCAL_GET(0),
                               WASM_LOCAL_GET(1), WASM_LOCAL_GET(2))},
        kAppendEnd, error);
    // array.atomic.rmw.or
    Validate(
        valid, sig_array_rmw_i32,
        {WASM_ARRAY_ATOMIC_OR(memory_order, array_i32_index, WASM_LOCAL_GET(0),
                              WASM_LOCAL_GET(1), WASM_LOCAL_GET(2))},
        kAppendEnd, error);
    // array.atomic.rmw.xor
    Validate(
        valid, sig_array_rmw_i32,
        {WASM_ARRAY_ATOMIC_XOR(memory_order, array_i32_index, WASM_LOCAL_GET(0),
                               WASM_LOCAL_GET(1), WASM_LOCAL_GET(2))},
        kAppendEnd, error);
  }
}

TEST_F(FunctionBodyDecoderTest, Waitqueue) {
  WASM_FEATURE_SCOPE(shared);

  HeapType struct_heaptype =
      builder.AddStruct({F(kWasmI32, true)}, kNoSuperType, SharedFlag{true});
  ModuleTypeIndex struct_type_index = struct_heaptype.ref_index();

  ExpectFailure(&impl::kSig_v_v,
                {WASM_SHARED_REF_CAST_NULL(WASM_SHARED_REF_NULL(kAnyRefCode),
                                           kWaitqueueRefCode),
                 WASM_DROP},
                kAppendEnd, "Invalid types for ref.cast null");

  ExpectFailure(&impl::kSig_v_v,
                {WASM_SHARED_REF_CAST_NULL(
                     WASM_SHARED_REF_NULL(kWaitqueueRefCode), kAnyRefCode),
                 WASM_DROP},
                kAppendEnd, "Invalid types for ref.cast null");

  ExpectFailure(&impl::kSig_i_v,
                {WASM_SHARED_REF_TEST_NULL(WASM_SHARED_REF_NULL(kAnyRefCode),
                                           kWaitqueueRefCode)},
                kAppendEnd, "Invalid types for ref.test null");

  ExpectFailure(&impl::kSig_i_v,
                {WASM_SHARED_REF_TEST_NULL(
                    WASM_SHARED_REF_NULL(kWaitqueueRefCode), kAnyRefCode)},
                kAppendEnd, "Invalid types for ref.test null");

  ExpectFailure(&impl::kSig_v_v,
                {WASM_SHARED_REF_CAST_NULL(WASM_REF_NULL(struct_type_index),
                                           kWaitqueueRefCode),
                 WASM_DROP},
                kAppendEnd, "Invalid types for ref.cast null");

  ExpectFailure(
      &impl::kSig_v_v,
      {WASM_REF_CAST_NULL(WASM_REF_NULL(kWaitqueueRefCode), struct_type_index),
       WASM_DROP},
      kAppendEnd, "Invalid types for ref.cast null");

  ExpectFailure(&impl::kSig_i_v,
                {WASM_SHARED_REF_TEST_NULL(WASM_REF_NULL(struct_type_index),
                                           kWaitqueueRefCode)},
                kAppendEnd, "Invalid types for ref.test null");

  ExpectFailure(
      &impl::kSig_i_v,
      {WASM_REF_TEST_NULL(WASM_REF_NULL(kWaitqueueRefCode), struct_type_index)},
      kAppendEnd, "Invalid types for ref.test null");
}

class PublishTrackingInterface
    : public EmptyInterfaceBase<PublishTrackingInterface> {
 public:
  bool publish_called = false;
  void Publish(FullDecoder* decoder, const Value& value) {
    publish_called = true;
  }
};

TEST_F(FunctionBodyDecoderTest, Publish) {
  ValueType any_shared =
      ValueType::Generic(GenericKind::kAny, kNonNullable, SharedFlag{true});
  ValueType any_shared_params[] = {any_shared};
  FunctionSig any_shared_sig(0, 1, any_shared_params);

  // 0. Decoding fails without --wasm-shared.
  ExpectFailure(&any_shared_sig,
                {WASM_LOCAL_GET(0), kAtomicPrefix,
                 static_cast<uint8_t>(kExprPublish), WASM_DROP},
                kAppendEnd, "enable with --wasm-shared");

  WASM_FEATURE_SCOPE(shared);

  // Non-reference types (e.g. i32) fail validation.
  ExpectFailure(TestSignatures::v_i(),
                {WASM_LOCAL_GET(0), kAtomicPrefix,
                 static_cast<uint8_t>(kExprPublish), WASM_DROP},
                kAppendEnd, "expected reference type");

  // Empty stack fails validation.
  ExpectFailure(TestSignatures::v_v(),
                {kAtomicPrefix, static_cast<uint8_t>(kExprPublish)}, kAppendEnd,
                "not enough arguments on the stack for publish");

  auto ExpectPublish = [&](const FunctionSig* sig,
                           std::initializer_list<const uint8_t> raw_code) {
    base::Vector<const uint8_t> code =
        PrepareBytecode(CodeToVector(raw_code), kAppendEnd);
    FunctionBody body(sig, 0, code.begin(), code.end());
    WasmDetectedFeatures detected_features;
    WasmFullDecoder<Decoder::FullValidationTag, PublishTrackingInterface>
        decoder(this->zone(), module, enabled_features_, &detected_features,
                body);
    decoder.Decode();
    EXPECT_TRUE(decoder.ok());
    return decoder.interface().publish_called;
  };

  auto TestPublish = [&](ValueType type) {
    ValueType params[] = {type};
    FunctionSig sig(0, 1, params);
    return ExpectPublish(&sig, {WASM_LOCAL_GET(0), kAtomicPrefix,
                                static_cast<uint8_t>(kExprPublish), WASM_DROP});
  };

  // 1. Indexed types: struct, array, func
  HeapType shared_struct =
      builder.AddStruct({{kWasmI32, true}}, kNoSuperType, SharedFlag{true});
  HeapType unshared_struct =
      builder.AddStruct({{kWasmI32, true}}, kNoSuperType, SharedFlag{false});
  HeapType shared_array = builder.AddArray(kWasmI32, true, SharedFlag{true});
  HeapType unshared_array = builder.AddArray(kWasmI32, true, SharedFlag{false});
  HeapType unshared_func =
      FuncHeapType(builder.AddSignature(TestSignatures::v_v()));

  // Publish is only emitted for shared references that can possibly be structs
  // or arrays.
  EXPECT_TRUE(TestPublish(ValueType::Ref(shared_struct)));
  EXPECT_FALSE(TestPublish(ValueType::Ref(unshared_struct)));

  EXPECT_TRUE(TestPublish(ValueType::Ref(shared_array)));
  EXPECT_FALSE(TestPublish(ValueType::Ref(unshared_array)));

  EXPECT_FALSE(TestPublish(ValueType::Ref(unshared_func)));

  // Nullable types accepted.
  EXPECT_TRUE(TestPublish(ValueType::RefNull(shared_struct)));

  // any
  EXPECT_TRUE(TestPublish(
      ValueType::Generic(GenericKind::kAny, kNonNullable, SharedFlag{true})));
  EXPECT_FALSE(TestPublish(
      ValueType::Generic(GenericKind::kAny, kNonNullable, SharedFlag{false})));

  // eq
  EXPECT_TRUE(TestPublish(
      ValueType::Generic(GenericKind::kEq, kNonNullable, SharedFlag{true})));
  EXPECT_FALSE(TestPublish(
      ValueType::Generic(GenericKind::kEq, kNonNullable, SharedFlag{false})));

  // struct
  EXPECT_TRUE(TestPublish(ValueType::Generic(GenericKind::kStruct, kNonNullable,
                                             SharedFlag{true})));
  EXPECT_FALSE(TestPublish(ValueType::Generic(
      GenericKind::kStruct, kNonNullable, SharedFlag{false})));

  // array
  EXPECT_TRUE(TestPublish(
      ValueType::Generic(GenericKind::kArray, kNonNullable, SharedFlag{true})));
  EXPECT_FALSE(TestPublish(ValueType::Generic(GenericKind::kArray, kNonNullable,
                                              SharedFlag{false})));

  // i31 (publish is a no-op)
  EXPECT_FALSE(TestPublish(
      ValueType::Generic(GenericKind::kI31, kNonNullable, SharedFlag{true})));
  EXPECT_FALSE(TestPublish(
      ValueType::Generic(GenericKind::kI31, kNonNullable, SharedFlag{false})));

  // none (publish is a no-op)
  EXPECT_FALSE(TestPublish(
      ValueType::Generic(GenericKind::kNone, kNonNullable, SharedFlag{true})));
  EXPECT_FALSE(TestPublish(
      ValueType::Generic(GenericKind::kNone, kNonNullable, SharedFlag{false})));

  // extern (publish is a no-op)
  EXPECT_FALSE(TestPublish(ValueType::Generic(GenericKind::kExtern,
                                              kNonNullable, SharedFlag{true})));
  EXPECT_FALSE(TestPublish(ValueType::Generic(
      GenericKind::kExtern, kNonNullable, SharedFlag{false})));

  // Bottom type from unreachable does not require a publish.
  EXPECT_FALSE(ExpectPublish(TestSignatures::v_v(),
                             {kExprUnreachable, kAtomicPrefix,
                              static_cast<uint8_t>(kExprPublish), WASM_DROP}));
}

TEST_F(FunctionBodyDecoderTest, FunctionBodyHints) {
  auto validate_hints = [&](bool expect_ok, const FunctionSig* sig,
                            std::initializer_list<const uint8_t> raw_code) {
    base::Vector<const uint8_t> code =
        PrepareBytecode(CodeToVector(raw_code), kAppendEnd);
    FunctionBody body(sig, 0, code.begin(), code.end());
    WasmDetectedFeatures unused_detected_features;
    FunctionBodyHints hints;
    DecodeResult result =
        ValidateFunctionBody(this->zone(), enabled_features_, module,
                             &unused_detected_features, body, &hints);
    EXPECT_EQ(expect_ok, result.ok()) << result.error().message();
    return hints;
  };

  // Default-constructed (invalid) hints must fall back conservatively.
  FunctionBodyHints invalid_hints;
  EXPECT_FALSE(invalid_hints.is_valid());
  EXPECT_EQ(0u, invalid_hints.raw_bits());
  EXPECT_TRUE(invalid_hints.has_calls_in_loop());
  EXPECT_FALSE(invalid_hints.has_mem_access_in_loop());
  EXPECT_EQ(0u, invalid_hints.loop_read_locals_mask());

  builder.AddMemory();
  module->memories[0].max_memory_size = kWasmPageSize;
  ModuleTypeIndex sig_index = builder.AddSignature(TestSignatures::v_v());
  uint8_t func_index = builder.AddFunction(sig_index);

  // Add 30 i32 locals so we test both in-range (< 29) and out-of-range (>= 29)
  // locals in `loop_read_locals_mask()`.
  AddLocals(kWasmI32, 30);

  // Invalid body must leave hints_out untouched (!is_valid()).
  {
    FunctionBodyHints hints =
        validate_hints(false, TestSignatures::i_v(), {WASM_NOP});
    EXPECT_FALSE(hints.is_valid());
    EXPECT_EQ(0u, hints.raw_bits());
  }

  // Unreachable loop call and local.get must not set loop hints.
  {
    FunctionBodyHints hints = validate_hints(
        true, TestSignatures::v_v(),
        {kExprUnreachable,
         WASM_LOOP(WASM_LOCAL_GET(0), WASM_DROP,
                   WASM_CALL_FUNCTION0(func_index),
                   WASM_LOAD_MEM(MachineType::Int32(), WASM_ZERO), WASM_DROP)});
    EXPECT_TRUE(hints.is_valid());
    EXPECT_FALSE(hints.has_calls_in_loop());
    EXPECT_FALSE(hints.has_mem_access_in_loop());
    EXPECT_EQ(0u, hints.loop_read_locals_mask());
  }

  // Call-free nested loop reading locals 0, 2, 28, and 29 inside loops and
  // locals 1 and 3 outside loops, with a memory load inside the outer loop
  // after the inner loop closes (verifying `loop_depth_` tracking).
  {
    FunctionBodyHints hints = validate_hints(
        true, TestSignatures::v_v(),
        {WASM_LOCAL_GET(1), WASM_DROP,
         WASM_LOOP(WASM_LOOP(WASM_LOCAL_GET(0), WASM_DROP), WASM_LOCAL_GET(2),
                   WASM_DROP, WASM_LOCAL_GET(28), WASM_DROP, WASM_LOCAL_GET(29),
                   WASM_DROP, WASM_LOAD_MEM(MachineType::Int32(), WASM_ZERO),
                   WASM_DROP),
         WASM_LOCAL_GET(3), WASM_DROP});
    EXPECT_TRUE(hints.is_valid());
    EXPECT_FALSE(hints.has_calls_in_loop());
    EXPECT_TRUE(hints.has_mem_access_in_loop());
    EXPECT_EQ((uint32_t{1} << 0) | (uint32_t{1} << 2) | (uint32_t{1} << 28),
              hints.loop_read_locals_mask());
  }

  // Memory load and call outside a loop must not set loop flags.
  {
    FunctionBodyHints hints = validate_hints(
        true, TestSignatures::v_v(),
        {WASM_LOAD_MEM(MachineType::Int32(), WASM_ZERO), WASM_DROP,
         WASM_CALL_FUNCTION0(func_index), WASM_LOOP(WASM_NOP)});
    EXPECT_TRUE(hints.is_valid());
    EXPECT_FALSE(hints.has_mem_access_in_loop());
    EXPECT_FALSE(hints.has_calls_in_loop());
  }

  // Calls (Wasm call or runtime-calling op like `memory.grow`) inside a loop
  // set `has_calls_in_loop()`.
  {
    FunctionBodyHints hints =
        validate_hints(true, TestSignatures::v_v(),
                       {WASM_LOOP(WASM_CALL_FUNCTION0(func_index))});
    EXPECT_TRUE(hints.has_calls_in_loop());
  }
  {
    FunctionBodyHints hints =
        validate_hints(true, TestSignatures::v_v(),
                       {WASM_LOOP(WASM_MEMORY_GROW(WASM_I32V(1)), WASM_DROP)});
    EXPECT_TRUE(hints.has_calls_in_loop());
  }
}

#undef B1
#undef B2
#undef B3
#undef WASM_IF_OP
#undef WASM_LOOP_OP
#undef WASM_BRV_IF_ZERO
#undef EXPECT_OK

}  // namespace v8::internal::wasm
