#ifndef GENEXEC_FIXED_VM_H
#define GENEXEC_FIXED_VM_H

#include "vm.h"

extern int gen_fixed_bytecode(const ColBatch *batch, GenAggState *state);
extern bool gen_fixed_result(const GenProgram *program, const GenRun *run, int index,
							 Datum *values, bool *nulls);
extern bool gen_fixed_match(const GenProgram *program, GenRun *run,
							const Datum *values, const bool *nulls);

static inline bool
gen_fixed_compare(GenCmp cmp, int64 a, int64 b)
{
	switch (cmp)
	{
		case GEN_EQ: return a == b;
		case GEN_NE: return a != b;
		case GEN_LT: return a < b;
		case GEN_LE: return a <= b;
		case GEN_GT: return a > b;
		case GEN_GE: return a >= b;
	}
	pg_unreachable();
}

#endif
