//===-- RISCCPrepare.cpp - Prepare IR for RISC-C code generation -----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
#include "RISCCPrepare.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/Analysis/AssumptionCache.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/ScalarEvolutionExpressions.h"
#include "llvm/Analysis/SimplifyQuery.h"
#include "llvm/Analysis/TargetLibraryInfo.h"
#include "llvm/Analysis/TypeBasedAliasAnalysis.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/ConstantRange.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/InitializePasses.h"
#include "llvm/Pass.h"
#include "llvm/Support/KnownBits.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include "llvm/Transforms/Utils/Local.h"
#include "llvm/Transforms/Utils/LoopUtils.h"
#include "llvm/Transforms/Utils/UnrollLoop.h"
#include "llvm/Transforms/Utils/ValueMapper.h"

using namespace llvm;

// For an even-width unsigned integer, x*x fits exactly when the upper half
// of x is zero. Avoid computing a double-width product just to obtain its
// overflow bit; the native multiply already supplies the low result.
static bool simplifyUnsignedSquareOverflow(Function &F) {
  unsigned NativeBits = F.getDataLayout().getPointerSizeInBits();
  bool Changed = false;
  for (BasicBlock &BB : F)
    for (Instruction &I : make_early_inc_range(BB)) {
      auto *II = dyn_cast<IntrinsicInst>(&I);
      if (!II || II->getIntrinsicID() != Intrinsic::umul_with_overflow ||
          II->getArgOperand(0) != II->getArgOperand(1) ||
          !II->getArgOperand(0)->getType()->isIntegerTy(NativeBits))
        continue;
      IRBuilder<> Builder(II);
      // The product and overflow flag must observe the same value even if
      // the original operand can contain undef bits.
      Value *X = Builder.CreateFreeze(II->getArgOperand(0), "square.input");
      Value *Product = Builder.CreateMul(X, X, "square.product");
      Value *Overflow = Builder.CreateICmpUGT(
          X,
          ConstantInt::get(X->getType(),
                           APInt::getLowBitsSet(NativeBits, NativeBits / 2)),
          "square.overflow");
      Value *Result = Builder.CreateInsertValue(PoisonValue::get(II->getType()),
                                                Product, 0);
      Result = Builder.CreateInsertValue(Result, Overflow, 1);
      II->replaceAllUsesWith(Result);
      II->eraseFromParent();
      Changed = true;
    }
  return Changed;
}

// A narrow wrapping add followed by an unsigned comparison describes a
// circular interval. Test the nonwrapping interval (or its complement) at
// native width instead: (unsigned)(zext(x) - lo) < length. This avoids
// masking the sum back to its original width during legalization. The same
// canonicalization can also make a native-width interval's constants cheaper.
// Keep both constants cheap and do not duplicate an add shared with another
// user.
static bool widenNarrowRangeChecks(Function &F) {
  unsigned NativeBits = F.getDataLayout().getPointerSizeInBits();
  bool Changed = false;
  for (BasicBlock &BB : F)
    for (Instruction &I : make_early_inc_range(BB)) {
      auto *Cmp = dyn_cast<ICmpInst>(&I);
      if (!Cmp || !Cmp->isUnsigned())
        continue;
      auto *Add = dyn_cast<BinaryOperator>(Cmp->getOperand(0));
      auto *Bound = dyn_cast<ConstantInt>(Cmp->getOperand(1));
      if (!Add || Add->getOpcode() != Instruction::Add || !Bound ||
          !Add->hasOneUse())
        continue;
      auto *Bias = dyn_cast<ConstantInt>(Add->getOperand(1));
      unsigned Bits = Bound->getBitWidth();
      if (!Bias || (Bits != 8 && Bits != 16 && Bits != NativeBits) ||
          Bits > NativeBits)
        continue;
      ConstantRange Range = ConstantRange::makeExactICmpRegion(
                                Cmp->getPredicate(), Bound->getValue())
                                .subtract(Bias->getValue());
      if (Range.isEmptySet() || Range.isFullSet())
        continue;
      bool Invert = Range.isWrappedSet();
      if (Invert)
        Range = Range.inverse();
      APInt Lower = Range.getLower().zext(NativeBits);
      APInt Length = Range.getUnsignedMax().zext(NativeBits) - Lower + 1;
      if (!(-Lower).isSignedIntN(8) || !Length.isIntN(8))
        continue;
      IRBuilder<> Builder(Cmp);
      Type *NativeTy = Builder.getIntNTy(NativeBits);
      Value *Wide = Builder.CreateZExt(Add->getOperand(0), NativeTy);
      Value *Offset =
          Builder.CreateAdd(Wide, ConstantInt::get(NativeTy, -Lower));
      Value *Result =
          Builder.CreateICmp(Invert ? ICmpInst::ICMP_UGE : ICmpInst::ICMP_ULT,
                             Offset, ConstantInt::get(NativeTy, Length));
      Cmp->replaceAllUsesWith(Result);
      Cmp->eraseFromParent();
      RecursivelyDeleteTriviallyDeadInstructions(Add);
      Changed = true;
    }
  return Changed;
}

// Simplify control-only IVs: rebase native range tests or count down the
// exact number of trips instead of legalizing a wide or masked comparison.
static bool simplifyLoopCounter(Loop &L, IntegerType *NativeTy) {
  BasicBlock *Latch = L.getLoopLatch();
  if (!Latch)
    return false;
  auto *Br = dyn_cast<CondBrInst>(Latch->getTerminator());
  if (!Br || L.contains(Br->getSuccessor(0)) == L.contains(Br->getSuccessor(1)))
    return false;
  auto *Cmp = dyn_cast<ICmpInst>(Br->getCondition());
  if (!Cmp || !Cmp->hasOneUse())
    return false;
  auto *Bound = dyn_cast<ConstantInt>(Cmp->getOperand(1));
  if (!Bound || Bound->getBitWidth() < NativeTy->getBitWidth())
    return false;
  auto Pred = L.contains(Br->getSuccessor(0)) ? Cmp->getPredicate()
                                              : Cmp->getInversePredicate();
  if (Pred != ICmpInst::ICMP_ULT && Pred != ICmpInst::ICMP_SLT &&
      Pred != ICmpInst::ICMP_NE)
    return false;

  Value *Test = Cmp->getOperand(0);
  BinaryOperator *Masked = nullptr;
  ConstantInt *Mask = nullptr;
  bool NativeRange = Bound->getType() == NativeTy &&
                     Pred == ICmpInst::ICMP_ULT &&
                     !Cmp->getFunction()->hasOptSize();
  if (Bound->getType() == NativeTy && !NativeRange) {
    Masked = dyn_cast<BinaryOperator>(Test);
    if (Pred != ICmpInst::ICMP_NE || !Masked || !Masked->hasOneUse() ||
        Masked->getOpcode() != Instruction::And || !L.getLoopPreheader() ||
        L.getHeader()->getParent()->hasOptSize())
      return false;
    Mask = dyn_cast<ConstantInt>(Masked->getOperand(1));
    if (!Mask || !Mask->getValue().isMask() || Mask->isMinusOne() ||
        Bound->getValue().ugt(Mask->getValue()))
      return false;
    Test = Masked->getOperand(0);
  }
  auto *Phi = dyn_cast<PHINode>(Test);
  bool TestCurrent = Phi != nullptr;
  if (!Phi) {
    auto *Add = dyn_cast<BinaryOperator>(Test);
    if (!Add || Add->getOpcode() != Instruction::Add)
      return false;
    Phi = dyn_cast<PHINode>(Add->getOperand(0));
  }
  if (!Phi || Phi->getParent() != L.getHeader() ||
      Phi->getNumIncomingValues() != 2 || !Phi->hasNUses(TestCurrent ? 2 : 1))
    return false;
  unsigned Back = Phi->getBasicBlockIndex(Latch);
  Value *Initial = Phi->getIncomingValue(1 - Back);
  auto *Inc = dyn_cast<BinaryOperator>(Phi->getIncomingValue(Back));
  if (!Inc || Inc->getOpcode() != Instruction::Add ||
      Inc->getOperand(0) != Phi || !isa<ConstantInt>(Inc->getOperand(1)) ||
      !Inc->hasNUses(TestCurrent ? 1 : 2) || (!TestCurrent && Test != Inc))
    return false;

  auto *Step = cast<ConstantInt>(Inc->getOperand(1));
  if (NativeRange) {
    // LSR may bias a zero-based induction by -Step to test the update.
    // Test the current value instead, avoiding a negative initializer. An
    // exact hit lets a compact CMPI replace the unsigned bound test.
    auto *Init = dyn_cast<ConstantInt>(Initial);
    if (!Init || TestCurrent || !Step->getValue().isStrictlyPositive() ||
        Init->getValue() != -Step->getValue() || !Bound->getValue().isIntN(7) ||
        !Bound->getValue().urem(Step->getValue()).isZero())
      return false;
    Phi->setIncomingValue(1 - Back, ConstantInt::get(NativeTy, 0));
    Inc->dropPoisonGeneratingFlags();
    Cmp->setOperand(0, Phi);
    Cmp->setPredicate(L.contains(Br->getSuccessor(0)) ? ICmpInst::ICMP_NE
                                                      : ICmpInst::ICMP_EQ);
    return true;
  }
  if (!Step->isOne())
    return false;

  Value *TripCount;
  if (Masked) {
    // Distance from the first tested value modulo Mask+1, plus the exit
    // iteration. Even a full period fits because the mask is subword.
    IRBuilder<> Setup(L.getLoopPreheader()->getTerminator());
    Value *Limit = ConstantInt::get(NativeTy, Bound->getValue() - !TestCurrent);
    Value *Distance = Setup.CreateAnd(Setup.CreateSub(Limit, Initial), Mask);
    TripCount = Setup.CreateAdd(Distance, ConstantInt::get(NativeTy, 1));
  } else {
    auto *Init = dyn_cast<ConstantInt>(Initial);
    if (!Init)
      return false;
    // The pre-increment test executes one additional trip, including an
    // increment when the IV equals Bound.
    const APInt &Start = Init->getValue(), &End = Bound->getValue();
    bool Signed = Pred == ICmpInst::ICMP_SLT;
    if (Signed ? Start.sge(End) || (TestCurrent && End.isMaxSignedValue())
               : Start.uge(End) || (TestCurrent && End.isMaxValue()))
      return false;
    APInt Trips = End - Start + unsigned(TestCurrent);
    if (!Trips.isIntN(NativeTy->getBitWidth()))
      return false;
    TripCount =
        ConstantInt::get(NativeTy, Trips.trunc(NativeTy->getBitWidth()));
  }

  auto *Count = PHINode::Create(NativeTy, 2, "remaining", Phi->getIterator());
  IRBuilder<> B(Br);
  Value *Next = B.CreateSub(Count, ConstantInt::get(NativeTy, 1),
                            "remaining.next", /*HasNUW=*/true);
  Count->addIncoming(TripCount, Phi->getIncomingBlock(1 - Back));
  Count->addIncoming(Next, Latch);
  Value *Zero = ConstantInt::get(NativeTy, 0);
  Br->setCondition(L.contains(Br->getSuccessor(0))
                       ? B.CreateICmpNE(Next, Zero)
                       : B.CreateICmpEQ(Next, Zero));
  Cmp->eraseFromParent();
  if (Masked)
    Masked->eraseFromParent();
  Phi->removeIncomingValue(Back, false);
  Inc->eraseFromParent();
  Phi->eraseFromParent();
  return true;
}

// Type promotion can leave a zero-extended load feeding a narrow sign test.
// A signed load serves the test and the nonnegative edge directly, provided
// all other uses discard the high bits.
static bool useSignedLoadForBranch(BasicBlock &BB, IntegerType *Ty) {
  auto *Br = dyn_cast<CondBrInst>(BB.getTerminator());
  if (!Br || Br->getSuccessor(0) == Br->getSuccessor(1))
    return false;
  auto *Cmp = dyn_cast<ICmpInst>(Br->getCondition());
  if (!Cmp)
    return false;
  auto *Bound = dyn_cast<ConstantInt>(Cmp->getOperand(1));
  auto *Trunc = dyn_cast<TruncInst>(Cmp->getOperand(0));
  if (!Bound || !Trunc || !Trunc->hasOneUse())
    return false;
  bool Negative = Cmp->getPredicate() == ICmpInst::ICMP_SLT && Bound->isZero();
  if (!Negative &&
      !(Cmp->getPredicate() == ICmpInst::ICMP_SGT && Bound->isMinusOne()))
    return false;
  auto *Ext = dyn_cast<ZExtInst>(Trunc->getOperand(0));
  if (!Ext || Ext->getType() != Ty || Ext->getSrcTy() != Trunc->getType() ||
      (!Bound->getType()->isIntegerTy(8) && !Bound->getType()->isIntegerTy(16)))
    return false;
  auto *Load = dyn_cast<LoadInst>(Ext->getOperand(0));
  if (!Load || !Load->isSimple() || !Load->hasOneUse() ||
      Load->getParent() != &BB)
    return false;
  bool HasEdgeUse = false;
  for (Use &U : Ext->uses()) {
    if (U.getUser() == Trunc)
      continue;
    if (auto *Phi = dyn_cast<PHINode>(U.getUser())) {
      if (Phi->getParent() != Br->getSuccessor(Negative) ||
          Phi->getIncomingBlock(U) != &BB)
        return false;
      HasEdgeUse = true;
      continue;
    }
    auto *And = dyn_cast<BinaryOperator>(U.getUser());
    if (!And || And->getOpcode() != Instruction::And)
      return false;
    auto *Mask = dyn_cast<ConstantInt>(And->getOperand(1));
    if (!Mask || !Mask->getValue().isIntN(Bound->getBitWidth()))
      return false;
  }
  if (!HasEdgeUse)
    return false;
  IRBuilder<> B(Ext);
  // The branch and the edge use must observe the same bits even for undef.
  Value *Sample = B.CreateFreeze(Load);
  Trunc->replaceAllUsesWith(Sample);
  Trunc->eraseFromParent();
  Ext->replaceAllUsesWith(B.CreateSExt(Sample, Ty));
  Ext->eraseFromParent();
  return true;
}

// A sliding window often uses a sample both immediately and on the next
// iteration. Carry the already extended sample instead of extending it again.
static bool carryExtendedLoad(PHINode &Phi, BasicBlock *Latch,
                              IntegerType *Ty) {
  if (!Latch || Phi.getNumIncomingValues() != 2 || !Phi.hasOneUse() ||
      (!Phi.getType()->isIntegerTy(8) && !Phi.getType()->isIntegerTy(16)))
    return false;
  auto *Ext = dyn_cast<CastInst>(*Phi.user_begin());
  if (!Ext || !isa<SExtInst, ZExtInst>(Ext) || Ext->getType() != Ty ||
      Ext->getParent() != Phi.getParent())
    return false;
  unsigned Back = Phi.getBasicBlockIndex(Latch);
  auto *First = dyn_cast<LoadInst>(Phi.getIncomingValue(1 - Back));
  auto *Next = dyn_cast<LoadInst>(Phi.getIncomingValue(Back));
  if (!First || !First->hasOneUse() || !First->isSimple() || !Next ||
      !Next->hasNUses(2) || !Next->isSimple() || Next->getParent() != Latch)
    return false;
  for (User *U : Next->users()) {
    auto *Wide = dyn_cast<CastInst>(U);
    if (!Wide || Wide->getOpcode() != Ext->getOpcode() ||
        Wide->getType() != Ty || Wide->getParent() != Latch ||
        (isa<ZExtInst>(Wide) && Wide->hasNonNeg()))
      continue;
    IRBuilder<> B(First->getNextNode());
    Value *Initial = B.CreateCast(Ext->getOpcode(), First, Ty);
    auto *Carry = PHINode::Create(Ty, 2, "sample", Phi.getIterator());
    Carry->addIncoming(Initial, Phi.getIncomingBlock(1 - Back));
    Carry->addIncoming(Wide, Latch);
    Ext->replaceAllUsesWith(Carry);
    Ext->eraseFromParent();
    Phi.eraseFromParent();
    return true;
  }
  return false;
}

// Add/subtract, bitwise operations and selections preserve their low bits
// independently of the upper bits. Keep a closed recurrence at native
// width when its narrow result is observed only outside the loop. Otherwise
// legalization can normalize every update instead of just the loop result.
// With PreserveRange, every operation also preserves zero upper bits. This
// permits logical right shifts and narrow observations inside the recurrence:
// normalize the inputs once, rather than masking each trip around the loop.
static bool widenNarrowRecurrences(Function &F, const LoopInfo &LI,
                                   const DominatorTree &DT,
                                   bool PreserveRange = false) {
  unsigned NativeBits = F.getDataLayout().getPointerSizeInBits();
  auto CanWiden = [&](Instruction *I) {
    if (isa<PHINode, SelectInst>(I) || I->isBitwiseLogicOp())
      return true;
    if (I->getOpcode() == Instruction::LShr)
      return PreserveRange;
    unsigned Opcode = I->getOpcode();
    if (Opcode != Instruction::Shl && Opcode != Instruction::Add &&
        Opcode != Instruction::Sub && Opcode != Instruction::Mul)
      return false;
    // Low-bit recurrences may have unspecified upper bits in their count;
    // zero-preserving recurrences can also safely widen a variable count.
    if (!PreserveRange)
      return Opcode != Instruction::Shl || isa<ConstantInt>(I->getOperand(1));
    if (I->hasNoUnsignedWrap())
      return true;

    // No-wrap flags are one proof, not a required syntactic shape. Use the
    // common overflow/known-bit analysis for masked, bounded and otherwise
    // provably nonwrapping arithmetic as well. Query the original narrow
    // operands, at the original instruction, before constructing wider IR.
    SimplifyQuery SQ(F.getDataLayout(), &DT, nullptr, I,
                     /*UseInstrInfo=*/true, /*CanUseUndef=*/false);
    Value *LHS = I->getOperand(0), *RHS = I->getOperand(1);
    switch (Opcode) {
    case Instruction::Add:
      return computeOverflowForUnsignedAdd(LHS, RHS, SQ) ==
             OverflowResult::NeverOverflows;
    case Instruction::Sub:
      return computeOverflowForUnsignedSub(LHS, RHS, SQ) ==
             OverflowResult::NeverOverflows;
    case Instruction::Mul:
      return computeOverflowForUnsignedMul(LHS, RHS, SQ) ==
             OverflowResult::NeverOverflows;
    case Instruction::Shl: {
      APInt MaxShift = computeKnownBits(RHS, SQ).getMaxValue();
      unsigned LeadingZeros = computeKnownBits(LHS, SQ).countMinLeadingZeros();
      return MaxShift.ult(I->getType()->getIntegerBitWidth()) &&
             MaxShift.ule(LeadingZeros);
    }
    default:
      llvm_unreachable("unexpected recurrence arithmetic");
    }
  };
  SmallVector<PHINode *, 16> Roots;
  for (Loop *L : LI.getLoopsInPreorder())
    for (PHINode &Phi : L->getHeader()->phis())
      if ((Phi.getType()->isIntegerTy(8) || Phi.getType()->isIntegerTy(16)) &&
          Phi.getType()->getIntegerBitWidth() < NativeBits)
        Roots.push_back(&Phi);
  SmallPtrSet<Instruction *, 32> Removed;
  bool Changed = false;
  for (PHINode *Root : Roots) {
    if (Removed.contains(Root))
      continue;
    Loop *L = LI.getLoopFor(Root->getParent());
    Type *NarrowTy = Root->getType();
    SmallVector<Instruction *, 16> Nodes{Root};
    SmallPtrSet<Instruction *, 32> Seen;
    Seen.insert(Root);
    bool Eligible = true, HasArithmetic = false, HasExitUse = false;
    for (unsigned N = 0; N < Nodes.size() && Eligible; ++N) {
      Instruction *I = Nodes[N];
      HasArithmetic |= isa<BinaryOperator>(I) && L->contains(I);
      auto Collect = [&](Instruction *Next) {
        if (Next && Next->getType() == NarrowTy && CanWiden(Next) &&
            Seen.insert(Next).second)
          Nodes.push_back(Next);
      };
      for (Value *V : I->operand_values()) {
        auto *Operand = dyn_cast<Instruction>(V);
        // Do not insert extensions after a value-producing terminator.
        if (Operand && Operand->isTerminator())
          Eligible = false;
        Collect(Operand);
      }
      for (User *U : I->users()) {
        auto *Use = dyn_cast<Instruction>(U);
        bool NarrowObservation =
            PreserveRange && Use && isa<TruncInst, ZExtInst>(Use);
        if (!Use || (!CanWiden(Use) && !NarrowObservation && L->contains(Use)))
          Eligible = false;
        else if (CanWiden(Use) && Use->getType() == NarrowTy)
          Collect(Use);
        else
          HasExitUse = true;
      }
      if (Nodes.size() > 32)
        Eligible = false;
    }
    if (!Eligible || !HasArithmetic || !HasExitUse)
      continue;

    Type *WideTy = IntegerType::get(F.getContext(), NativeBits);
    Value *Placeholder = PoisonValue::get(WideTy);
    DenseMap<Value *, Value *> Wide;
    for (Instruction *I : Nodes) {
      Instruction *New;
      if (auto *Phi = dyn_cast<PHINode>(I))
        New = PHINode::Create(WideTy, Phi->getNumIncomingValues(),
                              I->getName() + ".wide", I->getIterator());
      else if (auto *Select = dyn_cast<SelectInst>(I))
        New =
            SelectInst::Create(Select->getCondition(), Placeholder, Placeholder,
                               I->getName() + ".wide", I->getIterator());
      else
        New = BinaryOperator::Create(cast<BinaryOperator>(I)->getOpcode(),
                                     Placeholder, Placeholder,
                                     I->getName() + ".wide", I->getIterator());
      // The original overflow flags describe the narrow operation, not this
      // recurrence whose upper bits are deliberately unspecified.
      New->setDebugLoc(I->getDebugLoc());
      Wide[I] = New;
    }
    auto Extend = [&](Value *V) -> Value * {
      if (auto *Existing = Wide.lookup(V))
        return Existing;
      // A bounded recurrence needs zero upper bits. Otherwise either extension
      // preserves the low bits; sign extension keeps negative ADDIs cheap.
      if (auto *C = dyn_cast<ConstantInt>(V))
        return Wide[V] = ConstantInt::get(
                   WideTy, PreserveRange ? C->getValue().zext(NativeBits)
                                         : C->getValue().sext(NativeBits));
      IRBuilder<> Builder(F.getContext());
      if (auto *Def = dyn_cast<Instruction>(V))
        Builder.SetInsertPoint(Def->getParent(), std::next(Def->getIterator()));
      else
        Builder.SetInsertPoint(&*F.getEntryBlock().getFirstInsertionPt());
      return Wide[V] = Builder.CreateZExt(V, WideTy);
    };
    for (Instruction *I : Nodes) {
      auto *New = cast<Instruction>(Wide.lookup(I));
      if (auto *Phi = dyn_cast<PHINode>(I)) {
        auto *NewPhi = cast<PHINode>(New);
        for (unsigned N = 0; N < Phi->getNumIncomingValues(); ++N)
          NewPhi->addIncoming(Extend(Phi->getIncomingValue(N)),
                              Phi->getIncomingBlock(N));
      } else if (auto *Select = dyn_cast<SelectInst>(I)) {
        New->setOperand(1, Extend(Select->getTrueValue()));
        New->setOperand(2, Extend(Select->getFalseValue()));
      } else {
        New->setOperand(0, Extend(I->getOperand(0)));
        New->setOperand(1, Extend(I->getOperand(1)));
      }
      for (Use &U : make_early_inc_range(I->uses()))
        if (!Seen.contains(cast<Instruction>(U.getUser()))) {
          IRBuilder<> Builder(cast<Instruction>(U.getUser()));
          U.set(Builder.CreateTrunc(New, NarrowTy));
        }
    }
    for (Instruction *I : Nodes) {
      Removed.insert(I);
      I->dropAllReferences();
    }
    for (Instruction *I : Nodes)
      I->eraseFromParent();
    Changed = true;
  }
  return Changed;
}

// Prove a complete overwrite along a short, unconditional path. Stop at any
// other memory access: even a load from a global may alias the stored pointer.
static bool overwritesBeforeObservation(BasicBlock *BB, const StoreInst &Store) {
  SmallPtrSet<BasicBlock *, 8> Visited;
  while (BB && Visited.size() < 8 && Visited.insert(BB).second) {
    for (Instruction &I : *BB) {
      if (auto *Next = dyn_cast<StoreInst>(&I))
        return Next->isSimple() &&
               Next->getPointerOperand() == Store.getPointerOperand() &&
               Next->getValueOperand()->getType() ==
                   Store.getValueOperand()->getType();
      if (I.mayReadOrWriteMemory() ||
          (!I.isTerminator() &&
           !isGuaranteedToTransferExecutionToSuccessor(&I)))
        return false;
    }
    auto *Br = dyn_cast<UncondBrInst>(BB->getTerminator());
    BB = Br ? Br->getSuccessor(0) : nullptr;
  }
  return false;
}

// Only sink computations wholly owned by the store. In particular, a pure
// call may move to fewer paths, but a reading, throwing or convergent call may
// not. Shared operands stay where they are and retain their existing uses.
static void collectStoreComputation(Value *V, BasicBlock *BB,
                                   SmallVectorImpl<Instruction *> &Slice,
                                   unsigned Depth = 0) {
  auto *I = dyn_cast<Instruction>(V);
  if (Depth == 8 || Slice.size() > 8 || !I || I->getParent() != BB ||
      !I->hasOneUse() || isa<PHINode, AllocaInst>(I) ||
      I->mayReadOrWriteMemory() || I->mayHaveSideEffects() || I->isTerminator())
    return;
  if (auto *Call = dyn_cast<CallBase>(I))
    if (Call->isConvergent() || Call->cannotDuplicate() ||
        Call->hasOperandBundles())
      return;
  for (Value *Operand : I->operand_values())
    collectStoreComputation(Operand, BB, Slice, Depth + 1);
  Slice.push_back(I);
}

// Avoid computing a default value on arms which immediately replace it.
// Keep this bounded: duplicating a small value tree onto at most two edges
// is useful for a register-poor target; large-scale store PRE belongs in DSE.
static bool sinkPartiallyDeadStores(Function &F) {
  SmallVector<StoreInst *> Stores;
  for (BasicBlock &BB : F) {
    Instruction *Term = BB.getTerminator();
    if (!isa<SwitchInst, CondBrInst>(Term))
      continue;
    Instruction *Prev = Term->getPrevNode();
    while (Prev && Prev->isDebugOrPseudoInst())
      Prev = Prev->getPrevNode();
    auto *Store = dyn_cast_or_null<StoreInst>(Prev);
    if (Store && Store->isSimple())
      Stores.push_back(Store);
  }
  bool Changed = false;
  for (StoreInst *Store : Stores) {
    BasicBlock *BB = Store->getParent();
    SmallPtrSet<BasicBlock *, 8> Seen;
    SmallVector<BasicBlock *> Live;
    unsigned Dead = 0;
    bool Eligible = true;
    for (BasicBlock *Succ : successors(BB)) {
      // Unique edges make splitting and PHI updates straightforward.
      if (Succ == BB || Succ->isEHPad() || !Seen.insert(Succ).second) {
        Eligible = false;
        break;
      }
      if (overwritesBeforeObservation(Succ, *Store))
        ++Dead;
      else
        Live.push_back(Succ);
    }
    if (!Eligible || !Dead || Live.empty() || Live.size() > 2 ||
        Dead < Live.size() || (F.hasOptSize() && Live.size() > 1))
      continue;
    SmallVector<Instruction *> Slice;
    collectStoreComputation(Store->getValueOperand(), BB, Slice);
    // A lone store is unlikely to pay for splitting an edge. Avoid excessive
    // duplication even in speed builds.
    if (Slice.size() < 3 || Slice.size() > 8)
      continue;
    Slice.push_back(Store);
    for (BasicBlock *Succ : Live) {
      BasicBlock *Edge =
          SplitEdge(BB, Succ, nullptr, nullptr, nullptr, "store.needed");
      ValueToValueMapTy Map;
      for (Instruction *I : Slice) {
        Instruction *Clone = I->clone();
        RemapInstruction(Clone, Map, RF_IgnoreMissingLocals);
        Clone->insertBefore(Edge->getTerminator()->getIterator());
        Map[I] = Clone;
      }
    }
    Value *StoredValue = Store->getValueOperand();
    Store->eraseFromParent();
    RecursivelyDeleteTriviallyDeadInstructions(StoredValue);
    Changed = true;
  }
  return Changed;
}

// A loop may need p + C while an exit needs p. Keep only the adjusted pointer
// across calls in the loop, then recover p with one ADDI at the exit. This
// avoids preserving two registers for two forms of the same address.
static bool shortenLoopPointerLifetimes(Function &F, const DominatorTree &DT,
                                        const LoopInfo &LI) {
  const DataLayout &DL = F.getDataLayout();
  bool Changed = false;
  for (Loop *L : LI.getLoopsInPreorder()) {
    BasicBlock *Preheader = L->getLoopPreheader();
    if (!Preheader)
      continue;
    bool HasCall = llvm::any_of(L->blocks(), [](BasicBlock *BB) {
      return llvm::any_of(*BB, [](Instruction &I) {
        return isa<CallInst>(I) && !isa<IntrinsicInst>(I);
      });
    });
    if (!HasCall)
      continue;
    for (Instruction &I : *Preheader) {
      auto *GEP = dyn_cast<GetElementPtrInst>(&I);
      if (!GEP || !GEP->getType()->isPointerTy())
        continue;
      APInt Offset(DL.getIndexTypeSizeInBits(GEP->getType()), 0);
      if (!GEP->accumulateConstantOffset(DL, Offset) || Offset.isZero() ||
          !(-Offset).isSignedIntN(8))
        continue;
      Value *Base = GEP->getPointerOperand();
      if (!isa<Argument, Instruction>(Base) || isa<AllocaInst>(Base))
        continue;
      if (!llvm::any_of(GEP->users(), [L](User *U) {
            auto *Use = dyn_cast<Instruction>(U);
            return Use && L->contains(Use);
          }))
        continue;
      BasicBlock *Exit = nullptr;
      SmallVector<Use *> Uses;
      bool Eligible = true;
      for (Use &U : Base->uses()) {
        auto *User = dyn_cast<Instruction>(U.getUser());
        if (!User || User == GEP)
          continue;
        if (L->contains(User)) {
          Eligible = false;
          break;
        }
        if (!DT.dominates(L->getHeader(), User->getParent()))
          continue;
        if (isa<PHINode>(User) || User->getParent()->isEHPad() ||
            (Exit && Exit != User->getParent())) {
          Eligible = false;
          break;
        }
        Exit = User->getParent();
        Uses.push_back(&U);
      }
      if (!Eligible || Uses.empty())
        continue;
      // Do not let an inbounds assumption on the adjusted pointer introduce
      // poison into a use of the original, possibly still valid pointer.
      GEP->setNoWrapFlags(GEPNoWrapFlags::none());
      auto *IndexTy = DL.getIndexType(GEP->getType());
      auto *Original = GetElementPtrInst::Create(
          Type::getInt8Ty(F.getContext()), GEP,
          {ConstantInt::get(IndexTy, -Offset)}, "address.recovered",
          Exit->getFirstInsertionPt());
      for (Use *U : Uses)
        U->set(Original);
      Changed = true;
    }
  }
  return Changed;
}

// LSR sometimes carries two addresses with the same base and stride even
// though one is only needed on an exit path. Recover that address there,
// rather than keeping a second register and updating it every iteration.
static bool sinkParallelPointer(Loop &L, const DataLayout &DL) {
  BasicBlock *Entry = L.getLoopPreheader(), *Latch = L.getLoopLatch();
  if (!Entry || !Latch)
    return false;
  for (PHINode &Phi : L.getHeader()->phis()) {
    if (!Phi.getType()->isPointerTy() || Phi.getNumIncomingValues() != 2 ||
        !Phi.hasNUses(2))
      continue;
    auto *Start =
        dyn_cast<GetElementPtrInst>(Phi.getIncomingValueForBlock(Entry));
    auto *Step =
        dyn_cast<GetElementPtrInst>(Phi.getIncomingValueForBlock(Latch));
    if (!Start || !Step || !Step->hasOneUse() ||
        Step->getPointerOperand() != &Phi)
      continue;
    Use &U = Phi.use_begin()->getUser() == Step ? *std::next(Phi.use_begin())
                                                : *Phi.use_begin();
    auto *Consumer = cast<Instruction>(U.getUser());
    BasicBlock *At = Consumer->getParent();
    if (auto *Join = dyn_cast<PHINode>(Consumer))
      At = Join->getIncomingBlock(U);
    if (L.contains(At) || At->isEHPad() ||
        At->getFirstInsertionPt() == At->end())
      continue;
    unsigned Bits = DL.getIndexTypeSizeInBits(Phi.getType());
    APInt Offset(Bits, 0), Stride(Bits, 0);
    if (!Start->accumulateConstantOffset(DL, Offset) ||
        !Step->accumulateConstantOffset(DL, Stride))
      continue;
    for (PHINode &Base : L.getHeader()->phis()) {
      if (&Base == &Phi || Base.getType() != Phi.getType() ||
          Base.getNumIncomingValues() != 2)
        continue;
      auto *Init =
          dyn_cast<GetElementPtrInst>(Base.getIncomingValueForBlock(Entry));
      auto *Next =
          dyn_cast<GetElementPtrInst>(Base.getIncomingValueForBlock(Latch));
      APInt Bias(Bits, 0), Increment(Bits, 0);
      if (!Init || !Next ||
          Init->getPointerOperand() != Start->getPointerOperand() ||
          Next->getPointerOperand() != &Base ||
          !Init->accumulateConstantOffset(DL, Bias) ||
          !Next->accumulateConstantOffset(DL, Increment) ||
          Increment != Stride || !(Offset - Bias).isSignedIntN(8) ||
          !llvm::any_of(Base.users(), [&](User *V) {
            return V != Next && L.contains(cast<Instruction>(V));
          }))
        continue;
      // A no-wrap promise on the retained pointer need not hold for the
      // discarded recurrence. Don't propagate its poison to the exit.
      Init->setNoWrapFlags(GEPNoWrapFlags::none());
      Next->setNoWrapFlags(GEPNoWrapFlags::none());
      IRBuilder<> B(At, At->getFirstInsertionPt());
      U.set(B.CreateGEP(B.getInt8Ty(), &Base, B.getInt(Offset - Bias),
                        "address.exit"));
      Phi.removeIncomingValue(Latch, false);
      Step->eraseFromParent();
      Phi.eraseFromParent();
      RecursivelyDeleteTriviallyDeadInstructions(Start);
      return true;
    }
  }
  return false;
}

// LSR can choose an induction pointer biased toward several uses after the
// loop. Subword accesses cannot fold that bias on RISC-C, so carry their actual
// address instead. Only rebase when all non-update uses inside the loop share
// the same constant offset; this removes work without adding a live pointer.
static bool rebaseLoopPointers(Function &F, const LoopInfo &LI) {
  const DataLayout &DL = F.getDataLayout();
  bool Changed = false;
  for (Loop *L : LI.getLoopsInPreorder()) {
    BasicBlock *Header = L->getHeader();
    BasicBlock *Preheader = L->getLoopPreheader();
    BasicBlock *Latch = L->getLoopLatch();
    if (!Preheader || !Latch)
      continue;
    for (PHINode &Phi : make_early_inc_range(Header->phis())) {
      if (!Phi.getType()->isPointerTy() || Phi.getNumIncomingValues() != 2)
        continue;
      auto *Step =
          dyn_cast<GetElementPtrInst>(Phi.getIncomingValueForBlock(Latch));
      unsigned Bits = DL.getIndexTypeSizeInBits(Phi.getType());
      APInt Stride(Bits, 0);
      if (!Step || Step->getPointerOperand() != &Phi ||
          !Step->accumulateConstantOffset(DL, Stride))
        continue;
      APInt Bias(Bits, 0);
      bool Eligible = true, HasAccess = false;
      for (User *U : Phi.users()) {
        auto *I = dyn_cast<Instruction>(U);
        if (!I || I == Step || !L->contains(I))
          continue;
        auto *GEP = dyn_cast<GetElementPtrInst>(I);
        APInt Offset(Bits, 0);
        if (!GEP || GEP->getPointerOperand() != &Phi ||
            !GEP->accumulateConstantOffset(DL, Offset) || Offset.isZero() ||
            !Offset.isSignedIntN(8) || (!Bias.isZero() && Offset != Bias)) {
          Eligible = false;
          break;
        }
        Bias = Offset;
        for (User *GU : GEP->users()) {
          Type *AccessTy = nullptr;
          if (auto *Load = dyn_cast<LoadInst>(GU))
            AccessTy = Load->getType();
          else if (auto *Store = dyn_cast<StoreInst>(GU))
            if (Store->getPointerOperand() == GEP)
              AccessTy = Store->getValueOperand()->getType();
          HasAccess |=
              AccessTy && AccessTy->isIntegerTy() &&
              AccessTy->getIntegerBitWidth() < DL.getPointerSizeInBits();
        }
      }
      // Other uses of the updated pointer must not need an extra adjustment
      // on the backedge. Exit uses are recovered separately below.
      for (User *U : Step->users())
        if (auto *I = dyn_cast<Instruction>(U))
          if (I != &Phi && L->contains(I))
            Eligible = false;
      // An exit PHI would need recovery on its incoming edge. If that edge
      // also has a backedge successor, the adjustment stays in the hot loop.
      for (Instruction *Old :
           {static_cast<Instruction *>(&Phi), static_cast<Instruction *>(Step)})
        for (Use &U : Old->uses())
          if (auto *ExitPhi = dyn_cast<PHINode>(U.getUser()))
            if (ExitPhi != &Phi && L->contains(ExitPhi->getIncomingBlock(U)))
              Eligible = false;
      if (!Eligible || !HasAccess)
        continue;

      IRBuilder<> Builder(Preheader->getTerminator());
      Type *ByteTy = Builder.getInt8Ty();
      Value *Initial =
          Builder.CreateGEP(ByteTy, Phi.getIncomingValueForBlock(Preheader),
                            Builder.getInt(Bias), "address.initial");
      auto *Address = PHINode::Create(Phi.getType(), 2, "address.rebased",
                                      Phi.getIterator());
      Builder.SetInsertPoint(Step);
      Value *Next = Builder.CreateGEP(ByteTy, Address, Builder.getInt(Stride),
                                      "address.next");
      Address->addIncoming(Initial, Preheader);
      Address->addIncoming(Next, Latch);

      auto ReplaceUses = [&](Instruction *Old, Value *New) {
        for (Use &U : make_early_inc_range(Old->uses())) {
          auto *I = cast<Instruction>(U.getUser());
          if (I == &Phi || I == Step)
            continue;
          if (auto *GEP = dyn_cast<GetElementPtrInst>(I)) {
            APInt Offset(Bits, 0);
            if (GEP->getPointerOperand() == Old &&
                GEP->accumulateConstantOffset(DL, Offset)) {
              Builder.SetInsertPoint(GEP);
              Value *Rebased =
                  Builder.CreateGEP(ByteTy, New, Builder.getInt(Offset - Bias),
                                    "address.adjusted");
              GEP->replaceAllUsesWith(Rebased);
              GEP->eraseFromParent();
              continue;
            }
          }
          if (auto *ExitPhi = dyn_cast<PHINode>(I))
            Builder.SetInsertPoint(
                ExitPhi->getIncomingBlock(U)->getTerminator());
          else
            Builder.SetInsertPoint(I);
          U.set(Builder.CreateGEP(ByteTy, New, Builder.getInt(-Bias),
                                  "address.recovered"));
        }
      };
      // Do not carry the old inbounds/no-wrap assumptions to biased pointers.
      ReplaceUses(&Phi, Address);
      ReplaceUses(Step, Next);
      Phi.dropAllReferences();
      Step->eraseFromParent();
      Phi.eraseFromParent();
      Changed = true;
    }
  }
  return Changed;
}

// Carry an address which the previous iteration already calculated. Generic
// GVN deliberately avoids PRE of GEPs and loop backedges; on RISC-C, repeating
// the scale and add is expensive because indexed addressing has no scale.
static bool reuseLoopAddresses(const DominatorTree &DT, const LoopInfo &LI) {
  bool Changed = false;
  for (Loop *L : LI.getLoopsInPreorder()) {
    BasicBlock *Header = L->getHeader();
    BasicBlock *Preheader = L->getLoopPreheader();
    BasicBlock *Latch = L->getLoopLatch();
    if (!Preheader || !Latch)
      continue;
    SmallVector<GetElementPtrInst *, 4> Candidates;
    auto Collect = [&](BasicBlock *BB) {
      for (Instruction &I : *BB)
        if (auto *GEP = dyn_cast<GetElementPtrInst>(&I))
          Candidates.push_back(GEP);
    };
    Collect(Header);
    // A top-tested loop keeps the index PHI in the header but uses it in
    // the body. Only speculate the flag-free address, never its loads.
    if (L->isLoopExiting(Header))
      if (auto *Br = dyn_cast<CondBrInst>(Header->getTerminator()))
        for (BasicBlock *Body : successors(Br))
          if (L->contains(Body) && Body != Header &&
              Body->getSinglePredecessor() == Header && DT.dominates(Body, Latch))
            Collect(Body);
    for (GetElementPtrInst *GEP : Candidates) {
      PHINode *Index = nullptr;
      unsigned IndexOp = 0;
      bool Eligible = true;
      for (unsigned Op = 0; Op < GEP->getNumOperands(); ++Op) {
        Value *V = GEP->getOperand(Op);
        if (L->isLoopInvariant(V))
          continue;
        auto *Phi = dyn_cast<PHINode>(V);
        if (Index || !Phi || Phi->getParent() != Header ||
            Phi->getNumIncomingValues() != 2) {
          Eligible = false;
          break;
        }
        Index = Phi;
        IndexOp = Op;
      }
      if (!Eligible || !Index)
        continue;
      Value *BackIndex = Index->getIncomingValueForBlock(Latch);
      if (!isa<Instruction>(BackIndex))
        continue;
      GetElementPtrInst *BackGEP = nullptr;
      for (User *U : BackIndex->users()) {
        auto *Other = dyn_cast<GetElementPtrInst>(U);
        if (!Other || Other == GEP || Other->getType() != GEP->getType() ||
            Other->getSourceElementType() != GEP->getSourceElementType() ||
            Other->getNumOperands() != GEP->getNumOperands() ||
            !DT.dominates(Other, Latch->getTerminator()))
          continue;
        bool Match = true;
        for (unsigned Op = 0; Op < GEP->getNumOperands(); ++Op)
          Match &= Other->getOperand(Op) ==
                   (Op == IndexOp ? BackIndex : GEP->getOperand(Op));
        if (Match) {
          BackGEP = Other;
          break;
        }
      }
      if (!BackGEP)
        continue;
      auto *Initial = cast<GetElementPtrInst>(GEP->clone());
      Initial->setOperand(IndexOp, Index->getIncomingValueForBlock(Preheader));
      Initial->insertBefore(Preheader->getTerminator()->getIterator());
      auto *Address = PHINode::Create(GEP->getType(), 2, "address.carried",
                                      Header->begin());
      Address->addIncoming(Initial, Preheader);
      Address->addIncoming(BackGEP, Latch);
      // Different inbounds/no-wrap proofs must not introduce poison on a
      // path where the original address calculation was defined.
      Initial->setNoWrapFlags(GEPNoWrapFlags::none());
      BackGEP->setNoWrapFlags(GEPNoWrapFlags::none());
      GEP->replaceAllUsesWith(Address);
      GEP->eraseFromParent();
      Changed = true;
    }
  }
  return Changed;
}

// In a scanning loop the common case can be a whole interval, with a
// switch distinguishing individual terminators. Test the interval first
// when it proves that every dispatch on the way to the latch is bypassed.
static bool prioritizeScanRange(Loop &L) {
  BasicBlock *Head = L.getHeader(), *Latch = L.getLoopLatch();
  auto *Switch = dyn_cast<SwitchInst>(Head->getTerminator());
  if (!Switch || !Latch || Latch == Head || Latch->hasAddressTaken() ||
      !Switch->getNumCases() || Switch->getMetadata(LLVMContext::MD_prof))
    return false;
  Value *Key = Switch->getCondition();
  auto *Ext = dyn_cast<ZExtInst>(Key);
  auto *Load = dyn_cast<LoadInst>(Ext ? Ext->getOperand(0) : Key);
  if (!Load || Load->getParent() != Head)
    return false;
  auto *Br = dyn_cast<CondBrInst>(Latch->getTerminator());
  if (!Br || Br->getMetadata(LLVMContext::MD_prof) ||
      L.contains(Br->getSuccessor(0)) == L.contains(Br->getSuccessor(1)))
    return false;
  unsigned Back = Br->getSuccessor(0) == Head ? 0 : 1;
  auto *Cmp = dyn_cast<ICmpInst>(Br->getCondition());
  if (!Cmp || !Cmp->isUnsigned() || !Cmp->hasOneUse() ||
      Cmp->getParent() != Latch)
    return false;
  auto *Limit = dyn_cast<ConstantInt>(Cmp->getOperand(1));
  if (!Limit)
    return false;
  auto Pred = Back ? Cmp->getInversePredicate() : Cmp->getPredicate();
  ConstantRange Range =
      ConstantRange::makeExactICmpRegion(Pred, Limit->getValue());
  BinaryOperator *Add = nullptr;
  if (Cmp->getOperand(0) != Key) {
    Add = dyn_cast<BinaryOperator>(Cmp->getOperand(0));
    if (!Add || Add->getOpcode() != Instruction::Add ||
        Add->getOperand(0) != Key || !isa<ConstantInt>(Add->getOperand(1)))
      return false;
    Range = Range.subtract(cast<ConstantInt>(Add->getOperand(1))->getValue());
  }
  if (Range.isWrappedSet() || Range.isEmptySet() || Range.isFullSet())
    return false;
  for (auto Case : Switch->cases())
    if (Range.contains(Case.getCaseValue()->getValue()) ||
        L.contains(Case.getCaseSuccessor()))
      return false;

  BasicBlock *Guard = Switch->getDefaultDest();
  if (Guard != Latch) {
    // The backedge must take the unequal arm, with or without a mask.
    auto *Test = dyn_cast<CondBrInst>(Guard->getTerminator());
    if (!Test || Guard->getSinglePredecessor() != Head ||
        Test->getMetadata(LLVMContext::MD_prof))
      return false;
    auto *Eq = dyn_cast<ICmpInst>(Test->getCondition());
    if (!Eq || !Eq->isEquality() ||
        Test->getSuccessor(Eq->getPredicate() == ICmpInst::ICMP_EQ) != Latch)
      return false;
    auto *Delimiter = dyn_cast<ConstantInt>(Eq->getOperand(1));
    if (!Delimiter)
      return false;
    if (Eq->getOperand(0) != Key) {
      auto *And = dyn_cast<BinaryOperator>(Eq->getOperand(0));
      if (!And || And->getOpcode() != Instruction::And ||
          And->getOperand(0) != Key || !isa<ConstantInt>(And->getOperand(1)))
        return false;
      Range = Range.binaryAnd(
          ConstantRange(cast<ConstantInt>(And->getOperand(1))->getValue()));
    }
    if (Range.contains(Delimiter->getValue()))
      return false;
    for (Instruction &I : *Guard)
      if (I.mayHaveSideEffects() || isa<CallBase>(I))
        return false;
  }
  if (Latch->getSinglePredecessor() != (Guard == Latch ? Head : Guard))
    return false;

  // The latch has a unique path from the header through at most one
  // guard. In valid SSA all its inputs other than guard definitions
  // already dominate the switch or move with the latch in program order.
  auto Available = [&](Value *V) {
    auto *I = dyn_cast<Instruction>(V);
    return Guard == Latch || !I || I->getParent() != Guard;
  };
  for (Instruction &I : *Latch) {
    if (&I == Br)
      break;
    if (isa<PHINode, CallBase, AllocaInst>(I) || I.mayReadOrWriteMemory() ||
        !isSafeToSpeculativelyExecute(&I) ||
        !llvm::all_of(I.operands(), Available))
      return false;
  }
  // A guard result can also reach the backedge without a latch use.
  for (PHINode &Phi : Head->phis())
    if (!Available(Phi.getIncomingValueForBlock(Latch)))
      return false;

  BasicBlock *Dispatch = Head->splitBasicBlock(Switch, "scan.exit");
  Head->getTerminator()->eraseFromParent();
  BasicBlock *Exit = Br->getSuccessor(1 - Back);
  Br->setSuccessor(1 - Back, Dispatch);
  // The range test now controls a branch even for terminating keys.
  if (Add)
    Add->dropPoisonGeneratingFlags();
  Cmp->dropPoisonGeneratingFlags();
  Head->splice(Head->end(), Latch);
  UncondBrInst::Create(Exit, Latch);
  Head->replacePhiUsesWith(Latch, Head);
  return true;
}

// A shared return PHI can keep an immediate live around an entire loop. Give
// constant returns their own block so selection places the immediate directly
// in the return register, leaving scarce working registers for loop values.
static bool splitConstantReturns(Function &F) {
  bool Changed = false;
  for (BasicBlock &BB : make_early_inc_range(F)) {
    auto *Ret = dyn_cast<ReturnInst>(BB.getTerminator());
    if (!Ret || BB.size() != 2 || BB.hasAddressTaken())
      continue;
    auto *Phi = dyn_cast_or_null<PHINode>(Ret->getReturnValue());
    if (!Phi || Phi->getParent() != &BB || !Phi->hasOneUse())
      continue;
    DenseMap<ConstantInt *, BasicBlock *> Exits;
    for (unsigned I = Phi->getNumIncomingValues(); I-- != 0;) {
      auto *C = dyn_cast<ConstantInt>(Phi->getIncomingValue(I));
      if (!C || !C->getValue().isIntN(8) ||
          C->getBitWidth() > F.getDataLayout().getPointerSizeInBits())
        continue;
      BasicBlock *Pred = Phi->getIncomingBlock(I);
      Instruction *Br = Pred->getTerminator();
      if ((!isa<CondBrInst>(Br) && !isa<UncondBrInst>(Br)) ||
          llvm::count(successors(Pred), &BB) != 1)
        continue;
      BasicBlock *&Exit = Exits[C];
      if (!Exit) {
        Exit = BasicBlock::Create(F.getContext(), "return.constant", &F);
        ReturnInst::Create(F.getContext(), C, Exit)
            ->setDebugLoc(Ret->getDebugLoc());
      }
      Br->replaceSuccessorWith(&BB, Exit);
      Phi->removeIncomingValue(I, false);
      Changed = true;
    }
    if (Phi->getNumIncomingValues() == 0)
      BB.eraseFromParent();
    else if (Phi->getNumIncomingValues() == 1) {
      Phi->replaceAllUsesWith(Phi->getIncomingValue(0));
      Phi->eraseFromParent();
    }
  }
  return Changed;
}

namespace {
// Return the pointer tested on the non-null edge, independent of branch
// polarity. Both traversals must stop at the very same sentinel.
static Value *nonNullEdge(BasicBlock *From, BasicBlock *To) {
  auto *Br = dyn_cast<CondBrInst>(From->getTerminator());
  if (!Br)
    return nullptr;
  auto *Cmp = dyn_cast<ICmpInst>(Br->getCondition());
  if (!Cmp || !Cmp->isEquality() ||
      Br->getSuccessor(Cmp->getPredicate() == ICmpInst::ICMP_EQ) != To)
    return nullptr;
  for (unsigned I : {0u, 1u})
    if (isa<ConstantPointerNull>(Cmp->getOperand(I)))
      return Cmp->getOperand(1 - I);
  return nullptr;
}

// Keep the actual pointer provenance and address space, not just a
// numerical base+offset identity recovered through casts or ptrmask.
static PHINode *linkBase(LoadInst &Load, int64_t &Offset) {
  Value *P = Load.getPointerOperand();
  const DataLayout &DL = Load.getDataLayout();
  APInt Sum(DL.getIndexSizeInBits(0), 0);
  while (auto *GEP = dyn_cast<GetElementPtrInst>(P)) {
    if (!GEP->isInBounds() || !GEP->accumulateConstantOffset(DL, Sum))
      return nullptr;
    P = GEP->getPointerOperand();
  }
  Offset = Sum.getSExtValue();
  return dyn_cast<PHINode>(P);
}

// Fuse a read-only prefix walk with a following traversal which rewires
// each link to the previous node. Stop *before* the matching node and let
// the existing second loop finish the suffix with the accumulated prefix.
// This also handles reverse-append: the initial predecessor needn't be null.
static bool fuseLinkWalk(Loop &Update, const LoopInfo &LI,
                         const DominatorTree &DT) {
  BasicBlock *Body = Update.getHeader(), *Entry = Update.getLoopPreheader();
  auto *Next = dyn_cast_or_null<LoadInst>(nonNullEdge(Body, Body));
  if (Update.getNumBlocks() != 1 || !Entry || !Next ||
      Next->getParent() != Body || !Next->isSimple() ||
      !Next->getType()->isPointerTy() ||
      Next->getType()->getPointerAddressSpace() ||
      Next->getPointerAddressSpace())
    return false;
  Function &F = *Body->getParent();
  const DataLayout &DL = F.getDataLayout();
  Align Word(DL.getPointerSize());
  int64_t Offset;
  auto *Node = linkBase(*Next, Offset);
  if (!Node || Node->getParent() != Body || Node->getNumIncomingValues() != 2 ||
      Node->getIncomingValueForBlock(Body) != Next || Next->getAlign() < Word ||
      NullPointerIsDefined(&F))
    return false;
  StoreInst *Write = nullptr;
  for (Instruction &I : *Body) {
    if (I.hasMetadata(LLVMContext::MD_invariant_group) ||
        I.hasMetadata(LLVMContext::MD_invariant_load))
      return false;
    if (&I != Node && llvm::any_of(I.users(), [&](User *U) {
          return !Update.contains(cast<Instruction>(U));
        }))
      return false;
    if (auto *S = dyn_cast<StoreInst>(&I)) {
      if (Write || !S->isSimple() ||
          S->getPointerOperand() != Next->getPointerOperand() ||
          !Next->comesBefore(S) || S->getAlign() < Word)
        return false;
      Write = S;
    } else if (&I != Next &&
               !isa<PHINode, GetElementPtrInst, ICmpInst, CondBrInst>(I))
      return false;
  }
  auto *Prev = Write ? dyn_cast<PHINode>(Write->getValueOperand()) : nullptr;
  if (!Prev || Prev->getParent() != Body ||
      Prev->getIncomingValueForBlock(Body) != Node || !Prev->hasOneUse() ||
      !llvm::hasNItems(Body->phis(), 2))
    return false;
  auto *Done = Update.getUniqueExitBlock();
  if (!Done || Done->isEHPad() || Done->hasAddressTaken())
    return false;
  Value *Start = Node->getIncomingValueForBlock(Entry);
  Value *Seed = Prev->getIncomingValueForBlock(Entry);
  // The guard can have been eliminated when the search already proves
  // the head non-null. In that case introduce the missing empty-suffix edge.
  BasicBlock *Join = Entry;
  if (Entry->size() == 1 && Entry->getSinglePredecessor() &&
      nonNullEdge(Entry->getSinglePredecessor(), Entry) == Start)
    Join = Entry->getSinglePredecessor();
  bool Guarded = Join != Entry;
  if (!isa<UncondBrInst>(Entry->getTerminator()) || Entry->hasAddressTaken() ||
      Entry->isEHPad() || Join == Done || Join->hasAddressTaken() ||
      Join->isEHPad() ||
      (Guarded && !llvm::is_contained(successors(Join), Done)))
    return false;
  for (auto &I : *Join)
    if (!isa<PHINode, ICmpInst, CondBrInst, UncondBrInst>(I))
      return false;
  // A new bypass edge means Body no longer dominates Done. Only the
  // existing Body -> Done PHI operands may refer to this definition.
  for (Use &U : Node->uses()) {
    auto *I = cast<Instruction>(U.getUser());
    if (!Update.contains(I) && (!isa<PHINode>(I) || I->getParent() != Done ||
                                cast<PHINode>(I)->getIncomingBlock(U) != Body))
      return false;
  }
  for (auto &P : Done->phis()) {
    Value *V = P.getIncomingValueForBlock(Body);
    if (Guarded && P.getIncomingValueForBlock(Join) != (V == Node ? Seed : V))
      return false;
  }

  // Only type-based disambiguation is used: a same-iteration no-alias
  // result on two SSA addresses is not a proof across arbitrary iterations.
  TargetLibraryInfoImpl Impl(F.getParent()->getTargetTriple());
  TargetLibraryInfo TLI(Impl, &F);
  TypeBasedAAResult Types(F.hasFnAttribute(Attribute::SanitizeType));
  AAResults AA(TLI);
  AA.addAAResult(Types);
  struct Prefix {
    BasicBlock *Head, *Latch, *Init;
    PHINode *Cursor;
    LoadInst *Link;
  };
  SmallVector<Prefix, 2> Walks;
  for (auto *Pred : predecessors(Join)) {
    auto *Search = LI.getLoopFor(Pred);
    if (!Search || Search->getNumBlocks() != 2 || !isMustProgress(Search) ||
        Search->getUniqueExitBlock() != Join || !Search->getLoopLatch() ||
        !Search->getLoopPredecessor())
      return false;
    BasicBlock *Head = Search->getHeader(), *Latch = Search->getLoopLatch();
    if (Pred != Head)
      continue;
    BasicBlock *Init = Search->getLoopPredecessor();
    auto *Link = dyn_cast_or_null<LoadInst>(nonNullEdge(Latch, Head));
    if (!Link || Link->getParent() != Latch || !Link->isSimple() ||
        Link->getType() != Next->getType() || Link->getPointerAddressSpace() ||
        Link->getAlign() < Word || Latch->getSinglePredecessor() != Head ||
        !isa<CondBrInst>(Head->getTerminator()) ||
        !llvm::hasSingleElement(Head->phis()) ||
        (isa<Instruction>(Seed) &&
         !DT.dominates(cast<Instruction>(Seed), Init->getTerminator())))
      return false;
    auto &Cursor = *Head->phis().begin();
    int64_t LinkOffset;
    if (Cursor.getNumIncomingValues() != 2 ||
        Cursor.getIncomingValueForBlock(Init) != Start ||
        Cursor.getIncomingValueForBlock(Latch) != Link ||
        linkBase(*Link, LinkOffset) != &Cursor || LinkOffset != Offset)
      return false;
    // The only carried state is the cursor. Revisiting a node before a
    // match would repeat this pure predicate forever, contrary to
    // mustprogress. Distinct naturally aligned links cannot overlap.
    for (auto *BB : Search->blocks())
      for (Instruction &I : *BB) {
        if (I.hasMetadata(LLVMContext::MD_invariant_group) ||
            I.hasMetadata(LLVMContext::MD_invariant_load))
          return false;
        if (&I == &Cursor || &I == Link || isa<CondBrInst>(I))
          continue;
        // Exclude freeze, FP (including nondeterministic NaN payloads),
        // and any operation that can vary independently on a revisit.
        if (!I.getType()->isIntOrPtrTy() ||
            (I.getType()->isPointerTy() &&
             I.getType()->getPointerAddressSpace()) ||
            !llvm::all_of(I.operands(), [](Value *V) {
              return V->getType()->isIntOrPtrTy() &&
                     (!V->getType()->isPointerTy() ||
                      !V->getType()->getPointerAddressSpace()) &&
                     !isa<UndefValue>(V);
            }))
          return false;
        if (auto *Read = dyn_cast<LoadInst>(&I)) {
          if (!Read->isSimple() || Read->getPointerAddressSpace() ||
              !AA.isNoAlias(MemoryLocation::get(Read),
                            MemoryLocation::get(Write)))
            return false;
        } else if (!isa<GetElementPtrInst, ICmpInst, BinaryOperator, CastInst,
                        SelectInst>(I) ||
                   !isSafeToSpeculativelyExecute(&I))
          return false;
      }
    Walks.push_back({Head, Latch, Init, &Cursor, Link});
  }
  if (Walks.empty() || pred_size(Join) != 2 * Walks.size())
    return false;
  IRBuilder<> B(&*Join->getFirstInsertionPt());
  auto *Rest = B.CreatePHI(Node->getType(), 2 * Walks.size(), "walk.rest");
  auto *PrefixEnd = B.CreatePHI(Node->getType(), 2 * Walks.size(), "walk.last");
  for (auto [Head, Latch, Init, Cursor, Link] : Walks) {
    B.SetInsertPoint(&Head->front());
    auto *Prior = B.CreatePHI(Node->getType(), 2, "walk.prev");
    Prior->addIncoming(Seed, Init);
    Prior->addIncoming(Cursor, Latch);
    B.SetInsertPoint(Latch->getTerminator());
    B.CreateAlignedStore(Prior, Link->getPointerOperand(), Word);
    Rest->addIncoming(Cursor, Head);
    Rest->addIncoming(
        ConstantPointerNull::get(cast<PointerType>(Node->getType())), Latch);
    PrefixEnd->addIncoming(Prior, Head);
    PrefixEnd->addIncoming(Cursor, Latch);
  }
  Node->setIncomingValueForBlock(Entry, Rest);
  Prev->setIncomingValueForBlock(Entry, PrefixEnd);
  for (auto &P : Done->phis()) {
    Value *V = P.getIncomingValueForBlock(Body);
    if (!Guarded)
      P.addIncoming(V == Node ? PrefixEnd : V, Join);
    else if (V == Node)
      P.setIncomingValueForBlock(Join, PrefixEnd);
  }
  Instruction *Old = Join->getTerminator();
  B.SetInsertPoint(Old);
  B.CreateCondBr(B.CreateIsNull(Rest), Done, Guarded ? Entry : Body);
  Old->eraseFromParent();
  return true;
}

// LSR can leave a scaled base and several related indices live across the
// loop. A nonempty store stream already dereferences Base on every path to
// the dedicated exit. Reuse it there without carrying over any inbounds flags.
static bool reuseStoreBase(Value *Base, BasicBlock &Exit, ScalarEvolution &SE) {
  auto *Start = dyn_cast<GetElementPtrInst>(Base);
  if (!Start || Start->hasAllConstantIndices())
    return false;
  bool Changed = false;
  for (Instruction &I : make_early_inc_range(Exit)) {
    auto *GEP = dyn_cast<GetElementPtrInst>(&I);
    if (!GEP || GEP->getType() != Base->getType() ||
        GEP->getPointerOperand() == Base ||
        !llvm::any_of(GEP->users(), [GEP](User *U) {
          return getLoadStorePointerOperand(U) == GEP;
        }))
      continue;
    auto *Delta = dyn_cast<SCEVConstant>(
        SE.getMinusSCEV(SE.getSCEV(GEP), SE.getSCEV(Base)));
    if (!Delta)
      continue;
    IRBuilder<> B(GEP);
    Value *Ptr = B.CreatePtrAdd(Base, Delta->getValue(), "store.offset");
    GEP->replaceAllUsesWith(Ptr);
    RecursivelyDeleteTriviallyDeadInstructions(GEP);
    Changed = true;
  }
  return Changed;
}

// Compact ST has a signed seven-bit word displacement. After LSR a small
// fixed stream may cost fewer instructions fully unrolled, even at -Oz.
static bool compactStoreLoop(Loop &L, LoopInfo &LI, DominatorTree &DT,
                             ScalarEvolution &SE, AssumptionCache &AC) {
  BasicBlock *Latch = L.getLoopLatch(), *Exit = L.getUniqueExitBlock();
  if (!Exit || !L.isLoopSimplifyForm() || L.getNumBlocks() > 2 ||
      L.getExitingBlock() != L.getHeader() ||
      !hasSingleElement(L.getHeader()->phis()) ||
      hasUnrollTransformation(&L) != TM_Unspecified)
    return false;
  const DataLayout &DL = Latch->getDataLayout();
  auto *Ty = DL.getIntPtrType(Latch->getContext());
  unsigned Word = DL.getPointerSize();
  SmallVector<StoreInst *, 2> Stores;
  for (BasicBlock *BB : L.blocks())
    for (Instruction &I : *BB) {
      if (auto *S = dyn_cast<StoreInst>(&I)) {
        if (BB != Latch || S->isAtomic() || S->getPointerAddressSpace() != 0 ||
            S->getValueOperand()->getType() != Ty || S->getAlign() < Word ||
            !L.isLoopInvariant(S->getValueOperand()))
          return false;
        Stores.push_back(S);
      } else if (!isa<PHINode, GetElementPtrInst, ICmpInst, UncondBrInst,
                      CondBrInst>(I) &&
                 I.getOpcode() != Instruction::Add)
        return false;
    }
  if (Stores.empty())
    return false;
  unsigned Count = SE.getSmallConstantTripCount(&L);
  if (!Count || SE.getSmallConstantMaxTripCount(&L) != Count)
    return false;
  // A pre-tested loop visits the header once more than the store block.
  unsigned Trips = Count - (Latch != L.getHeader());
  // Extra stores must cost less than the counter setup, address add,
  // increment, compare and branch eliminated for a single recurrence.
  if (Trips < 2 || Stores.size() * (Trips - 1) >= 5)
    return false;

  Value *Base = nullptr;
  int64_t Low = INT64_MAX, High = INT64_MIN, Step = 0;
  for (StoreInst *S : Stores) {
    int64_t Offset;
    auto *GEP = dyn_cast<GetElementPtrInst>(
        GetPointerBaseWithConstantOffset(S->getPointerOperand(), Offset, DL));
    if (!GEP || Offset % Word || !L.isLoopInvariant(GEP->getPointerOperand()) ||
        (Base && Base != GEP->getPointerOperand()))
      return false;
    Base = GEP->getPointerOperand();
    auto *IV = dyn_cast<SCEVAddRecExpr>(SE.getSCEV(GEP));
    if (!IV || IV->getLoop() != &L || IV->getStart() != SE.getSCEV(Base))
      return false;
    auto *Stride = dyn_cast<SCEVConstant>(IV->getStepRecurrence(SE));
    if (!Stride || !Stride->getAPInt().isStrictlyPositive() ||
        (Step && Step != Stride->getAPInt().getSExtValue()))
      return false;
    Step = Stride->getAPInt().getSExtValue();
    Low = std::min(Low, Offset);
    High = std::max(High, Offset);
  }
  // Keep the stores within one stride, not several interleaved streams.
  if (High - Low >= Step || Step % Word || !isInt<7>(Low / Word) ||
      !isInt<7>((High + Step * (Trips - 1)) / Word))
    return false;

  bool Changed = reuseStoreBase(Base, *Exit, SE);
  UnrollLoopOptions Options{};
  Options.Count = Count;
  auto Result = UnrollLoop(&L, Options, &LI, &SE, &DT, &AC, nullptr, nullptr,
                           /*PreserveLCSSA=*/false);
  return Changed || Result != LoopUnrollResult::Unmodified;
}

static bool prepare(Function &F) {
  bool Changed = simplifyUnsignedSquareOverflow(F);
  Changed |= widenNarrowRangeChecks(F);
  Changed |= sinkPartiallyDeadStores(F);
  // Build loop analyses after store sinking and do CFG rewrites last.
  DominatorTree DT(F);
  LoopInfo LI(DT);
  if (!F.hasOptSize() && !F.hasFnAttribute(Attribute::Cold)) {
    for (Loop *L : LI.getLoopsInPreorder())
      if (fuseLinkWalk(*L, LI, DT)) {
        Changed = true;
        LI.releaseMemory();
        DT.recalculate(F);
        LI.analyze(DT);
        break;
      }
  }
  auto *NativeTy = F.getDataLayout().getIntPtrType(F.getContext());
  for (BasicBlock &BB : F)
    Changed |= useSignedLoadForBranch(BB, NativeTy);
  for (Loop *L : LI.getLoopsInPreorder()) {
    Changed |= simplifyLoopCounter(*L, NativeTy);
    BasicBlock *Latch = L->getLoopLatch();
    for (PHINode &Phi : make_early_inc_range(L->getHeader()->phis()))
      Changed |= carryExtendedLoad(Phi, Latch, NativeTy);
  }
  Changed |= widenNarrowRecurrences(F, LI, DT);
  Changed |= widenNarrowRecurrences(F, LI, DT, /*PreserveRange=*/true);
  Changed |= shortenLoopPointerLifetimes(F, DT, LI);
  if (!F.hasOptSize())
    for (Loop *L : LI.getLoopsInPreorder())
      Changed |= sinkParallelPointer(*L, F.getDataLayout());
  Changed |= rebaseLoopPointers(F, LI);
  Changed |= reuseLoopAddresses(DT, LI);
  if (!F.hasOptSize())
    for (Loop *L : LI.getLoopsInPreorder())
      if (L->isInnermost())
        Changed |= prioritizeScanRange(*L);
  if (F.hasOptSize() && !LI.empty()) {
    TargetLibraryInfoImpl Impl(F.getParent()->getTargetTriple());
    TargetLibraryInfo TLI(Impl, &F);
    AssumptionCache AC(F);
    ScalarEvolution SE(F, TLI, AC, DT, LI);
    for (Loop *L : LI.getLoopsInPreorder())
      if (L->isInnermost())
        Changed |= compactStoreLoop(*L, LI, DT, SE, AC);
  }
  Changed |= splitConstantReturns(F);
  return Changed;
}

class RISCCPrepareLegacy : public FunctionPass {
public:
  static char ID;
  RISCCPrepareLegacy() : FunctionPass(ID) {}
  bool runOnFunction(Function &F) override {
    return !skipFunction(F) && prepare(F);
  }
};
} // namespace
char RISCCPrepareLegacy::ID = 0;
INITIALIZE_PASS(RISCCPrepareLegacy, "riscc-prepare",
                "RISC-C code generation preparation", false, false)
FunctionPass *llvm::createRISCCPrepareLegacyPass() {
  return new RISCCPrepareLegacy();
}
PreservedAnalyses RISCCPreparePass::run(Function &F,
                                        FunctionAnalysisManager &) {
  return prepare(F) ? PreservedAnalyses::none() : PreservedAnalyses::all();
}
