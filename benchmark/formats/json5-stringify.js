'use strict';

// Compares node:formats/json5 stringify() with JSON.stringify(), compact and
// indented. The data has only values that both can write.

const common = require('../common.js');
const assert = require('node:assert');

const bench = common.createBenchmark(main, {
  method: ['JSON.stringify', 'formats/json5'],
  space: [0, 2],
  chars: ['ascii', 'two-byte'],
  size: ['small', 'large'],
  n: [1e3],
}, {
  flags: ['--experimental-json5', '--no-warnings'],
});

// A config file sized document, and one of about 1 MB.
const records = { small: 8, large: 4000 };

function makeData(count, chars) {
  const name = chars === 'ascii' ? 'service' : 'service-中é';
  const data = { version: 1, services: [] };
  for (let i = 0; i < count; i++) {
    data.services.push({
      'name': `${name}-${i}`,
      'enabled': i % 2 === 0,
      'port': 8000 + i,
      'url': `https://example.com/${i}`,
      'description': 'It\'s "quoted".',
      'tags': ['a', 'b', 'c'],
      'limits': { 'cpu': 0.5, 'memory-mb': 512 },
    });
  }
  return data;
}

function main({ method, space, chars, size, n }) {
  const json5 = require('node:formats/json5');
  const data = makeData(records[size], chars);
  const stringify =
    method === 'formats/json5' ? json5.stringify : JSON.stringify;
  assert.deepStrictEqual(json5.parse(stringify(data, null, space)), data);

  let length = 0;
  bench.start();
  for (let i = 0; i < n; i++) length += stringify(data, null, space).length;
  bench.end(n);
  assert.ok(length > 0);
}
