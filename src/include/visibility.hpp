//===----------------------------------------------------------------------===//
//                         access_policies
//
// visibility.hpp
//
// The `visible` allow-list: what a statement may see, and which part of a name is hidden. What it doesn't list behaves,
// for the connection, as if it didn't exist. How a hidden name then fails as a missing one is in hidden_names.hpp.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/common/optional.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "policy_config.hpp"

namespace duckdb {

class AttachedDatabase;
class Binder;
class CatalogEntry;
class SchemaCatalogEntry;

//! What one statement may see: the names of `visible`, and the DuckLake tables and views its tag selectors select. The
//! tags of a catalog are read at most once per statement, when it is first asked about
class Visibility {
public:
	Visibility(ClientContext &context, shared_ptr<const VisibleObjects> listed);

	bool CatalogVisible(const string &catalog);
	bool SchemaVisible(const string &catalog, const string &schema);
	bool EntryVisible(const string &catalog, const string &schema, const string &name);
	//! Visible with everything in it, including what is created in it later. Tags never make a catalog or schema
	//! fully visible
	bool CatalogFullyVisible(const string &catalog) const;
	bool SchemaFullyVisible(const string &catalog, const string &schema) const;
	//! Whether a schema, or an entry of a schema, is visible. A nested schema, and what is in it, is visible only when
	//! its catalog is fully visible: `visible` names schemas with one part
	bool IsVisible(CatalogEntry &entry);
	//! An attached catalog that is not visible (a catalog that isn't attached is missing, not hidden)
	bool CatalogHidden(ClientContext &context, const Identifier &catalog);
	//! Reads the tags of every attached DuckLake catalog that has not been read yet, and returns what is visible:
	//! usable after planning, by the filters of catalog listings at execution
	shared_ptr<const VisibleObjects> Freeze();

private:
	//! Reads the tags of the catalog, if it is a DuckLake catalog and they were not read yet
	void ReadTags(const string &catalog);
	void ReadTags(AttachedDatabase &database);

	ClientContext &context;
	//! The listed names, and the entries that tags select (as if listed): shared with the policies until a tag selects
	//! something
	shared_ptr<const VisibleObjects> visible;
	//! Keys of the catalogs whose tags were read (or that have none to read)
	unordered_set<string> read_catalogs;
};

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

namespace VisibilityLookups {

//! The `error_subtype` of the errors raised for entries that are not visible
static constexpr const char *HIDDEN_ENTRY_SUBTYPE = "ACCESS_POLICIES_HIDDEN";

//! What is hidden in the name, as written, of a schema (with or without its catalog, or of a catalog alone). Nothing
//! when everything it names is visible, or when it names nothing: DuckDB raises its own error. The errors of the
//! lookups are raised
optional<HiddenName> FindHiddenSchema(ClientContext &context, Visibility &visibility, const QualifiedName &written);
//! What is hidden in the name, as written, of an entry of `type`. A name without a schema resolves in `schema` when it
//! is given, and on the search path otherwise
optional<HiddenName> FindHiddenEntry(ClientContext &context, Visibility &visibility, const QualifiedName &written,
                                     CatalogType type, optional_ptr<const QualifiedName> schema = nullptr);
//! FindHiddenSchema for a schema, FindHiddenEntry for another type
optional<HiddenName> FindHidden(ClientContext &context, Visibility &visibility, const QualifiedName &written,
                                CatalogType type, optional_ptr<const QualifiedName> schema = nullptr);
//! Makes the binder, and the binders it creates, raise HiddenEntryError on the entries that are not visible
void Install(Binder &binder, ClientContext &context);
//! The error raised by the lookups that Install sets up: DuckDB's error for a missing entry, marked
CatalogException HiddenEntryError(CatalogType type, const string &name);
bool IsHiddenEntryError(const ErrorData &error);

} // namespace VisibilityLookups

} // namespace duckdb
