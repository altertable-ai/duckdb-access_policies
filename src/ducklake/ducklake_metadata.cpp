#include "ducklake_metadata.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database_manager.hpp"
#include "policy_errors.hpp"

namespace duckdb {

bool DuckLakeMetadata::IsDuckLake(Catalog &catalog) {
	return !catalog.IsSystemCatalog() && catalog.GetCatalogType() == DUCKLAKE_CATALOG_TYPE;
}

//! An option given to ATTACH, by case-insensitive name
static optional<string> GetAttachOption(AttachedDatabase &database, const string &name) {
	for (auto &option : database.GetAttachOptions()) {
		if (StringUtil::CIEquals(option.first, name) && !option.second.IsNull()) {
			return option.second.ToString();
		}
	}
	return nullopt;
}

static string MetadataCatalogName(AttachedDatabase &ducklake) {
	auto name = GetAttachOption(ducklake, "metadata_catalog");
	return name ? *name : DUCKLAKE_METADATA_PREFIX + ducklake.GetName().GetIdentifierName();
}

bool DuckLakeMetadata::IsMetadataCatalog(ClientContext &context, const string &catalog_name) {
	if (StringUtil::StartsWith(StringUtil::Lower(catalog_name), DUCKLAKE_METADATA_PREFIX)) {
		return true;
	}
	for (auto &database : DatabaseManager::Get(context).GetDatabases(context)) {
		if (database->IsSystem() || !IsDuckLake(database->GetCatalog())) {
			continue;
		}
		if (StringUtil::CIEquals(MetadataCatalogName(*database), catalog_name)) {
			return true;
		}
	}
	return false;
}

//! The catalog and schema that hold the metadata tables of a DuckLake catalog, quoted
struct MetadataLocation {
	string catalog;
	string schema;

	string Prefix() const {
		return SQLQuotedIdentifier::ToString(catalog) + "." + SQLQuotedIdentifier::ToString(schema) + ".";
	}
};

static MetadataLocation GetMetadataLocation(ClientContext &context, AttachedDatabase &ducklake) {
	MetadataLocation location;
	location.catalog = MetadataCatalogName(ducklake);
	auto schema = GetAttachOption(ducklake, "metadata_schema");
	if (schema) {
		location.schema = *schema;
		return location;
	}
	auto metadata_catalog = Catalog::GetCatalogEntry(context, Identifier(location.catalog));
	if (!metadata_catalog) {
		throw InvalidInputException(PolicyError::Format("cannot find the metadata catalog \"%s\" of DuckLake catalog "
		                                                "\"%s\"",
		                                                location.catalog, ducklake.GetName().GetIdentifierName()));
	}
	auto default_schema = metadata_catalog->GetDefaultSchema();
	location.schema = default_schema ? default_schema->GetIdentifierName() : string(DEFAULT_SCHEMA);
	return location;
}

//! Runs a query on a connection of the extension's own, and calls `row` for every row of the result. The connection
//! has no policies, so the refusals that apply to the user's connection do not apply to it
static void InternalQuery(ClientContext &context, const string &sql, const string &what,
                          const std::function<void(DataChunk &chunk, idx_t row)> &row) {
	Connection connection(*context.db);
	auto result = connection.Query(sql);
	while (!result->HasError()) {
		auto chunk = result->Fetch();
		if (!chunk || chunk->size() == 0) {
			return;
		}
		for (idx_t i = 0; i < chunk->size(); i++) {
			row(*chunk, i);
		}
	}
	throw InvalidInputException(
	    PolicyError::Format("cannot read %s, so the query is refused: %s", what, result->GetError()));
}

vector<string> DuckLakeMetadata::GetDataPaths(ClientContext &context, AttachedDatabase &ducklake) {
	vector<string> result;
	auto option = GetAttachOption(ducklake, "data_path");
	if (option && !option->empty()) {
		result.push_back(*option);
	}
	auto name = ducklake.GetName().GetIdentifierName();
	auto sql = "SELECT data_path FROM ducklake_settings(" + SQLString::ToString(name) + ")";
	InternalQuery(context, sql, StringUtil::Format("the data path of DuckLake catalog \"%s\"", name),
	              [&](DataChunk &chunk, idx_t row) {
		              auto value = chunk.GetValue(0, row);
		              if (!value.IsNull() && !value.ToString().empty()) {
			              result.push_back(value.ToString());
		              }
	              });
	return result;
}

//===--------------------------------------------------------------------===//
// Tags
//===--------------------------------------------------------------------===//
// One row per request. `{metadata}` is the location of the metadata tables and `{requests}` the requested tables.
// A version of an entry is visible at snapshot s when begin_snapshot <= s < end_snapshot (end_snapshot NULL: still
// current). Comments are stored as tags named "comment": they are not tags for the policies.
static constexpr const char *READ_TAGS_SQL = R"(
WITH RECURSIVE
snapshots AS (FROM {metadata}ducklake_snapshot),
schemas AS (FROM {metadata}ducklake_schema),
tables AS (FROM {metadata}ducklake_table),
columns AS (FROM {metadata}ducklake_column),
table_tags AS (FROM {metadata}ducklake_tag WHERE key <> 'comment'),
column_tags AS (FROM {metadata}ducklake_column_tag WHERE key <> 'comment'),
latest AS (SELECT max(snapshot_id) AS snapshot_id FROM snapshots),
requests(request_id, schema_name, table_name, at_version, at_time) AS (VALUES {requests}),
-- the snapshot that each request reads
reads AS (
	SELECT request_id, schema_name, table_name,
		CASE WHEN at_version IS NOT NULL THEN at_version
		     WHEN at_time IS NOT NULL THEN (SELECT max(snapshot_id) FROM snapshots WHERE snapshot_time <= at_time)
		     ELSE (SELECT snapshot_id FROM latest) END AS snapshot_id
	FROM requests
),
-- the table that each request reads, by its name at that snapshot
read_tables AS (
	SELECT r.request_id, r.snapshot_id, t.table_id
	FROM reads r
	JOIN schemas s ON s.schema_name = r.schema_name
		AND s.begin_snapshot <= r.snapshot_id AND (s.end_snapshot IS NULL OR r.snapshot_id < s.end_snapshot)
	JOIN tables t ON t.schema_id = s.schema_id AND t.table_name = r.table_name
		AND t.begin_snapshot <= r.snapshot_id AND (t.end_snapshot IS NULL OR r.snapshot_id < t.end_snapshot)
),
-- every column of those tables, with the top-level column that contains it
column_parents AS (
	SELECT DISTINCT table_id, column_id, parent_column FROM columns WHERE table_id IN (SELECT table_id FROM read_tables)
),
column_roots(table_id, column_id, root_id) AS (
	SELECT table_id, column_id, column_id FROM column_parents WHERE parent_column IS NULL
	UNION
	SELECT p.table_id, p.column_id, r.root_id
	FROM column_parents p JOIN column_roots r ON r.table_id = p.table_id AND r.column_id = p.parent_column
)
SELECT
	r.request_id,
	rt.table_id IS NOT NULL AS found,
	(SELECT {'schema_name': s.schema_name, 'table_name': t.table_name}
	 FROM tables t, schemas s, latest
	 WHERE t.table_id = rt.table_id AND s.schema_id = t.schema_id
		AND t.begin_snapshot <= latest.snapshot_id AND (t.end_snapshot IS NULL OR latest.snapshot_id < t.end_snapshot)
		AND s.begin_snapshot <= latest.snapshot_id AND (s.end_snapshot IS NULL OR latest.snapshot_id < s.end_snapshot)
	) AS latest_name,
	(SELECT list({'key': g.key, 'value': g.value})
	 FROM table_tags g, latest
	 WHERE g.object_id = rt.table_id
		AND g.begin_snapshot <= latest.snapshot_id AND (g.end_snapshot IS NULL OR latest.snapshot_id < g.end_snapshot)
	) AS table_tags,
	(SELECT list({'column_id': c.column_id, 'column_name': c.column_name})
	 FROM columns c
	 WHERE c.table_id = rt.table_id AND c.parent_column IS NULL
		AND c.begin_snapshot <= rt.snapshot_id AND (c.end_snapshot IS NULL OR rt.snapshot_id < c.end_snapshot)
	) AS read_columns,
	(SELECT list({'column_id': c.column_id, 'column_name': c.column_name})
	 FROM columns c, latest
	 WHERE c.table_id = rt.table_id AND c.parent_column IS NULL
		AND c.begin_snapshot <= latest.snapshot_id AND (c.end_snapshot IS NULL OR latest.snapshot_id < c.end_snapshot)
	) AS latest_columns,
	(SELECT list({'key': g.key, 'value': g.value, 'column_id': coalesce(root.root_id, g.column_id)})
	 FROM column_tags g CROSS JOIN latest
	 LEFT JOIN column_roots root ON root.table_id = g.table_id AND root.column_id = g.column_id
	 WHERE g.table_id = rt.table_id
		AND g.begin_snapshot <= latest.snapshot_id AND (g.end_snapshot IS NULL OR latest.snapshot_id < g.end_snapshot)
	) AS column_tags
FROM reads r LEFT JOIN read_tables rt USING (request_id)
)";

//! A row of VALUES for the request: (request_id, schema_name, table_name, at_version, at_time)
static string RequestRow(AttachedDatabase &ducklake, idx_t index, const DuckLakeTableRequest &request) {
	string at_version = "NULL::BIGINT";
	string at_time = "NULL::TIMESTAMPTZ";
	if (request.version) {
		auto &version = *request.version;
		if (StringUtil::CIEquals(version.unit, "version")) {
			at_version = version.value.DefaultCastAs(LogicalType::BIGINT).ToSQLString();
		} else if (StringUtil::CIEquals(version.unit, "timestamp")) {
			at_time = version.value.DefaultCastAs(LogicalType::TIMESTAMP_TZ).ToSQLString();
		} else {
			throw NotImplementedException(PolicyError::Format("cannot enforce policies on a read of %s.%s.%s AT (%s)",
			                                                  ducklake.GetName().GetIdentifierName(), request.schema,
			                                                  request.table, version.unit));
		}
	}
	return StringUtil::Format("(%llu, %s, %s, %s, %s)", static_cast<uint64_t>(index),
	                          SQLString::ToString(request.schema), SQLString::ToString(request.table), at_version,
	                          at_time);
}

//! A tag from a {key, value, ...} struct
static MetadataTag DecodeTag(const Value &entry) {
	auto &fields = StructValue::GetChildren(entry);
	MetadataTag tag;
	tag.key = fields[0].ToString();
	if (!fields[1].IsNull()) {
		tag.value = fields[1].ToString();
	}
	return tag;
}

//! The entries of a list, which is NULL when it is empty
static const vector<Value> &ListEntries(const Value &list) {
	static const vector<Value> empty;
	return list.IsNull() ? empty : ListValue::GetChildren(list);
}

//! Calls `column` with the id and name of every column in a list of {column_id, column_name}
static void DecodeColumns(const Value &list, const std::function<void(idx_t id, const string &name)> &column) {
	for (auto &entry : ListEntries(list)) {
		auto &fields = StructValue::GetChildren(entry);
		column(fields[0].GetValue<idx_t>(), fields[1].ToString());
	}
}

static DuckLakeTableTags DecodeTable(DataChunk &chunk, idx_t row) {
	DuckLakeTableTags table;
	table.found = chunk.GetValue(1, row).GetValue<bool>();
	auto latest_name = chunk.GetValue(2, row);
	if (!latest_name.IsNull()) {
		auto &fields = StructValue::GetChildren(latest_name);
		table.latest_schema = fields[0].ToString();
		table.latest_table = fields[1].ToString();
	}
	auto table_tags = chunk.GetValue(3, row);
	for (auto &entry : ListEntries(table_tags)) {
		table.table_tags.push_back(DecodeTag(entry));
	}
	auto read_columns = chunk.GetValue(4, row);
	DecodeColumns(read_columns, [&](idx_t id, const string &name) { table.column_ids[name] = id; });
	auto latest_columns = chunk.GetValue(5, row);
	DecodeColumns(latest_columns, [&](idx_t id, const string &name) { table.latest_column_names[id] = name; });
	auto column_tags = chunk.GetValue(6, row);
	for (auto &entry : ListEntries(column_tags)) {
		auto column_id = StructValue::GetChildren(entry)[2].GetValue<idx_t>();
		table.column_tags[column_id].push_back(DecodeTag(entry));
	}
	return table;
}

vector<DuckLakeTableTags> DuckLakeMetadata::ReadTags(ClientContext &context, AttachedDatabase &ducklake,
                                                     const vector<DuckLakeTableRequest> &tables) {
	vector<DuckLakeTableTags> result(tables.size());
	if (tables.empty()) {
		return result;
	}
	vector<string> rows;
	for (idx_t i = 0; i < tables.size(); i++) {
		rows.push_back(RequestRow(ducklake, i, tables[i]));
	}
	auto sql = StringUtil::Replace(READ_TAGS_SQL, "{metadata}", GetMetadataLocation(context, ducklake).Prefix());
	sql = StringUtil::Replace(sql, "{requests}", StringUtil::Join(rows, ", "));

	auto catalog_name = ducklake.GetName().GetIdentifierName();
	InternalQuery(context, sql, StringUtil::Format("the tags of DuckLake catalog \"%s\"", catalog_name),
	              [&](DataChunk &chunk, idx_t row) {
		              auto request = chunk.GetValue(0, row).GetValue<idx_t>();
		              if (request >= tables.size()) {
			              throw InternalException(PolicyError::Format("unexpected row in the tags of DuckLake catalog "
			                                                          "\"%s\"",
			                                                          catalog_name));
		              }
		              result[request] = DecodeTable(chunk, row);
	              });
	return result;
}

} // namespace duckdb
