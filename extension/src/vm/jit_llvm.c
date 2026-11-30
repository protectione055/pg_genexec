#include "postgres.h"

#include <llvm-c/Analysis.h>
#include <llvm-c/Core.h>
#include <llvm-c/ExecutionEngine.h>
#include <llvm-c/Target.h>

#include "utils/memutils.h"

#include "bytecode.h"
#include "jit_llvm.h"

#if USE_NATIVE_INT128

typedef struct GenJit
{
	MemoryContextCallback cleanup;
	LLVMContextRef context;
	LLVMExecutionEngineRef engine;
} GenJit;

typedef struct KernelIR
{
	LLVMContextRef context;
	LLVMModuleRef module;
	LLVMBuilderRef builder;
	LLVMTypeRef i1;
	LLVMTypeRef i8;
	LLVMTypeRef i32;
	LLVMTypeRef i64;
	LLVMTypeRef i128;
	LLVMTypeRef ptr;
} KernelIR;

static LLVMValueRef
integer(LLVMTypeRef type, uint64 value)
{
	return LLVMConstInt(type, value, false);
}

static LLVMValueRef
offset(KernelIR *ir, LLVMValueRef base, size_t bytes)
{
	LLVMValueRef index = integer(ir->i64, bytes);

	return LLVMBuildGEP2(ir->builder, ir->i8, base, &index, 1, "");
}

static LLVMValueRef
element(KernelIR *ir, LLVMTypeRef type, LLVMValueRef base, LLVMValueRef index)
{
	return LLVMBuildGEP2(ir->builder, type, base, &index, 1, "");
}

static LLVMValueRef
load(KernelIR *ir, LLVMTypeRef type, LLVMValueRef ptr)
{
	return LLVMBuildLoad2(ir->builder, type, ptr, "");
}

static LLVMValueRef
has_col(KernelIR *ir, LLVMValueRef mask, int col)
{
	LLVMValueRef bit = LLVMBuildAnd(ir->builder, mask, integer(ir->i32, 1U << col), "");

	return LLVMBuildICmp(ir->builder, LLVMIntNE, bit, integer(ir->i32, 0), "");
}

static void
hash_update(KernelIR *ir, const GenProgram *program, LLVMValueRef agg,
			LLVMValueRef keys, LLVMValueRef *cols, LLVMValueRef selected,
			LLVMValueRef has_value, LLVMBasicBlockRef next, LLVMBasicBlockRef fail)
{
	LLVMTypeRef types[] = {ir->ptr, ir->ptr, ir->i64, ir->i32};
	LLVMTypeRef signature = LLVMFunctionType(ir->i32, types, lengthof(types), false);
	LLVMValueRef address = LLVMConstIntToPtr(integer(ir->i64, (uintptr_t) gen_hash_update),
											 ir->ptr);
	LLVMValueRef present = LLVMBuildSelect(ir->builder, selected,
										   integer(ir->i32, GEN_OCCUPIED),
										   integer(ir->i32, 0), "");
	LLVMValueRef summed = LLVMBuildSelect(ir->builder, has_value,
										  integer(ir->i32, GEN_HAS_SUM),
										  integer(ir->i32, 0), "");
	LLVMValueRef args[] = {
		agg, keys, cols[program->value], LLVMBuildOr(ir->builder, present, summed, "")
	};
	LLVMValueRef status;

	for (int i = 0; i < program->ngroups; i++)
		LLVMBuildStore(ir->builder, cols[program->groups[i]],
					   element(ir, ir->i64, keys, integer(ir->i64, i)));
	status = LLVMBuildCall2(ir->builder, signature, address, args, lengthof(args), "");
	LLVMBuildCondBr(ir->builder, LLVMBuildICmp(ir->builder, LLVMIntEQ, status,
											  integer(ir->i32, 0), ""), next, fail);
}

static void
build_kernel(KernelIR *ir, const GenProgram *program, const char *name,
			 bool branching, bool all_present)
{
	static const LLVMIntPredicate cmps[] = {
		LLVMIntEQ, LLVMIntNE, LLVMIntSLT, LLVMIntSLE, LLVMIntSGT, LLVMIntSGE
	};
	LLVMTypeRef types[] = {ir->ptr, ir->ptr, ir->ptr};
	LLVMValueRef fn = LLVMAddFunction(ir->module, name,
									  LLVMFunctionType(ir->i32, types, lengthof(types), false));
	LLVMValueRef batch = LLVMGetParam(fn, 0);
	LLVMValueRef params = LLVMGetParam(fn, 1);
	LLVMValueRef agg = LLVMGetParam(fn, 2);
	LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(ir->context, fn, "entry");
	LLVMBasicBlockRef loop = LLVMAppendBasicBlockInContext(ir->context, fn, "loop");
	LLVMBasicBlockRef test = LLVMAppendBasicBlockInContext(ir->context, fn, "filter");
	LLVMBasicBlockRef index_block = LLVMAppendBasicBlockInContext(ir->context, fn, "index");
	LLVMBasicBlockRef accumulate = program->hash ? NULL :
		LLVMAppendBasicBlockInContext(ir->context, fn, "accumulate");
	LLVMBasicBlockRef next = LLVMAppendBasicBlockInContext(ir->context, fn, "next");
	LLVMBasicBlockRef done = LLVMAppendBasicBlockInContext(ir->context, fn, "done");
	LLVMBasicBlockRef fail = LLVMAppendBasicBlockInContext(ir->context, fn, "guard_failed");
	LLVMValueRef cols[GEN_MAX_COLS];
	LLVMValueRef args[GEN_MAX_FILTERS];
	LLVMValueRef nrows;
	LLVMValueRef keys = NULL;
	LLVMValueRef sum_base;
	LLVMValueRef flag_base;
	LLVMValueRef size;
	LLVMValueRef row;
	LLVMValueRef present;
	LLVMValueRef valid = integer(ir->i1, 1);
	LLVMValueRef selected = integer(ir->i1, 1);
	LLVMValueRef index = integer(ir->i64, 0);
	LLVMValueRef sum_address;
	LLVMValueRef flag_address;
	LLVMValueRef value;
	LLVMValueRef old_sum;
	LLVMValueRef new_sum;
	LLVMValueRef new_flags;
	LLVMValueRef has_value;
	LLVMValueRef incremented;
	LLVMValueRef store;

	LLVMPositionBuilderAtEnd(ir->builder, entry);
	nrows = LLVMBuildZExt(ir->builder, load(ir, ir->i32,
										   offset(ir, batch, offsetof(ColBatch, nrows))),
						 ir->i64, "");
	if (program->hash)
		keys = LLVMBuildArrayAlloca(ir->builder, ir->i64,
									integer(ir->i32, program->ngroups), "keys");
	sum_base = load(ir, ir->ptr, offset(ir, agg, offsetof(GenAggState, sums)));
	flag_base = load(ir, ir->ptr, offset(ir, agg, offsetof(GenAggState, flags)));
	size = load(ir, ir->i64, offset(ir, agg, offsetof(GenAggState, size)));
	for (int i = 0; i < program->nfilters; i++)
		args[i] = load(ir, ir->i64, offset(ir, params, i * sizeof(int64)));
	LLVMBuildCondBr(ir->builder, LLVMBuildICmp(ir->builder, LLVMIntNE, nrows,
											  integer(ir->i64, 0), ""), loop, done);

	LLVMPositionBuilderAtEnd(ir->builder, loop);
	row = LLVMBuildPhi(ir->builder, ir->i64, "row");
	present = load(ir, ir->i32, element(ir, ir->i32,
									   offset(ir, batch, offsetof(ColBatch, present)), row));
	for (int i = 0; i < program->ncols; i++)
	{
		const GenColumn *col = &program->cols[i];
		LLVMValueRef nonnull;
		LLVMValueRef check = integer(ir->i1, 1);

		cols[i] = load(ir, ir->i64, element(ir, ir->i64, offset(ir, batch,
					offsetof(ColBatch, values) + i * sizeof(((ColBatch *) 0)->values[0])), row));
		if (!col->notnull && !col->has_range)
			continue;
		nonnull = all_present ? integer(ir->i1, 1) : has_col(ir, present, i);
		if (col->has_range)
		{
			LLVMValueRef lo;
			LLVMValueRef hi;

			/* One unsigned comparison covers both ends of the interval. */
			lo = LLVMBuildSub(ir->builder, cols[i], integer(ir->i64, col->min), "");
			hi = integer(ir->i64, (uint64) col->max - (uint64) col->min);
			check = LLVMBuildICmp(ir->builder, LLVMIntULE, lo, hi, "");
		}
		check = col->notnull ? LLVMBuildAnd(ir->builder, nonnull, check, "") :
			LLVMBuildOr(ir->builder, LLVMBuildNot(ir->builder, nonnull, ""), check, "");
		valid = LLVMBuildAnd(ir->builder, valid, check, "");
	}
	LLVMBuildCondBr(ir->builder, valid, test, fail);

	LLVMPositionBuilderAtEnd(ir->builder, test);
	for (int i = 0; i < program->nfilters; i++)
	{
		int			col = program->filter_cols[i];
		LLVMValueRef match = LLVMBuildICmp(ir->builder, cmps[program->cmps[i]],
										   cols[col], args[i], "");

		if (!all_present)
			match = LLVMBuildAnd(ir->builder, match, has_col(ir, present, col), "");
		if (branching)
		{
			LLVMBasicBlockRef pass = LLVMAppendBasicBlockInContext(ir->context, fn, "pass");

			LLVMBuildCondBr(ir->builder, match, pass, next);
			LLVMPositionBuilderAtEnd(ir->builder, pass);
		}
		else
			selected = LLVMBuildAnd(ir->builder, selected, match, "");
	}
	LLVMBuildBr(ir->builder, index_block);

	LLVMPositionBuilderAtEnd(ir->builder, index_block);
	has_value = all_present ? selected :
		LLVMBuildAnd(ir->builder, selected, has_col(ir, present, program->value), "");
	if (program->hash)
		hash_update(ir, program, agg, keys, cols, selected, has_value, next, fail);
	else
	{
		for (int i = 0; i < program->ngroups; i++)
		{
			index = LLVMBuildShl(ir->builder, index, integer(ir->i64, program->bits[i]), "");
			index = LLVMBuildOr(ir->builder, index, cols[program->groups[i]], "");
		}
		LLVMBuildCondBr(ir->builder, LLVMBuildICmp(ir->builder, LLVMIntULT, index, size, ""),
						accumulate, fail);

		LLVMPositionBuilderAtEnd(ir->builder, accumulate);
		if (!branching && all_present)
		{
			/* Keep filtered rows in scratch slots beyond the emitted key space. */
			LLVMValueRef lane = LLVMBuildAnd(ir->builder, row,
											 integer(ir->i64, GEN_SCRATCH_SLOTS - 1), "");
			LLVMValueRef scratch = LLVMBuildAdd(ir->builder, size, lane, "");

			index = LLVMBuildSelect(ir->builder, selected, index, scratch, "");
		}
		sum_address = element(ir, ir->i128, sum_base, index);
		flag_address = element(ir, ir->i8, flag_base, index);
		value = all_present ? cols[program->value] :
			LLVMBuildSelect(ir->builder, has_value, cols[program->value],
							integer(ir->i64, 0), "");
		old_sum = load(ir, ir->i128, sum_address);
		LLVMSetAlignment(old_sum, MAXIMUM_ALIGNOF);
		new_sum = LLVMBuildAdd(ir->builder, old_sum, LLVMBuildSExt(ir->builder, value, ir->i128, ""), "");
		store = LLVMBuildStore(ir->builder, new_sum, sum_address);
		LLVMSetAlignment(store, MAXIMUM_ALIGNOF);
		if (all_present)
			new_flags = integer(ir->i8, GEN_OCCUPIED | GEN_HAS_SUM);
		else
		{
			new_flags = LLVMBuildSelect(ir->builder, selected, integer(ir->i8, GEN_OCCUPIED),
										integer(ir->i8, 0), "");
			new_flags = LLVMBuildOr(ir->builder, new_flags, LLVMBuildSelect(ir->builder, has_value,
									   integer(ir->i8, GEN_HAS_SUM), integer(ir->i8, 0), ""), "");
			new_flags = LLVMBuildOr(ir->builder, new_flags, load(ir, ir->i8, flag_address), "");
		}
		LLVMBuildStore(ir->builder, new_flags, flag_address);
		LLVMBuildBr(ir->builder, next);
	}

	LLVMPositionBuilderAtEnd(ir->builder, next);
	incremented = LLVMBuildAdd(ir->builder, row, integer(ir->i64, 1), "");
	LLVMBuildCondBr(ir->builder, LLVMBuildICmp(ir->builder, LLVMIntULT, incremented, nrows, ""),
					loop, done);
	{
		LLVMValueRef incoming[] = {integer(ir->i64, 0), incremented};
		LLVMBasicBlockRef blocks[] = {entry, next};

		LLVMAddIncoming(row, incoming, blocks, lengthof(incoming));
	}
	LLVMPositionBuilderAtEnd(ir->builder, fail);
	LLVMBuildRet(ir->builder, integer(ir->i32, (uint64) -1));
	LLVMPositionBuilderAtEnd(ir->builder, done);
	LLVMBuildRet(ir->builder, integer(ir->i32, 0));
}

static void
build_fixed_kernel(KernelIR *ir, const GenProgram *program, const char *name,
				   bool branching, bool all_present)
{
	static const LLVMIntPredicate cmps[] = {
		LLVMIntEQ, LLVMIntNE, LLVMIntSLT, LLVMIntSLE, LLVMIntSGT, LLVMIntSGE
	};
	const GenFixed *fixed = &program->fixed;
	LLVMTypeRef types[] = {ir->ptr, ir->ptr, ir->ptr};
	LLVMValueRef fn = LLVMAddFunction(ir->module, name,
									  LLVMFunctionType(ir->i32, types, lengthof(types), false));
	LLVMValueRef batch = LLVMGetParam(fn, 0);
	LLVMValueRef state = LLVMGetParam(fn, 2);
	LLVMBasicBlockRef entry = LLVMAppendBasicBlockInContext(ir->context, fn, "entry");
	LLVMBasicBlockRef loop = LLVMAppendBasicBlockInContext(ir->context, fn, "loop");
	LLVMBasicBlockRef update = LLVMAppendBasicBlockInContext(ir->context, fn, "update");
	LLVMBasicBlockRef next = LLVMAppendBasicBlockInContext(ir->context, fn, "next");
	LLVMBasicBlockRef done = LLVMAppendBasicBlockInContext(ir->context, fn, "done");
	LLVMBasicBlockRef fail = LLVMAppendBasicBlockInContext(ir->context, fn, "overflow");
	LLVMValueRef cols[GEN_MAX_COLS];
	LLVMValueRef present[GEN_MAX_COLS];
	LLVMValueRef exprs[GEN_FIXED_EXPRS];
	LLVMValueRef available[GEN_FIXED_EXPRS];
	LLVMValueRef one = integer(ir->i1, 1);
	LLVMValueRef zero = integer(ir->i64, 0);
	LLVMValueRef selected = one;
	LLVMValueRef valid = one;
	LLVMValueRef key = zero;
	LLVMValueRef nrows;
	LLVMValueRef sums;
	LLVMValueRef counts;
	LLVMValueRef flags;
	LLVMValueRef size;
	LLVMValueRef row;
	LLVMValueRef mask;
	LLVMValueRef incremented;

	LLVMPositionBuilderAtEnd(ir->builder, entry);
	nrows = LLVMBuildZExt(ir->builder, load(ir, ir->i32,
										   offset(ir, batch, offsetof(ColBatch, nrows))), ir->i64, "");
	sums = load(ir, ir->ptr, offset(ir, state, offsetof(GenAggState, sums)));
	counts = load(ir, ir->ptr, offset(ir, state, offsetof(GenAggState, counts)));
	flags = load(ir, ir->ptr, offset(ir, state, offsetof(GenAggState, flags)));
	size = load(ir, ir->i64, offset(ir, state, offsetof(GenAggState, size)));
	LLVMBuildCondBr(ir->builder, LLVMBuildICmp(ir->builder, LLVMIntNE, nrows, zero, ""), loop, done);

	LLVMPositionBuilderAtEnd(ir->builder, loop);
	row = LLVMBuildPhi(ir->builder, ir->i64, "row");
	mask = all_present ? NULL :
		load(ir, ir->i32, element(ir, ir->i32, offset(ir, batch, offsetof(ColBatch, present)), row));
	for (int i = 0; i < fixed->ncols; i++)
	{
		cols[i] = load(ir, ir->i64, element(ir, ir->i64, offset(ir, batch,
					offsetof(ColBatch, values) + i * sizeof(((ColBatch *) 0)->values[0])), row));
		present[i] = all_present ? one : has_col(ir, mask, i);
	}
	for (int i = 0; i < fixed->nfilters; i++)
	{
		const GenFixedFilter *f = &fixed->filters[i];
		LLVMValueRef match = LLVMBuildICmp(ir->builder, cmps[f->cmp], cols[f->col],
										  integer(ir->i64, f->value), "");

		match = LLVMBuildAnd(ir->builder, match, present[f->col], "");
		if (branching)
		{
			LLVMBasicBlockRef pass = LLVMAppendBasicBlockInContext(ir->context, fn, "pass");

			LLVMBuildCondBr(ir->builder, match, pass, next);
			LLVMPositionBuilderAtEnd(ir->builder, pass);
		}
		else
			selected = LLVMBuildAnd(ir->builder, selected, match, "");
	}

	for (int i = 0; i < fixed->ngroups; i++)
	{
		int			col = fixed->groups[i];

		key = LLVMBuildOr(ir->builder, LLVMBuildShl(ir->builder, key, integer(ir->i64, 8), ""),
						  cols[col], "");
		valid = LLVMBuildAnd(ir->builder, valid, present[col], "");
		valid = LLVMBuildAnd(ir->builder, valid, LLVMBuildICmp(ir->builder, LLVMIntULE,
															  cols[col], integer(ir->i64, 255), ""), "");
	}

	for (int i = 0; i < fixed->nexprs; i++)
	{
		const GenFixedExpr *expr = &fixed->exprs[i];

		if (expr->op == GEN_FIXED_COL)
		{
			exprs[i] = cols[expr->left];
			available[i] = present[expr->left];
		}
		else if (expr->op == GEN_FIXED_CONST)
		{
			exprs[i] = integer(ir->i64, expr->value);
			available[i] = one;
		}
		else
		{
			LLVMValueRef a = LLVMBuildSExt(ir->builder, exprs[expr->left], ir->i128, "");
			LLVMValueRef b = LLVMBuildSExt(ir->builder, exprs[expr->right], ir->i128, "");
			LLVMValueRef wide;
			LLVMValueRef roundtrip;
			LLVMValueRef fits;

			available[i] = LLVMBuildAnd(ir->builder, available[expr->left], available[expr->right], "");
			if (expr->op == GEN_FIXED_MUL)
				wide = LLVMBuildMul(ir->builder, a, b, "");
			else
			{
				int			left_scale = expr->scale - fixed->exprs[expr->left].scale;
				int			right_scale = expr->scale - fixed->exprs[expr->right].scale;

				a = LLVMBuildMul(ir->builder, a, integer(ir->i128, gen_decimal_powers[left_scale]), "");
				b = LLVMBuildMul(ir->builder, b, integer(ir->i128, gen_decimal_powers[right_scale]), "");
				wide = expr->op == GEN_FIXED_ADD ? LLVMBuildAdd(ir->builder, a, b, "") :
					LLVMBuildSub(ir->builder, a, b, "");
			}
			exprs[i] = LLVMBuildTrunc(ir->builder, wide, ir->i64, "");
			roundtrip = LLVMBuildSExt(ir->builder, exprs[i], ir->i128, "");
			fits = LLVMBuildICmp(ir->builder, LLVMIntEQ, wide, roundtrip, "");
			valid = LLVMBuildAnd(ir->builder, valid,
								 LLVMBuildOr(ir->builder, fits,
											 LLVMBuildNot(ir->builder, available[i], ""), ""), "");
		}
	}
	if (!branching)
	{
		valid = LLVMBuildOr(ir->builder, valid, LLVMBuildNot(ir->builder, selected, ""), "");
		key = LLVMBuildSelect(ir->builder, selected, key, zero, "");
	}
	valid = LLVMBuildAnd(ir->builder, valid, LLVMBuildICmp(ir->builder, LLVMIntULT, key, size, ""), "");
	LLVMBuildCondBr(ir->builder, valid, update, fail);

	LLVMPositionBuilderAtEnd(ir->builder, update);
	{
		LLVMValueRef flag = element(ir, ir->i8, flags, key);
		LLVMValueRef mark = LLVMBuildZExt(ir->builder, selected, ir->i8, "");
		LLVMValueRef base = LLVMBuildMul(ir->builder, key, integer(ir->i64, fixed->ncells), "");

		LLVMBuildStore(ir->builder, LLVMBuildOr(ir->builder, load(ir, ir->i8, flag), mark, ""), flag);
		for (int i = 0; i < fixed->ncells; i++)
		{
			int			input = fixed->inputs[i];
			LLVMValueRef index = LLVMBuildAdd(ir->builder, base, integer(ir->i64, i), "");
			LLVMValueRef counter = element(ir, ir->i64, counts, index);
			LLVMValueRef hit = input < 0 ? selected :
				LLVMBuildAnd(ir->builder, selected, available[input], "");
			LLVMValueRef increment = LLVMBuildZExt(ir->builder, hit, ir->i64, "");

			LLVMBuildStore(ir->builder,
						   LLVMBuildAdd(ir->builder, load(ir, ir->i64, counter), increment, ""), counter);
			if (input >= 0)
			{
				LLVMValueRef sum = element(ir, ir->i128, sums, index);
				LLVMValueRef old = load(ir, ir->i128, sum);
				LLVMValueRef value = LLVMBuildSelect(ir->builder, hit, exprs[input], zero, "");
				LLVMValueRef total = LLVMBuildAdd(ir->builder, old,
												 LLVMBuildSExt(ir->builder, value, ir->i128, ""), "");

				LLVMSetAlignment(old, MAXIMUM_ALIGNOF);
				LLVMSetAlignment(LLVMBuildStore(ir->builder, total, sum), MAXIMUM_ALIGNOF);
			}
		}
	}
	LLVMBuildBr(ir->builder, next);

	LLVMPositionBuilderAtEnd(ir->builder, next);
	incremented = LLVMBuildAdd(ir->builder, row, integer(ir->i64, 1), "");
	LLVMBuildCondBr(ir->builder, LLVMBuildICmp(ir->builder, LLVMIntULT, incremented, nrows, ""),
					loop, done);
	{
		LLVMValueRef incoming[] = {zero, incremented};
		LLVMBasicBlockRef blocks[] = {entry, next};

		LLVMAddIncoming(row, incoming, blocks, lengthof(incoming));
	}
	LLVMPositionBuilderAtEnd(ir->builder, fail);
	LLVMBuildRet(ir->builder, integer(ir->i32, (uint64) -1));
	LLVMPositionBuilderAtEnd(ir->builder, done);
	LLVMBuildRet(ir->builder, integer(ir->i32, 0));
}

static void
cleanup_jit(void *arg)
{
	GenJit	   *jit = arg;

	if (jit->engine)
		LLVMDisposeExecutionEngine(jit->engine);
	if (jit->context)
		LLVMContextDispose(jit->context);
	jit->engine = NULL;
	jit->context = NULL;
}

static bool
compile_kernels(const GenProgram *program, GenExecKernelFn kernels[2][GEN_FLAVORS])
{
	static bool initialized = false;
	static bool available = false;
	GenJit	   *jit;
	KernelIR	ir;
	char	   *message = NULL;
	struct LLVMMCJITCompilerOptions options;
	static const char *const names[2][GEN_FLAVORS] = {
		{NULL, "genexec_branching", "genexec_branchless"},
		{NULL, "genexec_branching_full", "genexec_branchless_full"}
	};

	if (!initialized)
	{
		LLVMLinkInMCJIT();
		available = LLVMInitializeNativeTarget() == 0 && LLVMInitializeNativeAsmPrinter() == 0;
		initialized = true;
	}
	if (!available)
		return false;

	jit = palloc0(sizeof(*jit));
	jit->cleanup.func = cleanup_jit;
	jit->cleanup.arg = jit;
	MemoryContextRegisterResetCallback(CurrentMemoryContext, &jit->cleanup);
	ir.context = jit->context = LLVMContextCreate();
	ir.module = LLVMModuleCreateWithNameInContext("pg_genexec", ir.context);
	ir.builder = LLVMCreateBuilderInContext(ir.context);
	ir.i1 = LLVMInt1TypeInContext(ir.context);
	ir.i8 = LLVMInt8TypeInContext(ir.context);
	ir.i32 = LLVMInt32TypeInContext(ir.context);
	ir.i64 = LLVMInt64TypeInContext(ir.context);
	ir.i128 = LLVMInt128TypeInContext(ir.context);
	ir.ptr = LLVMPointerType(ir.i8, 0);
	for (int present = 0; present < 2; present++)
		for (int flavor = GEN_JIT_BRANCHING; flavor < GEN_FLAVORS; flavor++)
		{
			if (program->fixed.naggs)
				build_fixed_kernel(&ir, program, names[present][flavor],
								   flavor == GEN_JIT_BRANCHING, present);
			else
				build_kernel(&ir, program, names[present][flavor],
							 flavor == GEN_JIT_BRANCHING, present);
		}
	LLVMDisposeBuilder(ir.builder);
	if (LLVMVerifyModule(ir.module, LLVMReturnStatusAction, &message) != 0)
	{
		LLVMDisposeModule(ir.module);
		LLVMDisposeMessage(message);
		cleanup_jit(jit);
		elog(DEBUG1, "pg_genexec LLVM kernel verification failed");
		return false;
	}
	LLVMDisposeMessage(message);
	message = NULL;
	LLVMInitializeMCJITCompilerOptions(&options, sizeof(options));
	options.OptLevel = 2;
	if (LLVMCreateMCJITCompilerForModule(&jit->engine, ir.module, &options, sizeof(options),
										 &message) != 0)
	{
		LLVMDisposeMessage(message);
		cleanup_jit(jit);
		elog(DEBUG1, "pg_genexec could not initialize MCJIT");
		return false;
	}
	for (int present = 0; present < 2; present++)
		for (int flavor = GEN_JIT_BRANCHING; flavor < GEN_FLAVORS; flavor++)
		{
			uint64		address = LLVMGetFunctionAddress(jit->engine, names[present][flavor]);

			if (!address)
			{
				cleanup_jit(jit);
				return false;
			}
			kernels[present][flavor] = (GenExecKernelFn) (uintptr_t) address;
		}
	return true;
}

/* Keep one specialized program per backend and bound the executable memory. */
bool
gen_jit_kernels(const GenProgram *program, GenExecKernelFn kernels[2][GEN_FLAVORS])
{
	static MemoryContext cache_context;
	static GenProgram cached_program;
	static GenExecKernelFn cached_kernels[2][GEN_FLAVORS];
	static bool ready;
	GenProgram	key = *program;
	MemoryContext old;

	memset(key.filter_args, 0, sizeof(key.filter_args));
	memset(key.filter_types, 0, sizeof(key.filter_types));
	if (!cache_context)
		cache_context = AllocSetContextCreate(TopMemoryContext, "GenExec LLVM cache",
											  ALLOCSET_SMALL_SIZES);
	if (!ready || memcmp(&cached_program, &key, sizeof(key)) != 0)
	{
		ready = false;
		MemoryContextReset(cache_context);
		old = MemoryContextSwitchTo(cache_context);
		ready = compile_kernels(program, cached_kernels);
		MemoryContextSwitchTo(old);
		if (ready)
			memcpy(&cached_program, &key, sizeof(key));
	}
	if (ready)
		memcpy(kernels, cached_kernels, sizeof(cached_kernels));
	return ready;
}

#else
bool
gen_jit_kernels(const GenProgram *program, GenExecKernelFn kernels[2][GEN_FLAVORS])
{
	return false;
}
#endif
