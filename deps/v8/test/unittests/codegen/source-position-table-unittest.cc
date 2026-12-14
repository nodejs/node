// Copyright 2016 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/codegen/source-position-table.h"

#include <vector>

#include "test/unittests/test-utils.h"

namespace v8 {
namespace internal {
namespace interpreter {

class SourcePositionTableTest : public TestWithIsolate {
 public:
  SourcePositionTableTest() : zone_(isolate()->allocator(), ZONE_NAME) {}
  ~SourcePositionTableTest() override = default;

  SourcePosition toPos(int offset) {
    return SourcePosition(offset, offset % 10 - 1);
  }

  Zone* zone() { return &zone_; }
  SourcePositionTableBuilder* builder() { return &builder_; }

 private:
  Zone zone_;
  SourcePositionTableBuilder builder_{&zone_};
};

// Some random offsets, mostly at 'suspicious' bit boundaries.
static int offsets[] = {0,   1,   2,    3,    4,     30,      31,  32,
                        33,  62,  63,   64,   65,    126,     127, 128,
                        129, 250, 1000, 9999, 12000, 31415926};

TEST_F(SourcePositionTableTest, EncodeStatement) {
  for (size_t i = 0; i < arraysize(offsets); i++) {
    builder()->AddPosition(offsets[i], toPos(offsets[i]), true);
  }

  // To test correctness, we rely on the assertions in ToSourcePositionTable().
  // (Also below.)
  CHECK(!builder()->ToSourcePositionTable(isolate()).is_null());
}

TEST_F(SourcePositionTableTest, EncodeStatementDuplicates) {
  for (size_t i = 0; i < arraysize(offsets); i++) {
    builder()->AddPosition(offsets[i], toPos(offsets[i]), true);
    builder()->AddPosition(offsets[i], toPos(offsets[i] + 1), true);
  }

  // To test correctness, we rely on the assertions in ToSourcePositionTable().
  // (Also below.)
  CHECK(!builder()->ToSourcePositionTable(isolate()).is_null());
}

TEST_F(SourcePositionTableTest, EncodeExpression) {
  for (size_t i = 0; i < arraysize(offsets); i++) {
    builder()->AddPosition(offsets[i], toPos(offsets[i]), false);
  }
  CHECK(!builder()->ToSourcePositionTable(isolate()).is_null());
}

TEST_F(SourcePositionTableTest, EncodeAscendingPositive) {
  int code_offset = 0;
  int source_position = 0;
  for (size_t i = 0; i < arraysize(offsets); i++) {
    code_offset += offsets[i];
    source_position += offsets[i];
    if (i % 2) {
      builder()->AddPosition(code_offset, toPos(source_position), true);
    } else {
      builder()->AddPosition(code_offset, toPos(source_position), false);
    }
  }

  CHECK(!builder()->ToSourcePositionTable(isolate()).is_null());
}

TEST_F(SourcePositionTableTest, EncodeAscendingNegative) {
  int code_offset = 0;
  // Start with a big source position, then decrement it.
  int source_position = 1 << 26;
  for (size_t i = 0; i < arraysize(offsets); i++) {
    code_offset += offsets[i];
    source_position -= offsets[i];
    if (i % 2) {
      builder()->AddPosition(code_offset, toPos(source_position), true);
    } else {
      builder()->AddPosition(code_offset, toPos(source_position), false);
    }
  }

  CHECK(!builder()->ToSourcePositionTable(isolate()).is_null());
}

namespace {

struct ExpectedEntry {
  int code_offset;
  SourcePosition pos;
  bool is_statement;
  bool is_breakable;
};

void ExpectRoundTrip(Zone* zone, const std::vector<ExpectedEntry>& entries) {
  SourcePositionTableBuilder builder(zone);
  for (const ExpectedEntry& e : entries) {
    builder.AddPosition(static_cast<size_t>(e.code_offset), e.pos,
                        e.is_statement, e.is_breakable);
  }
  base::UniqueArray<uint8_t> table = builder.ToSourcePositionTableVector();
  SourcePositionTableIterator it(
      table.as_span(), SourcePositionTableIterator::kAll,
      SourcePositionTableIterator::kDontSkipFunctionEntry);
  for (const ExpectedEntry& e : entries) {
    CHECK(!it.done());
    CHECK_EQ(e.code_offset, it.code_offset());
    CHECK_EQ(e.pos.raw(), it.source_position().raw());
    CHECK_EQ(e.is_statement, it.is_statement());
    CHECK_EQ(e.is_breakable, it.is_breakable());
    it.Advance();
  }
  CHECK(it.done());
}

}  // namespace

// Before the fix, code offset deltas of 2^28 and more overflowed int32 when
// shifted left by 3, and decoded as negative code offsets (b/560078013).
TEST_F(SourcePositionTableTest, EncodeLargeCodeOffsetDeltas) {
  ExpectRoundTrip(
      zone(),
      {
          // Delta 2^28 - 1 from kFunctionEntryBytecodeOffset.
          {(1 << 28) - 2, SourcePosition(10, 0), true, false},
          // Delta 2^28.
          {(1 << 29) - 2, SourcePosition(5, 1), false, true},
          // Delta 0 with an absolute (external) source position.
          {(1 << 29) - 2, SourcePosition::External(7, 2), true, true},
          // Large delta with a relative source position after an absolute one.
          {kMaxInt, SourcePosition(20, -1), false, false},
      });
  // Largest delta: kMaxInt - kFunctionEntryBytecodeOffset = 2^31.
  ExpectRoundTrip(zone(), {{kMaxInt, SourcePosition(1, -1), true, true}});
}

}  // namespace interpreter
}  // namespace internal
}  // namespace v8
