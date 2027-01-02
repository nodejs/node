'use strict';

require('../common');
const assert = require('node:assert');
const { customConditions } = require('module');

assert.deepStrictEqual(customConditions, []);
assert.ok(Object.isFrozen(customConditions));
