; RUN: llc -mtriple=riscc -mcpu=full -verify-machineinstrs -stop-after=finalize-isel %s -o - | FileCheck %s
; RUN: sed 's/i16/i32/g' %s | llc -mtriple=riscc -mcpu=full -mattr=+rc32 -verify-machineinstrs -stop-after=finalize-isel -o - | FileCheck %s
; RUN: llc -mtriple=riscc -mcpu=full -verify-machineinstrs -stop-after=virtregrewriter %s -o - | FileCheck %s --check-prefix=RA
; RUN: sed 's/optsize//g' %s | llc -mtriple=riscc -mcpu=full -verify-machineinstrs -stop-after=finalize-isel -o - | FileCheck %s --check-prefix=BASE
; RUN: sed 's/24 x i8/256 x i8/g' %s | llc -mtriple=riscc -mcpu=full -verify-machineinstrs -stop-after=finalize-isel -o - | FileCheck %s --check-prefix=BASE

; The two arms use different offsets across a call. Keep the addresses
; independent so the allocator can reconstruct them on their use paths.
; CHECK-LABEL: name: packet
; CHECK: bb.0.entry:
; CHECK-DAG: FRAMEADDR{{(32)?}} %stack.0.buf, 3
; CHECK-DAG: FRAMEADDR{{(32)?}} %stack.0.buf, 12
; CHECK-DAG: FRAMEADDR{{(32)?}} %stack.0.buf, 17
; CHECK: bb.1.loop:
; RA-LABEL: name: packet
; RA: bb.{{[0-9]+}}.left:
; RA: FRAMEADDR %stack.0.buf, 3
; RA: bb.{{[0-9]+}}.right:
; RA: FRAMEADDR %stack.0.buf, 12
; BASE-LABEL: name: packet
; BASE: bb.0.entry:
; BASE-NOT: FRAMEADDR %stack.0.buf, {{[1-9]}}
; BASE: bb.1.loop:

declare void @fill(ptr, i16)
declare i16 @consume(ptr, i16)

define i16 @packet(i16 %n, i16 %salt) optsize {
entry:
  %buf = alloca [24 x i8], align 2
  %a = getelementptr i8, ptr %buf, i16 3
  %b = getelementptr i8, ptr %buf, i16 12
  %c = getelementptr i8, ptr %buf, i16 17
  br label %loop

loop:
  %k = phi i16 [ %n, %entry ], [ %dec, %join ]
  %v = phi i16 [ %salt, %entry ], [ %out, %join ]
  call void @fill(ptr %buf, i16 %k)
  %cond = icmp ult i16 %v, %k
  br i1 %cond, label %left, label %right

left:
  %l = call i16 @consume(ptr %a, i16 %v)
  br label %join

right:
  %r = call i16 @consume(ptr %b, i16 %v)
  br label %join

join:
  %m = phi i16 [ %l, %left ], [ %r, %right ]
  %t = load i8, ptr %c
  %u = zext i8 %t to i16
  %out = add i16 %m, %u
  %dec = sub i16 %k, 1
  %done = icmp eq i16 %dec, 0
  br i1 %done, label %exit, label %loop

exit:
  ret i16 %out
}
