// Flags: --inspect=0 --experimental-network-inspection
'use strict';
const common = require('../common');
common.skipIfInspectorDisabled();

const assert = require('node:assert');
const { once } = require('node:events');
const http = require('node:http');
const { Session } = require('node:inspector/promises');

const kTextReq = JSON.stringify({ side: 'request', msg: 'hello 世界' });
const kTextRes = JSON.stringify({ side: 'response', ok: true });
const kBinReq = Buffer.from([0x00, 0xff, 0xc3, 0x28, 0x80, 0xfe]);
const kBinRes = Buffer.from([0xde, 0xad, 0xbe, 0xef, 0x01, 0x99]);
const kGetRes = JSON.stringify({ side: 'get-response', ok: true });
const kJson = { 'content-type': 'application/json; charset=utf-8' };
const kBin = { 'content-type': 'application/octet-stream' };

const getBody = (s, requestId) => s.post('Network.getResponseBody', { requestId });
const getPost = (s, requestId) => s.post('Network.getRequestPostData', { requestId });

async function track(session, execute) {
  const sent = once(session, 'Network.requestWillBeSent');
  const finished = once(session, 'Network.loadingFinished');
  await execute();
  const [[{ params }]] = await Promise.all([sent, finished]);
  return params.requestId;
}

const sendHttp = (session, port, { path, method, headers, body }) => track(session, () =>
  new Promise((resolve, reject) => {
    const reqHeaders = body !== undefined ? { ...headers, 'content-length': Buffer.byteLength(body) } : headers;
    const req = http.request({ host: common.localhostIPv4, port, path, method, headers: reqHeaders }, (res) => {
      res.resume().once('end', resolve);
    });
    req.on('error', reject).end(body);
  }));

const sendFetch = (session, port, { path, method, headers, body }) => track(session, async () => {
  const res = await fetch(`http://${common.localhostIPv4}:${port}${path}`, { method, headers, body });
  await res.arrayBuffer();
});

const sendHttp2 = (session, client, { path, method, headers, body }) => track(session, () =>
  new Promise((resolve, reject) => {
    const req = client.request({ ':method': method, ':path': path, ...headers });
    req.on('error', reject).resume().once('end', resolve);
    req.end(body);
  }));

async function runSuite(session, send) {
  // Text POST: getResponseBody -> getRequestPostData -> getResponseBody.
  const textId = await send({ path: '/text', method: 'POST', headers: kJson, body: kTextReq });
  assert.deepStrictEqual(await getBody(session, textId), { body: kTextRes, base64Encoded: false });
  assert.deepStrictEqual(await getPost(session, textId), { postData: kTextReq, base64Encoded: false });
  assert.deepStrictEqual(await getBody(session, textId), { body: kTextRes, base64Encoded: false });

  // Binary POST: getRequestPostData -> getResponseBody -> getRequestPostData.
  const binId = await send({ path: '/binary', method: 'POST', headers: kBin, body: kBinReq });
  const binPost = { postData: kBinReq.toString('base64'), base64Encoded: true };
  assert.deepStrictEqual(await getPost(session, binId), binPost);
  assert.deepStrictEqual(await getBody(session, binId), { body: kBinRes.toString('base64'), base64Encoded: true });
  const binPost2 = await getPost(session, binId);
  assert.deepStrictEqual(binPost2, binPost);
  assert.deepStrictEqual(Buffer.from(binPost2.postData, 'base64'), kBinReq);

  // GET without request body: repeated getResponseBody.
  const getId = await send({ path: '/get', method: 'GET', headers: {} });
  assert.deepStrictEqual(await getBody(session, getId), { body: kGetRes, base64Encoded: false });
  assert.deepStrictEqual(await getBody(session, getId), { body: kGetRes, base64Encoded: false });
}

async function runFifoEviction(port) {
  const session = new Session();
  session.connect();
  try {
    await session.post('Network.enable', { maxTotalBufferSize: 20, maxResourceBufferSize: 20 });
    const h = { 'content-type': 'text/plain; charset=utf-8' };
    const post = (t) => sendHttp(session, port, { path: `/fifo/${t}`, method: 'POST', headers: h, body: `req-${t}` });

    // A (10B) + B (10B) fits within 20B; reading A preserves accounting and FIFO order.
    const reqA = await post('a');
    assert.deepStrictEqual(await getBody(session, reqA), { body: 'res-a', base64Encoded: false });
    assert.deepStrictEqual(await getPost(session, reqA), { postData: 'req-a', base64Encoded: false });
    const reqB = await post('b');
    assert.deepStrictEqual(await getBody(session, reqA), { body: 'res-a', base64Encoded: false });

    // C (10B) exceeds 20B and evicts A while B and C remain readable.
    const reqC = await post('c');
    const notFound = { code: 'ERR_INSPECTOR_COMMAND', message: /-32602: Request not found/ };
    await assert.rejects(getPost(session, reqA), notFound);
    await assert.rejects(getBody(session, reqA), notFound);
    for (const [id, tag] of [[reqB, 'b'], [reqC, 'c']]) {
      assert.deepStrictEqual(await getBody(session, id), { body: `res-${tag}`, base64Encoded: false });
      assert.deepStrictEqual(await getPost(session, id), { postData: `req-${tag}`, base64Encoded: false });
    }
    await session.post('Network.disable');
  } finally {
    session.disconnect();
  }
}

function handleRoute(url, respond) {
  if (url === '/text') respond(200, kJson, kTextRes);
  else if (url === '/binary') respond(200, kBin, kBinRes);
  else if (url === '/get') respond(200, kJson, kGetRes);
  else if (url.startsWith('/fifo/')) respond(200, { 'content-type': 'text/plain; charset=utf-8' }, `res-${url.slice(6)}`);
  else respond(404, {}, 'not found');
}

async function runHttp2(session) {
  const http2 = require('node:http2');
  const server = http2.createServer();
  server.on('stream', (stream, headers) => {
    stream.on('data', () => {}).on('end', () => handleRoute(headers[':path'], (s, h, b) => {
      stream.respond({ ':status': s, ...h }); stream.end(b);
    }));
  });
  await new Promise((r) => server.listen(0, common.localhostIPv4, r));
  let client;
  try {
    client = http2.connect(`http://${common.localhostIPv4}:${server.address().port}`);
    await runSuite(session, (opts) => sendHttp2(session, client, opts));
  } finally {
    client?.close();
    await new Promise((r) => server.close(r));
  }
}

async function main() {
  const server = http.createServer((req, res) => {
    req.resume().on('end', () => handleRoute(req.url, (s, h, b) => { res.writeHead(s, h); res.end(b); }));
  });
  await new Promise((r) => server.listen(0, common.localhostIPv4, r));
  try {
    const { port } = server.address();
    const session = new Session();
    session.connect();
    try {
      await session.post('Network.enable');
      await runSuite(session, (opts) => sendHttp(session, port, opts));
      await runSuite(session, (opts) => sendFetch(session, port, opts));
      if (common.hasCrypto) await runHttp2(session);
      await session.post('Network.disable');
    } finally {
      session.disconnect();
    }
    await runFifoEviction(port);
  } finally {
    server.closeAllConnections();
    await new Promise((r) => server.close(r));
  }
}

main().then(common.mustCall());
