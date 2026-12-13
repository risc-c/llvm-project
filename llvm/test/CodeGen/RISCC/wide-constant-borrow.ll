; REQUIRES: riscc-registered-target
; RUN: llc -mtriple=riscc -mcpu=full -verify-machineinstrs < %s | FileCheck %s
; RUN: sed 's/i32/i64/g;s/i16/i32/g' %s | llc -mtriple=riscc -mcpu=full -mattr=+rc32 -verify-machineinstrs | FileCheck %s

; The low difference is in r0. Borrow tests original < difference, not
; difference < original. No separate decrement of the high word.
define i32 @wide(i32 %x) {
; CHECK-LABEL: wide:
; CHECK: cmpi [[LO:r[0-7]]], 3
; CHECK: sltu [[B:r[0-7]]], [[LO]], r0
; CHECK: sub {{r[0-7]}}, {{r[0-7]}}, [[B]]
; CHECK-NOT: addi
; CHECK: ret
  %r = add i32 %x, -3
  ret i32 %r
}

; Independently expressed carry, with the low result also stored.
define i16 @limb(i16 %hi, i16 %lo, ptr %out) optsize {
; CHECK-LABEL: limb:
; CHECK: sltu
; CHECK: sub
; CHECK-NOT: addi
; CHECK: ret
  %sum = add i16 %lo, -17
  store i16 %sum, ptr %out
  %carry = icmp ult i16 %sum, %lo
  %c = zext i1 %carry to i16
  %t = add i16 %c, %hi
  %r = add i16 %t, -1
  ret i16 %r
}

; When delta is zero, neither comparison is true. Keep the decrement.
define i16 @maybe_zero(i16 %hi, i16 %lo, i16 %delta) {
; CHECK-LABEL: maybe_zero:
; CHECK: sltu
; CHECK-NOT: sub
; CHECK: addi {{r[0-7]}}, -1
; CHECK: ret
  %sum = add i16 %lo, %delta
  %carry = icmp ult i16 %sum, %lo
  %c = zext i1 %carry to i16
  %t = add i16 %hi, %c
  %r = add i16 %t, -1
  ret i16 %r
}
