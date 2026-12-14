# REQUIRES: riscc-registered-target
# RUN: llvm-mc -triple=riscc-none-elf -mcpu=nano -disassemble < %s 2>&1 | FileCheck %s

# Signed byte and halfword loads are unavailable on Nano.
0x51 0xc0
# CHECK: warning: invalid instruction encoding
0x53 0xc0
# CHECK: warning: invalid instruction encoding
