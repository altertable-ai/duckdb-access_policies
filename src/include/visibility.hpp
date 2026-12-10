//===----------------------------------------------------------------------===//
//                         access_policies
//
// visibility.hpp
//
// The `visible` allow-list: what a statement may see. What it doesn't list behaves, for the connection, as if it didn't
// exist. Which part of a name is hidden is in hidden_lookups.hpp, and how a hidden name then fails as a missing one in
// hidden_names.hpp.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "ducklake_metadata.hpp"
#include "policy_config.hpp"

namespace duckdb {

class AttachedDatabase;
class CatalogEntry;

//! What one statement may see: the names of `visible`, and the DuckLake tables and views its tag selectors select. The
//! tags of a catalog are read at most once per statement, when it is first asked about. Without `visible`, everything
//! is visible
class Visibility {
public:
	//! `listed` is nullptr without `visible`
	Visibility(ClientContext &context, shared_ptr<const VisibleObjects> listed);

	//! Whether `visible` is set: without it, the checks of `visible` do nothing
	bool Restricts() const {
		return visible != nullptr;
	}
	ClientContext &GetContext() const {
		return context;
	}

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
	bool CatalogHidden(const Identifier &catalog);
	//! Reads the tags of every attached DuckLake catalog that has not been read yet, and returns what is visible:
	//! usable after planning, by the filters of catalog listings at execution. Only with `visible`
	shared_ptr<const VisibleObjects> Freeze();
	//! Whether the DuckLake table that `schema`.`name` names at `version` is visible for what it is: its name and tags
	//! at the latest snapshot, as policies see it, not the name it had then. Nothing when no table has that name at
	//! that version (it is missing); false when the metadata can't tell which table it is
	optional<bool> TableVisibleAt(AttachedDatabase &database, const string &schema, const string &name,
	                              const TableVersion &version);

private:
	//! Reads the tags of the catalog, and which of its tables and views are visible for what they are, if it is a
	//! DuckLake catalog that tags or names select from, and they were not read yet
	void ReadTags(const string &catalog);
	void ReadTags(AttachedDatabase &database);
	//! Whether a DuckLake table or view whose name and tags at the latest snapshot are these is visible
	bool VisibleAsLatest(const string &catalog, const string &latest_schema, const string &latest_name,
	                     const vector<MetadataTag> &tags) const;

	ClientContext &context;
	//! The listing of the policies, as set
	shared_ptr<const VisibleObjects> configured;
	//! The listed names, the entries that tags select (as if listed), and the listed entries that are hidden for what
	//! they are: shared with the policies until reading a catalog changes it, then copied on each change
	shared_ptr<const VisibleObjects> visible;
	//! Keys of the catalogs whose tags were read (or that have none to read)
	unordered_set<string> read_catalogs;
};

} // namespace duckdb
