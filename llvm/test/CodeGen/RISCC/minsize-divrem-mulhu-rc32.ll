; REQUIRES: riscc-registered-target
; RUN: llc -verify-machineinstrs -mtriple=riscc -mcpu=full -mattr=+rc32,+mulhu < %s | FileCheck %s --implicit-check-not=mulhu --implicit-check-not=__
; RUN: llc -verify-machineinstrs -mtriple=riscc -mcpu=full -mattr=+rc32,+mdu < %s | FileCheck %s --check-prefix=MDU
; RUN: llc -verify-machineinstrs -mtriple=riscc -mcpu=full -mattr=+rc32 < %s | FileCheck %s --check-prefix=SOFT

define i32 @unsigned_div(i32 %x) minsize optsize {
; CHECK-LABEL: unsigned_div:
; CHECK: mulhu
; MDU-LABEL: unsigned_div:
; MDU: divu
; SOFT-LABEL: unsigned_div:
; SOFT: __udivsi3
  %q = udiv i32 %x, 10
  ret i32 %q
}

define i32 @signed_div(i32 %x) minsize optsize {
; CHECK-LABEL: signed_div:
; CHECK: mulhu
; SOFT-LABEL: signed_div:
; SOFT: __divsi3
  %q = sdiv i32 %x, 17
  ret i32 %q
}

define i32 @unsigned_rem(i32 %x) minsize optsize {
; CHECK-LABEL: unsigned_rem:
; CHECK: mulhu
; MDU-LABEL: unsigned_rem:
; MDU: divu
; SOFT-LABEL: unsigned_rem:
; SOFT: __umodsi3
  %r = urem i32 %x, 37
  ret i32 %r
}

define i32 @signed_rem(i32 %x) minsize optsize {
; CHECK-LABEL: signed_rem:
; CHECK: mulhu
; SOFT-LABEL: signed_rem:
; SOFT: __modsi3
  %r = srem i32 %x, 26
  ret i32 %r
}

define i32 @signed_pair(i32 %x, ptr %out) minsize optsize {
; CHECK-LABEL: signed_pair:
; CHECK: mulhu
; CHECK: st{{[ \t]}}
  %r = srem i32 %x, -13
  %q = sdiv i32 %x, -13
  store i32 %q, ptr %out
  ret i32 %r
}

define i32 @unsigned_pair(i32 %x, ptr %out) minsize optsize {
; CHECK-LABEL: unsigned_pair:
; CHECK: mulhu
; CHECK: st{{[ \t]}}
; MDU-LABEL: unsigned_pair:
; MDU: divu
  %q = udiv i32 %x, 7
  %r = urem i32 %x, 7
  store i32 %r, ptr %out
  ret i32 %q
}

; An already decomposed remainder must reuse the signed quotient too.
define i32 @decomposed(i32 %x, ptr %out) minsize optsize {
; CHECK-LABEL: decomposed:
; CHECK: mulhu
; CHECK: st{{[ \t]}}
  %q = sdiv i32 %x, 29
  %p = mul i32 %q, 29
  %r = sub i32 %x, %p
  store i32 %r, ptr %out
  ret i32 %q
}

define i32 @unsigned_power(i32 %x, ptr %out) minsize optsize {
; CHECK-LABEL: unsigned_power:
; CHECK: ret
  %r = urem i32 %x, 16
  %q = udiv i32 %x, 16
  store i32 %r, ptr %out
  ret i32 %q
}

define i32 @variable(i32 %x, i32 %d, ptr %out) minsize optsize {
; CHECK-LABEL: variable:
; CHECK: __riscc_divmodsi
  %q = sdiv i32 %x, %d
  %r = srem i32 %x, %d
  store i32 %q, ptr %out
  ret i32 %r
}
