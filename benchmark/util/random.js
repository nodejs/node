'use strict';

const common = require('../common.js');

const distributions = {
  'uniform': (random) => random.uniform(),
  'int': (random) => random.int(1, 6),
  'normal': (random) => random.normal(),
  'exponential': (random) => random.exponential(),
  'gumbel': (random) => random.gumbel(),
  'gamma': (random) => random.gamma(2.5),
  'poisson': (random) => random.poisson(100),
  // These have a table of ranks and a table of ranges, respectively.
  'zipf-small': (random) => random.zipf(1e4, 1.1),
  'zipf-large': (random) => random.zipf(1e9, 1.1),
  'weighted': (random) => random.weighted([1, 2, 3, 4]),
};

const bench = common.createBenchmark(main, {
  distribution: Object.keys(distributions),
  method: ['sample', 'fill', 'fill-float32', 'create'],
  n: [1e7],
}, {
  flags: ['--experimental-random'],
  // Creating samplers is much slower than using them.
  combinationFilter: ({ distribution, method }) =>
    method !== 'create' || distribution === 'normal',
});

function main({ distribution, method, n }) {
  const { SeededRandom } = require('node:util/random');
  const random = new SeededRandom(42);
  const create = distributions[distribution];

  if (method === 'create') {
    let sampler;
    bench.start();
    for (let i = 0; i < n; i++) sampler = create(random);
    bench.end(n);
    sampler.sample();
    return;
  }

  const sampler = create(random);
  // Some samplers build a table after a number of values.
  sampler.fill(new Float64Array(2e5));

  if (method === 'sample') {
    let sum = 0;
    bench.start();
    for (let i = 0; i < n; i++) sum += sampler.sample();
    bench.end(n);
    if (Number.isNaN(sum)) throw new Error('unreachable');
    return;
  }

  const size = Math.min(n, 4096);
  const array = method === 'fill' ?
    new Float64Array(size) : new Float32Array(size);
  const calls = Math.ceil(n / size);
  bench.start();
  for (let i = 0; i < calls; i++) sampler.fill(array);
  bench.end(calls * size);
}
