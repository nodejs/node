// Copyright 2017 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/compiler/backend/code-generator.h"

#include <algorithm>
#include <optional>
#include <utility>

#include "src/base/utils/random-number-generator.h"
#include "src/codegen/assembler-inl.h"
#include "src/codegen/code-stub-assembler-inl.h"
#include "src/codegen/machine-type.h"
#include "src/codegen/macro-assembler-inl.h"
#include "src/codegen/optimized-compilation-info.h"
#include "src/codegen/register-configuration.h"
#include "src/compiler/backend/instruction.h"
#include "src/compiler/backend/move-optimizer.h"
#include "src/compiler/linkage.h"
#include "src/execution/isolate-inl.h"
#include "src/execution/simulator.h"
#include "src/heap/factory.h"
#include "src/objects/heap-number-inl.h"
#include "src/objects/object-conversions-inl.h"
#include "src/objects/objects-inl.h"
#include "src/objects/smi.h"
#include "test/common/code-assembler-tester.h"
#include "test/common/flag-utils.h"
#include "test/unittests/compiler/codegen-tester.h"
#include "test/unittests/compiler/function-tester.h"
#include "test/unittests/test-utils.h"

#if V8_ENABLE_WEBASSEMBLY
#include "src/compiler/wasm-compiler.h"
#include "src/wasm/function-compiler.h"
#include "src/wasm/wasm-code-pointer-table-inl.h"
#include "src/wasm/wasm-engine.h"
#endif  // V8_ENABLE_WEBASSEMBLY

namespace v8 {
namespace internal {
namespace compiler {
namespace code_generator_unittest {

#define __ assembler.

namespace {

const auto GetRegConfig = RegisterConfiguration::Default;

enum MoveMode { kParallelMoves, kSequentialMoves };

// Whether the layout before and after the moves must be the same.
enum LayoutMode {
  kPreserveLayout,
  kChangeLayout,
};
enum OperandLifetime { kInput, kOutput };

int GetSlotSizeInBytes(MachineRepresentation rep) {
  switch (rep) {
    case MachineRepresentation::kTagged:
      // Spill slots for tagged values are always uncompressed.
      return kSystemPointerSize;
    case MachineRepresentation::kFloat32:
      return kSystemPointerSize;
    case MachineRepresentation::kFloat64:
      return kDoubleSize;
    case MachineRepresentation::kSimd128:
      return kSimd128Size;
    default:
      break;
  }
  UNREACHABLE();
}

// Forward declaration.
Handle<Code> BuildTeardownFunction(
    Isolate* isolate, CallDescriptor* call_descriptor,
    const std::vector<AllocatedOperand>& parameters);

// Build the `setup` function. It takes a code object and a FixedArray as
// parameters and calls the former while passing it each element of the array as
// arguments:
// ~~~
// FixedArray setup(CodeObject* test, FixedArray state_in) {
//   FixedArray state_out = AllocateZeroedFixedArray(state_in.length());
//   // `test` will tail-call to its first parameter which will be `teardown`.
//   return test(teardown, state_out, state_in[0], state_in[1],
//               state_in[2], ...);
// }
// ~~~
//
// This function needs to convert each element of the FixedArray to raw unboxed
// values to pass to the `test` function. The array will have been created using
// `GenerateInitialState()` and needs to be converted in the following way:
//
// | Parameter type | FixedArray element  | Conversion                         |
// |----------------+---------------------+------------------------------------|
// | kTagged        | Smi                 | None.                              |
// | kFloat32       | HeapNumber          | Load value and convert to Float32. |
// | kFloat64       | HeapNumber          | Load value.                        |
// | kSimd128       | FixedArray<Smi>[4]  | Untag each Smi and write the       |
// |                |                     | results into lanes of a new        |
// |                |                     | 128-bit vector.                    |
//
DirectHandle<Code> BuildSetupFunction(
    Isolate* isolate, CallDescriptor* test_call_descriptor,
    CallDescriptor* teardown_call_descriptor,
    std::vector<AllocatedOperand> parameters,
    const std::vector<AllocatedOperand>& results) {
  CodeAssemblerTester tester(isolate, JSParameterCount(2), "setup");
  CodeStubAssembler assembler(tester.state());
  std::vector<Node*> params;
  // The first parameter is always the callee.
  params.push_back(__ Parameter<Object>(1));
  // The parameters of the teardown function are the results of the test
  // function.
  params.push_back(__ HeapConstantNoHole(
      BuildTeardownFunction(isolate, teardown_call_descriptor, results)));
  // First allocate the FixedArray which will hold the final results. Here we
  // should take care of all allocations, meaning we allocate HeapNumbers and
  // FixedArrays representing Simd128 values.
  TNode<FixedArray> state_out =
      __ AllocateZeroedFixedArray(__ IntPtrConstant(results.size()));
  for (int i = 0; i < static_cast<int>(results.size()); i++) {
    switch (results[i].representation()) {
      case MachineRepresentation::kTagged:
        break;
      case MachineRepresentation::kFloat32:
      case MachineRepresentation::kFloat64:
        __ StoreFixedArrayElement(state_out, i, __ AllocateHeapNumber());
        break;
      case MachineRepresentation::kSimd128: {
        TNode<FixedArray> vector =
            __ AllocateZeroedFixedArray(__ IntPtrConstant(4));
        for (int lane = 0; lane < 4; lane++) {
          __ StoreFixedArrayElement(vector, lane, __ SmiConstant(0));
        }
        __ StoreFixedArrayElement(state_out, i, vector);
        break;
      }
      default:
        UNREACHABLE();
    }
  }
  params.push_back(state_out);
  // Then take each element of the initial state and pass them as arguments.
  auto state_in = __ Parameter<FixedArray>(2);
  for (int i = 0; i < static_cast<int>(parameters.size()); i++) {
    Node* element = __ LoadFixedArrayElement(state_in, __ IntPtrConstant(i));
    // Unbox all elements before passing them as arguments.
    switch (parameters[i].representation()) {
      // Tagged parameters are Smis, they do not need unboxing.
      case MachineRepresentation::kTagged:
        break;
      case MachineRepresentation::kFloat32:
        element = __ TruncateFloat64ToFloat32(
            __ LoadHeapNumberValue(__ CAST(element)));
        break;
      case MachineRepresentation::kFloat64:
        element = __ LoadHeapNumberValue(__ CAST(element));
        break;
#if V8_ENABLE_WEBASSEMBLY
      case MachineRepresentation::kSimd128: {
        Node* vector = tester.raw_assembler_for_testing()->AddNode(
            tester.raw_assembler_for_testing()->machine()->I32x4Splat(),
            __ Int32Constant(0));
        for (int lane = 0; lane < 4; lane++) {
          TNode<Int32T> lane_value = __ LoadAndUntagToWord32FixedArrayElement(
              __ CAST(element), __ IntPtrConstant(lane));
          vector = tester.raw_assembler_for_testing()->AddNode(
              tester.raw_assembler_for_testing()->machine()->I32x4ReplaceLane(
                  lane),
              vector, lane_value);
        }
        element = vector;
        break;
      }
#endif  // V8_ENABLE_WEBASSEMBLY
      default:
        UNREACHABLE();
    }
    params.push_back(element);
  }
  __ Return(
      __ UncheckedCast<Object>(tester.raw_assembler_for_testing()->AddNode(
          tester.raw_assembler_for_testing()->common()->Call(
              test_call_descriptor),
          static_cast<int>(params.size()), params.data())));
  return tester.GenerateCodeCloseAndEscape();
}

// Build the `teardown` function. It takes a FixedArray as argument, fills it
// with the rest of its parameters and returns it. The parameters need to be
// consistent with `parameters`.
// ~~~
// FixedArray teardown(CodeObject* /* unused  */, FixedArray result,
//                     // Tagged registers.
//                     Object r0, Object r1, ...,
//                     // FP registers.
//                     Float32 s0, Float64 d1, ...,
//                     // Mixed stack slots.
//                     Float64 mem0, Object mem1, Float32 mem2, ...) {
//   result[0] = r0;
//   result[1] = r1;
//   ...
//   result[..] = s0;
//   ...
//   result[..] = mem0;
//   ...
//   return result;
// }
// ~~~
//
// This function needs to convert its parameters into values fit for a
// FixedArray, essentially reverting what the `setup` function did:
//
// | Parameter type | Parameter value   | Conversion                           |
// |----------------+-------------------+--------------------------------------|
// | kTagged        | Smi or HeapNumber | None.                                |
// | kFloat32       | Raw Float32       | Convert to Float64.                  |
// | kFloat64       | Raw Float64       | None.                                |
// | kSimd128       | Raw Simd128       | Split into 4 Word32 values and tag   |
// |                |                   | them.                                |
//
// Note that it is possible for a `kTagged` value to go from a Smi to a
// HeapNumber. This is because `AssembleMove` will allocate a new HeapNumber if
// it is asked to move a FP constant to a tagged register or slot.
//
// Finally, it is important that this function does not call `RecordWrite` which
// is why "setup" is in charge of all allocations and we are using
// UNSAFE_SKIP_WRITE_BARRIER. The reason for this is that `RecordWrite` may
// clobber the top 64 bits of Simd128 registers. This is the case on x64, ia32
// and Arm64 for example.
Handle<Code> BuildTeardownFunction(
    Isolate* isolate, CallDescriptor* call_descriptor,
    const std::vector<AllocatedOperand>& parameters) {
  CodeAssemblerTester tester(isolate, call_descriptor, "teardown");
  CodeStubAssembler assembler(tester.state());
  auto result_array = __ Parameter<FixedArray>(1);
  for (int i = 0; i < static_cast<int>(parameters.size()); i++) {
    // The first argument is not used and the second is "result_array".
    Node* param = __ UntypedParameter(i + 2);
    switch (parameters[i].representation()) {
      case MachineRepresentation::kTagged:
        __ StoreFixedArrayElement(result_array, i, __ Cast(param),
                                  UNSAFE_SKIP_WRITE_BARRIER);
        break;
      // Box FP values into HeapNumbers.
      case MachineRepresentation::kFloat32:
        param =
            tester.raw_assembler_for_testing()->ChangeFloat32ToFloat64(param);
        [[fallthrough]];
      case MachineRepresentation::kFloat64: {
        __ StoreHeapNumberValue(
            __ Cast(__ LoadFixedArrayElement(result_array, i)),
            __ UncheckedCast<Float64T>(param));
      } break;
#if V8_ENABLE_WEBASSEMBLY
      case MachineRepresentation::kSimd128: {
        TNode<FixedArray> vector =
            __ Cast(__ LoadFixedArrayElement(result_array, i));
        for (int lane = 0; lane < 4; lane++) {
          TNode<Smi> lane_value = __ SmiFromInt32(__ UncheckedCast<Int32T>(
              tester.raw_assembler_for_testing()->AddNode(
                  tester.raw_assembler_for_testing()
                      ->machine()
                      ->I32x4ExtractLane(lane),
                  param)));
          __ StoreFixedArrayElement(vector, lane, lane_value,
                                    UNSAFE_SKIP_WRITE_BARRIER);
        }
        break;
      }
#endif  // V8_ENABLE_WEBASSEMBLY
      default:
        UNREACHABLE();
    }
  }
  __ Return(result_array);
  return tester.GenerateCodeCloseAndEscape();
}

// Print the content of `value`, representing the register or stack slot
// described by `operand`.
void PrintStateValue(std::ostream& os, Isolate* isolate,
                     DirectHandle<Object> value, AllocatedOperand operand) {
  switch (operand.representation()) {
    case MachineRepresentation::kTagged:
      if (IsSmi(*value)) {
        os << Cast<Smi>(*value).value();
      } else {
        os << Object::NumberValue(*value);
      }
      break;
    case MachineRepresentation::kFloat32:
    case MachineRepresentation::kFloat64:
      os << Object::NumberValue(*value);
      break;
    case MachineRepresentation::kSimd128: {
      Tagged<FixedArray> vector = Cast<FixedArray>(*value);
      os << "[";
      for (int lane = 0; lane < 4; lane++) {
        os << Cast<Smi>(vector->get(lane)).value();
        if (lane < 3) {
          os << ", ";
        }
      }
      os << "]";
      break;
    }
    default:
      UNREACHABLE();
  }
  os << " (" << operand.representation() << " ";
  if (operand.location_kind() == AllocatedOperand::REGISTER) {
    os << "register";
  } else {
    DCHECK_EQ(operand.location_kind(), AllocatedOperand::STACK_SLOT);
    os << "stack slot";
  }
  os << ")";
}

bool TestSimd128Moves() { return CpuFeatures::SupportsSimd128(); }

}  // namespace

#undef __

// Representation of a test environment. It describes a set of registers, stack
// slots and constants available to the CodeGeneratorTester to perform moves
// with. It has the ability to randomly generate lists of moves and run the code
// generated by the CodeGeneratorTester.
//
// The following representations are tested:
//   - kTagged
//   - kFloat32
//   - kFloat64
//   - kSimd128 (if supported)
// There is no need to test using Word32 or Word64 as they are the same as
// Tagged as far as the code generator is concerned.
//
// Testing the generated code is achieved by wrapping it around `setup` and
// `teardown` functions, written using the CodeStubAssembler. The key idea here
// is that `teardown` and the generated code share the same custom
// CallDescriptor. This descriptor assigns parameters to either registers or
// stack slot of a given representation and therefore essentially describes the
// environment.
//
// What happens is the following:
//
//   - The `setup` function receives a FixedArray as the initial state. It
//     unpacks it and passes each element as arguments to the generated code
//     `test`. We also pass the `teardown` function as a first argument as well
//     as a newly allocated FixedArray as a second argument which will hold the
//     final results. Thanks to the custom CallDescriptor, registers and stack
//     slots get initialised according to the content of the initial FixedArray.
//
//   - The `test` function performs the list of moves on its parameters and
//     eventually tail-calls to its first parameter, which is the `teardown`
//     function.
//
//   - The `teardown` function receives the final results as a FixedArray, fills
//     it with the rest of its arguments and returns it. Thanks to the
//     tail-call, this is as if the `setup` function called `teardown` directly,
//     except now moves were performed!
//
// .----------------setup--------------------------.
// | Take a FixedArray as parameters with          |
// | all the initial values of registers           |
// | and stack slots.                              | <- CodeStubAssembler
// |                                               |
// | Allocate a new FixedArray `result` with       |
// | initial values.                               |
// |                                               |
// | Call test(teardown, result, state[0],         |
// |           state[1], state[2], ...);           |
// '-----------------------------------------------'
//   |
//   V
// .----------------test-------------------------------.
// | - Move(param3, param42);                          |
// | - Swap(param64, param4);                          |
// | - Move(param2, param6);                           | <- CodeGeneratorTester
// | ...                                               |
// |                                                   |
// | // "teardown" is the first parameter as well as   |
// | // the callee.                                    |
// | TailCall teardown(teardown, result, param2, ...); |
// '---------------------------------------------------'
//   |
//   V
// .----------------teardown---------------------------.
// | Fill in the incoming `result` FixedArray with all |
// | parameters and return it.                         | <- CodeStubAssembler
// '---------------------------------------------------'

class TestEnvironment {
 public:
  // These constants may be tuned to experiment with different environments.

#ifdef V8_TARGET_ARCH_IA32
  static constexpr int kGeneralRegisterCount = 3;
#else
  static constexpr int kGeneralRegisterCount = 4;
#endif
  static constexpr int kDoubleRegisterCount = 6;

  static constexpr int kTaggedSlotCount = 64;
  static constexpr int kFloat32SlotCount = 64;
  static constexpr int kFloat64SlotCount = 64;
  static constexpr int kSimd128SlotCount = 16;

  // TODO(all): Test all types of constants (e.g. ExternalReference and
  // HeapObject).
  static constexpr int kSmiConstantCount = 4;
  static constexpr int kFloatConstantCount = 4;
  static constexpr int kDoubleConstantCount = 4;

  explicit TestEnvironment(Isolate* isolate, Zone* zone,
                           LayoutMode layout_mode = kPreserveLayout)
      : main_isolate_(isolate),
        main_zone_(zone),
        blocks_(1, NewBlock(main_zone(), RpoNumber::FromInt(0)), main_zone()),
        instructions_(main_isolate(), main_zone(), &blocks_),
        rng_(main_isolate()->random_number_generator()),
        layout_mode_(layout_mode),
        supported_reps_({MachineRepresentation::kTagged,
                         MachineRepresentation::kFloat32,
                         MachineRepresentation::kFloat64}) {
    stack_slot_count_ =
        kTaggedSlotCount + kFloat32SlotCount + kFloat64SlotCount;
    if (TestSimd128Moves()) {
      stack_slot_count_ += kSimd128SlotCount;
      supported_reps_.push_back(MachineRepresentation::kSimd128);
    }
    // The "teardown" and "test" functions share the same descriptor with the
    // following signature:
    // ~~~
    // FixedArray f(CodeObject* teardown, FixedArray preallocated_result,
    //              // Tagged registers.
    //              Object, Object, ...,
    //              // FP registers.
    //              Float32, Float64, Simd128, ...,
    //              // Mixed stack slots.
    //              Float64, Object, Float32, Simd128, ...);
    // ~~~
    LocationSignature::Builder test_signature(
        main_zone(), 1,
        2 + kGeneralRegisterCount + kDoubleRegisterCount + stack_slot_count_);
    LocationSignature::Builder teardown_signature(
        main_zone(), 1,
        2 + kGeneralRegisterCount + kDoubleRegisterCount + stack_slot_count_);

    for (auto* sig : {&test_signature, &teardown_signature}) {
      // The first parameter will be the code object of the "teardown"
      // function. This way, the "test" function can tail-call to it.
      sig->AddParam(LinkageLocation::ForRegister(kReturnRegister0.code(),
                                                 MachineType::AnyTagged()));

      // The second parameter will be a pre-allocated FixedArray that the
      // "teardown" function will fill with result and then return. We place
      // this parameter on the first stack argument slot which is always -1. And
      // therefore slots to perform moves on start at -2.
      sig->AddParam(
          LinkageLocation::ForCallerFrameSlot(-1, MachineType::AnyTagged()));
    }

    // Initialise registers.

    // Make sure that the target has enough general purpose registers to
    // generate a call to a CodeObject using this descriptor. We have reserved
    // kReturnRegister0 as the first parameter, and the call will need a
    // register to hold the CodeObject address. So the maximum number of
    // registers left to test with is the number of available registers minus 2.
    DCHECK_LE(kGeneralRegisterCount,
              GetRegConfig()->num_allocatable_general_registers() - 2);

    GenerateLayout(setup_layout_, allocated_slots_in_, &test_signature);
    test_descriptor_ = MakeCallDescriptor(test_signature.Get());

    if (layout_mode_ == kChangeLayout) {
      GenerateLayout(teardown_layout_, allocated_slots_out_,
                     &teardown_signature);
      teardown_descriptor_ = MakeCallDescriptor(teardown_signature.Get());
    }
    // Else, we just reuse the layout and signature of the setup function for
    // the teardown function since they are the same.
  }

  Isolate* main_isolate() { return main_isolate_; }
  Zone* main_zone() { return main_zone_; }

  void AddStackSlots(
      std::vector<AllocatedOperand>& layout,
      std::map<MachineRepresentation, std::vector<AllocatedOperand>>& slots,
      LocationSignature::Builder* sig) {
    // The first stack slot is the FixedArray, start at -2.
    int slot_parameter_n = -2;
    std::map<MachineRepresentation, int> slot_count = {
        {MachineRepresentation::kTagged, kTaggedSlotCount},
        {MachineRepresentation::kFloat32, kFloat32SlotCount},
        {MachineRepresentation::kFloat64, kFloat64SlotCount}};
    if (TestSimd128Moves()) {
      slot_count.emplace(MachineRepresentation::kSimd128, kSimd128SlotCount);
    }

    // Allocate new slots until we run out of them.
    while (std::any_of(slot_count.cbegin(), slot_count.cend(),
                       [](const std::pair<MachineRepresentation, int>& entry) {
                         // True if there are slots left to allocate for this
                         // representation.
                         return entry.second > 0;
                       })) {
      // Pick a random MachineRepresentation from supported_reps_.
      MachineRepresentation rep = CreateRandomMachineRepresentation();
      auto entry = slot_count.find(rep);
      DCHECK_NE(entry, slot_count.end());
      // We may have picked a representation for which all slots have already
      // been allocated.
      if (entry->second > 0) {
        // Keep a map of (MachineRepresentation . std::vector<int>) with
        // allocated slots to pick from for each representation.
        int slot = slot_parameter_n;
        slot_parameter_n -= (GetSlotSizeInBytes(rep) / kSystemPointerSize);
        AddStackSlot(layout, slots, sig, rep, slot);
        entry->second--;
      }
    }
  }

  void GenerateLayout(
      std::vector<AllocatedOperand>& layout,
      std::map<MachineRepresentation, std::vector<AllocatedOperand>>& slots,
      LocationSignature::Builder* sig) {
    RegList general_mask =
        RegList::FromBits(GetRegConfig()->allocatable_general_codes_mask());
    // kReturnRegister0 is used to hold the "teardown" code object, do not
    // generate moves using it.
    general_mask.clear(kReturnRegister0);
    std::unique_ptr<const RegisterConfiguration> registers(
        RegisterConfiguration::RestrictGeneralRegisters(general_mask));

    for (int i = 0; i < kGeneralRegisterCount; i++) {
      int code = registers->GetAllocatableGeneralCode(i);
      AddRegister(layout, sig, MachineRepresentation::kTagged, code);
    }
    // We assume that Double, Float and Simd128 registers alias, depending on
    // kSimpleFPAliasing. For this reason, we allocate a Float, Double and
    // Simd128 together, hence the reason why `kDoubleRegisterCount` should be a
    // multiple of 3 and 2 in case Simd128 is not supported.
    static_assert(
        ((kDoubleRegisterCount % 2) == 0) && ((kDoubleRegisterCount % 3) == 0),
        "kDoubleRegisterCount should be a multiple of two and three.");
    for (int i = 0; i < kDoubleRegisterCount; i += 2) {
      if (kFPAliasing != AliasingKind::kCombine) {
        // Allocate three registers at once if kSimd128 is supported, else
        // allocate in pairs.
        AddRegister(layout, sig, MachineRepresentation::kFloat32,
                    registers->GetAllocatableFloatCode(i));
        AddRegister(layout, sig, MachineRepresentation::kFloat64,
                    registers->GetAllocatableDoubleCode(i + 1));
        if (TestSimd128Moves()) {
          AddRegister(layout, sig, MachineRepresentation::kSimd128,
                      registers->GetAllocatableSimd128Code(i + 2));
          i++;
        }
      } else {
        // Make sure we do not allocate FP registers which alias. To do this, we
        // allocate three 128-bit registers and then convert two of them to a
        // float and a double. With this aliasing scheme, a Simd128 register
        // aliases two Double registers and four Float registers, so we need to
        // scale indexes accordingly:
        //
        //   Simd128 register: q0, q1, q2, q3,  q4, q5
        //                      |   |       |    |
        //                      V   V       V    V
        //   Aliases:          s0, d2, q2, s12, d8, q5
        //
        // This isn't space efficient at all but suits our need.
        static_assert(
            kDoubleRegisterCount < 8,
            "Arm has a q8 and a d16 register but no overlapping s32 register.");
        int first_simd128 = registers->GetAllocatableSimd128Code(i);
        int second_simd128 = registers->GetAllocatableSimd128Code(i + 1);
        AddRegister(layout, sig, MachineRepresentation::kFloat32,
                    first_simd128 * 4);
        AddRegister(layout, sig, MachineRepresentation::kFloat64,
                    second_simd128 * 2);
        if (TestSimd128Moves()) {
          int third_simd128 = registers->GetAllocatableSimd128Code(i + 2);
          AddRegister(layout, sig, MachineRepresentation::kSimd128,
                      third_simd128);
          i++;
        }
      }
    }

    // Initialise random constants.

    // While constants do not know about Smis, we need to be able to
    // differentiate between a pointer to a HeapNumber and an integer. For this
    // reason, we make sure all integers are Smis, including constants.
    for (int i = 0; i < kSmiConstantCount; i++) {
      intptr_t smi_value = static_cast<intptr_t>(
          Smi::FromInt(rng_->NextInt(Smi::kMaxValue)).ptr());
      Constant constant = kSystemPointerSize == 8
                              ? Constant(static_cast<int64_t>(smi_value))
                              : Constant(static_cast<int32_t>(smi_value));
      AddConstant(MachineRepresentation::kTagged, AllocateConstant(constant));
    }
    // Float and Double constants can be moved to both Tagged and FP registers
    // or slots. Register them as compatible with both FP and Tagged
    // destinations.
    for (int i = 0; i < kFloatConstantCount; i++) {
      int virtual_register =
          AllocateConstant(Constant(DoubleToFloat32(rng_->NextDouble())));
      AddConstant(MachineRepresentation::kTagged, virtual_register);
      AddConstant(MachineRepresentation::kFloat32, virtual_register);
    }
    for (int i = 0; i < kDoubleConstantCount; i++) {
      int virtual_register = AllocateConstant(Constant(rng_->NextDouble()));
      AddConstant(MachineRepresentation::kTagged, virtual_register);
      AddConstant(MachineRepresentation::kFloat64, virtual_register);
    }

    // The "teardown" function returns a FixedArray with the resulting state.
    sig->AddReturn(LinkageLocation::ForRegister(kReturnRegister0.code(),
                                                MachineType::AnyTagged()));
    AddStackSlots(layout, slots, sig);
  }

  CallDescriptor* MakeCallDescriptor(LocationSignature* sig) {
    const int kTotalStackParameterCount = stack_slot_count_ + 1;
    return main_zone()->New<CallDescriptor>(
        CallDescriptor::kCallCodeObject,  // kind
        kCodeEntrypointTagForTesting,     // tag
        MachineType::AnyTagged(),         // target MachineType
        LinkageLocation::ForAnyRegister(
            MachineType::AnyTagged()),  // target location
        sig,                            // location_sig
        kTotalStackParameterCount,      // stack_parameter_count
        Operator::kNoProperties,        // properties
        kNoCalleeSaved,                 // callee-saved registers
        kNoCalleeSavedFp,               // callee-saved fp
        CallDescriptor::kNoFlags);      // flags
  }

  int AllocateConstant(Constant constant) {
    int virtual_register = instructions_.NextVirtualRegister();
    instructions_.AddConstant(virtual_register, constant);
    return virtual_register;
  }

  // Register a constant referenced by `virtual_register` as compatible with
  // `rep`.
  void AddConstant(MachineRepresentation rep, int virtual_register) {
    auto entry = allocated_constants_.find(rep);
    if (entry == allocated_constants_.end()) {
      allocated_constants_.emplace(
          rep, std::vector<ConstantOperand>{ConstantOperand(virtual_register)});
    } else {
      entry->second.emplace_back(virtual_register);
    }
  }

  // Register a new register or stack slot as compatible with `rep`. As opposed
  // to constants, registers and stack slots are written to on `setup` and read
  // from on `teardown`. Therefore they are part of the environment's layout,
  // and are parameters of the `test` function.

  void AddRegister(std::vector<AllocatedOperand>& layout,
                   LocationSignature::Builder* test_signature,
                   MachineRepresentation rep, int code) {
    AllocatedOperand operand(AllocatedOperand::REGISTER, rep, code);
    layout.push_back(operand);
    test_signature->AddParam(LinkageLocation::ForRegister(
        code, MachineType::TypeForRepresentation(rep)));
    auto entry = allocated_registers_.find(rep);
    if (entry == allocated_registers_.end()) {
      allocated_registers_.emplace(rep, std::vector<AllocatedOperand>{operand});
    } else {
      entry->second.push_back(operand);
    }
  }

  void AddStackSlot(
      std::vector<AllocatedOperand>& layout,
      std::map<MachineRepresentation, std::vector<AllocatedOperand>>& slots,
      LocationSignature::Builder* sig, MachineRepresentation rep, int slot) {
    AllocatedOperand operand(AllocatedOperand::STACK_SLOT, rep, slot);
    layout.push_back(operand);
    sig->AddParam(LinkageLocation::ForCallerFrameSlot(
        slot, MachineType::TypeForRepresentation(rep)));
    auto entry = slots.find(rep);
    if (entry == slots.end()) {
      slots.emplace(rep, std::vector<AllocatedOperand>{operand});
    } else {
      entry->second.push_back(operand);
    }
  }

  // Generate a random initial state to test moves against. A "state" is a
  // packed FixedArray with Smis and HeapNumbers, according to the layout of the
  // environment.
  Handle<FixedArray> GenerateInitialState() {
    Handle<FixedArray> state = main_isolate()->factory()->NewFixedArray(
        static_cast<uint32_t>(setup_layout_.size()));
    const uint32_t state_len = state->length().value();
    for (uint32_t i = 0; i < state_len; i++) {
      switch (setup_layout_[i].representation()) {
        case MachineRepresentation::kTagged:
          state->set(i, Smi::FromInt(rng_->NextInt(Smi::kMaxValue)));
          break;
        case MachineRepresentation::kFloat32: {
          // HeapNumbers are Float64 values. However, we will convert it to a
          // Float32 and back inside `setup` and `teardown`. Make sure the value
          // we pick fits in a Float32.
          DirectHandle<HeapNumber> num =
              main_isolate()->factory()->NewHeapNumber(
                  static_cast<double>(DoubleToFloat32(rng_->NextDouble())));
          state->set(i, *num);
          break;
        }
        case MachineRepresentation::kFloat64: {
          DirectHandle<HeapNumber> num =
              main_isolate()->factory()->NewHeapNumber(rng_->NextDouble());
          state->set(i, *num);
          break;
        }
        case MachineRepresentation::kSimd128: {
          DirectHandle<FixedArray> vector =
              main_isolate()->factory()->NewFixedArray(4);
          for (int lane = 0; lane < 4; lane++) {
            vector->set(lane, Smi::FromInt(rng_->NextInt(Smi::kMaxValue)));
          }
          state->set(i, *vector);
          break;
        }
        default:
          UNREACHABLE();
      }
    }
    return state;
  }

  // Run the code generated by a CodeGeneratorTester against `state_in` and
  // return a new resulting state.
  DirectHandle<FixedArray> Run(Handle<Code> test, Handle<FixedArray> state_in) {
    DirectHandle<FixedArray> state_out =
        main_isolate()->factory()->NewFixedArray(
            static_cast<uint32_t>(TeardownLayout().size()));
    {
#ifdef ENABLE_SLOW_DCHECKS
      // The "setup" and "teardown" functions are relatively big, and with
      // runtime assertions enabled they get so big that memory during register
      // allocation becomes a problem. Temporarily disable such assertions.
      bool old_enable_slow_asserts = v8_flags.enable_slow_asserts;
      v8_flags.enable_slow_asserts.Set(false);
#endif
      DirectHandle<Code> setup = BuildSetupFunction(
          main_isolate(), test_descriptor_, TeardownCallDescriptor(),
          setup_layout_, TeardownLayout());
#ifdef ENABLE_SLOW_DCHECKS
      v8_flags.enable_slow_asserts.Set(old_enable_slow_asserts);
#endif
      // FunctionTester's return value is allocated in this inner HandleScope
      // and will be freed along with it. Copy the result into state_out.
      HandleScope scope(main_isolate());
      FunctionTester ft(main_isolate(), setup, 2);
      DirectHandle<FixedArray> result =
          ft.CallChecked<FixedArray>(test, state_in);
      const uint32_t result_len = result->length().value();
      CHECK_EQ(result_len, state_in->length().value());
      FixedArray::CopyElements(main_isolate(), *state_out, 0, *result, 0,
                               result_len);
    }
    return state_out;
  }

  std::vector<AllocatedOperand>& TeardownLayout() {
    return layout_mode_ == kPreserveLayout ? setup_layout_ : teardown_layout_;
  }

  CallDescriptor* TeardownCallDescriptor() {
    return layout_mode_ == kPreserveLayout ? test_descriptor_
                                           : teardown_descriptor_;
  }

  // For a given operand representing either a register or a stack slot, return
  // what position it should live in inside a FixedArray state.
  int OperandToStatePosition(std::vector<AllocatedOperand>& layout,
                             const AllocatedOperand& operand) const {
    // Search `layout_` for `operand`.
    auto it = std::find_if(layout.cbegin(), layout.cend(),
                           [operand](const AllocatedOperand& this_operand) {
                             return this_operand.Equals(operand);
                           });
    DCHECK_NE(it, layout.cend());
    return static_cast<int>(std::distance(layout.cbegin(), it));
  }

  Tagged<Object> GetMoveSource(DirectHandle<FixedArray> state,
                               MoveOperands* move) {
    InstructionOperand from = move->source();
    if (from.IsConstant()) {
      Constant constant = instructions_.GetConstant(
          ConstantOperand::cast(from).virtual_register());
      DirectHandle<Object> constant_value;
      switch (constant.type()) {
        case Constant::kInt32:
          constant_value =
              direct_handle(Tagged<Smi>(static_cast<Address>(
                                static_cast<intptr_t>(constant.ToInt32()))),
                            main_isolate());
          break;
        case Constant::kInt64:
          constant_value = direct_handle(
              Tagged<Smi>(static_cast<Address>(constant.ToInt64())),
              main_isolate());
          break;
        case Constant::kFloat32:
          constant_value = main_isolate()->factory()->NewHeapNumber(
              static_cast<double>(constant.ToFloat32()));
          break;
        case Constant::kFloat64:
          constant_value = main_isolate()->factory()->NewHeapNumber(
              constant.ToFloat64().value());
          break;
        default:
          UNREACHABLE();
      }
      return *constant_value;
    } else {
      int from_index =
          OperandToStatePosition(setup_layout_, AllocatedOperand::cast(from));
      return state->get(from_index);
    }
  }

  // Perform the given list of sequential moves on `state_in` and return a newly
  // allocated state with the results.
  DirectHandle<FixedArray> SimulateSequentialMoves(
      ParallelMove* moves, DirectHandle<FixedArray> state_in) {
    DirectHandle<FixedArray> state_out =
        main_isolate()->factory()->NewFixedArray(
            static_cast<uint32_t>(setup_layout_.size()));
    // We do not want to modify `state_in` in place so perform the moves on a
    // copy.
    const uint32_t state_in_len = state_in->length().value();
    FixedArray::CopyElements(main_isolate(), *state_out, 0, *state_in, 0,
                             state_in_len);
    DCHECK_EQ(kPreserveLayout, layout_mode_);
    for (auto move : *moves) {
      int to_index = OperandToStatePosition(
          TeardownLayout(), AllocatedOperand::cast(move->destination()));
      Tagged<Object> source = GetMoveSource(state_out, move);
      state_out->set(to_index, source);
    }
    return state_out;
  }

  // Perform the given list of parallel moves on `state_in` and return a newly
  // allocated state with the results.
  DirectHandle<FixedArray> SimulateParallelMoves(
      ParallelMove* moves, DirectHandle<FixedArray> state_in) {
    DirectHandle<FixedArray> state_out =
        main_isolate()->factory()->NewFixedArray(
            static_cast<uint32_t>(teardown_layout_.size()));
    for (auto move : *moves) {
      int to_index = OperandToStatePosition(
          TeardownLayout(), AllocatedOperand::cast(move->destination()));
      Tagged<Object> source = GetMoveSource(state_in, move);
      state_out->set(to_index, source);
    }
    // If we generated redundant moves, they were eliminated automatically and
    // don't appear in the parallel move. Simulate them now.
    for (auto& operand : teardown_layout_) {
      int to_index = OperandToStatePosition(TeardownLayout(), operand);
      if (IsUndefined(state_out->get(to_index))) {
        int from_index = OperandToStatePosition(setup_layout_, operand);
        state_out->set(to_index, state_in->get(from_index));
      }
    }
    return state_out;
  }

  // Perform the given list of swaps on `state_in` and return a newly allocated
  // state with the results.
  DirectHandle<FixedArray> SimulateSwaps(ParallelMove* swaps,
                                         DirectHandle<FixedArray> state_in) {
    DirectHandle<FixedArray> state_out =
        main_isolate()->factory()->NewFixedArray(
            static_cast<uint32_t>(setup_layout_.size()));
    // We do not want to modify `state_in` in place so perform the swaps on a
    // copy.
    const uint32_t state_in_len = state_in->length().value();
    FixedArray::CopyElements(main_isolate(), *state_out, 0, *state_in, 0,
                             state_in_len);
    for (auto swap : *swaps) {
      int lhs_index = OperandToStatePosition(
          setup_layout_, AllocatedOperand::cast(swap->destination()));
      int rhs_index = OperandToStatePosition(
          setup_layout_, AllocatedOperand::cast(swap->source()));
      DirectHandle<Object> lhs{state_out->get(lhs_index), main_isolate()};
      DirectHandle<Object> rhs{state_out->get(rhs_index), main_isolate()};
      state_out->set(lhs_index, *rhs);
      state_out->set(rhs_index, *lhs);
    }
    return state_out;
  }

  // Compare the given state with a reference.
  void CheckState(DirectHandle<FixedArray> actual,
                  DirectHandle<FixedArray> expected) {
    for (int i = 0; i < static_cast<int>(TeardownLayout().size()); i++) {
      DirectHandle<Object> actual_value{actual->get(i), main_isolate()};
      DirectHandle<Object> expected_value{expected->get(i), main_isolate()};
      if (!CompareValues(actual_value, expected_value,
                         TeardownLayout()[i].representation())) {
        std::ostringstream expected_str;
        PrintStateValue(expected_str, main_isolate(), expected_value,
                        TeardownLayout()[i]);
        std::ostringstream actual_str;
        PrintStateValue(actual_str, main_isolate(), actual_value,
                        TeardownLayout()[i]);
        FATAL("Expected: '%s' but got '%s'", expected_str.str().c_str(),
              actual_str.str().c_str());
      }
    }
  }

  bool CompareValues(DirectHandle<Object> actual, DirectHandle<Object> expected,
                     MachineRepresentation rep) {
    switch (rep) {
      case MachineRepresentation::kTagged:
      case MachineRepresentation::kFloat32:
      case MachineRepresentation::kFloat64:
        return Object::StrictEquals(*actual, *expected);
      case MachineRepresentation::kSimd128:
        for (int lane = 0; lane < 4; lane++) {
          int actual_lane =
              Cast<Smi>(Cast<FixedArray>(*actual)->get(lane)).value();
          int expected_lane =
              Cast<Smi>(Cast<FixedArray>(*expected)->get(lane)).value();
          if (actual_lane != expected_lane) {
            return false;
          }
        }
        return true;
      default:
        UNREACHABLE();
    }
  }

  enum OperandConstraint {
    kNone,
    // Restrict operands to non-constants. This is useful when generating a
    // destination.
    kCannotBeConstant
  };

  // Generate sequential moves at random. Note that they may not be compatible
  // between each other as this doesn't matter to the code generator.
  ParallelMove* GenerateRandomMoves(int size, MoveMode move_mode) {
    ParallelMove* parallel_move = main_zone()->New<ParallelMove>(main_zone());

    for (int i = 0; i < size;) {
      MachineRepresentation rep = CreateRandomMachineRepresentation();
      InstructionOperand source = CreateRandomOperand(kNone, rep, kInput);
      MoveOperands mo(source,
                      CreateRandomOperand(kCannotBeConstant, rep, kOutput));
      // It isn't valid to call `AssembleMove` and `AssembleSwap` with redundant
      // moves.
      if (mo.IsRedundant()) continue;
      parallel_move->AddMove(mo.source(), mo.destination());
      i++;
    }

    return parallel_move;
  }

  // Generate parallel moves at random. Generate exactly one move for each
  // available destination operand. Since the output layout is different from
  // the input layout, this ensures that each destination operand is initialized
  // with one of the values in the input fixed array.
  ParallelMove* GenerateRandomParallelMoves() {
    ParallelMove* parallel_move = main_zone()->New<ParallelMove>(main_zone());
    std::vector<AllocatedOperand> destinations = teardown_layout_;
    std::shuffle(destinations.begin(), destinations.end(), *rng_);

    for (size_t i = 0; i < destinations.size(); ++i) {
      MachineRepresentation rep = destinations[i].representation();
      InstructionOperand source = CreateRandomOperand(kNone, rep, kInput);
      MoveOperands mo(source, destinations[i]);
      parallel_move->AddMove(mo.source(), mo.destination());
    }

    return parallel_move;
  }

  ParallelMove* GenerateRandomSwaps(int size) {
    ParallelMove* parallel_move = main_zone()->New<ParallelMove>(main_zone());

    for (int i = 0; i < size;) {
      MachineRepresentation rep = CreateRandomMachineRepresentation();
      InstructionOperand lhs =
          CreateRandomOperand(kCannotBeConstant, rep, kOutput);
      InstructionOperand rhs =
          CreateRandomOperand(kCannotBeConstant, rep, kInput);
      MoveOperands mo(lhs, rhs);
      // It isn't valid to call `AssembleMove` and `AssembleSwap` with redundant
      // moves.
      if (mo.IsRedundant()) continue;
      // Canonicalize the swap: the register operand has to be the left hand
      // side.
      if (lhs.IsStackSlot() || lhs.IsFPStackSlot()) {
        std::swap(lhs, rhs);
      }
      parallel_move->AddMove(lhs, rhs);
      // Iterate only when a swap was created.
      i++;
    }

    return parallel_move;
  }

  MachineRepresentation CreateRandomMachineRepresentation() {
    int index = rng_->NextInt(static_cast<int>(supported_reps_.size()));
    return supported_reps_[index];
  }

  InstructionOperand CreateRandomOperand(OperandConstraint constraint,
                                         MachineRepresentation rep,
                                         OperandLifetime operand_lifetime) {
    // Only generate a Constant if the operand is a source and we have a
    // constant with a compatible representation in stock.
    bool generate_constant =
        (constraint != kCannotBeConstant) &&
        (allocated_constants_.find(rep) != allocated_constants_.end());
    switch (rng_->NextInt(generate_constant ? 3 : 2)) {
      case 0:
        return CreateRandomStackSlotOperand(rep, operand_lifetime);
      case 1:
        return CreateRandomRegisterOperand(rep);
      case 2:
        return CreateRandomConstant(rep);
    }
    UNREACHABLE();
  }

  AllocatedOperand CreateRandomRegisterOperand(MachineRepresentation rep) {
    int index =
        rng_->NextInt(static_cast<int>(allocated_registers_[rep].size()));
    return allocated_registers_[rep][index];
  }

  std::map<MachineRepresentation, std::vector<AllocatedOperand>>&
  AllocatedSlotsIn() {
    return allocated_slots_in_;
  }

  std::map<MachineRepresentation, std::vector<AllocatedOperand>>&
  AllocatedSlotsOut() {
    return layout_mode_ == kPreserveLayout ? allocated_slots_in_
                                           : allocated_slots_out_;
  }

  AllocatedOperand CreateRandomStackSlotOperand(
      MachineRepresentation rep,
      std::map<MachineRepresentation, std::vector<AllocatedOperand>>& slots) {
    int index = rng_->NextInt(static_cast<int>(AllocatedSlotsIn()[rep].size()));
    return slots[rep][index];
  }

  AllocatedOperand CreateRandomStackSlotOperand(
      MachineRepresentation rep, OperandLifetime operand_lifetime) {
    return CreateRandomStackSlotOperand(rep, operand_lifetime == kInput
                                                 ? AllocatedSlotsIn()
                                                 : AllocatedSlotsOut());
  }

  ConstantOperand CreateRandomConstant(MachineRepresentation rep) {
    int index =
        rng_->NextInt(static_cast<int>(allocated_constants_[rep].size()));
    return allocated_constants_[rep][index];
  }

  static InstructionBlock* NewBlock(Zone* zone, RpoNumber rpo) {
    return zone->New<InstructionBlock>(zone, rpo, RpoNumber::Invalid(),
                                       RpoNumber::Invalid(),
                                       RpoNumber::Invalid(), false, false);
  }

  v8::base::RandomNumberGenerator* rng() const { return rng_; }
  InstructionSequence* instructions() { return &instructions_; }
  CallDescriptor* test_descriptor() { return test_descriptor_; }
  int stack_slot_count() const { return stack_slot_count_; }
  LayoutMode layout_mode() const { return layout_mode_; }

 private:
  Isolate* main_isolate_;
  Zone* main_zone_;
  ZoneVector<InstructionBlock*> blocks_;
  InstructionSequence instructions_;
  v8::base::RandomNumberGenerator* rng_;
  // The layout describes the type of each element in the environment, in order.
  const LayoutMode layout_mode_;
  std::vector<AllocatedOperand> setup_layout_;
  std::vector<AllocatedOperand> teardown_layout_;
  CallDescriptor* test_descriptor_;
  CallDescriptor* teardown_descriptor_;
  // Allocated constants, registers and stack slots that we can generate moves
  // with. Each per compatible representation.
  std::vector<MachineRepresentation> supported_reps_;
  std::map<MachineRepresentation, std::vector<ConstantOperand>>
      allocated_constants_;
  std::map<MachineRepresentation, std::vector<AllocatedOperand>>
      allocated_registers_;
  std::map<MachineRepresentation, std::vector<AllocatedOperand>>
      allocated_slots_in_;
  std::map<MachineRepresentation, std::vector<AllocatedOperand>>
      allocated_slots_out_;
  int stack_slot_count_;
};

// static
constexpr int TestEnvironment::kGeneralRegisterCount;
constexpr int TestEnvironment::kDoubleRegisterCount;
constexpr int TestEnvironment::kTaggedSlotCount;
constexpr int TestEnvironment::kFloat32SlotCount;
constexpr int TestEnvironment::kFloat64SlotCount;
constexpr int TestEnvironment::kSimd128SlotCount;
constexpr int TestEnvironment::kSmiConstantCount;
constexpr int TestEnvironment::kFloatConstantCount;
constexpr int TestEnvironment::kDoubleConstantCount;

}  // namespace code_generator_unittest

// Wrapper around the CodeGenerator. Code generated by this can
// only be called using the given `TestEnvironment`.
// Kept in `v8::internal::compiler` because `CodeGenerator` friends
// `class CodeGeneratorTester`.
class CodeGeneratorTester {
 public:
  explicit CodeGeneratorTester(
      code_generator_unittest::TestEnvironment* environment,
      int extra_stack_space = 0, int scratch_spill_slots = 0)
      : zone_(environment->main_zone()),
        info_("test", environment->main_zone(), CodeKind::FOR_TESTING),
        linkage_(environment->test_descriptor()),
        frame_(environment->test_descriptor()->CalculateFixedFrameSize(
                   CodeKind::FOR_TESTING),
               environment->main_zone()) {
    // Pick half of the stack parameters at random and move them into spill
    // slots, separated by `extra_stack_space` bytes.
    // When testing a move with stack slots using CheckAssembleMove or
    // CheckAssembleSwap, we'll transparently make use of local spill slots
    // instead of stack parameters for those that were picked. This allows us to
    // test negative, positive, far and near ranges.
    if (environment->layout_mode() ==
        code_generator_unittest::kPreserveLayout) {
      for (int i = 0; i < (environment->stack_slot_count() / 2);) {
        MachineRepresentation rep =
            environment->CreateRandomMachineRepresentation();
        LocationOperand old_slot =
            LocationOperand::cast(environment->CreateRandomStackSlotOperand(
                rep, code_generator_unittest::kInput));
        // Do not pick the same slot twice.
        if (GetSpillSlot(&old_slot) != spill_slots_.end()) {
          continue;
        }
        LocationOperand new_slot = AllocatedOperand(
            LocationOperand::STACK_SLOT, rep,
            frame_.AllocateSpillSlot(
                code_generator_unittest::GetSlotSizeInBytes(rep)));
        // Artificially create space on the stack by allocating a new slot.
        if (extra_stack_space > 0) {
          frame_.AllocateSpillSlot(extra_stack_space);
        }
        spill_slots_.emplace_back(old_slot, new_slot);
        i++;
      }
    }
    if (scratch_spill_slots > 0) {
      int end_slot = frame_.AllocateSpillSlot(
          scratch_spill_slots * kSystemPointerSize, kSimd128Size);
      first_scratch_spill_slot_ = end_slot - scratch_spill_slots + 1;
    }

    constexpr size_t kMaxUnoptimizedFrameHeight = 0;
    constexpr size_t kMaxPushedArgumentCount = 0;
    generator_ = new CodeGenerator(
        environment->main_zone(), &frame_, &linkage_,
        environment->instructions(), &info_, environment->main_isolate(),
        std::optional<OsrHelper>(), kNoSourcePosition, nullptr,
        AssemblerOptions::Default(environment->main_isolate()),
        Builtin::kNoBuiltinId, kMaxUnoptimizedFrameHeight,
        kMaxPushedArgumentCount);

    generator_->masm()->CodeEntry();

    // Force a frame to be created.
    generator_->frame_access_state()->MarkHasFrame(true);
    generator_->AssembleConstructFrame();
    // TODO(all): Generate a stack check here so that we fail gracefully if the
    // frame is too big.

    // Move chosen stack parameters into spill slots.
    for (auto move : spill_slots_) {
      generator_->AssembleMove(&move.first, &move.second);
    }
  }

  ~CodeGeneratorTester() { delete generator_; }

  static void AssembleConstructFrameForTest(CodeGenerator* generator) {
    generator->masm()->CodeEntry();
    generator->frame_access_state()->MarkHasFrame(true);
    generator->AssembleConstructFrame();
  }

  std::vector<std::pair<LocationOperand, LocationOperand>>::iterator
  GetSpillSlot(InstructionOperand* op) {
    if (op->IsAnyStackSlot()) {
      LocationOperand slot = LocationOperand::cast(*op);
      return std::find_if(
          spill_slots_.begin(), spill_slots_.end(),
          [slot](
              const std::pair<LocationOperand, LocationOperand>& moved_pair) {
            return moved_pair.first.index() == slot.index();
          });
    } else {
      return spill_slots_.end();
    }
  }

  // If the operand corresponds to a spill slot, return it. Else just pass it
  // through.
  InstructionOperand* MaybeTranslateSlot(InstructionOperand* op) {
    auto it = GetSpillSlot(op);
    if (it != spill_slots_.end()) {
      // The second element is the spill slot associated with op.
      return &it->second;
    } else {
      return op;
    }
  }

  Instruction* CreateTailCall(int first_unused_stack_slot) {
    int unpadded_stack_param_slots =
        first_unused_stack_slot - kReturnAddressStackSlotCount;
    InstructionOperand callee[] = {
        AllocatedOperand(LocationOperand::REGISTER,
                         MachineRepresentation::kTagged,
                         kReturnRegister0.code()),
        ImmediateOperand(ImmediateOperand::INLINE_INT32,
                         unpadded_stack_param_slots),
        ImmediateOperand(ImmediateOperand::INLINE_INT32,
                         first_unused_stack_slot)};
    Instruction* tail_call =
        Instruction::New(zone_, kArchTailCallCodeObject, 0, nullptr,
                         arraysize(callee), callee, 0, nullptr);
    return tail_call;
  }

  enum PushTypeFlag {
    kRegisterPush = CodeGenerator::kRegisterPush,
    kStackSlotPush = CodeGenerator::kStackSlotPush,
    kScalarPush = CodeGenerator::kScalarPush
  };

  void CheckAssembleTailCallGaps(Instruction* instr,
                                 int first_unused_stack_slot,
                                 CodeGeneratorTester::PushTypeFlag push_type) {
    generator_->AssembleTailCallBeforeGap(instr, first_unused_stack_slot);
#if defined(V8_TARGET_ARCH_ARM) || defined(V8_TARGET_ARCH_S390X) || \
    defined(V8_TARGET_ARCH_PPC64)
    // Only folding register pushes is supported on ARM.
    bool supported =
        ((int{push_type} & CodeGenerator::kRegisterPush) == push_type);
#elif defined(V8_TARGET_ARCH_X64) || defined(V8_TARGET_ARCH_IA32)
    bool supported =
        ((int{push_type} & CodeGenerator::kScalarPush) == push_type);
#else
    bool supported = false;
#endif
    if (supported) {
      // Architectures supporting folding adjacent pushes should now have
      // resolved all moves.
      for (const auto& move :
           *instr->parallel_moves()[Instruction::FIRST_GAP_POSITION]) {
        CHECK(move->IsEliminated());
      }
    }
    generator_->AssembleGaps(instr);
    generator_->AssembleTailCallAfterGap(instr, first_unused_stack_slot);
  }

  void CheckAssembleMove(InstructionOperand* source,
                         InstructionOperand* destination) {
    int start = generator_->masm()->pc_offset();
    generator_->AssembleMove(MaybeTranslateSlot(source),
                             MaybeTranslateSlot(destination));
    CHECK(generator_->masm()->pc_offset() > start);
  }

  void CheckAssembleMoves(ParallelMove* moves) {
    for (auto m : *moves) {
      m->set_source(*MaybeTranslateSlot(&m->source()));
      m->set_destination(*MaybeTranslateSlot(&m->destination()));
    }
    generator_->resolver()->Resolve(moves);
  }

  void CheckAssembleSwap(InstructionOperand* source,
                         InstructionOperand* destination) {
    int start = generator_->masm()->pc_offset();
    generator_->AssembleSwap(MaybeTranslateSlot(source),
                             MaybeTranslateSlot(destination));
    CHECK(generator_->masm()->pc_offset() > start);
  }

  Handle<Code> Finalize() {
    generator_->FinishCode();
    generator_->safepoints()->Emit(generator_->masm(),
                                   frame_.GetTotalFrameSlotCount());
    generator_->MaybeEmitOutOfLineConstantPool();

    return generator_->FinalizeCode().ToHandleChecked();
  }

  Handle<Code> FinalizeForExecuting() {
    // The test environment expects us to have performed moves on stack
    // parameters. However, some of them are mapped to local spill slots. They
    // should be moved back into stack parameters so their values are passed
    // along to the `teardown` function.
    for (auto move : spill_slots_) {
      generator_->AssembleMove(&move.second, &move.first);
    }

    InstructionSequence* sequence = generator_->instructions();

    sequence->StartBlock(RpoNumber::FromInt(0));
    // The environment expects this code to tail-call to its first parameter
    // placed in `kReturnRegister0`.
    sequence->AddInstruction(Instruction::New(zone_, kArchPrepareTailCall));

    static constexpr int first_unused_stack_slot = kReturnAddressStackSlotCount;
    int unpadded_stack_param_slots =
        linkage_.GetIncomingDescriptor()->GetOffsetToFirstUnusedStackSlot() - 1;
    InstructionOperand callee[] = {
        AllocatedOperand(LocationOperand::REGISTER,
                         MachineRepresentation::kTagged,
                         kReturnRegister0.code()),
        ImmediateOperand(
            ImmediateOperand::INLINE_INT32,
            (kCodeEntrypointTagForTesting >> kCodeEntrypointTagShift)),
        ImmediateOperand(ImmediateOperand::INLINE_INT32,
                         unpadded_stack_param_slots),
        ImmediateOperand(ImmediateOperand::INLINE_INT32,
                         first_unused_stack_slot)};
    Instruction* tail_call =
        Instruction::New(zone_, kArchTailCallCodeObject, 0, nullptr,
                         arraysize(callee), callee, 0, nullptr);
    sequence->AddInstruction(tail_call);
    sequence->EndBlock(RpoNumber::FromInt(0));

    generator_->AssembleBlock(
        sequence->InstructionBlockAt(RpoNumber::FromInt(0)));

    return Finalize();
  }

  int first_scratch_spill_slot() const { return first_scratch_spill_slot_; }

 private:
  Zone* zone_;
  OptimizedCompilationInfo info_;
  Linkage linkage_;
  Frame frame_;
  CodeGenerator* generator_;
  // List of operands to be moved from stack parameters to spill slots.
  std::vector<std::pair<LocationOperand, LocationOperand>> spill_slots_;
  int first_scratch_spill_slot_ = 0;
};

namespace code_generator_unittest {

// The following fuzz tests will assemble a lot of moves, wrap them in
// executable native code and run them. In order to check that moves were
// performed correctly, we need to setup an environment with an initial state
// and get it back after the list of moves were performed.
//
// We have two components to do this: TestEnvironment and CodeGeneratorTester.
//
// The TestEnvironment is in charge of bringing up an environment consisting of
// a set of registers, stack slots and constants, with initial values in
// them. The CodeGeneratorTester is a wrapper around the CodeGenerator and its
// only purpose is to generate code for a list of moves. The TestEnvironment is
// then able to run this code against the environment and return a resulting
// state.
//
// A "state" here is a packed FixedArray with tagged values which can either be
// Smis or HeapNumbers. When calling TestEnvironment::Run(...), registers and
// stack slots will be initialised according to this FixedArray. A new
// FixedArray is returned containing values that were moved by the generated
// code.
//
// And finally, we are able to compare the resulting FixedArray against a
// reference, computed with a simulation of AssembleMove and AssembleSwap. See
// SimulateSequentialMoves, SimulateParallelMoves and SimulateSwaps.

// Allocate space between slots to increase coverage of moves with larger
// ranges. Note that this affects how much stack is allocated when running the
// generated code. It means we have to be careful not to exceed the stack limit,
// which is lower on Windows.
#ifdef V8_OS_WIN
constexpr int kExtraSpace = 0;
#else
constexpr int kExtraSpace = 1 * KB;
#endif

using CodeGeneratorTest = TestWithNativeContextAndZone;

TEST_F(CodeGeneratorTest, FuzzAssembleMove) {
  TestEnvironment env(i_isolate(), zone());

  Handle<FixedArray> state_in = env.GenerateInitialState();
  ParallelMove* moves = env.GenerateRandomMoves(1000, kSequentialMoves);

  DirectHandle<FixedArray> expected =
      env.SimulateSequentialMoves(moves, state_in);

  // Test small and potentially large ranges separately.
  for (int extra_space : {0, kExtraSpace}) {
    CodeGeneratorTester c(&env, extra_space);

    for (auto m : *moves) {
      c.CheckAssembleMove(&m->source(), &m->destination());
    }

    Handle<Code> test = c.FinalizeForExecuting();
    if (v8_flags.print_code) {
      Print(*test);
    }

    DirectHandle<FixedArray> actual = env.Run(test, state_in);
    env.CheckState(actual, expected);
  }
}

// Test integration with the gap resolver by resolving parallel moves first.
TEST_F(CodeGeneratorTest, FuzzAssembleParallelMove) {
  TestEnvironment env(i_isolate(), zone(), kChangeLayout);

  Handle<FixedArray> state_in = env.GenerateInitialState();
  ParallelMove* moves = env.GenerateRandomParallelMoves();
  DirectHandle<FixedArray> state_out =
      env.SimulateParallelMoves(moves, state_in);

  CodeGeneratorTester c(&env);

  // The gap resolver modifies the parallel move in-place. Copy and restore
  // it after assembling.
  c.CheckAssembleMoves(moves);

  Handle<Code> test = c.FinalizeForExecuting();
  if (v8_flags.print_code) {
    Print(*test);
  }

  DirectHandle<FixedArray> actual = env.Run(test, state_in);
  env.CheckState(actual, state_out);
}

TEST_F(CodeGeneratorTest, FuzzAssembleSwap) {
  TestEnvironment env(i_isolate(), zone());

  Handle<FixedArray> state_in = env.GenerateInitialState();
  ParallelMove* swaps = env.GenerateRandomSwaps(1000);

  DirectHandle<FixedArray> expected = env.SimulateSwaps(swaps, state_in);

  // Test small and potentially large ranges separately.
  for (int extra_space : {0, kExtraSpace}) {
    CodeGeneratorTester c(&env, extra_space);

    for (auto s : *swaps) {
      c.CheckAssembleSwap(&s->source(), &s->destination());
    }

    Handle<Code> test = c.FinalizeForExecuting();
    if (v8_flags.print_code) {
      Print(*test);
    }

    DirectHandle<FixedArray> actual = env.Run(test, state_in);
    env.CheckState(actual, expected);
  }
}

TEST_F(CodeGeneratorTest, FuzzAssembleMoveAndSwap) {
  TestEnvironment env(i_isolate(), zone());

  Handle<FixedArray> state_in = env.GenerateInitialState();
  const uint32_t state_in_len = state_in->length().value();
  DirectHandle<FixedArray> expected =
      env.main_isolate()->factory()->NewFixedArray(state_in_len);

  // Test small and potentially large ranges separately.
  for (int extra_space : {0, kExtraSpace}) {
    CodeGeneratorTester c(&env, extra_space);

    FixedArray::CopyElements(env.main_isolate(), *expected, 0, *state_in, 0,
                             state_in_len);

    for (int i = 0; i < 1000; i++) {
      // Randomly alternate between swaps and moves.
      if (env.rng()->NextInt(2) == 0) {
        ParallelMove* move = env.GenerateRandomMoves(1, kSequentialMoves);
        expected = env.SimulateSequentialMoves(move, expected);
        c.CheckAssembleMove(&move->at(0)->source(),
                            &move->at(0)->destination());
      } else {
        ParallelMove* swap = env.GenerateRandomSwaps(1);
        expected = env.SimulateSwaps(swap, expected);
        c.CheckAssembleSwap(&swap->at(0)->source(),
                            &swap->at(0)->destination());
      }
    }

    Handle<Code> test = c.FinalizeForExecuting();
    if (v8_flags.print_code) {
      Print(*test);
    }

    DirectHandle<FixedArray> actual = env.Run(test, state_in);
    env.CheckState(actual, expected);
  }
}

TEST_F(CodeGeneratorTest, AssembleTailCallGap) {
  const RegisterConfiguration* conf = GetRegConfig();
  TestEnvironment env(i_isolate(), zone());

  // This test assumes at least 4 registers are allocatable.
  CHECK_LE(4, conf->num_allocatable_general_registers());

  auto r0 = AllocatedOperand(LocationOperand::REGISTER,
                             MachineRepresentation::kTagged,
                             conf->GetAllocatableGeneralCode(0));
  auto r1 = AllocatedOperand(LocationOperand::REGISTER,
                             MachineRepresentation::kTagged,
                             conf->GetAllocatableGeneralCode(1));
  auto r2 = AllocatedOperand(LocationOperand::REGISTER,
                             MachineRepresentation::kTagged,
                             conf->GetAllocatableGeneralCode(2));
  auto r3 = AllocatedOperand(LocationOperand::REGISTER,
                             MachineRepresentation::kTagged,
                             conf->GetAllocatableGeneralCode(3));

  auto slot_minus_4 = AllocatedOperand(LocationOperand::STACK_SLOT,
                                       MachineRepresentation::kTagged, -4);
  auto slot_minus_3 = AllocatedOperand(LocationOperand::STACK_SLOT,
                                       MachineRepresentation::kTagged, -3);
  auto slot_minus_2 = AllocatedOperand(LocationOperand::STACK_SLOT,
                                       MachineRepresentation::kTagged, -2);
  auto slot_minus_1 = AllocatedOperand(LocationOperand::STACK_SLOT,
                                       MachineRepresentation::kTagged, -1);

  // Avoid slot 0 for architectures which use it store the return address.
  static constexpr int first_slot = kReturnAddressStackSlotCount;
  auto slot_0 = AllocatedOperand(LocationOperand::STACK_SLOT,
                                 MachineRepresentation::kTagged, first_slot);
  auto slot_1 =
      AllocatedOperand(LocationOperand::STACK_SLOT,
                       MachineRepresentation::kTagged, first_slot + 1);
  auto slot_2 =
      AllocatedOperand(LocationOperand::STACK_SLOT,
                       MachineRepresentation::kTagged, first_slot + 2);
  auto slot_3 =
      AllocatedOperand(LocationOperand::STACK_SLOT,
                       MachineRepresentation::kTagged, first_slot + 3);

  // These tests all generate series of moves that the code generator should
  // detect as adjacent pushes. Depending on the architecture, we make sure
  // these moves get eliminated.
  // Also, disassembling with `--print-code` is useful when debugging.

  {
    // Generate a series of register pushes only.
    CodeGeneratorTester c(&env);
    Instruction* instr = c.CreateTailCall(first_slot + 4);
    instr
        ->GetOrCreateParallelMove(Instruction::FIRST_GAP_POSITION,
                                  env.main_zone())
        ->AddMove(r3, slot_0);
    instr
        ->GetOrCreateParallelMove(Instruction::FIRST_GAP_POSITION,
                                  env.main_zone())
        ->AddMove(r2, slot_1);
    instr
        ->GetOrCreateParallelMove(Instruction::FIRST_GAP_POSITION,
                                  env.main_zone())
        ->AddMove(r1, slot_2);
    instr
        ->GetOrCreateParallelMove(Instruction::FIRST_GAP_POSITION,
                                  env.main_zone())
        ->AddMove(r0, slot_3);

    c.CheckAssembleTailCallGaps(instr, first_slot + 4,
                                CodeGeneratorTester::kRegisterPush);
    DirectHandle<Code> code = c.Finalize();
    if (v8_flags.print_code) {
      Print(*code);
    }
  }

  {
    // Generate a series of stack pushes only.
    CodeGeneratorTester c(&env);
    Instruction* instr = c.CreateTailCall(first_slot + 4);
    instr
        ->GetOrCreateParallelMove(Instruction::FIRST_GAP_POSITION,
                                  env.main_zone())
        ->AddMove(slot_minus_4, slot_0);
    instr
        ->GetOrCreateParallelMove(Instruction::FIRST_GAP_POSITION,
                                  env.main_zone())
        ->AddMove(slot_minus_3, slot_1);
    instr
        ->GetOrCreateParallelMove(Instruction::FIRST_GAP_POSITION,
                                  env.main_zone())
        ->AddMove(slot_minus_2, slot_2);
    instr
        ->GetOrCreateParallelMove(Instruction::FIRST_GAP_POSITION,
                                  env.main_zone())
        ->AddMove(slot_minus_1, slot_3);

    c.CheckAssembleTailCallGaps(instr, first_slot + 4,
                                CodeGeneratorTester::kStackSlotPush);
    DirectHandle<Code> code = c.Finalize();
    if (v8_flags.print_code) {
      Print(*code);
    }
  }

  {
    // Generate a mix of stack and register pushes.
    CodeGeneratorTester c(&env);
    Instruction* instr = c.CreateTailCall(first_slot + 4);
    instr
        ->GetOrCreateParallelMove(Instruction::FIRST_GAP_POSITION,
                                  env.main_zone())
        ->AddMove(slot_minus_2, slot_0);
    instr
        ->GetOrCreateParallelMove(Instruction::FIRST_GAP_POSITION,
                                  env.main_zone())
        ->AddMove(r1, slot_1);
    instr
        ->GetOrCreateParallelMove(Instruction::FIRST_GAP_POSITION,
                                  env.main_zone())
        ->AddMove(slot_minus_1, slot_2);
    instr
        ->GetOrCreateParallelMove(Instruction::FIRST_GAP_POSITION,
                                  env.main_zone())
        ->AddMove(r0, slot_3);

    c.CheckAssembleTailCallGaps(instr, first_slot + 4,
                                CodeGeneratorTester::kScalarPush);
    DirectHandle<Code> code = c.Finalize();
    if (v8_flags.print_code) {
      Print(*code);
    }
  }
}

TEST_F(CodeGeneratorTest, PopTempStackSlots) {
  if (kSystemPointerSize == 8 && !TestSimd128Moves()) return;

  constexpr MachineRepresentation kTwoSlotRep =
      kSystemPointerSize == 8 ? MachineRepresentation::kSimd128
                              : MachineRepresentation::kFloat64;

  TestEnvironment env(i_isolate(), zone());
  Handle<FixedArray> state_in = env.GenerateInitialState();

  // Test both a small number of temporary stack slots and a larger count whose
  // byte size exceeds 4095 and is not a multiple of 4096.
  for (int num_cycles : {4, 260}) {
    const int scratch_slots = num_cycles * 4;
    CodeGeneratorTester c(&env, 0, scratch_slots);
    ParallelMove* moves = zone()->New<ParallelMove>(zone());

    for (int i = 0; i < num_cycles; i++) {
      int base = c.first_scratch_spill_slot() + i * 4;
      AllocatedOperand pair_lo(LocationOperand::STACK_SLOT, kTwoSlotRep,
                               base + 1);
      AllocatedOperand pair_hi(LocationOperand::STACK_SLOT, kTwoSlotRep,
                               base + 3);
      AllocatedOperand slot_0(LocationOperand::STACK_SLOT,
                              MachineRepresentation::kTagged, base + 0);
      AllocatedOperand slot_1(LocationOperand::STACK_SLOT,
                              MachineRepresentation::kTagged, base + 1);
      AllocatedOperand slot_2(LocationOperand::STACK_SLOT,
                              MachineRepresentation::kTagged, base + 2);
      AllocatedOperand slot_3(LocationOperand::STACK_SLOT,
                              MachineRepresentation::kTagged, base + 3);
      moves->AddMove(pair_lo, pair_hi);
      moves->AddMove(slot_2, slot_0);
      moves->AddMove(slot_3, slot_1);
    }

    c.CheckAssembleMoves(moves);

    Handle<Code> test = c.FinalizeForExecuting();
    if (v8_flags.print_code) {
      Print(*test);
    }

    DirectHandle<FixedArray> actual = env.Run(test, state_in);
    env.CheckState(actual, state_in);
  }
}

#if V8_TARGET_ARCH_X64
TEST_F(CodeGeneratorTest, TurboFanFrameSlotAlignment) {
  TestEnvironment env(i_isolate(), zone());
  Isolate* isolate = env.main_isolate();
  Linkage linkage(env.test_descriptor());

  // Test both odd fixed headers (JSFunction = 5 slots, Stub = 3 slots)
  // and even fixed headers (CFunction = 2 slots, Wasm = 4 slots).
  for (int fixed_slots : {2, 3, 4, 5}) {
    for (int spill_slots : {0, 1, 2, 3, 4}) {
      for (int return_slots : {0, 1, 2, 3}) {
        Zone local_zone(isolate->allocator(), ZONE_NAME);
        Frame frame(fixed_slots, &local_zone);

        for (int s = 0; s < spill_slots; ++s) {
          frame.AllocateSpillSlot(kSystemPointerSize);
        }
        frame.EnsureReturnSlots(return_slots);

        OptimizedCompilationInfo info("test", &local_zone,
                                      CodeKind::FOR_TESTING);
        CodeGenerator codegen(
            &local_zone, &frame, &linkage, env.instructions(), &info, isolate,
            std::optional<OsrHelper>(), kNoSourcePosition, nullptr,
            AssemblerOptions::Default(isolate), Builtin::kNoBuiltinId, 0, 0);

        // FinishFrame() has now run via CodeGenerator's constructor.
        if (V8_X64_16BYTE_STACK_ALIGNMENT_BOOL) {
          CHECK_EQ(0, frame.GetTotalFrameSlotCount() % 2);
          CHECK_EQ(0, frame.GetReturnSlotCount() % 2);
        } else {
          CHECK_EQ(fixed_slots + spill_slots + return_slots,
                   frame.GetTotalFrameSlotCount());
          CHECK_EQ(return_slots, frame.GetReturnSlotCount());
        }

        CodeGeneratorTester::AssembleConstructFrameForTest(&codegen);
      }
    }
  }
}
#endif

#if V8_TARGET_ARCH_IA32 || V8_TARGET_ARCH_X64 || V8_TARGET_ARCH_ARM64 || \
    V8_TARGET_ARCH_LOONG64
TEST_F(CodeGeneratorTest, GapMoveCycleMixedRep) {
  enum class CycleKind {
    kRegDstWithStackTemp,
    kStackDstWithStackTemp,
    kStackDstWithScratchReg,
    kMixedStackToStack,
    kMixedStackToReg,
    kMixedTwoMoveCycle,
  };

#if V8_TARGET_ARCH_64_BIT
  static constexpr intptr_t kCanary0 =
      static_cast<intptr_t>(0x123456789ABCDEF0ULL);
  static constexpr intptr_t kCanary1 =
      static_cast<intptr_t>(0x23456789ABCDEF01ULL);
  static constexpr intptr_t kCanary2 =
      static_cast<intptr_t>(0x3456789ABCDEF012ULL);
  static constexpr intptr_t kPayload =
      static_cast<intptr_t>(0x5555555555555555ULL);
  static constexpr intptr_t kPayload2 =
      static_cast<intptr_t>(0x6666666666666666ULL);
#else
  static constexpr intptr_t kCanary0 = static_cast<intptr_t>(0x12345678U);
  static constexpr intptr_t kCanary1 = static_cast<intptr_t>(0x23456789U);
  static constexpr intptr_t kCanary2 = static_cast<intptr_t>(0x3456789AU);
  static constexpr intptr_t kPayload = static_cast<intptr_t>(0x55555555U);
  static constexpr intptr_t kPayload2 = static_cast<intptr_t>(0x66666666U);
#endif

  auto RunCycleCheck = [this](MachineRepresentation src_rep,
                              MachineRepresentation dst_rep, CycleKind kind,
                              int check_slot_idx) {
    HandleScope handles(i_isolate());
    Isolate* isolate = i_isolate();
    Zone local_zone(isolate->allocator(), ZONE_NAME);
    Zone* zone = &local_zone;

    MachineSignature::Builder sig_builder(zone, 1, 0);
    sig_builder.AddReturn(MachineType::IntPtr());
    CallDescriptor* desc = Linkage::GetSimplifiedCDescriptor(
        zone, sig_builder.Get(), CallDescriptor::kInitializeRootRegister);
    Linkage linkage(desc);

    ZoneVector<InstructionBlock*> blocks(zone);
    InstructionBlock* block = zone->New<InstructionBlock>(
        zone, RpoNumber::FromInt(0), RpoNumber::Invalid(), RpoNumber::Invalid(),
        RpoNumber::Invalid(), false, false);
    block->mark_needs_frame();
    block->mark_must_construct_frame();
    blocks.push_back(block);

    InstructionSequence sequence(isolate, zone, &blocks);
    Frame frame(desc->CalculateFixedFrameSize(CodeKind::FOR_TESTING), zone);

    // Bracket s1 and s2 with canary slots. Multi-slot stores grow toward
    // smaller slot indices (higher addresses), so an over-wide store into
    // narrow s2_dst overwrites pad_slot1.
    const int s2_bytes =
        std::max(kSystemPointerSize, ElementSizeInBytes(dst_rep));
    int pad_slot0 = frame.AllocateSpillSlot(kSystemPointerSize);
    int s1_index = frame.AllocateSpillSlot(kSimd128Size);
    int pad_slot1 = frame.AllocateSpillSlot(kSystemPointerSize);
    int s2_index = frame.AllocateSpillSlot(s2_bytes);
    int pad_slot2 = frame.AllocateSpillSlot(kSystemPointerSize);

    const int s1_slots = kSimd128Size / kSystemPointerSize;
    const int s2_slots = s2_bytes / kSystemPointerSize;
    const int s1_hi_slot = s1_index - s1_slots + 1;

    const RegisterConfiguration* config = RegisterConfiguration::Default();
    BitVector* allocated_regs =
        zone->New<BitVector>(config->num_general_registers(), zone);
    for (Register reg : desc->CalleeSavedRegisters()) {
      if (config->IsAllocatableGeneralCode(reg.code())) {
        allocated_regs->Add(reg.code());
        break;
      }
    }
    frame.SetAllocatedRegisters(allocated_regs);

    BitVector* allocated_double_regs =
        zone->New<BitVector>(config->num_double_registers(), zone);
    allocated_double_regs->Add(config->GetAllocatableDoubleCode(0));
    allocated_double_regs->Add(config->GetAllocatableDoubleCode(1));
    frame.SetAllocatedDoubleRegisters(allocated_double_regs);

    sequence.StartBlock(RpoNumber::FromInt(0));

    auto AddPtrConstant = [&](intptr_t val) {
      int vreg = sequence.NextVirtualRegister();
#if V8_TARGET_ARCH_64_BIT
      sequence.AddConstant(vreg, Constant(static_cast<int64_t>(val)));
#else
      sequence.AddConstant(vreg, Constant(static_cast<int32_t>(val)));
#endif
      return ConstantOperand(vreg);
    };

    ConstantOperand canary0_op = AddPtrConstant(kCanary0);
    ConstantOperand canary1_op = AddPtrConstant(kCanary1);
    ConstantOperand canary2_op = AddPtrConstant(kCanary2);
    ConstantOperand payload_op = AddPtrConstant(kPayload);
    ConstantOperand payload2_op = AddPtrConstant(kPayload2);

    int zero_fp_vreg = sequence.NextVirtualRegister();
    sequence.AddConstant(zero_fp_vreg, Constant(0.0));

    AllocatedOperand fp0_s128(LocationOperand::REGISTER,
                              MachineRepresentation::kSimd128,
                              config->GetAllocatableDoubleCode(0));
    AllocatedOperand fp0_src(LocationOperand::REGISTER, src_rep,
                             config->GetAllocatableDoubleCode(0));
    AllocatedOperand fp1_f64(LocationOperand::REGISTER,
                             MachineRepresentation::kFloat64,
                             config->GetAllocatableDoubleCode(1));
    AllocatedOperand fp1_s128(LocationOperand::REGISTER,
                              MachineRepresentation::kSimd128,
                              config->GetAllocatableDoubleCode(1));
    AllocatedOperand fp1_dst(LocationOperand::REGISTER, dst_rep,
                             config->GetAllocatableDoubleCode(1));
    AllocatedOperand s1_op(LocationOperand::STACK_SLOT,
                           MachineRepresentation::kSimd128, s1_index);
    AllocatedOperand s2_dst(LocationOperand::STACK_SLOT, dst_rep, s2_index);

    Instruction* init_nop = Instruction::New(zone, kArchNop);
    ParallelMove* init_moves =
        init_nop->GetOrCreateParallelMove(Instruction::START, zone);
    init_moves->AddMove(
        canary0_op,
        AllocatedOperand(LocationOperand::STACK_SLOT,
                         MachineType::PointerRepresentation(), pad_slot0));
    init_moves->AddMove(
        canary1_op,
        AllocatedOperand(LocationOperand::STACK_SLOT,
                         MachineType::PointerRepresentation(), pad_slot1));
    init_moves->AddMove(
        canary2_op,
        AllocatedOperand(LocationOperand::STACK_SLOT,
                         MachineType::PointerRepresentation(), pad_slot2));
    for (int i = 0; i < s1_slots; ++i) {
      init_moves->AddMove(
          payload_op,
          AllocatedOperand(LocationOperand::STACK_SLOT,
                           MachineType::PointerRepresentation(), s1_index - i));
    }
    for (int i = 0; i < s2_slots; ++i) {
      init_moves->AddMove(
          payload2_op,
          AllocatedOperand(LocationOperand::STACK_SLOT,
                           MachineType::PointerRepresentation(), s2_index - i));
    }
    init_moves->AddMove(ConstantOperand(zero_fp_vreg), fp1_f64);

    ParallelMove* init_fp0 =
        init_nop->GetOrCreateParallelMove(Instruction::END, zone);
    init_fp0->AddMove(s1_op, fp0_s128);
    sequence.AddInstruction(init_nop);

    Instruction* cycle_nop = Instruction::New(zone, kArchNop);
    ParallelMove* cycle_moves =
        cycle_nop->GetOrCreateParallelMove(Instruction::START, zone);
    switch (kind) {
      case CycleKind::kRegDstWithStackTemp:
        cycle_moves->AddMove(s1_op, fp0_s128);
        cycle_moves->AddMove(s2_dst, s1_op);
        cycle_moves->AddMove(fp1_s128, s2_dst);
        cycle_moves->AddMove(fp0_src, fp1_dst);
        break;
      case CycleKind::kStackDstWithStackTemp:
        cycle_moves->AddMove(s1_op, fp0_s128);
        cycle_moves->AddMove(s2_dst, s1_op);
        cycle_moves->AddMove(fp0_src, s2_dst);
        break;
      case CycleKind::kStackDstWithScratchReg:
        cycle_moves->AddMove(fp1_s128, fp0_s128);
        cycle_moves->AddMove(s2_dst, fp1_s128);
        cycle_moves->AddMove(fp0_src, s2_dst);
        break;
      case CycleKind::kMixedStackToStack:
        cycle_moves->AddMove(s2_dst, fp0_s128);
        cycle_moves->AddMove(s1_op, s2_dst);
        cycle_moves->AddMove(fp0_src, s1_op);
        break;
      case CycleKind::kMixedStackToReg:
        cycle_moves->AddMove(s1_op, fp1_dst);
        cycle_moves->AddMove(fp0_src, s1_op);
        cycle_moves->AddMove(fp1_s128, fp0_s128);
        break;
      case CycleKind::kMixedTwoMoveCycle:
        cycle_moves->AddMove(s2_dst, fp0_src);
        cycle_moves->AddMove(fp0_src, s2_dst);
        break;
    }

    if (check_slot_idx == 3) {
      ParallelMove* spill_fp1 =
          cycle_nop->GetOrCreateParallelMove(Instruction::END, zone);
      spill_fp1->AddMove(fp1_s128, s1_op);
    }
    sequence.AddInstruction(cycle_nop);

    const std::pair<int, intptr_t> checks[] = {
        {pad_slot0, kCanary0},
        {pad_slot1, kCanary1},
        {pad_slot2, kCanary2},
        {s1_hi_slot, kPayload},
    };
    const auto [slot_to_read, expected_val] = checks[check_slot_idx];

    InstructionOperand ret_inputs[] = {
        ImmediateOperand(ImmediateOperand::INLINE_INT32, 0),
        AllocatedOperand(LocationOperand::REGISTER,
                         MachineType::PointerRepresentation(),
                         kReturnRegister0.code())};
    Instruction* ret_instr =
        Instruction::New(zone, kArchRet, 0, nullptr, arraysize(ret_inputs),
                         ret_inputs, 0, nullptr);
    ParallelMove* pre_ret =
        ret_instr->GetOrCreateParallelMove(Instruction::START, zone);
    pre_ret->AddMove(
        AllocatedOperand(LocationOperand::STACK_SLOT,
                         MachineType::PointerRepresentation(), slot_to_read),
        AllocatedOperand(LocationOperand::REGISTER,
                         MachineType::PointerRepresentation(),
                         kReturnRegister0.code()));

    sequence.AddInstruction(ret_instr);
    sequence.EndBlock(RpoNumber::FromInt(0));

    OptimizedCompilationInfo info("gap_cycle_mixed_rep", zone,
                                  CodeKind::FOR_TESTING);
    CodeGenerator codegen(zone, &frame, &linkage, &sequence, &info, isolate,
                          std::optional<OsrHelper>(), kNoSourcePosition,
                          nullptr, AssemblerOptions::Default(isolate),
                          Builtin::kNoBuiltinId, 0, 0);
    codegen.AssembleCode();
    DirectHandle<Code> code = codegen.FinalizeCode().ToHandleChecked();
    auto fn = GeneratedCode<intptr_t>::FromCode(isolate, *code);
    CHECK_EQ(expected_val, fn.CallSandboxed());
  };

  auto RunCycleTest = [&](MachineRepresentation src_rep,
                          MachineRepresentation dst_rep, CycleKind kind) {
    const bool check_fp1_upper = kind == CycleKind::kMixedStackToReg ||
                                 (kind == CycleKind::kRegDstWithStackTemp &&
                                  src_rep == MachineRepresentation::kSimd128);
    const int num_checks = check_fp1_upper ? 4 : 3;
    for (int i = 0; i < num_checks; ++i) {
      RunCycleCheck(src_rep, dst_rep, kind, i);
    }
  };

  for (CycleKind kind :
       {CycleKind::kRegDstWithStackTemp, CycleKind::kStackDstWithStackTemp,
        CycleKind::kStackDstWithScratchReg, CycleKind::kMixedStackToStack,
        CycleKind::kMixedStackToReg, CycleKind::kMixedTwoMoveCycle}) {
    // Narrower source to wider destination (f32 -> s128, f64 -> s128).
    RunCycleTest(MachineRepresentation::kFloat32,
                 MachineRepresentation::kSimd128, kind);
    RunCycleTest(MachineRepresentation::kFloat64,
                 MachineRepresentation::kSimd128, kind);
    // Wider source to narrower destination (s128 -> f32, s128 -> f64).
    RunCycleTest(MachineRepresentation::kSimd128,
                 MachineRepresentation::kFloat32, kind);
    RunCycleTest(MachineRepresentation::kSimd128,
                 MachineRepresentation::kFloat64, kind);
    // Same representation baseline (s128 -> s128).
    RunCycleTest(MachineRepresentation::kSimd128,
                 MachineRepresentation::kSimd128, kind);
  }
}

namespace {

// Runs a MoveOptimizer + CodeGenerator test that initializes a wide source
// spill slot with distinct payload words and a destination spill slot with
// poison words, invokes `emit_body` to append load/spill instructions using two
// ordered FP registers (`reg_lo < reg_hi`), and checks `dst_slot[word]`.
template <typename EmitBody>
void RunMoveOptimizerFPLoadTest(Isolate* isolate, const char* debug_name,
                                MachineRepresentation wide_rep,
                                int word_to_check, EmitBody&& emit_body) {
#if V8_TARGET_ARCH_64_BIT
  static constexpr intptr_t kPayloadBase =
      static_cast<intptr_t>(0x5152535455565750ULL);
  static constexpr intptr_t kPoisonBase =
      static_cast<intptr_t>(0xDEADBEEFCAFEBA00ULL);
#else
  static constexpr intptr_t kPayloadBase = static_cast<intptr_t>(0x51525350U);
  static constexpr intptr_t kPoisonBase = static_cast<intptr_t>(0xDEADBA00U);
#endif

  HandleScope handles(isolate);
  Zone local_zone(isolate->allocator(), ZONE_NAME);
  Zone* zone = &local_zone;

  MachineSignature::Builder sig_builder(zone, 1, 0);
  sig_builder.AddReturn(MachineType::IntPtr());
  CallDescriptor* desc = Linkage::GetSimplifiedCDescriptor(
      zone, sig_builder.Get(), CallDescriptor::kInitializeRootRegister);
  Linkage linkage(desc);

  ZoneVector<InstructionBlock*> blocks(zone);
  InstructionBlock* block = zone->New<InstructionBlock>(
      zone, RpoNumber::FromInt(0), RpoNumber::Invalid(), RpoNumber::Invalid(),
      RpoNumber::Invalid(), false, false);
  block->mark_needs_frame();
  block->mark_must_construct_frame();
  blocks.push_back(block);

  InstructionSequence sequence(isolate, zone, &blocks);
  Frame frame(desc->CalculateFixedFrameSize(CodeKind::FOR_TESTING), zone);

  const int wide_bytes = ElementSizeInBytes(wide_rep);
  const int wide_slots = wide_bytes / kSystemPointerSize;
  int src_index = frame.AllocateSpillSlot(wide_bytes);
  int dst_index = frame.AllocateSpillSlot(wide_bytes);

  const RegisterConfiguration* config = RegisterConfiguration::Default();
  BitVector* allocated_regs =
      zone->New<BitVector>(config->num_general_registers(), zone);
  for (Register reg : desc->CalleeSavedRegisters()) {
    if (config->IsAllocatableGeneralCode(reg.code())) {
      allocated_regs->Add(reg.code());
      break;
    }
  }
  frame.SetAllocatedRegisters(allocated_regs);

  // Pick two allocatable FP registers with reg_lo < reg_hi so that
  // CompareCanonicalized orders reg_lo before reg_hi unless LoadCompare
  // explicitly separates or orders them by width.
  int reg_lo = config->GetAllocatableDoubleCode(0);
  int reg_hi = config->GetAllocatableDoubleCode(1);
  if (reg_lo > reg_hi) std::swap(reg_lo, reg_hi);
  BitVector* allocated_double_regs =
      zone->New<BitVector>(config->num_double_registers(), zone);
  allocated_double_regs->Add(reg_lo);
  allocated_double_regs->Add(reg_hi);
  frame.SetAllocatedDoubleRegisters(allocated_double_regs);

  sequence.StartBlock(RpoNumber::FromInt(0));

  auto AddPtrConstant = [&](intptr_t val) {
    int vreg = sequence.NextVirtualRegister();
#if V8_TARGET_ARCH_64_BIT
    sequence.AddConstant(vreg, Constant(static_cast<int64_t>(val)));
#else
    sequence.AddConstant(vreg, Constant(static_cast<int32_t>(val)));
#endif
    return ConstantOperand(vreg);
  };

  AllocatedOperand src_slot(LocationOperand::STACK_SLOT, wide_rep, src_index);
  AllocatedOperand dst_slot(LocationOperand::STACK_SLOT, wide_rep, dst_index);

  // Initialize src_slot with distinct payload words and dst_slot with distinct
  // poison words. Mark src_slot and dst_slot as inputs of init_nop so
  // MoveOptimizer does not migrate the initializations into the body.
  InstructionOperand init_inputs[] = {src_slot, dst_slot};
  Instruction* init_nop =
      Instruction::New(zone, kArchNop, 0, nullptr, arraysize(init_inputs),
                       init_inputs, 0, nullptr);
  ParallelMove* init_moves =
      init_nop->GetOrCreateParallelMove(Instruction::START, zone);
  for (int i = 0; i < wide_slots; ++i) {
    init_moves->AddMove(
        AddPtrConstant(kPayloadBase + i),
        AllocatedOperand(LocationOperand::STACK_SLOT,
                         MachineType::PointerRepresentation(), src_index - i));
    init_moves->AddMove(
        AddPtrConstant(kPoisonBase + i),
        AllocatedOperand(LocationOperand::STACK_SLOT,
                         MachineType::PointerRepresentation(), dst_index - i));
  }
  sequence.AddInstruction(init_nop);

  emit_body(zone, &sequence, src_index, dst_index, reg_lo, reg_hi);

  InstructionOperand ret_inputs[] = {
      ImmediateOperand(ImmediateOperand::INLINE_INT32, 0),
      AllocatedOperand(LocationOperand::REGISTER,
                       MachineType::PointerRepresentation(),
                       kReturnRegister0.code())};
  Instruction* ret_instr =
      Instruction::New(zone, kArchRet, 0, nullptr, arraysize(ret_inputs),
                       ret_inputs, 0, nullptr);
  ParallelMove* pre_ret =
      ret_instr->GetOrCreateParallelMove(Instruction::START, zone);
  pre_ret->AddMove(AllocatedOperand(LocationOperand::STACK_SLOT,
                                    MachineType::PointerRepresentation(),
                                    dst_index - word_to_check),
                   AllocatedOperand(LocationOperand::REGISTER,
                                    MachineType::PointerRepresentation(),
                                    kReturnRegister0.code()));
  sequence.AddInstruction(ret_instr);
  sequence.EndBlock(RpoNumber::FromInt(0));

  MoveOptimizer move_optimizer(zone, &sequence);
  move_optimizer.Run();

  OptimizedCompilationInfo info(debug_name, zone, CodeKind::FOR_TESTING);
  CodeGenerator codegen(zone, &frame, &linkage, &sequence, &info, isolate,
                        std::optional<OsrHelper>(), kNoSourcePosition, nullptr,
                        AssemblerOptions::Default(isolate),
                        Builtin::kNoBuiltinId, 0, 0);
  codegen.AssembleCode();
  DirectHandle<Code> code = codegen.FinalizeCode().ToHandleChecked();
  auto fn = GeneratedCode<intptr_t>::FromCode(isolate, *code);
  CHECK_EQ(kPayloadBase + word_to_check, fn.CallSandboxed());
}

}  // namespace

TEST_F(CodeGeneratorTest, MoveOptimizerMixedWidthFPLoad) {
  for (auto [wide_rep, narrow_rep] : std::initializer_list<
           std::pair<MachineRepresentation, MachineRepresentation>>{
           {MachineRepresentation::kSimd128, MachineRepresentation::kFloat64},
           {MachineRepresentation::kSimd128, MachineRepresentation::kFloat32},
           {MachineRepresentation::kFloat64, MachineRepresentation::kFloat32},
       }) {
    const int wide_slots = ElementSizeInBytes(wide_rep) / kSystemPointerSize;
    for (bool with_wide_reg : {false, true}) {
      for (int word = 0; word < wide_slots; ++word) {
        RunMoveOptimizerFPLoadTest(
            i_isolate(), "move_optimizer_mixed_width_fp_load", wide_rep, word,
            [&](Zone* zone, InstructionSequence* sequence, int src_index,
                int dst_index, int reg_lo, int reg_hi) {
              AllocatedOperand src_slot(LocationOperand::STACK_SLOT, wide_rep,
                                        src_index);
              AllocatedOperand dst_slot(LocationOperand::STACK_SLOT, wide_rep,
                                        dst_index);
              AllocatedOperand fp_narrow(LocationOperand::REGISTER, narrow_rep,
                                         reg_lo);
              AllocatedOperand fp_wide(LocationOperand::REGISTER, wide_rep,
                                       reg_hi);

              // Load src_slot into both a narrower FP register and a wider
              // stack slot (and optionally a wider FP register with a higher
              // register code). Mark all destinations as inputs of load_nop so
              // MoveOptimizer runs FinalizeMoves on the mixed-width group.
              InstructionOperand load_inputs_2[] = {fp_narrow, dst_slot};
              InstructionOperand load_inputs_3[] = {fp_narrow, fp_wide,
                                                    dst_slot};
              Instruction* load_nop =
                  with_wide_reg ? Instruction::New(zone, kArchNop, 0, nullptr,
                                                   arraysize(load_inputs_3),
                                                   load_inputs_3, 0, nullptr)
                                : Instruction::New(zone, kArchNop, 0, nullptr,
                                                   arraysize(load_inputs_2),
                                                   load_inputs_2, 0, nullptr);
              ParallelMove* load_moves =
                  load_nop->GetOrCreateParallelMove(Instruction::START, zone);
              load_moves->AddMove(src_slot, fp_narrow);
              if (with_wide_reg) {
                load_moves->AddMove(src_slot, fp_wide);
              }
              load_moves->AddMove(src_slot, dst_slot);
              sequence->AddInstruction(load_nop);
            });
      }
    }
  }
}

TEST_F(CodeGeneratorTest, MoveOptimizerMixedSourceWidthFPLoad) {
  const int wide_slots = kSimd128Size / kSystemPointerSize;
  for (MachineRepresentation narrow_src_dst_rep :
       {MachineRepresentation::kFloat64, MachineRepresentation::kSimd128}) {
    for (MachineRepresentation wide_src_dst_rep :
         {MachineRepresentation::kFloat64, MachineRepresentation::kFloat32}) {
      for (int word = 0; word < wide_slots; ++word) {
        RunMoveOptimizerFPLoadTest(
            i_isolate(), "move_optimizer_mixed_source_width_fp_load",
            MachineRepresentation::kSimd128, word,
            [&](Zone* zone, InstructionSequence* sequence, int src_index,
                int dst_index, int reg_lo, int reg_hi) {
              AllocatedOperand src_s128(LocationOperand::STACK_SLOT,
                                        MachineRepresentation::kSimd128,
                                        src_index);
              AllocatedOperand src_f64(LocationOperand::STACK_SLOT,
                                       MachineRepresentation::kFloat64,
                                       src_index);
              AllocatedOperand dst_s128(LocationOperand::STACK_SLOT,
                                        MachineRepresentation::kSimd128,
                                        dst_index);
              AllocatedOperand fp_lo(LocationOperand::REGISTER,
                                     narrow_src_dst_rep, reg_lo);
              AllocatedOperand fp_hi(LocationOperand::REGISTER,
                                     wide_src_dst_rep, reg_hi);
              AllocatedOperand fp_hi_s128(LocationOperand::REGISTER,
                                          MachineRepresentation::kSimd128,
                                          reg_hi);

              // Pair an 8-byte load (src_f64 -> fp_lo, which zeroes upper 64
              // bits) with a 16-byte load into a narrower-typed register
              // (src_s128 -> fp_hi, where upper lanes remain live for
              // DefineSameAsFirst consumers).
              InstructionOperand load_inputs[] = {fp_lo, fp_hi};
              Instruction* load_nop = Instruction::New(
                  zone, kArchNop, 0, nullptr, arraysize(load_inputs),
                  load_inputs, 0, nullptr);
              ParallelMove* load_moves =
                  load_nop->GetOrCreateParallelMove(Instruction::START, zone);
              load_moves->AddMove(src_f64, fp_lo);
              load_moves->AddMove(src_s128, fp_hi);
              sequence->AddInstruction(load_nop);

              InstructionOperand spill_inputs[] = {dst_s128};
              Instruction* spill_nop = Instruction::New(
                  zone, kArchNop, 0, nullptr, arraysize(spill_inputs),
                  spill_inputs, 0, nullptr);
              ParallelMove* spill_moves =
                  spill_nop->GetOrCreateParallelMove(Instruction::START, zone);
              spill_moves->AddMove(fp_hi_s128, dst_s128);
              sequence->AddInstruction(spill_nop);
            });
      }
    }
  }
}
#endif

#if V8_TARGET_ARCH_64_BIT
TEST_F(CodeGeneratorTest, GapMoveCycleMixedGpRep) {
  enum class CycleKind {
    kRegToRegWithScratchReg,
    kRegToRegWithStackTemp,
    kStackToRegWithScratchReg,
  };

  auto RunCycleCheck = [this](MachineRepresentation src_rep,
                              MachineRepresentation dst_rep, CycleKind kind,
                              uint64_t payload) {
    HandleScope handles(i_isolate());
    Isolate* isolate = i_isolate();
    Zone local_zone(isolate->allocator(), ZONE_NAME);
    Zone* zone = &local_zone;

    MachineSignature::Builder sig_builder(zone, 1, 0);
    sig_builder.AddReturn(MachineType::Uint64());
    CallDescriptor* desc = Linkage::GetSimplifiedCDescriptor(
        zone, sig_builder.Get(), CallDescriptor::kInitializeRootRegister);
    Linkage linkage(desc);

    ZoneVector<InstructionBlock*> blocks(zone);
    InstructionBlock* block = zone->New<InstructionBlock>(
        zone, RpoNumber::FromInt(0), RpoNumber::Invalid(), RpoNumber::Invalid(),
        RpoNumber::Invalid(), false, false);
    block->mark_needs_frame();
    block->mark_must_construct_frame();
    blocks.push_back(block);

    InstructionSequence sequence(isolate, zone, &blocks);
    Frame frame(desc->CalculateFixedFrameSize(CodeKind::FOR_TESTING), zone);

    int s0_index = frame.AllocateSpillSlot(kSystemPointerSize);
    int s1_index = frame.AllocateSpillSlot(kSystemPointerSize);

    const RegisterConfiguration* config = RegisterConfiguration::Default();
    int r0_code = -1;
    int r1_code = -1;
    for (int i = 0; i < config->num_allocatable_general_registers(); ++i) {
      int code = config->GetAllocatableGeneralCode(i);
      if (code == kReturnRegister0.code()) continue;
      if (r0_code == -1) {
        r0_code = code;
      } else {
        r1_code = code;
        break;
      }
    }
    CHECK_NE(r0_code, -1);
    CHECK_NE(r1_code, -1);

    BitVector* allocated_regs =
        zone->New<BitVector>(config->num_general_registers(), zone);
    allocated_regs->Add(r0_code);
    allocated_regs->Add(r1_code);
    for (Register reg : desc->CalleeSavedRegisters()) {
      if (config->IsAllocatableGeneralCode(reg.code())) {
        allocated_regs->Add(reg.code());
        break;
      }
    }
    frame.SetAllocatedRegisters(allocated_regs);
    frame.SetAllocatedDoubleRegisters(
        zone->New<BitVector>(config->num_double_registers(), zone));

    sequence.StartBlock(RpoNumber::FromInt(0));

    auto AddU64Constant = [&](uint64_t val) {
      int vreg = sequence.NextVirtualRegister();
      sequence.AddConstant(vreg, Constant(static_cast<int64_t>(val)));
      return ConstantOperand(vreg);
    };

    ConstantOperand payload_op = AddU64Constant(payload);
    ConstantOperand other0_op = AddU64Constant(0x1122334455667788ULL);
    ConstantOperand other1_op = AddU64Constant(0x99AABBCCDDEEFF00ULL);
    ConstantOperand other2_op = AddU64Constant(0x2468ACE013579BDFULL);

    AllocatedOperand r0_w64(LocationOperand::REGISTER,
                            MachineRepresentation::kWord64, r0_code);
    AllocatedOperand r0_src(LocationOperand::REGISTER, src_rep, r0_code);
    AllocatedOperand r1_w64(LocationOperand::REGISTER,
                            MachineRepresentation::kWord64, r1_code);
    AllocatedOperand r1_dst(LocationOperand::REGISTER, dst_rep, r1_code);
    AllocatedOperand s0_w64(LocationOperand::STACK_SLOT,
                            MachineRepresentation::kWord64, s0_index);
    AllocatedOperand s0_src(LocationOperand::STACK_SLOT, src_rep, s0_index);
    AllocatedOperand s1_w64(LocationOperand::STACK_SLOT,
                            MachineRepresentation::kWord64, s1_index);

    Instruction* init_nop = Instruction::New(zone, kArchNop);
    ParallelMove* init_moves =
        init_nop->GetOrCreateParallelMove(Instruction::START, zone);
    if (kind == CycleKind::kStackToRegWithScratchReg) {
      init_moves->AddMove(payload_op, s0_w64);
      init_moves->AddMove(other0_op, r0_w64);
    } else {
      init_moves->AddMove(payload_op, r0_w64);
      init_moves->AddMove(other0_op, s0_w64);
    }
    init_moves->AddMove(other1_op, r1_w64);
    init_moves->AddMove(other2_op, s1_w64);
    sequence.AddInstruction(init_nop);

    Instruction* cycle_nop = Instruction::New(zone, kArchNop);
    ParallelMove* cycle_moves =
        cycle_nop->GetOrCreateParallelMove(Instruction::START, zone);
    // Order each cycle so that the mixed-width move into r1_dst is the direct
    // blocker of cycle_moves[0] and therefore becomes cycle.back() in
    // GapResolver::PerformCycle.
    switch (kind) {
      case CycleKind::kRegToRegWithScratchReg:
        cycle_moves->AddMove(r1_w64, r0_w64);
        cycle_moves->AddMove(r0_src, r1_dst);
        break;
      case CycleKind::kRegToRegWithStackTemp:
        cycle_moves->AddMove(s1_w64, r0_w64);
        cycle_moves->AddMove(s0_w64, s1_w64);
        cycle_moves->AddMove(r1_w64, s0_w64);
        cycle_moves->AddMove(r0_src, r1_dst);
        break;
      case CycleKind::kStackToRegWithScratchReg:
        cycle_moves->AddMove(r1_w64, s0_w64);
        cycle_moves->AddMove(s0_src, r1_dst);
        break;
    }
    sequence.AddInstruction(cycle_nop);

    InstructionOperand ret_inputs[] = {
        ImmediateOperand(ImmediateOperand::INLINE_INT32, 0),
        AllocatedOperand(LocationOperand::REGISTER,
                         MachineRepresentation::kWord64,
                         kReturnRegister0.code())};
    Instruction* ret_instr =
        Instruction::New(zone, kArchRet, 0, nullptr, arraysize(ret_inputs),
                         ret_inputs, 0, nullptr);
    ParallelMove* pre_ret =
        ret_instr->GetOrCreateParallelMove(Instruction::START, zone);
    pre_ret->AddMove(r1_w64, AllocatedOperand(LocationOperand::REGISTER,
                                              MachineRepresentation::kWord64,
                                              kReturnRegister0.code()));

    sequence.AddInstruction(ret_instr);
    sequence.EndBlock(RpoNumber::FromInt(0));

    OptimizedCompilationInfo info("gap_cycle_mixed_gp_rep", zone,
                                  CodeKind::FOR_TESTING);
    CodeGenerator codegen(zone, &frame, &linkage, &sequence, &info, isolate,
                          std::optional<OsrHelper>(), kNoSourcePosition,
                          nullptr, AssemblerOptions::Default(isolate),
                          Builtin::kNoBuiltinId, 0, 0);
    codegen.AssembleCode();
    DirectHandle<Code> code = codegen.FinalizeCode().ToHandleChecked();
    auto fn = GeneratedCode<uint64_t>::FromCode(isolate, *code);
    CHECK_EQ(payload, fn.CallSandboxed());
  };

  static constexpr uint64_t kFull64Payload = 0x7123456789ABCDEFULL;
  // Bit 31 set with zero upper 32 bits, to catch accidental sign-extension of
  // zero-extended 32-bit values moved into 64-bit destinations.
  static constexpr uint64_t kZeroExtended32Payload = 0x0000000089ABCDEFULL;

  for (CycleKind kind :
       {CycleKind::kRegToRegWithScratchReg, CycleKind::kRegToRegWithStackTemp,
        CycleKind::kStackToRegWithScratchReg}) {
    // 64-bit source to 32-bit destination must preserve upper 32 bits.
    RunCycleCheck(MachineRepresentation::kWord64,
                  MachineRepresentation::kWord32, kind, kFull64Payload);
    RunCycleCheck(MachineRepresentation::kSandboxedPointer,
                  MachineRepresentation::kWord32, kind, kFull64Payload);
    RunCycleCheck(MachineRepresentation::kTagged,
                  MachineRepresentation::kWord32, kind, kFull64Payload);
    RunCycleCheck(MachineRepresentation::kTaggedSigned,
                  MachineRepresentation::kWord32, kind, kFull64Payload);
#ifdef V8_COMPRESS_POINTERS
    RunCycleCheck(MachineRepresentation::kWord64,
                  MachineRepresentation::kCompressed, kind, kFull64Payload);
    RunCycleCheck(MachineRepresentation::kTagged,
                  MachineRepresentation::kCompressed, kind, kFull64Payload);
#endif
    // 32-bit source holding a zero-extended 64-bit value to 64-bit destination.
    RunCycleCheck(MachineRepresentation::kWord32,
                  MachineRepresentation::kWord64, kind, kZeroExtended32Payload);
    RunCycleCheck(MachineRepresentation::kWord32,
                  MachineRepresentation::kTagged, kind, kZeroExtended32Payload);
  }
}

TEST_F(CodeGeneratorTest, MoveOptimizerWideSourceToNarrowGpLoad) {
  static constexpr uint64_t kFull64Payload = 0x7123456789ABCDEFULL;
  enum class Case {
    kSame64BitSlot,
    kMixed32And64BitSlot,
    kConst64Bit,
#if V8_TARGET_ARCH_X64
    kWideSlotRegBeforeNarrowSlotCopy,
#endif
  };

  auto RunCheck = [this](Case test_case) {
    HandleScope handles(i_isolate());
    Isolate* isolate = i_isolate();
    Zone local_zone(isolate->allocator(), ZONE_NAME);
    Zone* zone = &local_zone;

    MachineSignature::Builder sig_builder(zone, 1, 0);
    sig_builder.AddReturn(MachineType::Uint64());
    CallDescriptor* desc = Linkage::GetSimplifiedCDescriptor(
        zone, sig_builder.Get(), CallDescriptor::kInitializeRootRegister);
    Linkage linkage(desc);

    ZoneVector<InstructionBlock*> blocks(zone);
    InstructionBlock* block = zone->New<InstructionBlock>(
        zone, RpoNumber::FromInt(0), RpoNumber::Invalid(), RpoNumber::Invalid(),
        RpoNumber::Invalid(), false, false);
    block->mark_needs_frame();
    block->mark_must_construct_frame();
    blocks.push_back(block);

    InstructionSequence sequence(isolate, zone, &blocks);
    Frame frame(desc->CalculateFixedFrameSize(CodeKind::FOR_TESTING), zone);

    int src_index = frame.AllocateSpillSlot(kSystemPointerSize);
    int dst_index = frame.AllocateSpillSlot(kSystemPointerSize);

    const RegisterConfiguration* config = RegisterConfiguration::Default();
    int r_lo = -1;
    int r_hi = -1;
    for (int i = 0; i < config->num_allocatable_general_registers(); ++i) {
      int code = config->GetAllocatableGeneralCode(i);
      if (code == kReturnRegister0.code()) continue;
      if (r_lo == -1) {
        r_lo = code;
      } else {
        r_hi = code;
        break;
      }
    }
    CHECK_NE(r_lo, -1);
    CHECK_NE(r_hi, -1);
    if (r_lo > r_hi) std::swap(r_lo, r_hi);

    BitVector* allocated_regs =
        zone->New<BitVector>(config->num_general_registers(), zone);
    allocated_regs->Add(r_lo);
    allocated_regs->Add(r_hi);
    for (Register reg : desc->CalleeSavedRegisters()) {
      if (config->IsAllocatableGeneralCode(reg.code())) {
        allocated_regs->Add(reg.code());
        break;
      }
    }
    frame.SetAllocatedRegisters(allocated_regs);
    frame.SetAllocatedDoubleRegisters(
        zone->New<BitVector>(config->num_double_registers(), zone));

    sequence.StartBlock(RpoNumber::FromInt(0));

    int payload_vreg = sequence.NextVirtualRegister();
    sequence.AddConstant(payload_vreg,
                         Constant(static_cast<int64_t>(kFull64Payload)));
    ConstantOperand payload_const(payload_vreg);

    AllocatedOperand src_w64(LocationOperand::STACK_SLOT,
                             MachineRepresentation::kWord64, src_index);
    AllocatedOperand src_w32(LocationOperand::STACK_SLOT,
                             MachineRepresentation::kWord32, src_index);
    AllocatedOperand dst_w64(LocationOperand::STACK_SLOT,
                             MachineRepresentation::kWord64, dst_index);
    AllocatedOperand dst_w32(LocationOperand::STACK_SLOT,
                             MachineRepresentation::kWord32, dst_index);
    AllocatedOperand r_lo_w32(LocationOperand::REGISTER,
                              MachineRepresentation::kWord32, r_lo);
    AllocatedOperand r_hi_w32(LocationOperand::REGISTER,
                              MachineRepresentation::kWord32, r_hi);
    AllocatedOperand r_hi_w64(LocationOperand::REGISTER,
                              MachineRepresentation::kWord64, r_hi);

    InstructionOperand init_inputs[] = {src_w64, dst_w64};
    Instruction* init_nop =
        Instruction::New(zone, kArchNop, 0, nullptr, arraysize(init_inputs),
                         init_inputs, 0, nullptr);
    ParallelMove* init_moves =
        init_nop->GetOrCreateParallelMove(Instruction::START, zone);
    init_moves->AddMove(payload_const, src_w64);
    init_moves->AddMove(payload_const, dst_w64);
    sequence.AddInstruction(init_nop);

    InstructionOperand load_inputs[] = {r_lo_w32, r_hi_w32, dst_w32};
    Instruction* load_nop =
        Instruction::New(zone, kArchNop, 0, nullptr, arraysize(load_inputs),
                         load_inputs, 0, nullptr);
    ParallelMove* load_moves =
        load_nop->GetOrCreateParallelMove(Instruction::START, zone);
    InstructionOperand result_source = r_hi_w64;
    uint64_t expected = kFull64Payload;
    switch (test_case) {
      case Case::kSame64BitSlot:
        load_moves->AddMove(src_w64, r_lo_w32);
        load_moves->AddMove(src_w64, r_hi_w32);
        break;
      case Case::kMixed32And64BitSlot:
        load_moves->AddMove(src_w32, r_lo_w32);
        load_moves->AddMove(src_w64, r_hi_w32);
        break;
      case Case::kConst64Bit:
        load_moves->AddMove(payload_const, r_lo_w32);
        load_moves->AddMove(payload_const, r_hi_w32);
        break;
#if V8_TARGET_ARCH_X64
      case Case::kWideSlotRegBeforeNarrowSlotCopy:
        // src_w64 -> r_lo_w32 preserves upper 32 bits via movq, while
        // src_w32 -> dst_w32 zeroes them via movl + movq on x64.
        load_moves->AddMove(src_w64, r_lo_w32);
        load_moves->AddMove(src_w32, dst_w32);
        result_source = dst_w64;
        expected = static_cast<uint32_t>(kFull64Payload);
        break;
#endif
    }
    sequence.AddInstruction(load_nop);

    InstructionOperand ret_inputs[] = {
        ImmediateOperand(ImmediateOperand::INLINE_INT32, 0),
        AllocatedOperand(LocationOperand::REGISTER,
                         MachineRepresentation::kWord64,
                         kReturnRegister0.code())};
    Instruction* ret_instr =
        Instruction::New(zone, kArchRet, 0, nullptr, arraysize(ret_inputs),
                         ret_inputs, 0, nullptr);
    ParallelMove* pre_ret =
        ret_instr->GetOrCreateParallelMove(Instruction::START, zone);
    pre_ret->AddMove(result_source,
                     AllocatedOperand(LocationOperand::REGISTER,
                                      MachineRepresentation::kWord64,
                                      kReturnRegister0.code()));
    sequence.AddInstruction(ret_instr);
    sequence.EndBlock(RpoNumber::FromInt(0));

    MoveOptimizer move_optimizer(zone, &sequence);
    move_optimizer.Run();

    OptimizedCompilationInfo info("move_optimizer_wide_source_narrow_gp_load",
                                  zone, CodeKind::FOR_TESTING);
    CodeGenerator codegen(zone, &frame, &linkage, &sequence, &info, isolate,
                          std::optional<OsrHelper>(), kNoSourcePosition,
                          nullptr, AssemblerOptions::Default(isolate),
                          Builtin::kNoBuiltinId, 0, 0);
    codegen.AssembleCode();
    DirectHandle<Code> code = codegen.FinalizeCode().ToHandleChecked();
    auto fn = GeneratedCode<uint64_t>::FromCode(isolate, *code);
    CHECK_EQ(expected, fn.CallSandboxed());
  };

  RunCheck(Case::kSame64BitSlot);
  RunCheck(Case::kMixed32And64BitSlot);
  RunCheck(Case::kConst64Bit);
#if V8_TARGET_ARCH_X64
  RunCheck(Case::kWideSlotRegBeforeNarrowSlotCopy);
#endif
}
#endif  // V8_TARGET_ARCH_64_BIT

#if V8_TARGET_ARCH_X64 || V8_TARGET_ARCH_IA32 || V8_TARGET_ARCH_ARM || \
    (V8_ENABLE_WEBASSEMBLY && V8_TARGET_ARCH_ARM64)
namespace {

constexpr uint64_t kGapTempVal0 = 0x4004000011111111ULL;
constexpr uint64_t kGapTempVal1 = 0x4010000022222222ULL;
constexpr uint64_t kGapTempVal2 = 0x4018000033333333ULL;
constexpr uint64_t kGapTempVal3 = 0x4020000044444444ULL;

// Shared harness for regression tests verifying that GapResolver temporary
// stack slots pushed while SP differs dynamically from FP are addressed via SP.
struct GapMoveTempSlotHarness {
  Isolate* isolate;
  HandleScope handles;
  Zone zone;
  CallDescriptor* desc;
  Linkage linkage;
  ZoneVector<InstructionBlock*> blocks;
  InstructionSequence sequence;
  Frame frame;
  const RegisterConfiguration* config = RegisterConfiguration::Default();
  BitVector* allocated_regs;
  BitVector* allocated_double_regs;

  // 4 contiguous pointer-sized slots for the multi-cycle bailout pattern.
  int multi_base;
  AllocatedOperand pair_lo;
  AllocatedOperand pair_hi;
  AllocatedOperand slot0;
  AllocatedOperand slot1;
  AllocatedOperand slot2;
  AllocatedOperand slot3;

  static CallDescriptor* CreateDescriptor(Zone* zone) {
    MachineSignature::Builder sig_builder(zone, 1, 0);
    sig_builder.AddReturn(MachineType::IntPtr());
    return Linkage::GetSimplifiedCDescriptor(
        zone, sig_builder.Get(), CallDescriptor::kInitializeRootRegister);
  }

  static ZoneVector<InstructionBlock*> CreateBlocks(Zone* zone) {
    ZoneVector<InstructionBlock*> blocks(zone);
    InstructionBlock* block = zone->New<InstructionBlock>(
        zone, RpoNumber::FromInt(0), RpoNumber::Invalid(), RpoNumber::Invalid(),
        RpoNumber::Invalid(), false, false);
    block->mark_needs_frame();
    block->mark_must_construct_frame();
    blocks.push_back(block);
    return blocks;
  }

  GapMoveTempSlotHarness(Isolate* isolate, bool invalidates_sp)
      : isolate(isolate),
        handles(isolate),
        zone(isolate->allocator(), ZONE_NAME),
        desc(CreateDescriptor(&zone)),
        linkage(desc),
        blocks(CreateBlocks(&zone)),
        sequence(isolate, &zone, &blocks),
        frame(desc->CalculateFixedFrameSize(CodeKind::FOR_TESTING), &zone),
        allocated_regs(
            zone.New<BitVector>(config->num_general_registers(), &zone)),
        allocated_double_regs(
            zone.New<BitVector>(config->num_double_registers(), &zone)),
        multi_base(
            frame.AllocateSpillSlot(4 * kSystemPointerSize, kSimd128Size) - 3),
        pair_lo(LocationOperand::STACK_SLOT,
                kSystemPointerSize == 8 ? MachineRepresentation::kSimd128
                                        : MachineRepresentation::kFloat64,
                multi_base + 1),
        pair_hi(LocationOperand::STACK_SLOT,
                kSystemPointerSize == 8 ? MachineRepresentation::kSimd128
                                        : MachineRepresentation::kFloat64,
                multi_base + 3),
        slot0(LocationOperand::STACK_SLOT, MachineType::PointerRepresentation(),
              multi_base + 0),
        slot1(LocationOperand::STACK_SLOT, MachineType::PointerRepresentation(),
              multi_base + 1),
        slot2(LocationOperand::STACK_SLOT, MachineType::PointerRepresentation(),
              multi_base + 2),
        slot3(LocationOperand::STACK_SLOT, MachineType::PointerRepresentation(),
              multi_base + 3) {
    if (invalidates_sp) frame.set_invalidates_sp();
    sequence.StartBlock(RpoNumber::FromInt(0));
  }

  ConstantOperand AddPtrConstant(intptr_t val) {
    int vreg = sequence.NextVirtualRegister();
#if V8_TARGET_ARCH_64_BIT
    sequence.AddConstant(vreg, Constant(static_cast<int64_t>(val)));
#else
    sequence.AddConstant(vreg, Constant(static_cast<int32_t>(val)));
#endif
    return ConstantOperand(vreg);
  }

  void InitMultiSlots(ParallelMove* moves) {
    moves->AddMove(AddPtrConstant(static_cast<intptr_t>(kGapTempVal0)), slot0);
    moves->AddMove(AddPtrConstant(static_cast<intptr_t>(kGapTempVal1)), slot1);
    moves->AddMove(AddPtrConstant(static_cast<intptr_t>(kGapTempVal2)), slot2);
    moves->AddMove(AddPtrConstant(static_cast<intptr_t>(kGapTempVal3)), slot3);
  }

  // Multi-cycle parallel move where slot2 -> slot0 is shared by two cycles,
  // forcing GapResolver::PerformMove to Push(slot2) and later read the returned
  // scratch operand via AssembleMove.
  void AddMultiCycleMoves(ParallelMove* gap) const {
    gap->AddMove(slot2, slot0);
    gap->AddMove(pair_lo, pair_hi);
    gap->AddMove(slot0, slot1);
  }

  std::pair<int, intptr_t> MultiCycleCheck(int check_idx) const {
    const std::pair<int, intptr_t> checks[] = {
        {multi_base + 0, static_cast<intptr_t>(kGapTempVal2)},
        {multi_base + 1, static_cast<intptr_t>(kGapTempVal0)},
        {multi_base + 2, static_cast<intptr_t>(kGapTempVal0)},
        {multi_base + 3, static_cast<intptr_t>(kGapTempVal1)},
    };
    return checks[check_idx];
  }

  void FinalizeAndRun(const char* name, int read_slot, intptr_t expected) {
    frame.SetAllocatedRegisters(allocated_regs);
    frame.SetAllocatedDoubleRegisters(allocated_double_regs);

    InstructionOperand ret_inputs[] = {
        ImmediateOperand(ImmediateOperand::INLINE_INT32, 0),
        AllocatedOperand(LocationOperand::REGISTER,
                         MachineType::PointerRepresentation(),
                         kReturnRegister0.code())};
    Instruction* ret_instr =
        Instruction::New(&zone, kArchRet, 0, nullptr, arraysize(ret_inputs),
                         ret_inputs, 0, nullptr);
    ret_instr->GetOrCreateParallelMove(Instruction::START, &zone)
        ->AddMove(
            AllocatedOperand(LocationOperand::STACK_SLOT,
                             MachineType::PointerRepresentation(), read_slot),
            AllocatedOperand(LocationOperand::REGISTER,
                             MachineType::PointerRepresentation(),
                             kReturnRegister0.code()));
    sequence.AddInstruction(ret_instr);
    sequence.EndBlock(RpoNumber::FromInt(0));

    OptimizedCompilationInfo info(name, &zone, CodeKind::FOR_TESTING);
    CodeGenerator codegen(&zone, &frame, &linkage, &sequence, &info, isolate,
                          std::optional<OsrHelper>(), kNoSourcePosition,
                          nullptr, AssemblerOptions::Default(isolate),
                          Builtin::kNoBuiltinId, 0, 0);
    codegen.AssembleCode();
    DirectHandle<Code> code = codegen.FinalizeCode().ToHandleChecked();
    auto fn = GeneratedCode<intptr_t>::FromCode(isolate, *code);
    CHECK_EQ(expected, fn.CallSandboxed());
  }
};

}  // namespace
#endif

#if V8_TARGET_ARCH_X64 || V8_TARGET_ARCH_IA32 || V8_TARGET_ARCH_ARM
namespace {
intptr_t NoOpCFunction() { return 0; }
}  // namespace

// Regression test for https://crbug.com/592265138: GapResolver temporary stack
// slots pushed between kArchPrepareCallCFunction (which dynamically aligns SP
// without updating sp_delta) and kArchCallCFunction must be addressed
// SP-relatively, not FP-relatively (which would alias the saved SP or C stack
// arguments).
TEST_F(CodeGeneratorTest, GapMoveTempStackSlotAfterPrepareCallCFunction) {
  enum class Pattern {
    kPushFpRegPopFpSlot,
    kPushFpSlotPopFpReg,
    kMultiCycleBailout,
  };

  auto RunCheck = [this](Pattern pattern, MachineRepresentation fp_rep,
                         bool extra_pad_slot, int num_c_params, int check_idx) {
    GapMoveTempSlotHarness h(i_isolate(), /*invalidates_sp=*/false);
    Zone* zone = &h.zone;

    const int fp_size = ElementSizeInBytes(fp_rep);
    const int fp_slots = fp_size / kSystemPointerSize;
    int s0_slot = h.frame.AllocateSpillSlot(fp_size);
    int s1_slot = h.frame.AllocateSpillSlot(fp_size);
    int s2_slot = h.frame.AllocateSpillSlot(fp_size);
    int s3_slot = h.frame.AllocateSpillSlot(fp_size);

    // Allocate extra_pad_slot after all aligned spill slots (and past any
    // alignment holes left in AlignedSlotAllocator) so it genuinely flips the
    // frame's slot-count parity before PrepareCallCFunction.
    if (extra_pad_slot) {
      int slots_before = h.frame.GetTotalFrameSlotCount();
      while (h.frame.GetTotalFrameSlotCount() == slots_before) {
        h.frame.AllocateSpillSlot(kSystemPointerSize);
      }
      CHECK_EQ(h.frame.GetTotalFrameSlotCount(), slots_before + 1);
    }

#if V8_TARGET_ARCH_IA32
    h.allocated_regs->Add(h.config->GetAllocatableGeneralCode(0));
#endif
    int fp0_code = fp_rep == MachineRepresentation::kSimd128
                       ? h.config->GetAllocatableSimd128Code(0)
                       : h.config->GetAllocatableDoubleCode(0);
    h.allocated_double_regs->Add(h.config->GetAllocatableDoubleCode(0));

    ImmediateOperand callee_op = h.sequence.AddImmediate(
        Constant(ExternalReference::Create(FUNCTION_ADDR(NoOpCFunction))));

    AllocatedOperand fp0(LocationOperand::REGISTER, fp_rep, fp0_code);
    AllocatedOperand s0(LocationOperand::STACK_SLOT, fp_rep, s0_slot);
    AllocatedOperand s1(LocationOperand::STACK_SLOT, fp_rep, s1_slot);
    AllocatedOperand s2(LocationOperand::STACK_SLOT, fp_rep, s2_slot);
    AllocatedOperand s3(LocationOperand::STACK_SLOT, fp_rep, s3_slot);

    // Initialize every pointer-sized sub-slot of s0..s3, then load fp0 from s0
    // in the END gap so both kFloat64 and kSimd128 work uniformly.
    Instruction* init_nop = Instruction::New(zone, kArchNop);
    ParallelMove* init_moves =
        init_nop->GetOrCreateParallelMove(Instruction::START, zone);
    auto InitFpSlot = [&](int slot_end, uint64_t base_val) {
      for (int i = 0; i < fp_slots; ++i) {
        init_moves->AddMove(
            h.AddPtrConstant(static_cast<intptr_t>(base_val + i)),
            AllocatedOperand(LocationOperand::STACK_SLOT,
                             MachineType::PointerRepresentation(),
                             slot_end - i));
      }
    };
    InitFpSlot(s0_slot, kGapTempVal0);
    InitFpSlot(s1_slot, kGapTempVal1);
    InitFpSlot(s2_slot, kGapTempVal2);
    InitFpSlot(s3_slot, 0);
    h.InitMultiSlots(init_moves);
    init_nop->GetOrCreateParallelMove(Instruction::END, zone)->AddMove(s0, fp0);
    h.sequence.AddInstruction(init_nop);

    auto EmitPrepareCallC = [&](int params) {
#if V8_TARGET_ARCH_IA32
      InstructionOperand temp = AllocatedOperand(
          LocationOperand::REGISTER, MachineType::PointerRepresentation(),
          h.config->GetAllocatableGeneralCode(0));
      h.sequence.AddInstruction(Instruction::New(
          zone, kArchPrepareCallCFunction | MiscField::encode(params), 0,
          nullptr, 0, nullptr, 1, &temp));
#else
      h.sequence.AddInstruction(Instruction::New(
          zone, kArchPrepareCallCFunction | MiscField::encode(params)));
#endif
    };

    auto CreateCallC = [&](int params) {
      InstructionOperand call_inputs[] = {
          callee_op, ImmediateOperand(
                         ImmediateOperand::INLINE_INT32,
                         ParamField::encode(params) | FPParamField::encode(0))};
      Instruction* call =
          Instruction::New(zone, kArchCallCFunction, 0, nullptr,
                           arraysize(call_inputs), call_inputs, 0, nullptr);
      call->MarkAsCall();
      return call;
    };

    EmitPrepareCallC(num_c_params);

    Instruction* call1 = CreateCallC(num_c_params);
    if (pattern == Pattern::kPushFpSlotPopFpReg) {
      // Spill fp0 in the END gap before CallCFunction clobbers caller-saved
      // FP registers.
      Instruction* cycle_nop = Instruction::New(zone, kArchNop);
      ParallelMove* gap =
          cycle_nop->GetOrCreateParallelMove(Instruction::START, zone);
      gap->AddMove(s2, s1);
      gap->AddMove(s1, fp0);
      gap->AddMove(fp0, s2);
      cycle_nop->GetOrCreateParallelMove(Instruction::END, zone)
          ->AddMove(fp0, s3);
      h.sequence.AddInstruction(cycle_nop);
    } else if (pattern == Pattern::kPushFpRegPopFpSlot) {
      ParallelMove* gap =
          call1->GetOrCreateParallelMove(Instruction::START, zone);
      gap->AddMove(s1, fp0);
      gap->AddMove(fp0, s2);
      gap->AddMove(s2, s1);
    } else {
      h.AddMultiCycleMoves(
          call1->GetOrCreateParallelMove(Instruction::START, zone));
    }
    h.sequence.AddInstruction(call1);

    // Emit a second C call so any stack pointer corruption left behind by the
    // first call is immediately observed instead of being masked by the
    // frame epilogue's mov sp, fp.
    EmitPrepareCallC(1);
    h.sequence.AddInstruction(CreateCallC(1));

    const auto [read_slot, expected] = [&]() -> std::pair<int, intptr_t> {
      if (pattern == Pattern::kMultiCycleBailout) {
        return h.MultiCycleCheck(check_idx);
      }
      const std::pair<int, intptr_t> checks[] = {
          {s1_slot, static_cast<intptr_t>(kGapTempVal2)},
          {s2_slot, static_cast<intptr_t>(kGapTempVal0)},
          {s3_slot, static_cast<intptr_t>(kGapTempVal1)},
      };
      return checks[check_idx];
    }();
    h.FinalizeAndRun("gap_temp_after_prepare_c_call", read_slot, expected);
  };

  for (bool extra_pad_slot : {false, true}) {
    for (int num_c_params : {1, 7}) {
      // Include kSimd128 alongside kFloat64: on ARM with VFP32DREGS, two
      // scratch D registers are available so kFloat64 cycles still fit in a
      // scratch register, whereas kSimd128 exhausts the single scratch Q
      // register and exercises the sub sp / AssembleMove Push()/Pop() paths.
      for (MachineRepresentation fp_rep :
           {MachineRepresentation::kFloat64, MachineRepresentation::kSimd128}) {
        if (fp_rep == MachineRepresentation::kSimd128 && !TestSimd128Moves()) {
          continue;
        }
        for (int i : {0, 1}) {
          RunCheck(Pattern::kPushFpRegPopFpSlot, fp_rep, extra_pad_slot,
                   num_c_params, i);
        }
        for (int i : {0, 1, 2}) {
          RunCheck(Pattern::kPushFpSlotPopFpReg, fp_rep, extra_pad_slot,
                   num_c_params, i);
        }
      }
      if (kSystemPointerSize != 8 || TestSimd128Moves()) {
        for (int i : {0, 1, 2, 3}) {
          RunCheck(Pattern::kMultiCycleBailout, MachineRepresentation::kFloat64,
                   extra_pad_slot, num_c_params, i);
        }
      }
    }
  }
}
#endif  // V8_TARGET_ARCH_X64 || V8_TARGET_ARCH_IA32 || V8_TARGET_ARCH_ARM

#if V8_ENABLE_WEBASSEMBLY && (V8_TARGET_ARCH_X64 || V8_TARGET_ARCH_IA32 || \
                              V8_TARGET_ARCH_ARM || V8_TARGET_ARCH_ARM64)
// Regression test for GapResolver temporary stack slots while SP has been
// switched away from FP via kArchSetStackPointer (as in Wasm stack switching).
TEST_F(CodeGeneratorTest, GapMoveTempStackSlotAfterSetStackPointer) {
  if (kSystemPointerSize == 8 && !TestSimd128Moves()) return;

  constexpr int32_t kSpShiftBytes = 64;

  for (int check_idx : {0, 1, 2, 3}) {
    GapMoveTempSlotHarness h(i_isolate(), /*invalidates_sp=*/true);
    Zone* zone = &h.zone;

    int saved_sp_slot = h.frame.AllocateSpillSlot(kSystemPointerSize);
    int gp0_code = h.config->GetAllocatableGeneralCode(0);
    h.allocated_regs->Add(gp0_code);

    AllocatedOperand gp0(LocationOperand::REGISTER,
                         MachineType::PointerRepresentation(), gp0_code);
    AllocatedOperand saved_sp(LocationOperand::STACK_SLOT,
                              MachineType::PointerRepresentation(),
                              saved_sp_slot);

    // Initialize slots and read current SP into gp0.
    InstructionOperand sp_out = gp0;
    Instruction* load_sp = Instruction::New(zone, kArchStackPointer, 1, &sp_out,
                                            0, nullptr, 0, nullptr);
    h.InitMultiSlots(
        load_sp->GetOrCreateParallelMove(Instruction::START, zone));
    h.sequence.AddInstruction(load_sp);

    // Spill the original SP in the START gap (after load_sp has executed), then
    // shift SP downward by kSpShiftBytes without updating sp_delta. Staying on
    // the same stack below FP also keeps simulator stack-bounds checks valid.
    InstructionOperand sub_out = gp0;
    InstructionOperand sub_inputs[] = {
        gp0, ImmediateOperand(ImmediateOperand::INLINE_INT32, kSpShiftBytes)};
#if V8_TARGET_ARCH_X64
    InstructionCode sub_op = kX64Sub;
#elif V8_TARGET_ARCH_IA32
    InstructionCode sub_op = kIA32Sub;
#elif V8_TARGET_ARCH_ARM
    InstructionCode sub_op =
        kArmSub | AddressingModeField::encode(kMode_Operand2_I);
#elif V8_TARGET_ARCH_ARM64
    InstructionCode sub_op = kArm64Sub;
#endif
    Instruction* sub_sp =
        Instruction::New(zone, sub_op, 1, &sub_out, arraysize(sub_inputs),
                         sub_inputs, 0, nullptr);
    sub_sp->GetOrCreateParallelMove(Instruction::START, zone)
        ->AddMove(gp0, saved_sp);
    h.sequence.AddInstruction(sub_sp);

    InstructionOperand set_sp_in = gp0;
    h.sequence.AddInstruction(Instruction::New(
        zone, kArchSetStackPointer, 0, nullptr, 1, &set_sp_in, 0, nullptr));

    Instruction* cycle_nop = Instruction::New(zone, kArchNop);
    h.AddMultiCycleMoves(
        cycle_nop->GetOrCreateParallelMove(Instruction::START, zone));
    h.sequence.AddInstruction(cycle_nop);

    // Restore original SP before returning (epilogue pops callee-saved regs).
    Instruction* restore_sp = Instruction::New(
        zone, kArchSetStackPointer, 0, nullptr, 1, &set_sp_in, 0, nullptr);
    restore_sp->GetOrCreateParallelMove(Instruction::START, zone)
        ->AddMove(saved_sp, gp0);
    h.sequence.AddInstruction(restore_sp);

    const auto [read_slot, expected] = h.MultiCycleCheck(check_idx);
    h.FinalizeAndRun("gap_temp_after_set_sp", read_slot, expected);
  }
}
#endif  // V8_ENABLE_WEBASSEMBLY && ...

#if V8_ENABLE_WEBASSEMBLY
namespace {

std::shared_ptr<wasm::NativeModule> AllocateNativeModule(Isolate* isolate,
                                                         size_t code_size) {
  std::shared_ptr<wasm::WasmModule> module(new wasm::WasmModule());
  module->num_defined_functions = 1;
  // We have to add the code object to a NativeModule, because the
  // WasmCallDescriptor assumes that code is on the native heap and not
  // within a code object.
  auto native_module = wasm::GetWasmEngine()->NewNativeModule(
      isolate, wasm::WasmEnabledFeatures::All(), wasm::WasmDetectedFeatures{},
      wasm::CompileTimeImports{}, std::move(module), code_size);
  native_module->SetWireBytes({});
  return native_module;
}

}  // namespace

// Test stack argument pushing with some gaps that require stack pointer
// adjustment.
TEST_F(CodeGeneratorTest, Regress_1171759) {
  // Create a minimal callee with enlough parameters to exhaust parameter
  // registers and force some stack parameters.
  constexpr int kDoubleParams = 16;
  // These are followed by a single, and another double to create a gap.
  constexpr int kTotalParams = kDoubleParams + 2;

  wasm::FunctionSig::Builder builder(zone(), 1, kTotalParams);
  // Make the first parameter slots double width.
  for (int i = 0; i < kDoubleParams; i++) {
    builder.AddParam(wasm::ValueType::For(MachineType::Float64()));
  }
  // Allocate a single parameter.
  builder.AddParam(wasm::ValueType::For(MachineType::Float32()));
  // Allocate a double parameter which should create a stack gap.
  builder.AddParam(wasm::ValueType::For(MachineType::Float64()));

  builder.AddReturn(wasm::ValueType::For(MachineType::Int32()));

  CallDescriptor* desc = compiler::GetWasmCallDescriptor(
      zone(), builder.Get(), WasmCallKind::kWasmIndirectFunction);

  RawMachineAssembler m(i_isolate(), zone()->New<TFGraph>(zone()), desc,
                        MachineType::PointerRepresentation(),
                        InstructionSelector::SupportedMachineOperatorFlags());

  m.Return(m.Int32Constant(0));

  OptimizedCompilationInfo info("testing", zone(), CodeKind::WASM_FUNCTION);
  wasm::WasmCompilationResult result = Pipeline::GenerateWasmCodeForTesting(
      &info, i_isolate(), desc, m.graph(),
      AssemblerOptions::Default(i_isolate()), m.ExportForTest());
  CHECK(result.succeeded());

  std::shared_ptr<wasm::NativeModule> module =
      AllocateNativeModule(i_isolate(), result.code_desc.instr_size);
  wasm::WasmCodeRefScope wasm_code_ref_scope;
  wasm::WasmCode* wasm_code =
      module->AddCodeForTesting(result, desc->signature_hash());
  WasmCodePointer code_pointer =
      wasm::GetProcessWideWasmCodePointerTable()->AllocateAndInitializeEntry(
          wasm_code->instruction_start(), wasm_code->signature_hash());

  // Generate a minimal calling function, to push stack arguments.
  RawMachineAssemblerTester<int32_t> mt(i_isolate(), zone());
  Node* function = mt.IntPtrConstant(code_pointer.value());
  Node* dummy_context = mt.PointerConstant(nullptr);
  Node* double_slot = mt.Float64Constant(0);
  Node* single_slot_that_creates_gap = mt.Float32Constant(0);
  Node* call_inputs[] = {function,
                         dummy_context,
                         double_slot,
                         double_slot,
                         double_slot,
                         double_slot,
                         double_slot,
                         double_slot,
                         double_slot,
                         double_slot,
                         double_slot,
                         double_slot,
                         double_slot,
                         double_slot,
                         double_slot,
                         double_slot,
                         double_slot,
                         double_slot,
                         single_slot_that_creates_gap,
                         double_slot};

  Node* call =
      mt.AddNode(mt.common()->Call(desc), 2 + kTotalParams, call_inputs);

  mt.Return(call);

  CHECK_EQ(0, mt.Call());

  wasm::GetProcessWideWasmCodePointerTable()->FreeEntry(code_pointer);
}

#endif  // V8_ENABLE_WEBASSEMBLY

}  // namespace code_generator_unittest
}  // namespace compiler
}  // namespace internal
}  // namespace v8
