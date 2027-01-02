'use strict';

// Refs: https://github.com/nodejs/node/issues/51715
// Changing the message of an error after passing it to `stream.destroy()`
// should be reflected when the error is printed.

const common = require('../common');
const assert = require('assert');
const { Writable } = require('stream');
const { inspect } = require('util');

const error = new Error('This failed');
const stream = new Writable();
stream.on('error', common.mustCall());
stream.destroy(error);
error.message = `Additional info: ${error.message}`;
assert.match(inspect(error), /Additional info: This failed/);
