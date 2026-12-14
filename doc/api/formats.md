# Formats

<!--introduced_in=REPLACEME-->

The `node:formats/*` modules read and write data interchange formats as
JavaScript values. Each format has its own module, and each module is
documented in its own section with its own stability index.

The modules are only available under the `node:` scheme.

| Module               | Format                     |
| -------------------- | -------------------------- |
| `node:formats/jsonc` | JSON with comments (JSONC) |
| `node:formats/yaml`  | [YAML 1.2][]               |

## JSONC

<!-- YAML
added: REPLACEME
-->

> Stability: 1.0 - Early development

<!-- source_link=lib/formats/jsonc.js -->

The `node:formats/jsonc` module parses JSON that can contain comments and
trailing commas, as commonly used for configuration files. Enable it with
[`--experimental-jsonc`][]:

```mjs
import jsonc from 'node:formats/jsonc';
```

```cjs
const jsonc = require('node:formats/jsonc');
```

Loading the module emits an `ExperimentalWarning`.

### `jsonc.parse(text[, reviver])`

<!-- YAML
added: REPLACEME
-->

* `text` {string} The text to parse.
* `reviver` {Function} As for [`JSON.parse()`][].
* Returns: {any}

Removes `//` line comments, `/* */` block comments and trailing commas from
`text`, then parses the result as [`JSON.parse()`][] does. Comment
markers inside strings are not comments. A trailing comma is a comma that
follows a value and precedes a closing `]` or `}`, possibly with whitespace
or comments in between.

Removed characters are replaced with spaces, and newlines in block comments
are kept, so the positions reported in a `SyntaxError` and the source text
passed to `reviver` match the original `text`. Everything else, including how
`text` is converted to a string and which errors are thrown, is the same as
for [`JSON.parse()`][]. An unterminated block comment throws a `SyntaxError`.

```mjs
import jsonc from 'node:formats/jsonc';

const config = jsonc.parse(`
// Server settings.
{
  "port": 8080,
  /* "host": "0.0.0.0", */
  "tls": true,
}
`);
console.log(config);
// { port: 8080, tls: true }
```

## YAML

<!-- YAML
added: REPLACEME
-->

> Stability: 1.0 - Early development

<!-- source_link=lib/formats/yaml.js -->

The `node:formats/yaml` module parses [YAML 1.2][] into JavaScript values and
serializes values as YAML. Enable it with [`--experimental-yaml`][]:

```mjs
import yaml from 'node:formats/yaml';
```

```cjs
const yaml = require('node:formats/yaml');
```

Loading the module emits an `ExperimentalWarning`.

### `yaml.parse(input[, options])`

<!-- YAML
added: REPLACEME
-->

* `input` {string|ArrayBuffer|SharedArrayBuffer|TypedArray|DataView} The YAML
  text. Binary input must be UTF-8.
* `options` {Object}
  * `throwIfInvalid` {boolean} Whether invalid YAML throws. When `false`,
    `parse()` returns `undefined` instead. **Default:** `true`.
* Returns: {any} The value of the document. An `input` without a document
  yields `null`.

`parse()` uses the YAML 1.2 [core schema][]. Plain scalars resolve to null,
booleans, numbers or strings. For example, `yes` and `no` are strings. Quoted
and block scalars are strings unless a tag changes their type, as in
`!!int "42"`. Mappings become plain objects and sequences become arrays, as
with [`JSON.parse()`][].

Documents are read with YAML 1.2 rules whether or not they carry a `%YAML`
directive. A `%YAML 1.1` directive is accepted, as the specification requires,
and the document is still read as YAML 1.2: there is no YAML 1.1 compatibility
mode, so `no` and `0777` are a string and the decimal number 777. A `%YAML`
directive with a major version other than 1 throws.

```mjs
import yaml from 'node:formats/yaml';

const config = yaml.parse(`
name: app
ports:
  - 8080
  - 8443
tls: true
`);
console.log(config);
// { name: 'app', ports: [ 8080, 8443 ], tls: true }

console.log(yaml.parse('--- [1, 2]'));
// [ 1, 2 ]
```

Aliases to a collection refer to the same object. A collection may contain an
alias to itself, so the result can contain cycles.

The parser applies the core tags `!!str`, `!!int`, `!!float`, `!!bool`,
`!!null`, `!!map` and `!!seq`. A tag must match its value: `!!int abc` throws
an error. Other tags leave collections unchanged and make scalars strings.
For example, `!custom 123` becomes `'123'`.

Mapping keys become property names. Scalar keys use their string form, so
`null`, `true` and `1` become `'null'`, `'true'` and `'1'`. Collection keys use
their JSON text, with `NaN`, `Infinity` and `-Infinity` for the numbers JSON
cannot represent, and are limited to 1024 characters. Duplicate keys throw.

`parse()` reads at most one document: an `input` with more than one, such as
`'a\n---\nb'`, is invalid.

Invalid YAML throws an [`ERR_INVALID_YAML`][] `SyntaxError` with the line and
column, counted in characters. The parser rejects nesting deeper than 1000
levels, lone surrogates in a string input, binary input that is not valid
UTF-8, and C0 control characters other than tab and line breaks.
DEL, the C1 control characters other than NEL, U+FFFE and U+FFFF are accepted
only in quoted scalars.

With `throwIfInvalid: false` the parser returns `undefined` instead of
building an error. A document never has the value `undefined`, so the result
is unambiguous.

```mjs
import yaml from 'node:formats/yaml';

console.log(yaml.parse('a: [1, 2', { throwIfInvalid: false }));
// undefined
```

### `yaml.stringify(value[, options])`

<!-- YAML
added: REPLACEME
-->

* `value` {any} The value to serialize.
* `options` {Object}
  * `replacer` {Function|Array} A function that transforms each value before
    it is written, or an array of the property names to include, with the
    meaning they have in [`JSON.stringify()`][].
  * `space` {number|string} The indentation of block style. A number is the
    count of spaces per level, a string of spaces is used as is; at most 9
    spaces are used. With `0` or an empty string, the document is written in
    flow style on one line. **Default:** `2`.
* Returns: {string|undefined} The YAML document, or `undefined` when `value`
  has no representation.

`stringify()` writes a value as a YAML 1.2 document that [`yaml.parse()`][]
reads back. It visits the value as [`JSON.stringify()`][] does: `toJSON()`
methods are called, the `replacer` is applied, boxed primitives are unwrapped,
and `undefined`, functions and symbols are left out of mappings and become
`null` in sequences. A `BigInt` throws an error. Unlike JSON, `Infinity` and
`NaN` are written as `.inf` and `.nan`, and an object that is reached more than
once is written once, with an anchor, and as an alias afterwards, so a value
with cycles can be serialized.

If a value is still a `JSON.rawJSON()` object after the replacer runs,
`stringify()` throws an [`ERR_INVALID_ARG_VALUE`][] error.

```mjs
import yaml from 'node:formats/yaml';

const config = { name: 'app', ports: [8080, 8443], tls: true };

console.log(yaml.stringify(config));
// name: app
// ports:
//   - 8080
//   - 8443
// tls: true

console.log(yaml.stringify(config, { space: 0 }));
// {name: app, ports: [8080, 8443], tls: true}

console.log(yaml.stringify(config, { replacer: ['name', 'tls'] }));
// name: app
// tls: true
```

Strings are written without quotes when a parser would read them back
unchanged. A string that would resolve to another type, such as `'true'` or
`'1.5'`, that is empty or holds characters with a meaning in YAML, is quoted. A
string with several lines can be written as a literal block scalar in block
style. The output of block style ends with a line break; the output of flow
style does not.

```mjs
import yaml from 'node:formats/yaml';

console.log(yaml.stringify({ version: '1.0', script: 'npm ci\nnpm test\n' }));
// version: '1.0'
// script: |
//   npm ci
//   npm test
```

Shared objects become anchors and aliases:

```mjs
import yaml from 'node:formats/yaml';

const defaults = { retries: 3 };
console.log(yaml.stringify({ web: defaults, worker: defaults }));
// web: &1
//   retries: 3
// worker: *1
```

A string or a property name with a lone surrogate, and a value nested deeper
than 1000 levels, throw an error: [`yaml.parse()`][] could not read them back.

[YAML 1.2]: https://yaml.org/spec/1.2.2/
[`--experimental-jsonc`]: cli.md#--experimental-jsonc
[`--experimental-yaml`]: cli.md#--experimental-yaml
[`ERR_INVALID_ARG_VALUE`]: errors.md#err_invalid_arg_value
[`ERR_INVALID_YAML`]: errors.md#err_invalid_yaml
[`JSON.parse()`]: https://developer.mozilla.org/en-US/docs/Web/JavaScript/Reference/Global_Objects/JSON/parse
[`JSON.stringify()`]: https://developer.mozilla.org/en-US/docs/Web/JavaScript/Reference/Global_Objects/JSON/stringify
[`yaml.parse()`]: #yamlparseinput-options
[core schema]: https://yaml.org/spec/1.2.2/#103-core-schema
