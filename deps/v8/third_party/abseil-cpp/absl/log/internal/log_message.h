// Copyright 2022 The Abseil Authors.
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
//
// -----------------------------------------------------------------------------
// File: log/internal/log_message.h
// -----------------------------------------------------------------------------
//
// This file declares `class absl::log_internal::LogMessage`. This class more or
// less represents a particular log message. LOG/CHECK macros create a temporary
// instance of `LogMessage` and then stream values to it.  At the end of the
// LOG/CHECK statement, the LogMessage is voidified by operator&&, and `Flush()`
// directs the message to the registered log sinks.  Heap-allocation of
// `LogMessage` is unsupported.  Construction outside of a `LOG` macro is
// unsupported.

#ifndef ABSL_LOG_INTERNAL_LOG_MESSAGE_H_
#define ABSL_LOG_INTERNAL_LOG_MESSAGE_H_

#include <wchar.h>

#include <array>
#include <cstddef>
#include <ios>
#include <ostream>
#include <streambuf>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "absl/base/attributes.h"
#include "absl/base/config.h"
#include "absl/base/log_severity.h"
#include "absl/base/nullability.h"
#include "absl/log/internal/nullguard.h"
#include "absl/log/internal/structured_proto.h"
#include "absl/log/log_entry.h"
#include "absl/log/log_sink.h"
#include "absl/strings/has_absl_stringify.h"
#include "absl/strings/string_view.h"
#include "absl/time/time.h"
#include "absl/types/source_location.h"
#include "absl/types/span.h"

namespace absl {
ABSL_NAMESPACE_BEGIN
namespace log_internal {

// Force-inline wrappers only in NDEBUG builds. In unoptimized debug builds,
// compilers still inline always_inline functions without reusing stack slots
// across non-overlapping scopes, which inflates callers' stack frames for
// every LOG/CHECK callsite.
#ifdef NDEBUG
#define ABSL_LOG_INTERNAL_INLINE_IN_OPT ABSL_ATTRIBUTE_ALWAYS_INLINE
#else
#define ABSL_LOG_INTERNAL_INLINE_IN_OPT
#endif

constexpr int kLogMessageBufferSize = 15000;

enum class StructuredStringType;

class LogMessage {
 public:
  struct InfoTag {};
  struct WarningTag {};
  struct ErrorTag {};

  // Used for `LOG`.  Taking `const char *` instead of `string_view` keeps
  // callsites a little bit smaller at the cost of doing `strlen` at runtime.
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage(const char* absl_nonnull file,
                                             int line,
                                             absl::LogSeverity severity)
      : data_(LogMessageData::Create(file, line, severity)) {}
  // Used for FFI integrations that don't have a NUL-terminated string.
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage(absl::string_view file, int line,
                                             absl::LogSeverity severity)
      : data_(LogMessageData::Create(file, line, severity)) {}
  // These constructors are slightly smaller/faster to call; the severity is
  // curried into the function pointer.
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage(const char* absl_nonnull file,
                                             int line, InfoTag)
      : data_(LogMessageData::CreateInfo(file, line)) {}
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage(const char* absl_nonnull file,
                                             int line, WarningTag)
      : data_(LogMessageData::CreateWarning(file, line)) {}
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage(const char* absl_nonnull file,
                                             int line, ErrorTag)
      : data_(LogMessageData::CreateError(file, line)) {}
  LogMessage(const LogMessage&) = delete;
  LogMessage& operator=(const LogMessage&) = delete;
  ABSL_ATTRIBUTE_COLD ~LogMessage();

  // Methods that return `*this` are inline wrappers forwarding `data_` to
  // out-of-line `LogMessageData` methods so the compiler knows the returned
  // reference aliases `this` and `this` never escapes.

  // Overrides the location inferred from the callsite.  The string pointed to
  // by `file` must be valid until the end of the statement.
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& AtLocation(absl::string_view file,
                                                         int line) {
    data_->AtLocation(file, line);
    return *this;
  }
  // `loc` doesn't default to `absl::SourceLocation::current()` here since the
  // callsite is already the default location for `LOG` statements.
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& AtLocation(
      absl::SourceLocation loc) {
    return AtLocation(loc.file_name(), static_cast<int>(loc.line()));
  }
  // Omits the prefix from this line.  The prefix includes metadata about the
  // logged data such as source code location and timestamp.
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& NoPrefix() {
    data_->NoPrefix();
    return *this;
  }
  // Sets the verbosity field of the logged message as if it was logged by
  // `VLOG(verbose_level)`.  Unlike `VLOG`, this method does not affect
  // evaluation of the statement when the specified `verbose_level` has been
  // disabled.  The only effect is on `absl::LogSink` implementations which
  // make use of the `absl::LogSink::verbosity()` value.  The value
  // `absl::LogEntry::kNoVerbosityLevel` can be specified to mark the message
  // not verbose.
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& WithVerbosity(int verbose_level) {
    data_->WithVerbosity(verbose_level);
    return *this;
  }
  // Uses the specified timestamp instead of one collected in the constructor.
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& WithTimestamp(
      absl::Time timestamp) {
    data_->WithTimestamp(timestamp);
    return *this;
  }
  // Uses the specified thread ID instead of one collected in the constructor.
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& WithThreadID(
      absl::LogEntry::tid_t tid) {
    data_->WithThreadID(tid);
    return *this;
  }
  // Copies all metadata (but no data) from the specified `absl::LogEntry`.
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& WithMetadataFrom(
      const absl::LogEntry& entry) {
    data_->WithMetadataFrom(entry);
    return *this;
  }
  // Appends to the logged message a colon, a space, a textual description of
  // the current value of `errno` (as by strerror(3)), and the numerical value
  // of `errno`.
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& WithPerror() {
    data_->WithPerror();
    return *this;
  }
  // Sends this message to `*sink` in addition to whatever other sinks it would
  // otherwise have been sent to.
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& ToSinkAlso(
      absl::LogSink* absl_nonnull sink) {
    data_->ToSinkAlso(sink);
    return *this;
  }
  // Sends this message to `*sink` and no others.
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& ToSinkOnly(
      absl::LogSink* absl_nonnull sink) {
    data_->ToSinkOnly(sink);
    return *this;
  }

  // Don't call this method from outside this library.
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& InternalStream() { return *this; }

  // By-value overloads for small, common types let us overlook common failures
  // to define globals and static data members (i.e. in a .cc file).
  // Values are passed by value to `Stream` so they stay in registers.
  // NOLINTBEGIN(runtime/int)
  // NOLINTBEGIN(google-runtime-int)
  // clang-format off:  The CUDA toolchain cannot handle these <<<'s
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& operator<<(char v) {
    data_->Stream(v);
    return *this;
  }
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& operator<<(signed char v) {
    data_->Stream(v);
    return *this;
  }
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& operator<<(unsigned char v) {
    data_->Stream(v);
    return *this;
  }
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& operator<<(signed short v) {
    data_->Stream(v);
    return *this;
  }
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& operator<<(signed int v) {
    data_->Stream(v);
    return *this;
  }
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& operator<<(signed long v) {
    data_->Stream(v);
    return *this;
  }
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& operator<<(signed long long v) {
    data_->Stream(v);
    return *this;
  }
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& operator<<(unsigned short v) {
    data_->Stream(v);
    return *this;
  }
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& operator<<(unsigned int v) {
    data_->Stream(v);
    return *this;
  }
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& operator<<(unsigned long v) {
    data_->Stream(v);
    return *this;
  }
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& operator<<(unsigned long long v) {
    data_->Stream(v);
    return *this;
  }
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& operator<<(
      void* absl_nullable v) {
    data_->Stream(v);
    return *this;
  }
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& operator<<(
      const void* absl_nullable v) {
    data_->Stream(v);
    return *this;
  }
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& operator<<(float v) {
    data_->Stream(v);
    return *this;
  }
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& operator<<(double v) {
    data_->Stream(v);
    return *this;
  }
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& operator<<(bool v) {
    data_->Stream(v);
    return *this;
  }
  // clang-format on
  // NOLINTEND(google-runtime-int)
  // NOLINTEND(runtime/int)

  // These overloads are more efficient since no `ostream` is involved.
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& operator<<(const std::string& v) {
    data_->CopyToEncodedBuffer<StringType::kNotLiteral>(v);
    return *this;
  }
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& operator<<(absl::string_view v) {
    data_->CopyToEncodedBuffer<StringType::kNotLiteral>(v);
    return *this;
  }

  // Wide string overloads (since std::ostream does not provide them).
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& operator<<(
      const std::wstring& v) {
    data_->CopyToEncodedBuffer<StringType::kNotLiteral>(std::wstring_view(v));
    return *this;
  }
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& operator<<(std::wstring_view v) {
    data_->CopyToEncodedBuffer<StringType::kNotLiteral>(v);
    return *this;
  }
  // `const wchar_t*` is handled by `operator<< <const wchar_t*>`.
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& operator<<(
      wchar_t* absl_nullable v) {
    data_->StreamNullWCharPtr(v);
    return *this;
  }
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& operator<<(wchar_t v) {
    data_->CopyToEncodedBuffer<StringType::kNotLiteral>(
        std::wstring_view(&v, 1));
    return *this;
  }

  // Overload for absl::SourceLocation or the std::source_location alias.
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& operator<<(
      const absl::SourceLocation& loc) {
    data_->StreamSourceLocation(loc);
    return *this;
  }

  // Handle stream manipulators e.g. std::endl.
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& operator<<(
      std::ostream& (*absl_nonnull m)(std::ostream& os)) {
    data_->Stream(m);
    return *this;
  }
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& operator<<(
      std::ios_base& (*absl_nonnull m)(std::ios_base& os)) {
    data_->Stream(m);
    return *this;
  }

  // Literal strings.  This allows us to record C string literals as literals in
  // the logging.proto.Value.
  //
  // Force-inlined in NDEBUG builds to avoid per-`SIZE` template instantiations
  // in cold blocks; passing `const char*` keeps callsites smaller at the cost
  // of doing `strlen` at runtime.
  template <int SIZE>
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& operator<<(
      const char (&buf)[SIZE]) {
    data_->CopyToEncodedBuffer<StringType::kLiteral>(buf);
    return *this;
  }
  template <int SIZE>
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& operator<<(
      const wchar_t (&buf)[SIZE]) {
    data_->CopyToEncodedBuffer<StringType::kLiteral>(buf);
    return *this;
  }

  // This prevents non-const `char[]` arrays from looking like literals.
  template <int SIZE>
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& operator<<(char (&buf)[SIZE]) {
    data_->CopyToEncodedBuffer<StringType::kNotLiteral>(buf);
    return *this;
  }
  // `wchar_t[SIZE]` is handled by `operator<< <const wchar_t*>`.

  // Types that support `AbslStringify()` are serialized that way.
  // Types that don't support `AbslStringify()` but do support streaming into a
  // `std::ostream&` are serialized that way.
  template <typename T>
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessage& operator<<(const T& v) {
    data_->Stream<const T&>(v);
    return *this;
  }

  // Dispatches the completed `absl::LogEntry` to applicable `absl::LogSink`s.
  ABSL_LOG_INTERNAL_INLINE_IN_OPT void Flush() { data_->Flush(); }

  // Note: We explicitly do not support `operator<<` for non-const references
  // because it breaks logging of non-integer bitfield types (i.e., enums).

 protected:
  enum class StringType {
    kLiteral,
    kNotLiteral,
  };

  // Heap-allocated message state. Methods dispatch directly on `data_` so
  // `LogMessage` stays a single non-escaping pointer at callsites.
  class LogMessageData final {
   public:
    LogMessageData(const LogMessageData&) = delete;
    LogMessageData& operator=(const LogMessageData&) = delete;

    ABSL_ATTRIBUTE_COLD static LogMessageData* absl_nonnull Create(
        const char* absl_nonnull file, int line, absl::LogSeverity severity);
    ABSL_ATTRIBUTE_COLD static LogMessageData* absl_nonnull Create(
        absl::string_view file, int line, absl::LogSeverity severity);
    ABSL_ATTRIBUTE_COLD
    ABSL_ATTRIBUTE_NOINLINE static LogMessageData* absl_nonnull CreateInfo(
        const char* absl_nonnull file, int line);
    ABSL_ATTRIBUTE_COLD
    ABSL_ATTRIBUTE_NOINLINE static LogMessageData* absl_nonnull CreateWarning(
        const char* absl_nonnull file, int line);
    ABSL_ATTRIBUTE_COLD
    ABSL_ATTRIBUTE_NOINLINE static LogMessageData* absl_nonnull CreateError(
        const char* absl_nonnull file, int line);
    ABSL_ATTRIBUTE_COLD static LogMessageData* absl_nonnull CreateFatal(
        const char* absl_nonnull file, int line,
        const char* absl_nonnull failure_msg);
    ABSL_ATTRIBUTE_COLD static LogMessageData* absl_nonnull CreateQuietlyFatal(
        const char* absl_nonnull file, int line);
    ABSL_ATTRIBUTE_COLD static LogMessageData* absl_nonnull CreateQuietlyFatal(
        const char* absl_nonnull file, int line,
        const char* absl_nonnull failure_msg);

    ABSL_ATTRIBUTE_COLD void Destroy();

    void AtLocation(absl::string_view file, int line);
    void NoPrefix();
    void WithVerbosity(int verbose_level);
    void WithTimestamp(absl::Time timestamp);
    void WithThreadID(absl::LogEntry::tid_t tid);
    void WithMetadataFrom(const absl::LogEntry& entry);
    void WithPerror();
    void ToSinkAlso(absl::LogSink* absl_nonnull sink);
    void ToSinkOnly(absl::LogSink* absl_nonnull sink);

    template <typename T>
    ABSL_ATTRIBUTE_NOINLINE void Stream(T v);
    void StreamNullWCharPtr(const wchar_t* absl_nullable v);
    void StreamSourceLocation(const absl::SourceLocation& loc);

    template <StringType str_type>
    void CopyToEncodedBuffer(absl::string_view str);
    template <StringType str_type>
    void CopyToEncodedBuffer(const char* absl_nonnull str);
    // Keeps std::string data and size access out of callsites.
    template <StringType str_type>
    void CopyToEncodedBuffer(const std::string& str);
    template <StringType str_type>
    void CopyToEncodedBuffer(char ch, size_t num);
    template <StringType str_type>
    void CopyToEncodedBuffer(std::wstring_view str);

    // Copies `field` to the encoded buffer, then appends `str` after it
    // (truncating `str` if necessary to fit).
    template <StringType str_type>
    void CopyToEncodedBufferWithStructuredProtoField(StructuredProtoField field,
                                                     absl::string_view str);

    ABSL_ATTRIBUTE_COLD void Flush();

   private:
    friend class LogMessage;

    LogMessageData(absl::string_view file, int line, absl::LogSeverity severity,
                   absl::Time timestamp, int saved_errno);
    ~LogMessageData() = default;

    // `encoded_remaining()` is the suffix of `encoded_buf_` that has not been
    // filled yet.  If a datum to be encoded does not fit into
    // `encoded_remaining()` and cannot be truncated to fit, the size of
    // `encoded_remaining()` will be zeroed to prevent encoding of any further
    // data.  Note that in this case its `data()` pointer will not point past
    // the end of `encoded_buf_`.
    // The first use of `encoded_remaining()` is our chance to record metadata
    // after any modifications (e.g. by `AtLocation()`) but before any data have
    // been recorded.  We want to record metadata before data so that data are
    // preferentially truncated if we run out of buffer.
    absl::Span<char>& encoded_remaining();

    void InitializeEncodingAndFormat();
    void FinalizeEncodingAndFormat();

    // Returns `true` if the message is fatal or enabled debug-fatal.
    bool IsFatal() const;

    // Records some tombstone-type data in anticipation of `Die`.
    void PrepareToDie();
    void Die();

    void SendToLog();

    // Checks `FLAGS_log_backtrace_at` and appends a backtrace if appropriate.
    void LogBacktraceIfNeeded();

    // `LogEntry` sent to `LogSink`s; contains metadata.
    absl::LogEntry entry_;

    int saved_errno_;

    // true => this was first fatal msg
    bool first_fatal_;
    // true => all failures should be quiet
    bool fail_quietly_;
    // true => PLOG was requested
    bool is_perror_;

    // Extra `LogSink`s to log to, in addition to `global_sinks`.
    std::vector<absl::LogSink* absl_nonnull> extra_sinks_;
    // If true, log to `extra_sinks_` but not to `global_sinks` or hardcoded
    // non-sink targets (e.g. stderr, log files).
    bool extra_sinks_only_;

    std::ostream manipulated_;  // ostream with IO manipulators applied

    // A `logging.proto.Event` proto message is built into `encoded_buf_`.
    std::array<char, kLogMessageBufferSize> encoded_buf_;
    absl::Span<char> encoded_remaining_actual_do_not_use_directly_;

    // A formatted string message is built in `string_buf_`.
    std::array<char, kLogMessageBufferSize> string_buf_;
  };

  ABSL_LOG_INTERNAL_INLINE_IN_OPT explicit LogMessage(
      LogMessageData* absl_nonnull data)
      : data_(data) {}

  // Call `abort()` or similar to perform `LOG(FATAL)` crash.  It is assumed
  // that the caller has already generated and written the trace as appropriate.
  [[noreturn]] static void FailWithoutStackTrace();

  // Similar to `FailWithoutStackTrace()`, but without `abort()`.  Terminates
  // the process with an error exit code.
  [[noreturn]] static void FailQuietly();

 private:
  friend class AsLiteralImpl;
  friend class StringifySink;
  template <StructuredStringType str_type>
  friend class AsStructuredStringTypeImpl;
  template <typename T>
  friend class AsStructuredValueImpl;

  // This streambuf writes directly into the structured logging buffer so that
  // arbitrary types can be encoded as string data (using
  // `operator<<(std::ostream &, ...)` without any extra allocation or copying.
  // Space is reserved before the data to store the length field, which is
  // filled in by `~OstreamView`.
  class OstreamView final : public std::streambuf {
   public:
    explicit OstreamView(LogMessageData& message_data);
    ~OstreamView() override;
    OstreamView(const OstreamView&) = delete;
    OstreamView& operator=(const OstreamView&) = delete;
    std::ostream& stream();

   private:
    LogMessageData& data_;
    absl::Span<char> encoded_remaining_copy_;
    absl::Span<char> message_start_;
    absl::Span<char> string_start_;
  };

  template <StringType str_type>
  ABSL_LOG_INTERNAL_INLINE_IN_OPT void CopyToEncodedBuffer(
      absl::string_view str) {
    data_->CopyToEncodedBuffer<str_type>(str);
  }
  template <StringType str_type>
  ABSL_LOG_INTERNAL_INLINE_IN_OPT void
  CopyToEncodedBufferWithStructuredProtoField(StructuredProtoField field,
                                              absl::string_view str) {
    data_->CopyToEncodedBufferWithStructuredProtoField<str_type>(field, str);
  }

  // We keep the data in a separate struct so that each instance of `LogMessage`
  // uses less stack space.
  LogMessageData* absl_nonnull data_;
};

// Explicitly specializes the generic operator<< for `const wchar_t*`
// arguments.
//
// This method is used instead of a non-template `const wchar_t*` overload,
// as the latter was found to take precedence over the array template
// (`operator<<(const wchar_t(&)[SIZE])`) when handling string literals.
// This specialization ensures the array template now correctly processes
// literals.
template <>
ABSL_LOG_INTERNAL_INLINE_IN_OPT inline LogMessage& LogMessage::operator<< <
    const wchar_t*>(
    const wchar_t* absl_nullable const& v) {
  data_->StreamNullWCharPtr(v);
  return *this;
}

// Helper class so that `AbslStringify()` can modify the LogMessage.
class StringifySink final {
 public:
  explicit StringifySink(LogMessage::LogMessageData& data) : data_(data) {}

  void Append(size_t count, char ch) {
    data_.CopyToEncodedBuffer<LogMessage::StringType::kNotLiteral>(ch, count);
  }

  void Append(absl::string_view v) {
    data_.CopyToEncodedBuffer<LogMessage::StringType::kNotLiteral>(v);
  }

  // For types that implement `AbslStringify` using `absl::Format()`.
  friend void AbslFormatFlush(StringifySink* absl_nonnull sink,
                              absl::string_view v) {
    sink->Append(v);
  }

 private:
  LogMessage::LogMessageData& data_;
};

// Note: the following is declared `ABSL_ATTRIBUTE_NOINLINE`
template <typename T>
void LogMessage::LogMessageData::Stream(T v) {
  // `T` may be `const U&` (from the generic `operator<<`); strip `&` and
  // `const` (preserving `volatile`) so trait and `NullGuard` lookups see `U`.
  using RawT = std::remove_const_t<std::remove_reference_t<T>>;
  if constexpr (absl::HasAbslStringify<RawT>::value) {
    StringifySink sink(*this);
    // Replace with public API.
    AbslStringify(sink, v);
  } else {
    OstreamView view(*this);
    view.stream() << log_internal::NullGuard<RawT>().Guard(v);
  }
}

// We instantiate these specializations in the library's TU to save space in
// other TUs.  Since the template is marked `ABSL_ATTRIBUTE_NOINLINE` we will be
// emitting a function call either way.
// NOLINTBEGIN(runtime/int)
// NOLINTBEGIN(google-runtime-int)
extern template void LogMessage::LogMessageData::Stream(char v);
extern template void LogMessage::LogMessageData::Stream(signed char v);
extern template void LogMessage::LogMessageData::Stream(unsigned char v);
extern template void LogMessage::LogMessageData::Stream(short v);
extern template void LogMessage::LogMessageData::Stream(unsigned short v);
extern template void LogMessage::LogMessageData::Stream(int v);
extern template void LogMessage::LogMessageData::Stream(unsigned int v);
extern template void LogMessage::LogMessageData::Stream(long v);
extern template void LogMessage::LogMessageData::Stream(unsigned long v);
extern template void LogMessage::LogMessageData::Stream(long long v);
extern template void LogMessage::LogMessageData::Stream(unsigned long long v);
extern template void LogMessage::LogMessageData::Stream(void* absl_nullable v);
extern template void LogMessage::LogMessageData::Stream(
    const void* absl_nullable v);
extern template void LogMessage::LogMessageData::Stream(float v);
extern template void LogMessage::LogMessageData::Stream(double v);
extern template void LogMessage::LogMessageData::Stream(bool v);
// NOLINTEND(google-runtime-int)
// NOLINTEND(runtime/int)
extern template void LogMessage::LogMessageData::Stream(
    std::ostream& (*absl_nonnull m)(std::ostream& os));
extern template void LogMessage::LogMessageData::Stream(
    std::ios_base& (*absl_nonnull m)(std::ios_base& os));

extern template void LogMessage::LogMessageData::CopyToEncodedBuffer<
    LogMessage::StringType::kLiteral>(absl::string_view str);
extern template void LogMessage::LogMessageData::CopyToEncodedBuffer<
    LogMessage::StringType::kNotLiteral>(absl::string_view str);
extern template void LogMessage::LogMessageData::CopyToEncodedBuffer<
    LogMessage::StringType::kLiteral>(const char* absl_nonnull str);
extern template void LogMessage::LogMessageData::CopyToEncodedBuffer<
    LogMessage::StringType::kNotLiteral>(const char* absl_nonnull str);
extern template void LogMessage::LogMessageData::CopyToEncodedBuffer<
    LogMessage::StringType::kLiteral>(const std::string& str);
extern template void LogMessage::LogMessageData::CopyToEncodedBuffer<
    LogMessage::StringType::kNotLiteral>(const std::string& str);
extern template void LogMessage::LogMessageData::CopyToEncodedBuffer<
    LogMessage::StringType::kLiteral>(char ch, size_t num);
extern template void LogMessage::LogMessageData::CopyToEncodedBuffer<
    LogMessage::StringType::kNotLiteral>(char ch, size_t num);
extern template void LogMessage::LogMessageData::CopyToEncodedBuffer<
    LogMessage::StringType::kLiteral>(std::wstring_view str);
extern template void LogMessage::LogMessageData::CopyToEncodedBuffer<
    LogMessage::StringType::kNotLiteral>(std::wstring_view str);

// `LogMessageFatal` ensures the process will exit in failure after logging this
// message.
class LogMessageFatal final : public LogMessage {
 public:
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessageFatal(const char* absl_nonnull file,
                                                  int line)
      : LogMessage(file, line, absl::LogSeverity::kFatal) {}
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessageFatal(
      const char* absl_nonnull file, int line,
      const char* absl_nonnull failure_msg)
      : LogMessage(LogMessageData::CreateFatal(file, line, failure_msg)) {}
  [[noreturn]] ~LogMessageFatal();
};

// `LogMessageDebugFatal` ensures the process will exit in failure after logging
// this message. It matches LogMessageFatal but is not [[noreturn]] as it's used
// for DLOG(FATAL) variants.
class LogMessageDebugFatal final : public LogMessage {
 public:
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessageDebugFatal(
      const char* absl_nonnull file, int line)
      : LogMessage(file, line, absl::LogSeverity::kFatal) {}
  ~LogMessageDebugFatal();
};

class LogMessageQuietlyDebugFatal final : public LogMessage {
 public:
  // DLOG(QFATAL) calls this instead of LogMessageQuietlyFatal to make sure the
  // destructor is not [[noreturn]] even if this is always FATAL as this is only
  // invoked when DLOG() is enabled.
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessageQuietlyDebugFatal(
      const char* absl_nonnull file, int line)
      : LogMessage(LogMessageData::CreateQuietlyFatal(file, line)) {}
  ~LogMessageQuietlyDebugFatal();
};

// Used for LOG(QFATAL) to make sure it's properly understood as [[noreturn]].
class LogMessageQuietlyFatal final : public LogMessage {
 public:
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessageQuietlyFatal(
      const char* absl_nonnull file, int line)
      : LogMessage(LogMessageData::CreateQuietlyFatal(file, line)) {}
  ABSL_LOG_INTERNAL_INLINE_IN_OPT LogMessageQuietlyFatal(
      const char* absl_nonnull file, int line,
      const char* absl_nonnull failure_msg)
      : LogMessage(
            LogMessageData::CreateQuietlyFatal(file, line, failure_msg)) {}
  [[noreturn]] ~LogMessageQuietlyFatal();
};

#undef ABSL_LOG_INTERNAL_INLINE_IN_OPT

}  // namespace log_internal
ABSL_NAMESPACE_END
}  // namespace absl

extern "C" ABSL_ATTRIBUTE_WEAK void ABSL_INTERNAL_C_SYMBOL(
    AbslInternalOnFatalLogMessage)(const absl::LogEntry&);

#endif  // ABSL_LOG_INTERNAL_LOG_MESSAGE_H_
