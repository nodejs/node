import '../common/index.mjs';
import assert from 'node:assert';

// Errors thrown or constructed while a dynamically imported module without
// top-level await is evaluated must keep the async frames of the importer.
// Those frames regressed in v26.14.0 when sync evaluation moved into the
// synchronous prologue of ModuleJobSync.run().
// https://github.com/nodejs/node/issues/68218
Error.stackTraceLimit = 50;

const throwsURL = new URL(
  '../fixtures/es-modules/dynamic-import-async-stack/throws.mjs',
  import.meta.url,
);
const capturesURL = new URL(
  '../fixtures/es-modules/dynamic-import-async-stack/captures.mjs',
  import.meta.url,
);
const reexportsURL = new URL(
  '../fixtures/es-modules/dynamic-import-async-stack/reexports-throws.mjs',
  import.meta.url,
);

function assertHasAsyncFrame(stack, functionName) {
  assert.match(stack, new RegExp(`at async ${functionName} \\(`));
}

async function loadThrows() {
  await import(throwsURL);
}

async function callerOfLoadThrows() {
  await loadThrows();
}

async function loadCaptured() {
  return await import(capturesURL);
}

async function callerOfLoadCaptured() {
  return await loadCaptured();
}

async function loadDependencyThrows() {
  await import(reexportsURL);
}

async function callerOfLoadDependencyThrows() {
  await loadDependencyThrows();
}

await assert.rejects(callerOfLoadThrows(), (err) => {
  assert.strictEqual(err.name, 'Error');
  assert.strictEqual(err.message, 'boom');
  assertHasAsyncFrame(err.stack, 'loadThrows');
  assertHasAsyncFrame(err.stack, 'callerOfLoadThrows');
  return true;
});

const namespace = await callerOfLoadCaptured();
assertHasAsyncFrame(namespace.stack, 'loadCaptured');
assertHasAsyncFrame(namespace.stack, 'callerOfLoadCaptured');

await assert.rejects(callerOfLoadDependencyThrows(), (err) => {
  assert.strictEqual(err.name, 'Error');
  assert.strictEqual(err.message, 'boom from dependency');
  assertHasAsyncFrame(err.stack, 'loadDependencyThrows');
  assertHasAsyncFrame(err.stack, 'callerOfLoadDependencyThrows');
  return true;
});
