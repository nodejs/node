'use strict';

const common = require('../common');
const assert = require('assert');
const vfs = require('node:vfs');

{
  const fs = vfs.create();
  fs.mkdirSync('/dir');
  fs.writeFileSync('/dir/file', 'data');

  assert.throws(() => fs.mkdirSync('/dir/'), { code: 'EEXIST' });
  assert.strictEqual(fs.readFileSync('/dir/file', 'utf8'), 'data');
  assert.strictEqual(fs.existsSync('/dir/'), true);
  assert.deepStrictEqual(fs.readdirSync('/dir//'), ['file']);
  assert.strictEqual(fs.existsSync('/dir/file/'), false);
  assert.throws(() => fs.unlinkSync('/dir/file/'), { code: 'ENOENT' });
  assert.throws(() => fs.mkdirSync('/dir/file/'), { code: 'EEXIST' });
  assert.strictEqual(fs.readFileSync('/dir/file', 'utf8'), 'data');
}

{
  const fs = vfs.create();
  fs.mkdirSync('/target');
  fs.symlinkSync('/target', '/link');
  assert.strictEqual(fs.existsSync('/link/'), true);
  assert.throws(() => fs.rmdirSync('/link/'), { code: 'ENOENT' });
  assert.strictEqual(fs.readlinkSync('/link'), '/target');
}

(async () => {
  const fs = vfs.create();
  assert.strictEqual(await fs.promises.mkdir('/a/b/', { recursive: true }), '/a');
  assert.deepStrictEqual(await fs.promises.readdir('/a/b'), []);
  assert.strictEqual(await fs.promises.mkdir('/a/b/', { recursive: true }), undefined);
})().then(common.mustCall());
