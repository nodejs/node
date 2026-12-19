#include "env-inl.h"
#include "json5_parser.h"
#include "node_errors.h"
#include "node_external_reference.h"
#include "simdjson.h"
#include "util-inl.h"
#include "v8.h"

#ifdef NODE_HAVE_I18N_SUPPORT
#include <unicode/uchar.h>
#endif  // NODE_HAVE_I18N_SUPPORT

#include <cinttypes>
#include <cmath>
#include <string>
#include <vector>

namespace node {
namespace json5 {

using v8::Array;
using v8::Boolean;
using v8::Context;
using v8::FunctionCallbackInfo;
using v8::Isolate;
using v8::Local;
using v8::LocalVector;
using v8::MaybeLocal;
using v8::Name;
using v8::NewStringType;
using v8::Null;
using v8::Object;
using v8::String;
using v8::Value;

#ifdef NODE_HAVE_I18N_SUPPORT
bool IsNonAsciiIdentifierStart(uint32_t c) {
  return (U_GET_GC_MASK(c) & (U_GC_L_MASK | U_GC_NL_MASK)) != 0;
}

bool IsNonAsciiIdentifierPart(uint32_t c) {
  return c == 0x200C || c == 0x200D ||
         (U_GET_GC_MASK(c) & (U_GC_L_MASK | U_GC_NL_MASK | U_GC_MN_MASK |
                              U_GC_MC_MASK | U_GC_ND_MASK | U_GC_PC_MASK)) != 0;
}
#else
// Without ICU, every character outside of ASCII that is not whitespace or a
// lone surrogate is accepted.
bool IsNonAsciiIdentifierStart(uint32_t c) {
  return !IsNonAsciiWhitespace(c) && !(c >= 0xD800 && c <= 0xDFFF);
}

bool IsNonAsciiIdentifierPart(uint32_t c) {
  return IsNonAsciiIdentifierStart(c);
}
#endif  // NODE_HAVE_I18N_SUPPORT

namespace {

template <typename Char>
bool HasSign(const Char* data, const NumberToken& token) {
  return data[token.begin] == '+' || data[token.begin] == '-';
}

// Writes a decimal literal in the form that from_chars() reads: without a `+`
// sign, with a digit before the point and without a point that no digit
// follows.
template <typename Char, typename Put>
void NormalizeDecimal(const Char* data, const NumberToken& token, Put&& put) {
  size_t i = token.begin;
  if (data[i] == '+') {
    i++;
  } else if (data[i] == '-') {
    put('-');
    i++;
  }
  if (data[i] == '.') put('0');
  for (; i < token.end; i++) {
    const Char c = data[i];
    if (c == '.' && (i + 1 >= token.end || !IsAsciiDigit(data[i + 1]))) {
      continue;
    }
    put(static_cast<char>(c));
  }
}

template <typename Char>
double NumberValue(const Char* data,
                   const NumberToken& token,
                   std::string* scratch) {
  switch (token.kind) {
    case NumberKind::kInfinity:
      return token.negative ? -std::numeric_limits<double>::infinity()
                            : std::numeric_limits<double>::infinity();
    case NumberKind::kNaN:
      return std::numeric_limits<double>::quiet_NaN();
    case NumberKind::kHex: {
      const size_t digits = token.begin + (HasSign(data, token) ? 3 : 2);
      const double value = HexDigitsToDouble(data, digits, token.end);
      return token.negative ? -value : value;
    }
    case NumberKind::kDecimal:
      break;
  }
  // Integers of up to 15 digits are exact.
  size_t i = token.begin + (HasSign(data, token) ? 1 : 0);
  if (token.end - i <= 15) {
    uint64_t value = 0;
    size_t j = i;
    for (; j < token.end && IsAsciiDigit(data[j]); j++) {
      value = value * 10 + (data[j] - '0');
    }
    if (j == token.end) {
      const double result = static_cast<double>(value);
      return token.negative ? -result : result;
    }
  }
  scratch->clear();
  NormalizeDecimal(data, token, [&](char c) { scratch->push_back(c); });
  return simdjson::internal::from_chars(scratch->data(),
                                        scratch->data() + scratch->size());
}

// Builds JavaScript values directly. The children of the open containers are
// kept on two stacks, and each container is created when it ends.
template <typename Char>
class ValueBuilder {
 public:
  ValueBuilder(Isolate* isolate, Local<Context> context, const Char* data)
      : isolate_(isolate),
        context_(context),
        data_(data),
        names_(isolate),
        values_(isolate),
        cached_keys_(isolate) {
    names_.reserve(kInitialCapacity);
    values_.reserve(kInitialCapacity);
    frames_.reserve(kInitialCapacity);
  }

  bool BeginObject() {
    frames_.push_back({names_.size(), values_.size()});
    return true;
  }

  bool BeginArray() { return BeginObject(); }

  bool EndObject() {
    const Frame frame = frames_.back();
    frames_.pop_back();
    Local<Object> object = Object::New(isolate_);
    const size_t length = values_.size() - frame.values_start;
    for (size_t i = 0; i < length; i++) {
      if (object
              ->CreateDataProperty(context_,
                                   names_[frame.names_start + i],
                                   values_[frame.values_start + i])
              .IsNothing()) {
        return false;
      }
    }
    names_.resize(frame.names_start);
    values_.resize(frame.values_start);
    values_.push_back(object);
    return true;
  }

  bool EndArray() {
    const Frame frame = frames_.back();
    frames_.pop_back();
    const size_t length = values_.size() - frame.values_start;
    Local<Array> array =
        Array::New(isolate_, values_.data() + frame.values_start, length);
    values_.resize(frame.values_start);
    values_.push_back(array);
    return true;
  }

  bool Key(const StringToken& token) {
    const size_t length = token.end - token.begin;
    if (token.has_escapes || length > kMaxCachedKeyLength) {
      return NewKey(token);
    }
    const Char* text = data_ + token.begin;
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < length; i++) {
      hash = (hash ^ static_cast<uint32_t>(text[i])) * 16777619u;
    }
    const size_t index = hash & (kKeyCacheSize - 1);
    KeyCacheEntry& entry = key_cache_[index];
    const uint64_t bit = uint64_t{1} << (index % 64);
    const bool valid = (key_cache_valid_[index / 64] & bit) != 0;
    if (valid && entry.length == length &&
        memcmp(entry.text, text, length * sizeof(Char)) == 0) {
      names_.push_back(cached_keys_[entry.string]);
      return true;
    }
    if (!NewKey(token)) return false;
    entry.text = text;
    entry.length = length;
    if (valid) {
      cached_keys_[entry.string] = names_.back().template As<v8::String>();
    } else {
      key_cache_valid_[index / 64] |= bit;
      entry.string = cached_keys_.size();
      cached_keys_.push_back(names_.back().template As<v8::String>());
    }
    return true;
  }

  bool String(const StringToken& token) {
    Local<v8::String> value;
    if (!NewString(token, NewStringType::kNormal).ToLocal(&value)) {
      return false;
    }
    values_.push_back(value);
    return true;
  }

  bool Number(const NumberToken& token) {
    values_.push_back(
        v8::Number::New(isolate_, NumberValue(data_, token, &scratch_)));
    return true;
  }

  bool Literal(json5::Literal literal) {
    switch (literal) {
      case Literal::kNull:
        values_.push_back(Null(isolate_));
        break;
      case Literal::kTrue:
        values_.push_back(Boolean::New(isolate_, true));
        break;
      case Literal::kFalse:
        values_.push_back(Boolean::New(isolate_, false));
        break;
    }
    return true;
  }

  Local<Value> result() const { return values_[0]; }

 private:
  struct Frame {
    size_t names_start;
    size_t values_start;
  };

  static constexpr size_t kInitialCapacity = 32;

  // Keys repeat, as in an array of records. A cache of recent keys by their
  // text saves looking them up in V8's string table each time. The entries
  // are not initialized: a bitmap tells which are in use, so that a small
  // document does not pay for clearing the whole cache.
  static constexpr size_t kKeyCacheSize = 256;
  static constexpr size_t kMaxCachedKeyLength = 32;
  struct KeyCacheEntry {
    const Char* text;
    size_t length;
    // The index of the string in cached_keys_.
    size_t string;
  };

  bool NewKey(const StringToken& token) {
    Local<v8::String> name;
    if (!NewString(token, NewStringType::kInternalized).ToLocal(&name)) {
      return false;
    }
    names_.push_back(name);
    return true;
  }

  MaybeLocal<v8::String> NewString(const StringToken& token,
                                   NewStringType type) {
    if (!token.has_escapes) {
      const size_t length = token.end - token.begin;
      if (length > static_cast<size_t>(v8::String::kMaxLength)) {
        ThrowErrStringTooLong(isolate_);
        return {};
      }
      if constexpr (sizeof(Char) == 1) {
        return v8::String::NewFromOneByte(
            isolate_, data_ + token.begin, type, static_cast<int>(length));
      } else {
        return v8::String::NewFromTwoByte(
            isolate_, data_ + token.begin, type, static_cast<int>(length));
      }
    }
    scratch16_.clear();
    DecodeString(data_, token, [&](char16_t c) { scratch16_.push_back(c); });
    return v8::String::NewFromTwoByte(
        isolate_,
        reinterpret_cast<const uint16_t*>(scratch16_.data()),
        type,
        static_cast<int>(scratch16_.size()));
  }

  Isolate* isolate_;
  Local<Context> context_;
  const Char* data_;
  LocalVector<Name> names_;
  LocalVector<Value> values_;
  std::vector<Frame> frames_;
  KeyCacheEntry key_cache_[kKeyCacheSize];
  uint64_t key_cache_valid_[kKeyCacheSize / 64] = {};
  LocalVector<v8::String> cached_keys_;
  std::string scratch_;
  std::u16string scratch16_;
};

// Throws ERR_INVALID_JSON5 for a syntax error at `offset`, with the line and
// column in code points.
template <typename Char>
void ThrowSyntaxError(Environment* env,
                      const Char* data,
                      size_t length,
                      size_t offset,
                      const char* message) {
  size_t line = 1;
  size_t column = 1;
  for (size_t i = 0; i < offset && i < length; i++) {
    const uint32_t c = data[i];
    if (c == '\n' || c == 0x2028 || c == 0x2029 ||
        (c == '\r' && (i + 1 >= length || data[i + 1] != '\n'))) {
      line++;
      column = 1;
    } else if (!(c >= 0xDC00 && c <= 0xDFFF && i > 0 && data[i - 1] >= 0xD800 &&
                 data[i - 1] <= 0xDBFF)) {
      column++;
    }
  }
  std::string text = message;
  if (offset < length && text == "Unexpected character") {
    const uint32_t c = data[offset];
    char buffer[16];
    if (c >= 0x20 && c < 0x7F) {
      snprintf(buffer, sizeof(buffer), " '%c'", static_cast<char>(c));
    } else {
      snprintf(buffer, sizeof(buffer), " U+%04" PRIX32, c);
    }
    text += buffer;
  }
  THROW_ERR_INVALID_JSON5(
      env, "%s (line %zu, column %zu)", text.c_str(), line, column);
}

template <typename Char>
bool BuildValue(Environment* env,
                const Char* data,
                size_t length,
                Local<Value>* result) {
  ValueBuilder<Char> builder(env->isolate(), env->context(), data);
  Parser<Char, ValueBuilder<Char>> parser(data, length, &builder);
  switch (parser.Parse()) {
    case Status::kOk:
      *result = builder.result();
      return true;
    case Status::kSyntaxError:
      ThrowSyntaxError(
          env, data, length, parser.error_offset(), parser.error_message());
      return false;
    case Status::kAborted:
      return false;
  }
  UNREACHABLE();
}

// Copies the characters of a string to a buffer of its width and calls
// `fn(data, length)`.
template <typename Fn>
auto WithFlatContent(Isolate* isolate, Local<String> string, Fn&& fn) {
  const int length = string->Length();
  if (string->IsOneByte()) {
    MaybeStackBuffer<uint8_t> buffer(length);
    string->WriteOneByteV2(isolate, 0, length, buffer.out());
    return fn(buffer.out(), static_cast<size_t>(length));
  }
  MaybeStackBuffer<uint16_t> buffer(length);
  string->WriteV2(isolate, 0, length, buffer.out());
  return fn(buffer.out(), static_cast<size_t>(length));
}

// parse(text): returns the value of JSON5 text.
void Parse(const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);
  CHECK(args[0]->IsString());
  WithFlatContent(
      env->isolate(), args[0].As<String>(), [&](auto* data, size_t length) {
        Local<Value> result;
        if (BuildValue(env, data, length, &result)) {
          args.GetReturnValue().Set(result);
        }
        return 0;
      });
}

template <typename Char>
bool IsIdentifierNameImpl(const Char* data, size_t length) {
  bool valid = length > 0;
  for (size_t i = 0; valid && i < length;) {
    uint32_t c = data[i];
    size_t units = 1;
    if (c >= 0xD800 && c <= 0xDBFF && i + 1 < length && data[i + 1] >= 0xDC00 &&
        data[i + 1] <= 0xDFFF) {
      c = 0x10000 + ((c - 0xD800) << 10) + (data[i + 1] - 0xDC00);
      units = 2;
    }
    if (i == 0) {
      valid =
          c < 0x80 ? IsAsciiIdentifierStart(c) : IsNonAsciiIdentifierStart(c);
    } else {
      valid = c < 0x80 ? IsAsciiIdentifierPart(c) : IsNonAsciiIdentifierPart(c);
    }
    i += units;
  }
  return valid;
}

// isIdentifierName(text): whether `text` can be written as an unquoted key.
void IsIdentifierName(const FunctionCallbackInfo<Value>& args) {
  CHECK(args[0]->IsString());
  node::StringValueView view(args.GetIsolate(), args[0].As<String>());
  const bool valid =
      view.is_one_byte()
          ? IsIdentifierNameImpl(view.data8(),
                                 static_cast<size_t>(view.length()))
          : IsIdentifierNameImpl(view.data16(),
                                 static_cast<size_t>(view.length()));
  args.GetReturnValue().Set(valid);
}

}  // namespace

void Initialize(Local<Object> target,
                Local<Value> unused,
                Local<Context> context,
                void* priv) {
  SetMethod(context, target, "parse", Parse);
  SetMethodNoSideEffect(context, target, "isIdentifierName", IsIdentifierName);
}

void RegisterExternalReferences(ExternalReferenceRegistry* registry) {
  registry->Register(Parse);
  registry->Register(IsIdentifierName);
}

}  // namespace json5
}  // namespace node

NODE_BINDING_CONTEXT_AWARE_INTERNAL(json5, node::json5::Initialize)
NODE_BINDING_EXTERNAL_REFERENCE(json5, node::json5::RegisterExternalReferences)
