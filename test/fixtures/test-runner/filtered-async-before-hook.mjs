import * as common from '../../common/index.mjs';
import { after, before, test } from 'node:test';
import { setTimeout } from 'node:timers/promises';

let beforeDone = false;

before(common.mustCall(async () => {
  await setTimeout(100);
  beforeDone = true;
}));

after(common.mustCall(() => {
  console.log(`before finished: ${beforeDone}`);
}));

test('a test that the name pattern filters out', () => {});
