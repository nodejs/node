// Flags: --experimental-json5 --no-warnings
'use strict';

// Runs the JSON5 test suite, a copy of which is in test/fixtures/json5-tests.
// It was taken from
// https://github.com/json5/json5-tests/commit/ceb24d4080137d70833f86c25659c1331b80a387
// and is updated by tools/dep_updaters/update-json5-tests.sh.
//
// The extension of a case gives the expected result:
// - .json: valid JSON, so valid JSON5, with the value JSON.parse() gives.
// - .json5: valid JSON5 and valid ES5, with the value of the text evaluated as
//   an ES5 expression.
// - .js: valid ES5 that JSON5 does not allow, so invalid.
// - .txt: invalid ES5, so invalid.
// An .errorSpec file next to an invalid case gives the position of the error.

require('../common');
const assert = require('node:assert');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const fixtures = require('../common/fixtures');
const json5 = require('node:formats/json5');

const root = fixtures.path('json5-tests');

// Cases with an extension that does not match their content.
const kindOverrides = {
  // `true` followed by a block comment: JSON5, but not JSON.
  'comments/irregular-block-comment.json': 'json5',
};

// Errors that are reported at another position than in the .errorSpec file,
// with the line and column that parse() reports.
const positionOverrides = {
  // The .errorSpec file counts one more column than the text has: the end of
  // the input is after the 65th character.
  'comments/top-level-inline-comment.txt': [1, 66],
  // The .errorSpec file gives the start of the next line. parse() gives the
  // position of the line break, which cannot be in a string.
  'strings/unescaped-multi-line-string.txt': [1, 5],
};

const counts = { json: 0, json5: 0, js: 0, txt: 0 };

for (const dir of fs.readdirSync(root, { withFileTypes: true })) {
  if (!dir.isDirectory()) continue;
  for (const file of fs.readdirSync(path.join(root, dir.name))) {
    const name = `${dir.name}/${file}`;
    const ext = path.extname(file).slice(1);
    const kind = kindOverrides[name] ?? ext;
    if (!(kind in counts)) continue;
    counts[kind]++;
    const text = fs.readFileSync(path.join(root, dir.name, file), 'utf8');

    if (kind === 'json' || kind === 'json5') {
      // The line break ends a trailing line comment.
      const expected = kind === 'json' ?
        JSON.parse(text) :
        vm.runInThisContext(`(${text}\n)`, { filename: name });
      assert.deepStrictEqual(json5.parse(text), expected, name);
      continue;
    }

    let error;
    assert.throws(() => json5.parse(text), (err) => {
      error = err;
      return err.name === 'SyntaxError' && err.code === 'ERR_INVALID_JSON5';
    }, name);

    const specFile = path.join(root, dir.name,
                               `${path.basename(file, path.extname(file))}.errorSpec`);
    if (!fs.existsSync(specFile)) continue;
    const spec = fs.readFileSync(specFile, 'utf8');
    const expected = positionOverrides[name] ?? [
      Number(spec.match(/lineNumber:\s*(\d+)/)[1]),
      Number(spec.match(/columnNumber:\s*(\d+)/)[1]),
    ];
    const [, line, column] = error.message.match(/\(line (\d+), column (\d+)\)$/);
    assert.deepStrictEqual([Number(line), Number(column)], expected,
                           `${name}: ${error.message}`);
  }
}

// Guards against a missing or truncated copy of the suite.
assert.deepStrictEqual(counts, { json: 25, json5: 58, js: 6, txt: 25 });
