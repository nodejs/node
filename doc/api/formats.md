# Formats

<!--introduced_in=REPLACEME-->

The `node:formats/*` modules read data interchange formats into JavaScript
values. Each format has its own module, and each module is documented in its
own section with its own stability index.

The modules are only available under the `node:` scheme.

| Module              | Format                     |
| ------------------- | -------------------------- |
| `node:formats/json` | JSON with comments (JSONC) |

## JSON

<!-- YAML
added: REPLACEME
-->

> Stability: 1.0 - Early development

<!-- source_link=lib/formats/json.js -->

The `node:formats/json` module parses JSON that can contain comments and
trailing commas, as commonly used for configuration files.

```mjs
import json from 'node:formats/json';
```

```cjs
const json = require('node:formats/json');
```

Loading the module emits an `ExperimentalWarning`.

### `json.parse(text[, reviver])`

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
import json from 'node:formats/json';

const config = json.parse(`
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

[`JSON.parse()`]: https://developer.mozilla.org/en-US/docs/Web/JavaScript/Reference/Global_Objects/JSON/parse
