#include "postgres.h"

#include "access/parallel.h"
#include "access/table.h"
#include "access/tableam.h"
#include "access/xact.h"
#include "miscadmin.h"
#include "optimizer/cost.h"
#include "optimizer/optimizer.h"
#include "utils/rel.h"
#include "utils/snapmgr.h"

#include "parallel_scalar.h"

#if USE_NATIVE_INT128
#define GEN_SCALAR_PROGRAM 1
#define GEN_SCALAR_SCAN 2

typedef struct GenScalarPartial
{
	bool		ok;
	bool		done;
	INT128		sums[GEN_FIXED_AGGS];
	int64		counts[GEN_FIXED_AGGS];
	uint64		morsels[GEN_FLAVORS];
} GenScalarPartial;

typedef struct GenScalarShared
{
	GenProgram	program;
	double		rows_per_process;
	bool		use_jit;
	GenScalarPartial partial[FLEXIBLE_ARRAY_MEMBER];
} GenScalarShared;

extern PGDLLEXPORT void genexec_scalar_worker(dsm_segment *segment, shm_toc *toc);

static void
scan_partial(Relation rel, ParallelTableScanDesc scan, GenScalarShared *shared, int id)
{
	GenScalarPartial *out = &shared->partial[id];
	GenRun		run;

	out->ok = gen_run_scan(rel, NULL, &shared->program, NULL, false,
						  shared->rows_per_process, shared->use_jit, &run, scan);
	if (out->ok)
	{
		int			ncells = shared->program.fixed.ncells;

		memcpy(out->sums, run.agg.sums, ncells * sizeof(out->sums[0]));
		memcpy(out->counts, run.agg.counts, ncells * sizeof(out->counts[0]));
		memcpy(out->morsels, run.morsels, sizeof(out->morsels));
	}
	out->done = true;
}

void
genexec_scalar_worker(dsm_segment *segment, shm_toc *toc)
{
	GenScalarShared *shared = shm_toc_lookup(toc, GEN_SCALAR_PROGRAM, false);
	ParallelTableScanDesc scan = shm_toc_lookup(toc, GEN_SCALAR_SCAN, false);
	Relation	rel = table_open(shared->program.relid, AccessShareLock);

	scan_partial(rel, scan, shared, ParallelWorkerNumber);
	table_close(rel, AccessShareLock);
}

static int
merge_partials(const GenProgram *program, GenScalarShared *shared, int workers,
			   int leader_slot, GenRun *run)
{
	int			ncells = program->fixed.ncells;

	memset(run, 0, sizeof(*run));
	run->agg.size = 1;
	run->agg.program = program;
	run->agg.flags = palloc(sizeof(uint8));
	run->agg.flags[0] = GEN_OCCUPIED;
	run->agg.sums = palloc0_array(INT128, ncells);
	run->agg.counts = palloc0_array(int64, ncells);
	run->nresults = 1;

	for (int i = 0; i < workers + (leader_slot >= 0); i++)
	{
		int			slot = i == workers ? leader_slot : i;
		GenScalarPartial *partial = &shared->partial[slot];

		if (!partial->done || !partial->ok)
			return -1;
		for (int j = 0; j < ncells; j++)
		{
			run->agg.sums[j] += partial->sums[j];
			run->agg.counts[j] += partial->counts[j];
		}
		for (int j = 0; j < GEN_FLAVORS; j++)
			run->morsels[j] += partial->morsels[j];
	}
	return 1;
}

int
gen_parallel_scalar(Relation rel, Snapshot snapshot, const GenProgram *program,
					double rows, bool use_jit, GenRun *run, int *workers)
{
	int			requested = Min(max_parallel_workers_per_gather, max_parallel_workers);
	Size		scan_size;
	Size		shared_size;
	ParallelContext *context;
	volatile int result = 0;

	if (requested <= 0 || rows < 1000000 || !IsMVCCSnapshot(snapshot) ||
		RelationUsesLocalBuffers(rel) || IsParallelWorker())
		return 0;

	scan_size = table_parallelscan_estimate(rel, snapshot);
	shared_size = offsetof(GenScalarShared, partial) +
		(requested + 1) * sizeof(GenScalarPartial);
	EnterParallelMode();
	context = CreateParallelContext("$libdir/pg_genexec", "genexec_scalar_worker", requested);
	PG_TRY();
	{
		shm_toc_estimate_chunk(&context->estimator, scan_size);
		shm_toc_estimate_chunk(&context->estimator, shared_size);
		shm_toc_estimate_keys(&context->estimator, 2);
		InitializeParallelDSM(context);
		if (context->seg)
		{
			GenScalarShared *shared = shm_toc_allocate(context->toc, shared_size);
			ParallelTableScanDesc scan = shm_toc_allocate(context->toc, scan_size);

			memset(shared, 0, shared_size);
			memcpy(&shared->program, program, sizeof(*program));
			shared->rows_per_process = rows / (requested + (parallel_leader_participation ? 1 : 0));
			shared->use_jit = use_jit;
			table_parallelscan_initialize(rel, scan, snapshot);
			shm_toc_insert(context->toc, GEN_SCALAR_PROGRAM, shared);
			shm_toc_insert(context->toc, GEN_SCALAR_SCAN, scan);
			LaunchParallelWorkers(context);
			*workers = context->nworkers_launched;
			if (*workers > 0)
			{
				if (parallel_leader_participation)
					scan_partial(rel, scan, shared, requested);
				WaitForParallelWorkersToFinish(context);
				result = merge_partials(program, shared, *workers,
										parallel_leader_participation ? requested : -1, run);
			}
		}
	}
	PG_FINALLY();
	{
		DestroyParallelContext(context);
		ExitParallelMode();
	}
	PG_END_TRY();
	return result;
}
#else
int
gen_parallel_scalar(Relation rel, Snapshot snapshot, const GenProgram *program,
					double rows, bool use_jit, GenRun *run, int *workers)
{
	return 0;
}
#endif
