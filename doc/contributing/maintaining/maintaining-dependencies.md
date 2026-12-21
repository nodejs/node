# Maintaining Dependencies

Node.js depends on additional components beyond the Node.js code
itself. These dependencies provide both native and JavaScript code
and are built together with the code under the `src` and `lib`
directories to create the Node.js binaries.

All dependencies are located within the `deps` directory.
This a list of all the dependencies:

* [acorn][]
* [ada][]
* [amaro][]
* [brotli][]
* [c-ares][]
* [collections][]
* [corepack][]
* [crates][]
* [googletest][]
* [histogram][]
* [icu-small][]
* [igname][]
* [inspector\_protocol][inspector_protocol]
* [libffi][]
* [libuv][]
* [LIEF][]
* [llhttp][]
* [logger][]
* [merve][]
* [nbytes][]
* [ncrypto][]
* [nghttp2][]
* [nghttp3][]
* [ngtcp2][]
* [npm][]
* [openssl][]
* [perfetto][]
* [pomodoro][]
* [postject][]
* [simdjson][]
* [sqlite][]
* [undici][]
* [uvwasi][]
* [V8][]
* [zlib][]
* [zstd][]

Any code which meets one or more of these conditions should
be managed as a dependency:

* originates in an upstream project and is maintained
  in that upstream project.
* is not built from the `preferred form of the work for
  making modifications to it` (see
  [GNU GPL v2, section 3.](https://www.gnu.org/licenses/old-licenses/gpl-2.0.en.html)
  when `make node` is run. A good example is
  WASM code generated from C (the preferred form).
  Typically generation is only supported on a subset of platforms, needs
  additional tools, and is pre-built outside of the `make node`
  step and then committed as a WASM binary in the directory
  for the dependency under the `deps` directory.

By default all dependencies are bundled into the Node.js
binary, however, `configure` options should be available to
use an externalized version at runtime when:

* the dependency provides native code and is available as
  a shared library in one or more of the common Node.js
  distributions.
* the dependency provides JavaScript and is not built
  from the `preferred form of the work for making modifications
  to it` when `make node` is run.

Many distributions use externalized dependencies for one or
more of these reasons:

1. They have a requirement to build everything that they ship
   from the `preferred form of the work for making
   modifications to it`. This means that they need to
   replace any pre-built components (for example WASM
   binaries) with an equivalent that they have built.
2. They manage the dependency separately as it is used by
   more applications than just Node.js. Linking against
   a shared library allows them to manage updates and
   CVE fixes against the library instead of having to
   patch all of the individual applications.
3. They have a system wide configuration for the
   dependency that all applications should respect.

## Supporting externalized dependencies with native code

Support for externalized dependencies with native code for which a
shared library is available can added by:

* adding options to `configure.py`. These are added to the
  shared\_optgroup and include an options to:
  * enable use of a shared library
  * set the name of the shared library
  * set the path to the directory with the includes for the
    shared library
  * set the path to where to find the shared library at
    runtime
* add a call to configure\_library() to `configure.py` for the
  library at the end of list of existing configure\_library() calls.
  If there are additional libraries that are required it is
  possible to list more than one with the `pkgname` option.
* in `node.gypi` guard the build for the dependency
  with `node_shared_depname` so that it is only built if
  the dependency is being bundled into Node.js itself. For example:

```text
    [ 'node_shared_brotli=="false"', {
      'dependencies': [ 'deps/brotli/brotli.gyp:brotli' ],
    }],
```

* add an entry to the `DEP_CATALOG` list in `tools/sbom/generate_sbom.py` so the
  dependency appears in the generated SBOM. Set `shared_flag` to the
  `node_shared_depname` variable and `version_fn` to an extractor for
  whichever file in the dependency records its version. See the comment
  above `DEP_CATALOG` and the existing entries for examples.

## Supporting externalizable dependencies with JavaScript code

Support for an externalizable dependency with JavaScript code
can be added by:

* adding an entry to the `shareable_builtins` map in
  `configure.py`. The path should correspond to the file
  within the deps directory that is normally bundled into
  Node.js. For example `deps/cjs-module-lexer/lexer.js`.
  This will add a new option for building with that dependency
  externalized. After adding the entry you can see
  the new option by running `./configure --help`.

* adding a call to `AddExternalizedBuiltin` to the constructor
  for BuiltinLoader in `src/node_builtins.cc` for the
  dependency using the `NODE_SHARED_BUILTLIN` #define generated for
  the dependency. After running `./configure` with the new
  option you can find the #define in `config.gypi`. You can cut and
  paste one of the existing entries and then update to match the
  import name for the dependency and the #define generated.

* if the version of the dependency is reported in `process.versions`,
  update `src/node_metadata.h` and `src/node_metadata.cc` so that the
  version is not reported when the dependency is externalized.
  Not reporting the version is better than incorrectly reporting
  the version of the dependency bundled with Node.js, instead of the
  version for the externalized dependency. Use one of the existing
  externalized dependencies, like Undici, as an example of how to
  update these files correctly. Make sure to run the tests with the
  dependency externalized, as the tests will also need to be updated
  to handle this properly.

## Supporting non-externalized dependencies with JavaScript code

If the dependency consists of JavaScript in the
`preferred form of the work for making modifications to it`, it
can be added as a non-externalizable dependency. In this case
simply add the path to the JavaScript file in the `deps_files`
list in the `node.gyp` file.

Also add an entry to the `DEP_CATALOG` list in `tools/sbom/generate_sbom.py`, with
`version_fn` reading the dependency's `package.json`, so the dependency
appears in the generated SBOM.

## Common approach for dependencies with WASM components

WASM components within dependencies are most often built
outside of the regular Node.js `make build` step. They also
require different tools.

It is important that the tools and their versions used to build
WASM components shipped within Node.js are well documented and
be available if needed to rebuild/update older Node.js versions.

In order to minimize the different number of tools and versions
used to build WASM components and to document and ensure future
availability, the project builds and maintains a common
[wasm-builder](https://github.com/nodejs/wasm-builder) container
that should be used to build WASM components in Node.js
dependencies.

The container provides a durable copy of the versions of the tools
used for a specific build which are under the control of the Node.js
project. In addition, the tools and versions are documented through metadata
within the container in the `/home/node/metadata directory`.

The available tools can be found by looking at the current version of the
[Dockerfile](https://github.com/nodejs/wasm-builder/blob/main/container-build-info/Dockerfile)
used to create the container.

If additional WASM tool are needed beyond those available in the
container, additions should be PR'd into the wasm-builder container.

Examples of using the container include:

* [build/wasm.js](https://github.com/nodejs/undici/blob/main/build/wasm.js) from undici
* [tools/build-wasm.js](https://github.com/nodejs/amaro/blob/main/tools/build-wasm.js) from amaro

In addition to using the container to build WASM components, the goal is also
for the WASM components and final files that are shipped with Node.js to be
built by the [dep-updaters](https://github.com/nodejs/node/tree/main/tools/dep_updaters)
that are run on a regular basis and that they use only the files available in the Node.js
repo for the dependency. For example, being able to rebuild the WASM and files that
we ship in Node.js using only the files in
[../deps/undici](https://github.com/nodejs/node/tree/main/deps/undici).

## Updating dependencies

Most dependencies are automatically updated by
[dependency-update-action][] that runs weekly.
However, it is possible to manually update a dependency by running
the corresponding script in `tools/dep_updaters`.
[OpenSSL](https://github.com/openssl/openssl) has its own update action:
[update-openssl-action][].
[V8](https://chromium.googlesource.com/v8/v8.git/) patch releases are
generated by [`update-v8-action`][], while major and minor V8 updates are done
manually, see [maintaining-V8][].
The time zone data bundled with ICU is updated by [timezone-update-action][].
[npm-cli-bot](https://github.com/npm/cli/blob/latest/.github/workflows/create-node-pr.yml)
takes care of npm update, it is maintained by the npm team.

PRs for manual dependency updates should only be accepted if
the update cannot be generated by the automated tooling,
the reason is clearly documented and either the PR is
reviewed in detail or it is from an existing collaborator.

In general updates to dependencies should only be accepted
if they have already landed in the upstream. The TSC may
grant an exception on a case-by-case basis. This avoids
the project having to float patches for a long time and
ensures that tooling can generate updates automatically.

## Dependency list

### acorn

The [acorn](https://github.com/acornjs/acorn) dependency is a JavaScript parser.
[acorn-walk](https://github.com/acornjs/acorn/tree/master/acorn-walk) is
an abstract syntax tree walker for the ESTree format.

### ada

The [ada](https://github.com/ada-url/ada) dependency is a
fast and spec-compliant URL parser written in C++.

### amaro

The [amaro](https://www.npmjs.com/package/amaro) dependency is a wrapper around the
WebAssembly version of the SWC JavaScript/TypeScript parser.

### brotli

The [brotli](https://github.com/google/brotli) dependency is
used for the homonym generic-purpose lossless compression algorithm.

### c-ares

The [c-ares](https://github.com/c-ares/c-ares) is a C library
for asynchronous DNS requests.

### collections

The [collections](https://github.com/jasnell/node-collections) dependency
provides collection data structures, such as ring buffers, caches, priority
queues, sorted maps and tries. It is exposed as the `node:collections/*`
modules. Its source is vendored unchanged under `deps/collections/lib`, without
the ESM entry points and the fallback for `buffer.sipHash13()`, and every file
there must be listed in `deps_files` in `node.gyp`.
It has no releases yet: `tools/dep_updaters/update-collections.sh` vendors the
latest commit of its main branch.

### merve

The [merve](https://github.com/nodejs/node/tree/HEAD/deps/merve)
dependency is used within the Node.js ESM implementation to detect the
named exports of a CommonJS module.
See [maintaining-merve][] for more information.

### corepack

The [corepack](https://github.com/nodejs/corepack) dependency is a
zero-runtime-dependency Node.js script that acts as a bridge between
Node.js projects and the package managers they are intended to
be used with during development.
In practical terms, Corepack will let you use Yarn and pnpm without having to
install them - just like what currently happens with npm, which is shipped
by Node.js by default.

### crates

The `deps/crates` directory contains the vendored Rust crates that implement
the [Temporal](https://github.com/tc39/proposal-temporal) API, used by
[temporal\_rs](https://docs.rs/temporal_rs/latest/temporal_rs/) and
[`temporal_capi`](https://docs.rs/ry_temporal_capi/latest/temporal_capi/)
C bindings.

### googletest

The [googletest](https://github.com/google/googletest) dependency is Google’s
C++ testing and mocking framework.

### histogram

The [histogram](https://github.com/HdrHistogram/HdrHistogram_c) dependency is
a C port of High Dynamic Range (HDR) Histogram.

### icu-small

The [icu](http://site.icu-project.org) is widely used set of C/C++
and Java libraries providing Unicode and Globalization
support for software applications.
See [maintaining-icu][] for more information.

### igname

The [igname](https://github.com/jasnell/igname) dependency is a C++ YAML 1.2
parser and emitter. It is used by the `node:formats/yaml` module.
It has no releases yet: `tools/dep_updaters/update-igname.sh` vendors the
latest commit of its main branch.

### inspector\_protocol

The [inspector\_protocol](https://chromium.googlesource.com/deps/inspector_protocol/)
is Chromium's of code generators and templates for the inspector protocol.
See [this doc](../../../tools/inspector_protocol/README.md) for more information.

### libffi

The [libffi](https://github.com/libffi/libffi) dependency is a portable foreign
function interface library used by `node:ffi`.

### libuv

The [libuv](https://github.com/libuv/libuv) dependency is a
multi-platform support library with a focus on asynchronous I/O.
It was primarily developed for use by Node.js.

### LIEF

The [LIEF](https://github.com/lief-project/LIEF) dependency is used to
generate single executable applications with `--build-sea`.

### llhttp

The [llhttp](https://github.com/nodejs/llhttp) dependency is
the http parser used by Node.js.
See [maintaining-http][] for more information.

### logger

The [logger](https://github.com/nodejs/logger) dependency is a structured
logging facade with pluggable providers. It is exposed as the `node:logger`
module. Its source is vendored unchanged under `deps/logger/lib`, and every
file there must be listed in `deps_files` in `node.gyp`.
It has no releases yet: `tools/dep_updaters/update-logger.sh` vendors the
latest commit of its main branch.

### nbytes

The [nbytes](https://github.com/nodejs/nbytes) dependency contains
byte handling functions extracted from Node.js core so that they can
be reused by other projects. Currently the source of truth is in
`deps/nbytes`.

### ncrypto

The [ncrypto](https://github.com/nodejs/ncrypto) dependency
extracts the base internal implementation of Node.js crypto
that support both `node:crypto` and Web Crypto implementations
and makes them available for use in other projects that need to emulate
the Node.js behavior. Currently the source of truth is in `deps/ncrypto`.

### nghttp2

The [nghttp2](https://github.com/nghttp2/nghttp2) dependency is a C library
implementing HTTP/2 protocol.
See [maintaining-http][] for more information.

### nghttp3

The [nghttp3](https://github.com/ngtcp2/nghttp3) dependency is HTTP/3 library
written in C. See ngtcp2 for more information.

### ngtcp2

The ngtcp2 and nghttp3 dependencies provide the core functionality for
QUIC and HTTP/3.

The sources are pulled from:

* ngtcp2: <https://github.com/ngtcp2/ngtcp2>
* nghttp3: <https://github.com/ngtcp2/nghttp3>

In both the `ngtcp2` and `nghttp3` git repos, the active development occurs
in the default branch (currently named `main` in each). Tagged versions do not
always point to the default branch.

We only use a subset of the sources for each.

The `nghttp3` library depends on `ngtcp2`. Both should always be updated
together. From `ngtcp2` we only want the contents of the `lib` and `crypto`
directories; from `nghttp3` we only want the contents of the `lib` directory.

### npm

The [npm](https://github.com/npm/cli) dependency is
the package manager for JavaScript.

New pull requests should be opened when a "next" version of npm has
been released. Once the "next" version has been promoted to "latest"
the PR should be updated as necessary.

The specific Node.js release streams the new version will be able to land into
are at the discretion of the release and LTS teams.

This process only covers full updates to new versions of npm. Cherry-picked
changes can be reviewed and landed via the normal consensus seeking process.

### openssl

The [openssl](https://github.com/openssl/openssl) dependency tracks the upstream OpenSSL releases
used by Node.js for cryptographic operations and QUIC support.
See [maintaining-openssl][] for more information.

### perfetto

The [perfetto](https://github.com/google/perfetto) dependency is used to
generate performance traces for Node.js and V8.

### Pomodoro

The [pomodoro](https://github.com/jasnell/pomodoro) dependency is
a header-only C++ library for parsing and serializing TOML.

### postject

The [postject](https://github.com/nodejs/postject) dependency is used for the
[Single Executable strategic initiative](https://github.com/nodejs/single-executable).

### simdjson

The [simdjson](https://github.com/simdjson/simdjson) dependency is
a C++ library for fast JSON parsing.

### sqlite

The [sqlite](https://github.com/sqlite/sqlite) dependency is
an embedded SQL database engine written in C.

### undici

The [undici](https://github.com/nodejs/undici) dependency is an HTTP/1.1 client,
written from scratch for Node.js..
See [maintaining-http][] for more information.

### uvwasi

The [uvwasi](https://github.com/nodejs/uvwasi) dependency implements
the WASI system call API, so that WebAssembly runtimes can easily
implement WASI calls.
Under the hood, uvwasi leverages libuv where possible for maximum portability.
See [maintaining-web-assembly][] for more information.

### V8

[V8](https://chromium.googlesource.com/v8/v8.git/) is Google's open source
high-performance JavaScript and WebAssembly engine, written in C++.
See [maintaining-V8][] for more information.

V8 vendors some of its own dependencies under `deps/v8/third_party`, such as
abseil-cpp, fp16, highway, simdutf, and a copy of zlib. These are updated
together with V8 instead of by separate update scripts.

### zlib

The [zlib](https://chromium.googlesource.com/chromium/src/+/refs/heads/main/third_party/zlib)
dependency lossless data-compression library,
it comes from the Chromium team's zlib fork which incorporated
performance improvements not currently available in standard zlib.

### zstd

The [zstd](https://github.com/facebook/zstd) dependency is used for compression
according to [RFC 8878](https://datatracker.ietf.org/doc/html/rfc8878).

[`update-v8-action`]: ../../../.github/workflows/update-v8.yml
[acorn]: #acorn
[ada]: #ada
[amaro]: #amaro
[brotli]: #brotli
[c-ares]: #c-ares
[collections]: #collections
[corepack]: #corepack
[crates]: #crates
[dependency-update-action]: ../../../.github/workflows/tools.yml
[googletest]: #googletest
[histogram]: #histogram
[icu-small]: #icu-small
[igname]: #igname
[inspector_protocol]: #inspector_protocol
[libffi]: #libffi
[libuv]: #libuv
[lief]: #lief
[llhttp]: #llhttp
[logger]: #logger
[maintaining-V8]: ./maintaining-V8.md
[maintaining-http]: ./maintaining-http.md
[maintaining-icu]: ./maintaining-icu.md
[maintaining-merve]: ./maintaining-merve.md
[maintaining-openssl]: ./maintaining-openssl.md
[maintaining-web-assembly]: ./maintaining-web-assembly.md
[merve]: #merve
[nbytes]: #nbytes
[ncrypto]: #ncrypto
[nghttp2]: #nghttp2
[nghttp3]: #nghttp3
[ngtcp2]: #ngtcp2
[npm]: #npm
[openssl]: #openssl
[perfetto]: #perfetto
[pomodoro]: #pomodoro
[postject]: #postject
[simdjson]: #simdjson
[sqlite]: #sqlite
[timezone-update-action]: ../../../.github/workflows/timezone-update.yml
[undici]: #undici
[update-openssl-action]: ../../../.github/workflows/update-openssl.yml
[uvwasi]: #uvwasi
[v8]: #v8
[zlib]: #zlib
[zstd]: #zstd
