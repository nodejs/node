#
# Copyright 2018 The Abseil Authors.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#      https://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#

absl_cc_library(
  NAME
    hash
  HDRS
    "hash.h"
  SRCS
    "internal/hash.cc"
    "internal/hash.h"
  COPTS
    ${ABSL_DEFAULT_COPTS}
  DEPS
    absl::bits
    absl::city
    absl::config
    absl::core_headers
    absl::endian
    absl::fixed_array
    absl::function_ref
    absl::int128
    absl::meta
    absl::optional
    absl::string_view
    absl::utility
    absl::variant
    absl::weakly_mixed_integer
  PUBLIC
)

absl_cc_library(
  NAME
    hash_testing
  HDRS
    "hash_testing.h"
  COPTS
    ${ABSL_TEST_COPTS}
  DEPS
    absl::meta
    absl::spy_hash_state
    absl::strings
    absl::variant
    GTest::gmock
  TESTONLY
  PUBLIC
)

absl_cc_test(
  NAME
    hash_test
  SRCS
    "hash_test.cc"
    "internal/hash_test.h"
  COPTS
    ${ABSL_TEST_COPTS}
  DEPS
    absl::bits
    absl::cord_test_helpers
    absl::core_headers
    absl::flat_hash_map
    absl::flat_hash_set
    absl::hash
    absl::hash_testing
    absl::spy_hash_state
    absl::string_view
    absl::strings
    GTest::gmock_main
  SHARD_COUNT
    4
)

absl_cc_test(
  NAME
    hash_instantiated_test
  SRCS
    "hash_instantiated_test.cc"
    "internal/hash_test.h"
  COPTS
    ${ABSL_TEST_COPTS}
  DEPS
    absl::btree
    absl::config
    absl::flat_hash_map
    absl::flat_hash_set
    absl::hash
    absl::hash_testing
    absl::node_hash_map
    absl::node_hash_set
    GTest::gmock_main
)

# Internal-only target, do not depend on directly.
#
# Note: Even though external code should not depend on this target
# directly, it must be marked PUBLIC since it is a dependency of
# hash_testing.
absl_cc_library(
  NAME
    spy_hash_state
  HDRS
    "internal/spy_hash_state.h"
  COPTS
    ${ABSL_DEFAULT_COPTS}
  DEPS
    absl::hash
    absl::str_format
    absl::strings
    absl::weakly_mixed_integer
  TESTONLY
  PUBLIC
)

# Internal-only target, do not depend on directly.
absl_cc_library(
  NAME
    city
  HDRS
    "internal/city.h"
  SRCS
    "internal/city.cc"
  COPTS
    ${ABSL_DEFAULT_COPTS}
  DEPS
    absl::bits
    absl::config
    absl::core_headers
    absl::endian
)

absl_cc_test(
  NAME
    city_test
  SRCS
    "internal/city_test.cc"
  COPTS
    ${ABSL_TEST_COPTS}
  DEPS
    absl::city
    GTest::gmock_main
)

# Internal-only target, do not depend on directly.
absl_cc_library(
  NAME
    weakly_mixed_integer
  HDRS
    "internal/weakly_mixed_integer.h"
  COPTS
    ${ABSL_DEFAULT_COPTS}
  DEPS
    absl::config
)

# Internal-only target, do not depend on directly.
absl_cc_library(
  NAME
    canonical_hash
  HDRS
    "internal/canonical_hash.h"
  COPTS
    ${ABSL_DEFAULT_COPTS}
  DEPS
    absl::base
    absl::config
    absl::hash
    absl::type_traits
  PUBLIC
)

absl_cc_test(
  NAME
    canonical_hash_test
  SRCS
    "internal/canonical_hash_test.cc"
  COPTS
    ${ABSL_TEST_COPTS}
  DEPS
    absl::canonical_hash
    absl::config
    absl::hash
    absl::string_view
    GTest::gmock_main
)

absl_cc_test(
  NAME
    low_level_hash_test
  SRCS
    "internal/low_level_hash_test.cc"
  COPTS
    ${ABSL_TEST_COPTS}
  DEPS
    absl::hash
    absl::string_view
    absl::strings
    GTest::gmock_main
)
