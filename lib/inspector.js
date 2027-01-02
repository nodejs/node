'use strict';

const {
  Array,
  ArrayIsArray,
  JSONParse,
  JSONStringify,
  ObjectEntries,
  ObjectSetPrototypeOf,
  SafeMap,
  SafeSet,
  SafeWeakMap,
  StringPrototypeSplit,
  SymbolDispose,
} = primordials;

const {
  ERR_INSPECTOR_ALREADY_ACTIVATED,
  ERR_INSPECTOR_ALREADY_CONNECTED,
  ERR_INSPECTOR_ASYNC_DELIVERY_REQUIRED,
  ERR_INSPECTOR_CLOSED,
  ERR_INSPECTOR_COMMAND,
  ERR_INSPECTOR_NOT_AVAILABLE,
  ERR_INSPECTOR_NOT_CONNECTED,
  ERR_INSPECTOR_NOT_ACTIVE,
  ERR_INSPECTOR_NOT_WORKER,
  ERR_INSPECTOR_REMOTE_SESSION_REQUIRED,
} = require('internal/errors').codes;

const { isLoopback } = require('internal/net');

const { hasInspector } = internalBinding('config');
if (!hasInspector)
  throw new ERR_INSPECTOR_NOT_AVAILABLE();

const EventEmitter = require('events');
const { queueMicrotask } = require('internal/process/task_queues');
const { kEmptyObject } = require('internal/util');
const {
  isUint32,
  validateBoolean,
  validateFunction,
  validateInt32,
  validateObject,
  validateString,
} = require('internal/validators');
const { isMainThread } = require('worker_threads');
const { _debugEnd } = internalBinding('process_methods');
const {
  put,
} = require('internal/inspector/network_resources');

const {
  Connection,
  MainThreadConnection,
  open,
  url,
  isEnabled,
  waitForDebugger,
  console,
  emitProtocolEvent,
} = internalBinding('inspector');

// Protocol domains that are unsafe to serve on a same-thread session with
// asyncDelivery, because their messages are only usable before the session's
// event loop runs again.
// Other domains, such as Profiler and HeapProfiler, are not entirely safe on a
// same-thread session either, since code that the back-end runs, such as a
// Runtime.evaluate expression, can still post commands and re-enter it. A
// session that avoids re-entrance can use them safely, so they are not listed.
const kRemoteSessionDomains = new SafeSet([
  // Debugger lets V8 pause, and while it is paused the event loop does not
  // run, so Debugger.paused would arrive after its call frames are released.
  'Debugger',
  // NodeRuntime.waitingForDebugger is sent while inspector.waitForDebugger()
  // blocks the event loop, so it would only arrive after the wait ends.
  'NodeRuntime',
]);

function toNullProtoTree(value, seen = new SafeWeakMap()) {
  if (value === null || typeof value !== 'object') return value;

  if (seen.has(value)) {
    // Escape infinite recursion.
    return seen.get(value);
  }

  if (ArrayIsArray(value)) {
    const { length } = value;
    const arr = ObjectSetPrototypeOf(new Array(length), null);
    seen.set(value, arr);
    for (let i = 0; i < length; i++) {
      arr[i] = toNullProtoTree(value[i], seen);
    }
    return arr;
  }

  const clean = { __proto__: null };
  seen.set(value, clean);
  const entries = ObjectEntries(value);
  for (let i = 0; i < entries.length; i++) {
    const { 0: key, 1: value } = entries[i];
    clean[key] = toNullProtoTree(value, seen);
  }
  return clean;
}

class Session extends EventEmitter {
  #connection = null;
  #nextId = 1;
  #asyncDelivery = false;
  // A session inspects its own thread unless it is connected with
  // connectToMainThread().
  #sameThread = true;
  // Number of notification listeners running, which V8 may have called
  // synchronously.
  #notificationDepth = 0;
  #messageCallbacks = new SafeMap();

  /**
   * @param {{ asyncDelivery?: boolean }} [options]
   */
  constructor(options) {
    super(options);
    if (options !== undefined) {
      validateObject(options, 'options');
      if (options.asyncDelivery !== undefined) {
        validateBoolean(options.asyncDelivery, 'options.asyncDelivery');
        this.#asyncDelivery = options.asyncDelivery;
      }
    }
  }

  /**
   * Connects the session to the inspector back-end.
   * @returns {void}
   */
  connect() {
    if (this.#connection)
      throw new ERR_INSPECTOR_ALREADY_CONNECTED('The inspector session');
    this.#connection = new Connection((message) => this.#onMessage(message),
                                      this.#asyncDelivery);
    this.#sameThread = true;
  }

  /**
   * Connects the session to the main thread
   * inspector back-end.
   * @returns {void}
   */
  connectToMainThread() {
    if (isMainThread)
      throw new ERR_INSPECTOR_NOT_WORKER();
    if (this.#connection)
      throw new ERR_INSPECTOR_ALREADY_CONNECTED('The inspector session');
    this.#connection =
      new MainThreadConnection(
        (message) => queueMicrotask(() => this.#onMessage(message)));
    this.#sameThread = false;
  }

  #onMessage(message) {
    const parsed = JSONParse(message);
    try {
      if (parsed.id) {
        const callback = this.#messageCallbacks.get(parsed.id);
        this.#messageCallbacks.delete(parsed.id);
        if (callback) {
          if (parsed.error) {
            return callback(
              new ERR_INSPECTOR_COMMAND(parsed.error.code, parsed.error.message),
            );
          }

          callback(null, parsed.result);
        }
      } else {
        this.#notificationDepth++;
        try {
          this.emit(parsed.method, parsed);
          this.emit('inspectorNotification', parsed);
        } finally {
          this.#notificationDepth--;
        }
      }
    } catch (error) {
      process.emitWarning(error);
    }
  }

  /**
   * Posts a message to the inspector back-end.
   * @param {string} method
   * @param {Record<unknown, unknown>} [params]
   * @param {Function} [callback]
   * @returns {void}
   */
  post(method, params, callback) {
    validateString(method, 'method');
    if (!callback && typeof params === 'function') {
      callback = params;
      params = null;
    }
    if (params) {
      validateObject(params, 'params');
    }
    if (callback) {
      validateFunction(callback, 'callback');
    }

    if (!this.#connection) {
      throw new ERR_INSPECTOR_NOT_CONNECTED();
    }
    if (this.#sameThread) {
      if (this.#asyncDelivery) {
        const domain = StringPrototypeSplit(method, '.', 1)[0];
        if (kRemoteSessionDomains.has(domain)) {
          throw new ERR_INSPECTOR_REMOTE_SESSION_REQUIRED(domain);
        }
      } else if (params?.reportProgress === true) {
        // Progress notifications are sent while V8 takes a heap snapshot,
        // where calling into JavaScript is forbidden.
        // Refs: https://github.com/nodejs/node/issues/44634
        throw new ERR_INSPECTOR_ASYNC_DELIVERY_REQUIRED(
          `${method} with reportProgress`);
      }
    }
    const id = this.#nextId++;
    const message = { id, method };
    if (params) {
      message.params = params;
    }
    if (callback) {
      this.#messageCallbacks.set(id, callback);
    }
    this.#connection.dispatch(JSONStringify(toNullProtoTree(message)));
  }

  /**
   * Immediately closes the session, all pending
   * message callbacks will be called with an
   * error.
   * @returns {void}
   */
  disconnect() {
    if (!this.#connection)
      return;
    if (this.#notificationDepth > 0 && this.#sameThread &&
        !this.#asyncDelivery) {
      // V8 can keep using the session after it sends a notification. A
      // response is the last message of a command, so a response callback
      // can disconnect.
      // TODO(legendecas): A listener can also disconnect another same-thread
      // session, which releases state shared by the isolate, such as the heap
      // object ids that V8 iterates while sending HeapProfiler.heapStatsUpdate.
      // Counting listeners per thread instead of per session would catch that
      // too.
      throw new ERR_INSPECTOR_ASYNC_DELIVERY_REQUIRED(
        'session.disconnect() in a notification listener');
    }
    this.#connection.disconnect();
    this.#connection = null;
    const remainingCallbacks = this.#messageCallbacks.values();
    for (const callback of remainingCallbacks) {
      process.nextTick(callback, new ERR_INSPECTOR_CLOSED());
    }
    this.#messageCallbacks.clear();
    this.#nextId = 1;
  }
}

/**
 * Activates inspector on host and port.
 * @param {number} [port]
 * @param {string} [host]
 * @param {boolean} [wait]
 * @returns {void}
 */
function inspectorOpen(port, host, wait) {
  if (isEnabled()) {
    throw new ERR_INSPECTOR_ALREADY_ACTIVATED();
  }
  // inspectorOpen() currently does not typecheck its arguments and adding
  // such checks would be a potentially breaking change. However, the native
  // open() function requires the port to fit into a 16-bit unsigned integer,
  // causing an integer overflow otherwise, so we at least need to prevent that.
  if (isUint32(port)) {
    validateInt32(port, 'port', 0, 65535);
  }
  if (host && !isLoopback(host)) {
    process.emitWarning(
      'Binding the inspector to a public IP with an open port is insecure, ' +
        'as it allows external hosts to connect to the inspector ' +
        'and perform a remote code execution attack. ' +
        'Documentation can be found at ' +
      'https://nodejs.org/api/cli.html#--inspecthostport',
      'SecurityWarning',
    );
  }

  open(port, host);
  if (wait)
    waitForDebugger();

  return { __proto__: null, [SymbolDispose]() { _debugEnd(); } };
}

/**
 * Blocks until a client (existing or connected later)
 * has sent the `Runtime.runIfWaitingForDebugger`
 * command.
 * @returns {void}
 */
function inspectorWaitForDebugger() {
  if (!waitForDebugger())
    throw new ERR_INSPECTOR_NOT_ACTIVE();
}

function broadcastToFrontend(eventName, params = kEmptyObject) {
  validateString(eventName, 'eventName');
  validateObject(params, 'params');
  emitProtocolEvent(eventName, params);
}

const Network = {
  requestWillBeSent: (params) => broadcastToFrontend('Network.requestWillBeSent', params),
  responseReceived: (params) => broadcastToFrontend('Network.responseReceived', params),
  loadingFinished: (params) => broadcastToFrontend('Network.loadingFinished', params),
  loadingFailed: (params) => broadcastToFrontend('Network.loadingFailed', params),
  dataSent: (params) => broadcastToFrontend('Network.dataSent', params),
  dataReceived: (params) => broadcastToFrontend('Network.dataReceived', params),
  webSocketCreated: (params) => broadcastToFrontend('Network.webSocketCreated', params),
  webSocketClosed: (params) => broadcastToFrontend('Network.webSocketClosed', params),
  webSocketHandshakeResponseReceived:
    (params) => broadcastToFrontend('Network.webSocketHandshakeResponseReceived', params),
};

const NetworkResources = {
  put,
};

const DOMStorage = {
  domStorageItemAdded: (params) => broadcastToFrontend('DOMStorage.domStorageItemAdded', params),
  domStorageItemRemoved: (params) => broadcastToFrontend('DOMStorage.domStorageItemRemoved', params),
  domStorageItemUpdated: (params) => broadcastToFrontend('DOMStorage.domStorageItemUpdated', params),
  domStorageItemsCleared: (params) => broadcastToFrontend('DOMStorage.domStorageItemsCleared', params),
  // Pseudo-event: not part of the CDP DOMStorage domain.
  // Call DOMStorageAgent::registerStorage in inspector/dom_storage_agent.cc.
  registerStorage: (params) => broadcastToFrontend('DOMStorage.registerStorage', params),
};

module.exports = {
  open: inspectorOpen,
  close: _debugEnd,
  url,
  waitForDebugger: inspectorWaitForDebugger,
  console,
  Session,
  Network,
  NetworkResources,
  DOMStorage,
};
