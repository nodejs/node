// Flags: --allow-natives-syntax
'use strict';

require('../common');
const assert = require('node:assert');
const http = require('node:http');
const {
  Duplex,
  Readable,
  Transform,
  Writable,
} = require('node:stream');

const makers = {
  Readable: () => new Readable({ read() {} }),
  Writable: () => new Writable({ write(chunk, encoding, cb) { cb(); } }),
  Duplex: () => new Duplex({
    read() {},
    write(chunk, encoding, cb) { cb(); },
  }),
  Transform: () => new Transform({
    transform(chunk, encoding, cb) { cb(); },
  }),
  ServerResponse: () => new http.ServerResponse(new http.IncomingMessage(null)),
  ClientRequest: () => new http.ClientRequest({ createConnection: () => {} }),
};

// Finish V8 in-object slack tracking on each `*Events` class before checking
// steady-state fast-property retention.
for (let i = 0; i < 20; i++) {
  for (const make of Object.values(makers)) {
    make();
  }
}

for (const [kind, make] of Object.entries(makers)) {
  const emitter = make();
  const noop = () => {};

  assert.strictEqual(eval('%HasFastProperties(emitter._events)'), true, kind);

  for (const name of ['close', 'error', 'custom', 'toString', 'constructor', '__proto__']) {
    emitter.on(name, noop);
    assert.strictEqual(
      eval('%HasFastProperties(emitter._events)'),
      true,
      `${kind} after on(${name})`,
    );
    emitter.removeListener(name, noop);
    assert.strictEqual(
      eval('%HasFastProperties(emitter._events)'),
      true,
      `${kind} after removeListener(${name})`,
    );
  }
}
