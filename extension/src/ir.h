#ifndef GENEXEC_IR_H
#define GENEXEC_IR_H

#include "pg_genexec.h"
#include "utils/jsonb.h"

typedef struct GenIRFilter
{
	const char *col;
	GenCmp		cmp;
	int			param_slot;
	const char *in_mask;
	const char *out_mask;
} GenIRFilter;

typedef struct GenIRRange
{
	const char *col;
	int64		min;
	int64		max;
} GenIRRange;

typedef struct GenIR
{
	const char *table;
	int			nparams;
	bool		params[GEN_MAX_FILTERS];
	int			ncols;
	const char *cols[GEN_MAX_COLS];
	int			nfilters;
	GenIRFilter filters[GEN_MAX_FILTERS];
	bool		bitpack;
	const char *pack_cols[GEN_MAX_GROUPS];
	int			bits[GEN_MAX_GROUPS];
	int			npacks;
	bool		hash;
	int			size;
	const char *value;
	int			ngroups;
	const char *groups[GEN_MAX_GROUPS];
	const char *sum_name;
	const char *schema_hash;
	const char *schema_table;
	int			nranges;
	GenIRRange	ranges[GEN_MAX_COLS];
	int			nnonnull;
	const char *nonnull[GEN_MAX_COLS];
} GenIR;

extern void gen_parse_ir(Jsonb *ir, Jsonb *guards, GenIR *result);
extern const char *gen_cmp_name(GenCmp cmp);

#endif
