// Flags: --experimental-logger --expose-internals --no-warnings
'use strict';

const common = require('../common');
const assert = require('node:assert');
const dc = require('node:diagnostics_channel');
const path = require('node:path');
const { spawnSyncAndAssert } = require('../common/child_process');

const logger = require('node:logger');
const {
  AggregateProvider,
  ConsoleProvider,
  EventProvider,
  Logger,
  create,
  getDefaultProvider,
  levels,
  setDefaultProvider,
} = logger;

// The module is a function, with the other exports as properties of it.
assert.strictEqual(typeof logger, 'function');
assert.strictEqual(create, logger);
assert.strictEqual(require('node:logger'), logger);

// The implementation is the vendored dependency, which is made of several
// files that require each other by relative path.
assert.strictEqual(require('internal/deps/logger/lib/logger'), logger);

{
  assert.deepStrictEqual(
    Object.keys(levels),
    ['trace', 'debug', 'info', 'warn', 'error', 'fatal']);
  assert.strictEqual(levels.info.name, 'info');
  assert.strictEqual(levels.info.value, 30);
  assert.ok(Object.isFrozen(levels.info));
}

{
  const provider = new EventProvider({ level: 'debug' });
  const events = [];
  provider.on('log', (event) => events.push(event));
  const log = create(provider, { name: 'app', bindings: { service: 'users' } });

  assert.ok(log instanceof Logger);
  assert.strictEqual(log.provider, provider);
  assert.strictEqual(log.name, 'app');
  assert.strictEqual(log.isEnabled('trace'), false);
  assert.strictEqual(log.isEnabled('debug'), true);

  log.trace('not delivered');
  log.debug('delivered', { port: 3000 });
  log.child({ component: 'router' }).warn('from child');
  log.log({ name: 'notice', value: 35 }, 'custom level');

  assert.strictEqual(events.length, 3);
  assert.strictEqual(events[0].message, 'delivered');
  assert.strictEqual(events[0].level, levels.debug);
  assert.strictEqual(events[0].name, 'app');
  assert.strictEqual(events[0].bindings.service, 'users');
  assert.strictEqual(events[0].attributes.port, 3000);
  assert.strictEqual(typeof events[0].timestamp, 'number');
  assert.strictEqual(events[1].bindings.service, 'users');
  assert.strictEqual(events[1].bindings.component, 'router');
  assert.strictEqual(events[2].level.name, 'notice');
}

{
  // Level-named listeners take precedence over 'log'.
  const provider = new EventProvider();
  provider.on('error', common.mustCall((event) => {
    assert.strictEqual(event.message, 'boom');
  }));
  provider.on('log', common.mustNotCall());
  create(provider).error('boom');
}

{
  const first = new EventProvider({ level: 'warn' });
  const second = new EventProvider();
  first.on('log', common.mustCall(1));
  second.on('log', common.mustCall(2));
  const log = create(new AggregateProvider([first, second]));
  log.info('only second');
  log.warn('both');
}

{
  // Log events are traced through the nodejs:logger:log tracing channel.
  const provider = new EventProvider();
  provider.on('log', common.mustCall((event) => {
    assert.strictEqual(event.attributes.traceId, 'abc');
  }));
  const handlers = {
    start: common.mustCall((message) => {
      assert.strictEqual(message.event.message, 'traced');
      assert.strictEqual(message.context.name, 'dc');
      message.event.attributes.traceId = 'abc';
    }),
    end: common.mustCall(),
    asyncStart() {},
    asyncEnd() {},
    error: common.mustNotCall(),
  };
  const channel = dc.tracingChannel('nodejs:logger:log');
  channel.subscribe(handlers);
  create(provider, { name: 'dc' }).info('traced');
  channel.unsubscribe(handlers);
}

{
  assert.throws(() => create({ name: 1 }), {
    code: 'ERR_INVALID_ARG_TYPE',
    name: 'TypeError',
  });
  assert.throws(() => create(new EventProvider()).info('x', 'not an object'), {
    code: 'ERR_INVALID_ARG_TYPE',
  });
  assert.throws(() => Logger.prototype.info.call({}, 'x'), {
    code: 'ERR_INVALID_THIS',
  });
}

{
  // The default provider is shared with other copies of the @nodejs/logger
  // package through globalThis. The vendored source is such a copy when it is
  // loaded from disk.
  const copy = require(path.resolve(__dirname, '../../deps/logger/lib/logger.js'));
  assert.notStrictEqual(copy, logger);
  assert.strictEqual(copy.getDefaultProvider(), getDefaultProvider());
  assert.ok(getDefaultProvider() instanceof ConsoleProvider);

  const original = getDefaultProvider();
  const provider = new copy.EventProvider();
  provider.on('log', common.mustCall((event) => {
    assert.strictEqual(event.message, 'through node:logger');
  }));
  process.once('defaultLoggerProviderChanged', common.mustCall((next, prev) => {
    assert.strictEqual(next, provider);
    assert.strictEqual(prev, original);
  }));
  copy.setDefaultProvider(provider);
  try {
    assert.strictEqual(getDefaultProvider(), provider);
    create().info('through node:logger');
  } finally {
    setDefaultProvider(original);
  }
}

// ConsoleProvider writes one JSON record per line to stdout by default.
spawnSyncAndAssert(process.execPath, [
  '--experimental-logger',
  '--no-warnings',
  '-e',
  `const { ConsoleProvider, create } = require('node:logger');
   create({ name: 'app' }).info('started', { port: 3000 });
   create(new ConsoleProvider({ flatten: true, destination: 'stderr' }),
          { bindings: { service: 'users' } }).warn('flattened');`,
], {
  stdout(output) {
    const record = JSON.parse(output);
    assert.strictEqual(record.message, 'started');
    assert.strictEqual(record.name, 'app');
    assert.deepStrictEqual(record.level, { name: 'info', value: 30 });
    assert.deepStrictEqual(record.attributes, { port: 3000 });
  },
  stderr(output) {
    const record = JSON.parse(output);
    assert.strictEqual(record.message, 'flattened');
    assert.strictEqual(record.service, 'users');
    assert.strictEqual(record.level, 40);
    assert.strictEqual(record.levelName, 'warn');
  },
});

// Loading the module emits an experimental warning.
spawnSyncAndAssert(process.execPath, [
  '--experimental-logger',
  '-e',
  'require("node:logger")',
], {
  stderr: /ExperimentalWarning: Logger is an experimental feature/,
});
