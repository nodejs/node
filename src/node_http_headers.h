#ifndef SRC_NODE_HTTP_HEADERS_H_
#define SRC_NODE_HTTP_HEADERS_H_

#if defined(NODE_WANT_INTERNALS) && NODE_WANT_INTERNALS

#include "util.h"

#include <cstdint>
#include <cstring>
#include <string_view>

namespace node {
namespace http {

// Names of common header fields, for code that treats them specially instead
// of handling every name the same way. This is a fixed set because names are
// attacker controlled.
inline constexpr std::string_view kCommonHeaders[] = {
    "Accept",
    "Accept-Charset",
    "Accept-Encoding",
    "Accept-Language",
    "Accept-Ranges",
    "Access-Control-Allow-Origin",
    "Access-Control-Request-Headers",
    "Access-Control-Request-Method",
    "Age",
    "Allow",
    "Alt-Svc",
    "Authorization",
    "Cache-Control",
    "Connection",
    "Content-Disposition",
    "Content-Encoding",
    "Content-Language",
    "Content-Length",
    "Content-Range",
    "Content-Security-Policy",
    "Content-Type",
    "Cookie",
    "DNT",
    "Date",
    "ETag",
    "Expect",
    "Expires",
    "Forwarded",
    "From",
    "Host",
    "If-Match",
    "If-Modified-Since",
    "If-None-Match",
    "If-Range",
    "If-Unmodified-Since",
    "Keep-Alive",
    "Last-Modified",
    "Link",
    "Location",
    "Max-Forwards",
    "Origin",
    "Pragma",
    "Priority",
    "Proxy-Authorization",
    "Range",
    "Referer",
    "Retry-After",
    "Sec-CH-UA",
    "Sec-CH-UA-Mobile",
    "Sec-CH-UA-Platform",
    "Sec-Fetch-Dest",
    "Sec-Fetch-Mode",
    "Sec-Fetch-Site",
    "Sec-Fetch-User",
    "Sec-WebSocket-Accept",
    "Sec-WebSocket-Extensions",
    "Sec-WebSocket-Key",
    "Sec-WebSocket-Protocol",
    "Sec-WebSocket-Version",
    "Server",
    "Set-Cookie",
    "Strict-Transport-Security",
    "TE",
    "Traceparent",
    "Tracestate",
    "Trailer",
    "Transfer-Encoding",
    "Upgrade",
    "Upgrade-Insecure-Requests",
    "User-Agent",
    "Vary",
    "Via",
    "X-Content-Type-Options",
    "X-Forwarded-For",
    "X-Forwarded-Host",
    "X-Forwarded-Proto",
    "X-Frame-Options",
    "X-Powered-By",
    "X-Real-IP",
    "X-Request-ID",
    "X-Requested-With",
};

// Finds common header names, in the case used above or in lower case, which are
// the ones that clients use in practice.
class CommonHeaderTable {
 public:
  static constexpr size_t kCount = arraysize(kCommonHeaders);
  static constexpr size_t kNotFound = kCount * 2;
  static constexpr size_t kMaxLength = 32;

  consteval CommonHeaderTable() {
    for (size_t i = 0; i < kCount; i++) {
      std::string_view name = kCommonHeaders[i];
      // Not a constant expression if a name is too long, so fails to compile.
      for (size_t j = 0; j < name.size(); j++) {
        char c = name[j];
        lower_case_[i][j] = c >= 'A' && c <= 'Z' ? c | 0x20 : c;
      }
      size_t slot = Hash(name.data(), name.size());
      while (slots_[slot] != 0) slot = (slot + 1) % kSlots;
      slots_[slot] = i + 1;
    }
  }

  // The index of a name of kCommonHeaders, or kNotFound.
  static consteval size_t IndexOf(std::string_view name) {
    for (size_t i = 0; i < kCount; i++) {
      if (kCommonHeaders[i] == name) return i;
    }
    return kNotFound;
  }

  // Returns an index less than kNotFound that identifies the exact string, or
  // kNotFound. The name of kCommonHeaders at an index has that index, its
  // lower case spelling has that index plus kCount.
  size_t Find(const char* str, size_t size) const {
    if (size == 0 || size > kMaxLength) return kNotFound;
    for (size_t slot = Hash(str, size); slots_[slot] != 0;
         slot = (slot + 1) % kSlots) {
      size_t i = slots_[slot] - 1;
      std::string_view name = kCommonHeaders[i];
      if (name.size() != size) continue;
      if (memcmp(str, name.data(), size) == 0) return i;
      if (memcmp(str, lower_case_[i], size) == 0) return kCount + i;
    }
    return kNotFound;
  }

 private:
  static constexpr size_t kSlots = 512;
  static_assert(kCount < 256 && kCount * 4 < kSlots);

  // Ignores the case of letters.
  static constexpr size_t Hash(const char* str, size_t size) {
    auto at = [&](size_t i) { return static_cast<uint8_t>(str[i] | 0x20); };
    return (size * 37 + at(0) * 5 + at(size / 2) * 67 + at(size - 1) * 131) %
           kSlots;
  }

  // Indices in kCommonHeaders plus one, or zero for empty slots.
  uint8_t slots_[kSlots] = {};
  char lower_case_[kCount][kMaxLength] = {};
};

inline constexpr CommonHeaderTable kCommonHeaderTable;

}  // namespace http
}  // namespace node

#endif  // defined(NODE_WANT_INTERNALS) && NODE_WANT_INTERNALS

#endif  // SRC_NODE_HTTP_HEADERS_H_
