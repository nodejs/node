#ifndef SRC_CRC64_NVME_H_
#define SRC_CRC64_NVME_H_

#if defined(NODE_WANT_INTERNALS) && NODE_WANT_INTERNALS

#include <cstddef>
#include <cstdint>

namespace node {
namespace crc64nvme {

// CRC-64/NVME: polynomial 0xad93d23594c93659, reflected input and output,
// initial value and final XOR of all ones. The check value for "123456789"
// is 0xae8b14860a799888.
//
// `crc` is the checksum of the data processed so far, 0 when there is none.

// Uses carry-less multiplication when the CPU supports it, and falls back to
// ExtendPortable() otherwise.
uint64_t Extend(uint64_t crc, const uint8_t* data, size_t size);

// Table-driven implementation that works everywhere.
uint64_t ExtendPortable(uint64_t crc, const uint8_t* data, size_t size);

// Whether Extend() uses carry-less multiplication on this machine.
bool IsAccelerated();

}  // namespace crc64nvme
}  // namespace node

#endif  // defined(NODE_WANT_INTERNALS) && NODE_WANT_INTERNALS

#endif  // SRC_CRC64_NVME_H_
