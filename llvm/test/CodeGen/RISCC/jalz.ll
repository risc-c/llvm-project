; REQUIRES: riscc-registered-target
; RUN: llc -mtriple=riscc -mcpu=min -mattr=+jalz -verify-machineinstrs < %s | FileCheck %s
; RUN: llc -mtriple=riscc -mcpu=full -mattr=+rc32,+jalz -verify-machineinstrs < %s | FileCheck %s
; RUN: llc -mtriple=riscc -mcpu=nano -mattr=+jalz -verify-machineinstrs < %s | FileCheck %s --check-prefix=NANO
; RUN: llc -mtriple=riscc -mcpu=nano -mattr=-jalz -verify-machineinstrs < %s | FileCheck %s --check-prefix=NANO-OFF
; RUN: llc -mtriple=riscc -mcpu=nano -mattr=+jalz -stop-after=finalize-isel -verify-machineinstrs < %s | FileCheck %s --check-prefix=NANO-MIR
; RUN: llc -mtriple=riscc -mcpu=min -mattr=+jalz -stop-after=finalize-isel -verify-machineinstrs < %s | FileCheck %s --check-prefix=MAIN-MIR
; RUN: llc -mtriple=riscc -mcpu=full -verify-machineinstrs < %s | FileCheck %s --check-prefix=OFF
; RUN: llc -mtriple=riscc -mcpu=sys -mattr=+rc32,+jalz -filetype=obj -o - < %s | llvm-readobj -r - | FileCheck %s --check-prefix=REL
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
; NANO-OFF-LABEL: caller:
; NANO-OFF-NOT: jalz
; NANO-OFF: ldi16 r0, near
; NANO-OFF-NEXT: jalr r7, r0
; NANO-MIR: JALZ_NANO @near, {{.*}}implicit-def {{(dead )?}}$r7
; MAIN-MIR: JALZ @near, {{.*}}implicit-def {{(dead )?}}$s7
; OFF-LABEL: caller:
; OFF-NOT: jalz
; OFF: jall s7, near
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
