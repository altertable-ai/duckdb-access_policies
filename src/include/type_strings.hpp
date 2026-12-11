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
#include "duckdb/common/optional.hpp"

namespace duckdb {

class Visibility;

namespace TypeStrings {

//! Wraps the parser of type strings of the database
void WrapParsing(DatabaseInstance &db);
//! When the parsed type names a hidden type, raises DuckDB's error for that type missing. Returns the bound type when
//! a name in it had to be rewritten to resolve as it does without a hidden catalog or schema of the same name
optional<LogicalType> FailOnHiddenTypes(Visibility &visibility, LogicalType parsed);
//! The same for the name of a type that a function takes as a string and looks up on its own (make_type)
void FailOnHiddenTypeName(Visibility &visibility, const string &name);

} // namespace TypeStrings

} // namespace duckdb
