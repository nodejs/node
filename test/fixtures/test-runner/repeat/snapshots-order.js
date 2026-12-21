'use strict';
const { test } = require('node:test');

let runs = 0;

test('parent', async (t) => {
  // Declares the same children from one line, in a different order each time.
  const names = runs++ % 2 === 0 ? ['x', 'y'] : ['y', 'x'];
  for (const name of names) {
    await t.test(name, (ct) => ct.assert.snapshot(`value of ${name}`));
  }
});
