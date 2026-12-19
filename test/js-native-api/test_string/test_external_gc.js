'use strict';
// Flags: --expose-gc
// Regression test for https://github.com/nodejs/node/issues/67370.
// V8 can dispose of external strings on a GC worker thread. The finalizers
// must still run on the JS thread.
const common = require('../../common');
const { gcUntil } = require('../../common/gc');

const test_string = require(`./build/${common.buildType}/test_string`);

// Whether V8 clears the external string table on a worker or on the main
// thread varies by GC, so spread the strings over several GCs.
const kRounds = 10;
const kPerRound = 20;
for (let round = 0; round < kRounds; round++) {
  for (let i = 0; i < kPerRound; i++) {
    test_string.CreateExternalLatin1(1 << 20);
  }
  global.gc();
}

// GetExternalFinalizeCount() counts only the finalizers run on the JS thread.
gcUntil('external string finalizers',
        () => test_string.GetExternalFinalizeCount() === kRounds * kPerRound)
  .then(common.mustCall());
