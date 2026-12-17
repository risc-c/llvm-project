//===-- RISCCISelLowering.cpp - RISCC DAG Lowering ------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "RISCCISelLowering.h"
#include "MCTargetDesc/RISCCMCTargetDesc.h"
#include "RISCCConstantPoolValue.h"
#include "RISCCInstrInfo.h"
#include "RISCCMachineFunctionInfo.h"
#include "RISCCSubtarget.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/Twine.h"
#include "llvm/CodeGen/CallingConvLower.h"
#include "llvm/CodeGen/MachineFrameInfo.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/KnownBits.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Target/TargetMachine.h"
#include <climits>

using namespace llvm;

static cl::opt<bool> MinSizeReciprocal(
    "riscc-minsize-reciprocal", cl::Hidden, cl::init(true),
    cl::desc("Use MULHU for minsize constant div/rem without a divider"));

static SDValue loadRC32Literal(SDValue Address, const SDLoc &DL,
                               SelectionDAG &DAG) {
  return DAG.getLoad(
      MVT::i32, DL, DAG.getEntryNode(), Address,
      MachinePointerInfo::getConstantPool(DAG.getMachineFunction()));
}

#define GET_CALLING_CONV_IMPL
#include "RISCCGenCallingConv.inc"

//===----------------------------------------------------------------------===//
// Target operation legalization
//===----------------------------------------------------------------------===//

RISCCTargetLowering::RISCCTargetLowering(const TargetMachine &TM,
                                         const RISCCSubtarget &STI)
    : TargetLowering(TM, STI), STI(STI) {
  MVT XLenVT = STI.getXLenVT();
  addRegisterClass(XLenVT, STI.getGPRClass());
  computeRegisterProperties(STI.getRegisterInfo());
  setStackPointerRegisterToSaveRestore(STI.getStackPointer());
  setBooleanContents(ZeroOrOneBooleanContent);
  setMinFunctionAlignment(Align(2));
  setPrefFunctionAlignment(Align(2));
  setMaxAtomicSizeInBitsSupported(0);
  setMinimumJumpTableEntries(UINT_MAX);

  // A short inline copy avoids a call and a byte loop. Keep the smaller
  // size-optimization budgets, and Nano's defaults, unchanged.
  if (!STI.isNano()) {
    MaxGluedStoresPerMemcpy = 2;
    MaxStoresPerMemcpy = 16;
    MaxStoresPerMemset = 16;
  }

  for (unsigned Op : {ISD::ADD, ISD::SUB, ISD::AND, ISD::OR, ISD::XOR})
    setOperationAction(Op, XLenVT, Legal);
  setOperationAction(ISD::MUL, XLenVT, STI.hasMul() ? Legal : LibCall);
  for (unsigned Op : {ISD::SHL, ISD::SRL, ISD::SRA})
    setOperationAction(Op, XLenVT, Custom);
  for (unsigned Op :
       {ISD::BSWAP, ISD::CTLZ, ISD::CTTZ, ISD::CTPOP, ISD::SHL_PARTS,
        ISD::SRL_PARTS, ISD::SRA_PARTS, ISD::MULHS})
    setOperationAction(Op, XLenVT, Expand);
  setOperationAction(ISD::UMUL_LOHI, XLenVT, STI.hasMul() ? Custom : Expand);
  setOperationAction(ISD::SMUL_LOHI, XLenVT, STI.hasMul() ? Custom : Expand);
  setOperationAction(ISD::MULHU, XLenVT, STI.hasMulhu() ? Custom : Expand);
  setOperationAction(ISD::SIGN_EXTEND_INREG, XLenVT,
                     STI.isNano() || STI.isRC32() ? Custom : Expand);
  setOperationAction(ISD::SIGN_EXTEND_INREG, MVT::i1, Expand);
  for (unsigned Op : {ISD::SDIV, ISD::SREM})
    setOperationAction(Op, XLenVT, LibCall);
  for (unsigned Op : {ISD::UDIV, ISD::UREM})
    setOperationAction(Op, XLenVT, STI.hasDivu() ? Custom : LibCall);
  setOperationAction(ISD::SDIVREM, XLenVT, Custom);
  setOperationAction(ISD::UDIVREM, XLenVT, Custom);

  for (unsigned Op : {ISD::SHL, ISD::SRL, ISD::SRA, ISD::SDIV, ISD::UDIV,
                      ISD::SREM, ISD::UREM})
    setOperationAction(Op, MVT::i64, LibCall);
  setOperationAction(ISD::MUL, MVT::i64,
                     STI.isRC32() ? (STI.hasMulhu() ? Expand : Custom)
                                  : LibCall);
  setOperationAction(ISD::SDIVREM, MVT::i64, Expand);
  setOperationAction(ISD::UDIVREM, MVT::i64, Expand);

  for (unsigned Op :
       {ISD::GlobalAddress, ISD::GlobalTLSAddress, ISD::ExternalSymbol,
        ISD::BlockAddress, ISD::ADDRSPACECAST, ISD::BR_CC, ISD::SETCC,
        ISD::SELECT_CC, ISD::DYNAMIC_STACKALLOC})
    setOperationAction(Op, XLenVT, Custom);
  setOperationAction(ISD::SELECT, XLenVT, Expand);
  setOperationAction(ISD::JumpTable, XLenVT, Expand);
  for (unsigned Op : {ISD::BRCOND, ISD::BR_JT, ISD::STACKSAVE,
                      ISD::STACKRESTORE, ISD::VAEND, ISD::VAARG, ISD::VACOPY})
    setOperationAction(Op, MVT::Other, Expand);
  setOperationAction(ISD::VASTART, MVT::Other, Custom);

  // Booleans occupy a byte in memory. Promote their extending loads before
  // instruction selection, including loads introduced by global shrinking.
  for (unsigned Op : {ISD::EXTLOAD, ISD::ZEXTLOAD, ISD::SEXTLOAD})
    setLoadExtAction(Op, XLenVT, MVT::i1, Promote);
  setLoadExtAction(ISD::EXTLOAD, XLenVT, MVT::i8, Legal);
  setLoadExtAction(ISD::ZEXTLOAD, XLenVT, MVT::i8, Legal);
  setLoadExtAction(ISD::SEXTLOAD, XLenVT, MVT::i8,
                   STI.isNano() ? Expand : Legal);
  setTruncStoreAction(XLenVT, MVT::i8, Legal);

  // Use the compact native funnel instructions for rotates and wide shifts.
  for (unsigned Op : {ISD::FSHL, ISD::FSHR, ISD::ROTL, ISD::ROTR})
    setOperationAction(Op, XLenVT, STI.isNano() ? Expand : Custom);

  // Keep 32-bit div/rem pairs together for the __{u}divmodsi4 helpers.
  setOperationAction(ISD::SDIVREM, MVT::i32, Custom);
  setOperationAction(ISD::UDIVREM, MVT::i32, Custom);
  setTargetDAGCombine(ISD::ROTL);
  setTargetDAGCombine(ISD::ROTR);
  setTargetDAGCombine(ISD::STORE);
  setTargetDAGCombine(ISD::ADD);
  setTargetDAGCombine(ISD::SREM);
  if (useMinSizeReciprocal())
    setTargetDAGCombine({ISD::SDIV, ISD::UDIV, ISD::UREM});
  setTargetDAGCombine(ISD::MUL);
  setTargetDAGCombine(ISD::AND);
  setTargetDAGCombine(ISD::OR);
  setTargetDAGCombine(ISD::XOR);
  setTargetDAGCombine(ISD::SELECT);
  setTargetDAGCombine(ISD::SUB);

  if (STI.isRC32()) {
    // Wide-shift targets can extend a halfword with four compact shifts,
    // avoiding two literal masks and a scratch register. Keep it intact until
    // isel.
    if (STI.hasWideShift())
      setOperationAction(ISD::SIGN_EXTEND_INREG, MVT::i16, Legal);
    setOperationAction(ISD::Constant, MVT::i32, Legal);
    setOperationAction(ISD::FrameIndex, MVT::i32, Legal);
    for (unsigned Op : {ISD::EXTLOAD, ISD::ZEXTLOAD, ISD::SEXTLOAD})
      setLoadExtAction(Op, MVT::i32, MVT::i16, Legal);
    setTruncStoreAction(MVT::i32, MVT::i16, Legal);
    return;
  }

  // A shared __mulsi3 is smaller than expanding each call site into native
  // partial products.
  setOperationAction(ISD::MUL, MVT::i32, Custom);
  for (unsigned Op : {ISD::SHL, ISD::SRL, ISD::SRA, ISD::SDIV, ISD::UDIV,
                      ISD::SREM, ISD::UREM})
    setOperationAction(Op, MVT::i32, LibCall);
}

MVT RISCCTargetLowering::getScalarShiftAmountTy(const DataLayout &, EVT) const {
  return STI.getXLenVT();
}

MVT::SimpleValueType RISCCTargetLowering::getCmpLibcallReturnType() const {
  return STI.getXLenVT().SimpleTy;
}

bool RISCCTargetLowering::isIntDivCheap(EVT VT, AttributeList Attr) const {
  // A software high product is worthwhile for speed, but expanding it at
  // every constant divide costs more space than the shared division helper.
  return STI.isRC32() && !STI.hasMulhu() && VT == MVT::i32 &&
         (Attr.hasFnAttr(Attribute::OptimizeForSize) ||
          Attr.hasFnAttr(Attribute::MinSize));
}

bool RISCCTargetLowering::decomposeMulByConstant(LLVMContext &, EVT VT,
                                                 SDValue C) const {
  if (STI.isNano() || VT != (STI.isRC32() ? MVT::i64 : MVT::i32))
    return false;
  auto *Constant = dyn_cast<ConstantSDNode>(C);
  if (!Constant)
    return false;
  // One small shift and an add/subtract beat a wide multiply call in both
  // instructions and call-site size. A native-word shift is also cheap:
  // legalization simply moves the low word into the high result word.
  int64_t Value = Constant->getSExtValue();
  APInt WordPower =
      APInt::getOneBitSet(VT.getSizeInBits(), STI.getXLenVT().getSizeInBits());
  APInt Magnitude = Constant->getAPIntValue().abs();
  return Value == 3 || Value == 5 || Value == 7 || Value == -3 || Value == -5 ||
         Value == -7 || Magnitude == WordPower - 1 ||
         Magnitude == WordPower + 1;
}

//===----------------------------------------------------------------------===//
// Custom DAG lowering
//===----------------------------------------------------------------------===//

// Group the zero bits of a constant into native shifts. The binary Horner
// form and a power-of-two-minus-one form both need only one live intermediate.
// A size budget counts the same compact instructions as the speed budget;
// neither requires a literal load or an additional live constant register.
static SDValue expandShiftedConstantMultiply(SDValue Value, int64_t Multiplier,
                                             SelectionDAG &DAG, const SDLoc &DL,
                                             unsigned Limit,
                                             unsigned ShiftWidth) {
  const bool Negative = Multiplier < 0;
  const uint64_t Magnitude = Negative ? -Multiplier : Multiplier;
  const unsigned Trailing = llvm::countr_zero(Magnitude);
  const uint64_t Odd = Magnitude >> Trailing;
  auto ShiftCost = [ShiftWidth](unsigned Bits) {
    return divideCeil(Bits, ShiftWidth);
  };
  unsigned BinaryCost = Negative ? 2 : 0; // zero materialization and SUB
  unsigned Pending = 0;
  for (uint64_t Bit = (uint64_t(1) << Log2_64(Magnitude)) >> 1; Bit;
       Bit >>= 1) {
    ++Pending;
    if (Magnitude & Bit) {
      BinaryCost += ShiftCost(Pending) + 1;
      Pending = 0;
    }
  }
  BinaryCost += ShiftCost(Pending);
  unsigned SubtractCost = UINT_MAX;
  if (Odd > 1 && isPowerOf2_64(Odd + 1))
    SubtractCost = ShiftCost(Log2_64(Odd + 1)) + 1 + ShiftCost(Trailing);
  if (std::min(BinaryCost, SubtractCost) > Limit)
    return {};

  EVT VT = Value.getValueType();
  auto Shift = [&](SDValue V, unsigned Bits) {
    return Bits
               ? DAG.getNode(ISD::SHL, DL, VT, V, DAG.getConstant(Bits, DL, VT))
               : V;
  };
  if (SubtractCost <= BinaryCost) {
    SDValue High = Shift(Value, Log2_64(Odd + 1));
    SDValue Product = DAG.getNode(ISD::SUB, DL, VT, Negative ? Value : High,
                                  Negative ? High : Value);
    return Shift(Product, Trailing);
  }
  SDValue Product = Value;
  Pending = 0;
  for (uint64_t Bit = (uint64_t(1) << Log2_64(Magnitude)) >> 1; Bit;
       Bit >>= 1) {
    ++Pending;
    if (Magnitude & Bit) {
      Product = DAG.getNode(ISD::ADD, DL, VT, Shift(Product, Pending), Value);
      Pending = 0;
    }
  }
  Product = Shift(Product, Pending);
  if (Negative)
    Product =
        DAG.getNode(ISD::SUB, DL, VT, DAG.getConstant(0, DL, VT), Product);
  return Product;
}

static bool matchShiftChain(SDValue Value, unsigned GenericOpcode,
                            unsigned TargetOpcode, unsigned Amount,
                            SDValue &Source) {
  while (Amount) {
    unsigned Opcode = Value.getOpcode();
    if (Opcode == GenericOpcode || Opcode == TargetOpcode) {
      const auto *C = dyn_cast<ConstantSDNode>(Value.getOperand(1));
      if (!C || C->getZExtValue() == 0 || C->getZExtValue() > Amount)
        return false;
      Amount -= C->getZExtValue();
      Value = Value.getOperand(0);
      continue;
    }

    // Min lowers a one-bit left shift to add(x, x).
    if (GenericOpcode == ISD::SHL && Opcode == ISD::ADD &&
        Value.getOperand(0) == Value.getOperand(1)) {
      --Amount;
      Value = Value.getOperand(0);
      continue;
    }
    return false;
  }
  Source = Value;
  return true;
}

// Move a byte/halfword mask through a shift so DAGCombine can narrow the load.
// This also removes the mask's literal load on RC32.
static SDValue combineNarrowableShiftedLoad(SDNode *N, SelectionDAG &DAG) {
  SDValue Shift = N->getOperand(0);
  auto *Mask = dyn_cast<ConstantSDNode>(N->getOperand(1));
  if (!Mask || Shift.getOpcode() != ISD::SHL || !Shift.hasOneUse())
    return {};
  auto *Load = dyn_cast<LoadSDNode>(Shift.getOperand(0));
  auto *Amount = dyn_cast<ConstantSDNode>(Shift.getOperand(1));
  if (!Load || !Load->isSimple() || !Shift.getOperand(0).hasOneUse() ||
      !Amount || Amount->getZExtValue() >= N->getValueType(0).getSizeInBits())
    return {};
  APInt InnerMask = Mask->getAPIntValue().lshr(Amount->getZExtValue());
  if (InnerMask != 0xff && InnerMask != 0xffff)
    return {};

  SDLoc DL(N);
  EVT VT = N->getValueType(0);
  SDValue Narrow = DAG.getNode(ISD::AND, DL, VT, Shift.getOperand(0),
                               DAG.getConstant(InnerMask, DL, VT));
  return DAG.getNode(ISD::SHL, DL, VT, Narrow, Shift.getOperand(1));
}

// A shifted byte mask needs a literal on RC32. Masking the register first
// uses ANDI instead, while keeping the same shift and the same result.
static SDValue combineShiftedByteMask(SDNode *N, SelectionDAG &DAG) {
  SDValue Shift = N->getOperand(0);
  auto *Mask = dyn_cast<ConstantSDNode>(N->getOperand(1));
  if (!Mask || Shift.getOpcode() != ISD::SHL || !Shift.hasOneUse() ||
      isa<LoadSDNode>(Shift.getOperand(0)))
    return {};
  auto *Amount = dyn_cast<ConstantSDNode>(Shift.getOperand(1));
  if (!Amount || Amount->isZero() ||
      Amount->getZExtValue() >= N->getValueType(0).getSizeInBits() ||
      Mask->getAPIntValue().lshr(Amount->getZExtValue()) != 0xff)
    return {};

  SDLoc DL(N);
  EVT VT = N->getValueType(0);
  SDValue Narrow = DAG.getNode(ISD::AND, DL, VT, Shift.getOperand(0),
                               DAG.getConstant(0xff, DL, VT));
  return DAG.getNode(ISD::SHL, DL, VT, Narrow, Shift.getOperand(1));
}

// C - (a == b) becomes (a != b) + (C - 1), so ADDI replaces loading C
// and subtracting. For C == 1 the inverse comparison is the whole result.
static SDValue combineSubOfEquality(SDNode *N, SelectionDAG &DAG) {
  auto *C = dyn_cast<ConstantSDNode>(N->getOperand(0));
  SDValue Compare = N->getOperand(1);
  if (!C || !Compare.hasOneUse())
    return {};
  APInt Immediate = C->getAPIntValue() - 1;
  if (!Immediate.isSignedIntN(8))
    return {};
  SDLoc DL(N);
  EVT VT = N->getValueType(0);
  SDValue Inverse;
  if (Compare.getOpcode() == ISD::SETCC &&
      cast<CondCodeSDNode>(Compare.getOperand(2))->get() == ISD::SETEQ) {
    Inverse = DAG.getSetCC(DL, VT, Compare.getOperand(0), Compare.getOperand(1),
                           ISD::SETNE);
  } else if ((Compare.getOpcode() == RISCCISD::SET_CC ||
              Compare.getOpcode() == RISCCISD::SET_CC_IMM) &&
             Compare.getConstantOperandVal(2) == ISD::SETEQ) {
    Inverse = DAG.getNode(Compare.getOpcode(), DL, VT, Compare.getOperand(0),
                          Compare.getOperand(1),
                          DAG.getTargetConstant(ISD::SETNE, DL, MVT::i16));
  } else {
    return {};
  }
  return DAG.getNode(ISD::ADD, DL, VT, Inverse,
                     DAG.getConstant(Immediate, DL, VT));
}

// Inline aggregate copies expose stores hidden from IR DSE. An overwrite can
// kill one of these through other stores or token factors, provided no chain
// user can observe the old value before the overwrite.
static SDValue removeOverwrittenStore(StoreSDNode *Store,
                                      TargetLowering::DAGCombinerInfo &DCI) {
  if (!Store->isSimple() || Store->isIndexed() || Store->getBasePtr().isUndef())
    return {};
  SmallPtrSet<SDNode *, 32> Visited;
  SmallVector<SDNode *, 32> Pending{Store->getChain().getNode()};
  SmallVector<StoreSDNode *, 4> Candidates;
  while (!Pending.empty() && Visited.size() < 32) {
    SDNode *N = Pending.pop_back_val();
    if (!Visited.insert(N).second)
      continue;
    if (N->getOpcode() == ISD::TokenFactor) {
      for (SDValue Op : N->op_values())
        Pending.push_back(Op.getNode());
    } else if (auto *Old = dyn_cast<StoreSDNode>(N);
               Old && Old->isSimple() && Old->isUnindexed()) {
      if (Old->getBasePtr() == Store->getBasePtr() &&
          Old->getMemoryVT() == Store->getMemoryVT() &&
          Old->getAddressSpace() == Store->getAddressSpace())
        Candidates.push_back(Old);
      Pending.push_back(Old->getChain().getNode());
    }
  }
  for (StoreSDNode *Old : Candidates) {
    SmallPtrSet<SDNode *, 32> Users;
    Pending.clear();
    Pending.push_back(Old);
    bool Closed = true;
    while (!Pending.empty() && Closed) {
      SDNode *N = Pending.pop_back_val();
      if (!Users.insert(N).second)
        continue;
      for (SDNode *User : N->users()) {
        if (User == Store)
          continue;
        auto *Next = dyn_cast<StoreSDNode>(User);
        if (!Visited.contains(User) ||
            (User->getOpcode() != ISD::TokenFactor &&
             !(Next && Next->isSimple() && Next->isUnindexed()))) {
          Closed = false;
          break;
        }
        Pending.push_back(User);
      }
    }
    if (Closed) {
      DCI.CombineTo(Old, Old->getChain());
      return SDValue(Store, 0);
    }
  }
  return {};
}

// Adding a wide constant with an all-ones high word leaves Hi + Carry - 1.
// A nonzero low addend guarantees Sum != Lo, so swapping SLTU's operands
// gives the borrow directly, without an inversion or a high-word decrement.
static SDValue combineCarryDecrement(SDNode *N, SelectionDAG &DAG) {
  SDValue Add = N->getOperand(0);
  if (!isAllOnesConstant(N->getOperand(1)) || Add.getOpcode() != ISD::ADD ||
      !Add.hasOneUse())
    return {};
  for (unsigned I = 0; I != 2; ++I) {
    SDValue Carry = Add.getOperand(I);
    if (Carry.getOpcode() != RISCCISD::SET_CC || !Carry.hasOneUse() ||
        Carry.getConstantOperandVal(2) != ISD::SETULT)
      continue;
    SDValue Sum = Carry.getOperand(0), Lo = Carry.getOperand(1);
    if (Sum.getOpcode() != ISD::ADD || Sum.getOperand(0) != Lo ||
        !isa<ConstantSDNode>(Sum.getOperand(1)) ||
        isNullConstant(Sum.getOperand(1)))
      continue;
    SDLoc DL(N);
    EVT VT = N->getValueType(0);
    SDValue Borrow = DAG.getNode(RISCCISD::SET_CC, DL, VT, Lo, Sum,
                                 Carry.getOperand(2));
    return DAG.getNode(ISD::SUB, DL, VT, Add.getOperand(1 - I), Borrow);
  }
  return {};
}

// Reassociation can separate the two disjoint halves of a rotate under
// ADD, OR or XOR. Recover them before either shift becomes a runtime call.
static SDValue combineReassociatedRotate(SDNode *N, SelectionDAG &DAG) {
  EVT VT = N->getValueType(0);
  unsigned Bits = VT.getSizeInBits();
  auto IsComplement = [&](SDValue A, SDValue B) {
    return A.getOpcode() == ISD::SUB && A.getOperand(1) == B &&
           isa<ConstantSDNode>(A.getOperand(0)) &&
           A.getConstantOperandVal(0) == Bits;
  };
  for (unsigned Outer = 0; Outer != 2; ++Outer) {
    SDValue Sum = N->getOperand(Outer), Other = N->getOperand(1 - Outer);
    if (Sum.getOpcode() != N->getOpcode() || !Sum.hasOneUse())
      continue;
    for (unsigned Inner = 0; Inner != 2; ++Inner) {
      SDValue Left = Sum.getOperand(Inner), Right = Other;
      if (Left.getOpcode() == ISD::SRL)
        std::swap(Left, Right);
      if (Left.getOpcode() != ISD::SHL || Right.getOpcode() != ISD::SRL ||
          !Left.hasOneUse() || !Right.hasOneUse() ||
          Left.getOperand(0) != Right.getOperand(0))
        continue;
      SDValue Count;
      unsigned Opcode;
      if (IsComplement(Right.getOperand(1), Left.getOperand(1))) {
        Opcode = ISD::ROTL;
        Count = Left.getOperand(1);
      } else if (IsComplement(Left.getOperand(1), Right.getOperand(1))) {
        Opcode = ISD::ROTR;
        Count = Right.getOperand(1);
      } else {
        continue;
      }
      SDLoc DL(N);
      SDValue Rotate = DAG.getNode(Opcode, DL, VT, Left.getOperand(0), Count);
      return DAG.getNode(N->getOpcode(), DL, VT, Sum.getOperand(1 - Inner),
                         Rotate);
    }
  }
  return {};
}

static unsigned rotateSplitCost(unsigned Bits, unsigned Count, unsigned Step) {
  return divideCeil(Count, Step) + divideCeil(Bits - Count, Step) + 1;
}

// A second split rotate needs two shift endpoints and an OR even after
// sharing prefixes. One destructive funnel and a copy save an instruction.
// Two funnels break even, but can shorten long iterative shift chains.
static SDValue combineNearbyRotates(SDNode *N, SelectionDAG &DAG) {
  SDValue Ops[] = {N->getOperand(0), N->getOperand(1)};
  EVT VT = N->getValueType(0);
  unsigned Bits = VT.getSizeInBits();
  unsigned Counts[2], Costs[2];
  for (unsigned I = 0; I != 2; ++I) {
    SDValue R = Ops[I];
    if (!R.hasOneUse())
      return {};
    // InstCombine canonicalizes a half-turn of i16 to a byte swap.
    if (Bits == 16 && R.getOpcode() == ISD::BSWAP) {
      Counts[I] = 8;
      Costs[I] = rotateSplitCost(Bits, 8, 8);
      continue;
    }
    if ((R.getOpcode() != ISD::ROTL && R.getOpcode() != ISD::ROTR) ||
        !isa<ConstantSDNode>(R.getOperand(1)))
      return {};
    unsigned C = R.getConstantOperandVal(1) & (Bits - 1);
    if (!C)
      return {};
    Counts[I] = R.getOpcode() == ISD::ROTL ? C : Bits - C;
    Costs[I] = std::min({C, Bits - C, rotateSplitCost(Bits, C, 8)});
  }
  SDValue X = Ops[0].getOperand(0);
  unsigned Lo = std::min(Counts[0], Counts[1]);
  unsigned Hi = std::max(Counts[0], Counts[1]);
  unsigned Delta = Hi - Lo;
  if (X != Ops[1].getOperand(0) || !Delta || Delta > 2)
    return {};
  if (Delta == 1) {
    if (!DAG.getMachineFunction().getFunction().hasOptSize())
      return {};
  } else {
    // Only trade two steps for splits with multi-instruction shifts on
    // both sides and identical full-byte prefixes in each direction.
    if (Lo <= 8 || Hi >= Bits - 8 || Lo / 8 != Hi / 8 || Lo % 8 == 0)
      return {};
  }
  // Other arithmetic can keep X live, but competing shifts or rotates may
  // already share the endpoints. Don't disrupt their lowering.
  for (SDNode *U : X->users()) {
    if (U == Ops[0].getNode() || U == Ops[1].getNode() ||
        !llvm::is_contained(U->ops(), X))
      continue;
    if (U->getOpcode() != ISD::ADD && U->getOpcode() != ISD::SUB &&
        U->getOpcode() != ISD::AND && U->getOpcode() != ISD::OR &&
        U->getOpcode() != ISD::XOR)
      return {};
  }

  // Prefer an aligned split or a shorter funnel chain. Short rotates already
  // share their funnel steps; a tie lowers as a split for a shared input.
  unsigned Base = Costs[1] < Costs[0] ? 1 : 0;
  unsigned Other = 1 - Base;
  unsigned C = Counts[Other];
  if (std::min(C, Bits - C) < rotateSplitCost(Bits, C, 8))
    return {};

  // Known bits may eliminate a shift or the merge entirely.
  if (!DAG.computeKnownBits(X).isUnknown())
    return {};
  unsigned Funnel = C > Counts[Base] ? RISCCISD::FSL1 : RISCCISD::FSR1;
  SDLoc DL(N);

  Ops[Other] = Ops[Base];
  for (unsigned I = 0; I < Delta; ++I)
    Ops[Other] = DAG.getNode(Funnel, DL, VT, Ops[Other], Ops[Other]);
  return DAG.getNode(N->getOpcode(), DL, VT, Ops[0], Ops[1]);
}

SDValue RISCCTargetLowering::PerformDAGCombine(SDNode *N,
                                               DAGCombinerInfo &DCI) const {
  if (N->getOpcode() == ISD::STORE)
    return removeOverwrittenStore(cast<StoreSDNode>(N), DCI);
  SelectionDAG &DAG = DCI.DAG;
  SDLoc DL(N);
  const MVT VT = STI.getXLenVT();
  const unsigned Bits = VT.getSizeInBits();

  // Generic DAG combining suppresses reciprocal multiplication at minsize.
  // With native MULHU but no divider the alternative is a libcall, possibly
  // pulling an entire software divider and a link save into the image.
  if ((N->getOpcode() == ISD::SDIV || N->getOpcode() == ISD::UDIV ||
       N->getOpcode() == ISD::SREM || N->getOpcode() == ISD::UREM) &&
      N->getValueType(0) == VT && DCI.isBeforeLegalizeOps() &&
      useMinSizeReciprocal() &&
      DAG.getMachineFunction().getFunction().hasMinSize())
    if (SDValue Result = buildConstantDivRem(N, DAG, &DCI))
      return Result;

  if ((N->getOpcode() == ISD::ROTL || N->getOpcode() == ISD::ROTR) &&
      !STI.isNano() && N->getValueType(0) == VT) {
    SDValue Inner = N->getOperand(0), Count = N->getOperand(1);
    if ((Inner.getOpcode() != ISD::ROTL && Inner.getOpcode() != ISD::ROTR) ||
        !Inner.hasOneUse())
      return {};

    auto *InnerC = dyn_cast<ConstantSDNode>(Inner.getOperand(1));
    auto *OuterC = dyn_cast<ConstantSDNode>(Count);
    if (InnerC || OuterC) {
      if (InnerC && OuterC)
        return {};
      // Adjust the variable count in its own direction with one ADDI.
      // Keep short funnels: adjusting a bounded count may also need a mask.
      unsigned K = (InnerC ? InnerC : OuterC)->getZExtValue() & (Bits - 1);
      if (std::min(K, Bits - K) <= 2)
        return {};
      unsigned Op = InnerC ? N->getOpcode() : Inner.getOpcode();
      SDValue Variable = InnerC ? Count : Inner.getOperand(1);
      int Offset = static_cast<int>(K);
      if (Inner.getOpcode() != N->getOpcode())
        Offset = -Offset;
      else if (STI.hasVsh())
        // VSH also needs -Total. Keep its constant positive for LDI
        // instead of loading a negative literal from the RC32 pool.
        Offset -= static_cast<int>(Bits);
      SDValue Total = DAG.getNode(ISD::ADD, DL, VT,
                                  DAG.getZExtOrTrunc(Variable, DL, VT),
                                  DAG.getSignedConstant(Offset, DL, VT));
      return DAG.getNode(Op, DL, VT, Inner.getOperand(0), Total);
    }

    // Both VSH and the rotate helpers use counts modulo XLEN, so wrapping
    // word arithmetic preserves the count. Prefer a left rotate for opposite
    // directions to avoid negating the count for the left-only helper.
    SDValue First = DAG.getZExtOrTrunc(Inner.getOperand(1), DL, VT);
    Count = DAG.getZExtOrTrunc(Count, DL, VT);
    bool Same = Inner.getOpcode() == N->getOpcode();
    if (!Same && N->getOpcode() == ISD::ROTL)
      std::swap(First, Count);
    SDValue Total = DAG.getNode(Same ? ISD::ADD : ISD::SUB, DL, VT, First, Count);
    unsigned Op = Same ? N->getOpcode() : unsigned(ISD::ROTL);
    return DAG.getNode(Op, DL, VT, Inner.getOperand(0), Total);
  }

  if (N->getOpcode() == ISD::SREM && STI.isRC32() && N->getValueType(0) == VT) {
    auto *C = dyn_cast<ConstantSDNode>(N->getOperand(1));
    if (C && (C->getAPIntValue().isPowerOf2() ||
              C->getAPIntValue().isNegatedPowerOf2())) {
      SDValue Pair = DAG.getNode(ISD::SDIVREM, DL, DAG.getVTList(VT, VT),
                                 N->getOperand(0), N->getOperand(1));
      return lowerDivRem(Pair, DAG).getValue(1);
    }
  }

  if (N->getOpcode() == ISD::ADD && N->getValueType(0) == VT)
    if (SDValue Result = combineCarryDecrement(N, DAG))
      return Result;

  if (STI.hasWideShift() && !STI.isNano() && N->getValueType(0) == VT &&
      (N->getOpcode() == ISD::ADD || N->getOpcode() == ISD::SUB ||
       N->getOpcode() == ISD::AND || N->getOpcode() == ISD::OR ||
       N->getOpcode() == ISD::XOR))
    if (SDValue Result = combineNearbyRotates(N, DAG))
      return Result;

  // With VSH a boolean rotate still needs both shifts and the merge.
  if (!STI.isNano() && N->getValueType(0) == VT &&
      (N->getOpcode() == ISD::ADD ||
       (!STI.hasVsh() && (N->getOpcode() == ISD::OR ||
                          N->getOpcode() == ISD::XOR))))
    if (SDValue Result = combineReassociatedRotate(N, DAG))
      return Result;

  // Overflow legalization can produce SETCC, an i1 mask, then a comparison
  // just to branch. Fold after legalization, when the predicate is available.
  if (N->getOpcode() == RISCCISD::BR_CC ||
      N->getOpcode() == RISCCISD::BR_CC_IMM) {
    SDValue Predicate = N->getOperand(1), RHS = N->getOperand(2);
    auto CC = ISD::CondCode(N->getConstantOperandVal(3));
    if ((CC == ISD::SETEQ || CC == ISD::SETNE) &&
        (isNullConstant(RHS) || isOneConstant(RHS)) &&
        Predicate.hasOneUse()) {
      if (Predicate.getOpcode() == ISD::AND &&
          isOneConstant(Predicate.getOperand(1)) &&
          Predicate.getOperand(0).hasOneUse())
        Predicate = Predicate.getOperand(0);
      if (Predicate.getOpcode() == RISCCISD::SET_CC ||
          Predicate.getOpcode() == RISCCISD::SET_CC_IMM) {
        bool Invert = (CC == ISD::SETEQ) != isOneConstant(RHS);
        CC = ISD::CondCode(Predicate.getConstantOperandVal(2));
        SDValue LHS = Predicate.getOperand(0);
        RHS = Predicate.getOperand(1);
        if (Invert)
          CC = ISD::getSetCCInverse(CC, LHS.getValueType());
        return lowerBRCC(
            DAG.getNode(ISD::BR_CC, DL, MVT::Other, N->getOperand(0),
                        DAG.getCondCode(CC), LHS, RHS, N->getOperand(4)),
            DAG);
      }
    }
  }

  if (N->getOpcode() == ISD::AND && N->getValueType(0) == VT) {
    // A bounded bit extraction needs only a mask test, not the other bits of
    // the shifted value. Reuse the byte-mask table for variable byte indices.
    // Keep shared shifts intact and retain the short-count/Nano/Oz policies.
    SDValue Shift = N->getOperand(0);
    if (!STI.isNano() && !STI.hasVsh() &&
        !DAG.getMachineFunction().getFunction().hasMinSize() &&
        isOneConstant(N->getOperand(1)) && Shift.hasOneUse() &&
        (Shift.getOpcode() == ISD::SRL || Shift.getOpcode() == RISCCISD::SRL ||
         Shift.getOpcode() == ISD::SRA || Shift.getOpcode() == RISCCISD::SRA)) {
      SDValue Count = Shift.getOperand(1);
      APInt Max = DAG.computeKnownBits(Count).getMaxValue();
      if (!isa<ConstantSDNode>(Count) && Max.uge(5) && Max.ule(7)) {
        SDValue Mask = lowerShift(
            DAG.getNode(ISD::SHL, DL, VT, DAG.getConstant(1, DL, VT), Count),
            DAG);
        SDValue Bit = DAG.getNode(ISD::AND, DL, VT, Shift.getOperand(0), Mask);
        // A target comparison keeps generic combining from recreating SRL.
        return DAG.getNode(RISCCISD::SET_CC_IMM, DL, VT, Bit,
                           DAG.getTargetConstant(0, DL, VT),
                           DAG.getTargetConstant(ISD::SETNE, DL, MVT::i16));
      }
    }
    if (SDValue Result = combineNarrowableShiftedLoad(N, DAG))
      return Result;
    if (STI.isRC32())
      return combineShiftedByteMask(N, DAG);
    return {};
  }
  if (N->getOpcode() == ISD::SUB && N->getValueType(0) == VT)
    if (SDValue Result = combineSubOfEquality(N, DAG))
      return Result;

  if (N->getOpcode() == ISD::OR && !STI.isNano() && N->getValueType(0) == VT) {
    SDValue A = N->getOperand(0);
    SDValue B = N->getOperand(1);

    // Factor one matching lowered shift at a time. Each step removes an
    // instruction without splitting an immediate or duplicating a shared shift.
    // Revisit the inner OR for longer chains and let users fold in more fields.
    if (A.getOpcode() == RISCCISD::SHL && B.getOpcode() == RISCCISD::SHL &&
        A.hasOneUse() && B.hasOneUse() && A.getOperand(1) == B.getOperand(1)) {
      SDValue Inner = DAG.getNode(ISD::OR, DL, VT, A.getOperand(0),
                                  B.getOperand(0));
      DCI.AddToWorklist(Inner.getNode());
      return DAG.getNode(RISCCISD::SHL, DL, VT, Inner, A.getOperand(1));
    }

    SDValue High;
    SDValue Low;
    for (unsigned Count = 1; Count <= 2; ++Count) {
      if ((matchShiftChain(A, ISD::SHL, RISCCISD::SHL, Count, High) &&
           matchShiftChain(B, ISD::SRL, RISCCISD::SRL, Bits - Count, Low)) ||
          (matchShiftChain(B, ISD::SHL, RISCCISD::SHL, Count, High) &&
           matchShiftChain(A, ISD::SRL, RISCCISD::SRL, Bits - Count, Low)))
        return lowerFunnelShift(DAG.getNode(ISD::FSHL, DL, VT, High, Low,
                                            DAG.getConstant(Count, DL, VT)),
                                DAG);

      if ((matchShiftChain(A, ISD::SRL, RISCCISD::SRL, Count, Low) &&
           matchShiftChain(B, ISD::SHL, RISCCISD::SHL, Bits - Count, High)) ||
          (matchShiftChain(B, ISD::SRL, RISCCISD::SRL, Count, Low) &&
           matchShiftChain(A, ISD::SHL, RISCCISD::SHL, Bits - Count, High)))
        return lowerFunnelShift(DAG.getNode(ISD::FSHR, DL, VT, High, Low,
                                            DAG.getConstant(Count, DL, VT)),
                                DAG);
    }
  }

  if (N->getOpcode() == ISD::MUL && N->getValueType(0) == VT) {
    SDValue Value = N->getOperand(0);
    auto *Multiplier = dyn_cast<ConstantSDNode>(N->getOperand(1));
    if (!Multiplier) {
      Value = N->getOperand(1);
      Multiplier = dyn_cast<ConstantSDNode>(N->getOperand(0));
    }
    if (Multiplier) {
      int64_t Amount = Multiplier->getSExtValue();
      if (Amount > 1 || Amount < -1) {
        // Count cycles, including iterative shift bits. A three-cycle
        // sequence can replace a multiply plus its constant load, but retain
        // the smaller expansion budget for size-optimized hardware builds.
        unsigned Limit =
            STI.hasMul()
                ? (DAG.getMachineFunction().getFunction().hasOptSize() ? 2 : 3)
                : 4;
        return expandShiftedConstantMultiply(Value, Amount, DAG, DL, Limit,
                                             STI.hasWideShift() ? 8 : 1);
      }
    }
    return {};
  }

  if (N->getOpcode() == ISD::SELECT && N->getValueType(0) == VT) {
    SDValue Cond = N->getOperand(0);
    SDValue TrueValue = N->getOperand(1);
    SDValue FalseValue = N->getOperand(2);
    bool TrueIsZero = isNullConstant(TrueValue);
    bool FalseIsZero = isNullConstant(FalseValue);
    if (TrueIsZero == FalseIsZero)
      return {};

    SDValue Bool = DAG.getNode(ISD::ZERO_EXTEND, DL, VT, Cond);
    SDValue Mask;
    SDValue Value;
    if (FalseIsZero) {
      Mask = DAG.getNode(ISD::SUB, DL, VT, DAG.getConstant(0, DL, VT), Bool);
      Value = TrueValue;
    } else {
      Mask = DAG.getNode(ISD::ADD, DL, VT, Bool,
                         DAG.getSignedConstant(-1, DL, VT));
      Value = FalseValue;
    }
    return DAG.getNode(ISD::AND, DL, VT, Value, Mask);
  }

  // Recover div/rem pairs from x - (x / y) * y so both results share a divide.
  if (N->getOpcode() == ISD::SUB && N->getValueType(0).isSimple() &&
      (N->getValueType(0).getSimpleVT() == MVT::i32 ||
       N->getValueType(0).getSimpleVT() == STI.getXLenVT())) {
    MVT VT = N->getValueType(0).getSimpleVT();
    SDValue Dividend = N->getOperand(0);
    SDValue Product = N->getOperand(1);
    if (Product.getOpcode() == ISD::MUL) {
      SDValue Div = Product.getOperand(0);
      SDValue Divisor = Product.getOperand(1);
      if (Div.getOpcode() != ISD::SDIV && Div.getOpcode() != ISD::UDIV) {
        std::swap(Div, Divisor);
      }
      if ((Div.getOpcode() == ISD::SDIV || Div.getOpcode() == ISD::UDIV) &&
          Div.getOperand(0) == Dividend && Div.getOperand(1) == Divisor) {
        unsigned Opcode =
            Div.getOpcode() == ISD::SDIV ? ISD::SDIVREM : ISD::UDIVREM;
        SDValue DivRem =
            DAG.getNode(Opcode, DL, DAG.getVTList(VT, VT), Dividend, Divisor);
        DCI.CombineTo(Div.getNode(), DivRem.getValue(0));
        return DivRem.getValue(1);
      }
    }
  }

  return {};
}

SDValue RISCCTargetLowering::LowerOperation(SDValue Op,
                                            SelectionDAG &DAG) const {
  switch (Op.getOpcode()) {
  case ISD::GlobalAddress:
    return lowerGlobalAddress(Op, DAG);
  case ISD::GlobalTLSAddress:
    return lowerGlobalTLSAddress(Op, DAG);
  case ISD::ExternalSymbol:
    return lowerExternalSymbol(Op, DAG);
  case ISD::BlockAddress:
    return lowerBlockAddress(Op, DAG);
  case ISD::ADDRSPACECAST:
    return Op.getOperand(0);
  case ISD::BR_CC:
    return lowerBRCC(Op, DAG);
  case ISD::SETCC:
    return lowerSETCC(Op, DAG);
  case ISD::SELECT_CC:
    return lowerSELECTCC(Op, DAG);
  case ISD::SHL:
  case ISD::SRL:
  case ISD::SRA:
    return lowerShift(Op, DAG);
  case ISD::FSHL:
  case ISD::FSHR:
  case ISD::ROTL:
  case ISD::ROTR:
    return lowerFunnelShift(Op, DAG);
  case ISD::SIGN_EXTEND_INREG: {
    MVT FromVT = cast<VTSDNode>(Op.getOperand(1))->getVT().getSimpleVT();
    assert(((STI.isNano() && FromVT == MVT::i8) ||
            (STI.isRC32() && (FromVT == MVT::i8 || FromVT == MVT::i16))) &&
           "unexpected sign_extend_inreg lowering");
    SDLoc DL(Op);
    MVT VT = Op.getValueType().getSimpleVT();
    uint64_t Mask = FromVT == MVT::i8 ? 0xff : 0xffff;
    uint64_t Sign = FromVT == MVT::i8 ? 0x80 : 0x8000;
    SDValue Value = DAG.getNode(ISD::AND, DL, VT, Op.getOperand(0),
                                DAG.getConstant(Mask, DL, VT));
    Value = DAG.getNode(ISD::XOR, DL, VT, Value, DAG.getConstant(Sign, DL, VT));
    return DAG.getNode(ISD::SUB, DL, VT, Value, DAG.getConstant(Sign, DL, VT));
  }
  case ISD::UMUL_LOHI:
    return lowerMULLOHI(Op, DAG, false);
  case ISD::SMUL_LOHI:
    return lowerMULLOHI(Op, DAG, true);
  case ISD::MULHU: {
    SDLoc DL(Op);
    MVT VT = Op.getValueType().getSimpleVT();
    SDValue Product = DAG.getNode(ISD::UMUL_LOHI, DL, DAG.getVTList(VT, VT),
                                  Op.getOperand(0), Op.getOperand(1));
    return lowerMULLOHI(Product, DAG, false).getValue(1);
  }
  case ISD::MUL:
    return lowerMul(Op, DAG);
  case ISD::UDIV:
  case ISD::UREM:
    return lowerUDivRem(Op, DAG);
  case ISD::UDIVREM:
    if (STI.hasDivu() && Op.getValueType() == STI.getXLenVT())
      return lowerUDivRem(Op, DAG);
    return lowerDivRem(Op, DAG);
  case ISD::SDIVREM:
    return lowerDivRem(Op, DAG);
  case ISD::VASTART:
    return lowerVASTART(Op, DAG);
  case ISD::DYNAMIC_STACKALLOC: {
    const Function &Fn = DAG.getMachineFunction().getFunction();
    DAG.getContext()->diagnose(DiagnosticInfoUnsupported(
        Fn, "RISC-C does not support dynamic stack allocation",
        SDLoc(Op).getDebugLoc()));
    SDValue Results[] = {DAG.getConstant(0, SDLoc(Op), Op.getValueType()),
                         Op.getOperand(0)};
    return DAG.getMergeValues(Results, SDLoc(Op));
  }
  default:
    llvm_unreachable("unexpected custom RISC-C lowering");
  }
}

void RISCCTargetLowering::ReplaceNodeResults(SDNode *N,
                                             SmallVectorImpl<SDValue> &Results,
                                             SelectionDAG &DAG) const {
  SDValue Res = LowerOperation(SDValue(N, 0), DAG);
  if (!Res)
    return;
  for (unsigned I = 0, E = Res->getNumValues(); I != E; ++I)
    Results.push_back(Res.getValue(I));
}

SDValue RISCCTargetLowering::lowerFunnelShift(SDValue Op,
                                              SelectionDAG &DAG) const {
  MVT VT = STI.getXLenVT();
  const unsigned Bits = VT.getSizeInBits();
  bool IsRotate = Op.getOpcode() == ISD::ROTL || Op.getOpcode() == ISD::ROTR;
  bool IsLeft = Op.getOpcode() == ISD::FSHL || Op.getOpcode() == ISD::ROTL;
  SDValue High = Op.getOperand(0);
  SDValue Low = IsRotate ? High : Op.getOperand(1);
  SDValue Amount = Op.getOperand(IsRotate ? 1 : 2);
  SDLoc DL(Op);
  if (Amount.getValueType() != VT)
    Amount = DAG.getZExtOrTrunc(Amount, DL, VT);

  auto Shift = [&](unsigned Opcode, SDValue Value, SDValue Count) {
    SDValue Result = DAG.getNode(Opcode, DL, VT, Value, Count);
    // Constant incoming bits or a zero count can fold the shift immediately.
    // Only an actual shift node has the operands expected by lowerShift.
    return Result.getOpcode() == Opcode ? lowerShift(Result, DAG) : Result;
  };

  if (const auto *C = dyn_cast<ConstantSDNode>(Amount)) {
    unsigned Count = C->getZExtValue() & (Bits - 1);
    if (Count == 0)
      return IsLeft ? High : Low;

    // A rotate feeds each funnel step from its own result. This avoids the
    // independent incoming-word shifts needed by a two-input funnel, and
    // keeps a short rotation in one register. Choose the shorter direction
    // whenever it uses no more instructions than two shifts and an OR.
    if (High == Low) {
      unsigned Distance = std::min(Count, Bits - Count);
      unsigned ShiftStep = STI.hasWideShift() ? 8 : 1;
      unsigned SplitCost = rotateSplitCost(Bits, Count, ShiftStep);
      // With other uses of the input, leave equal-cost forms as shifts: they
      // can share partial shifts with those uses and need no initial copy.
      if (Distance < SplitCost || (Distance == SplitCost && High.hasOneUse())) {
        bool Left = IsLeft == (Count <= Bits / 2);
        unsigned Funnel = Left ? RISCCISD::FSL1 : RISCCISD::FSR1;
        SDValue Result = High;
        for (unsigned I = 0; I != Distance; ++I)
          Result = DAG.getNode(Funnel, DL, VT, Result, Result);
        return Result;
      }
    }

    if (Count == 1)
      return DAG.getNode(IsLeft ? RISCCISD::FSL1 : RISCCISD::FSR1, DL, VT,
                         IsLeft ? High : Low, IsLeft ? Low : High);
    if (Count == Bits - 1)
      return DAG.getNode(IsLeft ? RISCCISD::FSR1 : RISCCISD::FSL1, DL, VT,
                         IsLeft ? Low : High, IsLeft ? High : Low);

    // Two funnel steps avoid shifting the incoming word by XLEN - 2.
    // This is smaller as well as faster than the separate-shift expansion.
    if (Count == 2 || Count == Bits - 2) {
      bool Left = IsLeft == (Count == 2);
      SDValue Result = Left ? High : Low;
      SDValue Incoming = Left ? Low : High;
      unsigned Funnel = Left ? RISCCISD::FSL1 : RISCCISD::FSR1;
      Result = DAG.getNode(Funnel, DL, VT, Result, Incoming);
      Incoming = Shift(Left ? ISD::SHL : ISD::SRL, Incoming,
                       DAG.getConstant(1, DL, VT));
      return DAG.getNode(Funnel, DL, VT, Result, Incoming);
    }

    SDValue CountValue = DAG.getConstant(Count, DL, VT);
    SDValue Inverse = DAG.getConstant(Bits - Count, DL, VT);
    SDValue ShiftedHigh = Shift(ISD::SHL, High, IsLeft ? CountValue : Inverse);
    SDValue ShiftedLow = Shift(ISD::SRL, Low, IsLeft ? Inverse : CountValue);
    return DAG.getNode(ISD::OR, DL, VT, ShiftedHigh, ShiftedLow);
  }

  if (STI.hasVsh() && High == Low) {
    // VSH masks each count in hardware. The opposite count also becomes zero
    // at a whole-word rotation, so OR combines two copies of the input.
    SDValue Inverse =
        DAG.getNode(ISD::SUB, DL, VT, DAG.getConstant(0, DL, VT), Amount);
    SDValue ShiftedHigh = Shift(ISD::SHL, High, IsLeft ? Amount : Inverse);
    SDValue ShiftedLow = Shift(ISD::SRL, Low, IsLeft ? Inverse : Amount);
    return DAG.getNode(ISD::OR, DL, VT, ShiftedHigh, ShiftedLow);
  }
  if (High == Low)
    return lowerRotateLibCall(Op, DAG);

  // Mask both variable counts to the word width. The two-step side of
  // each expansion avoids ever shifting by the full word width.
  SDValue Mask = DAG.getConstant(Bits - 1, DL, VT);
  if (!STI.hasVsh())
    Amount = DAG.getNode(ISD::AND, DL, VT, Amount, Mask);
  SDValue Inverse = DAG.getNOT(DL, Amount, VT);
  if (!STI.hasVsh())
    Inverse = DAG.getNode(ISD::AND, DL, VT, Inverse, Mask);
  SDValue One = DAG.getConstant(1, DL, VT);
  SDValue ShiftedHigh;
  SDValue ShiftedLow;
  if (IsLeft) {
    ShiftedHigh = Shift(ISD::SHL, High, Amount);
    ShiftedLow = Shift(ISD::SRL, Shift(ISD::SRL, Low, One), Inverse);
  } else {
    ShiftedHigh = Shift(ISD::SHL, Shift(ISD::SHL, High, One), Inverse);
    ShiftedLow = Shift(ISD::SRL, Low, Amount);
  }
  return DAG.getNode(ISD::OR, DL, VT, ShiftedHigh, ShiftedLow);
}

SDValue RISCCTargetLowering::lowerVASTART(SDValue Op, SelectionDAG &DAG) const {
  MachineFunction &MF = DAG.getMachineFunction();
  const auto *FuncInfo = MF.getInfo<RISCCMachineFunctionInfo>();
  SDLoc DL(Op);
  SDValue FirstVarArg = DAG.getFrameIndex(FuncInfo->getVarArgsFrameIndex(),
                                          getPointerTy(MF.getDataLayout()));
  const Value *SrcValue = cast<SrcValueSDNode>(Op.getOperand(2))->getValue();
  return DAG.getStore(Op.getOperand(0), DL, FirstVarArg, Op.getOperand(1),
                      MachinePointerInfo(SrcValue));
}

SDValue RISCCTargetLowering::lowerMULLOHI(SDValue Op, SelectionDAG &DAG,
                                          bool Signed) const {
  SDLoc DL(Op);
  SDValue LHS = Op.getOperand(0), RHS = Op.getOperand(1);
  MVT VT = Op.getValueType().getSimpleVT();
  SDValue Lo, Hi;
  const unsigned HalfBits = VT.getSizeInBits() / 2;
  SDValue HalfShift = DAG.getConstant(HalfBits, DL, VT);
  SDValue SignShift = DAG.getConstant(VT.getSizeInBits() - 1, DL, VT);
  SDValue HalfMask = DAG.getConstant((1u << HalfBits) - 1, DL, VT);

  if (STI.hasMulhu()) {
    SDValue Product =
        DAG.getNode(RISCCISD::MULHU, DL, DAG.getVTList(VT, VT), LHS, RHS);
    Lo = Product.getValue(0);
    Hi = Product.getValue(1);
  } else {
    // Half-width operands keep each partial product within a native word.
    // Keep all nodes legal: introducing a wider integer here would violate
    // operation legalization's phase ordering.
    // Signed high limbs and arithmetic carries directly produce a signed
    // high word. The cross sums fit in a signed native word, so a separate
    // correction for each operand's sign is unnecessary.
    unsigned HighShift = Signed ? ISD::SRA : ISD::SRL;
    SDValue LL = DAG.getNode(ISD::AND, DL, VT, LHS, HalfMask);
    SDValue LH = DAG.getNode(HighShift, DL, VT, LHS, HalfShift);
    SDValue RL = DAG.getNode(ISD::AND, DL, VT, RHS, HalfMask);
    SDValue RH = DAG.getNode(HighShift, DL, VT, RHS, HalfShift);
    SDValue P0 = DAG.getNode(ISD::MUL, DL, VT, LL, RL);
    SDValue P1 = DAG.getNode(ISD::MUL, DL, VT, LL, RH);
    SDValue P2 = DAG.getNode(ISD::MUL, DL, VT, LH, RL);
    SDValue P3 = DAG.getNode(ISD::MUL, DL, VT, LH, RH);

    // Accumulate one cross product at a time. Each sum fits in a word;
    // carrying between the sums avoids extracting both halves of P1/P2.
    SDValue Mid = DAG.getNode(ISD::ADD, DL, VT, P2,
                              DAG.getNode(ISD::SRL, DL, VT, P0, HalfShift));
    SDValue Carry = DAG.getNode(HighShift, DL, VT, Mid, HalfShift);
    Mid = DAG.getNode(ISD::ADD, DL, VT, P1,
                      DAG.getNode(ISD::AND, DL, VT, Mid, HalfMask));
    Lo = DAG.getNode(ISD::OR, DL, VT,
                     DAG.getNode(ISD::AND, DL, VT, P0, HalfMask),
                     DAG.getNode(ISD::SHL, DL, VT, Mid, HalfShift));

    Hi = DAG.getNode(ISD::ADD, DL, VT, P3, Carry);
    Hi = DAG.getNode(ISD::ADD, DL, VT, Hi,
                     DAG.getNode(HighShift, DL, VT, Mid, HalfShift));
  }

  if (Signed && STI.hasMulhu()) {
    // Convert unsigned high-half multiplication to signed high-half:
    // hi -= (lhs < 0 ? rhs : 0) + (rhs < 0 ? lhs : 0).
    SDValue LSign = DAG.getNode(ISD::SRA, DL, VT, LHS, SignShift);
    SDValue RSign = DAG.getNode(ISD::SRA, DL, VT, RHS, SignShift);
    Hi = DAG.getNode(ISD::SUB, DL, VT, Hi,
                     DAG.getNode(ISD::AND, DL, VT, LSign, RHS));
    Hi = DAG.getNode(ISD::SUB, DL, VT, Hi,
                     DAG.getNode(ISD::AND, DL, VT, RSign, LHS));
  }
  SDValue Results[] = {Lo, Hi};
  return DAG.getMergeValues(Results, DL);
}

SDValue RISCCTargetLowering::lowerMul(SDValue Op, SelectionDAG &DAG) const {
  assert(Op.getOpcode() == ISD::MUL &&
         Op.getValueType() == (STI.isRC32() ? MVT::i64 : MVT::i32));

  SDLoc DL(Op);
  EVT NativeVT = STI.getXLenVT();
  unsigned WordBits = NativeVT.getSizeInBits();
  bool NarrowUnsigned = false, NarrowSigned = false;
  if (STI.hasMul()) {
    APInt HighMask = APInt::getHighBitsSet(2 * WordBits, WordBits);
    NarrowUnsigned = llvm::all_of(Op->op_values(), [&](SDValue V) {
      return DAG.MaskedValueIsZero(V, HighMask);
    });
    NarrowSigned =
        !NarrowUnsigned && llvm::all_of(Op->op_values(), [&](SDValue V) {
          return DAG.ComputeNumSignBits(V) > WordBits;
        });
  }

  // Native operands need only four half-word products. Passing them in
  // registers also avoids the stack argument of the general wide helper.
  bool Narrow = NarrowUnsigned || NarrowSigned;
  if (Narrow && (STI.hasMulhu() ||
                 (!DAG.getMachineFunction().getFunction().hasOptSize() &&
                  (isa<ConstantSDNode>(Op.getOperand(0)) ||
                   isa<ConstantSDNode>(Op.getOperand(1)))))) {
    // A native widening product maps directly to MULHU when available.
    // Software partial products remain worthwhile for speed constants: the
    // DAG can fold their limbs and discard unused result bits before isel.
    SDValue LHS = DAG.getNode(ISD::TRUNCATE, DL, NativeVT, Op.getOperand(0));
    SDValue RHS = DAG.getNode(ISD::TRUNCATE, DL, NativeVT, Op.getOperand(1));
    SDValue Product =
        DAG.getNode(NarrowSigned ? ISD::SMUL_LOHI : ISD::UMUL_LOHI, DL,
                    DAG.getVTList(NativeVT, NativeVT), LHS, RHS);
    return DAG.getNode(ISD::BUILD_PAIR, DL, Op.getValueType(),
                       Product.getValue(0), Product.getValue(1));
  }
  Type *Ty =
      IntegerType::get(*DAG.getContext(), Op.getValueType().getSizeInBits());
  Type *ArgTy = Narrow ? IntegerType::get(*DAG.getContext(), WordBits) : Ty;
  bool Square = Narrow && Op.getOperand(0) == Op.getOperand(1);
  SmallVector<SDValue, 2> Values(Op->op_values());
  if (Narrow) {
    for (SDValue &Value : Values)
      Value = DAG.getNode(ISD::TRUNCATE, DL, NativeVT, Value);
    // DAG canonicalization may reverse a commutative product's arguments.
    // Retain their incoming ABI registers when that avoids a parallel swap.
    // Preserve a proven-small second operand for the helper's short paths.
    const MachineRegisterInfo &MRI = DAG.getMachineFunction().getRegInfo();
    auto IncomingRegister = [&](SDValue Value) -> MCRegister {
      while (Value.getOpcode() == ISD::AssertSext ||
             Value.getOpcode() == ISD::AssertZext)
        Value = Value.getOperand(0);
      if (Value.getOpcode() != ISD::CopyFromReg)
        return MCRegister();
      Register Reg = cast<RegisterSDNode>(Value.getOperand(1))->getReg();
      return Reg.isVirtual() ? MRI.getLiveInPhysReg(Reg) : Reg.asMCReg();
    };
    if (!Square && IncomingRegister(Values[0]) == RISCC::R2 &&
        IncomingRegister(Values[1]) == RISCC::R1 &&
        !DAG.computeKnownBits(Values[1]).getMaxValue().ule(3))
      std::swap(Values[0], Values[1]);
  }
  ArgListTy Args;
  for (SDValue Value : Values) {
    Args.emplace_back(Value, ArgTy);
    if (Square)
      break;
  }

  // Keep full-width products shared rather than duplicating a much larger
  // software partial-product sequence at every call site.
  // Equal native operands need three half-word products and only one input.
  // A proven-large second operand can bypass the helper's 0/1/2/3 dispatch.
  // Its entry shares the arithmetic body, so unused dispatch can be collected.
  bool LargeSecond =
      Narrow && !Square && DAG.computeKnownBits(Values[1]).getMinValue().uge(4);
  const char *Name;
  if (!Narrow)
    Name = STI.isRC32() ? "__muldi3" : "__mulsi3";
  else if (Square)
    Name = NarrowUnsigned ? "__riscc_usquarewide" : "__riscc_ssquarewide";
  else if (LargeSecond)
    Name = NarrowUnsigned ? "__riscc_umulwide_large" : "__riscc_smulwide_large";
  else
    Name = NarrowUnsigned ? "__riscc_umulwide" : "__riscc_smulwide";
  SDValue Callee =
      DAG.getExternalSymbol(Name, getPointerTy(DAG.getDataLayout()));
  CallLoweringInfo CLI(DAG);
  CLI.setDebugLoc(DL)
      .setChain(DAG.getEntryNode())
      .setLibCallee(CallingConv::C, Ty, Callee, std::move(Args));
  return LowerCallTo(CLI).first;
}

SDValue RISCCTargetLowering::lowerUDivRem(SDValue Op, SelectionDAG &DAG) const {
  MVT VT = Op.getValueType().getSimpleVT();
  assert(STI.hasDivu() && (VT == MVT::i16 || VT == MVT::i32) &&
         (Op.getOpcode() == ISD::UDIV || Op.getOpcode() == ISD::UREM ||
          Op.getOpcode() == ISD::UDIVREM));

  SDLoc DL(Op);
  SDValue Zero = DAG.getConstant(0, DL, VT);
  SDValue Div = DAG.getNode(RISCCISD::DIVU, DL, DAG.getVTList(VT, VT), Zero,
                            Op.getOperand(0), Op.getOperand(1));
  if (Op.getOpcode() == ISD::UDIV)
    return Div.getValue(1);
  if (Op.getOpcode() == ISD::UREM)
    return Div.getValue(0);
  return DAG.getMergeValues({Div.getValue(1), Div.getValue(0)}, DL);
}

static bool useFastShiftHelper(const SelectionDAG &DAG) {
  const MachineFunction &MF = DAG.getMachineFunction();
  return MF.getTarget().getOptLevel() != CodeGenOptLevel::None &&
         !MF.getFunction().hasOptNone() && !MF.getFunction().hasOptSize();
}

SDValue RISCCTargetLowering::lowerShift(SDValue Op, SelectionDAG &DAG) const {
  MVT VT = STI.getXLenVT();
  unsigned TOpc = Op.getOpcode() == ISD::SHL   ? RISCCISD::SHL
                  : Op.getOpcode() == ISD::SRL ? RISCCISD::SRL
                                               : RISCCISD::SRA;
  SDLoc DL(Op);
  if (const auto *C = dyn_cast<ConstantSDNode>(Op.getOperand(1))) {
    unsigned Amount = C->getZExtValue() & (VT.getSizeInBits() - 1);
    SDValue V = Op.getOperand(0);
    const Function &Fn = DAG.getMachineFunction().getFunction();

    // A zero, comparison and negation cost three compact instructions.
    // Full RC16's two immediate shifts remain smaller in size builds; RC32's
    // four shifts are larger even after materializing the extra live zero.
    if (!STI.isNano() && Op.getOpcode() == ISD::SRA &&
        Amount == VT.getSizeInBits() - 1 &&
        (!Fn.hasOptSize() || !STI.hasWideShift() ||
         divideCeil(Amount, 8u) > 3)) {
      SDValue Zero = DAG.getConstant(0, DL, VT);
      SDValue Negative = DAG.getNode(
          RISCCISD::SET_CC, DL, VT, V, Zero,
          DAG.getTargetConstant(ISD::SETLT, DL, MVT::i16));
      return DAG.getNode(ISD::SUB, DL, VT, Zero, Negative);
    }

    // The top bit is exactly the signed-less-than-zero predicate. Unlike an
    // unsigned comparison with 0x7fff/0x7fffffff, this needs no large literal.
    // Keep OR users intact for the later funnel-shift combine.
    if (!STI.isNano() && Op.getOpcode() == ISD::SRL &&
        Amount == VT.getSizeInBits() - 1 &&
        (!Fn.hasOptSize() || !STI.hasWideShift() ||
         divideCeil(Amount, 8u) > 2) &&
        llvm::none_of(Op->users(),
                      [](SDNode *U) { return U->getOpcode() == ISD::OR; })) {
      return DAG.getNode(RISCCISD::SET_CC, DL, VT, V,
                         DAG.getConstant(0, DL, VT),
                         DAG.getTargetConstant(ISD::SETLT, DL, MVT::i16));
    }

    // Extracting the highest possible set bit is a range test. Leave OR
    // operands intact so the funnel-shift combine can still see both halves.
    if (Op.getOpcode() == ISD::SRL && Amount > 2 &&
        !llvm::any_of(Op->users(), [](SDNode *U) {
          return U->getOpcode() == ISD::OR;
        }) &&
        DAG.computeKnownBits(V).getMaxValue().lshr(Amount).ule(1)) {
      unsigned ShiftBytes = 2 * (STI.hasWideShift() ? (Amount + 7) / 8 : Amount);
      unsigned CompareBytes = STI.isRC32() ? 8 : (Amount <= 8 ? 4 : 6);
      if (!Fn.hasOptSize() || CompareBytes <= ShiftBytes) {
        SDValue Mask = DAG.getConstant(APInt::getLowBitsSet(VT.getSizeInBits(),
                                                          Amount), DL, VT);
        // A target compare cannot be canonicalized back into an SRL.
        return DAG.getNode(RISCCISD::SET_CC, DL, VT, Mask, V,
                           DAG.getTargetConstant(ISD::SETULT, DL, MVT::i16));
      }
    }

    // Without wide shifts, the shared helper saves space from eleven bits
    // onward, including the cost of saving and restoring the return address.
    if (!STI.hasWideShift() && Fn.hasMinSize() && Amount >= 11)
      return lowerShiftLibCall(Op, DAG);

    // Moving a single-use wide mask past a right shift can make it fit ANDI.
    // Do this while lowering to target shift nodes, so generic DAG combining
    // cannot move the mask back and reintroduce a literal load/register.
    // Preserve the cheaper range-test and size-helper choices above.
    if (Op.getOpcode() == ISD::SRL && V.getOpcode() == ISD::AND &&
        V.hasOneUse()) {
      if (auto *Mask = dyn_cast<ConstantSDNode>(V.getOperand(1))) {
        APInt ShiftedMask = Mask->getAPIntValue().lshr(Amount);
        if (!Mask->getAPIntValue().isIntN(8) && ShiftedMask.isIntN(8)) {
          V = V.getOperand(0);
          while (Amount) {
            unsigned Chunk = STI.hasWideShift() ? std::min(Amount, 8u) : 1;
            V = DAG.getNode(TOpc, DL, VT, V, DAG.getConstant(Chunk, DL, VT));
            Amount -= Chunk;
          }
          return DAG.getNode(ISD::AND, DL, VT, V,
                             DAG.getConstant(ShiftedMask, DL, VT));
        }
      }
    }

    while (Amount) {
      unsigned Chunk = STI.hasWideShift() ? std::min(Amount, 8u) : 1;
      if (!STI.hasWideShift() && Op.getOpcode() == ISD::SHL)
        V = DAG.getNode(ISD::ADD, DL, VT, V, V);
      else
        V = DAG.getNode(TOpc, DL, VT, V, DAG.getConstant(Chunk, DL, VT));
      Amount -= Chunk;
    }
    return V;
  }
  if (STI.hasVsh()) {
    SDValue Count = Op.getOperand(1);
    // The instruction ignores high count bits. Drop a redundant word mask
    // without changing any other uses of the masked value.
    if (Count.getOpcode() == ISD::AND) {
      if (const auto *Mask = dyn_cast<ConstantSDNode>(Count.getOperand(1));
          Mask && (Mask->getZExtValue() & (VT.getSizeInBits() - 1)) ==
                      VT.getSizeInBits() - 1)
        Count = Count.getOperand(0);
    }
    return DAG.getNode(TOpc, DL, VT, Op.getOperand(0), Count);
  }
  const Function &Fn = DAG.getMachineFunction().getFunction();
  // Byte-sized single-bit masks can use a shared eight-byte lookup instead of
  // a variable-count loop. Preserve short-count loops and the Oz policy, and
  // require every possible index to stay within the table. Nano has no byte
  // loads. Offsetting the index also covers masks starting at other byte bits.
  if (!STI.isNano() && !Fn.hasMinSize() && Op.getOpcode() != ISD::SRA) {
    if (auto *Mask = dyn_cast<ConstantSDNode>(Op.getOperand(0));
        Mask && Mask->getAPIntValue().isPowerOf2() &&
        Mask->getAPIntValue().ule(128)) {
      APInt Max = DAG.computeKnownBits(Op.getOperand(1)).getMaxValue();
      unsigned Bit = Mask->getAPIntValue().logBase2();
      bool Left = Op.getOpcode() == ISD::SHL;
      unsigned Limit = Left ? 7 - Bit : Bit;
      if (Max.uge(4) && Max.ule(Limit)) {
        const char *Symbol = Left ? "__riscc_bitmask_l8" : "__riscc_bitmask_r8";
        SDValue Base =
            lowerExternalSymbol(DAG.getExternalSymbol(Symbol, VT), DAG);
        unsigned Offset = Left ? Bit : 7 - Bit;
        SDValue Index = Op.getOperand(1);
        if (Offset)
          Index = DAG.getNode(ISD::ADD, DL, VT, Index,
                              DAG.getConstant(Offset, DL, VT));
        SDValue Address = DAG.getNode(ISD::ADD, DL, VT, Base, Index);
        return DAG.getExtLoad(ISD::ZEXTLOAD, DL, VT, DAG.getEntryNode(),
                              Address, MachinePointerInfo(), MVT::i8, Align(1),
                              MachineMemOperand::MOInvariant);
      }
    }
  }
  // A short inline loop avoids helper-call overhead for a bounded count.
  // Os can replace the compact helper for a larger range. Keep Oz's stricter
  // limit so several shift sites can still share a single out-of-line loop.
  unsigned InlineLimit = Fn.hasMinSize() ? 3 : Fn.hasOptSize() ? 15 : 7;
  if (DAG.computeKnownBits(Op.getOperand(1)).getMaxValue().ule(InlineLimit))
    return DAG.getNode(TOpc, DL, VT, Op.getOperand(0), Op.getOperand(1));
  if (STI.isRC32() || useFastShiftHelper(DAG) ||
      (!STI.hasWideShift() && Fn.hasMinSize()))
    return lowerShiftLibCall(Op, DAG);
  return DAG.getNode(TOpc, DL, VT, Op.getOperand(0), Op.getOperand(1));
}

SDValue RISCCTargetLowering::lowerShiftLibCall(SDValue Op,
                                               SelectionDAG &DAG) const {
  unsigned Opcode = Op.getOpcode();
  const char *Stem = Opcode == ISD::SHL   ? "__riscc_shl"
                     : Opcode == ISD::SRL ? "__riscc_lshr"
                                          : "__riscc_ashr";
  std::string Name = (Twine(Stem) + (STI.isRC32() ? "si" : "hi")).str();
  unsigned Flags = RISCCII::MO_SREG_PRESERVING_CALL;
  Type *Ty =
      IntegerType::get(*DAG.getContext(), STI.getXLenVT().getSizeInBits());
  ArgListTy Args;
  Args.emplace_back(Op.getOperand(0), Ty);
  if (const auto *C = dyn_cast<ConstantSDNode>(Op.getOperand(1))) {
    unsigned Amount = C->getZExtValue() & (STI.getXLenVT().getSizeInBits() - 1);
    Name += Twine(Amount).str();
  } else {
    // LLVM may speculate a shift whose out-of-range result is discarded.
    // Such a shift produces poison, not a trap. In particular, an unchecked
    // count must never make the fast helper jump outside its shift staircase.
    // Masking is free when the count is already known to fit the native word.
    SDValue Count =
        DAG.getNode(ISD::AND, SDLoc(Op), STI.getXLenVT(), Op.getOperand(1),
                    DAG.getConstant(STI.getXLenVT().getSizeInBits() - 1,
                                    SDLoc(Op), STI.getXLenVT()));
    Args.emplace_back(Count, Ty);
    if (useFastShiftHelper(DAG)) {
      // Share the fixed-count sequence through a computed jump. Size
      // builds retain the compact loop without pulling in all its rungs.
      Name += "_fast";
    } else if (STI.isRC32()) {
      Name = Opcode == ISD::SHL   ? "__ashlsi3"
             : Opcode == ISD::SRL ? "__lshrsi3"
                                  : "__ashrsi3";
      Flags = RISCCII::MO_None;
    }
  }

  const char *Symbol = DAG.getMachineFunction().createExternalSymbolName(Name);
  SDValue Callee = DAG.getTargetExternalSymbol(
      Symbol, getPointerTy(DAG.getDataLayout()), Flags);
  CallLoweringInfo CLI(DAG);
  CLI.setDebugLoc(SDLoc(Op.getOperand(0)))
      .setChain(DAG.getEntryNode())
      .setLibCallee(CallingConv::C, Ty, Callee, std::move(Args))
      .setIsPostTypeLegalization(true);
  return LowerCallTo(CLI).first;
}

SDValue RISCCTargetLowering::lowerRotateLibCall(SDValue Op,
                                                SelectionDAG &DAG) const {
  MVT VT = STI.getXLenVT();
  SDLoc DL(Op);
  bool IsRotate = Op.getOpcode() == ISD::ROTL || Op.getOpcode() == ISD::ROTR;
  SDValue Count = Op.getOperand(IsRotate ? 1 : 2);
  if (Op.getOpcode() == ISD::FSHR || Op.getOpcode() == ISD::ROTR)
    Count = DAG.getNode(ISD::SUB, DL, VT, DAG.getConstant(0, DL, VT), Count);
  Count = DAG.getNode(ISD::AND, DL, VT, Count,
                      DAG.getConstant(VT.getSizeInBits() - 1, DL, VT));
  std::string Name = STI.isRC32() ? "__riscc_rotlsi" : "__riscc_rotlhi";
  if (useFastShiftHelper(DAG))
    Name += "_fast";
  Type *Ty = IntegerType::get(*DAG.getContext(), VT.getSizeInBits());
  ArgListTy Args;
  Args.emplace_back(Op.getOperand(0), Ty);
  Args.emplace_back(Count, Ty);
  const char *Symbol = DAG.getMachineFunction().createExternalSymbolName(Name);
  SDValue Callee =
      DAG.getTargetExternalSymbol(Symbol, getPointerTy(DAG.getDataLayout()),
                                  RISCCII::MO_SREG_PRESERVING_CALL);
  CallLoweringInfo CLI(DAG);
  CLI.setDebugLoc(DL)
      .setChain(DAG.getEntryNode())
      .setLibCallee(CallingConv::C, Ty, Callee, std::move(Args))
      .setIsPostTypeLegalization(true);
  return LowerCallTo(CLI).first;
}

bool RISCCTargetLowering::useMinSizeReciprocal() const {
  return MinSizeReciprocal && !STI.isNano() && STI.hasMul() && STI.hasMulhu() &&
         !STI.hasDivu();
}

SDValue RISCCTargetLowering::buildConstantDivRem(SDNode *N, SelectionDAG &DAG,
                                                 DAGCombinerInfo *DCI) const {
  SDValue X = N->getOperand(0), Divisor = N->getOperand(1);
  auto *C = dyn_cast<ConstantSDNode>(Divisor);
  if (!C || C->isZero() || C->isOpaque())
    return {};

  unsigned Op = N->getOpcode();
  bool Signed = Op == ISD::SDIV || Op == ISD::SREM || Op == ISD::SDIVREM;
  const APInt &D = C->getAPIntValue();
  if (D.isPowerOf2() || (Signed && D.isNegatedPowerOf2()))
    return {};

  // Like DAGCombiner::visitREM, build the quotient from the original operands.
  // A DIVREM already represents both users, so expand its quotient only once.
  SmallVector<SDNode *, 8> Built;
  bool LegalTypes = !DCI || !DCI->isBeforeLegalize();
  SDValue Q =
      Signed ? BuildSDIV(N, DAG, /*IsAfterLegalization=*/false, LegalTypes, Built)
             : BuildUDIV(N, DAG, /*IsAfterLegalization=*/false, LegalTypes, Built);
  if (!Q)
    return {};
  if (DCI)
    for (SDNode *Node : Built)
      DCI->AddToWorklist(Node);
  if (Op == ISD::SDIV || Op == ISD::UDIV)
    return Q;

  SDLoc DL(N);
  EVT VT = X.getValueType();
  SDValue Product = DAG.getNode(ISD::MUL, DL, VT, Q, Divisor);
  SDValue R = DAG.getNode(ISD::SUB, DL, VT, X, Product);
  if (Op == ISD::SREM || Op == ISD::UREM)
    return R;
  return DAG.getMergeValues({Q, R}, DL);
}

SDValue RISCCTargetLowering::lowerDivRem(SDValue Op, SelectionDAG &DAG) const {
  bool IsSigned = Op.getOpcode() == ISD::SDIVREM;
  EVT VT = Op.getValueType();
  assert((IsSigned || Op.getOpcode() == ISD::UDIVREM) &&
         (VT == MVT::i32 || VT == STI.getXLenVT()));

  // The size policy combines constant remainders into DIVREM before their
  // power-of-two simplification. Keep these inexpensive cases inline.
  if (IsSigned && VT == STI.getXLenVT()) {
    auto *C = dyn_cast<ConstantSDNode>(Op.getOperand(1));
    if (C && (C->getAPIntValue().isPowerOf2() ||
              C->getAPIntValue().isNegatedPowerOf2())) {
      SDLoc DL(Op);
      SDValue Value = Op.getOperand(0);
      SDValue Zero = DAG.getConstant(0, DL, VT);
      APInt Magnitude = C->getAPIntValue().abs();
      SDValue Mask = DAG.getConstant(Magnitude - 1, DL, VT);
      SDValue Negative = DAG.getSetCC(DL, VT, Value, Zero, ISD::SETLT);
      SDValue Sign = DAG.getNode(ISD::SUB, DL, VT, Zero, Negative);
      SDValue Bias = DAG.getNode(ISD::AND, DL, VT, Sign, Mask);
      SDValue Adjusted = DAG.getNode(ISD::ADD, DL, VT, Value, Bias);
      SDValue Quotient =
          DAG.getNode(ISD::SRA, DL, VT, Adjusted,
                      DAG.getConstant(Magnitude.countr_zero(), DL, VT));
      if (C->getAPIntValue().isNegative())
        Quotient = DAG.getNode(ISD::SUB, DL, VT, Zero, Quotient);
      SDValue Remainder =
          DAG.getNode(ISD::SUB, DL, VT,
                      DAG.getNode(ISD::AND, DL, VT, Adjusted, Mask), Bias);
      return DAG.getMergeValues({Quotient, Remainder}, DL);
    }
  }

  if (STI.hasMulhu() && VT == STI.getXLenVT()) {
    if (!IsSigned) {
      auto *C = dyn_cast<ConstantSDNode>(Op.getOperand(1));
      if (C && !C->isOpaque() && C->getAPIntValue().isPowerOf2()) {
        SDLoc DL(Op);
        SDValue X = Op.getOperand(0);
        const APInt &D = C->getAPIntValue();
        SDValue Q = DAG.getNode(ISD::SRL, DL, VT, X,
                                DAG.getConstant(D.countr_zero(), DL, VT));
        SDValue R = DAG.getNode(ISD::AND, DL, VT, X,
                                DAG.getConstant(D - 1, DL, VT));
        return DAG.getMergeValues({Q, R}, DL);
      }
    }
    if (!DAG.getMachineFunction().getFunction().hasMinSize() ||
        useMinSizeReciprocal())
      if (SDValue Pair = buildConstantDivRem(Op.getNode(), DAG))
        return Pair;
  }

  Type *IntTy = IntegerType::get(*DAG.getContext(), VT.getSizeInBits());
  ArgListTy Args;
  for (SDValue Value : Op->op_values()) {
    ArgListEntry Entry(Value, IntTy);
    Entry.IsSExt = IsSigned;
    Entry.IsZExt = !IsSigned;
    Args.push_back(Entry);
  }

  bool QuotientUnused = Op.getValue(0).use_empty();
  bool RemainderUnused = Op.getValue(1).use_empty();
  SDLoc DL(Op);
  if (VT == STI.getXLenVT() && !QuotientUnused && !RemainderUnused) {
    // The native helpers already compute both words. Return them in R1/R2
    // instead of making the caller allocate, pass and reload a remainder slot.
    // An aggregate of legal words avoids creating a wide integer after type
    // legalization; its register assignment matches a twice-native return.
    Type *PairTy = StructType::get(*DAG.getContext(), {IntTy, IntTy});
    const char *Name =
        STI.isRC32() ? (IsSigned ? "__riscc_divmodsi" : "__riscc_udivmodsi")
                     : (IsSigned ? "__riscc_divmodhi" : "__riscc_udivmodhi");
    SDValue Callee =
        DAG.getExternalSymbol(Name, getPointerTy(DAG.getDataLayout()));
    CallLoweringInfo CLI(DAG);
    CLI.setDebugLoc(DL)
        .setChain(DAG.getEntryNode())
        .setLibCallee(CallingConv::C, PairTy, Callee, std::move(Args))
        .setIsPostTypeLegalization(true);
    return LowerCallTo(CLI).first;
  }

  SDValue RemPtr;
  const char *Name;
  if (QuotientUnused)
    Name = VT == MVT::i16 ? (IsSigned ? "__modhi3" : "__umodhi3")
                          : (IsSigned ? "__modsi3" : "__umodsi3");
  else if (RemainderUnused)
    Name = VT == MVT::i16 ? (IsSigned ? "__divhi3" : "__udivhi3")
                          : (IsSigned ? "__divsi3" : "__udivsi3");
  else {
    Name = IsSigned ? "__divmodsi4" : "__udivmodsi4";
    RemPtr = DAG.CreateStackTemporary(MVT::i32);
    Args.emplace_back(RemPtr, PointerType::getUnqual(*DAG.getContext()));
  }

  SDValue Callee =
      DAG.getExternalSymbol(Name, getPointerTy(DAG.getDataLayout()));
  CallLoweringInfo CLI(DAG);
  CLI.setDebugLoc(DL)
      .setChain(DAG.getEntryNode())
      .setLibCallee(CallingConv::C, IntTy, Callee, std::move(Args))
      .setSExtResult(IsSigned)
      .setZExtResult(!IsSigned);
  std::pair<SDValue, SDValue> CallInfo = LowerCallTo(CLI);

  if (!RemPtr) {
    SDValue Unused = DAG.getPOISON(VT);
    return QuotientUnused ? DAG.getMergeValues({Unused, CallInfo.first}, DL)
                          : DAG.getMergeValues({CallInfo.first, Unused}, DL);
  }

  int FI = cast<FrameIndexSDNode>(RemPtr)->getIndex();
  MachinePointerInfo PtrInfo =
      MachinePointerInfo::getFixedStack(DAG.getMachineFunction(), FI);
  SDValue Rem = DAG.getLoad(MVT::i32, DL, CallInfo.second, RemPtr, PtrInfo);
  return DAG.getMergeValues({CallInfo.first, Rem}, DL);
}

SDValue RISCCTargetLowering::lowerGlobalAddress(SDValue Op,
                                                SelectionDAG &DAG) const {
  auto *N = cast<GlobalAddressSDNode>(Op);
  SDLoc DL(Op);
  const MVT VT = STI.getXLenVT();
  // Share one global base for nearby native word accesses. Keep the offset
  // visible so instruction selection can fold it into LD/ST.
  int64_t Offset = N->getOffset();
  bool UseDisplacement = STI.isLegalWordOffset(Offset);
  int64_t BaseOffset = UseDisplacement ? 0 : Offset;
  SDValue Base;
  if (STI.isRC32()) {
    Type *WordTy = Type::getInt32Ty(*DAG.getContext());
    Constant *Address = ConstantExpr::getPtrToInt(
        const_cast<GlobalValue *>(N->getGlobal()), WordTy);
    if (BaseOffset)
      Address = ConstantExpr::getAdd(
          Address, ConstantInt::getSigned(WordTy, BaseOffset));
    SDValue Pool = DAG.getConstantPool(Address, MVT::i32, Align(4));
    Base = loadRC32Literal(Pool, DL, DAG);
  } else {
    SDValue Target = DAG.getTargetGlobalAddress(N->getGlobal(), DL, VT,
                                                BaseOffset, RISCCII::MO_None);
    Base = DAG.getNode(RISCCISD::Wrapper, DL, VT, Target);
  }
  return UseDisplacement && Offset
             ? DAG.getNode(ISD::ADD, DL, VT, Base,
                           DAG.getConstant(APInt(VT.getSizeInBits(), Offset,
                                                 /*isSigned=*/true),
                                           DL, VT))
             : Base;
}

SDValue RISCCTargetLowering::lowerGlobalTLSAddress(SDValue Op,
                                                   SelectionDAG &DAG) const {
  const auto *N = cast<GlobalAddressSDNode>(Op);
  const GlobalValue *GV = N->getGlobal();
  SDLoc DL(Op);
  if (STI.isNano()) {
    DAG.getContext()->diagnose(DiagnosticInfoUnsupported(
        DAG.getMachineFunction().getFunction(),
        "RISC-C Nano does not support thread-local storage", DL.getDebugLoc()));
    return DAG.getPOISON(Op.getValueType());
  }
  TLSModel::Model Model = getTargetMachine().getTLSModel(GV);
  // Clang leaves an external TLS declaration non-DSO-local even in a static
  // executable, so TargetMachine classifies it as InitialExec.  There is no
  // GOT or dynamic loader on RISC-C; both static classifications use this
  // one local-exec sequence and the final link verifies the TLS symbol.
  if (Model != TLSModel::LocalExec && Model != TLSModel::InitialExec) {
    DAG.getContext()->diagnose(DiagnosticInfoUnsupported(
        DAG.getMachineFunction().getFunction(),
        "RISC-C supports only static local-exec TLS", DL.getDebugLoc()));
    return DAG.getPOISON(Op.getValueType());
  }
  EVT PointerVT = getPointerTy(DAG.getDataLayout());
  SDValue ContextSymbol =
      DAG.getExternalSymbol("__riscc_current_context", PointerVT);
  SDValue ContextAddress = lowerExternalSymbol(ContextSymbol, DAG);
  SDValue Base = DAG.getLoad(PointerVT, DL, DAG.getEntryNode(), ContextAddress,
                             MachinePointerInfo(), Align(STI.isRC32() ? 4 : 2),
                             MachineMemOperand::MOInvariant);
  if (STI.isRC32()) {
    auto *Symbol = RISCCConstantPoolSymbol::Create(*DAG.getContext(), GV,
                                                   /*IsTPOFF=*/true);
    SDValue Pool = DAG.getTargetConstantPool(Symbol, MVT::i32, Align(4));
    SDValue Offset = loadRC32Literal(Pool, DL, DAG);
    return DAG.getNode(ISD::ADD, DL, MVT::i32, Base, Offset);
  }

  SDValue Offset = DAG.getTargetGlobalAddress(
      GV, DL, Op.getValueType(), N->getOffset(), RISCCII::MO_TPOFF);
  Offset = DAG.getNode(RISCCISD::Wrapper, DL, Op.getValueType(), Offset);
  return DAG.getNode(ISD::ADD, DL, Op.getValueType(), Base, Offset);
}

SDValue RISCCTargetLowering::lowerExternalSymbol(SDValue Op,
                                                 SelectionDAG &DAG) const {
  auto *N = cast<ExternalSymbolSDNode>(Op);
  if (STI.isRC32()) {
    SDLoc DL(Op);
    auto *Symbol =
        RISCCConstantPoolSymbol::Create(*DAG.getContext(), N->getSymbol());
    SDValue Pool = DAG.getTargetConstantPool(Symbol, MVT::i32, Align(4));
    return loadRC32Literal(Pool, DL, DAG);
  }
  SDValue T = DAG.getTargetExternalSymbol(N->getSymbol(), Op.getValueType(),
                                          RISCCII::MO_None);
  return DAG.getNode(RISCCISD::Wrapper, SDLoc(Op), Op.getValueType(), T);
}

SDValue RISCCTargetLowering::lowerBlockAddress(SDValue Op,
                                               SelectionDAG &DAG) const {
  auto *N = cast<BlockAddressSDNode>(Op);
  if (STI.isRC32()) {
    LLVMContext &Context = *DAG.getContext();
    Type *WordTy = Type::getInt32Ty(Context);
    Constant *Address = ConstantExpr::getPtrToInt(
        const_cast<BlockAddress *>(N->getBlockAddress()), WordTy);
    SDLoc DL(Op);
    SDValue Pool = DAG.getConstantPool(Address, MVT::i32, Align(4));
    return loadRC32Literal(Pool, DL, DAG);
  }
  SDValue T = DAG.getTargetBlockAddress(N->getBlockAddress(), Op.getValueType(),
                                        0, RISCCII::MO_None);
  return DAG.getNode(RISCCISD::Wrapper, SDLoc(Op), Op.getValueType(), T);
}

bool RISCCTargetLowering::isLegalAddressingMode(const DataLayout &DL,
                                                const AddrMode &AM, Type *Ty,
                                                unsigned,
                                                Instruction *I) const {
  if (AM.BaseGV || AM.ScalableOffset || AM.Scale < 0 || AM.Scale > 1)
    return false;
  const bool NativeWord =
      Ty->isSized() && !Ty->isVectorTy() &&
      DL.getTypeSizeInBits(Ty) == STI.getXLenVT().getSizeInBits();
  // Only native word loads have a register-indexed form (LDX).
  if (AM.HasBaseReg && AM.Scale)
    return NativeWord && isa_and_nonnull<LoadInst>(I) && AM.BaseOffs == 0;
  if (!AM.HasBaseReg && !AM.Scale)
    return false;
  // Byte/halfword operations take a plain register address.
  if (!NativeWord)
    return AM.BaseOffs == 0;
  return STI.isLegalWordOffset(AM.BaseOffs);
}

bool RISCCTargetLowering::isDesirableToCommuteWithShift(
    const SDNode *N, CombineLevel Level) const {
  if (TargetLowering::isDesirableToCommuteWithShift(N, Level))
    return true;
  // Reuse an existing scaled index even when the unscaled sum is also live.
  // For example, a[i] and a[i + 1] can share the shift of i.
  SDValue Sum = N->getOperand(0);
  if (N->getOpcode() != ISD::SHL || Sum.getOpcode() != ISD::ADD ||
      !isa<ConstantSDNode>(N->getOperand(1)) ||
      !isa<ConstantSDNode>(Sum.getOperand(1)))
    return false;
  SDValue Index = Sum.getOperand(0);
  for (const SDNode *User : Index->users())
    if (User->getOpcode() == ISD::SHL && User->getOperand(0) == Index &&
        User->getOperand(1) == N->getOperand(1))
      return true;
  return false;
}

bool RISCCTargetLowering::isLegalAddImmediate(int64_t Imm) const {
  return isInt<8>(Imm);
}

bool RISCCTargetLowering::isLegalICmpImmediate(int64_t Imm) const {
  return Imm == 0 || (!STI.isNano() && isInt<8>(Imm));
}

bool RISCCTargetLowering::shouldConvertConstantLoadToIntImm(const APInt &,
                                                            Type *Ty) const {
  // Native constants need at most LDI16 or LDPC. Loading through the source
  // address costs another instruction, or byte assembly for unaligned strings.
  return Ty->isIntegerTy() &&
         Ty->getIntegerBitWidth() <= STI.getXLenVT().getSizeInBits();
}

static bool canCompareImmediate(ISD::CondCode CC, int64_t Value, bool IsNano) {
  if (CC == ISD::SETEQ || CC == ISD::SETNE)
    return Value == 0 || (!IsNano && isInt<8>(Value));
  return (Value == 0 && (CC == ISD::SETLT || CC == ISD::SETGE)) ||
         (Value == -1 && (CC == ISD::SETGT || CC == ISD::SETLE));
}

// (x & (2^n - 1)) == x tests whether x fits in n unsigned bits. Comparing
// the range directly avoids masking a temporary and then comparing it to x.
static void simplifyMaskedComparison(SDValue &LHS, SDValue &RHS,
                                     ISD::CondCode &CC) {
  if (CC != ISD::SETEQ && CC != ISD::SETNE)
    return;
  for (unsigned Side = 0; Side != 2; ++Side) {
    SDValue Masked = Side ? RHS : LHS;
    SDValue Value = Side ? LHS : RHS;
    if (Masked.getOpcode() != ISD::AND || !Masked.hasOneUse() ||
        Masked.getOperand(0) != Value)
      continue;
    auto *Mask = dyn_cast<ConstantSDNode>(Masked.getOperand(1));
    if (!Mask || !Mask->getAPIntValue().isMask())
      continue;
    LHS = Value;
    RHS = Masked.getOperand(1);
    CC = CC == ISD::SETEQ ? ISD::SETULE : ISD::SETUGT;
    return;
  }
}

// CMPI followed by a sign branch replaces a materialized bound and SLT when
// subtraction cannot overflow. Check the entire value range, not just its sign.
static bool useSubtractionSignTest(SDValue Value, int64_t &Immediate,
                                  ISD::CondCode &CC, SelectionDAG &DAG) {
  // For two nonnegative operands unsigned and signed order agree, and
  // subtraction cannot overflow. Reject high-bit bounds before incrementing
  // so an unsigned maximum cannot wrap to zero.
  if (ISD::isUnsignedIntSetCC(CC)) {
    if (!DAG.getMachineFunction().getFunction().hasOptSize() || Immediate < 0)
      return false;
    int64_t Bound = Immediate + (CC == ISD::SETULE || CC == ISD::SETUGT);
    if (!isInt<8>(Bound) || !DAG.computeKnownBits(Value).isNonNegative())
      return false;
    Immediate = Bound;
    CC = CC == ISD::SETULT || CC == ISD::SETULE ? ISD::SETLT : ISD::SETGE;
    return true;
  }
  if (!ISD::isSignedIntSetCC(CC))
    return false;
  APInt Bound(Value.getValueSizeInBits(), Immediate, true);
  if (CC == ISD::SETLE || CC == ISD::SETGT) {
    if (Bound.isMaxSignedValue())
      return false;
    ++Bound;
  }
  if (!Bound.isSignedIntN(8))
    return false;
  // Two sign bits leave enough headroom for any signed-byte immediate.
  // KnownBits additionally proves asymmetric ranges, such as nonnegative x.
  if (DAG.ComputeNumSignBits(Value) == 1) {
    KnownBits Known = DAG.computeKnownBits(Value);
    bool MinOverflow, MaxOverflow;
    (void)Known.getSignedMinValue().ssub_ov(Bound, MinOverflow);
    (void)Known.getSignedMaxValue().ssub_ov(Bound, MaxOverflow);
    if (MinOverflow || MaxOverflow)
      return false;
  }
  Immediate = Bound.getSExtValue();
  CC = CC == ISD::SETLT || CC == ISD::SETLE ? ISD::SETLT : ISD::SETGE;
  return true;
}

SDValue RISCCTargetLowering::lowerBRCC(SDValue Op, SelectionDAG &DAG) const {
  SDLoc DL(Op);
  SDValue LHS = Op.getOperand(2);
  SDValue RHS = Op.getOperand(3);
  ISD::CondCode CC = cast<CondCodeSDNode>(Op.getOperand(1))->get();
  simplifyMaskedComparison(LHS, RHS, CC);
  if (isa<ConstantSDNode>(LHS) && !isa<ConstantSDNode>(RHS)) {
    std::swap(LHS, RHS);
    CC = ISD::getSetCCSwappedOperands(CC);
  }
  if (auto *C = dyn_cast<ConstantSDNode>(RHS)) {
    int64_t Immediate = C->getSExtValue();
    bool CanCompare = canCompareImmediate(CC, Immediate, STI.isNano());
    if (!CanCompare && !STI.isNano())
      CanCompare = useSubtractionSignTest(LHS, Immediate, CC, DAG);
    if (CanCompare) {
      // Move a single tested bit into the sign position instead of loading a
      // mask and ANDing it. Keep cheap byte masks and shared results intact.
      if (Immediate == 0 && (CC == ISD::SETEQ || CC == ISD::SETNE) &&
          STI.hasWideShift() && !STI.isNano() && LHS.getOpcode() == ISD::AND &&
          LHS.hasOneUse()) {
        // Multi-bit shifts can be iterative. For speed, only replace the
        // mask load and AND when a single shift step suffices.
        unsigned Limit =
            DAG.getMachineFunction().getFunction().hasOptSize() ? 8 : 1;
        auto *Mask = dyn_cast<ConstantSDNode>(LHS.getOperand(1));
        if (Mask && Mask->getAPIntValue().isPowerOf2() &&
            !Mask->getAPIntValue().isIntN(8) &&
            Mask->getAPIntValue().countl_zero() <= Limit) {
          auto VT = STI.getXLenVT();
          LHS = DAG.getNode(ISD::SHL, DL, VT, LHS.getOperand(0),
                            DAG.getConstant(Mask->getAPIntValue().countl_zero(),
                                            DL, VT));
          CC = CC == ISD::SETEQ ? ISD::SETGE : ISD::SETLT;
        }
      }
      // A sign-only test does not need the numerical value of a sign
      // extension. Move its sign bit to the native sign position and leave
      // it there. Keep shared extensions intact and avoid long shift chains
      // on one-bit-shift profiles.
      bool Negative = (Immediate == 0 && CC == ISD::SETLT) ||
                      (Immediate == -1 && CC == ISD::SETLE);
      bool Nonnegative = (Immediate == 0 && CC == ISD::SETGE) ||
                         (Immediate == -1 && CC == ISD::SETGT);
      if (STI.hasWideShift() && LHS.getOpcode() == ISD::SIGN_EXTEND_INREG &&
          LHS.hasOneUse() && (Negative || Nonnegative)) {
        unsigned Width =
            cast<VTSDNode>(LHS.getOperand(1))->getVT().getSizeInBits();
        unsigned XLen = STI.getXLenVT().getSizeInBits();
        LHS = DAG.getNode(ISD::SHL, DL, STI.getXLenVT(), LHS.getOperand(0),
                          DAG.getConstant(XLen - Width, DL, STI.getXLenVT()));
        CC = Negative ? ISD::SETLT : ISD::SETGE;
        Immediate = 0;
      }
      return DAG.getNode(
          RISCCISD::BR_CC_IMM, DL, MVT::Other, Op.getOperand(0), LHS,
          DAG.getTargetConstant(
              APInt(STI.getXLenVT().getSizeInBits(), Immediate, true), DL,
              STI.getXLenVT()),
          DAG.getTargetConstant(CC, DL, MVT::i16), Op.getOperand(4));
    }
  }
  return DAG.getNode(RISCCISD::BR_CC, DL, MVT::Other, Op.getOperand(0), LHS,
                     RHS, DAG.getTargetConstant(CC, DL, MVT::i16),
                     Op.getOperand(4));
}

SDValue RISCCTargetLowering::lowerSETCC(SDValue Op, SelectionDAG &DAG) const {
  SDLoc DL(Op);
  SDValue LHS = Op.getOperand(0);
  SDValue RHS = Op.getOperand(1);
  ISD::CondCode CC = cast<CondCodeSDNode>(Op.getOperand(2))->get();
  simplifyMaskedComparison(LHS, RHS, CC);
  bool IsEquality = CC == ISD::SETEQ || CC == ISD::SETNE;
  if (IsEquality && isa<ConstantSDNode>(LHS) && !isa<ConstantSDNode>(RHS))
    std::swap(LHS, RHS);
  if (IsEquality) {
    if (auto *C = dyn_cast<ConstantSDNode>(RHS);
        C && isUInt<8>(C->getZExtValue())) {
      return DAG.getNode(
          RISCCISD::SET_CC_IMM, DL, STI.getXLenVT(), LHS,
          DAG.getTargetConstant(C->getZExtValue(), DL, STI.getXLenVT()),
          DAG.getTargetConstant(CC, DL, MVT::i16));
    }
  }
  return DAG.getNode(RISCCISD::SET_CC, DL, STI.getXLenVT(), LHS, RHS,
                     DAG.getTargetConstant(CC, DL, MVT::i16));
}

SDValue RISCCTargetLowering::lowerSELECTCC(SDValue Op,
                                           SelectionDAG &DAG) const {
  SDLoc DL(Op);
  SDValue LHS = Op.getOperand(0), RHS = Op.getOperand(1);
  ISD::CondCode CC = cast<CondCodeSDNode>(Op.getOperand(4))->get();
  simplifyMaskedComparison(LHS, RHS, CC);
  if (isa<ConstantSDNode>(LHS) && !isa<ConstantSDNode>(RHS)) {
    std::swap(LHS, RHS);
    CC = ISD::getSetCCSwappedOperands(CC);
  }
  // A power-of-two difference needs only a shifted boolean and an immediate
  // add. Account for every shift step, since multi-bit shifts can be iterative,
  // before replacing a control-flow diamond with arithmetic.
  if (auto *True = dyn_cast<ConstantSDNode>(Op.getOperand(2))) {
    if (auto *False = dyn_cast<ConstantSDNode>(Op.getOperand(3))) {
      APInt Base = False->getAPIntValue();
      APInt Difference = True->getAPIntValue() - Base;
      ISD::CondCode MathCC = CC;
      if (!Difference.isPowerOf2()) {
        Base = True->getAPIntValue();
        Difference = -Difference;
        MathCC = ISD::getSetCCInverse(CC, LHS.getValueType());
      }
      if (Difference.isPowerOf2() && Base.isSignedIntN(8)) {
        unsigned Shift = Difference.logBase2();
        bool Equality = MathCC == ISD::SETEQ || MathCC == ISD::SETNE;
        bool Invert = MathCC == ISD::SETLE || MathCC == ISD::SETGE ||
                      MathCC == ISD::SETULE || MathCC == ISD::SETUGE;
        auto *Bound = dyn_cast<ConstantSDNode>(RHS);
        unsigned CompareCost = Equality ? 3 - (Bound && Bound->isZero())
                                        : 1 + Invert + bool(Bound);
        if (Bound && !Bound->getAPIntValue().isIntN(8))
          CompareCost += Equality ? 2 : 1;
        if (STI.isNano() && ISD::isSignedIntSetCC(MathCC))
          CompareCost += 4; // Bias both operands before unsigned comparison.
        unsigned MathCost = CompareCost + Shift + !Base.isZero();
        // A select often needs just a compare, a branch and two loads. If
        // both constants are negative, materializing the first also needs
        // an adjustment. Size builds keep equal-cost forms available for
        // branch merging; speed builds can avoid the conditional branch.
        unsigned SelectCost = 4 + (True->getAPIntValue().isNegative() &&
                                   False->getAPIntValue().isNegative());
        if (MathCost < SelectCost ||
            (MathCost == SelectCost &&
             !DAG.getMachineFunction().getFunction().hasOptSize())) {
          EVT VT = Op.getValueType();
          SDValue Condition = DAG.getSetCC(DL, VT, LHS, RHS, MathCC);
          if (Condition.getOpcode() == ISD::SETCC)
            Condition = lowerSETCC(Condition, DAG);
          if (Shift) {
            if (STI.hasWideShift() && Shift > 1)
              Condition = DAG.getNode(RISCCISD::SHL, DL, VT, Condition,
                                      DAG.getConstant(Shift, DL, VT));
            else
              for (unsigned I = 0; I != Shift; ++I)
                Condition = DAG.getNode(ISD::ADD, DL, VT, Condition, Condition);
          }
          return DAG.getNode(ISD::ADD, DL, VT, Condition,
                             DAG.getConstant(Base, DL, VT));
        }
      }
    }
  }
  unsigned Opcode = RISCCISD::SELECT_CC;
  if (auto *C = dyn_cast<ConstantSDNode>(RHS);
      C && canCompareImmediate(CC, C->getSExtValue(), STI.isNano())) {
    Opcode = RISCCISD::SELECT_CC_IMM;
    RHS = DAG.getTargetConstant(C->getAPIntValue(), DL, STI.getXLenVT());
  }
  return DAG.getNode(Opcode, DL, Op.getValueType(), LHS, RHS, Op.getOperand(2),
                     Op.getOperand(3), DAG.getTargetConstant(CC, DL, MVT::i16));
}

//===----------------------------------------------------------------------===//
// Calling convention lowering
//===----------------------------------------------------------------------===//

template <typename ArgT>
static std::pair<MVT, CCValAssign::LocInfo> getArgumentLocation(const ArgT &Arg,
                                                                MVT SlotVT) {
  if (Arg.VT != MVT::i1 && Arg.VT != MVT::i8 &&
      !(SlotVT == MVT::i32 && Arg.VT == MVT::i16))
    return {Arg.VT, CCValAssign::Full};

  if (Arg.VT == MVT::i1 || Arg.Flags.isZExt())
    return {SlotVT, CCValAssign::ZExt};
  if (Arg.Flags.isSExt())
    return {SlotVT, CCValAssign::SExt};
  return {SlotVT, CCValAssign::AExt};
}

template <typename ArgT>
static void analyzeArguments(CCState &State, SmallVectorImpl<CCValAssign> &Locs,
                             const SmallVectorImpl<ArgT> &Args, MVT SlotVT,
                             unsigned NumArgRegs) {
  static const MCPhysReg ArgRegs[] = {RISCC::R1, RISCC::R2, RISCC::R3,
                                      RISCC::R4, RISCC::R5, RISCC::R6};
  assert(NumArgRegs >= 3 && NumArgRegs <= std::size(ArgRegs));
  unsigned NextReg = 0;
  bool OnStack = false;

  for (unsigned I = 0; I < Args.size();) {
    if (Args[I].Flags.isByVal())
      report_fatal_error("RISC-C does not support byval arguments");
    unsigned ArgEnd = I + 1;
    while (ArgEnd < Args.size() &&
           Args[ArgEnd].OrigArgIndex == Args[I].OrigArgIndex)
      ++ArgEnd;
    const unsigned NumParts = ArgEnd - I;
    const bool UseRegisters = !Args[I].Flags.isVarArg() && !OnStack &&
                              NextReg + NumParts <= NumArgRegs;
    if (!UseRegisters)
      OnStack = true;
    for (; I != ArgEnd; ++I) {
      auto [LocVT, LocInfo] = getArgumentLocation(Args[I], SlotVT);
      if (UseRegisters) {
        MCRegister R = State.AllocateReg(ArgRegs[NextReg++]);
        Locs.push_back(CCValAssign::getReg(I, Args[I].VT, R, LocVT, LocInfo));
      } else if (SlotVT == MVT::i32)
        CC_RISCC32_Stack(I, Args[I].VT, LocVT, LocInfo, Args[I].Flags,
                         Args[I].OrigTy, State);
      else
        CC_RISCC_Stack(I, Args[I].VT, LocVT, LocInfo, Args[I].Flags,
                       Args[I].OrigTy, State);
    }
  }
}

static bool isExpandedMulLibcall(const TargetLowering::CallLoweringInfo &CLI,
                                 MVT SlotVT) {
  const auto *Callee = dyn_cast<ExternalSymbolSDNode>(CLI.Callee);
  StringRef Name = SlotVT == MVT::i32 ? "__muldi3" : "__mulsi3";
  if (!Callee || StringRef(Callee->getSymbol()) != Name ||
      CLI.Outs.size() != 4)
    return false;

  for (const auto [I, Arg] : enumerate(CLI.Outs))
    if (Arg.VT != SlotVT || Arg.OrigArgIndex != I || Arg.PartOffset != 0)
      return false;
  return true;
}

static SDValue unpackArgument(SDValue Value, const CCValAssign &VA,
                              const SDLoc &DL, SelectionDAG &DAG) {
  if (VA.getLocInfo() == CCValAssign::SExt)
    Value = DAG.getNode(ISD::AssertSext, DL, VA.getLocVT(), Value,
                        DAG.getValueType(VA.getValVT()));
  else if (VA.getLocInfo() == CCValAssign::ZExt)
    Value = DAG.getNode(ISD::AssertZext, DL, VA.getLocVT(), Value,
                        DAG.getValueType(VA.getValVT()));
  if (VA.getLocInfo() != CCValAssign::Full)
    Value = DAG.getNode(ISD::TRUNCATE, DL, VA.getValVT(), Value);
  return Value;
}

SDValue RISCCTargetLowering::LowerFormalArguments(
    SDValue Chain, CallingConv::ID CC, bool IsVarArg,
    const SmallVectorImpl<ISD::InputArg> &Ins, const SDLoc &DL,
    SelectionDAG &DAG, SmallVectorImpl<SDValue> &InVals) const {
  if (CC != CallingConv::C && CC != CallingConv::Fast)
    report_fatal_error("unsupported RISC-C calling convention");
  SmallVector<CCValAssign, 16> Locs;
  CCState State(CC, IsVarArg, DAG.getMachineFunction(), Locs,
                *DAG.getContext());
  MachineFunction &MF = DAG.getMachineFunction();
  analyzeArguments(State, Locs, Ins, STI.getXLenVT(),
                   getRISCCArgumentRegisterCount(MF.getFunction(), STI));
  if (STI.isNano()) {
    Register ReturnAddress =
        MF.addLiveIn(RISCC::R7, &RISCC::GPRNanoCallerRegClass);
    MF.getInfo<RISCCMachineFunctionInfo>()->setReturnAddressReg(ReturnAddress);
  }

  for (const CCValAssign &VA : Locs) {
    SDValue V;
    if (VA.isRegLoc()) {
      Register VR = MF.getRegInfo().createVirtualRegister(STI.getGPRClass());
      MF.getRegInfo().addLiveIn(VA.getLocReg(), VR);
      // Generic argument legalization can already have promoted VA's value
      // type. Retain the original ABI extension after DAG assertions vanish.
      const ISD::InputArg &Arg = Ins[VA.getValNo()];
      if (Arg.PartOffset == 0 && Arg.ArgVT.isInteger() &&
          !Arg.ArgVT.isVector() &&
          Arg.ArgVT.getSizeInBits() < VA.getLocVT().getSizeInBits() &&
          (Arg.Flags.isSExt() || Arg.Flags.isZExt()))
        MF.getInfo<RISCCMachineFunctionInfo>()->addArgumentExtension(
            VA.getLocReg(), Arg.ArgVT.getSizeInBits(), Arg.Flags.isSExt());
      V = DAG.getCopyFromReg(Chain, DL, VR, VA.getLocVT());
    } else {
      int FI = MF.getFrameInfo().CreateFixedObject(STI.getSlotSize(),
                                                   VA.getLocMemOffset(), true);
      SDValue Addr = DAG.getFrameIndex(FI, STI.getXLenVT());
      V = DAG.getLoad(VA.getLocVT(), DL, Chain, Addr,
                      MachinePointerInfo::getFixedStack(MF, FI));
    }
    InVals.push_back(unpackArgument(V, VA, DL, DAG));
  }
  MachineFrameInfo &FrameInfo = MF.getFrameInfo();
  if (IsVarArg && FrameInfo.hasVAStart()) {
    // The varargs area begins after the fixed stack arguments.
    int VarArgsFI = FrameInfo.CreateFixedObject(STI.getSlotSize(),
                                                State.getStackSize(), true);
    MF.getInfo<RISCCMachineFunctionInfo>()->setVarArgsFrameIndex(VarArgsFI);
  }
  return Chain;
}

bool RISCCTargetLowering::mayBeEmittedAsTailCall(const CallInst *Call) const {
  return Call->isTailCall() &&
         !Call->getFunction()->hasFnAttribute("interrupt");
}

// A sibling call restores the entry SP before jumping. Reuse a stack argument
// only when its complete outgoing slot is already the same immutable incoming
// slot. Do not look through extensions or arithmetic: matching the low bits is
// not enough to satisfy the callee's native-width ABI value.
static bool matchesIncomingStackArgument(SDValue Arg, const CCValAssign &VA,
                                         SelectionDAG &DAG) {
  MachineFunction &MF = DAG.getMachineFunction();
  const auto &STI = MF.getSubtarget<RISCCSubtarget>();
  if (VA.getLocInfo() != CCValAssign::Full ||
      VA.getLocVT() != STI.getXLenVT() || Arg.getValueType() != VA.getLocVT())
    return false;

  int FI;
  if (auto *Load = dyn_cast<LoadSDNode>(Arg)) {
    if (!Load->isUnindexed() || Load->isVolatile() || Load->isAtomic() ||
        Load->getExtensionType() != ISD::NON_EXTLOAD ||
        Load->getMemoryVT() != VA.getLocVT())
      return false;
    const auto *Frame = dyn_cast<FrameIndexSDNode>(Load->getBasePtr());
    if (!Frame)
      return false;
    FI = Frame->getIndex();
  } else if (Arg.getOpcode() == ISD::CopyFromReg) {
    // The entry block may already have been selected when the tail call is
    // in another block. Accept only an unmodified native stack load there.
    Register Reg = cast<RegisterSDNode>(Arg.getOperand(1))->getReg();
    if (!Reg.isVirtual())
      return false;
    const MachineInstr *Def = MF.getRegInfo().getVRegDef(Reg);
    TypeSize Bytes = TypeSize::getZero();
    if (!Def ||
        STI.getInstrInfo()->isLoadFromStackSlot(*Def, FI, Bytes) != Reg ||
        Bytes != VA.getLocVT().getStoreSize())
      return false;
  } else {
    return false;
  }
  const MachineFrameInfo &MFI = MF.getFrameInfo();
  return MFI.isFixedObjectIndex(FI) && MFI.isImmutableObjectIndex(FI) &&
         MFI.getObjectOffset(FI) == VA.getLocMemOffset() &&
         MFI.getObjectSize(FI) == STI.getSlotSize();
}

static bool canTailCallFastCC(const TargetLowering::CallLoweringInfo &CLI,
                              const MachineFunction &MF) {
  const Function &Caller = MF.getFunction();
  const auto &STI = MF.getSubtarget<RISCCSubtarget>();
  if (Caller.getCallingConv() != CallingConv::C ||
      CLI.CallConv != CallingConv::Fast || !Caller.hasOptSize() ||
      STI.isNano() || Caller.hasFnAttribute(Attribute::Naked) ||
      Caller.hasStructRetAttr() || !CLI.CB)
    return false;

  const auto *Address = dyn_cast<GlobalAddressSDNode>(CLI.Callee);
  const Function *Callee = CLI.CB->getCalledFunction();
  if (!Address || Address->getOffset() || !Callee ||
      Address->getGlobal() != Callee ||
      Callee->getCallingConv() != CLI.CallConv ||
      Callee->hasFnAttribute("interrupt") ||
      Callee->hasFnAttribute(Attribute::Naked))
    return false;

  // C and fastcc share argument assignment, RetCC and the public preserved
  // mask. Private argument registers change that mask even if no value was
  // assigned to R4..R6. Link selection is independent of CC; LowerCall
  // already transfers the incoming link to the callee's S3 or S7 as needed.
  if (getRISCCArgumentRegisterCount(Caller, STI) != 3 ||
      getRISCCArgumentRegisterCount(*Callee, STI) != 3 ||
      Callee->hasStructRetAttr())
    return false;
  // A void wrapper may discard a scalar in the public caller-clobbered R1.
  if (Caller.getReturnType()->isVoidTy() && CLI.CB->use_empty() &&
      (Callee->getReturnType()->isPointerTy() ||
       (Callee->getReturnType()->isIntegerTy() &&
        Callee->getReturnType()->getIntegerBitWidth() <=
            STI.getXLenVT().getSizeInBits())))
    return true;
  if (Caller.getReturnType() != Callee->getReturnType())
    return false;
  for (auto Kind : {Attribute::SExt, Attribute::ZExt})
    if (Caller.hasRetAttribute(Kind) != Callee->hasRetAttribute(Kind))
      return false;
  return true;
}

static bool
isEligibleForSiblingCall(const TargetLowering::CallLoweringInfo &CLI,
                         const MachineFunction &MF, unsigned StackBytes,
                         ArrayRef<CCValAssign> Locs) {
  const Function &Caller = MF.getFunction();
  if (CLI.IsVarArg || Caller.isVarArg())
    return false;
  // A public caller's epilogue can restore R4..R6 after argument setup.
  // Keep extended-register private calls as ordinary calls for now.
  if (llvm::any_of(Locs, [](const CCValAssign &VA) {
        return VA.isRegLoc() &&
               (VA.getLocReg() == RISCC::R4 || VA.getLocReg() == RISCC::R5 ||
                VA.getLocReg() == RISCC::R6);
      }))
    return false;
  if (CLI.CallConv != Caller.getCallingConv() && !canTailCallFastCC(CLI, MF))
    return false;
  if ((CLI.RetTy != Caller.getReturnType() &&
       !Caller.getReturnType()->isVoidTy()) ||
      Caller.hasFnAttribute("interrupt"))
    return false;
  // An indirect sibling target must survive callee-save restoration and the
  // epilogue's r0 scratch use. Keep it in caller-saved r3 when no argument
  // occupies that register. Three-register argument lists still use a call.
  if (!isa<GlobalAddressSDNode, ExternalSymbolSDNode>(CLI.Callee) &&
      llvm::any_of(Locs, [](const CCValAssign &VA) {
        return VA.isRegLoc() && VA.getLocReg() == RISCC::R3;
      }))
    return false;
  if (llvm::any_of(CLI.Outs, [](const ISD::OutputArg &Arg) {
        return Arg.Flags.isByVal() || Arg.Flags.isSRet() || Arg.Flags.isNest();
      }))
    return false;

  if (StackBytes) {
    for (const CCValAssign &VA : Locs)
      if (VA.isMemLoc() && !matchesIncomingStackArgument(
                               CLI.OutVals[VA.getValNo()], VA, CLI.DAG))
        return false;
  }

  return true;
}

static MCRegister getDirectCalleeLink(SDValue Callee) {
  if (auto *Address = dyn_cast<GlobalAddressSDNode>(Callee))
    if (auto *F = dyn_cast<Function>(Address->getGlobal()))
      return getRISCCMainlineLinkRegister(*F);
  return RISCC::S3;
}

static bool isSRegPreservingCall(SDValue Callee) {
  const auto *Symbol = dyn_cast<ExternalSymbolSDNode>(Callee);
  return Symbol && Symbol->getTargetFlags() == RISCCII::MO_SREG_PRESERVING_CALL;
}

static void copyMainlineLink(SelectionDAG &DAG, const SDLoc &DL, Register From,
                             Register To, MVT VT, SDValue &Chain,
                             SDValue &Glue) {
  // S registers cannot copy directly to one another. Route the link through
  // r0 so normal COPY expansion emits one MFS and one MTS.
  SDValue Link = DAG.getCopyFromReg(Chain, DL, From, VT, Glue);
  Chain = Link.getValue(1);
  Glue = Link.getValue(2);
  Chain = DAG.getCopyToReg(Chain, DL, RISCC::R0, Link, Glue);
  Glue = Chain.getValue(1);

  Link = DAG.getCopyFromReg(Chain, DL, RISCC::R0, VT, Glue);
  Chain = Link.getValue(1);
  Glue = Link.getValue(2);
  Chain = DAG.getCopyToReg(Chain, DL, To, Link, Glue);
  Glue = Chain.getValue(1);
}

SDValue RISCCTargetLowering::LowerCall(CallLoweringInfo &CLI,
                                       SmallVectorImpl<SDValue> &InVals) const {
  if (CLI.CallConv != CallingConv::C && CLI.CallConv != CallingConv::Fast)
    report_fatal_error("unsupported RISC-C calling convention");
  SelectionDAG &DAG = CLI.DAG;
  SDLoc DL = CLI.DL;
  MachineFunction &MF = DAG.getMachineFunction();
  auto &FuncInfo = *MF.getInfo<RISCCMachineFunctionInfo>();
  bool PreservesSRegs = !STI.isNano() && isSRegPreservingCall(CLI.Callee);
  SmallVector<CCValAssign, 16> Locs;
  CCState State(CLI.CallConv, CLI.IsVarArg, MF, Locs, *DAG.getContext());
  SmallVector<ISD::OutputArg, 16> Args(CLI.Outs.begin(), CLI.Outs.end());
  // Type legalization expands a double-width multiply into four native values
  // without retaining its two source-argument groups. Recreate the groups so
  // __mulsi3 (RC16) and __muldi3 (RC32) use the normal no-split C ABI.
  if (isExpandedMulLibcall(CLI, STI.getXLenVT())) {
    Args[1].OrigArgIndex = 0;
    Args[2].OrigArgIndex = Args[3].OrigArgIndex = 1;
  }
  unsigned NumArgRegs = 3;
  if (auto *Address = dyn_cast<GlobalAddressSDNode>(CLI.Callee))
    if (auto *F = dyn_cast<Function>(Address->getGlobal()))
      NumArgRegs = getRISCCArgumentRegisterCount(*F, STI);
  analyzeArguments(State, Locs, Args, STI.getXLenVT(), NumArgRegs);
  unsigned NumBytes = State.getStackSize();
  if (!STI.isRC32() && NumBytes > 0xffff)
    report_fatal_error(
        "RISC-C outgoing call frame exceeds the 16-bit address space");

  if (CLI.IsTailCall)
    CLI.IsTailCall = isEligibleForSiblingCall(CLI, MF, NumBytes, Locs);
  if (!CLI.IsTailCall && CLI.CB && CLI.CB->isMustTailCall())
    report_fatal_error("failed to lower a mandatory RISC-C tail call");

  SDValue Chain = CLI.Chain;
  if (!CLI.IsTailCall) {
    MF.getFrameInfo().setAdjustsStack(true);
    Chain = DAG.getCALLSEQ_START(Chain, NumBytes, 0, DL);
  }
  SmallVector<std::pair<MCRegister, SDValue>, 4> RegArgs;
  SmallVector<SDValue, 8> Stores;

  for (unsigned I = 0; I != Locs.size(); ++I) {
    const CCValAssign &VA = Locs[I];
    // Eligibility proved that these values already occupy the callee's stack
    // slots relative to the entry SP. Never store them into our current frame.
    if (CLI.IsTailCall && VA.isMemLoc())
      continue;
    SDValue V = CLI.OutVals[I];
    if (VA.getLocInfo() == CCValAssign::SExt)
      V = DAG.getNode(ISD::SIGN_EXTEND, DL, VA.getLocVT(), V);
    else if (VA.getLocInfo() == CCValAssign::ZExt)
      V = DAG.getNode(ISD::ZERO_EXTEND, DL, VA.getLocVT(), V);
    else if (VA.getLocInfo() == CCValAssign::AExt)
      V = DAG.getNode(ISD::ANY_EXTEND, DL, VA.getLocVT(), V);
    if (VA.isRegLoc()) {
      RegArgs.emplace_back(VA.getLocReg(), V);
    } else {
      SDValue SP =
          DAG.getCopyFromReg(Chain, DL, STI.getStackPointer(), STI.getXLenVT());
      SDValue Addr = DAG.getNode(
          ISD::ADD, DL, STI.getXLenVT(), SP,
          DAG.getConstant(VA.getLocMemOffset(), DL, STI.getXLenVT()));
      Stores.push_back(
          DAG.getStore(Chain, DL, V, Addr,
                       MachinePointerInfo::getStack(MF, VA.getLocMemOffset())));
    }
  }
  if (!Stores.empty())
    Chain = DAG.getNode(ISD::TokenFactor, DL, MVT::Other, Stores);
  SDValue Glue;
  for (auto [Reg, V] : RegArgs) {
    Chain = DAG.getCopyToReg(Chain, DL, Reg, V, Glue);
    Glue = Chain.getValue(1);
  }

  MCRegister CalleeLink =
      STI.isNano() ? RISCC::R7 : getDirectCalleeLink(CLI.Callee);
  bool UsesPrivateLink = !STI.isNano() && CalleeLink == RISCC::S7;

  if (CLI.IsTailCall && !STI.isNano()) {
    Register CallerLink = FuncInfo.getReturnAddressReg();
    if (CallerLink != Register(CalleeLink))
      copyMainlineLink(DAG, DL, CallerLink, CalleeLink, STI.getXLenVT(), Chain,
                       Glue);
  }
  if (CLI.IsTailCall && STI.isNano()) {
    Register ReturnAddress = FuncInfo.getReturnAddressReg();
    assert(ReturnAddress && "Nano return address was not initialized");
    SDValue SavedReturnAddress =
        DAG.getCopyFromReg(Chain, DL, ReturnAddress, MVT::i16, Glue);
    Chain = SavedReturnAddress.getValue(1);
    Glue = SavedReturnAddress.getValue(2);
    Chain = DAG.getCopyToReg(Chain, DL, CalleeLink, SavedReturnAddress, Glue);
    Glue = Chain.getValue(1);
  }

  SDValue Callee = CLI.Callee;
  if (auto *G = dyn_cast<GlobalAddressSDNode>(Callee))
    Callee = DAG.getTargetGlobalAddress(G->getGlobal(), DL, STI.getXLenVT(),
                                        G->getOffset(), RISCCII::MO_None);
  else if (auto *E = dyn_cast<ExternalSymbolSDNode>(Callee))
    Callee = DAG.getTargetExternalSymbol(E->getSymbol(), STI.getXLenVT(),
                                         RISCCII::MO_None);
  else if (CLI.IsTailCall) {
    Chain = DAG.getCopyToReg(Chain, DL, RISCC::R3, Callee, Glue);
    Glue = Chain.getValue(1);
    Callee = DAG.getRegister(RISCC::R3, STI.getXLenVT());
  }

  SmallVector<SDValue, 10> Ops{Chain, Callee};
  for (auto [Reg, V] : RegArgs)
    Ops.push_back(DAG.getRegister(Reg, V.getValueType()));
  const auto *TRI = STI.getRegisterInfo();
  const uint32_t *CallMask = PreservesSRegs
                                 ? TRI->getSRegPreservingCallMask()
                                 : TRI->getCallPreservedMask(MF, CLI.CallConv);
  if (NumArgRegs > 3) {
    uint32_t *PrivateMask = MF.allocateRegMask();
    std::copy_n(CallMask, MachineOperand::getRegMaskSize(TRI->getNumRegs()),
                PrivateMask);
    static const MCPhysReg ExtraArgs[] = {RISCC::R4, RISCC::R5, RISCC::R6};
    for (unsigned I = 0; I != NumArgRegs - 3; ++I)
      PrivateMask[ExtraArgs[I] / 32] &= ~(uint32_t(1) << (ExtraArgs[I] % 32));
    CallMask = PrivateMask;
  }
  Ops.push_back(DAG.getRegisterMask(CallMask));
  if (Glue)
    Ops.push_back(Glue);
  unsigned CallOpcode =
      CLI.IsTailCall
          ? (UsesPrivateLink ? RISCCISD::TAIL_PRIVATE : RISCCISD::TAIL)
          : (UsesPrivateLink ? RISCCISD::CALL_PRIVATE : RISCCISD::CALL);
  Chain =
      DAG.getNode(CallOpcode, DL, DAG.getVTList(MVT::Other, MVT::Glue), Ops);
  if (CLI.IsTailCall) {
    MF.getFrameInfo().setHasTailCall();
    return Chain;
  }
  Glue = Chain.getValue(1);
  Chain = DAG.getCALLSEQ_END(Chain, NumBytes, 0, Glue, DL);
  Glue = Chain.getValue(1);
  return lowerCallResult(Chain, Glue, CLI.CallConv, CLI.IsVarArg, CLI.Ins, DL,
                         DAG, InVals);
}

SDValue RISCCTargetLowering::lowerCallResult(
    SDValue Chain, SDValue Glue, CallingConv::ID CC, bool IsVarArg,
    const SmallVectorImpl<ISD::InputArg> &Ins, const SDLoc &DL,
    SelectionDAG &DAG, SmallVectorImpl<SDValue> &InVals) const {
  SmallVector<CCValAssign, 8> Locs;
  CCState State(CC, IsVarArg, DAG.getMachineFunction(), Locs,
                *DAG.getContext());
  State.AnalyzeFormalArguments(Ins, STI.isRC32() ? RetCC_RISCC32 : RetCC_RISCC);
  for (unsigned I = 0; I != Locs.size(); ++I) {
    const CCValAssign &VA = Locs[I];
    SDValue V =
        DAG.getCopyFromReg(Chain, DL, VA.getLocReg(), VA.getLocVT(), Glue);
    Chain = V.getValue(1);
    Glue = V.getValue(2);
    InVals.push_back(unpackArgument(V, VA, DL, DAG));
  }
  return Chain;
}

bool RISCCTargetLowering::CanLowerReturn(
    CallingConv::ID CC, MachineFunction &MF, bool IsVarArg,
    const SmallVectorImpl<ISD::OutputArg> &Outs, LLVMContext &Ctx,
    const Type *) const {
  SmallVector<CCValAssign, 8> Locs;
  CCState State(CC, IsVarArg, MF, Locs, Ctx);
  return State.CheckReturn(Outs, STI.isRC32() ? RetCC_RISCC32 : RetCC_RISCC);
}

SDValue
RISCCTargetLowering::LowerReturn(SDValue Chain, CallingConv::ID CC,
                                 bool IsVarArg,
                                 const SmallVectorImpl<ISD::OutputArg> &Outs,
                                 const SmallVectorImpl<SDValue> &OutVals,
                                 const SDLoc &DL, SelectionDAG &DAG) const {
  MachineFunction &MF = DAG.getMachineFunction();
  auto &FuncInfo = *MF.getInfo<RISCCMachineFunctionInfo>();
  SmallVector<CCValAssign, 8> Locs;
  CCState State(CC, IsVarArg, MF, Locs, *DAG.getContext());
  State.AnalyzeReturn(Outs, STI.isRC32() ? RetCC_RISCC32 : RetCC_RISCC);
  SDValue Glue;
  SmallVector<SDValue, 8> Ops{Chain};
  if (STI.isNano()) {
    Register ReturnAddress = FuncInfo.getReturnAddressReg();
    assert(ReturnAddress && "Nano return address was not initialized");
    SDValue SavedReturnAddress =
        DAG.getCopyFromReg(Chain, DL, ReturnAddress, MVT::i16);
    Chain = SavedReturnAddress.getValue(1);
    Ops.push_back(SavedReturnAddress);
  }
  for (unsigned I = 0; I != Locs.size(); ++I) {
    SDValue V = OutVals[I];
    if (Locs[I].getLocInfo() != CCValAssign::Full) {
      unsigned Ext = Outs[I].Flags.isSExt()   ? ISD::SIGN_EXTEND
                     : Outs[I].Flags.isZExt() ? ISD::ZERO_EXTEND
                                              : ISD::ANY_EXTEND;
      V = DAG.getNode(Ext, DL, Locs[I].getLocVT(), V);
    }
    Chain = DAG.getCopyToReg(Chain, DL, Locs[I].getLocReg(), V, Glue);
    Glue = Chain.getValue(1);
    Ops.push_back(DAG.getRegister(Locs[I].getLocReg(), Locs[I].getLocVT()));
  }
  Ops[0] = Chain;
  if (Glue)
    Ops.push_back(Glue);
  Register ReturnAddress = FuncInfo.getReturnAddressReg();
  unsigned RetOpcode = !STI.isNano() && ReturnAddress == RISCC::S7
                           ? RISCCISD::RET_PRIVATE_FLAG
                           : RISCCISD::RET_FLAG;
  return DAG.getNode(RetOpcode, DL, MVT::Other, Ops);
}

//===----------------------------------------------------------------------===//
// Custom machine-instruction insertion
//===----------------------------------------------------------------------===//

static Register createVirtualGPR(MachineBasicBlock &MBB) {
  return MBB.getParent()->getRegInfo().createVirtualRegister(
      MBB.getParent()->getSubtarget<RISCCSubtarget>().getGPRClass());
}

static bool isSignedRelationalComparison(ISD::CondCode CC) {
  return CC == ISD::SETLT || CC == ISD::SETGT || CC == ISD::SETLE ||
         CC == ISD::SETGE;
}

static bool swapsComparisonOperands(ISD::CondCode CC) {
  return CC == ISD::SETGT || CC == ISD::SETLE || CC == ISD::SETUGT ||
         CC == ISD::SETULE;
}

static bool invertsLessThanResult(ISD::CondCode CC) {
  return CC == ISD::SETGE || CC == ISD::SETLE || CC == ISD::SETUGE ||
         CC == ISD::SETULE;
}

static void biasSignedComparisonOperands(MachineBasicBlock &MBB,
                                         MachineBasicBlock::iterator I,
                                         const DebugLoc &DL,
                                         const RISCCInstrInfo &TII,
                                         Register &LHS, Register &RHS) {
  Register SignMask = createVirtualGPR(MBB);
  Register BiasedLHS = createVirtualGPR(MBB);
  Register BiasedRHS = createVirtualGPR(MBB);
  TII.materializeImmediate(MBB, I, DL, SignMask, 0x8000);
  BuildMI(MBB, I, DL, TII.get(RISCC::XOR), BiasedLHS)
      .addReg(LHS)
      .addReg(SignMask);
  BuildMI(MBB, I, DL, TII.get(RISCC::XOR), BiasedRHS)
      .addReg(RHS)
      .addReg(SignMask);
  LHS = BiasedLHS;
  RHS = BiasedRHS;
}

static void emitComparisonBranch(MachineBasicBlock &MBB,
                                 MachineBasicBlock::iterator I,
                                 const DebugLoc &DL, const RISCCInstrInfo &TII,
                                 Register LHS, Register RHS, ISD::CondCode CC,
                                 MachineBasicBlock *Target, bool IsNano) {
  if (swapsComparisonOperands(CC))
    std::swap(LHS, RHS);
  unsigned Cmp, Br;
  if (CC == ISD::SETEQ || CC == ISD::SETNE) {
    Cmp = TII.getNativeOpcode(RISCC::SUB);
    Br = CC == ISD::SETEQ ? RISCC::BEQZ : RISCC::BNEZ;
  } else {
    bool IsSigned = isSignedRelationalComparison(CC);
    assert((IsSigned || CC == ISD::SETULT || CC == ISD::SETUGT ||
            CC == ISD::SETULE || CC == ISD::SETUGE) &&
           "unsupported integer condition");
    if (IsNano && IsSigned)
      biasSignedComparisonOperands(MBB, I, DL, TII, LHS, RHS);
    Cmp = TII.getNativeOpcode(IsSigned && !IsNano ? RISCC::SLT : RISCC::SLTU);
    Br = invertsLessThanResult(CC) ? RISCC::BEQZ : RISCC::BNEZ;
  }
  BuildMI(MBB, I, DL, TII.get(Cmp), RISCC::R0).addReg(LHS).addReg(RHS);
  BuildMI(MBB, I, DL, TII.get(Br)).addMBB(Target);
}

static void emitImmediateComparisonBranch(
    MachineInstr &MI, MachineBasicBlock &MBB, const RISCCInstrInfo &TII,
    Register LHS, int64_t RHS, ISD::CondCode CC, MachineBasicBlock *Target) {
  unsigned Branch;
  bool IsSignTest =
      RHS == 0 || (RHS == -1 && (CC == ISD::SETGT || CC == ISD::SETLE));
  if (IsSignTest) {
    BuildMI(MBB, MI, MI.getDebugLoc(), TII.get(TargetOpcode::COPY), RISCC::R0)
        .addReg(LHS);
  } else {
    assert((CC == ISD::SETEQ || CC == ISD::SETNE || CC == ISD::SETLT ||
            CC == ISD::SETGE) && "unsupported immediate comparison");
    BuildMI(MBB, MI, MI.getDebugLoc(),
            TII.get(TII.getNativeOpcode(RISCC::CMPI)))
        .addReg(LHS)
        .addImm(RHS);
  }
  switch (CC) {
  case ISD::SETEQ:
    Branch = RISCC::BEQZ;
    break;
  case ISD::SETNE:
    Branch = RISCC::BNEZ;
    break;
  case ISD::SETLT:
  case ISD::SETLE:
    Branch = RISCC::BLTZ;
    break;
  case ISD::SETGE:
  case ISD::SETGT:
    Branch = RISCC::BGEZ;
    break;
  default:
    llvm_unreachable("unsupported immediate comparison");
  }
  BuildMI(MBB, MI, MI.getDebugLoc(), TII.get(Branch)).addMBB(Target);
}

static void emitZeroTestResult(MachineBasicBlock &MBB,
                               MachineBasicBlock::iterator I,
                               const DebugLoc &DL, const RISCCInstrInfo &TII,
                               Register Destination, Register Value,
                               bool IsZero) {
  // x == 0 is unsigned x < 1; x != 0 is unsigned 0 < x. Both need
  // one comparison, without a separate inversion of the boolean result.
  Register Bound = createVirtualGPR(MBB);
  TII.materializeImmediate(MBB, I, DL, Bound, IsZero ? 1 : 0);
  BuildMI(MBB, I, DL, TII.get(TII.getNativeOpcode(RISCC::SLTU)), Destination)
      .addReg(IsZero ? Value : Bound)
      .addReg(IsZero ? Bound : Value);
}

static void emitComparisonResult(MachineInstr &MI, MachineBasicBlock &MBB,
                                 const RISCCInstrInfo &TII, bool IsNano) {
  ISD::CondCode CC = ISD::CondCode(MI.getOperand(3).getImm());
  Register Destination = MI.getOperand(0).getReg();
  Register LHS = MI.getOperand(1).getReg();
  Register RHS = MI.getOperand(2).getReg();
  if (CC == ISD::SETEQ || CC == ISD::SETNE) {
    Register Difference = createVirtualGPR(MBB);
    BuildMI(MBB, MI, MI.getDebugLoc(), TII.get(TII.getNativeOpcode(RISCC::XOR)),
            Difference)
        .addReg(LHS)
        .addReg(RHS);
    emitZeroTestResult(MBB, MI, MI.getDebugLoc(), TII, Destination, Difference,
                       CC == ISD::SETEQ);
    MI.eraseFromParent();
    return;
  }

  bool IsSigned = isSignedRelationalComparison(CC);
  assert((IsSigned || CC == ISD::SETULT || CC == ISD::SETUGT ||
          CC == ISD::SETULE || CC == ISD::SETUGE) &&
         "unsupported comparison");
  if (swapsComparisonOperands(CC))
    std::swap(LHS, RHS);
  if (IsNano && IsSigned)
    biasSignedComparisonOperands(MBB, MI, MI.getDebugLoc(), TII, LHS, RHS);

  Register Less = Destination;
  bool Invert = invertsLessThanResult(CC);
  if (Invert)
    Less = createVirtualGPR(MBB);
  unsigned Compare =
      TII.getNativeOpcode(IsSigned && !IsNano ? RISCC::SLT : RISCC::SLTU);
  BuildMI(MBB, MI, MI.getDebugLoc(), TII.get(Compare), Less)
      .addReg(LHS)
      .addReg(RHS);
  if (Invert)
    BuildMI(MBB, MI, MI.getDebugLoc(),
            TII.get(TII.getNativeOpcode(RISCC::XORI)), Destination)
        .addReg(Less)
        .addImm(1);
  MI.eraseFromParent();
}

static void emitImmediateEqualityResult(MachineInstr &MI,
                                        MachineBasicBlock &MBB,
                                        const RISCCInstrInfo &TII) {
  Register Destination = MI.getOperand(0).getReg();
  Register LHS = MI.getOperand(1).getReg();
  uint64_t RHS = MI.getOperand(2).getImm();
  ISD::CondCode CC = ISD::CondCode(MI.getOperand(3).getImm());
  assert((CC == ISD::SETEQ || CC == ISD::SETNE) &&
         "immediate setcc only supports equality");

  Register Difference = LHS;
  if (RHS != 0) {
    Difference = createVirtualGPR(MBB);
    BuildMI(MBB, MI, MI.getDebugLoc(),
            TII.get(TII.getNativeOpcode(RISCC::XORI)), Difference)
        .addReg(LHS)
        .addImm(RHS);
  }
  emitZeroTestResult(MBB, MI, MI.getDebugLoc(), TII, Destination, Difference,
                     CC == ISD::SETEQ);
  MI.eraseFromParent();
}

static MachineBasicBlock *emitVariableShift(MachineInstr &MI,
                                            MachineBasicBlock *MBB,
                                            const RISCCInstrInfo &TII,
                                            bool HasWideShift) {
  DebugLoc DL = MI.getDebugLoc();
  MachineFunction *MF = MBB->getParent();
  const BasicBlock *IRBlock = MBB->getBasicBlock();
  auto InsertAt = std::next(MBB->getIterator());
  MachineBasicBlock *Loop = MF->CreateMachineBasicBlock(IRBlock);
  MachineBasicBlock *Remainder = MF->CreateMachineBasicBlock(IRBlock);
  MF->insert(InsertAt, Loop);
  MF->insert(InsertAt, Remainder);
  Remainder->splice(Remainder->begin(), MBB, std::next(MI.getIterator()),
                    MBB->end());
  Remainder->transferSuccessorsAndUpdatePHIs(MBB);
  MBB->addSuccessor(Loop);
  MBB->addSuccessor(Remainder);
  Loop->addSuccessor(Loop);
  Loop->addSuccessor(Remainder);

  Register ShiftPhi = createVirtualGPR(*MBB);
  Register ShiftNext = createVirtualGPR(*MBB);
  Register AmountPhi = createVirtualGPR(*MBB);
  Register AmountNext = createVirtualGPR(*MBB);
  Register Destination = MI.getOperand(0).getReg();
  Register Source = MI.getOperand(1).getReg();
  Register Amount = MI.getOperand(2).getReg();

  BuildMI(*MBB, MI, DL, TII.get(TargetOpcode::COPY), RISCC::R0).addReg(Amount);
  BuildMI(*MBB, MI, DL, TII.get(RISCC::BEQZ)).addMBB(Remainder);

  BuildMI(*Loop, Loop->end(), DL, TII.get(TargetOpcode::PHI), ShiftPhi)
      .addReg(Source)
      .addMBB(MBB)
      .addReg(ShiftNext)
      .addMBB(Loop);
  BuildMI(*Loop, Loop->end(), DL, TII.get(TargetOpcode::PHI), AmountPhi)
      .addReg(Amount)
      .addMBB(MBB)
      .addReg(AmountNext)
      .addMBB(Loop);
  bool IsLeft = MI.getOpcode() == TII.getNativeOpcode(RISCC::PseudoSHL);
  bool IsLogicalRight = MI.getOpcode() == TII.getNativeOpcode(RISCC::PseudoSRL);
  if (IsLeft && !HasWideShift)
    BuildMI(*Loop, Loop->end(), DL, TII.get(TII.getNativeOpcode(RISCC::ADD)),
            ShiftNext)
        .addReg(ShiftPhi)
        .addReg(ShiftPhi);
  else {
    const unsigned Opcode = TII.getNativeOpcode(IsLeft           ? RISCC::SLLI
                                                : IsLogicalRight ? RISCC::SRLI
                                                                 : RISCC::SRAI);
    BuildMI(*Loop, Loop->end(), DL, TII.get(Opcode), ShiftNext)
        .addReg(ShiftPhi)
        .addImm(1);
  }
  BuildMI(*Loop, Loop->end(), DL, TII.get(TII.getNativeOpcode(RISCC::ADDI)),
          AmountNext)
      .addReg(AmountPhi)
      .addImm(-1);
  BuildMI(*Loop, Loop->end(), DL, TII.get(TargetOpcode::COPY), RISCC::R0)
      .addReg(AmountNext);
  BuildMI(*Loop, Loop->end(), DL, TII.get(RISCC::BNEZ)).addMBB(Loop);
  BuildMI(*Remainder, Remainder->begin(), DL, TII.get(TargetOpcode::PHI),
          Destination)
      .addReg(Source)
      .addMBB(MBB)
      .addReg(ShiftNext)
      .addMBB(Loop);
  MI.eraseFromParent();
  return Remainder;
}

static MachineBasicBlock *emitSelect(MachineInstr &MI, MachineBasicBlock *MBB,
                                     const RISCCInstrInfo &TII, bool IsNano) {
  // Several values selected by the same comparison need only one diamond.
  // Keep independent, pure instructions in the head, but do not move a use
  // of a selected result ahead of its new PHI or cross memory/side effects.
  SmallVector<MachineInstr *, 4> Selects{&MI};
  SmallVector<MachineInstr *, 4> DebugInstrs;
  SmallVector<Register, 4> Destinations{MI.getOperand(0).getReg()};
  for (auto I = std::next(MI.getIterator()); I != MBB->end(); ++I) {
    if (I->isDebugInstr())
      continue;
    if (I->getOpcode() == MI.getOpcode()) {
      if (!I->getOperand(1).isIdenticalTo(MI.getOperand(1)) ||
          !I->getOperand(2).isIdenticalTo(MI.getOperand(2)) ||
          I->getOperand(5).getImm() != MI.getOperand(5).getImm() ||
          is_contained(Destinations, I->getOperand(3).getReg()) ||
          is_contained(Destinations, I->getOperand(4).getReg()))
        break;
      Selects.push_back(&*I);
      Destinations.push_back(I->getOperand(0).getReg());
      continue;
    }
    if (I->isTerminator() || I->isCall() || I->hasUnmodeledSideEffects() ||
        I->mayLoadOrStore() || I->usesCustomInsertionHook() ||
        I->getFlag(MachineInstr::FrameSetup) ||
        I->getFlag(MachineInstr::FrameDestroy) ||
        llvm::any_of(I->operands(), [&](const MachineOperand &MO) {
          return MO.isReg() && MO.getReg() &&
                 (MO.getReg().isPhysical() ||
                  (MO.isUse() && is_contained(Destinations, MO.getReg())));
        }))
      break;
  }
  MachineInstr *LastSelect = Selects.back();
  for (auto I = MI.getIterator(); I != LastSelect->getIterator(); ++I)
    if (I->isDebugInstr())
      DebugInstrs.push_back(&*I);

  DebugLoc DL = MI.getDebugLoc();
  MachineFunction *MF = MBB->getParent();
  const BasicBlock *IRBlock = MBB->getBasicBlock();
  auto InsertAt = std::next(MBB->getIterator());
  MachineBasicBlock *True = MF->CreateMachineBasicBlock(IRBlock);
  MachineBasicBlock *Sink = MF->CreateMachineBasicBlock(IRBlock);
  MF->insert(InsertAt, True);
  MF->insert(InsertAt, Sink);
  Sink->splice(Sink->begin(), MBB, std::next(LastSelect->getIterator()),
               MBB->end());
  auto DebugInsert = Sink->begin();
  for (MachineInstr *Debug : DebugInstrs)
    Sink->insert(DebugInsert, Debug->removeFromParent());
  Sink->transferSuccessorsAndUpdatePHIs(MBB);
  MBB->addSuccessor(True);
  MBB->addSuccessor(Sink);
  True->addSuccessor(Sink);

  Register LHS = MI.getOperand(1).getReg();
  ISD::CondCode CC = ISD::CondCode(MI.getOperand(5).getImm());
  if (MI.getOperand(2).isImm())
    emitImmediateComparisonBranch(*LastSelect, *MBB, TII, LHS,
                                  MI.getOperand(2).getImm(), CC, True);
  else
    emitComparisonBranch(*MBB, *LastSelect, DL, TII, LHS,
                         MI.getOperand(2).getReg(), CC, True, IsNano);
  BuildMI(*MBB, *LastSelect, DL, TII.get(RISCC::JMP8)).addMBB(Sink);
  for (MachineInstr *Select : Selects) {
    BuildMI(*Sink, Sink->begin(), Select->getDebugLoc(),
            TII.get(TargetOpcode::PHI), Select->getOperand(0).getReg())
        .addReg(Select->getOperand(4).getReg())
        .addMBB(MBB)
        .addReg(Select->getOperand(3).getReg())
        .addMBB(True);
    Select->eraseFromParent();
  }
  return Sink;
}

MachineBasicBlock *
RISCCTargetLowering::EmitInstrWithCustomInserter(MachineInstr &MI,
                                                 MachineBasicBlock *MBB) const {
  const auto &TII = *STI.getInstrInfo();
  switch (MI.getOpcode()) {
  case RISCC::PseudoSHL:
  case RISCC::PseudoSRL:
  case RISCC::PseudoSRA:
  case RISCC::PseudoSHL32:
  case RISCC::PseudoSRL32:
  case RISCC::PseudoSRA32:
    return emitVariableShift(MI, MBB, TII, STI.hasWideShift());
  case RISCC::PseudoBRCC:
  case RISCC::PseudoBRCC32:
    emitComparisonBranch(*MBB, MI, MI.getDebugLoc(), TII,
                         MI.getOperand(0).getReg(), MI.getOperand(1).getReg(),
                         ISD::CondCode(MI.getOperand(2).getImm()),
                         MI.getOperand(3).getMBB(), STI.isNano());
    MI.eraseFromParent();
    return MBB;
  case RISCC::PseudoBRCCImm:
  case RISCC::PseudoBRCCImm32:
    emitImmediateComparisonBranch(
        MI, *MBB, TII, MI.getOperand(0).getReg(), MI.getOperand(1).getImm(),
        ISD::CondCode(MI.getOperand(2).getImm()), MI.getOperand(3).getMBB());
    MI.eraseFromParent();
    return MBB;
  case RISCC::PseudoSETCC:
  case RISCC::PseudoSETCC32:
    emitComparisonResult(MI, *MBB, TII, STI.isNano());
    return MBB;
  case RISCC::PseudoSETCCImm:
  case RISCC::PseudoSETCCImm32:
    emitImmediateEqualityResult(MI, *MBB, TII);
    return MBB;
  case RISCC::PseudoSELECTCCImm:
  case RISCC::PseudoSELECTCCImm32:
  case RISCC::PseudoSELECTCC:
  case RISCC::PseudoSELECTCC32:
    return emitSelect(MI, MBB, TII, STI.isNano());
  default:
    llvm_unreachable("unexpected custom inserter opcode");
  }
}

//===----------------------------------------------------------------------===//
// Inline assembly
//===----------------------------------------------------------------------===//

TargetLowering::ConstraintType
RISCCTargetLowering::getConstraintType(StringRef C) const {
  if (C == "r")
    return C_RegisterClass;
  return TargetLowering::getConstraintType(C);
}

std::pair<unsigned, const TargetRegisterClass *>
RISCCTargetLowering::getRegForInlineAsmConstraint(const TargetRegisterInfo *TRI,
                                                  StringRef C, MVT VT) const {
  if (C == "r" && VT.isInteger())
    return {0, STI.getGPRClass()};
  return TargetLowering::getRegForInlineAsmConstraint(TRI, C, VT);
}
