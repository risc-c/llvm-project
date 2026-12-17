; REQUIRES: riscc-registered-target
; RUN: llc -verify-machineinstrs -mtriple=riscc -mcpu=full -mattr=+mulhu < %s | FileCheck %s --implicit-check-not=__ --implicit-check-not=mulhu
; RUN: llc -verify-machineinstrs -mtriple=riscc -mcpu=full -mattr=+mdu < %s | FileCheck %s --check-prefix=MDU
; RUN: llc -verify-machineinstrs -mtriple=riscc -mcpu=full < %s | FileCheck %s --check-prefix=SOFT
; RUN: llc -verify-machineinstrs -mtriple=riscc -mcpu=full -mattr=+mulhu -riscc-minsize-reciprocal=false < %s | FileCheck %s --check-prefix=SOFT

; The implicit negatives exclude helper calls and duplicate high products.
define i16 @unsigned_div(i16 %x) minsize optsize {
; CHECK-LABEL: unsigned_div:
; CHECK: mulhu
; MDU-LABEL: unsigned_div:
; MDU: divu
; SOFT-LABEL: unsigned_div:
; SOFT: __udivhi3
  %q = udiv i16 %x, 13
  ret i16 %q
}

define i16 @signed_div(i16 %x) minsize optsize {
; CHECK-LABEL: signed_div:
; CHECK: mulhu
; SOFT-LABEL: signed_div:
; SOFT: __divhi3
  %q = sdiv i16 %x, -19
  ret i16 %q
}

define i16 @unsigned_rem(i16 %x) minsize optsize {
; CHECK-LABEL: unsigned_rem:
; CHECK: mulhu
; MDU-LABEL: unsigned_rem:
; MDU: divu
; SOFT-LABEL: unsigned_rem:
; SOFT: __umodhi3
  %r = urem i16 %x, 11
  ret i16 %r
}

define i16 @signed_rem(i16 %x) minsize optsize {
; CHECK-LABEL: signed_rem:
; CHECK: mulhu
; SOFT-LABEL: signed_rem:
; SOFT: __modhi3
  %r = srem i16 %x, -13
  ret i16 %r
}

define i16 @unsigned_pair(i16 %x, ptr %out) minsize optsize {
; CHECK-LABEL: unsigned_pair:
; CHECK: mulhu
; CHECK: st{{[ \t]}}
; MDU-LABEL: unsigned_pair:
; MDU: divu
; SOFT-LABEL: unsigned_pair:
; SOFT: __riscc_udivmodhi
  %q = udiv i16 %x, 7
  %r = urem i16 %x, 7
  store i16 %r, ptr %out
  ret i16 %q
}

define i16 @signed_pair(i16 %x, ptr %out) minsize optsize {
; CHECK-LABEL: signed_pair:
; CHECK: mulhu
; CHECK: st{{[ \t]}}
; SOFT-LABEL: signed_pair:
; SOFT: __riscc_divmodhi
  %r = srem i16 %x, 23
  %q = sdiv i16 %x, 23
  store i16 %q, ptr %out
  ret i16 %r
}

define i16 @negative_power(i16 %x, ptr %out) minsize optsize {
; CHECK-LABEL: negative_power:
; CHECK: ret
  %q = sdiv i16 %x, -8
  %r = srem i16 %x, -8
  store i16 %q, ptr %out
  ret i16 %r
}
