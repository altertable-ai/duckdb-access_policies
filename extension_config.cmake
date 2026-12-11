# This file is included by DuckDB's build system. It specifies which extensions to load.

# The extension from this repository
duckdb_extension_load(access_policies
    SOURCE_DIR ${CMAKE_CURRENT_LIST_DIR}
)

# DuckLake, vendored as a submodule so that tests can `require ducklake`
duckdb_extension_load(ducklake
    SOURCE_DIR ${CMAKE_CURRENT_LIST_DIR}/ducklake
)

# SQLite, vendored as a submodule: the tests keep DuckLake's metadata in SQLite, so that one connection can attach a
# lake read-write to write data and tags while sessions with policies read it attached read-only
duckdb_extension_load(sqlite_scanner
    SOURCE_DIR ${CMAKE_CURRENT_LIST_DIR}/sqlite_scanner
)

# Used by the tests
duckdb_extension_load(parquet)
duckdb_extension_load(json)
duckdb_extension_load(icu)
