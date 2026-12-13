; REQUIRES: riscc-registered-target
; RUN: llc -mtriple=riscc -mcpu=full -mattr=+rc32 -verify-machineinstrs %s -o - | FileCheck %s
; RUN: sed 's/i32/i16/g' %s | llc -mtriple=riscc -mcpu=full -verify-machineinstrs -o - | FileCheck %s

; The exit edge is taken for values >= 93.
define void @packet_length(i32 %header, ptr %out) optsize {
; CHECK-LABEL: packet_length:
; CHECK-NOT: sltu
; CHECK: cmpi r{{[0-7]}}, 93
; CHECK-NEXT: bgez
  %length = and i32 %header, 511
  %ok = icmp ult i32 %length, 93
  br i1 %ok, label %write, label %exit
write:
  store volatile i32 %header, ptr %out
  br label %exit
exit:
  ret void
}

; Commuted comparison at the largest encodable normalized threshold.
define void @sample(ptr %p, i32 %value) minsize {
; CHECK-LABEL: sample:
; CHECK-NOT: sltu
; CHECK: cmpi r{{[0-7]}}, 127
; CHECK-NEXT: bltz
  %byte = load volatile i8, ptr %p
  %x = zext i8 %byte to i32
  %high = icmp ult i32 126, %x
  br i1 %high, label %write, label %exit
write:
  store volatile i32 %value, ptr %p
  br label %exit
exit:
  ret void
}

; An unrestricted native input can have its sign bit set.
define void @unknown_sign(i32 %x, ptr %out) optsize {
; CHECK-LABEL: unknown_sign:
; CHECK: sltu
  %ok = icmp ult i32 %x, 93
  br i1 %ok, label %write, label %exit
write:
  store volatile i32 %x, ptr %out
  br label %exit
exit:
  ret void
}

; 127 + 1 is outside the signed CMPI field.
define void @too_large(i32 %x, ptr %out) minsize {
; CHECK-LABEL: too_large:
; CHECK: sltu
  %field = and i32 %x, 511
  %ok = icmp ule i32 %field, 127
  br i1 %ok, label %write, label %exit
write:
  store volatile i32 %x, ptr %out
  br label %exit
exit:
  ret void
}

define void @speed(i32 %x, ptr %out) {
; CHECK-LABEL: speed:
; CHECK: sltu
  %field = and i32 %x, 511
  %ok = icmp ult i32 %field, 93
  br i1 %ok, label %write, label %exit
write:
  store volatile i32 %x, ptr %out
  br label %exit
exit:
  ret void
}
