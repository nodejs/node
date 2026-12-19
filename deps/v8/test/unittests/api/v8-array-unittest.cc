// Copyright 2023 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <type_traits>
#include <vector>

#include "include/v8-container.h"
#include "include/v8-primitive.h"
#include "include/v8-value.h"
#include "src/api/api-inl.h"
#include "src/base/macros.h"
#include "src/execution/protectors-inl.h"
#include "src/heap/heap-inl.h"
#include "src/objects/js-array-inl.h"
#include "test/unittests/heap/heap-utils.h"
#include "test/unittests/interpreter/interpreter-tester.h"
#include "test/unittests/test-utils.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace v8 {
namespace {

using ArrayTest = TestWithContext;
using CbResult = v8::Array::CallbackResult;

TEST_F(ArrayTest, IterateEmpty) {
  HandleScope scope(isolate());
  Local<Array> array = Array::New(isolate());
  Array::IterationCallback unreachable_callback =
      [](uint32_t index, Local<Value> element, void* data) -> CbResult {
    UNREACHABLE();
  };
  CHECK(array->Iterate(context(), unreachable_callback, nullptr).IsJust());
}

TEST_F(ArrayTest, IterateOneElement) {
  HandleScope scope(isolate());
  Local<Array> smi_array = Array::New(isolate());
  Local<Array> double_array = Array::New(isolate());
  Local<Array> object_array = Array::New(isolate());
  Local<Array> dictionary_array = Array::New(isolate());
  struct Data {
    int sentinel;
    Local<Context> context;
    Isolate* isolate;
    int invocation_count = 0;
  };
  Data data{42, context(), isolate()};
  const Local<Value> kSmi = Number::New(isolate(), 333);
  const uint32_t kIndex = 3;

  CHECK(smi_array->Set(context(), kIndex, kSmi).FromJust());
  Array::IterationCallback smi_callback =
      [](uint32_t index, Local<Value> element, void* data) -> CbResult {
    Data* d = reinterpret_cast<Data*>(data);
    CHECK_EQ(42, d->sentinel);
    ++d->invocation_count;
    if (index != kIndex) {
      CHECK(element->IsUndefined());
      return CbResult::kContinue;
    }
    CHECK_EQ(333, element->NumberValue(d->context).FromJust());
    return CbResult::kContinue;
  };
  CHECK(smi_array->Iterate(context(), smi_callback, &data).IsJust());
  CHECK_EQ(kIndex + 1, data.invocation_count);

  const Local<Value> kDouble = Number::New(isolate(), 1.5);
  CHECK(double_array->Set(context(), kIndex, kDouble).FromJust());
  Array::IterationCallback double_callback =
      [](uint32_t index, Local<Value> element, void* data) -> CbResult {
    Data* d = reinterpret_cast<Data*>(data);
    CHECK_EQ(42, d->sentinel);
    if (index != kIndex) {
      CHECK(element->IsUndefined());
      return CbResult::kContinue;
    }
    CHECK_EQ(1.5, element->NumberValue(d->context).FromJust());
    return CbResult::kContinue;
  };
  CHECK(double_array->Iterate(context(), double_callback, &data).IsJust());

  // An "object" in the ElementsKind sense.
  const Local<Value> kObject = String::NewFromUtf8Literal(isolate(), "foo");
  CHECK(object_array->Set(context(), kIndex, kObject).FromJust());
  Array::IterationCallback object_callback =
      [](uint32_t index, Local<Value> element, void* data) -> CbResult {
    Data* d = reinterpret_cast<Data*>(data);
    CHECK_EQ(42, d->sentinel);
    if (index != kIndex) {
      CHECK(element->IsUndefined());
      return CbResult::kContinue;
    }
    CHECK_EQ(kIndex, index);
    Local<String> str = element->ToString(d->context).ToLocalChecked();
    CHECK_EQ(0, strcmp("foo", *String::Utf8Value(d->isolate, str)));
    return CbResult::kContinue;
  };
  CHECK(object_array->Iterate(context(), object_callback, &data).IsJust());

  Local<String> zero = String::NewFromUtf8Literal(isolate(), "0");
  CHECK(dictionary_array->DefineOwnProperty(context(), zero, kSmi, v8::ReadOnly)
            .FromJust());
  Array::IterationCallback dictionary_callback =
      [](uint32_t index, Local<Value> element, void* data) -> CbResult {
    Data* d = reinterpret_cast<Data*>(data);
    CHECK_EQ(42, d->sentinel);
    CHECK_EQ(0, index);
    CHECK_EQ(333, element->NumberValue(d->context).FromJust());
    return CbResult::kContinue;
  };
  CHECK(dictionary_array->Iterate(context(), dictionary_callback, &data)
            .IsJust());
}

static void GetElement(Local<Name> name,
                       const v8::PropertyCallbackInfo<v8::Value>& info) {
  CHECK(i::ValidateCallbackInfo(info));
  Isolate* isolate = info.GetIsolate();
  Local<String> zero_str = String::NewFromUtf8Literal(isolate, "0");
  Local<Value> zero_num = Number::New(isolate, 123);
  CHECK(name->Equals(isolate->GetCurrentContext(), zero_str).FromJust());
  info.GetReturnValue().Set(zero_num);
}

TEST_F(ArrayTest, IterateAccessorElements) {
  HandleScope scope(isolate());
  // {SetAccessor} doesn't automatically set the length.
  Local<Array> array = Array::New(isolate(), 1);
  struct Data {
    int sentinel;
    Local<Context> context;
    Isolate* isolate;
  };
  Data data{42, context(), isolate()};
  Local<String> zero = String::NewFromUtf8Literal(isolate(), "0");
  CHECK(array->SetNativeDataProperty(context(), zero, GetElement).FromJust());
  Array::IterationCallback callback = [](uint32_t index, Local<Value> element,
                                         void* data) -> CbResult {
    Data* d = reinterpret_cast<Data*>(data);
    CHECK_EQ(0, index);
    CHECK_EQ(123, element->NumberValue(d->context).FromJust());
    d->sentinel = 234;
    return CbResult::kContinue;
  };
  CHECK(array->Iterate(context(), callback, &data).IsJust());
  CHECK_EQ(234, data.sentinel);  // Callback has been called at least once.
}

TEST_F(ArrayTest, IterateEarlyTermination) {
  HandleScope scope(isolate());
  Local<Array> array = Array::New(isolate());
  const Local<Value> kValue = Number::New(isolate(), 333);
  CHECK(array->Set(context(), 0, kValue).FromJust());
  CHECK(array->Set(context(), 1, kValue).FromJust());
  CHECK(array->Set(context(), 2, kValue).FromJust());

  Array::IterationCallback exception_callback =
      [](uint32_t index, Local<Value> element, void* data) -> CbResult {
    CHECK_EQ(0, index);
    return CbResult::kException;
  };
  CHECK(array->Iterate(context(), exception_callback, nullptr).IsNothing());

  Array::IterationCallback break_callback =
      [](uint32_t index, Local<Value> element, void* data) -> CbResult {
    CHECK_EQ(0, index);
    return CbResult::kBreak;
  };
  CHECK(array->Iterate(context(), break_callback, nullptr).IsJust());
}

TEST_F(ArrayTest, IterateWithUndefined) {
  Local<Array> array = internal::interpreter::CompileRun(
                           "(function() { return [0.2,undefined,8.1]; })()")
                           .As<Array>();
  CHECK(array->IsArray());

  struct Data {
    Local<Context> context;
  };
  Data data{context()};
  Array::IterationCallback callback = [](uint32_t index, Local<Value> element,
                                         void* data) -> CbResult {
    Data* d = reinterpret_cast<Data*>(data);
    switch (index) {
      case 0:
        CHECK_EQ(element->NumberValue(d->context).FromJust(), 0.2);
        break;
      case 1:
        CHECK(element->IsUndefined());
        break;
      case 2:
        CHECK_EQ(element->NumberValue(d->context).FromJust(), 8.1);
        break;
      default:
        UNREACHABLE();
    }
    return CbResult::kContinue;
  };
  CHECK(array->Iterate(context(), callback, &data).IsJust());
}

TEST_F(ArrayTest,
       IteratorAttributeChangeShouldNotInvalidateArrayIteratorProtectCell) {
  HandleScope handle_scope(isolate());
  const char source[] = R"(
    ("use strict");
    let threw = false;
    try {
      Object.defineProperty(Array.prototype, Symbol.iterator, {
        writable: false,
        configurable: false,
        enumerable: true,
      });
    } catch (e) {
      threw = e instanceof TypeError;
    }
    threw;
  )";

  Local<Value> result = internal::interpreter::CompileRun(source);
  CHECK(result->IsBoolean() && !result.As<Boolean>()->Value());

  CHECK(internal::Protectors::IsArrayIteratorLookupChainIntact(
      internal::Isolate::Current()));
}

TEST_F(ArrayTest, IteratorValueChangeShouldInvalidateArrayIteratorProtectCell) {
  HandleScope handle_scope(isolate());
  const char source[] = R"(
    ("use strict");
    let threw = false;
    try {
      Object.defineProperty(Array.prototype, Symbol.iterator, {
        value: 42,
      });
    } catch (e) {
      threw = e instanceof TypeError;
    }
    threw;
  )";

  Local<Value> result = internal::interpreter::CompileRun(source);
  CHECK(result->IsBoolean() && !result.As<Boolean>()->Value());

  CHECK(!internal::Protectors::IsArrayIteratorLookupChainIntact(
      internal::Isolate::Current()));
}

TEST_F(ArrayTest, IterateWithGC) {
  i::v8_flags.expose_gc.Set(true);
  HandleScope scope(isolate());

  struct ArrayTestCase {
    const char* js_source;
    internal::ElementsKind expected_kind;
    std::vector<std::string> expected_values;
  };

  const ArrayTestCase test_cases[] = {
      // PACKED_SMI_ELEMENTS
      {"[10, 20, 30]", internal::PACKED_SMI_ELEMENTS, {"10", "20", "30"}},
      // HOLEY_SMI_ELEMENTS
      {"(() => { const a = [10, 20, 30]; delete a[1]; return a; })()",
       internal::HOLEY_SMI_ELEMENTS,
       {"10", "undefined", "30"}},
      // PACKED_ELEMENTS
      {"['foo', 'bar', 'baz']",
       internal::PACKED_ELEMENTS,
       {"foo", "bar", "baz"}},
      // HOLEY_ELEMENTS
      {"(() => { const a = ['foo', 'bar', 'baz']; delete a[1]; return a; })()",
       internal::HOLEY_ELEMENTS,
       {"foo", "undefined", "baz"}},
      // PACKED_DOUBLE_ELEMENTS
      {"[1.5, 2.5, 3.5]",
       internal::PACKED_DOUBLE_ELEMENTS,
       {"1.5", "2.5", "3.5"}},
      // HOLEY_DOUBLE_ELEMENTS
      {"(() => { const a = [1.5, 2.5, 3.5]; delete a[1]; return a; })()",
       internal::HOLEY_DOUBLE_ELEMENTS,
       {"1.5", "undefined", "3.5"}},
      // PACKED_NONEXTENSIBLE_ELEMENTS (Object and Smi)
      {"Object.preventExtensions(['a', 'b', 'c'])",
       internal::PACKED_NONEXTENSIBLE_ELEMENTS,
       {"a", "b", "c"}},
      {"Object.preventExtensions([10, 20, 30])",
       internal::PACKED_NONEXTENSIBLE_ELEMENTS,
       {"10", "20", "30"}},
      // HOLEY_NONEXTENSIBLE_ELEMENTS (Object and Smi)
      {"(() => { const a = ['a', 'b', 'c']; delete a[1]; return "
       "Object.preventExtensions(a); })()",
       internal::HOLEY_NONEXTENSIBLE_ELEMENTS,
       {"a", "undefined", "c"}},
      {"(() => { const a = [10, 20, 30]; delete a[1]; return "
       "Object.preventExtensions(a); })()",
       internal::HOLEY_NONEXTENSIBLE_ELEMENTS,
       {"10", "undefined", "30"}},
      // PACKED_SEALED_ELEMENTS (Object and Smi)
      {"Object.seal(['a', 'b', 'c'])",
       internal::PACKED_SEALED_ELEMENTS,
       {"a", "b", "c"}},
      {"Object.seal([10, 20, 30])",
       internal::PACKED_SEALED_ELEMENTS,
       {"10", "20", "30"}},
      // HOLEY_SEALED_ELEMENTS (Object and Smi)
      {"(() => { const a = ['a', 'b', 'c']; delete a[1]; return "
       "Object.seal(a); })()",
       internal::HOLEY_SEALED_ELEMENTS,
       {"a", "undefined", "c"}},
      {"(() => { const a = [10, 20, 30]; delete a[1]; return "
       "Object.seal(a); })()",
       internal::HOLEY_SEALED_ELEMENTS,
       {"10", "undefined", "30"}},
      // PACKED_FROZEN_ELEMENTS (Object and Smi)
      {"Object.freeze(['a', 'b', 'c'])",
       internal::PACKED_FROZEN_ELEMENTS,
       {"a", "b", "c"}},
      {"Object.freeze([10, 20, 30])",
       internal::PACKED_FROZEN_ELEMENTS,
       {"10", "20", "30"}},
      // HOLEY_FROZEN_ELEMENTS (Object and Smi)
      {"(() => { const a = ['a', 'b', 'c']; delete a[1]; return "
       "Object.freeze(a); })()",
       internal::HOLEY_FROZEN_ELEMENTS,
       {"a", "undefined", "c"}},
      {"(() => { const a = [10, 20, 30]; delete a[1]; return "
       "Object.freeze(a); })()",
       internal::HOLEY_FROZEN_ELEMENTS,
       {"10", "undefined", "30"}},
      // DICTIONARY_ELEMENTS (Sparse array)
      {"(() => { const a = []; a[0] = 'a'; a[10000] = 'b'; return a; })()",
       internal::DICTIONARY_ELEMENTS,
       {"a", "b"}},
      // DICTIONARY_ELEMENTS (Dense array with reconfigured property)
      {"(() => { const a = [10, 20, 30]; Object.defineProperty(a, '0', "
       "{value: 10, configurable: false, writable: false}); return a; })()",
       internal::DICTIONARY_ELEMENTS,
       {"10", "20", "30"}},
      // Empty array (PACKED_SMI_ELEMENTS, length 0)
      {"[]", internal::PACKED_SMI_ELEMENTS, {}},
  };

  struct IterationData {
    Isolate* isolate;
    Local<Context> context;
    std::vector<std::pair<uint32_t, std::string>> visited;
  };

  for (const auto& tc : test_cases) {
    Local<Array> array = RunJS(tc.js_source).As<Array>();
    CHECK(array->IsArray());
    auto i_array = Utils::OpenDirectHandle(*array);
    CHECK_EQ(i_array->GetElementsKind(), tc.expected_kind);

    IterationData data{isolate(), context(), {}};
    Array::IterationCallback callback = [](uint32_t index, Local<Value> element,
                                           void* data_ptr) -> CbResult {
      IterationData* d = static_cast<IterationData*>(data_ptr);
      // Perform GC within the iteration callback.
      d->isolate->RequestGarbageCollectionForTesting(
          v8::Isolate::kFullGarbageCollection);

      // Also allocate some new objects in the heap.
      Local<String> allocated_str =
          String::NewFromUtf8Literal(d->isolate, "test_alloc");
      CHECK(!allocated_str.IsEmpty());

      std::string val_str;
      if (element->IsUndefined()) {
        val_str = "undefined";
      } else if (element->IsNumber()) {
        double val = element.As<Number>()->Value();
        if (val == static_cast<int64_t>(val)) {
          val_str = std::to_string(static_cast<int64_t>(val));
        } else {
          val_str = std::to_string(val);
          // Strip trailing zeroes for clean comparison with "1.5", "2.5", "3.5"
          val_str.erase(val_str.find_last_not_of('0') + 1, std::string::npos);
          if (val_str.back() == '.') val_str.pop_back();
        }
      } else if (element->IsString()) {
        String::Utf8Value utf8(d->isolate, element.As<String>());
        val_str = *utf8;
      } else {
        val_str = "unknown";
      }
      d->visited.emplace_back(index, val_str);
      return CbResult::kContinue;
    };

    CHECK(array->Iterate(context(), callback, &data).IsJust());

    if (tc.expected_kind == internal::DICTIONARY_ELEMENTS &&
        tc.expected_values.size() == 2 && tc.expected_values[0] == "a" &&
        tc.expected_values[1] == "b") {
      CHECK_EQ(data.visited.size(), 2);
      CHECK_EQ(data.visited[0].first, 0);
      CHECK_EQ(data.visited[0].second, "a");
      CHECK_EQ(data.visited[1].first, 10000);
      CHECK_EQ(data.visited[1].second, "b");
    } else {
      CHECK_EQ(data.visited.size(), tc.expected_values.size());
      for (size_t i = 0; i < tc.expected_values.size(); ++i) {
        CHECK_EQ(data.visited[i].first, static_cast<uint32_t>(i));
        CHECK_EQ(data.visited[i].second, tc.expected_values[i]);
      }
    }
  }
}

std::string FormatJsNumber(int32_t value) { return std::to_string(value); }

std::string FormatJsNumber(double value) {
  if (std::isnan(value)) return "NaN";
  if (std::isinf(value)) return value > 0 ? "Infinity" : "-Infinity";
  if (value == 0.0 && std::signbit(value)) return "-0.0";
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%.17g", value);
  return buf;
}

template <typename T>
std::string BuildJsArrayLiteral(std::span<const T> values) {
  std::string js = "[";
  for (size_t i = 0; i < values.size(); ++i) {
    if (i > 0) js += ", ";
    js += FormatJsNumber(values[i]);
  }
  js += "]";
  return js;
}

template <typename T>
std::string BuildHoleyJsArray(std::span<const std::optional<T>> values) {
  std::string js =
      "(() => { const a = new Array(" + std::to_string(values.size()) + "); ";
  for (size_t i = 0; i < values.size(); ++i) {
    if (values[i].has_value()) {
      js +=
          "a[" + std::to_string(i) + "] = " + FormatJsNumber(*values[i]) + "; ";
    }
  }
  js += "return a; })()";
  return js;
}

template <typename DstT>
void ExpectFloatOrEqual(DstT actual, DstT expected) {
  if constexpr (std::is_floating_point_v<DstT>) {
    if (std::isnan(expected)) {
      EXPECT_TRUE(std::isnan(actual));
    } else if (std::isinf(expected)) {
      EXPECT_TRUE(std::isinf(actual));
      EXPECT_EQ(std::signbit(actual), std::signbit(expected));
    } else {
      EXPECT_EQ(actual, expected);
      EXPECT_EQ(std::signbit(actual), std::signbit(expected));
    }
  } else {
    EXPECT_EQ(actual, expected);
  }
}

struct DoubleCase {
  double input;
  int32_t as_int32;
  float as_float;
};

template <typename DstT>
void ExpectHoleElement(DstT actual) {
  if constexpr (std::is_floating_point_v<DstT>) {
    EXPECT_TRUE(std::isnan(actual));
    if constexpr (std::is_same_v<DstT, double>) {
      EXPECT_EQ(
          base::bit_cast<uint64_t>(actual),
          base::bit_cast<uint64_t>(std::numeric_limits<double>::quiet_NaN()));
      EXPECT_NE(base::bit_cast<uint64_t>(actual), internal::kHoleNanInt64);
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
      EXPECT_NE(base::bit_cast<uint64_t>(actual), internal::kUndefinedNanInt64);
#endif  // V8_ENABLE_UNDEFINED_DOUBLE
    } else {
      static_assert(std::is_same_v<DstT, float>);
      EXPECT_EQ(
          base::bit_cast<uint32_t>(actual),
          base::bit_cast<uint32_t>(std::numeric_limits<float>::quiet_NaN()));
    }
  } else {
    EXPECT_EQ(actual, DstT{0});
  }
}

template <typename DstT, typename SrcT>
void ExpectCopiedElements(Local<Array> array, std::span<const SrcT> input) {
  constexpr DstT kSentinel = DstT{7};
  std::vector<DstT> buf(input.size() + 1, kSentinel);
  EXPECT_TRUE(array->TryCopyElements(std::span<DstT>(buf).first(input.size())));
  for (size_t i = 0; i < input.size(); ++i) {
    DstT expected;
    if constexpr (std::is_same_v<DstT, uint32_t> &&
                  std::is_floating_point_v<SrcT>) {
      expected = static_cast<uint32_t>(static_cast<int32_t>(input[i]));
    } else {
      expected = static_cast<DstT>(input[i]);
    }
    ExpectFloatOrEqual(buf[i], expected);
  }
  ExpectFloatOrEqual(buf.back(), kSentinel);
}

template <typename DstT, typename SrcT>
void ExpectCopiedHoleyElements(Local<Array> array,
                               std::span<const std::optional<SrcT>> input) {
  constexpr DstT kSentinel = DstT{7};
  std::vector<DstT> buf(input.size() + 1, kSentinel);
  EXPECT_TRUE(array->TryCopyElements(std::span<DstT>(buf).first(input.size())));
  for (size_t i = 0; i < input.size(); ++i) {
    if (!input[i].has_value()) {
      ExpectHoleElement(buf[i]);
      continue;
    }
    DstT expected;
    if constexpr (std::is_same_v<DstT, uint32_t> &&
                  std::is_floating_point_v<SrcT>) {
      expected = static_cast<uint32_t>(static_cast<int32_t>(*input[i]));
    } else {
      expected = static_cast<DstT>(*input[i]);
    }
    ExpectFloatOrEqual(buf[i], expected);
  }
  ExpectFloatOrEqual(buf.back(), kSentinel);
}

void ExpectCopiedHoleyDoubleCases(
    Local<Array> array, std::span<const std::optional<DoubleCase>> cases) {
  std::vector<int32_t> int32_buf(cases.size() + 1, 7);
  std::vector<uint32_t> uint32_buf(cases.size() + 1, 7u);
  std::vector<float> float_buf(cases.size() + 1, 7.0f);
  std::vector<double> double_buf(cases.size() + 1, 7.0);

  EXPECT_TRUE(array->TryCopyElements(
      std::span<int32_t>(int32_buf).first(cases.size())));
  EXPECT_TRUE(array->TryCopyElements(
      std::span<uint32_t>(uint32_buf).first(cases.size())));
  EXPECT_TRUE(
      array->TryCopyElements(std::span<float>(float_buf).first(cases.size())));
  EXPECT_TRUE(array->TryCopyElements(
      std::span<double>(double_buf).first(cases.size())));

  for (size_t i = 0; i < cases.size(); ++i) {
    if (!cases[i].has_value()) {
      ExpectHoleElement(int32_buf[i]);
      ExpectHoleElement(uint32_buf[i]);
      ExpectHoleElement(float_buf[i]);
      ExpectHoleElement(double_buf[i]);
      continue;
    }
    EXPECT_EQ(int32_buf[i], cases[i]->as_int32);
    EXPECT_EQ(uint32_buf[i], static_cast<uint32_t>(cases[i]->as_int32));
    ExpectFloatOrEqual(float_buf[i], cases[i]->as_float);
    ExpectFloatOrEqual(double_buf[i], cases[i]->input);
  }
  EXPECT_EQ(int32_buf.back(), 7);
  EXPECT_EQ(uint32_buf.back(), 7u);
  ExpectFloatOrEqual(float_buf.back(), 7.0f);
  ExpectFloatOrEqual(double_buf.back(), 7.0);
}

TEST_F(ArrayTest, TryCopyElementsPackedSmi) {
  HandleScope scope(isolate());
  constexpr std::array<int32_t, 7> kInput = {
      0, 1, -1, 42, -1000, internal::Smi::kMaxValue, internal::Smi::kMinValue};
  Local<Array> array =
      RunJS(BuildJsArrayLiteral<int32_t>(kInput).c_str()).As<Array>();
  ASSERT_TRUE(array->IsArray());
  CHECK_EQ(Utils::OpenDirectHandle(*array)->GetElementsKind(),
           internal::PACKED_SMI_ELEMENTS);

  ExpectCopiedElements<int32_t, int32_t>(array, kInput);
  ExpectCopiedElements<uint32_t, int32_t>(array, kInput);
  ExpectCopiedElements<float, int32_t>(array, kInput);
  ExpectCopiedElements<double, int32_t>(array, kInput);

  // Non-empty shrunk array with backing-store slack: ensure copying is bounded
  // by array->Length() rather than elements->length().
  {
    Local<Array> shrunk =
        RunJS(
            "(() => { const a = []; a.push(1, 2, 3, 4); a.pop(); return a; "
            "})()")
            .As<Array>();
    ASSERT_EQ(shrunk->Length(), 3u);
    CHECK_EQ(Utils::OpenDirectHandle(*shrunk)->GetElementsKind(),
             internal::PACKED_SMI_ELEMENTS);
    CHECK_LT(shrunk->Length(),
             Utils::OpenDirectHandle(*shrunk)->elements()->length().value());

    constexpr std::array<int32_t, 3> kExpected = {1, 2, 3};
    ExpectCopiedElements<int32_t, int32_t>(shrunk, kExpected);
    ExpectCopiedElements<uint32_t, int32_t>(shrunk, kExpected);
    ExpectCopiedElements<float, int32_t>(shrunk, kExpected);
    ExpectCopiedElements<double, int32_t>(shrunk, kExpected);
  }
}

TEST_F(ArrayTest, TryCopyElementsPackedDouble) {
  HandleScope scope(isolate());
  constexpr float kInfF = std::numeric_limits<float>::infinity();
  constexpr float kNaNF = std::numeric_limits<float>::quiet_NaN();
  constexpr double kInf = std::numeric_limits<double>::infinity();
  constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
  constexpr int32_t kInt32Max = std::numeric_limits<int32_t>::max();
  constexpr int32_t kInt32Min = std::numeric_limits<int32_t>::min();
  constexpr std::array<DoubleCase, 16> kCases = {{
      {0.0, 0, 0.0f},
      {-0.0, 0, -0.0f},
      {1.5, 1, 1.5f},
      {-2.75, -2, -2.75f},
      {static_cast<double>(kInt32Max), kInt32Max,
       static_cast<float>(static_cast<double>(kInt32Max))},
      {static_cast<double>(kInt32Min), kInt32Min,
       static_cast<float>(static_cast<double>(kInt32Min))},
      {2147483648.0, kInt32Min, 2147483648.0f},
      {-2147483649.0, kInt32Max, -2147483649.0f},
      {static_cast<double>(std::numeric_limits<uint32_t>::max()), -1,
       static_cast<float>(
           static_cast<double>(std::numeric_limits<uint32_t>::max()))},
      {4294967296.0, 0, 4294967296.0f},
      {4294967297.5, 1, 4294967297.5f},
      {kInf, 0, kInfF},
      {-kInf, 0, -kInfF},
      {kNaN, 0, kNaNF},
      {1e300, 0, kInfF},
      {-1e300, 0, -kInfF},
  }};

  std::array<double, kCases.size()> raw_inputs;
  for (size_t i = 0; i < kCases.size(); ++i) {
    raw_inputs[i] = kCases[i].input;
  }
  Local<Array> array =
      RunJS(BuildJsArrayLiteral<double>(raw_inputs).c_str()).As<Array>();
  ASSERT_TRUE(array->IsArray());
  CHECK_EQ(Utils::OpenDirectHandle(*array)->GetElementsKind(),
           internal::PACKED_DOUBLE_ELEMENTS);

  std::array<int32_t, kCases.size()> int32_buf;
  std::array<uint32_t, kCases.size()> uint32_buf;
  std::array<float, kCases.size()> float_buf;
  std::array<double, kCases.size()> double_buf;
  int32_buf.fill(7);
  uint32_buf.fill(7u);
  float_buf.fill(7.0f);
  double_buf.fill(7.0);

  EXPECT_TRUE(array->TryCopyElements(int32_buf));
  EXPECT_TRUE(array->TryCopyElements(uint32_buf));
  EXPECT_TRUE(array->TryCopyElements(float_buf));
  EXPECT_TRUE(array->TryCopyElements(double_buf));

  for (size_t i = 0; i < kCases.size(); ++i) {
    EXPECT_EQ(int32_buf[i], kCases[i].as_int32);
    EXPECT_EQ(uint32_buf[i], static_cast<uint32_t>(kCases[i].as_int32));
    ExpectFloatOrEqual(float_buf[i], kCases[i].as_float);
    ExpectFloatOrEqual(double_buf[i], kCases[i].input);
  }

  // Non-empty shrunk array with backing-store slack: ensure MemCopy byte count
  // and the debug hole-NaN check stop at array->Length() before the popped
  // slot.
  {
    Local<Array> shrunk =
        RunJS(
            "(() => { const a = []; a.push(1.5, 2.5, 3.5, 4.5); a.pop(); "
            "return a; })()")
            .As<Array>();
    ASSERT_EQ(shrunk->Length(), 3u);
    CHECK_EQ(Utils::OpenDirectHandle(*shrunk)->GetElementsKind(),
             internal::PACKED_DOUBLE_ELEMENTS);
    CHECK_LT(shrunk->Length(),
             Utils::OpenDirectHandle(*shrunk)->elements()->length().value());

    constexpr std::array<double, 3> kExpected = {1.5, 2.5, 3.5};
    ExpectCopiedElements<int32_t, double>(shrunk, kExpected);
    ExpectCopiedElements<uint32_t, double>(shrunk, kExpected);
    ExpectCopiedElements<float, double>(shrunk, kExpected);
    ExpectCopiedElements<double, double>(shrunk, kExpected);
  }
}

TEST_F(ArrayTest, TryCopyElementsHoleySmi) {
  HandleScope scope(isolate());

  // Filled new Array(n) (HOLEY_SMI_ELEMENTS without actual holes).
  {
    constexpr std::array<std::optional<int32_t>, 4> kInput = {10, -20, 30, 40};
    Local<Array> array =
        RunJS(BuildHoleyJsArray<int32_t>(kInput).c_str()).As<Array>();
    CHECK_EQ(Utils::OpenDirectHandle(*array)->GetElementsKind(),
             internal::HOLEY_SMI_ELEMENTS);

    ExpectCopiedHoleyElements<int32_t, int32_t>(array, kInput);
    ExpectCopiedHoleyElements<uint32_t, int32_t>(array, kInput);
    ExpectCopiedHoleyElements<float, int32_t>(array, kInput);
    ExpectCopiedHoleyElements<double, int32_t>(array, kInput);
  }

  // Array with actual holes (middle and trailing).
  {
    constexpr std::array<std::optional<int32_t>, 4> kInput = {10, std::nullopt,
                                                              -3, std::nullopt};
    Local<Array> array =
        RunJS(BuildHoleyJsArray<int32_t>(kInput).c_str()).As<Array>();
    CHECK_EQ(Utils::OpenDirectHandle(*array)->GetElementsKind(),
             internal::HOLEY_SMI_ELEMENTS);

    ExpectCopiedHoleyElements<int32_t, int32_t>(array, kInput);
    ExpectCopiedHoleyElements<uint32_t, int32_t>(array, kInput);
    ExpectCopiedHoleyElements<float, int32_t>(array, kInput);
    ExpectCopiedHoleyElements<double, int32_t>(array, kInput);
  }

  // Uninitialized new Array(3) (all holes).
  {
    constexpr std::array<std::optional<int32_t>, 3> kInput = {
        std::nullopt, std::nullopt, std::nullopt};
    Local<Array> array =
        RunJS(BuildHoleyJsArray<int32_t>(kInput).c_str()).As<Array>();
    CHECK_EQ(Utils::OpenDirectHandle(*array)->GetElementsKind(),
             internal::HOLEY_SMI_ELEMENTS);

    ExpectCopiedHoleyElements<int32_t, int32_t>(array, kInput);
    ExpectCopiedHoleyElements<uint32_t, int32_t>(array, kInput);
    ExpectCopiedHoleyElements<float, int32_t>(array, kInput);
    ExpectCopiedHoleyElements<double, int32_t>(array, kInput);
  }
}

TEST_F(ArrayTest, TryCopyElementsHoleyDouble) {
  HandleScope scope(isolate());

  // Filled new Array(n) with doubles (HOLEY_DOUBLE_ELEMENTS, no actual holes).
  {
    constexpr std::array<std::optional<double>, 3> kInput = {1.5, -2.5, 3.25};
    Local<Array> array =
        RunJS(BuildHoleyJsArray<double>(kInput).c_str()).As<Array>();
    CHECK_EQ(Utils::OpenDirectHandle(*array)->GetElementsKind(),
             internal::HOLEY_DOUBLE_ELEMENTS);

    ExpectCopiedHoleyElements<int32_t, double>(array, kInput);
    ExpectCopiedHoleyElements<uint32_t, double>(array, kInput);
    ExpectCopiedHoleyElements<float, double>(array, kInput);
    ExpectCopiedHoleyElements<double, double>(array, kInput);
  }

  // Actual holes (middle and trailing) -- verify canonical NaN, never the
  // internal hole NaN bit pattern.
  {
    constexpr std::array<std::optional<double>, 4> kInput = {
        1.5, std::nullopt, -3.5, std::nullopt};
    Local<Array> array =
        RunJS(BuildHoleyJsArray<double>(kInput).c_str()).As<Array>();
    CHECK_EQ(Utils::OpenDirectHandle(*array)->GetElementsKind(),
             internal::HOLEY_DOUBLE_ELEMENTS);

    ExpectCopiedHoleyElements<int32_t, double>(array, kInput);
    ExpectCopiedHoleyElements<uint32_t, double>(array, kInput);
    ExpectCopiedHoleyElements<float, double>(array, kInput);
    ExpectCopiedHoleyElements<double, double>(array, kInput);
  }

  // Boundary values alongside holes: exercises raw Float64 inspection and
  // ConvertDoubleElement<double> on HOLEY_DOUBLE_ELEMENTS.
  {
    constexpr float kInfF = std::numeric_limits<float>::infinity();
    constexpr float kNaNF = std::numeric_limits<float>::quiet_NaN();
    constexpr double kInf = std::numeric_limits<double>::infinity();
    constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();
    constexpr int32_t kInt32Max = std::numeric_limits<int32_t>::max();
    constexpr int32_t kInt32Min = std::numeric_limits<int32_t>::min();
    constexpr std::array<std::optional<DoubleCase>, 8> kCases = {{
        DoubleCase{-0.0, 0, -0.0f},
        std::nullopt,
        DoubleCase{kNaN, 0, kNaNF},
        DoubleCase{kInf, 0, kInfF},
        DoubleCase{-kInf, 0, -kInfF},
        DoubleCase{2147483648.0, kInt32Min, 2147483648.0f},
        DoubleCase{-2147483649.0, kInt32Max, -2147483649.0f},
        std::nullopt,
    }};
    std::array<std::optional<double>, kCases.size()> raw_inputs;
    for (size_t i = 0; i < kCases.size(); ++i) {
      if (kCases[i].has_value()) raw_inputs[i] = kCases[i]->input;
    }
    Local<Array> array =
        RunJS(BuildHoleyJsArray<double>(raw_inputs).c_str()).As<Array>();
    CHECK_EQ(Utils::OpenDirectHandle(*array)->GetElementsKind(),
             internal::HOLEY_DOUBLE_ELEMENTS);

    ExpectCopiedHoleyDoubleCases(array, kCases);
  }

  // Explicit undefined inside a double array (HOLEY_DOUBLE_ELEMENTS when
  // V8_ENABLE_UNDEFINED_DOUBLE is enabled, or PACKED_ELEMENTS fallback when
  // disabled).
  {
    Local<Array> array = RunJS("[1.5, undefined, 3.5]").As<Array>();
    internal::ElementsKind kind =
        Utils::OpenDirectHandle(*array)->GetElementsKind();
#ifdef V8_ENABLE_UNDEFINED_DOUBLE
    CHECK_EQ(kind, internal::HOLEY_DOUBLE_ELEMENTS);
    constexpr std::array<std::optional<double>, 3> kExpected = {
        1.5, std::nullopt, 3.5};
    ExpectCopiedHoleyElements<int32_t, double>(array, kExpected);
    ExpectCopiedHoleyElements<uint32_t, double>(array, kExpected);
    ExpectCopiedHoleyElements<float, double>(array, kExpected);
    ExpectCopiedHoleyElements<double, double>(array, kExpected);
#else
    CHECK_EQ(kind, internal::PACKED_ELEMENTS);
    std::array<int32_t, 3> int32_buf{};
    std::array<double, 3> double_buf{};
    EXPECT_FALSE(array->TryCopyElements(int32_buf));
    EXPECT_FALSE(array->TryCopyElements(double_buf));
#endif  // V8_ENABLE_UNDEFINED_DOUBLE
  }
}

TEST_F(ArrayTest, TryCopyElementsEmpty) {
  HandleScope scope(isolate());
  const char* sources[] = {
      "[]",
      "(() => { const a = [1.5]; a.length = 0; return a; })()",
      "(() => { const a = [1.5, , 2.5]; a.length = 0; return a; })()",
      "(() => { const a = ['a', 'b']; a.length = 0; return a; })()",
      "(() => { const a = ['a', , 'b']; a.length = 0; return a; })()",
  };
  for (const char* src : sources) {
    Local<Array> array = RunJS(src).As<Array>();
    ASSERT_EQ(array->Length(), 0u);

    EXPECT_TRUE(array->TryCopyElements(std::span<int32_t>{}));
    EXPECT_TRUE(array->TryCopyElements(std::span<uint32_t>{}));
    EXPECT_TRUE(array->TryCopyElements(std::span<float>{}));
    EXPECT_TRUE(array->TryCopyElements(std::span<double>{}));
  }
}

TEST_F(ArrayTest, TryCopyElementsUnsupportedAndFailureCases) {
  HandleScope scope(isolate());

  // Unsupported elements kinds and custom prototypes.
  const char* unsupported_sources[] = {
      "['a', 'b']",
      "[1, '2']",
      "[1, null]",
      "[1, {}]",
      "(() => { const a = ['a', 'b']; delete a[0]; return a; })()",
      "(() => { const a = []; a[0] = 1; a[100000] = 2; return a; })()",
      "Object.freeze([1, 2, 3])",
      "Object.seal([1, 2, 3])",
      "Object.preventExtensions([1, 2, 3])",
      "Object.setPrototypeOf([1, 2], {})",
      "Object.setPrototypeOf([], { [Symbol.iterator]() {} })",
  };
  for (const char* src : unsupported_sources) {
    Local<Array> array = RunJS(src).As<Array>();
    std::vector<int32_t> i32(array->Length());
    std::vector<uint32_t> u32(array->Length());
    std::vector<float> f32(array->Length());
    std::vector<double> f64(array->Length());
    EXPECT_FALSE(array->TryCopyElements(i32)) << src;
    EXPECT_FALSE(array->TryCopyElements(u32)) << src;
    EXPECT_FALSE(array->TryCopyElements(f32)) << src;
    EXPECT_FALSE(array->TryCopyElements(f64)) << src;
  }
}

TEST_F(ArrayTest, TryCopyElementsNoElementsProtectorInvalidated) {
  HandleScope scope(isolate());

  constexpr std::array<int32_t, 3> kPackedSmi = {1, 2, 3};
  constexpr std::array<double, 3> kPackedDouble = {1.5, 2.5, 3.5};
  Local<Array> packed_smi =
      RunJS(BuildJsArrayLiteral<int32_t>(kPackedSmi).c_str()).As<Array>();
  Local<Array> packed_double =
      RunJS(BuildJsArrayLiteral<double>(kPackedDouble).c_str()).As<Array>();
  Local<Array> holey_smi = RunJS("[1, , 3]").As<Array>();
  Local<Array> holey_double = RunJS("[1.5, , 3.5]").As<Array>();

  RunJS("Array.prototype[1] = 99;");
  CHECK(!internal::Protectors::IsNoElementsIntact(i_isolate()));

  std::array<int32_t, 3> i32{};
  std::array<double, 3> f64{};

  // Holey arrays must bail out because holes would now observe Array.prototype.
  EXPECT_FALSE(holey_smi->TryCopyElements(i32));
  EXPECT_FALSE(holey_smi->TryCopyElements(f64));
  EXPECT_FALSE(holey_double->TryCopyElements(i32));
  EXPECT_FALSE(holey_double->TryCopyElements(f64));

  // Packed arrays have no holes and remain unaffected.
  ExpectCopiedElements<int32_t, int32_t>(packed_smi, kPackedSmi);
  ExpectCopiedElements<double, double>(packed_double, kPackedDouble);
}

TEST_F(ArrayTest, TryCopyElementsCustomIterator) {
  HandleScope scope(isolate());

  Local<Array> empty = RunJS("[]").As<Array>();
  Local<Array> packed = RunJS("[1, 2, 3]").As<Array>();
  Local<Array> holey = RunJS("[1.5, , 3.5]").As<Array>();

  RunJS("Array.prototype[Symbol.iterator] = function*() { yield 42; };");
  CHECK(!internal::Protectors::IsArrayIteratorLookupChainIntact(i_isolate()));

  std::array<int32_t, 3> i32{};
  std::array<double, 3> f64{};
  EXPECT_FALSE(empty->TryCopyElements(std::span<int32_t>{}));
  EXPECT_FALSE(empty->TryCopyElements(std::span<double>{}));
  EXPECT_FALSE(packed->TryCopyElements(i32));
  EXPECT_FALSE(packed->TryCopyElements(f64));
  EXPECT_FALSE(holey->TryCopyElements(i32));
  EXPECT_FALSE(holey->TryCopyElements(f64));
}

TEST_F(ArrayTest, TryCopyElementsOwnCustomIterator) {
  HandleScope scope(isolate());

  Local<Array> empty = RunJS("[]").As<Array>();
  Local<Array> packed = RunJS("[1, 2, 3]").As<Array>();
  Local<Array> own_iter_arr =
      RunJS(
          "(() => { const a = [1, 2, 3]; a[Symbol.iterator] = () => {}; "
          "return a; })()")
          .As<Array>();
  CHECK(!internal::Protectors::IsArrayIteratorLookupChainIntact(i_isolate()));

  std::array<int32_t, 3> i32{};
  EXPECT_FALSE(own_iter_arr->TryCopyElements(i32));
  EXPECT_FALSE(empty->TryCopyElements(std::span<int32_t>{}));
  EXPECT_FALSE(packed->TryCopyElements(i32));
}

}  // namespace
}  // namespace v8
