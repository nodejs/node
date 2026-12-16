'use strict';

// Flags: -C additional -C additional2

require('../common');
const assert = require('node:assert');
const { customConditions } = require('module');

assert.deepStrictEqual(customConditions, ['additional', 'additional2']);
assert.ok(Object.isFrozen(customConditions));
