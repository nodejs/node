'use strict';

// This tests NODE_COMPILE_CACHE_PACKED=1: one pack file per entry point.

require('../common');
const { spawnSyncAndAssert } = require('../common/compile-cache');
const assert = require('assert');
const fixtures = require('../common/fixtures');
const tmpdir = require('../common/tmpdir');
const fs = require('fs');
const path = require('path');

function env(dir) {
  return {
    ...process.env,
    NODE_DEBUG_NATIVE: 'COMPILE_CACHE',
    NODE_COMPILE_CACHE: dir,
    NODE_COMPILE_CACHE_PACKED: '1',
  };
}

// The packs and the loose per-file entries in the cache subdirectory.
function cacheFiles(dir) {
  const sub = fs.readdirSync(dir);
  assert.strictEqual(sub.length, 1);
  const names = fs.readdirSync(path.join(dir, sub[0])).sort();
  return {
    packs: names.filter((n) => n.startsWith('pack-')).map((n) => path.join(dir, sub[0], n)),
    loose: names.filter((n) => !n.startsWith('pack-')),
  };
}

function packOf(dir, allowLoose = false) {
  const { packs, loose } = cacheFiles(dir);
  assert.strictEqual(packs.length, 1, packs.join());
  if (!allowLoose) {
    assert.deepStrictEqual(loose, []);
  }
  return packs[0];
}

function entryCount(pack) {
  return fs.readFileSync(pack).readUInt32LE(4);
}

{
  // First run writes one pack file; the second run reads from it and does not rewrite it.
  tmpdir.refresh();
  const dir = tmpdir.resolve('.compile_cache_dir');
  const script = fixtures.path('snapshot', 'typescript.js');

  spawnSyncAndAssert(process.execPath, [script], { env: env(dir), cwd: tmpdir.path }, {
    stderr(output) {
      assert.match(output, /looking up .*typescript\.js in pack\.\.\. not found/);
      assert.match(output, /wrote pack .*: \d+ entries/);
      return true;
    },
  });
  const pack = packOf(dir);
  const first = fs.readFileSync(pack);
  assert.strictEqual(first.readUInt32LE(0), 0x8adfdbb3);

  spawnSyncAndAssert(process.execPath, [script], { env: env(dir), cwd: tmpdir.path }, {
    stderr(output) {
      assert.match(output, /looking up .*typescript\.js in pack\.\.\. success/);
      assert.match(output, /cache for .*typescript\.js was accepted/);
      assert.match(output, /pack unchanged, not writing/);
      return true;
    },
  });
  assert.ok(fs.readFileSync(pack).equals(first), 'the second run must not rewrite the pack');

  // A truncated pack is ignored and rewritten.
  fs.writeFileSync(pack, first.subarray(0, first.length - 1));
  spawnSyncAndAssert(process.execPath, [script], { env: env(dir), cwd: tmpdir.path }, {
    stderr(output) {
      assert.match(output, /pack .* is truncated/);
      assert.match(output, /wrote pack/);
      return true;
    },
  });
  const rewritten = fs.readFileSync(pack);
  assert.strictEqual(rewritten.readUInt32LE(0), 0x8adfdbb3);
  assert.strictEqual(rewritten.readUInt32LE(4), first.readUInt32LE(4));
}

{
  // A parent and the child process it starts have their own packs, each with
  // the entries of its own program.
  tmpdir.refresh();
  const dir = tmpdir.resolve('.compile_cache_dir');
  fs.writeFileSync(tmpdir.resolve('a.js'), 'module.exports = function a() { return 1; };\n');
  fs.writeFileSync(tmpdir.resolve('b.js'), 'module.exports = function b() { return 2; };\n');
  fs.writeFileSync(tmpdir.resolve('child.js'), "require('./b');\n");
  fs.writeFileSync(tmpdir.resolve('parent.js'),
                   "require('./a');\n" +
                   "const { spawnSync } = require('child_process');\n" +
                   "const r = spawnSync(process.execPath, [require('path').join(__dirname, 'child.js')]," +
                   " { stdio: 'inherit' });\n" +
                   'process.exitCode = r.status;\n');

  spawnSyncAndAssert(process.execPath, ['parent.js'], { env: env(dir), cwd: tmpdir.path }, {
    stderr: /wrote pack/,
  });
  const { packs, loose } = cacheFiles(dir);
  assert.deepStrictEqual(loose, []);
  assert.deepStrictEqual(packs.map(entryCount), [2, 2]);
  spawnSyncAndAssert(process.execPath, ['parent.js'], { env: env(dir), cwd: tmpdir.path }, {
    stderr(output) {
      assert.match(output, /looking up .*a\.js in pack\.\.\. success/);
      assert.match(output, /looking up .*b\.js in pack\.\.\. success/);
      assert.match(output, /looking up .*parent\.js in pack\.\.\. success/);
      assert.match(output, /looking up .*child\.js in pack\.\.\. success/);
      assert.doesNotMatch(output, /wrote pack/);
      return true;
    },
  });

  // An edited module: its new cache goes to a loose file, the pack is kept,
  // and the next run reads the module from the loose file.
  fs.writeFileSync(tmpdir.resolve('b.js'), 'module.exports = function b() { return 3; };\n');
  spawnSyncAndAssert(process.execPath, ['parent.js'], { env: env(dir), cwd: tmpdir.path }, {
    stderr(output) {
      assert.match(output, /looking up .*b\.js in pack\.\.\. code size or hash mismatch/);
      assert.match(output, /1 changed and 0 loose entries, writing loose/);
      assert.match(output, /writing cache for .*b\.js.*success/);
      assert.doesNotMatch(output, /wrote pack/);
      return true;
    },
  });
  spawnSyncAndAssert(process.execPath, ['parent.js'], { env: env(dir), cwd: tmpdir.path }, {
    stderr(output) {
      assert.match(output, /reading cache from .*for CommonJS .*b\.js\.\.\..*success/);
      assert.match(output, /looking up .*a\.js in pack\.\.\. success/);
      assert.doesNotMatch(output, /wrote pack|writing cache for/);
      return true;
    },
  });
}

{
  // Many changed entries are folded into a new pack, and the loose files
  // read on the way are removed.
  tmpdir.refresh();
  const dir = tmpdir.resolve('.compile_cache_dir');
  const N = 20;
  const write = (v) => {
    for (let i = 0; i < N; i++) {
      fs.writeFileSync(tmpdir.resolve(`m${i}.js`), `module.exports = ${v} + ${i};\n`);
    }
  };
  fs.writeFileSync(tmpdir.resolve('main.js'),
                   `for (let i = 0; i < ${N}; i++) require('./m' + i);\n`);
  write(1);
  spawnSyncAndAssert(process.execPath, ['main.js'], { env: env(dir), cwd: tmpdir.path }, {
    stderr: /wrote pack .*: 21 entries/,
  });
  // One edited module: loose.
  fs.writeFileSync(tmpdir.resolve('m0.js'), 'module.exports = 100;\n');
  spawnSyncAndAssert(process.execPath, ['main.js'], { env: env(dir), cwd: tmpdir.path }, {
    stderr: /writing loose/,
  });
  packOf(dir, true);
  assert.strictEqual(cacheFiles(dir).loose.length, 1);
  // 16 more edited (m1..m16) + m0 read from its loose file >= 16: fold, and
  // m0's loose file is removed.
  for (let i = 1; i <= 16; i++) {
    fs.writeFileSync(tmpdir.resolve(`m${i}.js`), `module.exports = 2 + ${i};\n`);
  }
  spawnSyncAndAssert(process.execPath, ['main.js'], { env: env(dir), cwd: tmpdir.path }, {
    stderr: /wrote pack .*: 21 entries/,
  });
  packOf(dir);
  spawnSyncAndAssert(process.execPath, ['main.js'], { env: env(dir), cwd: tmpdir.path }, {
    stderr(output) {
      assert.match(output, /looking up .*m0\.js in pack\.\.\. success/);
      assert.match(output, /pack unchanged, not writing/);
      return true;
    },
  });
}

{
  // `node -e` scripts share one cache key: alternating two of them must not
  // rewrite the pack on every run.
  tmpdir.refresh();
  const dir = tmpdir.resolve('.compile_cache_dir');
  const script = fixtures.path('snapshot', 'typescript.js');
  const evalA = `require(${JSON.stringify(script)})`;
  for (const code of [evalA, '0', evalA, '0']) {
    spawnSyncAndAssert(process.execPath, ['-e', code], { env: env(dir), cwd: tmpdir.path }, {});
  }
  for (const code of [evalA, '0']) {
    spawnSyncAndAssert(process.execPath, ['-e', code], { env: env(dir), cwd: tmpdir.path }, {
      stderr(output) {
        assert.doesNotMatch(output, /wrote pack/);
        return true;
      },
    });
  }
}

{
  // A read-only cache reads the pack and does not write to it.
  tmpdir.refresh();
  const dir = tmpdir.resolve('.compile_cache_dir');
  const script = fixtures.path('snapshot', 'typescript.js');
  spawnSyncAndAssert(process.execPath, [script], { env: env(dir), cwd: tmpdir.path }, {
    stderr: /wrote pack/,
  });
  const pack = packOf(dir);
  const before = fs.readFileSync(pack);
  const readOnlyEnv = { ...env(dir), NODE_COMPILE_CACHE_READONLY: '1' };
  spawnSyncAndAssert(process.execPath, [script], { env: readOnlyEnv, cwd: tmpdir.path }, {
    stderr(output) {
      assert.match(output, /looking up .*typescript\.js in pack\.\.\. success/);
      assert.match(output, /read-only, skipping persistence/);
      return true;
    },
  });
  packOf(dir);
  assert.ok(fs.readFileSync(pack).equals(before));
}

{
  // Without the variable, the per-file layout is unchanged.
  tmpdir.refresh();
  const dir = tmpdir.resolve('.compile_cache_dir');
  const e = env(dir);
  delete e.NODE_COMPILE_CACHE_PACKED;
  spawnSyncAndAssert(process.execPath, [fixtures.path('snapshot', 'typescript.js')],
                     { env: e, cwd: tmpdir.path }, { stderr: /writing cache for .*typescript\.js.*success/ });
  assert.deepStrictEqual(cacheFiles(dir).packs, []);
}

{
  // A program reads only its own pack, not those of other programs sharing
  // the cache directory.
  tmpdir.refresh();
  const dir = tmpdir.resolve('.compile_cache_dir');
  for (let i = 0; i < 20; i++) {
    fs.writeFileSync(tmpdir.resolve(`big${i}.js`), `module.exports = ${i};\n`);
  }
  fs.writeFileSync(tmpdir.resolve('big.js'), "for (let i = 0; i < 20; i++) require('./big' + i);\n");
  fs.writeFileSync(tmpdir.resolve('small-dep.js'), 'module.exports = 0;\n');
  fs.writeFileSync(tmpdir.resolve('small.js'), "require('./small-dep');\n");
  for (const main of ['big.js', 'small.js']) {
    spawnSyncAndAssert(process.execPath, [main], { env: env(dir), cwd: tmpdir.path }, {
      stderr: /wrote pack/,
    });
  }
  assert.deepStrictEqual(cacheFiles(dir).packs.map(entryCount).sort((a, b) => a - b), [2, 21]);
  spawnSyncAndAssert(process.execPath, ['small.js'], { env: env(dir), cwd: tmpdir.path }, {
    stderr(output) {
      assert.match(output, /read pack .*: 2 entries/);
      assert.doesNotMatch(output, /read pack .*: 21 entries/);
      assert.match(output, /pack unchanged, not writing/);
      return true;
    },
  });
}

{
  // Worker threads keep one file per module: each worker has its own handler
  // and would otherwise hold its own copy of the pack.
  tmpdir.refresh();
  const dir = tmpdir.resolve('.compile_cache_dir');
  for (let i = 0; i < 20; i++) {
    fs.writeFileSync(tmpdir.resolve(`w${i}.js`), `module.exports = ${i};\n`);
  }
  fs.writeFileSync(tmpdir.resolve('worker.js'), "for (let i = 0; i < 20; i++) require('./w' + i);\n");
  fs.writeFileSync(tmpdir.resolve('main.js'),
                   "const { Worker } = require('worker_threads');\n" +
                   "new Worker(require('path').join(__dirname, 'worker.js'));\n");
  spawnSyncAndAssert(process.execPath, ['main.js'], { env: env(dir), cwd: tmpdir.path }, {
    stderr: /not using the packed layout in a worker/,
  });
  const { packs, loose } = cacheFiles(dir);
  assert.deepStrictEqual(packs.map(entryCount), [1]);
  assert.strictEqual(loose.length, 21);
}

{
  // When the pack cannot be replaced (here a directory is in the way; on
  // Windows, another process having it open does the same), the changed
  // entries are written as loose files instead of being dropped.
  tmpdir.refresh();
  const dir = tmpdir.resolve('.compile_cache_dir');
  for (let i = 0; i < 20; i++) {
    fs.writeFileSync(tmpdir.resolve(`r${i}.js`), `module.exports = ${i};\n`);
  }
  fs.writeFileSync(tmpdir.resolve('main.js'), "for (let i = 0; i < 20; i++) require('./r' + i);\n");
  spawnSyncAndAssert(process.execPath, ['main.js'], { env: env(dir), cwd: tmpdir.path }, {
    stderr: /wrote pack .*: 21 entries/,
  });
  const pack = packOf(dir);
  fs.rmSync(pack);
  fs.mkdirSync(pack);
  spawnSyncAndAssert(process.execPath, ['main.js'], { env: env(dir), cwd: tmpdir.path }, {
    stderr(output) {
      assert.match(output, /renaming pack failed: .*, writing loose/);
      assert.match(output, /writing cache for .*r19\.js.*success/);
      return true;
    },
  });
  assert.strictEqual(cacheFiles(dir).loose.length, 21);
  spawnSyncAndAssert(process.execPath, ['main.js'], { env: env(dir), cwd: tmpdir.path }, {
    stderr(output) {
      assert.match(output, /reading cache from .*for CommonJS .*r19\.js\.\.\..*success/);
      assert.doesNotMatch(output, /was (rejected|not initialized)/);
      return true;
    },
  });
}
{
  // module.enableCompileCache({ packed }) turns the layout on without the
  // variable, and `packed: false` turns it off even with the variable set.
  tmpdir.refresh();
  for (let i = 0; i < 20; i++) {
    fs.writeFileSync(tmpdir.resolve(`p${i}.js`), `module.exports = ${i};\n`);
  }
  fs.writeFileSync(tmpdir.resolve('api.js'),
                   "const { enableCompileCache } = require('module');\n" +
                   'const { status } = enableCompileCache(' +
                   "{ directory: process.argv[2], packed: process.argv[3] === 'true' });\n" +
                   'if (status !== require("module").constants.compileCacheStatus.ENABLED) {\n' +
                   "  throw new Error('status ' + status);\n" +
                   '}\n' +
                   "for (let i = 0; i < 20; i++) require('./p' + i);\n");
  const apiEnv = { ...process.env, NODE_DEBUG_NATIVE: 'COMPILE_CACHE' };
  delete apiEnv.NODE_COMPILE_CACHE;
  delete apiEnv.NODE_COMPILE_CACHE_PACKED;

  const dir = tmpdir.resolve('.compile_cache_dir');
  spawnSyncAndAssert(process.execPath, ['api.js', dir, 'true'], { env: apiEnv, cwd: tmpdir.path }, {
    stderr: /wrote pack .*: 20 entries/,
  });
  assert.strictEqual(entryCount(packOf(dir)), 20);
  spawnSyncAndAssert(process.execPath, ['api.js', dir, 'true'], { env: apiEnv, cwd: tmpdir.path }, {
    stderr(output) {
      assert.match(output, /read pack .*: 20 entries/);
      assert.match(output, /pack unchanged, not writing/);
      return true;
    },
  });

  const offDir = tmpdir.resolve('.compile_cache_off');
  spawnSyncAndAssert(process.execPath, ['api.js', offDir, 'false'],
                     { env: { ...apiEnv, NODE_COMPILE_CACHE_PACKED: '1' }, cwd: tmpdir.path }, {
                       stderr: /writing cache for .*p19\.js.*success/,
                     });
  const { packs, loose } = cacheFiles(offDir);
  assert.deepStrictEqual(packs, []);
  assert.strictEqual(loose.length, 20);
}
{
  // After module.flushCompileCache() writes the pack, later lookups read the
  // new pack, so a module compiled after the flush goes loose instead of
  // rewriting the whole pack again at exit.
  tmpdir.refresh();
  const dir = tmpdir.resolve('.compile_cache_dir');
  for (let i = 0; i < 20; i++) {
    fs.writeFileSync(tmpdir.resolve(`f${i}.js`), `module.exports = ${i};\n`);
  }
  fs.writeFileSync(tmpdir.resolve('late.js'), 'module.exports = 0;\n');
  fs.writeFileSync(tmpdir.resolve('main.js'),
                   "for (let i = 0; i < 20; i++) require('./f' + i);\n" +
                   "require('module').flushCompileCache();\n" +
                   "require('./late');\n");
  spawnSyncAndAssert(process.execPath, ['main.js'], { env: env(dir), cwd: tmpdir.path }, {
    stderr(output) {
      assert.match(output, /wrote pack .*: 21 entries/);
      assert.match(output, /read pack .*: 21 entries/);
      assert.match(output, /1 changed and 0 loose entries, writing loose/);
      assert.doesNotMatch(output, /wrote pack .*: 22 entries/);
      return true;
    },
  });
  assert.strictEqual(entryCount(packOf(dir, true)), 21);
  assert.strictEqual(cacheFiles(dir).loose.length, 1);
}
{
  // Two runs of the same program that write its pack at the same time. The
  // last rename wins, so one run's new entries may be lost, but the pack is
  // never corrupted, and every entry is cached after one more run of each.
  tmpdir.refresh();
  const dir = tmpdir.resolve('.compile_cache_dir');
  const N = 100;
  for (const set of ['a', 'b']) {
    for (let i = 0; i < N; i++) {
      fs.writeFileSync(tmpdir.resolve(`${set}${i}.js`),
                       `module.exports = function ${set}${i}() { return '${'x'.repeat(200)}'; };\n`);
    }
  }
  fs.writeFileSync(tmpdir.resolve('main.js'),
                   `for (let i = 0; i < ${N}; i++) require('./' + process.argv[2] + i);\n`);
  fs.writeFileSync(tmpdir.resolve('race.js'),
                   "const { spawn } = require('child_process');\n" +
                   "const main = require('path').join(__dirname, 'main.js');\n" +
                   "for (const set of ['a', 'b']) {\n" +
                   "  spawn(process.execPath, [main, set], { stdio: 'inherit' })\n" +
                   "    .on('exit', (code) => { if (code !== 0) process.exitCode = 1; });\n" +
                   '}\n');
  spawnSyncAndAssert(process.execPath, ['race.js'], { env: env(dir), cwd: tmpdir.path }, {
    stderr: /wrote pack/,
  });
  // The pack of main.js is valid (race.js has its own).
  for (const pack of cacheFiles(dir).packs) {
    const buf = fs.readFileSync(pack);
    assert.strictEqual(buf.readUInt32LE(0), 0x8adfdbb3);
  }
  for (const set of ['a', 'b']) {
    spawnSyncAndAssert(process.execPath, ['main.js', set], { env: env(dir), cwd: tmpdir.path }, {});
  }
  for (const set of ['a', 'b']) {
    spawnSyncAndAssert(process.execPath, ['main.js', set], { env: env(dir), cwd: tmpdir.path }, {
      stderr(output) {
        assert.match(output, /pack unchanged, not writing/);
        assert.doesNotMatch(output, /was (rejected|not initialized)|wrote pack|writing cache for/);
        return true;
      },
    });
  }
}
