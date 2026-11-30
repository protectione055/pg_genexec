#include "postgres.h"

#include "catalog/pg_type_d.h"
#include "utils/builtins.h"
#include "utils/fmgrprotos.h"

#include "fixed_vm.h"

#if USE_NATIVE_INT128
int
gen_fixed_bytecode(const ColBatch *batch, GenAggState *state)
{
	const GenFixed *fixed = &state->program->fixed;

	for (int row = 0; row < batch->nrows; row++)
	{
		int64		values[GEN_FIXED_EXPRS];
		uint32		present = batch->present[row];
		uint32		expr_valid = 0;
		uint64		key = 0;
		bool		pass = true;

		for (int j = 0; j < fixed->nfilters; j++)
		{
			const GenFixedFilter *f = &fixed->filters[j];

			if (!(present & (1U << f->col)) ||
				!gen_fixed_compare(f->cmp, batch->values[f->col][row], f->value))
			{
				pass = false;
				break;
			}
		}
		if (!pass)
			continue;

		for (int j = 0; j < fixed->ngroups; j++)
		{
			int			col = fixed->groups[j];
			uint64		part = batch->values[col][row];

			if (!(present & (1U << col)) || part > 255)
				return -1;
			key = (key << 8) | part;
		}
		if (key >= state->size)
			return -1;

		for (int j = 0; j < fixed->nexprs; j++)
		{
			const GenFixedExpr *expr = &fixed->exprs[j];
			int128		result;

			if (expr->op == GEN_FIXED_COL)
			{
				if (!(present & (1U << expr->left)))
					continue;
				result = batch->values[expr->left][row];
			}
			else if (expr->op == GEN_FIXED_CONST)
				result = expr->value;
			else
			{
				int128		a;
				int128		b;
				uint32		required = (1U << expr->left) | (1U << expr->right);

				if ((expr_valid & required) != required)
					continue;
				a = values[expr->left];
				b = values[expr->right];
				if (expr->op == GEN_FIXED_MUL)
					result = a * b;
				else
				{
					a *= gen_decimal_powers[expr->scale - fixed->exprs[expr->left].scale];
					b *= gen_decimal_powers[expr->scale - fixed->exprs[expr->right].scale];
					result = expr->op == GEN_FIXED_ADD ? a + b : a - b;
				}
			}
			if (result < PG_INT64_MIN || result > PG_INT64_MAX)
				return -1;
			values[j] = (int64) result;
			expr_valid |= 1U << j;
		}

		state->flags[key] = GEN_OCCUPIED;
		for (int j = 0; j < fixed->ncells; j++)
		{
			int			input = fixed->inputs[j];
			uint64		index = key * fixed->ncells + j;

			if (input < 0)
				state->counts[index]++;
			else if (expr_valid & (1U << input))
			{
				state->counts[index]++;
				int128_add_int64(&state->sums[index], values[input]);
			}
		}
	}
	return 0;
}

static Datum
scaled_numeric(int128 value, int scale)
{
	char		buffer[64];
	char	   *str = buffer + sizeof(buffer);
	bool		negative = value < 0;
	uint128		magnitude = negative ? -(uint128) value : (uint128) value;
	int			nprinted = 0;

	*--str = '\0';
	do
	{
		if (scale && nprinted == scale)
			*--str = '.';
		*--str = '0' + magnitude % 10;
		magnitude /= 10;
		nprinted++;
	} while (magnitude || nprinted <= scale);
	if (negative)
		*--str = '-';
	return DirectFunctionCall3(numeric_in, CStringGetDatum(str),
							   ObjectIdGetDatum(InvalidOid), Int32GetDatum(-1));
}

bool
gen_fixed_result(const GenProgram *program, const GenRun *run, int index,
				 Datum *values, bool *nulls)
{
	const GenFixed *fixed = &program->fixed;
	const GenAggState *state = &run->agg;
	int			key = index;

	if (index < 0 || index >= (int) state->size || !(state->flags[index] & GEN_OCCUPIED))
		return false;
	for (int i = fixed->ngroups - 1; i >= 0; i--)
	{
		char		c = (char) (key & 255);

		values[i] = PointerGetDatum(cstring_to_text_with_len(&c, 1));
		nulls[i] = false;
		key >>= 8;
	}
	for (int i = 0; i < fixed->naggs; i++)
	{
		const GenFixedAgg *agg = &fixed->aggs[i];
		int			cell = index * fixed->ncells + agg->cell;
		int			out = fixed->ngroups + i;
		int64		count = state->counts[cell];

		nulls[out] = agg->op != GEN_FIXED_COUNT && count == 0;
		values[out] = (Datum) 0;
		if (agg->op == GEN_FIXED_COUNT)
			values[out] = Int64GetDatum(count);
		else if (!nulls[out])
		{
			Datum		sum = scaled_numeric(state->sums[cell], fixed->exprs[agg->input].scale);

			if (agg->op == GEN_FIXED_AVG)
				values[out] = DirectFunctionCall2(numeric_div, sum,
												  DirectFunctionCall1(int8_numeric, Int64GetDatum(count)));
			else
				values[out] = sum;
		}
	}
	return true;
}

bool
gen_fixed_match(const GenProgram *program, GenRun *run,
				const Datum *values, const bool *nulls)
{
	const GenFixed *fixed = &program->fixed;
	Datum		actual[GEN_MAX_OUTPUT];
	bool		actual_null[GEN_MAX_OUTPUT];
	int			key = 0;

	for (int i = 0; i < fixed->ngroups; i++)
	{
		int64		part;

		if (nulls[i] || !gen_fixed_decode(BPCHAROID, DatumGetPointer(values[i]), 0, false, &part))
			return false;
		key = (key << 8) | part;
	}
	if (!gen_fixed_result(program, run, key, actual, actual_null))
		return false;

	for (int i = 0; i < fixed->naggs; i++)
	{
		int			col = fixed->ngroups + i;

		if (nulls[col] != actual_null[col])
			return false;
		if (nulls[col])
			continue;
		if (fixed->aggs[i].op == GEN_FIXED_COUNT)
		{
			if (DatumGetInt64(values[col]) != DatumGetInt64(actual[col]))
				return false;
		}
		else if (DatumGetInt32(DirectFunctionCall2(numeric_cmp, actual[col], values[col])) != 0 ||
				 DatumGetInt32(DirectFunctionCall1(numeric_scale, actual[col])) !=
				 DatumGetInt32(DirectFunctionCall1(numeric_scale, values[col])))
			return false;
	}
	return true;
}
#else
int
gen_fixed_bytecode(const ColBatch *batch, GenAggState *state)
{
	return -1;
}

bool
gen_fixed_result(const GenProgram *program, const GenRun *run, int index,
				 Datum *values, bool *nulls)
{
	return false;
}

bool
gen_fixed_match(const GenProgram *program, GenRun *run,
				const Datum *values, const bool *nulls)
{
	return false;
}
#endif
