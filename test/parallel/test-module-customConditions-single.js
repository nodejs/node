'use strict';

// Flags: -C additional

require('../common');
const assert = require('node:assert');
const { customConditions } = require('module');

assert.deepStrictEqual(customConditions, ['additional']);
assert.ok(Object.isFrozen(customConditions));
