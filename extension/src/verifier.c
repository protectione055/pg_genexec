#include "postgres.h"

#include "catalog/namespace.h"
#include "catalog/pg_type_d.h"
#include "utils/lsyscache.h"
#include "utils/regproc.h"
#include "utils/rel.h"

#include "verifier.h"

static AttrNumber
attribute(Oid relid, const char *name)
{
	AttrNumber	attno = get_attnum(relid, name);

	if (attno <= 0)
		ereport(ERROR, (errcode(ERRCODE_UNDEFINED_COLUMN),
						errmsg("IR column \"%s\" does not exist", name)));
	return attno;
}

static int
column(const GenProgram *program, AttrNumber attno)
{
	for (int i = 0; i < program->ncols; i++)
		if (program->cols[i].attno == attno)
			return i;
	return -1;
}

static int
projected(const GenProgram *program, const char *name)
{
	int index = column(program, attribute(program->relid, name));

	if (index < 0)
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("IR column \"%s\" is missing from scan_cols", name)));
	return index;
}

static bool
same_table(const char *name, Oid relid)
{
	List	   *names = stringToQualifiedNameList(name, NULL);

	return RangeVarGetRelid(makeRangeVarFromNameList(names), NoLock, true) == relid;
}

void
gen_verify(const GenQuery *shape, const GenIR *ir, Relation rel, GenProgram *program, bool registration)
{
	bool		matched[GEN_MAX_FILTERS] = {false};
	int			total_bits = 0;
	char	   *hash = gen_schema_hash(rel);

	memset(program, 0, sizeof(*program));
	program->relid = shape->relid;
	if (!gen_supported_relation(rel))
		ereport(ERROR, (errcode(ERRCODE_FEATURE_NOT_SUPPORTED),
						errmsg("expected a heap table without inheritance children or row security")));
	if (!same_table(ir->table, shape->relid) || !same_table(ir->schema_table, shape->relid))
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("IR table and schema_version guard must identify the SQL template table")));
	if (strcmp(hash, ir->schema_hash) != 0)
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("schema_version guard mismatch: expected current hash %s", hash)));
	strlcpy(program->schema_hash, hash, sizeof(program->schema_hash));

	for (int i = 0; i < ir->ncols; i++)
	{
		AttrNumber	attno = attribute(shape->relid, ir->cols[i]);
		Oid			type = TupleDescAttr(RelationGetDescr(rel), attno - 1)->atttypid;
		bool		used = attno == shape->value;

		for (int g = 0; g < shape->ngroups; g++)
			used |= attno == shape->groups[g];
		for (int f = 0; f < shape->nfilters; f++)
			used |= attno == shape->filters[f].attno;
		if (!used)
			ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
							errmsg("IR scan column \"%s\" is unused by the SQL template", ir->cols[i])));
		if (column(program, attno) >= 0)
			ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
							errmsg("duplicate scan column \"%s\"", ir->cols[i])));
		if (type != INT2OID && type != INT4OID && type != INT8OID && type != DATEOID)
			ereport(ERROR, (errcode(ERRCODE_DATATYPE_MISMATCH),
							errmsg("IR scan column \"%s\" needs an integer or date type", ir->cols[i])));
		program->cols[program->ncols].attno = attno;
		program->cols[program->ncols++].type = type;
		program->max_attno = Max(program->max_attno, attno);
	}

	if ((registration && ir->nparams != shape->nparams) || ir->nfilters != shape->nfilters)
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("IR parameter and filter counts must match the SQL template")));
	program->nfilters = ir->nfilters;
	for (int i = 0; i < ir->nfilters; i++)
	{
		const GenIRFilter *filter = &ir->filters[i];
		int			col = projected(program, filter->col);
		int			arg;

		for (arg = 0; arg < shape->nfilters; arg++)
			if (!matched[arg] && shape->filters[arg].attno == program->cols[col].attno &&
				shape->filters[arg].cmp == filter->cmp &&
				(!registration || shape->filters[arg].param_slot == filter->param_slot))
				break;
		if (arg == shape->nfilters)
			ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
							errmsg("IR filter %s %s $%d does not match the SQL template",
								   filter->col, gen_cmp_name(filter->cmp), filter->param_slot)));
		matched[arg] = true;
		program->cmps[i] = filter->cmp;
		program->filter_cols[i] = col;
		program->filter_args[i] = arg;
		program->filter_types[i] = shape->filters[arg].param_type;
	}

	if (ir->ngroups != shape->ngroups || (ir->bitpack && ir->npacks != ir->ngroups))
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("IR grouping columns must match the SQL template output")));
	program->ngroups = ir->ngroups;
	for (int i = 0; i < ir->ngroups; i++)
	{
		int			col = projected(program, ir->groups[i]);

		if (program->cols[col].attno != shape->groups[i] ||
			(ir->bitpack && strcmp(ir->pack_cols[i], ir->groups[i]) != 0))
			ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
							errmsg("IR group and BitPack columns must follow the SQL output order")));
		program->groups[i] = col;
		program->cols[col].notnull = true;
		program->bits[i] = ir->bits[i];
		total_bits += ir->bits[i];
	}

	if (ir->bitpack &&
		(total_bits >= 63 || (!ir->hash && (UINT64CONST(1) << total_bits) > (uint64) ir->size)))
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("BitPack total width %d exceeds the capacity of the aggregate", total_bits)));
	program->hash = ir->hash;
	program->size = ir->size;
	program->value = projected(program, ir->value);
	program->sum_type = shape->sum_type;
	if (program->cols[program->value].attno != shape->value ||
		(registration && strcmp(ir->sum_name, shape->sum_name) != 0))
		ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
						errmsg("IR SUM input and output name must match the SQL template")));

	for (int i = 0; i < ir->nranges; i++)
	{
		const GenIRRange *range = &ir->ranges[i];
		GenColumn  *col = &program->cols[projected(program, range->col)];

		if (col->has_range)
			ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
							errmsg("duplicate col_range guard for \"%s\"", range->col)));
		col->has_range = true;
		col->min = range->min;
		col->max = range->max;
	}
	for (int i = 0; i < ir->nnonnull; i++)
		program->cols[projected(program, ir->nonnull[i])].notnull = true;

	/* Every field must fit before it is packed, even if its explicit guard is absent. */
	if (ir->bitpack)
		for (int i = 0; i < program->ngroups; i++)
		{
			GenColumn  *col = &program->cols[program->groups[i]];
			int64		max = (int64) ((UINT64CONST(1) << program->bits[i]) - 1);

			if (col->has_range && (col->min < 0 || col->max > max))
				ereport(ERROR, (errcode(ERRCODE_INVALID_PARAMETER_VALUE),
								errmsg("col_range for \"%s\" does not fit its BitPack width",
									   ir->groups[i])));
			if (!col->has_range)
			{
				col->has_range = true;
				col->min = 0;
				col->max = max;
			}
		}
}

void
gen_verify_candidate(const GenQuery *shape, Relation rel, Jsonb *ir, Jsonb *guards,
					 GenProgram *program, bool registration)
{
	if (shape->fixed)
		gen_fixed_verify(shape, rel, ir, guards, program);
	else
	{
		GenIR		parsed;

		gen_parse_ir(ir, guards, &parsed);
		gen_verify(shape, &parsed, rel, program, registration);
	}
}
