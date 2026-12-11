//===----------------------------------------------------------------------===//
//                         access_policies
//
// hidden_lookups.hpp
//
// Which part of a name is hidden by `visible`, as DuckDB would resolve the name, and DuckDB's error for that part
// missing. Also the error that the lookups of a binder raise on the entries that are not visible
// (VisibilityGuard::HideEntries).
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/common/optional.hpp"
#include "duckdb/common/query_location.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "statement_names.hpp"

namespace duckdb {

class AtClause;
class CatalogEntryRetriever;
class SchemaCatalogEntry;
class Visibility;

//! What part of a name is not visible
enum class HiddenPart : uint8_t {
	//! The catalog, whether the entry exists or not
	CATALOG,
	//! The schema, in a visible catalog, whether the entry exists or not
	SCHEMA,
	//! The entry, in a visible schema
	ENTRY
};

//! A name that names something hidden
struct HiddenName {
	HiddenPart part;
	//! The part of the name as written that names what is hidden, when it is written (a catalog or schema found on
	//! the search path is not)
	optional_idx component;
	//! Whether the name as written names its catalog
	bool names_catalog;
};

namespace HiddenLookups {

//! A name that a function takes as a string. Nothing for a string that isn't a name: DuckDB raises its own error
optional<QualifiedName> ParseName(const string &written);
//! The type a lookup of an entry asks for: a lookup of a table finds views too, and names what was looked up
CatalogType LookupType(CatalogType type);
//! The schema at `path` ([catalog, schemas...], possibly nested) of the catalog `catalog`, if both exist
optional_ptr<SchemaCatalogEntry> LookupSchema(ClientContext &context, const Identifier &catalog,
                                              const QualifiedName &path);

//! Mirrors DuckDB (Binder::ResolveCatalog, bind_create.cpp): how DuckDB reads the name of a schema of `parts` parts
//! written in a form. ReadSchemaName is the one place that tells the forms apart
struct SchemaNameReading {
	//! Whether its first part names a catalog, when one has the name
	bool lead_is_catalog;
	//! Whether DuckDB fails when its first part names both a catalog and a schema (Binder::BindSchemaOrCatalog)
	bool lead_checked;
	//! Whether a first part that names a catalog is read as a schema of the default database all the same: a schema
	//! that is created or altered, named alone (CreateSchemaInfo::SchemaName)
	bool lead_stays_schema;
	//! Whether a name that names no catalog is a schema of the current catalog, and not of the catalog whose schema
	//! of that name is on the search path: a schema that is dropped, named alone
	bool in_current_catalog;
	//! Whether DuckDB's error for a missing schema writes the name as it is in the statement: a catalog written before
	//! it would show
	bool written_in_errors;
};
SchemaNameReading ReadSchemaName(SchemaNameForm form, idx_t parts);

//! What is hidden in the name, as written, of a schema that DuckDB reads as `form`. Nothing when everything it names
//! is visible, or when it names nothing: DuckDB raises its own error. The errors of the lookups are raised
//! The names are resolved with the search path of `retriever`: that of the session, or of the definition they are in
optional<HiddenName> FindSchema(Visibility &visibility, CatalogEntryRetriever &retriever, const QualifiedName &written,
                                SchemaNameForm form);
//! What is hidden in the name, as written, of an entry of `type`. A name without a schema resolves in `schema` when it
//! is given, and on the search path otherwise. A table read `at_clause` is the one that has the name at that snapshot:
//! a DuckLake table there is visible for what it is now (Visibility::TableVisibleAt)
optional<HiddenName> FindEntry(Visibility &visibility, CatalogEntryRetriever &retriever, const QualifiedName &written,
                               CatalogType type, optional_ptr<const QualifiedName> schema = nullptr,
                               optional_ptr<AtClause> at_clause = nullptr);
//! FindEntry for a name that the session resolves
optional<HiddenName> FindEntry(Visibility &visibility, const QualifiedName &written, CatalogType type);
//! What is hidden in a name of a statement: FindSchema for a schema, FindEntry for another type
optional<HiddenName> Find(Visibility &visibility, CatalogEntryRetriever &retriever, const StatementName &name);
//! DuckDB's error for `written`, a name of an entry of `type` whose `hidden` part is missing (read `at_clause`, for
//! a table read at another snapshot)
CatalogException MissingEntry(Visibility &visibility, CatalogType type, const QualifiedName &written,
                              const HiddenName &hidden, QueryLocation location = QueryLocation(),
                              optional_ptr<AtClause> at_clause = nullptr);

//! The error that the lookups of a binder raise on an entry that is not visible: DuckDB's error for a missing entry,
//! marked, so that it is rebuilt into the error of the name as written (HiddenNames::Rewrite)
CatalogException HiddenEntryError(Visibility &visibility, CatalogEntry &entry);
bool IsHiddenEntryError(const ErrorData &error);
//! For an error of HiddenEntryError: DuckDB's error for the entry where its name is not written in the statement (in
//! the body of a view), so that what it hides is not known. A table of a hidden schema, and an entry of a hidden
//! catalog, fail as those of a missing schema, named as such names are most often written: "schema.table",
//! "catalog.schema.entry"
CatalogException MissingUnwritten(const ErrorData &hidden_entry_error, CatalogType type, const string &name,
                                  QueryLocation location);
//! An error of HiddenEntryError without its mark: DuckDB's error for a missing entry
CatalogException Unmarked(const ErrorData &hidden_entry_error);

} // namespace HiddenLookups

} // namespace duckdb
