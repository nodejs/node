// Flags: --expose-internals
'use strict';

const common = require('../common');
common.skipIfInspectorDisabled();

const assert = require('node:assert/strict');
const { writeFileSync } = require('node:fs');
const { join } = require('node:path');
const { pathToFileURL } = require('node:url');
const { TestCoverage } = require('internal/test_runner/coverage');
const tmpdir = require('../common/tmpdir');

tmpdir.refresh();
const filename = join(tmpdir.path, 'covered.js');
writeFileSync(filename, 'if (true) {\n  42;\n}\n');

const coverage = new TestCoverage(tmpdir.path, undefined, { cwd: tmpdir.path });
const url = pathToFileURL(filename).href;

function writeCoverage(id, count) {
  writeFileSync(join(tmpdir.path, `coverage-${id}-1700000000000-0.json`), JSON.stringify({
    result: [{
      url,
      functions: [{
        functionName: '',
        isBlockCoverage: true,
        ranges: [
          { startOffset: 0, endOffset: 20, count: 1 },
          { startOffset: 10, endOffset: 18, count },
        ],
      }],
    }],
  }));
}

// V8's inspector encodes the unsigned 0x80000000 count as a signed integer.
writeCoverage(1, -0x80000000);
writeCoverage(2, 2);

const [{ functions: [{ ranges }] }] = coverage.getCoverageFromDirectory();
assert.strictEqual(ranges[0].count, 2);
assert.strictEqual(ranges[1].count, 0x80000002);

const { files: [file] } = coverage.summary();
assert.strictEqual(file.coveredLineCount, file.totalLineCount);
