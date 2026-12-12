; REQUIRES: riscc-registered-target
; RUN: opt -passes=riscc-prepare -verify-each -S %s | FileCheck %s
; RUN: sed 's/p:16:16/p:32:32/g;s/i16/i32/g' %s | opt -passes=riscc-prepare -verify-each -S - | FileCheck %s
; RUN: sed 's/, 255/, 253/g' %s | opt -passes=riscc-prepare -verify-each -S - | FileCheck %s --check-prefix=SKIP
; RUN: sed 's/, 64/, 256/g' %s | opt -passes=riscc-prepare -verify-each -S - | FileCheck %s --check-prefix=SKIP
; RUN: sed 's/%initial) {/%initial) optsize {/' %s | opt -passes=riscc-prepare -verify-each -S - | FileCheck %s --check-prefix=SKIP

target datalayout = "e-p:16:16"
target triple = "riscc-none-elf"

define void @dynamic(i16 %initial) {
; CHECK-LABEL: @dynamic(
; CHECK: sub {{i16|i32}} 64, %initial
; CHECK: and {{i16|i32}} {{.*}}, 255
; CHECK: add {{i16|i32}} {{.*}}, 1
; CHECK: loop:
; CHECK-NOT: and
; CHECK: sub nuw {{i16|i32}} %remaining, 1
; CHECK: icmp eq {{i16|i32}} %remaining.next, 0
; SKIP-LABEL: @dynamic(
; SKIP: loop:
; SKIP: and i16 %i,
entry:
  br label %loop
loop:
  %i = phi i16 [ %initial, %entry ], [ %next, %loop ]
  %low = and i16 %i, 255
  %exit = icmp eq i16 %low, 64
  %next = add i16 %i, 1
  br i1 %exit, label %done, label %loop
done:
  ret void
}

; Incrementing before the comparison with the initial value requires a
; full period, not zero trips.
define void @full_period() {
; CHECK-LABEL: @full_period(
; CHECK: phi {{i16|i32}} [ 256, %entry ]
; CHECK: icmp ne {{i16|i32}} %remaining.next, 0
entry:
  br label %loop
loop:
  %i = phi i16 [ 0, %entry ], [ %next, %loop ]
  %next = add i16 %i, 1
  %low = and i16 %next, 255
  %more = icmp ne i16 %low, 0
  br i1 %more, label %loop, label %done
done:
  ret void
}
