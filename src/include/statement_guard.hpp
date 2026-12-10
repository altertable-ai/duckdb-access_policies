//===----------------------------------------------------------------------===//
//                         access_policies
//
// statement_guard.hpp
//
// Refuses what a connection with policies may not run: statements that are refused outright (ATTACH, LOAD, ...),
// writes and DDL on the tables that policies protect, access to the metadata catalogs of DuckLake catalogs, and COPY
// to or from closed paths.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"

namespace duckdb {

class CatalogEntry;
struct EnforcementContext;
struct ResolvedTable;
class TableCatalogEntry;

//! What an ALTER, DROP, CREATE OR REPLACE or COPY FROM names
struct NamedTarget {
	//! The catalog of the name ("a.b" may name a schema or a catalog, as the binder decides)
	string catalog;
	//! The entry it names, if it exists (schemas are not looked up)
	optional_ptr<CatalogEntry> entry;
	//! The table that the entry is, or belongs to (an index)
	optional_ptr<TableCatalogEntry> table;
};

//! A write or DDL on a table, refused when a policy protects the table
struct WriteCheck {
	//! The handle of the table in the resolver
	idx_t table;
	string what;
	//! The table written, by name, when this table is checked because a foreign key links it to that one
	optional<string> linked_from;
};

class StatementGuard {
public:
	//! Before binding: refuses the statements that are refused outright, and checks the table and the file of COPY
	//! (COPY FROM reads the file while it binds)
	static void CheckStatement(EnforcementContext &enforcement, SQLStatement &statement);
	//! After binding: checks an operator of the plan, then what `visible` adds (VisibilityGuard::CheckOperator).
	//! Writes and DDL on tables are added to `writes`, to be checked with CheckWrite once the tables are resolved
	static void CheckOperator(EnforcementContext &enforcement, LogicalOperator &op, vector<WriteCheck> &writes);
	//! Refuses a write or DDL on a table that a policy protects
	static void CheckWrite(EnforcementContext &enforcement, const WriteCheck &write);
	//! What a name of an entry of kind `type` refers to
	static NamedTarget ResolveTarget(ClientContext &context, const QualifiedName &name,
	                                 CatalogType type = CatalogType::TABLE_ENTRY);
	//! Refuses any use of a table of the metadata catalog of a DuckLake catalog
	static void CheckNotMetadata(EnforcementContext &enforcement, TableCatalogEntry &table, const string &what);
};

} // namespace duckdb
