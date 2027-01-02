import { describe } from 'node:test';

describe('hanging', async (s) => {
  s.log('before hanging');
  process.stderr.write('ready\n');
  await new Promise(() => setInterval(() => {}, 1000));
});
