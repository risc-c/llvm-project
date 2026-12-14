# REQUIRES: riscc-registered-target
# RUN: llvm-mc -triple=riscc -mcpu=nano -show-encoding %s | FileCheck %s
# RUN: llvm-mc -triple=riscc -mcpu=nano -mattr=-jalz -show-encoding %s | FileCheck %s
# RUN: llvm-mc -triple=riscc -mcpu=min -mattr=-jalz -show-encoding %s | FileCheck %s
# RUN: llvm-mc -triple=riscc -mcpu=min -show-encoding %s | FileCheck %s
# RUN: llvm-mc -triple=riscc -mcpu=sys -show-encoding %s | FileCheck %s
# RUN: llvm-mc -triple=riscc -mcpu=full -show-encoding %s | FileCheck %s
# RUN: llvm-mc -triple=riscc -mcpu=min -mattr=+rc32 -show-encoding %s | FileCheck %s
# RUN: llvm-mc -triple=riscc -mcpu=sys -mattr=+rc32 -show-encoding %s | FileCheck %s
# RUN: llvm-mc -triple=riscc -mcpu=full -mattr=+rc32 -show-encoding %s | FileCheck %s
# RUN: llvm-mc -triple=riscc -mcpu=nano -filetype=obj %s -o %t.o
# RUN: llvm-objdump -d --mattr=-jalz %t.o | FileCheck %s --check-prefix=DIS
# RUN: llvm-readobj -r %t.o | FileCheck %s --check-prefix=REL
# RUN: llvm-mc -triple=riscc -mcpu=min -filetype=obj %s -o %t.o
# RUN: llvm-objdump -d --mattr=-jalz %t.o | FileCheck %s --check-prefix=DIS
# RUN: llvm-mc -triple=riscc -mcpu=full -mattr=+rc32 -filetype=obj %s -o %t.o
# RUN: llvm-objdump -d --mattr=-jalz %t.o | FileCheck %s --check-prefix=DIS
# RUN: llvm-readobj -r %t.o | FileCheck %s --check-prefix=REL

.text
.Lstart:
jalz 0
jalz 2
jalz 0xfe
jalz 0x100
jalz 0x1fe
jalz external+2
jalz code(other)
jalz .Lstart
jalz .Lend-.Lstart+240
.Lend:

# CHECK: jalz 0{{ *}}; encoding: [0x00,0xbf]
# CHECK: jalz 2{{ *}}; encoding: [0x02,0xbf]
# CHECK: jalz 254{{ *}}; encoding: [0xfe,0xbf]
# CHECK: jalz 256{{ *}}; encoding: [0x01,0xbf]
# CHECK: jalz 510{{ *}}; encoding: [0xff,0xbf]
# CHECK: fixup A - offset: 0, value: external+2, kind: fixup_jalz8

# DIS: jalz 0
# DIS-NEXT: jalz 2
# DIS-NEXT: jalz 254
# DIS-NEXT: jalz 256
# DIS-NEXT: jalz 510
# DIS: jalz 258

# REL: 0xA R_RISCC_JALZ8 external 0x2
# REL-NEXT: 0xC R_RISCC_JALZ8 other 0x0
# REL-NEXT: 0xE R_RISCC_JALZ8 .text 0x0
# REL-NOT: R_RISCC_JALZ8
