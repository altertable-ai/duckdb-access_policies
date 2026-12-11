//===----------------------------------------------------------------------===//
//                         access_policies
//
// hidden_names.hpp
//
// How the names of hidden objects in a statement fail as the names of missing ones. Before binding, the hidden names
// that resolve as the session resolves them are replaced by names that no entry has (hidden_renames.hpp): DuckDB then
// raises the errors of missing names, in its own order, and their names are written back. So is the first hidden name
// of a definition (a new view or table, what ALTER TABLE adds), which DuckDB binds with lookups of its own, once a
// bind with the lookups that hide entries found it. The other hidden names (in a string, in the body of a view of the
// host, a table that may be a CTE) fail on the lookups that hide entries (VisibilityGuard::HideEntries), and their
// errors are rebuilt into those of missing names.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/common/optional.hpp"
#include "duckdb/parser/tableref.hpp"
#include "hidden_renames.hpp"

namespace duckdb {

class SQLStatement;
class Visibility;

//! What HiddenNames::Rename did to one statement
struct RenamedStatement {
	//! The hidden names it replaced by missing ones, in the order of the statement
	RenamedNames renamed;
	//! The names (lowercased) of the tables that references it couldn't rename (a table without its schema may be a
	//! CTE) read AT a snapshot where they name a table that is not visible for what it is now. The lookups that hide
	//! entries fail on that table when DuckDB finds it, and only it (a CTE is no lookup)
	unordered_set<string> hidden_at_snapshot;
};

//! The hidden names of everything planned for one statement (a prepared statement is planned within the statement that
//! prepares it), from its bind to its errors
class HiddenNames {
public:
	explicit HiddenNames(Visibility &visibility_p) : visibility(visibility_p) {
	}

	//! Replaces, in the statement, the hidden names that resolve as the session resolves them by names that no entry
	//! has, and hides the policies' own setting from its SHOW references (OwnSetting::HideInShow)
	RenamedStatement Rename(SQLStatement &statement);
	//! Replaces, in the statement, the first name whose lookup may have raised `error` and that names what is hidden
	//! (an entry that the lookups that hide entries failed on, or a missing one of a hidden schema): for a name that
	//! Rename left (in a definition), once a bind looked it up. Returns whether a name was replaced
	bool RenameHidden(SQLStatement &statement, const ErrorData &error);
	//! A table reference that a table function replaced itself with (query, query_table): DuckDB binds it after the
	//! statement, and locates its errors in its own SQL. Kept only with `visible`, where its names that are ambiguous
	//! with a hidden catalog or schema are rewritten first
	void AddReplacement(TableRef &replacement);
	//! The error to raise instead of an error of the statement, or nothing to keep it: with the replaced names written
	//! back, without the suggestions of catalog errors (which may name hidden objects), and with the errors of the
	//! lookups that hide entries rebuilt into those of missing names
	optional<ErrorData> Rewrite(SQLStatement &statement, const ErrorData &error) const;
	//! Whether the error names a name that replaced a hidden one
	bool NamesRenamed(const ErrorData &error) const;

private:
	Visibility &visibility;
	//! What Rename and RenameHidden replaced in every statement planned
	RenamedNames renamed;
	//! Where RenameHidden replaced names: the statement that an error is rewritten for is the one written
	unordered_set<idx_t> renamed_at;
	vector<unique_ptr<TableRef>> replacements;
};

} // namespace duckdb
