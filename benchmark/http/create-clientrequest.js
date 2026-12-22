'use strict';

const common = require('../common.js');
const { ClientRequest } = require('http');
const assert = require('assert');

const types = Object.keys(common.urls)
  .filter((i) => common.urls[i]
  .startsWith('http://'));
const bench = common.createBenchmark(main, {
  // Use 'url' to avoid name clash with other http benchmark
  url: types.concat(['wpt']),
  arg: ['URL', 'string', 'options'],
  signal: [0, 1],
  e: [1],
});

function noop() {}

function main({ url: type, arg, signal, e }) {
  e = Number(e);
  const useSignal = Boolean(signal);
  const data = common.bakeUrlData(type, e, false, false)
    .filter((i) => i.startsWith('http://'));
  const len = data.length;
  let result;
  switch (arg) {
    case 'options': {
      const options = data.map((i) => ({
        path: new URL(i).path,
        createConnection: noop,
        ...(useSignal ? { signal: new AbortController().signal } : undefined),
      }));
      bench.start();
      if (useSignal) {
        for (let i = 0; i < len; i++) {
          const opt = options[i];
          options[i] = null;
          result = new ClientRequest(opt);
        }
      } else {
        for (let i = 0; i < len; i++) {
          result = new ClientRequest(options[i]);
        }
      }
      bench.end(len);
      break;
    }
    case 'URL': {
      const options = data.map((i) => new URL(i));
      const signals = useSignal ?
        data.map(() => new AbortController().signal) :
        null;
      bench.start();
      if (useSignal) {
        for (let i = 0; i < len; i++) {
          result = new ClientRequest(
            options[i],
            { createConnection: noop, signal: signals.pop() },
          );
        }
      } else {
        for (let i = 0; i < len; i++) {
          result = new ClientRequest(options[i], { createConnection: noop });
        }
      }
      bench.end(len);
      break;
    }
    case 'string': {
      const signals = useSignal ?
        data.map(() => new AbortController().signal) :
        null;
      bench.start();
      if (useSignal) {
        for (let i = 0; i < len; i++) {
          result = new ClientRequest(
            data[i],
            { createConnection: noop, signal: signals.pop() },
          );
        }
      } else {
        for (let i = 0; i < len; i++) {
          result = new ClientRequest(data[i], { createConnection: noop });
        }
      }
      bench.end(len);
      break;
    }
    default: {
      throw new Error(`Unknown arg type ${arg}`);
    }
  }
  assert.ok(result);
}
