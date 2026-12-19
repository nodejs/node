// Copyright 2026 The Abseil Authors
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     https://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "absl/base/internal/cpu_detect_internal.h"  // IWYU pragma: keep

#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(__linux__) || defined(__ANDROID__)
#include <fcntl.h>
#include <unistd.h>
#if defined(ABSL_INTERNAL_CPU_DETECT_HAVE_GETAUXVAL)
#include <sys/auxv.h>
#endif

#include <cerrno>
#endif

#include "absl/base/config.h"
#if defined(__linux__) || defined(__ANDROID__)
#include "absl/base/internal/errno_saver.h"
#endif

namespace absl {
ABSL_NAMESPACE_BEGIN
namespace base_internal {
namespace cpu_detect_internal {
namespace {

template <typename Word>
void ParseAuxvStreamImpl(AuxvReadFn read_fn, void* ctx, Word* hwcap,
                         Word* hwcap2) noexcept {
  constexpr Word kAtNull = 0;
  constexpr Word kAtHwcap = 16;
  constexpr Word kAtHwcap2 = 26;
  constexpr size_t kEntrySize = 2 * sizeof(Word);

  *hwcap = 0;
  if (hwcap2 != nullptr) *hwcap2 = 0;

  uint8_t buf[32 * kEntrySize];
  size_t pending = 0;
  while (true) {
    const size_t capacity = sizeof(buf) - pending;
    const std::ptrdiff_t n = read_fn(ctx, buf + pending, capacity);
    if (n <= 0 || static_cast<size_t>(n) > capacity) break;
    const size_t total = pending + static_cast<size_t>(n);
    const size_t full_entries = total / kEntrySize;
    for (size_t i = 0; i < full_entries; ++i) {
      Word tag = 0;
      Word value = 0;
      std::memcpy(&tag, buf + i * kEntrySize, sizeof(Word));
      std::memcpy(&value, buf + i * kEntrySize + sizeof(Word), sizeof(Word));
      if (tag == kAtNull) return;
      if (tag == kAtHwcap) *hwcap = value;
      if (hwcap2 != nullptr && tag == kAtHwcap2) *hwcap2 = value;
    }
    const size_t consumed = full_entries * kEntrySize;
    pending = total - consumed;
    if (pending > 0) {
      std::memmove(buf, buf + consumed, pending);
    }
  }
}

#if defined(__linux__) || defined(__ANDROID__)
std::ptrdiff_t ReadAuxvFd(void* ctx, uint8_t* dst, size_t max_bytes) noexcept {
  const int fd = *static_cast<const int*>(ctx);
  ssize_t n;
  do {
    n = read(fd, dst, max_bytes);
  } while (n < 0 && errno == EINTR);
  return static_cast<std::ptrdiff_t>(n);
}
#endif

bool ParseDecimalUint32(const char** p, uint32_t* out) noexcept {
  const char* s = *p;
  if (*s < '0' || *s > '9') return false;
  uint32_t value = 0;
  constexpr uint32_t kMax = ~uint32_t{0};
  while (*s >= '0' && *s <= '9') {
    const uint32_t digit = static_cast<uint32_t>(*s - '0');
    if (value > (kMax - digit) / 10U) return false;
    value = value * 10U + digit;
    ++s;
  }
  *p = s;
  *out = value;
  return true;
}

}  // namespace

void ParseAuxvStream(AuxvReadFn read_fn, void* ctx, uint32_t* hwcap,
                     uint32_t* hwcap2) noexcept {
  ParseAuxvStreamImpl<uint32_t>(read_fn, ctx, hwcap, hwcap2);
}

void ParseAuxvStream(AuxvReadFn read_fn, void* ctx, uint64_t* hwcap,
                     uint64_t* hwcap2) noexcept {
  ParseAuxvStreamImpl<uint64_t>(read_fn, ctx, hwcap, hwcap2);
}

#if defined(__linux__) || defined(__ANDROID__)

bool ReadProcSelfAuxv(unsigned long* hwcap,   // NOLINT(runtime/int)
                      unsigned long* hwcap2)  // NOLINT(runtime/int)
    noexcept {
  const ErrnoSaver errno_saver;
  *hwcap = 0;
  if (hwcap2 != nullptr) *hwcap2 = 0;
#ifdef O_CLOEXEC
  constexpr int kOpenFlags = O_RDONLY | O_CLOEXEC;
#else
  constexpr int kOpenFlags = O_RDONLY;
#endif
  int fd;
  do {
    fd = open("/proc/self/auxv", kOpenFlags);
  } while (fd < 0 && errno == EINTR);
  if (fd < 0) return false;
  ParseAuxvStreamImpl<unsigned long>(&ReadAuxvFd, &fd, hwcap,  // NOLINT
                                     hwcap2);
  close(fd);
  return true;
}

void QueryLinuxAuxv(unsigned long* hwcap,   // NOLINT(runtime/int)
                    unsigned long* hwcap2)  // NOLINT(runtime/int)
    noexcept {
#if defined(ABSL_INTERNAL_CPU_DETECT_HAVE_GETAUXVAL)
  const ErrnoSaver errno_saver;
  constexpr unsigned long kAtHwcap = 16;   // NOLINT(runtime/int)
  constexpr unsigned long kAtHwcap2 = 26;  // NOLINT(runtime/int)
#ifdef AT_HWCAP
  static_assert(AT_HWCAP == kAtHwcap, "AT_HWCAP value mismatch");
#endif
#ifdef AT_HWCAP2
  static_assert(AT_HWCAP2 == kAtHwcap2, "AT_HWCAP2 value mismatch");
#endif
  *hwcap = getauxval(kAtHwcap);
  if (hwcap2 != nullptr) *hwcap2 = getauxval(kAtHwcap2);
#else
  (void)ReadProcSelfAuxv(hwcap, hwcap2);
#endif
}

#endif  // defined(__linux__) || defined(__ANDROID__)

bool DarwinKernelVersionAtLeast(const char* release, uint32_t min_major,
                                uint32_t min_minor) noexcept {
  if (release == nullptr) return false;
  const char* p = release;
  uint32_t major = 0;
  uint32_t minor = 0;
  if (!ParseDecimalUint32(&p, &major) || *p != '.') return false;
  ++p;
  if (!ParseDecimalUint32(&p, &minor) || (*p != '.' && *p != '\0')) {
    return false;
  }
  return major > min_major || (major == min_major && minor >= min_minor);
}

}  // namespace cpu_detect_internal
}  // namespace base_internal
ABSL_NAMESPACE_END
}  // namespace absl
