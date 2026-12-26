'use strict';

const common = require('../common');

// Tests which events a request for a Web Lock has, and that they can be related
// to each other.

const assert = require('node:assert');
const { AsyncLocalStorage } = require('node:async_hooks');
const dc = require('node:diagnostics_channel');
const { once } = require('node:events');
const { test } = require('node:test');
const { Worker } = require('node:worker_threads');

const { locks } = navigator;
const kEvents = ['start', 'queue', 'grant', 'miss', 'end'];

// Records the events of the first new request for each name. The requests that
// already hold a lock with that name have another message, and are ignored.
function record(t, events = kEvents) {
  const requests = new Map();
  for (const event of events) {
    const channel = `locks.request.${event}`;
    const onMessage = (message) => {
      const { name, outcome } = message;
      if (event === events[0]) requests.set(name, []);
      const recorded = requests.get(name);
      if (recorded?.length > 0 && recorded[0].message !== message) return;
      recorded?.push({ event, message, outcome });
    };
    dc.subscribe(channel, onMessage);
    t.after(() => dc.unsubscribe(channel, onMessage));
  }
  return requests;
}

function check(events, expected, outcome, error) {
  assert.strictEqual(events.map(({ event }) => event).join(), expected);
  const { message } = events[0];
  for (const event of events) {
    // All of the events of a request have the same message.
    assert.strictEqual(event.message, message);
    // The outcome is only set by the end event.
    assert.strictEqual(event.outcome, event.event === 'end' ? outcome : undefined);
  }
  assert.strictEqual(message.outcome, outcome);
  assert.strictEqual(message.error, error);
}

// Holds a lock until the returned function is called. The tests use a different
// name for each request that they look at, so this must be called before they
// start to record.
async function hold(name) {
  const { promise: gate, resolve: release } = Promise.withResolvers();
  const { promise: held, resolve: onHeld } = Promise.withResolvers();
  const request = locks.request(name, () => { onHeld(); return gate; });
  await held;
  return () => { release(); return request; };
}

test('available lock', async (t) => {
  const requests = record(t);
  const error = new Error('failed');
  await locks.request('a', () => {});
  await assert.rejects(locks.request('b', () => { throw error; }), error);
  await locks.request('c', { ifAvailable: true }, () => {});
  check(requests.get('a'), 'start,grant,end', 'fulfilled', undefined);
  check(requests.get('b'), 'start,grant,end', 'rejected', error);
  check(requests.get('c'), 'start,grant,end', 'fulfilled', undefined);
});

test('lock that is not available', async (t) => {
  const release = await hold('wait');
  const requests = record(t);
  const request = locks.request('wait', () => {});
  check(requests.get('wait'), 'start,queue');
  await release();
  await request;
  check(requests.get('wait'), 'start,queue,grant,end', 'fulfilled', undefined);
});

test('ifAvailable', async (t) => {
  const release = await hold('miss');
  const error = new Error('failed');
  for (const fails of [false, true]) {
    await t.test(`fails: ${fails}`, async (t) => {
      const requests = record(t);
      await locks.request('miss', { ifAvailable: true }, common.mustCall((lock) => {
        assert.strictEqual(lock, null);
        if (fails) throw error;
      })).catch(common.mustCall(fails ? 1 : 0));
      check(requests.get('miss'), 'start,miss,end', 'unavailable', fails ? error : undefined);
    });
  }
  await release();
});

test('aborted request', async (t) => {
  const release = await hold('abort');
  const requests = record(t);
  const waiting = new AbortController();
  const granted = new AbortController();
  const late = new AbortController();
  const settled = Promise.allSettled([
    locks.request('abort', { signal: waiting.signal }, common.mustNotCall()),
    locks.request('abort-granted', { signal: granted.signal }, common.mustNotCall()),
    locks.request('abort-late', { signal: late.signal }, common.mustCall(() => {
      late.abort();
    })),
  ]);
  waiting.abort('waiting');
  granted.abort(0);
  await settled;
  check(requests.get('abort'), 'start,queue,end', 'aborted', 'waiting');
  check(requests.get('abort-granted'), 'start,end', 'aborted', 0);
  check(requests.get('abort-late'), 'start,grant,end', 'fulfilled', undefined);
  await release();

  // There are no events if there is no request.
  await assert.rejects(
    locks.request('none', { signal: AbortSignal.abort() }, common.mustNotCall()),
    { name: 'AbortError' });
  assert.strictEqual(requests.has('none'), false);
});

test('stolen lock', async (t) => {
  const requests = record(t, ['start', 'grant', 'end']);
  const { promise: held, resolve: onHeld } = Promise.withResolvers();
  const { promise: gate, resolve: release } = Promise.withResolvers();
  const request = locks.request('stolen', () => { onHeld(); return gate; });
  await held;

  // Another thread steals it, so that its events are not recorded.
  const worker = new Worker(
    "navigator.locks.request('stolen', { steal: true }, () => {});", { eval: true });
  const exited = once(worker, 'exit');
  await assert.rejects(request, { name: 'AbortError' });
  // The callback is still running.
  const { error } = requests.get('stolen')[0].message;
  assert.strictEqual(error.name, 'AbortError');
  release();
  await exited;
  check(requests.get('stolen'), 'start,grant,end', 'stolen', error);
});

test('subscribing during a request', async (t) => {
  const release = await hold('during');
  const request = locks.request('during', () => {});
  const requests = record(t, ['grant', 'queue', 'miss']);
  await release();
  await request;
  check(requests.get('during'), 'grant', undefined, undefined);
});

test('stores are set for the request', async (t) => {
  const storage = new AsyncLocalStorage();
  const start = dc.channel('locks.request.start');
  start.bindStore(storage, ({ name }) => `span of ${name}`);
  t.after(() => start.unbindStore(storage));

  const seen = [];
  for (const event of kEvents) {
    const channel = `locks.request.${event}`;
    const onMessage = () => seen.push([event, storage.getStore()]);
    dc.subscribe(channel, onMessage);
    t.after(() => dc.unsubscribe(channel, onMessage));
  }

  const { promise: gate, resolve: release } = Promise.withResolvers();
  const first = locks.request('store', () => gate);
  const second = storage.run('outer', async () => {
    const inside = await locks.request('store', async () => {
      await new Promise(setImmediate);
      return storage.getStore();
    });
    return [inside, storage.getStore()];
  });
  storage.run('releaser', release);
  await first;
  assert.deepStrictEqual(await second, ['span of store', 'outer']);
  assert.strictEqual(storage.getStore(), undefined);
  assert.deepStrictEqual(seen, [
    'start', 'start', 'queue', 'grant', 'end', 'grant', 'end',
  ].map((event) => [event, 'span of store']));
});
