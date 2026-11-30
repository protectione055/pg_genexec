#ifndef GENEXEC_BYTECODE_H
#define GENEXEC_BYTECODE_H

#include "vm.h"

extern int gen_bytecode(const GenProgram *program, const ColBatch *batch,
						const int64 *params, GenAggState *state);
extern int gen_agg_index(const GenProgram *program, const GenAggState *state,
						 const int64 *keys);
extern int gen_hash_update(GenAggState *state, const int64 *keys, int64 value, int flags);

#endif
