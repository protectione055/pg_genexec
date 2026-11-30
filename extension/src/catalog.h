#ifndef GENEXEC_CATALOG_H
#define GENEXEC_CATALOG_H

#include "pg_genexec.h"
#include "utils/jsonb.h"

typedef struct GenCandidate
{
	int64		id;
	Jsonb	   *ir;
	Jsonb	   *guards;
} GenCandidate;

extern const char *gen_plans_table(void);
extern bool gen_find_candidate(const char *fingerprint, GenCandidate *candidate);
extern bool gen_plan_enabled(int64 id);
extern void gen_invalidate(int64 id);
extern Jsonb *gen_export_context(Query *query, const GenQuery *shape, const char *sql);

#endif
