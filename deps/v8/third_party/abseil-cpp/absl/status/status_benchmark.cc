// Copyright 2025 The Abseil Authors.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      https://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "absl/status/status.h"
#include "absl/strings/cord.h"
#include "absl/strings/str_cat.h"
#include "absl/types/source_location.h"
#include "benchmark/benchmark.h"

namespace {

void BM_CreateOk(benchmark::State& state) {
  for (auto _ : state) {
    absl::Status s;  // ok.
    benchmark::DoNotOptimize(s);
  }
}
BENCHMARK(BM_CreateOk);

void BM_CreateBad(benchmark::State& state) {
  for (auto _ : state) {
    absl::Status s(absl::StatusCode::kInvalidArgument, "message");
    benchmark::DoNotOptimize(s);
  }
}
BENCHMARK(BM_CreateBad);

void BM_AppendSourceLocation(benchmark::State& state) {
  for (auto _ : state) {
    absl::Status s(absl::StatusCode::kInvalidArgument, "message");
    benchmark::DoNotOptimize(s);
    absl::Status s2(std::move(s), absl::SourceLocation::current());
    benchmark::DoNotOptimize(s2);
  }
}
BENCHMARK(BM_AppendSourceLocation);

void BM_LongMessageRValue(benchmark::State& state) {
  for (auto _ : state) {
    std::string msg(100, 'X');
    benchmark::DoNotOptimize(msg);
    absl::Status s(absl::StatusCode::kInvalidArgument, std::move(msg));
    benchmark::DoNotOptimize(s);
  }
}
BENCHMARK(BM_LongMessageRValue);

void BM_LongMessageRValueConvenienceFn(benchmark::State& state) {
  for (auto _ : state) {
    std::string msg(100, 'X');
    benchmark::DoNotOptimize(msg);
    absl::Status s = absl::InvalidArgumentError(std::move(msg));
    benchmark::DoNotOptimize(s);
  }
}
BENCHMARK(BM_LongMessageRValueConvenienceFn);

std::vector<std::string> MakePayloadUrls(size_t n) {
  std::vector<std::string> urls;
  urls.reserve(n);
  std::string prefix(200, 'a');
  for (size_t i = 0; i < n; ++i) {
    urls.push_back(absl::StrCat(prefix, "/", absl::Dec(i, absl::kZeroPad8)));
  }
  return urls;
}

void BM_StatusPayload_SetPayload(benchmark::State& state) {
  const size_t n = static_cast<size_t>(state.range(0));
  const std::vector<std::string> urls = MakePayloadUrls(n);
  for (auto _ : state) {
    absl::Status s(absl::StatusCode::kInvalidArgument, "error");
    for (size_t i = 0; i < n; ++i) {
      s.SetPayload(urls[i], absl::Cord("payload"));
    }
    benchmark::DoNotOptimize(s);
  }
}
BENCHMARK(BM_StatusPayload_SetPayload)->Range(1, 4096);

void BM_StatusPayload_SetPayloadReverse(benchmark::State& state) {
  const size_t n = static_cast<size_t>(state.range(0));
  const std::vector<std::string> urls = MakePayloadUrls(n);
  for (auto _ : state) {
    absl::Status s(absl::StatusCode::kInvalidArgument, "error");
    for (size_t i = n; i > 0; --i) {
      s.SetPayload(urls[i - 1], absl::Cord("payload"));
    }
    benchmark::DoNotOptimize(s);
  }
}
BENCHMARK(BM_StatusPayload_SetPayloadReverse)->Range(1, 4096);

void BM_StatusPayload_GetPayload(benchmark::State& state) {
  const size_t n = static_cast<size_t>(state.range(0));
  const std::vector<std::string> urls = MakePayloadUrls(n);
  absl::Status s(absl::StatusCode::kInvalidArgument, "error");
  for (size_t i = 0; i < n; ++i) {
    s.SetPayload(urls[i], absl::Cord("payload"));
  }
  size_t idx = 0;
  for (auto _ : state) {
    benchmark::DoNotOptimize(s.GetPayload(urls[idx]));
    if (++idx == n) idx = 0;
  }
}
BENCHMARK(BM_StatusPayload_GetPayload)->Range(1, 4096);

void BM_StatusPayload_ErasePayload(benchmark::State& state) {
  const size_t n = static_cast<size_t>(state.range(0));
  const std::vector<std::string> urls = MakePayloadUrls(n);
  absl::Status base(absl::StatusCode::kInvalidArgument, "error");
  for (size_t i = 0; i < n; ++i) {
    base.SetPayload(urls[i], absl::Cord("payload"));
  }
  for (auto _ : state) {
    absl::Status s = base;
    for (size_t i = 0; i < n; ++i) {
      benchmark::DoNotOptimize(s.ErasePayload(urls[i]));
    }
    benchmark::DoNotOptimize(s);
  }
}
BENCHMARK(BM_StatusPayload_ErasePayload)->Range(1, 4096);

void BM_StatusPayload_OperatorEquals(benchmark::State& state) {
  const size_t n = static_cast<size_t>(state.range(0));
  const std::vector<std::string> urls = MakePayloadUrls(n);
  absl::Status s1(absl::StatusCode::kInvalidArgument, "error");
  absl::Status s2(absl::StatusCode::kInvalidArgument, "error");
  for (size_t i = 0; i < n; ++i) {
    s1.SetPayload(urls[i], absl::Cord("payload"));
    s2.SetPayload(urls[n - 1 - i], absl::Cord("payload"));
  }
  for (auto _ : state) {
    benchmark::DoNotOptimize(s1 == s2);
  }
}
BENCHMARK(BM_StatusPayload_OperatorEquals)->Range(1, 4096);

}  // namespace
