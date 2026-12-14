// Copyright 2015 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/compiler/backend/register-allocator.h"
#include "test/unittests/test-utils.h"

// TODO(mtrofin): would we want to centralize this definition?
#ifdef DEBUG
#define V8_ASSERT_DEBUG_DEATH(statement, regex) \
  ASSERT_DEATH_IF_SUPPORTED(statement, regex)
#define DISABLE_IN_RELEASE(Name) Name

#else
#define V8_ASSERT_DEBUG_DEATH(statement, regex) statement
#define DISABLE_IN_RELEASE(Name) DISABLED_##Name
#endif  // DEBUG

namespace v8 {
namespace internal {
namespace compiler {

// Utility offering shorthand syntax for building up a range by providing its ID
// and pairs (start, end) specifying intervals. Circumvents current incomplete
// support for C++ features such as instantiation lists, on OS X and Android.
class TestRangeBuilder {
 public:
  explicit TestRangeBuilder(Zone* zone)
      : id_(-1), pairs_(), uses_(), zone_(zone) {}

  TestRangeBuilder& Id(int id) {
    id_ = id;
    return *this;
  }
  TestRangeBuilder& Add(int start, int end) {
    pairs_.push_back({start, end});
    return *this;
  }

  TestRangeBuilder& AddUse(int pos) {
    uses_.insert(pos);
    return *this;
  }

  TopLevelLiveRange* Build(int start, int end) {
    return Add(start, end).Build();
  }

  TopLevelLiveRange* Build() {
    TopLevelLiveRange* range = zone_->New<TopLevelLiveRange>(
        id_, MachineRepresentation::kTagged, zone_);
    // Traverse the provided interval specifications backwards, because that is
    // what LiveRange expects.
    for (int i = static_cast<int>(pairs_.size()) - 1; i >= 0; --i) {
      Interval pair = pairs_[i];
      LifetimePosition start = LifetimePosition::FromInt(pair.first);
      LifetimePosition end = LifetimePosition::FromInt(pair.second);
      CHECK(start < end);
      range->AddUseInterval(start, end, zone_);
    }
    for (int pos : uses_) {
      UsePosition* use_position =
          zone_->New<UsePosition>(LifetimePosition::FromInt(pos), nullptr,
                                  nullptr, UsePositionHintType::kNone);
      range->AddUsePosition(use_position, zone_);
    }

    pairs_.clear();
    return range;
  }

 private:
  using Interval = std::pair<int, int>;
  using IntervalList = std::vector<Interval>;
  int id_;
  IntervalList pairs_;
  std::set<int> uses_;
  Zone* zone_;
};

class LiveRangeUnitTest : public TestWithZone {
 public:
  // Split helper, to avoid int->LifetimePosition conversion nuisance.
  LiveRange* Split(LiveRange* range, int pos) {
    return range->SplitAt(LifetimePosition::FromInt(pos), zone());
  }

  // Ranges first and second match structurally.
  bool RangesMatch(const LiveRange* first, const LiveRange* second) {
    if (first->Start() != second->Start() || first->End() != second->End()) {
      return false;
    }
    auto i1 = first->intervals().begin();
    auto i2 = second->intervals().begin();

    while (i1 != first->intervals().end() && i2 != second->intervals().end()) {
      if (*i1 != *i2) return false;
      ++i1;
      ++i2;
    }
    if (i1 != first->intervals().end() || i2 != second->intervals().end()) {
      return false;
    }

    UsePosition* const* p1 = first->positions().begin();
    UsePosition* const* p2 = second->positions().begin();

    while (p1 != first->positions().end() && p2 != second->positions().end()) {
      if ((*p1)->pos() != (*p2)->pos()) return false;
      ++p1;
      ++p2;
    }
    if (p1 != first->positions().end() || p2 != second->positions().end()) {
      return false;
    }
    return true;
  }
};

TEST_F(LiveRangeUnitTest, InvalidConstruction) {
  // Build a range manually, because the builder guards against empty cases.
  TopLevelLiveRange* range =
      zone()->New<TopLevelLiveRange>(1, MachineRepresentation::kTagged, zone());
  V8_ASSERT_DEBUG_DEATH(
      range->AddUseInterval(LifetimePosition::FromInt(0),
                            LifetimePosition::FromInt(0), zone()),
      ".*");
}

TEST_F(LiveRangeUnitTest, SplitInvalidStart) {
  TopLevelLiveRange* range = TestRangeBuilder(zone()).Build(0, 1);
  ASSERT_DEATH_IF_SUPPORTED(Split(range, 0), ".*");
}

TEST_F(LiveRangeUnitTest, DISABLE_IN_RELEASE(InvalidSplitEnd)) {
  TopLevelLiveRange* range = TestRangeBuilder(zone()).Build(0, 1);
  ASSERT_DEATH_IF_SUPPORTED(Split(range, 1), ".*");
}

TEST_F(LiveRangeUnitTest, DISABLE_IN_RELEASE(SplitInvalidPreStart)) {
  TopLevelLiveRange* range = TestRangeBuilder(zone()).Build(1, 2);
  ASSERT_DEATH_IF_SUPPORTED(Split(range, 0), ".*");
}

TEST_F(LiveRangeUnitTest, DISABLE_IN_RELEASE(SplitInvalidPostEnd)) {
  TopLevelLiveRange* range = TestRangeBuilder(zone()).Build(0, 1);
  ASSERT_DEATH_IF_SUPPORTED(Split(range, 2), ".*");
}

TEST_F(LiveRangeUnitTest, SplitSingleIntervalNoUsePositions) {
  TopLevelLiveRange* range = TestRangeBuilder(zone()).Build(0, 2);
  LiveRange* child = Split(range, 1);

  EXPECT_NE(nullptr, range->next());
  EXPECT_EQ(child, range->next());

  LiveRange* expected_top = TestRangeBuilder(zone()).Build(0, 1);
  LiveRange* expected_bottom = TestRangeBuilder(zone()).Build(1, 2);
  EXPECT_TRUE(RangesMatch(expected_top, range));
  EXPECT_TRUE(RangesMatch(expected_bottom, child));
}

TEST_F(LiveRangeUnitTest, SplitManyIntervalNoUsePositionsBetween) {
  TopLevelLiveRange* range =
      TestRangeBuilder(zone()).Add(0, 2).Add(4, 6).Build();
  LiveRange* child = Split(range, 3);

  EXPECT_NE(nullptr, range->next());
  EXPECT_EQ(child, range->next());

  LiveRange* expected_top = TestRangeBuilder(zone()).Build(0, 2);
  LiveRange* expected_bottom = TestRangeBuilder(zone()).Build(4, 6);
  EXPECT_TRUE(RangesMatch(expected_top, range));
  EXPECT_TRUE(RangesMatch(expected_bottom, child));
}

TEST_F(LiveRangeUnitTest, SplitManyIntervalNoUsePositionsFront) {
  TopLevelLiveRange* range =
      TestRangeBuilder(zone()).Add(0, 2).Add(4, 6).Build();
  LiveRange* child = Split(range, 1);

  EXPECT_NE(nullptr, range->next());
  EXPECT_EQ(child, range->next());

  LiveRange* expected_top = TestRangeBuilder(zone()).Build(0, 1);
  LiveRange* expected_bottom =
      TestRangeBuilder(zone()).Add(1, 2).Add(4, 6).Build();
  EXPECT_TRUE(RangesMatch(expected_top, range));
  EXPECT_TRUE(RangesMatch(expected_bottom, child));
}

TEST_F(LiveRangeUnitTest, SplitManyIntervalNoUsePositionsAfter) {
  TopLevelLiveRange* range =
      TestRangeBuilder(zone()).Add(0, 2).Add(4, 6).Build();
  LiveRange* child = Split(range, 5);

  EXPECT_NE(nullptr, range->next());
  EXPECT_EQ(child, range->next());

  LiveRange* expected_top =
      TestRangeBuilder(zone()).Add(0, 2).Add(4, 5).Build();
  LiveRange* expected_bottom = TestRangeBuilder(zone()).Build(5, 6);
  EXPECT_TRUE(RangesMatch(expected_top, range));
  EXPECT_TRUE(RangesMatch(expected_bottom, child));
}

TEST_F(LiveRangeUnitTest, SplitSingleIntervalUsePositions) {
  TopLevelLiveRange* range =
      TestRangeBuilder(zone()).Add(0, 3).AddUse(0).AddUse(2).Build();

  LiveRange* child = Split(range, 1);

  EXPECT_NE(nullptr, range->next());
  EXPECT_EQ(child, range->next());

  LiveRange* expected_top =
      TestRangeBuilder(zone()).Add(0, 1).AddUse(0).Build();
  LiveRange* expected_bottom =
      TestRangeBuilder(zone()).Add(1, 3).AddUse(2).Build();
  EXPECT_TRUE(RangesMatch(expected_top, range));
  EXPECT_TRUE(RangesMatch(expected_bottom, child));
}

TEST_F(LiveRangeUnitTest, SplitSingleIntervalUsePositionsAtPos) {
  TopLevelLiveRange* range =
      TestRangeBuilder(zone()).Add(0, 3).AddUse(0).AddUse(2).Build();

  LiveRange* child = Split(range, 2);

  EXPECT_NE(nullptr, range->next());
  EXPECT_EQ(child, range->next());

  LiveRange* expected_top =
      TestRangeBuilder(zone()).Add(0, 2).AddUse(0).AddUse(2).Build();
  LiveRange* expected_bottom = TestRangeBuilder(zone()).Build(2, 3);
  EXPECT_TRUE(RangesMatch(expected_top, range));
  EXPECT_TRUE(RangesMatch(expected_bottom, child));
}

TEST_F(LiveRangeUnitTest, SplitManyIntervalUsePositionsBetween) {
  TopLevelLiveRange* range =
      TestRangeBuilder(zone()).Add(0, 2).Add(4, 6).AddUse(1).AddUse(5).Build();
  LiveRange* child = Split(range, 3);

  EXPECT_NE(nullptr, range->next());
  EXPECT_EQ(child, range->next());

  LiveRange* expected_top =
      TestRangeBuilder(zone()).Add(0, 2).AddUse(1).Build();
  LiveRange* expected_bottom =
      TestRangeBuilder(zone()).Add(4, 6).AddUse(5).Build();
  EXPECT_TRUE(RangesMatch(expected_top, range));
  EXPECT_TRUE(RangesMatch(expected_bottom, child));
}

TEST_F(LiveRangeUnitTest, SplitManyIntervalUsePositionsAtInterval) {
  TopLevelLiveRange* range =
      TestRangeBuilder(zone()).Add(0, 2).Add(4, 6).AddUse(1).AddUse(4).Build();
  LiveRange* child = Split(range, 4);

  EXPECT_NE(nullptr, range->next());
  EXPECT_EQ(child, range->next());

  LiveRange* expected_top =
      TestRangeBuilder(zone()).Add(0, 2).AddUse(1).Build();
  LiveRange* expected_bottom =
      TestRangeBuilder(zone()).Add(4, 6).AddUse(4).Build();
  EXPECT_TRUE(RangesMatch(expected_top, range));
  EXPECT_TRUE(RangesMatch(expected_bottom, child));
}

TEST_F(LiveRangeUnitTest, SplitManyIntervalUsePositionsFront) {
  TopLevelLiveRange* range =
      TestRangeBuilder(zone()).Add(0, 2).Add(4, 6).AddUse(1).AddUse(5).Build();
  LiveRange* child = Split(range, 1);

  EXPECT_NE(nullptr, range->next());
  EXPECT_EQ(child, range->next());

  LiveRange* expected_top =
      TestRangeBuilder(zone()).Add(0, 1).AddUse(1).Build();
  LiveRange* expected_bottom =
      TestRangeBuilder(zone()).Add(1, 2).Add(4, 6).AddUse(5).Build();
  EXPECT_TRUE(RangesMatch(expected_top, range));
  EXPECT_TRUE(RangesMatch(expected_bottom, child));
}

TEST_F(LiveRangeUnitTest, SplitManyIntervalUsePositionsAfter) {
  TopLevelLiveRange* range =
      TestRangeBuilder(zone()).Add(0, 2).Add(4, 6).AddUse(1).AddUse(5).Build();
  LiveRange* child = Split(range, 5);

  EXPECT_NE(nullptr, range->next());
  EXPECT_EQ(child, range->next());

  LiveRange* expected_top =
      TestRangeBuilder(zone()).Add(0, 2).Add(4, 5).AddUse(1).AddUse(5).Build();
  LiveRange* expected_bottom = TestRangeBuilder(zone()).Build(5, 6);
  EXPECT_TRUE(RangesMatch(expected_top, range));
  EXPECT_TRUE(RangesMatch(expected_bottom, child));
}

class DoubleEndedSplitVectorTest : public TestWithZone {};

TEST_F(DoubleEndedSplitVectorTest, PushFront) {
  DoubleEndedSplitVector<int> vec;

  vec.push_front(zone(), 0);
  vec.push_front(zone(), 1);
  EXPECT_EQ(vec.front(), 1);
  EXPECT_EQ(vec.back(), 0);

  // Subsequent `push_front` should grow the backing allocation super-linearly.
  vec.push_front(zone(), 2);
  CHECK_EQ(vec.capacity(), 4);

  // As long as there is remaining capacity, `push_front` should not copy or
  // reallocate.
  int* address_of_0 = &vec.back();
  CHECK_EQ(*address_of_0, 0);
  vec.push_front(zone(), 3);
  EXPECT_EQ(address_of_0, &vec.back());
}

TEST_F(DoubleEndedSplitVectorTest, PopFront) {
  DoubleEndedSplitVector<int> vec;

  vec.push_front(zone(), 0);
  vec.push_front(zone(), 1);
  vec.pop_front();
  EXPECT_EQ(vec.size(), 1u);
  EXPECT_EQ(vec.front(), 0);
}

TEST_F(DoubleEndedSplitVectorTest, Insert) {
  DoubleEndedSplitVector<int> vec;

  // Inserts with `direction = kFrontOrBack` should not reallocate when
  // there is space at either the front or back.
  vec.insert(zone(), vec.end(), 0);
  vec.insert(zone(), vec.end(), 1);
  vec.insert(zone(), vec.end(), 2);
  CHECK_EQ(vec.capacity(), 4);

  size_t memory_before = zone()->allocation_size();
  vec.insert(zone(), vec.end(), 3);
  size_t used_memory = zone()->allocation_size() - memory_before;
  EXPECT_EQ(used_memory, 0u);
}

TEST_F(DoubleEndedSplitVectorTest, InsertFront) {
  DoubleEndedSplitVector<int> vec;

  // Inserts with `direction = kFront` should only copy elements to the left
  // of the insert position, if there is space at the front.
  vec.insert<kFront>(zone(), vec.begin(), 0);
  vec.insert<kFront>(zone(), vec.begin(), 1);
  vec.insert<kFront>(zone(), vec.begin(), 2);

  int* address_of_0 = &vec.back();
  CHECK_EQ(*address_of_0, 0);
  vec.insert<kFront>(zone(), vec.begin(), 3);
  EXPECT_EQ(address_of_0, &vec.back());
}

TEST_F(DoubleEndedSplitVectorTest, SplitAtBegin) {
  DoubleEndedSplitVector<int> vec;

  vec.insert(zone(), vec.end(), 0);
  vec.insert(zone(), vec.end(), 1);
  vec.insert(zone(), vec.end(), 2);

  DoubleEndedSplitVector<int> all_split_begin = vec.SplitAt(vec.begin());
  EXPECT_EQ(all_split_begin.size(), 3u);
  EXPECT_EQ(vec.size(), 0u);
}

TEST_F(DoubleEndedSplitVectorTest, SplitAtEnd) {
  DoubleEndedSplitVector<int> vec;

  vec.insert(zone(), vec.end(), 0);
  vec.insert(zone(), vec.end(), 1);
  vec.insert(zone(), vec.end(), 2);

  DoubleEndedSplitVector<int> empty_split_end = vec.SplitAt(vec.end());
  EXPECT_EQ(empty_split_end.size(), 0u);
  EXPECT_EQ(vec.size(), 3u);
}

TEST_F(DoubleEndedSplitVectorTest, SplitAtMiddle) {
  DoubleEndedSplitVector<int> vec;

  vec.insert(zone(), vec.end(), 0);
  vec.insert(zone(), vec.end(), 1);
  vec.insert(zone(), vec.end(), 2);

  DoubleEndedSplitVector<int> split_off = vec.SplitAt(vec.begin() + 1);
  EXPECT_EQ(split_off.size(), 2u);
  EXPECT_EQ(split_off[0], 1);
  EXPECT_EQ(split_off[1], 2);
  EXPECT_EQ(vec.size(), 1u);
  EXPECT_EQ(vec[0], 0);
}

TEST_F(DoubleEndedSplitVectorTest, AppendCheap) {
  DoubleEndedSplitVector<int> vec;

  vec.insert(zone(), vec.end(), 0);
  vec.insert(zone(), vec.end(), 1);
  vec.insert(zone(), vec.end(), 2);

  DoubleEndedSplitVector<int> split_off = vec.SplitAt(vec.begin() + 1);

  // `Append`s of just split vectors should not allocate.
  size_t memory_before = zone()->allocation_size();
  vec.Append(zone(), split_off);
  size_t used_memory = zone()->allocation_size() - memory_before;
  EXPECT_EQ(used_memory, 0u);

  EXPECT_EQ(vec[0], 0);
  EXPECT_EQ(vec[1], 1);
  EXPECT_EQ(vec[2], 2);
}

TEST_F(DoubleEndedSplitVectorTest, AppendGeneralCase) {
  DoubleEndedSplitVector<int> vec;
  vec.insert(zone(), vec.end(), 0);
  vec.insert(zone(), vec.end(), 1);

  DoubleEndedSplitVector<int> other;
  other.insert(zone(), other.end(), 2);

  // May allocate.
  vec.Append(zone(), other);

  EXPECT_EQ(vec[0], 0);
  EXPECT_EQ(vec[1], 1);
  EXPECT_EQ(vec[2], 2);
}

class UnhandledLiveRangeQueueTest : public TestWithZone {
 protected:
  using Queue = LinearScanAllocator::UnhandledLiveRangeQueue;

  TopLevelLiveRange* MakeRange(int vreg, int start, int end) {
    return TestRangeBuilder(zone()).Id(vreg).Build(start, end);
  }

  LiveRange* At(const Queue& queue, size_t index) const {
    return queue.buffer_[index];
  }

  void VerifyQueue(const Queue& queue) {
    auto compare = [](const LiveRange* a, const LiveRange* b) {
      return b->ShouldBeAllocatedBefore(a);
    };
    EXPECT_TRUE(
        std::is_heap(queue.buffer_.begin(), queue.buffer_.end(), compare));
    for (size_t i = 0; i < queue.buffer_.size(); ++i) {
      EXPECT_TRUE(queue.buffer_[i]->IsInUnhandledQueue());
      EXPECT_EQ(queue.buffer_[i]->unhandled_queue_index(), i);
    }
  }
};

TEST_F(UnhandledLiveRangeQueueTest, InsertPopAndErase) {
  Queue queue(zone());
  EXPECT_TRUE(queue.empty());

  // Single-element erase.
  TopLevelLiveRange* solo = MakeRange(0, 10, 20);
  queue.insert(solo);
  EXPECT_EQ(queue.size(), 1u);
  EXPECT_EQ(queue.top(), solo);
  VerifyQueue(queue);
  queue.erase(solo);
  EXPECT_TRUE(queue.empty());
  EXPECT_FALSE(solo->IsInUnhandledQueue());

  // Build a 12-element heap where each element starts >= its parent so layout
  // is exact: [10, 40, 20, 50, 60, 25, 30, 70, 80, 65, 90, 35].
  TopLevelLiveRange* r10 = MakeRange(1, 10, 12);
  TopLevelLiveRange* r40 = MakeRange(2, 40, 42);
  TopLevelLiveRange* r20 = MakeRange(3, 20, 22);
  TopLevelLiveRange* r50 = MakeRange(4, 50, 52);
  TopLevelLiveRange* r60 = MakeRange(5, 60, 62);
  TopLevelLiveRange* r25 = MakeRange(6, 25, 27);
  TopLevelLiveRange* r30 = MakeRange(7, 30, 32);
  TopLevelLiveRange* r70 = MakeRange(8, 70, 72);
  TopLevelLiveRange* r80 = MakeRange(9, 80, 82);
  TopLevelLiveRange* r65 = MakeRange(10, 65, 67);
  TopLevelLiveRange* r90 = MakeRange(11, 90, 92);
  TopLevelLiveRange* r35 = MakeRange(12, 35, 37);

  for (LiveRange* r :
       {r10, r40, r20, r50, r60, r25, r30, r70, r80, r65, r90, r35}) {
    queue.insert(r);
    VerifyQueue(queue);
  }

  // Erase internal node r60 (index 4, children r65 & r90): replacement r35
  // must sift UP past parent r40 to index 1.
  EXPECT_EQ(r60->unhandled_queue_index(), 4u);
  queue.erase(r60);
  EXPECT_FALSE(r60->IsInUnhandledQueue());
  EXPECT_EQ(r35->unhandled_queue_index(), 1u);
  EXPECT_EQ(r40->unhandled_queue_index(), 4u);
  VerifyQueue(queue);

  // Erase internal node r35 (index 1, 2 levels of children): replacement r90
  // triggers multi-level SiftDown(root=1) including the trailing single left
  // child (index 9).
  EXPECT_EQ(r35->unhandled_queue_index(), 1u);
  queue.erase(r35);
  EXPECT_FALSE(r35->IsInUnhandledQueue());
  EXPECT_EQ(r40->unhandled_queue_index(), 1u);
  EXPECT_EQ(r65->unhandled_queue_index(), 4u);
  EXPECT_EQ(r90->unhandled_queue_index(), 9u);
  VerifyQueue(queue);

  // Insert r45 (sifts to index 4, pushing r65 to index 10) and r42 (stays at
  // back index 11), then erase internal node r40 (index 1): Floyd's SiftDown
  // descends to a leaf and SiftUp(..., root=1) climbs all the way back up to
  // stop at root=1.
  TopLevelLiveRange* r45 = MakeRange(13, 45, 47);
  TopLevelLiveRange* r42 = MakeRange(14, 42, 44);
  queue.insert(r45);
  queue.insert(r42);
  EXPECT_EQ(r40->unhandled_queue_index(), 1u);
  EXPECT_EQ(r42->unhandled_queue_index(), 11u);
  queue.erase(r40);
  EXPECT_FALSE(r40->IsInUnhandledQueue());
  EXPECT_EQ(r42->unhandled_queue_index(), 1u);
  VerifyQueue(queue);

  // Erase root element.
  EXPECT_EQ(queue.top(), r10);
  queue.erase(r10);
  EXPECT_FALSE(r10->IsInUnhandledQueue());
  VerifyQueue(queue);

  // Re-insert a previously erased range (`r60`), test same-start tie-breaking
  // via controlflow_hint (`r25_hinted`), and test direct back-element erase
  // (`r95`).
  queue.insert(r60);
  VerifyQueue(queue);
  TopLevelLiveRange* r25_hinted = MakeRange(15, 25, 28);
  r25_hinted->set_controlflow_hint(0);
  queue.insert(r25_hinted);
  TopLevelLiveRange* r95 = MakeRange(16, 95, 97);
  queue.insert(r95);
  EXPECT_EQ(r95->unhandled_queue_index(), queue.size() - 1);
  queue.erase(r95);
  EXPECT_FALSE(r95->IsInUnhandledQueue());
  VerifyQueue(queue);

  std::vector<LiveRange*> popped;
  while (!queue.empty()) {
    LiveRange* cur = queue.top();
    popped.push_back(cur);
    queue.pop();
    EXPECT_FALSE(cur->IsInUnhandledQueue());
    VerifyQueue(queue);
  }

  ASSERT_EQ(popped.size(), 12u);
  EXPECT_EQ(popped[0], r20);
  EXPECT_EQ(popped[1], r25_hinted);
  EXPECT_EQ(popped[2], r25);
  EXPECT_EQ(popped[3], r30);
  EXPECT_EQ(popped[4], r42);
  EXPECT_EQ(popped[5], r45);
  EXPECT_EQ(popped[6], r50);
  EXPECT_EQ(popped[7], r60);
  EXPECT_EQ(popped[8], r65);
  EXPECT_EQ(popped[9], r70);
  EXPECT_EQ(popped[10], r80);
  EXPECT_EQ(popped[11], r90);
}

TEST_F(UnhandledLiveRangeQueueTest, UnionTransitionWithNextStart) {
  Queue queue(zone());
  TopLevelLiveRange* range =
      TestRangeBuilder(zone()).Id(1).Add(0, 4).Add(10, 14).Build();

  // Unhandled -> popped -> spilled without register -> unspilled ->
  // re-inserted -> popped -> assigned register -> inactive next_start_ ->
  // spilled -> unspilled -> re-inserted -> erased.
  AllocatedOperand spill_slot(LocationOperand::STACK_SLOT,
                              MachineRepresentation::kTagged, 0);
  range->SetSpillOperand(&spill_slot);

  queue.insert(range);
  VerifyQueue(queue);
  EXPECT_EQ(queue.top(), range);
  queue.pop();
  EXPECT_FALSE(range->IsInUnhandledQueue());

  range->Spill();
  EXPECT_FALSE(range->IsInUnhandledQueue());
  range->Unspill();
  EXPECT_FALSE(range->IsInUnhandledQueue());

  queue.insert(range);
  VerifyQueue(queue);
  queue.pop();
  EXPECT_FALSE(range->IsInUnhandledQueue());

  range->set_assigned_register(0);
  EXPECT_FALSE(range->IsInUnhandledQueue());
  EXPECT_EQ(range->NextStart(), LifetimePosition::Invalid());
  EXPECT_EQ(range->NextStartAfter(LifetimePosition::FromInt(5)),
            LifetimePosition::FromInt(10));
  EXPECT_EQ(range->NextStart(), LifetimePosition::FromInt(10));

  range->Spill();
  EXPECT_FALSE(range->IsInUnhandledQueue());
  range->Unspill();
  EXPECT_FALSE(range->IsInUnhandledQueue());

  queue.insert(range);
  VerifyQueue(queue);
  queue.erase(range);
  EXPECT_FALSE(range->IsInUnhandledQueue());
  EXPECT_TRUE(queue.empty());
}

TEST_F(UnhandledLiveRangeQueueTest, EraseLateStartRanges) {
  Queue queue(zone());
  constexpr int kNumEarlyRanges = 4096;
  queue.reserve(kNumEarlyRanges + 2);
  for (int i = 0; i < kNumEarlyRanges; ++i) {
    queue.insert(MakeRange(i, i * 2, i * 2 + 1));
  }

  TopLevelLiveRange* late_first =
      MakeRange(kNumEarlyRanges, kNumEarlyRanges * 4, kNumEarlyRanges * 4 + 1);
  TopLevelLiveRange* late_second = MakeRange(
      kNumEarlyRanges + 1, kNumEarlyRanges * 4 + 2, kNumEarlyRanges * 4 + 3);
  queue.insert(late_first);
  queue.insert(late_second);

  // Repeatedly erase and re-insert far-future leaf ranges (the
  // crbug.com/593234878 lookup pattern), exercising O(1) index lookup instead
  // of an O(N) heap scan.
  for (int i = 0; i < 2000; ++i) {
    LiveRange* to_erase = (i % 2 == 0) ? late_first : late_second;
    EXPECT_EQ(to_erase->unhandled_queue_index(),
              static_cast<uint32_t>(kNumEarlyRanges));
    queue.erase(to_erase);
    EXPECT_FALSE(to_erase->IsInUnhandledQueue());
    queue.insert(to_erase);
    EXPECT_TRUE(to_erase->IsInUnhandledQueue());
  }

  VerifyQueue(queue);
  EXPECT_EQ(queue.size(), static_cast<size_t>(kNumEarlyRanges + 2));
}

TEST_F(UnhandledLiveRangeQueueTest, RandomizedDifferentialTest) {
  struct RefCompare {
    bool operator()(const LiveRange* a, const LiveRange* b) const {
      return a->ShouldBeAllocatedBefore(b);
    }
  };

  constexpr int kPoolSize = 64;
  std::vector<TopLevelLiveRange*> pool;
  pool.reserve(kPoolSize);
  uint32_t rng = 0x12345678u;
  auto next_rand = [&rng]() -> uint32_t {
    rng = rng * 1664525u + 1013904223u;
    return rng;
  };

  for (int i = 0; i < kPoolSize; ++i) {
    int start = static_cast<int>((next_rand() % 32) * 2);
    TestRangeBuilder builder(zone());
    builder.Id(i).Add(start, start + 4);
    if (next_rand() % 2 == 0) {
      builder.AddUse(start + static_cast<int>(next_rand() % 4));
    }
    TopLevelLiveRange* r = builder.Build();
    if (next_rand() % 3 == 0) {
      r->set_controlflow_hint(static_cast<int>(next_rand() % 8));
    }
    pool.push_back(r);
  }

  Queue queue(zone());
  std::set<LiveRange*, RefCompare> ref;

  for (int step = 0; step < 500; ++step) {
    uint32_t op = next_rand() % 10;
    if (op < 5 || queue.empty()) {
      // Insert a range not currently in the queue.
      LiveRange* candidate = pool[next_rand() % kPoolSize];
      if (!candidate->IsInUnhandledQueue()) {
        queue.insert(candidate);
        auto [_, inserted] = ref.insert(candidate);
        EXPECT_TRUE(inserted);
      }
    } else if (op < 7) {
      // Pop minimum.
      LiveRange* top = queue.top();
      EXPECT_EQ(top, *ref.begin());
      queue.pop();
      ref.erase(ref.begin());
      EXPECT_FALSE(top->IsInUnhandledQueue());
    } else {
      // Erase an arbitrary queued element.
      size_t pick = next_rand() % queue.size();
      LiveRange* target = At(queue, pick);
      queue.erase(target);
      EXPECT_EQ(ref.erase(target), 1u);
      EXPECT_FALSE(target->IsInUnhandledQueue());
    }

    EXPECT_EQ(queue.size(), ref.size());
    EXPECT_EQ(queue.empty(), ref.empty());
    if (!queue.empty()) {
      EXPECT_EQ(queue.top(), *ref.begin());
    }
    VerifyQueue(queue);
  }

  // Drain remaining elements.
  while (!queue.empty()) {
    LiveRange* top = queue.top();
    EXPECT_EQ(top, *ref.begin());
    queue.pop();
    ref.erase(ref.begin());
    EXPECT_FALSE(top->IsInUnhandledQueue());
    VerifyQueue(queue);
  }
  EXPECT_TRUE(ref.empty());
}

}  // namespace compiler
}  // namespace internal
}  // namespace v8
