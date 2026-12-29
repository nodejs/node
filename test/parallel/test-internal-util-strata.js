// Flags: --expose-internals
'use strict';
require('../common');
const assert = require('assert');
const { describe, it } = require('node:test');
const { patchProperty } = require('internal/util/strata');

function permutations(items) {
  if (items.length < 2) return [items];
  return items.flatMap((item, i) => {
    return permutations(items.toSpliced(i, 1)).map((rest) => [item, ...rest]);
  });
}

function data(value) {
  return { configurable: true, enumerable: true, writable: true, value };
}

describe('patchProperty()', () => {
  const targets = {
    'a data property': () => ({ p: 'real' }),
    'a hidden read-only property': () => Object.defineProperty({}, 'p', {
      configurable: true, enumerable: false, writable: false, value: 'real',
    }),
    'an accessor property': () => ({ get p() { return 'real'; }, set p(v) {} }),
    'an inherited property': () => ({ __proto__: { p: 'real' } }),
    'an inherited read-only property': () => ({ __proto__: Object.freeze({ p: 'real' }) }),
    'a missing property': () => ({}),
  };

  for (const [name, create] of Object.entries(targets)) {
    it(`can restore ${name} in any order`, () => {
      for (let count = 1; count <= 4; count++) {
        for (const order of permutations([...Array(count).keys()])) {
          const object = create();
          const original = object.p;
          const descriptor = Object.getOwnPropertyDescriptor(object, 'p');
          const restores = order.map((_, i) => patchProperty(object, 'p', i % 2 ?
            { configurable: true, get: () => i } : data(i)));
          const active = new Set(order.keys());

          for (const i of order) {
            restores[i]();
            active.delete(i);
            assert.strictEqual(object.p, active.size ? Math.max(...active) : original);
          }
          assert.deepStrictEqual(Object.getOwnPropertyDescriptor(object, 'p'), descriptor);
        }
      }
    });
  }

  it('restores getters and setters independently', () => {
    const accessors = {
      get p() { return 'real'; },
      set p(v) { this.log = `real ${v}`; },
    };
    const original = Object.getOwnPropertyDescriptor(accessors, 'p');
    for (const order of permutations([0, 1, 2, 3])) {
      const object = Object.defineProperty({}, 'p', original);
      const restores = order.map((_, i) => {
        const accessor = i % 2 ? 'set' : 'get';
        return patchProperty(object, 'p', {
          ...Object.getOwnPropertyDescriptor(object, 'p'),
          [accessor]: i % 2 ? function(v) { this.log = `${i} ${v}`; } : () => i,
        }, accessor);
      });
      const active = new Set(order.keys());

      for (const i of order) {
        restores[i]();
        active.delete(i);
        const getter = [2, 0].find((n) => active.has(n)) ?? 'real';
        const setter = [3, 1].find((n) => active.has(n)) ?? 'real';
        assert.strictEqual(object.p, getter);
        object.p = 'x';
        assert.strictEqual(object.log, `${setter} x`);
      }
      assert.deepStrictEqual(Object.getOwnPropertyDescriptor(object, 'p'), original);
    }
  });

  it('keeps values assigned between two patches', () => {
    const object = { p: 'real' };
    const restoreA = patchProperty(object, 'p', data('A'));
    object.p = 'assigned';
    const restoreB = patchProperty(object, 'p', data('B'));
    restoreB();
    assert.strictEqual(object.p, 'assigned');
    restoreA();
    assert.strictEqual(object.p, 'real');
  });

  it('restores only once', () => {
    const object = { p: 'real' };
    const restore = patchProperty(object, 'p', data('A'));
    restore();
    object.p = 'assigned';
    restore();
    assert.strictEqual(object.p, 'assigned');
  });

  it('keeps no layer when the property cannot be replaced', () => {
    const object = Object.freeze({ p: 'real' });
    assert.throws(() => patchProperty(object, 'p', data('A')), TypeError);
    assert.strictEqual(object.p, 'real');
  });

  it('keeps properties and objects apart', () => {
    const key = Symbol('key');
    const a = { p: 1, [key]: 2 };
    const b = { p: 3 };
    const restores = [
      patchProperty(a, 'p', data('A')),
      patchProperty(a, key, data('B')),
      patchProperty(b, 'p', data('C')),
    ];
    restores[0]();
    assert.deepStrictEqual([a.p, a[key], b.p], [1, 'B', 'C']);
    restores[2]();
    assert.deepStrictEqual([a.p, a[key], b.p], [1, 'B', 3]);
    restores[1]();
    assert.deepStrictEqual([a.p, a[key], b.p], [1, 2, 3]);
  });
});
