#ifndef PG_GENEXEC_H
#define PG_GENEXEC_H

#include "access/attnum.h"
#include "nodes/parsenodes.h"
#include "utils/relcache.h"

#define GEN_MAX_FILTERS 8
#define GEN_MAX_GROUPS 8
#define GEN_MAX_COLS (GEN_MAX_FILTERS + GEN_MAX_GROUPS + 1)
#define GEN_MAX_SLOTS (1 << 20)
#define GEN_FIXED_AGGS 12

typedef enum GenCmp
{
	GEN_EQ, GEN_NE, GEN_LT, GEN_LE, GEN_GT, GEN_GE
} GenCmp;

typedef struct GenFilter
{
	AttrNumber attno;
	GenCmp		cmp;
	Oid			param_type;
	int			param_slot;
} GenFilter;

struct GenFixed;
struct GenProgram;

typedef struct GenQuery
{
	Oid			relid;
	struct GenFixed *fixed;
	const char *fixed_names[GEN_FIXED_AGGS];
	int			ngroups;
	AttrNumber	groups[GEN_MAX_GROUPS];
	AttrNumber	value;
	Oid			sum_type;
	const char *sum_name;
	int			nfilters;
	GenFilter	filters[GEN_MAX_FILTERS];
	Node	   *args[GEN_MAX_FILTERS];
	int			nparams;
	Oid			param_types[GEN_MAX_FILTERS];
} GenQuery;

extern bool genexec_enabled;
extern bool genexec_internal;
extern bool genexec_jit;

extern bool gen_simple_select(Query *query);
extern bool gen_query_shape(Query *query, GenQuery *shape);
extern Query *gen_parse_template(const char *sql, GenQuery *shape);
extern char *gen_query_fingerprint(const GenQuery *shape);
extern bool gen_supported_relation(Relation rel);
extern void gen_check_select(Query *query);

#endif
