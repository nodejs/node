// Variant: MODE=a EXTRA=1
// Variant: MODE=b EXTRA=2
import '../common/index.mjs';

// This test verifies that `// Variant:` lines are parsed and passed
// as NODE_TEST_VARIANT_* environment variables.

import assert from 'node:assert';

const mode = process.env.NODE_TEST_VARIANT_MODE;
const extra = process.env.NODE_TEST_VARIANT_EXTRA;

if (process.env.TEST_COMMON_VARIANTS_FAIL_MODE === mode) {
  assert.fail(`intentional failure for variant ${mode}`);
}

if (mode === 'a') {
  assert.strictEqual(extra, '1');
} else if (mode === 'b') {
  assert.strictEqual(extra, '2');
} else {
  assert.fail(`unexpected NODE_TEST_VARIANT_MODE: ${mode}`);
}
