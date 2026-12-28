'use strict';
const common = require('../common');
const assert = require('assert');
const http = require('http');

const data = 'PUT / HTTP/1.1\r\n\r\n';

const server = http.createServer(common.mustCall(function(req, res) {
  const chunks = [];
  req.on('data', common.mustCallAtLeast((chunk) => {
    chunks.push(chunk);
  }));
  req.on('end', common.mustCall(() => {
    assert.strictEqual(Buffer.concat(chunks).toString(), data);
    assert.strictEqual(req.headers['transfer-encoding'], 'chunked');
    res.end();
    server.close();
  }));
}));

server.listen(0, common.mustCall(() => {
  const port = server.address().port;
  const req = http.request({ method: 'DELETE', port, agent: false }, common.mustCall((res) => {
    res.resume();
  }));

  req.write(data);
  req.end();
}));
