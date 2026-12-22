'use strict';

// Loading the binding instantiates the TLSWrap function template, so building
// the snapshot requires every callback bound on it to be registered as an
// external reference.
const { internalBinding } = require('internal/test/binding');
const assert = require('assert');
const { setDeserializeMainFunction } = require('v8').startupSnapshot;

const tlsWrap = internalBinding('tls_wrap');

setDeserializeMainFunction(() => {
  assert.strictEqual(internalBinding('tls_wrap'), tlsWrap);
  assert.strictEqual(typeof tlsWrap.wrap, 'function');
  console.log('deserialized tls_wrap');
});
