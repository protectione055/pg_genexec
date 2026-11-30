#ifndef GENEXEC_JIT_LLVM_H
#define GENEXEC_JIT_LLVM_H

#include "vm.h"

extern bool gen_jit_kernels(const GenProgram *program, GenExecKernelFn kernels[2][GEN_FLAVORS]);

#endif
