; REQUIRES: riscc-registered-target
; RUN: llc -mtriple=riscc -mcpu=full -mattr=+rc32 -verify-machineinstrs < %s | FileCheck %s --check-prefixes=RC32,CHECK --implicit-check-not=slli
; RUN: sed '/^define i32/,/^}/d' %s | llc -mtriple=riscc -mcpu=full -verify-machineinstrs | FileCheck %s --implicit-check-not=slli

; Each new field needs just one shift of the accumulated value.
define i32 @pack(i32 %a, i32 %b, i32 %c, i32 %d) {
; RC32-LABEL: pack:
; RC32: slli {{.*}}, 8
; RC32: or {{.*}}
; RC32: slli {{.*}}, 8
; RC32: or {{.*}}
; RC32: slli {{.*}}, 8
; RC32: or {{.*}}
; RC32: ret
  %x = shl i32 %a, 24
  %y = shl i32 %b, 16
  %z = shl i32 %c, 8
  %ab = or i32 %x, %y
  %abc = or i32 %ab, %z
  %result = or i32 %abc, %d
  ret i32 %result
}

; Commuted, overlapping fields with a partial final shift.
define i16 @overlap(i16 %a, i16 %b) {
; CHECK-LABEL: overlap:
; CHECK: slli {{.*}}, 8
; CHECK: or {{.*}}
; CHECK: slli {{.*}}, 5
; CHECK: ret
  %x = shl i16 %a, 13
  %y = shl i16 %b, 5
  %result = or i16 %y, %x
  ret i16 %result
}

; Factoring would leave the original long shift live for the store.
define i16 @shared(i16 %a, i16 %b, ptr %out) {
; CHECK-LABEL: shared:
; CHECK-COUNT-3: slli
; CHECK: or {{.*}}
; CHECK: ret
  %x = shl i16 %a, 13
  store volatile i16 %x, ptr %out
  %y = shl i16 %b, 5
  %result = or i16 %x, %y
  ret i16 %result
}
