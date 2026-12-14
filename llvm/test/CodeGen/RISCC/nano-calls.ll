; REQUIRES: riscc-registered-target
; RUN: llc -mtriple=riscc-none-elf -mcpu=nano -O0 -verify-machineinstrs < %s | FileCheck %s
; RUN: llc -mtriple=riscc-none-elf -mcpu=nano -O0 -verify-machineinstrs -stop-after=finalize-isel < %s | FileCheck %s --check-prefix=MIR

target triple = "riscc-none-elf"

declare i16 @callee(i16)

define i16 @non_leaf(i16 %value) {
; MIR-LABEL: name: non_leaf
; MIR:       %{{[0-9]+}}:gprnanocaller = COPY $r7
; MIR:       ADJCALLSTACKDOWN_NANO {{.*}}implicit-def dead $r6, implicit $r6
; MIR:       CALL_NANO @callee, csr_riscc_nano_callpreserved, implicit-def dead $r7
; MIR:       ADJCALLSTACKUP_NANO {{.*}}implicit-def dead $r6, implicit $r6
; CHECK-LABEL: non_leaf:
; CHECK:       st r1,
; CHECK:       st r7, [r6 + {{[0-9]+}}]
; CHECK:       ldi16 r0, callee
; CHECK-NEXT:  jalr r7, r0
; CHECK:       ld r7, [r6 + {{[0-9]+}}]
; CHECK:       ld r0,
; CHECK:       jalr r0, r7
  %result = call i16 @callee(i16 %value)
  %sum = add i16 %result, %value
  ret i16 %sum
}

define i16 @large_frame(i16 %a, i16 %b, i16 %c, i16 %d) {
; CHECK-LABEL: large_frame:
; CHECK:       ldi16 r0, 31{{[0-9]}}
; CHECK-NEXT:  sub r6, r6, r0
; CHECK:       st r4,
; CHECK:       st r7, [r6 + {{[0-9]+}}]
; CHECK:       ldi16 r0, callee
; CHECK-NEXT:  jalr r7, r0
; CHECK:       ld r7, [r6 + {{[0-9]+}}]
; CHECK:       ldi16 r0, 31{{[0-9]}}
; CHECK:       add r6, r6, r0
; CHECK:       jalr r0, r7
  %buffer = alloca [300 x i8], align 2
  %slot = getelementptr inbounds [300 x i8], ptr %buffer, i16 0, i16 299
  store volatile i8 7, ptr %slot, align 1
  %result = call i16 @callee(i16 %a)
  %saved = load volatile i8, ptr %slot, align 1
  %extended = zext i8 %saved to i16
  %sum0 = add i16 %result, %extended
  %sum1 = add i16 %sum0, %b
  %sum2 = add i16 %sum1, %c
  %sum3 = add i16 %sum2, %d
  ret i16 %sum3
}
