# Source Code Structure

The repository is organized into four top-level directories: the PostgreSQL C extension (`extension/`), the offline Python CLI (`cli/`), benchmarks (`bench/`), and documentation (`docs/`).

## Directory Layout

```text
pg_genexec/
├── README.md                       # Project overview and quick start
├── docs/                           # User, architecture, and contributor documentation
│   ├── intro.md                    # High-level introduction
│   ├── usage/
│   │   ├── getting-started.md      # Build, install, and first query walkthrough
│   │   └── configuration.md        # GUC parameters, SQL API, catalog, and EXPLAIN
│   ├── architecture/
│   │   ├── overview.md             # End-to-end architecture and lifecycle
│   │   ├── execution-engine.md     # Batched scan, bytecode VM, LLVM MCJIT, and MAB
│   │   └── ir-and-guards.md        # Micro-operator IR, verification, and guards
│   └── contributing/
│       ├── local-builds.md         # Local PGXS + LLVM builds and benchmarking
│       └── structure.md            # This file
├── extension/                      # PostgreSQL C extension (PGXS + LLVM MCJIT)
│   ├── Makefile                    # PGXS build rules and LLVM linker flags
│   ├── pg_genexec.control          # Extension metadata
│   ├── pg_genexec--0.1.sql         # Catalog table and SQL function definitions
│   └── src/
│       ├── pg_genexec.c / .h       # _PG_init(), GUC registration, shared structs
│       ├── custom_scan.c / .h      # Planner hook and CustomScan executor callbacks
│       ├── query.c                 # Supported query shape analysis and fingerprinting
│       ├── catalog.c / .h          # pg_genexec_plans read/write helpers
│       ├── ir.c / .h               # JSONB micro-operator IR parser
│       ├── fixed.c / .h            # Fixed-point (numeric) expression IR and decoding
│       ├── guard.c / .h            # Schema version and runtime value guard checks
│       ├── verifier.c / .h         # Static verification and native result diff-testing
│       ├── sql_api.c               # SQL-callable boundary functions
│       └── vm/
│           ├── vm.c / .h           # Top-level morsel execution driver
│           ├── scan.c / .h         # Batched PostgreSQL heap tuple scanning
│           ├── bytecode.c / .h     # Fast-start bytecode interpreter
│           ├── jit_llvm.c / .h     # Branching and branchless LLVM MCJIT kernels
│           ├── mab.c / .h          # Morsel-level multi-armed bandit scheduler
│           ├── fixed_vm.c / .h     # Fixed-point grouped/scalar VM execution
│           └── parallel_scalar.c / .h # Parallel scalar aggregate execution path
├── cli/                            # External offline orchestration CLI (Python)
│   ├── pyproject.toml              # Package metadata and pg-genexec entry point
│   ├── pg_genexec_cli.py           # CLI implementation (optimize subcommand)
│   └── ir_schema.json              # Strict JSON Schema for constrained LLM decoding
└── bench/                          # TPC-H benchmarks and reference IRs
    ├── test_tpch.py                # TPC-H correctness and latency benchmark runner
    ├── tpch_q1_ir.json             # Reference IR for TPC-H Q1
    └── tpch_q6_ir.json             # Reference IR for TPC-H Q6
```
