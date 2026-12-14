; REQUIRES: riscc-registered-target
; RUN: llc -mtriple=riscc -mcpu=full -mattr=+rc32 -verify-machineinstrs %s -o - | FileCheck %s
; RUN: sed 's/i32/i16/g; s/268435456/4096/g; s/8388608/256/g' %s | llc -mtriple=riscc -mcpu=full -verify-machineinstrs -o - | FileCheck %s

define void @if_set(i32 %x, ptr %out) optsize {
; CHECK-LABEL: if_set:
; CHECK: slli r0, r1, 3
; CHECK-NEXT: bgez
  %mask = and i32 %x, 268435456
  %cond = icmp ne i32 %mask, 0
  br i1 %cond, label %store, label %done
store:
  store volatile i32 %x, ptr %out
  br label %done
done:
  ret void
}

define void @if_clear(i32 %x, ptr %out) minsize optsize {
; CHECK-LABEL: if_clear:
; CHECK: slli r0, r1, {{[78]}}
; CHECK-NEXT: bltz
  %mask = and i32 %x, 8388608
  %cond = icmp eq i32 %mask, 0
  br i1 %cond, label %store, label %done
store:
  store volatile i32 %x, ptr %out
  br label %done
done:
  ret void
}

define void @more_than_one_bit(i32 %x, ptr %out) optsize {
; CHECK-LABEL: more_than_one_bit:
; CHECK-NOT: bgez
; CHECK: beqz
  %mask = and i32 %x, 4352
  %cond = icmp ne i32 %mask, 0
  br i1 %cond, label %store, label %done
store:
  store volatile i32 %x, ptr %out
  br label %done
done:
  ret void
}
