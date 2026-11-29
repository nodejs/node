'use strict';

// Helpers shared by the backends and stream wrappers of the Fetch Server API.

const {
  ArrayPrototypeSplice,
  PromiseResolve,
  PromiseWithResolvers,
} = primordials;

/**
 * Normalizes a socket address (Section 5.16).
 * @param {string|undefined} address
 * @param {number} port
 * @param {string} family
 * @returns {{ address: string, port: number, family: string }|undefined}
 */
function socketAddress(address, port, family) {
  if (address === undefined) return undefined;
  return { address, port, family: family === 'IPv6' ? 'IPv6' : 'IPv4' };
}

/**
 * Writes each chunk of batch to stream, waiting for 'drain' when the stream
 * stops accepting data.
 * @param {import('stream').Writable} stream
 * @param {Uint8Array[]} batch
 * @returns {Promise<void>}
 */
function writeBatch(stream, batch) {
  let ok = true;
  for (let i = 0; i < batch.length; i++) {
    ok = stream.write(batch[i]);
  }
  if (ok) return PromiseResolve();
  const { promise, resolve } = PromiseWithResolvers();
  stream.once('drain', resolve);
  return promise;
}

/**
 * Empties a list of waiting resolve functions and calls each of them.
 * @param {Function[]} waiters
 */
function wakeAll(waiters) {
  const pending = ArrayPrototypeSplice(waiters, 0);
  for (let i = 0; i < pending.length; i++) pending[i]();
}

module.exports = {
  socketAddress,
  writeBatch,
  wakeAll,
};
