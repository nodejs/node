# Web Crypto API

<!-- YAML
changes:
  - version:
    - v26.10.0
    - v24.22.0
    pr-url: https://github.com/nodejs/node/pull/65759
    description: Hybrid KEM algorithms are now supported.
  - version:
     - v25.9.0
     - v24.18.0
    pr-url: https://github.com/nodejs/node/pull/62183
    description: TurboSHAKE and KangarooTwelve algorithms
      are now supported.
  - version: v24.8.0
    pr-url: https://github.com/nodejs/node/pull/59647
    description: KMAC algorithms are now supported.
  - version: v24.8.0
    pr-url: https://github.com/nodejs/node/pull/59544
    description: Argon2 algorithms are now supported.
  - version: v24.7.0
    pr-url: https://github.com/nodejs/node/pull/59539
    description: AES-OCB algorithm is now supported.
  - version: v24.7.0
    pr-url: https://github.com/nodejs/node/pull/59569
    description: ML-KEM algorithms are now supported.
  - version: v24.7.0
    pr-url: https://github.com/nodejs/node/pull/59365
    description: ChaCha20-Poly1305 algorithm is now supported.
  - version: v24.7.0
    pr-url: https://github.com/nodejs/node/pull/59365
    description: SHA-3 algorithms are now supported.
  - version: v24.7.0
    pr-url: https://github.com/nodejs/node/pull/59365
    description: SHAKE algorithms are now supported.
  - version: v24.7.0
    pr-url: https://github.com/nodejs/node/pull/59365
    description: ML-DSA algorithms are now supported.
  - version:
    - v23.5.0
    - v22.13.0
    - v20.19.3
    pr-url: https://github.com/nodejs/node/pull/56142
    description: Algorithms `Ed25519` and `X25519` are now stable.
  - version:
    - v20.0.0
    - v18.17.0
    pr-url: https://github.com/nodejs/node/pull/46067
    description: Arguments are now coerced and validated as per their WebIDL
      definitions like in other Web Crypto API implementations.
  - version: v19.0.0
    pr-url: https://github.com/nodejs/node/pull/44897
    description: No longer experimental except for the `Ed25519`, `Ed448`,
      `X25519`, and `X448` algorithms.
  - version:
    - v18.4.0
    - v16.17.0
    pr-url: https://github.com/nodejs/node/pull/43310
    description: Removed proprietary `'node.keyObject'` import/export format.
  - version:
    - v18.4.0
    - v16.17.0
    pr-url: https://github.com/nodejs/node/pull/43310
    description: Removed proprietary `'NODE-DSA'`, `'NODE-DH'`,
      and `'NODE-SCRYPT'` algorithms.
  - version:
    - v18.4.0
    - v16.17.0
    pr-url: https://github.com/nodejs/node/pull/42507
    description: Added `'Ed25519'`, `'Ed448'`, `'X25519'`, and `'X448'`
      algorithms.
  - version:
    - v18.4.0
    - v16.17.0
    pr-url: https://github.com/nodejs/node/pull/42507
    description: Removed proprietary `'NODE-ED25519'` and `'NODE-ED448'`
      algorithms.
  - version:
    - v18.4.0
    - v16.17.0
    pr-url: https://github.com/nodejs/node/pull/42507
    description: Removed proprietary `'NODE-X25519'` and `'NODE-X448'` named
      curves from the `'ECDH'` algorithm.
-->

<!-- introduced_in=v15.0.0 -->

> Stability: 2 - Stable

Node.js provides an implementation of the [Web Crypto API][] standard.

Use `globalThis.crypto` or `require('node:crypto').webcrypto` to access this
module.

```mjs
const { subtle } = globalThis.crypto;
const key = await subtle.generateKey(
  { name: 'AES-GCM', length: 256 },
  false,
  ['encrypt', 'decrypt'],
);

console.log(key.type);
// secret
```

## Runtime support

Algorithm availability depends on the Node.js version, build options, and
cryptographic provider. Use [`SubtleCrypto.supports()`][] to check an algorithm
and its parameters for a particular operation:

```mjs
console.log(SubtleCrypto.supports('generateKey', { name: 'AES-GCM', length: 256 }));
```

See [Checking for runtime algorithm support][] for a complete example.

## Algorithm support

<a id="key-management-apis"></a> <a id="crypto-operation-apis"></a>

The following reference lists the accepted algorithm names, supported methods,
parameter dictionaries, key usages, and key formats. Availability depends on
runtime support; see [Checking for runtime algorithm support][].

The parameter tables link to [Algorithm parameters](#algorithm-parameters).
{Algorithm} indicates that no additional algorithm-specific fields are required.
Export formats apply to extractable keys. Format names are defined in
[Key formats][].

For [`subtle.wrapKey()`][] and [`subtle.unwrapKey()`][], the operation tables describe
the wrapping algorithm. The key being wrapped or unwrapped uses its own algorithm's
format table. For key encapsulation, `sharedKeyAlgorithm` uses the destination
algorithm's import parameters.

### Encryption and key wrapping

#### AES ciphers

| Name                       | Encrypt, decrypt, wrap, and unwrap parameters |
| -------------------------- | --------------------------------------------- |
| `'AES-CBC'`                | {AesCbcParams}                                |
| `'AES-CTR'`                | {AesCtrParams}                                |
| `'AES-GCM'`                | {AeadParams}                                  |
| `'AES-OCB'`[^modern-algos] | {AeadParams}                                  |

| Method                                                                                           | Algorithm parameter      |
| ------------------------------------------------------------------------------------------------ | ------------------------ |
| [`subtle.generateKey()`][]                                                                       | {AesKeyGenParams}        |
| [`subtle.importKey()`][]                                                                         | {Algorithm}              |
| [`subtle.exportKey()`][]                                                                         | No algorithm argument    |
| [`subtle.encrypt()`][], [`subtle.decrypt()`][], [`subtle.wrapKey()`][], [`subtle.unwrapKey()`][] | See the name table above |
| `derivedKeyType` in [`subtle.deriveKey()`][]                                                     | {AesDerivedKeyParams}    |

| Key type                | Import formats                   | Export formats                   | Key usages                                           |
| ----------------------- | -------------------------------- | -------------------------------- | ---------------------------------------------------- |
| `'secret'`, CBC/CTR/GCM | `'jwk'`, `'raw'`, `'raw-secret'` | `'jwk'`, `'raw'`, `'raw-secret'` | `'encrypt'`, `'decrypt'`, `'wrapKey'`, `'unwrapKey'` |
| `'secret'`, OCB         | `'jwk'`, `'raw-secret'`          | `'jwk'`, `'raw-secret'`          | `'encrypt'`, `'decrypt'`, `'wrapKey'`, `'unwrapKey'` |

#### AES-KW

Name: `'AES-KW'`.

| Method                                                                     | Algorithm parameter   |
| -------------------------------------------------------------------------- | --------------------- |
| [`subtle.generateKey()`][]                                                 | {AesKeyGenParams}     |
| [`subtle.importKey()`][], [`subtle.wrapKey()`][], [`subtle.unwrapKey()`][] | {Algorithm}           |
| [`subtle.exportKey()`][]                                                   | No algorithm argument |
| `derivedKeyType` in [`subtle.deriveKey()`][]                               | {AesDerivedKeyParams} |

| Key type   | Import formats                   | Export formats                   | Key usages                 |
| ---------- | -------------------------------- | -------------------------------- | -------------------------- |
| `'secret'` | `'jwk'`, `'raw'`, `'raw-secret'` | `'jwk'`, `'raw'`, `'raw-secret'` | `'wrapKey'`, `'unwrapKey'` |

#### ChaCha20-Poly1305

Name: `'ChaCha20-Poly1305'`[^modern-algos].

| Method                                                                                           | Algorithm parameter   |
| ------------------------------------------------------------------------------------------------ | --------------------- |
| [`subtle.generateKey()`][], [`subtle.importKey()`][]                                             | {Algorithm}           |
| [`subtle.exportKey()`][]                                                                         | No algorithm argument |
| [`subtle.encrypt()`][], [`subtle.decrypt()`][], [`subtle.wrapKey()`][], [`subtle.unwrapKey()`][] | {AeadParams}          |
| `derivedKeyType` in [`subtle.deriveKey()`][]                                                     | {Algorithm}           |

| Key type   | Import formats          | Export formats          | Key usages                                           |
| ---------- | ----------------------- | ----------------------- | ---------------------------------------------------- |
| `'secret'` | `'jwk'`, `'raw-secret'` | `'jwk'`, `'raw-secret'` | `'encrypt'`, `'decrypt'`, `'wrapKey'`, `'unwrapKey'` |

#### RSA-OAEP

Name: `'RSA-OAEP'`.

| Method                                                                                           | Algorithm parameter     |
| ------------------------------------------------------------------------------------------------ | ----------------------- |
| [`subtle.generateKey()`][]                                                                       | {RsaHashedKeyGenParams} |
| [`subtle.importKey()`][]                                                                         | {RsaHashedImportParams} |
| [`subtle.exportKey()`][], [`subtle.getPublicKey()`][]                                            | No algorithm argument   |
| [`subtle.encrypt()`][], [`subtle.decrypt()`][], [`subtle.wrapKey()`][], [`subtle.unwrapKey()`][] | {RsaOaepParams}         |

| Key type    | Import formats     | Export formats     | Key usages                 |
| ----------- | ------------------ | ------------------ | -------------------------- |
| `'public'`  | `'spki'`, `'jwk'`  | `'spki'`, `'jwk'`  | `'encrypt'`, `'wrapKey'`   |
| `'private'` | `'pkcs8'`, `'jwk'` | `'pkcs8'`, `'jwk'` | `'decrypt'`, `'unwrapKey'` |

### Signatures and message authentication

#### RSA signatures

| Name                  | Sign and verify parameters |
| --------------------- | -------------------------- |
| `'RSA-PSS'`           | {RsaPssParams}             |
| `'RSASSA-PKCS1-v1_5'` | {Algorithm}                |

| Method                                                | Algorithm parameter      |
| ----------------------------------------------------- | ------------------------ |
| [`subtle.generateKey()`][]                            | {RsaHashedKeyGenParams}  |
| [`subtle.importKey()`][]                              | {RsaHashedImportParams}  |
| [`subtle.exportKey()`][], [`subtle.getPublicKey()`][] | No algorithm argument    |
| [`subtle.sign()`][], [`subtle.verify()`][]            | See the name table above |

| Key type    | Import formats     | Export formats     | Key usages |
| ----------- | ------------------ | ------------------ | ---------- |
| `'public'`  | `'spki'`, `'jwk'`  | `'spki'`, `'jwk'`  | `'verify'` |
| `'private'` | `'pkcs8'`, `'jwk'` | `'pkcs8'`, `'jwk'` | `'sign'`   |

#### ECDSA

Name: `'ECDSA'`.

| Method                                                | Algorithm parameter   |
| ----------------------------------------------------- | --------------------- |
| [`subtle.generateKey()`][]                            | {EcKeyGenParams}      |
| [`subtle.importKey()`][]                              | {EcKeyImportParams}   |
| [`subtle.exportKey()`][], [`subtle.getPublicKey()`][] | No algorithm argument |
| [`subtle.sign()`][], [`subtle.verify()`][]            | {EcdsaParams}         |

| Key type    | Import formats                             | Export formats                             | Key usages |
| ----------- | ------------------------------------------ | ------------------------------------------ | ---------- |
| `'public'`  | `'spki'`, `'jwk'`, `'raw'`, `'raw-public'` | `'spki'`, `'jwk'`, `'raw'`, `'raw-public'` | `'verify'` |
| `'private'` | `'pkcs8'`, `'jwk'`                         | `'pkcs8'`, `'jwk'`                         | `'sign'`   |

#### EdDSA

| Name                      | Sign and verify parameters |
| ------------------------- | -------------------------- |
| `'Ed25519'`               | {Algorithm}                |
| `'Ed448'`[^secure-curves] | {ContextParams}            |

| Method                                                | Algorithm parameter      |
| ----------------------------------------------------- | ------------------------ |
| [`subtle.generateKey()`][]                            | {Algorithm}              |
| [`subtle.importKey()`][]                              | {Algorithm}              |
| [`subtle.exportKey()`][], [`subtle.getPublicKey()`][] | No algorithm argument    |
| [`subtle.sign()`][], [`subtle.verify()`][]            | See the name table above |

| Key type    | Import formats                             | Export formats                             | Key usages |
| ----------- | ------------------------------------------ | ------------------------------------------ | ---------- |
| `'public'`  | `'spki'`, `'jwk'`, `'raw'`, `'raw-public'` | `'spki'`, `'jwk'`, `'raw'`, `'raw-public'` | `'verify'` |
| `'private'` | `'pkcs8'`, `'jwk'`                         | `'pkcs8'`, `'jwk'`                         | `'sign'`   |

#### HMAC

Name: `'HMAC'`.

| Method                                       | Algorithm parameter   |
| -------------------------------------------- | --------------------- |
| [`subtle.generateKey()`][]                   | {HmacKeyGenParams}    |
| [`subtle.importKey()`][]                     | {HmacImportParams}    |
| [`subtle.exportKey()`][]                     | No algorithm argument |
| [`subtle.sign()`][], [`subtle.verify()`][]   | {Algorithm}           |
| `derivedKeyType` in [`subtle.deriveKey()`][] | {HmacImportParams}    |

| Key type   | Import formats                   | Export formats                   | Key usages           |
| ---------- | -------------------------------- | -------------------------------- | -------------------- |
| `'secret'` | `'jwk'`, `'raw'`, `'raw-secret'` | `'jwk'`, `'raw'`, `'raw-secret'` | `'sign'`, `'verify'` |

#### KMAC

Names: `'KMAC128'`, `'KMAC256'`[^modern-algos].

| Method                                       | Algorithm parameter   |
| -------------------------------------------- | --------------------- |
| [`subtle.generateKey()`][]                   | {KmacKeyGenParams}    |
| [`subtle.importKey()`][]                     | {KmacImportParams}    |
| [`subtle.exportKey()`][]                     | No algorithm argument |
| [`subtle.sign()`][], [`subtle.verify()`][]   | {KmacParams}          |
| `derivedKeyType` in [`subtle.deriveKey()`][] | {KmacImportParams}    |

| Key type   | Import formats          | Export formats          | Key usages           |
| ---------- | ----------------------- | ----------------------- | -------------------- |
| `'secret'` | `'jwk'`, `'raw-secret'` | `'jwk'`, `'raw-secret'` | `'sign'`, `'verify'` |

#### ML-DSA

Names: `'ML-DSA-44'`, `'ML-DSA-65'`, `'ML-DSA-87'`[^modern-algos].

| Method                                                | Algorithm parameter   |
| ----------------------------------------------------- | --------------------- |
| [`subtle.generateKey()`][]                            | {Algorithm}           |
| [`subtle.importKey()`][]                              | {Algorithm}           |
| [`subtle.exportKey()`][], [`subtle.getPublicKey()`][] | No algorithm argument |
| [`subtle.sign()`][], [`subtle.verify()`][]            | {ContextParams}       |

| Key type    | Import formats                    | Export formats                    | Key usages |
| ----------- | --------------------------------- | --------------------------------- | ---------- |
| `'public'`  | `'spki'`, `'jwk'`, `'raw-public'` | `'spki'`, `'jwk'`, `'raw-public'` | `'verify'` |
| `'private'` | `'pkcs8'`, `'jwk'`, `'raw-seed'`  | `'pkcs8'`, `'jwk'`, `'raw-seed'`  | `'sign'`   |

### Key agreement and encapsulation

#### ECDH

Name: `'ECDH'`.

| Method                                                | Algorithm parameter   |
| ----------------------------------------------------- | --------------------- |
| [`subtle.generateKey()`][]                            | {EcKeyGenParams}      |
| [`subtle.importKey()`][]                              | {EcKeyImportParams}   |
| [`subtle.exportKey()`][], [`subtle.getPublicKey()`][] | No algorithm argument |
| [`subtle.deriveBits()`][], [`subtle.deriveKey()`][]   | {EcdhKeyDeriveParams} |

| Key type    | Import formats                             | Export formats                             | Key usages                    |
| ----------- | ------------------------------------------ | ------------------------------------------ | ----------------------------- |
| `'public'`  | `'spki'`, `'jwk'`, `'raw'`, `'raw-public'` | `'spki'`, `'jwk'`, `'raw'`, `'raw-public'` | None                          |
| `'private'` | `'pkcs8'`, `'jwk'`                         | `'pkcs8'`, `'jwk'`                         | `'deriveBits'`, `'deriveKey'` |

#### X25519 and X448

Names: `'X25519'`, `'X448'`[^secure-curves].

| Method                                                | Algorithm parameter   |
| ----------------------------------------------------- | --------------------- |
| [`subtle.generateKey()`][]                            | {Algorithm}           |
| [`subtle.importKey()`][]                              | {Algorithm}           |
| [`subtle.exportKey()`][], [`subtle.getPublicKey()`][] | No algorithm argument |
| [`subtle.deriveBits()`][], [`subtle.deriveKey()`][]   | {EcdhKeyDeriveParams} |

| Key type    | Import formats                             | Export formats                             | Key usages                    |
| ----------- | ------------------------------------------ | ------------------------------------------ | ----------------------------- |
| `'public'`  | `'spki'`, `'jwk'`, `'raw'`, `'raw-public'` | `'spki'`, `'jwk'`, `'raw'`, `'raw-public'` | None                          |
| `'private'` | `'pkcs8'`, `'jwk'`                         | `'pkcs8'`, `'jwk'`                         | `'deriveBits'`, `'deriveKey'` |

#### ML-KEM

Names: `'ML-KEM-512'`, `'ML-KEM-768'`, `'ML-KEM-1024'`[^modern-algos].

| Method                                                        | Algorithm parameter   |
| ------------------------------------------------------------- | --------------------- |
| [`subtle.generateKey()`][]                                    | {Algorithm}           |
| [`subtle.importKey()`][]                                      | {Algorithm}           |
| [`subtle.exportKey()`][], [`subtle.getPublicKey()`][]         | No algorithm argument |
| [`subtle.encapsulateBits()`][], [`subtle.encapsulateKey()`][] | {Algorithm}           |
| [`subtle.decapsulateBits()`][], [`subtle.decapsulateKey()`][] | {Algorithm}           |

| Key type    | Import formats                    | Export formats                    | Key usages                              |
| ----------- | --------------------------------- | --------------------------------- | --------------------------------------- |
| `'public'`  | `'spki'`, `'jwk'`, `'raw-public'` | `'spki'`, `'jwk'`, `'raw-public'` | `'encapsulateBits'`, `'encapsulateKey'` |
| `'private'` | `'pkcs8'`, `'jwk'`, `'raw-seed'`  | `'pkcs8'`, `'jwk'`, `'raw-seed'`  | `'decapsulateBits'`, `'decapsulateKey'` |

#### Hybrid KEM

Names: `'MLKEM768-P256'`, `'MLKEM768-X25519'`,
`'MLKEM1024-P384'`[^modern-algos].

| Method                                                        | Algorithm parameter   |
| ------------------------------------------------------------- | --------------------- |
| [`subtle.generateKey()`][]                                    | {Algorithm}           |
| [`subtle.importKey()`][]                                      | {Algorithm}           |
| [`subtle.exportKey()`][], [`subtle.getPublicKey()`][]         | No algorithm argument |
| [`subtle.encapsulateBits()`][], [`subtle.encapsulateKey()`][] | {Algorithm}           |
| [`subtle.decapsulateBits()`][], [`subtle.decapsulateKey()`][] | {Algorithm}           |

| Key type    | Import formats          | Export formats          | Key usages                              |
| ----------- | ----------------------- | ----------------------- | --------------------------------------- |
| `'public'`  | `'jwk'`, `'raw-public'` | `'jwk'`, `'raw-public'` | `'encapsulateBits'`, `'encapsulateKey'` |
| `'private'` | `'jwk'`, `'raw-seed'`   | `'jwk'`, `'raw-seed'`   | `'decapsulateBits'`, `'decapsulateKey'` |

### Key derivation

The following algorithms use non-extractable secret keys. They can also be
used as `derivedKeyType` with [ECDH](#ecdh) or
[X25519 and X448](#x25519-and-x448) to import the complete shared secret.

#### HKDF

Name: `'HKDF'`.

| Method                                              | Algorithm parameter |
| --------------------------------------------------- | ------------------- |
| [`subtle.importKey()`][]                            | {Algorithm}         |
| `derivedKeyType` in [`subtle.deriveKey()`][]        | {Algorithm}         |
| [`subtle.deriveBits()`][], [`subtle.deriveKey()`][] | {HkdfParams}        |

| Key type   | Import formats          | Export formats | Key usages                    |
| ---------- | ----------------------- | -------------- | ----------------------------- |
| `'secret'` | `'raw'`, `'raw-secret'` | Not supported  | `'deriveBits'`, `'deriveKey'` |

#### PBKDF2

Name: `'PBKDF2'`.

| Method                                              | Algorithm parameter |
| --------------------------------------------------- | ------------------- |
| [`subtle.importKey()`][]                            | {Algorithm}         |
| `derivedKeyType` in [`subtle.deriveKey()`][]        | {Algorithm}         |
| [`subtle.deriveBits()`][], [`subtle.deriveKey()`][] | {Pbkdf2Params}      |

| Key type   | Import formats          | Export formats | Key usages                    |
| ---------- | ----------------------- | -------------- | ----------------------------- |
| `'secret'` | `'raw'`, `'raw-secret'` | Not supported  | `'deriveBits'`, `'deriveKey'` |

#### Argon2

Names: `'Argon2d'`, `'Argon2i'`, `'Argon2id'`[^modern-algos].

| Method                                              | Algorithm parameter |
| --------------------------------------------------- | ------------------- |
| [`subtle.importKey()`][]                            | {Algorithm}         |
| `derivedKeyType` in [`subtle.deriveKey()`][]        | {Algorithm}         |
| [`subtle.deriveBits()`][], [`subtle.deriveKey()`][] | {Argon2Params}      |

| Key type   | Import formats | Export formats | Key usages                    |
| ---------- | -------------- | -------------- | ----------------------------- |
| `'secret'` | `'raw-secret'` | Not supported  | `'deriveBits'`, `'deriveKey'` |

### Hash algorithms

The `hash` members of RSA, HMAC, ECDSA, HKDF, and PBKDF2 parameter dictionaries
accept the names listed under [SHA-1](#sha-1), [SHA-2](#sha-2), and
[SHA-3](#sha-3). Other digest families below cannot be used as `hash` values.

### Digests

#### SHA-1

Name: `'SHA-1'`.

| Method                | Algorithm parameter |
| --------------------- | ------------------- |
| [`subtle.digest()`][] | {Algorithm}         |

#### SHA-2

Names: `'SHA-256'`, `'SHA-384'`, `'SHA-512'`.

| Method                | Algorithm parameter |
| --------------------- | ------------------- |
| [`subtle.digest()`][] | {Algorithm}         |

#### SHA-3

Names: `'SHA3-256'`, `'SHA3-384'`, `'SHA3-512'`[^modern-algos].

| Method                | Algorithm parameter |
| --------------------- | ------------------- |
| [`subtle.digest()`][] | {Algorithm}         |

#### cSHAKE

Names: `'cSHAKE128'`, `'cSHAKE256'`[^modern-algos].

| Method                | Algorithm parameter |
| --------------------- | ------------------- |
| [`subtle.digest()`][] | {CShakeParams}      |

#### KangarooTwelve

Names: `'KT128'`, `'KT256'`[^modern-algos].

| Method                | Algorithm parameter    |
| --------------------- | ---------------------- |
| [`subtle.digest()`][] | {KangarooTwelveParams} |

#### TurboSHAKE

Names: `'TurboSHAKE128'`, `'TurboSHAKE256'`[^modern-algos].

| Method                | Algorithm parameter |
| --------------------- | ------------------- |
| [`subtle.digest()`][] | {TurboShakeParams}  |

### Key Formats

[`subtle.importKey()`][] and [`subtle.exportKey()`][] use the format names below.
Each family's format table specifies which key types and directions it supports.
[`subtle.wrapKey()`][] and [`subtle.unwrapKey()`][] use the same export and import
formats, respectively.

| Format                        | Representation                                                  |
| ----------------------------- | --------------------------------------------------------------- |
| `'jwk'`                       | A JavaScript object representing a [JSON Web Key][].            |
| `'spki'`                      | A DER-encoded SubjectPublicKeyInfo public key.                  |
| `'pkcs8'`                     | A DER-encoded PKCS#8 private key.                               |
| `'raw-public'`[^modern-algos] | Unformatted public key bytes.                                   |
| `'raw-secret'`[^modern-algos] | Unformatted secret key bytes.                                   |
| `'raw-seed'`[^modern-algos]   | Private key seed bytes.                                         |
| `'raw'`                       | An alias for the raw public or secret key formats where listed. |

## Class: `Crypto`

<!-- YAML
added: v15.0.0
-->

`globalThis.crypto` is an instance of the `Crypto`
class. `Crypto` is a singleton that provides access to the remainder of the
crypto API.

### `crypto.subtle`

<!-- YAML
added: v15.0.0
-->

* Type: {SubtleCrypto}

Provides access to the `SubtleCrypto` API.

### `crypto.getRandomValues(typedArray)`

<!-- YAML
added: v15.0.0
-->

* `typedArray` {Buffer|TypedArray}
* Returns: {Buffer|TypedArray}

Generates cryptographically strong random values. The given `typedArray` is
filled with random values, and a reference to `typedArray` is returned.

The given `typedArray` must be an integer-based instance of {TypedArray},
i.e. `Float32Array` and `Float64Array` are not accepted.

An error will be thrown if the given `typedArray` is larger than 65,536 bytes.

### `crypto.randomUUID()`

<!-- YAML
added: v16.7.0
-->

* Returns: {string}

Generates a random [RFC 4122][] version 4 UUID. The UUID is generated using a
cryptographic pseudorandom number generator.

## Class: `CryptoKey`

<!-- YAML
added: v15.0.0
-->

### `cryptoKey.algorithm`

<!-- YAML
added: v15.0.0
-->

<!--lint disable maximum-line-length remark-lint-->

* Type: {KeyAlgorithm|RsaHashedKeyAlgorithm|EcKeyAlgorithm|AesKeyAlgorithm|HmacKeyAlgorithm|KmacKeyAlgorithm}

<!--lint enable maximum-line-length remark-lint-->

An object detailing the algorithm for which the key can be used along with
additional algorithm-specific parameters.

Read-only.

### `cryptoKey.extractable`

<!-- YAML
added: v15.0.0
-->

* Type: {boolean}

When `true`, the {CryptoKey} can be extracted using either
[`subtle.exportKey()`][] or [`subtle.wrapKey()`][].

Read-only.

### `cryptoKey.type`

<!-- YAML
added: v15.0.0
-->

* Type: {string} One of `'secret'`, `'private'`, or `'public'`.

A string identifying whether the key is a symmetric (`'secret'`) or
asymmetric (`'private'` or `'public'`) key.

### `cryptoKey.usages`

<!-- YAML
added: v15.0.0
-->

* Type: {string\[]}

An array of strings identifying the operations for which the
key may be used.

The possible usages are:

* `'encrypt'` - Enable using the key with [`subtle.encrypt()`][]
* `'decrypt'` - Enable using the key with [`subtle.decrypt()`][]
* `'sign'` - Enable using the key with [`subtle.sign()`][]
* `'verify'` - Enable using the key with [`subtle.verify()`][]
* `'deriveKey'` - Enable using the key with [`subtle.deriveKey()`][]
* `'deriveBits'` - Enable using the key with [`subtle.deriveBits()`][]
* `'encapsulateBits'` - Enable using the key with [`subtle.encapsulateBits()`][]
* `'decapsulateBits'` - Enable using the key with [`subtle.decapsulateBits()`][]
* `'encapsulateKey'` - Enable using the key with [`subtle.encapsulateKey()`][]
* `'decapsulateKey'` - Enable using the key with [`subtle.decapsulateKey()`][]
* `'wrapKey'` - Enable using the key with [`subtle.wrapKey()`][]
* `'unwrapKey'` - Enable using the key with [`subtle.unwrapKey()`][]

Valid key usages depend on the key algorithm (identified by
`cryptoKey.algorithm.name`). See [Algorithm support][] for the usages
supported by each algorithm.

## Class: `CryptoKeyPair`

<!-- YAML
added: v15.0.0
-->

The `CryptoKeyPair` is a simple dictionary object with `publicKey` and
`privateKey` properties, representing an asymmetric key pair.

### `cryptoKeyPair.privateKey`

<!-- YAML
added: v15.0.0
-->

* Type: {CryptoKey} A {CryptoKey} whose `type` will be `'private'`.

### `cryptoKeyPair.publicKey`

<!-- YAML
added: v15.0.0
-->

* Type: {CryptoKey} A {CryptoKey} whose `type` will be `'public'`.

## Class: `SubtleCrypto`

<!-- YAML
added: v15.0.0
-->

### Static method: `SubtleCrypto.supports(operation, algorithm[, lengthOrAdditionalAlgorithm])`

<!-- YAML
added: v24.7.0
-->

> Stability: 1.1 - Active development

<!--lint disable maximum-line-length remark-lint-->

* `operation` {string} "encrypt", "decrypt", "sign", "verify", "digest", "generateKey", "deriveKey", "deriveBits", "importKey", "exportKey", "getPublicKey", "wrapKey", "unwrapKey", "encapsulateBits", "encapsulateKey", "decapsulateBits", or "decapsulateKey"
* `algorithm` {string|Algorithm}
* `lengthOrAdditionalAlgorithm` {null|number|string|Algorithm|undefined} Depending on the operation this is either ignored, the value of the length argument when operation is "deriveBits", the algorithm of key to be derived when operation is "deriveKey", the algorithm of key to be exported before wrapping when operation is "wrapKey", the algorithm of key to be imported after unwrapping when operation is "unwrapKey", or the algorithm of key to be imported after en/decapsulating a key when operation is "encapsulateKey" or "decapsulateKey". **Default:** `null` when operation is "deriveBits", `undefined` otherwise.
* Returns: {boolean} Indicating whether the implementation supports the given operation

<!--lint enable maximum-line-length remark-lint-->

Allows feature detection in Web Crypto API,
which can be used to detect whether a given algorithm identifier
(including its parameters) is supported for the given operation.

Returns `false` for unrecognized own properties with string keys in the algorithm
identifiers used by the operation, including nested hash algorithm identifiers.

See [Checking for runtime algorithm support][] for an example use of this method.

### `subtle.decapsulateBits(decapsulationAlgorithm, decapsulationKey, ciphertext)`

<!-- YAML
added: v24.7.0
-->

> Stability: 1.1 - Active development

* `decapsulationAlgorithm` {string|Algorithm}
* `decapsulationKey` {CryptoKey}
* `ciphertext` {ArrayBuffer|TypedArray|DataView|Buffer}
* Returns: {Promise} Fulfills with {ArrayBuffer} upon success.

A message recipient uses their asymmetric private key to decrypt an
"encapsulated key" (ciphertext), thereby recovering a temporary symmetric
key (represented as {ArrayBuffer}) which is then used to decrypt a message.

See [Key agreement and encapsulation](#key-agreement-and-encapsulation)
for supported algorithms and parameters.

### `subtle.decapsulateKey(decapsulationAlgorithm, decapsulationKey, ciphertext, sharedKeyAlgorithm, extractable, keyUsages)`

<!-- YAML
added: v24.7.0
-->

> Stability: 1.1 - Active development

* `decapsulationAlgorithm` {string|Algorithm}
* `decapsulationKey` {CryptoKey}
* `ciphertext` {ArrayBuffer|TypedArray|DataView|Buffer}
* `sharedKeyAlgorithm` {string|Algorithm|HmacImportParams|AesDerivedKeyParams|KmacImportParams}
* `extractable` {boolean}
* `keyUsages` {string\[]} See [Key usages][].
* Returns: {Promise} Fulfills with {CryptoKey} upon success.

A message recipient uses their asymmetric private key to decrypt an
"encapsulated key" (ciphertext), thereby recovering a temporary symmetric
key (represented as {CryptoKey}) which is then used to decrypt a message.

See [Key agreement and encapsulation](#key-agreement-and-encapsulation)
for supported algorithms and parameters.

### `subtle.decrypt(algorithm, key, data)`

<!-- YAML
added: v15.0.0
changes:
  - version: v24.7.0
    pr-url: https://github.com/nodejs/node/pull/59539
    description: AES-OCB algorithm is now supported.
  - version: v24.7.0
    pr-url: https://github.com/nodejs/node/pull/59365
    description: ChaCha20-Poly1305 algorithm is now supported.
-->

* `algorithm` {RsaOaepParams|AesCtrParams|AesCbcParams|AeadParams}
* `key` {CryptoKey}
* `data` {ArrayBuffer|TypedArray|DataView|Buffer}
* Returns: {Promise} Fulfills with an {ArrayBuffer} upon success.

Using the method and parameters specified in `algorithm` and the keying
material provided by `key`, this method attempts to decipher the
provided `data`. If successful, the returned promise will be resolved with
an {ArrayBuffer} containing the plaintext result.

See [Encryption and key wrapping](#encryption-and-key-wrapping) for algorithm support.

### `subtle.deriveBits(algorithm, baseKey[, length])`

<!-- YAML
added: v15.0.0
changes:
  - version: v24.8.0
    pr-url: https://github.com/nodejs/node/pull/59544
    description: Argon2 algorithms are now supported.
  - version:
    - v22.5.0
    - v20.17.0
    - v18.20.5
    pr-url: https://github.com/nodejs/node/pull/53601
    description: The length parameter is now optional for `'ECDH'`, `'X25519'`,
                 and `'X448'`.
  - version:
    - v18.4.0
    - v16.17.0
    pr-url: https://github.com/nodejs/node/pull/42507
    description: Added `'X25519'`, and `'X448'` algorithms.
-->

<!--lint disable maximum-line-length remark-lint-->

* `algorithm` {EcdhKeyDeriveParams|HkdfParams|Pbkdf2Params|Argon2Params}
* `baseKey` {CryptoKey}
* `length` {number|null} **Default:** `null`
* Returns: {Promise} Fulfills with an {ArrayBuffer} upon success.

<!--lint enable maximum-line-length remark-lint-->

Using the method and parameters specified in `algorithm` and the keying
material provided by `baseKey`, this method attempts to generate
`length` bits.

When `length` is not provided or `null` the maximum number of bits for a given
algorithm is generated. This is allowed for [ECDH](#ecdh) and
[X25519 and X448](#x25519-and-x448); for other algorithms `length` is required
to be a number.

If successful, the returned promise will be resolved with an {ArrayBuffer}
containing the generated data.

See [Key derivation](#key-derivation) and
[Key agreement and encapsulation](#key-agreement-and-encapsulation) for algorithm support.

### `subtle.deriveKey(algorithm, baseKey, derivedKeyType, extractable, keyUsages)`

<!-- YAML
added: v15.0.0
changes:
  - version: v24.8.0
    pr-url: https://github.com/nodejs/node/pull/59544
    description: Argon2 algorithms are now supported.
  - version:
    - v18.4.0
    - v16.17.0
    pr-url: https://github.com/nodejs/node/pull/42507
    description: Added `'X25519'`, and `'X448'` algorithms.
-->

<!--lint disable maximum-line-length remark-lint-->

* `algorithm` {EcdhKeyDeriveParams|HkdfParams|Pbkdf2Params|Argon2Params}
* `baseKey` {CryptoKey}
* `derivedKeyType` {string|Algorithm|HmacImportParams|AesDerivedKeyParams|KmacImportParams}
* `extractable` {boolean}
* `keyUsages` {string\[]} See [Key usages][].
* Returns: {Promise} Fulfills with a {CryptoKey} upon success.

<!--lint enable maximum-line-length remark-lint-->

Using the method and parameters specified in `algorithm`, and the keying
material provided by `baseKey`, this method attempts to generate
a new {CryptoKey} based on the method and parameters in `derivedKeyType`.

Calling this method is equivalent to calling [`subtle.deriveBits()`][] to
generate raw keying material, then passing the result into the
[`subtle.importKey()`][] method using the `derivedKeyType`, `extractable`, and
`keyUsages` parameters as input.

See [Key derivation](#key-derivation) and
[Key agreement and encapsulation](#key-agreement-and-encapsulation) for derivation
algorithms. [Algorithm support][] also lists the parameters for `derivedKeyType`.

### `subtle.digest(algorithm, data)`

<!-- YAML
added: v15.0.0
changes:
  - version:
     - v25.9.0
     - v24.18.0
    pr-url: https://github.com/nodejs/node/pull/62183
    description: TurboSHAKE and KangarooTwelve algorithms
      are now supported.
  - version: v24.7.0
    pr-url: https://github.com/nodejs/node/pull/59365
    description: SHA-3 algorithms are now supported.
  - version: v24.7.0
    pr-url: https://github.com/nodejs/node/pull/59365
    description: SHAKE algorithms are now supported.
-->

* `algorithm` {string|Algorithm|CShakeParams|TurboShakeParams|KangarooTwelveParams}
* `data` {ArrayBuffer|TypedArray|DataView|Buffer}
* Returns: {Promise} Fulfills with an {ArrayBuffer} upon success.

Using the method identified by `algorithm`, this method attempts to
generate a digest of `data`. If successful, the returned promise is resolved
with an {ArrayBuffer} containing the computed digest.

See [Digests](#digests) for supported algorithms and parameters.

### `subtle.encapsulateBits(encapsulationAlgorithm, encapsulationKey)`

<!-- YAML
added: v24.7.0
-->

> Stability: 1.1 - Active development

* `encapsulationAlgorithm` {string|Algorithm}
* `encapsulationKey` {CryptoKey}
* Returns: {Promise} Fulfills with {EncapsulatedBits} upon success.

Uses a message recipient's asymmetric public key to encrypt a temporary symmetric key.
This encrypted key is the "encapsulated key" represented as {EncapsulatedBits}.

See [Key agreement and encapsulation](#key-agreement-and-encapsulation)
for supported algorithms and parameters.

### `subtle.encapsulateKey(encapsulationAlgorithm, encapsulationKey, sharedKeyAlgorithm, extractable, keyUsages)`

<!-- YAML
added: v24.7.0
-->

> Stability: 1.1 - Active development

* `encapsulationAlgorithm` {string|Algorithm}
* `encapsulationKey` {CryptoKey}
* `sharedKeyAlgorithm` {string|Algorithm|HmacImportParams|AesDerivedKeyParams|KmacImportParams}
* `extractable` {boolean}
* `keyUsages` {string\[]} See [Key usages][].
* Returns: {Promise} Fulfills with {EncapsulatedKey} upon success.

Uses a message recipient's asymmetric public key to encrypt a temporary symmetric key.
This encrypted key is the "encapsulated key" represented as {EncapsulatedKey}.

See [Key agreement and encapsulation](#key-agreement-and-encapsulation)
for supported algorithms and parameters.

### `subtle.encrypt(algorithm, key, data)`

<!-- YAML
added: v15.0.0
changes:
  - version: v24.7.0
    pr-url: https://github.com/nodejs/node/pull/59539
    description: AES-OCB algorithm is now supported.
  - version: v24.7.0
    pr-url: https://github.com/nodejs/node/pull/59365
    description: ChaCha20-Poly1305 algorithm is now supported.
-->

* `algorithm` {RsaOaepParams|AesCtrParams|AesCbcParams|AeadParams}
* `key` {CryptoKey}
* `data` {ArrayBuffer|TypedArray|DataView|Buffer}
* Returns: {Promise} Fulfills with an {ArrayBuffer} upon success.

Using the method and parameters specified by `algorithm` and the keying
material provided by `key`, this method attempts to encipher `data`.
If successful, the returned promise is resolved with an {ArrayBuffer}
containing the encrypted result.

See [Encryption and key wrapping](#encryption-and-key-wrapping) for algorithm support.

### `subtle.exportKey(format, key)`

<!-- YAML
added: v15.0.0
changes:
  - version:
    - v26.10.0
    - v24.22.0
    pr-url: https://github.com/nodejs/node/pull/65759
    description: Hybrid KEM algorithms are now supported.
  - version:
    - v26.1.0
    - v24.18.0
    pr-url: https://github.com/nodejs/node/pull/62706
    description: Added JWK format support for ML-KEM key types.
  - version: v24.8.0
    pr-url: https://github.com/nodejs/node/pull/59647
    description: KMAC algorithms are now supported.
  - version: v24.7.0
    pr-url: https://github.com/nodejs/node/pull/59569
    description: ML-KEM algorithms are now supported.
  - version: v24.7.0
    pr-url: https://github.com/nodejs/node/pull/59365
    description: ChaCha20-Poly1305 algorithm is now supported.
  - version: v24.7.0
    pr-url: https://github.com/nodejs/node/pull/59365
    description: ML-DSA algorithms are now supported.
  - version:
    - v18.4.0
    - v16.17.0
    pr-url: https://github.com/nodejs/node/pull/42507
    description: Added `'Ed25519'`, `'Ed448'`, `'X25519'`, and `'X448'`
      algorithms.
  - version: v15.9.0
    pr-url: https://github.com/nodejs/node/pull/37203
    description: Removed `'NODE-DSA'` JWK export.
-->

* `format` {string} See [Key formats][].
* `key` {CryptoKey}
* Returns: {Promise} Fulfills with an {ArrayBuffer|Object} upon success.

Exports the given key into the specified format, if supported.

If the {CryptoKey} is not extractable, the returned promise will reject.

When `format` is either `'pkcs8'` or `'spki'` and the export is successful,
the returned promise will be resolved with an {ArrayBuffer} containing the
exported key data.

When `format` is `'jwk'` and the export is successful, the returned promise
will be resolved with a JavaScript object conforming to the [JSON Web Key][]
specification.

See [Algorithm support][] for supported algorithms and their key formats.

### `subtle.getPublicKey(key, keyUsages)`

<!-- YAML
added: v24.7.0
-->

> Stability: 1.1 - Active development

* `key` {CryptoKey} A private key from which to derive the corresponding public key.
* `keyUsages` {string\[]} See [Key usages][].
* Returns: {Promise} Fulfills with a {CryptoKey} upon success.

Derives the public key from a given private key.

See [Algorithm support][] for algorithms that support this method.

### `subtle.generateKey(algorithm, extractable, keyUsages)`

<!-- YAML
added: v15.0.0
changes:
  - version:
    - v26.10.0
    - v24.22.0
    pr-url: https://github.com/nodejs/node/pull/65759
    description: Hybrid KEM algorithms are now supported.
  - version: v24.8.0
    pr-url: https://github.com/nodejs/node/pull/59647
    description: KMAC algorithms are now supported.
  - version: v24.7.0
    pr-url: https://github.com/nodejs/node/pull/59569
    description: ML-KEM algorithms are now supported.
  - version: v24.7.0
    pr-url: https://github.com/nodejs/node/pull/59365
    description: ChaCha20-Poly1305 algorithm is now supported.
  - version: v24.7.0
    pr-url: https://github.com/nodejs/node/pull/59365
    description: ML-DSA algorithms are now supported.
-->

<!--lint disable maximum-line-length remark-lint-->

* `algorithm` {string|Algorithm|RsaHashedKeyGenParams|EcKeyGenParams|HmacKeyGenParams|AesKeyGenParams|KmacKeyGenParams}

<!--lint enable maximum-line-length remark-lint-->

* `extractable` {boolean}
* `keyUsages` {string\[]} See [Key usages][].
* Returns: {Promise} Fulfills with a {CryptoKey|CryptoKeyPair} upon success.

Using the parameters provided in `algorithm`, this method
attempts to generate new keying material. Depending on the algorithm used
either a single {CryptoKey} or a {CryptoKeyPair} is generated.

See [Algorithm support][] for supported algorithms, parameters, and key usages.

### `subtle.importKey(format, keyData, algorithm, extractable, keyUsages)`

<!-- YAML
added: v15.0.0
changes:
  - version:
    - v26.10.0
    - v24.22.0
    pr-url: https://github.com/nodejs/node/pull/65759
    description: Hybrid KEM algorithms are now supported.
  - version:
    - v26.1.0
    - v24.18.0
    pr-url: https://github.com/nodejs/node/pull/62706
    description: Added JWK format support for ML-KEM key types.
  - version:
     - v25.9.0
     - v24.15.0
    pr-url: https://github.com/nodejs/node/pull/62218
    description: Importing ML-DSA and ML-KEM PKCS#8 keys
      without a seed is no longer supported.
  - version: v24.8.0
    pr-url: https://github.com/nodejs/node/pull/59647
    description: KMAC algorithms are now supported.
  - version: v24.7.0
    pr-url: https://github.com/nodejs/node/pull/59569
    description: ML-KEM algorithms are now supported.
  - version: v24.7.0
    pr-url: https://github.com/nodejs/node/pull/59365
    description: ChaCha20-Poly1305 algorithm is now supported.
  - version: v24.7.0
    pr-url: https://github.com/nodejs/node/pull/59365
    description: ML-DSA algorithms are now supported.
  - version:
    - v18.4.0
    - v16.17.0
    pr-url: https://github.com/nodejs/node/pull/42507
    description: Added `'Ed25519'`, `'Ed448'`, `'X25519'`, and `'X448'`
      algorithms.
  - version: v15.9.0
    pr-url: https://github.com/nodejs/node/pull/37203
    description: Removed `'NODE-DSA'` JWK import.
-->

* `format` {string} See [Key formats][].
* `keyData` {ArrayBuffer|TypedArray|DataView|Buffer|Object}

<!--lint disable maximum-line-length remark-lint-->

* `algorithm` {string|Algorithm|RsaHashedImportParams|EcKeyImportParams|HmacImportParams|KmacImportParams}

<!--lint enable maximum-line-length remark-lint-->

* `extractable` {boolean}
* `keyUsages` {string\[]} See [Key usages][].
* Returns: {Promise} Fulfills with a {CryptoKey} upon success.

This method attempts to interpret the provided `keyData`
as the given `format` to create a {CryptoKey} instance using the provided
`algorithm`, `extractable`, and `keyUsages` arguments. If the import is
successful, the returned promise will be resolved with a {CryptoKey}
representation of the key material.

See [Algorithm support][] for supported algorithms and their key formats.

### `subtle.sign(algorithm, key, data)`

<!-- YAML
added: v15.0.0
changes:
  - version: v24.8.0
    pr-url: https://github.com/nodejs/node/pull/59647
    description: KMAC algorithms are now supported.
  - version: v24.7.0
    pr-url: https://github.com/nodejs/node/pull/59365
    description: ML-DSA algorithms are now supported.
  - version:
    - v18.4.0
    - v16.17.0
    pr-url: https://github.com/nodejs/node/pull/42507
    description: Added `'Ed25519'`, and `'Ed448'` algorithms.
-->

<!--lint disable maximum-line-length remark-lint-->

* `algorithm` {string|Algorithm|RsaPssParams|EcdsaParams|ContextParams|KmacParams}
* `key` {CryptoKey}
* `data` {ArrayBuffer|TypedArray|DataView|Buffer}
* Returns: {Promise} Fulfills with an {ArrayBuffer} upon success.

<!--lint enable maximum-line-length remark-lint-->

Using the method and parameters given by `algorithm` and the keying material
provided by `key`, this method attempts to generate a cryptographic
signature of `data`. If successful, the returned promise is resolved with
an {ArrayBuffer} containing the generated signature.

See [Signatures and message authentication](#signatures-and-message-authentication)
for supported algorithms and parameters.

### `subtle.unwrapKey(format, wrappedKey, unwrappingKey, unwrapAlgorithm, unwrappedKeyAlgorithm, extractable, keyUsages)`

<!-- YAML
added: v15.0.0
changes:
  - version: v24.7.0
    pr-url: https://github.com/nodejs/node/pull/59539
    description: AES-OCB algorithm is now supported.
  - version: v24.7.0
    pr-url: https://github.com/nodejs/node/pull/59365
    description: ChaCha20-Poly1305 algorithm is now supported.
-->

* `format` {string} See [Key formats][].
* `wrappedKey` {ArrayBuffer|TypedArray|DataView|Buffer}
* `unwrappingKey` {CryptoKey}

<!--lint disable maximum-line-length remark-lint-->

* `unwrapAlgorithm` {string|Algorithm|RsaOaepParams|AesCtrParams|AesCbcParams|AeadParams}
* `unwrappedKeyAlgorithm` {string|Algorithm|RsaHashedImportParams|EcKeyImportParams|HmacImportParams|KmacImportParams}

<!--lint enable maximum-line-length remark-lint-->

* `extractable` {boolean}
* `keyUsages` {string\[]} See [Key usages][].
* Returns: {Promise} Fulfills with a {CryptoKey} upon success.

In cryptography, "wrapping a key" refers to exporting and then encrypting the
keying material. This method attempts to decrypt a wrapped
key and create a {CryptoKey} instance. It is equivalent to calling
[`subtle.decrypt()`][] first on the encrypted key data (using the `wrappedKey`,
`unwrapAlgorithm`, and `unwrappingKey` arguments as input) then passing the results
to the [`subtle.importKey()`][] method using the `unwrappedKeyAlgorithm`,
`extractable`, and `keyUsages` arguments as inputs. If successful, the returned
promise is resolved with a {CryptoKey} object.

See [Encryption and key wrapping](#encryption-and-key-wrapping) for wrapping
algorithms and [Algorithm support][] for the formats of keys to unwrap.

### `subtle.verify(algorithm, key, signature, data)`

<!-- YAML
added: v15.0.0
changes:
  - version: v24.8.0
    pr-url: https://github.com/nodejs/node/pull/59647
    description: KMAC algorithms are now supported.
  - version: v24.7.0
    pr-url: https://github.com/nodejs/node/pull/59365
    description: ML-DSA algorithms are now supported.
  - version:
    - v18.4.0
    - v16.17.0
    pr-url: https://github.com/nodejs/node/pull/42507
    description: Added `'Ed25519'`, and `'Ed448'` algorithms.
-->

<!--lint disable maximum-line-length remark-lint-->

* `algorithm` {string|Algorithm|RsaPssParams|EcdsaParams|ContextParams|KmacParams}
* `key` {CryptoKey}
* `signature` {ArrayBuffer|TypedArray|DataView|Buffer}
* `data` {ArrayBuffer|TypedArray|DataView|Buffer}
* Returns: {Promise} Fulfills with a {boolean} upon success.

<!--lint enable maximum-line-length remark-lint-->

Using the method and parameters given in `algorithm` and the keying material
provided by `key`, this method attempts to verify that `signature` is
a valid cryptographic signature of `data`. The returned promise is resolved
with either `true` or `false`.

See [Signatures and message authentication](#signatures-and-message-authentication)
for supported algorithms and parameters.

### `subtle.wrapKey(format, key, wrappingKey, wrapAlgorithm)`

<!-- YAML
added: v15.0.0
changes:
  - version: v24.7.0
    pr-url: https://github.com/nodejs/node/pull/59539
    description: AES-OCB algorithm is now supported.
  - version: v24.7.0
    pr-url: https://github.com/nodejs/node/pull/59365
    description: ChaCha20-Poly1305 algorithm is now supported.
-->

<!--lint disable maximum-line-length remark-lint-->

* `format` {string} See [Key formats][].
* `key` {CryptoKey}
* `wrappingKey` {CryptoKey}
* `wrapAlgorithm` {string|Algorithm|RsaOaepParams|AesCtrParams|AesCbcParams|AeadParams}
* Returns: {Promise} Fulfills with an {ArrayBuffer} upon success.

<!--lint enable maximum-line-length remark-lint-->

In cryptography, "wrapping a key" refers to exporting and then encrypting the
keying material. This method exports the keying material into
the format identified by `format`, then encrypts it using the method and
parameters specified by `wrapAlgorithm` and the keying material provided by
`wrappingKey`. It is the equivalent to calling [`subtle.exportKey()`][] using
`format` and `key` as the arguments, then passing the result to the
[`subtle.encrypt()`][] method using `wrappingKey` and `wrapAlgorithm` as inputs. If
successful, the returned promise will be resolved with an {ArrayBuffer}
containing the encrypted key data.

See [Encryption and key wrapping](#encryption-and-key-wrapping) for wrapping
algorithms and [Algorithm support][] for the formats of keys to wrap.

## Algorithm parameters

An algorithm identifier is either a {string} containing an algorithm name or
an {Algorithm} dictionary whose `name` property contains that name. Operations
that require additional parameters use the dictionaries below. The same
forms apply to `hash` members.

See [Algorithm catalog][] for the supported names and the dictionary used by
each operation. While described here as "classes", these are simple JavaScript
dictionary objects.

### Class: `Algorithm`

<!-- YAML
added: v15.0.0
-->

#### `Algorithm.name`

<!-- YAML
added: v15.0.0
-->

* Type: {string} The algorithm name. See [Algorithm catalog][].

### Class: `AeadParams`

<!-- YAML
added: v15.0.0
-->

#### `aeadParams.additionalData`

<!-- YAML
added: v15.0.0
-->

* Type: {ArrayBuffer|TypedArray|DataView|Buffer|undefined}

Extra input that is not encrypted but is included in the authentication
of the data. The use of `additionalData` is optional.

#### `aeadParams.iv`

<!-- YAML
added: v15.0.0
-->

* Type: {ArrayBuffer|TypedArray|DataView|Buffer}

The initialization vector must be unique for every encryption operation using a
given key.

#### `aeadParams.name`

<!-- YAML
added: v15.0.0
-->

* Type: {string} The name of an algorithm that uses this dictionary. See
  [AES ciphers](#aes-ciphers) and [ChaCha20-Poly1305](#chacha20-poly1305).

#### `aeadParams.tagLength`

<!-- YAML
added: v15.0.0
-->

* Type: {number} The size in bits of the generated authentication tag.

### Class: `AesDerivedKeyParams`

<!-- YAML
added: v15.0.0
-->

#### `aesDerivedKeyParams.name`

<!-- YAML
added: v15.0.0
-->

* Type: {string} The name of an [AES cipher](#aes-ciphers) or
  [AES-KW](#aes-kw) algorithm.

#### `aesDerivedKeyParams.length`

<!-- YAML
added: v15.0.0
-->

* Type: {number}

The length of the AES key to be derived. This must be either `128`, `192`,
or `256`.

### Class: `AesCbcParams`

<!-- YAML
added: v15.0.0
-->

#### `aesCbcParams.iv`

<!-- YAML
added: v15.0.0
-->

* Type: {ArrayBuffer|TypedArray|DataView|Buffer}

Provides the initialization vector. It must be exactly 16-bytes in length
and should be unpredictable and cryptographically random.

#### `aesCbcParams.name`

<!-- YAML
added: v15.0.0
-->

* Type: {string} The [AES-CBC](#aes-ciphers) algorithm name.

### Class: `AesCtrParams`

<!-- YAML
added: v15.0.0
-->

#### `aesCtrParams.counter`

<!-- YAML
added: v15.0.0
-->

* Type: {ArrayBuffer|TypedArray|DataView|Buffer}

The initial value of the counter block. This must be exactly 16 bytes long.

The `AES-CTR` method uses the rightmost `length` bits of the block as the
counter and the remaining bits as the nonce.

#### `aesCtrParams.length`

<!-- YAML
added: v15.0.0
-->

* Type: {number} The number of bits in the `aesCtrParams.counter` that are
  to be used as the counter.

#### `aesCtrParams.name`

<!-- YAML
added: v15.0.0
-->

* Type: {string} The [AES-CTR](#aes-ciphers) algorithm name.

### Class: `AesKeyGenParams`

<!-- YAML
added: v15.0.0
-->

#### `aesKeyGenParams.length`

<!-- YAML
added: v15.0.0
-->

* Type: {number}

The length of the AES key to be generated. This must be either `128`, `192`,
or `256`.

#### `aesKeyGenParams.name`

<!-- YAML
added: v15.0.0
-->

* Type: {string} The name of an [AES cipher](#aes-ciphers) or
  [AES-KW](#aes-kw) algorithm.

### Class: `Argon2Params`

<!-- YAML
added: v24.8.0
-->

#### `argon2Params.associatedData`

<!-- YAML
added: v24.8.0
-->

* Type: {ArrayBuffer|TypedArray|DataView|Buffer}

Represents the optional associated data.

#### `argon2Params.memory`

<!-- YAML
added: v24.8.0
-->

* Type: {number}

Represents the memory size in kibibytes. It must be at least 8 times the degree of parallelism.

#### `argon2Params.name`

<!-- YAML
added: v24.8.0
-->

* Type: {string} The name of an [Argon2](#argon2) algorithm.

#### `argon2Params.nonce`

<!-- YAML
added: v24.8.0
-->

* Type: {ArrayBuffer|TypedArray|DataView|Buffer}

Represents the nonce, which is a salt for password hashing applications.

#### `argon2Params.parallelism`

<!-- YAML
added: v24.8.0
-->

* Type: {number}

Represents the degree of parallelism.

#### `argon2Params.passes`

<!-- YAML
added: v24.8.0
-->

* Type: {number}

Represents the number of passes.

#### `argon2Params.secretValue`

<!-- YAML
added: v24.8.0
-->

* Type: {ArrayBuffer|TypedArray|DataView|Buffer}

Represents the optional secret value.

#### `argon2Params.version`

<!-- YAML
added: v24.8.0
-->

* Type: {number}

Represents the Argon2 version number. The default and currently only defined version is `19` (`0x13`).

### Class: `ContextParams`

<!-- YAML
added: v24.7.0
-->

#### `contextParams.name`

<!-- YAML
added: v24.7.0
-->

* Type: {string} The [Ed448](#eddsa) algorithm name or the name of an
  [ML-DSA](#ml-dsa) algorithm.

#### `contextParams.context`

<!-- YAML
added: v24.7.0
changes:
  - version: v24.8.0
    pr-url: https://github.com/nodejs/node/pull/59570
    description: Non-empty context is now supported.
-->

* Type: {ArrayBuffer|TypedArray|DataView|Buffer|undefined}

The `context` member represents the optional context data to associate with
the message.

### Class: `CShakeParams`

<!-- YAML
added: v24.7.0
changes:
  - version:
     - v25.9.0
     - v24.15.0
    pr-url: https://github.com/nodejs/node/pull/61875
    description: Renamed `cShakeParams.length` to `cShakeParams.outputLength`.
-->

When both `functionName` and `customization` are empty or `undefined`, cSHAKE is
equivalent to plain SHAKE.

#### `cShakeParams.name`

<!-- YAML
added: v24.7.0
-->

* Type: {string} The name of a [cSHAKE](#cshake) algorithm.

#### `cShakeParams.outputLength`

<!-- YAML
added:
 - v25.9.0
 - v24.15.0
-->

* Type: {number} The required output length in bits. Must be a multiple of 8.

#### `cShakeParams.functionName`

<!-- YAML
added: v24.7.0
changes:
  - version:
     - v26.4.0
     - v24.19.0
    pr-url: https://github.com/nodejs/node/pull/63988
    description: Named cSHAKE variants are now accepted.
-->

* Type: {ArrayBuffer|TypedArray|DataView|Buffer|undefined}

The optional `functionName` member represents the NIST function-name byte string
used to domain-separate functions built on top of cSHAKE. It defaults to an empty
byte string. Accepted values are:

* empty or `undefined`
* the ASCII byte sequence `'KMAC'`
* the ASCII byte sequence `'TupleHash'`
* the ASCII byte sequence `'ParallelHash'`

#### `cShakeParams.customization`

<!-- YAML
added: v24.7.0
changes:
  - version:
     - v26.4.0
     - v24.19.0
    pr-url: https://github.com/nodejs/node/pull/63988
    description: Non-empty customization is now supported.
-->

* Type: {ArrayBuffer|TypedArray|DataView|Buffer|undefined}

The optional `customization` member is a byte string of at most 512 bytes without
null bytes. It defaults to an empty byte string.

### Class: `EcdhKeyDeriveParams`

<!-- YAML
added: v15.0.0
-->

#### `ecdhKeyDeriveParams.name`

<!-- YAML
added: v15.0.0
-->

* Type: {string} The [ECDH](#ecdh) algorithm name or the name of an
  [X25519 or X448](#x25519-and-x448) algorithm.

#### `ecdhKeyDeriveParams.public`

<!-- YAML
added: v15.0.0
-->

* Type: {CryptoKey}

ECDH key derivation operates by taking as input one party's private key and
another party's public key -- using both to generate a common shared secret.
The `ecdhKeyDeriveParams.public` property is set to the other party's public
key.

### Class: `EcdsaParams`

<!-- YAML
added: v15.0.0
-->

#### `ecdsaParams.hash`

<!-- YAML
added: v15.0.0
changes:
  - version: v24.7.0
    pr-url: https://github.com/nodejs/node/pull/59365
    description: SHA-3 algorithms are now supported.
-->

* Type: {string|Algorithm}

Identifies one of the [Hash algorithms][].

#### `ecdsaParams.name`

<!-- YAML
added: v15.0.0
-->

* Type: {string} The [ECDSA](#ecdsa) algorithm name.

### Class: `EcKeyGenParams`

<!-- YAML
added: v15.0.0
-->

#### `ecKeyGenParams.name`

<!-- YAML
added: v15.0.0
-->

* Type: {string} The [ECDSA](#ecdsa) or [ECDH](#ecdh) algorithm name.

#### `ecKeyGenParams.namedCurve`

<!-- YAML
added: v15.0.0
-->

* Type: {string} Must be one of `'P-256'`, `'P-384'`, `'P-521'`.

### Class: `EcKeyImportParams`

<!-- YAML
added: v15.0.0
-->

#### `ecKeyImportParams.name`

<!-- YAML
added: v15.0.0
-->

* Type: {string} The [ECDSA](#ecdsa) or [ECDH](#ecdh) algorithm name.

#### `ecKeyImportParams.namedCurve`

<!-- YAML
added: v15.0.0
-->

* Type: {string} Must be one of `'P-256'`, `'P-384'`, `'P-521'`.

### Class: `HkdfParams`

<!-- YAML
added: v15.0.0
-->

#### `hkdfParams.hash`

<!-- YAML
added: v15.0.0
changes:
  - version: v24.7.0
    pr-url: https://github.com/nodejs/node/pull/59365
    description: SHA-3 algorithms are now supported.
-->

* Type: {string|Algorithm}

Identifies one of the [Hash algorithms][].

#### `hkdfParams.info`

<!-- YAML
added: v15.0.0
-->

* Type: {ArrayBuffer|TypedArray|DataView|Buffer}

Provides application-specific contextual input to the HKDF algorithm.
This can be zero-length but must be provided.

#### `hkdfParams.name`

<!-- YAML
added: v15.0.0
-->

* Type: {string} The [HKDF](#hkdf) algorithm name.

#### `hkdfParams.salt`

<!-- YAML
added: v15.0.0
-->

* Type: {ArrayBuffer|TypedArray|DataView|Buffer}

The salt value significantly improves the strength of the HKDF algorithm.
It should be random or pseudorandom and should be the same length as the
output of the digest function (for instance, if using `'SHA-256'` as the
digest, the salt should be 256-bits of random data).

### Class: `HmacImportParams`

<!-- YAML
added: v15.0.0
-->

#### `hmacImportParams.hash`

<!-- YAML
added: v15.0.0
changes:
  - version: v24.7.0
    pr-url: https://github.com/nodejs/node/pull/59365
    description: SHA-3 algorithms are now supported.
-->

* Type: {string|Algorithm}

Identifies one of the [Hash algorithms][].

#### `hmacImportParams.length`

<!-- YAML
added: v15.0.0
-->

* Type: {number}

The optional number of bits in the HMAC key. This is optional and should
be omitted for most cases.

#### `hmacImportParams.name`

<!-- YAML
added: v15.0.0
-->

* Type: {string} The [HMAC](#hmac) algorithm name.

### Class: `HmacKeyGenParams`

<!-- YAML
added: v15.0.0
-->

#### `hmacKeyGenParams.hash`

<!-- YAML
added: v15.0.0
changes:
  - version: v24.7.0
    pr-url: https://github.com/nodejs/node/pull/59365
    description: SHA-3 algorithms are now supported.
-->

* Type: {string|Algorithm}

Identifies one of the [Hash algorithms][].

#### `hmacKeyGenParams.length`

<!-- YAML
added: v15.0.0
-->

* Type: {number}

The number of bits to generate for the HMAC key. If omitted,
the length will be determined by the hash algorithm used.
This is optional and should be omitted for most cases.

#### `hmacKeyGenParams.name`

<!-- YAML
added: v15.0.0
-->

* Type: {string} The [HMAC](#hmac) algorithm name.

### Class: `KangarooTwelveParams`

<!-- YAML
added:
 - v25.9.0
 - v24.18.0
-->

#### `kangarooTwelveParams.customization`

<!-- YAML
added:
 - v25.9.0
 - v24.18.0
changes:
  - version:
     - v26.6.0
     - v24.20.0
    pr-url: https://github.com/nodejs/node/pull/64557
    description: Limit customization to 512 bytes.
-->

* Type: {ArrayBuffer|TypedArray|DataView|Buffer|undefined}

The optional customization byte string for KangarooTwelve. It must not exceed
512 bytes and defaults to an empty byte string.

#### `kangarooTwelveParams.name`

<!-- YAML
added:
 - v25.9.0
 - v24.18.0
-->

* Type: {string} The name of a [KangarooTwelve](#kangarootwelve) algorithm.

#### `kangarooTwelveParams.outputLength`

<!-- YAML
added:
 - v25.9.0
 - v24.18.0
-->

* Type: {number} The required output length in bits. Must be a nonzero
  multiple of 8.

### Class: `KmacImportParams`

<!-- YAML
added: v24.8.0
-->

#### `kmacImportParams.length`

<!-- YAML
added: v24.8.0
-->

* Type: {number}

The optional number of bits in the KMAC key. This is optional and should
be omitted for most cases. The key length must be at least 32 and a multiple of 8.

#### `kmacImportParams.name`

<!-- YAML
added: v24.8.0
-->

* Type: {string} The name of a [KMAC](#kmac) algorithm.

### Class: `KmacKeyGenParams`

<!-- YAML
added: v24.8.0
-->

#### `kmacKeyGenParams.length`

<!-- YAML
added: v24.8.0
-->

* Type: {number}

The number of bits to generate for the KMAC key. If omitted,
the length will be determined by the KMAC algorithm used.
This is optional and should be omitted for most cases. Must be at least 32 and a
multiple of 8.

#### `kmacKeyGenParams.name`

<!-- YAML
added: v24.8.0
-->

* Type: {string} The name of a [KMAC](#kmac) algorithm.

### Class: `KmacParams`

<!-- YAML
added: v24.8.0
changes:
  - version:
     - v25.9.0
     - v24.15.0
    pr-url: https://github.com/nodejs/node/pull/61875
    description: Renamed `kmacParams.length` to `kmacParams.outputLength`.
-->

#### `kmacParams.name`

<!-- YAML
added: v24.8.0
-->

* Type: {string} The name of a [KMAC](#kmac) algorithm.

#### `kmacParams.outputLength`

<!-- YAML
added:
 - v25.9.0
 - v24.15.0
-->

* Type: {number} The required output length in bits. Must be a multiple of 8.

#### `kmacParams.customization`

<!-- YAML
added: v24.8.0
-->

* Type: {ArrayBuffer|TypedArray|DataView|Buffer|undefined}

The optional customization byte string. It defaults to an empty byte string.

### Class: `Pbkdf2Params`

<!-- YAML
added: v15.0.0
-->

#### `pbkdf2Params.hash`

<!-- YAML
added: v15.0.0
changes:
  - version: v24.7.0
    pr-url: https://github.com/nodejs/node/pull/59365
    description: SHA-3 algorithms are now supported.
-->

* Type: {string|Algorithm}

Identifies one of the [Hash algorithms][].

#### `pbkdf2Params.iterations`

<!-- YAML
added: v15.0.0
-->

* Type: {number}

The number of iterations the PBKDF2 algorithm should make when deriving bits.

#### `pbkdf2Params.name`

<!-- YAML
added: v15.0.0
-->

* Type: {string} The [PBKDF2](#pbkdf2) algorithm name.

#### `pbkdf2Params.salt`

<!-- YAML
added: v15.0.0
-->

* Type: {ArrayBuffer|TypedArray|DataView|Buffer}

Should be at least 16 random or pseudorandom bytes.

### Class: `RsaHashedImportParams`

<!-- YAML
added: v15.0.0
-->

#### `rsaHashedImportParams.hash`

<!-- YAML
added: v15.0.0
changes:
  - version: v24.7.0
    pr-url: https://github.com/nodejs/node/pull/59365
    description: SHA-3 algorithms are now supported.
-->

* Type: {string|Algorithm}

Identifies one of the [Hash algorithms][].

#### `rsaHashedImportParams.name`

<!-- YAML
added: v15.0.0
-->

* Type: {string} The name of an [RSA signature](#rsa-signatures) or
  [RSA-OAEP](#rsa-oaep) algorithm.

### Class: `RsaHashedKeyGenParams`

<!-- YAML
added: v15.0.0
-->

#### `rsaHashedKeyGenParams.hash`

<!-- YAML
added: v15.0.0
changes:
  - version: v24.7.0
    pr-url: https://github.com/nodejs/node/pull/59365
    description: SHA-3 algorithms are now supported.
-->

* Type: {string|Algorithm}

Identifies one of the [Hash algorithms][].

#### `rsaHashedKeyGenParams.modulusLength`

<!-- YAML
added: v15.0.0
-->

* Type: {number}

The length in bits of the RSA modulus. As a best practice, this should be
at least `2048`.

#### `rsaHashedKeyGenParams.name`

<!-- YAML
added: v15.0.0
-->

* Type: {string} The name of an [RSA signature](#rsa-signatures) or
  [RSA-OAEP](#rsa-oaep) algorithm.

#### `rsaHashedKeyGenParams.publicExponent`

<!-- YAML
added: v15.0.0
-->

* Type: {Uint8Array}

The RSA public exponent. This must be a {Uint8Array} containing a big-endian,
unsigned integer that must fit within 32-bits. The {Uint8Array} may contain an
arbitrary number of leading zero-bits. The value must be a prime number. Unless
there is reason to use a different value, use `new Uint8Array([1, 0, 1])`
(65537) as the public exponent.

### Class: `RsaOaepParams`

<!-- YAML
added: v15.0.0
-->

#### `rsaOaepParams.label`

<!-- YAML
added: v15.0.0
-->

* Type: {ArrayBuffer|TypedArray|DataView|Buffer}

An additional collection of bytes that will not be encrypted, but will be bound
to the generated ciphertext.

The `rsaOaepParams.label` parameter is optional.

#### `rsaOaepParams.name`

<!-- YAML
added: v15.0.0
-->

* Type: {string} The [RSA-OAEP](#rsa-oaep) algorithm name.

### Class: `RsaPssParams`

<!-- YAML
added: v15.0.0
-->

#### `rsaPssParams.name`

<!-- YAML
added: v15.0.0
-->

* Type: {string} The [RSA-PSS](#rsa-signatures) algorithm name.

#### `rsaPssParams.saltLength`

<!-- YAML
added: v15.0.0
-->

* Type: {number}

The length (in bytes) of the random salt to use.

### Class: `TurboShakeParams`

<!-- YAML
added:
 - v25.9.0
 - v24.18.0
-->

#### `turboShakeParams.domainSeparation`

<!-- YAML
added:
 - v25.9.0
 - v24.18.0
-->

* Type: {number|undefined}

The optional domain separation byte (0x01-0x7f). Defaults to `0x1f`.

#### `turboShakeParams.name`

<!-- YAML
added:
 - v25.9.0
 - v24.18.0
-->

* Type: {string} The name of a [TurboSHAKE](#turboshake) algorithm.

#### `turboShakeParams.outputLength`

<!-- YAML
added:
 - v25.9.0
 - v24.18.0
-->

* Type: {number} The required output length in bits. Must be a nonzero
  multiple of 8.

## Key algorithm dictionaries

The [`cryptoKey.algorithm`](#cryptokeyalgorithm) property uses the following dictionaries
to identify a key's algorithm and its associated parameters. These are simple
JavaScript dictionary objects.

### Class: `KeyAlgorithm`

<!-- YAML
added: v15.0.0
-->

#### `keyAlgorithm.name`

<!-- YAML
added: v15.0.0
-->

* Type: {string} The algorithm name. See [Algorithm catalog][].

### Class: `AesKeyAlgorithm`

<!-- YAML
added: v15.0.0
-->

#### `aesKeyAlgorithm.length`

<!-- YAML
added: v15.0.0
-->

* Type: {number}

The length of the AES key in bits.

#### `aesKeyAlgorithm.name`

<!-- YAML
added: v15.0.0
-->

* Type: {string} The name of an [AES cipher](#aes-ciphers) or
  [AES-KW](#aes-kw) algorithm.

### Class: `EcKeyAlgorithm`

<!-- YAML
added: v15.0.0
-->

#### `ecKeyAlgorithm.name`

<!-- YAML
added: v15.0.0
-->

* Type: {string} The [ECDSA](#ecdsa) or [ECDH](#ecdh) algorithm name.

#### `ecKeyAlgorithm.namedCurve`

<!-- YAML
added: v15.0.0
-->

* Type: {string}

### Class: `HmacKeyAlgorithm`

<!-- YAML
added: v15.0.0
-->

#### `hmacKeyAlgorithm.hash`

<!-- YAML
added: v15.0.0
-->

* Type: {Algorithm}

#### `hmacKeyAlgorithm.length`

<!-- YAML
added: v15.0.0
-->

* Type: {number}

The length of the HMAC key in bits.

#### `hmacKeyAlgorithm.name`

<!-- YAML
added: v15.0.0
-->

* Type: {string} The [HMAC](#hmac) algorithm name.

### Class: `KmacKeyAlgorithm`

<!-- YAML
added: v24.8.0
-->

#### `kmacKeyAlgorithm.length`

<!-- YAML
added: v24.8.0
-->

* Type: {number}

The length of the KMAC key in bits.

#### `kmacKeyAlgorithm.name`

<!-- YAML
added: v24.8.0
-->

* Type: {string} The name of a [KMAC](#kmac) algorithm.

### Class: `RsaHashedKeyAlgorithm`

<!-- YAML
added: v15.0.0
-->

#### `rsaHashedKeyAlgorithm.hash`

<!-- YAML
added: v15.0.0
-->

* Type: {Algorithm}

#### `rsaHashedKeyAlgorithm.modulusLength`

<!-- YAML
added: v15.0.0
-->

* Type: {number}

The length in bits of the RSA modulus.

#### `rsaHashedKeyAlgorithm.name`

<!-- YAML
added: v15.0.0
-->

* Type: {string} The name of an [RSA signature](#rsa-signatures) or
  [RSA-OAEP](#rsa-oaep) algorithm.

#### `rsaHashedKeyAlgorithm.publicExponent`

<!-- YAML
added: v15.0.0
-->

* Type: {Uint8Array}

The RSA public exponent.

## Result dictionaries

The key encapsulation methods return the following simple JavaScript dictionary
objects.

### Class: `EncapsulatedBits`

<!-- YAML
added: v24.7.0
-->

A temporary symmetric secret key (represented as {ArrayBuffer}) for message encryption
and the ciphertext (that can be transmitted to the message recipient along with the
message) encrypted by this shared key. The recipient uses their private key to determine
what the shared key is which then allows them to decrypt the message.

#### `encapsulatedBits.ciphertext`

<!-- YAML
added: v24.7.0
-->

* Type: {ArrayBuffer}

#### `encapsulatedBits.sharedKey`

<!-- YAML
added: v24.7.0
-->

* Type: {ArrayBuffer}

### Class: `EncapsulatedKey`

<!-- YAML
added: v24.7.0
-->

A temporary symmetric secret key (represented as {CryptoKey}) for message encryption
and the ciphertext (that can be transmitted to the message recipient along with the
message) encrypted by this shared key. The recipient uses their private key to determine
what the shared key is which then allows them to decrypt the message.

#### `encapsulatedKey.ciphertext`

<!-- YAML
added: v24.7.0
-->

* Type: {ArrayBuffer}

#### `encapsulatedKey.sharedKey`

<!-- YAML
added: v24.7.0
-->

* Type: {CryptoKey}

## Examples

<a id="generating-keys"></a> <a id="aes-keys"></a> <a id="ecdsa-key-pairs"></a> <a id="ed25519x25519-key-pairs"></a> <a id="hmac-keys"></a> <a id="rsa-key-pairs"></a>

Each example is self-contained and generates or imports the keys it uses.
See [`subtle.generateKey()`][] and [Algorithm support][] for key generation
parameters and supported algorithms.

### Digest

Hash a UTF-8 string and encode the digest as hexadecimal.

```mjs
const { subtle } = globalThis.crypto;
const data = new TextEncoder().encode('Hello, world!');
const digest = await subtle.digest('SHA-256', data);

console.log(new Uint8Array(digest).toHex());
// 315f5bdb76d078c43b8ac0064e4a0164612b1fce77c869345bfc94c75894edd3
```

#### Extendable-output digest

TurboSHAKE256 is an extendable-output function (XOF). Set `outputLength` in
bits to choose the digest length. This example requests 512 bits (64 bytes).

<!-- eslint-disable @stylistic/js/max-len -->

```mjs
const { subtle } = globalThis.crypto;
const data = new TextEncoder().encode('Hello, world!');
const digest = await subtle.digest({
  name: 'TurboSHAKE256',
  outputLength: 512,
}, data);

console.log(new Uint8Array(digest).toHex());
// d803c703432cee0d62b5ff89af75bb4b6ed280f5db1bddcdf7d22f02b5c2e0875c8808ef6c21ee4f949f8875672a0ab1108cb5e022141f2f2b652654aa4b96fc
```

### Encryption and decryption

Generate an AES-GCM key, encrypt a message, and decrypt it using the same key
and initialization vector.

```mjs
const { subtle } = globalThis.crypto;
const key = await subtle.generateKey(
  { name: 'AES-GCM', length: 256 },
  false,
  ['encrypt', 'decrypt'],
);
const iv = crypto.getRandomValues(new Uint8Array(12));
const data = new TextEncoder().encode('Hello, world!');
const ciphertext = await subtle.encrypt({ name: 'AES-GCM', iv }, key, data);
const plaintext = await subtle.decrypt({ name: 'AES-GCM', iv }, key, ciphertext);

console.log(new TextDecoder().decode(plaintext));
// Hello, world!
```

### Sign and verify

Generate an ML-DSA-65 key pair, sign with the private key, and verify with the
public key.

```mjs
const { subtle } = globalThis.crypto;
const { privateKey, publicKey } = await subtle.generateKey(
  'ML-DSA-65',
  false,
  ['sign', 'verify'],
);
const data = new TextEncoder().encode('Hello, world!');
const signature = await subtle.sign('ML-DSA-65', privateKey, data);
const verified = await subtle.verify('ML-DSA-65', publicKey, signature, data);

console.log(verified);
// true
```

### Exporting and importing keys

Export a public key as SPKI, then import it for verification. The generated
private key remains non-extractable.

```mjs
const { subtle } = globalThis.crypto;
const { privateKey, publicKey } = await subtle.generateKey(
  'ML-DSA-65',
  false,
  ['sign', 'verify'],
);
const spki = await subtle.exportKey('spki', publicKey);
const importedKey = await subtle.importKey('spki', spki, 'ML-DSA-65', false, ['verify']);
const data = new TextEncoder().encode('Hello, world!');
const signature = await subtle.sign('ML-DSA-65', privateKey, data);

console.log(await subtle.verify('ML-DSA-65', importedKey, signature, data));
// true
```

### Wrapping and unwrapping keys

Wrap an extractable AES key with AES-KW, then restore it as a non-extractable
key and use it to decrypt a message.

```mjs
const { subtle } = globalThis.crypto;
const key = await subtle.generateKey(
  { name: 'AES-GCM', length: 256 },
  true,
  ['encrypt', 'decrypt'],
);
const wrappingKey = await subtle.generateKey(
  { name: 'AES-KW', length: 256 },
  false,
  ['wrapKey', 'unwrapKey'],
);
const wrappedKey = await subtle.wrapKey('raw-secret', key, wrappingKey, 'AES-KW');
const unwrappedKey = await subtle.unwrapKey(
  'raw-secret',
  wrappedKey,
  wrappingKey,
  'AES-KW',
  { name: 'AES-GCM', length: 256 },
  false,
  ['encrypt', 'decrypt'],
);
const iv = crypto.getRandomValues(new Uint8Array(12));
const data = new TextEncoder().encode('Hello, world!');
const ciphertext = await subtle.encrypt({ name: 'AES-GCM', iv }, key, data);
const plaintext = await subtle.decrypt(
  { name: 'AES-GCM', iv },
  unwrappedKey,
  ciphertext,
);

console.log(new TextDecoder().decode(plaintext));
// Hello, world!
```

### Deriving bits and keys

#### Deriving bits

Use HKDF to derive 256 bits from random key material.

```mjs
const { subtle } = globalThis.crypto;
const keyMaterial = await subtle.importKey(
  'raw-secret',
  crypto.getRandomValues(new Uint8Array(32)),
  'HKDF',
  false,
  ['deriveBits'],
);
const bits = await subtle.deriveBits({
  name: 'HKDF',
  hash: 'SHA-256',
  salt: crypto.getRandomValues(new Uint8Array(16)),
  info: new TextEncoder().encode('example key derivation'),
}, keyMaterial, 256);

console.log(bits.byteLength);
// 32
```

#### Deriving a key from a password

Use PBKDF2 to derive a non-extractable AES-GCM key from a password.

```mjs
const { subtle } = globalThis.crypto;
const passwordKey = await subtle.importKey(
  'raw-secret',
  new TextEncoder().encode('correct horse battery staple'),
  'PBKDF2',
  false,
  ['deriveKey'],
);
const key = await subtle.deriveKey({
  name: 'PBKDF2',
  hash: 'SHA-256',
  salt: crypto.getRandomValues(new Uint8Array(16)),
  iterations: 100_000,
}, passwordKey, { name: 'AES-GCM', length: 256 }, false, ['encrypt', 'decrypt']);

console.log(key.type, key.extractable);
// secret false
```

### Establishing a shared key

<a id="key-encapsulation"></a>

Use ML-KEM-768 to establish non-extractable HKDF keys for the sender and
recipient. Derive AES-GCM keys with HKDF-SHA384, then encrypt and decrypt a message.

```mjs
const { subtle } = globalThis.crypto;
const recipient = await subtle.generateKey(
  'ML-KEM-768', false, ['encapsulateKey', 'decapsulateKey'],
);
const { sharedKey: senderHkdfKey, ciphertext: encapsulatedKey } =
  await subtle.encapsulateKey(
    'ML-KEM-768', recipient.publicKey, 'HKDF', false, ['deriveKey'],
  );
const recipientHkdfKey = await subtle.decapsulateKey(
  'ML-KEM-768', recipient.privateKey, encapsulatedKey, 'HKDF', false, ['deriveKey'],
);
const hkdfParams = {
  name: 'HKDF',
  hash: 'SHA-384',
  salt: crypto.getRandomValues(new Uint8Array(48)),
  info: new TextEncoder().encode('example AES-GCM key'),
};
const senderKey = await subtle.deriveKey(
  hkdfParams, senderHkdfKey, { name: 'AES-GCM', length: 256 }, false, ['encrypt'],
);
const recipientKey = await subtle.deriveKey(
  hkdfParams, recipientHkdfKey, { name: 'AES-GCM', length: 256 }, false, ['decrypt'],
);
const iv = crypto.getRandomValues(new Uint8Array(12));
const data = new TextEncoder().encode('Hello, world!');
const ciphertext = await subtle.encrypt({ name: 'AES-GCM', iv }, senderKey, data);
const plaintext = await subtle.decrypt(
  { name: 'AES-GCM', iv },
  recipientKey,
  ciphertext,
);

console.log(new TextDecoder().decode(plaintext));
// Hello, world!
```

### Checking for runtime algorithm support

Check whether ML-DSA-65 key generation and signing with context data are
supported.

```mjs
const algorithm = {
  name: 'ML-DSA-65',
  context: new TextEncoder().encode('example signing context'),
};

console.log(SubtleCrypto.supports('generateKey', algorithm.name));
console.log(SubtleCrypto.supports('sign', algorithm));
```

## Modern Algorithms in the Web Cryptography API

> Stability: 1.1 - Active development

Node.js implements algorithms, methods, and key formats from the
[Modern Algorithms in the Web Cryptography API](https://wicg.github.io/webcrypto-modern-algos/)
WICG proposal. See [Algorithm support][] for the implemented algorithms and
[Key formats][] for their key representations.

## Secure Curves in the Web Cryptography API

> Stability: 1.1 - Active development

Node.js implements the additional curves from the
[Secure Curves in the Web Cryptography API](https://wicg.github.io/webcrypto-secure-curves/)
WICG proposal. See [EdDSA][] and [X25519 and X448][] for support details.

[^secure-curves]: See [Secure Curves in the Web Cryptography API][]

[^modern-algos]: See [Modern Algorithms in the Web Cryptography API][]

[Algorithm catalog]: #algorithm-support
[Algorithm support]: #algorithm-support
[Checking for runtime algorithm support]: #checking-for-runtime-algorithm-support
[EdDSA]: #eddsa
[Hash algorithms]: #hash-algorithms
[JSON Web Key]: https://tools.ietf.org/html/rfc7517
[Key formats]: #key-formats
[Key usages]: #cryptokeyusages
[Modern Algorithms in the Web Cryptography API]: #modern-algorithms-in-the-web-cryptography-api
[RFC 4122]: https://www.rfc-editor.org/rfc/rfc4122.txt
[Secure Curves in the Web Cryptography API]: #secure-curves-in-the-web-cryptography-api
[Web Crypto API]: https://www.w3.org/TR/WebCryptoAPI/
[X25519 and X448]: #x25519-and-x448
[`SubtleCrypto.supports()`]: #static-method-subtlecryptosupportsoperation-algorithm-lengthoradditionalalgorithm
[`subtle.decapsulateBits()`]: #subtledecapsulatebitsdecapsulationalgorithm-decapsulationkey-ciphertext
[`subtle.decapsulateKey()`]: #subtledecapsulatekeydecapsulationalgorithm-decapsulationkey-ciphertext-sharedkeyalgorithm-extractable-keyusages
[`subtle.decrypt()`]: #subtledecryptalgorithm-key-data
[`subtle.deriveBits()`]: #subtlederivebitsalgorithm-basekey-length
[`subtle.deriveKey()`]: #subtlederivekeyalgorithm-basekey-derivedkeytype-extractable-keyusages
[`subtle.digest()`]: #subtledigestalgorithm-data
[`subtle.encapsulateBits()`]: #subtleencapsulatebitsencapsulationalgorithm-encapsulationkey
[`subtle.encapsulateKey()`]: #subtleencapsulatekeyencapsulationalgorithm-encapsulationkey-sharedkeyalgorithm-extractable-keyusages
[`subtle.encrypt()`]: #subtleencryptalgorithm-key-data
[`subtle.exportKey()`]: #subtleexportkeyformat-key
[`subtle.generateKey()`]: #subtlegeneratekeyalgorithm-extractable-keyusages
[`subtle.getPublicKey()`]: #subtlegetpublickeykey-keyusages
[`subtle.importKey()`]: #subtleimportkeyformat-keydata-algorithm-extractable-keyusages
[`subtle.sign()`]: #subtlesignalgorithm-key-data
[`subtle.unwrapKey()`]: #subtleunwrapkeyformat-wrappedkey-unwrappingkey-unwrapalgorithm-unwrappedkeyalgorithm-extractable-keyusages
[`subtle.verify()`]: #subtleverifyalgorithm-key-signature-data
[`subtle.wrapKey()`]: #subtlewrapkeyformat-key-wrappingkey-wrapalgorithm
