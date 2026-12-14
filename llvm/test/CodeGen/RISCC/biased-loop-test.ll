; REQUIRES: riscc-registered-target
; RUN: opt -passes=riscc-prepare -verify-each -S %s | FileCheck %s
; RUN: sed 's/p:16:16/p:32:32/g;s/i16/i32/g' %s | opt -passes=riscc-prepare -verify-each -S - | FileCheck %s
; RUN: sed 's/, 35/, 36/g' %s | opt -passes=riscc-prepare -verify-each -S - | FileCheck %s --check-prefix=KEEP
; RUN: sed 's/() {/() optsize {/' %s | opt -passes=riscc-prepare -verify-each -S - | FileCheck %s --check-prefix=KEEP

target datalayout = "e-p:16:16"
target triple = "riscc-none-elf"

define void @stride() {
; CHECK-LABEL: @stride(
; CHECK: %iv = phi {{i16|i32}} [ 0, %entry ], [ %next, %loop ]
; CHECK: %next = add {{i16|i32}} %iv, 7
; CHECK: icmp ne {{i16|i32}} %iv, 35
; KEEP-LABEL: @stride(
; KEEP: phi i16 [ -7,
; KEEP: icmp ult i16 %next,
entry:
  br label %loop
loop:
  %iv = phi i16 [ -7, %entry ], [ %next, %loop ]
  %next = add nsw i16 %iv, 7
  %more = icmp ult i16 %next, 35
  br i1 %more, label %loop, label %exit
exit:
  ret void
}

define void @reversed() {
; CHECK-LABEL: @reversed(
; CHECK: %iv = phi {{i16|i32}} [ 0, %entry ], [ %next, %loop ]
; CHECK: %done = icmp eq {{i16|i32}} %iv, 30
; CHECK-NEXT: br i1 %done, label %exit, label %loop
entry:
  br label %loop
loop:
  %iv = phi i16 [ -5, %entry ], [ %next, %loop ]
  %next = add i16 %iv, 5
  %done = icmp uge i16 %next, 30
  br i1 %done, label %exit, label %loop
exit:
  ret void
}

define void @observed(ptr %out) {
; CHECK-LABEL: @observed(
; CHECK: phi {{i16|i32}} [ -3,
; CHECK: icmp ult {{i16|i32}} %next, 15
entry:
  br label %loop
loop:
  %iv = phi i16 [ -3, %entry ], [ %next, %loop ]
  store volatile i16 %iv, ptr %out
  %next = add i16 %iv, 3
  %more = icmp ult i16 %next, 15
  br i1 %more, label %loop, label %exit
exit:
  ret void
}
