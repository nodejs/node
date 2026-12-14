// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

(function SuperConstructorLookupBeforeArguments() {
  class Base {}
  class Derived extends Base {
    constructor() {
      super(Object.setPrototypeOf(Derived, null));
    }
  }

  assertInstanceof(new Derived(), Base);
})();

(function SuperConstructorLookupBeforeFinalSpread() {
  class Base {}
  class Derived extends Base {
    constructor(iterable) {
      super(...iterable);
    }
  }
  const iterable = {
    [Symbol.iterator]() {
      Object.setPrototypeOf(Derived, null);
      return [][Symbol.iterator]();
    }
  };

  assertInstanceof(new Derived(iterable), Base);
})();

(function SuperConstructorLookupBeforeNonFinalSpread() {
  class Base {}
  class Derived extends Base {
    constructor(iterable) {
      super(...iterable, 0);
    }
  }
  const iterable = {
    [Symbol.iterator]() {
      Object.setPrototypeOf(Derived, null);
      return [][Symbol.iterator]();
    }
  };

  assertInstanceof(new Derived(iterable), Base);
})();

(function ConstructorCheckAfterArguments() {
  class TestError extends Error {}
  class Base {}
  class Derived extends Base {
    constructor() {
      super((() => { throw new TestError(); })());
    }
  }
  Object.setPrototypeOf(Derived, null);

  assertThrows(() => new Derived(), TestError);
})();
