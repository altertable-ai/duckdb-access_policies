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
#include "metadata_tag.hpp"

namespace duckdb {

class AttachedDatabase;
class Catalog;

static constexpr const char *DUCKLAKE_CATALOG_TYPE = "ducklake";
static constexpr const char *DUCKLAKE_METADATA_PREFIX = "__ducklake_metadata_";

//! The unit of an AT clause that DuckLake reads
enum class VersionUnit : uint8_t { VERSION, TIMESTAMP };

//! The AT clause a table is read with
struct TableVersion {
	VersionUnit unit;
	//! A BIGINT for VERSION, a TIMESTAMP WITH TIME ZONE for TIMESTAMP
	Value value;

	//! The AT clause of a read of `table_name`. A timestamp is cast in the session's time zone, as DuckLake does.
	//! Throws for a unit that DuckLake does not have
	static TableVersion Parse(ClientContext &context, const string &unit, const Value &value, const string &table_name);
	bool operator==(const TableVersion &other) const;
};

//! A table whose tags are read
struct DuckLakeTableRequest {
	string schema;
	string table;
	optional<TableVersion> version;
};

//! What the metadata of a DuckLake catalog says about a table that a query reads
enum class DuckLakeTableStatus : uint8_t {
	//! The snapshot that the query reads is not in the metadata: the transaction changed the schema of the catalog, or
	//! an AT clause names no snapshot
	SNAPSHOT_MISSING,
	//! The query reads AT a timestamp, and the snapshot that DuckLake reads cannot be derived: snapshot times do not
	//! increase with their ids (clock skew between writers), or the schema changed after the snapshot the transaction
	//! reads (in the transaction, or committed since)
	SNAPSHOT_AMBIGUOUS,
	//! The table is not in the metadata at the snapshot the query reads
	TABLE_MISSING,
	//! The table no longer exists at the latest snapshot
	DROPPED_SINCE,
	FOUND
};

//! A top-level column at the snapshot that a query reads
struct DuckLakeReadColumn {
	idx_t id;
	string name;
};

//! The tags of one DuckLake table, as visible at the latest snapshot of its catalog
struct DuckLakeTableTags {
	DuckLakeTableStatus status = DuckLakeTableStatus::SNAPSHOT_MISSING;
	//! The name of the table at the latest snapshot (when FOUND)
	string latest_schema;
	string latest_table;
	vector<MetadataTag> table_tags;
	//! Top-level columns in order, at the snapshot the query reads
	vector<DuckLakeReadColumn> read_columns;
	//! Top-level column id -> its name at the latest snapshot
	unordered_map<idx_t, string> latest_column_names;
	//! Top-level column id -> the tags on it or on one of its nested fields
	unordered_map<idx_t, vector<MetadataTag>> column_tags;
};

//! The tags of a table or view of a DuckLake catalog
struct DuckLakeEntryTags {
	//! The names of the schema and of the entry, as the transaction sees them
	string schema;
	string name;
	//! Its names at the latest snapshot, which differ when it was renamed since; empty when it was dropped since
	string latest_schema;
	string latest_name;
	//! The tags on the entry at the latest snapshot
	vector<MetadataTag> tags;
};

class DuckLakeMetadata {
public:
	//! Whether the catalog is a DuckLake catalog
	static bool IsDuckLake(Catalog &catalog);
	//! Whether the catalog is the metadata catalog of a DuckLake catalog
	static bool IsMetadataCatalog(ClientContext &context, const string &catalog_name);
	//! The data path of a DuckLake catalog, as given to it (not normalized)
	static vector<string> GetDataPaths(ClientContext &context, AttachedDatabase &ducklake);
	//! The schemas, tables, data files and delete files that the metadata records at absolute paths, which may be
	//! outside the data path (files registered by ducklake_add_data_files where they were)
	static vector<string> GetRecordedPaths(ClientContext &context, AttachedDatabase &ducklake);
	//! Reads the tags of tables of one DuckLake catalog, in the order of the requests. A table read without an AT
	//! clause is found by its name at the snapshot of the transaction. Throws when the tags cannot be read
	static vector<DuckLakeTableTags> ReadTags(ClientContext &context, AttachedDatabase &ducklake,
	                                          const vector<DuckLakeTableRequest> &tables);
	//! Reads the tags of every table and view of one DuckLake catalog that the transaction sees. Throws when the tags
	//! cannot be read, which includes a transaction that changed the schema of the catalog (its schema version is not
	//! in the metadata yet)
	static vector<DuckLakeEntryTags> ReadEntryTags(ClientContext &context, AttachedDatabase &ducklake);
};

} // namespace duckdb
