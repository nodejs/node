// Flags: --experimental-toml
'use strict';

const common = require('../common');
const assert = require('node:assert');

common.skipIfTOMLMissing();

const TOML = require('node:formats/toml');

const tiny = `0.${'0'.repeat(350)}1`;
assert.strictEqual(TOML.parse(`a = ${tiny}`).a, 0);
assert.strictEqual(Object.is(TOML.parse(`a = -${tiny}`).a, -0), true);
