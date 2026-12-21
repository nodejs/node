// Runs one fixture through run() and prints the received events as JSON.
// Usage: collect-events.mjs <file> <isolation> [repeat|absent|undefined] [json]
// The optional JSON argument contains additional run() options.
import { run } from 'node:test';
import { resolve } from 'node:path';

const [file, isolation, repeatArg = 'absent', extra = '{}'] = process.argv.slice(2);
const options = { files: [resolve(file)], isolation, ...JSON.parse(extra) };
if (repeatArg === 'undefined') {
  options.repeat = undefined;
} else if (repeatArg !== 'absent') {
  options.repeat = Number(repeatArg);
}

const events = [];
const types = new Set([
  'test:enqueue', 'test:dequeue', 'test:start', 'test:complete',
  'test:pass', 'test:fail', 'test:log', 'test:summary',
]);
for await (const { type, data } of run(options)) {
  if (!types.has(type)) continue;
  const { name, nesting, testId, parentId, repetition, counts, skip, todo } = data;
  events.push({ type, name, nesting, testId, parentId, repetition, counts, skip, todo,
                hasRepetition: data.repetition !== undefined,
                attempt: data.details?.attempt,
                passedOnAttempt: data.details?.passed_on_attempt });
}
process.stdout.write(JSON.stringify(events));
