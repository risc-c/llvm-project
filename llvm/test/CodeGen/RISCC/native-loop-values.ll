; REQUIRES: riscc-registered-target
; RUN: opt -verify-each -passes=riscc-prepare -S %s | FileCheck %s --check-prefixes=CHECK,RC16
; RUN: sed 's/p:16:16/p:32:32/' %s | opt -verify-each -passes=riscc-prepare -S - | FileCheck %s --check-prefixes=CHECK,RC32

target datalayout = "e-m:e-p:16:16-i8:8-i16:16-i32:16-i64:16-n8:16-S16"
target triple = "riscc-none-elf"

define void @guarded(ptr %p, i1 %run) {
; CHECK-LABEL: @guarded(
; CHECK: br i1 %run, label %loop, label %exit
; RC16: %remaining = phi i16 [ 64, %entry ]
; RC32: %remaining = phi i32 [ 64, %entry ]
; CHECK: sub nuw {{i16|i32}} %remaining, 1
; CHECK: icmp ne {{i16|i32}} %remaining.next, 0
entry:
  br i1 %run, label %loop, label %exit
loop:
  %i = phi i64 [ 1, %entry ], [ %inc, %loop ]
  store volatile i8 1, ptr %p
  %inc = add nuw nsw i64 %i, 1
  %more = icmp samesign ult i64 %i, 64
  br i1 %more, label %loop, label %exit
exit:
  ret void
}

define void @signed_interval() {
; CHECK-LABEL: @signed_interval(
; CHECK: phi {{i16|i32}} [ 5, %entry ]
; CHECK: icmp eq {{i16|i32}} %remaining.next, 0
entry:
  br label %loop
loop:
  %i = phi i64 [ %inc, %loop ], [ -3, %entry ]
  %inc = add i64 %i, 1
  %done = icmp sge i64 %inc, 2
  br i1 %done, label %exit, label %loop
exit:
  ret void
}

define void @too_many_trips() {
; CHECK-LABEL: @too_many_trips(
; RC16: phi i64
; RC32: phi i32 [ 65536, %entry ]
entry:
  br label %loop
loop:
  %i = phi i64 [ 0, %entry ], [ %inc, %loop ]
  %inc = add i64 %i, 1
  %more = icmp ult i64 %i, 65535
  br i1 %more, label %loop, label %exit
exit:
  ret void
}

define void @wrap_to_bound() {
; CHECK-LABEL: @wrap_to_bound(
; CHECK: phi i64
entry:
  br label %loop
loop:
  %i = phi i64 [ 9, %entry ], [ %inc, %loop ]
  %inc = add i64 %i, 1
  %more = icmp ne i64 %inc, 8
  br i1 %more, label %loop, label %exit
exit:
  ret void
}

define i64 @escapes() {
; CHECK-LABEL: @escapes(
; CHECK: phi i64
entry:
  br label %loop
loop:
  %i = phi i64 [ 1, %entry ], [ %inc, %loop ]
  %inc = add i64 %i, 1
  %more = icmp ult i64 %i, 64
  br i1 %more, label %loop, label %exit
exit:
  ret i64 %inc
}

define i32 @signed_sample(ptr %p, ptr %q, i1 %again) {
; CHECK-LABEL: @signed_sample(
; RC16: phi i16
; RC32: %[[FIRST:.*]] = sext i16 %first to i32
; RC32: phi i32 [ %[[FIRST]], %entry ], [ %wide, %loop ]
; RC32-NOT: sext i16 %prev
; RC32: %wide = sext i16 %next to i32
entry:
  %first = load i16, ptr %p
  br label %loop
loop:
  %prev = phi i16 [ %first, %entry ], [ %next, %loop ]
  %old = sext i16 %prev to i32
  %next = load i16, ptr %q
  %wide = sext i16 %next to i32
  %sum = add i32 %old, %wide
  br i1 %again, label %loop, label %exit
exit:
  ret i32 %sum
}

define i16 @unsigned_sample(ptr %p, ptr %q, i1 %again) {
; CHECK-LABEL: @unsigned_sample(
; RC16: phi i16
; RC32: phi i8
entry:
  %first = load i8, ptr %p
  br label %loop
loop:
  %prev = phi i8 [ %first, %entry ], [ %next, %loop ]
  %old = zext i8 %prev to i16
  %next = load i8, ptr %q
  %wide = zext i8 %next to i16
  %sum = add i16 %old, %wide
  br i1 %again, label %loop, label %exit
exit:
  ret i16 %sum
}

define i32 @mixed(ptr %p, ptr %q, i1 %again) {
; CHECK-LABEL: @mixed(
; CHECK: phi i16
entry:
  %first = load i16, ptr %p
  br label %loop
loop:
  %prev = phi i16 [ %first, %entry ], [ %next, %loop ]
  %old = sext i16 %prev to i32
  %next = load i16, ptr %q
  %wide = zext i16 %next to i32
  %sum = add i32 %old, %wide
  br i1 %again, label %loop, label %exit
exit:
  ret i32 %sum
}

define i32 @sign_edge(ptr %p) {
; CHECK-LABEL: @sign_edge(
; RC16: zext i8 %byte to i32
; RC32: %[[V:.*]] = freeze i8 %byte
; RC32: sext i8 %[[V]] to i32
entry:
  br label %loop
loop:
  %index = phi i32 [ 0, %entry ], [ %wide, %loop ]
  %addr = getelementptr i8, ptr %p, i32 %index
  %byte = load i8, ptr %addr
  %wide = zext i8 %byte to i32
  %low = trunc nuw i32 %wide to i8
  %ok = icmp sgt i8 %low, -1
  br i1 %ok, label %loop, label %exit
exit:
  %result = and i32 %wide, 127
  ret i32 %result
}

define i32 @negative_observed(ptr %p) {
; CHECK-LABEL: @negative_observed(
; CHECK: zext i8 %byte to i32
entry:
  br label %loop
loop:
  %index = phi i32 [ 0, %entry ], [ %wide, %loop ]
  %addr = getelementptr i8, ptr %p, i32 %index
  %byte = load i8, ptr %addr
  %wide = zext i8 %byte to i32
  %low = trunc i32 %wide to i8
  %neg = icmp slt i8 %low, 0
  br i1 %neg, label %exit, label %loop
exit:
  ret i32 %wide
}
