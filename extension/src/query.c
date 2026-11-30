#include "postgres.h"

#include "access/heapam.h"
#include "access/table.h"
#include "catalog/pg_am_d.h"
#include "catalog/pg_aggregate.h"
#include "catalog/pg_namespace_d.h"
#include "catalog/pg_operator.h"
#include "catalog/pg_proc.h"
#include "catalog/pg_type_d.h"
#include "executor/executor.h"
#include "lib/stringinfo.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "parser/analyze.h"
#include "parser/parser.h"
#include "utils/acl.h"
#include "utils/lsyscache.h"
#include "utils/rel.h"
#include "utils/syscache.h"

#include "fixed.h"
#include "common/hashfn.h"

static bool
integer_type(Oid type)
{
	return type == INT2OID || type == INT4OID || type == INT8OID;
}

bool
gen_supported_relation(Relation rel)
{
	return rel->rd_rel->relkind == RELKIND_RELATION &&
		rel->rd_rel->relam == HEAP_TABLE_AM_OID &&
		!rel->rd_rel->relrowsecurity && !rel->rd_rel->relhassubclass;
}

static bool
is_column(Node *node, Var **var)
{
	if (!IsA(node, Var))
		return false;
	*var = (Var *) node;
	return (*var)->varno == 1 && (*var)->varlevelsup == 0 &&
		(*var)->varattno > 0;
}

static bool
comparison(OpExpr *op, GenCmp *cmp)
{
	static const char *names[] = {"=", "<>", "<", "<=", ">", ">="};
	HeapTuple	tuple = SearchSysCache1(OPEROID, ObjectIdGetDatum(op->opno));
	Form_pg_operator form;
	bool		found = false;

	if (!HeapTupleIsValid(tuple))
		return false;
	form = (Form_pg_operator) GETSTRUCT(tuple);
	if (form->oprnamespace == PG_CATALOG_NAMESPACE && form->oprresult == BOOLOID)
	{
		for (size_t i = 0; i < lengthof(names); i++)
			if (strcmp(NameStr(form->oprname), names[i]) == 0)
			{
				*cmp = (GenCmp) i;
				found = true;
				break;
			}
	}
	ReleaseSysCache(tuple);
	return found;
}

static bool
add_filter(Node *node, GenQuery *shape)
{
	static const GenCmp reversed[] = {GEN_EQ, GEN_NE, GEN_GT, GEN_GE, GEN_LT, GEN_LE};
	OpExpr	   *op;
	Node	   *arg;
	Var		   *var;
	GenFilter	filter = {0};
	int			pos;

	if (IsA(node, BoolExpr) && ((BoolExpr *) node)->boolop == AND_EXPR)
	{
		ListCell   *cell;

		foreach(cell, ((BoolExpr *) node)->args)
			if (!add_filter(lfirst(cell), shape))
				return false;
		return true;
	}

	if (!IsA(node, OpExpr) || shape->nfilters == GEN_MAX_FILTERS)
		return false;
	op = (OpExpr *) node;
	if (list_length(op->args) != 2 || op->opretset || !comparison(op, &filter.cmp))
		return false;
	arg = lsecond(op->args);
	if (!is_column(linitial(op->args), &var))
	{
		if (!is_column(arg, &var))
			return false;
		arg = linitial(op->args);
		filter.cmp = reversed[filter.cmp];
	}
	filter.attno = var->varattno;
	filter.param_type = exprType(arg);
	if (!((integer_type(var->vartype) && integer_type(filter.param_type)) ||
		  (var->vartype == DATEOID && filter.param_type == DATEOID)))
		return false;
	if (IsA(arg, Param))
	{
		Param	   *param = (Param *) arg;

		if (param->paramkind != PARAM_EXTERN || param->paramid < 1 ||
			param->paramid > GEN_MAX_FILTERS)
			return false;
		filter.param_slot = param->paramid;
	}
	else if (!IsA(arg, Const))
		return false;

	/* A unique (column, comparator) gives each predicate a stable position. */
	for (pos = 0; pos < shape->nfilters; pos++)
	{
		GenFilter  *old = &shape->filters[pos];

		if (old->attno == filter.attno && old->cmp == filter.cmp)
			return false;
		if (old->attno > filter.attno ||
			(old->attno == filter.attno && old->cmp > filter.cmp))
			break;
	}

	for (int i = shape->nfilters; i > pos; i--)
	{
		shape->filters[i] = shape->filters[i - 1];
		shape->args[i] = shape->args[i - 1];
	}
	shape->filters[pos] = filter;
	shape->args[pos] = arg;
	shape->nfilters++;
	return true;
}

static bool
sum_column(Aggref *agg, Var **var)
{
	const char *name;

	if (list_length(agg->args) != 1 || agg->aggfilter || agg->aggdistinct ||
		agg->aggorder || agg->aggdirectargs || agg->aggstar ||
		agg->agglevelsup || agg->aggkind != AGGKIND_NORMAL ||
		!is_column((Node *) linitial_node(TargetEntry, agg->args)->expr, var) ||
		!integer_type((*var)->vartype) ||
		get_func_namespace(agg->aggfnoid) != PG_CATALOG_NAMESPACE)
		return false;
	name = get_func_name(agg->aggfnoid);
	return name && strcmp(name, "sum") == 0 &&
		agg->aggtype == ((*var)->vartype == INT8OID ? NUMERICOID : INT8OID);
}

bool
gen_simple_select(Query *query)
{
	return !(query->commandType != CMD_SELECT || query->utilityStmt ||
		query->hasSubLinks || query->hasTargetSRFs || query->hasWindowFuncs ||
		query->hasModifyingCTE || query->hasRecursive || query->hasRowSecurity ||
		!query->hasAggs || query->cteList || query->groupingSets ||
		query->havingQual || query->distinctClause ||
		query->limitOffset || query->limitCount || query->rowMarks ||
		query->setOperations || !query->jointree ||
		list_length(query->jointree->fromlist) != 1 ||
		!IsA(linitial(query->jointree->fromlist), RangeTblRef) ||
		linitial_node(RangeTblRef, query->jointree->fromlist)->rtindex != 1 ||
		list_length(query->rtable) != 1);
}

static bool
integer_query_shape(Query *query, GenQuery *shape)
{
	RangeTblEntry *rte;
	ListCell   *cell;
	bool		seen_sum = false;

	if (query->sortClause)
		return false;
	rte = linitial_node(RangeTblEntry, query->rtable);
	if (rte->rtekind != RTE_RELATION || rte->relkind != RELKIND_RELATION ||
		rte->securityQuals || rte->tablesample)
		return false;
	shape->relid = rte->relid;

	foreach(cell, query->targetList)
	{
		TargetEntry *tle = lfirst_node(TargetEntry, cell);
		Node	   *expr = (Node *) tle->expr;
		Var		   *var;

		if (tle->resjunk || seen_sum)
			return false;
		if (IsA(expr, Aggref) && sum_column((Aggref *) expr, &var))
		{
			shape->value = var->varattno;
			shape->sum_type = ((Aggref *) expr)->aggtype;
			shape->sum_name = tle->resname;
			seen_sum = true;
		}
		else if (is_column(expr, &var) && shape->ngroups < GEN_MAX_GROUPS &&
				 (integer_type(var->vartype) || var->vartype == DATEOID) &&
				 get_sortgroupref_clause_noerr(tle->ressortgroupref, query->groupClause))
		{
			for (int i = 0; i < shape->ngroups; i++)
				if (shape->groups[i] == var->varattno)
					return false;
			shape->groups[shape->ngroups++] = var->varattno;
		}
		else
			return false;
	}
	return seen_sum && shape->ngroups > 0 &&
		shape->ngroups == list_length(query->groupClause) &&
		(!query->jointree->quals || add_filter(query->jointree->quals, shape));
}

bool
gen_query_shape(Query *query, GenQuery *shape)
{
	memset(shape, 0, sizeof(*shape));
	return gen_simple_select(query) &&
		(integer_query_shape(query, shape) || gen_fixed_shape(query, shape));
}

Query *
gen_parse_template(const char *sql, GenQuery *shape)
{
	List	   *raw = raw_parser(sql, RAW_PARSE_DEFAULT);
	Oid		   *types = NULL;
	int			nparams = 0;
	Query	   *query;

	if (list_length(raw) != 1 ||
		!IsA(linitial_node(RawStmt, raw)->stmt, SelectStmt) ||
		((SelectStmt *) linitial_node(RawStmt, raw)->stmt)->intoClause)
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("SQL template must contain one SELECT")));
	query = parse_analyze_varparams(linitial_node(RawStmt, raw), sql,
									&types, &nparams, NULL);
	if (!gen_query_shape(query, shape) || nparams > GEN_MAX_FILTERS)
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("expected one heap table, integer SUM or supported fixed-point aggregates, and AND-connected comparisons")));
	for (int i = 0; i < shape->nfilters; i++)
		if (shape->filters[i].param_slot == 0)
			ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
							errmsg("SQL template filters must use $n parameters")));
	shape->nparams = nparams;
	for (int i = 0; i < nparams; i++)
	{
		if (!OidIsValid(types[i]) || types[i] == UNKNOWNOID)
			ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
							errmsg("SQL template parameter slots must be consecutive")));
		shape->param_types[i] = types[i];
	}
	return query;
}

char *
gen_query_fingerprint(const GenQuery *shape)
{
	StringInfoData fp;

	if (shape->fixed)
		return psprintf("v2/%u/%016" INT64_MODIFIER "x", shape->relid,
						hash_bytes_extended((const unsigned char *) shape->fixed,
											sizeof(*shape->fixed), 0));
	initStringInfo(&fp);
	appendStringInfo(&fp, "v1/%u/%d/%u/g", shape->relid, shape->value,
					 shape->sum_type);
	for (int i = 0; i < shape->ngroups; i++)
		appendStringInfo(&fp, "/%d", shape->groups[i]);
	appendStringInfoString(&fp, "/f");
	for (int i = 0; i < shape->nfilters; i++)
		appendStringInfo(&fp, "/%d:%d", shape->filters[i].attno, shape->filters[i].cmp);
	return fp.data;
}

void
gen_check_select(Query *query)
{
	ExecCheckPermissions(query->rtable, query->rteperminfos, true);
}
