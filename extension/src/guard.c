#include "postgres.h"

#include "common/hashfn.h"
#include "lib/stringinfo.h"
#include "utils/rel.h"

#include "guard.h"

char *
gen_schema_hash(Relation rel)
{
	TupleDesc	desc = RelationGetDescr(rel);
	StringInfoData schema;
	uint64		hash;

	initStringInfo(&schema);
	for (int i = 0; i < desc->natts; i++)
	{
		Form_pg_attribute attr = TupleDescAttr(desc, i);
		const char *name = NameStr(attr->attname);

		appendStringInfo(&schema, "%d/%d:%s/%u/%d/%u/%d/%d/%c/%c;",
						 attr->attnum, (int) strlen(name), name, attr->atttypid,
						 attr->atttypmod, attr->attcollation, attr->attnotnull,
						 attr->attisdropped, attr->attgenerated, attr->attidentity);
	}
	hash = hash_bytes_extended((const unsigned char *) schema.data, schema.len, 0);
	pfree(schema.data);
	return psprintf("%016" INT64_MODIFIER "x", hash);
}

bool
gen_schema_matches(Relation rel, const GenProgram *program)
{
	char	   *hash = gen_schema_hash(rel);
	bool		matches = gen_supported_relation(rel) &&
		strcmp(hash, program->schema_hash) == 0;

	pfree(hash);
	return matches;
}
