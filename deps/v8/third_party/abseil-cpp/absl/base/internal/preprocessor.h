// Copyright 2026 The Abseil Authors.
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

// SKIP_ABSL_INLINE_NAMESPACE_CHECK

#ifndef ABSL_BASE_INTERNAL_PREPROCESSOR_H_
#define ABSL_BASE_INTERNAL_PREPROCESSOR_H_

// Internal helper for concatenating macro values.
#define ABSL_INTERNAL_PP_CONCAT_IMPL(x, y) x##y
#define ABSL_INTERNAL_PP_CONCAT(x, y) ABSL_INTERNAL_PP_CONCAT_IMPL(x, y)

// Internal helpers for macro expansion.
#define ABSL_INTERNAL_PP_EAT(...)
#define ABSL_INTERNAL_PP_REM(...) __VA_ARGS__
#define ABSL_INTERNAL_PP_ARG_3(a, b, c, ...) c

// MSVC incorrectly expands variadic macros, splice together a macro call to
// work around the bug.
#define ABSL_INTERNAL_PP_ARG_5(_1, _2, _3, _4, _5, ...) _5
#define ABSL_INTERNAL_PP_GET_ARG_5(args)                  \
  /* NOLINTNEXTLINE(clang-diagnostic-pre-c++20-compat) */ \
  ABSL_INTERNAL_PP_ARG_5 args

#define ABSL_INTERNAL_PP_IIF_IMPL_0(t, f) f
#define ABSL_INTERNAL_PP_IIF_IMPL_1(t, f) t
#define ABSL_INTERNAL_PP_IIF(cond, t, f) \
  ABSL_INTERNAL_PP_CONCAT(ABSL_INTERNAL_PP_IIF_IMPL_, cond)(t, f)

// Evaluates to 1 if __VA_OPT__ is supported and the argument list is non-empty,
// and 0 otherwise.
#define ABSL_INTERNAL_HAVE_VA_OPT_IMPL(...) \
  ABSL_INTERNAL_PP_ARG_3(__VA_OPT__(, ), 1, 0, )

#if ABSL_INTERNAL_HAVE_VA_OPT_IMPL(.)
#define ABSL_INTERNAL_PP_IS_EMPTY(...) \
  ABSL_INTERNAL_PP_ARG_3(__VA_OPT__(., ) ., 0, 1, )
#else
#define ABSL_INTERNAL_PP_COMMA(...) ,
#define ABSL_INTERNAL_PP_HAS_COMMA(...) \
  ABSL_INTERNAL_PP_REM(ABSL_INTERNAL_PP_ARG_3(__VA_ARGS__, 1, 0))

// Concatenates five macro arguments.
#define ABSL_INTERNAL_PP_CONCAT_5(a, b, c, d, e) a##b##c##d##e

// Identifies (below) the case where all arguments are empty, except the last.
#define ABSL_INTERNAL_PP_IS_EMPTY_CASE_0001 ,

// Evaluates to 1 if the arguments concatenate to 0001, and 0 otherwise.
#define ABSL_INTERNAL_PP_1_IF_0001_ELSE_0(a, b, c, d) \
  ABSL_INTERNAL_PP_HAS_COMMA(                         \
      ABSL_INTERNAL_PP_CONCAT_5(ABSL_INTERNAL_PP_IS_EMPTY_CASE_, a, b, c, d))

#define ABSL_INTERNAL_PP_IS_EMPTY(...)                                \
  ABSL_INTERNAL_PP_1_IF_0001_ELSE_0(                                  \
      ABSL_INTERNAL_PP_HAS_COMMA(__VA_ARGS__),                        \
      ABSL_INTERNAL_PP_HAS_COMMA(ABSL_INTERNAL_PP_COMMA __VA_ARGS__), \
      ABSL_INTERNAL_PP_HAS_COMMA(__VA_ARGS__()),                      \
      ABSL_INTERNAL_PP_HAS_COMMA(ABSL_INTERNAL_PP_COMMA __VA_ARGS__()))
#endif

// Parenthesized case: strips the initial pair of parentheses from the input.
//
// Note that this may not result in an equivalent expression. For example,
// (*a)[b] would evaluate to a[b]. The caller below is required to ensure
// this is only called when the input is fully parenthesized to avoid this
// issue.
#define ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED_1(...) \
  ABSL_INTERNAL_PP_REM __VA_ARGS__

// Unparenthesized case: evaluates to the argument list as-is.
#define ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED_0(...) \
  ABSL_INTERNAL_PP_REM(__VA_ARGS__)

// If the input is parenthesized, removes the parentheses. Otherwise expands to
// the input unchanged.
#define ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED(...)      \
  ABSL_INTERNAL_PP_REM(ABSL_INTERNAL_PP_IIF(                       \
      ABSL_INTERNAL_PP_IS_EMPTY(ABSL_INTERNAL_PP_EAT __VA_ARGS__), \
      ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED_1,          \
      ABSL_INTERNAL_PP_UNPARENTHESIZE_IF_PARENTHESIZED_0)(         \
      ABSL_INTERNAL_PP_REM(__VA_ARGS__)))

#endif  // ABSL_BASE_INTERNAL_PREPROCESSOR_H_
