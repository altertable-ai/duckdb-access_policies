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

# Behavior copied from DuckDB
With `visible`, a hidden object must fail exactly as a missing one, so a few errors and binding steps of DuckDB are
reproduced where the extension raises them itself. They are all in `src/enforcement/upstream_compat.cpp`, each next to
the DuckDB function it copies. After a bump, compare each with its source:

| Copy | DuckDB source |
|------|---------------|
| `MissingSchemaOfEntry` | `Catalog::LookupEntry` (`catalog.cpp`) |
| `NotACatalogOrSchema` | `DuckCatalog::CreateSchema` (`duck_catalog.cpp`) |
| `MissingSearchPath` | `CatalogSearchPath::Set` (`catalog_search_path.cpp`) |
| `MissingShowSetting` | `Binder::Bind(ShowRef)` (`bind_showref.cpp`) |
| `MissingCatalog` | `Catalog::GetCatalog` (`catalog.cpp`), DuckLake's `base_metadata_function.cpp` |
| `WithoutSuggestions` | `StringUtil::CandidatesErrorMessage` (`string_util.cpp`) |
| `ViewSearchPath` | `Binder::BindView` (`bind_create.cpp`) |
| `BindTableDefinition` | `Binder::BindCreateTableInfo` (`bind_create_table.cpp`) |
| `BuiltInTypeOid` | `DuckDBTypesFunction` (`duckdb_types.cpp`) |

The `test/sql/k_visibility*.test` files compare each of these errors with the one DuckDB raises for a missing object: a
difference after a bump fails there.
