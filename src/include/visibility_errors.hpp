//===----------------------------------------------------------------------===//
//                         access_policies
//
// visibility_errors.hpp
//
// With `visible`, the errors of hidden objects are exactly those of missing objects, and catalog errors suggest
// nothing. DuckDB raises errors with positions only for the entries it fails to find, so the error of a hidden entry
// is rebuilt from the reference in the parsed statement, and raised on the rebind that the session state requests.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/common/optional.hpp"
#include "duckdb/common/query_location.hpp"
#include "duckdb/parser/tableref/showref.hpp"
#include "visibility.hpp"

namespace duckdb {

class SQLStatement;
class TableRef;

namespace VisibilityErrors {

//! A name of a catalog entry in a parsed statement: a table (or view), a scalar function, a table function or a type
struct NameReference {
	CatalogType type;
	QualifiedName name;
	QueryLocation location;
};

//! The names of catalog entries in a statement, and in the table references given
vector<NameReference> References(SQLStatement &statement, const vector<unique_ptr<TableRef>> &replacements);
//! The SHOW and DESCRIBE references of the statement
vector<reference<ShowRef>> Shows(SQLStatement &statement);

//! The error that DuckDB raises when `written`, a name of an entry of the type named `type_name` ("Table", "Scalar
//! Function", ...), is missing: the entry itself, or (HiddenPart::SCHEMA) its schema or catalog
CatalogException MissingEntry(ClientContext &context, Visibility &visibility, const string &type_name,
                              const QualifiedName &written, HiddenPart part, QueryLocation location = QueryLocation());

//! The error to raise instead, on the rebind, or nothing to keep the error. Removes the suggestions of catalog errors,
//! and rebuilds the errors of hidden entries into those of missing entries
optional<ErrorData> Rewrite(ClientContext &context, Visibility &visibility, SQLStatement &statement,
                            const ErrorData &error);

//! Replaces, in the statement, the names of hidden entries, catalogs and schemas by names that no entry has, where
//! they resolve as the session resolves them. Returns the replaced names (missing, hidden)
vector<pair<string, string>> ReplaceHidden(ClientContext &context, Visibility &visibility, SQLStatement &statement);
//! The first name of the statement, among those ReplaceHidden replaces, that is hidden
optional<NameReference> FirstHidden(ClientContext &context, Visibility &visibility, SQLStatement &statement);
//! The error with the hidden names that were replaced by missing ones (ReplaceHidden) written back
ErrorData Restore(const ErrorData &error, const vector<pair<string, string>> &replaced);

struct BindWithoutHiddenResult {
	//! The error of the statement where the hidden objects are missing
	optional<ErrorData> error;
	//! Whether the statement binds where they are missing
	bool binds = false;
};

//! Binds a copy of the statement with its hidden names replaced by missing ones: DuckDB raises some errors at once and
//! keeps others pending, so the error of a statement that names hidden objects can't be told from its first bind.
//! The error of that bind is returned with the hidden names written back. No error when no hidden name could be
//! replaced, or when the copy binds
BindWithoutHiddenResult BindWithoutHidden(ClientContext &context, Visibility &visibility, SQLStatement &statement);

} // namespace VisibilityErrors

} // namespace duckdb
