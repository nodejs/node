#if HAVE_TOML

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "env-inl.h"
#include "node_errors.h"
#include "node_external_reference.h"
#include "util-inl.h"
#include "v8.h"

#define POMODORO_USE_SIMDUTF
#include "pomodoro/pomodoro.hpp"
#include "pomodoro/emitter.hpp"

namespace node {
namespace toml {

using v8::Array;
using v8::BigInt;
using v8::Boolean;
using v8::Context;
using v8::Date;
using v8::Function;
using v8::FunctionCallbackInfo;
using v8::HandleScope;
using v8::Int32Array;
using v8::Integer;
using v8::Isolate;
using v8::KeyConversionMode;
using v8::Local;
using v8::LocalVector;
using v8::MaybeLocal;
using v8::NewStringType;
using v8::Number;
using v8::Object;
using v8::PropertyFilter;
using v8::String;
using v8::Undefined;
using v8::Value;

namespace {

class ParseHandler : public pomodoro::BaseHandler {
 public:
  ParseHandler(Isolate* isolate,
               Local<Context> context,
               std::string_view input,
               bool use_bigint,
               Local<Function> create_datetime,
               Local<Object> root)
      : isolate_(isolate),
        context_(context),
        input_(input),
        use_bigint_(use_bigint),
        create_datetime_(create_datetime),
        containers_(isolate) {
    containers_.push_back(root);
  }

  bool OnStart(bool ascii) {
    all_ascii_ = ascii;
    return true;
  }

  bool OnTable(const pomodoro::Place& place, pomodoro::Id id) {
    CHECK_EQ(id, containers_.size());
    Local<Object> table = Object::New(isolate_);
    containers_.push_back(table);
    return SetValue(place, table);
  }

  bool OnArray(const pomodoro::Place& place, pomodoro::Id id) {
    CHECK_EQ(id, containers_.size());
    Local<Array> array = Array::New(isolate_);
    containers_.push_back(array);
    return SetValue(place, array);
  }

  bool OnString(const pomodoro::Place& place, std::string_view value) {
    HandleScope scope(isolate_);
    Local<String> str;
    if (!MakeString(value, NewStringType::kNormal).ToLocal(&str)) {
      return false;
    }
    return SetValue(place, str);
  }

  bool OnInteger(const pomodoro::Place& place, int64_t value) {
    HandleScope scope(isolate_);
    Local<Value> num = use_bigint_
                           ? BigInt::New(isolate_, value).As<Value>()
                           : Number::New(isolate_, static_cast<double>(value))
                                 .As<Value>();
    return SetValue(place, num);
  }

  bool OnFloat(const pomodoro::Place& place, double value) {
    HandleScope scope(isolate_);
    return SetValue(place, Number::New(isolate_, value));
  }

  bool OnBool(const pomodoro::Place& place, bool value) {
    HandleScope scope(isolate_);
    return SetValue(place, Boolean::New(isolate_, value));
  }

  bool OnDatetime(const pomodoro::Place& place, const pomodoro::Datetime& dt) {
    HandleScope scope(isolate_);
    char buf[pomodoro::kMaxDatetimeLength + 16];
    size_t len = pomodoro::FormatDatetime(dt, buf);
    if (dt.kind == pomodoro::DatetimeKind::kOffsetDateTime) {
      if (dt.offset_minutes == 0) {
        // FormatDatetime writes trailing 'Z'; Temporal.ZonedDateTime.from
        // needs an explicit bracketed zone so toString() uses [UTC].
        constexpr char kUtcSuffix[] = "+00:00[UTC]";
        memcpy(buf + len - 1, kUtcSuffix, sizeof(kUtcSuffix) - 1);
        len = len - 1 + sizeof(kUtcSuffix) - 1;
      } else {
        // Append the fixed offset as [±HH:MM].
        buf[len] = '[';
        memcpy(buf + len + 1, buf + len - 6, 6);
        buf[len + 7] = ']';
        len += 8;
      }
    }
    Local<String> str;
    if (!String::NewFromOneByte(isolate_,
                                reinterpret_cast<const uint8_t*>(buf),
                                NewStringType::kNormal,
                                static_cast<int>(len))
             .ToLocal(&str)) {
      return false;
    }
    Local<Value> argv[2] = {
        Integer::New(isolate_, static_cast<int32_t>(dt.kind)),
        str,
    };
    Local<Value> result;
    if (!create_datetime_->Call(context_, Undefined(isolate_), 2, argv)
             .ToLocal(&result)) {
      return false;
    }
    return SetValue(place, result);
  }

 private:
  MaybeLocal<String> MakeString(std::string_view sv, NewStringType type) const {
    const auto p = reinterpret_cast<uintptr_t>(sv.data());
    const auto begin = reinterpret_cast<uintptr_t>(input_.data());
    if (all_ascii_ && p >= begin && p <= begin + input_.size()) {
      return String::NewFromOneByte(isolate_,
                                    reinterpret_cast<const uint8_t*>(sv.data()),
                                    type,
                                    static_cast<int>(sv.size()));
    }
    return String::NewFromUtf8(
        isolate_, sv.data(), type, static_cast<int>(sv.size()));
  }

  bool SetValue(const pomodoro::Place& place, Local<Value> value) {
    Local<Object> container = containers_[place.parent];
    if (place.in_array) {
      return container->CreateDataProperty(context_, place.index, value)
          .FromMaybe(false);
    }
    Local<String> key;
    if (!MakeString(place.key, NewStringType::kInternalized).ToLocal(&key)) {
      return false;
    }
    return container->CreateDataProperty(context_, key, value).FromMaybe(false);
  }

  Isolate* isolate_;
  Local<Context> context_;
  std::string_view input_;
  bool use_bigint_;
  bool all_ascii_ = false;
  Local<Function> create_datetime_;
  LocalVector<Object> containers_;
};

void Parse(const FunctionCallbackInfo<Value>& args) {
  Isolate* isolate = args.GetIsolate();
  Local<Context> context = isolate->GetCurrentContext();

  CHECK_EQ(args.Length(), 4);
  const bool use_bigint = args[1]->BooleanValue(isolate);
  CHECK(args[2]->IsFunction());
  CHECK(args[3]->IsFunction());
  Local<Function> create_datetime = args[2].As<Function>();
  Local<Function> throw_parse_error = args[3].As<Function>();

  Local<Object> root = Object::New(isolate);

  auto run_parse = [&](std::string_view input) {
    ParseHandler handler(
        isolate, context, input, use_bigint, create_datetime, root);
    pomodoro::Result result = pomodoro::Parse(input, handler);
    if (!result) {
      if (result.error == pomodoro::Error::kAborted) {
        return;
      }
      Local<String> message;
      if (!String::NewFromUtf8(isolate, result.message).ToLocal(&message)) {
        return;
      }
      Local<Value> argv[3] = {
          message,
          Integer::NewFromUnsigned(isolate, result.line),
          Integer::NewFromUnsigned(isolate, result.column),
      };
      USE(throw_parse_error->Call(context, Undefined(isolate), 3, argv));
      return;
    }
    args.GetReturnValue().Set(root);
  };

  if (args[0]->IsString()) {
    Utf8Value utf8(isolate, args[0]);
    run_parse(utf8.ToStringView());
  } else {
    ArrayBufferViewContents<char> buf(args[0]);
    if (buf.WasDetached()) {
      THROW_ERR_INVALID_STATE(isolate, "Cannot parse a detached ArrayBuffer");
      return;
    }
    std::string copy(buf.data() != nullptr ? buf.data() : "", buf.length());
    run_parse(copy);
  }
}

bool HasLoneSurrogate(Isolate* isolate, Local<String> str) {
  if (str->IsOneByte()) {
    return false;
  }
  TwoByteValue utf16(isolate, str);
  const uint16_t* data = utf16.out();
  const size_t len = utf16.length();
  for (size_t i = 0; i < len; ++i) {
    const uint16_t c = data[i];
    if (c >= 0xD800 && c <= 0xDBFF) {
      if (i + 1 >= len || data[i + 1] < 0xDC00 || data[i + 1] > 0xDFFF) {
        return true;
      }
      ++i;
    } else if (c >= 0xDC00 && c <= 0xDFFF) {
      return true;
    }
  }
  return false;
}

bool DateToDatetime(double ms, pomodoro::Datetime* dt) {
  if (std::isnan(ms) || std::isinf(ms)) {
    return false;
  }
  const int64_t total_ms = static_cast<int64_t>(ms);
  int64_t days = total_ms / 86400000LL;
  int64_t rem_ms = total_ms % 86400000LL;
  if (rem_ms < 0) {
    rem_ms += 86400000LL;
    --days;
  }

  // Civil date from days since 1970-01-01 (Howard Hinnant's algorithm).
  const int64_t z = days + 719468;
  const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
  const uint32_t doe = static_cast<uint32_t>(z - era * 146097);
  const uint32_t yoe =
      (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  const int64_t y = static_cast<int64_t>(yoe) + era * 400;
  const uint32_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  const uint32_t mp = (5 * doy + 2) / 153;
  const uint32_t d = doy - (153 * mp + 2) / 5 + 1;
  const uint32_t m = mp < 10 ? mp + 3 : mp - 9;
  const int64_t year = y + (m <= 2);

  if (year < 0 || year > 9999) {
    return false;
  }

  dt->kind = pomodoro::DatetimeKind::kOffsetDateTime;
  dt->year = static_cast<uint16_t>(year);
  dt->month = static_cast<uint8_t>(m);
  dt->day = static_cast<uint8_t>(d);
  dt->hour = static_cast<uint8_t>(rem_ms / 3600000LL);
  rem_ms %= 3600000LL;
  dt->minute = static_cast<uint8_t>(rem_ms / 60000LL);
  rem_ms %= 60000LL;
  dt->second = static_cast<uint8_t>(rem_ms / 1000LL);
  dt->nanosecond = static_cast<uint32_t>((rem_ms % 1000LL) * 1000000LL);
  dt->offset_minutes = 0;
  return true;
}

class Stringifier {
 public:
  Stringifier(Isolate* isolate,
              Local<Context> context,
              Local<Value> object_prototype,
              Local<Function> extract_temporal,
              Local<Int32Array> datetime_fields)
      : isolate_(isolate),
        context_(context),
        object_prototype_(object_prototype),
        extract_temporal_(extract_temporal),
        datetime_fields_(datetime_fields),
        emitter_(&out_),
        seen_(isolate) {}

  bool Run(Local<Object> root, Local<String>* result) {
    if (!EmitTable(root, true)) {
      return false;
    }
    if (!CheckEmit(emitter_.Finish())) {
      return false;
    }
    MaybeLocal<String> str =
        emitter_.ascii_only()
            ? String::NewFromOneByte(
                  isolate_,
                  reinterpret_cast<const uint8_t*>(out_.data()),
                  NewStringType::kNormal,
                  static_cast<int>(out_.size()))
            : String::NewFromUtf8(isolate_,
                                  out_.data(),
                                  NewStringType::kNormal,
                                  static_cast<int>(out_.size()));
    return str.ToLocal(result);
  }

 private:
  struct Entry {
    std::string key;
    Local<Value> value;
  };

  bool IsPlainTable(Local<Value> value) const {
    if (!value->IsObject() || value->IsArray() || value->IsFunction() ||
        value->IsDate() || value->IsRegExp() || value->IsPromise() ||
        value->IsMap() || value->IsSet() || value->IsArrayBufferView() ||
        value->IsArrayBuffer() || value->IsSharedArrayBuffer() ||
        value->IsProxy()) {
      return false;
    }
    Local<Value> proto = value.As<Object>()->GetPrototype();
    if (proto->IsNull() || proto->StrictEquals(object_prototype_)) {
      return true;
    }
    return proto->IsObject() && proto.As<Object>()->GetPrototype()->IsNull();
  }

  bool IsArrayOfTables(Local<Value> value, bool* is_aot) {
    *is_aot = false;
    if (!value->IsArray()) {
      return true;
    }
    Local<Array> arr = value.As<Array>();
    const uint32_t len = arr->Length();
    if (len == 0) {
      return true;
    }
    for (uint32_t i = 0; i < len; ++i) {
      HandleScope scope(isolate_);
      Local<Value> elem;
      if (!arr->Get(context_, i).ToLocal(&elem)) {
        return false;
      }
      if (!IsPlainTable(elem)) {
        return true;
      }
    }
    *is_aot = true;
    return true;
  }

  bool PushSeen(Local<Object> obj) {
    constexpr size_t kMaxNestingDepth = 256;
    if (seen_.size() >= kMaxNestingDepth) {
      THROW_ERR_INVALID_ARG_VALUE(isolate_, "Maximum nesting depth exceeded");
      return false;
    }
    for (const Local<Object>& ancestor : seen_) {
      if (ancestor->StrictEquals(obj)) {
        THROW_ERR_INVALID_ARG_VALUE(isolate_,
                                    "Converting circular structure to TOML");
        return false;
      }
    }
    seen_.push_back(obj);
    return true;
  }

  bool CheckEmit(bool ok) {
    if (ok) {
      return true;
    }
    const pomodoro::EmitResult& res = emitter_.result();
    switch (res.error) {
      case pomodoro::EmitError::kDepthExceeded:
      case pomodoro::EmitError::kInvalidArgument:
      case pomodoro::EmitError::kInvalidUtf8:
        THROW_ERR_INVALID_ARG_VALUE(isolate_, res.message);
        break;
      default:
        THROW_ERR_INVALID_STATE(isolate_, res.message);
        break;
    }
    return false;
  }

  bool EmitTable(Local<Object> obj, bool is_block) {
    if (!PushSeen(obj)) {
      return false;
    }

    Local<Array> keys;
    if (!obj->GetOwnPropertyNames(
                context_,
                static_cast<PropertyFilter>(v8::ONLY_ENUMERABLE |
                                            v8::SKIP_SYMBOLS),
                KeyConversionMode::kConvertToString)
             .ToLocal(&keys)) {
      return false;
    }

    const uint32_t len = keys->Length();
    std::vector<Entry> entries;
    entries.reserve(len);

    for (uint32_t i = 0; i < len; ++i) {
      Local<Value> key_val;
      if (!keys->Get(context_, i).ToLocal(&key_val)) {
        return false;
      }
      Local<Value> prop_val;
      if (!obj->Get(context_, key_val).ToLocal(&prop_val)) {
        return false;
      }
      if (prop_val->IsUndefined()) {
        continue;
      }
      Local<String> key_str = key_val.As<String>();
      if (HasLoneSurrogate(isolate_, key_str)) {
        THROW_ERR_INVALID_ARG_VALUE(
            isolate_, "Strings in TOML cannot contain lone surrogates");
        return false;
      }
      Utf8Value key_utf8(isolate_, key_str);
      entries.push_back(
          {std::string(key_utf8.out(), key_utf8.length()), prop_val});
    }

    std::sort(entries.begin(),
              entries.end(),
              [](const Entry& a, const Entry& b) { return a.key < b.key; });

    if (!is_block) {
      for (const Entry& entry : entries) {
        HandleScope scope(isolate_);
        if (!CheckEmit(emitter_.Key(entry.key))) {
          return false;
        }
        if (!EmitValue(entry.value)) {
          return false;
        }
      }
      seen_.pop_back();
      return true;
    }

    std::vector<const Entry*> plain_entries;
    std::vector<const Entry*> section_entries;
    plain_entries.reserve(entries.size());

    for (const Entry& entry : entries) {
      if (IsPlainTable(entry.value)) {
        section_entries.push_back(&entry);
      } else {
        bool is_aot = false;
        if (!IsArrayOfTables(entry.value, &is_aot)) {
          return false;
        }
        if (is_aot) {
          section_entries.push_back(&entry);
        } else {
          plain_entries.push_back(&entry);
        }
      }
    }

    for (const Entry* entry : plain_entries) {
      HandleScope scope(isolate_);
      if (!CheckEmit(emitter_.Key(entry->key))) {
        return false;
      }
      if (!EmitValue(entry->value)) {
        return false;
      }
    }

    for (const Entry* entry : section_entries) {
      HandleScope scope(isolate_);
      if (!CheckEmit(emitter_.Key(entry->key))) {
        return false;
      }
      if (IsPlainTable(entry->value)) {
        if (!CheckEmit(emitter_.BeginTable(pomodoro::TableStyle::kSection))) {
          return false;
        }
        if (!EmitTable(entry->value.As<Object>(), true)) {
          return false;
        }
        if (!CheckEmit(emitter_.EndTable())) {
          return false;
        }
      } else {
        Local<Array> arr = entry->value.As<Array>();
        if (!PushSeen(arr)) {
          return false;
        }
        if (!CheckEmit(emitter_.BeginArrayOfTables())) {
          return false;
        }
        const uint32_t arr_len = arr->Length();
        for (uint32_t i = 0; i < arr_len; ++i) {
          HandleScope elem_scope(isolate_);
          Local<Value> elem;
          if (!arr->Get(context_, i).ToLocal(&elem)) {
            return false;
          }
          if (!IsPlainTable(elem)) {
            THROW_ERR_INVALID_ARG_TYPE(isolate_,
                                       "Value cannot be serialized to TOML");
            return false;
          }
          if (!CheckEmit(emitter_.BeginTable())) {
            return false;
          }
          if (!EmitTable(elem.As<Object>(), true)) {
            return false;
          }
          if (!CheckEmit(emitter_.EndTable())) {
            return false;
          }
        }
        seen_.pop_back();
        if (!CheckEmit(emitter_.EndArray())) {
          return false;
        }
      }
    }

    seen_.pop_back();
    return true;
  }

  bool EmitArray(Local<Array> arr) {
    if (!PushSeen(arr)) {
      return false;
    }
    if (!CheckEmit(emitter_.BeginArray())) {
      return false;
    }
    const uint32_t len = arr->Length();
    for (uint32_t i = 0; i < len; ++i) {
      HandleScope scope(isolate_);
      Local<Value> elem;
      if (!arr->Get(context_, i).ToLocal(&elem)) {
        return false;
      }
      if (!EmitValue(elem)) {
        return false;
      }
    }
    seen_.pop_back();
    return CheckEmit(emitter_.EndArray());
  }

  bool EmitValue(Local<Value> val) {
    if (val->IsString()) {
      Local<String> str = val.As<String>();
      if (HasLoneSurrogate(isolate_, str)) {
        THROW_ERR_INVALID_ARG_VALUE(
            isolate_, "Strings in TOML cannot contain lone surrogates");
        return false;
      }
      Utf8Value utf8(isolate_, str);
      return CheckEmit(emitter_.String(utf8.ToStringView()));
    }
    if (val->IsBoolean()) {
      return CheckEmit(emitter_.Bool(val->BooleanValue(isolate_)));
    }
    if (val->IsNumber()) {
      const double d = val.As<Number>()->Value();
      if (std::isnan(d) || std::isinf(d) || (d == 0.0 && std::signbit(d))) {
        return CheckEmit(emitter_.Float(d));
      }
      if (std::trunc(d) == d && d >= -9223372036854775808.0 &&
          d < 9223372036854775808.0) {
        return CheckEmit(emitter_.Integer(static_cast<int64_t>(d)));
      }
      return CheckEmit(emitter_.Float(d));
    }
    if (val->IsBigInt()) {
      bool lossless = false;
      const int64_t v = val.As<BigInt>()->Int64Value(&lossless);
      if (!lossless) {
        THROW_ERR_OUT_OF_RANGE(
            isolate_, "BigInt value is out of 64-bit signed integer range");
        return false;
      }
      return CheckEmit(emitter_.Integer(v));
    }
    if (val->IsDate()) {
      pomodoro::Datetime dt;
      if (!DateToDatetime(val.As<Date>()->ValueOf(), &dt)) {
        THROW_ERR_INVALID_ARG_VALUE(isolate_,
                                    "Date value cannot be serialized to TOML");
        return false;
      }
      return CheckEmit(emitter_.Datetime(dt));
    }
    if (val->IsArray()) {
      return EmitArray(val.As<Array>());
    }
    if (IsPlainTable(val)) {
      if (!CheckEmit(emitter_.BeginTable(pomodoro::TableStyle::kInline))) {
        return false;
      }
      if (!EmitTable(val.As<Object>(), false)) {
        return false;
      }
      return CheckEmit(emitter_.EndTable());
    }
    if (val->IsObject() && !val->IsFunction()) {
      Local<Value> argv[1] = {val};
      Local<Value> matched;
      if (!extract_temporal_->Call(context_, Undefined(isolate_), 1, argv)
               .ToLocal(&matched)) {
        return false;
      }
      if (matched->IsTrue()) {
        int32_t fields[9];
        datetime_fields_->CopyContents(fields, sizeof(fields));
        pomodoro::Datetime dt;
        dt.kind = static_cast<pomodoro::DatetimeKind>(fields[0]);
        dt.year = static_cast<uint16_t>(fields[1]);
        dt.month = static_cast<uint8_t>(fields[2]);
        dt.day = static_cast<uint8_t>(fields[3]);
        dt.hour = static_cast<uint8_t>(fields[4]);
        dt.minute = static_cast<uint8_t>(fields[5]);
        dt.second = static_cast<uint8_t>(fields[6]);
        dt.nanosecond = static_cast<uint32_t>(fields[7]);
        dt.offset_minutes = static_cast<int16_t>(fields[8]);
        return CheckEmit(emitter_.Datetime(dt));
      }
    }
    THROW_ERR_INVALID_ARG_TYPE(isolate_, "Value cannot be serialized to TOML");
    return false;
  }

  Isolate* isolate_;
  Local<Context> context_;
  Local<Value> object_prototype_;
  Local<Function> extract_temporal_;
  Local<Int32Array> datetime_fields_;
  std::string out_;
  pomodoro::Emitter<> emitter_;
  LocalVector<Object> seen_;
};

void Stringify(const FunctionCallbackInfo<Value>& args) {
  Isolate* isolate = args.GetIsolate();
  Local<Context> context = isolate->GetCurrentContext();

  CHECK_EQ(args.Length(), 4);
  CHECK(args[0]->IsObject());
  CHECK(args[2]->IsFunction());
  CHECK(args[3]->IsInt32Array());

  Stringifier stringifier(isolate,
                          context,
                          args[1],
                          args[2].As<Function>(),
                          args[3].As<Int32Array>());
  Local<String> result;
  if (stringifier.Run(args[0].As<Object>(), &result)) {
    args.GetReturnValue().Set(result);
  }
}

}  // namespace

void Initialize(Local<Object> target,
                Local<Value> unused,
                Local<Context> context,
                void* priv) {
  SetMethodNoSideEffect(context, target, "parse", Parse);
  SetMethodNoSideEffect(context, target, "stringify", Stringify);
}

void RegisterExternalReferences(ExternalReferenceRegistry* registry) {
  registry->Register(Parse);
  registry->Register(Stringify);
}

}  // namespace toml
}  // namespace node

NODE_BINDING_CONTEXT_AWARE_INTERNAL(toml, node::toml::Initialize)
NODE_BINDING_EXTERNAL_REFERENCE(toml, node::toml::RegisterExternalReferences)

#endif  // HAVE_TOML
