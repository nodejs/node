// Flags: --inspect=0 --experimental-network-inspection
'use strict';
const common = require('../common');
common.skipIfInspectorDisabled();

const assert = require('node:assert');
const { once } = require('node:events');
const http = require('node:http');
const { Session } = require('node:inspector/promises');
const zlib = require('node:zlib');

const kJsonText = JSON.stringify({ hello: '世界' });
const kJsonUtf8Buffer = Buffer.from(kJsonText, 'utf8');
const kBinaryBuffer = Buffer.from([0x22, 0xff, 0xc3, 0x28, 0x22]);
const kGzipJsonBuffer = zlib.gzipSync(kJsonUtf8Buffer);

const kCases = [
  {
    name: 'utf-8 json',
    headers: { 'content-type': 'application/json; charset=utf-8' },
    body: kJsonUtf8Buffer,
    expectedBase64Encoded: false,
    expectedText: kJsonText,
  },
  {
    name: 'json without charset',
    headers: { 'content-type': 'application/json' },
    body: kJsonUtf8Buffer,
    expectedBase64Encoded: true,
  },
  {
    name: 'octet-stream',
    headers: { 'content-type': 'application/octet-stream' },
    body: kBinaryBuffer,
    expectedBase64Encoded: true,
  },
  {
    name: 'raw non-utf8 bytes with json content-type',
    headers: { 'content-type': 'application/json' },
    body: kBinaryBuffer,
    expectedBase64Encoded: true,
  },
  {
    name: 'gzip json',
    headers: {
      'content-type': 'application/json',
      'content-encoding': 'gzip',
    },
    body: kGzipJsonBuffer,
    expectedBase64Encoded: true,
  },
  {
    name: 'empty binary body',
    headers: { 'content-type': 'application/octet-stream' },
    body: Buffer.alloc(0),
    expectedBase64Encoded: true,
  },
];

function assertPostDataResult(result, testCase) {
  assert.strictEqual(result.base64Encoded, testCase.expectedBase64Encoded);
  if (testCase.expectedBase64Encoded) {
    assert.strictEqual(result.postData, testCase.body.toString('base64'));
    assert.deepStrictEqual(
      Buffer.from(result.postData, 'base64'),
      testCase.body
    );
  } else {
    assert.strictEqual(result.postData, testCase.expectedText);
  }
}

async function runHttpCases(session, port) {
  for (const testCase of kCases) {
    const sent = once(session, 'Network.requestWillBeSent');
    const finished = once(session, 'Network.loadingFinished');

    const responseDone = new Promise((resolve, reject) => {
      const req = http.request({
        host: '127.0.0.1',
        port,
        path: '/echo',
        method: 'POST',
        headers: {
          ...testCase.headers,
          'content-length': testCase.body.byteLength,
        },
      }, (res) => {
        res.resume();
        res.once('end', resolve);
      });
      req.on('error', reject);
      req.end(testCase.body);
    });

    const [{ params: reqParams }] = await sent;
    await Promise.all([responseDone, finished]);

    const result = await session.post('Network.getRequestPostData', {
      requestId: reqParams.requestId,
    });
    assertPostDataResult(result, testCase);
  }
}

async function runFetchCases(session, port) {
  for (const testCase of kCases) {
    const sent = once(session, 'Network.requestWillBeSent');
    const finished = once(session, 'Network.loadingFinished');

    const res = await fetch(`http://127.0.0.1:${port}/echo`, {
      method: 'POST',
      headers: testCase.headers,
      body: testCase.body,
    });
    await res.arrayBuffer();

    const [{ params: reqParams }] = await sent;
    await finished;

    const result = await session.post('Network.getRequestPostData', {
      requestId: reqParams.requestId,
    });
    assertPostDataResult(result, testCase);
  }
}

async function runHttp2Cases(session) {
  const http2 = require('node:http2');
  const server = http2.createServer();
  server.on('stream', (stream) => {
    stream.on('data', () => {});
    stream.on('end', () => {
      stream.respond({ ':status': 200 });
      stream.end();
    });
  });

  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  const client = http2.connect(`http://127.0.0.1:${server.address().port}`);

  try {
    for (const testCase of kCases) {
      const sent = once(session, 'Network.requestWillBeSent');
      const finished = once(session, 'Network.loadingFinished');

      const req = client.request({
        ':method': 'POST',
        ':path': '/echo',
        ...testCase.headers,
      });
      req.resume();
      req.end(testCase.body);

      const [{ params: reqParams }] = await sent;
      await finished;

      const result = await session.post('Network.getRequestPostData', {
        requestId: reqParams.requestId,
      });
      assertPostDataResult(result, testCase);
    }
  } finally {
    client.close();
    await new Promise((resolve) => server.close(resolve));
  }
}

async function main() {
  const server = http.createServer((req, res) => {
    req.resume();
    req.on('end', () => {
      res.writeHead(200);
      res.end();
    });
  });

  await new Promise((resolve) => server.listen(0, '127.0.0.1', resolve));
  const { port } = server.address();

  const session = new Session();
  session.connect();
  await session.post('Network.enable');

  try {
    await runHttpCases(session, port);
    await runFetchCases(session, port);
    if (common.hasCrypto) {
      await runHttp2Cases(session);
    }
    await session.post('Network.disable');
  } finally {
    session.disconnect();
    await new Promise((resolve) => server.close(resolve));
  }
}

main().then(common.mustCall());
