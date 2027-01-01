'use strict';
const {
  ArrayFrom,
  ArrayPrototypeEvery,
  ArrayPrototypeJoin,
  ArrayPrototypePush,
  ArrayPrototypePushApply,
  ArrayPrototypeSlice,
  ArrayPrototypeSome,
  ArrayPrototypeSplice,
  ArrayPrototypeUnshift,
  ArrayPrototypeUnshiftApply,
  BigInt,
  Error,
  FunctionPrototype,
  MathFloor,
  MathMax,
  MathRound,
  Number,
  NumberPrototypeToFixed,
  ObjectFreeze,
  ObjectKeys,
  ObjectSeal,
  Promise,
  PromisePrototypeThen,
  PromiseResolve,
  PromiseWithResolvers,
  ReflectApply,
  RegExpPrototypeExec,
  SafeMap,
  SafePromiseAllReturnVoid,
  SafePromiseRace,
  SafeSet,
  SetPrototypeUnion,
  StringPrototypeStartsWith,
  StringPrototypeTrim,
  Symbol,
  SymbolDispose,
} = primordials;
const { getCallerLocation } = internalBinding('util');
const { exitCodes: { kGenericUserError } } = internalBinding('errors');
const { addAbortAlgorithmDisposable } = require('internal/events/abort_listener');
const { queueMicrotask } = require('internal/process/task_queues');
const { AsyncResource } = require('async_hooks');
const AsyncContextFrame = require('internal/async_context_frame');
const {
  emitAfter,
  emitBefore,
  hasAsyncIdStack,
} = require('internal/async_hooks');
const {
  AbortController,
  getControllerSignal,
  signalAbort,
} = require('internal/abort_controller');
const {
  AbortError,
  codes: {
    ERR_INVALID_ARG_TYPE,
    ERR_INVALID_ARG_VALUE,
    ERR_TEST_FAILURE,
  },
} = require('internal/errors');
const { MockTracker } = require('internal/test_runner/mock/mock');
const {
  evaluateTagFilters,
  kEmptyTagArray,
  validateAndCanonicalizeTagValues,
} = require('internal/test_runner/tag_filter');
const { TestsStream, kDiagnosticSummary } = require('internal/test_runner/tests_stream');
const {
  createDeferredCallback,
  createSeededGenerator,
  countCompletedTest,
  getRerunTestId,
  isTestFailureError,
  kGetSnapshotId,
  reporterScope,
  testChannel,
  testStorage,
} = require('internal/test_runner/utils');
const {
  addAbortAlgorithm,
  emitExperimentalWarning,
  getAbortReason,
  isAborted,
  kEmptyObject,
  once: runOnce,
  removeAbortAlgorithm,
  setOwnProperty,
} = require('internal/util');
const assert = require('assert');
const { isPromise, isRegExp } = require('internal/util/types');
const {
  validateAbortSignal,
  validateFunction,
  validateInteger,
  validateNumber,
  validateObject,
  validateOneOf,
  validateString,
  validateUint32,
} = require('internal/validators');
const {
  clearTimeout,
  setTimeout,
} = require('timers');
const { TIMEOUT_MAX } = require('internal/timers');
const { fileURLToPath } = require('internal/url');
const { availableParallelism } = require('os');
const { innerOk } = require('internal/assert/utils');
const { bigint: hrtime } = process.hrtime;
const kCallbackAndPromisePresent = 'callbackAndPromisePresent';
const kCancelledByParent = 'cancelledByParent';
const kAborted = 'testAborted';
const kParentAlreadyFinished = 'parentAlreadyFinished';
const kSubtestsFailed = 'subtestsFailed';
const kTestCodeFailure = 'testCodeFailure';
const kTestTimeoutFailure = 'testTimeoutFailure';
const kExpectedFailure = 'expectedFailure';
const kHookFailure = 'hookFailed';
const kDefaultTimeout = null;
const kDefaultFlakyRetries = 20;
const noop = FunctionPrototype;
const kShouldAbort = Symbol('kShouldAbort');
const kHookNames = ObjectSeal(['before', 'after', 'beforeEach', 'afterEach']);
const kUnwrapErrors = new SafeSet()
  .add(kTestCodeFailure).add(kHookFailure)
  .add('uncaughtException').add('unhandledRejection');
let assertObj;
let findSourceMap;
let noopTestStream;

const kRunOnceOptions = { __proto__: null, preserveReturnValue: true };
// Internal test option used by failure-rerun replay. It holds a record that was
// already looked up (or null), so the constructor does not consume another
// occurrence.
const kPreviousAttempt = Symbol('kPreviousAttempt');
// How a test reads the rerun state. The first run of a repeated test counts ids
// like a test that runs once, but always executes; later runs skip the state.
// A test inherits the highest mode of its parents. Mirrors saveMode in
// reporter/rerun.js.
const kRerunReplay = 0;
const kRerunCountOnly = 1;
const kRerunIgnore = 2;
// Logical declaration identity shared by every execution of a declaration,
// including declarations recreated under repeated parents.
const kLogicalKey = Symbol('kLogicalKey');

function resolveTestLocation(loc, config) {
  if (loc === undefined) {
    return undefined;
  }

  const result = {
    __proto__: null,
    line: loc[0],
    column: loc[1],
    file: loc[2],
  };

  if (config.sourceMaps === true) {
    const map = lazyFindSourceMap(result.file);
    const entry = map?.findEntry(result.line - 1, result.column - 1);

    if (entry?.originalSource !== undefined) {
      result.line = entry.originalLine + 1;
      result.column = entry.originalColumn + 1;
      result.file = entry.originalSource;
    }
  }

  if (StringPrototypeStartsWith(result.file, 'file://')) {
    result.file = fileURLToPath(result.file);
  }

  return result;
}

function consumePreviousAttempt(root, loc) {
  const { previousRuns } = root.harness;
  const baseIdentifier = getRerunTestId(root.config.cwd, loc, root.harness.rerunEntryFile);
  let testIdentifier = baseIdentifier;
  const disambiguator = root.testDisambiguator.get(baseIdentifier);
  if (disambiguator !== undefined) {
    testIdentifier += `:(${disambiguator})`;
    root.testDisambiguator.set(baseIdentifier, disambiguator + 1);
  } else {
    root.testDisambiguator.set(baseIdentifier, 1);
  }
  return previousRuns[previousRuns.length - 1]?.[testIdentifier];
}

function getRepetitionLabel(test) {
  const { repetition } = test;
  return repetition === undefined ? '' : ` [${repetition.index + 1}/${repetition.count}]`;
}

function lazyFindSourceMap(file) {
  if (findSourceMap === undefined) {
    ({ findSourceMap } = require('internal/source_map/source_map_cache'));
  }

  return findSourceMap(file);
}

function lazyAssertObject(harness) {
  if (assertObj === undefined) {
    const { getAssertionMap } = require('internal/test_runner/assert');
    const { SnapshotManager } = require('internal/test_runner/snapshot');

    assertObj = getAssertionMap();
    harness.snapshotManager = new SnapshotManager(harness.config.updateSnapshots);

    if (!assertObj.has('snapshot')) {
      assertObj.set('snapshot', harness.snapshotManager.createAssert());
    }

    if (!assertObj.has('fileSnapshot')) {
      assertObj.set('fileSnapshot', harness.snapshotManager.createFileAssert());
    }
  }
  return assertObj;
}

function stopTest(timeout, signal) {
  const deferred = PromiseWithResolvers();
  const abortListener = addAbortAlgorithmDisposable(signal, deferred.resolve);
  let timer;
  let disposeFunction;

  if (timeout === kDefaultTimeout) {
    disposeFunction = abortListener[SymbolDispose];
  } else {
    timer = setTimeout(deferred.resolve, timeout);
    timer.unref();
    setOwnProperty(deferred, 'promise', PromisePrototypeThen(deferred.promise, () => {
      throw new ERR_TEST_FAILURE(
        `test timed out after ${timeout}ms`,
        kTestTimeoutFailure,
      );
    }));

    disposeFunction = () => {
      abortListener[SymbolDispose]();
      clearTimeout(timer);
    };
  }

  setOwnProperty(deferred.promise, SymbolDispose, disposeFunction);
  return deferred.promise;
}

function testMatchesPattern(test, patterns) {
  // Do not match against the internal <root> test.
  if (!test.parent) return false;

  const matchesByNameOrParent = ArrayPrototypeSome(patterns, (re) =>
    RegExpPrototypeExec(re, test.name) !== null,
  ) || testMatchesPattern(test.parent, patterns);
  if (matchesByNameOrParent) return true;

  const testNameWithAncestors = StringPrototypeTrim(test.getTestNameWithAncestors());

  return ArrayPrototypeSome(patterns, (re) =>
    RegExpPrototypeExec(re, testNameWithAncestors) !== null,
  );
}

class TestPlan {
  #waitIndefinitely = false;
  #planPromise = null;
  #timeoutId = null;

  constructor(count, options = kEmptyObject) {
    validateUint32(count, 'count');
    validateObject(options, 'options');
    this.expected = count;
    this.actual = 0;

    const { wait } = options;
    if (typeof wait === 'boolean') {
      this.wait = wait;
      this.#waitIndefinitely = wait;
    } else if (typeof wait === 'number') {
      validateNumber(wait, 'options.wait', 0, TIMEOUT_MAX);
      this.wait = wait;
    } else if (wait !== undefined) {
      throw new ERR_INVALID_ARG_TYPE('options.wait', ['boolean', 'number'], wait);
    }
  }

  #planMet() {
    return this.actual === this.expected;
  }

  #createTimeout(reject) {
    return setTimeout(() => {
      const err = new ERR_TEST_FAILURE(
        `plan timed out after ${this.wait}ms with ${this.actual} assertions when expecting ${this.expected}`,
        kTestTimeoutFailure,
      );
      reject(err);
    }, this.wait);
  }

  check() {
    if (this.#planMet()) {
      if (this.#timeoutId) {
        clearTimeout(this.#timeoutId);
        this.#timeoutId = null;
      }
      if (this.#planPromise) {
        const { resolve } = this.#planPromise;
        resolve();
        this.#planPromise = null;
      }
      return;
    }

    if (!this.#shouldWait()) {
      throw new ERR_TEST_FAILURE(
        `plan expected ${this.expected} assertions but received ${this.actual}`,
        kTestCodeFailure,
      );
    }

    if (!this.#planPromise) {
      const { promise, resolve, reject } = PromiseWithResolvers();
      this.#planPromise = { __proto__: null, promise, resolve, reject };

      if (!this.#waitIndefinitely) {
        this.#timeoutId = this.#createTimeout(reject);
      }
    }

    return this.#planPromise.promise;
  }

  count() {
    this.actual++;
    if (this.#planPromise) {
      this.check();
    }
  }

  #shouldWait() {
    return this.wait !== undefined && this.wait !== false;
  }
}


class TestContext {
  #assert;
  #test;

  constructor(test) {
    this.#test = test;
  }

  get signal() {
    return this.#test.signal;
  }

  get name() {
    return this.#test.name;
  }

  get filePath() {
    return this.#test.entryFile;
  }

  get fullName() {
    return getFullName(this.#test);
  }

  get error() {
    return this.#test.error;
  }

  get passed() {
    return this.#test.passed;
  }

  get attempt() {
    return this.#test.attempt ?? 0;
  }

  get tags() {
    return this.#test.tags;
  }

  get workerId() {
    const envWorkerId = process.env.NODE_TEST_WORKER_ID;
    return Number(envWorkerId) || undefined;
  }

  diagnostic(message) {
    this.#test.diagnostic(message);
  }

  log(message, data) {
    this.#test.log(message, data);
  }

  plan(count, options = kEmptyObject) {
    if (this.#test.plan !== null) {
      throw new ERR_TEST_FAILURE(
        'cannot set plan more than once',
        kTestCodeFailure,
      );
    }

    this.#test.plan = new TestPlan(count, options);
  }

  get assert() {
    if (this.#assert === undefined) {
      const test = this.#test;
      const map = lazyAssertObject(this.#test.root.harness);
      const assert = { __proto__: null };
      // Each assertion counts against an active `t.plan()`. A flaky test re-arms
      // `test.plan` on every retry, so it must be read live (deferred to call
      // time). A non-flaky test counts against the plan captured here once, at
      // first `.assert` access: this preserves the historical behavior that a
      // `t.plan()` called *after* the first assertion is not retroactively
      // counted (see test-runner/flaky/assert-before-plan). The flaky-vs-captured
      // choice is resolved once, not re-evaluated per assertion.
      const capturedPlan = test.plan;
      const countPlan = test.isFlaky ?
        () => test.plan?.count() :
        () => capturedPlan?.count();

      this.#assert = assert;
      map.forEach((method, name) => {
        assert[name] = (...args) => {
          countPlan();
          return ReflectApply(method, this, args);
        };
      });

      if (!map.has('ok')) {
        // This is a hack. It allows the innerOk function to collect the
        // stacktrace from the correct starting point.
        function ok(...args) {
          countPlan();
          innerOk(ok, ...args);
        }

        assert.ok = ok;
      }
    }
    return this.#assert;
  }

  get mock() {
    this.#test.mock ??= new MockTracker();
    return this.#test.mock;
  }

  runOnly(value) {
    if (value && this.#test.config.forbidOnly) {
      failForbiddenOnly(this.#test.root, 'runOnly() is not allowed when forbidOnly is enabled');
    }
    this.#test.runOnlySubtests = !!value;
  }

  skip(message) {
    this.#test.skip(message);
  }

  todo(message) {
    this.#test.todo(message);
  }

  test(name, options, fn) {
    const overrides = {
      __proto__: null,
      loc: getCallerLocation(),
    };

    // Each execution counts toward the parent plan as an ordinary subtest. The
    // first is counted before the subtests are created, like a test that runs
    // once, and the others in the same order as separately declared siblings.
    const { plan } = this.#test;
    if (plan !== null) {
      plan.count();
    }

    const subtests = this.#test.createSubtests(
      // eslint-disable-next-line no-use-before-define
      Test, name, options, fn, overrides,
    );

    if (subtests.length === 1) {
      return subtests[0].start();
    }
    return SafePromiseAllReturnVoid(subtests, (subtest, i) => {
      if (i > 0 && plan !== null) {
        plan.count();
      }
      return subtest.start();
    });
  }

  [kGetSnapshotId](snapshotFile) {
    return this.#test.nextSnapshotId(snapshotFile);
  }

  before(fn, options) {
    this.#test.createHook('before', fn, {
      __proto__: null,
      ...options,
      parent: this.#test,
      hookType: 'before',
      loc: getCallerLocation(),
    });
  }

  after(fn, options) {
    this.#test.createHook('after', fn, {
      __proto__: null,
      ...options,
      parent: this.#test,
      hookType: 'after',
      loc: getCallerLocation(),
    });
  }

  beforeEach(fn, options) {
    this.#test.createHook('beforeEach', fn, {
      __proto__: null,
      ...options,
      parent: this.#test,
      hookType: 'beforeEach',
      loc: getCallerLocation(),
    });
  }

  afterEach(fn, options) {
    this.#test.createHook('afterEach', fn, {
      __proto__: null,
      ...options,
      parent: this.#test,
      hookType: 'afterEach',
      loc: getCallerLocation(),
    });
  }

  waitFor(condition, options = kEmptyObject) {
    validateFunction(condition, 'condition');
    validateObject(options, 'options');

    const {
      interval = 50,
      timeout = 1000,
    } = options;

    validateNumber(interval, 'options.interval', 0, TIMEOUT_MAX);
    validateNumber(timeout, 'options.timeout', 0, TIMEOUT_MAX);

    const { promise, resolve, reject } = PromiseWithResolvers();
    const noError = Symbol();
    let cause = noError;
    let pollerId;
    let timeoutId;
    const done = (err, result) => {
      clearTimeout(pollerId);
      clearTimeout(timeoutId);

      if (err === noError) {
        resolve(result);
      } else {
        reject(err);
      }
    };

    timeoutId = setTimeout(() => {
      // eslint-disable-next-line no-restricted-syntax
      const err = new Error('waitFor() timed out');

      if (cause !== noError) {
        err.cause = cause;
      }

      done(err);
    }, timeout);

    const poller = async () => {
      try {
        const result = await condition();

        done(noError, result);
      } catch (err) {
        cause = err;
        pollerId = setTimeout(poller, interval);
      }
    };

    poller();
    return promise;
  }
}

class SuiteContext {
  #suite;

  constructor(suite) {
    this.#suite = suite;
  }

  get signal() {
    return this.#suite.signal;
  }

  get name() {
    return this.#suite.name;
  }

  get filePath() {
    return this.#suite.entryFile;
  }

  get fullName() {
    return getFullName(this.#suite);
  }

  get passed() {
    return this.#suite.passed;
  }

  get attempt() {
    return this.#suite.attempt ?? 0;
  }

  get tags() {
    return this.#suite.tags;
  }

  get workerId() {
    const envWorkerId = process.env.NODE_TEST_WORKER_ID;
    return Number(envWorkerId) || undefined;
  }

  diagnostic(message) {
    this.#suite.diagnostic(message);
  }

  log(message, data) {
    this.#suite.log(message, data);
  }

  test(name, options, fn) {
    const overrides = {
      __proto__: null,
      loc: getCallerLocation(),
    };

    // The suite runs its subtests once the suite function has returned, so
    // there is nothing to wait for here.
    // eslint-disable-next-line no-use-before-define
    this.#suite.createSubtests(Test, name, options, fn, overrides);
    return PromiseResolve();
  }

  before(fn, options) {
    this.#suite.createHook('before', fn, {
      __proto__: null,
      ...options,
      parent: this.#suite,
      hookType: 'before',
      loc: getCallerLocation(),
    });
  }

  after(fn, options) {
    this.#suite.createHook('after', fn, {
      __proto__: null,
      ...options,
      parent: this.#suite,
      hookType: 'after',
      loc: getCallerLocation(),
    });
  }

  beforeEach(fn, options) {
    this.#suite.createHook('beforeEach', fn, {
      __proto__: null,
      ...options,
      parent: this.#suite,
      hookType: 'beforeEach',
      loc: getCallerLocation(),
    });
  }

  afterEach(fn, options) {
    this.#suite.createHook('afterEach', fn, {
      __proto__: null,
      ...options,
      parent: this.#suite,
      hookType: 'afterEach',
      loc: getCallerLocation(),
    });
  }
}

function parseExpectFailure(expectFailure) {
  if (expectFailure === undefined || expectFailure === false) {
    return false;
  }

  if (typeof expectFailure === 'string') {
    return { __proto__: null, label: expectFailure, match: undefined };
  }

  if (typeof expectFailure === 'function' || isRegExp(expectFailure)) {
    return { __proto__: null, label: undefined, match: expectFailure };
  }

  if (typeof expectFailure !== 'object') {
    return { __proto__: null, label: undefined, match: undefined };
  }

  const keys = ObjectKeys(expectFailure);
  if (keys.length === 0) {
    throw new ERR_INVALID_ARG_VALUE('options.expectFailure', expectFailure, 'must not be an empty object');
  }

  if (ArrayPrototypeEvery(keys, (k) => k === 'match' || k === 'label')) {
    return {
      __proto__: null,
      label: expectFailure.label,
      match: expectFailure.match,
    };
  }

  return { __proto__: null, label: undefined, match: expectFailure };
}

function failForbiddenOnly(root, message) {
  // Filtering, TODO, and expected failures must not hide forbidden exclusivity.
  root.harness.success = false;
  root.diagnostic(message);
  process.exitCode = kGenericUserError;
  throw new ERR_TEST_FAILURE(message, kTestCodeFailure);
}

class Test extends AsyncResource {
  reportedType = 'test';
  abortController;
  outerSignal;
  #reportedSubtest;
  #tagsArray = null;
  #asyncContextFrame;

  constructor(options) {
    super('Test');
    // The context captured by AsyncResource, with this test as the owner.
    this.#asyncContextFrame = new AsyncContextFrame(testStorage, this);

    let { fn, name, parent } = options;
    const {
      concurrency,
      entryFile,
      expectFailure,
      flaky,
      loc,
      only,
      plan,
      signal,
      skip,
      timeout,
      todo,
    } = options;
    const rawTags = options.tags;

    if (typeof fn !== 'function') {
      fn = noop;
    }

    if (typeof name !== 'string' || name === '') {
      name = fn.name || '<anonymous>';
    }

    if (!(parent instanceof Test)) {
      parent = null;
    }

    this.name = name;
    this.parent = parent;
    this.testNumber = 0;
    this.outputSubtestCount = 0;
    this.diagnostics = [];
    this.filtered = false;
    this.filteredByName = false;
    this.filteredByTag = false;
    this.hasOnlyTests = false;

    // Hooks pass no tags option, so rawTags is undefined for them.
    const ownTags = rawTags !== undefined ?
      validateAndCanonicalizeTagValues(rawTags, 'options.tags') :
      kEmptyTagArray;

    const ownTagSet = new SafeSet(ownTags);
    this.tagSet = parent !== null && parent.tagSet.size > 0 ?
      SetPrototypeUnion(parent.tagSet, ownTagSet) :
      ownTagSet;

    if (parent === null) {
      this.root = this;
      this.harness = options.harness;
      this.config = this.harness.config;
      this.concurrency = 1;
      this.nesting = 0;
      this.only = this.config.only;
      this.reporter = new TestsStream();
      this.runOnlySubtests = this.only;
      this.childNumber = 0;
      this.timeout = kDefaultTimeout;
      this.entryFile = entryFile;
      this.testDisambiguator = new SafeMap();
      this.nextTestId = 1;
      this.testId = 0;
      this.repeatDefault = this.config.repeat ?? 1;
      this.logicalKey = undefined;
      this.snapshotKeys = null;
      this.reportedRepeatInUpdateMode = false;
    } else {
      const nesting = parent.parent === null ? parent.nesting :
        parent.nesting + 1;
      const { config, isFilteringByName, isFilteringByOnly, isFilteringByTags } = parent.root.harness;

      if (only && config.forbidOnly) {
        failForbiddenOnly(parent.root, 'The only option is not allowed when forbidOnly is enabled');
      }

      this.root = parent.root;
      this.harness = null;
      this.config = config;
      this.concurrency = parent.concurrency;
      this.nesting = nesting;
      this.only = only;
      this.reporter = parent.reporter;
      this.runOnlySubtests = false;
      this.childNumber = parent.subtests.length + 1;
      this.timeout = parent.timeout;
      this.entryFile = parent.entryFile;
      this.testId = this.root.nextTestId++;
      this.repeatDefault = 1;
      this.logicalKey = options[kLogicalKey];

      if (isFilteringByName) {
        this.filteredByName = this.willBeFilteredByName();
        if (!this.filteredByName) {
          for (let t = this.parent; t !== null && t.filteredByName; t = t.parent) {
            t.filteredByName = false;
          }
        }
      }

      if (isFilteringByTags) {
        this.filteredByTag = this.willBeFilteredByTags();
        if (!this.filteredByTag) {
          for (let t = this.parent; t !== null && t.filteredByTag; t = t.parent) {
            t.filteredByTag = false;
          }
        }
      }

      if (isFilteringByOnly) {
        if (this.only) {
          // If filtering impacts the tests within a suite, then the suite only
          // runs those tests. If filtering does not impact the tests within a
          // suite, then all tests are run.
          this.parent.runOnlySubtests = true;

          if (this.parent === this.root || this.parent.startTime === null) {
            for (let t = this.parent; t !== null && !t.hasOnlyTests; t = t.parent) {
              t.hasOnlyTests = true;
            }
          }
        } else if (this.only === false) {
          fn = noop;
        }
      } else if (only || this.parent.runOnlySubtests) {
        const warning =
          "'only' and 'runOnly' require the --test-only command-line option.";
        this.diagnostic(warning);
      }
    }

    switch (typeof concurrency) {
      case 'number':
        validateUint32(concurrency, 'options.concurrency', true);
        this.concurrency = concurrency;
        break;

      case 'boolean':
        if (concurrency) {
          this.concurrency = parent === null ?
            MathMax(availableParallelism() - 1, 1) : Infinity;
        } else {
          this.concurrency = 1;
        }
        break;

      default:
        if (concurrency != null)
          throw new ERR_INVALID_ARG_TYPE('options.concurrency', ['boolean', 'number'], concurrency);
    }

    if (timeout != null && timeout !== Infinity) {
      validateNumber(timeout, 'options.timeout', 0, TIMEOUT_MAX);
      this.timeout = timeout;
    } else if (timeout == null) {
      const cliTimeout = this.config.timeout;
      if (cliTimeout != null && cliTimeout !== Infinity) {
        validateNumber(cliTimeout, 'this.config.timeout', 0, TIMEOUT_MAX);
        this.timeout = cliTimeout;
      }
    }

    if (skip) {
      fn = noop;
    }

    this.abortController = new AbortController();
    this.outerSignal = signal;
    this.signal = getControllerSignal(this.abortController);

    validateAbortSignal(signal, 'options.signal');
    addAbortAlgorithm(this.outerSignal, this.#abortHandler);

    this.fn = fn;
    this.mock = null;
    this.plan = null;
    this.expectedAssertions = plan;
    this.cancelled = false;
    if (flaky == null) {
      // Inherit flaky only from a suite parent: a suite propagates to its
      // test-cases, but a test must not propagate it to its own subtests.
      this.flakyRetries = this.parent?.reportedType === 'suite' ?
        (this.parent.flakyRetries ?? 0) :
        0;
    } else if (typeof flaky === 'boolean') {
      this.flakyRetries = flaky ? kDefaultFlakyRetries : 0;
    } else if (typeof flaky === 'number') {
      validateInteger(flaky, 'options.flaky', 1);
      this.flakyRetries = flaky;
    } else {
      throw new ERR_INVALID_ARG_TYPE(
        'options.flaky', ['boolean', 'number'], flaky);
    }
    this.isFlaky = this.flakyRetries > 0;
    this.retryCount = 0;

    this.expectFailure = parseExpectFailure(expectFailure) || this.parent?.expectFailure;
    this.skipped = skip !== undefined && skip !== false;
    this.isTodo = (todo !== undefined && todo !== false) || this.parent?.isTodo;
    this.startTime = null;
    this.endTime = null;
    this.passed = false;
    this.error = null;
    this.attempt = undefined;
    this.passedAttempt = undefined;
    this.message = typeof skip === 'string' ? skip :
      typeof todo === 'string' ? todo : null;
    this.activeSubtests = 0;
    this.subtestQueueRandom = this.config.randomize ?
      createSeededGenerator(this.config.randomSeed) :
      null;
    this.pendingSubtests = [];
    // Index of the next subtest to dequeue from pendingSubtests. Removing from
    // the front with shift() is O(n) on large arrays, which made long flat
    // lists of tests quadratic.
    this.pendingSubtestsHead = 0;
    this.pendingSubtestsScheduled = false;
    this.readySubtests = new SafeMap();
    this.unfinishedSubtests = new SafeSet();
    this.subtestsPromise = null;
    this.subtests = [];
    this.nextReportOrder = 1;
    this.reportOrder = 0;
    this.waitingOn = 0;
    this.finished = false;
    this.hooks = {
      __proto__: null,
      before: [],
      after: [],
      beforeEach: [],
      afterEach: [],
      ownAfterEachCount: 0,
    };

    this.loc = resolveTestLocation(loc, this.config);
    this.repetition = undefined;
    this.rerunMode = parent?.rerunMode ?? kRerunReplay;
    this.snapshotPosition = 0;
    this.logicalChildCounts = null;

    const { previousRuns } = this.root.harness;
    if (this.loc != null && previousRuns != null) {
      this.attempt = previousRuns.length;
      let previousAttempt = options[kPreviousAttempt];
      if (previousAttempt === undefined && this.rerunMode !== kRerunIgnore) {
        previousAttempt = consumePreviousAttempt(this.root, this.loc);
        if (this.rerunMode === kRerunCountOnly) {
          previousAttempt = null;
        }
      }
      if (previousAttempt != null) {
        this.passedAttempt = previousAttempt.passed_on_attempt;
        if (previousAttempt.duration_ms !== undefined) {
          this.replayedDurationNs = BigInt(MathRound(previousAttempt.duration_ms * 1_000_000));
        }
        this.fn = () => {
          // Restore the original duration on the synthetic replay. Suites are
          // skipped here because Suite.run() unconditionally reassigns
          // startTime later; only non-suite tests benefit from setting it.
          if (this.reportedType !== 'suite') {
            this.startTime = hrtime();
            this.endTime = this.startTime + (this.replayedDurationNs ?? 0n);
          }
          for (let i = 0; i < (previousAttempt.children?.length ?? 0); i++) {
            const child = previousAttempt.children[i];
            const t = this.createSubtest(Test, child.name, { __proto__: null }, noop, {
              __proto__: null,
              loc: [child.line, child.column, child.file],
            }, noop);
            t.startTime = hrtime();
            t.endTime = t.startTime + (t.replayedDurationNs ?? 0n);
            // For suites, Suite.run() starts the subtests via SafePromiseAll.
            // Starting them here as well would run them twice, re-invoking the
            // synthetic children-creator against a now-incremented disambiguator
            // and producing spurious failures.
            if (this.reportedType !== 'suite') {
              t.start();
            }
          }
        };
      }
    }
  }

  /**
   * Registers a public test declaration. A test with a resolved repeat count
   * of N creates N sibling executions under this parent. Suites are created
   * once; their repeat option only sets the default for their descendants.
   * @returns {Test[]}
   */
  createSubtests(Factory, name, options, fn, overrides) {
    if (typeof name === 'function') {
      fn = name;
      name = undefined;
    } else if (name !== null && typeof name === 'object') {
      fn = options;
      options = name;
      name = undefined;
    } else if (typeof options === 'function') {
      fn = options;
    }

    // Read user options once, so getters are not reevaluated per execution.
    options = (options === null || typeof options !== 'object') ?
      kEmptyObject : { __proto__: null, ...options };

    const { repeat } = options;
    let count = this.repeatDefault;
    if (repeat !== undefined) {
      validateUint32(repeat, 'options.repeat', true);
      emitExperimentalWarning('Test repetition');
      count = repeat;
    }
    if (Factory !== Test) {
      count = 1;
    } else if (count > 1 && this.config.updateSnapshots) {
      count = 1;
      if (!this.root.reportedRepeatInUpdateMode) {
        this.root.reportedRepeatInUpdateMode = true;
        this.root.diagnostic('Test repetition is disabled while updating snapshots. ' +
                             'Tests with a repeat count greater than 1 run once.');
      }
    }

    const loc = overrides?.loc;
    // Every execution of a declaration shares its snapshot identity, so it is
    // tracked only within a repetition; other tests use their full name. The
    // name is part of the key, so declarations from one location do not
    // exchange snapshots when their order changes between executions.
    let logicalKey;
    if (count > 1 || this.logicalKey !== undefined) {
      const base = `${loc === undefined ? '' : `${loc[2]}:${loc[0]}:${loc[1]}`} ${name ?? fn?.name}`;
      this.logicalChildCounts ??= new SafeMap();
      const occurrence = this.logicalChildCounts.getOrInsert(base, 0) + 1;
      this.logicalChildCounts.set(base, occurrence);
      logicalKey = `${this.logicalKey ?? `#${this.testId}`}\n${base}#${occurrence}`;
    }

    overrides = { __proto__: null, ...overrides, [kLogicalKey]: logicalKey };

    // A repeated test is looked up once, before its executions are created.
    if (this.root.harness.previousRuns != null && loc !== undefined && this.rerunMode !== kRerunIgnore) {
      let previousAttempt = consumePreviousAttempt(this.root, resolveTestLocation(loc, this.config)) ?? null;
      if (this.rerunMode === kRerunCountOnly) {
        previousAttempt = null;
      }
      overrides[kPreviousAttempt] = previousAttempt;
      if (previousAttempt !== null) {
        // A test that passed is replayed as one result, whatever its count.
        count = 1;
      }
    }

    const tests = [];
    for (let i = 0; i < count; i++) {
      const test = this.createSubtest(Factory, name, options, fn, overrides);
      if (count > 1) {
        test.repetition = {
          __proto__: null,
          groupId: tests[0]?.testId ?? test.testId,
          index: i,
          count,
        };
        // Every execution runs its descendants. Only the first one counts their
        // occurrences, so identifiers do not depend on the repeat count.
        test.rerunMode = MathMax(this.rerunMode, i === 0 ? kRerunCountOnly : kRerunIgnore);
      }
      tests[i] = test;
    }
    return tests;
  }

  nextSnapshotId(snapshotFile) {
    if (this.logicalKey === undefined) {
      return snapshotFile.nextId(getFullName(this));
    }
    const position = this.snapshotPosition++;
    this.root.snapshotKeys ??= new SafeMap();
    const keys = this.root.snapshotKeys.getOrInsert(this.logicalKey, []);
    return keys[position] ??= snapshotFile.nextId(getFullName(this));
  }

  get tags() {
    if (this.#tagsArray !== null) {
      return this.#tagsArray;
    }
    this.#tagsArray = this.tagSet.size === 0 ?
      kEmptyTagArray :
      ObjectFreeze(ArrayFrom(this.tagSet));
    return this.#tagsArray;
  }

  // Same as AsyncResource#runInAsyncScope(), but the restored context also
  // makes this test the owner of everything that runs or is scheduled inside
  // fn. This is how the harness maps uncaught errors and nested test() or
  // hook calls back to the right test. It is inlined rather than wrapping
  // super.runInAsyncScope() to avoid adding frames to user stack traces.
  runInAsyncScope(fn, thisArg, ...args) {
    const asyncId = this.asyncId();
    emitBefore(asyncId, this.triggerAsyncId(), this);

    const prior = AsyncContextFrame.exchange(this.#asyncContextFrame);
    try {
      return ReflectApply(fn, thisArg, args);
    } finally {
      AsyncContextFrame.set(prior);
      if (hasAsyncIdStack()) {
        emitAfter(asyncId);
      }
    }
  }

  applyFilters() {
    if (this.error) {
      // Never filter out errors.
      return;
    }

    if (this.filteredByName) {
      this.filtered = true;
      return;
    }

    if (this.root.harness.isFilteringByOnly && !this.only && !this.hasOnlyTests) {
      if (this.parent.runOnlySubtests ||
          this.parent.hasOnlyTests ||
          this.only === false) {
        this.filtered = true;
        return;
      }
    }

    if (this.filteredByTag) {
      this.filtered = true;
    }
  }

  willBeFilteredByName() {
    const { testNamePatterns, testSkipPatterns } = this.config;

    if (testNamePatterns && !testMatchesPattern(this, testNamePatterns)) {
      return true;
    }
    if (testSkipPatterns && testMatchesPattern(this, testSkipPatterns)) {
      return true;
    }
    return false;
  }

  willBeFilteredByTags() {
    return !evaluateTagFilters(this.config.testTagFilters, this.tagSet);
  }

  /**
   * Returns a name of the test prefixed by name of all its ancestors in ascending order, separated by a space
   * Ex."grandparent parent test"
   *
   * It's needed to match a single test with non-unique name by pattern
   * @returns {string}
   */
  getTestNameWithAncestors() {
    if (!this.parent) return '';

    return `${this.parent.getTestNameWithAncestors()} ${this.name}`;
  }

  /**
   * @returns {boolean}
   */
  hasConcurrency() {
    return this.concurrency > this.activeSubtests;
  }

  /**
   * @param {any} deferred
   * @returns {void}
   */
  addPendingSubtest(deferred) {
    ArrayPrototypePush(this.pendingSubtests, deferred);
  }

  schedulePendingSubtests() {
    if (this.pendingSubtestsScheduled) {
      return;
    }

    this.pendingSubtestsScheduled = true;
    queueMicrotask(() => {
      this.pendingSubtestsScheduled = false;
      this.processPendingSubtests();
    });
  }

  /**
   * Ensure each subtest has a contiguous, per-parent reporting order.
   * This is assigned at dequeue time for randomized runs, but tests that are
   * cancelled before dequeue still need an order to be reported.
   * @param {Test} subtest
   * @returns {void}
   */
  assignReportOrder(subtest) {
    if (subtest.reportOrder === 0) {
      subtest.reportOrder = this.nextReportOrder++;
    }
  }

  dequeuePendingSubtest() {
    const head = this.pendingSubtestsHead;
    const remaining = this.pendingSubtests.length - head;

    if (!this.subtestQueueRandom || remaining < 2) {
      const deferred = this.pendingSubtests[head];
      if (remaining <= 1) {
        this.pendingSubtests = [];
        this.pendingSubtestsHead = 0;
      } else {
        // Release the reference so the subtest can be garbage collected.
        this.pendingSubtests[head] = undefined;
        this.pendingSubtestsHead = head + 1;
      }
      return deferred;
    }

    // Pick a uniformly random pending sibling when randomization is enabled.
    const index = head + MathFloor(this.subtestQueueRandom() * remaining);
    return ArrayPrototypeSplice(this.pendingSubtests, index, 1)[0];
  }

  /**
   * @returns {Promise<void>}
   */
  async processPendingSubtests() {
    while (this.pendingSubtests.length > this.pendingSubtestsHead && this.hasConcurrency()) {
      const deferred = this.dequeuePendingSubtest();
      const test = deferred.test;
      this.assignReportOrder(test);
      test.reporter.dequeue(test.nesting, test.loc, test.name, this.reportedType, test.testId, this.testId, test.tags,
                            test.repetition);
      await test.run();
      deferred.resolve();
    }
  }

  /**
   * @param {any} subtest
   * @returns {void}
   */
  addReadySubtest(subtest) {
    this.assignReportOrder(subtest);
    this.readySubtests.set(subtest.reportOrder, subtest);

    if (this.unfinishedSubtests.delete(subtest) &&
        this.unfinishedSubtests.size === 0) {
      this.subtestsPromise.resolve();
    }
  }

  /**
   * @param {boolean} canSend
   * @returns {void}
   */
  processReadySubtestRange(canSend) {
    const start = this.waitingOn;
    const end = start + this.readySubtests.size;

    for (let i = start; i < end; i++) {
      const subtest = this.readySubtests.get(i);

      // Check if the specified subtest is in the map. If it is not, return
      // early to avoid trying to process any more tests since they would be
      // out of order.
      if (subtest === undefined) {
        return;
      }

      // Call isClearToSend() in the loop so that it is:
      // - Only called if there are results to report in the correct order.
      // - Guaranteed to only be called a maximum of once per call to
      //   processReadySubtestRange().
      canSend ||= this.isClearToSend();

      if (!canSend) {
        return;
      }

      // Report the subtest's results and remove it from the ready map.
      subtest.finalize();
      this.readySubtests.delete(i);
    }
  }

  createSubtest(Factory, name, options, fn, overrides) {
    if (typeof name === 'function') {
      fn = name;
    } else if (name !== null && typeof name === 'object') {
      fn = options;
      options = name;
    } else if (typeof options === 'function') {
      fn = options;
    }

    if (options === null || typeof options !== 'object') {
      options = kEmptyObject;
    }

    let parent = this;

    // If this test has already ended, attach this test to the root test so
    // that the error can be properly reported.
    const preventAddingSubtests = this.finished || this.buildPhaseFinished;
    if (preventAddingSubtests) {
      while (parent.parent !== null) {
        parent = parent.parent;
      }
    }

    const test = new Factory({ __proto__: null, fn, name, parent, ...options, ...overrides });

    if (parent.waitingOn === 0) {
      parent.waitingOn = test.childNumber;
      parent.subtestsPromise = PromiseWithResolvers();
    }

    if (preventAddingSubtests) {
      test.fail(
        new ERR_TEST_FAILURE(
          'test could not be started because its parent finished',
          kParentAlreadyFinished,
        ),
      );
    }

    ArrayPrototypePush(parent.subtests, test);
    return test;
  }

  #abortHandler = () => {
    const error = getAbortReason(this.outerSignal) || new AbortError('The test was aborted');
    error.failureType = kAborted;
    this.#cancel(error);
  };

  #cancel(error) {
    if (this.endTime !== null || this.error !== null) {
      return;
    }

    this.fail(error ||
      new ERR_TEST_FAILURE(
        'test did not finish before its parent and was cancelled',
        kCancelledByParent,
      ),
    );
    this.cancelled = true;
    signalAbort(this.abortController);
  }

  computeInheritedHooks() {
    if (this.parent.hooks.beforeEach.length > 0) {
      ArrayPrototypeUnshiftApply(
        this.hooks.beforeEach,
        ArrayPrototypeSlice(this.parent.hooks.beforeEach),
      );
    }

    if (this.parent.hooks.afterEach.length > 0) {
      ArrayPrototypePushApply(
        this.hooks.afterEach, ArrayPrototypeSlice(this.parent.hooks.afterEach),
      );
    }
  }

  createHook(name, fn, options) {
    validateOneOf(name, 'hook name', kHookNames);
    // eslint-disable-next-line no-use-before-define
    const hook = new TestHook(fn, options);
    if (name === 'before' || name === 'after') {
      hook.run = runOnce(hook.run, kRunOnceOptions);
    }
    if (name === 'before' && this.startTime !== null) {
      // Test has already started, run the hook immediately
      PromisePrototypeThen(hook.run(this.getRunArgs()), () => {
        if (hook.error != null) {
          this.fail(hook.error);
        }
      });
    }
    if (name === 'afterEach') {
      // afterEach hooks for the current test should run in the order that they
      // are created. However, the current test's afterEach hooks should run
      // prior to any ancestor afterEach hooks.
      ArrayPrototypeSplice(this.hooks[name], this.hooks.ownAfterEachCount, 0, hook);
      this.hooks.ownAfterEachCount++;
    } else {
      ArrayPrototypePush(this.hooks[name], hook);
    }
  }

  fail(err) {
    if (this.error !== null) {
      return;
    }

    if (this.expectFailure) {
      if (typeof this.expectFailure === 'object' &&
          this.expectFailure.match !== undefined) {
        const { match: validation } = this.expectFailure;
        try {
          const errorToCheck = (
            err?.code === 'ERR_TEST_FAILURE' &&
            err?.failureType === kTestCodeFailure &&
            err.cause
          ) ?
            err.cause :
            err;
          // eslint-disable-next-line no-restricted-syntax
          assert.throws(() => { throw errorToCheck; }, validation);
        } catch (e) {
          this.passed = false;
          this.error = new ERR_TEST_FAILURE(
            'The test failed, but the error did not match the expected validation',
            kTestCodeFailure,
          );
          this.error.cause = e;
          return;
        }
      }
      this.passed = true;
    } else {
      this.passed = false;
    }

    this.error = err;
  }

  pass() {
    if (this.error == null && this.expectFailure && !this.skipped) {
      this.passed = false;
      this.error = new ERR_TEST_FAILURE(
        'test was expected to fail but passed',
        kExpectedFailure,
      );
      return;
    }
    if (this.error !== null) {
      return;
    }

    if (this.skipped || this.isTodo) {
      this.passed = true;
      return;
    }

    if (this.expectFailure) {
      this.passed = false;
      this.error = new ERR_TEST_FAILURE(
        'Test passed but was expected to fail',
        kTestCodeFailure,
      );
      return;
    }

    this.passed = true;
  }

  skip(message) {
    this.skipped = true;
    this.message = message;
  }

  todo(message) {
    this.isTodo = true;
    this.message = message;
  }

  diagnostic(message) {
    ArrayPrototypePush(this.diagnostics, message);
  }

  log(message, data) {
    validateString(message, 'message');
    this.reporter.log(this.nesting, this.loc, message, data,
                      this.name, this.testId, this.parent?.testId, this.repetition);
  }

  start() {
    this.applyFilters();

    if (this.filtered) {
      noopTestStream ??= new TestsStream();
      this.reporter = noopTestStream;
      this.run = this.filteredRun;
    } else {
      this.testNumber = ++this.parent.outputSubtestCount;
    }

    // If there is enough available concurrency to run the test now, then do
    // it. Otherwise, return a Promise to the caller and mark the test as
    // pending for later execution.
    this.parent.unfinishedSubtests.add(this);
    this.reporter.enqueue(this.nesting, this.loc, this.name, this.reportedType,
                          this.testId, this.parent?.testId, this.tags, this.repetition);
    if (this.root.harness.buildPromise || !this.parent.hasConcurrency()) {
      const deferred = PromiseWithResolvers();

      setOwnProperty(deferred, 'test', this);
      this.parent.addPendingSubtest(deferred);
      return deferred.promise;
    }

    // When this parent dequeues subtests through subtestQueueRandom, defer the
    // first start to the next microtask so siblings created in the same
    // synchronous turn are all eligible for the first randomized pick, rather
    // than letting declaration order claim the initial concurrency slot(s).
    if (this.parent.subtestQueueRandom) {
      const deferred = PromiseWithResolvers();

      setOwnProperty(deferred, 'test', this);
      this.parent.addPendingSubtest(deferred);
      this.parent.schedulePendingSubtests();
      return deferred.promise;
    }

    this.parent.assignReportOrder(this);
    this.reporter.dequeue(this.nesting, this.loc, this.name, this.reportedType,
                          this.testId, this.parent?.testId, this.tags, this.repetition);
    return this.run();
  }

  [kShouldAbort]() {
    if (isAborted(this.signal) || isAborted(this.outerSignal)) {
      this.#abortHandler();
      return true;
    }
  }

  #ctx;
  getCtx() {
    this.#ctx ??= new TestContext(this);
    return this.#ctx;
  }

  getRunArgs() {
    const ctx = this.getCtx();
    return { __proto__: null, ctx, args: [ctx] };
  }

  async runHook(hook, args) {
    validateOneOf(hook, 'hook name', kHookNames);
    try {
      const hooks = this.hooks[hook];
      for (let i = 0; i < hooks.length; ++i) {
        const hook = hooks[i];
        await hook.run(args);
        if (hook.error) {
          throw hook.error;
        }
      }
    } catch (err) {
      const error = new ERR_TEST_FAILURE(`failed running ${hook} hook`, kHookFailure);
      error.cause = isTestFailureError(err) ? err.cause : err;
      throw error;
    }
  }

  async filteredRun() {
    this.pass();
    this.subtests = [];
    this.report = noop;
    queueMicrotask(() => this.postRun());
  }
  /**
   * Reset per-attempt state before retrying a flaky test. Anything that would
   * otherwise leak between attempts is cleared here so the retry starts from a
   * clean slate. `before`/`after` (suite-once) and the accumulated parent hooks
   * are intentionally left untouched. `baseDiagnosticsCount` is the diagnostics
   * length captured before the first attempt, so diagnostics emitted during
   * construction survive while a previous attempt's are discarded.
   * @param {TestContext} ctx
   * @param {number} baseDiagnosticsCount
   * @param {{ beforeEach: number, ownAfterEachCount: number }} baseHookCounts
   */
  #resetForRetry(ctx, baseDiagnosticsCount, baseHookCounts) {
    this.error = null;
    this.passed = false;
    this.cancelled = false;
    // Restore any mocks applied by the previous attempt so the retry starts
    // clean (the MockTracker is otherwise only reset in postRun).
    this.mock?.reset();
    ArrayPrototypeSplice(this.diagnostics, baseDiagnosticsCount);
    // Reset assertion bookkeeping; re-arm the plan if one was requested via the
    // `plan` option so that `t.plan(N)` does not accumulate across attempts.
    this.plan = null;
    if (this.expectedAssertions != null) {
      ctx.plan(this.expectedAssertions);
    }
    // Drop subtests created by the previous attempt so they are not double-
    // counted or double-reported. `outputSubtestCount` must be reset too:
    // otherwise it accumulates across attempts while `subtests` holds only the
    // final attempt's children, inflating the plan count and - when the final
    // attempt creates no subtest - leaving outputSubtestCount > 0 with an empty
    // `subtests`, which crashed report() (see the guard there).
    this.subtests = [];
    this.outputSubtestCount = 0;
    this.activeSubtests = 0;
    this.pendingSubtests = [];
    this.pendingSubtestsHead = 0;
    this.readySubtests = new SafeMap();
    this.unfinishedSubtests = new SafeSet();
    this.subtestsPromise = null;
    this.waitingOn = 0;
    // reportOrder keys readySubtests and is matched against waitingOn, so it
    // must restart together with `subtests`.
    this.nextReportOrder = 1;
    // Counts parked by the discarded attempt's subtests (see #countCompleted).
    this.pendingCountedSubtests = undefined;
    this.logicalChildCounts = null;
    this.snapshotPosition = 0;
    // The re-executing body re-registers its per-attempt hooks; before/after
    // are kept (runOnce, and an earlier attempt's teardown must survive).
    ArrayPrototypeSplice(this.hooks.beforeEach, baseHookCounts.beforeEach);
    ArrayPrototypeSplice(
      this.hooks.afterEach,
      baseHookCounts.ownAfterEachCount,
      (this.hooks.ownAfterEachCount - baseHookCounts.ownAfterEachCount),
    );
    this.hooks.ownAfterEachCount = baseHookCounts.ownAfterEachCount;
    // Abort the previous attempt's controller so any signal-bound work it
    // started (e.g. a timer awaiting t.signal) is torn down instead of leaking.
    // The retry decision for that attempt has already been made, so this cannot
    // be misread as an external abort. A fresh controller then backs the next
    // attempt, preventing the previous abort from being observed as an external
    // abort by the retry decision below.
    signalAbort(this.abortController);
    this.abortController = new AbortController();
    this.signal = getControllerSignal(this.abortController);
  }
  /**
   * The retry-eligibility terms shared by the catch-path `willRetry` gate and
   * the loop's `shouldRetry` decision. Kept in one place so a future stop
   * condition cannot be added to one site and forgotten at the other.
   * @param {number} attempt
   * @param {number} maxAttempts
   * @returns {boolean}
   */
  #retriesRemaining(attempt, maxAttempts) {
    return (
      attempt < maxAttempts &&
      !(isAborted(this.signal) || isAborted(this.outerSignal))
    );
  }

  async run() {
    if (this.parent !== null) {
      this.parent.activeSubtests++;
      this.computeInheritedHooks();
    }
    this.startTime ??= hrtime();

    // Channel context object shared across all lifecycle events for this test run.
    // Only tests emit events; hooks do not. This way, the test's span encompasses
    // its before/beforeEach hooks, the test body, and its afterEach/after hooks.
    const channelContext = this.hookType === undefined ? {
      __proto__: null,
      name: this.name,
      nesting: this.nesting,
      file: this.entryFile,
      type: this.reportedType,
    } : null;

    if (this[kShouldAbort]()) {
      this.postRun();
      return;
    }

    const hookArgs = this.getRunArgs();
    const { args, ctx } = hookArgs;

    if (this.plan === null && this.expectedAssertions) {
      ctx.plan(this.expectedAssertions);
    }

    const wasSkippedBeforeRun = this.skipped;

    const after = async () => {
      if (this.hooks.after.length > 0) {
        await this.runHook('after', hookArgs);
      }
    };
    // `afterEach` is recreated for each attempt so that it runs again on every
    // retry of a flaky test (including after a failed attempt). `before`/`after`
    // remain suite-once: their `hook.run` is wrapped with runOnce in createHook(),
    // so re-entering them across attempts is a no-op. One factory keeps the
    // initial creation and the per-attempt recreation in sync.
    const makeAfterEach = () => runOnce(async () => {
      if (this.parent?.hooks.afterEach.length > 0 && !wasSkippedBeforeRun) {
        await this.parent.runHook('afterEach', hookArgs);
      }
    }, kRunOnceOptions);
    let afterEach = makeAfterEach();
    let stopPromise;
    const basePublishEnd = () => testChannel.end.publish(channelContext);
    const basePublishError = (err) => testChannel.error.publish({
      __proto__: null,
      ...channelContext,
      error: err,
    });
    let publishEnd = basePublishEnd;
    let publishError = basePublishError;

    // A test marked `flaky: N` runs once and is then retried up to N more times
    // until it passes, for a maximum of N + 1 attempts ("inclusive"). When the
    // test is not flaky, `flakyRetries` is 0 so this is 1 and exactly one
    // attempt runs, keeping the behavior byte-identical to a non-flaky test.
    const maxAttempts = this.flakyRetries + 1;
    const baseDiagnosticsCount = this.diagnostics.length;
    // Baseline for #resetForRetry to truncate body-registered hooks back to.
    const baseHookCounts = this.isFlaky ?
      {
        __proto__: null,
        beforeEach: this.hooks.beforeEach.length,
        ownAfterEachCount: this.hooks.ownAfterEachCount,
      } :
      null;

    for (let attempt = 1; attempt <= maxAttempts; attempt++) {
      if (attempt > 1) {
        this.#resetForRetry(ctx, baseDiagnosticsCount, baseHookCounts);
        afterEach = makeAfterEach();
      }
      // Set by the catch path when it defers the final-attempt duties
      // (error publish, `after`) to a retry; see the loop bottom.
      let willRetry = false;
      let attemptError;

      try {
        if (this.parent?.hooks.before.length > 0) {
          // This hook usually runs immediately, we need to wait for it to finish
          await this.parent.runHook('before', this.parent.getRunArgs());
        }
        if (this.parent?.hooks.beforeEach.length > 0 && !this.skipped) {
          await this.parent.runHook('beforeEach', hookArgs);
        }
        // A fresh timeout timer is created for each attempt so that a slow
        // attempt does not consume the budget of subsequent retries.
        stopPromise = stopTest(this.timeout, this.signal);
        const runArgs = ArrayPrototypeSlice(args);

        // Wrap the test function with runStores if the channel has subscribers.
        // The wrapped function is what gets passed to runInAsyncScope, ensuring that
        // the test runs within both the runStores context (for AsyncLocalStorage/bindStore)
        // AND the AsyncResource scope. It's critical that runStores wraps the function,
        // not the runInAsyncScope call itself, to maintain AsyncLocalStorage bindings.
        const testFn = (channelContext !== null && testChannel.start.hasSubscribers) ?
          (...fnArgs) => testChannel.start.runStores(channelContext, () => {
            // Rebind from the base each attempt; binding on top of the
            // previous binding would pin the first attempt's async context.
            publishEnd = AsyncResource.bind(basePublishEnd);
            publishError = AsyncResource.bind(basePublishError);
            return ReflectApply(this.fn, this, fnArgs);
          }) :
          this.fn;

        ArrayPrototypeUnshift(runArgs, testFn, ctx);

        const promises = [];
        if (this.fn.length === runArgs.length - 1) {
          // This test is using legacy Node.js error-first callbacks.
          const { promise, cb } = createDeferredCallback();
          ArrayPrototypePush(runArgs, cb);

          const ret = ReflectApply(this.runInAsyncScope, this, runArgs);

          if (isPromise(ret)) {
            this.fail(new ERR_TEST_FAILURE(
              'passed a callback but also returned a Promise',
              kCallbackAndPromisePresent,
            ));
            ArrayPrototypePush(promises, ret);
          } else {
            ArrayPrototypePush(promises, PromiseResolve(promise));
          }
        } else {
          // This test is synchronous or using Promises.
          const promise = ReflectApply(this.runInAsyncScope, this, runArgs);
          ArrayPrototypePush(promises, PromiseResolve(promise));
        }

        ArrayPrototypePush(promises, stopPromise);

        // Wait for the race to finish
        await SafePromiseRace(promises);

        this[kShouldAbort]();

        if (this.subtestsPromise !== null) {
          await SafePromiseRace([this.subtestsPromise.promise, stopPromise]);
        }

        if (this.plan !== null) {
          const planPromise = this.plan?.check();
          // If the plan returns a promise, it means that it is waiting for more assertions to be made before
          // continuing.
          if (planPromise) {
            await SafePromiseRace([planPromise, stopPromise]);
          }
        }

        this.pass();
        await afterEach();
        // Keep `after` for the final attempt: a failed subtest is about to
        // trigger a retry, which must not run against torn-down state.
        const subtestRetryPending = (
          this.#retriesRemaining(attempt, maxAttempts) &&
          ArrayPrototypeSome(
            this.subtests,
            (subtest) => !subtest.passed && !subtest.isTodo,
          )
        );
        if (!subtestRetryPending) {
          await after();
        }
      } catch (err) {
        attemptError = err;
        if (isTestFailureError(err)) {
          if (
            err.failureType === kTestTimeoutFailure &&
            (!this.isFlaky || this.expectFailure)
          ) {
            // Timeouts are cancelled rather than failed in two cases: a
            // non-flaky test keeps its existing cancellation semantics, and an
            // expectFailure test would otherwise have fail() count the timeout
            // as its expected failure (passed = true), masking a hang as a
            // pass. Flaky non-expectFailure timeouts fall through to fail()
            // below so they can be retried.
            this.#cancel(err);
          } else {
            // A flaky timeout must not flow through #cancel: #cancel aborts the
            // abort controller, which the retry decision would misread as an
            // external abort and stop retrying. Record it as a normal failure so
            // it can be retried, and so that on exhaustion it is counted as a
            // failure rather than cancelled.
            this.fail(err);
          }
        } else {
          this.fail(new ERR_TEST_FAILURE(err, kTestCodeFailure));
        }
        // The pass/fail outcome is now known (e.g. an expectFailure throw is a
        // pass, so it is not retried). Publish to the tracing channel's error
        // stream and run the test-level `after` hook only on the final attempt;
        // intermediate retries of a flaky test are silent and keep `after` for
        // the end. For a non-flaky test (maxAttempts === 1) the error always
        // publishes, as before.
        willRetry = this.#retriesRemaining(attempt, maxAttempts) && !this.passed;
        if (!willRetry && channelContext !== null && testChannel.error.hasSubscribers) {
          publishError(err);
        }
        try { await afterEach(); } catch { /* test is already failing, let's ignore the error */ }
        if (!willRetry) {
          try { await after(); } catch { /* Ignore error. */ }
        }
      } finally {
        stopPromise?.[SymbolDispose]();
      }
      if (channelContext !== null && testChannel.end.hasSubscribers) {
        publishEnd();
      }
      // Decide whether to retry based on the resulting state, not on whether the
      // attempt threw: a non-throwing failure via this.fail() must also be
      // retried, and a failure that surfaces only through a subtest (promoted to
      // the parent later, in postRun) is detected here so the parent still
      // retries. An external abort stops retrying immediately; an expectFailure
      // test that fails as expected stops because its verdict is already a pass.
      const subtestsFailed = (
        this.isFlaky &&
        ArrayPrototypeSome(this.subtests, (subtest) => !subtest.passed && !subtest.isTodo)
      );
      if (this.passed && !subtestsFailed) {
        break;
      }
      const shouldRetry = (
        this.#retriesRemaining(attempt, maxAttempts) &&
        (!this.passed || subtestsFailed)
      );
      if (!shouldRetry) {
        // Run any final-attempt duties deferred toward a retry that is now
        // called off (e.g. the outer signal aborted during afterEach).
        try { await after(); } catch { /* test is already failing */ }
        if (
          willRetry && attemptError !== undefined &&
          channelContext !== null &&
          testChannel.error.hasSubscribers
        ) {
          publishError(attemptError);
        }
        break;
      }
      this.retryCount = attempt;
    }

    // Do not abort hooks and the root test as hooks instance are shared between tests suite so aborting them will
    // cause them to not run for further tests.
    if (this.parent !== null) {
      signalAbort(this.abortController);
    }

    if (this.parent !== null || typeof this.hookType === 'string') {
      // Clean up the test. Then, try to report the results and execute any
      // tests that were pending due to available concurrency.
      //
      // The root test is skipped here because it is a special case. Its
      // postRun() method is called when the process is getting ready to exit.
      // This helps catch any asynchronous activity that occurs after the tests
      // have finished executing.
      this.postRun();
    } else if (this.config.forceExit) {
      // This is the root test, and all known tests and hooks have finished
      // executing. If the user wants to force exit the process regardless of
      // any remaining ref'ed handles, then do that now. It is theoretically
      // possible that a ref'ed handle could asynchronously create more tests,
      // but the user opted into this behavior.
      const promises = [];

      for (let i = 0; i < reporterScope.reporters.length; i++) {
        const { destination } = reporterScope.reporters[i];

        ArrayPrototypePush(promises, new Promise((resolve) => {
          destination.on('unpipe', () => {
            if (!destination.closed && typeof destination.close === 'function') {
              destination.close(resolve);
            } else if (destination.writableLength > 0) {
              destination.write('', resolve);
            } else {
              resolve();
            }
          });
        }));
      }

      this.harness.teardown();
      await SafePromiseAllReturnVoid(promises);
      process.exit();
    }
  }

  postRun(pendingSubtestsError) {
    // If the test was cancelled before it started, then the start and end
    // times need to be corrected.
    this.endTime ??= hrtime();
    this.startTime ??= this.endTime;

    // The test has run, so recursively cancel any outstanding subtests and
    // mark this test as failed if any subtests failed.
    this.pendingSubtests = [];
    this.pendingSubtestsHead = 0;
    let failed = 0;
    for (let i = 0; i < this.subtests.length; i++) {
      const subtest = this.subtests[i];

      if (!subtest.finished) {
        subtest.#cancel(pendingSubtestsError);
        subtest.postRun(pendingSubtestsError);
      }
      if (!subtest.passed && !subtest.isTodo) {
        failed++;
      }
    }

    if ((this.passed || this.parent === null) && failed > 0) {
      const subtestString = `subtest${failed > 1 ? 's' : ''}`;
      const msg = `${failed} ${subtestString} failed`;

      this.fail(new ERR_TEST_FAILURE(msg, kSubtestsFailed));
    }

    removeAbortAlgorithm(this.outerSignal, this.#abortHandler);
    this.mock?.reset();

    if (this.parent !== null) {
      if (!this.filtered) {
        const report = this.getReportDetails();
        report.details.passed = this.passed;
        this.testNumber ||= ++this.parent.outputSubtestCount;
        this.reporter.complete(
          this.nesting, this.loc, this.testNumber, this.name,
          report.details, report.directive, this.testId, this.parent?.testId, this.tags,
          this.repetition,
        );
        this.parent.activeSubtests--;
      }

      this.parent.addReadySubtest(this);
      this.parent.processReadySubtestRange(false);
      this.parent.processPendingSubtests();
    } else if (!this.reported) {
      const {
        diagnostics,
        harness,
        loc,
        nesting,
        reporter,
      } = this;

      this.reported = true;
      reporter.plan(nesting, loc, harness.counters.topLevel);

      // Call this harness.coverage() before collecting diagnostics, since failure to collect coverage is a diagnostic.
      const coverage = harness.coverage();
      harness.snapshotManager?.writeSnapshotFiles();
      for (let i = 0; i < diagnostics.length; i++) {
        reporter.diagnostic(nesting, loc, diagnostics[i]);
      }

      const duration = this.duration();
      reporter.diagnostic(nesting, loc, `tests ${harness.counters.tests}`, 'info', kDiagnosticSummary);
      reporter.diagnostic(nesting, loc, `suites ${harness.counters.suites}`, 'info', kDiagnosticSummary);
      reporter.diagnostic(nesting, loc, `pass ${harness.counters.passed}`, 'info', kDiagnosticSummary);
      reporter.diagnostic(nesting, loc, `fail ${harness.counters.failed}`, 'info', kDiagnosticSummary);
      reporter.diagnostic(nesting, loc, `cancelled ${harness.counters.cancelled}`, 'info', kDiagnosticSummary);
      reporter.diagnostic(nesting, loc, `skipped ${harness.counters.skipped}`, 'info', kDiagnosticSummary);
      reporter.diagnostic(nesting, loc, `todo ${harness.counters.todo}`, 'info', kDiagnosticSummary);
      if (harness.counters.flaky > 0) {
        reporter.diagnostic(nesting, loc, `flaky ${harness.counters.flaky}`, 'info', kDiagnosticSummary);
      }
      reporter.diagnostic(nesting, loc, `duration_ms ${duration}`, 'info', kDiagnosticSummary);

      if (coverage) {
        const coverages = [
          { __proto__: null, actual: coverage.totals.coveredLinePercent,
            threshold: this.config.lineCoverage, name: 'line' },

          { __proto__: null, actual: coverage.totals.coveredBranchPercent,
            threshold: this.config.branchCoverage, name: 'branch' },

          { __proto__: null, actual: coverage.totals.coveredFunctionPercent,
            threshold: this.config.functionCoverage, name: 'function' },
        ];

        for (let i = 0; i < coverages.length; i++) {
          const { threshold, actual, name } = coverages[i];
          if (actual < threshold) {
            harness.success = false;
            process.exitCode = kGenericUserError;
            reporter.diagnostic(nesting, loc, `Error: ${NumberPrototypeToFixed(actual, 2)}% ${name} coverage does not meet threshold of ${threshold}%.`, 'error');
          }
        }

        reporter.coverage(nesting, loc, coverage);
      }

      reporter.summary(
        nesting, loc?.file, harness.success, harness.counters, duration,
      );

      if (harness.watching) {
        this.reported = false;
        harness.resetCounters();
        assertObj = undefined;
      } else {
        reporter.end();
      }
    }
  }

  isClearToSend() {
    return this.parent === null ||
      (
        this.parent.waitingOn === this.reportOrder && this.parent.isClearToSend()
      );
  }

  finalize() {
    // By the time this function is called, the following can be relied on:
    // - The current test has completed or been cancelled.
    // - All of this test's subtests have completed or been cancelled.
    // - It is the current test's turn to report its results.

    // Report any subtests that have not been reported yet. Since all of the
    // subtests have finished, it's safe to pass true to
    // processReadySubtestRange(), which will finalize all remaining subtests.
    this.processReadySubtestRange(true);

    // Output this test's results and update the parent's waiting counter.
    this.report();
    this.parent.waitingOn++;
    this.finished = true;

    if (this.parent === this.root &&
        this.root.waitingOn > this.root.subtests.length) {
      // At this point all of the tests have finished running. However, there
      // might be ref'ed handles keeping the event loop alive. This gives the
      // global after() hook a chance to clean them up. The user may also
      // want to force the test runner to exit despite ref'ed handles.
      this.root.run();
    }
  }

  duration() {
    // Duration is recorded in BigInt nanoseconds. Convert to milliseconds.
    return Number(this.endTime - this.startTime) / 1_000_000;
  }

  getReportDetails() {
    let directive;
    const details = { __proto__: null, duration_ms: this.duration() };

    if (this.skipped) {
      directive = this.reporter.getSkip(this.message);
    } else if (this.isTodo) {
      directive = this.reporter.getTodo(this.message);
    } else if (this.expectFailure) {
      const message = typeof this.expectFailure === 'object' ?
        this.expectFailure.label :
        this.expectFailure;
      directive = this.reporter.getXFail(message);
    }

    if (this.isFlaky) {
      const flaky = this.reporter.getFlaky(this.retryCount);
      directive = { __proto__: null, ...directive, ...flaky };
    }

    if (this.reportedType) {
      details.type = this.reportedType;
    }
    if (!this.passed) {
      details.error = this.error;
    }
    if (this.attempt !== undefined) {
      details.attempt = this.attempt;
    }
    if (this.passedAttempt !== undefined) {
      details.passed_on_attempt = this.passedAttempt;
    }

    // Generate classname from suite hierarchy for JUnit reporter
    if (this.parent && this.parent !== this.root) {
      const parts = [];
      for (let t = this.parent; t !== t.root; t = t.parent) {
        // The label tells apart the subtests of each execution of a repeated parent.
        ArrayPrototypeUnshift(parts, `${t.name}${getRepetitionLabel(t)}`);
      }
      if (parts.length > 0) {
        details.classname = ArrayPrototypeJoin(parts, '.');
      }
    }

    return { __proto__: null, details, directive };
  }

  /**
   * Counters must not see a subtree that a flaky ancestor may still discard:
   * park the count on that ancestor until it settles (report()) or retries.
   */
  #countCompleted() {
    let ancestor = this.parent;
    while (ancestor !== null) {
      if (ancestor.isFlaky && ancestor.endTime === null) {
        ancestor.pendingCountedSubtests ??= [];
        ArrayPrototypePush(ancestor.pendingCountedSubtests, this);
        return;
      }
      ancestor = ancestor.parent;
    }
    countCompletedTest(this);
  }

  report() {
    if (this.pendingCountedSubtests !== undefined) {
      const pending = this.pendingCountedSubtests;
      this.pendingCountedSubtests = undefined;
      for (let i = 0; i < pending.length; i++) {
        pending[i].#countCompleted();
      }
    }
    this.#countCompleted();
    if (this.outputSubtestCount > 0) {
      // `subtests` can be empty here when a flaky retry cleared it even though
      // outputSubtestCount was non-zero; fall back to this test's own nesting
      // rather than dereferencing subtests[0] (which would crash the run).
      const subtestNesting = this.subtests.length ?
        this.subtests[0].nesting :
        this.nesting + 1;
      this.reporter.plan(subtestNesting, this.loc, this.outputSubtestCount);
    } else {
      this.reportStarted();
    }
    const report = this.getReportDetails();

    if (this.passed) {
      this.reporter.ok(
        this.nesting, this.loc, this.testNumber, this.name,
        report.details, report.directive, this.testId, this.parent?.testId, this.tags,
        this.repetition,
      );
    } else {
      this.reporter.fail(
        this.nesting, this.loc, this.testNumber, this.name,
        report.details, report.directive, this.testId, this.parent?.testId, this.tags,
        this.repetition,
      );
    }

    for (let i = 0; i < this.diagnostics.length; i++) {
      this.reporter.diagnostic(this.nesting, this.loc, this.diagnostics[i]);
    }
  }

  reportStarted() {
    if (this.#reportedSubtest || this.parent === null) {
      return;
    }
    this.#reportedSubtest = true;
    this.parent.reportStarted();
    this.reporter.start(this.nesting, this.loc, this.name, this.testId, this.parent?.testId, this.tags,
                        this.repetition);
  }

  clearExecutionTime() {
    this.startTime = hrtime();
    this.endTime = null;
  }
}

class TestHook extends Test {
  reportedType = 'hook';
  #args;
  constructor(fn, options) {
    const { hookType, loc, parent, timeout, signal } = options;
    super({
      __proto__: null,
      fn,
      loc,
      timeout,
      signal,
      harness: parent.root.harness,
    });
    this.parentTest = parent;
    this.hookType = hookType;
    this.repeatDefault = 1;
  }
  run(args) {
    if (this.error && !isAborted(this.outerSignal)) {
      this.passed = false;
      this.error = null;
      signalAbort(this.abortController);
      this.abortController = new AbortController();
      this.signal = getControllerSignal(this.abortController);
    }

    this.#args = args;
    return super.run();
  }

  getCtx() {
    return this.parentTest.getCtx();
  }

  getRunArgs() {
    return this.#args;
  }
  willBeFilteredByName() {
    return false;
  }
  postRun() {
    const { error, loc, parentTest: parent } = this;

    // Report failures in the root test's after() hook.
    if (error && parent === parent.root && this.hookType === 'after') {
      parent.harness.success = false;
      if (isTestFailureError(error)) {
        error.failureType = kHookFailure;
      }

      this.endTime ??= hrtime();
      parent.reporter.fail(0, loc, parent.subtests.length + 1, loc.file, {
        __proto__: null,
        duration_ms: this.duration(),
        error,
      }, undefined, undefined, undefined, parent.tags);
    }
  }
}

class Suite extends Test {
  reportedType = 'suite';
  constructor(options) {
    super(options);
    if (options.timeout == null) {
      this.timeout = null;
    }
    this.repeatDefault = options.repeat ?? this.parent.repeatDefault;

    if (this.config.testNamePatterns !== null &&
        this.config.testSkipPatterns !== null &&
        !options.skip) {
      this.fn = options.fn || this.fn;
      this.skipped = false;
    }

    this.buildSuite = this.createBuild();
    this.fn = noop;
  }

  async createBuild() {
    const channelContext = {
      __proto__: null,
      name: this.name,
      nesting: this.nesting,
      file: this.entryFile,
      type: this.reportedType,
    };
    let publishEnd = () => testChannel.end.publish(channelContext);
    let publishError = (err) => testChannel.error.publish({ __proto__: null, ...channelContext, error: err });

    try {
      const { ctx, args } = this.getRunArgs();

      // Wrap the suite function with runStores if the channel has subscribers.
      // The wrapped function is what gets passed to runInAsyncScope, ensuring that
      // the suite runs within both the runStores context (for AsyncLocalStorage/bindStore)
      // AND the AsyncResource scope. It's critical that runStores wraps the function,
      // not the runInAsyncScope call itself, to maintain AsyncLocalStorage bindings.
      let suiteFn = this.fn;
      if (testChannel.start.hasSubscribers) {
        const baseFn = this.fn;
        suiteFn = (...fnArgs) => testChannel.start.runStores(channelContext, () => {
          publishEnd = AsyncResource.bind(publishEnd);
          publishError = AsyncResource.bind(publishError);
          return ReflectApply(baseFn, this, fnArgs);
        });
      }

      const runArgs = [suiteFn, ctx];
      ArrayPrototypePushApply(runArgs, args);

      await ReflectApply(this.runInAsyncScope, this, runArgs);
    } catch (err) {
      if (testChannel.error.hasSubscribers) {
        publishError(err);
      }
      this.fail(new ERR_TEST_FAILURE(err, kTestCodeFailure));
    }

    this.#publishEnd = publishEnd;
    this.buildPhaseFinished = true;
  }

  #publishEnd = null;

  #publishSuiteEnd() {
    const publishEnd = this.#publishEnd;
    this.#publishEnd = null;
    if (publishEnd !== null && testChannel.end.hasSubscribers) {
      publishEnd();
    }
  }

  #ctx;
  getCtx() {
    this.#ctx ??= new TestContext(this);
    return this.#ctx;
  }

  getRunArgs() {
    const ctx = new SuiteContext(this);
    return { __proto__: null, ctx, args: [ctx] };
  }

  async filteredRun() {
    await this.buildSuite;
    return super.filteredRun();
  }

  async run() {
    this.computeInheritedHooks();
    const hookArgs = this.getRunArgs();

    let stopPromise;
    const after = runOnce(() => this.runHook('after', hookArgs), kRunOnceOptions);
    try {
      this.parent.activeSubtests++;
      await this.buildSuite;
      this.startTime = hrtime();

      if (this[kShouldAbort]()) {
        this.subtests = [];
        this.postRun();
        return;
      }

      if (this.parent.hooks.before.length > 0) {
        await this.parent.runHook('before', this.parent.getRunArgs());
      }

      await this.runHook('before', hookArgs);

      stopPromise = stopTest(this.timeout, this.signal);
      const subtests = this.skipped || this.error ? [] : this.subtests;
      const promise = SafePromiseAllReturnVoid(subtests, (subtests) => subtests.start());

      await SafePromiseRace([promise, stopPromise]);
      await after();

      this.pass();
    } catch (err) {
      try { await after(); } catch { /* suite is already failing */ }
      if (isTestFailureError(err)) {
        this.fail(err);
      } else {
        this.fail(new ERR_TEST_FAILURE(err, kTestCodeFailure));
      }
    } finally {
      stopPromise?.[SymbolDispose]();
      this.#publishSuiteEnd();
    }

    this.postRun();
  }
}

function getFullName(test) {
  if (test === test.root) return test.name;

  let fullName = test.name;

  for (let t = test.parent; t !== t.root; t = t.parent) {
    fullName = `${t.name} > ${fullName}`;
  }

  return fullName;
}

module.exports = {
  getRepetitionLabel,
  kCancelledByParent,
  kSubtestsFailed,
  kTestCodeFailure,
  kTestTimeoutFailure,
  kAborted,
  kUnwrapErrors,
  Suite,
  Test,
};
