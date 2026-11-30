#ifndef GENEXEC_VERIFIER_H
#define GENEXEC_VERIFIER_H

#include "ir.h"
#include "fixed.h"

typedef struct GenColumn
{
	AttrNumber	attno;
	Oid			type;
	bool		notnull;
	bool		has_range;
	int64		min;
	int64		max;
} GenColumn;

typedef struct GenProgram
{
	Oid			relid;
	char		schema_hash[17];
	int			ncols;
	AttrNumber	max_attno;
	GenColumn	cols[GEN_MAX_COLS];
	int			nfilters;
	GenCmp		cmps[GEN_MAX_FILTERS];
	int			filter_cols[GEN_MAX_FILTERS];
	int			filter_args[GEN_MAX_FILTERS];
	Oid			filter_types[GEN_MAX_FILTERS];
	int			ngroups;
	int			groups[GEN_MAX_GROUPS];
	int			bits[GEN_MAX_GROUPS];
	int			size;
	bool		hash;
	int			value;
	Oid			sum_type;
	GenFixed	fixed;
} GenProgram;

extern void gen_verify_candidate(const GenQuery *shape, Relation rel, Jsonb *ir, Jsonb *guards,
								 GenProgram *program, bool registration);
extern char *gen_schema_hash(Relation rel);
extern void gen_verify(const GenQuery *shape, const GenIR *ir, Relation rel,
					   GenProgram *program, bool registration);

#endif
