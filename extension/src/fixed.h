#ifndef GENEXEC_FIXED_H
#define GENEXEC_FIXED_H

#include "pg_genexec.h"
#include "utils/jsonb.h"

#define GEN_FIXED_EXPRS 32
#define GEN_MAX_OUTPUT (GEN_MAX_GROUPS + GEN_FIXED_AGGS)

typedef enum GenFixedOp
{
	GEN_FIXED_COL, GEN_FIXED_CONST, GEN_FIXED_ADD, GEN_FIXED_SUB, GEN_FIXED_MUL
} GenFixedOp;

typedef enum GenFixedAggOp
{
	GEN_FIXED_SUM, GEN_FIXED_COUNT, GEN_FIXED_AVG
} GenFixedAggOp;

typedef struct GenFixedExpr
{
	GenFixedOp	op;
	int			left;
	int			right;
	int			scale;
	int64		value;
} GenFixedExpr;

typedef struct GenFixedColumn
{
	AttrNumber	attno;
	Oid			type;
	int			scale;
} GenFixedColumn;

typedef struct GenFixedFilter
{
	int			col;
	GenCmp		cmp;
	int64		value;
} GenFixedFilter;

typedef struct GenFixedAgg
{
	GenFixedAggOp op;
	int			input;
	int			cell;
} GenFixedAgg;

typedef struct GenFixed
{
	int			ncols;
	int			nfilters;
	int			ngroups;
	int			nexprs;
	int			naggs;
	int			ncells;
	int			inputs[GEN_FIXED_AGGS];
	GenFixedColumn cols[GEN_MAX_COLS];
	GenFixedFilter filters[GEN_MAX_FILTERS];
	int			groups[2];
	GenFixedExpr exprs[GEN_FIXED_EXPRS];
	GenFixedAgg	aggs[GEN_FIXED_AGGS];
} GenFixed;

extern bool gen_fixed_shape(Query *query, GenQuery *shape);
extern void gen_fixed_export_context(StringInfo json, const GenQuery *shape);
extern void gen_fixed_verify(const GenQuery *shape, Relation rel, Jsonb *ir, Jsonb *guards,
							 struct GenProgram *program);
extern bool gen_fixed_decode(Oid type, const void *varlena, int scale, bool match_scale, int64 *out);
extern const int64 gen_decimal_powers[19];
#endif
