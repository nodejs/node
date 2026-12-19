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

#include "absl/base/internal/cpu_detect.h"  // IWYU pragma: keep

#if defined(ABSL_INTERNAL_CPU_DETECT_PPC)

#include "absl/base/config.h"
#if defined(__linux__)
#include "absl/base/internal/cpu_detect_internal.h"
#endif

namespace absl {
ABSL_NAMESPACE_BEGIN
namespace base_internal {
namespace {

CpuFeatures DetectCpuFeatures() noexcept {
  CpuFeatures f;
#if defined(__linux__)
  // For Power / PPC: VCRYPTO is present in POWER8 >= 2.07.
  // See https://members.openpowerfoundation.org/document/dl/576
  unsigned long hwcap = 0;   // NOLINT(runtime/int)
  unsigned long hwcap2 = 0;  // NOLINT(runtime/int)
  cpu_detect_internal::QueryLinuxAuxv(&hwcap, &hwcap2);
  cpu_detect_internal::DecodePpcLinuxHwcap(hwcap, hwcap2, &f.has_vsx,
                                           &f.has_vcrypto);
#else
#if defined(__VSX__)
  f.has_vsx = true;
#endif
#if defined(__CRYPTO__) && defined(__VSX__) && defined(__POWER8_VECTOR__)
  f.has_vcrypto = true;
#endif
#endif
  return f;
}

}  // namespace

CpuFeatures GetCpuFeatures() noexcept {
  static const CpuFeatures kFeatures = DetectCpuFeatures();
  return kFeatures;
}

}  // namespace base_internal
ABSL_NAMESPACE_END
}  // namespace absl

#endif  // defined(ABSL_INTERNAL_CPU_DETECT_PPC)
