'use strict';
const common = require('../common');
const assert = require('assert');
const { AsyncLocalStorage } = require('async_hooks');

// Verify which store values are visible after asyncLocalStorage.run() returns.

{
  const als1 = new AsyncLocalStorage();
  const als2 = new AsyncLocalStorage();

  als1.run('outer', common.mustCall(() => {
    als1.run('inner', common.mustCall(() => {
      als2.enterWith('entered');
      als1.enterWith('replaced');
      assert.strictEqual(als1.getStore(), 'replaced');
      assert.strictEqual(als2.getStore(), 'entered');
    }));
    assert.strictEqual(als1.getStore(), 'outer');
    assert.strictEqual(als2.getStore(), 'entered');
  }));
  assert.strictEqual(als1.getStore(), undefined);
  assert.strictEqual(als2.getStore(), 'entered');
  als2.disable();
}

{
  // enterWith() inside a run() with an unchanged value.
  const als1 = new AsyncLocalStorage();
  const als2 = new AsyncLocalStorage();

  als1.run(NaN, common.mustCall(() => {
    als1.run(NaN, common.mustCall(() => {
      als2.enterWith('entered');
    }));
    assert.strictEqual(als2.getStore(), 'entered');
  }));
  assert.strictEqual(als1.getStore(), undefined);
  assert.strictEqual(als2.getStore(), 'entered');
  als2.disable();
}

{
  const als1 = new AsyncLocalStorage();
  const als2 = new AsyncLocalStorage();
  const als3 = new AsyncLocalStorage();

  als2.enterWith('store2');
  als1.run('store1', common.mustCall(() => {
    als3.disable();
    als2.disable();
    assert.strictEqual(als1.getStore(), 'store1');
    assert.strictEqual(als2.getStore(), undefined);
  }));
  assert.strictEqual(als1.getStore(), undefined);
  assert.strictEqual(als2.getStore(), undefined);
  assert.strictEqual(als3.getStore(), undefined);

  als1.run('outer', common.mustCall(() => {
    als1.run('inner', common.mustCall(() => {
      als1.disable();
      assert.strictEqual(als1.getStore(), undefined);
    }));
    assert.strictEqual(als1.getStore(), 'outer');
  }));
  assert.strictEqual(als1.getStore(), undefined);

  als2.enterWith('store2');
  als1.run('store1', common.mustCall(() => {
    als3.disable();
  }));
  assert.strictEqual(als1.getStore(), undefined);
  assert.strictEqual(als2.getStore(), 'store2');
  als2.disable();
}

{
  // A store holding undefined does not fall back to defaultValue.
  const als = new AsyncLocalStorage({ defaultValue: 'default' });
  const other = new AsyncLocalStorage();

  assert.strictEqual(als.getStore(), 'default');
  als.run(undefined, common.mustCall(() => {
    assert.strictEqual(als.getStore(), undefined);
  }));
  assert.strictEqual(als.getStore(), 'default');

  als.run('value', common.mustCall(() => {
    als.exit(common.mustCall(() => {
      assert.strictEqual(als.getStore(), undefined);
    }));
    als.run(undefined, common.mustCall(() => {
      assert.strictEqual(als.getStore(), undefined);
    }));
    assert.strictEqual(als.getStore(), 'value');
  }));
  assert.strictEqual(als.getStore(), 'default');

  other.run('other', common.mustCall(() => {
    assert.strictEqual(als.getStore(), 'default');
    als.run(undefined, common.mustCall(() => {
      assert.strictEqual(als.getStore(), undefined);
      assert.strictEqual(other.getStore(), 'other');
    }));
    assert.strictEqual(als.getStore(), 'default');
  }));
  assert.strictEqual(als.getStore(), 'default');
  assert.strictEqual(other.getStore(), undefined);

  als.run('value', common.mustCall(() => {
    als.disable();
    assert.strictEqual(als.getStore(), 'default');
  }));
  assert.strictEqual(als.getStore(), 'default');
}

{
  const als1 = new AsyncLocalStorage();
  const als2 = new AsyncLocalStorage();

  als1.run('outer', common.mustCall(() => {
    als2.run('store2', common.mustCall(() => {
      assert.throws(() => {
        als1.run('inner', common.mustCall(() => {
          assert.strictEqual(als1.getStore(), 'inner');
          throw new Error('boom');
        }));
      }, /boom/);
      assert.strictEqual(als1.getStore(), 'outer');
      assert.strictEqual(als2.getStore(), 'store2');
    }));
  }));

  assert.throws(() => {
    als1.run('value', common.mustCall(() => {
      throw new Error('boom');
    }));
  }, /boom/);
  assert.strictEqual(als1.getStore(), undefined);
  assert.strictEqual(als2.getStore(), undefined);
}

{
  const als1 = new AsyncLocalStorage();
  const als2 = new AsyncLocalStorage();

  als1.run('a1', common.mustCall(() => {
    als2.run('b1', common.mustCall(() => {
      als1.run('a2', common.mustCall(() => {
        assert.strictEqual(als1.getStore(), 'a2');
        assert.strictEqual(als2.getStore(), 'b1');
        setImmediate(common.mustCall(() => {
          assert.strictEqual(als1.getStore(), 'a2');
          assert.strictEqual(als2.getStore(), 'b1');
        }));
      }));
      assert.strictEqual(als1.getStore(), 'a1');
      assert.strictEqual(als2.getStore(), 'b1');
      als2.run('b2', common.mustCall(() => {
        assert.strictEqual(als1.getStore(), 'a1');
        assert.strictEqual(als2.getStore(), 'b2');
      }));
      assert.strictEqual(als2.getStore(), 'b1');
    }));
    assert.strictEqual(als1.getStore(), 'a1');
    assert.strictEqual(als2.getStore(), undefined);
  }));
  assert.strictEqual(als1.getStore(), undefined);
  assert.strictEqual(als2.getStore(), undefined);

  const promise = als1.run('async', common.mustCall(async () => {
    await 1;
    assert.strictEqual(als1.getStore(), 'async');
    await als2.run('nested', common.mustCall(async () => {
      await 1;
      assert.strictEqual(als1.getStore(), 'async');
      assert.strictEqual(als2.getStore(), 'nested');
    }));
    assert.strictEqual(als2.getStore(), undefined);
    return als1.getStore();
  }));
  assert.strictEqual(als1.getStore(), undefined);
  promise.then(common.mustCall((value) => {
    assert.strictEqual(value, 'async');
    assert.strictEqual(als1.getStore(), undefined);
  }));
}

{
  // Restore defaultValue when another store calls enterWith() inside run().
  const als = new AsyncLocalStorage({ defaultValue: 'default' });
  const other = new AsyncLocalStorage();

  als.run('active', common.mustCall(() => {
    other.enterWith('persisted');
    assert.strictEqual(als.getStore(), 'active');
    assert.strictEqual(other.getStore(), 'persisted');
  }));
  assert.strictEqual(als.getStore(), 'default');
  assert.strictEqual(other.getStore(), 'persisted');
  other.disable();

  // Explicitly bound `undefined` (not defaultValue) is restored when another
  // store calls enterWith() inside a nested run().
  als.run(undefined, common.mustCall(() => {
    als.run('active', common.mustCall(() => {
      other.enterWith('persisted-2');
    }));
    assert.strictEqual(als.getStore(), undefined);
    assert.strictEqual(other.getStore(), 'persisted-2');
  }));
  assert.strictEqual(als.getStore(), 'default');
  assert.strictEqual(other.getStore(), 'persisted-2');
  other.disable();
}

{
  // Callback arguments (0, 1, and multiple extra arguments) and promotion
  // across >3 active stores (inline slots -> SafeMap) preserve all store
  // values, undefined vs unset defaultValue, enterWith(), and disable().
  const stores = Array.from(
    { length: 12 },
    (_, i) => new AsyncLocalStorage({ defaultValue: `def-${i}` }),
  );

  assert.strictEqual(stores[0].run('v0', common.mustCall(() => 'ok0')), 'ok0');
  assert.strictEqual(stores[0].run('v0', common.mustCall((a) => a), 'arg1'), 'arg1');
  assert.strictEqual(
    stores[0].run('v0', common.mustCall((a, b, c) => `${a}:${b}:${c}`), 1, 2, 3),
    '1:2:3',
  );
  // Same-value fast path (prior === defaultValue) with 0, 1, and 3 extra args.
  assert.strictEqual(stores[0].run('def-0', common.mustCall(() => 'same0')), 'same0');
  assert.strictEqual(stores[0].run('def-0', common.mustCall((a) => a), 'same1'), 'same1');
  assert.strictEqual(
    stores[0].run('def-0', common.mustCall((a, b, c) => `${a}:${b}:${c}`), 4, 5, 6),
    '4:5:6',
  );

  // Update k1 and k2 while map === null, spill to 4th store, and drain map back to empty.
  stores[0].run('a', common.mustCall(() => {
    stores[1].run('b', common.mustCall(() => {
      stores[1].run('b2', common.mustCall(() => {
        assert.strictEqual(stores[1].getStore(), 'b2');
      }));
      stores[2].run('c', common.mustCall(() => {
        stores[2].run('c2', common.mustCall(() => {
          assert.strictEqual(stores[2].getStore(), 'c2');
        }));
        stores[3].run('d', common.mustCall(() => {
          stores[3].disable();
          assert.strictEqual(stores[3].getStore(), 'def-3');
        }));
        stores[2].disable();
        assert.strictEqual(stores[2].getStore(), 'def-2');
      }));
    }));
  }));

  function enterNested(idx) {
    if (idx === stores.length) {
      for (let i = 0; i < stores.length; i++) {
        const expected = i === 5 ? undefined : `val-${i}`;
        assert.strictEqual(stores[i].getStore(), expected);
      }
      // Update inline slots (k0, k1, k2) and overflow map slot while map !== null.
      stores[0].run('up-0', common.mustCall(() => {
        stores[1].run('up-1', common.mustCall(() => {
          stores[2].run('up-2', common.mustCall(() => {
            stores[8].run('up-8', common.mustCall(() => {
              assert.strictEqual(stores[0].getStore(), 'up-0');
              assert.strictEqual(stores[1].getStore(), 'up-1');
              assert.strictEqual(stores[2].getStore(), 'up-2');
              assert.strictEqual(stores[8].getStore(), 'up-8');
            }));
          }));
        }));
      }));
      // Disable both an inline slot and an overflow map slot, then re-enter.
      stores[1].disable();
      stores[8].disable();
      assert.strictEqual(stores[1].getStore(), 'def-1');
      assert.strictEqual(stores[8].getStore(), 'def-8');
      stores[1].run('re-1', common.mustCall(() => {
        stores[8].run('re-8', common.mustCall(() => {
          assert.strictEqual(stores[0].getStore(), 'val-0');
          assert.strictEqual(stores[1].getStore(), 're-1');
          assert.strictEqual(stores[5].getStore(), undefined);
          assert.strictEqual(stores[8].getStore(), 're-8');
          assert.strictEqual(stores[11].getStore(), 'val-11');
        }));
      }));
      assert.strictEqual(stores[1].getStore(), 'def-1');
      assert.strictEqual(stores[8].getStore(), 'def-8');
      return;
    }
    const val = idx === 5 ? undefined : `val-${idx}`;
    stores[idx].run(val, common.mustCall(enterNested), idx + 1);
  }

  enterNested(0);
  for (let i = 0; i < stores.length; i++) {
    assert.strictEqual(stores[i].getStore(), `def-${i}`);
  }
}

{
  // Async callbacks scheduled inside run() must keep the active store when
  // the store was unset before run() and fn() modifies the frame via
  // enterWith(), disable(), or withScope().
  const als1 = new AsyncLocalStorage();
  const other1 = new AsyncLocalStorage();
  als1.run('active', common.mustCall(() => {
    other1.enterWith('x');
    setTimeout(common.mustCall(() => {
      assert.strictEqual(als1.getStore(), 'active');
      assert.strictEqual(other1.getStore(), 'x');
    }), 1);
    Promise.resolve().then(common.mustCall(() => {
      assert.strictEqual(als1.getStore(), 'active');
      assert.strictEqual(other1.getStore(), 'x');
    }));
    process.nextTick(common.mustCall(() => {
      assert.strictEqual(als1.getStore(), 'active');
      assert.strictEqual(other1.getStore(), 'x');
    }));
  }));
  assert.strictEqual(als1.getStore(), undefined);
  assert.strictEqual(other1.getStore(), 'x');
  other1.disable();

  const als2 = new AsyncLocalStorage();
  const other2 = new AsyncLocalStorage();
  other2.enterWith('b');
  als2.run('active', common.mustCall(() => {
    setImmediate(common.mustCall(() => {
      assert.strictEqual(als2.getStore(), 'active');
      assert.strictEqual(other2.getStore(), undefined);
    }));
    other2.disable();
  }));
  assert.strictEqual(als2.getStore(), undefined);
  other2.disable();

  const als3 = new AsyncLocalStorage();
  const other3 = new AsyncLocalStorage();
  als3.run('active', common.mustCall(() => {
    other3.withScope('y');
    queueMicrotask(common.mustCall(() => {
      assert.strictEqual(als3.getStore(), 'active');
      assert.strictEqual(other3.getStore(), 'y');
    }));
  }));
  assert.strictEqual(als3.getStore(), undefined);
  assert.strictEqual(other3.getStore(), 'y');
  other3.disable();
}

{
  // Object.prototype setters for internal frame field names must not run.
  const props = ['size', 'k0', 'v0', 'k1', 'v1', 'k2', 'v2', 'map'];
  for (const prop of props) {
    Object.defineProperty(Object.prototype, prop, {
      configurable: true,
      get: common.mustNotCall(),
      set: common.mustNotCall(),
    });
  }
  try {
    const als = new AsyncLocalStorage();
    als.run('safe', common.mustCall(() => {
      assert.strictEqual(als.getStore(), 'safe');
    }));
  } finally {
    for (const prop of props) {
      delete Object.prototype[prop];
    }
  }
}

{
  // disable() on any inline or overflow slot preserves all other stores.
  for (let count = 1; count <= 5; count++) {
    for (let removed = 0; removed < count; removed++) {
      const stores = Array.from({ length: count }, () => new AsyncLocalStorage());
      for (let i = 0; i < count; i++) {
        stores[i].enterWith(i);
      }
      stores[removed].disable();
      for (let i = 0; i < count; i++) {
        assert.strictEqual(stores[i].getStore(), i === removed ? undefined : i);
      }
      for (let i = 0; i < count; i++) {
        stores[i].disable();
      }
    }
  }
}
