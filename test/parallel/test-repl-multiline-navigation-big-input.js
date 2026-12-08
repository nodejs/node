'use strict';

// Flags: --expose-internals

// Navigating a multiline input that is taller than the terminal must scroll
// the visible part of the input, so that the line containing the cursor is
// always shown.
// Refs: https://github.com/nodejs/node/issues/59938

const common = require('../common');

const assert = require('assert');
const repl = require('internal/repl');
const stream = require('stream');
const { setImmediate: tick } = require('timers/promises');
const { stripVTControlCharacters } = require('util');

common.skipIfInspectorDisabled();

class ActionStream extends stream.Stream {
  resume() {}
  pause() {}
}
ActionStream.prototype.readable = true;

const tmpdir = require('../common/tmpdir');
tmpdir.refresh();

const rows = 4;
let written = '';
const output = new stream.Writable({
  write(chunk, _, next) {
    written += chunk.toString();
    next();
  },
});
output.rows = rows;
output.columns = 80;

// Returns the lines shown by the last redraw of the input.
function lastRender() {
  // Every redraw starts by clearing the screen below the cursor.
  const render = written.slice(written.lastIndexOf('\x1b[0J') + 4);
  return stripVTControlCharacters(render).split('\n');
}

// The REPL handles some keys asynchronously, so wait after every key press.
async function press(r, name) {
  written = '';
  r.input.emit('keypress', '', { name });
  await tick();
}

async function type(r, text) {
  r.write(text);
  await tick();
}

async function runTest(r) {
  // Six lines of input with a four rows high terminal.
  await type(r, 'let str = `');
  for (let i = 1; i <= 5; i++) {
    await press(r, 'enter');
    await type(r, `line${i}`);
  }
  assert.strictEqual(r.line.split('\n').length, 6);

  // The cursor is on the last line, so the last four lines are shown.
  await press(r, 'up');
  assert.deepStrictEqual(lastRender(),
                         ['| line2', '| line3', '| line4', '| line5']);
  await press(r, 'up');
  await press(r, 'up');
  // Moving within the visible lines does not scroll.
  assert.deepStrictEqual(lastRender(),
                         ['| line2', '| line3', '| line4', '| line5']);

  // Moving above the first visible line scrolls up by one line.
  await press(r, 'up');
  assert.deepStrictEqual(lastRender(),
                         ['| line1', '| line2', '| line3', '| line4']);
  await press(r, 'up');
  // The cursor is on the first line.
  assert.ok(!r.line.slice(0, r.cursor).includes('\n'));
  assert.deepStrictEqual(lastRender(),
                         ['> let str = `', '| line1', '| line2', '| line3']);

  // Moving down within the visible lines does not scroll.
  await press(r, 'down');
  await press(r, 'down');
  await press(r, 'down');
  assert.deepStrictEqual(lastRender(),
                         ['> let str = `', '| line1', '| line2', '| line3']);

  // Moving below the last visible line scrolls down by one line. The cursor
  // is on `line4`, the last visible row, so it is not moved up after the
  // redraw.
  await press(r, 'down');
  assert.deepStrictEqual(lastRender(),
                         ['| line1', '| line2', '| line3', '| line4']);
  // The redraw ends by moving the cursor to its column (`ESC [ n G`).
  assert.match(written, /\[\d+G$/);

  // `line3` is one row above the last visible row, so the redraw ends by
  // moving the cursor up by one row (`ESC [ 1 A`).
  await press(r, 'up');
  assert.ok(written.endsWith('\x1b[1A'));

  r.close();
}

const historyPath = tmpdir.resolve(`.${Math.floor(Math.random() * 10000)}`);

repl.createInternalRepl(
  { NODE_REPL_HISTORY: historyPath },
  {
    terminal: true,
    input: new ActionStream(),
    output,
    useColors: false,
  },
  common.mustSucceed((r) => {
    // Errors thrown in this callback are caught by the REPL history setup,
    // so run the test outside of it to make failures crash the process.
    setImmediate(common.mustCall(() => runTest(r).then(common.mustCall())));
  }),
);
