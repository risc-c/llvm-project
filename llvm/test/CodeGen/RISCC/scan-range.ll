; REQUIRES: riscc-registered-target
; RUN: opt -passes=riscc-prepare -verify-each -S %s | FileCheck %s
; RUN: sed 's/p:16:16/p:32:32/g;s/i16/i32/g' %s | opt -passes=riscc-prepare -verify-each -S - | FileCheck %s
; RUN: sed 's/i16 33, label/i16 65, label/g' %s | opt -passes=riscc-prepare -verify-each -S - | FileCheck %s --check-prefix=OVERLAP
; RUN: sed 's/%masked, 36/%masked, 67/' %s | opt -passes=riscc-prepare -verify-each -S - | FileCheck %s --check-prefix=MASKED
; RUN: sed 's/ptr %initial) {/ptr %initial) optsize {/' %s | opt -passes=riscc-prepare -verify-each -S - | FileCheck %s --check-prefix=SIZE
; RUN: sed 's/step = add/step = udiv/' %s | opt -passes=riscc-prepare -verify-each -S - | FileCheck %s --check-prefix=UNSAFE

target datalayout = "e-p:16:16"
target triple = "riscc-none-elf"

; The backedge's interval cannot select either switch case or the masked
; delimiter. Keep the terminating character and the original pointer on exit.
define ptr @scan(ptr %initial) {
; CHECK-LABEL: @scan(
; CHECK: %p = phi ptr [ %initial, %entry ], [ %next, %head ]
; CHECK: %byte = load i8, ptr %p
; CHECK-NOT: switch
; CHECK: br i1 {{.*}}, label %head, label %scan.exit
; CHECK: scan.exit:
; CHECK: switch {{i16|i32}} %c, label %guard
; CHECK: %result = phi ptr [ %p, %scan.exit ], [ %next, %latch ]
; OVERLAP-LABEL: @scan(
; OVERLAP-NOT: scan.exit
; OVERLAP: br i1 {{.*}}, label %head, label %done
; MASKED-LABEL: @scan(
; MASKED-NOT: scan.exit
; MASKED: br i1 {{.*}}, label %head, label %done
; SIZE-LABEL: @scan(
; SIZE-NOT: scan.exit
; SIZE: br i1 {{.*}}, label %head, label %done
entry:
  br label %head
head:
  %p = phi ptr [ %initial, %entry ], [ %next, %latch ]
  %byte = load i8, ptr %p
  %c = zext i8 %byte to i16
  switch i16 %c, label %guard [ i16 0, label %done
                                 i16 33, label %stop ]
guard:
  %masked = and i16 %c, 223
  %special = icmp eq i16 %masked, 36
  br i1 %special, label %stop, label %latch
latch:
  %offset = add i16 %c, -65
  %more = icmp ult i16 %offset, 8
  %next = getelementptr inbounds i8, ptr %p, i16 1
  br i1 %more, label %head, label %done
done:
  %result = phi ptr [ %p, %head ], [ %next, %latch ]
  ret ptr %result
stop:
  ret ptr null
}

define void @no_guard(ptr %initial) {
; CHECK-LABEL: @no_guard(
; CHECK: br i1 {{.*}}, label %scan.exit, label %head
; CHECK: scan.exit:
; CHECK: switch
entry:
  br label %head
head:
  %p = phi ptr [ %initial, %entry ], [ %next, %latch ]
  %byte = load i8, ptr %p
  %c = zext i8 %byte to i16
  switch i16 %c, label %latch [ i16 0, label %done
                                 i16 33, label %done ]
latch:
  %offset = add i16 %c, -65
  %stop = icmp uge i16 %offset, 8
  %next = getelementptr i8, ptr %p, i16 1
  br i1 %stop, label %done, label %head
done:
  ret void
}

define void @side_effect(ptr %initial) {
; CHECK-LABEL: @side_effect(
; CHECK-NOT: scan.exit
; CHECK: store volatile
; CHECK: br i1 {{.*}}, label %head, label %done
entry:
  br label %head
head:
  %p = phi ptr [ %initial, %entry ], [ %next, %latch ]
  %byte = load i8, ptr %p
  %c = zext i8 %byte to i16
  switch i16 %c, label %latch [ i16 0, label %done
                                 i16 33, label %done ]
latch:
  store volatile i8 1, ptr %p
  %offset = add i16 %c, -65
  %more = icmp ult i16 %offset, 8
  %next = getelementptr i8, ptr %p, i16 1
  br i1 %more, label %head, label %done
done:
  ret void
}

; Scan native words by index. The guard computes an exit result that must
; stay on the slow path, while the latch carries a two-step update.
define i16 @word_stream(ptr %base, i16 %stride) {
; CHECK-LABEL: @word_stream(
; CHECK: %index = phi {{i16|i32}} [ 0, %entry ], [ %next, %head ]
; CHECK: %word = load {{i16|i32}}, ptr %addr
; CHECK: %step = add {{i16|i32}} %index, %stride
; CHECK: %next = add {{i16|i32}} %step, 1
; CHECK: %end = icmp ugt {{i16|i32}} %word, 99
; CHECK-NEXT: br i1 %end, label %scan.exit, label %head
; CHECK: scan.exit:
; CHECK: switch {{i16|i32}} %word, label %guard
; CHECK: guard:
; CHECK: %status = xor {{i16|i32}} %word, %index
; CHECK: ret {{i16|i32}} %status
; A zero stride must not trap on a switch or guard exit.
; UNSAFE-LABEL: @word_stream(
; UNSAFE-NOT: scan.exit
; UNSAFE: latch:
; UNSAFE: %step = udiv i16 %index, %stride
; UNSAFE: br i1 %end, label %done, label %head
entry:
  br label %head
head:
  %index = phi i16 [ 0, %entry ], [ %next, %latch ]
  %addr = getelementptr i16, ptr %base, i16 %index
  %word = load i16, ptr %addr
  switch i16 %word, label %guard [ i16 255, label %done
                                   i16 256, label %done ]
guard:
  %status = xor i16 %word, %index
  %ordinary = icmp ne i16 %word, 100
  br i1 %ordinary, label %latch, label %report
latch:
  %step = add i16 %index, %stride
  %next = add i16 %step, 1
  %end = icmp ugt i16 %word, 99
  br i1 %end, label %done, label %head
report:
  ret i16 %status
done:
  ret i16 %word
}

; An unextended byte and a shared mask computed before dispatch.
define i8 @high_bytes(ptr %start) {
; CHECK-LABEL: @high_bytes(
; CHECK: %bits = and i8 %byte, -16
; CHECK: br i1 %high, label %head, label %scan.exit
; CHECK: scan.exit:
; CHECK: switch i8 %byte
; CHECK: ret i8 %bits
entry:
  br label %head
head:
  %p = phi ptr [ %start, %entry ], [ %next, %latch ]
  %byte = load i8, ptr %p
  %bits = and i8 %byte, -16
  switch i8 %byte, label %guard [ i8 0, label %done ]
guard:
  %control = icmp eq i8 %bits, 16
  br i1 %control, label %done, label %latch
latch:
  %next = getelementptr i8, ptr %p, i16 2
  %high = icmp uge i8 %byte, 128
  br i1 %high, label %head, label %done
done:
  ret i8 %bits
}

; Even an otherwise speculative GEP cannot move above its index.
define void @guard_index(ptr %start) {
; CHECK-LABEL: @guard_index(
; CHECK-NOT: scan.exit
; CHECK: %next = getelementptr i8, ptr %p, {{i16|i32}} %step
; CHECK: br i1 %more, label %head, label %done
entry:
  br label %head
head:
  %p = phi ptr [ %start, %entry ], [ %next, %latch ]
  %tag = load i16, ptr %p
  switch i16 %tag, label %guard [ i16 200, label %done
                                  i16 201, label %done ]
guard:
  %step = and i16 %tag, 127
  %stop = icmp eq i16 %step, 64
  br i1 %stop, label %done, label %latch
latch:
  %next = getelementptr i8, ptr %p, i16 %step
  %more = icmp ult i16 %tag, 64
  br i1 %more, label %head, label %done
done:
  ret void
}

; The latch itself has no dependency on the guard, but a header PHI does.
define i16 @guard_carried(ptr %start) {
; CHECK-LABEL: @guard_carried(
; CHECK: %prev = phi {{i16|i32}} [ 0, %entry ], [ %sum, %latch ]
; CHECK-NOT: scan.exit
; CHECK: br i1 %more, label %head, label %done
entry:
  br label %head
head:
  %p = phi ptr [ %start, %entry ], [ %next, %latch ]
  %prev = phi i16 [ 0, %entry ], [ %sum, %latch ]
  %tag = load i16, ptr %p
  switch i16 %tag, label %guard [ i16 200, label %done
                                  i16 201, label %done ]
guard:
  %sum = add i16 %prev, %tag
  %stop = icmp eq i16 %tag, 64
  br i1 %stop, label %done, label %latch
latch:
  %next = getelementptr i16, ptr %p, i16 1
  %more = icmp ult i16 %tag, 64
  br i1 %more, label %head, label %done
done:
  ret i16 %prev
}

define void @guard_store(ptr %start, ptr %out) {
; CHECK-LABEL: @guard_store(
; CHECK-NOT: scan.exit
; CHECK: store volatile
; CHECK: br i1 %more, label %head, label %done
entry:
  br label %head
head:
  %p = phi ptr [ %start, %entry ], [ %next, %latch ]
  %tag = load i16, ptr %p
  switch i16 %tag, label %guard [ i16 200, label %done
                                  i16 201, label %done ]
guard:
  store volatile i16 %tag, ptr %out
  %stop = icmp eq i16 %tag, 64
  br i1 %stop, label %done, label %latch
latch:
  %next = getelementptr i16, ptr %p, i16 1
  %more = icmp ult i16 %tag, 64
  br i1 %more, label %head, label %done
done:
  ret void
}
