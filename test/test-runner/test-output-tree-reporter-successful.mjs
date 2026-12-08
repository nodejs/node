// Test that the output of test-runner/output/tree_reporter_successful.js matches
// test-runner/output/tree_reporter_successful.snapshot
import '../common/index.mjs';
import * as fixtures from '../common/fixtures.mjs';
import { spawnAndAssert, specTransform, ensureCwdIsProjectRoot } from '../common/assertSnapshot.js';

// The duration of the execution is not covered by the default transform.
function transform(str) {
  return specTransform(str.replaceAll(/after [0-9.]+ seconds?/g, 'after * seconds'));
}

ensureCwdIsProjectRoot();
await spawnAndAssert(
  fixtures.path('test-runner/output/tree_reporter_successful.js'),
  transform,
);
