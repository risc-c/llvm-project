; REQUIRES: riscc-registered-target
; RUN: llc -mtriple=riscc -mcpu=full -verify-machineinstrs < %s | FileCheck %s --check-prefix=RC16
; RUN: llc -mtriple=riscc -mcpu=full -mattr=+rc32 -verify-machineinstrs < %s | FileCheck %s --check-prefix=RC32

declare i16 @llvm.bswap.i16(i16)
declare i16 @llvm.fshl.i16(i16, i16, i16)
declare i32 @llvm.fshl.i32(i32, i32, i32)
declare i32 @llvm.fshr.i32(i32, i32, i32)

; An additional arithmetic user doesn't need either shift endpoint.
define i16 @swap_and_mix(i16 %salt, i16 %x) optsize {
; RC16-LABEL: swap_and_mix:
; RC16: or {{r[0-9]}}
; RC16: fsr1
; RC16: xor
; RC16: ret s3
  %p = add i16 %x, %salt
  %a = call i16 @llvm.bswap.i16(i16 %x)
  %b = call i16 @llvm.fshl.i16(i16 %x, i16 %x, i16 7)
  %m = xor i16 %b, %a
  %v = add i16 %p, %m
  ret i16 %v
}

; Mixed directions, a noncommutative consumer and two long split rotates.
define i32 @rotate_difference(i32 %x) {
; RC32-LABEL: rotate_difference:
; RC32: or {{r[0-9]}}
; RC32-COUNT-2: fs{{[lr]}}1
; RC32: sub
; RC32: ret s3
  %b = call i32 @llvm.fshr.i32(i32 %x, i32 %x, i32 20)
  %a = call i32 @llvm.fshl.i32(i32 %x, i32 %x, i32 10)
  %v = sub i32 %a, %b
  ret i32 %v
}

define i32 @shared_endpoint(i32 %x) optsize {
; RC32-LABEL: shared_endpoint:
; RC32-NOT: fs{{[lr]}}1
; RC32: ret s3
  %a = call i32 @llvm.fshl.i32(i32 %x, i32 %x, i32 19)
  %b = call i32 @llvm.fshl.i32(i32 %x, i32 %x, i32 21)
  %m = xor i32 %a, %b
  %s = lshr i32 %x, 11
  %v = add i32 %m, %s
  ret i32 %v
}

define i32 @cross_byte_boundary(i32 %x) optsize {
; RC32-LABEL: cross_byte_boundary:
; RC32-NOT: fs{{[lr]}}1
; RC32: ret s3
  %a = call i32 @llvm.fshl.i32(i32 %x, i32 %x, i32 15)
  %b = call i32 @llvm.fshl.i32(i32 %x, i32 %x, i32 17)
  %v = add i32 %b, %a
  ret i32 %v
}
