// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

// Flags: --expose-gc --expose-externalize-string

Error.prepareStackTrace = () => createExternalizableString('abc');

const realm = Realm.create();
const DetachedFinalizationRegistry = Realm.eval(realm, 'FinalizationRegistry');
Realm.dispose(realm);

const registry = new DetachedFinalizationRegistry(() => {
  throw new Error('cleanup error');
});

(() => {
  registry.register({});
})();

(async () => {
  await gc();
})();
