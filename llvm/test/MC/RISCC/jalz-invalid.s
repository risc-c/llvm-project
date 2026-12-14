# REQUIRES: riscc-registered-target
# RUN: split-file %s %t
# RUN: not llvm-mc -triple=riscc -mcpu=nano %t/imm.s 2>&1 | FileCheck %s
# RUN: not llvm-mc -triple=riscc -mcpu=min -mattr=+rc32 -filetype=obj %t/imm.s -o /dev/null 2>&1 | FileCheck %s
# RUN: not llvm-mc -triple=riscc -mcpu=full -filetype=obj %t/expr.s -o /dev/null 2>&1 | FileCheck %s --check-prefix=EXPR
# RUN: llvm-mc -triple=riscc -mcpu=nano -disassemble %t/reserved.txt 2>&1 | FileCheck %s --check-prefix=RESERVED

# CHECK-COUNT-4: error: JALZ target must be an even byte address in 0..510
# EXPR: error: JALZ target must be an even byte address in 0..510
# RESERVED: warning: invalid instruction encoding

#--- imm.s
jalz -2
jalz 1
jalz 511
jalz 512

#--- expr.s
.Lbegin:
jalz .Lend-.Lbegin+510
.Lend:

#--- reserved.txt
0x00 0xb7
