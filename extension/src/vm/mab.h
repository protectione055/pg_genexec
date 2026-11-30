#ifndef GENEXEC_MAB_H
#define GENEXEC_MAB_H

#include "vm.h"

typedef struct GenBandit
{
	double		ns_per_row[GEN_FLAVORS];
	uint64		count[GEN_FLAVORS];
	bool		jit_ready;
} GenBandit;

extern int gen_mab_choose(const GenBandit *mab);
extern void gen_mab_record(GenBandit *mab, int flavor, int rows, double ns);

#endif
