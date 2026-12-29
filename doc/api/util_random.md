# Random numbers

<!--introduced_in=REPLACEME-->

<!-- YAML
added: REPLACEME
-->

> Stability: 1.0 - Early development

<!-- source_link=lib/util/random.js -->

The `node:util/random` module generates random numbers that follow a statistical
distribution, from generators that can be seeded. Typical uses are simulations,
load generation, benchmarks, and tests with random input that can be repeated.

> The values are **not** suitable for security. They can be repeated by anybody
> who knows the seed, and seeds are short enough to be guessed. Use
> [`crypto.randomBytes()`][], [`crypto.randomInt()`][], or
> [`crypto.randomUUID()`][] for passwords, tokens, keys, and identifiers that must
> not be guessed.

The module is only available when Node.js is started with the
[`--experimental-random`][] flag, and only under the `node:` scheme:

```mjs
import { SeededRandom } from 'node:util/random';
```

```cjs
const { SeededRandom } = require('node:util/random');
```

## Generating values

A {SeededRandom} object has methods that return one value, such as
[`random.random()`][] and [`random.pick()`][]. For everything else it creates
_samplers_, which generate any number of values with the same distribution.

```mjs
import { SeededRandom } from 'node:util/random';

const random = new SeededRandom('my seed');

// Latencies with a median of about 20 ms and a long tail.
const latency = random.logNormal(3, 0.5);
console.log(latency.sample());

// Many values at once.
const values = latency.fill(new Float64Array(1000));

// Which of 10,000 keys a request is for. A few of them are very popular.
const key = random.zipf(10_000, 1.1);
console.log(key.sample());
```

```cjs
const { SeededRandom } = require('node:util/random');

const random = new SeededRandom('my seed');

// Latencies with a median of about 20 ms and a long tail.
const latency = random.logNormal(3, 0.5);
console.log(latency.sample());

// Many values at once.
const values = latency.fill(new Float64Array(1000));

// Which of 10,000 keys a request is for. A few of them are very popular.
const key = random.zipf(10_000, 1.1);
console.log(key.sample());
```

Create a sampler once and keep it. Creating one takes much longer than
generating a value, and samplers generate values in batches:

```js
// Slow
for (let i = 0; i < 1000; i++) use(random.normal(5, 2).sample());

// Fast
const normal = random.normal(5, 2);
for (let i = 0; i < 1000; i++) use(normal.sample());
```

[`sampler.fill()`][] with a {Float64Array} is the fastest way to get many values.

## Choosing a distribution

If there are measurements of what is to be imitated, [`random.empirical()`][] can
reproduce them without having to choose a distribution. Otherwise, the following
tables list what each distribution is commonly used for.

For load generation, a typical combination is [`random.arrivals()`][] for the
times of requests, [`random.weighted()`][] for the kind of request,
[`random.zipf()`][] for the key that is requested, and [`random.logNormal()`][]
for the size of the payload.

[`sampler.truncate()`][] limits the values where a distribution allows some that
are not possible in reality.

### Continuous values

| Method                     | Common uses                                                                                |
| -------------------------- | ------------------------------------------------------------------------------------------ |
| [`random.uniform()`][]     | Points in a range, jitter for retries, Monte Carlo sampling                                |
| [`random.normal()`][]      | Measurement errors, natural variation around an average                                    |
| [`random.logNormal()`][]   | Response times, sizes of files and payloads, incomes                                       |
| [`random.exponential()`][] | Time between independent events, such as the arrival of requests                           |
| [`random.gamma()`][]       | Total time of several steps, amounts of rain, sizes of insurance claims                    |
| [`random.beta()`][]        | Probabilities and rates that are not known exactly, such as conversion rates in A/B tests  |
| [`random.pareto()`][]      | Quantities dominated by a few huge values, such as file sizes, session lengths, or wealth  |
| [`random.weibull()`][]     | Time until a component fails, wind speeds                                                  |
| [`random.triangular()`][]  | Estimates for which only the limits and the most likely value are known                    |
| [`random.irwinHall()`][]   | Sums of uniform values, such as accumulated rounding errors                                |
| [`random.bates()`][]       | Bell-shaped values with hard limits, means of uniform values                               |
| [`random.chiSquared()`][]  | Goodness-of-fit tests, variances of samples                                                |
| [`random.studentT()`][]    | Statistics of small samples, errors with more outliers than a normal distribution          |
| [`random.fisherF()`][]     | Comparisons of variances, such as analysis of variance (ANOVA)                             |
| [`random.cauchy()`][]      | Testing how code copes with extreme outliers, resonance in physics                         |
| [`random.logistic()`][]    | Growth models, choice models, logistic regression                                          |
| [`random.laplace()`][]     | Errors with a sharp peak and long tails, changes of prices                                 |
| [`random.gumbel()`][]      | Maximums, such as the peak load of each day or flood levels                                |
| [`random.rayleigh()`][]    | Distance from a target with errors in two dimensions, fading of radio signals, wind speeds |
| [`random.vonMises()`][]    | Directions, and times in a cycle, such as the time of day                                  |

### Integers

| Method                          | Common uses                                                                                     |
| ------------------------------- | ----------------------------------------------------------------------------------------------- |
| [`random.int()`][]              | Indexes, port numbers, dice                                                                     |
| [`random.bernoulli()`][]        | Events that happen or not, such as injected faults, cache hits, or sampled traces               |
| [`random.binomial()`][]         | Number of successes in a fixed number of attempts, such as failed requests per batch            |
| [`random.geometric()`][]        | Number of failed attempts before the first success, such as retries                             |
| [`random.negativeBinomial()`][] | Counts that vary more than those of [`random.poisson()`][], such as errors that occur in bursts |
| [`random.hypergeometric()`][]   | Drawing without replacement, such as quality inspections or hands of cards                      |
| [`random.poisson()`][]          | Number of independent events in an interval, such as requests per second                        |
| [`random.zipf()`][]             | Popularity, such as that of cache keys, URLs, database rows, or words                           |
| [`random.weighted()`][]         | Choices with fixed proportions, such as 90% reads and 10% writes                                |

### Measured data

| Method                   | Common uses                                                                          |
| ------------------------ | ------------------------------------------------------------------------------------ |
| [`random.empirical()`][] | Imitating recorded values, such as latencies in production, and bootstrap resampling |

### Combinations

| Method                 | Common uses                                                                    |
| ---------------------- | ------------------------------------------------------------------------------ |
| [`random.mixture()`][] | Values with several causes, such as the latency of cache hits and cache misses |

### Several values that depend on each other

| Method                            | Common uses                                                               |
| --------------------------------- | ------------------------------------------------------------------------- |
| [`random.multinomial()`][]        | Dividing a total among categories, such as 1,000 requests among endpoints |
| [`random.dirichlet()`][]          | Proportions that add up to 1, such as a mix of traffic that varies        |
| [`random.multivariateNormal()`][] | Values that are correlated, such as the use of CPU and memory             |

## Reproducibility

The same seed, followed by the same calls, results in the same values. This does
not depend on the operating system or the processor.

While this module is experimental, any release of Node.js can change the values
that belong to a seed. Store generated values instead of a seed if they have to
remain the same.

Every sampler has a generator of its own. How many values are taken from one
sampler has no influence on the others, and [`sampler.sample()`][] and
[`sampler.fill()`][] can be mixed freely. However, the generators are assigned in
the order in which samplers are created. Adding a sampler changes the values of
those that are created after it. Use [`random.fork()`][] where that matters:

```mjs
import { SeededRandom } from 'node:util/random';

const random = new SeededRandom(42);

// Neither depends on whether the other one exists.
const arrivals = random.fork('arrivals').exponential(100);
const sizes = random.fork('sizes').logNormal(8, 1);
```

```cjs
const { SeededRandom } = require('node:util/random');

const random = new SeededRandom(42);

// Neither depends on whether the other one exists.
const arrivals = random.fork('arrivals').exponential(100);
const sizes = random.fork('sizes').logNormal(8, 1);
```

Forks are also the way to distribute work to several threads or processes. Each
of them can create the same {SeededRandom} object and fork it with a number of
its own.

## Use in tests

Random input finds cases that nobody thought of, but a failure is only useful if
it can be repeated. This [`node:test`][] example compares a function with a
simpler one that is known to be correct. Every run has a new seed, which is part
of the output:

```mjs
import assert from 'node:assert';
import process from 'node:process';
import { test } from 'node:test';
import { SeededRandom } from 'node:util/random';

// Repeat a failed run by setting TEST_SEED to the seed that it printed.
const { TEST_SEED } = process.env;
const random = new SeededRandom(TEST_SEED ? BigInt(TEST_SEED) : undefined);

// The function to test: the index of the first item that is not less than value.
function lowerBound(sorted, value) {
  let low = 0;
  let high = sorted.length;
  while (low < high) {
    const middle = (low + high) >>> 1;
    if (sorted[middle] < value) low = middle + 1;
    else high = middle;
  }
  return low;
}

test('lowerBound() agrees with a linear search', (t) => {
  t.diagnostic(`TEST_SEED=${random.seed}`);

  const input = random.fork(t.name);
  const length = input.int(0, 50);
  // A small range, so that there are duplicates.
  const item = input.int(-20, 20);

  for (let i = 0; i < 1000; i++) {
    const sorted = item.fill(new Int32Array(length.sample())).sort();
    const value = item.sample();

    const index = sorted.findIndex((x) => x >= value);
    const expected = index === -1 ? sorted.length : index;
    assert.strictEqual(lowerBound(sorted, value), expected,
                       `lowerBound([${sorted}], ${value})`);
  }
});
```

```cjs
const assert = require('node:assert');
const { test } = require('node:test');
const { SeededRandom } = require('node:util/random');

// Repeat a failed run by setting TEST_SEED to the seed that it printed.
const { TEST_SEED } = process.env;
const random = new SeededRandom(TEST_SEED ? BigInt(TEST_SEED) : undefined);

// The function to test: the index of the first item that is not less than value.
function lowerBound(sorted, value) {
  let low = 0;
  let high = sorted.length;
  while (low < high) {
    const middle = (low + high) >>> 1;
    if (sorted[middle] < value) low = middle + 1;
    else high = middle;
  }
  return low;
}

test('lowerBound() agrees with a linear search', (t) => {
  t.diagnostic(`TEST_SEED=${random.seed}`);

  const input = random.fork(t.name);
  const length = input.int(0, 50);
  // A small range, so that there are duplicates.
  const item = input.int(-20, 20);

  for (let i = 0; i < 1000; i++) {
    const sorted = item.fill(new Int32Array(length.sample())).sort();
    const value = item.sample();

    const index = sorted.findIndex((x) => x >= value);
    const expected = index === -1 ? sorted.length : index;
    assert.strictEqual(lowerBound(sorted, value), expected,
                       `lowerBound([${sorted}], ${value})`);
  }
});
```

```console
$ node --experimental-random --test lower-bound.test.mjs
$ TEST_SEED=1234567890 node --experimental-random --test lower-bound.test.mjs
```

The conversion with `BigInt()` is necessary, because the string `'1'` is not the
same seed as the number `1`. The fork with the name of the test gives every test
in the file input of its own. A test that failed gets the same input again when
it runs alone, for example with [`--test-name-pattern`][], or in another order.

Use a fixed seed for tests that should do the same every time. The following
example simulates a service that is not reliable:

```mjs
import assert from 'node:assert';
import { test } from 'node:test';
import { SeededRandom } from 'node:util/random';

// The function to test.
async function retry(fn, attempts) {
  for (let i = 1; ; i++) {
    try {
      return await fn();
    } catch (err) {
      if (i === attempts) throw err;
    }
  }
}

test('retry() hides failures until it runs out of attempts', async () => {
  // 30% of the calls fail.
  const fails = new SeededRandom(42).bernoulli(0.3);

  for (let i = 0; i < 1000; i++) {
    const outcomes = [];
    const service = async () => {
      const failed = fails.sample() === 1;
      outcomes.push(failed);
      if (failed) throw new Error('unavailable');
      return 'ok';
    };

    const result = await retry(service, 3).catch((err) => err.message);

    // It stops at the first success, and after three failures.
    const last = outcomes.pop();
    assert.ok(outcomes.length < 3 && outcomes.every((failed) => failed));
    assert.strictEqual(result, last ? 'unavailable' : 'ok');
    if (last) assert.strictEqual(outcomes.length, 2);
  }
});
```

```cjs
const assert = require('node:assert');
const { test } = require('node:test');
const { SeededRandom } = require('node:util/random');

// The function to test.
async function retry(fn, attempts) {
  for (let i = 1; ; i++) {
    try {
      return await fn();
    } catch (err) {
      if (i === attempts) throw err;
    }
  }
}

test('retry() hides failures until it runs out of attempts', async () => {
  // 30% of the calls fail.
  const fails = new SeededRandom(42).bernoulli(0.3);

  for (let i = 0; i < 1000; i++) {
    const outcomes = [];
    const service = async () => {
      const failed = fails.sample() === 1;
      outcomes.push(failed);
      if (failed) throw new Error('unavailable');
      return 'ok';
    };

    const result = await retry(service, 3).catch((err) => err.message);

    // It stops at the first success, and after three failures.
    const last = outcomes.pop();
    assert.ok(outcomes.length < 3 && outcomes.every((failed) => failed));
    assert.strictEqual(result, last ? 'unavailable' : 'ok');
    if (last) assert.strictEqual(outcomes.length, 2);
  }
});
```

Do not expect specific random values in a test, such as the number of calls that
failed. They can change with the version of Node.js, as described in
[Reproducibility][].

## Use in benchmarks

The input of a benchmark can matter as much as the code. A cache, for example, is
much more effective if some keys are more popular than others. This
[`node:bench`][] example measures both cases:

```mjs
import { bench, doNotOptimize, suite } from 'node:bench';
import { SeededRandom } from 'node:util/random';

// The code to measure: a cache that evicts the least recently used item.
class LRUCache {
  #items = new Map();
  #capacity;

  constructor(capacity) {
    this.#capacity = capacity;
  }

  get(key, load) {
    let value = this.#items.get(key);
    if (value !== undefined) {
      this.#items.delete(key);
    } else {
      value = load(key);
      if (this.#items.size === this.#capacity) {
        this.#items.delete(this.#items.keys().next().value);
      }
    }
    this.#items.set(key, value);
    return value;
  }
}

const count = 100_000;
const load = (key) => ({ key });

suite('LRUCache with 1,000 of 100,000 items', () => {
  const random = new SeededRandom(42);
  const distributions = {
    uniform: random.fork('uniform').int(1, count),
    zipf: random.fork('zipf').zipf(count, 1.1),
  };

  for (const [name, sampler] of Object.entries(distributions)) {
    const cache = new LRUCache(1000);
    const keys = new Uint32Array(10_000);

    bench(name, { params: { distribution: name } }, (b) => {
      // New keys for every sample, generated before the clock starts.
      sampler.fill(keys);

      b.start();
      for (let i = 0; i < keys.length; i++) {
        doNotOptimize(cache.get(keys[i], load));
      }
      b.end(keys.length);
    });
  }
});
```

```cjs
const { bench, doNotOptimize, suite } = require('node:bench');
const { SeededRandom } = require('node:util/random');

// The code to measure: a cache that evicts the least recently used item.
class LRUCache {
  #items = new Map();
  #capacity;

  constructor(capacity) {
    this.#capacity = capacity;
  }

  get(key, load) {
    let value = this.#items.get(key);
    if (value !== undefined) {
      this.#items.delete(key);
    } else {
      value = load(key);
      if (this.#items.size === this.#capacity) {
        this.#items.delete(this.#items.keys().next().value);
      }
    }
    this.#items.set(key, value);
    return value;
  }
}

const count = 100_000;
const load = (key) => ({ key });

suite('LRUCache with 1,000 of 100,000 items', () => {
  const random = new SeededRandom(42);
  const distributions = {
    uniform: random.fork('uniform').int(1, count),
    zipf: random.fork('zipf').zipf(count, 1.1),
  };

  for (const [name, sampler] of Object.entries(distributions)) {
    const cache = new LRUCache(1000);
    const keys = new Uint32Array(10_000);

    bench(name, { params: { distribution: name } }, (b) => {
      // New keys for every sample, generated before the clock starts.
      sampler.fill(keys);

      b.start();
      for (let i = 0; i < keys.length; i++) {
        doNotOptimize(cache.get(keys[i], load));
      }
      b.end(keys.length);
    });
  }
});
```

```console
$ node --experimental-random --experimental-bench --bench lru.bench.mjs
```

Use a fixed seed, so that every run measures the same work, and generate the
input before `context.start()`, so that it is not part of the result. New input
for every sample avoids measuring how well the processor has learned one
particular sequence.

To compare implementations, give each of them the same input. A sampler that they
share would not do that, because each benchmark would continue where the previous
one stopped:

```mjs
import { bench, doNotOptimize, suite } from 'node:bench';
import { Buffer } from 'node:buffer';
import { SeededRandom } from 'node:util/random';

const text = Buffer.alloc(65_536, 'Some text. ').toString();
const encoder = new TextEncoder();
const implementations = {
  'Buffer.from()': (string) => Buffer.from(string),
  'TextEncoder': (string) => encoder.encode(string),
};

suite('encode strings of mixed lengths', () => {
  for (const [name, encode] of Object.entries(implementations)) {
    // The same seed for each of them, and therefore the same strings.
    const random = new SeededRandom(42);
    // A median of about 150 characters, and a few that are much longer.
    const length = random.logNormal(5, 1.5).truncate(1, 65_536);
    const lengths = new Uint32Array(1000);

    bench(name, (b) => {
      const strings = Array.from(length.fill(lengths), (n) => text.slice(0, n));

      b.start();
      for (let i = 0; i < strings.length; i++) {
        doNotOptimize(encode(strings[i]));
      }
      b.end(strings.length);
    });
  }
});
```

```cjs
const { bench, doNotOptimize, suite } = require('node:bench');
const { SeededRandom } = require('node:util/random');

const text = Buffer.alloc(65_536, 'Some text. ').toString();
const encoder = new TextEncoder();
const implementations = {
  'Buffer.from()': (string) => Buffer.from(string),
  'TextEncoder': (string) => encoder.encode(string),
};

suite('encode strings of mixed lengths', () => {
  for (const [name, encode] of Object.entries(implementations)) {
    // The same seed for each of them, and therefore the same strings.
    const random = new SeededRandom(42);
    // A median of about 150 characters, and a few that are much longer.
    const length = random.logNormal(5, 1.5).truncate(1, 65_536);
    const lengths = new Uint32Array(1000);

    bench(name, (b) => {
      const strings = Array.from(length.fill(lengths), (n) => text.slice(0, n));

      b.start();
      for (let i = 0; i < strings.length; i++) {
        doNotOptimize(encode(strings[i]));
      }
      b.end(strings.length);
    });
  }
});
```

## Class: `SeededRandom`

<!-- YAML
added: REPLACEME
-->

### `new SeededRandom([seed])`

<!-- YAML
added: REPLACEME
-->

* `seed` {number|bigint|string|Object} One of the following:

  * An integer from `0` to [`Number.MAX_SAFE_INTEGER`][], or a {bigint} from `0n`
    to `2n ** 64n - 1n`.
  * A string of any length.
  * An object that provides another source of randomness:
    * `source` {Function} Returns a number that is greater than or equal to 0 and
      less than 1, like [`Math.random()`][]. Called without arguments.

  **Default:** an unpredictable seed, which is available as [`random.seed`][].

The values come from the ChaCha12 stream cipher, with the seed as the key.

A string is converted to a 64-bit number. The string `'1'` and the number `1` are
different seeds.

```mjs
import { SeededRandom } from 'node:util/random';

const random = new SeededRandom();
console.log(`Repeat this with new SeededRandom(${random.seed}n)`);
```

```cjs
const { SeededRandom } = require('node:util/random');

const random = new SeededRandom();
console.log(`Repeat this with new SeededRandom(${random.seed}n)`);
```

With a `source`, all randomness comes from that function. This makes it possible
to use another generator, but is much slower. The following applies:

* Samplers request 64 numbers at a time, before they are needed. All samplers of
  a {SeededRandom} object use the same function, so their values depend on each
  other.
* An exception that is thrown by the function is passed on to the caller. If that
  happens in [`sampler.fill()`][], the content of the array is unspecified.
* Some algorithms repeat an attempt until it is successful. After 128 failures in
  a row, which does not happen with random values, they use the most likely value
  instead. This means that functions that always return the same number, as is
  common in tests, can be used with every distribution.
* [`random.fork()`][] and the methods that access the state throw an error.

```mjs
import { SeededRandom } from 'node:util/random';

const random = new SeededRandom({ source: Math.random });
```

```cjs
const { SeededRandom } = require('node:util/random');

const random = new SeededRandom({ source: Math.random });
```

### `random.seed`

<!-- YAML
added: REPLACEME
-->

* Type: {bigint|undefined}

The seed as a bigint, whichever type was passed to the constructor. For a
string, this is the 64-bit value that is derived from it. Passing the value to
`new SeededRandom()` results in the same generator. It is `undefined` if there
is a custom source.

### `random.random()`

<!-- YAML
added: REPLACEME
-->

* Returns: {number}

Returns a number that is greater than or equal to 0 and less than 1. It is a
multiple of 2<sup>-53</sup>.

### `random.pick(list)`

<!-- YAML
added: REPLACEME
-->

* `list` {Array|TypedArray}
* Returns: {any}

Returns an element of `list`, all of which are equally likely. Returns
`undefined` if the list is empty.

To give elements different probabilities, use an index from
[`random.weighted()`][]:

```mjs
import { SeededRandom } from 'node:util/random';

const random = new SeededRandom();
const methods = ['GET', 'POST', 'DELETE'];
const index = random.weighted([90, 9, 1]);
console.log(methods[index.sample()]);
```

```cjs
const { SeededRandom } = require('node:util/random');

const random = new SeededRandom();
const methods = ['GET', 'POST', 'DELETE'];
const index = random.weighted([90, 9, 1]);
console.log(methods[index.sample()]);
```

### `random.choose(list, count[, options])`

<!-- YAML
added: REPLACEME
-->

* `list` {Array|TypedArray}
* `count` {integer} The number of elements to choose. Must not be greater than the
  length of `list`.
* `options` {Object}
  * `weights` {number\[]|TypedArray} The weight of each element. Elements with a
    weight of zero are never chosen. **Default:** all elements are equally likely.
* Returns: {Array}

Chooses elements without choosing any of them twice, and returns them in random
order. With `weights`, this is equivalent to choosing one element after the
other, each time from those that are left, with a probability proportional to its
weight.

Every call with `weights` has to read all of them. To choose from a long list many
times, create a sampler with [`random.weighted()`][] and skip what was chosen
already. The probabilities are the same. This is slow only if most of the weight
belongs to fewer than `count` elements.

```js
const index = random.weighted(weights);

function chooseIndexes(count) {
  const chosen = new Set();
  while (chosen.size < count) chosen.add(index.sample());
  return [...chosen];
}
```

### `random.shuffle(list)`

<!-- YAML
added: REPLACEME
-->

* `list` {Array|TypedArray}
* Returns: {Array|TypedArray} The same `list`.

Shuffles `list` in place.

### `random.permutation(count)`

<!-- YAML
added: REPLACEME
-->

* `count` {integer} From `1` to `2 ** 50`.
* Returns: {Permutation}

The integers from 0 to `count - 1` in random order. Large permutations are
calculated instead of stored, so this works for ranges that do not fit into
memory. Use [`random.shuffle()`][] for lists that already exist.

One use is to spread the popular items of [`random.zipf()`][], which are
otherwise those with the lowest numbers:

```mjs
import { SeededRandom } from 'node:util/random';

const random = new SeededRandom();
const count = 1_000_000_000;
const rank = random.zipf(count);
const ids = random.permutation(count);
console.log(ids.get(rank.sample() - 1));
```

```cjs
const { SeededRandom } = require('node:util/random');

const random = new SeededRandom();
const count = 1_000_000_000;
const rank = random.zipf(count);
const ids = random.permutation(count);
console.log(ids.get(rank.sample() - 1));
```

### `random.bytes(buffer[, options])`

<!-- YAML
added: REPLACEME
-->

* `buffer` {ArrayBuffer|SharedArrayBuffer|Buffer|TypedArray|DataView}
* `options` {Object}
  * `compressibility` {number} From `0` to `1`. Approximately by how much
    compression reduces the size. **Default:** `0`
* Returns: {ArrayBuffer|SharedArrayBuffer|Buffer|TypedArray|DataView} The same
  `buffer`.

Fills `buffer` with random bytes, for example to create the content of files and
requests. The bytes are not suitable for keys or tokens. Use
[`crypto.randomBytes()`][] for those.

Random bytes cannot be compressed, unlike most real data. With
`compressibility`, some of them are replaced by zeros. The result is similar for
all common compression algorithms, but the content does not resemble text or any
other format.

```mjs
import { Buffer } from 'node:buffer';
import { gzipSync } from 'node:zlib';
import { SeededRandom } from 'node:util/random';

const random = new SeededRandom(42);
const body = random.bytes(Buffer.alloc(100_000), { compressibility: 0.75 });
console.log(gzipSync(body).length); // About 25,000
```

```cjs
const { Buffer } = require('node:buffer');
const { gzipSync } = require('node:zlib');
const { SeededRandom } = require('node:util/random');

const random = new SeededRandom(42);
const body = random.bytes(Buffer.alloc(100_000), { compressibility: 0.75 });
console.log(gzipSync(body).length); // About 25,000
```

### `random.arrivals(rate[, options])`

<!-- YAML
added: REPLACEME
-->

* `rate` {number|Function|Sampler} The average number of events per unit of time,
  a function that returns it for a time, or a sampler that provides it for each
  interval.
  * `time` {number}
  * Returns: {number} From `0` to `maxRate`.
* `options` {Object}
  * `maxRate` {number} The highest rate that the function returns. Required if
    `rate` is a function, and not allowed otherwise.
  * `interval` {number} How long each value of the sampler is used. Required if
    `rate` is a {Sampler}, and not allowed otherwise.
  * `start` {number} **Default:** `0`
  * `end` {number} **Default:** `Infinity`
* Returns: {Iterator} The times of the events, in ascending order.

Times at which independent events occur, such as requests from many users. All of
them are greater than `start` and less than `end`. Without an `end`, the iterator
does not finish.

If the rate is constant, the time between events has the same distribution as
[`random.exponential()`][]. That is not enough if the rate changes, because an
interval that begins while the rate is low could skip a short peak. This method
takes every change into account:

```mjs
import { SeededRandom } from 'node:util/random';

// 10 requests per second, and 500 during the third second.
const rate = (time) => (time >= 2 && time < 3 ? 500 : 10);
const arrivals = new SeededRandom().arrivals(rate, { maxRate: 500, end: 5 });

for (const time of arrivals) {
  console.log(`Send a request after ${time} seconds`);
}
```

```cjs
const { SeededRandom } = require('node:util/random');

// 10 requests per second, and 500 during the third second.
const rate = (time) => (time >= 2 && time < 3 ? 500 : 10);
const arrivals = new SeededRandom().arrivals(rate, { maxRate: 500, end: 5 });

for (const time of arrivals) {
  console.log(`Send a request after ${time} seconds`);
}
```

The function is called on average `maxRate` times per unit of time, so it should
be fast, and `maxRate` should not be higher than necessary. Without an `end`, an
error is thrown if there is no event after 10 million calls in a row.

An error is also thrown if the rate is so high that the time stops advancing
because the differences are below the precision of a {number}. To avoid this, use
times that are relative to a `start` of `0`.

Real traffic is often more bursty than independent events are. With a {Sampler}
as the rate, every interval has a random rate of its own. The values are rates,
not the time between events, and must not be negative:

```mjs
import { SeededRandom } from 'node:util/random';

const random = new SeededRandom();
// 100 requests per second on average, but usually from 50 to 150.
const rate = random.gamma(4, 25);
const arrivals = random.arrivals(rate, { interval: 1, end: 60 });
console.log(arrivals.toArray().length);
```

```cjs
const { SeededRandom } = require('node:util/random');

const random = new SeededRandom();
// 100 requests per second on average, but usually from 50 to 150.
const rate = random.gamma(4, 25);
const arrivals = random.arrivals(rate, { interval: 1, end: 60 });
console.log(arrivals.toArray().length);
```

A function that returns `rate.sample()` does not have this effect. It is called
for each possible event, so the random rates cancel each other out, and the
result is the same as with a constant rate.

### `random.fork(name)`

<!-- YAML
added: REPLACEME
-->

* `name` {string|integer}
* Returns: {SeededRandom}

Creates a {SeededRandom} object with a seed that is derived from the seed of
this one and `name`. It depends on nothing else, such as previous calls. An
integer is equivalent to the string that represents it.

```mjs
import { SeededRandom } from 'node:util/random';
import { Worker, isMainThread, workerData } from 'node:worker_threads';

if (isMainThread) {
  for (let id = 0; id < 4; id++) {
    new Worker(new URL(import.meta.url), { workerData: { seed: 42, id } });
  }
} else {
  const random = new SeededRandom(workerData.seed).fork(workerData.id);
  console.log(workerData.id, random.random());
}
```

```cjs
const { SeededRandom } = require('node:util/random');
const { Worker, isMainThread, workerData } = require('node:worker_threads');

if (isMainThread) {
  for (let id = 0; id < 4; id++) {
    new Worker(__filename, { workerData: { seed: 42, id } });
  }
} else {
  const random = new SeededRandom(workerData.seed).fork(workerData.id);
  console.log(workerData.id, random.random());
}
```

### `random.getState()`

<!-- YAML
added: REPLACEME
-->

* Returns: {Uint8Array}

Returns the state of this object for [`random.setState()`][]. It does not include
samplers, which have a [state of their own][`sampler.getState()`].

### `random.setState(state)`

<!-- YAML
added: REPLACEME
-->

* `state` {Uint8Array} A state from [`random.getState()`][].
* Returns: {SeededRandom} This object.

Continues from `state`, including its seed. Samplers that exist already are not
affected.

The content of `state` is not documented. It can only be used on platforms with
the same byte order, and with versions of Node.js that generate the same values.
Other versions reject it.

### Continuous distributions

Each of these methods returns a {Sampler}. Parameters have to be finite.

#### `random.uniform([min[, max]])`

<!-- YAML
added: REPLACEME
-->

* `min` {number} **Default:** `0`
* `max` {number} **Default:** `1`
* Returns: {Sampler}

Numbers that are greater than or equal to `min` and less than `max`, all of which
are equally likely.

#### `random.normal([mean[, deviation]])`

<!-- YAML
added: REPLACEME
-->

* `mean` {number} **Default:** `0`
* `deviation` {number} The standard deviation. **Default:** `1`
* Returns: {Sampler}

The normal or Gaussian distribution, which is the result of many small and
independent influences. Suitable for measurement errors.

#### `random.logNormal([mu[, sigma]])`

<!-- YAML
added: REPLACEME
-->

* `mu` {number} The mean of the logarithm. **Default:** `0`
* `sigma` {number} The standard deviation of the logarithm. **Default:** `1`
* Returns: {Sampler}

Positive numbers with a logarithm that is normally distributed. The median is
`Math.exp(mu)`. Often a good match for latencies and for the sizes of files.

#### `random.exponential([rate])`

<!-- YAML
added: REPLACEME
-->

* `rate` {number} The average number of events per unit of time. **Default:** `1`
* Returns: {Sampler}

The time between events that are independent of each other, such as requests from
many users. The mean is `1 / rate`.

#### `random.gamma(shape[, scale])`

<!-- YAML
added: REPLACEME
-->

* `shape` {number}
* `scale` {number} **Default:** `1`
* Returns: {Sampler}

For an integer `shape`, the time until that number of independent events has
occurred. The mean is `shape * scale`.

#### `random.beta(alpha, beta)`

<!-- YAML
added: REPLACEME
-->

* `alpha` {number}
* `beta` {number}
* Returns: {Sampler}

Numbers from 0 to 1, for example probabilities that are not known exactly. The
mean is `alpha / (alpha + beta)`.

#### `random.pareto(scale, shape)`

<!-- YAML
added: REPLACEME
-->

* `scale` {number} The smallest possible value.
* `shape` {number} Smaller values result in a longer tail.
* Returns: {Sampler}

A distribution with a very long tail. The mean is infinite if `shape` is less than
or equal to 1.

#### `random.weibull(scale, shape)`

<!-- YAML
added: REPLACEME
-->

* `scale` {number}
* `shape` {number}
* Returns: {Sampler}

The time until something fails. The rate of failures decreases over time if
`shape` is less than 1, and increases if it is greater than 1.

#### `random.triangular(min, max[, mode])`

<!-- YAML
added: REPLACEME
-->

* `min` {number}
* `max` {number}
* `mode` {number} The most likely value. **Default:** the middle between `min` and
  `max`.
* Returns: {Sampler}

An approximation for when only the limits and the most likely value are known.

#### `random.irwinHall(count)`

<!-- YAML
added: REPLACEME
-->

* `count` {number} From `0` to `65536`.
* Returns: {Sampler}

The sum of `count` uniformly distributed numbers from 0 to 1. If `count` is not an
integer, the fractional part is the weight of an additional number.

#### `random.bates(count)`

<!-- YAML
added: REPLACEME
-->

* `count` {number} From `0` to `65536`.
* Returns: {Sampler}

The mean of `count` uniformly distributed numbers from 0 to 1. This is a uniform
distribution if `count` is 0.

#### `random.chiSquared(freedom)`

<!-- YAML
added: REPLACEME
-->

* `freedom` {number} The degrees of freedom.
* Returns: {Sampler}

The sum of the squares of `freedom` numbers that have a standard normal
distribution.

#### `random.studentT(freedom)`

<!-- YAML
added: REPLACEME
-->

* `freedom` {number} The degrees of freedom.
* Returns: {Sampler}

Student's _t_-distribution. Similar to a normal distribution, but with longer
tails.

#### `random.fisherF(freedom1, freedom2)`

<!-- YAML
added: REPLACEME
-->

* `freedom1` {number} The degrees of freedom of the numerator.
* `freedom2` {number} The degrees of freedom of the denominator.
* Returns: {Sampler}

The _F_-distribution, which is the ratio of two chi-squared distributions that
are divided by their degrees of freedom.

#### `random.cauchy([location[, scale]])`

<!-- YAML
added: REPLACEME
-->

* `location` {number} The median. **Default:** `0`
* `scale` {number} **Default:** `1`
* Returns: {Sampler}

Has tails that are so long that there is no mean and no variance.

#### `random.logistic([location[, scale]])`

<!-- YAML
added: REPLACEME
-->

* `location` {number} The mean. **Default:** `0`
* `scale` {number} **Default:** `1`
* Returns: {Sampler}

#### `random.laplace([location[, scale]])`

<!-- YAML
added: REPLACEME
-->

* `location` {number} The mean. **Default:** `0`
* `scale` {number} **Default:** `1`
* Returns: {Sampler}

The difference between two exponentially distributed numbers.

#### `random.gumbel([location[, scale]])`

<!-- YAML
added: REPLACEME
-->

* `location` {number} The most likely value. **Default:** `0`
* `scale` {number} **Default:** `1`
* Returns: {Sampler}

The maximum of many independent values, such as the highest load of each day.

#### `random.rayleigh([sigma])`

<!-- YAML
added: REPLACEME
-->

* `sigma` {number} **Default:** `1`
* Returns: {Sampler}

The length of a two-dimensional vector with components that are normally
distributed with a mean of 0 and a standard deviation of `sigma`.

#### `random.vonMises([mean[, concentration]])`

<!-- YAML
added: REPLACEME
-->

* `mean` {number} The mean direction in radians. **Default:** `0`
* `concentration` {number} All directions are equally likely if this is 0.
  **Default:** `1`
* Returns: {Sampler}

The equivalent of a normal distribution for angles. The values are from `-Math.PI`
to `Math.PI`.

### Discrete distributions

Each of these methods returns a {Sampler}. The values are integers.

#### `random.int(min, max)`

<!-- YAML
added: REPLACEME
-->

* `min` {integer} The smallest possible value.
* `max` {integer} The largest possible value.
* Returns: {Sampler}

Integers from `min` to `max`, including both, all of which are equally likely.
Neither these nor `max - min` may exceed [`Number.MAX_SAFE_INTEGER`][].

```js
const die = random.int(1, 6);
```

#### `random.bernoulli([p])`

<!-- YAML
added: REPLACEME
-->

* `p` {number} A probability. **Default:** `0.5`
* Returns: {Sampler}

`1` with a probability of `p`, otherwise `0`.

#### `random.binomial(trials[, p])`

<!-- YAML
added: REPLACEME
-->

* `trials` {integer} From `0` to `2 ** 50`.
* `p` {number} The probability of success. **Default:** `0.5`
* Returns: {Sampler}

The number of successes in `trials` independent trials.

#### `random.geometric(p)`

<!-- YAML
added: REPLACEME
-->

* `p` {number} The probability of success. Must be greater than 0.
* Returns: {Sampler}

The number of failures before the first success.

#### `random.negativeBinomial(successes, p)`

<!-- YAML
added: REPLACEME
-->

* `successes` {number} Does not have to be an integer.
* `p` {number} The probability of success. Must be greater than 0.
* Returns: {Sampler}

The number of failures before the given number of successes.

#### `random.hypergeometric(population, successes, draws)`

<!-- YAML
added: REPLACEME
-->

* `population` {integer} From `0` to `2 ** 31`.
* `successes` {integer} How many of the population count as a success.
* `draws` {integer}
* Returns: {Sampler}

The number of successes when drawing from a population without replacement.

Creating the sampler builds a table of all values that are not extremely unlikely.
This can take a few milliseconds if the parameters are large.

#### `random.poisson(mean)`

<!-- YAML
added: REPLACEME
-->

* `mean` {number} From `0` to `2 ** 50`.
* Returns: {Sampler}

The number of independent events in an interval, such as requests per second.

#### `random.zipf(count[, exponent])`

<!-- YAML
added: REPLACEME
-->

* `count` {integer} From `1` to `2 ** 50`.
* `exponent` {number} From `0` to `100`. Larger values favor low ranks more.
  **Default:** `1`
* Returns: {Sampler}

Ranks from 1 to `count`. The probability of a rank is proportional to
`1 / rank ** exponent`. Suitable for the popularity of keys, pages, or words.

The values start at 1. Subtract 1 to use them as an index:

```js
const rank = random.zipf(keys.length);
const key = keys[rank.sample() - 1];
```

#### `random.weighted(weights)`

<!-- YAML
added: REPLACEME
-->

* `weights` {number\[]|TypedArray} Numbers that are not negative.
* Returns: {Sampler}

Indexes of `weights`, with probabilities that are proportional to the weights.
These do not have to add up to 1.

### Distributions of existing data

#### `random.empirical(data[, options])`

<!-- YAML
added: REPLACEME
-->

* `data` {number\[]|TypedArray|Histogram}
* `options` {Object}
  * `interpolate` {boolean} Generate values between those in `data` as well.
    **Default:** `false`
  * `weights` {number\[]|TypedArray} The weight of each value. Cannot be combined
    with `interpolate`. **Default:** all values are equally likely.
* Returns: {Sampler}

Values with the distribution of `data`, which is copied. Useful to imitate
something that was measured and does not match any other distribution.

With `interpolate`, the values are distributed evenly between neighboring values
of the sorted data. The difference between neighbors must not exceed
`Number.MAX_VALUE`.

If `data` is a {Histogram}, there must not be any options, and the values have the
precision of the histogram.

```mjs
import { createHistogram } from 'node:perf_hooks';
import { SeededRandom } from 'node:util/random';

const histogram = createHistogram();
for (const latency of [12, 15, 11, 240, 13]) histogram.record(latency);

const latency = new SeededRandom().empirical(histogram);
console.log(latency.sample());
```

```cjs
const { createHistogram } = require('node:perf_hooks');
const { SeededRandom } = require('node:util/random');

const histogram = createHistogram();
for (const latency of [12, 15, 11, 240, 13]) histogram.record(latency);

const latency = new SeededRandom().empirical(histogram);
console.log(latency.sample());
```

### Combined distributions

#### `random.mixture(samplers[, weights])`

<!-- YAML
added: REPLACEME
-->

* `samplers` {Sampler\[]}
* `weights` {number\[]|TypedArray} The weight of each sampler. **Default:** all
  samplers are equally likely.
* Returns: {Sampler}

Takes each value from one of the samplers, which is chosen at random. Suitable
for values that have several causes, such as the latency of a cache:

```mjs
import { SeededRandom } from 'node:util/random';

const random = new SeededRandom();
const hit = random.logNormal(0, 0.3);
const miss = random.logNormal(4, 0.5);
const latency = random.mixture([hit, miss], [90, 10]);
console.log(latency.sample());
```

```cjs
const { SeededRandom } = require('node:util/random');

const random = new SeededRandom();
const hit = random.logNormal(0, 0.3);
const miss = random.logNormal(4, 0.5);
const latency = random.mixture([hit, miss], [90, 10]);
console.log(latency.sample());
```

The new sampler takes values from the others before they are needed, so those
should not be used for anything else.

### Distributions of vectors

Each of these methods returns a {VectorSampler}, which generates several numbers
that depend on each other.

#### `random.multinomial(trials, weights)`

<!-- YAML
added: REPLACEME
-->

* `trials` {integer} From `0` to `2 ** 50`.
* `weights` {number\[]|TypedArray} The weight of each category.
* Returns: {VectorSampler}

How often each category occurs in `trials` independent trials. The numbers add up
to `trials`.

#### `random.dirichlet(concentrations)`

<!-- YAML
added: REPLACEME
-->

* `concentrations` {number\[]|TypedArray} Positive numbers.
* Returns: {VectorSampler}

Proportions that add up to 1, apart from rounding errors. The larger the
concentrations, the closer the values are to their mean.

#### `random.multivariateNormal(mean, covariance)`

<!-- YAML
added: REPLACEME
-->

* `mean` {number\[]|TypedArray} The mean of each component.
* `covariance` {Array} The rows of the covariance matrix, each of which is an
  {Array} or a {TypedArray} of numbers. It has to be symmetric and positive
  semidefinite.
* Returns: {VectorSampler}

Normally distributed numbers that are correlated.

```mjs
import { SeededRandom } from 'node:util/random';

// Heights in cm and weights in kg.
const person = new SeededRandom().multivariateNormal(
  [170, 70],
  [[100, 60], [60, 144]],
);
const [height, weight] = person.sample();
```

```cjs
const { SeededRandom } = require('node:util/random');

// Heights in cm and weights in kg.
const person = new SeededRandom().multivariateNormal(
  [170, 70],
  [[100, 60], [60, 144]],
);
const [height, weight] = person.sample();
```

## Class: `Sampler`

<!-- YAML
added: REPLACEME
-->

Generates values with a specific distribution. Samplers are created by the
methods of {SeededRandom}, not with `new`.

### `sampler.sample()`

<!-- YAML
added: REPLACEME
-->

* Returns: {number}

Returns the next value.

### `sampler.fill(array)`

<!-- YAML
added: REPLACEME
-->

* `array` {TypedArray} Any type except {BigInt64Array} and {BigUint64Array}.
* Returns: {TypedArray} The same `array`.

Fills `array` with the next values, as if by calling [`sampler.sample()`][]
repeatedly. This is much faster, in particular for a {Float64Array}.

Other types of arrays convert the values as they do in an assignment. For example,
an {Int32Array} discards the fraction, and a {Uint8Array} stores 257 as 1.

### `sampler.truncate(min, max)`

<!-- YAML
added: REPLACEME
-->

* `min` {number} The smallest allowed value. Can be `-Infinity`.
* `max` {number} The largest allowed value. Can be `Infinity`.
* Returns: {Sampler}

Creates a sampler that takes values from this one and skips those that are less
than `min` or greater than `max`.

```js
const percentage = random.normal(50, 20).truncate(0, 100);
```

The new sampler takes values from this one before they are needed, so this one
should not be used for anything else. An error is thrown if 10 million values in a
row are out of range.

### `sampler.getState()`

<!-- YAML
added: REPLACEME
-->

* Returns: {Uint8Array}

Returns the state of the sampler for [`sampler.setState()`][].

### `sampler.setState(state)`

<!-- YAML
added: REPLACEME
-->

* `state` {Uint8Array} A state from [`sampler.getState()`][].
* Returns: {Sampler} This sampler.

Continues from `state`, which has to come from a sampler that was created by the
same method with the same arguments. An error is thrown if there is a difference,
but this is not always detected for arguments that are arrays or histograms. The
limitations of [`random.setState()`][] apply as well.

```mjs
import { SeededRandom } from 'node:util/random';

const original = new SeededRandom(1).normal(5, 2);
original.sample();
const state = original.getState();

const copy = new SeededRandom().normal(5, 2).setState(state);
console.log(copy.sample() === original.sample()); // true
```

```cjs
const { SeededRandom } = require('node:util/random');

const original = new SeededRandom(1).normal(5, 2);
original.sample();
const state = original.getState();

const copy = new SeededRandom().normal(5, 2).setState(state);
console.log(copy.sample() === original.sample()); // true
```

### `sampler[Symbol.iterator]()`

<!-- YAML
added: REPLACEME
-->

* Returns: {Iterator}

Returns an iterator over the values that [`sampler.sample()`][] returns. It never
ends.

```js
for (const value of random.int(1, 6)) {
  console.log(value);
  if (value === 6) break;
}
```

## Class: `VectorSampler`

<!-- YAML
added: REPLACEME
-->

Generates vectors, which are groups of numbers that depend on each other.
Created by the methods of {SeededRandom}, not with `new`.

### `vectorSampler.size`

<!-- YAML
added: REPLACEME
-->

* Type: {integer}

The number of components of each vector.

### `vectorSampler.sample()`

<!-- YAML
added: REPLACEME
-->

* Returns: {Float64Array}

Returns the next vector.

### `vectorSampler.fill(array)`

<!-- YAML
added: REPLACEME
-->

* `array` {TypedArray} Any type except {BigInt64Array} and {BigUint64Array}. The
  length has to be a multiple of [`vectorSampler.size`][].
* Returns: {TypedArray} The same `array`.

Fills `array` with the next vectors, one after the other. Values are converted as
described for [`sampler.fill()`][].

### `vectorSampler.getState()`

<!-- YAML
added: REPLACEME
-->

* Returns: {Uint8Array}

See [`sampler.getState()`][].

### `vectorSampler.setState(state)`

<!-- YAML
added: REPLACEME
-->

* `state` {Uint8Array}
* Returns: {VectorSampler} This sampler.

See [`sampler.setState()`][].

### `vectorSampler[Symbol.iterator]()`

<!-- YAML
added: REPLACEME
-->

* Returns: {Iterator}

Returns an iterator over the vectors that [`vectorSampler.sample()`][] returns. It
never ends.

## Class: `Permutation`

<!-- YAML
added: REPLACEME
-->

The integers from 0 to [`permutation.size`][]` - 1` in random order. Created by
[`random.permutation()`][], not with `new`.

### `permutation.size`

<!-- YAML
added: REPLACEME
-->

* Type: {integer}

The number of integers.

### `permutation.get(index)`

<!-- YAML
added: REPLACEME
-->

* `index` {integer} From `0` to `permutation.size - 1`.
* Returns: {integer}

Returns the integer at a position. Different positions always have different
integers.

### `permutation[Symbol.iterator]()`

<!-- YAML
added: REPLACEME
-->

* Returns: {Iterator}

Returns an iterator over all of the integers.

[Reproducibility]: #reproducibility
[`--experimental-random`]: cli.md#--experimental-random
[`--test-name-pattern`]: cli.md#--test-name-pattern
[`Math.random()`]: https://developer.mozilla.org/en-US/docs/Web/JavaScript/Reference/Global_Objects/Math/random
[`Number.MAX_SAFE_INTEGER`]: https://developer.mozilla.org/en-US/docs/Web/JavaScript/Reference/Global_Objects/Number/MAX_SAFE_INTEGER
[`crypto.randomBytes()`]: crypto.md#cryptorandombytessize-callback
[`crypto.randomInt()`]: crypto.md#cryptorandomintmin-max-callback
[`crypto.randomUUID()`]: crypto.md#cryptorandomuuidoptions
[`node:bench`]: bench.md
[`node:test`]: test.md
[`permutation.size`]: #permutationsize
[`random.arrivals()`]: #randomarrivalsrate-options
[`random.bates()`]: #randombatescount
[`random.bernoulli()`]: #randombernoullip
[`random.beta()`]: #randombetaalpha-beta
[`random.binomial()`]: #randombinomialtrials-p
[`random.cauchy()`]: #randomcauchylocation-scale
[`random.chiSquared()`]: #randomchisquaredfreedom
[`random.dirichlet()`]: #randomdirichletconcentrations
[`random.empirical()`]: #randomempiricaldata-options
[`random.exponential()`]: #randomexponentialrate
[`random.fisherF()`]: #randomfisherffreedom1-freedom2
[`random.fork()`]: #randomforkname
[`random.gamma()`]: #randomgammashape-scale
[`random.geometric()`]: #randomgeometricp
[`random.getState()`]: #randomgetstate
[`random.gumbel()`]: #randomgumbellocation-scale
[`random.hypergeometric()`]: #randomhypergeometricpopulation-successes-draws
[`random.int()`]: #randomintmin-max
[`random.irwinHall()`]: #randomirwinhallcount
[`random.laplace()`]: #randomlaplacelocation-scale
[`random.logNormal()`]: #randomlognormalmu-sigma
[`random.logistic()`]: #randomlogisticlocation-scale
[`random.mixture()`]: #randommixturesamplers-weights
[`random.multinomial()`]: #randommultinomialtrials-weights
[`random.multivariateNormal()`]: #randommultivariatenormalmean-covariance
[`random.negativeBinomial()`]: #randomnegativebinomialsuccesses-p
[`random.normal()`]: #randomnormalmean-deviation
[`random.pareto()`]: #randomparetoscale-shape
[`random.permutation()`]: #randompermutationcount
[`random.pick()`]: #randompicklist
[`random.poisson()`]: #randompoissonmean
[`random.random()`]: #randomrandom
[`random.rayleigh()`]: #randomrayleighsigma
[`random.seed`]: #randomseed
[`random.setState()`]: #randomsetstatestate
[`random.shuffle()`]: #randomshufflelist
[`random.studentT()`]: #randomstudenttfreedom
[`random.triangular()`]: #randomtriangularmin-max-mode
[`random.uniform()`]: #randomuniformmin-max
[`random.vonMises()`]: #randomvonmisesmean-concentration
[`random.weibull()`]: #randomweibullscale-shape
[`random.weighted()`]: #randomweightedweights
[`random.zipf()`]: #randomzipfcount-exponent
[`sampler.fill()`]: #samplerfillarray
[`sampler.getState()`]: #samplergetstate
[`sampler.sample()`]: #samplersample
[`sampler.setState()`]: #samplersetstatestate
[`sampler.truncate()`]: #samplertruncatemin-max
[`vectorSampler.sample()`]: #vectorsamplersample
[`vectorSampler.size`]: #vectorsamplersize
