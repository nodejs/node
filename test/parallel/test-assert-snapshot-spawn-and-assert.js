'use strict';
const common = require('../common');
const { writeFileSync } = require('node:fs');
const { describe, it } = require('node:test');
const { spawnAndAssert } = require('../common/assertSnapshot');
const tmpdir = require('../common/tmpdir');

tmpdir.refresh();
delete process.env.NODE_REGENERATE_SNAPSHOTS;

const cases = [
  { command: 'process.exit(0)', expected: 'output\n' },
  { command: 'process.exit(1)', expected: 'output\n\nexit code: 1\n' },
  { command: 'process.exit(7)', expected: 'output\n\nexit code: 7\n' },
  {
    command: "process.kill(process.pid, 'SIGTERM')",
    expected: 'output\n\nexit signal: SIGTERM\n',
    skip: common.isWindows,
  },
  {
    command: "process.kill(process.pid, 'SIGKILL')",
    expected: 'output\n\nexit signal: SIGKILL\n',
    skip: common.isWindows,
  },
];

for (const [mode, tty] of [['pipe', false], ['pseudo-tty', true]]) {
  describe(mode, { skip: tty && common.isWindows }, () => {
    for (const [i, { command, expected, skip }] of cases.entries()) {
      it(command, { skip }, async () => {
        const filename = tmpdir.resolve(`${mode}-${i}`);
        writeFileSync(`${filename}.cjs`, `require('node:fs').writeSync(1, 'output\\nunwanted\\n');\n${command};\n`);
        writeFileSync(`${filename}.snapshot`, expected);
        await spawnAndAssert(`${filename}.cjs`, (output) => `${output.split('\n', 1)[0]}\n`, { tty });
      });
    }
  });
}
