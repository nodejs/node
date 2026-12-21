#include <iomanip>
#include <limits>
#include <vector>
#include "crdtp/cbor.h"
#include "crdtp/json.h"
#include "gtest/gtest.h"
#include "inspector/node_json.h"
#include "node/inspector/protocol/Protocol.h"

namespace node {
namespace inspector {
namespace protocol {
namespace {

TEST(InspectorProtocol, Utf8StringSerDes) {
  constexpr const char* kKey = "unicode_key";
  constexpr const char* kValue = "CJK 汉字 🍱 🧑‍🧑‍🧒‍🧒";
  std::unique_ptr<DictionaryValue> val = DictionaryValue::create();
  val->setString(kKey, kValue);

  std::vector<uint8_t> cbor = val->Serialize();
  std::string json;
  crdtp::Status status =
      crdtp::json::ConvertCBORToJSON(crdtp::SpanFrom(cbor), &json);
  CHECK(status.ok());

  std::unique_ptr<DictionaryValue> parsed =
      DictionaryValue::cast(JsonUtil::parseJSON(json));
  std::string parsed_value;
  CHECK(parsed->getString(kKey, &parsed_value));
  CHECK_EQ(parsed_value, std::string(kValue));
}

TEST(InspectorProtocol, DoublePrecisionSerDes) {
  constexpr double kValues[] = {
      1797085824.123,
      1765545000.123456,
      1.0000000000000002,
      // At 15 significant digits, these overflow when parsed back.
      std::numeric_limits<double>::max(),
      -std::numeric_limits<double>::max(),
      std::numeric_limits<double>::min(),
      9223372036854775808.0,  // 2^63, just outside the int64_t range.
  };

  for (double value : kValues) {
    SCOPED_TRACE(testing::Message()
                 << std::setprecision(std::numeric_limits<double>::max_digits10)
                 << value);
    std::vector<uint8_t> cbor;
    crdtp::cbor::EncodeDouble(value, &cbor);
    std::string json;
    crdtp::Status status =
        crdtp::json::ConvertCBORToJSON(crdtp::SpanFrom(cbor), &json);
    ASSERT_TRUE(status.ok()) << status.Message();

    std::vector<uint8_t> roundtrip;
    status = crdtp::json::ConvertJSONToCBOR(crdtp::SpanFrom(json), &roundtrip);
    ASSERT_TRUE(status.ok()) << status.Message() << " json=" << json;
    EXPECT_EQ(cbor, roundtrip) << json;
  }
}

}  // namespace
}  // namespace protocol
}  // namespace inspector
}  // namespace node
