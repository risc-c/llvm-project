//===- LoopRotation.cpp - Loop Rotation Pass ------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file implements Loop Rotation Pass.
//
//===----------------------------------------------------------------------===//

#include "llvm/Transforms/Scalar/LoopRotation.h"
#include "llvm/Analysis/AssumptionCache.h"
#include "llvm/Analysis/InstructionSimplify.h"
#include "llvm/Analysis/LazyBlockFrequencyInfo.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/LoopPass.h"
#include "llvm/Analysis/MemorySSA.h"
#include "llvm/Analysis/MemorySSAUpdater.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/TargetTransformInfo.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Transforms/Scalar.h"
#include "llvm/Transforms/Utils/LoopRotationUtils.h"
#include "llvm/Transforms/Utils/LoopUtils.h"
#include <optional>
using namespace llvm;

#define DEBUG_TYPE "loop-rotate"

static cl::opt<unsigned> DefaultRotationThreshold(
    "rotation-max-header-size", cl::init(16), cl::Hidden,
    cl::desc("The default maximum header size for automatic loop rotation"));

static cl::opt<bool> PrepareForLTOOption(
    "rotation-prepare-for-lto", cl::init(false), cl::Hidden,
    cl::desc("Run loop-rotation in the prepare-for-lto stage. This option "
             "should be used for testing only."));

// Experimentally allow loop header duplication. This should allow for better
// optimization at Oz, since loop-idiom recognition can then recognize things
// like memcpy. If this ends up being useful for many targets, we should drop
// this flag and make a code generation option that can be controlled
// independent of the opt level and exposed through the frontend.
static cl::opt<bool> EnableLoopHeaderDuplicationAtMinSize(
    "enable-loop-header-duplication-at-minsize", cl::init(false), cl::Hidden,
    cl::desc("Enable loop header duplication even for minsize"));

LoopRotatePass::LoopRotatePass(bool EnableHeaderDuplication, bool PrepareForLTO,
                               bool CheckExitCount)
    : EnableHeaderDuplication(EnableHeaderDuplication),
      PrepareForLTO(PrepareForLTO), CheckExitCount(CheckExitCount) {}

void LoopRotatePass::printPipeline(
    raw_ostream &OS, function_ref<StringRef(StringRef)> MapClassName2PassName) {
  static_cast<PassInfoMixin<LoopRotatePass> *>(this)->printPipeline(
      OS, MapClassName2PassName);
  OS << "<";
  if (!EnableHeaderDuplication)
    OS << "no-";
  OS << "header-duplication;";

  if (!PrepareForLTO)
    OS << "no-";
  OS << "prepare-for-lto;";

  if (!CheckExitCount)
    OS << "no-";
  OS << "check-exit-count";
  OS << ">";
}

// If the entry test folds to the body, rotation can merge the old header
// into the latch, replacing an unconditional backedge with the original test.
// This also exposes loops whose body runs exactly once to later simplification.
static bool isProfitableAtMinSize(Loop &L, const SimplifyQuery &SQ) {
  BasicBlock *Header = L.getHeader();
  auto *BI = dyn_cast<CondBrInst>(Header->getTerminator());
  if (!BI || !L.isLoopExiting(Header) || Header->hasAddressTaken())
    return false;

  // Don't duplicate any other work, or introduce a new live range for the
  // result of the comparison.
  auto *Cmp = dyn_cast<ICmpInst>(BI->getCondition());
  if (!Cmp || !Cmp->hasOneUse() || Cmp != &*Header->getFirstNonPHIIt() ||
      Cmp->getNextNode() != BI || L.hasLoopInvariantOperands(Cmp))
    return false;


  BasicBlock *Preheader = L.getLoopPreheader();
  BasicBlock *Latch = L.getLoopLatch();
  if (!Preheader || !Latch || !isa<UncondBrInst>(Latch->getTerminator()) ||
      L.getExitingBlock() != Header)
    return false;

  // Model the same PHI substitution and simplification as LoopRotation.
  // In particular, a constant exit on entry would *not* remove the guard.
  auto OnEntry = [Header, Preheader](Value *V) {
    auto *PN = dyn_cast<PHINode>(V);
    return PN && PN->getParent() == Header
               ? PN->getIncomingValueForBlock(Preheader)
               : V;
  };
  Value *Left = OnEntry(Cmp->getOperand(0));
  Value *Right = OnEntry(Cmp->getOperand(1));
  // Avoid multi-register tests alongside live latch values. Small constant
  // bounds and starts can still expose a narrow induction variable.
  unsigned NativeBits = SQ.DL.getLargestLegalIntTypeSizeInBits();
  if (NativeBits && SQ.DL.getTypeSizeInBits(Left->getType()) > NativeBits) {
    auto Fits = [NativeBits](Value *V) {
      auto *C = dyn_cast<ConstantInt>(V);
      return C && C->getValue().isSignedIntN(NativeBits);
    };
    if (!Fits(Left) || !Fits(Right))
      return false;
  }
  Value *EntryCond = simplifyICmpInst(
      Cmp->getCmpPredicate(), Left, Right,
      SQ.getWithInstruction(Preheader->getTerminator()));
  auto *Cond = dyn_cast_or_null<ConstantInt>(EntryCond);
  return Cond && L.contains(BI->getSuccessor(Cond->isZero()));
}

PreservedAnalyses LoopRotatePass::run(Loop &L, LoopAnalysisManager &AM,
                                      LoopStandardAnalysisResults &AR,
                                      LPMUpdater &) {
  const DataLayout &DL = L.getHeader()->getDataLayout();
  const SimplifyQuery SQ = getBestSimplifyQuery(AR, DL);

  // Vectorization requires loop rotation. Otherwise keep the minsize veto
  // unless the duplicated test is expected to disappear.
  unsigned Threshold = 0;
  if (EnableHeaderDuplication &&
      (!L.getHeader()->getParent()->hasMinSize() ||
       EnableLoopHeaderDuplicationAtMinSize ||
       hasVectorizeTransformation(&L) == TM_ForcedByUser ||
       isProfitableAtMinSize(L, SQ)))
    Threshold = DefaultRotationThreshold;

  std::optional<MemorySSAUpdater> MSSAU;
  if (AR.MSSA)
    MSSAU = MemorySSAUpdater(AR.MSSA);
  bool Changed =
      LoopRotation(&L, &AR.LI, &AR.TTI, &AR.AC, &AR.DT, &AR.SE,
                   MSSAU ? &*MSSAU : nullptr, SQ, false, Threshold, false,
                   PrepareForLTO || PrepareForLTOOption, CheckExitCount);

  if (!Changed)
    return PreservedAnalyses::all();

  if (AR.MSSA && VerifyMemorySSA)
    AR.MSSA->verifyMemorySSA();

  auto PA = getLoopPassPreservedAnalyses();
  if (AR.MSSA)
    PA.preserve<MemorySSAAnalysis>();
  return PA;
}
