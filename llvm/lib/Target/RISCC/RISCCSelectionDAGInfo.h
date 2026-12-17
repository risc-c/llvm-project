//===-- RISCCSelectionDAGInfo.h - RISC-C memory intrinsics ------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIB_TARGET_RISCC_RISCCSELECTIONDAGINFO_H
#define LLVM_LIB_TARGET_RISCC_RISCCSELECTIONDAGINFO_H

#include "llvm/CodeGen/SelectionDAGTargetInfo.h"

namespace llvm {
class RISCCSelectionDAGInfo final : public SelectionDAGTargetInfo {
public:
  SDValue EmitTargetCodeForMemset(
      SelectionDAG &DAG, const SDLoc &DL, SDValue Chain, SDValue Dst,
      SDValue Src, SDValue Size, Align Alignment, bool IsVolatile,
      bool AlwaysInline, MachinePointerInfo DstInfo) const override;

  SDValue EmitTargetCodeForMemcpy(
      SelectionDAG &DAG, const SDLoc &DL, SDValue Chain, SDValue Dst,
      SDValue Src, SDValue Size, Align DstAlign, Align SrcAlign, bool IsVolatile,
      bool AlwaysInline, MachinePointerInfo DstInfo,
      MachinePointerInfo SrcInfo) const override;
};
} // namespace llvm

#endif
