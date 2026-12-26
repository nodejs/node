#ifndef SRC_NODE_CBOR_H_
#define SRC_NODE_CBOR_H_

#if defined(NODE_WANT_INTERNALS) && NODE_WANT_INTERNALS

// Minimal CBOR (RFC 8949) encoder and decoder. It has only what is needed to
// export and import the objects that have a CBOR format. Items of indefinite
// length are not supported.
//
// The functions that read take a pointer to the current position, which they
// advance, and the end of the data. They return false if the data is not valid,
// and never read beyond the end.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

namespace node {

// CBOR major types (upper 3 bits of the initial byte).
inline constexpr uint8_t kCborUint = 0 << 5;   // Major 0: unsigned integer
inline constexpr uint8_t kCborBytes = 2 << 5;  // Major 2: byte string
inline constexpr uint8_t kCborArray = 4 << 5;  // Major 4: array
inline constexpr uint8_t kCborMap = 5 << 5;    // Major 5: map
inline constexpr uint8_t kCborTag = 6 << 5;    // Major 6: tag
inline constexpr uint8_t kCborFloat64 = 0xfb;  // Major 7, additional 27

inline void CborWriteUint(std::vector<uint8_t>& out,
                          uint8_t major,
                          uint64_t val) {
  if (val <= 23) {
    out.push_back(major | static_cast<uint8_t>(val));
  } else if (val <= 0xff) {
    out.push_back(major | 24);
    out.push_back(static_cast<uint8_t>(val));
  } else if (val <= 0xffff) {
    out.push_back(major | 25);
    out.push_back(static_cast<uint8_t>(val >> 8));
    out.push_back(static_cast<uint8_t>(val));
  } else if (val <= 0xffffffff) {
    out.push_back(major | 26);
    out.push_back(static_cast<uint8_t>(val >> 24));
    out.push_back(static_cast<uint8_t>(val >> 16));
    out.push_back(static_cast<uint8_t>(val >> 8));
    out.push_back(static_cast<uint8_t>(val));
  } else {
    out.push_back(major | 27);
    out.push_back(static_cast<uint8_t>(val >> 56));
    out.push_back(static_cast<uint8_t>(val >> 48));
    out.push_back(static_cast<uint8_t>(val >> 40));
    out.push_back(static_cast<uint8_t>(val >> 32));
    out.push_back(static_cast<uint8_t>(val >> 24));
    out.push_back(static_cast<uint8_t>(val >> 16));
    out.push_back(static_cast<uint8_t>(val >> 8));
    out.push_back(static_cast<uint8_t>(val));
  }
}

inline void CborWriteBytes(std::vector<uint8_t>& out,
                           const uint8_t* data,
                           size_t size) {
  CborWriteUint(out, kCborBytes, size);
  out.insert(out.end(), data, data + size);
}

inline void CborWriteFloat64(std::vector<uint8_t>& out, double val) {
  out.push_back(kCborFloat64);
  uint64_t bits;
  memcpy(&bits, &val, sizeof(bits));
  // Network byte order (big-endian).
  out.push_back(static_cast<uint8_t>(bits >> 56));
  out.push_back(static_cast<uint8_t>(bits >> 48));
  out.push_back(static_cast<uint8_t>(bits >> 40));
  out.push_back(static_cast<uint8_t>(bits >> 32));
  out.push_back(static_cast<uint8_t>(bits >> 24));
  out.push_back(static_cast<uint8_t>(bits >> 16));
  out.push_back(static_cast<uint8_t>(bits >> 8));
  out.push_back(static_cast<uint8_t>(bits));
}

inline bool CborReadUint(const uint8_t*& p, const uint8_t* end, uint64_t* val) {
  if (p >= end) return false;
  uint8_t info = *p++ & 0x1f;
  if (info <= 23) {
    *val = info;
  } else if (info == 24) {
    if (p + 1 > end) return false;
    *val = p[0];
    p += 1;
  } else if (info == 25) {
    if (p + 2 > end) return false;
    *val = (static_cast<uint64_t>(p[0]) << 8) | p[1];
    p += 2;
  } else if (info == 26) {
    if (p + 4 > end) return false;
    *val = (static_cast<uint64_t>(p[0]) << 24) |
           (static_cast<uint64_t>(p[1]) << 16) |
           (static_cast<uint64_t>(p[2]) << 8) | p[3];
    p += 4;
  } else if (info == 27) {
    if (p + 8 > end) return false;
    *val = (static_cast<uint64_t>(p[0]) << 56) |
           (static_cast<uint64_t>(p[1]) << 48) |
           (static_cast<uint64_t>(p[2]) << 40) |
           (static_cast<uint64_t>(p[3]) << 32) |
           (static_cast<uint64_t>(p[4]) << 24) |
           (static_cast<uint64_t>(p[5]) << 16) |
           (static_cast<uint64_t>(p[6]) << 8) | p[7];
    p += 8;
  } else {
    return false;  // Indefinite length or reserved -- not supported.
  }
  return true;
}

inline bool CborReadFloat64(const uint8_t*& p,
                            const uint8_t* end,
                            double* val) {
  if (p >= end || *p != kCborFloat64) return false;
  p++;
  if (p + 8 > end) return false;
  uint64_t bits = (static_cast<uint64_t>(p[0]) << 56) |
                  (static_cast<uint64_t>(p[1]) << 48) |
                  (static_cast<uint64_t>(p[2]) << 40) |
                  (static_cast<uint64_t>(p[3]) << 32) |
                  (static_cast<uint64_t>(p[4]) << 24) |
                  (static_cast<uint64_t>(p[5]) << 16) |
                  (static_cast<uint64_t>(p[6]) << 8) | p[7];
  p += 8;
  memcpy(val, &bits, sizeof(*val));
  return true;
}

// Read the argument of a data item that must have the given major type
// (kCborUint, kCborArray, or kCborMap). CborReadUint() alone decodes the
// argument of any major type.
inline bool CborReadArgument(const uint8_t*& p,
                             const uint8_t* end,
                             uint8_t major,
                             uint64_t* val) {
  if (p >= end || (*p & 0xe0) != major) return false;
  return CborReadUint(p, end, val);
}

// Read a byte string. The result points into the data that is read.
inline bool CborReadBytes(const uint8_t*& p,
                          const uint8_t* end,
                          const uint8_t** data,
                          size_t* size) {
  uint64_t length;
  if (!CborReadArgument(p, end, kCborBytes, &length) ||
      length > static_cast<uint64_t>(end - p)) {
    return false;
  }
  *data = p;
  *size = static_cast<size_t>(length);
  p += *size;
  return true;
}

// Read an unsigned integer that must fit into a non-negative int64_t.
inline bool CborReadInt64(const uint8_t*& p, const uint8_t* end, int64_t* val) {
  uint64_t v;
  if (!CborReadArgument(p, end, kCborUint, &v) ||
      v > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
    return false;
  }
  *val = static_cast<int64_t>(v);
  return true;
}

// Read an unsigned integer that must fit into a non-negative int32_t.
inline bool CborReadInt32(const uint8_t*& p, const uint8_t* end, int32_t* val) {
  uint64_t v;
  if (!CborReadArgument(p, end, kCborUint, &v) ||
      v > static_cast<uint64_t>(std::numeric_limits<int32_t>::max())) {
    return false;
  }
  *val = static_cast<int32_t>(v);
  return true;
}

// Read a value that may be either a uint or float64.
inline bool CborReadNumber(const uint8_t*& p, const uint8_t* end, double* val) {
  if (p >= end) return false;
  if (*p == kCborFloat64) return CborReadFloat64(p, end, val);
  uint64_t u;
  if (!CborReadArgument(p, end, kCborUint, &u)) return false;
  *val = static_cast<double>(u);
  return true;
}

// Maximum nesting depth of the values that CborSkipItem() skips over.
inline constexpr int kCborMaxSkipDepth = 16;

// Skip over one well-formed data item, including any items nested within it.
// Indefinite-length items are not supported.
inline bool CborSkipItem(const uint8_t*& p, const uint8_t* end, int depth = 0) {
  if (p >= end || depth > kCborMaxSkipDepth) return false;
  const uint8_t major = *p >> 5;
  const uint8_t info = *p & 0x1f;

  if (major == 7) {
    // Simple values and floats. Additional information 24 to 27 is followed
    // by 1, 2, 4, or 8 bytes; 28 to 30 are reserved, and 31 is a break.
    size_t extra;
    if (info <= 23) {
      extra = 0;
    } else if (info <= 27) {
      extra = size_t{1} << (info - 24);
    } else {
      return false;
    }
    p++;
    if (static_cast<size_t>(end - p) < extra) return false;
    p += extra;
    return true;
  }

  uint64_t arg;
  if (!CborReadUint(p, end, &arg)) return false;
  switch (major) {
    case 0:  // Unsigned integer.
    case 1:  // Negative integer.
      return true;
    case 2:  // Byte string.
    case 3:  // Text string.
      if (arg > static_cast<uint64_t>(end - p)) return false;
      p += arg;
      return true;
    case 4:    // Array.
    case 5: {  // Map.
      // Each item takes at least one byte, which also bounds the loop.
      if (arg > static_cast<uint64_t>(end - p)) return false;
      const uint64_t items = major == 4 ? arg : arg * 2;
      for (uint64_t i = 0; i < items; i++) {
        if (!CborSkipItem(p, end, depth + 1)) return false;
      }
      return true;
    }
    case 6:  // Tag.
      return CborSkipItem(p, end, depth + 1);
  }
  return false;
}

}  // namespace node

#endif  // defined(NODE_WANT_INTERNALS) && NODE_WANT_INTERNALS

#endif  // SRC_NODE_CBOR_H_
