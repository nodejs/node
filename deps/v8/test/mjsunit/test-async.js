// Copyright 2018 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --allow-natives-syntax

// Used for async tests. See definition below for more documentation.
var testAsync;

(function () {  // Scope for utility functions.
  /**
   * This is to be used through the testAsync helper function defined
   * below.
   *
   * This requires the --allow-natives-syntax flag to allow calling
   * runtime functions.
   *
   * There must be at least one assertion in an async test. A test
   * with no assertions will fail.
   *
   * @example
   * testAsync(assert => {
   *   assert.plan(1) // There should be one assertion in this test.
   *   Promise.resolve(1)
   *    .then(val => assert.equals(1, val),
   *          assert.unreachable);
   * })
   */
  class AsyncAssertion {
    constructor(test, name) {
      this.expectedAsserts_ = -1;
      this.actualAsserts_ = 0;
      this.test_ = test;
      this.name_ = name || '';
    }

    /**
     * Sets the number of expected asserts in the test. The test fails
     * if the number of asserts computed after running the test is not
     * equal to this specified value.
     * @param {number} expectedAsserts
     */
    plan(expectedAsserts) {
      this.expectedAsserts_ = expectedAsserts;
    }

    abort_(message) {
      message += "\nin test: " + this.name_;
      message += "\n" + Function.prototype.toString.apply(this.test_);
      %AbortJS(message);
    }

    fail(expectedText, found, name_opt) {
      this.abort_(formatFailureText(expectedText, found, name_opt));
    }

    equals(expected, found, name_opt) {
      this.actualAsserts_++;
      if (!deepEquals(expected, found)) {
        this.fail(prettyPrinted(expected), found, name_opt);
      }
    }

    throwsAsync(promise, type_opt, cause_opt) {
      if (arguments.length > 1 && type_opt === undefined) {
        this.abort_(
            "invalid use of assert.throwsAsync, unknown type_opt given");
        return;
      }
      if (type_opt !== undefined && typeof type_opt !== "function") {
        this.abort_(
            "invalid use of assert.throwsAsync, type_opt must be a function");
        return;
      }
      let msg = "Promise did not throw exception";
      if (type_opt !== undefined && type_opt.name !== undefined) {
        msg += ", expected " + type_opt.name;
      }
      const formatError = e => e instanceof Error ? String(e.stack) : String(e);
      if (typeof promise === "function") {
        try {
          promise = promise();
        } catch (e) {
          this.abort_(
              "Promise function threw synchronously:\n" + formatError(e));
          return;
        }
      }
      let then;
      try {
        then = promise?.then;
      } catch (e) {
        this.abort_(
            "Getting .then on promise threw synchronously:\n" + formatError(e));
        return;
      }
      if (typeof then !== "function") {
        this.abort_("Expected a thenable, found " + prettyPrinted(promise));
        return;
      }
      try {
        return then.call(
            promise,
            res => this.fail("<throw>", res, msg),
            err => {
              this.actualAsserts_++;
              try {
                assertException(err, type_opt, cause_opt);
              } catch (e) {
                this.abort_(e?.message ?? String(e));
              }
            });
      } catch (e) {
        this.abort_(
            "Calling .then on promise threw synchronously:\n" + formatError(e));
      }
    }

    unreachable() {
      this.abort_("Failure: unreachable");
    }

    unexpectedRejection(details) {
      return (error) => {
        let message =
            "Failure: unexpected Promise rejection in test: " + this.name_;
        if (details) message += "\n    @" + details;
        if (error instanceof Error) {
          message += "\n" + String(error.stack);
        } else {
          message += "\n" + String(error);
        }
        message += "\n\n" + Function.prototype.toString.apply(this.test_);
        %AbortJS(message);
      };
    }

    drainMicrotasks() {
      %PerformMicrotaskCheckpoint();
    }

    done_() {
      if (this.expectedAsserts_ === -1) {
        let message = "Please call t.plan(count) to initialize test harness " +
            "with correct assert count (Note: count > 0)";
        %AbortJS(message);
      }

      if (this.expectedAsserts_ !== this.actualAsserts_) {
        let message = "Expected asserts: " + this.expectedAsserts_;
        message += ", Actual asserts: " + this.actualAsserts_;
        this.abort_(message);
      }
    }
  }

  /** This is used to test async functions and promises.
   * @param {testCallback} test - test function
   * @param {string} [name] - optional name of the test
   *
   *
   * @callback testCallback
   * @param {AsyncAssertion} assert
   */
  testAsync = function(test, name) {
    let assert = new AsyncAssertion(test, name);
    test(assert);
    %PerformMicrotaskCheckpoint();
    assert.done_();
  }
})();
