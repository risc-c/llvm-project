// RUN: %clang --target=riscc-none-elf -mcpu=min -mrc32 -mtune=branch-fold -S -emit-llvm %s -o - | FileCheck %s --check-prefix=FOLD
// RUN: %clang --target=riscc-none-elf -mcpu=min -mrc32 -mtune=generic -S -emit-llvm %s -o - | FileCheck %s --check-prefix=GENERIC
// RUN: %clang --target=riscc-none-elf -mcpu=min -mrc32 -S -emit-llvm %s -o - | FileCheck %s --check-prefix=DEFAULT --implicit-check-not='"tune-cpu"'

void f(void) {}

// FOLD: attributes #{{[0-9]+}} = {{.*}}"target-cpu"="min" "target-features"="+rc32" "tune-cpu"="branch-fold"
// GENERIC: attributes #{{[0-9]+}} = {{.*}}"target-cpu"="min" "target-features"="+rc32" "tune-cpu"="generic"
// DEFAULT: attributes #{{[0-9]+}} = {{.*}}"target-cpu"="min" "target-features"="+rc32"
