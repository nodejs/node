# Benchmark runner

<!--introduced_in=v26.9.0-->

<!-- YAML
added: v26.9.0
changes:
  - version: REPLACEME
    pr-url: https://github.com/nodejs/node/pull/68672
    description: The module is now a release candidate.
  - version: REPLACEME
    pr-url: https://github.com/nodejs/node/pull/68672
    description: The module is no longer behind `--experimental-bench` but still
                 experimental.
-->

> Stability: 1.2 - Release candidate

<!-- source_link=lib/bench.js -->

The `node:bench` module supports defining and running JavaScript benchmarks in
the current process, and running one benchmark file in a fresh child process.
To access it:

```mjs
import { bench, suite } from 'node:bench';
```

```cjs
const { bench, suite } = require('node:bench');
```

This module is only available under the `node:` scheme.

## Example benchmark

Save the following as `benchmark.mjs`:

```mjs
import { bench, suite } from 'node:bench';

suite('URL', () => {
  const input = 'https://example.com/a?b=c';

  bench('construct', {
    samples: 30,
    params: { input: 'short' },
  }, (b) => {
    const operations = 10_000;
    let totalLength = 0;

    b.start();
    for (let i = 0; i < operations; i++) {
      totalLength += new URL(input).href.length;
    }
    b.end(operations);

    if (totalLength !== operations * input.length) {
      throw new Error('Unexpected URL result');
    }
  });
});
```

Run the benchmark from the command line:

```console
node --bench benchmark.mjs
```

Benchmarks are executed serially in declaration order. Declared benchmarks are
scheduled automatically. Call `run()` during the same turn as the declarations
to consume the event stream or configure filtering.
If a benchmark run started automatically or through the module-level `run()`
fails, the process exit code is set to `1` unless `process.exitCode` has
already been set. Runners created with [`createRunner()`][] leave the exit code
to their caller.

## Measurement model

Each warmup and measured sample invokes the benchmark function once with a
fresh {BenchContext}. The function must either call `context.start()` and
`context.end([operations])` exactly once, or call `context.record(sample)` exactly
once to provide an externally measured sample. Setup before `start()` and
cleanup after `end()` are outside the measured region. Promise-returning
functions are awaited.

By default, ten unreported warmup invocations run before the measured samples
so that early samples are less likely to be taken before the measured code has
been optimized. A fixed warmup count does not guarantee a stable optimization
state; inspect raw `samples` and increase `warmup` when early samples are
consistently slower. Set `warmup` to `0` to measure from the first invocation.

By default, an event loop turn occurs between sample invocations. An embedded
runner can disable this using `yieldBetweenSamples`. The runner executes
benchmarks serially, but it does not provide process isolation. Other work in
the process, JIT compilation, garbage collection, CPU frequency changes, and
system load can all affect results. Keep raw samples when comparing results and
investigate noisy or skewed distributions rather than treating a confidence
interval as a pass/fail threshold.

### Garbage collection

Warmup invocations can leave garbage on the heap that is collected during the
first measured samples, charging warmup allocations to measured work. The `gc`
option forces a full garbage collection outside the measured region:

* `'none'`: No garbage collection is forced. This is the default.
* `'once'`: A full garbage collection runs after warmup, before the first
  measured sample. Garbage produced by measured samples is still collected
  during measurement, so its cost remains part of the results.
* `'sample'`: A full garbage collection runs before every measured sample. This
  reduces variance between samples, but samples that are too short to trigger a
  collection on their own exclude the cost of collecting their garbage, which
  can make allocation-heavy code appear faster than it is in practice.

Forced collection runs after `beforeEach` hooks and any event loop turn between
samples, and is excluded from benchmark timeout accounting. The effective mode
is reported as `gc` in `'bench:plan'` events. The mode can be overridden for
every benchmark through `createRunner()`, [`run()`][], or [`--bench-gc`][].

Forcing garbage collection requires the `--expose-gc` flag, which also makes
`globalThis.gc()` available to benchmark code. A benchmark whose effective mode
is `'once'` or `'sample'` fails when the flag is not set. When `--bench-gc`
selects one of these modes, the command-line runner adds `--expose-gc` to
benchmark child processes automatically.

### Measurement integrity

A statistically consistent result does not prove that a benchmark measured the
intended work. An optimizing runtime can remove work whose result is unused or
specialize it more narrowly than the workload being modeled. Framework and loop
overhead can also dominate operations that are too short. To reduce these risks:

* Make values produced by measured work observable outside the measured
  interval, for example by validating an aggregate derived from every result
  or by passing each result to [`doNotOptimize()`][]. Passing them only through
  unused local computations is insufficient.
* Perform enough operations in each sample to amortize fixed timer reads and
  calls to `context.start()` and `context.end()`. If loop bookkeeping is material
  relative to one operation, batch multiple operations per iteration and report
  the total operation count.
* Inspect raw `samples` for trends that indicate insufficient warmup or
  optimization tiering, pauses consistent with garbage collection, and
  multimodal distributions.
* Validate surprising results with an independent benchmark shape that performs
  the same intended work differently.

`node:bench` does not force a particular optimization state or infer whether an
engine eliminated work. Such controls and diagnostics are runtime-specific and
heuristic, and do not replace validating the benchmark workload. The `spec`
reporter flags rates that are implausibly fast for real work, which often
indicates eliminated work, but the absence of that warning does not prove the
work was measured.

### Dynamic sampling and variable batches

Calling `context.done()` during a measured sample completes the benchmark after
that sample. This allows a higher-level tool to treat `samples` as a maximum and
implement a dynamic sampling policy.

The number of operations can differ between samples. Summary statistics treat
each sample's `rate` as one equally weighted observation. In particular,
`summary.mean` is the arithmetic mean of the per-sample rates. It is not the
pooled throughput calculated as:

```text
1_000_000_000 * sum(sample.operations) / sum(sample.duration_ns)
```

The two values can differ when sample durations vary because pooled throughput
weights each per-sample rate by its duration. A higher-level tool that varies
batch sizes should choose the aggregation that matches its analysis. It can
calculate pooled throughput from the raw `samples`; operation counts should be
summed as `bigint` values because their total can exceed
`Number.MAX_SAFE_INTEGER` even though each count cannot.

### Comparing benchmark results

`node:bench` does not designate a benchmark as a baseline or produce a pass/fail
comparison between runs. It exposes raw samples, stable benchmark identities,
parameters, and tags so that comparison policy can remain in higher-level
tools. A tool can use `benchId` to match the same declaration and parameters
across compatible source layouts, and use a tag or its own metadata to identify
a baseline.

Comparison tools should retain the raw sample rates and verify that execution
plans and relevant environment details are comparable. The appropriate analysis
depends on the experimental design and distribution. For example, independent
samples might use Welch's t-test or a rank-based test, while observations that
were deliberately paired require paired analysis. Tools should also consider
effect sizes, uncertainty, and correction when testing multiple benchmarks.
The general-purpose {Histogram} statistics in `node:perf_hooks` can support such
analysis, but the runner does not select a method or significance threshold.

## Reusable runners

The module-level declaration functions use a shared runner and schedule it
automatically. Higher-level tools can create isolated, explicitly started
runners instead:

```mjs
import { createRunner } from 'node:bench';

const runner = createRunner({ yieldBetweenSamples: false });

runner.bench('example', { samples: 100 }, (b) => {
  const operations = chooseOperationCount();
  b.start();
  runOperations(operations);
  const sample = b.end(operations);

  if (hasEnoughData(sample)) b.done();
});

for await (const record of runner.run()) {
  // Consume structured benchmark records.
}
```

Each runner has independent declarations, hooks, filtering, and output. Unlike
the module-level declarations, creating a benchmark on an explicit runner does
not schedule execution. This allows packages to collect declarations and start
them later. Calling the explicit runner's `run()` function prevents additional
declarations and a second call to `run()` is an error.

## Command-line runner

The `--bench` flag runs one or more explicit benchmark files or glob patterns:

```console
node --bench benchmark.mjs
node --bench --bench-reporter=json 'benchmarks/**/*.js'
```

Files are sorted and executed serially. The default
`--bench-isolation=process` mode runs each file in a separate child process and
emits one aggregate summary. Structured events are transferred to the parent
without JSON conversion, preserving BigInt durations, errors, and parameter
values. Child writes to stdout and stderr are emitted as diagnostic records so
they do not corrupt reporter output.

`--bench-isolation=none` imports all files into the runner process. This mode
has lower startup overhead, but module, heap, and process state carry between
files, and user writes share stdout and stderr with reporters.

Worker-thread isolation is not a CLI mode. Each newly constructed {Worker} has a
separate V8 isolate, JavaScript heap, and event loop, typically with lower
startup cost than a child process. Reusing a worker preserves its module and heap
state. Workers also share libuv's process-wide thread pool and can share
process-global native or addon state, so they do not provide the same boundary
as process isolation.

Higher-level tools can experiment with worker isolation by loading benchmark
code inside a worker, measuring there, transferring structured sample data, and
passing it to [`context.record()`][]. The reported `duration_ns` can exclude
message transport when the worker captures both timestamps. Tools should
identify worker modules and workloads explicitly. They should not stringify
arbitrary functions or closures to move them between isolates, because closures
cannot be reconstructed with their original lexical environment.

Benchmark files passed to `--bench` should declare benchmarks but must not call
`run()`. The CLI supports `--bench-gc`, `--bench-name-pattern`,
`--bench-samples`, `--bench-warmup`, `--bench-reporter`, and
`--bench-reporter-destination`. See the [command-line options documentation][]
for details.

Preload modules passed through `--require` or `--import` should not declare
benchmarks. Such declarations are not associated with an entry file and have
an `entryFile` value of `null`. Their `fileRunId` identifies the runner or child
execution in which they occurred. With process isolation, a preload is evaluated
and its declarations run once for every benchmark child process.

## Benchmark reporters

The built-in reporters are available from the scheme-only
`node:bench/reporters` module:

```mjs
import { json, spec } from 'node:bench/reporters';
```

```cjs
const { json, spec } = require('node:bench/reporters');
```

Reporter values can be passed directly to `stream.compose()`:

```mjs
import { bench, run } from 'node:bench';
import { spec } from 'node:bench/reporters';
import process from 'node:process';

bench('example', (b) => {
  b.start();
  doWork();
  b.end(1);
});

run().compose(spec).pipe(process.stdout);
```

The built-in reporters collect a snapshot of the reporting process's
environment when they receive their first record. The snapshot contains:

* `node` {string} The value of `process.version`.
* `v8` {string} The value of `process.versions.v8`.
* `platform` {string} The value of `process.platform`.
* `arch` {string} The value of `process.arch`.
* `os` {Object} The operating system `type`, `release`, and `machine`, as
  returned by the corresponding [`os`][] functions.
* `cpus` {Object\[]} The logical CPUs grouped by `model`, with the `count` of
  each model.
* `availableParallelism` {number} The value of `os.availableParallelism()`.
* `memory` {Object} The `total` and `free` system memory in bytes, and the
  `constrained` memory limit in bytes, or `null` when the process is not
  constrained below the total system memory.
* `loadavg` {number\[]} The value of `os.loadavg()`.
* `execArgv` {string\[]} The value of `process.execArgv`.

With process isolation, reporters run in the parent process. Benchmark children
are started from the same executable, but their `execArgv` can differ.

The `spec` reporter buffers results and outputs a summary of the environment
followed by a concise table containing the sample count, mean rate, 95%
confidence interval for the mean, median rate, and warnings. A coefficient of
variation above 5% is reported as `noisy`, an absolute skewness above 1 is
reported as `skewed`, and a median rate of at least one operation per
nanosecond is reported as `implausible`, as it usually indicates that the
measured work was optimized away. The exact human-readable format is subject to
change.

The `json` reporter emits a `'bench:environment'` record containing the
environment snapshot before the first lifecycle record, and then emits every
lifecycle record as newline-delimited JSON.
BigInt values, including `duration_ns`, are encoded as decimal strings. Errors
are represented using their `name`, `message`, `stack`, `code`, `cause`, and
`errors` properties. As required by JSON, non-finite numbers are encoded as
`null`.

Custom reporters use the same composition contract. They can be transforms or
functions accepted by `stream.compose()`. The composed readable can be piped to
any writable destination:

```mjs
import { run } from 'node:bench';
import process from 'node:process';

async function* names(source) {
  for await (const { type, data } of source) {
    if (type === 'bench:complete') {
      yield `${data.name}\n`;
    }
  }
}

run().compose(names).pipe(process.stdout);
```

## `createRunner([options])`

<!-- YAML
added: v26.9.0
-->

* `options` {Object}
  * `gc` {string} Overrides the [garbage collection][] mode for every
    benchmark declared through this runner. One of `'none'`, `'once'`, or
    `'sample'`.
  * `yieldBetweenSamples` {boolean} Schedule an event loop turn between sample
    callbacks. Disabling this also prevents timer-based abort signals from
    firing between synchronous callbacks. Benchmark timeouts continue to be
    checked against a monotonic deadline. **Default:** `true`.
* Returns: {Object} An isolated benchmark runner with the following bound functions:
  * `after` {Function}
  * `afterEach` {Function}
  * `before` {Function}
  * `beforeEach` {Function}
  * `bench` {Function}
  * `describe` {Function}
  * `run` {Function}
  * `suite` {Function}

Creates an explicitly started benchmark runner. Declarations made through one
runner do not interact with declarations made through another runner or through
the module-level functions. Call the returned `run()` function to start the
runner and obtain its {BenchmarksStream}.

Each runner can be started once. Its `run()` function accepts the same options
as the module-level [`run()`][]. `run({ gc })` and `run({ yieldBetweenSamples })`
override the values passed to `createRunner()`. Unlike the module-level runner, a failed
benchmark in an explicit runner does not change the process exit code.

## `bench([name][, options], fn)`

<!-- YAML
added: v26.9.0
-->

* `name` {string} The benchmark name. **Default:** The `name` property of `fn`,
  or `'<anonymous>'` when `fn` has no name.
* `options` {Object}
  * `diagnosticChannels` {Array} String diagnostics channel names, deduplicated
    and inherited from containing suites by union. Symbol values in the array
    are silently ignored. **Default:** `[]`.
  * `gc` {string} The [garbage collection][] mode. One of `'none'`, `'once'`,
    or `'sample'`. **Default:** `'none'`.
  * `only` {boolean} When any benchmark or containing suite has `only` set,
    benchmarks without `only` in their hierarchy are skipped. **Default:**
    `false`.
  * `params` {Object} String, finite number, or boolean metadata identifying
    this benchmark configuration. Parameter keys are sorted when constructing
    the stable benchmark identity. **Default:** An empty object.
  * `samples` {number} The maximum number of measured callback invocations.
    Must be a positive 32-bit unsigned integer. The benchmark may finish earlier
    by calling `context.done()`. **Default:** `30`.
  * `signal` {AbortSignal} Allows aborting this benchmark.
  * `skip` {boolean|string} If truthy, the benchmark is skipped. A string is
    included in the result as the skip reason. **Default:** `false`.
  * `tags` {string\[]} Labels associated with the benchmark. Tags are
    lowercased, deduplicated, and inherited from containing suites by union.
    **Default:** `[]`.
  * `timeout` {number} The number of milliseconds after which the benchmark
    fails. **Default:** `Infinity`.
  * `warmup` {number} The number of unreported callback invocations before
    measured samples. Must be a 32-bit unsigned integer. **Default:** `10`.
* `fn` {Function|AsyncFunction} The benchmark function. It receives a
  {BenchContext}.
* Returns: {Promise\<Object|undefined>} Fulfills with the result when the
  top-level benchmark finishes. Inside a suite, it fulfills immediately with
  `undefined`.

Warmup invocations use the same callback and timing contract as measured
samples, but their samples are discarded. An exception, rejection, timeout,
abort, missing timing call, or duplicate timing call stops the current
benchmark. Later benchmarks continue to run.

After a timeout or abort, the runner briefly waits for asynchronous benchmark
work to settle before continuing. If it remains pending, all later benchmarks
that were selected to run fail without running so that their measurements
cannot overlap with that work.

For each warmup and measured callback, the runner subscribes to the configured
diagnostics channels. Each publication queues a context diagnostic whose
`message` is `{ name, message }`, containing the string channel name and the
published message. Subscriptions are removed when the callback settles or is
aborted.

A timeout or abort cannot interrupt synchronous JavaScript and does not forcibly
cancel asynchronous work that ignores `context.signal`.

The `benchId` is based on the declaration source file, hierarchical suite and
benchmark names, and canonicalized parameters. It is stable for repeated runs
from the same source location, but the embedded source value is not normalized
across checkout roots, module formats, operating systems, or path casing.

Execution scope is represented separately. A `runId` identifies one logical
run, while `fileRunId` identifies a file runner or child execution within that
run. The `entryFile` field records which entry-file import caused a declaration
and is `null` for declarations made by preload modules.
The same `benchId` can therefore occur under multiple `fileRunId` values when
entry files use a shared declaration helper. Declaring the same `benchId` more
than once within one file execution scope reports an error rather than merging
the samples.

### `bench.skip([name][, options], fn)`

<!-- YAML
added: v26.9.0
-->

* Returns: {Promise\<Object|undefined>}

Shorthand for `bench(name, { ...options, skip: true }, fn)`.

### `bench.only([name][, options], fn)`

<!-- YAML
added: v26.9.0
-->

* Returns: {Promise\<Object|undefined>}

Shorthand for `bench(name, { ...options, only: true }, fn)`.

## `suite([name][, options], fn)`

<!-- YAML
added: v26.9.0
-->

* `name` {string} The suite name. **Default:** The `name` property of `fn`, or
  `'<anonymous>'` when `fn` has no name.
* `options` {Object}
  * `diagnosticChannels` {Array} String diagnostics channel names inherited by
    nested suites and benchmarks. Symbol values in the array are silently
    ignored. **Default:** `[]`.
  * `only` {boolean} Selects all benchmarks nested in this suite. **Default:**
    `false`.
  * `skip` {boolean|string} Skips all benchmarks nested in this suite.
    **Default:** `false`.
  * `tags` {string\[]} Labels inherited by nested suites and benchmarks.
    **Default:** `[]`.
* `fn` {Function|AsyncFunction} A function that declares nested suites,
  benchmarks, and hooks.
* Returns: {Promise\<undefined>} Fulfills when the top-level suite finishes, or
  immediately inside another suite.

Suite functions run while declarations are collected. Promise-returning suite
functions are awaited before benchmark execution begins.

## `describe([name][, options], fn)`

<!-- YAML
added: v26.9.0
-->

* Returns: {Promise\<undefined>}

Alias for `suite()`.

## `doNotOptimize(value)`

<!-- YAML
added: v27.0.0-alpha.0.2.0
-->

* `value` {any} A value produced by measured work.
* Returns: {any} `value`.

Stores `value` where the optimizing compiler cannot prove it is unused, so the
computation that produced it is not eliminated as dead code. Returning `value`
allows the call to wrap an expression.

```mjs
import { bench, doNotOptimize } from 'node:bench';

bench('Math.sqrt', (b) => {
  const n = 1_000_000;
  b.start();
  for (let i = 0; i < n; i++) {
    doNotOptimize(Math.sqrt(i));
  }
  b.end(n);
});
```

```cjs
const { bench, doNotOptimize } = require('node:bench');

bench('Math.sqrt', (b) => {
  const n = 1_000_000;
  b.start();
  for (let i = 0; i < n; i++) {
    doNotOptimize(Math.sqrt(i));
  }
  b.end(n);
});
```

The call adds a small, constant cost to every invocation, so it is best suited
to work that takes longer than a few nanoseconds per call. For cheaper
operations, accumulate results into a value that is passed to
`doNotOptimize()` once after the measured region.

`doNotOptimize()` only prevents the result from being discarded. It does not
prevent the compiler from hoisting loop-invariant work or folding constant
inputs; vary inputs between iterations when the work would otherwise be
invariant.

`doNotOptimize()` is intended to be called only from benchmark functions while
a runner is executing them. Non-number values are retained until the current
sample finishes, after which the runner releases them. When called outside a
benchmark function, the most recent non-number value remains reachable until
`doNotOptimize()` is called again.

## `before(fn)`

<!-- YAML
added: v26.9.0
-->

* `fn` {Function|AsyncFunction} The hook function.
* Returns: {undefined}

Registers a hook that runs once before the benchmarks in the current suite.

## `after(fn)`

<!-- YAML
added: v26.9.0
-->

* `fn` {Function|AsyncFunction} The hook function.
* Returns: {undefined}

Registers a hook that runs once after the benchmarks in the current suite.

## `beforeEach(fn)`

<!-- YAML
added: v26.9.0
-->

* `fn` {Function|AsyncFunction} The hook function. It receives an object with
  the benchmark's `name`, `params`, and `signal`.
* Returns: {undefined}

Registers a hook that runs once before each complete logical benchmark in the
current suite. It does not run before every sample. Per-sample setup belongs in
the benchmark function before `context.start()` or `context.record()`.

## `afterEach(fn)`

<!-- YAML
added: v26.9.0
-->

* `fn` {Function|AsyncFunction} The hook function. It receives an object with
  the benchmark's `name`, `params`, and `signal`.
* Returns: {undefined}

Registers a hook that runs once after each complete logical benchmark in the
current suite. It does not run after every sample. Per-sample cleanup belongs
in the benchmark function after `context.end()` or `context.record()`.

## `run([options])`

<!-- YAML
added: v26.9.0
-->

* `options` {Object}
  * `gc` {string} Overrides the [garbage collection][] mode for every
    benchmark. One of `'none'`, `'once'`, or `'sample'`. **Default:** the value
    passed to `createRunner()` for an explicit runner.
  * `namePattern` {string|RegExp} Only runs benchmarks whose full hierarchical
    name matches the pattern. String values are interpreted as JavaScript
    regular expressions.
  * `samples` {number} Overrides the maximum number of measured callback
    invocations for every benchmark. Must be a positive 32-bit unsigned integer.
  * `signal` {AbortSignal} Allows aborting in-progress benchmark execution.
  * `warmup` {number} Overrides the number of unreported warmup callback
    invocations for every benchmark. Must be a 32-bit unsigned integer.
  * `yieldBetweenSamples` {boolean} Schedule an event loop turn between sample
    callbacks. **Default:** `true`, or the value passed to `createRunner()` for
    an explicit runner.
* Returns: {BenchmarksStream}

Returns the object-mode event stream for the in-process benchmark run. Call
`run()` during the same turn in which benchmarks are declared, before automatic
execution begins. Calling `run()` is optional when the returned stream is not
needed. An explicit runner created by `createRunner()` does not run
automatically, so its `run()` function may be called later.

If any benchmark fails, the process exit code is set to `1` once the run
finishes, unless `process.exitCode` has already been set.

```mjs
import { bench, run } from 'node:bench';

bench('example', { samples: 3 }, (b) => {
  b.start();
  doWork();
  b.end(1);
});

for await (const { type, data } of run()) {
  if (type === 'bench:complete' && data.error === undefined) {
    console.log(data.name, data.summary.mean);
  }
}
```

## `runFile(path[, options])`

<!-- YAML
added: v26.9.0
-->

* `path` {string|Buffer|URL} The path of one benchmark module.
* `options` {Object}
  * `env` {Object} The child process environment. Property values must be
    strings or `undefined`. This replaces, rather than extends, the parent
    environment. **Default:** A snapshot of `process.env`.
  * `execArgv` {string\[]} Node.js command-line options for the child process.
    This replaces, rather than extends, inherited options. Benchmark runner
    options, positional arguments, and options that select another execution
    mode are not allowed. **Default:** Compatible options inherited from the
    current process.
  * `signal` {AbortSignal} Terminates the child process when aborted.
* Returns: {BenchmarksStream}

Runs exactly one benchmark module in a fresh child process and returns its
object-mode event stream. A relative `path` is resolved from the current working
directory when `runFile()` is called. `path` is not interpreted as a glob.
Unless the signal is aborted or the stream is destroyed before startup, every
call uses a new child. Input discovery, ordering, concurrency, retries, and
multi-file scheduling remain the caller's responsibility.

When the Permission Model is enabled, the caller must have file system read
access to `path` and permission to create child processes.

Records use advanced child process serialization, preserving supported
structured values such as `bigint` and errors. Child writes to stdout and stderr
become `'bench:diagnostic'` records. A permission failure, module loading error,
abnormal child exit, or cancellation also emits an error diagnostic and produces
a terminal `'bench:summary'` whose `success` property is `false`; these execution
failures do not error the stream. If module evaluation fails after declaring
benchmarks, those declarations still run before the unsuccessful summary.

`env`, effective inherited options, and an explicitly provided `execArgv` are
copied when `runFile()` is called. The runner removes `NODE_OPTIONS`, replaces
IPC-related environment variables, and sets its private child-context, run
identity, and file identity variables, overriding properties with those names
in `env`. Pass child Node.js options through `execArgv`, not `NODE_OPTIONS`.
Standard `child_process` environment propagation still applies, including
`NODE_V8_COVERAGE`, permission-model options, and required z/OS variables.
Aborting `signal` before the child starts produces an `AbortError` diagnostic
without spawning it. Aborting during execution sends `SIGTERM` to the child and
escalates to `SIGKILL` if it does not exit. Destroying the returned stream
follows the same termination procedure.

## Class: `BenchContext`

An instance of `BenchContext` is passed to every benchmark invocation. A new
instance is created for every warmup and measured sample.

### `context.index`

<!-- YAML
added: v26.9.0
-->

* {number}

The zero-based invocation index within the current `context.phase`. Warmup and
measured samples have separate index sequences.

### `context.name`

<!-- YAML
added: v26.9.0
-->

* {string}

The benchmark name.

### `context.params`

<!-- YAML
added: v26.9.0
-->

* {Object}

The benchmark's canonicalized parameter metadata.

### `context.phase`

<!-- YAML
added: v26.9.0
-->

* {string}

The current sample phase. It is `'warmup'` for an unreported warmup invocation
and `'measurement'` for a measured invocation.

### `context.signal`

<!-- YAML
added: v26.9.0
-->

* {AbortSignal}

An abort signal that is triggered when the benchmark is aborted, times out, or
finishes.

### `context.start()`

<!-- YAML
added: v26.9.0
-->

* Returns: {undefined}

Starts the measured region using `process.hrtime.bigint()`. Calling `start()`
more than once is an error.

### `context.end([operations[, options]])`

<!-- YAML
added: v26.9.0
-->

* `operations` {number} The number of completed operations. Must be a positive
  safe integer. **Default:** `1`.
* `options` {Object}
  * `detail` {any} Additional structured-cloneable sample data. With CLI process
    isolation, it must also be supported by advanced child process
    serialization.
* Returns: {Object}
  * `operations` {number} The number of completed operations.
  * `duration_ns` {bigint} The duration in nanoseconds.
  * `rate` {number} The number of operations per second.
  * `detail` {any} A clone of the optional sample data, if provided.

Ends the measured region. The end timestamp is captured before `operations` is
validated. Calling `end()` before `start()`, calling it more than once, or
recording a zero-duration sample is an error. When provided, `detail` is cloned
after the end timestamp is captured, so cloning time is outside the measured
region.

### `context.record(sample)`

<!-- YAML
added: v26.9.0
-->

* `sample` {Object}
  * `operations` {number} The number of completed operations. Must be a positive
    safe integer. **Default:** `1`.
  * `duration_ns` {bigint} An externally measured positive duration in
    nanoseconds no greater than `Number.MAX_SAFE_INTEGER`.
  * `detail` {any} Additional structured-cloneable sample data. With CLI process
    isolation, it must also be supported by advanced child process
    serialization.
* Returns: {Object}
  * `operations` {number} The number of completed operations.
  * `duration_ns` {bigint} The duration in nanoseconds.
  * `rate` {number} The number of operations per second.
  * `detail` {any} A clone of the optional sample data, if provided.

Records a measurement made by another clock or execution environment. This is
useful when a higher-level tool measures work in a worker and needs to exclude
message transport from the duration. `record()` is mutually exclusive with
`start()` and `end()` within one callback and must be called exactly once.

### `context.diagnostic(message[, options])`

<!-- YAML
added: v26.9.0
-->

* `message` {any} A structured-cloneable diagnostic value. With CLI process
  isolation, it must also be supported by advanced child process serialization.
* `options` {Object}
  * `level` {string} Either `'info'` or `'warning'`. **Default:** `'info'`.
  * `detail` {any} Additional structured-cloneable diagnostic data. With CLI
    process isolation, it must also be supported by advanced child process
    serialization.
* Returns: {undefined}

Queues a diagnostic associated with the current benchmark, phase, and sample
index. Multiple diagnostics preserve call order. They are emitted after the
sample callback settles and before that sample's `'bench:sample'` event. Warmup
diagnostics are emitted even though warmup samples are not. Diagnostics queued
before a callback failure are emitted before the failed `'bench:complete'`
event and do not themselves cause the benchmark to fail. If a timeout or abort
wins before the callback settles, queued diagnostics might not be emitted.

The message and detail are cloned synchronously. Options are also validated
synchronously. Calling `diagnostic()` between `context.start()` and
`context.end()` therefore includes that work in the measured duration. Invalid
arguments or an uncloneable message or detail violate the sample contract.

### `context.done()`

<!-- YAML
added: v26.9.0
-->

* Returns: {undefined}

Requests successful benchmark completion after the current measured sample.
The callback must still call either `start()` and `end()`, or `record()`.
Calling `done()` during a warmup invocation is an error. The configured
`samples` value remains the maximum number of measured invocations if `done()`
is not called.

## Class: `BenchmarksStream`

`BenchmarksStream` is an object-mode {stream.Readable}. Each lifecycle record is
both emitted as a named event and made available on the stream as
`{ type, data }`.

The events are emitted in execution order:

* `'bench:plan'`
* `'bench:start'`
* `'bench:sample'`
* `'bench:complete'`
* `'bench:diagnostic'`
* `'bench:summary'`

Named event payloads, readable records, and benchmark completion values are
independent snapshots. Mutating a value received through one delivery mechanism
does not change values received through the others. As with other
{EventEmitter} events, multiple listeners for the same named event receive the
same event payload. Memory referenced through a {SharedArrayBuffer} remains
shared, following structured clone semantics.

Once a consumer starts reading, the runner honors the stream's object-mode
high-water mark and waits between records when the consumer is slower than the
producer. These waits occur after sample timing has ended, and records are not
dropped. Snapshot creation and delivery waits are excluded from benchmark
timeout accounting. Before readable consumption starts, records accumulate in
the standard readable buffer and are included in `readableLength`. This keeps an
unread stream and a consumer using only named events from deadlocking, but the
buffer can grow without bound. A named-event-only consumer that does not need
readable records should call `stream.resume()` to discard them. Destroying the
stream stops readable delivery but does not cancel benchmark execution, so
benchmark completion promises still settle. Automatically scheduled
module-level runs drain their stream internally.

With process isolation, each record sent by a child is acknowledged only after
the parent has accepted it. A child sends no additional record until it receives
that acknowledgement, bounding the IPC relay when a reporter is slow.

Every benchmark-scoped event contains `runId`, `fileRunId`, `entryFile`,
`benchId`, `parentId`, and `namePath`. `runId` and `fileRunId` are opaque and
change between runs. `entryFile` identifies the top-level benchmark file whose
loading caused the declaration, while `file` identifies the source location of
the declaration itself. `parentId` is based on the containing suite's source
file and hierarchical name path.

After asynchronous suite declarations settle, an in-process runner emits one
`'bench:plan'` event for every benchmark it collected, in declaration order.
All plans from that runner are emitted before its suite hooks or benchmark
callbacks run. With process isolation, files run in separate children, so plans
for a later file are emitted after an earlier child has completed. With no
isolation, all files share one runner and their plans are emitted before any
benchmark executes. Plan data contains the benchmark-scoped identity, location,
tags, and parameters described in [benchmark result][], together with:

* `gc` {string} The effective [garbage collection][] mode after run-level
  overrides.
* `diagnosticChannels` {string\[]} The inherited string channel names
  subscribed to during each callback.
* `samples` {number} The effective maximum number of measured callback
  invocations after run-level overrides.
* `warmup` {number} The effective number of unreported warmup callback
  invocations after run-level overrides.
* `timeout` {number|null} The timeout in milliseconds, or `null` when no timeout
  is configured.
* `yieldBetweenSamples` {boolean} Whether an event loop turn is scheduled between
  sample callbacks.
* `selected` {boolean} Whether the benchmark is eligible to run after applying
  `skip`, `only`, and `namePattern` selection. Execution can still be prevented
  by a duplicate declaration, suite build, hook, abort, or other runtime failure.
* `skip` {boolean|string} When `selected` is `false`, the explicit skip value or
  the selection reason, such as `'only'` or `'name pattern'`.

The plan contains execution settings known to the runner. Runtime version,
operating system, processor, and other environment metadata are intentionally
left for reporters and higher-level tools to collect. The built-in reporters
include an [environment snapshot][benchmark reporters].

`'bench:complete'` data contains a [benchmark result][]. A failed result has an
additional `error` property and may contain samples recorded before the error.
A skipped result has an additional `skip` property and an empty `samples`
array. `'bench:diagnostic'` reports loading, suite, and hook errors as well as
public context diagnostics. A context diagnostic contains the benchmark-scoped
identity fields, `phase`, `index`, `message`, `level`, source location, and
optional `detail`. `'bench:summary'` contains overall `runId`, `fileRunId`,
`entryFile`, `success`, `counts`, `duration_ns`, and `file` properties.
`fileRunId`, `entryFile`, and `file` are {string|null}; they are `null` when the
summary aggregates multiple files.

## Sample result

Each measured sample has the following properties:

* `operations` {number} The positive operation count passed to
  `context.end()` or `context.record()`.
* `duration_ns` {bigint} The measured duration in nanoseconds.
* `rate` {number} Operations per second.
* `detail` {any} The optional cloned sample detail.

## Benchmark result

A completed benchmark result contains:

* `runId` {string} The opaque logical run identity.
* `fileRunId` {string} The opaque file runner or child execution identity.
* `entryFile` {string|null} The top-level file that caused this declaration.
* `benchId` {string} The stable declaration identity within the same source
  layout.
* `parentId` {string|null} The stable containing suite identity.
* `name` {string} The benchmark name.
* `namePath` {string\[]} The hierarchical suite and benchmark names.
* `file` {string} The declaration source file.
* `line` {number} The source line.
* `column` {number} The source column.
* `tags` {string\[]} The inherited canonical tags.
* `params` {Object} The canonical parameter metadata.
* `samples` {Object\[]} The exact measured samples in measurement invocation
  order.
* `summary` {Object}
  * `mean` {number} The equally weighted arithmetic mean of per-sample rates,
    not pooled throughput across all operations and durations.
  * `median` {number} The median per-sample rate.
  * `min` {number} The minimum per-sample rate.
  * `max` {number} The maximum per-sample rate.
  * `stddev` {number} The population standard deviation of rates.
  * `coefficientOfVariation` {number} `stddev / mean`.
  * `confidenceInterval` {Object} The 95% Student's t confidence interval for
    the mean rate, with `lower` and `upper` properties.
  * `medianConfidenceInterval` {Object} The 95% nonparametric confidence
    interval for the median rate, with `lower` and `upper` properties.
  * `skewness` {number} The skewness of the scaled rate histogram.

[`--bench-gc`]: cli.md#--bench-gcmode
[`context.record()`]: #contextrecordsample
[`createRunner()`]: #createrunneroptions
[`doNotOptimize()`]: #donotoptimizevalue
[`os`]: os.md
[`run()`]: #runoptions
[benchmark reporters]: #benchmark-reporters
[benchmark result]: #benchmark-result
[command-line options documentation]: cli.md#--bench
[garbage collection]: #garbage-collection
