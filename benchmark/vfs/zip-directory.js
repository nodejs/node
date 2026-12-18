'use strict';
const common = require('../common.js');
const tmpdir = require('../../test/common/tmpdir');
const fs = require('fs');
const { ZipBuffer, ZipFile, ZipEntry, createZipArchiveSync } = require('zlib');
const { ZipProvider } = require('node:vfs');

const bench = common.createBenchmark(main, {
  files: [100, 1000, 12780],
  lookup: ['directory', 'missing', 'file'],
  source: ['buffer', 'file'],
  api: ['sync', 'async'],
  n: [1e4],
}, { flags: ['--disable-warning=ExperimentalWarning'] });

async function main({ files, lookup, source, api, n }) {
  // Only files are stored, as in archives built by zipFiles(). Place the
  // directory lookup last so an early match cannot hide a linear scan.
  const entries = [];
  for (let i = 0; i < files; i++) {
    entries.push(ZipEntry.createSync(`packages/p${i}/index.js`, Buffer.from(''),
                                     { method: 'store' }));
  }
  const archive = Buffer.concat([...createZipArchiveSync(entries)]);
  let zip;
  if (source === 'file') {
    tmpdir.refresh();
    const filename = tmpdir.resolve('directory.zip');
    fs.writeFileSync(filename, archive);
    zip = ZipFile.openSync(filename);
  } else {
    zip = new ZipBuffer(archive);
  }

  const provider = new ZipProvider(zip);
  const target = lookup === 'missing' ? '/absent' :
    lookup === 'directory' ? `/packages/p${files - 1}` :
      `/packages/p${files - 1}/index.js`;
  provider.existsSync(target);

  bench.start();
  if (api === 'sync') {
    for (let i = 0; i < n; i++) {
      provider.existsSync(target);
    }
  } else {
    for (let i = 0; i < n; i++) {
      await provider.exists(target);
    }
  }
  bench.end(n);

  provider.closeSync();
}
