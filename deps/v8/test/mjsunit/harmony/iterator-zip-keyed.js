// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --js-joint-iteration

(function TestNamedShortest() {
  const result = Array.from(Iterator.zipKeyed({
    a: [0],
    b: [1, 2],
  }));
  assertEquals(1, result.length);
  assertEquals(0, result[0].a);
  assertEquals(1, result[0].b);
  assertEquals(null, Object.getPrototypeOf(result[0]));
})();

(function TestNamedEquiv() {
  const result = Array.from(Iterator.zipKeyed({
    a: [0, 1, 2],
    b: [3, 4, 5],
    c: [6, 7, 8],
  }));
  assertEquals(3, result.length);
  for (let i = 0; i < 3; i++) {
    assertEquals(i, result[i].a);
    assertEquals(i + 3, result[i].b);
    assertEquals(i + 6, result[i].c);
    assertEquals(null, Object.getPrototypeOf(result[i]));
  }
})();

(function TestNamedEmpty() {
  assertArrayEquals([], Array.from(Iterator.zipKeyed({})));
})();

(function TestNamedLongest() {
  const result = Array.from(Iterator.zipKeyed({
    a: [0],
    b: [1, 2],
  }, { mode: 'longest' }));
  assertEquals(2, result.length);

  assertEquals(0, result[0].a);
  assertEquals(1, result[0].b);
  assertEquals(null, Object.getPrototypeOf(result[0]));

  assertEquals(undefined, result[1].a);
  assertEquals(2, result[1].b);
  assertEquals(null, Object.getPrototypeOf(result[1]));
})();

(function TestNamedStrict() {
  let result =
    Iterator.zipKeyed({
      a: [0],
      b: [1, 2],
    }, { mode: 'strict' });
  assertThrows(() => {
    Array.from(result);
  }, TypeError);
})();

(function TestNamedPadding() {
  const A_PADDING = {};
  const B_PADDING = {};
  const C_PADDING = {};
  const D_PADDING = {};

  const padding = {
    a: A_PADDING,
    b: B_PADDING,
    c: C_PADDING,
    d: D_PADDING
  };

  const result1 = Array.from(Iterator.zipKeyed({
    a: [0],
    b: [1, 2, 3],
  }, { mode: 'longest', padding }));

  assertEquals(3, result1.length);
  assertEquals(0, result1[0].a);
  assertEquals(1, result1[0].b);
  assertEquals(A_PADDING, result1[1].a);
  assertEquals(2, result1[1].b);
  assertEquals(A_PADDING, result1[2].a);
  assertEquals(3, result1[2].b);
  for (let res of result1) assertEquals(null, Object.getPrototypeOf(res));

  const result2 = Array.from(Iterator.zipKeyed({
    a: [0],
    b: [1, 2, 3],
    c: [4, 5],
    d: [],
  }, { mode: 'longest', padding }));

  assertEquals(3, result2.length);

  assertEquals(0, result2[0].a);
  assertEquals(1, result2[0].b);
  assertEquals(4, result2[0].c);
  assertEquals(D_PADDING, result2[0].d);

  assertEquals(A_PADDING, result2[1].a);
  assertEquals(2, result2[1].b);
  assertEquals(5, result2[1].c);
  assertEquals(D_PADDING, result2[1].d);

  assertEquals(A_PADDING, result2[2].a);
  assertEquals(3, result2[2].b);
  assertEquals(C_PADDING, result2[2].c);
  assertEquals(D_PADDING, result2[2].d);

  for (let res of result2) assertEquals(null, Object.getPrototypeOf(res));
})();

(function TestNextFirstErrorPropagation() {
  let log = [];
  const iter1 = {
    next() { log.push("n1"); throw new Error("error1"); },
    return() { log.push("r1"); }
  };
  Object.setPrototypeOf(iter1, Iterator.prototype);
  const iter2 = {
    next() { log.push("n2"); throw new Error("error2"); },
    return() { log.push("r2"); }
  };
  Object.setPrototypeOf(iter2, Iterator.prototype);

  const zipped = Iterator.zipKeyed({ a: iter1, b: iter2 });

  try {
    zipped.next();
    assertUnreachable();
  } catch (e) {
    assertEquals("error1", e.message);
  }

  assertEquals(["n1", "r2"], log);
})();

(function TestReturnFirstErrorPropagation() {
  let log = [];
  const iter1 = {
    next() { return { value: 1, done: false }; },
    return() { log.push("r1"); throw new Error("error1"); }
  };
  Object.setPrototypeOf(iter1, Iterator.prototype);
  const iter2 = {
    next() { return { value: 2, done: false }; },
    return() { log.push("r2"); throw new Error("error2"); }
  };
  Object.setPrototypeOf(iter2, Iterator.prototype);

  const zipped = Iterator.zipKeyed({ a: iter1, b: iter2 });
  const result = zipped.next();
  assertEquals(result.value.a, 1);
  assertEquals(result.value.b, 2);
  assertFalse(result.done);
  assertArrayEquals([], log);

  try {
    zipped.return();
    assertUnreachable();
  } catch (e) {
    assertEquals("error2", e.message);
  }

  assertArrayEquals(["r2", "r1"], log);
})();

(function TestNamedOwnPropertyKeysThrows() {
  const proxy = new Proxy({}, {
    ownKeys() { throw new Error("fail"); }
  });

  assertThrows(() => {
    Iterator.zipKeyed(proxy);
  }, Error);
})();

(function RegressionTestOnOddCapacityGetOwnPropertyThrows() {
  const iterables = {};
  for (let i = 0; i <= 76; i++) {
    iterables['k' + i] = [1];
  }
  // Pushing the 77th iterabla triggers growth to 211 capacity.

  // We use a proxy to make GetOwnProperty throw for 'k76'.
  const proxy = new Proxy(iterables, {
    getOwnPropertyDescriptor(target, key) {
      if (key === 'k76') throw new Error("fail");
      return Object.getOwnPropertyDescriptor(target, key);
    }
  });

  assertThrows(() => {
    Iterator.zipKeyed(proxy);
  }, Error);
})();

(function RegressionTestOnOddCapacityGetThrows() {
  const iterables = {};
  for (let i = 0; i < 76; i++) {
    iterables['k' + i] = [1];
  }
  Object.defineProperty(iterables, 'k76', {
    get() { throw new Error("fail"); },
    enumerable: true,
    configurable: true
  });

  assertThrows(() => {
    Iterator.zipKeyed(iterables);
  }, Error);
})();

(function RegressionTestOnOddCapacityNonIterable() {
  const iterables = {};
  for (let i = 0; i < 76; i++) {
    iterables['k' + i] = [1];
  }
  iterables['k76'] = 1;

  assertThrows(() => {
    Iterator.zipKeyed(iterables);
  }, TypeError);
})();

(function RegressionTestOnOddCapacityPaddingGetThrows() {
  const iterables = {};
  for (let i = 0; i < 77; i++) {
    iterables['k' + i] = [1];
  }

  const options = {
    mode: 'longest',
    padding: {
      get k0() { throw new Error("fail"); }
    }
  };

  assertThrows(() => {
    Iterator.zipKeyed(iterables, options);
  }, Error);
})();

(function RegressionTestOnExceptionDuringNext() {
  const thrower = {
    next() {
      throw new Error('Oops');
    }
  };

  const zippedKeyed = Iterator.zipKeyed({a: thrower});

  assertThrows(() => zippedKeyed.next(), Error, 'Oops');

  const resultKeyed = zippedKeyed.next();
  assertEquals(undefined, resultKeyed.value);
  assertEquals(true, resultKeyed.done);
})();

(function RegressionTestOnExceptionDuringNextStrict() {
  const iter1 = (function*() {
    yield 1;
  })();

  const iter2 = (function*() {
    yield 1;
    throw new Error('Oops');
  })();

  const zippedKeyed = Iterator.zipKeyed({a: iter1, b: iter2}, {mode: 'strict'});
  zippedKeyed.next();  // { a: 1, b: 1 }
  assertThrows(
      () => zippedKeyed.next(), Error, 'Oops');  // iter1 done, iter2 throws

  const resultKeyed = zippedKeyed.next();
  assertEquals(undefined, resultKeyed.value);
  assertEquals(true, resultKeyed.done);
})();

// > 2730 keys exercises NameDictionary growth past kMaxRegularCapacity (4096)
// in IteratorZipKeyedHelperNext.
(function TestLargeDictionaryGrowth() {
  const iterables = {};
  const count = 3000;
  for (let i = 0; i < count; i++) {
    iterables['k' + i] = [i, i + count];
  }
  const expectedKeys = Object.keys(iterables);

  const results = Array.from(Iterator.zipKeyed(iterables));
  assertEquals(2, results.length);
  for (let step = 0; step < 2; step++) {
    const res = results[step];
    assertEquals(null, Object.getPrototypeOf(res));
    assertArrayEquals(expectedKeys, Object.keys(res));
    assertEquals(step * count, res.k0);
    assertEquals(1500 + step * count, res.k1500);
    assertEquals(count - 1 + step * count, res['k' + (count - 1)]);
  }
})();

(function TestKeyCompactionZeroKeysKept() {
  const paddingReads = [];
  const padding = new Proxy(
      {},
      {
        get(target, prop) {
          paddingReads.push(prop);
          return 'pad';
        },
      },
  );

  const allUndefined = {a: undefined, b: undefined, [Symbol('u')]: undefined};
  assertArrayEquals(
      [],
      Array.from(Iterator.zipKeyed(allUndefined, {mode: 'longest', padding})));

  const allNonEnumerable = {};
  Object.defineProperty(allNonEnumerable, 'a', {value: [1], enumerable: false});
  Object.defineProperty(
      allNonEnumerable, Symbol('n'), {value: [2], enumerable: false});
  assertArrayEquals(
      [],
      Array.from(
          Iterator.zipKeyed(allNonEnumerable, {mode: 'longest', padding})));
  assertArrayEquals([], paddingReads);
})();

(function TestKeyCompactionPartialWithMidLoopMutations() {
  const symKept = Symbol('kept');
  const symUndef = Symbol('undef');
  const iterables = {};
  Object.defineProperty(
      iterables, 'nonEnum',
      {value: [0], enumerable: false, configurable: true});
  iterables.undefFirst = undefined;
  Object.defineProperty(iterables, 'trigger', {
    enumerable: true,
    configurable: true,
    get() {
      delete iterables.deletedMidLoop;
      Object.defineProperty(iterables, 'hiddenMidLoop', {enumerable: false});
      return [10];
    },
  });
  iterables.deletedMidLoop = [20];
  Object.defineProperty(iterables, 'hiddenMidLoop', {
    value: [30],
    enumerable: true,
    configurable: true,
  });
  iterables.keptSecond = [40, 41];
  iterables[symUndef] = undefined;
  iterables[symKept] = [50];

  const paddingReads = [];
  const padding = new Proxy(
      {
        nonEnum: 'p0',
        undefFirst: 'p1',
        trigger: 'pTrigger',
        deletedMidLoop: 'pDel',
        hiddenMidLoop: 'pHid',
        keptSecond: 'pSecond',
        [symUndef]: 'pSymU',
        [symKept]: 'pSymK',
      },
      {
        get(target, prop, receiver) {
          paddingReads.push(prop);
          return Reflect.get(target, prop, receiver);
        },
      },
  );

  const results =
      Array.from(Iterator.zipKeyed(iterables, {mode: 'longest', padding}));
  assertArrayEquals(['trigger', 'keptSecond', symKept], paddingReads);
  assertEquals(2, results.length);
  for (const res of results) {
    assertEquals(null, Object.getPrototypeOf(res));
    assertArrayEquals(['trigger', 'keptSecond', symKept], Reflect.ownKeys(res));
  }
  assertEquals(10, results[0].trigger);
  assertEquals(40, results[0].keptSecond);
  assertEquals(50, results[0][symKept]);
  assertEquals('pTrigger', results[1].trigger);
  assertEquals(41, results[1].keptSecond);
  assertEquals('pSymK', results[1][symKept]);
})();

(function TestKeyCompactionThrowsClosesOpenedIterators() {
  let closed = false;
  const iter = {
    next() {
      return {value: 1, done: false};
    },
    return () {
      closed = true;
      return {value: undefined, done: true};
    },
  };
  Object.setPrototypeOf(iter, Iterator.prototype);

  assertThrows(
      () => Iterator.zipKeyed({skip: undefined, kept: iter, bad: 123}),
      TypeError);
  assertTrue(closed);
})();
