; REQUIRES: riscc-registered-target
; RUN: opt -passes=riscc-prepare -verify-each -S %s | FileCheck %s
; RUN: sed 's/p:32:32/p:16:16/' %s | opt -passes=riscc-prepare -verify-each -S | FileCheck %s
; RUN: sed 's/ mustprogress {/ {/' %s | opt -passes=riscc-prepare -verify-each -S | FileCheck %s --check-prefix=KEEP
; RUN: sed 's/ mustprogress {/ mustprogress optsize {/' %s | opt -passes=riscc-prepare -verify-each -S | FileCheck %s --check-prefix=KEEP
; RUN: sed 's/ mustprogress {/ mustprogress minsize optsize {/' %s | opt -passes=riscc-prepare -verify-each -S | FileCheck %s --check-prefix=KEEP
; RUN: sed 's/, !tbaa !3//' %s | opt -passes=riscc-prepare -verify-each -S | FileCheck %s --check-prefix=KEEP
; RUN: sed 's/!tbaa !3/!tbaa !4/g' %s | opt -passes=riscc-prepare -verify-each -S | FileCheck %s --check-prefix=KEEP
; RUN: sed 's/ptr %field, align 4/ptr %field, align 4, !invariant.group !5/' %s | opt -passes=riscc-prepare -verify-each -S | FileCheck %s --check-prefix=KEEP
; RUN: sed 's/store ptr/store volatile ptr/' %s | opt -passes=riscc-prepare -verify-each -S | FileCheck %s --check-prefix=KEEP
; RUN: sed 's/load i32/load volatile i32/' %s | opt -passes=riscc-prepare -verify-each -S | FileCheck %s --check-prefix=KEEP
; RUN: sed 's/load ptr, ptr %field,/load atomic ptr, ptr %field monotonic,/' %s | opt -passes=riscc-prepare -verify-each -S | FileCheck %s --check-prefix=KEEP
; RUN: sed 's/ptr %cursor, i32 8/ptr %cursor, i32 4/' %s | opt -passes=riscc-prepare -verify-each -S | FileCheck %s --check-prefix=KEEP
; RUN: sed 's/\[ %%start, %entry \]/[ %%seed, %entry ]/' %s | opt -passes=riscc-prepare -verify-each -S | FileCheck %s --check-prefix=KEEP
; RUN: sed '/^  %bits =/i\  store i32 1, ptr %cursor' %s | opt -passes=riscc-prepare -verify-each -S | FileCheck %s --check-prefix=KEEP
; RUN: sed '/^  %bits =/i\  call void @observe()' %s | opt -passes=riscc-prepare -verify-each -S | FileCheck %s --check-prefix=KEEP
; RUN: sed 's/and i32 %%status, 37/freeze i32 %%status/' %s | opt -passes=riscc-prepare -verify-each -S | FileCheck %s --check-prefix=KEEP
; RUN: sed '/^  %bits =/i\  %fp = bitcast i32 %%status to float' %s | opt -passes=riscc-prepare -verify-each -S | FileCheck %s --check-prefix=KEEP
; RUN: sed '/^  %result =/d;s/^  ret ptr %result/  %escaped = phi ptr [ %node, %update ], [ %node, %done ]\n  br i1 false, label %done, label %exit\nexit:\n  ret ptr %escaped/' %s | opt -passes=riscc-prepare -verify-each -S | FileCheck %s --check-prefix=KEEP

target datalayout = "e-p:32:32-i32:32-n8:16:32"
target triple = "riscc-none-elf"
declare void @observe()

; CHECK-LABEL: @append(
; CHECK: %walk.prev = phi ptr [ %seed, %entry ], [ %cursor, %step ]
; CHECK: %link = load ptr, ptr %field
; CHECK: store ptr %walk.prev, ptr %field
; CHECK: %walk.rest = phi ptr [ %cursor, %search ], [ null, %step ]
; CHECK: %walk.last = phi ptr [ %walk.prev, %search ], [ %cursor, %step ]
; CHECK: br i1 {{.*}}, label %done, label %update
; CHECK: %node = phi ptr [ %walk.rest, %join ]
; CHECK: %prev = phi ptr [ %walk.last, %join ]
; CHECK: %result = phi ptr [ %node, %update ], [ %walk.last, %join ]
; KEEP-LABEL: @append(
; KEEP-NOT: walk.
; KEEP: done:
define ptr @append(ptr %start, ptr %seed) mustprogress {
entry:
  br label %search
search:
  %cursor = phi ptr [ %start, %entry ], [ %link, %step ]
  %status = load i32, ptr %cursor, align 4, !tbaa !3
  %bits = and i32 %status, 37
  %match = icmp eq i32 %bits, 0
  br i1 %match, label %join, label %step
step:
  %field = getelementptr inbounds i8, ptr %cursor, i32 8
  %link = load ptr, ptr %field, align 4
  %more = icmp ne ptr null, %link
  br i1 %more, label %search, label %join
join:
  br label %update
update:
  %node = phi ptr [ %start, %join ], [ %next, %update ]
  %prev = phi ptr [ %seed, %join ], [ %node, %update ]
  %slot = getelementptr inbounds i8, ptr %node, i32 8
  %next = load ptr, ptr %slot, align 4
  store ptr %prev, ptr %slot, align 4, !tbaa !4
  %stop = icmp eq ptr %next, null
  br i1 %stop, label %done, label %update
done:
  %result = phi ptr [ %node, %update ]
  ret ptr %result
}

; CHECK-LABEL: @choose(
; CHECK: store ptr %walk.prev{{.*}}, ptr %a
; CHECK: store ptr %walk.prev{{.*}}, ptr %b
; CHECK: %walk.rest = phi ptr
; CHECK: icmp eq ptr %walk.rest, null
; CHECK: br i1 {{.*}}, label %exit, label %init
; CHECK: %out = phi ptr [ %walk.last, %join ], [ %cur, %reverse ]
define ptr @choose(ptr %p, ptr %key, i1 %which) mustprogress {
entry:
  br i1 %which, label %left, label %right
left:
  %a = phi ptr [ %p, %entry ], [ %x, %advance ]
  %found = icmp eq ptr %a, %key
  br i1 %found, label %join, label %advance
advance:
  %x = load ptr, ptr %a, align 4
  %end = icmp eq ptr %x, null
  br i1 %end, label %join, label %left
right:
  %b = phi ptr [ %p, %entry ], [ %y, %skip ]
  %keep = icmp ult ptr %b, %key
  br i1 %keep, label %skip, label %join
skip:
  %y = load ptr, ptr %b, align 4
  %again = icmp ne ptr %y, null
  br i1 %again, label %right, label %join
join:
  %empty = icmp eq ptr %p, null
  br i1 %empty, label %exit, label %init
init:
  br label %reverse
reverse:
  %cur = phi ptr [ %p, %init ], [ %n, %reverse ]
  %last = phi ptr [ null, %init ], [ %cur, %reverse ]
  %n = load ptr, ptr %cur, align 4
  store ptr %last, ptr %cur, align 4
  %done = icmp ne ptr %n, null
  br i1 %done, label %reverse, label %exit
exit:
  %out = phi ptr [ null, %join ], [ %cur, %reverse ]
  ret ptr %out
}

!0 = !{!"types"}
!1 = !{!"status", !0}
!2 = !{!"link", !0}
!3 = !{!1, !1, i64 0}
!4 = !{!2, !2, i64 0}
!5 = distinct !{}
