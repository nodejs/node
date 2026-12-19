// Copyright 2025 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#if !V8_ENABLE_WEBASSEMBLY
#error This header should only be included if WebAssembly is enabled.
#endif  // !V8_ENABLE_WEBASSEMBLY

#ifndef V8_COMPILER_TURBOSHAFT_WASM_SHUFFLE_REDUCER_H_
#define V8_COMPILER_TURBOSHAFT_WASM_SHUFFLE_REDUCER_H_

#include <algorithm>
#include <optional>

#include "src/base/template-utils.h"
#include "src/builtins/builtins.h"
#include "src/compiler/backend/simd-shuffle.h"
#include "src/compiler/turboshaft/assembler.h"
#include "src/compiler/turboshaft/operations.h"
#include "src/compiler/turboshaft/opmasks.h"
#include "src/compiler/turboshaft/phase.h"
#include "src/compiler/turboshaft/use-map.h"
#include "src/compiler/turboshaft/utils.h"
#include "src/zone/zone-containers.h"

namespace v8::internal::compiler::turboshaft {

#include "src/compiler/turboshaft/define-assembler-macros.inc"

using SmallShuffleVector = SmallZoneVector<const Simd128ShuffleOp*, 8>;

// The aim of this reducer is to reduce the size of shuffles, by looking at
// what elements are required and we do this by looking at their users:
// - Simd128UnaryOp ConvertLow ops
// - Simd128BinaryOp ExtMulLow ops
// - Simd128ShuffleOps
// If a shuffle is only used by an operation which only reads the low half of
// shuffle input, then we can reduce the shuffle to one which shuffles fewer
// bytes. When multiple ConvertLow and/or ExtMulLow are chained, then the
// required width of the shuffle can be further reduced.
// If a shuffle is only used by a shuffle which only uses half of a shuffle
// input, that input shuffle can also reduced.
// If lower and upper shuffles are used between the widening and narrowing of
// two vectors whose elements are bytes or half-words, with equal shuffle and
// widening widths, equal signedness of the widening and narrowing instructions
// and the shuffles preserve whole widened lanes, this can be replaced with a
// mask operating on byte indices. The upper shuffle only operates on the upper
// half of the lanes that extend the signedness, causing the widen and narrow
// operations to be redundant too.

// Used by the analysis to search back from uses to their defs, looking for
// shuffles that could be reduced.

enum class ShuffleSide : uint8_t {
  kLeft,
  kRight,
};

inline bool InRange(uint8_t byte_index, const ShuffleSide side) {
  constexpr uint8_t left_lower = 0;
  constexpr uint8_t left_upper = 15;
  constexpr uint8_t right_lower = 16;
  constexpr uint8_t right_upper = 31;
  if (side == ShuffleSide::kLeft) {
    return byte_index >= left_lower && byte_index <= left_upper;
  } else {
    return byte_index >= right_lower && byte_index <= right_upper;
  }
}

class DemandedBytes {
 public:
  template <uint8_t num_bytes>
  static DemandedBytes Low() {
    static_assert(base::bits::IsPowerOfTwo(num_bytes));
    static_assert(num_bytes >= 1);
    static_assert(num_bytes <= kSimd128Size);
    return DemandedBytes(num_bytes);
  }

  static DemandedBytes All() { return Low<kSimd128Size>(); }

  static DemandedBytes Low(uint8_t num_bytes) {
    DCHECK(base::bits::IsPowerOfTwo(num_bytes));
    DCHECK_GE(num_bytes, 1);
    DCHECK_LE(num_bytes, kSimd128Size);
    switch (num_bytes) {
      default:
        UNREACHABLE();
      case 1:
        return Low<1>();
      case 2:
        return Low<2>();
      case 4:
        return Low<4>();
      case 8:
        return Low<8>();
      case 16:
        return Low<16>();
    }
  }

  static DemandedBytes LowFromTotalBytes(uint8_t total_bytes) {
    return Low(std::bit_ceil(total_bytes));
  }

  static DemandedBytes LowFromLane(uint8_t bytes_per_lane, uint8_t lane_index) {
    uint8_t total_bytes = bytes_per_lane * (lane_index + 1);
    return LowFromTotalBytes(total_bytes);
  }

  static DemandedBytes LowFromMaxShuffleIndex(uint8_t index) {
    return Low(std::bit_ceil(static_cast<uint8_t>(1 + (index % kSimd128Size))));
  }

  // Halve the number of demanded low bytes, to a limit.
  void HalveWithLimit(uint8_t min_bytes) {
    DCHECK_GE(min_bytes, 1);
    DCHECK(base::bits::IsPowerOfTwo(min_bytes));
    if (bytes() <= min_bytes) return;
    bytes_ >>= 1;
  }

  void Max(const DemandedBytes& demanded) {
    if (demanded.bytes() > bytes()) {
      bytes_ = demanded.bytes();
      DCHECK(base::bits::IsPowerOfTwo(bytes()));
      DCHECK_GE(bytes(), 1);
      DCHECK_LE(bytes(), kSimd128Size);
    }
  }

  void WidenToLaneBoundary(uint8_t bytes_per_lane) {
    DCHECK(base::bits::IsPowerOfTwo(bytes_per_lane));
    DCHECK_GE(bytes_per_lane, 1);
    DCHECK_LE(bytes_per_lane, kSimd128Size);
    DCHECK(base::bits::IsPowerOfTwo(bytes()));
    bytes_ = std::max(bytes_, bytes_per_lane);
  }

  bool IsLessThanOrEqual(const DemandedBytes& demanded) const {
    return bytes() <= demanded.bytes();
  }

  bool IsLow(uint8_t num_bytes) const { return bytes() == num_bytes; }
  bool IsAll() const { return IsLow(kSimd128Size); }

  Simd128ShuffleOp::Kind GetShuffleKind() const {
    if (IsLow(1)) return Simd128ShuffleOp::Kind::kI8x1;
    if (IsLow(2)) return Simd128ShuffleOp::Kind::kI8x2;
    if (IsLow(4)) return Simd128ShuffleOp::Kind::kI8x4;
    if (IsLow(8)) return Simd128ShuffleOp::Kind::kI8x8;
    if (IsLow(16)) return Simd128ShuffleOp::Kind::kI8x16;
    UNREACHABLE();
  }

  uint8_t bytes() const { return bytes_; }

 private:
  explicit DemandedBytes(uint8_t bytes) : bytes_(bytes) {}

  uint8_t bytes_;
};

class DemandedByteAnalysis {
 public:
  static constexpr int kMaxNumOperations = 300;
  static constexpr uint8_t kMaxPassThruDepth = 8;

  struct DemandState {
    DemandedBytes bytes;
    uint8_t pass_thru_depth = 0;
  };

  static constexpr std::array unary_low_half_ops = {
      Simd128UnaryOp::Kind::kI16x8SConvertI8x16Low,
      Simd128UnaryOp::Kind::kI16x8UConvertI8x16Low,
      Simd128UnaryOp::Kind::kI32x4SConvertI16x8Low,
      Simd128UnaryOp::Kind::kI32x4UConvertI16x8Low,
      Simd128UnaryOp::Kind::kI64x2SConvertI32x4Low,
      Simd128UnaryOp::Kind::kI64x2UConvertI32x4Low,
      Simd128UnaryOp::Kind::kF32x4PromoteLowF16x8,
      Simd128UnaryOp::Kind::kF64x2PromoteLowF32x4,
      Simd128UnaryOp::Kind::kF64x2ConvertLowI32x4S,
      Simd128UnaryOp::Kind::kF64x2ConvertLowI32x4U,
  };
  static constexpr std::array binary_low_half_ops = {
      Simd128BinopOp::Kind::kI16x8ExtMulLowI8x16S,
      Simd128BinopOp::Kind::kI16x8ExtMulLowI8x16U,
      Simd128BinopOp::Kind::kI32x4ExtMulLowI16x8S,
      Simd128BinopOp::Kind::kI32x4ExtMulLowI16x8U,
      Simd128BinopOp::Kind::kI64x2ExtMulLowI32x4S,
      Simd128BinopOp::Kind::kI64x2ExtMulLowI32x4U,
  };

  static bool IsUnaryLowHalfOp(Simd128UnaryOp::Kind kind) {
    return std::find(unary_low_half_ops.begin(), unary_low_half_ops.end(),
                     kind) != unary_low_half_ops.end();
  }
  static bool IsBinaryLowHalfOp(Simd128BinopOp::Kind kind) {
    return std::find(binary_low_half_ops.begin(), binary_low_half_ops.end(),
                     kind) != binary_low_half_ops.end();
  }
  static bool IsUnaryPassThruOp(Simd128UnaryOp::Kind kind) {
    return v8_flags.wasm_deep_shuffle_opt && Simd128UnaryOp::IsLaneWise(kind);
  }
  static bool IsBinaryPassThruOp(Simd128BinopOp::Kind kind) {
    return v8_flags.wasm_deep_shuffle_opt && Simd128BinopOp::IsLaneWise(kind);
  }
  static bool IsShiftPassThruOp(Simd128ShiftOp::Kind kind) {
    return v8_flags.wasm_deep_shuffle_opt && Simd128ShiftOp::IsLaneWise(kind);
  }
  static bool IsTernaryPassThruOp(Simd128TernaryOp::Kind kind) {
    return v8_flags.wasm_deep_shuffle_opt && Simd128TernaryOp::IsLaneWise(kind);
  }

  using DemandedByteMap =
      ZoneVector<std::pair<const Operation*, DemandedBytes>>;

  DemandedByteAnalysis(Zone* phase_zone, const Graph& input_graph)
      : phase_zone_(phase_zone), input_graph_(input_graph) {}

  void Add(OpIndex node, DemandedBytes demanded) {
    Add(node, DemandState{demanded});
  }
  void Add(OpIndex node) { Add(node, DemandedBytes::Low(kSimd128Size)); }
  void RecordOp(const Operation& op, DemandedBytes demanded) {
    RecordOp(op, DemandState{demanded});
  }
  void AddOp(const Simd128UnaryOp& op, DemandedBytes demanded) {
    AddOp(op, DemandState{demanded});
  }
  void AddOp(const Simd128BinopOp& op, DemandedBytes demanded) {
    AddOp(op, DemandState{demanded});
  }
  void AddOp(const Simd128ExtractLaneOp& op, DemandedBytes demanded) {
    AddOp(op, DemandState{demanded});
  }
  void AddOp(const Simd128LaneMemoryOp& op, DemandedBytes demanded) {
    AddOp(op, DemandState{demanded});
  }
  void Revisit();

  const DemandedByteMap& demanded_bytes() const { return demanded_bytes_; }

  const Graph& input_graph() const { return input_graph_; }

  bool Visited(const Operation* op) const { return visited_.count(op); }

 private:
  class MultiUserBits {
   public:
    MultiUserBits(const Operation* op, DemandState demand, uint32_t num_users)
        : op_(op), demand_(demand), num_users_(num_users) {}

    const Operation* op() const { return op_; }
    DemandState demand() const { return demand_; }
    uint32_t num_users() const { return num_users_; }

    void Add(DemandState demand) {
      demand_.bytes.Max(demand.bytes);
      demand_.pass_thru_depth =
          std::max(demand_.pass_thru_depth, demand.pass_thru_depth);
      ++num_users_;
    }

    bool FoundAllUsers() const {
      return !op()->saturated_use_count.IsSaturated() &&
             op()->saturated_use_count.Is(num_users());
    }

   private:
    const Operation* op_;
    DemandState demand_;
    uint32_t num_users_;
  };

  // For the given op, return whether we have now visited it from all of its
  // users and so we know all of the used bytes.
  std::optional<DemandState> AddUserAndCheckFoundAll(const Operation& op,
                                                     DemandState demand);
  bool TrySearchThroughPassThru(const Operation& op, DemandState& demand,
                                uint8_t bytes_per_lane) const;
  void Add(OpIndex node, DemandState demand);
  void AddOp(const Simd128UnaryOp& unop, DemandState demand);
  void AddOp(const Simd128BinopOp& binop, DemandState demand);
  void AddOp(const Simd128ShiftOp& shiftop, DemandState demand);
  void AddOp(const Simd128TernaryOp& ternary, DemandState demand);
  void AddOp(const Simd128ExtractLaneOp& extract_op, DemandState demand);
  void AddOp(const Simd128LaneMemoryOp& lane_op, DemandState demand);
  void RecordOp(const Operation& op, DemandState demand);
  void RecordPartialOp(const Operation& op, DemandState demand);
  void RecordPartialOp(const Simd128UnaryOp& unop, DemandState demand);
  void RecordPartialOp(const Simd128BinopOp& binop, DemandState demand);
  void RecordPartialOp(const Simd128ShiftOp& shiftop, DemandState demand);
  void RecordPartialOp(const Simd128TernaryOp& ternary, DemandState demand);
  void RevisitShuffle(const Simd128ShuffleOp& shuffle, DemandedBytes demanded);

  Zone* phase_zone_;
  const Graph& input_graph_;
  DemandedByteMap demanded_bytes_{phase_zone_};
  ZoneVector<MultiUserBits> to_revisit_{phase_zone_};
  ZoneUnorderedSet<const Operation*> visited_{phase_zone_};
  bool demanded_limit_reached_ = false;
  bool revisit_limit_reached_ = false;
};

class WasmShuffleAnalyzer {
 public:
  struct DeinterleaveLoadCandidate {
    const Simd128LoadPairDeinterleaveOp::Kind kind;
    const LoadOp& left;
    const LoadOp& right;
    const Simd128ShuffleOp& even_shfop;
    const Simd128ShuffleOp& odd_shfop;
  };

  struct NarrowShuffleCandidate {
    OpIndex narrow;
    OpIndex left;
    OpIndex right;
    std::array<uint8_t, kSimd128Size> shuffle;
  };

  // To represent a shuffle that has one, or more, shuffles as inputs, or a
  // shuffle that is used by another shuffle.
  class ShuffleWindow {
   public:
    ShuffleWindow(const Simd128ShuffleOp& shuffle, uint8_t begin_index,
                  DemandedBytes demanded)
        : shuffle_(&shuffle), begin_index_(begin_index), demanded_(demanded) {
      DCHECK(begin_index < kSimd128Size);
    }

    // Calculate DemandedBytes of the input from the span of indices that
    // this shuffle uses.
    DemandedBytes InputDemanded() const {
      // Check that the range covered by this window is exclusively reading from
      // either the left or right input.
      DCHECK(std::all_of(
                 begin(), end(),
                 [](uint8_t i) { return InRange(i, ShuffleSide::kLeft); }) ||
             std::all_of(begin(), end(), [](uint8_t i) {
               return InRange(i, ShuffleSide::kRight);
             }));
      uint8_t input_msb = *std::max_element(begin(), end());
      DCHECK_LT(input_msb - LowestInputByte(), kSimd128Size);
      uint8_t span = input_msb - LowestInputByte() + 1;
      return DemandedBytes::LowFromTotalBytes(span);
    }

    // Demanded bytes of shuffle.
    DemandedBytes OutputDemanded() const { return demanded_; }

    // If LSB used byte of the input isn't 0 or 16, which would be the LSB of
    // the left or right input, then the input shuffle will need to be shifted
    // left.
    bool InputRequiresShift() const { return LowestInputByte() % kSimd128Size; }

    void ReadShifted(std::array<uint8_t, kSimd128Size>& shuffle) const {
      const uint8_t base = LowestInputByte() >= kSimd128Size ? kSimd128Size : 0;
      const uint8_t input_lsb = LowestInputByte();
      std::transform(begin(), end(), shuffle.begin() + begin_index(),
                     [&base, &input_lsb](uint8_t original) {
                       return base + original - input_lsb;
                     });
    }

    void Shift(std::array<uint8_t, kSimd128Size>& shuffle) const {
      std::copy_n(shuffle.begin() + begin_index(), OutputDemanded().bytes(),
                  shuffle.begin());
    }

    // The least-significant byte of the input which is used by the shuffle, in
    // the inclusive range: 0-31.
    uint8_t LowestInputByte() const {
      return *std::min_element(begin(), end());
    }

    // Pointer to the beginning of the window.
    const uint8_t* begin() const {
      return shuffle_->shuffle.data() + begin_index();
    }

    // Pointer to the past-the-end element of the window.
    const uint8_t* end() const {
      if (begin_index() + OutputDemanded().bytes() >= kSimd128Size) {
        return shuffle()->shuffle.data() + kSimd128Size;
      }
      return begin() + OutputDemanded().bytes();
    }

    // The index into the shuffle byte array.
    uint8_t begin_index() const { return begin_index_; }

    const Simd128ShuffleOp* shuffle() const { return shuffle_; }

   private:
    const Simd128ShuffleOp* shuffle_;
    uint8_t begin_index_;
    DemandedBytes demanded_;
  };

  struct DotCandidate {
    OpIndex dot;
    OpIndex left;
    OpIndex right;
  };

  // Represents one candidate dot-product reduction rooted at an
  // I32x4AddReduce. The search walks backwards through a tree of I32x4Add,
  // Phi, and I32x4DotI8x16{S,U} operations, collecting dots whose generated
  // input shuffles can be removed. For each discovered Dot we may remove the
  // input shuffles, which are introduced during instruction-selection
  // normalization, because we know that we have a partial sum and each addition
  // can be performed in any lane.
  //
  // The use map is intentionally not needed during the backwards search. It is
  // created lazily only after the cheap search finds at least one dot, and is
  // then used to prove that all live uses of the discovered add/Phi/dot nodes
  // stay inside the reduction, except for I32x4AddReduce users.
  class Reduction {
   public:
    enum class SearchResult { kContinue, kAbort };

    Reduction(const Graph& graph,
              const ZoneUnorderedSet<OpIndex>& existing_dot_candidates,
              Zone* phase_zone)
        : input_graph_(graph),
          existing_dot_candidates_(existing_dot_candidates),
          phase_zone_(phase_zone) {}
    SearchResult Search(const Operation& op);
    SearchResult Search(const Simd128BinopOp& binop);
    SearchResult Search(const PhiOp& phi);
    const Graph& input_graph() const { return input_graph_; }
    const base::SmallVector<DotCandidate, 2>& candidates() const {
      return dot_candidates_;
    }
    bool UsesStayInReduction(const Simd128UseMap& use_map) const;

   private:
    const Graph& input_graph_;
    // The set of I32x4DotI8x16{S,U} operations that we've previously discovered
    // in a different search.
    const ZoneUnorderedSet<OpIndex>& existing_dot_candidates_;
    Zone* phase_zone_;
    // All the operations that we've discovered during the search.
    ZoneUnorderedSet<OpIndex> visited_{phase_zone_};
    // All the operations that are considered a part of the reduction, which
    // are: I32x4Add, I32x4DotI8x16{S,U} and Phis.
    ZoneUnorderedSet<OpIndex> nodes_{phase_zone_};
    // The list of candidates that this search discovers.
    base::SmallVector<DotCandidate, 2> dot_candidates_;
  };

  void ProcessShuffleOfLoads(const Simd128ShuffleOp& shfop, const LoadOp& left,
                             const LoadOp& right);
  bool CouldLoadPair(const LoadOp& load0, const LoadOp& load1) const;
  void AddLoadMultipleCandidate(const Simd128ShuffleOp& even_shuffle,
                                const Simd128ShuffleOp& odd_shuffle,
                                const LoadOp& left, const LoadOp& right,
                                Simd128LoadPairDeinterleaveOp::Kind kind);

  std::optional<DeinterleaveLoadCandidate> GetDeinterleaveCandidate(
      const LoadOp* load) const {
    for (auto& candidate : deinterleave_load_candidates_) {
      if (&candidate.left == load || &candidate.right == load) {
        return candidate;
      }
    }
    return {};
  }

  std::optional<DotCandidate> GetDotCandidate(OpIndex node) {
    for (auto& candidate : dot_candidates_) {
      if (candidate.dot == node) return candidate;
    }
    return {};
  }

  std::optional<NarrowShuffleCandidate> GetNarrowShuffleCandidate(
      OpIndex node) const {
    for (auto& candidate : narrow_shuffle_candidates_) {
      if (candidate.narrow == node) return candidate;
    }
    return {};
  }

  WasmShuffleAnalyzer(Zone* phase_zone, const Graph& input_graph)
      : phase_zone_(phase_zone), input_graph_(input_graph) {}

  V8_EXPORT_PRIVATE void Run();

  void Process(const Operation& op);
  void ProcessUnary(const Simd128UnaryOp& unop);
  void ProcessBinary(const Simd128BinopOp& binop);
  void ProcessReplaceLane(const Simd128ReplaceLaneOp& replace_op);
  void ProcessExtractLane(const Simd128ExtractLaneOp& extract_op);
  void ProcessLaneMemory(const Simd128LaneMemoryOp& lane_op);
  void ProcessReduce(const Simd128ReduceOp& reduce_op);
  void ProcessShuffle(const Simd128ShuffleOp& shuffle_op);
  void TryReduceFromMSB(OpIndex input, const Simd128ShuffleOp& shuffle,
                        const ShuffleSide side);
  // Return true if shuffle_op will be reduced.
  bool ProcessShuffleOfShuffle(const Simd128ShuffleOp& shuffle_op,
                               const Simd128ShuffleOp& shuffle,
                               const ShuffleSide side);
  void ProcessNarrowShuffle(const Simd128BinopOp& binop);

  bool ShouldReduce() const {
    return !demanded_byte_analysis_.demanded_bytes().empty() ||
           !dot_candidates_.empty() || !narrow_shuffle_candidates_.empty() ||
           !deinterleave_load_candidates_.empty() ||
           !load_lane_candidates_.empty() ||
           !shuffles_to_read_shifted_.empty() || !shuffles_to_shift_.empty();
  }

  const DemandedByteAnalysis::DemandedByteMap& ops_to_reduce() const {
    return demanded_byte_analysis_.demanded_bytes();
  }

  DemandedBytes GetDemandedBytes(const Operation* op) const {
    for (const auto& [narrow_op, bytes] : ops_to_reduce()) {
      if (op == narrow_op) {
        return bytes;
      }
    }
    return DemandedBytes::All();
  }

  void AddLoadLaneCandidate(const LoadOp* load,
                            const Simd128ReplaceLaneOp& replace) {
    load_lane_candidates_[load] = &replace;
  }

  std::optional<const Simd128ReplaceLaneOp*> IsLoadLaneCandidate(
      const LoadOp& op) {
    auto it = load_lane_candidates_.find(&op);
    if (it != load_lane_candidates_.end()) return it->second;
    return {};
  }

  std::optional<OpIndex> GetMergedLoadReplaceLane(
      const Simd128ReplaceLaneOp& op) {
    auto it = load_lanes_.find(&op);
    if (it != load_lanes_.end()) return it->second;
    return {};
  }

  void RecordLoadLane(const Simd128ReplaceLaneOp* replace, OpIndex load_lane) {
    load_lanes_[replace] = load_lane;
  }

  const ShuffleWindow* FindShiftWindow(const Simd128ShuffleOp& shuffle) const {
    for (const auto& window : shuffles_to_shift_) {
      if (window.shuffle() == &shuffle) return &window;
    }
    return nullptr;
  }

  bool IsShuffleToShift(const Simd128ShuffleOp& shuffle) const {
    return FindShiftWindow(shuffle) != nullptr;
  }

  const SmallZoneVector<ShuffleWindow, 8>& shuffles_to_shift() const {
    return shuffles_to_shift_;
  }

  const SmallZoneVector<ShuffleWindow, 8> shuffles_to_read_shifted() const {
    return shuffles_to_read_shifted_;
  }

  const Graph& input_graph() const { return input_graph_; }

 private:
  const Simd128UseMap& GetOrCreateUseMap() {
    if (use_map_ == nullptr) {
      use_map_ = phase_zone_->New<Simd128UseMap>(input_graph_, phase_zone_);
    }
    return *use_map_;
  }

  std::optional<const Simd128ShuffleOp*> GetOtherShuffleUser(
      const LoadOp& left, const LoadOp& right,
      const SmallShuffleVector& shuffles) const {
    for (const auto* shuffle : shuffles) {
      const auto& shuffle_left =
          input_graph().Get(shuffle->left()).Cast<LoadOp>();
      const auto& shuffle_right =
          input_graph().Get(shuffle->right()).Cast<LoadOp>();
      if (&shuffle_left == &left && &shuffle_right == &right) {
        return shuffle;
      }
    }
    return {};
  }

  Zone* phase_zone_;
  const Graph& input_graph_;
  DemandedByteAnalysis demanded_byte_analysis_{phase_zone_, input_graph_};
  Simd128UseMap* use_map_ = nullptr;
  SmallZoneVector<ShuffleWindow, 8> shuffles_to_shift_{phase_zone_};
  SmallZoneVector<ShuffleWindow, 8> shuffles_to_read_shifted_{phase_zone_};
  ZoneUnorderedMap<const LoadOp*, const Simd128ReplaceLaneOp*>
      load_lane_candidates_{phase_zone_};
  ZoneUnorderedMap<const Simd128ReplaceLaneOp*, OpIndex> load_lanes_{
      phase_zone_};
  SmallShuffleVector even_64x2_shuffles_{phase_zone_};
  SmallShuffleVector odd_64x2_shuffles_{phase_zone_};
  SmallShuffleVector even_32x4_shuffles_{phase_zone_};
  SmallShuffleVector odd_32x4_shuffles_{phase_zone_};
  SmallShuffleVector even_16x8_shuffles_{phase_zone_};
  SmallShuffleVector odd_16x8_shuffles_{phase_zone_};
  SmallShuffleVector even_8x16_shuffles_{phase_zone_};
  SmallShuffleVector odd_8x16_shuffles_{phase_zone_};
  base::SmallVector<DeinterleaveLoadCandidate, 8> deinterleave_load_candidates_;
  ZoneUnorderedSet<OpIndex> dot_candidate_nodes_{phase_zone_};
  base::SmallVector<DotCandidate, 4> dot_candidates_;
  base::SmallVector<NarrowShuffleCandidate, 4> narrow_shuffle_candidates_;
};

template <class Next>
class WasmShuffleReducer : public Next {
 private:
  WasmShuffleAnalyzer* analyzer_ = nullptr;

#if V8_TARGET_ARCH_ARM64
  struct GeneratedShuffleKey {
    BlockIndex block;
    V<Simd128> left;
    V<Simd128> right;
    Simd128ShuffleOp::Kind kind;
    SimdShuffle::CanonicalShuffle pattern;

    bool operator==(const GeneratedShuffleKey&) const = default;
    template <typename H>
    friend H AbslHashValue(H h, const GeneratedShuffleKey& key) {
      return H::combine(std::move(h), key.block, key.left, key.right, key.kind,
                        key.pattern);
    }
  };

  ZoneAbslFlatHashMap<GeneratedShuffleKey, V<Simd128>> generated_shuffles_{
      __ phase_zone()};

  V<Simd128> GetOrCreateShuffle(V<Simd128> left, V<Simd128> right,
                                Simd128ShuffleOp::Kind kind,
                                SimdShuffle::CanonicalShuffle pattern) {
    GeneratedShuffleKey key{__ current_block()->index(), left, right, kind,
                            pattern};
    auto [it, inserted] = generated_shuffles_.try_emplace(key);
    if (!inserted) return it->second;
    std::optional<SimdShuffle::ShuffleArray<kSimd128Size>> stage_shuffle =
        SimdShuffle::TryGetCanonicalMask(pattern);
    DCHECK(stage_shuffle.has_value());
    V<Simd128> result =
        __ Simd128Shuffle(left, right, kind, stage_shuffle->data());
    it->second = result;
    return result;
  }

  // Decompose the deinterleaving shuffles which map to a sequence of UZP
  // instructions. Keeping the sequence in the graph allows common prefixes
  // of several deinterleaves to be shared.
  OptionalV<Simd128> TryDecomposeDeinterleave(
      V<Simd128> left, V<Simd128> right, Simd128ShuffleOp::Kind kind,
      const std::array<uint8_t, kSimd128Size>& shuffle) {
    bool needs_swap;
    bool is_swizzle;
    auto try_match_sequence = [&]<int shuffle_size>() {
      std::array<uint8_t, shuffle_size> bytes;
      std::copy_n(shuffle.begin(), bytes.size(), bytes.begin());
      SimdShuffle::CanonicalizeShuffle<kSimd128Size, shuffle_size>(
          left == right, bytes.data(), &needs_swap, &is_swizzle);
      return SimdShuffle::TryGetCanonicalDeinterleaveSequence(
          SimdShuffle::TryMatchCanonical(bytes, is_swizzle));
    };
    std::optional<SimdShuffle::CanonicalShuffleSequence> sequence;
    if (kind == Simd128ShuffleOp::Kind::kI8x8) {
      sequence = try_match_sequence.template operator()<kSimd128HalfSize>();
    } else if (kind == Simd128ShuffleOp::Kind::kI8x4) {
      sequence = try_match_sequence.template operator()<kSimd128QuarterSize>();
    } else {
      return {};
    }
    if (!sequence) return {};
    if (needs_swap) std::swap(left, right);
    if (is_swizzle) right = left;

    static constexpr std::array kinds = {Simd128ShuffleOp::Kind::kI8x16,
                                         Simd128ShuffleOp::Kind::kI8x8,
                                         Simd128ShuffleOp::Kind::kI8x4};
    // Each stage halves the number of output bytes. A two-stage four-byte
    // swizzle reads a single input, so the low eight bytes of the first stage
    // contain everything the second stage needs. Start at kI8x8 in that case.
    // For an eight-byte result, start at kI8x16 so the second stage defines
    // all eight bytes. A three-stage sequence uses all three widths.
    const uint8_t kind_offset = kind == Simd128ShuffleOp::Kind::kI8x4 &&
                                        is_swizzle && sequence->count == 2
                                    ? 1
                                    : 0;
    DCHECK_GT(sequence->count, 0);
    DCHECK_LE(sequence->count + kind_offset, kinds.size());
    V<Simd128> result = GetOrCreateShuffle(left, right, kinds[kind_offset],
                                           sequence->patterns[0]);
    for (uint8_t stage = 1; stage < sequence->count; ++stage) {
      result = GetOrCreateShuffle(result, result, kinds[stage + kind_offset],
                                  sequence->patterns[stage]);
    }
    return result;
  }
#endif  // V8_TARGET_ARCH_ARM64

  struct DeinterleaveLoadShuffle {
    const Simd128ShuffleOp* shuffle;
    OpIndex og_index;
    uint8_t result_index;
  };

  struct DeinterleaveLoad {
    const LoadOp* load;
    OpIndex og_index;
  };
  base::SmallVector<DeinterleaveLoad, 8> combined_loads_;
  base::SmallVector<DeinterleaveLoadShuffle, 8> deinterleave_load_shuffles_;

  void AddCombinedLoad(const LoadOp& load, OpIndex og_index) {
    combined_loads_.emplace_back(&load, og_index);
  }

  void AddDeinterleavedShuffle(const Simd128ShuffleOp& shuffle,
                               OpIndex og_index, uint8_t result_index) {
    deinterleave_load_shuffles_.emplace_back(&shuffle, og_index, result_index);
  }

  std::optional<const DeinterleaveLoadShuffle*> IsDeinterleaveLoadShuffle(
      const Simd128ShuffleOp* shuffle) const {
    for (const auto& deinterleave_load : deinterleave_load_shuffles_) {
      if (deinterleave_load.shuffle == shuffle) {
        return &deinterleave_load;
      }
    }
    return {};
  }

  std::optional<OpIndex> MaybeAlreadyCombined(const LoadOp* load) const {
    for (const auto& combined : combined_loads_) {
      if (combined.load == load) {
        return combined.og_index;
      }
    }
    return {};
  }

 public:
  TURBOSHAFT_REDUCER_BOILERPLATE(WasmShuffleReducer)

  void Analyze() {
    PipelineData* data = __ data();
    if (data->has_wasm_shuffle_analyzer()) {
      analyzer_ = data->wasm_shuffle_analyzer();
    } else {
      Zone* phase_zone = __ phase_zone();
      analyzer_ = phase_zone->template New<WasmShuffleAnalyzer>(
          phase_zone, __ input_graph());
      analyzer_->Run();
    }
    Next::Analyze();
  }

  OpIndex REDUCE_INPUT_GRAPH(Simd128Binop)(OpIndex ig_index,
                                           const Simd128BinopOp& binop) {
    LABEL_BLOCK(no_change) {
      return Next::ReduceInputGraphSimd128Binop(ig_index, binop);
    }
    if (ShouldSkipOptimizationStep()) goto no_change;

    if (auto maybe_dot = analyzer_->GetDotCandidate(ig_index)) {
      DCHECK(binop.kind == any_of(Simd128BinopOp::Kind::kI32x4DotI8x16S,
                                  Simd128BinopOp::Kind::kI32x4DotI8x16U));
      return __ Simd128Binop(__ MapToNewGraph(maybe_dot->left),
                             __ MapToNewGraph(maybe_dot->right), binop.kind);
    }

    if (const std::optional<WasmShuffleAnalyzer::NarrowShuffleCandidate>
            maybe_shuffle = analyzer_->GetNarrowShuffleCandidate(ig_index)) {
      return __ Simd128Shuffle(__ MapToNewGraph(maybe_shuffle->left),
                               __ MapToNewGraph(maybe_shuffle->right),
                               Simd128ShuffleOp::Kind::kI8x16,
                               maybe_shuffle->shuffle);
    }

    goto no_change;
  }

  OpIndex REDUCE_INPUT_GRAPH(Simd128ReplaceLane)(
      OpIndex ig_index, const Simd128ReplaceLaneOp& replace_lane) {
    if (!ShouldSkipOptimizationStep()) {
      if (auto load_lane = analyzer_->GetMergedLoadReplaceLane(replace_lane)) {
        return load_lane.value();
      }
    }
    return Next::ReduceInputGraphSimd128ReplaceLane(ig_index, replace_lane);
  }

  OpIndex REDUCE_INPUT_GRAPH(Load)(OpIndex ig_index, const LoadOp& load) {
    LABEL_BLOCK(no_change) {
      return Next::ReduceInputGraphLoad(ig_index, load);
    }
    if (ShouldSkipOptimizationStep()) goto no_change;

    if (auto maybe_replace_lane = analyzer_->IsLoadLaneCandidate(load)) {
      const Simd128ReplaceLaneOp* replace_lane = maybe_replace_lane.value();
      OpIndex og_into = __ template MapToNewGraph<true>(replace_lane->into());
      if (og_into.valid()) {
        V<WordPtr> base = __ MapToNewGraph(load.base());
        V<WordPtr> index;
        if (load.index().has_value()) {
          index = __ MapToNewGraph(load.index().value());
          if (load.offset != 0) {
            index = __ WordPtrAdd(index, load.offset);
          }
        } else {
          index = __ IntPtrConstant(load.offset);
        }
        DCHECK_EQ(load.element_size_log2, 0);

        Simd128LaneMemoryOp::LaneKind lane_kind =
            Simd128LaneMemoryOp::LaneKindFromBytes(
                load.loaded_rep.SizeInBytes());
        OpIndex load_lane = __ Simd128LaneMemory(
            base, index, og_into, Simd128LaneMemoryOp::Mode::kLoad, load.kind,
            lane_kind, replace_lane->lane, 0);
        analyzer_->RecordLoadLane(replace_lane, load_lane);
        return load_lane;
      }
    }

#if V8_TARGET_ARCH_ARM64
    if (!v8_flags.wasm_deinterleave_loads) goto no_change;

    if (load.loaded_rep != MemoryRepresentation::Simd128()) goto no_change;

    if (auto maybe_combined = MaybeAlreadyCombined(&load)) {
      return maybe_combined.value();
    }

    if (auto maybe_candidate = analyzer_->GetDeinterleaveCandidate(&load)) {
      WasmShuffleAnalyzer::DeinterleaveLoadCandidate candidate =
          maybe_candidate.value();
      const LoadOp& left = candidate.left;
      const LoadOp& right = candidate.right;
#ifdef DEBUG
      DCHECK(!MaybeAlreadyCombined(&left));
      DCHECK(!MaybeAlreadyCombined(&right));
      CHECK_EQ(left.kind, right.kind);
      // The 'left' load of the candidate is the one shuffling the
      // even-numbered elements, which includes zero. So, the left load
      // accesses the lowest address.
      CHECK_LT(left.offset, right.offset);
#endif  // DEBUG

      V<WordPtr> base = __ MapToNewGraph(load.base());
      V<WordPtr> index;
      int offset = left.offset;
      if (load.index().has_value()) {
        index = __ MapToNewGraph(load.index().value());
        if (offset != 0) {
          index = __ WordPtrAdd(index, offset);
        }
      } else {
        index = __ IntPtrConstant(offset);
      }

      OpIndex og_index = __ Simd128LoadPairDeinterleave(base, index, load.kind,
                                                        candidate.kind);
      AddCombinedLoad(left, og_index);
      AddCombinedLoad(right, og_index);

      AddDeinterleavedShuffle(candidate.even_shfop, og_index, 0);
      AddDeinterleavedShuffle(candidate.odd_shfop, og_index, 1);
      return og_index;
    }
#endif  // V8_TARGET_ARCH_ARM64
    goto no_change;
  }

  OpIndex REDUCE_INPUT_GRAPH(Simd128Shuffle)(OpIndex ig_index,
                                             const Simd128ShuffleOp& shuffle) {
    LABEL_BLOCK(no_change) {
      return Next::ReduceInputGraphSimd128Shuffle(ig_index, shuffle);
    }
    if (ShouldSkipOptimizationStep()) goto no_change;

    if (shuffle.kind != Simd128ShuffleOp::Kind::kI8x16) goto no_change;

    auto og_left = __ MapToNewGraph(shuffle.left());
    auto og_right = __ MapToNewGraph(shuffle.right());
#if V8_TARGET_ARCH_ARM64
    if (auto maybe_deinterleaved_load = IsDeinterleaveLoadShuffle(&shuffle)) {
      DCHECK(v8_flags.wasm_deinterleave_loads);
      const auto* deinterleaved_load = maybe_deinterleaved_load.value();
      return __ Projection(deinterleaved_load->og_index,
                           deinterleaved_load->result_index,
                           RegisterRepresentation::Simd128());
    }
#endif  // V8_TARGET_ARCH_ARM64

    std::array<uint8_t, kSimd128Size> shuffle_bytes = {0};
    std::copy(shuffle.shuffle.begin(), shuffle.shuffle.end(),
              shuffle_bytes.begin());
    DemandedBytes demanded_bytes = analyzer_->GetDemandedBytes(&shuffle);
    bool emit_new_shuffle = !demanded_bytes.IsAll();

    // For the shuffles that have shifted shuffles as operands, we need to
    // update the shuffle to read from the LSBs.
    for (const auto& shuffle_window : analyzer_->shuffles_to_read_shifted()) {
      if (shuffle_window.shuffle() == &shuffle) {
        // Update the shuffle bytes to read the shifted input.
        shuffle_window.ReadShifted(shuffle_bytes);
        emit_new_shuffle = true;
      }
    }

    // For 'shifted' shuffles, the ones that are operands to other shuffles,
    // we move the demanded elements into the LSBs. This must happen after
    // updating reads from shifted inputs, because a shuffle can itself be both
    // the output shuffle of an inner shuffle-of-shuffle reduction and the input
    // shuffle of an outer one.
    for (const auto& shuffle_window : analyzer_->shuffles_to_shift()) {
      if (shuffle_window.shuffle() == &shuffle) {
        shuffle_window.Shift(shuffle_bytes);
        emit_new_shuffle = true;
      }
    }

    if (emit_new_shuffle) {
#if V8_TARGET_ARCH_ARM64
      OptionalV<Simd128> decomposed = TryDecomposeDeinterleave(
          og_left, og_right, demanded_bytes.GetShuffleKind(), shuffle_bytes);
      if (decomposed.has_value()) return decomposed.value();
#endif  // V8_TARGET_ARCH_ARM64
      return __ Simd128Shuffle(og_left, og_right,
                               demanded_bytes.GetShuffleKind(),
                               shuffle_bytes.data());
    }

    goto no_change;
  }
};

}  // namespace v8::internal::compiler::turboshaft

#include "src/compiler/turboshaft/undef-assembler-macros.inc"

#endif  // V8_COMPILER_TURBOSHAFT_WASM_SHUFFLE_REDUCER_H_
