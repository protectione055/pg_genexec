#include "postgres.h"

#include "common/pg_prng.h"

#include "mab.h"

int
gen_mab_choose(const GenBandit *mab)
{
	int			best = GEN_BYTECODE;

	if (!mab->jit_ready || mab->count[GEN_BYTECODE] < GEN_WARMUP_MORSELS)
		return GEN_BYTECODE;
	for (int i = GEN_JIT_BRANCHING; i < GEN_FLAVORS; i++)
		if (mab->count[i] < 2)
			return i;
	for (int i = GEN_JIT_BRANCHING; i < GEN_FLAVORS; i++)
		if (mab->ns_per_row[i] < mab->ns_per_row[best])
			best = i;
	if (pg_prng_double(&pg_global_prng_state) < 0.05)
		return (best + 1 + pg_prng_uint32(&pg_global_prng_state) % (GEN_FLAVORS - 1))
			% GEN_FLAVORS;
	return best;
}

void
gen_mab_record(GenBandit *mab, int flavor, int rows, double ns)
{
	double		sample = ns / rows;

	mab->ns_per_row[flavor] = mab->count[flavor] == 0 ? sample :
		0.8 * mab->ns_per_row[flavor] + 0.2 * sample;
	mab->count[flavor]++;
}
