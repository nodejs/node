#include "crypto/crypto_tls_negotiation.h"

#include <cstring>

namespace node::crypto {

bool SetGroups(const ncrypto::SSLCtxPointer& ctx, const char* groups) {
  if (strcmp(groups, "auto") == 0) return true;
  return SSL_CTX_set1_groups_list(ctx.get(), groups) == 1;
}

}  // namespace node::crypto
