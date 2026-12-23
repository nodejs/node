// Input-After: ready
'use strict';

// A bracketed paste (see the .in file) is processed only once it has fully
// arrived, so a paste of many complete statements, each of which is
// evaluated, loses none of its input.
// Refs: https://github.com/nodejs/node/issues/67423

const common = require('../common');
const repl = require('repl');
const { Writable } = require('stream');

common.skipIfInspectorDisabled();

const replServer = repl.start({
  input: process.stdin,
  // Discard the REPL's own output, so that only the result is compared.
  output: new Writable({ write(chunk, encoding, callback) { callback(); } }),
  terminal: true,
  breakEvalOnSigint: true,
  useColors: false,
  prompt: '',
});

function report() {
  const { context } = replServer;
  const defined = Object.keys(context).filter((k) => /^v\d+$/.test(k));
  console.log(`defined: ${defined.length}`);
  process.exit();
}

// The pasted input ends by calling done(). If part of the paste is lost,
// done() is never called and the test times out.
replServer.context.done = report;

console.log('ready');
