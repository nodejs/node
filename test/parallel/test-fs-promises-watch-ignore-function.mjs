import '../common/index.mjs';
import { skipIfNoWatch } from '../common/watch.js';

skipIfNoWatch();

const assert = await import('node:assert');
const path = await import('node:path');
const tmpdir = await import('../common/tmpdir.js');
const { watch } = await import('node:fs/promises');
const { writeFileSync } = await import('node:fs');

tmpdir.refresh();

const testDir = tmpdir.resolve();
const readyFile = 'ready.txt';
const keepFile = 'visible.txt';
const ignoreFile = '.hidden';
const readyFilePath = path.join(testDir, readyFile);
const keepFilePath = path.join(testDir, keepFile);
const ignoreFilePath = path.join(testDir, ignoreFile);

// On macOS, the system only starts to deliver events some time after watch()
// was called, and there is no notification for that. So write to a file until
// the watcher reports it, and only then write the files that are tested.
// See https://github.com/nodejs/node/issues/52601.
const interval = setInterval(() => writeFileSync(readyFilePath, 'ready'), 50);
let ready = false;

const watcher = watch(testDir, {
  ignore: (filename) => filename.startsWith('.'),
});

for await (const { filename } of watcher) {
  assert.notStrictEqual(filename, ignoreFile);

  if (filename === readyFile && !ready) {
    ready = true;
    clearInterval(interval);
    writeFileSync(ignoreFilePath, 'ignored');
    writeFileSync(keepFilePath, 'content');
  }

  if (filename === keepFile) {
    break;
  }
}

assert.ok(ready);
