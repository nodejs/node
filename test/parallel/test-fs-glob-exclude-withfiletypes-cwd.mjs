import * as common from '../common/index.mjs';
import tmpdir from '../common/tmpdir.js';
import assert from 'node:assert';
import { glob, globSync, mkdirSync, writeFileSync } from 'node:fs';
import { glob as globPromise } from 'node:fs/promises';
import { join, relative } from 'node:path';
import { promisify } from 'node:util';
import { isMainThread } from 'node:worker_threads';

if (!isMainThread) {
  common.skip('process.chdir is not available in Workers');
}

// With `withFileTypes`, an `exclude` function must receive the Dirent of the
// entry in `options.cwd`. The process working directory tells a wrong lookup
// apart: it has no `open`, and its `sealed` is a file, not a directory.
tmpdir.refresh();
const cwd = tmpdir.resolve('root');
const processCwd = tmpdir.resolve('elsewhere');
mkdirSync(join(cwd, 'open'), { recursive: true });
mkdirSync(join(cwd, 'sealed'));
mkdirSync(processCwd);
writeFileSync(join(cwd, 'open', 'keep.txt'), '');
writeFileSync(join(cwd, 'sealed', 'keep.txt'), '');
writeFileSync(join(processCwd, 'sealed'), '');
process.chdir(processCwd);

async function check(run) {
  const seen = [];
  const matches = await run('*/*.txt', {
    cwd,
    withFileTypes: true,
    exclude(dirent) {
      seen.push(dirent);
      return dirent.isDirectory() && dirent.name === 'sealed';
    },
  });
  assert.deepStrictEqual(
    matches.map((dirent) => relative(cwd, join(dirent.parentPath, dirent.name))),
    [join('open', 'keep.txt')],
  );
  assert.deepStrictEqual(seen.map((dirent) => dirent.name).sort(), ['open', 'sealed']);
  for (const dirent of seen) {
    assert.strictEqual(dirent.parentPath, cwd);
    assert.strictEqual(dirent.isDirectory(), true);
  }
}

await check(globSync);
await check(promisify(glob));
await check((pattern, options) => Array.fromAsync(globPromise(pattern, options)));
