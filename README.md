# pg_genexec

[![PostgreSQL](https://img.shields.io/badge/PostgreSQL-16%20%7C%2017-336791.svg?logo=postgresql&logoColor=white)](#getting-started)
[![Extension](https://img.shields.io/badge/extension-v0.1-blue.svg)](extension/pg_genexec.control)
[![Backend](https://img.shields.io/badge/JIT-LLVM%20MCJIT-orange.svg)](extension/Makefile)
[![CLI](https://img.shields.io/badge/CLI-Python%203.10%2B-3776AB.svg?logo=python&logoColor=white)](cli/pyproject.toml)
[![License](https://img.shields.io/badge/License-Apache%202.0-blue.svg)](LICENSE)

**Verified, adaptive query execution for PostgreSQL as an extension.**

---

## What is pg_genexec?

`pg_genexec` is a [PostgreSQL extension](extension/pg_genexec.control) that accelerates single-table scan, filter, and scalar/grouped aggregate queries. It combines **offline constrained-IR operator synthesis** with an **online morsel-driven adaptive execution engine**: an external CLI generates constrained micro-operator IR for hot SQL templates, PostgreSQL verifies the IR's static semantics and cross-checks sample outputs inside the database, and once explicitly enabled, matching queries execute through `Custom Scan (GenExec)`.

With `pg_genexec`, you extend your PostgreSQL database with new superpowers:

- **Constrained Micro-Operator IR**: Instead of generating raw C/C++, pipelines are composed from a strongly typed, verifiable set of micro-operators (`Filter`, `ArithExpr`, `BitPack`, `DirectArrayAgg`, `OpenAddrHashAgg`, `ScalarAgg`, etc.).
- **In-Database Verification**: Every candidate plan must pass static validation, schema/range guard checks, and exact result diff-testing against PostgreSQL's native executor before being stored in the plan catalog.
- **Morsel-Driven Adaptive VM + LLVM JIT**: The first few morsels start quickly on a bytecode interpreter while a morsel-level multi-armed bandit (MAB) dynamically adapts between bytecode, branching LLVM MCJIT, and branchless LLVM MCJIT kernels at runtime.
- **Zero-Blocking & Native Fallback**: Offline synthesis never blocks online traffic. Whenever a query shape does not match, DDL alters the table, or runtime data falls outside guard bounds, execution falls back seamlessly to PostgreSQL's native plan.
- **Pure-Kernel, Zero-Network Extension**: The PostgreSQL extension itself has no HTTP or external network dependencies—it exposes a minimal SQL API consumed by the offline `pg-genexec` CLI.

Because `pg_genexec` is a standard PostgreSQL extension, you keep PostgreSQL's transactions, MVCC, SQL ecosystem, and tooling without migrating data or maintaining a separate analytical engine.

`pg_genexec`'s adaptive execution design is inspired by **Excalibur** (Tim Gubner & Peter Boncz, *"Excalibur: A Virtual Machine for Adaptive Fine-grained JIT-Compiled Query Execution based on VOILA"*, PVLDB '22)—in particular its micro-operator VM abstraction, fast-start interpretation, and morsel-level multi-armed bandit (MAB) switching across JIT execution flavors.

- [Why pg_genexec?](#why-pg_genexec)
- [Getting Started](#getting-started)
- [Using pg_genexec](#using-pg_genexec)
- [Benchmarks](#benchmarks)
- [Architecture](#architecture)
- [When to Use pg_genexec](#when-to-use-pg_genexec)
- [Documentation & Repository Layout](#documentation--repository-layout)

---

## Why pg_genexec?

Developers choose `pg_genexec` for two reasons:

1. **Overcoming generic Volcano-model CPU overhead on analytical aggregates**

   PostgreSQL's general-purpose Volcano executor processes tuples row-by-row with generic expression evaluation and hash aggregation, which creates significant interpretation and branch-misprediction overhead on large-table analytical scans (such as TPC-H Q1/Q6 or reporting rollups). `pg_genexec` uses batched scanning, projection pushdown, specialized aggregate structures (`DirectArrayAgg`, `OpenAddrHashAgg`, `ScalarAgg`), and morsel-level adaptive LLVM MCJIT kernels to cut single-table aggregate latency without changing your table storage format.

2. **Bringing specialized operators to PostgreSQL without sacrificing correctness or stability**

   Letting an LLM emit raw C/C++ directly into a database process risks hallucinations, wrong results, and backend crashes. `pg_genexec` restricts synthesis to a strict JSON IR schema, enforces static validation and sample result diff-testing inside PostgreSQL, keeps newly registered plans disabled by default until explicitly enabled via `genexec_enable()`, and automatically falls back to PostgreSQL's native executor on schema or data drift.

---

## Getting Started

### Prerequisites

- **PostgreSQL**: 16 or 17 (with server development headers and `pg_config`)
- **Compiler & LLVM**: C compiler with `gnu11` support and LLVM development libraries (`llvm-config`, for MCJIT)
- **Python** (optional, for the offline CLI and benchmarks): Python 3.10+

### 1. Build and Install the PostgreSQL Extension

```bash
cd extension
make PG_CONFIG=pg_config LLVM_CONFIG=llvm-config
make install PG_CONFIG=pg_config LLVM_CONFIG=llvm-config
```

> [!TIP]
> If multiple versions of PostgreSQL or LLVM are installed, pass explicit paths via `PG_CONFIG=/path/to/pg_config` and `LLVM_CONFIG=/path/to/llvm-config`.

### 2. Enable the Extension in PostgreSQL

Connect to your target database and create the extension:

```sql
CREATE EXTENSION pg_genexec;
```

This creates the `pg_genexec_plans` catalog table and the core SQL functions:

- `genexec_export_context(sql_template text)`
- `genexec_verify_and_register(sql_template text, ir_json jsonb, guards_json jsonb, sample_params text[])`
- `genexec_enable(p_plan_id bigint)` / `genexec_disable(p_plan_id bigint)`

### 3. Install the Offline CLI (`pg-genexec`)

```bash
pip install -e ./cli
```

Once installed, the `pg-genexec` command is available in your shell.

---

## Using pg_genexec

The walkthrough below shows how to synthesize, verify, enable, and inspect a `pg_genexec` plan for a single-table filter-and-aggregate query.

### 1. Synthesize and Verify a Plan Offline

#### Option A: Synthesize with an LLM using Constrained Decoding (requires `OPENAI_API_KEY`)

```bash
export OPENAI_API_KEY="sk-..."

pg-genexec optimize \
  --dsn "postgres://postgres@localhost/mydb" \
  --sql "SELECT region_id, status, SUM(amount) AS total_amount FROM orders WHERE created_at >= \$1 AND amount > \$2 GROUP BY region_id, status" \
  --params "2026-11-01,100"
```

The CLI runs a closed verification loop:
1. Calls `genexec_export_context()` to fetch table metadata, statistics, and parameter types;
2. Invokes the model under the strict JSON Schema in `cli/ir_schema.json` to synthesize candidate IR and guards;
3. Submits the candidate to `genexec_verify_and_register()` for in-database static validation and native-vs-GenExec result diff-testing (automatically retrying with the kernel's exact error message up to 3 attempts);
4. Displays the assigned `plan_id` along with native vs. GenExec timings and prompts to enable the plan (or pass `--yes` to enable immediately / `--no-enable` to leave disabled).

#### Option B: Register a Pre-Generated IR File (no LLM required)

```bash
pg-genexec optimize \
  --dsn "postgres://postgres@localhost/tpch" \
  --sql "SELECT SUM(l_extendedprice * l_discount) AS revenue FROM lineitem WHERE l_shipdate >= date '1994-01-01' AND l_shipdate < date '1994-01-01' + interval '1' year AND l_discount BETWEEN 0.06 - 0.01 AND 0.06 + 0.01 AND l_quantity < 24" \
  --ir-file bench/tpch_q6_ir.json \
  --yes
```

### 2. Inspect and Enable Registered Plans

Verified plans are persisted in `pg_genexec_plans` with `enabled = false` by default:

```sql
-- Inspect registered plans and recorded baseline timings
SELECT plan_id, enabled, pg_baseline_ms, gen_best_ms, created_at
FROM pg_genexec_plans
ORDER BY plan_id DESC;

-- Explicitly enable or disable a plan
SELECT genexec_enable(1);
SELECT genexec_disable(1);
```

### 3. Inspect Execution with `EXPLAIN`

Once a plan is enabled, running `EXPLAIN (ANALYZE)` on a matching query shows `Custom Scan (GenExec)` along with per-kernel morsel counts:

```text
Sort  (actual rows=4 loops=1)
  Sort Key: l_returnflag, l_linestatus
  ->  Custom Scan (GenExec)  (actual rows=4 loops=1)
        GenExec Plan ID: 18
        Bytecode Morsels: 45
        Branching Morsels: 595
        Branchless Morsels: 826
```

### 4. Runtime GUC Controls

`pg_genexec` exposes session- and server-level GUC parameters for safe rollout and instant fallback:

```sql
-- Master switch for registered GenExec plans (default: on)
SET pg_genexec.enabled = on;

-- Toggle LLVM MCJIT kernels and morsel-level MAB adaptation (default: on)
SET pg_genexec.jit = on;
```

---

## Benchmarks

The results below were measured on TPC-H SF=1:

- **Environment**: PostgreSQL 17.11, `shared_buffers = 256MB`, `work_mem = 4MB`, `max_parallel_workers_per_gather = 2`
- **Dataset**: TPC-H SF=1 (`lineitem`: 6,001,215 rows)
- **Correctness**: All 22 TPC-H queries were compared against native PostgreSQL with **22/22 exact result matches** (Q1 and Q6 accelerated by `Custom Scan (GenExec)`; all other queries handled seamlessly by PostgreSQL's native planner)

| Query | Native PostgreSQL | `pg_genexec` | Speedup | Exact Match |
| :--- | ---: | ---: | ---: | :---: |
| **TPC-H Q1** (grouped aggregate + fixed-point arithmetic) | 1148.77 ms | **386.10 ms** | **2.98×** | Yes |
| **TPC-H Q6** (multi-predicate filter + scalar aggregate) | 172.91 ms | **83.83 ms** | **2.06×** | Yes |

### Reproducing the Benchmark

Against a loaded TPC-H database with `CREATE EXTENSION pg_genexec;` installed, run:

```bash
python3 bench/test_tpch.py --help
```

Reference IR files for Q1 and Q6 are included in [bench/tpch_q1_ir.json](bench/tpch_q1_ir.json) and [bench/tpch_q6_ir.json](bench/tpch_q6_ir.json).

---

## Architecture

`pg_genexec` maintains a strict separation between the **offline orchestration layer** and the **online PostgreSQL extension kernel** across the SQL protocol boundary:

```mermaid
flowchart TB
    subgraph External["Offline Orchestration Layer (cli/pg_genexec_cli.py)"]
        CLI["pg-genexec CLI"]
        LLM["LLM / Pre-built IR File"]
        CLI -->|"Constrained JSON Schema Synthesis"| LLM
    end

    subgraph PG["PostgreSQL Extension Kernel (extension/src/)"]
        SQLAPI["SQL Boundary API (sql_api.c)"]
        Verify["Static Check + Result Diff (verifier.c / ir.c)"]
        Catalog[("pg_genexec_plans Catalog (catalog.c)")]

        SQL["Online SQL Query"] --> Hook["Planner Hook & Fingerprint Match (custom_scan.c / query.c)"]
        Hook --> Guard["Guard Checks (guard.c)"]
        Guard -->|"Miss / Guard Failed"| Native["Native PostgreSQL Plan"]
        Guard -->|"Hit & Guards Passed"| CS["Custom Scan (GenExec)"]
        CS --> VM["Morsel-Driven VM (vm/)"]
        VM --> BC["Fast-Start Bytecode (bytecode.c)"]
        VM --> MAB["Morsel-Level MAB (mab.c)"]
        MAB --> JIT["LLVM MCJIT Branching / Branchless Kernels (jit_llvm.c)"]
    end

    CLI -->|"1. genexec_export_context()"| SQLAPI
    CLI -->|"2. genexec_verify_and_register()"| SQLAPI
    SQLAPI --> Verify -->|"Verified Insert"| Catalog
    Catalog -.-> Hook
```

Key kernel components:

- **Query Fingerprinting & Plan Catalog** (`query.c`, `catalog.c`): Normalizes query templates, binds runtime parameters, and looks up enabled plans in `pg_genexec_plans`.
- **IR Parser & Guard Validation** (`ir.c`, `guard.c`): Parses micro-operator pipelines and validates `schema_version`, `no_nulls`, and `col_range` guards.
- **Admission Verifier** (`verifier.c`, `sql_api.c`): Performs in-database static verification and sample result diff-testing against PostgreSQL's native execution.
- **Custom Scan & Morsel VM** (`custom_scan.c`, `fixed.c`, `vm/`): Integrates via PostgreSQL's `CustomScan` interface, batches heap scans (`scan.c`), and executes through the bytecode interpreter (`bytecode.c`), LLVM MCJIT compiler (`jit_llvm.c`), morsel-level MAB (`mab.c`), fixed-point VM (`fixed_vm.c`), and parallel scalar path (`parallel_scalar.c`).

---

## When to Use pg_genexec

### Good Fit

- Analytical single-table `Scan + Filter + Aggregate` (scalar or grouped) queries over large tables;
- Repeated parameterized query templates such as dashboards, rollups, and reporting aggregations;
- Workloads that want low-intrusion query acceleration inside PostgreSQL without moving data to a separate OLAP store.

### Current Boundaries & Automatic Fallback

In the following cases, `pg_genexec` does not force execution and automatically lets PostgreSQL run its native plan:

- Multi-table joins, subqueries, or expressions outside the supported micro-operator IR;
- Schema changes (DDL invalidating `schema_version`) or runtime values outside `DirectArrayAgg` bounds;
- Plans that have not been explicitly enabled via `genexec_enable()`, or sessions with `pg_genexec.enabled = off`.

---

## Documentation & Repository Layout

```text
pg_genexec/
├── extension/                  # PostgreSQL C extension (PGXS + LLVM MCJIT)
│   ├── Makefile
│   ├── pg_genexec.control
│   ├── pg_genexec--0.1.sql     # Extension install script (plan catalog & SQL API)
│   └── src/
│       ├── pg_genexec.c        # GUC registration and module initialization
│       ├── custom_scan.c       # CustomScan planner and executor hooks
│       ├── query.c / catalog.c # Query fingerprinting and plan catalog access
│       ├── ir.c / guard.c      # Micro-operator IR parsing and guard validation
│       ├── verifier.c          # Static verification and native result diff-testing
│       ├── sql_api.c           # SQL-callable boundary functions
│       ├── fixed.c             # Fixed-point (numeric) representation and arithmetic
│       └── vm/                 # Batched scan, bytecode VM, MAB scheduler, LLVM JIT
├── cli/                        # External offline orchestration CLI (Python)
│   ├── pg_genexec_cli.py       # pg-genexec optimize entry point
│   ├── ir_schema.json          # Strict JSON Schema for constrained LLM decoding
│   └── pyproject.toml
├── bench/                      # TPC-H benchmark harness and reference IRs
│   ├── test_tpch.py
│   ├── tpch_q1_ir.json
│   └── tpch_q6_ir.json
└── docs/                       # User, architecture, and contributor documentation
    ├── intro.md
    ├── usage/
    ├── architecture/
    └── contributing/
```

See the documentation in `docs/` for detailed guides and internals:

- **Overview & Usage**: [Introduction](docs/intro.md), [Getting Started](docs/usage/getting-started.md), [Configuration & SQL Reference](docs/usage/configuration.md)
- **Architecture**: [Architecture Overview](docs/architecture/overview.md), [Execution Engine](docs/architecture/execution-engine.md), [IR and Guards](docs/architecture/ir-and-guards.md)
- **Contributing**: [Local Builds & Benchmarking](docs/contributing/local-builds.md), [Source Code Structure](docs/contributing/structure.md)
