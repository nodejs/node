'use strict';
const common = require('../common');
const assert = require('node:assert');
const { findSourceMap, setSourceMapsSupport } = require('node:module');
const path = require('node:path');
const { pathToFileURL } = require('node:url');

// Coverage caches source maps regardless of the support settings.
if (process.env.NODE_V8_COVERAGE) {
  common.skip('NODE_V8_COVERAGE is set');
}

const map = Buffer.from(JSON.stringify({
  version: 3,
  sources: ['original.ts'],
  names: [],
  mappings: 'AAAA',
})).toString('base64');

let counter = 0;
function nextName() {
  return pathToFileURL(path.join(__dirname, `generated-${counter++}.js`)).href;
}

function comments(name, separator = '\n') {
  return `//# sourceURL=${name}${separator}` +
    `//# sourceMappingURL=data:application/json;base64,${map}`;
}

// Source maps of generated code are ignored unless generatedCode is enabled.
for (const options of [undefined, {}, { generatedCode: false }]) {
  setSourceMapsSupport(true, options);
  const name = nextName();
  new Function(`return 1;\n${comments(name)}`);
  (0, eval)(`1;\n${comments(name)}`);
  assert.strictEqual(findSourceMap(name), undefined);
}

setSourceMapsSupport(true, { generatedCode: true });

// Actual comments are honored.
{
  const name = nextName();
  new Function(`return /["']/.test('a');\n${comments(name)}`);
  assert(findSourceMap(name));
}
{
  const name = nextName();
  (0, eval)(`1;\n${comments(name)}`);
  assert(findSourceMap(name));
}
{
  // Direct eval inside a method may use `super`.
  const name = nextName();
  const object = {
    method() {
      return eval(`super.toString;\n${comments(name)}`);
    },
  };
  object.method();
  assert(findSourceMap(name));
}

// Lookalike text inside literals is ignored.
{
  const name = nextName();
  const literal = JSON.stringify(`x ${comments(name, ' ')} y`);
  new Function(`return ${literal};`);
  (0, eval)(`${literal};`);
  assert.strictEqual(findSourceMap(name), undefined);
}
{
  const name = nextName();
  const literal = JSON.stringify(`x\u2028${comments(name, '\u2028')}`);
  new Function(`return ${literal};`);
  assert.strictEqual(findSourceMap(name), undefined);
}
{
  const name = nextName();
  new Function(`return \`\n${comments(name)}\n\`;`);
  assert.strictEqual(findSourceMap(name), undefined);
}
{
  // A real sourceURL comment does not make a literal sourceMappingURL valid.
  const name = nextName();
  const literal = JSON.stringify(
    `//# sourceMappingURL=data:application/json;base64,${map} `);
  new Function(`return ${literal};\n//# sourceURL=${name}`);
  assert.strictEqual(findSourceMap(name), undefined);
}
{
  // A literal after the real comments does not override them.
  const name = nextName();
  const other = nextName();
  new Function(`${comments(name)}\nreturn ${JSON.stringify(comments(other, ' '))};`);
  assert(findSourceMap(name));
  assert.strictEqual(findSourceMap(other), undefined);
}

// Direct eval may contain constructs that are only valid in its caller.
{
  const name = nextName();
  // This Node.js rejects await in direct eval, but the source is still
  // passed to compilation, so its magic comments are read.
  (async function() {
    assert.throws(() => eval(`await 1;\n${comments(name)}`), SyntaxError);
  })().then(common.mustCall());
  assert(findSourceMap(name), 'await in async direct eval');
}
{
  const name = nextName();
  // Created with the Function constructor so that the generator is not
  // strict. This Node.js rejects yield in direct eval.
  const gen = Function('comments', 'name', 'return function* () { return eval("yield 1;\\n" + comments(name)); }');
  assert.throws(() => gen(comments, name)().next(), SyntaxError);
  assert(findSourceMap(name), 'yield in generator direct eval');
}
{
  const name = nextName();
  (function() {
    return eval(`new.target;\n${comments(name)}`);
  })();
  assert(findSourceMap(name), 'new.target in direct eval');
}
{
  const name = nextName();
  class Base {}
  class Derived extends Base {
    // eslint-disable-next-line constructor-super
    constructor() {
      eval(`super();\n${comments(name)}`);
    }
  }
  new Derived();
  assert(findSourceMap(name), 'super() in subclass direct eval');
}

// Block magic comments are honored.
{
  const name = nextName();
  new Function(`return 1;\n/*# sourceURL=${name} */\n` +
    `/*# sourceMappingURL=data:application/json;base64,${map} */`);
  assert(findSourceMap(name), 'block comments');
}

// CRLF line endings.
{
  const name = nextName();
  (0, eval)(`1;\r\n${comments(name, '\r\n')}\r\n`);
  assert(findSourceMap(name), 'CRLF');
}

// The last occurrence of each magic comment wins.
{
  const name = nextName();
  const other = nextName();
  new Function(`${comments(other)}\nreturn 1;\n${comments(name)}`);
  assert(findSourceMap(name), 'last comment wins');
  assert.strictEqual(findSourceMap(other), undefined);
}

// Lookalike text inside a regular expression literal is ignored.
{
  const name = nextName();
  const fake = comments(name, ' ').replace(/\//g, '\\/');
  new Function(`return /${fake}/;`);
  assert.strictEqual(findSourceMap(name), undefined);
}

// HTML-style comments are not magic comments.
{
  const name = nextName();
  new Function(`return 1;\n<!--# sourceURL=${name}\n` +
    `<!--# sourceMappingURL=data:application/json;base64,${map}`);
  assert.strictEqual(findSourceMap(name), undefined);
}

setSourceMapsSupport(false);
