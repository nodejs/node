# Formats

<!--introduced_in=REPLACEME-->

The `node:formats/*` modules read data interchange formats into JavaScript
values. Each format has its own module, and each module is documented in its
own section with its own stability index.

The modules are only available under the `node:` scheme.

| Module               | Format                     |
| -------------------- | -------------------------- |
| `node:formats/jsonc` | JSON with comments (JSONC) |
| `node:formats/toml`  | [TOML v1.1.0][]            |
| `node:formats/yaml`  | [YAML 1.2][]               |

The modules are designed to read data the application trusts, such as its own
configuration files. An application that reads data from another source is
responsible for limiting its size and validating the input.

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

The `node:formats/yaml` module parses [YAML 1.2][] into JavaScript values.
Enable it with [`--experimental-yaml`][]:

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

[TOML v1.1.0]: https://toml.io/en/v1.1.0
[YAML 1.2]: https://yaml.org/spec/1.2.2/
[`--experimental-jsonc`]: cli.md#--experimental-jsonc
[`--experimental-toml`]: cli.md#--experimental-toml
[`--experimental-yaml`]: cli.md#--experimental-yaml
[`ERR_INVALID_YAML`]: errors.md#err_invalid_yaml
[`JSON.parse()`]: https://developer.mozilla.org/en-US/docs/Web/JavaScript/Reference/Global_Objects/JSON/parse
[core schema]: https://yaml.org/spec/1.2.2/#103-core-schema
[pomodoro]: https://github.com/jasnell/pomodoro
