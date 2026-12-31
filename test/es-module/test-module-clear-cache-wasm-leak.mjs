// Flags: --no-warnings

import { mustCall, mustCallAtLeast, skip } from '../common/index.mjs';
import assert from 'node:assert';
import { clearCache, createRequire } from 'node:module';

const require = createRequire(import.meta.url);
const { checkIfCollectableByCounting } = require('../common/gc');

if (process.env.NODE_V8_COVERAGE) {
  skip('WebAssembly instances are not collected when collecting coverage');
}

const baseUrl = new URL('../fixtures/simple.wasm', import.meta.url);

const outer = 8;
const inner = 4;

const runIteration = mustCallAtLeast(async (i) => {
  for (let j = 0; j < inner; j++) {
    const url = new URL(baseUrl);
    url.search = `?v=${i}-${j}`;
    const mod = await import(url.href);
    assert.strictEqual(mod.add(1, 2), 3);
    clearCache(url, {
      parentURL: import.meta.url,
      resolver: 'import',
    });
  }
  return inner;
});

checkIfCollectableByCounting(runIteration, WebAssembly.Instance, outer).then(mustCall());
