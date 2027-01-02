'use strict';

const common = require('../common.js');
const { EventEmitter, on } = require('events');
const bench = common.createBenchmark(main, {
  n: [32768],
  mode: [
    'create-return', 'create-wait-return', 'create-next-return',
    'burst', 'concurrent',
  ],
});

const batch = 256;

async function main({ n, mode }) {
  const ee = new EventEmitter();
  let sum = 0;

  if (mode === 'burst' || mode === 'concurrent') {
    const iterator = on(ee, 'event');
    const pending = new Array(batch);
    bench.start();
    for (let i = 0; i < n; i++) {
      if (mode === 'burst') {
        for (let j = 0; j < batch; j++) ee.emit('event', j);
        for (let j = 0; j < batch; j++) sum += (await iterator.next()).value[0];
      } else {
        for (let j = 0; j < batch; j++) pending[j] = iterator.next();
        for (let j = 0; j < batch; j++) ee.emit('event', j);
        const results = await Promise.all(pending);
        for (let j = 0; j < batch; j++) sum += results[j].value[0];
      }
    }
    bench.end(n * batch);
    await iterator.return();
  } else if (mode === 'create-return') {
    bench.start();
    for (let i = 0; i < n; i++) await on(ee, 'event').return();
    bench.end(n);
  } else {
    bench.start();
    for (let i = 0; i < n; i++) {
      const iterator = on(ee, 'event');
      const pending = mode === 'create-wait-return' ? iterator.next() : null;
      ee.emit('event', i);
      const { value } = await (pending ?? iterator.next());
      sum += value[0];
      await iterator.return();
    }
    bench.end(n);
  }

  const expected = mode === 'create-return' ? 0 :
    mode.startsWith('create-') ? n * (n - 1) / 2 :
      n * batch * (batch - 1) / 2;
  if (sum !== expected) throw new Error('Unexpected sum');
}
