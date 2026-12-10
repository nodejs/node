// Input-After: ready
'use strict';

// Pasting a large multi-line input into a REPL that can interrupt evaluation
// on SIGINT must not lose any of it.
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
  const { pasted } = replServer.context;
  console.log(Array.isArray(pasted) ?
    `items: ${pasted.length}, last: ${pasted.at(-1).name}` :
    `pasted: ${typeof pasted}`);
  process.exit();
}

// The pasted input (see the .in file) ends by calling done().
replServer.context.done = report;
// If part of the paste is lost, done() is never called: report what arrived
// instead of waiting for the test to time out.
setTimeout(report, common.platformTimeout(10000));

console.log('ready');
