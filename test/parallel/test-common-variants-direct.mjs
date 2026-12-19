import * as common from '../common/index.mjs';

// This test verifies that test/common/index.js parses `// Variant:` lines
// and runs each variant when a test is invoked directly with `node`.

import assert from 'node:assert';
import { execFile } from 'node:child_process';
import { fileURLToPath } from 'node:url';

const variantTest = fileURLToPath(
  new URL('./test-common-variants.mjs', import.meta.url),
);

const cleanEnv = { ...process.env };
delete cleanEnv.NODE_SKIP_FLAG_CHECK;
delete cleanEnv.NODE_SKIP_VARIANT_CHECK;
delete cleanEnv.NODE_TEST_VARIANT_MODE;
delete cleanEnv.NODE_TEST_VARIANT_EXTRA;
delete cleanEnv.TEST_COMMON_VARIANTS_FAIL_MODE;

// 1. Direct `node` run without NODE_SKIP_VARIANT_CHECK runs all variants.
execFile(
  process.execPath,
  [variantTest],
  { env: cleanEnv },
  common.mustSucceed((stdout) => {
    assert.match(stdout, /Running test variant: MODE=a EXTRA=1/);
    assert.match(stdout, /Running test variant: MODE=b EXTRA=2/);
  }),
);

// 2. Direct `node` run propagates non-zero exit when a variant fails.
execFile(
  process.execPath,
  [variantTest],
  { env: { ...cleanEnv, TEST_COMMON_VARIANTS_FAIL_MODE: 'b' } },
  common.mustCall((err, stdout) => {
    assert.ok(err);
    assert.notStrictEqual(err.code, 0);
    assert.match(stdout, /Running test variant: MODE=a EXTRA=1/);
    assert.match(stdout, /Running test variant: MODE=b EXTRA=2/);
  }),
);

// 3. NODE_SKIP_VARIANT_CHECK=true bypasses variant re-spawning.
execFile(
  process.execPath,
  [variantTest],
  {
    env: {
      ...cleanEnv,
      NODE_SKIP_VARIANT_CHECK: 'true',
      NODE_TEST_VARIANT_MODE: 'a',
      NODE_TEST_VARIANT_EXTRA: '1',
    },
  },
  common.mustSucceed((stdout) => {
    assert.strictEqual(stdout, '');
  }),
);
