'use strict';

// Tests the REPL's handling of bracketed paste.
// Refs: https://github.com/nodejs/node/issues/67423

const common = require('../common');
const assert = require('assert');
const { spawnSync } = require('child_process');
const { once } = require('events');
const { stripVTControlCharacters } = require('util');
const ArrayStream = require('../common/arraystream');
const { REPLServer } = require('repl');
const { startNewREPLServer } = require('../common/repl');

common.skipIfInspectorDisabled();

// Ignore terminal settings. This is so the test can be run intact if TERM=dumb.
process.env.TERM = '';

const pasteStart = '\x1b[200~';
const pasteEnd = '\x1b[201~';

// The mode is enabled when the input and output are a terminal, and disabled
// on close.
{
  const input = new ArrayStream();
  input.setRawMode = () => {};
  const output = new ArrayStream();
  output.isTTY = true;
  let written = '';
  output.write = (data) => { written += data; };

  const replServer = new REPLServer({ input, output, terminal: true });
  assert(written.includes('\x1b[?2004h'));
  assert(!written.includes('\x1b[?2004l'));
  replServer.once('close', common.mustCall(() => {
    assert(written.includes('\x1b[?2004l'));
  }));
  replServer.close();
}

// The mode is not enabled when the output is not a terminal.
{
  const input = new ArrayStream();
  input.setRawMode = () => {};
  const output = new ArrayStream();
  let written = '';
  output.write = (data) => { written += data; };

  const replServer = new REPLServer({ input, output, terminal: true });
  replServer.close();
  assert(!written.includes('\x1b[?2004'));
}

// The mode is not enabled for dumb terminals.
{
  const input = new ArrayStream();
  input.setRawMode = () => {};
  const output = new ArrayStream();
  output.isTTY = true;
  let written = '';
  output.write = (data) => { written += data; };

  const term = process.env.TERM;
  process.env.TERM = 'dumb';
  try {
    const replServer = new REPLServer({ input, output, terminal: true });
    replServer.close();
  } finally {
    if (term === undefined) delete process.env.TERM;
    else process.env.TERM = term;
  }
  assert(!written.includes('\x1b[?2004'));
}

// Typing `process.exit()` does not leave the terminal in bracketed paste mode.
{
  const child = spawnSync(process.execPath, ['-e', `
    const { PassThrough, Writable } = require('stream');
    const { writeSync } = require('fs');
    const { REPLServer } = require('repl');
    const input = new PassThrough();
    input.setRawMode = () => {};
    const output = new Writable({
      write(chunk, encoding, callback) { writeSync(1, chunk); callback(); },
    });
    output.isTTY = true;
    new REPLServer({ input, output, terminal: true });
    input.write('process.exit()\\r');
  `], { env: { ...process.env, TERM: '' } });
  assert.strictEqual(child.status, 0, child.stderr.toString());
  const written = child.stdout.toString();
  assert(written.includes('\x1b[?2004h'));
  assert(written.endsWith('\x1b[?2004l'));
}

function waitFor(condition) {
  return new Promise((resolve) => {
    const interval = setInterval(() => {
      if (condition()) {
        clearInterval(interval);
        resolve();
      }
    }, 50);
  });
}

// Creates a REPL whose input and output emulate a terminal.
function startTerminalREPL(options) {
  const input = new ArrayStream();
  input.isTTY = true;
  input.isRaw = false;
  input.setRawMode = (mode) => { input.isRaw = !!mode; };
  const output = new ArrayStream();
  output.isTTY = true;
  let written = '';
  output.write = (data) => { written += data; };
  const replServer = new REPLServer({
    input, output, terminal: true, ...options,
  });
  return { replServer, input, written: () => written };
}

(async () => {
  // A pasted tab is inserted rather than triggering completion, even when it
  // is the last character of an input chunk.
  {
    const { replServer, input, run } = startNewREPLServer();
    input.emit('data', `${pasteStart}t = 'a\t`);
    await run(`b'\r${pasteEnd}`);
    assert.strictEqual(replServer.context.t, 'a\tb');
    replServer.close();
  }

  // A paste whose end is never reported is still processed.
  {
    const { replServer, input } = startNewREPLServer();
    input.emit('data', `${pasteStart}u = 42\r`);
    await waitFor(() => replServer.context.u === 42);
    replServer.close();
  }

  // A pasted line is drawn once the paste has been processed, both when the
  // REPL is idle and when the paste arrives while code is being evaluated.
  {
    const { replServer, input, written } =
      startTerminalREPL({ useColors: true });
    input.emit('data', `${pasteStart}idle${pasteEnd}`);
    assert(stripVTControlCharacters(written()).endsWith('idle'));
    input.emit('data', '\x15'); // Clear the line.
    input.emit('data', 'await new Promise((r) => setTimeout(r, 100))\r');
    input.emit('data', `${pasteStart}busy${pasteEnd}`);
    await waitFor(() => stripVTControlCharacters(written()).endsWith('busy'));
    replServer.close();
  }

  // A paste that is still being collected when the REPL closes is dropped.
  {
    const { replServer, input } = startNewREPLServer();
    replServer.on('line', common.mustNotCall());
    input.emit('data', `${pasteStart}v = 1\r`);
    replServer.close();
    await once(replServer, 'close');
    // Wait past the point where an unfinished paste would be processed.
    await new Promise((resolve) => setTimeout(resolve, 1500));
    assert.strictEqual(replServer.context.v, undefined);
  }

  // The same applies when closing is deferred because the input ends while an
  // evaluation is still running, for longer than an unfinished paste waits
  // for its end.
  {
    const { replServer, input } = startNewREPLServer();
    const lines = [];
    replServer.on('line', (line) => lines.push(line));
    input.emit('data', 'await new Promise((r) => setTimeout(r, 1500))\r');
    await new Promise((resolve) => setTimeout(resolve, 100));
    input.emit('data', `${pasteStart}v = 1\rw = 2\r`);
    input.emit('end');
    await once(replServer, 'close');
    // Let anything still queued in the REPL run.
    await new Promise((resolve) => setTimeout(resolve, 500));
    assert.deepStrictEqual(lines.filter((l) => /^[vw] =/.test(l)), []);
    assert.strictEqual(replServer.context.v, undefined);
    assert.strictEqual(replServer.context.w, undefined);
  }

  // Bracketed paste is disabled while code runs outside of raw mode, so that
  // other programs using the terminal meanwhile do not get paste markers.
  {
    const { replServer, input, written } =
      startTerminalREPL({ breakEvalOnSigint: true });
    const isEnabled = () =>
      written().lastIndexOf('\x1b[?2004h') > written().lastIndexOf('\x1b[?2004l');
    replServer.context.isEnabled = isEnabled;

    input.emit('data', 'duringEval = isEnabled()\r');
    await waitFor(() => 'duringEval' in replServer.context);
    assert.strictEqual(replServer.context.duringEval, false);
    assert.strictEqual(isEnabled(), true);
    replServer.close();
  }
})().then(common.mustCall());
