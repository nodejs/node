'use strict';
const { appendFileSync } = require('node:fs');

// Records an observable body or hook execution in the file named by
// REPEAT_LOG, so that both isolation modes can be checked the same way.
module.exports.log = (entry) => {
  if (process.env.REPEAT_LOG) {
    appendFileSync(process.env.REPEAT_LOG, `${entry}\n`);
  }
};
