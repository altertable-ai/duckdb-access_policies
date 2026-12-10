//===----------------------------------------------------------------------===//
//                         access_policies
//
// statement_names.hpp
//
// The names of catalog entries in a parsed statement: tables, functions, types, the targets of DDL, the schema of
// SHOW TABLES FROM. Each one is visited where the statement stores it, so that it can be read or replaced.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/common/query_location.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/parser/tableref/showref.hpp"

namespace duckdb {

class AtClause;
class SQLStatement;
class TableRef;

//! A name of a catalog entry in a parsed statement, as written
struct StatementName {
	//! The kind of entry the name is looked up as: a table (or view), a scalar function, a table function, a type, a
	//! schema, ... A DDL target has the kind of what it alters or drops
	CatalogType type;
	//! The name in the statement. Changing it changes the statement
	QualifiedName &name;
	//! Where DuckDB locates the errors of the name, if it does
	QueryLocation location;
	//! Whether the name resolves as the session resolves names, and may be replaced by another one. It doesn't in the
	//! bodies of macros, which DuckDB stores as written; nor when it may name a CTE (a table without its schema); nor
	//! in the definitions that DuckDB binds in another schema (views, table columns, ALTER TABLE) unless it names its
	//! catalog
	bool replaceable;
	//! For a name without a schema that DuckDB looks up in a schema of its own (the table of a foreign key): that
	//! schema
	optional_ptr<const QualifiedName> schema;
	//! The target of DROP or ALTER ... IF EXISTS: a missing one makes the statement do nothing (CREATE ... IF NOT
	//! EXISTS still fails on a missing schema)
	bool missing_ok = false;
	//! For a table reference that reads a table at another snapshot (FROM t AT (...)): its AT clause
	optional_ptr<AtClause> at_clause;
	//! Whether the name is the qualification of an entry (the "x" of CREATE TABLE x.t), which DuckDB resolves as it
	//! resolves the qualifier of a name
	bool qualification = false;
};

//! Called on each name; returns whether it changed the name
using StatementNameVisitor = std::function<bool(StatementName &name)>;

namespace StatementNames {

//! Visits the names of catalog entries of the statement, and returns its SHOW and DESCRIBE references
vector<reference<ShowRef>> Visit(SQLStatement &statement, const StatementNameVisitor &visit);
//! Visits the names of catalog entries of a table reference (one that a table function replaced itself with)
void Visit(TableRef &ref, const StatementNameVisitor &visit);
//! Visits the names of types in a parsed type (one that DuckDB parses from a string, which resolves as the session
//! resolves names)
void Visit(LogicalType &type, const StatementNameVisitor &visit);

} // namespace StatementNames

} // namespace duckdb
