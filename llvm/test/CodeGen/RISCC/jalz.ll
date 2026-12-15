; REQUIRES: riscc-registered-target
; RUN: llc -mtriple=riscc -mcpu=min -verify-machineinstrs < %s | FileCheck %s
; RUN: llc -mtriple=riscc -mcpu=full -mattr=+rc32 -verify-machineinstrs < %s | FileCheck %s
; RUN: llc -mtriple=riscc -mcpu=nano -verify-machineinstrs < %s | FileCheck %s --check-prefix=NANO
; RUN: llc -mtriple=riscc -mcpu=nano -stop-after=finalize-isel -verify-machineinstrs < %s | FileCheck %s --check-prefix=NANO-MIR
; RUN: llc -mtriple=riscc -mcpu=min -stop-after=finalize-isel -verify-machineinstrs < %s | FileCheck %s --check-prefix=MAIN-MIR
; RUN: llc -mtriple=riscc -mcpu=sys -mattr=+rc32 -filetype=obj -o - < %s | llvm-readobj -r - | FileCheck %s --check-prefix=REL
;
; CHECK-LABEL: caller:
; CHECK: jalz near
; CHECK-NOT: jalz
; CHECK-LABEL: sibling:
; CHECK-NOT: jalz
; CHECK-LABEL: public_caller:
; CHECK-NOT: jalz
; CHECK: {{jall s3, public_near|jalr s3, r0}}
; NANO-LABEL: caller:
; NANO: jalz near
; NANO: ldi16 r0, ordinary
; NANO-NEXT: jalr r7, r0
; NANO-LABEL: sibling:
; NANO-NOT: jalz
; NANO-LABEL: public_caller:
; NANO: jalz public_near
; NANO-MIR: JALZ_NANO @near, {{.*}}implicit-def {{(dead )?}}$r7
; MAIN-MIR: JALZ @near, {{.*}}implicit-def {{(dead )?}}$s7
; REL: R_RISCC_JALZ8 .text.jalz.lib 0x0
; REL-NOT: R_RISCC_JALZ8

define internal i16 @near(i16 %x) noinline section ".text.jalz.lib" {
  ret i16 %x
}

declare i16 @public_near(i16) section ".text.jalz.lib"
declare i16 @ordinary(i16)

define i16 @caller(i16 %x) {
  %y = call i16 @near(i16 %x)
  %z = call i16 @ordinary(i16 %y)
  ret i16 %z
}

define i16 @sibling(i16 %x) {
  %y = tail call i16 @near(i16 %x)
  ret i16 %y
}

define i16 @public_caller(i16 %x) {
  %y = call i16 @public_near(i16 %x)
  ret i16 %y
}
