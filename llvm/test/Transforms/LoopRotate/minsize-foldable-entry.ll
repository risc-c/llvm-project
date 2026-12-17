; RUN: opt -S -passes='loop-mssa(loop-rotate)' -verify-memoryssa < %s | FileCheck %s --check-prefixes=ROTATE,KEEP
; RUN: opt -S -passes='loop-rotate<no-header-duplication>' < %s | FileCheck %s --check-prefixes=DISABLED,KEEP
; RUN: opt -S -passes=loop-rotate -rotation-max-header-size=1 < %s | FileCheck %s --check-prefixes=DISABLED,KEEP

target datalayout = "e-n8:16:32"

; The entry test disappears and the latch no longer needs a separate jump.
define i32 @count_down(ptr %p) minsize {
; ROTATE-LABEL: @count_down(
; ROTATE: entry:
; ROTATE-NEXT: br label %body
; ROTATE: body:
; ROTATE: %done = icmp eq i16 %dec, 0
; ROTATE-NEXT: br i1 %done, label %exit, label %body
; DISABLED-LABEL: @count_down(
; DISABLED: br label %header
entry:
  br label %header
header:
  %sum = phi i32 [ 0, %entry ], [ %add, %body ]
  %n = phi i16 [ 17, %entry ], [ %dec, %body ]
  %done = icmp eq i16 %n, 0
  br i1 %done, label %exit, label %body
body:
  %v = load volatile i32, ptr %p
  %add = add i32 %sum, %v
  %dec = sub i16 %n, 1
  br label %header
exit:
  ret i32 %sum
}

; Late constant propagation can leave a bound wrapped in a min/max intrinsic.
; The outer header executes twice but the inner loop runs only once per call.
define void @one_body(ptr %p) minsize {
; ROTATE-LABEL: @one_body(
; ROTATE: entry:
; ROTATE-NEXT: %width = sext i16 1 to i32
; ROTATE-NEXT: %bound = call i32 @llvm.smax.i32(i32 %width, i32 0)
; ROTATE-NEXT: br label %inner.preheader
; ROTATE: %more = icmp ugt i32 %bound, %next
; ROTATE-NEXT: br i1 %more, label %inner.preheader, label %exit
; DISABLED-LABEL: @one_body(
; DISABLED: br label %outer
entry:
  %width = sext i16 1 to i32
  %bound = call i32 @llvm.smax.i32(i32 %width, i32 0)
  br label %outer
outer:
  %i = phi i32 [ 0, %entry ], [ %next, %latch ]
  %more = icmp ugt i32 %bound, %i
  br i1 %more, label %inner, label %exit
inner:
  %j = phi i32 [ 0, %outer ], [ %inc, %inner ]
  store volatile i32 %j, ptr %p
  %inc = add i32 %j, 1
  %again = icmp ult i32 %inc, 3
  br i1 %again, label %inner, label %latch
latch:
  %next = add nuw i32 %i, 1
  br label %outer
exit:
  ret void
}

declare i32 @llvm.smax.i32(i32, i32)

define void @wide_test(ptr %p) minsize {
; KEEP-LABEL: @wide_test(
; KEEP: entry:
; KEEP-NEXT: br label %header
entry:
  br label %header
header:
  %n = phi i64 [ 1, %entry ], [ %next, %body ]
  %more = icmp ult i64 %n, 4294967296
  br i1 %more, label %body, label %exit
body:
  store volatile i64 %n, ptr %p
  %next = shl i64 %n, 1
  br label %header
exit:
  ret void
}

define void @unknown_bound(ptr %p, i32 %limit) minsize {
; KEEP-LABEL: @unknown_bound(
; KEEP: entry:
; KEEP-NEXT: br label %header
entry:
  br label %header
header:
  %n = phi i32 [ 0, %entry ], [ %inc, %body ]
  %more = icmp ult i32 %n, %limit
  br i1 %more, label %body, label %exit
body:
  store volatile i32 %n, ptr %p
  %inc = add i32 %n, 1
  br label %header
exit:
  ret void
}

define void @zero_body(ptr %p) minsize {
; KEEP-LABEL: @zero_body(
; KEEP: entry:
; KEEP-NEXT: br label %header
entry:
  br label %header
header:
  %n = phi i32 [ 0, %entry ], [ %dec, %body ]
  %done = icmp eq i32 %n, 0
  br i1 %done, label %exit, label %body
body:
  store volatile i32 %n, ptr %p
  %dec = sub i32 %n, 1
  br label %header
exit:
  ret void
}

define void @extra_work(ptr %p) minsize {
; KEEP-LABEL: @extra_work(
; KEEP: entry:
; KEEP-NEXT: br label %header
entry:
  br label %header
header:
  %n = phi i32 [ 0, %entry ], [ %inc, %body ]
  store volatile i32 %n, ptr %p
  %more = icmp ult i32 %n, 5
  br i1 %more, label %body, label %exit
body:
  %inc = add i32 %n, 1
  br label %header
exit:
  ret void
}
