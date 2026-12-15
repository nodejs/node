// Flags: --expose-internals
import * as common from '../common/index.mjs';
import tmpdir from '../common/tmpdir.js';
import assert from 'node:assert/strict';
import { mkdirSync, renameSync, writeFileSync } from 'node:fs';
import { setTimeout } from 'node:timers/promises';
import { test } from 'node:test';
import watcher from 'internal/watch_mode/files_watcher';

if (!common.isMacOS && !common.isWindows && !common.isLinux)
  common.skip('Requires directory watching');

test('an env file does not extend --watch-path to its siblings', { timeout: 30000 }, async (t) => {
  tmpdir.refresh();
  const watched = tmpdir.resolve('watched');
  const env = tmpdir.resolve('.env');
  const replacement = tmpdir.resolve('.env.tmp');
  const optional = tmpdir.resolve('.env.local');
  const inside = tmpdir.resolve('watched', '.env');
  mkdirSync(watched);
  writeFileSync(inside, '');
  writeFileSync(env, '');
  const files = new watcher.FilesWatcher({ mode: 'all', debounce: 50 });
  t.after(() => files.clear());
  files.watchPath(watched);
  files.filterFile(env);
  files.filterFile(optional, undefined, { allowMissing: true });
  files.filterFile(inside);

  // FSEvents starts asynchronously and can coalesce several writes.
  const changes = new Set();
  files.on('changed', ({ trigger }) => changes.add(trigger));
  async function waitForChange(path, write) {
    changes.clear();
    for (let i = 0; i < 10 && !changes.has(path); i++) {
      write();
      await setTimeout(300);
    }
    assert.ok(changes.has(path), `Missing change for ${path}`);
  }

  await waitForChange(env, () => writeFileSync(env, 'A=1'));
  const unrelated = tmpdir.resolve('unrelated');
  writeFileSync(unrelated, '');
  await setTimeout(2000);
  assert.ok(!changes.has(unrelated));

  await waitForChange(optional, () => writeFileSync(optional, 'B=1'));
  await waitForChange(inside, () => writeFileSync(inside, 'C=1'));
  const nested = tmpdir.resolve('watched', 'app.js');
  await waitForChange(nested, () => writeFileSync(nested, ''));
  for (const value of ['A=2', 'A=3']) {
    await waitForChange(env, () => {
      writeFileSync(replacement, value);
      renameSync(replacement, env);
    });
  }
});
