'use strict';

const common = require('../common.js');

const bench = common.createBenchmark(main, {
  method: ['pick', 'choose', 'choose-weighted', 'shuffle'],
  size: [10, 1000],
  n: [1e5],
}, {
  flags: ['--experimental-random'],
});

function main({ method, size, n }) {
  const { SeededRandom } = require('node:util/random');
  const random = new SeededRandom(42);
  const list = Array.from({ length: size }, (_, i) => i);
  const weights = list.map((i) => i + 1);
  const count = Math.min(size, 5);

  let result;
  switch (method) {
    case 'pick':
      bench.start();
      for (let i = 0; i < n; i++) result = random.pick(list);
      bench.end(n);
      break;
    case 'choose':
      bench.start();
      for (let i = 0; i < n; i++) result = random.choose(list, count);
      bench.end(n);
      break;
    case 'choose-weighted':
      bench.start();
      for (let i = 0; i < n; i++) {
        result = random.choose(list, count, { weights });
      }
      bench.end(n);
      break;
    case 'shuffle':
      bench.start();
      for (let i = 0; i < n; i++) result = random.shuffle(list);
      bench.end(n);
      break;
    default:
      throw new Error(`Unknown method: ${method}`);
  }
  if (result === undefined) throw new Error('unreachable');
}
