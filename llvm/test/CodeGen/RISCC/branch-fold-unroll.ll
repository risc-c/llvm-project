; REQUIRES: riscc-registered-target
; RUN: opt -mtriple=riscc -mcpu=full -passes=loop-unroll -unroll-threshold=56 -S %s | FileCheck %s
; RUN: opt -mtriple=riscc -mcpu=full -mattr=+rc32 -passes=loop-unroll -unroll-threshold=56 -S %s | FileCheck %s

; With a loop cost of five and sixteen iterations, eliminating compare and
; branch gives 50 units. Saving only the compare gives 65. Keep the two
; tunings in one module to exercise per-function tuning, including LTO.
; CHECK-LABEL: @generic(
; CHECK-COUNT-16: store volatile
; CHECK-NOT: br i1
; CHECK: ret void
define void @generic(ptr %out, i16 %v) "tune-cpu"="generic" {
entry:
  br label %loop
loop:
  %i = phi i16 [ 0, %entry ], [ %next, %loop ]
  %x = add i16 %v, %i
  store volatile i16 %x, ptr %out
  %next = add nuw i16 %i, 1
  %more = icmp ne i16 %next, 16
  br i1 %more, label %loop, label %exit
exit:
  ret void
}

; CHECK-LABEL: @fold(
; CHECK: store volatile
; CHECK-NOT: store volatile
; CHECK: br i1 %more, label %loop, label %exit
define void @fold(ptr %out, i16 %v) "tune-cpu"="branch-fold" {
entry:
  br label %loop
loop:
  %i = phi i16 [ 0, %entry ], [ %next, %loop ]
  %x = add i16 %v, %i
  store volatile i16 %x, ptr %out
  %next = add nuw i16 %i, 1
  %more = icmp ne i16 %next, 16
  br i1 %more, label %loop, label %exit
exit:
  ret void
}
