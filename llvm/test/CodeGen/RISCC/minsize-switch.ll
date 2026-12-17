; REQUIRES: riscc-registered-target
; RUN: llc -mtriple=riscc -mcpu=full -mattr=+rc32 -verify-machineinstrs %s -o - | FileCheck %s --check-prefixes=TREE,COMMON
; RUN: llc -mtriple=riscc -mcpu=full -verify-machineinstrs %s -o - | FileCheck %s --check-prefixes=LINEAR,COMMON
; RUN: llc -mtriple=riscc -mcpu=full -mattr=+rc32 -O0 -verify-machineinstrs %s -o - | FileCheck %s --check-prefixes=LINEAR,COMMON

; Sparse byte dispatch with shared destinations and unsorted cases. Check
; for ordering comparisons in both halves, not a particular pivot or layout.
; TREE-LABEL: sparse:
; TREE-COUNT-3: b{{lt|ge}}z
; LINEAR-LABEL: sparse:
; LINEAR-NOT: b{{lt|ge}}z
; COMMON: .Lfunc_end
define i16 @sparse(ptr %p) minsize optsize {
  %x = load i8, ptr %p
  switch i8 %x, label %other [
    i8 91, label %a
    i8 17, label %b
    i8 58, label %c
    i8 3, label %d
    i8 79, label %e
    i8 46, label %a
    i8 111, label %b
    i8 32, label %f
  ]
a: ret i16 1
b: ret i16 2
c: ret i16 3
d: ret i16 4
e: ret i16 5
f: ret i16 6
other: ret i16 0
}

; COMMON-LABEL: small:
; COMMON-NOT: b{{lt|ge}}z
; COMMON: .Lfunc_end
define i16 @small(i16 %x) minsize optsize {
  switch i16 %x, label %other [
    i16 3, label %a
    i16 17, label %b
    i16 32, label %c
    i16 46, label %d
  ]
a: ret i16 1
b: ret i16 2
c: ret i16 3
d: ret i16 4
other: ret i16 0
}

; COMMON-LABEL: dense:
; COMMON-NOT: b{{lt|ge}}z
; COMMON: .Lfunc_end
define i16 @dense(i16 %x) minsize optsize {
  switch i16 %x, label %other [
    i16 11, label %a
    i16 12, label %b
    i16 13, label %c
    i16 14, label %d
    i16 15, label %e
    i16 16, label %f
    i16 17, label %g
    i16 18, label %h
  ]
a: ret i16 1
b: ret i16 2
c: ret i16 3
d: ret i16 4
e: ret i16 5
f: ret i16 6
g: ret i16 7
h: ret i16 8
other: ret i16 0
}
