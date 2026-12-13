; REQUIRES: riscc-registered-target
; RUN: llc -mtriple=riscc -mcpu=full -verify-machineinstrs < %s | FileCheck %s --check-prefixes=CHECK,HELPER
; RUN: sed 's/i16/i32/g;s/ 16,/ 32,/g' %s | llc -mtriple=riscc -mcpu=full -mattr=+rc32 -verify-machineinstrs | FileCheck %s --check-prefixes=CHECK,POOL
; RUN: sed 's/i16/i32/g;s/ 16,/ 32,/g' %s | llc -mtriple=riscc -mcpu=full -mattr=+rc32,+vsh -verify-machineinstrs | FileCheck %s --check-prefixes=CHECK,VSH

declare i16 @llvm.fshl.i16(i16, i16, i16)
declare i16 @llvm.fshr.i16(i16, i16, i16)

define i16 @xor_left(i16 %x, i16 %acc, i16 %n) {
; CHECK-LABEL: xor_left:
; HELPER-NOT: __riscc_{{shl|lshr}}
; HELPER: __riscc_rotl
; HELPER-NOT: __riscc_{{shl|lshr}}
; VSH: xor {{r[0-7]}}
; CHECK: xor {{r[0-7]}}
; CHECK: ret
; POOL: __riscc_rotl
  %l = shl i16 %x, %n
  %t = xor i16 %l, %acc
  %k = sub i16 16, %n
  %r = lshr i16 %x, %k
  %v = xor i16 %t, %r
  ret i16 %v
}

define i16 @or_right(i16 %n, i16 %x, i16 %acc) optsize {
; CHECK-LABEL: or_right:
; HELPER: __riscc_rotl
; CHECK: or {{r[0-7]}}
; CHECK: ret
; POOL: __riscc_rotl
  %k = sub i16 16, %n
  %l = shl i16 %x, %k
  %r = lshr i16 %x, %n
  %t = or i16 %acc, %r
  %v = or i16 %l, %t
  ret i16 %v
}

define i16 @inner_constant(i16 %x, i16 %n) {
; CHECK-LABEL: inner_constant:
; CHECK: addi {{r[0-7]}}, -5
; HELPER: __riscc_rotl
; VSH: or {{r[0-7]}}
; CHECK: ret
; POOL: __riscc_rotl
  %a = call i16 @llvm.fshr.i16(i16 %x, i16 %x, i16 5)
  %b = call i16 @llvm.fshl.i16(i16 %a, i16 %a, i16 %n)
  ret i16 %b
}

define i16 @outer_constant(i16 %x, i16 %n) {
; CHECK-LABEL: outer_constant:
; HELPER: addi {{r[0-7]}}, 6
; POOL: addi {{r[0-7]}}, 6
; VSH-NOT: ldpc
; VSH: addi {{r[0-7]}}, -26
; HELPER: __riscc_rotl
; VSH: or {{r[0-7]}}
; CHECK: ret
; POOL: __riscc_rotl
  %a = call i16 @llvm.fshl.i16(i16 %x, i16 %x, i16 %n)
  %b = call i16 @llvm.fshl.i16(i16 %a, i16 %a, i16 6)
  ret i16 %b
}

; Do not turn two distinct inputs into a rotate.
define i16 @different(i16 %x, i16 %y, i16 %n) {
; CHECK-LABEL: different:
; HELPER-NOT: __riscc_rotl
; CHECK-COUNT-2: xor {{r[0-7]}}
; CHECK: ret
; POOL-NOT: __riscc_rotl
  %l = shl i16 %x, %n
  %t = xor i16 %l, %y
  %k = sub i16 16, %n
  %r = lshr i16 %y, %k
  %v = xor i16 %t, %r
  ret i16 %v
}
