'use strict';

require('../common');

const assert = require('node:assert');
const { spawnSyncAndExitWithoutError } = require('../common/child_process');
const { readFileSync } = require('node:fs');
const path = require('node:path');
const tmpdir = require('../common/tmpdir');

const compare = path.resolve(__dirname, '../../benchmark/compare.js');
const { formatMemoryAnalysis } = require(compare);

tmpdir.refresh();

const csv = tmpdir.resolve('compare.csv');
spawnSyncAndExitWithoutError(process.execPath, [
  compare,
  '--old', process.execPath,
  '--new', process.execPath,
  '--runs', '1',
  '--filter', 'buffer-compare-offset.js',
  '--set', 'method=offset',
  '--set', 'size=16',
  '--set', 'n=1',
  '--no-progress',
  '--analyze',
  '--csv', csv,
  'buffers',
], {
  encoding: 'utf8',
  timeout: 30_000,
}, {
  stderr: '',
  stdout(stdout) {
    assert.match(stdout, /confidence\s+improvement\s+accuracy/);
    assert.doesNotMatch(stdout, /"binary","filename"/);
  },
});

const lines = readFileSync(csv, 'utf8').trim().split('\n');
const filename = path.join('buffers', 'buffer-compare-offset.js');
assert.strictEqual(lines[0],
                   '"binary","filename","configuration","rate","time"');
assert.strictEqual(lines.length, 3);
assert(lines[1].startsWith(`"old","${filename}",`));
assert(lines[2].startsWith(`"new","${filename}",`));

// Test --memory flag with --analyze and --csv on an allocating benchmark
const memCsv = tmpdir.resolve('compare-memory.csv');
spawnSyncAndExitWithoutError(process.execPath, [
  compare,
  '--old', process.execPath,
  '--new', process.execPath,
  '--runs', '2',
  '--filter', 'buffer-creation.js',
  '--set', 'type=fast-alloc',
  '--set', 'len=1024',
  '--set', 'n=5000',
  '--no-progress',
  '--analyze',
  '--memory',
  '--csv', memCsv,
  'buffers',
], {
  encoding: 'utf8',
  timeout: 30_000,
}, {
  stderr: '',
  stdout(stdout) {
    assert.match(stdout, /confidence\s+improvement\s+accuracy/);
    assert.match(stdout, /--- Memory analysis ---/);
    assert.match(stdout, /old B\/op\s+new B\/op\s+change/);
    assert.match(stdout, /old maxRSS MB \(min\.\.max\)/);
  },
});

const expectedMemoryHeader =
  '"binary","filename","configuration","rate","time","bytes_per_op","max_rss_kb"';

const memLines = readFileSync(memCsv, 'utf8').trim().split('\n');
assert.strictEqual(memLines[0], expectedMemoryHeader);
assert.strictEqual(memLines.length, 5);
let sawPositiveAlloc = false;
for (let i = 1; i < memLines.length; i++) {
  const cols = memLines[i].split(',');
  const maxRssKB = Number(cols.at(-1));
  const bytesPerOp = Number(cols.at(-2));
  assert(Number.isFinite(bytesPerOp) && bytesPerOp >= 0);
  if (bytesPerOp > 0) sawPositiveAlloc = true;
  assert(Number.isFinite(maxRssKB) && maxRssKB >= 0);
}
assert(sawPositiveAlloc, 'expected positive B/op for buffer-creation');

// Test --memory without --analyze (CSV to stdout)
spawnSyncAndExitWithoutError(process.execPath, [
  compare,
  '--old', process.execPath,
  '--new', process.execPath,
  '--runs', '1',
  '--filter', 'buffer-compare-offset.js',
  '--set', 'method=offset',
  '--set', 'size=16',
  '--set', 'n=1',
  '--no-progress',
  '--memory',
  'buffers',
], {
  encoding: 'utf8',
  timeout: 30_000,
}, {
  stderr: '',
  stdout(stdout) {
    const outLines = stdout.trim().split('\n');
    assert.strictEqual(outLines[0], expectedMemoryHeader);
    assert.strictEqual(outLines.length, 3);
  },
});

// Test standalone NODE_BENCHMARK_MEMORY=1 formatting
spawnSyncAndExitWithoutError(process.execPath, [
  path.resolve(__dirname, '../../benchmark/buffers/buffer-creation.js'),
  'type=fast-alloc',
  'len=1024',
  'n=5000',
], {
  encoding: 'utf8',
  env: { ...process.env, NODE_BENCHMARK_MEMORY: '1' },
  timeout: 30_000,
}, {
  stderr: '',
  stdout(stdout) {
    assert.match(stdout, /\(\d+\.\d+ B\/op, maxRSS \d+\.\d+ MB\)/);
  },
});

// Unit-test pure memory analysis edge cases across all platforms
{
  const out = formatMemoryAnalysis(new Map([
    ['bench/a.js c="det"', {
      old: { bytesPerOp: [64, 64, 64], maxRssKB: [10240, 10240, 10240] },
      new: { bytesPerOp: [128, 128, 128], maxRssKB: [12288, 12288, 12288] },
    }],
    ['bench/a.js c="zero"', {
      old: { bytesPerOp: [0, 0, 0], maxRssKB: [10240, 10240, 10240] },
      new: { bytesPerOp: [32, 32, 32], maxRssKB: [10240, 10240, 10240] },
    }],
    ['bench/a.js c="same"', {
      old: { bytesPerOp: [64, 64, 64], maxRssKB: [10240, 10240, 10240] },
      new: { bytesPerOp: [64, 64, 64], maxRssKB: [10240, 10240, 10240] },
    }],
    ['bench/a.js c="overflow"', {
      old: { bytesPerOp: [Number.MAX_SAFE_INTEGER, 0], maxRssKB: [20480, 20480] },
      new: { bytesPerOp: [Number.MAX_SAFE_INTEGER, 1], maxRssKB: [20480, 20480] },
    }],
    ['bench/a.js c="one-run"', {
      old: { bytesPerOp: [64], maxRssKB: [10240] },
      new: { bytesPerOp: [128], maxRssKB: [10240] },
    }],
  ]));

  assert.match(out, /c="det"\s+\*\*\*\s+64\.0 B\s+128\.0 B\s+\+100\.00 %/);
  assert.match(out, /c="zero"\s+\*\*\*\s+0\.0 B\s+32\.0 B\s+\+Inf %\s+±0\.0 B/);
  assert.match(out, /c="same"\s+64\.0 B\s+64\.0 B\s+\+0\.00 %/);
  assert.match(out, /1 B\/op comparison was skipped because Welch's t-test requires at least 2 samples/);
  assert.match(out, /1 B\/op comparison was skipped because per-op allocation data was unavailable/);
  // Valid RSS data is still reported even when B/op histogram recording overflows
  assert.match(out, /c="overflow"\s+20\.0 \(20\.0\.\.20\.0\)\s+20\.0 \(20\.0\.\.20\.0\)\s+\+0\.00 %/);

  const emptyOut = formatMemoryAnalysis(new Map());
  assert.match(emptyOut, /No memory data was reported by the benchmarks\./);
}
