# IR and Guards

`pg_genexec` constrains candidate execution plans to a declarative JSON intermediate representation (IR) paired with explicit safety guards.

## Micro-Operator IR

A pipeline JSON object declares the target table, projected columns (`scan_cols`), an ordered list of micro-operators (`ops`), output columns (`emit`), and guards (`guards`).

### Integer / Parameterized Grouped Pipelines (`ir.c`)

Used for parameterized single-table `SELECT ... WHERE ... GROUP BY ...` queries with `SUM`:

| Operator | Purpose |
| :--- | :--- |
| `Filter` | Compares a column against a parameter slot (`eq`, `ne`, `lt`, `le`, `gt`, `ge`), chaining selection masks. |
| `BitPack` | Packs multiple small nonnegative integer group keys into a single compact index using declared bit widths. |
| `DirectArrayAgg` | Accumulates aggregates into a fixed-size array indexed directly by the packed key. |
| `OpenAddrHashAgg` | Accumulates aggregates into an open-addressing hash table when key cardinality or bounds do not fit a direct array. |

### Fixed-Point Arithmetic Pipelines (`fixed.c`)

Used for analytical queries involving `numeric` arithmetic and multiple aggregates (such as TPC-H Q1 and Q6):

| Operator | Purpose |
| :--- | :--- |
| `Filter` | Compares a column against a scaled constant (`scaled_value`, `scale`). |
| `ArithExpr` | Builds a scaled fixed-point expression DAG (`Column`, `Const`, `Add`, `Sub`, `Mul`). |
| `ScalarAgg` / grouped agg | Evaluates `sum`, `count`, and `avg` over expression nodes and emits exact PostgreSQL `numeric` / `bigint` values. |

## Verification Pipeline (`verifier.c`)

When `genexec_verify_and_register()` is called, PostgreSQL performs two stages of verification inside the backend:

1. **Static verification**:
   - Confirms the target table exists and is a supported regular relation.
   - Verifies that `scan_cols`, filter columns, comparison operators, parameter slots, group keys, and aggregate targets match the analyzed SQL query exactly.
   - Checks structural invariants such as bit-pack width limits, aggregate table capacity bounds (`1..1048576`), and fixed-point scale consistency.
2. **Sample result diff-testing**:
   - Executes PostgreSQL's native plan with `sample_params` and executes the compiled GenExec plan with the same parameters.
   - Compares every output row and column value for exact equality (including `numeric` precision and zero/NULL group semantics).
   - Rejects the candidate if any mismatch occurs, returning a diagnostic message to the caller.

## Guards and Fallback (`guard.c`)

Guards protect correctness when table definitions or data distributions change after a plan is registered:

| Guard Type | Checked When | Behavior on Failure |
| :--- | :--- | :--- |
| `schema_version` | Planning time (`gen_schema_matches`) | Compares `expected_attnum_hash` against the relation's current attribute layout. Any `ALTER TABLE` that changes columns invalidates the plan and falls back to PostgreSQL's native plan. |
| `no_nulls` | Runtime (`gen_value_allowed`) | If a guarded column encounters a `NULL` value during a morsel scan, the fast path aborts cleanly and delegates to the native child plan. |
| `col_range` | Runtime (`gen_value_allowed`) | Checks `min <= value <= max` before indexing into `DirectArrayAgg`. Out-of-range values never cause out-of-bounds access; execution aborts the fast path and falls back to the native child plan. |
