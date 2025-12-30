import '../common/index.mjs';
import assert from 'node:assert';
import { Buffer } from 'node:buffer';

const input = Buffer.from([3, 1, 2]);

{
  const output = input.toReversed();
  assert.deepStrictEqual(output, Buffer.from([2, 1, 3]));
  assert.notStrictEqual(output, input);
}

{
  const output = input.toSorted();
  assert.deepStrictEqual(output, Buffer.from([1, 2, 3]));
  assert.notStrictEqual(output, input);
}

{
  const output = input.with(1, 9);
  assert.deepStrictEqual(output, Buffer.from([3, 9, 2]));
  assert.notStrictEqual(output, input);
}

assert.deepStrictEqual(input, Buffer.from([3, 1, 2]));
