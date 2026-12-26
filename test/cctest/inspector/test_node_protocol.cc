#include "crdtp/json.h"
#include "gtest/gtest.h"
#include "inspector/node_json.h"
#include "inspector/node_string.h"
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

TEST(InspectorProtocol, BinaryConcatEmpty) {
  Binary empty = Binary::concat({});
  EXPECT_EQ(empty.size(), 0u);
  EXPECT_EQ(empty.toBase64(), "");

  Binary only_empty_chunks = Binary::concat({Binary(), Binary()});
  EXPECT_EQ(only_empty_chunks.size(), 0u);
  EXPECT_EQ(only_empty_chunks.toBase64(), "");

  const uint8_t data[] = {0x61, 0x62};
  Binary mixed =
      Binary::concat({Binary(), Binary::fromSpan(data, 2), Binary()});
  EXPECT_EQ(mixed.size(), 2u);
  EXPECT_EQ(mixed.toBase64(), "YWI=");
}

}  // namespace
}  // namespace protocol
}  // namespace inspector
}  // namespace node
