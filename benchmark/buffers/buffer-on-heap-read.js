'use strict';

const common = require('../common.js');
const crypto = require('node:crypto');

const bench = common.createBenchmark(main, {
  method: ['textDecoder', 'hash'],
  size: [16, 64, 128],
  n: [2e5],
});

function main({ method, size, n }) {
  const decoder = new TextDecoder();
  let acc = 0;

  switch (method) {
    case 'textDecoder':
      bench.start();
      for (let i = 0; i < n; i++) {
        acc += decoder.decode(new Uint8Array(size)).length;
      }
      bench.end(n);
      break;
    case 'hash':
      bench.start();
      for (let i = 0; i < n; i++) {
        acc += crypto.hash('sha256', new Uint8Array(size), 'buffer').length;
      }
      bench.end(n);
      break;
  }

  if (acc === -1) console.log(acc);
}
