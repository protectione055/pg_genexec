#include "postgres.h"

#include "common/hashfn.h"

#include "../guard.h"
#include "bytecode.h"

static inline bool
compare(GenCmp cmp, int64 left, int64 right)
{
	switch (cmp)
	{
		case GEN_EQ: return left == right;
		case GEN_NE: return left != right;
		case GEN_LT: return left < right;
		case GEN_LE: return left <= right;
		case GEN_GT: return left > right;
		case GEN_GE: return left >= right;
	}
	pg_unreachable();
}

int
gen_agg_index(const GenProgram *program, const GenAggState *state, const int64 *keys)
{
	uint64		index = 0;

	if (!program->hash)
	{
		for (int i = 0; i < program->ngroups; i++)
		{
			if ((uint64) keys[i] >= (UINT64CONST(1) << program->bits[i]))
				return -1;
			index = (index << program->bits[i]) | keys[i];
		}
		return index < state->size ? (int) index : -1;
	}

	index = hash_bytes_extended((const unsigned char *) keys,
								program->ngroups * sizeof(*keys), 0) % state->size;
	for (uint64 tried = 0; tried < state->size; tried++)
	{
		if (!(state->flags[index] & GEN_OCCUPIED) ||
			memcmp(&state->keys[index * program->ngroups], keys,
				   program->ngroups * sizeof(*keys)) == 0)
			return (int) index;
		if (++index == state->size)
			index = 0;
	}
	return -1;
}

int
gen_hash_update(GenAggState *state, const int64 *keys, int64 value, int flags)
{
	const GenProgram *program = state->program;
	int			index;

	if (!flags)
		return 0;
	index = gen_agg_index(program, state, keys);
	if (index < 0)
		return -1;
	if (!(state->flags[index] & GEN_OCCUPIED))
		memcpy(&state->keys[index * program->ngroups], keys,
			   program->ngroups * sizeof(*keys));
	state->flags[index] |= flags;
	if (flags & GEN_HAS_SUM)
		int128_add_int64(&state->sums[index], value);
	return 0;
}

int
gen_bytecode(const GenProgram *program, const ColBatch *batch,
			 const int64 *params, GenAggState *state)
{
	for (int row = 0; row < batch->nrows; row++)
	{
		uint32		present = batch->present[row];
		int			filter;
		int64		keys[GEN_MAX_GROUPS];
		int			index;
		bool		has_value;
		int64		value;

		for (int col = 0; col < program->ncols; col++)
			if (!gen_value_allowed(&program->cols[col], batch->values[col][row],
								   !(present & (((uint32) 1) << col))))
				return -1;
		for (filter = 0; filter < program->nfilters; filter++)
		{
			int			col = program->filter_cols[filter];

			if (!(present & (((uint32) 1) << col)) ||
				!compare(program->cmps[filter], batch->values[col][row], params[filter]))
				break;
		}
		if (filter < program->nfilters)
			continue;
		for (int i = 0; i < program->ngroups; i++)
			keys[i] = batch->values[program->groups[i]][row];
		has_value = (present & (((uint32) 1) << program->value)) != 0;
		value = batch->values[program->value][row];
		if (program->hash)
		{
			int	flags = GEN_OCCUPIED | (has_value ? GEN_HAS_SUM : 0);

			if (gen_hash_update(state, keys, value, flags) != 0)
				return -1;
			continue;
		}
		index = gen_agg_index(program, state, keys);
		if (index < 0)
			return -1;
		state->flags[index] |= GEN_OCCUPIED;
		if (has_value)
		{
			int128_add_int64(&state->sums[index], value);
			state->flags[index] |= GEN_HAS_SUM;
		}
	}
	return 0;
}
