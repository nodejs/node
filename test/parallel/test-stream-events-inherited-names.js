'use strict';

// Event names that match `Object.prototype` properties must behave on streams
// and `OutgoingMessage` subclasses the same way that they do on a plain
// `EventEmitter`.

const common = require('../common');
const assert = require('node:assert');
const { EventEmitter } = require('node:events');
const http = require('node:http');
const net = require('node:net');
const {
  Duplex,
  PassThrough,
  Readable,
  Transform,
  Writable,
} = require('node:stream');

const inheritedNames = [
  'toString',
  'valueOf',
  'constructor',
  'hasOwnProperty',
  'isPrototypeOf',
  'propertyIsEnumerable',
  'toLocaleString',
  '__proto__',
  '__defineGetter__',
  '__defineSetter__',
  '__lookupGetter__',
  '__lookupSetter__',
];

const makers = {
  EventEmitter: () => new EventEmitter(),
  Readable: () => new Readable({ read() {} }),
  Writable: () => new Writable({ write(chunk, encoding, cb) { cb(); } }),
  Duplex: () => new Duplex({
    read() {},
    write(chunk, encoding, cb) { cb(); },
  }),
  Transform: () => new Transform({
    transform(chunk, encoding, cb) { cb(); },
  }),
  PassThrough: () => new PassThrough(),
  IncomingMessage: () => new http.IncomingMessage(null),
  ServerResponse: () => new http.ServerResponse(new http.IncomingMessage(null)),
  ClientRequest: () => new http.ClientRequest({ createConnection: () => {} }),
  Socket: () => new net.Socket(),
};

const symbolsBefore = Object.getOwnPropertySymbols(Object.prototype);

for (const [kind, make] of Object.entries(makers)) {
  // Verify prototype chain, instance isolation, and prototype freeze invariants.
  {
    const emitter = make();
    assert.notStrictEqual(emitter._events, make()._events, kind);
    assert.strictEqual(emitter._events instanceof Object, false, kind);
    const proto = Object.getPrototypeOf(emitter._events);
    if (proto !== null) {
      assert.strictEqual(Object.getPrototypeOf(proto), null, kind);
      assert.deepStrictEqual(Reflect.ownKeys(proto), [], kind);
      assert.strictEqual(Object.isFrozen(proto), true, kind);
      assert.throws(() => {
        proto.polluted = () => {};
      }, TypeError, kind);
      assert.throws(() => {
        Object.defineProperty(proto, 'data', {
          get() { return undefined; },
          set() {},
        });
      }, TypeError, kind);
      assert.throws(() => {
        Object.setPrototypeOf(proto, Object.prototype);
      }, TypeError, kind);
    }
  }

  for (const name of inheritedNames) {
    const label = `${kind} ${name}`;
    const protoValue = Object.getOwnPropertyDescriptor(
      Object.prototype,
      name,
    )?.value;

    // Unregistered `Object.prototype` names must report zero listeners,
    // no-op on `emit()`, avoid polluting `Object.prototype`, and leave
    // `_eventsCount` and sibling listeners intact on removal calls.
    {
      const fresh = make();
      const countBefore = fresh._eventsCount;

      assert.strictEqual(fresh.listenerCount(name), 0, label);
      assert.deepStrictEqual(fresh.listeners(name), [], label);
      assert.deepStrictEqual(fresh.rawListeners(name), [], label);
      assert.strictEqual(fresh.emit(name), false, label);
      assert.deepStrictEqual(
        Object.getOwnPropertySymbols(Object.prototype),
        symbolsBefore,
        label,
      );

      if (typeof protoValue === 'function') {
        fresh.removeListener(name, protoValue);
        assert.strictEqual(fresh._eventsCount, countBefore, label);
      }

      fresh.removeAllListeners(name);
      assert.strictEqual(fresh._eventsCount, countBefore, label);

      // Verify sibling listener survival and `'removeListener'` slow path.
      const withSibling = make();
      const sibling = common.mustCall();
      withSibling.on('customSibling', sibling);
      withSibling.on('removeListener', common.mustNotCall());
      if (typeof protoValue === 'function') {
        withSibling.removeListener(name, protoValue);
      }
      withSibling.removeAllListeners(name);
      assert.strictEqual(withSibling.emit('customSibling'), true, label);
    }

    // Registering one, two, and prepended listeners must work like any event,
    // including re-entrant mutation during `emit()` and `removeAllListeners(name)`.
    {
      const emitter = make();
      const protoBefore = Object.getPrototypeOf(emitter._events);
      const namesBefore = emitter.eventNames();
      const order = [];
      const listener0 = (arg) => order.push(`0:${arg}`);
      const listener1 = (arg) => order.push(`1:${arg}`);
      const listener2 = (arg) => order.push(`2:${arg}`);

      emitter.on(name, listener1);
      assert.strictEqual(Object.getPrototypeOf(emitter._events), protoBefore, label);
      assert.strictEqual(emitter.listenerCount(name), 1, label);
      assert.deepStrictEqual(emitter.listeners(name), [listener1], label);
      assert.deepStrictEqual(emitter.eventNames(), [...namesBefore, name], label);
      assert.strictEqual(emitter.emit(name, 'a'), true, label);
      assert.deepStrictEqual(order, ['1:a'], label);

      order.length = 0;
      emitter.on(name, listener2);
      emitter.prependListener(name, listener0);
      assert.strictEqual(emitter.listenerCount(name), 3, label);
      assert.deepStrictEqual(
        emitter.listeners(name),
        [listener0, listener1, listener2],
        label,
      );
      assert.strictEqual(emitter.emit(name, 'b'), true, label);
      assert.deepStrictEqual(order, ['0:b', '1:b', '2:b'], label);

      // Re-entrant add/remove during `emit()` (`ensureMutableListenerArray`).
      const late = common.mustNotCall();
      const reentrant = common.mustCall(() => {
        emitter.on(name, late);
        emitter.removeListener(name, listener2);
      });
      emitter.on(name, reentrant);
      emitter.emit(name, 'reentrant');
      assert.deepStrictEqual(
        emitter.listeners(name),
        [listener0, listener1, reentrant, late],
        label,
      );

      // `removeListener()` down to zero preserves `kShapeMode` slot reset.
      emitter.removeListener(name, listener0);
      emitter.removeListener(name, listener1);
      emitter.removeListener(name, reentrant);
      emitter.removeListener(name, late);
      assert.strictEqual(emitter.listenerCount(name), 0, label);
      assert.deepStrictEqual(emitter.listeners(name), [], label);
      assert.deepStrictEqual(emitter.eventNames(), namesBefore, label);
      assert.strictEqual(emitter.emit(name, 'c'), false, label);

      // `removeAllListeners(name)` must remove all registered listeners for `name`.
      emitter.on(name, listener1);
      emitter.on(name, listener2);
      emitter.removeAllListeners(name);
      assert.strictEqual(emitter.listenerCount(name), 0, label);
      assert.deepStrictEqual(emitter.listeners(name), [], label);
      assert.deepStrictEqual(emitter.eventNames(), namesBefore, label);
      assert.strictEqual(emitter.emit(name, 'd'), false, label);
    }

    // `once()` must fire once and clean up.
    {
      const emitter = make();
      emitter.once(name, common.mustCall((val) => {
        assert.strictEqual(val, 42, label);
      }));
      assert.strictEqual(emitter.listenerCount(name), 1, label);
      assert.strictEqual(emitter.emit(name, 42), true, label);
      assert.strictEqual(emitter.listenerCount(name), 0, label);
      assert.strictEqual(emitter.emit(name, 42), false, label);
    }
  }
}

// Polluting `Object.prototype` with a function or accessor must not leak into
// listener tables or intercept listener registration.
{
  const dataKey = '__pollutedEventData__';
  const accessorKey = '__pollutedEventAccessor__';
  Object.prototype[dataKey] = common.mustNotCall();
  Object.defineProperty(Object.prototype, accessorKey, {
    configurable: true,
    get: common.mustNotCall(),
    set: common.mustNotCall(),
  });
  try {
    for (const [kind, make] of Object.entries(makers)) {
      const emitter = make();
      assert.strictEqual(emitter.listenerCount(dataKey), 0, kind);
      assert.strictEqual(emitter.listenerCount(accessorKey), 0, kind);
      const fn = common.mustCall(2);
      emitter.on(dataKey, fn);
      emitter.on(accessorKey, fn);
      assert.strictEqual(emitter.emit(dataKey), true, kind);
      assert.strictEqual(emitter.emit(accessorKey), true, kind);
    }
  } finally {
    delete Object.prototype[dataKey];
    delete Object.prototype[accessorKey];
  }
}

// Legacy prototype inheritance (`Sub.prototype = new Readable()`) must not
// share `_events` across instances or inherit `Object.prototype` properties.
{
  function LegacyReadable() {
    Readable.call(this, { read() {} });
  }
  LegacyReadable.prototype = new Readable({ read() {} });

  const a = new LegacyReadable();
  const b = new LegacyReadable();
  const fn = common.mustCall();
  a.on('toString', fn);
  a.on('__proto__', fn);
  assert.strictEqual(b.listenerCount('toString'), 0);
  assert.strictEqual(b.listenerCount('__proto__'), 0);
  assert.strictEqual(a.emit('toString'), true);
  assert.strictEqual(b.emit('toString'), false);
}

// Listeners registered before `Stream` / `OutgoingMessage` initialization must
// be preserved by `this._events ??= ...` without inheriting `Object.prototype`.
{
  function PreListenerReadable() {
    this.on('early', common.mustCall());
    Readable.call(this, { read() {} });
  }
  Object.setPrototypeOf(PreListenerReadable.prototype, Readable.prototype);

  const r = new PreListenerReadable();
  assert.strictEqual(r._events instanceof Object, false);
  assert.strictEqual(r.listenerCount('toString'), 0);
  assert.strictEqual(r.emit('early'), true);
}
