// Flags: --experimental-yaml
'use strict';

// Tests what node:formats/yaml adds on top of the igname parser: the
// JavaScript values, mapping keys, aliases, tags, documents, input types and
// errors. The YAML syntax itself is covered by the tests of igname.

const common = require('../common');
const assert = require('node:assert');
const { parse } = require('node:formats/yaml');

common.expectWarning('ExperimentalWarning', 'YAML is an experimental feature and might change at any time');

// Scalars of the core schema become JavaScript values.
assert.deepStrictEqual(parse(`
nothing: ~
empty:
yes: true
no: FALSE
int: -42
hex: 0x1F
octal: 0o17
float: 1.5e3
inf: -.inf
str: yes
quoted: "0x10"
`), {
  nothing: null,
  empty: null,
  yes: true,
  no: false,
  int: -42,
  hex: 31,
  octal: 15,
  float: 1500,
  inf: -Infinity,
  str: 'yes',
  quoted: '0x10',
});
assert.ok(Number.isNaN(parse('.nan')));
assert.deepStrictEqual(parse('[-0, -0.0, +3, 9223372036854775808]'), [0, -0, 3, 9223372036854775808]);
assert.strictEqual(parse('"\u00e9 \u{1F600}"'), '\u00e9 \u{1F600}');

// Collections.
assert.deepStrictEqual(parse(`
- a
- - nested
  - seq
- key: value
  other: 2
- [1, 2, {x: y}]
- [a: 1, b]
`), [
  'a',
  ['nested', 'seq'],
  { key: 'value', other: 2 },
  [1, 2, { x: 'y' }],
  [{ a: 1 }, 'b'],
]);

// Scalar keys use the string form of their value.
assert.deepStrictEqual(
  parse('{0x1F: a, 1.0: b, True: c, Null: d, 9223372036854775808: e, "quoted": f}'),
  { '31': 'a', '1': 'b', 'true': 'c', 'null': 'd', '9223372036854776000': 'e', 'quoted': 'f' });

// Collection keys become their JSON text.
assert.deepStrictEqual(parse('? [a, b]\n: c\n{x: 1}: d'),
                       { '["a","b"]': 'c', '{"x":1}': 'd' });
// Numbers that JSON has no text for stay distinct from null and from strings.
assert.deepStrictEqual(
  parse('? [.nan]\n: a\n? [~]\n: b\n? [.inf, -.inf, "NaN"]\n: c\n? {k: .nan}\n: d'),
  { '[NaN]': 'a', '[null]': 'b', '[Infinity,-Infinity,"NaN"]': 'c', '{"k":NaN}': 'd' });
assert.throws(() => parse('? [.nan]\n: a\n? [.NaN]\n: b'),
              { code: 'ERR_INVALID_YAML', message: /Duplicate mapping key "\[NaN\]" \(line 3, column 3\)/ });

// A collection key is bounded, so aliases cannot blow it up.
{
  let yaml = 'a0: &a0 [x, x, x, x, x, x, x, x, x, x]\n';
  for (let i = 1; i < 12; i++) {
    const prev = `*a${i - 1}`;
    yaml += `a${i}: &a${i} [${Array(10).fill(prev).join(', ')}]\n`;
  }
  assert.throws(() => parse(`${yaml}? *a11\n: 1\n`), {
    code: 'ERR_INVALID_YAML',
    message: /A collection key must not exceed 1024 characters \(line 13, column \d+\)/,
  });
  assert.strictEqual(parse(yaml).a11.length, 10);
  // A key that contains itself.
  assert.throws(() => parse('? &a [*a]\n: 1'), {
    code: 'ERR_INVALID_YAML',
    message: /A collection key must not exceed 1024 characters/,
  });
}

// Duplicate keys throw, in mappings of any size.
assert.throws(() => parse('a: 1\na: 2'),
              { code: 'ERR_INVALID_YAML', message: /Duplicate mapping key "a" \(line 2, column 1\)/ });
assert.throws(() => parse('{1: a, 0x1: b}'),
              { code: 'ERR_INVALID_YAML', message: /Duplicate mapping key "1"/ });
assert.throws(() => parse('"50%s %d": 1\n"50%s %d": 2'),
              { code: 'ERR_INVALID_YAML', message: /Duplicate mapping key "50%s %d" \(line 2, column 1\)/ });
assert.throws(() => parse('[a]: 1\n[a]: 2'),
              { code: 'ERR_INVALID_YAML', message: /Duplicate mapping key "\["a"\]"/ });
{
  let yaml = '';
  for (let i = 0; i < 100; i++) yaml += `key${i}: ${i}\n`;
  const value = parse(yaml);
  assert.strictEqual(Object.keys(value).length, 100);
  assert.strictEqual(value.key99, 99);
  for (const key of ['key0', 'key16', 'key99']) {
    assert.throws(() => parse(`${yaml}${key}: again\n`), {
      code: 'ERR_INVALID_YAML',
      message: new RegExp(`Duplicate mapping key "${key}" \\(line 101, column 1\\)`),
    });
  }
  // A mapping inside a large mapping has its own keys.
  assert.deepStrictEqual(parse(`${yaml}nested: {key0: 1, key1: 2}\n`).nested, { key0: 1, key1: 2 });
}

// Prototype keys are own properties, as with JSON.parse().
{
  const value = parse('__proto__: 1\nconstructor: 2\n');
  assert.strictEqual(Object.getPrototypeOf(value), Object.prototype);
  assert.deepStrictEqual(Object.keys(value), ['__proto__', 'constructor']);
  assert.strictEqual(Object.getOwnPropertyDescriptor(value, '__proto__').value, 1);
  const anchored = parse('&a\n__proto__: 1\nself: *a\n');
  assert.strictEqual(Object.getPrototypeOf(anchored), Object.prototype);
  assert.strictEqual(Object.getOwnPropertyDescriptor(anchored, '__proto__').value, 1);
}

// Properties inherited from Object.prototype do not affect mappings.
{
  Object.defineProperty(Object.prototype, 'setter', {
    __proto__: null,
    get: common.mustNotCall(),
    set: common.mustNotCall(),
    configurable: true,
  });
  Object.defineProperty(Object.prototype, 'readonly', {
    __proto__: null,
    value: 'inherited',
    writable: false,
    configurable: true,
  });
  try {
    const value = parse('setter: 1\nreadonly: 2\n{a: 1, setter: 2}: 3\n');
    assert.strictEqual(Object.getPrototypeOf(value), Object.prototype);
    assert.deepStrictEqual(Object.keys(value), ['setter', 'readonly', '{"a":1,"setter":2}']);
    assert.strictEqual(value.setter, 1);
    assert.strictEqual(value.readonly, 2);
    const anchored = parse('&a\nsetter: 1\nreadonly: 2\n');
    assert.deepStrictEqual(Object.keys(anchored), ['setter', 'readonly']);
    assert.strictEqual(anchored.readonly, 2);
    assert.throws(() => parse('readonly: 1\nreadonly: 2\n'), { code: 'ERR_INVALID_YAML' });
  } finally {
    delete Object.prototype.setter;
    delete Object.prototype.readonly;
  }
}

// Aliases refer to the same value, also from inside the collection.
{
  const value = parse(`
base: &base
  name: base
copy: *base
list: &list
  - *base
  - *list
`);
  assert.strictEqual(value.copy, value.base);
  assert.strictEqual(value.list[0], value.base);
  assert.strictEqual(value.list[1], value.list);
  assert.strictEqual(value.list.length, 2);

  const flow = parse('&a [*a, {b: *a}]');
  assert.strictEqual(flow[0], flow);
  assert.strictEqual(flow[1].b, flow);
  const map = parse('&a {k: *a, n: 1}');
  assert.strictEqual(map.k, map);
  assert.deepStrictEqual(Object.keys(map), ['k', 'n']);

  // Anchors on scalars and on keys, and aliases as keys.
  assert.deepStrictEqual(parse('- &x 1\n- *x'), [1, 1]);
  assert.deepStrictEqual(parse('&k key: 1\nother: *k'), { key: 1, other: 'key' });
  assert.deepStrictEqual(parse('- &n 7\n- &s [a]\n- {*n : x, *s : y}')[2], { '7': 'x', '["a"]': 'y' });
  // A later anchor of the same name replaces the earlier one.
  assert.deepStrictEqual(parse('- &x 1\n- &x 2\n- *x'), [1, 2, 2]);
}
assert.throws(() => parse('*missing'),
              { code: 'ERR_INVALID_YAML', message: /Unknown anchor "missing" \(line 1, column 1\)/ });

// Tags of the core schema are applied, other tags leave scalars as strings.
assert.deepStrictEqual(
  parse('[!!str 123, !!int "42", !!int 0x1f, !!float 1, !!float .inf, !!null ~, !!bool True]'),
  ['123', 42, 31, 1, Infinity, null, true]);
assert.deepStrictEqual(parse('[!custom 12, !!binary abc, ! 5]'), ['12', 'abc', '5']);
assert.strictEqual(parse('%TAG !e! tag:yaml.org,2002:\n--- !e!int "7"'), 7);
assert.deepStrictEqual(parse('[!!seq [1], !!map {a: 1}, !custom [2], !custom {b: 2}]'),
                       [[1], { a: 1 }, [2], { b: 2 }]);
const invalidTags = [
  ['!!int abc', /"abc" is not an integer \(line 1, column 1\)/],
  ['!!int 1.0', /"1\.0" is not an integer/],
  ['!!float abc', /"abc" is not a float/],
  ['!!bool yes', /"yes" is not a boolean/],
  ['!!null x', /"x" is not null/],
  ['!!map 1', /Tag tag:yaml\.org,2002:map cannot be applied to a scalar/],
  ['!!seq 1', /Tag tag:yaml\.org,2002:seq cannot be applied to a scalar/],
  ['!!seq {}', /Tag tag:yaml\.org,2002:seq cannot be applied to a mapping/],
  ['!!int {a: 1}', /Tag tag:yaml\.org,2002:int cannot be applied to a mapping/],
  ['!!map [a]', /Tag tag:yaml\.org,2002:map cannot be applied to a sequence/],
  ['!!str [a]', /Tag tag:yaml\.org,2002:str cannot be applied to a sequence/],
];
for (const [input, message] of invalidTags) {
  assert.throws(() => parse(input), { code: 'ERR_INVALID_YAML', name: 'SyntaxError', message }, input);
  assert.strictEqual(parse(input, { throwIfInvalid: false }), undefined);
}

// Documents: none is null, one is its value, more than one is invalid.
assert.strictEqual(parse(''), null);
assert.strictEqual(parse('# only a comment\n'), null);
assert.strictEqual(parse('---\n'), null);
assert.strictEqual(parse('--- text\n...\n'), 'text');
assert.strictEqual(parse('--- text\n...\n# comment\n'), 'text');
for (const [input, position] of [
  ['a: 1\n---\n- 2\n', 'line 3, column 1'],
  ['--- 1\n--- 2\n', 'line 2, column 5'],
  ['a\n--- {b: 1}', 'line 2, column 5'],
  ['a: &x 1\n---\nb: *x', 'line 3, column 1'],
  ['--- &x 1\n--- *x', 'line 2, column 5'],
  ['a\n...\nb', 'line 3, column 1'],
  ['a\n---\n', 'line 3, column 1'],
  ['---\n---\n', 'line 3, column 1'],
]) {
  assert.throws(() => parse(input), {
    code: 'ERR_INVALID_YAML',
    name: 'SyntaxError',
    message: `The input holds more than one document (${position})`,
  });
  assert.strictEqual(parse(input, { throwIfInvalid: false }), undefined);
}

// Binary input is read as UTF-8.
assert.deepStrictEqual(parse(Buffer.from('caf\u00e9: 1')), { 'caf\u00e9': 1 });
assert.deepStrictEqual(parse(new TextEncoder().encode('[1]').buffer), [1]);
{
  const bytes = new TextEncoder().encode('xx[2]yy');
  assert.deepStrictEqual(parse(new Uint8Array(bytes.buffer, 2, 3)), [2]);
  assert.deepStrictEqual(parse(new DataView(bytes.buffer, 2, 3)), [2]);
  const shared = new SharedArrayBuffer(3);
  new Uint8Array(shared).set(bytes.subarray(2, 5));
  assert.deepStrictEqual(parse(shared), [2]);
  assert.deepStrictEqual(parse(new Uint8Array(shared)), [2]);
}
assert.strictEqual(parse('\uFEFFbom'), 'bom');
assert.strictEqual(parse(Buffer.from('\uFEFFbom')), 'bom');
assert.strictEqual(parse(Buffer.alloc(0)), null);
assert.strictEqual(parse(new ArrayBuffer(0)), null);

// Binary input that is not UTF-8 is invalid, including other encodings.
for (const bytes of [
  [0x61, 0x3a, 0x20, 0xff],
  [0x61, 0x3a, 0x20, 0xc3, 0x28],
  [0x61, 0x3a, 0x20, 0xed, 0xa0, 0x80],
  [0xff, 0xfe, 0x61, 0x62],
  [0xfe, 0xff, 0x61, 0x62],
]) {
  assert.throws(() => parse(Buffer.from(bytes)), {
    code: 'ERR_INVALID_YAML',
    name: 'SyntaxError',
    message: /^invalid UTF-8 \(line 1, column \d+\)$/,
  });
  assert.strictEqual(parse(new Uint8Array(bytes), { throwIfInvalid: false }), undefined);
}

// Arguments.
for (const input of [1, null, undefined, {}, [], Symbol('x')]) {
  assert.throws(() => parse(input), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => parse(input, { throwIfInvalid: false }), { code: 'ERR_INVALID_ARG_TYPE' });
}
for (const options of [null, 1, { throwIfInvalid: 'no' }]) {
  assert.throws(() => parse('a: 1', options), { code: 'ERR_INVALID_ARG_TYPE' });
}

// Invalid YAML throws a SyntaxError with the position, or yields undefined
// without throwIfInvalid.
for (const input of ['a: [1, 2', '"open', 'a: 1\n b: 2', '%YAML 2.0\n---\na', 'a:\n\tb: 1']) {
  assert.throws(() => parse(input), {
    code: 'ERR_INVALID_YAML',
    name: 'SyntaxError',
    message: / \(line \d+, column \d+\)$/,
  }, input);
  assert.strictEqual(parse(input, { throwIfInvalid: false }), undefined);
}
assert.throws(() => parse('a: 1\nb: [1, 2'), { message: /\(line 2, column 9\)$/ });

// Columns count characters, not bytes or UTF-16 code units.
for (const [input, position] of [
  ['{a: 1, a: 2}', 'line 1, column 8'],
  ['{\u00e9: 1, \u00e9: 2}', 'line 1, column 8'],
  ['{\u00e9\u00e9\u00e9: 1, \u00e9\u00e9\u00e9: 2}', 'line 1, column 10'],
  ['[\u00e9\u00e9\u00e9, !!int a]', 'line 1, column 7'],
  ['\uFEFF{\u00e9: 1, \u00e9: 2}', 'line 1, column 8'],
  ['x: 1\r\n\u00e9: [\u{1F600}, *nope]', 'line 2, column 8'],
  ['a: 1\rb: 2\r\u20ac\u20ac: !!int z', 'line 3, column 5'],
  ['a: 1\n\u00e9\u00e9: [\u00e9, a\x7Fb]', 'line 2, column 9'],
  ['\u00e9\u00e9: [1', 'line 1, column 7'],
]) {
  for (const value of [input, Buffer.from(input)]) {
    assert.throws(() => parse(value), { message: new RegExp(` \\(${position}\\)$`) }, input);
  }
}
assert.strictEqual(parse('a: 1\na: 2', { throwIfInvalid: false }), undefined);
assert.deepStrictEqual(parse('a: 1', { throwIfInvalid: false }), { a: 1 });
assert.strictEqual(parse('', { throwIfInvalid: false }), null);
assert.deepStrictEqual(parse('--- [1, 2]', { throwIfInvalid: true }), [1, 2]);

// A NUL is rejected, and never makes the input read as UTF-16 or UTF-32.
for (const input of ['a\0b\0', 'a\0', '\0a', 'a\0\0\0b\0\0\0', '\0\0\0a', '"a\0b"', 'k: v\n# \0']) {
  for (const value of [input, Buffer.from(input)]) {
    assert.throws(() => parse(value), {
      code: 'ERR_INVALID_YAML',
      name: 'SyntaxError',
      message: /Character U\+0 is not allowed in YAML \(line \d+, column \d+\)/,
    });
    assert.strictEqual(parse(value, { throwIfInvalid: false }), undefined);
  }
}
assert.throws(() => parse('\u00e9: 1\r\nab\0'), { message: /\(line 2, column 3\)$/ });
assert.strictEqual(parse('"\\0"'), '\0');

// Raw C0 control characters are rejected everywhere.
for (const c of ['\x01', '\x07', '\x1f']) {
  for (const input of [`"a${c}b"`, `a${c}b`, `# ${c}`]) {
    assert.throws(() => parse(input), { code: 'ERR_INVALID_YAML', name: 'SyntaxError' });
  }
}

// DEL, the C1 control characters and the non-characters are not printable:
// they are rejected in plain and block scalars and accepted in quoted ones.
for (const [c, hex] of [['\x7f', '7f'], ['\x80', '80'], ['\x9f', '9f'], ['\ufffe', 'fffe'], ['\uffff', 'ffff']]) {
  const expected = {
    code: 'ERR_INVALID_YAML',
    name: 'SyntaxError',
    message: new RegExp(`Character U\\+${hex} is not allowed in YAML \\(line \\d+, column \\d+\\)`),
  };
  for (const input of [`a${c}b`, `k: a${c}b`, `a${c}b: 1`, `[a${c}b]`, `|\n a${c}b`, `>\n a${c}b`, `caf\u00e9${c}`]) {
    assert.throws(() => parse(input), expected);
    assert.strictEqual(parse(input, { throwIfInvalid: false }), undefined);
  }
  assert.strictEqual(parse(`"a${c}b"`), `a${c}b`);
  assert.strictEqual(parse(`'a${c}b'`), `a${c}b`);
}
// NEL, the other characters above U+009F and escapes are accepted.
assert.strictEqual(parse('a\u0085b \u00a0\u00e9\ufffd\u{1F600}'), 'a\u0085b \u00a0\u00e9\ufffd\u{1F600}');
assert.strictEqual(parse('"\\x7f\\x9f\\uFFFE"'), '\x7f\x9f\ufffe');

// Lone surrogates of a string input are reported with their position.
assert.strictEqual(parse('"\ud83d\ude00"'), '\ud83d\ude00');
for (const lone of ['\ud83d', '\ude00', '\ude00\ud83d', '\ud83d\ud83d']) {
  assert.throws(() => parse(`"${lone}"`),
                { code: 'ERR_INVALID_YAML', message: /Character U\+d(83d|e00) is not allowed in YAML/ });
}
assert.throws(() => parse('a: "\u{1F600}"\r\nb: "\ud83d"'),
              { code: 'ERR_INVALID_YAML', message: /Character U\+d83d is not allowed in YAML \(line 2, column 5\)/ });
assert.throws(() => parse('a\rb\n\ude00'),
              { code: 'ERR_INVALID_YAML', message: /Character U\+de00 is not allowed in YAML \(line 3, column 1\)/ });
assert.throws(() => parse('\uFEFFa\ud800'),
              { code: 'ERR_INVALID_YAML', message: /Character U\+d800 is not allowed in YAML \(line 1, column 2\)/ });
assert.strictEqual(parse('"\ud83d"', { throwIfInvalid: false }), undefined);

// Deep nesting is bounded.
assert.throws(() => parse('['.repeat(1001) + ']'.repeat(1001)),
              { code: 'ERR_INVALID_YAML', message: /Nesting deeper than 1000 levels/ });
assert.ok(Array.isArray(parse('['.repeat(1000) + ']'.repeat(1000))));
assert.strictEqual(parse('['.repeat(1001) + ']'.repeat(1001), { throwIfInvalid: false }), undefined);
