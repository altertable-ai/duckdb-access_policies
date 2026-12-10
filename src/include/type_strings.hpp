//===----------------------------------------------------------------------===//
//                         access_policies
//
// type_strings.hpp
//
// The types that functions take as strings (read_csv's columns, json_transform's structure, read_parquet's schema,
// COPY's SHREDDING, ...). DuckDB parses every one of them with TypeManager::ParseLogicalType, and binds the parsed type
// with a binder of its own, without the lookups of the statement: with `visible`, a hidden type named there fails as a
// missing one, at the same position.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"

namespace duckdb {

namespace TypeStrings {

//! Wraps the parser of type strings of the database
void WrapParsing(DatabaseInstance &db);

} // namespace TypeStrings

} // namespace duckdb
