// Copyright 2014 the V8 project authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/compiler/backend/move-optimizer.h"

#include <algorithm>

#if V8_TARGET_ARCH_ARM64
#include "src/codegen/macro-assembler.h"
#endif

namespace v8 {
namespace internal {
namespace compiler {

namespace {

struct MoveKey {
  InstructionOperand source;
  InstructionOperand destination;
  bool operator<(const MoveKey& other) const {
    if (this->source != other.source) {
      return this->source.Compare(other.source);
    }
    return this->destination.Compare(other.destination);
  }
  bool operator==(const MoveKey& other) const {
    return std::tie(this->source, this->destination) ==
           std::tie(other.source, other.destination);
  }
};

class OperandSet {
 public:
  explicit OperandSet(ZoneVector<InstructionOperand>* buffer) : set_(buffer) {
    buffer->clear();
  }

  void InsertOp(const InstructionOperand& op) { set_->push_back(op); }

  bool ContainsOpOrAlias(const InstructionOperand& op) const {
    for (const InstructionOperand& elem : *set_) {
      if (elem.InterferesWith(op)) return true;
    }
    return false;
  }

 private:
  ZoneVector<InstructionOperand>* set_;
};

int FindFirstNonEmptySlot(const Instruction* instr) {
  int i = Instruction::FIRST_GAP_POSITION;
  for (; i <= Instruction::LAST_GAP_POSITION; i++) {
    ParallelMove* moves = instr->parallel_moves()[i];
    if (moves == nullptr) continue;
    for (MoveOperands* move : *moves) {
      if (!move->IsRedundant()) return i;
      move->Eliminate();
    }
    moves->clear();  // Clear this redundant move.
  }
  return i;
}

}  // namespace

MoveOptimizer::MoveOptimizer(Zone* local_zone, InstructionSequence* code)
    : local_zone_(local_zone),
      code_(code),
      local_vector_(local_zone),
      operand_buffer1(local_zone),
      operand_buffer2(local_zone) {}

void MoveOptimizer::Run() {
  for (Instruction* instruction : code()->instructions()) {
    CompressGaps(instruction);
  }
  for (InstructionBlock* block : code()->instruction_blocks()) {
    CompressBlock(block);
  }
  for (InstructionBlock* block : code()->instruction_blocks()) {
    if (block->PredecessorCount() <= 1) continue;
    if (!block->IsDeferred()) {
      bool has_only_deferred = true;
      for (RpoNumber& pred_id : block->predecessors()) {
        if (!code()->InstructionBlockAt(pred_id)->IsDeferred()) {
          has_only_deferred = false;
          break;
        }
      }
      // This would pull down common moves. If the moves occur in deferred
      // blocks, and the closest common successor is not deferred, we lose the
      // optimization of just spilling/filling in deferred blocks, when the
      // current block is not deferred.
      if (has_only_deferred) continue;
    }
    OptimizeMerge(block);
  }
  for (Instruction* gap : code()->instructions()) {
    FinalizeMoves(gap);
  }
}

void MoveOptimizer::RemoveClobberedDestinations(Instruction* instruction) {
  if (instruction->IsCall()) return;
  ParallelMove* moves = instruction->parallel_moves()[0];
  if (moves == nullptr) return;

  DCHECK(instruction->parallel_moves()[1] == nullptr ||
         instruction->parallel_moves()[1]->empty());

  OperandSet outputs(&operand_buffer1);
  OperandSet inputs(&operand_buffer2);

  // Outputs and temps are treated together as potentially clobbering a
  // destination operand.
  for (size_t i = 0; i < instruction->OutputCount(); ++i) {
    outputs.InsertOp(*instruction->OutputAt(i));
  }
  for (size_t i = 0; i < instruction->TempCount(); ++i) {
    outputs.InsertOp(*instruction->TempAt(i));
  }

  // Input operands block elisions.
  for (size_t i = 0; i < instruction->InputCount(); ++i) {
    inputs.InsertOp(*instruction->InputAt(i));
  }

  // Elide moves made redundant by the instruction.
  for (MoveOperands* move : *moves) {
    if (outputs.ContainsOpOrAlias(move->destination()) &&
        !inputs.ContainsOpOrAlias(move->destination())) {
      move->Eliminate();
    }
  }

  // The ret instruction makes any assignment before it unnecessary, except for
  // the one for its input.
  if (instruction->IsRet() || instruction->IsTailCall()) {
    for (MoveOperands* move : *moves) {
      if (!inputs.ContainsOpOrAlias(move->destination())) {
        move->Eliminate();
      }
    }
  }
}

void MoveOptimizer::MigrateMoves(Instruction* to, Instruction* from) {
  if (from->IsCall()) return;

  ParallelMove* from_moves = from->parallel_moves()[0];
  if (from_moves == nullptr || from_moves->empty()) return;

  OperandSet dst_cant_be(&operand_buffer1);
  OperandSet src_cant_be(&operand_buffer2);

  // If an operand is an input to the instruction, we cannot move assignments
  // where it appears on the LHS.
  for (size_t i = 0; i < from->InputCount(); ++i) {
    dst_cant_be.InsertOp(*from->InputAt(i));
  }
  // If an operand is output to the instruction, we cannot move assignments
  // where it appears on the RHS, because we would lose its value before the
  // instruction.
  // Same for temp operands.
  // The output can't appear on the LHS because we performed
  // RemoveClobberedDestinations for the "from" instruction.
  for (size_t i = 0; i < from->OutputCount(); ++i) {
    src_cant_be.InsertOp(*from->OutputAt(i));
  }
  for (size_t i = 0; i < from->TempCount(); ++i) {
    src_cant_be.InsertOp(*from->TempAt(i));
  }
  for (MoveOperands* move : *from_moves) {
    if (move->IsRedundant()) continue;
    // Assume dest has a value "V". If we have a "dest = y" move, then we can't
    // move "z = dest", because z would become y rather than "V".
    // We assume CompressMoves has happened before this, which means we don't
    // have more than one assignment to dest.
    src_cant_be.InsertOp(move->destination());
  }

  // This set is usually small, e.g., for JetStream2 it has 16 elements or less
  // in 99.99% of the cases, hence use inline storage and fast linear search.
  // It is encoded as a `SmallMap` to `Dummy` values, since we don't have an
  // equivalent `SmallSet` type.
  struct Dummy {};
  SmallZoneMap<MoveKey, Dummy, 16> move_candidates(local_zone());
  // We start with all the moves that don't have conflicting source or
  // destination operands are eligible for being moved down.
  for (MoveOperands* move : *from_moves) {
    if (move->IsRedundant()) continue;
    if (!dst_cant_be.ContainsOpOrAlias(move->destination())) {
      MoveKey key = {move->source(), move->destination()};
      move_candidates.emplace(key, Dummy{});
    }
  }
  if (move_candidates.empty()) return;

  // Stabilize the candidate set.
  bool changed = false;
  do {
    changed = false;
    for (auto iter = move_candidates.begin(); iter != move_candidates.end();) {
      auto [move, _] = *iter;
      if (src_cant_be.ContainsOpOrAlias(move.source)) {
        src_cant_be.InsertOp(move.destination);
        iter = move_candidates.erase(iter);
        changed = true;
      } else {
        ++iter;
      }
    }
  } while (changed);

  ParallelMove to_move(local_zone());
  for (MoveOperands* move : *from_moves) {
    if (move->IsRedundant()) continue;
    MoveKey key = {move->source(), move->destination()};
    if (move_candidates.find(key) != move_candidates.end()) {
      to_move.AddMove(move->source(), move->destination(), code_zone());
      move->Eliminate();
    }
  }
  if (to_move.empty()) return;

  ParallelMove* dest =
      to->GetOrCreateParallelMove(Instruction::GapPosition::START, code_zone());

  CompressMoves(&to_move, dest);
  DCHECK(dest->empty());
  for (MoveOperands* m : to_move) {
    dest->push_back(m);
  }
}

void MoveOptimizer::CompressMoves(ParallelMove* left, MoveOpVector* right) {
  if (right == nullptr) return;

  MoveOpVector& eliminated = local_vector();
  DCHECK(eliminated.empty());

  if (!left->empty()) {
    // Modify the right moves in place and collect moves that will be killed by
    // merging the two gaps.
    for (MoveOperands* move : *right) {
      if (move->IsRedundant()) continue;
      left->PrepareInsertAfter(move, &eliminated);
    }
    // Eliminate dead moves.
    for (MoveOperands* to_eliminate : eliminated) {
      to_eliminate->Eliminate();
    }
    eliminated.clear();
  }
  // Add all possibly modified moves from right side.
  for (MoveOperands* move : *right) {
    if (move->IsRedundant()) continue;
    left->push_back(move);
  }
  // Nuke right.
  right->clear();
  DCHECK(eliminated.empty());
}

void MoveOptimizer::CompressGaps(Instruction* instruction) {
  int i = FindFirstNonEmptySlot(instruction);
  bool has_moves = i <= Instruction::LAST_GAP_POSITION;
  USE(has_moves);

  if (i == Instruction::LAST_GAP_POSITION) {
    std::swap(instruction->parallel_moves()[Instruction::FIRST_GAP_POSITION],
              instruction->parallel_moves()[Instruction::LAST_GAP_POSITION]);
  } else if (i == Instruction::FIRST_GAP_POSITION) {
    CompressMoves(
        instruction->parallel_moves()[Instruction::FIRST_GAP_POSITION],
        instruction->parallel_moves()[Instruction::LAST_GAP_POSITION]);
  }
  // We either have no moves, or, after swapping or compressing, we have
  // all the moves in the first gap position, and none in the second/end gap
  // position.
  ParallelMove* first =
      instruction->parallel_moves()[Instruction::FIRST_GAP_POSITION];
  ParallelMove* last =
      instruction->parallel_moves()[Instruction::LAST_GAP_POSITION];
  USE(first);
  USE(last);

  DCHECK(!has_moves ||
         (first != nullptr && (last == nullptr || last->empty())));
}

void MoveOptimizer::CompressBlock(InstructionBlock* block) {
  int first_instr_index = block->first_instruction_index();
  int last_instr_index = block->last_instruction_index();

  // Start by removing gap assignments where the output of the subsequent
  // instruction appears on LHS, as long as they are not needed by its input.
  Instruction* prev_instr = code()->instructions()[first_instr_index];
  RemoveClobberedDestinations(prev_instr);

  for (int index = first_instr_index + 1; index <= last_instr_index; ++index) {
    Instruction* instr = code()->instructions()[index];
    // Migrate to the gap of prev_instr eligible moves from instr.
    MigrateMoves(instr, prev_instr);
    // Remove gap assignments clobbered by instr's output.
    RemoveClobberedDestinations(instr);
    prev_instr = instr;
  }
}

const Instruction* MoveOptimizer::LastInstruction(
    const InstructionBlock* block) const {
  return code()->instructions()[block->last_instruction_index()];
}

void MoveOptimizer::OptimizeMerge(InstructionBlock* block) {
  DCHECK_LT(1, block->PredecessorCount());
  // Ensure that the last instruction in all incoming blocks don't contain
  // things that would prevent moving gap moves across them.
  for (RpoNumber& pred_index : block->predecessors()) {
    const InstructionBlock* pred = code()->InstructionBlockAt(pred_index);

    // If the predecessor has more than one successor, we shouldn't attempt to
    // move down to this block (one of the successors) any of the gap moves,
    // because their effect may be necessary to the other successors.
    if (pred->SuccessorCount() > 1) return;

    const Instruction* last_instr =
        code()->instructions()[pred->last_instruction_index()];
    if (last_instr->IsCall()) return;
    if (last_instr->TempCount() != 0) return;
    if (last_instr->OutputCount() != 0) return;
    for (size_t i = 0; i < last_instr->InputCount(); ++i) {
      const InstructionOperand* op = last_instr->InputAt(i);
      if (!op->IsConstant() && !op->IsImmediate()) return;
    }
  }

  // This map is usually small, e.g., for JetStream2 in 99.5% of the cases it
  // has 16 elements or less. Hence use a `SmallMap` with inline storage and
  // fast linear search in the common case.
  SmallZoneMap<MoveKey, /* count */ size_t, 16> move_map(local_zone());
  size_t correct_counts = 0;
  // Accumulate set of shared moves.
  for (RpoNumber& pred_index : block->predecessors()) {
    const InstructionBlock* pred = code()->InstructionBlockAt(pred_index);
    const Instruction* instr = LastInstruction(pred);
    if (instr->parallel_moves()[0] == nullptr ||
        instr->parallel_moves()[0]->empty()) {
      return;
    }
    for (const MoveOperands* move : *instr->parallel_moves()[0]) {
      if (move->IsRedundant()) continue;
      InstructionOperand src = move->source();
      InstructionOperand dst = move->destination();
      MoveKey key = {src, dst};
      auto [it, inserted] = move_map.emplace(key, 1);
      if (!inserted) {
        it->second++;
        if (it->second == block->PredecessorCount()) {
          correct_counts++;
        }
      }
    }
  }
  if (move_map.empty() || correct_counts == 0) return;

  // Find insertion point.
  Instruction* instr = code()->instructions()[block->first_instruction_index()];

  if (correct_counts != move_map.size()) {
    // Moves that are unique to each predecessor won't be pushed to the common
    // successor.
    OperandSet conflicting_srcs(&operand_buffer1);
    for (auto iter = move_map.begin(); iter != move_map.end();) {
      auto [move, count] = *iter;
      if (count != block->PredecessorCount()) {
        // Not all the moves in all the gaps are the same. Maybe some are. If
        // there are such moves, we could move them, but the destination of the
        // moves staying behind can't appear as a source of a common move,
        // because the move staying behind will clobber this destination.
        conflicting_srcs.InsertOp(move.destination);
        iter = move_map.erase(iter);
      } else {
        ++iter;
      }
    }

    bool changed = false;
    do {
      // If a common move can't be pushed to the common successor, then its
      // destination also can't appear as source to any move being pushed.
      changed = false;
      for (auto iter = move_map.begin(); iter != move_map.end();) {
        auto [move, count] = *iter;
        DCHECK_EQ(block->PredecessorCount(), count);
        USE(count);
        if (conflicting_srcs.ContainsOpOrAlias(move.source)) {
          conflicting_srcs.InsertOp(move.destination);
          iter = move_map.erase(iter);
          changed = true;
        } else {
          ++iter;
        }
      }
    } while (changed);
  }

  if (move_map.empty()) return;

  DCHECK_NOT_NULL(instr);
  bool gap_initialized = true;
  if (instr->parallel_moves()[0] != nullptr &&
      !instr->parallel_moves()[0]->empty()) {
    // Will compress after insertion.
    gap_initialized = false;
    std::swap(instr->parallel_moves()[0], instr->parallel_moves()[1]);
  }
  ParallelMove* moves = instr->GetOrCreateParallelMove(
      static_cast<Instruction::GapPosition>(0), code_zone());
  // Delete relevant entries in predecessors and move everything to block.
  bool first_iteration = true;
  for (RpoNumber& pred_index : block->predecessors()) {
    const InstructionBlock* pred = code()->InstructionBlockAt(pred_index);
    for (MoveOperands* move : *LastInstruction(pred)->parallel_moves()[0]) {
      if (move->IsRedundant()) continue;
      MoveKey key = {move->source(), move->destination()};
      auto it = move_map.find(key);
      if (it != move_map.end()) {
        if (first_iteration) {
          moves->AddMove(move->source(), move->destination());
        }
        move->Eliminate();
      }
    }
    first_iteration = false;
  }
  // Compress.
  if (!gap_initialized) {
    CompressMoves(instr->parallel_moves()[0], instr->parallel_moves()[1]);
  }
  CompressBlock(block);
}

namespace {

bool IsSlot(const InstructionOperand& op) {
  return op.IsStackSlot() || op.IsFPStackSlot();
}

#if V8_TARGET_ARCH_ARM64
// On arm64, a constant that materializes in one MOVZ/MOVN/ORR-immediate
// instruction costs exactly as much as a register-register copy, so replacing
// its rematerialization with a copy from the first destination only makes the
// second move depend on the first. Copies into stack slots still win: STR from
// the first destination beats materialize-into-scratch + STR.
bool IsOneInstrConstant(const InstructionSequence* code,
                        const InstructionOperand& op) {
  if (!op.IsConstant()) return false;
  Constant constant =
      code->GetConstant(ConstantOperand::cast(op).virtual_register());
  uint64_t imm;
  unsigned size;
  switch (constant.type()) {
    case Constant::kInt32:
      imm = static_cast<uint32_t>(constant.ToInt32());
      size = kWRegSizeInBits;
      break;
    case Constant::kInt64:
      imm = static_cast<uint64_t>(constant.ToInt64());
      size = kXRegSizeInBits;
      break;
    default:
      return false;
  }
  unsigned n, imm_s, imm_r;
  return MacroAssembler::IsImmMovz(imm, size) ||
         MacroAssembler::IsImmMovn(imm, size) ||
         Assembler::IsImmLogical(imm, size, &n, &imm_s, &imm_r);
}
#endif  // V8_TARGET_ARCH_ARM64

// Returns the width in bytes of a location operand's representation. GP
// operands use Is32BitOperand rather than ElementSizeInBytes because under
// pointer compression kTagged* and kProtectedPointer have a 4-byte on-heap size
// but occupy full 64-bit registers and stack slots on 64-bit targets.
int OperandWidthInBytes(const InstructionOperand& op) {
  DCHECK(op.IsAnyLocationOperand());
  if (op.IsLocationOperand()) {
    return Is32BitOperand(op) ? 4 : 8;
  }
  return ElementSizeInBytes(LocationOperand::cast(op).representation());
}

// Returns the memory source width in bytes for stack-slot loads, or 0 for
// constants. Stack-slot loads with different source widths (or GP vs. FP bank)
// are kept in separate groups because kStackToRegister and kStackToStack
// dispatch on the source width (e.g. a 64-bit GP load into a 32-bit register
// keeps non-zero upper bits that would leak into a 32-bit stack-to-stack move,
// and a narrower FP memory load cannot serve a wider FP load into a narrower
// register).
int SourceWidthInBytes(const MoveOperands* move) {
  const InstructionOperand& src = move->source();
  if (IsSlot(src)) {
    return OperandWidthInBytes(src);
  }
  return 0;
}

bool Is64BitConstant(const InstructionSequence* code,
                     const InstructionOperand& op) {
  if (!op.IsConstant()) return false;
  int vreg = ConstantOperand::cast(op).virtual_register();
  // Unit tests may construct ConstantOperand without registering a Constant.
  if (!code->IsConstant(vreg)) return false;
  switch (code->GetConstant(vreg).type()) {
    case Constant::kInt32:
    case Constant::kFloat32:
    case Constant::kCompressedHeapObject:
      return false;
    case Constant::kInt64:
    case Constant::kFloat64:
    case Constant::kExternalReference:
    case Constant::kHeapObject:
    case Constant::kRpoNumber:
      return true;
  }
}

bool LoadCompare(const MoveOperands* a, const MoveOperands* b) {
  if (!a->source().EqualsCanonicalized(b->source())) {
    return a->source().CompareCanonicalized(b->source());
  }
  // Keep GP and FP stack-slot loads, as well as stack-slot loads with
  // different source widths, in separate groups (see SourceWidthInBytes and
  // FinalizeMoves).
  if (a->source().IsFPStackSlot() != b->source().IsFPStackSlot()) {
    return a->source().IsFPStackSlot();
  }
  int a_src_width = SourceWidthInBytes(a);
  int b_src_width = SourceWidthInBytes(b);
  if (a_src_width != b_src_width) {
    return a_src_width > b_src_width;
  }
  // Splitting a load group is only safe if wider destinations are ordered
  // first, so a wider destination is never rewritten to source from a narrower
  // register (e.g. a compressed GP pointer, or a narrower FP/SIMD register that
  // would zero or fail to store upper lanes of a wider FP/SIMD destination).
  int a_width = OperandWidthInBytes(a->destination());
  int b_width = OperandWidthInBytes(b->destination());
  if (a_width != b_width) {
    return a_width > b_width;
  }
  if (IsSlot(a->destination()) && !IsSlot(b->destination())) return false;
  if (!IsSlot(a->destination()) && IsSlot(b->destination())) return true;
  return a->destination().CompareCanonicalized(b->destination());
}

}  // namespace

// Split multiple loads of the same constant or stack slot off into the second
// slot and keep remaining moves in the first slot.
void MoveOptimizer::FinalizeMoves(Instruction* instr) {
  MoveOpVector& loads = local_vector();
  DCHECK(loads.empty());

  ParallelMove* parallel_moves = instr->parallel_moves()[0];
  if (parallel_moves == nullptr) return;
  // Find all the loads. Skip redundant moves as well as narrowing stack
  // self-moves (e.g., [fp_stack:7|s128] = [fp_stack:7|s256]), which are
  // no-ops at codegen time and must stay in slot 0 rather than being split
  // into a register-to-stack store in slot 1.
  for (MoveOperands* move : *parallel_moves) {
    if (move->IsRedundantForCodegen()) continue;
    if (move->source().IsConstant() || IsSlot(move->source())) {
      loads.push_back(move);
    }
  }
  if (loads.empty()) return;
  // Group the loads by source, moving the preferred destination to the
  // beginning of the group.
  std::sort(loads.begin(), loads.end(), LoadCompare);
  MoveOperands* group_begin = nullptr;
  for (MoveOperands* load : loads) {
    // New group. Also split across GP vs. FP stack slots and differing stack
    // source widths (see SourceWidthInBytes).
    if (group_begin == nullptr ||
        !load->source().EqualsCanonicalized(group_begin->source()) ||
        load->source().IsFPStackSlot() !=
            group_begin->source().IsFPStackSlot() ||
        SourceWidthInBytes(load) != SourceWidthInBytes(group_begin)) {
      group_begin = load;
      continue;
    }
    // Grouping by (canonicalized source, FP vs. GP stack slot, source width)
    // guarantees destination compatibility for all well-formed moves, including
    // ARM32 AliasingKind::kCombine.
    DCHECK(LocationOperand::cast(&group_begin->destination())
               ->IsCompatible(LocationOperand::cast(&load->destination())));
    // Nothing to be gained from splitting here. However, due to the sorting
    // scheme, there could be optimizable groups of loads later in the group,
    // so bump the {group_begin} along.
    if (IsSlot(group_begin->destination())) {
      group_begin = load;
      continue;
    }
    // On 64-bit targets, a GP load from a 64-bit stack slot or 64-bit constant
    // into a 32-bit destination (e.g. DefineSameAsFirst on a 64-bit shift with
    // a 32-bit output) loads all 64 bits. Rewriting a subsequent load to source
    // from a 32-bit GP register would emit a 32-bit move via Use32BitMove(src,
    // dst), zeroing the upper 32 bits.
    if constexpr (kSystemPointerSize == 8) {
      if (group_begin->destination().IsLocationOperand() &&
          Is32BitOperand(group_begin->destination()) &&
          ((load->source().IsLocationOperand() &&
            !Is32BitOperand(load->source())) ||
           (!IsSlot(load->destination()) &&
            Is64BitConstant(code(), load->source())))) {
        continue;
      }
    }
#if V8_TARGET_ARCH_ARM64
    // Rematerializing a one-instruction constant costs the same as copying it
    // from {group_begin} and leaves the two moves independent.
    if (!IsSlot(load->destination()) &&
        IsOneInstrConstant(code(), load->source())) {
      continue;
    }
#endif
    // Insert new move into slot 1.
    ParallelMove* slot_1 = instr->GetOrCreateParallelMove(
        static_cast<Instruction::GapPosition>(1), code_zone());
    slot_1->AddMove(group_begin->destination(), load->destination());
    load->Eliminate();
  }
  loads.clear();
}

}  // namespace compiler
}  // namespace internal
}  // namespace v8
