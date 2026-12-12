; REQUIRES: riscc-registered-target
; RUN: llc -O3 -mtriple=riscc -mcpu=full -verify-machineinstrs %s -o - | FileCheck %s
; RUN: sed 's/i16/i32/g' %s | llc -O3 -mtriple=riscc -mcpu=full -mattr=+rc32 -verify-machineinstrs -o - | FileCheck %s
; RUN: sed 's/) {/) optsize {/' %s | llc -O3 -mtriple=riscc -mcpu=full -verify-machineinstrs -o - | FileCheck %s --check-prefix=SIZE

; One byte stream, no multiplication. The load-use gap can be filled by
; advancing the source pointer before the xor.
; CHECK-LABEL: checksum:
; CHECK: andi r0, 1
; CHECK: ldb
; CHECK-NEXT: addi {{r[1-6]}}, 2
; CHECK-NEXT: xor
; CHECK: ldb
; CHECK: addi r0, -2
; CHECK: xor
; CHECK: bnez
; SIZE-LABEL: checksum:
; SIZE-NOT: andi r0, 1
; SIZE: ldb
; SIZE-NOT: ldb
; SIZE: bnez
define i16 @checksum(ptr %start, i16 %count, i16 %seed) {
entry:
  br label %body
body:
  %p = phi ptr [ %start, %entry ], [ %next, %body ]
  %n = phi i16 [ %count, %entry ], [ %dec, %body ]
  %acc = phi i16 [ %seed, %entry ], [ %result, %body ]
  %byte = load i8, ptr %p
  %x = zext i8 %byte to i16
  %result = xor i16 %acc, %x
  %next = getelementptr i8, ptr %p, i16 2
  %dec = add i16 %n, -1
  %done = icmp eq i16 %dec, 0
  br i1 %done, label %exit, label %body
exit:
  ret i16 %result
}
