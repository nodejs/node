'use strict';
require('../common');
const assert = require('assert');
const helper = require('../common/report');

{
  // Test with no arguments.
  const report = process.report.getReport();
  helper.validateContent(report);
  if (process.platform === 'linux' &&
      report.sharedObjects.some((obj) => /(?:^|\/)libc\.so\.6$/.test(obj)) &&
      !report.sharedObjects.some((obj) => obj.includes('musl'))) {
    assert.strictEqual(typeof report.header.glibcVersionCompiler, 'string');
    assert.strictEqual(typeof report.header.glibcVersionRuntime, 'string');
  }
  assert.deepStrictEqual(helper.findReports(process.pid, process.cwd()), []);
}

{
  // Test with an error argument.
  helper.validateContent(process.report.getReport(new Error('test error')));
  assert.deepStrictEqual(helper.findReports(process.pid, process.cwd()), []);
}

{
  // Test with an error with one line stack
  const error = new Error();
  error.stack = 'only one line';
  helper.validateContent(process.report.getReport(error));
  assert.deepStrictEqual(helper.findReports(process.pid, process.cwd()), []);
}

{
  const error = new Error();
  error.foo = 'goo';
  helper.validateContent(process.report.getReport(error),
                         [['javascriptStack.errorProperties.foo', 'goo']]);
}

// Test with an invalid error argument.
[null, 1, Symbol(), function() {}, 'foo'].forEach((error) => {
  assert.throws(() => {
    process.report.getReport(error);
  }, { code: 'ERR_INVALID_ARG_TYPE' });
});
