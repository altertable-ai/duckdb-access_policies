//===----------------------------------------------------------------------===//
//                         access_policies
//
// hidden_names.hpp
//
// How a name of a hidden object fails as the name of a missing one. Before binding, the hidden names that resolve as
// the session resolves them are replaced by names that no entry has: DuckDB then raises the errors of missing names,
// in its own order, and their names are written back. The other hidden names (in a string, in the body of a view of
// the host, a table that may be a CTE) fail on the lookups that Visibility installs, and their errors are rebuilt into
// those of missing names.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/common/optional.hpp"
#include "duckdb/common/query_location.hpp"
#include "visibility.hpp"

namespace duckdb {

class CreateInfo;
class SQLStatement;
class TableRef;

//! What enforcing `visible` keeps about the statement being planned, from its bind to its errors
struct HiddenNamesState {
	HiddenNamesState();
	~HiddenNamesState();

	//! The hidden names replaced by missing ones before binding, as (missing, hidden), for every statement planned
	//! (a prepared statement is planned within the statement that prepares it)
	vector<pair<string, string>> renamed;
	//! Whether a name replaced in the statement being bound must make it fail: true unless it is the target of DROP
	//! or ALTER ... IF EXISTS, which do nothing for a missing entry
	bool must_fail = false;
	//! The error that DuckDB raises only when it runs the statement (DROP SCHEMA of a missing schema): raised once the
	//! statement is bound and checked, before it runs
	unique_ptr<ErrorData> deferred_error;
	//! The table references that table functions replace themselves with (query, query_table): DuckDB binds them
	//! after the statement, and locates their errors in their own SQL
	vector<unique_ptr<TableRef>> replacements;
	//! The view or table that the statement creates, as written: DuckDB binds its definition with lookups of its own,
	//! so it is bound again once the statement is bound
	unique_ptr<CreateInfo> definition;
};

namespace HiddenNames {

//! Replaces, in the statement, the hidden names that resolve as the session resolves them by names that no entry has,
//! and records them in `state`
void Rename(ClientContext &context, Visibility &visibility, SQLStatement &statement, HiddenNamesState &state);
//! The error with the names that Rename replaced written back
ErrorData Restore(const ErrorData &error, const vector<pair<string, string>> &renamed);
//! The error to raise instead of an error of the statement, or nothing to keep it: with the replaced names written
//! back, without the suggestions of catalog errors (which may name hidden objects), and with the errors of the lookups
//! that hide entries rebuilt into those of missing names
optional<ErrorData> Rewrite(ClientContext &context, Visibility &visibility, SQLStatement &statement,
                            const HiddenNamesState &state, const ErrorData &error);
//! DuckDB's error for `written`, a name of an entry of `type` whose `hidden` part is missing
CatalogException MissingEntry(ClientContext &context, Visibility &visibility, CatalogType type,
                              const QualifiedName &written, const HiddenName &hidden,
                              QueryLocation location = QueryLocation());

} // namespace HiddenNames

} // namespace duckdb
