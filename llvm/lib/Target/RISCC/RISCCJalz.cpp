//===-- RISCCJalz.cpp - Survey private calls for zero-page placement ------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "RISCC.h"
#include "RISCCCallPolicy.h"
#include "RISCCInstrInfo.h"
#include "RISCCSubtarget.h"
#include "llvm/CodeGen/MachineBlockFrequencyInfo.h"
#include "llvm/CodeGen/MachineBranchProbabilityInfo.h"
#include "llvm/CodeGen/MachineDominators.h"
#include "llvm/CodeGen/MachineLoopInfo.h"
#include "llvm/Support/CommandLine.h"

using namespace llvm;

static cl::opt<bool> Survey("riscc-jalz-survey", cl::Hidden);
bool llvm::isRISCCJalzSurvey() { return Survey; }

void llvm::surveyRISCCJalzCalls(MachineFunction &MF) {
  const auto &ST = MF.getSubtarget<RISCCSubtarget>();
  const Function &Caller = MF.getFunction();
  if (!Survey || MF.empty() ||
      (!Caller.hasOptSize() && ST.hasLongJall()))
    return;

  // A shared frame costs three transfers per activation, not per iteration.
  // Estimate work per activation only for loop-exposed -Os frame decisions.
  if (Caller.hasOptSize() && !Caller.hasMinSize() && !ST.isNano()) {
    MachineDominatorTree DT(MF);
    MachineLoopInfo Loops(DT);
    MachineBranchProbabilityInfo BPI;
    MachineBlockFrequencyInfo Freq(MF, BPI, Loops);
    double Work = 0;
    for (auto &BB : MF)
      Work += Freq.getBlockFreqRelativeToEntryBlock(&BB) *
              llvm::count_if(BB, [](const MachineInstr &MI) {
                return !MI.isMetaInstruction();
              });
    errs() << (Twine("RISCC-WORK ") + MF.getName() + " " +
               Twine(unsigned(std::min(Work, 65535.0))) + "\n").str();
  }

  // Count actual private calls, not IR uses. Public S3 calls, tails and
  // address-taken references cannot become S7 calls by moving the target.
  for (const auto &BB : MF) {
    for (const auto &MI : BB) {
      switch (MI.getOpcode()) {
      case RISCC::LINK_S7_CALL16:
      case RISCC::LINK_S7_CALL_MIN:
      case RISCC::LINK_S7_CALL32_LITERAL:
      case RISCC::CALL_NANO:
        break;
      default:
        continue;
      }
      const auto &Op = MI.getOperand(0);
      if (!Op.isGlobal() || Op.getOffset() || Op.getTargetFlags() || MI.isBundled())
        continue;
      const auto *F = dyn_cast<Function>(Op.getGlobal());
      if (!F || !F->hasLocalLinkage() || F->hasSection() || F->hasComdat() ||
          F->hasFnAttribute("interrupt") || F->hasFnAttribute(Attribute::Naked))
        continue;
      errs() << (Twine("RISCC-JALZ ") + MF.getName() + " " + F->getName() +
                 "\n").str();
    }
  }
}
