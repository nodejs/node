#include "env-inl.h"
#include "node_errors.h"
#include "node_external_reference.h"
#include "util-inl.h"
#include "v8.h"

#include "igname/igname.hpp"

#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace node {
namespace yaml {

using v8::Array;
using v8::Boolean;
using v8::Context;
using v8::FunctionCallbackInfo;
using v8::Isolate;
using v8::JSON;
using v8::Local;
using v8::LocalVector;
using v8::Name;
using v8::NewStringType;
using v8::Null;
using v8::Number;
using v8::Object;
using v8::String;
using v8::Value;

namespace {

// Nesting limit of collections, which bounds the recursion of the parser.
constexpr uint32_t kMaxDepth = 1000;
// Limit of the text of a collection used as a mapping key. Aliases can make
// a small key expand to a huge text.
constexpr int kMaxKeyLength = 1024;
// Mappings with more keys than this use a hash table to find duplicates.
constexpr size_t kLinearKeySearch = 16;

// Returns the first character of `text` that is outside of the printable
// characters of YAML 1.2 (DEL, the C1 control characters other than NEL,
// U+FFFE and U+FFFF), or 0. The parser already rejects the C0 control
// characters.
uint32_t FindNonPrintable(std::string_view text) {
  const size_t length = text.size();
  for (size_t i = 0; i < length; i++) {
    const uint8_t c = static_cast<uint8_t>(text[i]);
    if (c < 0x7F) continue;
    if (c == 0x7F) return c;
    if (c == 0xC2 && i + 1 < length) {
      const uint8_t next = static_cast<uint8_t>(text[i + 1]);
      if (next >= 0x80 && next <= 0x9F && next != 0x85) return next;
    } else if (c == 0xEF && i + 2 < length &&
               static_cast<uint8_t>(text[i + 1]) == 0xBF) {
      const uint8_t last = static_cast<uint8_t>(text[i + 2]);
      if (last == 0xBE) return 0xFFFE;
      if (last == 0xBF) return 0xFFFF;
    }
  }
  return 0;
}

constexpr std::string_view kScalarTags[] = {
    "str", "int", "float", "bool", "null"};

// Builds JavaScript values from the events of the parser, without an
// intermediate tree. The children of the collections being read are kept on
// two stacks, and each collection is created when it ends.
class ValueBuilder : public igname::BaseHandler {
 public:
  ValueBuilder(Isolate* isolate, Local<Context> context)
      : isolate_(isolate),
        context_(context),
        names_(isolate),
        values_(isolate),
        anchored_(isolate) {}

  bool OnDocumentStart(bool) {
    // The start of a document has no position: a second document is reported
    // at its first node.
    extra_document_ = !values_.empty();
    return true;
  }

  bool OnSequenceStart(igname::CollectionStyle, const igname::NodeInfo& info) {
    return StartCollection(false, info);
  }

  bool OnMappingStart(igname::CollectionStyle, const igname::NodeInfo& info) {
    return StartCollection(true, info);
  }

  bool OnSequenceEnd() {
    Frame frame = std::move(frames_.back());
    frames_.pop_back();
    const size_t length = values_.size() - frame.values_start;
    Local<Value>* items = values_.data() + frame.values_start;
    Local<Value> result;
    if (frame.eager) {
      // The array exists since the start of the sequence: an alias inside
      // the sequence may refer to it.
      Local<Array> array = values_[frame.values_start - 1].As<Array>();
      for (size_t i = 0; i < length; i++) {
        if (array
                ->CreateDataProperty(
                    context_, static_cast<uint32_t>(i), items[i])
                .IsNothing()) {
          return false;
        }
      }
      result = array;
      values_.resize(frame.values_start - 1);
    } else {
      result = Array::New(isolate_, items, length);
      values_.resize(frame.values_start);
    }
    return AddNode(result, frame.mark);
  }

  bool OnMappingEnd() {
    Frame frame = std::move(frames_.back());
    frames_.pop_back();
    const size_t length = values_.size() - frame.values_start;
    Local<Name>* names = names_.data() + frame.names_start;
    Local<Value>* values = values_.data() + frame.values_start;
    // An anchored mapping exists since its start: an alias inside the mapping
    // may refer to it.
    Local<Object> object = frame.eager
                               ? values_[frame.values_start - 1].As<Object>()
                               : Object::New(isolate_);
    // The properties are defined on the object, so that accessors and
    // read-only properties of Object.prototype are not involved. Adding them
    // one by one keeps the object in fast mode, unlike the Object::New()
    // overload that takes the names and the values.
    for (size_t i = 0; i < length; i++) {
      if (object->CreateDataProperty(context_, names[i], values[i])
              .IsNothing()) {
        return false;
      }
    }
    values_.resize(frame.values_start - (frame.eager ? 1 : 0));
    names_.resize(frame.names_start);
    return AddNode(object, frame.mark);
  }

  bool OnScalar(std::string_view text,
                igname::ScalarStyle style,
                const igname::NodeInfo& info) {
    if (extra_document_) return FailExtraDocument(info.mark);
    // Quoted scalars may hold any character other than the C0 control
    // characters. Plain and block scalars are limited to printable ones.
    if (style != igname::ScalarStyle::kSingleQuoted &&
        style != igname::ScalarStyle::kDoubleQuoted) {
      const uint32_t c = FindNonPrintable(text);
      if (c != 0) {
        char hex[16];
        snprintf(hex, sizeof(hex), "%x", c);
        return Fail(
            info.mark,
            std::string("Character U+") + hex + " is not allowed in YAML");
      }
    }

    igname::ScalarValue scalar;
    switch (igname::ResolveScalar(text, style, info.tag, &scalar)) {
      case igname::ResolveStatus::kOk:
        break;
      case igname::ResolveStatus::kInvalid:
        return Fail(
            info.mark,
            "\"" + std::string(text) + "\" is not " + TagTypeName(info.tag));
      case igname::ResolveStatus::kUnknownTag:
        if (IsCoreTag(info.tag, "map") || IsCoreTag(info.tag, "seq")) {
          return Fail(info.mark,
                      "Tag " + std::string(info.tag) +
                          " cannot be applied to a scalar");
        }
        break;
    }

    // The common case of a mapping key: a string without an anchor. Keys are
    // internalized, which ToV8Value() does not do.
    if (scalar.kind == igname::ScalarKind::kString && info.anchor.empty() &&
        ExpectsKey()) {
      Local<String> name;
      if (!NewKey(text).ToLocal(&name)) return false;
      return AddKey(name, info.mark);
    }

    Local<Value> value;
    switch (scalar.kind) {
      case igname::ScalarKind::kNull:
        value = Null(isolate_);
        break;
      case igname::ScalarKind::kBool:
        value = Boolean::New(isolate_, scalar.boolean);
        break;
      case igname::ScalarKind::kInt:
        value =
            Number::New(isolate_,
                        scalar.overflow ? scalar.number
                                        : static_cast<double>(scalar.integer));
        break;
      case igname::ScalarKind::kFloat:
        value = Number::New(isolate_, scalar.number);
        break;
      case igname::ScalarKind::kString:
        if (!ToV8Value(context_, text, isolate_).ToLocal(&value)) return false;
        break;
    }
    if (!info.anchor.empty()) SetAnchor(info.anchor, value);
    return AddNode(value, info.mark);
  }

  bool OnAlias(std::string_view name, const igname::Mark& mark) {
    if (extra_document_) return FailExtraDocument(mark);
    auto it = anchors_.find(std::string(name));
    if (it == anchors_.end()) {
      return Fail(mark, "Unknown anchor \"" + std::string(name) + "\"");
    }
    return AddNode(anchored_[it->second], mark);
  }

  // The value of the document, if the input has one.
  bool has_document() const { return !values_.empty(); }
  Local<Value> document() const { return values_[0]; }

  // Set when a handler stopped the parser because the input is invalid, as
  // opposed to a pending JavaScript exception.
  bool failed() const { return failed_; }
  const std::string& message() const { return message_; }
  const igname::Mark& mark() const { return mark_; }

 private:
  struct Frame {
    bool mapping;
    // Whether the next node of the mapping is a key.
    bool expect_key;
    // Whether the collection was created when it started, because it has an
    // anchor. It is then the value below `values_start`.
    bool eager;
    size_t names_start;
    size_t values_start;
    igname::Mark mark;
    // Identity hashes of the keys, for mappings with many keys.
    std::unique_ptr<std::unordered_multimap<int, size_t>> seen;
  };

  static bool IsCoreTag(std::string_view tag, std::string_view name) {
    return tag.size() == igname::kCoreTagPrefix.size() + name.size() &&
           tag.starts_with(igname::kCoreTagPrefix) && tag.ends_with(name);
  }

  static const char* TagTypeName(std::string_view tag) {
    if (IsCoreTag(tag, "int")) return "an integer";
    if (IsCoreTag(tag, "float")) return "a float";
    if (IsCoreTag(tag, "bool")) return "a boolean";
    return "null";
  }

  bool Fail(const igname::Mark& mark, std::string message) {
    failed_ = true;
    message_ = std::move(message);
    mark_ = mark;
    return false;
  }

  bool FailExtraDocument(const igname::Mark& mark) {
    return Fail(mark, "The input holds more than one document");
  }

  bool ExpectsKey() const {
    return !frames_.empty() && frames_.back().mapping &&
           frames_.back().expect_key;
  }

  // Property names are internalized, so that duplicate keys are found by
  // comparing identities. V8 returns an empty handle without an exception
  // for a text that is too long for a string.
  v8::MaybeLocal<String> NewKey(std::string_view text) {
    if (text.size() >= static_cast<size_t>(String::kMaxLength)) [[unlikely]] {
      ThrowErrStringTooLong(isolate_);
      return {};
    }
    return String::NewFromUtf8(isolate_,
                               text.data(),
                               NewStringType::kInternalized,
                               static_cast<int>(text.size()));
  }

  void SetAnchor(std::string_view name, Local<Value> value) {
    anchors_[std::string(name)] = anchored_.size();
    anchored_.push_back(value);
  }

  bool StartCollection(bool mapping, const igname::NodeInfo& info) {
    if (extra_document_) return FailExtraDocument(info.mark);
    if (info.tag.starts_with(igname::kCoreTagPrefix)) {
      const std::string_view name =
          info.tag.substr(igname::kCoreTagPrefix.size());
      bool mismatch = name == (mapping ? "seq" : "map");
      for (const std::string_view scalar_tag : kScalarTags) {
        if (name == scalar_tag) mismatch = true;
      }
      if (mismatch) {
        return Fail(info.mark,
                    "Tag " + std::string(info.tag) +
                        " cannot be applied to a " +
                        (mapping ? "mapping" : "sequence"));
      }
    }
    const bool eager = !info.anchor.empty();
    if (eager) {
      Local<Value> value;
      if (mapping) {
        value = Object::New(isolate_);
      } else {
        value = Array::New(isolate_);
      }
      SetAnchor(info.anchor, value);
      values_.push_back(value);
    }
    frames_.push_back(Frame{mapping,
                            mapping,
                            eager,
                            names_.size(),
                            values_.size(),
                            info.mark,
                            nullptr});
    return true;
  }

  // Adds a complete node to the collection being read, as a key or a value,
  // or as a document when there is none.
  bool AddNode(Local<Value> value, const igname::Mark& mark) {
    if (!ExpectsKey()) {
      values_.push_back(value);
      if (!frames_.empty() && frames_.back().mapping) {
        frames_.back().expect_key = true;
      }
      return true;
    }
    Local<String> name;
    if (!KeyToString(value, mark).ToLocal(&name)) return false;
    return AddKey(name, mark);
  }

  // Mapping keys become property names: scalars as their string form,
  // collections as their JSON text, with numbers in their string form too so
  // that NaN and the infinities do not all become null.
  v8::MaybeLocal<String> KeyToString(Local<Value> value,
                                     const igname::Mark& mark) {
    Local<String> text;
    if (value->IsObject()) {
      std::string json;
      int budget = kMaxKeyLength;
      if (!AppendKeyJSON(value, &json, &budget)) {
        if (budget < 0) {
          Fail(mark,
               "A collection key must not exceed " +
                   std::to_string(kMaxKeyLength) + " characters");
        }
        return {};
      }
      return NewKey(json);
    }
    if (!value->ToString(context_).ToLocal(&text)) return {};
    Utf8Value utf8(isolate_, text);
    return NewKey(utf8.ToStringView());
  }

  bool AppendKeyText(Local<String> part, std::string* out, int* budget) {
    *budget -= part->Length();
    if (*budget < 0) return false;
    Utf8Value utf8(isolate_, part);
    out->append(*utf8, utf8.length());
    return true;
  }

  bool AppendKeyText(char c, std::string* out, int* budget) {
    if (--*budget < 0) return false;
    out->push_back(c);
    return true;
  }

  // Returns false with a negative budget when the text is too long, and with
  // a pending exception otherwise.
  bool AppendKeyJSON(Local<Value> value, std::string* out, int* budget) {
    if (!value->IsObject()) {
      Local<String> text;
      if (value->IsNumber()) {
        if (!value->ToString(context_).ToLocal(&text)) return false;
      } else if (!JSON::Stringify(context_, value).ToLocal(&text)) {
        return false;
      }
      return AppendKeyText(text, out, budget);
    }
    if (value->IsArray()) {
      Local<Array> array = value.As<Array>();
      if (!AppendKeyText('[', out, budget)) return false;
      for (uint32_t i = 0; i < array->Length(); i++) {
        Local<Value> item;
        if (i > 0 && !AppendKeyText(',', out, budget)) return false;
        if (!array->Get(context_, i).ToLocal(&item) ||
            !AppendKeyJSON(item, out, budget)) {
          return false;
        }
      }
      return AppendKeyText(']', out, budget);
    }
    Local<Object> object = value.As<Object>();
    Local<Array> keys;
    if (!object->GetOwnPropertyNames(context_).ToLocal(&keys)) return false;
    if (!AppendKeyText('{', out, budget)) return false;
    for (uint32_t i = 0; i < keys->Length(); i++) {
      Local<Value> key;
      Local<String> key_string;
      Local<String> key_text;
      Local<Value> item;
      if (i > 0 && !AppendKeyText(',', out, budget)) return false;
      if (!keys->Get(context_, i).ToLocal(&key) ||
          !key->ToString(context_).ToLocal(&key_string) ||
          !JSON::Stringify(context_, key_string).ToLocal(&key_text) ||
          !AppendKeyText(key_text, out, budget) ||
          !AppendKeyText(':', out, budget) ||
          !object->Get(context_, key).ToLocal(&item) ||
          !AppendKeyJSON(item, out, budget)) {
        return false;
      }
    }
    return AppendKeyText('}', out, budget);
  }

  // `name` is internalized, so equal keys are the same object.
  bool AddKey(Local<String> name, const igname::Mark& mark) {
    Frame& frame = frames_.back();
    const size_t count = names_.size() - frame.names_start;
    bool duplicate = false;
    if (count < kLinearKeySearch) {
      for (size_t i = frame.names_start; i < names_.size(); i++) {
        if (names_[i] == name) {
          duplicate = true;
          break;
        }
      }
    } else {
      if (!frame.seen) {
        frame.seen = std::make_unique<std::unordered_multimap<int, size_t>>();
        for (size_t i = frame.names_start; i < names_.size(); i++) {
          frame.seen->emplace(names_[i]->GetIdentityHash(), i);
        }
      }
      const int hash = name->GetIdentityHash();
      auto range = frame.seen->equal_range(hash);
      for (auto it = range.first; it != range.second; ++it) {
        if (names_[it->second] == name) {
          duplicate = true;
          break;
        }
      }
      if (!duplicate) frame.seen->emplace(hash, names_.size());
    }
    if (duplicate) {
      Utf8Value utf8(isolate_, name);
      return Fail(mark,
                  "Duplicate mapping key \"" +
                      std::string(*utf8, utf8.length()) + "\"");
    }
    names_.push_back(name);
    frame.expect_key = false;
    return true;
  }

  Isolate* isolate_;
  Local<Context> context_;
  std::vector<Frame> frames_;
  // Keys and values of the collections being read. A frame owns the entries
  // from its `names_start` and `values_start`. Below the first frame,
  // `values_` holds the document.
  LocalVector<Name> names_;
  LocalVector<Value> values_;
  // Anchors of the document, as indexes in `anchored_`.
  std::unordered_map<std::string, size_t> anchors_;
  LocalVector<Value> anchored_;
  bool extra_document_ = false;
  bool failed_ = false;
  std::string message_;
  igname::Mark mark_;
};

std::string FormatError(std::string_view message,
                        uint32_t line,
                        uint32_t column) {
  std::string out(message);
  out += " (line ";
  out += std::to_string(line);
  out += ", column ";
  out += std::to_string(column);
  out += ")";
  return out;
}

constexpr std::string_view kUtf8Bom = "\xEF\xBB\xBF";

bool IsContinuationByte(char c) {
  return (static_cast<uint8_t>(c) & 0xC0) == 0x80;
}

// The line and the column, both starting at 1 and the column counted in
// characters, of the byte at `offset`.
igname::Mark PositionOf(std::string_view input, size_t offset) {
  igname::Mark mark{1, 1};
  for (size_t i = input.starts_with(kUtf8Bom) ? kUtf8Bom.size() : 0; i < offset;
       i++) {
    const char c = input[i];
    if (c == '\n' || (c == '\r' && input[i + 1] != '\n')) {
      mark.line++;
      mark.column = 1;
    } else if (c != '\r' && !IsContinuationByte(c)) {
      mark.column++;
    }
  }
  return mark;
}

// The marks of the parser count the column in bytes. Returns the column in
// characters, as the errors of the parser itself report it.
uint32_t CharacterColumn(std::string_view input, const igname::Mark& mark) {
  size_t i = input.starts_with(kUtf8Bom) ? kUtf8Bom.size() : 0;
  for (uint32_t line = 1; line < mark.line && i < input.size(); i++) {
    const char c = input[i];
    if (c == '\n') {
      line++;
    } else if (c == '\r') {
      if (i + 1 < input.size() && input[i + 1] == '\n') i++;
      line++;
    }
  }
  uint32_t column = 1;
  for (uint32_t bytes = 1; bytes < mark.column && i < input.size(); bytes++) {
    if (!IsContinuationByte(input[i++])) column++;
  }
  return column;
}

}  // anonymous namespace

// parse(input, throwIfInvalid): the value of the document, or null when there
// is none. More than one document is invalid.
// The input is a string, or UTF-8 in an ArrayBufferView, an ArrayBuffer or a
// SharedArrayBuffer. Invalid YAML throws, or returns undefined when
// throwIfInvalid is false.
void Parse(const FunctionCallbackInfo<Value>& args) {
  Environment* env = Environment::GetCurrent(args);
  Isolate* isolate = env->isolate();
  CHECK(args[1]->IsBoolean());
  const bool throw_if_invalid = args[1]->IsTrue();

  std::optional<Utf8Value> text;
  std::string storage;
  std::string_view input;
  if (args[0]->IsString()) {
    text.emplace(isolate, args[0]);
    input = text->ToStringView();
  } else {
    CHECK(args[0]->IsArrayBufferView() || args[0]->IsArrayBuffer() ||
          args[0]->IsSharedArrayBuffer());
    // The bytes are copied because shared memory can change while the parser
    // reads it. The parser validates the UTF-8.
    ArrayBufferViewContents<char> contents;
    contents.ReadValue(args[0]);
    if (contents.length() > 0) {
      storage.assign(contents.data(), contents.length());
    }
    input = storage;
  }

  // The input is always UTF-8. A NUL is not allowed in YAML, and a NUL or the
  // byte order mark of another encoding would make the parser read the input
  // as UTF-16 or UTF-32.
  const size_t nul = input.find('\0');
  if (nul != std::string_view::npos) {
    if (!throw_if_invalid) return;
    const igname::Mark mark = PositionOf(input, nul);
    THROW_ERR_INVALID_YAML(
        env,
        "%s",
        FormatError(
            "Character U+0 is not allowed in YAML", mark.line, mark.column));
    return;
  }
  if (input.starts_with("\xFE\xFF") || input.starts_with("\xFF\xFE")) {
    if (!throw_if_invalid) return;
    THROW_ERR_INVALID_YAML(env, "%s", FormatError("invalid UTF-8", 1, 1));
    return;
  }

  ValueBuilder builder(isolate, env->context());
  igname::ParseOptions options;
  options.max_depth = kMaxDepth;
  const igname::Result result = igname::Parse(input, builder, options);

  if (!result) {
    // A handler stopped because of a pending exception.
    if (result.error == igname::Error::kAborted && !builder.failed()) return;
    // Without throwIfInvalid the result is undefined.
    if (!throw_if_invalid) return;
    std::string message;
    if (result.error == igname::Error::kAborted) {
      message = FormatError(builder.message(),
                            builder.mark().line,
                            CharacterColumn(input, builder.mark()));
    } else if (result.error == igname::Error::kDepthExceeded) {
      message = FormatError(
          "Nesting deeper than " + std::to_string(kMaxDepth) + " levels",
          result.line,
          result.column);
    } else {
      message = FormatError(result.message, result.line, result.column);
    }
    THROW_ERR_INVALID_YAML(env, "%s", message);
    return;
  }

  if (builder.has_document()) {
    args.GetReturnValue().Set(builder.document());
  } else {
    args.GetReturnValue().SetNull();
  }
}

void Initialize(Local<Object> target,
                Local<Value> unused,
                Local<Context> context,
                void* priv) {
  SetMethod(context, target, "parse", Parse);
}

void RegisterExternalReferences(ExternalReferenceRegistry* registry) {
  registry->Register(Parse);
}

}  // namespace yaml
}  // namespace node

NODE_BINDING_CONTEXT_AWARE_INTERNAL(yaml, node::yaml::Initialize)
NODE_BINDING_EXTERNAL_REFERENCE(yaml, node::yaml::RegisterExternalReferences)
