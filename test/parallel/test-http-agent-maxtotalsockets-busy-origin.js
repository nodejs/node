'use strict';

// When a socket closes, the slot it leaves under maxTotalSockets has to go to
// any origin that can use it, even if the first origin in the queue already has
// a socket open.

const common = require('../common');
const assert = require('assert');
const http = require('http');

function test(agentOptions, expected) {
  const agent = new http.Agent({ maxTotalSockets: 2, ...agentOptions });
  const finished = [];
  let busyResponse;

  const server = http.createServer(common.mustCall((req, res) => {
    // Hold the first request to the busy origin until the others are done.
    if (req.url === '/busy1') {
      busyResponse = res;
    } else {
      res.end();
    }
  }, 5));

  server.listen(0, common.mustCall(() => {
    function get(host, path) {
      http.get({
        agent,
        host,
        path,
        port: server.address().port,
        lookup: common.mustCallAtLeast((hostname, options, callback) => {
          process.nextTick(callback, null, options.all ?
            [{ address: '127.0.0.1', family: 4 }] : '127.0.0.1', 4);
        }, 0),
      }, common.mustCall((res) => {
        res.resume();
        res.on('end', common.mustCall(() => {
          finished.push(path);
          if (finished.length === expected.length) {
            assert.deepStrictEqual(finished, expected);
            busyResponse.end();
          }
          if (finished.length === 5) {
            agent.destroy();
            server.close();
          }
        }));
      }));
    }

    get('busy.test', '/busy1');
    get('a.test', '/a');
    // Both slots are taken, so these are queued, the busy origin first.
    get('busy.test', '/busy2');
    get('b.test', '/b');
    get('c.test', '/c');
  }));
}

for (const keepAlive of [false, true]) {
  // The busy origin may open a second socket.
  test({ keepAlive }, ['/a', '/busy2', '/b', '/c']);
  // The busy origin is at maxSockets, so it is skipped.
  test({ keepAlive, maxSockets: 1 }, ['/a', '/b', '/c']);
}
