#ifndef GENEXEC_VM_H
#define GENEXEC_VM_H

#include "../verifier.h"
#include "access/relscan.h"
#include "common/int128.h"
#include "executor/tuptable.h"
#include "utils/snapshot.h"

#define GEN_BATCH_ROWS 4096
#define GEN_WARMUP_MORSELS 2
#define GEN_JIT_MIN_REMAINING 100000
#define GEN_OCCUPIED 1
#define GEN_HAS_SUM 2
#define GEN_SCRATCH_SLOTS 4
#define GEN_BYTECODE 0
#define GEN_JIT_BRANCHING 1
#define GEN_JIT_BRANCHLESS 2
#define GEN_FLAVORS 3

typedef struct ColBatch
{
	int			nrows;
	int			scanned;
	bool		all_present;
	bool		failed;
	uint32		present[GEN_BATCH_ROWS];
	int64		values[FLEXIBLE_ARRAY_MEMBER][GEN_BATCH_ROWS];
} ColBatch;

typedef struct GenAggState
{
	uint64		size;
	uint8	   *flags;
	INT128	   *sums;
	int64	   *counts;
	int64	   *keys;
	const GenProgram *program;
} GenAggState;

typedef int (*GenExecKernelFn)(const ColBatch *batch, const int64 *params,
							  GenAggState *state);

typedef struct GenRun
{
	GenAggState agg;
	uint64		morsels[GEN_FLAVORS];
	int			nresults;
	int			cursor;
} GenRun;

extern bool gen_run(Relation rel, Snapshot snapshot, const GenProgram *program,
					const int64 *params, bool empty, double rows, bool jit, GenRun *run);
extern bool gen_run_scan(Relation rel, Snapshot snapshot, const GenProgram *program,
						 const int64 *params, bool empty, double rows, bool jit,
						 GenRun *run, ParallelTableScanDesc parallel);
extern bool gen_next_result(const GenProgram *program, GenRun *run,
							Datum *values, bool *nulls);
extern bool gen_match_result(const GenProgram *program, GenRun *run,
							 const Datum *values, const bool *nulls);
extern int64 gen_int_value(Oid type, Datum datum);

#endif
