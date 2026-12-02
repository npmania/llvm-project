//===-- Sink.cpp - Code Sinking -------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This pass moves instructions into successor blocks, when possible, so that
// they aren't executed on paths where their results aren't needed.
//
//===----------------------------------------------------------------------===//

#include "llvm/Transforms/Scalar/Sink.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/Analysis/AliasAnalysis.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/InitializePasses.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Scalar.h"
using namespace llvm;

#define DEBUG_TYPE "sink"

STATISTIC(NumSunk, "Number of instructions sunk");

static bool isSafeToSinkStructurally(const Instruction *Inst) {
  // Don't sink static alloca instructions.  CodeGen assumes allocas outside the
  // entry block are dynamically sized stack objects.
  if (const auto *AI = dyn_cast<AllocaInst>(Inst))
    if (AI->isStaticAlloca())
      return false;

  if (Inst->isTerminator() || isa<PHINode>(Inst) || Inst->isEHPad() ||
      Inst->mayThrow() || !Inst->willReturn())
    return false;

  if (const auto *Call = dyn_cast<CallBase>(Inst))
    // Convergent operations cannot be made control-dependent on additional
    // values.
    if (Call->isConvergent())
      return false;

  return true;
}

static bool canMovePastStores(Instruction *Inst,
                              function_ref<AAResults &()> GetAA,
                              ArrayRef<Instruction *> Stores) {
  if (Stores.empty())
    return true;

  AAResults &AA = GetAA();
  if (LoadInst *L = dyn_cast<LoadInst>(Inst)) {
    MemoryLocation Loc = MemoryLocation::get(L);
    for (Instruction *S : Stores)
      if (isModSet(AA.getModRefInfo(S, Loc)))
        return false;
  }

  if (auto *Call = dyn_cast<CallBase>(Inst))
    for (Instruction *S : Stores)
      if (isModSet(AA.getModRefInfo(S, Call)))
        return false;

  return true;
}

/// IsAcceptableTarget - Return true if it is possible to sink the instruction
/// in the specified basic block.
static bool IsAcceptableTarget(Instruction *Inst, BasicBlock *SuccToSinkTo,
                               DominatorTree &DT,
                               function_ref<LoopInfo &()> GetLI) {
  assert(Inst && "Instruction to be sunk is null");
  assert(SuccToSinkTo && "Candidate sink target is null");

  // It's never legal to sink an instruction into an EH-pad block.
  if (SuccToSinkTo->isEHPad())
    return false;

  // If the block has multiple predecessors, this would introduce computation
  // on different code paths.  We could split the critical edge, but for now we
  // just punt.
  // FIXME: Split critical edges if not backedges.
  if (SuccToSinkTo->getUniquePredecessor() != Inst->getParent()) {
    // We cannot sink a load across a critical edge - there may be stores in
    // other code paths.
    if (Inst->mayReadFromMemory() &&
        !Inst->hasMetadata(LLVMContext::MD_invariant_load))
      return false;

    // Don't sink instructions into a loop.
    LoopInfo &LI = GetLI();
    Loop *succ = LI.getLoopFor(SuccToSinkTo);
    Loop *cur = LI.getLoopFor(Inst->getParent());
    if (succ != nullptr && succ != cur)
      return false;
  }

  return true;
}

/// SinkInstruction - Determine whether it is safe to sink the specified machine
/// instruction out of its current block into a successor.
static bool SinkInstruction(Instruction *Inst, DominatorTree &DT,
                            function_ref<LoopInfo &()> GetLI,
                            function_ref<AAResults &()> GetAA,
                            SmallVectorImpl<Instruction *> &Stores,
                            BasicBlock::iterator &ScannedUpTo,
                            SmallSetVector<BasicBlock *, 8> &RetryBlocks) {

  // FIXME: This should include support for sinking instructions within the
  // block they are currently in to shorten the live ranges.  We often get
  // instructions sunk into the top of a large block, but it would be better to
  // also sink them down before their first use in the block.  This xform has to
  // be careful not to *increase* register pressure though, e.g. sinking
  // "x = y + z" down if it kills y and z would increase the live ranges of y
  // and z and only shrink the live range of x.

  // Find the nearest common dominator of all users as the candidate before
  // querying expensive instruction properties or memory aliasing.
  BasicBlock *SuccToSinkTo = nullptr;
  BasicBlock *BB = Inst->getParent();
  for (Use &U : Inst->uses()) {
    Instruction *UseInst = cast<Instruction>(U.getUser());
    BasicBlock *UseBlock = UseInst->getParent();
    if (PHINode *PN = dyn_cast<PHINode>(UseInst)) {
      // PHI nodes use the operand in the predecessor block, not the block with
      // the PHI.
      unsigned Num = PHINode::getIncomingValueNumForOperand(U.getOperandNo());
      UseBlock = PN->getIncomingBlock(Num);
    }
    if (UseBlock == BB)
      return false;
    // Don't worry about dead users.
    if (!DT.isReachableFromEntry(UseBlock))
      continue;

    if (SuccToSinkTo)
      SuccToSinkTo = DT.findNearestCommonDominator(SuccToSinkTo, UseBlock);
    else
      SuccToSinkTo = UseBlock;
    if (SuccToSinkTo == BB)
      return false;
  }

  if (!SuccToSinkTo)
    return false;

  if (Inst->mayWriteToMemory() || !isSafeToSinkStructurally(Inst))
    return false;

  // The nearest common dominator may be in a parent loop of BB, which may not
  // be beneficial. Find an ancestor.
  while (SuccToSinkTo != BB &&
         !IsAcceptableTarget(Inst, SuccToSinkTo, DT, GetLI))
    SuccToSinkTo = DT.getNode(SuccToSinkTo)->getIDom()->getBlock();

  // If we couldn't find a block to sink to, ignore this instruction.
  if (SuccToSinkTo == BB)
    return false;

  if (Inst->mayReadFromMemory()) {
    BasicBlock::iterator AfterInst = std::next(Inst->getIterator());
    while (ScannedUpTo != AfterInst) {
      --ScannedUpTo;
      if (ScannedUpTo->mayWriteToMemory())
        Stores.push_back(&*ScannedUpTo);
    }
    if (!canMovePastStores(Inst, GetAA, Stores))
      return false;
  }

  LLVM_DEBUG(dbgs() << "Sink" << *Inst << " (";
             Inst->getParent()->printAsOperand(dbgs(), false); dbgs() << " -> ";
             SuccToSinkTo->printAsOperand(dbgs(), false); dbgs() << ")\n");

  // The current location of Inst dominates all uses, thus it must dominate
  // SuccToSinkTo, which is on the IDom chain between the nearest common
  // dominator to all uses and the current location.
  assert(DT.dominates(BB, SuccToSinkTo) &&
         "SuccToSinkTo must be dominated by current Inst location!");

  // Move the instruction.
  Inst->moveBefore(SuccToSinkTo->getFirstInsertionPt());
  if (Inst->mayReadFromMemory() &&
      !Inst->hasMetadata(LLVMContext::MD_invariant_load) &&
      !DT.getNode(SuccToSinkTo)->isLeaf())
    RetryBlocks.insert(SuccToSinkTo);
  return true;
}

static bool ProcessBlock(BasicBlock &BB, DominatorTree &DT,
                         function_ref<LoopInfo &()> GetLI,
                         function_ref<AAResults &()> GetAA,
                         SmallSetVector<BasicBlock *, 8> &RetryBlocks) {
  // Don't bother sinking code out of unreachable blocks. In addition to being
  // unprofitable, it can also lead to infinite looping, because in an
  // unreachable loop there may be nowhere to stop.
  if (!DT.isReachableFromEntry(&BB))
    return false;

  // Walk the basic block bottom-up starting right before the terminator.
  BasicBlock::iterator I = BB.getTerminator()->getIterator();
  if (I == BB.begin())
    return false;
  BasicBlock::iterator ScannedUpTo = I;
  --I;

  bool MadeChange = false;
  bool ProcessedBegin = false;
  SmallVector<Instruction *, 8> Stores;
  do {
    Instruction *Inst = &*I; // The instruction to sink.

    // Predecrement I (if it's not begin) so that it isn't invalidated by
    // sinking.
    ProcessedBegin = I == BB.begin();
    if (!ProcessedBegin)
      --I;

    if (isa<PHINode>(Inst))
      break;

    if (Inst->use_empty() || isa<PseudoProbeInst>(Inst))
      continue;

    if (SinkInstruction(Inst, DT, GetLI, GetAA, Stores, ScannedUpTo,
                        RetryBlocks)) {
      ++NumSunk;
      MadeChange = true;
    }

    // If we just processed the first instruction in the block, we're done.
  } while (!ProcessedBegin);

  return MadeChange;
}

static bool sinkInstructions(DominatorTree &DT,
                             function_ref<LoopInfo &()> GetLI,
                             function_ref<AAResults &()> GetAA) {
  DomTreeNode *Root = DT.getRootNode();
  if (!Root || Root->isLeaf())
    return false;

  bool EverMadeChange = false;
  SmallSetVector<BasicBlock *, 8> RetryBlocks;
  SmallVector<std::pair<DomTreeNode *, DomTreeNode::const_iterator>, 32> Stack;
  Stack.emplace_back(Root, Root->begin());
  while (!Stack.empty()) {
    auto &[Node, ChildIt] = Stack.back();
    if (ChildIt != Node->end()) {
      DomTreeNode *Child = *ChildIt++;
      if (!Child->isLeaf())
        Stack.emplace_back(Child, Child->begin());
      continue;
    }
    BasicBlock *BB = Node->getBlock();
    Stack.pop_back();
    EverMadeChange |= ProcessBlock(*BB, DT, GetLI, GetAA, RetryBlocks);
    while (!RetryBlocks.empty()) {
      BasicBlock *RetryBB = RetryBlocks.pop_back_val();
      EverMadeChange |= ProcessBlock(*RetryBB, DT, GetLI, GetAA, RetryBlocks);
    }
  }
  return EverMadeChange;
}

PreservedAnalyses SinkingPass::run(Function &F, FunctionAnalysisManager &AM) {
  if (F.empty() || std::next(F.begin()) == F.end())
    return PreservedAnalyses::all();

  auto &DT = AM.getResult<DominatorTreeAnalysis>(F);
  LoopInfo *LI = nullptr;
  AAResults *AA = nullptr;
  auto GetLI = [&]() -> LoopInfo & {
    if (!LI)
      LI = &AM.getResult<LoopAnalysis>(F);
    return *LI;
  };
  auto GetAA = [&]() -> AAResults & {
    if (!AA)
      AA = &AM.getResult<AAManager>(F);
    return *AA;
  };

  if (!sinkInstructions(DT, GetLI, GetAA))
    return PreservedAnalyses::all();

  PreservedAnalyses PA;
  PA.preserveSet<CFGAnalyses>();
  return PA;
}

namespace {
  class SinkingLegacyPass : public FunctionPass {
  public:
    static char ID; // Pass identification
    SinkingLegacyPass() : FunctionPass(ID) {
      initializeSinkingLegacyPassPass(*PassRegistry::getPassRegistry());
    }

    bool runOnFunction(Function &F) override {
      if (F.empty() || std::next(F.begin()) == F.end())
        return false;

      auto &DT = getAnalysis<DominatorTreeWrapperPass>().getDomTree();
      auto GetLI = [&]() -> LoopInfo & {
        return getAnalysis<LoopInfoWrapperPass>().getLoopInfo();
      };
      auto GetAA = [&]() -> AAResults & {
        return getAnalysis<AAResultsWrapperPass>().getAAResults();
      };

      return sinkInstructions(DT, GetLI, GetAA);
    }

    void getAnalysisUsage(AnalysisUsage &AU) const override {
      AU.setPreservesCFG();
      FunctionPass::getAnalysisUsage(AU);
      AU.addRequired<AAResultsWrapperPass>();
      AU.addRequired<DominatorTreeWrapperPass>();
      AU.addRequired<LoopInfoWrapperPass>();
    }
  };
} // end anonymous namespace

char SinkingLegacyPass::ID = 0;
INITIALIZE_PASS_BEGIN(SinkingLegacyPass, "sink", "Code sinking", false, false)
INITIALIZE_PASS_DEPENDENCY(LoopInfoWrapperPass)
INITIALIZE_PASS_DEPENDENCY(DominatorTreeWrapperPass)
INITIALIZE_PASS_DEPENDENCY(AAResultsWrapperPass)
INITIALIZE_PASS_END(SinkingLegacyPass, "sink", "Code sinking", false, false)

FunctionPass *llvm::createSinkingPass() { return new SinkingLegacyPass(); }
