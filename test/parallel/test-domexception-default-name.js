'use strict';

require('../common');
const assert = require('assert');

// The options form should use the default name when name is missing or undefined.
for (const options of [{}, { name: undefined }, { cause: 7 }]) {
  const exception = new DOMException('message', options);
  assert.strictEqual(exception.name, 'Error');
  assert.strictEqual(exception.cause, options.cause);
}
