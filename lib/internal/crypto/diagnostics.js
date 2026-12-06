'use strict';

const {
  ErrorCaptureStackTrace,
} = primordials;

const {
  KeyObjectHandle,
  kKeyFormatJWK,
  kKeyTypePrivate,
  kKeyTypePublic,
} = internalBinding('crypto');

const dc = require('diagnostics_channel');
const {
  cloneAlgorithm,
  createPublicKey,
  getAsymmetricKeyDetails,
  getCryptoKeyAlgorithm,
  getCryptoKeyType,
  getKeyObjectHandle,
  isCryptoKey,
} = require('internal/crypto/keys');
const {
  jobPromiseThen,
} = require('internal/crypto/util');

const asymmetricOperationChannel = dc.channel('crypto.asymmetric.operation');

// Operations are published only after they succeed. Synchronous operations
// publish while the caller is still on the stack, so `stack` is undefined.
// Asynchronous operations capture the stack of the call when the channel has
// subscribers at that time, and publish it with the message when the operation
// succeeds. Operations that are called while the channel has no subscribers
// are not published.

function createMessage(api, operation, algorithm, details, stack) {
  return {
    api,
    operation,
    algorithm,
    details,
    stack,
  };
}

// Captures the stack of the current call, omitting `caller`, which is the
// public method that was called, and the frames above it.
function captureStack(caller) {
  const holder = {};
  ErrorCaptureStackTrace(holder, caller);
  return holder.stack;
}

function publishMessage(message) {
  if (message !== undefined)
    asymmetricOperationChannel.publish(message);
}

// Loads the key of a node:crypto operation once, so that the operation and
// the message use the same key. `prepared` is the result of
// preparePrivateKey() or preparePublicOrPrivateKey(), and `keyType` is
// 'private' for keys that were prepared with preparePrivateKey(). While the
// channel has subscribers, keys that are not passed as a KeyObject are loaded
// into a KeyObjectHandle, which is returned as `data` in place of the other
// fields. Pass the result to the operation, and its `data` to
// publishNodeKeyOperation() or captureNodeKeyOperation(). Call this right
// before the operation, after all options have been read, so that the key is
// loaded only if the operation runs.
function loadObservedKey(keyType, prepared) {
  if (!asymmetricOperationChannel.hasSubscribers ||
      prepared.data instanceof KeyObjectHandle) {
    return prepared;
  }
  const { data, format, type, passphrase, namedCurve } = prepared;
  const handle = new KeyObjectHandle();
  handle.init(keyType === 'private' ? kKeyTypePrivate : kKeyTypePublic,
              data, format ?? null, type ?? null, passphrase ?? null,
              namedCurve ?? null);
  return { data: handle };
}

function createNodeKeyMessage(operation, handle, stack) {
  const algorithm = handle.getAsymmetricKeyType();
  return createMessage('node', operation, algorithm,
                       { ...getAsymmetricKeyDetails(handle, algorithm) },
                       stack);
}

// Publishes a synchronous node:crypto operation that used an asymmetric key.
// `data` is the key data returned by loadObservedKey(). Call this after the
// operation succeeded.
function publishNodeKeyOperation(operation, data) {
  if (asymmetricOperationChannel.hasSubscribers &&
      data instanceof KeyObjectHandle) {
    publishMessage(createNodeKeyMessage(operation, data, undefined));
  }
}

// Prepares the message for an asynchronous node:crypto operation that uses an
// asymmetric key. `data` is the key data returned by loadObservedKey(). Call
// this from the public method `caller`, and pass the result to
// publishCapturedOperation() when the operation succeeds.
function captureNodeKeyOperation(caller, operation, data) {
  if (!asymmetricOperationChannel.hasSubscribers ||
      !(data instanceof KeyObjectHandle)) {
    return undefined;
  }
  return createNodeKeyMessage(operation, data, captureStack(caller));
}

// Publishes a synchronous node:crypto operation for which the key type and
// curve are already known, such as the methods of DiffieHellman and ECDH
// objects. Call this after the operation succeeded.
function publishNodeOperation(operation, algorithm, namedCurve) {
  if (asymmetricOperationChannel.hasSubscribers) {
    publishMessage(createMessage('node', operation, algorithm,
                                 namedCurve !== undefined ?
                                   { namedCurve } : {},
                                 undefined));
  }
}

// Returns whether a node:crypto key pair generation should be published, and
// the stack to publish with it for asynchronous generation. Call this from
// the public method `caller` and pass the result to
// publishNodeGenerateKeyPair() when the key pair was generated.
function captureNodeGenerateKeyPair(caller, async) {
  if (!asymmetricOperationChannel.hasSubscribers)
    return undefined;
  return { stack: async ? captureStack(caller) : undefined };
}

// Publishes a generated node:crypto key pair with the asymmetricKeyDetails of
// its public key, which include the parameters that OpenSSL chose. The public
// key is the value that the key generation job returned, with `format` and
// `type` as returned by parsePublicKeyEncoding(), or undefined when no
// encoding was requested.
function publishNodeGenerateKeyPair(captured, publicKey, format, type) {
  if (captured === undefined)
    return;

  let handle = publicKey;
  if (format === kKeyFormatJWK) {
    handle = getKeyObjectHandle(
      createPublicKey({ key: publicKey, format: 'jwk' }));
  } else if (typeof publicKey === 'string') {
    // PEM
    handle = getKeyObjectHandle(createPublicKey(publicKey));
  } else if (!(handle instanceof KeyObjectHandle)) {
    // DER
    handle = new KeyObjectHandle();
    handle.init(kKeyTypePublic, publicKey, format, type, null, null);
  }
  const algorithm = handle.getAsymmetricKeyType();
  publishMessage(createMessage('node', 'generateKeyPair', algorithm,
                               { ...getAsymmetricKeyDetails(handle, algorithm) },
                               captured.stack));
}

// Publishes a Web Crypto operation that uses `key` when the promise that the
// public method `caller` returns is fulfilled. Operations with secret keys are
// not published. Returns the promise to return to the caller.
function publishWebCryptoKeyOperation(caller, operation, key, promise) {
  if (!asymmetricOperationChannel.hasSubscribers ||
      !isCryptoKey(key) ||
      getCryptoKeyType(key) === 'secret') {
    return promise;
  }

  const stack = captureStack(caller);
  return jobPromiseThen(promise, (result) => {
    const algorithm = getCryptoKeyAlgorithm(key);
    publishMessage(createMessage('webcrypto', operation, algorithm.name,
                                 cloneAlgorithm(algorithm), stack));
    return result;
  });
}

// Publishes a Web Crypto key pair generation when the promise that
// subtle.generateKey() returns is fulfilled, with the `algorithm` of the
// generated keys. Secret key generation is not published. Returns the promise
// to return to the caller.
function publishWebCryptoGenerateKey(caller, promise) {
  if (!asymmetricOperationChannel.hasSubscribers)
    return promise;

  const stack = captureStack(caller);
  return jobPromiseThen(promise, (result) => {
    if (!isCryptoKey(result)) {
      const algorithm = getCryptoKeyAlgorithm(result.publicKey);
      publishMessage(createMessage('webcrypto', 'generateKey', algorithm.name,
                                   cloneAlgorithm(algorithm), stack));
    }
    return result;
  });
}

module.exports = {
  captureNodeGenerateKeyPair,
  captureNodeKeyOperation,
  loadObservedKey,
  publishCapturedOperation: publishMessage,
  publishNodeGenerateKeyPair,
  publishNodeKeyOperation,
  publishNodeOperation,
  publishWebCryptoGenerateKey,
  publishWebCryptoKeyOperation,
};
