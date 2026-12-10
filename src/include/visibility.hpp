//===----------------------------------------------------------------------===//
//                         access_policies
//
// visibility.hpp
//
// The `visible` allow-list. What it doesn't list behaves, for the connection, as if it didn't exist: lookups don't
// find it, catalog listings don't list it, and catalog errors don't suggest it.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "policy_config.hpp"

namespace duckdb {

class AlterInfo;
class AttachedDatabase;
class Binder;
class CatalogEntry;
class DropStatement;
class LogicalOperator;
class TableRef;

//! What is visible, frozen: usable after planning, by the filters of catalog listings at execution
struct VisibleSet {
	shared_ptr<const VisibleObjects> names;
	//! Keys (QualifiedObjectName::Key) of the DuckLake tables and views that tag selectors select, and of their
	//! schemas and catalogs
	unordered_set<string> tagged_catalogs;
	unordered_set<string> tagged_schemas;
	unordered_set<string> tagged_entries;

	bool CatalogVisible(const string &catalog) const;
	bool SchemaVisible(const string &catalog, const string &schema) const;
	bool EntryVisible(const string &catalog, const string &schema, const string &name) const;
};

//! What one statement may see: the names of `visible`, and the DuckLake tables and views its tag selectors select.
//! The tags of a catalog are read at most once per statement, when it is first asked about. The system and temp
//! catalogs are always visible
class Visibility {
public:
	Visibility(ClientContext &context, shared_ptr<const VisibleObjects> names);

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
	//! Reads the tags of every attached DuckLake catalog that has not been read yet, and returns what is visible
	shared_ptr<const VisibleSet> Freeze();

	//! The table references that table functions replace themselves with (query, query_table): DuckDB binds them
	//! after the statement, and locates their errors in their own SQL
	void AddReplacement(unique_ptr<TableRef> ref);
	const vector<unique_ptr<TableRef>> &Replacements() const {
		return replacements;
	}
	void ClearReplacements() {
		replacements.clear();
	}
	//! The statement's CREATE, as written: DuckDB binds the definitions of views and tables with lookups of its own,
	//! so they are bound again once the statement is bound
	void SetDefinition(unique_ptr<CreateInfo> info);
	optional_ptr<const CreateInfo> Definition() const {
		return definition.get();
	}
	//! The hidden names of the statement that were replaced by missing ones before binding, as (missing, hidden)
	void AddReplaced(const vector<pair<string, string>> &names) {
		replaced.insert(replaced.end(), names.begin(), names.end());
	}
	const vector<pair<string, string>> &Replaced() const {
		return replaced;
	}
	//! The error that the definition raises once the statement is bound, when a foreign key names a table that is not
	//! visible
	void SetDefinitionError(ErrorData error);
	void ThrowDefinitionError();

private:
	//! Reads the tags of the catalog, if it is a DuckLake catalog and they were not read yet
	void ReadTags(const string &catalog);
	void ReadTags(AttachedDatabase &database);

	ClientContext &context;
	VisibleSet visible;
	//! Keys of the catalogs whose tags were read (or that have none to read)
	unordered_set<string> read_catalogs;
	vector<unique_ptr<TableRef>> replacements;
	unique_ptr<CreateInfo> definition;
	unique_ptr<ErrorData> definition_error;
	vector<pair<string, string>> replaced;
};

//! What part of a name is not visible
enum class HiddenPart : uint8_t {
	NONE,
	//! The entry, in a visible schema
	ENTRY,
	//! Its schema or catalog, whether the entry exists or not
	SCHEMA
};

namespace VisibilityLookups {

//! The `error_subtype` of the errors raised for entries that are not visible
static constexpr const char *HIDDEN_ENTRY_SUBTYPE = "ACCESS_POLICIES_HIDDEN";

//! What part of a name, as written, of an entry of `type` is not visible. A name that doesn't resolve is NONE: DuckDB
//! raises its own error
HiddenPart FindHidden(ClientContext &context, Visibility &visibility, const QualifiedName &written, CatalogType type);
//! Makes the binder, and the binders it creates, treat the entries that are not visible as missing
void Install(Binder &binder, ClientContext &context);
//! The table name that a table function looks up outside the binder (pragma_table_info, pragma_show): a hidden table
//! fails as a missing one
void CheckNameArgument(ClientContext &context, Visibility &visibility, const Value &name);
//! DROP looks its entry up outside the binder, so it is checked before binding. A DROP of an entry that is not
//! visible, or in a schema or catalog that is not, fails as if the entry were missing, and with IF EXISTS does nothing
void CheckDrop(ClientContext &context, Visibility &visibility, DropStatement &statement);
//! Binds again, with the lookups that hide what is not visible, the definition of the view or table (column types,
//! generated columns, CHECK constraints, defaults) that the statement creates in `schema`: a name that is not visible
//! fails as a missing one
void CheckDefinition(ClientContext &context, Visibility &visibility, SchemaCatalogEntry &schema);
//! DuckDB looks the table of a foreign key up with lookups of its own. When a CREATE TABLE names one that is not
//! visible, the statement is bound without its constraints and defaults (which DuckDB binds after foreign keys): if it
//! binds, it then fails as if the table were missing (Visibility::ThrowDefinitionError)
void CheckForeignKeys(ClientContext &context, Visibility &visibility, CreateTableInfo &table);
//! ALTER TABLE binds the types, defaults and conversions it adds with lookups of its own, when it alters the table:
//! they are bound again with the lookups that hide what is not visible, and a hidden name fails as a missing one
void CheckAlterDefinition(ClientContext &context, AlterInfo &info, CatalogEntry &entry);
//! A DROP or ALTER of an entry that an object the session can't see depends on fails with an error that names that
//! object: it is refused, naming neither
void CheckDependents(ClientContext &context, Visibility &visibility, CatalogEntry &entry, const string &what);
//! SET schema (and USE), SET search_path: a hidden catalog or schema fails as a missing one. `schema` tells SET schema
//! from SET search_path
void CheckSearchPath(ClientContext &context, Visibility &visibility, const string &value, bool schema);
//! `visible` is set only where the connection's current schema and search path are visible: the session would
//! otherwise resolve names in a schema it can't see
void CheckSessionPath(ClientContext &context, Visibility &visibility);
//! The names that DuckDB looks up with lookups of its own (the types of CREATE TYPE, the expressions of an index) or
//! not at all (the schema of SHOW TABLES FROM, which then lists nothing): a hidden one fails as the binder fails on it,
//! and the rebind raises the error of a missing one
void CheckLookedUpNames(ClientContext &context, Visibility &visibility, SQLStatement &statement);
//! ALTER ... IF EXISTS (COMMENT ON ... IF EXISTS) of a hidden entry does nothing, as for a missing one: its hidden
//! names are replaced by missing ones before binding
void CheckAlterIfExists(ClientContext &context, Visibility &visibility, SQLStatement &statement);
//! SHOW of the policies' own setting shows what SHOW of an unknown setting does: DuckDB then describes a table of that
//! name, or (with show_behavior = 'setting') raises its error
void HideOwnSetting(ClientContext &context, SQLStatement &statement);

} // namespace VisibilityLookups

} // namespace duckdb
