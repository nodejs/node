#ifndef SRC_CRYPTO_CRYPTO_TLS_NEGOTIATION_H_
#define SRC_CRYPTO_CRYPTO_TLS_NEGOTIATION_H_

#if defined(NODE_WANT_INTERNALS) && NODE_WANT_INTERNALS

#include "ncrypto.h"

namespace node::crypto {

// Set the supported key exchange groups. "auto" keeps OpenSSL's default list.
bool SetGroups(const ncrypto::SSLCtxPointer& ctx, const char* groups);

}  // namespace node::crypto

#endif  // defined(NODE_WANT_INTERNALS) && NODE_WANT_INTERNALS
#endif  // SRC_CRYPTO_CRYPTO_TLS_NEGOTIATION_H_
