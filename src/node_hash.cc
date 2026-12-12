#include "node_hash.h"
#include "util.h"
#include "uv.h"

namespace node {

const SipHashKey& GetPerProcessHashKey() {
  // Created on first use in each process. This is a C++ static, not V8
  // heap state, so it is never captured in a startup snapshot. It must
  // stay that way: a key baked into a snapshot would be shared by every
  // process started from the binary and readable from the file.
  static const SipHashKey key = [] {
    SipHashKey k;
    CHECK_EQ(uv_random(nullptr, nullptr, &k, sizeof(k), 0, nullptr), 0);
    return k;
  }();
  return key;
}

}  // namespace node
