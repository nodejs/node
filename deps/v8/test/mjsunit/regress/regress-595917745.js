// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

(function TestEmptySpreadIgnoresArrayPrototype() {
  const secret = 42;
  Array.prototype[0] = 'secret';
  try {
    assertEquals(undefined, eval(...[]));
  } finally {
    delete Array.prototype[0];
  }
})();

(function TestMultipleEmptySpreadsIgnoreObjectPrototype() {
  const secret = 99;
  Object.prototype[0] = 'secret';
  try {
    assertEquals(undefined, eval(...[], ...[]));
  } finally {
    delete Object.prototype[0];
  }
})();

(function TestEmptySpreadDoesNotInvokePrototypeGetter() {
  const observed = {getterCalled: false};
  Object.defineProperty(Array.prototype, 0, {
    configurable: true,
    get() {
      observed.getterCalled = true;
      return '1 + 1';
    },
  });
  try {
    assertEquals(undefined, eval(...[]));
    assertFalse(observed.getterCalled);
  } finally {
    delete Array.prototype[0];
  }
})();

(function TestShadowedEvalDoesNotLeakArgsArray() {
  const observed = {getterCalled: false, leakedThis: null};
  Object.defineProperty(Array.prototype, 0, {
    configurable: true,
    get() {
      observed.getterCalled = true;
      observed.leakedThis = this;
      Object.defineProperty(this, 0, {
        value: 'injected',
        writable: true,
        enumerable: true,
        configurable: true,
      });
      this.length = 1;
      return 'ignored';
    },
  });
  try {
    const eval = (...args) => args;
    const result = eval(...[]);
    assertFalse(observed.getterCalled);
    assertEquals(null, observed.leakedThis);
    assertEquals([], result);
  } finally {
    delete Array.prototype[0];
  }
})();

(function TestNonCallableShadowedEvalDoesNotInvokeGetter() {
  const observed = {getterCalled: false};
  Object.defineProperty(Array.prototype, 0, {
    configurable: true,
    get() {
      observed.getterCalled = true;
      return '1';
    },
  });
  try {
    const eval = 123;
    assertThrows(() => eval(...[]), TypeError);
    assertFalse(observed.getterCalled);
  } finally {
    delete Array.prototype[0];
  }
})();

(function TestNonEmptySpreadWithPollutedArrayPrototype() {
  const secret = 7;
  Array.prototype[0] = 'secret';
  try {
    assertEquals(7, eval(...[], 'secret'));
    assertEquals(undefined, eval(...[undefined]));
    assertEquals(7, eval('secret', ...[]));
  } finally {
    delete Array.prototype[0];
  }
})();

(function TestHoleySpreadInvokesPrototypeGetterOnce() {
  const secret = 13;
  const observed = {getterCalls: 0};
  Object.defineProperty(Array.prototype, 0, {
    configurable: true,
    get() {
      observed.getterCalls++;
      return 'secret';
    },
  });
  try {
    assertEquals(13, eval(...[,]));
    assertEquals(1, observed.getterCalls);
  } finally {
    delete Array.prototype[0];
  }
})();

(function TestEmptyCustomIterableIgnoresArrayPrototype() {
  const secret = 21;
  const empty = {
    [Symbol.iterator]() {
      return {
        next() {
          return {done: true};
        },
      };
    },
  };
  Array.prototype[0] = 'secret';
  try {
    assertEquals(undefined, eval(...empty));
  } finally {
    delete Array.prototype[0];
  }
})();
