// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "experimental/redline/commands/selftest_self_diff.h"

#include <dirent.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "experimental/redline/base/file_util.h"
#include "experimental/redline/base/json_parser.h"
#include "experimental/redline/base/log.h"
#include "experimental/redline/base/time_util.h"
#include "experimental/redline/base/v8_runtime.h"
#include "experimental/redline/commands/command.h"
#include "experimental/redline/commands/selftest_wasm_helpers.h"
#include "experimental/redline/core/builder.h"
#include "experimental/redline/core/environment.h"
#include "experimental/redline/core/program.h"
#include "experimental/redline/core/random.h"
#include "experimental/redline/core/tunable.h"
#include "experimental/redline/engine/config.h"
#include "experimental/redline/engine/prelude.h"
#include "experimental/redline/exec/process_run.h"
#include "experimental/redline/exec/runner.h"
#include "experimental/redline/exec/target_options.h"
#include "experimental/redline/fast/ast.h"
#include "experimental/redline/fast/printer.h"
#include "experimental/redline/mutators/self_diff.h"

namespace redline {

namespace {

struct Case {
  const char* source;
  const char* reason;  // what SelfDiffRejectReason() returns for `f`
};

// Functions `f` that the purity filter must reject, with the reason.
const Case kRejected[] = {
    // Writes outside the function.
    {"let g = 0; function f(a) { g = a; return a; } f(1);", "free-write"},
    {"function f(a) { h = a; return a; } f(1);", "free-write"},
    {"const o = {}; function f(a) { o.x = a; return a; } f(1);", "free-write"},
    {"let g = 0; function f(a) { g++; return a; } f(1);", "free-write"},
    {"const o = {x: 1}; function f(a) { delete o.x; return a; } f(1);",
     "free-write"},
    {"let g; function f(a) { [g] = [a]; return a; } f(1);", "free-write"},
    {"let g; function f(a) { ({x: g} = a); return 1; } f({});", "free-write"},
    {"let g; function f(a) { for (g of a) {} return 1; } f([1]);",
     "free-write"},
    {"let g; function f(a) { for (g in a) {} return 1; } f({});", "free-write"},
    {"function f(a) { arguments[0] = 2; return a; } f(1);", "free-write"},
    {"const G = {}; function f(a) { return Object.assign(G, a); } f({});",
     "free-write"},
    {"const G = {}; function f(a) { Object.setPrototypeOf(G, a); return 1; } "
     "f({});",
     "free-write"},
    {"function g(o) { o.x = 1; return o; } "
     "function f(a) { return g(a).x; } f({});",
     "free-write"},
    // Time, the garbage collector, the tier and state of the isolate.
    {"function f(a) { return Math.random() + a; } f(1);", "global"},
    {"function f(a) { return Date.now() + a; } f(1);", "global"},
    {"function f(a) { return new Date(a); } f(1);", "global"},
    {"function f(a) { return performance.now() + a; } f(1);", "global"},
    {"function f(a) { return new WeakRef(a); } f({});", "global"},
    {"function f(a) { return new FinalizationRegistry(a); } f(1);", "global"},
    {"function f(a) { return new WeakMap().has(a); } f({});", "global"},
    {"function f(a) { return new WeakSet().has(a); } f({});", "global"},
    {"function f(a) { return new Error(a); } f(1);", "global"},
    {"function f(a) { return new Proxy(a, {}); } f({});", "global"},
    {"function f(a) { return Reflect.ownKeys(a); } f({});", "global"},
    {"function f(a) { return Atomics.load(a, 0); } f(1);", "global"},
    {"function f(a) { return new SharedArrayBuffer(a); } f(1);", "global"},
    {"function f(a) { return new Worker(a); } f(1);", "global"},
    {"function f(a) { return Realm.current() + a; } f(1);", "global"},
    {"function f(a) { return d8.file + a; } f(1);", "global"},
    {"function f(a) { return gc(), a; } f(1);", "global"},
    {"function f(a) { return redline(a); } f(1);", "global"},
    {"function f(a) { return fuzzilli(a); } f(1);", "global"},
    {"function f(a) { return Function(a); } f(1);", "global"},
    {"function f(a) { return globalThis.x + a; } f(1);", "global"},
    {"function f(a) { return RegExp.$1 + a; } f(1);", "global"},
    {"function f(a) { return (0, eval)(a); } f(1);", "callee"},
    {"function f(a) { return eval(a); } f(1);", "dynamic-scope"},
    {"function f(a) { with (a) { return 1; } } f({});", "dynamic-scope"},
    {"function f(a) { return %IsSmi(a); } f(1);", "native"},
    {"function f(a) { %DeoptimizeFunction(f); return a; } f(1);", "native"},
    {"function f(a) { return %GetOptimizationStatus(f) + a; } f(1);", "native"},
    {"function f(a) { return a; } %NeverOptimizeFunction(f); f(1);", "tier"},
    {"function f(a) { return a.stack; } f({});", "property"},
    {"function f(a) { return a.constructor; } f(1);", "property"},
    {"function f(a) { return f.caller; } f(1);", "property"},
    {"function f(a) { return a[\"constructor\"]; } f(1);", "property"},
    {"function f(a) { a.__proto__ = {}; return a; } f({});", "property"},
    {"function f(a) { return a.prototype; } f({});", "property"},
    // `this`, classes and other syntax that the filter does not examine.
    {"function f(a) { return this.x + a; } f(1);", "syntax"},
    {"function f(a) { return new.target; } f(1);", "syntax"},
    {"function f(a) { class C {} return a; } f(1);", "syntax"},
    {"function f(a) { return (async () => a)(); } f(1);", "syntax"},
    {"function f(a) { return (function*() { yield a; })(); } f(1);", "syntax"},
    {"async function f(a) { return a; } f(1);", "shape"},
    {"function* f(a) { yield a; } f(1);", "shape"},
    {"let f = function(a) { return a; }; f(1); f = null;", "binding"},
    {"function f(a) { a.x = 1; } f({});", "no-return"},
    // Calls that the filter cannot follow.
    {"function f(a, cb) { return cb(a); } f(1, 2);", "callee"},
    {"function f(a) { return print(a); } f(1);", "callee"},
    {"const o = {m() { return 1; }}; function f(a) { return o.m() + a; } f(1);",
     "callee"},
    {"function f(a) { return a[a.k](); } f({});", "callee"},
    {"function f(a) { return Object.prototype.toString.call(a); } f(1);",
     "callee"},
    {"function f(a) { return Promise.resolve(a); } f(1);", "callee"},
    {"function f(a) { return new Promise(a); } f(1);", "callee"},
    {"function f(a) { return a.b.call(a); } f({});", "property"},
    {"function f(a) { return a <= 0 ? 0 : f(a - 1); } f(3);", "recursion"},
    {"function g(a) { return f(a); } function f(a) { return a ? g(0) : 1; } "
     "f(1);",
     "recursion"},
    {"function a1(x) { return x; } function a2(x) { return a1(x); } "
     "function a3(x) { return a2(x); } function f(x) { return a3(x); } f(1);",
     "callee-depth"},
    // Functions passed as callbacks and mutating methods on callee parameters.
    {"function g(x) { return %IsBeingInterpreted() ? 1 : x; } "
     "function f(a) { return a.map(g); } f([1]);",
     "native"},
    {"let n = 0; function g(x) { n++; return x; } "
     "function f(a) { return a.map(g); } f([1]);",
     "free-write"},
    {"function f(a) { return a.map(f); } f([1]);", "recursion"},
    {"function g(o) { o.push(1); return o; } "
     "function f(a) { return g(a); } f([]);",
     "callee"},
    // Loops without a small limit.
    {"function f(a) { while (a > 0) { a--; } return a; } f(3);", "loop"},
    {"function f(a) { do { a--; } while (a > 0); return a; } f(3);", "loop"},
    {"function f(a) { for (;;) { return a; } } f(3);", "loop"},
    {"function f(a) { for (let i = 0; i < 5000; i++) { a += i; } return a; } "
     "f(1);",
     "loop"},
    {"function f(a) { for (let i = 0; i < a; i++) { a -= 1; } return a; } "
     "f(1);",
     "loop"},
    {"function f(a) { for (let i = 0; i < 9; i++) { i = a; } return a; } f(1);",
     "loop"},
    {"function f(a) { for (let i = 0; i < 9; i--) { a++; } return a; } f(1);",
     "loop"},
    {"function f(a) { for (let i = 0; i < 3; i++) { "
     "for (let j = 0; j < 3; j++) { a += j; } } return a; } f(1);",
     "loop"},
    {"function f(a) { for (let i = 0; i < 3; i++) { a++; } "
     "for (let i = 0; i < 3; i++) { a++; } for (let i = 0; i < 3; i++) { a++; "
     "} return a; } f(1);",
     "loop"},
};

// Functions `f` that the purity filter must accept.
const char* const kAccepted[] = {
    "function f(a, b) { let t = a + b; t *= 2; return t; } f(1, 2);",
    // Writes to parameters. The harness clones the arguments.
    "function f(o) { o.x = 1; o.y++; delete o.z; return o.x; } f({z: 1});",
    "function f(a) { a = a + 1; a++; return a; } f(1);",
    "function f(a) { a[0] = a.length; a.push(3); return a; } f([1, 2]);",
    // Writes to local variables.
    "function f(a) { const o = {}; o.a = a; const r = []; r.push(a); "
    "r[1] = 2; return r.length + o.a; } f(1);",
    "function f(a) { let x, y; [x, y] = a; ({x, y} = {x: y, y: x}); "
    "return x - y; } f([1, 2]);",
    "function f(a) { const o = {}; Object.assign(o, a); Object.freeze(o); "
    "return o; } f({x: 1});",
    // Reads of outer variables and calls of functions of the program.
    "const K = 3; function f(a) { return a * K; } f(2);",
    "function g(x) { return x * 2; } function f(a) { return g(a) + 1; } f(1);",
    "function f(a) { const inc = (x) => x + 1; "
    "return a.map(inc).map((x) => x * 2); } f([1]);",
    // Loops with a limit.
    "function f(a) { let s = 0; for (let i = 0; i < a.length; i++) { "
    "s += a[i]; } for (const v of a) { s += v; } return s; } f([1, 2]);",
    "function f(a) { let s = \"\"; for (const k in a) { s += k; } return s; } "
    "f({x: 1});",
    "function f(a) { for (let i = 10; i > 0; i -= 2) { a += i; } return a; } "
    "f(1);",
    // Builtins without side effects.
    "function f(a) { return Math.max(a, 1) + parseInt(\"7\") + "
    "JSON.stringify([a]).length + String(a).length + "
    "new Map([[1, a]]).size; } f(1);",
    "function f(s) { return s.charCodeAt(0) + s.length; } f(\"ab\");",
    "function f(a) { return new Uint8Array([a, 2]).subarray(1); } f(1);",
    // Exceptions.
    "function f(a) { if (a > 1) { throw new TypeError(\"x\"); } "
    "try { return a.b.c; } catch (e) { return 0; } } f(1);",
    "function f(a) { return arguments.length + a; } f(1);",
    // The other shapes of a candidate.
    "const f = (a) => a + 1; f(1);",
    "const f = function(a) { return a; }; f(1);",
    "\"use strict\"; let f = (a, b) => { return [a, b]; }; f(1, {a: 1});",
    "function f(a) { return -a; } if (f(1)) { f(0); }",
    "function f(a) { return a + 1; } try { f(1); } catch (e) {}",
    // No call at the top level: the harness makes the arguments.
    "function f(a, b) { return a + b; }",
    "function h() { return f(1); } function f(a) { return [a]; }",
    "const f = (a) => typeof a;",
};

// Programs without a function that `SelfDiff` can use.
const char* const kNoCandidate[] = {
    "",
    "let x = 1; x++;",
    "let g = 0; function f(a) { g = a; return a; } f(1);",
    "class C { m(a) { return a; } } new C().m(1);",
    "[1, 2].map((x) => x + 1);",
    // A call in a loop or in a function gives no place for the harness, and
    // a function with a loop gets no new arguments.
    "function f(a) { for (let i = 0; i < 3; i++) { a++; } return a; } "
    "for (let j = 0; j < 2; j++) { f(j); }",
    // The harness cannot copy a call or a function.
    "let x = 0; function f(a) { for (const v of a) { } return 1; } "
    "f([x++]);",
    // The program declares a global of the harness.
    "var JSON = 1; function f(a) { return a; } f(1);",
};

std::shared_ptr<Program> ParseProgram(const std::string& source,
                                      std::string* error) {
  Lineage lineage;
  lineage.origin = "selftest";
  return Program::Parse(source, lineage, error);
}

// Inserts a `SelfDiff` harness for `tier` into a copy of `source`. Returns
// the new source, or an empty text if no candidate matched.
std::string Instrumented(const std::string& source, uint64_t seed,
                         SelfDiffTier tier, bool* unique_ids = nullptr) {
  std::string error;
  std::shared_ptr<Program> program = ParseProgram(source, &error);
  if (program == nullptr) {
    return "";
  }
  std::unique_ptr<fast::Tree> tree = program->CopyTree();
  Random rng(seed);
  Builder builder(tree.get(), &rng, &Environment::Default());
  if (!InsertSelfDiffHarness(builder, tier)) {
    return "";
  }
  if (unique_ids != nullptr) {
    std::vector<bool> seen(tree->id_limit(), false);
    *unique_ids = true;
    fast::Walk(tree->root(), [&](fast::Node* node) {
      if (node->id >= seen.size() || seen[node->id]) {
        *unique_ids = false;
      }
      if (node->id < seen.size()) {
        seen[node->id] = true;
      }
      return true;
    });
  }
  return fast::Print(tree->root());
}

// Verifies that `InsertSelfDiffHarness` emits one tier request for each
// `SelfDiffTier`.
void CheckInsertForTier(Checker* checker) {
  std::string details;
  int checked = 0;
  for (const char* source : kAccepted) {
    for (SelfDiffTier tier : {SelfDiffTier::kMaglev, SelfDiffTier::kTopTier}) {
      const std::string text = Instrumented(source, 3, tier);
      const bool maglev = tier == SelfDiffTier::kMaglev;
      if (text.empty()) {
        details += StringPrintf("no harness for `%s` (maglev=%d); ", source,
                                maglev ? 1 : 0);
        continue;
      }
      const bool has_maglev =
          text.find("%OptimizeMaglevOnNextCall(") != std::string::npos;
      const bool has_top =
          text.find("%OptimizeFunctionOnNextCall(") != std::string::npos;
      if (has_maglev != maglev || has_top != !maglev) {
        details += StringPrintf("wrong tier for `%s` (maglev=%d); ", source,
                                maglev ? 1 : 0);
      }
      checked++;
    }
  }
  checker->Check(
      "SelfDiff: InsertSelfDiffHarness requests Maglev or the top tier",
      details.empty() && checked > 0,
      details.empty() ? StringPrintf("%d harnesses", checked) : details);
}

void CheckPurityFilter(Checker* checker) {
  std::string details;
  int rejected = 0;
  auto verdict = [](const std::string& source) {
    std::string error;
    std::shared_ptr<Program> program = ParseProgram(source, &error);
    if (program == nullptr) {
      return "parse error: " + error;
    }
    std::unique_ptr<fast::Tree> tree = program->CopyTree();
    Random rng(1);
    Builder builder(tree.get(), &rng, &Environment::Default());
    return SelfDiffRejectReasonForTest(builder, "f");
  };
  for (const Case& c : kRejected) {
    const std::string reason = verdict(c.source);
    if (reason == c.reason) {
      rejected++;
    } else {
      details += StringPrintf("`%s`: \"%s\", not \"%s\"; ", c.source,
                              reason.c_str(), c.reason);
    }
  }
  // More AST nodes than `max_body_nodes`.
  std::string large = "function f(a) { return a";
  for (int i = 0; i < 200; i++) {
    large += " + 1";
  }
  large += "; } f(1);";
  if (verdict(large) != "size") {
    details += "large function: \"" + verdict(large) + "\", not \"size\"; ";
  }
  checker->Check(
      "SelfDiff: the purity filter rejects writes outside the function, "
      "excluded globals, natives, unknown callees and unbounded loops",
      details.empty(),
      details.empty() ? StringPrintf("%d functions", rejected + 1) : details);

  details.clear();
  int accepted = 0;
  for (const char* source : kAccepted) {
    const std::string reason = verdict(source);
    if (reason.empty()) {
      accepted++;
    } else {
      details += StringPrintf("`%s`: \"%s\"; ", source, reason.c_str());
    }
  }
  checker->Check(
      "SelfDiff: the purity filter accepts writes to local variables and to "
      "parameters",
      details.empty(),
      details.empty() ? StringPrintf("%d functions", accepted) : details);

  details.clear();
  for (const char* source : kNoCandidate) {
    for (uint64_t seed = 1; seed <= 4; seed++) {
      if (!Instrumented(source, seed, SelfDiffTier::kMaglev).empty()) {
        details += StringPrintf("`%s` (seed %llu); ", source,
                                static_cast<unsigned long long>(seed));
        break;
      }
    }
  }
  checker->Check("SelfDiff: a program without a candidate stays unchanged",
                 details.empty(), details);
}

void CheckOutput(Checker* checker) {
  std::string v8_error;
  if (!checker->Check("SelfDiff: start V8 for the syntax checks",
                      InitializeV8(FuzzConfig().v8_flags, &v8_error),
                      v8_error)) {
    return;
  }
  SyntaxChecker syntax;
  int harnesses = 0, maglev = 0, top_tier = 0, calls = 0, literals = 0;
  std::string details;
  // The last 3 entries of `kAccepted` have no top-level call.
  const size_t first_literal_case = std::size(kAccepted) - 3;
  for (SelfDiffTier tier : {SelfDiffTier::kMaglev, SelfDiffTier::kTopTier}) {
    for (size_t idx = 0; idx < std::size(kAccepted); idx++) {
      const char* source = kAccepted[idx];
      for (uint64_t seed = 1; seed <= 6; seed++) {
        std::string message;
        bool unique_ids = false;
        const std::string output =
            Instrumented(source, seed, tier, &unique_ids);
        if (output.empty()) {
          details += StringPrintf("no harness of `%s`; ", source);
          break;
        }
        harnesses++;
        if (output.find("%OptimizeMaglevOnNextCall(") != std::string::npos) {
          maglev++;
        }
        if (output.find("%OptimizeFunctionOnNextCall(") != std::string::npos) {
          top_tier++;
        }
        (idx < first_literal_case ? calls : literals)++;
        if (!syntax.Accepts(output, &message)) {
          details += StringPrintf("V8 rejects a harness of `%s`: %s; ", source,
                                  message.c_str());
        }
        if (!unique_ids) {
          details += StringPrintf("node ids repeat in `%s`; ", source);
        }
        // The id of a harness is the hash of its text. Thus the text must
        // stay the same when Redline parses the program again.
        std::string parse_error;
        std::shared_ptr<Program> parsed = ParseProgram(output, &parse_error);
        if (parsed == nullptr ||
            fast::Print(parsed->CopyTree()->root()) != output) {
          details += StringPrintf("a second print of `%s` differs; ", source);
        }
        if (Instrumented(source, seed, tier) != output) {
          details +=
              StringPrintf("seed %llu gives 2 outputs of `%s`; ",
                           static_cast<unsigned long long>(seed), source);
        }
        if (output.find(kSelfDiffBailSentinel) == std::string::npos ||
            output.find(kSelfDiffSentinel) == std::string::npos) {
          details += StringPrintf("missing sentinel lines in `%s`; ", source);
        }
        // A second call does not use a function of the first harness.
        const std::string second = Instrumented(output, seed + 100, tier);
        if (!second.empty() &&
            (second.find("%DeoptimizeFunction(sd") != std::string::npos ||
             !syntax.Accepts(second, &message))) {
          details += StringPrintf("bad second harness of `%s`; ", source);
        }
      }
    }
  }
  const int expected_per_tier = static_cast<int>(std::size(kAccepted)) * 6;
  checker->Check(
      "SelfDiff: V8 accepts each instrumented program, the node ids are "
      "unique, a seed gives the same output, and a second print gives the "
      "same text",
      details.empty() && maglev == expected_per_tier &&
          top_tier == expected_per_tier && calls > 0 && literals > 0,
      details + StringPrintf("%d harnesses: %d maglev, %d top-tier, %d with "
                             "the arguments of a call, %d with new arguments",
                             harnesses, maglev, top_tier, calls, literals));
}

void CheckScan(Checker* checker) {
  const std::string fuzzout =
      "other line\n"
      "__SELFDIFF__ {\"fn\":\"f\",\"tier\":\"maglev\",\"kind\":\"ret\","
      "\"ref\":\"1\",\"opt\":\"2\",\"id\":\"0123\"}\n"
      "__SELFDIFF__ {\"fn\":\"g\",\"tier\":\"turbofan\",\"kind\":\"arg\","
      "\"ref\":\"a\",\"opt\":\"b\"}\n"
      // No optimized code ran in the last call: count in `unopt_diffs`.
      "__SELFDIFF__ {\"fn\":\"h\",\"tier\":\"unopt\",\"kind\":\"ret\","
      "\"ref\":\"1\",\"opt\":\"2\"}\n"
      // Lines that no harness writes.
      "__SELFDIFF__ {\"fn\":\"h\",\"tier\":\"maglev\",\"kind\":\"other\","
      "\"ref\":\"1\",\"opt\":\"2\"}\n"
      "__SELFDIFF__ {\"fn\":\"\",\"tier\":\"maglev\",\"kind\":\"ret\"}\n"
      "__SELFDIFF__ not json\n"
      "__SELFDIFF__ [1]\n"
      " __SELFDIFF__ {\"fn\":\"i\",\"tier\":\"maglev\",\"kind\":\"ret\"}\n"
      "__SELFDIFF_BAIL__ impure\n"
      "__SELFDIFF_BAIL__ clone\n"
      "__SELFDIFF_BAIL__ clone\n"
      "__SELFDIFF_BAIL__ early_tier\n"
      "__SELFDIFF_BAIL__ throw\n"
      "__SELFDIFF_BAIL__ ok\n"
      "__SELFDIFF_BAIL__ unopt\n"
      "__SELFDIFF_BAIL__ unknown\n"
      "__SELFDIFF__ {\"fn\":\"k\",\"tier\":\"maglev\",\"kind\":\"exc\","
      "\"ref\":\"return\",\"opt\":\"throw RangeError: Maximum call stack "
      "size exceeded\"}";
  std::vector<SelfDiffReport> reports;
  uint64_t outcomes[kNumSelfDiffOutcomes] = {};
  uint64_t unopt_diffs = 0;
  ScanSelfDiffOutput(fuzzout, &reports, outcomes, &unopt_diffs);
  const bool reports_ok =
      reports.size() == 3 && reports[0].fn == "f" &&
      reports[0].tier == "maglev" && reports[0].kind == "ret" &&
      reports[0].ref == "1" && reports[0].opt == "2" &&
      reports[0].id == "0123" && reports[1].id.empty() &&
      reports[0].Key() == "maglev|ret|f|1|2" && reports[1].fn == "g" &&
      reports[1].kind == "arg" && reports[2].kind == "exc" &&
      reports[2].opt == "throw RangeError: Maximum call stack size exceeded" &&
      reports[0].Key() != reports[1].Key();
  const bool outcomes_ok =
      outcomes[static_cast<int>(SelfDiffOutcome::kImpure)] == 1 &&
      outcomes[static_cast<int>(SelfDiffOutcome::kClone)] == 2 &&
      outcomes[static_cast<int>(SelfDiffOutcome::kEarlyTier)] == 1 &&
      outcomes[static_cast<int>(SelfDiffOutcome::kThrow)] == 1 &&
      outcomes[static_cast<int>(SelfDiffOutcome::kOk)] == 1 &&
      outcomes[static_cast<int>(SelfDiffOutcome::kUnopt)] == 1 &&
      unopt_diffs == 1;
  std::vector<SelfDiffReport> none;
  uint64_t zero[kNumSelfDiffOutcomes] = {};
  uint64_t zero_unopt = 0;
  ScanSelfDiffOutput("", &none, zero, &zero_unopt);
  ScanSelfDiffOutput("\n\nplain output\n", &none, zero, &zero_unopt);
  checker->Check(
      "SelfDiff: the scan of fuzzout keeps the reports of an optimized tier "
      "and counts the outcomes",
      reports_ok && outcomes_ok && none.empty() && zero_unopt == 0,
      StringPrintf("%zu reports, %llu unopt diffs", reports.size(),
                   static_cast<unsigned long long>(unopt_diffs)));
}

// True if `VerifySelfDiffReport()` accepts a report of the harness `id` for
// the function `fn` in the program `source`.
bool Verifies(const std::string& source, const std::string& id,
              const std::string& fn = "f") {
  std::string error;
  std::shared_ptr<Program> program = ParseProgram(source, &error);
  if (program == nullptr) {
    return false;
  }
  std::unique_ptr<fast::Tree> tree = program->CopyTree();
  SelfDiffReport report;
  report.fn = fn;
  report.tier = "maglev";
  report.kind = "ret";
  report.id = id;
  return VerifySelfDiffReport(tree.get(), report);
}

void CheckKnownSelfDiff(Checker* checker) {
  // Keep these cases equal to `test_known_diff_rule` in
  // `tools/tests/test_confirm_self_diff.py`.
  struct KnownCase {
    const char* kind;
    const char* ref;
    const char* opt;
    bool expected;
  };
  const KnownCase cases[] = {
      {"exc", "return", "throw RangeError: Maximum call stack size exceeded",
       true},
      {"exc", "throw RangeError: Maximum call stack size exceeded", "return",
       true},
      {"exc", "return", "throw RangeError: Array buffer allocation failed",
       true},
      {"exc", "return",
       "throw RangeError: WebAssembly.Memory(): could not allocate memory",
       true},
      {"exc", "return",
       "throw RangeError: WebAssembly.Memory.grow(): "
       "Unable to grow instance memory",
       true},
      {"exc", "return", "throw RangeError", false},
      {"exc", "return",
       "throw RangeError: toFixed() digits argument must be between 0 and 100",
       false},
      {"exc", "return", "throw RangeError: Invalid array length", false},
      {"exc", "return", "throw TypeError: Maximum call stack size exceeded",
       false},
      {"ret", "\"throw RangeError: Maximum call stack size exceeded\"", "1",
       false},
      {"arg", "throw RangeError: Maximum call stack size exceeded", "1", false},
  };
  bool ok = true;
  for (const KnownCase& c : cases) {
    SelfDiffReport r;
    r.fn = "f";
    r.tier = "maglev";
    r.kind = c.kind;
    r.ref = c.ref;
    r.opt = c.opt;
    ok = ok && IsKnownSelfDiff(r) == c.expected;
  }
  checker->Check(
      "SelfDiff: IsKnownSelfDiff matches only stack-limit and "
      "allocation-limit RangeError messages",
      ok, StringPrintf("%zu cases", std::size(cases)));
}

// A report counts only if its harness and its function are as `SelfDiff`
// accepted them. A corpus file can already contain a harness, and a light
// mutation of `redline selfdiff` can change it or its function. A program can
// also write a sentinel line itself.
void CheckVerify(Checker* checker) {
  const std::string source =
      "function f(a, o) { o.x = a; return a + 1; }\nf(1, {x: 0});\n";
  const std::string mutant = Instrumented(source, 3, SelfDiffTier::kMaglev);
  const std::string marker = "id: \"";
  const size_t id_at = mutant.find(marker);
  const std::string id = id_at == std::string::npos
                             ? ""
                             : mutant.substr(id_at + marker.size(), 16);
  bool found_all = true;
  // The mutant with the first `from` replaced by `to`.
  auto changed = [&](const std::string& from, const std::string& to) {
    std::string text = mutant;
    const size_t at = text.find(from);
    if (at == std::string::npos) {
      found_all = false;
      return text;
    }
    return text.replace(at, from.size(), to);
  };
  // The harness without its `try` statement.
  std::string unwrapped = changed("\ntry {\n", "\n{\n");
  const size_t handler = unwrapped.rfind("} catch {}");
  if (handler == std::string::npos) {
    found_all = false;
  } else {
    unwrapped.replace(handler, strlen("} catch {}"), "}");
  }
  struct Step {
    const char* name;
    bool expected;
    bool actual;
  };
  const Step steps[] = {
      {"the mutant", true, Verifies(mutant, id)},
      {"the harness without its try statement", true, Verifies(unwrapped, id)},
      {"a new function body that is pure", true,
       Verifies(changed("return a + 1;", "return a * 2 - o.x;"), id)},
      {"an unknown id", false, Verifies(mutant, "0123456789abcdef")},
      {"no id", false, Verifies(mutant, "")},
      {"the program without the harness", false, Verifies(source, id)},
      {"another function name in the report", false, Verifies(mutant, id, "g")},
      {"a changed comparison in the harness", false,
       Verifies(changed(" < 3) {", " < 4) {"), id)},
      {"a new statement in the harness", false,
       Verifies(changed("\ntry {\n", "\ntry {\n  f(2, {});\n"), id)},
      {"a changed argument in the harness", false,
       Verifies(changed(" = [1, {x: 0}];", " = [2, {x: 0}];"), id)},
      {"a function body with Math.random", false,
       Verifies(changed("return a + 1;", "return a + Math.random();"), id)},
      {"a function body with a write to a global", false,
       Verifies(changed("o.x = a;", "globalThis.x = a;"), id)},
      {"a function body with a runtime function", false,
       Verifies(changed("return a + 1;", "return %IsSmi(a);"), id)},
      {"a second assignment to the function", false,
       Verifies(changed("f(1, {x: 0});", "f(1, {x: 0}); f = 1;"), id)},
      {"a shadowed harness global", false,
       Verifies("let JSON = 1;\n" + mutant, id)},
      {"a dynamic scope around the harness", false,
       Verifies("with ({}) {\n" + mutant + "\n}", id)},
  };
  std::string details;
  for (const Step& step : steps) {
    if (step.actual != step.expected) {
      details += std::string(step.name) + "; ";
    }
  }
  checker->Check(
      "SelfDiff: a report counts only if its harness and its function are "
      "intact",
      id.size() == 16 && found_all && details.empty(),
      details.empty()
          ? StringPrintf("%zu cases, id %s", std::size(steps), id.c_str())
          : "wrong result for: " + details);
}

// `SelfDiffClaimer` saves each report of a program 1 time, and it obeys
// `selfdiff.max_saved` and `selfdiff.max_saved_per_key`.
void CheckClaim(Checker* checker) {
  ScopedTunableRestore restore;
  restore.Set("selfdiff.max_saved", 4);
  restore.Set("selfdiff.max_saved_per_key", 2);
  SelfDiffClaimer claimer;
  SelfDiffReport a;
  a.fn = "f";
  a.tier = "maglev";
  a.kind = "ret";
  a.ref = "1";
  a.opt = "2";
  SelfDiffReport b = a;
  b.opt = "3";
  SelfDiffReport c = a;
  c.fn = "g";
  const std::string first = claimer.Claim(a, "p1");
  const std::string again = claimer.Claim(a, "p1");
  const std::string second = claimer.Claim(a, "p2");
  const std::string above_key_limit = claimer.Claim(a, "p3");
  const std::string other_key = claimer.Claim(b, "p1");
  const std::string fourth = claimer.Claim(c, "p1");
  const std::string above_limit = claimer.Claim(c, "p2");
  checker->Check(
      "SelfDiff: SelfDiffClaimer saves a report of a program 1 time, at most "
      "max_saved_per_key files for a report and max_saved files",
      first.starts_with("diff_") && first.ends_with(".js") && again.empty() &&
          !second.empty() && second != first && above_key_limit.empty() &&
          !other_key.empty() && other_key != first && !fourth.empty() &&
          above_limit.empty(),
      first);
}

// --- checks with a target ----------------------------------------------------

// The test hook: the getter tells if optimized code of `f` runs. A function
// that reads it passes the purity filter, because the filter does not follow
// a getter. Thus the unoptimized run and the optimized run differ, without a
// defect in V8.
constexpr const char* kHook =
    "const hook = {get tier() { return %ActiveTierIsMaglev(f) || "
    "%ActiveTierIsTurbofan(f) ? 1 : 0; }};\n";
// The result depends on the tier.
constexpr const char* kReturnDiff =
    "function f(a, b) { return a + b + hook.tier; }\nf(1, 2);\n";
// The object that the parameter holds depends on the tier.
constexpr const char* kArgumentDiff =
    "function f(o, b) { o.x = b + hook.tier; return b; }\nf({x: 0}, 2);\n";

// Pure programs. A harness for them must report no difference.
const char* const kPure[] = {
    "function f(a, b) { let t = a * b; t += a % 3; return [t, -t, t / 0]; }\n"
    "f(7, 2.5);\n",
    "function f(s, n) { let r = \"\"; for (let i = 0; i < 12; i++) { "
    "r += s.charAt(i % n).toUpperCase(); } return r + s.length; }\n"
    "f(\"redline\", 5);\n",
    "function f(a) { const r = []; for (let i = 0; i < a.length; i++) { "
    "r.push(a[i] * 2); } a.length = 1; return r; }\n"
    "f([1, 2.5, -0, 4]);\n",
    "function f(o, k) { o.count = (o.count || 0) + k; o.list.push(k); "
    "delete o.gone; return Object.keys(o).length; }\n"
    "f({list: [1], gone: 1}, 3);\n",
    "function f(a) { const m = new Map(); const s = new Set(); "
    "for (const v of a) { m.set(v, v * v); s.add(v % 2); } "
    "return [m, s, m.size + s.size]; }\n"
    "f([1, 2, 3, 2]);\n",
    "function f(a, i) { const t = new Float64Array(a); t[i] = t[0] / 0; "
    "t[1] = -0; return [t, new Uint8Array(t.buffer, 0, 4)]; }\n"
    "f([1.5, 2, 3], 2);\n",
    "function f(a, b) { if (b > 2) { throw new RangeError(\"b\"); } "
    "return a.x + b; }\n"
    "f({x: null}, 1);\n",
    // The function throws for each argument that the harness makes.
    "const f = (a) => a.x.y;\n",
    "function g(x) { return x > 2 ? x - 1 : x + 1; }\n"
    "function f(a, b) { const h = (y) => g(y) * b; return a.map(h); }\n"
    "f([1, 2, 3, 4], 3);\n",
    "function f(a, b) { const {x, y = b} = a; const [p, ...q] = a.z; "
    "return {s: x + y + p, q, n: 10n ** BigInt(b)}; }\n"
    "f({x: 1, z: [2, 3, 4]}, 5);\n",
    "function f(a) { return JSON.stringify(a) + Math.round(a.v * 10) + "
    "parseInt(\"12px\") + String([a.v, , 1]); }\n"
    "f({v: 1.25, w: [1, {u: null}]});\n",
    "const K = [3, 5, 8];\n"
    "function f(a, i) { return a + K[i] + K.length + (i in K ? 1 : 0); }\n"
    "f(1, 2);\n",
    "const f = (a, b) => a < b ? [a, b] : [b, a];\nf(4, 2);\n",
};

struct HarnessRun {
  bool ran = false;
  bool succeeded = false;
  std::string error;
  std::vector<SelfDiffReport> reports;
  uint64_t outcomes[kNumSelfDiffOutcomes] = {};
  std::string fuzzout;
  std::string mutant;
};

// Puts a harness into `source` and runs the result in the target of `runner`.
HarnessRun RunHarness(ScriptRunner* runner, const std::string& source,
                      uint64_t seed, SelfDiffTier tier) {
  HarnessRun run;
  run.mutant = Instrumented(source, seed, tier);
  if (run.mutant.empty()) {
    return run;
  }
  ScriptRunner::Result result;
  std::string error;
  const std::string script =
      ScriptWithPrelude(std::string(DefaultPrelude()), nullptr, run.mutant);
  if (!runner->Run(script, &result, &error)) {
    run.error = error;
    return run;
  }
  run.ran = true;
  run.succeeded = result.execution.outcome == Outcome::kSucceeded;
  run.fuzzout = result.execution.fuzzout;
  ScanSelfDiffOutput(run.fuzzout, &run.reports, run.outcomes);
  return run;
}

// The harness reports the difference of `source` with `kind`, for a Maglev
// request and for a top-tier request. The target stays alive.
void CheckPositive(Checker* checker, ScriptRunner* runner, const char* name,
                   const std::string& source, const std::string& kind) {
  bool ok = true;
  int maglev_reports = 0, top_tier_reports = 0;
  std::string details;
  for (uint64_t seed = 1; seed <= 12 && ok; seed++) {
    const SelfDiffTier tier =
        (seed % 2) == 1 ? SelfDiffTier::kMaglev : SelfDiffTier::kTopTier;
    const pid_t pid_before = runner->child().pid();
    const uint64_t spawns_before = runner->child().total_spawns();
    const HarnessRun run = RunHarness(runner, source, seed, tier);
    const bool maglev_request = tier == SelfDiffTier::kMaglev;
    // A target that reached its execution limit starts again before the
    // run. A harness must not stop the target after it.
    const bool alive = runner->child().is_running() &&
                       (runner->child().pid() == pid_before ||
                        runner->child().total_spawns() == spawns_before + 1) &&
                       runner->child().execs_since_spawn() >= 1;
    ok = run.ran && run.succeeded && alive && run.reports.size() == 1 &&
         run.reports[0].fn == "f" && run.reports[0].kind == kind &&
         run.reports[0].ref != run.reports[0].opt &&
         run.fuzzout.find(kSelfDiffSentinel) != std::string::npos &&
         // A Maglev request gives Maglev code. A top-tier request gives the
         // top tier of the target.
         (maglev_request ? run.reports[0].tier == "maglev"
                         : (run.reports[0].tier == "maglev" ||
                            run.reports[0].tier == "turbofan"));
    if (!ok) {
      details = StringPrintf(
          "seed %llu (%s): ran=%d succeeded=%d alive=%d reports=%zu fuzzout=%s",
          static_cast<unsigned long long>(seed), run.error.c_str(), run.ran,
          run.succeeded, alive, run.reports.size(), run.fuzzout.c_str());
    } else {
      if (run.reports[0].tier == "maglev") {
        maglev_reports++;
      } else if (run.reports[0].tier == "turbofan") {
        top_tier_reports++;
      }
      if (seed == 1) {
        details = StringPrintf(
            "%s: ref %s, opt %s", run.reports[0].tier.c_str(),
            run.reports[0].ref.c_str(), run.reports[0].opt.c_str());
      }
    }
  }
  checker->Check(
      name, ok && maglev_reports > 0 && top_tier_reports > 0,
      details + StringPrintf(", %d Maglev reports, %d TurboFan reports",
                             maglev_reports, top_tier_reports));
}

// Pure functions give no report with the d8 flags `extra`.
void CheckNegative(Checker* checker, const TargetOptions& base, int id,
                   const char* name, const std::vector<std::string>& extra) {
  TargetOptions target = base;
  for (const std::string& arg : extra) {
    target.args.push_back(arg);
  }
  std::string error;
  std::unique_ptr<ScriptRunner> runner =
      ScriptRunner::Create(target, id, &error);
  if (runner == nullptr || !runner->Initialize(&error)) {
    checker->Check(name, false, "cannot start the target: " + error);
    return;
  }
  // Positive control: each tier request must actually optimize `f`.
  for (SelfDiffTier tier : {SelfDiffTier::kMaglev, SelfDiffTier::kTopTier}) {
    const HarnessRun control =
        RunHarness(runner.get(), std::string(kHook) + kReturnDiff, 1, tier);
    if (!control.ran || !control.succeeded || control.reports.size() != 1) {
      checker->Check(
          name, false,
          "positive control did not report a diff: " + control.fuzzout);
      return;
    }
  }
  int harnesses = 0, false_positives = 0, not_ok = 0;
  uint64_t outcomes[kNumSelfDiffOutcomes] = {};
  std::string details;
  for (const char* source : kPure) {
    for (uint64_t seed = 1; seed <= 8; seed++) {
      const SelfDiffTier tier =
          (seed % 2) == 1 ? SelfDiffTier::kMaglev : SelfDiffTier::kTopTier;
      const HarnessRun run = RunHarness(runner.get(), source, seed, tier);
      harnesses++;
      if (!run.ran || !run.succeeded) {
        not_ok++;
        details +=
            StringPrintf("`%s` did not run (%s); ", source, run.error.c_str());
        break;
      }
      for (int i = 0; i < kNumSelfDiffOutcomes; i++) {
        outcomes[i] += run.outcomes[i];
      }
      // A line with the tier "unopt" is also a defect of the harness here.
      if (!run.reports.empty() ||
          run.fuzzout.find(kSelfDiffSentinel) != std::string::npos) {
        false_positives++;
        details += StringPrintf("`%s`: %s; ", source, run.fuzzout.c_str());
      }
    }
  }
  const uint64_t compared = outcomes[static_cast<int>(SelfDiffOutcome::kOk)] +
                            outcomes[static_cast<int>(SelfDiffOutcome::kThrow)];
  uint64_t ended = 0;
  for (uint64_t count : outcomes) {
    ended += count;
  }
  // Each harness ends in 1 way, and most harnesses compare the 2 runs.
  checker->Check(
      name,
      false_positives == 0 && not_ok == 0 &&
          ended == static_cast<uint64_t>(harnesses) && compared * 2 > ended &&
          outcomes[static_cast<int>(SelfDiffOutcome::kClone)] == 0 &&
          outcomes[static_cast<int>(SelfDiffOutcome::kImpure)] == 0,
      details +
          StringPrintf(
              "%d harnesses, %d reports, outcomes: ok %llu, throw %llu, "
              "unopt %llu, early_tier %llu, impure %llu, clone %llu",
              harnesses, false_positives,
              static_cast<unsigned long long>(
                  outcomes[static_cast<int>(SelfDiffOutcome::kOk)]),
              static_cast<unsigned long long>(
                  outcomes[static_cast<int>(SelfDiffOutcome::kThrow)]),
              static_cast<unsigned long long>(
                  outcomes[static_cast<int>(SelfDiffOutcome::kUnopt)]),
              static_cast<unsigned long long>(
                  outcomes[static_cast<int>(SelfDiffOutcome::kEarlyTier)]),
              static_cast<unsigned long long>(
                  outcomes[static_cast<int>(SelfDiffOutcome::kImpure)]),
              static_cast<unsigned long long>(
                  outcomes[static_cast<int>(SelfDiffOutcome::kClone)])));
}

// Verifies that `BuildRun` reads `e.name` and `e.message` once and catches
// getter exceptions without dropping the outcome sentinel.
void CheckThrownGetters(Checker* checker, ScriptRunner* runner) {
  auto parse_counts = [](const std::string& fuzzout, const std::string& tag,
                         int* calls, int* name_reads, int* msg_reads) {
    const size_t pos = fuzzout.find(tag);
    if (pos == std::string::npos) {
      return false;
    }
    return std::sscanf(fuzzout.c_str() + pos + tag.size(), "%d %d %d", calls,
                       name_reads, msg_reads) == 3;
  };

  // Stateful `name` and `message` getters must run once per call.
  {
    const std::string stateful_range =
        "let calls = 0, name_reads = 0, msg_reads = 0;\n"
        "const maker = {get obj() { calls++; let n = 0, m = 0; return {"
        "get name() { name_reads++; if (++n > 1) { throw new Error(\"n\"); } "
        "return \"RangeError\"; }, "
        "get message() { msg_reads++; if (++m > 1) { throw new Error(\"m\"); } "
        "return \"once\"; }}; }};\n"
        "function f(a) { if (a === \"never\") { return 0; } "
        "throw maker.obj; }\n"
        "(typeof redline === \"function\" ? redline : fuzzilli)("
        "typeof redline === \"function\" ? \"REDLINE_PRINT\" : "
        "\"FUZZILLI_PRINT\", "
        "\"STATEFUL_RANGE \" + calls + \" \" + name_reads + \" \" + "
        "msg_reads);\n";
    const std::string stateful_other =
        "let calls = 0, name_reads = 0, msg_reads = 0;\n"
        "const maker = {get obj() { calls++; let n = 0; return {"
        "get name() { name_reads++; if (++n > 1) { throw new Error(\"n\"); } "
        "return \"TypeError\"; }, "
        "get message() { msg_reads++; throw new Error(\"m\"); }}; }};\n"
        "function f(a) { if (a === \"never\") { return 0; } "
        "throw maker.obj; }\n"
        "(typeof redline === \"function\" ? redline : fuzzilli)("
        "typeof redline === \"function\" ? \"REDLINE_PRINT\" : "
        "\"FUZZILLI_PRINT\", "
        "\"STATEFUL_OTHER \" + calls + \" \" + name_reads + \" \" + "
        "msg_reads);\n";
    bool ok = true;
    std::string details;
    for (SelfDiffTier tier : {SelfDiffTier::kMaglev, SelfDiffTier::kTopTier}) {
      const HarnessRun r1 = RunHarness(runner, stateful_range, 1, tier);
      int c1 = 0, n1 = 0, m1 = 0;
      const uint64_t o1 =
          r1.outcomes[static_cast<int>(SelfDiffOutcome::kThrow)] +
          r1.outcomes[static_cast<int>(SelfDiffOutcome::kUnopt)];
      const bool ok1 =
          r1.ran && r1.succeeded && r1.reports.empty() && o1 == 1 &&
          parse_counts(r1.fuzzout, "STATEFUL_RANGE ", &c1, &n1, &m1) &&
          c1 >= 3 && n1 == c1 && m1 == c1;
      const HarnessRun r2 = RunHarness(runner, stateful_other, 1, tier);
      int c2 = 0, n2 = 0, m2 = 0;
      const uint64_t o2 =
          r2.outcomes[static_cast<int>(SelfDiffOutcome::kThrow)] +
          r2.outcomes[static_cast<int>(SelfDiffOutcome::kUnopt)];
      const bool ok2 =
          r2.ran && r2.succeeded && r2.reports.empty() && o2 == 1 &&
          parse_counts(r2.fuzzout, "STATEFUL_OTHER ", &c2, &n2, &m2) &&
          c2 >= 3 && n2 == c2 && m2 == 0;
      if (!ok1 || !ok2) {
        ok = false;
        details += StringPrintf(
            "range(ok=%d o=%llu c=%d/%d/%d) other(ok=%d o=%llu c=%d/%d/%d) ",
            ok1, static_cast<unsigned long long>(o1), c1, n1, m1, ok2,
            static_cast<unsigned long long>(o2), c2, n2, m2);
      }
    }
    checker->Check(
        "SelfDiff d8: BuildRun invokes stateful exception name and message "
        "getters once",
        ok, details);
  }

  // Throwing `name` and `message` getters fall back without dropping outcomes.
  {
    const std::string throw_name_pure =
        "const bad = {get name() { throw new Error(\"boom\"); }};\n"
        "function f(a) { if (a === \"never\") { return 0; } throw bad; }\n";
    const std::string throw_msg_pure =
        "const bad = {name: \"RangeError\", "
        "get message() { throw new Error(\"boom\"); }};\n"
        "function f(a) { if (a === \"never\") { return 0; } throw bad; }\n";
    const std::string throw_name_diff =
        "const bad = {get name() { throw new Error(\"boom\"); }};\n"
        "const hook = {get tier() { if (%ActiveTierIsMaglev(f) || "
        "%ActiveTierIsTurbofan(f)) { throw bad; } return 0; }};\n"
        "function f(a) { return a + hook.tier; }\nf(1);\n";
    const std::string throw_msg_diff =
        "const bad = {name: \"RangeError\", "
        "get message() { throw new Error(\"boom\"); }};\n"
        "const hook = {get tier() { if (%ActiveTierIsMaglev(f) || "
        "%ActiveTierIsTurbofan(f)) { throw bad; } return 0; }};\n"
        "function f(a) { return a + hook.tier; }\nf(1);\n";
    const std::string empty_name_diff =
        "const bad = {name: \"\"};\n"
        "const hook = {get tier() { if (%ActiveTierIsMaglev(f) || "
        "%ActiveTierIsTurbofan(f)) { throw bad; } return 0; }};\n"
        "function f(a) { return a + hook.tier; }\nf(1);\n";
    bool ok = true;
    std::string details;
    for (SelfDiffTier tier : {SelfDiffTier::kMaglev, SelfDiffTier::kTopTier}) {
      for (const std::string& src : {throw_name_pure, throw_msg_pure}) {
        const HarnessRun r = RunHarness(runner, src, 1, tier);
        const uint64_t o =
            r.outcomes[static_cast<int>(SelfDiffOutcome::kThrow)] +
            r.outcomes[static_cast<int>(SelfDiffOutcome::kUnopt)];
        if (!r.ran || !r.succeeded || !r.reports.empty() || o != 1) {
          ok = false;
          details += StringPrintf("pure(ran=%d ok=%d rep=%zu o=%llu) ", r.ran,
                                  r.succeeded, r.reports.size(),
                                  static_cast<unsigned long long>(o));
        }
      }
      struct DiffCase {
        const std::string* src;
        const char* expected_opt;
      };
      const DiffCase cases[] = {
          {&throw_name_diff, "throw object"},
          {&throw_msg_diff, "throw RangeError"},
          {&empty_name_diff, "throw object"},
      };
      for (const DiffCase& c : cases) {
        const HarnessRun r = RunHarness(runner, *c.src, 1, tier);
        const uint64_t o = r.outcomes[static_cast<int>(SelfDiffOutcome::kOk)];
        const bool match =
            r.ran && r.succeeded && o == 1 && r.reports.size() == 1 &&
            r.reports[0].kind == "exc" && r.reports[0].ref == "return" &&
            r.reports[0].opt == c.expected_opt;
        if (!match) {
          ok = false;
          details += StringPrintf(
              "diff(expect=%s got=%s rep=%zu o=%llu) ", c.expected_opt,
              r.reports.empty() ? "" : r.reports[0].opt.c_str(),
              r.reports.size(), static_cast<unsigned long long>(o));
        }
      }
    }
    checker->Check(
        "SelfDiff d8: BuildRun catches throwing exception getters and keeps "
        "the outcome sentinel",
        ok, details);
  }
}

// Removes `path`. For a directory, also removes all of its contents.
void RemoveTree(const std::string& path) {
  struct stat st;
  if (lstat(path.c_str(), &st) != 0) {
    return;
  }
  if (!S_ISDIR(st.st_mode)) {
    unlink(path.c_str());
    return;
  }
  std::vector<std::string> names;
  if (DIR* dir = opendir(path.c_str())) {
    while (const struct dirent* entry = readdir(dir)) {
      const std::string name = entry->d_name;
      if (name != "." && name != "..") {
        names.push_back(name);
      }
    }
    closedir(dir);
  }
  for (const std::string& name : names) {
    RemoveTree(path + "/" + name);
  }
  rmdir(path.c_str());
}

// The events of `log` with the name `name`.
std::vector<JsonValue> EventsNamed(const std::string& log,
                                   const std::string& name) {
  std::vector<JsonValue> events;
  size_t start = 0;
  while (start < log.size()) {
    size_t end = log.find('\n', start);
    if (end == std::string::npos) {
      end = log.size();
    }
    JsonValue event;
    std::string error;
    if (JsonValue::Parse(std::string_view(log).substr(start, end - start),
                         &event, &error) &&
        event.is_object() && event.GetString("event", "") == name) {
      events.push_back(std::move(event));
    }
    start = end + 1;
  }
  return events;
}

std::string SelfExePath() {
  char buffer[4096];
  const ssize_t n = readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
  if (n <= 0) {
    return "";
  }
  return std::string(buffer, static_cast<size_t>(n));
}

void AppendTargetEnvArg(const TargetOptions& target,
                        std::vector<std::string>* args) {
  std::string env;
  for (const auto& [key, value] : target.extra_env) {
    env += (env.empty() ? "" : ",") + key + "=" + value;
  }
  if (!env.empty()) {
    args->push_back("--d8-env=" + env);
  }
}

// Builds the common `redline selfdiff` CLI arguments for `target`.
std::vector<std::string> BaseSelfDiffCommandArgs(const TargetOptions& target,
                                                 const std::string& corpus,
                                                 const std::string& out) {
  std::string d8_args;
  for (const std::string& arg : target.args) {
    d8_args += (d8_args.empty() ? "" : " ") + arg;
  }
  std::vector<std::string> args = {
      "selfdiff",
      "--d8=" + target.executable,
      std::string("--target-kind=") + TargetKindName(target.kind),
      "--d8-args=" + d8_args,
      "--corpus=" + corpus,
      "--out=" + out,
      "--jobs=1",
      "--seed=1",
      "--no-introspect",
      "--quiet",
  };
  AppendTargetEnvArg(target, &args);
  return args;
}

// Runs the live `d8` checks for the standalone `redline selfdiff` command.
void CheckSelfDiffCommand(Checker* checker, const TargetOptions& target) {
  const std::string self_exe = SelfExePath();
  if (self_exe.empty()) {
    checker->Check("SelfDiff command: resolve redline executable path", false,
                   "readlink /proc/self/exe failed");
    return;
  }
  char dir_template[] = "/tmp/redline-selfdiff-cmd.XXXXXX";
  if (mkdtemp(dir_template) == nullptr) {
    checker->Check("SelfDiff command: create temp directory", false,
                   strerror(errno));
    return;
  }
  const std::string dir = dir_template;
  constexpr uint64_t kCommandTimeoutUs = 60'000'000;

  // 1. One-shot sweep on a positive corpus and a pure negative corpus.
  {
    const std::string corpus_pos = dir + "/corpus_pos";
    const std::string out_pos = dir + "/out_pos";
    const std::string corpus_neg = dir + "/corpus_neg";
    const std::string out_neg = dir + "/out_neg";
    std::string error;
    const bool setup_ok =
        MakeDirectories(corpus_pos, &error) &&
        MakeDirectories(corpus_neg, &error) &&
        WriteStringToFile(corpus_pos + "/000001.js",
                          std::string(kHook) + kReturnDiff, &error) &&
        WriteStringToFile(corpus_pos + "/.hidden.js",
                          std::string(kHook) + kReturnDiff, &error) &&
        WriteStringToFile(corpus_pos + "/000002.tmp",
                          std::string(kHook) + kReturnDiff, &error) &&
        WriteStringToFile(corpus_neg + "/000001.js", kPure[0], &error);

    std::vector<std::string> pos_args =
        BaseSelfDiffCommandArgs(target, corpus_pos, out_pos);
    pos_args.push_back("--duration=0");
    const ProcessResult pos_proc =
        setup_ok ? RunProcess(self_exe, pos_args,
                              TargetOptions::InheritedEnvironment(),
                              kCommandTimeoutUs)
                 : ProcessResult();

    std::string pos_events_text;
    const bool pos_events_read =
        pos_proc.started &&
        ReadFileToString(out_pos + "/events.jsonl", &pos_events_text, &error);
    const std::vector<std::string> pos_files =
        ListFiles(out_pos + "/selfdiff", ".js");
    const std::vector<JsonValue> pos_diffs =
        EventsNamed(pos_events_text, "selfdiff");
    const std::vector<JsonValue> pos_stats =
        EventsNamed(pos_events_text, "stats");
    const std::vector<JsonValue> pos_end = EventsNamed(pos_events_text, "end");
    bool pos_file_ok = false;
    for (const std::string& file : pos_files) {
      std::string text;
      std::string header_error;
      if (!ReadFileToString(file, &text, &error)) {
        continue;
      }
      const std::string prefix = "// redline selfdiff: ";
      const size_t line_end = text.find('\n');
      JsonValue header;
      pos_file_ok =
          pos_file_ok ||
          (text.starts_with(prefix) && line_end != std::string::npos &&
           JsonValue::Parse(std::string_view(text).substr(
                                prefix.size(), line_end - prefix.size()),
                            &header, &header_error) &&
           header.GetString("fn", "") == "f" &&
           header.GetString("kind", "") == "ret" &&
           header.GetString("d8_args", "").find("--allow-natives-syntax") !=
               std::string::npos &&
           text.find("hook.tier", line_end) != std::string::npos &&
           text.find(kSelfDiffSentinel, line_end) != std::string::npos);
    }
    bool pos_event_ok = false;
    for (const JsonValue& event : pos_diffs) {
      pos_event_ok = pos_event_ok ||
                     (event.GetString("fn", "") == "f" &&
                      event.GetString("kind", "") == "ret" &&
                      FileExists(out_pos + "/" + event.GetString("file", "")));
    }
    const bool pos_stats_ok =
        !pos_stats.empty() &&
        pos_stats.back().GetInt("sweep_files_seen", -1) == 1 &&
        pos_stats.back().GetInt("sweep_files_pure", -1) == 1 &&
        pos_stats.back().GetInt("sweep_executions", 0) > 0 &&
        pos_stats.back().GetInt("mutate_executions", -1) == 0 &&
        pos_stats.back().GetInt("invalid", -1) == 0 &&
        pos_stats.back().GetInt("crashed", -1) == 0 &&
        pos_stats.back().Has("selfdiff_bail_impure") &&
        pos_stats.back().Has("selfdiff_bail_clone") &&
        pos_stats.back().Has("selfdiff_bail_early_tier") &&
        pos_stats.back().Has("selfdiff_bail_throw") &&
        pos_stats.back().Has("selfdiff_bail_unopt") &&
        pos_stats.back().Has("selfdiff_unopt_diff") &&
        pos_stats.back().Has("selfdiff_rejected") &&
        pos_stats.back().GetInt("selfdiff_known_diff", -1) == 0 &&
        pos_stats.back().GetInt("selfdiff_saved", 0) >= 1 &&
        pos_stats.back().GetInt("selfdiff_ok", 0) ==
            pos_stats.back().GetInt("sweep_executions", -1);
    const bool pos_end_ok =
        !pos_end.empty() && pos_end.back().GetString("reason", "") == "stop";
    const bool pos_ok = pos_proc.started && pos_proc.signal == 0 &&
                        pos_proc.exit_code == kExitOk && pos_events_read &&
                        pos_file_ok && pos_event_ok && pos_stats_ok &&
                        pos_end_ok;

    std::vector<std::string> neg_args =
        BaseSelfDiffCommandArgs(target, corpus_neg, out_neg);
    neg_args.push_back("--duration=0");
    const ProcessResult neg_proc =
        setup_ok ? RunProcess(self_exe, neg_args,
                              TargetOptions::InheritedEnvironment(),
                              kCommandTimeoutUs)
                 : ProcessResult();

    std::string neg_events_text;
    const bool neg_events_read =
        neg_proc.started &&
        ReadFileToString(out_neg + "/events.jsonl", &neg_events_text, &error);
    const std::vector<JsonValue> neg_diffs =
        EventsNamed(neg_events_text, "selfdiff");
    const std::vector<JsonValue> neg_stats =
        EventsNamed(neg_events_text, "stats");
    const std::vector<JsonValue> neg_end = EventsNamed(neg_events_text, "end");
    const bool neg_stats_ok =
        !neg_stats.empty() &&
        neg_stats.back().GetInt("sweep_files_seen", -1) == 1 &&
        neg_stats.back().GetInt("sweep_files_pure", -1) == 1 &&
        neg_stats.back().GetInt("sweep_executions", 0) > 0 &&
        neg_stats.back().GetInt("crashed", -1) == 0 &&
        neg_stats.back().GetInt("selfdiff_saved", -1) == 0 &&
        neg_stats.back().GetInt("selfdiff_ok", 0) > 0;
    const bool neg_end_ok =
        !neg_end.empty() && neg_end.back().GetString("reason", "") == "stop";
    const bool neg_ok = neg_proc.started && neg_proc.signal == 0 &&
                        neg_proc.exit_code == kExitOk && neg_events_read &&
                        !IsDirectory(out_neg + "/selfdiff") &&
                        neg_diffs.empty() && neg_stats_ok && neg_end_ok;

    const bool all_ok = setup_ok && pos_ok && neg_ok;
    std::string details = StringPrintf(
        "pos=%d (exit=%d files=%zu events=%zu stats=%d end=%d) "
        "neg=%d (exit=%d dir=%d diffs=%zu stats=%d end=%d)",
        pos_ok, pos_proc.exit_code, pos_files.size(), pos_diffs.size(),
        pos_stats_ok, pos_end_ok, neg_ok, neg_proc.exit_code,
        IsDirectory(out_neg + "/selfdiff"), neg_diffs.size(), neg_stats_ok,
        neg_end_ok);
    if (!all_ok && !pos_proc.stderr_text.empty()) {
      details += " pos_stderr=" + pos_proc.stderr_text;
    }
    if (!all_ok && !neg_proc.stderr_text.empty()) {
      details += " neg_stderr=" + neg_proc.stderr_text;
    }
    checker->Check(
        "SelfDiff d8: redline selfdiff --duration=0 catches a synthetic diff "
        "and creates no selfdiff directory for a pure program",
        all_ok, details);
  }

  // 2. Watch mode picks up a new file and runs Phase 2 differential mutations.
  {
    const std::string corpus_watch = dir + "/corpus_watch";
    const std::string out_watch = dir + "/out_watch";
    std::string error;
    const bool setup_ok = MakeDirectories(corpus_watch, &error);
    std::atomic<bool> wrote_file{false};
    std::atomic<bool> stop_writer{false};
    std::thread writer([&] {
      if (!setup_ok) {
        return;
      }
      Stopwatch wait_clock;
      while (!stop_writer.load() && wait_clock.ElapsedSeconds() < 15.0) {
        std::string events;
        std::string read_err;
        if (ReadFileToString(out_watch + "/events.jsonl", &events, &read_err) &&
            events.find("\"start\"") != std::string::npos) {
          break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
      }
      if (stop_writer.load()) {
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
      const std::string tmp_path = corpus_watch + "/.000001.js.tmp";
      const std::string final_path = corpus_watch + "/000001.js";
      std::string write_err;
      if (WriteStringToFile(tmp_path, kPure[0], &write_err) &&
          std::rename(tmp_path.c_str(), final_path.c_str()) == 0) {
        wrote_file.store(true);
      }
    });

    std::vector<std::string> watch_args =
        BaseSelfDiffCommandArgs(target, corpus_watch, out_watch);
    watch_args.push_back("--duration=4");
    watch_args.push_back("--stats-interval=1");
    const ProcessResult watch_proc =
        setup_ok ? RunProcess(self_exe, watch_args,
                              TargetOptions::InheritedEnvironment(),
                              kCommandTimeoutUs)
                 : ProcessResult();
    stop_writer.store(true);
    writer.join();

    std::string watch_events_text;
    const bool watch_events_read =
        watch_proc.started && ReadFileToString(out_watch + "/events.jsonl",
                                               &watch_events_text, &error);
    const std::vector<JsonValue> watch_stats =
        EventsNamed(watch_events_text, "stats");
    const std::vector<JsonValue> watch_end =
        EventsNamed(watch_events_text, "end");
    const int64_t seen =
        watch_stats.empty() ? -1
                            : watch_stats.back().GetInt("sweep_files_seen", -1);
    const int64_t pure =
        watch_stats.empty() ? -1
                            : watch_stats.back().GetInt("sweep_files_pure", -1);
    const int64_t pure_corpus =
        watch_stats.empty() ? -1 : watch_stats.back().GetInt("pure_corpus", -1);
    const int64_t mutate_execs =
        watch_stats.empty()
            ? -1
            : watch_stats.back().GetInt("mutate_executions", -1);
    const int64_t crashed =
        watch_stats.empty() ? -1 : watch_stats.back().GetInt("crashed", -1);
    const bool end_ok = !watch_end.empty() &&
                        watch_end.back().GetString("reason", "") == "stop";
    const bool watch_ok =
        setup_ok && wrote_file.load() && watch_proc.started &&
        watch_proc.signal == 0 && watch_proc.exit_code == kExitOk &&
        watch_events_read && seen == 1 && pure == 1 && pure_corpus == 1 &&
        mutate_execs > 0 && crashed == 0 && end_ok;

    std::string watch_details = StringPrintf(
        "wrote=%d exit=%d seen=%lld pure=%lld pure_corpus=%lld "
        "mutate=%lld crashed=%lld end=%d",
        wrote_file.load(), watch_proc.exit_code, static_cast<long long>(seen),
        static_cast<long long>(pure), static_cast<long long>(pure_corpus),
        static_cast<long long>(mutate_execs), static_cast<long long>(crashed),
        end_ok);
    if (!watch_ok && !watch_proc.stderr_text.empty()) {
      watch_details += " stderr=" + watch_proc.stderr_text;
    }
    checker->Check(
        "SelfDiff d8: redline selfdiff --duration=4 watches a new corpus file "
        "and runs Phase 2 mutations",
        watch_ok, watch_details);
  }

  // 3. Deferred retry recovers 0-byte, truncated and updated corpus files.
  {
    const std::string corpus_partial = dir + "/corpus_partial";
    const std::string out_partial = dir + "/out_partial";
    std::string error;
    const bool setup_ok =
        MakeDirectories(corpus_partial, &error) &&
        WriteStringToFile(corpus_partial + "/000001.js", "", &error) &&
        WriteStringToFile(corpus_partial + "/000002.js",
                          "function f(a) { return ", &error) &&
        WriteStringToFile(corpus_partial + "/000003.js",
                          "function f(a) { return a + 1; }\nf(1);\n", &error);
    std::atomic<bool> completed_files{false};
    std::atomic<bool> stop_writer{false};
    std::thread writer([&] {
      if (!setup_ok) {
        return;
      }
      // Wait until the worker sweeps `000003.js` and logs `sweep_files_pure` >=
      // 1.
      Stopwatch wait_clock;
      bool saw_initial_pure = false;
      while (!stop_writer.load() && wait_clock.ElapsedSeconds() < 5.0) {
        std::string events;
        std::string read_err;
        if (ReadFileToString(out_partial + "/events.jsonl", &events,
                             &read_err)) {
          const std::vector<JsonValue> stats = EventsNamed(events, "stats");
          if (!stats.empty() &&
              stats.back().GetInt("sweep_files_pure", 0) >= 1) {
            saw_initial_pure = true;
            break;
          }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
      }
      if (stop_writer.load() || !saw_initial_pure) {
        return;
      }
      auto atomic_replace = [&](const std::string& name,
                                std::string_view text) {
        const std::string tmp_path = corpus_partial + "/." + name + ".tmp";
        const std::string dst_path = corpus_partial + "/" + name;
        std::string write_err;
        return WriteStringToFile(tmp_path, text, &write_err) &&
               std::rename(tmp_path.c_str(), dst_path.c_str()) == 0;
      };
      const bool ok1 =
          atomic_replace("000001.js", std::string(kHook) + kReturnDiff);
      const bool ok2 = atomic_replace("000002.js", kPure[0]);
      const bool ok3 =
          atomic_replace("000003.js", std::string(kHook) + kArgumentDiff);
      completed_files.store(ok1 && ok2 && ok3);
    });

    std::vector<std::string> partial_args =
        BaseSelfDiffCommandArgs(target, corpus_partial, out_partial);
    partial_args.push_back("--duration=5");
    partial_args.push_back("--stats-interval=0.2");
    partial_args.push_back("--no-mutate-pure");
    const ProcessResult partial_proc =
        setup_ok ? RunProcess(self_exe, partial_args,
                              TargetOptions::InheritedEnvironment(),
                              kCommandTimeoutUs)
                 : ProcessResult();
    stop_writer.store(true);
    writer.join();

    std::string partial_events_text;
    const bool partial_events_read =
        partial_proc.started && ReadFileToString(out_partial + "/events.jsonl",
                                                 &partial_events_text, &error);
    const std::vector<std::string> partial_files =
        ListFiles(out_partial + "/selfdiff", ".js");
    const std::vector<JsonValue> partial_diffs =
        EventsNamed(partial_events_text, "selfdiff");
    const std::vector<JsonValue> partial_stats =
        EventsNamed(partial_events_text, "stats");
    const std::vector<JsonValue> partial_end =
        EventsNamed(partial_events_text, "end");
    bool saw_ret = false;
    bool saw_arg = false;
    for (const JsonValue& event : partial_diffs) {
      saw_ret = saw_ret || event.GetString("kind", "") == "ret";
      saw_arg = saw_arg || event.GetString("kind", "") == "arg";
    }
    const int64_t seen = partial_stats.empty() ? -1
                                               : partial_stats.back().GetInt(
                                                     "sweep_files_seen", -1);
    const int64_t pure = partial_stats.empty() ? -1
                                               : partial_stats.back().GetInt(
                                                     "sweep_files_pure", -1);
    const int64_t saved = partial_stats.empty() ? -1
                                                : partial_stats.back().GetInt(
                                                      "selfdiff_saved", -1);
    const int64_t crashed =
        partial_stats.empty() ? -1 : partial_stats.back().GetInt("crashed", -1);
    const bool end_ok = !partial_end.empty() &&
                        partial_end.back().GetString("reason", "") == "stop";
    const bool partial_ok =
        setup_ok && completed_files.load() && partial_proc.started &&
        partial_proc.signal == 0 && partial_proc.exit_code == kExitOk &&
        partial_events_read && seen == 3 && pure >= 4 && saved >= 2 &&
        saw_ret && saw_arg && !partial_files.empty() && crashed == 0 && end_ok;
    std::string partial_details = StringPrintf(
        "completed=%d exit=%d seen=%lld pure=%lld saved=%lld ret=%d arg=%d "
        "files=%zu crashed=%lld end=%d",
        completed_files.load(), partial_proc.exit_code,
        static_cast<long long>(seen), static_cast<long long>(pure),
        static_cast<long long>(saved), saw_ret, saw_arg, partial_files.size(),
        static_cast<long long>(crashed), end_ok);
    if (!partial_ok && !partial_proc.stderr_text.empty()) {
      partial_details += " stderr=" + partial_proc.stderr_text;
    }
    checker->Check(
        "SelfDiff d8: redline selfdiff retries 0-byte, truncated and updated "
        "corpus files once complete",
        partial_ok, partial_details);
  }

  // 4. The command stops after `kMaxConsecutiveFailures` target failures.
  {
    const std::string corpus_fail = dir + "/corpus_fail";
    const std::string out_fail = dir + "/out_fail";
    const std::string flaky_d8 = dir + "/flaky_d8.sh";
    const std::string spawn_marker = dir + "/spawned";
    std::string error;
    bool setup_ok = MakeDirectories(corpus_fail, &error);
    for (int i = 1; i <= 12 && setup_ok; i++) {
      const std::string src =
          StringPrintf("function f(a) { return a + %d; }\nf(%d);\n", i, i);
      setup_ok = WriteStringToFile(
          StringPrintf("%s/%06d.js", corpus_fail.c_str(), i), src, &error);
    }
    const std::string wrapper =
        "#!/bin/sh\n"
        "if [ ! -f '" +
        spawn_marker +
        "' ]; then\n"
        "  : > '" +
        spawn_marker +
        "'\n"
        "  exec '" +
        target.executable +
        "' \"$@\"\n"
        "fi\n"
        "exit 1\n";
    setup_ok = setup_ok && WriteStringToFile(flaky_d8, wrapper, &error) &&
               chmod(flaky_d8.c_str(), 0755) == 0;

    TargetOptions flaky_target = target;
    flaky_target.executable = flaky_d8;
    std::vector<std::string> fail_args =
        BaseSelfDiffCommandArgs(flaky_target, corpus_fail, out_fail);
    fail_args.push_back("--max-execs-before-respawn=1");
    fail_args.push_back("--sweep-trials=1");
    fail_args.push_back("--duration=30");
    const ProcessResult fail_proc =
        setup_ok ? RunProcess(self_exe, fail_args,
                              TargetOptions::InheritedEnvironment(),
                              kCommandTimeoutUs)
                 : ProcessResult();

    std::string fail_events_text;
    const bool fail_events_read =
        fail_proc.started &&
        ReadFileToString(out_fail + "/events.jsonl", &fail_events_text, &error);
    const std::vector<JsonValue> fail_stats =
        EventsNamed(fail_events_text, "stats");
    const std::vector<JsonValue> fail_end =
        EventsNamed(fail_events_text, "end");
    const int64_t infra =
        fail_stats.empty()
            ? -1
            : fail_stats.back().GetInt("infrastructure_failures", -1);
    const bool end_failure =
        !fail_end.empty() &&
        fail_end.back().GetString("reason", "") == "failure";
    const bool fail_ok = setup_ok && fail_proc.started &&
                         fail_proc.signal == 0 &&
                         fail_proc.exit_code == kExitFailure &&
                         fail_events_read && infra >= 10 && end_failure;
    std::string fail_details = StringPrintf(
        "exit=%d infra=%lld end_failure=%d wall_ms=%.0f", fail_proc.exit_code,
        static_cast<long long>(infra), end_failure,
        static_cast<double>(fail_proc.wall_us) / 1000.0);
    if (!fail_ok && !fail_proc.stderr_text.empty()) {
      fail_details += " stderr=" + fail_proc.stderr_text;
    }
    checker->Check(
        "SelfDiff d8: redline selfdiff stops with failure after repeated "
        "target infrastructure failures",
        fail_ok, fail_details);
  }

  // 5. `redline selfdiff` counts stack-limit `RangeError` differences without
  // saving them, and saves other `RangeError` differences such as `toFixed`.
  {
    const std::string corpus_known = dir + "/corpus_known";
    const std::string out_known = dir + "/out_known";
    const std::string corpus_digits = dir + "/corpus_digits";
    const std::string out_digits = dir + "/out_digits";
    std::string error;
    const std::string known_src =
        "const hook = {get tier() { if (%ActiveTierIsMaglev(f) || "
        "%ActiveTierIsTurbofan(f)) { "
        "throw new RangeError(\"Maximum call stack size exceeded\"); } "
        "return 0; }};\n"
        "function f(a) { return a + hook.tier; }\nf(1);\n";
    const std::string digits_src =
        std::string(kHook) +
        "function f(a) { return a.toFixed(1 + hook.tier * 999); }\nf(1);\n";
    const bool setup_ok =
        MakeDirectories(corpus_known, &error) &&
        MakeDirectories(corpus_digits, &error) &&
        WriteStringToFile(corpus_known + "/000001.js", known_src, &error) &&
        WriteStringToFile(corpus_digits + "/000001.js", digits_src, &error);

    std::vector<std::string> known_args =
        BaseSelfDiffCommandArgs(target, corpus_known, out_known);
    known_args.push_back("--duration=0");
    const ProcessResult known_proc =
        setup_ok ? RunProcess(self_exe, known_args,
                              TargetOptions::InheritedEnvironment(),
                              kCommandTimeoutUs)
                 : ProcessResult();
    std::string known_events;
    const bool known_read =
        known_proc.started &&
        ReadFileToString(out_known + "/events.jsonl", &known_events, &error);
    const std::vector<JsonValue> k_stats = EventsNamed(known_events, "stats");
    const std::vector<JsonValue> k_diffs =
        EventsNamed(known_events, "selfdiff");
    const int64_t known_count =
        k_stats.empty() ? -1 : k_stats.back().GetInt("selfdiff_known_diff", -1);
    const int64_t known_saved =
        k_stats.empty() ? -1 : k_stats.back().GetInt("selfdiff_saved", -1);
    const bool stack_ok =
        setup_ok && known_proc.started && known_proc.signal == 0 &&
        known_proc.exit_code == kExitOk && known_read && known_count >= 1 &&
        known_saved == 0 && k_diffs.empty() &&
        !IsDirectory(out_known + "/selfdiff");

    std::vector<std::string> digits_args =
        BaseSelfDiffCommandArgs(target, corpus_digits, out_digits);
    digits_args.push_back("--duration=0");
    const ProcessResult digits_proc =
        setup_ok ? RunProcess(self_exe, digits_args,
                              TargetOptions::InheritedEnvironment(),
                              kCommandTimeoutUs)
                 : ProcessResult();
    std::string digits_events;
    const bool digits_read =
        digits_proc.started &&
        ReadFileToString(out_digits + "/events.jsonl", &digits_events, &error);
    const std::vector<JsonValue> d_stats = EventsNamed(digits_events, "stats");
    const int64_t digits_known =
        d_stats.empty() ? -1 : d_stats.back().GetInt("selfdiff_known_diff", -1);
    const int64_t digits_saved =
        d_stats.empty() ? -1 : d_stats.back().GetInt("selfdiff_saved", -1);
    const bool digits_ok = setup_ok && digits_proc.started &&
                           digits_proc.signal == 0 &&
                           digits_proc.exit_code == kExitOk && digits_read &&
                           digits_known == 0 && digits_saved >= 1;

    checker->Check(
        "SelfDiff d8: redline selfdiff filters stack-limit RangeError "
        "differences and saves toFixed RangeError differences",
        stack_ok && digits_ok,
        StringPrintf("stack(known=%lld saved=%lld dir=%d) "
                     "digits(known=%lld saved=%lld)",
                     static_cast<long long>(known_count),
                     static_cast<long long>(known_saved),
                     IsDirectory(out_known + "/selfdiff"),
                     static_cast<long long>(digits_known),
                     static_cast<long long>(digits_saved)));
  }

  // 6. Parse errors increment `invalid`, and runtime errors do not.
  {
    const std::string corpus_invalid = dir + "/corpus_invalid";
    const std::string out_invalid = dir + "/out_invalid";
    std::string error;
    const std::string invalid_src =
        "function f(a) { return a + 1; }\nlet x = 1;\nlet x = 2;\nf(1);\n";
    const std::string runtime_fail_src =
        "function f(a) { return a + 1; }\nf(1);\nthrow new Error(\"x\");\n";
    const bool setup_ok =
        MakeDirectories(corpus_invalid, &error) &&
        WriteStringToFile(corpus_invalid + "/000001.js", invalid_src, &error) &&
        WriteStringToFile(corpus_invalid + "/000002.js", runtime_fail_src,
                          &error);
    std::vector<std::string> invalid_args =
        BaseSelfDiffCommandArgs(target, corpus_invalid, out_invalid);
    invalid_args.push_back("--sweep-trials=1");
    invalid_args.push_back("--duration=0");
    const ProcessResult invalid_proc =
        setup_ok ? RunProcess(self_exe, invalid_args,
                              TargetOptions::InheritedEnvironment(),
                              kCommandTimeoutUs)
                 : ProcessResult();
    std::string events_text;
    const bool events_read =
        invalid_proc.started &&
        ReadFileToString(out_invalid + "/events.jsonl", &events_text, &error);
    const std::vector<JsonValue> stats = EventsNamed(events_text, "stats");
    const int64_t failed =
        stats.empty() ? -1 : stats.back().GetInt("failed", -1);
    const int64_t invalid =
        stats.empty() ? -1 : stats.back().GetInt("invalid", -1);
    const bool invalid_ok = setup_ok && invalid_proc.started &&
                            invalid_proc.signal == 0 &&
                            invalid_proc.exit_code == kExitOk && events_read &&
                            failed == 2 && invalid == 1;
    checker->Check(
        "SelfDiff d8: redline selfdiff counts parse errors in invalid and "
        "excludes runtime exceptions",
        invalid_ok,
        StringPrintf("exit=%d failed=%lld invalid=%lld", invalid_proc.exit_code,
                     static_cast<long long>(failed),
                     static_cast<long long>(invalid)));
  }

  // 7. Refuses to start when d8 flags omit `--allow-natives-syntax`.
  {
    const std::string corpus_no_natives = dir + "/corpus_no_natives";
    const std::string out_no_natives = dir + "/out_no_natives";
    std::string error;
    const bool setup_ok = MakeDirectories(corpus_no_natives, &error);
    TargetOptions no_natives = target;
    no_natives.args = {"--fuzzing"};
    std::vector<std::string> args =
        BaseSelfDiffCommandArgs(no_natives, corpus_no_natives, out_no_natives);
    args.push_back("--duration=0");
    const ProcessResult proc =
        setup_ok
            ? RunProcess(self_exe, args, TargetOptions::InheritedEnvironment(),
                         kCommandTimeoutUs)
            : ProcessResult();
    const bool refused =
        setup_ok && proc.started && proc.signal == 0 &&
        proc.exit_code == kExitUsage &&
        proc.stderr_text.find("--allow-natives-syntax") != std::string::npos;
    checker->Check(
        "SelfDiff d8: redline selfdiff refuses to start without "
        "--allow-natives-syntax",
        refused,
        StringPrintf("exit=%d stderr=%s", proc.exit_code,
                     proc.stderr_text.c_str()));
  }

  // 8. Refuses to overwrite `OUT/events.jsonl` of another command or with a
  // long first line, and accepts an existing `redline selfdiff` log.
  {
    const std::string corpus_reuse = dir + "/corpus_reuse";
    const std::string out_fuzz = dir + "/out_fuzz";
    const std::string out_long = dir + "/out_long";
    const std::string out_self = dir + "/out_self";
    std::string error;
    const std::string fuzz_events =
        "{\"t\":0,\"event\":\"start\"}\n{\"t\":1,\"event\":\"stats\"}\n";
    const std::string long_events(70 * 1024, 'x');
    const std::string self_events =
        "{\"t\":0,\"event\":\"start\",\"command\":\"selfdiff\"}\n"
        "{\"t\":1,\"event\":\"end\",\"reason\":\"stop\"}\n";
    const bool setup_ok =
        MakeDirectories(corpus_reuse, &error) &&
        MakeDirectories(out_fuzz, &error) &&
        MakeDirectories(out_long, &error) &&
        MakeDirectories(out_self, &error) &&
        WriteStringToFile(out_fuzz + "/events.jsonl", fuzz_events, &error) &&
        WriteStringToFile(out_long + "/events.jsonl", long_events, &error) &&
        WriteStringToFile(out_self + "/events.jsonl", self_events, &error);
    std::vector<std::string> fuzz_args =
        BaseSelfDiffCommandArgs(target, corpus_reuse, out_fuzz);
    fuzz_args.push_back("--duration=0");
    const ProcessResult fuzz_proc =
        setup_ok ? RunProcess(self_exe, fuzz_args,
                              TargetOptions::InheritedEnvironment(),
                              kCommandTimeoutUs)
                 : ProcessResult();
    std::string after_fuzz;
    const bool fuzz_intact =
        ReadFileToString(out_fuzz + "/events.jsonl", &after_fuzz, &error) &&
        after_fuzz == fuzz_events;

    std::vector<std::string> long_args =
        BaseSelfDiffCommandArgs(target, corpus_reuse, out_long);
    long_args.push_back("--duration=0");
    const ProcessResult long_proc =
        setup_ok ? RunProcess(self_exe, long_args,
                              TargetOptions::InheritedEnvironment(),
                              kCommandTimeoutUs)
                 : ProcessResult();
    std::string after_long;
    const bool long_intact =
        ReadFileToString(out_long + "/events.jsonl", &after_long, &error) &&
        after_long == long_events;

    std::vector<std::string> self_args =
        BaseSelfDiffCommandArgs(target, corpus_reuse, out_self);
    self_args.push_back("--duration=0");
    const ProcessResult self_proc =
        setup_ok ? RunProcess(self_exe, self_args,
                              TargetOptions::InheritedEnvironment(),
                              kCommandTimeoutUs)
                 : ProcessResult();
    checker->Check(
        "SelfDiff d8: redline selfdiff refuses to truncate events.jsonl of "
        "another command or an oversized header line",
        setup_ok && fuzz_proc.started && fuzz_proc.signal == 0 &&
            fuzz_proc.exit_code == kExitUsage && fuzz_intact &&
            long_proc.started && long_proc.signal == 0 &&
            long_proc.exit_code == kExitUsage && long_intact &&
            self_proc.started && self_proc.signal == 0 &&
            self_proc.exit_code == kExitOk,
        StringPrintf("fuzz_exit=%d intact=%d long_exit=%d intact=%d "
                     "self_exit=%d",
                     fuzz_proc.exit_code, fuzz_intact, long_proc.exit_code,
                     long_intact, self_proc.exit_code));
  }

  // 9. Counts a forged sentinel line in `selfdiff_rejected` without saving it.
  {
    const std::string corpus_forged = dir + "/corpus_forged";
    const std::string out_forged = dir + "/out_forged";
    std::string error;
    const std::string forged_src =
        "function f(a) { return a + 1; }\n"
        "f(1);\n"
        "(typeof redline === 'function' ? redline : fuzzilli)("
        "typeof redline === 'function' ? 'REDLINE_PRINT' : 'FUZZILLI_PRINT', "
        "'__SELFDIFF__ {\"fn\":\"f\",\"tier\":\"maglev\",\"kind\":\"ret\","
        "\"ref\":\"1\",\"opt\":\"2\",\"id\":\"0123456789abcdef\"}');\n";
    const bool setup_ok =
        MakeDirectories(corpus_forged, &error) &&
        WriteStringToFile(corpus_forged + "/000001.js", forged_src, &error);
    std::vector<std::string> args =
        BaseSelfDiffCommandArgs(target, corpus_forged, out_forged);
    args.push_back("--duration=0");
    const ProcessResult proc =
        setup_ok
            ? RunProcess(self_exe, args, TargetOptions::InheritedEnvironment(),
                         kCommandTimeoutUs)
            : ProcessResult();
    std::string events_text;
    const bool read_ok =
        proc.started &&
        ReadFileToString(out_forged + "/events.jsonl", &events_text, &error);
    const std::vector<JsonValue> stats = EventsNamed(events_text, "stats");
    const int64_t rejected =
        stats.empty() ? -1 : stats.back().GetInt("selfdiff_rejected", -1);
    const int64_t saved =
        stats.empty() ? -1 : stats.back().GetInt("selfdiff_saved", -1);
    checker->Check(
        "SelfDiff d8: redline selfdiff rejects a forged sentinel line without "
        "a matching harness",
        setup_ok && proc.started && proc.signal == 0 &&
            proc.exit_code == kExitOk && read_ok && rejected >= 1 &&
            saved == 0 && !IsDirectory(out_forged + "/selfdiff"),
        StringPrintf("exit=%d rejected=%lld saved=%lld dir=%d", proc.exit_code,
                     static_cast<long long>(rejected),
                     static_cast<long long>(saved),
                     IsDirectory(out_forged + "/selfdiff")));
  }

  // 10. `--tunable=selfdiff.max_saved=1` caps saved files, and an old tunable
  // name fails with usage error.
  {
    const std::string corpus_tun = dir + "/corpus_tun";
    const std::string out_tun = dir + "/out_tun";
    const std::string out_old = dir + "/out_old";
    std::string error;
    const bool setup_ok =
        MakeDirectories(corpus_tun, &error) &&
        WriteStringToFile(corpus_tun + "/000001.js",
                          std::string(kHook) + kReturnDiff, &error);
    std::vector<std::string> cap_args =
        BaseSelfDiffCommandArgs(target, corpus_tun, out_tun);
    cap_args.push_back("--duration=0");
    cap_args.push_back("--tunable=selfdiff.max_saved=1");
    const ProcessResult cap_proc =
        setup_ok ? RunProcess(self_exe, cap_args,
                              TargetOptions::InheritedEnvironment(),
                              kCommandTimeoutUs)
                 : ProcessResult();
    std::string events_text;
    const bool read_ok =
        cap_proc.started &&
        ReadFileToString(out_tun + "/events.jsonl", &events_text, &error);
    const std::vector<JsonValue> stats = EventsNamed(events_text, "stats");
    const int64_t saved =
        stats.empty() ? -1 : stats.back().GetInt("selfdiff_saved", -1);

    std::vector<std::string> old_args =
        BaseSelfDiffCommandArgs(target, corpus_tun, out_old);
    old_args.push_back("--duration=0");
    old_args.push_back("--tunable=mutators.SelfDiff.log_bails=1");
    const ProcessResult old_proc =
        setup_ok ? RunProcess(self_exe, old_args,
                              TargetOptions::InheritedEnvironment(),
                              kCommandTimeoutUs)
                 : ProcessResult();
    checker->Check(
        "SelfDiff d8: redline selfdiff applies selfdiff.max_saved and rejects "
        "removed tunable names",
        setup_ok && cap_proc.started && cap_proc.exit_code == kExitOk &&
            read_ok && saved == 1 && old_proc.started &&
            old_proc.exit_code == kExitUsage,
        StringPrintf("cap_exit=%d saved=%lld old_exit=%d", cap_proc.exit_code,
                     static_cast<long long>(saved), old_proc.exit_code));
  }

  // 11. Runs with `--jobs=2 --preset=maglev`.
  {
    const std::string corpus_mt = dir + "/corpus_mt";
    const std::string out_mt = dir + "/out_mt";
    std::string error;
    const bool setup_ok =
        MakeDirectories(corpus_mt, &error) &&
        WriteStringToFile(corpus_mt + "/000001.js",
                          std::string(kHook) + kReturnDiff, &error) &&
        WriteStringToFile(corpus_mt + "/000002.js",
                          std::string(kHook) + kArgumentDiff, &error);
    std::vector<std::string> args = {
        "selfdiff",
        "--d8=" + target.executable,
        std::string("--target-kind=") + TargetKindName(target.kind),
        "--preset=maglev",
        "--corpus=" + corpus_mt,
        "--out=" + out_mt,
        "--jobs=2",
        "--seed=1",
        "--duration=0",
        "--no-introspect",
        "--quiet",
    };
    AppendTargetEnvArg(target, &args);
    const ProcessResult proc =
        setup_ok
            ? RunProcess(self_exe, args, TargetOptions::InheritedEnvironment(),
                         kCommandTimeoutUs)
            : ProcessResult();
    std::string events_text;
    const bool read_ok =
        proc.started &&
        ReadFileToString(out_mt + "/events.jsonl", &events_text, &error);
    const std::vector<JsonValue> starts = EventsNamed(events_text, "start");
    const std::vector<JsonValue> stats = EventsNamed(events_text, "stats");
    const int64_t saved =
        stats.empty() ? -1 : stats.back().GetInt("selfdiff_saved", -1);
    const bool rand_flags =
        !starts.empty() && starts[0].GetBool("randomize_d8_flags", false);
    checker->Check(
        "SelfDiff d8: redline selfdiff runs with --jobs=2 --preset=maglev",
        setup_ok && proc.started && proc.signal == 0 &&
            proc.exit_code == kExitOk && read_ok && saved >= 1 && rand_flags,
        StringPrintf("exit=%d saved=%lld rand_flags=%d", proc.exit_code,
                     static_cast<long long>(saved), rand_flags));
  }

  // 12. `SIGTERM` during `--duration=30` stops cleanly with exit 0, an `end`
  // event and no remaining d8 child process.
  {
    const std::string corpus_sig = dir + "/corpus_sig";
    const std::string out_sig = dir + "/out_sig";
    const std::string record_d8 = dir + "/record_d8.sh";
    const std::string pid_file = dir + "/d8_pids.txt";
    std::string error;
    const std::string wrapper =
        "#!/bin/sh\n"
        "printf '%s\\n' \"$$\" >> '" +
        pid_file +
        "'\n"
        "exec '" +
        target.executable + "' \"$@\"\n";
    const bool setup_ok =
        MakeDirectories(corpus_sig, &error) &&
        WriteStringToFile(corpus_sig + "/000001.js", kPure[0], &error) &&
        WriteStringToFile(record_d8, wrapper, &error) &&
        chmod(record_d8.c_str(), 0755) == 0;
    TargetOptions sig_target = target;
    sig_target.executable = record_d8;
    std::vector<std::string> args =
        BaseSelfDiffCommandArgs(sig_target, corpus_sig, out_sig);
    args.push_back("--duration=30");
    bool sig_ok = false;
    std::string sig_details;
    if (setup_ok) {
      std::vector<char*> argv;
      argv.push_back(const_cast<char*>(self_exe.c_str()));
      for (std::string& arg : args) {
        argv.push_back(arg.data());
      }
      argv.push_back(nullptr);
      const pid_t pid = fork();
      if (pid == 0) {
        setpgid(0, 0);
        execv(self_exe.c_str(), argv.data());
        _exit(127);
      } else if (pid > 0) {
        setpgid(pid, pid);
        Stopwatch wait_clock;
        bool started_event = false;
        while (wait_clock.ElapsedSeconds() < 15.0) {
          std::string ev;
          std::string err_ignored;
          if (ReadFileToString(out_sig + "/events.jsonl", &ev, &err_ignored) &&
              ev.find("\"start\"") != std::string::npos) {
            started_event = true;
            break;
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        kill(pid, SIGTERM);
        int status = 0;
        bool reaped = false;
        Stopwatch stop_clock;
        while (stop_clock.ElapsedSeconds() < 15.0) {
          const pid_t w = waitpid(pid, &status, WNOHANG);
          if (w == pid) {
            reaped = true;
            break;
          }
          std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        if (!reaped) {
          kill(-pid, SIGKILL);
          waitpid(pid, &status, 0);
        }
        const bool group_gone = kill(-pid, 0) == -1 && errno == ESRCH;
        if (!group_gone) {
          kill(-pid, SIGKILL);
        }
        std::vector<pid_t> d8_pids;
        std::string pid_text;
        std::string pid_err;
        if (ReadFileToString(pid_file, &pid_text, &pid_err)) {
          size_t pos = 0;
          while (pos < pid_text.size()) {
            size_t nl = pid_text.find('\n', pos);
            if (nl == std::string::npos) {
              nl = pid_text.size();
            }
            const std::string line = pid_text.substr(pos, nl - pos);
            pos = nl + 1;
            if (line.empty()) {
              continue;
            }
            char* end = nullptr;
            const long value = std::strtol(line.c_str(), &end, 10);
            if (end != line.c_str() && *end == '\0' && value > 0) {
              d8_pids.push_back(static_cast<pid_t>(value));
            }
          }
        }
        auto all_d8_gone = [&]() {
          for (pid_t d8_pid : d8_pids) {
            if (!(kill(d8_pid, 0) == -1 && errno == ESRCH)) {
              return false;
            }
          }
          return true;
        };
        bool children_gone = !d8_pids.empty() && reaped && all_d8_gone();
        if (!d8_pids.empty() && reaped && !children_gone) {
          // Wait up to 200 ms for the kernel to reap every recorded d8 PID.
          Stopwatch reap_clock;
          while (reap_clock.ElapsedSeconds() < 0.2) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            if (all_d8_gone()) {
              children_gone = true;
              break;
            }
          }
        }
        if (!children_gone) {
          for (pid_t d8_pid : d8_pids) {
            kill(d8_pid, SIGKILL);
            kill(-d8_pid, SIGKILL);
          }
        }
        std::string events_text;
        const bool read_ok =
            ReadFileToString(out_sig + "/events.jsonl", &events_text, &error);
        const std::vector<JsonValue> ends = EventsNamed(events_text, "end");
        const bool end_stop =
            !ends.empty() && ends.back().GetString("reason", "") == "stop";
        const bool exited_zero =
            reaped && WIFEXITED(status) && WEXITSTATUS(status) == kExitOk;
        sig_ok = started_event && exited_zero && read_ok && end_stop &&
                 group_gone && !d8_pids.empty() && children_gone;
        sig_details = StringPrintf(
            "started=%d reaped=%d exit=%d end_stop=%d group_gone=%d "
            "d8_pids=%zu children_gone=%d",
            started_event, reaped, WIFEXITED(status) ? WEXITSTATUS(status) : -1,
            end_stop, group_gone, d8_pids.size(), children_gone);
      }
    }
    checker->Check(
        "SelfDiff d8: SIGTERM stops redline selfdiff cleanly with exit 0 and "
        "no remaining child process",
        sig_ok, sig_details);
  }

  RemoveTree(dir);
}

}  // namespace

void RunSelfDiffChecks(Checker* checker) {
  TunableRegistry::Instance().Reset();
  CheckInsertForTier(checker);
  CheckPurityFilter(checker);
  CheckOutput(checker);
  CheckScan(checker);
  CheckKnownSelfDiff(checker);
  CheckVerify(checker);
  CheckClaim(checker);
}

void RunSelfDiffExecutionChecks(Checker* checker, ScriptRunner* runner) {
  if (runner == nullptr) {
    return;
  }
  CheckPositive(checker, runner,
                "SelfDiff d8: the harness reports a result that depends on "
                "the tier (kind \"ret\"), and the target stays alive",
                std::string(kHook) + kReturnDiff, "ret");
  CheckPositive(checker, runner,
                "SelfDiff d8: the harness reports a parameter object that "
                "depends on the tier (kind \"arg\"), and the target stays "
                "alive",
                std::string(kHook) + kArgumentDiff, "arg");
  // A shell without `d8.serializer` uses the clone function of the harness.
  CheckPositive(checker, runner,
                "SelfDiff d8: the harness also reports the difference with "
                "its own clone function",
                std::string("d8.serializer = void 0;\n") + kHook + kReturnDiff,
                "ret");
  CheckThrownGetters(checker, runner);
  // The targets of the next checks have other d8 flags. The id 0 names the
  // coverage map of `runner`.
  CheckNegative(checker, runner->options(), 1,
                "SelfDiff d8: pure functions give no report with --maglev "
                "--no-turbofan --jit-fuzzing "
                "--optimize-on-next-call-optimizes-to-maglev",
                {"--maglev", "--no-turbofan", "--jit-fuzzing",
                 "--optimize-on-next-call-optimizes-to-maglev"});
  CheckNegative(checker, runner->options(), 1,
                "SelfDiff d8: pure functions give no report with --turbolev "
                "--turbolev-future --jit-fuzzing",
                {"--turbolev", "--turbolev-future", "--jit-fuzzing"});
}

void RunSelfDiffCommandChecks(Checker* checker, const TargetOptions& target) {
  CheckSelfDiffCommand(checker, target);
}

}  // namespace redline
