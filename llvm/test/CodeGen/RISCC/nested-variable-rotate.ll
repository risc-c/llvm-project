; REQUIRES: riscc-registered-target
; RUN: llc -mtriple=riscc-none-elf -mcpu=full -verify-machineinstrs < %s | FileCheck %s --check-prefix=RC16
; RUN: sed 's/i16/i32/g' %s | llc -mtriple=riscc-none-elf -mcpu=full -mattr=+rc32,+vsh -verify-machineinstrs | FileCheck %s --check-prefix=RC32

declare i16 @llvm.fshl.i16(i16, i16, i16)
declare i16 @llvm.fshr.i16(i16, i16, i16)

define i16 @same(i16 %x, i16 %a, i16 %b) {
; RC16-LABEL: same:
; RC16-NOT: __riscc_rotl
; RC16: add
; RC16: __riscc_rotlhi_fast
; RC16-NOT: __riscc_rotl
; RC16: ret
; RC32-LABEL: same:
; RC32: add
; RC32-DAG: sll
; RC32-DAG: srl
; RC32: or
; RC32-NOT: or
; RC32: ret
  %r = call i16 @llvm.fshl.i16(i16 %x, i16 %x, i16 %a)
  %v = call i16 @llvm.fshl.i16(i16 %r, i16 %r, i16 %b)
  ret i16 %v
}

define i16 @opposite(i16 %x, i16 %a, i16 %b) optsize {
; RC16-LABEL: opposite:
; RC16: sub {{r[0-7]}}, r3, r2
; RC16: __riscc_rotlhi
; RC16-NOT: __riscc_rotl
; RC16: ret
; RC32-LABEL: opposite:
; RC32: sub {{r[0-7]}}, r3, r2
; RC32: or
; RC32-NOT: or
; RC32: ret
  %r = call i16 @llvm.fshr.i16(i16 %x, i16 %x, i16 %a)
  %v = call i16 @llvm.fshl.i16(i16 %r, i16 %r, i16 %b)
  ret i16 %v
}

define i16 @cancel(i16 %x, i16 %a) {
; RC16-LABEL: cancel:
; RC16-NOT: __riscc_rotl
; RC16: ret
; RC32-LABEL: cancel:
; RC32-NOT: sll
; RC32: ret
  %r = call i16 @llvm.fshl.i16(i16 %x, i16 %x, i16 %a)
  %v = call i16 @llvm.fshr.i16(i16 %r, i16 %r, i16 %a)
  ret i16 %v
}

define i16 @shared(i16 %x, i16 %a, i16 %b) {
; RC16-LABEL: shared:
; RC16-NOT: add
; RC16-COUNT-2: __riscc_rotlhi_fast
; RC32-LABEL: shared:
; RC32-NOT: add
; RC32-COUNT-2: or
  %r = call i16 @llvm.fshl.i16(i16 %x, i16 %x, i16 %a)
  %v = call i16 @llvm.fshl.i16(i16 %r, i16 %r, i16 %b)
  %result = xor i16 %v, %r
  ret i16 %result
}
