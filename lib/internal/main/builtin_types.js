'use strict';

const {
  JSONStringify,
  StringPrototypeReplaceAll,
} = primordials;
const { prepareMainThreadExecution, markBootstrapComplete } = require('internal/process/pre_execution');
const { getOptionValue } = require('internal/options');
const { getBuiltinTypes, isGenerated } = require('internal/modules/builtin_types');

// Preloads can write to stdout before the declarations or change the
// working directory in which --init-types creates the project files.
prepareMainThreadExecution(false, false);
markBootstrapComplete();

if (getOptionValue('--print-types')) {
  // A downstream reader such as head(1) may finish before the write does.
  process.stdout.once('error', (err) => {
    if (err.code !== 'EPIPE') throw err;
  });
  process.stdout.write(getBuiltinTypes());
} else {
  try {
    initTypes();
  } catch (err) {
    process.stderr.write(`${process.execPath}: --init-types: ${err.message}\n`);
    process.exitCode = 1;
  }
}

function initTypes() {
  const {
    lstatSync, mkdirSync, mkdtempSync, readFileSync, renameSync, rmSync, writeFileSync,
  } = require('fs');
  const { ERR_INVALID_ARG_VALUE } = require('internal/errors').codes;
  const options = { __proto__: null, throwIfNoEntry: false };
  for (const path of ['types', 'types/node']) {
    const stat = lstatSync(path, options);
    if (stat === undefined) {
      mkdirSync(path);
    } else if (!stat.isDirectory()) {
      throw new ERR_INVALID_ARG_VALUE('path', path, 'must be a directory');
    }
  }

  function checkFile(path, content, updatable) {
    const stat = lstatSync(path, options);
    if (stat === undefined) return 'create';
    if (stat.isFile()) {
      // A checkout with automatic line ending conversion may use CRLF.
      const current = StringPrototypeReplaceAll(readFileSync(path, 'utf8'), '\r\n', '\n');
      if (current === content) return 'keep';
      if (updatable && isGenerated(current)) return 'update';
    }
    throw new ERR_INVALID_ARG_VALUE('path', path, 'already exists with different content');
  }

  const path = 'types/node/index.d.ts';
  const types = getBuiltinTypes();
  const action = checkFile(path, types, true);
  // Give type references from dependencies the same package identity as
  // references from the project, including with NodeNext resolution.
  const manifest = 'types/node/package.json';
  const metadata = JSONStringify({ __proto__: null, name: '@types/node', types: 'index.d.ts' }, null, 2) + '\n';
  const create = { __proto__: null, flag: 'wx' };
  if (checkFile(manifest, metadata, false) === 'create') {
    writeFileSync(manifest, metadata, create);
  }
  if (action === 'create') {
    writeFileSync(path, types, create);
  } else if (action === 'update') {
    const dir = mkdtempSync('types/node/.init-');
    try {
      const temp = `${dir}/index.d.ts`;
      writeFileSync(temp, types, create);
      const current = checkFile(path, types, true);
      if (current === 'update') {
        renameSync(temp, path);
      } else if (current === 'create') {
        writeFileSync(path, types, create);
      }
    } finally {
      rmSync(dir, { __proto__: null, recursive: true, force: true });
    }
  }

  if (lstatSync('tsconfig.json', options) === undefined) {
    const config = {
      __proto__: null,
      compilerOptions: {
        __proto__: null,
        module: 'nodenext',
        target: 'esnext',
        lib: ['esnext'],
        allowJs: true,
        noEmit: true,
        skipLibCheck: true,
        rewriteRelativeImportExtensions: true,
        erasableSyntaxOnly: true,
        verbatimModuleSyntax: true,
        typeRoots: ['./types', './node_modules/@types'],
        types: ['node'],
      },
      exclude: ['types/node', 'node_modules'],
    };
    writeFileSync('tsconfig.json', JSONStringify(config, null, 2) + '\n', create);
    process.stdout.write('Created tsconfig.json\n');
  } else {
    process.stdout.write('Kept existing tsconfig.json. Include "./types" first in compilerOptions.typeRoots ' +
                         'alongside "./node_modules/@types" and include "node" in compilerOptions.types.\n');
  }
  process.stdout.write(`Node.js ${process.version} declarations available at ${path}\n`);
}
