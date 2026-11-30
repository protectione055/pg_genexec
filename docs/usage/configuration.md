# Configuration and SQL Reference

This page documents `pg_genexec`'s runtime GUC parameters, SQL API, plan catalog schema, and `EXPLAIN` diagnostics.

## GUC Parameters

Both parameters are `PGC_USERSET`, meaning they can be changed per session with `SET`, per role/database with `ALTER ROLE` / `ALTER DATABASE`, or globally in `postgresql.conf`.

| Parameter | Type | Default | Description |
| :--- | :--- | :--- | :--- |
| `pg_genexec.enabled` | `bool` | `on` | Master switch controlling whether the planner considers enabled plans from `pg_genexec_plans`. Setting this to `off` forces PostgreSQL's native planner and executor. |
| `pg_genexec.jit` | `bool` | `on` | Enables LLVM MCJIT kernels and morsel-level adaptive switching. When set to `off`, `Custom Scan (GenExec)` runs exclusively on the bytecode interpreter. |

Example:

```sql
-- Disable GenExec for the current session
SET pg_genexec.enabled = off;

-- Run GenExec using bytecode only (no LLVM JIT)
SET pg_genexec.enabled = on;
SET pg_genexec.jit = off;
```

## SQL API

### `genexec_export_context(sql_template text) -> jsonb`

Analyzes a parameterized `SELECT` template and returns a JSONB context payload describing the target table, column types, schema version hash (`expected_attnum_hash`), parameter slots, filter comparisons, group keys, and aggregate targets.

### `genexec_verify_and_register(sql_template text, ir_json jsonb, guards_json jsonb, sample_params text[])`

Returns a single row: `(ok boolean, plan_id bigint, error_msg text, pg_ms double precision, gen_ms double precision)`.

- Validates the IR structure, column bindings, types, and guards against the analyzed query and target relation.
- Runs both PostgreSQL's native executor and the candidate GenExec pipeline with `sample_params` and compares the result sets for exact equality.
- On success, inserts the plan into `pg_genexec_plans` with `enabled = false` and returns `ok = true` with the new `plan_id` and measured timings.
- On failure, returns `ok = false` and a diagnostic `error_msg` without modifying the catalog.

> [!NOTE]
> `EXECUTE` permission on `genexec_verify_and_register`, `genexec_enable`, and `genexec_disable` is revoked from `PUBLIC` by default.

### `genexec_enable(p_plan_id bigint) -> void`

Marks `plan_id` as enabled in `pg_genexec_plans` so matching queries can select it during planning.

### `genexec_disable(p_plan_id bigint) -> void`

Disables `plan_id` in `pg_genexec_plans`. Subsequent queries revert to PostgreSQL's native plan.

## Plan Catalog (`pg_genexec_plans`)

| Column | Type | Description |
| :--- | :--- | :--- |
| `plan_id` | `BIGSERIAL` | Primary key identifying the registered plan. |
| `query_fp` | `TEXT` | Normalized fingerprint of the SQL query shape. |
| `sql_template` | `TEXT` | Original parameterized SQL template. |
| `ir_json` | `JSONB` | Verified micro-operator IR definition. |
| `guards_json` | `JSONB` | Guard predicates (schema version, nullability, column ranges). |
| `enabled` | `BOOLEAN` | Whether the plan is active (`FALSE` on initial registration). |
| `pg_baseline_ms` | `DOUBLE PRECISION` | Native PostgreSQL runtime measured during verification. |
| `gen_best_ms` | `DOUBLE PRECISION` | GenExec runtime measured during verification. |
| `created_at` | `TIMESTAMPTZ` | Registration timestamp. |

## `EXPLAIN` Output

When a query uses `pg_genexec`, `EXPLAIN` displays a `Custom Scan (GenExec)` node. Under `EXPLAIN (ANALYZE)`, the node also reports runtime execution metadata:

- `GenExec Plan ID`: The `plan_id` from `pg_genexec_plans` selected for this query.
- `Bytecode Morsels`: Number of morsels executed by the bytecode interpreter.
- `Branching Morsels`: Number of morsels executed by the branching LLVM JIT kernel.
- `Branchless Morsels`: Number of morsels executed by the branchless LLVM JIT kernel.
