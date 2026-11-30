# Local Builds and Benchmarking

This guide explains how to build `pg_genexec` from source for local development and run the TPC-H benchmark harness.

## Building the Extension

The C extension uses PostgreSQL's `PGXS` build infrastructure and links against LLVM MCJIT (`extension/Makefile`).

```bash
cd extension
make clean
make PG_CONFIG=pg_config LLVM_CONFIG=llvm-config
make install PG_CONFIG=pg_config LLVM_CONFIG=llvm-config
```

The build compiles with `-std=gnu11 -Wall -Wextra -Werror -Wno-unused-parameter`. Ensure your LLVM installation provides the `core`, `executionengine`, `mcjit`, and `native` libraries via `llvm-config --libs`.

### Reloading Changes in PostgreSQL

After reinstalling `pg_genexec.so`, start a new backend session (or restart PostgreSQL if the shared library is already loaded in long-lived sessions) so the updated `.so` is loaded. If you modify `extension/pg_genexec--0.1.sql`, drop and recreate the extension in your test database:

```sql
DROP EXTENSION IF EXISTS pg_genexec;
CREATE EXTENSION pg_genexec;
```

## Installing the CLI in Editable Mode

```bash
pip install -e ./cli
```

## Running the TPC-H Benchmark

`bench/test_tpch.py` compares native PostgreSQL execution against `pg_genexec` across a loaded TPC-H database and verifies exact result equality for every query:

```bash
python3 bench/test_tpch.py --help
```

Bundled sample IR files for Q1 and Q6 are located in:

- `bench/tpch_q1_ir.json`
- `bench/tpch_q6_ir.json`
