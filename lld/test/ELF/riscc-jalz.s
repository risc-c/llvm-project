# REQUIRES: riscc
# RUN: llvm-mc -triple=riscc -mcpu=min -mattr=+jalz -filetype=obj %s -o %t.o
# RUN: ld.lld -m elf32lriscc -Ttext=0x400 -e 0x400 %t.o -o %t \
# RUN:   --defsym=first=0 --defsym=lower=254 --defsym=upper=256 --defsym=last=510
# RUN: llvm-readobj --hex-dump=.text %t | FileCheck %s
# RUN: ld.lld -m elf32lriscc --no-relax -Ttext=0x400 -e 0x400 %t.o -o %t.fixed \
# RUN:   --defsym=first=0 --defsym=lower=254 --defsym=upper=256 --defsym=last=510
# RUN: llvm-readobj --hex-dump=.text %t.fixed | FileCheck %s
# RUN: not ld.lld -m elf32lriscc --no-relax -Ttext=0x400 -e 0x400 %t.o -o %t.bad \
# RUN:   --defsym=first=0 --defsym=lower=254 --defsym=upper=257 --defsym=last=512 \
# RUN:   2>&1 | FileCheck %s --check-prefix=ERR

# CHECK: 00bffebf 01bfffbf 01bffebf
# ERR-DAG: improper alignment for relocation R_RISCC_JALZ8: 0x101 is not aligned to 2 bytes
# ERR-DAG: relocation R_RISCC_JALZ8 out of range: 512 is not in [0, 511]

.text
jalz first
jalz lower
jalz upper
jalz last
jalz lower+2
jalz upper-2
