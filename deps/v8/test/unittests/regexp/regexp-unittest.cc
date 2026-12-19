// Copyright 2021 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.
#include "src/regexp/regexp.h"

#include <array>
#include <atomic>
#include <cstdlib>
#include <memory>
#include <sstream>
#include <vector>

#include "include/v8-context.h"
#include "include/v8-function.h"
#include "include/v8-initialization.h"
#include "include/v8-isolate.h"
#include "include/v8-local-handle.h"
#include "include/v8-regexp.h"
#include "src/api/api-inl.h"
#include "src/ast/ast.h"
#include "src/base/strings.h"
#include "src/codegen/assembler-arch.h"
#include "src/codegen/macro-assembler.h"
#include "src/execution/frames-inl.h"
#include "src/execution/simulator.h"
#include "src/init/v8.h"
#include "src/objects/js-regexp-inl.h"
#include "src/objects/objects-inl.h"
#include "src/regexp/regexp-ast-printer.h"
#include "src/regexp/regexp-bytecode-generator.h"
#include "src/regexp/regexp-bytecodes-inl.h"
#include "src/regexp/regexp-compiler.h"
#include "src/regexp/regexp-interpreter.h"
#include "src/regexp/regexp-macro-assembler-arch.h"
#include "src/regexp/regexp-parser.h"
#include "src/regexp/regexp-stack.h"
#include "src/strings/char-predicates-inl.h"
#include "src/strings/string-stream.h"
#include "src/strings/unicode-inl.h"
#include "src/utils/ostreams.h"
#include "src/zone/zone-list-inl.h"
#include "test/common/flag-utils.h"
#include "test/common/simulator-helper.h"
#include "test/unittests/heap/heap-utils.h"
#include "test/unittests/test-utils.h"

#ifdef V8_INTL_SUPPORT
#include "src/regexp/special-case.h"
#include "unicode/locid.h"
#include "unicode/unistr.h"
#endif

namespace v8 {
namespace internal {
namespace regexp_unittest {

using REB = regexp::Bytecode;

namespace {

regexp::Bytecode GetBytecode(DirectHandle<TrustedByteArray> bytecode_array,
                             int i) {
  return regexp::Bytecodes::FromByte(bytecode_array->get(i));
}

}  // namespace

TEST_F(TestWithNativeContext, ConvertFlagsToString) {
  RunJS("let regexp = new RegExp(/ab+c/ig);");
  DirectHandle<JSRegExp> regexp = RunJS<JSRegExp>("regexp");
  DirectHandle<String> flags = RunJS<String>("regexp.flags");
  DirectHandle<String> converted_flags =
      JSRegExp::StringFromFlags(isolate(), regexp->flags());
  EXPECT_TRUE(String::Equals(isolate(), flags, converted_flags));
}

TEST_F(TestWithNativeContext, ConvertFlagsToStringNoFlags) {
  RunJS("let regexp = new RegExp(/ab+c/);");
  DirectHandle<JSRegExp> regexp = RunJS<JSRegExp>("regexp");
  DirectHandle<String> flags = RunJS<String>("regexp.flags");
  DirectHandle<String> converted_flags =
      JSRegExp::StringFromFlags(isolate(), regexp->flags());
  EXPECT_TRUE(String::Equals(isolate(), flags, converted_flags));
}

TEST_F(TestWithNativeContext, ConvertFlagsToStringAllFlags) {
  RunJS("let regexp = new RegExp(/ab+c/dgimsuy);");
  DirectHandle<JSRegExp> regexp = RunJS<JSRegExp>("regexp");
  DirectHandle<String> flags = RunJS<String>("regexp.flags");
  DirectHandle<String> converted_flags =
      JSRegExp::StringFromFlags(isolate(), regexp->flags());
  EXPECT_TRUE(String::Equals(isolate(), flags, converted_flags));
}

static DirectHandle<RegExpData> CreateRegExpData(Isolate* isolate,
                                                 DirectHandle<String> source) {
  // All IrRegExpData field except original_source are unused for these tests.
  constexpr JSRegExp::Flags flags{};
  constexpr int capture_count = 0;
  constexpr uint32_t backtrack_limit = JSRegExp::kNoBacktrackLimit;
  constexpr uint32_t bit_field = 0;
  return isolate->factory()->NewIrRegExpData(
      source, isolate->factory()->empty_string(), flags, capture_count,
      backtrack_limit, bit_field);
}

using RegExpTest = TestWithIsolate;

static bool CheckParse(const char* input) {
  Isolate* isolate = reinterpret_cast<i::Isolate*>(v8::Isolate::GetCurrent());

  v8::HandleScope scope(v8::Isolate::GetCurrent());
  Zone zone(isolate->allocator(), ZONE_NAME);
  DirectHandle<String> str =
      isolate->factory()->NewStringFromAsciiChecked(input);
  regexp::CompileData result;
  regexp::Flags flags;
  return regexp::Parser::ParseRegExpFromHeapString(isolate, &zone, str, flags,
                                                   &result);
}

static void CheckParseEq(const char* input, const char* expected,
                         bool unicode = false) {
  Isolate* isolate = reinterpret_cast<i::Isolate*>(v8::Isolate::GetCurrent());

  v8::HandleScope scope(v8::Isolate::GetCurrent());
  Zone zone(isolate->allocator(), ZONE_NAME);
  DirectHandle<String> str =
      isolate->factory()->NewStringFromAsciiChecked(input);
  regexp::CompileData result;
  regexp::Flags flags;
  if (unicode) flags |= regexp::Flag::kUnicode;
  CHECK(regexp::Parser::ParseRegExpFromHeapString(isolate, &zone, str, flags,
                                                  &result));
  CHECK_NOT_NULL(result.tree);
  CHECK_EQ(regexp::Error::kNone, result.error);
#ifdef V8_ENABLE_REGEXP_DIAGNOSTICS
  std::ostringstream os;
  regexp::AstNodePrinter printer(os, nullptr, &zone);
  printer.Print(result.tree);
  if (strcmp(expected, os.str().c_str()) != 0) {
    printf("%s | %s\n", expected, os.str().c_str());
  }
  CHECK_EQ(0, strcmp(expected, os.str().c_str()));
#endif
}

static bool CheckSimple(const char* input) {
  Isolate* isolate = reinterpret_cast<i::Isolate*>(v8::Isolate::GetCurrent());

  v8::HandleScope scope(v8::Isolate::GetCurrent());
  Zone zone(isolate->allocator(), ZONE_NAME);
  DirectHandle<String> str =
      isolate->factory()->NewStringFromAsciiChecked(input);
  regexp::CompileData result;
  CHECK(regexp::Parser::ParseRegExpFromHeapString(isolate, &zone, str, {},
                                                  &result));
  CHECK_NOT_NULL(result.tree);
  CHECK_EQ(regexp::Error::kNone, result.error);
  return result.simple;
}

struct MinMaxPair {
  int min_match;
  int max_match;
};

static MinMaxPair CheckMinMaxMatch(const char* input) {
  Isolate* isolate = reinterpret_cast<i::Isolate*>(v8::Isolate::GetCurrent());

  v8::HandleScope scope(v8::Isolate::GetCurrent());
  Zone zone(isolate->allocator(), ZONE_NAME);
  DirectHandle<String> str =
      isolate->factory()->NewStringFromAsciiChecked(input);
  regexp::CompileData result;
  CHECK(regexp::Parser::ParseRegExpFromHeapString(isolate, &zone, str, {},
                                                  &result));
  CHECK_NOT_NULL(result.tree);
  CHECK_EQ(regexp::Error::kNone, result.error);
  int min_match = result.tree->min_match();
  int max_match = result.tree->max_match();
  MinMaxPair pair = {min_match, max_match};
  return pair;
}

#define CHECK_PARSE_ERROR(input) CHECK(!CheckParse(input))
#define CHECK_SIMPLE(input, simple) CHECK_EQ(simple, CheckSimple(input));
#define CHECK_MIN_MAX(input, min, max)            \
  {                                               \
    MinMaxPair min_max = CheckMinMaxMatch(input); \
    CHECK_EQ(min, min_max.min_match);             \
    CHECK_EQ(max, min_max.max_match);             \
  }

TEST_F(RegExpTest, Parser) {
  CHECK_PARSE_ERROR("?");

  CheckParseEq("abc", "'abc'");
  CheckParseEq("", "%");
  CheckParseEq("abc|def", "(| 'abc' 'def')");
  CheckParseEq("abc|def|ghi", "(| 'abc' 'def' 'ghi')");
  CheckParseEq("^xxx$", "(: @^i 'xxx' @$i)");
  CheckParseEq("ab\\b\\d\\bcd", "(: 'ab' @b [0-9] @b 'cd')");
  CheckParseEq("\\w|\\d", "(| [0-9 A-Z _ a-z] [0-9])");
  CheckParseEq("a*", "(# 0 - g 'a')");
  CheckParseEq("a*?", "(# 0 - n 'a')");
  CheckParseEq("abc+", "(: 'ab' (# 1 - g 'c'))");
  CheckParseEq("abc+?", "(: 'ab' (# 1 - n 'c'))");
  CheckParseEq("xyz?", "(: 'xy' (# 0 1 g 'z'))");
  CheckParseEq("xyz??", "(: 'xy' (# 0 1 n 'z'))");
  CheckParseEq("xyz{0,1}", "(: 'xy' (# 0 1 g 'z'))");
  CheckParseEq("xyz{0,1}?", "(: 'xy' (# 0 1 n 'z'))");
  CheckParseEq("xyz{93}", "(: 'xy' (# 93 93 g 'z'))");
  CheckParseEq("xyz{93}?", "(: 'xy' (# 93 93 n 'z'))");
  CheckParseEq("xyz{1,32}", "(: 'xy' (# 1 32 g 'z'))");
  CheckParseEq("xyz{1,32}?", "(: 'xy' (# 1 32 n 'z'))");
  CheckParseEq("xyz{1,}", "(: 'xy' (# 1 - g 'z'))");
  CheckParseEq("xyz{1,}?", "(: 'xy' (# 1 - n 'z'))");
  CheckParseEq("a\\fb\\nc\\rd\\te\\vf", "'a\\x0cb\\x0ac\\x0dd\\x09e\\x0bf'");
  CheckParseEq("a\\nb\\bc", "(: 'a\\x0ab' @b 'c')");
  CheckParseEq("(?:foo)", "(?: 'foo')");
  CheckParseEq("(?: foo )", "(?: ' foo ')");
  CheckParseEq("(foo|bar|baz)", "(^ (| 'foo' 'bar' 'baz'))");
  CheckParseEq("foo|(bar|baz)|quux", "(| 'foo' (^ (| 'bar' 'baz')) 'quux')");
  CheckParseEq("foo(?=bar)baz", "(: 'foo' (-> + 'bar') 'baz')");
  CheckParseEq("foo(?!bar)baz", "(: 'foo' (-> - 'bar') 'baz')");
  CheckParseEq("foo(?<=bar)baz", "(: 'foo' (<- + 'bar') 'baz')");
  CheckParseEq("foo(?<!bar)baz", "(: 'foo' (<- - 'bar') 'baz')");
  CheckParseEq("()", "(^ %)");
  CheckParseEq("(?=)", "(-> + %)");
  CheckParseEq("[]", "^[\\x00-\\u{10ffff}]");  // Doesn't compile on windows
  CheckParseEq("[^]", "[\\x00-\\u{10ffff}]");  // \uffff isn't in codepage 1252
  CheckParseEq("[x]", "[x]");
  CheckParseEq("[xyz]", "[x y z]");
  CheckParseEq("[a-zA-Z0-9]", "[a-z A-Z 0-9]");
  CheckParseEq("[-123]", "[- 1 2 3]");
  CheckParseEq("[^123]", "^[1 2 3]");
  CheckParseEq("]", "']'");
  CheckParseEq("}", "'}'");
  CheckParseEq("[a-b-c]", "[a-b - c]");
  CheckParseEq("[\\d]", "[0-9]");
  CheckParseEq("[x\\dz]", "[x 0-9 z]");
  CheckParseEq("[\\d-z]", "[0-9 - z]");
  CheckParseEq("[\\d-\\d]", "[0-9 0-9 -]");
  CheckParseEq("[z-\\d]", "[0-9 z -]");
  // Control character outside character class.
  CheckParseEq("\\cj\\cJ\\ci\\cI\\ck\\cK", "'\\x0a\\x0a\\x09\\x09\\x0b\\x0b'");
  CheckParseEq("\\c!", "'\\c!'");
  CheckParseEq("\\c_", "'\\c_'");
  CheckParseEq("\\c~", "'\\c~'");
  CheckParseEq("\\c1", "'\\c1'");
  // Control character inside character class.
  CheckParseEq("[\\c!]", "[\\ c !]");
  CheckParseEq("[\\c_]", "[\\x1f]");
  CheckParseEq("[\\c~]", "[\\ c ~]");
  CheckParseEq("[\\ca]", "[\\x01]");
  CheckParseEq("[\\cz]", "[\\x1a]");
  CheckParseEq("[\\cA]", "[\\x01]");
  CheckParseEq("[\\cZ]", "[\\x1a]");
  CheckParseEq("[\\c1]", "[\\x11]");

  CheckParseEq("[a\\]c]", "[a ] c]");
  CheckParseEq("\\[\\]\\{\\}\\(\\)\\%\\^\\#\\ ", "'[]{}()%^# '");
  CheckParseEq("[\\[\\]\\{\\}\\(\\)\\%\\^\\#\\ ]", "[[ ] { } ( ) % ^ #  ]");
  CheckParseEq("\\0", "'\\x00'");
  CheckParseEq("\\8", "'8'");
  CheckParseEq("\\9", "'9'");
  CheckParseEq("\\11", "'\\x09'");
  CheckParseEq("\\11a", "'\\x09a'");
  CheckParseEq("\\011", "'\\x09'");
  CheckParseEq("\\00011", "'\\x0011'");
  CheckParseEq("\\118", "'\\x098'");
  CheckParseEq("\\111", "'I'");
  CheckParseEq("\\1111", "'I1'");
  CheckParseEq("(x)(x)(x)\\1", "(: (^ 'x') (^ 'x') (^ 'x') (<- 1))");
  CheckParseEq("(x)(x)(x)\\2", "(: (^ 'x') (^ 'x') (^ 'x') (<- 2))");
  CheckParseEq("(x)(x)(x)\\3", "(: (^ 'x') (^ 'x') (^ 'x') (<- 3))");
  CheckParseEq("(x)(x)(x)\\4", "(: (^ 'x') (^ 'x') (^ 'x') '\\x04')");
  CheckParseEq("(x)(x)(x)\\1*",
               "(: (^ 'x') (^ 'x') (^ 'x')"
               " (# 0 - g (<- 1)))");
  CheckParseEq("(x)(x)(x)\\2*",
               "(: (^ 'x') (^ 'x') (^ 'x')"
               " (# 0 - g (<- 2)))");
  CheckParseEq("(x)(x)(x)\\3*",
               "(: (^ 'x') (^ 'x') (^ 'x')"
               " (# 0 - g (<- 3)))");
  CheckParseEq("(x)(x)(x)\\4*",
               "(: (^ 'x') (^ 'x') (^ 'x')"
               " (# 0 - g '\\x04'))");
  CheckParseEq("(x)(x)(x)(x)(x)(x)(x)(x)(x)(x)\\10",
               "(: (^ 'x') (^ 'x') (^ 'x') (^ 'x') (^ 'x') (^ 'x')"
               " (^ 'x') (^ 'x') (^ 'x') (^ 'x') (<- 10))");
  CheckParseEq("(x)(x)(x)(x)(x)(x)(x)(x)(x)(x)\\11",
               "(: (^ 'x') (^ 'x') (^ 'x') (^ 'x') (^ 'x') (^ 'x')"
               " (^ 'x') (^ 'x') (^ 'x') (^ 'x') '\\x09')");
  CheckParseEq("(a)\\1", "(: (^ 'a') (<- 1))");
  CheckParseEq("(a\\1)", "(^ 'a')");
  CheckParseEq("(\\1a)", "(^ 'a')");
  CheckParseEq("(\\2)(\\1)", "(: (^ (<- 2)) (^ (<- 1)))");
  CheckParseEq("(?=a)?a", "'a'");
  CheckParseEq("(?=a){0,10}a", "'a'");
  CheckParseEq("(?=a){1,10}a", "(: (-> + 'a') 'a')");
  CheckParseEq("(?=a){9,10}a", "(: (-> + 'a') 'a')");
  CheckParseEq("(?!a)?a", "'a'");
  CheckParseEq("\\1(a)", "(: (<- 1) (^ 'a'))");
  CheckParseEq("(?!(a))\\1", "(: (-> - (^ 'a')) (<- 1))");
  CheckParseEq("(?!\\1(a\\1)\\1)\\1",
               "(: (-> - (: (<- 1) (^ 'a') (<- 1))) (<- 1))");
  CheckParseEq("\\1\\2(a(?:\\1(b\\1\\2))\\2)\\1",
               "(: (<- 1) (<- 2) (^ (: 'a' (?: (^ 'b')) (<- 2))) (<- 1))");
  CheckParseEq("\\1\\2(a(?<=\\1(b\\1\\2))\\2)\\1",
               "(: (<- 1) (<- 2) (^ (: 'a' (<- + (^ 'b')) (<- 2))) (<- 1))");
  CheckParseEq("[\\0]", "[\\x00]");
  CheckParseEq("[\\11]", "[\\x09]");
  CheckParseEq("[\\11a]", "[\\x09 a]");
  CheckParseEq("[\\011]", "[\\x09]");
  CheckParseEq("[\\00011]", "[\\x00 1 1]");
  CheckParseEq("[\\118]", "[\\x09 8]");
  CheckParseEq("[\\111]", "[I]");
  CheckParseEq("[\\1111]", "[I 1]");
  CheckParseEq("\\x34", "'\x34'");
  CheckParseEq("\\x60", "'\x60'");
  CheckParseEq("\\x3z", "'x3z'");
  CheckParseEq("\\c", "'\\c'");
  CheckParseEq("\\u0034", "'\x34'");
  CheckParseEq("\\u003z", "'u003z'");
  CheckParseEq("foo[z]*", "(: 'foo' (# 0 - g [z]))");
  CheckParseEq("^^^$$$\\b\\b\\b\\b", "(: @^i @^i @^i @$i @$i @$i @b @b @b @b)");
  CheckParseEq("\\b\\b\\b\\b\\B\\B\\B\\B\\b\\b\\b\\b",
               "(: @b @b @b @b @B @B @B @B @b @b @b @b)");
  CheckParseEq("\\b\\B\\b", "(: @b @B @b)");

  // Lookarounds are not simple Assertions and must not be merged.
  CheckParseEq("(?=a)(?=a)", "(: (-> + 'a') (-> + 'a'))");

  // Unicode regexps
  CheckParseEq("\\u{12345}", "'\\ud808\\udf45'", true);
  CheckParseEq("\\u{12345}\\u{23456}", "(! '\\ud808\\udf45' '\\ud84d\\udc56')",
               true);
  CheckParseEq("\\u{12345}|\\u{23456}", "(| '\\ud808\\udf45' '\\ud84d\\udc56')",
               true);
  CheckParseEq("\\u{12345}{3}", "(# 3 3 g '\\ud808\\udf45')", true);
  CheckParseEq("\\u{12345}*", "(# 0 - g '\\ud808\\udf45')", true);

  CheckParseEq("\\ud808\\udf45*", "(# 0 - g '\\ud808\\udf45')", true);
  CheckParseEq("[\\ud808\\udf45-\\ud809\\udccc]", "[\\u{012345}-\\u{0124cc}]",
               true);

  CHECK_SIMPLE("", false);
  CHECK_SIMPLE("a", true);
  CHECK_SIMPLE("a|b", false);
  CHECK_SIMPLE("a\\n", false);
  CHECK_SIMPLE("^a", false);
  CHECK_SIMPLE("a$", false);
  CHECK_SIMPLE("a\\b!", false);
  CHECK_SIMPLE("a\\Bb", false);
  CHECK_SIMPLE("a*", false);
  CHECK_SIMPLE("a*?", false);
  CHECK_SIMPLE("a?", false);
  CHECK_SIMPLE("a??", false);
  CHECK_SIMPLE("a{0,1}?", false);
  CHECK_SIMPLE("a{1,1}?", false);
  CHECK_SIMPLE("a{1,2}?", false);
  CHECK_SIMPLE("a+?", false);
  CHECK_SIMPLE("(a)", false);
  CHECK_SIMPLE("(a)\\1", false);
  CHECK_SIMPLE("(\\1a)", false);
  CHECK_SIMPLE("\\1(a)", false);
  CHECK_SIMPLE("a\\s", false);
  CHECK_SIMPLE("a\\S", false);
  CHECK_SIMPLE("a\\d", false);
  CHECK_SIMPLE("a\\D", false);
  CHECK_SIMPLE("a\\w", false);
  CHECK_SIMPLE("a\\W", false);
  CHECK_SIMPLE("a.", false);
  CHECK_SIMPLE("a\\q", false);
  CHECK_SIMPLE("a[a]", false);
  CHECK_SIMPLE("a[^a]", false);
  CHECK_SIMPLE("a[a-z]", false);
  CHECK_SIMPLE("a[\\q]", false);
  CHECK_SIMPLE("a(?:b)", false);
  CHECK_SIMPLE("a(?=b)", false);
  CHECK_SIMPLE("a(?!b)", false);
  CHECK_SIMPLE("\\x60", false);
  CHECK_SIMPLE("\\u0060", false);
  CHECK_SIMPLE("\\cA", false);
  CHECK_SIMPLE("\\q", false);
  CHECK_SIMPLE("\\1112", false);
  CHECK_SIMPLE("\\0", false);
  CHECK_SIMPLE("(a)\\1", false);
  CHECK_SIMPLE("(?=a)?a", false);
  CHECK_SIMPLE("(?!a)?a\\1", false);
  CHECK_SIMPLE("(?:(?=a))a\\1", false);

  CheckParseEq("a{}", "'a{}'");
  CheckParseEq("a{,}", "'a{,}'");
  CheckParseEq("a{", "'a{'");
  CheckParseEq("a{z}", "'a{z}'");
  CheckParseEq("a{1z}", "'a{1z}'");
  CheckParseEq("a{12z}", "'a{12z}'");
  CheckParseEq("a{12,", "'a{12,'");
  CheckParseEq("a{12,3b", "'a{12,3b'");
  CheckParseEq("{}", "'{}'");
  CheckParseEq("{,}", "'{,}'");
  CheckParseEq("{", "'{'");
  CheckParseEq("{z}", "'{z}'");
  CheckParseEq("{1z}", "'{1z}'");
  CheckParseEq("{12z}", "'{12z}'");
  CheckParseEq("{12,", "'{12,'");
  CheckParseEq("{12,3b", "'{12,3b'");

  CHECK_MIN_MAX("a", 1, 1);
  CHECK_MIN_MAX("abc", 3, 3);
  CHECK_MIN_MAX("a[bc]d", 3, 3);
  CHECK_MIN_MAX("a|bc", 1, 2);
  CHECK_MIN_MAX("ab|c", 1, 2);
  CHECK_MIN_MAX("a||bc", 0, 2);
  CHECK_MIN_MAX("|", 0, 0);
  CHECK_MIN_MAX("(?:ab)", 2, 2);
  CHECK_MIN_MAX("(?:ab|cde)", 2, 3);
  CHECK_MIN_MAX("(?:ab)|cde", 2, 3);
  CHECK_MIN_MAX("(ab)", 2, 2);
  CHECK_MIN_MAX("(ab|cde)", 2, 3);
  CHECK_MIN_MAX("(ab)\\1", 2, regexp::Tree::kInfinity);
  CHECK_MIN_MAX("(ab|cde)\\1", 2, regexp::Tree::kInfinity);
  CHECK_MIN_MAX("(?:ab)?", 0, 2);
  CHECK_MIN_MAX("(?:ab)*", 0, regexp::Tree::kInfinity);
  CHECK_MIN_MAX("(?:ab)+", 2, regexp::Tree::kInfinity);
  CHECK_MIN_MAX("a?", 0, 1);
  CHECK_MIN_MAX("a*", 0, regexp::Tree::kInfinity);
  CHECK_MIN_MAX("a+", 1, regexp::Tree::kInfinity);
  CHECK_MIN_MAX("a??", 0, 1);
  CHECK_MIN_MAX("a*?", 0, regexp::Tree::kInfinity);
  CHECK_MIN_MAX("a+?", 1, regexp::Tree::kInfinity);
  CHECK_MIN_MAX("(?:a?)?", 0, 1);
  CHECK_MIN_MAX("(?:a*)?", 0, regexp::Tree::kInfinity);
  CHECK_MIN_MAX("(?:a+)?", 0, regexp::Tree::kInfinity);
  CHECK_MIN_MAX("(?:a?)+", 0, regexp::Tree::kInfinity);
  CHECK_MIN_MAX("(?:a*)+", 0, regexp::Tree::kInfinity);
  CHECK_MIN_MAX("(?:a+)+", 1, regexp::Tree::kInfinity);
  CHECK_MIN_MAX("(?:a?)*", 0, regexp::Tree::kInfinity);
  CHECK_MIN_MAX("(?:a*)*", 0, regexp::Tree::kInfinity);
  CHECK_MIN_MAX("(?:a+)*", 0, regexp::Tree::kInfinity);
  CHECK_MIN_MAX("a{0}", 0, 0);
  CHECK_MIN_MAX("(?:a+){0}", 0, 0);
  CHECK_MIN_MAX("(?:a+){0,0}", 0, 0);
  CHECK_MIN_MAX("a*b", 1, regexp::Tree::kInfinity);
  CHECK_MIN_MAX("a+b", 2, regexp::Tree::kInfinity);
  CHECK_MIN_MAX("a*b|c", 1, regexp::Tree::kInfinity);
  CHECK_MIN_MAX("a+b|c", 1, regexp::Tree::kInfinity);
  CHECK_MIN_MAX("(?:a{5,1000000}){3,1000000}", 15, regexp::Tree::kInfinity);
  CHECK_MIN_MAX("(?:ab){4,7}", 8, 14);
  CHECK_MIN_MAX("a\\bc", 2, 2);
  CHECK_MIN_MAX("a\\Bc", 2, 2);
  CHECK_MIN_MAX("a\\sc", 3, 3);
  CHECK_MIN_MAX("a\\Sc", 3, 3);
  CHECK_MIN_MAX("a(?=b)c", 2, 2);
  CHECK_MIN_MAX("a(?=bbb|bb)c", 2, 2);
  CHECK_MIN_MAX("a(?!bbb|bb)c", 2, 2);

  CheckParseEq("(?<a>x)(?<b>x)(?<c>x)\\k<a>",
               "(: (^ 'x') (^ 'x') (^ 'x') (<- 1))", true);
  CheckParseEq("(?<a>x)(?<b>x)(?<c>x)\\k<b>",
               "(: (^ 'x') (^ 'x') (^ 'x') (<- 2))", true);
  CheckParseEq("(?<a>x)(?<b>x)(?<c>x)\\k<c>",
               "(: (^ 'x') (^ 'x') (^ 'x') (<- 3))", true);
  CheckParseEq("(?<a>a)\\k<a>", "(: (^ 'a') (<- 1))", true);
  CheckParseEq("(?<a>a\\k<a>)", "(^ 'a')", true);
  CheckParseEq("(?<a>\\k<a>a)", "(^ 'a')", true);
  CheckParseEq("(?<a>\\k<b>)(?<b>\\k<a>)", "(: (^ (<- 2)) (^ (<- 1)))", true);
  CheckParseEq("\\k<a>(?<a>a)", "(: (<- 1) (^ 'a'))", true);

  CheckParseEq("(?<\\u{03C0}>a)", "(^ 'a')", true);
  CheckParseEq("(?<\\u03C0>a)", "(^ 'a')", true);
}

TEST_F(RegExpTest, ParserRegression) {
  CheckParseEq("[A-Z$-][x]", "(! [A-Z $ -] [x])");
  CheckParseEq("a{3,4*}", "(: 'a{3,' (# 0 - g '4') '}')");
  CheckParseEq("{", "'{'");
  CheckParseEq("a|", "(| 'a' %)");
}

static void ExpectError(const char* input, const char* expected,
                        bool unicode = false) {
  Isolate* isolate = reinterpret_cast<i::Isolate*>(v8::Isolate::GetCurrent());

  v8::HandleScope scope(v8::Isolate::GetCurrent());
  Zone zone(isolate->allocator(), ZONE_NAME);
  DirectHandle<String> str =
      isolate->factory()->NewStringFromAsciiChecked(input);
  regexp::CompileData result;
  regexp::Flags flags;
  if (unicode) flags |= regexp::Flag::kUnicode;
  CHECK(!regexp::Parser::ParseRegExpFromHeapString(isolate, &zone, str, flags,
                                                   &result));
  CHECK_NULL(result.tree);
  CHECK_NE(regexp::Error::kNone, result.error);
  CHECK_EQ(0, strcmp(expected, ErrorString(result.error)));
}

TEST_F(RegExpTest, Errors) {
  const char* kEndBackslash = "\\ at end of pattern";
  ExpectError("\\", kEndBackslash);
  const char* kUnterminatedGroup = "Unterminated group";
  ExpectError("(foo", kUnterminatedGroup);
  const char* kInvalidGroup = "Invalid group";
  ExpectError("(?", kInvalidGroup);
  const char* kUnterminatedCharacterClass = "Unterminated character class";
  ExpectError("[", kUnterminatedCharacterClass);
  ExpectError("[a-", kUnterminatedCharacterClass);
  const char* kNothingToRepeat = "Nothing to repeat";
  ExpectError("*", kNothingToRepeat);
  ExpectError("?", kNothingToRepeat);
  ExpectError("+", kNothingToRepeat);
  ExpectError("{1}", kNothingToRepeat);
  ExpectError("{1,2}", kNothingToRepeat);
  ExpectError("{1,}", kNothingToRepeat);

  // Check that we don't allow more than kMaxCapture captures
  const int kMaxCaptures = 1 << 16;  // Must match regexp::Parser::kMaxCaptures.
  const char* kTooManyCaptures = "Too many captures";
  std::ostringstream os;
  for (int i = 0; i <= kMaxCaptures; i++) {
    os << "()";
  }
  ExpectError(os.str().c_str(), kTooManyCaptures);

  const char* kInvalidCaptureName = "Invalid capture group name";
  ExpectError("(?<>.)", kInvalidCaptureName, true);
  ExpectError("(?<1>.)", kInvalidCaptureName, true);
  ExpectError("(?<_%>.)", kInvalidCaptureName, true);
  ExpectError("\\k<a", kInvalidCaptureName, true);
  const char* kDuplicateCaptureName = "Duplicate capture group name";
  ExpectError("(?<a>.)(?<a>.)", kDuplicateCaptureName, true);
  const char* kInvalidUnicodeEscape = "Invalid Unicode escape";
  ExpectError("(?<\\u{FISK}", kInvalidUnicodeEscape, true);
  const char* kInvalidCaptureReferenced = "Invalid named capture referenced";
  ExpectError("\\k<a>", kInvalidCaptureReferenced, true);
  ExpectError("(?<b>)\\k<a>", kInvalidCaptureReferenced, true);
  const char* kInvalidNamedReference = "Invalid named reference";
  ExpectError("\\ka", kInvalidNamedReference, true);
}

static bool IsDigit(base::uc32 c) { return ('0' <= c && c <= '9'); }

static bool NotDigit(base::uc32 c) { return !IsDigit(c); }

static bool NotWhiteSpaceNorLineTermiantor(base::uc32 c) {
  return !IsWhiteSpaceOrLineTerminator(c);
}

static bool NotWord(base::uc32 c) { return !IsRegExpWord(c); }

static bool NotLineTerminator(base::uc32 c) {
  return !unibrow::IsLineTerminator(c);
}

static void TestCharacterClassEscapes(regexp::StandardCharacterSet c,
                                      bool(pred)(base::uc32 c)) {
  Zone zone(
      reinterpret_cast<i::Isolate*>(v8::Isolate::GetCurrent())->allocator(),
      ZONE_NAME);
  ZoneList<regexp::CharacterRange>* ranges =
      zone.New<ZoneList<regexp::CharacterRange>>(2, &zone);
  regexp::CharacterRange::AddClassEscape(c, ranges, false, &zone);
  for (base::uc32 i = 0; i < (1 << 16); i++) {
    bool in_class = false;
    for (int j = 0; !in_class && j < ranges->length(); j++) {
      regexp::CharacterRange& range = ranges->at(j);
      in_class = (range.from() <= i && i <= range.to());
    }
    CHECK_EQ(pred(i), in_class);
  }
}

TEST_F(RegExpTest, CharacterClassEscapes) {
  TestCharacterClassEscapes(regexp::StandardCharacterSet::kNotLineTerminator,
                            NotLineTerminator);
  TestCharacterClassEscapes(regexp::StandardCharacterSet::kDigit, IsDigit);
  TestCharacterClassEscapes(regexp::StandardCharacterSet::kNotDigit, NotDigit);
  TestCharacterClassEscapes(regexp::StandardCharacterSet::kWhitespace,
                            IsWhiteSpaceOrLineTerminator);
  TestCharacterClassEscapes(regexp::StandardCharacterSet::kNotWhitespace,
                            NotWhiteSpaceNorLineTermiantor);
  TestCharacterClassEscapes(regexp::StandardCharacterSet::kWord, IsRegExpWord);
  TestCharacterClassEscapes(regexp::StandardCharacterSet::kNotWord, NotWord);
}

static regexp::Node* Compile(const char* input, bool multiline, bool unicode,
                             bool is_one_byte, Zone* zone) {
  Isolate* isolate = reinterpret_cast<i::Isolate*>(v8::Isolate::GetCurrent());
  DirectHandle<String> str =
      isolate->factory()->NewStringFromAsciiChecked(input);
  regexp::CompileData compile_data;
  compile_data.compilation_target = regexp::CompilationTarget::kNative;
  regexp::Flags flags;
  if (multiline) flags |= regexp::Flag::kMultiline;
  if (unicode) flags |= regexp::Flag::kUnicode;
  if (!regexp::Parser::ParseRegExpFromHeapString(isolate, zone, str, flags,
                                                 &compile_data)) {
    return nullptr;
  }
  DirectHandle<String> pattern =
      isolate->factory()->NewStringFromUtf8(input).ToHandleChecked();
  DirectHandle<String> sample_subject =
      isolate->factory()->NewStringFromUtf8("").ToHandleChecked();
  DirectHandle<IrRegExpData> re_data =
      TrustedCast<IrRegExpData>(isolate->factory()->NewIrRegExpData(
          pattern, pattern, JSRegExp::AsJSRegExpFlags(flags),
          compile_data.capture_count, JSRegExp::kNoBacktrackLimit, 0));

  RegExp::CompileForTesting(isolate, zone, &compile_data, flags, pattern,
                            sample_subject, re_data, is_one_byte);
  return compile_data.node;
}

static void Execute(const char* input, bool multiline, bool unicode,
                    bool is_one_byte, bool dot_output = false) {
  v8::HandleScope scope(v8::Isolate::GetCurrent());
  Zone zone(
      reinterpret_cast<i::Isolate*>(v8::Isolate::GetCurrent())->allocator(),
      ZONE_NAME);
  regexp::Node* node = Compile(input, multiline, unicode, is_one_byte, &zone);
  USE(node);
#ifdef DEBUG
  if (dot_output) RegExp::DotPrintForTesting(input, node);
#endif  // DEBUG
}

// Test of debug-only syntax.
#ifdef DEBUG

TEST_F(RegExpTest, ParsePossessiveRepetition) {
  bool old_flag_value = v8_flags.regexp_possessive_quantifier;

  // Enable possessive quantifier syntax.
  v8_flags.regexp_possessive_quantifier.Set(true);

  CheckParseEq("a*+", "(# 0 - p 'a')");
  CheckParseEq("a++", "(# 1 - p 'a')");
  CheckParseEq("a?+", "(# 0 1 p 'a')");
  CheckParseEq("a{10,20}+", "(# 10 20 p 'a')");
  CheckParseEq("za{10,20}+b", "(: 'z' (# 10 20 p 'a') 'b')");

  // Disable possessive quantifier syntax.
  v8_flags.regexp_possessive_quantifier.Set(false);

  CHECK_PARSE_ERROR("a*+");
  CHECK_PARSE_ERROR("a++");
  CHECK_PARSE_ERROR("a?+");
  CHECK_PARSE_ERROR("a{10,20}+");
  CHECK_PARSE_ERROR("a{10,20}+b");

  v8_flags.regexp_possessive_quantifier.Set(old_flag_value);
}

#endif

// Tests of interpreter.

#if V8_TARGET_ARCH_IA32
using ArchRegExpMacroAssembler = regexp::RegExpMacroAssemblerIA32;
#elif V8_TARGET_ARCH_X64
using ArchRegExpMacroAssembler = regexp::RegExpMacroAssemblerX64;
#elif V8_TARGET_ARCH_ARM
using ArchRegExpMacroAssembler = regexp::RegExpMacroAssemblerARM;
#elif V8_TARGET_ARCH_ARM64
using ArchRegExpMacroAssembler = regexp::RegExpMacroAssemblerARM64;
#elif V8_TARGET_ARCH_S390X
using ArchRegExpMacroAssembler = regexp::RegExpMacroAssemblerS390;
#elif V8_TARGET_ARCH_PPC64
using ArchRegExpMacroAssembler = regexp::RegExpMacroAssemblerPPC;
#elif V8_TARGET_ARCH_MIPS64
using ArchRegExpMacroAssembler = regexp::RegExpMacroAssemblerMIPS;
#elif V8_TARGET_ARCH_LOONG64
using ArchRegExpMacroAssembler = regexp::RegExpMacroAssemblerLOONG64;
#elif V8_TARGET_ARCH_RISCV64
using ArchRegExpMacroAssembler = regexp::RegExpMacroAssemblerRISCV;
#elif V8_TARGET_ARCH_RISCV32
using ArchRegExpMacroAssembler = regexp::RegExpMacroAssemblerRISCV;
#endif

class ContextInitializer {
 public:
  ContextInitializer()
      : scope_(v8::Isolate::GetCurrent()),
        env_(v8::Context::New(v8::Isolate::GetCurrent())) {
    env_->Enter();
  }
  ~ContextInitializer() { env_->Exit(); }

 private:
  v8::HandleScope scope_;
  v8::Local<v8::Context> env_;
};

// Create new JSRegExp object with only necessary fields (for this tests)
// initialized.
static DirectHandle<JSRegExp> CreateJSRegExp(DirectHandle<String> source,
                                             DirectHandle<Code> code,
                                             bool is_unicode = false) {
  Isolate* isolate = reinterpret_cast<i::Isolate*>(v8::Isolate::GetCurrent());
  Factory* factory = isolate->factory();
  DirectHandle<JSFunction> constructor = isolate->regexp_function();
  DirectHandle<JSRegExp> regexp =
      Cast<JSRegExp>(factory->NewJSObject(constructor));
  regexp->set_flags(Smi::FromInt(0));

  factory->SetRegExpIrregexpData(regexp, source, source, {}, 0,
                                 JSRegExp::kNoBacktrackLimit, true);
  Tagged<IrRegExpData> data = TrustedCast<IrRegExpData>(regexp->data(isolate));
  const bool is_latin1 = !is_unicode;
  data->set_code(is_latin1, *code);

  return regexp;
}

static ArchRegExpMacroAssembler::Result Execute(
    Tagged<JSRegExp> regexp, Tagged<String> input, int start_offset,
    Address input_start, Address input_end, int* captures) {
  // For testing, we don't bother to pass in the `captures` size. This is okay
  // as long as the caller knows what they're doing, and avoids having the
  // engine write OOB or exiting a global execution loop early.
  static constexpr int kCapturesSize = 0;
  return static_cast<regexp::NativeRegExpMacroAssembler::Result>(
      regexp::NativeRegExpMacroAssembler::ExecuteForTesting(
          input, start_offset, reinterpret_cast<uint8_t*>(input_start),
          reinterpret_cast<uint8_t*>(input_end), captures, kCapturesSize,
          reinterpret_cast<i::Isolate*>(v8::Isolate::GetCurrent()), regexp));
}

TEST_F(RegExpTest, MacroAssemblerNativeSuccess) {
  ContextInitializer initializer;
  Factory* factory = i_isolate()->factory();
  Zone zone(i_isolate()->allocator(), ZONE_NAME);

  ArchRegExpMacroAssembler m(i_isolate(), &zone,
                             regexp::NativeRegExpMacroAssembler::LATIN1, 4);

  m.Succeed();

  DirectHandle<String> source = factory->NewStringFromStaticChars("");
  DirectHandle<Object> code_object =
      m.GetCode(CreateRegExpData(i_isolate(), source), {});
  DirectHandle<Code> code = TrustedCast<Code>(code_object);
  DirectHandle<JSRegExp> regexp = CreateJSRegExp(source, code);

  int captures[4] = {42, 37, 87, 117};
  DirectHandle<String> input = factory->NewStringFromStaticChars("foofoo");
  DirectHandle<SeqOneByteString> seq_input = Cast<SeqOneByteString>(input);
  Address start_adr = seq_input->GetCharsAddress();

  regexp::NativeRegExpMacroAssembler::Result result = Execute(
      *regexp, *input, 0, start_adr, start_adr + seq_input->length(), captures);

  CHECK_EQ(regexp::NativeRegExpMacroAssembler::SUCCESS, result);
  CHECK_EQ(-1, captures[0]);
  CHECK_EQ(-1, captures[1]);
  CHECK_EQ(-1, captures[2]);
  CHECK_EQ(-1, captures[3]);
}

TEST_F(RegExpTest, MacroAssemblerNativeSimple) {
  ContextInitializer initializer;
  Factory* factory = i_isolate()->factory();
  Zone zone(i_isolate()->allocator(), ZONE_NAME);

  ArchRegExpMacroAssembler m(i_isolate(), &zone,
                             regexp::NativeRegExpMacroAssembler::LATIN1, 4);

  Label fail, backtrack;
  m.PushBacktrack(&fail);
  m.CheckNotAtStart(0, nullptr);
  m.LoadCurrentCharacter(2, nullptr);
  m.CheckNotCharacter('o', nullptr);
  m.LoadCurrentCharacter(1, nullptr, false);
  m.CheckNotCharacter('o', nullptr);
  m.LoadCurrentCharacter(0, nullptr, false);
  m.CheckNotCharacter('f', nullptr);
  m.WriteCurrentPositionToRegister(0, 0);
  m.WriteCurrentPositionToRegister(1, 3);
  m.AdvanceCurrentPosition(3);
  m.PushBacktrack(&backtrack);
  m.Succeed();
  m.BindJumpTarget(&backtrack);
  m.Backtrack();
  m.BindJumpTarget(&fail);
  m.Fail();

  DirectHandle<String> source = factory->NewStringFromStaticChars("^foo");
  DirectHandle<Object> code_object =
      m.GetCode(CreateRegExpData(i_isolate(), source), {});
  DirectHandle<Code> code = TrustedCast<Code>(code_object);
  DirectHandle<JSRegExp> regexp = CreateJSRegExp(source, code);

  int captures[4] = {42, 37, 87, 117};
  DirectHandle<String> input = factory->NewStringFromStaticChars("foofoo");
  DirectHandle<SeqOneByteString> seq_input = Cast<SeqOneByteString>(input);
  Address start_adr = seq_input->GetCharsAddress();

  regexp::NativeRegExpMacroAssembler::Result result = Execute(
      *regexp, *input, 0, start_adr, start_adr + input->length(), captures);

  CHECK_EQ(regexp::NativeRegExpMacroAssembler::SUCCESS, result);
  CHECK_EQ(0, captures[0]);
  CHECK_EQ(3, captures[1]);
  CHECK_EQ(-1, captures[2]);
  CHECK_EQ(-1, captures[3]);

  input = factory->NewStringFromStaticChars("barbarbar");
  seq_input = Cast<SeqOneByteString>(input);
  start_adr = seq_input->GetCharsAddress();

  result = Execute(*regexp, *input, 0, start_adr, start_adr + input->length(),
                   captures);

  CHECK_EQ(regexp::NativeRegExpMacroAssembler::FAILURE, result);
}

TEST_F(RegExpTest, MacroAssemblerNativeSimpleUC16) {
  ContextInitializer initializer;
  Factory* factory = i_isolate()->factory();
  Zone zone(i_isolate()->allocator(), ZONE_NAME);

  ArchRegExpMacroAssembler m(i_isolate(), &zone,
                             regexp::NativeRegExpMacroAssembler::UC16, 4);

  Label fail, backtrack;
  m.PushBacktrack(&fail);
  m.CheckNotAtStart(0, nullptr);
  m.LoadCurrentCharacter(2, nullptr);
  m.CheckNotCharacter('o', nullptr);
  m.LoadCurrentCharacter(1, nullptr, false);
  m.CheckNotCharacter('o', nullptr);
  m.LoadCurrentCharacter(0, nullptr, false);
  m.CheckNotCharacter('f', nullptr);
  m.WriteCurrentPositionToRegister(0, 0);
  m.WriteCurrentPositionToRegister(1, 3);
  m.AdvanceCurrentPosition(3);
  m.PushBacktrack(&backtrack);
  m.Succeed();
  m.BindJumpTarget(&backtrack);
  m.Backtrack();
  m.BindJumpTarget(&fail);
  m.Fail();

  DirectHandle<String> source = factory->NewStringFromStaticChars("^foo");
  DirectHandle<Object> code_object =
      m.GetCode(CreateRegExpData(i_isolate(), source), {});
  DirectHandle<Code> code = TrustedCast<Code>(code_object);
  DirectHandle<JSRegExp> regexp = CreateJSRegExp(source, code, true);

  int captures[4] = {42, 37, 87, 117};
  const base::uc16 input_data[6] = {'f', 'o', 'o',
                                    'f', 'o', static_cast<base::uc16>(0x2603)};
  DirectHandle<String> input =
      factory
          ->NewStringFromTwoByte(base::Vector<const base::uc16>(input_data, 6))
          .ToHandleChecked();
  DirectHandle<SeqTwoByteString> seq_input = Cast<SeqTwoByteString>(input);
  Address start_adr = seq_input->GetCharsAddress();

  regexp::NativeRegExpMacroAssembler::Result result = Execute(
      *regexp, *input, 0, start_adr, start_adr + input->length(), captures);

  CHECK_EQ(regexp::NativeRegExpMacroAssembler::SUCCESS, result);
  CHECK_EQ(0, captures[0]);
  CHECK_EQ(3, captures[1]);
  CHECK_EQ(-1, captures[2]);
  CHECK_EQ(-1, captures[3]);

  const base::uc16 input_data2[9] = {
      'b', 'a', 'r', 'b', 'a', 'r', 'b', 'a', static_cast<base::uc16>(0x2603)};
  input =
      factory
          ->NewStringFromTwoByte(base::Vector<const base::uc16>(input_data2, 9))
          .ToHandleChecked();
  seq_input = Cast<SeqTwoByteString>(input);
  start_adr = seq_input->GetCharsAddress();

  result = Execute(*regexp, *input, 0, start_adr,
                   start_adr + input->length() * 2, captures);

  CHECK_EQ(regexp::NativeRegExpMacroAssembler::FAILURE, result);
}

TEST_F(RegExpTest, MacroAssemblerNativeBacktrack) {
  ContextInitializer initializer;
  Factory* factory = i_isolate()->factory();
  Zone zone(i_isolate()->allocator(), ZONE_NAME);

  ArchRegExpMacroAssembler m(i_isolate(), &zone,
                             regexp::NativeRegExpMacroAssembler::LATIN1, 0);

  Label fail;
  Label backtrack;
  m.LoadCurrentCharacter(10, &fail);
  m.Succeed();
  m.BindJumpTarget(&fail);
  m.PushBacktrack(&backtrack);
  m.LoadCurrentCharacter(10, nullptr);
  m.Succeed();
  m.BindJumpTarget(&backtrack);
  m.Fail();

  DirectHandle<String> source = factory->NewStringFromStaticChars("..........");
  DirectHandle<Object> code_object =
      m.GetCode(CreateRegExpData(i_isolate(), source), {});
  DirectHandle<Code> code = TrustedCast<Code>(code_object);
  DirectHandle<JSRegExp> regexp = CreateJSRegExp(source, code);

  DirectHandle<String> input = factory->NewStringFromStaticChars("foofoo");
  DirectHandle<SeqOneByteString> seq_input = Cast<SeqOneByteString>(input);
  Address start_adr = seq_input->GetCharsAddress();

  regexp::NativeRegExpMacroAssembler::Result result = Execute(
      *regexp, *input, 0, start_adr, start_adr + input->length(), nullptr);

  CHECK_EQ(regexp::NativeRegExpMacroAssembler::FAILURE, result);
}

// A power-of-two mask compared against zero or against itself tests a single
// bit of the loaded characters; arm64 folds each such check into tbz/tbnz.
// Cover c == 0 and c == mask for both checks, with an explicit label and with
// the implicit backtrack target, and bits above 7 through multi-character
// loads. Every exit records itself in register 2 so the test can tell which
// check fired.
TEST_F(RegExpTest, MacroAssemblerNativeCheckCharacterAfterAndSingleBit) {
  ContextInitializer initializer;
  Factory* factory = i_isolate()->factory();
  Zone zone(i_isolate()->allocator(), ZONE_NAME);

  ArchRegExpMacroAssembler m(i_isolate(), &zone,
                             regexp::NativeRegExpMacroAssembler::LATIN1, 4);

  constexpr int kMatched = 1;
  constexpr int kLabel = 2;
  constexpr int kBacktrack = 3;

  Label on_label, on_backtrack;
  m.PushBacktrack(&on_backtrack);
  // All four characters as one word: bit 31 is bit 7 of the last character.
  m.LoadCurrentCharacter(0, nullptr, true, 4);
  m.CheckCharacterAfterAnd(0x80000000u, 0x80000000u, &on_label);
  // Two characters as a half-word: bit 15 is bit 7 of the second character.
  m.LoadCurrentCharacter(0, nullptr, false, 2);
  m.CheckNotCharacterAfterAnd(0, 0x8000, nullptr);
  // Single characters.
  m.LoadCurrentCharacter(0, nullptr, false);
  m.CheckNotCharacterAfterAnd(0, 0x80, nullptr);
  m.CheckNotCharacterAfterAnd(0x01, 0x01, &on_label);
  m.LoadCurrentCharacter(1, nullptr, false);
  m.CheckCharacterAfterAnd(0, 0x40, nullptr);
  m.CheckCharacterAfterAnd(0x20, 0x20, &on_label);
  m.WriteCurrentPositionToRegister(0, 0);
  m.WriteCurrentPositionToRegister(1, 4);
  m.WriteCurrentPositionToRegister(2, kMatched);
  m.Succeed();
  m.Bind(&on_label);
  m.WriteCurrentPositionToRegister(2, kLabel);
  m.Succeed();
  m.BindJumpTarget(&on_backtrack);
  m.WriteCurrentPositionToRegister(2, kBacktrack);
  m.Succeed();

  DirectHandle<String> source = factory->NewStringFromStaticChars("....");
  DirectHandle<Object> code_object =
      m.GetCode(CreateRegExpData(i_isolate(), source), {});
  DirectHandle<Code> code = TrustedCast<Code>(code_object);
  DirectHandle<JSRegExp> regexp = CreateJSRegExp(source, code);

  struct {
    const char* input;
    int exit;
  } cases[] = {
      // 'a' (0x61) has bit 7 clear and bit 0 set, 'B' (0x42) has bit 6 set and
      // bit 5 clear, and no character has bit 7 set.
      {"aBcD", kMatched},
      {"aBc\xC4", kLabel},  // Bit 31 of the word set.
      {"a\xC2"
       "cD",
       kBacktrack},  // Bit 15 of the half-word set.
      {"\xE1"
       "BcD",
       kBacktrack},      // Bit 7 of the first character set.
      {"bBcD", kLabel},  // Bit 0 of the first character clear.
      {"a\x02"
       "cD",
       kBacktrack},      // Bit 6 of the second character clear.
      {"abcD", kLabel},  // Bit 5 of the second character set.
  };
  for (const auto& c : cases) {
    DirectHandle<String> input =
        factory->NewStringFromOneByte(base::OneByteVector(c.input))
            .ToHandleChecked();
    DirectHandle<SeqOneByteString> seq_input = Cast<SeqOneByteString>(input);
    Address start_adr = seq_input->GetCharsAddress();

    int captures[4] = {42, 37, 87, 117};
    regexp::NativeRegExpMacroAssembler::Result result = Execute(
        *regexp, *input, 0, start_adr, start_adr + input->length(), captures);

    CHECK_EQ(regexp::NativeRegExpMacroAssembler::SUCCESS, result);
    CHECK_EQ(c.exit, captures[2]);
    CHECK_EQ(c.exit == kMatched ? 0 : -1, captures[0]);
    CHECK_EQ(c.exit == kMatched ? 4 : -1, captures[1]);
    CHECK_EQ(-1, captures[3]);
  }
}

TEST_F(RegExpTest, MacroAssemblerNativeBackReferenceLATIN1) {
  ContextInitializer initializer;
  Factory* factory = i_isolate()->factory();
  Zone zone(i_isolate()->allocator(), ZONE_NAME);

  ArchRegExpMacroAssembler m(i_isolate(), &zone,
                             regexp::NativeRegExpMacroAssembler::LATIN1, 4);

  m.WriteCurrentPositionToRegister(0, 0);
  m.AdvanceCurrentPosition(2);
  m.WriteCurrentPositionToRegister(1, 0);
  Label nomatch;
  m.CheckNotBackReference(0, false, &nomatch);
  m.Fail();
  m.Bind(&nomatch);
  m.AdvanceCurrentPosition(2);
  Label missing_match;
  m.CheckNotBackReference(0, false, &missing_match);
  m.WriteCurrentPositionToRegister(2, 0);
  m.Succeed();
  m.Bind(&missing_match);
  m.Fail();

  DirectHandle<String> source = factory->NewStringFromStaticChars("^(..)..\1");
  DirectHandle<Object> code_object =
      m.GetCode(CreateRegExpData(i_isolate(), source), {});
  DirectHandle<Code> code = TrustedCast<Code>(code_object);
  DirectHandle<JSRegExp> regexp = CreateJSRegExp(source, code);

  DirectHandle<String> input = factory->NewStringFromStaticChars("fooofo");
  DirectHandle<SeqOneByteString> seq_input = Cast<SeqOneByteString>(input);
  Address start_adr = seq_input->GetCharsAddress();

  int output[4];
  regexp::NativeRegExpMacroAssembler::Result result = Execute(
      *regexp, *input, 0, start_adr, start_adr + input->length(), output);

  CHECK_EQ(regexp::NativeRegExpMacroAssembler::SUCCESS, result);
  CHECK_EQ(0, output[0]);
  CHECK_EQ(2, output[1]);
  CHECK_EQ(6, output[2]);
  CHECK_EQ(-1, output[3]);
}

TEST_F(RegExpTest, MacroAssemblerNativeBackReferenceUC16) {
  ContextInitializer initializer;
  Factory* factory = i_isolate()->factory();
  Zone zone(i_isolate()->allocator(), ZONE_NAME);

  ArchRegExpMacroAssembler m(i_isolate(), &zone,
                             regexp::NativeRegExpMacroAssembler::UC16, 4);

  m.WriteCurrentPositionToRegister(0, 0);
  m.AdvanceCurrentPosition(2);
  m.WriteCurrentPositionToRegister(1, 0);
  Label nomatch;
  m.CheckNotBackReference(0, false, &nomatch);
  m.Fail();
  m.Bind(&nomatch);
  m.AdvanceCurrentPosition(2);
  Label missing_match;
  m.CheckNotBackReference(0, false, &missing_match);
  m.WriteCurrentPositionToRegister(2, 0);
  m.Succeed();
  m.Bind(&missing_match);
  m.Fail();

  DirectHandle<String> source = factory->NewStringFromStaticChars("^(..)..\1");
  DirectHandle<Object> code_object =
      m.GetCode(CreateRegExpData(i_isolate(), source), {});
  DirectHandle<Code> code = TrustedCast<Code>(code_object);
  DirectHandle<JSRegExp> regexp = CreateJSRegExp(source, code, true);

  const base::uc16 input_data[6] = {'f', 0x2028, 'o', 'o', 'f', 0x2028};
  DirectHandle<String> input =
      factory
          ->NewStringFromTwoByte(base::Vector<const base::uc16>(input_data, 6))
          .ToHandleChecked();
  DirectHandle<SeqTwoByteString> seq_input = Cast<SeqTwoByteString>(input);
  Address start_adr = seq_input->GetCharsAddress();

  int output[4];
  regexp::NativeRegExpMacroAssembler::Result result = Execute(
      *regexp, *input, 0, start_adr, start_adr + input->length() * 2, output);

  CHECK_EQ(regexp::NativeRegExpMacroAssembler::SUCCESS, result);
  CHECK_EQ(0, output[0]);
  CHECK_EQ(2, output[1]);
  CHECK_EQ(6, output[2]);
  CHECK_EQ(-1, output[3]);
}

TEST_F(RegExpTest, MacroAssemblernativeAtStart) {
  ContextInitializer initializer;
  Factory* factory = i_isolate()->factory();
  Zone zone(i_isolate()->allocator(), ZONE_NAME);

  ArchRegExpMacroAssembler m(i_isolate(), &zone,
                             regexp::NativeRegExpMacroAssembler::LATIN1, 0);

  Label not_at_start, newline, fail;
  m.CheckNotAtStart(0, &not_at_start);
  // Check that prevchar = '\n' and current = 'f'.
  m.CheckCharacter('\n', &newline);
  m.BindJumpTarget(&fail);
  m.Fail();
  m.Bind(&newline);
  m.LoadCurrentCharacter(0, &fail);
  m.CheckNotCharacter('f', &fail);
  m.Succeed();

  m.Bind(&not_at_start);
  // Check that prevchar = 'o' and current = 'b'.
  Label prevo;
  m.CheckCharacter('o', &prevo);
  m.Fail();
  m.Bind(&prevo);
  m.LoadCurrentCharacter(0, &fail);
  m.CheckNotCharacter('b', &fail);
  m.Succeed();

  DirectHandle<String> source = factory->NewStringFromStaticChars("(^f|ob)");
  DirectHandle<Object> code_object =
      m.GetCode(CreateRegExpData(i_isolate(), source), {});
  DirectHandle<Code> code = TrustedCast<Code>(code_object);
  DirectHandle<JSRegExp> regexp = CreateJSRegExp(source, code);

  DirectHandle<String> input = factory->NewStringFromStaticChars("foobar");
  DirectHandle<SeqOneByteString> seq_input = Cast<SeqOneByteString>(input);
  Address start_adr = seq_input->GetCharsAddress();

  regexp::NativeRegExpMacroAssembler::Result result = Execute(
      *regexp, *input, 0, start_adr, start_adr + input->length(), nullptr);

  CHECK_EQ(regexp::NativeRegExpMacroAssembler::SUCCESS, result);

  result = Execute(*regexp, *input, 3, start_adr + 3,
                   start_adr + input->length(), nullptr);

  CHECK_EQ(regexp::NativeRegExpMacroAssembler::SUCCESS, result);
}

// Other 64-bit ports expect a sign-extended start_offset, and 32-bit ports
// cannot pass it as a uint64_t.
#if V8_TARGET_ARCH_X64 || V8_TARGET_ARCH_ARM64
TEST_F(RegExpTest, MacroAssemblerNativeStartOffsetUpperBits) {
  if (v8_flags.jitless) return;
  ContextInitializer initializer;
  Factory* factory = i_isolate()->factory();
  Zone zone(i_isolate()->allocator(), ZONE_NAME);

  // The 32-bit int start_offset argument is passed in the same register as a
  // uint64_t, and its upper 32 bits are unspecified.
  using RegexpMatcherDirtyStartOffsetSig = int(
      Address input_string, uint64_t start_offset, const uint8_t* input_start,
      const uint8_t* input_end, int* output, int output_size, int call_origin,
      Isolate* isolate, Address regexp_data);

  // Use a slice starting at index 1 ("foobar") so input_start[-1] is 'X'
  // (readable in-bounds of the SeqOneByteString, and != '\n').
  DirectHandle<String> input = factory->NewStringFromStaticChars("Xfoobar");
  DirectHandle<SeqOneByteString> seq_input = Cast<SeqOneByteString>(input);
  DirectHandle<String> source = factory->NewStringFromStaticChars("");

  auto execute_dirty = [&](DirectHandle<Code> code,
                           DirectHandle<JSRegExp> regexp,
                           uint64_t raw_start_offset, int byte_offset) {
    DisallowGarbageCollection no_gc;
    Tagged<IrRegExpData> regexp_data =
        TrustedCast<IrRegExpData>(regexp->data(i_isolate()));
    const uint8_t* chars =
        reinterpret_cast<const uint8_t*>(seq_input->GetCharsAddress());
    const uint8_t* input_start = chars + 1 + byte_offset;
    const uint8_t* input_end = chars + 7;
    auto fn = GeneratedCode<RegexpMatcherDirtyStartOffsetSig>::FromCode(
        i_isolate(), *code);
    return static_cast<regexp::NativeRegExpMacroAssembler::Result>(
        fn.CallSandboxed(input->ptr(), raw_start_offset, input_start, input_end,
                         nullptr, 0, RegExp::CallOrigin::kFromRuntime,
                         i_isolate(), regexp_data.ptr()));
  };

  // Case 1: start_offset == 0.
  // Verify negative CheckPosition(-1) detects OOB before input_start,
  // CheckNotAtStart(0) recognizes start-of-string, and the prologue sets
  // current_character to '\n' instead of reading OOB at input_start[-1].
  {
    ArchRegExpMacroAssembler m(i_isolate(), &zone,
                               regexp::NativeRegExpMacroAssembler::LATIN1, 0);
    Label outside_input, fail;
    m.CheckPosition(-1, &outside_input);
    m.GoTo(&fail);
    m.Bind(&outside_input);
    m.CheckNotAtStart(0, &fail);
    m.CheckNotCharacter('\n', &fail);
    m.LoadCurrentCharacter(0, &fail);
    m.CheckNotCharacter('f', &fail);
    m.Succeed();
    m.BindJumpTarget(&fail);
    m.Fail();

    DirectHandle<Code> code =
        TrustedCast<Code>(m.GetCode(CreateRegExpData(i_isolate(), source), {}));
    DirectHandle<JSRegExp> regexp = CreateJSRegExp(source, code);

    EXPECT_EQ(regexp::NativeRegExpMacroAssembler::SUCCESS,
              execute_dirty(code, regexp, 0, 0));
    EXPECT_EQ(regexp::NativeRegExpMacroAssembler::SUCCESS,
              execute_dirty(code, regexp, uint64_t{1} << 32, 0));
    EXPECT_EQ(regexp::NativeRegExpMacroAssembler::SUCCESS,
              execute_dirty(code, regexp, uint64_t{0xdeadbeef} << 32, 0));
  }

  // Case 2: start_offset == 3.
  // Verify negative CheckPosition(-4) detects OOB before input_start and
  // CheckAtStart(-3) recognizes start-of-string.
  {
    ArchRegExpMacroAssembler m(i_isolate(), &zone,
                               regexp::NativeRegExpMacroAssembler::LATIN1, 0);
    Label outside_input, at_start, fail;
    m.CheckNotCharacter('o', &fail);
    m.CheckPosition(-4, &outside_input);
    m.GoTo(&fail);
    m.Bind(&outside_input);
    m.CheckAtStart(-3, &at_start);
    m.GoTo(&fail);
    m.Bind(&at_start);
    m.LoadCurrentCharacter(0, &fail);
    m.CheckNotCharacter('b', &fail);
    m.Succeed();
    m.BindJumpTarget(&fail);
    m.Fail();

    DirectHandle<Code> code =
        TrustedCast<Code>(m.GetCode(CreateRegExpData(i_isolate(), source), {}));
    DirectHandle<JSRegExp> regexp = CreateJSRegExp(source, code);

    EXPECT_EQ(regexp::NativeRegExpMacroAssembler::SUCCESS,
              execute_dirty(code, regexp, 3, 3));
    EXPECT_EQ(regexp::NativeRegExpMacroAssembler::SUCCESS,
              execute_dirty(code, regexp, (uint64_t{1} << 32) | 3, 3));
  }
}
#endif  // V8_TARGET_ARCH_X64 || V8_TARGET_ARCH_ARM64

TEST_F(RegExpTest, MacroAssemblerNativeBackRefNoCase) {
  ContextInitializer initializer;
  Factory* factory = i_isolate()->factory();
  Zone zone(i_isolate()->allocator(), ZONE_NAME);

  ArchRegExpMacroAssembler m(i_isolate(), &zone,
                             regexp::NativeRegExpMacroAssembler::LATIN1, 4);

  Label fail, succ;

  m.WriteCurrentPositionToRegister(0, 0);
  m.WriteCurrentPositionToRegister(2, 0);
  m.AdvanceCurrentPosition(3);
  m.WriteCurrentPositionToRegister(3, 0);
  m.CheckNotBackReferenceIgnoreCase(2, false, false, &fail);  // Match "AbC".
  m.CheckNotBackReferenceIgnoreCase(2, false, false, &fail);  // Match "ABC".
  Label expected_fail;
  m.CheckNotBackReferenceIgnoreCase(2, false, false, &expected_fail);
  m.BindJumpTarget(&fail);
  m.Fail();

  m.Bind(&expected_fail);
  m.AdvanceCurrentPosition(3);  // Skip "xYz"
  m.CheckNotBackReferenceIgnoreCase(2, false, false, &succ);
  m.Fail();

  m.Bind(&succ);
  m.WriteCurrentPositionToRegister(1, 0);
  m.Succeed();

  DirectHandle<String> source =
      factory->NewStringFromStaticChars("^(abc)\1\1(?!\1)...(?!\1)");
  DirectHandle<Object> code_object =
      m.GetCode(CreateRegExpData(i_isolate(), source), {});
  DirectHandle<Code> code = TrustedCast<Code>(code_object);
  DirectHandle<JSRegExp> regexp = CreateJSRegExp(source, code);

  DirectHandle<String> input =
      factory->NewStringFromStaticChars("aBcAbCABCxYzab");
  DirectHandle<SeqOneByteString> seq_input = Cast<SeqOneByteString>(input);
  Address start_adr = seq_input->GetCharsAddress();

  int output[4];
  regexp::NativeRegExpMacroAssembler::Result result = Execute(
      *regexp, *input, 0, start_adr, start_adr + input->length(), output);

  CHECK_EQ(regexp::NativeRegExpMacroAssembler::SUCCESS, result);
  CHECK_EQ(0, output[0]);
  CHECK_EQ(12, output[1]);
  CHECK_EQ(0, output[2]);
  CHECK_EQ(3, output[3]);
}

TEST_F(RegExpTest, MacroAssemblerNativeRegisters) {
  ContextInitializer initializer;
  Factory* factory = i_isolate()->factory();
  Zone zone(i_isolate()->allocator(), ZONE_NAME);

  ArchRegExpMacroAssembler m(i_isolate(), &zone,
                             regexp::NativeRegExpMacroAssembler::LATIN1, 6);

  base::uc16 foo_chars[3] = {'f', 'o', 'o'};
  base::Vector<const base::uc16> foo(foo_chars, 3);

  enum registers { out1, out2, out3, out4, out5, out6, sp, loop_cnt };
  Label fail;
  Label backtrack;
  m.WriteCurrentPositionToRegister(out1, 0);  // Output: [0]
  m.PushRegister(
      out1, regexp::RegExpMacroAssembler::StackCheckFlag::kNoStackLimitCheck);
  m.PushBacktrack(&backtrack);
  m.WriteStackPointerToRegister(sp);
  // Fill stack and registers
  m.AdvanceCurrentPosition(2);
  m.WriteCurrentPositionToRegister(out1, 0);
  m.PushRegister(
      out1, regexp::RegExpMacroAssembler::StackCheckFlag::kNoStackLimitCheck);
  m.PushBacktrack(&fail);
  // Drop backtrack stack frames.
  m.ReadStackPointerFromRegister(sp);
  // And take the first backtrack (to &backtrack)
  m.Backtrack();

  m.PushCurrentPosition();
  m.AdvanceCurrentPosition(2);
  m.PopCurrentPosition();

  m.BindJumpTarget(&backtrack);
  m.PopRegister(out1);
  m.ReadCurrentPositionFromRegister(out1);
  m.AdvanceCurrentPosition(3);
  m.WriteCurrentPositionToRegister(out2, 0);  // [0,3]

  Label loop;
  m.SetRegister(loop_cnt, 0);  // loop counter
  m.Bind(&loop);
  m.AdvanceRegister(loop_cnt, 1);
  m.AdvanceCurrentPosition(1);
  m.IfRegisterLT(loop_cnt, 3, &loop);
  m.WriteCurrentPositionToRegister(out3, 0);  // [0,3,6]

  Label loop2;
  m.SetRegister(loop_cnt, 2);  // loop counter
  m.Bind(&loop2);
  m.AdvanceRegister(loop_cnt, -1);
  m.AdvanceCurrentPosition(1);
  m.IfRegisterGE(loop_cnt, 0, &loop2);
  m.WriteCurrentPositionToRegister(out4, 0);  // [0,3,6,9]

  Label loop3;
  Label exit_loop3;
  m.PushRegister(
      out4, regexp::RegExpMacroAssembler::StackCheckFlag::kNoStackLimitCheck);
  m.PushRegister(
      out4, regexp::RegExpMacroAssembler::StackCheckFlag::kNoStackLimitCheck);
  m.ReadCurrentPositionFromRegister(out3);
  m.Bind(&loop3);
  m.AdvanceCurrentPosition(1);
  m.CheckFixedLengthLoop(&exit_loop3);
  m.GoTo(&loop3);
  m.Bind(&exit_loop3);
  m.PopCurrentPosition();
  m.WriteCurrentPositionToRegister(out5, 0);  // [0,3,6,9,9,-1]

  m.Succeed();

  m.BindJumpTarget(&fail);
  m.Fail();

  DirectHandle<String> source =
      factory->NewStringFromStaticChars("<loop test>");
  DirectHandle<Object> code_object =
      m.GetCode(CreateRegExpData(i_isolate(), source), {});
  DirectHandle<Code> code = TrustedCast<Code>(code_object);
  DirectHandle<JSRegExp> regexp = CreateJSRegExp(source, code);

  // String long enough for test (content doesn't matter).
  DirectHandle<String> input =
      factory->NewStringFromStaticChars("foofoofoofoofoo");
  DirectHandle<SeqOneByteString> seq_input = Cast<SeqOneByteString>(input);
  Address start_adr = seq_input->GetCharsAddress();

  int output[6];
  regexp::NativeRegExpMacroAssembler::Result result = Execute(
      *regexp, *input, 0, start_adr, start_adr + input->length(), output);

  CHECK_EQ(regexp::NativeRegExpMacroAssembler::SUCCESS, result);
  CHECK_EQ(0, output[0]);
  CHECK_EQ(3, output[1]);
  CHECK_EQ(6, output[2]);
  CHECK_EQ(9, output[3]);
  CHECK_EQ(9, output[4]);
  CHECK_EQ(-1, output[5]);
}

TEST_F(RegExpTest, MacroAssemblerStackOverflow) {
  ContextInitializer initializer;
  Factory* factory = i_isolate()->factory();
  Zone zone(i_isolate()->allocator(), ZONE_NAME);

  ArchRegExpMacroAssembler m(i_isolate(), &zone,
                             regexp::NativeRegExpMacroAssembler::LATIN1, 0);

  Label loop;
  m.Bind(&loop);
  m.PushBacktrack(&loop);
  m.GoTo(&loop);

  DirectHandle<String> source =
      factory->NewStringFromStaticChars("<stack overflow test>");
  DirectHandle<Object> code_object =
      m.GetCode(CreateRegExpData(i_isolate(), source), {});
  DirectHandle<Code> code = TrustedCast<Code>(code_object);
  DirectHandle<JSRegExp> regexp = CreateJSRegExp(source, code);

  // String long enough for test (content doesn't matter).
  DirectHandle<String> input = factory->NewStringFromStaticChars("dummy");
  DirectHandle<SeqOneByteString> seq_input = Cast<SeqOneByteString>(input);
  Address start_adr = seq_input->GetCharsAddress();

  regexp::NativeRegExpMacroAssembler::Result result = Execute(
      *regexp, *input, 0, start_adr, start_adr + input->length(), nullptr);

  CHECK_EQ(regexp::NativeRegExpMacroAssembler::EXCEPTION, result);
  CHECK(isolate()->has_exception());
  isolate()->clear_exception();
}

TEST_F(RegExpTest, MacroAssemblerNativeLotsOfRegisters) {
  ContextInitializer initializer;
  Factory* factory = i_isolate()->factory();
  Zone zone(i_isolate()->allocator(), ZONE_NAME);

  ArchRegExpMacroAssembler m(i_isolate(), &zone,
                             regexp::NativeRegExpMacroAssembler::LATIN1, 2);

  // At least 2048, to ensure the allocated space for registers
  // span one full page.
  const int large_number = 8000;
  m.WriteCurrentPositionToRegister(large_number, 42);
  m.WriteCurrentPositionToRegister(0, 0);
  m.WriteCurrentPositionToRegister(1, 1);
  Label done;
  m.CheckNotBackReference(0, false, &done);  // Performs a system-stack push.
  m.Bind(&done);
  m.PushRegister(
      large_number,
      regexp::RegExpMacroAssembler::StackCheckFlag::kNoStackLimitCheck);
  m.PopRegister(1);
  m.Succeed();

  DirectHandle<String> source =
      factory->NewStringFromStaticChars("<huge register space test>");
  DirectHandle<Object> code_object =
      m.GetCode(CreateRegExpData(i_isolate(), source), {});
  DirectHandle<Code> code = TrustedCast<Code>(code_object);
  DirectHandle<JSRegExp> regexp = CreateJSRegExp(source, code);

  // String long enough for test (content doesn't matter).
  DirectHandle<String> input = factory->NewStringFromStaticChars("sample text");
  DirectHandle<SeqOneByteString> seq_input = Cast<SeqOneByteString>(input);
  Address start_adr = seq_input->GetCharsAddress();

  int captures[2];
  regexp::NativeRegExpMacroAssembler::Result result = Execute(
      *regexp, *input, 0, start_adr, start_adr + input->length(), captures);

  CHECK_EQ(regexp::NativeRegExpMacroAssembler::SUCCESS, result);
  CHECK_EQ(0, captures[0]);
  CHECK_EQ(42, captures[1]);

  isolate()->clear_exception();
}

TEST_F(RegExpTest, MacroAssembler) {
  Zone zone(i_isolate()->allocator(), ZONE_NAME);
  regexp::BytecodeGenerator m(i_isolate(), &zone,
                              regexp::RegExpMacroAssembler::LATIN1);
  // ^f(o)o.
  Label start, fail, backtrack;

  m.SetRegister(4, 42);
  m.PushRegister(
      4, regexp::RegExpMacroAssembler::StackCheckFlag::kNoStackLimitCheck);
  m.AdvanceRegister(4, 42);
  m.GoTo(&start);
  m.Fail();
  m.Bind(&start);
  m.PushBacktrack(&fail);
  m.CheckNotAtStart(0, nullptr);
  m.LoadCurrentCharacter(0, nullptr);
  m.CheckNotCharacter('f', nullptr);
  m.LoadCurrentCharacter(1, nullptr);
  m.CheckNotCharacter('o', nullptr);
  m.LoadCurrentCharacter(2, nullptr);
  m.CheckNotCharacter('o', nullptr);
  m.WriteCurrentPositionToRegister(0, 0);
  m.WriteCurrentPositionToRegister(1, 3);
  m.WriteCurrentPositionToRegister(2, 1);
  m.WriteCurrentPositionToRegister(3, 2);
  m.AdvanceCurrentPosition(3);
  m.PushBacktrack(&backtrack);
  m.Succeed();
  m.BindJumpTarget(&backtrack);
  m.ClearRegisters(2, 3);
  m.Backtrack();
  m.BindJumpTarget(&fail);
  m.PopRegister(0);
  m.Fail();

  Factory* factory = i_isolate()->factory();
  HandleScope scope(i_isolate());

  DirectHandle<String> source = factory->NewStringFromStaticChars("^f(o)o");
  DirectHandle<TrustedByteArray> array = TrustedCast<TrustedByteArray>(
      m.GetCode(CreateRegExpData(i_isolate(), source), {}));
  int captures[5];
  std::memset(captures, 0, sizeof(captures));

  const base::uc16 str1[] = {'f', 'o', 'o', 'b', 'a', 'r'};
  DirectHandle<String> f1_16 =
      factory->NewStringFromTwoByte(base::Vector<const base::uc16>(str1, 6))
          .ToHandleChecked();

  {
    Tagged<TrustedByteArray> array_unhandlified = *array;
    Tagged<String> subject_unhandlified = *f1_16;
    CHECK_EQ(regexp::IrregexpInterpreter::SUCCESS,
             regexp::IrregexpInterpreter::MatchInternal(
                 isolate(), &array_unhandlified, &subject_unhandlified,
                 captures, 5, 5, 0, RegExp::CallOrigin::kFromRuntime,
                 JSRegExp::kNoBacktrackLimit));
    CHECK_EQ(0, captures[0]);
    CHECK_EQ(3, captures[1]);
    CHECK_EQ(1, captures[2]);
    CHECK_EQ(2, captures[3]);
    CHECK_EQ(84, captures[4]);
  }

  const base::uc16 str2[] = {'b', 'a', 'r', 'f', 'o', 'o'};
  DirectHandle<String> f2_16 =
      factory->NewStringFromTwoByte(base::Vector<const base::uc16>(str2, 6))
          .ToHandleChecked();

  {
    Tagged<TrustedByteArray> array_unhandlified = *array;
    Tagged<String> subject_unhandlified = *f2_16;
    std::memset(captures, 0, sizeof(captures));
    CHECK_EQ(regexp::IrregexpInterpreter::FAILURE,
             regexp::IrregexpInterpreter::MatchInternal(
                 isolate(), &array_unhandlified, &subject_unhandlified,
                 captures, 5, 5, 0, RegExp::CallOrigin::kFromRuntime,
                 JSRegExp::kNoBacktrackLimit));
    // Failed matches don't alter output registers.
    CHECK_EQ(0, captures[0]);
    CHECK_EQ(0, captures[1]);
    CHECK_EQ(0, captures[2]);
    CHECK_EQ(0, captures[3]);
    CHECK_EQ(0, captures[4]);
  }
}

#ifdef V8_INTL_SUPPORT
#ifndef DEBUG
namespace {

UChar32 CanonicalizeNonUnicodeForTest(UChar32 c) {
  icu::UnicodeString upper(c);
  upper.toUpper(icu::Locale::getRoot());
  if (upper.length() != 1) return c;
  UChar32 result = upper.charAt(0);
  return c >= 128 && result < 128 ? c : result;
}

}  // namespace

TEST_F(RegExpTest, NonUnicodeCaseEquivalence) {
  using CaseFolding = regexp::CaseFolding;
  std::vector<UChar32> canonical(0x10000);
  std::vector<std::vector<UChar32>> classes(0x10000);
  for (UChar32 c = 0; c <= 0xffff; ++c) {
    canonical[c] = CanonicalizeNonUnicodeForTest(c);
    classes[canonical[c]].push_back(c);
  }
  std::vector<UChar32> canonical_to_key(0x10000, -1);
  std::vector<UChar32> key_to_canonical(0x10000, -1);
  for (UChar32 c = 0; c <= 0xffff; ++c) {
    UChar32 key =
        CaseFolding::EquivalenceKey(c, CaseFolding::Mode::kNonUnicode);
    ASSERT_GE(key, 0);
    ASSERT_LE(key, 0xffff);
    if (canonical_to_key[canonical[c]] == -1) {
      canonical_to_key[canonical[c]] = key;
    }
    if (key_to_canonical[key] == -1) key_to_canonical[key] = canonical[c];
    ASSERT_EQ(canonical_to_key[canonical[c]], key) << c;
    ASSERT_EQ(key_to_canonical[key], canonical[c]) << c;

    icu::UnicodeSet expected;
    for (UChar32 member : classes[canonical[c]]) expected.add(member);
    icu::UnicodeSet actual(c, c);
    CaseFolding::CloseOver(actual, CaseFolding::Mode::kNonUnicode);
    ASSERT_TRUE(expected == actual) << c;
  }
}

TEST_F(RegExpTest, SupplementaryCaseEquivalents) {
  using CaseFolding = regexp::CaseFolding;
  icu::UnicodeSet expected;
  for (UChar32 c = 0; c <= 0xffff; ++c) {
    icu::UnicodeSet closure(c, c);
    closure.closeOver(USET_SIMPLE_CASE_INSENSITIVE);
    const bool has_supplementary = closure.containsSome(0x10000, 0x10ffff);
    if (has_supplementary) expected.add(c);
    const bool actual =
        CaseFolding::HasSupplementaryEquivalents(static_cast<base::uc16>(c));
    ASSERT_EQ(has_supplementary, actual) << c;

    // Non-unicode closure must never yield supplementary code points.
    icu::UnicodeSet non_unicode(c, c);
    CaseFolding::CloseOver(non_unicode, CaseFolding::Mode::kNonUnicode);
    ASSERT_FALSE(non_unicode.containsSome(0x10000, 0x10ffff)) << c;
  }
  // U+1DF95 LATIN SMALL LIGATURE LONG S WITH DESCENDER S (Unicode 18)
  // case-folds to U+00DF LATIN SMALL LETTER SHARP S.
  if (u_foldCase(0x1df95, U_FOLD_CASE_DEFAULT) == 0xdf) {
    EXPECT_TRUE(expected.contains(0xdf));
    EXPECT_TRUE(expected.contains(0x1e9e));
  }
}
#endif  // !DEBUG

TEST_F(RegExpTest, CaseClosureMixedSets) {
  using CaseFolding = regexp::CaseFolding;
  for (auto mode :
       {CaseFolding::Mode::kNonUnicode, CaseFolding::Mode::kUnicode}) {
    icu::UnicodeSet actual;
    actual.add('a', 'c').add('k').add(0x017f).add(0x00df);
    icu::UnicodeSet expected(actual);
    expected.add('A', 'C').add('K');
    if (mode == CaseFolding::Mode::kUnicode) {
      expected.add('s').add('S').add(0x212a).add(0x1e9e);
      // Since Unicode 18, U+1DF95 case-folds to U+00DF.
      if (u_foldCase(0x1df95, U_FOLD_CASE_DEFAULT) == 0xdf) {
        expected.add(0x1df95);
      }
      actual.add(0x10400);
      expected.add(0x10400).add(0x10428);
    }
    CaseFolding::CloseOver(actual, mode);
    EXPECT_TRUE(expected == actual);
    CaseFolding::CloseOver(actual, mode);
    EXPECT_TRUE(expected == actual);
  }
}
#endif  // V8_INTL_SUPPORT

#ifndef V8_INTL_SUPPORT
static base::uc32 canonicalize(base::uc32 c) {
  unibrow::uchar canon[unibrow::Ecma262Canonicalize::kMaxWidth];
  int count = unibrow::Ecma262Canonicalize::Convert(c, '\0', canon, nullptr);
  if (count == 0) {
    return c;
  } else {
    CHECK_EQ(1, count);
    return canon[0];
  }
}

TEST_F(RegExpTest, LatinCanonicalize) {
  unibrow::Mapping<unibrow::Ecma262UnCanonicalize> un_canonicalize;
  for (unibrow::uchar lower = 'a'; lower <= 'z'; lower++) {
    unibrow::uchar upper = lower + ('A' - 'a');
    CHECK_EQ(canonicalize(lower), canonicalize(upper));
    unibrow::uchar uncanon[unibrow::Ecma262UnCanonicalize::kMaxWidth];
    int length = un_canonicalize.get(lower, '\0', uncanon);
    CHECK_EQ(2, length);
    CHECK_EQ(upper, uncanon[0]);
    CHECK_EQ(lower, uncanon[1]);
  }
  for (base::uc32 c = 128; c < (1 << 21); c++) CHECK_GE(canonicalize(c), 128);
  unibrow::Mapping<unibrow::ToUppercase> to_upper;
  // Canonicalization is only defined for the Basic Multilingual Plane.
  for (base::uc32 c = 0; c < (1 << 16); c++) {
    unibrow::uchar upper[unibrow::ToUppercase::kMaxWidth];
    int length = to_upper.get(c, '\0', upper);
    if (length == 0) {
      length = 1;
      upper[0] = c;
    }
    base::uc32 u = upper[0];
    if (length > 1 || (c >= 128 && u < 128)) u = c;
    CHECK_EQ(u, canonicalize(c));
  }
}

static base::uc32 CanonRangeEnd(base::uc32 c) {
  unibrow::uchar canon[unibrow::CanonicalizationRange::kMaxWidth];
  int count = unibrow::CanonicalizationRange::Convert(c, '\0', canon, nullptr);
  if (count == 0) {
    return c;
  } else {
    CHECK_EQ(1, count);
    return canon[0];
  }
}

TEST_F(RegExpTest, RangeCanonicalization) {
  // Check that we arrive at the same result when using the basic
  // range canonicalization primitives as when using immediate
  // canonicalization.
  unibrow::Mapping<unibrow::Ecma262UnCanonicalize> un_canonicalize;
  int block_start = 0;
  while (block_start <= 0xFFFF) {
    base::uc32 block_end = CanonRangeEnd(block_start);
    unsigned block_length = block_end - block_start + 1;
    if (block_length > 1) {
      unibrow::uchar first[unibrow::Ecma262UnCanonicalize::kMaxWidth];
      int first_length = un_canonicalize.get(block_start, '\0', first);
      for (unsigned i = 1; i < block_length; i++) {
        unibrow::uchar succ[unibrow::Ecma262UnCanonicalize::kMaxWidth];
        int succ_length = un_canonicalize.get(block_start + i, '\0', succ);
        CHECK_EQ(first_length, succ_length);
        for (int j = 0; j < succ_length; j++) {
          int calc = first[j] + i;
          int found = succ[j];
          CHECK_EQ(calc, found);
        }
      }
    }
    block_start = block_start + block_length;
  }
}

TEST_F(RegExpTest, UncanonicalizeEquivalence) {
  unibrow::Mapping<unibrow::Ecma262UnCanonicalize> un_canonicalize;
  unibrow::uchar chars[unibrow::Ecma262UnCanonicalize::kMaxWidth];
  for (int i = 0; i < (1 << 16); i++) {
    int length = un_canonicalize.get(i, '\0', chars);
    for (int j = 0; j < length; j++) {
      unibrow::uchar chars2[unibrow::Ecma262UnCanonicalize::kMaxWidth];
      int length2 = un_canonicalize.get(chars[j], '\0', chars2);
      CHECK_EQ(length, length2);
      for (int k = 0; k < length; k++)
        CHECK_EQ(static_cast<int>(chars[k]), static_cast<int>(chars2[k]));
    }
  }
}

#endif

static void TestRangeCaseIndependence(
    Isolate* isolate, regexp::CharacterRange input,
    base::Vector<regexp::CharacterRange> expected) {
  Zone zone(
      reinterpret_cast<i::Isolate*>(v8::Isolate::GetCurrent())->allocator(),
      ZONE_NAME);
  int count = expected.length();
  ZoneList<regexp::CharacterRange>* list =
      zone.New<ZoneList<regexp::CharacterRange>>(count, &zone);
  list->Add(input, &zone);
  regexp::CharacterRange::AddCaseEquivalents(isolate, &zone, list, false);
  list->Remove(0);  // Remove the input before checking results.
  CHECK_EQ(count, list->length());
  for (int i = 0; i < list->length(); i++) {
    CHECK_EQ(expected[i].from(), list->at(i).from());
    CHECK_EQ(expected[i].to(), list->at(i).to());
  }
}

static void TestSimpleRangeCaseIndependence(Isolate* isolate,
                                            regexp::CharacterRange input,
                                            regexp::CharacterRange expected) {
  std::array<regexp::CharacterRange, 1> vector;
  vector[0] = expected;
  TestRangeCaseIndependence(isolate, input, vector);
}

TEST_F(RegExpTest, CharacterRangeCaseIndependence) {
  TestSimpleRangeCaseIndependence(i_isolate(),
                                  regexp::CharacterRange::Singleton('a'),
                                  regexp::CharacterRange::Singleton('A'));
  TestSimpleRangeCaseIndependence(i_isolate(),
                                  regexp::CharacterRange::Singleton('z'),
                                  regexp::CharacterRange::Singleton('Z'));
#ifndef V8_INTL_SUPPORT
  TestSimpleRangeCaseIndependence(i_isolate(),
                                  regexp::CharacterRange::Range('a', 'z'),
                                  regexp::CharacterRange::Range('A', 'Z'));
#endif  // !V8_INTL_SUPPORT
  TestSimpleRangeCaseIndependence(i_isolate(),
                                  regexp::CharacterRange::Range('c', 'f'),
                                  regexp::CharacterRange::Range('C', 'F'));
  TestSimpleRangeCaseIndependence(i_isolate(),
                                  regexp::CharacterRange::Range('a', 'b'),
                                  regexp::CharacterRange::Range('A', 'B'));
  TestSimpleRangeCaseIndependence(i_isolate(),
                                  regexp::CharacterRange::Range('y', 'z'),
                                  regexp::CharacterRange::Range('Y', 'Z'));
#ifndef V8_INTL_SUPPORT
  TestSimpleRangeCaseIndependence(
      i_isolate(), regexp::CharacterRange::Range('a' - 1, 'z' + 1),
      regexp::CharacterRange::Range('A', 'Z'));
  TestSimpleRangeCaseIndependence(i_isolate(),
                                  regexp::CharacterRange::Range('A', 'Z'),
                                  regexp::CharacterRange::Range('a', 'z'));
#endif  // !V8_INTL_SUPPORT
  TestSimpleRangeCaseIndependence(i_isolate(),
                                  regexp::CharacterRange::Range('C', 'F'),
                                  regexp::CharacterRange::Range('c', 'f'));
#ifndef V8_INTL_SUPPORT
  TestSimpleRangeCaseIndependence(
      i_isolate(), regexp::CharacterRange::Range('A' - 1, 'Z' + 1),
      regexp::CharacterRange::Range('a', 'z'));
  // Here we need to add [l-z] to complete the case independence of
  // [A-Za-z] but we expect [a-z] to be added since we always add a
  // whole block at a time.
  TestSimpleRangeCaseIndependence(i_isolate(),
                                  regexp::CharacterRange::Range('A', 'k'),
                                  regexp::CharacterRange::Range('a', 'z'));
#endif  // !V8_INTL_SUPPORT
}

static bool InClass(
    base::uc32 c,
    const regexp::UnicodeRangeSplitter::CharacterRangeVector* ranges) {
  if (ranges == nullptr) return false;
  for (size_t i = 0; i < ranges->size(); i++) {
    regexp::CharacterRange range = ranges->at(i);
    if (range.from() <= c && c <= range.to()) return true;
  }
  return false;
}

TEST_F(RegExpTest, UnicodeRangeSplitter) {
  Zone zone(i_isolate()->allocator(), ZONE_NAME);
  ZoneList<regexp::CharacterRange>* base =
      zone.New<ZoneList<regexp::CharacterRange>>(1, &zone);
  base->Add(regexp::CharacterRange::Everything(), &zone);
  regexp::UnicodeRangeSplitter splitter(base);
  // BMP
  for (base::uc32 c = 0; c < 0xD800; c++) {
    CHECK(InClass(c, splitter.bmp()));
    CHECK(!InClass(c, splitter.lead_surrogates()));
    CHECK(!InClass(c, splitter.trail_surrogates()));
    CHECK(!InClass(c, splitter.non_bmp()));
  }
  // Lead surrogates
  for (base::uc32 c = 0xD800; c < 0xDBFF; c++) {
    CHECK(!InClass(c, splitter.bmp()));
    CHECK(InClass(c, splitter.lead_surrogates()));
    CHECK(!InClass(c, splitter.trail_surrogates()));
    CHECK(!InClass(c, splitter.non_bmp()));
  }
  // Trail surrogates
  for (base::uc32 c = 0xDC00; c < 0xDFFF; c++) {
    CHECK(!InClass(c, splitter.bmp()));
    CHECK(!InClass(c, splitter.lead_surrogates()));
    CHECK(InClass(c, splitter.trail_surrogates()));
    CHECK(!InClass(c, splitter.non_bmp()));
  }
  // BMP
  for (base::uc32 c = 0xE000; c < 0xFFFF; c++) {
    CHECK(InClass(c, splitter.bmp()));
    CHECK(!InClass(c, splitter.lead_surrogates()));
    CHECK(!InClass(c, splitter.trail_surrogates()));
    CHECK(!InClass(c, splitter.non_bmp()));
  }
  // Non-BMP
  for (base::uc32 c = 0x10000; c < 0x10FFFF; c++) {
    CHECK(!InClass(c, splitter.bmp()));
    CHECK(!InClass(c, splitter.lead_surrogates()));
    CHECK(!InClass(c, splitter.trail_surrogates()));
    CHECK(InClass(c, splitter.non_bmp()));
  }
}

TEST_F(RegExpTest, CanonicalizeCharacterSets) {
  Zone zone(i_isolate()->allocator(), ZONE_NAME);
  ZoneList<regexp::CharacterRange>* list =
      zone.New<ZoneList<regexp::CharacterRange>>(4, &zone);
  regexp::CharacterSet set(list);

  list->Add(regexp::CharacterRange::Range(10, 20), &zone);
  list->Add(regexp::CharacterRange::Range(30, 40), &zone);
  list->Add(regexp::CharacterRange::Range(50, 60), &zone);
  set.Canonicalize();
  CHECK_EQ(3, list->length());
  CHECK_EQ(10, list->at(0).from());
  CHECK_EQ(20, list->at(0).to());
  CHECK_EQ(30, list->at(1).from());
  CHECK_EQ(40, list->at(1).to());
  CHECK_EQ(50, list->at(2).from());
  CHECK_EQ(60, list->at(2).to());

  list->Rewind(0);
  list->Add(regexp::CharacterRange::Range(10, 20), &zone);
  list->Add(regexp::CharacterRange::Range(50, 60), &zone);
  list->Add(regexp::CharacterRange::Range(30, 40), &zone);
  set.Canonicalize();
  CHECK_EQ(3, list->length());
  CHECK_EQ(10, list->at(0).from());
  CHECK_EQ(20, list->at(0).to());
  CHECK_EQ(30, list->at(1).from());
  CHECK_EQ(40, list->at(1).to());
  CHECK_EQ(50, list->at(2).from());
  CHECK_EQ(60, list->at(2).to());

  list->Rewind(0);
  list->Add(regexp::CharacterRange::Range(30, 40), &zone);
  list->Add(regexp::CharacterRange::Range(10, 20), &zone);
  list->Add(regexp::CharacterRange::Range(25, 25), &zone);
  list->Add(regexp::CharacterRange::Range(100, 100), &zone);
  list->Add(regexp::CharacterRange::Range(1, 1), &zone);
  set.Canonicalize();
  CHECK_EQ(5, list->length());
  CHECK_EQ(1, list->at(0).from());
  CHECK_EQ(1, list->at(0).to());
  CHECK_EQ(10, list->at(1).from());
  CHECK_EQ(20, list->at(1).to());
  CHECK_EQ(25, list->at(2).from());
  CHECK_EQ(25, list->at(2).to());
  CHECK_EQ(30, list->at(3).from());
  CHECK_EQ(40, list->at(3).to());
  CHECK_EQ(100, list->at(4).from());
  CHECK_EQ(100, list->at(4).to());

  list->Rewind(0);
  list->Add(regexp::CharacterRange::Range(10, 19), &zone);
  list->Add(regexp::CharacterRange::Range(21, 30), &zone);
  list->Add(regexp::CharacterRange::Range(20, 20), &zone);
  set.Canonicalize();
  CHECK_EQ(1, list->length());
  CHECK_EQ(10, list->at(0).from());
  CHECK_EQ(30, list->at(0).to());
}

TEST_F(RegExpTest, CharacterRangeMerge) {
  Zone zone(i_isolate()->allocator(), ZONE_NAME);
  ZoneList<regexp::CharacterRange> l1(4, &zone);
  ZoneList<regexp::CharacterRange> l2(4, &zone);
  // Create all combinations of intersections of ranges, both singletons and
  // longer.

  int offset = 0;

  // The five kinds of singleton intersections:
  //     X
  //   Y      - outside before
  //    Y     - outside touching start
  //     Y    - overlap
  //      Y   - outside touching end
  //       Y  - outside after

  for (int i = 0; i < 5; i++) {
    l1.Add(regexp::CharacterRange::Singleton(offset + 2), &zone);
    l2.Add(regexp::CharacterRange::Singleton(offset + i), &zone);
    offset += 6;
  }

  // The seven kinds of singleton/non-singleton intersections:
  //    XXX
  //  Y        - outside before
  //   Y       - outside touching start
  //    Y      - inside touching start
  //     Y     - entirely inside
  //      Y    - inside touching end
  //       Y   - outside touching end
  //        Y  - disjoint after

  for (int i = 0; i < 7; i++) {
    l1.Add(regexp::CharacterRange::Range(offset + 2, offset + 4), &zone);
    l2.Add(regexp::CharacterRange::Singleton(offset + i), &zone);
    offset += 8;
  }

  // The eleven kinds of non-singleton intersections:
  //
  //       XXXXXXXX
  // YYYY                  - outside before.
  //   YYYY                - outside touching start.
  //     YYYY              - overlapping start
  //       YYYY            - inside touching start
  //         YYYY          - entirely inside
  //           YYYY        - inside touching end
  //             YYYY      - overlapping end
  //               YYYY    - outside touching end
  //                 YYYY  - outside after
  //       YYYYYYYY        - identical
  //     YYYYYYYYYYYY      - containing entirely.

  for (int i = 0; i < 9; i++) {
    l1.Add(regexp::CharacterRange::Range(offset + 6, offset + 15),
           &zone);  // Length 8.
    l2.Add(regexp::CharacterRange::Range(offset + 2 * i, offset + 2 * i + 3),
           &zone);
    offset += 22;
  }
  l1.Add(regexp::CharacterRange::Range(offset + 6, offset + 15), &zone);
  l2.Add(regexp::CharacterRange::Range(offset + 6, offset + 15), &zone);
  offset += 22;
  l1.Add(regexp::CharacterRange::Range(offset + 6, offset + 15), &zone);
  l2.Add(regexp::CharacterRange::Range(offset + 4, offset + 17), &zone);
  offset += 22;

  // Different kinds of multi-range overlap:
  // XXXXXXXXXXXXXXXXXXXXXX         XXXXXXXXXXXXXXXXXXXXXX
  //   YYYY  Y  YYYY  Y  YYYY  Y  YYYY  Y  YYYY  Y  YYYY  Y

  l1.Add(regexp::CharacterRange::Range(offset, offset + 21), &zone);
  l1.Add(regexp::CharacterRange::Range(offset + 31, offset + 52), &zone);
  for (int i = 0; i < 6; i++) {
    l2.Add(regexp::CharacterRange::Range(offset + 2, offset + 5), &zone);
    l2.Add(regexp::CharacterRange::Singleton(offset + 8), &zone);
    offset += 9;
  }

  CHECK(regexp::CharacterRange::IsCanonical(&l1));
  CHECK(regexp::CharacterRange::IsCanonical(&l2));

  ZoneList<regexp::CharacterRange> first_only(4, &zone);
  ZoneList<regexp::CharacterRange> second_only(4, &zone);
  ZoneList<regexp::CharacterRange> both(4, &zone);
}

TEST_F(RegExpTest, Graph) { Execute("\\b\\w+\\b", false, true, true); }

TEST_F(RegExpTest, AssertionMergingToNode) {
  Zone zone(i_isolate()->allocator(), ZONE_NAME);

  auto CountAllNodes = [](regexp::Node* root) {
    std::set<regexp::Node*> visited;
    std::vector<regexp::Node*> worklist = {root};
    while (!worklist.empty()) {
      regexp::Node* curr = worklist.back();
      worklist.pop_back();
      if (curr == nullptr || visited.count(curr)) continue;
      visited.insert(curr);

      if (regexp::ChoiceNode* choice = curr->AsChoiceNode();
          choice != nullptr) {
        for (const auto& alt : *choice->alternatives()) {
          worklist.push_back(alt.node());
        }
      } else if (curr->AsSeqNode() != nullptr) {
        worklist.push_back(curr->AsSeqNode()->on_success());
      }
    }
    return static_cast<int>(visited.size());
  };

  regexp::Node* g1 = Compile("\\b", false, false, true, &zone);
  regexp::Node* g2 = Compile("\\b\\b", false, false, true, &zone);
  regexp::Node* g3 = Compile("\\b(?:\\b)", false, false, true, &zone);
  regexp::Node* g4 = Compile("\\b(?i:\\b)", false, false, true, &zone);
  regexp::Node* g5 = Compile("\\b(\\b)", false, false, true, &zone);
  regexp::Node* g6 = Compile("\\b(?=\\b)", false, false, true, &zone);

  ASSERT_NE(g1, nullptr);
  ASSERT_NE(g2, nullptr);
  ASSERT_NE(g3, nullptr);
  ASSERT_NE(g4, nullptr);
  ASSERT_NE(g5, nullptr);
  ASSERT_NE(g6, nullptr);

  int c1 = CountAllNodes(g1);
  int c2 = CountAllNodes(g2);
  int c3 = CountAllNodes(g3);

  // Same-flag non-capturing groups are flattened and assertions folded during
  // ToNode:
  EXPECT_EQ(c1, c2);
  EXPECT_EQ(c1, c3);

  // Different-flag groups, capturing groups, and lookarounds preserve
  // boundaries:
  EXPECT_NE(c1, CountAllNodes(g4));
  EXPECT_NE(c1, CountAllNodes(g5));
  EXPECT_NE(c1, CountAllNodes(g6));
}

namespace {

int* global_use_counts = nullptr;

void MockUseCounterCallback(v8::Isolate* isolate,
                            v8::Isolate::UseCounterFeature feature) {
  ++global_use_counts[feature];
}

}  // namespace

using RegExpTestWithContext = TestWithContext;
// Test that ES2015+ RegExp compatibility fixes are in place, that they
// are not overly broad, and the appropriate UseCounters are incremented
TEST_F(RegExpTestWithContext, UseCountRegExp) {
  v8::HandleScope scope(isolate());
  int use_counts[v8::Isolate::kUseCounterFeatureCount] = {};
  global_use_counts = use_counts;
  isolate()->SetUseCounterCallback(MockUseCounterCallback);

  // Compat fix: RegExp.prototype.sticky == undefined; UseCounter tracks it
  v8::Local<v8::Value> resultSticky = RunJS("RegExp.prototype.sticky");
  CHECK_EQ(1, use_counts[v8::Isolate::kRegExpPrototypeStickyGetter]);
  CHECK_EQ(0, use_counts[v8::Isolate::kRegExpPrototypeToString]);
  CHECK(resultSticky->IsUndefined());

  // re.sticky has appropriate value and doesn't touch UseCounter
  v8::Local<v8::Value> resultReSticky = RunJS("/a/.sticky");
  CHECK_EQ(1, use_counts[v8::Isolate::kRegExpPrototypeStickyGetter]);
  CHECK_EQ(0, use_counts[v8::Isolate::kRegExpPrototypeToString]);
  CHECK(resultReSticky->IsFalse());

  // When the getter is called on another object, throw an exception
  // and don't increment the UseCounter
  v8::Local<v8::Value> resultStickyError = RunJS(
      "var exception;"
      "try { "
      "  Object.getOwnPropertyDescriptor(RegExp.prototype, 'sticky')"
      "      .get.call(null);"
      "} catch (e) {"
      "  exception = e;"
      "}"
      "exception");
  CHECK_EQ(1, use_counts[v8::Isolate::kRegExpPrototypeStickyGetter]);
  CHECK_EQ(0, use_counts[v8::Isolate::kRegExpPrototypeToString]);
  CHECK(resultStickyError->IsObject());

  // RegExp.prototype.toString() returns '/(?:)/' as a compatibility fix;
  // a UseCounter is incremented to track it.
  v8::Local<v8::Value> resultToString =
      RunJS("RegExp.prototype.toString().length");
  CHECK_EQ(2, use_counts[v8::Isolate::kRegExpPrototypeStickyGetter]);
  CHECK_EQ(1, use_counts[v8::Isolate::kRegExpPrototypeToString]);
  CHECK(resultToString->IsInt32());
  CHECK_EQ(
      6, resultToString->Int32Value(isolate()->GetCurrentContext()).FromJust());

  // .toString() works on normal RegExps
  v8::Local<v8::Value> resultReToString = RunJS("/a/.toString().length");
  CHECK_EQ(2, use_counts[v8::Isolate::kRegExpPrototypeStickyGetter]);
  CHECK_EQ(1, use_counts[v8::Isolate::kRegExpPrototypeToString]);
  CHECK(resultReToString->IsInt32());
  CHECK_EQ(
      3,
      resultReToString->Int32Value(isolate()->GetCurrentContext()).FromJust());

  // .toString() throws on non-RegExps that aren't RegExp.prototype
  v8::Local<v8::Value> resultToStringError = RunJS(
      "var exception;"
      "try { RegExp.prototype.toString.call(null) }"
      "catch (e) { exception = e; }"
      "exception");
  CHECK_EQ(2, use_counts[v8::Isolate::kRegExpPrototypeStickyGetter]);
  CHECK_EQ(1, use_counts[v8::Isolate::kRegExpPrototypeToString]);
  CHECK(resultToStringError->IsObject());

  global_use_counts = nullptr;
}

class UncachedExternalStringResource
    : public v8::String::ExternalOneByteStringResource {
 public:
  const char* data() const override { return "abcdefghijklmnopqrstuvwxyz"; }
  size_t length() const override { return 26; }
  bool IsCacheable() const override { return false; }
};

TEST_F(RegExpTestWithContext, UncachedExternalString) {
  v8::HandleScope scope(isolate());
  v8::Local<v8::String> external =
      v8::String::NewExternalOneByte(isolate(),
                                     new UncachedExternalStringResource())
          .ToLocalChecked();
  CHECK_EQ(v8::Utils::OpenDirectHandle(*external)->map(),
           ReadOnlyRoots(i_isolate()).uncached_external_one_byte_string_map());
  v8::Local<v8::Object> global = context()->Global();
  global->Set(context(), NewString("external"), external).FromJust();
  RunJS("var re = /y(.)/; re.test('ab');");
  // TODO(v8:12781): once IsString matcher is added in
  // gmock-support.h, we could replace this.
  Local<Value> result = RunJS("external.substring(1).match(re)[1]");
  CHECK(result->IsString());
  v8::String::Utf8Value utf8(isolate(), result);
  CHECK_EQ(0, strcmp("z", *utf8));
}

// Test bytecode peephole optimization

void CreatePeepholeNoChangeBytecode(regexp::RegExpMacroAssembler* m) {
  Label fail, backtrack;
  m->PushBacktrack(&fail);
  m->CheckNotAtStart(0, nullptr);
  m->LoadCurrentCharacter(2, nullptr);
  m->CheckNotCharacter('o', nullptr);
  m->LoadCurrentCharacter(1, nullptr, false);
  m->CheckNotCharacter('o', nullptr);
  m->LoadCurrentCharacter(0, nullptr, false);
  m->CheckNotCharacter('f', nullptr);
  m->WriteCurrentPositionToRegister(0, 0);
  m->WriteCurrentPositionToRegister(1, 3);
  m->AdvanceCurrentPosition(3);
  m->PushBacktrack(&backtrack);
  m->Succeed();
  m->Bind(&backtrack);
  m->Backtrack();
  m->Bind(&fail);
  m->Fail();
}

TEST_F(RegExpTest, PeepholeNoChange) {
  Zone zone(i_isolate()->allocator(), ZONE_NAME);
  Factory* factory = i_isolate()->factory();
  HandleScope scope(i_isolate());

  regexp::BytecodeGenerator orig(i_isolate(), &zone,
                                 regexp::RegExpMacroAssembler::LATIN1);
  regexp::BytecodeGenerator opt(i_isolate(), &zone,
                                regexp::RegExpMacroAssembler::LATIN1);

  CreatePeepholeNoChangeBytecode(&orig);
  CreatePeepholeNoChangeBytecode(&opt);

  DirectHandle<String> source = factory->NewStringFromStaticChars("^foo");

  v8_flags.regexp_peephole_optimization.Set(false);
  DirectHandle<TrustedByteArray> array = TrustedCast<TrustedByteArray>(
      orig.GetCode(CreateRegExpData(i_isolate(), source), {}));
  const uint32_t length = array->length().value();
  uint8_t* byte_array = array->begin();

  v8_flags.regexp_peephole_optimization.Set(true);
  DirectHandle<TrustedByteArray> array_optimized =
      TrustedCast<TrustedByteArray>(
          opt.GetCode(CreateRegExpData(i_isolate(), source), {}));
  uint8_t* byte_array_optimized = array_optimized->begin();

  CHECK_EQ(0, memcmp(byte_array, byte_array_optimized, length));
}

void CreatePeepholeSkipUntilBitInTableBytecode(regexp::RegExpMacroAssembler* m,
                                               Factory* factory) {
  Handle<ByteArray> bit_table = factory->NewByteArray(
      regexp::RegExpMacroAssembler::kTableSize, AllocationType::kOld);
  for (uint32_t i = 0; i < regexp::RegExpMacroAssembler::kTableSize; i++) {
    bit_table->set(i, 0);
  }

  Label start;
  m->Bind(&start);
  m->LoadCurrentCharacter(0, nullptr, true);
  m->CheckBitInTable(bit_table, nullptr);
  m->AdvanceCurrentPosition(1);
  m->GoTo(&start);
}

TEST_F(RegExpTest, PeepholeSkipUntilBitInTable) {
  Zone zone(i_isolate()->allocator(), ZONE_NAME);
  Factory* factory = i_isolate()->factory();
  HandleScope scope(i_isolate());

  regexp::BytecodeGenerator orig(i_isolate(), &zone,
                                 regexp::RegExpMacroAssembler::LATIN1);
  regexp::BytecodeGenerator opt(i_isolate(), &zone,
                                regexp::RegExpMacroAssembler::LATIN1);

  CreatePeepholeSkipUntilBitInTableBytecode(&orig, factory);
  CreatePeepholeSkipUntilBitInTableBytecode(&opt, factory);

  DirectHandle<String> source = factory->NewStringFromStaticChars("dummy");

  v8_flags.regexp_peephole_optimization.Set(false);
  DirectHandle<TrustedByteArray> array = TrustedCast<TrustedByteArray>(
      orig.GetCode(CreateRegExpData(i_isolate(), source), {}));
  const uint32_t length = array->length().value();

  v8_flags.regexp_peephole_optimization.Set(true);
  DirectHandle<TrustedByteArray> array_optimized =
      TrustedCast<TrustedByteArray>(
          opt.GetCode(CreateRegExpData(i_isolate(), source), {}));
  const uint32_t length_optimized = array_optimized->length().value();

  const uint32_t length_expected =
      regexp::Bytecodes::Size(REB::kLoadCurrentCharacter) +
      regexp::Bytecodes::Size(REB::kCheckBitInTable) +
      regexp::Bytecodes::Size(REB::kAdvanceCpAndGoto) +
      regexp::Bytecodes::Size(REB::kBacktrack);
  const uint32_t length_optimized_expected =
      regexp::Bytecodes::Size(REB::kSkipUntilBitInTable) +
      regexp::Bytecodes::Size(REB::kBacktrack);

  CHECK_EQ(length, length_expected);
  CHECK_EQ(length_optimized, length_optimized_expected);

  CHECK_EQ(REB::kSkipUntilBitInTable, GetBytecode(array_optimized, 0));
  CHECK_EQ(REB::kBacktrack,
           GetBytecode(array_optimized,
                       regexp::Bytecodes::Size(REB::kSkipUntilBitInTable)));
}

void CreatePeepholeSkipUntilCharBytecode(regexp::RegExpMacroAssembler* m) {
  Label start;
  m->Bind(&start);
  m->LoadCurrentCharacter(0, nullptr, true, 1, 2);
  m->CheckCharacter('x', nullptr);
  m->AdvanceCurrentPosition(1);
  m->GoTo(&start);
}

TEST_F(RegExpTest, PeepholeSkipUntilChar) {
  Zone zone(i_isolate()->allocator(), ZONE_NAME);
  Factory* factory = i_isolate()->factory();
  HandleScope scope(i_isolate());

  regexp::BytecodeGenerator orig(i_isolate(), &zone,
                                 regexp::RegExpMacroAssembler::LATIN1);
  regexp::BytecodeGenerator opt(i_isolate(), &zone,
                                regexp::RegExpMacroAssembler::LATIN1);

  CreatePeepholeSkipUntilCharBytecode(&orig);
  CreatePeepholeSkipUntilCharBytecode(&opt);

  DirectHandle<String> source = factory->NewStringFromStaticChars("dummy");

  v8_flags.regexp_peephole_optimization.Set(false);
  DirectHandle<TrustedByteArray> array = TrustedCast<TrustedByteArray>(
      orig.GetCode(CreateRegExpData(i_isolate(), source), {}));
  const uint32_t length = array->length().value();

  v8_flags.regexp_peephole_optimization.Set(true);
  DirectHandle<TrustedByteArray> array_optimized =
      TrustedCast<TrustedByteArray>(
          opt.GetCode(CreateRegExpData(i_isolate(), source), {}));
  const uint32_t length_optimized = array_optimized->length().value();

  const uint32_t length_expected =
      regexp::Bytecodes::Size(REB::kLoadCurrentCharacter) +
      regexp::Bytecodes::Size(REB::kCheckCharacter) +
      regexp::Bytecodes::Size(REB::kAdvanceCpAndGoto) +
      regexp::Bytecodes::Size(REB::kBacktrack);
  const uint32_t length_optimized_expected =
      regexp::Bytecodes::Size(REB::kSkipUntilChar) +
      regexp::Bytecodes::Size(REB::kBacktrack);

  CHECK_EQ(length, length_expected);
  CHECK_EQ(length_optimized, length_optimized_expected);

  CHECK_EQ(REB::kSkipUntilChar, GetBytecode(array_optimized, 0));
  CHECK_EQ(REB::kBacktrack,
           GetBytecode(array_optimized,
                       regexp::Bytecodes::Size(REB::kSkipUntilChar)));
}

void CreatePeepholeSkipUntilCharAndBytecode(regexp::RegExpMacroAssembler* m) {
  Label start;
  m->Bind(&start);
  m->LoadCurrentCharacter(0, nullptr, true, 1, 2);
  m->CheckCharacterAfterAnd('x', 0xFF, nullptr);
  m->AdvanceCurrentPosition(1);
  m->GoTo(&start);
}

TEST_F(RegExpTest, PeepholeSkipUntilCharAnd) {
  Zone zone(i_isolate()->allocator(), ZONE_NAME);
  Factory* factory = i_isolate()->factory();
  HandleScope scope(i_isolate());

  regexp::BytecodeGenerator orig(i_isolate(), &zone,
                                 regexp::RegExpMacroAssembler::LATIN1);
  regexp::BytecodeGenerator opt(i_isolate(), &zone,
                                regexp::RegExpMacroAssembler::LATIN1);

  CreatePeepholeSkipUntilCharAndBytecode(&orig);
  CreatePeepholeSkipUntilCharAndBytecode(&opt);

  DirectHandle<String> source = factory->NewStringFromStaticChars("dummy");

  v8_flags.regexp_peephole_optimization.Set(false);
  DirectHandle<TrustedByteArray> array = TrustedCast<TrustedByteArray>(
      orig.GetCode(CreateRegExpData(i_isolate(), source), {}));
  const uint32_t length = array->length().value();

  v8_flags.regexp_peephole_optimization.Set(true);
  DirectHandle<TrustedByteArray> array_optimized =
      TrustedCast<TrustedByteArray>(
          opt.GetCode(CreateRegExpData(i_isolate(), source), {}));
  const uint32_t length_optimized = array_optimized->length().value();

  const uint32_t length_expected =
      regexp::Bytecodes::Size(REB::kLoadCurrentCharacter) +
      regexp::Bytecodes::Size(REB::kCheckCharacterAfterAnd) +
      regexp::Bytecodes::Size(REB::kAdvanceCpAndGoto) +
      regexp::Bytecodes::Size(REB::kBacktrack);
  const uint32_t length_optimized_expected =
      regexp::Bytecodes::Size(REB::kSkipUntilCharAnd) +
      regexp::Bytecodes::Size(REB::kBacktrack);

  CHECK_EQ(length, length_expected);
  CHECK_EQ(length_optimized, length_optimized_expected);

  CHECK_EQ(REB::kSkipUntilCharAnd, GetBytecode(array_optimized, 0));
  CHECK_EQ(REB::kBacktrack,
           GetBytecode(array_optimized,
                       regexp::Bytecodes::Size(REB::kSkipUntilCharAnd)));
}

void CreatePeepholeSkipUntilCharOrCharBytecode(
    regexp::RegExpMacroAssembler* m) {
  Label start;
  m->Bind(&start);
  m->LoadCurrentCharacter(0, nullptr, true);
  m->CheckCharacter('x', nullptr);
  m->CheckCharacter('y', nullptr);
  m->AdvanceCurrentPosition(1);
  m->GoTo(&start);
}

TEST_F(RegExpTest, PeepholeSkipUntilCharOrChar) {
  Zone zone(i_isolate()->allocator(), ZONE_NAME);
  Factory* factory = i_isolate()->factory();
  HandleScope scope(i_isolate());

  regexp::BytecodeGenerator orig(i_isolate(), &zone,
                                 regexp::RegExpMacroAssembler::LATIN1);
  regexp::BytecodeGenerator opt(i_isolate(), &zone,
                                regexp::RegExpMacroAssembler::LATIN1);

  CreatePeepholeSkipUntilCharOrCharBytecode(&orig);
  CreatePeepholeSkipUntilCharOrCharBytecode(&opt);

  DirectHandle<String> source = factory->NewStringFromStaticChars("dummy");

  v8_flags.regexp_peephole_optimization.Set(false);
  DirectHandle<TrustedByteArray> array = TrustedCast<TrustedByteArray>(
      orig.GetCode(CreateRegExpData(i_isolate(), source), {}));
  const uint32_t length = array->length().value();

  v8_flags.regexp_peephole_optimization.Set(true);
  DirectHandle<TrustedByteArray> array_optimized =
      TrustedCast<TrustedByteArray>(
          opt.GetCode(CreateRegExpData(i_isolate(), source), {}));
  const uint32_t length_optimized = array_optimized->length().value();

  const uint32_t length_expected =
      regexp::Bytecodes::Size(REB::kLoadCurrentCharacter) +
      regexp::Bytecodes::Size(REB::kCheckCharacter) +
      regexp::Bytecodes::Size(REB::kCheckCharacter) +
      regexp::Bytecodes::Size(REB::kAdvanceCpAndGoto) +
      regexp::Bytecodes::Size(REB::kBacktrack);
  const uint32_t length_optimized_expected =
      regexp::Bytecodes::Size(REB::kSkipUntilCharOrChar) +
      regexp::Bytecodes::Size(REB::kBacktrack);

  CHECK_EQ(length, length_expected);
  CHECK_EQ(length_optimized, length_optimized_expected);

  CHECK_EQ(REB::kSkipUntilCharOrChar, GetBytecode(array_optimized, 0));
  CHECK_EQ(REB::kBacktrack,
           GetBytecode(array_optimized,
                       (regexp::Bytecodes::Size(REB::kSkipUntilCharOrChar))));
}

void CreatePeepholeSkipUntilGtOrNotBitInTableBytecode(
    regexp::RegExpMacroAssembler* m, Factory* factory) {
  Handle<ByteArray> bit_table = factory->NewByteArray(
      regexp::RegExpMacroAssembler::kTableSize, AllocationType::kOld);
  for (uint32_t i = 0; i < regexp::RegExpMacroAssembler::kTableSize; i++) {
    bit_table->set(i, 0);
  }

  Label start, end, advance;
  m->Bind(&start);
  m->LoadCurrentCharacter(0, nullptr, true);
  m->CheckCharacterGT('x', nullptr);
  m->CheckBitInTable(bit_table, &advance);
  m->GoTo(&end);
  m->Bind(&advance);
  m->AdvanceCurrentPosition(1);
  m->GoTo(&start);
  m->Bind(&end);
}

TEST_F(RegExpTest, PeepholeSkipUntilGtOrNotBitInTable) {
  Zone zone(i_isolate()->allocator(), ZONE_NAME);
  Factory* factory = i_isolate()->factory();
  HandleScope scope(i_isolate());

  regexp::BytecodeGenerator orig(i_isolate(), &zone,
                                 regexp::RegExpMacroAssembler::LATIN1);
  regexp::BytecodeGenerator opt(i_isolate(), &zone,
                                regexp::RegExpMacroAssembler::LATIN1);

  CreatePeepholeSkipUntilGtOrNotBitInTableBytecode(&orig, factory);
  CreatePeepholeSkipUntilGtOrNotBitInTableBytecode(&opt, factory);

  DirectHandle<String> source = factory->NewStringFromStaticChars("dummy");

  v8_flags.regexp_peephole_optimization.Set(false);
  DirectHandle<TrustedByteArray> array = TrustedCast<TrustedByteArray>(
      orig.GetCode(CreateRegExpData(i_isolate(), source), {}));
  const uint32_t length = array->length().value();

  v8_flags.regexp_peephole_optimization.Set(true);
  DirectHandle<TrustedByteArray> array_optimized =
      TrustedCast<TrustedByteArray>(
          opt.GetCode(CreateRegExpData(i_isolate(), source), {}));
  const uint32_t length_optimized = array_optimized->length().value();

  const uint32_t length_expected =
      regexp::Bytecodes::Size(REB::kLoadCurrentCharacter) +
      regexp::Bytecodes::Size(REB::kCheckCharacterGT) +
      regexp::Bytecodes::Size(REB::kCheckBitInTable) +
      regexp::Bytecodes::Size(REB::kGoTo) +
      regexp::Bytecodes::Size(REB::kAdvanceCpAndGoto) +
      regexp::Bytecodes::Size(REB::kBacktrack);
  const uint32_t length_optimized_expected =
      regexp::Bytecodes::Size(REB::kSkipUntilGtOrNotBitInTable) +
      regexp::Bytecodes::Size(REB::kBacktrack);

  CHECK_EQ(length, length_expected);
  CHECK_EQ(length_optimized, length_optimized_expected);

  CHECK_EQ(REB::kSkipUntilGtOrNotBitInTable, GetBytecode(array_optimized, 0));
  CHECK_EQ(REB::kBacktrack,
           GetBytecode(array_optimized, regexp::Bytecodes::Size(
                                            REB::kSkipUntilGtOrNotBitInTable)));
}

void CreatePeepholeLabelFixupsInsideBytecode(regexp::RegExpMacroAssembler* m,
                                             Label* dummy_before,
                                             Label* dummy_after,
                                             Label* dummy_inside) {
  Label loop;
  m->Bind(dummy_before);
  m->LoadCurrentCharacter(0, dummy_before);
  m->CheckCharacter('a', dummy_after);
  m->CheckCharacter('b', dummy_inside);
  m->Bind(&loop);
  m->LoadCurrentCharacter(0, nullptr, true);
  m->CheckCharacter('x', nullptr);
  m->Bind(dummy_inside);
  m->CheckCharacter('y', nullptr);
  m->AdvanceCurrentPosition(1);
  m->GoTo(&loop);
  m->Bind(dummy_after);
  m->LoadCurrentCharacter(0, dummy_before);
  m->CheckCharacter('a', dummy_after);
  m->CheckCharacter('b', dummy_inside);
}

TEST_F(RegExpTest, PeepholeLabelFixupsInside) {
  Zone zone(i_isolate()->allocator(), ZONE_NAME);
  Factory* factory = i_isolate()->factory();
  HandleScope scope(i_isolate());

  regexp::BytecodeGenerator orig(i_isolate(), &zone,
                                 regexp::RegExpMacroAssembler::LATIN1);
  regexp::BytecodeGenerator opt(i_isolate(), &zone,
                                regexp::RegExpMacroAssembler::LATIN1);

  {
    Label dummy_before, dummy_after, dummy_inside;
    CreatePeepholeLabelFixupsInsideBytecode(&opt, &dummy_before, &dummy_after,
                                            &dummy_inside);
  }
  Label dummy_before, dummy_after, dummy_inside;
  CreatePeepholeLabelFixupsInsideBytecode(&orig, &dummy_before, &dummy_after,
                                          &dummy_inside);

  CHECK_EQ(0x00, dummy_before.pos());
  CHECK_EQ(0x30, dummy_inside.pos());
  CHECK_EQ(0x40, dummy_after.pos());

  const Label* labels[] = {&dummy_before, &dummy_after, &dummy_inside};
  const int label_positions[4][3] = {
      {0x08, 0x48},  // dummy_before
      {0x10, 0x50},  // dummy after
      {0x18, 0x58}   // dummy inside
  };

  DirectHandle<String> source = factory->NewStringFromStaticChars("dummy");

  v8_flags.regexp_peephole_optimization.Set(false);
  DirectHandle<TrustedByteArray> array = TrustedCast<TrustedByteArray>(
      orig.GetCode(CreateRegExpData(i_isolate(), source), {}));

  for (int label_idx = 0; label_idx < 3; label_idx++) {
    for (int pos_idx = 0; pos_idx < 2; pos_idx++) {
      CHECK_EQ(labels[label_idx]->pos(),
               array->get(label_positions[label_idx][pos_idx]));
    }
  }

  v8_flags.regexp_peephole_optimization.Set(true);
  DirectHandle<TrustedByteArray> array_optimized =
      TrustedCast<TrustedByteArray>(
          opt.GetCode(CreateRegExpData(i_isolate(), source), {}));

  const int pos_fixups[] = {
      0,  // Position before optimization should be unchanged.
      4,  // Position after first replacement should be 4 (optimized size (20) -
          // original size (32) + preserve length (16)).
  };
  const int target_fixups[] = {
      0,  // dummy_before should be unchanged
      4,  // dummy_inside should be 4
      4   // dummy_after should be 4
  };

  for (int label_idx = 0; label_idx < 3; label_idx++) {
    for (int pos_idx = 0; pos_idx < 2; pos_idx++) {
      int label_pos = label_positions[label_idx][pos_idx] + pos_fixups[pos_idx];
      int jump_address =
          *reinterpret_cast<uint32_t*>(array_optimized->begin() + label_pos);
      int expected_jump_address =
          labels[label_idx]->pos() + target_fixups[label_idx];
      CHECK_EQ(expected_jump_address, jump_address);
    }
  }
}

void CreatePeepholeLabelFixupsComplexBytecode(regexp::RegExpMacroAssembler* m,
                                              Label* dummy_before,
                                              Label* dummy_between,
                                              Label* dummy_after,
                                              Label* dummy_inside) {
  Label loop1, loop2;
  m->Bind(dummy_before);
  m->LoadCurrentCharacter(0, dummy_before);
  m->CheckCharacter('a', dummy_between);
  m->CheckCharacter('b', dummy_after);
  m->CheckCharacter('c', dummy_inside);
  m->Bind(&loop1);
  m->LoadCurrentCharacter(0, nullptr, true);
  m->CheckCharacter('x', nullptr);
  m->CheckCharacter('y', nullptr);
  m->AdvanceCurrentPosition(1);
  m->GoTo(&loop1);
  m->Bind(dummy_between);
  m->LoadCurrentCharacter(0, dummy_before);
  m->CheckCharacter('a', dummy_between);
  m->CheckCharacter('b', dummy_after);
  m->CheckCharacter('c', dummy_inside);
  m->Bind(&loop2);
  m->LoadCurrentCharacter(0, nullptr, true);
  m->CheckCharacter('x', nullptr);
  m->Bind(dummy_inside);
  m->CheckCharacter('y', nullptr);
  m->AdvanceCurrentPosition(1);
  m->GoTo(&loop2);
  m->Bind(dummy_after);
  m->LoadCurrentCharacter(0, dummy_before);
  m->CheckCharacter('a', dummy_between);
  m->CheckCharacter('b', dummy_after);
  m->CheckCharacter('c', dummy_inside);
}

TEST_F(RegExpTest, PeepholeLabelFixupsComplex) {
  Zone zone(i_isolate()->allocator(), ZONE_NAME);
  Factory* factory = i_isolate()->factory();
  HandleScope scope(i_isolate());

  regexp::BytecodeGenerator orig(i_isolate(), &zone,
                                 regexp::RegExpMacroAssembler::LATIN1);
  regexp::BytecodeGenerator opt(i_isolate(), &zone,
                                regexp::RegExpMacroAssembler::LATIN1);

  {
    Label dummy_before, dummy_between, dummy_after, dummy_inside;
    CreatePeepholeLabelFixupsComplexBytecode(
        &opt, &dummy_before, &dummy_between, &dummy_after, &dummy_inside);
  }
  Label dummy_before, dummy_between, dummy_after, dummy_inside;
  CreatePeepholeLabelFixupsComplexBytecode(&orig, &dummy_before, &dummy_between,
                                           &dummy_after, &dummy_inside);

  CHECK_EQ(0x00, dummy_before.pos());
  CHECK_EQ(0x48, dummy_between.pos());
  CHECK_EQ(0x80, dummy_inside.pos());
  CHECK_EQ(0x90, dummy_after.pos());

  const Label* labels[] = {&dummy_before, &dummy_between, &dummy_after,
                           &dummy_inside};
  const int label_positions[4][3] = {
      {0x08, 0x50, 0x98},  // dummy_before
      {0x10, 0x58, 0xa0},  // dummy between
      {0x18, 0x60, 0xa8},  // dummy after
      {0x20, 0x68, 0xb0}   // dummy inside
  };

  DirectHandle<String> source = factory->NewStringFromStaticChars("dummy");

  v8_flags.regexp_peephole_optimization.Set(false);
  DirectHandle<TrustedByteArray> array = TrustedCast<TrustedByteArray>(
      orig.GetCode(CreateRegExpData(i_isolate(), source), {}));

  for (int label_idx = 0; label_idx < 4; label_idx++) {
    for (int pos_idx = 0; pos_idx < 3; pos_idx++) {
      CHECK_EQ(labels[label_idx]->pos(),
               array->get(label_positions[label_idx][pos_idx]));
    }
  }

  v8_flags.regexp_peephole_optimization.Set(true);
  DirectHandle<TrustedByteArray> array_optimized =
      TrustedCast<TrustedByteArray>(
          opt.GetCode(CreateRegExpData(i_isolate(), source), {}));

  const int pos_fixups[] = {
      0,    // Position before optimization should be unchanged.
      -12,  // Position after first replacement should be -12 (optimized size =
            // 20 - 32 = original size).
      -8    // Position after second replacement should be -8 (-12 from first
            // optimization -12 from second optimization + 16 preserved
            // bytecodes).
  };
  const int target_fixups[] = {
      0,    // dummy_before should be unchanged
      -12,  // dummy_between should be -12
      -8,   // dummy_inside should be -8
      -8    // dummy_after should be -8
  };

  for (int label_idx = 0; label_idx < 4; label_idx++) {
    for (int pos_idx = 0; pos_idx < 3; pos_idx++) {
      int label_pos = label_positions[label_idx][pos_idx] + pos_fixups[pos_idx];
      int jump_address =
          *reinterpret_cast<uint32_t*>(array_optimized->begin() + label_pos);
      int expected_jump_address =
          labels[label_idx]->pos() + target_fixups[label_idx];
      CHECK_EQ(expected_jump_address, jump_address);
    }
  }
}

// Regression test for crbug.com/511290389. The peephole optimizer writes
// kSkipUntilOneOfMasked.on_match2 (and the corresponding kSkipUntilOneOfMasked3
// operand) via OverwriteValue, which used to bypass jump_edges_ tracking. When
// a later peephole pass shrunk bytecode ahead of such an instruction and the
// instruction itself was forwarded verbatim via EmitRawBytecodeStream, FixJumps
// had no record of the operand and left it pointing past the end of the final
// bytecode array. CodeGenerator::PreVisitBytecodes then indexed labels_[] and
// jump_targets_ with that stale offset.
//
// The bytecode below takes three optimizing passes to reach a fixed point:
//   pass 1: AdvanceCurrentPosition+GoTo  -> AdvanceCpAndGoto
//   pass 2: header (LCC+CBIT+ACAG)       -> SkipUntilBitInTable   (region A)
//           CP+L4CU+AC4C+ACAG+AC4C+ACN4C -> SkipUntilOneOfMasked  (region B)
//   pass 3: SkipUntilBitInTable+...      -> SkipUntilOneOfMasked3 (region A)
// Two region-A copies before region B make pass 3 shrink 80 bytes total, which
// is enough to push a stale on_match2 past the end of the buffer.
namespace {

void EmitMasked3PrecursorRegion(regexp::RegExpMacroAssembler* m,
                                Handle<ByteArray> bit_table) {
  // Region A precursor for SkipUntilOneOfMasked3. The SkipUntilBitInTable
  // header is itself peephole-derived (LCC+CBIT+ACAG) so that the Masked3 fold
  // is delayed to pass 3.
  Label start, after_loop, bc4, bc5;
  m->Bind(&start);
  m->LoadCurrentCharacter(0, &after_loop, true);
  m->CheckBitInTable(bit_table, nullptr);
  m->AdvanceCurrentPosition(1);
  m->GoTo(&start);
  m->Bind(&after_loop);
  m->LoadCurrentCharacter(0, nullptr, true, 4, 4);
  m->CheckCharacterAfterAnd(0x61626364, 0xffffffff, &bc5);
  m->Bind(&bc4);
  m->AdvanceCurrentPosition(1);
  m->GoTo(&start);
  m->Bind(&bc5);
  m->LoadCurrentCharacter(0, &bc4, true, 4);
  m->CheckCharacterAfterAnd(0x65666768, 0xffffffff, nullptr);
  m->CheckCharacterAfterAnd(0x696a6b6c, 0xffffffff, nullptr);
  m->CheckNotCharacterAfterAnd(0x6d6e6f70, 0xffffffff, &bc4);
}

void EmitMaskedPrecursorRegion(regexp::RegExpMacroAssembler* m) {
  // Region B precursor for SkipUntilOneOfMasked. Folds in pass 2 and emits
  // on_match2 via kOffsetAfterSequence.
  Label start, second, adv;
  m->Bind(&start);
  m->LoadCurrentCharacter(0, nullptr, true, 4, 4);
  m->CheckCharacterAfterAnd(0x61616161, 0xffffffff, &second);
  m->Bind(&adv);
  m->AdvanceCurrentPosition(1);
  m->GoTo(&start);
  m->Bind(&second);
  m->CheckCharacterAfterAnd(0x62626262, 0xffffffff, nullptr);
  m->CheckNotCharacterAfterAnd(0x63636363, 0xffffffff, &adv);
}

}  // namespace

TEST_F(RegExpTest, PeepholeOffsetAfterSequenceTrackedAcrossPasses) {
  Zone zone(i_isolate()->allocator(), ZONE_NAME);
  Factory* factory = i_isolate()->factory();
  HandleScope scope(i_isolate());

  regexp::BytecodeGenerator opt(i_isolate(), &zone,
                                regexp::RegExpMacroAssembler::LATIN1);
  Handle<ByteArray> bit_table = factory->NewByteArray(
      regexp::RegExpMacroAssembler::kTableSize, AllocationType::kOld);
  for (uint32_t i = 0; i < regexp::RegExpMacroAssembler::kTableSize; i++) {
    bit_table->set(i, 0);
  }
  EmitMasked3PrecursorRegion(&opt, bit_table);
  EmitMasked3PrecursorRegion(&opt, bit_table);
  EmitMaskedPrecursorRegion(&opt);

  DirectHandle<String> source = factory->NewStringFromStaticChars("dummy");

  v8_flags.regexp_peephole_optimization.Set(true);
  DirectHandle<TrustedByteArray> array_optimized =
      TrustedCast<TrustedByteArray>(
          opt.GetCode(CreateRegExpData(i_isolate(), source), {}));
  const uint32_t length_optimized = array_optimized->length().value();

  // Find the SkipUntilOneOfMasked emitted by pass 2 and verify its on_match2
  // operand was properly remapped through the pass-3 shrink. A stale offset
  // would point past the end of the buffer and trigger an OOB write in
  // CodeGenerator::PreVisitBytecodes during tier-up.
  uint32_t pc = 0;
  bool found = false;
  while (pc < length_optimized) {
    REB bc = GetBytecode(array_optimized, pc);
    if (bc == REB::kSkipUntilOneOfMasked) {
      using Ops = regexp::BytecodeOperands<REB::kSkipUntilOneOfMasked>;
      constexpr int kOnMatch2Off = Ops::Offset(Ops::Operand::on_match2);
      uint32_t on_match2 = *reinterpret_cast<uint32_t*>(
          array_optimized->begin() + pc + kOnMatch2Off);
      CHECK_LT(on_match2, length_optimized);
      CHECK(regexp::Bytecodes::IsValidJumpTarget(
          array_optimized->begin()[on_match2]));
      found = true;
    }
    pc += regexp::Bytecodes::Size(bc);
  }
  CHECK(found);
}

TEST_F(RegExpTestWithContext, UnicodePropertyEscapeCodeSize) {
  FlagScope<bool> f(&v8_flags.regexp_tier_up, false);

  v8::HandleScope scope(isolate());
  i::DirectHandle<i::JSRegExp> re = Utils::OpenDirectHandle(
      *RunJS("const r = /\\p{L}\\p{L}\\p{L}/u; r.exec('\\u200b'); r;")
           .As<v8::RegExp>());

  static constexpr int kMaxSize = 200 * KB;
  static constexpr bool kIsNotLatin1 = false;

  Tagged<RegExpData> data = re->data(i_isolate());
  Tagged<IrRegExpData> re_data = TrustedCast<IrRegExpData>(data);

  if (re_data->has_bytecode(kIsNotLatin1)) {
    // On x64, excessive inlining produced >250KB.
    CHECK_LT(re_data->bytecode(kIsNotLatin1)->AllocatedSize(), kMaxSize);
  } else if (re_data->has_code(kIsNotLatin1)) {
    Tagged<Code> code = re_data->code(i_isolate(), kIsNotLatin1);
    // On x64, excessive inlining produced >360KB.
    CHECK_LT(code->Size(), kMaxSize);
    CHECK_EQ(code->kind(), CodeKind::REGEXP);
  } else {
    UNREACHABLE();
  }
}

namespace {

struct RegExpExecData {
  i::Isolate* isolate;
  i::Handle<i::JSRegExp> regexp;
  i::Handle<i::String> subject;
};

i::DirectHandle<i::Object> RegExpExec(const RegExpExecData* d) {
  return i::RegExp::Exec_Single(
             d->isolate,
             i::direct_handle(d->regexp->data(d->isolate), d->isolate),
             d->subject, 0, d->isolate->regexp_last_match_info())
      .ToHandleChecked();
}

void ReenterRegExp(v8::Isolate* isolate, void* data) {
  RegExpExecData* d = static_cast<RegExpExecData*>(data);
  i::DirectHandle<i::Object> result = RegExpExec(d);
  CHECK(IsNull(*result));
}

}  // namespace

// Tests reentrant irregexp calls.
TEST_F(RegExpTestWithContext, RegExpInterruptReentrantExecution) {
  CHECK(!v8_flags.jitless);
  v8_flags.regexp_tier_up.Set(false);  // Enter irregexp, not the interpreter.

  v8::HandleScope scope(isolate());

  RegExpExecData d;
  d.isolate = reinterpret_cast<i::Isolate*>(isolate());
  d.regexp = v8::Utils::OpenHandle(
      *v8::RegExp::New(context(), NewString("(a*)*x"), v8::RegExp::kNone)
           .ToLocalChecked());
  d.subject = v8::Utils::OpenHandle(*NewString("aaaa"));

  isolate()->RequestInterrupt(&ReenterRegExp, &d);

  i::DirectHandle<i::Object> result = RegExpExec(&d);
  CHECK(IsNull(*result));
}

TEST_F(RegExpTest, QuickCheckDeterminesPerfectly) {
  Zone zone(i_isolate()->allocator(), ZONE_NAME);

  // Create an EndNode to serve as the successor.
  regexp::EndNode* accept = zone.New<regexp::EndNode>(regexp::EndNode::ACCEPT,
                                                      regexp::Flags(), &zone);

  auto check_determines_perfectly =
      [&](ZoneList<regexp::CharacterRange>* ranges, bool is_one_byte) {
        regexp::TextNode* node = regexp::TextNode::CreateForCharacterRanges(
            &zone, ranges, false, accept, regexp::Flags());
        regexp::Compiler compiler(i_isolate(), &zone, 0, regexp::Flags(),
                                  is_one_byte);
        regexp::QuickCheckDetails details(1);
        node->GetQuickCheckDetails(&details, &compiler, 0, false,
                                   regexp::Node::kRecursionBudget);
        return details.positions(0)->determines_perfectly;
      };

  // 1. Singleton range 'a' (always perfect)
  {
    ZoneList<regexp::CharacterRange>* ranges =
        zone.New<ZoneList<regexp::CharacterRange>>(1, &zone);
    ranges->Add(regexp::CharacterRange::Singleton('a'), &zone);
    EXPECT_TRUE(check_determines_perfectly(ranges, true));
  }

  // 2. Disjoint ranges containing 'a' and 'A' (perfect, differing in 1 bit:
  // 0x20)
  {
    ZoneList<regexp::CharacterRange>* ranges =
        zone.New<ZoneList<regexp::CharacterRange>>(2, &zone);
    ranges->Add(regexp::CharacterRange::Singleton('a'), &zone);
    ranges->Add(regexp::CharacterRange::Singleton('A'), &zone);
    EXPECT_TRUE(check_determines_perfectly(ranges, true));
  }

  // 3. Disjoint ranges 'a', 'A', 'b', 'B' (not perfect, zero bits = 3 (0x20,
  // 0x02, 0x01), combinations = 8, total = 4)
  {
    ZoneList<regexp::CharacterRange>* ranges =
        zone.New<ZoneList<regexp::CharacterRange>>(4, &zone);
    ranges->Add(regexp::CharacterRange::Singleton('a'), &zone);
    ranges->Add(regexp::CharacterRange::Singleton('A'), &zone);
    ranges->Add(regexp::CharacterRange::Singleton('b'), &zone);
    ranges->Add(regexp::CharacterRange::Singleton('B'), &zone);
    EXPECT_FALSE(check_determines_perfectly(ranges, true));
  }

  // 4. Non-canonical ranges that overlap but can be canonicalized into a
  // perfect check. E.g., 'a' and 'a' (redundant), or overlapping ranges like
  // [0, 2] and [1, 3] which canonicalize to [0, 3] (perfect, zero bits = 2)
  {
    ZoneList<regexp::CharacterRange>* ranges =
        zone.New<ZoneList<regexp::CharacterRange>>(2, &zone);
    ranges->Add(regexp::CharacterRange::Range(0, 2), &zone);
    ranges->Add(regexp::CharacterRange::Range(1, 3), &zone);
    // Canonicalized to [0, 3] (4 characters: 0, 1, 2, 3), zero bits = 2,
    // perfect! Without canonicalization, total_characters would be counted as 3
    // + 3 = 6, which != 4, and would fail determines_perfectly.
    EXPECT_TRUE(check_determines_perfectly(ranges, true));
  }

  // 5. Perfect single range [\x60-\x63] (diff = 3, contiguous block of trailing
  // 1s, starts at boundary)
  {
    ZoneList<regexp::CharacterRange>* ranges =
        zone.New<ZoneList<regexp::CharacterRange>>(1, &zone);
    ranges->Add(regexp::CharacterRange::Range(0x60, 0x63), &zone);
    EXPECT_TRUE(check_determines_perfectly(ranges, true));
  }

  // 6. Imperfect single range [\x61-\x62] (diff = 3, starts at incorrect
  // boundary, e.g. not aligned with block of 4)
  {
    ZoneList<regexp::CharacterRange>* ranges =
        zone.New<ZoneList<regexp::CharacterRange>>(1, &zone);
    ranges->Add(regexp::CharacterRange::Range(0x61, 0x62), &zone);
    EXPECT_FALSE(check_determines_perfectly(ranges, true));
  }

  // 7. Imperfect single range [\x60-\x62] (diff = 2, non-contiguous block of
  // trailing 1s, i.e. bit 0 is fixed)
  {
    ZoneList<regexp::CharacterRange>* ranges =
        zone.New<ZoneList<regexp::CharacterRange>>(1, &zone);
    ranges->Add(regexp::CharacterRange::Range(0x60, 0x62), &zone);
    EXPECT_FALSE(check_determines_perfectly(ranges, true));
  }
}

// The bug below is only reliably observable under sandbox hardware support,
// where the freed RegExpStack page is unmapped and a buggy JIT Push through
// the dangling BSP segfaults. On other builds the success-path BSP recovery
// hides the divergence.
#ifdef V8_ENABLE_SANDBOX_HARDWARE_SUPPORT

namespace {

// Runs from the prologue's stack_limit_hit handler via CheckStackGuardState ->
// HandleInterrupts -> InvokeApiInterruptCallbacks. Doubles the backtrack
// stack to force GrowStack to relocate the per-isolate buffer; under sandbox
// hardware support the freed page is unmapped (vas->FreePages -> munmap), so
// any subsequent JIT Push through a stale BSP faults.
void StalePrologueGrowStackInterrupt(v8::Isolate*, void* data) {
  auto* i_iso = static_cast<i::Isolate*>(data);
  i_iso->regexp_stack()->EnsureCapacity(i_iso->regexp_stack()->memory_size() *
                                        2);
}

}  // namespace

// Regression test for crbug.com/513298483. The native irregexp prologue's
// stack_limit_hit handler used to save/restore the backtrack_stackpointer with
// pushq/popq (x64, ia32) or via callee-saved registers (other arches) around
// CallCheckStackGuardState, instead of round-tripping it through
// RegExpStack::stack_pointer_. If the call ran an API interrupt that
// re-entered irregexp and grew the backtrack stack (freeing the original
// buffer), the restored register held a dangling pointer that subsequent
// Push() operations wrote through. The fix replaces the push/pop with
// Store/LoadRegExpStackPointerToMemory on every port, mirroring
// check_preempt_label_.
TEST_F(RegExpTestWithContext, RegExpInterruptStalePrologueBacktrackPointer) {
  if (v8_flags.jitless) return;
  v8_flags.regexp_tier_up_ticks.Set(0);  // Compile to native on first exec.

  v8::HandleScope scope(isolate());
  i::Isolate* i_iso = i_isolate();

  // Pre-grow the per-isolate backtrack stack so EnsureCapacity in the
  // interrupt actually frees a heap buffer (rather than transitioning off the
  // static stack).
  i_iso->regexp_stack()->EnsureCapacity(2 * i::KB);

  isolate()->RequestInterrupt(&StalePrologueGrowStackInterrupt, i_iso);

  // Any regexp that hits the prologue's stack_limit_hit path will do.
  i::DirectHandle<i::JSRegExp> regexp = v8::Utils::OpenDirectHandle(
      *v8::RegExp::New(context(), NewString("(a|b)(a|b)(a|b)c"),
                       v8::RegExp::kNone)
           .ToLocalChecked());
  i::DirectHandle<i::String> subject =
      v8::Utils::OpenDirectHandle(*NewString("aaac"));

  i::DirectHandle<i::Object> result =
      i::RegExp::Exec_Single(i_iso,
                             i::direct_handle(regexp->data(i_iso), i_iso),
                             subject, 0, i_iso->regexp_last_match_info())
          .ToHandleChecked();
  USE(result);
}

#endif  // V8_ENABLE_SANDBOX_HARDWARE_SUPPORT

namespace {

const char kOneByteSubjectString[] = {
    'a', 'a', 'a', 'a', 'a', 'a', 'a', 'a', 'a', 'a', 'a', 'a',
    'a', 'a', 'a', 'a', 'a', 'a', 'a', 'a', 'a', 'a', 'a', 'a',
    'a', 'a', 'a', 'a', 'a', 'a', 'a', 'a', 'a', 'a', 'a', '\0'};
const uint16_t kTwoByteSubjectString[] = {
    0xCF80, 'a', 'a', 'a', 'a', 'a', 'a', 'a', 'a', 'a', 'a', 'a',
    'a',    'a', 'a', 'a', 'a', 'a', 'a', 'a', 'a', 'a', 'a', 'a',
    'a',    'a', 'a', 'a', 'a', 'a', 'a', 'a', 'a', 'a', 'a', '\0'};

const int kSubjectStringLength = arraysize(kOneByteSubjectString) - 1;
static_assert(arraysize(kOneByteSubjectString) ==
              arraysize(kTwoByteSubjectString));

class OneByteVectorResource : public v8::String::ExternalOneByteStringResource {
 public:
  explicit OneByteVectorResource(base::Vector<const char> vector)
      : data_(vector) {}
  ~OneByteVectorResource() override = default;
  size_t length() const override { return data_.length(); }
  const char* data() const override { return data_.begin(); }
  void Dispose() override {}

 private:
  base::Vector<const char> data_;
};

class UC16VectorResource : public v8::String::ExternalStringResource {
 public:
  explicit UC16VectorResource(base::Vector<const base::uc16> vector)
      : data_(vector) {}
  ~UC16VectorResource() override = default;
  size_t length() const override { return data_.length(); }
  const base::uc16* data() const override { return data_.begin(); }
  void Dispose() override {}

 private:
  base::Vector<const base::uc16> data_;
};

OneByteVectorResource one_byte_string_resource(
    base::Vector<const char>(&kOneByteSubjectString[0], kSubjectStringLength));
UC16VectorResource two_byte_string_resource(base::Vector<const base::uc16>(
    &kTwoByteSubjectString[0], kSubjectStringLength));

// A regexp variant is compiled either to native code (the single-tier or
// tiered-up pipeline) or to bytecode (--regexp-interpret-all, or before
// tier-up in the two-tier pipeline). The transition test only cares whether a
// variant of the given encoding exists, so accept either form.
bool HasCompiledLatin1Variant(Tagged<IrRegExpData> data) {
  return data->has_latin1_code() || data->has_latin1_bytecode();
}
bool HasCompiledUc16Variant(Tagged<IrRegExpData> data) {
  return data->has_uc16_code() || data->has_uc16_bytecode();
}

class InterruptTest {
 public:
  InterruptTest(v8::Isolate* isolate, v8::Local<v8::Context> context)
      : i_thread(this),
        isolate_(isolate),
        context_(isolate, context),
        sem_(0),
        ran_test_body_(false),
        ran_to_completion_(false) {}

  void RunTest(v8::InterruptCallback test_body_fn) {
    v8::HandleScope handle_scope(isolate_);
    v8::Local<v8::RegExp> re =
        v8::RegExp::New(context_.Get(isolate_),
                        v8::String::NewFromUtf8Literal(isolate_, "((a*)*)*b"),
                        v8::RegExp::kNone)
            .ToLocalChecked();
    regexp_handle_.Reset(isolate_, re);
    i_thread.SetTestBody(test_body_fn);
    CHECK(i_thread.Start());
    TestBody();
    i_thread.Join();
  }

  static void InvokeMajorGC(v8::Isolate* isolate, void* data) {
    Isolate* i_isolate = reinterpret_cast<Isolate*>(isolate);
    v8::internal::InvokeAtomicMajorGC(i_isolate);
  }

  static void MakeSubjectOneByteExternal(v8::Isolate* isolate, void* data) {
    auto instance = reinterpret_cast<InterruptTest*>(data);
    v8::HandleScope scope(isolate);
    v8::Local<v8::String> string =
        v8::Local<v8::String>::New(isolate, instance->subject_string_handle_);
    // Externalizing strings is disallowed during API interrupts, but simulate
    // an externalization below to keep testing irregexp's subject reload path.
    CHECK(!string->CanMakeExternal(v8::String::Encoding::ONE_BYTE_ENCODING));
    CHECK(!string->MakeExternal(isolate, &one_byte_string_resource));
    Isolate::PauseApiInterruptScopeForTesting pause_interrupt(
        instance->i_isolate());
    CHECK(string->CanMakeExternal(v8::String::Encoding::ONE_BYTE_ENCODING));
    CHECK(string->MakeExternal(isolate, &one_byte_string_resource));
  }

  static void MakeSubjectTwoByteExternal(v8::Isolate* isolate, void* data) {
    auto instance = reinterpret_cast<InterruptTest*>(data);
    v8::HandleScope scope(isolate);
    v8::Local<v8::String> string =
        v8::Local<v8::String>::New(isolate, instance->subject_string_handle_);
    // Externalizing strings is disallowed during API interrupts, but simulate
    // an externalization below to keep testing irregexp's subject reload path.
    CHECK(!string->CanMakeExternal(v8::String::Encoding::TWO_BYTE_ENCODING));
    CHECK(!string->MakeExternal(isolate, &two_byte_string_resource));
    Isolate::PauseApiInterruptScopeForTesting pause_interrupt(
        instance->i_isolate());
    CHECK(string->CanMakeExternal(v8::String::Encoding::TWO_BYTE_ENCODING));
    CHECK(string->MakeExternal(isolate, &two_byte_string_resource));
  }

  static void TwoByteSubjectToOneByte(v8::Isolate* isolate, void* data) {
    auto instance = reinterpret_cast<InterruptTest*>(data);
    v8::HandleScope scope(isolate);
    Isolate* i_isolate = reinterpret_cast<Isolate*>(isolate);
    v8::Local<v8::RegExp> re = instance->regexp_handle_.Get(isolate);
    DirectHandle<JSRegExp> regexp = v8::Utils::OpenDirectHandle(*re);
    // We executed on a two-byte subject so far, so we expect only a two-byte
    // variant to be present.
    Tagged<IrRegExpData> re_data =
        CheckedCast<IrRegExpData>(regexp->data(i_isolate));
    CHECK(!HasCompiledLatin1Variant(re_data));
    CHECK(HasCompiledUc16Variant(re_data));

    // Transition the subject string to one-byte by internalizing it.
    // It already contains only one-byte characters.
    v8::Local<v8::String> string = instance->GetSubjectString();
    CHECK(!string->IsOneByte());
    CHECK(string->ContainsOnlyOneByte());
    // MakeThin is skipped during API interrupts, leaving the subject two-byte.
    string->InternalizeString(isolate);
    CHECK(!string->IsOneByte());
    // Simulate a ThinString transition to keep testing irregexp's encoding
    // change recovery path.
    {
      Isolate::PauseApiInterruptScopeForTesting pause_interrupt(i_isolate);
      string->InternalizeString(isolate);
    }
    CHECK(string->IsOneByte());
  }

  static void IterateStack(v8::Isolate* isolate, void* data) {
    v8::HandleScope scope(isolate);

    Isolate* i_isolate = reinterpret_cast<Isolate*>(isolate);
    v8::RegisterState state;
#if defined(USE_SIMULATOR)
    SimulatorHelper simulator_helper;
    if (!simulator_helper.Init(isolate)) return;
    simulator_helper.FillRegisters(&state);
#else
    state.pc = nullptr;
    state.fp = &state;
    state.sp = &state;
#endif

    StackFrameIteratorForProfilerForTesting it(
        i_isolate, reinterpret_cast<Address>(state.pc),
        reinterpret_cast<Address>(state.fp),
        reinterpret_cast<Address>(state.sp),
        reinterpret_cast<Address>(state.lr), i_isolate->js_entry_sp());

    for (; !it.done(); it.Advance()) {
      // Ideally we'd access the frame a bit (doesn't matter how); but this
      // iterator is very limited in what it may access, and prints run into
      // DCHECKs. So we can't do this:
      // it.frame()->Print(&accumulator, i::StackFrame::OVERVIEW,
      //                   frame_index++);
    }
  }

  void SetOneByteSubjectString() {
    v8::HandleScope handle_scope(isolate_);
    Isolate* i_isolate = this->i_isolate();
    // The string must be in old space to support externalization.
    DirectHandle<String> i_one_byte_string =
        i_isolate->factory()->NewStringFromAsciiChecked(
            &kOneByteSubjectString[0], AllocationType::kOld);
    SetSubjectString(v8::Utils::ToLocal(i_one_byte_string));
  }

  void SetTwoByteSubjectString() {
    v8::HandleScope handle_scope(isolate_);
    Isolate* i_isolate = this->i_isolate();
    // The string must be in old space to support externalization.
    DirectHandle<String> i_two_byte_string =
        i_isolate->factory()
            ->NewStringFromTwoByte(
                base::Vector<const base::uc16>(&kTwoByteSubjectString[0],
                                               kSubjectStringLength),
                AllocationType::kOld)
            .ToHandleChecked();
    SetSubjectString(v8::Utils::ToLocal(i_two_byte_string));
  }

  void SetSubjectString(v8::Local<v8::String> subject) {
    v8::Local<v8::Context> context = context_.Get(isolate_);
    context->Global()
        ->Set(context,
              v8::String::NewFromUtf8Literal(isolate_, "subject_string"),
              subject)
        .FromJust();
    subject_string_handle_.Reset(isolate_, subject);
  }

  v8::Local<v8::String> GetSubjectString() const {
    return subject_string_handle_.Get(isolate_);
  }

  v8::Local<v8::RegExp> GetRegExp() const {
    return regexp_handle_.Get(isolate_);
  }

  Isolate* i_isolate() const { return reinterpret_cast<Isolate*>(isolate_); }

 private:
  static void SignalSemaphore(v8::Isolate* isolate, void* data) {
    reinterpret_cast<InterruptTest*>(data)->sem_.Signal();
  }

  void TestBody() {
    CHECK(!ran_test_body_.load());
    CHECK(!ran_to_completion_.load());

    DCHECK(!subject_string_handle_.IsEmpty());

    v8::TryCatch try_catch(isolate_);

    isolate_->RequestInterrupt(&SignalSemaphore, this);
    v8::MaybeLocal<v8::Value> result = regexp_handle_.Get(isolate_)->Exec(
        context_.Get(isolate_), subject_string_handle_.Get(isolate_));
    CHECK(result.IsEmpty());

    CHECK(try_catch.HasTerminated());
    CHECK(ran_test_body_.load());
    CHECK(ran_to_completion_.load());
    isolate_->CancelTerminateExecution();
  }

  class InterruptThread : public base::Thread {
   public:
    explicit InterruptThread(InterruptTest* test)
        : Thread(Options("InterruptTest")), test_(test) {}

    void Run() override {
      CHECK_NOT_NULL(test_body_fn_);

      // Wait for JS execution to start.
      test_->sem_.Wait();

      // Sleep for a bit to allow irregexp execution to start up, then run the
      // test body.
      base::OS::Sleep(base::TimeDelta::FromMilliseconds(50));
      test_->isolate_->RequestInterrupt(&RunTestBody, test_);
      test_->isolate_->RequestInterrupt(&SignalSemaphore, test_);

      // Wait for the scheduled interrupt to signal.
      test_->sem_.Wait();

      // Sleep again to resume irregexp execution, then terminate.
      base::OS::Sleep(base::TimeDelta::FromMilliseconds(50));
      test_->ran_to_completion_.store(true);
      test_->isolate_->TerminateExecution();
    }

    static void RunTestBody(v8::Isolate* isolate, void* data) {
      auto instance = reinterpret_cast<InterruptTest*>(data);
      instance->i_thread.test_body_fn_(isolate, data);
      instance->ran_test_body_.store(true);
    }

    void SetTestBody(v8::InterruptCallback callback) {
      test_body_fn_ = callback;
    }

   private:
    v8::InterruptCallback test_body_fn_;
    InterruptTest* test_;
  };

  // Interrupt tests rely on quirks of the backtracking engine to trigger
  // pattern execution long enough s.t. we can reliably trigger an interrupt
  // while the regexp code is still executing.
  FlagScope<bool> fallback_flag_{
      &v8_flags.enable_experimental_regexp_engine_on_excessive_backtracks,
      false};

  InterruptThread i_thread;

  v8::Isolate* isolate_;
  v8::Global<v8::Context> context_;
  base::Semaphore sem_;  // Coordinates between main and interrupt threads.

  v8::Persistent<v8::String> subject_string_handle_;
  v8::Persistent<v8::RegExp> regexp_handle_;

  std::atomic<bool> ran_test_body_;
  std::atomic<bool> ran_to_completion_;
};

}  // namespace

TEST_F(RegExpTestWithContext, InterruptAndInvokeMajorGC) {
  // Move all movable objects on GC.
  FlagScope<bool> compact_flag(&v8_flags.compact_on_every_full_gc, true);
  InterruptTest test(isolate(), context());
  test.SetOneByteSubjectString();
  test.RunTest(InterruptTest::InvokeMajorGC);
}

TEST_F(RegExpTestWithContext, InterruptAndMakeSubjectOneByteExternal) {
  InterruptTest test(isolate(), context());
  test.SetOneByteSubjectString();
  test.RunTest(InterruptTest::MakeSubjectOneByteExternal);
}

TEST_F(RegExpTestWithContext, InterruptAndMakeSubjectTwoByteExternal) {
  InterruptTest test(isolate(), context());
  test.SetTwoByteSubjectString();
  test.RunTest(InterruptTest::MakeSubjectTwoByteExternal);
}

TEST_F(RegExpTestWithContext, InterruptAndIterateStack) {
  FlagScope<bool> tier_up_flag(&v8_flags.regexp_tier_up, false);
  InterruptTest test(isolate(), context());
  test.SetOneByteSubjectString();
  test.RunTest(InterruptTest::IterateStack);
}

TEST_F(RegExpTestWithContext,
       InterruptAndTransitionSubjectFromTwoByteToOneByte) {
  InterruptTest test(isolate(), context());
  Isolate* i_iso = test.i_isolate();
  HandleScope handle_scope(i_iso);
  // Internalize a one-byte copy of the two-byte string we are going to
  // internalize during the interrupt. This ensures that the two-byte string
  // transitions to a ThinString pointing to a one-byte string.
  v8::Local<v8::String> internalized_string =
      v8::String::NewFromUtf8(isolate(), &kOneByteSubjectString[1],
                              v8::NewStringType::kInternalized,
                              kSubjectStringLength - 1)
          .ToLocalChecked();
  CHECK(internalized_string->IsOneByte());

  test.SetTwoByteSubjectString();
  v8::Local<v8::String> string = test.GetSubjectString();
  CHECK(!string->IsOneByte());
  // Set the subject string as a substring of the original subject (containing
  // only one-byte characters).
  v8::Local<v8::Value> value =
      RunJS("subject_string = subject_string.substring(1)");
  test.SetSubjectString(value.As<v8::String>());
  CHECK(test.GetSubjectString()->ContainsOnlyOneByte());

  test.RunTest(InterruptTest::TwoByteSubjectToOneByte);
  // After the test, we expect that a one-byte variant has been installed
  // during the interrupt.
  DirectHandle<JSRegExp> regexp =
      v8::Utils::OpenDirectHandle(*test.GetRegExp());
  Tagged<IrRegExpData> data = CheckedCast<IrRegExpData>(regexp->data(i_iso));
  CHECK(HasCompiledLatin1Variant(data));
}

#undef CHECK_PARSE_ERROR
#undef CHECK_SIMPLE
#undef CHECK_MIN_MAX

}  // namespace regexp_unittest
}  // namespace internal
}  // namespace v8
