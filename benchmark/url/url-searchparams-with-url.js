'use strict';
const common = require('../common.js');

const bench = common.createBenchmark(main, {
  type: ['url-with-search', 'url-no-search'],
  ops: [1, 5, 20],
  n: [2e4],
});

function main({ type, ops, n }) {
  const initial = type === 'url-with-search' ?
    'https://nodejs.org/?a=1' :
    'https://nodejs.org/';

  const keys = new Array(ops);
  const values = new Array(ops);
  for (let i = 0; i < ops; i++) {
    keys[i] = `k${i}`;
    values[i] = `val${i}`;
  }

  const urls = new Array(n);
  for (let i = 0; i < n; i++) {
    const url = new URL(initial);
    // Access searchParams ahead of time so the loop only measures mutations
    // and flushing back to the URL.
    if (!url.searchParams) {
      throw new Error('Unexpected missing searchParams');
    }
    urls[i] = url;
  }

  let total = 0;

  bench.start();
  for (let i = 0; i < n; i++) {
    const url = urls[i];
    const { searchParams } = url;
    for (let j = 0; j < ops; j++) {
      searchParams.append(keys[j], values[j]);
    }
    total += url.href.length;
  }
  bench.end(n);

  if (total === 0) {
    throw new Error('Unexpected empty result');
  }
}
