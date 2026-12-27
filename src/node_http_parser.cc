// Copyright Joyent, Inc. and other Node contributors.
//
// Permission is hereby granted, free of charge, to any person obtaining a
// copy of this software and associated documentation files (the
// "Software"), to deal in the Software without restriction, including
// without limitation the rights to use, copy, modify, merge, publish,
// distribute, sublicense, and/or sell copies of the Software, and to permit
// persons to whom the Software is furnished to do so, subject to the
// following conditions:
//
// The above copyright notice and this permission notice shall be included
// in all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
// OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
// MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN
// NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
// DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
// OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE
// USE OR OTHER DEALINGS IN THE SOFTWARE.

#include "node.h"
#include "node_buffer.h"
#include "util.h"

#include "async_wrap-inl.h"
#include "env-inl.h"
#include "llhttp.h"
#include "memory_tracker-inl.h"
#include "node_external_reference.h"
#include "stream_base-inl.h"
#include "v8.h"

#include <algorithm>
#include <cstdlib>  // free()
#include <cstring>  // strdup(), strchr()
#include <memory>
#include <string_view>
#include <vector>

// This is a binding to llhttp (https://github.com/nodejs/llhttp)
// The goal is to decouple sockets from parsing for more javascript-level
// agility. A Buffer is read from a socket and passed to parser.execute().
// The parser then issues callbacks with slices of the data
//     parser.onMessageBegin
//     parser.onPath
//     parser.onBody
//     ...
// No copying is performed when slicing the buffer, only small reference
// allocations.


namespace node {
namespace http_parser {  // NOLINT(build/namespaces)

using v8::Array;
using v8::Boolean;
using v8::Context;
using v8::EscapableHandleScope;
using v8::Eternal;
using v8::Exception;
using v8::Function;
using v8::FunctionCallbackInfo;
using v8::FunctionTemplate;
using v8::HandleScope;
using v8::Int32;
using v8::Integer;
using v8::Isolate;
using v8::Local;
using v8::LocalVector;
using v8::MaybeLocal;
using v8::NewStringType;
using v8::Number;
using v8::Object;
using v8::ObjectTemplate;
using v8::String;
using v8::Uint32;
using v8::Undefined;
using v8::Value;

const uint32_t kOnMessageBegin = 0;
const uint32_t kOnHeaders = 1;
const uint32_t kOnHeadersComplete = 2;
const uint32_t kOnBody = 3;
const uint32_t kOnMessageComplete = 4;
const uint32_t kOnExecute = 5;
const uint32_t kOnTimeout = 6;
// Any more fields than this will be flushed into JS
const size_t kMaxHeaderFieldsCount = 32;
// Maximum size of chunk extensions
const size_t kMaxChunkExtensionsSize = 16384;
const size_t kMaxBufferedBodySize = 64 * 1024;

const uint32_t kLenientNone = 0;
const uint32_t kLenientHeaders = 1 << 0;
const uint32_t kLenientChunkedLength = 1 << 1;
const uint32_t kLenientKeepAlive = 1 << 2;
const uint32_t kLenientTransferEncoding = 1 << 3;
const uint32_t kLenientVersion = 1 << 4;
const uint32_t kLenientDataAfterClose = 1 << 5;
const uint32_t kLenientOptionalLFAfterCR = 1 << 6;
const uint32_t kLenientOptionalCRLFAfterChunk = 1 << 7;
const uint32_t kLenientOptionalCRBeforeLF = 1 << 8;
const uint32_t kLenientSpacesAfterChunkSize = 1 << 9;
const uint32_t kLenientHeaderValueRelaxed = 1 << 10;
const uint32_t kLenientAll =
    kLenientHeaders | kLenientChunkedLength | kLenientKeepAlive |
    kLenientTransferEncoding | kLenientVersion | kLenientDataAfterClose |
    kLenientOptionalLFAfterCR | kLenientOptionalCRLFAfterChunk |
    kLenientOptionalCRBeforeLF | kLenientSpacesAfterChunkSize;

inline bool IsOWS(char c) {
  return c == ' ' || c == '\t';
}

// Names of common header fields. Strings for these are created once, instead of
// for every message. This is a fixed set because names are attacker controlled.
constexpr std::string_view kCommonHeaders[] = {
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

  // Returns an index less than kNotFound that identifies the exact string, or
  // kNotFound.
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

constexpr CommonHeaderTable kCommonHeaderTable;

class BindingData : public BaseObject {
 public:
  BindingData(Realm* realm, Local<Object> obj) : BaseObject(realm, obj) {}

  SET_BINDING_ID(http_parser_binding_data)

  std::vector<char> parser_buffer;
  bool parser_buffer_in_use = false;

  // Joins the body spans of a single read. This is shared by all parsers: a
  // parser only uses it while llhttp is running, and always delivers its
  // contents before running any JS, which could execute another parser.
  std::vector<char> body_buffer;

  Local<String> HeaderName(const char* str, size_t size) {
    size_t index = kCommonHeaderTable.Find(str, size);
    // Other names are not internalized: header names are attacker controlled,
    // so a flood of unique names would grow V8's string table and pay the
    // interning cost on every request with no dedup benefit.
    if (index == CommonHeaderTable::kNotFound)
      return OneByteString(env()->isolate(), str, size);

    Isolate* isolate = env()->isolate();
    Eternal<String>& name = common_headers_[index];
    if (name.IsEmpty()) {
      name.Set(isolate,
               String::NewFromOneByte(isolate,
                                      reinterpret_cast<const uint8_t*>(str),
                                      NewStringType::kInternalized,
                                      static_cast<int>(size))
                   .ToLocalChecked());
    }
    return name.Get(isolate);
  }

  void MemoryInfo(MemoryTracker* tracker) const override {
    tracker->TrackField("parser_buffer", parser_buffer);
    tracker->TrackField("body_buffer", body_buffer);
  }
  SET_SELF_SIZE(BindingData)
  SET_MEMORY_INFO_NAME(BindingData)

 private:
  Eternal<String> common_headers_[CommonHeaderTable::kNotFound];
};

class Parser;

// Storage for strings that have to outlive the input that they were parsed
// from, because the headers are split over multiple reads. That is not common,
// so the slab is only allocated when it is needed.
class StringPtrAllocator {
 public:
  static constexpr size_t kSlabSize = 8192;

  StringPtrAllocator() = default;

  // Allocate memory from the slab. Returns nullptr if full.
  char* TryAllocate(size_t size) {
    used_ = true;
    if (length_ + size > kSlabSize) {
      return nullptr;
    }
    if (!buffer_) buffer_ = std::make_unique_for_overwrite<char[]>(kSlabSize);
    char* ptr = buffer_.get() + length_;
    length_ += size;
    return ptr;
  }

  // Extend the string at ptr in place. Returns false if it is not the last
  // allocation in the slab, or if the slab is full.
  bool TryExtend(const char* ptr, size_t old_size, size_t added_size) {
    if (!Contains(ptr) || ptr + old_size != buffer_.get() + length_ ||
        length_ + added_size > kSlabSize) {
      return false;
    }
    length_ += added_size;
    return true;
  }

  // Check if pointer is within this allocator's buffer.
  bool Contains(const char* ptr) const {
    return buffer_ && ptr >= buffer_.get() && ptr < buffer_.get() + kSlabSize;
  }

  // Whether there was any allocation since the last Reset(). If not, then all
  // StringPtrs that use this allocator point to the input, or to nothing.
  bool used() const { return used_; }

  // Make the whole slab available again. All StringPtrs that use this allocator
  // have to be reset first.
  void Reset() {
    length_ = 0;
    used_ = false;
  }

  // Like Reset(), but also free the slab.
  void Release() {
    Reset();
    buffer_.reset();
  }

  size_t AllocatedSize() const { return buffer_ ? kSlabSize : 0; }

 private:
  std::unique_ptr<char[]> buffer_;
  size_t length_ = 0;
  bool used_ = false;
};

struct StringPtr {
  // Parser limits the size of the headers to this.
  static constexpr size_t kMaxSize = UINT32_MAX;

  StringPtr() = default;
  ~StringPtr() { Reset(); }

  StringPtr(const StringPtr&) = delete;
  StringPtr& operator=(const StringPtr&) = delete;

  // If str_ does not point to owned storage yet, this function makes it do
  // so. This is called at the end of each http_parser_execute() so as not
  // to leak references. See issue #2438 and test-http-parser-bad-ref.js.
  void Save(StringPtrAllocator* allocator) {
    if (str_ == nullptr || capacity_ != 0 ||
        (allocator != nullptr && allocator->Contains(str_))) {
      return;
    }
    // Try allocator first, fall back to heap
    if (allocator != nullptr) {
      char* ptr = allocator->TryAllocate(size_);
      if (ptr != nullptr) {
        memcpy(ptr, str_, size_);
        str_ = ptr;
        return;
      }
    }
    MoveToHeap(size_);
  }

  void Reset() {
    if (capacity_ != 0) {
      delete[] str_;
      capacity_ = 0;
    }
    str_ = nullptr;
    size_ = 0;
  }

  // Size of the owned heap allocation, if any.
  size_t HeapSize() const { return capacity_; }

  void Update(const char* str, size_t size, StringPtrAllocator* allocator) {
    const size_t new_size = size_ + size;
    CHECK_LE(new_size, kMaxSize);
    if (str_ == nullptr) {
      str_ = str;
    } else if (capacity_ != 0 ||
               (allocator != nullptr && allocator->Contains(str_)) ||
               str_ + size_ != str) {
      // Non-consecutive input, make a copy
      if (capacity_ != 0) {
        // Grow geometrically, so that strings that arrive in many small
        // fragments are not copied each time.
        if (new_size > capacity_) {
          MoveToHeap(std::max(new_size, size_t{capacity_} * 2));
        }
      } else if (allocator == nullptr ||
                 !allocator->TryExtend(str_, size_, size)) {
        // Try allocator first, fall back to heap
        char* new_str =
            allocator != nullptr ? allocator->TryAllocate(new_size) : nullptr;
        if (new_str != nullptr) {
          memcpy(new_str, str_, size_);
          str_ = new_str;
        } else {
          MoveToHeap(new_size);
        }
      }
      // str_ points to the slab or the heap now, with enough space.
      memcpy(const_cast<char*>(str_) + size_, str, size);
    }
    size_ = static_cast<uint32_t>(new_size);
  }

  Local<String> ToString(Environment* env) const {
    if (size_ != 0)
      return OneByteString(env->isolate(), str_, size_);
    else
      return String::Empty(env->isolate());
  }

  // Strip trailing OWS (SPC or HTAB) from string.
  Local<String> ToTrimmedString(Environment* env) {
    while (size_ > 0 && IsOWS(str_[size_ - 1])) {
      size_--;
    }
    return ToString(env);
  }

  const char* str_ = nullptr;
  uint32_t size_ = 0;
  // Size of the allocation if str_ is owned heap memory, zero otherwise.
  uint32_t capacity_ = 0;

 private:
  // Copy the string to a new heap allocation.
  void MoveToHeap(size_t capacity) {
    capacity = std::clamp<size_t>(capacity, 1, kMaxSize);
    CHECK_LE(size_, capacity);
    char* s = new char[capacity];
    memcpy(s, str_, size_);
    if (capacity_ != 0) delete[] str_;
    str_ = s;
    capacity_ = static_cast<uint32_t>(capacity);
  }
};

// There are many of these in each parser.
static_assert(sizeof(StringPtr) <= 16);

// Intrusive doubly-linked list node, linked to itself when not in a list.
struct ParserListNode {
  ParserListNode* prev = this;
  ParserListNode* next = this;

  ParserListNode() = default;
  ~ParserListNode() { Remove(); }

  ParserListNode(const ParserListNode&) = delete;
  ParserListNode& operator=(const ParserListNode&) = delete;

  void Remove() {
    prev->next = next;
    next->prev = prev;
    prev = this;
    next = this;
  }
};

class ConnectionsList : public BaseObject {
 public:
  static void New(const FunctionCallbackInfo<Value>& args);

  static void All(const FunctionCallbackInfo<Value>& args);

  static void Idle(const FunctionCallbackInfo<Value>& args);

  static void Active(const FunctionCallbackInfo<Value>& args);

  static void Expired(const FunctionCallbackInfo<Value>& args);

  inline void Push(Parser* parser);

  inline void Pop(Parser* parser);

  inline void PushActive(Parser* parser);

  inline void PopActive(Parser* parser);

  SET_NO_MEMORY_INFO()
  SET_MEMORY_INFO_NAME(ConnectionsList)
  SET_SELF_SIZE(ConnectionsList)

 private:
  ConnectionsList(Environment* env, Local<Object> object)
      : BaseObject(env, object) {
    MakeWeak();
  }

  // active_connections_ is ordered by last_message_start_, as parsers are
  // appended right after it is assigned from the monotonic uv_hrtime().
  ParserListNode all_connections_;
  ParserListNode active_connections_;
};

class Parser : public AsyncWrap, public StreamListener {
  friend class ConnectionsList;

 public:
  Parser(BindingData* binding_data, Local<Object> wrap)
      : AsyncWrap(binding_data->env(), wrap),
        binding_data_(binding_data) {}

  enum InternalFields {
    kOnHeadersCompleteCallback = AsyncWrap::kInternalFieldCount,
    kOnBodyCallback,
    kOnMessageCompleteCallback,
    kInternalFieldCount
  };

  void MemoryInfo(MemoryTracker* tracker) const override {
    size_t strings_size = allocator_.AllocatedSize() + url_.HeapSize() +
                          status_message_.HeapSize();
    for (const StringPtr& field : fields_) strings_size += field.HeapSize();
    for (const StringPtr& value : values_) strings_size += value.HeapSize();
    tracker->TrackFieldWithSize("strings", strings_size);
  }
  SET_MEMORY_INFO_NAME(Parser)
  SET_SELF_SIZE(Parser)

  // AsyncWrap only reports true once its constructor has run the init() hook,
  // but parsers do that in Initialize(). There is no JS running during the
  // construction of a parser, so it can always be included in heap snapshots.
  bool IsDoneInitializing() const override { return true; }

  int on_message_begin() {
    ResetStrings();
    headers_completed_ = false;
    chunk_extensions_nread_ = 0;
    received_data_ = true;
    last_message_start_ = uv_hrtime();

    if (connectionsList_ != nullptr) {
      connectionsList_->PushActive(this);
    }

    Local<Value> cb = object()->Get(env()->context(), kOnMessageBegin)
                              .ToLocalChecked();
    if (cb->IsFunction()) {
      InternalCallbackScope callback_scope(
        this, InternalCallbackScope::kSkipTaskQueues);

      MaybeLocal<Value> r = cb.As<Function>()->Call(
        env()->context(), object(), 0, nullptr);

      if (r.IsEmpty()) callback_scope.MarkAsFailed();
    }

    return 0;
  }

  int on_url(const char* at, size_t length) {
    int rv = TrackHeader(length);
    if (rv != 0) {
      return rv;
    }

    url_.Update(at, length, &allocator_);
    return 0;
  }


  int on_status(const char* at, size_t length) {
    int rv = TrackHeader(length);
    if (rv != 0) {
      return rv;
    }

    status_message_.Update(at, length, &allocator_);
    return 0;
  }


  int on_header_field(const char* at, size_t length) {
    int rv = TrackHeader(length);
    if (rv != 0) {
      return rv;
    }

    if (num_fields_ == num_values_) {
      // start of new field name
      rv = TrackHeaderPair();
      if (rv != 0) {
        return rv;
      }

      num_fields_++;
      if (num_fields_ == kMaxHeaderFieldsCount) {
        // Ran out of space - flush to javascript land. If these are trailers,
        // then the body has to be delivered first, see body_buffer.
        if (!FlushBody()) {
          llhttp_set_error_reason(&parser_, "HPE_JS_EXCEPTION:JS Exception");
          return HPE_USER;
        }
        if (is_being_freed_) return 0;
        Flush();
        ResetHeaders();
        if (is_being_freed_) return 0;
        num_fields_ = 1;
      }
      fields_[num_fields_ - 1].Reset();
    }

    CHECK_LT(num_fields_, kMaxHeaderFieldsCount);
    CHECK_EQ(num_fields_, num_values_ + 1);

    fields_[num_fields_ - 1].Update(at, length, &allocator_);

    return 0;
  }


  int on_header_value(const char* at, size_t length) {
    int rv = TrackHeader(length);
    if (rv != 0) {
      return rv;
    }

    if (num_values_ != num_fields_) {
      // start of new header value
      num_values_++;
      values_[num_values_ - 1].Reset();
    }

    CHECK_LT(num_values_, arraysize(values_));
    CHECK_EQ(num_values_, num_fields_);

    values_[num_values_ - 1].Update(at, length, &allocator_);

    return 0;
  }


  int on_headers_complete() {
    headers_completed_ = true;
    header_nread_ = 0;

    // Arguments for the on-headers-complete javascript callback. This
    // list needs to be kept in sync with the actual argument list for
    // `parserOnHeadersComplete` in lib/_http_common.js.
    enum on_headers_complete_arg_index {
      A_VERSION_MAJOR = 0,
      A_VERSION_MINOR,
      A_HEADERS,
      A_METHOD,
      A_URL,
      A_STATUS_CODE,
      A_STATUS_MESSAGE,
      A_UPGRADE,
      A_SHOULD_KEEP_ALIVE,
      A_MAX
    };

    Local<Value> argv[A_MAX];
    Local<Value> cb =
        CachedCallback(kOnHeadersComplete, kOnHeadersCompleteCallback);

    if (!cb->IsFunction())
      return 0;

    Local<Value> undefined = Undefined(env()->isolate());
    for (size_t i = 0; i < arraysize(argv); i++)
      argv[i] = undefined;

    if (have_flushed_) {
      // Slow case, flush remaining headers.
      Flush();
    } else {
      // Fast case, pass headers and URL to JS land.
      argv[A_HEADERS] = CreateHeaders();
      if (parser_.type == HTTP_REQUEST)
        argv[A_URL] = url_.ToString(env());
    }

    header_pairs_ = 0;

    // METHOD
    if (parser_.type == HTTP_REQUEST) {
      argv[A_METHOD] =
          Uint32::NewFromUnsigned(env()->isolate(), parser_.method);
    }

    // STATUS
    if (parser_.type == HTTP_RESPONSE) {
      argv[A_STATUS_CODE] =
          Integer::New(env()->isolate(), parser_.status_code);
      argv[A_STATUS_MESSAGE] = status_message_.ToString(env());
    }

    // All strings were passed to JS. Clear them, so that Save() does not copy
    // them.
    ResetStrings();

    // VERSION
    argv[A_VERSION_MAJOR] = Integer::New(env()->isolate(), parser_.http_major);
    argv[A_VERSION_MINOR] = Integer::New(env()->isolate(), parser_.http_minor);

    bool should_keep_alive;
    should_keep_alive = llhttp_should_keep_alive(&parser_);

    argv[A_SHOULD_KEEP_ALIVE] =
        Boolean::New(env()->isolate(), should_keep_alive);

    argv[A_UPGRADE] = Boolean::New(env()->isolate(), parser_.upgrade);

    MaybeLocal<Value> head_response;
    {
      InternalCallbackScope callback_scope(
          this, InternalCallbackScope::kSkipTaskQueues);
      head_response = cb.As<Function>()->Call(
          env()->context(), object(), arraysize(argv), argv);
      if (head_response.IsEmpty()) callback_scope.MarkAsFailed();
    }

    int64_t val;

    if (head_response.IsEmpty() || !head_response.ToLocalChecked()
                                        ->IntegerValue(env()->context())
                                        .To(&val)) {
      got_exception_ = true;
      return -1;
    }

    return static_cast<int>(val);
  }

  int on_body(const char* at, size_t length) {
    if (length == 0)
      return 0;

    if (pending_body_len_ + length > kMaxBufferedBodySize && !FlushBody()) {
      llhttp_set_error_reason(&parser_, "HPE_JS_EXCEPTION:JS Exception");
      return HPE_USER;
    }

    if (pending_body_len_ == 0) {
      pending_body_ = at;
    } else {
      if (body_buffer_ == nullptr) {
        std::vector<char>& buffer = binding_data_->body_buffer;
        if (buffer.empty()) buffer.resize(kMaxBufferedBodySize);
        body_buffer_ = buffer.data();
        memcpy(body_buffer_, pending_body_, pending_body_len_);
        pending_body_ = body_buffer_;
      }
      if (length == 1) {
        // Avoid the call for tiny chunks.
        body_buffer_[pending_body_len_] = *at;
      } else {
        memcpy(body_buffer_ + pending_body_len_, at, length);
      }
    }
    pending_body_len_ += length;

    return 0;
  }

  bool FlushBody() {
    if (pending_body_len_ == 0) return true;

    const char* data = pending_body_;
    size_t length = pending_body_len_;
    pending_body_ = nullptr;
    pending_body_len_ = 0;
    body_buffer_ = nullptr;

    if (got_exception_) return true;

    Environment* env = this->env();
    HandleScope handle_scope(env->isolate());

    Local<Value> cb = CachedCallback(kOnBody, kOnBodyCallback);
    if (!cb->IsFunction()) return true;

    Local<Value> buffer = Buffer::Copy(env, data, length).ToLocalChecked();

    if (MakeCallback(cb.As<Function>(), 1, &buffer).IsEmpty()) {
      got_exception_ = true;
      return false;
    }

    return true;
  }

  int on_message_complete() {
    HandleScope scope(env()->isolate());

    if (!FlushBody()) return -1;
    if (is_being_freed_) return 0;

    if (connectionsList_ != nullptr) {
      connectionsList_->PopActive(this);
    }

    last_message_start_ = 0;

    if (num_fields_) {
      Flush();  // Flush trailing HTTP headers.
      ResetStrings();
      if (is_being_freed_) return 0;
    }

    header_pairs_ = 0;

    Local<Value> cb =
        CachedCallback(kOnMessageComplete, kOnMessageCompleteCallback);

    if (!cb->IsFunction())
      return 0;

    MaybeLocal<Value> r;
    {
      InternalCallbackScope callback_scope(
          this, InternalCallbackScope::kSkipTaskQueues);
      r = cb.As<Function>()->Call(env()->context(), object(), 0, nullptr);
      if (r.IsEmpty()) callback_scope.MarkAsFailed();
    }

    if (r.IsEmpty()) {
      got_exception_ = true;
      return -1;
    }

    return 0;
  }

  int on_chunk_extension(const char* at, size_t length) {
    chunk_extensions_nread_ += length;

    if (chunk_extensions_nread_ > kMaxChunkExtensionsSize) {
      llhttp_set_error_reason(&parser_,
          "HPE_CHUNK_EXTENSIONS_OVERFLOW:Chunk extensions overflow");
      return HPE_USER;
    }

    return 0;
  }

  // Reset nread for the next chunk and also reset the extensions counter
  int on_chunk_header() {
    header_nread_ = 0;
    chunk_extensions_nread_ = 0;
    return 0;
  }


  // Reset nread for the next chunk
  int on_chunk_complete() {
    header_nread_ = 0;
    return 0;
  }

  static void New(const FunctionCallbackInfo<Value>& args) {
    BindingData* binding_data = Realm::GetBindingData<BindingData>(args);
    new Parser(binding_data, args.This());
  }

  // TODO(@anonrig): Add V8 Fast API
  static void Close(const FunctionCallbackInfo<Value>& args) {
    Parser* parser;
    ASSIGN_OR_RETURN_UNWRAP(&parser, args.This());

    delete parser;
  }

  // TODO(@anonrig): Add V8 Fast API
  static void Free(const FunctionCallbackInfo<Value>& args) {
    Parser* parser;
    ASSIGN_OR_RETURN_UNWRAP(&parser, args.This());

    // Since the Parser destructor isn't going to run the destroy() callbacks
    // it needs to be triggered manually.
    parser->EmitTraceEventDestroy();
    parser->EmitDestroy();
    parser->ClearCachedCallbacks();
    // Do not retain memory while the parser is idle in the pool.
    parser->ResetStrings();
    parser->allocator_.Release();
  }

  // TODO(@anonrig): Add V8 Fast API
  static void Remove(const FunctionCallbackInfo<Value>& args) {
    Parser* parser;
    ASSIGN_OR_RETURN_UNWRAP(&parser, args.This());

    parser->is_being_freed_ = true;

    if (parser->connectionsList_ != nullptr) {
      parser->connectionsList_->Pop(parser);
      parser->connectionsList_->PopActive(parser);
    }
  }

  // Clear the header strings. If strings were copied, then this has to be
  // called before num_fields_ and num_values_ are lowered, so that the entries
  // after those never own memory or point to the slab.
  void ResetHeaders() {
    if (allocator_.used()) {
      for (size_t i = 0; i < num_fields_; i++) fields_[i].Reset();
      for (size_t i = 0; i < num_values_; i++) values_[i].Reset();
    }
    num_fields_ = 0;
    num_values_ = 0;
  }

  // Clear all strings. This can run in a parser callback, with llhttp on the
  // stack.
  void ResetStrings() {
    ResetHeaders();
    url_.Reset();
    status_message_.Reset();
    allocator_.Reset();
  }

  void Save() {
    url_.Save(&allocator_);
    status_message_.Save(&allocator_);

    for (size_t i = 0; i < num_fields_; i++) {
      fields_[i].Save(&allocator_);
    }

    for (size_t i = 0; i < num_values_; i++) {
      values_[i].Save(&allocator_);
    }
  }

  // var bytesParsed = parser->execute(buffer);
  static void Execute(const FunctionCallbackInfo<Value>& args) {
    Parser* parser;
    ASSIGN_OR_RETURN_UNWRAP(&parser, args.This());

    ArrayBufferViewContents<char> buffer(args[0]);

    Local<Value> ret = parser->Execute(buffer.data(), buffer.length());

    if (!ret.IsEmpty())
      args.GetReturnValue().Set(ret);
  }


  static void Finish(const FunctionCallbackInfo<Value>& args) {
    Parser* parser;
    ASSIGN_OR_RETURN_UNWRAP(&parser, args.This());

    Local<Value> ret = parser->Execute(nullptr, 0);

    if (!ret.IsEmpty())
      args.GetReturnValue().Set(ret);
  }


  static void Initialize(const FunctionCallbackInfo<Value>& args) {
    Environment* env = Environment::GetCurrent(args);

    uint64_t max_http_header_size = 0;
    uint32_t lenient_flags = kLenientNone;
    uint32_t max_header_pairs = 0;
    ConnectionsList* connectionsList = nullptr;

    CHECK(args[0]->IsInt32());
    CHECK(args[1]->IsObject());

    if (args.Length() > 2) {
      CHECK(args[2]->IsNumber());
      max_http_header_size =
          static_cast<uint64_t>(args[2].As<Number>()->Value());
    }
    if (max_http_header_size == 0) {
      max_http_header_size = env->options()->max_http_header_size;
    }

    if (args.Length() > 3) {
      CHECK(args[3]->IsInt32());
      lenient_flags = args[3].As<Int32>()->Value();
    }

    if (args.Length() > 4 && !args[4]->IsNullOrUndefined()) {
      CHECK(args[4]->IsObject());
      ASSIGN_OR_RETURN_UNWRAP(&connectionsList, args[4]);
    }

    // Non-positive values mean no limit.
    if (args.Length() > 5 && !args[5]->IsUndefined()) {
      CHECK(args[5]->IsInt32());
      max_header_pairs = std::max(args[5].As<Int32>()->Value(), 0);
    }

    llhttp_type_t type =
        static_cast<llhttp_type_t>(args[0].As<Int32>()->Value());

    CHECK(type == HTTP_REQUEST || type == HTTP_RESPONSE);
    Parser* parser;
    ASSIGN_OR_RETURN_UNWRAP(&parser, args.This());
    // Should always be called from the same context.
    CHECK_EQ(env, parser->env());

    AsyncWrap::ProviderType provider =
        (type == HTTP_REQUEST ?
            AsyncWrap::PROVIDER_HTTPINCOMINGMESSAGE
            : AsyncWrap::PROVIDER_HTTPCLIENTREQUEST);

    parser->set_provider_type(provider);
    parser->AsyncReset(args[1].As<Object>());
    parser->Init(type, max_http_header_size, lenient_flags, max_header_pairs);

    if (connectionsList != nullptr) {
      parser->connectionsList_ = connectionsList;
      parser->received_data_ = false;

      // This protects from a DoS attack where an attacker establishes
      // the connection without sending any data on applications where
      // server.timeout is left to the default value of zero.
      parser->last_message_start_ = uv_hrtime();

      parser->connectionsList_->Push(parser);
      parser->connectionsList_->PushActive(parser);
    } else {
      parser->connectionsList_ = nullptr;
    }
  }

  // TODO(@anonrig): Add V8 Fast API
  template <bool should_pause>
  static void Pause(const FunctionCallbackInfo<Value>& args) {
    Environment* env = Environment::GetCurrent(args);
    Parser* parser;
    ASSIGN_OR_RETURN_UNWRAP(&parser, args.This());
    // Should always be called from the same context.
    CHECK_EQ(env, parser->env());

    if constexpr (should_pause) {
      llhttp_pause(&parser->parser_);
    } else {
      llhttp_resume(&parser->parser_);
    }
  }

  // TODO(@anonrig): Add V8 Fast API
  static void Consume(const FunctionCallbackInfo<Value>& args) {
    Parser* parser;
    ASSIGN_OR_RETURN_UNWRAP(&parser, args.This());
    CHECK(args[0]->IsObject());
    StreamBase* stream = StreamBase::FromObject(args[0].As<Object>());
    CHECK_NOT_NULL(stream);
    stream->PushStreamListener(parser);
  }

  // TODO(@anonrig): Add V8 Fast API
  static void Unconsume(const FunctionCallbackInfo<Value>& args) {
    Parser* parser;
    ASSIGN_OR_RETURN_UNWRAP(&parser, args.This());

    // Already unconsumed
    if (parser->stream_ == nullptr)
      return;

    parser->stream_->RemoveStreamListener(parser);
  }

  // llhttp treats a request as an upgrade based on its headers alone, stops
  // parsing once that message is complete and leaves the rest of the stream to
  // the new protocol. A server may ignore the Upgrade header field and keep
  // using HTTP/1.1 on the connection (RFC 9110, Section 7.8). Clearing the flag
  // makes llhttp parse the message and whatever follows it as ordinary HTTP.
  // To be called from the on_headers_complete callback, which runs before
  // llhttp acts on the flag.
  static void IgnoreUpgrade(const FunctionCallbackInfo<Value>& args) {
    Parser* parser;
    ASSIGN_OR_RETURN_UNWRAP(&parser, args.This());

    parser->parser_.upgrade = 0;
  }

  static void GetCurrentBuffer(const FunctionCallbackInfo<Value>& args) {
    Parser* parser;
    ASSIGN_OR_RETURN_UNWRAP(&parser, args.This());

    Local<Object> ret;
    if (Buffer::Copy(
        parser->env(),
        parser->current_buffer_data_,
        parser->current_buffer_len_).ToLocal(&ret)) {
      args.GetReturnValue().Set(ret);
    }
  }

 protected:
  static const size_t kAllocBufferSize = 64 * 1024;

  uv_buf_t OnStreamAlloc(size_t suggested_size) override {
    // For most types of streams, OnStreamRead will be immediately after
    // OnStreamAlloc, and will consume all data, so using a static buffer for
    // reading is more efficient. For other streams, just use Malloc() directly.
    if (binding_data_->parser_buffer_in_use)
      return uv_buf_init(Malloc(suggested_size), suggested_size);
    binding_data_->parser_buffer_in_use = true;

    if (binding_data_->parser_buffer.empty())
      binding_data_->parser_buffer.resize(kAllocBufferSize);

    return uv_buf_init(binding_data_->parser_buffer.data(), kAllocBufferSize);
  }


  void OnStreamRead(ssize_t nread, const uv_buf_t& buf) override {
    HandleScope scope(env()->isolate());
    // Once we’re done here, either indicate that the HTTP parser buffer
    // is free for re-use, or free() the data if it didn’t come from there
    // in the first place.
    auto on_scope_leave = OnScopeLeave([&]() {
      if (buf.base == binding_data_->parser_buffer.data())
        binding_data_->parser_buffer_in_use = false;
      else
        free(buf.base);
    });

    if (nread < 0) {
      PassReadErrorToPreviousListener(nread);
      return;
    }

    // Ignore, empty reads have special meaning in http parser
    if (nread == 0)
      return;

    Local<Value> ret = Execute(buf.base, nread);

    // Exception
    if (ret.IsEmpty())
      return;

    Local<Value> cb =
        object()->Get(env()->context(), kOnExecute).ToLocalChecked();

    if (!cb->IsFunction())
      return;

    // Hooks for GetCurrentBuffer
    const char* const outer_data = current_buffer_data_;
    const size_t outer_len = current_buffer_len_;
    current_buffer_len_ = nread;
    current_buffer_data_ = buf.base;

    MakeCallback(cb.As<Function>(), 1, &ret);

    current_buffer_len_ = outer_len;
    current_buffer_data_ = outer_data;
  }


  Local<Value> Execute(const char* data, size_t len) {
    EscapableHandleScope scope(env()->isolate());

    // llhttp is not reentrant: it keeps its position in the input in
    // parser_ and only updates it when llhttp_execute() returns. A callback
    // can run JS that gets here again, for example by pushing data into the
    // socket synchronously. lib/ defers that data, so a nested call with data
    // is a bug: do not run llhttp on top of itself, fail the outer call
    // instead. A nested finish() comes from tearing down the connection in a
    // callback, and the parser is freed right after it, so just skip it.
    if (executing_) {
      if (data != nullptr) reentered_ = true;
      return scope.Escape(Integer::New(env()->isolate(), 0));
    }

    // The callback that reports the result of a consumed read can also get
    // here, outside of llhttp. Restore the caller's buffer afterwards.
    const char* const outer_data = current_buffer_data_;
    const size_t outer_len = current_buffer_len_;
    current_buffer_len_ = len;
    current_buffer_data_ = data;
    got_exception_ = false;

    llhttp_errno_t err;

    executing_ = true;
    if (data == nullptr) {
      err = llhttp_finish(&parser_);
    } else {
      err = llhttp_execute(&parser_, data, len);
      Save();
    }
    executing_ = false;

    if (reentered_) {
      reentered_ = false;
      if (err == HPE_OK || err == HPE_PAUSED || err == HPE_PAUSED_UPGRADE) {
        err = HPE_USER;
        parser_.error = err;
        parser_.error_pos = data + len;
        llhttp_set_error_reason(
            &parser_, "HPE_REENTRANT_EXECUTE:Parser was executed re-entrantly");
      }
    }

    // Deliver buffered body spans while `data` is still alive.
    FlushBody();

    // Calculate bytes read and resume after Upgrade/CONNECT pause
    size_t nread = len;
    if (err != HPE_OK) {
      nread = llhttp_get_error_pos(&parser_) - data;

      // This isn't a real pause, just a way to stop parsing early.
      if (err == HPE_PAUSED_UPGRADE) {
        err = HPE_OK;
        llhttp_resume_after_upgrade(&parser_);
      }
    }

    // Apply pending pause
    if (pending_pause_) {
      pending_pause_ = false;
      llhttp_pause(&parser_);
    }

    current_buffer_len_ = outer_len;
    current_buffer_data_ = outer_data;

    // If there was an exception in one of the callbacks
    if (got_exception_)
      return scope.Escape(Local<Value>());

    Local<Integer> nread_obj = Integer::New(env()->isolate(), nread);

    // If there was a parse error in one of the callbacks
    // TODO(bnoordhuis) What if there is an error on EOF?
    if (!parser_.upgrade && err != HPE_OK) {
      Local<Value> e = Exception::Error(env()->parse_error_string());
      Local<Object> obj = e->ToObject(env()->isolate()->GetCurrentContext())
        .ToLocalChecked();
      // CreateDataProperty, not Set: Set would run setters for these names
      // found on the prototype chain, while handling a parse error caused
      // by the remote peer, and Check() would abort if one threw.
      obj->CreateDataProperty(
             env()->context(), env()->bytes_parsed_string(), nread_obj)
          .Check();
      const char* errno_reason = llhttp_get_error_reason(&parser_);

      Local<String> code;
      Local<String> reason;
      if (err == HPE_USER) {
        const char* colon = strchr(errno_reason, ':');
        CHECK_NOT_NULL(colon);
        code = OneByteString(env()->isolate(),
                             errno_reason,
                             static_cast<int>(colon - errno_reason));
        reason = OneByteString(env()->isolate(), colon + 1);
      } else {
        code = OneByteString(env()->isolate(), llhttp_errno_name(err));
        reason = OneByteString(env()->isolate(), errno_reason);
      }

      obj->CreateDataProperty(env()->context(), env()->code_string(), code)
          .Check();
      obj->CreateDataProperty(env()->context(), env()->reason_string(), reason)
          .Check();
      return scope.Escape(e);
    }

    // No return value is needed for `Finish()`
    if (data == nullptr) {
      return scope.Escape(Local<Value>());
    }
    return scope.Escape(nread_obj);
  }

  Local<Array> CreateHeaders() {
    // There could be extra entries but the max size should be fixed
    Local<Value> headers_v[kMaxHeaderFieldsCount * 2];

    for (size_t i = 0; i < num_values_; ++i) {
      headers_v[i * 2] =
          binding_data_->HeaderName(fields_[i].str_, fields_[i].size_);
      headers_v[i * 2 + 1] = values_[i].ToTrimmedString(env());
    }

    return Array::New(env()->isolate(), headers_v, num_values_ * 2);
  }


  // spill headers and request path to JS land
  void Flush() {
    HandleScope scope(env()->isolate());

    Local<Object> obj = object();
    Local<Value> cb = obj->Get(env()->context(), kOnHeaders).ToLocalChecked();

    if (!cb->IsFunction())
      return;

    Local<Value> argv[2] = {
      CreateHeaders(),
      url_.ToString(env())
    };

    MaybeLocal<Value> r = MakeCallback(cb.As<Function>(),
                                       arraysize(argv),
                                       argv);

    if (r.IsEmpty())
      got_exception_ = true;

    url_.Reset();
    have_flushed_ = true;
  }

  void ClearCachedCallbacks() {
    if (cached_callbacks_ == 0) return;
    // Writing internal fields is relatively slow, only clear those in use.
    Local<Object> obj = object();
    Local<Value> undefined = Undefined(env()->isolate());
    for (int field = kOnHeadersCompleteCallback; field < kInternalFieldCount;
         field++) {
      if (cached_callbacks_ & (1 << field))
        obj->SetInternalField(field, undefined);
    }
    cached_callbacks_ = 0;
  }

  // Keep cached callbacks on the JS object so they do not keep the parser
  // alive when a callback closes over it.
  Local<Value> CachedCallback(uint32_t index, int field) {
    Local<Object> obj = object();
    Local<Value> cb = obj->GetInternalField(field).As<Value>();
    if (cb->IsFunction()) return cb;

    cb = obj->Get(env()->context(), index).ToLocalChecked();
    if (cb->IsFunction()) {
      obj->SetInternalField(field, cb);
      cached_callbacks_ |= 1 << field;
    }
    return cb;
  }

  void Init(llhttp_type_t type,
            uint64_t max_http_header_size,
            uint32_t lenient_flags,
            uint32_t max_header_pairs) {
    llhttp_init(&parser_, type, &settings);

    ClearCachedCallbacks();

    if (lenient_flags & kLenientHeaders) {
      llhttp_set_lenient_headers(&parser_, 1);
    }
    if (lenient_flags & kLenientChunkedLength) {
      llhttp_set_lenient_chunked_length(&parser_, 1);
    }
    if (lenient_flags & kLenientKeepAlive) {
      llhttp_set_lenient_keep_alive(&parser_, 1);
    }
    if (lenient_flags & kLenientTransferEncoding) {
      llhttp_set_lenient_transfer_encoding(&parser_, 1);
    }
    if (lenient_flags & kLenientVersion) {
      llhttp_set_lenient_version(&parser_, 1);
    }
    if (lenient_flags & kLenientDataAfterClose) {
      llhttp_set_lenient_data_after_close(&parser_, 1);
    }
    if (lenient_flags & kLenientOptionalLFAfterCR) {
      llhttp_set_lenient_optional_lf_after_cr(&parser_, 1);
    }
    if (lenient_flags & kLenientOptionalCRLFAfterChunk) {
      llhttp_set_lenient_optional_crlf_after_chunk(&parser_, 1);
    }
    if (lenient_flags & kLenientOptionalCRBeforeLF) {
      llhttp_set_lenient_optional_cr_before_lf(&parser_, 1);
    }
    if (lenient_flags & kLenientSpacesAfterChunkSize) {
      llhttp_set_lenient_spaces_after_chunk_size(&parser_, 1);
    }
#if LLHTTP_VERSION_MAJOR * 1000 + LLHTTP_VERSION_MINOR >= 9004
    if (lenient_flags & kLenientHeaderValueRelaxed) {
      llhttp_set_lenient_header_value_relaxed(&parser_, 1);
    }
#endif

    header_nread_ = 0;
    ResetStrings();
    have_flushed_ = false;
    got_exception_ = false;
    is_being_freed_ = false;
    headers_completed_ = false;
    max_http_header_size_ = static_cast<uint32_t>(
        std::min<uint64_t>(max_http_header_size, StringPtr::kMaxSize));
    header_pairs_ = 0;
    max_header_pairs_ = max_header_pairs;
  }

  int TrackHeader(size_t len) {
    header_nread_ += len;
    if (header_nread_ >= max_http_header_size_) {
      llhttp_set_error_reason(&parser_, "HPE_HEADER_OVERFLOW:Header overflow");
      return HPE_USER;
    }
    return 0;
  }

  int TrackHeaderPair() {
    header_pairs_ += 2;

    if (max_header_pairs_ > 0 && header_pairs_ > max_header_pairs_) {
      llhttp_set_error_reason(&parser_, "HPE_HEADER_OVERFLOW:Header overflow");
      return HPE_USER;
    }

    return 0;
  }

  int MaybePause() {
    if (!pending_pause_) {
      return 0;
    }

    pending_pause_ = false;
    llhttp_set_error_reason(&parser_, "Paused in callback");
    return HPE_PAUSED;
  }


  bool IsNotIndicativeOfMemoryLeakAtExit() const override {
    // HTTP parsers are able to emit events without any GC root referring
    // to them, because they receive events directly from the underlying
    // libuv resource.
    return true;
  }

  // There is a parser for every connection. These are ordered by size to avoid
  // padding.
  llhttp_t parser_;

  bool have_flushed_ : 1 = false;
  bool got_exception_ : 1 = false;
  bool is_being_freed_ : 1 = false;
  bool headers_completed_ : 1 = false;
  bool pending_pause_ : 1 = false;
  bool executing_ : 1 = false;
  bool reentered_ : 1 = false;
  bool received_data_ : 1 = false;
  // Bit set of the internal fields that hold a cached callback.
  uint8_t cached_callbacks_ = 0;
  static_assert(kInternalFieldCount <= 8);
  uint8_t num_fields_ = 0;
  uint8_t num_values_ = 0;
  static_assert(kMaxHeaderFieldsCount <= UINT8_MAX);
  uint32_t header_pairs_ = 0;
  uint32_t max_header_pairs_ = 0;
  uint32_t max_http_header_size_ = 0;

  size_t current_buffer_len_ = 0;
  const char* current_buffer_data_ = nullptr;
  const char* pending_body_ = nullptr;
  size_t pending_body_len_ = 0;
  // The shared body_buffer, while pending_body_ points to it.
  char* body_buffer_ = nullptr;
  uint64_t header_nread_ = 0;
  uint64_t chunk_extensions_nread_ = 0;
  uint64_t last_message_start_ = 0;
  ConnectionsList* connectionsList_ = nullptr;
  ParserListNode all_node_;
  ParserListNode active_node_;
  BaseObjectPtr<BindingData> binding_data_;

  StringPtrAllocator allocator_;  // used by all StringPtrs
  StringPtr url_;
  StringPtr status_message_;
  StringPtr fields_[kMaxHeaderFieldsCount];  // header fields
  StringPtr values_[kMaxHeaderFieldsCount];  // header values

  // These are helper functions for filling `http_parser_settings`, which turn
  // a member function of Parser into a C-style HTTP parser callback.
  template <typename Parser, Parser> struct Proxy;
  template <typename Parser, typename ...Args, int (Parser::*Member)(Args...)>
  struct Proxy<int (Parser::*)(Args...), Member> {
    static int Raw(llhttp_t* p, Args ... args) {
      Parser* parser = ContainerOf(&Parser::parser_, p);
      if (parser->is_being_freed_) {
        return 0;
      }
      int rv = (parser->*Member)(std::forward<Args>(args)...);
      if (rv == 0) {
        rv = parser->MaybePause();
      }
      return rv;
    }
  };

  typedef int (Parser::*Call)();
  typedef int (Parser::*DataCall)(const char* at, size_t length);

  static const llhttp_settings_t settings;
};

namespace {

// Append `node` at the tail of the list headed by `head`, unlinking it from
// any list it is currently in.
void ListPushBack(ParserListNode* head, ParserListNode* node) {
  node->Remove();
  node->prev = head->prev;
  node->next = head;
  head->prev->next = node;
  head->prev = node;
}

}  // anonymous namespace

void ConnectionsList::Push(Parser* parser) {
  ListPushBack(&all_connections_, &parser->all_node_);
}

void ConnectionsList::Pop(Parser* parser) {
  parser->all_node_.Remove();
}

void ConnectionsList::PushActive(Parser* parser) {
  ListPushBack(&active_connections_, &parser->active_node_);
}

void ConnectionsList::PopActive(Parser* parser) {
  parser->active_node_.Remove();
}

void ConnectionsList::New(const FunctionCallbackInfo<Value>& args) {
  Local<Context> context = args.GetIsolate()->GetCurrentContext();
  Environment* env = Environment::GetCurrent(context);

  new ConnectionsList(env, args.This());
}

void ConnectionsList::All(const FunctionCallbackInfo<Value>& args) {
  Isolate* isolate = args.GetIsolate();

  ConnectionsList* list;

  ASSIGN_OR_RETURN_UNWRAP(&list, args.This());

  LocalVector<Value> result(isolate);
  for (ParserListNode* node = list->all_connections_.next;
       node != &list->all_connections_;
       node = node->next) {
    Parser* parser = ContainerOf(&Parser::all_node_, node);
    result.emplace_back(parser->object());
  }

  return args.GetReturnValue().Set(
      Array::New(isolate, result.data(), result.size()));
}

void ConnectionsList::Idle(const FunctionCallbackInfo<Value>& args) {
  Isolate* isolate = args.GetIsolate();

  ConnectionsList* list;

  ASSIGN_OR_RETURN_UNWRAP(&list, args.This());

  LocalVector<Value> result(isolate);
  for (ParserListNode* node = list->all_connections_.next;
       node != &list->all_connections_;
       node = node->next) {
    Parser* parser = ContainerOf(&Parser::all_node_, node);
    if (parser->last_message_start_ == 0 || !parser->received_data_) {
      result.emplace_back(parser->object());
    }
  }

  return args.GetReturnValue().Set(
      Array::New(isolate, result.data(), result.size()));
}

void ConnectionsList::Active(const FunctionCallbackInfo<Value>& args) {
  Isolate* isolate = args.GetIsolate();

  ConnectionsList* list;

  ASSIGN_OR_RETURN_UNWRAP(&list, args.This());

  LocalVector<Value> result(isolate);
  for (ParserListNode* node = list->active_connections_.next;
       node != &list->active_connections_;
       node = node->next) {
    Parser* parser = ContainerOf(&Parser::active_node_, node);
    result.emplace_back(parser->object());
  }

  return args.GetReturnValue().Set(
      Array::New(isolate, result.data(), result.size()));
}

void ConnectionsList::Expired(const FunctionCallbackInfo<Value>& args) {
  Isolate* isolate = args.GetIsolate();

  ConnectionsList* list;

  ASSIGN_OR_RETURN_UNWRAP(&list, args.This());
  CHECK(args[0]->IsNumber());
  CHECK(args[1]->IsNumber());
  uint64_t headers_timeout =
    static_cast<uint64_t>(args[0].As<Uint32>()->Value()) * 1000000;
  uint64_t request_timeout =
    static_cast<uint64_t>(args[1].As<Uint32>()->Value()) * 1000000;

  if (headers_timeout == 0 && request_timeout == 0) {
    return args.GetReturnValue().Set(Array::New(isolate, 0));
  } else if (request_timeout > 0 && headers_timeout > request_timeout) {
    std::swap(headers_timeout, request_timeout);
  }

  // On IoT or embedded devices the uv_hrtime() may return the timestamp
  // that is smaller than configured timeout for headers or request
  // to prevent subtracting two unsigned integers
  // that can yield incorrect results we should check
  // if the 'now' is bigger than the timeout for headers or request
  const uint64_t now = uv_hrtime();
  const uint64_t headers_deadline =
      (headers_timeout > 0 && now > headers_timeout) ? now - headers_timeout
                                                     : 0;
  const uint64_t request_deadline =
      (request_timeout > 0 && now > request_timeout) ? now - request_timeout
                                                     : 0;

  if (headers_deadline == 0 && request_deadline == 0) {
    return args.GetReturnValue().Set(Array::New(isolate, 0));
  }

  LocalVector<Value> result(isolate);
  ParserListNode* node = list->active_connections_.next;
  while (node != &list->active_connections_) {
    Parser* parser = ContainerOf(&Parser::active_node_, node);
    node = node->next;

    // Check for expiration.
    if (
      (!parser->headers_completed_ && headers_deadline > 0 &&
        parser->last_message_start_ < headers_deadline) ||
      (
        request_deadline > 0 &&
        parser->last_message_start_ < request_deadline)
    ) {
      result.emplace_back(parser->object());

      parser->active_node_.Remove();
    }
  }

  return args.GetReturnValue().Set(
      Array::New(isolate, result.data(), result.size()));
}

const llhttp_settings_t Parser::settings = {
    Proxy<Call, &Parser::on_message_begin>::Raw,

    // on_protocol
    nullptr,

    Proxy<DataCall, &Parser::on_url>::Raw,
    Proxy<DataCall, &Parser::on_status>::Raw,

    // on_method
    nullptr,
    // on_version
    nullptr,

    Proxy<DataCall, &Parser::on_header_field>::Raw,
    Proxy<DataCall, &Parser::on_header_value>::Raw,

    // on_chunk_extension_name
    Proxy<DataCall, &Parser::on_chunk_extension>::Raw,
    // on_chunk_extension_value
    Proxy<DataCall, &Parser::on_chunk_extension>::Raw,
    Proxy<Call, &Parser::on_headers_complete>::Raw,
    Proxy<DataCall, &Parser::on_body>::Raw,
    Proxy<Call, &Parser::on_message_complete>::Raw,

    // on_protocol_complete
    nullptr,
    // on_url_complete
    nullptr,
    // on_status_complete
    nullptr,
    // on_method_complete
    nullptr,
    // on_version_complete
    nullptr,
    // on_header_field_complete
    nullptr,
    // on_header_value_complete
    nullptr,
    // on_chunk_extension_name_complete
    nullptr,
    // on_chunk_extension_value_complete
    nullptr,

    Proxy<Call, &Parser::on_chunk_header>::Raw,
    Proxy<Call, &Parser::on_chunk_complete>::Raw,

    // on_reset,
    nullptr,
};

void CreatePerIsolateProperties(IsolateData* isolate_data,
                                Local<ObjectTemplate> target) {
  Isolate* isolate = isolate_data->isolate();

  Local<FunctionTemplate> t = NewFunctionTemplate(isolate, Parser::New);
  t->InstanceTemplate()->SetInternalFieldCount(Parser::kInternalFieldCount);

  t->Set(FIXED_ONE_BYTE_STRING(isolate, "REQUEST"),
         Integer::New(isolate, HTTP_REQUEST));
  t->Set(FIXED_ONE_BYTE_STRING(isolate, "RESPONSE"),
         Integer::New(isolate, HTTP_RESPONSE));
  t->Set(FIXED_ONE_BYTE_STRING(isolate, "kOnMessageBegin"),
         Integer::NewFromUnsigned(isolate, kOnMessageBegin));
  t->Set(FIXED_ONE_BYTE_STRING(isolate, "kOnHeaders"),
         Integer::NewFromUnsigned(isolate, kOnHeaders));
  t->Set(FIXED_ONE_BYTE_STRING(isolate, "kOnHeadersComplete"),
         Integer::NewFromUnsigned(isolate, kOnHeadersComplete));
  t->Set(FIXED_ONE_BYTE_STRING(isolate, "kOnBody"),
         Integer::NewFromUnsigned(isolate, kOnBody));
  t->Set(FIXED_ONE_BYTE_STRING(isolate, "kOnMessageComplete"),
         Integer::NewFromUnsigned(isolate, kOnMessageComplete));
  t->Set(FIXED_ONE_BYTE_STRING(isolate, "kOnExecute"),
         Integer::NewFromUnsigned(isolate, kOnExecute));
  t->Set(FIXED_ONE_BYTE_STRING(isolate, "kOnTimeout"),
         Integer::NewFromUnsigned(isolate, kOnTimeout));
  t->Set(FIXED_ONE_BYTE_STRING(isolate, "HPE_PAUSED"),
         Integer::NewFromUnsigned(isolate, HPE_PAUSED));

  t->Set(FIXED_ONE_BYTE_STRING(isolate, "kLenientNone"),
         Integer::NewFromUnsigned(isolate, kLenientNone));
  t->Set(FIXED_ONE_BYTE_STRING(isolate, "kLenientHeaders"),
         Integer::NewFromUnsigned(isolate, kLenientHeaders));
  t->Set(FIXED_ONE_BYTE_STRING(isolate, "kLenientChunkedLength"),
         Integer::NewFromUnsigned(isolate, kLenientChunkedLength));
  t->Set(FIXED_ONE_BYTE_STRING(isolate, "kLenientKeepAlive"),
         Integer::NewFromUnsigned(isolate, kLenientKeepAlive));
  t->Set(FIXED_ONE_BYTE_STRING(isolate, "kLenientTransferEncoding"),
         Integer::NewFromUnsigned(isolate, kLenientTransferEncoding));
  t->Set(FIXED_ONE_BYTE_STRING(isolate, "kLenientVersion"),
         Integer::NewFromUnsigned(isolate, kLenientVersion));
  t->Set(FIXED_ONE_BYTE_STRING(isolate, "kLenientDataAfterClose"),
         Integer::NewFromUnsigned(isolate, kLenientDataAfterClose));
  t->Set(FIXED_ONE_BYTE_STRING(isolate, "kLenientOptionalLFAfterCR"),
         Integer::NewFromUnsigned(isolate, kLenientOptionalLFAfterCR));
  t->Set(FIXED_ONE_BYTE_STRING(isolate, "kLenientOptionalCRLFAfterChunk"),
         Integer::NewFromUnsigned(isolate, kLenientOptionalCRLFAfterChunk));
  t->Set(FIXED_ONE_BYTE_STRING(isolate, "kLenientOptionalCRBeforeLF"),
         Integer::NewFromUnsigned(isolate, kLenientOptionalCRBeforeLF));
  t->Set(FIXED_ONE_BYTE_STRING(isolate, "kLenientSpacesAfterChunkSize"),
         Integer::NewFromUnsigned(isolate, kLenientSpacesAfterChunkSize));
  // kLenientHeaderValueRelaxed requires llhttp >= 9.4.0 for the
  // llhttp_set_lenient_header_value_relaxed() API. Export 0 on older
  // shared-library builds so JS can detect feature availability.
#if LLHTTP_VERSION_MAJOR * 1000 + LLHTTP_VERSION_MINOR >= 9004
  t->Set(FIXED_ONE_BYTE_STRING(isolate, "kLenientHeaderValueRelaxed"),
         Integer::NewFromUnsigned(isolate, kLenientHeaderValueRelaxed));
#else
  t->Set(FIXED_ONE_BYTE_STRING(isolate, "kLenientHeaderValueRelaxed"),
         Integer::NewFromUnsigned(isolate, 0));
#endif

  t->Set(FIXED_ONE_BYTE_STRING(isolate, "kLenientAll"),
         Integer::NewFromUnsigned(isolate, kLenientAll));

  t->Inherit(AsyncWrap::GetConstructorTemplate(isolate_data));
  SetProtoMethod(isolate, t, "close", Parser::Close);
  SetProtoMethod(isolate, t, "free", Parser::Free);
  SetProtoMethod(isolate, t, "remove", Parser::Remove);
  SetProtoMethod(isolate, t, "execute", Parser::Execute);
  SetProtoMethod(isolate, t, "finish", Parser::Finish);
  SetProtoMethod(isolate, t, "initialize", Parser::Initialize);
  SetProtoMethod(isolate, t, "pause", Parser::Pause<true>);
  SetProtoMethod(isolate, t, "resume", Parser::Pause<false>);
  SetProtoMethod(isolate, t, "consume", Parser::Consume);
  SetProtoMethod(isolate, t, "unconsume", Parser::Unconsume);
  SetProtoMethod(isolate, t, "ignoreUpgrade", Parser::IgnoreUpgrade);
  SetProtoMethod(isolate, t, "getCurrentBuffer", Parser::GetCurrentBuffer);

  SetConstructorFunction(isolate, target, "HTTPParser", t);

  Local<FunctionTemplate> c =
      NewFunctionTemplate(isolate, ConnectionsList::New);
  c->InstanceTemplate()
    ->SetInternalFieldCount(ConnectionsList::kInternalFieldCount);
  SetProtoMethod(isolate, c, "all", ConnectionsList::All);
  SetProtoMethod(isolate, c, "idle", ConnectionsList::Idle);
  SetProtoMethod(isolate, c, "active", ConnectionsList::Active);
  SetProtoMethod(isolate, c, "expired", ConnectionsList::Expired);
  SetConstructorFunction(isolate, target, "ConnectionsList", c);
}

void CreatePerContextProperties(Local<Object> target,
                                Local<Value> unused,
                                Local<Context> context,
                                void* priv) {
  Realm* realm = Realm::GetCurrent(context);
  Environment* env = realm->env();
  Isolate* isolate = env->isolate();
  BindingData* const binding_data = realm->AddBindingData<BindingData>(target);
  if (binding_data == nullptr) return;

  LocalVector<Value> methods_val(isolate);
  LocalVector<Value> all_methods_val(isolate);

#define V(num, name, string)                                                   \
  methods_val.push_back(FIXED_ONE_BYTE_STRING(isolate, #string));
  HTTP_METHOD_MAP(V)
#undef V
#define V(num, name, string)                                                   \
  all_methods_val.push_back(FIXED_ONE_BYTE_STRING(isolate, #string));
  HTTP_ALL_METHOD_MAP(V)
#undef V

  Local<Array> methods =
      Array::New(isolate, methods_val.data(), methods_val.size());
  Local<Array> all_methods =
      Array::New(isolate, all_methods_val.data(), all_methods_val.size());
  if (!target
           ->Set(env->context(),
                 FIXED_ONE_BYTE_STRING(isolate, "methods"),
                 methods)
           .IsJust()) {
    return;
  }
  if (target
          ->Set(env->context(),
                FIXED_ONE_BYTE_STRING(isolate, "allMethods"),
                all_methods)
          .IsJust()) {
    return;
  }
}

void RegisterExternalReferences(ExternalReferenceRegistry* registry) {
  registry->Register(Parser::New);
  registry->Register(Parser::Close);
  registry->Register(Parser::Free);
  registry->Register(Parser::Remove);
  registry->Register(Parser::Execute);
  registry->Register(Parser::Finish);
  registry->Register(Parser::Initialize);
  registry->Register(Parser::Pause<true>);
  registry->Register(Parser::Pause<false>);
  registry->Register(Parser::Consume);
  registry->Register(Parser::Unconsume);
  registry->Register(Parser::IgnoreUpgrade);
  registry->Register(Parser::GetCurrentBuffer);
  registry->Register(ConnectionsList::New);
  registry->Register(ConnectionsList::All);
  registry->Register(ConnectionsList::Idle);
  registry->Register(ConnectionsList::Active);
  registry->Register(ConnectionsList::Expired);
}

}  // namespace http_parser
}  // namespace node

NODE_BINDING_CONTEXT_AWARE_INTERNAL(
    http_parser, node::http_parser::CreatePerContextProperties)
NODE_BINDING_PER_ISOLATE_INIT(http_parser,
                              node::http_parser::CreatePerIsolateProperties)
NODE_BINDING_EXTERNAL_REFERENCE(http_parser,
                                node::http_parser::RegisterExternalReferences)
