'use strict';
// Flags: --use-bundled-ca
// This tests that tls.getCACertificates() returns the bundled
// certificates correctly. --use-bundled-ca is needed in builds configured
// with --openssl-use-def-ca-store, which use the OpenSSL store by default.

const common = require('../common');
if (!common.hasCrypto) common.skip('missing crypto');

const assert = require('assert');
const tls = require('tls');

const defaultSet = new Set(tls.getCACertificates('default'));
const bundledSet = new Set(tls.getCACertificates('bundled'));

// When the bundled CA is used,
// default is a superset of bundled certificates.
assert.deepStrictEqual(defaultSet.intersection(bundledSet), bundledSet);
