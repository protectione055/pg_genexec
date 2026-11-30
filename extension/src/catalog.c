#include "postgres.h"
 
#include "access/relation.h"
#include "access/xact.h"
#include "catalog/namespace.h"
#include "catalog/pg_class.h"

#include "catalog/pg_extension.h"
#include "commands/extension.h"
#include "executor/spi.h"
#include "lib/stringinfo.h"
#include "miscadmin.h"
#include "storage/lmgr.h"
#include "utils/builtins.h"
#include "utils/json.h"
#include "utils/lsyscache.h"
#include "utils/memutils.h"
#include "utils/regproc.h"
#include "utils/rel.h"
#include "utils/resowner.h"
#include "utils/syscache.h"

#include "catalog.h"
#include "verifier.h"

const char *
gen_plans_table(void)
{
	Oid			extid = get_extension_oid("pg_genexec", true);
	Oid			namespace;
	HeapTuple	tuple;

	if (!OidIsValid(extid))
		return NULL;
	tuple = SearchSysCache1(EXTENSIONOID, ObjectIdGetDatum(extid));
	if (!HeapTupleIsValid(tuple))
		return NULL;
	namespace = ((Form_pg_extension) GETSTRUCT(tuple))->extnamespace;
	ReleaseSysCache(tuple);
	if (!OidIsValid(get_relname_relid("pg_genexec_plans", namespace)))
		return NULL;
	return quote_qualified_identifier(get_namespace_name(namespace), "pg_genexec_plans");
}

Jsonb *
gen_export_context(Query *query, const GenQuery *shape, const char *sql)
{
	Relation	rel = relation_open(shape->relid, NoLock);
	const char *schema = get_namespace_name(RelationGetNamespace(rel));
	const char *table = RelationGetRelationName(rel);
	StringInfoData json;
	TupleDesc	desc = RelationGetDescr(rel);
	Jsonb	   *result;
	Oid			types[] = {TEXTOID, TEXTOID};
	Datum		values[] = {CStringGetTextDatum(schema), CStringGetTextDatum(table)};
	bool		first = true;

	gen_check_select(query);
	if (!gen_supported_relation(rel))
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("expected a heap table without inheritance children or row security")));

	initStringInfo(&json);
	appendStringInfoString(&json, "{\"sql_template\":");
	escape_json(&json, sql);
	appendStringInfoString(&json, ",\"query_fp\":");
	escape_json(&json, gen_query_fingerprint(shape));
	appendStringInfoString(&json, ",\"table\":");
	escape_json(&json, quote_qualified_identifier(schema, table));
	appendStringInfoString(&json, ",\"expected_attnum_hash\":");
	escape_json(&json, gen_schema_hash(rel));
	if (shape->fixed)
		gen_fixed_export_context(&json, shape);
	else
	{
		appendStringInfoString(&json, ",\"operators\":[\"Filter\",\"BitPack\",\"DirectArrayAgg\",\"OpenAddrHashAgg\"],\"params\":[");
		for (int i = 0; i < shape->nparams; i++)
		{
			appendStringInfo(&json, "%s{\"slot\":%d,\"pg_type\":", i ? "," : "", i + 1);
			escape_json(&json, format_type_be(shape->param_types[i]));
			appendStringInfoString(&json, ",\"type\":\"int64\"}");
		}
		appendStringInfoString(&json, "],\"filters\":[");
		for (int i = 0; i < shape->nfilters; i++)
		{
			const GenFilter *f = &shape->filters[i];

			appendStringInfo(&json, "%s{\"col\":", i ? "," : "");
			escape_json(&json, get_attname(shape->relid, f->attno, false));
			appendStringInfoString(&json, ",\"cmp\":");
			escape_json(&json, gen_cmp_name(f->cmp));
			appendStringInfo(&json, ",\"param_slot\":%d}", f->param_slot);
		}
		appendStringInfoString(&json, "],\"group_cols\":[");
		for (int i = 0; i < shape->ngroups; i++)
		{
			if (i)
				appendStringInfoChar(&json, ',');
			escape_json(&json, get_attname(shape->relid, shape->groups[i], false));
		}
		appendStringInfoString(&json, "],\"val_col\":");
		escape_json(&json, get_attname(shape->relid, shape->value, false));
		appendStringInfoString(&json, ",\"agg_col\":");
		escape_json(&json, shape->sum_name);
	}
	appendStringInfoString(&json, ",\"columns\":[");
	for (int i = 0; i < desc->natts; i++)
	{
		Form_pg_attribute attr = TupleDescAttr(desc, i);

		if (attr->attisdropped)
			continue;
		appendStringInfo(&json, "%s{\"name\":", first ? "" : ",");
		first = false;
		escape_json(&json, NameStr(attr->attname));
		appendStringInfo(&json, ",\"attnum\":%d,\"pg_type\":", attr->attnum);
		escape_json(&json, format_type_with_typemod(attr->atttypid, attr->atttypmod));
		appendStringInfo(&json, ",\"not_null\":%s}", attr->attnotnull ? "true" : "false");
	}
	relation_close(rel, NoLock);

	SPI_connect();
	if (SPI_execute_with_args(
			"SELECT coalesce(pg_catalog.jsonb_agg(pg_catalog.to_jsonb(s)), '[]') "
			"FROM (SELECT attname, null_frac, n_distinct, most_common_vals::pg_catalog.text, "
			"histogram_bounds::pg_catalog.text FROM pg_catalog.pg_stats "
			"WHERE schemaname OPERATOR(pg_catalog.=) $1::pg_catalog.name "
			"AND tablename OPERATOR(pg_catalog.=) $2::pg_catalog.name AND NOT inherited) s",
			2, types, values, NULL, true, 1) != SPI_OK_SELECT)
		elog(ERROR, "could not read pg_stats");
	appendStringInfo(&json, "],\"stats\":%s}", SPI_getvalue(SPI_tuptable->vals[0],
														   SPI_tuptable->tupdesc, 1));
	SPI_finish();
	result = DatumGetJsonbP(DirectFunctionCall1(jsonb_in, CStringGetDatum(json.data)));
	return result;
}

static Oid
gen_plan_owner(Oid tableoid)
{
	HeapTuple	tuple = SearchSysCache1(RELOID, ObjectIdGetDatum(tableoid));
	Oid			owner;

	if (!HeapTupleIsValid(tuple))
		elog(ERROR, "could not open pg_genexec plans");
	owner = ((Form_pg_class) GETSTRUCT(tuple))->relowner;
	ReleaseSysCache(tuple);
	return owner;
}

/*
 * The plans table is private. Planner reads and transactional invalidation
 * use its owner's rights with a fixed, schema-qualified statement.
 */
static bool
plan_command(const char *table, const char *sql, Oid type, Datum value,
			 bool readonly, GenCandidate *candidate)
{
	Oid			tableoid;
	Oid			userid;
	Oid			owner;
	int			security;
	bool		saved = genexec_internal;
	volatile bool found;

	/* table is a quoted name returned by gen_plans_table(). */
	tableoid = RangeVarGetRelid(makeRangeVarFromNameList(
								   stringToQualifiedNameList(table, NULL)),
							   readonly ? AccessShareLock : RowExclusiveLock, true);
	if (!OidIsValid(tableoid))
		return false;
	owner = gen_plan_owner(tableoid);
	GetUserIdAndSecContext(&userid, &security);
	genexec_internal = true;
	SetUserIdAndSecContext(owner,
						   security | SECURITY_LOCAL_USERID_CHANGE |
						   SECURITY_RESTRICTED_OPERATION);
	PG_TRY();
	{
		int			status;

		SPI_connect();
		status = SPI_execute_with_args(sql, 1, &type, &value, NULL, readonly, 1);
		if (status != (readonly ? SPI_OK_SELECT : SPI_OK_UPDATE))
			elog(ERROR, "could not access pg_genexec plans");
		found = SPI_processed != 0;
		if (candidate && found)
		{
			TupleDesc	desc = SPI_tuptable->tupdesc;
			HeapTuple	tuple = SPI_tuptable->vals[0];
			bool		isnull;
			Jsonb	   *json;

			candidate->id = DatumGetInt64(SPI_getbinval(tuple, desc, 1, &isnull));
			json = DatumGetJsonbP(SPI_getbinval(tuple, desc, 2, &isnull));
			candidate->ir = SPI_palloc(VARSIZE(json));
			memcpy(candidate->ir, json, VARSIZE(json));
			json = DatumGetJsonbP(SPI_getbinval(tuple, desc, 3, &isnull));
			candidate->guards = SPI_palloc(VARSIZE(json));
			memcpy(candidate->guards, json, VARSIZE(json));
		}
		SPI_finish();
	}
	PG_FINALLY();
	{
		SetUserIdAndSecContext(userid, security);
		genexec_internal = saved;
	}
	PG_END_TRY();
	UnlockRelationOid(tableoid, readonly ? AccessShareLock : RowExclusiveLock);
	return found;
}

bool
gen_find_candidate(const char *fingerprint, GenCandidate *candidate)
{
	const char *table = gen_plans_table();

	return table && plan_command(table,
								 psprintf("SELECT plan_id, ir_json, guards_json FROM %s "
										  "WHERE enabled AND query_fp OPERATOR(pg_catalog.=) $1 "
										  "ORDER BY plan_id USING OPERATOR(pg_catalog.>) LIMIT 1",
										  table),
								 TEXTOID, CStringGetTextDatum(fingerprint), true, candidate);
}

bool
gen_plan_enabled(int64 id)
{
	const char *table = gen_plans_table();

	return table && plan_command(table,
								 psprintf("SELECT 1 FROM %s WHERE enabled AND "
										  "plan_id OPERATOR(pg_catalog.=) $1", table),
								 INT8OID, Int64GetDatum(id), true, NULL);
}

void
gen_invalidate(int64 id)
{
	const char *table;
	MemoryContext context = CurrentMemoryContext;
	ResourceOwner owner = CurrentResourceOwner;

	if (XactReadOnly || IsInParallelMode())
		return;
	table = gen_plans_table();
	if (!table)
		return;

	/*
	 * Keep the native result when another transaction is changing the
	 * candidate. A later execution can retry invalidation.
	 */
	BeginInternalSubTransaction(NULL);
	PG_TRY();
	{
		(void) plan_command(table,
							psprintf("WITH candidate AS (SELECT plan_id FROM %s "
									 "WHERE enabled AND plan_id OPERATOR(pg_catalog.=) $1 "
									 "FOR UPDATE SKIP LOCKED) "
									 "UPDATE %s p SET enabled = false FROM candidate c "
									 "WHERE p.plan_id OPERATOR(pg_catalog.=) c.plan_id",
									 table, table),
							INT8OID, Int64GetDatum(id), false, NULL);
		ReleaseCurrentSubTransaction();
	}
	PG_CATCH();
	{
		ErrorData  *error;

		MemoryContextSwitchTo(context);
		error = CopyErrorData();
		FlushErrorState();
		RollbackAndReleaseCurrentSubTransaction();
		MemoryContextSwitchTo(context);
		CurrentResourceOwner = owner;
		if (error->sqlerrcode == ERRCODE_QUERY_CANCELED ||
			error->sqlerrcode == ERRCODE_ADMIN_SHUTDOWN)
			ReThrowError(error);
		elog(DEBUG1, "pg_genexec could not disable plan " INT64_FORMAT ": %s",
			 id, error->message);
		FreeErrorData(error);
	}
	PG_END_TRY();
	MemoryContextSwitchTo(context);
	CurrentResourceOwner = owner;
}
