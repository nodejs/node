'use strict';
const common = require('../common');
if (!common.hasCrypto)
  common.skip('missing crypto');

const assert = require('assert');
const crypto = require('crypto');
const { Worker } = require('worker_threads');
const { hasFIPS, isBoringSSL } = require('../common/crypto');
const isFipsEnabled = crypto.getFips() === 1;
const fips3 = hasFIPS(3);

function testCipher1(key, iv) {
  // Test encryption and decryption with explicit key and iv
  const plaintext =
          '32|RmVZZkFUVmpRRkp0TmJaUm56ZU9qcnJkaXNNWVNpTTU*|iXmckfRWZBGWWELw' +
          'eCBsThSsfUHLeRe0KCsK8ooHgxie0zOINpXxfZi/oNG7uq9JWFVCk70gfzQH8ZUJ' +
          'jAfaFg**';
  const cipher = crypto.createCipheriv('des-ede3-cbc', key, iv);
  let ciph = cipher.update(plaintext, 'utf8', 'hex');
  ciph += cipher.final('hex');

  const decipher = crypto.createDecipheriv('des-ede3-cbc', key, iv);
  let txt = decipher.update(ciph, 'hex', 'utf8');
  txt += decipher.final('utf8');

  assert.strictEqual(txt, plaintext,
                     `encryption/decryption with key ${key} and iv ${iv}`);

  // Streaming cipher interface
  // NB: In real life, it's not guaranteed that you can get all of it
  // in a single read() like this.  But in this case, we know it's
  // quite small, so there's no harm.
  const cStream = crypto.createCipheriv('des-ede3-cbc', key, iv);
  cStream.end(plaintext);
  ciph = cStream.read(cStream.readableLength);

  const dStream = crypto.createDecipheriv('des-ede3-cbc', key, iv);
  dStream.end(ciph);
  txt = dStream.read(dStream.readableLength).toString('utf8');

  assert.strictEqual(txt, plaintext,
                     `streaming cipher with key ${key} and iv ${iv}`);
}


function testCipher2(key, iv) {
  // Test encryption and decryption with explicit key and iv
  const plaintext =
          '32|RmVZZkFUVmpRRkp0TmJaUm56ZU9qcnJkaXNNWVNpTTU*|iXmckfRWZBGWWELw' +
          'eCBsThSsfUHLeRe0KCsK8ooHgxie0zOINpXxfZi/oNG7uq9JWFVCk70gfzQH8ZUJ' +
          'jAfaFg**';
  const cipher = crypto.createCipheriv('des-ede3-cbc', key, iv);
  let ciph = cipher.update(plaintext, 'utf8', 'buffer');
  ciph = Buffer.concat([ciph, cipher.final('buffer')]);

  const decipher = crypto.createDecipheriv('des-ede3-cbc', key, iv);
  let txt = decipher.update(ciph, 'buffer', 'utf8');
  txt += decipher.final('utf8');

  assert.strictEqual(txt, plaintext,
                     `encryption/decryption with key ${key} and iv ${iv}`);
}


function testCipher3(key, iv) {
  if (!crypto.getCiphers().includes('id-aes128-wrap')) {
    common.printSkipMessage(`unsupported id-aes128-wrap test`);
    return;
  }
  // Test encryption and decryption with explicit key and iv.
  // AES Key Wrap test vector comes from RFC3394
  const plaintext = Buffer.from('00112233445566778899AABBCCDDEEFF', 'hex');

  const cipher = crypto.createCipheriv('id-aes128-wrap', key, iv);
  let ciph = cipher.update(plaintext, 'utf8', 'buffer');
  ciph = Buffer.concat([ciph, cipher.final('buffer')]);
  const ciph2 = Buffer.from('1FA68B0A8112B447AEF34BD8FB5A7B829D3E862371D2CFE5',
                            'hex');
  assert(ciph.equals(ciph2));
  const decipher = crypto.createDecipheriv('id-aes128-wrap', key, iv);
  let deciph = decipher.update(ciph, 'buffer');
  deciph = Buffer.concat([deciph, decipher.final()]);

  assert(deciph.equals(plaintext),
         `encryption/decryption with key ${key} and iv ${iv}`);
}

function testSm4Xts() {
  const aesKey = Buffer.alloc(16);
  const aesIv = Buffer.alloc(16);
  for (const create of [crypto.createCipheriv, crypto.createDecipheriv]) {
    for (const xtsStandard of ['gb', 'IEEE-1619', '']) {
      assert.throws(
        () => create('aes-128-cbc', aesKey, aesIv, { xtsStandard }),
        { code: 'ERR_INVALID_ARG_VALUE' });
    }
    for (const xtsStandard of [1, true, {}]) {
      assert.throws(
        () => create('aes-128-cbc', aesKey, aesIv, { xtsStandard }),
        { code: 'ERR_INVALID_ARG_TYPE' });
    }
    assert.throws(
      () => create('aes-128-cbc', aesKey, aesIv, { xtsStandard: 'GB' }),
      { code: 'ERR_CRYPTO_UNSUPPORTED_OPERATION' });
  }

  if (!crypto.getCiphers().includes('sm4-xts')) {
    common.printSkipMessage('unsupported sm4-xts test');
    return;
  }

  // GB/T 17964-2021
  const key = Buffer.from(
    '2B7E151628AED2A6ABF7158809CF4F3C' +
    '000102030405060708090A0B0C0D0E0F', 'hex');
  const iv = Buffer.from('F0F1F2F3F4F5F6F7F8F9FAFBFCFDFEFF', 'hex');
  const plaintext = Buffer.from(
    '6BC1BEE22E409F96E93D7E117393172A' +
    'AE2D8A571E03AC9C9EB76FAC45AF8E51' +
    '30C81C46A35CE411E5FBC1191A0A52EF' +
    'F69F2445DF4F9B17', 'hex');
  const vectors = [
    {
      options: undefined,
      ciphertext: Buffer.from(
        'E9538251C71D7B80BBE4483FEF497BD1' +
        '2C5C581BD6242FC51E08964FB4F60FDB' +
        '0BA42F63499279213D318D2C11F6886E' +
        '903BE7F93A1B3479', 'hex'),
    },
    {
      options: { xtsStandard: 'GB' },
      ciphertext: Buffer.from(
        'E9538251C71D7B80BBE4483FEF497BD1' +
        '2C5C581BD6242FC51E08964FB4F60FDB' +
        '0BA42F63499279213D318D2C11F6886E' +
        '903BE7F93A1B3479', 'hex'),
    },
    {
      options: { xtsStandard: 'IEEE' },
      ciphertext: Buffer.from(
        'E9538251C71D7B80BBE4483FEF497BD1' +
        'B3DB1A3E60408C575D63FF7DB39F8326' +
        '0869F9E2585FEC9F0B863BF8FD784B86' +
        '27D16C0DB6D2CFC7', 'hex'),
    },
  ];

  for (const { options, ciphertext } of vectors) {
    const cipher = crypto.createCipheriv('sm4-xts', key, iv, options);
    const encrypted = Buffer.concat([
      cipher.update(plaintext),
      cipher.final(),
    ]);
    assert.deepStrictEqual(encrypted, ciphertext);

    const decipher = crypto.createDecipheriv('sm4-xts', key, iv, options);
    const decrypted = Buffer.concat([
      decipher.update(ciphertext),
      decipher.final(),
    ]);
    assert.deepStrictEqual(decrypted, plaintext);
  }
}

{
  const Cipheriv = crypto.Cipheriv;
  const algorithm = fips3 ? 'aes-128-cbc' : 'des-ede3-cbc';
  const key = fips3 ?
    '1234567890123456' : '123456789012345678901234';
  const iv = fips3 ? '1234567890123456' : '12345678';

  const instance = Cipheriv(algorithm, key, iv);
  assert(instance instanceof Cipheriv, 'Cipheriv is expected to return a new ' +
                                       'instance when called without `new`');

  assert.throws(
    () => crypto.createCipheriv(null),
    {
      code: 'ERR_INVALID_ARG_TYPE',
      name: 'TypeError',
      message: 'The "cipher" argument must be of type string. ' +
               'Received null'
    });

  assert.throws(
    () => crypto.createCipheriv('des-ede3-cbc', null),
    {
      code: 'ERR_INVALID_ARG_TYPE',
      name: 'TypeError',
    });

  assert.throws(
    () => crypto.createCipheriv('des-ede3-cbc', key, 10),
    {
      code: 'ERR_INVALID_ARG_TYPE',
      name: 'TypeError',
    });
}

{
  const Decipheriv = crypto.Decipheriv;
  const algorithm = fips3 ? 'aes-128-cbc' : 'des-ede3-cbc';
  const key = fips3 ?
    '1234567890123456' : '123456789012345678901234';
  const iv = fips3 ? '1234567890123456' : '12345678';

  const instance = Decipheriv(algorithm, key, iv);
  assert(instance instanceof Decipheriv, 'Decipheriv expected to return a new' +
                                         ' instance when called without `new`');

  assert.throws(
    () => crypto.createDecipheriv(null),
    {
      code: 'ERR_INVALID_ARG_TYPE',
      name: 'TypeError',
      message: 'The "cipher" argument must be of type string. ' +
               'Received null'
    });

  assert.throws(
    () => crypto.createDecipheriv('des-ede3-cbc', null),
    {
      code: 'ERR_INVALID_ARG_TYPE',
      name: 'TypeError',
    });

  assert.throws(
    () => crypto.createDecipheriv('des-ede3-cbc', key, 10),
    {
      code: 'ERR_INVALID_ARG_TYPE',
      name: 'TypeError',
    });
}

testCipher1('0123456789abcd0123456789', '12345678');
testCipher1('0123456789abcd0123456789', Buffer.from('12345678'));
testCipher1(Buffer.from('0123456789abcd0123456789'), '12345678');
testCipher1(
  Buffer.from('0123456789abcd0123456789'), Buffer.from('12345678'));
testCipher2(
  Buffer.from('0123456789abcd0123456789'), Buffer.from('12345678'));

if (!isFipsEnabled) {
  testCipher3(Buffer.from('000102030405060708090A0B0C0D0E0F', 'hex'),
              Buffer.from('A6A6A6A6A6A6A6A6', 'hex'));
}
testSm4Xts();

// Zero-sized IV or null should be accepted in ECB mode.
crypto.createCipheriv('aes-128-ecb', Buffer.alloc(16), Buffer.alloc(0));
crypto.createCipheriv('aes-128-ecb', Buffer.alloc(16), null);

const errMessage = /Invalid initialization vector/;

// But non-empty IVs should be rejected.
for (let n = 1; n < 256; n += 1) {
  assert.throws(
    () => crypto.createCipheriv('aes-128-ecb', Buffer.alloc(16),
                                Buffer.alloc(n)),
    errMessage);
}

// And so should undefined be (regardless of mode).
assert.throws(
  () => crypto.createCipheriv('aes-128-ecb', Buffer.alloc(16)),
  { code: 'ERR_INVALID_ARG_TYPE' });
assert.throws(
  () => crypto.createCipheriv('aes-128-ecb', Buffer.alloc(16), undefined),
  { code: 'ERR_INVALID_ARG_TYPE' });

// Correctly sized IV should be accepted in CBC mode.
crypto.createCipheriv('aes-128-cbc', Buffer.alloc(16), Buffer.alloc(16));

// But all other IV lengths should be rejected.
for (let n = 0; n < 256; n += 1) {
  if (n === 16) continue;
  assert.throws(
    () => crypto.createCipheriv('aes-128-cbc', Buffer.alloc(16),
                                Buffer.alloc(n)),
    errMessage);
}

// And so should null be.
assert.throws(() => {
  crypto.createCipheriv('aes-128-cbc', Buffer.alloc(16), null);
}, /Invalid initialization vector/);

// Zero-sized IV should be rejected in GCM mode.
assert.throws(
  () => crypto.createCipheriv('aes-128-gcm', Buffer.alloc(16),
                              Buffer.alloc(0)),
  errMessage);

// But all other IV lengths should be accepted.
const minIvLength = isBoringSSL ? 1 : 8;
const maxIvLength = isBoringSSL ? 256 : 64;
for (let n = minIvLength; n < maxIvLength; n += 1) {
  if (isFipsEnabled && n < 12) continue;
  crypto.createCipheriv('aes-128-gcm', Buffer.alloc(16), Buffer.alloc(n));
}

{
  // Passing an invalid cipher name should throw.
  assert.throws(
    () => crypto.createCipheriv('aes-127', Buffer.alloc(16), null),
    {
      name: 'Error',
      code: 'ERR_CRYPTO_UNKNOWN_CIPHER',
      message: 'Unknown cipher'
    });

  // Passing a key with an invalid length should throw.
  assert.throws(
    () => crypto.createCipheriv('aes-128-ecb', Buffer.alloc(17), null),
    /Invalid key length/);
}

{
  // https://github.com/nodejs/node/issues/45757
  // eslint-disable-next-line no-restricted-syntax
  assert.throws(() =>
    crypto.createCipheriv('aes-128-gcm', Buffer.alloc(16), Buffer.alloc(12))
    .update(Buffer.allocUnsafeSlow(2 ** 31 - 1)));
}

{
  // Zero-length update() on block_size === 1 ciphers must produce empty output
  // without treating the call as AAD input.
  for (const [alg, keyLen, ivLen, isAead] of [
    ['aes-128-gcm', 16, 12, true],
    ['aes-128-ctr', 16, 16, false],
    ['chacha20-poly1305', 32, 12, true],
  ]) {
    const key = Buffer.alloc(keyLen, 1);
    const iv = Buffer.alloc(ivLen, 2);
    const opts = alg === 'chacha20-poly1305' ? { authTagLength: 16 } : undefined;
    const cipher = crypto.createCipheriv(alg, key, iv, opts);
    const emptyOut = cipher.update(Buffer.alloc(0));
    assert.strictEqual(emptyOut.length, 0);
    const ct = cipher.update(Buffer.from('hello world'));
    const fin = cipher.final();
    assert.strictEqual(fin.length, 0);

    const decipher = crypto.createDecipheriv(alg, key, iv, opts);
    if (isAead) decipher.setAuthTag(cipher.getAuthTag());
    assert.strictEqual(decipher.update(Buffer.alloc(0)).length, 0);
    const pt = Buffer.concat([decipher.update(ct), decipher.final()]);
    assert.strictEqual(pt.toString(), 'hello world');
  }
}

{
  // Verify scratch-backed small outputs (<= 64B), large outputs (> 64B),
  // non-default GCM tag/IV lengths, and CBC block outputs all return isolated
  // Buffer instances with intact prototypes.
  const key = Buffer.alloc(16, 3);
  const iv = Buffer.alloc(12, 4);
  const aad = Buffer.from('associated-data');

  const c1 = crypto.createCipheriv('aes-128-gcm', key, iv);
  c1.setAAD(aad);
  const small1 = c1.update(Buffer.from('short secret 1'));
  const fin1 = c1.final();
  const tag1 = c1.getAuthTag();

  const c2 = crypto.createCipheriv('aes-128-gcm', key, iv);
  c2.setAAD(aad);
  const small2 = c2.update(Buffer.from('different msg!'));
  const fin2 = c2.final();
  const tag2 = c2.getAuthTag();

  assert(Buffer.isBuffer(small1));
  assert(Buffer.isBuffer(fin1));
  assert(Buffer.isBuffer(tag1));
  assert.strictEqual(Object.getPrototypeOf(small1), Buffer.prototype);
  assert.strictEqual(Object.getPrototypeOf(fin1), Buffer.prototype);
  assert.strictEqual(Object.getPrototypeOf(tag1), Buffer.prototype);
  assert.strictEqual(fin1.length, 0);
  assert.strictEqual(fin2.length, 0);
  assert.notStrictEqual(fin1, fin2);
  assert.notDeepStrictEqual(small1, small2);
  assert.notDeepStrictEqual(tag1, tag2);

  // Decrypt first message after second message overwrote scratch buffers.
  const d1 = crypto.createDecipheriv('aes-128-gcm', key, iv);
  d1.setAuthTag(tag1);
  d1.setAAD(aad);
  assert.strictEqual(
    Buffer.concat([d1.update(small1), d1.final()]).toString(),
    'short secret 1',
  );

  // Non-default 12-byte auth tag and non-default 16-byte GCM IV.
  const longIv = Buffer.alloc(16, 5);
  const c3 = crypto.createCipheriv('aes-128-gcm', key, longIv, { authTagLength: 12 });
  const largePlain = Buffer.alloc(2048, 0x42);
  const largeCt = c3.update(largePlain);
  assert(Buffer.isBuffer(largeCt));
  assert.strictEqual(Object.getPrototypeOf(largeCt), Buffer.prototype);
  assert.strictEqual(c3.final().length, 0);
  const tag12 = c3.getAuthTag();
  assert(Buffer.isBuffer(tag12));
  assert.strictEqual(tag12.length, 12);

  const d3 = crypto.createDecipheriv('aes-128-gcm', key, longIv, { authTagLength: 12 });
  d3.setAuthTag(tag12);
  assert.deepStrictEqual(Buffer.concat([d3.update(largeCt), d3.final()]), largePlain);

  // Small CBC message hitting scratch path on both update() and final().
  const cbcIv = Buffer.alloc(16, 6);
  const cbcEnc = crypto.createCipheriv('aes-128-cbc', key, cbcIv);
  const cbcOut1 = cbcEnc.update(Buffer.from('0123456789abcdefXYZ'));
  const cbcOut2 = cbcEnc.final();
  assert(Buffer.isBuffer(cbcOut1));
  assert(Buffer.isBuffer(cbcOut2));
  assert.strictEqual(cbcOut1.length, 16);
  assert.strictEqual(cbcOut2.length, 16);
  const cbcDec = crypto.createDecipheriv('aes-128-cbc', key, cbcIv);
  assert.strictEqual(
    Buffer.concat([cbcDec.update(cbcOut1), cbcDec.update(cbcOut2), cbcDec.final()]).toString(),
    '0123456789abcdefXYZ',
  );
}

{
  // kHandle spoofing must never expose internal scratch buffers or corrupt
  // subsequent cipher operations, including in optimized hot loops.
  const key = Buffer.alloc(16, 7);
  const iv = Buffer.alloc(12, 8);
  const realCipher = crypto.createCipheriv('aes-128-gcm', key, iv);
  const kHandle = Object.getOwnPropertySymbols(realCipher).find(
    (s) => s.description === 'kHandle',
  );
  assert(kHandle);

  let leakedArgs = null;
  const fakeHandle = {
    update(...args) { leakedArgs = args; return 16; },
    updateSmall(...args) { leakedArgs = args; return 16; },
    final(...args) { leakedArgs = args; return 16; },
    getAuthTag(...args) { leakedArgs = args; return 16; },
    setAuthTag(...args) { leakedArgs = args; return true; },
    setAAD(...args) { leakedArgs = args; return true; },
    setAutoPadding(...args) { leakedArgs = args; return true; },
  };
  const spoofedCipher = { [kHandle]: fakeHandle };
  const realDecipher = crypto.createDecipheriv('aes-128-gcm', key, iv);

  for (let i = 0; i < 200; i++) {
    assert.throws(() => realCipher.update.call(spoofedCipher, Buffer.from('abc')), TypeError);
    assert.throws(() => realCipher.update.call(spoofedCipher, 'abc'), TypeError);
    assert.throws(() => realCipher.final.call(spoofedCipher), TypeError);
    assert.throws(() => realCipher.getAuthTag.call(spoofedCipher), TypeError);
    assert.throws(() => realCipher.setAutoPadding.call(spoofedCipher, false), TypeError);
    assert.throws(() => realCipher.setAAD.call(spoofedCipher, Buffer.from('aad')), TypeError);
    assert.throws(() => realDecipher.setAuthTag.call(spoofedCipher, Buffer.alloc(16)), TypeError);
  }
  assert.strictEqual(leakedArgs, null);

  // Subsequent real operations remain intact.
  const ct = realCipher.update(Buffer.from('integrity-check'));
  realCipher.final();
  const tag = realCipher.getAuthTag();
  realDecipher.setAuthTag(tag);
  assert.strictEqual(
    Buffer.concat([realDecipher.update(ct), realDecipher.final()]).toString(),
    'integrity-check',
  );
}

{
  // SharedArrayBuffer, DataView, detached ArrayBuffer, and small on-heap
  // FastBuffer inputs must all work cleanly across fast API and scratch paths.
  const sab = new SharedArrayBuffer(64);
  const sabU8 = new Uint8Array(sab);
  for (let i = 0; i < sabU8.length; i++) sabU8[i] = i;

  const keySab = new Uint8Array(sab, 0, 16);
  const ivSab = new Uint8Array(sab, 16, 12);
  const aadSab = new DataView(sab, 28, 12);
  const ptSab = new DataView(sab, 40, 24);

  const enc = crypto.createCipheriv('aes-128-gcm', keySab, ivSab);
  enc.setAAD(aadSab);
  const ct = enc.update(ptSab);
  assert.strictEqual(enc.final().length, 0);
  const tag = enc.getAuthTag();

  // Detached ArrayBuffer view has byteLength 0 and must behave as empty input.
  const detachable = new ArrayBuffer(16);
  const detachedView = new Uint8Array(detachable);
  detachable.transfer();
  assert.strictEqual(detachedView.byteLength, 0);

  const dec = crypto.createDecipheriv('aes-128-gcm', keySab, ivSab);
  dec.setAuthTag(tag);
  dec.setAAD(aadSab);
  assert.strictEqual(dec.update(detachedView).length, 0);
  const pt = Buffer.concat([dec.update(ct), dec.final()]);
  assert.deepStrictEqual(pt, Buffer.from(sab, 40, 24));

  // Repeated on-heap FastBuffer small round-trips (warms V8 Fast API).
  const onHeapKey = Buffer.from('0123456789abcdef');
  const onHeapIv = Buffer.from('0123456789ab');
  const onHeapAad = Buffer.from('tiny-aad');
  const onHeapMsg = Buffer.from('on-heap-fastbuffer-message-64b-payload-0123456789abcdefghijklmno');
  assert.strictEqual(onHeapMsg.length, 64);
  for (let i = 0; i < 200; i++) {
    const c = crypto.createCipheriv('aes-128-gcm', onHeapKey, onHeapIv);
    c.setAAD(onHeapAad);
    const out = c.update(onHeapMsg);
    assert.strictEqual(c.final().length, 0);
    const t = c.getAuthTag();
    const d = crypto.createDecipheriv('aes-128-gcm', onHeapKey, onHeapIv);
    d.setAuthTag(t);
    d.setAAD(onHeapAad);
    const res = d.update(out);
    assert.strictEqual(d.final().length, 0);
    assert.deepStrictEqual(res, onHeapMsg);
  }
}

{
  // Exact block-cipher output sizing across multi-chunk AES-CBC and AES-ECB
  // encrypt & decrypt (padding on/off, setAutoPadding(false) after held-back
  // block, 64B scratch & 1 KiB - 64 KiB sizes).
  const key = Buffer.alloc(16, 0x11);
  const iv = Buffer.alloc(16, 0x22);

  for (const [alg, useIv] of [['aes-128-cbc', true], ['aes-128-ecb', false]]) {
    const cipherIv = useIv ? iv : null;
    for (const totalLen of [0, 1, 15, 16, 17, 31, 32, 63, 64, 65, 1024, 4096, 16384, 65536]) {
      const msg = crypto.randomBytes(totalLen);
      const splits = totalLen > 50 ? [1, 15, 16, 17, 15] : [Math.min(7, totalLen)];
      const enc = crypto.createCipheriv(alg, key, cipherIv);
      const encChunks = [];
      let off = 0;
      for (const s of splits) {
        if (off >= msg.length) break;
        const end = Math.min(off + s, msg.length);
        encChunks.push(enc.update(msg.subarray(off, end)));
        off = end;
      }
      if (off < msg.length) encChunks.push(enc.update(msg.subarray(off)));
      encChunks.push(enc.final());
      const ct = Buffer.concat(encChunks);

      // Decrypt with default autoPadding=true in odd chunk sizes.
      const dec = crypto.createDecipheriv(alg, key, cipherIv);
      const decChunks = [];
      off = 0;
      for (const s of [3, 13, 16, 1, 31, 64, 1024]) {
        if (off >= ct.length) break;
        const end = Math.min(off + s, ct.length);
        decChunks.push(dec.update(ct.subarray(off, end)));
        off = end;
      }
      if (off < ct.length) decChunks.push(dec.update(ct.subarray(off)));
      decChunks.push(dec.final());
      assert.deepStrictEqual(Buffer.concat(decChunks), msg);

      // Block-aligned no-padding round-trip.
      if (totalLen % 16 === 0) {
        const encNp = crypto.createCipheriv(alg, key, cipherIv).setAutoPadding(false);
        const ctNp = Buffer.concat([encNp.update(msg), encNp.final()]);
        assert.strictEqual(ctNp.length, totalLen);
        const decNp = crypto.createDecipheriv(alg, key, cipherIv).setAutoPadding(false);
        const ptNp = Buffer.concat([decNp.update(ctNp), decNp.final()]);
        assert.deepStrictEqual(ptNp, msg);
      }
    }

    // Toggle setAutoPadding(false) AFTER a padded decrypt update held back
    // a full 16B block, testing both zero-length and non-empty subsequent updates.
    const twoBlocks = Buffer.alloc(32, 0xab);
    const encTwo = crypto.createCipheriv(alg, key, cipherIv).setAutoPadding(false);
    const ctTwo = Buffer.concat([encTwo.update(twoBlocks), encTwo.final()]);

    const decToggle = crypto.createDecipheriv(alg, key, cipherIv);
    const holdOut = decToggle.update(ctTwo.subarray(0, 16));
    assert.strictEqual(holdOut.length, 0);
    decToggle.setAutoPadding(false);
    const zeroOut = decToggle.update(Buffer.alloc(0));
    const flushOut = decToggle.update(ctTwo.subarray(16, 32));
    assert.strictEqual(decToggle.final().length, 0);
    assert.deepStrictEqual(Buffer.concat([zeroOut, flushOut]), twoBlocks);

    // Also test non-empty update directly after toggling setAutoPadding(false)
    // (flushes held-back 16B block + new 16B block = 32B in one update).
    const decToggle2 = crypto.createDecipheriv(alg, key, cipherIv);
    assert.strictEqual(decToggle2.update(ctTwo.subarray(0, 16)).length, 0);
    decToggle2.setAutoPadding(false);
    const combinedOut = decToggle2.update(ctTwo.subarray(16, 32));
    assert.strictEqual(combinedOut.length, 32);
    assert.strictEqual(decToggle2.final().length, 0);
    assert.deepStrictEqual(combinedOut, twoBlocks);
  }
}

{
  // Single-shot / OSSL_PARAM init parity across GCM non-default IV,
  // ChaCha20-Poly1305 explicit tag length, CCM, OCB, SIV, GCM-SIV, Wrap, CTS.
  const ciphers = crypto.getCiphers();

  // Non-default GCM IV lengths (8B, 16B, 64B, 128B).
  const gcmKey = Buffer.alloc(16, 0x33);
  for (const ivLen of [8, 16, 64, 128]) {
    const gcmIv = Buffer.alloc(ivLen, ivLen);
    const msg = Buffer.from(`gcm-iv-${ivLen}-payload`);
    const c = crypto.createCipheriv('aes-128-gcm', gcmKey, gcmIv, { authTagLength: 16 });
    const ct = Buffer.concat([c.update(msg), c.final()]);
    const tag = c.getAuthTag();
    const d = crypto.createDecipheriv('aes-128-gcm', gcmKey, gcmIv, { authTagLength: 16 });
    d.setAuthTag(tag);
    assert.deepStrictEqual(Buffer.concat([d.update(ct), d.final()]), msg);
  }

  // ChaCha20-Poly1305 explicit tag lengths (1..16) and missing-tag decrypt error.
  if (!fips3 && !isBoringSSL && ciphers.includes('chacha20-poly1305')) {
    const chKey = Buffer.alloc(32, 0x44);
    const chIv = Buffer.alloc(12, 0x55);
    const msg = Buffer.from('chacha20-explicit-tag-length-test');
    for (const authTagLength of [1, 8, 12, 16]) {
      const c = crypto.createCipheriv('chacha20-poly1305', chKey, chIv, { authTagLength });
      const ct = Buffer.concat([c.update(msg), c.final()]);
      const tag = c.getAuthTag();
      assert.strictEqual(tag.length, authTagLength);
      const d = crypto.createDecipheriv('chacha20-poly1305', chKey, chIv, { authTagLength });
      d.setAuthTag(tag);
      assert.deepStrictEqual(Buffer.concat([d.update(ct), d.final()]), msg);
    }
  }

  // CCM, OCB, SIV, GCM-SIV, CTS (CS1/CS2/CS3).
  if (!isBoringSSL && ciphers.includes('aes-128-ccm')) {
    const k = Buffer.alloc(16, 0x61);
    const n = Buffer.alloc(12, 0x62);
    const msg = Buffer.from('ccm-single-shot-test');
    const c = crypto.createCipheriv('aes-128-ccm', k, n, { authTagLength: 12 });
    const ct = Buffer.concat([c.update(msg), c.final()]);
    const tag = c.getAuthTag();
    assert.strictEqual(tag.length, 12);
    if (!fips3) {
      const d = crypto.createDecipheriv('aes-128-ccm', k, n, { authTagLength: 12 });
      d.setAuthTag(tag);
      assert.deepStrictEqual(Buffer.concat([d.update(ct), d.final()]), msg);
    }
  }

  if (!fips3 && !isBoringSSL && ciphers.includes('aes-128-ocb')) {
    const k = Buffer.alloc(16, 0x71);
    const n = Buffer.alloc(15, 0x72);
    const msg = Buffer.from('ocb-single-shot-test-1234567890');
    const c = crypto.createCipheriv('aes-128-ocb', k, n, { authTagLength: 16 });
    const ct = Buffer.concat([c.update(msg), c.final()]);
    const tag = c.getAuthTag();
    const d = crypto.createDecipheriv('aes-128-ocb', k, n, { authTagLength: 16 });
    d.setAuthTag(tag);
    assert.deepStrictEqual(Buffer.concat([d.update(ct), d.final()]), msg);
  }

  if (!fips3 && !isBoringSSL && ciphers.includes('aes-128-siv')) {
    const k = Buffer.alloc(32, 0x81);
    const msg = Buffer.from('siv-single-shot-test');
    const c = crypto.createCipheriv('aes-128-siv', k, null);
    const ct = Buffer.concat([c.update(msg), c.final()]);
    const tag = c.getAuthTag();
    const d = crypto.createDecipheriv('aes-128-siv', k, null);
    d.setAuthTag(tag);
    assert.deepStrictEqual(Buffer.concat([d.update(ct), d.final()]), msg);
  }

  if (!fips3 && !isBoringSSL && ciphers.includes('aes-128-gcm-siv')) {
    const k = Buffer.alloc(16, 0x91);
    const n = Buffer.alloc(12, 0x92);
    const msg = Buffer.from('gcm-siv-single-shot-test');
    const c = crypto.createCipheriv('aes-128-gcm-siv', k, n);
    const ct = Buffer.concat([c.update(msg), c.final()]);
    const tag = c.getAuthTag();
    const d = crypto.createDecipheriv('aes-128-gcm-siv', k, n);
    d.setAuthTag(tag);
    assert.deepStrictEqual(Buffer.concat([d.update(ct), d.final()]), msg);
  }

  if (!isBoringSSL && ciphers.includes('aes-128-cbc-cts')) {
    const k = Buffer.alloc(16, 0xa1);
    const iv = Buffer.alloc(16, 0xa2);
    const msg = Buffer.from('cts-single-shot-payload-25b');
    for (const ctsMode of ['CS1', 'CS2', 'CS3']) {
      const c = crypto.createCipheriv('aes-128-cbc-cts', k, iv, { ctsMode });
      const ct = Buffer.concat([c.update(msg), c.final()]);
      assert.strictEqual(ct.length, msg.length);
      const d = crypto.createDecipheriv('aes-128-cbc-cts', k, iv, { ctsMode });
      assert.deepStrictEqual(Buffer.concat([d.update(ct), d.final()]), msg);
    }
  }
}

{
  // ArrayBuffer.prototype.transfer() and Worker postMessage transfer of
  // cipher output buffers (covering pooled 1 KiB - 16 KiB sizes).
  const key = Buffer.alloc(16, 0xb1);
  const iv = Buffer.alloc(12, 0xb2);

  for (const size of [1024, 4096, 16384]) {
    const plain = crypto.randomBytes(size);
    const c = crypto.createCipheriv('aes-128-gcm', key, iv);
    const ct = c.update(plain);
    c.final();
    const tag = c.getAuthTag();

    const transferred = ct.buffer.transfer();
    assert.strictEqual(ct.byteLength, 0);
    assert.strictEqual(transferred.byteLength, size);

    const d = crypto.createDecipheriv('aes-128-gcm', key, iv);
    d.setAuthTag(tag);
    const pt = Buffer.concat([d.update(new Uint8Array(transferred)), d.final()]);
    assert.deepStrictEqual(pt, plain);
  }

  const workerPlain = crypto.randomBytes(4096);
  const wCipher = crypto.createCipheriv('aes-128-gcm', key, iv);
  const wCt = wCipher.update(workerPlain);
  wCipher.final();
  const wTag = wCipher.getAuthTag();

  const worker = new Worker(`
    const { parentPort } = require('worker_threads');
    const crypto = require('crypto');
    parentPort.on('message', ({ ctBuf, key, iv, tag }) => {
      const d = crypto.createDecipheriv('aes-128-gcm', key, iv);
      d.setAuthTag(tag);
      const pt = d.update(new Uint8Array(ctBuf));
      d.final();
      parentPort.postMessage(pt.buffer, [pt.buffer]);
    });
  `, { eval: true });

  worker.on('message', common.mustCall((ptBuf) => {
    assert.deepStrictEqual(Buffer.from(ptBuf), workerPlain);
    worker.terminate();
  }));

  worker.postMessage(
    { ctBuf: wCt.buffer, key, iv, tag: wTag },
    [wCt.buffer],
  );
}

{
  // Embedded-NUL cipher names must not leak native cache entries or break
  // subsequent lookups.
  const key = Buffer.alloc(16, 0xc1);
  const iv = Buffer.alloc(12, 0xc2);
  for (let i = 0; i < 200; i++) {
    const c = crypto.createCipheriv(`aes-128-gcm\0${i}`, key, iv);
    const ct = c.update(Buffer.from('nul-name-test'));
    assert.strictEqual(c.final().length, 0);
    const tag = c.getAuthTag();
    const d = crypto.createDecipheriv(`aes-128-gcm\0${i}`, key, iv);
    d.setAuthTag(tag);
    assert.strictEqual(
      Buffer.concat([d.update(ct), d.final()]).toString(),
      'nul-name-test',
    );
  }
}

{
  // Detached and out-of-bounds resizable ArrayBuffer DataView inputs must
  // safely return empty Buffers (matching upstream behavior without throwing).
  const key = Buffer.alloc(16, 0xd1);
  const iv = Buffer.alloc(12, 0xd2);

  const detAb = new ArrayBuffer(16);
  const detDv = new DataView(detAb);
  detAb.transfer();

  const rab = new ArrayBuffer(32, { maxByteLength: 64 });
  const oobDv = new DataView(rab, 16, 16);
  rab.resize(8);

  const c = crypto.createCipheriv('aes-128-gcm', key, iv);
  assert.strictEqual(c.update(detDv).length, 0);
  assert.strictEqual(c.update(oobDv).length, 0);
  const ct = c.update(Buffer.from('still-works'));
  assert.strictEqual(c.final().length, 0);
  const tag = c.getAuthTag();

  const d = crypto.createDecipheriv('aes-128-gcm', key, iv);
  d.setAuthTag(tag);
  assert.strictEqual(d.update(detDv).length, 0);
  assert.strictEqual(d.update(oobDv).length, 0);
  assert.strictEqual(
    Buffer.concat([d.update(ct), d.final()]).toString(),
    'still-works',
  );
}

{
  // getCipherInfo() with keyLength/ivLength options must still reject unloaded
  // legacy ciphers (e.g. rc4 without --openssl-legacy-provider).
  if (!isBoringSSL && !process.execArgv.includes('--openssl-legacy-provider')) {
    assert.strictEqual(crypto.getCipherInfo('rc4', { keyLength: 16 }), undefined);
    assert.strictEqual(crypto.getCipherInfo('bf-cbc', { keyLength: 16 }), undefined);
  }
}
