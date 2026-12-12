; REQUIRES: riscc-registered-target
; RUN: opt -passes=riscc-prepare -verify-each -S %s | FileCheck %s
; RUN: sed 's/p:16:16/p:32:32/g;s/i16/i32/g' %s | opt -passes=riscc-prepare -verify-each -S - | FileCheck %s
; RUN: sed 's/ptr %extra, i16 2/ptr %extra, i16 1/' %s | opt -passes=riscc-prepare -verify-each -S - | FileCheck %s --check-prefix=KEEP
; RUN: sed 's/ptr %base, i16 7/ptr %other, i16 7/' %s | opt -passes=riscc-prepare -verify-each -S - | FileCheck %s --check-prefix=KEEP
; RUN: sed 's/ptr %other) {/ptr %other) optsize {/' %s | opt -passes=riscc-prepare -verify-each -S - | FileCheck %s --check-prefix=KEEP

target datalayout = "e-p:16:16"
target triple = "riscc-none-elf"

; The exit value is the current pointer, not the next one. Reconstruct it
; only on the edge that needs it and drop no-wrap flags on the retained IV.
define ptr @parallel(ptr %base, ptr %other) {
; CHECK-LABEL: @parallel(
; CHECK: %initial = getelementptr i8, ptr %base, {{i16|i32}} 3
; CHECK-NOT: %second =
; CHECK: loop:
; CHECK-NOT: %extra =
; CHECK: %p = phi ptr
; CHECK: %next = getelementptr i8, ptr %p, {{i16|i32}} 2
; CHECK-NOT: address.exit
; CHECK: found:
; CHECK: %address.exit = getelementptr i8, ptr %p, {{i16|i32}} 4
; CHECK: %result = phi ptr [ %address.exit, %found ], [ %other, %loop ]
; KEEP-LABEL: @parallel(
; KEEP: %extra = phi ptr
; KEEP: %result = phi ptr [ %extra, %found ], [ %other, %loop ]
entry:
  %initial = getelementptr inbounds i8, ptr %base, i16 3
  %second = getelementptr i8, ptr %base, i16 7
  br label %loop
loop:
  %extra = phi ptr [ %second, %entry ], [ %advance, %loop ]
  %p = phi ptr [ %initial, %entry ], [ %next, %loop ]
  %c = load i8, ptr %p
  %next = getelementptr inbounds i8, ptr %p, i16 2
  %advance = getelementptr i8, ptr %extra, i16 2
  switch i8 %c, label %loop [ i8 0, label %done
                              i8 1, label %found ]
found:
  br label %done
done:
  %result = phi ptr [ %extra, %found ], [ %other, %loop ]
  ret ptr %result
}

; A use on the exiting edge would put the reconstruction inside the loop.
define ptr @hot_edge(ptr %base, i1 %skip) {
; CHECK-LABEL: @hot_edge(
; CHECK: %extra = phi ptr
; CHECK: %result = phi ptr [ %extra, %loop ], [ null, %entry ]
entry:
  br i1 %skip, label %exit, label %pre
pre:
  %initial = getelementptr i8, ptr %base, i16 1
  %second = getelementptr i8, ptr %base, i16 3
  br label %loop
loop:
  %extra = phi ptr [ %second, %pre ], [ %advance, %loop ]
  %p = phi ptr [ %initial, %pre ], [ %next, %loop ]
  %c = load i8, ptr %p
  %next = getelementptr i8, ptr %p, i16 1
  %advance = getelementptr i8, ptr %extra, i16 1
  %more = icmp ne i8 %c, 0
  br i1 %more, label %loop, label %exit
exit:
  %result = phi ptr [ %extra, %loop ], [ null, %entry ]
  ret ptr %result
}
