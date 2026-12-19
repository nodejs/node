// Copyright 2026 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/wasm/local-liveness.h"

#include <algorithm>
#include <limits>
#include <string_view>

#include "src/base/strong-alias.h"
#include "src/wasm/function-body-decoder-impl.h"
#include "src/wasm/wasm-opcodes-inl.h"
#include "src/zone/zone-containers.h"

namespace v8::internal::wasm {

namespace {

using NoValidationDecoder = WasmDecoder<Decoder::NoValidationTag>;

// Compile-time exhaustiveness guard over every opcode category that can contain
// control flow, local accesses, calls, or catchable throws
// (`FOREACH_CONTROL_OPCODE`, `FOREACH_MISC_OPCODE`, `FOREACH_WASMFX_OPCODE`).
// Adding an opcode to any of those macros without classifying it here fails to
// compile under `-Werror=switch`, preventing silent soundness drift in
// `LocalLivenessBuilder::ScanBytecode`.
enum class CheckedLivenessOpcode : uint8_t {
#define ENUM_ENTRY(name, opcode, ...) k##name = opcode,
  FOREACH_CONTROL_OPCODE(ENUM_ENTRY) FOREACH_MISC_OPCODE(ENUM_ENTRY)
      FOREACH_WASMFX_OPCODE(ENUM_ENTRY)
#undef ENUM_ENTRY
};

constexpr bool VerifyLivenessOpcodeClassified(CheckedLivenessOpcode op) {
  switch (op) {
    // Handled in `LocalLivenessBuilder::ScanBytecode`:
    case CheckedLivenessOpcode::kLocalGet:
    case CheckedLivenessOpcode::kLocalSet:
    case CheckedLivenessOpcode::kLocalTee:
    case CheckedLivenessOpcode::kBlock:
    case CheckedLivenessOpcode::kLoop:
    case CheckedLivenessOpcode::kIf:
    case CheckedLivenessOpcode::kElse:
    case CheckedLivenessOpcode::kTryTable:
    case CheckedLivenessOpcode::kTry:
    case CheckedLivenessOpcode::kCatch:
    case CheckedLivenessOpcode::kCatchAll:
    case CheckedLivenessOpcode::kDelegate:
    case CheckedLivenessOpcode::kEnd:
    case CheckedLivenessOpcode::kBr:
    case CheckedLivenessOpcode::kBrTable:
    case CheckedLivenessOpcode::kReturn:
    case CheckedLivenessOpcode::kReturnCall:
    case CheckedLivenessOpcode::kReturnCallIndirect:
    case CheckedLivenessOpcode::kReturnCallRef:
    case CheckedLivenessOpcode::kUnreachable:
    case CheckedLivenessOpcode::kThrow:
    case CheckedLivenessOpcode::kThrowRef:
    case CheckedLivenessOpcode::kRethrow:
    case CheckedLivenessOpcode::kBrIf:
    case CheckedLivenessOpcode::kBrOnNull:
    case CheckedLivenessOpcode::kBrOnNonNull:
    case CheckedLivenessOpcode::kCallFunction:
    case CheckedLivenessOpcode::kCallIndirect:
    case CheckedLivenessOpcode::kCallRef:
    case CheckedLivenessOpcode::kSuspend:
    case CheckedLivenessOpcode::kSwitch:
    case CheckedLivenessOpcode::kResume:
    case CheckedLivenessOpcode::kResumeThrow:
    case CheckedLivenessOpcode::kResumeThrowRef:
    // Explicitly no control-flow, local-variable, or catchable-throw effect:
    case CheckedLivenessOpcode::kNop:
    case CheckedLivenessOpcode::kNopForTestingUnsupportedInLiftoff:
    case CheckedLivenessOpcode::kDrop:
    case CheckedLivenessOpcode::kSelect:
    case CheckedLivenessOpcode::kSelectWithType:
    case CheckedLivenessOpcode::kGlobalGet:
    case CheckedLivenessOpcode::kGlobalSet:
    case CheckedLivenessOpcode::kTableGet:
    case CheckedLivenessOpcode::kTableSet:
    case CheckedLivenessOpcode::kI32Const:
    case CheckedLivenessOpcode::kI64Const:
    case CheckedLivenessOpcode::kF32Const:
    case CheckedLivenessOpcode::kF64Const:
    case CheckedLivenessOpcode::kRefNull:
    case CheckedLivenessOpcode::kRefIsNull:
    case CheckedLivenessOpcode::kRefFunc:
    case CheckedLivenessOpcode::kRefAsNonNull:
    case CheckedLivenessOpcode::kRefEq:
    case CheckedLivenessOpcode::kContNew:
    case CheckedLivenessOpcode::kContBind:
      return true;
  }
}

#define CHECK_LIVENESS_OPCODE(name, ...) \
  static_assert(VerifyLivenessOpcodeClassified(CheckedLivenessOpcode::k##name));
FOREACH_CONTROL_OPCODE(CHECK_LIVENESS_OPCODE)
FOREACH_MISC_OPCODE(CHECK_LIVENESS_OPCODE)
FOREACH_WASMFX_OPCODE(CHECK_LIVENESS_OPCODE)
#undef CHECK_LIVENESS_OPCODE

// Guard over ALL opcodes in `FOREACH_OPCODE` (including GC and any future
// `FOREACH_<PROPOSAL>_OPCODE` category) so newly added control-flow, branch,
// call, throw, local, or WasmFX opcodes cannot silently fall through
// `ScanBytecode`.
constexpr bool NeedsLivenessHandling(std::string_view wat_name) {
  return wat_name == "br" || wat_name.starts_with("br_") ||
         wat_name.starts_with("call") || wat_name.starts_with("return") ||
         wat_name.starts_with("throw") || wat_name.starts_with("rethrow") ||
         wat_name.starts_with("try") || wat_name.starts_with("catch") ||
         wat_name.starts_with("delegate") || wat_name.starts_with("local.") ||
         wat_name.starts_with("loop") || wat_name.starts_with("block") ||
         wat_name.starts_with("if") || wat_name.starts_with("else") ||
         wat_name.starts_with("end") || wat_name.starts_with("resume") ||
         wat_name.starts_with("suspend") || wat_name.starts_with("switch") ||
         wat_name == "unreachable";
}

constexpr bool IsHandledLivenessOpcode(WasmOpcode op) {
  switch (op) {
    case kExprLocalGet:
    case kExprLocalSet:
    case kExprLocalTee:
    case kExprBlock:
    case kExprLoop:
    case kExprIf:
    case kExprElse:
    case kExprTryTable:
    case kExprTry:
    case kExprCatch:
    case kExprCatchAll:
    case kExprDelegate:
    case kExprEnd:
    case kExprBr:
    case kExprBrTable:
    case kExprReturn:
    case kExprReturnCall:
    case kExprReturnCallIndirect:
    case kExprReturnCallRef:
    case kExprUnreachable:
    case kExprThrow:
    case kExprThrowRef:
    case kExprRethrow:
    case kExprBrIf:
    case kExprBrOnNull:
    case kExprBrOnNonNull:
    case kExprBrOnCast:
    case kExprBrOnCastFail:
    case kExprBrOnCastDescEq:
    case kExprBrOnCastDescEqFail:
    case kExprCallFunction:
    case kExprCallIndirect:
    case kExprCallRef:
    case kExprSuspend:
    case kExprSwitch:
    case kExprResume:
    case kExprResumeThrow:
    case kExprResumeThrowRef:
      return true;
    default:
      return false;
  }
}

#define CHECK_OPCODE_LIVENESS(name, opcode, sig, wat_name, ...)       \
  static_assert(!NeedsLivenessHandling(wat_name) ||                   \
                    IsHandledLivenessOpcode(kExpr##name),             \
                "Opcode with control/local/call/throw/WasmFX effect " \
                "must be handled in LocalLivenessBuilder::ScanBytecode");
FOREACH_OPCODE(CHECK_OPCODE_LIVENESS)
#undef CHECK_OPCODE_LIVENESS

using BlockId = base::StrongAlias<struct BlockIdTag, uint32_t>;
using EdgeId = base::StrongAlias<struct EdgeIdTag, uint32_t>;
using BindPos = base::StrongAlias<struct BindPosTag, uint32_t>;

class LocalLivenessBuilder {
 public:
  LocalLivenessBuilder(Zone* result_zone, Zone* scratch_zone,
                       base::Vector<const uint8_t> code, uint32_t num_locals)
      : result_zone_(result_zone),
        scratch_zone_(scratch_zone),
        code_(code),
        num_locals_(num_locals),
        words_per_block_(((num_locals - 1) / 64) + 1),
        max_blocks_(LocalLiveness::kMaxBitsetWords / words_per_block_),
        blocks_(scratch_zone),
        edges_(scratch_zone),
        bind_order_(scratch_zone),
        use_(scratch_zone),
        def_(scratch_zone),
        call_sites_(scratch_zone),
        control_stack_(scratch_zone) {}

  LocalLiveness* Build() {
    if (max_blocks_ < 2) return nullptr;

    // Allocate function exit block and entry block.
    BlockId exit_block = AllocateBlock();
    BlockId entry_block = AllocateBlock();
    if (aborted_) return nullptr;
    BindBlock(entry_block);
    current_block_ = entry_block;

    ControlEntry root;
    root.kind = ControlKind::kFunction;
    root.branch_target = exit_block;
    root.parent_reachable = true;
    control_stack_.push_back(root);

    ScanBytecode();
    if (aborted_ || call_sites_.empty()) return nullptr;

    return SolveAndExtract();
  }

 private:
  static constexpr BlockId kNoBlock{std::numeric_limits<uint32_t>::max()};
  static constexpr EdgeId kNoEdge{std::numeric_limits<uint32_t>::max()};
  static constexpr BindPos kUnbound{std::numeric_limits<uint32_t>::max()};

  struct Block {
    EdgeId first_edge = kNoEdge;
    // Most recent predecessor block that added an edge to this block (also
    // serves as `has_predecessor` via `last_pred != kNoBlock`).
    BlockId last_pred = kNoBlock;
    // Position in `bind_order_`, or `kUnbound` until `BindBlock` binds it.
    BindPos bind_pos = kUnbound;
  };

  struct Edge {
    BlockId target;
    EdgeId next;
  };

  struct CallSite {
    uint32_t offset;
    BlockId block;
  };

  enum class ControlKind : uint8_t {
    kFunction,
    kBlock,
    kLoop,
    kIf,
    kTryTable,
  };

  struct ControlEntry {
    // Branch target: loop header for kLoop, merge/exit block for all others.
    BlockId branch_target = kNoBlock;
    // For kIf: predecessor block before entering `if`, used to link directly to
    // a lazily allocated `else_block` (on `kExprElse`) or to `branch_target`
    // (on `kExprEnd` when there is no `else`), avoiding empty passthrough
    // blocks for `if`-without-`else`.
    BlockId if_entry_block = kNoBlock;
    // For kTryTable: exception handler dispatch block.
    BlockId handler_block = kNoBlock;
    // For kTryTable: enclosing active handler at entry.
    BlockId previous_handler = kNoBlock;
    ControlKind kind = ControlKind::kBlock;
    bool has_else = false;
    bool parent_reachable = false;
  };

  BlockId AllocateBlock() {
    // Can already be set when a caller performs back-to-back AllocateBlock()
    // calls (e.g. `kExprIf` allocating merge and then-block) without checking
    // `aborted_` in between.
    if (aborted_) return kNoBlock;
    // Enforce the bitset memory budget (`kMaxBitsetWords` words per array).
    if (blocks_.size() >= max_blocks_) {
      aborted_ = true;
      return kNoBlock;
    }
    BlockId id{static_cast<uint32_t>(blocks_.size())};
    blocks_.emplace_back();
    use_.resize(use_.size() + words_per_block_, 0);
    def_.resize(def_.size() + words_per_block_, 0);
    return id;
  }

  void BindBlock(BlockId block) {
    if (aborted_) return;
    DCHECK_NE(block, kNoBlock);
    DCHECK_EQ(blocks_[block.value()].bind_pos, kUnbound);
    blocks_[block.value()].bind_pos =
        BindPos{static_cast<uint32_t>(bind_order_.size())};
    bind_order_.push_back(block);
  }

  void AddEdge(BlockId from, BlockId to) {
    if (aborted_) return;
    DCHECK_NE(from, kNoBlock);
    DCHECK_NE(to, kNoBlock);
    // All multi-edge opcodes (br_table, try_table, resume*) emit outgoing edges
    // from `from` contiguously, so `last_pred` gives O(1) deduplication even
    // for alternating repeated targets.
    if (blocks_[to.value()].last_pred == from) return;
    if (edges_.size() >= LocalLiveness::kMaxEdges) {
      aborted_ = true;
      return;
    }
    blocks_[to.value()].last_pred = from;
    edges_.push_back({to, blocks_[from.value()].first_edge});
    blocks_[from.value()].first_edge =
        EdgeId{static_cast<uint32_t>(edges_.size() - 1)};
  }

  bool HasPredecessor(BlockId block) const {
    return blocks_[block.value()].last_pred != kNoBlock;
  }

  BlockId BranchTarget(uint32_t depth) const {
    DCHECK_LT(depth, control_stack_.size());
    return control_stack_[control_stack_.size() - 1 - depth].branch_target;
  }

  void AddUse(BlockId block, uint32_t local) {
    DCHECK_LT(local, num_locals_);
    size_t idx =
        static_cast<size_t>(block.value()) * words_per_block_ + (local / 64);
    uint64_t mask = uint64_t{1} << (local % 64);
    if ((def_[idx] & mask) == 0) {
      use_[idx] |= mask;
    }
  }

  void AddDef(BlockId block, uint32_t local) {
    DCHECK_LT(local, num_locals_);
    size_t idx =
        static_cast<size_t>(block.value()) * words_per_block_ + (local / 64);
    uint64_t mask = uint64_t{1} << (local % 64);
    def_[idx] |= mask;
  }

  void SplitFallthrough() {
    BlockId next = AllocateBlock();
    BindBlock(next);
    AddEdge(current_block_, next);
    current_block_ = next;
  }

  void FinishMergeBlock(BlockId merge_block) {
    if (aborted_) return;
    if (current_block_ != kNoBlock) {
      if (!HasPredecessor(merge_block)) {
        // No branches targeted `merge_block`; continue directly in
        // `current_block_` to avoid creating an unnecessary empty block.
        return;
      }
      AddEdge(current_block_, merge_block);
      BindBlock(merge_block);
      current_block_ = merge_block;
    } else if (HasPredecessor(merge_block)) {
      BindBlock(merge_block);
      current_block_ = merge_block;
    }
  }

  void ScanBytecode() {
    WasmDetectedFeatures unused_detected_features;
    constexpr FixedSizeSignature<ValueType, 0, 0> kNoSig;
    NoValidationDecoder decoder(nullptr, nullptr, WasmEnabledFeatures::All(),
                                &unused_detected_features, &kNoSig,
                                code_.begin(), code_.end());

    const uint8_t* pc = code_.begin();
    while (pc < code_.end() && !aborted_ && !control_stack_.empty()) {
      WasmOpcode opcode = static_cast<WasmOpcode>(*pc);
      // Opcodes that can conveniently do so update {length} directly; all
      // others fall back to a generic {OpcodeLength()} call at the end.
      uint32_t length = 0;

      switch (opcode) {
        case kExprLocalGet: {
          if (current_block_ != kNoBlock) {
            IndexImmediate imm(&decoder, pc + 1, "local index",
                               Decoder::kNoValidation);
            AddUse(current_block_, imm.index);
            length = 1 + imm.length;
          }
          break;
        }
        case kExprLocalSet:
        case kExprLocalTee: {
          if (current_block_ != kNoBlock) {
            IndexImmediate imm(&decoder, pc + 1, "local index",
                               Decoder::kNoValidation);
            AddDef(current_block_, imm.index);
            length = 1 + imm.length;
          }
          break;
        }

        case kExprBlock: {
          ControlEntry entry;
          entry.kind = ControlKind::kBlock;
          if (current_block_ != kNoBlock) {
            entry.branch_target = AllocateBlock();
            entry.parent_reachable = true;
          }
          control_stack_.push_back(entry);
          break;
        }
        case kExprLoop: {
          ControlEntry entry;
          entry.kind = ControlKind::kLoop;
          if (current_block_ != kNoBlock) {
            has_loops_ = true;
            BlockId header = AllocateBlock();
            BindBlock(header);
            AddEdge(current_block_, header);
            current_block_ = header;
            entry.branch_target = header;
            entry.parent_reachable = true;
          }
          control_stack_.push_back(entry);
          break;
        }
        case kExprIf: {
          ControlEntry entry;
          entry.kind = ControlKind::kIf;
          if (current_block_ != kNoBlock) {
            BlockId merge = AllocateBlock();
            BlockId then_block = AllocateBlock();
            BindBlock(then_block);
            AddEdge(current_block_, then_block);
            entry.branch_target = merge;
            entry.if_entry_block = current_block_;
            entry.parent_reachable = true;
            current_block_ = then_block;
          }
          control_stack_.push_back(entry);
          break;
        }
        case kExprElse: {
          DCHECK(!control_stack_.empty());
          ControlEntry& c = control_stack_.back();
          DCHECK_EQ(c.kind, ControlKind::kIf);
          if (c.parent_reachable) {
            if (current_block_ != kNoBlock) {
              AddEdge(current_block_, c.branch_target);
            }
            BlockId else_block = AllocateBlock();
            BindBlock(else_block);
            AddEdge(c.if_entry_block, else_block);
            current_block_ = else_block;
            c.has_else = true;
          }
          length = 1;
          break;
        }

        case kExprTryTable: {
          BlockTypeImmediate block_imm(WasmEnabledFeatures::All(),
                                       &unused_detected_features, &decoder,
                                       pc + 1, Decoder::kNoValidation);
          TryTableImmediate try_table_imm(&decoder, pc + 1 + block_imm.length,
                                          Decoder::kNoValidation);
          TryTableIterator<Decoder::NoValidationTag> iterator(&decoder,
                                                              try_table_imm);
          ControlEntry entry;
          entry.kind = ControlKind::kTryTable;
          BlockId handler = kNoBlock;
          bool has_catch_all = false;
          if (current_block_ != kNoBlock) {
            entry.branch_target = AllocateBlock();
            entry.previous_handler = current_handler_;
            entry.parent_reachable = true;
            if (try_table_imm.table_count > 0) {
              handler = AllocateBlock();
            }
          }
          while (iterator.has_next() && !aborted_) {
            CatchCase catch_case = iterator.next();
            if (handler != kNoBlock) {
              // Catch depths in try_table refer to blocks enclosing the
              // try_table, matching control_stack_ before pushing `entry`.
              AddEdge(handler, BranchTarget(catch_case.br_imm.depth));
              if (catch_case.kind == kCatchAll ||
                  catch_case.kind == kCatchAllRef) {
                has_catch_all = true;
              }
            }
          }
          if (aborted_) return;
          if (handler != kNoBlock) {
            if (!has_catch_all && current_handler_ != kNoBlock) {
              AddEdge(handler, current_handler_);
            }
            entry.handler_block = handler;
            current_handler_ = handler;
          }
          control_stack_.push_back(entry);
          length = 1 + block_imm.length + iterator.length();
          break;
        }

        case kExprTry:
        case kExprCatch:
        case kExprCatchAll:
        case kExprDelegate:
        case kExprRethrow: {
          // Legacy exception handling is deprecated; bail out conservatively
          // (treating all locals as live) rather than modeling try/delegate.
          aborted_ = true;
          return;
        }

        case kExprEnd: {
          DCHECK(!control_stack_.empty());
          ControlEntry c = control_stack_.back();
          control_stack_.pop_back();
          if (c.parent_reachable) {
            switch (c.kind) {
              case ControlKind::kFunction:
                if (current_block_ != kNoBlock) {
                  AddEdge(current_block_, c.branch_target);
                }
                BindBlock(c.branch_target);
                current_block_ = kNoBlock;
                break;
              case ControlKind::kLoop:
                // Fallthrough continues in `current_block_`.
                break;
              case ControlKind::kIf:
                if (!c.has_else) {
                  AddEdge(c.if_entry_block, c.branch_target);
                }
                FinishMergeBlock(c.branch_target);
                break;
              case ControlKind::kBlock:
                FinishMergeBlock(c.branch_target);
                break;
              case ControlKind::kTryTable:
                if (c.handler_block != kNoBlock) {
                  current_handler_ = c.previous_handler;
                  BindBlock(c.handler_block);
                }
                FinishMergeBlock(c.branch_target);
                break;
            }
          }
          length = 1;
          break;
        }

        // Unconditional transfers.
        case kExprBr: {
          BranchDepthImmediate imm(&decoder, pc + 1, Decoder::kNoValidation);
          if (current_block_ != kNoBlock) {
            AddEdge(current_block_, BranchTarget(imm.depth));
            current_block_ = kNoBlock;
          }
          length = 1 + imm.length;
          break;
        }
        case kExprBrTable: {
          BranchTableImmediate imm(&decoder, pc + 1, Decoder::kNoValidation);
          BranchTableIterator<Decoder::NoValidationTag> iterator(&decoder, imm);
          while (iterator.has_next() && !aborted_) {
            uint32_t depth = iterator.next();
            if (current_block_ != kNoBlock) {
              AddEdge(current_block_, BranchTarget(depth));
            }
          }
          if (aborted_) return;
          current_block_ = kNoBlock;
          length = 1 + iterator.length();
          break;
        }
        case kExprReturn:
        case kExprReturnCall:
        case kExprReturnCallIndirect:
        case kExprReturnCallRef:
        case kExprUnreachable: {
          current_block_ = kNoBlock;
          break;
        }
        case kExprThrow:
        case kExprThrowRef: {
          if (current_block_ != kNoBlock) {
            if (current_handler_ != kNoBlock) {
              AddEdge(current_block_, current_handler_);
            }
            current_block_ = kNoBlock;
          }
          break;
        }

        // Conditional branches.
        case kExprBrIf:
        case kExprBrOnNull:
        case kExprBrOnNonNull: {
          BranchDepthImmediate imm(&decoder, pc + 1, Decoder::kNoValidation);
          if (current_block_ != kNoBlock) {
            AddEdge(current_block_, BranchTarget(imm.depth));
            SplitFallthrough();
          }
          length = 1 + imm.length;
          break;
        }
        case kGCPrefix: {
          auto [prefixed, prefix_len] =
              decoder.read_prefixed_opcode<Decoder::NoValidationTag>(pc);
          if (current_block_ != kNoBlock &&
              (prefixed == kExprBrOnCast || prefixed == kExprBrOnCastFail ||
               prefixed == kExprBrOnCastDescEq ||
               prefixed == kExprBrOnCastDescEqFail)) {
            BrOnCastImmediate flags_imm(&decoder, pc + prefix_len,
                                        Decoder::kNoValidation);
            BranchDepthImmediate branch(&decoder,
                                        pc + prefix_len + flags_imm.length,
                                        Decoder::kNoValidation);
            AddEdge(current_block_, BranchTarget(branch.depth));
            SplitFallthrough();
          }
          break;
        }

        // Call sites (query points for CreateFrameState).
        case kExprCallFunction:
        case kExprCallIndirect:
        case kExprCallRef: {
          if (current_block_ != kNoBlock) {
            call_sites_.push_back(
                {static_cast<uint32_t>(pc - code_.begin()), current_block_});
            if (current_handler_ != kNoBlock) {
              AddEdge(current_block_, current_handler_);
            }
            SplitFallthrough();
          }
          break;
        }

        // Stack switching (WasmFX) throwing and handler-branching opcodes.
        case kExprSuspend:
        case kExprSwitch: {
          if (current_block_ != kNoBlock && current_handler_ != kNoBlock) {
            AddEdge(current_block_, current_handler_);
            SplitFallthrough();
          }
          break;
        }
        case kExprResume:
        case kExprResumeThrow:
        case kExprResumeThrowRef: {
          ContIndexImmediate cont_imm(&decoder, pc + 1, Decoder::kNoValidation);
          uint32_t offset = 1 + cont_imm.length;
          if (opcode == kExprResumeThrow) {
            TagIndexImmediate tag_imm(&decoder, pc + offset,
                                      Decoder::kNoValidation);
            offset += tag_imm.length;
          }
          EffectHandlerTableImmediate handler_table(&decoder, pc + offset,
                                                    Decoder::kNoValidation);
          EffectHandlerTableIterator<Decoder::NoValidationTag> iterator(
              &decoder, handler_table);
          bool has_branch = false;
          while (iterator.has_next() && !aborted_) {
            HandlerCase handler_case = iterator.next();
            if (current_block_ != kNoBlock && handler_case.kind == kOnSuspend) {
              AddEdge(current_block_,
                      BranchTarget(handler_case.maybe_depth.br.depth));
              has_branch = true;
            }
          }
          if (aborted_) return;
          if (current_block_ != kNoBlock &&
              (has_branch || current_handler_ != kNoBlock)) {
            if (current_handler_ != kNoBlock) {
              AddEdge(current_block_, current_handler_);
            }
            SplitFallthrough();
          }
          length = offset + iterator.length();
          break;
        }

        default:
          break;
      }

      if (length == 0) {
        length = NoValidationDecoder::OpcodeLength(&decoder, pc);
      }
      pc += length;
    }
  }

  LocalLiveness* SolveAndExtract() {
    const size_t num_blocks = blocks_.size();
    const uint32_t words = words_per_block_;

    SmallZoneVector<uint64_t, 16> live_in(scratch_zone_);
    live_in.resize(num_blocks * words, 0);
    SmallZoneVector<uint64_t, 4> scratch_out(scratch_zone_);
    scratch_out.resize(words, 0);

    auto union_successor_live_in = [&](BlockId block, uint64_t* dst) -> size_t {
      size_t edges_visited = 0;
      for (EdgeId e = blocks_[block.value()].first_edge; e != kNoEdge;
           e = edges_[e.value()].next) {
        BlockId succ = edges_[e.value()].target;
        const uint64_t* succ_in =
            &live_in[static_cast<size_t>(succ.value()) * words];
        for (uint32_t w = 0; w < words; ++w) {
          dst[w] |= succ_in[w];
        }
        ++edges_visited;
      }
      return edges_visited;
    };

    enum class UpdateResult { kUnchanged, kChanged, kAborted };
    size_t work = 0;
    auto update_block = [&](BlockId block) -> UpdateResult {
      std::fill(scratch_out.begin(), scratch_out.end(), 0);
      size_t out_edges = union_successor_live_in(block, scratch_out.data());
      work += (out_edges + 1) * words;
      if (work > LocalLiveness::kMaxSolverWork) return UpdateResult::kAborted;
      const size_t base = static_cast<size_t>(block.value()) * words;
      uint64_t* block_in = &live_in[base];
      const uint64_t* block_use = &use_[base];
      const uint64_t* block_def = &def_[base];
      bool changed = false;
      for (uint32_t w = 0; w < words; ++w) {
        uint64_t next = block_use[w] | (scratch_out[w] & ~block_def[w]);
        if (next != block_in[w]) {
          block_in[w] = next;
          changed = true;
        }
      }
      return changed ? UpdateResult::kChanged : UpdateResult::kUnchanged;
    };

    if (!has_loops_) {
      // Single backward sweep over `bind_order_` for acyclic CFGs. Verify in
      // release builds too that every successor was already processed
      // (`bind_pos != kUnbound && bind_pos > idx`) and bail out (`return
      // nullptr`, treating all locals as live) if not (catches unbound
      // successors, self-loops, and backward edges).
      for (size_t idx = bind_order_.size(); idx-- > 0;) {
        BlockId block = bind_order_[idx];
        for (EdgeId e = blocks_[block.value()].first_edge; e != kNoEdge;
             e = edges_[e.value()].next) {
          BlockId succ = edges_[e.value()].target;
          BindPos succ_pos = blocks_[succ.value()].bind_pos;
          DCHECK(succ_pos != kUnbound && succ_pos.value() > idx);
          if (V8_UNLIKELY(succ_pos == kUnbound || succ_pos.value() <= idx)) {
            return nullptr;
          }
        }
        if (update_block(block) == UpdateResult::kAborted) return nullptr;
      }
    } else {
      // Build reverse predecessor edges over bound blocks so iterative
      // propagation across loop backedges uses a priority worklist (max-heap on
      // `bind_pos`) rather than rescanning every block on every pass.
      SmallZoneVector<EdgeId, 16> first_pred(scratch_zone_);
      first_pred.resize(num_blocks, kNoEdge);
      SmallZoneVector<Edge, 32> pred_edges(scratch_zone_);
      pred_edges.reserve(edges_.size());
      for (BlockId block : bind_order_) {
        for (EdgeId e = blocks_[block.value()].first_edge; e != kNoEdge;
             e = edges_[e.value()].next) {
          BlockId succ = edges_[e.value()].target;
          DCHECK_NE(blocks_[succ.value()].bind_pos, kUnbound);
          if (V8_UNLIKELY(blocks_[succ.value()].bind_pos == kUnbound)) {
            return nullptr;
          }
          pred_edges.push_back({block, first_pred[succ.value()]});
          first_pred[succ.value()] =
              EdgeId{static_cast<uint32_t>(pred_edges.size() - 1)};
        }
      }

      // Max-heap of `BindPos` indices: popping the highest `bind_pos` ensures
      // all forward successors (e.g. both arms of sequential if/else diamonds
      // inside a loop) are processed before their predecessor, avoiding O(m^2)
      // cascading updates while preserving O(k) convergence on nested loops.
      SmallZoneVector<BindPos, 16> worklist(scratch_zone_);
      SmallZoneVector<bool, 16> in_worklist(scratch_zone_);
      in_worklist.resize(num_blocks, false);

      // Initial backward pass in reverse bind_order_. Only predecessors with
      // bind_pos >= idx (already visited in this pass, i.e., loop backedges)
      // need to be queued onto the worklist when live_in[block] changes.
      for (size_t idx = bind_order_.size(); idx-- > 0;) {
        BlockId block = bind_order_[idx];
        UpdateResult res = update_block(block);
        if (res == UpdateResult::kAborted) return nullptr;
        if (res == UpdateResult::kChanged) {
          for (EdgeId pe = first_pred[block.value()]; pe != kNoEdge;
               pe = pred_edges[pe.value()].next) {
            BlockId pred = pred_edges[pe.value()].target;
            BindPos pred_pos = blocks_[pred.value()].bind_pos;
            if (pred_pos.value() >= idx && !in_worklist[pred.value()]) {
              in_worklist[pred.value()] = true;
              worklist.push_back(pred_pos);
            }
          }
        }
      }

      std::make_heap(worklist.begin(), worklist.end());

      // Propagate backedge updates to fixed point, bounded by kMaxSolverWork.
      while (!worklist.empty()) {
        std::pop_heap(worklist.begin(), worklist.end());
        BlockId block = bind_order_[worklist.back().value()];
        worklist.pop_back();
        in_worklist[block.value()] = false;
        UpdateResult res = update_block(block);
        if (res == UpdateResult::kAborted) return nullptr;
        if (res == UpdateResult::kChanged) {
          for (EdgeId pe = first_pred[block.value()]; pe != kNoEdge;
               pe = pred_edges[pe.value()].next) {
            BlockId pred = pred_edges[pe.value()].target;
            if (!in_worklist[pred.value()]) {
              in_worklist[pred.value()] = true;
              worklist.push_back(blocks_[pred.value()].bind_pos);
              std::push_heap(worklist.begin(), worklist.end());
            }
          }
        }
      }
    }

    base::Vector<uint32_t> call_offsets =
        result_zone_->AllocateVector<uint32_t>(call_sites_.size());
    base::Vector<uint64_t> call_live_out =
        result_zone_->AllocateVector<uint64_t>(call_sites_.size() * words);
    std::fill(call_live_out.begin(), call_live_out.end(), 0);

    for (size_t i = 0; i < call_sites_.size(); ++i) {
      call_offsets[i] = call_sites_[i].offset;
      union_successor_live_in(call_sites_[i].block, &call_live_out[i * words]);
    }

    return result_zone_->New<LocalLiveness>(code_.begin(), num_locals_, words,
                                            call_offsets, call_live_out);
  }

  Zone* result_zone_;
  Zone* scratch_zone_;
  base::Vector<const uint8_t> code_;
  uint32_t num_locals_;
  uint32_t words_per_block_;
  size_t max_blocks_;

  SmallZoneVector<Block, 16> blocks_;
  SmallZoneVector<Edge, 32> edges_;
  SmallZoneVector<BlockId, 16> bind_order_;
  SmallZoneVector<uint64_t, 16> use_;
  SmallZoneVector<uint64_t, 16> def_;
  SmallZoneVector<CallSite, 8> call_sites_;
  SmallZoneVector<ControlEntry, 16> control_stack_;

  BlockId current_block_ = kNoBlock;
  BlockId current_handler_ = kNoBlock;
  bool has_loops_ = false;
  bool aborted_ = false;
};

}  // namespace

// static
LocalLiveness* LocalLiveness::Compute(Zone* zone,
                                      base::Vector<const uint8_t> code,
                                      uint32_t num_locals) {
  if (num_locals == 0 || code.empty()) return nullptr;
  Zone scratch_zone(zone->allocator(), ZONE_NAME);
  LocalLivenessBuilder builder(zone, &scratch_zone, code, num_locals);
  return builder.Build();
}

base::Vector<const uint64_t> LocalLiveness::LiveLocalsAt(
    const uint8_t* pc) const {
  if (pc < code_start_ ||
      static_cast<size_t>(pc - code_start_) > call_offsets_.back()) {
    return {};
  }
  uint32_t offset = static_cast<uint32_t>(pc - code_start_);
  const uint32_t* it =
      std::lower_bound(call_offsets_.begin(), call_offsets_.end(), offset);
  if (it == call_offsets_.end() || *it != offset) return {};
  size_t index = static_cast<size_t>(it - call_offsets_.begin());
  return base::VectorOf(&call_live_out_[index * words_per_bitset_],
                        words_per_bitset_);
}

}  // namespace v8::internal::wasm
