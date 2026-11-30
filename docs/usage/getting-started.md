# Getting Started

This guide walks through building `pg_genexec`, enabling it in a PostgreSQL database, registering a verified pipeline with the offline CLI, and observing `Custom Scan (GenExec)` in `EXPLAIN`.

## Prerequisites

- **PostgreSQL 16 or 17** with server development headers (`pg_config` in `PATH`)
- **C11 compiler** (`gcc` or `clang`)
- **LLVM development libraries** (`llvm-config` in `PATH`, with `core`, `executionengine`, `mcjit`, and `native` components)
- **Python 3.10+** (for the offline `pg-genexec` CLI)

## 1. Build and Install the Extension

```bash
cd extension
make PG_CONFIG=pg_config LLVM_CONFIG=llvm-config
make install PG_CONFIG=pg_config LLVM_CONFIG=llvm-config
```

If you have multiple PostgreSQL or LLVM versions installed, pass the exact binary paths for `PG_CONFIG` and `LLVM_CONFIG`.

## 2. Create the Extension in PostgreSQL

Connect to your database with `psql` and install `pg_genexec`:

```sql
CREATE EXTENSION pg_genexec;
```

This creates the `pg_genexec_plans` table and registers the extension's SQL functions.

## 3. Install the Offline CLI

From the repository root:

```bash
pip install -e ./cli
```

Verify that `pg-genexec` is available:

```bash
pg-genexec --help
```

## 4. Register and Enable a Plan

You can register a plan either by synthesizing IR with an LLM or by submitting an existing IR JSON file.

### Using a Pre-Built IR File (Offline, No LLM Required)

For a loaded TPC-H database, you can register the bundled TPC-H Q6 pipeline directly:

```bash
pg-genexec optimize \
  --dsn "postgres://postgres@localhost/tpch" \
  --sql "SELECT SUM(l_extendedprice * l_discount) AS revenue FROM lineitem WHERE l_shipdate >= date '1994-01-01' AND l_shipdate < date '1994-01-01' + interval '1' year AND l_discount BETWEEN 0.06 - 0.01 AND 0.06 + 0.01 AND l_quantity < 24" \
  --ir-file bench/tpch_q6_ir.json \
  --yes
```

### Synthesizing with an LLM

Set `OPENAI_API_KEY` (and optionally `OPENAI_MODEL`, defaulting to `gpt-4.1-mini`) and pass a parameterized SQL template with sample CSV parameter values:

```bash
export OPENAI_API_KEY="sk-..."

pg-genexec optimize \
  --dsn "postgres://postgres@localhost/mydb" \
  --sql "SELECT region_id, status, SUM(amount) AS total_amount FROM orders WHERE created_at >= \$1 AND amount > \$2 GROUP BY region_id, status" \
  --params "2026-11-01,100"
```

The CLI exports schema and statistics context from PostgreSQL, requests an IR conforming to `cli/ir_schema.json`, submits it to `genexec_verify_and_register()` for static validation and result diff-testing, and reports native vs. GenExec timings before prompting to enable the plan.

## 5. Verify Execution in `psql`

Check registered plans in `pg_genexec_plans`:

```sql
SELECT plan_id, enabled, pg_baseline_ms, gen_best_ms
FROM pg_genexec_plans
ORDER BY plan_id DESC;
```

Run `EXPLAIN (ANALYZE)` on your query and look for `Custom Scan (GenExec)` in the plan tree. If you want to compare against native PostgreSQL in the same session:

```sql
SET pg_genexec.enabled = off;
EXPLAIN (ANALYZE) <your query>;

SET pg_genexec.enabled = on;
EXPLAIN (ANALYZE) <your query>;
```
