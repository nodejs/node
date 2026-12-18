// Flags: --inspect=0 --experimental-network-inspection --experimental-storage-inspection
'use strict';
const common = require('../common');

common.skipIfInspectorDisabled();

const inspector = require('node:inspector/promises');
const assert = require('node:assert');

function omit(object, ...keys) {
  const copy = { ...object };
  for (const key of keys) {
    delete copy[key];
  }
  return copy;
}

function networkRequest(overrides = {}) {
  return {
    requestId: 'request-id',
    timestamp: 1000,
    wallTime: 1000,
    request: {
      url: 'https://nodejs.org/en',
      method: 'GET',
      headers: {},
    },
    ...overrides,
  };
}

function networkResponse(overrides = {}) {
  return {
    requestId: 'response-id',
    timestamp: 1000,
    type: 'Other',
    response: {
      url: 'https://nodejs.org/en',
      status: 200,
      statusText: 'OK',
      headers: {},
    },
    ...overrides,
  };
}

function loadingFailed(overrides = {}) {
  return {
    requestId: 'loading-failed-id',
    timestamp: 1000,
    type: 'Document',
    errorText: 'Failed to load resource',
    ...overrides,
  };
}

function loadingFinished(overrides = {}) {
  return {
    requestId: 'loading-finished-id',
    timestamp: 1000,
    ...overrides,
  };
}

function webSocketCreated(overrides = {}) {
  return {
    requestId: 'websocket-created-id',
    url: 'ws://example.com:8080',
    ...overrides,
  };
}

function webSocketClosed(overrides = {}) {
  return {
    requestId: 'websocket-closed-id',
    timestamp: 1000,
    ...overrides,
  };
}

function webSocketRequest(overrides = {}) {
  return {
    requestId: 'websocket-request-id',
    timestamp: 1000,
    wallTime: 1000,
    request: {
      headers: {},
    },
    ...overrides,
  };
}

function webSocketResponse(overrides = {}) {
  return {
    requestId: 'websocket-response-id',
    timestamp: 1000,
    response: {
      status: 101,
      statusText: 'Switching Protocols',
      headers: {},
    },
    ...overrides,
  };
}

function webSocketFrame(overrides = {}) {
  return {
    requestId: 'websocket-frame-id',
    timestamp: 1000,
    response: {
      opcode: 1,
      mask: false,
      payloadData: 'hello',
    },
    ...overrides,
  };
}

function storageId(overrides = {}) {
  return {
    securityOrigin: '',
    isLocalStorage: true,
    storageKey: 'node-inspector://default-dom-storage',
    ...overrides,
  };
}

function domStorageItemAdded(overrides = {}) {
  return {
    storageId: storageId(),
    key: 'testKey',
    newValue: 'testValue',
    ...overrides,
  };
}

function domStorageItemRemoved(overrides = {}) {
  return {
    storageId: storageId(),
    key: 'testKey',
    ...overrides,
  };
}

function domStorageItemUpdated(overrides = {}) {
  return {
    storageId: storageId(),
    key: 'testKey',
    oldValue: 'oldValue',
    newValue: 'newValue',
    ...overrides,
  };
}

function registerStorage(overrides = {}) {
  return {
    isLocalStorage: true,
    storageMap: {},
    ...overrides,
  };
}

const NETWORK_ERROR_CASES = [
  [
    'requestWillBeSent',
    omit(networkRequest(), 'requestId'),
    'Missing requestId in event',
  ],
  [
    'requestWillBeSent',
    omit(networkRequest(), 'timestamp'),
    'Missing timestamp in event',
  ],
  [
    'requestWillBeSent',
    omit(networkRequest(), 'wallTime'),
    'Missing wallTime in event',
  ],
  [
    'requestWillBeSent',
    omit(networkRequest(), 'request'),
    'Missing request in event',
  ],
  [
    'requestWillBeSent',
    networkRequest({ request: omit(networkRequest().request, 'url') }),
    'Missing request.url in event',
  ],
  [
    'requestWillBeSent',
    networkRequest({ request: omit(networkRequest().request, 'method') }),
    'Missing request.method in event',
  ],
  [
    'requestWillBeSent',
    networkRequest({ request: omit(networkRequest().request, 'headers') }),
    'Missing request.headers in event',
  ],

  [
    'responseReceived',
    omit(networkResponse(), 'requestId'),
    'Missing requestId in event',
  ],
  [
    'responseReceived',
    omit(networkResponse(), 'timestamp'),
    'Missing timestamp in event',
  ],
  [
    'responseReceived',
    omit(networkResponse(), 'type'),
    'Missing type in event',
  ],
  [
    'responseReceived',
    omit(networkResponse(), 'response'),
    'Missing response in event',
  ],
  [
    'responseReceived',
    networkResponse({ response: omit(networkResponse().response, 'url') }),
    'Missing response.url in event',
  ],
  [
    'responseReceived',
    networkResponse({ response: omit(networkResponse().response, 'status') }),
    'Missing response.status in event',
  ],
  [
    'responseReceived',
    networkResponse({
      response: omit(networkResponse().response, 'statusText'),
    }),
    'Missing response.statusText in event',
  ],
  [
    'responseReceived',
    networkResponse({ response: omit(networkResponse().response, 'headers') }),
    'Missing response.headers in event',
  ],
  [
    'responseReceived',
    networkResponse({
      response: { ...networkResponse().response, headers: { host: 1 } },
    }),
    'Invalid header value in event',
  ],

  [
    'loadingFailed',
    omit(loadingFailed(), 'requestId'),
    'Missing requestId in event',
  ],
  [
    'loadingFailed',
    omit(loadingFailed(), 'timestamp'),
    'Missing timestamp in event',
  ],
  ['loadingFailed', omit(loadingFailed(), 'type'), 'Missing type in event'],
  [
    'loadingFailed',
    omit(loadingFailed(), 'errorText'),
    'Missing errorText in event',
  ],

  [
    'loadingFinished',
    omit(loadingFinished(), 'requestId'),
    'Missing requestId in event',
  ],
  [
    'loadingFinished',
    omit(loadingFinished(), 'timestamp'),
    'Missing timestamp in event',
  ],

  [
    'webSocketCreated',
    omit(webSocketCreated(), 'requestId'),
    'Missing requestId in event',
  ],
  ['webSocketCreated', omit(webSocketCreated(), 'url'), 'Missing url in event'],

  [
    'webSocketWillSendHandshakeRequest',
    omit(webSocketRequest(), 'requestId'),
    'Missing requestId in event',
  ],
  [
    'webSocketWillSendHandshakeRequest',
    omit(webSocketRequest(), 'timestamp'),
    'Missing timestamp in event',
  ],
  [
    'webSocketWillSendHandshakeRequest',
    omit(webSocketRequest(), 'wallTime'),
    'Missing wallTime in event',
  ],
  [
    'webSocketWillSendHandshakeRequest',
    omit(webSocketRequest(), 'request'),
    'Missing request in event',
  ],
  [
    'webSocketWillSendHandshakeRequest',
    webSocketRequest({
      request: omit(webSocketRequest().request, 'headers'),
    }),
    'Missing request.headers in event',
  ],
  [
    'webSocketWillSendHandshakeRequest',
    webSocketRequest({
      request: { headers: { upgrade: 1 } },
    }),
    'Invalid header value in event',
  ],

  [
    'webSocketClosed',
    omit(webSocketClosed(), 'requestId'),
    'Missing requestId in event',
  ],
  [
    'webSocketClosed',
    omit(webSocketClosed(), 'timestamp'),
    'Missing timestamp in event',
  ],

  [
    'webSocketHandshakeResponseReceived',
    omit(webSocketResponse(), 'requestId'),
    'Missing requestId in event',
  ],
  [
    'webSocketHandshakeResponseReceived',
    omit(webSocketResponse(), 'timestamp'),
    'Missing timestamp in event',
  ],
  [
    'webSocketHandshakeResponseReceived',
    omit(webSocketResponse(), 'response'),
    'Missing response in event',
  ],
  [
    'webSocketHandshakeResponseReceived',
    webSocketResponse({
      response: omit(webSocketResponse().response, 'status'),
    }),
    'Missing response.status in event',
  ],
  [
    'webSocketHandshakeResponseReceived',
    webSocketResponse({
      response: omit(webSocketResponse().response, 'statusText'),
    }),
    'Missing response.statusText in event',
  ],
  [
    'webSocketHandshakeResponseReceived',
    webSocketResponse({
      response: omit(webSocketResponse().response, 'headers'),
    }),
    'Missing response.headers in event',
  ],

  [
    'webSocketFrameReceived',
    omit(webSocketFrame(), 'requestId'),
    'Missing requestId in event',
  ],
  [
    'webSocketFrameReceived',
    omit(webSocketFrame(), 'timestamp'),
    'Missing timestamp in event',
  ],
  [
    'webSocketFrameReceived',
    omit(webSocketFrame(), 'response'),
    'Missing response in event',
  ],
  [
    'webSocketFrameReceived',
    webSocketFrame({
      response: omit(webSocketFrame().response, 'opcode'),
    }),
    'Missing response.opcode in event',
  ],
  [
    'webSocketFrameReceived',
    webSocketFrame({
      response: omit(webSocketFrame().response, 'mask'),
    }),
    'Missing response.mask in event',
  ],
  [
    'webSocketFrameReceived',
    webSocketFrame({
      response: omit(webSocketFrame().response, 'payloadData'),
    }),
    'Missing response.payloadData in event',
  ],
  [
    'webSocketFrameSent',
    omit(webSocketFrame(), 'requestId'),
    'Missing requestId in event',
  ],
  [
    'webSocketFrameSent',
    omit(webSocketFrame(), 'timestamp'),
    'Missing timestamp in event',
  ],
  [
    'webSocketFrameSent',
    omit(webSocketFrame(), 'response'),
    'Missing response in event',
  ],
  [
    'webSocketFrameSent',
    webSocketFrame({
      response: omit(webSocketFrame().response, 'opcode'),
    }),
    'Missing response.opcode in event',
  ],
  [
    'webSocketFrameSent',
    webSocketFrame({
      response: omit(webSocketFrame().response, 'mask'),
    }),
    'Missing response.mask in event',
  ],
  [
    'webSocketFrameSent',
    webSocketFrame({
      response: omit(webSocketFrame().response, 'payloadData'),
    }),
    'Missing response.payloadData in event',
  ],
];

const DOM_STORAGE_ERROR_CASES = [
  [
    'domStorageItemAdded',
    omit(domStorageItemAdded(), 'storageId'),
    'Missing storageId in event',
  ],
  [
    'domStorageItemAdded',
    domStorageItemAdded({ storageId: omit(storageId(), 'securityOrigin') }),
    'Missing securityOrigin in storageId',
  ],
  [
    'domStorageItemAdded',
    domStorageItemAdded({ storageId: omit(storageId(), 'storageKey') }),
    'Missing storageKey in storageId',
  ],
  [
    'domStorageItemAdded',
    omit(domStorageItemAdded(), 'key'),
    'Missing key in event',
  ],
  [
    'domStorageItemAdded',
    omit(domStorageItemAdded(), 'newValue'),
    'Missing newValue in event',
  ],

  [
    'domStorageItemRemoved',
    omit(domStorageItemRemoved(), 'storageId'),
    'Missing storageId in event',
  ],
  [
    'domStorageItemRemoved',
    omit(domStorageItemRemoved(), 'key'),
    'Missing key in event',
  ],

  [
    'domStorageItemUpdated',
    omit(domStorageItemUpdated(), 'storageId'),
    'Missing storageId in event',
  ],
  [
    'domStorageItemUpdated',
    omit(domStorageItemUpdated(), 'key'),
    'Missing key in event',
  ],
  [
    'domStorageItemUpdated',
    omit(domStorageItemUpdated(), 'oldValue'),
    'Missing oldValue in event',
  ],
  [
    'domStorageItemUpdated',
    omit(domStorageItemUpdated(), 'newValue'),
    'Missing newValue in event',
  ],

  ['domStorageItemsCleared', {}, 'Missing storageId in event'],

  [
    'registerStorage',
    omit(registerStorage(), 'isLocalStorage'),
    'Missing isLocalStorage in event',
  ],
  [
    'registerStorage',
    omit(registerStorage(), 'storageMap'),
    'Missing storageMap in event',
  ],
  [
    'registerStorage',
    registerStorage({
      storageMap: new Proxy(
        {},
        {
          ownKeys() {
            throw new Error('boom');
          },
        },
      ),
    }),
    'Failed to get property names from storageMap',
  ],
  [
    'registerStorage',
    registerStorage({
      storageMap: new Proxy(
        { testKey: 'testValue' },
        {
          get(target, property, receiver) {
            if (property === 'testKey') throw new Error('boom');
            return Reflect.get(target, property, receiver);
          },
        },
      ),
    }),
    'Failed to get value from storageMap',
  ],
];

const DATA_SENT_REQUEST_ID = 'data-sent-id';
const DATA_SENT_ERROR_CASES = [
  [{ finished: false }, 'Missing requestId in event'],
  [{ requestId: DATA_SENT_REQUEST_ID }, 'Missing timestamp in event'],
  [
    { requestId: DATA_SENT_REQUEST_ID, timestamp: 1000 },
    'Missing dataLength in event',
  ],
  [
    { requestId: DATA_SENT_REQUEST_ID, timestamp: 1000, dataLength: 1 },
    'Missing data in event',
  ],
  [
    {
      requestId: DATA_SENT_REQUEST_ID,
      timestamp: 1000,
      dataLength: 1,
      data: {},
    },
    'Expected data to be Uint8Array in event',
  ],
];

const DATA_RECEIVED_ERROR_CASES = [
  [{}, 'Missing requestId in event'],
  [{ requestId: 'data-received-id' }, 'Missing timestamp in event'],
  [
    { requestId: 'data-received-id', timestamp: 1000 },
    'Missing dataLength in event',
  ],
  [
    { requestId: 'data-received-id', timestamp: 1000, dataLength: 1 },
    'Missing encodedDataLength in event',
  ],
  [
    {
      requestId: 'data-received-id',
      timestamp: 1000,
      dataLength: 1,
      encodedDataLength: 1,
    },
    'Missing data in event',
  ],
  [
    {
      requestId: 'data-received-id',
      timestamp: 1000,
      dataLength: 1,
      encodedDataLength: 1,
      data: {},
    },
    'Expected data to be Uint8Array in event',
  ],
];

function assertEventErrors(domain, name, params, message) {
  assert.throws(
    () => inspector[domain][name](params),
    {
      message,
    },
    `Expected ${domain}.${name} to throw`,
  );
}

function startRequest(requestId) {
  inspector.Network.requestWillBeSent(networkRequest({ requestId }));
}

(async () => {
  const session = new inspector.Session();
  session.connect();

  await session.post('Network.enable');
  await session.post('DOMStorage.enable');

  for (const [name, params, message] of NETWORK_ERROR_CASES) {
    assertEventErrors('Network', name, params, message);
  }

  startRequest(DATA_SENT_REQUEST_ID);
  for (const [params, message] of DATA_SENT_ERROR_CASES) {
    assertEventErrors('Network', 'dataSent', params, message);
  }

  for (const [params, message] of DATA_RECEIVED_ERROR_CASES) {
    assertEventErrors('Network', 'dataReceived', params, message);
  }

  for (const [name, params, message] of DOM_STORAGE_ERROR_CASES) {
    assertEventErrors('DOMStorage', name, params, message);
  }

  // A throwing initiator getter must surface its error without emitting an event.
  const onUnexpectedWsCreated = common.mustNotCall();
  const onUnexpectedReqWillBeSent = common.mustNotCall();
  session.on('Network.webSocketCreated', onUnexpectedWsCreated);
  session.on('Network.requestWillBeSent', onUnexpectedReqWillBeSent);
  const throwingInitiatorParams = webSocketCreated();
  Object.defineProperty(throwingInitiatorParams, 'initiator', {
    get() {
      throw new Error('initiator getter boom');
    },
  });
  assert.throws(
    () => inspector.Network.webSocketCreated(throwingInitiatorParams),
    { message: 'initiator getter boom' },
  );
  const throwingReqParams = networkRequest();
  Object.defineProperty(throwingReqParams, 'initiator', {
    get() {
      throw new Error('req initiator getter boom');
    },
  });
  assert.throws(
    () => inspector.Network.requestWillBeSent(throwingReqParams),
    { message: 'req initiator getter boom' },
  );
  session.off('Network.webSocketCreated', onUnexpectedWsCreated);
  session.off('Network.requestWillBeSent', onUnexpectedReqWillBeSent);

  // WebSocket lifecycle events for an unknown requestId must be ignored cleanly.
  const onOrphan = common.mustNotCall();
  session.on('Network.webSocketWillSendHandshakeRequest', onOrphan);
  session.on('Network.webSocketHandshakeResponseReceived', onOrphan);
  session.on('Network.webSocketFrameReceived', onOrphan);
  session.on('Network.webSocketFrameSent', onOrphan);
  session.on('Network.webSocketClosed', onOrphan);
  inspector.Network.webSocketWillSendHandshakeRequest(webSocketRequest({ requestId: 'unknown-ws' }));
  inspector.Network.webSocketHandshakeResponseReceived(webSocketResponse({ requestId: 'unknown-ws' }));
  inspector.Network.webSocketFrameReceived(webSocketFrame({ requestId: 'unknown-ws' }));
  inspector.Network.webSocketFrameSent(webSocketFrame({ requestId: 'unknown-ws' }));
  inspector.Network.webSocketClosed(webSocketClosed({ requestId: 'unknown-ws' }));
  session.off('Network.webSocketWillSendHandshakeRequest', onOrphan);
  session.off('Network.webSocketHandshakeResponseReceived', onOrphan);
  session.off('Network.webSocketFrameReceived', onOrphan);
  session.off('Network.webSocketFrameSent', onOrphan);
  session.off('Network.webSocketClosed', onOrphan);
})().then(common.mustCall());
