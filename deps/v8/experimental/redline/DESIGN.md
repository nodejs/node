# Redline design

This document describes how Redline works and why. It does not describe the commands.
[README.md](README.md) gives an overview and the build steps. [TUTORIAL.md](TUTORIAL.md) shows the commands.
[CONTRIBUTE.md](CONTRIBUTE.md) shows how to change each part.
Source paths are relative to `experimental/redline/`. Paths such as `test/mjsunit` are relative to the root of the V8 checkout.
`OUT` is the output directory of a session.

## 1. Goals

Redline is a coverage-guided JavaScript fuzzer for V8.
It mutates JavaScript programs, runs them in an instrumented d8, and keeps the programs that reach new code in V8.
It is C++ code in the V8 tree, so that the V8 team can own and change it. It builds on Linux only, because it uses Linux process and memory APIs.

1. **Understandable.** A V8 engineer can follow and debug every step.
2. **Changeable.** An engineer can change one step without changes to the other steps. Each decision is a strategy behind one interface.
3. **Configurable.** One configuration sets every part of a session. A preset is a configuration for one area of V8, for example Maglev.
4. **Plain JavaScript.** Redline imports any script that V8 parses, for example the tests in `test/mjsunit`.
   Each corpus program and each crash is a plain JavaScript file.
5. **Observable.** Each stage and each component reports statistics. A session writes an event log.
6. **Useful crash reports.** Redline groups crashes, makes reproducible crashes smaller, and searches for the conditions that reproduce the other crashes.

## 2. Principles

- **KISS.** The fuzzing loop is a fixed sequence of stages in plain C++ code. There is no plugin framework and no dynamic graph.
  Strategies make the decisions that can change from one session to the next.
- **DRY.** One interface and one registry template serve the four selection points.
  One configuration holds every setting, and the command-line flags are shorthands for its keys.
- **In-tree C++.** Redline builds with the V8 build files and links V8. The V8 parser in the Redline process is the syntax oracle.
- **No magic numbers.** A new number in a generator, a mutator or a reducer must be a tunable:
  a named number with a default, a range and one line of documentation (`core/tunable.h`).
- **Each component runs alone.** The shell (`redline shell`) applies one mutator, generator or reducer to one program.
  `redline mutate`, `redline minimize`, `redline exec` and `redline amplify` run one part on files.
- **Missing data is normal.** A stage must work, possibly with less effect, when optional data is missing.
  For example, a generator must also work at the start of a program, where no variable is visible.
- **Pinned behavior.** Golden traces record the picks of the default strategies and the output of each generator and mutator for fixed seeds.
  A change of behavior shows as a diff.

## 3. Terms

| Term | Meaning |
|---|---|
| target | The instrumented d8 that Redline runs. It speaks the REPRL protocol and writes edge coverage to shared memory. |
| worker | A thread that owns one target and runs the fuzzing loop. |
| program | A JavaScript program, held as a FAST tree and its printed source. Its tree and its source do not change. |
| FAST | The typed JavaScript AST of Redline (`fast/`). |
| corpus | The programs that Accept admitted. All workers share one corpus. |
| candidate | A program that reached new edges. Accept decides if it enters the corpus. |
| component | A generator, a mutator or a reducer. A component has a name, a description and statistics. Generators and mutators also have a weight. |
| strategy | A pluggable policy for one decision, for example the choice of the next seed. |
| prelude | JavaScript that Redline puts in front of each program when it runs the program. The corpus does not store it. |

## 4. Architecture

### 4.1 Code layout

| Directory | Contents |
|---|---|
| `main.cc`, `commands/` | The command-line tool, with one file per command. |
| `base/` | Flags, logging, JSON, files, subprocesses, and the V8 parser in the Redline process. |
| `exec/` | The REPRL client, the coverage map, the target options, and one plain d8 run for the amplify step. |
| `d8/` | The code that d8 links for Redline (`v8_redline=true`): the REPRL file descriptors, the `redline()` builtin and the coverage runtime. It started as a copy of `src/fuzzilli`. |
| `fast/` | FAST: the AST, the arena, the lexer, the parser, the printer and the scope analysis. |
| `core/` | `Program`, `Builder`, `Environment`, `Component`, the random generator, the selection interface and the tunables. |
| `generators/`, `mutators/` | The generators with their shared expression synthesis (`CodeGen`), the mutators, and the `SelfDiff` harness code of `redline selfdiff` (`mutators/self_diff.h`). |
| `corpus/` | The shared corpus and the seed and partner strategies. |
| `minimizer/` | The minimizer and its reducers. |
| `engine/` | The configuration, the stages, the fuzzer and its workers, the shared coverage, the crash signatures, the amplify step, the importer, exception salvage and the prelude. |
| `wasm/` | WebAssembly typing analysis, section, wire and invalid editing, opcode tables, typed synthesis, cache and canonicalizer guard. |
| `presets/`, `testdata/` | The presets, and the golden traces of the offline selftest. |

### 4.2 The fuzzing loop

```mermaid
flowchart LR
  init["Init (once)"] --> pick["Pick"]
  pick --> prefix["Prefix"]
  prefix --> mutate["Mutate"]
  mutate --> exec["Execute"]
  exec -->|"new edges"| accept["Accept"]
  accept -->|"admitted"| minimize["Minimize"]
  minimize --> publish["Publish"]
  publish --> more{"chain shorter than N?"}
  accept -->|"dropped"| more
  exec -->|"nothing new"| more
  exec -->|"crash"| triage["Crash triage"]
  more -->|"yes"| mutate
  more -->|"no"| pick
  triage --> pick
```

Init runs first (5.1). Then each worker runs this loop:

1. The worker picks a corpus program, the seed. While the corpus is small, it sometimes starts from the empty program (5.1).
2. It puts fresh value declarations at the top of the seed (the prefix, 5.3). The empty program also gets a prefix, unless `stages.prefix.from_scratch` is false.
3. It applies a chain of up to N mutations (`stages.mutate.consecutive`) and runs each result in its target.
   A result that runs without an error becomes the parent of the next link. After a failure or a timeout, the next link uses the same parent.
4. A result with new edges goes to Accept. If Accept admits it, Minimize makes a smaller copy, and Publish adds the copy to the corpus.
   The chain continues from the result as it ran, because minimization would remove material that the next mutations can use.
   With a coalesced commit (5.6), the admitted result can wait, and a later result of the chain can include its edges.
5. A result that crashes goes to crash triage, and the chain ends.
6. After N links, the worker picks a new seed.

### 4.3 Observability

- Each component counts its invocations, results, executions, outcomes, new edges and time (`core/component.h`).
  Each stage counts its invocations, executions, time, timeouts and successes (`engine/stages.h`). A session prints these tables at an interval.
- The event log `OUT/events.jsonl` has one JSON object per event. The `start` event records the effective configuration and the strategies.
  The `stats` event records the counters of the session and of the stages.
- Each stage has three switches. `log` writes one event per occurrence. `capture` saves the programs of the stage when a trigger fires.
  `stats` adds a row to the stage table.
- Each corpus file starts with its lineage: its origin, its parent and its position in the chain.

### 4.4 WebAssembly typing analysis

`wasm/typing.h` decodes a WebAssembly module with V8's in-process decoder and validator.
Only `.cc` files and internal headers under `wasm/` include V8 internal headers, so the rest of Redline uses plain Redline types.
`AnalyzeModule` returns a shared immutable `ModuleAnalysis`, or `nullptr` with an error text.
The analysis turns on all WebAssembly features (`WasmEnabledFeatures::All()`), so `d8` can still reject an accepted module when a `d8` flag is off.

- The result records the wire sections, the module item counts and each defined function with its signature, locals and body range.
  It also records module type definitions with V8 canonical type ids, tables with slot immutability, tags and declared `ref.func` targets.
  It also records imports, exports, memory and table limits and custom section names.
  A static call graph and protected loop-control flags guard synthesis and mutation against non-termination.
- For each instruction that V8 reaches, the result records its wire offset, byte length, full opcode, name, control depth, loop depth and operand stack types.
- Each function keeps its operand stacks in a deduplicated flat `stack_pool` under `wasm.typing.max_stack_pool_entries`, and records skipped unreachable byte ranges as `UnreachableGap` entries.
  If a module exceeds that pool budget or operand work budget, `AnalyzeModule` stops decoding early and returns `nullptr`.
  A gap can hold the `end` or `else` of a block, so a mutator must keep its bytes unchanged.
- `CheckFunctionBody` checks new body bytes against the decoded module with V8's `ValidateFunctionBody`, without registering canonical types.
  It enables staged and shipped features plus features detected in the original module, so an edit cannot introduce experimental or pre-staged features.
- `wasm/wire_builder.h` appends WebAssembly wire constants, types, code entries, and section frames.
- `wasm/wire_edit.h` replaces a byte range in one function body, appends extra `i32` locals when requested and updates the body size LEB128 and the code section size LEB128.
- `wasm/module_edit.h` rewrites and appends module sections in canonical order and keeps `DataCount` aligned with `Data`.
  It also parses and encodes `Type`, `Global`, `Table` and `Memory` sections and edits non-parameter local declarations in `Code`.
- `wasm/body_edit.h` builds, checks (with one re-analysis on stale epochs) and applies one function-body byte edit.
- `wasm/values.h` holds shared numeric encoding and interesting-value pickers for WebAssembly mutators and synthesis.
- `wasm/opcodes.h` groups zero-immediate opcodes by signature from V8's opcode table (`WasmOpcodes::Signature()` and `OpcodeLength`), and exports synthesis tables.
  It also decodes and encodes typed immediates, value types, block types and constant expressions.
- `wasm/synth.h` synthesizes typed WebAssembly instruction sequences from V8's opcode table with masked memory addresses and guarded integer divisors.
  It encodes supported single-result block types directly as value types via `EncodeSingleResultBlockType`.
  It also synthesizes GC operations, structured control flow with bounded loops, reference branches, acyclic calls, `try_table` handlers, and span wrappers.
  Additional family files synthesize atomic operations, bulk memory and table instructions, wide arithmetic, array segments and SIMD lanes.
  `wasm/synth_builtins.cc` adds typed calls to pure compile-time builtins (weight `0` by default), which stay safe inside loops and obey `SynthContext::allow_pure_builtins` and `allow_imported_string_constants`.
  Dedicated family files also synthesize custom descriptors, legacy exception handling, and, when enabled by the module, `stringref` instructions.

**Type canonicalizer limit and reset.** `DecodeWasmModule` registers new type groups in V8's process-global `TypeCanonicalizer`, which has a hard type limit.
The process-wide `TypingManager` reads the type count before each uncached analysis and guards the table with a shared/exclusive lock.

- The `wasm.typing.type_limit` tunable sets the type threshold, `wasm.typing.allow_reset` controls resets and `wasm.typing.max_cache_entries` with `wasm.typing.max_cache_bytes` bound the process-wide LRU cache.
- Type sections above the small-module type bound serialize under an exclusive lock and refuse before exceeding V8's `TypeCanonicalizer` capacity.
- At the threshold, if `wasm.typing.allow_reset` is nonzero and V8 has no live native module, the manager takes an exclusive lock.
- Under the exclusive lock, it empties the cache, resets V8's type table and increments the epoch.
- Analyses from an older epoch stay readable, but `CheckFunctionBody` reports them as stale.
- When resets are off or V8 has a live native module, the manager refuses the analysis with a reason and keeps the process alive.
- Section 14 covers the WebAssembly fuzzing pipeline, secondary parsers, termination guards, state isolation, selection rules, and coverage tools.

## 5. Stages

The worker loop in `engine/fuzzer.cc` calls the stages in a fixed order. The stages delegate their decisions to strategies and components.
The stage statistics use the names `pick`, `prefix`, `mutate`, `check`, `minimize` and `publish`. `check` is the determinism check of Accept.

| Stage | What it does | Configuration |
|---|---|---|
| Init | fills the corpus with imported files, or lets the workers generate programs | `init` |
| Pick | picks a seed and, for `Splice` and `Combine`, a partner | `selection.seeds`, `selection.partners` |
| Mutate | adds a prefix, then applies a chain of mutations | `selection.mutators`, `selection.generators`, `stages.prefix`, `stages.mutate` |
| Execute | runs a program in the target of the worker | `d8`, `d8_args`, `timeout_ms` and other target keys |
| Accept | decides if a candidate enters the corpus | `accept`, `stages.check` |
| Minimize | makes a new corpus program or a crash smaller | `stages.minimize`, `crash_minimizer` |
| Publish | adds the program to the corpus and saves it | `stages.publish` |
| Crash triage | groups, reproduces, amplifies, minimizes and saves crashes | `amplify` and the crash keys |

### 5.1 Init

The `init` block selects one of two strategies:

- `import` loads JavaScript files (`paths`). With `keep: new-coverage`, a file stays only if it runs without an error and reaches new edges.
  With `keep: all`, each file that runs without an error stays. Use `keep: all` to continue a session from its corpus directory.
  With `keep: all`, the determinism check runs a file only `import_reruns` times again, not `min_reruns` times, because the files passed the check in an earlier session.
- `generate` imports nothing. Its parameter `programs` sets `initial_programs`.

While the corpus has fewer than `initial_programs` programs, a worker starts a chain from the empty program with a probability of one half.
It always does so while the corpus is empty. This rule also applies after an import.
A chain from the empty program starts with a prefix, like a program of Fuzzilli's `GenerativeEngine`. Then the first generators have values to use.
The chain uses only the `CodeGen` mutator until 3 of its results run without an error, so a new program gets several rounds of generated code.
`stages.prefix.from_scratch` and `stages.mutate.scratch_codegen` change these two rules.

The importer replaces top-level `load()` and `d8.file.execute()` calls with the statements of the loaded file, so that each program is self-contained.
It removes the loads of `mjsunit.js`, because the prelude supplies their functions. It also removes the loads that it cannot resolve.
The V8 parser in the Redline process checks each imported file before the file runs in a target.
If an import execution fails with an OOM or Wasm trap-handler error (`IsImportOomError` in `engine/fuzzer.h`), Redline replaces the target process. Later imports then run in a clean process.

### 5.2 Pick

Pick chooses the next seed. For `Splice` and `Combine`, it also chooses a partner: a second corpus program that supplies code.
The seed strategy and the partner strategy share one registry. The corpus calls them with its lock held, so they can keep plain state.

| Strategy | Picks |
|---|---|
| `uniform` | each program with the same probability. This is the default seed strategy. |
| `recency` | a part of the picks from the newest programs, and the other picks uniformly |
| `tournament` | the program with the fewest picks among a few random programs |
| `productive` | the program with the most children among a few random programs |
| `rarity` | the program with the highest energy (see below) |
| `uniform-partner` | a random program other than the seed. This is the default partner strategy. |
| `rarity-partner` | the program with the highest energy among a few random programs |

The `rarity` strategy prefers programs that reach rare edges, run fast, are small and had few picks (`corpus/corpus.cc`):

```text
energy(p) = rarity(p) / ((age(p) + 1)^age_exponent * (1 + ln(size(p))^size_exponent) * (1 + (exec_time_ms(p) / time_unit_ms)^time_exponent))
rarity(p) = sum over the tracked edges e of p with count(e) < rare_edge_limit (or IsTarget(e)) of w(e) / count(e)^rarity_exponent
```

- `count(e)` is the number of corpus programs that reach edge `e`. Target features stay active past `rare_edge_limit`. The age grows with each pick.
- A new corpus program records its rarest features from its full edge set (5.7), or from its new edges if the set is missing. Target features come first so the per-program cap does not drop them.
- The edges of a reproducible crash count as one more program. This lowers the energy of the programs that lead to a known crash.
- An indexed max-heap tracks active seeds with positive energy, and reverse edge trackers update affected seeds when edge counts grow. Seeds whose energy reaches 0 leave the active heap while their corpus entries and lineage stay intact.
- `PickPreferred` inspects candidates without changing heap order, `age`, or `picks`, and updates only the returned seed.
- `rarity-partner` draws uniformly from active seeds in constant time and falls back to the full corpus only when no other active seed exists.
- Each worker holds a `SeedLease` during a mutation chain so concurrent workers prefer unleased frontier seeds. When workers hold leases on all active seeds, the picker falls back to the best leased seed.
- `OnOutcome` tracks parent fertility. Optional parameters `max_memory_trees`, `jit_seed_boost`, and `fertility_weight` ship off by default (`0`, `1`, and `0`).

### 5.3 Mutate

A **generator** makes new statements for one insertion point. It declares what its code needs from the context, for example a loop for `continue`.
Redline uses a generator only where the context allows it. Generated code uses only the variables that are visible and initialized at that point.
Like Fuzzilli's `CodeGenMutator`, `CodeGen` also inserts into existing class bodies and object literals. At such a member slot, only the member generators `ClassMember` and `LiteralMember` run.

**Facts about variables.** A variable has a coarse type guess (`JsType`) and an `is_namespace` flag for module namespaces. The `Builder` also keeps facts about variables (`BindingInfo`): the parameter types of a function or class constructor, and the property keys of a value.
Generators record the facts for the variables that they declare. For earlier variables, the `Builder` derives facts from the tree and keys them by declaration identifier so modules do not collide.
A new function gets parameter types that enough visible variables have, as in Fuzzilli. Calls then pass values of these types, so that the function gets stable feedback.
`JitOptimize` and `LazyDeopt` reuse at most two argument lists for the warm-up calls and the optimized call. `HotLoop` calls a function 100 times with the same arguments.
`JitOptimize`, `JitBaseline` and `HotLoop` can also compile a method, a getter, a setter or a class constructor of a visible variable.
The calls then use the receiver (`o.m()`, `get.call(o)`, `new C()`). Thus `this` and the home object have their usual values in the compiled code.

A **mutator** changes a program. Mutators insert generated code (`CodeGen`, `JitStress`, `JitCompound`, `WasmInsert`, `WasmJsDrive`) or change code in place (`Input`, `Operation`, `Expression`, `PropertyAccessor`, `Call`, `CallSiteStress`).
Other mutators copy code from a partner (`Splice`, `Combine`), change the structure (`Wrap`, `Duplicate`, `Reorder`), or ask the target (`Explore`, `Probing`, `Fixup`).
`WasmInvalid` has weight 0 by default and writes a typed invalid `WasmBytesLiteral` inside a guarded try block (`wasm/invalid_edit.h`).
`WasmInsert` has weight 0 by default and inserts typed instruction sequences into reachable points of one `WasmBytesLiteral` function body.
It inserts void sequences, transforms the stack top, replaces leaf values or wraps a contiguous instruction span in a control block.
Each candidate edit goes through `CheckFunctionBody` before `WasmInsert` accepts it.
`WasmJsDrive` has weight 0 by default and inserts plain JavaScript statements that drive an existing `WasmBytesLiteral` module.
It lives across `mutators/wasm_js_drive*.cc` with shared AST and binding helpers in `mutators/wasm_drive_helpers.h`.
It analyzes the module bytes at mutation time and picks a tunable-weighted drive mode.
The core modes cover optimized JS callers, tiering and deopt calls, multi-instance resource sharing with GC operations, compile and serialization paths, and JSPI.
The facility modes cover worker threads, buffer and table life cycles, module and code GC, exceptions and stacks, and `d8` debugger and profiler hooks.
Only `module_lifecycle_weight` among the facility modes defaults to 1.
The other facility mode weights and `tier_debug_chance` default to 0 because they add non-determinism or keep debug state.
Older `d8` builds do not clear Wasm debug state during REPRL resets.
A later `Splice` edit can drop `%WasmLeaveDebugging()` and keep the worker in debug mode.
REPRL resets also do not remove the isolate listener added by `%EnableCodeLoggingForTesting()`, so `code_logging_chance` defaults to 0.
The `js-inline` mode (`js_inline_weight` defaults to 0) exercises JS-to-Wasm and Wasm-to-JS inlining, OSR callers, eager deopts, GC roundtrips and well-known imports.
The `cross-link` mode (`cross_link_weight` defaults to 0) links imports across Wasm modules and top-level JavaScript functions.
It also tests special callable shapes and evil return values (`evil_import_chance`).
`WasmJsDrive` stops early when existing modules, Wasm bytes or driver blocks exceed the `max_program_*` tunables.
REPRL resets also leave `d8.test.FastCAPI` call counters unchanged, so drivers do not read those counters.
`WasmModuleEdit` has weight 0 by default and applies custom metadata, `stringref`, and subtyping gap edits to one `WasmBytesLiteral` module.
Each candidate passes full `AnalyzeModule` validation.
`ModuleGraph` (`mutators/module_mutators.h`) has weight 0 by default and mutates multi-part `d8 --bundle` ES module graphs.
`DynamicImport` (`generators/module_generators.h`) has weight 0 by default and generates dynamic `import()` calls with optional import attributes.
`redline mutate --list` shows the mutators and generators with their weights. A weight of 0 disables a mutator or a generator.

**Donor material bank.** With `--material=PATH`, Redline parses donor `.js` files into `MaterialBank` (`corpus/material.h`) without executing them, and feeds their `// Flags:` into the imported flag pool.
`Splice` and `Combine` can pick partners from `MaterialBank` (`material.partner_chance`).
A chain can also start from a `Fuse` root (`material.fuse_chance`).
`Fuse` compacts and merges 2 or 3 donors with renamed bindings, `try/catch` guards and cross-donor glue statements.

One link of the chain works like this:

1. The mutator strategy picks a mutator. A mutator that needs a partner is eligible when the corpus has at least two programs or the session has a `MaterialBank`.
2. `ApplyMutation` copies the tree of the parent. The mutator edits the copy through a `Builder` (9.3).
   It makes from one change up to its own maximum, or exactly `stages.mutate.rounds` changes if that value is above 0.
3. If the mutator finds nothing to do, the link costs no execution. Like Fuzzilli's `MutationEngine`, the worker then picks a mutator again for the same link, at most 3 times (`noop_retries`).
   Otherwise, the worker prints the tree and runs the source.
4. After a runtime exception, exception salvage (`engine/salvage.h`) can wrap the throwing statement in `try/catch` and run a copy once (`salvage.*`, default `salvage.chance` 1, set to 0 by built-in presets).
   A salvaged pass or crash replaces the failed mutant.
   If the failed run found no new edges and the throw is directly in the last top-level statement, no wrap can run more code. Then the worker does not run the copy (`salvage_skipped_tail`).

**Focused chains.** With `stages.mutate.focus_chain` above 0, a worker focuses a chain on one function body with that probability.
It prefers functions that contain a loop, run in a loop, or pass to optimization natives.
If the function has no optimization call or calling loop yet, the first link adds one before the remaining links edit the body.
When a mutator finds no candidate in the focused subtree, it falls back to the full tree.

**Prefix.** The prefix gives the mutators new values to work with. It uses only generators whose code cannot throw,
because an exception in the prefix would make each result of the chain fail. Minimize removes the values that a new corpus program does not use.
The `Prefix` mutator makes the prefix. Its weight is 0, so that the mutator strategy does not pick it.
It sets `GenContext::cannot_throw`. Then `CodeGen` makes only variables and literals as values, without operators, calls or constructors.
The prefix values are primitives, arrays, objects, regexps, symbols, typed arrays, functions and templates.
`generators/values_generators.cc` adds builtin instances, constructor functions, iterables and disposables.
It also adds resizable buffers and special values such as `%GetHoleNaN()`.

**Runtime-assisted mutators.** A type guess from the source does not tell which properties a value has. `Explore` and `Probing` ask the target instead.
They insert probes, and the worker runs the instrumented program once with a helper script in front.
The timeout is `explore.timeout_factor` times the target timeout (default 4, set to 1 by built-in presets).
The helper writes its findings to the fuzzout channel. The mutator turns the findings into ordinary code and removes the probes.
`Explore` examines a variable and does an action that fits its value. `Probing` installs properties that the program asks an object for but the object does not have.
`Explore` passes a strict-mode flag so frozen objects and namespaces avoid invalid strict writes while sealed objects keep writable stores.
`Explore` skips `import defer` namespaces at their import declaration by default (`mutators.Explore.defer_namespace_chance`). `Probing` skips all module namespaces because `Object.setPrototypeOf` throws on them.
As in Fuzzilli, the probes of `Explore` and `Probing` go right after the definitions of some variables. A cap and a lower cap in loop bodies limit their number.
There are no probes in a function that the program gives to `new Worker(...)`, because the helper does not exist in the worker.
`Fixup` removes the `try/catch` guards of exception salvage whose handler does not run. A body that declares `let`, `const`, `class` or a function stays in a block.

**Environment.** Generators use a hand-written model of the globals, methods and runtime functions of d8 (`core/environment.h`).
The typed part of the model (`core/environment_typed.cc`, after Fuzzilli's JavaScriptEnvironment) gives a builtin its full parameter list.
A parameter can be an index, a length, an integer range, an iterable or a callback.
It can also be an enum string, an options bag or an instance of a builtin type.
`CodeGen::ArgumentFor()` uses a visible variable of the kind, or it makes a value of the kind (`generators/codegen_typed.cc`).
At the start of a session, one target runs an introspection script that lists its globals and their members.
With this list, the `DiscoveredApi` generator and `Explore` also reach builtins that the model does not describe.
Where the model knows the signature of a discovered callable, `DiscoveredApi` uses it instead of the arity that the target reports.
The deny list of the script also removes members that end the process, for example `d8.terminateNow`.

**Members.** Classes, object literals and property accesses draw member names from small shared pools (`generators/members.cc`).
The Builder also knows the keys of a value (`core/known_keys.cc`). These keys come from object literals, classes, intra-bundle module and JSON exports, and `x.p = v` stores on non-namespace bindings.
An epoch-cached `ModuleIndex` stores bundle paths, export tables, and memoized import resolutions under the `codegen.known_keys.*` depth and JSON size caps.
`Property()` and `MethodCall()` use these keys, so that many accesses find a real member.
`CodeGen::TypedReceiver()` and typed `PropertyLoad` cover module namespaces. Strict mutating generators redirect away from namespaces while keeping a try-guarded tail (`codegen.namespace.mutation_tail_chance`).
`PrivateAccess` and `SuperAccess` use the private names of the enclosing classes and the home object of the enclosing method.

**Strategies.** `weighted` is the default: one weighted random draw among the eligible components.
`adaptive` moves the weights toward the components with a higher recent yield (`core/adaptive_selector.h`).
With `reward: edges`, the yield is new edges per target execution spent. These executions include the reruns, the minimizer tests and the crash triage of the results.
The weight stays between `min_factor` and `max_factor` times the base weight, because the yield of a component changes as the corpus grows.

**Swarm testing.** With `"selection": {"swarm": true}` or `--swarm`, each worker except worker 0 multiplies the mutator and generator weights by its own mask (`core/swarm.h`).
The mask keeps a random part of the generators (`selection.swarm.keep_prob`) and gives each kept generator a factor between 1 and `selection.swarm.max_boost`.
The mask always keeps the core generators (`SwarmCoreGenerators()`), so that each worker can make valid programs.
The mask also gives each mutator a factor between 0.5 and 2. Sometimes it turns on one structural mutator with weight 0, for example `Wrap`.
A worker draws a new mask from the session seed, its worker number and its epoch after each `selection.swarm.epoch_execs` fuzz executions.
The mask multiplies the weights of the shared strategy, thus `adaptive` still learns from all workers. Worker 0 uses no mask and keeps all generators.

### 5.4 Execute

The target is the fuzzing build of d8, which has sanitizer coverage and the REPRL interface. [TUTORIAL.md](TUTORIAL.md) shows how to build it.
This build uses `v8_redline=true`. Then d8 links `d8/` instead of `src/fuzzilli`, and V8 uses the code paths of `v8_fuzzilli=true`.
Redline also runs a d8 built with `v8_fuzzilli=true` and without `v8_redline`.
Redline starts the target once and sends it many programs over the REPRL protocol (`exec/reprl.h`).
The target gets two control pipes and two data channels.
One data channel carries the script. The other carries the text that the script sends back through the builtin `redline('REDLINE_PRINT', text)` or `fuzzilli('FUZZILLI_PRINT', text)` (fuzzout).
For each execution, Redline writes the script, sends a command and waits for a status word, the death of the target or the timeout.

| Outcome | Meaning |
|---|---|
| `succeeded` | The script ended with status 0. |
| `failed` | The script ended with an uncaught exception or a nonzero exit status. |
| `crashed` | The target died from a signal. |
| `timed_out` | The script ran longer than the timeout. Redline kills the target. |

- Redline replaces the target after a timeout, after a crash and after `max_execs_before_respawn` executions. This limits the state in one process.
- With tunable `target.respawn_after_isolate_mutation` (default `0`), Redline also replaces the target when a completed execution calls an isolate-mutating runtime native (`CallsIsolateMutatingNative` in `engine/fuzzer.h`).
- With `randomize_d8_flags`, each new target process gets a random set of extra d8 flags, for example `--maglev-assert` or `--maglev-non-eager-inlining` (`engine/d8_flags.h`).
  `d8_flag_profile` selects the flag list: `maglev` (the default), `turbolev`, `runtime`, `fuzzilli` or `fuzzilli-wasm`. The `turbolev` list has Turbolev, Turboshaft, Turbofan verifier and inlining-limit flags.
  The `fuzzilli` list draws the non-Wasm flags of the V8 profile of Fuzzilli with the same probabilities, ranges and conditions. The `fuzzilli-wasm` list also draws the Wasm flags of that profile.
  The `maglev` and `turbolev` lists also have tier-up, deoptimization, CPU feature and garbage collection flags from the V8 profile of Fuzzilli and the fuzz configurations of V8.
  The `runtime` list has only the flags of these lists that do not act on a JIT tier. Examples are inline cache, lazy parsing, bytecode and garbage collection flags. It has no flag of the base d8 flags.
  In `maglev`, `turbolev` and `runtime`, the probabilities and value ranges are tunables (`flags.*`). The `fuzzilli` lists keep the fixed numbers of Fuzzilli instead of tunables.
  `tools/d8_flag_sync.py --profile=fuzzilli --fuzzilli=PATH --strict` compares the table of the `fuzzilli` lists with a Fuzzilli checkout. `--check-d8=D8` finds the flag names that a d8 binary does not have. The random flags come before the other d8 flags, so that a flag of the configuration wins.
  Accept, Minimize and crash triage keep the flags of the process that ran the program, also in a new process.
  These steps run most executions, so most respawns keep the flags. Thus the worker replaces a process at the end of such a step if its flags ran `max_execs_before_respawn` executions.
  The crash report, the `crash` event and the `corpus_add` event record the random flags (`d8_random_args`).
  With `d8_trials` (`--d8-trials=PATH`), each draw also adds the d8 trials of a `clusterfuzz_trials_config.json` file of V8, with their probabilities and their `contradicts` lists.
  In normal mode, a draw can start from the `// Flags:` set of an imported test (`flags.imported_chance`).
  It can also start from a random flag set that found more new edges than the mean (`flags.affinity_chance`).
  The importer removes the `// Flags:` flags that `tools/clusterfuzz/js_fuzzer/exceptions.js` rejects (`IsAllowedTestFlag`).
  It also removes the flags that write logs or traces, or suppress failed checks.
  `Program::flags` keeps resource-limit flags for that seed, and `FilterImportedFlags` removes those limit flags before `RecordImportedFlags` adds a set to the shared pool.
  A mutant gets the flags of its parents (`Program::flags`, at most 6). A worker prefers a seed that shares a flag with its process (`flags.seed_affinity_tries`).
  Redline saves `Program::flags` in the `// redline-flags:` comment of a corpus file (5.7). A program that Redline reads again from `DIR/corpus` gets these flags back.
  If a process with new random flags stops before its handshake, Redline starts it again without them. `D8FlagBlacklist` then blocks the flag that stopped it for the rest of the session. A pinned process keeps its flags.
- After an infrastructure failure, Redline tries the execution again once with a fresh target. A script larger than the REPRL channel limit fails at once without a retry. Ten such failures in a row stop the session.
- At the start, `redline fuzz` makes the target fail a CHECK and a DCHECK on purpose (`Fuzzer::CheckTargetCrashes`), like the startup tests of Fuzzilli.
  If the CHECK does not crash the target, the session does not start. If the DCHECK does not crash it, the session also does not start.
  With `--allow-no-dcheck`, Redline only writes a warning for the DCHECK.
  With `--hole-fuzzing`, `--sandbox-fuzzing`, `--sandbox-trap-fuzzing` or `--sandbox-testing` in the d8 flags of the target, a failed CHECK or DCHECK does not crash d8. Then Redline does not do these tests (`FiltersCrashProbes`).
  Startup initialization and crash probes use a 10 s minimum timeout (`kInitTimeoutUs` and `kCrashProbeTimeoutUs`), so short timeouts do not stop loaded targets.
- A session uses a short timeout (`FuzzConfig::Load` in `engine/config.cc`), because a mutant that runs longer is almost always an endless loop.
  `import_timeout_ms` (`--import-timeout-ms`, default `0` uses `timeout_ms`) sets a separate timeout for seed import.
  It applies to import execution, determinism checks, import minimization, and edge checks.
- By default, the target decides if a program is valid: an uncaught SyntaxError without a stack frame marks it invalid.
  With `syntax_check`, the V8 parser in the Redline process checks each mutant first.
- The default prelude defines the mjsunit assertion functions so that they do not throw.
- With the tunable `prelude.on_demand`, a program gets only the statements of the default prelude that it can use (`OnDemandPrelude` in `engine/prelude.h`).
  Then the target compiles and runs less code in front of each program.
  On demand works only with the default prelude (white space at the start and at the end does not count).
  Each other prelude stays whole for each program, with a warning.
  Redline splits the default prelude into its top-level statements.
  A program gets the statements that declare a name of its text, the statements that extend that function, and the statements that they use.
  It also gets the statements that declare no name, because they can change global state.
  The declarations for `promiseTestChain` and `$262` call functions that change no state that a program reads without the name, so they go only with their names.
  If you change the default prelude, run the whole-against-on-demand comparison on a corpus again.
  The search reads the text of the program, so a name in a string also counts.
  A program can also compute the name of a global when it runs.
  Thus a program gets the whole prelude if its text has `eval`, `Function`, `globalThis`, `Realm`, or `this` as a value (not `this.name`).
  The value 2 of the tunable turns off this rule.
  The rule does not find each way to a global.
  Known limits are `$262.global[name]`, `$262.evalScript(text)`, and `assertThrows(text)` or `assert.throws(error, text)` with a computed text.
  More limits are `f.constructor(text)` for a function `f`, `this.valueOf()[name]`, and `Error.prepareStackTrace` with `getThis()`.
  A program that gets a prelude name only in one of these ways does not get the statement of the name.
  The same program always gets the same script, also in the crash steps.
  `redline exec`, `redline replay`, `redline minimize` and `redline mutate` use the tunable. For the same text, they make the same script as a session.
  The runtime of a runtime-assisted mutator stands in front of its instrumented program. The fallback rules do not apply to the text of this runtime.
  `redline minimize` runs the printed program. There the printed runtime is not this text, so the rules apply to it and the program can get the whole prelude.
  `redline exec` and `redline replay` run the text of the file. The names in the comment lines at the start of a crash file count, so the file can get more statements than in the session.
  `redline shell` and `redline amplify` do not use the tunable. They put the whole prelude.
  The stats event has the counters `prelude_scripts`, `prelude_statements` and `prelude_whole_<rule>`.

**Coverage.** Each target has its own coverage map: POSIX shared memory with a header and one bit per edge (`d8/cov.h`).
The header has the mode of the instrumentation, the number of edges, the regions and the build ID of d8.
The regions are the code edges, the builtins blocks and the optimized code features of `--fuzzilli-enable-optimized-code-coverage`.
All three modes of `sanitizer_coverage_flags` (`trace-pc-guard`, `inline-bool-flag` and `inline-8bit-counters`) use this header. With `inline-8bit-counters`, d8 writes one counter per edge instead of one bit.
When a target starts again, Redline compares its header with the header of the first process, so a different binary stops the session.
Redline clears the bitmap before each execution and reads it after the execution.
Only successful executions count for coverage, so the corpus holds only programs that run to the end. Crashes have a separate set of crash bits.
All workers share one map of the edges that the session found (`engine/shared_coverage.h`).
A worker claims new edges with atomic operations, so two workers never claim the same edge. If no corpus program results, the worker gives the edges back.

**Fuzzilli targets.** After the REPRL handshake, Redline detects the layout of the shared memory (`--target-kind=auto|redline|fuzzilli`, or `target_kind` in the configuration).
A d8 built with `v8_fuzzilli=true` writes a 4-byte edge count at offset 0 and one bit per edge from offset 4 (`src/fuzzilli/cov.cc`).
It writes no region table, no coverage counters and no build ID.
Thus all its edges count as code edges, and `--targets` stops with an error.
With `--fuzzilli-enable-optimized-code-coverage`, the target adds `kFuzzilliNumOptimizedCodeEdges` (32768) optimized code features after the code edges.
A process can run with this flag if it is a fixed d8 flag, or with random d8 flags.
Then `CoverageMap` keeps a `kOptimized` region for these features after the code edges.
Each new process must report the same code edges, plus 32768 if it runs with the flag. Any other edge count stops the session (`exec/coverage.cc`).
Thus processes with and without the flag share one map, and Redline uses the optimized code features as in a Redline d8.

**Optimized code features.** The flag `--fuzzilli-enable-optimized-code-coverage` turns them on.
Maglev and Turbolev then hash each chain of up to 3 graph nodes, a node and its inputs (`Graph::ExtractOptimizedCodeCoverage`).
d8 sets the feature of each hash in the last region of the bitmap.
Redline uses these features in the same way with one bit per edge and with counters.
The `cov` percentage does not count them, and the status line shows them apart (`opt`).
They weigh in the rarity strategy (`--optimized-weight`, `corpus/feature_weights.h`).
They do not make a candidate by default, and the minimizer does not keep them.
With `coverage.opt_admit_workers_fraction` (`--opt-admit-workers-fraction`) above 0, that share of the workers (rounded up) also keeps a program for new optimized code features alone.
The other workers only weigh these features. The default is 0, because a corpus that admits them on all workers grows fast.

**Coverage counters.** A d8 built with `sanitizer_coverage_flags="inline-8bit-counters,pc-table"` writes one counter per edge instead of one bit (`d8/cov.cc`).
After each execution, `CoverageMap::Refresh()` builds a derived bitmap.
It has one bit for each edge that ran, plus eight bucket bits for each watched edge (AFL's hit count buckets).
A bucket bit is a feature like an edge, so the rest of Redline (accept, reruns, minimizer, corpus) sees one bitmap.
The watched edges are the targets of change-based fuzzing and the optimized code region.
The `cov` percentage does not count the bucket features. The status line shows them apart (`buckets`).
Crash deduplication uses the edges only.

**Change-based fuzzing.** `tools/edge_map.py` maps each edge of a counters build to a source line (the PC table of d8 and `llvm-symbolizer`).
`tools/change_targets.py` maps a git diff to target edges: the edges on changed lines (weight 1.0) and the other edges of the changed functions (weight 0.3).
Only edges that can run without a failed check are targets.
The script removes the edges of check reporting and library code (by their source frames).
It also removes the edges of blocks that only lead to a fatal error (by the machine code, with `llvm-objdump`).
`redline fuzz --targets=FILE` watches the targets and gives them a large weight in the rarity strategy (`corpus/feature_weights.h`):
`w = region weight × (1 + target_boost × target weight) × bucket factor × focus factor`.

The targets file also has a focus: the code of the directories of the changed files, for example `src/maglev/`.
An edge is in the focus if one of its frames is in such a directory, or if its function has such an edge.
With a focus, Redline keeps a new program only if it has a new feature in the focus.
With `coverage.drop_unfocused: false`, Redline also keeps a program whose new features are all outside the focus. The focus then only lowers their weight.
These features are the focus edges, the target edges and their buckets.
Without a focus, non-target optimized code features still stay outside corpus admission.
The other new features of the program stay claimed, but they do not make a candidate.
Thus the corpus grows only with programs that do new things in the changed component, and the minimizer works only for them.
The focus factor is 1 in the focus and `unfocused` (default 0.1) outside it.
The status line shows `focus found/total` and `target found/total (line found/total)`.

### 5.5 Accept

Accept decides if a candidate enters the corpus. It has two parts:

1. **Criterion.** The `accept` block names the criterion. The only criterion is `new-edges`:
   a result is a candidate if it claims at least one edge that the session did not find before.
2. **Determinism check** (`stages.check`). The target is not deterministic, because concurrent compilation and garbage collection change the edges of a run.
   Thus Redline runs the candidate again:
   - It runs the candidate at least `min_reruns` times, and until the set of new edges stays the same for `min_stable_reruns` runs.
   - If no new edge failed a check before (`SharedCoverage::AnyFlaky`) and no rerun loses an edge, `clean_min_reruns` runs are sufficient (`clean_checks`).
   - An edge that a rerun does not reach leaves the set. Redline gives the edge back, so that a later program can claim it.
   - An edge that fails the check `flaky_threshold` times stays claimed. It costs no more reruns, and it does not count as coverage.
   - If a rerun fails, or if the set does not settle within `max_reruns` runs, Redline drops the candidate.
     Its remaining edges go back without a flaky count. Only an edge that a successful rerun does not reach is flaky.
     A rerun that times out or crashes says nothing about the edges.
   - A seed strategy such as `rarity` needs all edges that the program reaches in at least 2 runs (`hit_edges`).
     Redline records the edges of the check runs, or of the last kept probe and of the verification run of a minimized program.
     Thus Publish runs a program again only if Redline recorded fewer than 2 runs.
     Publish removes the suppressed flaky edges from `hit_edges`.

**The oracle.** When Accept admits a program, it also sets the property that Minimize must keep.
For `new-edges`, the property is "the program runs without an error and reaches all its new edges that survived the check".
Accept computes this property once and freezes it. The property does not depend on the corpus at a later time.

This rule keeps Minimize generic. Minimize sees only an oracle, not the criterion.
Thus a reducer must work with any oracle, and a new criterion must supply its own frozen oracle.

### 5.6 Minimize

Minimize makes a program smaller while its oracle stays true.
For a crash that reproduces alone, the oracle is "the program crashes with the same signature", so the minimizer cannot move to a different bug.

| Reducer | What it removes or replaces |
|---|---|
| `statements` | balanced contiguous blocks on medium or large statement lists, then single statements from the end |
| `unwrap` | a block, an `if`, a loop, a `try` or an immediately invoked function, replaced by its body |
| `lists` | call arguments, array elements, object properties, class members, declarators and parameters |
| `expressions` | an expression, replaced by one of its operands or by a constant |
| `truncate` | all top-level statements after the shortest prefix that keeps the oracle true |
| `dataflow` | the top-level statements that the rest of the program does not use, from a def-use graph of the scope analysis |

The default order is `dataflow`, `statements`, `unwrap`, `lists`, `expressions` (`Minimizer::DefaultOrder`). `stages.minimize.reducers` sets another list.
Each time that `expressions` starts on a corpus program, it uses at most `expressions_share` of the remaining tests.
It also stops after `minimizer.expressions.max_consecutive_failures` rejected probes in a row.
The crash minimizer sets `expressions_share` to 1, so it keeps `expressions` uncapped.
The def-use graph only proposes a cut. The oracle decides, because globals, prototypes or getters can connect statements that share no binding.

- The minimizer runs its reducers in rounds until a round changes nothing or the budget ends.
  A reducer edits the tree and asks the oracle. If the oracle says no, the reducer undoes the edit.
- The budget limits the tests, the time and the rounds.
  For corpus programs, the minimizer scales the test cap to `target_time_ms` divided by the measured probe run time, down to `min_tests`.
  The crash minimizer sets `target_time_ms` to 0 so crashes stay uncapped.
- On medium and large statement lists, `statements` tries balanced contiguous blocks from the end down to `minimizer.statements.min_chunk_size`.
  It stops chunking early when `minimizer.statements.max_empty_levels` levels in a row keep no cut, then sweeps single statements.
- Each test has a short timeout from the run time of the program (`probe_timeout_*`), because a reduction can make an endless loop.
  After each kept reduction, the timeout follows the run time of the probe of that reduction (`probe_timeout_tighten_*`).
  The timeout does not become longer than the first timeout.
  For the same reason, `expressions` replaces a loop condition only with `0`.
- The result must pass the oracle again in one of `verify_attempts` runs. If it does not, Redline keeps the original program.
- **Coalesced commit** (`stages.mutate.coalesce`). A chain keeps at most one admitted result pending. A later admitted result replaces it if each run of its check reached all pending edges.
  Then one minimization keeps the edges of both, and the corpus gets one program. Each result gets credit for its own edges and a part of the minimization executions.
  The check of the later result never marks or releases a pending edge. If the later result misses a pending edge, or a limit (`max_coalesce_*`) stops the merge, Redline publishes the pending result first.
  The worker also publishes the pending result before `Combine` adds an other program.
  It publishes it when the chain ends for any reason: the end of the chain, a crash, a stop request or an error.
  While a result is pending, the random d8 flags of the target stay the same. A `Fuse` root is never pending.
- The crash event and the crash report record the stop reason of a minimization (`min_stop`): `fixed_point`, `budget` or `rounds`.
  `skipped` tells that the minimizer did not run, and `stopped` tells that the session stopped during the minimization.

**Crashes.** For a crash that reproduces alone, the minimizer reduces one tree of the prelude and the program.
Redline parses the prelude, a new line and the program into this tree.
With `prelude.on_demand`, the tree has the part of the prelude that the program got.
The tree prints to a script that is equivalent to the script of the target, but not always the same text.
The tests run the printed script without the prelude in front.
Thus the minimizer also removes the prelude statements that the crash does not need.
A crash uses all reducers, `dataflow` first: `dataflow`, `statements`, `unwrap`, `lists`, `expressions`, `truncate` (`Minimizer::CrashOrder`).
`crash_minimizer.reducers` sets another list, and an empty list gives this order. `stages.minimize.reducers` does not apply to crashes.
With one test, `dataflow` can remove a group of prelude statements that the program does not use.

- Before the minimization, the printed tree must crash with the same signature in one of `verify_attempts` runs.
- The minimizer reduces the program alone, behind the exact prelude that each candidate gets, if one of these conditions is true:
  - The prelude is empty.
  - The prelude or the program does not parse.
  - The prelude continues into the program, for example `var a = f` and `(1);`.
  - The printed tree does not crash with the same signature.

  Then Redline writes no `NAME.repro.js`. The `min_tree` value of the report and of the crash event gives the reason.
- The minimized script goes to `NAME.repro.js`, after two comment lines: the signature and the d8 command. The d8 command has absolute paths. d8 runs this file without the prelude.
- Then Redline removes the d8 flags that `NAME.repro.js` does not need. It removes chunks of halving size from the flags of the target, down to single flags.
  A list of flags passes if the script crashes with the signature in each of `crash_flag_runs` fresh plain d8 processes.
  `--allow-natives-syntax` stays if the script calls a runtime function with `%`. `--bundle` stays if the script uses `d8 --bundle` markers. A flag that the script needs to parse stays, because the script cannot crash without it.
  `--single-threaded` and `--random-seed` always stay, because they make a plain d8 run more deterministic. `--stress-runs` and `--fuzzing` also always stay.
  The search stops after `crash_flag_processes` processes or `crash_flag_budget_sec`, and 0 for one of them turns it off.
  The report gives the result in `repro_flags`, and the d8 command of `NAME.repro.js` uses it.
  The search does not run if a flag has its value in a separate word.
- The rate check: the search accepts a list of flags after `crash_flag_runs` crashes, so the result can crash less often than the original crash.
  Thus Redline then runs `NAME.repro.js` in 5 plain d8 processes without an early stop. If the search is on and `crash_flag_runs` is larger, it uses `crash_flag_runs` processes.
  The flags of the search stay only if all processes crash with the signature.
  Else `NAME.repro.js` gets all flags of the target, as without the search.
  If this count is complete with a miss and the search removed flags, Redline also counts all flags of the target.
  `NAME.repro.js` always stays. The report and the crash event give the last count in `repro_rate` and `repro_rate_note`.
  The check runs at most two counts. Each process takes at most the timeout of the target plus 10 s. If a process hits the time limit, Redline retries it up to twice at twice that limit. After a stop request, the check starts no new process.
- `NAME.js` keeps its meaning: the program alone, without the prelude statements. Redline uses the minimized program for `NAME.js` only if it also crashes with the same signature behind its prelude (`min_program_verified`). With `prelude.on_demand`, this prelude is the part for the minimized program.
- The node counts of `minimized:`, `min_nodes_before` and `min_nodes_after` are the counts of the program alone, as in `NAME.js`.
  `min_script_nodes` and `min_prelude_statements` give the nodes of the whole tree and its top-level prelude statements.
  If the last check rejects a result, the count after the minimization is equal to the count before.
- A crash that has only `NAME.repro.js` keeps its minimize slot. Thus `signatures.txt` counts it as minimized, while its report says `minimized: no`.

**Amplified crashes.** An amplified crash does not reproduce alone, but the amplify step found d8 flags that reproduce it in plain d8 processes (5.8).
The minimizer reduces one tree of the prelude and the program. If the amplify step changed the program, the tree has the changed program.
A test writes the printed tree to a file and runs it in fresh plain d8 processes with the amplified flags.
These are the flags of the target without `--random-seed` and `--stress-runs`, then the flags of the amplify step with its `--stress-runs`.
The test passes if one of k processes crashes with the same signature.
k is the smallest number of processes that all miss the crash with a probability of 5% or less.
Redline uses the crash rate (hits + 1) / (processes + 2) of the amplify step, and k is between 1 and 10.
For example, k is 2 for a rate of 5/5 and 3 for a rate of 4/5.
Each process has the time limit of the amplify step (`run_timeout_sec`), not the short timeout of the tests in the target.

- `crash_amplified_budget_sec` is the time limit of the tests of the minimizer. 0 turns the minimization off.
  The time limit starts after the start check. Thus a slow start check, for example on a loaded machine, does not use up the time of the minimizer.
  The start check and the last check do not stop at this time limit. Thus a minimization that used up its time can still give a result.
- Before the minimization, the printed tree must pass the test in one of `verify_attempts` tries. The result must pass it again.
- The result goes to `NAME.repro.js`. `NAME.js` keeps the original program, and the report says `minimized: no`.
- The flag search uses the same test. `crash_flag_runs` does not apply.
- The rate check: a test that needs 1 hit of k processes can accept a script that crashes less often than the amplified program.
  Thus, after the flag search, Redline runs `NAME.repro.js` in the number of plain d8 processes that the amplify step plans, without an early stop.
  `NAME.repro.js` stays only after a complete count that reaches the bar of the amplify step (`min_hits` of `processes`).
  If the count is below the bar and the flag search removed flags, Redline also counts all flags of the test. Flags that failed a complete count never stay.
  If a count stops early, for example at a stop request, Redline writes no `NAME.repro.js`.
  The report and the crash event give the result in `repro_rate` and `repro_rate_note`.
  A good script can also miss the bar. For a script with a true crash rate of 0.8, 5 runs give less than 4 crashes with a probability of about 26%.
- The report and the crash event give the test in `min_oracle`, for example `1 of 2 plain d8 runs with the amplified flags`.
- `min_tree` is `prelude and program`, `program, without a prelude`, or `not minimized:` and the reason.
- One amplified crash can take this time: the start check, `crash_amplified_budget_sec` and one more test, and the last check.
  Then the flag search can take `crash_flag_budget_sec` and one more test, and two rate checks follow.
  The start check and the last check each run at most `verify_attempts` times k processes. A rate check runs the processes of the amplify step. Each process takes at most `run_timeout_sec`.
- After a stop request, a worker can wait for the plain d8 process that runs, up to its time limit.

**Bundles.** A state-dependent crash has `NAME.bundle.js`: one part for each needed history program, then the crash part (5.8).
If the bundle crashed in a plain d8 run and the crash has no `NAME.repro.js`, Redline minimizes the bundle.
A test writes a candidate bundle to a file and runs it with `--bundle-reprl` in k fresh plain d8 processes.
The test passes if one process crashes with the same signature. k comes from `bundle_rate`, as for an amplified crash.

1. The minimizer removes the history parts that the crash does not need. The crash part stays last.
2. It reduces the crash part with the crash reducers, and it removes history parts again.
   A part has the prelude and the program, so `dataflow` also removes the prelude statements that the part does not need.
   Each part runs in a new context of the same d8 process. Thus the tests decide if a part needs the state of an earlier part.
   A reduced history part can crash itself. Then the bundle still crashes with the signature.
3. It reduces each history part, and it removes history parts again.

- Before the steps, the bundle must pass the test in one of `verify_attempts` tries.
- `crash_bundle_min_budget_sec` is the time limit of the tests of the steps. 0 turns the minimization off.
  The time limit starts after the start check. The start check, the last check and the rate check stop only at a stop request.
- The result must be smaller, and it must pass the test again in one of `verify_attempts` tries.
- The rate check runs the result in `bundle_runs` plain d8 processes, without an early stop. The result must crash in at least `bundle_hits` of them, as the original bundle did.
- Then Redline writes the result to `NAME.bundle.min.js`. `NAME.bundle.js` stays the original bundle.
- The report and the crash event give the file in `bundle_min`, its rate in `bundle_min_rate` and the result in `bundle_min_note`. A minimized bundle keeps the minimize slot, as `NAME.repro.js` does.
- One bundle minimization can take this time: the start check, `crash_bundle_min_budget_sec` and one more test, the last check, and the rate check.
  The start check and the last check each run at most `verify_attempts` times k processes. The rate check runs `bundle_runs` processes. Each process takes at most the timeout of the target for each part, plus 10 s.

### 5.7 Publish

Publish sets the new edges and the run time of the program.
If a strategy asks for the full edge set, Publish runs the program two more times and keeps the edges that both runs reach.
Then it adds the program to the shared corpus, which gives the program its id.
It writes `OUT/corpus/NNNNNN.js` and a `corpus_add` event.
The file starts with a `// redline corpus` comment with the lineage, and a `// redline-flags:` comment with `Program::flags` if the program has flags (`CorpusFileHeader`).
Redline writes the line terminators of the lineage (`\n`, `\r`, U+2028, U+2029) as escape sequences, so that the file stays valid JavaScript.
The importer reads `// redline-flags:` into `Program::flags` through `SanitizeTestFlags`. These flags are not `// Flags:` flags, so a new session does not use them as imported flags.

### 5.8 Crash triage

A crash can come from a result, from an imported file or from an instrumented program.

1. **Signature.** For a V8 fatal error, the signature is the file, the line and the check message.
   For a sanitizer report, it is the kind of error and the first function. For a signal, it is the signal and the first three named frames (`engine/crash.h`).
   For a stack overflow, the functions that repeat in the trace name the crash, because the first frames depend on where the stack ran out.
2. **Budget.** Redline saves at most `max_crashes_per_signature` crashes of one signature, and minimizes at most `minimize_crashes_per_signature` of them.
3. **Reproduction.** Redline runs the program again in a fresh target, up to `crash_reruns` times.
   Each rerun has `crash_rerun_timeout_factor` times the target timeout (2 by default, as in Fuzzilli), so that a crash near the timeout is not lost.
   The `crash` event and the statistics count the reruns that time out (`rerun_timeouts`, `crash_rerun_timeouts`).
4. **History replay.** If the crash does not reproduce alone, Redline replays the earlier programs of the same target, and then the crash.
   If the crash then occurs, a binary search finds the smallest number of programs from the end of this history that cause it.
   Then Redline writes `NAME.bundle.js`, a d8 bundle with one part for each of these programs and one part for the crash program.
   `d8 --bundle-reprl` runs each part in the same way as the REPRL loop runs one program. Thus ClusterFuzz can run the bundle.
   Redline runs the bundle in up to `crash_bundle_runs` plain d8 processes and writes how many crashed with the same signature (`bundle_rate`).
5. **Amplify.** If the crash does not reproduce alone, the amplify step searches for d8 flags that make it reproduce.
   This also applies after a successful replay, because an earlier program can turn on a feature that a d8 flag can also turn on.
6. **Minimize.** Redline minimizes a crash that reproduces alone, against its signature, together with the prelude (5.6).
   It also minimizes an amplified crash, with the amplified flags in plain d8 processes, and the bundle of a state-dependent crash (5.6).
7. **Save.** Redline writes the program, the report and, if they exist, the original program, the reproducer (`NAME.repro.js`), the history and the bundle to `OUT/crashes/`.

History replay and the amplify step run only for crashes that Redline saves.

**Amplify.** Some crashes depend on timing, for example on a profiler signal or a GC at one moment.
One run in a fresh target does not show them, and ClusterFuzz cannot reproduce them either.
The amplify step searches for a plain d8 command line that reproduces the crash reliably, because ClusterFuzz accepts a testcase together with its d8 flags.
The `flags` strategy (`engine/amplifier.cc`) works like this:

- The candidates are the flags of the stack rules that match the crash output, and then no extra flags.
  For example, a rule adds the CPU profiler flags for profiler frames.
- Each candidate runs fresh d8 processes with `--stress-runs` and a new `--random-seed`. It succeeds when `min_hits` of `processes` runs crash with the same signature.
- d8 stops the stress loop at the first uncaught exception. Thus, if the program ends with an uncaught exception,
  the candidates run on a copy with all statements in one try statement (`wrap`).
- The amplify step runs at most `per_signature` times for one signature in a session.
- The report gets the flags in `amplified_args`. A tool that uploads the crash must send these flags with the testcase.

The `none` strategy turns the amplify step off.

## 6. Data flow

- A **program** (`core/program.h`) holds the FAST tree, the printed source, a hash of the source and the lineage.
  Seed strategies keep their state in the program under the corpus lock.
- An **execution** (`exec/execution.h`) holds the outcome, the exit code or the signal, the run time, and the text from fuzzout, stdout and stderr.
  The coverage bitmap stays in the coverage map of the worker until the next execution.
- The **edges** of a candidate are the new edges that its worker claimed. After Accept, the edges that survived become the edges of the program.

A stage reads only the data that it needs. A strategy that needs optional data declares it, and the engine computes the data only in that case.
For example, `WantsHitEdges` asks for the full edge set. A strategy has a fallback when the data is missing.

## 7. Strategies and registries

The four selection points (seeds, partners, mutators and generators) use one interface, `Selector<T>`, and one registry template, `SelectorRegistry<T>` (`core/selection.h`).

- A strategy is one C++ class and one registration line. The registry keeps its name, its documentation and its parameters (`ParamSpec`).
- At startup, the configuration loader builds each configured strategy once.
  An unknown strategy, parameter or weight name, or a wrong type, stops the session before any target starts.
- The registry writes the strategy part of `redline fuzz --help-config`.
- Strategies get feedback through hooks: `OnAdded` (a new corpus program), `OnOutcome` (the result of a pick) and `OnCrashEdges` (the edges of a reproducible crash).
- All workers share the mutator and generator strategies. Such a strategy must keep no state between calls, or it must synchronize its state.

```json
{"selection": {"seeds": {"strategy": "rarity"}, "partners": {"strategy": "rarity-partner"},
               "mutators": {"strategy": "adaptive", "params": {"weights": {"Splice": 4}}}}}
```

Some parts are pluggable without this registry. The amplify strategies come from `CreateAmplifyStrategy` (`engine/amplifier.cc`), with the same `ParamSpec` declarations.
The loader checks the names of the Init strategies and Accept criteria (`ReadInitConfig`, `ReadAcceptConfig`).
The minimizer finds reducers by name (`stages.minimize.reducers`).

## 8. Configuration and presets

One JSON configuration describes a session. `FuzzConfig` (`engine/config.h`) defines the keys and their defaults.
`redline fuzz --dump-config` prints the complete effective configuration. It needs no target, and the loader reads its output back to the same configuration.

The configuration comes from four layers. A later layer wins:

1. the built-in defaults,
2. the preset (`--preset`),
3. the configuration of `--config`: a file, or inline JSON that starts with `{`,
4. the command-line flags.

Inline JSON can set any key, so a key does not need its own flag. In one JSON object, the `stages` block wins over the older flat keys.
The loader checks the names inside the blocks: stages, capture triggers, Init, Accept, amplify, strategies, parameters, weights, tunables and reducers.
A wrong name stops the session before any target starts.
The loader ignores unknown top-level keys, and unknown keys in some blocks, for example in `selection` and in `crash_minimizer`.

**Presets.** `--preset=NAME` loads `presets/NAME.json`, and `--preset=FILE.json` loads any file.
A preset can add d8 flags for its area (`d8_extra_args`) and change the weights of generators and mutators.
It can also give each new target process random extra d8 flags (`randomize_d8_flags`, section 5.4).
Each preset selects `rarity`, `rarity-partner` and `adaptive`. Without a preset, the defaults are `uniform`, `uniform-partner` and `weighted`.
Each built-in preset sets `prelude.on_demand` to 1, `explore.timeout_factor` to 1 and `salvage.chance` to 0.

| Preset | d8 flags added | Higher weights |
|---|---|---|
| `default` | none | none |
| `maglev` | `--maglev --no-turbofan --jit-fuzzing --optimize-on-next-call-optimizes-to-maglev`, and random Maglev flags | `JitCompound`, and JIT, deoptimization, OSR, elements-kind and shape generators |
| `turbolev` | `--turbolev --turbolev-future --jit-fuzzing`, and random Turbolev flags | `JitCompound`, and the same generators as `maglev` |
| `fuzzilli` | random flags from the `fuzzilli` profile (including tier flags) | the same generators as `turbolev` |
| `runtime` | `--no-turbofan --no-maglev --no-sparkplug`, and random flags from the `runtime` profile | property, prototype, proxy, freeze and shape generators. The JIT generators are off. |
| `parser` | none | class, destructuring, arrow, template, label, `using`, `eval` and `with` generators, and `Splice` and `Combine` |
| `builtins` | random flags from the `runtime` profile | discovered-API, builtin-call, method-call, string, typed-array, collection and worker generators |
| `wasm` | random flags from the `fuzzilli-wasm` profile | `WasmModule`, `V8WasmModule`, JIT, OSR, and typed-array generators, plus `WasmInsert`, `WasmJsDrive`, `WasmModuleEdit`, and `WasmInvalid` |
| `modules` | `--bundle --js-defer-import-eval --js-import-bytes --future`, and random flags from the `fuzzilli` profile | `ModuleGraph`, `DynamicImport`, async, promise, JIT, object, class and closure generators |

The `WasmModule` generator builds WebAssembly modules that are valid by construction.
It stores the bytes of each module in one `WasmBytesLiteral` leaf node, so generic mutators and reducers do not change single bytes.
Its default weight is 0, so a session without the `wasm` preset generates no WebAssembly modules.
When V8 builds with `V8_WASM_RANDOM_FUZZERS`, the `V8WasmModule` generator calls V8's in-process random module generator (`wasm/v8_random_module.h`).
Without `V8_WASM_RANDOM_FUZZERS`, `V8WasmModule` stays registered as inapplicable so `presets/wasm.json` still loads.
Its default weight is 0 outside the `wasm` preset, and it wraps the bytes in one `WasmBytesLiteral` node.
`InitializeV8` passes `--wasm-allow-mixed-eh-for-testing` and `--wasm-staging` to the in-process V8 so decoding and generation match `d8`.
The `maglev` and `turbolev` presets set `stages.mutate.focus_chain` to 0.3.
A preset must not raise the weight of a generator that resembles one known bug (section 10 tells why).

## 9. FAST

FAST is the typed JavaScript AST of Redline (`fast/`). Redline does not use the AST of V8 for two reasons.
The V8 parser desugars some constructs before its AST is visible, for example the `let` bindings of `for` loops.
Also, the AST of V8 lives in a Zone that belongs to an Isolate.

### 9.1 The tree and node ids

- The tree has the shape of ESTree, the AST format of tools such as acorn and esprima.
  Each literal type has its own node kind, and so do `%Name(...)` runtime calls.
  A byte array that starts with the 8-byte WebAssembly header parses as one `WasmBytesLiteral` leaf node.
  It prints as a numeric array, and generic mutators do not edit its bytes.
  The printer derives the parentheses from precedence.
- One X-macro list in `fast/ast.h` defines all node kinds. `ForEachChildSlot` (`fast/ast_visit.h`) has no default case, so the compiler reports a new kind that it does not handle.
- Nodes are plain structs in an arena that belongs to one program. The arena owns all nodes, so a mutator can detach a subtree and forget it.
- Each node has an id that is unique in its tree. `Tree::Copy` keeps the ids, so an id that the shell shows stays valid in the next mutation step.
  The ids are dense, so analyses keep facts per node in vectors indexed by id, not in hash maps.

### 9.2 Parser, printer and syntax oracle

- The parser (`fast/parser.cc`) is a recursive-descent parser for scripts, ES modules and `d8 --bundle` multi-part bundles: ES2024, plus the V8 extensions that tests use.
- The parser does not report early errors that keep the tree shape, for example duplicate declarations. V8 is the validity oracle instead.
  The parser must reject what FAST cannot represent, and it must never make a tree that prints to a program with a different meaning.
- The printer (`fast/printer.cc`) always writes semicolons. Its output parses back to a tree that prints to the same text.
- The syntax oracle (`SyntaxChecker` in `base/v8_runtime.h`) compiles a script, an ES module or each part of a `d8 --bundle` program, and never runs it. The target executes each program.

### 9.3 Scope analysis and the Builder

- The scope analysis (`fast/scope.h`) resolves each identifier to its binding. Each mutation that moves, removes or adds code uses it.
  It is a static approximation of the specification. It marks scopes with direct `eval` or `with` as dynamic, and it marks bindings in cases that it does not model, for example Annex B.
- `redline roundtrip --rename` tests the analysis. It renames each binding that it can rename safely, and checks that the program behaves the same.
- Mutators and generators edit a program through a `Builder` (`core/builder.h`): a copy of the tree, its analyses and edit operations.
  The Builder knows the syntactic context of each position and the visible variables, each with a coarse type guess. The guess is not a type system.
- `EscapingBindings` finds the declarations that a removal or a move would separate from their uses. `Wrap` and `Reorder` use it.

### 9.4 New JavaScript features

The goal: when V8 gets a new JavaScript feature, FAST must represent it and Redline must generate it.

A compile-time check cannot enforce this goal. A new feature often adds no V8 AST node type, and V8 AST nodes do not map one to one to syntax.
Two tests enforce the goal instead, at the point where V8 engineers already add tests:

1. **FAST must represent the feature.** A new feature comes with `test/mjsunit` tests.
   `redline roundtrip --dir=test/mjsunit` parses, prints and runs each file. It fails until FAST parses and prints the new syntax.
2. **Redline must generate the feature.** `redline selftest --offline` fails if a FAST node kind comes out of no generator.
   The exceptions are on a list with a reason each (`kUngeneratedKinds` in `commands/selftest_selection.cc`).
   The check also fails when a listed kind starts to appear, so that the list stays current.

## 10. Checks

These checks protect the design. [CONTRIBUTE.md](CONTRIBUTE.md) tells when to run them.

- `redline selftest --offline` needs no target. It checks the golden traces, the configuration, the crash signatures, the FAST node kinds and the presets.
- `redline selftest --d8=PATH` also checks the execution layer against a real target.
- `redline roundtrip --dir=test/mjsunit` checks that V8 and FAST agree on validity, and that each printed program behaves like the original.
- `redline audit` checks generators for overfitting. It generates programs with each generator and runs them in a d8 with known bugs.
  It fails if one crash signature takes more than `--threshold` percent of the programs of one generator.

Such a generator is a template of one bug. It finds that bug again, and little else.
A lower weight does not solve the problem: the weight changes how often the generator runs, not what its programs do. Make the generator more general instead.

The basic Linux64 bots build Redline: they set `v8_build_redline=true`, and then the root `BUILD.gn` adds it to `gn_all`. The bots do not run these checks.

## 11. Measuring a change

[CONTRIBUTE.md](CONTRIBUTE.md) shows how to compare two sessions.

## 12. Threading and memory

A session is one process. The main thread loads the configuration, starts the targets and starts one thread per worker (`jobs`).
Then it only checks the stop conditions and writes the statistics.
A worker owns its target, its coverage map, its random generator, its isolate for the syntax oracle and its crash history.

| Shared state | Protection |
|---|---|
| corpus, and the seed and partner strategies | a mutex. Programs do not change, so a worker uses a program without the lock. |
| seen edges and crash edges | atomic operations on 64-bit words |
| mutator and generator strategies | no state between calls, or a mutex of their own (`adaptive`). The swarm mask of a worker is a thread-local value. |
| flaky-edge counts, crash bookkeeping, event log | a mutex each |
| WebAssembly typing cache and type canonicalizer | a shared/exclusive lock for epochs and resets, and a mutex for the cache |
| counters | atomic counters |

- Each worker seeds its random generator from the session seed and its worker number.
  With one worker and a deterministic target, a session with the same seed repeats the same steps.
  Time limits can change the steps, for example the time budget of the minimizer and the time window of `adaptive`.
- Each tree has its own arena. The arena takes memory in segments from a pool of its thread, and gives them back when the tree dies.
  Thus a tree costs only bump allocation.
- Programs are immutable and shared (`std::shared_ptr<const Program>`). A mutation copies the tree.
- The corpus keeps each program for the whole session, so memory grows with the corpus.
- All isolates of the syntax oracle share one pointer-compression cage. Thus each isolate has small heap limits and compiles lazily.

## 13. Design decisions

| Decision | Reason |
|---|---|
| Mutate a typed AST of plain JavaScript. | Redline imports any script that V8 parses, without loss. The scope analysis keeps edits valid. |
| Keep the parser lenient, with V8 as the validity oracle. | FAST and V8 cannot disagree about validity. |
| Keep the target alive over REPRL, and replace it from time to time. | A new process for each program is slow. A process that lives for a long time collects state. |
| Check candidates for determinism, and suppress flaky edges. | Without the check, noise fills the corpus. Without the suppression, an edge that never settles costs reruns forever. |
| Freeze the oracle at acceptance. | Minimize and the reducers stay independent of the criterion. |
| Group crashes by signature, with a budget per signature. | The work per bug stays bounded. |
| Replay the history of a crash, and search for amplifying flags. | Some crashes depend on earlier programs or on timing. |
| Put the prelude in front of each execution, and never store it. | Corpus files stay clean, and imported tests run without `mjsunit.js`. |
| Minimize a crash together with the prelude. | The reproducer needs no prelude, and it keeps only the prelude statements that the crash needs. |
| Run all workers in one process, with one corpus and one coverage map. | The workers need no protocol to exchange programs. |
| Keep the pipeline fixed, and make the decisions pluggable. | The loop stays easy to read, and a decision can change without a change to the loop. |
| Build the target with `v8_redline=true`, and also accept `v8_fuzzilli=true`. | Redline can change its coverage runtime and its builtin without changes to Fuzzilli. It can also run the same d8 binary as Fuzzilli and older V8 revisions. |

## 14. WebAssembly fuzzing

### 14.1 Data flow

**Module literal parsing.** `fast/lexer.cc` (`TryScanFastWasmBytes`) fast-scans unparenthesized decimal arrays starting with `[0, 97, 115, 109, 1, 0, 0, 0]`. When it falls back, `fast/parser.cc` (`TryParseWasmBytesLiteral`) matches any integer-literal array in `0..255` without sparse holes or legacy octals. The parser stores matching arrays as one `WasmBytesLiteral` leaf node (`fast/ast.h`). Standard mutators and type guesses treat `WasmBytesLiteral` as an opaque array leaf (`fast/ast_visit.h`, `core/builder.cc`).

**In-process V8 decoding and analysis.** `base/v8_runtime.cc` (`InitializeV8`) starts the in-process V8 engine with `--wasm-allow-mixed-eh-for-testing`, `--wasm-staging`, and `--no-compilation-cache`. Mutators and helpers call `wasm::AnalyzeModule` (`wasm/typing.cc`). `TypingManager` checks an LRU cache keyed by hash and raw bytes (`wasm.typing.max_cache_entries` and `wasm.typing.max_cache_bytes`). On a miss, `AnalyzeModule` calls V8's `DecodeWasmModule` with `WasmEnabledFeatures::All()` so every shipped, staged, and experimental proposal decodes. It then walks every defined function body with V8's `WasmFullDecoder` and `RecordingInterface`. That pass records offsets, opcodes, control nesting, operand stack types (`stack_pool` bounded by `wasm.typing.max_stack_pool_entries`), and trailing dead bytes (`unreachable_gaps`). Secondary passes check recursion-group spans (`wasm/typing_types.cc`), element initializers, custom section names, the call graph (`wasm/typing_call_graph.cc`), and loop-control slices (`wasm/typing_control.cc`).

**Type canonicalizer limit and epochs.** V8 stores decoded recursion groups in a process-global `TypeCanonicalizer` under `wasm.typing.type_limit`. On a cache miss, if types reach `type_limit`, `TypingManager` tries a reset under an exclusive `epoch_mutex` lock (ordered before `cache_mutex`). Modules above the small-module type bound take an exclusive `epoch_mutex` lock and cap added-type estimates with `kV8MaxWasmTypes`. If that sum reaches `TypeCanonicalizer` capacity, they refuse early. A reset runs only when `wasm.typing.allow_reset` holds and `NativeModuleCount()` equals zero. It clears the cache, resets `TypeCanonicalizer`, and increments `epoch`. Concurrent readers hold a shared `epoch_mutex` lock during small-module analysis and body checks, so `CheckFunctionBody` reports `kStale` after a reset.

**Bytecode and section edits.** Valid-module mutators and reducers rewrite modules along separate paths:

- **Function-body edits.** `WasmInsert` updates single function bodies. `wasm/wire_edit.cc` builds a candidate body, prepends new RLE local declarations when needed, and updates the LEB128 body length. `wasm/body_edit.cc` (`CheckAndApplyBodyEdit`) rejects bodies larger than `max_body_bytes` and calls `wasm::CheckFunctionBody`. `CheckFunctionBody` runs V8's `ValidateFunctionBody` under `CheckFeaturesForModule(detected)` (excluding un-detected experimental and pre-staged features). Those check features cover shipped, staged, and detected features, plus `stringref` when `stringref_literals` or any `stringref`-family type appears. On `kStale`, `CheckAndApplyBodyEdit` re-analyzes the module once and retries. Once valid, `ReplaceFunctionBodyRange` splices the body and rebuilds the code section framing.
- **Whole-module edits.** `WasmModuleEdit` calls `ApplyModuleSectionEdits` (`wasm/module_edit.cc`). It builds replacements, appends, `stringref` additions, `DataCount` updates, and custom sections in canonical order. Each candidate runs through full `wasm::AnalyzeModule` checking before writing back to `WasmBytesLiteral`. (`WasmInvalid` builds intentionally invalid modules via `wasm/invalid_edit.cc` inside guarded JavaScript `try` blocks.)

**JavaScript drivers.** `WasmJsDrive` (`mutators/wasm_js_drive*.cc`) scans the FAST tree for `WasmBytesLiteral` nodes outside `Worker(...)` calls, shuffles them, and runs `wasm::AnalyzeModule`. `ResolveTargetBinding` (`mutators/wasm_drive_helpers.cc`) reuses existing `Uint8Array` or array bindings, hoists inline arrays above enclosing `try` blocks, or clones literals up to `max_inline_clone_bytes`. In `js-inline` mode, `AppendInlineCandidateSuite` (`wasm/inline_edit.h`) appends small inlineable exports and re-analyzes the module before generating caller code.

### 14.2 Where V8 decides and where Redline parses twice

**What V8 decides.** V8 acts as the oracle for wire syntax, type canonicalization, subtyping, stack typing, and validity:

- `wasm/opcodes.cc` derives opcode tables, names, fixed signatures, and proposal tags from V8's `WasmOpcodes` tables.
- `ModuleAnalysis::IsSubtypeOf` (`wasm/typing_types.cc`) checks heap and value subtyping using V8's canonical type IDs and supertype chains.
- WebAssembly checking accepts edits only after V8 accepts them in `CheckFunctionBody` or `AnalyzeModule`.
- `wasm/v8_random_module.cc` wraps V8's random module generator when built with `V8_WASM_RANDOM_FUZZERS`.

**Where Redline keeps a second parser and why.** Redline runs secondary parsers when V8 exposes runtime descriptors instead of editable wire, AST, or control structures:

- **Explicit recursion groups (`wasm/typing_types.cc`).** V8's `WasmModule` canonicalizes types and drops `0x4e rec` boundaries. `ScanTypeSectionRecGroups` re-parses the type section to recover explicit recursion-group spans. `VerifyRecGroupsMatchV8Module` checks decoded counts and kinds against V8 and fails `AnalyzeModule` cleanly on disagreement.
- **Active element initializers and custom section names (`wasm/typing.cc`).** V8 keeps unevaluated segment expressions and raw custom section bounds. Redline decodes `ref.func` and `ref.null` expressions (within `max_known_table_slots` and `max_init_table_slots`) to find `call_indirect` targets. It also reads custom section names.
- **Sections, RLE locals, and entity records (`wasm/wire_edit.cc`, `wasm/module_edit.cc`).** V8 builds internal runtime objects rather than mutable wire syntax. Redline decodes and encodes LEB128 section vectors, RLE local runs (`EditFunctionLocalDecl`, `BuildLocalDeclsWithExtraLocals`), and type entries (`ParseTypeSection`, `EncodeTypeSection`). It also handles globals, tables, and memories (`kMemory64`, `kShared`) so structural edits preserve earlier indices.
- **Instruction immediates and `MemArg` flags (`wasm/opcodes.cc`, `wasm/typing_control.cc`).** `RecordingInterface` reports opcodes, offsets, and stack types without decoded immediates. Redline decodes `MemArgInstruction` flags, alignment, memory index, memory order, offset, and lane bytes (`DecodeMemArgInstruction`, `EncodeMemArgInstruction`). It also decodes branch depths and index immediates for slices and rewrites.
- **FAST JavaScript driver inspection (`mutators/wasm_drive_helpers.cc`).** `ResolveTargetBinding` and `CollectWasmProgramStats` walk FAST instead of executing JS in V8. FAST preserves un-lowered variable declarations, `new WebAssembly.Instance(mod, imp)` sites, `try` blocks, and statement slots for in-place patching.

Every Wasm edit from these secondary parsers still passes V8 checking (`CheckFunctionBody` or `AnalyzeModule`), except `WasmInvalid` which injects intentional faults.

### 14.3 Termination rules and known limits

**Protected loop control and wait timeouts (`wasm/typing_control.cc`).** `AnalyzeModuleLoopControl` marks loop branches, exit branches, enclosing control headers, and full bodies of unconditional no-exit loops as `protected_loop_control`. A module-wide backward slice protects operand producers, local reads and writes (`protected_locals`), and global reads and writes (`is_protected_loop_control`). It also flags live frame producers (`top_feeds_loop_control`, `frame_feeds_loop_control`) and `i32.atomic.wait` or `i64.atomic.wait` timeout producers. Synthesized waits push `(0 & 0)` (`wasm/synth_atomics.cc`) so single constant flips cannot create negative blocking timeouts. `WasmInsert` skips protected instructions, protected local writes, and live control slices.

**Call-graph and indirect-call acyclicity (`wasm/typing_call_graph.cc`).** `AnalyzeCallGraphAndTableWrites` tracks direct calls, tail calls, `ref.func` edges, and table writes (`table.set`, `table.fill`, `table.grow`, `table.copy`, `table.init`). Indirect calls, stack switches (`resume`, `resume_throw`, `resume_throw_ref`, `switch`), and callers reaching them set `func_reaches_untrusted`, so `CanFunctionReach` assumes they reach every function. Direct call and `return_call` synthesis reject callees whose call graph reaches the caller (`CanFunctionReach`). Pure builtins (`wasm:js-string`, `wasm:text-encoder`, `wasm:text-decoder`) cannot call back into user code, so `CanFunctionReach` allows them inside loops when enabled. Other imports count as untrusted. `call_indirect` and `return_call_indirect` require unshared, non-truncated, immutable tables (`slots_immutable()`, not imported, exported, mutated, or non-null initialized) with acyclic slots. `call_ref` and `return_call_ref` forbid signatures whose canonical subtypes can reach the caller (`IsCallRefSigAcyclicCached`). Tail calls and calls inside loops additionally reject `has_external_funcref_source`, function parameters, and imported or exported globals.

**Loop bounds and size caps (`wasm/synth_control.cc`).** Bounded loop synthesis (`CanSynthBoundedLoop`) runs only at `site_loop_depth == 0` when local counts stay below `wasm.synth.max_locals_for_loop`. Loops allocate a fresh `i32` counter and exit via `i32.lt_u` or `i32.ge_u` under small caps (`max_loop_iters`, `max_wrap_loop_iters`). Span wrapping skips loop wrappers whenever the span contains a loop or call. `WasmInsert` throttles inside loops (`loop_edit_chance`), and mutators cap body and module bytes (`max_body_bytes`, `max_module_bytes`). `WasmJsDrive` bounds reentrant import callbacks using `mutators.WasmJsDrive.max_reentrant_depth`.

**Known limits.** Termination guarantees have explicit boundaries:

- **Heap and indirect data flow.** `AnalyzeModuleLoopControl` traces Wasm locals and globals. It does not track loop counters in linear memory, GC structs or arrays, tables, or JavaScript host objects.
- **Pre-existing and cross-boundary callbacks.** Outside loops, non-tail `call_ref` relies on module-internal subtype acyclicity (`IsCallRefSigAcyclicCached`) even when `has_external_funcref_source` holds. Pre-existing `atomic.wait` sites in input seeds can also block until notified.

### 14.4 State that can survive a program and avoidance by mutators

**In-process Redline state.** In-process decoding shares V8's `TypeCanonicalizer` across worker threads. `TypingManager` resets it under exclusive `epoch_mutex` only when reaching `type_limit` with `allow_reset` nonzero and zero native modules. Wasm generators and mutators draw only from `Random` and traverse candidates deterministically. Only canonicalizer resets during epoch re-analysis or type-limit refusals depend on global type state.

**In-target state (`d8` REPRL worker).** Redline reuses one target `d8` process across many executions over REPRL and replaces it on crash, timeout, or `max_execs_before_respawn`. Older or partially patched `d8` builds can leak `%SetWasmCompileControls`, `%DisallowWasmCodegen`, or `%WasmEnterDebugging()` across REPRL executions. Even patched resets leave `%EnableCodeLoggingForTesting()` listeners and `d8.test.FastCAPI` counters alive, and REPRL children keep compilation caches and type tables until respawn.

**How each WebAssembly component avoids leaking state:**

- **`WasmModule` and `V8WasmModule`.** Instantiate modules into fresh local bindings per program without installing persistent global hooks, listeners, or host debuggers.
- **`WasmInsert`.** Edits only static module wire bytes while keeping `(0 & 0)` wait timeouts, loop bounds, protected globals, and immutable tables intact.
- **`WasmModuleEdit` and `WasmInvalid`.** `WasmModuleEdit` caps byte growth (`max_module_bytes`). `WasmInvalid` places fault probes inside guarded `try` blocks with `WebAssembly.validate` and guarded `.then` rejection handlers, skipping oversized programs.
- **`WasmJsDrive`.** Name helpers store fallback bags in null-prototype objects (`MakeNullProtoObject`) and escape UTF-8 names (`OwnPropAccess`, `PropAccess`, `SafeProp`). `GuardedTry`, `IfFunctionGuard`, and async `.catch(() => {})` isolate exceptions. `tier_debug_chance` and `code_logging_chance` default to `0`. `debugger_profiler_weight` stays `0` by default and in `presets/wasm.json` because `d8` writes `v8.prof` if a mutation breaks `setOnProfileEndListener`. `%RuntimeEvaluateREPL` catches async errors. Workers under `worker_threads_weight` (default `0`) coordinate via bounded `Atomics.wait`, `finally { postMessage(...) }`, and `terminate`/`terminateAndWait`, and `WasmJsDrive` avoids mutating inside `Worker(...)` ASTs. Drivers ignore persistent `d8.test.FastCAPI` counters.

### 14.6 Edit selection, synthesis families, and tunable naming

**Registration and applicability.** All Wasm mutators (`WasmInsert`, `WasmModuleEdit`, `WasmJsDrive`, `WasmInvalid`) construct with weight `0` (`mutators/mutator.h`). `WasmModule` and `V8WasmModule` also register at weight `0`. `presets/wasm.json` enables `WasmModule`, `V8WasmModule`, `WasmInsert`, `WasmJsDrive`, `WasmModuleEdit`, and `WasmInvalid` with their Wasm tunables alongside JS and JIT generators (`JitOptimize`, `OsrLoop`, `TypedArrayOps`) under `fuzzilli-wasm`. Other runs activate Wasm mutators via presets, `--mutator`, `--mutator-weights`, or `--tunable`.

**Bucket-filtered weighted selection.** `WasmInsert` and `WasmModuleEdit` define one `*_weight` tunable per edit kind. Each collects eligible sites per bucket, filtering protected code, `unreachable_gaps`, loop throttling (`loop_edit_chance`), and missing features. It then zeroes empty buckets and draws an active kind with `rng.Weighted(...)`. In `WasmInsert` (`wasm/synth*.cc`), `RollbackGuard` restores bytes on construction failure, while section and body mutators discard temporary plans or buffers. Retries continue up to `max_attempts`. `WasmJsDrive` similarly selects eligible mode weights (`*_weight`) via `rng.Weighted(...)` after checking `max_program_*` limits.

**Synthesis families (`wasm/synth*.cc`).** Expression and statement synthesis uses weight and chance tunables across these entrypoints:

- **Leaf values (`EmitValue` at depth `0` or under `wasm.synth.leaf_chance`).** Constants, `local.get`, `global.get`, `ref.null`, `ref.func`, GC default constructors, and `string.const`.
- **Inner expressions (`EmitValue`).** At positive depth, value synthesis emits fixed opcodes, loads, calls, `select`, `block`, `if`, bounded `loop`, branches, and `try_table`. Separate helpers generate ref branches, `call_ref`, `call_indirect`, GC ops, atomics, memory, tables, wide math, and SIMD lanes. Additional builders add descriptors, legacy EH, `stringref`, and builtins.
- **Void sequences (`EmitVoidSequence`).** Drops, `local.set`, `global.set`, stores, calls, control blocks, branches, returns, ref branches, indirect calls, tail calls, and `try_table` drive side effects. Void emitters also generate GC writes, atomics, bulk memory, table edits, wide math, and array segments. Separate void builders cover `unreachable`, `nop`, `throw_ref`, descriptors, legacy EH, `stringref`, and builtins.
- **Transforms and wrappers (`EmitTopTransform`, `EmitWrapSpan`).** Transforms apply unary, binary, wide, SIMD-lane, `local.tee`, and GC ops over a stack value. Span wrappers add `block`, `if`, bounded `loop`, or `try_table` around stack-balanced ranges.

**Tunable naming rule.** Every tunable follows `<scope>.<component>.<snake_case_setting>`:

- `generators.WasmModule.{<setting>_probability,max_*}` and `generators.V8WasmModule.{<setting>_{weight,chance},max_*,min_input_bytes,loop_min_iterations,arg_range}`
- `mutators.<Mutator>.<setting>_{weight,chance}` and `{max,min}_*` (besides count or step tunables such as `arg_range`, `grow_delta`, `wrapper_tierup_calls`)
- `wasm.typing.<setting>`, `wasm.synth.<setting>_{weight,chance}`, `wasm.synth.trap_<kind>_chance`, and `wasm.synth.{max,min}_*`

### 14.7 Defaults turned off and why

The table lists built-in defaults that stay off in JS and default runs. `presets/wasm.json` enables `V8WasmModule`, `WasmInsert`, `WasmJsDrive`, `WasmModuleEdit`, `WasmInvalid`, and the measured Wasm tunables (keeping `tier_debug_chance`, `code_logging_chance`, `debugger_profiler_weight`, and `unmasked_mem_chance` at `0`).

| Area | Weight-0 or disabled default | Why it stays off by default |
|---|---|---|
| JS baseline isolation | `WasmModule`, `V8WasmModule`, and all Wasm mutators (`weight = 0`) | Keeps default JavaScript runs and Fuzzilli JS comparisons free of Wasm overhead until a preset or flag enables them. |
| Trivial OOB traps | `wasm.synth.unmasked_mem_chance = 0.0` | Masks memory addresses into bounds so execution reaches deeper ops instead of trapping on most loads and stores. |
| Pure builtin calls | `wasm.synth.{builtin_call,void_builtin_call}_weight = 0` | Avoids zero-candidate draws in modules without imported `wasm:js-string`, `text-encoder`, or `text-decoder` signatures. |
| Specialized module edits | `mutators.WasmModuleEdit.{custom_section,stringref,subtype_gap}_weight = 0` | Prevents custom metadata, `kSectionStringRef`, or deep subtype gaps from skewing baseline module edits. |
| Persistent or noisy `WasmJsDrive` modes | `tier_debug_chance`, `code_logging_chance`, `debugger_profiler_weight`, `worker_threads_weight`, `memory_lifecycle_weight`, `exceptions_stacks_weight`, `js_inline_weight`, and optional `*_chance` probes (`0`) | Avoids persistent isolate state across REPRL executions, `v8.prof` leaks, and worker or profiler noise. `presets/wasm.json` enables the safe subset while keeping `tier_debug_chance`, `code_logging_chance`, and `debugger_profiler_weight` at `0`. |
| Cross-boundary Wasm linking | `mutators.WasmJsDrive.cross_link_weight` and `generators.WasmModule.seed_imports_from_exports_chance` (`0`) | Keeps baseline JS and default Wasm runs isolated. `presets/wasm.json` enables both. |

## 15. Differential fuzzing (`redline selfdiff`)

In this section, `OUT` is the `--out` directory of `redline selfdiff`.
Do not use the output directory of a `redline fuzz` session, because `redline selfdiff` starts a new `OUT/events.jsonl`.
`redline selfdiff` (`commands/selfdiff_command.cc`) runs as a separate process next to `redline fuzz`.
It uses its own target processes and does not change the corpus or the loop of `redline fuzz`.
`redline selfdiff` requires `--allow-natives-syntax` in the d8 flags.
It counts a crash of the target in `crashed` and does not save the script.

### 15.1 Corpus sweep and pure program mutation

1. **Sweep.** `redline selfdiff` scans each `--corpus` directory for new or changed `.js` files.
   `Fuzzer::SaveCorpusProgram` writes each corpus file through a temporary file and `std::rename`. `redline selfdiff` skips `.tmp` files and dotfiles.
   For each queued file, a worker parses the source and runs `--sweep-trials` attempts that alternate Maglev and top-tier harnesses.
   When an attempt inserts a harness, the worker adds the original source to a bounded ring of pure programs.
2. **Mutation of pure programs.** With `--duration` above 0 and `--mutate-pure` enabled, idle workers pick a pure program from the ring.
   Each worker applies light mutations (`Input`, `Operation`, `Expression`, `PropertyAccessor`, `Call`), inserts one harness, and executes the result.

### 15.2 Purity filter and harness

`InsertSelfDiffHarness` (`mutators/self_diff.h`) selects a named function that passes a static purity filter.
This code is not a `Mutator`. No registry holds it, and `redline fuzz` does not use it.
The filter accepts writes to local variables and to parameters only.
It rejects `%` runtime functions, `this`, classes, and globals that read the time, the garbage collector or the tier.
It also rejects a call that it cannot follow, and a `for` loop without a small limit. `for...in` and `for...of` loops pass without a limit.

The harness goes after a call of the function at the top level of the script and copies the arguments of that call.
A function without a loop and without such a call gets small literal arguments.
The harness clones the arguments with `d8.serializer`, `structuredClone`, or its JavaScript clone function.
It runs the function 2 times without optimization.
It stops when cloning fails, when the 2 runs differ, or when optimized code is already active.
Otherwise it warms up the function, requests Maglev or the top tier, and runs the function again.
It compares the exception, the result and the arguments after the call as canonical text, with limits for the depth and the size (`selfdiff.*`).

### 15.3 Sentinel lines, known differences and outputs

- If a harness runs to its end, it writes one `__SELFDIFF_BAIL__` outcome line (`ok`, `throw`, `unopt`, `impure`, `clone`, `early_tier`) to fuzzout.
- For a difference, the harness writes one `__SELFDIFF__` line with JSON to fuzzout, also for the tier `unopt`. It never stops the target.
- `ScanSelfDiffOutput` counts `unopt` differences in `selfdiff_unopt_diff` and does not save them.
- `VerifySelfDiffReport` checks that the harness block is intact and that its function passes the purity filter.
- `IsKnownSelfDiff` filters out `exc` reports where `ref` or `opt` is a `RangeError` with a stack-limit or allocation-limit message from V8.
  The matched messages are `Maximum call stack size exceeded`, `Array buffer allocation failed`, `could not allocate memory`, and `Unable to grow instance memory`.
  A `RangeError` without a message is not known. `redline selfdiff` counts known differences in `selfdiff_known_diff` and does not save them.
- `SelfDiffClaimer` decides whether to save each remaining report: at most 1 file per program, up to `selfdiff.max_saved` files and `selfdiff.max_saved_per_key` files per key.
- `redline selfdiff` saves each claimed file to `OUT/selfdiff/diff_<hash>.js` with a `// redline selfdiff:` JSON header on line 1, and logs a `selfdiff` event.
- The `stats` event records execution counts, parse errors (`invalid`), target crashes (`crashed`), sweep and mutation counts, `selfdiff_ok`, `selfdiff_bail_*`, `selfdiff_unopt_diff`, `selfdiff_rejected`, `selfdiff_known_diff` and `selfdiff_saved`.

### 15.4 Checking reports (`tools/confirm_self_diff.py`)

The purity filter cannot follow a getter, a conversion, an alias, or recursion through a method of a local object.
Thus a saved file is a candidate, and `tools/confirm_self_diff.py` sorts out such reports.
`tools/confirm_self_diff.py` runs each file again in plain `d8` processes, with the d8 flags of the target and with `--jitless`.
It accepts a report as `CONFIRMED_DIFF` only when all optimized runs repeat the report and each `--jitless` run reaches the comparison (`ok`, `throw` or `unopt`).
No `--jitless` run may give a report or an `impure` outcome.
It writes one line for each report to `OUT/selfdiff/confirmed.jsonl` and can bisect optimization flags with `--bisect`.
