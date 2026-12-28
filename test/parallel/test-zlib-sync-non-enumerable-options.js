'use strict';

// Non-enumerable options must still select the stream path when a synchronous
// call also has a maxOutputLength.
require('../common');
const assert = require('assert');
const zlib = require('zlib');

const input = Buffer.from('hello '.repeat(100));
const dictionary = Buffer.from('hello hello hello');
const compressed = zlib.deflateSync(input, { dictionary });

const opts = { maxOutputLength: input.length };
Object.defineProperty(opts, 'dictionary', { value: dictionary });
assert.deepStrictEqual(zlib.inflateSync(compressed, opts), input);

const info = { __proto__: null, maxOutputLength: input.length };
Object.defineProperty(info, 'info', { value: true });
const { buffer, engine } = zlib.inflateSync(zlib.deflateSync(input), info);
assert.deepStrictEqual(buffer, input);
assert.ok(engine instanceof zlib.Inflate);
