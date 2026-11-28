#include "dtls_record.h"

#if HAVE_OPENSSL && HAVE_DTLS

#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/kdf.h>

#include <cstring>
#include <string_view>

namespace node::dtls {

namespace {

// The first byte of a unified header (RFC 9147 section 4): 001CSLEE.
constexpr uint8_t kUnifiedFixedMask = 0xe0;
constexpr uint8_t kUnifiedFixedBits = 0x20;
constexpr uint8_t kUnifiedCidBit = 0x10;
constexpr uint8_t kUnifiedSeqBit = 0x08;
constexpr uint8_t kUnifiedLenBit = 0x04;

// The record number mask is computed from the first 16 bytes of the
// ciphertext, so a shorter record cannot be read (RFC 9147 section 4.2.3).
constexpr size_t kMinCiphertext = 16;

// Every suite DTLSRecordReader reads has a 16-byte tag.
constexpr size_t kTagLen = 16;

// HKDF-Expand-Label (RFC 8446 section 7.1) with DTLS 1.3's "dtls13" prefix
// (RFC 9147 section 5.9) and an empty context.
bool ExpandLabel(const EVP_MD* md,
                 const uint8_t* secret,
                 size_t secret_len,
                 std::string_view label,
                 uint8_t* out,
                 size_t out_len) {
  constexpr std::string_view kPrefix = "dtls13";
  uint8_t info[2 + 1 + 255 + 1];
  size_t label_len = kPrefix.size() + label.size();
  if (label_len > 255) return false;
  size_t n = 0;
  info[n++] = static_cast<uint8_t>(out_len >> 8);
  info[n++] = static_cast<uint8_t>(out_len);
  info[n++] = static_cast<uint8_t>(label_len);
  memcpy(info + n, kPrefix.data(), kPrefix.size());
  n += kPrefix.size();
  memcpy(info + n, label.data(), label.size());
  n += label.size();
  info[n++] = 0;

  EVP_KDF* kdf = EVP_KDF_fetch(nullptr, OSSL_KDF_NAME_HKDF, nullptr);
  if (kdf == nullptr) return false;
  EVP_KDF_CTX* ctx = EVP_KDF_CTX_new(kdf);
  EVP_KDF_free(kdf);
  if (ctx == nullptr) return false;

  int mode = EVP_KDF_HKDF_MODE_EXPAND_ONLY;
  OSSL_PARAM params[] = {
      OSSL_PARAM_construct_int(OSSL_KDF_PARAM_MODE, &mode),
      OSSL_PARAM_construct_utf8_string(
          OSSL_KDF_PARAM_DIGEST, const_cast<char*>(EVP_MD_get0_name(md)), 0),
      OSSL_PARAM_construct_octet_string(
          OSSL_KDF_PARAM_KEY, const_cast<uint8_t*>(secret), secret_len),
      OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_INFO, info, n),
      OSSL_PARAM_construct_end(),
  };
  bool ok = EVP_KDF_derive(ctx, out, out_len, params) == 1;
  EVP_KDF_CTX_free(ctx);
  return ok;
}

// The hash of a DTLS 1.3 cipher suite, which its secrets are derived with.
const EVP_MD* SuiteDigest(uint16_t id) {
  switch (id) {
    case 0x1301:  // TLS_AES_128_GCM_SHA256
    case 0x1303:  // TLS_CHACHA20_POLY1305_SHA256
    case 0x1304:  // TLS_AES_128_CCM_SHA256
      return EVP_sha256();
    case 0x1302:  // TLS_AES_256_GCM_SHA384
      return EVP_sha384();
    default:
      return nullptr;
  }
}

}  // namespace

bool DTLSRecordReader::DeriveNext(const SSL_CIPHER* suite,
                                  DTLSRecordReader* next) const {
  if (suite == nullptr || secret_len_ == 0) return false;
  const EVP_MD* md = SuiteDigest(SSL_CIPHER_get_protocol_id(suite));
  if (md == nullptr) return false;
  uint8_t secret[EVP_MAX_MD_SIZE];
  if (!ExpandLabel(
          md, secret_, secret_len_, "traffic upd", secret, secret_len_)) {
    return false;
  }
  next->SetSecret(epoch_ + 1, secret, secret_len_);
  OPENSSL_cleanse(secret, sizeof(secret));
  return true;
}

void DTLSRecordReader::SetSecret(uint64_t epoch,
                                 const uint8_t* secret,
                                 size_t len) {
  Clear();
  if (len == 0 || len > sizeof(secret_)) return;
  memcpy(secret_, secret, len);
  secret_len_ = len;
  epoch_ = epoch;
}

void DTLSRecordReader::Clear() {
  OPENSSL_cleanse(secret_, sizeof(secret_));
  OPENSSL_cleanse(key_, sizeof(key_));
  OPENSSL_cleanse(iv_, sizeof(iv_));
  OPENSSL_cleanse(sn_key_, sizeof(sn_key_));
  secret_len_ = 0;
  suite_id_ = 0;
  aead_ = nullptr;
  sn_cipher_ = nullptr;
}

bool DTLSRecordReader::DeriveKeys(const SSL_CIPHER* suite) {
  if (suite == nullptr || secret_len_ == 0) return false;
  uint16_t id = SSL_CIPHER_get_protocol_id(suite);
  if (aead_ != nullptr && id == suite_id_) return true;

  // The DTLS 1.3 cipher suites (RFC 8446 appendix B.4) OpenSSL offers; it
  // does not offer TLS_AES_128_CCM_8_SHA256 for DTLS 1.3. Record numbers are
  // protected with AES-ECB under the suite's AES key size, or with ChaCha20
  // for the ChaCha20-Poly1305 suite (RFC 9147 sections 4.2.3.1 and 4.2.3.2).
  const EVP_MD* md = SuiteDigest(id);
  ccm_ = false;
  switch (id) {
    case 0x1301:  // TLS_AES_128_GCM_SHA256
      aead_ = EVP_aes_128_gcm();
      sn_cipher_ = EVP_aes_128_ecb();
      key_len_ = 16;
      break;
    case 0x1302:  // TLS_AES_256_GCM_SHA384
      aead_ = EVP_aes_256_gcm();
      sn_cipher_ = EVP_aes_256_ecb();
      key_len_ = 32;
      break;
    case 0x1303:  // TLS_CHACHA20_POLY1305_SHA256
      aead_ = EVP_chacha20_poly1305();
      sn_cipher_ = EVP_chacha20();
      key_len_ = 32;
      break;
    case 0x1304:  // TLS_AES_128_CCM_SHA256
      aead_ = EVP_aes_128_ccm();
      sn_cipher_ = EVP_aes_128_ecb();
      key_len_ = 16;
      ccm_ = true;
      break;
    default:
      aead_ = nullptr;
      return false;
  }
  if (md == nullptr ||
      static_cast<size_t>(EVP_MD_get_size(md)) != secret_len_ ||
      !ExpandLabel(md, secret_, secret_len_, "key", key_, key_len_) ||
      !ExpandLabel(md, secret_, secret_len_, "iv", iv_, sizeof(iv_)) ||
      !ExpandLabel(md, secret_, secret_len_, "sn", sn_key_, key_len_)) {
    aead_ = nullptr;
    return false;
  }
  suite_id_ = id;
  return true;
}

bool DTLSRecordReader::Decrypt(const uint8_t* aad,
                               size_t aad_len,
                               uint64_t seq,
                               const uint8_t* ciphertext,
                               size_t ciphertext_len,
                               std::vector<uint8_t>* out) {
  if (ciphertext_len < kTagLen) return false;
  size_t len = ciphertext_len - kTagLen;
  const uint8_t* tag = ciphertext + len;

  // The per-record nonce: the IV with the 64-bit sequence number XORed into
  // its last eight bytes (RFC 8446 section 5.3). DTLS 1.3 leaves the epoch
  // out of it.
  uint8_t nonce[sizeof(iv_)];
  memcpy(nonce, iv_, sizeof(nonce));
  for (size_t i = 0; i < 8; i++) {
    nonce[sizeof(nonce) - 1 - i] ^= static_cast<uint8_t>(seq >> (8 * i));
  }

  EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
  if (ctx == nullptr) return false;
  out->resize(len);
  int outl = 0;
  bool ok = EVP_DecryptInit_ex(ctx, aead_, nullptr, nullptr, nullptr) == 1 &&
            EVP_CIPHER_CTX_ctrl(
                ctx, EVP_CTRL_AEAD_SET_IVLEN, sizeof(nonce), nullptr) == 1 &&
            // CCM takes the tag, and the length of the message, before the key.
            (!ccm_ || EVP_CIPHER_CTX_ctrl(ctx,
                                          EVP_CTRL_AEAD_SET_TAG,
                                          static_cast<int>(kTagLen),
                                          const_cast<uint8_t*>(tag)) == 1) &&
            EVP_DecryptInit_ex(ctx, nullptr, nullptr, key_, nonce) == 1 &&
            (!ccm_ ||
             EVP_DecryptUpdate(
                 ctx, nullptr, &outl, nullptr, static_cast<int>(len)) == 1) &&
            EVP_DecryptUpdate(
                ctx, nullptr, &outl, aad, static_cast<int>(aad_len)) == 1;
  if (ok && !ccm_) {
    ok = EVP_CIPHER_CTX_ctrl(ctx,
                             EVP_CTRL_AEAD_SET_TAG,
                             static_cast<int>(kTagLen),
                             const_cast<uint8_t*>(tag)) == 1;
  }
  // CCM authenticates in the update that decrypts; the others at the end.
  if (ok) {
    ok = EVP_DecryptUpdate(
             ctx, out->data(), &outl, ciphertext, static_cast<int>(len)) == 1;
  }
  if (ok && !ccm_) {
    int final_len = 0;
    ok = EVP_DecryptFinal_ex(ctx, out->data() + outl, &final_len) == 1;
  }
  EVP_CIPHER_CTX_free(ctx);
  if (!ok) OPENSSL_cleanse(out->data(), out->size());
  return ok;
}

bool DTLSRecordReader::Open(const SSL_CIPHER* suite,
                            const uint8_t* record,
                            size_t header_len,
                            size_t record_len,
                            uint64_t expected_seq,
                            int* content_type,
                            std::vector<uint8_t>* plaintext) {
  if (!DeriveKeys(suite)) return false;
  if (header_len < 2 || header_len > 5 ||
      record_len < header_len + kMinCiphertext) {
    return false;
  }
  const uint8_t* ciphertext = record + header_len;
  size_t ciphertext_len = record_len - header_len;
  const bool long_seq = (record[0] & kUnifiedSeqBit) != 0;
  const size_t seq_len = long_seq ? 2 : 1;

  // The record number mask (RFC 9147 section 4.2.3).
  uint8_t mask[16] = {};
  EVP_CIPHER_CTX* ctx = EVP_CIPHER_CTX_new();
  if (ctx == nullptr) return false;
  int outl = 0;
  bool ok;
  if (sn_cipher_ == EVP_chacha20()) {
    // The first 16 bytes of the ciphertext are the block counter and nonce,
    // and the mask is the keystream: an encrypted block of zeros.
    static const uint8_t zeros[16] = {};
    ok = EVP_EncryptInit_ex(ctx, sn_cipher_, nullptr, sn_key_, ciphertext) ==
             1 &&
         EVP_EncryptUpdate(ctx, mask, &outl, zeros, sizeof(zeros)) == 1;
  } else {
    ok = EVP_EncryptInit_ex(ctx, sn_cipher_, nullptr, sn_key_, nullptr) == 1 &&
         EVP_CIPHER_CTX_set_padding(ctx, 0) == 1 &&
         EVP_EncryptUpdate(ctx, mask, &outl, ciphertext, 16) == 1;
  }
  EVP_CIPHER_CTX_free(ctx);
  if (!ok) return false;

  // The header as it was before the record number was protected is the
  // additional data.
  uint8_t aad[5];
  memcpy(aad, record, header_len);
  uint64_t truncated = 0;
  for (size_t i = 0; i < seq_len; i++) {
    aad[1 + i] ^= mask[i];
    truncated = (truncated << 8) | aad[1 + i];
  }

  // The sequence number nearest the one expected with the low bits the
  // header carries (RFC 9147 section 4.2.2), then its neighbours either side
  // in case the expectation is off by more than half the range.
  const uint64_t range = uint64_t{1} << (8 * seq_len);
  uint64_t nearest = (expected_seq & ~(range - 1)) | truncated;
  if (nearest > expected_seq && nearest - expected_seq > range / 2 &&
      nearest >= range) {
    nearest -= range;
  } else if (nearest < expected_seq && expected_seq - nearest > range / 2) {
    nearest += range;
  }
  uint64_t candidates[] = {nearest, nearest + range, nearest - range};
  size_t count = nearest >= range ? 3 : 2;

  for (size_t i = 0; i < count; i++) {
    if (!Decrypt(aad,
                 header_len,
                 candidates[i],
                 ciphertext,
                 ciphertext_len,
                 plaintext)) {
      continue;
    }
    // DTLSInnerPlaintext: the content, its type, then zero padding.
    while (!plaintext->empty() && plaintext->back() == 0) {
      plaintext->pop_back();
    }
    if (plaintext->empty()) return false;
    *content_type = plaintext->back();
    plaintext->pop_back();
    return true;
  }
  return false;
}

std::vector<DTLSRecordSpan> SplitDTLSRecords(const uint8_t* data, size_t len) {
  std::vector<DTLSRecordSpan> spans;
  size_t off = 0;
  while (off < len) {
    const uint8_t first = data[off];
    size_t remaining = len - off;
    if ((first & kUnifiedFixedMask) == kUnifiedFixedBits &&
        (first & kUnifiedCidBit) == 0) {
      size_t header_len = 1 + ((first & kUnifiedSeqBit) ? 2 : 1) +
                          ((first & kUnifiedLenBit) ? 2 : 0);
      if (remaining < header_len) break;
      size_t record_len = remaining;
      if (first & kUnifiedLenBit) {
        size_t len_off = off + header_len - 2;
        size_t body = (data[len_off] << 8) | data[len_off + 1];
        if (body > remaining - header_len) break;
        record_len = header_len + body;
      }
      spans.push_back({off, record_len, header_len});
      off += record_len;
      continue;
    }
    // A DTLSPlaintext or DTLSCiphertext record with the full 13-byte header,
    // its length in the last two bytes.
    if (first >= SSL3_RT_CHANGE_CIPHER_SPEC && first <= SSL3_RT_ACK &&
        remaining >= DTLS1_RT_HEADER_LENGTH) {
      size_t body = (data[off + 11] << 8) | data[off + 12];
      if (body > remaining - DTLS1_RT_HEADER_LENGTH) break;
      spans.push_back({off, DTLS1_RT_HEADER_LENGTH + body, 0});
      off += DTLS1_RT_HEADER_LENGTH + body;
      continue;
    }
    break;
  }
  if (off < len) spans.push_back({off, len - off, 0});
  return spans;
}

}  // namespace node::dtls

#endif  // HAVE_OPENSSL && HAVE_DTLS
