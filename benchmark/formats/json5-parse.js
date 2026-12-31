'use strict';

// Compares node:formats/json5 parse() with JSON.parse(). With input=json both
// parse the same text, which measures the cost of the JSON5 grammar. The json5
// input is what stringify() writes, with unquoted keys, single-quoted strings
// and trailing commas, and a header comment, so only parse() can read it.

const common = require('../common.js');
const assert = require('node:assert');

const bench = common.createBenchmark(main, {
  method: ['JSON.parse', 'formats/json5'],
  input: ['json', 'json5'],
  chars: ['ascii', 'two-byte'],
  size: ['small', 'large'],
  n: [1e3],
}, {
  flags: ['--experimental-json5', '--no-warnings'],
  combinationFilter({ method, input }) {
    return method === 'formats/json5' || input === 'json';
  },
});

// A config file sized document, and one of about 1 MB.
const records = { small: 8, large: 4000 };

function makeData(count, chars) {
  const name = chars === 'ascii' ? 'service' : 'service-中é';
  const data = { version: 1, services: [] };
  for (let i = 0; i < count; i++) {
    data.services.push({
      name: `${name}-${i}`,
      enabled: i % 2 === 0,
      port: 8000 + i,
      url: `https://example.com/${i}`,
      tags: ['a', 'b', 'c'],
      limits: { cpu: 0.5, memory: 512 },
    });
  }
  return data;
}

function main({ method, input, chars, size, n }) {
  const json5 = require('node:formats/json5');
  const data = makeData(records[size], chars);
  const text = input === 'json' ?
    JSON.stringify(data, null, 2) :
    `// Settings for the services.\n${json5.stringify(data, null, 2)}`;

  const parse = method === 'formats/json5' ? json5.parse : JSON.parse;
  assert.deepStrictEqual(parse(text), data);

  let result;
  bench.start();
  for (let i = 0; i < n; i++) result = parse(text);
  bench.end(n);
  assert.strictEqual(result.version, 1);
}
