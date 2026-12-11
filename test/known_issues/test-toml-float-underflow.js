'use strict';

// Pomodoro's ParseDouble mistakes decimal underflow without an exponent
// for overflow on the std::from_chars path, returning Infinity instead of 0.

const common = require('../common');
const assert = require('node:assert');

if (!common.hasTOML) {
  assert.fail('TOML support is disabled');
}

const TOML = require('node:formats/toml');

const tiny = `0.${'0'.repeat(350)}1`;
assert.strictEqual(TOML.parse(`a = ${tiny}`).a, 0);
assert.strictEqual(Object.is(TOML.parse(`a = -${tiny}`).a, -0), true);
