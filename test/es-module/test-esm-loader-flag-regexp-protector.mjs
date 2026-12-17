import { spawnPromisified } from '../common/index.mjs';
import * as fixtures from '../common/fixtures.mjs';
import assert from 'node:assert';
import { execPath } from 'node:process';
import { describe, it } from 'node:test';

// Emitting the `--experimental-loader` warning must not invalidate V8's RegExp species protector:
// that makes String.prototype.split with a RegExp separator much slower in the whole process.
// https://github.com/nodejs/node/issues/68339
describe('ESM: --experimental-loader keeps the RegExp protector', { concurrency: !process.env.TEST_PARALLEL }, () => {
  it('does not invalidate RegExpSpeciesLookupChain', async () => {
    const { code, signal, stdout, stderr } = await spawnPromisified(execPath, [
      '--trace-protector-invalidation',
      '--experimental-loader',
      fixtures.fileURL('es-module-loaders', 'hooks-custom.mjs'),
      '--input-type=module',
      '--eval',
      `import ${JSON.stringify(fixtures.fileURL('es-module-loaders', 'module-named-exports.mjs'))}`,
    ]);

    assert.match(stderr, /`--experimental-loader` may be removed in the future/);
    // V8 prints the protector trace to stdout
    assert.doesNotMatch(stdout, /RegExpSpeciesLookupChain/);
    assert.strictEqual(code, 0);
    assert.strictEqual(signal, null);
  });
});
