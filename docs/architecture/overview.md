# Architecture Overview

`pg_genexec` separates **offline pipeline synthesis** from **online query execution** at PostgreSQL's SQL boundary. The PostgreSQL extension itself has no network dependencies and never calls external services during query planning or execution.

```mermaid
flowchart TB
    subgraph Offline["Offline CLI (pg-genexec)"]
        CLI["pg-genexec optimize"]
        Synth["LLM / IR JSON File"]
        CLI --> Synth
    end

    subgraph Kernel["PostgreSQL Extension (extension/src/)"]
        API["SQL Boundary (sql_api.c)"]
        Ver["Verifier (verifier.c / ir.c / fixed.c)"]
        Cat[("pg_genexec_plans (catalog.c)")]

        Q["Incoming SQL Query"] --> Match["Query Shape & Fingerprint (query.c / custom_scan.c)"]
        Match --> Guard["Guard Check (guard.c)"]
        Guard -->|"Miss / Invalid"| Native["Native PostgreSQL Plan"]
        Guard -->|"Match & Valid"| CS["Custom Scan (GenExec)"]
        CS --> VM["Morsel-Driven VM + LLVM MCJIT (vm/)"]
    end

    CLI -->|"genexec_export_context()"| API
    CLI -->|"genexec_verify_and_register()"| API
    API --> Ver --> Cat
    Cat -.-> Match
```

## Offline Registration Lifecycle

1. **Context export**: The CLI calls `genexec_export_context(sql_template)` to extract the target relation, schema version hash (`expected_attnum_hash`), parameter slots, filter operators, group keys, and aggregate targets.
2. **Pipeline creation**: Either an LLM (constrained by `cli/ir_schema.json`) or a pre-written IR file produces a candidate JSON pipeline and guard list.
3. **In-database verification**: `genexec_verify_and_register()` validates the IR statically against the analyzed query and target table, then executes both the native PostgreSQL plan and the candidate GenExec pipeline on `sample_params` to confirm exact result equality.
4. **Explicit activation**: Verified plans are saved in `pg_genexec_plans` with `enabled = false` and only participate in planning once enabled with `genexec_enable(plan_id)`.

## Online Planning and Execution

When `pg_genexec.enabled` is `on`:

1. **Planner hook**: During upper-relation path generation (`custom_scan.c`), `pg_genexec` inspects whether the query matches a supported single-table scan/filter/aggregate shape (`query.c`).
2. **Catalog lookup**: It computes the normalized query fingerprint (`query_fp`) and looks up the latest enabled plan in `pg_genexec_plans` (`catalog.c`).
3. **Guard validation**: Before injecting a `CustomPath`, it checks relation-level guards such as `schema_version` (`guard.c`).
4. **Custom Scan execution**: If the planner selects `Custom Scan (GenExec)`, execution runs inside the morsel-driven VM (`vm/`). The native subplan is retained as a child fallback path so that if a runtime guard trips (for example, an unexpected `NULL` or out-of-range key value), `Custom Scan (GenExec)` aborts its fast path and delegates cleanly to the native child plan.

## Further Reading

- [Execution Engine](execution-engine.md) — Batched heap scans, bytecode interpretation, LLVM MCJIT kernels, and morsel-level MAB adaptation.
- [IR and Guards](ir-and-guards.md) — Micro-operator IR primitives, fixed-point arithmetic pipelines, static verification, and runtime guards.
