; REQUIRES: riscc-registered-target
; RUN: llc -mtriple=riscc -mcpu=full -mattr=+rc32 -verify-machineinstrs < %s | FileCheck %s
; RUN: sed 's/i32/i16/g; s/1073741824/16384/g; s/536870912/8192/g' %s | llc -mtriple=riscc -mcpu=full -verify-machineinstrs | FileCheck %s

define void @flag_set(i32 %x, ptr %p) {
; CHECK-LABEL: flag_set:
; CHECK: slli r0, r1, 1
; CHECK-NEXT: bgez
  %bit = and i32 %x, 1073741824
  %c = icmp ne i32 %bit, 0
  br i1 %c, label %store, label %exit
store:
  store volatile i32 %x, ptr %p
  br label %exit
exit:
  ret void
}

define void @flag_clear(ptr %p, i32 %x) {
; CHECK-LABEL: flag_clear:
; CHECK: slli r0, r2, 1
; CHECK-NEXT: bltz
  %bit = and i32 %x, 1073741824
  %c = icmp eq i32 %bit, 0
  br i1 %c, label %store, label %exit
store:
  store volatile i32 %x, ptr %p
  br label %exit
exit:
  ret void
}

; Avoid multi-step shifts when optimizing for speed.
define void @two_steps(i32 %x, ptr %p) {
; CHECK-LABEL: two_steps:
; CHECK-NOT: slli
; CHECK: beqz
  %bit = and i32 %x, 536870912
  %c = icmp ne i32 %bit, 0
  br i1 %c, label %store, label %exit
store:
  store volatile i32 %x, ptr %p
  br label %exit
exit:
  ret void
}
