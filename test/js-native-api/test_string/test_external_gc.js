'use strict';
// Flags: --expose-gc
// Regression test for https://github.com/nodejs/node/issues/67370.
// V8 can dispose of external strings on a GC worker thread. The finalizers
// must still run on the JS thread.
const common = require('../../common');
const { gcUntil } = require('../../common/gc');

const test_string = require(`./build/${common.buildType}/test_string`);

const kCount = 20;
for (let i = 0; i < kCount; i++) {
  test_string.CreateExternalLatin1(1 << 20);
}

gcUntil('external string finalizers',
        () => test_string.GetExternalFinalizeCount() === kCount)
  .then(common.mustCall());
