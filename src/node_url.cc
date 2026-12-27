#include "node_url.h"
#include "ada.h"
#include "base_object-inl.h"
#include "node_debug.h"
#include "node_errors.h"
#include "node_external_reference.h"
#include "node_i18n.h"
#include "node_metadata.h"
#include "node_process-inl.h"
#include "path.h"
#include "simdutf.h"
#include "util-inl.h"
#include "v8-fast-api-calls.h"
#include "v8-local-handle.h"
#include "v8.h"

#include <cstdint>
#include <cstdio>
#include <numeric>

namespace node {
namespace url {

using v8::CFunction;
using v8::Context;
using v8::FastOneByteString;
using v8::FunctionCallbackInfo;
using v8::HandleScope;
using v8::Isolate;
using v8::Local;
using v8::MaybeLocal;
using v8::NewStringType;
using v8::Object;
using v8::ObjectTemplate;
using v8::SnapshotCreator;
using v8::String;
using v8::Value;

namespace {

constexpr int32_t kParseFallback = -2;
constexpr int32_t kParseInvalid = -1;
constexpr int32_t kParsePendingHref = 0;
constexpr int32_t kParseReuseInput = 1;

// Serialized WHATWG URL hrefs from ada::url_aggregator are always pure ASCII
// (non-ASCII bytes are percent-encoded or punycode-encoded). Creating the V8
// one-byte string directly avoids ToV8Value's redundant UTF-8/ASCII scan.
MaybeLocal<Value> NewAsciiV8String(Isolate* isolate, std::string_view value) {
  if (value.size() > String::kMaxLength) [[unlikely]] {
    isolate->ThrowException(ERR_STRING_TOO_LONG(isolate));
    return {};
  }
  DCHECK(simdutf::validate_ascii(value.data(), value.size()));
  Local<String> str;
  if (!String::NewFromOneByte(isolate,
                              reinterpret_cast<const uint8_t*>(value.data()),
                              NewStringType::kNormal,
                              static_cast<int>(value.size()))
           .ToLocal(&str)) [[unlikely]] {
    return {};
  }
  return str;
}

// Parse a V8 string as a URL. One-byte ASCII inputs are parsed in place
// without allocating a UTF-8 copy. When `reuse_input` is non-null it is set
// if the serialized href is identical to that ASCII input so the caller can
// return the original V8 string. Omit it when the caller will not reuse the
// input, to skip the O(n) href comparison. Non-ASCII inputs are never reused:
// UTF-8 conversion may replace unpaired surrogates, so the original string
// may not match href.
ada::result<ada::url_aggregator> ParseUrlFromV8String(
    Isolate* isolate,
    Local<String> input,
    const ada::url_aggregator* base_url,
    bool* reuse_input = nullptr) {
  {
    String::ValueView view(isolate, input);
    if (view.is_one_byte()) {
      const char* data = reinterpret_cast<const char*>(view.data8());
      const size_t length = static_cast<size_t>(view.length());
      if (simdutf::validate_ascii(data, length)) [[likely]] {
        const std::string_view input_view(data, length);
        auto out = ada::parse<ada::url_aggregator>(input_view, base_url);
        if (reuse_input != nullptr) {
          *reuse_input = out.has_value() && out->get_href() == input_view;
        }
        return out;
      }
    }
  }
  if (reuse_input != nullptr) *reuse_input = false;
  Utf8Value utf8(isolate, input);
  return ada::parse<ada::url_aggregator>(utf8.ToStringView(), base_url);
}

}  // namespace

void BindingData::MemoryInfo(MemoryTracker* tracker) const {
  tracker->TrackField("url_components_buffer", url_components_buffer_);
  tracker->TrackField("pending_href", pending_href_);
  size_t cache_size = 0;
  for (size_t i = 0; i < base_url_cache_count_; ++i) {
    cache_size += base_url_cache_[i].key.capacity() +
                  base_url_cache_[i].parsed.get_href().size();
  }
  tracker->TrackFieldWithSize("base_url_cache", cache_size);
}

const ada::url_aggregator* BindingData::LookupCachedBaseUrl(
    std::string_view base_view) {
  for (size_t i = 0; i < base_url_cache_count_; ++i) {
    if (base_url_cache_[i].key == base_view) {
      if (i > 0) [[unlikely]] {
        BaseUrlCacheEntry hit = std::move(base_url_cache_[i]);
        for (size_t j = i; j > 0; --j) {
          base_url_cache_[j] = std::move(base_url_cache_[j - 1]);
        }
        base_url_cache_[0] = std::move(hit);
      }
      return &base_url_cache_[0].parsed;
    }
  }
  return nullptr;
}

const ada::url_aggregator* BindingData::CacheAsciiBaseUrl(
    std::string_view base_view, ada::url_aggregator&& parsed) {
  const size_t shift_from = base_url_cache_count_ < kBaseUrlCacheSize
                                ? base_url_cache_count_++
                                : kBaseUrlCacheSize - 1;
  for (size_t i = shift_from; i > 0; --i) {
    base_url_cache_[i] = std::move(base_url_cache_[i - 1]);
  }
  base_url_cache_[0].key.assign(base_view.data(), base_view.size());
  base_url_cache_[0].parsed = std::move(parsed);
  return &base_url_cache_[0].parsed;
}

const ada::url_aggregator* BindingData::GetOrParseBaseUrl(
    Isolate* isolate,
    Local<String> base_string,
    ada::result<ada::url_aggregator>* uncached_out) {
  {
    String::ValueView view(isolate, base_string);
    if (view.is_one_byte()) {
      const char* data = reinterpret_cast<const char*>(view.data8());
      const size_t length = static_cast<size_t>(view.length());
      const std::string_view base_view(data, length);
      if (length <= kMaxCachedBaseUrlLength) [[likely]] {
        // Every cached key is validated ASCII, so a byte-for-byte match
        // guarantees base_view is pure ASCII without rescanning.
        if (const ada::url_aggregator* cached =
                LookupCachedBaseUrl(base_view)) {
          return cached;
        }
      }
      if (simdutf::validate_ascii(data, length)) [[likely]] {
        auto parsed = ada::parse<ada::url_aggregator>(base_view, nullptr);
        if (!parsed) {
          return nullptr;
        }
        if (length <= kMaxCachedBaseUrlLength) [[likely]] {
          return CacheAsciiBaseUrl(base_view, std::move(parsed.value()));
        }
        *uncached_out = std::move(parsed);
        return &uncached_out->value();
      }
    }
  }
  Utf8Value utf8(isolate, base_string);
  *uncached_out = ada::parse<ada::url_aggregator>(utf8.ToStringView(), nullptr);
  return uncached_out->has_value() ? &uncached_out->value() : nullptr;
}

BindingData::BindingData(Realm* realm, Local<Object> object)
    : SnapshotableObject(realm, object, type_int),
      url_components_buffer_(realm->isolate(), kURLComponentsLength) {
  object
      ->CreateDataProperty(
          realm->context(),
          FIXED_ONE_BYTE_STRING(realm->isolate(), "urlComponents"),
          url_components_buffer_.GetJSArray())
      .Check();
  url_components_buffer_.MakeWeak();
}

bool BindingData::PrepareForSerialization(Local<Context> context,
                                          SnapshotCreator* creator) {
  // We'll just re-initialize the buffers in the constructor since their
  // contents can be thrown away once consumed in the previous call.
  url_components_buffer_.Release();
  for (size_t i = 0; i < base_url_cache_count_; ++i) {
    base_url_cache_[i].key.clear();
  }
  base_url_cache_count_ = 0;
  pending_href_.clear();
  // Return true because we need to maintain the reference to the binding from
  // JS land.
  return true;
}

InternalFieldInfoBase* BindingData::Serialize(int index) {
  DCHECK_IS_SNAPSHOT_SLOT(index);
  return InternalFieldInfoBase::New<InternalFieldInfo>(type());
}

void BindingData::Deserialize(Local<Context> context,
                              Local<Object> holder,
                              int index,
                              InternalFieldInfoBase* info) {
  DCHECK_IS_SNAPSHOT_SLOT(index);
  Realm::DeserializeBindingData<BindingData>(context, holder);
}

#ifndef LARGEST_ASCII_CHAR_CODE_TO_ENCODE
#define LARGEST_ASCII_CHAR_CODE_TO_ENCODE '~'
#endif

// RFC1738 defines the following chars as "unsafe" for URLs
// @see https://www.ietf.org/rfc/rfc1738.txt 2.2. URL Character Encoding Issues
constexpr auto lookup_table = []() consteval {
  // Each entry is an array that can hold up to 3 chars + null terminator
  std::array<std::array<char, 4>, LARGEST_ASCII_CHAR_CODE_TO_ENCODE + 1>
      result{};

  for (uint8_t i = 0; i <= LARGEST_ASCII_CHAR_CODE_TO_ENCODE; i++) {
    switch (i) {
#define ENCODE_CHAR(CHAR, HEX_DIGIT_2, HEX_DIGIT_1)                            \
  case CHAR:                                                                   \
    result[i] = {{'%', HEX_DIGIT_2, HEX_DIGIT_1, 0}};                          \
    break;
      ENCODE_CHAR('\0', '0', '0')  // '\0' == 0x00
      ENCODE_CHAR('\t', '0', '9')  // '\t' == 0x09
      ENCODE_CHAR('\n', '0', 'A')  // '\n' == 0x0A
      ENCODE_CHAR('\r', '0', 'D')  // '\r' == 0x0D
      ENCODE_CHAR(' ', '2', '0')   // ' ' == 0x20
      ENCODE_CHAR('"', '2', '2')   // '"' == 0x22
      ENCODE_CHAR('#', '2', '3')   // '#' == 0x23
      ENCODE_CHAR('%', '2', '5')   // '%' == 0x25
      ENCODE_CHAR('?', '3', 'F')   // '?' == 0x3F
      ENCODE_CHAR('[', '5', 'B')   // '[' == 0x5B
      ENCODE_CHAR('\\', '5', 'C')  // '\\' == 0x5C
      ENCODE_CHAR(']', '5', 'D')   // ']' == 0x5D
      ENCODE_CHAR('^', '5', 'E')   // '^' == 0x5E
      ENCODE_CHAR('|', '7', 'C')   // '|' == 0x7C
      ENCODE_CHAR('~', '7', 'E')   // '~' == 0x7E
#undef ENCODE_CHAR

      default:
        result[i] = {{static_cast<char>(i), '\0', '\0', '\0'}};
        break;
    }
  }

  return result;
}
();

enum class OS { WINDOWS, POSIX };

std::string EncodePathChars(std::string_view input_str, OS operating_system) {
  std::string encoded = "file://";
  encoded.reserve(input_str.size() +
                  7);  // Reserve space for "file://" and input_str
  for (size_t i : input_str) {
    if (i > LARGEST_ASCII_CHAR_CODE_TO_ENCODE) [[unlikely]] {
      encoded.push_back(i);
      continue;
    }
    if (operating_system == OS::WINDOWS) {
      if (i == '\\') {
        encoded.push_back('/');
        continue;
      }
    }
    encoded.append(lookup_table[i].data());
  }

  return encoded;
}

void BindingData::PathToFileURL(const FunctionCallbackInfo<Value>& args) {
  CHECK_GE(args.Length(), 2);  // input
  CHECK(args[0]->IsString());
  CHECK(args[1]->IsBoolean());

  Realm* realm = Realm::GetCurrent(args);
  BindingData* binding_data = realm->GetBindingData<BindingData>();
  Isolate* isolate = realm->isolate();
  OS os = args[1]->IsTrue() ? OS::WINDOWS : OS::POSIX;

  Utf8Value input(isolate, args[0]);
  auto input_str = input.ToStringView();
  CHECK(!input_str.empty());

  auto out =
      ada::parse<ada::url_aggregator>(EncodePathChars(input_str, os), nullptr);

  if (!out) {
    return ThrowInvalidURL(realm->env(), input.ToStringView(), std::nullopt);
  }

  if (os == OS::WINDOWS && args.Length() > 2 && !args[2]->IsUndefined())
      [[unlikely]] {
    CHECK(args[2]->IsString());
    Utf8Value hostname(isolate, args[2]);
    if (!out->set_hostname(hostname.ToStringView())) {
      return ThrowInvalidURL(realm->env(),
                             input.ToStringView(),
                             std::string(hostname.ToStringView()));
    }
  }

  binding_data->UpdateComponents(out->get_components(), out->type);

  Local<Value> ret;
  if (NewAsciiV8String(isolate, out->get_href()).ToLocal(&ret)) [[likely]] {
    args.GetReturnValue().Set(ret);
  }
}

void BindingData::DomainToASCII(const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);
  CHECK_GE(args.Length(), 1);  // input
  CHECK(args[0]->IsString());

  Utf8Value input(env->isolate(), args[0]);
  if (input.ToStringView().empty()) {
    return args.GetReturnValue().SetEmptyString();
  }

  // It is important to have an initial value that contains a special scheme.
  // Since it will change the implementation of `set_hostname` according to URL
  // spec.
  auto out = ada::parse<ada::url>("ws://x");
  DCHECK(out);
  if (!out->set_hostname(input.ToStringView())) {
    return args.GetReturnValue().Set(String::Empty(env->isolate()));
  }
  std::string host = out->get_hostname();

  Local<Value> ret;
  if (ToV8Value(env->context(), host, env->isolate()).ToLocal(&ret))
      [[likely]] {
    args.GetReturnValue().Set(ret);
  }
}

void BindingData::DomainToUnicode(const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);
  CHECK_GE(args.Length(), 1);  // input
  CHECK(args[0]->IsString());

  Utf8Value input(env->isolate(), args[0]);
  if (input.ToStringView().empty()) {
    return args.GetReturnValue().SetEmptyString();
  }

  // It is important to have an initial value that contains a special scheme.
  // Since it will change the implementation of `set_hostname` according to URL
  // spec.
  auto out = ada::parse<ada::url>("ws://x");
  DCHECK(out);
  if (!out->set_hostname(input.ToStringView())) {
    return args.GetReturnValue().Set(String::Empty(env->isolate()));
  }
  std::string result = ada::idna::to_unicode(out->get_hostname());

  Local<Value> ret;
  if (ToV8Value(env->context(), result, env->isolate()).ToLocal(&ret))
      [[likely]] {
    args.GetReturnValue().Set(ret);
  }
}

void BindingData::GetOrigin(const FunctionCallbackInfo<Value>& args) {
  CHECK_GE(args.Length(), 1);
  CHECK(args[0]->IsString());  // input

  Environment* env = Environment::GetCurrent(args);
  HandleScope handle_scope(env->isolate());

  Utf8Value input(env->isolate(), args[0]);
  std::string_view input_view = input.ToStringView();
  auto out = ada::parse<ada::url_aggregator>(input_view);

  if (!out) {
    THROW_ERR_INVALID_URL(env, "Invalid URL");
    return;
  }

  std::string origin = out->get_origin();

  Local<Value> ret;
  if (NewAsciiV8String(env->isolate(), origin).ToLocal(&ret)) [[likely]] {
    args.GetReturnValue().Set(ret);
  }
}

void BindingData::CanParse(const FunctionCallbackInfo<Value>& args) {
  CHECK_GE(args.Length(), 1);
  CHECK(args[0]->IsString());  // input
  // args[1] // base url

  Environment* env = Environment::GetCurrent(args);
  HandleScope handle_scope(env->isolate());

  Utf8Value input(env->isolate(), args[0]);
  std::string_view input_view = input.ToStringView();

  bool can_parse{};
  if (args[1]->IsString()) {
    Utf8Value base(env->isolate(), args[1]);
    std::string_view base_view = base.ToStringView();
    can_parse = ada::can_parse(input_view, &base_view);
  } else {
    can_parse = ada::can_parse(input_view);
  }

  args.GetReturnValue().Set(can_parse);
}

// The fast API's slow fallback must not convert or flatten strings either: it
// uses the same unsupported lazy-deoptimization continuation as the fast
// callbacks. Return a Smi sentinel so JavaScript calls the regular binding.
void BindingData::CanParseFastFallback(
    const FunctionCallbackInfo<Value>& args) {
  args.GetReturnValue().Set(-1);
}

int32_t BindingData::FastCanParse(Local<Value> receiver,
                                  const v8::FastOneByteString& input) {
  TRACK_V8_FAST_API_CALL("url.canParse");
  // Latin-1 is only UTF-8 compatible for ASCII.
  if (!simdutf::validate_ascii(input.data, input.length)) return -1;
  return ada::can_parse(std::string_view(input.data, input.length)) ? 1 : 0;
}

int32_t BindingData::FastCanParseWithBase(Local<Value> receiver,
                                          const v8::FastOneByteString& input,
                                          const v8::FastOneByteString& base) {
  TRACK_V8_FAST_API_CALL("url.canParse.withBase");
  if (!simdutf::validate_ascii(input.data, input.length) ||
      !simdutf::validate_ascii(base.data, base.length)) {
    return -1;
  }
  std::string_view base_view(base.data, base.length);
  return ada::can_parse(std::string_view(input.data, input.length), &base_view)
             ? 1
             : 0;
}

CFunction BindingData::fast_can_parse_methods_[] = {
    CFunction::Make(FastCanParse), CFunction::Make(FastCanParseWithBase)};

void BindingData::Format(const FunctionCallbackInfo<Value>& args) {
  CHECK_GT(args.Length(), 4);
  CHECK(args[0]->IsString());  // url href

  Environment* env = Environment::GetCurrent(args);
  Isolate* isolate = env->isolate();

  Utf8Value href(isolate, args[0].As<String>());
  const bool hash = args[1]->IsTrue();
  const bool unicode = args[2]->IsTrue();
  const bool search = args[3]->IsTrue();
  const bool auth = args[4]->IsTrue();

  // ada::url provides a faster alternative to ada::url_aggregator if we
  // directly want to manipulate the url components without using the respective
  // setters. therefore we are using ada::url here.
  auto out = ada::parse<ada::url>(href.ToStringView());
  if (!out) {
    // If the href cannot be re-parsed (e.g. due to ada parser inconsistencies
    // with certain IDN hostnames), return the original href unmodified rather
    // than crashing.
    args.GetReturnValue().Set(args[0]);
    return;
  }

  if (!hash) {
    out->hash = std::nullopt;
  }

  if (unicode && out->has_hostname()) {
    out->host = ada::idna::to_unicode(out->get_hostname());
  }

  if (!search) {
    out->query = std::nullopt;
  }

  if (!auth) {
    out->username = "";
    out->password = "";
  }

  std::string result = out->get_href();

  Local<Value> ret;
  if (ToV8Value(env->context(), result, env->isolate()).ToLocal(&ret))
      [[likely]] {
    args.GetReturnValue().Set(ret);
  }
}

void BindingData::Parse(const FunctionCallbackInfo<Value>& args) {
  CHECK_GE(args.Length(), 1);
  CHECK(args[0]->IsString());  // input
  // args[1] // base url
  // args[2] // raise Exception

  const bool raise_exception = args.Length() > 2 && args[2]->IsTrue();

  Realm* realm = Realm::GetCurrent(args);
  BindingData* binding_data = realm->GetBindingData<BindingData>();
  Isolate* isolate = realm->isolate();
  Local<String> input_string = args[0].As<String>();

  ada::result<ada::url_aggregator> uncached_base;
  const ada::url_aggregator* base_pointer = nullptr;
  if (args[1]->IsString()) {
    base_pointer = binding_data->GetOrParseBaseUrl(
        isolate, args[1].As<String>(), &uncached_base);
    if (base_pointer == nullptr) {
      if (raise_exception) {
        Utf8Value input(isolate, input_string);
        Utf8Value base_utf8(isolate, args[1]);
        return ThrowInvalidURL(
            realm->env(), input.ToStringView(), base_utf8.ToString());
      }
      return;
    }
  }

  bool reuse_input = false;
  auto out =
      ParseUrlFromV8String(isolate, input_string, base_pointer, &reuse_input);
  if (!out) {
    if (raise_exception) {
      Utf8Value input(isolate, input_string);
      std::optional<std::string> base_error;
      if (args[1]->IsString()) {
        base_error = Utf8Value(isolate, args[1]).ToString();
      }
      return ThrowInvalidURL(
          realm->env(), input.ToStringView(), std::move(base_error));
    }
    return;
  }

  binding_data->UpdateComponents(out->get_components(), out->type);

  // Already-serialized ASCII URLs are the common case. Reuse the input
  // string instead of allocating an identical V8 string from href.
  if (reuse_input) {
    args.GetReturnValue().Set(args[0]);
    return;
  }

  Local<Value> ret;
  if (NewAsciiV8String(isolate, out->get_href()).ToLocal(&ret)) [[likely]] {
    args.GetReturnValue().Set(ret);
  }
}

// The fast API's slow fallback must not convert or flatten strings either: it
// uses the same unsupported lazy-deoptimization continuation as the fast
// callbacks. Return a Smi sentinel so JavaScript calls the regular binding.
void BindingData::ParseFastFallback(const FunctionCallbackInfo<Value>& args) {
  args.GetReturnValue().Set(kParseFallback);
}

int32_t BindingData::FastParse(Local<Object> receiver,
                               const FastOneByteString& input) {
  TRACK_V8_FAST_API_CALL("url.parse");
  const std::string_view input_view(input.data, input.length);
  if (!simdutf::validate_ascii(input_view.data(), input_view.size()))
      [[unlikely]] {
    return kParseFallback;
  }
  auto out = ada::parse<ada::url_aggregator>(input_view, nullptr);
  if (!out) {
    return kParseInvalid;
  }
  BindingData* binding_data = FromJSObject<BindingData>(receiver);
  binding_data->UpdateComponents(out->get_components(), out->type);
  const std::string_view href = out->get_href();
  if (href == input_view) {
    return kParseReuseInput;
  }
  binding_data->pending_href_.assign(href.data(), href.size());
  return kParsePendingHref;
}

int32_t BindingData::FastParseWithBase(Local<Object> receiver,
                                       const FastOneByteString& input,
                                       const FastOneByteString& base) {
  TRACK_V8_FAST_API_CALL("url.parse.withBase");
  const std::string_view input_view(input.data, input.length);
  if (!simdutf::validate_ascii(input_view.data(), input_view.size()))
      [[unlikely]] {
    return kParseFallback;
  }

  BindingData* binding_data = FromJSObject<BindingData>(receiver);
  const std::string_view base_view(base.data, base.length);
  ada::result<ada::url_aggregator> uncached_base;
  const ada::url_aggregator* base_pointer = nullptr;

  if (base_view.size() <= kMaxCachedBaseUrlLength) [[likely]] {
    // Every cached key is validated ASCII, so a byte-for-byte match
    // guarantees base_view is pure ASCII without rescanning.
    base_pointer = binding_data->LookupCachedBaseUrl(base_view);
  }
  if (base_pointer == nullptr) {
    if (!simdutf::validate_ascii(base_view.data(), base_view.size()))
        [[unlikely]] {
      return kParseFallback;
    }
    auto parsed_base = ada::parse<ada::url_aggregator>(base_view, nullptr);
    if (!parsed_base) {
      return kParseInvalid;
    }
    if (base_view.size() <= kMaxCachedBaseUrlLength) [[likely]] {
      base_pointer = binding_data->CacheAsciiBaseUrl(
          base_view, std::move(parsed_base.value()));
    } else {
      uncached_base = std::move(parsed_base);
      base_pointer = &uncached_base.value();
    }
  }

  auto out = ada::parse<ada::url_aggregator>(input_view, base_pointer);
  if (!out) {
    return kParseInvalid;
  }
  binding_data->UpdateComponents(out->get_components(), out->type);
  const std::string_view href = out->get_href();
  if (href == input_view) {
    return kParseReuseInput;
  }
  binding_data->pending_href_.assign(href.data(), href.size());
  return kParsePendingHref;
}

void BindingData::TakeParsedHref(const FunctionCallbackInfo<Value>& args) {
  Realm* realm = Realm::GetCurrent(args);
  BindingData* binding_data = realm->GetBindingData<BindingData>();
  Local<Value> ret;
  if (NewAsciiV8String(realm->isolate(), binding_data->pending_href_)
          .ToLocal(&ret)) [[likely]] {
    args.GetReturnValue().Set(ret);
  }
  if (binding_data->pending_href_.capacity() > 4096) [[unlikely]] {
    std::string().swap(binding_data->pending_href_);
  } else {
    binding_data->pending_href_.clear();
  }
}

CFunction BindingData::fast_parse_methods_[] = {
    CFunction::Make(FastParse), CFunction::Make(FastParseWithBase)};

void BindingData::Update(const FunctionCallbackInfo<Value>& args) {
  CHECK(args[0]->IsString());    // href
  CHECK(args[1]->IsNumber());    // action type
  CHECK(args[2]->IsString());    // new value

  Realm* realm = Realm::GetCurrent(args);
  BindingData* binding_data = realm->GetBindingData<BindingData>();
  Isolate* isolate = realm->isolate();

  uint32_t val;
  if (!args[1]->Uint32Value(realm->context()).To(&val)) {
    return;
  }
  enum url_update_action action = static_cast<enum url_update_action>(val);
  Utf8Value new_value(isolate, args[2].As<String>());

  std::string_view new_value_view = new_value.ToStringView();
  // A serialized URL is not always reparsable: the IDNA encoder can emit a
  // host label that the decoder rejects. Fail the update instead of crashing.
  // Existing hrefs are typically already-serialized ASCII, so parse in place.
  auto out = ParseUrlFromV8String(isolate, args[0].As<String>(), nullptr);
  if (!out) {
    return args.GetReturnValue().Set(false);
  }

  bool result{true};

  switch (action) {
    case kPathname: {
      result = out->set_pathname(new_value_view);
      break;
    }
    case kHash: {
      out->set_hash(new_value_view);
      break;
    }
    case kHost: {
      result = out->set_host(new_value_view);
      break;
    }
    case kHostname: {
      result = out->set_hostname(new_value_view);
      break;
    }
    case kHref: {
      result = out->set_href(new_value_view);
      break;
    }
    case kPassword: {
      result = out->set_password(new_value_view);
      break;
    }
    case kPort: {
      result = out->set_port(new_value_view);
      break;
    }
    case kProtocol: {
      result = out->set_protocol(new_value_view);
      break;
    }
    case kSearch: {
      out->set_search(new_value_view);
      break;
    }
    case kUsername: {
      result = out->set_username(new_value_view);
      break;
    }
    default:
      UNREACHABLE("Unsupported URL update action");
  }

  if (!result) {
    return args.GetReturnValue().Set(false);
  }

  binding_data->UpdateComponents(out->get_components(), out->type);

  Local<Value> ret;
  if (NewAsciiV8String(isolate, out->get_href()).ToLocal(&ret)) [[likely]] {
    args.GetReturnValue().Set(ret);
  }
}

void BindingData::UpdateComponents(const ada::url_components& components,
                                   const ada::scheme::type type) {
  url_components_buffer_[0] = static_cast<int32_t>(components.protocol_end);
  url_components_buffer_[1] = static_cast<int32_t>(components.username_end);
  url_components_buffer_[2] = static_cast<int32_t>(components.host_start);
  url_components_buffer_[3] = static_cast<int32_t>(components.host_end);
  url_components_buffer_[4] = static_cast<int32_t>(components.port);
  url_components_buffer_[5] = static_cast<int32_t>(components.pathname_start);
  url_components_buffer_[6] = static_cast<int32_t>(components.search_start);
  url_components_buffer_[7] = static_cast<int32_t>(components.hash_start);
  url_components_buffer_[8] = static_cast<int32_t>(type);
  static_assert(kURLComponentsLength == 9,
                "kURLComponentsLength should be up-to-date");
}

void BindingData::CreatePerIsolateProperties(IsolateData* isolate_data,
                                             Local<ObjectTemplate> target) {
  Isolate* isolate = isolate_data->isolate();
  SetMethodNoSideEffect(isolate, target, "domainToASCII", DomainToASCII);
  SetMethodNoSideEffect(isolate, target, "domainToUnicode", DomainToUnicode);
  SetMethodNoSideEffect(isolate, target, "format", Format);
  SetMethodNoSideEffect(isolate, target, "getOrigin", GetOrigin);
  SetMethod(isolate, target, "parse", Parse);
  SetFastMethod(isolate,
                target,
                "parseFast",
                ParseFastFallback,
                {fast_parse_methods_, 2});
  SetMethod(isolate, target, "takeParsedHref", TakeParsedHref);
  SetMethod(isolate, target, "throwInvalidURL", ThrowInvalidURLCallback);
  SetMethod(isolate, target, "pathToFileURL", PathToFileURL);
  SetMethod(isolate, target, "update", Update);
  SetMethodNoSideEffect(isolate, target, "canParse", CanParse);
  SetFastMethodNoSideEffect(isolate,
                            target,
                            "canParseFast",
                            CanParseFastFallback,
                            {fast_can_parse_methods_, 2});
}

void BindingData::CreatePerContextProperties(Local<Object> target,
                                             Local<Value> unused,
                                             Local<Context> context,
                                             void* priv) {
  Realm* realm = Realm::GetCurrent(context);
  realm->AddBindingData<BindingData>(target);
}

void BindingData::RegisterExternalReferences(
    ExternalReferenceRegistry* registry) {
  registry->Register(DomainToASCII);
  registry->Register(DomainToUnicode);
  registry->Register(Format);
  registry->Register(GetOrigin);
  registry->Register(Parse);
  registry->Register(ParseFastFallback);
  for (const CFunction& method : fast_parse_methods_) {
    registry->Register(method);
  }
  registry->Register(TakeParsedHref);
  registry->Register(ThrowInvalidURLCallback);
  registry->Register(PathToFileURL);
  registry->Register(Update);
  registry->Register(CanParse);
  registry->Register(CanParseFastFallback);
  for (const CFunction& method : fast_can_parse_methods_) {
    registry->Register(method);
  }
}

void BindingData::ThrowInvalidURLCallback(
    const FunctionCallbackInfo<Value>& args) {
  CHECK_GE(args.Length(), 1);
  CHECK(args[0]->IsString());

  Realm* realm = Realm::GetCurrent(args);
  Environment* env = realm->env();
  Isolate* isolate = realm->isolate();
  Local<Context> context = realm->context();

  Local<Value> err = ERR_INVALID_URL(isolate, "Invalid URL");
  DCHECK(err->IsObject());
  Local<Object> err_object = err.As<Object>();

  // CreateDataProperty, not Set: Set would run setters for these names found
  // on the prototype chain (for example on Object.prototype), handing them
  // the input, which may contain credentials, and leaving the error without
  // the property.
  if (err_object->CreateDataProperty(context, env->input_string(), args[0])
          .IsNothing()) [[unlikely]] {
    return;
  }

  if (args.Length() > 1 && args[1]->IsString()) {
    if (err_object->CreateDataProperty(context, env->base_string(), args[1])
            .IsNothing()) [[unlikely]] {
      return;
    }
  }

  isolate->ThrowException(err);
}

void ThrowInvalidURL(node::Environment* env,
                     std::string_view input,
                     std::optional<std::string> base) {
  Local<Value> err = ERR_INVALID_URL(env->isolate(), "Invalid URL");
  DCHECK(err->IsObject());

  auto err_object = err.As<Object>();

  // CreateDataProperty, not Set: Set would run setters for these names found
  // on the prototype chain (for example on Object.prototype), handing them
  // the input, which may contain credentials, and leaving the error without
  // the property.
  Local<Value> tmp;
  if (!ToV8Value(env->context(), input, env->isolate()).ToLocal(&tmp) ||
      err_object->CreateDataProperty(env->context(), env->input_string(), tmp)
          .IsNothing()) [[unlikely]] {
    // A superseding error has been thrown.
    return;
  }

  if (base.has_value()) {
    if (!ToV8Value(env->context(), base.value(), env->isolate())
             .ToLocal(&tmp) ||
        err_object->CreateDataProperty(env->context(), env->base_string(), tmp)
            .IsNothing()) [[unlikely]] {
      return;
    }
  }

  env->isolate()->ThrowException(err);
}

std::string FromFilePath(std::string_view file_path) {
  // Avoid unnecessary allocations.
  size_t pos = file_path.empty() ? std::string_view::npos : file_path.find('%');
  if (pos == std::string_view::npos) {
    return ada::href_from_file(file_path);
  }
  // Escape '%' characters to a temporary string.
  std::string escaped_file_path;
  do {
    escaped_file_path += file_path.substr(0, pos + 1);
    escaped_file_path += "25";
    file_path = file_path.substr(pos + 1);
    pos = file_path.empty() ? std::string_view::npos : file_path.find('%');
  } while (pos != std::string_view::npos);
  escaped_file_path += file_path;
  return ada::href_from_file(escaped_file_path);
}

std::optional<std::string> FileURLToPath(Environment* env,
                                         const ada::url_aggregator& file_url) {
  if (file_url.type != ada::scheme::FILE) {
    THROW_ERR_INVALID_URL_SCHEME(env->isolate());
    return std::nullopt;
  }

  std::string_view pathname = file_url.get_pathname();
#ifdef _WIN32
  size_t first_percent = std::string::npos;
  size_t pathname_size = pathname.size();
  std::string pathname_escaped_slash;

  for (size_t i = 0; i < pathname_size; i++) {
    if (pathname[i] == '/') {
      pathname_escaped_slash += '\\';
    } else {
      pathname_escaped_slash += pathname[i];
    }

    if (pathname[i] != '%') continue;

    if (first_percent == std::string::npos) {
      first_percent = i;
    }

    // just safe-guard against access the pathname
    // outside the bounds
    if ((i + 2) >= pathname_size) continue;

    char third = pathname[i + 2] | 0x20;

    bool is_slash = pathname[i + 1] == '2' && third == 102;
    bool is_forward_slash = pathname[i + 1] == '5' && third == 99;

    if (!is_slash && !is_forward_slash) continue;

    THROW_ERR_INVALID_FILE_URL_PATH(
        env->isolate(),
        "File URL path must not include encoded \\ or / characters");
    return std::nullopt;
  }

  std::string_view hostname = file_url.get_hostname();
  std::string decoded_pathname = ada::unicode::percent_decode(
      std::string_view(pathname_escaped_slash), first_percent);

  if (hostname.size() > 0) {
    // If hostname is set, then we have a UNC path
    // Pass the hostname through domainToUnicode just in case
    // it is an IDN using punycode encoding. We do not need to worry
    // about percent encoding because the URL parser will have
    // already taken care of that for us. Note that this only
    // causes IDNs with an appropriate `xn--` prefix to be decoded.
    return "\\\\" + ada::idna::to_unicode(hostname) + decoded_pathname;
  }

  if (decoded_pathname.size() < 3) {
    THROW_ERR_INVALID_FILE_URL_PATH(env->isolate(),
                                    "File URL path must be absolute");
    return std::nullopt;
  }

  char letter = decoded_pathname[1] | 0x20;
  char sep = decoded_pathname[2];

  // a..z A..Z
  if (letter < 'a' || letter > 'z' || sep != ':') {
    THROW_ERR_INVALID_FILE_URL_PATH(env->isolate(),
                                    "File URL path must be absolute");
    return std::nullopt;
  }

  return decoded_pathname.substr(1);
#else   // _WIN32
  std::string_view hostname = file_url.get_hostname();

  if (hostname.size() > 0) {
    THROW_ERR_INVALID_FILE_URL_HOST(
        env->isolate(),
        "File URL host must be \"localhost\" or empty on ",
        std::string(per_process::metadata.platform));
    return std::nullopt;
  }

  size_t first_percent = std::string::npos;
  for (size_t i = 0; (i + 2) < pathname.size(); i++) {
    if (pathname[i] != '%') continue;

    if (first_percent == std::string::npos) {
      first_percent = i;
    }

    if (pathname[i + 1] == '2' && (pathname[i + 2] | 0x20) == 102) {
      THROW_ERR_INVALID_FILE_URL_PATH(
          env->isolate(),
          "File URL path must not include encoded / characters");
      return std::nullopt;
    }
  }

  return ada::unicode::percent_decode(pathname, first_percent);
#endif  // _WIN32
}

}  // namespace url

}  // namespace node

NODE_BINDING_CONTEXT_AWARE_INTERNAL(
    url, node::url::BindingData::CreatePerContextProperties)
NODE_BINDING_PER_ISOLATE_INIT(
    url, node::url::BindingData::CreatePerIsolateProperties)
NODE_BINDING_EXTERNAL_REFERENCE(
    url, node::url::BindingData::RegisterExternalReferences)
