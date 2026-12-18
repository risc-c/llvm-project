//===-- RISCCMachineScheduler.cpp - Load scheduling -------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "RISCCInstrInfo.h"
#include "RISCCSubtarget.h"
#include "RISCCTargetMachine.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/CodeGen/AntiDepBreaker.h"
#include "llvm/CodeGen/LivePhysRegs.h"
#include "llvm/CodeGen/MachineFrameInfo.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include "llvm/CodeGen/MachineScheduler.h"
#include "llvm/CodeGen/PseudoSourceValue.h"
#include "llvm/CodeGen/RegisterClassInfo.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Support/MathExtras.h"

using namespace llvm;

void RISCCSubtarget::adjustSchedDependency(SUnit *Def, int, SUnit *Use, int,
                                          SDep &Dep,
                                          const TargetSchedModel *) const {
  // An adjacent load into R0 both stalls the consumer and prevents folding.
  // Give this edge an extra cycle of priority, not a mandatory delay slot.
  if (Dep.getKind() == SDep::Data && Dep.getReg() == RISCC::R0 &&
      Use->getInstr() && Use->getInstr()->isConditionalBranch() &&
      Def->getInstr()->mayLoad() &&
      tuneBranchFold(Def->getInstr()->getMF()->getFunction()))
    Dep.setLatency(Dep.getLatency() + 1);
}

namespace {
// Recognize a small closed diamond, including a direct edge to its join.
// Unique predecessors prevent removing work needed by an outside path.
static MachineBasicBlock *findClosedJoin(
    MachineBasicBlock &MBB, SmallVectorImpl<MachineBasicBlock *> &Arms) {
  assert(MBB.succ_size() == 2);
  auto Chain = [&](MachineBasicBlock *BB) {
    SmallVector<MachineBasicBlock *, 4> Blocks;
    while (BB != &MBB && Blocks.size() < 4 && !is_contained(Blocks, BB)) {
      Blocks.push_back(BB);
      if (BB->succ_size() != 1)
        break;
      BB = *BB->succ_begin();
    }
    return Blocks;
  };
  auto A = Chain(*MBB.succ_begin());
  auto B = Chain(*std::next(MBB.succ_begin()));
  MachineBasicBlock *Join = nullptr;
  for (auto *BB : A)
    if (is_contained(B, BB)) {
      Join = BB;
      break;
    }
  if (!Join || Join->pred_size() != 2)
    return nullptr;
  for (const auto &Path : {A, B}) {
    MachineBasicBlock *Previous = &MBB;
    for (auto *BB : Path) {
      if (BB == Join) {
        if (!Join->isPredecessor(Previous))
          return nullptr;
        break;
      }
      if (BB->pred_size() != 1 || *BB->pred_begin() != Previous)
        return nullptr;
      Arms.push_back(BB);
      Previous = BB;
    }
  }

  auto OutsideEntry = [](const MachineBasicBlock *MBB) {
    return MBB->isEntryBlock() || MBB->hasAddressTaken() || MBB->isEHPad() ||
           MBB->isInlineAsmBrIndirectTarget();
  };
  if (OutsideEntry(Join) || llvm::any_of(Arms, OutsideEntry))
    return nullptr;
  return Join;
}

static void refreshDiamond(MachineBasicBlock &MBB, MachineBasicBlock &Join,
                           ArrayRef<MachineBasicBlock *> Arms) {
  recomputeLiveIns(Join);
  for (auto *BB : llvm::reverse(Arms))
    recomputeLiveIns(*BB);
  recomputeLiveIns(MBB);
  recomputeLivenessFlags(Join);
  for (auto *BB : Arms)
    recomputeLivenessFlags(*BB);
  recomputeLivenessFlags(MBB);
}

// Fill a load-to-branch gap with work from a common successor. Only move
// operations needed on both paths, with no intervening operand use or change.
// This includes private register restores and independent immediate updates.
// No instruction is duplicated or speculated.
static void hoistCommonWork(MachineBasicBlock &MBB) {
  auto &MF = *MBB.getParent();
  const auto &STI = MF.getSubtarget<RISCCSubtarget>();
  const auto &TRI = *STI.getRegisterInfo();
  if (MBB.succ_size() != 2)
    return;
  auto Branch = MBB.getFirstTerminator();
  if (Branch == MBB.end() || !Branch->isConditionalBranch() ||
      !Branch->readsRegister(RISCC::R0, &TRI))
    return;
  unsigned Gap = 0, Needed = 0;
  for (auto I = Branch; I != MBB.begin();) {
    MachineInstr &MI = *--I;
    if (MI.isDebugInstr())
      continue;
    if (MI.modifiesRegister(RISCC::R0, &TRI)) {
      // Branches consume saved R0 flags in Execute, just like ordinary
      // register operands. Only a load needs an intervening instruction;
      // ALU/shift/multiply flags are available at Execute completion.
      Needed = MI.mayLoad() ? 1 : 0;
      break;
    }
    if (++Gap == 1)
      return;
  }
  if (Gap >= Needed)
    return;

  SmallVector<MachineBasicBlock *, 6> Arms;
  auto *Join = findClosedJoin(MBB, Arms);
  if (!Join)
    return;
  bool Changed = false;
  for (auto I = Join->begin(); I != Join->end() && Gap < Needed;) {
    MachineInstr &Work = *I++;
    const bool IsAdd = Work.getOpcode() == RISCC::ADDI ||
                       Work.getOpcode() == RISCC::ADDI32;
    const bool IsLoad = Work.getOpcode() == RISCC::LD ||
                        Work.getOpcode() == RISCC::LD32;
    if ((!IsAdd && !IsLoad) || Work.getFlag(MachineInstr::FrameSetup) ||
        Work.getFlag(MachineInstr::FrameDestroy))
      continue;
    Register Dst = Work.getOperand(0).getReg();
    Register Base = Work.getOperand(1).getReg();
    if (Dst == RISCC::R0 || Dst == RISCC::R7)
      continue;
    const FixedStackPseudoSourceValue *Slot = nullptr;
    if (IsAdd) {
      if (Base != Dst)
        continue;
    } else {
      if (!Join->isReturnBlock() || Base != RISCC::R7 ||
          Work.memoperands().size() != 1 ||
          !Work.memoperands()[0]->isUnordered())
        continue;
      Slot = dyn_cast_or_null<FixedStackPseudoSourceValue>(
          Work.memoperands()[0]->getPseudoValue());
      if (!Slot || Work.memoperands()[0]->getOffset() != 0 ||
          !llvm::any_of(MF.getFrameInfo().getCalleeSavedInfo(),
                       [&](const CalleeSavedInfo &Save) {
                         return !Save.isSpilledToReg() &&
                                Save.getReg() == Dst.asMCReg() &&
                                Save.getFrameIdx() == Slot->getFrameIndex();
                       }))
        continue;
    }
    auto CanCross = [&](const MachineInstr &MI) {
      // The call mask must explicitly establish preservation of an update's
      // register; an unmodelled call cannot be crossed.
      if (MI.isCall() && !llvm::any_of(MI.operands(), [](const auto &MO) {
            return MO.isRegMask();
          }))
        return false;
      if ((IsLoad && MI.isCall()) || MI.isInlineAsm() || MI.isCFIInstruction() ||
          (!MI.isCall() && MI.hasUnmodeledSideEffects()) ||
          MI.readsRegister(Dst, &TRI) ||
          MI.modifiesRegister(Dst, &TRI) || MI.modifiesRegister(Base, &TRI))
        return false;
      // Compiler spill slots do not alias program-visible memory. A spill
      // to the same private slot must nevertheless remain before its load.
      if (IsLoad && MI.mayStore())
        for (const auto *MMO : MI.memoperands())
          if (MMO->getPseudoValue() == Slot)
            return false;
      return IsAdd || !MI.mayStore() || !MI.memoperands_empty();
    };
    if (!llvm::all_of(make_range(Branch, MBB.end()), CanCross) ||
        !llvm::all_of(make_range(Join->instr_begin(), Work.getIterator()),
                      CanCross) ||
        !llvm::all_of(Arms, [&](auto *BB) { return llvm::all_of(*BB, CanCross); }))
      continue;
    MBB.splice(Branch, Join, Work.getIterator());
    ++Gap;
    Changed = true;
  }
  if (Changed)
    refreshDiamond(MBB, *Join, Arms);
}

// (a - b) + C can evaluate a + C while the second load completes. Do this
// after allocation: the dying first operand supplies the temporary, so the
// rewrite adds neither an instruction nor register pressure. Both loads stay
// in place, including volatile accesses.
static void reassociateLoadedSubtracts(MachineBasicBlock &MBB,
                                      MachineBasicBlock::iterator Begin,
                                      MachineBasicBlock::iterator End) {
  const auto &STI = MBB.getParent()->getSubtarget<RISCCSubtarget>();
  const auto &TII = *STI.getInstrInfo();
  for (auto I = Begin; I != End; ++I) {
    auto J = I;
    MachineInstr *Seq[4];
    unsigned Count = 0;
    for (; J != End && Count != 4; ++J)
      Seq[Count++] = &*J;
    if (Count != 4)
      break;
    MachineInstr &LoadA = *Seq[0], &LoadB = *Seq[1];
    MachineInstr &Sub = *Seq[2], &Add = *Seq[3];
    unsigned SubOp = TII.getNativeOpcode(RISCC::SUB);
    unsigned AddOp = TII.getNativeOpcode(RISCC::ADDI);
    unsigned LoadOp = TII.getNativeOpcode(RISCC::LD);
    if (LoadA.getOpcode() != LoadOp || LoadB.getOpcode() != LoadOp ||
        Sub.getOpcode() != SubOp || Add.getOpcode() != AddOp ||
        !Sub.getOperand(1).isKill() || !Add.getOperand(2).isImm())
      continue;
    Register Dst = Sub.getOperand(0).getReg();
    Register A = Sub.getOperand(1).getReg(), B = Sub.getOperand(2).getReg();
    if (A == B || A == RISCC::R7 || Dst == RISCC::R7 ||
        LoadA.getOperand(0).getReg() != A ||
        LoadB.getOperand(0).getReg() != B ||
        Add.getOperand(0).getReg() != Dst ||
        Add.getOperand(1).getReg() != Dst)
      continue;

    int64_t Imm = Add.getOperand(2).getImm();
    bool KillB = Sub.getOperand(2).isKill();
    Sub.setDesc(TII.get(AddOp));
    Sub.getOperand(0).setReg(A);
    Sub.getOperand(2).ChangeToImmediate(Imm);
    Sub.tieOperands(0, 1);
    Add.untieRegOperand(1);
    Add.setDesc(TII.get(SubOp));
    Add.getOperand(1).setReg(A);
    Add.getOperand(1).setIsKill(true);
    Add.getOperand(2).ChangeToRegister(B, false, false, KillB);
    // Modular reassociation does not preserve intermediate no-wrap flags.
    Sub.setFlags(0);
    Add.setFlags(0);
  }
}

// Rebase stores on an updated pointer, allowing the ADDI to fill an earlier
// load-use gap. Loads keep their original order and addresses, including
// volatile accesses. Stop at any other use or definition of the pointer.
static void advancePointerUpdates(MachineBasicBlock &MBB,
                                  MachineBasicBlock::iterator Begin,
                                  MachineBasicBlock::iterator End) {
  const auto &STI = MBB.getParent()->getSubtarget<RISCCSubtarget>();
  const auto &TRI = *STI.getRegisterInfo();
  for (auto I = Begin; I != End;) {
    MachineInstr &Add = *I++;
    if (Add.getOpcode() != RISCC::ADDI && Add.getOpcode() != RISCC::ADDI32)
      continue;
    Register Base = Add.getOperand(0).getReg();
    if (Base == RISCC::R7 || Base != Add.getOperand(1).getReg() ||
        Add.getFlag(MachineInstr::FrameSetup) ||
        Add.getFlag(MachineInstr::FrameDestroy))
      continue;

    int64_t Delta = Add.getOperand(2).getImm();
    SmallVector<MachineInstr *, 4> Stores;
    auto Position = Add.getIterator();
    // Keep the region's first instruction in place: scheduler iterators and
    // backwards liveness tracking refer to that boundary.
    while (Position != Begin && Position != std::next(Begin)) {
      auto Prev = std::prev(Position);
      MachineInstr &MI = *Prev;
      if (MI.isDebugInstr() || MI.isCall() || MI.isTerminator() ||
          MI.hasUnmodeledSideEffects() || MI.modifiesRegister(Base, &TRI))
        break;
      if (MI.readsRegister(Base, &TRI)) {
        if ((MI.getOpcode() != RISCC::ST && MI.getOpcode() != RISCC::ST32) ||
            !MI.getOperand(1).isReg() || MI.getOperand(1).getReg() != Base ||
            MI.getOperand(0).getReg() == Base || !MI.getOperand(2).isImm() ||
            !STI.isLegalWordOffset(MI.getOperand(2).getImm() - Delta))
          break;
        Stores.push_back(&MI);
      }
      Position = Prev;
    }
    if (Stores.empty())
      continue;
    for (MachineInstr *Store : Stores) {
      Store->getOperand(2).setImm(Store->getOperand(2).getImm() - Delta);
      Store->getOperand(1).setIsKill(false);
    }
    Add.getOperand(1).setIsKill(false);
    MBB.splice(Position, &MBB, Add.getIterator());
  }
}

// BasicAA can exhaust its lookup budget on loop-carried pointer PHIs.
// A pointer derived solely from incoming arguments cannot address an
// allocation local to this invocation. Check every possible origin, not
// just the incoming edge of the first PHI.
static bool independentStore(const MachineInstr &Load,
                             const MachineInstr &Store, BatchAAResults *AA) {
  const auto &L = **Load.memoperands_begin();
  const auto &S = **Store.memoperands_begin();
  if (L.getOffset() < 0 || S.getOffset() < 0)
    return false;
  if (!Load.mayAlias(AA, Store, /*UseTBAA=*/false))
    return true;
  if (!L.getValue() || !S.getValue() || L.getAddrSpace() || S.getAddrSpace())
    return false;
  const Value *Local = getUnderlyingObject(S.getValue());
  const Value *Other = L.getValue();
  if (!isa<AllocaInst>(Local)) {
    Local = getUnderlyingObject(L.getValue());
    Other = S.getValue();
  }
  if (!isa<AllocaInst>(Local))
    return false;
  SmallVector<const Value *, 4> Roots;
  getUnderlyingObjects(Other, Roots);
  return !Roots.empty() &&
         llvm::all_of(Roots, [](const Value *V) { return isa<Argument>(V); });
}

// Work backwards so each folded address becomes the in-place update for
// the preceding load. Leave both loads and both adds in their scheduled
// slots: only the copy disappears, and the final pointer value is unchanged.
static bool chainLoadAddresses(MachineBasicBlock &BB,
                               function_ref<bool(const MachineInstr &)> Plain) {
  const auto &STI = BB.getParent()->getSubtarget<RISCCSubtarget>();
  const auto &TRI = *STI.getRegisterInfo();
  unsigned Mov = STI.isRC32() ? RISCC::MOV32 : RISCC::MOV;
  unsigned Add = STI.isRC32() ? RISCC::ADDI32 : RISCC::ADDI;
  auto Width = [](const MachineInstr &MI) -> int64_t {
    switch (MI.getOpcode()) {
    case RISCC::LDB:
    case RISCC::LDBS:
    case RISCC::LDB32:
    case RISCC::LDBS32:
      return 1;
    case RISCC::LDH:
    case RISCC::LDHS:
      return 2;
    default:
      return 0;
    }
  };
  auto IsUpdate = [&](const MachineInstr &MI, Register R) {
    return MI.getOpcode() == Add && !MI.getFlags() &&
           MI.getOperand(0).getReg() == R && MI.getOperand(1).getReg() == R &&
           MI.getOperand(2).isImm() && isInt<8>(MI.getOperand(2).getImm());
  };
  bool Changed = false;
  for (auto I = BB.end(); I != BB.begin();) {
    --I;
    if (I->getOpcode() != Mov || !Plain(*I) || I->getFlags())
      continue;
    Register Tmp = I->getOperand(0).getReg(), Base = I->getOperand(1).getReg();
    if (Tmp == Base || Tmp == RISCC::R7 || Base == RISCC::R7 ||
        !STI.getGPRClass()->contains(Tmp) || !STI.getGPRClass()->contains(Base))
      continue;

    // Until the first add, reads of the original base are still valid.
    // The load must overwrite the temporary so no address escapes.
    auto J = std::next(I);
    unsigned Remaining = 16;
    auto Next = [&](Register R, bool AllowBaseReads = false) -> MachineInstr * {
      while (J != BB.end() && Remaining && Plain(*J)) {
        --Remaining;
        MachineInstr &MI = *J++;
        if (MI.readsRegister(R, &TRI) || MI.modifiesRegister(R, &TRI))
          return &MI;
        if (MI.modifiesRegister(Base, &TRI) ||
            (!AllowBaseReads && MI.readsRegister(Base, &TRI)))
          break;
      }
      return nullptr;
    };
    auto *First = Next(Tmp, true);
    if (!First || !IsUpdate(*First, Tmp))
      continue;
    auto *Load = Next(Tmp);
    if (!Load || !Width(*Load) || Load->getOperand(0).getReg() != Tmp ||
        Load->getOperand(1).getReg() != Tmp)
      continue;
    auto *Last = Next(Base);
    if (!Last || !IsUpdate(*Last, Base))
      continue;
    int64_t Delta =
        Last->getOperand(2).getImm() - First->getOperand(2).getImm();
    if (Delta != Width(*Load) && Delta != -Width(*Load))
      continue;
    auto *FinalLoad = Next(Base);
    if (!FinalLoad || Width(*FinalLoad) != Width(*Load) ||
        FinalLoad->getOperand(1).getReg() != Base)
      continue;

    // A copy may be the only cycle separating a load from its consumer.
    auto Prev = I;
    while (Prev != BB.begin() && std::prev(Prev)->isMetaInstruction())
      --Prev;
    if (Prev != BB.begin()) {
      auto &P = *std::prev(Prev);
      if (P.isBundled() ||
          (P.mayLoad() &&
           (P.getNumExplicitDefs() != 1 ||
            std::next(I)->readsRegister(P.getOperand(0).getReg(), &TRI))))
        continue;
    }
    First->getOperand(0).setReg(Base);
    First->getOperand(1).setReg(Base);
    Load->getOperand(1).setReg(Base);
    Last->getOperand(2).setImm(Delta);
    I = BB.erase(I);
    Changed = true;
  }
  return Changed;
}

// Register reuse can pin a literal load immediately before its use.
// If two literals are consumed in reverse order, exchange their values
// without changing the register occupied by either load slot.
static bool exchangeLiterals(MachineBasicBlock::iterator Last,
                             const LivePhysRegs &Live,
                             function_ref<bool(const MachineInstr &)> Plain) {
  auto &BB = *Last->getParent();
  const auto &TRI = *BB.getParent()->getSubtarget().getRegisterInfo();
  auto Literal = [&](const MachineInstr &I) {
    return I.getOpcode() == RISCC::LDPC && I.getOperand(1).isCPI() &&
           I.getOperand(0).isRenamable() && I.getOperand(0).getReg() != RISCC::R7 &&
           Plain(I);
  };
  auto SingleUse = [](MachineInstr &I, Register R) -> MachineOperand * {
    MachineOperand *Use = nullptr;
    for (auto &MO : I.uses())
      if (MO.isReg() && MO.getReg() == R) {
        if (Use || MO.isTied() || !MO.isRenamable())
          return nullptr;
        Use = &MO;
      }
    return Use;
  };
  if (Last == BB.begin() || std::prev(Last) == BB.begin())
    return false;
  auto Use = std::prev(Last), Late = std::prev(Use);
  if (!Literal(*Late) || !Plain(*Use) || !Plain(*Last))
    return false;
  Register B = Late->getOperand(0).getReg();
  auto *UB = SingleUse(*Use, B);
  if (!UB || Use->modifiesRegister(B, &TRI) || Last->readsRegister(B, &TRI) ||
      (Live.contains(B) && !Last->modifiesRegister(B, &TRI)))
    return false;
  auto Early = Late;
  for (unsigned N = 0; Early != BB.begin() && N < 6; ++N) {
    if (!Plain(*--Early) || Early->mayStore())
      break;
    if (!Literal(*Early))
      continue;
    Register A = Early->getOperand(0).getReg();
    auto *UA = SingleUse(*Last, A);
    if (!UA || (Live.contains(A) && !Last->modifiesRegister(A, &TRI)) ||
        std::any_of(std::next(Early), Last, [&](const MachineInstr &I) {
          return I.readsRegister(A, &TRI) || I.modifiesRegister(A, &TRI);
        }))
      continue;
    BB.splice(Early, &BB, Late);
    BB.splice(Use, &BB, Early);
    Early->getOperand(0).setReg(B);
    Late->getOperand(0).setReg(A);
    UA->setReg(B);
    UB->setReg(A);
    return true;
  }
  return false;
}

// Look for two exposed load latencies after normal scheduling. Moving a
// later load or S-register read into the first gap may require renaming
// the earlier, short-lived value that shares its destination. Keep the
// incoming operands of the first load and the final destination intact.
static void fillLoadGaps(MachineBasicBlock &BB, BatchAAResults *AA) {
  auto &MF = *BB.getParent();
  if (MF.getFunction().hasOptSize() ||
      !MF.getProperties().hasProperty(
          MachineFunctionProperties::Property::TracksLiveness))
    return;
  const auto &STI = MF.getSubtarget<RISCCSubtarget>();
  const auto &TRI = *STI.getRegisterInfo();
  const auto &TII = *STI.getInstrInfo();
  auto Plain = [&](const MachineInstr &I, bool AllowMove = false) {
    if ((I.isPseudo() && !(AllowMove && I.isMoveReg())) || I.isBundled() ||
        TII.isSchedulingBoundary(I, &BB, MF) || I.isCall() || I.isInlineAsm() ||
        I.hasUnmodeledSideEffects() || I.getNumImplicitOperands() ||
        I.peekDebugInstrNum() || I.getPreInstrSymbol() ||
        I.getPostInstrSymbol() || I.getFlag(MachineInstr::FrameSetup) ||
        I.getFlag(MachineInstr::FrameDestroy))
      return false;
    if (I.mayLoadOrStore() &&
        (!I.hasOneMemOperand() || I.mayLoad() == I.mayStore() ||
         I.hasOrderedMemoryRef() || (*I.memoperands_begin())->isAtomic()))
      return false;
    return llvm::none_of(I.operands(), [](const MachineOperand &MO) {
      return MO.isRegMask() || (MO.isReg() && (MO.isUndef() || MO.getSubReg() ||
                                               MO.isEarlyClobber()));
    });
  };
  auto Gap = [&](auto I) {
    return I->mayLoad() && I->getNumExplicitDefs() == 1 &&
           std::next(I) != BB.end() &&
           std::next(I)->readsRegister(I->getOperand(0).getReg(), &TRI);
  };
  bool Changed = false;
  // Rewrites leave the live set before First unchanged. Walk backwards
  // once so even a block with many candidates needs only one liveness scan.
  LivePhysRegs Live(TRI);
  Live.addLiveOuts(BB);
  for (auto First = BB.end(); First != BB.begin();) {
    --First;
    if (STI.isRC32())
      Changed |= exchangeLiterals(First, Live, Plain);
    Live.stepBackward(*First);
    if (!First->mayLoad() || !Plain(*First) || !Gap(First))
      continue;
    Register D = First->getOperand(0).getReg();
    if (!STI.getGPRClass()->contains(D) || D == RISCC::R7)
      continue;
    auto Use = std::next(First);
    // Limit live-range extension and the number of alias queries.
    constexpr unsigned LookAhead = 6;
    auto FindScratch = [&](MachineBasicBlock::iterator Last) -> Register {
      for (MCPhysReg R : *STI.getGPRClass())
        if (R != D && R != RISCC::R7 && Live.available(MF.getRegInfo(), R) &&
            (MF.getFrameInfo().isCalleeSavedInfoValid() ||
             !TRI.isCalleeSavedPhysReg(R, MF)) &&
            std::none_of(First, std::next(Last), [&](const MachineInstr &I) {
              return I.readsRegister(R, &TRI) || I.modifiesRegister(R, &TRI);
            }))
          return R;
      return Register();
    };
    // Sink a register-cache write into the next gap. Unlike pulling up
    // another load, this preserves memory order even for aliasing loads.
    if (Use->getOpcode() == RISCC::MTS && Plain(*Use)) {
      Register S = Use->getOperand(0).getReg();
      if (S == RISCC::S0 || S == RISCC::S1 || S == RISCC::S3)
        continue;
      bool Overwritten = false;
      unsigned Distance = 0;
      for (auto I = std::next(Use);
           I != BB.end() && Distance++ < LookAhead && Plain(*I); ++I) {
        if (I->readsRegister(S, &TRI) || I->modifiesRegister(S, &TRI) ||
            (!Overwritten && I->readsRegister(D, &TRI)))
          break;
        Overwritten |= I->modifiesRegister(D, &TRI);
        if (!Gap(I))
          continue;
        if (Overwritten) {
          auto &Def = First->getOperand(0);
          if (!Def.isRenamable() || Def.isTied())
            break;
          Register Tmp = FindScratch(I);
          if (!Tmp)
            break;
          // MTS is a target-generated transfer with an unrestricted GPR
          // input. Leave any address use of D in the load untouched.
          Def.setReg(Tmp);
          Use->getOperand(1).setReg(Tmp);
        }
        BB.splice(std::next(I), &BB, Use);
        Changed = true;
        break;
      }
      if (std::next(First) != Use)
        continue;
    }
    unsigned Distance = 0;
    for (auto C = Use; C != BB.end() && Distance++ < LookAhead && Plain(*C);
         ++C) {
      if (C == Use || C->getNumExplicitDefs() != 1 ||
          !(Gap(C) || C->getOpcode() == RISCC::MFS))
        continue;
      Register Out = C->getOperand(0).getReg();
      if (!STI.getGPRClass()->contains(Out) || Out == RISCC::R7 ||
          C->readsRegister(D, &TRI) || Gap(std::prev(C)))
        continue;
      bool Rename = D == Out;
      auto CanCross = [&](const MachineInstr &I) {
        if (C->mayLoad() && I.mayStore() && !independentStore(*C, I, AA))
          return false;
        for (auto &MO : C->uses())
          if (MO.isReg() && I.modifiesRegister(MO.getReg(), &TRI))
            return false;
        if (!Rename)
          return !I.readsRegister(Out, &TRI) && !I.modifiesRegister(Out, &TRI);
        for (auto &MO : I.operands())
          if (MO.isReg() && MO.getReg() == D && (&I != &*First || MO.isDef()) &&
              (!MO.isRenamable() || (&I == &*First && MO.isTied())))
            return false;
        return true;
      };
      if (!std::all_of(First, C, CanCross))
        continue;
      // A transfer alone cannot hide two stalls. Also move its dependent
      // arithmetic into a second gap if it commutes with the load chain.
      auto Work = std::next(C), Second = BB.end();
      if (!C->mayLoad()) {
        if (!Rename || Work == BB.end() || !Plain(*Work) ||
            Work->mayLoadOrStore() || Work->getNumOperands() != 3 ||
            Work->getNumExplicitDefs() != 1 ||
            Work->getOperand(0).getReg() != D || !Work->getOperand(1).isReg() ||
            Work->getOperand(1).getReg() != D || !Work->getOperand(2).isImm())
          continue;
        Second = Use;
        while (Second != C && !Gap(Second))
          ++Second;
        if (Second == C)
          continue;
      }
      if (Rename) {
        Register Tmp = FindScratch(C);
        if (!Tmp)
          continue;
        for (auto I = First; I != C; ++I)
          for (auto &MO : I->operands())
            if (MO.isReg() && MO.getReg() == D && (I != First || MO.isDef()))
              MO.setReg(Tmp);
      }
      BB.splice(Use, &BB, C);
      if (Second != BB.end())
        BB.splice(std::next(Second), &BB, Work);
      Changed = true;
      break;
    }
  }
  Changed |= chainLoadAddresses(BB, [&](const MachineInstr &MI) {
    return Plain(MI, /*AllowMove=*/true);
  });
  if (Changed)
    recomputeLivenessFlags(BB);
}

static bool diamondBarrier(const MachineInstr &MI) {
  return MI.isBundled() || MI.isCall() || MI.isInlineAsm() ||
         MI.isIndirectBranch() || (MI.isTerminator() && !MI.isBranch()) ||
         MI.isMetaInstruction() || MI.isDebugInstr() ||
         MI.hasUnmodeledSideEffects() || MI.getPreInstrSymbol() ||
         MI.getPostInstrSymbol() || MI.getFlag(MachineInstr::FrameSetup) ||
         MI.getFlag(MachineInstr::FrameDestroy) ||
         llvm::any_of(MI.operands(),
                      [](const MachineOperand &MO) { return MO.isRegMask(); });
}

// Both paths execute the same literal load. Use the branch itself to
// separate it from its consumer, before constant islands are placed.
static void hoistJoinLiteral(MachineBasicBlock &BB) {
  auto &MF = *BB.getParent();
  const auto &STI = MF.getSubtarget<RISCCSubtarget>();
  if (!STI.isRC32() || BB.succ_size() != 2)
    return;
  auto Branch = BB.getFirstTerminator();
  if (Branch == BB.end() || !Branch->isConditionalBranch())
    return;
  SmallVector<MachineBasicBlock *, 6> Arms;
  auto *Join = findClosedJoin(BB, Arms);
  if (!Join || Join->empty())
    return;
  auto Load = Join->begin();
  if (Load->getOpcode() != RISCC::LDPC || !Load->getOperand(1).isCPI() ||
      Load->getNumOperands() != 2 || !Load->hasOneMemOperand() ||
      Load->hasOrderedMemoryRef() || diamondBarrier(*Load) ||
      Load->peekDebugInstrNum())
    return;
  const auto *Mem = *Load->memoperands_begin();
  if (Mem->isAtomic() || !Mem->getPseudoValue() ||
      !Mem->getPseudoValue()->isConstantPool())
    return;
  const auto &TRI = *STI.getRegisterInfo();
  Register D = Load->getOperand(0).getReg();
  auto Use = std::next(Load);
  if (Use == Join->end() || diamondBarrier(*Use) || Use->isPseudo() ||
      !Use->readsRegister(D, &TRI) || D == RISCC::R7)
    return;
  // Keep the memory access order unchanged. In particular, an arm load
  // can itself feed the consumer and lose its separating instruction.
  auto Available = [&](Register R) {
    auto CanCross = [&](const MachineInstr &MI) {
      return !diamondBarrier(MI) && !MI.readsRegister(R, &TRI) &&
             !MI.modifiesRegister(R, &TRI) && !MI.mayLoadOrStore();
    };
    return std::all_of(Branch, BB.end(), CanCross) &&
           llvm::all_of(
               Arms, [&](auto *Arm) { return llvm::all_of(*Arm, CanCross); });
  };
  if (!Available(D)) {
    // Reuse the consumer's output only when it has no incoming value and
    // the original literal has no more users, including on successor edges.
    if (!Load->getOperand(0).isRenamable() || Use->getNumExplicitDefs() != 1 ||
        Use->getNumImplicitOperands() || Use->peekDebugInstrNum())
      return;
    Register R = Use->getOperand(0).getReg();
    if (!STI.getGPRClass()->contains(R) || R == RISCC::R7 ||
        Use->readsRegister(R, &TRI) || !Available(R))
      return;
    for (const auto &MO : Use->operands())
      if (MO.isReg() &&
          (MO.isTied() || MO.isUndef() || MO.getSubReg() ||
           MO.isEarlyClobber() || (MO.getReg() == D && !MO.isRenamable())))
        return;
    LivePhysRegs Live(TRI);
    Live.addLiveOuts(*Join);
    for (auto I = Join->end(); I != std::next(Use);)
      Live.stepBackward(*--I);
    if (Live.contains(D))
      return;
    Load->getOperand(0).setReg(R);
    for (auto &MO : Use->uses())
      if (MO.isReg() && MO.getReg() == D)
        MO.setReg(R);
  }
  BB.splice(Branch, Join, Load);
  refreshDiamond(BB, *Join, Arms);
}

// In a closed diamond, (A + B) + C at the join can become A + (B + C)
// when A is selected by the arms. Compute the common sum in a dying input
// during a load-use stall. Neither an extra register nor speculation is needed.
static void reassociateAcrossBranch(MachineBasicBlock &BB) {
  if (BB.succ_size() != 2)
    return;
  auto &MF = *BB.getParent();
  const auto &STI = MF.getSubtarget<RISCCSubtarget>();
  const auto &TRI = *STI.getRegisterInfo();
  auto Branch = BB.getFirstTerminator();
  if (Branch == BB.end() || !Branch->isConditionalBranch())
    return;

  // Use the last real stall. Earlier gaps require crossing more definitions
  // and would extend the lifetime of the partial sum further.
  auto Gap = Branch;
  while (Gap != BB.begin()) {
    auto Load = std::prev(Gap);
    if (Load->mayLoad() && !Load->isBundled() && !Load->isPseudo() &&
        !Load->mayStore() && !Load->isCall() && !Load->isInlineAsm() &&
        Load->getNumExplicitDefs() == 1 && Load->getOperand(0).isReg() &&
        STI.getGPRClass()->contains(Load->getOperand(0).getReg()) &&
        Gap->readsRegister(Load->getOperand(0).getReg(), &TRI))
      break;
    Gap = Load;
  }
  if (Gap == BB.begin())
    return;
  Register Loaded = std::prev(Gap)->getOperand(0).getReg();
  SmallVector<MachineBasicBlock *, 6> Arms;
  auto *Join = findClosedJoin(BB, Arms);
  if (!Join)
    return;

  unsigned Add = STI.getInstrInfo()->getNativeOpcode(RISCC::ADD);
  auto PlainAdd = [&](const MachineInstr &MI) {
    return MI.getOpcode() == Add && MI.getNumOperands() == 3 &&
           !MI.peekDebugInstrNum() &&
           !(MI.getFlags() & ~(MachineInstr::NoSWrap | MachineInstr::NoUWrap)) &&
           llvm::all_of(MI.operands(), [&](const MachineOperand &MO) {
             return MO.isReg() && STI.getGPRClass()->contains(MO.getReg()) &&
                    MO.getReg() != RISCC::R7 && !MO.getSubReg() &&
                    !MO.isUndef() && !MO.isTied() && !MO.isEarlyClobber();
           });
  };

  // Limit the search to short dependency chains near the join. Walk back
  // from the live-outs rather than trusting optional post-RA kill flags.
  auto End = Join->begin();
  for (unsigned N = 0; N != 8 && End != Join->end(); ++N, ++End)
    if (End->isTerminator() || diamondBarrier(*End))
      break;
  if (End == Join->begin())
    return;
  LivePhysRegs Live(TRI);
  Live.addLiveOuts(*Join);
  for (auto I = Join->end(); I != End;)
    Live.stepBackward(*--I);
  for (auto I = End; I != Join->begin(); Live.stepBackward(*I)) {
    auto Second = --I;
    if (Second == Join->begin() || !PlainAdd(*Second))
      continue;
    Register Dst = Second->getOperand(0).getReg();
    for (unsigned Op : {1u, 2u}) {
      Register Tmp = Second->getOperand(Op).getReg();
      Register C = Second->getOperand(3 - Op).getReg();
      if (Tmp == C || TRI.regsOverlap(Loaded, C) ||
          (Tmp != Dst && Live.contains(Tmp)))
        continue;
      auto First = Second;
      while (First != Join->begin()) {
        --First;
        if (First->modifiesRegister(Tmp, &TRI) ||
            First->readsRegister(Tmp, &TRI))
          break;
      }
      if (!PlainAdd(*First) || First->getOperand(0).getReg() != Tmp)
        continue;
      // Do not uncover a second load-use stall by removing the first add.
      if (First != Join->begin() && std::prev(First)->mayLoad())
        continue;
      for (unsigned Src : {1u, 2u}) {
        Register A = First->getOperand(Src).getReg();
        Register B = First->getOperand(3 - Src).getReg();
        if (A == Tmp || B == Tmp || A == B || A == C || B == C ||
            TRI.regsOverlap(Loaded, B) ||
            std::any_of(std::next(First), Second, [&](const MachineInstr &MI) {
              return MI.modifiesRegister(A, &TRI);
            }))
          continue;
        for (Register Sum : {C, B}) {
          if (Sum == RISCC::R0 || (Sum != Dst && Live.contains(Sum)) ||
              (!MF.getFrameInfo().isCalleeSavedInfoValid() &&
               TRI.isCalleeSavedPhysReg(Sum, MF)))
            continue;
          auto CanCross = [&](const MachineInstr &MI) {
            return !diamondBarrier(MI) && !MI.modifiesRegister(B, &TRI) &&
                   !MI.modifiesRegister(C, &TRI) && !MI.readsRegister(Sum, &TRI);
          };
          if (!std::all_of(Gap, BB.end(), CanCross) ||
              !llvm::all_of(Arms, [&](auto *Arm) {
                return llvm::all_of(*Arm, CanCross);
              }) ||
              !std::all_of(Join->begin(), First, CanCross) ||
              !std::all_of(std::next(First), Second, CanCross))
            continue;

          // Only the modular result is preserved, not either no-wrap proof.
          First->setFlags(0);
          Second->setFlags(0);
          First->getOperand(0).setReg(Sum);
          First->getOperand(1).setReg(B);
          First->getOperand(2).setReg(C);
          Second->getOperand(1).setReg(A);
          Second->getOperand(2).setReg(Sum);
          BB.splice(Gap, Join, First);
          refreshDiamond(BB, *Join, Arms);
          return;
        }
      }
    }
  }
}

// Rematerialized literals often reuse the same temporary for successive
// load/store pairs. Rename those false dependencies before scheduling, so an
// independent load can fill the previous load's latency without extra spills.
class RISCCPostScheduleDAG final : public ScheduleDAGMI {
  RegisterClassInfo RegClassInfo;
  std::unique_ptr<AntiDepBreaker> AntiDeps;
  MachineBasicBlock::iterator Cursor;
  unsigned Remaining = 0;
  unsigned PreviousEnd = 0;

public:
  explicit RISCCPostScheduleDAG(MachineSchedContext *C)
      : ScheduleDAGMI(C, std::make_unique<PostGenericScheduler>(C),
                      /*RemoveKillFlags=*/true) {
    RegClassInfo.runOnMachineFunction(*C->MF);
    AntiDeps.reset(createCriticalAntiDepBreaker(*C->MF, RegClassInfo));
  }

  void startBlock(MachineBasicBlock *MBB) override {
    hoistCommonWork(*MBB);
    ScheduleDAGMI::startBlock(MBB);
    AntiDeps->StartBlock(MBB);
    Cursor = MBB->end();
    Remaining = MBB->size();
    PreviousEnd = Remaining;
  }

  // Liveness is tracked backwards across calls, terminators and any regions
  // too small to schedule. Each instruction is observed exactly once.
  void enterRegion(MachineBasicBlock *MBB, MachineBasicBlock::iterator Begin,
                   MachineBasicBlock::iterator End, unsigned Count) override {
    while (Cursor != End)
      AntiDeps->Observe(*--Cursor, --Remaining, PreviousEnd);
    PreviousEnd = Remaining;
    ScheduleDAGMI::enterRegion(MBB, Begin, End, Count);
  }

  void schedule() override {
    unsigned Count = std::distance(RegionBegin, RegionEnd);
    reassociateLoadedSubtracts(*BB, RegionBegin, RegionEnd);
    advancePointerUpdates(*BB, RegionBegin, RegionEnd);
    buildSchedGraph(AA);
    AntiDeps->BreakAntiDependencies(SUnits, RegionBegin, RegionEnd, Remaining,
                                    DbgValues);
    // The normal scheduler rebuilds the graph with the renamed registers.
    ScheduleDAGMI::schedule();
    Cursor = RegionBegin;
    Remaining -= Count;
  }

  void finishBlock() override {
    AntiDeps->FinishBlock();
    fillLoadGaps(*BB, getAAForDep());
    ScheduleDAGMI::finishBlock();
  }

  void finalizeSchedule() override {
    ScheduleDAGMI::finalizeSchedule();
    // Both arms and the join must have their final physical register names.
    if (MF.getFunction().hasOptSize() || !MF.getRegInfo().tracksLiveness())
      return;
    for (auto &MBB : MF) {
      reassociateAcrossBranch(MBB);
      hoistJoinLiteral(MBB);
    }
  }
};
} // namespace

ScheduleDAGInstrs *
RISCCTargetMachine::createPostMachineScheduler(MachineSchedContext *C) const {
  return new RISCCPostScheduleDAG(C);
}
