'use strict';

const {
  ObjectDefineProperties,
  PromisePrototypeThen,
  PromiseWithResolvers,
  Symbol,
  SymbolToStringTag,
} = primordials;

const {
  ERR_ILLEGAL_CONSTRUCTOR,
  ERR_INVALID_THIS,
} = require('internal/errors').codes;
const {
  addAbortAlgorithm,
  getAbortReason,
  isAborted,
  kEmptyObject,
  lazyDOMException,
  kEnumerableProperty,
  removeAbortAlgorithm,
  throwIfAborted,
} = require('internal/util');
const {
  validateAbortSignal,
  validateFunction,
} = require('internal/validators');
const {
  converters,
  createEnumConverter,
  createDictionaryConverter,
} = require('internal/webidl');
const dc = require('diagnostics_channel');

const locks = internalBinding('locks');
const { lock_stolen_symbol } = internalBinding('symbols');
const lockRequestStartChannel = dc.channel('locks.request.start');
const lockRequestQueueChannel = dc.channel('locks.request.queue');
const lockRequestGrantChannel = dc.channel('locks.request.grant');
const lockRequestMissChannel = dc.channel('locks.request.miss');
const lockRequestEndChannel = dc.channel('locks.request.end');

// Identifies a request that can be aborted. 0 is for all others.
let lastCancelId = 0;

const kName = Symbol('kName');
const kMode = Symbol('kMode');
const kConstructLock = Symbol('kConstructLock');
const kConstructLockManager = Symbol('kConstructLockManager');

// WebIDL dictionary LockOptions
const convertLockOptions = createDictionaryConverter('LockOptions', [
  {
    key: 'mode',
    converter: createEnumConverter('LockMode', [
      'shared',
      'exclusive',
    ]),
    defaultValue: () => 'exclusive',
  },
  {
    key: 'ifAvailable',
    converter: (value) => !!value,
    defaultValue: () => false,
  },
  {
    key: 'steal',
    converter: (value) => !!value,
    defaultValue: () => false,
  },
  {
    key: 'signal',
    converter: converters.object,
  },
]);

// https://w3c.github.io/web-locks/#api-lock
class Lock {
  constructor(symbol = undefined, name, mode) {
    if (symbol !== kConstructLock) {
      throw new ERR_ILLEGAL_CONSTRUCTOR();
    }
    this[kName] = name;
    this[kMode] = mode;
  }

  get name() {
    if (this instanceof Lock) {
      return this[kName];
    }
    throw new ERR_INVALID_THIS('Lock');
  }

  get mode() {
    if (this instanceof Lock) {
      return this[kMode];
    }
    throw new ERR_INVALID_THIS('Lock');
  }
}

ObjectDefineProperties(Lock.prototype, {
  name: kEnumerableProperty,
  mode: kEnumerableProperty,
  [SymbolToStringTag]: {
    __proto__: null,
    value: 'Lock',
    writable: false,
    enumerable: false,
    configurable: true,
  },
});

// All of the events of a request are published with the same message, so that
// subscribers can relate them to each other.
function createMessage(name, { mode, steal, ifAvailable }) {
  return { name, mode, steal, ifAvailable, outcome: undefined, error: undefined };
}

// The part of request() that comes after the validation. The message is only
// given if the start event was published.
async function requestLock(name, options, callback, message) {
  const { mode, ifAvailable, steal, signal } = options;
  // Whether the lock was granted, or not available, when it was requested.
  let isReady = false;
  let isUnavailable = false;
  let isCanceled = false;
  let outcome;
  let error;

  const publish = (channel) => {
    if (channel.hasSubscribers) {
      message ??= createMessage(name, options);
      message.outcome = outcome;
      message.error = error;
      channel.publish(message);
    }
  };

  // The callback is attached to a promise now, and not called when the lock is
  // granted, so that:
  // - It is never called before request() returns.
  // - It runs in the async context of this call, and not in that of the code
  //   that released the lock.
  // - The lock is held until a thenable that it returns is settled, even if
  //   that is not a promise.
  const { promise: granted, resolve: grant } = PromiseWithResolvers();
  const callbackResult = PromisePrototypeThen(granted, () => {
    // The signal can still be aborted between the grant and this call.
    if (isAborted(signal)) {
      isCanceled = true;
      throw getAbortReason(signal);
    }
    // If the lock was stolen before this call, the end event was already
    // published, and it is always the last one.
    if (outcome === undefined) {
      publish(isUnavailable ? lockRequestMissChannel : lockRequestGrantChannel);
    }
    return callback(isUnavailable ? null : new Lock(kConstructLock, name, mode));
  });
  // The argument is false if ifAvailable is true and the lock is not available.
  const onGranted = (isGranted) => {
    isReady = true;
    isUnavailable = !isGranted;
    grant();
    return callbackResult;
  };

  let cancelId = 0;
  let abortListener;
  if (signal) {
    cancelId = ++lastCancelId;
    // Does nothing if the lock was already granted.
    abortListener = () => {
      isCanceled = locks.cancel(cancelId, getAbortReason(signal));
    };
    addAbortAlgorithm(signal, abortListener);
  }

  try {
    const released = locks.request(name, mode, steal, ifAvailable, onGranted, cancelId);
    if (!isReady) {
      publish(lockRequestQueueChannel);
    }
    const result = await released;
    outcome = isUnavailable ? 'unavailable' : 'fulfilled';
    return result;
  } catch (err) {
    if (err === lock_stolen_symbol) {
      outcome = 'stolen';
      error = lazyDOMException('The operation was aborted', 'AbortError');
    } else {
      outcome = isCanceled ? 'aborted' : isUnavailable ? 'unavailable' : 'rejected';
      error = err;
    }
    throw error;
  } finally {
    if (signal) {
      removeAbortAlgorithm(signal, abortListener);
    }
    publish(lockRequestEndChannel);
  }
}

// https://w3c.github.io/web-locks/#api-lock-manager
class LockManager {
  constructor(symbol = undefined) {
    if (symbol !== kConstructLockManager) {
      throw new ERR_ILLEGAL_CONSTRUCTOR();
    }
  }

  /**
   * Request a Web Lock for a named resource.
   * @param {string} name - The name of the lock resource
   * @param {object} [options] - Lock options (optional)
   * @param {string} [options.mode] - Lock mode: 'exclusive' or 'shared' default is exclusive
   * @param {boolean} [options.ifAvailable] - Only grant if immediately available
   * @param {boolean} [options.steal] - Steal existing locks with same name
   * @param {AbortSignal} [options.signal] - Signal to abort pending lock request
   * @param {Function} [callback] - Function called when lock is granted
   * @returns {Promise} Promise that resolves when the lock is released
   * @throws {TypeError} When name is not a string or callback is not a function
   * @throws {DOMException} When validation fails or operation is not supported
   */
  // https://w3c.github.io/web-locks/#api-lock-manager-request
  async request(name, options, callback = undefined) {
    if (!(this instanceof LockManager)) {
      throw new ERR_INVALID_THIS('LockManager');
    }

    if (callback === undefined) {
      callback = options;
      options = undefined;
    }

    name = converters.DOMString(name);
    validateFunction(callback, 'callback');

    if (options === undefined || typeof options === 'function') {
      options = kEmptyObject;
    }

    // Convert LockOptions dictionary
    options = convertLockOptions(options);

    const { mode, ifAvailable, steal, signal } = options;

    validateAbortSignal(signal, 'options.signal');

    if (name[0] === '-') {
      // If name starts with U+002D HYPHEN-MINUS (-), then reject promise with a
      // "NotSupportedError" DOMException.
      throw lazyDOMException('Lock name may not start with hyphen',
                             'NotSupportedError');
    }

    if (ifAvailable === true && steal === true) {
      // If both options' steal dictionary member and option's
      // ifAvailable dictionary member are true, then reject promise with a
      // "NotSupportedError" DOMException.
      throw lazyDOMException('ifAvailable and steal are mutually exclusive',
                             'NotSupportedError');
    }

    if (mode !== locks.LOCK_MODE_EXCLUSIVE && steal === true) {
      // If options' steal dictionary member is true and options' mode
      // dictionary member is not "exclusive", then return a promise rejected
      // with a "NotSupportedError" DOMException.
      throw lazyDOMException(`mode: "${locks.LOCK_MODE_SHARED}" and steal are mutually exclusive`,
                             'NotSupportedError');
    }

    if (signal && (steal === true || ifAvailable === true)) {
      // If options' signal dictionary member is present, and either of
      // options' steal dictionary member or options' ifAvailable dictionary
      // member is true, then return a promise rejected with a
      // "NotSupportedError" DOMException.
      throw lazyDOMException('signal cannot be used with steal or ifAvailable',
                             'NotSupportedError');
    }

    throwIfAborted(signal);

    if (lockRequestStartChannel.hasSubscribers) {
      // The callback and all of the other events run with the stores that are
      // bound to the start channel.
      const message = createMessage(name, options);
      return lockRequestStartChannel.runStores(
        message, requestLock, undefined, name, options, callback, message);
    }
    return requestLock(name, options, callback);
  }

  /**
   * Query the current state of locks for all threads of the process.
   * @returns {Promise<{held: Array<object>, pending: Array<object>}>} Promise resolving to lock manager snapshot
   */
  // https://w3c.github.io/web-locks/#api-lock-manager-query
  async query() {
    if (this instanceof LockManager) {
      return locks.query();
    }
    throw new ERR_INVALID_THIS('LockManager');
  }
}

ObjectDefineProperties(LockManager.prototype, {
  request: kEnumerableProperty,
  query: kEnumerableProperty,
  [SymbolToStringTag]: {
    __proto__: null,
    value: 'LockManager',
    writable: false,
    enumerable: false,
    configurable: true,
  },
});

module.exports = {
  Lock,
  LockManager,
  locks: new LockManager(kConstructLockManager),
};
