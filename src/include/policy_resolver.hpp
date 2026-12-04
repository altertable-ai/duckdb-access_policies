//===----------------------------------------------------------------------===//
//                         access_policies
//
// policy_resolver.hpp
//
// Finds the policies that apply to a table and to each of its columns. Names in policies refer to the latest
// snapshot of DuckLake catalogs, and tags are read from their metadata in one query per catalog for all the tables
// added since the last read: once for the tables of a statement, and once per level of the row filters that read
// other tables.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "ducklake_metadata.hpp"
#include "policy_config.hpp"

namespace duckdb {

class TableCatalogEntry;

//! The policies that apply to one table
struct ResolvedTable {
	//! catalog.schema.table
	string name;
	//! Per column (logical index): its name, and the mask that applies to it if any
	vector<string> column_names;
	vector<optional_ptr<const MaskPolicy>> column_masks;
	vector<reference<const RowFilterPolicy>> row_filters;

	//! Whether any policy applies to the table
	bool Matched() const;
	//! The names of the policies that apply to the table
	vector<string> PolicyNames() const;
};

class PolicyResolver {
public:
	PolicyResolver(ClientContext &context, const AccessPolicies &policies);

	//! Adds a table to resolve, and returns its handle. The same table read at the same version has one handle
	idx_t Add(TableCatalogEntry &table, optional<TableVersion> version = nullopt);
	//! The policies of a table. Every table added since the last call is resolved with it, so that the tags of
	//! DuckLake tables are read once per catalog
	const ResolvedTable &Get(idx_t handle);

private:
	struct Target {
		reference<TableCatalogEntry> table;
		optional<TableVersion> version;
	};

	//! The name and tags that policies see for a column of a DuckLake table
	struct ColumnMetadata {
		string latest_name;
		optional_ptr<const vector<MetadataTag>> tags;
	};

	void ResolvePending();
	ResolvedTable ResolveTable(const Target &target, optional_ptr<const DuckLakeTableTags> tags) const;
	//! Refuses a DuckLake table whose metadata cannot be found, and returns its name at the latest snapshot
	static vector<string> LatestTablePath(const string &display_name, vector<string> table_path,
	                                      const DuckLakeTableTags &tags);
	//! Refuses a DuckLake table whose columns are not those of the metadata at the snapshot the table is read at
	static void CheckReadColumns(const string &display_name, TableCatalogEntry &table, const DuckLakeTableTags &tags);
	static ColumnMetadata LatestColumn(const string &display_name, const string &column_name,
	                                   const DuckLakeTableTags &tags);
	//! The mask that applies to a column, if any
	optional_ptr<const MaskPolicy> MatchMask(const vector<string> &column_path,
	                                         optional_ptr<const vector<MetadataTag>> tags,
	                                         const string &display_name) const;

	ClientContext &context;
	const AccessPolicies &policies;
	//! By handle
	vector<Target> targets;
	//! The handles of each table, one per version it is read at
	unordered_map<const TableCatalogEntry *, vector<idx_t>> handles;
	//! By handle, for the targets resolved so far (pointers, so that references stay valid as tables are added)
	vector<unique_ptr<ResolvedTable>> resolved;
};

} // namespace duckdb
