// Copyright 2020 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "protocol_core.h"

#include <memory>
#include <string_view>

#include "cbor.h"
#include "dispatch.h"
#include "status_test_support.h"
#include "test_platform.h"
#include "test_string_traits.h"

namespace v8_crdtp {

namespace {
using ::testing::Eq;

template <typename TResult, typename TArg>
std::unique_ptr<TResult> RoundtripToType(const TArg& obj) {
  std::vector<uint8_t> bytes;
  obj.AppendSerialized(&bytes);

  StatusOr<std::unique_ptr<TResult>> result =
      TResult::ReadFrom(std::move(bytes));
  return std::move(result).value();
}

template <typename T>
std::unique_ptr<T> Roundtrip(const T& obj) {
  return RoundtripToType<T, T>(obj);
}

// These TestTypeFOO classes below would normally be generated
// by the protocol generator.

class TestTypeBasic : public ProtocolObject<TestTypeBasic> {
 public:
  TestTypeBasic() = default;

  const std::string& GetValue() const { return value_; }
  void SetValue(std::string value) { value_ = std::move(value); }

 private:
  DECLARE_SERIALIZATION_SUPPORT();

  std::string value_;
};

// clang-format off
V8_CRDTP_BEGIN_DESERIALIZER(TestTypeBasic)
  V8_CRDTP_DESERIALIZE_FIELD("value", value_)
V8_CRDTP_END_DESERIALIZER()

V8_CRDTP_BEGIN_SERIALIZER(TestTypeBasic)
  V8_CRDTP_SERIALIZE_FIELD("value", value_);
V8_CRDTP_END_SERIALIZER();
// clang-format on

TEST(ProtocolCoreTest, Basic) {
  TestTypeBasic obj1;
  obj1.SetValue("foo");

  auto obj2 = Roundtrip(obj1);
  ASSERT_THAT(obj2, Not(testing::IsNull()));
  EXPECT_THAT(obj2->GetValue(), Eq("foo"));
}

TEST(ProtocolCoreTest, FailedToDeserializeTestTypeBasic) {
  std::vector<uint8_t> garbage = {'g', 'a', 'r', 'b', 'a', 'g', 'e'};
  StatusOr<std::unique_ptr<TestTypeBasic>> result =
      TestTypeBasic::ReadFrom(std::move(garbage));
  EXPECT_THAT(result.status(), StatusIs(Error::CBOR_INVALID_STRING8, 0));
}

class TestTypeBasicDouble : public ProtocolObject<TestTypeBasicDouble> {
 public:
  TestTypeBasicDouble() = default;

  double GetValue() const { return value_; }
  void SetValue(double value) { value_ = value; }

 private:
  DECLARE_SERIALIZATION_SUPPORT();

  double value_;
};

// clang-format off
V8_CRDTP_BEGIN_DESERIALIZER(TestTypeBasicDouble)
  V8_CRDTP_DESERIALIZE_FIELD("value", value_)
V8_CRDTP_END_DESERIALIZER()

V8_CRDTP_BEGIN_SERIALIZER(TestTypeBasicDouble)
  V8_CRDTP_SERIALIZE_FIELD("value", value_);
V8_CRDTP_END_SERIALIZER();
// clang-format on

TEST(TestBasicDouble, ParserAllowsAllowsDoubleEncodedAsInt) {
  // We allow double's encoded as INT32, because this is what a roundtrip via
  // JSON would produce.
  std::vector<uint8_t> encoded;
  crdtp::cbor::EnvelopeEncoder envelope;
  envelope.EncodeStart(&encoded);
  encoded.push_back(crdtp::cbor::EncodeIndefiniteLengthMapStart());
  crdtp::cbor::EncodeString8(crdtp::SpanFrom("value"), &encoded);
  crdtp::cbor::EncodeInt32(
      42, &encoded);  // It's a double field, but we encode an int.
  encoded.push_back(crdtp::cbor::EncodeStop());
  envelope.EncodeStop(&encoded);
  auto obj = TestTypeBasicDouble::ReadFrom(encoded).value();
  ASSERT_THAT(obj, Not(testing::IsNull()));
  EXPECT_THAT(obj->GetValue(), Eq(42));
}

class TestTypeComposite : public ProtocolObject<TestTypeComposite> {
 public:
  bool GetBoolField() const { return bool_field_; }
  void SetBoolField(bool value) { bool_field_ = value; }

  int GetIntField() const { return int_field_; }
  void SetIntField(int value) { int_field_ = value; }

  double GetDoubleField() const { return double_field_; }
  void SetDoubleField(double value) { double_field_ = value; }

  const std::string& GetStrField() const { return str_field_; }
  void SetStrField(std::string value) { str_field_ = std::move(value); }

  const TestTypeBasic* GetTestTypeBasicField() {
    return test_type1_field_.get();
  }
  void SetTestTypeBasicField(std::unique_ptr<TestTypeBasic> value) {
    test_type1_field_ = std::move(value);
  }

 private:
  DECLARE_SERIALIZATION_SUPPORT();

  bool bool_field_ = false;
  int int_field_ = 0;
  double double_field_ = 0.0;
  std::string str_field_;
  std::unique_ptr<TestTypeBasic> test_type1_field_;
};

// clang-format off
V8_CRDTP_BEGIN_DESERIALIZER(TestTypeComposite)
  V8_CRDTP_DESERIALIZE_FIELD("bool_field", bool_field_),
  V8_CRDTP_DESERIALIZE_FIELD("double_field", double_field_),
  V8_CRDTP_DESERIALIZE_FIELD("int_field", int_field_),
  V8_CRDTP_DESERIALIZE_FIELD("str_field", str_field_),
  V8_CRDTP_DESERIALIZE_FIELD("test_type1_field", test_type1_field_),
V8_CRDTP_END_DESERIALIZER()

V8_CRDTP_BEGIN_SERIALIZER(TestTypeComposite)
  V8_CRDTP_SERIALIZE_FIELD("bool_field", bool_field_),
  V8_CRDTP_SERIALIZE_FIELD("double_field", double_field_),
  V8_CRDTP_SERIALIZE_FIELD("int_field", int_field_),
  V8_CRDTP_SERIALIZE_FIELD("str_field", str_field_),
  V8_CRDTP_SERIALIZE_FIELD("test_type1_field", test_type1_field_),
V8_CRDTP_END_SERIALIZER();
// clang-format on

TEST(ProtocolCoreTest, Composite) {
  TestTypeComposite obj1;
  obj1.SetBoolField(true);
  obj1.SetIntField(42);
  obj1.SetDoubleField(2.718281828);
  obj1.SetStrField("bar");
  auto val1 = std::make_unique<TestTypeBasic>();
  val1->SetValue("bazzzz");
  obj1.SetTestTypeBasicField(std::move(val1));

  auto obj2 = Roundtrip(obj1);
  ASSERT_THAT(obj2, Not(testing::IsNull()));
  EXPECT_THAT(obj2->GetBoolField(), Eq(true));
  EXPECT_THAT(obj2->GetIntField(), Eq(42));
  EXPECT_THAT(obj2->GetDoubleField(), Eq(2.718281828));
  EXPECT_THAT(obj2->GetStrField(), Eq("bar"));
  EXPECT_THAT(obj2->GetTestTypeBasicField()->GetValue(), Eq("bazzzz"));
}

class CompositeParsingTest : public testing::Test {
 public:
  CompositeParsingTest() {
    TestTypeComposite top;
    top.SetIntField(42);
    top.SetBoolField(true);
    top.SetIntField(42);
    top.SetDoubleField(2.718281828);
    top.SetStrField("junk");
    auto child = std::make_unique<TestTypeBasic>();
    child->SetValue("child_value");
    top.SetTestTypeBasicField(std::move(child));

    // Let's establish that |serialized_| is a properly serialized
    // representation of |top|, by checking that it deserializes ok.
    top.AppendSerialized(&serialized_);
    TestTypeComposite::ReadFrom(serialized_).value();
  }

 protected:
  std::vector<uint8_t> serialized_;
};

TEST_F(CompositeParsingTest, DecodingFailure_CBORTokenizer) {
  // Mutates |serialized_| so that it won't parse correctly. In this case,
  // we're changing a string value so that it's invalid, making CBORTokenizer
  // unhappy.
  size_t position =
      std::string(reinterpret_cast<const char*>(serialized_.data()),
                  serialized_.size())
          .find("child_value");
  EXPECT_GT(position, 0ul);
  // We override the byte just before so that it's still a string
  // (3 << 5), but the length is encoded in the bytes that follows.
  // So, we override that with 0xff (255), which exceeds the length
  // of the message and thereby makes the string8 invalid.
  --position;
  serialized_[position] = 3 << 5 |   // major type: STRING
                          25;        // length in encoded in byte that follows.
  serialized_[position + 1] = 0xff;  // length
  auto result = TestTypeComposite::ReadFrom(serialized_);

  EXPECT_THAT(result.status(), StatusIs(Error::CBOR_INVALID_STRING8, position));
}

TEST_F(CompositeParsingTest, DecodingFailure_MandatoryFieldMissingShallow) {
  // We're changing the string key "int_field" to something else ("lnt_field"),
  // so that the mandatory field value won't be found. Unknown fields are
  // ignored for compatibility, so that's why this simple technique works here.
  size_t position =
      std::string(reinterpret_cast<const char*>(serialized_.data()),
                  serialized_.size())
          .find("int_field");
  serialized_[position] = 'l';  // Change 'i' to 'l'.
  // serialized_.size() - 1 is the STOP character for the entire message,
  size_t expected_error_pos = serialized_.size() - 1;
  auto result = TestTypeComposite::ReadFrom(serialized_);
  EXPECT_THAT(result.status(), StatusIs(Error::BINDINGS_MANDATORY_FIELD_MISSING,
                                        expected_error_pos));
}

TEST_F(CompositeParsingTest, DecodingFailure_MandatoryFieldMissingNested) {
  // We're changing the string key "value" to something else ("falue"), so that
  // the mandatory field value in TestTypeBasic in the child won't be found.
  size_t position =
      std::string(reinterpret_cast<const char*>(serialized_.data()),
                  serialized_.size())
          .find("value");
  serialized_[position] = 'f';  // Change 'v' to 'f'.
  // serialized_.size() - 1 is the STOP character for the enclosing message,
  // and serialized_.size() - 2 is the STOP character for TestTypeBasic.
  size_t expected_error_pos = serialized_.size() - 2;
  auto result = TestTypeComposite::ReadFrom(serialized_);
  EXPECT_THAT(result.status(), StatusIs(Error::BINDINGS_MANDATORY_FIELD_MISSING,
                                        expected_error_pos));
}

TEST_F(CompositeParsingTest, DecodingFailure_BoolValueExpected) {
  // We're changing the bool value (true) to null; we do this by looking
  // for bool_field, and searching from there for TRUE; both TRUE and null
  // are just one byte in the serialized buffer, so this swap is convenient.
  std::string serialized_view(reinterpret_cast<const char*>(serialized_.data()),
                              serialized_.size());
  size_t position = serialized_view.find("bool_field");
  for (; position < serialized_.size(); ++position) {
    if (serialized_[position] == crdtp::cbor::EncodeTrue()) {
      serialized_[position] = crdtp::cbor::EncodeNull();
      break;
    }
  }
  auto result = TestTypeComposite::ReadFrom(serialized_);
  EXPECT_THAT(result.status(),
              StatusIs(Error::BINDINGS_BOOL_VALUE_EXPECTED, position));
}

class TestTypeArrays : public ProtocolObject<TestTypeArrays> {
 public:
  const std::vector<int>* GetIntArray() const { return &int_array_; }
  void SetIntArray(std::vector<int> value) { int_array_ = std::move(value); }

  const std::vector<double>* GetDoubleArray() const { return &double_array_; }
  void SetDoubleArray(std::vector<double> value) {
    double_array_ = std::move(value);
  }

  const std::vector<std::string>* GetStrArray() const { return &str_array_; }
  void SetStrArray(std::vector<std::string> value) {
    str_array_ = std::move(value);
  }

  const std::vector<std::unique_ptr<TestTypeBasic>>* GetTestTypeBasicArray()
      const {
    return &test_type_basic_array_;
  }

  void SetTestTypeBasicArray(
      std::vector<std::unique_ptr<TestTypeBasic>> value) {
    test_type_basic_array_ = std::move(value);
  }

 private:
  DECLARE_SERIALIZATION_SUPPORT();

  std::vector<int> int_array_;
  std::vector<double> double_array_;
  std::vector<std::string> str_array_;
  std::vector<std::unique_ptr<TestTypeBasic>> test_type_basic_array_;
};

// clang-format off
V8_CRDTP_BEGIN_DESERIALIZER(TestTypeArrays)
  V8_CRDTP_DESERIALIZE_FIELD("int_array", int_array_),
  V8_CRDTP_DESERIALIZE_FIELD("str_array", str_array_),
  V8_CRDTP_DESERIALIZE_FIELD("test_type_basic_array", test_type_basic_array_),
V8_CRDTP_END_DESERIALIZER()

V8_CRDTP_BEGIN_SERIALIZER(TestTypeArrays)
  V8_CRDTP_SERIALIZE_FIELD("int_array", int_array_),
  V8_CRDTP_SERIALIZE_FIELD("str_array", str_array_),
  V8_CRDTP_SERIALIZE_FIELD("test_type_basic_array", test_type_basic_array_),
V8_CRDTP_END_SERIALIZER();
// clang-format on

TEST_F(CompositeParsingTest, Arrays) {
  TestTypeArrays obj1;
  obj1.SetIntArray(std::vector<int>{1, 3, 5, 7});
  std::vector<std::string> strs;
  strs.emplace_back("foo");
  strs.emplace_back(std::string("bar"));
  obj1.SetStrArray(std::move(strs));
  auto val1 = std::make_unique<TestTypeBasic>();
  val1->SetValue("bazzzz");
  std::vector<std::unique_ptr<TestTypeBasic>> vec1;
  vec1.emplace_back(std::move(val1));
  obj1.SetTestTypeBasicArray(std::move(vec1));

  auto obj2 = Roundtrip(obj1);
  ASSERT_THAT(obj2, Not(testing::IsNull()));
  EXPECT_THAT(*obj2->GetIntArray(), testing::ElementsAre(1, 3, 5, 7));
  EXPECT_THAT(*obj2->GetStrArray(), testing::ElementsAre("foo", "bar"));
  EXPECT_THAT(obj2->GetDoubleArray()->size(), Eq(0ul));
  EXPECT_THAT(obj2->GetTestTypeBasicArray()->size(), Eq(1ul));
  EXPECT_THAT(obj2->GetTestTypeBasicArray()->front()->GetValue(), Eq("bazzzz"));
}

class TestTypeOptional : public ProtocolObject<TestTypeOptional> {
 public:
  TestTypeOptional() = default;

  bool HasIntField() const { return int_field_.has_value(); }
  int GetIntField() const { return int_field_.value(); }
  void SetIntField(int value) { int_field_ = value; }

  bool HasStrField() { return str_field_.has_value(); }
  const std::string& GetStrField() const { return str_field_.value(); }
  void SetStrField(std::string value) { str_field_ = std::move(value); }

  bool HasTestTypeBasicField() { return !!test_type_basic_field_; }
  const TestTypeBasic* GetTestTypeBasicField() const {
    return test_type_basic_field_.get();
  }
  void SetTestTypeBasicField(std::unique_ptr<TestTypeBasic> value) {
    test_type_basic_field_ = std::move(value);
  }

 private:
  DECLARE_SERIALIZATION_SUPPORT();

  std::optional<int> int_field_;
  std::optional<std::string> str_field_;
  std::unique_ptr<TestTypeBasic> test_type_basic_field_;
};

// clang-format off
V8_CRDTP_BEGIN_DESERIALIZER(TestTypeOptional)
  V8_CRDTP_DESERIALIZE_FIELD_OPT("int_field", int_field_),
  V8_CRDTP_DESERIALIZE_FIELD_OPT("str_field", str_field_),
  V8_CRDTP_DESERIALIZE_FIELD_OPT("test_type_basic_field", test_type_basic_field_),
V8_CRDTP_END_DESERIALIZER()

V8_CRDTP_BEGIN_SERIALIZER(TestTypeOptional)
  V8_CRDTP_SERIALIZE_FIELD("int_field", int_field_),
  V8_CRDTP_SERIALIZE_FIELD("str_field", str_field_),
  V8_CRDTP_SERIALIZE_FIELD("test_type_basic_field", test_type_basic_field_),
V8_CRDTP_END_SERIALIZER();
// clang-format on

TEST(ProtocolCoreTest, OptionalAbsent) {
  TestTypeOptional obj1;
  auto obj2 = Roundtrip(obj1);
  ASSERT_THAT(obj2, Not(testing::IsNull()));

  EXPECT_THAT(obj2->HasIntField(), Eq(false));
  EXPECT_THAT(obj2->HasStrField(), Eq(false));
  EXPECT_THAT(obj2->HasTestTypeBasicField(), Eq(false));
}

TEST(ProtocolCoreTest, OptionalPresent) {
  TestTypeOptional obj1;
  obj1.SetIntField(42);
  obj1.SetStrField("foo");

  auto val1 = std::make_unique<TestTypeBasic>();
  val1->SetValue("bar");
  obj1.SetTestTypeBasicField(std::move(val1));

  auto obj2 = Roundtrip(obj1);
  ASSERT_THAT(obj2, Not(testing::IsNull()));

  EXPECT_THAT(obj2->HasIntField(), Eq(true));
  EXPECT_THAT(obj2->GetIntField(), Eq(42));
  EXPECT_THAT(obj2->HasStrField(), Eq(true));
  EXPECT_THAT(obj2->GetStrField(), Eq("foo"));
  EXPECT_THAT(obj2->HasTestTypeBasicField(), Eq(true));
  EXPECT_THAT(obj2->GetTestTypeBasicField()->GetValue(), Eq("bar"));
}

TEST(ProtocolCoreTest, EmptyInputForAllOptionalType) {
  // A command without a "params" property gives empty input to the
  // deserializer. This is OK if the type has no mandatory fields.
  auto result = TestTypeOptional::ReadFrom(std::vector<uint8_t>());
  ASSERT_THAT(result.status(), StatusIsOk());
  ASSERT_THAT((*result), Not(testing::IsNull()));
  EXPECT_THAT((*result)->HasIntField(), Eq(false));
  EXPECT_THAT((*result)->HasStrField(), Eq(false));
  EXPECT_THAT((*result)->HasTestTypeBasicField(), Eq(false));
}

// All fields of this type are optional, and so are all fields of the
// nested TestTypeOptional.
class TestTypeOptionalNested : public ProtocolObject<TestTypeOptionalNested> {
 public:
  TestTypeOptionalNested() = default;

  const std::vector<std::unique_ptr<TestTypeOptional>>& GetArray() const {
    return array_;
  }

 private:
  DECLARE_SERIALIZATION_SUPPORT();

  std::vector<std::unique_ptr<TestTypeOptional>> array_;
  std::unique_ptr<TestTypeOptional> object_;
};

// clang-format off
V8_CRDTP_BEGIN_DESERIALIZER(TestTypeOptionalNested)
  V8_CRDTP_DESERIALIZE_FIELD_OPT("array", array_),
  V8_CRDTP_DESERIALIZE_FIELD_OPT("object", object_),
V8_CRDTP_END_DESERIALIZER()

V8_CRDTP_BEGIN_SERIALIZER(TestTypeOptionalNested)
  V8_CRDTP_SERIALIZE_FIELD("array", array_),
  V8_CRDTP_SERIALIZE_FIELD("object", object_),
V8_CRDTP_END_SERIALIZER();
// clang-format on

TEST(ProtocolCoreTest, UnterminatedArrayOfAllOptionalObjects) {
  // { "array": [ <EOF>
  std::vector<uint8_t> bytes;
  bytes.push_back(cbor::EncodeIndefiniteLengthMapStart());
  cbor::EncodeString8(SpanFrom("array"), &bytes);
  bytes.push_back(cbor::EncodeIndefiniteLengthArrayStart());
  const size_t size = bytes.size();
  auto result = TestTypeOptionalNested::ReadFrom(std::move(bytes));
  EXPECT_THAT(result.status(),
              StatusIs(Error::CBOR_UNEXPECTED_EOF_IN_ARRAY, size));
}

TEST(ProtocolCoreTest, UnterminatedArrayOfAllOptionalObjectsAfterElement) {
  // { "array": [ {} <EOF>
  std::vector<uint8_t> bytes;
  bytes.push_back(cbor::EncodeIndefiniteLengthMapStart());
  cbor::EncodeString8(SpanFrom("array"), &bytes);
  bytes.push_back(cbor::EncodeIndefiniteLengthArrayStart());
  bytes.push_back(cbor::EncodeIndefiniteLengthMapStart());
  bytes.push_back(cbor::EncodeStop());
  const size_t size = bytes.size();
  auto result = TestTypeOptionalNested::ReadFrom(std::move(bytes));
  EXPECT_THAT(result.status(),
              StatusIs(Error::CBOR_UNEXPECTED_EOF_IN_ARRAY, size));
}

TEST(ProtocolCoreTest, UnterminatedArrayOfInts) {
  // { "int_array": [ 1 <EOF>
  std::vector<uint8_t> bytes;
  bytes.push_back(cbor::EncodeIndefiniteLengthMapStart());
  cbor::EncodeString8(SpanFrom("int_array"), &bytes);
  bytes.push_back(cbor::EncodeIndefiniteLengthArrayStart());
  cbor::EncodeInt32(1, &bytes);
  const size_t size = bytes.size();
  auto result = TestTypeArrays::ReadFrom(std::move(bytes));
  EXPECT_THAT(result.status(),
              StatusIs(Error::CBOR_UNEXPECTED_EOF_IN_ARRAY, size));
}

TEST(ProtocolCoreTest, InvalidTokenInArrayOfAllOptionalObjects) {
  // { "array": [ <byte that the tokenizer rejects>
  std::vector<uint8_t> bytes;
  bytes.push_back(cbor::EncodeIndefiniteLengthMapStart());
  cbor::EncodeString8(SpanFrom("array"), &bytes);
  bytes.push_back(cbor::EncodeIndefiniteLengthArrayStart());
  const size_t error_pos = bytes.size();
  // Major type 7 (simple value), additional info 23 ("undefined").
  bytes.push_back(0xf7);
  auto result = TestTypeOptionalNested::ReadFrom(std::move(bytes));
  EXPECT_THAT(result.status(),
              StatusIs(Error::CBOR_UNSUPPORTED_VALUE, error_pos));
}

TEST(ProtocolCoreTest, UnterminatedArrayOfAllOptionalObjectsInEnvelopes) {
  // envelope({ "array": envelope([ <EOF>
  // The size of each envelope is correct for the truncated contents. The
  // params of a command have this shape when a client sends such a message.
  std::vector<uint8_t> bytes;
  cbor::EnvelopeEncoder map_envelope;
  map_envelope.EncodeStart(&bytes);
  bytes.push_back(cbor::EncodeIndefiniteLengthMapStart());
  cbor::EncodeString8(SpanFrom("array"), &bytes);
  cbor::EnvelopeEncoder array_envelope;
  array_envelope.EncodeStart(&bytes);
  bytes.push_back(cbor::EncodeIndefiniteLengthArrayStart());
  ASSERT_TRUE(array_envelope.EncodeStop(&bytes));
  ASSERT_TRUE(map_envelope.EncodeStop(&bytes));
  const size_t size = bytes.size();
  auto result = TestTypeOptionalNested::ReadFrom(std::move(bytes));
  EXPECT_THAT(result.status(),
              StatusIs(Error::CBOR_UNEXPECTED_EOF_IN_ARRAY, size));
}

TEST(ProtocolCoreTest, MissingValueForAllOptionalObject) {
  // { "object": <EOF>
  // Empty input is OK only for the top-level object, not for a nested one.
  std::vector<uint8_t> bytes;
  bytes.push_back(cbor::EncodeIndefiniteLengthMapStart());
  cbor::EncodeString8(SpanFrom("object"), &bytes);
  const size_t size = bytes.size();
  auto result = TestTypeOptionalNested::ReadFrom(std::move(bytes));
  EXPECT_THAT(result.status(), StatusIs(Error::CBOR_MAP_START_EXPECTED, size));
}

TEST(ProtocolCoreTest, EmptyInputForTypeWithMandatoryField) {
  auto result = TestTypeBasic::ReadFrom(std::vector<uint8_t>());
  EXPECT_THAT(result.status(), StatusIs(Error::CBOR_MAP_START_EXPECTED, 0));
}

TEST(ProtocolCoreTest, EmptyDeferredMessageForAllOptionalType) {
  // The generated dispatcher makes a DeferredMessage from the params span.
  // This span is empty for a command without a "params" property.
  auto message = DeferredMessage::FromSpan(span<uint8_t>());
  auto result = TestTypeOptional::ReadFrom(*message);
  ASSERT_THAT(result.status(), StatusIsOk());
  ASSERT_THAT((*result), Not(testing::IsNull()));
  EXPECT_THAT((*result)->HasIntField(), Eq(false));
}

// Appends the start of a map and the key "array" to |out|. The value of
// the "array" field of TestTypeOptionalNested comes next.
void AppendMapStartAndArrayKey(std::vector<uint8_t>* out) {
  out->push_back(cbor::EncodeIndefiniteLengthMapStart());
  cbor::EncodeString8(SpanFrom("array"), out);
}

// Appends an envelope with |contents| to |out|. The envelope header has
// |declared_size|, which can be different from the size of |contents|.
void AppendEnvelopeWithSize(uint32_t declared_size,
                            const std::vector<uint8_t>& contents,
                            std::vector<uint8_t>* out) {
  cbor::EnvelopeEncoder encoder;
  encoder.EncodeStart(out);
  // The header ends with the size: 4 bytes, most significant byte first.
  for (size_t i = 0; i < sizeof(uint32_t); ++i) {
    (*out)[out->size() - 1 - i] =
        static_cast<uint8_t>((declared_size >> (8 * i)) & 0xff);
  }
  out->insert(out->end(), contents.begin(), contents.end());
}

TEST(ProtocolCoreTest, ArrayOfAllOptionalObjects) {
  // { "array": [ {}, envelope({}) ] }
  std::vector<uint8_t> bytes;
  AppendMapStartAndArrayKey(&bytes);
  bytes.push_back(cbor::EncodeIndefiniteLengthArrayStart());
  bytes.push_back(cbor::EncodeIndefiniteLengthMapStart());
  bytes.push_back(cbor::EncodeStop());
  AppendEnvelopeWithSize(
      2, {cbor::EncodeIndefiniteLengthMapStart(), cbor::EncodeStop()}, &bytes);
  bytes.push_back(cbor::EncodeStop());
  bytes.push_back(cbor::EncodeStop());
  auto result = TestTypeOptionalNested::ReadFrom(std::move(bytes));
  ASSERT_THAT(result.status(), StatusIsOk());
  EXPECT_THAT((*result)->GetArray().size(), Eq(2ul));
}

TEST(ProtocolCoreTest, EmptyArrayOfAllOptionalObjects) {
  // { "array": [ ] }
  std::vector<uint8_t> bytes;
  AppendMapStartAndArrayKey(&bytes);
  bytes.push_back(cbor::EncodeIndefiniteLengthArrayStart());
  bytes.push_back(cbor::EncodeStop());
  bytes.push_back(cbor::EncodeStop());
  auto result = TestTypeOptionalNested::ReadFrom(std::move(bytes));
  ASSERT_THAT(result.status(), StatusIsOk());
  EXPECT_THAT((*result)->GetArray().size(), Eq(0ul));
}

TEST(ProtocolCoreTest, MissingValueForArray) {
  // { "array": <EOF>
  std::vector<uint8_t> bytes;
  AppendMapStartAndArrayKey(&bytes);
  const size_t size = bytes.size();
  auto result = TestTypeOptionalNested::ReadFrom(std::move(bytes));
  EXPECT_THAT(result.status(),
              StatusIs(Error::CBOR_ARRAY_START_EXPECTED, size));
}

TEST(ProtocolCoreTest, MapInsteadOfArray) {
  // { "array": {} }
  std::vector<uint8_t> bytes;
  AppendMapStartAndArrayKey(&bytes);
  const size_t error_pos = bytes.size();
  bytes.push_back(cbor::EncodeIndefiniteLengthMapStart());
  bytes.push_back(cbor::EncodeStop());
  bytes.push_back(cbor::EncodeStop());
  auto result = TestTypeOptionalNested::ReadFrom(std::move(bytes));
  EXPECT_THAT(result.status(),
              StatusIs(Error::CBOR_ARRAY_START_EXPECTED, error_pos));
}

TEST(ProtocolCoreTest, UnterminatedElementInArrayOfAllOptionalObjects) {
  // { "array": [ { <EOF>
  std::vector<uint8_t> bytes;
  AppendMapStartAndArrayKey(&bytes);
  bytes.push_back(cbor::EncodeIndefiniteLengthArrayStart());
  bytes.push_back(cbor::EncodeIndefiniteLengthMapStart());
  const size_t size = bytes.size();
  auto result = TestTypeOptionalNested::ReadFrom(std::move(bytes));
  EXPECT_THAT(result.status(), StatusIs(Error::CBOR_INVALID_MAP_KEY, size));
}

TEST(ProtocolCoreTest, InvalidTokenAfterElementInArrayOfAllOptionalObjects) {
  // { "array": [ {} <byte that the tokenizer rejects>
  std::vector<uint8_t> bytes;
  AppendMapStartAndArrayKey(&bytes);
  bytes.push_back(cbor::EncodeIndefiniteLengthArrayStart());
  bytes.push_back(cbor::EncodeIndefiniteLengthMapStart());
  bytes.push_back(cbor::EncodeStop());
  const size_t error_pos = bytes.size();
  // Major type 7 (simple value), additional info 23 ("undefined").
  bytes.push_back(0xf7);
  auto result = TestTypeOptionalNested::ReadFrom(std::move(bytes));
  EXPECT_THAT(result.status(),
              StatusIs(Error::CBOR_UNSUPPORTED_VALUE, error_pos));
}

TEST(ProtocolCoreTest, UnterminatedMapAfterArray) {
  // { "array": [ ] <EOF>
  // The one STOP ends the array. The STOP for the map is missing.
  std::vector<uint8_t> bytes;
  AppendMapStartAndArrayKey(&bytes);
  bytes.push_back(cbor::EncodeIndefiniteLengthArrayStart());
  bytes.push_back(cbor::EncodeStop());
  const size_t size = bytes.size();
  auto result = TestTypeOptionalNested::ReadFrom(std::move(bytes));
  EXPECT_THAT(result.status(), StatusIs(Error::CBOR_INVALID_MAP_KEY, size));
}

TEST(ProtocolCoreTest, UnterminatedArrayInMapEnvelope) {
  // envelope({ "array": [ <EOF>
  // The size of the envelope is correct for the truncated contents, and
  // the array has no envelope.
  std::vector<uint8_t> contents;
  AppendMapStartAndArrayKey(&contents);
  contents.push_back(cbor::EncodeIndefiniteLengthArrayStart());
  std::vector<uint8_t> bytes;
  AppendEnvelopeWithSize(static_cast<uint32_t>(contents.size()), contents,
                         &bytes);
  const size_t size = bytes.size();
  auto result = TestTypeOptionalNested::ReadFrom(std::move(bytes));
  EXPECT_THAT(result.status(),
              StatusIs(Error::CBOR_UNEXPECTED_EOF_IN_ARRAY, size));
}

TEST(ProtocolCoreTest, UnterminatedArrayInParamsOfDispatchable) {
  // envelope({ "id": 1, "method": "Foo.bar",
  //            "params": envelope({ "array": [ ) })
  // Dispatchable accepts this message, because it does not parse the
  // contents of "params".
  std::vector<uint8_t> params;
  AppendMapStartAndArrayKey(&params);
  params.push_back(cbor::EncodeIndefiniteLengthArrayStart());

  std::vector<uint8_t> bytes;
  cbor::EnvelopeEncoder envelope;
  envelope.EncodeStart(&bytes);
  bytes.push_back(cbor::EncodeIndefiniteLengthMapStart());
  cbor::EncodeString8(SpanFrom("id"), &bytes);
  cbor::EncodeInt32(1, &bytes);
  cbor::EncodeString8(SpanFrom("method"), &bytes);
  cbor::EncodeString8(SpanFrom("Foo.bar"), &bytes);
  cbor::EncodeString8(SpanFrom("params"), &bytes);
  AppendEnvelopeWithSize(static_cast<uint32_t>(params.size()), params, &bytes);
  bytes.push_back(cbor::EncodeStop());
  ASSERT_TRUE(envelope.EncodeStop(&bytes));

  Dispatchable dispatchable(SpanFrom(bytes), std::string_view(), nullptr);
  ASSERT_TRUE(dispatchable.ok());
  auto message = DeferredMessage::FromSpan(dispatchable.Params());
  auto result = TestTypeOptionalNested::ReadFrom(*message);
  EXPECT_THAT(result.status(), StatusIs(Error::CBOR_UNEXPECTED_EOF_IN_ARRAY,
                                        dispatchable.Params().size()));
}

TEST(ProtocolCoreTest, MapEnvelopeSizeLargerThanInput) {
  // envelope({ "array": [ <EOF>, and the envelope size is 1 byte too large.
  std::vector<uint8_t> contents;
  AppendMapStartAndArrayKey(&contents);
  contents.push_back(cbor::EncodeIndefiniteLengthArrayStart());
  std::vector<uint8_t> bytes;
  AppendEnvelopeWithSize(static_cast<uint32_t>(contents.size() + 1), contents,
                         &bytes);
  const size_t size = bytes.size();
  auto result = TestTypeOptionalNested::ReadFrom(std::move(bytes));
  EXPECT_THAT(result.status(),
              StatusIs(Error::CBOR_ENVELOPE_CONTENTS_LENGTH_MISMATCH, size));
}

TEST(ProtocolCoreTest, ArrayEnvelopeSizeLargerThanInput) {
  // { "array": envelope([ <EOF>, and the envelope size is 1 byte too large.
  std::vector<uint8_t> bytes;
  AppendMapStartAndArrayKey(&bytes);
  AppendEnvelopeWithSize(2, {cbor::EncodeIndefiniteLengthArrayStart()}, &bytes);
  const size_t size = bytes.size();
  auto result = TestTypeOptionalNested::ReadFrom(std::move(bytes));
  EXPECT_THAT(result.status(),
              StatusIs(Error::CBOR_ENVELOPE_CONTENTS_LENGTH_MISMATCH, size));
}

TEST(ProtocolCoreTest, UnterminatedArrayWithEnvelopeSizeSmallerThanContents) {
  // { "array": envelope([ {} <EOF>, and the envelope size is 1.
  // The envelope size does not end the array.
  std::vector<uint8_t> bytes;
  AppendMapStartAndArrayKey(&bytes);
  AppendEnvelopeWithSize(
      1,
      {cbor::EncodeIndefiniteLengthArrayStart(),
       cbor::EncodeIndefiniteLengthMapStart(), cbor::EncodeStop()},
      &bytes);
  const size_t size = bytes.size();
  auto result = TestTypeOptionalNested::ReadFrom(std::move(bytes));
  EXPECT_THAT(result.status(),
              StatusIs(Error::CBOR_UNEXPECTED_EOF_IN_ARRAY, size));
}

TEST(ProtocolCoreTest, ArrayEnvelopeSizeSmallerThanContents) {
  // { "array": envelope([ {} ]) }, and the envelope size is 1 instead of 4.
  // The message is complete, but the array does not end where its envelope
  // ends.
  std::vector<uint8_t> bytes;
  AppendMapStartAndArrayKey(&bytes);
  AppendEnvelopeWithSize(1,
                         {cbor::EncodeIndefiniteLengthArrayStart(),
                          cbor::EncodeIndefiniteLengthMapStart(),
                          cbor::EncodeStop(), cbor::EncodeStop()},
                         &bytes);
  // The error position is the STOP token of the array.
  const size_t error_pos = bytes.size() - 1;
  bytes.push_back(cbor::EncodeStop());
  auto result = TestTypeOptionalNested::ReadFrom(std::move(bytes));
  EXPECT_THAT(
      result.status(),
      StatusIs(Error::CBOR_ENVELOPE_CONTENTS_LENGTH_MISMATCH, error_pos));
}

TEST(ProtocolCoreTest, ArrayEnvelopeSizeLargerThanContents) {
  // { "array": envelope([ ]) }, and the envelope size is 3 instead of 2.
  // The envelope then also contains the STOP token of the map, so its size
  // is not larger than the input.
  std::vector<uint8_t> bytes;
  AppendMapStartAndArrayKey(&bytes);
  AppendEnvelopeWithSize(
      3, {cbor::EncodeIndefiniteLengthArrayStart(), cbor::EncodeStop()},
      &bytes);
  // The error position is the STOP token of the array.
  const size_t error_pos = bytes.size() - 1;
  bytes.push_back(cbor::EncodeStop());
  auto result = TestTypeOptionalNested::ReadFrom(std::move(bytes));
  EXPECT_THAT(
      result.status(),
      StatusIs(Error::CBOR_ENVELOPE_CONTENTS_LENGTH_MISMATCH, error_pos));
}

TEST(ProtocolCoreTest, ElementEnvelopeSizeSmallerThanContents) {
  // { "array": [ envelope({}) ] }, and the envelope size is 1 instead of 2.
  std::vector<uint8_t> bytes;
  AppendMapStartAndArrayKey(&bytes);
  bytes.push_back(cbor::EncodeIndefiniteLengthArrayStart());
  AppendEnvelopeWithSize(
      1, {cbor::EncodeIndefiniteLengthMapStart(), cbor::EncodeStop()}, &bytes);
  // The error position is the STOP token of the element.
  const size_t error_pos = bytes.size() - 1;
  bytes.push_back(cbor::EncodeStop());
  bytes.push_back(cbor::EncodeStop());
  auto result = TestTypeOptionalNested::ReadFrom(std::move(bytes));
  EXPECT_THAT(
      result.status(),
      StatusIs(Error::CBOR_ENVELOPE_CONTENTS_LENGTH_MISMATCH, error_pos));
}

TEST(ProtocolCoreTest, MapEnvelopeSizeSmallerThanContents) {
  // envelope({}), and the envelope size is 1 instead of 2.
  std::vector<uint8_t> bytes;
  AppendEnvelopeWithSize(
      1, {cbor::EncodeIndefiniteLengthMapStart(), cbor::EncodeStop()}, &bytes);
  // The error position is the STOP token of the map.
  const size_t error_pos = bytes.size() - 1;
  auto result = TestTypeOptional::ReadFrom(std::move(bytes));
  EXPECT_THAT(
      result.status(),
      StatusIs(Error::CBOR_ENVELOPE_CONTENTS_LENGTH_MISMATCH, error_pos));
}

TEST(ProtocolCoreTest, MapEnvelopeSizeLargerThanContents) {
  // envelope({} <1 more byte>), and the envelope size is 3. The map has a
  // size of 2 bytes.
  std::vector<uint8_t> bytes;
  AppendEnvelopeWithSize(3,
                         {cbor::EncodeIndefiniteLengthMapStart(),
                          cbor::EncodeStop(), cbor::EncodeStop()},
                         &bytes);
  // The error position is the STOP token of the map.
  const size_t error_pos = bytes.size() - 2;
  auto result = TestTypeOptional::ReadFrom(std::move(bytes));
  EXPECT_THAT(
      result.status(),
      StatusIs(Error::CBOR_ENVELOPE_CONTENTS_LENGTH_MISMATCH, error_pos));
}

TEST(ProtocolCoreTest, EmptyArrayEnvelope) {
  // { "array": envelope(), and the envelope size is 0.
  std::vector<uint8_t> bytes;
  AppendMapStartAndArrayKey(&bytes);
  AppendEnvelopeWithSize(0, {}, &bytes);
  const size_t size = bytes.size();
  auto result = TestTypeOptionalNested::ReadFrom(std::move(bytes));
  EXPECT_THAT(result.status(),
              StatusIs(Error::CBOR_MAP_OR_ARRAY_EXPECTED_IN_ENVELOPE, size));
}

TEST(ProtocolCoreTest, TruncatedArrayEnvelopeHeader) {
  // { "array": <first byte of an envelope header> <EOF>
  std::vector<uint8_t> bytes;
  AppendMapStartAndArrayKey(&bytes);
  const size_t envelope_pos = bytes.size();
  AppendEnvelopeWithSize(0, {}, &bytes);
  bytes.resize(envelope_pos + 1);
  const size_t size = bytes.size();
  auto result = TestTypeOptionalNested::ReadFrom(std::move(bytes));
  EXPECT_THAT(result.status(),
              StatusIs(Error::CBOR_UNEXPECTED_EOF_IN_ENVELOPE, size));
}

class TestTypeLazy : public ProtocolObject<TestTypeLazy> {
 public:
  TestTypeLazy() = default;

  const std::string& GetStrField() const { return str_field_; }
  void SetStrField(std::string value) { str_field_ = std::move(value); }

  const DeferredMessage* deferred_test_type1_field() const {
    return test_type1_field_.get();
  }

 private:
  DECLARE_SERIALIZATION_SUPPORT();

  std::string str_field_;
  std::unique_ptr<DeferredMessage> test_type1_field_;
};

// clang-format off
V8_CRDTP_BEGIN_DESERIALIZER(TestTypeLazy)
  V8_CRDTP_DESERIALIZE_FIELD("str_field", str_field_),
  V8_CRDTP_DESERIALIZE_FIELD_OPT("test_type1_field", test_type1_field_),
V8_CRDTP_END_DESERIALIZER()

V8_CRDTP_BEGIN_SERIALIZER(TestTypeLazy)
  V8_CRDTP_SERIALIZE_FIELD("str_field", str_field_),
  V8_CRDTP_SERIALIZE_FIELD("test_type1_field", test_type1_field_),
V8_CRDTP_END_SERIALIZER();
// clang-format on

TEST(ProtocolCoreTest, TestDeferredMessage) {
  TestTypeComposite obj1;
  obj1.SetStrField("bar");
  auto val1 = std::make_unique<TestTypeBasic>();
  val1->SetValue("bazzzz");
  obj1.SetTestTypeBasicField(std::move(val1));

  auto obj2 = RoundtripToType<TestTypeLazy>(obj1);
  EXPECT_THAT(obj2->GetStrField(), Eq("bar"));

  TestTypeBasic basic_val;
  auto deserializer = obj2->deferred_test_type1_field()->MakeDeserializer();
  EXPECT_THAT(TestTypeBasic::Deserialize(&deserializer, &basic_val), Eq(true));
  EXPECT_THAT(basic_val.GetValue(), Eq("bazzzz"));

  StatusOr<std::unique_ptr<TestTypeBasic>> maybe_parsed =
      TestTypeBasic::ReadFrom(*obj2->deferred_test_type1_field());
  ASSERT_THAT(maybe_parsed.status(), StatusIsOk());
  ASSERT_THAT((*maybe_parsed), Not(testing::IsNull()));
  ASSERT_EQ((*maybe_parsed)->GetValue(), "bazzzz");
}

}  // namespace
}  // namespace v8_crdtp
