'use strict';

// Tests the `bracketedPaste` option of readline.createInterface().

require('../common');
const assert = require('assert');
const readline = require('readline');
const { PassThrough } = require('stream');

// Ignore terminal settings. This is so the test can be run intact if TERM=dumb.
process.env.TERM = '';

function createInterface(options, { rawMode = true } = {}) {
  const input = new PassThrough();
  if (rawMode) input.setRawMode = () => {};
  const output = new PassThrough();
  output.isTTY = true;
  let written = '';
  output.on('data', (data) => { written += data; });
  const rl = readline.createInterface({
    input, output, terminal: true, ...options,
  });
  return { rl, input, written: () => written };
}

// With the option, the mode is enabled, and it is disabled on close.
{
  const { rl, written } = createInterface({ bracketedPaste: true });
  assert(written().includes('\x1b[?2004h'));
  assert(!written().includes('\x1b[?2004l'));
  rl.close();
  assert(written().endsWith('\x1b[?2004l'));
}

// Without the option, the mode is not enabled.
{
  const { rl, written } = createInterface({});
  rl.close();
  assert(!written().includes('\x1b[?2004'));
}

// The mode is not enabled when the input cannot be put in raw mode, as pastes
// do not arrive through it.
{
  const { rl, written } = createInterface({ bracketedPaste: true },
                                          { rawMode: false });
  rl.close();
  assert(!written().includes('\x1b[?2004'));
}
