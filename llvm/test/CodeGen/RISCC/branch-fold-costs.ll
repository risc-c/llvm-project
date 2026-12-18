; REQUIRES: riscc-registered-target
; RUN: opt -mtriple=riscc -mcpu=full -passes='print<cost-model>' -cost-kind=throughput -disable-output %s 2>&1 | FileCheck %s --check-prefixes=FOLD,COMMON
; RUN: opt -mtriple=riscc -mcpu=full -mattr=+rc32 -passes='print<cost-model>' -cost-kind=latency -disable-output %s 2>&1 | FileCheck %s --check-prefixes=FOLD,COMMON
; RUN: opt -mtriple=riscc -mcpu=full -passes='print<cost-model>' -cost-kind=code-size -disable-output %s 2>&1 | FileCheck %s --check-prefixes=BASE,COMMON
; RUN: opt -mtriple=riscc -mcpu=nano -passes='print<cost-model>' -cost-kind=throughput -disable-output %s 2>&1 | FileCheck %s --check-prefixes=BASE,COMMON

; The hot backedge can be either IR successor. The branch occupies space
; even if the BTB skips it, and the condition itself still needs computing.
; COMMON-LABEL: function 'hot'
; COMMON: cost of 1 for instruction: %done = icmp
; FOLD: cost of 0 for instruction: br i1 %done
; BASE: cost of 1 for instruction: br i1 %done
; COMMON: cost of 1 for instruction: ret void
define void @hot(i16 %n) "tune-cpu"="branch-fold" {
entry:
  br label %loop
loop:
  %i = phi i16 [ %n, %entry ], [ %next, %loop ]
  %next = add i16 %i, -1
  %done = icmp eq i16 %next, 0
  br i1 %done, label %exit, label %loop, !prof !0
exit:
  ret void
}

; COMMON-LABEL: function 'cold'
; COMMON: cost of 1 for instruction: br i1 %again
define void @cold(i16 %n) "tune-cpu"="branch-fold" {
entry:
  br label %loop
loop:
  %i = phi i16 [ %n, %entry ], [ %next, %loop ]
  %next = add i16 %i, -1
  %again = icmp ne i16 %next, 0
  br i1 %again, label %loop, label %exit, !prof !0
exit:
  ret void
}

; COMMON-LABEL: function 'poll'
; COMMON: cost of 1 for instruction: br i1 %busy
define void @poll(ptr %p) "tune-cpu"="branch-fold" {
entry:
  br label %loop
loop:
  %x = load volatile i16, ptr %p, align 2
  %busy = icmp ne i16 %x, 0
  br i1 %busy, label %loop, label %exit
exit:
  ret void
}

; COMMON-LABEL: function 'jump'
; FOLD: cost of 0 for instruction: br label %next
; BASE: cost of 1 for instruction: br label %next
; COMMON: cost of 1 for instruction: call void @helper
; COMMON: cost of 1 for instruction: br label %exit
define void @jump(ptr %p) "tune-cpu"="branch-fold" {
  store i16 0, ptr %p, align 2
  br label %next
next:
  call void @helper()
  br label %exit
exit:
  ret void
}

define internal void @helper() noinline section ".text.jalz.helper" {
  ret void
}

!0 = !{!"branch_weights", i32 1, i32 15}
