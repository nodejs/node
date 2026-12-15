'use strict';
// Tests heap snapshot integration of HPKE contexts and jobs and of hybrid KEM
// keys.

const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const {
  createJSHeapSnapshot,
  validateByRetainingPathFromNodes,
} = require('../common/heap');
const { generateKeyPairSync, hpke, randomBytes } = require('crypto');

const suite = { kem: 'P-256', kdf: 'HKDF-SHA256', aead: 'AES-128-GCM' };
const { publicKey } = hpke.deriveKeyPair('P-256', randomBytes(32));

// eslint-disable-next-line no-unused-vars
const sender = hpke.createSender(suite, publicKey);
// The job is still pending while the snapshot is taken.
hpke.seal(suite, publicKey, 'pending', common.mustSucceed());

const hybridAvailable = hpke.isSupported({ ...suite, kem: 'MLKEM768-P256' });
// The hybrid key's native data is only reachable from a CryptoKey.
// eslint-disable-next-line no-unused-vars
const cryptoKey = hybridAvailable ?
  generateKeyPairSync('mlkem768-p256').publicKey
    .toCryptoKey('MLKEM768-P256', true, ['encapsulateBits']) :
  null;

const nodes = createJSHeapSnapshot();
validateByRetainingPathFromNodes(nodes, 'HpkeContext', [
  { edge_name: 'javascript_to_native', node_name: 'Node / HpkeContextHandle' },
]);
validateByRetainingPathFromNodes(nodes, 'Node / HpkeSealJob', [
  { edge_name: 'params', node_name: 'Node / HpkeConfig' },
]);
if (hybridAvailable) {
  validateByRetainingPathFromNodes(nodes, 'Node / KeyObjectData::Data', [
    { edge_name: 'hybrid_kem_key', node_name: 'Node / hybrid_kem_key' },
  ]);
}
