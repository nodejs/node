# Formats

<!--introduced_in=REPLACEME-->

The `node:formats/*` modules read data interchange formats into JavaScript
values, and some also write them. Each format has its own module, and each module is documented in its
own section with its own stability index.

The modules are only available under the `node:` scheme.

| Module               | Format                     |
| -------------------- | -------------------------- |
| `node:formats/json5` | [JSON5][]                  |
| `node:formats/jsonc` | JSON with comments (JSONC) |
| `node:formats/toml`  | [TOML v1.1.0][]            |
| `node:formats/yaml`  | [YAML 1.2][]               |

The modules are designed to read data the application trusts, such as its own
configuration files. An application that reads data from another source is
responsible for limiting its size and validating the input.

## JSON5

<!-- YAML
added: REPLACEME
-->

> Stability: 1.0 - Early development

<!-- source_link=lib/formats/json5.js -->

The `node:formats/json5` module reads and writes [JSON5][], a superset of JSON
with comments, unquoted keys, single-quoted strings, trailing commas,
hexadecimal numbers, `Infinity` and `NaN`. Enable it with
[`--experimental-json5`][]:

```mjs
import json5 from 'node:formats/json5';
```

```cjs
const json5 = require('node:formats/json5');
```

Loading the module emits an `ExperimentalWarning`.

### `json5.parse(text[, reviver])`

<!-- YAML
added: REPLACEME
-->

* `text` {string} The text to parse.
* `reviver` {Function} As for [`JSON.parse()`][].
* Returns: {any}

Parses `text` as [JSON5][] version 1.0.0. `text` is converted to a string as
[`JSON.parse()`][] does. Objects are plain objects and arrays are arrays, as
with [`JSON.parse()`][]: when a key repeats, the last value wins, and a
`__proto__` key is an own property.

A `reviver` is called as [`JSON.parse()`][] calls it, except that it does not
receive the source text of primitive values as a third argument.

Unquoted keys follow the ECMAScript 5.1 rules for identifier names. In a
Node.js built without [Intl][] support, every character outside of ASCII that
is not whitespace is accepted in an unquoted key.

```mjs
import json5 from 'node:formats/json5';

const config = json5.parse(`
// Server settings.
{
  port: 0x1F90,
  host: 'localhost',
  timeouts: [.5, 2, Infinity,],
}
`);
console.log(config);
// { port: 8080, host: 'localhost', timeouts: [ 0.5, 2, Infinity ] }
```

Invalid text throws an [`ERR_INVALID_JSON5`][] `SyntaxError` that names the
problem and its line and column, counted in characters. Nesting deeper than
1000 levels is invalid.

### `json5.stringify(value[, replacer[, space]])`

### `json5.stringify(value[, options])`

<!-- YAML
added: REPLACEME
-->

* `value` {any} The value to convert.
* `replacer` {Function|Array} As for [`JSON.stringify()`][].
* `space` {string|number} As for [`JSON.stringify()`][].
* `options` {Object}
  * `replacer` {Function|Array} As for [`JSON.stringify()`][].
  * `space` {string|number} As for [`JSON.stringify()`][].
  * `quote` {string} The quote for every string, `'` or `"`. By default, each
    string uses the quote that needs fewer escapes, and `'` when both need the
    same number.
* Returns: {string|undefined}

Converts `value` to [JSON5][] text. The values are chosen as
[`JSON.stringify()`][] chooses them, with these differences:

* An object's `toJSON5()` method is used in preference to `toJSON()`.
* `NaN`, `Infinity` and `-Infinity` are written as such, instead of `null`.
* Keys that are identifier names are not quoted.
* Strings are quoted as described for the `quote` option. Control characters
  use the escapes `\b`, `\f`, `\n`, `\r`, `\t`, `\v`, `\0` and `\xXX`.
* With `space`, each element of a non-empty object or array is followed by a
  comma, including the last one.

A circular structure throws a `TypeError`. So does a `BigInt` that is not
replaced by a `toJSON5()` or `toJSON()` method or by the `replacer`.

```mjs
import json5 from 'node:formats/json5';

console.log(json5.stringify({ 'port': 8080, 'log-level': 'info', 'ratio': NaN }));
// {port:8080,'log-level':'info',ratio:NaN}

console.log(json5.stringify({ name: "it's", tags: ['a'] }, null, 2));
// {
//   name: "it's",
//   tags: [
//     'a',
//   ],
// }
```

A `replacer` can write `BigInt` values as strings or numbers, without
changing `BigInt.prototype`:

```mjs
import json5 from 'node:formats/json5';

const stats = { files: 12, bytes: 9007199254740993n };

try {
  json5.stringify(stats);
} catch (err) {
  console.log(err.message);
  // Do not know how to serialize a BigInt
}

console.log(json5.stringify(stats, (key, value) =>
  (typeof value === 'bigint' ? value.toString() : value)));
// {files:12,bytes:'9007199254740993'}

// A toJSON5() method is used in preference to toJSON().
const size = {
  bytes: 1536n,
  toJSON5() { return Number(this.bytes); },
};
console.log(json5.stringify({ size }));
// {size:1536}
```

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

## TOML

<!-- source_link=lib/formats/toml.js -->

> Stability: 1.0 - Early development. Enable this API with the
> [`--experimental-toml`][] CLI flag.

The `node:formats/toml` module parses and serializes [TOML v1.1.0][]
documents using the bundled [pomodoro][] library. It is only available when
Node.js is configured with `--with-toml`.

```mjs
import { parse, stringify } from 'node:formats/toml';

const config = parse(`
[server]
host = "localhost"
port = 8080
`);
console.log(config.server.port); // 8080

console.log(stringify({ server: { host: 'example.com', port: 443 } }));
// [server]
// host = "example.com"
// port = 443
```

```cjs
const { parse, stringify } = require('node:formats/toml');
```

### TOML type mapping

| TOML            | JavaScript                                            |
| --------------- | ----------------------------------------------------- |
| String          | {string}                                              |
| Integer         | {number}, or {bigint} when `options.bigint` is `true` |
| Float           | {number}                                              |
| Boolean         | {boolean}                                             |
| Offset datetime | `Temporal.ZonedDateTime` with a fixed-offset zone     |
| Local datetime  | `Temporal.PlainDateTime`                              |
| Local date      | `Temporal.PlainDate`                                  |
| Local time      | `Temporal.PlainTime`                                  |
| Array           | {Array}                                               |
| Table           | {Object}                                              |

Tables are returned as ordinary objects, with keys in document order. Keys
such as `__proto__` are created as own properties and never change the
prototype of the result.

### `toml.parse(input[, options])`

<!-- YAML
added: REPLACEME
-->

* `input` {string|ArrayBuffer|SharedArrayBuffer|TypedArray|DataView} The TOML
  document. Binary input must be UTF-8. A leading byte order mark is ignored.
* `options` {Object}
  * `bigint` {boolean} If `true`, every integer is returned as a {bigint}.
    **Default:** `false`.
* Returns: {Object}

Parses a TOML document. Throws a {SyntaxError} with code `ERR_TOML_PARSE` if
the document is invalid. The error has numeric `line` and `column` properties
pointing at the problem; both are 1-based.

Parsing a document that contains datetimes throws `ERR_INVALID_STATE` if
`Temporal` is not available.

### `toml.stringify(value)`

<!-- YAML
added: REPLACEME
-->

* `value` {Object} The root table.
* Returns: {string}

Serializes `value` as a TOML document. Own enumerable string-keyed properties
are written in sorted key order. Properties whose value is `undefined` are
skipped. Plain values are written first, followed by sub-tables as `[table]`
sections and arrays of objects as `[[array]]` sections.

Values are converted as follows:

* {string}, {boolean} and {number} map to the TOML type of the same name.
  `NaN`, `Infinity` and `-Infinity` become `nan`, `inf` and `-inf`. Integral
  numbers are written as integers, except `-0` which is written as `-0.0`.
* {bigint} values become integers. Values outside the 64-bit signed integer
  range throw `ERR_OUT_OF_RANGE`.
* `Temporal.ZonedDateTime` and `Temporal.Instant` become offset datetimes, and
  `Temporal.PlainDateTime`, `Temporal.PlainDate` and `Temporal.PlainTime` become
  the matching local types. {Date} objects become UTC offset datetimes.
* Arrays become arrays. Plain objects and objects with a `null` prototype
  become tables.

`null`, symbols, functions, `undefined` array elements and other objects throw
`ERR_INVALID_ARG_TYPE`. Circular references, invalid dates and datetimes with
years outside 0000-9999 throw `ERR_INVALID_ARG_VALUE`.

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

[Intl]: intl.md
[JSON5]: https://spec.json5.org/
[TOML v1.1.0]: https://toml.io/en/v1.1.0
[YAML 1.2]: https://yaml.org/spec/1.2.2/
[`--experimental-json5`]: cli.md#--experimental-json5
[`--experimental-jsonc`]: cli.md#--experimental-jsonc
[`--experimental-toml`]: cli.md#--experimental-toml
[`--experimental-yaml`]: cli.md#--experimental-yaml
[`ERR_INVALID_ARG_VALUE`]: errors.md#err_invalid_arg_value
[`ERR_INVALID_JSON5`]: errors.md#err_invalid_json5
[`ERR_INVALID_YAML`]: errors.md#err_invalid_yaml
[`JSON.parse()`]: https://developer.mozilla.org/en-US/docs/Web/JavaScript/Reference/Global_Objects/JSON/parse
[`JSON.stringify()`]: https://developer.mozilla.org/en-US/docs/Web/JavaScript/Reference/Global_Objects/JSON/stringify
[`yaml.parse()`]: #yamlparseinput-options
[core schema]: https://yaml.org/spec/1.2.2/#103-core-schema
[pomodoro]: https://github.com/jasnell/pomodoro
