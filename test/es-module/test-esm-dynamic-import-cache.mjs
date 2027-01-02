import '../common/index.mjs';
import tmpdir from '../common/tmpdir.js';

import assert from 'node:assert';
import dc from 'node:diagnostics_channel';
import fs from 'node:fs';
import { createRequire, registerHooks } from 'node:module';
import util from 'node:util';

tmpdir.refresh();

fs.writeFileSync(tmpdir.resolve('a.mjs'), 'export const id = "a";\n');
fs.writeFileSync(tmpdir.resolve('b.mjs'), 'export const id = "b";\n');
fs.writeFileSync(tmpdir.resolve('caller.cjs'), 'module.exports = () => import("./a.mjs");\n');
fs.writeFileSync(tmpdir.resolve('tla-fail.mjs'),
                 'await new Promise((r) => setTimeout(r, 20)); throw new Error("tla-boom");\n');
fs.writeFileSync(tmpdir.resolve('tla-entry.mjs'), 'import "./tla-fail.mjs";\n');

const urlA = tmpdir.fileURL('a.mjs').href;
const urlB = tmpdir.fileURL('b.mjs').href;
const urlTlaFail = tmpdir.fileURL('tla-fail.mjs').href;
const urlTlaEntry = tmpdir.fileURL('tla-entry.mjs').href;

// 1. Cached dynamic import() returns a pending Promise resolving to the same namespace.
{
  const first = await import(urlA);
  const promise = import(urlA);
  assert.strictEqual(util.inspect(promise), 'Promise { <pending> }');
  assert.strictEqual(await promise, first);
  assert.strictEqual(await Promise.race([import(urlA), Promise.resolve('sync')]), 'sync');
}

// 2. Resolve hooks registered after caching still intercept import().
{
  const hook = registerHooks({
    resolve(specifier, context, nextResolve) {
      return specifier === urlA ? { url: urlB, shortCircuit: true } : nextResolve(specifier, context);
    },
  });
  try {
    assert.strictEqual((await import(urlA)).id, 'b');
  } finally {
    hook.deregister();
  }
  assert.strictEqual((await import(urlA)).id, 'a');
}

// 3. diagnostics_channel('module.import') subscribed after caching still fires for ESM & CJS.
{
  const loadA = createRequire(import.meta.url)(tmpdir.resolve('caller.cjs'));
  const cachedA = await loadA();
  const channel = dc.tracingChannel('module.import');
  const events = [];
  const sub = {
    start(ctx) { events.push(['start', ctx.parentURL, ctx.url]); },
    asyncEnd(ctx) { events.push(['asyncEnd', ctx.parentURL, ctx.url, ctx.result]); },
  };
  channel.subscribe(sub);
  try {
    assert.strictEqual(await import(urlA), cachedA);
    assert.strictEqual(await loadA(), cachedA);
  } finally {
    channel.unsubscribe(sub);
  }
  const cjsParent = tmpdir.fileURL('caller.cjs').href;
  assert.deepStrictEqual(events, [
    ['start', import.meta.url, urlA],
    ['asyncEnd', import.meta.url, urlA, cachedA],
    ['start', cjsParent, './a.mjs'],
    ['asyncEnd', cjsParent, './a.mjs', cachedA],
  ]);
}

// 4. In-flight TLA dependencies are not cached before settling.
{
  const entry = import(urlTlaEntry);
  const dep = import(urlTlaFail);
  await Promise.all([
    assert.rejects(entry, { message: 'tla-boom' }),
    assert.rejects(dep, { message: 'tla-boom' }),
  ]);
  await assert.rejects(import(urlTlaFail), { message: 'tla-boom' });
}
