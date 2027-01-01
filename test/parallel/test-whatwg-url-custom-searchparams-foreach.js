'use strict';

// Tests below are not from WPT.

require('../common');
const assert = require('assert');

{
  const params = new URLSearchParams();
  assert.throws(() => {
    params.forEach.call(undefined);
  }, {
    code: 'ERR_INVALID_THIS',
    name: 'TypeError',
    message: 'Value of "this" must be of type URLSearchParams'
  });
}

{
  const params = new URLSearchParams('a=1&b=2');
  const receiver = {};
  const entries = [];

  function visit(value, key, list) {
    assert.strictEqual(this, receiver);
    assert.strictEqual(list, params);
    entries.push([key, value]);
  }

  // forEach should invoke the callback without accessing its call property.
  visit.call = null;
  params.forEach(visit, receiver);
  assert.deepStrictEqual(entries, [['a', '1'], ['b', '2']]);
}
