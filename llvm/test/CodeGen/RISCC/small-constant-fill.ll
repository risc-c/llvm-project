; REQUIRES: riscc-registered-target
; RUN: llc -mtriple=riscc-none-elf -mcpu=full -O2 -verify-machineinstrs < %s | FileCheck %s --check-prefixes=CHECK,RC16
; RUN: llc -mtriple=riscc-none-elf -mcpu=full -mattr=+rc32 -O2 -verify-machineinstrs < %s | FileCheck %s --check-prefixes=CHECK,RC32

declare void @llvm.memset.p0.i16(ptr, i8, i16, i1 immarg)
declare void @llvm.memset.p0.i32(ptr, i8, i32, i1 immarg)
declare void @llvm.memcpy.p0.p0.i32(ptr, ptr, i32, i1 immarg)

; The first element must remain untouched. Only the local object's base can
; have its alignment raised, so RC32 must peel the leading halfword.
define i16 @fill_suffix(i16 %i) optsize {
; CHECK-LABEL: fill_suffix:
; CHECK-NOT:   memset
; RC16-COUNT-7: st {{r[0-7]}},
; RC32-DAG:    sth {{r[0-7]}},
; RC32-DAG:    st {{r[0-7]}},
; RC32-DAG:    st {{r[0-7]}},
; RC32-DAG:    st {{r[0-7]}},
; CHECK-NOT:   memset
; CHECK:       ret s3
  %a = alloca [8 x i16], align 2
  %p = getelementptr inbounds i16, ptr %a, i16 1
  call void @llvm.memset.p0.i32(ptr align 2 %p, i8 -1, i32 14, i1 false)
  %q = getelementptr inbounds i16, ptr %a, i16 %i
  %v = load i16, ptr %q, align 2
  ret i16 %v
}

; An arbitrary pointer has no stronger alignment guarantee on RC32.
define void @fill_pointer(ptr %p) minsize optsize {
; CHECK-LABEL: fill_pointer:
; CHECK-NOT:   memset
; RC16-COUNT-7: st {{r[0-7]}},
; RC32-COUNT-7: sth {{r[0-7]}},
; CHECK:       ret s3
  call void @llvm.memset.p0.i16(ptr align 2 %p, i8 90, i16 14, i1 false)
  ret void
}

@uniform = private constant [10 x i8] c"xxxxxxxxxx", align 1

define void @copy_uniform(ptr %p) optsize {
; CHECK-LABEL: copy_uniform:
; CHECK-NOT:   memcpy
; RC16-COUNT-5: st {{r[0-7]}},
; RC32-COUNT-5: sth {{r[0-7]}},
; CHECK:       ret s3
  call void @llvm.memcpy.p0.p0.i32(ptr align 2 %p, ptr align 1 @uniform, i32 10, i1 false)
  ret void
}

define void @aligned_words(ptr %p) minsize optsize {
; CHECK-LABEL: aligned_words:
; RC16: memset
; RC32-NOT: memset
; RC32-COUNT-8: st {{r[0-7]}},
  call void @llvm.memset.p0.i32(ptr align 4 %p, i8 0, i32 32, i1 false)
  ret void
}

define void @large(ptr %p) optsize {
; CHECK-LABEL: large:
; CHECK:       memset
  call void @llvm.memset.p0.i32(ptr align 2 %p, i8 0, i32 18, i1 false)
  ret void
}

define void @volatile_fill(ptr %p) optsize {
; CHECK-LABEL: volatile_fill:
; CHECK:       memset
  call void @llvm.memset.p0.i32(ptr align 2 %p, i8 0, i32 14, i1 true)
  ret void
}

define void @unknown_source(ptr %p, ptr %src) optsize {
; CHECK-LABEL: unknown_source:
; CHECK:       memcpy
  call void @llvm.memcpy.p0.p0.i32(ptr align 2 %p, ptr align 2 %src, i32 14, i1 false)
  ret void
}
