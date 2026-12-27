'use strict';
// Calls run() from within a test file.
const { run, test } = require('node:test');
const { join } = require('node:path');

test('nested', async (t) => {
  const stream = run({ files: [join(__dirname, 'b.test.js')], isolation: 'none' });
  const modes = [];
  stream.on('test:config', ({ mode }) => modes.push(mode));
  await stream.toArray();
  t.assert.deepStrictEqual(modes, ['run']);
});
