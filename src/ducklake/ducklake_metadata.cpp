#include "ducklake_metadata.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_function_catalog_entry.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/prepared_statement.hpp"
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

//! The catalog and schema that hold the metadata tables of a DuckLake catalog, quoted
struct MetadataLocation {
	string catalog;
	string schema;

	string Prefix() const {
		return SQLQuotedIdentifier::ToString(catalog) + "." + SQLQuotedIdentifier::ToString(schema) + ".";
	}
};

static constexpr const char *SNAPSHOT_TABLE = "ducklake_snapshot";

[[noreturn]] static void RefuseMissingMetadata(AttachedDatabase &ducklake, const string &catalog) {
	throw PermissionException(PolicyError::Format(
	    "cannot find the metadata of DuckLake catalog \"%s\" in catalog \"%s\", so its policies cannot be checked "
	    "(give METADATA_CATALOG and METADATA_SCHEMA to ATTACH, not only in a secret)",
	    ducklake.GetName().GetIdentifierName(), catalog));
}

//! Where the metadata of a DuckLake catalog is, from its ATTACH options. DuckLake also takes them from a secret, which
//! is not recorded with the catalog: the location is refused unless it holds DuckLake metadata
static MetadataLocation GetMetadataLocation(ClientContext &context, AttachedDatabase &ducklake) {
	MetadataLocation location;
	location.catalog = MetadataCatalogName(ducklake);
	auto metadata_catalog = Catalog::GetCatalogEntry(context, Identifier(location.catalog));
	if (!metadata_catalog) {
		RefuseMissingMetadata(ducklake, location.catalog);
	}
	auto schema = GetAttachOption(ducklake, "metadata_schema");
	auto default_schema = metadata_catalog->GetDefaultSchema();
	if (!schema && !default_schema) {
		RefuseMissingMetadata(ducklake, location.catalog);
	}
	location.schema = schema ? *schema : default_schema->GetIdentifierName();
	QualifiedName snapshot_table(Identifier(location.catalog), Identifier(location.schema), Identifier(SNAPSHOT_TABLE));
	if (!Catalog::GetEntry(context, EntryLookupInfo(CatalogType::TABLE_ENTRY, snapshot_table),
	                       OnEntryNotFound::RETURN_NULL)) {
		RefuseMissingMetadata(ducklake, location.catalog);
	}
	return location;
}

bool DuckLakeMetadata::IsMetadataCatalog(ClientContext &context, const string &catalog_name) {
	if (StringUtil::StartsWith(StringUtil::Lower(catalog_name), DUCKLAKE_METADATA_PREFIX)) {
		return true;
	}
	for (auto &database : DatabaseManager::Get(context).GetDatabases(context)) {
		if (!database->IsSystem() && IsDuckLake(database->GetCatalog()) &&
		    StringUtil::CIEquals(MetadataCatalogName(*database), catalog_name)) {
			return true;
		}
	}
	// a metadata catalog named elsewhere (in a secret) is told by what it holds
	auto catalog = Catalog::GetCatalogEntry(context, Identifier(catalog_name));
	if (!catalog || catalog->IsSystemCatalog() || IsDuckLake(*catalog)) {
		return false;
	}
	// the schemas are listed first: looking an entry up while they are scanned would wait on the scan
	vector<Identifier> schemas;
	catalog->ScanSchemas(context, [&](SchemaCatalogEntry &schema) { schemas.push_back(schema.name); });
	for (auto &schema : schemas) {
		QualifiedName snapshot_table(Identifier(catalog_name), schema, Identifier(SNAPSHOT_TABLE));
		if (Catalog::GetEntry(context, EntryLookupInfo(CatalogType::TABLE_ENTRY, snapshot_table),
		                      OnEntryNotFound::RETURN_NULL)) {
			return true;
		}
	}
	return false;
}

//! The connection of the extension's own that reads the metadata for a session. It has no policies, so the refusals
//! that apply to the session do not apply to it. It is kept with the session, so that reads do not each open one.
//!
//! Nothing that a session can create or set reaches its SQL: names resolve to built-in functions before the macros
//! of the default database (which every connection can create), and the SQL spells out what global settings could
//! change (sort orders, binary collation, no division), so the connection only sets its search path. That setting
//! can be changed under lock_configuration, which hosts set before handing sessions over.
class InternalConnection : public ClientContextState {
public:
	explicit InternalConnection(DatabaseInstance &db) : connection(db) {
		auto result = connection.Query("SET SESSION search_path = 'system.main'");
		if (result->HasError()) {
			throw InternalException(
			    PolicyError::Format("cannot set the search path of the metadata connection: %s", result->GetError()));
		}
	}

	static Connection &Get(ClientContext &context) {
		return context.registered_state
		    ->GetOrCreate<InternalConnection>("access_policies_internal_connection", *context.db)
		    ->connection;
	}

private:
	Connection connection;
};

//! A row of a query result, whose columns are read by name
class ResultRow {
public:
	ResultRow(const vector<Identifier> &names_p, DataChunk &chunk_p, idx_t row_p)
	    : names(names_p), chunk(chunk_p), row(row_p) {
	}

	Value Get(const string &name) const {
		for (idx_t i = 0; i < names.size(); i++) {
			if (names[i].GetIdentifierName() == name) {
				return chunk.GetValue(i, row);
			}
		}
		throw InternalException(PolicyError::Format("unexpected metadata query result: no column \"%s\"", name));
	}

private:
	const vector<Identifier> &names;
	DataChunk &chunk;
	idx_t row;
};

//! A field of a struct value, by name
static const Value &Field(const Value &value, const string &name) {
	auto &fields = StructType::GetChildTypes(value.type());
	for (idx_t i = 0; i < fields.size(); i++) {
		if (fields[i].first == name) {
			return StructValue::GetChildren(value)[i];
		}
	}
	throw InternalException(PolicyError::Format("unexpected metadata query result: no field \"%s\"", name));
}

//! Runs a query on the internal connection and calls `row` for every row of the result
static void InternalQuery(ClientContext &context, const string &sql, vector<Value> parameters, const string &what,
                          const std::function<void(const ResultRow &row)> &row) {
	auto refuse = [&](const string &error) {
		throw InvalidInputException(PolicyError::Format("cannot read %s, so the query is refused: %s", what, error));
	};
	auto statement = InternalConnection::Get(context).Prepare(sql);
	if (statement->HasError()) {
		refuse(statement->GetError());
	}
	auto result = statement->Execute(parameters);
	while (!result->HasError()) {
		auto chunk = result->Fetch();
		if (!chunk || chunk->size() == 0) {
			return;
		}
		for (idx_t i = 0; i < chunk->size(); i++) {
			row(ResultRow(result->GetNames(), *chunk, i));
		}
	}
	refuse(result->GetError());
}

//! Runs a query that returns one column of paths, and returns the paths that are not empty
static vector<string> QueryPaths(ClientContext &context, const string &sql, const string &what) {
	vector<string> result;
	InternalQuery(context, sql, {}, what, [&](const ResultRow &row) {
		auto value = row.Get("path");
		if (!value.IsNull() && !value.ToString().empty()) {
			result.push_back(value.ToString());
		}
	});
	return result;
}

vector<string> DuckLakeMetadata::GetDataPaths(ClientContext &context, AttachedDatabase &ducklake) {
	vector<string> result;
	auto option = GetAttachOption(ducklake, "data_path");
	if (option && !option->empty()) {
		result.push_back(*option);
	}
	auto name = ducklake.GetName().GetIdentifierName();
	auto settings =
	    QueryPaths(context, "SELECT data_path AS path FROM ducklake_settings(" + SQLString::ToString(name) + ")",
	               StringUtil::Format("the data path of DuckLake catalog \"%s\"", name));
	result.insert(result.end(), settings.begin(), settings.end());
	return result;
}

vector<string> DuckLakeMetadata::GetRecordedPaths(ClientContext &context, AttachedDatabase &ducklake) {
	// files that later snapshots removed stay on disk until they are cleaned up, so every version counts
	auto prefix = GetMetadataLocation(context, ducklake).Prefix();
	vector<string> queries;
	for (auto table : {"ducklake_schema", "ducklake_table", "ducklake_data_file", "ducklake_delete_file"}) {
		queries.push_back(StringUtil::Format("SELECT path FROM %s%s WHERE NOT path_is_relative", prefix, table));
	}
	// UNION ALL: deduplicating would compare the paths with the global collation, which may ignore case
	return QueryPaths(context, StringUtil::Join(queries, " UNION ALL "),
	                  StringUtil::Format("the paths outside the data path of DuckLake catalog \"%s\"",
	                                     ducklake.GetName().GetIdentifierName()));
}

//===--------------------------------------------------------------------===//
// Tags
//===--------------------------------------------------------------------===//
TableVersion TableVersion::Parse(ClientContext &context, const string &unit, const Value &value,
                                 const string &table_name) {
	if (StringUtil::CIEquals(unit, "version")) {
		return {VersionUnit::VERSION, value.DefaultCastAs(LogicalType::BIGINT)};
	}
	if (StringUtil::CIEquals(unit, "timestamp")) {
		return {VersionUnit::TIMESTAMP, value.CastAs(context, LogicalType::TIMESTAMP_TZ)};
	}
	throw NotImplementedException(
	    PolicyError::Format("cannot enforce policies on a read of %s AT (%s)", table_name, unit));
}

bool TableVersion::operator==(const TableVersion &other) const {
	return unit == other.unit && Value::NotDistinctFrom(value, other.value);
}

//! The type of a request, given to READ_TAGS_SQL as a list
static LogicalType RequestType() {
	child_list_t<LogicalType> fields {{"request_id", LogicalType::UBIGINT},
	                                  {"schema_name", LogicalType::VARCHAR},
	                                  {"table_name", LogicalType::VARCHAR},
	                                  {"at_version", LogicalType::BIGINT},
	                                  {"at_time", LogicalType::TIMESTAMP_TZ}};
	return LogicalType::STRUCT(std::move(fields));
}

static Value RequestValue(idx_t index, const DuckLakeTableRequest &request) {
	Value at_version(LogicalType::BIGINT);
	Value at_time(LogicalType::TIMESTAMP_TZ);
	if (request.version) {
		switch (request.version->unit) {
		case VersionUnit::VERSION:
			at_version = request.version->value;
			break;
		case VersionUnit::TIMESTAMP:
			at_time = request.version->value;
			break;
		}
	}
	return Value::STRUCT(RequestType(), {Value::UBIGINT(index), Value(request.schema), Value(request.table),
	                                     std::move(at_version), std::move(at_time)});
}

//! A common table expression that reads a metadata table of the catalog
struct MetadataCTE {
	const char *name;
	const char *metadata_table;
	//! comments are stored as tags named "comment": they are not tags for the policies
	bool tags;
};

//! The common table expressions `ctes`, over the metadata tables of `ducklake`
static string MetadataCTEs(ClientContext &context, AttachedDatabase &ducklake, const vector<MetadataCTE> &ctes) {
	auto prefix = GetMetadataLocation(context, ducklake).Prefix();
	string result;
	for (auto &cte : ctes) {
		result += StringUtil::Format("%s AS (FROM %s%s%s),\n", cte.name, prefix, cte.metadata_table,
		                             cte.tags ? " WHERE key COLLATE \"binary\" <> 'comment'" : "");
	}
	return result;
}

//! The common table expressions that READ_TAGS_SQL reads: the metadata tables of the catalog, and the requests ($2)
static string ReadTagsInputs(ClientContext &context, AttachedDatabase &ducklake) {
	return MetadataCTEs(context, ducklake,
	                    {{"snapshots", "ducklake_snapshot", false},
	                     {"schemas", "ducklake_schema", false},
	                     {"tables", "ducklake_table", false},
	                     {"columns", "ducklake_column", false},
	                     {"table_tags", "ducklake_tag", true},
	                     {"column_tags", "ducklake_column_tag", true}}) +
	       StringUtil::Format("requests AS (SELECT unnest($2::%s[], recursive := true)),\n", RequestType().ToString());
}

// One row per request. $1 is the snapshot the transaction reads, as DuckLake reports it, or NULL when the transaction
// changed the schema: a table read without an AT clause is found by its name at that snapshot.
//
// DuckLake reads AT a timestamp the latest snapshot by time at or before it, among the snapshots committed when the
// transaction started; which those are is not in the metadata. The read is resolved at the last snapshot at or before
// the timestamp, and only when every snapshot DuckLake could pick has the same tables and columns: snapshot times
// increase with snapshot ids, the transaction changed no schema, and the snapshot has no later schema version than the
// one the transaction reads. Otherwise the read is refused. AT a version needs none of this: DuckLake reads that
// snapshot, or fails.
//
// A version of an entry is visible at snapshot s when begin_snapshot <= s < end_snapshot (end_snapshot NULL: still
// current).
//
// Names are compared with COLLATE "binary" and sort orders are written out, so global settings (default_collation,
// default_order, default_null_order) can't change which table or columns are found.
static constexpr const char *READ_TAGS_SQL = R"(
latest AS (SELECT max(snapshot_id) AS snapshot_id FROM snapshots),
-- the snapshot the transaction reads; none when it changed the schema
transaction_snapshot AS (SELECT snapshot_id, schema_version FROM snapshots WHERE snapshot_id = $1),
-- whether snapshot times strictly increase with snapshot ids
ordered AS (
	SELECT coalesce(bool_and(snapshot_time > previous), true) AS increasing
	FROM (SELECT snapshot_time::TIMESTAMPTZ AS snapshot_time,
	             lag(snapshot_time::TIMESTAMPTZ) OVER (ORDER BY snapshot_id ASC NULLS LAST) AS previous
	      FROM snapshots)
),
-- the snapshot that each request reads
picks AS (
	SELECT request_id, schema_name, table_name, at_time IS NOT NULL AS by_time,
		CASE WHEN at_version IS NOT NULL THEN at_version
		     WHEN at_time IS NOT NULL THEN (SELECT max(snapshot_id) FROM snapshots
		                                    WHERE snapshot_time::TIMESTAMPTZ <= at_time)
		     ELSE (SELECT snapshot_id FROM transaction_snapshot) END AS snapshot_id
	FROM requests
),
reads AS (
	SELECT p.request_id, p.schema_name, p.table_name, p.snapshot_id,
		p.by_time AND p.snapshot_id IS NOT NULL AND NOT (
			(SELECT increasing FROM ordered)
			AND EXISTS (SELECT 1 FROM transaction_snapshot)
			AND (SELECT schema_version FROM snapshots WHERE snapshot_id = p.snapshot_id)
			    <= (SELECT schema_version FROM transaction_snapshot)
		) AS ambiguous
	FROM picks p
),
-- the table that each request reads, by its name at that snapshot
read_tables AS (
	SELECT r.request_id, r.snapshot_id, t.table_id
	FROM reads r
	JOIN schemas s ON s.schema_name COLLATE "binary" = r.schema_name
		AND s.begin_snapshot <= r.snapshot_id AND (s.end_snapshot IS NULL OR r.snapshot_id < s.end_snapshot)
	JOIN tables t ON t.schema_id = s.schema_id AND t.table_name COLLATE "binary" = r.table_name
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
	r.ambiguous AS snapshot_ambiguous,
	r.snapshot_id IS NOT NULL AS snapshot_found,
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
	(SELECT list({'column_id': c.column_id, 'column_name': c.column_name} ORDER BY c.column_order ASC NULLS LAST)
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

//! A tag from a {key, value, ...} struct
static MetadataTag DecodeTag(const Value &entry) {
	MetadataTag tag;
	tag.key = Field(entry, "key").ToString();
	auto &value = Field(entry, "value");
	if (!value.IsNull()) {
		tag.value = value.ToString();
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
		column(Field(entry, "column_id").GetValue<idx_t>(), Field(entry, "column_name").ToString());
	}
}

static DuckLakeTableTags DecodeTable(const ResultRow &row) {
	DuckLakeTableTags table;
	auto latest_name = row.Get("latest_name");
	if (row.Get("snapshot_ambiguous").GetValue<bool>()) {
		table.status = DuckLakeTableStatus::SNAPSHOT_AMBIGUOUS;
	} else if (!row.Get("snapshot_found").GetValue<bool>()) {
		table.status = DuckLakeTableStatus::SNAPSHOT_MISSING;
	} else if (!row.Get("found").GetValue<bool>()) {
		table.status = DuckLakeTableStatus::TABLE_MISSING;
	} else if (latest_name.IsNull()) {
		table.status = DuckLakeTableStatus::DROPPED_SINCE;
	} else {
		table.status = DuckLakeTableStatus::FOUND;
		table.latest_schema = Field(latest_name, "schema_name").ToString();
		table.latest_table = Field(latest_name, "table_name").ToString();
	}
	auto table_tags = row.Get("table_tags");
	for (auto &entry : ListEntries(table_tags)) {
		table.table_tags.push_back(DecodeTag(entry));
	}
	DecodeColumns(row.Get("read_columns"), [&](idx_t id, const string &name) {
		table.read_columns.push_back({id, name});
	});
	DecodeColumns(row.Get("latest_columns"),
	              [&](idx_t id, const string &name) { table.latest_column_names[id] = name; });
	auto column_tags = row.Get("column_tags");
	for (auto &entry : ListEntries(column_tags)) {
		table.column_tags[Field(entry, "column_id").GetValue<idx_t>()].push_back(DecodeTag(entry));
	}
	return table;
}

//! The snapshot that the session's transaction reads in a DuckLake catalog, as DuckLake's own
//! ducklake_current_snapshot(catalog) returns it. Its callbacks are called directly, as the session is binding a
//! statement and can't run a query of its own.
static idx_t CurrentSnapshot(ClientContext &context, AttachedDatabase &ducklake) {
	auto refuse = [&](const string &reason) -> InvalidInputException {
		return InvalidInputException(PolicyError::Format("cannot find the snapshot that the transaction reads in "
		                                                 "DuckLake catalog \"%s\", so the query is refused: %s",
		                                                 ducklake.GetName().GetIdentifierName(), reason));
	};
	QualifiedName function_name(Identifier(SYSTEM_CATALOG), Identifier(DEFAULT_SCHEMA),
	                            Identifier("ducklake_current_snapshot"));
	auto entry = Catalog::GetEntry(context, EntryLookupInfo(CatalogType::TABLE_FUNCTION_ENTRY, function_name),
	                               OnEntryNotFound::RETURN_NULL);
	if (!entry) {
		throw refuse("ducklake_current_snapshot is not loaded");
	}
	auto &overloads = entry->Cast<TableFunctionCatalogEntry>().functions.functions;
	if (overloads.size() != 1) {
		throw refuse("ducklake_current_snapshot is not the function it is expected to be");
	}
	auto &function = *overloads[0];

	vector<Value> inputs {Value(ducklake.GetName().GetIdentifierName())};
	named_argument_map_t named_parameters;
	vector<LogicalType> input_table_types;
	vector<Identifier> input_table_names;
	TableFunctionRef empty_ref;
	BoundTableFunction bound_function(function);
	TableFunctionBindInput bind_input(inputs, named_parameters, input_table_types, input_table_names,
	                                  function.function_info.get(), nullptr, bound_function, empty_ref);
	vector<LogicalType> types;
	vector<Identifier> names;
	auto bind_data = function.bind(context, bind_input, types, names);
	if (types.size() != 1 || types[0].id() != LogicalTypeId::UBIGINT || function.init_local) {
		throw refuse("ducklake_current_snapshot is not the function it is expected to be");
	}

	vector<column_t> column_ids {0};
	vector<idx_t> projection_ids;
	TableFunctionInitInput init_input(bind_data.get(), column_ids, projection_ids, nullptr);
	auto global_state = function.init_global ? function.init_global(context, init_input) : nullptr;
	DataChunk chunk;
	chunk.Initialize(Allocator::Get(context), types);
	TableFunctionInput function_input(bind_data.get(), nullptr, global_state.get());
	function.function(context, function_input, chunk);
	if (chunk.size() != 1 || chunk.GetValue(0, 0).IsNull()) {
		throw refuse("ducklake_current_snapshot did not return one snapshot");
	}
	return chunk.GetValue(0, 0).GetValue<uint64_t>();
}

//! $1 of READ_TAGS_SQL: the snapshot that the transaction reads. A catalog whose tags are read (one a policy can match)
//! must be attached read-only: a transaction that changed its schema reads tables the metadata doesn't describe, which
//! only read-only excludes.
static Value TransactionSnapshotParameter(ClientContext &context, AttachedDatabase &ducklake) {
	if (!ducklake.IsReadOnly()) {
		throw PermissionException(PolicyError::Format(
		    "the tables of DuckLake catalog \"%s\" cannot be read while policies are set: a policy can match the "
		    "catalog, which is attached read-write, and its tags can only be checked when it is attached read-only "
		    "(ATTACH ... (READ_ONLY))",
		    ducklake.GetName().GetIdentifierName()));
	}
	return Value::BIGINT(NumericCast<int64_t>(CurrentSnapshot(context, ducklake)));
}

vector<DuckLakeTableTags> DuckLakeMetadata::ReadTags(ClientContext &context, AttachedDatabase &ducklake,
                                                     const vector<DuckLakeTableRequest> &tables) {
	vector<DuckLakeTableTags> result(tables.size());
	if (tables.empty()) {
		return result;
	}
	vector<Value> requests;
	for (idx_t i = 0; i < tables.size(); i++) {
		requests.push_back(RequestValue(i, tables[i]));
	}
	vector<Value> parameters {TransactionSnapshotParameter(context, ducklake),
	                          Value::LIST(RequestType(), std::move(requests))};

	auto sql = "WITH RECURSIVE\n" + ReadTagsInputs(context, ducklake) + READ_TAGS_SQL;
	auto catalog_name = ducklake.GetName().GetIdentifierName();
	InternalQuery(context, sql, std::move(parameters),
	              StringUtil::Format("the tags of DuckLake catalog \"%s\"", catalog_name), [&](const ResultRow &row) {
		              auto request = row.Get("request_id").GetValue<idx_t>();
		              if (request >= tables.size()) {
			              throw InternalException(PolicyError::Format("unexpected row in the tags of DuckLake catalog "
			                                                          "\"%s\"",
			                                                          catalog_name));
		              }
		              result[request] = DecodeTable(row);
	              });
	return result;
}

// One row per table and view that the transaction sees ($1 is the snapshot it reads, as DuckLake reports it), with its
// names and the tags on it at the latest snapshot (no names when it was dropped since). When the metadata has no such
// snapshot, a single row says so. Table and view ids are drawn from the same sequence
static constexpr const char *READ_ENTRY_TAGS_SQL = R"(
latest AS (SELECT max(snapshot_id) AS snapshot_id FROM snapshots),
current_snapshot AS (SELECT max(snapshot_id) AS snapshot_id FROM snapshots WHERE snapshot_id = $1),
entries AS (
	SELECT table_id AS object_id, schema_id, table_name AS entry_name, begin_snapshot, end_snapshot FROM tables
	UNION ALL
	SELECT view_id, schema_id, view_name, begin_snapshot, end_snapshot FROM views
),
latest_entries AS (
	SELECT e.object_id, s.schema_name, e.entry_name
	FROM latest l
	JOIN entries e ON e.begin_snapshot <= l.snapshot_id AND (e.end_snapshot IS NULL OR l.snapshot_id < e.end_snapshot)
	JOIN schemas s ON s.schema_id = e.schema_id
		AND s.begin_snapshot <= l.snapshot_id AND (s.end_snapshot IS NULL OR l.snapshot_id < s.end_snapshot)
)
SELECT true AS snapshot_found, s.schema_name, e.entry_name,
	(SELECT list({'key': g.key, 'value': g.value}) FROM entry_tags g, latest
	 WHERE g.object_id = e.object_id
		AND g.begin_snapshot <= latest.snapshot_id AND (g.end_snapshot IS NULL OR latest.snapshot_id < g.end_snapshot)
	) AS entry_tags,
	le.schema_name AS latest_schema_name, le.entry_name AS latest_entry_name
FROM current_snapshot c
JOIN entries e ON e.begin_snapshot <= c.snapshot_id AND (e.end_snapshot IS NULL OR c.snapshot_id < e.end_snapshot)
JOIN schemas s ON s.schema_id = e.schema_id
	AND s.begin_snapshot <= c.snapshot_id AND (s.end_snapshot IS NULL OR c.snapshot_id < s.end_snapshot)
LEFT JOIN latest_entries le ON le.object_id = e.object_id
UNION ALL
SELECT false, NULL, NULL, NULL, NULL, NULL FROM current_snapshot WHERE snapshot_id IS NULL
)";

vector<DuckLakeEntryTags> DuckLakeMetadata::ReadEntryTags(ClientContext &context, AttachedDatabase &ducklake) {
	auto sql = "WITH " +
	           MetadataCTEs(context, ducklake,
	                        {{"snapshots", "ducklake_snapshot", false},
	                         {"schemas", "ducklake_schema", false},
	                         {"tables", "ducklake_table", false},
	                         {"views", "ducklake_view", false},
	                         {"entry_tags", "ducklake_tag", true}}) +
	           READ_ENTRY_TAGS_SQL;
	vector<Value> parameters {TransactionSnapshotParameter(context, ducklake)};
	auto catalog_name = ducklake.GetName().GetIdentifierName();
	auto what = StringUtil::Format("the tags of DuckLake catalog \"%s\"", catalog_name);
	vector<DuckLakeEntryTags> result;
	InternalQuery(context, sql, std::move(parameters), what, [&](const ResultRow &row) {
		if (!row.Get("snapshot_found").GetValue<bool>()) {
			throw InvalidInputException(PolicyError::Format(
			    "cannot read %s: the snapshot that the transaction reads is not in its metadata", what));
		}
		DuckLakeEntryTags entry;
		entry.schema = row.Get("schema_name").ToString();
		entry.name = row.Get("entry_name").ToString();
		auto latest_schema = row.Get("latest_schema_name");
		auto latest_name = row.Get("latest_entry_name");
		if (!latest_schema.IsNull() && !latest_name.IsNull()) {
			entry.latest_schema = latest_schema.ToString();
			entry.latest_name = latest_name.ToString();
		}
		auto tags = row.Get("entry_tags");
		for (auto &tag : ListEntries(tags)) {
			entry.tags.push_back(DecodeTag(tag));
		}
		result.push_back(std::move(entry));
	});
	return result;
}

} // namespace duckdb
