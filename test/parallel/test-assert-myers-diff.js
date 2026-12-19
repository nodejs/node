// Flags: --expose-internals
'use strict';

const common = require('../common');
const assert = require('assert');

const { myersDiff } = require('internal/assert/myers_diff');

{
  const arr1 = { length: 2 ** 31 - 1 };
  const arr2 = { length: 2 };
  const max = arr1.length + arr2.length;
  assert.throws(
    () => {
      myersDiff(arr1, arr2);
    },
    common.expectsError({
      code: 'ERR_OUT_OF_RANGE',
      name: 'RangeError',
      message: 'The value of "myersDiff input size" ' +
                'is out of range. It must be < 2^31. ' +
                `Received ${max}`
    })
  );
}

{
  // A full diff of these would need about 800 MiB, so the message shows the
  // beginning of both values instead.
  const actual = Array.from({ length: 5000 }, (_, i) => `a${i}`);
  const expected = Array.from({ length: 5000 }, (_, i) => `b${i}`);
  const firstLines = (sign, values) =>
    `${sign} [\n${values.slice(0, 49).map((value) => `${sign}   '${value}',\n`).join('')}...\n`;
  assert.throws(
    () => assert.deepStrictEqual(actual, expected),
    {
      message: 'Expected values to be strictly deep-equal:\n' +
               '+ actual - expected\n' +
               '... Skipped lines\n' +
               '\n' +
               firstLines('+', actual) +
               firstLines('-', expected)
    }
  );

  // Same for the character diff of long strings when colors are enabled.
  process.env.FORCE_COLOR = '1';
  delete process.env.NODE_DISABLE_COLORS;
  delete process.env.NO_COLOR;
  const actualString = 'a'.repeat(5000);
  const expectedString = 'b'.repeat(5000);
  assert.throws(
    () => assert.strictEqual(actualString, expectedString),
    {
      message: 'Expected values to be strictly equal:\n' +
               '\x1B[32m+ actual\x1B[39m \x1B[31m- expected\x1B[39m\n' +
               '\n' +
               `\x1B[32m+\x1B[39m '${actualString}'\n` +
               `\x1B[31m- \x1B[39m'${expectedString}'\n`
    }
  );
}
