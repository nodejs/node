// Flags: --experimental-logger --no-warnings
import '../common/index.mjs';
import assert from 'node:assert';
import { createRequire } from 'node:module';
import create, * as namespace from 'node:logger';

const require = createRequire(import.meta.url);

// The default export is the CommonJS module, and every property of it is also
// a named export.
assert.strictEqual(create, require('node:logger'));
for (const name of [
  'AggregateProvider',
  'ConsoleProvider',
  'EventProvider',
  'Logger',
  'create',
  'getDefaultProvider',
  'levels',
  'setDefaultProvider',
]) {
  assert.strictEqual(namespace[name], create[name], name);
}

const provider = new namespace.EventProvider();
const events = [];
provider.on('log', (event) => events.push(event));
namespace.create(provider, { name: 'esm' }).info('hello');
assert.strictEqual(events.length, 1);
assert.strictEqual(events[0].name, 'esm');
