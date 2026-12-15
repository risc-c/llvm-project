; REQUIRES: riscc-registered-target
; RUN: llc -mtriple=riscc -mcpu=full -verify-machineinstrs -stop-after=finalize-isel < %s | FileCheck %s --check-prefix=MAIN
; RUN: llc -mtriple=riscc -mcpu=full -mattr=+rc32 -verify-machineinstrs -stop-after=finalize-isel < %s | FileCheck %s --check-prefix=MAIN
; RUN: llc -mtriple=riscc -mcpu=nano -verify-machineinstrs -stop-after=finalize-isel < %s | FileCheck %s --check-prefix=NANO

declare fastcc i16 @fast(i16)
declare i16 @ordinary(i16)
declare fastcc i16 @four(i16, i16, i16, i16)

define i16 @size_os(i16 %x) optsize {
; MAIN-LABEL: name: size_os
; MAIN: TAIL{{16|32_LITERAL}} @fast
; NANO-LABEL: name: size_os
; NANO: CALL_NANO @fast
  %r = tail call fastcc i16 @fast(i16 %x)
  ret i16 %r
}

; A local callee reached only by this sibling transfer inherits S3.
define internal fastcc i16 @local_fast(i16 %x) noinline minsize {
  %r = add i16 %x, 1
  ret i16 %r
}

define i16 @size_oz(i16 %x) minsize {
; MAIN-LABEL: name: size_oz
; MAIN: TAIL{{16|32_LITERAL}} @local_fast, {{.*}}implicit $s3
; NANO-LABEL: name: size_oz
; NANO: CALL_NANO @local_fast
  %r = tail call fastcc i16 @local_fast(i16 %x)
  ret i16 %r
}

define i16 @speed(i16 %x) {
; MAIN-LABEL: name: speed
; MAIN: CALL{{16|32_LITERAL}} @fast
  %r = tail call fastcc i16 @fast(i16 %x)
  ret i16 %r
}

define i16 @indirect(ptr %fn, i16 %x) optsize {
; MAIN-LABEL: name: indirect
; MAIN: CALL{{(32)?}} {{.*}}csr_
  %r = tail call fastcc i16 %fn(i16 %x)
  ret i16 %r
}

define fastcc i16 @reverse(i16 %x) optsize {
; MAIN-LABEL: name: reverse
; MAIN: CALL{{16|32_LITERAL}} @ordinary
  %r = tail call i16 @ordinary(i16 %x)
  ret i16 %r
}

define i16 @new_stack_slot(i16 %x) optsize {
; MAIN-LABEL: name: new_stack_slot
; MAIN: CALL{{16|32_LITERAL}} @four
  %r = tail call fastcc i16 @four(i16 %x, i16 %x, i16 %x, i16 %x)
  ret i16 %r
}

; Private register assignment makes R4 call-clobbered, but the public
; caller must preserve it. This is not a reusable stack argument.
define internal fastcc i16 @four_regs(i16 %a, i16 %b, i16 %c, i16 %d) optsize {
  ret i16 %d
}

define i16 @private_args(i16 %x) optsize {
; MAIN-LABEL: name: private_args
; MAIN: LINK_S7_CALL{{16|32_LITERAL}} @four_regs
  %r = tail call fastcc i16 @four_regs(i16 %x, i16 %x, i16 %x, i16 %x)
  ret i16 %r
}

define i16 @varargs(i16 %x, ...) optsize {
; MAIN-LABEL: name: varargs
; MAIN: CALL{{16|32_LITERAL}} @fast
  %r = tail call fastcc i16 @fast(i16 %x)
  ret i16 %r
}

define void @different_result(i16 %x) optsize {
; MAIN-LABEL: name: different_result
; MAIN: TAIL{{16|32_LITERAL}} @fast
  %r = tail call fastcc i16 @fast(i16 %x)
  ret void
}

define i16 @same_cc(i16 %x) optsize {
; MAIN-LABEL: name: same_cc
; MAIN: TAIL{{16|32_LITERAL}} @ordinary
  %r = tail call i16 @ordinary(i16 %x)
  ret i16 %r
}

; A non-tail use keeps the private link. A sibling caller must transfer S3.
define internal fastcc i16 @mixed(i16 %x) noinline optsize {
  ret i16 %x
}

define i16 @tail_mixed(i16 %x) optsize {
; MAIN-LABEL: name: tail_mixed
; MAIN: LINK_S7_TAIL{{16|32_LITERAL}} @mixed
  %r = tail call fastcc i16 @mixed(i16 %x)
  ret i16 %r
}

define i16 @call_mixed(i16 %x) optsize {
; MAIN-LABEL: name: call_mixed
; MAIN: LINK_S7_CALL{{16|32_LITERAL}} @mixed
  %r = call fastcc i16 @mixed(i16 %x)
  %sum = add i16 %r, 1
  ret i16 %sum
}
