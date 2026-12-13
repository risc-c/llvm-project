//===-- RISCCAffineRecovery.h - Recover nested induction values --*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIB_TARGET_RISCC_RISCCAFFINERECOVERY_H
#define LLVM_LIB_TARGET_RISCC_RISCCAFFINERECOVERY_H

#include "RISCCSubtarget.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/CodeGen/MachineBranchProbabilityInfo.h"
#include "llvm/CodeGen/MachineDominators.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachineLoopInfo.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Target/TargetMachine.h"

namespace llvm {

// Instead of preserving Base across a strided loop just for Base + Step,
// use End + (Step - Count * Stride). The invariant correction can live in an
// S-register and feed ADDS directly, unlike a fresh save on each outer trip.
static bool recoverRISCCAffineBases(MachineFunction &MF) {
  const auto &STI = MF.getSubtarget<RISCCSubtarget>();
  auto &MRI = MF.getRegInfo();
  if (!MRI.isSSA() || !STI.hasAdds() || !STI.hasMul() ||
      MF.getFunction().hasOptSize() ||
      MF.getTarget().getOptLevel() != CodeGenOptLevel::Aggressive)
    return false;

  const auto &TII = *STI.getInstrInfo();
  const unsigned Add = TII.getNativeOpcode(RISCC::ADD);
  const unsigned AddI = TII.getNativeOpcode(RISCC::ADDI);
  auto Reg = [&](const MachineOperand &MO) -> Register {
    if (!MO.isReg() || !MO.getReg().isVirtual() || MO.getSubReg() ||
        MO.isUndef() || MRI.getRegClass(MO.getReg()) != STI.getGPRClass())
      return Register();
    return MO.getReg();
  };
  auto Incoming = [&](MachineInstr &Phi, MachineBasicBlock *From) -> Register {
    if (Phi.isPHI() && Phi.getNumOperands() == 5)
      for (unsigned I : {1u, 3u})
        if (Phi.getOperand(I + 1).getMBB() == From)
          return Reg(Phi.getOperand(I));
    return Register();
  };
  auto Def = [&](Register R) { return R ? MRI.getVRegDef(R) : nullptr; };
  MachineDominatorTree MDT(MF);
  MachineLoopInfo MLI(MDT);
  bool Changed = false;
  for (MachineLoop *L : MLI.getLoopsInPreorder()) {
    auto *Outer = L->getParentLoop();
    auto *Body = L->getHeader();
    auto *Entry = L->getLoopPreheader();
    auto *Exit = L->getExitBlock();
    // Require a dedicated exit and enough expected reuse to pay for MUL,
    // immediate materialization, subtraction and a possible register transfer.
    if (!Outer || L->getNumBlocks() != 1 || Entry != Outer->getHeader() ||
        !Exit || Exit->pred_size() != 1 || Exit != Outer->getLoopLatch() ||
        MachineBranchProbabilityInfo().getEdgeProbability(Exit, Entry) <
            BranchProbability(7, 8))
      continue;

    // Follow the reaching r0 definition, not instruction adjacency. With a
    // unit decrement and a nonzero backedge the iteration count is Count
    // modulo 2^XLEN, even if Count starts at zero and the counter wraps.
    auto Br = Body->getFirstTerminator();
    if (Br == Body->end() || Br->getOpcode() != RISCC::BNEZ ||
        Br->getOperand(0).getMBB() != Body ||
        !Br->readsRegister(RISCC::R0, STI.getRegisterInfo()))
      continue;
    auto Prefix = llvm::reverse(make_range(Body->begin(), Br));
    auto Copy = llvm::find_if(Prefix, [&](const MachineInstr &MI) {
      return MI.modifiesRegister(RISCC::R0, STI.getRegisterInfo());
    });
    if (Copy == Prefix.end() || !Copy->isFullCopy() ||
        Copy->getNumOperands() != 2 || Copy->getOperand(0).getReg() != RISCC::R0)
      continue;
    Register Next = Reg(Copy->getOperand(1));
    auto *Dec = Def(Next);
    if (!Dec || Dec->getParent() != Body || Dec->getOpcode() != AddI ||
        !Dec->getOperand(2).isImm() || Dec->getOperand(2).getTargetFlags() ||
        Dec->getOperand(2).getImm() != -1)
      continue;
    auto *Counter = Def(Reg(Dec->getOperand(1)));
    if (!Counter || Counter->getParent() != Body ||
        Incoming(*Counter, Body) != Next)
      continue;
    Register Count = Incoming(*Counter, Entry);
    if (!Def(Count) || Def(Count)->isImplicitDef() || Def(Count)->isTerminator())
      continue;

    for (MachineInstr &Phi : Body->phis()) {
      Register Base = Incoming(Phi, Entry), End = Incoming(Phi, Body);
      auto *Start = Def(Base), *Advance = Def(End);
      if (!Start || Start->getParent() != Entry || !Start->isPHI() ||
          !hasNItems(MRI.use_nodbg_operands(Base), 2) || !Advance ||
          Advance->getParent() != Body || Advance->getOpcode() != Add ||
          Advance->getFlags())
        continue;
      Register IV = Reg(Phi.getOperand(0));
      Register A = Reg(Advance->getOperand(1)), B = Reg(Advance->getOperand(2));
      Register Stride = A == IV ? B : B == IV ? A : Register();
      if (!IV || !Def(Stride) || Def(Stride)->isImplicitDef() ||
          Def(Stride)->isTerminator())
        continue;
      auto *Update = Def(Incoming(*Start, Exit));
      if (!Update || Update->getParent() != Exit ||
          Update->getOpcode() != AddI || Update->getNumOperands() != 3 ||
          Update->isBundled() || Reg(Update->getOperand(1)) != Base)
        continue;
      auto &Step = Update->getOperand(2);
      if (!Step.isImm() || Step.getTargetFlags() || !isUInt<8>(Step.getImm()))
        continue;

      MachineBasicBlock *Setup = nullptr;
      for (auto *Nest = Outer; Nest; Nest = Nest->getParentLoop()) {
        auto *Pre = Nest->getLoopPreheader();
        if (!Pre || !MDT.dominates(Def(Count)->getParent(), Pre) ||
            !MDT.dominates(Def(Stride)->getParent(), Pre))
          break;
        Setup = Pre;
        // Don't extend the correction across unrelated paths in an ancestor.
        if (Nest->getParentLoop() && Pre != Nest->getParentLoop()->getHeader())
          break;
      }
      if (!Setup)
        continue;

      auto Emit = [&](unsigned Opc) {
        return BuildMI(*Setup, Setup->getFirstTerminator(), DebugLoc(),
                       TII.get(TII.getNativeOpcode(Opc)),
                       MRI.createVirtualRegister(STI.getGPRClass()));
      };
      Register Span = Emit(RISCC::MUL).addReg(Count).addReg(Stride).getReg(0);
      Register Inc = Emit(RISCC::LDI).addImm(Step.getImm()).getReg(0);
      Register Bias = Emit(RISCC::SUB).addReg(Inc).addReg(Span).getReg(0);
      // Do not transfer no-wrap flags to the reassociated addition.
      BuildMI(*Exit, *Update, Update->getDebugLoc(), TII.get(Add),
              Update->getOperand(0).getReg())
          .addReg(End)
          .addReg(Bias);
      Update->eraseFromParent();
      for (Register R : {Count, Stride, End})
        MRI.clearKillFlags(R);
      Changed = true;
    }
  }
  return Changed;
}

} // namespace llvm
#endif
