'use strict';

// Compares node:formats/jsonc parse() with JSON.parse(). With input=json both
// parse the same text, which measures the cost of stripping. The jsonc inputs
// have comments and trailing commas, so only parse() can read them:
// jsonc-sparse is like a hand-written config file, with a comment every few
// lines and an occasional trailing comma, and jsonc-dense is the worst case,
// with a comment on every line and a trailing comma wherever one can go.

const common = require('../common.js');
const assert = require('node:assert');

const bench = common.createBenchmark(main, {
  method: ['JSON.parse', 'formats/jsonc'],
  input: ['json', 'jsonc-sparse', 'jsonc-dense'],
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

// Returns whether a trailing comma can follow lines[i].
function canAddComma(lines, i) {
  const next = lines[i + 1]?.trimStart();
  return (next?.startsWith('}') || next?.startsWith(']')) &&
    !/[[{]$/.test(lines[i]);
}

// Adds a comment to every line, and a trailing comma wherever one can go.
function toDenseJSONC(text) {
  const lines = text.split('\n');
  for (let i = 0; i < lines.length; i++) {
    if (canAddComma(lines, i)) lines[i] += ',';
    if (i % 2 === 0) {
      lines[i] += ' // Line comment.';
    } else {
      lines[i] = `/* Block comment. */ ${lines[i]}`;
    }
  }
  return lines.join('\n');
}

// Adds a header comment, a comment line before every 16th line, a block
// comment after every 50th line, and a trailing comma to one in eight of the
// places where one can go.
function toSparseJSONC(text) {
  const lines = text.split('\n');
  const out = ['/*', ' * Settings for the services.', ' */'];
  let commas = 0;
  for (let i = 0; i < lines.length; i++) {
    let line = lines[i];
    if (i % 16 === 8) {
      out.push(`${line.match(/^ */)[0]}// The next setting is described here.`);
    }
    if (canAddComma(lines, i) && commas++ % 8 === 0) line += ',';
    if (i % 50 === 25) line += ' /* See the documentation. */';
    out.push(line);
  }
  return out.join('\n');
}

function main({ method, input, chars, size, n }) {
  const data = makeData(records[size], chars);
  let text = JSON.stringify(data, null, 2);
  if (input === 'jsonc-dense') text = toDenseJSONC(text);
  if (input === 'jsonc-sparse') text = toSparseJSONC(text);

  let parse = JSON.parse;
  if (method === 'formats/jsonc') parse = require('node:formats/jsonc').parse;
  assert.deepStrictEqual(parse(text), data);

  let result;
  bench.start();
  for (let i = 0; i < n; i++) result = parse(text);
  bench.end(n);
  assert.strictEqual(result.version, 1);
}
