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

// The key arguments are the fields returned by preparePrivateKey() or
// preparePublicOrPrivateKey(), and `keyType` is 'private' for keys that were
// prepared with preparePrivateKey(). Keys that are not passed as a KeyObject
// are parsed again to report their type, so callers only invoke this after
// the operation has accepted the key.
function createNodeKeyMessage(operation, keyType, data, format, type,
                              passphrase, namedCurve, stack) {
  let handle = data;
  if (!(handle instanceof KeyObjectHandle)) {
    handle = new KeyObjectHandle();
    handle.init(keyType === 'private' ? kKeyTypePrivate : kKeyTypePublic,
                data, format ?? null, type ?? null, passphrase ?? null,
                namedCurve ?? null);
  }
  const algorithm = handle.getAsymmetricKeyType();
  return createMessage('node', operation, algorithm,
                       { ...getAsymmetricKeyDetails(handle, algorithm) },
                       stack);
}

// Publishes a synchronous node:crypto operation that used an asymmetric key.
// Call this after the operation succeeded.
function publishNodeKeyOperation(operation, keyType, data, format, type,
                                 passphrase, namedCurve) {
  if (asymmetricOperationChannel.hasSubscribers) {
    publishMessage(createNodeKeyMessage(operation, keyType, data, format, type,
                                        passphrase, namedCurve, undefined));
  }
}

// Prepares the message for an asynchronous node:crypto operation that uses an
// asymmetric key. Call this from the public method `caller` after the
// operation accepted the key, and pass the result to publishCapturedOperation()
// when the operation succeeds. The key is read now because the caller may
// modify the key data while the operation runs.
function captureNodeKeyOperation(caller, operation, keyType, data, format,
                                 type, passphrase, namedCurve) {
  if (!asymmetricOperationChannel.hasSubscribers)
    return undefined;
  return createNodeKeyMessage(operation, keyType, data, format, type,
                              passphrase, namedCurve, captureStack(caller));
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
  publishCapturedOperation: publishMessage,
  publishNodeGenerateKeyPair,
  publishNodeKeyOperation,
  publishNodeOperation,
  publishWebCryptoGenerateKey,
  publishWebCryptoKeyOperation,
};
