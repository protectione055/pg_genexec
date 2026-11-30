#include "postgres.h"
 
#include "access/htup_details.h"

#include "catalog/namespace.h"
#include "catalog/pg_aggregate.h"
#include "common/int128.h"
#include "datatype/timestamp.h"
#include "catalog/pg_namespace_d.h"
#include "catalog/pg_operator.h"
#include "catalog/pg_type_d.h"
#include "lib/stringinfo.h"
#include "miscadmin.h"
#include "nodes/nodeFuncs.h"
#include "optimizer/optimizer.h"
#include "utils/builtins.h"
#include "utils/fmgrprotos.h"
#include "utils/json.h"
#include "utils/numeric.h"
#include "utils/lsyscache.h"
#include "utils/regproc.h"
#include "utils/rel.h"
#include "utils/syscache.h"

#include "fixed.h"
#include "verifier.h"

const int64 gen_decimal_powers[19] = {
	1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000,
	INT64CONST(1000000000), INT64CONST(10000000000), INT64CONST(100000000000),
	INT64CONST(1000000000000), INT64CONST(10000000000000), INT64CONST(100000000000000),
	INT64CONST(1000000000000000), INT64CONST(10000000000000000),
	INT64CONST(100000000000000000), INT64CONST(1000000000000000000)
};

#if USE_NATIVE_INT128
/* Common short, scale-two numerics need at most three base-10000 digits. */
static inline bool
scale_two(const char *data, int len, int weight, uint64 *value)
{
	uint16		digits[3] = {0};

	if (len > 6 || weight < -1 || weight > 1 ||
		(weight == -1 && len > 2) || (weight == 0 && len > 4))
		return false;
	if (len >= 2)
		memcpy(&digits[0], data, 2);
	if (len >= 4)
		memcpy(&digits[1], data + 2, 2);
	if (len == 6)
		memcpy(&digits[2], data + 4, 2);

	if (weight == -1)
		*value = digits[0] / 100;
	else if (weight == 0)
		*value = digits[0] * 100 + digits[1] / 100;
	else
		*value = digits[0] * 1000000ULL + digits[1] * 100 + digits[2] / 100;

	return weight == -1 ? digits[0] % 100 == 0 :
		weight == 0 ? digits[1] % 100 == 0 : digits[2] % 100 == 0;
}

/* The on-disk NumericShort/NumericLong layouts shared by PG 16 and 17. */
bool
gen_fixed_decode(Oid type, const void *datum, int scale, bool match_scale, int64 *out)
{
	const char *data;
	int			len;
	uint16		header;
	int			weight;
	bool		negative;
	uint64		digits = 0;
	int			shift;
	int			n;

	if (VARATT_IS_EXTERNAL(datum) || VARATT_IS_COMPRESSED(datum))
		return false;
	data = VARDATA_ANY(datum);
	len = VARSIZE_ANY_EXHDR(datum);
	if (type == BPCHAROID)
	{
		if (len != 1)
			return false;
		*out = (unsigned char) data[0];
		return true;
	}
	if (len < 2 || len % 2)
		return false;
	memcpy(&header, data, sizeof(header));
	data += 2;
	len -= 2;
	switch (header & 0xc000)
	{
		case 0x8000:
			if (match_scale && ((header & 0x1f80) >> 7) != scale)
				return false;
			negative = (header & 0x2000) != 0;
			weight = (header & 0x7f) - ((header & 0x40) ? 128 : 0);
			if (scale == 2 && scale_two(data, len, weight, &digits))
			{
				*out = negative ? -(int64) digits : (int64) digits;
				return true;
			}
			digits = 0;
			break;
		case 0xc000:
			return false;
		default:
		{
			int16		word;

			if (len < 2 || (match_scale && (header & 0x3fff) != scale))
				return false;
			memcpy(&word, data, sizeof(word));
			weight = word;
			negative = (header & 0x4000) != 0;
			data += 2;
			len -= 2;
			break;
		}
	}
	if (len == 0)
	{
		*out = 0;
		return true;
	}
	n = len / 2;
	if (n > 5)
		return false;
	for (int i = 0; i < n; i++)
	{
		uint16		digit;

		memcpy(&digit, data + 2 * i, sizeof(digit));
		if (digit > 9999)
			return false;
		digits = digits * 10000 + digit;
	}
	/* Five base-10000 digits can exceed uint64 before scaling. */
	if (n == 5)
	{
		uint16		first;

		memcpy(&first, data, sizeof(first));
		if (first > 1843)
			return false;
	}
	shift = 4 * (weight + 1 - n) + scale;
	if (shift > 18 || shift < -18)
		return false;
	if (shift >= 0)
	{
		int64		factor = gen_decimal_powers[shift];

		if (digits > (uint64) PG_INT64_MAX / factor)
			return false;
		digits *= factor;
	}
	else
	{
		int64		factor = gen_decimal_powers[-shift];

		if (digits % factor)
			return false;
		digits /= factor;
	}
	if (digits > PG_INT64_MAX)
		return false;
	*out = negative ? -(int64) digits : (int64) digits;
	return true;
}

static const char *
builtin_op(OpExpr *op)
{
	HeapTuple	tuple;
	Form_pg_operator form;
	const char *name = NULL;

	if (list_length(op->args) != 2 || op->opretset)
		return NULL;
	tuple = SearchSysCache1(OPEROID, ObjectIdGetDatum(op->opno));
	if (!HeapTupleIsValid(tuple))
		return NULL;
	form = (Form_pg_operator) GETSTRUCT(tuple);
	if (form->oprnamespace == PG_CATALOG_NAMESPACE)
		name = pstrdup(NameStr(form->oprname));
	ReleaseSysCache(tuple);
	return name;
}

/* These immutable constant expressions are enough for the QGEN predicates. */
static Const *
fixed_const(Node *node)
{
	check_stack_depth();
	if (IsA(node, Const))
		return (Const *) node;
	if (IsA(node, OpExpr))
	{
		OpExpr	   *op = (OpExpr *) node;
		const char *name = builtin_op(op);
		Node	   *left;
		Node	   *right;

		if (!name || !strchr("+-*", name[0]) || name[1])
			return NULL;
		left = linitial(op->args);
		right = lsecond(op->args);
		if (!((exprType(left) == NUMERICOID && exprType(right) == NUMERICOID &&
			   op->opresulttype == NUMERICOID) ||
			  (exprType(left) == DATEOID && exprType(right) == INTERVALOID &&
			   op->opresulttype == TIMESTAMPOID)))
			return NULL;
		if (!fixed_const(left) || !fixed_const(right))
			return NULL;
	}
	else if (IsA(node, FuncExpr))
	{
		FuncExpr   *fn = (FuncExpr *) node;
		Oid			from;

		if (fn->funcresulttype != NUMERICOID || list_length(fn->args) != 1 ||
			get_func_namespace(fn->funcid) != PG_CATALOG_NAMESPACE ||
			strcmp(get_func_name(fn->funcid), "numeric") != 0)
			return NULL;
		from = exprType(linitial(fn->args));
		if (!IsA(linitial(fn->args), Const) ||
			(from != INT2OID && from != INT4OID && from != INT8OID))
			return NULL;
	}
	else
		return NULL;

	return (Const *) evaluate_expr((Expr *) copyObject(node), exprType(node),
								   exprTypmod(node), exprCollation(node));
}

static int
add_column(GenFixed *fixed, Node *node)
{
	Var		   *var;
	int			scale = 0;

	if (!IsA(node, Var))
		return -1;
	var = (Var *) node;
	if (var->varno != 1 || var->varattno <= 0 || var->varlevelsup)
		return -1;
	switch (var->vartype)
	{
		case BPCHAROID:
			if (var->vartypmod != VARHDRSZ + 1 ||
				!get_collation_isdeterministic(var->varcollid))
				return -1;
			break;
		case NUMERICOID:
			if (var->vartypmod < VARHDRSZ ||
				((var->vartypmod - VARHDRSZ) >> 16) > 18)
				return -1;
			scale = (var->vartypmod - VARHDRSZ) & 0x7ff;
			if (scale > 9)
				return -1;
			break;
		case DATEOID:
			break;
		default:
			return -1;
	}
	for (int i = 0; i < fixed->ncols; i++)
		if (fixed->cols[i].attno == var->varattno)
			return i;
	if (fixed->ncols == GEN_MAX_COLS)
		return -1;
	fixed->cols[fixed->ncols].attno = var->varattno;
	fixed->cols[fixed->ncols].type = var->vartype;
	fixed->cols[fixed->ncols].scale = scale;
	return fixed->ncols++;
}

static bool
add_filter(GenFixed *fixed, Node *node)
{
	static const char *const comparisons[] = {"=", "<>", "<", "<=", ">", ">="};
	OpExpr	   *op;
	const char *name;
	int			col;
	size_t		cmp;
	Const	   *rhs;
	int64		value;

	check_stack_depth();
	if (IsA(node, BoolExpr) && ((BoolExpr *) node)->boolop == AND_EXPR)
	{
		ListCell   *cell;

		foreach(cell, ((BoolExpr *) node)->args)
			if (!add_filter(fixed, lfirst(cell)))
				return false;
		return true;
	}
	if (!IsA(node, OpExpr) || fixed->nfilters == GEN_MAX_FILTERS)
		return false;
	op = (OpExpr *) node;
	name = builtin_op(op);
	if (!name || op->opresulttype != BOOLOID)
		return false;
	for (cmp = 0; cmp < lengthof(comparisons); cmp++)
		if (strcmp(name, comparisons[cmp]) == 0)
			break;
	if (cmp == lengthof(comparisons))
		return false;
	col = add_column(fixed, linitial(op->args));
	if (col < 0)
		return false;
	rhs = fixed_const(lsecond(op->args));
	if (!rhs || rhs->constisnull)
		return false;
	if (fixed->cols[col].type == DATEOID && rhs->consttype == DATEOID)
		value = DatumGetInt32(rhs->constvalue);
	else if (fixed->cols[col].type == DATEOID && rhs->consttype == TIMESTAMPOID)
	{
		int64		timestamp = DatumGetInt64(rhs->constvalue);

		value = timestamp / USECS_PER_DAY;
		if (timestamp % USECS_PER_DAY || !IS_VALID_DATE(value))
			return false;
	}
	else if (fixed->cols[col].type != NUMERICOID || rhs->consttype != NUMERICOID ||
			 !gen_fixed_decode(NUMERICOID, DatumGetPointer(rhs->constvalue),
							   fixed->cols[col].scale, false, &value))
		return false;
	fixed->filters[fixed->nfilters].col = col;
	fixed->filters[fixed->nfilters].cmp = (GenCmp) cmp;
	fixed->filters[fixed->nfilters++].value = value;
	return true;
}

static int
add_expression(GenFixed *fixed, Node *node)
{
	GenFixedExpr expr;

	check_stack_depth();
	memset(&expr, 0, sizeof(expr));
	if (exprType(node) != NUMERICOID)
		return -1;
	if (IsA(node, Var))
	{
		expr.op = GEN_FIXED_COL;
		expr.left = add_column(fixed, node);
		if (expr.left < 0)
			return -1;
		expr.scale = fixed->cols[expr.left].scale;
	}
	else if (IsA(node, OpExpr))
	{
		OpExpr	   *op = (OpExpr *) node;
		const char *name = builtin_op(op);
		int			left_scale;
		int			right_scale;

		if (!name || !strchr("+-*", name[0]) || name[1])
			return -1;
		expr.op = name[0] == '+' ? GEN_FIXED_ADD :
			name[0] == '-' ? GEN_FIXED_SUB : GEN_FIXED_MUL;
		expr.left = add_expression(fixed, linitial(op->args));
		expr.right = add_expression(fixed, lsecond(op->args));
		if (expr.left < 0 || expr.right < 0)
			return -1;
		left_scale = fixed->exprs[expr.left].scale;
		right_scale = fixed->exprs[expr.right].scale;
		expr.scale = expr.op == GEN_FIXED_MUL ? left_scale + right_scale :
			Max(left_scale, right_scale);
	}
	else
	{
		Const	   *val = fixed_const(node);
		Datum		zero;

		if (!val || val->constisnull)
			return -1;
		zero = val->constvalue;
		if (numeric_is_nan(DatumGetNumeric(zero)) || numeric_is_inf(DatumGetNumeric(zero)))
			return -1;
		expr.op = GEN_FIXED_CONST;
		/* Typmod-less constants retain their declared display scale. */
		expr.scale = DatumGetInt32(DirectFunctionCall1(numeric_scale, zero));
		if (expr.scale > 9 ||
			!gen_fixed_decode(NUMERICOID, DatumGetPointer(zero), expr.scale, false, &expr.value))
			return -1;
	}
	if (expr.scale > 18)
		return -1;
	for (int i = 0; i < fixed->nexprs; i++)
		if (memcmp(&expr, &fixed->exprs[i], sizeof(expr)) == 0)
			return i;
	if (fixed->nexprs == GEN_FIXED_EXPRS)
		return -1;
	fixed->exprs[fixed->nexprs] = expr;
	return fixed->nexprs++;
}

bool
gen_fixed_shape(Query *query, GenQuery *shape)
{
	RangeTblEntry *rte = linitial_node(RangeTblEntry, query->rtable);
	GenFixed	fixed;
	ListCell   *cell;
	const char *names[GEN_FIXED_AGGS];

	memset(&fixed, 0, sizeof(fixed));
	if (rte->rtekind != RTE_RELATION || rte->relkind != RELKIND_RELATION ||
		rte->securityQuals || rte->tablesample)
		return false;
	if (query->jointree->quals && !add_filter(&fixed, query->jointree->quals))
		return false;
	foreach(cell, query->targetList)
	{
		TargetEntry *tle = lfirst_node(TargetEntry, cell);
		Node	   *node = (Node *) tle->expr;

		if (tle->resjunk)
			return false;
		if (IsA(node, Var) && !fixed.naggs && fixed.ngroups < (int) lengthof(fixed.groups))
		{
			int			col = add_column(&fixed, node);

			if (col < 0 || fixed.cols[col].type != BPCHAROID ||
				!get_sortgroupref_clause_noerr(tle->ressortgroupref, query->groupClause))
				return false;
			fixed.groups[fixed.ngroups++] = col;
		}
		else if (IsA(node, Aggref) && fixed.naggs < GEN_FIXED_AGGS)
		{
			Aggref	   *agg = (Aggref *) node;
			GenFixedAgg *out = &fixed.aggs[fixed.naggs];
			const char *name;

			if (agg->aggfilter || agg->aggdistinct || agg->aggorder ||
				agg->aggdirectargs || agg->agglevelsup || agg->aggkind != AGGKIND_NORMAL ||
				get_func_namespace(agg->aggfnoid) != PG_CATALOG_NAMESPACE)
				return false;
			name = get_func_name(agg->aggfnoid);
			if (!name)
				return false;
			if (strcmp(name, "count") == 0 && agg->aggstar && agg->aggtype == INT8OID)
				out->op = GEN_FIXED_COUNT;
			else if (!agg->aggstar && agg->aggtype == NUMERICOID &&
					 list_length(agg->args) == 1 &&
					 (strcmp(name, "sum") == 0 || strcmp(name, "avg") == 0))
			{
				out->op = name[0] == 's' ? GEN_FIXED_SUM : GEN_FIXED_AVG;
				out->input = add_expression(&fixed,
										(Node *) linitial_node(TargetEntry, agg->args)->expr);
				if (out->input < 0)
					return false;
			}
			else
				return false;
			/* SUM and AVG of the same expression share their transition state. */
			{
				int			input = out->op == GEN_FIXED_COUNT ? -1 : out->input;
				int			j;

				for (j = 0; j < fixed.ncells; j++)
					if (fixed.inputs[j] == input)
						break;
				if (j == fixed.ncells)
					fixed.inputs[fixed.ncells++] = input;
				out->cell = j;
			}
			names[fixed.naggs++] = tle->resname;
		}
		else
			return false;
	}
	if (!fixed.naggs || fixed.ngroups != list_length(query->groupClause))
		return false;
	memset(shape, 0, sizeof(*shape));
	shape->relid = rte->relid;
	shape->fixed = palloc(sizeof(fixed));
	memcpy(shape->fixed, &fixed, sizeof(fixed));
	memcpy(shape->fixed_names, names, fixed.naggs * sizeof(names[0]));
	return true;
}
#else
bool
gen_fixed_shape(Query *query, GenQuery *shape)
{
	return false;
}

bool
gen_fixed_decode(Oid type, const void *datum, int scale, bool match_scale, int64 *out)
{
	return false;
}
#endif

static void
column_name(StringInfo json, const GenQuery *shape, int col)
{
	escape_json(json, get_attname(shape->relid, shape->fixed->cols[col].attno, false));
}

void
gen_fixed_export_context(StringInfo json, const GenQuery *shape)
{
	static const char *const arith[] = {"Column", "Constant", "Add", "Sub", "Mul"};
	static const char *const aggs[] = {"sum", "count", "avg"};
	const GenFixed *fixed = shape->fixed;

	appendStringInfoString(json, ",\"operators\":[\"Filter\",\"ArithExpr\","
						   "\"BitPack\",\"DirectArrayAgg\",\"ScalarAgg\"],\"params\":[],\"filters\":[");
	for (int i = 0; i < fixed->nfilters; i++)
	{
		const GenFixedFilter *f = &fixed->filters[i];

		appendStringInfoString(json, i ? ",{\"col\":" : "{\"col\":");
		column_name(json, shape, f->col);
		appendStringInfo(json, ",\"cmp\":\"%s\",\"scaled_value\":" INT64_FORMAT ",\"scale\":%d}",
						 gen_cmp_name(f->cmp), f->value, fixed->cols[f->col].scale);
	}
	appendStringInfoString(json, "],\"exprs\":[");
	for (int i = 0; i < fixed->nexprs; i++)
	{
		const GenFixedExpr *expr = &fixed->exprs[i];

		appendStringInfo(json, "%s{\"id\":%d,\"kind\":\"%s\",\"scale\":%d",
						 i ? "," : "", i, arith[expr->op], expr->scale);
		if (expr->op == GEN_FIXED_COL)
		{
			appendStringInfoString(json, ",\"col\":");
			column_name(json, shape, expr->left);
		}
		else if (expr->op == GEN_FIXED_CONST)
			appendStringInfo(json, ",\"scaled_value\":" INT64_FORMAT, expr->value);
		else
			appendStringInfo(json, ",\"left\":%d,\"right\":%d", expr->left, expr->right);
		appendStringInfoChar(json, '}');
	}
	appendStringInfoString(json, "],\"group_cols\":[");
	for (int i = 0; i < fixed->ngroups; i++)
	{
		if (i)
			appendStringInfoChar(json, ',');
		column_name(json, shape, fixed->groups[i]);
	}
	appendStringInfoString(json, "],\"aggregates\":[");
	for (int i = 0; i < fixed->naggs; i++)
	{
		const GenFixedAgg *agg = &fixed->aggs[i];

		appendStringInfo(json, "%s{\"agg\":\"%s\",\"input\":%d,\"name\":",
						 i ? "," : "", aggs[agg->op], agg->op == GEN_FIXED_COUNT ? -1 : agg->input);
		escape_json(json, shape->fixed_names[i]);
		appendStringInfoChar(json, '}');
	}
	appendStringInfoChar(json, ']');
}

static void
fixed_bad_field(const char *field, const char *expected)
{
	ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
					errmsg("fixed-point IR field \"%s\" requires %s", field, expected)));
}

static JsonbValue *
fixed_field(JsonbContainer *obj, const char *name)
{
	return getKeyJsonValueFromContainer(obj, name, strlen(name), NULL);
}

static JsonbContainer *
fixed_container(JsonbValue *value, const char *name, bool array)
{
	if (!value || value->type != jbvBinary ||
		(array ? !JsonContainerIsArray(value->val.binary.data) :
		 !JsonContainerIsObject(value->val.binary.data)))
		fixed_bad_field(name, array ? "an array" : "an object");
	return value->val.binary.data;
}

static const char *
fixed_string(JsonbValue *value, const char *name)
{
	if (!value || value->type != jbvString || value->val.string.len == 0)
		fixed_bad_field(name, "a nonempty string");
	return pnstrdup(value->val.string.val, value->val.string.len);
}

static int64
fixed_int64(JsonbValue *value, const char *name)
{
	char	   *str;
	int64		result;

	if (!value || value->type != jbvNumeric)
		fixed_bad_field(name, "an integer");
	str = DatumGetCString(DirectFunctionCall1(numeric_out,
											  NumericGetDatum(value->val.numeric)));
	if (strchr(str, '.') != NULL)
		fixed_bad_field(name, "an integer");
	result = pg_strtoint64(str);
	pfree(str);
	return result;
}

static GenCmp
fixed_parse_cmp(const char *name)
{
	for (int i = 0; i <= GEN_GE; i++)
		if (strcmp(name, gen_cmp_name((GenCmp) i)) == 0)
			return (GenCmp) i;
	fixed_bad_field("cmp", "one of eq, ne, lt, le, gt, ge");
	return GEN_EQ;
}

static bool
fixed_same_table(const char *name, Oid relid)
{
	List	   *names = stringToQualifiedNameList(name, NULL);

	return RangeVarGetRelid(makeRangeVarFromNameList(names), NoLock, true) == relid;
}

static int
fixed_find_col(const GenFixed *fixed, AttrNumber attno)
{
	for (int i = 0; i < fixed->ncols; i++)
		if (fixed->cols[i].attno == attno)
			return i;
	return -1;
}

static int
fixed_col_by_name(const GenFixed *fixed, Oid relid, const char *name)
{
	AttrNumber	attno = get_attnum(relid, name);
	int			idx;

	if (attno <= 0)
		ereport(ERROR, (errcode(ERRCODE_UNDEFINED_COLUMN),
						errmsg("fixed-point IR column \"%s\" does not exist", name)));
	idx = fixed_find_col(fixed, attno);
	if (idx < 0)
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("fixed-point IR column \"%s\" is missing from scan_cols", name)));
	return idx;
}

static bool
fixed_expr_equal(const GenFixed *a, int ai, const GenFixed *b, int bi)
{
	const GenFixedExpr *ea = &a->exprs[ai];
	const GenFixedExpr *eb = &b->exprs[bi];

	if (ea->op != eb->op || ea->scale != eb->scale)
		return false;
	if (ea->op == GEN_FIXED_COL)
		return a->cols[ea->left].attno == b->cols[eb->left].attno;
	if (ea->op == GEN_FIXED_CONST)
		return ea->value == eb->value;
	if (ea->op == GEN_FIXED_ADD || ea->op == GEN_FIXED_MUL)
		return (fixed_expr_equal(a, ea->left, b, eb->left) &&
				fixed_expr_equal(a, ea->right, b, eb->right)) ||
			(fixed_expr_equal(a, ea->left, b, eb->right) &&
			 fixed_expr_equal(a, ea->right, b, eb->left));
	return fixed_expr_equal(a, ea->left, b, eb->left) &&
		fixed_expr_equal(a, ea->right, b, eb->right);
}

static void
fixed_verify_guards(JsonbContainer *guard_arr, Oid relid, const char *expected_hash)
{
	JsonbIterator *it = JsonbIteratorInit(guard_arr);
	JsonbValue	val;
	JsonbIteratorToken tok;
	bool		saw_schema = false;

	while ((tok = JsonbIteratorNext(&it, &val, true)) != WJB_DONE)
	{
		JsonbContainer *obj;
		const char *type;

		if (tok != WJB_ELEM)
			continue;
		obj = fixed_container(&val, "guards[]", false);
		type = fixed_string(fixed_field(obj, "type"), "guards[].type");
		if (strcmp(type, "schema_version") == 0)
		{
			const char *tbl = fixed_string(fixed_field(obj, "table"), "guards[].table");
			const char *h = fixed_string(fixed_field(obj, "expected_attnum_hash"),
										 "guards[].expected_attnum_hash");

			if (!fixed_same_table(tbl, relid))
				ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
								errmsg("schema_version guard table does not match SQL template")));
			if (strcmp(h, expected_hash) != 0)
				ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
								errmsg("schema_version guard mismatch: expected current hash %s",
									   expected_hash)));
			saw_schema = true;
		}
		else
			ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
							errmsg("unsupported fixed-point guard type \"%s\"", type)));
	}
	if (!saw_schema)
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("fixed-point IR requires a schema_version guard")));
}

void
gen_fixed_verify(const GenQuery *shape, Relation rel, Jsonb *ir, Jsonb *guards,
				 GenProgram *program)
{
	char	   *hash = gen_schema_hash(rel);
	const GenFixed *expected = shape->fixed;
	GenFixed	parsed;
	JsonbContainer *root;
	JsonbContainer *params_arr;
	JsonbContainer *cols_arr;
	JsonbContainer *ops_arr;
	JsonbContainer *emit_obj;
	JsonbContainer *ir_guards;
	JsonbIterator *it;
	JsonbValue	val;
	JsonbIteratorToken tok;
	const char *table_name;
	bool		saw_bitpack = false;
	bool		saw_agg = false;
	bool		matched_filter[GEN_MAX_FILTERS] = {false};
	int			agg_size = 0;

	if (!gen_supported_relation(rel))
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("expected a heap table without inheritance children or row security")));
	if (!JsonContainerIsObject(&ir->root))
		fixed_bad_field("ir", "an object");
	if (!JsonContainerIsArray(&guards->root))
		fixed_bad_field("guards", "an array");

	root = &ir->root;
	(void) fixed_string(fixed_field(root, "pipeline_name"), "pipeline_name");
	table_name = fixed_string(fixed_field(root, "table"), "table");
	if (!fixed_same_table(table_name, shape->relid))
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("fixed-point IR table does not match SQL template")));

	params_arr = fixed_container(fixed_field(root, "params"), "params", true);
	if (JsonContainerSize(params_arr) != 0)
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("fixed-point IR params must be empty")));

	ir_guards = fixed_container(fixed_field(root, "guards"), "guards", true);
	if (compareJsonbContainers(ir_guards, &guards->root) != 0)
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("guards argument must match IR guards")));
	fixed_verify_guards(ir_guards, shape->relid, hash);

	memset(&parsed, 0, sizeof(parsed));
	cols_arr = fixed_container(fixed_field(root, "scan_cols"), "scan_cols", true);
	it = JsonbIteratorInit(cols_arr);
	while ((tok = JsonbIteratorNext(&it, &val, true)) != WJB_DONE)
	{
		const char *cname;
		AttrNumber	attno;
		Form_pg_attribute attr;
		int			scale = 0;

		if (tok != WJB_ELEM)
			continue;
		if (parsed.ncols == GEN_MAX_COLS)
			ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
							errmsg("too many fixed-point scan_cols")));
		cname = fixed_string(&val, "scan_cols[]");
		attno = get_attnum(shape->relid, cname);
		if (attno <= 0)
			ereport(ERROR, (errcode(ERRCODE_UNDEFINED_COLUMN),
							errmsg("fixed-point IR column \"%s\" does not exist", cname)));
		if (fixed_find_col(&parsed, attno) >= 0)
			ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
							errmsg("duplicate fixed-point scan_col \"%s\"", cname)));
		if (fixed_find_col(expected, attno) < 0)
			ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
							errmsg("fixed-point scan_col \"%s\" is unused by SQL template", cname)));
		attr = TupleDescAttr(RelationGetDescr(rel), attno - 1);
		if (attr->atttypid == NUMERICOID)
		{
			if (attr->atttypmod < VARHDRSZ)
				ereport(ERROR, (errcode(ERRCODE_DATATYPE_MISMATCH),
								errmsg("NUMERIC column \"%s\" requires declared precision and scale", cname)));
			scale = (attr->atttypmod - VARHDRSZ) & 0xffff;
		}
		else if (attr->atttypid != DATEOID && attr->atttypid != BPCHAROID)
			ereport(ERROR, (errcode(ERRCODE_DATATYPE_MISMATCH),
							errmsg("unsupported fixed-point column type for \"%s\"", cname)));
		parsed.cols[parsed.ncols].attno = attno;
		parsed.cols[parsed.ncols].type = attr->atttypid;
		parsed.cols[parsed.ncols].scale = scale;
		parsed.ncols++;
	}
	if (parsed.ncols != expected->ncols)
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("fixed-point scan_cols count must match SQL template")));

	ops_arr = fixed_container(fixed_field(root, "ops"), "ops", true);
	it = JsonbIteratorInit(ops_arr);
	while ((tok = JsonbIteratorNext(&it, &val, true)) != WJB_DONE)
	{
		JsonbContainer *obj;
		const char *op;

		if (tok != WJB_ELEM)
			continue;
		if (saw_agg)
			ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
							errmsg("aggregate must be the final fixed-point op")));
		obj = fixed_container(&val, "ops[]", false);
		op = fixed_string(fixed_field(obj, "op"), "ops[].op");
		if (strcmp(op, "Filter") == 0)
		{
			int			col;
			GenCmp		cmp;
			int64		scaled_val;
			int64		scale;

			if (parsed.nfilters == GEN_MAX_FILTERS)
				ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
								errmsg("too many fixed-point Filter ops")));
			col = fixed_col_by_name(&parsed, shape->relid,
									fixed_string(fixed_field(obj, "col"), "Filter.col"));
			cmp = fixed_parse_cmp(fixed_string(fixed_field(obj, "cmp"), "Filter.cmp"));
			scaled_val = fixed_int64(fixed_field(obj, "scaled_value"), "Filter.scaled_value");
			scale = fixed_int64(fixed_field(obj, "scale"), "Filter.scale");
			if (scale != parsed.cols[col].scale)
				ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
								errmsg("Filter scale %lld does not match column scale %d",
									   (long long) scale, parsed.cols[col].scale)));
			parsed.filters[parsed.nfilters].col = col;
			parsed.filters[parsed.nfilters].cmp = cmp;
			parsed.filters[parsed.nfilters].value = scaled_val;
			parsed.nfilters++;
		}
		else if (strcmp(op, "ArithExpr") == 0)
		{
			const char *kind = fixed_string(fixed_field(obj, "kind"), "ArithExpr.kind");
			int64		id = fixed_int64(fixed_field(obj, "id"), "ArithExpr.id");
			int64		scale = fixed_int64(fixed_field(obj, "scale"), "ArithExpr.scale");
			GenFixedExpr expr;

			if (parsed.nexprs == GEN_FIXED_EXPRS)
				ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
								errmsg("too many ArithExpr ops")));
			if (id != parsed.nexprs)
				ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
								errmsg("ArithExpr id must be sequential starting at 0")));
			if (scale < 0 || scale > 18)
				ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
								errmsg("ArithExpr scale must be between 0 and 18")));
			memset(&expr, 0, sizeof(expr));
			expr.scale = (int) scale;
			if (strcmp(kind, "Column") == 0)
			{
				int			col = fixed_col_by_name(&parsed, shape->relid,
													fixed_string(fixed_field(obj, "col"), "ArithExpr.col"));

				if (parsed.cols[col].type != NUMERICOID || expr.scale != parsed.cols[col].scale)
					ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
									errmsg("ArithExpr Column scale or type mismatch")));
				expr.op = GEN_FIXED_COL;
				expr.left = col;
			}
			else if (strcmp(kind, "Constant") == 0)
			{
				if (expr.scale > 9)
					ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
									errmsg("ArithExpr Constant scale must be <= 9")));
				expr.op = GEN_FIXED_CONST;
				expr.value = fixed_int64(fixed_field(obj, "scaled_value"), "ArithExpr.scaled_value");
			}
			else if (strcmp(kind, "Add") == 0 || strcmp(kind, "Sub") == 0 || strcmp(kind, "Mul") == 0)
			{
				int64		left = fixed_int64(fixed_field(obj, "left"), "ArithExpr.left");
				int64		right = fixed_int64(fixed_field(obj, "right"), "ArithExpr.right");
				int			expected_scale;

				if (left < 0 || left >= parsed.nexprs || right < 0 || right >= parsed.nexprs)
					ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
									errmsg("ArithExpr operand id out of bounds")));
				expr.op = kind[0] == 'A' ? GEN_FIXED_ADD : (kind[0] == 'S' ? GEN_FIXED_SUB : GEN_FIXED_MUL);
				expr.left = (int) left;
				expr.right = (int) right;
				expected_scale = expr.op == GEN_FIXED_MUL ?
					parsed.exprs[left].scale + parsed.exprs[right].scale :
					Max(parsed.exprs[left].scale, parsed.exprs[right].scale);
				if (expr.scale != expected_scale)
					ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
									errmsg("ArithExpr scale %d does not match computed scale %d",
										   expr.scale, expected_scale)));
			}
			else
				fixed_bad_field("ArithExpr.kind", "Column, Constant, Add, Sub, or Mul");
			parsed.exprs[parsed.nexprs++] = expr;
		}
		else if (strcmp(op, "BitPack") == 0)
		{
			JsonbContainer *gcols = fixed_container(fixed_field(obj, "cols"), "BitPack.cols", true);
			JsonbContainer *bits = fixed_container(fixed_field(obj, "bits"), "BitPack.bits", true);
			JsonbIterator *git;
			JsonbValue	gval;
			JsonbIteratorToken gtok;
			int			nbits = 0;

			if (saw_bitpack)
				ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
								errmsg("duplicate BitPack op")));
			saw_bitpack = true;
			git = JsonbIteratorInit(gcols);
			while ((gtok = JsonbIteratorNext(&git, &gval, true)) != WJB_DONE)
			{
				int			col;

				if (gtok != WJB_ELEM)
					continue;
				if (parsed.ngroups == (int) lengthof(parsed.groups))
					ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
									errmsg("fixed-point BitPack supports at most 2 group columns")));
				col = fixed_col_by_name(&parsed, shape->relid,
										fixed_string(&gval, "BitPack.cols[]"));
				if (parsed.cols[col].type != BPCHAROID)
					ereport(ERROR, (errcode(ERRCODE_DATATYPE_MISMATCH),
									errmsg("fixed-point BitPack requires CHAR(1) group columns")));
				parsed.groups[parsed.ngroups++] = col;
			}
			git = JsonbIteratorInit(bits);
			while ((gtok = JsonbIteratorNext(&git, &gval, true)) != WJB_DONE)
			{
				if (gtok != WJB_ELEM)
					continue;
				if (fixed_int64(&gval, "BitPack.bits[]") != 8)
					ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
									errmsg("fixed-point BitPack requires 8 bits per CHAR(1) column")));
				nbits++;
			}
			if (parsed.ngroups == 0 || nbits != parsed.ngroups)
				ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
								errmsg("BitPack cols and bits length mismatch")));
		}
		else if (strcmp(op, "DirectArrayAgg") == 0 || strcmp(op, "ScalarAgg") == 0)
		{
			bool		is_direct = strcmp(op, "DirectArrayAgg") == 0;
			int64		size = fixed_int64(fixed_field(obj, "size"), "agg.size");
			JsonbContainer *aggs_arr = fixed_container(fixed_field(obj, "aggregates"),
													   "agg.aggregates", true);
			JsonbIterator *ait;
			JsonbValue	aval;
			JsonbIteratorToken atok;

			saw_agg = true;
			if (is_direct && parsed.ngroups == 0)
				ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
								errmsg("DirectArrayAgg requires BitPack group columns")));
			if (!is_direct && parsed.ngroups != 0)
				ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
								errmsg("ScalarAgg cannot be used with BitPack group columns")));
			if (size != (1LL << (8 * parsed.ngroups)))
				ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
								errmsg("fixed-point aggregate size must equal %d",
									   1 << (8 * parsed.ngroups))));
			agg_size = (int) size;
			ait = JsonbIteratorInit(aggs_arr);
			while ((atok = JsonbIteratorNext(&ait, &aval, true)) != WJB_DONE)
			{
				JsonbContainer *aobj;
				const char *aname;
				int64		input;
				GenFixedAgg *out;
				int			j;

				if (atok != WJB_ELEM)
					continue;
				if (parsed.naggs == GEN_FIXED_AGGS)
					ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
									errmsg("too many fixed-point aggregates")));
				aobj = fixed_container(&aval, "aggregates[]", false);
				aname = fixed_string(fixed_field(aobj, "agg"), "aggregates[].agg");
				input = fixed_int64(fixed_field(aobj, "input"), "aggregates[].input");
				out = &parsed.aggs[parsed.naggs];
				if (strcmp(aname, "count") == 0)
				{
					if (input != -1)
						ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
										errmsg("count aggregate input must be -1")));
					out->op = GEN_FIXED_COUNT;
					out->input = 0;
				}
				else if (strcmp(aname, "sum") == 0 || strcmp(aname, "avg") == 0)
				{
					if (input < 0 || input >= parsed.nexprs)
						ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
										errmsg("aggregate input expr id out of bounds")));
					out->op = aname[0] == 's' ? GEN_FIXED_SUM : GEN_FIXED_AVG;
					out->input = (int) input;
				}
				else
					fixed_bad_field("aggregates[].agg", "sum, count, or avg");
				for (j = 0; j < parsed.ncells; j++)
					if (parsed.inputs[j] == (out->op == GEN_FIXED_COUNT ? -1 : out->input))
						break;
				if (j == parsed.ncells)
					parsed.inputs[parsed.ncells++] = out->op == GEN_FIXED_COUNT ? -1 : out->input;
				out->cell = j;
				parsed.naggs++;
			}
		}
		else
			ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
							errmsg("unsupported fixed-point IR op \"%s\"", op)));
	}
	if (!saw_agg || parsed.naggs == 0)
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("fixed-point IR requires a final DirectArrayAgg or ScalarAgg")));

	/* Validate emit block. */
	emit_obj = fixed_container(fixed_field(root, "emit"), "emit", false);
	{
		JsonbContainer *egroups = fixed_container(fixed_field(emit_obj, "group_cols"),
												  "emit.group_cols", true);
		JsonbContainer *eaggs = fixed_container(fixed_field(emit_obj, "agg_cols"),
												"emit.agg_cols", true);
		int			gi = 0;
		int			ai = 0;

		it = JsonbIteratorInit(egroups);
		while ((tok = JsonbIteratorNext(&it, &val, true)) != WJB_DONE)
		{
			if (tok != WJB_ELEM)
				continue;
			if (gi >= parsed.ngroups ||
				fixed_col_by_name(&parsed, shape->relid, fixed_string(&val, "emit.group_cols[]")) !=
				parsed.groups[gi])
				ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
								errmsg("emit.group_cols must match BitPack group columns")));
			gi++;
		}
		if (gi != parsed.ngroups)
			ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
							errmsg("emit.group_cols count mismatch")));

		it = JsonbIteratorInit(eaggs);
		while ((tok = JsonbIteratorNext(&it, &val, true)) != WJB_DONE)
		{
			if (tok != WJB_ELEM)
				continue;
			if (ai >= expected->naggs ||
				strcmp(fixed_string(&val, "emit.agg_cols[]"), shape->fixed_names[ai]) != 0)
				ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
								errmsg("emit.agg_cols must match SQL template output aliases")));
			ai++;
		}
		if (ai != expected->naggs)
			ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
							errmsg("emit.agg_cols count mismatch")));
	}

	/* Semantic equivalence check against the analyzed SQL shape (filter order independent). */
	if (parsed.nfilters != expected->nfilters)
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("fixed-point IR filter count must match SQL template")));
	for (int i = 0; i < parsed.nfilters; i++)
	{
		const GenFixedFilter *pf = &parsed.filters[i];
		AttrNumber	patt = parsed.cols[pf->col].attno;
		bool		found = false;

		for (int j = 0; j < expected->nfilters; j++)
		{
			const GenFixedFilter *ef = &expected->filters[j];

			if (!matched_filter[j] &&
				expected->cols[ef->col].attno == patt &&
				ef->cmp == pf->cmp &&
				ef->value == pf->value)
			{
				matched_filter[j] = true;
				found = true;
				break;
			}
		}
		if (!found)
			ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
							errmsg("fixed-point IR filter %d does not match SQL template", i)));
	}
	if (parsed.ngroups != expected->ngroups)
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("fixed-point IR group count must match SQL template")));
	for (int i = 0; i < parsed.ngroups; i++)
		if (parsed.cols[parsed.groups[i]].attno != expected->cols[expected->groups[i]].attno)
			ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
							errmsg("fixed-point IR group column %d does not match SQL template", i)));
	if (parsed.naggs != expected->naggs)
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("fixed-point IR aggregate count must match SQL template")));
	for (int i = 0; i < parsed.naggs; i++)
	{
		if (parsed.aggs[i].op != expected->aggs[i].op)
			ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
							errmsg("fixed-point IR aggregate %d op mismatch", i)));
		if (parsed.aggs[i].op != GEN_FIXED_COUNT &&
			!fixed_expr_equal(&parsed, parsed.aggs[i].input, expected, expected->aggs[i].input))
			ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
							errmsg("fixed-point IR aggregate %d expression does not match SQL template", i)));
	}

	memset(program, 0, sizeof(*program));
	program->relid = shape->relid;
	memcpy(&program->fixed, &parsed, sizeof(parsed));
	strlcpy(program->schema_hash, hash, sizeof(program->schema_hash));
	program->ncols = parsed.ncols;
	program->ngroups = parsed.ngroups;
	program->size = agg_size;
	for (int i = 0; i < parsed.ncols; i++)
	{
		program->cols[i].attno = parsed.cols[i].attno;
		program->cols[i].type = parsed.cols[i].type;
		program->max_attno = Max(program->max_attno, parsed.cols[i].attno);
	}
}
