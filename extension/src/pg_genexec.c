#include "postgres.h"

#include "fmgr.h"
#include "utils/guc.h"

#include "custom_scan.h"
#include "pg_genexec.h"

PG_MODULE_MAGIC;

bool genexec_enabled = true;
bool genexec_internal = false;
bool genexec_jit = true;

void
_PG_init(void)
{
	DefineCustomBoolVariable("pg_genexec.enabled",
							 "Enable registered GenExec plans.",
							 NULL, &genexec_enabled, true,
							 PGC_USERSET, 0, NULL, NULL, NULL);
	DefineCustomBoolVariable("pg_genexec.jit",
							 "Enable LLVM kernels and morsel-level adaptation.",
							 NULL, &genexec_jit, true,
							 PGC_USERSET, 0, NULL, NULL, NULL);
	MarkGUCPrefixReserved("pg_genexec");
	gen_init_custom_scan();
}
