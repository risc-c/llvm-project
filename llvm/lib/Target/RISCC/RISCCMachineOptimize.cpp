//===-- RISCCMachineOptimize.cpp - Machine SSA optimizations --------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
// Clean up machine SSA before allocation and redundant physical-register
// computations afterwards.
//===----------------------------------------------------------------------===//
#include "RISCCMachineOptimize.h"
#include "RISCCAffineRecovery.h"
#include "RISCCInstrInfo.h"
#include "RISCCMachineFunctionInfo.h"
#include "RISCCMatInt.h"
#include "RISCCSRegLiveness.h"
#include "RISCCSubtarget.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/PostOrderIterator.h"
#include "llvm/ADT/SCCIterator.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/CodeGen/LivePhysRegs.h"
#include "llvm/CodeGen/MachineBlockFrequencyInfo.h"
#include "llvm/CodeGen/MachineBranchProbabilityInfo.h"
#include "llvm/CodeGen/MachineConstantPool.h"
#include "llvm/CodeGen/MachineDominators.h"
#include "llvm/CodeGen/MachineFrameInfo.h"
#include "llvm/CodeGen/MachineFunctionPass.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachineLoopInfo.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include "llvm/CodeGen/PseudoSourceValue.h"
#include "llvm/CodeGen/TargetSchedule.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Instructions.h"
#include "llvm/InitializePasses.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Target/TargetMachine.h"

using namespace llvm;
#define DEBUG_TYPE "riscc-machine-optimize"

STATISTIC(NumConstantBranches, "Number of constant RISC-C branches folded");

namespace {
// A value copied to R0 for a branch may immediately enter another block that
// copies it again to a dead register. Produce it in R0, and move that existing
// second copy before its uses. In a two-block loop the old source is redefined
// on the backedge; only an exit may need its original physical assignment.
// An exit repair replaces the removed copy statically, and runs once rather
// than on every loop trip. No memory operation moves or changes its address.
static bool coalesceLoopBranchCopyPaths(MachineFunction &MF) {
  const auto &STI = MF.getSubtarget<RISCCSubtarget>();
  const MCRegister SP = STI.getStackPointer();
  const auto &TII = *STI.getInstrInfo();
  const auto &TRI = *STI.getRegisterInfo();
  const unsigned MoveOp = TII.getNativeOpcode(RISCC::MOV);
  auto IsBarrier = [](const MachineInstr &MI) {
    return MI.isDebugInstr() || MI.isCall() || MI.isInlineAsm() ||
           MI.isBundled() || MI.isCFIInstruction() ||
           MI.hasUnmodeledSideEffects() ||
           MI.getFlag(MachineInstr::FrameSetup) ||
           MI.getFlag(MachineInstr::FrameDestroy);
  };
  auto CanRename = [&](const MachineInstr &MI, const MachineOperand &MO,
                       Register To) {
    if (!MO.isRenamable() || MO.isImplicit() || MO.getSubReg() || MO.isUndef())
      return false;
    const auto *RC = MI.getRegClassConstraint(MI.getOperandNo(&MO), &TII, &TRI);
    return !RC || RC->contains(To);
  };
  bool Changed = false;
  for (MachineBasicBlock &MBB : MF) {
    if (MBB.succ_size() != 2 || MBB.isEHPad() || MBB.hasAddressTaken())
      continue;
    auto Branch = MBB.getFirstTerminator();
    if (Branch == MBB.end() || Branch == MBB.begin() ||
        !Branch->isConditionalBranch() ||
        !Branch->readsRegister(RISCC::R0, &TRI))
      continue;
    auto Copy = std::prev(Branch);
    if (Copy->getOpcode() != MoveOp || Copy->getNumOperands() != 2 ||
        Copy->getOperand(0).getReg() != RISCC::R0 ||
        Copy->getOperand(1).isUndef() || Copy->getOperand(1).getSubReg() ||
        IsBarrier(*Copy))
      continue;
    Register Src = Copy->getOperand(1).getReg();
    if (Src == RISCC::R0 || Src == SP ||
        !STI.getGPRClass()->contains(Src) || MBB.isLiveIn(Src))
      continue;
    MachineBasicBlock *Body = nullptr;
    bool Safe = true;
    for (MachineBasicBlock *Succ : MBB.successors())
      if (Succ->isLiveIn(Src)) {
        if (Body)
          Safe = false;
        Body = Succ;
      }
    if (!Safe || !Body || Body == &MBB || Body->pred_size() != 1 ||
        Body->succ_size() != 2 || !Body->isSuccessor(&MBB) || Body->isEHPad() ||
        Body->hasAddressTaken())
      continue;
    MachineBasicBlock *Exit = nullptr;
    for (MachineBasicBlock *Succ : Body->successors())
      if (Succ != &MBB)
        Exit = Succ;
    if (!Exit || Exit == Body || Exit->isEHPad() || Exit->hasAddressTaken())
      continue;
    bool Repair = Exit->isLiveIn(Src);
    // An inserted exit block must not intercept an unrelated fallthrough.
    if (Repair && !Body->isLayoutSuccessor(Exit))
      continue;

    MachineInstr *Def = nullptr;
    for (auto I = Copy; I != MBB.begin();) {
      MachineInstr &MI = *--I;
      if (IsBarrier(MI) || MI.isTerminator() ||
          MI.modifiesRegister(RISCC::R0, &TRI))
        break;
      if (MI.modifiesRegister(Src, &TRI)) {
        if (MI.getNumDefs() == 1 && MI.getOperand(0).isReg() &&
            MI.getOperand(0).getReg() == Src && !MI.getOperand(0).isTied() &&
            !MI.getOperand(0).isEarlyClobber() &&
            CanRename(MI, MI.getOperand(0), RISCC::R0))
          Def = &MI;
        break;
      }
      if (MI.readsRegister(RISCC::R0, &TRI))
        break;
    }
    if (!Def)
      continue;
    for (MachineInstr &MI :
         make_range(std::next(Def->getIterator()), Copy->getIterator()))
      for (const MachineOperand &MO : MI.operands())
        if (MO.isReg() && MO.getReg() == Src && !CanRename(MI, MO, RISCC::R0))
          Safe = false;
    // Only the conditional branch may observe the new R0 result here.
    for (MachineInstr &MI : make_range(Branch, MBB.end()))
      if (MI.readsRegister(Src, &TRI) || MI.modifiesRegister(Src, &TRI) ||
          MI.modifiesRegister(RISCC::R0, &TRI) || IsBarrier(MI))
        Safe = false;
    if (!Safe)
      continue;

    MachineInstr *Handoff = nullptr;
    Register Dst;
    for (MachineInstr &MI : *Body) {
      if (MI.getOpcode() != MoveOp || MI.getNumOperands() != 2 ||
          MI.getOperand(1).getReg() != Src || MI.getOperand(1).isUndef() ||
          MI.getOperand(1).getSubReg() || IsBarrier(MI))
        continue;
      Register R = MI.getOperand(0).getReg();
      if (R != Src && R != RISCC::R0 && R != SP &&
          STI.getGPRClass()->contains(R) && !Body->isLiveIn(R)) {
        Handoff = &MI;
        Dst = R;
        break;
      }
    }
    if (!Handoff)
      continue;
    bool SawHandoff = false;
    for (MachineInstr &MI : *Body) {
      if (&MI == Handoff) {
        SawHandoff = true;
        continue;
      }
      if (IsBarrier(MI) || MI.modifiesRegister(Src, &TRI) ||
          MI.modifiesRegister(Dst, &TRI) ||
          (!SawHandoff && MI.readsRegister(Dst, &TRI)))
        Safe = false;
      for (const MachineOperand &MO : MI.operands())
        if (MO.isReg() && MO.getReg() == Src && !CanRename(MI, MO, Dst))
          Safe = false;
    }
    if (!Safe)
      continue;

    Def->getOperand(0).setReg(RISCC::R0);
    Def->getOperand(0).setIsRenamable(true);
    for (MachineInstr &MI :
         make_range(std::next(Def->getIterator()), Copy->getIterator()))
      for (MachineOperand &MO : MI.operands())
        if (MO.isReg() && MO.getReg() == Src) {
          MO.setReg(RISCC::R0);
          MO.setIsRenamable(true);
        }
    Copy->eraseFromParent();
    for (MachineInstr &MI : *Body)
      if (&MI != Handoff)
        for (MachineOperand &MO : MI.operands())
          if (MO.isReg() && MO.getReg() == Src) {
            MO.setReg(Dst);
            MO.setIsRenamable(true);
          }
    Handoff->getOperand(1).setReg(RISCC::R0);
    Handoff->getOperand(1).setIsRenamable(true);
    Body->splice(Body->begin(), Body, Handoff->getIterator());
    Body->removeLiveIn(Src);
    Body->addLiveIn(RISCC::R0);
    Body->sortUniqueLiveIns();
    if (Repair) {
      MachineBasicBlock *Fix = MF.CreateMachineBasicBlock();
      MF.insert(std::next(Body->getIterator()), Fix);
      for (const auto &LiveIn : Exit->liveins())
        if (LiveIn.PhysReg != Src.asMCReg())
          Fix->addLiveIn(LiveIn);
      Fix->addLiveIn(Dst);
      Fix->sortUniqueLiveIns();
      Fix->addSuccessor(Exit);
      BuildMI(*Fix, Fix->end(), Handoff->getDebugLoc(), TII.get(MoveOp), Src)
          .addReg(Dst);
      Body->ReplaceUsesOfBlockWith(Exit, Fix);
      recomputeLivenessFlags(*Fix);
    }
    recomputeLivenessFlags(MBB);
    recomputeLivenessFlags(*Body);
    Changed = true;
  }
  return Changed;
}

// A loop may carry its branch value in another GPR while using R0 for short
// temporaries, then copy that value to R0 on every backedge. Swap the two
// allocations inside the loop. One entry copy replaces the repeated copy;
// the old carrier must be dead at the exit, so no exit repair is needed.
// This is a bijective rename, not an extension of a live range: pressure and
// instruction count do not increase, even for a one-iteration loop.
// The carrier must already be written in the loop, so the swap cannot
// introduce a new callee-saved clobber after prologue insertion.
static bool keepLoopBranchValueInR0(MachineFunction &MF) {
  const auto &STI = MF.getSubtarget<RISCCSubtarget>();
  const MCRegister SP = STI.getStackPointer();
  const auto &TII = *STI.getInstrInfo();
  const auto &TRI = *STI.getRegisterInfo();
  const unsigned MoveOp = TII.getNativeOpcode(RISCC::MOV);
  bool Changed = false;
  for (MachineBasicBlock &Loop : MF) {
    if (Loop.pred_size() < 2 || Loop.succ_size() != 2 ||
        !Loop.isSuccessor(&Loop) || Loop.isLiveIn(RISCC::R0) ||
        Loop.isEHPad() || Loop.hasAddressTaken())
      continue;
    MachineBasicBlock *Entry = nullptr, *Exit = nullptr;
    SmallVector<MachineBasicBlock *, 4> OutsidePreds;
    for (MachineBasicBlock *Pred : Loop.predecessors())
      if (Pred != &Loop)
        OutsidePreds.push_back(Pred);
    for (MachineBasicBlock *Succ : Loop.successors())
      if (Succ != &Loop)
        Exit = Succ;
    if (OutsidePreds.empty() || !Exit)
      continue;
    if (OutsidePreds.size() == 1 && OutsidePreds[0]->succ_size() == 1)
      Entry = OutsidePreds[0];
    auto Branch = Loop.getFirstTerminator();
    if (Branch == Loop.end() || Branch == Loop.begin() ||
        !Branch->isConditionalBranch() ||
        !Branch->readsRegister(RISCC::R0, &TRI))
      continue;
    auto Copy = Branch;
    do {
      --Copy;
    } while (Copy != Loop.begin() && Copy->isDebugInstr());
    if ((!Copy->isCopy() && Copy->getOpcode() != MoveOp) ||
        Copy->getNumOperands() != 2 ||
        Copy->getOperand(0).getReg() != RISCC::R0 ||
        Copy->getOperand(1).isUndef() || Copy->getOperand(1).getSubReg())
      continue;
    Register Carrier = Copy->getOperand(1).getReg();
    if (!Carrier.isPhysical() || Carrier == RISCC::R0 || Carrier == SP ||
        !STI.getGPRClass()->contains(Carrier) || !Loop.isLiveIn(Carrier) ||
        Exit->isLiveIn(Carrier))
      continue;
    if (Entry &&
        llvm::any_of(make_range(Entry->getFirstTerminator(), Entry->end()),
                     [&](const MachineInstr &MI) {
                       return MI.readsRegister(RISCC::R0, &TRI) ||
                              MI.modifiesRegister(RISCC::R0, &TRI);
                     }))
      Entry = nullptr;
    bool Safe = llvm::all_of(OutsidePreds, [](const MachineBasicBlock *Pred) {
      return !Pred->isEHPad() &&
             llvm::none_of(Pred->terminators(), [](const MachineInstr &MI) {
               return MI.isIndirectBranch() || MI.isInlineAsm();
             });
    });
    bool CarrierDefined = false;
    for (MachineInstr &MI : Loop) {
      if (&MI == &*Copy)
        continue;
      if (MI.isCall() || MI.isInlineAsm() || MI.isBundled() ||
          MI.hasUnmodeledSideEffects() || MI.isCFIInstruction() ||
          MI.getFlag(MachineInstr::FrameSetup) ||
          MI.getFlag(MachineInstr::FrameDestroy)) {
        Safe = false;
        break;
      }
      for (MachineOperand &MO : MI.operands()) {
        if (!MO.isReg() || (MO.getReg() != Carrier && MO.getReg() != RISCC::R0))
          continue;
        CarrierDefined |= MO.getReg() == Carrier && MO.isDef();
        // Only the final conditional branch has a fixed R0 use. Any other
        // fixed/implicit operand would make this allocation swap illegal.
        if (&MI == &*Branch && MO.getReg() == RISCC::R0 && MO.isImplicit() &&
            MO.isUse())
          continue;
        if (!MO.isRenamable() || MO.isImplicit() || MO.getSubReg() ||
            MI.isTerminator() || MI.isDebugInstr())
          Safe = false;
        if (const TargetRegisterClass *RC =
                MI.getRegClassConstraint(MI.getOperandNo(&MO), &TII, &TRI))
          if (!RC->contains(MO.getReg() == Carrier ? Register(RISCC::R0)
                                                   : Carrier))
            Safe = false;
      }
    }
    if (!Safe || !CarrierDefined)
      continue;
    if (!Entry) {
      // A conditional predecessor may itself need R0, and several entries
      // can converge directly on the loop. Give the one-time copy its own
      // preheader rather than inserting it before an incoming condition.
      // It falls through into Loop; only outside edges are redirected.
      Entry = MF.CreateMachineBasicBlock();
      MF.insert(Loop.getIterator(), Entry);
      for (const auto &LiveIn : Loop.liveins())
        Entry->addLiveIn(LiveIn);
      Entry->addSuccessor(&Loop);
      for (MachineBasicBlock *Pred : OutsidePreds)
        Pred->ReplaceUsesOfBlockWith(&Loop, Entry);
    }
    BuildMI(*Entry, Entry->getFirstTerminator(), Copy->getDebugLoc(),
            TII.get(MoveOp), RISCC::R0)
        .addReg(Carrier);
    for (MachineInstr &MI : Loop) {
      if (&MI == &*Copy || &MI == &*Branch)
        continue;
      for (MachineOperand &MO : MI.operands())
        if (MO.isReg()) {
          if (MO.getReg() == Carrier) {
            MO.setReg(RISCC::R0);
            MO.setIsRenamable(true);
          } else if (MO.getReg() == RISCC::R0) {
            MO.setReg(Carrier);
            MO.setIsRenamable(true);
          }
        }
    }
    Copy->eraseFromParent();
    Loop.removeLiveIn(Carrier);
    Loop.addLiveIn(RISCC::R0);
    Loop.sortUniqueLiveIns();
    recomputeLivenessFlags(*Entry);
    recomputeLivenessFlags(Loop);
    Changed = true;
  }
  return Changed;
}

// Scheduling regions end at calls. Delay a cheap add until after the last
// intervening call when its base is already live there, saving a preserved
// register without lengthening another value's lifetime. Stay within one
// block and machine SSA; no physical-register or memory operations move.
static bool delayAddsAcrossCalls(MachineFunction &MF) {
  MachineRegisterInfo &MRI = MF.getRegInfo();
  if (!MRI.isSSA())
    return false;
  bool Changed = false;
  for (MachineBasicBlock &MBB : MF) {
    SmallVector<MachineInstr *> Adds;
    for (MachineInstr &MI : MBB) {
      if ((MI.getOpcode() == RISCC::ADDI || MI.getOpcode() == RISCC::ADDI32) &&
          MI.getNumOperands() == 3 &&
          MI.getOperand(0).getReg().isVirtual() &&
          MI.getOperand(1).getReg().isVirtual())
        Adds.push_back(&MI);
    }
    for (MachineInstr *Add : llvm::reverse(Adds)) {
      Register Dst = Add->getOperand(0).getReg();
      Register Base = Add->getOperand(1).getReg();
      MachineInstr *FirstUse = nullptr;
      if (llvm::any_of(MRI.use_nodbg_instructions(Dst),
                       [&](const MachineInstr &Use) {
                         return Use.getParent() != &MBB || Use.isPHI();
                       }))
        continue;
      MachineInstr *LastCall = nullptr;
      for (auto I = std::next(Add->getIterator()); I != MBB.end(); ++I) {
        if (I->isDebugInstr())
          continue;
        if (I->readsVirtualRegister(Dst)) {
          FirstUse = &*I;
          break;
        }
        if (I->isCall())
          LastCall = &*I;
      }
      if (!FirstUse || !LastCall)
        continue;
      auto AfterCall =
          make_range(std::next(LastCall->getIterator()), MBB.instr_end());
      bool BaseIsLive = llvm::any_of(AfterCall, [&](MachineInstr &Use) {
        return !Use.isDebugInstr() && Use.readsVirtualRegister(Base);
      });
      if (!BaseIsLive)
        continue;
      MRI.markUsesInDebugValueAsUndef(Dst);
      MBB.splice(FirstUse->getIterator(), &MBB, Add->getIterator());
      Changed = true;
    }
  }
  return Changed;
}

static std::optional<APInt> getConstant(const MachineFunction &MF,
                                        const MachineOperand &MO,
                                        unsigned FullWidth) {
  if (!MO.isReg() || MO.isUndef() || MO.getSubReg())
    return std::nullopt;
  Register Reg = MO.getReg();
  const MachineInstr *Def =
      Reg.isVirtual() ? MF.getRegInfo().getVRegDef(Reg) : nullptr;
  if (!Def)
    return std::nullopt;
  switch (Def->getOpcode()) {
  case RISCC::LDI:
  case RISCC::LDI32:
  case RISCC::LDI16:
    if (Def->getOperand(1).isImm())
      return APInt(64, Def->getOperand(1).getImm()).trunc(FullWidth);
    break;
  case RISCC::LUI:
    return APInt(FullWidth, Def->getOperand(1).getImm() << 8);
  case RISCC::LDPC:
    if (Def->getOperand(1).isCPI() && Def->getOperand(1).getOffset() == 0) {
      const auto &Entry =
          MF.getConstantPool()->getConstants()[Def->getOperand(1).getIndex()];
      if (!Entry.isMachineConstantPoolEntry())
        if (const auto *C = dyn_cast<ConstantInt>(Entry.Val.ConstVal))
          if (C->getBitWidth() == FullWidth)
            return C->getValue();
    }
    break;
  default:
    break;
  }
  return std::nullopt;
}

static unsigned getExtensionWidth(unsigned Opcode) {
  switch (Opcode) {
  case RISCC::SEXT8_RC16:
  case RISCC::SEXT8_RC32:
    return 8;
  case RISCC::SEXT16_RC32:
  case RISCC::SEXT16_SHIFT_RC32:
    return 16;
  default:
    return 0;
  }
}

struct CopyPhiCycle {
  SmallVector<Register, 4> Registers;
  SmallVector<const MachineOperand *, 4> Inputs;
};

// Copies and PHIs cannot introduce new bits. A cycle consisting only of these
// instructions therefore has the union of its external inputs' widths. Treat
// it as one equation; starting every member at full width cannot discover this
// fixed point by narrowing the members separately.
static SmallVector<CopyPhiCycle, 4> getCopyPhiCycles(MachineFunction &MF) {
  struct Node {
    MachineInstr *MI = nullptr;
    SmallVector<Node *, 2> Inputs;
  };
  struct Graph {
    using NodeRef = Node *;
    using ChildIteratorType = SmallVectorImpl<Node *>::iterator;
    static NodeRef getEntryNode(Node *N) { return N; }
    static ChildIteratorType child_begin(Node *N) { return N->Inputs.begin(); }
    static ChildIteratorType child_end(Node *N) { return N->Inputs.end(); }
  };
  SmallVector<Node, 16> Nodes;
  // Keep pointers into Nodes stable, including the synthetic entry node.
  Nodes.reserve(MF.getRegInfo().getNumVirtRegs() + 1);
  Nodes.emplace_back();
  DenseMap<Register, Node *> Defs;
  for (MachineBasicBlock &MBB : MF)
    for (MachineInstr &MI : MBB) {
      if ((!MI.isPHI() && !MI.isCopy()) || MI.isBundled() ||
          MI.getNumImplicitOperands() ||
          !MI.getOperand(0).getReg().isVirtual() ||
          llvm::any_of(MI.operands(), [](const MachineOperand &MO) {
            return MO.isReg() &&
                   (MO.isUndef() || MO.getSubReg() || !MO.getReg().isVirtual());
          }))
        continue;
      Node &N = Nodes.emplace_back();
      N.MI = &MI;
      Defs[MI.getOperand(0).getReg()] = &N;
      Nodes.front().Inputs.push_back(&N);
    }
  for (Node &N : drop_begin(Nodes))
    for (unsigned I = 1, Step = N.MI->isPHI() ? 2 : 1;
         I < N.MI->getNumOperands(); I += Step)
      if (auto It = Defs.find(N.MI->getOperand(I).getReg()); It != Defs.end())
        N.Inputs.push_back(It->second);

  SmallVector<CopyPhiCycle, 4> Cycles;
  for (auto It = scc_iterator<Node *, Graph>::begin(&Nodes.front());
       !It.isAtEnd(); ++It) {
    if (!It.hasCycle())
      continue;
    SmallPtrSet<Node *, 8> Members(It->begin(), It->end());
    CopyPhiCycle Cycle;
    for (Node *N : *It) {
      Cycle.Registers.push_back(N->MI->getOperand(0).getReg());
      for (unsigned I = 1, Step = N->MI->isPHI() ? 2 : 1;
           I < N->MI->getNumOperands(); I += Step) {
        const MachineOperand &MO = N->MI->getOperand(I);
        if (!Members.contains(Defs.lookup(MO.getReg())))
          Cycle.Inputs.push_back(&MO);
      }
    }
    // A closed, unseeded cycle establishes no range fact.
    if (!Cycle.Inputs.empty())
      Cycles.push_back(std::move(Cycle));
  }
  return Cycles;
}

static bool removeRedundantExtensions(MachineFunction &MF) {
  const RISCCSubtarget &STI = MF.getSubtarget<RISCCSubtarget>();
  if (!MF.getRegInfo().isSSA())
    return false;
  const RISCCInstrInfo &TII = *STI.getInstrInfo();
  const unsigned FullWidth = STI.isRC32() ? 32 : 16;
  DenseMap<Register, unsigned> Widths;
  DenseMap<Register, unsigned> UnsignedWidths;
  {
    // Seed only an intact entry COPY's SSA value. Physical argument registers
    // can be redefined, and a removed or replaced live-in may lose this fact.
    const auto &MRI = MF.getRegInfo();
    const auto &TRI = *STI.getRegisterInfo();
    for (const auto &Ext :
         MF.getInfo<RISCCMachineFunctionInfo>()->getArgumentExtensions()) {
      Register VR = MRI.getLiveInVirtReg(Ext.Reg);
      MachineInstr *Def = VR ? MRI.getVRegDef(VR) : nullptr;
      if (!Def || !Def->isCopy() || Def->isBundled() ||
          Def->getParent() != &MF.front() || Def->getOperand(0).getSubReg() ||
          Def->getOperand(1).getReg() != Ext.Reg ||
          Def->getOperand(1).isUndef() || Def->getOperand(1).getSubReg() ||
          Ext.Bits >= FullWidth ||
          llvm::any_of(make_range(MF.front().instr_begin(), Def->getIterator()),
                       [&](const MachineInstr &MI) {
                         return MI.modifiesRegister(Ext.Reg, &TRI);
                       }))
        continue;
      Widths[VR] = Ext.Bits + !Ext.Signed;
      if (!Ext.Signed)
        UnsignedWidths[VR] = Ext.Bits;
    }
  }
  auto Width = [&](Register Reg) {
    auto I = Widths.find(Reg);
    return I == Widths.end() ? FullWidth : I->second;
  };
  auto UnsignedWidth = [&](Register Reg) {
    auto I = UnsignedWidths.find(Reg);
    return I == UnsignedWidths.end() ? FullWidth : I->second;
  };
  auto OperandWidth = [&](const MachineOperand &MO) {
    return MO.isUndef() || MO.getSubReg() ? FullWidth : Width(MO.getReg());
  };
  auto OperandUnsignedWidth = [&](const MachineOperand &MO) {
    return MO.isUndef() || MO.getSubReg() ? FullWidth
                                          : UnsignedWidth(MO.getReg());
  };
  auto CopyPhiCycles = getCopyPhiCycles(MF);
  // Apart from the entry facts, start with unknown values. Each iteration
  // only narrows widths, so cycles without a known defining value remain
  // conservatively unknown.
  bool Progress;
  do {
    Progress = false;
    for (MachineBasicBlock &MBB : MF)
      for (MachineInstr &MI : MBB) {
        if (MI.getNumOperands() == 0 || !MI.getOperand(0).isReg() ||
            !MI.getOperand(0).isDef() || !MI.getOperand(0).getReg().isVirtual())
          continue;
        unsigned Bits = FullWidth;
        unsigned UnsignedBits = FullWidth;
        auto SrcWidth = [&](unsigned I) {
          return OperandWidth(MI.getOperand(I));
        };
        auto ImmWidth = [&](unsigned I) {
          return APInt(64, MI.getOperand(I).getImm())
              .trunc(FullWidth)
              .getSignificantBits();
        };
        auto SrcUnsignedWidth = [&](unsigned I) {
          return OperandUnsignedWidth(MI.getOperand(I));
        };
        auto ImmUnsignedWidth = [&](unsigned I) {
          return APInt(FullWidth, MI.getOperand(I).getImm()).getActiveBits();
        };
        switch (MI.getOpcode()) {
        case RISCC::SEXT8_RC16:
        case RISCC::SEXT8_RC32:
        case RISCC::LDBS:
        case RISCC::LDBS32:
          Bits = 8;
          break;
        case RISCC::SEXT16_RC32:
        case RISCC::SEXT16_SHIFT_RC32:
        case RISCC::LDHS:
          Bits = 16;
          break;
        case RISCC::LDB:
        case RISCC::LDB32:
          Bits = 9;
          UnsignedBits = 8;
          break;
        case RISCC::LDH:
          Bits = 17;
          UnsignedBits = 16;
          break;
        case RISCC::LDI:
        case RISCC::LDI32:
        case RISCC::LDI16:
        case RISCC::LUI:
        case RISCC::LDPC:
          if (auto C = getConstant(MF, MI.getOperand(0), FullWidth)) {
            Bits = C->getSignificantBits();
            UnsignedBits = C->getActiveBits();
          }
          break;
        case RISCC::SLT:
        case RISCC::SLTU:
        case RISCC::SLT32:
        case RISCC::SLTU32:
          Bits = 2; // Either zero or one.
          UnsignedBits = 1;
          break;
        case RISCC::ANDI:
        case RISCC::ANDI32:
          Bits = ImmWidth(2); // The byte mask always clears the sign bit.
          UnsignedBits = std::min(SrcUnsignedWidth(1), ImmUnsignedWidth(2));
          break;
        case RISCC::ORI:
        case RISCC::ORI32:
        case RISCC::XORI:
        case RISCC::XORI32:
          Bits = std::max(SrcWidth(1), ImmWidth(2));
          UnsignedBits = std::max(SrcUnsignedWidth(1), ImmUnsignedWidth(2));
          break;
        case RISCC::AND:
        case RISCC::AND32:
        case RISCC::OR:
        case RISCC::OR32:
        case RISCC::XOR:
        case RISCC::XOR32:
          Bits = std::max(SrcWidth(1), SrcWidth(2));
          UnsignedBits =
              (MI.getOpcode() == RISCC::AND || MI.getOpcode() == RISCC::AND32)
                  ? std::min(SrcUnsignedWidth(1), SrcUnsignedWidth(2))
                  : std::max(SrcUnsignedWidth(1), SrcUnsignedWidth(2));
          if (MI.getOpcode() == RISCC::AND || MI.getOpcode() == RISCC::AND32)
            for (unsigned I : {1u, 2u})
              if (auto C = getConstant(MF, MI.getOperand(I), FullWidth);
                  C && !C->isNegative())
                Bits = std::min(Bits, C->getSignificantBits());
          break;
        case RISCC::ADD:
        case RISCC::ADD32:
        case RISCC::SUB:
        case RISCC::SUB32:
          Bits = std::max(SrcWidth(1), SrcWidth(2)) + 1;
          if (MI.getOpcode() == RISCC::ADD || MI.getOpcode() == RISCC::ADD32)
            UnsignedBits =
                std::max(SrcUnsignedWidth(1), SrcUnsignedWidth(2)) + 1;
          break;
        case RISCC::ADDI:
        case RISCC::ADDI32:
          Bits = std::max(SrcWidth(1), ImmWidth(2)) + 1;
          if (MI.getOperand(2).getImm() >= 0)
            UnsignedBits =
                std::max(SrcUnsignedWidth(1), ImmUnsignedWidth(2)) + 1;
          break;
        case RISCC::MUL:
        case RISCC::MUL32:
          Bits = SrcWidth(1) + SrcWidth(2);
          UnsignedBits = SrcUnsignedWidth(1) + SrcUnsignedWidth(2);
          break;
        case RISCC::SLLI:
        case RISCC::SLLI32:
          Bits = SrcWidth(1) + MI.getOperand(2).getImm();
          UnsignedBits = SrcUnsignedWidth(1) + MI.getOperand(2).getImm();
          break;
        case RISCC::SRAI:
        case RISCC::SRAI32:
          Bits = std::max(1, int(SrcWidth(1)) - int(MI.getOperand(2).getImm()));
          if (SrcUnsignedWidth(1) < FullWidth)
            UnsignedBits = std::max(0, int(SrcUnsignedWidth(1)) -
                                           int(MI.getOperand(2).getImm()));
          break;
        case RISCC::SRLI:
        case RISCC::SRLI32:
          Bits = FullWidth - MI.getOperand(2).getImm() + 1;
          UnsignedBits = std::max(0, int(SrcUnsignedWidth(1)) -
                                         int(MI.getOperand(2).getImm()));
          break;
        case TargetOpcode::COPY:
          Bits = SrcWidth(1);
          UnsignedBits = SrcUnsignedWidth(1);
          break;
        case TargetOpcode::PHI:
          Bits = 1;
          UnsignedBits = 0;
          for (unsigned I = 1; I < MI.getNumOperands(); I += 2) {
            Bits = std::max(Bits, SrcWidth(I));
            UnsignedBits = std::max(UnsignedBits, SrcUnsignedWidth(I));
          }
          break;
        default:
          break;
        }
        Register Dest = MI.getOperand(0).getReg();
        Bits = std::min(Bits, UnsignedBits + 1);
        if (Bits < Width(Dest)) {
          Widths[Dest] = Bits;
          Progress = true;
        }
        if (UnsignedBits < UnsignedWidth(Dest)) {
          UnsignedWidths[Dest] = UnsignedBits;
          Progress = true;
        }
      }
    for (const CopyPhiCycle &Cycle : CopyPhiCycles) {
      unsigned Bits = 1, UnsignedBits = 0;
      for (const MachineOperand *MO : Cycle.Inputs) {
        Bits = std::max(Bits, OperandWidth(*MO));
        UnsignedBits = std::max(UnsignedBits, OperandUnsignedWidth(*MO));
      }
      for (Register Reg : Cycle.Registers) {
        if (Bits < Width(Reg)) {
          Widths[Reg] = Bits;
          Progress = true;
        }
        if (UnsignedBits < UnsignedWidth(Reg)) {
          UnsignedWidths[Reg] = UnsignedBits;
          Progress = true;
        }
      }
    }
  } while (Progress);

  bool Changed = false;
  for (MachineBasicBlock &MBB : MF)
    for (MachineInstr &MI : MBB) {
      if (MI.isBundled() ||
          llvm::any_of(MI.operands(), [](const MachineOperand &MO) {
            return MO.isReg() && (MO.isUndef() || MO.getSubReg());
          }))
        continue;
      unsigned Bits = getExtensionWidth(MI.getOpcode());
      bool Redundant = Bits && OperandWidth(MI.getOperand(1)) <= Bits;
      if (MI.getOpcode() == RISCC::ANDI || MI.getOpcode() == RISCC::ANDI32) {
        APInt Mask(FullWidth, MI.getOperand(2).getImm());
        Redundant = Mask.isMask() && OperandUnsignedWidth(MI.getOperand(1)) <=
                                         Mask.countTrailingOnes();
      }
      if (MI.getOpcode() == RISCC::AND || MI.getOpcode() == RISCC::AND32)
        for (unsigned I : {1u, 2u}) {
          auto Mask = getConstant(MF, MI.getOperand(I), FullWidth);
          if (!Mask || !Mask->isMask() ||
              OperandUnsignedWidth(MI.getOperand(3 - I)) >
                  Mask->countTrailingOnes())
            continue;
          // Put the surviving value in COPY's source position, regardless
          // of which side held the constant mask.
          if (I == 1)
            MI.getOperand(1).setReg(MI.getOperand(2).getReg());
          Redundant = true;
          break;
        }
      if (Redundant) {
        if (MI.getOperand(1).isTied())
          MI.untieRegOperand(1);
        while (MI.getNumOperands() > 2)
          MI.removeOperand(MI.getNumOperands() - 1);
        MI.getOperand(1).setIsKill(false);
        MI.setDesc(TII.get(TargetOpcode::COPY));
        Changed = true;
      }
    }
  return Changed;
}

// Track the contribution of one ADDI through machine SSA, as in
// RISCVFoldMemOffset. Remove it only when every affected value ultimately
// feeds a native-word address with a legal combined displacement. Unlike
// RISC-V, byte and halfword operations have no displacement to absorb here.
// Keep the original definition as a COPY, so even a physical input is sampled
// at the same point; subsequent copy propagation can remove the temporary.
static bool foldAddressOffsets(MachineFunction &MF) {
  if (!MF.getFunction().hasOptSize() || !MF.getRegInfo().isSSA())
    return false;
  const auto &STI = MF.getSubtarget<RISCCSubtarget>();
  const auto &TII = *STI.getInstrInfo();
  MachineRegisterInfo &MRI = MF.getRegInfo();
  const unsigned Bits = STI.isRC32() ? 32 : 16;
  const uint32_t Mask = STI.isRC32() ? UINT32_MAX : UINT16_MAX;
  const unsigned AddOp = TII.getNativeOpcode(RISCC::ADDI);
  auto PlainOperands = [](const MachineInstr &MI) {
    return !MI.isBundled() && !MI.getNumImplicitOperands() &&
           llvm::none_of(MI.operands(), [](const MachineOperand &MO) {
             return MO.isReg() && (MO.isUndef() || MO.getSubReg());
           });
  };
  bool Changed = false;
  for (MachineBasicBlock &MBB : MF)
    for (MachineInstr &Root : MBB) {
      if (Root.getOpcode() != AddOp || !PlainOperands(Root) ||
          !Root.getOperand(0).getReg().isVirtual() ||
          Root.getOperand(2).getImm() == 0)
        continue;
      Register Result = Root.getOperand(0).getReg();
      DenseMap<Register, uint32_t> Offsets;
      Offsets[Result] = uint32_t(Root.getOperand(2).getImm()) & Mask;
      SmallVector<Register, 16> Worklist{Result};
      SmallPtrSet<MachineInstr *, 16> Arithmetic{&Root}, Memory;
      unsigned Examined = 0;
      bool Safe = true;
      while (!Worklist.empty() && Safe) {
        Register Reg = Worklist.pop_back_val();
        if (++Examined > 64) {
          Safe = false;
          break;
        }
        for (MachineOperand &Use : MRI.use_nodbg_operands(Reg)) {
          MachineInstr &User = *Use.getParent();
          if (!PlainOperands(User)) {
            Safe = false;
            break;
          }
          unsigned Op = User.getOpcode();
          if (Op == RISCC::LD || Op == RISCC::LD32 || Op == RISCC::ST ||
              Op == RISCC::ST32) {
            // An address can be compensated, but stored data cannot.
            if (Use.getOperandNo() != 1 || !User.getOperand(2).isImm()) {
              Safe = false;
              break;
            }
            Memory.insert(&User);
            continue;
          }
          if (User.getNumExplicitDefs() != 1 || !User.getOperand(0).isReg() ||
              !User.getOperand(0).getReg().isVirtual() ||
              !User.getOperand(1).isReg()) {
            Safe = false;
            break;
          }
          uint32_t Offset = Offsets.lookup(User.getOperand(1).getReg());
          switch (Op) {
          case TargetOpcode::COPY:
          case RISCC::MOV:
          case RISCC::MOV32:
          case RISCC::ADDI:
          case RISCC::ADDI32:
            break;
          case RISCC::ADD:
          case RISCC::ADD32:
            Offset += Offsets.lookup(User.getOperand(2).getReg());
            break;
          case RISCC::SUB:
          case RISCC::SUB32:
            Offset -= Offsets.lookup(User.getOperand(2).getReg());
            break;
          case RISCC::SLLI:
          case RISCC::SLLI32: {
            unsigned Amount = User.getOperand(2).getImm();
            Offset = Amount >= Bits ? 0 : Offset << Amount;
            break;
          }
          default:
            Safe = false;
            break;
          }
          if (!Safe)
            break;
          Offset &= Mask;
          Arithmetic.insert(&User);
          Register Dst = User.getOperand(0).getReg();
          auto [It, New] = Offsets.try_emplace(Dst, Offset);
          if (New || It->second != Offset) {
            It->second = Offset;
            Worklist.push_back(Dst);
          }
        }
      }
      // Shared bases amortize the live range across several accesses, even
      // for read-only or write-only trees. Keep isolated accesses scheduled.
      if (!Safe || Memory.size() < 2)
        continue;
      DenseMap<MachineInstr *, int64_t> NewOffsets;
      for (MachineInstr *MI : Memory) {
        uint32_t Combined = (uint64_t(MI->getOperand(2).getImm()) +
                             Offsets.lookup(MI->getOperand(1).getReg())) &
                            Mask;
        int64_t Offset = SignExtend64(Combined, Bits);
        if (!STI.isLegalWordOffset(Offset)) {
          Safe = false;
          break;
        }
        NewOffsets[MI] = Offset;
      }
      if (!Safe)
        continue;
      for (auto [MI, Offset] : NewOffsets)
        MI->getOperand(2).setImm(Offset);
      for (MachineInstr *MI : Arithmetic) {
        if (Offsets.lookup(MI->getOperand(0).getReg()))
          MRI.markUsesInDebugValueAsUndef(MI->getOperand(0).getReg());
        MI->clearFlag(MachineInstr::NoUWrap);
        MI->clearFlag(MachineInstr::NoSWrap);
        MI->clearFlag(MachineInstr::IsExact);
      }
      if (Root.getOperand(1).isTied())
        Root.untieRegOperand(1);
      Root.removeOperand(2);
      Root.getOperand(1).setIsKill(false);
      Root.setDesc(TII.get(TargetOpcode::COPY));
      Changed = true;
    }
  return Changed;
}

// Follow a normalization's result through machine SSA. The low Bits of each
// queued value are unchanged; a narrow store or another normalization can
// discard the differing high bits. Unknown users, including addresses and
// physical-register call/return copies, require the original full value.
// This is the same all-users approach as RISCVOptWInstrs, for either native
// RISC-C width rather than for RV64's word operations.
static bool upperBitsAreUnused(MachineFunction &MF, MachineInstr &Original,
                               unsigned OriginalBits,
                               DenseMap<MachineInstr *, unsigned> &Affected) {
  MachineRegisterInfo &MRI = MF.getRegInfo();
  unsigned FullWidth = MF.getSubtarget<RISCCSubtarget>().isRC32() ? 32 : 16;
  SmallVector<std::pair<MachineInstr *, unsigned>, 16> Worklist{
      {&Original, OriginalBits}};
  unsigned Examined = 0;
  while (!Worklist.empty()) {
    auto [MI, Bits] = Worklist.pop_back_val();
    auto [It, New] = Affected.try_emplace(MI, Bits);
    if (!New && It->second <= Bits)
      continue;
    It->second = Bits;
    if (++Examined > 64)
      return false;
    // A left shift may discard every changed bit. Its result is unchanged,
    // but the widened input can still invalidate its no-wrap flags.
    if (Bits >= FullWidth)
      continue;
    if (MI->getNumExplicitDefs() != 1 || !MI->getOperand(0).isReg() ||
        MI->getOperand(0).getSubReg() ||
        !MI->getOperand(0).getReg().isVirtual())
      return false;
    for (MachineOperand &Use :
         MRI.use_nodbg_operands(MI->getOperand(0).getReg())) {
      MachineInstr *User = Use.getParent();
      unsigned Operand = Use.getOperandNo();
      if (Use.getSubReg() || Use.isImplicit() || Use.isUndef() ||
          User->isBundled() || User->isInlineAsm())
        return false;
      unsigned ResultBits = Bits;
      switch (User->getOpcode()) {
      case RISCC::STB:
      case RISCC::STB32:
        if (Operand == 0 && Bits >= 8)
          continue;
        return false;
      case RISCC::STH:
        if (Operand == 0 && Bits >= 16)
          continue;
        return false;
      case RISCC::SEXT8_RC16:
      case RISCC::SEXT8_RC32:
      case RISCC::SEXT16_RC32:
      case RISCC::SEXT16_SHIFT_RC32:
        if (Operand == 1 && Bits >= getExtensionWidth(User->getOpcode()))
          continue;
        return false;
      case RISCC::ANDI:
      case RISCC::ANDI32:
        if (APInt(FullWidth, User->getOperand(2).getImm()).getActiveBits() <=
            Bits)
          continue;
        break;
      case RISCC::AND:
      case RISCC::AND32:
        if (auto C = getConstant(MF, User->getOperand(3 - Operand), FullWidth);
            C && C->getActiveBits() <= Bits)
          continue;
        break;
      case RISCC::SLLI:
      case RISCC::SLLI32:
        ResultBits += User->getOperand(2).getImm();
        break;
      case RISCC::SRLI:
      case RISCC::SRLI32:
      case RISCC::SRAI:
      case RISCC::SRAI32: {
        unsigned Amount = User->getOperand(2).getImm();
        if (Amount >= Bits)
          return false;
        ResultBits -= Amount;
        break;
      }
      case TargetOpcode::COPY:
      case TargetOpcode::PHI:
      case RISCC::MOV:
      case RISCC::MOV32:
      case RISCC::ADD:
      case RISCC::ADD32:
      case RISCC::ADDI:
      case RISCC::ADDI32:
      case RISCC::SUB:
      case RISCC::SUB32:
      case RISCC::MUL:
      case RISCC::MUL32:
      case RISCC::OR:
      case RISCC::OR32:
      case RISCC::ORI:
      case RISCC::ORI32:
      case RISCC::XOR:
      case RISCC::XOR32:
      case RISCC::XORI:
      case RISCC::XORI32:
        break;
      default:
        return false;
      }
      Worklist.emplace_back(User, ResultBits);
    }
  }
  return true;
}

static bool removeUnusedUpperBits(MachineFunction &MF) {
  const bool ForSpeed = !MF.getFunction().hasOptSize();
  if (!MF.getRegInfo().isSSA())
    return false;
  const auto &STI = MF.getSubtarget<RISCCSubtarget>();
  const auto &TII = *STI.getInstrInfo();
  MachineRegisterInfo &MRI = MF.getRegInfo();
  unsigned FullWidth = STI.isRC32() ? 32 : 16;
  bool Changed = false;
  for (MachineBasicBlock &MBB : MF)
    for (MachineInstr &MI : MBB) {
      if (MI.isBundled() || MI.getNumImplicitOperands() ||
          llvm::any_of(MI.operands(), [](const MachineOperand &MO) {
            return MO.isReg() && (MO.isUndef() || MO.getSubReg());
          }))
        continue;
      unsigned Bits = getExtensionWidth(MI.getOpcode()), Source = 1;
      if (MI.getOpcode() == RISCC::ANDI || MI.getOpcode() == RISCC::ANDI32) {
        APInt Mask(FullWidth, MI.getOperand(2).getImm());
        if (Mask.isMask())
          Bits = Mask.countTrailingOnes();
      } else if (MI.getOpcode() == RISCC::AND ||
                 MI.getOpcode() == RISCC::AND32) {
        for (unsigned I : {1u, 2u})
          if (auto Mask = getConstant(MF, MI.getOperand(I), FullWidth);
              Mask && Mask->isMask()) {
            Bits = Mask->countTrailingOnes();
            Source = 3 - I;
            break;
          }
      }
      // At speed levels only remove masks too wide for ANDI. These need a
      // separate register and may keep a literal load live across a loop.
      if (!Bits || Bits >= FullWidth ||
          (ForSpeed &&
           (Bits <= 8 || MI.getOpcode() != TII.getNativeOpcode(RISCC::AND))))
        continue;
      DenseMap<MachineInstr *, unsigned> Affected;
      if (!upperBitsAreUnused(MF, MI, Bits, Affected))
        continue;
      // Upper-bit changes can invalidate debug values and arithmetic flags
      // even though every real consumer observes the same result.
      for (auto [Use, UnchangedBits] : Affected) {
        if (UnchangedBits < FullWidth)
          MRI.markUsesInDebugValueAsUndef(Use->getOperand(0).getReg());
        Use->clearFlag(MachineInstr::NoUWrap);
        Use->clearFlag(MachineInstr::NoSWrap);
        Use->clearFlag(MachineInstr::IsExact);
      }
      if (MI.getOperand(1).isTied())
        MI.untieRegOperand(1);
      MI.getOperand(1).setReg(MI.getOperand(Source).getReg());
      MI.getOperand(1).setIsKill(false);
      while (MI.getNumOperands() > 2)
        MI.removeOperand(MI.getNumOperands() - 1);
      MI.setDesc(TII.get(TargetOpcode::COPY));
      Changed = true;
    }
  return Changed;
}

// CMPI is also a three-address immediate subtraction with its result fixed
// to R0. After allocation, fold a copied input followed by an ADDI to R0.
// This applies to arithmetic results, not just comparisons or branches.
static bool foldR0ImmediateAdds(MachineFunction &MF) {
  const auto &STI = MF.getSubtarget<RISCCSubtarget>();
  if (STI.isNano())
    return false;
  const auto &TII = *STI.getInstrInfo();
  const auto &TRI = *STI.getRegisterInfo();
  const unsigned AddOp = TII.getNativeOpcode(RISCC::ADDI);
  const unsigned MoveOp = TII.getNativeOpcode(RISCC::MOV);
  const unsigned CompareOp = TII.getNativeOpcode(RISCC::CMPI);
  bool Changed = false;
  for (MachineBasicBlock &MBB : MF) {
    bool BlockChanged = false;
    for (auto I = MBB.begin(); I != MBB.end();) {
      MachineInstr &Add = *I++;
      if (Add.getOpcode() != AddOp || Add.getNumOperands() != 3 ||
          Add.getOperand(0).getReg() != RISCC::R0 ||
          Add.getOperand(1).getReg() != RISCC::R0 ||
          Add.getOperand(1).isUndef() ||
          Add.getFlag(MachineInstr::FrameSetup) ||
          Add.getFlag(MachineInstr::FrameDestroy))
        continue;
      int64_t Imm = Add.getOperand(2).getImm();
      if (!isInt<8>(Imm) || !isInt<8>(-Imm))
        continue;
      MachineInstr *Copy = nullptr;
      unsigned Scanned = 0;
      for (auto J = Add.getIterator(); J != MBB.begin() && Scanned++ != 16;) {
        MachineInstr &MI = *--J;
        if (MI.isDebugInstr() || MI.isCall() || MI.isTerminator() ||
            MI.isInlineAsm() || MI.isCFIInstruction() ||
            MI.hasUnmodeledSideEffects() || MI.readsRegister(RISCC::R0, &TRI))
          break;
        if (MI.modifiesRegister(RISCC::R0, &TRI)) {
          if (MI.getOpcode() == MoveOp && MI.getNumOperands() == 2 &&
              !MI.getOperand(1).isUndef() && !MI.getOperand(1).getSubReg() &&
              !MI.getFlag(MachineInstr::FrameSetup) &&
              !MI.getFlag(MachineInstr::FrameDestroy))
            Copy = &MI;
          break;
        }
      }
      if (!Copy)
        continue;
      Register Source = Copy->getOperand(1).getReg();
      if (llvm::any_of(
              make_range(std::next(Copy->getIterator()), Add.getIterator()),
              [&](const MachineInstr &MI) {
                return MI.modifiesRegister(Source, &TRI);
              }))
        continue;
      BuildMI(MBB, Add, Add.getDebugLoc(), TII.get(CompareOp))
          .addReg(Source)
          .addImm(-Imm);
      Copy->eraseFromParent();
      Add.eraseFromParent();
      BlockChanged = true;
    }
    if (BlockChanged) {
      recomputeLivenessFlags(MBB);
      Changed = true;
    }
  }
  return Changed;
}

static bool isPhysicalValueBarrier(const MachineInstr &MI) {
  return MI.isDebugInstr() || MI.isCall() || MI.isTerminator() ||
         MI.isInlineAsm() || MI.isCFIInstruction() ||
         MI.hasUnmodeledSideEffects() || MI.getFlag(MachineInstr::FrameSetup) ||
         MI.getFlag(MachineInstr::FrameDestroy);
}

// Merge updates whose intermediate value is unobserved. In particular, an
// adjustment undone after an unrelated spill does not need either ADDI.
static bool foldPhysicalImmediateChains(MachineFunction &MF) {
  const auto &STI = MF.getSubtarget<RISCCSubtarget>();
  const MCRegister SP = STI.getStackPointer();
  const auto &TII = *STI.getInstrInfo();
  const auto &TRI = *STI.getRegisterInfo();
  const unsigned AddOp = TII.getNativeOpcode(RISCC::ADDI);
  bool Changed = false;
  for (MachineBasicBlock &MBB : MF) {
    bool BlockChanged = false;
    for (auto I = MBB.begin(); I != MBB.end();) {
      MachineInstr &Add = *I++;
      if (Add.getOpcode() != AddOp || isPhysicalValueBarrier(Add) ||
          Add.getNumOperands() != 3 || Add.getOperand(1).isUndef() ||
          !isInt<8>(Add.getOperand(2).getImm()))
        continue;
      Register Dst = Add.getOperand(0).getReg();
      if (Dst == SP || Dst != Add.getOperand(1).getReg())
        continue;
      unsigned Scanned = 0;
      for (auto J = Add.getIterator(); J != MBB.begin() && Scanned++ != 16;) {
        MachineInstr &Prev = *--J;
        if (isPhysicalValueBarrier(Prev))
          break;
        if (Prev.getOpcode() == AddOp && Prev.getNumOperands() == 3 &&
            Prev.getOperand(0).getReg() == Dst &&
            Prev.getOperand(1).getReg() == Dst &&
            !Prev.getOperand(1).isUndef() &&
            isInt<8>(Prev.getOperand(2).getImm())) {
          int64_t Sum =
              Prev.getOperand(2).getImm() + Add.getOperand(2).getImm();
          if (isInt<8>(Sum)) {
            Prev.eraseFromParent();
            if (Sum)
              Add.getOperand(2).setImm(Sum);
            else
              Add.eraseFromParent();
            BlockChanged = true;
          }
          break;
        }
        if (Prev.readsRegister(Dst, &TRI) || Prev.modifiesRegister(Dst, &TRI))
          break;
      }
    }
    if (BlockChanged) {
      recomputeLivenessFlags(MBB);
      Changed = true;
    }
  }
  return Changed;
}

static bool isInvariantImmediate(unsigned Op) {
  return Op == RISCC::ANDI || Op == RISCC::ANDI32 || Op == RISCC::ORI ||
         Op == RISCC::ORI32 || Op == RISCC::XORI || Op == RISCC::XORI32 ||
         Op == RISCC::ADDI || Op == RISCC::ADDI32;
}

// Hoist a pure two-address computation when its physical result register is
// otherwise unchanged throughout the loop. This avoids creating a new live
// virtual register or asking allocation to speculate about register pressure.
static bool hoistInvariantCopies(MachineFunction &MF,
                                 ArrayRef<MachineBasicBlock *> Headers) {
  const auto &STI = MF.getSubtarget<RISCCSubtarget>();
  const MCRegister SP = STI.getStackPointer();
  const auto &TII = *STI.getInstrInfo();
  const auto &TRI = *STI.getRegisterInfo();
  unsigned MoveOp = TII.getNativeOpcode(RISCC::MOV);
  MachineDominatorTree MDT(MF);
  MachineLoopInfo MLI(MDT);
  bool Changed = false;
  for (MachineLoop *Loop : MLI.getLoopsInPreorder()) {
    MachineBasicBlock *Header = Loop->getHeader();
    if (!llvm::is_contained(Headers, Header))
      continue;
    if (llvm::any_of(Loop->blocks(), [](const MachineBasicBlock *BB) {
          return BB->isEHPad() || BB->hasAddressTaken();
        }))
      continue;
    MachineBasicBlock *Entry = nullptr;
    bool SafeEntry = true;
    for (MachineBasicBlock *Pred : Header->predecessors())
      if (!Loop->contains(Pred)) {
        if (Entry && Pred != Entry)
          SafeEntry = false;
        Entry = Pred;
      }
    if (!SafeEntry || !Entry || Entry->isEHPad())
      continue;
    for (auto I = Header->begin(); I != Header->end();) {
      MachineInstr &Copy = *I++;
      if (Copy.getOpcode() != MoveOp || Copy.getNumOperands() != 2 ||
          isPhysicalValueBarrier(Copy) || Copy.getOperand(1).isUndef())
        continue;
      Register Dst = Copy.getOperand(0).getReg();
      Register Src = Copy.getOperand(1).getReg();
      if (Dst == SP || Dst == Src || !STI.getGPRClass()->contains(Dst) ||
          !STI.getGPRClass()->contains(Src))
        continue;
      MachineInstr *Op = nullptr;
      for (auto J = I; J != Header->end(); ++J) {
        if (isPhysicalValueBarrier(*J))
          break;
        if (isInvariantImmediate(J->getOpcode()) && J->getNumOperands() == 3 &&
            J->getOperand(0).getReg() == Dst &&
            J->getOperand(1).getReg() == Dst && !J->getOperand(1).isUndef()) {
          Op = &*J;
          break;
        }
        if (J->readsRegister(Dst, &TRI) || J->modifiesRegister(Dst, &TRI))
          break;
      }
      if (!Op)
        continue;
      bool Safe = true;
      for (MachineBasicBlock *BB : Loop->blocks())
        for (MachineInstr &MI : *BB) {
          if (MI.isCall() || MI.isInlineAsm() || MI.isCFIInstruction() ||
              MI.hasUnmodeledSideEffects() || MI.isBundled() ||
              MI.getFlag(MachineInstr::FrameSetup) ||
              MI.getFlag(MachineInstr::FrameDestroy) ||
              MI.modifiesRegister(Src, &TRI) ||
              (&MI != &Copy && &MI != Op && MI.modifiesRegister(Dst, &TRI)))
            Safe = false;
        }
      for (MachineInstr &MI :
           make_range(Header->instr_begin(), Copy.getIterator()))
        if (MI.readsRegister(Dst, &TRI))
          Safe = false;
      for (MachineInstr &MI :
           make_range(Entry->getFirstTerminator(), Entry->end()))
        if (MI.readsRegister(Dst, &TRI) || MI.modifiesRegister(Dst, &TRI) ||
            MI.modifiesRegister(Src, &TRI) || MI.isCall() || MI.isInlineAsm() ||
            MI.isBundled() || MI.hasUnmodeledSideEffects() ||
            MI.getFlag(MachineInstr::FrameSetup) ||
            MI.getFlag(MachineInstr::FrameDestroy))
          Safe = false;
      // A pure computation may be speculated onto another successor only
      // if it cannot destroy a live incoming value on that path.
      for (MachineBasicBlock *Succ : Entry->successors())
        if (Succ != Header && Succ->isLiveIn(Dst))
          Safe = false;
      if (!Safe)
        continue;
      if (I == Op->getIterator())
        ++I;
      Entry->splice(Entry->getFirstTerminator(), Header, Copy.getIterator());
      Entry->splice(Entry->getFirstTerminator(), Header, Op->getIterator());
      Copy.setDebugLoc(DebugLoc());
      Op->setDebugLoc(DebugLoc());
      for (MachineBasicBlock *BB : Loop->blocks()) {
        if (!BB->isLiveIn(Dst))
          BB->addLiveIn(Dst);
        BB->sortUniqueLiveIns();
      }
      Changed = true;
    }
  }
  if (Changed)
    for (MachineBasicBlock &MBB : MF)
      recomputeLivenessFlags(MBB);
  return Changed;
}

// A physical value is an opaque definition plus a native-width constant.
// Copies preserve that identity, including transfers to spill-cache registers.
// Memory facts are limited to immutable literal-pool values. Equality facts
// apply to individual forward edges, never an entire predecessor exit.
struct PhysicalValue {
  unsigned Base;
  uint32_t Offset;
  bool operator==(const PhysicalValue &Other) const {
    return Base == Other.Base && Offset == Other.Offset;
  }
};

// Use facts found after allocation, including copies through S registers and
// equality facts on forward edges. Only a single analyzable condition is safe:
// a second conditional branch may observe a different set of incoming paths.
static MachineBasicBlock *constantBranchTarget(MachineBasicBlock &MBB,
                                               uint32_t Value,
                                               const RISCCSubtarget &STI) {
  const auto &TII = *STI.getInstrInfo();
  if (MBB.succ_size() != 2 || MBB.isEHPad() || MBB.hasAddressTaken())
    return nullptr;
  MachineBasicBlock *True = nullptr, *False = nullptr;
  SmallVector<MachineOperand, 1> Cond;
  if (TII.analyzeBranch(MBB, True, False, Cond, false) || !True ||
      Cond.size() != 1)
    return nullptr;
  if (!False)
    False = MBB.getNextNode();
  if (!False || True == False || !MBB.isSuccessor(True) ||
      !MBB.isSuccessor(False))
    return nullptr;
  if (llvm::any_of(make_range(MBB.getFirstTerminator(), MBB.end()),
                   [](const MachineInstr &MI) {
                     return MI.isBundled() || MI.getPreInstrSymbol() ||
                            MI.getPostInstrSymbol() ||
                            llvm::any_of(MI.operands(),
                                         [](const MachineOperand &MO) {
                                           return MO.isReg() && MO.isUndef();
                                         });
                   }))
    return nullptr;

  bool Taken;
  switch (Cond[0].getImm()) {
  default:
    return nullptr;
  case RISCC::BEQZ:
    Taken = Value == 0;
    break;
  case RISCC::BNEZ:
    Taken = Value != 0;
    break;
  case RISCC::BLTZ:
    Taken = SignExtend64(Value, STI.isRC32() ? 32 : 16) < 0;
    break;
  case RISCC::BGEZ:
    Taken = SignExtend64(Value, STI.isRC32() ? 32 : 16) >= 0;
    break;
  }
  return Taken ? True : False;
}

static bool foldConstantBranch(MachineBasicBlock &MBB, uint32_t Value,
                               const RISCCSubtarget &STI, bool Late = false) {
  const auto &TII = *STI.getInstrInfo();
  MachineBasicBlock *Dest = constantBranchTarget(MBB, Value, STI);
  if (!Dest)
    return false;
  MachineBasicBlock *DeadEdge = *MBB.succ_begin();
  if (DeadEdge == Dest)
    DeadEdge = *std::next(MBB.succ_begin());
  // There is no unreachable-block elimination after block placement.
  if (Late && DeadEdge->pred_size() == 1)
    return false;
  DebugLoc DL = MBB.findBranchDebugLoc();
  TII.removeBranch(MBB);
  if (Dest != MBB.getNextNode() || Dest->getSectionID() != MBB.getSectionID())
    TII.insertBranch(MBB, Dest, nullptr, {}, DL);
  DeadEdge->removePHIsIncomingValuesForPredecessor(MBB);
  MBB.removeSuccessor(DeadEdge, /*NormalizeSuccProbs=*/true);
  ++NumConstantBranches;
  return true;
}

static DenseMap<unsigned, unsigned> countPoolUses(const MachineFunction &MF) {
  DenseMap<unsigned, unsigned> Uses;
  for (const MachineBasicBlock &MBB : MF)
    for (const MachineInstr &MI : MBB)
      for (const MachineOperand &MO : MI.operands())
        if (MO.isCPI())
          ++Uses[MO.getIndex()];
  return Uses;
}

static bool removeRepeatedPhysicalValues(MachineFunction &MF) {
  const auto &STI = MF.getSubtarget<RISCCSubtarget>();
  const MCRegister SP = STI.getStackPointer();
  const auto &TII = *STI.getInstrInfo();
  const auto &TRI = *STI.getRegisterInfo();
  using State = SmallVector<PhysicalValue, 17>;
  DenseMap<const MachineBasicBlock *, State> ExitValues;
  DenseMap<unsigned, PhysicalValue> LiteralValues;
  DenseMap<const Constant *, PhysicalValue> GlobalBases;
  DenseMap<unsigned, unsigned> PoolUses;
  if (STI.isRC32() && MF.getFunction().hasOptSize() &&
      !MF.getConstantPool()->isEmpty())
    PoolUses = countPoolUses(MF);
  DenseMap<unsigned, std::pair<PhysicalValue, PhysicalValue>> Differences;
  unsigned NextValue = 1;
  const uint32_t Mask = STI.isRC32() ? UINT32_MAX : UINT16_MAX;
  const unsigned MoveOp = TII.getNativeOpcode(RISCC::MOV);
  const unsigned AddOp = TII.getNativeOpcode(RISCC::ADDI);
  const unsigned LoadOp = TII.getNativeOpcode(RISCC::LDI);
  const unsigned CompareOp = TII.getNativeOpcode(RISCC::CMPI);
  const unsigned SubOp = TII.getNativeOpcode(RISCC::SUB);
  const unsigned BorrowOp = TII.getNativeOpcode(RISCC::SLTU);
  auto Fresh = [&]() { return PhysicalValue{NextValue++, 0}; };
  auto IsStorageReg = [&](Register Reg) {
    // S0 is the asynchronously written exception PC; S1 is reserved for TLS.
    return Reg.isPhysical() && Reg != RISCC::S0 && Reg != RISCC::S1 &&
           (STI.getGPRClass()->contains(Reg) ||
            (!STI.isNano() && STI.getSRegClass()->contains(Reg)));
  };
  auto EdgeValues = [&](MachineBasicBlock *Pred, MachineBasicBlock *Succ) {
    State Edge = ExitValues.find(Pred)->second;
    if (!MF.getFunction().hasOptSize() || Pred->succ_size() != 2)
      return Edge;
    MachineBasicBlock *True = nullptr, *False = nullptr;
    SmallVector<MachineOperand, 1> Cond;
    if (TII.analyzeBranch(*Pred, True, False, Cond, false) || Cond.size() != 1)
      return Edge;
    unsigned Opcode = Cond[0].getImm();
    if (Opcode != RISCC::BEQZ && Opcode != RISCC::BNEZ)
      return Edge;
    if (!False)
      False = Pred->getNextNode();
    if (!True || !False || True == False || !Pred->isSuccessor(True) ||
        !Pred->isSuccessor(False) ||
        Succ != (Opcode == RISCC::BEQZ ? True : False))
      return Edge;
    PhysicalValue Zero = Edge[RISCC::R0];
    // A constant already needs no inference. A nonzero constant would make
    // this edge unreachable; do not manufacture facts from that contradiction.
    if (Zero.Base == 0)
      return Edge;
    // If R0 = V+A = 0, any still-available V+B equals B-A. This includes
    // the unchanged source of CMPI and copies kept in spill-cache registers.
    // Do not turn stack-pointer updates into redundant-value candidates.
    for (unsigned Reg = 1; Reg != Edge.size(); ++Reg)
      if (Reg != SP && IsStorageReg(Reg) && Edge[Reg].Base == Zero.Base)
        Edge[Reg] = {0, (Edge[Reg].Offset - Zero.Offset) & Mask};
    return Edge;
  };
  bool Changed = false;
  ReversePostOrderTraversal<MachineFunction *> RPO(&MF);
  for (MachineBasicBlock *MBB : RPO) {
    DenseMap<int64_t, PhysicalValue> StackValues;
    State Values(TRI.getNumRegs());
    for (PhysicalValue &V : Values)
      V = Fresh();
    // Opaque definitions cannot carry across iterations. A constant can,
    // provided every backedge independently establishes the same value.
    if (!MBB->pred_empty() && !MBB->isEHPad() && !MBB->hasAddressTaken()) {
      bool Known = llvm::all_of(MBB->predecessors(), [&](auto *Pred) {
        return ExitValues.contains(Pred);
      });
      if (!Known && MBB != &MF.front() && !STI.isNano()) {
        for (MCPhysReg R : *STI.getGPRClass()) {
          if (R == SP || !MBB->isLiveIn(R))
            continue;
          std::optional<uint32_t> Common;
          auto Matches = [&](MachineBasicBlock *Pred) {
            auto It = ExitValues.find(Pred);
            uint32_t Value;
            if (It != ExitValues.end()) {
              PhysicalValue V = It->second[R];
              if (V.Base)
                return false;
              Value = V.Offset;
            } else {
              auto Def = Pred->instr_rbegin();
              unsigned Budget = 32;
              while (Def != Pred->instr_rend() &&
                     !Def->modifiesRegister(R, &TRI)) {
                if (!Budget-- || Def->isCall() || Def->isInlineAsm() ||
                    Def->isBundled() || Def->hasUnmodeledSideEffects())
                  return false;
                ++Def;
              }
              if (Def == Pred->instr_rend() || Def->getOpcode() != LoadOp ||
                  Def->isBundled() || Def->getNumOperands() != 2 ||
                  Def->getOperand(0).getReg() != R ||
                  !Def->getOperand(1).isImm())
                return false;
              Value = uint32_t(Def->getOperand(1).getImm()) & Mask;
            }
            if (!Common)
              Common = Value;
            return Value == *Common;
          };
          if (llvm::all_of(MBB->predecessors(), Matches))
            Values[R] = {0, *Common};
        }
      } else if (Known) {
        SmallVector<State, 4> Incoming;
        for (MachineBasicBlock *Pred : MBB->predecessors())
          Incoming.push_back(EdgeValues(Pred, MBB));
        const State &First = Incoming.front();
        for (unsigned Reg = 1; Reg != Values.size(); ++Reg) {
          if (!IsStorageReg(Reg))
            continue;
          if (llvm::all_of(Incoming, [&](const State &V) {
                return V[Reg] == First[Reg];
              })) {
            Values[Reg] = First[Reg];
            continue;
          }
          // Equalities can survive a join even when the individual incoming
          // definitions differ. Keep only relations proved on every edge.
          for (unsigned Other = 1; Other < Reg; ++Other) {
            if (!IsStorageReg(Other) || First[Reg].Base != First[Other].Base)
              continue;
            uint32_t Delta = (First[Reg].Offset - First[Other].Offset) & Mask;
            if (llvm::all_of(Incoming, [&](const State &V) {
                  return V[Reg].Base == V[Other].Base &&
                         ((V[Reg].Offset - V[Other].Offset) & Mask) == Delta;
                })) {
              Values[Reg] = Values[Other];
              Values[Reg].Offset = (Values[Reg].Offset + Delta) & Mask;
              break;
            }
          }
        }
      }
    }
    bool SawTerminator = false;
    for (auto I = MBB->begin(); I != MBB->end();) {
      MachineInstr &MI = *I++;
      if (MI.isDebugInstr())
        continue;
      if (MI.isCall() && !MI.isInlineAsm() &&
          !MI.getFlag(MachineInstr::FrameSetup) &&
          !MI.getFlag(MachineInstr::FrameDestroy) &&
          llvm::any_of(MI.operands(), [](const MachineOperand &MO) {
            return MO.isRegMask();
          })) {
        // Calls may change any memory, but the explicit definitions and the
        // call mask fully describe their effects on physical registers.
        for (unsigned Reg = 1; Reg != Values.size(); ++Reg)
          if (MI.modifiesRegister(Reg, &TRI))
            Values[Reg] = Fresh();
        StackValues.clear();
        SawTerminator |= MI.isTerminator();
        continue;
      }
      if (MI.isCall() || MI.isInlineAsm() || MI.hasUnmodeledSideEffects() ||
          MI.getFlag(MachineInstr::FrameSetup) ||
          MI.getFlag(MachineInstr::FrameDestroy) ||
          (SawTerminator && !MI.isTerminator())) {
        for (PhysicalValue &V : Values)
          V = Fresh();
        StackValues.clear();
        continue;
      }
      if (MI.mayStore() || MI.modifiesRegister(SP, &TRI) ||
          (MI.mayLoad() && MI.hasOrderedMemoryRef()))
        StackValues.clear();
      SawTerminator |= MI.isTerminator();
      Register Dst;
      std::optional<PhysicalValue> Result;
      unsigned Op = MI.getOpcode();
      bool IsLiteral = false;
      bool SharedAddress = false;
      // If D already contains S+A, rebuilding S+B needs only D += B-A.
      // The copied intermediate value must not be observed. Leave memory
      // instructions in place and preserve the original instruction count
      // unless the MOV can actually be deleted.
      if (Op == MoveOp && MI.getNumOperands() == 2 &&
          !MI.getOperand(1).isUndef() && !isPhysicalValueBarrier(MI)) {
        Register D = MI.getOperand(0).getReg();
        Register S = MI.getOperand(1).getReg();
        if (D != SP && Values[D].Base == Values[S].Base) {
          unsigned Scanned = 0;
          MachineInstr *Add = nullptr;
          for (auto J = I; J != MBB->end() && Scanned++ != 16; ++J) {
            if (isPhysicalValueBarrier(*J))
              break;
            if (J->getOpcode() == AddOp && J->getNumOperands() == 3 &&
                J->getOperand(0).getReg() == D &&
                J->getOperand(1).getReg() == D && !J->getOperand(1).isUndef()) {
              Add = &*J;
              break;
            }
            if (J->readsRegister(D, &TRI) || J->modifiesRegister(D, &TRI))
              break;
          }
          if (Add) {
            uint32_t Delta = (Values[S].Offset + Add->getOperand(2).getImm() -
                              Values[D].Offset) &
                             Mask;
            int64_t SignedDelta = SignExtend64(Delta, STI.isRC32() ? 32 : 16);
            if (isInt<8>(SignedDelta)) {
              Add->getOperand(2).setImm(SignedDelta);
              MI.eraseFromParent();
              Changed = true;
              continue;
            }
          }
        }
      }
      if ((Op == MoveOp || Op == RISCC::MFS || Op == RISCC::MTS) &&
          MI.getNumOperands() == 2 && IsStorageReg(MI.getOperand(0).getReg()) &&
          IsStorageReg(MI.getOperand(1).getReg()) &&
          !MI.getOperand(1).isUndef()) {
        Dst = MI.getOperand(0).getReg();
        Result = Values[MI.getOperand(1).getReg()];
      } else if (Op == SubOp && MI.getNumOperands() == 3 && !MI.isBundled() &&
                 !MI.getOperand(1).isUndef() && !MI.getOperand(2).isUndef()) {
        Dst = MI.getOperand(0).getReg();
        Result = Fresh();
        Differences[Result->Base] = {Values[MI.getOperand(1).getReg()],
                                     Values[MI.getOperand(2).getReg()]};
      } else if (Op == CompareOp && MI.getNumOperands() == 3 &&
                 !MI.getOperand(0).isUndef()) {
        Dst = RISCC::R0;
        Result = Values[MI.getOperand(0).getReg()];
        Result->Offset = (Result->Offset - MI.getOperand(1).getImm()) & Mask;
      } else if (Op == AddOp && MI.getNumOperands() == 3 &&
                 !MI.getOperand(1).isUndef()) {
        Dst = MI.getOperand(0).getReg();
        Result = Values[MI.getOperand(1).getReg()];
        Result->Offset = (Result->Offset + MI.getOperand(2).getImm()) & Mask;
      } else if (Op == LoadOp && MI.getNumOperands() == 2) {
        Dst = MI.getOperand(0).getReg();
        Result = PhysicalValue{0, uint32_t(MI.getOperand(1).getImm()) & Mask};
      } else if (Op == RISCC::LDPC &&
                 MI.getNumOperands() == 2 && MI.getOperand(1).isCPI() &&
                 MI.getOperand(1).getOffset() == 0 &&
                 !MI.hasOrderedMemoryRef()) {
        unsigned CPI = MI.getOperand(1).getIndex();
        const auto &Entry = MF.getConstantPool()->getConstants()[CPI];
        Dst = MI.getOperand(0).getReg();
        const auto *C = Entry.isMachineConstantPoolEntry()
                            ? nullptr
                            : dyn_cast<ConstantInt>(Entry.Val.ConstVal);
        if (C) {
          if (C->getBitWidth() == (STI.isRC32() ? 32u : 16u))
            Result = PhysicalValue{0, uint32_t(C->getZExtValue()) & Mask};
        } else if (STI.isRC32() && MF.getFunction().hasOptSize() &&
                   !Entry.isMachineConstantPoolEntry()) {
          // lowerGlobalAddress emits ptrtoint(symbol) [+ addend]. Keep the
          // addend separate so a resident base can serve nearby narrow fields
          // even when each address occupies a different constant pool slot.
          const Constant *Base = Entry.Val.ConstVal;
          uint32_t Offset = 0;
          if (auto *Expr = dyn_cast<ConstantExpr>(Base);
              Expr && Expr->getOpcode() == Instruction::Add &&
              Expr->getType()->isIntegerTy(32) &&
              isa<ConstantInt>(Expr->getOperand(1))) {
            Base = Expr->getOperand(0);
            Offset = cast<ConstantInt>(Expr->getOperand(1))->getZExtValue();
          }
          if (auto *Ptr = dyn_cast<ConstantExpr>(Base);
              Ptr && Ptr->getOpcode() == Instruction::PtrToInt &&
              Ptr->getType()->isIntegerTy(32) &&
              isa<GlobalValue>(Ptr->getOperand(0))) {
            Result = GlobalBases.try_emplace(Base, Fresh()).first->second;
            Result->Offset = Offset;
            // Avoid adding address dependencies when another use still
            // requires the same pool word. Exact register copies remain free.
            SharedAddress = PoolUses.lookup(CPI) > 1;
          }
        }
        if (!Result && !C)
          Result = LiteralValues.try_emplace(CPI, Fresh()).first->second;
        IsLiteral = Result.has_value();
      } else if (!STI.isRC32() &&
                 (Op == RISCC::LDI16 || Op == RISCC::LUI) &&
                 MI.getNumOperands() == 2 && MI.getOperand(1).isImm()) {
        Dst = MI.getOperand(0).getReg();
        uint32_t Value = MI.getOperand(1).getImm();
        Result =
            PhysicalValue{0, (Op == RISCC::LUI ? Value << 8 : Value) & Mask};
        IsLiteral = true;
      } else if (Op == TII.getNativeOpcode(RISCC::LD) &&
                 MI.getNumOperands() == 3 &&
                 MI.getOperand(0).getReg() != SP &&
                 MI.getOperand(1).isReg() && !MI.getOperand(1).isUndef() &&
                 MI.getOperand(1).getReg() == SP &&
                 MI.getOperand(2).isImm() && MI.hasOneMemOperand() &&
                 !MI.hasOrderedMemoryRef() &&
                 isa_and_nonnull<FixedStackPseudoSourceValue>(
                     (*MI.memoperands_begin())->getPseudoValue())) {
        Dst = MI.getOperand(0).getReg();
        int64_t Offset = MI.getOperand(2).getImm();
        auto Prior = StackValues.find(Offset);
        Result = Prior == StackValues.end() ? Fresh() : Prior->second;
        if (Prior != StackValues.end())
          for (MCPhysReg Reg : *STI.getGPRClass()) {
            if (Reg == SP || !(Values[Reg] == *Result))
              continue;
            MI.setDesc(STI.getInstrInfo()->get(MoveOp));
            MI.getOperand(1).setReg(Reg);
            MI.getOperand(1).setIsKill(false);
            MI.removeOperand(2);
            MI.dropMemRefs(MF);
            Changed = true;
            break;
          }
        StackValues[Offset] = *Result;
      }
      // Unsigned A < B iff A < (A - B) modulo XLEN. When the difference
      // survives a high-word equality test, avoid reloading B for the borrow.
      // The comparison must overwrite the reload, not leave B live afterwards.
      if (Op == RISCC::MFS && Result && Dst != SP && !MI.isBundled() &&
          !MI.getPreInstrSymbol() && !MI.getPostInstrSymbol() &&
          !MI.peekDebugInstrNum() && !Values[Dst].Offset && I != MBB->end() &&
          !I->isBundled() && I->getOpcode() == BorrowOp &&
          I->getNumOperands() == 3 && I->getOperand(0).getReg() == Dst &&
          I->getOperand(2).getReg() == Dst &&
          I->getOperand(1).getReg() != Dst && !I->getOperand(1).isUndef() &&
          !I->getOperand(2).isUndef()) {
        auto It = Differences.find(Values[Dst].Base);
        if (It != Differences.end() && It->second.second == *Result &&
            It->second.first == Values[I->getOperand(1).getReg()]) {
          MI.eraseFromParent();
          Changed = true;
          continue;
        }
      }
      // Do not erase stack-pointer updates, even an apparent identity: their
      // position can matter to unwind/debug information.
      if (Result && Dst != SP && Values[Dst] == *Result) {
        MI.eraseFromParent();
        Changed = true;
        continue;
      }
      if (IsLiteral && Dst != SP)
        for (MCPhysReg Reg : *STI.getGPRClass()) {
          if (Reg == SP || !(Values[Reg] == *Result))
            continue;
          MI.setDesc(STI.getInstrInfo()->get(MoveOp));
          MI.getOperand(1).ChangeToRegister(Reg, false);
          MI.getOperand(1).setIsRenamable(true);
          MI.dropMemRefs(MF);
          Changed = true;
          break;
        }
      // A nearby known value can supply a literal with one compact ADDI,
      // or CMPI when the destination is R0. Do not add a copy or another
      // live temporary: the replacement must be a single instruction.
      // Pool users can then disappear even when the constant was originally
      // shared at several sites. The same relation also handles RC16 LDI16.
      if (MF.getFunction().hasOptSize() && IsLiteral && !SharedAddress &&
          Dst != SP && MI.getOpcode() == Op && !MI.isBundled()) {
        bool Replaced = false;
        for (MCPhysReg Reg : *STI.getGPRClass()) {
          if (Reg == SP ||
              (Reg != Dst && (Dst != RISCC::R0 || STI.isNano())) ||
              Values[Reg].Base != Result->Base)
            continue;
          int64_t Delta =
              SignExtend64((Result->Offset - Values[Reg].Offset) & Mask,
                           STI.isRC32() ? 32 : 16);
          if (!isInt<8>(Reg == Dst ? Delta : -Delta))
            continue;
          if (Reg == Dst)
            BuildMI(*MBB, MI, MI.getDebugLoc(), TII.get(AddOp))
                .add(MI.getOperand(0))
                .addReg(Reg, RegState::Renamable)
                .addImm(Delta);
          else {
            auto Compare =
                BuildMI(*MBB, MI, MI.getDebugLoc(), TII.get(CompareOp))
                    .addReg(Reg, RegState::Renamable)
                    .addImm(-Delta);
            Compare->getOperand(2).setIsDead(MI.getOperand(0).isDead());
          }
          MI.eraseFromParent();
          Values[Dst] = *Result;
          Changed = true;
          Replaced = true;
          break;
        }
        // I already points past the replaced load. Its only definition
        // is Dst, whose identity has just been updated.
        if (Replaced)
          continue;
      }
      // A cached spill may still have a live copy in a GPR. Expose that copy
      // to ordinary copy propagation, which cannot substitute an S register
      // into an ALU instruction. This never introduces a new instruction.
      if (Op == RISCC::MFS && Result)
        for (MCPhysReg Reg : *STI.getGPRClass()) {
          if (Reg == SP || !(Values[Reg] == *Result))
            continue;
          MI.setDesc(STI.getInstrInfo()->get(MoveOp));
          MI.getOperand(1).setReg(Reg);
          MI.getOperand(1).setIsKill(false);
          Changed = true;
          break;
        }
      for (unsigned Reg = 1; Reg != Values.size(); ++Reg)
        if (MI.modifiesRegister(Reg, &TRI))
          Values[Reg] = Fresh();
      if (Result)
        Values[Dst] = *Result;
    }
    ExitValues[MBB] = std::move(Values);
  }
  // Do not mutate the CFG while traversing its original reverse postorder.
  // analyzeBranch guarantees that the exit R0 is also the condition's R0:
  // only an optional unconditional branch can follow the conditional branch.
  for (MachineBasicBlock &MBB : MF) {
    auto It = ExitValues.find(&MBB);
    if (It != ExitValues.end() && It->second[RISCC::R0].Base == 0)
      Changed |= foldConstantBranch(MBB, It->second[RISCC::R0].Offset, STI);
  }
  if (Changed) {
    // Deleting an entry copy/compare can make its destination live across
    // the predecessor edge. Preserve existing live-ins and propagate these
    // additional uses to a fixed point, including reserved spill-cache S regs.
    bool Added;
    do {
      Added = false;
      for (MachineBasicBlock &MBB : llvm::reverse(MF)) {
        LivePhysRegs Live;
        computeLiveIns(Live, MBB);
        for (MCPhysReg Reg : Live)
          if (IsStorageReg(Reg) && Reg != SP && !MBB.isLiveIn(Reg)) {
            MBB.addLiveIn(Reg);
            Added = true;
          }
        MBB.sortUniqueLiveIns();
      }
    } while (Added);
    for (MachineBasicBlock &MBB : MF)
      recomputeLivenessFlags(MBB);
  }
  return Changed;
}

// Decide after allocation and value reuse, when the remaining pool users are
// known. A single LDPC plus its four-byte literal costs at least six bytes;
// one or two compact instructions are smaller without needing a temporary.
// Shared entries retain their loads, since duplicating their synthesis may
// cost more than the literal. Symbolic, offset and ordered loads stay intact.
// Restrict this to size optimization: two ALU instructions can take longer
// than a literal load, even when their combined encoding is smaller.
static bool synthesizeUnsharedConstants(MachineFunction &MF) {
  const auto &STI = MF.getSubtarget<RISCCSubtarget>();
  const MCRegister SP = STI.getStackPointer();
  if (!STI.isRC32() || !MF.getFunction().hasOptSize())
    return false;
  const auto &TII = *STI.getInstrInfo();
  auto Uses = countPoolUses(MF);
  bool Changed = false;
  for (MachineBasicBlock &MBB : MF) {
    for (auto I = MBB.begin(); I != MBB.end();) {
      MachineInstr &MI = *I++;
      if (MI.getOpcode() != RISCC::LDPC || MI.getNumOperands() != 2 ||
          !MI.getOperand(1).isCPI() || MI.getOperand(1).getOffset() != 0 ||
          MI.hasOrderedMemoryRef() || MI.isBundled() ||
          MI.getFlag(MachineInstr::FrameSetup) ||
          MI.getFlag(MachineInstr::FrameDestroy) ||
          MI.getOperand(0).getReg() == SP)
        continue;
      unsigned CPI = MI.getOperand(1).getIndex();
      const auto &Entry = MF.getConstantPool()->getConstants()[CPI];
      if (Uses.lookup(CPI) != 1 || Entry.isMachineConstantPoolEntry())
        continue;
      const auto *C = dyn_cast<ConstantInt>(Entry.Val.ConstVal);
      if (!C || C->getBitWidth() != 32)
        continue;
      auto Sequence = RISCCMatInt::generate(C->getValue(), STI);
      if (Sequence.empty())
        continue;
      Register Dst = MI.getOperand(0).getReg();
      for (unsigned Index = 0; Index != Sequence.size(); ++Index) {
        const auto &Inst = Sequence[Index];
        auto New = BuildMI(MBB, MI, MI.getDebugLoc(),
                           TII.get(TII.getNativeOpcode(Inst.Opcode)), Dst);
        if (Inst.Opcode == RISCC::ADD)
          New.addReg(Dst).addReg(Dst, RegState::Kill);
        else {
          if (Index)
            New.addReg(Dst, RegState::Kill);
          New.addImm(Inst.Immediate);
        }
        New->getOperand(0).setIsDead(Index + 1 == Sequence.size() &&
                                     MI.getOperand(0).isDead());
      }
      MI.eraseFromParent();
      Changed = true;
    }
  }
  return Changed;
}

// Arithmetic right shifts preserve the native sign bit. Once allocation and
// scheduling expose a dead branch value, an in-place shift is unnecessary if
// its only remaining observation is BLTZ/BGEZ. Keep earlier definitions and
// any shift whose numerical result is still observable on either successor.
static bool removeSignBranchShifts(MachineFunction &MF) {
  const auto &STI = MF.getSubtarget<RISCCSubtarget>();
  if (!MF.getFunction().hasOptSize() ||
      STI.isNano() ||
      !MF.getProperties().hasProperty(
          MachineFunctionProperties::Property::TracksLiveness))
    return false;
  const auto &TII = *STI.getInstrInfo();
  const auto &TRI = *STI.getRegisterInfo();
  const unsigned ShiftOp = TII.getNativeOpcode(RISCC::SRAI);
  auto IsBarrier = [](const MachineInstr &MI) {
    return isPhysicalValueBarrier(MI) || MI.isBundled() || MI.isBundle() ||
           MI.isMetaInstruction() || MI.isPosition() ||
           MI.getPreInstrSymbol() || MI.getPostInstrSymbol();
  };
  auto IsInPlaceShift = [&](const MachineInstr &MI) {
    if (MI.getOpcode() != ShiftOp || MI.getNumOperands() != 3)
      return false;
    const auto &Dst = MI.getOperand(0);
    const auto &Src = MI.getOperand(1);
    const auto &Amount = MI.getOperand(2);
    return Dst.isReg() && Dst.isDef() && !Dst.isImplicit() &&
           !Dst.getSubReg() && Dst.getReg() == RISCC::R0 && Src.isReg() &&
           Src.isUse() && !Src.isImplicit() && !Src.isUndef() &&
           !Src.getSubReg() && Src.getReg() == RISCC::R0 && Amount.isImm() &&
           Amount.getImm() >= 1 &&
           Amount.getImm() <= (STI.hasWideShift() ? 8 : 1);
  };
  bool Changed = false;
  for (MachineBasicBlock &MBB : MF) {
    LivePhysRegs Live(TRI);
    Live.addLiveOuts(MBB);
    bool BlockChanged = false;
    for (auto I = MBB.end(); I != MBB.begin();) {
      MachineInstr &MI = *--I;
      if ((MI.getOpcode() == RISCC::BLTZ || MI.getOpcode() == RISCC::BGEZ) &&
          !MI.isBundled() && !Live.contains(RISCC::R0)) {
        auto Before = I;
        while (Before != MBB.begin()) {
          auto Prev = std::prev(Before);
          if (IsBarrier(*Prev))
            break;
          if (IsInPlaceShift(*Prev)) {
            Prev->eraseFromParent();
            BlockChanged = true;
          } else {
            if (Prev->readsRegister(RISCC::R0, &TRI) ||
                Prev->modifiesRegister(RISCC::R0, &TRI))
              break;
            Before = Prev;
          }
        }
      }
      Live.stepBackward(MI);
    }
    if (BlockChanged) {
      recomputeLivenessFlags(MBB);
      Changed = true;
    }
  }
  return Changed;
}

// Form a native sign mask as 0 - (Src < 0) when that is shorter than a chain
// of arithmetic shifts. Choosing the scratch after allocation requires no
// new local spill or frame change; IPRA still observes its clobber at callers.
// Run after frame lowering and scheduling: only an already available,
// non-pristine register may be used.
static bool optimizeLateSignMasks(MachineFunction &MF) {
  const auto &STI = MF.getSubtarget<RISCCSubtarget>();
  if (!MF.getFunction().hasOptSize() || STI.isNano() ||
      !MF.getProperties().hasProperty(
          MachineFunctionProperties::Property::TracksLiveness))
    return false;
  const auto &TII = *STI.getInstrInfo();
  const auto &TRI = *STI.getRegisterInfo();
  const auto &MRI = MF.getRegInfo();
  const auto &MFI = MF.getFrameInfo();
  const unsigned ShiftOp = TII.getNativeOpcode(RISCC::SRAI);
  const unsigned ZeroOp = TII.getNativeOpcode(RISCC::LDI);
  const unsigned LessOp = TII.getNativeOpcode(RISCC::SLT);
  const unsigned SubOp = TII.getNativeOpcode(RISCC::SUB);
  const unsigned Bits = STI.getXLenVT().getSizeInBits();
  const unsigned NewBytes = TII.get(ZeroOp).getSize() +
                            TII.get(LessOp).getSize() +
                            TII.get(SubOp).getSize();
  auto IsGPR = [&](Register Reg) {
    return Reg.isPhysical() && Reg != RISCC::R7 &&
           STI.getGPRClass()->contains(Reg);
  };
  auto IsShift = [&](const MachineInstr &MI) {
    if (MI.getOpcode() != ShiftOp || MI.getNumOperands() != 3 ||
        isPhysicalValueBarrier(MI) || MI.isBundled() || MI.isPosition() ||
        MI.getPreInstrSymbol() || MI.getPostInstrSymbol())
      return false;
    const auto &Dst = MI.getOperand(0);
    const auto &Src = MI.getOperand(1);
    const auto &Amount = MI.getOperand(2);
    return Dst.isReg() && Dst.isDef() && !Dst.isImplicit() &&
           !Dst.getSubReg() && IsGPR(Dst.getReg()) && Src.isReg() &&
           Src.isUse() && !Src.isImplicit() && !Src.isUndef() &&
           !Src.getSubReg() && IsGPR(Src.getReg()) && Amount.isImm() &&
           Amount.getImm() >= 1 &&
           Amount.getImm() <= (STI.hasWideShift() ? 8 : 1);
  };
  auto IsPristine = [&](MCPhysReg Reg) {
    return TRI.isCalleeSavedPhysReg(Reg, MF) &&
           (!MFI.isCalleeSavedInfoValid() ||
            llvm::none_of(MFI.getCalleeSavedInfo(), [&](const auto &Saved) {
              return Saved.getReg() == Reg;
            }));
  };
  bool Changed = false;
  for (MachineBasicBlock &MBB : MF) {
    LivePhysRegs Live(TRI);
    Live.addLiveOuts(MBB);
    bool BlockChanged = false;
    for (auto I = MBB.end(); I != MBB.begin();) {
      MachineInstr &Last = *--I;
      if (!IsShift(Last)) {
        Live.stepBackward(Last);
        continue;
      }
      auto First = I;
      const Register Dst = Last.getOperand(0).getReg();
      unsigned Amount = Last.getOperand(2).getImm();
      unsigned Bytes = TII.getInstSizeInBytes(Last);
      while (Amount < Bits - 1 && First != MBB.begin()) {
        auto Prev = std::prev(First);
        if (!IsShift(*Prev) ||
            Prev->getOperand(0).getReg() != First->getOperand(1).getReg())
          break;
        Register Temp = Prev->getOperand(0).getReg();
        // Earlier results can change registers, but no intermediate value
        // other than the final destination may remain observable afterwards.
        if (Temp != Dst && Live.contains(Temp))
          break;
        Amount += Prev->getOperand(2).getImm();
        Bytes += TII.getInstSizeInBytes(*Prev);
        First = Prev;
      }
      MCPhysReg Scratch = 0;
      const Register Src = First->getOperand(1).getReg();
      if (Amount >= Bits - 1 && Bytes > NewBytes)
        for (MCPhysReg Reg : *STI.getGPRClass())
          if (Reg != Src && Reg != Dst && Live.available(MRI, Reg) &&
              !IsPristine(Reg)) {
            Scratch = Reg;
            break;
          }
      if (!Scratch) {
        Live.stepBackward(Last);
        continue;
      }
      const DebugLoc DL = First->getDebugLoc();
      auto Zero = BuildMI(MBB, First, DL, TII.get(ZeroOp), Scratch).addImm(0);
      auto Less = BuildMI(MBB, First, DL, TII.get(LessOp), Dst)
                      .addReg(Src)
                      .addReg(Scratch);
      auto Negate = BuildMI(MBB, First, DL, TII.get(SubOp), Dst)
                        .addReg(Scratch)
                        .addReg(Dst);
      MBB.erase(First, std::next(I));
      I = Zero->getIterator();
      Live.stepBackward(*Negate);
      Live.stepBackward(*Less);
      Live.stepBackward(*Zero);
      BlockChanged = true;
    }
    if (BlockChanged) {
      recomputeLivenessFlags(MBB);
      Changed = true;
    }
  }
  return Changed;
}

// Return directly through an available GPR instead of copying its address to
// an S register first. Only call-clobbered, ordinary S registers may lose the
// write: S0/S1 have runtime roles, and S5/S6 must retain their restored values.
// Do this after frame lowering, when all epilogue scratch clobbers are known.
static bool foldReturnTransfers(MachineFunction &MF) {
  const auto &STI = MF.getSubtarget<RISCCSubtarget>();
  if (STI.isNano())
    return false;
  const auto &TII = *STI.getInstrInfo();
  const auto &TRI = *STI.getRegisterInfo();
  bool Changed = false;
  for (MachineBasicBlock &MBB : MF) {
    if (!MBB.succ_empty())
      continue;
    auto Ret = MBB.getLastNonDebugInstr();
    if (Ret == MBB.end() || Ret->isBundled())
      continue;
    Register Link;
    switch (Ret->getOpcode()) {
    default:
      continue;
    case RISCC::RETS:
      Link = RISCC::S3;
      break;
    case RISCC::LINK_S7_RET:
      Link = RISCC::S7;
      break;
    case RISCC::RET:
      Link = Ret->getOperand(0).getReg();
      break;
    }
    if (Link != RISCC::S2 && Link != RISCC::S3 && Link != RISCC::S4 &&
        Link != RISCC::S7)
      continue;
    for (auto I = Ret; I != MBB.begin();) {
      MachineInstr &MI = *--I;
      // Do not change the address's location across an observable boundary,
      // or remove a transfer whose S-register result has another use.
      if (MI.isDebugInstr() || MI.isCFIInstruction() || MI.isCall() ||
          MI.isTerminator() || MI.isInlineAsm() || MI.isBundled() ||
          MI.hasUnmodeledSideEffects() || MI.readsRegister(Link, &TRI))
        break;
      if (!MI.modifiesRegister(Link, &TRI))
        continue;
      if (MI.getOpcode() != RISCC::MTS || MI.getNumOperands() != 2 ||
          MI.getOperand(0).getReg() != Link || MI.getOperand(1).isUndef() ||
          MI.getOperand(1).getSubReg())
        break;
      Register Target = MI.getOperand(1).getReg();
      if (!STI.getGPRClass()->contains(Target) ||
          llvm::any_of(make_range(std::next(I), Ret),
                       [&](const MachineInstr &Between) {
                         return Between.modifiesRegister(Target, &TRI);
                       }))
        break;
      auto NewRet =
          BuildMI(MBB, Ret, Ret->getDebugLoc(), TII.get(RISCC::RET_REG))
              .addReg(Target);
      NewRet->setFlags(Ret->getFlags());
      for (const MachineOperand &MO : Ret->implicit_operands())
        if (!MO.isReg() || MO.getReg() != Link)
          NewRet.add(MO);
      Ret->eraseFromParent();
      MI.eraseFromParent();
      recomputeLivenessFlags(MBB);
      Changed = true;
      break;
    }
  }
  return Changed;
}

// A subword load has no displacement. Instead of copying a pointer to
// form an intermediate address, split its next update around the load.
static bool splitPointerUpdates(MachineFunction &MF) {
  const auto &STI = MF.getSubtarget<RISCCSubtarget>();
  const MCRegister SP = STI.getStackPointer();
  const auto &TII = *STI.getInstrInfo();
  const auto &TRI = *STI.getRegisterInfo();
  const unsigned Mov = TII.getNativeOpcode(RISCC::MOV);
  const unsigned Add = TII.getNativeOpcode(RISCC::ADDI);
  bool Changed = false;
  for (MachineBasicBlock &BB : MF) {
    if (!BB.isSuccessor(&BB))
      continue;
    bool Local = false;
    for (MachineInstr &Copy : make_early_inc_range(BB)) {
      if (Copy.getOpcode() != Mov || Copy.getNumOperands() != 2 ||
          Copy.isBundled() || isPhysicalValueBarrier(Copy) ||
          Copy.getOperand(1).isUndef() || Copy.peekDebugInstrNum() ||
          Copy.getPreInstrSymbol() || Copy.getPostInstrSymbol())
        continue;
      Register Base = Copy.getOperand(1).getReg();
      Register Tmp = Copy.getOperand(0).getReg();
      if (Base == Tmp || Base == SP || Tmp == SP)
        continue;
      MachineInstr *Offset = nullptr, *Load = nullptr;
      unsigned Budget = 32;
      for (auto I = std::next(Copy.getIterator()); I != BB.end() && Budget--;
           ++I) {
        if (isPhysicalValueBarrier(*I) || I->isBundled() || I->isBundle() ||
            I->isMetaInstruction() || I->isPosition())
          break;
        if (I->readsRegister(Base, &TRI) || I->modifiesRegister(Base, &TRI)) {
          if (!Load || I->getOpcode() != Add || I->getNumOperands() != 3 ||
              I->getOperand(0).getReg() != Base ||
              I->getOperand(1).getReg() != Base || I->getOperand(1).isUndef() ||
              !I->getOperand(2).isImm() || I->getOperand(2).getTargetFlags())
            break;
          int64_t Rest =
              I->getOperand(2).getImm() - Offset->getOperand(2).getImm();
          if (!isInt<8>(Rest))
            break;
          Offset->getOperand(0).setReg(Base);
          Offset->getOperand(1).setReg(Base);
          Load->getOperand(1).setReg(Base);
          I->getOperand(2).setImm(Rest);
          I->clearFlag(MachineInstr::NoSWrap);
          I->clearFlag(MachineInstr::NoUWrap);
          Copy.eraseFromParent();
          Local = true;
          break;
        }
        if (Load ||
            (!I->readsRegister(Tmp, &TRI) && !I->modifiesRegister(Tmp, &TRI)))
          continue;
        if (I->getNumOperands() < 2 || !I->getOperand(0).isReg() ||
            I->getOperand(0).getReg() != Tmp || !I->getOperand(1).isReg() ||
            I->getOperand(1).getReg() != Tmp || I->getOperand(1).isUndef())
          break;
        if (!Offset && I->getOpcode() == Add && I->getNumOperands() == 3 &&
            I->getOperand(2).isImm() && !I->getOperand(2).getTargetFlags() &&
            I->getOperand(0).isRenamable() && I->getOperand(1).isRenamable())
          Offset = &*I;
        else if (Offset && I->mayLoad() && I->getNumOperands() == 2 &&
                 I->getOperand(0).isDef() && I->getOperand(1).isUse() &&
                 I->getOperand(1).isRenamable())
          Load = &*I;
        else
          break;
      }
    }
    if (Local) {
      recomputeLivenessFlags(BB);
      Changed = true;
    }
  }
  return Changed;
}

// LD T, [A]; ...; MOV S, D; MOV D, T  ->  MOV S, D; LD D, [A]; ...
// Save the outgoing value before loading its replacement. Even volatile loads
// retain their order, addresses and memory operands; only the save moves.
static bool foldLoadHandoffs(MachineFunction &MF) {
  if (!MF.getProperties().hasProperty(
          MachineFunctionProperties::Property::TracksLiveness))
    return false;
  const auto &STI = MF.getSubtarget<RISCCSubtarget>();
  const MCRegister SP = STI.getStackPointer();
  const auto &TII = *STI.getInstrInfo();
  const auto &TRI = *STI.getRegisterInfo();
  const unsigned LD = TII.getNativeOpcode(RISCC::LD);
  const unsigned Mov = TII.getNativeOpcode(RISCC::MOV);
  auto Plain = [](const MachineInstr &MI, unsigned Op, unsigned Count) {
    return MI.getOpcode() == Op && MI.getNumOperands() == Count &&
           !MI.isBundled() && !isPhysicalValueBarrier(MI) &&
           !MI.getPreInstrSymbol() && !MI.getPostInstrSymbol() &&
           !MI.peekDebugInstrNum() && MI.getOperand(1).isReg() &&
           !MI.getOperand(1).isUndef();
  };
  auto TryFold = [&](MachineBasicBlock &MBB, MachineBasicBlock::iterator Copy,
                     const LivePhysRegs &Live) {
    if (Copy == MBB.begin() || !Plain(*Copy, Mov, 2) ||
        !Copy->getOperand(1).isRenamable())
      return false;
    auto Save = std::prev(Copy);
    if (!Plain(*Save, Mov, 2))
      return false;
    Register D = Copy->getOperand(0).getReg();
    Register T = Copy->getOperand(1).getReg();
    Register S = Save->getOperand(0).getReg();
    if (Save->getOperand(1).getReg() != D || D == T || D == S || S == T ||
        D == SP || S == SP || T == SP || Live.contains(T))
      return false;
    for (auto J = Save; J != MBB.begin();) {
      if (!Plain(*--J, LD, 3))
        return false;
      Register Base = J->getOperand(1).getReg();
      Register Out = J->getOperand(0).getReg();
      if (Base == S || Out == S || Out == D)
        return false;
      if (Out == T) {
        if (!J->getOperand(0).isRenamable())
          return false;
        J->getOperand(0).setReg(D);
        MBB.splice(J, &MBB, Save);
        return true;
      }
      if (Base == T || Base == D)
        return false;
    }
    return false;
  };
  bool Changed = false;
  for (MachineBasicBlock &MBB : MF) {
    LivePhysRegs Live(TRI);
    Live.addLiveOuts(MBB);
    bool BlockChanged = false;
    for (auto I = MBB.end(); I != MBB.begin();) {
      --I;
      if (TryFold(MBB, I, Live)) {
        I = MBB.erase(I);
        BlockChanged = true;
      } else {
        Live.stepBackward(*I);
      }
    }
    if (BlockChanged) {
      recomputeLivenessFlags(MBB);
      Changed = true;
    }
  }
  return Changed;
}

// MachineBasicBlock::size counts instructions, but the normal iterators
// step over whole bundles. Check before indexing a short sequence.
static bool hasBundles(const MachineBasicBlock &BB) {
  return llvm::any_of(BB.instrs(), [](const MachineInstr &MI) {
    return MI.isBundled() || MI.isBundle();
  });
}

// Limit late unrolling to small, frequently repeated bodies. The entry
// dispatch costs up to four instructions dynamically; pairing saves two
// per complete pair. Larger clones have the same savings but can evict
// hot code from the instruction cache. Budget includes setup and exits.
static bool canDuplicateLoop(MachineBasicBlock &Loop, const RISCCInstrInfo &TII,
                             unsigned ExtraBytes, BranchProbability MinProb) {
  auto *Exit = Loop.getNextNode();
  if (!Exit || Loop.empty() || Loop.succ_size() != 2 ||
      !Loop.isSuccessor(&Loop) || !Loop.isSuccessor(Exit) || Loop.isEHPad() ||
      Exit->isEHPad() || Loop.hasAddressTaken() || hasBundles(Loop) ||
      MachineBranchProbabilityInfo().getEdgeProbability(&Loop, &Loop) < MinProb)
    return false;
  if (const auto *BB = Loop.getBasicBlock(); BB && BB->getTerminator())
    if (auto *ID = BB->getTerminator()->getMetadata(LLVMContext::MD_loop))
      if (findOptionMDForLoopID(ID, "llvm.loop.unroll.disable") ||
          findOptionMDForLoopID(ID, "llvm.loop.disable_nonforced"))
        return false;
  auto &Br = Loop.back();
  if (Br.getOpcode() != RISCC::BNEZ || Br.getNumOperands() != 2 ||
      Br.getOperand(0).getMBB() != &Loop)
    return false;
  for (auto &MI : Loop) {
    if (MI.peekDebugInstrNum() || MI.getPreInstrSymbol() ||
        MI.getPostInstrSymbol() || MI.getFlag(MachineInstr::FrameSetup) ||
        MI.getFlag(MachineInstr::FrameDestroy) ||
        llvm::any_of(MI.operands(), [](const MachineOperand &MO) {
          return MO.isReg() && (MO.isUndef() || MO.getSubReg());
        }))
      return false;
    if (&MI == &Br)
      break;
    if (MI.getOpcode() == RISCC::LDPC || MI.isNotDuplicable() ||
        MI.isTerminator() || MI.isCall() || MI.isInlineAsm() ||
        (MI.isPseudo() && MI.getOpcode() != TII.getNativeOpcode(RISCC::MOV)) ||
        MI.hasUnmodeledSideEffects() || MI.hasOrderedMemoryRef() ||
        MI.getNumImplicitOperands() ||
        llvm::any_of(MI.operands(), [](const MachineOperand &MO) {
          return !MO.isReg() && !MO.isImm();
        }))
      return false;
    ExtraBytes += TII.getInstSizeInBytes(MI);
  }
  return ExtraBytes <= 24;
}

// If the first use of P saves its old value in a dead T before P is
// redefined, alternate their homes. In the first half swap every use and
// definition after the save; in the second half the original names work.
// Neither half needs the save. Both retain their original exit test.
static bool rotateLoopCopies(MachineFunction &MF) {
  if (MF.getFunction().hasOptSize() ||
      MF.getFunction().hasFnAttribute(Attribute::Cold) ||
      !MF.getProperties().hasProperty(
          MachineFunctionProperties::Property::TracksLiveness))
    return false;
  const auto &STI = MF.getSubtarget<RISCCSubtarget>();
  const MCRegister SP = STI.getStackPointer();
  const auto &TII = *STI.getInstrInfo();
  const unsigned Mov = TII.getNativeOpcode(RISCC::MOV);
  bool Changed = false;
  for (MachineBasicBlock &Loop : MF) {
    // Two copies removed, one branch and two exit instructions added.
    if (!canDuplicateLoop(Loop, TII, 2, BranchProbability(3, 4)))
      continue;
    auto *Exit = Loop.getNextNode();
    auto &Br = Loop.back();
    MachineInstr *Save = nullptr;
    Register T, P;
    for (auto &MI : Loop) {
      if (MI.getOpcode() != Mov || MI.getNumOperands() != 2)
        continue;
      T = MI.getOperand(0).getReg();
      P = MI.getOperand(1).getReg();
      if (T == P || T == RISCC::R0 || P == RISCC::R0 || T == SP ||
          P == SP || !Loop.isLiveIn(P) || Loop.isLiveIn(T) ||
          Exit->isLiveIn(T))
        continue;
      // T is dead on entry, so the swapped P cannot be read before its
      // first definition. Check uses before defs even for two-address ops.
      bool Defined = false, Used = false, SeenSave = false;
      bool Valid = llvm::all_of(Loop, [&](const MachineInstr &I) {
        if (&I == &MI) {
          SeenSave = true;
          return I.getOperand(0).isRenamable() && I.getOperand(1).isRenamable();
        }
        if (!Defined && I.readsRegister(P, STI.getRegisterInfo()))
          return false;
        for (const auto &MO : I.operands()) {
          if (!MO.isReg() || (MO.getReg() != P && MO.getReg() != T))
            continue;
          if (!SeenSave || !MO.isRenamable())
            return false;
          if (MO.getReg() == T) {
            if (MO.isDef())
              return false;
            Used = true;
          } else if (MO.isDef())
            Defined = true;
        }
        return true;
      });
      if (Valid && Defined && Used) {
        Save = &MI;
        break;
      }
    }
    if (!Save)
      continue;
    auto *Even = MF.CreateMachineBasicBlock(Loop.getBasicBlock());
    auto *OddExit = MF.CreateMachineBasicBlock();
    MF.insert(Exit->getIterator(), Even);
    MF.insert(Exit->getIterator(), OddExit);
    for (auto LI : Loop.liveins())
      if (LI.PhysReg != P.asMCReg())
        Even->addLiveIn(LI);
    Even->addLiveIn(T);
    Even->sortUniqueLiveIns();
    for (auto LI : Exit->liveins())
      if (LI.PhysReg != P.asMCReg())
        OddExit->addLiveIn(LI);
    OddExit->addLiveIn(T);
    OddExit->sortUniqueLiveIns();
    for (auto S = Loop.succ_begin(); S != Loop.succ_end(); ++S)
      Even->copySuccessor(&Loop, S);
    Loop.replaceSuccessor(&Loop, Even);
    Loop.replaceSuccessor(Exit, OddExit);
    OddExit->addSuccessor(Exit);
    for (auto &MI : Loop) {
      if (&MI == Save)
        continue;
      Even->push_back(MF.CloneMachineInstr(&MI));
      for (auto &MO : MI.operands())
        if (MO.isReg() && (MO.getReg() == P || MO.getReg() == T))
          MO.setReg(MO.getReg() == P ? T : P);
    }
    BuildMI(*Even, Even->end(), Br.getDebugLoc(), TII.get(RISCC::JMP8))
        .addMBB(Exit);
    BuildMI(*OddExit, OddExit->end(), Save->getDebugLoc(), TII.get(Mov), P)
        .addReg(T);
    Save->eraseFromParent();
    Br.setDesc(TII.get(RISCC::BEQZ));
    Br.getOperand(0).setMBB(OddExit);
    recomputeLivenessFlags(Loop);
    recomputeLivenessFlags(*Even);
    recomputeLivenessFlags(*OddExit);
    Changed = true;
  }
  return Changed;
}

// A loop may need both P and P+Step on exit but only P+Step on the
// backedge. If it already copies T to P on entry and saves P back to T
// each trip, carry the induction in T instead. Reconstruct both values
// once on exit, paying for the inverse ADDI with the removed entry copy.
static bool sinkLoopInductionSaves(MachineFunction &MF) {
  if (MF.getFunction().hasOptSize() ||
      MF.getFunction().hasFnAttribute(Attribute::Cold) ||
      !MF.getProperties().hasProperty(
          MachineFunctionProperties::Property::TracksLiveness))
    return false;
  const auto &STI = MF.getSubtarget<RISCCSubtarget>();
  const MCRegister SP = STI.getStackPointer();
  const auto &TII = *STI.getInstrInfo();
  const auto &TRI = *STI.getRegisterInfo();
  const unsigned Mov = TII.getNativeOpcode(RISCC::MOV);
  const unsigned AddI = TII.getNativeOpcode(RISCC::ADDI);
  bool Changed = false;
  struct Candidate {
    MachineInstr *Save, *Step;
    MachineBasicBlock *Exit;
  };
  SmallVector<Candidate, 4> ExitSaves;
  for (auto &Loop : MF) {
    if (Loop.pred_size() != 2 || Loop.succ_size() != 2 ||
        !Loop.isSuccessor(&Loop) || Loop.hasAddressTaken() || Loop.isEHPad() ||
        hasBundles(Loop) ||
        MachineBranchProbabilityInfo().getEdgeProbability(&Loop, &Loop) <
            BranchProbability(3, 4))
      continue;
    auto *Entry = *Loop.pred_begin(), *Exit = *Loop.succ_begin();
    if (Entry == &Loop)
      Entry = *std::next(Loop.pred_begin());
    if (Exit == &Loop)
      Exit = *std::next(Loop.succ_begin());
    if (Entry == Exit || Entry->succ_size() != 1 || Exit->pred_size() != 1 ||
        Entry->isEHPad() || Exit->isEHPad() || Exit->hasAddressTaken() ||
        hasBundles(*Entry) || hasBundles(*Exit))
      continue;
    auto Plain = [](const MachineInstr &MI) {
      return !MI.peekDebugInstrNum() && !MI.getPreInstrSymbol() &&
             !MI.getPostInstrSymbol() && !isPhysicalValueBarrier(MI) &&
             !MI.getNumImplicitOperands() && !MI.getOperand(1).isUndef();
    };
    for (auto &Save : Loop) {
      if (Save.getOpcode() != Mov || Save.getNumOperands() != 2 || !Plain(Save))
        continue;
      Register T = Save.getOperand(0).getReg(), P = Save.getOperand(1).getReg();
      if (P == T || P == SP || T == SP ||
          !Save.getOperand(0).isRenamable() ||
          !Save.getOperand(1).isRenamable() || !Loop.isLiveIn(P) ||
          Loop.isLiveIn(T) || !Exit->isLiveIn(P) || !Exit->isLiveIn(T))
        continue;
      auto Touches = [&](const MachineInstr &MI) {
        return MI.readsRegister(P, &TRI) || MI.modifiesRegister(P, &TRI) ||
               MI.readsRegister(T, &TRI) || MI.modifiesRegister(T, &TRI);
      };
      auto Init =
          llvm::find_if(llvm::reverse(*Entry), [&](const MachineInstr &MI) {
            return Touches(MI) ||
                   (!MI.isUnconditionalBranch() && isPhysicalValueBarrier(MI));
          });
      bool HasCopy = Init != Entry->rend() && Init->getOpcode() == Mov &&
                     Init->getNumOperands() == 2 && Plain(*Init) &&
                     Init->getOperand(0).getReg() == P &&
                     Init->getOperand(1).getReg() == T;
      if (!HasCopy &&
          (STI.isNano() ||
           MF.getTarget().getOptLevel() != CodeGenOptLevel::Aggressive ||
           MachineBranchProbabilityInfo().getEdgeProbability(&Loop, &Loop) <
               BranchProbability(7, 8)))
        continue;
      MachineInstr *Step = nullptr;
      bool SawSave = false;
      SmallVector<MachineOperand *, 4> Uses;
      bool Legal = llvm::all_of(Loop, [&](MachineInstr &MI) {
        if (&MI == &Save) {
          SawSave = true;
          return true;
        }
        if (MI.isTerminator())
          return MI.isBranch() && !Touches(MI);
        if (isPhysicalValueBarrier(MI) || MI.readsRegister(T, &TRI) ||
            MI.modifiesRegister(T, &TRI))
          return false;
        if (!Touches(MI))
          return true;
        if (MI.modifiesRegister(P, &TRI)) {
          if (!SawSave || Step || MI.getOpcode() != AddI ||
              MI.getNumOperands() != 3 || !Plain(MI) ||
              !MI.getOperand(0).isRenamable() ||
              !MI.getOperand(1).isRenamable() ||
              MI.getOperand(1).getReg() != P || !MI.getOperand(2).isImm() ||
              !isInt<8>(MI.getOperand(2).getImm()) ||
              !isInt<8>(-MI.getOperand(2).getImm()))
            return false;
          Step = &MI;
          return true;
        }
        // Plain register-indirect loads accept any GPR as base, even
        // when earlier copy propagation dropped the renamable flag.
        if (!MI.mayLoad() || MI.mayStore() || MI.isPseudo() ||
            MI.getNumExplicitDefs() != 1 || MI.getNumOperands() < 2 ||
            !MI.getOperand(1).isReg() || MI.getOperand(1).getReg() != P ||
            MI.getOperand(1).isTied() || !Plain(MI) ||
            llvm::any_of(llvm::drop_begin(MI.operands(), 2),
                         [](const MachineOperand &MO) { return MO.isReg(); }))
          return false;
        Uses.push_back(&MI.getOperand(1));
        return true;
      });
      if (!Legal || !Step || Uses.empty())
        continue;
      if (!HasCopy) {
        // Without an entry copy the inverse step costs an extra instruction.
        // Keep the original induction register and reconstruct T on exit.
        ExitSaves.push_back({&Save, Step, Exit});
        break;
      }
      for (MachineOperand *Base : Uses)
        Base->setReg(T);
      Step->getOperand(0).setReg(T);
      Step->getOperand(1).setReg(T);
      auto At = Exit->begin();
      Init->setDebugLoc(DebugLoc());
      Exit->splice(At, Entry, Init->getIterator());
      BuildMI(*Exit, At, DebugLoc(), TII.get(AddI), T)
          .addReg(T)
          .addImm(-Step->getOperand(2).getImm());
      Save.eraseFromParent();
      Loop.removeLiveIn(P);
      Loop.addLiveIn(T);
      Loop.sortUniqueLiveIns();
      Exit->removeLiveIn(P);
      for (auto *BB : {Entry, &Loop, Exit})
        recomputeLivenessFlags(*BB);
      Changed = true;
      break;
    }
  }
  if (ExitSaves.empty())
    return Changed;
  // Limit growth to the hottest scans. Duplicating the exit repair across
  // every cold alternative of a parser can hurt instruction-cache residency.
  MachineDominatorTree MDT(MF);
  MachineLoopInfo MLI(MDT);
  MachineBranchProbabilityInfo MBPI;
  MachineBlockFrequencyInfo Freq(MF, MBPI, MLI);
  llvm::stable_sort(ExitSaves, [&](const Candidate &A, const Candidate &B) {
    return Freq.getBlockFreq(A.Save->getParent()) >
           Freq.getBlockFreq(B.Save->getParent());
  });
  // Each repair grows the function by one 16-bit ADDI. Budget four bytes.
  for (auto [Save, Step, Exit] : ArrayRef(ExitSaves).take_front(2)) {
    auto *Loop = Save->getParent();
    Register T = Save->getOperand(0).getReg();
    auto At = Exit->begin();
    Exit->splice(At, Loop, Save->getIterator());
    BuildMI(*Exit, At, DebugLoc(), TII.get(AddI), T)
        .addReg(T)
        .addImm(-Step->getOperand(2).getImm());
    Exit->removeLiveIn(T);
    recomputeLivenessFlags(*Loop);
    recomputeLivenessFlags(*Exit);
  }
  return true;
}

// A loop saving X into Y and ending with Z = Y can instead carry Y
// across the backedge. Seed Y with Z, then issue Z = Y and Y = X in
// two load-use gaps. Rename the destructive chain through a free GPR;
// neither memory operations nor branches change order.
static bool pipelineLoopSaves(MachineFunction &MF) {
  if (MF.getFunction().hasOptSize() ||
      MF.getFunction().hasFnAttribute(Attribute::Cold) ||
      !MF.getProperties().hasProperty(
          MachineFunctionProperties::Property::TracksLiveness))
    return false;
  const auto &STI = MF.getSubtarget<RISCCSubtarget>();
  const MCRegister SP = STI.getStackPointer();
  const auto &TII = *STI.getInstrInfo();
  const auto &TRI = *STI.getRegisterInfo();
  const unsigned Mov = TII.getNativeOpcode(RISCC::MOV);
  MachineBranchProbabilityInfo MBPI;
  SmallVector<MachineBasicBlock *> Pipelined;
  auto Plain = [Mov](const MachineInstr &I) {
    return !isPhysicalValueBarrier(I) &&
           (I.getOpcode() == Mov || !I.isPseudo()) && !I.isBundled() &&
           !I.peekDebugInstrNum() && !I.getPreInstrSymbol() &&
           !I.getPostInstrSymbol() && !I.getNumImplicitOperands() &&
           llvm::none_of(I.operands(), [](const MachineOperand &MO) {
             return MO.isReg() &&
                    (MO.isUndef() || MO.getSubReg() || MO.isEarlyClobber());
           });
  };
  for (MachineBasicBlock &Latch : MF) {
    if (Latch.pred_size() != 1 || Latch.succ_size() != 2 || Latch.isEHPad() ||
        Latch.hasAddressTaken() || hasBundles(Latch))
      continue;
    auto *Head = *Latch.pred_begin();
    if (Head == &Latch || Head->pred_size() != 2 || Head->succ_size() != 2 ||
        Head->size() < 4 || Head->isEHPad() || Head->hasAddressTaken() ||
        hasBundles(*Head) || !Latch.isSuccessor(Head) ||
        MBPI.getEdgeProbability(&Latch, Head) < BranchProbability(3, 4) ||
        MBPI.getEdgeProbability(Head, &Latch) < BranchProbability(3, 4))
      continue;
    auto *Entry = *Head->pred_begin() == &Latch ? *std::next(Head->pred_begin())
                                                : *Head->pred_begin();
    if (Entry == Head || Entry->succ_size() != 1 || Entry->isEHPad() ||
        Entry->getFirstTerminator() != Entry->end())
      continue;
    auto Save = Head->begin(), End = Latch.getFirstTerminator();
    if (End == Latch.begin() || End == Latch.end() ||
        End->getNumOperands() != 2 || !End->isConditionalBranch() ||
        !End->getOperand(0).isMBB() || End->getOperand(0).getMBB() != Head ||
        (std::next(End) != Latch.end() &&
         (std::next(End) != std::prev(Latch.end()) ||
          Latch.back().getOpcode() != RISCC::JMP8)))
      continue;
    auto Carry = std::prev(End);
    if (Save->getOpcode() != Mov || Carry->getOpcode() != Mov ||
        !Plain(*Save) || !Plain(*Carry) || Save->getNumOperands() != 2 ||
        Carry->getNumOperands() != 2)
      continue;
    Register X = Save->getOperand(1).getReg(), Y = Save->getOperand(0).getReg(),
             Z = Carry->getOperand(0).getReg();
    if (Carry->getOperand(1).getReg() != Y || X == Y || X == Z || Y == Z ||
        Z == RISCC::R0 ||
        llvm::any_of(ArrayRef<Register>({X, Y, Z}),
                     [&](Register R) {
                       return R == SP || !STI.getGPRClass()->contains(R);
                     }) ||
        !Head->isLiveIn(Z) || Head->isLiveIn(Y) || !Head->isLiveIn(X) ||
        llvm::any_of(Latch.successors(),
                     [&](auto *BB) { return BB != Head && BB->isLiveIn(Z); }))
      continue;
    // Find the second dependent load and the instruction ending X's live
    // range. Independent instructions may be interleaved with the chain.
    auto First = std::next(Save), Last = Head->end(), Consumer = Head->end();
    if (!First->mayLoad() || !First->readsRegister(X, &TRI) ||
        !First->modifiesRegister(X, &TRI))
      continue;
    for (auto I = First; I != Head->end(); ++I) {
      if (!Plain(*I) || I->mayStore() || I->readsRegister(Y, &TRI) ||
          I->modifiesRegister(Y, &TRI) || I->readsRegister(Z, &TRI) ||
          I->modifiesRegister(Z, &TRI))
        break;
      if (!I->readsRegister(X, &TRI) && !I->modifiesRegister(X, &TRI))
        continue;
      if (!I->readsRegister(X, &TRI) || !I->modifiesRegister(X, &TRI) ||
          I->getNumExplicitDefs() != 1 ||
          llvm::any_of(I->uses(), [&](const MachineOperand &MO) {
            return MO.isReg() && MO.getReg() == X && I != First &&
                   !MO.isRenamable();
          }))
        break;
      if (Last != Head->end()) {
        if (llvm::none_of(I->uses(), [&](const MachineOperand &MO) {
              return MO.isReg() && MO.getReg() == X && MO.isTied();
            }))
          Consumer = I;
        break;
      }
      if (!I->getOperand(0).isRenamable() ||
          (I == First && I->getOperand(0).isTied()))
        break;
      if (I != First && I->mayLoad())
        Last = I;
    }
    if (Consumer == Head->end())
      continue;
    LivePhysRegs Live(TRI);
    Live.addLiveIns(*Head);
    Register Tmp;
    for (MCPhysReg R : *STI.getGPRClass())
      if (R != SP && R != Y && Live.available(MF.getRegInfo(), R) &&
          (MF.getFrameInfo().isCalleeSavedInfoValid() ||
           !TRI.isCalleeSavedPhysReg(R, MF)) &&
          std::none_of(First, std::next(Consumer), [&](const MachineInstr &I) {
            return I.readsRegister(R, &TRI) || I.modifiesRegister(R, &TRI);
          })) {
        Tmp = R;
        break;
      }
    if (!Tmp)
      continue;
    for (auto I = First; I != std::next(Consumer); ++I)
      for (auto &MO : I->operands())
        if (MO.isReg() && MO.getReg() == X &&
            (MO.isDef() ? I != Consumer : I != First))
          MO.setReg(Tmp);
    BuildMI(*Entry, Entry->end(), DebugLoc(), TII.get(Mov), Y).addReg(Z);
    Head->splice(std::next(First), &Latch, Carry);
    Carry->setDebugLoc(DebugLoc());
    Head->splice(std::next(Last), Head, Save);
    Head->removeLiveIn(Z);
    Head->addLiveIn(Y);
    Head->sortUniqueLiveIns();
    for (auto *BB : {Entry, Head, &Latch})
      recomputeLivenessFlags(*BB);
    Pipelined.push_back(Head);
  }
  if (Pipelined.empty())
    return false;
  hoistInvariantCopies(MF, Pipelined);
  return true;
}

// Inbounds alone doesn't imply dereferenceability. An ordinary load at a
// positive inbounds offset also accesses the allocation, which has no holes
// back to the base. Check the physical displacement and derive alignment
// from that unconditional access, not from the conditional load.
static bool coversBaseLoad(const MachineInstr &Field,
                           const MachineInstr &Base) {
  const MachineFunction &MF = *Field.getMF();
  const Function &F = MF.getFunction();
  if (!Field.hasOneMemOperand() || !Base.hasOneMemOperand() ||
      F.hasFnAttribute(Attribute::SanitizeAddress) ||
      F.hasFnAttribute(Attribute::SanitizeHWAddress) ||
      F.hasFnAttribute(Attribute::SanitizeMemory) ||
      F.hasFnAttribute(Attribute::SanitizeMemTag) ||
      F.hasFnAttribute(Attribute::SanitizeThread) ||
      F.hasFnAttribute(Attribute::SpeculativeLoadHardening))
    return false;
  const auto &A = **Field.memoperands_begin(), &B = **Base.memoperands_begin();
  unsigned Bytes = MF.getDataLayout().getPointerSize();
  if (!A.isLoad() || !B.isLoad() || A.isStore() || B.isStore() ||
      A.isAtomic() || B.isAtomic() || A.isVolatile() || B.isVolatile() ||
      A.getAddrSpace() || B.getAddrSpace() || A.getOffset() || B.getOffset() ||
      A.getSize() != LocationSize::precise(Bytes) ||
      B.getSize() != LocationSize::precise(Bytes) ||
      A.getAlign() < Align(Bytes) || !Base.getOperand(2).isImm() ||
      Base.getOperand(2).getImm() != 0 || !Field.getOperand(2).isImm())
    return false;
  auto *GEP = dyn_cast_or_null<GetElementPtrInst>(A.getValue());
  if (!GEP || !GEP->isInBounds() || GEP->getPointerOperand() != B.getValue())
    return false;
  APInt Offset(MF.getDataLayout().getIndexSizeInBits(0), 0);
  return GEP->accumulateConstantOffset(MF.getDataLayout(), Offset) &&
         Offset.isStrictlyPositive() && Offset.isAligned(Align(Bytes)) &&
         Offset.getSExtValue() == Field.getOperand(2).getImm();
}

// If the latch copies a loaded pointer into R0 just to branch, carry it in
// R0 instead. Put the copy back to its original home in the load-use gap
// at the top of the loop, using a dead register for the address chain.
static bool fillLoopLoadGap(MachineFunction &MF) {
  if (MF.getFunction().hasOptSize() ||
      !MF.getProperties().hasProperty(
          MachineFunctionProperties::Property::TracksLiveness))
    return false;
  const auto &STI = MF.getSubtarget<RISCCSubtarget>();
  const MCRegister SP = STI.getStackPointer();
  const auto &TII = *STI.getInstrInfo();
  const auto &TRI = *STI.getRegisterInfo();
  const unsigned LD = TII.getNativeOpcode(RISCC::LD);
  const unsigned Mov = TII.getNativeOpcode(RISCC::MOV);
  MachineBranchProbabilityInfo MBPI;
  bool Changed = false;
  for (MachineBasicBlock &Latch : MF) {
    if (Latch.pred_size() != 1 || Latch.succ_size() != 2 || Latch.size() < 3 ||
        Latch.isEHPad() || Latch.hasAddressTaken())
      continue;
    auto *Head = *Latch.pred_begin();
    if (Head == &Latch || Head->pred_size() != 2 || Head->size() < 3 ||
        Head->isEHPad() || Head->hasAddressTaken() ||
        Head->isLiveIn(RISCC::R0) || !Latch.isSuccessor(Head) ||
        MBPI.getEdgeProbability(&Latch, Head) < BranchProbability(3, 4))
      continue;
    auto *Entry = *Head->pred_begin() == &Latch ? *std::next(Head->pred_begin())
                                                : *Head->pred_begin();
    if (Entry == Head || Entry->isEHPad() || hasBundles(Latch) ||
        hasBundles(*Head))
      continue;
    auto Br = Latch.getFirstTerminator();
    if (Br == Latch.end() || Br->getNumOperands() != 2 ||
        Br->getOpcode() != RISCC::BNEZ || Br->getOperand(0).getMBB() != Head ||
        (std::next(Br) != Latch.end() &&
         (std::next(Br) != std::prev(Latch.end()) ||
          Latch.back().getOpcode() != RISCC::JMP8 ||
          Latch.back().getNumOperands() != 1)))
      continue;
    // Walk the reaching definitions rather than requiring adjacent LD/MOV.
    // Redirecting the load must not clobber another use of the branch
    // register or strand any use of its original destination.
    auto Copy = Br;
    while (Copy != Latch.begin()) {
      --Copy;
      if (Copy->modifiesRegister(RISCC::R0, &TRI) ||
          isPhysicalValueBarrier(*Copy))
        break;
    }
    if (Copy->getOpcode() != Mov || Copy->getNumOperands() != 2 ||
        Copy->getOperand(0).getReg() != RISCC::R0)
      continue;
    Register Ptr = Copy->getOperand(1).getReg();
    if (Ptr == RISCC::R0 || Ptr == SP ||
        !Copy->getOperand(1).isRenamable() ||
        llvm::any_of(Latch.successors(),
                     [&](auto *BB) { return BB != Head && BB->isLiveIn(Ptr); }))
      continue;
    auto Next = Copy;
    while (Next != Latch.begin()) {
      --Next;
      if (Next->modifiesRegister(Ptr, &TRI))
        break;
    }
    if (Next->getOpcode() != LD || Next->getNumOperands() != 3 ||
        Next->getOperand(0).getReg() != Ptr ||
        !Next->getOperand(0).isRenamable() ||
        std::any_of(std::next(Next), Br, [&](const MachineInstr &I) {
          return &I != &*Copy &&
                 (isPhysicalValueBarrier(I) || I.readsRegister(Ptr, &TRI) ||
                  I.modifiesRegister(Ptr, &TRI) ||
                  I.readsRegister(RISCC::R0, &TRI) ||
                  I.modifiesRegister(RISCC::R0, &TRI));
        }))
      continue;
    auto Load = Head->begin(), Use = std::next(Load);
    if (Load->getOpcode() != LD || Load->getOperand(0).getReg() != RISCC::R0 ||
        !Load->getOperand(1).isReg() || Load->getOperand(1).getReg() != Ptr ||
        !Load->getOperand(0).isRenamable() ||
        !Load->getOperand(1).isRenamable())
      continue;
    auto Adjust = Use;
    while (Use != Head->end() &&
           Use->getOpcode() == TII.getNativeOpcode(RISCC::ADDI) &&
           Use->getOperand(0).getReg() == RISCC::R0 &&
           Use->getOperand(1).getReg() == RISCC::R0 &&
           Use->getOperand(0).isRenamable() && Use->getOperand(1).isRenamable())
      ++Use;
    if (Use == Head->end() || !Use->mayLoad() || Use->isPseudo() ||
        Use->mayStore() || Use->getNumExplicitDefs() != 1 ||
        Use->getNumOperands() < 2 || Use->getOperand(0).getReg() != RISCC::R0 ||
        !Use->getOperand(1).isReg() ||
        Use->getOperand(1).getReg() != RISCC::R0 ||
        !Use->getOperand(1).isRenamable() || Use->getOperand(1).isTied() ||
        llvm::any_of(llvm::drop_begin(Use->operands(), 2),
                     [](const MachineOperand &MO) { return MO.isReg(); }))
      continue;
    auto Unsafe = [](const MachineInstr &MI) {
      return isPhysicalValueBarrier(MI) || MI.isBundled() ||
             MI.peekDebugInstrNum() || MI.getPreInstrSymbol() ||
             MI.getPostInstrSymbol() || MI.getNumImplicitOperands() ||
             llvm::any_of(MI.operands(), [](const MachineOperand &MO) {
               return MO.isReg() && (MO.isUndef() || MO.getSubReg());
             });
    };
    if (Unsafe(*Next) || Unsafe(*Copy) ||
        std::any_of(Load, std::next(Use), Unsafe))
      continue;
    // A taken entry edge needs its own setup block. Only pay for this when
    // we can also hoist an invariant two-address computation.
    MachineInstr *Init = nullptr, *Op = nullptr;
    Register Invariant;
    if (Entry->succ_size() != 1 ||
        Entry->getFirstTerminator() != Entry->end()) {
      auto *Prev = Head->getPrevNode();
      if (!Prev || Prev->empty() || !Prev->back().isBarrier() ||
          Entry->succ_size() != 2 || Entry->empty() || hasBundles(*Entry) ||
          !Entry->back().isConditionalBranch() ||
          Entry->back().getNumOperands() != 2 ||
          !Entry->back().getOperand(0).isMBB() ||
          Entry->back().getOperand(0).getMBB() != Head)
        continue;
      auto End = Head->getFirstTerminator();
      auto I = std::find_if(std::next(Use), End, [&](const MachineInstr &MI) {
        return MI.getOpcode() == Mov && !Unsafe(MI);
      });
      if (I == End)
        continue;
      Init = &*I;
      Invariant = Init->getOperand(0).getReg();
      Register Src = Init->getOperand(1).getReg();
      if (Invariant == SP || Invariant == RISCC::R0 ||
          Invariant == Ptr || Head->isLiveIn(Invariant) || !Head->isLiveIn(Src))
        continue;
      auto J = std::find_if(std::next(I), End, [&](const MachineInstr &MI) {
        return MI.readsRegister(Invariant, &TRI) ||
               MI.modifiesRegister(Invariant, &TRI);
      });
      if (J == End || Unsafe(*J) || !isInvariantImmediate(J->getOpcode()) ||
          J->getOperand(0).getReg() != Invariant ||
          J->getOperand(1).getReg() != Invariant)
        continue;
      Op = &*J;
      auto Clobbers = [&](const MachineInstr &MI) {
        return MI.isCall() || MI.isInlineAsm() ||
               MI.hasUnmodeledSideEffects() || MI.modifiesRegister(Src, &TRI) ||
               (&MI != Init && &MI != Op &&
                MI.modifiesRegister(Invariant, &TRI));
      };
      if (llvm::any_of(*Head, Clobbers) || llvm::any_of(Latch, Clobbers))
        continue;
    }
    LivePhysRegs Live(TRI);
    Live.addLiveIns(*Head);
    Register Tmp;
    for (MCPhysReg R : *STI.getGPRClass())
      if (R != RISCC::R0 && R != SP && R != Ptr && R != Invariant &&
          (MF.getFrameInfo().isCalleeSavedInfoValid() ||
           !TRI.isCalleeSavedPhysReg(R, MF)) &&
          Live.available(MF.getRegInfo(), R)) {
        Tmp = R;
        break;
      }
    if (!Tmp)
      continue;
    if (Init) {
      auto *Setup = MF.CreateMachineBasicBlock();
      MF.insert(Head->getIterator(), Setup);
      Entry->ReplaceUsesOfBlockWith(Head, Setup);
      Setup->addSuccessor(Head);
      for (auto LI : Head->liveins())
        Setup->addLiveIn(LI);
      Setup->splice(Setup->end(), Head, Init->getIterator());
      Setup->splice(Setup->end(), Head, Op->getIterator());
      Init->setDebugLoc(DebugLoc());
      Op->setDebugLoc(DebugLoc());
      Head->addLiveIn(Invariant);
      Latch.addLiveIn(Invariant);
      Latch.sortUniqueLiveIns();
      Entry = Setup;
    }
    Entry->splice(Entry->end(), &Latch, Copy);
    Copy->setDebugLoc(DebugLoc());
    Next->getOperand(0).setReg(RISCC::R0);
    Load->getOperand(0).setReg(Tmp);
    Load->getOperand(1).setReg(RISCC::R0);
    for (auto I = Adjust; I != Use; ++I) {
      I->getOperand(0).setReg(Tmp);
      I->getOperand(1).setReg(Tmp);
    }
    Use->getOperand(1).setReg(Tmp);
    BuildMI(*Head, Adjust, Load->getDebugLoc(), TII.get(Mov), Ptr)
        .addReg(RISCC::R0);
    // A dependent test followed by a load-to-branch pair has two stalls.
    // Reuse the now-dead address temporary for the next load, leaving only
    // a register move on the hot edge. Never speculate an unproven access.
    auto Gap = std::next(Use);
    if (Next == Latch.begin() && std::next(Next) == Br &&
        Next->getOperand(1).isReg() && Next->getOperand(1).getReg() == Ptr &&
        Gap != Head->end() && Gap->readsRegister(RISCC::R0, &TRI) &&
        MBPI.getEdgeProbability(Head, &Latch) >= BranchProbability(3, 4) &&
        coversBaseLoad(*Load, *Next) && !Use->hasOrderedMemoryRef() &&
        llvm::none_of(
            Use->memoperands(),
            [](const MachineMemOperand *MMO) { return MMO->isAtomic(); }) &&
        llvm::none_of(
            Head->successors(),
            [&](const MachineBasicBlock *BB) { return BB->isLiveIn(Tmp); }) &&
        std::none_of(Gap, Head->end(), [&](const MachineInstr &MI) {
          return (!MI.isTerminator() && isPhysicalValueBarrier(MI)) ||
                 MI.mayLoadOrStore() || MI.isCall() || MI.isInlineAsm() ||
                 MI.hasUnmodeledSideEffects() || MI.isLifetimeMarker() ||
                 MI.modifiesRegister(Ptr, &TRI) ||
                 MI.modifiesRegister(Tmp, &TRI) || MI.readsRegister(Tmp, &TRI);
        })) {
      // Range, alignment and alias facts on the latch need not hold on
      // the other path. Only keep the proven natural alignment.
      const auto &MMO = **Next->memoperands_begin();
      Next->setMemRefs(MF, {MF.getMachineMemOperand(
                               MMO.getPointerInfo(), MachineMemOperand::MOLoad,
                               MMO.getMemoryType(),
                               Align(MF.getDataLayout().getPointerSize()))});
      Next->setDebugLoc(DebugLoc());
      Next->getOperand(0).setReg(Tmp);
      Head->splice(Gap, &Latch, Next);
      BuildMI(Latch, Br, Br->getDebugLoc(), TII.get(Mov), RISCC::R0)
          .addReg(Tmp);
      Latch.removeLiveIn(Ptr);
      Latch.addLiveIn(Tmp);
      Latch.sortUniqueLiveIns();
    }
    Head->removeLiveIn(Ptr);
    Head->addLiveIn(RISCC::R0);
    Head->sortUniqueLiveIns();
    recomputeLivenessFlags(*Entry);
    recomputeLivenessFlags(*Head);
    recomputeLivenessFlags(Latch);
    Changed = true;
  }
  return Changed;
}

// A destructive load can leave a pointer bouncing between registers at a
// loop join: P = T on the backedge, then T = P; P = load [P] at the head.
// Keep T live across the edge and initialize it only on the entry path.
static bool keepLoadBaseAtJoin(MachineFunction &MF) {
  if (!MF.getProperties().hasProperty(
          MachineFunctionProperties::Property::TracksLiveness))
    return false;
  const auto &STI = MF.getSubtarget<RISCCSubtarget>();
  const MCRegister SP = STI.getStackPointer();
  const auto &TII = *STI.getInstrInfo();
  const auto &TRI = *STI.getRegisterInfo();
  const unsigned Mov = TII.getNativeOpcode(RISCC::MOV);
  auto IsCopy = [&](const MachineInstr &MI) {
    return MI.getOpcode() == Mov && MI.getNumOperands() == 2 &&
           !MI.getOperand(1).isUndef() && !isPhysicalValueBarrier(MI) &&
           !MI.getPreInstrSymbol() && !MI.getPostInstrSymbol() &&
           !MI.peekDebugInstrNum();
  };
  bool Changed = false;
  for (auto &Head : MF) {
    if (Head.pred_size() != 2 || Head.hasAddressTaken() || Head.isEHPad() ||
        hasBundles(Head))
      continue;
    auto *Entry = *Head.pred_begin(), *Latch = *std::next(Head.pred_begin());
    if (Entry->succ_size() != 1)
      std::swap(Entry, Latch);
    if (Entry == &Head || Latch == &Head || Entry == Latch ||
        Entry->succ_size() != 1 || Latch->succ_size() != 2 ||
        hasBundles(*Entry) || hasBundles(*Latch))
      continue;
    auto Insert = Entry->getFirstTerminator();
    if (Insert != Entry->end() &&
        (Insert != std::prev(Entry->end()) ||
         !Insert->isUnconditionalBranch() || Insert->getNumOperands() != 1))
      continue;
    // Either predecessor can be the fallthrough. Look through independent
    // operations before the save and between the save and destructive load.
    auto Save = llvm::find_if(Head, IsCopy);
    if (Save == Head.end())
      continue;
    Register T = Save->getOperand(0).getReg(), P = Save->getOperand(1).getReg();
    if (P == T || P == SP || T == SP || !Head.isLiveIn(P) ||
        Head.isLiveIn(T) ||
        llvm::any_of(Latch->successors(), [&](const MachineBasicBlock *BB) {
          return BB != &Head && BB->isLiveIn(P);
        }))
      continue;
    auto Touches = [&](const MachineInstr &I) {
      return isPhysicalValueBarrier(I) || I.readsRegister(P, &TRI) ||
             I.modifiesRegister(P, &TRI) || I.readsRegister(T, &TRI) ||
             I.modifiesRegister(T, &TRI);
    };
    if (std::any_of(Head.begin(), Save, Touches))
      continue;
    auto Load = std::find_if(std::next(Save), Head.end(), Touches);
    if (Load == Head.end() || !Load->mayLoad() || Load->mayStore() ||
        Load->isPseudo() || Load->getNumExplicitDefs() != 1 ||
        Load->getNumOperands() < 2 || Load->getOperand(0).getReg() != P ||
        !Load->getOperand(1).isReg() || Load->getOperand(1).getReg() != P ||
        !Load->getOperand(1).isRenamable() || Load->getOperand(1).isTied() ||
        Load->getOperand(1).isUndef() || isPhysicalValueBarrier(*Load) ||
        Load->getNumImplicitOperands() ||
        llvm::any_of(llvm::drop_begin(Load->operands(), 2),
                     [](const MachineOperand &MO) { return MO.isReg(); }))
      continue;
    for (auto &MI : llvm::reverse(*Latch)) {
      if (IsCopy(MI) && MI.getOperand(0).getReg() == P &&
          std::none_of(
              Latch->instr_begin(), MI.getIterator(),
              [](const MachineInstr &I) { return I.isTerminator(); }) &&
          MI.getOperand(1).getReg() == T) {
        Entry->splice(Insert, &Head, Save);
        Load->getOperand(1).setReg(T);
        MI.eraseFromParent();
        Head.removeLiveIn(P);
        Head.addLiveIn(T);
        Head.sortUniqueLiveIns();
        for (auto *BB : {Entry, Latch, &Head})
          recomputeLivenessFlags(*BB);
        Changed = true;
        break;
      }
      if (MI.readsRegister(P, &TRI) || MI.modifiesRegister(P, &TRI) ||
          MI.modifiesRegister(T, &TRI) || MI.isDebugInstr() || MI.isInlineAsm())
        break;
    }
  }
  return Changed;
}

// Keep the first pointer update as a potential load-use gap filler. Advance
// by both strides there and compensate the intervening word load. This is
// only valid when both halves execute, not for a parity-dispatched pair.
static void mergePairedStride(MachineInstr &First, MachineInstr &Second,
                              const RISCCSubtarget &STI) {
  const auto &TRI = *STI.getRegisterInfo();
  Register Base = First.getOperand(0).getReg();
  if (!First.getOperand(2).isImm() || First.getOperand(2).getTargetFlags())
    return;
  int64_t Step = First.getOperand(2).getImm();
  // Doubling must still fit the signed eight-bit ADDI immediate.
  if (First.getOperand(1).getReg() != Base || !isInt<7>(Step))
    return;

  const unsigned LD = STI.getInstrInfo()->getNativeOpcode(RISCC::LD);
  MachineInstr *Load = nullptr;
  for (auto I = std::next(First.getIterator()); I != Second.getIterator();
       ++I) {
    if (I->modifiesRegister(Base, &TRI))
      return;
    if (!I->readsRegister(Base, &TRI))
      continue;
    if (Load || I->getOpcode() != LD)
      return;
    Load = &*I;
  }
  if (!Load)
    return;
  auto &Offset = Load->getOperand(2);
  if (!Offset.isImm() || Offset.getTargetFlags() ||
      !STI.isLegalWordOffset(Offset.getImm()) ||
      !STI.isLegalWordOffset(Offset.getImm() - Step))
    return;
  Offset.setImm(Offset.getImm() - Step);
  First.getOperand(2).setImm(2 * Step);
  First.clearFlag(MachineInstr::NoSWrap);
  First.clearFlag(MachineInstr::NoUWrap);
  Second.eraseFromParent();
}

// Pair load-fed reductions after allocation without extending live ranges.
// Track data from loads to a read-modify-write of a loop-carried register.
// The only operation removed from the first half is a control-only decrement.
// Odd counts enter the second half with N+1. Decrementing by two then
// works for both entry paths, including N=1 and modular wraparound.
static bool pairCountedReductions(MachineFunction &MF) {
  const auto &STI = MF.getSubtarget<RISCCSubtarget>();
  const bool Aggressive =
      MF.getTarget().getOptLevel() == CodeGenOptLevel::Aggressive;
  if (MF.getTarget().getOptLevel() < CodeGenOptLevel::Default ||
      MF.getFunction().hasOptSize() ||
      MF.getFunction().hasFnAttribute(Attribute::Cold) || STI.isNano() ||
      !MF.getProperties().hasProperty(
          MachineFunctionProperties::Property::TracksLiveness))
    return false;
  const auto &TII = *STI.getInstrInfo();
  const auto &TRI = *STI.getRegisterInfo();
  const unsigned Mov = TII.getNativeOpcode(RISCC::MOV);
  const unsigned AddI = TII.getNativeOpcode(RISCC::ADDI);
  const unsigned Load = TII.getNativeOpcode(RISCC::LDI);
  struct Candidate {
    MachineBasicBlock *Loop;
    MachineInstr *Count, *Dec;
    SmallVector<MachineInstr *, 8> Body;
  };
  SmallVector<Candidate, 2> Candidates;
  TargetSchedModel Schedule;
  Schedule.init(&STI);
  for (MachineBasicBlock &Loop : MF) {
    auto *Entry = Loop.getPrevNode();
    // Reserve room for the worst case: five setup instructions minus the
    // omitted decrement. Keep the same tight body budget at -O2.
    if (!Entry || Loop.pred_size() != 2 || Entry->succ_size() != 1 ||
        !Entry->isSuccessor(&Loop) ||
        Entry->getFirstTerminator() != Entry->end() || Entry->isEHPad() ||
        hasBundles(*Entry) ||
        !canDuplicateLoop(Loop, TII, 8, BranchProbability(7, 8)))
      continue;
    auto &Br = Loop.back();
    // A known even count needs no parity dispatch. Other counts require
    // an intact copy of N outside the branch register.
    MachineInstr *Count = nullptr;
    for (auto &MI : llvm::reverse(*Entry)) {
      if (!MI.modifiesRegister(RISCC::R0, &TRI))
        continue;
      if (MI.getNumOperands() != 2 || !MI.getOperand(0).isReg() ||
          MI.getOperand(0).getReg() != RISCC::R0)
        break;
      auto &Src = MI.getOperand(1);
      // Match the eight-trip minimum implied by the backedge threshold.
      if (MI.getOpcode() == Load && Src.isImm() && !Src.getTargetFlags() &&
          Src.getImm() >= 8 && !(Src.getImm() & 1))
        Count = &MI;
      // A folded backedge saves only the decrement. Require twice as many
      // trips to pay for parity dispatch, but not for a known even count.
      if (Aggressive && MI.getOpcode() == Mov && !Src.isUndef() &&
          (Schedule.getNumMicroOps(&Br) ||
           MachineBranchProbabilityInfo().getEdgeProbability(&Loop, &Loop) >=
               BranchProbability(15, 16))) {
        Register N = Src.getReg();
        if (N != RISCC::R0 && N != RISCC::R7 &&
            std::none_of(std::next(MI.getIterator()), Entry->instr_end(),
                         [&](const MachineInstr &I) {
                           return I.modifiesRegister(N, &TRI);
                         }))
          Count = &MI;
      }
      break;
    }
    if (!Count)
      continue;
    MachineInstr *Dec = nullptr;
    SmallVector<MachineInstr *, 8> Body;
    SmallVector<Register, 8> Loaded, Defined;
    bool Reduction = false;
    bool Legal = llvm::all_of(Loop, [&](MachineInstr &MI) {
      if (&MI == &Br)
        return true;
      if (MI.mayStore() || MI.getNumExplicitDefs() != 1 ||
          !STI.getGPRClass()->contains(MI.getOperand(0).getReg()) ||
          MI.getOperand(0).getReg() == RISCC::R7)
        return false;
      Register D = MI.getOperand(0).getReg();
      if (D == RISCC::R0 || MI.readsRegister(RISCC::R0, &TRI)) {
        if (Dec || MI.getOpcode() != AddI || D != RISCC::R0 ||
            MI.getOperand(1).getReg() != D || MI.getOperand(2).getImm() != -1)
          return false;
        Dec = &MI;
        return true;
      }
      bool FromLoad = llvm::any_of(Loaded, [&](Register R) {
        return R != D && MI.readsRegister(R, &TRI);
      });
      bool ReadsDest = MI.readsRegister(D, &TRI);
      if (FromLoad && ReadsDest && Loop.isLiveIn(D) &&
          !llvm::is_contained(Defined, D))
        Reduction = true;
      Defined.push_back(D);
      if (MI.mayLoad() || FromLoad) {
        if (!llvm::is_contained(Loaded, D))
          Loaded.push_back(D);
      } else if (!ReadsDest)
        llvm::erase(Loaded, D);
      Body.push_back(&MI);
      return true;
    });
    if (!Legal || !Dec || !Reduction)
      continue;
    // If removing the decrement exposes a load-use stall, move a later
    // independent ALU instruction into the gap. Respect RAW, WAR and WAW.
    auto Gap = llvm::find_if(Body, [&](MachineInstr *MI) {
      return MI->getIterator() == std::next(Dec->getIterator());
    });
    if (Gap != Body.begin() && Gap != Body.end() &&
        (*std::prev(Gap))->mayLoad() &&
        (*Gap)->readsRegister((*std::prev(Gap))->getOperand(0).getReg(),
                              &TRI)) {
      Register Result = (*std::prev(Gap))->getOperand(0).getReg();
      auto Fill = std::next(Gap);
      for (; Fill != Body.end(); ++Fill) {
        auto &MI = **Fill;
        if (MI.mayLoad() || MI.readsRegister(Result, &TRI))
          continue;
        Register D = MI.getOperand(0).getReg();
        if (std::none_of(Gap, Fill, [&](MachineInstr *I) {
              Register Def = I->getOperand(0).getReg();
              return Def == D || I->readsRegister(D, &TRI) ||
                     MI.readsRegister(Def, &TRI);
            }))
          break;
      }
      if (Fill == Body.end())
        continue;
      std::rotate(Gap, Fill, std::next(Fill));
    }
    Candidates.push_back({&Loop, Count, Dec, std::move(Body)});
  }
  if (Candidates.empty())
    return false;
  // Spend the growth budget on the hottest reduction, not the first one.
  auto Best = Candidates.begin();
  if (Candidates.size() > 1) {
    MachineDominatorTree MDT(MF);
    MachineLoopInfo MLI(MDT);
    MachineBranchProbabilityInfo MBPI;
    MachineBlockFrequencyInfo Freq(MF, MBPI, MLI);
    Best = llvm::max_element(
        Candidates, [&](const Candidate &A, const Candidate &B) {
          return Freq.getBlockFreq(A.Loop) < Freq.getBlockFreq(B.Loop);
        });
  }
  auto &Loop = *Best->Loop;
  auto *Entry = Loop.getPrevNode();
  auto &Br = Loop.back();
  if (Best->Count->getOpcode() == Load) {
    auto At = Loop.begin();
    SmallVector<std::pair<MachineInstr *, MachineInstr *>, 2> Updates;
    for (MachineInstr *MI : Best->Body) {
      auto *Clone = MF.CloneMachineInstr(MI);
      Loop.insert(At, Clone);
      if (MI->getOpcode() == AddI)
        Updates.emplace_back(Clone, MI);
    }
    for (auto [First, Second] : Updates)
      mergePairedStride(*First, *Second, STI);
    Best->Dec->getOperand(2).setImm(-2);
    Best->Dec->setFlags(0);
    recomputeLivenessFlags(Loop);
    return true;
  }
  Register N = Best->Count->getOperand(1).getReg();
  auto *Odd = MF.CreateMachineBasicBlock();
  auto *Even = MF.CreateMachineBasicBlock();
  auto *First = MF.CreateMachineBasicBlock(Loop.getBasicBlock());
  for (auto *BB : {Odd, Even, First}) {
    MF.insert(Loop.getIterator(), BB);
    for (auto LI : Loop.liveins())
      if (BB == First || LI.PhysReg != RISCC::R0)
        BB->addLiveIn(LI);
    if (BB != First)
      BB->addLiveIn(N);
    BB->sortUniqueLiveIns();
  }
  Entry->removeSuccessor(&Loop);
  Entry->addSuccessor(Odd, BranchProbability(1, 2));
  Entry->addSuccessor(Even, BranchProbability(1, 2));
  Odd->addSuccessor(&Loop);
  Even->addSuccessor(First);
  First->addSuccessor(&Loop);
  Loop.replaceSuccessor(&Loop, First);
  DebugLoc DL = Best->Count->getDebugLoc();
  BuildMI(*Entry, Entry->end(), DL, TII.get(TII.getNativeOpcode(RISCC::ANDI)),
          RISCC::R0)
      .addReg(RISCC::R0)
      .addImm(1);
  BuildMI(*Entry, Entry->end(), DL, TII.get(RISCC::BEQZ)).addMBB(Even);
  BuildMI(*Odd, Odd->end(), DL, TII.get(TII.getNativeOpcode(RISCC::CMPI)))
      .addReg(N)
      .addImm(-1);
  BuildMI(*Odd, Odd->end(), DL, TII.get(RISCC::JMP8)).addMBB(&Loop);
  BuildMI(*Even, Even->end(), DL, TII.get(Mov), RISCC::R0).addReg(N);
  for (MachineInstr *MI : Best->Body)
    First->push_back(MF.CloneMachineInstr(MI));
  Best->Dec->getOperand(2).setImm(-2);
  Best->Dec->setFlags(0);
  Br.getOperand(0).setMBB(First);
  for (auto *BB : {Entry, Odd, Even, First, &Loop})
    recomputeLivenessFlags(*BB);
  return true;
}

// Distribute an in-place add over two incoming edges. On the constant
// path ADDI replaces both the materialization and the add; the other path
// still executes just the original add. Neither edge may need splitting.
static bool foldConditionalImmediateAdds(MachineFunction &MF) {
  if (MF.getFunction().hasOptSize() || !MF.getRegInfo().tracksLiveness())
    return false;
  const auto &STI = MF.getSubtarget<RISCCSubtarget>();
  const MCRegister SP = STI.getStackPointer();
  const auto &TII = *STI.getInstrInfo();
  const auto &TRI = *STI.getRegisterInfo();
  const unsigned Add = TII.getNativeOpcode(RISCC::ADD);
  const unsigned AddI = TII.getNativeOpcode(RISCC::ADDI);
  const unsigned Load = TII.getNativeOpcode(RISCC::LDI);
  auto IsPlain = [](const MachineInstr &MI) {
    return !MI.getFlags() && !MI.peekDebugInstrNum() &&
           !MI.getPreInstrSymbol() && !MI.getPostInstrSymbol();
  };
  bool Changed = false;
  for (auto &Join : MF) {
    if (Join.pred_size() != 2 || Join.isEntryBlock() || Join.isEHPad() ||
        Join.hasAddressTaken() || Join.isInlineAsmBrIndirectTarget() ||
        hasBundles(Join))
      continue;
    auto IsArm = [&](MachineBasicBlock *BB) {
      if (BB == &Join || BB->succ_size() != 1 || !BB->isLegalToHoistInto() ||
          hasBundles(*BB))
        return false;
      auto I = BB->getFirstTerminator();
      if (I == BB->end())
        return BB->getNextNode() == &Join;
      return std::next(I) == BB->end() && I->isUnconditionalBranch() &&
             I->getNumOperands() == 1 && I->getOperand(0).isMBB() &&
             I->getOperand(0).getMBB() == &Join;
    };
    auto *A = *Join.pred_begin(), *B = *std::next(Join.pred_begin());
    if (A == B || !IsArm(A) || !IsArm(B))
      continue;

    for (auto I = Join.begin(); I != Join.end(); ++I) {
      if (isPhysicalValueBarrier(*I))
        break;
      if (I->getOpcode() != Add || I->getNumOperands() != 3 || !IsPlain(*I) ||
          llvm::any_of(I->operands(), [](const MachineOperand &MO) {
            return !MO.isReg() || MO.getSubReg() || MO.isUndef();
          }))
        continue;
      Register Dst = I->getOperand(0).getReg(), Src = I->getOperand(1).getReg();
      Register Other = I->getOperand(2).getReg();
      if (Src == Dst)
        std::swap(Src, Other);
      if (Other != Dst || Src == Dst || Dst == SP || Src == SP ||
          !Join.isLiveIn(Dst) || !Join.isLiveIn(Src))
        continue;
      auto TouchesSrc = [&](const MachineInstr &MI) {
        return MI.readsRegister(Src, &TRI) || MI.modifiesRegister(Src, &TRI);
      };
      if (std::any_of(Join.begin(), I, [&](const MachineInstr &MI) {
            return TouchesSrc(MI) || MI.readsRegister(Dst, &TRI) ||
                   MI.modifiesRegister(Dst, &TRI);
          }))
        continue;
      // Kill flags are optional. Include successor uses, but not uses of a
      // later definition of Src (often the next branch condition).
      LivePhysRegs Live(TRI);
      Live.addLiveOuts(Join);
      for (auto &MI : llvm::reverse(make_range(std::next(I), Join.end())))
        Live.stepBackward(MI);
      if (Live.contains(Src))
        continue;

      MachineInstr *LDI = nullptr;
      for (auto *Arm : {A, B}) {
        auto End = Arm->getFirstTerminator();
        for (auto &MI : llvm::reverse(make_range(Arm->begin(), End))) {
          if (isPhysicalValueBarrier(MI))
            break;
          if (!TouchesSrc(MI))
            continue;
          if (MI.getOpcode() == Load && MI.getNumOperands() == 2 &&
              IsPlain(MI) && MI.getOperand(0).getReg() == Src &&
              !MI.getOperand(0).getSubReg() && MI.getOperand(1).isImm() &&
              !MI.getOperand(1).getTargetFlags() &&
              isUInt<7>(MI.getOperand(1).getImm()))
            LDI = &MI;
          break;
        }
        if (LDI)
          break;
      }
      if (!LDI)
        continue;
      // Insert at the edge, not at the LDI: intervening instructions can
      // still read or update the accumulator.
      if (LDI->getParent() == B)
        std::swap(A, B);
      BuildMI(*A, A->getFirstTerminator(), I->getDebugLoc(), TII.get(AddI), Dst)
          .addReg(Dst)
          .addImm(LDI->getOperand(1).getImm());
      LDI->eraseFromParent();
      B->splice(B->getFirstTerminator(), &Join, I);
      Join.removeLiveIn(Src);
      for (auto *BB : {&Join, A, B})
        recomputeLivenessFlags(*BB);
      Changed = true;
      break;
    }
  }
  return Changed;
}

// A consumer can hold its own input in its destination if that register is
// unused all the way back to the spill. Replace the round trip by one MOV;
// ordinary copy propagation can then coalesce the producer as well.
static bool optimizeRISCCTransfers(MachineFunction &MF) {
  const auto &STI = MF.getSubtarget<RISCCSubtarget>();
  if (STI.isNano() || MF.getFunction().hasOptSize() ||
      !MF.getRegInfo().tracksLiveness())
    return false;
  const auto &TRI = *STI.getRegisterInfo();
  const auto &TII = *STI.getInstrInfo();
  std::optional<RISCCSRegLiveness> SLive;
  auto Barrier = [](const MachineInstr &MI) {
    return MI.peekDebugInstrNum() || MI.getPreInstrSymbol() ||
           MI.getPostInstrSymbol() || MI.isMetaInstruction() || MI.isBundled() ||
           MI.isCall() || MI.isInlineAsm() || MI.isTerminator() ||
           MI.hasUnmodeledSideEffects() ||
           MI.getFlag(MachineInstr::FrameSetup) ||
           MI.getFlag(MachineInstr::FrameDestroy);
  };
  auto TryForward = [&](MachineInstr &Use, const LivePhysRegs &Live) {
    if (Barrier(Use) || Use.getNumExplicitDefs() != 1 ||
        Use.getNumOperands() != Use.getNumExplicitOperands())
      return false;
    MachineOperand &Def = Use.getOperand(0);
    if (!Def.isReg() || Def.isEarlyClobber() || Def.isTied() || Def.getSubReg())
      return false;
    Register Tmp = Def.getReg();
    if (Tmp == RISCC::R7 || !STI.getGPRClass()->contains(Tmp) ||
        Use.readsRegister(Tmp, &TRI))
      return false;
    for (MachineOperand &MO : Use.uses()) {
      if (!MO.isReg() || !MO.isRenamable() || MO.isUndef() || MO.isTied() ||
          MO.getSubReg() || MO.getReg() == RISCC::R7 ||
          !STI.getGPRClass()->contains(MO.getReg()) || Live.contains(MO.getReg()))
        continue;
      const auto *RC = Use.getRegClassConstraint(Use.getOperandNo(&MO), &TII, &TRI);
      if (!RC || !RC->contains(Tmp) ||
          llvm::count_if(Use.uses(), [&](const MachineOperand &Other) {
            return Other.isReg() && Other.getReg() == MO.getReg();
          }) != 1)
        continue;
      MachineInstr *Reload = nullptr;
      Register S;
      unsigned Budget = 16;
      auto I = Use.getIterator();
      while (I != Use.getParent()->instr_begin() && Budget--) {
        MachineInstr &MI = *--I;
        if (Barrier(MI) || MI.readsRegister(Tmp, &TRI) ||
            MI.modifiesRegister(Tmp, &TRI))
          break;
        if (!Reload) {
          if (MI.readsRegister(MO.getReg(), &TRI))
            break;
          if (!MI.modifiesRegister(MO.getReg(), &TRI))
            continue;
          if (MI.getOpcode() != RISCC::MFS || MI.getNumOperands() != 2 ||
              MI.getOperand(1).isUndef())
            break;
          S = MI.getOperand(1).getReg();

          // Reserved S registers need CFG liveness even when absent from
          // successor live-ins. Removing a private pair leaves all other
          // S live ranges unchanged.
          if (!SLive)
            SLive.emplace(MF, TRI);
          auto A = SLive->Instructions.lookup(&MI);
          if (!A.Uses || (A.After & A.Uses))
            break;
          Reload = &MI;
          continue;
        }
        if (MI.readsRegister(S, &TRI))
          break;
        if (!MI.modifiesRegister(S, &TRI))
          continue;
        if (MI.getOpcode() != RISCC::MTS || MI.getNumOperands() != 2 ||
            MI.getOperand(1).isUndef())
          break;
        MI.setDesc(TII.get(TII.getNativeOpcode(RISCC::MOV)));
        MI.getOperand(0).setReg(Tmp);
        MO.setReg(Tmp);
        Reload->eraseFromParent();
        return true;
      }
    }
    return false;
  };
  bool Changed = false;
  for (MachineBasicBlock &MBB : MF) {
    if (llvm::none_of(MBB, [](const MachineInstr &MI) {
          return MI.getOpcode() == RISCC::MFS;
        }))
      continue;
    LivePhysRegs Live(TRI);
    Live.addLiveOuts(MBB);
    bool Local = false;
    for (auto I = MBB.end(); I != MBB.begin();) {
      MachineInstr &MI = *--I;
      Local |= TryForward(MI, Live);
      Live.stepBackward(MI);
    }
    if (Local)
      recomputeLivenessFlags(MBB);
    Changed |= Local;
  }
  return Changed;
}

// A temporary cached in an S register may be cheaper to consume before
// eviction. Work after scheduling: only then are the final use order and
// the GPRs available for destructive updates known.
static bool consumeBeforeSpill(MachineFunction &MF) {
  const auto &STI = MF.getSubtarget<RISCCSubtarget>();
  const bool ForSize = MF.getFunction().hasOptSize();
  if (STI.isNano() || !MF.getRegInfo().tracksLiveness())
    return false;
  const auto &TII = *STI.getInstrInfo();
  const auto &TRI = *STI.getRegisterInfo();
  const unsigned Add = TII.getNativeOpcode(RISCC::ADD);
  const unsigned Adds = TII.getNativeOpcode(RISCC::ADDS);
  std::optional<RISCCSRegLiveness> SLive;
  auto PrivateRead = [&](MachineInstr &MI) {
    if (!SLive)
      SLive.emplace(MF, TRI);
    auto A = SLive->Instructions.lookup(&MI);
    return A.Uses && !(A.After & A.Uses);
  };
  auto Plain = [](const MachineInstr &MI) {
    return !isPhysicalValueBarrier(MI) && !MI.isBundled() &&
           !MI.isMetaInstruction() && !MI.peekDebugInstrNum() &&
           !MI.getPreInstrSymbol() && !MI.getPostInstrSymbol() &&
           !MI.getNumImplicitOperands() && !MI.hasOrderedMemoryRef() &&
           llvm::none_of(MI.operands(), [](const MachineOperand &MO) {
             return MO.isRegMask() ||
                    (MO.isReg() && (MO.isUndef() || MO.isInternalRead() ||
                                    MO.isEarlyClobber() || MO.getSubReg()));
           });
  };
  auto Touch = [&](const MachineInstr &MI, Register R) {
    return MI.readsRegister(R, &TRI) || MI.modifiesRegister(R, &TRI);
  };
  auto Between = [](MachineInstr &A, MachineInstr &B) {
    return make_range(std::next(A.getIterator()), B.getIterator());
  };
  constexpr unsigned Window = 16;
  auto DeadAfter = [&](MachineInstr &MI, Register R) {
    auto &BB = *MI.getParent();
    unsigned Left = Window;
    for (auto I = std::next(MI.getIterator()); I != BB.instr_end(); ++I) {
      if (!Left-- || I->readsRegister(R, &TRI) || I->isBundled() ||
          I->isDebugInstr() || I->isInlineAsm())
        return false;
      if (I->definesRegister(R, &TRI))
        return true;
    }
    LivePhysRegs Live(TRI);
    Live.addLiveOuts(BB);
    return !Live.contains(R);
  };
  auto IsGPR = [&](Register R) {
    return R != RISCC::R7 && STI.getGPRClass()->contains(R);
  };
  // Stay within a short scheduling window. Do not cross debug locations,
  // calls, bundles, ordered memory or instructions with hidden operands.
  auto NextTouch = [&](MachineInstr &From, Register R) -> MachineInstr * {
    auto End = From.getParent()->instr_end();
    unsigned Left = Window;
    for (auto I = std::next(From.getIterator()); I != End && Left--; ++I) {
      if (!Plain(*I))
        break;
      if (Touch(*I, R))
        return &*I;
    }
    return nullptr;
  };
  auto Try = [&](MachineInstr &Save) {
    Register S = Save.getOperand(0).getReg(), X = Save.getOperand(1).getReg();
    auto *Read = NextTouch(Save, S);
    if (!IsGPR(X) || !Read ||
        (Read->getOpcode() != Adds && Read->getOpcode() != RISCC::MFS) ||
        !PrivateRead(*Read))
      return false;
    if (Read->getOpcode() == Adds) {
      // If X was reused to copy in the other addend, bypass that copy as
      // well. No intervening instruction may observe the copied value.
      MachineInstr *Copy = nullptr;
      const bool InPlace = Read->getOperand(0).getReg() == X;
      for (auto &MI : Between(Save, *Read)) {
        if (Copy && (Touch(MI, X) ||
                     (!InPlace &&
                      MI.modifiesRegister(Copy->getOperand(1).getReg(), &TRI))))
          return false;
        if (!MI.modifiesRegister(X, &TRI))
          continue;
        if (MI.getOpcode() != TII.getNativeOpcode(RISCC::MOV) ||
            !IsGPR(MI.getOperand(1).getReg()) ||
            Read->getOperand(1).getReg() != X ||
            (!InPlace && !DeadAfter(*Read, X)))
          return false;
        Copy = &MI;
      }
      if (Copy) {
        Read->getOperand(1).setReg(Copy->getOperand(1).getReg());
        // In place, compute at the copy so its source can be reused
        // immediately.
        if (InPlace)
          Copy->getParent()->splice(Copy->getIterator(), Copy->getParent(),
                                    Read->getIterator());
        Copy->eraseFromParent();
      }
      Read->setDesc(TII.get(Add));
      Read->getOperand(2).setReg(X);
      Save.eraseFromParent();
      return true;
    }
    Register T = Read->getOperand(0).getReg();
    auto *Op = NextTouch(*Read, T);
    if (!IsGPR(T) || !Op || Op->getNumOperands() != 3 ||
        Op->getNumExplicitDefs() != 1 || Op->mayLoadOrStore() ||
        Op->isPseudo() ||
        llvm::any_of(Op->operands(), [](const MachineOperand &MO) {
          return !MO.isReg() || MO.isTied();
        }))
      return false;
    Register D = Op->getOperand(0).getReg();
    unsigned Src = Op->getOperand(1).getReg() == T ? 1 : 2;
    Register Other = Op->getOperand(3 - Src).getReg();
    if (Op->getOperand(Src).getReg() != T || Other == T || !IsGPR(D) ||
        (T != D && !DeadAfter(*Op, T)))
      return false;
    // For size, eliminate a single private spill without changing the
    // result's home or having to rewrite a second S-register live range.
    if (ForSize && (Op->getOpcode() == Adds || D != Other))
      return false;
    if (Op->getOpcode() == Adds) {
      // Combine two saved inputs before either is evicted. If the result
      // replaces the first S value, the second save can commit it directly.
      auto *Commit = NextTouch(*Op, D);
      if (!llvm::is_contained(RISCCSRegLiveness::Registers, Other) || !Commit ||
          Commit->getOpcode() != RISCC::MTS ||
          Commit->getOperand(0).getReg() != Other || !DeadAfter(*Commit, D))
        return false;
      auto I = Save.getIterator();
      unsigned Left = Window;
      while (I != Save.getParent()->instr_begin() && Left--) {
        --I;
        if (!Plain(*I) || Touch(*I, X))
          return false;
        if (!Touch(*I, Other))
          continue;
        if (I->getOpcode() != RISCC::MTS || !DeadAfter(Save, X) ||
            llvm::any_of(Between(Save, *Commit), [&](const MachineInstr &MI) {
              return &MI != Op && Touch(MI, Other);
            }))
          return false;
        Register Y = I->getOperand(1).getReg();
        if (!IsGPR(Y))
          return false;
        Op->setDesc(TII.get(Add));
        Op->getOperand(0).setReg(X);
        Op->getOperand(1).setReg(X);
        Op->getOperand(2).setReg(Y);
        auto &BB = *Save.getParent();
        BB.splice(I, &BB, Op->getIterator());
        Save.getOperand(0).setReg(Other);
        I->eraseFromParent();
        Read->eraseFromParent();
        Commit->eraseFromParent();
        return true;
      }
      return false;
    }
    // Evaluate a binary operation in its other input's register, provided
    // that input is unchanged and unobserved throughout the spill interval.
    if (!IsGPR(Other) || X == Other || (D != Other && D != T) ||
        (D != Other && !Op->getOperand(0).isRenamable()) ||
        (X != T && !Op->getOperand(Src).isRenamable()) ||
        llvm::any_of(Between(Save, *Op),
                     [&](const MachineInstr &MI) { return Touch(MI, Other); }))
      return false;
    for (unsigned K : {0u, 1u, 2u})
      if (Op->getRegClassConstraint(K, &TII, &TRI) != STI.getGPRClass())
        return false;
    if (D == T) {
      // Carry T's result in Other, using T for any intervening values of
      // Other. Stop once the original assignment can resume. Validate the
      // whole interval before changing anything, including tied operands.
      SmallVector<MachineOperand *, 8> Rename;
      bool Replaced = false, Restored = false;
      unsigned Left = Window;
      for (auto I = std::next(Op->getIterator());
           I != Op->getParent()->instr_end() && Left--; ++I) {
        if (!Plain(*I) || I->modifiesRegister(T, &TRI) ||
            (!Replaced && I->readsRegister(Other, &TRI)))
          return false;
        Replaced |= I->definesRegister(Other, &TRI);
        Restored = I->definesRegister(Other, &TRI) && DeadAfter(*I, T);
        for (auto &MO : I->operands()) {
          if (!MO.isReg() || (MO.getReg() != T && MO.getReg() != Other) ||
              (Restored && MO.isDef()))
            continue;
          if (MO.isTied() || !MO.isRenamable() ||
              I->getRegClassConstraint(I->getOperandNo(&MO), &TII, &TRI) !=
                  STI.getGPRClass())
            return false;
          Rename.push_back(&MO);
        }
        if (Restored)
          break;
      }
      if (!Restored)
        return false;
      for (auto *MO : Rename)
        MO->setReg(MO->getReg() == T ? Other : T);
    }
    Op->getOperand(0).setReg(Other);
    Op->getOperand(Src).setReg(X);
    auto &BB = *Save.getParent();
    BB.splice(Save.getIterator(), &BB, Op->getIterator());
    Save.eraseFromParent();
    Read->eraseFromParent();
    return true;
  };
  bool Changed = false;
  for (auto &BB : MF) {
    bool Local = false;
    // One elimination may make an earlier source available to a remaining
    // ADDS. Restart after mutation; cap rescans of very large blocks.
    for (unsigned Iter = 0; Iter != 4; ++Iter) {
      bool Folded = false;
      for (auto &MI : BB) {
        if (MI.getOpcode() == RISCC::MTS && Plain(MI) && Try(MI)) {
          Folded = Local = true;
          break;
        }
      }
      if (!Folded)
        break;
    }
    if (Local) {
      recomputeLivenessFlags(BB);
      Changed = true;
    }
  }
  return Changed;
}

static cl::opt<bool> FastDSPShifts(
    "riscc-fast-dsp-shifts", cl::Hidden,
    cl::desc("Use the two-cycle Fast DSP for iterative left shifts"));

// Fast shifts one bit per clock. Materialize a power of two in the result
// register, then use the low product. Do this after RA so a temporary never
// causes a spill. Cached has a barrel shifter; fabric MUL is iterative too.
static bool useFastDSPShifts(MachineFunction &MF) {
  const auto &ST = MF.getSubtarget<RISCCSubtarget>();
  if (!ST.hasMul() || !ST.hasWideShift() || ST.hasVsh())
    return false;
  const auto &TII = *ST.getInstrInfo();
  unsigned Shift = TII.getNativeOpcode(RISCC::SLLI);
  unsigned Mul = TII.getNativeOpcode(RISCC::MUL);
  auto Eligible = [Shift](const MachineInstr &MI) {
    return MI.getOpcode() == Shift && MI.getNumOperands() == 3 &&
           !MI.getOperand(1).isUndef() && !MI.isBundled() &&
           !MI.getPreInstrSymbol() && !MI.getPostInstrSymbol() &&
           !isPhysicalValueBarrier(MI);
  };
  bool Changed = false;
  for (auto &BB : MF) {
    for (auto I = BB.begin(); I != BB.end();) {
      MachineInstr &First = *I++;
      if (!Eligible(First))
        continue;
      Register Dst = First.getOperand(0).getReg();
      if (Dst == First.getOperand(1).getReg() || Dst == ST.getStackPointer())
        continue;
      unsigned Bits = First.getOperand(2).getImm();
      auto End = I;
      while (End != BB.end() && Eligible(*End) &&
             End->getOperand(0).getReg() == Dst &&
             End->getOperand(1).getReg() == Dst) {
        Bits += End->getOperand(2).getImm();
        ++End;
      }
      // RC32 needs a literal above bit 7. Charge two memory beats and the
      // load-use delay. Pool alignment and skips can add bytes at size levels.
      bool Pool = ST.isRC32() && Bits >= 8;
      if (Bits >= ST.getXLenVT().getSizeInBits() || Bits <= (Pool ? 6u : 3u) ||
          (MF.getFunction().hasOptSize() && (Pool || End == I)))
        continue;
      TII.materializeImmediate(BB, First, First.getDebugLoc(), Dst, 1LL << Bits);
      BuildMI(BB, First, First.getDebugLoc(), TII.get(Mul))
          .add(std::prev(End)->getOperand(0))
          .add(First.getOperand(1))
          .addReg(Dst, RegState::Kill);
      BB.erase(First.getIterator(), End);
      I = End;
      Changed = true;
    }
  }
  return Changed;
}

static bool optimizePhysicalRegisters(MachineFunction &MF) {
  bool Changed = coalesceLoopBranchCopyPaths(MF);
  Changed |= keepLoopBranchValueInR0(MF);
  Changed |= foldLoadHandoffs(MF);
  Changed |= rotateLoopCopies(MF);
  Changed |= sinkLoopInductionSaves(MF);
  Changed |= pipelineLoopSaves(MF);
  Changed |= fillLoopLoadGap(MF);
  Changed |= MF.getFunction().hasOptSize() && coalesceRISCCLocalCopies(MF);
  Changed |= foldPhysicalImmediateChains(MF);
  Changed |= foldR0ImmediateAdds(MF);
  Changed |= foldConditionalImmediateAdds(MF);
  Changed |= removeRepeatedPhysicalValues(MF);
  Changed |= foldRISCCAdds(MF);
  Changed |= optimizeRISCCTransfers(MF);
  Changed |= synthesizeUnsharedConstants(MF);
  Changed |= FastDSPShifts && useFastDSPShifts(MF);
  Changed |= foldReturnTransfers(MF);
  return Changed;
}

// Legalization splits shifts into eight-bit chunks. When several shifts of
// the same word are needed, use the smaller results as stepping stones, e.g.
// x >> 6, x >> 11, x >> 25 need only four shifts (6, 5, 8, 6).
static bool shareShiftChains(MachineFunction &MF) {
  const auto &STI = MF.getSubtarget<RISCCSubtarget>();
  MachineRegisterInfo &MRI = MF.getRegInfo();
  if (!STI.hasWideShift() || !MRI.isSSA())
    return false;
  const auto &TII = *STI.getInstrInfo();
  const unsigned Left = TII.getNativeOpcode(RISCC::SLLI);
  const unsigned Right = TII.getNativeOpcode(RISCC::SRLI);
  const unsigned Bits = STI.isRC32() ? 32 : 16;
  bool Changed = false;
  for (MachineBasicBlock &BB : MF) {
    struct Shift {
      MachineInstr *MI;
      unsigned Amount;
    };
    SmallVector<SmallVector<Shift, 6>, 8> Groups;
    DenseMap<std::pair<Register, unsigned>, unsigned> Roots;
    DenseMap<Register, std::pair<unsigned, unsigned>> Steps;
    for (MachineInstr &MI : BB) {
      // Do not extend shift live ranges across memory operations (notably
      // interleaved table lookups) or across scheduling barriers.
      if (MI.mayLoadOrStore() || MI.isCall() || MI.isInlineAsm() ||
          MI.hasUnmodeledSideEffects() || MI.isTerminator()) {
        Roots.clear();
        Steps.clear();
        continue;
      }
      unsigned Op = MI.getOpcode();
      if ((Op != Left && Op != Right) || MI.getNumOperands() != 3 ||
          MI.isBundled() || MI.getFlags() || MI.peekDebugInstrNum() ||
          MI.getPreInstrSymbol() || MI.getPostInstrSymbol() ||
          !MI.getOperand(2).isImm() || MI.getOperand(2).getImm() < 1 ||
          MI.getOperand(2).getImm() > 8 || MI.getOperand(1).isUndef() ||
          MI.getOperand(0).getSubReg() || MI.getOperand(1).getSubReg())
        continue;
      Register Dst = MI.getOperand(0).getReg(), Src = MI.getOperand(1).getReg();
      if (!Dst.isVirtual() || !Src.isVirtual())
        continue;
      unsigned Amount = MI.getOperand(2).getImm(), Group;
      auto It = Steps.find(Src);
      if (It != Steps.end() &&
          Groups[It->second.first].front().MI->getOpcode() == Op &&
          Amount + It->second.second < Bits) {
        Group = It->second.first;
        Amount += It->second.second;
      } else {
        auto [Root, Inserted] = Roots.try_emplace({Src, Op}, Groups.size());
        if (Inserted)
          Groups.emplace_back();
        Group = Root->second;
      }
      Groups[Group].push_back({&MI, Amount});
      Steps[Dst] = {Group, Amount};
    }
    for (auto &Group : Groups) {
      if (Group.size() < 3 || Group.size() > 12)
        continue;
      SmallVector<Shift, 4> Results;
      for (Shift S : Group) {
        Register Dst = S.MI->getOperand(0).getReg();
        if (llvm::any_of(MRI.use_instructions(Dst), [&](MachineInstr &Use) {
              return !llvm::any_of(Group,
                                   [&](Shift T) { return T.MI == &Use; });
            }))
          Results.push_back(S);
      }
      if (Results.size() < 2)
        continue;
      llvm::sort(Results, [](Shift A, Shift B) { return A.Amount < B.Amount; });
      unsigned Cost = 0, Prev = 0;
      for (Shift S : Results) {
        if (S.Amount == Prev) {
          Cost = Group.size();
          break;
        }
        Cost += divideCeil(S.Amount - Prev, 8u);
        Prev = S.Amount;
      }
      // Identical prefixes will already be folded by MachineCSE. Do not
      // lengthen live ranges unless rechunking beats that baseline.
      uint32_t Distinct = 0;
      for (Shift S : Group)
        Distinct |= 1u << S.Amount;
      if (Cost >= unsigned(llvm::popcount(Distinct)))
        continue;
      MachineInstr *First = Group.front().MI;
      Register Src = First->getOperand(1).getReg();
      Prev = 0;
      for (Shift S : Results) {
        while (Prev < S.Amount) {
          unsigned Delta = std::min(8u, S.Amount - Prev);
          Prev += Delta;
          Register Dst = Prev == S.Amount
                             ? S.MI->getOperand(0).getReg()
                             : MRI.createVirtualRegister(STI.getGPRClass());
          BuildMI(BB, First, S.MI->getDebugLoc(), First->getDesc(), Dst)
              .addReg(Src)
              .addImm(Delta);
          MRI.clearKillFlags(Src);
          Src = Dst;
        }
      }
      for (Shift S : Group)
        S.MI->eraseFromParent();
      Changed = true;
    }
  }
  return Changed;
}

class RISCCMachineOptimizeLegacy final : public MachineFunctionPass {
public:
  static char ID;
  RISCCMachineOptimizeLegacy() : MachineFunctionPass(ID) {}
  StringRef getPassName() const override {
    return "RISC-C machine SSA optimizations";
  }
  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.setPreservesCFG();
    MachineFunctionPass::getAnalysisUsage(AU);
  }
  bool runOnMachineFunction(MachineFunction &MF) override {
    bool Changed = removeRedundantExtensions(MF);
    Changed |= removeUnusedUpperBits(MF);
    Changed |= foldAddressOffsets(MF);
    Changed |= delayAddsAcrossCalls(MF);
    Changed |= shareShiftChains(MF);
    Changed |= recoverRISCCAffineBases(MF);
    return placeRISCCAddsOperands(MF) || Changed;
  }
};

class RISCCPostRAOptimizeLegacy final : public MachineFunctionPass {
public:
  static char ID;
  RISCCPostRAOptimizeLegacy() : MachineFunctionPass(ID) {}
  StringRef getPassName() const override {
    return "RISC-C physical-register optimizations";
  }
  void getAnalysisUsage(AnalysisUsage &AU) const override {
    MachineFunctionPass::getAnalysisUsage(AU);
  }
  bool runOnMachineFunction(MachineFunction &MF) override {
    return optimizePhysicalRegisters(MF);
  }
};

// Block placement can duplicate a test into a predecessor where its input
// is constant. Track local immediates and copies without running the full
// physical-value pass again after scheduling.
static bool foldPlacedBranches(MachineFunction &MF) {
  const auto &STI = MF.getSubtarget<RISCCSubtarget>();
  const auto &TII = *STI.getInstrInfo();
  const auto &TRI = *STI.getRegisterInfo();
  const unsigned Mov = TII.getNativeOpcode(RISCC::MOV);
  const unsigned Load = TII.getNativeOpcode(RISCC::LDI);
  bool Changed = false;
  for (MachineBasicBlock &BB : MF) {
    if (BB.succ_size() != 2)
      continue;
    auto LocalConstant = [&](Register R) -> std::optional<uint32_t> {
      for (auto I = BB.getFirstTerminator(); I != BB.begin();) {
        MachineInstr &MI = *--I;
        if (isPhysicalValueBarrier(MI) || MI.isBundled() || MI.isBundle())
          break;
        if (!MI.modifiesRegister(R, &TRI))
          continue;
        if (MI.getNumOperands() != 2 || !MI.getOperand(0).isReg() ||
            MI.getOperand(0).getReg() != R)
          break;
        auto &Src = MI.getOperand(1);
        if (MI.getOpcode() == Load && Src.isImm() && !Src.getTargetFlags())
          return Src.getImm() & (STI.isRC32() ? UINT32_MAX : UINT16_MAX);
        if (MI.getOpcode() != Mov || Src.isUndef())
          break;
        R = Src.getReg();
      }
      return std::nullopt;
    };
    auto Value = LocalConstant(RISCC::R0);
    if (!Value)
      continue;
    MachineInstr *Last = &*std::prev(BB.getFirstTerminator());
    if (!foldConstantBranch(BB, *Value, STI, /*Late=*/true))
      continue;

    // A shared successor may do nothing but test another known register.
    // Bypass it only if its copy to R0 is dead on the selected edge.
    MachineBasicBlock *Test = *BB.succ_begin();
    if (Test != &BB && Test->pred_size() > 1 && !Test->empty() &&
        !Test->isEHScopeEntry() && !Test->isInlineAsmBrIndirectTarget()) {
      MachineInstr &Copy = Test->front();
      if (Copy.getOpcode() == Mov && Copy.getNumOperands() == 2 &&
          Copy.getOperand(0).getReg() == RISCC::R0 && !Copy.isBundled() &&
          !isPhysicalValueBarrier(Copy) && !Copy.getOperand(1).isUndef() &&
          std::next(Test->begin()) == Test->getFirstTerminator()) {
        auto Src = LocalConstant(Copy.getOperand(1).getReg());
        MachineBasicBlock *To =
            Src ? constantBranchTarget(*Test, *Src, STI) : nullptr;
        if (To && To != Test && To != &BB && !To->isLiveIn(RISCC::R0) &&
            !To->isEHPad() && To->getSectionID() == BB.getSectionID()) {
          DebugLoc DL = BB.findBranchDebugLoc();
          TII.removeBranch(BB);
          BB.replaceSuccessor(Test, To);
          if (To != BB.getNextNode())
            TII.insertBranch(BB, To, nullptr, {}, DL);
        }
      }
    }
    if ((Last->getOpcode() == Mov || Last->getOpcode() == Load) &&
        Last->getNumOperands() == 2 &&
        Last->getOperand(0).getReg() == RISCC::R0 &&
        !Last->peekDebugInstrNum() && !Last->getPreInstrSymbol() &&
        !Last->getPostInstrSymbol() && !(*BB.succ_begin())->isLiveIn(RISCC::R0))
      Last->eraseFromParent();
    recomputeLivenessFlags(BB);
    Changed = true;
  }
  return Changed;
}

// Put a hot loop continuation on the taken edge without introducing a jump.
// Move the loop body into a fallthrough gap before the test or its
// preheader. No new edge or BTB slot is needed.
static bool rotateFoldedLoops(MachineFunction &MF) {
  const auto &ST = MF.getSubtarget<RISCCSubtarget>();
  if (!ST.tuneBranchFold(MF.getFunction()) || MF.hasBBSections())
    return false;
  const auto &TII = *ST.getInstrInfo();
  bool Changed = false;
  auto CanDropJump = [&](const MachineInstr &J, const MachineBasicBlock *To) {
    return J.getOpcode() == RISCC::JMP8 && !J.isBundled() &&
           !J.getPreInstrSymbol() && !J.getPostInstrSymbol() &&
           TII.getBranchDestBlock(J) == To;
  };
  for (auto &Head : MF) {
    auto *Body = Head.getNextNode();
    auto Br = Head.getFirstTerminator();
    if (!Body || Head.succ_size() != 2 || Br == Head.end() ||
        std::next(Br) != Head.end() ||
        !TII.isConditionalBranchOpcode(Br->getOpcode()) ||
        !TII.isFoldedTransfer(*Br, Body))
      continue;
    auto *Exit = TII.getBranchDestBlock(*Br);
    if (!Exit || !Head.isSuccessor(Exit))
      continue;
    auto *Last = Exit->getPrevNode();
    if (!Last || Last->empty() || !Last->back().isBarrier())
      continue;
    auto *Insert = &Head;
    if (auto *Prev = Head.getPrevNode(); Prev && Prev->canFallThrough())
      Insert = Prev;
    auto *Before = Insert->getPrevNode();
    // Do not insert into a conditional skip over a long jump: that pair
    // can already share one prediction on implementations with chaining.
    if (!Before || Before->empty() || !Before->back().isBarrier() ||
        Before->back().getOpcode() == RISCC::JMP16)
      continue;

    // For a more distant latch, require a concrete saving on entry. Only
    // move one continuous fallthrough chain, not unrelated adjacent blocks.
    if (!Body->isSuccessor(&Head) && !CanDropJump(Before->back(), Body))
      continue;
    auto Fits = [&]() {
      int64_t Bytes = 0;
      bool Backedge = false;
      for (auto *BB = Insert; BB != Exit; BB = BB->getNextNode()) {
        if (!BB || BB->isEHPad() || BB->hasAddressTaken() ||
            BB->isInlineAsmBrIndirectTarget() || BB->getAlignment() > Align(2) ||
            (BB != Last && !BB->canFallThrough()))
          return false;
        if (BB != Insert && BB != &Head && BB->isSuccessor(&Head))
          Backedge = true;
        for (auto &MI : *BB) {
          if (MI.isCFIInstruction() || MI.isInlineAsm() || MI.isBundled())
            return false;
          Bytes += TII.getInstSizeInBytes(MI);
        }
        if (!TII.isBranchOffsetInRange(Br->getOpcode(), 2 - Bytes))
          return false;
      }
      return Backedge;
    };
    if (!Fits())
      continue;

    Br->setDesc(TII.get(TII.getOppositeBranchOpcode(Br->getOpcode())));
    Br->getOperand(0).setMBB(Body);
    MF.splice(Insert->getIterator(), Body->getIterator(), Exit->getIterator());
    for (auto *BB : {Before, Last})
      if (CanDropJump(BB->back(), BB->getNextNode()))
        BB->back().eraseFromParent();
    Changed = true;
  }
  return Changed;
}

static bool optimizeLateTransfers(MachineFunction &MF) {
  bool Changed = MF.getFunction().hasOptSize() && coalesceRISCCLocalCopies(MF);
  Changed |= removeSignBranchShifts(MF);
  Changed |= optimizeLateSignMasks(MF);
  Changed |= FastDSPShifts && useFastDSPShifts(MF);
  Changed |= foldReturnTransfers(MF);
  Changed |= keepLoadBaseAtJoin(MF);
  if (!MF.getFunction().hasOptSize() &&
      MF.getProperties().hasProperty(
          MachineFunctionProperties::Property::TracksLiveness)) {
    Changed |= splitPointerUpdates(MF);
    Changed |= foldPlacedBranches(MF);
    Changed |= rotateFoldedLoops(MF);
  }
  Changed |= foldRISCCResultCopies(MF);
  Changed |= consumeBeforeSpill(MF);
  return pairCountedReductions(MF) || Changed;
}

class RISCCReturnOptimizeLegacy final : public MachineFunctionPass {
public:
  static char ID;
  RISCCReturnOptimizeLegacy() : MachineFunctionPass(ID) {}
  StringRef getPassName() const override {
    return "RISC-C return transfer optimizations";
  }
  bool runOnMachineFunction(MachineFunction &MF) override {
    return optimizeLateTransfers(MF);
  }
};
} // namespace

char RISCCMachineOptimizeLegacy::ID = 0;
INITIALIZE_PASS(RISCCMachineOptimizeLegacy, DEBUG_TYPE,
                "RISC-C machine SSA optimizations", false, false)
FunctionPass *llvm::createRISCCMachineOptimizeLegacyPass() {
  return new RISCCMachineOptimizeLegacy();
}
PreservedAnalyses
RISCCMachineOptimizePass::run(MachineFunction &MF,
                              MachineFunctionAnalysisManager &) {
  bool Changed = removeRedundantExtensions(MF);
  Changed |= removeUnusedUpperBits(MF);
  Changed |= foldAddressOffsets(MF);
  Changed |= delayAddsAcrossCalls(MF);
  Changed |= shareShiftChains(MF);
  Changed |= recoverRISCCAffineBases(MF);
  Changed |= placeRISCCAddsOperands(MF);
  return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}

char RISCCPostRAOptimizeLegacy::ID = 0;
INITIALIZE_PASS(RISCCPostRAOptimizeLegacy, "riscc-postra-optimize",
                "RISC-C physical-register optimizations", false, false)
FunctionPass *llvm::createRISCCPostRAOptimizeLegacyPass() {
  return new RISCCPostRAOptimizeLegacy();
}
PreservedAnalyses
RISCCPostRAOptimizePass::run(MachineFunction &MF,
                             MachineFunctionAnalysisManager &) {
  return optimizePhysicalRegisters(MF) ? PreservedAnalyses::none()
                                       : PreservedAnalyses::all();
}

char RISCCReturnOptimizeLegacy::ID = 0;
INITIALIZE_PASS(RISCCReturnOptimizeLegacy, "riscc-return-optimize",
                "RISC-C return transfer optimizations", false, false)
FunctionPass *llvm::createRISCCReturnOptimizeLegacyPass() {
  return new RISCCReturnOptimizeLegacy();
}
PreservedAnalyses
RISCCReturnOptimizePass::run(MachineFunction &MF,
                             MachineFunctionAnalysisManager &) {
  return optimizeLateTransfers(MF) ? PreservedAnalyses::none()
                                   : PreservedAnalyses::all();
}
