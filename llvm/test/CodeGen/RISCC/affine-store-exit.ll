; REQUIRES: riscc-registered-target
; RUN: opt -passes=riscc-prepare -verify-each -S %s | FileCheck %s
; RUN: sed 's/p:16:16/p:32:32/g;s/i16/i32/g;s/align 2/align 4/g' %s | opt -passes=riscc-prepare -verify-each -S - | FileCheck %s
; RUN: llc -mtriple=riscc -mcpu=full -verify-machineinstrs < %s | FileCheck %s --check-prefix=ASM
; RUN: sed 's/p:16:16/p:32:32/g;s/i16/i32/g;s/align 2/align 4/g' %s | llc -mtriple=riscc -mcpu=full -mattr=+rc32 -verify-machineinstrs | FileCheck %s --check-prefix=ASM

target datalayout = "e-p:16:16"
target triple = "riscc-none-elf"

; Start = grid + (row width + 1) * index. The adjacent exit access
; does not need the row address or index to stay live across the loop.
define i16 @diagonal(ptr %grid, i16 %index, i16 %v) optsize {
; CHECK-LABEL: @diagonal(
; CHECK-NOT: %row =
; CHECK: store {{i[0-9]+}} %v, ptr %base
; CHECK: store {{i[0-9]+}} %v,
; CHECK: [[PREV:%.*]] = getelementptr i8, ptr %base, {{i16 -2|i32 -4}}
; CHECK: load {{i[0-9]+}}, ptr [[PREV]]
; ASM-LABEL: diagonal:
; ASM: mul
; ASM-NOT: mul
; ASM-NOT: bnez
; ASM: ret
entry:
  %row = getelementptr [13 x i16], ptr %grid, i16 %index
  %base = getelementptr [14 x i16], ptr %grid, i16 %index
  br label %loop
loop:
  %i = phi i16 [ 0, %entry ], [ %next, %loop ]
  %p = getelementptr i16, ptr %base, i16 %i
  store i16 %v, ptr %p, align 2
  %next = add i16 %i, 1
  %done = icmp eq i16 %next, 2
  br i1 %done, label %exit, label %loop
exit:
  %col = add i16 %index, -1
  %q = getelementptr inbounds i16, ptr %row, i16 %col
  %r = load i16, ptr %q, align 2
  ret i16 %r
}

; Equal scaled indices on distinct objects do not prove a constant distance.
define i16 @other_object(ptr %dst, ptr %src, i16 %x) optsize {
; CHECK-LABEL: @other_object(
; CHECK: getelementptr {{.*}}, ptr %src,
; CHECK: load {{.*}}, ptr %q
entry:
  %base = getelementptr [7 x i16], ptr %dst, i16 %x
  br label %loop
loop:
  %i = phi i16 [ 0, %entry ], [ %next, %loop ]
  %p = getelementptr i16, ptr %base, i16 %i
  store i16 %x, ptr %p, align 2
  %next = add i16 %i, 1
  %done = icmp eq i16 %next, 2
  br i1 %done, label %exit, label %loop
exit:
  %q = getelementptr [7 x i16], ptr %src, i16 %x
  %r = load i16, ptr %q, align 2
  ret i16 %r
}
