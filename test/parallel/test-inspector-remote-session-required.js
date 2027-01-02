'use strict';
const common = require('../common');

common.skipIfInspectorDisabled();

// A same-thread session with asyncDelivery can't receive messages while its
// thread is blocked, such as Debugger.paused or NodeRuntime.waitingForDebugger,
// so those domains have to be used from a remote inspector session.

const assert = require('assert');
const inspector = require('inspector');

{
  const session = new inspector.Session({ asyncDelivery: true });
  session.connect();
  for (const method of ['Debugger.enable', 'Debugger.pause',
                        'NodeRuntime.enable']) {
    const domain = method.split('.')[0];
    assert.throws(() => session.post(method, common.mustNotCall()), {
      code: 'ERR_INSPECTOR_REMOTE_SESSION_REQUIRED',
      message: `The ${domain} domain must be used from a remote inspector ` +
               'session, such as one connected with ' +
               'session.connectToMainThread() in a worker thread',
    });
  }
  session.disconnect();
}

{
  const { Session } = require('inspector/promises');
  const session = new Session({ asyncDelivery: true });
  session.connect();
  assert.rejects(session.post('Debugger.enable'), {
    code: 'ERR_INSPECTOR_REMOTE_SESSION_REQUIRED',
  }).then(common.mustCall());
  session.disconnect();
}

// asyncDelivery has no effect on a remote inspector session.
{
  const { Worker } = require('worker_threads');
  const worker = new Worker(`
    const { Session } = require('inspector');
    const { parentPort } = require('worker_threads');
    const session = new Session({ asyncDelivery: true });
    session.connectToMainThread();
    // The response arrives from the main thread, which alone doesn't keep the
    // worker alive.
    const keepAlive = setInterval(() => {}, 1000);
    session.post('Debugger.enable', (err) => {
      clearInterval(keepAlive);
      session.disconnect();
      parentPort.postMessage(err === null);
    });
  `, { eval: true });
  worker.once('message', common.mustCall((ok) => assert.strictEqual(ok, true)));
}
