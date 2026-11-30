#ifndef GENEXEC_PARALLEL_SCALAR_H
#define GENEXEC_PARALLEL_SCALAR_H

#include "vm.h"

/* Return 0 when a serial scan is needed and -1 on a data guard failure. */
extern int gen_parallel_scalar(Relation rel, Snapshot snapshot, const GenProgram *program,
							   double rows, bool use_jit, GenRun *run, int *workers);

#endif
