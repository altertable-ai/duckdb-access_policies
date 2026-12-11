//===----------------------------------------------------------------------===//
//                         access_policies
//
// policy_statements.hpp
//
// The statements that create and drop the policies of a connection, added to DuckDB's grammar by the grammar extension
// "access_policies", which a connection activates with SET active_grammar_extensions = ['access_policies']:
//
//   CREATE TEMP MASKING POLICY name
//     ON { TAG tag [= 'value'], ... | COLUMN column, ... } [IN tables, ...]
//     AS (val TYPE) -> expression, ..., (val) -> expression
//   CREATE TEMP ROW FILTER POLICY name ON tables, ... USING (condition)
//   CREATE TEMP VISIBILITY POLICY name
//     ON { CATALOG catalog | SCHEMA catalog.schema | TABLE catalog.schema.name | TAG tag [= 'value'] } [, name ...], ...
//   DROP [TEMP] { MASKING | ROW FILTER | VISIBILITY } POLICY [IF EXISTS] name
//
// where tables is catalog.schema.table, ALL TABLES IN SCHEMA catalog.schema or ALL TABLES IN CATALOG catalog. They
// are refused once SET lock_access_policies = true has run. duckdb_access_policies() lists the policies.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

namespace duckdb {

class SQLStatement;

class PolicyStatements {
public:
	//! Registers the grammar extension and duckdb_access_policies()
	static void Register(ExtensionLoader &loader);
	//! Whether the statement is one of the policy statements
	static bool IsPolicyStatement(SQLStatement &statement);
};

} // namespace duckdb
