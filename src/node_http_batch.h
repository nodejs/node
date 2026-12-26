#ifndef SRC_NODE_HTTP_BATCH_H_
#define SRC_NODE_HTTP_BATCH_H_

#if defined(NODE_WANT_INTERNALS) && NODE_WANT_INTERNALS

#include <cstdint>

namespace node {
namespace http_batch {

// The id that follows `last` among those that are free: not zero, which
// stands for no id, and not a key of `used`. Ids of requests and connections
// that are gone are given out again once the counter wraps around.
template <typename Map>
uint32_t NextFreeId(uint32_t last, const Map& used) {
  do {
    last++;
  } while (last == 0 || used.contains(last));
  return last;
}

}  // namespace http_batch
}  // namespace node

#endif  // defined(NODE_WANT_INTERNALS) && NODE_WANT_INTERNALS

#endif  // SRC_NODE_HTTP_BATCH_H_
