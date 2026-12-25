// Flags: --disable-warning=ExperimentalWarning
'use strict';

// A trailing separator requires a path to name a directory. Resolving a
// mounted path drops the separator, so each operation must still enforce the
// requirement, as a real file system does. Each case states the outcome on a
// POSIX file system.

const common = require('../common');
const assert = require('assert');
const fs = require('fs');
const path = require('path');
const vfs = require('node:vfs');
const { test } = require('node:test');

const targets = ['file', 'dir', 'missing', 'lfile', 'ldir', 'ldang'];

// The outcome of each operation on `<target>/`, in the order of `targets`:
// 'ok', 'ok:<result>', or the error code. null: not covered here.
const cases = [
  ['stat', 'ENOTDIR', 'ok', 'ENOENT', 'ENOTDIR', 'ok', 'ENOENT'],
  // The separator resolves a final link: lstat() reports the directory.
  ['lstat', 'ENOTDIR', 'ok:true', 'ENOENT', 'ENOTDIR', 'ok:true', 'ENOENT'],
  ['access', 'ENOTDIR', 'ok', 'ENOENT', 'ENOTDIR', 'ok', 'ENOENT'],
  ['exists', 'ok:false', 'ok:true', 'ok:false', 'ok:false', 'ok:true', 'ok:false'],
  ['readFile', 'ENOTDIR', 'EISDIR', 'ENOENT', 'ENOTDIR', 'EISDIR', 'ENOENT'],
  ['readdir', 'ENOTDIR', 'ok', 'ENOENT', 'ENOTDIR', 'ok', 'ENOENT'],
  ['openR', 'ENOTDIR', null, 'ENOENT', 'ENOTDIR', null, 'ENOENT'],
  ['openRplus', 'ENOTDIR', 'EISDIR', 'ENOENT', 'ENOTDIR', 'EISDIR', 'ENOENT'],
  // Creating a file at a path that must name a directory always fails.
  ['openW', 'EISDIR', 'EISDIR', 'EISDIR', 'EISDIR', 'EISDIR', 'EISDIR'],
  ['writeFile', 'EISDIR', 'EISDIR', 'EISDIR', 'EISDIR', 'EISDIR', 'EISDIR'],
  ['appendFile', 'EISDIR', 'EISDIR', 'EISDIR', 'EISDIR', 'EISDIR', 'EISDIR'],
  ['truncate', 'ENOTDIR', 'EISDIR', 'ENOENT', 'ENOTDIR', 'EISDIR', 'ENOENT'],
  // The entry itself must be a directory, even a link to one is not.
  ['unlink', 'ENOTDIR', 'EISDIR', 'ENOENT', 'ENOTDIR', 'ENOTDIR', 'ENOTDIR'],
  ['rmdir', 'ENOTDIR', 'ENOTEMPTY', 'ENOENT', 'ENOTDIR', 'ENOTDIR', 'ENOTDIR'],
  ['mkdir', 'EEXIST', 'EEXIST', 'ok', 'EEXIST', 'EEXIST', null],
  // On a real file system, rmSync() empties the directory a link names before
  // it fails, and fs.promises.rm() reports success. Neither is followed here:
  // both refuse the link and remove nothing.
  ['rm', 'ENOTDIR', 'ok', 'ENOENT', 'ENOTDIR', 'ENOTDIR', 'ENOENT'],
  ['readlink', 'ENOTDIR', 'EINVAL', 'ENOENT', 'ENOTDIR', 'EINVAL', 'ENOENT'],
  ['chmod', 'ENOTDIR', 'ok', 'ENOENT', 'ENOTDIR', 'ok', 'ENOENT'],
  ['utimes', 'ENOTDIR', 'ok', 'ENOENT', 'ENOTDIR', 'ok', 'ENOENT'],
  ['renameFrom', 'ENOTDIR', 'ok', 'ENOENT', 'ENOTDIR', 'ENOTDIR', 'ENOTDIR'],
  // Renaming a file to a path that must name a directory always fails.
  ['renameFileTo', 'ENOTDIR', 'ENOTDIR', 'ENOTDIR', 'ENOTDIR', 'ENOTDIR', 'ENOTDIR'],
  ['renameDirTo', 'ENOTDIR', 'ok', 'ok', 'ENOTDIR', 'ENOTDIR', 'ENOTDIR'],
  ['copyFrom', 'ENOTDIR', 'EISDIR', 'ENOENT', 'ENOTDIR', 'EISDIR', 'ENOENT'],
  ['copyTo', 'EISDIR', 'EISDIR', 'EISDIR', 'EISDIR', 'EISDIR', 'EISDIR'],
  ['linkFrom', 'ENOTDIR', null, 'ENOENT', 'ENOTDIR', null, 'ENOENT'],
  ['linkTo', 'EEXIST', 'EEXIST', 'ENOENT', 'EEXIST', 'EEXIST', 'EEXIST'],
  ['symlinkTo', 'EEXIST', 'EEXIST', 'ENOENT', 'EEXIST', 'EEXIST', 'EEXIST'],
];

const fsp = fs.promises;
const ops = {
  stat: {
    sync: (r, p) => fs.statSync(p),
    promise: (r, p) => fsp.stat(p),
  },
  lstat: {
    sync: (r, p) => fs.lstatSync(p).isDirectory(),
    promise: async (r, p) => (await fsp.lstat(p)).isDirectory(),
  },
  access: {
    sync: (r, p) => fs.accessSync(p),
    promise: (r, p) => fsp.access(p),
  },
  exists: {
    sync: (r, p) => fs.existsSync(p),
  },
  readFile: {
    sync: (r, p) => fs.readFileSync(p),
    promise: (r, p) => fsp.readFile(p),
  },
  readdir: {
    sync: (r, p) => fs.readdirSync(p),
    promise: (r, p) => fsp.readdir(p),
  },
  openR: {
    sync: (r, p) => fs.closeSync(fs.openSync(p, 'r')),
    promise: async (r, p) => (await fsp.open(p, 'r')).close(),
  },
  openRplus: {
    sync: (r, p) => fs.closeSync(fs.openSync(p, 'r+')),
  },
  openW: {
    sync: (r, p) => fs.closeSync(fs.openSync(p, 'w')),
    promise: async (r, p) => (await fsp.open(p, 'w')).close(),
  },
  writeFile: {
    sync: (r, p) => fs.writeFileSync(p, 'z'),
    promise: (r, p) => fsp.writeFile(p, 'z'),
  },
  appendFile: {
    sync: (r, p) => fs.appendFileSync(p, 'z'),
    promise: (r, p) => fsp.appendFile(p, 'z'),
  },
  truncate: {
    sync: (r, p) => fs.truncateSync(p),
    promise: (r, p) => fsp.truncate(p),
  },
  unlink: {
    sync: (r, p) => fs.unlinkSync(p),
    promise: (r, p) => fsp.unlink(p),
  },
  rmdir: {
    sync: (r, p) => fs.rmdirSync(p),
    promise: (r, p) => fsp.rmdir(p),
  },
  mkdir: {
    sync: (r, p) => fs.mkdirSync(p),
    promise: (r, p) => fsp.mkdir(p),
  },
  rm: {
    sync: (r, p) => fs.rmSync(p, { recursive: true }),
    promise: (r, p) => fsp.rm(p, { recursive: true }),
  },
  readlink: {
    sync: (r, p) => fs.readlinkSync(p),
    promise: (r, p) => fsp.readlink(p),
  },
  chmod: {
    sync: (r, p) => fs.chmodSync(p, 0o755),
    promise: (r, p) => fsp.chmod(p, 0o755),
  },
  utimes: {
    sync: (r, p) => fs.utimesSync(p, 1, 1),
    promise: (r, p) => fsp.utimes(p, 1, 1),
  },
  renameFrom: {
    sync: (r, p) => fs.renameSync(p, path.join(r, 'moved')),
    promise: (r, p) => fsp.rename(p, path.join(r, 'moved')),
  },
  renameFileTo: {
    sync: (r, p) => fs.renameSync(path.join(r, 'file'), p),
    promise: (r, p) => fsp.rename(path.join(r, 'file'), p),
  },
  renameDirTo: {
    sync: (r, p) => fs.renameSync(path.join(r, 'dir'), p),
    promise: (r, p) => fsp.rename(path.join(r, 'dir'), p),
  },
  copyFrom: {
    sync: (r, p) => fs.copyFileSync(p, path.join(r, 'copy')),
    promise: (r, p) => fsp.copyFile(p, path.join(r, 'copy')),
  },
  copyTo: {
    sync: (r, p) => fs.copyFileSync(path.join(r, 'file'), p),
    promise: (r, p) => fsp.copyFile(path.join(r, 'file'), p),
  },
  linkFrom: {
    sync: (r, p) => fs.linkSync(p, path.join(r, 'hardlink')),
    promise: (r, p) => fsp.link(p, path.join(r, 'hardlink')),
  },
  linkTo: {
    sync: (r, p) => fs.linkSync(path.join(r, 'file'), p),
    promise: (r, p) => fsp.link(path.join(r, 'file'), p),
  },
  symlinkTo: {
    sync: (r, p) => fs.symlinkSync('file', p),
    promise: (r, p) => fsp.symlink('file', p),
  },
};

function populate(layer) {
  layer.writeFileSync('/file', 'x');
  layer.mkdirSync('/dir');
  layer.writeFileSync('/dir/in', 'y');
  layer.symlinkSync('file', '/lfile');
  layer.symlinkSync('dir', '/ldir');
  layer.symlinkSync('nope', '/ldang');
}

// Mounts a populated layer until the test `t` ends, and returns it.
function mount(t) {
  const layer = vfs.create();
  populate(layer);
  layer.mount();
  t.after(() => layer.unmount());
  return layer;
}

async function check(fn, expected, label) {
  let result;
  let error;
  try {
    result = await fn();
  } catch (err) {
    error = err;
  }
  if (expected === 'ok' || expected.startsWith('ok:')) {
    assert.strictEqual(error, undefined, `${label}: ${error}`);
    if (expected !== 'ok') {
      assert.strictEqual(String(result), expected.slice(3), label);
    }
  } else {
    assert.strictEqual(error?.code, expected, `${label}: ${error ?? result}`);
  }
}

for (const [name, ...outcomes] of cases) {
  for (const [api, run] of Object.entries(ops[name])) {
    for (let i = 0; i < targets.length; i++) {
      if (outcomes[i] === null) continue;
      test(`${api} ${name} on ${targets[i]}/`, async (t) => {
        const root = mount(t).mountPoint;
        const target = path.join(root, targets[i]) + '/';
        await check(() => run(root, target), outcomes[i], `${targets[i]}/`);
      });
    }
  }
}

test('refused operations leave the file system unchanged', async (t) => {
  const root = mount(t).mountPoint;
  const file = path.join(root, 'file');
  assert.throws(() => fs.writeFileSync(`${file}/`, 'z'), { code: 'EISDIR' });
  assert.throws(() => fs.unlinkSync(`${file}/`), { code: 'ENOTDIR' });
  assert.throws(() => fs.renameSync(`${file}/`, path.join(root, 'moved')),
                { code: 'ENOTDIR' });
  assert.throws(() => fs.rmSync(`${file}/`), { code: 'ENOTDIR' });
  assert.strictEqual(fs.readFileSync(file, 'utf8'), 'x');

  const ldir = path.join(root, 'ldir');
  for (const rm of [fs.rmSync, fsp.rm]) {
    await assert.rejects(async () => rm(`${ldir}/`, { recursive: true }),
                         { code: 'ENOTDIR' });
    assert(fs.lstatSync(ldir).isSymbolicLink());
    assert.strictEqual(fs.readFileSync(path.join(root, 'dir', 'in'), 'utf8'),
                       'y');
  }
});

test('creating a file reports a parent that is not a directory first', async (t) => {
  const root = mount(t).mountPoint;
  for (const [parent, code] of [['missing', 'ENOENT'], ['file', 'ENOTDIR']]) {
    const target = `${path.join(root, parent, 'x')}/`;
    assert.throws(() => fs.writeFileSync(target, 'z'), { code });
    assert.throws(() => fs.openSync(target, 'w'), { code });
    assert.throws(() => fs.copyFileSync(path.join(root, 'file'), target),
                  { code });
    await assert.rejects(fsp.appendFile(target, 'z'), { code });
  }
});

test('the open flag decides whether a file would be created', async (t) => {
  const root = mount(t).mountPoint;
  const file = path.join(root, 'file');
  const created = path.join(root, 'new');
  assert.throws(() => fs.readFileSync(`${created}/`, { flag: 'a+' }),
                { code: 'EISDIR' });
  await assert.rejects(fsp.readFile(`${created}/`, { flag: 'w+' }),
                       { code: 'EISDIR' });
  assert.strictEqual(fs.existsSync(created), false);
  assert.throws(() => fs.writeFileSync(`${file}/`, 'z', { flag: 'r+' }),
                { code: 'ENOTDIR' });
  assert.strictEqual(fs.readFileSync(file, 'utf8'), 'x');
});

test('errors and options treat the separator as for a real path', async (t) => {
  const layer = mount(t);
  const root = layer.mountPoint;
  const file = path.join(root, 'file');
  const missing = `${path.join(root, 'missing')}/`;
  // stat() treats ENOTDIR as no entry; lstat() does not.
  assert.strictEqual(fs.statSync(`${file}/`, { throwIfNoEntry: false }),
                     undefined);
  assert.throws(() => fs.lstatSync(`${file}/`, { throwIfNoEntry: false }),
                { code: 'ENOTDIR' });

  assert.throws(() => fs.statSync(missing),
                { code: 'ENOENT', syscall: 'stat', path: missing });
  assert.throws(() => fs.readFileSync(missing),
                { code: 'ENOENT', syscall: 'open', path: missing });

  fs.rmSync(missing, { force: true });
  await fsp.rm(missing, { force: true });
  const outside = `${path.join(common.isWindows ? 'C:\\' : '/', 'outside')}/`;
  layer.rmSync(outside, { force: true });
  await layer.promises.rm(outside, { force: true });
});

test('the separator is enforced on provider paths too', async () => {
  const layer = vfs.create();
  populate(layer);
  assert.throws(() => layer.statSync('/file/'), { code: 'ENOTDIR' });
  assert.throws(() => layer.readFileSync('/file/'), { code: 'ENOTDIR' });
  assert.throws(() => layer.writeFileSync('/file/', 'z'), { code: 'EISDIR' });
  assert.strictEqual(layer.existsSync('/file/'), false);
  assert.strictEqual(layer.statSync('/dir/').isDirectory(), true);
  layer.mkdirSync('/new/');
  assert.strictEqual(layer.statSync('/new').isDirectory(), true);
  await assert.rejects(layer.promises.stat('/file/'), { code: 'ENOTDIR' });
});

test('callback functions report the error through the callback', () => {
  const layer = vfs.create();
  populate(layer);
  for (const name of ['stat', 'lstat', 'readdir', 'readlink', 'access']) {
    layer[name]('/file/', common.mustCall((err) => {
      assert.strictEqual(err.code, 'ENOTDIR');
    }));
  }
  layer.writeFile('/file/', 'z', common.mustCall((err) => {
    assert.strictEqual(err.code, 'EISDIR');
  }));
  layer.readFile('/new/', { flag: 'a+' }, common.mustCall((err) => {
    assert.strictEqual(err.code, 'EISDIR');
  }));
  layer.open('/file/', 'w', common.mustCall((err) => {
    assert.strictEqual(err.code, 'EISDIR');
  }));
});

test('fs.realpathSync() ignores the separator, as on a real file system', (t) => {
  const root = mount(t).mountPoint;
  const file = path.join(root, 'file');
  assert.strictEqual(fs.realpathSync(`${file}/`), file);
});

test('the root of the mount accepts the separator', (t) => {
  const root = mount(t).mountPoint;
  assert.strictEqual(fs.statSync(`${root}/`).isDirectory(), true);
  assert.deepStrictEqual(fs.readdirSync(`${root}/`).sort(),
                         ['dir', 'file', 'ldang', 'ldir', 'lfile']);
});

test('a RealFSProvider enforces the separator', () => {
  const tmpdir = require('../common/tmpdir');
  tmpdir.refresh();
  const dir = tmpdir.resolve('vfs-trailing-separator');
  fs.mkdirSync(path.join(dir, 'sub'), { recursive: true });
  fs.writeFileSync(path.join(dir, 'file'), 'x');
  const layer = vfs.create(new vfs.RealFSProvider(dir));
  const root = layer.mount();
  try {
    assert.throws(() => fs.statSync(path.join(root, 'file') + '/'),
                  { code: 'ENOTDIR' });
    // The platform separator counts as well: `\` on Windows.
    assert.throws(() => fs.statSync(path.join(root, 'file') + path.sep),
                  { code: 'ENOTDIR' });
    assert.throws(() => fs.writeFileSync(path.join(root, 'file') + '/', 'z'),
                  { code: 'EISDIR' });
    assert.strictEqual(fs.statSync(path.join(root, 'sub') + '/').isDirectory(),
                       true);
  } finally {
    layer.unmount();
  }
  assert.strictEqual(fs.readFileSync(path.join(dir, 'file'), 'utf8'), 'x');
});
