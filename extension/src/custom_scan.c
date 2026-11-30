#include "postgres.h"

#include "access/relation.h"
#include "access/xact.h"
#include "catalog/pg_type_d.h"
#include "commands/explain.h"
#include "executor/executor.h"
#include "miscadmin.h"
#include "nodes/extensible.h"
#include "nodes/makefuncs.h"
#include "optimizer/pathnode.h"
#include "optimizer/planner.h"
#include "utils/memutils.h"
#include "utils/rel.h"
#include "utils/resowner.h"
#include "utils/snapmgr.h"

#include "catalog.h"
#include "custom_scan.h"
#include "guard.h"
#include "vm/vm.h"
#include "vm/parallel_scalar.h"

typedef struct GenPlanData
{
	GenProgram	program;
	int64		id;
	double		rows;
} GenPlanData;

typedef struct GenScanState
{
	CustomScanState css;
	GenPlanData	data;
	MemoryContext run_context;
	ExprState  *args[GEN_MAX_FILTERS];
	PlanState  *native;
	GenRun		run;
	bool		started;
	bool		fallback;
	int			workers;
	const char *reason;
	int			output[GEN_MAX_OUTPUT];
} GenScanState;

static planner_hook_type previous_planner;
static create_upper_paths_hook_type previous_upper;
static ExecutorRun_hook_type previous_executor_run;
static int64 *pending_invalidation;
static const GenQuery *current_shape;

static Plan *plan_path(PlannerInfo *root, RelOptInfo *rel, CustomPath *path,
					   List *tlist, List *clauses, List *custom_plans);
static Node *create_state(CustomScan *scan);
static void begin_scan(CustomScanState *node, EState *estate, int eflags);
static TupleTableSlot *exec_scan(CustomScanState *node);
static void end_scan(CustomScanState *node);
static void rescan(CustomScanState *node);
static void explain(CustomScanState *node, List *ancestors, ExplainState *es);

static const CustomPathMethods path_methods = {
	.CustomName = "GenExec",
	.PlanCustomPath = plan_path
};

static const CustomScanMethods scan_methods = {
	.CustomName = "GenExec",
	.CreateCustomScanState = create_state
};

static const CustomExecMethods exec_methods = {
	.CustomName = "GenExec",
	.BeginCustomScan = begin_scan,
	.ExecCustomScan = exec_scan,
	.EndCustomScan = end_scan,
	.ReScanCustomScan = rescan,
	.ExplainCustomScan = explain
};

static PlannedStmt *
plan_query(Query *query, const char *sql, int options, ParamListInfo params)
{
	const GenQuery *saved = current_shape;
	GenQuery	shape;
	PlannedStmt *result;

	current_shape = NULL;
	if (genexec_enabled && !genexec_internal && ActiveSnapshotSet() &&
		!IsParallelWorker() && !IsInParallelMode() && gen_query_shape(query, &shape))
	{
		for (int i = 0; i < shape.nfilters; i++)
			shape.args[i] = copyObject(shape.args[i]);
		current_shape = &shape;
	}
	PG_TRY();
	{
		result = previous_planner ? previous_planner(query, sql, options, params) :
			standard_planner(query, sql, options, params);
	}
	PG_FINALLY();
	{
		current_shape = saved;
	}
	PG_END_TRY();
	return result;
}

static bool
load_program(const GenQuery *shape, GenPlanData *data)
{
	MemoryContext context = CurrentMemoryContext;
	ResourceOwner owner = CurrentResourceOwner;
	volatile bool found = false;

	BeginInternalSubTransaction(NULL);
	PG_TRY();
	{
		GenCandidate candidate;
		Relation	rel = relation_open(shape->relid, NoLock);

		if (gen_supported_relation(rel) &&
			gen_find_candidate(gen_query_fingerprint(shape), &candidate))
		{
			gen_verify_candidate(shape, rel, candidate.ir, candidate.guards,
								 &data->program, false);
			data->id = candidate.id;
			found = true;
		}
		relation_close(rel, NoLock);
		ReleaseCurrentSubTransaction();
	}
	PG_CATCH();
	{
		ErrorData  *error;

		MemoryContextSwitchTo(context);
		error = CopyErrorData();
		FlushErrorState();
		RollbackAndReleaseCurrentSubTransaction();
		MemoryContextSwitchTo(context);
		CurrentResourceOwner = owner;
		if (error->sqlerrcode == ERRCODE_QUERY_CANCELED ||
			error->sqlerrcode == ERRCODE_ADMIN_SHUTDOWN)
			ReThrowError(error);
		elog(DEBUG1, "pg_genexec planner fallback: %s", error->message);
		FreeErrorData(error);
	}
	PG_END_TRY();
	MemoryContextSwitchTo(context);
	CurrentResourceOwner = owner;
	return found;
}

static void
upper_paths(PlannerInfo *root, UpperRelationKind stage, RelOptInfo *input,
			RelOptInfo *output, void *extra)
{
	const GenQuery *shape = current_shape;
	Path	   *native;
	CustomPath *path;
	GenPlanData data = {0};
	bytea	   *blob;
	List	   *args = NIL;
	RelOptInfo *base;

	if (previous_upper)
		previous_upper(root, stage, input, output, extra);
	if (stage != UPPERREL_FINAL || !shape || root->query_level != 1 ||
		genexec_internal || output->pathlist == NIL)
		return;
	set_cheapest(output);
	native = output->cheapest_total_path;
	if (!native || !load_program(shape, &data))
		return;

	base = root->simple_rel_array[1];
	data.rows = base ? base->tuples : 0;
	blob = palloc(VARHDRSZ + sizeof(data));
	SET_VARSIZE(blob, VARHDRSZ + sizeof(data));
	memcpy(VARDATA(blob), &data, sizeof(data));

	for (int i = 0; i < data.program.nfilters; i++)
		args = lappend(args, shape->args[data.program.filter_args[i]]);
	path = makeNode(CustomPath);
	path->path.pathtype = T_CustomScan;
	path->path.parent = output;
	path->path.pathtarget = native->pathtarget;
	path->path.rows = native->rows;
	path->path.startup_cost = native->startup_cost * 0.5;
	path->path.total_cost = native->total_cost * 0.5;
	path->custom_paths = list_make1(native);
	path->custom_private = list_make2(makeConst(BYTEAOID, -1, InvalidOid, -1,
												PointerGetDatum(blob), false, false),
									  args);
	path->methods = &path_methods;
	/*
	 * At UPPERREL_FINAL the native path has passed core path pruning.
	 * Keep it alive as a child of the custom path during plan creation.
	 */
	if (shape->fixed && root->sort_pathkeys)
		output->pathlist = lcons(create_sort_path(root, output, &path->path,
												 root->sort_pathkeys, -1), output->pathlist);
	else
		output->pathlist = lcons(path, output->pathlist);
}

static Plan *
plan_path(PlannerInfo *root, RelOptInfo *rel, CustomPath *path, List *tlist,
		  List *clauses, List *custom_plans)
{
	CustomScan *scan = makeNode(CustomScan);

	scan->scan.plan.targetlist = tlist;
	scan->custom_plans = custom_plans;
	scan->custom_scan_tlist = copyObject(((Plan *) linitial(custom_plans))->targetlist);
	scan->custom_private = list_make1(linitial(path->custom_private));
	scan->custom_exprs = lsecond(path->custom_private);
	scan->methods = &scan_methods;
	return &scan->scan.plan;
}

static Node *
create_state(CustomScan *scan)
{
	GenScanState *state = palloc0(sizeof(*state));
	Const	   *blob = linitial_node(Const, scan->custom_private);

	NodeSetTag(&state->css, T_CustomScanState);
	state->css.methods = &exec_methods;
	memcpy(&state->data, VARDATA_ANY(DatumGetPointer(blob->constvalue)),
		   sizeof(state->data));
	return (Node *) state;
}

static void
begin_scan(CustomScanState *node, EState *estate, int eflags)
{
	GenScanState *state = (GenScanState *) node;
	CustomScan *scan = (CustomScan *) node->ss.ps.plan;
	const GenProgram *program = &state->data.program;
	ListCell   *cell;
	int			i = 0;

	state->native = ExecInitNode((Plan *) linitial(scan->custom_plans), estate, eflags);
	node->custom_ps = list_make1(state->native);
	state->run_context = AllocSetContextCreate(estate->es_query_cxt,
											   "GenExec VM", ALLOCSET_DEFAULT_SIZES);
	foreach(cell, scan->custom_exprs)
		state->args[i++] = ExecInitExpr(lfirst(cell), &node->ss.ps);
	if (program->fixed.naggs)
	{
		int			outputs = program->fixed.ngroups + program->fixed.naggs;

		if (list_length(scan->custom_scan_tlist) != outputs)
			state->reason = "native output shape";
		for (int j = 0; j < outputs; j++)
			state->output[j] = j;
		return;
	}
	i = 0;
	foreach(cell, scan->custom_scan_tlist)
	{
		TargetEntry *entry = lfirst_node(TargetEntry, cell);
		Node	   *expr = (Node *) entry->expr;
		int			index = -1;

		if (IsA(expr, Aggref))
			index = program->ngroups;
		else if (IsA(expr, Var))
		{
			Var		   *var = (Var *) expr;

			for (int g = 0; g < program->ngroups; g++)
				if (var->varattno == program->cols[program->groups[g]].attno)
					index = g;
		}
		if (index < 0 || i > program->ngroups)
			break;
		state->output[i++] = index;
	}
	if (i != program->ngroups + 1 || list_length(scan->custom_scan_tlist) != i)
		state->reason = "native output shape";
}

static void
start_run(GenScanState *state)
{
	ScanState  *ss = &state->css.ss;
	const GenProgram *program = &state->data.program;
	int64		params[GEN_MAX_FILTERS];
	bool		empty = false;
	Relation	rel;
	MemoryContext old;

	state->started = true;
	if (state->reason)
		goto fallback;
	if (!genexec_enabled || !gen_plan_enabled(state->data.id))
	{
		state->reason = "plan disabled";
		goto fallback;
	}

	rel = relation_open(program->relid, NoLock);
	if (!gen_schema_matches(rel, program))
		state->reason = "schema guard";
	else
	{
		int			parallel = 0;

		for (int i = 0; i < program->nfilters; i++)
		{
			bool		isnull;
			Datum		value = ExecEvalExprSwitchContext(state->args[i],
														  ss->ps.ps_ExprContext, &isnull);

			empty |= isnull;
			params[i] = isnull ? 0 : gen_int_value(program->filter_types[i], value);
		}
		old = MemoryContextSwitchTo(state->run_context);
		if (program->fixed.naggs && !program->fixed.ngroups)
			parallel = gen_parallel_scalar(rel, ss->ps.state->es_snapshot, program,
										   state->data.rows, genexec_jit, &state->run,
										   &state->workers);
		if (parallel < 0 ||
			(!parallel && !gen_run(rel, ss->ps.state->es_snapshot, program, params, empty,
								  state->data.rows, genexec_jit, &state->run)))
			state->reason = "data guard or aggregate capacity";
		MemoryContextSwitchTo(old);
	}
	relation_close(rel, NoLock);
	if (!state->reason)
		return;
	/* ExecutorRun may be in parallel mode while it owns a native Gather child. */
	if (pending_invalidation)
		*pending_invalidation = state->data.id;

fallback:
	state->fallback = true;
	MemoryContextReset(state->run_context);
	elog(DEBUG1, "pg_genexec plan " INT64_FORMAT " fallback: %s",
		 state->data.id, state->reason);
}

static TupleTableSlot *
exec_scan(CustomScanState *node)
{
	GenScanState *state = (GenScanState *) node;
	ScanState  *ss = &node->ss;
	TupleTableSlot *slot = ss->ss_ScanTupleSlot;
	ExprContext *expr = ss->ps.ps_ExprContext;
	Datum		values[GEN_MAX_OUTPUT];
	bool		nulls[GEN_MAX_OUTPUT];
	MemoryContext old;

	if (!state->started)
		start_run(state);
	if (state->fallback)
		slot = ExecProcNode(state->native);
	else
	{
		ExecClearTuple(slot);
		ResetExprContext(expr);
		old = MemoryContextSwitchTo(expr->ecxt_per_tuple_memory);
		if (gen_next_result(&state->data.program, &state->run, values, nulls))
		{
			for (int i = 0; i < slot->tts_tupleDescriptor->natts; i++)
			{
				slot->tts_values[i] = values[state->output[i]];
				slot->tts_isnull[i] = nulls[state->output[i]];
			}
			ExecStoreVirtualTuple(slot);
		}
		MemoryContextSwitchTo(old);
	}
	if (TupIsNull(slot) || !ss->ps.ps_ProjInfo)
		return slot;
	expr->ecxt_scantuple = slot;
	return ExecProject(ss->ps.ps_ProjInfo);
}

static void
end_scan(CustomScanState *node)
{
	GenScanState *state = (GenScanState *) node;

	ExecEndNode(state->native);
	MemoryContextDelete(state->run_context);
}

static void
rescan(CustomScanState *node)
{
	GenScanState *state = (GenScanState *) node;

	if (state->fallback)
		ExecReScan(state->native);
	MemoryContextReset(state->run_context);
	memset(&state->run, 0, sizeof(state->run));
	state->started = false;
	state->workers = 0;
	if (state->reason && strcmp(state->reason, "native output shape") != 0)
		state->reason = NULL;
	state->fallback = false;
}

static void
explain(CustomScanState *node, List *ancestors, ExplainState *es)
{
	GenScanState *state = (GenScanState *) node;

	ExplainPropertyInteger("GenExec Plan ID", NULL, state->data.id, es);
	if (es->analyze)
	{
		if (state->data.program.fixed.naggs && !state->data.program.fixed.ngroups)
			ExplainPropertyInteger("GenExec Workers Launched", NULL, state->workers, es);
		ExplainPropertyInteger("Bytecode Morsels", NULL, state->run.morsels[GEN_BYTECODE], es);
		ExplainPropertyInteger("Branching Morsels", NULL, state->run.morsels[GEN_JIT_BRANCHING], es);
		ExplainPropertyInteger("Branchless Morsels", NULL, state->run.morsels[GEN_JIT_BRANCHLESS], es);
		if (state->reason)
			ExplainPropertyText("GenExec Fallback", state->reason, es);
	}
}

static void
run_executor(QueryDesc *query, ScanDirection direction, uint64 count, bool once)
{
	int64		id = 0;
	int64	   *saved = pending_invalidation;

	pending_invalidation = &id;
	PG_TRY();
	{
		if (previous_executor_run)
			previous_executor_run(query, direction, count, once);
		else
			standard_ExecutorRun(query, direction, count, once);
	}
	PG_FINALLY();
	{
		pending_invalidation = saved;
	}
	PG_END_TRY();
	if (id)
		gen_invalidate(id);
}

void
gen_init_custom_scan(void)
{
	RegisterCustomScanMethods(&scan_methods);
	previous_planner = planner_hook;
	planner_hook = plan_query;
	previous_upper = create_upper_paths_hook;
	create_upper_paths_hook = upper_paths;
	previous_executor_run = ExecutorRun_hook;
	ExecutorRun_hook = run_executor;
}
