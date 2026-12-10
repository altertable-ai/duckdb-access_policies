//===----------------------------------------------------------------------===//
//                         access_policies
//
// hidden_names.hpp
//
// How a name of a hidden object fails as the name of a missing one. Before binding, the hidden names that resolve as
// the session resolves them are replaced by names that no entry has, and that can't be guessed: DuckDB then raises the
// errors of missing names, in its own order, and their names are written back. The other hidden names (in a string, in
// the body of a view of the host, a table that may be a CTE) fail on the lookups of hidden_lookups.hpp, and their
// errors are rebuilt into those of missing names.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/common/optional.hpp"
#include "duckdb/common/query_location.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "hidden_lookups.hpp"

namespace duckdb {

class AtClause;
struct LookupError;
class ShowRef;
class SQLStatement;
struct StatementName;
class TableRef;
class Visibility;

//! Names that replaced hidden ones, as (missing, hidden)
using RenamedNames = vector<pair<string, string>>;

//! The steps of making a hidden name fail as a missing one: replace it before DuckDB binds, then write it back into
//! DuckDB's error
namespace HiddenRenames {
//! Replaces the hidden part of the name, if it is written and the name resolves as the session resolves names, by a
//! name that no entry has, and records the pair. A name "x.t" where x is both a catalog and a schema, only one of
//! them visible, is rewritten into the visible one, and no pair is recorded. Returns whether the name changed
bool Rename(Visibility &visibility, StatementName &name, RenamedNames &renamed);
//! Only the rewrite of a name "x.t" where x is both a catalog and a schema, one of them visible: for the names of a
//! table reference that a table function replaced itself with, which are not replaced
bool Disambiguate(Visibility &visibility, StatementName &name);
//! For the name of an entry of `type` that a function takes as a string and resolves on its own: when DuckDB finds
//! it ambiguous between a catalog and a schema that are not both visible, the name of the entry the session resolves
//! it to, with its catalog and schema. Raises DuckDB's error for a missing entry when there is none. Nothing for any
//! other name
optional<string> ResolveAmbiguous(Visibility &visibility, const string &written, CatalogType type);
//! The error with the names that replaced hidden ones written back
ErrorData Restore(const ErrorData &error, const RenamedNames &renamed);
//! The error, without the suggestions of a catalog error: they may name hidden objects
ErrorData WithoutSuggestions(const ErrorData &error);
} // namespace HiddenRenames

//! What HiddenNames::Rename did to one statement
struct RenamedStatement {
	//! The hidden names it replaced by missing ones, in the order of the statement
	RenamedNames renamed;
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
	//! statement, and locates its errors in its own SQL. Kept only with `visible`, where its names that are ambiguous
	//! with a hidden catalog or schema are rewritten first
	void AddReplacement(TableRef &replacement);
	//! The error to raise instead of an error of the statement, or nothing to keep it: with the replaced names written
	//! back, without the suggestions of catalog errors (which may name hidden objects), and with the errors of the
	//! lookups that hide entries rebuilt into those of missing names
	optional<ErrorData> Rewrite(SQLStatement &statement, const ErrorData &error) const;
	//! Whether the error names a name that replaced a hidden one
	bool NamesRenamed(const ErrorData &error) const;

	//! DuckDB's error for `written`, a name of an entry of `type` whose `hidden` part is missing (read `at_clause`, for
	//! a table read at another snapshot)
	static CatalogException MissingEntry(Visibility &visibility, CatalogType type, const QualifiedName &written,
	                                     const HiddenName &hidden, QueryLocation location = QueryLocation(),
	                                     optional_ptr<AtClause> at_clause = nullptr);

private:
	struct HiddenReference;

	optional<ErrorData> RebuildHidden(SQLStatement &statement, const ErrorData &error) const;
	//! The first name, in the statement and then in its replacements, that the error of the lookup is about, and that
	//! hides something the statement didn't rename
	optional<HiddenReference> FindHiddenReference(SQLStatement &statement, const LookupError &lookup) const;

	Visibility &visibility;
	//! What Rename replaced in every statement planned
	RenamedNames renamed;
	vector<unique_ptr<TableRef>> replacements;
};

} // namespace duckdb
