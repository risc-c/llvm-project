; REQUIRES: riscc-registered-target
; RUN: llc -mtriple=riscc-none-elf -mcpu=full -verify-machineinstrs < %s | FileCheck %s
; RUN: sed 's/i16/i32/g' %s | llc -mtriple=riscc-none-elf -mcpu=full -mattr=+rc32 -verify-machineinstrs | FileCheck %s

declare i16 @llvm.fshl.i16(i16, i16, i16)
declare i16 @llvm.fshr.i16(i16, i16, i16)

; Prefer the byte-aligned split even though its left count is larger.
define i16 @left_pair(i16 %x) optsize {
; CHECK-LABEL: left_pair:
; CHECK: or {{r[0-9]}}
; CHECK-NOT: or {{r[0-9]}}
; CHECK: fsr1
; CHECK: xor
; CHECK: ret s7
  %a = call i16 @llvm.fshl.i16(i16 %x, i16 %x, i16 7)
  %b = call i16 @llvm.fshl.i16(i16 %x, i16 %x, i16 8)
  %r = xor i16 %a, %b
  ret i16 %r
}

; Mixed directions: left by -8 is right by 8 on both widths. Reverse the
; definition order and keep the subtraction operands in order.
define i16 @right_pair(i16 %x) minsize optsize {
; CHECK-LABEL: right_pair:
; CHECK: or {{r[0-9]}}
; CHECK-NOT: or {{r[0-9]}}
; CHECK: fsl1
; CHECK: sub
; CHECK: ret s7
  %a = call i16 @llvm.fshl.i16(i16 %x, i16 %x, i16 -8)
  %b = call i16 @llvm.fshr.i16(i16 %x, i16 %x, i16 7)
  %r = sub i16 %a, %b
  ret i16 %r
}

; Neither count is byte-aligned. On RC32 the shorter rotate is already a
; funnel chain, while on RC16 both would have been split.
define i16 @unaligned_pair(i16 %x) optsize {
; CHECK-LABEL: unaligned_pair:
; CHECK: fs{{[lr]}}1
; CHECK: add
; CHECK: ret s7
  %a = call i16 @llvm.fshl.i16(i16 %x, i16 %x, i16 5)
  %b = call i16 @llvm.fshl.i16(i16 %x, i16 %x, i16 6)
  %r = add i16 %a, %b
  ret i16 %r
}

define i16 @speed(i16 %x) {
; CHECK-LABEL: speed:
; CHECK-NOT: fs{{[lr]}}1
; CHECK: ret s7
  %a = call i16 @llvm.fshl.i16(i16 %x, i16 %x, i16 7)
  %b = call i16 @llvm.fshl.i16(i16 %x, i16 %x, i16 8)
  %r = xor i16 %a, %b
  ret i16 %r
}

define i16 @other_shift_user(i16 %x) optsize {
; CHECK-LABEL: other_shift_user:
; CHECK-NOT: fs{{[lr]}}1
; CHECK: ret s7
  %a = call i16 @llvm.fshl.i16(i16 %x, i16 %x, i16 7)
  %b = call i16 @llvm.fshl.i16(i16 %x, i16 %x, i16 8)
  %c = add i16 %a, %b
  %d = shl i16 %x, 7
  %r = xor i16 %c, %d
  ret i16 %r
}

define i16 @nonadjacent(i16 %x) optsize {
; CHECK-LABEL: nonadjacent:
; CHECK-NOT: fs{{[lr]}}1
; CHECK: ret s7
  %a = call i16 @llvm.fshl.i16(i16 %x, i16 %x, i16 6)
  %b = call i16 @llvm.fshl.i16(i16 %x, i16 %x, i16 8)
  %r = xor i16 %a, %b
  ret i16 %r
}
