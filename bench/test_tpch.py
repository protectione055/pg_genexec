#!/usr/bin/env python3
"""Compare PostgreSQL and GenExec on a loaded TPC-H database."""

import argparse
import json
import statistics
from collections import Counter
from contextlib import ExitStack
from decimal import Decimal
from pathlib import Path

import psycopg
from psycopg import sql
from psycopg.types.json import Jsonb


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def schema_name(conn):
    row = conn.execute(
        "SELECT n.nspname FROM pg_catalog.pg_extension e "
        "JOIN pg_catalog.pg_namespace n ON n.oid = e.extnamespace "
        "WHERE e.extname = 'pg_genexec'"
    ).fetchone()
    require(row, "CREATE EXTENSION pg_genexec before running the benchmark")
    return row[0]


def api(conn, schema, name, signature, params):
    return conn.execute(
        sql.SQL("SELECT * FROM {}.{}({})").format(
            sql.Identifier(schema), sql.Identifier(name), sql.SQL(signature)
        ), params,
    ).fetchone()


def catalog(conn, schema, query, params):
    return conn.execute(
        sql.SQL(query).format(sql.Identifier(schema, "pg_genexec_plans")), params
    )


def enable(conn, schema, plan_id):
    api(conn, schema, "genexec_enable", "%s", (plan_id,))


def connection(dsn):
    return psycopg.connect(dsn, autocommit=True, client_encoding="UTF8", prepare_threshold=None)


def custom_node(plan):
    if plan.get("Custom Plan Provider") == "GenExec":
        return plan
    for child in plan.get("Plans", []):
        node = custom_node(child)
        if node:
            return node
    return None


def exact_rows(rows):
    return [tuple(value.as_tuple() if isinstance(value, Decimal) else value for value in row)
            for row in rows]


def query_sql(directory, number):
    source = (directory / f"q{number}.sql").read_text(encoding="utf-8").strip().rstrip(";")
    if number == 15:
        parts = source.split(";")
        if len(parts) == 3 and "create view" in parts[0].lower():
            return parts[1], parts[0], parts[2]
    return source, None, None


def compare(number, query, sessions, repeats):
    rows = {mode: exact_rows(conn.execute(query).fetchall()) for mode, conn in sessions.items()}
    if number == 1:
        require(rows["native"] == rows["genexec"], "Q1 ordered results or NUMERIC scales differ")
    else:
        require(Counter(rows["native"]) == Counter(rows["genexec"]),
                f"Q{number} results or NUMERIC scales differ")

    elapsed = {mode: [] for mode in sessions}
    plans = {}
    for trial in range(repeats):
        modes = ("native", "genexec") if trial % 2 == 0 else ("genexec", "native")
        for mode in modes:
            report = sessions[mode].execute(
                "EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) " + query
            ).fetchone()[0][0]
            node = custom_node(report["Plan"])
            expected = mode == "genexec" and number in (1, 6)
            require(bool(node) == expected, f"Q{number} has unexpected CustomScan for {mode}")
            if node:
                require("GenExec Fallback" not in node, f"Q{number} fell back: {node}")
                require(all(node[f"{flavor} Morsels"] >= 2
                            for flavor in ("Bytecode", "Branching", "Branchless")),
                        f"Q{number} did not exercise the three flavors")
            elapsed[mode].append(report["Execution Time"])
            plans[mode] = report

    native = statistics.median(elapsed["native"])
    genexec = statistics.median(elapsed["genexec"])
    print(f"Q{number:<2}  {native:9.3f} ms  {genexec:9.3f} ms  {native / genexec:.2f}×", flush=True)
    return {"query": number, "native_ms": native, "genexec_ms": genexec,
            "speedup": native / genexec, "rows": len(rows["native"]), "samples_ms": elapsed,
            "plans": plans}


def load_sample_ir(path, context):
    ir = json.loads(path.read_text(encoding="utf-8"))
    if ir.get("table") == "FROM_CONTEXT":
        ir["table"] = context["table"]
    for guard in ir.get("guards", []):
        if guard.get("table") == "FROM_CONTEXT":
            guard["table"] = context["table"]
        if guard.get("expected_attnum_hash") == "FROM_CONTEXT":
            guard["expected_attnum_hash"] = context["expected_attnum_hash"]
    return ir


def register_fixed(conn, schema, query, ir):
    ok, plan_id, error, _, _ = api(
        conn, schema, "genexec_verify_and_register", "%s, %s, %s, %s::text[]",
        (query, Jsonb(ir), Jsonb(ir["guards"]), []),
    )
    require(ok, f"fixed-point registration failed: {error}")
    return plan_id


def fixed_edges(conn, schema):
    with conn.transaction(force_rollback=True):
        conn.execute(
            "CREATE TEMP TABLE genexec_fixed_edges "
            "(k char(1), amount numeric(18,2), discount numeric(18,2), day date)"
        )
        conn.execute(
            "INSERT INTO genexec_fixed_edges VALUES "
            "('b',3.00,0.05,'1994-01-01'), ('b',-3.00,0.05,'1994-01-01'), "
            "('a',NULL,0.06,'1994-01-02'), ('a',-12.34,NULL,'1994-01-02')"
        )
        grouped = (
            "SELECT k, sum(amount * (1 - discount)) AS charge, count(*) AS rows "
            "FROM genexec_fixed_edges WHERE day < DATE '1995-01-01' GROUP BY k ORDER BY k DESC"
        )
        scalar = (
            "SELECT sum(amount * discount) AS revenue, count(*) AS rows "
            "FROM genexec_fixed_edges WHERE day < DATE '1900-01-01'"
        )
        gctx = api(conn, schema, "genexec_export_context", "%s", (grouped,))[0]
        grouped_ir = {
            "pipeline_name": "fixed_edges_grouped",
            "table": gctx["table"],
            "params": [],
            "scan_cols": ["day", "k", "amount", "discount"],
            "ops": [
                {"op": "Filter", "col": "day", "cmp": "lt", "scaled_value": -1826, "scale": 0},
                {"op": "ArithExpr", "kind": "Column", "id": 0, "scale": 2, "col": "amount"},
                {"op": "ArithExpr", "kind": "Constant", "id": 1, "scale": 0, "scaled_value": 1},
                {"op": "ArithExpr", "kind": "Column", "id": 2, "scale": 2, "col": "discount"},
                {"op": "ArithExpr", "kind": "Sub", "id": 3, "scale": 2, "left": 1, "right": 2},
                {"op": "ArithExpr", "kind": "Mul", "id": 4, "scale": 4, "left": 0, "right": 3},
                {"op": "BitPack", "cols": ["k"], "bits": [8]},
                {"op": "DirectArrayAgg", "size": 256, "aggregates": [
                    {"agg": "sum", "input": 4},
                    {"agg": "count", "input": -1},
                ]},
            ],
            "emit": {"group_cols": ["k"], "agg_cols": ["charge", "rows"]},
            "guards": [{"type": "schema_version", "table": gctx["table"],
                        "expected_attnum_hash": gctx["expected_attnum_hash"]}],
        }
        sctx = api(conn, schema, "genexec_export_context", "%s", (scalar,))[0]
        scalar_ir = {
            "pipeline_name": "fixed_edges_scalar",
            "table": sctx["table"],
            "params": [],
            "scan_cols": ["day", "amount", "discount"],
            "ops": [
                {"op": "Filter", "col": "day", "cmp": "lt", "scaled_value": -36524, "scale": 0},
                {"op": "ArithExpr", "kind": "Column", "id": 0, "scale": 2, "col": "amount"},
                {"op": "ArithExpr", "kind": "Column", "id": 1, "scale": 2, "col": "discount"},
                {"op": "ArithExpr", "kind": "Mul", "id": 2, "scale": 4, "left": 0, "right": 1},
                {"op": "ScalarAgg", "size": 1, "aggregates": [
                    {"agg": "sum", "input": 2},
                    {"agg": "count", "input": -1},
                ]},
            ],
            "emit": {"group_cols": [], "agg_cols": ["revenue", "rows"]},
            "guards": [{"type": "schema_version", "table": sctx["table"],
                        "expected_attnum_hash": sctx["expected_attnum_hash"]}],
        }
        group_id = register_fixed(conn, schema, grouped, grouped_ir)
        enable(conn, schema, group_id)
        enable(conn, schema, register_fixed(conn, schema, scalar, scalar_ir))
        require(conn.execute(scalar).fetchone() == (None, 0), "wrong empty scalar result")
        expect = [("b", Decimal("0.0000"), 2), ("a", None, 2)]
        require(exact_rows(conn.execute(grouped).fetchall()) == exact_rows(expect),
                "fixed-point NULL, zero, display scale or ORDER BY mismatch")

        for row in [
            "('b','NaN',0.10,'1994-01-01')",
            "('b',9999999999999999.99,100000000000000.00,'1994-01-01')",
        ]:
            with conn.transaction(force_rollback=True):
                conn.execute("INSERT INTO genexec_fixed_edges VALUES " + row)
                report = conn.execute(
                    "EXPLAIN (ANALYZE, TIMING OFF, FORMAT JSON) " + grouped
                ).fetchone()[0][0]
                node = custom_node(report["Plan"])
                require(node and "GenExec Fallback" in node, "expected fixed-point guard fallback")
                enabled = catalog(conn, schema, "SELECT enabled FROM {} WHERE plan_id = %s",
                                  (group_id,)).fetchone()[0]
                require(not enabled, "fixed-point guard did not disable the candidate")
    print("Fixed-point edges  empty scalar, exact scales, NULLs, NaN and overflow passed", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dsn", default="")
    parser.add_argument("--sql-dir", type=Path, required=True, help="PostgreSQL SQL files q1.sql–q22.sql")
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--min-speedup", type=float, default=3.0)
    parser.add_argument("--only-covered", action="store_true", help="run Q1 and Q6")
    parser.add_argument("--report", type=Path)
    args = parser.parse_args()
    if args.repeats < 1 or args.min_speedup < 0:
        parser.error("--repeats must be positive and --min-speedup must be nonnegative")

    with connection(args.dsn) as admin, ExitStack() as stack:
        schema = schema_name(admin)
        fixed_edges(admin, schema)
        sessions = {mode: stack.enter_context(connection(args.dsn))
                    for mode in ("native", "genexec")}
        for conn in sessions.values():
            conn.execute("LOAD 'pg_genexec'")
        sessions["native"].execute("SET pg_genexec.enabled = off")
        sessions["genexec"].execute("SET pg_genexec.enabled = on")
        numbers = (1, 6) if args.only_covered else range(1, 23)
        plans = []
        results = []
        try:
            for number in (1, 6):
                query, _, _ = query_sql(args.sql_dir, number)
                context = api(admin, schema, "genexec_export_context", "%s", (query,))[0]
                sample_ir = load_sample_ir(Path(__file__).with_name(f"tpch_q{number}_ir.json"), context)
                plan_id = register_fixed(admin, schema, query, sample_ir)
                plans.append(plan_id)
                enable(admin, schema, plan_id)
            for number in numbers:
                query, setup, cleanup = query_sql(args.sql_dir, number)
                if setup:
                    admin.execute(setup)
                try:
                    results.append(compare(number, query, sessions, args.repeats))
                finally:
                    if cleanup:
                        admin.execute(cleanup)
        finally:
            catalog(admin, schema, "DELETE FROM {} WHERE plan_id = ANY(%s)", (plans,))

        if args.report:
            args.report.write_text(json.dumps(results, indent=2) + "\n", encoding="utf-8")
        misses = [f"Q{case['query']} {case['speedup']:.2f}×" for case in results
                  if case["query"] in (1, 6) and case["speedup"] < args.min_speedup]
        require(not misses, f"below {args.min_speedup:.2f}× target: {', '.join(misses)}")


if __name__ == "__main__":
    main()
