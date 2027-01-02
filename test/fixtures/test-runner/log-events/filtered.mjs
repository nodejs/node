// Suites named "kept..." or "parent of a match" survive every filter used by
// test-runner-log-filtered.mjs, and suites named "filtered..." are removed by
// it, unless they have an error.
import { before, describe, getTestContext, it } from 'node:test';
import { setImmediate } from 'node:timers/promises';

// With --test-isolation=none, the `only` option filters even without
// --test-only, so it is only set for that case.
const only = process.execArgv.includes('--test-only') || undefined;

describe('filtered', { tags: ['other'] }, (s) => {
  s.log('from the suite context');
  getTestContext().log('from getTestContext()');
  it('child', () => {});
});

describe('kept', { tags: ['x'], only }, (s) => {
  s.log('first', { attempt: 1 });
  getTestContext().log('second');
  before(() => s.log('from a before hook'));

  describe('kept inner', (inner) => {
    inner.log('nested');
    it('child', (t) => t.log('from a test'));
  });

  describe('kept nested async', async (nested) => {
    nested.log('before await');
    await setImmediate();
  });
});

describe('parent of a match', (s) => {
  s.log('kept because of its child');
  it('kept child', { tags: ['x'], only }, () => {});
});

describe('filtered parent', { tags: ['other'] }, () => {
  describe('filtered nested', (s) => {
    s.log('parent is filtered out');
    it('child', () => {});
  });
});

describe('kept async', { tags: ['x'], only }, async (s) => {
  s.log('before await');
  await setImmediate();
  s.log('after await');
  it('child', () => {});
});

describe('filtered async', { tags: ['other'] }, async (s) => {
  s.log('before await');
  await setImmediate();
  s.log('after await');
  it('child', () => {});
});

describe('filtered throws', { tags: ['other'] }, (s) => {
  s.log('before the error');
  throw new Error('boom');
});

describe('filtered async throws', { tags: ['other'] }, async (s) => {
  await setImmediate();
  s.log('before the error');
  throw new Error('boom');
});

// The inner suite is cancelled, and reported, without ever being started.
describe('kept with failing hook', { tags: ['x'], only }, () => {
  before(() => {
    throw new Error('boom');
  });

  describe('kept never started', (s) => {
    s.log('still reported');
    it('child', () => {});
  });
});
