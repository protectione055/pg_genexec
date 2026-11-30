#ifndef GENEXEC_GUARD_H
#define GENEXEC_GUARD_H

#include "verifier.h"

extern bool gen_schema_matches(Relation rel, const GenProgram *program);

static inline bool
gen_value_allowed(const GenColumn *col, int64 value, bool isnull)
{
	if (isnull)
		return !col->notnull;
	return !col->has_range || (value >= col->min && value <= col->max);
}

#endif
