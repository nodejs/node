// Copyright 2025 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/utils/ostreams.h"
#include "src/wasm/wasm-opcodes-inl.h"
#include "test/common/wasm/wasm-macro-gen.h"
#include "test/common/wasm/wasm-run-utils.h"
#include "test/unittests/fuzztest.h"
#include "test/unittests/test-utils.h"

namespace v8::internal::wasm {

struct FuzzBinopOp {
  uint8_t local_lhs;
  uint8_t local_rhs;
  bool use_positive_opcode;
};

struct FuzzExtMulPairwiseOp {
  WasmOpcode extmul_opcode;
  WasmOpcode pairwise_opcode;
  uint8_t local_lhs;
  uint8_t local_rhs;
};

struct FuzzExtMulPairwiseTree {
  FuzzExtMulPairwiseOp left_branch;
  FuzzExtMulPairwiseOp right_branch;
  WasmOpcode final_binop_opcode;
  uint8_t final_rhs_local;
  // Add a side user of the root add by feeding it into another SIMD binop.
  bool use_root_add_again;
  WasmOpcode root_add_reuse_binop_opcode;
  bool suppress_final_binop;
};

#if V8_TARGET_ARCH_IA32 || V8_TARGET_ARCH_X64
struct AVXSupport {
  bool previous_avx_;
  bool previous_fma3_;
  explicit AVXSupport(bool allow)
      : previous_avx_(CpuFeatures::IsSupported(AVX)),
        previous_fma3_(CpuFeatures::IsSupported(FMA3)) {
    if (!allow) {
      CpuFeatures::SetUnsupported(AVX);
      CpuFeatures::SetUnsupported(FMA3);
    }
  }
  ~AVXSupport() {
    if (previous_avx_) CpuFeatures::SetSupported(AVX);
    if (previous_fma3_) CpuFeatures::SetSupported(FMA3);
  }
};
#endif  // V8_TARGET_ARCH_IA32 || V8_TARGET_ARCH_X64

#define MAX_NUM_FUZZ_BINOP_NODES 6

class SimdCrossCompilerDeterminismTest
    : public fuzztest::PerFuzzTestFixtureAdapter<TestWithNativeContext> {
 public:
  SimdCrossCompilerDeterminismTest() = default;

  void TestTernOp(WasmOpcode opcode, std::array<Simd128, 3> inputs,
                  int preconsumed_liftoff_regs, bool allow_avx);

  void TestShuffleTree(WasmOpcode binop, WasmOpcode unop, WasmOpcode ternop,
                       std::array<Simd128, 4> inputs,
                       std::array<uint8_t, kSimd128Size> shuffle0,
                       std::array<uint8_t, kSimd128Size> shuffle1,
                       std::array<uint8_t, kSimd128Size> shuffle2,
                       std::array<uint8_t, kSimd128Size> shuffle3,
                       std::array<uint8_t, kSimd128Size> shuffle4,
                       std::array<uint8_t, kSimd128Size> shuffle5,
                       int preconsumed_liftoff_regs, bool allow_avx);

  void Test32x4BinopTree(WasmOpcode opcode, WasmOpcode additional_opcode,
                         Simd128 input,
                         std::vector<FuzzBinopOp> random_binop_ops);

  void TestExtMulPairwiseTree(std::array<Simd128, 4> inputs,
                              FuzzExtMulPairwiseTree tree,
                              int preconsumed_liftoff_regs, bool allow_avx);

  void TestHalvingAdd(WasmOpcode add_opcode, WasmOpcode shift_opcode,
                      WasmOpcode bitwise_opcode,
                      WasmOpcode shifted_bitwise_opcode,
                      std::array<Simd128, 2> inputs, int32_t shift,
                      uint8_t operand_choices, int preconsumed_liftoff_regs,
                      bool allow_avx);

  static constexpr int kMaxPreconsumedLiftoffRegs =
      kFpCacheRegList.GetNumRegsSet();

 private:
  // Those structs allow to reuse the same test logic for passing or embedding
  // values differently (constants or loading from memory or mixed).
  enum InputLocation { kConstant, kDynamic };

  template <size_t N, std::array<InputLocation, N> locations>
  struct InputLocationsImpl {
    template <int param_idx>
    static auto GetInput(Simd128* memory, Simd128 value) {
      if constexpr (locations[param_idx] == kConstant) {
        return std::to_array<uint8_t>({WASM_SIMD_CONSTANT(value.bytes())});
      } else {
        // Write the value to memory and emit code to load it from there.
        memory[param_idx] = value;
        return std::to_array<uint8_t>(
            {WASM_SIMD_LOAD_MEM(WASM_I32V_1(param_idx * sizeof(Simd128)))});
      }
    }
  };

  template <InputLocation... locations>
  using InputLocations =
      InputLocationsImpl<sizeof...(locations),
                         std::array<InputLocation, sizeof...(locations)>{
                             locations...}>;

  template <typename Config>
  Simd128 GetHalvingAddResult(TestExecutionTier tier, WasmOpcode add_opcode,
                              WasmOpcode shift_opcode,
                              WasmOpcode bitwise_opcode,
                              WasmOpcode shifted_bitwise_opcode,
                              std::array<Simd128, 2> inputs, int32_t shift,
                              uint8_t operand_choices,
                              int preconsumed_liftoff_regs = 0) {
    CommonWasmRunner<void> runner(isolate(), tier);
    Simd128* memory = runner.builder().AddMemoryElems<Simd128>(2);
    uint8_t lhs = runner.AllocateLocal(kWasmS128);
    uint8_t rhs = runner.AllocateLocal(kWasmS128);

    constexpr size_t kMaxBytecodeSize = 80 + 19 * kMaxPreconsumedLiftoffRegs;
    base::SmallVector<uint8_t, kMaxBytecodeSize> bytecode;

    DCHECK_LE(preconsumed_liftoff_regs, kMaxPreconsumedLiftoffRegs);
    DCHECK_IMPLIES(tier != TestExecutionTier::kLiftoff,
                   preconsumed_liftoff_regs == 0);
    for (int i = 0; i < preconsumed_liftoff_regs; ++i) {
      bytecode.insert(bytecode.end(), {WASM_SIMD_CONSTANT(Simd128{}.bytes())});
    }

    bytecode.insert(bytecode.end(),
                    Config::template GetInput<0>(memory, inputs[0]));
    bytecode.insert(bytecode.end(), {kExprLocalSet, lhs});
    bytecode.insert(bytecode.end(),
                    Config::template GetInput<1>(memory, inputs[1]));
    bytecode.insert(bytecode.end(), {kExprLocalSet, rhs});
    bytecode.insert(bytecode.end(), {WASM_ZERO});

    // Construct a variant of (a & b) + ((a ^ b) >> shift).
    // Bits 0-1 select lhs (0) or rhs (1) for the bitwise and's operands.
    // Bits 2-3 do the same for the shifted bitwise xor's operands.
    // Bit 4 swaps the operands of the add/sub operation.
    auto emit_bitwise = [&] {
      bytecode.insert(bytecode.end(),
                      {WASM_LOCAL_GET((operand_choices & 1) ? rhs : lhs),
                       WASM_LOCAL_GET((operand_choices & 2) ? rhs : lhs),
                       WASM_SIMD_OP(bitwise_opcode)});
    };
    auto emit_shift = [&] {
      bytecode.insert(bytecode.end(),
                      {WASM_LOCAL_GET((operand_choices & 4) ? rhs : lhs),
                       WASM_LOCAL_GET((operand_choices & 8) ? rhs : lhs),
                       WASM_SIMD_OP(shifted_bitwise_opcode), WASM_I32V(shift),
                       WASM_SIMD_OP(shift_opcode)});
    };
    if (operand_choices & 16) {
      emit_shift();
      emit_bitwise();
    } else {
      emit_bitwise();
      emit_shift();
    }
    bytecode.insert(bytecode.end(), {WASM_SIMD_OP(add_opcode)});
    bytecode.insert(bytecode.end(), {WASM_SIMD_OP(kExprS128StoreMem),
                                     ZERO_ALIGNMENT, ZERO_OFFSET});
    bytecode.push_back(kExprReturn);

    DCHECK_GE(kMaxBytecodeSize, bytecode.size());
    runner.Build(base::VectorOf(bytecode));
    runner.Call();
    return memory[0];
  }

  template <typename Config>
  Simd128 GetTernOpResult(TestExecutionTier tier, WasmOpcode opcode,
                          std::array<Simd128, 3> inputs,
                          int preconsumed_liftoff_regs = 0) {
    // Instantiate a runner with some memory for storing dynamic inputs and the
    // result.
    CommonWasmRunner<void> runner(isolate(), tier);
    Simd128* memory = runner.builder().AddMemoryElems<Simd128>(3);

    // Build the bytecode.
    // Note: `kMaxBytecodeSize` is just big enough to hold all bytes we generate
    // below across all configuration. If the DCHECK below fails, increase it as
    // necessary.
    constexpr size_t kMaxBytecodeSize = 68 + 19 * kMaxPreconsumedLiftoffRegs;
    base::SmallVector<uint8_t, kMaxBytecodeSize> bytecode;

    // Preconsume some registers.
    DCHECK_LE(preconsumed_liftoff_regs, kMaxPreconsumedLiftoffRegs);
    DCHECK_IMPLIES(tier != TestExecutionTier::kLiftoff,
                   preconsumed_liftoff_regs == 0);
    for (int i = 0; i < preconsumed_liftoff_regs; ++i) {
      bytecode.insert(bytecode.end(), {WASM_SIMD_CONSTANT(Simd128{}.bytes())});
    }

    // Push the memory index for the final store.
    bytecode.insert(bytecode.end(), {WASM_ZERO});
    // Load the three inputs.
    bytecode.insert(bytecode.end(),
                    Config::template GetInput<0>(memory, inputs[0]));
    bytecode.insert(bytecode.end(),
                    Config::template GetInput<1>(memory, inputs[1]));
    bytecode.insert(bytecode.end(),
                    Config::template GetInput<2>(memory, inputs[2]));
    // Emit the SIMD operation.
    bytecode.insert(bytecode.end(), {WASM_SIMD_OP(opcode)});
    // Store the result in memory.
    bytecode.insert(bytecode.end(), {WASM_SIMD_OP(kExprS128StoreMem),
                                     ZERO_ALIGNMENT, ZERO_OFFSET});
    // Explicitly return (ignoring left-over constants pushed above).
    bytecode.push_back(kExprReturn);

    // Compile.
    DCHECK_GE(kMaxBytecodeSize, bytecode.size());
    runner.Build(base::VectorOf(bytecode));

    // Call Wasm.
    runner.Call();

    // Read result from memory.
    return memory[0];
  }

  // Test shuffle patterns.
  template <typename Config>
  Simd128 GetShuffleTreeResult(TestExecutionTier tier, WasmOpcode binop,
                               WasmOpcode unop, WasmOpcode ternop,
                               std::array<Simd128, 4> inputs,
                               std::array<uint8_t, kSimd128Size> shuffle0,
                               std::array<uint8_t, kSimd128Size> shuffle1,
                               std::array<uint8_t, kSimd128Size> shuffle2,
                               std::array<uint8_t, kSimd128Size> shuffle3,
                               std::array<uint8_t, kSimd128Size> shuffle4,
                               std::array<uint8_t, kSimd128Size> shuffle5,
                               int preconsumed_liftoff_regs = 0) {
    // Instantiate a runner with some memory for storing dynamic inputs and the
    // result.
    CommonWasmRunner<void> runner(isolate(), tier);
    Simd128* memory = runner.builder().AddMemoryElems<Simd128>(8);

    uint8_t locals_start = runner.AllocateLocals(6, kWasmS128);
    auto locals_idx = [locals_start](uint8_t offset) -> uint8_t {
      return static_cast<uint8_t>(locals_start + offset);
    };

    // Build the bytecode.
    // Note: `kMaxBytecodeSize` is just big enough to hold all bytes we generate
    // below across all configuration. If the DCHECK below fails, increase it as
    // necessary.
    constexpr size_t kMaxBytecodeSize = 500 + 19 * kMaxPreconsumedLiftoffRegs;
    base::SmallVector<uint8_t, kMaxBytecodeSize> bytecode;

    // Preconsume some registers.
    DCHECK_LE(preconsumed_liftoff_regs, kMaxPreconsumedLiftoffRegs);
    DCHECK_IMPLIES(tier != TestExecutionTier::kLiftoff,
                   preconsumed_liftoff_regs == 0);
    for (int i = 0; i < preconsumed_liftoff_regs; ++i) {
      bytecode.insert(bytecode.end(), {WASM_SIMD_CONSTANT(Simd128{}.bytes())});
    }

    // x0 = shuffle(a, b)
    bytecode.insert(bytecode.end(),
                    Config::template GetInput<0>(memory, inputs[0]));
    bytecode.insert(bytecode.end(),
                    Config::template GetInput<1>(memory, inputs[1]));
    bytecode.insert(bytecode.end(), {WASM_SIMD_OP(kExprI8x16Shuffle)});
    bytecode.insert(bytecode.end(), shuffle0.begin(), shuffle0.end());
    bytecode.insert(bytecode.end(), {kExprLocalSet, locals_idx(0)});

    // y0 = shuffle(c, d)
    bytecode.insert(bytecode.end(),
                    Config::template GetInput<2>(memory, inputs[2]));
    bytecode.insert(bytecode.end(),
                    Config::template GetInput<3>(memory, inputs[3]));
    bytecode.insert(bytecode.end(), {WASM_SIMD_OP(kExprI8x16Shuffle)});
    bytecode.insert(bytecode.end(), shuffle1.begin(), shuffle1.end());
    bytecode.insert(bytecode.end(), {kExprLocalSet, locals_idx(1)});

    auto emit_pass_thru = [&](uint8_t left, uint8_t right) {
      // Add unary, binary, and ternary s128->s128 operations between shuffle
      // levels. When these are pass-through operations, the shuffle reducer's
      // demanded-byte analysis should be able to continue through them.
      bytecode.insert(bytecode.end(), {kExprLocalGet, locals_idx(left)});
      bytecode.insert(bytecode.end(), {WASM_SIMD_OP(unop)});
      bytecode.insert(bytecode.end(), {kExprLocalGet, locals_idx(left)});
      bytecode.insert(bytecode.end(), {kExprLocalGet, locals_idx(right)});
      bytecode.insert(bytecode.end(), {WASM_SIMD_OP(binop)});
      bytecode.insert(bytecode.end(), {kExprLocalGet, locals_idx(right)});
      bytecode.insert(bytecode.end(), {WASM_SIMD_OP(ternop)});
    };

    // z0 = shuffle(x0, y0)
    emit_pass_thru(0, 1);
    bytecode.insert(bytecode.end(), {kExprLocalGet, locals_idx(1)});
    bytecode.insert(bytecode.end(), {WASM_SIMD_OP(kExprI8x16Shuffle)});
    bytecode.insert(bytecode.end(), shuffle2.begin(), shuffle2.end());
    bytecode.insert(bytecode.end(), {kExprLocalSet, locals_idx(2)});

    // x1 = shuffle(b, c)
    bytecode.insert(bytecode.end(),
                    Config::template GetInput<1>(memory, inputs[1]));
    bytecode.insert(bytecode.end(),
                    Config::template GetInput<2>(memory, inputs[2]));
    bytecode.insert(bytecode.end(), {WASM_SIMD_OP(kExprI8x16Shuffle)});
    bytecode.insert(bytecode.end(), shuffle3.begin(), shuffle3.end());
    bytecode.insert(bytecode.end(), {kExprLocalSet, locals_idx(3)});

    // y1 = shuffle(d, a)
    bytecode.insert(bytecode.end(),
                    Config::template GetInput<3>(memory, inputs[3]));
    bytecode.insert(bytecode.end(),
                    Config::template GetInput<0>(memory, inputs[0]));
    bytecode.insert(bytecode.end(), {WASM_SIMD_OP(kExprI8x16Shuffle)});
    bytecode.insert(bytecode.end(), shuffle4.begin(), shuffle4.end());
    bytecode.insert(bytecode.end(), {kExprLocalSet, locals_idx(4)});

    // z1 = shuffle(x1, y1)
    emit_pass_thru(3, 4);
    bytecode.insert(bytecode.end(), {kExprLocalGet, locals_idx(4)});
    bytecode.insert(bytecode.end(), {WASM_SIMD_OP(kExprI8x16Shuffle)});
    bytecode.insert(bytecode.end(), shuffle5.begin(), shuffle5.end());
    bytecode.insert(bytecode.end(), {kExprLocalSet, locals_idx(5)});

    // Push the memory index for the final store.
    bytecode.insert(bytecode.end(), {WASM_ZERO});

    // unop(binop(z0, z1));
    bytecode.insert(bytecode.end(), {kExprLocalGet, locals_idx(2)});
    bytecode.insert(bytecode.end(), {kExprLocalGet, locals_idx(5)});
    bytecode.insert(bytecode.end(), {WASM_SIMD_OP(binop)});
    bytecode.insert(bytecode.end(), {WASM_SIMD_OP(unop)});

    // Store the result in memory.
    bytecode.insert(bytecode.end(), {WASM_SIMD_OP(kExprS128StoreMem),
                                     ZERO_ALIGNMENT, ZERO_OFFSET});

    // Explicitly return (ignoring left-over constants pushed above).
    bytecode.push_back(kExprReturn);

    // Compile.
    DCHECK_GE(kMaxBytecodeSize, bytecode.size());
    runner.Build(base::VectorOf(bytecode));

    // Call Wasm.
    runner.Call();

    // Read result from memory.
    return memory[0];
  }

  // To test unary reduces, form the tree of binary ops on lanes that reduce
  // down to the ReduceOp: (the ReduceOp is never named in the test)
  template <typename Config>
  int32_t Get32x4BinopTreeResult(
      TestExecutionTier tier, WasmOpcode opcode, WasmOpcode additional_opcode,
      Simd128 input, const std::vector<FuzzBinopOp>& random_binop_ops) {
    // Explanation of how the random code generation works in this fuzzer:
    // n === number_of_nodes_to_use
    // 1 Simd128 input is given. This is extracted into each of its 4 32x4
    // lanes. let nodes = array of said extracts' results. repeat n times:
    //  Pick any two nodes, perform a binop between them.
    //  There is an (nth root of 0.5) chance this is uses `opcode`,
    //  otherwise it uses a random choice from `additional_opcodes`
    //  The result of this binop is also added to the nodes array.
    // The final binop's result is the return value.
    // Each for each node, the value/connection represented there is stored to a
    // local. 2 <= n <= 6, for a range of shapes. This aims to generate the
    // positive case tree a reasonable amount of the time, and to generate very
    // similar looking trees in terms of input lane selection, reusing
    // intermediate results, and different binops interspersed. These
    // differences are applied with independent probabilities, trying to cover
    // many edge cases.

    // Instantiate a runner with some memory for storing dynamic inputs and the
    // result.
    CommonWasmRunner<void> runner(isolate(), tier);
    Simd128* memory = runner.builder().AddMemoryElems<Simd128>(1);

    // Intermediate and final results, are stored in locals.
    // NB: the indices of our locals are encoded as
    // (locals+0, locals+1, ..., locals+9)
    uint8_t locals_start = runner.AllocateLocals(10, kWasmI32);
    auto locals_idx = [locals_start](uint8_t offset) -> uint8_t {
      return static_cast<uint8_t>(locals_start + offset);
    };

    // Build the bytecode.
    // Note: `kMaxBytecodeSize` is big enough to hold all bytes we generate
    // below across all configuration. If the DCHECK below fails, increase it as
    // necessary.
    constexpr size_t kMaxBytecodeSize = 255;
    base::SmallVector<uint8_t, kMaxBytecodeSize> bytecode;

    // Push the memory index for the final store.
    bytecode.insert(bytecode.end(), {WASM_ZERO});

    for (uint8_t i = 0; i < 4; i++) {
      // Load the one input register.
      bytecode.insert(bytecode.end(),
                      Config::template GetInput<0>(memory, input));
      // Extract and store results to locals.
      bytecode.insert(bytecode.end(), {WASM_SIMD_OP(kExprI32x4ExtractLane), i});
      bytecode.insert(bytecode.end(), {kExprLocalSet, locals_idx(i)});
    }

    uint8_t last_used_local = 3;
    for (auto& op : random_binop_ops) {
      uint8_t result = ++last_used_local;

      bytecode.insert(bytecode.end(),
                      {kExprLocalGet, locals_idx(op.local_lhs)});
      bytecode.insert(bytecode.end(),
                      {kExprLocalGet, locals_idx(op.local_rhs)});
      bytecode.insert(
          bytecode.end(),
          {static_cast<uint8_t>(op.use_positive_opcode ? opcode
                                                       : additional_opcode)});
      bytecode.insert(bytecode.end(), {kExprLocalSet, locals_idx(result)});
    }

    // Store the result in memory.
    bytecode.insert(bytecode.end(),
                    {kExprLocalGet, locals_idx(last_used_local)});
    bytecode.insert(bytecode.end(),
                    {kExprI32StoreMem, ZERO_ALIGNMENT, ZERO_OFFSET});

    // Explicitly return (ignoring left-over constants pushed above).
    bytecode.push_back(kExprReturn);

    // Compile.
    DCHECK_GE(kMaxBytecodeSize, bytecode.size());
    runner.Build(base::VectorOf(bytecode));

    // Call Wasm.
    runner.Call();

    // Read result from memory.
    return reinterpret_cast<int32_t*>(memory)[0];
  }

  template <typename Config>
  Simd128 GetExtMulPairwiseTreeResult(TestExecutionTier tier,
                                      std::array<Simd128, 4> inputs,
                                      FuzzExtMulPairwiseTree tree,
                                      int preconsumed_liftoff_regs = 0) {
    // Instantiate a runner with some memory for storing dynamic inputs and the
    // result.
    CommonWasmRunner<void> runner(isolate(), tier);
    Simd128* memory = runner.builder().AddMemoryElems<Simd128>(4);

    uint8_t locals_start = runner.AllocateLocals(7, kWasmS128);
    auto locals_idx = [locals_start](uint8_t offset) -> uint8_t {
      return static_cast<uint8_t>(locals_start + offset);
    };
    uint8_t iteration = runner.AllocateLocal(kWasmI32);

    // Build the bytecode.
    // Note: `kMaxBytecodeSize` is big enough to hold all bytes we generate
    // below across all configuration. If the DCHECK below fails, increase it as
    // necessary.
    constexpr size_t kMaxBytecodeSize = 250 + 19 * kMaxPreconsumedLiftoffRegs;
    constexpr uint8_t kLoopIterations = 4;
    base::SmallVector<uint8_t, kMaxBytecodeSize> bytecode;

    // Preconsume some registers.
    DCHECK_LE(preconsumed_liftoff_regs, kMaxPreconsumedLiftoffRegs);
    DCHECK_IMPLIES(tier != TestExecutionTier::kLiftoff,
                   preconsumed_liftoff_regs == 0);
    for (int i = 0; i < preconsumed_liftoff_regs; ++i) {
      bytecode.insert(bytecode.end(), {WASM_SIMD_CONSTANT(Simd128{}.bytes())});
    }

    bytecode.insert(bytecode.end(),
                    Config::template GetInput<0>(memory, inputs[0]));
    bytecode.insert(bytecode.end(), {kExprLocalSet, locals_idx(0)});
    bytecode.insert(bytecode.end(),
                    Config::template GetInput<1>(memory, inputs[1]));
    bytecode.insert(bytecode.end(), {kExprLocalSet, locals_idx(1)});
    bytecode.insert(bytecode.end(),
                    Config::template GetInput<2>(memory, inputs[2]));
    bytecode.insert(bytecode.end(), {kExprLocalSet, locals_idx(2)});
    bytecode.insert(bytecode.end(),
                    Config::template GetInput<3>(memory, inputs[3]));
    bytecode.insert(bytecode.end(), {kExprLocalSet, locals_idx(3)});

    bytecode.insert(bytecode.end(), {WASM_SIMD_CONSTANT(Simd128{}.bytes())});
    bytecode.insert(bytecode.end(), {kExprLocalSet, locals_idx(4)});
    bytecode.insert(bytecode.end(), {WASM_ZERO});
    bytecode.insert(bytecode.end(), {kExprLocalSet, iteration});

    // Push the memory index for the final store.
    bytecode.insert(bytecode.end(), {WASM_ZERO});

    bytecode.insert(
        bytecode.end(),
        {kExprBlock, static_cast<uint8_t>((kWasmS128).value_type_code()),
         kExprLoop, kVoidCode});

    // The extmul opcodes, their inputs, and extadd_pairwise opcode are fuzzed.
    auto emit_extmul_pairwise = [&](FuzzExtMulPairwiseOp op,
                                    uint8_t local_offset = 0) {
      auto shifted_local = [local_offset](uint8_t local) {
        return static_cast<uint8_t>((local + local_offset) % 4);
      };
      bytecode.insert(bytecode.end(),
                      {kExprLocalGet, locals_idx(shifted_local(op.local_lhs))});
      bytecode.insert(bytecode.end(),
                      {kExprLocalGet, locals_idx(shifted_local(op.local_rhs))});
      bytecode.insert(bytecode.end(), {WASM_SIMD_OP(op.extmul_opcode)});
      bytecode.insert(bytecode.end(), {WASM_SIMD_OP(op.pairwise_opcode)});
    };

    auto emit_extmul_pairwise_tree = [&](bool use_root_add_again,
                                         uint8_t local_offset = 0) {
      emit_extmul_pairwise(tree.left_branch, local_offset);
      emit_extmul_pairwise(tree.right_branch, local_offset);

      bytecode.insert(bytecode.end(), {WASM_SIMD_OP(kExprI32x4Add)});

      if (!tree.suppress_final_binop) {
        // Sometimes we insert an extra user of the add, so keep it in a local.
        if (use_root_add_again) {
          bytecode.insert(bytecode.end(), {kExprLocalTee, locals_idx(5)});
        }
        bytecode.insert(bytecode.end(),
                        {kExprLocalGet, locals_idx(tree.final_rhs_local)});
        bytecode.insert(bytecode.end(),
                        {WASM_SIMD_OP(tree.final_binop_opcode)});

        // The extra user of the add.
        if (use_root_add_again) {
          bytecode.insert(bytecode.end(), {kExprLocalGet, locals_idx(5)});
          bytecode.insert(bytecode.end(),
                          {WASM_SIMD_OP(tree.root_add_reuse_binop_opcode)});
        }
      }
    };

    // For the first pairwise add, never add an extra user so it's always
    // chained with the second, only with an add, for a multiply-accumulate.
    emit_extmul_pairwise_tree(false);
    emit_extmul_pairwise_tree(tree.use_root_add_again, 2);
    bytecode.insert(bytecode.end(), {WASM_SIMD_OP(kExprI32x4Add)});
    bytecode.insert(bytecode.end(), {kExprLocalGet, locals_idx(4)});
    bytecode.insert(bytecode.end(), {WASM_SIMD_OP(kExprI32x4Add)});
    bytecode.insert(bytecode.end(), {kExprLocalTee, locals_idx(4)});
    bytecode.insert(
        bytecode.end(),
        {kExprLocalGet, iteration, WASM_ONE, kExprI32Add, kExprLocalTee,
         iteration, WASM_I32V_1(kLoopIterations), kExprI32Eq, kExprBrIf, 1,
         kExprDrop, kExprBr, 0, kExprEnd, kExprUnreachable, kExprEnd});

    // Horizontally add the lanes.
    bytecode.insert(bytecode.end(), {kExprLocalTee, locals_idx(6)});
    bytecode.insert(bytecode.end(), {WASM_SIMD_OP(kExprI32x4ExtractLane), 0});
    bytecode.insert(bytecode.end(), {kExprLocalGet, locals_idx(6)});
    bytecode.insert(bytecode.end(), {WASM_SIMD_OP(kExprI32x4ExtractLane), 1});
    bytecode.insert(bytecode.end(), {kExprLocalGet, locals_idx(6)});
    bytecode.insert(bytecode.end(), {WASM_SIMD_OP(kExprI32x4ExtractLane), 2});
    bytecode.insert(bytecode.end(), {kExprLocalGet, locals_idx(6)});
    bytecode.insert(bytecode.end(), {WASM_SIMD_OP(kExprI32x4ExtractLane), 3});
    bytecode.insert(bytecode.end(), {kExprI32Add, kExprI32Add, kExprI32Add});
    bytecode.insert(bytecode.end(), {WASM_SIMD_OP(kExprI32x4Splat)});

    // Store the result in memory.
    bytecode.insert(bytecode.end(), {WASM_SIMD_OP(kExprS128StoreMem),
                                     ZERO_ALIGNMENT, ZERO_OFFSET});

    // Explicitly return (ignoring left-over constants pushed above).
    bytecode.push_back(kExprReturn);

    // Compile.
    DCHECK_GE(kMaxBytecodeSize, bytecode.size());
    runner.Build(base::VectorOf(bytecode));

    // Call Wasm.
    runner.Call();

    // Read result from memory.
    return memory[0];
  }
};

template <typename Size>
inline bool AllResultsEqual(base::Vector<const Size> results) {
  DCHECK(!results.empty());
  auto equals_first = [first = results[0]](Size v) { return v == first; };
  return std::all_of(results.begin() + 1, results.end(), equals_first);
}

void SimdCrossCompilerDeterminismTest::TestTernOp(WasmOpcode opcode,
                                                  std::array<Simd128, 3> inputs,
                                                  int preconsumed_liftoff_regs,
                                                  bool allow_avx) {
#if V8_TARGET_ARCH_IA32 || V8_TARGET_ARCH_X64
  AVXSupport avx_support(allow_avx);
#endif  // V8_TARGET_ARCH_IA32 || V8_TARGET_ARCH_X64

  // Remember all values from all configurations.
  Simd128 results[] = {
      // Liftoff does not special-handle SIMD constants, so we only test this
      // one Liftoff mode (but with a dynamic amount of preconsumed registers).
      GetTernOpResult<InputLocations<kConstant, kConstant, kConstant>>(
          TestExecutionTier::kLiftoff, opcode, inputs,
          preconsumed_liftoff_regs),

      // Different Turbofan configs, embedding inputs as constants or having
      // dynamic inputs.
      // - all inputs constant
      GetTernOpResult<InputLocations<kConstant, kConstant, kConstant>>(
          TestExecutionTier::kTurbofan, opcode, inputs),
      // - first input constant, rest dynamic
      GetTernOpResult<InputLocations<kConstant, kDynamic, kDynamic>>(
          TestExecutionTier::kTurbofan, opcode, inputs),
      // - second input constant, rest dynamic
      GetTernOpResult<InputLocations<kConstant, kDynamic, kConstant>>(
          TestExecutionTier::kTurbofan, opcode, inputs),
      // - third input constant, rest dynamic
      GetTernOpResult<InputLocations<kDynamic, kDynamic, kConstant>>(
          TestExecutionTier::kTurbofan, opcode, inputs),
      // - all inputs dynamic
      GetTernOpResult<InputLocations<kDynamic, kDynamic, kDynamic>>(
          TestExecutionTier::kTurbofan, opcode, inputs)};

  ASSERT_TRUE(AllResultsEqual<Simd128>(base::VectorOf(results)))
      << absl::StrFormat("Operation %s on inputs %v, %v, %v\n",
                         WasmOpcodes::OpcodeName(opcode), inputs[0], inputs[1],
                         inputs[2])
      << "Different results for different configs: "
      << PrintCollection(base::VectorOf(results));
}

inline fuzztest::Domain<Simd128> ArbitrarySimd() {
  return fuzztest::ReversibleMap(
      // Mapping function.
      [](Simd128::int32x4 bits) { return Simd128{bits}; },
      // Inverse mapping function, for mapping back initial seeds.
      [](Simd128 value) { return std::optional{std::tuple{value.to_i32x4()}}; },
      // Input to the mapping function.
      fuzztest::ArrayOf<4>(fuzztest::Arbitrary<int32_t>()));
}

constexpr std::array kTernOps = {kExprS128Select,
                                 kExprF32x4Qfma,
                                 kExprF32x4Qfms,
                                 kExprF64x2Qfma,
                                 kExprF64x2Qfms,
                                 kExprI8x16RelaxedLaneSelect,
                                 kExprI16x8RelaxedLaneSelect,
                                 kExprI32x4RelaxedLaneSelect,
                                 kExprI64x2RelaxedLaneSelect,
                                 kExprI32x4DotI8x16I7x16AddS};

constexpr std::array kSkippedTernOps = {kExprF16x8Qfma, kExprF16x8Qfms};

// Check that FP16 is still experimental; once we ship it we want to include the
// fp16 instructions in `kTernOps`.
#define IS_EXPERIMENTAL_FP16(name, ...) \
  +(std::string_view(#name) == "fp16" ? 1 : 0)
static_assert(FOREACH_EXPERIMENTAL_FEATURE_FLAG(IGNORE_NON_WASM_FEATURE,
                                                IS_EXPERIMENTAL_FP16,
                                                IGNORE_NON_WASM_FEATURE) == 1,
              "move fp16 instructions to kTernOps before shipping fp16");
#undef IS_EXPERIMENTAL_FP16

// Check that we covered all SIMD ternary opcodes.
#define CHECK_SIMD_TERNOP(name, opcode, sig, ...)                              \
  static_assert((std::string_view(#sig) == "s_sss") ==                         \
                std::count(kTernOps.begin(), kTernOps.end(), kExpr##name) +    \
                    std::count(kSkippedTernOps.begin(), kSkippedTernOps.end(), \
                               kExpr##name));
FOREACH_SIMD_OPCODE(CHECK_SIMD_TERNOP)
#undef CHECK_SIMD_TERNOP

constexpr Simd128 kSimdQuietNanF32WithPayload1 =
    Simd128::Splat(static_cast<int32_t>(0x7fc00002));
constexpr Simd128 kSimdQuietNanF32WithPayload2 =
    Simd128::Splat(static_cast<int32_t>(0x7fc00001));
constexpr Simd128 kSimdQuietNanF64WithPayload1 =
    Simd128::Splat(static_cast<int64_t>(0x7ff8000000000001));
constexpr Simd128 kSimdQuietNanF64WithPayload2 =
    Simd128::Splat(static_cast<int64_t>(0x7ff8000000000002));
constexpr std::tuple<WasmOpcode, std::array<Simd128, 3>, int, bool>
    kTernOpSeeds[]{
        {kExprF32x4Qfms,
         {kSimdQuietNanF32WithPayload1, kSimdQuietNanF32WithPayload2,
          Simd128::Splat(int32_t{1})},
         7 % SimdCrossCompilerDeterminismTest::kMaxPreconsumedLiftoffRegs,
         true},
        {kExprF64x2Qfma,
         {kSimdQuietNanF64WithPayload1, kSimdQuietNanF64WithPayload2,
          Simd128::Splat(int64_t{1})},
         7 % SimdCrossCompilerDeterminismTest::kMaxPreconsumedLiftoffRegs,
         true},
        {kExprI32x4DotI8x16I7x16AddS,
         {Simd128::Splat(int8_t{-128}), Simd128::Splat(int8_t{-128}),
          Simd128::Splat(int32_t{42})},
         0,
         true}};

V8_FUZZ_TEST_F(SimdCrossCompilerDeterminismTest, TestTernOp)
    .WithDomains(
        // opcode
        fuzztest::ElementOf<WasmOpcode>(kTernOps),
        // inputs
        fuzztest::ArrayOf<3>(ArbitrarySimd()),
        // preconsumed_liftoff_regs
        fuzztest::InRange(
            0, SimdCrossCompilerDeterminismTest::kMaxPreconsumedLiftoffRegs),
        // allow_avx
        fuzztest::Arbitrary<bool>())
    .WithSeeds(kTernOpSeeds);

void SimdCrossCompilerDeterminismTest::TestHalvingAdd(
    WasmOpcode add_opcode, WasmOpcode shift_opcode, WasmOpcode bitwise_opcode,
    WasmOpcode shifted_bitwise_opcode, std::array<Simd128, 2> inputs,
    int32_t shift, uint8_t operand_choices, int preconsumed_liftoff_regs,
    bool allow_avx) {
#if V8_TARGET_ARCH_IA32 || V8_TARGET_ARCH_X64
  AVXSupport avx_support(allow_avx);
#endif  // V8_TARGET_ARCH_IA32 || V8_TARGET_ARCH_X64

  Simd128 results[] = {
      // Liftoff reference.
      GetHalvingAddResult<InputLocations<kConstant, kConstant>>(
          TestExecutionTier::kLiftoff, add_opcode, shift_opcode, bitwise_opcode,
          shifted_bitwise_opcode, inputs, shift, operand_choices,
          preconsumed_liftoff_regs),
      // Use both constant folding and mixed input.
      GetHalvingAddResult<InputLocations<kConstant, kConstant>>(
          TestExecutionTier::kTurbofan, add_opcode, shift_opcode,
          bitwise_opcode, shifted_bitwise_opcode, inputs, shift,
          operand_choices),
      GetHalvingAddResult<InputLocations<kConstant, kDynamic>>(
          TestExecutionTier::kTurbofan, add_opcode, shift_opcode,
          bitwise_opcode, shifted_bitwise_opcode, inputs, shift,
          operand_choices),
      GetHalvingAddResult<InputLocations<kDynamic, kConstant>>(
          TestExecutionTier::kTurbofan, add_opcode, shift_opcode,
          bitwise_opcode, shifted_bitwise_opcode, inputs, shift,
          operand_choices),
      // Dynamic inputs to stop the pattern being constant-folded.
      GetHalvingAddResult<InputLocations<kDynamic, kDynamic>>(
          TestExecutionTier::kTurbofan, add_opcode, shift_opcode,
          bitwise_opcode, shifted_bitwise_opcode, inputs, shift,
          operand_choices)};

  ASSERT_TRUE(AllResultsEqual<Simd128>(base::VectorOf(results)))
      << absl::StrFormat(
             "HalvingAdd with arithmetic %s, shift %s, bitwise %s, shifted "
             "bitwise %s, shift %d, operand_choices %d on inputs %v, %v\n",
             WasmOpcodes::OpcodeName(add_opcode),
             WasmOpcodes::OpcodeName(shift_opcode),
             WasmOpcodes::OpcodeName(bitwise_opcode),
             WasmOpcodes::OpcodeName(shifted_bitwise_opcode), shift,
             operand_choices, inputs[0], inputs[1])
      << "Different results for different configs: "
      << PrintCollection(base::VectorOf(results));
}

constexpr std::array kHalvingAddArithmeticOps = {
    kExprI8x16Add, kExprI8x16Sub, kExprI16x8Add, kExprI16x8Sub,
    kExprI32x4Add, kExprI32x4Sub, kExprI64x2Add, kExprI64x2Sub};

constexpr std::array kHalvingAddShiftOps = {
    kExprI8x16Shl,  kExprI8x16ShrS, kExprI8x16ShrU, kExprI16x8Shl,
    kExprI16x8ShrS, kExprI16x8ShrU, kExprI32x4Shl,  kExprI32x4ShrS,
    kExprI32x4ShrU, kExprI64x2Shl,  kExprI64x2ShrS, kExprI64x2ShrU};

constexpr std::array kHalvingAddBitwiseOps = {kExprS128And, kExprS128Or,
                                              kExprS128Xor};

// Use signed min/max values to check handling of unsigned sum overflows.
constexpr std::array<Simd128, 2> kHalvingAddInputs8 = {
    Simd128{Simd128::int8x16{-128, 127, -1, 0, 1, -128, 127, -3, -128, 127, -1,
                             0, 1, -128, 127, -3}},
    Simd128{Simd128::int8x16{-128, 127, -1, -1, 0, 127, -128, 0, -128, 127, -1,
                             -1, 0, 127, -128, 0}}};
constexpr std::array<Simd128, 2> kHalvingAddInputs16 = {
    Simd128{Simd128::int16x8{-32768, 32767, -1, 0, 1, -32768, 32767, -3}},
    Simd128{Simd128::int16x8{-32768, 32767, -1, -1, 0, 32767, -32768, 0}}};
constexpr std::array<Simd128, 2> kHalvingAddInputs32 = {
    Simd128{Simd128::int32x4{INT32_MIN, INT32_MAX, -1, -3}},
    Simd128{Simd128::int32x4{INT32_MIN, INT32_MAX, -1, 0}}};

constexpr std::tuple<WasmOpcode, WasmOpcode, WasmOpcode, WasmOpcode,
                     std::array<Simd128, 2>, int32_t, uint8_t, int, bool>
    kHalvingAddSeeds[] = {
        // Addition.
        {kExprI8x16Add, kExprI8x16ShrS, kExprS128And, kExprS128Xor,
         kHalvingAddInputs8, 1, 10, 0, true},
        {kExprI8x16Add, kExprI8x16ShrU, kExprS128And, kExprS128Xor,
         kHalvingAddInputs8, 9, 9, 0, true},
        {kExprI16x8Add, kExprI16x8ShrS, kExprS128And, kExprS128Xor,
         kHalvingAddInputs16, -15, 6, 0, true},
        {kExprI16x8Add, kExprI16x8ShrU, kExprS128And, kExprS128Xor,
         kHalvingAddInputs16, 17, 5, 0, true},
        {kExprI32x4Add, kExprI32x4ShrS, kExprS128And, kExprS128Xor,
         kHalvingAddInputs32, 33, 26, 0, true},
        {kExprI32x4Add, kExprI32x4ShrU, kExprS128And, kExprS128Xor,
         kHalvingAddInputs32, -31, 25, 0, true},
        {kExprI64x2Add, kExprI64x2ShrS, kExprS128And, kExprS128Xor,
         kHalvingAddInputs32, 1, 22, 0, true},
        {kExprI64x2Add, kExprI64x2ShrU, kExprS128And, kExprS128Xor,
         kHalvingAddInputs32, 65, 21, 0, true},
        // Subtraction.
        {kExprI16x8Sub, kExprI16x8ShrS, kExprS128And, kExprS128Xor,
         kHalvingAddInputs16, 1, 10, 0, true},
        {kExprI32x4Sub, kExprI32x4ShrU, kExprS128And, kExprS128Xor,
         kHalvingAddInputs32, 1, 26, 0, true},
        // Left shifts.
        {kExprI8x16Add, kExprI8x16Shl, kExprS128And, kExprS128Xor,
         kHalvingAddInputs8, 1, 10, 0, true},
        {kExprI16x8Add, kExprI16x8Shl, kExprS128And, kExprS128Xor,
         kHalvingAddInputs16, 1, 10, 0, true},
        {kExprI32x4Add, kExprI32x4Shl, kExprS128And, kExprS128Xor,
         kHalvingAddInputs32, 1, 10, 0, true},
        {kExprI64x2Add, kExprI64x2Shl, kExprS128And, kExprS128Xor,
         kHalvingAddInputs32, 1, 10, 0, true},
        // Alternate bitwise operations.
        {kExprI16x8Add, kExprI16x8ShrS, kExprS128Or, kExprS128Xor,
         kHalvingAddInputs16, 1, 10, 0, true},
        {kExprI16x8Add, kExprI16x8ShrS, kExprS128And, kExprS128Or,
         kHalvingAddInputs16, 1, 10, 0, true},
        {kExprI16x8Add, kExprI16x8ShrS, kExprS128Xor, kExprS128And,
         kHalvingAddInputs16, 1, 10, 0, true},
        {kExprI16x8Add, kExprI8x16ShrS, kExprS128And, kExprS128Xor,
         kHalvingAddInputs16, 1, 10, 0, true},
        // Mismatched input pairs between 'xor' and 'and' operations.
        {kExprI32x4Add, kExprI32x4ShrS, kExprS128And, kExprS128Xor,
         kHalvingAddInputs32, 1, 2, 0, true},
        {kExprI32x4Add, kExprI32x4ShrU, kExprS128And, kExprS128Xor,
         kHalvingAddInputs32, 1, 14, 0, true},
        {kExprI32x4Add, kExprI32x4ShrS, kExprS128And, kExprS128Xor,
         kHalvingAddInputs32, 1, 8, 0, true},
        // All operands are lhs or rhs.
        {kExprI8x16Add, kExprI8x16ShrS, kExprS128And, kExprS128Xor,
         kHalvingAddInputs8, 1, 0, 0, true},
        {kExprI16x8Add, kExprI16x8ShrU, kExprS128And, kExprS128Xor,
         kHalvingAddInputs16, 1, 31, 0, true}};

V8_FUZZ_TEST_F(SimdCrossCompilerDeterminismTest, TestHalvingAdd)
    .WithDomains(
        // 64-bit to test the fallback, S/UHADD supports 8, 16 and 32-bit lanes.
        fuzztest::ElementOf<WasmOpcode>(kHalvingAddArithmeticOps),
        fuzztest::ElementOf<WasmOpcode>(kHalvingAddShiftOps),
        fuzztest::ElementOf<WasmOpcode>(kHalvingAddBitwiseOps),
        fuzztest::ElementOf<WasmOpcode>(kHalvingAddBitwiseOps),
        fuzztest::ArrayOf<2>(ArbitrarySimd()),
        // Check the optimization only runs for shifts of 1.
        fuzztest::OneOf(fuzztest::ElementOf<int32_t>({1, 9, 17, 33, 65, -7, -15,
                                                      -31, -63}),
                        fuzztest::Arbitrary<int32_t>()),
        fuzztest::InRange<uint8_t>(0, 31),
        fuzztest::InRange(
            0, SimdCrossCompilerDeterminismTest::kMaxPreconsumedLiftoffRegs),
        fuzztest::Arbitrary<bool>())
    .WithSeeds(kHalvingAddSeeds);

void SimdCrossCompilerDeterminismTest::TestExtMulPairwiseTree(
    std::array<Simd128, 4> inputs, FuzzExtMulPairwiseTree tree,
    int preconsumed_liftoff_regs, bool allow_avx) {
#if V8_TARGET_ARCH_IA32 || V8_TARGET_ARCH_X64
  AVXSupport avx_support(allow_avx);
#endif  // V8_TARGET_ARCH_IA32 || V8_TARGET_ARCH_X64

  // Remember all values from all configurations.
  Simd128 results[] = {
      // Liftoff does not special-handle SIMD constants, so we only test this
      // one Liftoff mode (but with a dynamic amount of preconsumed registers).
      GetExtMulPairwiseTreeResult<
          InputLocations<kConstant, kConstant, kConstant, kConstant>>(
          TestExecutionTier::kLiftoff, inputs, tree, preconsumed_liftoff_regs),

      // Different Turbofan configs, embedding inputs as constants or having
      // dynamic inputs.
      // - all inputs constant
      GetExtMulPairwiseTreeResult<
          InputLocations<kConstant, kConstant, kConstant, kConstant>>(
          TestExecutionTier::kTurbofan, inputs, tree),
      // - first two inputs constant, rest dynamic
      GetExtMulPairwiseTreeResult<
          InputLocations<kConstant, kConstant, kDynamic, kDynamic>>(
          TestExecutionTier::kTurbofan, inputs, tree),
      // - first two inputs dynamic, rest constant
      GetExtMulPairwiseTreeResult<
          InputLocations<kDynamic, kDynamic, kConstant, kConstant>>(
          TestExecutionTier::kTurbofan, inputs, tree),
      // - all inputs dynamic
      GetExtMulPairwiseTreeResult<
          InputLocations<kDynamic, kDynamic, kDynamic, kDynamic>>(
          TestExecutionTier::kTurbofan, inputs, tree)};

  ASSERT_TRUE(AllResultsEqual<Simd128>(base::VectorOf(results)))
      << absl::StrFormat(
             "ExtMulPairwiseTree pattern on inputs %v, %v, %v, and %v\n",
             inputs[0], inputs[1], inputs[2], inputs[3])
      << "Different results for different configs: "
      << PrintCollection(base::VectorOf(results));
}

constexpr FuzzExtMulPairwiseTree kDotI8x16SAddReduceTree = {
    {kExprI16x8ExtMulLowI8x16S, kExprI32x4ExtAddPairwiseI16x8S, 0, 1},
    {kExprI16x8ExtMulHighI8x16S, kExprI32x4ExtAddPairwiseI16x8S, 0, 1},
    kExprI32x4Add,
    2,
    false,
    kExprI32x4Add,
    true};

constexpr FuzzExtMulPairwiseTree kDotI8x16SAddReduceTreeWithSideUser = {
    {kExprI16x8ExtMulLowI8x16S, kExprI32x4ExtAddPairwiseI16x8S, 0, 1},
    {kExprI16x8ExtMulHighI8x16S, kExprI32x4ExtAddPairwiseI16x8S, 0, 1},
    kExprI32x4Add,
    2,
    true,
    kExprI32x4Add,
    false};

constexpr FuzzExtMulPairwiseTree kDotI8x16UAddReduceTree = {
    {kExprI16x8ExtMulLowI8x16U, kExprI32x4ExtAddPairwiseI16x8U, 0, 1},
    {kExprI16x8ExtMulHighI8x16U, kExprI32x4ExtAddPairwiseI16x8U, 0, 1},
    kExprI32x4Add,
    2,
    false,
    kExprI32x4Add,
    true};

constexpr FuzzExtMulPairwiseTree kDotI8x16UAddReduceTreeWithSideUser = {
    {kExprI16x8ExtMulLowI8x16U, kExprI32x4ExtAddPairwiseI16x8U, 0, 1},
    {kExprI16x8ExtMulHighI8x16U, kExprI32x4ExtAddPairwiseI16x8U, 0, 1},
    kExprI32x4Add,
    2,
    true,
    kExprI32x4Add,
    false};

inline fuzztest::Domain<FuzzExtMulPairwiseTree> ExtMulPairwiseTree() {
  // ExtMul opcodes cover both input widths, signedness variants, and low/high
  // halves. Pairing these independently with the pairwise-add opcodes below
  // lets the fuzzer exercise a broad set of wasm SIMD shapes.
  constexpr std::array kExtMulOps = {
      kExprI16x8ExtMulLowI8x16S, kExprI16x8ExtMulHighI8x16S,
      kExprI16x8ExtMulLowI8x16U, kExprI16x8ExtMulHighI8x16U,
      kExprI32x4ExtMulLowI16x8S, kExprI32x4ExtMulHighI16x8S,
      kExprI32x4ExtMulLowI16x8U, kExprI32x4ExtMulHighI16x8U};

  // Pairwise-add opcodes are generated separately from extmul opcodes because
  // this test is interested in compiler determinism across many SIMD trees, not
  // only the hand-written dot-product-shaped trees below.
  constexpr std::array kExtAddPairwiseOps = {
      kExprI16x8ExtAddPairwiseI8x16S, kExprI16x8ExtAddPairwiseI8x16U,
      kExprI32x4ExtAddPairwiseI16x8S, kExprI32x4ExtAddPairwiseI16x8U};

  // After the two extmul/pairwise branches are added together, optionally feed
  // that root through another SIMD binop. All selected opcodes have s128 inputs
  // and s128 results, so they fit the same generated bytecode shape.
  constexpr std::array kExtMulPairwiseFinalBinOps = {
      kExprS128And,  kExprS128Or,   kExprS128Xor,  kExprI8x16Add,
      kExprI8x16Sub, kExprI16x8Add, kExprI16x8Sub, kExprI32x4Add,
      kExprI32x4Sub, kExprI64x2Add, kExprI64x2Sub};

  // Model a tree as simple scalar choices so fuzztest can mutate and shrink
  // each opcode, input-local index, and optional side user independently.
  auto random_tree = fuzztest::Map(
      [](WasmOpcode left_extmul_opcode, WasmOpcode left_pairwise_opcode,
         uint8_t left_lhs, uint8_t left_rhs, WasmOpcode right_extmul_opcode,
         WasmOpcode right_pairwise_opcode, uint8_t right_lhs, uint8_t right_rhs,
         WasmOpcode final_binop_opcode, uint8_t final_rhs_local,
         bool use_root_add_again, WasmOpcode root_add_reuse_binop_opcode,
         bool suppress_final_binop) {
        auto make_branch = [](WasmOpcode extmul_opcode,
                              WasmOpcode pairwise_opcode, uint8_t local_lhs,
                              uint8_t local_rhs) {
          return FuzzExtMulPairwiseOp{extmul_opcode, pairwise_opcode, local_lhs,
                                      local_rhs};
        };
        return FuzzExtMulPairwiseTree{
            make_branch(left_extmul_opcode, left_pairwise_opcode, left_lhs,
                        left_rhs),
            make_branch(right_extmul_opcode, right_pairwise_opcode, right_lhs,
                        right_rhs),
            final_binop_opcode,
            final_rhs_local,
            use_root_add_again,
            root_add_reuse_binop_opcode,
            suppress_final_binop};
      },
      fuzztest::ElementOf<WasmOpcode>(kExtMulOps),
      fuzztest::ElementOf<WasmOpcode>(kExtAddPairwiseOps),
      // Branch inputs refer to the four initial s128 locals loaded from the
      // fuzzed Simd128 inputs.
      fuzztest::InRange<uint8_t>(0, 3), fuzztest::InRange<uint8_t>(0, 3),
      fuzztest::ElementOf<WasmOpcode>(kExtMulOps),
      fuzztest::ElementOf<WasmOpcode>(kExtAddPairwiseOps),
      fuzztest::InRange<uint8_t>(0, 3), fuzztest::InRange<uint8_t>(0, 3),
      fuzztest::ElementOf<WasmOpcode>(kExtMulPairwiseFinalBinOps),
      // When the optional final binop is emitted, its RHS is another one of
      // the four original s128 input locals.
      fuzztest::InRange<uint8_t>(0, 3), fuzztest::Arbitrary<bool>(),
      fuzztest::ElementOf<WasmOpcode>(kExtMulPairwiseFinalBinOps),
      fuzztest::Arbitrary<bool>());

  // Always include focused dot-product-shaped trees in addition to the fully
  // random tree so shrinking can land on known interesting patterns.
  return fuzztest::OneOf(fuzztest::Just(kDotI8x16SAddReduceTree),
                         fuzztest::Just(kDotI8x16SAddReduceTreeWithSideUser),
                         fuzztest::Just(kDotI8x16UAddReduceTree),
                         fuzztest::Just(kDotI8x16UAddReduceTreeWithSideUser),
                         random_tree);
}

V8_FUZZ_TEST_F(SimdCrossCompilerDeterminismTest, TestExtMulPairwiseTree)
    .WithDomains(
        // inputs
        fuzztest::ArrayOf<4>(ArbitrarySimd()),
        // tree
        ExtMulPairwiseTree(),
        // preconsumed_liftoff_regs
        fuzztest::InRange(
            0, SimdCrossCompilerDeterminismTest::kMaxPreconsumedLiftoffRegs),
        // allow_avx
        fuzztest::Arbitrary<bool>());

void SimdCrossCompilerDeterminismTest::TestShuffleTree(
    WasmOpcode binop, WasmOpcode unop, WasmOpcode ternop,
    std::array<Simd128, 4> inputs, std::array<uint8_t, kSimd128Size> shuffle0,
    std::array<uint8_t, kSimd128Size> shuffle1,
    std::array<uint8_t, kSimd128Size> shuffle2,
    std::array<uint8_t, kSimd128Size> shuffle3,
    std::array<uint8_t, kSimd128Size> shuffle4,
    std::array<uint8_t, kSimd128Size> shuffle5, int preconsumed_liftoff_regs,
    bool allow_avx) {
#if V8_TARGET_ARCH_IA32 || V8_TARGET_ARCH_X64
  AVXSupport avx_support(allow_avx);
#endif  // V8_TARGET_ARCH_IA32 || V8_TARGET_ARCH_X64

  // Remember all values from all configurations.
  Simd128 results[] = {
      // Liftoff does not special-handle SIMD constants, so we only test this
      // one Liftoff mode (but with a dynamic amount of preconsumed registers).
      GetShuffleTreeResult<
          InputLocations<kConstant, kConstant, kConstant, kConstant>>(
          TestExecutionTier::kLiftoff, binop, unop, ternop, inputs, shuffle0,
          shuffle1, shuffle2, shuffle3, shuffle4, shuffle5,
          preconsumed_liftoff_regs),

      // Different Turbofan configs, embedding inputs as constants or having
      // dynamic inputs.
      // - input constant
      GetShuffleTreeResult<
          InputLocations<kConstant, kConstant, kConstant, kConstant>>(
          TestExecutionTier::kTurbofan, binop, unop, ternop, inputs, shuffle0,
          shuffle1, shuffle2, shuffle3, shuffle4, shuffle5),
      // - input dynamic
      GetShuffleTreeResult<
          InputLocations<kDynamic, kDynamic, kDynamic, kDynamic, kDynamic>>(
          TestExecutionTier::kTurbofan, binop, unop, ternop, inputs, shuffle0,
          shuffle1, shuffle2, shuffle3, shuffle4, shuffle5)};

  ASSERT_TRUE(AllResultsEqual<Simd128>(base::VectorOf(results)))
      << absl::StrFormat(
             "Operations: %s, %s, %s\n"
             "Shuffles: %v, %v, %v, %v, %v and %v\n",
             WasmOpcodes::OpcodeName(binop), WasmOpcodes::OpcodeName(unop),
             WasmOpcodes::OpcodeName(ternop),
             *reinterpret_cast<Simd128*>(shuffle0.data()),
             *reinterpret_cast<Simd128*>(shuffle1.data()),
             *reinterpret_cast<Simd128*>(shuffle2.data()),
             *reinterpret_cast<Simd128*>(shuffle3.data()),
             *reinterpret_cast<Simd128*>(shuffle4.data()),
             *reinterpret_cast<Simd128*>(shuffle5.data()))
      << "Different results for different configs: "
      << PrintCollection(base::VectorOf(results));
}

constexpr std::array kBinOps = {
    kExprI8x16Eq,
    kExprI8x16Ne,
    kExprI8x16LtS,
    kExprI8x16LtU,
    kExprI8x16GtS,
    kExprI8x16GtU,
    kExprI8x16LeS,
    kExprI8x16LeU,
    kExprI8x16GeS,
    kExprI8x16GeU,
    kExprI16x8Eq,
    kExprI16x8Ne,
    kExprI16x8LtS,
    kExprI16x8LtU,
    kExprI16x8GtS,
    kExprI16x8GtU,
    kExprI16x8LeS,
    kExprI16x8LeU,
    kExprI16x8GeS,
    kExprI16x8GeU,
    kExprI32x4Eq,
    kExprI32x4Ne,
    kExprI32x4LtS,
    kExprI32x4LtU,
    kExprI32x4GtS,
    kExprI32x4GtU,
    kExprI32x4LeS,
    kExprI32x4LeU,
    kExprI32x4GeS,
    kExprI32x4GeU,
    kExprF32x4Eq,
    kExprF32x4Ne,
    kExprF32x4Lt,
    kExprF32x4Gt,
    kExprF32x4Le,
    kExprF32x4Ge,
    kExprF64x2Eq,
    kExprF64x2Ne,
    kExprF64x2Lt,
    kExprF64x2Gt,
    kExprF64x2Le,
    kExprF64x2Ge,
    kExprS128And,
    kExprS128AndNot,
    kExprS128Or,
    kExprS128Xor,
    kExprI8x16Add,
    kExprI8x16AddSatS,
    kExprI8x16AddSatU,
    kExprI8x16Sub,
    kExprI8x16SubSatS,
    kExprI8x16SubSatU,
    kExprI8x16MinS,
    kExprI8x16MinU,
    kExprI8x16MaxS,
    kExprI8x16MaxU,
    kExprI8x16RoundingAverageU,
    kExprI8x16SConvertI16x8,
    kExprI8x16UConvertI16x8,
    kExprI16x8Q15MulRSatS,
    kExprI16x8Add,
    kExprI16x8AddSatS,
    kExprI16x8AddSatU,
    kExprI16x8Sub,
    kExprI16x8SubSatS,
    kExprI16x8SubSatU,
    kExprI16x8Mul,
    kExprI16x8MinS,
    kExprI16x8MinU,
    kExprI16x8MaxS,
    kExprI16x8MaxU,
    kExprI16x8RoundingAverageU,
    kExprI16x8ExtMulLowI8x16S,
    kExprI16x8ExtMulHighI8x16S,
    kExprI16x8ExtMulLowI8x16U,
    kExprI16x8ExtMulHighI8x16U,
    kExprI16x8SConvertI32x4,
    kExprI16x8UConvertI32x4,
    kExprI32x4Add,
    kExprI32x4Sub,
    kExprI32x4Mul,
    kExprI32x4MinS,
    kExprI32x4MinU,
    kExprI32x4MaxS,
    kExprI32x4MaxU,
    kExprI32x4DotI16x8S,
    kExprI32x4ExtMulLowI16x8S,
    kExprI32x4ExtMulHighI16x8S,
    kExprI32x4ExtMulLowI16x8U,
    kExprI32x4ExtMulHighI16x8U,
    kExprI64x2Add,
    kExprI64x2Sub,
    kExprI64x2Mul,
    kExprI64x2Eq,
    kExprI64x2Ne,
    kExprI64x2LtS,
    kExprI64x2GtS,
    kExprI64x2LeS,
    kExprI64x2GeS,
    kExprI64x2ExtMulLowI32x4S,
    kExprI64x2ExtMulHighI32x4S,
    kExprI64x2ExtMulLowI32x4U,
    kExprI64x2ExtMulHighI32x4U,
    kExprF32x4Add,
    kExprF32x4Sub,
    kExprF32x4Mul,
    kExprF32x4Min,
    kExprF32x4Max,
    kExprF32x4Pmin,
    kExprF32x4Pmax,
    kExprF64x2Add,
    kExprF64x2Sub,
    kExprF64x2Mul,
    kExprF64x2Min,
    kExprF64x2Max,
    kExprF64x2Pmin,
    kExprF64x2Pmax,
};

constexpr std::array kUnOps = {
    kExprS128Not,
    kExprF32x4DemoteF64x2Zero,
    kExprF64x2PromoteLowF32x4,
    kExprI8x16Abs,
    kExprI8x16Neg,
    kExprI8x16Popcnt,
    kExprF32x4Ceil,
    kExprF32x4Floor,
    kExprF32x4Trunc,
    kExprF32x4NearestInt,
    kExprF64x2Ceil,
    kExprF64x2Floor,
    kExprF64x2Trunc,
    kExprI16x8ExtAddPairwiseI8x16S,
    kExprI16x8ExtAddPairwiseI8x16U,
    kExprI32x4ExtAddPairwiseI16x8S,
    kExprI32x4ExtAddPairwiseI16x8U,
    kExprI16x8Abs,
    kExprI16x8Neg,
    kExprI16x8SConvertI8x16Low,
    kExprI16x8SConvertI8x16High,
    kExprI16x8UConvertI8x16Low,
    kExprI16x8UConvertI8x16High,
    kExprF64x2NearestInt,
    kExprI32x4Abs,
    kExprI32x4Neg,
    kExprI32x4SConvertI16x8Low,
    kExprI32x4SConvertI16x8High,
    kExprI32x4UConvertI16x8Low,
    kExprI32x4UConvertI16x8High,
    kExprI64x2SConvertI32x4Low,
    kExprI64x2SConvertI32x4High,
    kExprI64x2UConvertI32x4Low,
    kExprI64x2UConvertI32x4High,
    kExprI64x2Abs,
    kExprI64x2Neg,
    kExprF32x4Abs,
    kExprF32x4Neg,
    kExprF32x4Sqrt,
    kExprF64x2Abs,
    kExprF64x2Neg,
    kExprF64x2Sqrt,
    kExprI32x4SConvertF32x4,
    kExprI32x4UConvertF32x4,
    kExprF32x4SConvertI32x4,
    kExprF32x4UConvertI32x4,
    kExprI32x4TruncSatF64x2SZero,
    kExprI32x4TruncSatF64x2UZero,
    kExprF64x2ConvertLowI32x4S,
    kExprF64x2ConvertLowI32x4U,
};

V8_FUZZ_TEST_F(SimdCrossCompilerDeterminismTest, TestShuffleTree)
    .WithDomains(
        // binop
        fuzztest::ElementOf<WasmOpcode>(kBinOps),
        // unop
        fuzztest::ElementOf<WasmOpcode>(kUnOps),
        // ternop
        fuzztest::ElementOf<WasmOpcode>(kTernOps),
        // inputs
        fuzztest::ArrayOf<4>(ArbitrarySimd()),
        // shuffle 0
        fuzztest::ArrayOf<kSimd128Size>(fuzztest::InRange<uint8_t>(0, 31)),
        // shuffle 1
        fuzztest::ArrayOf<kSimd128Size>(fuzztest::InRange<uint8_t>(0, 31)),
        // shuffle 2
        fuzztest::ArrayOf<kSimd128Size>(fuzztest::InRange<uint8_t>(0, 31)),
        // shuffle 3
        fuzztest::ArrayOf<kSimd128Size>(fuzztest::InRange<uint8_t>(0, 31)),
        // shuffle 4
        fuzztest::ArrayOf<kSimd128Size>(fuzztest::InRange<uint8_t>(0, 31)),
        // shuffle 5
        fuzztest::ArrayOf<kSimd128Size>(fuzztest::InRange<uint8_t>(0, 31)),
        // preconsumed_liftoff_regs
        fuzztest::InRange(
            0, SimdCrossCompilerDeterminismTest::kMaxPreconsumedLiftoffRegs),
        // allow_avx
        fuzztest::Arbitrary<bool>());

void SimdCrossCompilerDeterminismTest::Test32x4BinopTree(
    WasmOpcode opcode, WasmOpcode additional_opcode, Simd128 input,
    std::vector<FuzzBinopOp> random_binop_ops) {
  // Remember all values from all configurations.
  int32_t results[] = {
      // Liftoff does not special-handle SIMD constants, so we only test this
      // one Liftoff mode (but with a dynamic amount of preconsumed registers).
      Get32x4BinopTreeResult<InputLocations<kConstant>>(
          TestExecutionTier::kLiftoff, opcode, additional_opcode, input,
          random_binop_ops),

      // Different Turbofan configs, embedding inputs as constants or having
      // dynamic inputs.
      // - input constant
      Get32x4BinopTreeResult<InputLocations<kConstant>>(
          TestExecutionTier::kTurbofan, opcode, additional_opcode, input,
          random_binop_ops),
      // - input dynamic
      Get32x4BinopTreeResult<InputLocations<kDynamic>>(
          TestExecutionTier::kTurbofan, opcode, additional_opcode, input,
          random_binop_ops),
  };

  ASSERT_TRUE(AllResultsEqual<int32_t>(base::VectorOf(results)))
      << absl::StrFormat("Operation %s on input %v\n",
                         WasmOpcodes::OpcodeName(opcode), input)
      << "Different results for different configs: "
      << PrintCollection(base::VectorOf(results));
}

inline fuzztest::Domain<FuzzBinopOp> ArbitraryBinopStructure() {
  return fuzztest::ConstructorOf<FuzzBinopOp>(
      fuzztest::InRange(0, MAX_NUM_FUZZ_BINOP_NODES + 2),
      fuzztest::InRange(0, MAX_NUM_FUZZ_BINOP_NODES + 2),
      fuzztest::Map(
          // 50% = 0.5 chance to use the positive opcode in 4 cases
          // => 4throot(0.5) = 0.84 chance to use it per case
          [](int p) { return p > 84; }, fuzztest::InRange(0, 100)));
}

constexpr std::array kPositiveScalarBinOps = {
    kExprI32Add,
};
constexpr std::array kScalarBinOps = {
    kExprI32Add,
    kExprI32Sub,
};

// Test a tree of scalar binary operations, on assorted extractlane results.
// This tests turboshaft machine optimization reductions,
// such as AddReduce I32x4 (which goes to ADDV on arm64).
V8_FUZZ_TEST_F(SimdCrossCompilerDeterminismTest, Test32x4BinopTree)
    .WithDomains(
        // positive opcode
        fuzztest::ElementOf<WasmOpcode>(kPositiveScalarBinOps),
        // additional opcode
        fuzztest::ElementOf<WasmOpcode>(kScalarBinOps),
        // input SIMD value
        ArbitrarySimd(),
        // code shape: vector of nodes
        fuzztest::Filter(
            [](const std::vector<FuzzBinopOp>& ops) {
              for (size_t i = 0; i < ops.size(); ++i) {
                if (ops[i].local_lhs > i + 3 || ops[i].local_rhs > i + 3) {
                  return false;
                }
              }
              return true;
            },
            fuzztest::VectorOf(ArbitraryBinopStructure())
                .WithMinSize(2)
                .WithMaxSize(MAX_NUM_FUZZ_BINOP_NODES)));

#undef MAX_NUM_FUZZ_BINOP_NODES

}  // namespace v8::internal::wasm
