//===----------------------------------------------------------------------===//
//                         access_policies
//
// hidden_names.hpp
//
// How a name of a hidden object fails as the name of a missing one. Before binding, the hidden names that resolve as
// the session resolves them are replaced by names that no entry has: DuckDB then raises the errors of missing names,
// in its own order, and their names are written back. The other hidden names (in a string, in the body of a view of
// the host, a table that may be a CTE) fail on the lookups of hidden_lookups.hpp, and their errors are rebuilt into
// those of missing names.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/common/optional.hpp"
#include "duckdb/common/query_location.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "hidden_lookups.hpp"

namespace duckdb {

class ShowRef;
class SQLStatement;
class TableRef;
class Visibility;

//! What HiddenNames::Rename did to one statement
struct RenamedStatement {
	//! The hidden names it replaced by missing ones, as (missing, hidden), in the order of the statement
	vector<pair<string, string>> renamed;
	//! Whether a replaced name must make the statement fail: true unless the target of DROP or ALTER ... IF EXISTS was
	//! replaced, as the statement then does nothing
	bool must_fail = false;
	//! The SHOW and DESCRIBE references of the statement
	vector<reference<ShowRef>> shows;
};

//! The hidden names of everything planned for one statement (a prepared statement is planned within the statement that
//! prepares it), from its bind to its errors
class HiddenNames {
public:
	explicit HiddenNames(Visibility &visibility);
	~HiddenNames();

	//! Replaces, in the statement, the hidden names that resolve as the session resolves them by names that no entry
	//! has
	RenamedStatement Rename(SQLStatement &statement);
	//! A table reference that a table function replaced itself with (query, query_table): DuckDB binds it after the
	//! statement, and locates its errors in its own SQL. Kept only with `visible`
	void AddReplacement(TableRef &replacement);
	//! The error to raise instead of an error of the statement, or nothing to keep it: with the replaced names written
	//! back, without the suggestions of catalog errors (which may name hidden objects), and with the errors of the
	//! lookups that hide entries rebuilt into those of missing names
	optional<ErrorData> Rewrite(SQLStatement &statement, const ErrorData &error) const;
	//! Whether the error names a name that replaced a hidden one
	bool NamesRenamed(const ErrorData &error) const;

	//! DuckDB's error for `written`, a name of an entry of `type` whose `hidden` part is missing
	static CatalogException MissingEntry(Visibility &visibility, CatalogType type, const QualifiedName &written,
	                                     const HiddenName &hidden, QueryLocation location = QueryLocation());

private:
	optional<ErrorData> RebuildHidden(SQLStatement &statement, const ErrorData &error) const;

	Visibility &visibility;
	//! What Rename replaced, as (missing, hidden), in every statement planned
	vector<pair<string, string>> renamed;
	vector<unique_ptr<TableRef>> replacements;
};

} // namespace duckdb
