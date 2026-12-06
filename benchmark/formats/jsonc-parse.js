'use strict';

// Compares node:formats/jsonc parse() with JSON.parse(). With input=json both
// parse the same text, which measures the cost of stripping. With input=jsonc
// the text has comments and trailing commas, so only parse() can read it.

const common = require('../common.js');
const assert = require('node:assert');

const bench = common.createBenchmark(main, {
  method: ['JSON.parse', 'formats/jsonc'],
  input: ['json', 'jsonc'],
  chars: ['ascii', 'two-byte'],
  size: ['small', 'large'],
  n: [1e3],
}, {
  flags: ['--experimental-jsonc', '--no-warnings'],
  combinationFilter({ method, input }) {
    return method === 'formats/jsonc' || input === 'json';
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

// Adds a comment to every line, and a comma to every line that ends a value
// right before a closing bracket.
function toJSONC(text) {
  const lines = text.split('\n');
  for (let i = 0; i < lines.length; i++) {
    const next = lines[i + 1]?.trimStart();
    if ((next?.startsWith('}') || next?.startsWith(']')) &&
        !/[[{]$/.test(lines[i])) {
      lines[i] += ',';
    }
    if (i % 2 === 0) {
      lines[i] += ' // Line comment.';
    } else {
      lines[i] = `/* Block comment. */ ${lines[i]}`;
    }
  }
  return lines.join('\n');
}

function main({ method, input, chars, size, n }) {
  const data = makeData(records[size], chars);
  let text = JSON.stringify(data, null, 2);
  if (input === 'jsonc') text = toJSONC(text);

  let parse = JSON.parse;
  if (method === 'formats/jsonc') parse = require('node:formats/jsonc').parse;
  assert.deepStrictEqual(parse(text), data);

  let result;
  bench.start();
  for (let i = 0; i < n; i++) result = parse(text);
  bench.end(n);
  assert.strictEqual(result.version, 1);
}
