// Previews of objects must survive a low maxObjectProperties default. The
// preview inspects the writer options into source code, which must not be
// truncated.

'use strict';

const common = require('../common');

common.skipIfInspectorDisabled();

if (process.env.TERM === 'dumb') {
  common.skip('skipping - dumb terminal');
}

if (process.argv[2] === 'child') {
  const stream = require('stream');
  const util = require('util');
  util.inspect.defaultOptions.maxObjectProperties = 1;
  const repl = require('repl');
  class ActionStream extends stream.Stream {
    readable = true;
    run(data) {
      this.emit('data', `${data}`);
      this.emit('keypress', '', { ctrl: true, name: 'd' });
    }
    resume() {}
    pause() {}
  }

  repl.start({
    input: new ActionStream(),
    output: new stream.Writable({
      write(chunk, _, next) {
        console.log(chunk.toString());
        next();
      }
    }),
    useColors: false,
    terminal: true
  }).inputStream.run('({ first: 1, second: 2 })');
} else {
  const assert = require('assert');
  const { spawnSync } = require('child_process');

  const result = spawnSync(process.execPath, [__filename, 'child']);

  assert.match(
    result.stdout.toString(),
    /\/\/ \{ first: 1, \.\.\. 1 more property \}/
  );
}
