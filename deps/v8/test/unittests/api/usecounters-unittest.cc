// Copyright 2016 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "test/unittests/api/api-test-utils.h"

namespace v8 {
namespace internal {
namespace usecounters_unittest {

using UseCountersTest = ::v8::TestWithIsolate;

int* global_use_counts = nullptr;

void MockUseCounterCallback(v8::Isolate* isolate,
                            v8::Isolate::UseCounterFeature feature) {
  ++global_use_counts[feature];
}

TEST_F(UseCountersTest, AssigmentExpressionLHSIsCall) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope scope(isolate);
  LocalContext env;
  int use_counts[v8::Isolate::kUseCounterFeatureCount] = {};
  global_use_counts = use_counts;
  v8_isolate()->SetUseCounterCallback(MockUseCounterCallback);

  // AssignmentExpressions whose LHS is not a call do not increment counters
  CompileRun("function f(){ a = 0; a()[b] = 0; }");
  CHECK_EQ(0, use_counts[v8::Isolate::kAssigmentExpressionLHSIsCallInSloppy]);
  CHECK_EQ(0, use_counts[v8::Isolate::kAssigmentExpressionLHSIsCallInStrict]);
  CompileRun("function f(){ ++a; ++a()[b]; }");
  CHECK_EQ(0, use_counts[v8::Isolate::kAssigmentExpressionLHSIsCallInSloppy]);
  CHECK_EQ(0, use_counts[v8::Isolate::kAssigmentExpressionLHSIsCallInStrict]);
  CompileRun("function f(){ 'use strict'; a = 0; a()[b] = 0; }");
  CHECK_EQ(0, use_counts[v8::Isolate::kAssigmentExpressionLHSIsCallInSloppy]);
  CHECK_EQ(0, use_counts[v8::Isolate::kAssigmentExpressionLHSIsCallInStrict]);
  CompileRun("function f(){ 'use strict'; ++a; ++a()[b]; }");
  CHECK_EQ(0, use_counts[v8::Isolate::kAssigmentExpressionLHSIsCallInSloppy]);
  CHECK_EQ(0, use_counts[v8::Isolate::kAssigmentExpressionLHSIsCallInStrict]);

  // AssignmentExpressions whose LHS is a call increment the sloppy counter.
  CompileRun("function f(){ a() = 0; }");
  CHECK_NE(0, use_counts[v8::Isolate::kAssigmentExpressionLHSIsCallInSloppy]);
  CHECK_EQ(0, use_counts[v8::Isolate::kAssigmentExpressionLHSIsCallInStrict]);
  use_counts[v8::Isolate::kAssigmentExpressionLHSIsCallInSloppy] = 0;

  // UpdateExpressions whose LHS is a call increment the sloppy counter.
  CompileRun("function f(){ ++a(); }");
  CHECK_NE(0, use_counts[v8::Isolate::kAssigmentExpressionLHSIsCallInSloppy]);
  CHECK_EQ(0, use_counts[v8::Isolate::kAssigmentExpressionLHSIsCallInStrict]);
  use_counts[v8::Isolate::kAssigmentExpressionLHSIsCallInSloppy] = 0;

  global_use_counts = nullptr;
}

TEST_F(UseCountersTest, RegExpMatchIsTrueishOnNonJSRegExp) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope scope(isolate);
  LocalContext env;
  int use_counts[v8::Isolate::kUseCounterFeatureCount] = {};
  global_use_counts = use_counts;
  v8_isolate()->SetUseCounterCallback(MockUseCounterCallback);

  CompileRun("new RegExp(/./); new RegExp('');");
  CHECK_EQ(0, use_counts[v8::Isolate::kRegExpMatchIsTrueishOnNonJSRegExp]);
  CHECK_EQ(0, use_counts[v8::Isolate::kRegExpMatchIsFalseishOnJSRegExp]);

  CompileRun("let p = { [Symbol.match]: true }; new RegExp(p);");
  CHECK_EQ(1, use_counts[v8::Isolate::kRegExpMatchIsTrueishOnNonJSRegExp]);
  CHECK_EQ(0, use_counts[v8::Isolate::kRegExpMatchIsFalseishOnJSRegExp]);

  global_use_counts = nullptr;
}

TEST_F(UseCountersTest, RegExpMatchIsFalseishOnJSRegExp) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope scope(isolate);
  LocalContext env;
  int use_counts[v8::Isolate::kUseCounterFeatureCount] = {};
  global_use_counts = use_counts;
  v8_isolate()->SetUseCounterCallback(MockUseCounterCallback);

  CompileRun("new RegExp(/./); new RegExp('');");
  CHECK_EQ(0, use_counts[v8::Isolate::kRegExpMatchIsTrueishOnNonJSRegExp]);
  CHECK_EQ(0, use_counts[v8::Isolate::kRegExpMatchIsFalseishOnJSRegExp]);

  CompileRun("let p = /./; p[Symbol.match] = false; new RegExp(p);");
  CHECK_EQ(0, use_counts[v8::Isolate::kRegExpMatchIsTrueishOnNonJSRegExp]);
  CHECK_EQ(1, use_counts[v8::Isolate::kRegExpMatchIsFalseishOnJSRegExp]);

  global_use_counts = nullptr;
}

TEST_F(UseCountersTest, ObjectPrototypeHasElements) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope scope(isolate);
  LocalContext env;
  int use_counts[v8::Isolate::kUseCounterFeatureCount] = {};
  global_use_counts = use_counts;
  v8_isolate()->SetUseCounterCallback(MockUseCounterCallback);

  CompileRun("var o = {}; o[1] = 2;");
  CHECK_EQ(0, use_counts[v8::Isolate::kObjectPrototypeHasElements]);

  CompileRun("var o = {}; var p = {}; o.__proto__ = p; p[1] = 2;");
  CHECK_EQ(0, use_counts[v8::Isolate::kObjectPrototypeHasElements]);

  CompileRun("Object.prototype[0] = 2;");
  CHECK_EQ(1, use_counts[v8::Isolate::kObjectPrototypeHasElements]);

  global_use_counts = nullptr;
}

TEST_F(UseCountersTest, HoleyArrayReadthrough) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope scope(isolate);
  LocalContext env;
  int use_counts[v8::Isolate::kUseCounterFeatureCount] = {};
  global_use_counts = use_counts;
  v8_isolate()->SetUseCounterCallback(MockUseCounterCallback);

  // No readthrough: own property.
  CompileRun("var x = [1]; x[0];");
  CHECK_EQ(0, use_counts[v8::Isolate::kHoleyArrayReadthrough]);

  // Readthrough: hole in array, value on prototype.
  CompileRun("var x = [,1]; x.__proto__ = [2]; x[0];");
  CHECK_EQ(1, use_counts[v8::Isolate::kHoleyArrayReadthrough]);
  use_counts[v8::Isolate::kHoleyArrayReadthrough] = 0;

  // Readthrough: hole in array, no value on Object.prototype.
  CompileRun("var x = [,1]; x[0];");
  CHECK_EQ(0, use_counts[v8::Isolate::kHoleyArrayReadthrough]);
  use_counts[v8::Isolate::kHoleyArrayReadthrough] = 0;

  // Readthrough: hole in array, value on Object.prototype.
  CompileRun("var x = [,1]; Object.prototype[0] = 3; x[0];");
  CHECK_EQ(1, use_counts[v8::Isolate::kHoleyArrayReadthrough]);
  use_counts[v8::Isolate::kHoleyArrayReadthrough] = 0;

  // Readthrough: named property
  CompileRun("var x = []; Object.prototype.a = 3; x.a;");
  CHECK_EQ(0, use_counts[v8::Isolate::kHoleyArrayReadthrough]);
  use_counts[v8::Isolate::kHoleyArrayReadthrough] = 0;

  // No readthrough: not a JSArray.
  CompileRun("var x = {length: 1}; x.__proto__ = [4]; x[0];");
  CHECK_EQ(0, use_counts[v8::Isolate::kHoleyArrayReadthrough]);

  global_use_counts = nullptr;
}

TEST_F(UseCountersTest, ArrayPrototypeHasElements) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope scope(isolate);
  LocalContext env;
  int use_counts[v8::Isolate::kUseCounterFeatureCount] = {};
  global_use_counts = use_counts;
  v8_isolate()->SetUseCounterCallback(MockUseCounterCallback);

  CompileRun("var a = []; a[1] = 2;");
  CHECK_EQ(0, use_counts[v8::Isolate::kArrayPrototypeHasElements]);

  CompileRun("var a = []; var p = []; a.__proto__ = p; p[1] = 2;");
  CHECK_EQ(0, use_counts[v8::Isolate::kArrayPrototypeHasElements]);

  CompileRun("Array.prototype[1] = 2;");
  CHECK_EQ(1, use_counts[v8::Isolate::kArrayPrototypeHasElements]);

  global_use_counts = nullptr;
}

TEST_F(UseCountersTest, RegExpMatchAllUseCounters) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope scope(isolate);
  LocalContext env;
  int use_counts[v8::Isolate::kUseCounterFeatureCount] = {};
  global_use_counts = use_counts;
  v8_isolate()->SetUseCounterCallback(MockUseCounterCallback);

  // Normal RegExp matchAll: neither counter is triggered.
  CompileRun("/a/g[Symbol.matchAll]('a');");
  CHECK_EQ(0, use_counts[v8::Isolate::kRegExpCustomSpecies]);
  CHECK_EQ(0, use_counts[v8::Isolate::kRegExpMatcherFlagsMismatch]);

  // Object without custom species:
  CompileRun(
      "const re0 = { flags: 'g', constructor: RegExp };"
      "RegExp.prototype[Symbol.matchAll].call(re0, 'a');");
  CHECK_EQ(0, use_counts[v8::Isolate::kRegExpCustomSpecies]);
  CHECK_EQ(0, use_counts[v8::Isolate::kRegExpMatcherFlagsMismatch]);

  // Custom species returning a global RegExp:
  CompileRun(
      "function CustomSpecies(pattern, flags) { return new RegExp(pattern, "
      "flags); }"
      "const re1 = { flags: 'g', constructor: { [Symbol.species]: "
      "CustomSpecies } };"
      "RegExp.prototype[Symbol.matchAll].call(re1, 'a');");
  CHECK_EQ(1, use_counts[v8::Isolate::kRegExpCustomSpecies]);
  CHECK_EQ(0, use_counts[v8::Isolate::kRegExpMatcherFlagsMismatch]);

  // Custom species returning a non-global RegExp:
  CompileRun(
      "function NonGlobalSpecies() { return /(?:)/; }"
      "const re2 = { flags: 'g', constructor: { [Symbol.species]: "
      "NonGlobalSpecies } };"
      "RegExp.prototype[Symbol.matchAll].call(re2, 'a');");
  CHECK_EQ(2, use_counts[v8::Isolate::kRegExpCustomSpecies]);
  CHECK_EQ(1, use_counts[v8::Isolate::kRegExpMatcherFlagsMismatch]);

  // Custom species returning global RegExp with mismatched unicode flag:
  CompileRun(
      "function NonUnicodeSpecies() { return /a/g; }"
      "const re3 = { flags: 'gu', constructor: { [Symbol.species]: "
      "NonUnicodeSpecies } };"
      "RegExp.prototype[Symbol.matchAll].call(re3, 'a');");
  CHECK_EQ(3, use_counts[v8::Isolate::kRegExpCustomSpecies]);
  CHECK_EQ(2, use_counts[v8::Isolate::kRegExpMatcherFlagsMismatch]);

  // Custom species returning global RegExp when receiver is non-global:
  CompileRun(
      "function GlobalSpecies() { return /a/g; }"
      "const re4 = { flags: '', constructor: { [Symbol.species]: "
      "GlobalSpecies } };"
      "RegExp.prototype[Symbol.matchAll].call(re4, 'a');");
  CHECK_EQ(4, use_counts[v8::Isolate::kRegExpCustomSpecies]);
  CHECK_EQ(3, use_counts[v8::Isolate::kRegExpMatcherFlagsMismatch]);

  global_use_counts = nullptr;
}

TEST_F(UseCountersTest, RegExpSplitUseCounters) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope scope(isolate);
  LocalContext env;
  int use_counts[v8::Isolate::kUseCounterFeatureCount] = {};
  global_use_counts = use_counts;
  v8_isolate()->SetUseCounterCallback(MockUseCounterCallback);

  // Normal RegExp split: neither counter is triggered.
  CompileRun("/a/[Symbol.split]('a-a');");
  CHECK_EQ(0, use_counts[v8::Isolate::kRegExpCustomSpecies]);
  CHECK_EQ(0, use_counts[v8::Isolate::kRegExpMatcherFlagsMismatch]);

  // Custom species returning a sticky RegExp:
  CompileRun(
      "function CustomSpecies(pattern, flags) { return new RegExp(pattern, "
      "flags); }"
      "const re1 = { flags: '', constructor: { [Symbol.species]: "
      "CustomSpecies } };"
      "RegExp.prototype[Symbol.split].call(re1, 'a-a');");
  CHECK_EQ(1, use_counts[v8::Isolate::kRegExpCustomSpecies]);
  CHECK_EQ(0, use_counts[v8::Isolate::kRegExpMatcherFlagsMismatch]);

  // Custom species returning a non-sticky RegExp:
  CompileRun(
      "function NonStickySpecies() { return /a/; }"
      "const re2 = { flags: '', constructor: { [Symbol.species]: "
      "NonStickySpecies } };"
      "RegExp.prototype[Symbol.split].call(re2, 'a-a');");
  CHECK_EQ(2, use_counts[v8::Isolate::kRegExpCustomSpecies]);
  CHECK_EQ(1, use_counts[v8::Isolate::kRegExpMatcherFlagsMismatch]);

  // Custom species returning sticky RegExp with mismatched unicode flag:
  CompileRun(
      "function NonUnicodeSplitSpecies() { return /a/y; }"
      "const re3 = { flags: 'u', constructor: { [Symbol.species]: "
      "NonUnicodeSplitSpecies } };"
      "RegExp.prototype[Symbol.split].call(re3, 'a-a');");
  CHECK_EQ(3, use_counts[v8::Isolate::kRegExpCustomSpecies]);
  CHECK_EQ(2, use_counts[v8::Isolate::kRegExpMatcherFlagsMismatch]);

  global_use_counts = nullptr;
}

TEST_F(UseCountersTest, BigInt) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope scope(isolate);
  LocalContext env;
  int use_counts[v8::Isolate::kUseCounterFeatureCount] = {};
  global_use_counts = use_counts;
  v8_isolate()->SetUseCounterCallback(MockUseCounterCallback);

  CompileRun("1 + 2; '123'; new Int32Array(1); new Float64Array(1);");
  CHECK_EQ(0, use_counts[v8::Isolate::kBigInt]);

  CompileRun("123n;");
  CHECK_LT(0, use_counts[v8::Isolate::kBigInt]);
  use_counts[v8::Isolate::kBigInt] = 0;

  CompileRun("function f() { return 456n; } f();");
  CHECK_LT(0, use_counts[v8::Isolate::kBigInt]);
  use_counts[v8::Isolate::kBigInt] = 0;

  CompileRun("BigInt(123);");
  CHECK_EQ(1, use_counts[v8::Isolate::kBigInt]);
  use_counts[v8::Isolate::kBigInt] = 0;

  CompileRun("BigInt('456');");
  CHECK_EQ(1, use_counts[v8::Isolate::kBigInt]);
  use_counts[v8::Isolate::kBigInt] = 0;

  CompileRun("new BigInt64Array(1);");
  CHECK_EQ(1, use_counts[v8::Isolate::kBigInt]);
  use_counts[v8::Isolate::kBigInt] = 0;

  CompileRun("new BigUint64Array(1);");
  CHECK_EQ(1, use_counts[v8::Isolate::kBigInt]);
  use_counts[v8::Isolate::kBigInt] = 0;

  global_use_counts = nullptr;
}

TEST_F(UseCountersTest, ExtendingNonExtensibleWithPrivate) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope scope(isolate);
  LocalContext env;
  int use_counts[v8::Isolate::kUseCounterFeatureCount] = {};
  global_use_counts = use_counts;
  v8_isolate()->SetUseCounterCallback(MockUseCounterCallback);

  // When flag is disabled, extending non-extensible objects with private fields
  // increments kExtendingNonExtensibleWithPrivate. Extending a proxy with an
  // isExtensible trap increments kExtendingNonExtensibleWithPrivateProxyTrap.
  v8_flags.js_nonextensible_applies_to_private.Set(false);

  CompileRun(
      "class Base { constructor(o) { return o; } }\n"
      "class SubField extends Base { #x = 1; constructor(o) { super(o); } }\n"
      "class SubMethod extends Base {\n"
      "  #m() {}\n"
      "  constructor(o) { const fn = () => super(o); fn(); }\n"
      "}\n"
      "new SubField({});\n"
      "new SubMethod({});\n");
  CHECK_EQ(0, use_counts[v8::Isolate::kExtendingNonExtensibleWithPrivate]);
  CHECK_EQ(
      0, use_counts[v8::Isolate::kExtendingNonExtensibleWithPrivateProxyTrap]);

  CompileRun("new SubField(Object.preventExtensions({}));\n");
  CHECK_GT(use_counts[v8::Isolate::kExtendingNonExtensibleWithPrivate], 0);
  CHECK_EQ(
      0, use_counts[v8::Isolate::kExtendingNonExtensibleWithPrivateProxyTrap]);
  use_counts[v8::Isolate::kExtendingNonExtensibleWithPrivate] = 0;

  CompileRun("new SubField(new Proxy({}, {}));\n");
  CHECK_EQ(0, use_counts[v8::Isolate::kExtendingNonExtensibleWithPrivate]);
  CHECK_EQ(
      0, use_counts[v8::Isolate::kExtendingNonExtensibleWithPrivateProxyTrap]);

  CompileRun(
      "new SubField(new Proxy({}, { isExtensible() { return true; } }));\n");
  CHECK_EQ(0, use_counts[v8::Isolate::kExtendingNonExtensibleWithPrivate]);
  CHECK_GT(use_counts[v8::Isolate::kExtendingNonExtensibleWithPrivateProxyTrap],
           0);
  use_counts[v8::Isolate::kExtendingNonExtensibleWithPrivateProxyTrap] = 0;

  // Handler with an accessor must not trigger the accessor getter.
  CompileRun(
      "new SubField(new Proxy({}, { get isExtensible() { throw new Error(); } "
      "}));\n");
  CHECK_EQ(0, use_counts[v8::Isolate::kExtendingNonExtensibleWithPrivate]);
  CHECK_EQ(
      0, use_counts[v8::Isolate::kExtendingNonExtensibleWithPrivateProxyTrap]);

  CompileRun("new SubMethod(Object.preventExtensions({}));\n");
  CHECK_GT(use_counts[v8::Isolate::kExtendingNonExtensibleWithPrivate], 0);
  CHECK_EQ(
      0, use_counts[v8::Isolate::kExtendingNonExtensibleWithPrivateProxyTrap]);
  use_counts[v8::Isolate::kExtendingNonExtensibleWithPrivate] = 0;

  CompileRun("new SubMethod(new Proxy({}, {}));\n");
  CHECK_EQ(0, use_counts[v8::Isolate::kExtendingNonExtensibleWithPrivate]);
  CHECK_EQ(
      0, use_counts[v8::Isolate::kExtendingNonExtensibleWithPrivateProxyTrap]);

  CompileRun(
      "new SubMethod(new Proxy({}, { isExtensible() { return true; } }));\n");
  CHECK_EQ(0, use_counts[v8::Isolate::kExtendingNonExtensibleWithPrivate]);
  CHECK_GT(use_counts[v8::Isolate::kExtendingNonExtensibleWithPrivateProxyTrap],
           0);
  use_counts[v8::Isolate::kExtendingNonExtensibleWithPrivateProxyTrap] = 0;

  // When flag is enabled, attempting to extend non-extensible objects with
  // private fields also increments kExtendingNonExtensibleWithPrivate, and
  // proxies with an isExtensible trap increment
  // kExtendingNonExtensibleWithPrivateProxyTrap.
  v8_flags.js_nonextensible_applies_to_private.Set(true);

  CompileRun(
      "class Base2 { constructor(o) { return o; } }\n"
      "class SubField2 extends Base2 { #x = 1; constructor(o) { super(o); } }\n"
      "class SubMethod2 extends Base2 {\n"
      "  #m() {}\n"
      "  constructor(o) { const fn = () => super(o); fn(); }\n"
      "}\n");

  CompileRun(
      "try { new SubField2(Object.preventExtensions({})); } catch (e) {}\n");
  CHECK_GT(use_counts[v8::Isolate::kExtendingNonExtensibleWithPrivate], 0);
  CHECK_EQ(
      0, use_counts[v8::Isolate::kExtendingNonExtensibleWithPrivateProxyTrap]);
  use_counts[v8::Isolate::kExtendingNonExtensibleWithPrivate] = 0;

  CompileRun("try { new SubField2(new Proxy({}, {})); } catch (e) {}\n");
  CHECK_EQ(0, use_counts[v8::Isolate::kExtendingNonExtensibleWithPrivate]);
  CHECK_EQ(
      0, use_counts[v8::Isolate::kExtendingNonExtensibleWithPrivateProxyTrap]);

  CompileRun(
      "try { new SubField2(new Proxy({}, { isExtensible() { return true; } "
      "})); } catch (e) {}\n");
  CHECK_EQ(0, use_counts[v8::Isolate::kExtendingNonExtensibleWithPrivate]);
  CHECK_GT(use_counts[v8::Isolate::kExtendingNonExtensibleWithPrivateProxyTrap],
           0);
  use_counts[v8::Isolate::kExtendingNonExtensibleWithPrivateProxyTrap] = 0;

  CompileRun(
      "try { new SubMethod2(Object.preventExtensions({})); } catch (e) {}\n");
  CHECK_GT(use_counts[v8::Isolate::kExtendingNonExtensibleWithPrivate], 0);
  CHECK_EQ(
      0, use_counts[v8::Isolate::kExtendingNonExtensibleWithPrivateProxyTrap]);
  use_counts[v8::Isolate::kExtendingNonExtensibleWithPrivate] = 0;

  CompileRun("try { new SubMethod2(new Proxy({}, {})); } catch (e) {}\n");
  CHECK_EQ(0, use_counts[v8::Isolate::kExtendingNonExtensibleWithPrivate]);
  CHECK_EQ(
      0, use_counts[v8::Isolate::kExtendingNonExtensibleWithPrivateProxyTrap]);

  CompileRun(
      "try { new SubMethod2(new Proxy({}, { isExtensible() { return true; } "
      "})); } catch (e) {}\n");
  CHECK_EQ(0, use_counts[v8::Isolate::kExtendingNonExtensibleWithPrivate]);
  CHECK_GT(use_counts[v8::Isolate::kExtendingNonExtensibleWithPrivateProxyTrap],
           0);
  use_counts[v8::Isolate::kExtendingNonExtensibleWithPrivateProxyTrap] = 0;

  global_use_counts = nullptr;
}

TEST_F(UseCountersTest, IteratorConcat) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope scope(isolate);
  LocalContext env;
  int use_counts[v8::Isolate::kUseCounterFeatureCount] = {};
  global_use_counts = use_counts;
  v8_isolate()->SetUseCounterCallback(MockUseCounterCallback);

  CompileRun("[1, 2].values().map(x => x).toArray();");
  CHECK_EQ(0, use_counts[v8::Isolate::kIteratorConcat]);

  CompileRun("Iterator.concat();");
  CHECK_EQ(1, use_counts[v8::Isolate::kIteratorConcat]);
  use_counts[v8::Isolate::kIteratorConcat] = 0;

  CompileRun("[...Iterator.concat([1, 2], [3])];");
  CHECK_EQ(1, use_counts[v8::Isolate::kIteratorConcat]);
  use_counts[v8::Isolate::kIteratorConcat] = 0;

  CompileRun("try { Iterator.concat(1); } catch (e) {}");
  CHECK_EQ(1, use_counts[v8::Isolate::kIteratorConcat]);
  use_counts[v8::Isolate::kIteratorConcat] = 0;

  global_use_counts = nullptr;
}

TEST_F(UseCountersTest, MathSumPrecise) {
  v8::Isolate* isolate = v8_isolate();
  v8::HandleScope scope(isolate);
  LocalContext env;
  int use_counts[v8::Isolate::kUseCounterFeatureCount] = {};
  global_use_counts = use_counts;
  v8_isolate()->SetUseCounterCallback(MockUseCounterCallback);

  CompileRun("Math.max(1, 2); Math.abs(-1);");
  CHECK_EQ(0, use_counts[v8::Isolate::kMathSumPrecise]);

  CompileRun("Math.sumPrecise([1, 2, 3]);");
  CHECK_EQ(1, use_counts[v8::Isolate::kMathSumPrecise]);
  use_counts[v8::Isolate::kMathSumPrecise] = 0;

  CompileRun("Math.sumPrecise([0.1, 0.2]);");
  CHECK_EQ(1, use_counts[v8::Isolate::kMathSumPrecise]);
  use_counts[v8::Isolate::kMathSumPrecise] = 0;

  CompileRun("try { Math.sumPrecise(null); } catch (e) {}");
  CHECK_EQ(1, use_counts[v8::Isolate::kMathSumPrecise]);
  use_counts[v8::Isolate::kMathSumPrecise] = 0;

  global_use_counts = nullptr;
}

}  // namespace usecounters_unittest
}  // namespace internal
}  // namespace v8
