//===----------------------------------------------------------------------===//
//                         access_policies
//
// hidden_names.hpp
//
// How the names of hidden objects in a statement fail as the names of missing ones. Before DuckDB binds the
// statement, each hidden name is replaced by a name that no entry has (hidden_renames.hpp), where it is resolved: as
// the session resolves names, or in the schema of what the statement defines. DuckDB then raises the errors of missing
// names, in its own order, and the hidden names are written back into them, and into what the statement stores as it
// is written. A name that can't be replaced (a table that may be a CTE) and what the statement doesn't write (a name
// in a string, the body of a view of the host) fail on the lookups that hide entries (VisibilityGuard::HideEntries),
// whose errors are rebuilt into those of missing names.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/common/optional.hpp"
#include "duckdb/parser/tableref.hpp"
#include "duckdb/parser/tableref/at_clause.hpp"
#include "hidden_renames.hpp"
#include "statement_names.hpp"

namespace duckdb {

class CatalogEntryRetriever;
struct CreateInfo;
class SQLStatement;
class TableRef;
class Visibility;

//! What HiddenNames::Rename did to one statement
struct RenamedStatement {
	//! The hidden names it replaced by missing ones, in the order of the statement
	RenamedNames renamed;
	//! The names (lowercased) of the tables that references it couldn't rename (a table that may be a CTE) read AT a
	//! snapshot where they name a table that is not visible for what it is now. The lookups that hide
	//! entries fail on that table when DuckDB finds it, and only it (a CTE is no lookup)
	unordered_set<string> hidden_at_snapshot;
	//! The hidden name that it replaced in the name of the schema that the statement drops, creates or alters
	optional<string> replaced_schema;
};

//! A name of something hidden that was left as it is written (it may be that of a CTE): the lookups that hide entries
//! fail on what it names, if it names an entry
struct UnrenamedName {
	CatalogType type;
	QualifiedName name;
	QueryLocation location;
	//! What it hides, if it names an entry
	HiddenName hidden;
	unique_ptr<AtClause> at_clause;
	//! Whether it is in a table reference that a table function replaced itself with
	bool in_replacement;
};

//! The hidden names of everything planned for one statement (a prepared statement is planned within the statement that
//! prepares it), from its bind to its errors
class HiddenNames {
public:
	explicit HiddenNames(Visibility &visibility_p) : visibility(visibility_p) {
	}

	//! Replaces, in the statement, the hidden names that the session resolves by names that no entry has, and hides
	//! the policies' own setting from its SHOW references (OwnSetting::HideInShow)
	RenamedStatement Rename(SQLStatement &statement);
	//! Replaces, in the statement, the hidden names that DuckDB resolves in the schema of what the statement defines,
	//! with the search path of `definition`. Adds to `renamed`
	void RenameDefinition(SQLStatement &statement, CatalogEntryRetriever &definition, RenamedStatement &renamed);
	//! Replaces the hidden names of a table reference that a table function replaced itself with (query, query_table),
	//! which DuckDB binds next, as the session resolves names
	void RenameReplacement(TableRef &replacement);
	//! Writes the hidden names back into what a CREATE stores as it is written (the query of a view, the body of a
	//! macro), where DuckDB bound nothing that failed on the names that replaced them
	void RestoreStored(CreateInfo &info) const;
	//! The error to raise instead of an error of the statement, or nothing to keep it: with the replaced names written
	//! back, without the suggestions of catalog errors (which may name hidden objects), and with the errors of the
	//! lookups that hide entries rebuilt into those of missing names
	optional<ErrorData> Rewrite(SQLStatement &statement, const ErrorData &error) const;
	//! Whether the error names a name that replaced a hidden one
	bool NamesRenamed(const ErrorData &error) const;

private:
	//! Replaces the hidden names of `scope` that `visit` reaches, resolved with the search path of `retriever`
	template <class VISIT>
	void RenameIn(NameScope scope, CatalogEntryRetriever &retriever, bool in_replacement, RenamedStatement &result,
	              VISIT visit);
	//! The error of a missing name for an error of the lookups that hide entries, or nothing for another error
	optional<ErrorData> RebuildHidden(SQLStatement &statement, const ErrorData &error) const;

private:
	Visibility &visibility;
	//! What was replaced in everything planned
	RenamedNames renamed;
	//! The hidden names that were left as written in the statement last renamed and in its replacements, in their order
	vector<UnrenamedName> unrenamed;
};

} // namespace duckdb
