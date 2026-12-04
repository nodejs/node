'use strict';

// Measures require() of files resolved from many parent directories, with and
// without a pass-through resolve hook registered via module.registerHooks().

const fs = require('fs');
const path = require('path');
const { registerHooks } = require('module');
const common = require('../common.js');
const tmpdir = require('../../test/common/tmpdir');
const benchmarkDirectory = tmpdir.resolve('nodejs-benchmark-module-hooks');

const bench = common.createBenchmark(main, {
  hooks: ['none', 'resolve'],
  packages: [10],
  n: [1e3],
}, {
  setup(configs) {
    tmpdir.refresh();
    const maxN = configs.reduce((max, c) => Math.max(max, c.n), 0);
    const maxPackages = configs.reduce((max, c) => Math.max(max, c.packages), 0);
    createFiles(maxN, maxPackages);
  },
});

function main({ hooks, packages, n }) {
  if (hooks === 'resolve') {
    registerHooks({
      resolve(specifier, context, nextResolve) {
        return nextResolve(specifier, context);
      },
    });
  }
  bench.start();
  for (let i = 0; i < n; i++) {
    require(path.join(benchmarkDirectory, `parent${i}`, `${packages}.js`));
  }
  bench.end(n * packages);
}

function createFiles(n, packages) {
  const nodeModules = path.join(benchmarkDirectory, 'node_modules');
  for (let p = 0; p < packages; p++) {
    fs.mkdirSync(path.join(nodeModules, `pkg${p}`), { recursive: true });
    fs.writeFileSync(path.join(nodeModules, `pkg${p}`, 'index.js'), 'module.exports = {};');
  }
  for (let i = 0; i < n; i++) {
    const parent = path.join(benchmarkDirectory, `parent${i}`);
    fs.mkdirSync(parent);
    let content = '';
    for (let p = 0; p < packages; p++) {
      content += `require('pkg${p}');\n`;
      fs.writeFileSync(path.join(parent, `${p + 1}.js`), content);
    }
  }
}
