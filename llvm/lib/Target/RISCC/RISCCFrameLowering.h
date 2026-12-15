//===-- RISCCFrameLowering.h - RISCC Frame Lowering -------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIB_TARGET_RISCC_RISCCFRAMELOWERING_H
#define LLVM_LIB_TARGET_RISCC_RISCCFRAMELOWERING_H

#include "llvm/CodeGen/TargetFrameLowering.h"

namespace llvm {
class RISCCSubtarget;
class RISCCFrameLowering final : public TargetFrameLowering {
  const RISCCSubtarget &STI;
  void restoreInline(MachineBasicBlock &, MachineBasicBlock::iterator,
                     ArrayRef<CalleeSavedInfo>, const TargetRegisterInfo *) const;
  bool hasFPImpl(const MachineFunction &) const override { return false; }

public:
  explicit RISCCFrameLowering(const RISCCSubtarget &);
  bool enableCalleeSaveSkip(const MachineFunction &MF) const override;
  bool enableShrinkWrapping(const MachineFunction &MF) const override;
  bool canUseAsPrologue(const MachineBasicBlock &MBB) const override;
  bool canUseAsEpilogue(const MachineBasicBlock &MBB) const override;
  void emitPrologue(MachineFunction &, MachineBasicBlock &) const override;
  void emitEpilogue(MachineFunction &, MachineBasicBlock &) const override;
  bool
  assignCalleeSavedSpillSlots(MachineFunction &, const TargetRegisterInfo *,
                              std::vector<CalleeSavedInfo> &) const override;
  bool spillCalleeSavedRegisters(MachineBasicBlock &,
                                 MachineBasicBlock::iterator,
                                 ArrayRef<CalleeSavedInfo>,
                                 const TargetRegisterInfo *) const override;
  bool restoreCalleeSavedRegisters(MachineBasicBlock &,
                                   MachineBasicBlock::iterator,
                                   MutableArrayRef<CalleeSavedInfo>,
                                   const TargetRegisterInfo *) const override;
  bool hasReservedCallFrame(const MachineFunction &) const override {
    return true;
  }
  MachineBasicBlock::iterator
  eliminateCallFramePseudoInstr(MachineFunction &, MachineBasicBlock &,
                                MachineBasicBlock::iterator) const override;
  void processFunctionBeforeFrameFinalized(MachineFunction &,
                                           RegScavenger *) const override;
};
} // namespace llvm

#endif
