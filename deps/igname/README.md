# igname

*Igname* is Italian for "yam", a nod to YAML. It is pronounced
**EE-nyah-meh** (IPA /ˈiɲ.ɲa.me/): the stress falls on the first syllable,
and "gn" sounds like the "ny" in "canyon" (or the Spanish "ñ").

A small, fast, exception-free YAML 1.2 parser and emitter for C++20, in two
headers, written to be vendored into Node.js (and anything else with the same
constraints).

* **Event based.** igname reports the document as a stream of events to a
  handler passed as a template parameter. It never builds a tree of its own,
  so a binding can create its native values (for example V8 objects) directly
  from the events, without an intermediate copy of the document.
* **Spec compliant.** Passes all 402 cases of the official
  [YAML test suite](https://github.com/yaml/yaml-test-suite) (event streams
  and error cases), and all 279 JSON cases using the bundled core schema
  resolver.
* **Fast.** Parses at roughly 350-1400 MiB/s on typical inputs (see
  [Benchmarks](#benchmarks)), using portable word-at-a-time scanning and
  zero-copy scalars.
* **Emitter included.** A streaming emitter writes YAML from calls such as
  `BeginMapping()` and `String()`, choosing quoting and styles so that the
  output reads back as the same values (see [Emitting](#emitting)).
* **Embeddable.** No exceptions, no RTTI, no allocations per event, no global
  state, no platform-specific code. Optional use of
  [simdutf](https://github.com/simdutf/simdutf) and
  [fast_float](https://github.com/fastfloat/fast_float).

## Usage

```cpp
#include <igname/igname.hpp>

struct Handler : igname::BaseHandler {
  bool OnMappingStart(igname::CollectionStyle, const igname::NodeInfo&);
  bool OnMappingEnd();
  bool OnSequenceStart(igname::CollectionStyle, const igname::NodeInfo&);
  bool OnSequenceEnd();
  bool OnScalar(std::string_view value, igname::ScalarStyle style,
                const igname::NodeInfo& info);
  bool OnAlias(std::string_view anchor, const igname::Mark& mark);
};

Handler handler;
igname::Result result = igname::Parse(input, handler);
if (!result) {
  // result.error, result.message, result.line, result.column
}
```

Handlers derive from `igname::BaseHandler` and shadow the methods they need
(dispatch is static). The full set of events is:

| Method | Event |
| --- | --- |
| `OnStreamStart()` / `OnStreamEnd()` | start and end of input |
| `OnDocumentStart(bool explicit_start)` / `OnDocumentEnd(bool explicit_end)` | each document (`---` / `...` present) |
| `OnMappingStart(style, info)` / `OnMappingEnd()` | a mapping; its children alternate key, value |
| `OnSequenceStart(style, info)` / `OnSequenceEnd()` | a sequence |
| `OnScalar(value, style, info)` | a scalar |
| `OnAlias(name, mark)` | an alias (`*name`) |

`NodeInfo` carries the node's anchor, its fully resolved tag (for example
`tag:yaml.org,2002:str`, or `!` for the non-specific tag; empty when the node
is untagged) and its position. Every method returns `bool`; returning `false`
stops parsing immediately with `Error::kAborted`, which is how an embedder
bails out when, say, a JavaScript exception is pending.

### Lifetimes

String views passed to the handler are valid only during the call. Scalars
are slices of the input whenever possible (plain single-line scalars and
quoted scalars without escapes or line folding); otherwise they point into a
scratch buffer that is reused for the next scalar.

### Input

`Parse()` accepts UTF-8 (with or without a byte order mark), UTF-16 and
UTF-32, detected as described in YAML 1.2 section 5.2. Malformed input
produces `Error::kInvalidEncoding`; C0 control characters other than tab and
line breaks produce `Error::kInvalidCharacter`. CRLF and CR line breaks are
normalized to LF. An input copy is made only when transcoding or normalizing
line breaks.

The input must not change while `Parse()` runs: it is validated once, before
parsing, and the parser relies on that. A binding that parses memory other
code can write to (such as a `SharedArrayBuffer`) should copy it first.

### Errors

`Result` holds an `Error` code, a static message, and the 1-based line and
column (in code points) of the error. `ParseOptions::max_depth` (default 512)
bounds collection nesting, and with it the parser's recursion; exceeding it
produces `Error::kDepthExceeded`.

### Core schema

igname reports scalars as text. `igname::ResolveScalar()` applies the YAML
1.2 core schema: untagged plain scalars are matched against the null, bool,
int and float patterns, other untagged scalars are strings, and the core
schema tags (`!!null`, `!!bool`, `!!int`, `!!float`, `!!str`) force a type
(returning `ResolveStatus::kInvalid` when the value does not match, for
example `!!int abc`). Integers that do not fit in `int64_t` are reported with
`overflow` set, so a binding can create a big integer from the source text.

```cpp
igname::ScalarValue v;
switch (igname::ResolveScalar(value, style, info.tag, &v)) {
  case igname::ResolveStatus::kOk:         /* use v.kind, v.integer, ... */
  case igname::ResolveStatus::kInvalid:    /* e.g. !!int abc */
  case igname::ResolveStatus::kUnknownTag: /* application-specific tag */
}
```

## Emitting

`include/igname/emitter.hpp` provides `igname::Emitter`, which writes YAML
from a sequence of calls. Like the parser, it builds no tree and does not
throw: misuse (a value without a key, unbalanced `End` calls, invalid UTF-8)
sets an error, after which every call returns `false` and nothing more is
written.

```cpp
#include <igname/emitter.hpp>

std::string out;
igname::Emitter<> e(&out);
e.BeginMapping();
e.String("name");  e.String("app");
e.String("ports"); e.BeginSequence(); e.Int(80); e.Int(443); e.EndSequence();
e.String("debug"); e.Bool(false);
e.EndMapping();
if (!e.Finish()) {
  // e.result().error, e.result().message
}
```

```yaml
name: app
ports:
  - 80
  - 443
debug: false
```

| Method | Writes |
| --- | --- |
| `BeginMapping(style, props)` / `EndMapping()` | a mapping; children alternate key, value |
| `BeginSequence(style, props)` / `EndSequence()` | a sequence |
| `String(value, props)` | a string |
| `Key(prepared)` | a string prepared with `PrepareKey()` (see below) |
| `Null()`, `Bool()`, `Int()`, `Double()` | core schema values |
| `RawScalar(text, props)` | text written as a plain scalar (for example a big integer) |
| `Alias(name)` | an alias |
| `BeginDocument()` / `EndDocument()` | optional; each top-level node otherwise starts a new document |
| `Finish()` | ends the stream and flushes the output |
| `Reset()` | nothing; starts a new stream (see below) |

`props` (`igname::Properties`) carries an optional anchor and a full tag
(`tag:yaml.org,2002:str`, `!local`, ...), written in shorthand where
possible.

The output is UTF-8. Strings are written as plain scalars when that is
unambiguous; otherwise single-quoted, as a literal block scalar (`|`) when
they span lines, or double-quoted when they need escapes. A string that a
YAML parser would read as another type (`true`, `null`, `12`, `0x1F`) is
always quoted, so `String()` values read back as strings. By default the
emitter also quotes strings that YAML 1.1 parsers (still common) would read
as other types, such as `yes`, `off`, `0755` and `2001-12-14`. Doubles are
written in the shortest form that reads back as the same value.
Collections use block style unless flow style is requested; empty
collections are written as `[]` and `{}`. Long lines are not folded.

`EmitOptions` sets the indentation (default 2), whether block sequences under
a key are indented (default yes), whether to escape all non-ASCII characters
for ASCII-only output, whether to quote the YAML 1.1 types, and explicit
`---` / `...` markers.

The emitter writes to a `std::string`, or to any type with a
`bool Write(const char* data, size_t size)` method (`Emitter<MySink>`). It
buffers the output and writes it in chunks of up to 64 KiB; a piece of text
longer than 32 KiB (a long scalar or literal line) is passed through in a
call of its own. `ascii_only()` reports whether the output so far is pure
ASCII, which lets a binding create a one-byte string without scanning it.
Calls made to the emitter from inside the sink's `Write()` fail (`Reset()`
is ignored).

A `std::string` that grows while it is written to is the most expensive
part of emitting: in the benchmarks, emitting into a new, empty string each
time was 15-41% slower than emitting into one that was reserved beforehand
(`out.reserve(...)`) or reused, and the
growth also raises the peak memory (see [Memory use](#memory-use)). When
the output size can be estimated (when reformatting, about the input size),
reserve it; otherwise reuse the string.

To emit many small documents, keep one emitter and call `Reset()` before
each one (clearing or replacing the output string too). It makes the
emitter behave as a new one with the same sink and options, and keeps its
memory and its remembered keys (see below). Output that `Finish()` has not
yet written to the sink is discarded. Setting up a new emitter is
noticeable for small documents: a 48-byte mapping took 270 ns with a new
emitter and 100 ns with `Reset()`, and a 313-byte one 930 and 630 ns.

Mapping keys usually repeat: a binding that serializes many objects of the
same shape writes the same property names again and again. Two things make
repeated keys cheaper, and neither changes the output:

* `PrepareKey(text)` checks and formats a key once; `Key(prepared)` then
  writes exactly what `String(text)` would, without examining the string
  again (in a value position it is simply `String(text)`). A binding can
  keep prepared keys per object shape. In the benchmarks, this made emitting
  10-18% faster than `String()` keys (the `keys` column below).
* Short keys (up to 32 bytes, ASCII, without properties) that were written
  plain are also remembered automatically, in a table of 256 entries matched
  by content. If most keys do not repeat, the emitter stops looking for a
  while, so documents with unique keys are not slowed down.

The emitter is also a parser handler, so `igname::Parse(input, emitter)`
reformats a YAML stream. Plain scalars stay plain, and so keep their type.
Comments and the original layout are not preserved. `igname_format` is a
command-line tool that does this.

## Building

The library is the two headers `include/igname/igname.hpp` and (for
emitting) `include/igname/emitter.hpp`. Optional
dependencies, enabled by defining a macro before including it:

| Macro | Effect |
| --- | --- |
| `IGNAME_USE_SIMDUTF` | validate UTF-8 with simdutf (`simdutf.h`) |
| `IGNAME_USE_FAST_FLOAT` | parse floats with fast_float (`fast_float/fast_float.h`) |

Without fast_float, floats are parsed with `std::from_chars` where the
standard library provides it for floating point, and with `strtod` otherwise
(note that `strtod` honors `LC_NUMERIC`).

Tests, tools and benchmarks build with CMake:

```sh
test/fetch-suite.sh        # downloads the YAML test suite data
cmake -B build -G Ninja && ninja -C build
ctest --test-dir build     # suite, unit, emitter and JSON tests
```

CMake options: `-DIGNAME_SIMDUTF_DIR=...`, `-DIGNAME_FAST_FLOAT_DIR=...`,
`-DIGNAME_SANITIZE=ON` (ASan and UBSan). The libFuzzer harnesses (clang
only) are `test/fuzz.cc` (target `igname_fuzz`), which fuzzes the parser and
the parse, emit, parse round trip, and `test/fuzz_emit.cc`
(`igname_fuzz_emit`), which fuzzes sequences of emitter calls.
`igname_events` prints the event stream of a file in the test suite's
notation, `igname_json` converts YAML to JSON using the core schema, and
`igname_format` reformats YAML.

The emitter tests (`test/emit.cc`) also round-trip every valid case of the
YAML test suite with several option sets. Each output must parse to the same
events (styles aside) and must reformat to itself.

## Benchmarks

`igname_bench` measures generated 8 MiB corpora. Three parser handlers:
parsing only (`events`), parsing and resolving every scalar with the core
schema (`resolve`), and additionally building a heap-allocated tree (`tree`,
a stand-in for the work a binding does). Two emitter measurements:
reformatting, that is parsing with the emitter as the handler (`format`,
MiB/s of input), and emitting the tree built by `tree` through `Null()`,
`Bool()`, `Int()`, `Double()` and `String()` calls, the way a binding
serializes values (`emit`, MiB/s of output), and the same with mapping keys
written with `Key()` from keys prepared beforehand (`keys`, see
[Emitting](#emitting)). Clang 22, `-O2`, x86-64, no
optional dependencies, MiB/s, best of 10 (run to run variation is about
5-10%):

| Input | events | resolve | tree | format | emit | keys |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Kubernetes manifests | 542 | 460 | 200 | 293 | 519 | 571 |
| CI workflows | 567 | 479 | 202 | 277 | 541 | 640 |
| JSON-like flow data | 325 | 250 | 89 | 199 | 263 | 290 |
| Text (quoted, folded and literal scalars) | 1430 | 1342 | 566 | 628 | 1220 | 1376 |

Building values costs more than parsing: in an embedding such as a
JavaScript binding, object creation is likely to dominate. Emitting costs
more than parsing too, mainly because every string is checked to choose
its style and quoting. `igname_bench --write-corpora DIR` writes the
corpora as files, for measuring other libraries.

### Optional dependencies

* **simdutf** matters for non-ASCII input. On ASCII the built-in input check,
  which examines eight bytes at a time, never needs to validate UTF-8, so
  simdutf makes no difference. On a 5 MB document of mostly CJK, Cyrillic and
  Greek text, parsing went from 336 to 1058 MiB/s with simdutf, because the
  built-in validator handles multi-byte characters one at a time. The same
  holds for emitting, which validates every non-ASCII string: on 8 MiB of
  locale files (ASCII keys, values in Japanese, Russian, German and French),
  emitting went from 472 to 859 MiB/s with simdutf.
* **fast_float** makes no measurable difference where the standard library
  implements `std::from_chars` for floating point (libstdc++ 12 and later use
  a comparable algorithm). It matters where igname falls back to `strtod`, such
  as older libc++ versions: core schema resolution of the JSON-like corpus
  was 9% slower with `strtod` (249 vs. 274 MiB/s), and `strtod` depends on
  the process locale. Enabling it gives the same behavior on every platform.

### Compared with other libraries

For context, two other C and C++ libraries were measured on the same machine
and corpora: [libyaml](https://github.com/yaml/libyaml) 0.2.5, the most
widely used C implementation, and
[rapidyaml](https://github.com/biojppm/rapidyaml) 0.16.0, a C++ library
designed for speed. All were built with Clang 22 at `-O2`. For every corpus,
the output of each library's emitter was checked to parse to the same
events as the input (scalar styles aside). MiB/s, best of 10 runs.

**Parsing.** libyaml pulls each event with `yaml_parser_parse()` and frees
it, the least work its API allows. rapidyaml parses in place into its tree,
either a new tree for each parse or a tree (and parser) reused across
parses, which keeps their memory. The igname columns are the `events`
handler (no tree) and the `tree` handler (resolves every scalar and builds
a tree of heap-allocated nodes, more work than rapidyaml's flat tree):

| Input | libyaml | rapidyaml, new tree | rapidyaml, reused tree | igname, events | igname, tree |
| --- | ---: | ---: | ---: | ---: | ---: |
| Kubernetes manifests | 87 | 112 | 324 | 542 | 200 |
| CI workflows | 87 | 116 | 354 | 567 | 202 |
| JSON-like flow data | 62 | 61 | 287 | 325 | 89 |
| Text (quoted, folded and literal scalars) | 158 | 268 | 425 | 1430 | 566 |
| Non-ASCII text (5 MiB) | 96 | | | 343 (983 with simdutf) | |

**Emitting** (MiB/s of output). libyaml emits events that were parsed
beforehand (outside the timed region). rapidyaml emits its tree with
`emitrs_yaml()`. igname is the `emit` and `keys` columns above. All three
write to a `std::string` whose memory is reused across runs:

| Input | libyaml | rapidyaml | igname | igname, prepared keys |
| --- | ---: | ---: | ---: | ---: |
| Kubernetes manifests | 129 | 744 | 519 | 571 |
| CI workflows | 135 | 775 | 541 | 640 |
| JSON-like flow data | 101 | 469 | 263 | 290 |
| Text (quoted, folded and literal scalars) | 123 | 1389 | 1220 | 1376 |

**Reformatting** (parse and emit, MiB/s of input). libyaml passes each
parsed event to `yaml_emitter_emit()`; rapidyaml parses into a reused tree
and emits it; igname parses with the emitter as the handler (`format`):

| Input | libyaml | rapidyaml | igname |
| --- | ---: | ---: | ---: |
| Kubernetes manifests | 52 | 216 | 293 |
| CI workflows | 53 | 233 | 277 |
| JSON-like flow data | 38 | 176 | 199 |
| Text (quoted, folded and literal scalars) | 66 | 309 | 628 |

The output sizes are similar: within about 10% of each other and of the
input, except for the JSON-like corpus (8.4 MB of input). igname writes it
in 7.0 MB, without the quotes that keys and words do not need, and with the
whole top-level flow sequence on one line, since it does not break flow
collections across lines. rapidyaml keeps the quotes and the line breaks
(8.0 MB), and libyaml writes 8.7 MB.

How to read these numbers:

* **The libraries do different amounts of work.** libyaml hands out
  self-contained events: it allocates and copies every scalar, anchor and
  tag, so events can be kept after the call returns. igname passes slices of
  the input that are valid only during the callback. rapidyaml builds a tree
  whose strings point into the (modified) input buffer. Much of the
  difference in parsing comes from these design choices.
* **rapidyaml's emitter writes what the tree already knows.** It keeps the
  style each node was parsed with (quotes, block or flow), so emitting is
  mostly copying. igname's emitter is given values, not styles: it checks
  every string to decide whether it can be plain and how to quote it, so that
  the output reads back as the same values. That check is most of the
  difference in the emitting table, and it is work a binding that serializes
  JavaScript values needs anyway. libyaml also analyzes every scalar, and
  tracks the column to fold long lines (turning folding off made a
  difference of 8% at most).
* **Memory reuse matters for rapidyaml.** A new tree starts small and grows
  by reallocation; reusing a tree made parsing 1.6 to 4 times faster here.
  Its reformatting row uses a reused tree.
* **They target different specifications and have different scope.** libyaml
  implements YAML 1.1 (recent releases accept `%YAML 1.2` documents); igname
  and rapidyaml implement YAML 1.2. libyaml also provides a token API, and
  rapidyaml a full tree API with C++ type conversions, JSON output and alias
  resolution. Both preserve the input's styles when reformatting more closely
  than igname, which chooses styles itself.
* **libyaml and rapidyaml are mature.** Both have been in wide use for years:
  libyaml as the parser behind PyYAML and Ruby's Psych, rapidyaml in
  performance-sensitive C++ projects. igname is new.
* **The corpora are synthetic** and come from igname's own benchmark. Real
  documents vary, and so will the ratios. The numbers come from a single
  x86-64 machine.
* **Parsing is rarely the bottleneck.** As the `tree` column shows, building
  values typically costs more than parsing, so the end-to-end difference in
  an application is much smaller than these ratios suggest.

### Memory use

Heap use was measured for the same libraries and corpora by replacing
`malloc`, `free` and related functions with versions that count live bytes,
the peak and the number of allocations. Measurements start after the input
is loaded, so they show what each library needs beyond holding the input.
*Peak* is the most memory in use at any point, *live* what is still
allocated at the end. Sizes are for the 8 MiB corpora.

**Parsing.** igname's parser does not allocate per event: parsing used at
most 1 KiB and 5 allocations for any corpus. Its only allocations are a few
buffers that are reused for the whole parse (for scalars that are not slices
of the input, resolved tags and `%TAG` handles), and a copy of the input
when it has to be transcoded from UTF-16 or UTF-32 or its CRLF line breaks
normalized. libyaml also parses in constant memory (about 67 KiB) but
allocates a copy of every scalar, anchor and tag: 2.6 to 4.2 allocations per
event, 2.4 million for the Kubernetes corpus.

**Trees.** rapidyaml parses into its own tree; igname builds none, so the
igname row is the benchmark's `tree` handler, a stand-in for the values a
binding creates (for a JavaScript binding, these live on the JavaScript
heap rather than in igname). Memory as a multiple of the input size:

| Input | rapidyaml, new tree (live / peak) | rapidyaml, reserved tree | benchmark `tree` handler |
| --- | ---: | ---: | ---: |
| Kubernetes manifests | 9.0x / 13.5x | 11.6x / 17.4x | 10.8x |
| JSON-like flow data | 18.0x / 27.0x | 12.1x | 15.9x |
| Text | 2.3x / 3.4x | 3.2x | 2.9x |

rapidyaml's peak exceeds its live size because its node array grows by
reallocation. Reserving the tree with `estimate_tree_capacity()` avoids the
growth, but the estimate can exceed what is needed (as for the Kubernetes
corpus). rapidyaml also parses in place, so it needs a writable copy of the
input unless the caller already has one; that copy is not counted here.

**Emitting.** With the output discarded, the emitters' own working memory
is small and does not grow with the document: about 105 KiB for igname
(its output buffer, at most 64 KiB, scratch space for scalars and the
8.5 KiB table of recent keys; 13 KiB for a 3 KB document), about 120 KiB for
libyaml (which also makes 2.4 to 3.7 million allocations for the events it
consumes), and 4 KiB for rapidyaml writing to a `FILE*`.

When the output is a `std::string`, the string dominates. rapidyaml sizes
it exactly (it measures the output, then emits into one allocation), so its
peak equals the output size. igname appends to the string in chunks of up
to 64 KiB, and the string grows by doubling, so the old and new buffers
briefly coexist. The peak therefore depends on where the output size falls
between powers of two: 12 MiB for 8.3 MB of output (1.5 times), but 24 MiB
for the CI workflow corpus, whose 8.4 MB of output just exceeds 8 MiB (2.9
times). Reserving the string, or a sink that writes the output elsewhere in
chunks (for example a binding that creates the JavaScript string from
them), avoids this.

**Reformatting** (parse and emit into a `std::string`), peak as a multiple
of the input:

| Input | libyaml | rapidyaml | igname |
| --- | ---: | ---: | ---: |
| Kubernetes manifests | 2.4x | 13.5x | 1.5x |
| JSON-like flow data | 3.0x | 27.0x | 1.5x |
| Text | 1.5x | 3.4x | 1.5x |

libyaml and igname stream, so their peak is mostly the output string (and,
as above, depends on how its growth falls; for the CI workflow corpus
igname's peak was 3.0x); rapidyaml holds the whole tree before it emits.

## Behavior notes

* igname is an event parser: it does not detect duplicate mapping keys or
  resolve aliases. Both are the handler's job, since the right behavior
  depends on the target representation.
* The explicit indentation indicator of a block scalar at document level is
  interpreted relative to column 0 (`--- |2` means two spaces), as libyaml
  does.
* Implicit keys are limited to 1024 characters by the specification; igname
  looks for the `:` of an implicit key within 4096 bytes.
* DEL, the C1 controls other than NEL, U+FFFE and U+FFFF are allowed only
  in quoted scalars, as the specification requires. Anywhere else (in
  comments, plain scalars, anchors, tags or directives) they produce
  `Error::kInvalidCharacter`.
* Inputs of 2 GiB or more fail with `Error::kInputTooLarge`.
* `%YAML 1.x` directives are accepted for any minor version; other major
  versions are rejected.

## License

MIT
