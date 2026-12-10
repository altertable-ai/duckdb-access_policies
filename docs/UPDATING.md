# Extension updating
The extension builds against the DuckDB and DuckLake commits that the `duckdb` and `ducklake` submodules pin. Both
come from upstream ([duckdb/duckdb](https://github.com/duckdb/duckdb) at a release tag, and
[duckdb/ducklake](https://github.com/duckdb/ducklake)): keep it that way, the extension must not depend on a fork. To
move to newer versions:

- Bump the submodules: `./duckdb`, `./ducklake`, and `./extension-ci-tools` (to the branch that matches the DuckDB
  version).
- `.github/workflows/CI.yml` builds from the submodules, so it needs no change unless the vcpkg commit that
  extension-ci-tools uses changes (`VCPKG_COMMIT`).
- Build with warnings on: the statement and operator switches in `src/guards/statement_guard.cpp` list every
  `StatementType` and `LogicalOperatorType`, so a new one is flagged and has to be classified.

# API changes
The extension uses DuckDB's internal C++ API, which changes between versions without a change log. When a bump breaks
the build, the history of the header that changed and DuckDB's release notes usually show what replaced it.
