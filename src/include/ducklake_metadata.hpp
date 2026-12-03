//===----------------------------------------------------------------------===//
//                         access_policies
//
// ducklake_metadata.hpp
//
// Reads what the extension needs from the metadata catalog of DuckLake catalogs: tags, the ids behind names, and
// data paths. It goes through a connection of its own, so it keeps working when user SQL is refused access to the
// metadata catalogs, and it does not depend on DuckLake's C++ classes.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/common/case_insensitive_map.hpp"

namespace duckdb {

class AttachedDatabase;
class BoundAtClause;
class Catalog;

static constexpr const char *DUCKLAKE_CATALOG_TYPE = "ducklake";
static constexpr const char *DUCKLAKE_METADATA_PREFIX = "__ducklake_metadata_";

struct DuckLakeTag {
	string key;
	bool has_value = false;
	string value;
};

//! The tags of one DuckLake table, as visible at the latest snapshot of its catalog
struct DuckLakeTableTags {
	//! Whether the table exists in the metadata at the snapshot the query reads
	bool found = false;
	//! The name of the table at the latest snapshot (empty when it no longer exists)
	string latest_schema;
	string latest_table;
	vector<DuckLakeTag> table_tags;
	//! Top-level column name, at the snapshot the query reads -> column id
	case_insensitive_map_t<idx_t> column_ids;
	//! Top-level column id -> its name at the latest snapshot
	unordered_map<idx_t, string> latest_column_names;
	//! Top-level column id -> the tags on it or on one of its nested fields
	unordered_map<idx_t, vector<DuckLakeTag>> column_tags;
};

struct DuckLakeTableRequest {
	string schema;
	string table;
	//! The AT clause the table is read with, if any
	string at_unit;
	Value at_value;

	string Key() const;
};

class DuckLakeMetadata {
public:
	//! Whether the catalog is a DuckLake catalog
	static bool IsDuckLake(Catalog &catalog);
	//! Whether the catalog is the metadata catalog of a DuckLake catalog
	static bool IsMetadataCatalog(ClientContext &context, const string &catalog_name);
	//! The metadata catalog and schema of a DuckLake catalog
	static void GetMetadataLocation(ClientContext &context, AttachedDatabase &ducklake, string &catalog,
	                                string &schema);
	//! The data path of a DuckLake catalog, as given to it (not normalized)
	static vector<string> GetDataPaths(ClientContext &context, AttachedDatabase &ducklake);
	//! Reads the tags of the tables of one DuckLake catalog. Throws when they cannot be read
	static unordered_map<string, DuckLakeTableTags> ReadTags(ClientContext &context, AttachedDatabase &ducklake,
	                                                         const vector<DuckLakeTableRequest> &tables);
};

} // namespace duckdb
