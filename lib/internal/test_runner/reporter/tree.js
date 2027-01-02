'use strict';
const {
  ArrayPrototypeJoin,
  ArrayPrototypeMap,
  ArrayPrototypePush,
  ArrayPrototypeSlice,
  Date,
  DatePrototypeToLocaleString,
  MathFloor,
  MathRound,
  NumberParseInt,
  NumberPrototypeToFixed,
  RegExpPrototypeExec,
  RegExpPrototypeSymbolSplit,
  SafeMap,
  SafeRegExp,
  SafeSet,
  StringPrototypeEndsWith,
  StringPrototypeRepeat,
} = primordials;
const Transform = require('internal/streams/transform');
const { shouldColorize } = require('internal/util/colors');
const { inspectWithNoCustomRetry } = require('internal/errors');
const {
  kAborted,
  kCancelledByParent,
  kSubtestsFailed,
  kTestTimeoutFailure,
} = require('internal/test_runner/test');
const { getCoverageReport } = require('internal/test_runner/utils');
const { getTestDisplayName } = require('internal/test_runner/reporter/utils');
const { relative } = require('path');

const kCallbackAndPromisePresent = 'callbackAndPromisePresent';
const kParentAlreadyFinished = 'parentAlreadyFinished';
const kHookFailure = 'hookFailed';

const kNewLine = new SafeRegExp(/\r?\n/);
const kSubtestsFailedMatcher = new SafeRegExp(/^(\d+) subtests? failed$/);
const kFailedHookMatcher = new SafeRegExp(/failed running (.+) hook/);
const kTimeoutMatcher = new SafeRegExp(/^test timed out after (\d+)ms$/);

const kInspectOptions = { __proto__: null, colors: false, depth: 10 };

const kSymbols = {
  __proto__: null,
  fail: '\u2716 ',
  pass: '\u2714 ',
  skip: '\uFE63 ',
  warning: '\u26A0 ',
  diagnostic: '\u2139 ',
  coverage: '\u2139 ',
  rightArrow: '\u25B6 ',
  verticalBar: '\u2502',
};

const kColors = {
  __proto__: null,
  blue: '\u001b[34m',
  green: '\u001b[32m',
  yellow: '\u001b[33m',
  red: '\u001b[31m',
  gray: '\u001b[90m',
  bold: '\u001b[1m',
  normal: '\u001b[22m',
  reset: '\u001b[0m',
};

const kNoColors = {
  __proto__: null,
  blue: '',
  green: '',
  yellow: '',
  red: '',
  gray: '',
  bold: '',
  normal: '',
  reset: '',
};

// Formatting only depends on the presentation settings and on the data it
// receives.
//
// The depth 0 is reserved to files, so a test at a given nesting is shown at
// depth nesting + 1 and what belongs to it, like errors and diagnostic
// messages, at depth nesting + 2.
class TreeFormatter {
  #cwd;
  #colors;
  #bar;

  constructor(cwd, colorize) {
    this.#cwd = cwd;
    this.#colors = colorize ? kColors : kNoColors;
    this.#bar = colorize ? kSymbols.verticalBar : ' ';
  }

  get reset() {
    return this.#colors.reset;
  }

  gutter(depth) {
    const { gray, reset } = this.#colors;

    return `${gray}${StringPrototypeRepeat(`${this.#bar} `, depth)}${reset}`;
  }

  line(depth, text = '') {
    return `${this.gutter(depth)}${text}\n`;
  }

  fullName(names) {
    return ArrayPrototypeJoin(names, ` ${kSymbols.rightArrow}`);
  }

  file(file) {
    const { gray, bold, normal } = this.#colors;

    return `${gray}${bold}${kSymbols.rightArrow}${normal}${relative(this.#cwd, file)}\n${this.line(1)}`;
  }

  group(name, nesting) {
    return this.line(nesting + 1, `${kSymbols.rightArrow}${name}`) + this.line(nesting + 2);
  }

  pass(data) {
    const { green, gray } = this.#colors;
    const marker = data.skip !== undefined ? `${gray}${kSymbols.skip}` : `${green}${kSymbols.pass}`;

    return `${marker}${getTestDisplayName(data)} ${this.#timing(data)}${this.#directive(data)}\n`;
  }

  failure(data, file) {
    const { red, yellow, gray, reset } = this.#colors;
    const error = data.details.error;
    let marker = `${red}${kSymbols.fail}`;

    if (data.skip !== undefined) {
      marker = `${gray}${kSymbols.skip}`;
    } else if (data.todo !== undefined) {
      marker = `${yellow}${kSymbols.warning}`;
    }

    let name = getTestDisplayName(data);
    let message = '';
    let description = this.#describeFailure(error);

    if (file) {
      name = relative(this.#cwd, data.file);
      message = `${gray}${this.#bar}${reset}\n`;
      description ??= this.#describeExit(error);
    }

    message += `${marker}${name} ${description ? `- ${description}. ` : ''}`;
    message += `${this.#timing(data)}${this.#directive(data)}\n`;

    if (!description || error.failureType === kHookFailure) {
      message += this.#error(error.cause ?? error.message, data.nesting + 2);
    }

    return message;
  }

  diagnostic(data, depth = data.nesting + 2) {
    const { gray, reset } = this.#colors;
    const color = this.#levelColor(data.level);
    const lines = RegExpPrototypeSymbolSplit(kNewLine, data.message);
    let message = this.line(depth, `${color}${kSymbols.diagnostic}${lines[0]}`);

    for (let i = 1; i < lines.length; i++) {
      message += this.line(depth, `${gray}  ${reset}${color}${lines[i]}`);
    }

    return message;
  }

  coverage(data) {
    return getCoverageReport('', data.summary, kSymbols.coverage, this.#colors.blue, true);
  }

  restarted() {
    return `\nRestarted at ${DatePrototypeToLocaleString(new Date())}\n`;
  }

  interrupted(tests) {
    if (tests.length === 0) {
      return '';
    }

    const { yellow, gray, reset } = this.#colors;
    let message = `\n${yellow}${kSymbols.warning}Interrupted while running:\n${this.line(1)}${reset}`;

    for (let i = 0; i < tests.length; i++) {
      const test = tests[i];
      let location = '';

      if (test.file) {
        location = ` ${gray}(${relative(this.#cwd, test.file)}:${test.line}:${test.column})${reset}`;
      }

      message += this.line(1, `${gray}-${reset} ${getTestDisplayName(test)}${location}`);
    }

    return message;
  }

  empty() {
    const { blue } = this.#colors;

    return `\n${blue}${kSymbols.rightArrow}No tests to run or all test might have been skipped or excluded.\n\n`;
  }

  summary(summary, tests, passed, failed, files) {
    const { normal, blue, green, red, reset, bold } = this.#colors;
    const { skipped, todo, cancelled } = summary.counts;
    const marker = summary.success ? `${green}${kSymbols.pass}` : `${red}${kSymbols.fail}`;

    let message = `${marker}${blue}${bold}Execution ${bold}`;
    message += summary.success ? `${green}PASSED` : `${red}FAILED`;
    message += `${reset}${blue} after ${bold}${this.#formatDuration(summary.duration_ms)}${normal}`;
    message += ` with ${this.#count(passed, 'test')} passing`;

    if (failed > 0) {
      message += ` and ${this.#count(failed, 'test')} failing`;
    }

    message += ` out of ${this.#count(tests, 'test')}`;
    message += ` over ${this.#count(files, 'file')}`;

    const nonExecuted = [];

    if (skipped > 0) {
      ArrayPrototypePush(nonExecuted, `${this.#count(skipped, 'test')} ${this.#pastBeingVerb(skipped)} skipped`);
    }

    if (cancelled > 0) {
      ArrayPrototypePush(nonExecuted, `${this.#count(cancelled, 'test')} ${this.#pastBeingVerb(cancelled)} cancelled`);
    }

    if (todo > 0) {
      ArrayPrototypePush(nonExecuted, `${this.#count(todo, 'test')} ${this.#pastBeingVerb(todo)} marked as TODO`);
    }

    return message + (nonExecuted.length > 0 ? ` (${this.#niceJoin(nonExecuted)}).` : '.');
  }

  failures(failures, failedFiles) {
    if (failedFiles.size === 0) {
      return '';
    }

    const { red, gray, reset, bold, normal } = this.#colors;
    const { rightArrow, fail } = kSymbols;
    let message = '\n';

    if (failures.size > 0) {
      message += `\n${red}${bold}${fail}Failed tests:\n${this.line(1)}${reset}`;
    }

    let first = true;
    for (const { 0: file, 1: entries } of failures) {
      const relativeFile = relative(this.#cwd, file);

      if (!first) {
        message += this.line(2);
      }

      first = false;
      message += this.line(1, `${gray}${rightArrow}${bold}${relativeFile}${reset}`) + this.line(2);

      for (let i = 0; i < entries.length; i++) {
        const { fullName, line } = entries[i];
        const location = `${gray}(${relativeFile}:${line})${reset}`;

        message += this.line(2, `${gray}-${reset} ${bold}${fullName}${normal} ${location}`);
      }
    }

    message += `\n${red}${bold}${fail}Files with failures:\n${this.line(1)}${reset}`;

    for (const file of failedFiles) {
      message += this.line(1, `${gray}-${reset} ${bold}${relative(this.#cwd, file)}${normal}`);
    }

    return message;
  }

  #levelColor(level) {
    const { blue, yellow, red } = this.#colors;

    switch (level) {
      case 'warn':
        return yellow;
      case 'error':
        return red;
      default:
        return blue;
    }
  }

  #timing(data) {
    const { gray, reset } = this.#colors;
    const attempt = data.details.passed_on_attempt;
    const replayed = attempt !== undefined ? ` (passed on attempt ${attempt})` : '';

    return `${gray}(${data.details.duration_ms}ms)${replayed}${reset}`;
  }

  // Follows the same precedence of the other reporters.
  #directive(data) {
    const { reset, bold, normal } = this.#colors;
    let label;
    let reason;

    if (data.skip !== undefined) {
      label = 'SKIP';
      reason = data.skip;
    } else if (data.todo !== undefined) {
      label = 'TODO';
      reason = data.todo;
    } else if (data.expectFailure !== undefined) {
      label = 'EXPECTED FAILURE';
    } else {
      return '';
    }

    const suffix = typeof reason === 'string' && reason.length ? `:${normal} ${reason}` : '';

    return ` ${bold}# ${label}${suffix}${reset}`;
  }

  // Failure types that are summarized on the test line. All the others only
  // show the error which caused them.
  #describeFailure(error) {
    switch (error.failureType) {
      case kCallbackAndPromisePresent:
        return 'Test both accepted a callback but returned a Promise';
      case kCancelledByParent:
        return 'Test cancelled by its parent';
      case kAborted:
        return 'Test aborted';
      case kParentAlreadyFinished:
        return 'Parent test already completed';
      case kSubtestsFailed: {
        const amount = this.#extractNumber(kSubtestsFailedMatcher, error.message);

        return `${amount} ${this.#pluralize('subtest', amount)} failed`;
      }
      case kTestTimeoutFailure:
        return `Test timed out after ${this.#extractNumber(kTimeoutMatcher, error.message)}ms`;
      case kHookFailure:
        return `Error while running ${RegExpPrototypeExec(kFailedHookMatcher, error.message)?.[1] ?? 'unknown'} hook`;
      default:
        return undefined;
    }
  }

  // The process of a file which fails without failed tests has either crashed
  // or exited with a non zero code.
  #describeExit(error) {
    if (error.signal) {
      return `Process killed by signal ${error.signal}`;
    }

    return typeof error.exitCode === 'number' ? `Process exited with code ${error.exitCode}` : undefined;
  }

  #extractNumber(matcher, message) {
    return NumberParseInt(RegExpPrototypeExec(matcher, message)?.[1] ?? '0', 10);
  }

  #count(amount, word) {
    const { bold, normal } = this.#colors;

    return `${bold}${amount} ${this.#pluralize(word, amount)}${normal}`;
  }

  #pastBeingVerb(count) {
    return count === 1 ? 'was' : 'were';
  }

  #pluralize(word, count) {
    return `${word}${count > 1 || (count > 0 && count < 1) ? 's' : ''}`;
  }

  #niceJoin(items) {
    if (items.length < 3) {
      return ArrayPrototypeJoin(items, ' and ');
    }

    const last = items[items.length - 1];

    return `${ArrayPrototypeJoin(ArrayPrototypeSlice(items, 0, -1), ', ')} and ${last}`;
  }

  #formatDuration(duration) {
    duration /= 1000;
    const message = [];

    if (duration >= 3600) {
      const hours = MathFloor(duration / 3600);
      ArrayPrototypePush(message, `${hours} ${this.#pluralize('hour', hours)}`);
      duration %= 3600;
    }

    if (duration >= 60) {
      const minutes = MathFloor(duration / 60);
      ArrayPrototypePush(message, `${minutes} ${this.#pluralize('minute', minutes)}`);
      duration %= 60;
    }

    const digits = MathRound(duration) !== duration ? 3 : 0;
    ArrayPrototypePush(message, `${NumberPrototypeToFixed(duration, digits)} ${this.#pluralize('second', duration)}`);

    return this.#niceJoin(message);
  }

  #error(error, depth) {
    if (typeof error !== 'string') {
      error = inspectWithNoCustomRetry(error, kInspectOptions);
    }

    const gutter = this.gutter(depth);
    const lines = ArrayPrototypeMap(
      RegExpPrototypeSymbolSplit(kNewLine, error),
      (line) => (line ? gutter + line : line),
    );

    return `${gutter}\n${ArrayPrototypeJoin(lines, '\n')}\n${gutter}\n`;
  }
}

// Tracks the state of the run and decides what to show and where, delegating
// how to show it to the formatter.
class TreeReporter extends Transform {
  #formatter;
  #files = new SafeSet();
  #failures = new SafeMap();
  #failedFiles = new SafeSet();
  #passedFiles = 0;
  #crashedFiles = 0;
  #names = [];
  #nesting = 0;
  #currentFile = '';
  #diagnosticShown = false;
  #fileDiagnosticShown = false;
  #lastTest;
  #fileSummary;
  #finished = false;

  constructor() {
    super({ __proto__: null, writableObjectMode: true });
    this.#formatter = new TreeFormatter(process.cwd(), shouldColorize(process.stdout));
  }

  _transform({ type, data }, encoding, callback) {
    // The output of the tests is forwarded as it is.
    if (type === 'test:stdout' || type === 'test:stderr') {
      callback(null, data.message);
      return;
    }

    const message = this.#report(type, data);

    callback(null, message ? message + this.#formatter.reset : undefined);
  }

  _flush(callback) {
    // A file which is run without the --test flag only emits its own summary.
    callback(null, this.#finished ? undefined : this.#finish(this.#files.size === 1 ? this.#fileSummary : undefined));
  }

  #report(type, data) {
    switch (type) {
      case 'test:enqueue':
        this.#finished = false;

        if (data.file) {
          this.#files.add(data.file);
        }

        return '';
      case 'test:start':
        return this.#start(data);
      case 'test:pass':
        // Only files without tests are reported on their own when they pass.
        if (this.#isFile(data)) {
          this.#passedFiles++;
          return '';
        }

        return this.#end(data, this.#formatter.pass(data), false);
      case 'test:fail':
        return this.#fail(data);
      case 'test:diagnostic':
        // The runner also emits its totals as diagnostic messages, but the
        // metrics come from the summary event.
        if (data.kind === 'summary') {
          return '';
        }

        return this.#diagnostic(data);
      case 'test:log':
        this.#diagnosticShown = true;
        return this.#formatter.diagnostic(data);
      case 'test:coverage':
        return this.#formatter.coverage(data);
      case 'test:summary':
        // With process isolation the summaries of each file precede the one of
        // the whole run.
        if (data.file !== undefined) {
          this.#fileSummary = data;
          return '';
        }

        return this.#finish(data);
      case 'test:watch:restarted':
        return this.#formatter.restarted();
      case 'test:interrupted':
        return this.#formatter.interrupted(data.tests);
      default:
        return '';
    }
  }

  #finish(summary) {
    const formatter = this.#formatter;
    let message;

    if (!this.#currentFile && this.#failedFiles.size === 0) {
      message = formatter.empty();
    } else {
      // Node.js counts as a test each file which is reported on its own,
      // either as it has no tests or as it crashed.
      const files = this.#passedFiles + this.#crashedFiles;
      const execution = summary ?
        formatter.summary(
          summary,
          summary.counts.tests - files,
          summary.counts.passed - this.#passedFiles,
          summary.counts.failed - this.#crashedFiles,
          this.#files.size,
        ) :
        '';

      message = `\n${execution}${formatter.failures(this.#failures, this.#failedFiles)}\n\n`;
    }

    // In watch mode the same reporter is used for all the runs.
    this.#files = new SafeSet();
    this.#failures = new SafeMap();
    this.#failedFiles = new SafeSet();
    this.#passedFiles = 0;
    this.#crashedFiles = 0;
    this.#names = [];
    this.#nesting = 0;
    this.#currentFile = '';
    this.#diagnosticShown = false;
    this.#fileDiagnosticShown = false;
    this.#lastTest = undefined;
    this.#fileSummary = undefined;
    this.#finished = true;

    return message;
  }

  #start(data) {
    if (this.#isFile(data)) {
      return '';
    }

    const formatter = this.#formatter;
    const depth = data.nesting + 1;
    let message = '';

    if (data.file !== this.#currentFile) {
      if (this.#currentFile) {
        message += formatter.line(depth);
      }

      this.#currentFile = data.file;
      this.#diagnosticShown = false;
      this.#fileDiagnosticShown = false;
      this.#lastTest = undefined;
      message += formatter.file(data.file);
    } else if (this.#diagnosticShown || this.#fileDiagnosticShown) {
      message += formatter.line(this.#fileDiagnosticShown ? 1 : depth + 1);
      this.#diagnosticShown = false;
      this.#fileDiagnosticShown = false;
    }

    // The parent is only shown as a group once its first subtest starts.
    if (data.nesting > this.#nesting) {
      message += formatter.group(this.#names[data.nesting - 1], data.nesting - 1);
    }

    this.#names[data.nesting] = getTestDisplayName(data);
    this.#nesting = data.nesting;

    return message;
  }

  #fail(data) {
    const file = this.#isFile(data);

    if (file) {
      this.#failedFiles.add(data.file);
      this.#crashedFiles++;
    } else if (data.todo === undefined) {
      // A failed TODO test does not make the run fail, so it is not listed in
      // the final report.
      let failures = this.#failures.get(data.file);

      if (!failures) {
        failures = [];
        this.#failures.set(data.file, failures);
      }

      const names = ArrayPrototypeSlice(this.#names, 0, data.nesting);
      ArrayPrototypePush(names, getTestDisplayName(data));
      ArrayPrototypePush(failures, { __proto__: null, fullName: this.#formatter.fullName(names), line: data.line });
      this.#failedFiles.add(data.file);
    }

    return this.#end(data, this.#formatter.failure(data, file), file);
  }

  #diagnostic(data) {
    const formatter = this.#formatter;
    const last = this.#lastTest;

    // The runner reports the messages of a test right after its result and
    // with its location, while the ones of a file have the location of the
    // file itself. The nesting cannot tell them apart, as it is the same for
    // a file and for its top level tests.
    if (
      data.nesting > 0 ||
      (last?.nesting === 0 && last.file === data.file && last.line === data.line && last.column === data.column)
    ) {
      this.#diagnosticShown = true;
      return formatter.diagnostic(data);
    }

    const separator = this.#currentFile && !this.#fileDiagnosticShown ? formatter.line(1) : '';
    this.#fileDiagnosticShown = true;

    return separator + formatter.diagnostic(data, 1);
  }

  #end(data, message, file) {
    const formatter = this.#formatter;
    const depth = data.nesting + 1;

    if (data.nesting < this.#nesting) {
      // A group has ended, separate its result from the one of the last
      // subtest.
      message = formatter.line(depth + 1) + formatter.gutter(depth) + message;
    } else if (!file) {
      message = formatter.gutter(depth) + message;
    }

    this.#nesting = data.nesting;
    this.#lastTest = file ? undefined : data;

    return message;
  }

  // The runner reports a file as a test, named after its path and located at
  // its very beginning, when it is executed in its own process. The name alone
  // is not enough, as a test can be named after the file which contains it.
  #isFile(data) {
    return data.nesting === 0 &&
      data.line === 1 &&
      data.column === 1 &&
      typeof data.file === 'string' &&
      StringPrototypeEndsWith(data.file, data.name);
  }
}

module.exports = TreeReporter;
