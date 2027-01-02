'use strict';
const common = require('../common.js');
const { EventEmitter, once } = require('events');

const bench = common.createBenchmark(main, {
  method: ['emitter.once', 'events.once'],
  listeners: [2, 10, 100, 1000, 5000],
  n: [2e5],
}, {
  test: { listeners: 10, n: 10 },
});

async function main({ method, listeners, n }) {
  const ee = new EventEmitter();
  ee.setMaxListeners(0);
  const listener = () => {};
  const rounds = Math.ceil(n / listeners);

  bench.start();
  for (let i = 0; i < rounds; i++) {
    let last;
    for (let k = 0; k < listeners; k++) {
      if (method === 'events.once')
        last = once(ee, 'dummy');
      else
        ee.once('dummy', listener);
    }
    ee.emit('dummy');
    await last;
  }
  bench.end(rounds * listeners);
}
