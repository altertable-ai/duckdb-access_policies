# This file is included by DuckDB's build system. It specifies which extensions to load.

# The extension from this repository
duckdb_extension_load(access_policies
    SOURCE_DIR ${CMAKE_CURRENT_LIST_DIR}
)

# DuckLake, vendored as a submodule so that tests can `require ducklake`
duckdb_extension_load(ducklake
    SOURCE_DIR ${CMAKE_CURRENT_LIST_DIR}/ducklake
)

# Used by the tests
duckdb_extension_load(parquet)
duckdb_extension_load(json)
duckdb_extension_load(icu)
