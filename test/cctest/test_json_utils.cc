#include "json_utils.h"

#include "gtest/gtest.h"

#include <cstdint>
#include <limits>
#include <random>
#include <sstream>
#include <string>
#include <vector>

TEST(JSONUtilsTest, EscapeJsonChars) {
  using node::EscapeJsonChars;
  EXPECT_EQ("abc", EscapeJsonChars("abc"));
  EXPECT_EQ("abc\\n", EscapeJsonChars("abc\n"));
  EXPECT_EQ("abc\\nabc", EscapeJsonChars("abc\nabc"));
  EXPECT_EQ("abc\\\\", EscapeJsonChars("abc\\"));
  EXPECT_EQ("abc\\\"", EscapeJsonChars("abc\""));

  const std::string expected[0x20] = {
      "\\u0000", "\\u0001", "\\u0002", "\\u0003", "\\u0004", "\\u0005",
      "\\u0006", "\\u0007", "\\b",     "\\t",     "\\n",     "\\u000b",
      "\\f",     "\\r",     "\\u000e", "\\u000f", "\\u0010", "\\u0011",
      "\\u0012", "\\u0013", "\\u0014", "\\u0015", "\\u0016", "\\u0017",
      "\\u0018", "\\u0019", "\\u001a", "\\u001b", "\\u001c", "\\u001d",
      "\\u001e", "\\u001f"};
  for (int i = 0; i < 0x20; ++i) {
    char symbols[1] = { static_cast<char>(i) };
    std::string input(symbols, 1);
    EXPECT_EQ(expected[i], EscapeJsonChars(input));
    EXPECT_EQ("a" + expected[i], EscapeJsonChars("a" + input));
  }
}

TEST(JSONUtilsTest, StringWriter) {
  auto write = [](node::JSONWriter* writer) {
    writer->json_start();
    writer->json_keyvalue("text", std::string_view("\"\\\n\0", 4));
    writer->json_keyvalue("utf8", "caf\xc3\xa9");
    writer->json_arraystart("values");
    writer->json_element(true);
    writer->json_element(false);
    writer->json_element(node::JSONWriter::Null{});
    writer->json_start();
    writer->json_objectstart("empty");
    writer->json_objectend();
    writer->json_end();
    writer->json_arrayend();
    writer->json_objectend();
  };

  for (bool compact : {false, true}) {
    std::ostringstream stream;
    node::JSONWriter stream_writer(stream, compact);
    write(&stream_writer);
    std::string output;
    node::JSONWriter string_writer(output, compact);
    write(&string_writer);
    EXPECT_EQ(stream.str(), output);
    if (compact) {
      EXPECT_EQ("{\"text\":\"\\\"\\\\\\n\\u0000\",\"utf8\":\"caf\xc3\xa9\","
                "\"values\":[true,false,null,{\"empty\":{}}]}\n",
                output);
    }
  }
}

TEST(JSONUtilsTest, StringWriterNumbers) {
  std::string output;
  node::JSONWriter writer(output, true);
  writer.json_start();
  writer.json_arraystart("numbers");
  writer.json_element(std::numeric_limits<int64_t>::min());
  writer.json_element(std::numeric_limits<uint64_t>::max());
  writer.json_element(0);
  writer.json_element(-0.0);
  writer.json_element(1.23456789);
  writer.json_element(1000000.0);
  writer.json_element(0.00001);
  writer.json_element(std::numeric_limits<double>::max());
  writer.json_element(std::numeric_limits<double>::denorm_min());
  writer.json_arrayend();
  writer.json_end();
  EXPECT_EQ("{\"numbers\":[-9223372036854775808,18446744073709551615,0,-0,"
            "1.23457,1e+06,1e-05,1.79769e+308,4.94066e-324]}",
            output);
}

TEST(JSONUtilsTest, StripJsonComments) {
  auto strip = [](std::string text) {
    node::StripJsonComments(&text);
    return text;
  };
  // Valid JSON is unchanged.
  EXPECT_EQ("{\"a\": [1, 2]}", strip("{\"a\": [1, 2]}"));
  // Comments become spaces of the same length; newlines are kept.
  const auto sp = [](size_t n) { return std::string(n, ' '); };
  EXPECT_EQ("{" + sp(6) + "\n\"a\": 1}", strip("{// x y\n\"a\": 1}"));
  EXPECT_EQ("{\r\n  \"a\": 1}", strip("{\r\n  \"a\": 1}"));
  EXPECT_EQ("[1,       2]", strip("[1,/* x */2]"));
  EXPECT_EQ("[1,  \n  \n   2]", strip("[1,/*\n *\n*/ 2]"));
  EXPECT_EQ("1" + sp(5), strip("1 // x"));
  EXPECT_EQ("[1" + sp(4) + "]", strip("[1/**/]"));
  EXPECT_EQ("[1" + sp(5) + "]", strip("[1/***/]"));
  // Comment markers inside strings are kept.
  EXPECT_EQ("[\"//\", \"/* */\"]", strip("[\"//\", \"/* */\"]"));
  EXPECT_EQ("[\"\\\"//\"]", strip("[\"\\\"//\"]"));
  EXPECT_EQ("[\"\\\\\"" + sp(4) + "]", strip("[\"\\\\\"/**/]"));
  // Trailing commas after a value become spaces.
  EXPECT_EQ("[1, 2 ]", strip("[1, 2,]"));
  EXPECT_EQ("{\"a\": 1 }", strip("{\"a\": 1,}"));
  EXPECT_EQ("{\"a\": {} }", strip("{\"a\": {},}"));
  EXPECT_EQ("[\"x\" \n]", strip("[\"x\",\n]"));
  EXPECT_EQ("[1" + sp(9) + "]", strip("[1, /* x */]"));
  EXPECT_EQ("[1      \n]", strip("[1, // x\n]"));
  // Commas that do not follow a value are kept, so the parser rejects them.
  EXPECT_EQ("[,]", strip("[,]"));
  EXPECT_EQ("{,}", strip("{,}"));
  EXPECT_EQ("[1,,]", strip("[1,,]"));
  EXPECT_EQ("{\"a\":,}", strip("{\"a\":,}"));
  // An unterminated block comment is kept, so the parser rejects it.
  EXPECT_EQ("[1] /* x", strip("[1] /* x"));
  EXPECT_EQ("[1] /", strip("[1] /"));
  EXPECT_EQ("[1/*/]", strip("[1/*/]"));
  // Unterminated strings do not read past the end.
  EXPECT_EQ("[\"x\\", strip("[\"x\\"));
  // Other code unit types.
  std::u16string wide = u"[\"\u00e9\u4e2d\", // \u4e2d\n]";
  node::StripJsonComments(wide.data(), wide.size());
  EXPECT_EQ(u"[\"\u00e9\u4e2d\"      \n]", wide);
}

namespace {

// A straightforward one character at a time version of StripJsonComments(),
// to check the optimized one against.
template <typename Char>
void ReferenceStripJsonComments(Char* data, size_t length) {
  size_t pending_comma = length;
  bool after_value = false;
  size_t i = 0;
  while (i < length) {
    const Char c = data[i];
    if (c == '"') {
      pending_comma = length;
      for (i++; i < length && data[i] != '"'; i++) {
        if (data[i] == '\\') i++;
      }
      i++;
      after_value = true;
      continue;
    }
    if (c == '/' && i + 1 < length && data[i + 1] == '/') {
      for (; i < length && data[i] != '\n' && data[i] != '\r'; i++) {
        data[i] = ' ';
      }
      continue;
    }
    if (c == '/' && i + 1 < length && data[i + 1] == '*') {
      size_t end = i + 2;
      while (end + 1 < length && !(data[end] == '*' && data[end + 1] == '/')) {
        end++;
      }
      if (end + 1 >= length) return;
      for (; i < end + 2; i++) {
        if (data[i] != '\n' && data[i] != '\r') data[i] = ' ';
      }
      continue;
    }
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
      i++;
      continue;
    }
    if ((c == ']' || c == '}') && pending_comma != length) {
      data[pending_comma] = ' ';
    }
    pending_comma = (c == ',' && after_value) ? i : length;
    after_value = c != '[' && c != '{' && c != ',' && c != ':';
    i++;
  }
}

// Checks JsonStripStart() for `input`, which strips to `expected`.
template <typename Text>
testing::AssertionResult StripStartWorks(const Text& input,
                                         const Text& expected) {
  const size_t start = node::JsonStripStart(input.data(), input.size());
  if ((start != input.size()) != (input != expected)) {
    return testing::AssertionFailure() << "start " << start;
  }
  if (input == expected) return testing::AssertionSuccess();
  size_t first = 0;
  while (input[first] == expected[first]) first++;
  if (start > first) {
    return testing::AssertionFailure()
           << "start " << start << " after the first change at " << first;
  }
  Text stripped = input;
  node::StripJsonComments(stripped.data(), stripped.size(), start);
  if (stripped != expected) {
    return testing::AssertionFailure() << "stripping from " << start;
  }
  Text copy(input.size(), '?');
  node::StripJsonComments(input.data(), copy.data(), input.size(), start);
  if (copy != expected) {
    return testing::AssertionFailure() << "copying from " << start;
  }
  return testing::AssertionSuccess();
}

// Checks that stripping `input` into a separate buffer gives `expected`.
template <typename Text>
testing::AssertionResult CopyWorks(const Text& input, const Text& expected) {
  Text copy(input.size(), '?');
  const bool changed =
      node::StripJsonComments(input.data(), copy.data(), input.size());
  if (copy != expected) return testing::AssertionFailure() << "copy differs";
  if (changed != (input != expected)) {
    return testing::AssertionFailure() << "changed " << changed;
  }
  return testing::AssertionSuccess();
}

template <typename Char>
void CheckAgainstReference(const std::vector<Char>& alphabet,
                           uint32_t seed,
                           size_t max_length = 100) {
  std::mt19937 random(seed);
  for (int iteration = 0; iteration < 20000; iteration++) {
    const size_t length = random() % max_length;
    std::vector<Char> input(length);
    for (Char& c : input) c = alphabet[random() % alphabet.size()];
    std::vector<Char> expected = input;
    ReferenceStripJsonComments(expected.data(), expected.size());
    std::vector<Char> actual = input;
    const bool changed = node::StripJsonComments(actual.data(), actual.size());
    ASSERT_EQ(expected, actual) << "iteration " << iteration;
    ASSERT_EQ(changed, expected != input) << "iteration " << iteration;
    ASSERT_TRUE(StripStartWorks(input, expected)) << "iteration " << iteration;
    ASSERT_TRUE(CopyWorks(input, expected)) << "iteration " << iteration;
  }
}

}  // namespace

static void CheckMatchesReference() {
  // Structural characters are repeated so that they are common.
  const std::string ascii = "\"\"\\//**,,[]{}::  \n\r\t1a";
  CheckAgainstReference(std::vector<char>(ascii.begin(), ascii.end()), 1);
  std::vector<uint8_t> latin1(ascii.begin(), ascii.end());
  latin1.push_back(0xAF);
  latin1.push_back(0xE9);
  CheckAgainstReference(latin1, 2);
  std::vector<uint16_t> utf16(ascii.begin(), ascii.end());
  // Code units whose low byte is `/`, `"`, `,` or `*`.
  for (uint16_t c : {0x012F, 0x2F22, 0x0122, 0x222C, 0x4E2A}) {
    utf16.push_back(c);
  }
  CheckAgainstReference(utf16, 3);

  // Mostly letters and spaces, so that whole 64-unit blocks can be skipped.
  std::string sparse = ascii + std::string(200, 'a') + std::string(100, ' ');
  CheckAgainstReference(
      std::vector<char>(sparse.begin(), sparse.end()), 4, 400);
  std::vector<uint16_t> sparse16(sparse.begin(), sparse.end());
  sparse16.insert(sparse16.end(), 50, 0x012F);
  CheckAgainstReference(sparse16, 5, 400);

  // Comments, some of them long, among mostly letters and spaces.
  std::string comments = "//////****\n\n\r\"\",,]]}}  \\";
  comments += std::string(150, 'a') + std::string(60, ' ');
  CheckAgainstReference(
      std::vector<char>(comments.begin(), comments.end()), 6, 600);
  std::vector<uint16_t> comments16(comments.begin(), comments.end());
  comments16.insert(comments16.end(), 20, 0x2A2F);
  CheckAgainstReference(comments16, 7, 600);
}

static void CheckLongRuns() {
  // Long strings and comments, so that whole blocks are skipped.
  const std::string filler(100, 'x');
  std::string text = "{\"" + filler + "\\\"" + filler + "\": [1, // " + filler +
                     "\n /* " + filler + "\n" + filler + " */ 2,],}";
  std::string expected = text;
  ReferenceStripJsonComments(expected.data(), expected.size());
  EXPECT_EQ(node::JsonStripStart(expected.data(), expected.size()),
            expected.size());
  EXPECT_TRUE(StripStartWorks(text, expected));
  EXPECT_TRUE(node::StripJsonComments(&text));
  EXPECT_EQ(expected, text);
}

static void CheckAtBlockBoundaries() {
  // Slide each snippet across 64-unit block boundaries, so that its parts
  // fall at the end of one block and the start of the next.
  const std::string a70(70, 'a');
  const std::string a150(150, 'a');
  const std::string long_snippets[] = {
      // Strings that continue into one or more following blocks.
      "\"" + a70 + "\", // c\n ]",
      "\"" + a70 + " , / ] \" , ]",
      "\"" + a150 + "\\\"b\", ]",
      "\"" + a150 + "\", \"" + a70 + "\\\\\" /* c */ ]",
      "\"" + a150 + " // not a comment \",\n ]",
      // An unterminated string.
      "\"" + a150,
      // Comments that continue into one or more following blocks.
      "1, // " + a150 + "\n]",
      "1, /* " + a70 + "\n" + a70 + " */ ]",
      // Comments from an earlier block, with a quote, that end before an
      // escape.
      "1 // " + a70 + " \" ,\n\"\\\\\", ]",
      "1 /* " + a70 + " \" */ \"\\\\\" /* c */, ]",
      // A comma that does not follow a value, after a comment in an earlier
      // block, before an escape.
      "/* c */" + std::string(60, ' ') + ", ] \"\\\\\"",
      "1 /* " + a150 + " */, 2,]",
      "[1, // \" , ] /* \"" + a70 + "\n, \"a\\\"b\", ]",
      "1, /* \" // " + a70 + " \" */ \"x\" /**/ , // " + a70 + "\r ]",
      // Comments that end on a block boundary, wherever it falls.
      "1, /* " + a70 + " **/ ]",
      "1, /*/ " + a70 + " */ ]",
      "[ /* c */ , ] /* " + a70 + " */",
      // Comments with no comma before them in their block, so that the
      // blocks carry them rather than leave them to the slower loop.
      "1 // " + a150 + "\n, 2,]",
      "1 /* " + a150 + " */, 2,]",
      "1 /* " + a150 + "*/, 2,]",
      "1 /* " + a150 + "*/, 2, /* x */ 3,]",
      "1 /*/ " + a70 + " */, 2,]",
      "1 /* " + a70 + " **/, 2,]",
      "1 /* , ] \" " + a150 + " , ] */, 2,]",
      "1 // , ] \" " + a150 + "\r\n, 2,]",
      "1 /* \\ " + a150 + " \\ */, \"\\\"\", ]",
      // Unterminated comments.
      "1, // " + a150,
      "1, /* " + a150 + " *",
      "1, ] /* " + a150,
      "1 /* " + a150 + " *",
      "1 // " + a150,
  };
  std::vector<std::string> all;
  const char* snippets[] = {
      "1,                  ]",
      "1,                  // c\n]",
      "1,                  /* c */ ]",
      "1,                  /* c */ 2]",
      "1,                  \"x\"]",
      "1,                  \"\\\\\"]",
      "\"a\\\\\",            ]",
      "\"a\",  /* \" */      \"b\",]",
      "\"long string that crosses a boundary, with , and / and ]\",]",
      "1, // c ] , \"\n]",
      // A whole block of whitespace after the comma.
      "1,                                                                  "
      "      ]",
      "1,                                                                  "
      "      /* c */ ]",
  };
  all.assign(std::begin(snippets), std::end(snippets));
  all.insert(all.end(), std::begin(long_snippets), std::end(long_snippets));
  for (const std::string& snippet : all) {
    for (size_t pad = 0; pad < 130; pad++) {
      // Trailing whitespace makes room for full blocks after the snippet.
      const std::string text =
          "[" + std::string(pad, ' ') + snippet + std::string(130, ' ');
      std::string expected = text;
      ReferenceStripJsonComments(expected.data(), expected.size());
      std::string actual = text;
      const bool changed = node::StripJsonComments(&actual);
      ASSERT_EQ(expected, actual) << snippet << " pad " << pad;
      ASSERT_EQ(changed, expected != text) << snippet << " pad " << pad;
      ASSERT_TRUE(StripStartWorks(text, expected)) << snippet << " pad " << pad;
      ASSERT_TRUE(CopyWorks(text, expected)) << snippet << " pad " << pad;
      std::vector<uint16_t> wide(text.begin(), text.end());
      std::vector<uint16_t> wide_expected(expected.begin(), expected.end());
      ASSERT_TRUE(CopyWorks(wide, wide_expected)) << snippet << " pad " << pad;
      node::StripJsonComments(wide.data(), wide.size());
      ASSERT_EQ(wide_expected, wide) << snippet << " pad " << pad;
    }
  }
}

// Runs `check` with and without AVX2, where the CPU supports it.
template <typename Check>
void WithAndWithoutAvx2(Check check) {
  const bool previous = node::SetJsonStripAvx2Allowed(true);
  check();
  node::SetJsonStripAvx2Allowed(false);
  check();
  node::SetJsonStripAvx2Allowed(previous);
}

TEST(JSONUtilsTest, StripJsonCommentsMatchesReference) {
  WithAndWithoutAvx2(CheckMatchesReference);
}

TEST(JSONUtilsTest, StripJsonCommentsLongRuns) {
  WithAndWithoutAvx2(CheckLongRuns);
}

TEST(JSONUtilsTest, StripJsonCommentsAtBlockBoundaries) {
  WithAndWithoutAvx2(CheckAtBlockBoundaries);
}
