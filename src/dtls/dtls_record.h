#pragma once

#if defined(NODE_WANT_INTERNALS) && NODE_WANT_INTERNALS

#if HAVE_OPENSSL && HAVE_DTLS

#include <openssl/ssl.h>

#include <cstddef>
#include <cstdint>
#include <vector>

namespace node::dtls {

// Reads the DTLS 1.3 records a peer protects with one application traffic
// secret (RFC 9147 section 4), without OpenSSL's record layer: removes the
// record number protection, reconstructs the sequence number and opens the
// AEAD. A server session uses it to see what a datagram holds before OpenSSL
// does; see DTLSSession::DropPeerKeyUpdates().
class DTLSRecordReader final {
 public:
  DTLSRecordReader() = default;
  ~DTLSRecordReader() { Clear(); }
  DTLSRecordReader(const DTLSRecordReader&) = delete;
  DTLSRecordReader& operator=(const DTLSRecordReader&) = delete;

  // The peer's traffic secret for |epoch|, from the key log. Keys are
  // derived from it on first use, for the cipher suite then in use.
  void SetSecret(uint64_t epoch, const uint8_t* secret, size_t len);
  void Clear();

  bool has_secret() const { return secret_len_ > 0; }
  uint64_t epoch() const { return epoch_; }

  // Sets |*next| to read the epoch after this one: the secret the peer's
  // next KeyUpdate moves it to (RFC 8446 section 7.2), for |suite|.
  bool DeriveNext(const SSL_CIPHER* suite, DTLSRecordReader* next) const;

  // Opens one record with a unified header: |record| points at its first
  // byte, |header_len| bytes of header followed by the ciphertext. The
  // sequence number is reconstructed as the one nearest |expected_seq|.
  // On success, |*content_type| is the inner content type and |*plaintext|
  // the content without it or its padding.
  bool Open(const SSL_CIPHER* suite,
            const uint8_t* record,
            size_t header_len,
            size_t record_len,
            uint64_t expected_seq,
            int* content_type,
            std::vector<uint8_t>* plaintext);

 private:
  bool DeriveKeys(const SSL_CIPHER* suite);
  bool Decrypt(const uint8_t* aad,
               size_t aad_len,
               uint64_t seq,
               const uint8_t* ciphertext,
               size_t ciphertext_len,
               std::vector<uint8_t>* out);

  uint64_t epoch_ = 0;
  uint8_t secret_[EVP_MAX_MD_SIZE] = {};
  size_t secret_len_ = 0;

  // Derived from |secret_| for |suite_id_|.
  uint16_t suite_id_ = 0;
  const EVP_CIPHER* aead_ = nullptr;
  const EVP_CIPHER* sn_cipher_ = nullptr;
  bool ccm_ = false;
  uint8_t key_[32] = {};
  size_t key_len_ = 0;
  uint8_t iv_[12] = {};
  uint8_t sn_key_[32] = {};
};

// The records of a DTLS datagram, as [offset, offset + length) spans, with
// the header length of each that has a unified header (0 for any other).
// A record whose header cannot be read, and everything after it, is one
// span with header_len 0.
struct DTLSRecordSpan {
  size_t offset;
  size_t length;
  size_t header_len;
};
std::vector<DTLSRecordSpan> SplitDTLSRecords(const uint8_t* data, size_t len);

}  // namespace node::dtls

#endif  // HAVE_OPENSSL && HAVE_DTLS

#endif  // defined(NODE_WANT_INTERNALS) && NODE_WANT_INTERNALS
