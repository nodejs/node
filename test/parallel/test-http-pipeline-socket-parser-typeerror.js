'use strict';
const common = require('../common');

// This test ensures that Node.js doesn't crash because of a TypeError by
// checking in `connectionListener` that the socket still has the parser.
// https://github.com/nodejs/node/issues/3508

const http = require('http');
const net = require('net');

let first = null;
let second = null;

const chunk = Buffer.alloc(1024, 'X');

let size = 0;
let upgradeSent = false;

let more;
let done;

const server = http
  .createServer({
    shouldUpgradeCallback() {
      // 'upgrade' waits for the responses that are still open, so they have to
      // be ended from here and not from its listener.
      setImmediate(() => {
        second.end(chunk);
        first.end('hello');
      });
      return true;
    },
  }, (req, res) => {
    if (first === null) {
      first = res;
      return;
    }
    if (second === null) {
      second = res;
      res.write(chunk);
    } else {
      res.end(chunk);
    }
    if (upgradeSent) return;
    size += res.outputSize;
    if (size <= req.socket.writableHighWaterMark) {
      more();
      return;
    }
    done();
  })
  .on('upgrade', common.mustCall((req, socket) => {
    server.close();
    socket.end();
  }))
  .listen(0, () => {
    const s = net.connect(server.address().port);
    more = () => {
      s.write('GET / HTTP/1.1\r\nHost: example.com\r\n\r\n');
    };
    done = () => {
      upgradeSent = true;
      s.write(
        'GET / HTTP/1.1\r\nHost: example.com\r\n\r\n' +
          'GET / HTTP/1.1\r\nConnection: upgrade\r\nUpgrade: ws\r\n\r\naaa'
      );
    };
    more();
    more();
    s.resume();
  });
