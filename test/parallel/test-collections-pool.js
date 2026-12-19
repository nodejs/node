// Flags: --experimental-collections
'use strict';

const common = require('../common');
const assert = require('node:assert');
const { inspect } = require('node:util');

common.expectWarning(
  'ExperimentalWarning',
  'node:collections/pool is an experimental feature and might change at ' +
  'any time');

const { ObjectPool } = require('node:collections/pool');

assert.throws(() => require('collections/pool'), { code: 'MODULE_NOT_FOUND' });

{
  // acquire() creates objects while the pool is empty, and reuses released
  // objects, the most recently released first.
  let created = 0;
  const resets = [];
  const pool = new ObjectPool({
    create: common.mustCall(function() {
      assert.strictEqual(this, undefined);
      return { id: created++, used: false };
    }, 3),
    reset(object) {
      resets.push(object.id);
      object.used = false;
    },
  });
  assert.strictEqual(pool.size, 0);
  assert.strictEqual(pool.max, Infinity);
  assert.strictEqual(Object.prototype.toString.call(pool),
                     '[object ObjectPool]');
  const a = pool.acquire();
  const b = pool.acquire();
  a.used = b.used = true;
  assert.strictEqual(pool.release(a), true);
  assert.strictEqual(pool.release(b), true);
  assert.deepStrictEqual(resets, [0, 1]);
  assert.strictEqual(a.used, false);
  assert.strictEqual(pool.size, 2);
  assert.strictEqual(pool.acquire(), b);
  assert.strictEqual(pool.acquire(), a);
  assert.strictEqual(pool.size, 0);
  assert.strictEqual(pool.acquire().id, 2);
  // The pool is not iterable.
  assert.strictEqual(pool[Symbol.iterator], undefined);
}

{
  // The max option limits the number of idle objects. Objects released to a
  // full pool are dropped without calling reset.
  let resets = 0;
  const pool = new ObjectPool({
    create: () => ({}),
    reset: () => resets++,
    max: 2,
  });
  assert.strictEqual(pool.max, 2);
  const objects = [pool.acquire(), pool.acquire(), pool.acquire()];
  assert.strictEqual(pool.release(objects[0]), true);
  assert.strictEqual(pool.release(objects[1]), true);
  assert.strictEqual(pool.release(objects[2]), false);
  assert.strictEqual(resets, 2);
  assert.strictEqual(pool.size, 2);

  const none = new ObjectPool({ create: () => ({}), max: 0 });
  assert.strictEqual(none.release({}), false);
  assert.strictEqual(none.size, 0);
}

{
  // An object whose reset throws is not kept.
  const pool = new ObjectPool({
    create: () => ({}),
    reset() { throw new Error('boom'); },
  });
  assert.throws(() => pool.release({}), { message: 'boom' });
  assert.strictEqual(pool.size, 0);
}

{
  // trim() drops the objects released longest ago first; clear() drops all.
  const pool = new ObjectPool({ create: () => ({}) });
  const objects = [{ n: 0 }, { n: 1 }, { n: 2 }, { n: 3 }];
  for (const object of objects) pool.release(object);
  assert.strictEqual(pool.trim(1), 1);
  assert.strictEqual(pool.size, 3);
  assert.strictEqual(pool.trim(0), 0);
  assert.strictEqual(pool.acquire(), objects[3]);
  assert.strictEqual(pool.trim(10), 2);
  assert.strictEqual(pool.size, 0);
  for (const object of objects) pool.release(object);
  assert.strictEqual(pool.trim(), 4);
  pool.release(objects[0]);
  pool.release(objects[1]);
  pool.clear();
  assert.strictEqual(pool.size, 0);
  assert.notStrictEqual(pool.acquire(), objects[0]);
  for (const count of [-1, 1.5, '1', null]) {
    assert.throws(() => pool.trim(count), {
      code: typeof count === 'number' ? 'ERR_OUT_OF_RANGE' :
        'ERR_INVALID_ARG_TYPE',
    });
  }
}

{
  // checks: 'release' detects double release and non-objects.
  const pool = new ObjectPool({ create: () => ({}), checks: 'release' });
  const object = pool.acquire();
  pool.release(object);
  assert.throws(() => pool.release(object), { code: 'ERR_INVALID_STATE' });
  assert.strictEqual(pool.size, 1);
  assert.strictEqual(pool.acquire(), object);
  pool.release(object);
  for (const value of [null, undefined, 1, 'x', Symbol('s')]) {
    assert.throws(() => pool.release(value), { code: 'ERR_INVALID_ARG_TYPE' });
  }
  pool.release(() => {});
  // Objects that were trimmed can be released again.
  pool.trim();
  pool.release(object);
  assert.strictEqual(pool.size, 1);

  // Without checks, a double release is not detected.
  const unchecked = new ObjectPool({ create: () => ({}) });
  unchecked.release(object);
  unchecked.release(object);
  assert.strictEqual(unchecked.size, 2);
}

{
  // acquireDisposable() returns a PooledObject that releases the object when
  // it is disposed of.
  const pool = new ObjectPool({ create: () => ({}) });
  let object;
  {
    const pooled = pool.acquireDisposable();
    object = pooled.value;
    assert.strictEqual(Object.prototype.toString.call(pooled),
                       '[object PooledObject]');
    assert.strictEqual(pool.size, 0);
    pooled[Symbol.dispose]();
    assert.strictEqual(pooled.value, undefined);
    assert.strictEqual(pool.size, 1);
    // Disposing of it again does nothing.
    pooled[Symbol.dispose]();
    assert.strictEqual(pool.size, 1);
  }
  const pooled = pool.acquireDisposable();
  assert.strictEqual(pooled.value, object);
  // It does not use a release method that was replaced on the instance.
  pool.release = common.mustNotCall();
  pooled[Symbol.dispose]();
  assert.strictEqual(pool.size, 1);
}

{
  // Option validation.
  assert.throws(() => new ObjectPool(), { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => new ObjectPool({}), { code: 'ERR_INVALID_ARG_TYPE' });
  const create = () => ({});
  assert.throws(() => new ObjectPool({ create, reset: 1 }),
                { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => new ObjectPool({ create, max: -1 }),
                { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => new ObjectPool({ create, max: 1.5 }),
                { code: 'ERR_OUT_OF_RANGE' });
  assert.throws(() => new ObjectPool({ create, max: '1' }),
                { code: 'ERR_INVALID_ARG_TYPE' });
  assert.throws(() => new ObjectPool({ create, checks: 'all' }),
                { code: 'ERR_INVALID_ARG_VALUE' });
}

{
  // A randomized test against a model.
  let seed = 7;
  const random = (n) => {
    seed = (seed * 1103515245 + 12345) % 2147483648;
    return seed % n;
  };
  let created = 0;
  const pool = new ObjectPool({ create: () => ({ id: created++ }), max: 8 });
  const idle = [];
  const inUse = [];
  for (let i = 0; i < 2000; i++) {
    const op = random(4);
    if (op <= 1) {
      const object = pool.acquire();
      const expected = idle.pop();
      if (expected !== undefined) assert.strictEqual(object, expected);
      else assert.strictEqual(object.id, created - 1);
      inUse.push(object);
    } else if (op === 2 && inUse.length > 0) {
      const object = inUse.splice(random(inUse.length), 1)[0];
      const kept = idle.length < 8;
      assert.strictEqual(pool.release(object), kept);
      if (kept) idle.push(object);
    } else if (op === 3 && random(10) === 0) {
      const count = random(4);
      assert.strictEqual(pool.trim(count), Math.min(count, idle.length));
      idle.splice(0, count);
    }
    assert.strictEqual(pool.size, idle.length);
  }
}

{
  // inspect()
  const pool = new ObjectPool({ create: () => ({}), max: 4 });
  pool.release({});
  assert.strictEqual(inspect(pool), 'ObjectPool { size: 1, max: 4 }');
  assert.strictEqual(inspect({ a: { b: pool } }, { depth: 1 }),
                     '{ a: { b: [ObjectPool] } }');
}

{
  // The reset function can use the pool, to release the objects that an object
  // holds.
  for (const checks of ['none', 'release']) {
    const pool = new ObjectPool({
      create: () => ({ child: null }),
      reset(object) {
        const { child } = object;
        object.child = null;
        if (child !== null) pool.release(child);
      },
      checks,
    });
    const parent = pool.acquire();
    const child = pool.acquire();
    parent.child = child;
    assert.strictEqual(pool.release(parent), true);
    assert.strictEqual(pool.size, 2);
    assert.strictEqual(pool.acquire(), parent);
    assert.strictEqual(pool.acquire(), child);
    assert.strictEqual(pool.size, 0);
  }

  // The object is dropped if reset fills the pool.
  const full = new ObjectPool({
    create: () => ({}),
    reset(object) { if (object.other) full.release(object.other); },
    max: 1,
  });
  const other = {};
  assert.strictEqual(full.release({ other }), false);
  assert.strictEqual(full.size, 1);
  assert.strictEqual(full.acquire(), other);

  // The reset function can acquire an object.
  const taking = new ObjectPool({
    create: () => ({}),
    reset(object) { if (object.take) taking.acquire(); },
  });
  const last = { take: true };
  taking.release({});
  taking.release(last);
  assert.strictEqual(taking.size, 1);
  assert.strictEqual(taking.acquire(), last);

  // With checks, an object that its own reset released is not added twice.
  let again = true;
  const twice = new ObjectPool({
    create: () => ({}),
    reset(object) {
      if (again) {
        again = false;
        twice.release(object);
      }
    },
    checks: 'release',
  });
  assert.throws(() => twice.release({}), { code: 'ERR_INVALID_STATE' });
  assert.strictEqual(twice.size, 1);
}
