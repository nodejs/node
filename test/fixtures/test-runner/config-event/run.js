'use strict';
// Calls run() with the options supplied as a JavaScript expression, to allow
// values that cannot be represented as JSON.
const { run } = require('node:test');
const { runInThisContext } = require('node:vm');

const options = runInThisContext(`(${process.argv[2]})`);

import('./reporter.mjs').then(({ default: reporter }) => {
  run(options).compose(reporter).pipe(process.stdout);
});
