// Copyright 2017 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/wasm/streaming-decoder.h"

#include <optional>
#include <span>

#include "src/base/unique-array.h"
#include "src/logging/counters.h"
#include "src/wasm/decoder.h"
#include "src/wasm/leb-helper.h"
#include "src/wasm/module-decoder.h"
#include "src/wasm/wasm-code-manager.h"
#include "src/wasm/wasm-limits.h"
#include "src/wasm/wasm-objects.h"
#include "src/wasm/wasm-result.h"

#define TRACE_STREAMING(...)                                \
  do {                                                      \
    if (v8_flags.trace_wasm_streaming) PrintF(__VA_ARGS__); \
  } while (false)

namespace v8::internal::wasm {

// The SectionBuffer is the data object for the content of a single section.
// It stores all bytes of the section (including section id and section
// length), and the offset where the actual payload starts.
class StreamingDecoder::SectionBuffer : public WireBytesStorage {
 public:
  // id: The section id.
  // payload_length: The length of the payload.
  // length_bytes: The section length, as it is encoded in the module bytes.
  SectionBuffer(uint32_t module_offset, uint8_t id, size_t payload_length,
                base::Vector<const uint8_t> length_bytes)
      :  // ID + length + payload
        module_offset_(module_offset),
        bytes_(base::UniqueArray<uint8_t>::NewForOverwrite(
            1 + length_bytes.size() + payload_length)),
        payload_offset_(1 + length_bytes.size()) {
    bytes_.begin()[0] = id;
    memcpy(bytes_.begin() + 1, &length_bytes.front(), length_bytes.size());
  }

  SectionCode section_code() const {
    return static_cast<SectionCode>(bytes_.begin()[0]);
  }

  base::Vector<const uint8_t> GetCode(WireBytesRef ref) const final {
    DCHECK_LE(module_offset_, ref.offset());
    uint32_t offset_in_code_buffer = ref.offset() - module_offset_;
    return bytes().SubVector(offset_in_code_buffer,
                             offset_in_code_buffer + ref.length());
  }

  std::optional<ModuleWireBytes> GetModuleBytes() const final { return {}; }

  uint32_t module_offset() const { return module_offset_; }
  base::Vector<uint8_t> bytes() const { return bytes_.as_span(); }
  base::Vector<uint8_t> payload() const { return bytes() + payload_offset_; }
  size_t length() const { return bytes_.size(); }
  size_t payload_offset() const { return payload_offset_; }

 private:
  const uint32_t module_offset_;
  const base::UniqueArray<uint8_t> bytes_;
  const size_t payload_offset_;
};

// The decoding of a stream of wasm module bytes is organized in states. Each
// state provides a buffer to store the bytes required for the current state,
// information on how many bytes have already been received, how many bytes
// are needed, and a {Next} function which starts the next state once all
// bytes of the current state were received.
//
// The states change according to the following state diagram:
//
//       Start
//         |
//         |
//         v
// DecodeModuleHeader
//         |   _________________________________________
//         |   |                                        |
//         v   v                                        |
//  DecodeSectionID --> DecodeSectionLength --> DecodeSectionPayload
//         A                  |
//         |                  | (if the section id == code)
//         |                  v
//         |      DecodeNumberOfFunctions -- > DecodeFunctionLength
//         |                                          A    |
//         |                                          |    |
//         |  (after all functions were read)         |    v
//         ------------------------------------- DecodeFunctionBody
//
class StreamingDecoder::DecodingState {
 public:
  virtual ~DecodingState() = default;

  // Reads the bytes for the current state and returns the number of read
  // bytes.
  virtual size_t ReadBytes(StreamingDecoder* streaming,
                           base::Vector<const uint8_t> bytes);

  // Returns the next state of the streaming decoding.
  virtual std::unique_ptr<DecodingState> Next(StreamingDecoder* streaming) = 0;
  // The buffer to store the received bytes.
  virtual base::Vector<uint8_t> buffer() = 0;
  // The number of bytes which were already received.
  size_t offset() const { return offset_; }
  void set_offset(size_t value) { offset_ = value; }
  // A flag to indicate if finishing the streaming decoder is allowed without
  // error.
  virtual bool is_finishing_allowed() const { return false; }

 private:
  size_t offset_ = 0;
};

// An abstract class to share code among the states which decode VarInts. This
// class takes over the decoding of the VarInt and then calls the actual decode
// code with the decoded value.
class StreamingDecoder::DecodeVarInt32 : public DecodingState {
 public:
  explicit DecodeVarInt32(size_t max_value, const char* field_name)
      : max_value_(max_value), field_name_(field_name) {}

  base::Vector<uint8_t> buffer() override {
    return base::ArrayVector(byte_buffer_);
  }

  size_t ReadBytes(StreamingDecoder* streaming,
                   base::Vector<const uint8_t> bytes) override;

  std::unique_ptr<DecodingState> Next(StreamingDecoder* streaming) override;

  virtual std::unique_ptr<DecodingState> NextWithValue(
      StreamingDecoder* streaming) = 0;

 protected:
  uint8_t byte_buffer_[kMaxVarInt32Size];
  // The maximum valid value decoded in this state. {Next} returns an error if
  // this value is exceeded.
  const size_t max_value_;
  const char* const field_name_;
  size_t value_ = 0;
  size_t bytes_consumed_ = 0;
};

class StreamingDecoder::DecodeModuleHeader : public DecodingState {
 public:
  base::Vector<uint8_t> buffer() override {
    return base::ArrayVector(byte_buffer_);
  }

  std::unique_ptr<DecodingState> Next(StreamingDecoder* streaming) override;

 private:
  // Checks if the magic bytes of the module header are correct.
  void CheckHeader(Decoder* decoder);

  // The size of the module header.
  static constexpr size_t kModuleHeaderSize = 8;
  uint8_t byte_buffer_[kModuleHeaderSize];
};

class StreamingDecoder::DecodeSectionID : public DecodingState {
 public:
  explicit DecodeSectionID(uint32_t module_offset)
      : module_offset_(module_offset) {}

  base::Vector<uint8_t> buffer() override { return {&id_, 1}; }
  bool is_finishing_allowed() const override { return true; }

  std::unique_ptr<DecodingState> Next(StreamingDecoder* streaming) override;

 private:
  uint8_t id_ = 0;
  // The start offset of this section in the module.
  const uint32_t module_offset_;
};

class StreamingDecoder::DecodeSectionLength : public DecodeVarInt32 {
 public:
  explicit DecodeSectionLength(uint8_t id, uint32_t module_offset)
      : DecodeVarInt32(max_module_size(), "section length"),
        section_id_(id),
        module_offset_(module_offset) {}

  std::unique_ptr<DecodingState> NextWithValue(
      StreamingDecoder* streaming) override;

 private:
  const uint8_t section_id_;
  // The start offset of this section in the module.
  const uint32_t module_offset_;
};

class StreamingDecoder::DecodeSectionPayload : public DecodingState {
 public:
  explicit DecodeSectionPayload(SectionBuffer* section_buffer)
      : section_buffer_(section_buffer) {}

  base::Vector<uint8_t> buffer() override { return section_buffer_->payload(); }

  std::unique_ptr<DecodingState> Next(StreamingDecoder* streaming) override;

 private:
  SectionBuffer* const section_buffer_;
};

class StreamingDecoder::DecodeNumberOfFunctions : public DecodeVarInt32 {
 public:
  explicit DecodeNumberOfFunctions(SectionBuffer* section_buffer)
      : DecodeVarInt32(v8_flags.max_wasm_functions, "functions count"),
        section_buffer_(section_buffer) {}

  std::unique_ptr<DecodingState> NextWithValue(
      StreamingDecoder* streaming) override;

 private:
  SectionBuffer* const section_buffer_;
};

class StreamingDecoder::DecodeFunctionLength : public DecodeVarInt32 {
 public:
  explicit DecodeFunctionLength(SectionBuffer* section_buffer,
                                size_t buffer_offset,
                                size_t num_remaining_functions)
      : DecodeVarInt32(kV8MaxWasmFunctionSize, "function body size"),
        section_buffer_(section_buffer),
        buffer_offset_(buffer_offset),
        // We are reading a new function, so one function less is remaining.
        num_remaining_functions_(num_remaining_functions - 1) {
    DCHECK_GT(num_remaining_functions, 0);
  }

  std::unique_ptr<DecodingState> NextWithValue(
      StreamingDecoder* streaming) override;

 private:
  SectionBuffer* const section_buffer_;
  const size_t buffer_offset_;
  const size_t num_remaining_functions_;
};

class StreamingDecoder::DecodeFunctionBody : public DecodingState {
 public:
  explicit DecodeFunctionBody(SectionBuffer* section_buffer,
                              size_t buffer_offset, size_t function_body_length,
                              size_t num_remaining_functions,
                              uint32_t module_offset)
      : section_buffer_(section_buffer),
        buffer_offset_(buffer_offset),
        function_body_length_(function_body_length),
        num_remaining_functions_(num_remaining_functions),
        module_offset_(module_offset) {}

  base::Vector<uint8_t> buffer() override {
    base::Vector<uint8_t> remaining_buffer =
        section_buffer_->bytes() + buffer_offset_;
    return remaining_buffer.SubVector(0, function_body_length_);
  }

  std::unique_ptr<DecodingState> Next(StreamingDecoder* streaming) override;

 private:
  SectionBuffer* const section_buffer_;
  const size_t buffer_offset_;
  const size_t function_body_length_;
  const size_t num_remaining_functions_;
  const uint32_t module_offset_;
};

void StreamingDecoder::OnBytesReceived(base::Vector<const uint8_t> bytes) {
  TRACE_STREAMING("OnBytesReceived(%zu bytes)\n", bytes.size());

  // If {OnBytesReceived} is still called after {NotifyCompilationDiscarded},
  // this is probably just unfortunate timing (the user navigating away while
  // data came in).
  if (stream_state_ == StreamState::kDiscarded) return;

  // {OnBytesReceived} should not be called after {Finish} or {Abort}.
  CHECK_EQ(StreamState::kReceivingBytes, stream_state_);

  // Note: The bytes are passed by the embedder, and they might point into the
  // sandbox. Hence we copy them once and then process those copied bytes, to
  // avoid being vulnerable to concurrent modification.
  // Since we might not be able to store the bytes contiguously in memory,
  // remember up to two byte vectors to process after copying.
  base::Vector<const uint8_t> copied_bytes[2] = {{}, {}};

  // Fill the previous vector, growing up to 16kB. After that, allocate new
  // vectors on overflow.
  DCHECK(!full_wire_bytes_.empty());
  std::vector<uint8_t>* last_wire_byte_vector = &full_wire_bytes_.back();
  size_t existing_vector_size = last_wire_byte_vector->size();
  size_t remaining_capacity =
      std::max(last_wire_byte_vector->capacity(), size_t{16} * KB) -
      existing_vector_size;
  size_t bytes_for_existing_vector = std::min(remaining_capacity, bytes.size());
  last_wire_byte_vector->insert(last_wire_byte_vector->end(), bytes.data(),
                                bytes.data() + bytes_for_existing_vector);
  copied_bytes[0] =
      base::VectorOf(last_wire_byte_vector->data() + existing_vector_size,
                     bytes_for_existing_vector);
  if (bytes.size() > bytes_for_existing_vector) {
    // The previous vector's capacity is not enough to hold all new bytes, and
    // it's bigger than 16kB, so expensive to copy. Allocate a new vector for
    // the remaining bytes, growing exponentially.
    size_t new_capacity = std::max(bytes.size() - bytes_for_existing_vector,
                                   2 * last_wire_byte_vector->capacity());
    full_wire_bytes_.emplace_back();
    last_wire_byte_vector = &full_wire_bytes_.back();
    last_wire_byte_vector->reserve(new_capacity);
    last_wire_byte_vector->insert(last_wire_byte_vector->end(),
                                  bytes.data() + bytes_for_existing_vector,
                                  bytes.end());
    copied_bytes[1] = base::VectorOf(*last_wire_byte_vector);
  }
  // Do not access `bytes` any more after copying.
  DCHECK_EQ(bytes.size(), copied_bytes[0].size() + copied_bytes[1].size());
  bytes = {};

  // Skip processing the bytes if we assume that we can deserialize the module
  // in the end.
  if (has_compiled_module_bytes_) return;

  for (base::Vector<const uint8_t> vec : copied_bytes) {
    size_t current = 0;
    while (ok() && current < vec.size()) {
      size_t num_bytes = state_->ReadBytes(this, vec.SubVectorFrom(current));
      current += num_bytes;
      module_offset_ += num_bytes;
      if (state_->offset() == state_->buffer().size()) {
        state_ = state_->Next(this);
      }
    }
  }
  if (ok()) processor_->OnFinishedChunk();
}

size_t StreamingDecoder::DecodingState::ReadBytes(
    StreamingDecoder* streaming, base::Vector<const uint8_t> bytes) {
  base::Vector<uint8_t> remaining_buf = buffer() + offset();
  size_t num_bytes = std::min(bytes.size(), remaining_buf.size());
  TRACE_STREAMING("ReadBytes(%zu bytes)\n", num_bytes);
  memcpy(remaining_buf.begin(), &bytes.front(), num_bytes);
  set_offset(offset() + num_bytes);
  return num_bytes;
}

void StreamingDecoder::Finish(
    const WasmStreaming::ModuleCachingCallback& caching_callback,
    bool can_finish_synchronously) {
  TRACE_STREAMING("Finish\n");
  // {Finish} should not be called after {Finish} or {Abort}.
  // We check for those explicitly to understand failures like
  // https://crbug.com/462888125 better.
  CHECK_NE(StreamState::kFinished, stream_state_);
  CHECK_NE(StreamState::kAborted, stream_state_);

  // If {Finish} is called after {NotifyCompilationDiscarded}, this is probably
  // just unfortunate timing (the user navigating away while the stream
  // finishes).
  if (stream_state_ == StreamState::kDiscarded) return;

  // Do not update the stream state yet (to `kFinished`), as we will feed back
  // the wire bytes into `OnBytesReceived` if deserialization fails below.
  CHECK_EQ(StreamState::kReceivingBytes, stream_state_);
  CHECK_EQ(processor_ == nullptr, failed_processor_ != nullptr);

  // If we just finished actual decoding and the byte stream ended too early,
  // the rest of this function should not see "ok()", so mark the failure now.
  // If we have cached compiled bytes, then actual decoding was skipped before,
  // so in that case we shouldn't report an error yet.
  if (!has_compiled_module_bytes_ && ok() && !state_->is_finishing_allowed()) {
    Fail();
  }

  // Create a final copy of the overall wire bytes; this will finally be
  // transferred and stored in the NativeModule.
  base::UniqueArray<const uint8_t> bytes_copy;
  DCHECK_IMPLIES(full_wire_bytes_.back().empty(), full_wire_bytes_.size() == 1);
  size_t total_length = 0;
  if (!full_wire_bytes_.back().empty()) {
    for (auto& bytes : full_wire_bytes_) total_length += bytes.size();
    if (ok()) {
      // {DecodeSectionLength} enforces this with graceful error reporting.
      CHECK_LE(total_length, max_module_size());
    }
    auto all_bytes = base::UniqueArray<uint8_t>::NewForOverwrite(total_length);
    uint8_t* ptr = all_bytes.begin();
    for (auto& bytes : full_wire_bytes_) {
      memcpy(ptr, bytes.data(), bytes.size());
      ptr += bytes.size();
    }
    DCHECK_EQ(all_bytes.end(), ptr);
    bytes_copy = std::move(all_bytes);
  }

  // If we have a caching callback, then get the serialized module now via the
  // callback and try to deserialize it.
  if (ok() && caching_callback) {
    // Check that the embedder did call `SetHasCompiledModuleBytes` before.
    if (!has_compiled_module_bytes_) {
      FATAL(
          "When passing a caching callback, you should have called "
          "SetHasCompiledModuleBytes before to avoid compilation during "
          "streaming");
    }

    struct CachingInterface : public WasmStreaming::ModuleCachingInterface {
      StreamingDecoder* const decoder;
      base::UniqueArray<const uint8_t>& wire_bytes;
      const bool can_finish_synchronously;
      bool did_try_deserialization = false;
      bool did_deserialize = false;

      CachingInterface(StreamingDecoder* decoder,
                       base::UniqueArray<const uint8_t>& wire_bytes,
                       bool can_finish_synchronously)
          : decoder(decoder),
            wire_bytes(wire_bytes),
            can_finish_synchronously(can_finish_synchronously) {}

      // Public API:
      std::span<const uint8_t> GetWireBytes() const override {
        return wire_bytes;
      }

      bool SetCachedCompiledModuleBytes(
          std::span<const uint8_t> module_bytes) override {
        if (did_try_deserialization) {
          FATAL("SetCachedCompiledModuleBytes can only be called once");
        }
        did_try_deserialization = true;
        CHECK_EQ(StreamState::kReceivingBytes, decoder->stream_state_);
        // Move {processor_} to a local variable and mark the stream as
        // {kFinished} before calling {Deserialize}. When
        // {can_finish_synchronously} is true, {Deserialize} can synchronously
        // finish compilation, invoke embedder callbacks (which may destroy the
        // embedder's {StreamingDecoder} reference), and destroy the
        // {AsyncCompileJob} (dropping its {StreamingDecoder} reference).
        decoder->stream_state_ = StreamState::kFinished;
        std::unique_ptr<StreamingProcessor> processor =
            std::move(decoder->processor_);
        did_deserialize = processor->Deserialize(
            base::VectorOf(module_bytes), wire_bytes, can_finish_synchronously);
        if (!did_deserialize) {
          // Deserialization failed; restore {processor_} and {stream_state_}
          // so {Finish} can fall back to decoding and compiling the wire bytes.
          CHECK_EQ(StreamState::kFinished, decoder->stream_state_);
          decoder->processor_ = std::move(processor);
          decoder->stream_state_ = StreamState::kReceivingBytes;
        }
        return did_deserialize;
      }
    } caching_interface{this, bytes_copy, can_finish_synchronously};

    // Call the embedder.
    caching_callback(caching_interface);

    if (caching_interface.did_deserialize) return;

    // If we did not deserialize then `wire_bytes` still holds our owned copy.
    DCHECK_EQ(total_length, bytes_copy.size());

    // The embedder did not provide a cached module or deserialization failed.
    // Restart decoding using |bytes_copy|.
    // Reset {full_wire_bytes} to a single empty vector.
    full_wire_bytes_.assign({{}});
    has_compiled_module_bytes_ = false;
    OnBytesReceived(base::VectorOf(bytes_copy));
    // The decoder has received all wire bytes; fall through and finish.
  }

  // Update the stream state now to disallow further calls to {Finish} or
  // {Abort}.
  CHECK_EQ(StreamState::kReceivingBytes, stream_state_);
  stream_state_ = StreamState::kFinished;

  if (ok() && !state_->is_finishing_allowed()) {
    // The byte stream ended too early, we report an error.
    Fail();
  }

  // Reset the processor field before calling {OnFinishedStream} so any
  // subsequent {Abort} while the foreground completion task is pending is a
  // no-op.
  const bool failed = !ok();
  std::unique_ptr<StreamingProcessor> processor =
      failed ? std::move(failed_processor_) : std::move(processor_);
  processor->OnFinishedStream(std::move(bytes_copy), failed);
}

void StreamingDecoder::Abort() {
  TRACE_STREAMING("Abort\n");
  // {Abort} is safe to happen in pretty much any state.
  stream_state_ = StreamState::kAborted;
  if (!processor_ && !failed_processor_) return;
  Fail();
  failed_processor_->OnAbort();
  failed_processor_.reset();
}

namespace {

class CallMoreFunctionsCanBeSerializedCallback
    : public CompilationEventCallback {
 public:
  CallMoreFunctionsCanBeSerializedCallback(
      std::weak_ptr<NativeModule> native_module,
      StreamingDecoder::MoreFunctionsCanBeSerializedCallback callback)
      : native_module_(std::move(native_module)),
        callback_(std::move(callback)) {
    // As a baseline we also count the modules that could be cached but
    // never reach the threshold.
    if (std::shared_ptr<NativeModule> module = native_module_.lock()) {
      module->counter_updates()->AddSample(&Counters::wasm_cache_count, 0);
    }
  }

  void call(CompilationEvent event) override {
    if (event != CompilationEvent::kFinishedCompilationChunk) return;
    // If the native module is still alive, get back a shared ptr and call the
    // callback.
    if (std::shared_ptr<NativeModule> native_module = native_module_.lock()) {
      native_module->counter_updates()->AddSample(&Counters::wasm_cache_count,
                                                  ++cache_count_);
      callback_(native_module);
    }
  }

  ReleaseAfterFinalEvent release_after_final_event() override {
    return kKeepAfterFinalEvent;
  }

 private:
  const std::weak_ptr<NativeModule> native_module_;
  const StreamingDecoder::MoreFunctionsCanBeSerializedCallback callback_;
  int cache_count_ = 0;
};

}  // namespace

void StreamingDecoder::NotifyNativeModuleCreated(
    const std::shared_ptr<NativeModule>& native_module) {
  if (!more_functions_can_be_serialized_callback_) return;
  auto* comp_state = native_module->compilation_state();

  comp_state->AddCallback(
      std::make_unique<CallMoreFunctionsCanBeSerializedCallback>(
          native_module,
          std::move(more_functions_can_be_serialized_callback_)));
  more_functions_can_be_serialized_callback_ = {};
}

size_t StreamingDecoder::DecodeVarInt32::ReadBytes(
    StreamingDecoder* streaming, base::Vector<const uint8_t> bytes) {
  base::Vector<uint8_t> buf = buffer();
  base::Vector<uint8_t> remaining_buf = buf + offset();
  size_t new_bytes = std::min(bytes.size(), remaining_buf.size());
  TRACE_STREAMING("ReadBytes of a VarInt\n");
  memcpy(remaining_buf.begin(), &bytes.front(), new_bytes);
  buf.Truncate(offset() + new_bytes);
  Decoder decoder(buf,
                  streaming->module_offset() - static_cast<uint32_t>(offset()));
  value_ = decoder.consume_u32v(field_name_);

  if (decoder.failed()) {
    if (new_bytes == remaining_buf.size()) {
      // We only report an error if we read all bytes.
      streaming->Fail();
    }
    set_offset(offset() + new_bytes);
    return new_bytes;
  }

  // The number of bytes we actually needed to read.
  DCHECK_GT(decoder.pc(), buffer().begin());
  bytes_consumed_ = static_cast<size_t>(decoder.pc() - buf.begin());
  TRACE_STREAMING("  ==> %zu bytes consumed\n", bytes_consumed_);

  // We read all the bytes we needed.
  DCHECK_GT(bytes_consumed_, offset());
  new_bytes = bytes_consumed_ - offset();
  // Set the offset to the buffer size to signal that we are at the end of this
  // section.
  set_offset(buffer().size());
  return new_bytes;
}

std::unique_ptr<StreamingDecoder::DecodingState>
StreamingDecoder::DecodeVarInt32::Next(StreamingDecoder* streaming) {
  if (!streaming->ok()) return nullptr;

  if (value_ > max_value_) return streaming->ToErrorState();

  return NextWithValue(streaming);
}

std::unique_ptr<StreamingDecoder::DecodingState>
StreamingDecoder::DecodeModuleHeader::Next(StreamingDecoder* streaming) {
  TRACE_STREAMING("DecodeModuleHeader\n");
  streaming->ProcessModuleHeader();
  if (!streaming->ok()) return nullptr;
  return std::make_unique<DecodeSectionID>(streaming->module_offset());
}

std::unique_ptr<StreamingDecoder::DecodingState>
StreamingDecoder::DecodeSectionID::Next(StreamingDecoder* streaming) {
  TRACE_STREAMING("DecodeSectionID: %u (%s)\n", id_,
                  SectionName(static_cast<SectionCode>(id_)));
  if (!IsValidSectionCode(id_)) return streaming->ToErrorState();
  if (id_ == SectionCode::kCodeSectionCode) {
    // Explicitly check for multiple code sections as module decoder never
    // sees the code section and hence cannot track this section.
    if (streaming->code_section_processed_) return streaming->ToErrorState();
    streaming->code_section_processed_ = true;
  }
  return std::make_unique<DecodeSectionLength>(id_, module_offset_);
}

std::unique_ptr<StreamingDecoder::DecodingState>
StreamingDecoder::DecodeSectionLength::NextWithValue(
    StreamingDecoder* streaming) {
  TRACE_STREAMING("DecodeSectionLength(%zu)\n", value_);
  // Check if this section fits into the overall module length limit.
  // Note: {this->module_offset_} is the position of the section ID byte,
  // {streaming->module_offset_} is the start of the section's payload (i.e.
  // right after the just-decoded section length varint).
  // The latter can already exceed the max module size, when the previous
  // section barely fit into it, and this new section's ID or length crossed
  // the threshold.
  uint32_t payload_start = streaming->module_offset();
  size_t max_size = max_module_size();
  if (payload_start > max_size || max_size - payload_start < value_) {
    return streaming->ToErrorState();
  }
  SectionBuffer* buf =
      streaming->CreateNewBuffer(module_offset_, section_id_, value_,
                                 buffer().SubVector(0, bytes_consumed_));
  DCHECK_NOT_NULL(buf);
  if (value_ == 0) {
    if (section_id_ == SectionCode::kCodeSectionCode) {
      return streaming->ToErrorState();
    }
    // Process section without payload as well, to enforce section order and
    // other feature checks specific to each individual section.
    streaming->ProcessSection(buf);
    if (!streaming->ok()) return nullptr;
    // There is no payload, we go to the next section immediately.
    return std::make_unique<DecodeSectionID>(streaming->module_offset_);
  }
  if (section_id_ == SectionCode::kCodeSectionCode) {
    // We reached the code section. All functions of the code section are put
    // into the same SectionBuffer.
    return std::make_unique<DecodeNumberOfFunctions>(buf);
  }
  return std::make_unique<DecodeSectionPayload>(buf);
}

std::unique_ptr<StreamingDecoder::DecodingState>
StreamingDecoder::DecodeSectionPayload::Next(StreamingDecoder* streaming) {
  TRACE_STREAMING("DecodeSectionPayload\n");
  streaming->ProcessSection(section_buffer_);
  if (!streaming->ok()) return nullptr;
  return std::make_unique<DecodeSectionID>(streaming->module_offset());
}

std::unique_ptr<StreamingDecoder::DecodingState>
StreamingDecoder::DecodeNumberOfFunctions::NextWithValue(
    StreamingDecoder* streaming) {
  TRACE_STREAMING("DecodeNumberOfFunctions(%zu)\n", value_);
  // Copy the bytes we read into the section buffer.
  base::Vector<uint8_t> payload_buf = section_buffer_->payload();
  if (payload_buf.size() < bytes_consumed_) return streaming->ToErrorState();
  memcpy(payload_buf.begin(), buffer().begin(), bytes_consumed_);

  size_t code_section_start =
      section_buffer_->module_offset() + section_buffer_->payload_offset();
  size_t code_section_len = payload_buf.size();
  DCHECK_GE(kMaxInt, value_);
  streaming->StartCodeSection(static_cast<int>(value_),
                              streaming->section_buffers_.back(),
                              code_section_start, code_section_len);
  if (!streaming->ok()) return nullptr;

  // {value} is the number of functions.
  if (value_ == 0) {
    if (payload_buf.size() != bytes_consumed_) {
      return streaming->ToErrorState();
    }
    return std::make_unique<DecodeSectionID>(streaming->module_offset());
  }

  return std::make_unique<DecodeFunctionLength>(
      section_buffer_, section_buffer_->payload_offset() + bytes_consumed_,
      value_);
}

std::unique_ptr<StreamingDecoder::DecodingState>
StreamingDecoder::DecodeFunctionLength::NextWithValue(
    StreamingDecoder* streaming) {
  TRACE_STREAMING("DecodeFunctionLength(%zu)\n", value_);
  // Copy the bytes we consumed into the section buffer.
  base::Vector<uint8_t> fun_length_buffer =
      section_buffer_->bytes() + buffer_offset_;
  if (fun_length_buffer.size() < bytes_consumed_) {
    return streaming->ToErrorState();
  }
  memcpy(fun_length_buffer.begin(), buffer().begin(), bytes_consumed_);

  // {value} is the length of the function.
  if (value_ == 0) return streaming->ToErrorState();

  if (buffer_offset_ + bytes_consumed_ + value_ > section_buffer_->length()) {
    return streaming->ToErrorState();
  }

  return std::make_unique<DecodeFunctionBody>(
      section_buffer_, buffer_offset_ + bytes_consumed_, value_,
      num_remaining_functions_, streaming->module_offset());
}

std::unique_ptr<StreamingDecoder::DecodingState>
StreamingDecoder::DecodeFunctionBody::Next(StreamingDecoder* streaming) {
  TRACE_STREAMING("DecodeFunctionBody\n");
  streaming->ProcessFunctionBody(buffer(), module_offset_);
  if (!streaming->ok()) return nullptr;

  size_t end_offset = buffer_offset_ + function_body_length_;
  if (num_remaining_functions_ > 0) {
    return std::make_unique<DecodeFunctionLength>(section_buffer_, end_offset,
                                                  num_remaining_functions_);
  }
  // We just read the last function body. Continue with the next section.
  if (end_offset != section_buffer_->length()) {
    return streaming->ToErrorState();
  }
  return std::make_unique<DecodeSectionID>(streaming->module_offset());
}

StreamingDecoder::StreamingDecoder(
    std::unique_ptr<StreamingProcessor> processor)
    : processor_(std::move(processor)),
      // A module always starts with a module header.
      state_(new DecodeModuleHeader()) {}

StreamingDecoder::~StreamingDecoder() = default;

void StreamingDecoder::InitializeIsolateSpecificInfo(Isolate* isolate) {
  const bool failed = !ok();
  StreamingProcessor* processor =
      failed ? failed_processor_.get() : processor_.get();
  processor->InitializeIsolateSpecificInfo(isolate);
}

void StreamingDecoder::SetHasCompiledModuleBytes() {
  bool has_wire_bytes =
      full_wire_bytes_.size() > 1 ||
      (full_wire_bytes_.size() == 1 && !full_wire_bytes_[0].empty());
  if (has_wire_bytes) {
    FATAL("SetHasCompiledModuleBytes has to be called before OnBytesReceived");
  }

  has_compiled_module_bytes_ = true;
}

StreamingDecoder::SectionBuffer* StreamingDecoder::CreateNewBuffer(
    uint32_t module_offset, uint8_t section_id, size_t length,
    base::Vector<const uint8_t> length_bytes) {
  // Section buffers are allocated in the same order they appear in the module,
  // they will be processed and later on concatenated in that same order.
  section_buffers_.emplace_back(std::make_shared<SectionBuffer>(
      module_offset, section_id, length, length_bytes));
  return section_buffers_.back().get();
}

std::unique_ptr<StreamingDecoder::DecodingState>
StreamingDecoder::ToErrorState() {
  Fail();
  return nullptr;
}

void StreamingDecoder::ProcessModuleHeader() {
  if (!ok()) return;
  if (!processor_->ProcessModuleHeader(state_->buffer())) Fail();
}

void StreamingDecoder::ProcessSection(SectionBuffer* buffer) {
  if (!ok()) return;
  if (!processor_->ProcessSection(
          buffer->section_code(), buffer->payload(),
          buffer->module_offset() +
              static_cast<uint32_t>(buffer->payload_offset()))) {
    Fail();
  }
}

void StreamingDecoder::StartCodeSection(
    int num_functions, std::shared_ptr<WireBytesStorage> wire_bytes_storage,
    size_t code_section_start, size_t code_section_length) {
  if (!ok()) return;
  // The offset passed to {ProcessCodeSectionHeader} is an error offset and
  // not the start offset of a buffer. Therefore we need the -1 here.
  if (!processor_->ProcessCodeSectionHeader(
          num_functions, module_offset() - 1, std::move(wire_bytes_storage),
          code_section_start, code_section_length)) {
    Fail();
  }
}

void StreamingDecoder::ProcessFunctionBody(base::Vector<const uint8_t> bytes,
                                           uint32_t module_offset) {
  if (!ok()) return;
  if (!processor_->ProcessFunctionBody(bytes, module_offset)) Fail();
}

void StreamingDecoder::Fail() {
  // {Fail} is called as part of {Finish} and {Abort}, so we can be in any
  // state. But we must still have a processor, i.e.  {Abort} or {Finish} have
  // not completed yet.
  DCHECK_EQ(processor_ == nullptr, failed_processor_ != nullptr);
  if (processor_ != nullptr) failed_processor_ = std::move(processor_);
  DCHECK_NULL(processor_);
  DCHECK_NOT_NULL(failed_processor_);
}

void StreamingDecoder::NotifyCompilationStopped() {
  // This is safe to happen in pretty much any state.
  // Update `kReceivingBytes` to `kDiscarded`, but keep `kAborted` or
  // `kFinished`.
  if (stream_state_ == StreamState::kReceivingBytes) {
    stream_state_ = StreamState::kDiscarded;
  }
  auto& active_processor = processor_ ? processor_ : failed_processor_;
  active_processor.reset();
  DCHECK_NULL(processor_);
  DCHECK_NULL(failed_processor_);
}

std::unique_ptr<StreamingDecoder> StreamingDecoder::Create(
    std::unique_ptr<StreamingProcessor> processor) {
  return std::make_unique<StreamingDecoder>(std::move(processor));
}

}  // namespace v8::internal::wasm

#undef TRACE_STREAMING
