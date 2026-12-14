; REQUIRES: riscc-registered-target
; RUN: llc -mtriple=riscc -mcpu=full -verify-machineinstrs %s -o - | FileCheck %s
; RUN: llc -mtriple=riscc -mcpu=full -mattr=+rc32 -verify-machineinstrs %s -o - | FileCheck %s
; RUN: llc -mtriple=riscc -mcpu=full -stop-after=riscc-call-policy %s -o - | FileCheck %s --check-prefix=POLICY
; RUN: llc -enable-new-pm -mtriple=riscc -mcpu=full -mattr=+rc32 -stop-after=riscc-call-policy %s -o - | FileCheck %s --check-prefix=POLICY

; Speed-oriented leaf calls can consume all six native arguments directly.
; CHECK-LABEL: mix:
; CHECK-NOT: ld{{[ \t]}}
; CHECK: st r4, [r3 + 0]
; CHECK: st r6, [r5 + 0]
; CHECK: ret s3
; POLICY: define internal ptr @mix({{.*}}) #[[LEAF:[0-9]+]]
define internal ptr @mix(ptr %a, ptr %b, ptr %c, ptr %d, ptr %e, ptr %f) noinline {
  store ptr %b, ptr %a
  store ptr %d, ptr %c
  store ptr %f, ptr %e
  ret ptr %a
}

; Reject nested calls and forwarded tail calls, including stale annotations.
; POLICY: define internal ptr @nested({{.*}}) #[[PLAIN:[0-9]+]]
define internal ptr @nested(ptr %a, ptr %b, ptr %c, ptr %d) #0 {
  %r = call ptr @mix(ptr %a, ptr %b, ptr %c, ptr %d, ptr %a, ptr %c)
  ret ptr %r
}
; POLICY: define internal ptr @forwarded({{.*}}) #[[PLAIN]]
define internal ptr @forwarded(ptr %a, ptr %b, ptr %c, ptr %d) #0 {
  ret ptr %d
}
define ptr @entry(ptr %a, ptr %b, ptr %c, ptr %d) {
  %x = call ptr @nested(ptr %a, ptr %b, ptr %c, ptr %d)
  %y = tail call ptr @forwarded(ptr %x, ptr %b, ptr %c, ptr %d)
  ret ptr %y
}
attributes #0 = { noinline "riscc-private-reg-args"="4" }
; POLICY: attributes #[[LEAF]] = { noinline {{.*}}"riscc-private-reg-args"="6"
; POLICY: attributes #[[PLAIN]] = { noinline "riscc-link-register"="s3" "target-cpu"=
