#include "ducklake_metadata.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database_manager.hpp"

namespace duckdb {

string DuckLakeTableRequest::Key() const {
	return schema + "\x1f" + table + "\x1f" + at_unit + "\x1f" + (at_value.IsNull() ? string() : at_value.ToString());
}

bool DuckLakeMetadata::IsDuckLake(Catalog &catalog) {
	return !catalog.IsSystemCatalog() && catalog.GetCatalogType() == DUCKLAKE_CATALOG_TYPE;
}

//! An option given to ATTACH, by case-insensitive name
static bool TryGetAttachOption(AttachedDatabase &database, const string &name, string &result) {
	for (auto &option : database.GetAttachOptions()) {
		if (StringUtil::CIEquals(option.first, name) && !option.second.IsNull()) {
			result = option.second.ToString();
			return true;
		}
	}
	return false;
}

static string MetadataCatalogName(AttachedDatabase &ducklake) {
	string name;
	if (TryGetAttachOption(ducklake, "metadata_catalog", name)) {
		return name;
	}
	return DUCKLAKE_METADATA_PREFIX + ducklake.GetName().GetIdentifierName();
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

void DuckLakeMetadata::GetMetadataLocation(ClientContext &context, AttachedDatabase &ducklake, string &catalog,
                                           string &schema) {
	catalog = MetadataCatalogName(ducklake);
	if (TryGetAttachOption(ducklake, "metadata_schema", schema)) {
		return;
	}
	auto metadata_catalog = Catalog::GetCatalogEntry(context, Identifier(catalog));
	if (!metadata_catalog) {
		throw InvalidInputException("access_policies: cannot find the metadata catalog \"%s\" of DuckLake catalog "
		                            "\"%s\"",
		                            catalog, ducklake.GetName().GetIdentifierName());
	}
	auto default_schema = metadata_catalog->GetDefaultSchema();
	schema = default_schema ? default_schema->GetIdentifierName() : string(DEFAULT_SCHEMA);
}

//! Runs a query on a connection of the extension's own. It has no policies, so the refusals that apply to the user's
//! connection do not apply to it
using QueryRows = vector<vector<Value>>;

static QueryRows InternalQuery(ClientContext &context, const string &sql, const string &what) {
	Connection connection(*context.db);
	auto result = connection.Query(sql);
	if (result->HasError()) {
		throw InvalidInputException("access_policies: cannot read %s, so the query is refused: %s", what,
		                            result->GetError());
	}
	QueryRows rows;
	while (true) {
		auto chunk = result->Fetch();
		if (!chunk || chunk->size() == 0) {
			break;
		}
		for (idx_t row = 0; row < chunk->size(); row++) {
			vector<Value> values;
			for (idx_t col = 0; col < chunk->ColumnCount(); col++) {
				values.push_back(chunk->GetValue(col, row));
			}
			rows.push_back(std::move(values));
		}
	}
	if (result->HasError()) {
		throw InvalidInputException("access_policies: cannot read %s, so the query is refused: %s", what,
		                            result->GetError());
	}
	return rows;
}

vector<string> DuckLakeMetadata::GetDataPaths(ClientContext &context, AttachedDatabase &ducklake) {
	vector<string> result;
	string option;
	if (TryGetAttachOption(ducklake, "data_path", option) && !option.empty()) {
		result.push_back(option);
	}
	auto name = ducklake.GetName().GetIdentifierName();
	auto sql = "SELECT data_path FROM ducklake_settings(" + SQLString::ToString(name) + ")";
	auto query_result =
	    InternalQuery(context, sql, StringUtil::Format("the data path of DuckLake catalog \"%s\"", name));
	for (auto &row : query_result) {
		auto &value = row[0];
		if (!value.IsNull() && !value.ToString().empty()) {
			result.push_back(value.ToString());
		}
	}
	return result;
}

static string Quote(const string &identifier) {
	return SQLQuotedIdentifier::ToString(identifier);
}

static string VisibleAt(const string &alias, const string &snapshot) {
	return StringUtil::Format("%s.begin_snapshot <= %s AND (%s.end_snapshot IS NULL OR %s < %s.end_snapshot)", alias,
	                          snapshot, alias, snapshot, alias);
}

unordered_map<string, DuckLakeTableTags> DuckLakeMetadata::ReadTags(ClientContext &context, AttachedDatabase &ducklake,
                                                                    const vector<DuckLakeTableRequest> &tables) {
	unordered_map<string, DuckLakeTableTags> result;
	if (tables.empty()) {
		return result;
	}
	string metadata_catalog, metadata_schema;
	GetMetadataLocation(context, ducklake, metadata_catalog, metadata_schema);
	auto m = Quote(metadata_catalog) + "." + Quote(metadata_schema) + ".";

	string values;
	for (idx_t i = 0; i < tables.size(); i++) {
		auto &request = tables[i];
		string at_version = "NULL::BIGINT";
		string at_time = "NULL::TIMESTAMPTZ";
		if (!request.at_unit.empty()) {
			auto unit = StringUtil::Lower(request.at_unit);
			if (unit == "version") {
				at_version = request.at_value.DefaultCastAs(LogicalType::BIGINT).ToSQLString();
			} else if (unit == "timestamp") {
				at_time = request.at_value.DefaultCastAs(LogicalType::TIMESTAMP_TZ).ToSQLString();
			} else {
				throw NotImplementedException("access_policies: cannot enforce policies on a read of %s.%s.%s AT (%s)",
				                              ducklake.GetName().GetIdentifierName(), request.schema, request.table,
				                              request.at_unit);
			}
		}
		if (!values.empty()) {
			values += ", ";
		}
		values +=
		    StringUtil::Format("(%llu, %s, %s, %s, %s)", static_cast<uint64_t>(i), SQLString::ToString(request.schema),
		                       SQLString::ToString(request.table), at_version, at_time);
	}

	auto latest_visible = [&](const string &alias) {
		return VisibleAt(alias, "latest.id");
	};
	auto read_visible = [&](const string &alias) {
		return VisibleAt(alias, "r.snap");
	};
	auto sql = StringUtil::Format(R"(
WITH latest AS (SELECT max(snapshot_id) AS id FROM %sducklake_snapshot),
req(req_id, schema_name, table_name, at_version, at_time) AS (VALUES %s),
r AS (
	SELECT req_id, schema_name, table_name,
		CASE WHEN at_version IS NOT NULL THEN at_version
		     WHEN at_time IS NOT NULL THEN (SELECT max(snapshot_id) FROM %sducklake_snapshot s WHERE s.snapshot_time <= req.at_time)
		     ELSE (SELECT id FROM latest) END AS snap
	FROM req
),
rt AS (
	SELECT r.req_id, t.table_id
	FROM r
	JOIN %sducklake_schema s ON s.schema_name = r.schema_name AND %s
	JOIN %sducklake_table t ON t.schema_id = s.schema_id AND t.table_name = r.table_name AND %s
)
SELECT 'table' AS kind, rt.req_id, NULL::BIGINT AS column_id, NULL::BIGINT AS parent_column, NULL::VARCHAR AS name, NULL::VARCHAR AS tag_key, NULL::VARCHAR AS tag_value
FROM rt
UNION ALL
SELECT 'read_column', rt.req_id, c.column_id, c.parent_column, c.column_name, NULL, NULL
FROM rt JOIN r USING (req_id) JOIN %sducklake_column c ON c.table_id = rt.table_id AND %s
UNION ALL
SELECT 'latest_column', rt.req_id, c.column_id, c.parent_column, c.column_name, NULL, NULL
FROM rt CROSS JOIN latest JOIN %sducklake_column c ON c.table_id = rt.table_id AND %s
UNION ALL
SELECT 'latest_name', rt.req_id, NULL, NULL, s.schema_name, t.table_name, NULL
FROM rt CROSS JOIN latest
JOIN %sducklake_table t ON t.table_id = rt.table_id AND %s
JOIN %sducklake_schema s ON s.schema_id = t.schema_id AND %s
UNION ALL
SELECT 'table_tag', rt.req_id, NULL, NULL, NULL, g.key, g.value
FROM rt CROSS JOIN latest JOIN %sducklake_tag g ON g.object_id = rt.table_id AND %s
WHERE g.key <> 'comment'
UNION ALL
SELECT 'column_tag', rt.req_id, g.column_id, NULL, NULL, g.key, g.value
FROM rt CROSS JOIN latest JOIN %sducklake_column_tag g ON g.table_id = rt.table_id AND %s
WHERE g.key <> 'comment'
)",
	                              m, values, m, m, read_visible("s"), m, read_visible("t"), m, read_visible("c"), m,
	                              latest_visible("c"), m, latest_visible("t"), m, latest_visible("s"), m,
	                              latest_visible("g"), m, latest_visible("g"));

	auto catalog_name = ducklake.GetName().GetIdentifierName();
	auto query_result =
	    InternalQuery(context, sql, StringUtil::Format("the tags of DuckLake catalog \"%s\"", catalog_name));

	struct ColumnNode {
		bool has_parent = false;
		idx_t parent = 0;
		string name;
	};
	vector<unordered_map<idx_t, ColumnNode>> read_columns(tables.size());
	vector<unordered_map<idx_t, ColumnNode>> latest_columns(tables.size());
	vector<vector<std::pair<idx_t, DuckLakeTag>>> column_tags(tables.size());
	vector<DuckLakeTableTags> tags(tables.size());

	for (auto &row : query_result) {
		auto kind = row[0].ToString();
		auto request = row[1].GetValue<idx_t>();
		if (request >= tables.size()) {
			throw InternalException("access_policies: unexpected row in the tags of DuckLake catalog \"%s\"",
			                        catalog_name);
		}
		auto &column_id = row[2];
		auto &parent = row[3];
		auto &name = row[4];
		auto &key = row[5];
		auto &value = row[6];
		auto &table = tags[request];
		if (kind == "table") {
			table.found = true;
		} else if (kind == "read_column" || kind == "latest_column") {
			ColumnNode node;
			node.has_parent = !parent.IsNull();
			node.parent = node.has_parent ? parent.GetValue<idx_t>() : 0;
			node.name = name.ToString();
			auto &columns = kind == "read_column" ? read_columns[request] : latest_columns[request];
			columns[column_id.GetValue<idx_t>()] = std::move(node);
		} else if (kind == "latest_name") {
			table.latest_schema = name.ToString();
			table.latest_table = key.ToString();
		} else {
			DuckLakeTag tag;
			tag.key = key.ToString();
			tag.has_value = !value.IsNull();
			tag.value = tag.has_value ? value.ToString() : string();
			if (kind == "table_tag") {
				table.table_tags.push_back(std::move(tag));
			} else {
				column_tags[request].emplace_back(column_id.GetValue<idx_t>(), std::move(tag));
			}
		}
	}

	for (idx_t i = 0; i < tables.size(); i++) {
		auto &table = tags[i];
		for (auto &entry : read_columns[i]) {
			if (!entry.second.has_parent) {
				table.column_ids[entry.second.name] = entry.first;
			}
		}
		for (auto &entry : latest_columns[i]) {
			if (!entry.second.has_parent) {
				table.latest_column_names[entry.first] = entry.second.name;
			}
		}
		// a tag on a nested field applies to the top-level column that contains it
		auto root_of = [&](idx_t column_id) {
			for (auto columns : {&read_columns[i], &latest_columns[i]}) {
				auto current = column_id;
				idx_t depth = 0;
				while (depth++ < 1000) {
					auto entry = columns->find(current);
					if (entry == columns->end()) {
						break;
					}
					if (!entry->second.has_parent) {
						return current;
					}
					current = entry->second.parent;
				}
			}
			return column_id;
		};
		for (auto &entry : column_tags[i]) {
			table.column_tags[root_of(entry.first)].push_back(entry.second);
		}
		result[tables[i].Key()] = std::move(table);
	}
	return result;
}

} // namespace duckdb
