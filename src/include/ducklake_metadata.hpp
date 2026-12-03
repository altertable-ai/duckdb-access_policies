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
#include "duckdb/common/optional.hpp"
#include "duckdb/common/string_util.hpp"

namespace duckdb {

class AttachedDatabase;
class Catalog;

static constexpr const char *DUCKLAKE_CATALOG_TYPE = "ducklake";
static constexpr const char *DUCKLAKE_METADATA_PREFIX = "__ducklake_metadata_";

//! A tag on a DuckLake table or column
struct DuckLakeTag {
	string key;
	optional<string> value;
};

//! The AT clause a table is read with
struct TableVersion {
	//! "version" or "timestamp"
	string unit;
	Value value;

	bool operator==(const TableVersion &other) const {
		return StringUtil::CIEquals(unit, other.unit) && Value::NotDistinctFrom(value, other.value);
	}
};

//! A table whose tags are read
struct DuckLakeTableRequest {
	string schema;
	string table;
	optional<TableVersion> version;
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

class DuckLakeMetadata {
public:
	//! Whether the catalog is a DuckLake catalog
	static bool IsDuckLake(Catalog &catalog);
	//! Whether the catalog is the metadata catalog of a DuckLake catalog
	static bool IsMetadataCatalog(ClientContext &context, const string &catalog_name);
	//! The data path of a DuckLake catalog, as given to it (not normalized)
	static vector<string> GetDataPaths(ClientContext &context, AttachedDatabase &ducklake);
	//! Reads the tags of tables of one DuckLake catalog, in the order of the requests. Throws when they cannot be read
	static vector<DuckLakeTableTags> ReadTags(ClientContext &context, AttachedDatabase &ducklake,
	                                          const vector<DuckLakeTableRequest> &tables);
};

} // namespace duckdb
