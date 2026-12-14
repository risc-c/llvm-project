; REQUIRES: riscc-registered-target
; UnrollLoop leaves the final pre-tested latch behind a constant-false edge.
; RUN: opt -passes=riscc-prepare,simplifycfg -verify-each -S %s | FileCheck %s
; RUN: sed 's/p:16:16/p:32:32/g;s/i16/i32/g;s/align 2/align 4/g' %s | opt -passes=riscc-prepare,simplifycfg -verify-each -S - | FileCheck %s
; RUN: sed 's/ optsize//g;s/ minsize//g' %s | opt -passes=riscc-prepare -verify-each -S - | FileCheck %s --check-prefix=KEEP
; RUN: sed 's/%next, 3/%next, 6/;s/%i, 4/%i, 6/' %s | opt -passes=riscc-prepare -verify-each -S - | FileCheck %s --check-prefix=KEEP
; RUN: sed '/^  br /s/label %loop$/label %loop, !llvm.loop !0/' %s | opt -passes=riscc-prepare -verify-each -S - | FileCheck %s --check-prefix=KEEP

target datalayout = "e-p:16:16"
target triple = "riscc-none-elf"

; Preserve the order and values of stores to two lanes, including volatile
; accesses. Count the cost of both stores on each additional iteration.
define void @lanes(ptr %dst, i16 %a, i16 %b) optsize {
; CHECK-LABEL: @lanes(
; CHECK-NOT: phi
; CHECK: store volatile {{i[0-9]+}} %b,
; CHECK: store volatile {{i[0-9]+}} %a,
; CHECK: store volatile {{i[0-9]+}} %b,
; CHECK: store volatile {{i[0-9]+}} %a,
; CHECK: store volatile {{i[0-9]+}} %b,
; CHECK: store volatile {{i[0-9]+}} %a,
; CHECK-NOT: store
; CHECK: ret void
; KEEP-LABEL: @lanes(
; KEEP: phi
entry:
  br label %loop
loop:
  %i = phi i16 [ 0, %entry ], [ %next, %loop ]
  %p = getelementptr [2 x i16], ptr %dst, i16 %i
  %q = getelementptr i16, ptr %p, i16 1
  store volatile i16 %b, ptr %q, align 2
  store volatile i16 %a, ptr %p, align 2
  %next = add i16 %i, 1
  %done = icmp eq i16 %next, 3
  br i1 %done, label %exit, label %loop
exit:
  ret void
}

; The exit check runs once more than the store. A stride need not be one word.
define void @pretested(ptr %dst, i16 %v) minsize optsize {
; CHECK-LABEL: @pretested(
; CHECK-NOT: phi
; CHECK-COUNT-4: store volatile
; CHECK-NOT: store
; CHECK: ret void
; KEEP-LABEL: @pretested(
; KEEP: phi
entry:
  br label %loop
loop:
  %i = phi i16 [ 0, %entry ], [ %next, %body ]
  %done = icmp eq i16 %i, 4
  br i1 %done, label %exit, label %body
body:
  %p = getelementptr [3 x i16], ptr %dst, i16 %i
  store volatile i16 %v, ptr %p, align 2
  %next = add i16 %i, 1
  br label %loop
exit:
  ret void
}

; The last displacement exceeds the signed seven-bit word field.
define void @out_of_range(ptr %dst, i16 %v) optsize {
; CHECK-LABEL: @out_of_range(
; CHECK: phi
entry:
  br label %loop
loop:
  %i = phi i16 [ 0, %entry ], [ %next, %loop ]
  %p = getelementptr [32 x i16], ptr %dst, i16 %i
  store i16 %v, ptr %p, align 2
  %next = add i16 %i, 1
  %done = icmp eq i16 %next, 3
  br i1 %done, label %exit, label %loop
exit:
  ret void
}

; Two distant output streams cannot use the single-stride cost model.
define void @separate_streams(ptr %dst, i16 %v) optsize {
; CHECK-LABEL: @separate_streams(
; CHECK: phi
entry:
  br label %loop
loop:
  %i = phi i16 [ 0, %entry ], [ %next, %loop ]
  %p = getelementptr i16, ptr %dst, i16 %i
  %q = getelementptr i16, ptr %p, i16 8
  store i16 %v, ptr %p, align 2
  store i16 %v, ptr %q, align 2
  %next = add i16 %i, 1
  %done = icmp eq i16 %next, 3
  br i1 %done, label %exit, label %loop
exit:
  ret void
}

; An additional loop-carried computation would also be duplicated.
define i16 @accumulate(ptr %dst, i16 %v) optsize {
; CHECK-LABEL: @accumulate(
; CHECK: phi
entry:
  br label %loop
loop:
  %i = phi i16 [ 0, %entry ], [ %next, %loop ]
  %sum = phi i16 [ %v, %entry ], [ %new, %loop ]
  %p = getelementptr i16, ptr %dst, i16 %i
  store i16 %v, ptr %p, align 2
  %new = add i16 %sum, %i
  %next = add i16 %i, 1
  %done = icmp eq i16 %next, 3
  br i1 %done, label %exit, label %loop
exit:
  ret i16 %new
}

!0 = distinct !{!0, !1}
!1 = !{!"llvm.loop.unroll.disable"}
