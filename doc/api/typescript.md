# Modules: TypeScript

<!-- YAML
changes:
  - version: v26.0.0
    pr-url: https://github.com/nodejs/node/pull/61803
    description: Removed `--experimental-transform-types` flag.
  - version:
      - v25.2.0
      - v24.12.0
    pr-url: https://github.com/nodejs/node/pull/60600
    description: Type stripping is now stable.
  - version:
     - v24.3.0
     - v22.18.0
    pr-url: https://github.com/nodejs/node/pull/58643
    description: Type stripping no longer emits an experimental warning.
  - version:
     - v23.6.0
     - v22.18.0
    pr-url: https://github.com/nodejs/node/pull/56350
    description: Type stripping is enabled by default.
  - version: v22.7.0
    pr-url: https://github.com/nodejs/node/pull/54283
    description: Added `--experimental-transform-types` flag.
-->

<!--introduced_in=v22.6.0-->

> Stability: 2 - Stable

## Enabling

There are two ways to enable runtime TypeScript support in Node.js:

1. For [full support][] of all of TypeScript's syntax and features, including
   using any version of TypeScript, use a third-party package.

2. For lightweight support, you can use the built-in support for
   [type stripping][].

## Built-in TypeScript declarations

<!-- YAML
added: REPLACEME
-->

> Stability: 1.0 - Early development

Node.js embeds API descriptions in the executable. In a new project, run
the following command to make its declarations available to TypeScript
and editors that read `tsconfig.json`:

```bash
node --init-types
```

The command writes `types/node/index.d.ts` and `types/node/package.json`.
The local package metadata lets TypeScript resolve
`/// <reference types="node" />` in third-party declarations. The command
works offline and does not install packages. Run it again after upgrading
Node.js. The command checks for local edits before updating the declarations.

The generated `tsconfig.json` requires TypeScript 5.8 or newer.
It targets `esnext`, uses
`nodenext` module resolution, and enables `allowJs` for JavaScript editor
support. It enables `skipLibCheck` to skip type checking declaration files
while checking application code. It sets `erasableSyntaxOnly`,
`rewriteRelativeImportExtensions`, `verbatimModuleSyntax`, and `noEmit`
for type stripping. The project uses
the ECMAScript library and Node.js globals. Run `tsc` separately to check
types. Node.js does not run a type checker when executing a program.

For ECMAScript imports, use an `.mts` file or set `"type": "module"` in
the nearest `package.json` for `.ts` files. With `verbatimModuleSyntax`,
TypeScript reports an error for these imports in files it treats as CommonJS.
The generated `types` list selects Node.js globals. Add entries for any
other global types the project uses, such as those of a test framework.

For an existing project, keep a single source of Node.js declarations.
Loading these declarations together with `@types/node` can cause duplicate
definitions. Editors and compilers need a declaration file or an integration
that calls [`module.getBuiltinTypes()`][]. They do not inspect the binary
automatically.

If the project already has a `tsconfig.json`, `--init-types` preserves it.
Ensure it includes the generated file. For named type references, put
`./types` first in `compilerOptions.typeRoots`, followed by other type roots
such as `./node_modules/@types`. Include `node` in `compilerOptions.types` when
using an explicit list. To preview a new version before replacing an existing
file, run `node --print-types` with the target executable and the same flags
that enable any experimental modules in the application.

Node.js combines signatures from the public API documentation with
supplementary type declarations and information about the running executable.
Coverage of overloads, callbacks, and web APIs is partial. Some types are
represented by `unknown` when the documentation does not specify a precise type.

For `node:cluster`, use `import cluster from 'node:cluster'` in ES modules or
`const cluster = require('node:cluster')` in CommonJS to access inherited methods
such as `cluster.on()`. TypeScript's `import cluster = require('node:cluster')`
only exposes the module's exports in these declarations.

Some built-in modules, including `node:stream` and `node:module`, export a
constructor through CommonJS. Their declarations use TypeScript's `export =`
syntax to support `import Stream = require('node:stream')`. To re-export their
members, name them explicitly, for example
`export { Readable, Writable } from 'node:stream'`. TypeScript rejects
`export *` for modules declared with `export =`.

## Full TypeScript support

To use TypeScript with full support for all TypeScript features, including
`tsconfig.json`, you can use a third-party package. These instructions use
[`tsx`][] as an example but there are many other similar libraries available.

1. Install the package as a development dependency using whatever package
   manager you're using for your project. For example, with `npm`:

   ```bash
   npm install --save-dev tsx
   ```

2. Then you can run your TypeScript code via:

   ```bash
   npx tsx your-file.ts
   ```

   Or alternatively, you can run with `node` via:

   ```bash
   node --import=tsx your-file.ts
   ```

## Type stripping

<!-- YAML
added: v22.6.0
changes:
  - version:
      - v25.2.0
      - v24.12.0
    pr-url: https://github.com/nodejs/node/pull/60600
    description: Type stripping is now stable.
-->

By default Node.js will execute TypeScript files that contain only
erasable TypeScript syntax.
Node.js will replace TypeScript syntax with whitespace,
and no type checking is performed.
To disable this feature, use the flag [`--no-strip-types`][].

The built-in TypeScript parser requires WebAssembly. If WebAssembly is
unavailable, parsing throws
[`ERR_WEBASSEMBLY_NOT_SUPPORTED`](errors.md#err_webassembly_not_supported).
Node.js does not provide a non-WebAssembly parser as a fallback.

Node.js ignores `tsconfig.json` files and therefore
features that depend on settings within `tsconfig.json`,
such as paths or converting newer JavaScript syntax to older standards, are
intentionally unsupported. To get full TypeScript support, see [Full TypeScript support][].

The type stripping feature is designed to be lightweight.
By intentionally not supporting syntaxes that require JavaScript code
generation, and by replacing inline types with whitespace, Node.js can run
TypeScript code without the need for source maps.

Type stripping is compatible with most versions of TypeScript
but we recommend version 5.8 or newer with the following `tsconfig.json` settings:

```json
{
  "compilerOptions": {
     "noEmit": true, // Optional - see note below
     "target": "esnext",
     "module": "nodenext",
     "rewriteRelativeImportExtensions": true,
     "erasableSyntaxOnly": true,
     "verbatimModuleSyntax": true
  }
}
```

Use the `noEmit` option if you intend to only execute `*.ts` files, for example
a build script. You won't need this flag if you intend to distribute `*.js`
files.

### Determining module system

Node.js supports both [CommonJS][] and [ES Modules][] syntax in TypeScript
files. Node.js will not convert from one module system to another; if you want
your code to run as an ES module, you must use `import` and `export` syntax, and
if you want your code to run as CommonJS you must use `require` and
`module.exports`.

* `.ts` files will have their module system determined [the same way as `.js`
  files.][] To use `import` and `export` syntax, add `"type": "module"` to the
  nearest parent `package.json`.
* `.mts` files will always be run as ES modules, similar to `.mjs` files.
* `.cts` files will always be run as CommonJS modules, similar to `.cjs` files.
* `.tsx` files are unsupported.

As in JavaScript files, [file extensions are mandatory][] in `import` statements
and `import()` expressions: `import './file.ts'`, not `import './file'`. Because
of backward compatibility, file extensions are also mandatory in `require()`
calls: `require('./file.ts')`, not `require('./file')`, similar to how the
`.cjs` extension is mandatory in `require` calls in CommonJS files.

The `tsconfig.json` option `allowImportingTsExtensions` will allow the
TypeScript compiler `tsc` to type-check files with `import` specifiers that
include the `.ts` extension.

### TypeScript features

Since Node.js is only removing inline types, any TypeScript features that
involve _replacing_ TypeScript syntax with new JavaScript syntax will error.

The most prominent features that require transformation are:

* `Enum` declarations
* `namespace` with runtime code
* parameter properties
* import aliases

`namespace`s that do not contain runtime code are supported.
This example will work correctly:

```ts
// This namespace is exporting a type
namespace TypeOnly {
   export type A = string;
}
```

This will result in an [`ERR_UNSUPPORTED_TYPESCRIPT_SYNTAX`][] error:

```ts
// This namespace is exporting a value
namespace A {
   export let x = 1
}
```

Since Decorators are currently a [TC39 Stage 3 proposal](https://github.com/tc39/proposal-decorators),
they are not transformed and will result in a parser error.
Node.js does not provide polyfills and thus will not support decorators until
they are supported natively in JavaScript.

In addition, Node.js does not read `tsconfig.json` files and does not support
features that depend on settings within `tsconfig.json`, such as paths or
converting newer JavaScript syntax into older standards.

### Importing types without `type` keyword

Due to the nature of type stripping, the `type` keyword is necessary to
correctly strip type imports. Without the `type` keyword, Node.js will treat the
import as a value import, which will result in a runtime error. The tsconfig
option [`verbatimModuleSyntax`][] can be used to match this behavior.

This example will work correctly:

```ts
import type { Type1, Type2 } from './module.ts';
import { fn, type FnParams } from './fn.ts';
```

This will result in a runtime error:

```ts
import { Type1, Type2 } from './module.ts';
import { fn, FnParams } from './fn.ts';
```

### Non-file forms of input

Type stripping can be enabled for `--eval` and STDIN. The module system
will be determined by `--input-type`, as it is for JavaScript.

TypeScript syntax is unsupported in the REPL, `--check`, and
`inspect`.

### Source maps

Since inline types are replaced by whitespace, source maps are unnecessary for
correct line numbers in stack traces; and Node.js does not generate them.

### Type stripping in dependencies

To discourage package authors from publishing packages written in TypeScript,
Node.js refuses to handle TypeScript files inside folders under a `node_modules`
path.

The [`--experimental-strip-private-modules`][] flag relaxes this restriction
for packages whose `package.json` contains `"private": true`, such as
workspace packages in a monorepo, which are not published to a registry.
The limitation to private packages should never be lifted,
as publishing packages with TypeScript sources
is highly discouraged.
Stripping types inside `node_modules` is intended only
for local development.

### Path aliases

[`tsconfig` "paths"][] won't be transformed and will therefore produce an error. The closest
feature available is [subpath imports][] with the limitation that they need to start
with `#`.

[CommonJS]: modules.md
[ES Modules]: esm.md
[Full TypeScript support]: #full-typescript-support
[`--experimental-strip-private-modules`]: cli.md#--experimental-strip-private-modules
[`--no-strip-types`]: cli.md#--no-strip-types
[`ERR_UNSUPPORTED_TYPESCRIPT_SYNTAX`]: errors.md#err_unsupported_typescript_syntax
[`module.getBuiltinTypes()`]: module.md#modulegetbuiltintypes
[`tsconfig` "paths"]: https://www.typescriptlang.org/tsconfig/#paths
[`tsx`]: https://tsx.hirok.io/
[`verbatimModuleSyntax`]: https://www.typescriptlang.org/tsconfig/#verbatimModuleSyntax
[file extensions are mandatory]: esm.md#mandatory-file-extensions
[full support]: #full-typescript-support
[subpath imports]: packages.md#subpath-imports
[the same way as `.js` files.]: packages.md#determining-module-system
[type stripping]: #type-stripping
