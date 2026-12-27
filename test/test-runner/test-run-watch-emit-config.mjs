// Test run({ watch: true }) emits test:config once, regardless of restarts
import '../common/index.mjs';
import { run } from 'node:test';
import assert from 'node:assert';
import { writeFileSync } from 'node:fs';
import tmpdir from '../common/tmpdir.js';
import { refreshForTestRunnerWatch, skipIfNoWatch, fixtureContent } from '../common/watch.js';

skipIfNoWatch();

for (const isolation of ['process', 'none']) {
  refreshForTestRunnerWatch();

  const controller = new AbortController();
  const stream = run({
    cwd: tmpdir.path,
    watch: true,
    signal: controller.signal,
    isolation,
  });
  const types = [];
  const configs = [];
  let written = false;

  for await (const { type, data } of stream) {
    types.push(type);
    if (type === 'test:config') {
      configs.push(data);
    } else if (type === 'test:watch:drained') {
      if (!written) {
        written = true;
        types.length = 1;
        writeFileSync(tmpdir.resolve('test.js'), fixtureContent['test.js']);
      } else if (types.includes('test:watch:restarted')) {
        controller.abort();
      }
    }
  }

  assert.strictEqual(types[0], 'test:config');
  assert.strictEqual(configs.length, 1);
  assert.strictEqual(configs[0].mode, 'run');
  assert.strictEqual(configs[0].isolation, isolation);
  assert.strictEqual(configs[0].watch, true);
}
