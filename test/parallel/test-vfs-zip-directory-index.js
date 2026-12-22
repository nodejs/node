// Flags: --disable-warning=ExperimentalWarning
'use strict';

const common = require('../common');
const tmpdir = require('../common/tmpdir');
const assert = require('assert');
const fs = require('fs');
const { ZipBuffer, ZipFile, ZipEntry, createZipArchiveSync } = require('zlib');
const { ZipProvider } = require('node:vfs');

tmpdir.refresh();

// Keep two providers over the same archive: changes through either provider
// or directly through the archive must invalidate both directory indexes.
async function checkDirectory(providers, name, exists) {
  for (const provider of providers) {
    if (exists) {
      assert.strictEqual(provider.statSync(name).isDirectory(), true);
      assert.strictEqual((await provider.stat(name)).isDirectory(), true);
      assert.throws(() => provider.openSync(name, 'r'), { code: 'EISDIR' });
      await assert.rejects(provider.open(name, 'r'), { code: 'EISDIR' });
    } else {
      assert.throws(() => provider.statSync(name), { code: 'ENOENT' });
      await assert.rejects(provider.stat(name), { code: 'ENOENT' });
      assert.throws(() => provider.openSync(name, 'r'), { code: 'ENOENT' });
      await assert.rejects(provider.open(name, 'r'), { code: 'ENOENT' });
    }
  }
}

(async () => {
  const archive = Buffer.concat([...createZipArchiveSync([
    ZipEntry.createSync('implicit/deep/a', Buffer.from('a')),
    ZipEntry.createSync('implicit/deep/b', Buffer.from('b')),
    ZipEntry.createSync('explicit/', Buffer.alloc(0)),
    ZipEntry.createSync('similar-name/child', Buffer.alloc(0)),
  ])]);

  for (const source of ['buffer', 'file-sync', 'file-async']) {
    let zip;
    if (source === 'buffer') {
      zip = new ZipBuffer(archive);
    } else {
      const filename = tmpdir.resolve(`${source}.zip`);
      fs.writeFileSync(filename, archive);
      zip = source === 'file-sync' ?
        ZipFile.openSync(filename, { writable: true }) :
        await ZipFile.open(filename, { writable: true });
    }
    const providers = [new ZipProvider(zip), new ZipProvider(zip)];
    const provider = providers[0];

    await checkDirectory(providers, '/implicit', true);
    await checkDirectory(providers, '/implicit/deep', true);
    await checkDirectory(providers, '/explicit', true);
    await checkDirectory(providers, '/similar', false);
    await checkDirectory(providers, '/missing', false);

    // Warm lookups, including distinct misses, must not enumerate the archive.
    // This also rules out merely memoizing the result for each requested path.
    const keys = zip.keys;
    zip.keys = common.mustNotCall('directory lookups should reuse the index');
    try {
      for (let i = 0; i < 10; i++) {
        await checkDirectory(providers, '/implicit/deep', true);
        await checkDirectory(providers, `/absent-${i}`, false);
      }
    } finally {
      zip.keys = keys;
    }

    // Replacing a file's contents must not change its ancestors.
    await zip.add('implicit/deep/a', Buffer.from('replacement'));
    await checkDirectory(providers, '/implicit/deep', true);
    await zip.delete('implicit/deep/a');
    await checkDirectory(providers, '/implicit/deep', true);
    await zip.delete('implicit/deep/b');
    await checkDirectory(providers, '/implicit/deep', false);
    await checkDirectory(providers, '/implicit', false);

    // A delete/add pair can change the namespace without changing its size.
    const size = zip.size;
    if (source === 'buffer') {
      zip.delete('similar-name/child');
      zip.addEntry(ZipEntry.createSync('missing/deep/file', Buffer.alloc(0)));
    } else {
      zip.deleteSync('similar-name/child');
      zip.addEntrySync(ZipEntry.createSync('missing/deep/file', Buffer.alloc(0)));
    }
    assert.strictEqual(zip.size, size);
    await checkDirectory(providers, '/similar-name', false);
    await checkDirectory(providers, '/missing', true);
    await checkDirectory(providers, '/missing/deep', true);

    // Explicit entries keep a directory alive after its last child is removed.
    zip.addSync('missing/', Buffer.alloc(0));
    await zip.delete('missing/deep/file');
    await checkDirectory(providers, '/missing/deep', false);
    await checkDirectory(providers, '/missing', true);
    await zip.delete('missing/');
    await checkDirectory(providers, '/missing', false);

    // Closing a writable handle creates an implicit directory. Rename and
    // unlink must update its old and new ancestors, including other providers.
    provider.writeFileSync('/written/deep/file', 'sync');
    await checkDirectory(providers, '/written/deep', true);
    provider.renameSync('/written', '/renamed');
    await checkDirectory(providers, '/written', false);
    await checkDirectory(providers, '/renamed/deep', true);
    provider.unlinkSync('/renamed/deep/file');
    await checkDirectory(providers, '/renamed', false);

    await provider.writeFile('/written/deep/file', 'async');
    await checkDirectory(providers, '/written/deep', true);
    await provider.rename('/written', '/renamed');
    await checkDirectory(providers, '/written', false);
    await checkDirectory(providers, '/renamed/deep', true);
    await provider.unlink('/renamed/deep/file');
    await checkDirectory(providers, '/renamed', false);

    provider.mkdirSync('/created');
    await checkDirectory(providers, '/created', true);
    provider.rmdirSync('/created');
    await checkDirectory(providers, '/created', false);
    await provider.mkdir('/created');
    await checkDirectory(providers, '/created', true);
    await provider.rmdir('/created');
    await checkDirectory(providers, '/created', false);

    if (source !== 'buffer') {
      // An index can be populated while an async add has provisionally adopted
      // a name. A failed central-directory write must invalidate it again.
      for (const sync of [true, false]) {
        await checkDirectory(providers, '/rollback', false);
        const method = sync ? 'writeSync' : 'write';
        const original = fs[method];
        let failed = false;
        fs[method] = common.mustCallAtLeast(function(fd, buffer, offset, length, position, callback) {
          if (!failed && buffer.readUInt32LE(offset) === 0x02014b50) {
            failed = true;
            for (const p of providers) {
              assert.strictEqual(p.statSync('/rollback').isDirectory(), true);
            }
            const error = new Error('simulated central-directory write failure');
            error.code = 'ENOSPC';
            if (sync) {
              throw error;
            }
            queueMicrotask(() => callback(error));
            return;
          }
          return original.call(this, fd, buffer, offset, length, position, callback);
        });
        try {
          const entry = ZipEntry.createSync('rollback/child', Buffer.alloc(0));
          if (sync) {
            assert.throws(() => zip.addEntrySync(entry), { code: 'ENOSPC' });
          } else {
            await assert.rejects(zip.addEntry(entry), { code: 'ENOSPC' });
          }
          assert.strictEqual(failed, true);
        } finally {
          fs[method] = original;
        }
        await checkDirectory(providers, '/rollback', false);
      }
    }

    if (source === 'buffer') {
      zip.clear();
      await checkDirectory(providers, '/explicit', false);
      zip.addSync('disposed/child', Buffer.alloc(0));
      await checkDirectory(providers, '/disposed', true);
      zip[Symbol.dispose]();
      await checkDirectory(providers, '/disposed', false);
    } else {
      await provider.close();
      // A cached directory must not bypass the closed-archive check.
      assert.throws(() => provider.statSync('/explicit'), { code: 'ERR_INVALID_STATE' });
      await assert.rejects(provider.stat('/explicit'), { code: 'ERR_INVALID_STATE' });
    }
  }
})().then(common.mustCall());
