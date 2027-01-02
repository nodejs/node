// Flags: --experimental-yaml --expose-internals
'use strict';

const common = require('../common');
if (!common.hasYAML) {
  common.skip('missing YAML');
}
const assert = require('node:assert');
const { test } = require('node:test');
const { internalBinding } = require('internal/test/binding');

const { stringify } = internalBinding('yaml');

// The event codes of lib/formats/yaml.js.
const kSequence = 1;
const kMapping = 2;
const kEndSequence = 5;
const kEndMapping = 6;

test('the binding writes the events', () => {
  assert.strictEqual(stringify([kSequence, 'a', null, true, kEndSequence], 0),
                     '[a, null, true]');
  assert.strictEqual(stringify([kMapping, 'a', 'b', kEndMapping], 2), 'a: b\n');
});

test('the binding rejects events that are not a document', () => {
  const tests = [
    [[kSequence], /^Cannot write YAML: unclosed collection or empty document$/],
    [[kMapping, 'a'],
     /^Cannot write YAML: unclosed collection or empty document$/],
    [[kEndMapping], /^Cannot write YAML: no collection to end$/],
    [[kSequence, kEndSequence, kEndSequence],
     /^Cannot write YAML: no collection to end$/],
  ];
  for (const { 0: events, 1: message } of tests) {
    assert.throws(() => stringify(events, 0), {
      code: 'ERR_INVALID_STATE',
      name: 'Error',
      message,
    });
  }
});

test('the binding rethrows an error thrown while reading the events', () => {
  const events = [kSequence, 'a', kEndSequence];
  Object.defineProperty(events, 1, {
    get() { throw new RangeError('boom'); },
  });
  assert.throws(() => stringify(events, 0), {
    name: 'RangeError',
    message: 'boom',
  });
});
