'use strict';
// Checks that repeated executions share snapshot keys, and that snapshot
// update mode executes each test once.
const common = require('../common');
const tmpdir = require('../common/tmpdir');
const fixtures = require('../common/fixtures');
const assert = require('node:assert');
const { mkdirSync, readFileSync, writeFileSync } = require('node:fs');
const { describe, it } = require('node:test');

tmpdir.refresh();
let dirCount = 0;

function setup(source, transform = (s) => s) {
  const dir = tmpdir.resolve(`snap-${dirCount++}`);
  mkdirSync(dir);
  const file = `${dir}/test.js`;
  writeFileSync(file, transform(readFileSync(fixtures.path('test-runner', 'repeat', source), 'utf8')));
  return file;
}

async function runTest(file, args) {
  const result = await common.spawnPromisified(process.execPath, [
    '--test', '--test-reporter=tap', ...args, file,
  ]);
  const pass = Number(result.stdout.match(/^# pass (\d+)$/m)?.[1]);
  const fail = Number(result.stdout.match(/^# fail (\d+)$/m)?.[1]);
  return { ...result, pass, fail };
}

// Adds repeat options to every declaration in the snapshot fixture.
function addRepeat(source) {
  return source
    .replace("test('two values', (t)", "test('two values', { repeat: 3 }, (t)")
    .replace("suite('dupes', () =>", "suite('dupes', { repeat: 2 }, () =>")
    .replace("test('repeated parent', async (t)", "test('repeated parent', { repeat: 3 }, async (t)")
    .replace("await t.test('child', (ct)", "await t.test('child', { repeat: 2 }, (ct)");
}

describe('repeat with snapshots', () => {
  for (const isolation of ['process', 'none']) {
    it(`shares recorded snapshots across executions (isolation=${isolation})`, async () => {
      const file = setup('snapshots.js');
      let result = await runTest(file, ['--test-update-snapshots', `--test-isolation=${isolation}`]);
      assert.strictEqual(result.code, 0, result.stdout);
      const snapshot = readFileSync(`${file}.snapshot`, 'utf8');
      assert.match(snapshot, /exports\[`dupes > same 2`\] = `\n"B"\n`/);

      result = await runTest(file, ['--experimental-test-repeat=3', `--test-isolation=${isolation}`]);
      assert.strictEqual(result.code, 0, result.stdout);
      // 3 per test, plus one child under each of the 3 repeated parents.
      assert.strictEqual(result.pass, 3 + 6 + 3 + 3 + 3);
      assert.match(result.stdout, /ok \d+ - same \[3\/3\]/);
      assert.strictEqual(readFileSync(`${file}.snapshot`, 'utf8'), snapshot);
    });
  }

  it('executes once and keeps keys stable in update mode', async () => {
    const notice = /^# Test repetition is disabled while updating snapshots\. /gm;
    const plain = setup('snapshots.js');
    const plainResult = await runTest(plain, ['--test-update-snapshots']);
    assert.strictEqual(plainResult.stdout.match(notice), null);
    const expected = readFileSync(`${plain}.snapshot`, 'utf8');

    const repeated = setup('snapshots.js', addRepeat);
    let result = await runTest(repeated, ['--test-update-snapshots']);
    assert.strictEqual(result.code, 0, result.stdout);
    assert.doesNotMatch(result.stdout, /\[\d+\/\d+\]/);
    // Reported once, even though several declarations were reduced to 1.
    assert.strictEqual(result.stdout.match(notice).length, 1);
    assert.strictEqual(readFileSync(`${repeated}.snapshot`, 'utf8'), expected);

    // Without update mode, the configured repetitions run again.
    result = await runTest(repeated, []);
    assert.strictEqual(result.code, 0, result.stdout);
    assert.match(result.stdout, /ok \d+ - two values \[3\/3\]/);
    assert.match(result.stdout, /ok \d+ - child \[2\/2\]/);
    assert.strictEqual(result.pass, 3 + 4 + 3 + 6 + 1);
  });

  it('validates repeat options in update mode', async () => {
    const file = setup('snapshots.js', (source) => {
      return source.replace("test('two values', (t)", "test('two values', { repeat: 0 }, (t)");
    });
    const result = await runTest(file, ['--test-update-snapshots']);
    assert.strictEqual(result.code, 1);
    assert.match(result.stdout, /The value of "options\.repeat" is out of range/);
  });

  it('keys snapshots by name when declaration order changes', async () => {
    const file = setup('snapshots-order.js');
    let result = await runTest(file, ['--test-update-snapshots']);
    assert.strictEqual(result.code, 0, result.stdout);
    // The second execution declares the children in the opposite order.
    result = await runTest(file, ['--experimental-test-repeat=2']);
    assert.strictEqual(result.code, 0, result.stdout);
    assert.strictEqual(result.pass, 6);
  });

  it('fails only the executions that differ', async () => {
    const file = setup('snapshots-unstable.js');
    await runTest(file, ['--test-update-snapshots']);
    const result = await runTest(file, ['--experimental-test-repeat=3']);
    assert.strictEqual(result.code, 1);
    assert.strictEqual(result.fail, 2);
    assert.strictEqual(result.pass, 4);
    assert.match(result.stdout, /not ok \d+ - differs once \[2\/3\]/);
    assert.match(result.stdout, /not ok \d+ - extra assertion \[2\/3\]/);
    // TAP escapes the quotes when the snapshot path also contains quotes.
    assert.match(result.stdout, /Snapshot \\?'extra assertion 2\\?' not found/);
  });
});
