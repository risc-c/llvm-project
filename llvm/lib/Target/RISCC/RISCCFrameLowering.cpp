//===-- RISCCFrameLowering.cpp - RISCC Frame Lowering ---------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "RISCCFrameLowering.h"
#include "RISCCCallPolicy.h"
#include "RISCCInstrInfo.h"
#include "RISCCMachineFunctionInfo.h"
#include "RISCCSubtarget.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/CodeGen/MachineFrameInfo.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include "llvm/CodeGen/RegisterScavenging.h"
#include "llvm/IR/Function.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Target/CGPassBuilderOption.h"
#include "llvm/Target/TargetMachine.h"
#include <algorithm>
#include <optional>

using namespace llvm;

static cl::list<std::string> JalzStack("riscc-jalz-stack", cl::Hidden);

// The helpers own the entire ABI save area and return through the saved link.
static bool canUseJalzFrame(const MachineFunction &MF,
                            ArrayRef<CalleeSavedInfo> CSI) {
  const auto &ST = MF.getSubtarget<RISCCSubtarget>();
  const auto &Frame = MF.getFrameInfo();
  const Function &F = MF.getFunction();
  if (CSI.size() != 3 || CSI[0].getReg() != RISCC::R4 ||
      CSI[1].getReg() != RISCC::R5 || CSI[2].getReg() != RISCC::R6 ||
      !F.hasOptSize() || F.hasOptNone() || F.hasFnAttribute(Attribute::Hot) ||
      (F.hasAddressTaken() && !F.hasMinSize()) ||
      F.hasFnAttribute("interrupt") || F.hasFnAttribute(Attribute::Naked) ||
      F.hasFnAttribute(Attribute::UWTable) || F.hasPersonalityFn() ||
      F.hasFnAttribute(Attribute::NoReturn) || Frame.hasTailCall() ||
      Frame.hasVarSizedObjects() || !Frame.getSavePoints().empty() ||
      Frame.getMaxAlign() > ST.getStackAlignment() ||
      MF.front().isLiveIn(RISCC::R0) || !MF.front().pred_empty())
    return false;
  for (int I = Frame.getObjectIndexBegin(); I < 0; ++I)
    if (!Frame.isDeadObjectIndex(I) && Frame.getObjectOffset(I) < 0)
      return false;

  Register Link = MF.getInfo<RISCCMachineFunctionInfo>()->getReturnAddressReg();
  if ((Link != RISCC::S7 && Link != RISCC::S3) ||
      (Link != RISCC::S7 && MF.front().isLiveIn(RISCC::S7)))
    return false;
  const auto *TRI = ST.getRegisterInfo();
  unsigned Ret = Link == RISCC::S7 ? RISCC::LINK_S7_RET : RISCC::RETS;
  // A leaf can acquire its first S7 call when the machine outliner runs.
  bool HasReturn = false;
  for (const auto &BB : MF) {
    if (BB.isEHPad() || BB.isEHFuncletEntry() || BB.hasAddressTaken())
      return false;
    for (const auto &MI : BB) {
      if (MI.isInlineAsm() || MI.isCFIInstruction() || MI.isBundled())
        return false;

      if (!MI.isReturn())
        continue;
      // PEI restores at the first terminator. POP must replace that terminator.
      if (MI.getOpcode() != Ret || !BB.succ_empty() || &MI != &BB.back() ||
          &MI != &*BB.getFirstTerminator() || !MI.readsRegister(Link, TRI) ||
          MI.readsRegister(RISCC::R0, TRI) ||
          (Link != RISCC::S7 && MI.readsRegister(RISCC::S7, TRI)))
        return false;
      HasReturn = true;
    }
  }
  return HasReturn;
}

// PEI has now assigned offsets. Both ends must agree on the exact helper
// layout and on the single ADDI needed for any remaining local storage.
static std::optional<int64_t> jalzLocalSize(const MachineFrameInfo &Frame,
                                            int LR, unsigned Slot) {
  const unsigned Window = 4 * Slot;
  if (Frame.getStackSize() < Window || Frame.getStackSize() - Window > 127)
    return std::nullopt;
  int64_t Offset = -int64_t(Slot);
  if (Frame.getObjectOffset(LR) != Offset)
    return std::nullopt;
  for (const auto &CS : Frame.getCalleeSavedInfo()) {
    Offset -= Slot;
    if (Frame.getObjectOffset(CS.getFrameIdx()) != Offset)
      return std::nullopt;
  }
  return Frame.getStackSize() - Window;
}

RISCCFrameLowering::RISCCFrameLowering(const RISCCSubtarget &STI)
    : TargetFrameLowering(StackGrowsDown, STI.getStackAlignment(), 0,
                          STI.getStackAlignment()),
      STI(STI) {}

bool RISCCFrameLowering::enableCalleeSaveSkip(const MachineFunction &MF) const {
  // The S-register planner also queries this before PEI determines the saves.
  // Keep its eligibility identical to the generic noreturn/nounwind check;
  // interrupt handlers must still preserve the interrupted register state.
  const Function &F = MF.getFunction();
  return F.hasFnAttribute(Attribute::NoReturn) &&
         F.hasFnAttribute(Attribute::NoUnwind) &&
         !F.hasFnAttribute(Attribute::UWTable) &&
         !F.hasFnAttribute("interrupt");
}

bool RISCCFrameLowering::enableShrinkWrapping(const MachineFunction &MF) const {
  const Function &F = MF.getFunction();
  const MachineFrameInfo &MFI = MF.getFrameInfo();
  const TargetMachine &TM = MF.getTarget();
  if (STI.isNano() || F.hasOptNone() ||
      F.hasFnAttribute("interrupt") || F.hasFnAttribute(Attribute::UWTable) ||
      F.hasPersonalityFn() || MFI.hasVarSizedObjects() ||
      MFI.getMaxAlign() > getStackAlign() ||
      TM.getBBSectionsType() != BasicBlockSection::None ||
      TM.Options.EnableMachineFunctionSplitter ||
      getCGPassBuilderOption().EnableMachineFunctionSplitter)
    return false;
  for (const MachineBasicBlock &MBB : MF) {
    if (MBB.isEHPad() || MBB.hasAddressTaken())
      return false;
    for (const MachineInstr &MI : MBB) {
      if (MI.isDebugInstr())
        continue;
      if (MI.isInlineAsm() || MI.isBundled() || MI.isCFIInstruction())
        return false;
    }
  }
  return true;
}

bool RISCCFrameLowering::canUseAsPrologue(const MachineBasicBlock &MBB) const {
  // LR and S-register saves use R0 even when the SP adjustment is immediate.
  return !MBB.isLiveIn(RISCC::R0);
}

bool RISCCFrameLowering::canUseAsEpilogue(const MachineBasicBlock &MBB) const {
  // emitEpilogue currently restores immediately before a return/tail transfer.
  // Do not move it before ordinary work in a fallthrough restore block.
  auto I = MBB.getLastNonDebugInstr();
  return I != MBB.end() && I->isReturn() &&
         !I->readsRegister(RISCC::R0, STI.getRegisterInfo());
}

static void adjustSP(MachineBasicBlock &MBB, MachineBasicBlock::iterator I,
                     const DebugLoc &DL, const RISCCSubtarget &STI,
                     int64_t Amount, MachineInstr::MIFlag Flag,
                     Register Scratch = RISCC::R0) {
  if (!Amount)
    return;
  const auto &TII = *STI.getInstrInfo();
  MCRegister SP = STI.getStackPointer();
  // RC32 can use up to three ADDIs before a literal becomes worthwhile;
  // RC16 can materialize the adjustment without a pool. Share the emission.
  if (isInt<8>(Amount) || (STI.isRC32() && Amount >= -384 && Amount <= 381)) {
    while (Amount) {
      int64_t Step = std::clamp<int64_t>(Amount, -128, 127);
      BuildMI(MBB, I, DL, TII.get(TII.getNativeOpcode(RISCC::ADDI)), SP)
          .addReg(SP)
          .addImm(Step)
          .setMIFlag(Flag);
      Amount -= Step;
    }
    return;
  }
  TII.materializeImmediate(MBB, I, DL, Scratch, std::abs(Amount), Flag);
  unsigned Opcode = TII.getNativeOpcode(Amount < 0 ? RISCC::SUB : RISCC::ADD);
  BuildMI(MBB, I, DL, TII.get(Opcode), SP)
      .addReg(SP)
      .addReg(Scratch)
      .setMIFlag(Flag);
}

void RISCCFrameLowering::emitPrologue(MachineFunction &MF,
                                      MachineBasicBlock &MBB) const {
  auto I = MBB.begin();
  DebugLoc DL = I == MBB.end() ? DebugLoc() : I->getDebugLoc();
  const auto &TII = *STI.getInstrInfo();
  uint64_t Size = MF.getFrameInfo().getStackSize();
  if (!STI.isRC32() && Size > 0xffff)
    report_fatal_error("RISC-C stack frame exceeds the 16-bit address space");
  const auto &FuncInfo = *MF.getInfo<RISCCMachineFunctionInfo>();
  int FI = FuncInfo.getLRSpillFI();
  if (FuncInfo.hasJalzFrame()) {
    const auto &Frame = MF.getFrameInfo();
    if (auto Local = jalzLocalSize(Frame, FI, STI.getSlotSize())) {
      BuildMI(MBB, I, DL, TII.get(RISCC::MFS), RISCC::R0)
          .addReg(FuncInfo.getReturnAddressReg())
          .setMIFlag(MachineInstr::FrameSetup);
      BuildMI(MBB, I, DL, TII.get(RISCC::JALZ_PUSH))
          .setMIFlag(MachineInstr::FrameSetup);
      adjustSP(MBB, I, DL, STI, -*Local, MachineInstr::FrameSetup);
      return;
    }
    // PEI deferred the saves. Fall back to inline code for an unsuitable
    // layout.
    for (const auto &CS : Frame.getCalleeSavedInfo())
      spillCalleeSavedRegister(MBB, I, CS, &TII, STI.getRegisterInfo());
    I = MBB.begin();
  }
  adjustSP(MBB, I, DL, STI, -int64_t(Size), MachineInstr::FrameSetup);
  MCRegister LRSave = FuncInfo.getLRSaveReg();
  if (!STI.isNano() && (FI >= 0 || LRSave)) {
    BuildMI(MBB, I, DL, TII.get(RISCC::MFS), RISCC::R0)
        .addReg(FuncInfo.getReturnAddressReg())
        .setMIFlag(MachineInstr::FrameSetup);
    if (LRSave)
      BuildMI(MBB, I, DL, TII.get(RISCC::MTS), LRSave)
          .addReg(RISCC::R0, RegState::Kill)
          .setMIFlag(MachineInstr::FrameSetup);
    else
      BuildMI(MBB, I, DL, TII.get(TII.getNativeOpcode(RISCC::ST)))
          .addReg(RISCC::R0, RegState::Kill)
          .addFrameIndex(FI)
          .addImm(0)
          .setMIFlag(MachineInstr::FrameSetup);
  }
}

void RISCCFrameLowering::emitEpilogue(MachineFunction &MF,
                                      MachineBasicBlock &MBB) const {
  auto I = MBB.getLastNonDebugInstr();
  DebugLoc DL = I == MBB.end() ? DebugLoc() : I->getDebugLoc();
  const auto &TII = *STI.getInstrInfo();
  const auto &FuncInfo = *MF.getInfo<RISCCMachineFunctionInfo>();
  int FI = FuncInfo.getLRSpillFI();
  MCRegister LRSave = FuncInfo.getLRSaveReg();
  if (FuncInfo.hasJalzFrame()) {
    const auto &Frame = MF.getFrameInfo();
    if (auto Local = jalzLocalSize(Frame, FI, STI.getSlotSize())) {
      adjustSP(MBB, I, DL, STI, *Local, MachineInstr::FrameDestroy);
      auto Pop = BuildMI(MBB, I, DL, TII.get(RISCC::JALZ_POP))
                     .setMIFlag(MachineInstr::FrameDestroy);
      for (const auto &MO : I->implicit_operands())
        if (!MO.isReg() || MO.getReg() != FuncInfo.getReturnAddressReg())
          Pop.add(MO);
      I->eraseFromParent();
      return;
    }
    restoreInline(MBB, I, Frame.getCalleeSavedInfo(), STI.getRegisterInfo());
  }
  // Mainline code may tail-call between public S3 and private S7 conventions.
  // LowerCall already emitted the link copy before this epilogue. Feed that
  // copy from our saved address, rather than a link overwritten by a call.
  bool PrivateTail = I->getOpcode() == RISCC::LINK_S7_TAIL16 ||
                     I->getOpcode() == RISCC::LINK_S7_TAIL_MIN ||
                     I->getOpcode() == RISCC::LINK_S7_TAIL32_LITERAL;
  bool ChangesLink =
      I->isCall() && I->isReturn() && !STI.isNano() &&
      FuncInfo.getReturnAddressReg() != (PrivateTail ? RISCC::S7 : RISCC::S3);
  if (ChangesLink && (FI >= 0 || LRSave)) {
    auto Copy = I;
    while (Copy != MBB.begin()) {
      --Copy;
      if (Copy->isCall() || Copy->getFlag(MachineInstr::FrameSetup))
        break;
      if ((!Copy->isCopy() && Copy->getOpcode() != RISCC::MFS) ||
          Copy->getOperand(1).getReg() != FuncInfo.getReturnAddressReg())
        continue;
      if (LRSave)
        Copy->getOperand(1).setReg(LRSave);
      else {
        BuildMI(MBB, Copy, Copy->getDebugLoc(),
                TII.get(TII.getNativeOpcode(RISCC::LD)),
                Copy->getOperand(0).getReg())
            .addFrameIndex(FI)
            .addImm(0)
            .setMIFlag(MachineInstr::FrameDestroy);
        Copy->eraseFromParent();
      }
      FI = -1;
      LRSave = MCRegister();
      break;
    }
    assert(FI < 0 && !LRSave && "tail call is missing its link copy");
  }
  // A normal return can use the saved address directly. Tail calls still
  // need the incoming link restored for the callee's calling convention.
  if (LRSave &&
      (I->getOpcode() == RISCC::RETS || I->getOpcode() == RISCC::LINK_S7_RET)) {
    auto Ret = BuildMI(MBB, I, DL, TII.get(RISCC::RET)).addReg(LRSave);
    for (const MachineOperand &MO : I->implicit_operands())
      if (!MO.isReg() || MO.getReg() != FuncInfo.getReturnAddressReg())
        Ret.add(MO);
    I->eraseFromParent();
    I = Ret->getIterator();
    LRSave = MCRegister();
  }
  MachineInstr *RestoreLink = nullptr;
  if (!STI.isNano() && (FI >= 0 || LRSave)) {
    if (LRSave)
      BuildMI(MBB, I, DL, TII.get(RISCC::MFS), RISCC::R0)
          .addReg(LRSave)
          .setMIFlag(MachineInstr::FrameDestroy);
    else
      BuildMI(MBB, I, DL, TII.get(TII.getNativeOpcode(RISCC::LD)), RISCC::R0)
          .addFrameIndex(FI)
          .addImm(0)
          .setMIFlag(MachineInstr::FrameDestroy);
    RestoreLink =
        BuildMI(MBB, I, DL, TII.get(RISCC::MTS), FuncInfo.getReturnAddressReg())
            .addReg(RISCC::R0, RegState::Kill)
            .setMIFlag(MachineInstr::FrameDestroy);
  }
  // A Nano tail return may hold its target in r0 while a large stack
  // adjustment needs a temporary.
  Register Scratch = STI.isNano() && I != MBB.end() &&
                             I->getOpcode() == RISCC::RET_NANO &&
                             I->getOperand(0).getReg() == RISCC::R0
                         ? RISCC::R7
                         : RISCC::R0;
  adjustSP(MBB, I, DL, STI, MF.getFrameInfo().getStackSize(),
           MachineInstr::FrameDestroy, Scratch);
  // An immediate stack adjustment can hide the return-address load latency.
  // Large adjustments use r0 as scratch, so keep the link restored first.
  if (RestoreLink) {
    auto AfterRestore = std::next(MachineBasicBlock::iterator(RestoreLink));
    if (llvm::none_of(make_range(AfterRestore, I), [&](const MachineInstr &MI) {
          return MI.modifiesRegister(RISCC::R0, STI.getRegisterInfo());
        }))
      MBB.splice(I, &MBB, RestoreLink->getIterator());
  }
}

bool RISCCFrameLowering::assignCalleeSavedSpillSlots(
    MachineFunction &MF, const TargetRegisterInfo *TRI,
    std::vector<CalleeSavedInfo> &CSI) const {
  if (STI.isNano())
    return false;

  MachineFrameInfo &MFI = MF.getFrameInfo();
  auto *FuncInfo = MF.getInfo<RISCCMachineFunctionInfo>();

  bool Selected = llvm::is_contained(JalzStack, MF.getName());
  if ((Selected || isRISCCJalzSurvey()) && canUseJalzFrame(MF, CSI)) {
    if (isRISCCJalzSurvey()) {
      bool Stacked = FuncInfo->getLRSpillFI() >= 0 && !FuncInfo->getLRSaveReg() &&
                     llvm::none_of(CSI, [&](const CalleeSavedInfo &CS) {
                       return FuncInfo->getCalleeSavedSReg(CS.getReg());
                     });
      errs() << (Twine("RISCC-STACK ") + MF.getName() +
                 (Stacked ? " stacked\n" : " cached\n")).str();
    }
    if (Selected) {
      // PEI allocates callee saves in frame-index order below incoming SP.
      // Put the link first, followed by R4, R5 and R6, even for cached saves.
      FuncInfo->setJalzFrame();
      if (FuncInfo->getLRSpillFI() < 0)
        FuncInfo->setLRSpillFI(MFI.CreateStackObject(
            STI.getSlotSize(), STI.getStackAlignment(), false));
      MFI.setIsCalleeSavedObjectIndex(FuncInfo->getLRSpillFI(), true);
    }
  }

  for (CalleeSavedInfo &Info : CSI) {
    if (Info.getReg() == RISCC::R4 || Info.getReg() == RISCC::R5 ||
        Info.getReg() == RISCC::R6) {
      MCRegister SReg = FuncInfo->getCalleeSavedSReg(Info.getReg());
      if (SReg) {
        Info.setDstReg(SReg);
        continue;
      }
    }

    const TargetRegisterClass *RC = RISCC::SREGRegClass.contains(Info.getReg())
                                        ? STI.getSRegClass()
                                        : STI.getGPRClass();
    Align Alignment = std::min(TRI->getSpillAlign(*RC), getStackAlign());
    int FI = MFI.CreateStackObject(TRI->getSpillSize(*RC), Alignment, true);
    MFI.setIsCalleeSavedObjectIndex(FI, true);
    Info.setFrameIdx(FI);
  }
  return true;
}

bool RISCCFrameLowering::spillCalleeSavedRegisters(
    MachineBasicBlock &MBB, MachineBasicBlock::iterator,
    ArrayRef<CalleeSavedInfo> CSI, const TargetRegisterInfo *) const {
  if (!MBB.getParent()->getInfo<RISCCMachineFunctionInfo>()->hasJalzFrame())
    return false;
  for (const auto &CS : CSI)
    if (!MBB.isLiveIn(CS.getReg()))
      MBB.addLiveIn(CS.getReg());
  return true;
}

bool RISCCFrameLowering::restoreCalleeSavedRegisters(
    MachineBasicBlock &MBB, MachineBasicBlock::iterator I,
    MutableArrayRef<CalleeSavedInfo> CSI, const TargetRegisterInfo *TRI) const {
  if (!MBB.getParent()->getInfo<RISCCMachineFunctionInfo>()->hasJalzFrame())
    restoreInline(MBB, I, CSI, TRI);
  return true;
}

void RISCCFrameLowering::restoreInline(
    MachineBasicBlock &MBB, MachineBasicBlock::iterator I,
    ArrayRef<CalleeSavedInfo> CSI, const TargetRegisterInfo *TRI) const {
  const auto *TII = STI.getInstrInfo();
  for (const CalleeSavedInfo &Info : reverse(CSI))
    restoreCalleeSavedRegister(MBB, I, Info, TII, TRI);

  // RETS has no explicit GPR operands. Keep the restored ABI state live until
  // the return so post-RA COPY expansion cannot discard the restores.
  for (auto Term = I, End = MBB.end(); Term != End; ++Term) {
    if (!Term->isReturn())
      continue;
    for (const CalleeSavedInfo &Info : CSI)
      Term->addOperand(MachineOperand::CreateReg(Info.getReg(), false, true));
  }
}

MachineBasicBlock::iterator RISCCFrameLowering::eliminateCallFramePseudoInstr(
    MachineFunction &, MachineBasicBlock &MBB,
    MachineBasicBlock::iterator I) const {
  // The reserved call frame keeps SP fixed even when custom expansion puts
  // call setup and teardown in different blocks.
  return MBB.erase(I);
}

static bool needsFrameScavengerSlot(const MachineFunction &MF) {
  const MachineFrameInfo &MFI = MF.getFrameInfo();
  // Address pseudos materialize into their own destination. Only other
  // frame-index users can need a scavenged GPR. Callee-save accesses have
  // already been inserted; the target's LR save is emitted later.
  bool HasFrameAccess =
      MF.getInfo<RISCCMachineFunctionInfo>()->getLRSpillFI() >= 0;
  if (!HasFrameAccess) {
    for (const MachineBasicBlock &MBB : MF) {
      for (const MachineInstr &MI : MBB) {
        if (MI.isDebugInstr() || MI.getOpcode() == RISCC::FRAMEADDR ||
            MI.getOpcode() == RISCC::FRAMEADDR32)
          continue;
        HasFrameAccess |= llvm::any_of(
            MI.operands(), [](const MachineOperand &MO) { return MO.isFI(); });
      }
    }
    // Keep the conservative frame reservation for control flow: prologues,
    // multiple epilogues and literal placement can all lengthen its branches.
    if (!HasFrameAccess && MF.size() == 1 &&
        llvm::none_of(MF.front(),
                      [](const MachineInstr &MI) { return MI.isBranch(); }))
      return false;
  }
  // The signed seven-bit displacement is scaled by the native word size.
  int64_t Limit = 64 * MF.getSubtarget<RISCCSubtarget>().getSlotSize();
  int64_t FrameSize = MFI.estimateStackSize(MF);
  if (FrameSize >= Limit)
    return true;
  // Stack arguments need a temporary only when their final offsets can fall
  // outside the direct addressing range. A nearby argument needs no frame.
  for (int FI = MFI.getObjectIndexBegin(); FI < 0; ++FI) {
    if (MFI.isDeadObjectIndex(FI))
      continue;
    int64_t Offset = MFI.getObjectOffset(FI);
    int64_t End = Offset + FrameSize + MFI.getObjectSize(FI) - 1;
    if (Offset < -Limit || End >= Limit)
      return true;
  }
  return false;
}

void RISCCFrameLowering::processFunctionBeforeFrameFinalized(
    MachineFunction &MF, RegScavenger *RS) const {
  if (MF.getFrameInfo().getMaxAlign() > getStackAlign())
    report_fatal_error("RISC-C does not support stack realignment");
  auto *FuncInfo = MF.getInfo<RISCCMachineFunctionInfo>();
  bool ClobbersLink =
      !STI.isNano() &&
      FuncInfo->getEntryLinkIsLive().value_or(
          !MF.getRegInfo().use_nodbg_empty(FuncInfo->getReturnAddressReg())) &&
      llvm::any_of(MF, [&](const MachineBasicBlock &MBB) {
        return llvm::any_of(MBB, [&](const MachineInstr &MI) {
          return MI.isCall() && !MI.isReturn() &&
                 MI.modifiesRegister(FuncInfo->getReturnAddressReg(),
                                     STI.getRegisterInfo());
        });
      });
  if (ClobbersLink && !FuncInfo->getLRSaveReg() &&
      FuncInfo->getLRSpillFI() < 0) {
    int FI = MF.getFrameInfo().CreateStackObject(
        STI.getSlotSize(), STI.getStackAlignment(), false);
    FuncInfo->setLRSpillFI(FI);
  }
  // RC16 reserves 14 bytes for frame setup/teardown in this estimate.
  int64_t EstimatedSize = MF.estimateFunctionSizeInBytes() + 14;
  if (!STI.isRC32())
    for (const MachineBasicBlock &MBB : MF)
      for (const MachineInstr &MI : MBB)
        if (MI.getOpcode() == RISCC::FRAMEADDR)
          // The descriptor covers MOV/ADDI; a large address takes LDI16/ADD.
          EstimatedSize += 2;
  if (STI.isRC32()) {
    // Allow SP adjustment and two LR instructions at entry and each return.
    // Medium frames need two immediate adds. Large stack accesses are
    // covered separately by needsFrameScavengerSlot.
    unsigned FrameOverhead =
        MF.getFrameInfo().estimateStackSize(MF) > 127 ? 8 : 6;
    EstimatedSize = FrameOverhead;
    const RISCCInstrInfo &TII = *STI.getInstrInfo();
    for (const MachineBasicBlock &MBB : MF) {
      // Pool insertion may change the padding before an aligned block.
      EstimatedSize += std::max(MBB.getAlignment(), Align(2)).value() - 2;
      for (const MachineInstr &MI : MBB) {
        EstimatedSize += TII.getInstSizeInBytes(MI);
        if (MI.isReturn())
          EstimatedSize += FrameOverhead;
        // Each use may need its own word, two alignment bytes, and a skip.
        switch (MI.getOpcode()) {
        default:
          break;
        case RISCC::LDPC:
        case RISCC::LDPC_BRANCH:
        case RISCC::CALL32_LITERAL:
        case RISCC::TAIL32_LITERAL:
        case RISCC::LINK_S7_CALL32_LITERAL:
        case RISCC::LINK_S7_TAIL32_LITERAL:
        case RISCC::FRAMEADDR32:
          // A large frame address introduces an LDPC during FI elimination.
          // Count its potential pool as well, before deciding whether branch
          // relaxation needs an emergency spill slot.
          EstimatedSize += 8;
          break;
        case RISCC::SEXT16_RC32:
          // Expanded after frame finalization into two literal loads.
          EstimatedSize += 16;
          break;
        }
      }
    }
  }
  // Below this bound every short branch fits without relaxation.
  bool NeedsBranchSpill =
      (!STI.hasLongJall() || STI.isRC32()) && EstimatedSize >= 254;
  // Section splitting happens after frame finalization. Even a small function
  // can then need an indirect transfer between sections.
  if (STI.isRC32()) {
    const TargetMachine &TM = MF.getTarget();
    NeedsBranchSpill |= TM.getBBSectionsType() != BasicBlockSection::None ||
                        TM.Options.EnableMachineFunctionSplitter ||
                        getCGPassBuilderOption().EnableMachineFunctionSplitter;
  }
  // Reserve a scavenger slot only for large frame offsets or long branches.
  if (RS && (needsFrameScavengerSlot(MF) || NeedsBranchSpill)) {
    int FI = MF.getFrameInfo().CreateSpillStackObject(STI.getSlotSize(),
                                                      STI.getStackAlignment());
    RS->addScavengingFrameIndex(FI);
    MF.getInfo<RISCCMachineFunctionInfo>()->setBranchRelaxationSpillFI(FI);
  }
}
