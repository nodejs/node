#include "encoding_binding.h"
#include "ada.h"
#include "env-inl.h"
#include "node_debug.h"
#include "node_errors.h"
#include "node_external_reference.h"
#include "simdutf.h"
#include "string_bytes.h"
#include "util.h"
#include "v8-fast-api-calls.h"
#include "v8.h"

#include <algorithm>
#include <cstdint>
#include <cstring>

namespace node {
namespace encoding_binding {

using v8::ArrayBuffer;
using v8::ArrayBufferBase;
using v8::ArrayBufferView;
using v8::BackingStore;
using v8::BackingStoreInitializationMode;
using v8::BackingStoreOnFailureMode;
using v8::CFunction;
using v8::Context;
using v8::FastApiCallbackOptions;
using v8::FastOneByteString;
using v8::FunctionCallbackInfo;
using v8::HandleScope;
using v8::Isolate;
using v8::Local;
using v8::Object;
using v8::ObjectTemplate;
using v8::SharedArrayBuffer;
using v8::SnapshotCreator;
using v8::String;
using v8::Uint8Array;
using v8::Value;

void BindingData::MemoryInfo(MemoryTracker* tracker) const {
  tracker->TrackField("encode_into_results_buffer",
                      encode_into_results_buffer_);
}

BindingData::BindingData(Realm* realm,
                         Local<Object> object,
                         InternalFieldInfo* info)
    : SnapshotableObject(realm, object, type_int),
      encode_into_results_buffer_(
          realm->isolate(),
          kEncodeIntoResultsLength,
          MAYBE_FIELD_PTR(info, encode_into_results_buffer)) {
  if (info == nullptr) {
    object
        ->Set(realm->context(),
              FIXED_ONE_BYTE_STRING(realm->isolate(), "encodeIntoResults"),
              encode_into_results_buffer_.GetJSArray())
        .Check();
  } else {
    encode_into_results_buffer_.Deserialize(realm->context());
  }
  encode_into_results_buffer_.MakeWeak();
}

bool BindingData::PrepareForSerialization(Local<Context> context,
                                          SnapshotCreator* creator) {
  DCHECK_NULL(internal_field_info_);
  internal_field_info_ = InternalFieldInfoBase::New<InternalFieldInfo>(type());
  internal_field_info_->encode_into_results_buffer =
      encode_into_results_buffer_.Serialize(context, creator);
  // Return true because we need to maintain the reference to the binding from
  // JS land.
  return true;
}

InternalFieldInfoBase* BindingData::Serialize(int index) {
  return TakeInternalFieldInfo(index, &internal_field_info_);
}

namespace {
constexpr int MAX_SIZE_FOR_STACK_ALLOC = 4096;

constexpr bool isSurrogatePair(uint16_t lead, uint16_t trail) {
  return (lead & 0xfc00) == 0xd800 && (trail & 0xfc00) == 0xdc00;
}

struct EncodeIntoResult {
  size_t read;
  size_t written;
};

inline EncodeIntoResult EncodeOneByteInto(const char* src,
                                          size_t src_len,
                                          char* dst,
                                          size_t dst_len) {
  size_t limit = std::min(src_len, dst_len);
  size_t read = 0;
  size_t written = 0;

  if (limit <= 512) {
    while (read + 32 <= limit) {
      uint64_t v0, v1, v2, v3;
      memcpy(&v0, src + read, 8);
      memcpy(&v1, src + read + 8, 8);
      memcpy(&v2, src + read + 16, 8);
      memcpy(&v3, src + read + 24, 8);
      if (((v0 | v1 | v2 | v3) & UINT64_C(0x8080808080808080)) != 0) break;
      memcpy(dst + read, &v0, 8);
      memcpy(dst + read + 8, &v1, 8);
      memcpy(dst + read + 16, &v2, 8);
      memcpy(dst + read + 24, &v3, 8);
      read += 32;
    }
    while (read + 8 <= limit) {
      uint64_t chunk;
      memcpy(&chunk, src + read, 8);
      if ((chunk & UINT64_C(0x8080808080808080)) != 0) break;
      memcpy(dst + read, &chunk, 8);
      read += 8;
    }
    while (read < limit && static_cast<uint8_t>(src[read]) < 0x80) {
      dst[read] = src[read];
      read++;
    }
    written = read;
    if (read == limit) {
      return {read, written};
    }
  } else {
    simdutf::result res = simdutf::validate_ascii_with_errors(src, limit);
    read = written = res.count;
    if (read != 0) {
      memcpy(dst, src, read);
    }
    if (read == limit) {
      return {read, written};
    }
  }

  while (read < src_len) {
    size_t dst_rem = dst_len - written;
    size_t max_chars = std::min(src_len - read, dst_rem >> 1);
    if (max_chars < 32) break;
    size_t w =
        simdutf::convert_latin1_to_utf8(src + read, max_chars, dst + written);
    read += max_chars;
    written += w;
  }

  while (read < src_len && written < dst_len) {
    uint8_t c = static_cast<uint8_t>(src[read]);
    if (c < 0x80) {
      dst[written++] = static_cast<char>(c);
    } else {
      if (written + 2 > dst_len) break;
      dst[written++] = static_cast<char>(0xC0 | (c >> 6));
      dst[written++] = static_cast<char>(0x80 | (c & 0x3F));
    }
    read++;
  }

  return {read, written};
}

inline EncodeIntoResult EncodeTwoByteInto(const char16_t* src,
                                          size_t src_len,
                                          char* dst,
                                          size_t dst_len) {
  size_t read = 0;
  size_t written = 0;

  while (read < src_len) {
    size_t dst_rem = dst_len - written;
    size_t max_chars = std::min(src_len - read, dst_rem / 3);
    if (max_chars < 16) break;
    if (read + max_chars < src_len &&
        isSurrogatePair(src[read + max_chars - 1], src[read + max_chars])) {
      max_chars--;
      if (max_chars < 16) break;
    }
    simdutf::result res = simdutf::convert_utf16_to_utf8_with_errors(
        src + read, max_chars, dst + written);
    if (res.error == simdutf::SUCCESS) {
      read += max_chars;
      written += res.count;
    } else {
      written += simdutf::utf8_length_from_utf16(src + read, res.count);
      dst[written++] = '\xEF';
      dst[written++] = '\xBF';
      dst[written++] = '\xBD';
      read += res.count + 1;
    }
  }

  while (read < src_len && written < dst_len) {
    uint16_t c = static_cast<uint16_t>(src[read]);
    if (c < 0x80) {
      dst[written++] = static_cast<char>(c);
      read++;
    } else if (c < 0x800) {
      if (written + 2 > dst_len) break;
      dst[written++] = static_cast<char>(0xC0 | (c >> 6));
      dst[written++] = static_cast<char>(0x80 | (c & 0x3F));
      read++;
    } else if ((c & 0xF800) != 0xD800) {
      if (written + 3 > dst_len) break;
      dst[written++] = static_cast<char>(0xE0 | (c >> 12));
      dst[written++] = static_cast<char>(0x80 | ((c >> 6) & 0x3F));
      dst[written++] = static_cast<char>(0x80 | (c & 0x3F));
      read++;
    } else if ((c & 0xFC00) == 0xD800 && read + 1 < src_len &&
               (static_cast<uint16_t>(src[read + 1]) & 0xFC00) == 0xDC00) {
      if (written + 4 > dst_len) break;
      uint32_t cp = ((static_cast<uint32_t>(c) - 0xD800) << 10) +
                    (static_cast<uint32_t>(src[read + 1]) - 0xDC00) + 0x10000;
      dst[written++] = static_cast<char>(0xF0 | (cp >> 18));
      dst[written++] = static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
      dst[written++] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
      dst[written++] = static_cast<char>(0x80 | (cp & 0x3F));
      read += 2;
    } else {
      if (written + 3 > dst_len) break;
      dst[written++] = '\xEF';
      dst[written++] = '\xBF';
      dst[written++] = '\xBD';
      read++;
    }
  }

  return {read, written};
}
}  // namespace

void BindingData::Deserialize(Local<Context> context,
                              Local<Object> holder,
                              int index,
                              InternalFieldInfoBase* info) {
  DCHECK_IS_SNAPSHOT_SLOT(index);
  Realm::DeserializeBindingData<BindingData>(
      context, holder, static_cast<InternalFieldInfo*>(info));
}

int32_t BindingData::FastEncodeInto(Local<Object> receiver,
                                    const FastOneByteString& source,
                                    Local<Value> dest_val,
                                    // NOLINTNEXTLINE(runtime/references)
                                    FastApiCallbackOptions& options) {
  TRACK_V8_FAST_API_CALL("encoding.encodeInto");
  CHECK(dest_val->IsUint8Array());

  HandleScope handle_scope(options.isolate);
  Local<Uint8Array> dest = dest_val.As<Uint8Array>();
  size_t dest_length = dest->ByteLength();
  if (source.length == 0 || dest_length == 0) return 0;

  EncodeIntoResult result;
  if (dest->HasBuffer()) {
    Local<ArrayBufferBase> buf = dest->GetBuffer();
    // Throw before `source` is read, as creating the error may trigger a GC.
    if (buf->IsImmutable()) [[unlikely]] {
      THROW_ERR_INVALID_ARG_VALUE(
          options.isolate,
          "The 'dest' argument must not be backed by an immutable "
          "ArrayBuffer");
      return 0;
    }
    void* ab_data = buf->Data();
    if (ab_data == nullptr) return 0;
    char* write_result = static_cast<char*>(ab_data) + dest->ByteOffset();
    result = EncodeOneByteInto(
        source.data, source.length, write_result, dest_length);
  } else {
    // Encode into stack storage before calling GetBuffer(), which allocates
    // on the V8 heap and could trigger GC, invalidating source.data.
    MaybeStackBuffer<char, 64> stack_out(dest_length);
    result = EncodeOneByteInto(
        source.data, source.length, stack_out.out(), dest_length);
    Local<ArrayBufferBase> buf = dest->GetBuffer();
    void* ab_data = buf->Data();
    if (ab_data == nullptr) return 0;
    if (result.written != 0) {
      memcpy(static_cast<char*>(ab_data) + dest->ByteOffset(),
             stack_out.out(),
             result.written);
    }
  }
  DCHECK_LE(result.written, dest_length);

  static_assert(String::kMaxLength <= INT32_MAX / 4);
  if (result.read == result.written) {
    return static_cast<int32_t>(result.written);
  }

  BindingData* binding_data = FromJSObject<BindingData>(receiver);
  binding_data->encode_into_results_buffer_[0] =
      static_cast<uint32_t>(result.read);
  binding_data->encode_into_results_buffer_[1] =
      static_cast<uint32_t>(result.written);
  return -1;
}

static const CFunction fast_encode_into(
    CFunction::Make(BindingData::FastEncodeInto));

void BindingData::EncodeInto(const FunctionCallbackInfo<Value>& args) {
  CHECK_GE(args.Length(), 2);
  CHECK(args[0]->IsString());
  CHECK(args[1]->IsUint8Array());

  Isolate* isolate = args.GetIsolate();
  Local<String> source = args[0].As<String>();
  Local<Uint8Array> dest = args[1].As<Uint8Array>();

  size_t dest_length = dest->ByteLength();
  if (source->Length() == 0 || dest_length == 0) {
    args.GetReturnValue().Set(0);
    return;
  }

  Local<ArrayBufferBase> buf = dest->GetBuffer();
  if (buf->IsImmutable()) [[unlikely]] {
    THROW_ERR_INVALID_ARG_VALUE(
        isolate,
        "The 'dest' argument must not be backed by an immutable ArrayBuffer");
    return;
  }
  void* ab_data = buf->Data();
  if (ab_data == nullptr) {
    args.GetReturnValue().Set(0);
    return;
  }

  char* write_result = static_cast<char*>(ab_data) + dest->ByteOffset();
  EncodeIntoResult result;
  {
    StringValueView view(isolate, source);
    if (view.is_one_byte()) {
      result = EncodeOneByteInto(reinterpret_cast<const char*>(view.data8()),
                                 view.length(),
                                 write_result,
                                 dest_length);
    } else {
      result =
          EncodeTwoByteInto(reinterpret_cast<const char16_t*>(view.data16()),
                            view.length(),
                            write_result,
                            dest_length);
    }
  }
  DCHECK_LE(result.written, dest_length);

  static_assert(String::kMaxLength <= INT32_MAX / 4);
  if (result.read == result.written) {
    args.GetReturnValue().Set(static_cast<int32_t>(result.written));
    return;
  }

  BindingData* binding_data = Realm::GetBindingData<BindingData>(args);
  binding_data->encode_into_results_buffer_[0] =
      static_cast<uint32_t>(result.read);
  binding_data->encode_into_results_buffer_[1] =
      static_cast<uint32_t>(result.written);
  args.GetReturnValue().Set(-1);
}

// Encode a single string to a UTF-8 Uint8Array (not Buffer).
// Used in TextEncoder.prototype.encode.
// If a scratch Uint8Array is passed and the output fits in it, the bytes are
// written there and the byte count is returned instead.
void BindingData::EncodeUtf8String(const FunctionCallbackInfo<Value>& args) {
  Isolate* isolate = args.GetIsolate();
  CHECK_GE(args.Length(), 1);
  CHECK(args[0]->IsString());

  Local<String> source = args[0].As<String>();
  size_t length = source->Length();

  char* scratch = nullptr;
  size_t scratch_length = 0;
  if (args.Length() > 1) {
    CHECK(args[1]->IsUint8Array());
    Local<Uint8Array> dest = args[1].As<Uint8Array>();
    Local<ArrayBufferBase> buf = dest->GetBuffer();
    if (buf->Data() != nullptr) {
      scratch = static_cast<char*>(buf->Data()) + dest->ByteOffset();
      scratch_length = dest->ByteLength();
    }
  }

  // For small strings, use the V8 path.
  static constexpr size_t kSmallStringThreshold = 32;
  if (scratch == nullptr && length <= kSmallStringThreshold) {
    size_t utf8_len = source->Utf8LengthV2(isolate);
    std::unique_ptr<BackingStore> bs = ArrayBuffer::NewBackingStore(
        isolate,
        utf8_len,
        BackingStoreInitializationMode::kUninitialized,
        BackingStoreOnFailureMode::kReturnNull);

    if (!bs) [[unlikely]] {
      THROW_ERR_MEMORY_ALLOCATION_FAILED(isolate);
      return;
    }

    source->WriteUtf8V2(isolate,
                        static_cast<char*>(bs->Data()),
                        bs->MaxByteLength(),
                        String::WriteFlags::kReplaceInvalidUtf8);
    Local<ArrayBuffer> ab = ArrayBuffer::New(isolate, std::move(bs));
    args.GetReturnValue().Set(Uint8Array::New(ab, 0, utf8_len));
    return;
  }

  size_t utf8_length = 0;

  // Inspect the string's flat content directly to determine the encoding and
  // the exact UTF-8 output size, without copying it out of the V8 heap.
  //
  // StringValueView holds a DisallowGarbageCollection scope, so it must be
  // released before allocating the backing store below. Flattening is cached
  // on the string, so re-acquiring the view for the conversion pass is cheap.
  bool is_one_byte;
  bool is_ascii = false;
  bool has_surrogates = false;
  {
    StringValueView view(isolate, source);
    is_one_byte = view.is_one_byte();
    if (is_one_byte) {
      auto data = reinterpret_cast<const char*>(view.data8());
      utf8_length = simdutf::utf8_length_from_latin1(data, length);
      is_ascii = (utf8_length == length);
    } else {
      auto data = reinterpret_cast<const char16_t*>(view.data16());
      simdutf::result res =
          simdutf::utf8_length_from_utf16_with_replacement(data, length);
      utf8_length = res.count;
      has_surrogates = (res.error != simdutf::SUCCESS);
    }
  }

  const bool use_scratch = scratch != nullptr && utf8_length <= scratch_length;
  std::unique_ptr<BackingStore> bs;
  char* out = scratch;
  if (!use_scratch) {
    bs = ArrayBuffer::NewBackingStore(
        isolate,
        utf8_length,
        BackingStoreInitializationMode::kUninitialized,
        BackingStoreOnFailureMode::kReturnNull);
    if (!bs) [[unlikely]] {
      THROW_ERR_MEMORY_ALLOCATION_FAILED(isolate);
      return;
    }
    out = static_cast<char*>(bs->Data());
  }
  {
    StringValueView view(isolate, source);
    if (is_one_byte) {
      auto data = reinterpret_cast<const char*>(view.data8());
      if (is_ascii) {
        memcpy(out, data, length);
      } else {
        [[maybe_unused]] size_t written =
            simdutf::convert_latin1_to_utf8(data, length, out);
        DCHECK_EQ(written, utf8_length);
      }
    } else {
      auto data = reinterpret_cast<const char16_t*>(view.data16());
      if (!has_surrogates) {
        [[maybe_unused]] size_t written =
            simdutf::convert_valid_utf16_to_utf8(data, length, out);
        DCHECK_EQ(written, utf8_length);
      } else {
        size_t pos = 0;
        size_t written = 0;
        while (pos < length) {
          simdutf::result res = simdutf::convert_utf16_to_utf8_with_errors(
              data + pos, length - pos, out + written);
          if (res.error == simdutf::SUCCESS) {
            written += res.count;
            break;
          }
          written += simdutf::utf8_length_from_utf16(data + pos, res.count);
          out[written++] = '\xEF';
          out[written++] = '\xBF';
          out[written++] = '\xBD';
          pos += res.count + 1;
        }
        DCHECK_EQ(written, utf8_length);
      }
    }
  }
  if (use_scratch) {
    args.GetReturnValue().Set(static_cast<uint32_t>(utf8_length));
    return;
  }
  Local<ArrayBuffer> ab = ArrayBuffer::New(isolate, std::move(bs));
  args.GetReturnValue().Set(Uint8Array::New(ab, 0, utf8_length));
}

// Convert the input into an encoded string
void BindingData::DecodeUTF8(const FunctionCallbackInfo<Value>& args) {
  Isolate* isolate = args.GetIsolate();
  CHECK_GE(args.Length(), 1);

  Local<Value> input = args[0];
  bool is_shared = false;
  const char* data = nullptr;
  size_t length = 0;
  char stack_buf[64];

  if (input->IsArrayBufferView()) {
    Local<ArrayBufferView> view = input.As<ArrayBufferView>();
    length = view->ByteLength();
    if (length == 0) {
      args.GetReturnValue().SetEmptyString();
      return;
    }
    if (view->HasBuffer()) {
      Local<ArrayBufferBase> ab = view->GetBuffer();
      void* ab_data = ab->Data();
      if (ab_data == nullptr) {
        args.GetReturnValue().SetEmptyString();
        return;
      }
      is_shared = ab->IsSharedArrayBuffer();
      data = static_cast<const char*>(ab_data) + view->ByteOffset();
    } else if (length <= sizeof(stack_buf)) {
      view->CopyContents(stack_buf, length);
      data = stack_buf;
    } else {
      Local<ArrayBufferBase> ab = view->GetBuffer();
      void* ab_data = ab->Data();
      if (ab_data == nullptr) {
        args.GetReturnValue().SetEmptyString();
        return;
      }
      is_shared = ab->IsSharedArrayBuffer();
      data = static_cast<const char*>(ab_data) + view->ByteOffset();
    }
  } else if (input->IsArrayBuffer()) {
    Local<ArrayBuffer> ab = input.As<ArrayBuffer>();
    length = ab->ByteLength();
    void* ab_data = ab->Data();
    if (length == 0 || ab_data == nullptr) {
      args.GetReturnValue().SetEmptyString();
      return;
    }
    data = static_cast<const char*>(ab_data);
  } else if (input->IsSharedArrayBuffer()) {
    Local<SharedArrayBuffer> sab = input.As<SharedArrayBuffer>();
    length = sab->ByteLength();
    if (length == 0) {
      args.GetReturnValue().SetEmptyString();
      return;
    }
    is_shared = true;
    data = static_cast<const char*>(sab->Data());
  } else {
    return node::THROW_ERR_INVALID_ARG_TYPE(
        isolate,
        "The \"list\" argument must be an instance of SharedArrayBuffer, "
        "ArrayBuffer or ArrayBufferView.");
  }

  bool ignore_bom = args[1]->IsTrue();
  bool has_fatal = args[2]->IsTrue();

  MaybeStackBuffer<char, MAX_SIZE_FOR_STACK_ALLOC> data_copy;
  if (is_shared) {
    data_copy.AllocateSufficientStorage(length);
    memcpy(data_copy.out(), data, length);
    data = data_copy.out();
  }

  if (!ignore_bom && length >= 3 && static_cast<uint8_t>(data[0]) == 0xEF &&
      static_cast<uint8_t>(data[1]) == 0xBB &&
      static_cast<uint8_t>(data[2]) == 0xBF) {
    data += 3;
    length -= 3;
    if (length == 0) {
      args.GetReturnValue().SetEmptyString();
      return;
    }
  }

  Local<Value> ret;
  v8::MaybeLocal<Value> encoded =
      has_fatal ? StringBytes::EncodeFatalUtf8(isolate, data, length)
                : StringBytes::Encode(isolate, data, length, UTF8);
  if (encoded.ToLocal(&ret)) {
    args.GetReturnValue().Set(ret);
  }
}

void BindingData::ToASCII(const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);
  CHECK_GE(args.Length(), 1);
  CHECK(args[0]->IsString());

  Utf8Value input(env->isolate(), args[0]);
  auto out = ada::idna::to_ascii(input.ToStringView());
  Local<Value> ret;
  if (ToV8Value(env->context(), out, env->isolate()).ToLocal(&ret)) {
    args.GetReturnValue().Set(ret);
  }
}

void BindingData::ToUnicode(const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);
  CHECK_GE(args.Length(), 1);
  CHECK(args[0]->IsString());

  Utf8Value input(env->isolate(), args[0]);
  auto out = ada::idna::to_unicode(input.ToStringView());
  Local<Value> ret;
  if (ToV8Value(env->context(), out, env->isolate()).ToLocal(&ret)) {
    args.GetReturnValue().Set(ret);
  }
}

void BindingData::CreatePerIsolateProperties(IsolateData* isolate_data,
                                             Local<ObjectTemplate> target) {
  Isolate* isolate = isolate_data->isolate();
  SetFastMethod(isolate, target, "encodeInto", EncodeInto, &fast_encode_into);
  SetMethod(isolate, target, "encodeUtf8String", EncodeUtf8String);
  SetMethodNoSideEffect(isolate, target, "decodeUTF8", DecodeUTF8);
  SetMethodNoSideEffect(isolate, target, "toASCII", ToASCII);
  SetMethodNoSideEffect(isolate, target, "toUnicode", ToUnicode);
}

void BindingData::CreatePerContextProperties(Local<Object> target,
                                             Local<Value> unused,
                                             Local<Context> context,
                                             void* priv) {
  Realm* realm = Realm::GetCurrent(context);
  realm->AddBindingData<BindingData>(target);
}

void BindingData::RegisterTimerExternalReferences(
    ExternalReferenceRegistry* registry) {
  registry->Register(EncodeInto);
  registry->Register(fast_encode_into);
  registry->Register(EncodeUtf8String);
  registry->Register(DecodeUTF8);
  registry->Register(ToASCII);
  registry->Register(ToUnicode);
}

}  // namespace encoding_binding
}  // namespace node

NODE_BINDING_CONTEXT_AWARE_INTERNAL(
    encoding_binding,
    node::encoding_binding::BindingData::CreatePerContextProperties)
NODE_BINDING_PER_ISOLATE_INIT(
    encoding_binding,
    node::encoding_binding::BindingData::CreatePerIsolateProperties)
NODE_BINDING_EXTERNAL_REFERENCE(
    encoding_binding,
    node::encoding_binding::BindingData::RegisterTimerExternalReferences)
