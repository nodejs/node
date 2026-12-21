'use strict';
const dc = require('node:diagnostics_channel');
const { AsyncLocalStorage } = require('node:async_hooks');
const { test } = require('node:test');
const { log } = require('./log.js');

const storage = new AsyncLocalStorage();
let spans = 0;
dc.tracingChannel('node.test').start.bindStore(storage, () => ++spans);
dc.subscribe('tracing:node.test:end', () => log('end'));

test('traced', { repeat: 3 }, async () => {
  await new Promise(setImmediate);
  log(`store:${storage.getStore()}`);
});

test('late error', { repeat: 2 }, () => {
  setTimeout(() => {
    throw new Error('late');
  }, 10);
});
