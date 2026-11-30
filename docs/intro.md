# Introduction to pg_genexec

`pg_genexec` is a **PostgreSQL 16/17 execution extension** that accelerates single-table scan, filter, and scalar/grouped aggregate queries through PostgreSQL's `CustomScan` interface.

Instead of replacing PostgreSQL's storage engine or moving data to an external analytical system, `pg_genexec` runs directly over standard PostgreSQL heap tables. Candidate execution pipelines are authored or synthesized offline in a constrained micro-operator IR, verified inside PostgreSQL against the native executor, and executed on demand by an adaptive morsel-driven VM with LLVM MCJIT kernels.

## Example

After installing the extension and registering a verified plan for a query template, PostgreSQL automatically routes matching queries through `Custom Scan (GenExec)`:

```sql
-- Enable the extension
CREATE EXTENSION pg_genexec;

-- Enable a verified plan from pg_genexec_plans
SELECT genexec_enable(1);

-- Matching queries execute through Custom Scan (GenExec)
EXPLAIN (ANALYZE)
SELECT
    l_returnflag,
    l_linestatus,
    SUM(l_quantity) AS sum_qty,
    COUNT(*) AS count_order
FROM lineitem
WHERE l_shipdate <= date '1998-12-01' - interval '90' day
GROUP BY l_returnflag, l_linestatus
ORDER BY l_returnflag, l_linestatus;
```

```text
Sort  (actual rows=4 loops=1)
  Sort Key: l_returnflag, l_linestatus
  ->  Custom Scan (GenExec)  (actual rows=4 loops=1)
        GenExec Plan ID: 18
        Bytecode Morsels: 45
        Branching Morsels: 595
        Branchless Morsels: 826
```

## Core Principles

1. **Non-intrusive integration**: Works with unmodified PostgreSQL 16 and 17 binaries and standard heap tables, preserving MVCC, transactions, and existing SQL tooling.
2. **Verification before activation**: Every plan passes static IR validation and exact sample result diff-testing against PostgreSQL's native executor before being stored, and remains disabled until explicitly enabled with `genexec_enable()`.
3. **Safe native fallback**: Queries that do not match an enabled plan, encounter DDL changes, or observe out-of-range values at runtime fall back seamlessly to PostgreSQL's native execution plan.

## Where to Go Next

- [Getting Started](usage/getting-started.md) — Install the extension and CLI, then register and run your first accelerated query.
- [Configuration & SQL Reference](usage/configuration.md) — GUC parameters, SQL functions, catalog table, and `EXPLAIN` output.
- [Architecture Overview](architecture/overview.md) — How planner hooks, verification, guards, and the morsel-driven VM fit together.
- [Local Builds](contributing/local-builds.md) — Build from source and run the TPC-H benchmark suite.
