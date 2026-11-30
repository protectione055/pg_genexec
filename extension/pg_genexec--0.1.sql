\echo Use "CREATE EXTENSION pg_genexec" to load this file. \quit

CREATE TABLE pg_genexec_plans (
    plan_id        BIGSERIAL PRIMARY KEY,
    query_fp       TEXT NOT NULL,
    sql_template   TEXT NOT NULL,
    ir_json        JSONB NOT NULL,
    guards_json    JSONB NOT NULL,
    enabled        BOOLEAN NOT NULL DEFAULT FALSE,
    pg_baseline_ms DOUBLE PRECISION,
    gen_best_ms    DOUBLE PRECISION,
    created_at     TIMESTAMPTZ DEFAULT now()
);

CREATE INDEX pg_genexec_plans_enabled_fp_idx
    ON pg_genexec_plans (query_fp, plan_id DESC) WHERE enabled;

LOAD 'MODULE_PATHNAME';

CREATE FUNCTION genexec_export_context(sql_template text)
RETURNS jsonb
AS 'MODULE_PATHNAME', 'genexec_export_context' LANGUAGE C STRICT;

CREATE FUNCTION genexec_verify_and_register(
    sql_template text, ir_json jsonb, guards_json jsonb, sample_params text[])
RETURNS TABLE (
    ok boolean, plan_id bigint, error_msg text,
    pg_ms double precision, gen_ms double precision)
AS 'MODULE_PATHNAME', 'genexec_verify_and_register' LANGUAGE C STRICT;

REVOKE EXECUTE ON FUNCTION genexec_verify_and_register(text, jsonb, jsonb, text[]) FROM PUBLIC;

CREATE FUNCTION genexec_enable(p_plan_id bigint)
RETURNS void
AS 'MODULE_PATHNAME', 'genexec_enable' LANGUAGE C STRICT;

CREATE FUNCTION genexec_disable(p_plan_id bigint)
RETURNS void
AS 'MODULE_PATHNAME', 'genexec_disable' LANGUAGE C STRICT;

REVOKE EXECUTE ON FUNCTION genexec_enable(bigint) FROM PUBLIC;
REVOKE EXECUTE ON FUNCTION genexec_disable(bigint) FROM PUBLIC;
