EXTENSION = pg_genexec
MODULE_big = pg_genexec
DATA = pg_genexec--0.1.sql
OBJS = src/pg_genexec.o src/query.o src/catalog.o src/ir.o src/guard.o src/verifier.o src/sql_api.o \
       src/fixed.o src/custom_scan.o src/vm/vm.o src/vm/fixed_vm.o src/vm/parallel_scalar.o src/vm/scan.o src/vm/bytecode.o src/vm/mab.o src/vm/jit_llvm.o

PG_CFLAGS += -std=gnu11 -Wall -Wextra -Werror -Wno-unused-parameter

LLVM_CONFIG ?= llvm-config
GENEXEC_LLVM_CPPFLAGS := $(shell $(LLVM_CONFIG) --cppflags)
GENEXEC_LLVM_LDFLAGS := $(shell $(LLVM_CONFIG) --ldflags --link-shared --libs core executionengine mcjit native)
PG_CPPFLAGS += $(GENEXEC_LLVM_CPPFLAGS)
SHLIB_LINK += $(GENEXEC_LLVM_LDFLAGS)

PG_CONFIG ?= pg_config
PGXS := $(shell $(PG_CONFIG) --pgxs)
include $(PGXS)
