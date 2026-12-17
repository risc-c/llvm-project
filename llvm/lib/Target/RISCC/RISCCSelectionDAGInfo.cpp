//===-- RISCCSelectionDAGInfo.cpp - RISC-C memory intrinsics --------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "RISCCSelectionDAGInfo.h"
#include "RISCCSubtarget.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/CodeGen/MachineFrameInfo.h"
#include "llvm/CodeGen/SelectionDAG.h"

using namespace llvm;

// The generic size budget counts stores, even when they share one constant.
// Bound expansion by the number of aligned stores, not the byte count.
static unsigned smallFillSize(SDValue Dst, SDValue Size, Align Alignment,
                              bool IsVolatile) {
  auto *N = dyn_cast<ConstantSDNode>(Size);
  unsigned Width =
      Alignment >= Align(4) && Dst.getValueType() == MVT::i32 ? 4 : 2;
  if (IsVolatile || Alignment < Align(2) || !N ||
      N->getAPIntValue().ugt(8 * Width))
    return 0;
  unsigned Bytes = N->getZExtValue();
  return Bytes % 2 == 0 ? Bytes : 0;
}

static SDValue emitFill(SelectionDAG &DAG, const SDLoc &DL, SDValue Chain,
                        SDValue Dst, MachinePointerInfo DstInfo,
                        Align Alignment, unsigned Bytes, uint8_t Byte) {
  MachineFunction &MF = DAG.getMachineFunction();
  const auto &ST = MF.getSubtarget<RISCCSubtarget>();
  bool UseWords = ST.isRC32() && Alignment >= Align(4);
  unsigned Phase = 0;
  // An interior pointer into a local array can be halfword aligned even
  // though the following halfword starts a native word. Align the object,
  // not the interior pointer, and peel the first halfword when necessary.
  if (ST.isRC32() && !UseWords && Dst.isAnyAdd() &&
      isa<ConstantSDNode>(Dst.getOperand(1))) {
    auto *FI = dyn_cast<FrameIndexSDNode>(Dst.getOperand(0));
    MachineFrameInfo &MFI = MF.getFrameInfo();
    int64_t Offset = Dst.getConstantOperandAPInt(1).getSExtValue();
    if (FI && !MFI.isFixedObjectIndex(FI->getIndex()) && Offset % 2 == 0) {
      if (MFI.getObjectAlign(FI->getIndex()) < Align(4))
        MFI.setObjectAlignment(FI->getIndex(), Align(4));
      // MMO alignment is relative to the base of its pointer info. Keep
      // the full frame offset so the peeled word stores stay aligned.
      DstInfo = MachinePointerInfo::getFixedStack(MF, FI->getIndex(), Offset);
      Phase = Offset & 3;
      UseWords = true;
    }
  }

  SmallVector<SDValue, 8> Stores;
  for (unsigned I = 0; I < Bytes;) {
    bool Word = UseWords && (Phase + I) % 4 == 0 && Bytes - I >= 4;
    unsigned Width = Word ? 4 : 2;
    SDValue Value = DAG.getConstant(APInt::getSplat(Width * 8, APInt(8, Byte)),
                                    DL, Word ? MVT::i32 : MVT::i16);
    SDValue Ptr = DAG.getObjectPtrOffset(DL, Dst, TypeSize::getFixed(I));
    Stores.push_back(DAG.getStore(Chain, DL, Value, Ptr,
                                  DstInfo.getWithOffset(I), Align(Width)));
    I += Width;
  }
  return DAG.getNode(ISD::TokenFactor, DL, MVT::Other, Stores);
}

SDValue RISCCSelectionDAGInfo::EmitTargetCodeForMemset(
    SelectionDAG &DAG, const SDLoc &DL, SDValue Chain, SDValue Dst, SDValue Src,
    SDValue Size, Align Alignment, bool IsVolatile, bool AlwaysInline,
    MachinePointerInfo DstInfo) const {
  unsigned Bytes = smallFillSize(Dst, Size, Alignment, IsVolatile);
  auto *C = dyn_cast<ConstantSDNode>(Src);
  if (!Bytes || !C)
    return SDValue();
  return emitFill(DAG, DL, Chain, Dst, DstInfo, Alignment, Bytes,
                  C->getZExtValue());
}

SDValue RISCCSelectionDAGInfo::EmitTargetCodeForMemcpy(
    SelectionDAG &DAG, const SDLoc &DL, SDValue Chain, SDValue Dst, SDValue Src,
    SDValue Size, Align DstAlign, Align SrcAlign, bool IsVolatile,
    bool AlwaysInline, MachinePointerInfo DstInfo,
    MachinePointerInfo SrcInfo) const {
  unsigned Bytes = smallFillSize(Dst, Size, DstAlign, IsVolatile);
  auto *G = dyn_cast<GlobalAddressSDNode>(Src);
  ConstantDataArraySlice Slice;
  if (!Bytes || !G || G->getOffset() < 0 ||
      !getConstantDataArrayInfo(G->getGlobal(), Slice, 8, G->getOffset()) ||
      Slice.Length < Bytes)
    return SDValue();
  for (unsigned I = 1; I < Bytes; ++I)
    if (Slice[I] != Slice[0])
      return SDValue();
  return emitFill(DAG, DL, Chain, Dst, DstInfo, DstAlign, Bytes, Slice[0]);
}
