# Formats

<!--introduced_in=REPLACEME-->

The `node:formats/*` modules read data interchange formats into JavaScript
values. Each format has its own module, and each module is documented in its
own section with its own stability index.

The modules are only available under the `node:` scheme.

| Module              | Format       |
| ------------------- | ------------ |
| `node:formats/yaml` | [YAML 1.2][] |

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
Plain and block scalars must also be printable: DEL, the C1 control characters
other than NEL, U+FFFE and U+FFFF throw there. Quoted scalars accept them.

With `throwIfInvalid: false` the parser returns `undefined` instead of
building an error. A document never has the value `undefined`, so the result
is unambiguous.

```mjs
import yaml from 'node:formats/yaml';

console.log(yaml.parse('a: [1, 2', { throwIfInvalid: false }));
// undefined
```

[YAML 1.2]: https://yaml.org/spec/1.2.2/
[`--experimental-yaml`]: cli.md#--experimental-yaml
[`ERR_INVALID_YAML`]: errors.md#err_invalid_yaml
[`JSON.parse()`]: https://developer.mozilla.org/en-US/docs/Web/JavaScript/Reference/Global_Objects/JSON/parse
[core schema]: https://yaml.org/spec/1.2.2/#103-core-schema
