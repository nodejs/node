'use strict';

const common = require('../common');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const { getBuiltinTypes } = require('node:module');
const path = require('node:path');
const tmpdir = require('../common/tmpdir');

if (!fs.existsSync(path.resolve(__dirname, '../../tools/doc/node_modules/typescript'))) {
  common.skip('Install the documentation dependencies to check declaration merging.');
}
const ts = require('../../tools/doc/node_modules/typescript');
tmpdir.refresh();
const declarations = tmpdir.resolve('node.d.ts');
fs.writeFileSync(declarations, getBuiltinTypes());
const options = {
  strict: true,
  exactOptionalPropertyTypes: true,
  noEmit: true,
  types: [],
  lib: ['lib.esnext.d.ts'],
  target: ts.ScriptTarget.ESNext,
  module: ts.ModuleKind.NodeNext,
};

function check(name, source) {
  const file = tmpdir.resolve(name);
  fs.writeFileSync(file, source);
  const program = ts.createProgram([declarations, file], options);
  const diagnostics = ts.getPreEmitDiagnostics(program);
  assert.strictEqual(diagnostics.length, 0, ts.formatDiagnostics(diagnostics, ts.createCompilerHost(options)));
}

check('node.mts', `
  const trace: boolean | undefined = process.traceProcessWarnings;
  // @ts-expect-error Node.js only sets this property when the flag is enabled.
  const required: boolean = process.throwDeprecation;
`);

check('augmented.mts', `
  import { Readable } from 'node:stream';
  declare global {
    namespace NodeJS {
      // Electron requires these flags on its process object.
      interface Process {
        throwDeprecation: boolean;
        traceDeprecation: boolean;
        traceProcessWarnings: boolean;
      }
      // React DOM forward-declares both stream interfaces.
      interface ReadableStream {}
      interface WritableStream {}
    }
  }
  const flags: boolean[] = [process.throwDeprecation, process.traceDeprecation, process.traceProcessWarnings];
  const stream: NodeJS.ReadableStream = Readable.from(['hello']);
  stream.pause().resume();
  stream.pipe(process.stdout);
`);
