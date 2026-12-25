# SBOM generation

> Stability: 1.0 - Early development

Generates a [CycloneDX](https://cyclonedx.org/) Software Bill of Materials
(SBOM) in JSON describing the bundled runtime dependencies of the Node.js
binary.

## Usage

Run `./configure` first. The set of dependencies that end up in the binary, and
the toolchain versions, are read from `config.gypi`.

```bash
make sbom       # write out/Release/node-<process.version>-sbom.json
make test-sbom  # validate the SBOM written by `make sbom`
```

The version in the file name and in the SBOM matches `process.version`,
including `-pre`, `-alpha.*` and `./configure --tag=` suffixes. To write
elsewhere, set `SBOM_OUTPUT`:

```bash
make sbom SBOM_OUTPUT=path/to/node.sbom.json
```

The script can also be run directly:

```bash
python tools/sbom/generate_sbom.py [--output PATH]
python tools/sbom/generate_sbom.py --validate [--output PATH]
```

## Release artifacts

Binary release tarballs include a CycloneDX document named
`node-<version>-sbom.cdx.json` at their root. It provides consumers with an
inventory of the bundled dependencies, their versions, and the configured build
environment, such as the C/C++ compilers used to build Node.js. This supports
vulnerability assessment and supply-chain compliance without requiring
consumers to build Node.js or generate the document themselves.

The macOS installer includes the same document in the Node.js component
package. To extract it, run `pkgutil --expand-full node-<version>.pkg
<directory>` and find `node-<version>-sbom.cdx.json` under
`<directory>/node-<version>.pkg/Scripts`.

## What the SBOM contains

* `metadata.component`: the Node.js binary itself.
* `components`: each bundled dependency that is linked into the binary, with
  name, version and purl. Dependencies excluded by the configure options are
  omitted.
* `dependencies`: a single entry from the Node.js binary to every component.
  Sub-dependencies of bundled dependencies are not recorded, and components
  with no dependencies of their own get no entry.
* `formulation`: build environment details (compilers, glibc version and the
  configure command), when they can be determined. The configure command is
  published as-is and may contain local paths. The versions of the C and C++
  compilers, rustc, cargo and nasm are the ones `./configure` detected and
  recorded in `config.gypi`; a tool it did not detect is left out (for example
  rustc and cargo when Temporal is not built, nasm anywhere but Windows
  x86/x64, and the C/C++ compilers on Windows). The C and C++ compilers are
  named by product — `gcc`, `clang` or `apple-clang` — because the version
  alone is ambiguous: Apple clang 17.0.0 is not upstream clang 17. Each
  component keeps a `bom-ref` of `build-environment:<role>`, where the role is
  `cc`, `cxx`, `rustc`, `cargo` or `nasm`.

A dependency whose version cannot be read is recorded as `unknown` with a
warning rather than failing the build.

## Adding a dependency

Add an entry to `DEP_CATALOG` in `generate_sbom.py` with its name, purl base,
version extractor and any configuration flags that exclude it from a build.
