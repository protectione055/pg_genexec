#include "postgres.h"

#include "access/relation.h"
#include "access/xact.h"
#include "catalog/pg_type_d.h"
#include "executor/spi.h"
#include "fmgr.h"
#include "funcapi.h"
#include "nodes/parsenodes.h"
#include "portability/instr_time.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/resowner.h"
#include "utils/snapmgr.h"
#include "utils/tuplestore.h"

#include "catalog.h"
#include "verifier.h"
#include "vm/vm.h"

PG_FUNCTION_INFO_V1(genexec_export_context);
PG_FUNCTION_INFO_V1(genexec_verify_and_register);
PG_FUNCTION_INFO_V1(genexec_enable);
PG_FUNCTION_INFO_V1(genexec_disable);

typedef struct GenRegistration
{
	int64		id;
	double		pg_ms;
	double		gen_ms;
} GenRegistration;

static void
read_samples(ArrayType *array, const GenQuery *shape, Datum *params, char *nulls)
{
	Datum	   *items;
	bool	   *isnull;
	int			count;

	if (ARR_NDIM(array) > 1)
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("sample_params must be a one-dimensional array")));
	deconstruct_array_builtin(array, TEXTOID, &items, &isnull, &count);
	if (count != shape->nparams)
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("sample_params needs %d values", shape->nparams)));
	for (int i = 0; i < count; i++)
	{
		Oid			input;
		Oid			ioparam;

		nulls[i] = isnull[i] ? 'n' : ' ';
		if (isnull[i])
			continue;
		getTypeInputInfo(shape->param_types[i], &input, &ioparam);
		params[i] = OidInputFunctionCall(input, TextDatumGetCString(items[i]), ioparam, -1);
	}
}

static double
shadow_vm(Relation rel, const GenProgram *program, const int64 *params, bool empty, bool jit)
{
	GenRun		run;
	instr_time	started;
	instr_time	elapsed;

	INSTR_TIME_SET_CURRENT(started);
	if (!gen_run(rel, GetActiveSnapshot(), program, params, empty, rel->rd_rel->reltuples,
				 jit, &run))
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("sample violates a data guard or exceeds aggregate capacity")));
	INSTR_TIME_SET_CURRENT(elapsed);
	INSTR_TIME_SUBTRACT(elapsed, started);

	if (SPI_processed != (uint64) run.nresults)
		ereport(ERROR, (errcode(ERRCODE_DATA_EXCEPTION),
						errmsg("shadow row count differs: PostgreSQL " UINT64_FORMAT ", GenExec %d",
							   SPI_processed, run.nresults)));
	for (uint64 i = 0; i < SPI_processed; i++)
	{
		Datum		got[GEN_MAX_OUTPUT];
		bool		got_nulls[GEN_MAX_OUTPUT];

		heap_deform_tuple(SPI_tuptable->vals[i], SPI_tuptable->tupdesc, got, got_nulls);
		if (!gen_match_result(program, &run, got, got_nulls))
			ereport(ERROR, (errcode(ERRCODE_DATA_EXCEPTION),
							errmsg("shadow result differs at PostgreSQL row " UINT64_FORMAT, i + 1)));
	}
	return INSTR_TIME_GET_MILLISEC(elapsed);
}

static GenRegistration
register_plan(const char *sql, Jsonb *ir_json, Jsonb *guards, ArrayType *sample)
{
	GenQuery	shape;
	Query	   *query = gen_parse_template(sql, &shape);
	Relation	rel = relation_open(shape.relid, NoLock);
	GenProgram	program;
	Datum		params[GEN_MAX_FILTERS] = {0};
	char		nulls[GEN_MAX_FILTERS] = {0};
	int64		args[GEN_MAX_FILTERS];
	bool		empty = false;
	GenRegistration result;
	MemoryContext vm_context;
	MemoryContext old;
	SPIPlanPtr	native;
	instr_time	started;
	instr_time	elapsed;
	const char *table = gen_plans_table();
	Oid			types[] = {TEXTOID, TEXTOID, JSONBOID, JSONBOID, FLOAT8OID, FLOAT8OID};
	Datum		fields[lengthof(types)];
	bool		isnull;

	gen_check_select(query);
	gen_verify_candidate(&shape, rel, ir_json, guards, &program, true);
	read_samples(sample, &shape, params, nulls);

	for (int i = 0; i < program.nfilters; i++)
	{
		int			slot = shape.filters[program.filter_args[i]].param_slot - 1;

		empty |= nulls[slot] == 'n';
		args[i] = nulls[slot] == 'n' ? 0 : gen_int_value(program.filter_types[i], params[slot]);
	}
	SPI_connect();
	native = SPI_prepare_cursor(sql, shape.nparams, shape.param_types, CURSOR_OPT_PARALLEL_OK);
	if (!native)
		elog(ERROR, "could not prepare native shadow query");
	INSTR_TIME_SET_CURRENT(started);
	if (SPI_execute_plan(native, params, nulls, true, 0) != SPI_OK_SELECT)
		elog(ERROR, "could not execute native shadow query");
	INSTR_TIME_SET_CURRENT(elapsed);
	INSTR_TIME_SUBTRACT(elapsed, started);
	result.pg_ms = INSTR_TIME_GET_MILLISEC(elapsed);

	vm_context = AllocSetContextCreate(CurrentMemoryContext, "GenExec shadow VM",
									   ALLOCSET_DEFAULT_SIZES);
	old = MemoryContextSwitchTo(vm_context);
	result.gen_ms = shadow_vm(rel, &program, args, empty, false);
	if (genexec_jit && !empty &&
		rel->rd_rel->reltuples > GEN_JIT_MIN_REMAINING + GEN_WARMUP_MORSELS * GEN_BATCH_ROWS)
	{
		double		jit_ms;

		MemoryContextReset(vm_context);
		jit_ms = shadow_vm(rel, &program, args, false, true);
		result.gen_ms = Min(result.gen_ms, jit_ms);
	}
	MemoryContextSwitchTo(old);
	MemoryContextDelete(vm_context);
	relation_close(rel, NoLock);

	if (!table)
		elog(ERROR, "pg_genexec plans table is missing");
	fields[0] = CStringGetTextDatum(gen_query_fingerprint(&shape));
	fields[1] = CStringGetTextDatum(sql);
	fields[2] = JsonbPGetDatum(ir_json);
	fields[3] = JsonbPGetDatum(guards);
	fields[4] = Float8GetDatum(result.pg_ms);
	fields[5] = Float8GetDatum(result.gen_ms);
	if (SPI_execute_with_args(psprintf(
			"INSERT INTO %s (query_fp, sql_template, ir_json, guards_json, pg_baseline_ms, gen_best_ms) "
			"VALUES ($1, $2, $3, $4, $5, $6) RETURNING plan_id", table),
			lengthof(types), types, fields, NULL, false, 1) != SPI_OK_INSERT_RETURNING ||
		SPI_processed != 1)
		elog(ERROR, "could not register GenExec plan");
	result.id = DatumGetInt64(SPI_getbinval(SPI_tuptable->vals[0],
										   SPI_tuptable->tupdesc, 1, &isnull));
	SPI_finish();
	return result;
}

Datum
genexec_export_context(PG_FUNCTION_ARGS)
{
	char	   *sql = text_to_cstring(PG_GETARG_TEXT_PP(0));
	GenQuery	shape;
	Query	   *query;
	Jsonb	   *result;
	bool		saved = genexec_internal;

	genexec_internal = true;
	PG_TRY();
	{
		query = gen_parse_template(sql, &shape);
		result = gen_export_context(query, &shape, sql);
	}
	PG_FINALLY();
	{
		genexec_internal = saved;
	}
	PG_END_TRY();
	PG_RETURN_JSONB_P(result);
}

Datum
genexec_verify_and_register(PG_FUNCTION_ARGS)
{
	ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
	Datum		values[5] = {0};
	bool		nulls[5] = {false, true, true, true, true};
	MemoryContext context = CurrentMemoryContext;
	ResourceOwner owner = CurrentResourceOwner;
	bool		saved = genexec_internal;
	ErrorData *volatile error = NULL;

	InitMaterializedSRF(fcinfo, MAT_SRF_USE_EXPECTED_DESC | MAT_SRF_BLESS);

	BeginInternalSubTransaction(NULL);
	MemoryContextSwitchTo(context);
	genexec_internal = true;
	PG_TRY();
	{
		GenRegistration result = register_plan(text_to_cstring(PG_GETARG_TEXT_PP(0)),
											   PG_GETARG_JSONB_P(1), PG_GETARG_JSONB_P(2),
											   PG_GETARG_ARRAYTYPE_P(3));

		MemoryContextSwitchTo(context);
		values[1] = Int64GetDatum(result.id);
		values[3] = Float8GetDatum(result.pg_ms);
		values[4] = Float8GetDatum(result.gen_ms);
		nulls[1] = nulls[3] = nulls[4] = false;
		ReleaseCurrentSubTransaction();
		MemoryContextSwitchTo(context);
		CurrentResourceOwner = owner;
	}
	PG_CATCH();
	{
		MemoryContextSwitchTo(context);
		error = CopyErrorData();
		FlushErrorState();
		RollbackAndReleaseCurrentSubTransaction();
		MemoryContextSwitchTo(context);
		CurrentResourceOwner = owner;
	}
	PG_END_TRY();
	genexec_internal = saved;
	if (error)
	{
		if (error->sqlerrcode == ERRCODE_QUERY_CANCELED ||
			error->sqlerrcode == ERRCODE_ADMIN_SHUTDOWN)
			ReThrowError(error);
		nulls[1] = nulls[3] = nulls[4] = true;
		values[2] = CStringGetTextDatum(error->message);
		nulls[2] = false;
		FreeErrorData(error);
	}
	values[0] = BoolGetDatum(!error);
	tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
	PG_RETURN_NULL();
}


static void
set_enabled(int64 id, bool enabled)
{
	const char *table = gen_plans_table();
	Oid			types[] = {INT8OID, BOOLOID};
	Datum		values[] = {Int64GetDatum(id), BoolGetDatum(enabled)};
	bool		saved = genexec_internal;

	if (!table)
		elog(ERROR, "pg_genexec plans table is missing");
	genexec_internal = true;
	PG_TRY();
	{
		SPI_connect();
		if (SPI_execute_with_args(psprintf(
				"UPDATE %s SET enabled = $2 WHERE plan_id OPERATOR(pg_catalog.=) $1", table),
				lengthof(types), types, values, NULL, false, 1) != SPI_OK_UPDATE)
			elog(ERROR, "could not update GenExec plan");
		if (SPI_processed == 0)
			ereport(ERROR, (errcode(ERRCODE_UNDEFINED_OBJECT),
							errmsg("GenExec plan " INT64_FORMAT " does not exist", id)));
		SPI_finish();
	}
	PG_FINALLY();
	{
		genexec_internal = saved;
	}
	PG_END_TRY();
}

Datum
genexec_enable(PG_FUNCTION_ARGS)
{
	set_enabled(PG_GETARG_INT64(0), true);
	PG_RETURN_VOID();
}

Datum
genexec_disable(PG_FUNCTION_ARGS)
{
	set_enabled(PG_GETARG_INT64(0), false);
	PG_RETURN_VOID();
}
