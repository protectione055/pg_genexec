# Execution Engine

The online execution engine lives in `extension/src/vm/` and is invoked through PostgreSQL's `CustomScan` executor callbacks (`extension/src/custom_scan.c`).

## Batched Heap Scanning (`scan.c`)

Standard PostgreSQL execution pulls one tuple at a time through `TupleTableSlot` and `slot_deform_tuple`. `pg_genexec` instead reads tuples in **morsels** (fixed-size batches) directly from PostgreSQL's table scan interface (`table_beginscan` / `table_scan_getnextslot`):

- **MVCC compatibility**: Snapshot visibility and transaction semantics are handled by PostgreSQL's standard scan interface, so `pg_genexec` works over regular heap tables without custom storage formats.
- **Projection pushdown**: Only columns referenced by filters, group keys, or aggregates are extracted into dense columnar arrays for the current morsel.
- **Fixed-point decoding**: For `numeric` columns used in fixed-point pipelines (`fixed.c`), values are decoded once per morsel into scaled 64-bit integers (`int64`), avoiding per-row `Numeric` varlena overhead during arithmetic and aggregation.

## Execution Backends

Each morsel can be processed by one of three execution flavors operating over the same aggregation state:

1. **Bytecode interpreter (`bytecode.c`)**: Executes immediately with zero compilation latency. The first few morsels of a query always start on bytecode so short queries are never penalized by JIT compile time.
2. **Branching LLVM MCJIT kernel (`jit_llvm.c`)**: Compiles the pipeline's filter chain, key packing, and aggregate updates into native machine code using control-flow branches. Performs well when filter selectivity is high (few rows pass early predicates).
3. **Branchless LLVM MCJIT kernel (`jit_llvm.c`)**: Compiles the pipeline using predicated/masked updates instead of data-dependent branches. Performs well when filter selectivity is near 50%, where CPU branch mispredictions dominate.

When `pg_genexec.jit = off`, the engine stays on the bytecode interpreter for all morsels.

## Morsel-Level Adaptive Scheduling (`mab.c`)

Filter selectivity and data skew vary across queries and even across table regions. Rather than statically guessing between branching and branchless code, `pg_genexec` runs a **morsel-level multi-armed bandit (MAB)** (`mab.c`):

- After fast-start bytecode morsels, the scheduler measures per-morsel execution time across candidate flavors.
- Because bytecode, branching JIT, and branchless JIT read and write the **exact same aggregation state buffer**, switching kernels at any morsel boundary is a zero-copy function-pointer swap.
- `EXPLAIN (ANALYZE)` reports how many morsels each flavor executed (`Bytecode Morsels`, `Branching Morsels`, `Branchless Morsels`).

## Aggregation & Specialized Paths

- **Direct-array aggregation (`DirectArrayAgg`)**: For low-cardinality, bounded nonnegative group keys (optionally combined with `BitPack`), aggregates accumulate directly into a fixed-size array with no hashing overhead.
- **Open-addressing hash aggregation (`OpenAddrHashAgg`)**: For higher-cardinality or unbounded group keys, aggregates accumulate into a compact open-addressing hash table.
- **Fixed-point & parallel scalar pipelines (`fixed_vm.c`, `parallel_scalar.c`)**: Support multi-aggregate fixed-point expressions (`SUM`, `COUNT`, `AVG` over arithmetic DAGs such as TPC-H Q1 and Q6), converting scaled `int64`/`int128` accumulators back to exact PostgreSQL `numeric` outputs on emission.
