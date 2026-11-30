#include "postgres.h"

#include "catalog/pg_type_d.h"
#include <time.h>
#include "utils/builtins.h"
#include "utils/fmgrprotos.h"

#include "bytecode.h"
#include "fixed_vm.h"
#include "jit_llvm.h"
#include "mab.h"
#include "scan.h"
#include "vm.h"

static bool
fits_int64(INT128 value)
{
	return int128_compare(value, int64_to_int128(int128_to_int64(value))) == 0;
}

static Datum
sum_datum(Oid type, INT128 value)
{
	if (type == INT8OID)
		return Int64GetDatum(int128_to_int64(value));
	if (fits_int64(value))
		return DirectFunctionCall1(int8_numeric, Int64GetDatum(int128_to_int64(value)));
#if USE_NATIVE_INT128
	{
		char		buffer[48];
		char	   *start = buffer + sizeof(buffer);
		bool		negative = value < 0;
		uint128		magnitude = negative ? -(uint128) value : (uint128) value;

		*--start = '\0';
		do
		{
			*--start = '0' + magnitude % 10;
			magnitude /= 10;
		} while (magnitude);
		if (negative)
			*--start = '-';
		return DirectFunctionCall3(numeric_in, CStringGetDatum(start),
								   ObjectIdGetDatum(InvalidOid), Int32GetDatum(-1));
	}
#else
	{
		Datum		scale = DirectFunctionCall3(numeric_in,
												CStringGetDatum("18446744073709551616"),
												ObjectIdGetDatum(InvalidOid), Int32GetDatum(-1));
		Datum		hi = DirectFunctionCall1(int8_numeric, Int64GetDatum(value.hi));
		Datum		low = DirectFunctionCall1(int8_numeric, Int64GetDatum(value.lo >> 1));
		Datum		twice = DirectFunctionCall2(numeric_add, low, low);
		Datum		bit = DirectFunctionCall1(int8_numeric, Int64GetDatum(value.lo & 1));

		return DirectFunctionCall2(numeric_add,
								   DirectFunctionCall2(numeric_mul, hi, scale),
								   DirectFunctionCall2(numeric_add, twice, bit));
	}
#endif
}

bool
gen_run_scan(Relation rel, Snapshot snapshot, const GenProgram *program,
			 const int64 *params, bool empty, double rows, bool use_jit, GenRun *run,
			 ParallelTableScanDesc parallel)
{
	GenScan		scan;
	ColBatch   *batch;
	GenAggState *agg = &run->agg;
	bool		ok = true;
	bool		tried_jit = false;
	double		scanned = 0;
	GenBandit	mab = {0};
	GenExecKernelFn kernels[2][GEN_FLAVORS] = {{NULL}};

	memset(run, 0, sizeof(*run));
	if (empty)
		return true;

	agg->size = program->size;
	agg->program = program;
	agg->flags = palloc0_array(uint8, agg->size + GEN_SCRATCH_SLOTS);
	if (program->fixed.naggs)
	{
		Size		cells = (agg->size + GEN_SCRATCH_SLOTS) * program->fixed.ncells;

		agg->sums = palloc0_array(INT128, cells);
		agg->counts = palloc0_array(int64, cells);
		if (!program->fixed.ngroups)
			agg->flags[0] = GEN_OCCUPIED;
	}
	else
		agg->sums = palloc0_array(INT128, agg->size + GEN_SCRATCH_SLOTS);
	if (program->hash)
		agg->keys = palloc_array(int64, agg->size * program->ngroups);
	batch = palloc(offsetof(ColBatch, values) + program->ncols * sizeof(batch->values[0]));

	gen_scan_begin(&scan, rel, snapshot, program, parallel);
	while (true)
	{
		struct timespec started;
		struct timespec elapsed;
		int			flavor;
		int			result;

		gen_scan_next(&scan, batch, program);
		if (batch->failed)
		{
			ok = false;
			break;
		}
		if (batch->scanned == 0)
			break;
		if (batch->nrows == 0)
		{
			if (batch->scanned < GEN_BATCH_ROWS)
				break;
			scanned += batch->scanned;
			continue;
		}
		if (use_jit && !tried_jit &&
			mab.count[GEN_BYTECODE] >= GEN_WARMUP_MORSELS &&
			rows - scanned > GEN_JIT_MIN_REMAINING)
		{
			tried_jit = true;
			mab.jit_ready = gen_jit_kernels(program, kernels);
		}
		flavor = gen_mab_choose(&mab);
		clock_gettime(CLOCK_MONOTONIC, &started);
		if (flavor != GEN_BYTECODE)
			result = kernels[batch->all_present][flavor](batch, params, agg);
		else if (program->fixed.naggs)
			result = gen_fixed_bytecode(batch, agg);
		else
			result = gen_bytecode(program, batch, params, agg);
		clock_gettime(CLOCK_MONOTONIC, &elapsed);
		gen_mab_record(&mab, flavor, batch->nrows,
					   (elapsed.tv_sec - started.tv_sec) * 1e9 +
					   elapsed.tv_nsec - started.tv_nsec);
		run->morsels[flavor]++;
		scanned += batch->scanned;
		if (result != 0)
		{
			ok = false;
			break;
		}
		if (batch->scanned < GEN_BATCH_ROWS)
			break;
	}
	gen_scan_end(&scan);
	pfree(batch);

	if (ok)
		for (int i = 0; i < program->size; i++)
			if ((agg->flags[i] & GEN_OCCUPIED))
			{
				if (program->sum_type == INT8OID && !fits_int64(agg->sums[i]))
					return false;
				run->nresults++;
			}
	return ok;
}

bool
gen_run(Relation rel, Snapshot snapshot, const GenProgram *program,
		const int64 *params, bool empty, double rows, bool use_jit, GenRun *run)
{
	return gen_run_scan(rel, snapshot, program, params, empty, rows, use_jit, run, NULL);
}

static Datum
key_datum(Oid type, int64 value)
{
	switch (type)
	{
		case INT2OID:
			return Int16GetDatum(value);
		case INT4OID:
		case DATEOID:
			return Int32GetDatum(value);
		default:
			return Int64GetDatum(value);
	}
}

bool
gen_next_result(const GenProgram *program, GenRun *run, Datum *values, bool *nulls)
{
	GenAggState *agg = &run->agg;
	int			index;
	uint64		packed;

	while (run->cursor < (int) agg->size && !(agg->flags[run->cursor] & GEN_OCCUPIED))
		run->cursor++;
	if (run->cursor == (int) agg->size)
		return false;
	index = run->cursor++;
	if (program->fixed.naggs)
		return gen_fixed_result(program, run, index, values, nulls);
	packed = index;
	for (int i = program->ngroups - 1; i >= 0; i--)
	{
		int64		key;

		if (program->hash)
			key = agg->keys[index * program->ngroups + i];
		else
		{
			key = packed & ((UINT64CONST(1) << program->bits[i]) - 1);
			packed >>= program->bits[i];
		}
		values[i] = key_datum(program->cols[program->groups[i]].type, key);
		nulls[i] = false;
	}
	nulls[program->ngroups] = !(agg->flags[index] & GEN_HAS_SUM);
	values[program->ngroups] = nulls[program->ngroups] ? (Datum) 0 :
		sum_datum(program->sum_type, agg->sums[index]);
	return true;
}

bool
gen_match_result(const GenProgram *program, GenRun *run,
				 const Datum *values, const bool *nulls)
{
	GenAggState *agg = &run->agg;
	int64		keys[GEN_MAX_GROUPS];
	int			index;
	int			value = program->ngroups;
	Datum		sum;
	bool		match;

	if (program->fixed.naggs)
		return gen_fixed_match(program, run, values, nulls);
	if (agg->size == 0)
		return false;
	for (int i = 0; i < program->ngroups; i++)
	{
		if (nulls[i])
			return false;
		keys[i] = gen_int_value(program->cols[program->groups[i]].type, values[i]);
	}
	index = gen_agg_index(program, agg, keys);
	if (index < 0 || !(agg->flags[index] & GEN_OCCUPIED) || nulls[value] != !(agg->flags[index] & GEN_HAS_SUM))
		return false;
	if (nulls[value])
		return true;
	sum = sum_datum(program->sum_type, agg->sums[index]);
	if (program->sum_type == INT8OID)
		return DatumGetInt64(sum) == DatumGetInt64(values[value]);
	match = DatumGetInt32(DirectFunctionCall2(numeric_cmp, sum, values[value])) == 0;
	pfree(DatumGetPointer(sum));
	return match;
}
