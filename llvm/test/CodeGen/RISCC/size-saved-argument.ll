; REQUIRES: riscc-registered-target
; RUN: llc -mtriple=riscc-none-elf -mcpu=full -verify-machineinstrs < %s | FileCheck %s

; The link still needs a slot. No GPR should be saved just for the literal.
declare i16 @step(i16, i16)

define i16 @twice(i16 %x) optsize {
; CHECK-LABEL: twice:
; CHECK: addi r7, -2
; CHECK: ldi16 r2, 2345
; CHECK: jall s3, step
; CHECK: ldi16 r2, 2345
; CHECK: addi r7, 2
; CHECK: jall s0, step
  %y = call i16 @step(i16 %x, i16 2345)
  %z = tail call i16 @step(i16 %y, i16 2345)
  ret i16 %z
}

; With three copies the extra literal words no longer break even before
; save/restore costs. Keep the shared definition.
define i16 @three(i16 %x) minsize optsize {
; CHECK-LABEL: three:
; CHECK: ldi16 [[REG:r[456]]], 8765
; CHECK: mov r1, [[REG]]
; CHECK: jall s3, step
; CHECK: mov r1, [[REG]]
; CHECK: jall s3, step
; CHECK: mov r1, [[REG]]
; CHECK: jall s0, step
  %y = call i16 @step(i16 8765, i16 %x)
  %z = call i16 @step(i16 8765, i16 %y)
  %w = tail call i16 @step(i16 8765, i16 %z)
  ret i16 %w
}
