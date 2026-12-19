// Copyright 2025 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <limits>

#include "include/v8-array-buffer.h"
#include "src/execution/isolate.h"
#include "src/heap/factory-inl.h"
#include "src/objects/bytecode-array-inl.h"
#include "src/objects/bytecode-array.h"
#include "src/objects/elements-kind.h"
#include "src/objects/elements.h"
#include "src/objects/fixed-array-inl.h"
#include "src/objects/fixed-primitive-array-inl.h"
#include "src/objects/js-array-buffer-inl.h"
#include "src/objects/js-array-inl.h"
#include "src/objects/objects-inl.h"
#include "src/objects/shared-function-info.h"
#include "src/sandbox/testing.h"
#include "test/unittests/test-utils.h"

#ifdef V8_ENABLE_SANDBOX

namespace v8 {
namespace internal {

namespace {

// In builds with V8_LOGGING_LEVEL == 0, CHECK drops its message string.
// Otherwise require the "Check failed:" prefix so release CHECK/SBXCHECK
// failures are distinguished from DCHECK ("Debug check failed:") and
// UNREACHABLE ("unreachable code").
constexpr const char* ExpectedSbxCheckMessage(
    [[maybe_unused]] const char* msg) {
#if V8_LOGGING_LEVEL == 0
  return "";
#else
  return msg;
#endif
}

}  // namespace

using SandboxViolationTest = TestWithNativeContext;

TEST_F(SandboxViolationTest, SandboxViolationOnInvalidBytecode) {
  // We expect the process to abort_with_sandbox_violation when executing
  // invalid bytecode in the interpreter as that can be a symptom of bytecode
  // corruption (or similar), which can allow breaking out of the sandbox.
  //
  // For this test we create a function with valid bytecode, then corrupt it to
  // test that we detect this correctly.
  const char* script = "function f() { return 42; }; f(); f";
  Handle<JSFunction> func = RunJS<JSFunction>(script);

  Isolate* i_isolate = isolate();
  Handle<SharedFunctionInfo> shared(func->shared(), i_isolate);
  CHECK(shared->HasBytecodeArray());
  Handle<BytecodeArray> bytecode_array(shared->GetBytecodeArray(i_isolate),
                                       i_isolate);

  uint8_t* bytecode =
      reinterpret_cast<uint8_t*>(bytecode_array->GetFirstBytecodeAddress());
  bytecode[0] = 0xFF;

  ASSERT_DEATH_IF_SUPPORTED(RunJS("f()"), "V8 sandbox violation detected!");
}

TEST_F(SandboxViolationTest, FastElementsFillRejectsOutOfRangeEnd) {
  Isolate* i_isolate = isolate();
  Handle<JSArray> double_arr = RunJS<JSArray>("[1.5, 2.5]");
  Handle<JSArray> smi_arr = RunJS<JSArray>("[1, 2]");
  ASSERT_EQ(double_arr->GetElementsKind(), PACKED_DOUBLE_ELEMENTS);
  ASSERT_EQ(smi_arr->GetElementsKind(), PACKED_SMI_ELEMENTS);

  DirectHandle<Object> double_val = i_isolate->factory()->NewHeapNumber(3.5);
  DirectHandle<Object> smi_val(Smi::FromInt(9), i_isolate);

  // Valid fast-elements fills (including capacity growth) succeed.
  ASSERT_FALSE(ElementsAccessor::ForKind(PACKED_DOUBLE_ELEMENTS)
                   ->Fill(i_isolate, double_arr, double_val, 0, 4)
                   .is_null());
  double_arr->set_length(Smi::FromInt(4));
  EXPECT_EQ(Cast<FixedDoubleArray>(double_arr->elements())->get_scalar(0), 3.5);
  EXPECT_EQ(Cast<FixedDoubleArray>(double_arr->elements())->get_scalar(3), 3.5);

  ASSERT_FALSE(ElementsAccessor::ForKind(PACKED_SMI_ELEMENTS)
                   ->Fill(i_isolate, smi_arr, smi_val, 0, 4)
                   .is_null());
  smi_arr->set_length(Smi::FromInt(4));
  EXPECT_EQ(Cast<FixedArray>(smi_arr->elements())->get(0), Smi::FromInt(9));
  EXPECT_EQ(Cast<FixedArray>(smi_arr->elements())->get(3), Smi::FromInt(9));

  constexpr size_t kLargeStart = size_t{0x600000000ULL};
  constexpr size_t kLargeEnd = size_t{0x600000001ULL};
  constexpr uint32_t kOverMaxLength = FixedDoubleArray::kMaxLength + 1;
  const char* kExpectedMaxLength = ExpectedSbxCheckMessage(
      "Check failed: end <= static_cast<size_t>\\(BackingStore::kMaxLength\\)");

  ASSERT_DEATH_IF_SUPPORTED(
      USE(ElementsAccessor::ForKind(PACKED_DOUBLE_ELEMENTS)
              ->Fill(i_isolate, double_arr, double_val, kLargeStart,
                     kLargeEnd)),
      kExpectedMaxLength);

  ASSERT_DEATH_IF_SUPPORTED(
      USE(ElementsAccessor::ForKind(PACKED_DOUBLE_ELEMENTS)
              ->Fill(i_isolate, double_arr, double_val, 0, kOverMaxLength)),
      kExpectedMaxLength);

  ASSERT_DEATH_IF_SUPPORTED(
      USE(ElementsAccessor::ForKind(PACKED_SMI_ELEMENTS)
              ->Fill(i_isolate, smi_arr, smi_val, kLargeStart, kLargeEnd)),
      kExpectedMaxLength);
}

TEST_F(SandboxViolationTest,
       TypedElementsFillAndReverseRejectOutOfRangeBounds) {
  Isolate* i_isolate = isolate();
  Handle<JSTypedArray> u8 =
      RunJS<JSTypedArray>("new Uint8Array([1, 2, 3, 4, 5, 6, 7, 8])");
  Handle<JSTypedArray> f64 =
      RunJS<JSTypedArray>("new Float64Array([1.5, 2.5, 3.5, 4.5])");
  DirectHandle<Object> val = i_isolate->factory()->NewHeapNumber(2.5);

  constexpr size_t kMaxFloat64Length =
      ArrayBuffer::kMaxByteLength / sizeof(double);
  constexpr size_t kOverflowEnd =
      (std::numeric_limits<size_t>::max() / sizeof(double)) + 1;

  // Verify 64-bit multiplication wrap-around (sizeof(double) * end == 0) is
  // rejected as well as the exact kMaxFloat64Length + 1 off-by-one boundary.
  ASSERT_DEATH_IF_SUPPORTED(
      USE(ElementsAccessor::ForKind(FLOAT64_ELEMENTS)
              ->Fill(i_isolate, f64, val, 0, kOverflowEnd)),
      ExpectedSbxCheckMessage(
          "Check failed: end <= ArrayBuffer::kMaxByteLength / "
          "sizeof\\(ElementType\\)"));

  ASSERT_DEATH_IF_SUPPORTED(
      {
        u8->set_byte_length(ArrayBuffer::kMaxByteLength);
        USE(ElementsAccessor::ForKind(FLOAT64_ELEMENTS)
                ->Fill(i_isolate, u8, val, kMaxFloat64Length,
                       kMaxFloat64Length + 1));
      },
      ExpectedSbxCheckMessage(
          "Check failed: end <= ArrayBuffer::kMaxByteLength / "
          "sizeof\\(ElementType\\)"));

  ASSERT_DEATH_IF_SUPPORTED(
      {
        u8->set_byte_length(kMaxFloat64Length + 1);
        ElementsAccessor::ForKind(FLOAT64_ELEMENTS)->Reverse(*u8);
      },
      ExpectedSbxCheckMessage(
          "Check failed: len <= ArrayBuffer::kMaxByteLength / "
          "sizeof\\(ElementType\\)"));
}

}  // namespace internal
}  // namespace v8

#endif  // V8_ENABLE_SANDBOX
