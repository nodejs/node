// Copyright 2016 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/codegen/source-position-table.h"

#include "src/base/bit-field.h"
#include "src/base/export-template.h"
#include "src/base/logging.h"
#include "src/base/unique-array.h"
#include "src/common/assert-scope.h"
#include "src/heap/local-factory-inl.h"
#include "src/heap/local-heap-inl.h"
#include "src/objects/objects-inl.h"

namespace v8 {
namespace internal {

// We'll use a simple encoding scheme to record the source positions.
// Conceptually, each position consists of:
// - code_offset: An integer index into the BytecodeArray or code.
// - source_position: An integer index into the source string.
// - position type: Each position is either a statement or an expression.
//
// The basic idea for the encoding is to use a variable-length integer coding,
// where each byte contains 7 bits of payload data, and 1 'more' bit that
// determines whether additional bytes follow. Additionally:
// - we record the difference from the previous position,
// - we stuff 3 flag bits (is_statement, is_breakable, is_absolute_source)
//   into the code offset delta,
// - we write least-significant bits first,
// - we use zig-zag encoding to encode both positive and negative numbers.
//
// Each entry is therefore two VLQ numbers:
//   1. header:          (code_offset delta << 3) | flags   (unsigned)
//   2. source position: delta or absolute value            (zig-zag signed)
// Example: previous entry {code_offset 10, source 100}, new entry
// {code_offset 14, source 90, statement}. The header is (4 << 3) | 0b001 = 33
// (one byte). The source delta is -10, written zig-zag as 19 (one byte).

namespace {

// Each byte is encoded as MoreBit | ValueBits.
using MoreBit = base::BitField8<bool, 7, 1>;
using ValueBits = base::BitField8<unsigned, 0, 7>;

// Entry header layout (one uint64_t, written with EncodeUInt):
//   bit 0:     is_statement
//   bit 1:     is_breakable
//   bit 2:     is_absolute_source (source position is not a delta, see
//              EncodeEntry)
//   bits 3-34: code_offset delta, never negative because code offsets only
//              grow.
// The largest delta is kMaxInt - kFunctionEntryBytecodeOffset = 2^31: the
// first entry may sit at -1 and the next one at kMaxInt.
using IsStatementBit = base::BitField64<bool, 0, 1>;
using IsBreakableBit = IsStatementBit::Next<bool, 1>;
using IsAbsoluteSourceBit = IsBreakableBit::Next<bool, 1>;
using CodeOffsetDeltaBits = IsAbsoluteSourceBit::Next<uint32_t, 32>;

template <typename T>
inline void EncodeUInt(ZoneVector<uint8_t>* bytes, T value) {
  static_assert(std::is_unsigned_v<T>);
  bool more;
  do {
    more = value > ValueBits::kMax;
    uint8_t current =
        MoreBit::encode(more) | ValueBits::encode(value & ValueBits::kMask);
    bytes->push_back(current);
    value >>= ValueBits::kSize;
  } while (more);
}

// Helper: Encode an integer.
template <typename T>
inline void EncodeInt(ZoneVector<uint8_t>* bytes, T value) {
  using unsigned_type = std::make_unsigned_t<T>;
  // Zig-zag encoding.
  static constexpr int kShift = sizeof(T) * kBitsPerByte - 1;
  value = ((static_cast<unsigned_type>(value) << 1) ^ (value >> kShift));
  DCHECK_GE(value, 0);
  unsigned_type encoded = static_cast<unsigned_type>(value);

  EncodeUInt(bytes, encoded);
}

// Appends 'entry' to 'bytes', encoded relative to 'previous' (the entry
// written just before it, or a default entry for the first one).
// 'previous' is passed instead of a precomputed delta entry because the delta
// can be 2^31, which does not fit in PositionTableEntry::code_offset (int).
void EncodeEntry(ZoneVector<uint8_t>* bytes, const PositionTableEntry& entry,
                 const PositionTableEntry& previous) {
  // We only accept ascending code offsets.
  DCHECK_LE(previous.code_offset, entry.code_offset);
  // All but the first entry must be *strictly* ascending (no two entries for
  // the same position).
  // TODO(11496): This DCHECK fails tests.
  // DCHECK_IMPLIES(!bytes->empty(), entry.code_offset > previous.code_offset);
  // Use 64-bit math: the first delta can be kMaxInt - (-1) = 2^31.
  uint32_t code_offset_delta =
      static_cast<uint32_t>(int64_t{entry.code_offset} - previous.code_offset);
  // An external position holds a file id and a line, not a script offset.
  // A delta between an external and a script position has no meaning, so we
  // write external positions as absolute values.
  bool is_absolute_source =
      SourcePosition::FromRaw(entry.source_position).IsExternal();
  int64_t source_position =
      is_absolute_source ? entry.source_position
                         : entry.source_position - previous.source_position;
  uint64_t encoded_entry = CodeOffsetDeltaBits::encode(code_offset_delta) |
                           IsAbsoluteSourceBit::encode(is_absolute_source) |
                           IsBreakableBit::encode(entry.is_breakable) |
                           IsStatementBit::encode(entry.is_statement);

  EncodeUInt(bytes, encoded_entry);
  EncodeInt(bytes, source_position);
}

template <typename T>
T DecodeUInt(base::Vector<const uint8_t> bytes, int* index) {
  static_assert(std::is_unsigned_v<T>);
  uint8_t current;
  int shift = 0;
  T decoded = 0;
  bool more;
  do {
    current = bytes[(*index)++];
    decoded |= static_cast<std::make_unsigned_t<T>>(ValueBits::decode(current))
               << shift;
    more = MoreBit::decode(current);
    shift += ValueBits::kSize;
  } while (more);
  return decoded;
}

// Helper: Decode an integer.
template <typename T>
T DecodeInt(base::Vector<const uint8_t> bytes, int* index) {
  using unsigned_type = std::make_unsigned_t<T>;

  unsigned_type zigzag_value = DecodeUInt<unsigned_type>(bytes, index);
  T result = static_cast<T>((zigzag_value >> 1) ^ (-(zigzag_value & 1)));
  return result;
}

// Reads the entry at '*index' and advances '*index' past it. This is the
// inverse of EncodeEntry: on entry 'current' holds the previous entry, and on
// exit it holds the decoded entry. The update is in place because each entry
// is stored relative to the one before it.
void DecodeEntry(base::Vector<const uint8_t> bytes, int* index,
                 PositionTableEntry* current) {
  uint64_t header = DecodeUInt<uint64_t>(bytes, index);
  int64_t next_code_offset =
      int64_t{current->code_offset} +
      static_cast<int64_t>(CodeOffsetDeltaBits::decode(header));
  DCHECK_LE(next_code_offset, kMaxInt);
  current->code_offset = static_cast<int>(next_code_offset);
  DCHECK_IMPLIES(current->code_offset != kFunctionEntryBytecodeOffset,
                 current->code_offset >= 0);
  int64_t source_position = DecodeInt<int64_t>(bytes, index);
  // Relative positions are deltas from the previous entry; see EncodeEntry
  // for why external positions are absolute.
  if (!IsAbsoluteSourceBit::decode(header)) {
    source_position += current->source_position;
  }
  current->source_position = source_position;
  DCHECK_LE(0, current->source_position);
  current->is_statement = IsStatementBit::decode(header);
  current->is_breakable = IsBreakableBit::decode(header);
}

base::Vector<const uint8_t> VectorFromByteArray(
    Tagged<TrustedByteArray> byte_array) {
  return base::Vector<const uint8_t>(byte_array->begin(),
                                     byte_array->length().value());
}

#ifdef ENABLE_SLOW_DCHECKS
void CheckTableEquals(const ZoneVector<PositionTableEntry>& raw_entries,
                      SourcePositionTableIterator* encoded) {
  // Brute force testing: Record all positions and decode
  // the entire table to verify they are identical.
  auto raw = raw_entries.begin();
  for (; !encoded->done(); encoded->Advance(), raw++) {
    DCHECK(raw != raw_entries.end());
    DCHECK_EQ(encoded->code_offset(), raw->code_offset);
    DCHECK_EQ(encoded->source_position().raw(), raw->source_position);
    DCHECK_EQ(encoded->is_statement(), raw->is_statement);
    DCHECK_EQ(encoded->is_breakable(), raw->is_breakable);
  }
  DCHECK(raw == raw_entries.end());
}
#endif

}  // namespace

SourcePositionTableBuilder::SourcePositionTableBuilder(
    Zone* zone, SourcePositionTableBuilder::RecordingMode mode)
    : mode_(mode),
      bytes_(zone),
#ifdef ENABLE_SLOW_DCHECKS
      raw_entries_(zone),
#endif
      previous_() {
}

void SourcePositionTableBuilder::AddPositionSlow(size_t code_offset,
                                                 SourcePosition source_position,
                                                 bool is_statement,
                                                 bool is_breakable) {
  DCHECK(!Omit());
  DCHECK(source_position.IsKnown());
  int offset = static_cast<int>(code_offset);
  AddEntry({offset, source_position.raw(), is_statement, is_breakable});
}

V8_INLINE void SourcePositionTableBuilder::AddEntry(
    const PositionTableEntry& entry) {
  EncodeEntry(&bytes_, entry, previous_);
  previous_ = entry;
#ifdef ENABLE_SLOW_DCHECKS
  raw_entries_.push_back(entry);
#endif
}

template <typename IsolateT>
Handle<TrustedByteArray> SourcePositionTableBuilder::ToSourcePositionTable(
    IsolateT* isolate) {
  if (bytes_.empty()) return isolate->factory()->empty_trusted_byte_array();
  DCHECK(!Omit());

  const uint32_t bytes_size = static_cast<uint32_t>(bytes_.size());
  Handle<TrustedByteArray> table =
      isolate->factory()->NewTrustedByteArray(bytes_size);
  MemCopy(table->begin(), bytes_.data(), bytes_size);

#ifdef ENABLE_SLOW_DCHECKS
  // Brute force testing: Record all positions and decode
  // the entire table to verify they are identical.
  SourcePositionTableIterator it(
      *table, SourcePositionTableIterator::kAll,
      SourcePositionTableIterator::kDontSkipFunctionEntry);
  CheckTableEquals(raw_entries_, &it);
  // No additional source positions after creating the table.
  mode_ = OMIT_SOURCE_POSITIONS;
#endif
  return table;
}

template EXPORT_TEMPLATE_DEFINE(V8_EXPORT_PRIVATE)
    Handle<TrustedByteArray> SourcePositionTableBuilder::ToSourcePositionTable(
        Isolate* isolate);
template EXPORT_TEMPLATE_DEFINE(V8_EXPORT_PRIVATE)
    Handle<TrustedByteArray> SourcePositionTableBuilder::ToSourcePositionTable(
        LocalIsolate* isolate);

base::UniqueArray<uint8_t>
SourcePositionTableBuilder::ToSourcePositionTableVector() {
  if (bytes_.empty()) return base::UniqueArray<uint8_t>();
  DCHECK(!Omit());

  base::UniqueArray<uint8_t> table = base::UniqueCopyOf(bytes_);

#ifdef ENABLE_SLOW_DCHECKS
  // Brute force testing: Record all positions and decode
  // the entire table to verify they are identical.
  SourcePositionTableIterator it(
      table.as_span(), SourcePositionTableIterator::kAll,
      SourcePositionTableIterator::kDontSkipFunctionEntry);
  CheckTableEquals(raw_entries_, &it);
  // No additional source positions after creating the table.
  mode_ = OMIT_SOURCE_POSITIONS;
#endif
  return table;
}

void SourcePositionTableIterator::Initialize() {
  Advance();
  if (function_entry_filter_ == kSkipFunctionEntry &&
      current_.code_offset == kFunctionEntryBytecodeOffset && !done()) {
    Advance();
  }
}

SourcePositionTableIterator::SourcePositionTableIterator(
    Tagged<TrustedByteArray> byte_array, IterationFilter iteration_filter,
    FunctionEntryFilter function_entry_filter)
    : raw_table_(VectorFromByteArray(byte_array)),
      iteration_filter_(iteration_filter),
      function_entry_filter_(function_entry_filter) {
  Initialize();
}

SourcePositionTableIterator::SourcePositionTableIterator(
    Handle<TrustedByteArray> byte_array, IterationFilter iteration_filter,
    FunctionEntryFilter function_entry_filter)
    : table_(byte_array),
      iteration_filter_(iteration_filter),
      function_entry_filter_(function_entry_filter) {
  Initialize();
#ifdef DEBUG
  // We can enable allocation because we keep the table in a handle.
  no_gc.Release();
#endif  // DEBUG
}

SourcePositionTableIterator::SourcePositionTableIterator(
    base::Vector<const uint8_t> bytes, IterationFilter iteration_filter,
    FunctionEntryFilter function_entry_filter)
    : raw_table_(bytes),
      iteration_filter_(iteration_filter),
      function_entry_filter_(function_entry_filter) {
  Initialize();
#ifdef DEBUG
  // We can enable allocation because the underlying vector does not move.
  no_gc.Release();
#endif  // DEBUG
}

void SourcePositionTableIterator::Advance() {
  base::Vector<const uint8_t> bytes =
      table_.is_null() ? raw_table_ : VectorFromByteArray(*table_);
  DCHECK(!done());
  DCHECK(index_ >= 0 && index_ <= bytes.length());
  bool filter_satisfied = false;
  while (!done() && !filter_satisfied) {
    if (index_ >= bytes.length()) {
      index_ = kDone;
    } else {
      DecodeEntry(bytes, &index_, &current_);
      SourcePosition p = source_position();
      filter_satisfied =
          (iteration_filter_ == kAll) ||
          (iteration_filter_ == kJavaScriptOnly && p.IsJavaScript()) ||
          (iteration_filter_ == kExternalOnly && p.IsExternal());
    }
  }
}

}  // namespace internal
}  // namespace v8
