#include "function_rules.hpp"

#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "enforcement_context.hpp"
#include "path_guard.hpp"
#include "policy_errors.hpp"
#include "rules_listing.hpp"
#include "upstream_compat.hpp"
#include "visibility_rules.hpp"

namespace duckdb {

namespace {

enum class FunctionKind : uint8_t { TABLE, PRAGMA, SCALAR };

constexpr const char *ROWS_REASON = "it returns rows of tables without applying the policies";
constexpr const char *FILES_REASON = "it exposes the data files of tables, which bypass the policies";
constexpr const char *MAINTENANCE_REASON = "it rewrites or removes the data of tables";
constexpr const char *STATISTICS_REASON = "it returns the minimum and maximum values stored in each column segment";
constexpr const char *SQL_REASON = "it runs SQL in a connection of its own, which has no policies";
constexpr const char *LOGS_REASON = "the logs are shared by every connection of the database, and hold their queries";
constexpr const char *SHARED_STATE_REASON = "it changes how every connection of the database works";
constexpr const char *EXTERNAL_RESOURCE_REASON = "the policies cannot be checked against external resources";
constexpr const char *SNAPSHOT_TAGS_REASON = "it changes the snapshot tags of a DuckLake catalog";
constexpr const char *UNKNOWN_REASON = "it is not known to be safe";

// why `visible` refuses a function
constexpr const char *VISIBLE_CATALOGS_REASON = "it counts the attached databases, some of which are not visible";
constexpr const char *VISIBLE_FILES_REASON =
    "it lists files that hold the data of objects, some of which are not visible";
constexpr const char *VISIBLE_SECRETS_REASON =
    "it lists the scopes of secrets, which name the paths of data that is not visible";
constexpr const char *VISIBLE_SNAPSHOTS_REASON = "it lists the names of changed objects, some of which are not visible";
constexpr const char *VISIBLE_OPTIONS_REASON =
    "it lists the names of the schemas and tables that options are set for, some of which are not visible";

//===--------------------------------------------------------------------===//
// How `visible` applies
//===--------------------------------------------------------------------===//
VisibleRule Listing(vector<ListingNames> names, const char *schema_oid = nullptr) {
	VisibleRule rule;
	rule.kind = VisibleRuleKind::LISTING;
	rule.listing.names = std::move(names);
	rule.listing.schema_oid = schema_oid;
	return rule;
}

VisibleRule Listing(ListingRule listing) {
	VisibleRule rule;
	rule.kind = VisibleRuleKind::LISTING;
	rule.listing = std::move(listing);
	return rule;
}

VisibleRule TypeArgument() {
	VisibleRule rule;
	rule.kind = VisibleRuleKind::TYPE_ARGUMENT;
	return rule;
}

VisibleRule SequenceArgument() {
	VisibleRule rule;
	rule.kind = VisibleRuleKind::SEQUENCE_ARGUMENT;
	return rule;
}

VisibleRule NameArgument() {
	VisibleRule rule;
	rule.kind = VisibleRuleKind::NAME_ARGUMENT;
	return rule;
}

//! A catalog looked up as DuckDB (`error` CATALOG) or DuckLake does. With `whole_catalog_reason`, refused unless the
//! whole catalog is visible
VisibleRule CatalogArgument(UpstreamCompat::CatalogFunctionError error, const char *whole_catalog_reason) {
	VisibleRule rule;
	rule.kind = VisibleRuleKind::CATALOG_ARGUMENT;
	rule.catalog_error = error;
	rule.whole_catalog_reason = whole_catalog_reason;
	return rule;
}

VisibleRule CatalogArgument() {
	return CatalogArgument(UpstreamCompat::CatalogFunctionError::CATALOG, nullptr);
}

VisibleRule DuckLakeCatalogArgument(const char *whole_catalog_reason = nullptr) {
	return CatalogArgument(UpstreamCompat::CatalogFunctionError::DUCKLAKE, whole_catalog_reason);
}

VisibleRule RefusedWhenVisible(const char *reason) {
	VisibleRule rule;
	rule.kind = VisibleRuleKind::REFUSED;
	rule.refusal = reason;
	return rule;
}

//===--------------------------------------------------------------------===//
// Function rules
//===--------------------------------------------------------------------===//
FunctionRule Refused(const char *reason) {
	return {FunctionAccess::REFUSED, reason, VisibleRule()};
}
FunctionRule Allowed(VisibleRule visible = VisibleRule()) {
	return {FunctionAccess::ALLOWED, nullptr, std::move(visible)};
}
FunctionRule CheckPaths(VisibleRule visible = VisibleRule()) {
	return {FunctionAccess::CHECK_PATHS, nullptr, std::move(visible)};
}

ListingRule TypesListing() {
	ListingRule listing;
	listing.names = {{"database_name", "schema_name", "type_name"}};
	listing.schema_oid = "schema_oid";
	listing.built_in_types = BuiltInTypeColumns {"internal", "type_oid", "logical_type"};
	return listing;
}

ListingRule DependenciesListing() {
	ListingRule listing;
	listing.entry_oids = {"objid", "refobjid"};
	return listing;
}

//! The rules of the table and pragma functions of this build, by name. Any other one is refused
const case_insensitive_map_t<FunctionRule> &TableRules() {
	static const case_insensitive_map_t<FunctionRule> rules {
	    // rows, files and statistics of tables
	    {"ducklake_scan", Refused(ROWS_REASON)},
	    {"ducklake_table_insertions", Refused(ROWS_REASON)},
	    {"ducklake_table_deletions", Refused(ROWS_REASON)},
	    {"duckdb_table_sample", Refused(ROWS_REASON)},
	    {"seq_scan", Refused(ROWS_REASON)},
	    {"ducklake_list_files", Refused(FILES_REASON)},
	    {"ducklake_table_info", Refused(FILES_REASON)},
	    {"ducklake_add_data_files", Refused("it adds data files to a table")},
	    {"pragma_storage_info", Refused(STATISTICS_REASON)},
	    {"storage_info", Refused(STATISTICS_REASON)},
	    // maintenance (a checkpoint of a DuckLake catalog runs its maintenance)
	    {"ducklake_merge_adjacent_files", Refused(MAINTENANCE_REASON)},
	    {"ducklake_rewrite_data_files", Refused(MAINTENANCE_REASON)},
	    {"ducklake_cleanup_old_files", Refused(MAINTENANCE_REASON)},
	    {"ducklake_delete_orphaned_files", Refused(MAINTENANCE_REASON)},
	    {"ducklake_expire_snapshots", Refused(MAINTENANCE_REASON)},
	    {"ducklake_flush_inlined_data", Refused(MAINTENANCE_REASON)},
	    {"checkpoint", Refused(MAINTENANCE_REASON)},
	    {"force_checkpoint", Refused(MAINTENANCE_REASON)},
	    {"ducklake_set_option", Refused("it changes the options of a DuckLake catalog, such as its data path")},
	    {"ducklake_commit", Refused("it commits to the metadata of a DuckLake catalog directly")},
	    // snapshot tags (Altertable's DuckLake fork)
	    {"ducklake_create_tag", Refused(SNAPSHOT_TAGS_REASON)},
	    {"ducklake_replace_tag", Refused(SNAPSHOT_TAGS_REASON)},
	    {"ducklake_drop_tag", Refused(SNAPSHOT_TAGS_REASON)},
	    // SQL that runs without the policies, and state shared with other connections
	    {"json_execute_serialized_sql", Refused(SQL_REASON)},
	    {"duckdb_logs", Refused(LOGS_REASON)},
	    {"duckdb_log_contexts", Refused(LOGS_REASON)},
	    {"enable_logging", Refused(LOGS_REASON)},
	    {"disable_logging", Refused(LOGS_REASON)},
	    {"truncate_duckdb_logs", Refused(LOGS_REASON)},
	    {"duckdb_live_query_metrics", Refused("it shows the queries that other connections run")},
	    {"shell_history", Refused("it reads the history of the shell, which holds the queries of other users")},
	    {"arrow_scan", Refused("it reads memory at an address it is given")},
	    {"arrow_scan_dumb", Refused("it reads memory at an address it is given")},
	    {"add_grammar_extension", Refused(SHARED_STATE_REASON)},
	    {"remove_grammar_extension", Refused(SHARED_STATE_REASON)},
	    {"create_external_resource", Refused(EXTERNAL_RESOURCE_REASON)},
	    {"register_external_resource", Refused(EXTERNAL_RESOURCE_REASON)},
	    {"register_external_resource_type", Refused(EXTERNAL_RESOURCE_REASON)},
	    {"deregister_external_resource", Refused(EXTERNAL_RESOURCE_REASON)},
	    {"destroy_external_resource", Refused(EXTERNAL_RESOURCE_REASON)},
	    {"copy_database", Refused("it copies whole databases, which bypasses the policies")},
	    {"import_database", Refused("it imports whole databases, which bypasses the policies")},
	    // files
	    {"glob", CheckPaths()},
	    {"read_blob", CheckPaths()},
	    {"read_text", CheckPaths()},
	    {"read_csv", CheckPaths()},
	    {"read_csv_auto", CheckPaths()},
	    {"read_single_csv_file", CheckPaths()},
	    {"sniff_csv", CheckPaths()},
	    {"read_json", CheckPaths()},
	    {"read_json_auto", CheckPaths()},
	    {"read_json_objects", CheckPaths()},
	    {"read_json_objects_auto", CheckPaths()},
	    {"read_ndjson", CheckPaths()},
	    {"read_ndjson_auto", CheckPaths()},
	    {"read_ndjson_objects", CheckPaths()},
	    {"read_single_json_file", CheckPaths()},
	    {"read_parquet", CheckPaths()},
	    {"parquet_scan", CheckPaths()},
	    {"read_single_parquet_file", CheckPaths()},
	    {"parquet_bloom_probe", CheckPaths()},
	    {"parquet_file_metadata", CheckPaths()},
	    {"parquet_full_metadata", CheckPaths()},
	    {"parquet_kv_metadata", CheckPaths()},
	    {"parquet_metadata", CheckPaths()},
	    {"parquet_page_index", CheckPaths()},
	    {"parquet_schema", CheckPaths()},
	    {"read_duckdb", CheckPaths()},
	    // SQLite, which can hold the metadata of a DuckLake catalog: its file is closed like that of any attached
	    // database
	    {"sqlite_scan", CheckPaths()},
	    {"sqlite_query", CheckPaths()},
	    {"sqlite_attach", Refused("it attaches a database, as ATTACH does")},
	    {"which_secret", CheckPaths()},
	    {"enable_profiling", CheckPaths()},
	    // DuckLake functions that return neither rows, files nor statistics of tables, and change no data
	    {"ducklake_snapshots", Allowed(DuckLakeCatalogArgument(VISIBLE_SNAPSHOTS_REASON))},
	    {"ducklake_current_snapshot", Allowed(DuckLakeCatalogArgument())},
	    {"ducklake_last_committed_snapshot", Allowed(DuckLakeCatalogArgument())},
	    {"ducklake_settings", Allowed(DuckLakeCatalogArgument())},
	    {"ducklake_options", Allowed(DuckLakeCatalogArgument(VISIBLE_OPTIONS_REASON))},
	    {"ducklake_set_commit_message", Allowed(DuckLakeCatalogArgument())},
	    {"ducklake_tags", Allowed(DuckLakeCatalogArgument())},
	    // SQL that runs in the connection, with its policies
	    {"query", Allowed()},
	    {"query_table", Allowed()},
	    {"summary", Allowed()},
	    // values computed from the arguments
	    {"range", Allowed()},
	    {"generate_series", Allowed()},
	    {"unnest", Allowed()},
	    {"repeat", Allowed()},
	    {"repeat_row", Allowed()},
	    {"json_each", Allowed()},
	    {"json_tree", Allowed()},
	    {"test_all_types", Allowed()},
	    {"test_vector_types", Allowed()},
	    {"icu_calendar_names", Allowed()},
	    {"pg_timezone_names", Allowed()},
	    {"access_policies_function_rules", Allowed()},
	    {"access_policies_setting_rules", Allowed()},
	    // the policies of the connection: the statements that change them are refused once they are locked. With
	    // `visible`, the policies are not readable: they would name what the session can't see
	    {"duckdb_access_policies",
	     Allowed(RefusedWhenVisible("it lists the policies, which can name objects that are not visible"))},
	    {POLICY_STATEMENT_FUNCTION, Allowed()},
	    // the catalog, the settings and the state of the connection
	    {"duckdb_approx_database_count", Allowed(RefusedWhenVisible(VISIBLE_CATALOGS_REASON))},
	    {"duckdb_available_metrics", Allowed()},
	    {"duckdb_columns", Allowed(Listing({{"database_name", "schema_name", "table_name"}}, "schema_oid"))},
	    {"duckdb_connection_count", Allowed()},
	    // a foreign key names the table it references, in the same schema
	    {"duckdb_constraints", Allowed(Listing({{"database_name", "schema_name", "table_name"},
	                                            {"database_name", "schema_name", "referenced_table"}},
	                                           "schema_oid"))},
	    {"duckdb_coordinate_systems", Allowed()},
	    {"duckdb_databases", Allowed(Listing({{"database_name", nullptr, nullptr}}))},
	    {"duckdb_dependencies", Allowed(Listing(DependenciesListing()))},
	    {"duckdb_dialects", Allowed()},
	    {"duckdb_eviction_queues", Allowed()},
	    {"duckdb_extension_repositories", Allowed()},
	    {"duckdb_extensions", Allowed()},
	    {"duckdb_external_file_cache", Allowed(RefusedWhenVisible(VISIBLE_FILES_REASON))},
	    {"duckdb_external_resource_types", Allowed()},
	    {"duckdb_external_resources", Allowed()},
	    // it has no schema oid
	    {"duckdb_functions", Allowed(Listing({{"database_name", "schema_name", "function_name"}}))},
	    {"duckdb_grammar_extensions", Allowed()},
	    {"duckdb_indexes", Allowed(Listing({{"database_name", "schema_name", "table_name"}}, "schema_oid"))},
	    {"duckdb_keywords", Allowed()},
	    {"duckdb_memory", Allowed()},
	    {"duckdb_optimizers", Allowed()},
	    {"duckdb_prepared_statements", Allowed()},
	    {"duckdb_schemas", Allowed(Listing({{"database_name", "schema_name", nullptr}}, "oid"))},
	    {"duckdb_secret_type_parameters", Allowed()},
	    {"duckdb_secret_types", Allowed()},
	    {"duckdb_secrets", Allowed(RefusedWhenVisible(VISIBLE_SECRETS_REASON))},
	    {"duckdb_sequences", Allowed(Listing({{"database_name", "schema_name", "sequence_name"}}, "schema_oid"))},
	    {"duckdb_settings", Allowed()},
	    {"duckdb_tables", Allowed(Listing({{"database_name", "schema_name", "table_name"}}, "schema_oid"))},
	    {"duckdb_temporary_files", Allowed(RefusedWhenVisible(VISIBLE_FILES_REASON))},
	    {"duckdb_triggers", Allowed(Listing({{"database_name", "schema_name", "table_name"}}, "schema_oid"))},
	    {"duckdb_types", Allowed(Listing(TypesListing()))},
	    {"duckdb_variables", Allowed()},
	    {"duckdb_views", Allowed(Listing({{"database_name", "schema_name", "view_name"}}, "schema_oid"))},
	    {"pragma_collations", Allowed()},
	    {"pragma_database_size", Allowed(Listing({{"database_name", nullptr, nullptr}}))},
	    {"pragma_metadata_info", Allowed(CatalogArgument())},
	    {"pragma_platform", Allowed()},
	    {"pragma_show", Allowed(NameArgument())},
	    {"pragma_table_info", Allowed(NameArgument())},
	    {"pragma_user_agent", Allowed()},
	    {"pragma_version", Allowed()},
	    // pragmas
	    {"add_parquet_key", Refused(SHARED_STATE_REASON)},
	    {"collations", Allowed()},
	    {"database_list", Allowed()},
	    {"database_size", Allowed()},
	    {"disable_checkpoint_on_shutdown",
	     Refused("it changes the configuration of the database for every connection")},
	    {"enable_checkpoint_on_shutdown", Refused("it changes the configuration of the database for every connection")},
	    {"disable_object_cache", Allowed()},
	    {"enable_object_cache", Allowed()},
	    {"disable_optimizer", Allowed()},
	    {"enable_optimizer", Allowed()},
	    {"disable_print_progress_bar", Allowed()},
	    {"enable_print_progress_bar", Allowed()},
	    {"disable_profile", Allowed()},
	    {"enable_profile", Allowed()},
	    {"disable_profiling", Allowed()},
	    {"disable_progress_bar", Allowed()},
	    {"enable_progress_bar", Allowed()},
	    {"disable_verification", Allowed()},
	    {"enable_verification", Allowed()},
	    {"disable_verify_parallelism", Allowed()},
	    {"verify_parallelism", Allowed()},
	    {"extension_versions", Allowed()},
	    {"functions", Allowed()},
	    {"metadata_info", Allowed()},
	    {"platform", Allowed()},
	    {"show", Allowed()},
	    {"show_databases", Allowed()},
	    {"show_tables", Allowed()},
	    {"show_tables_expanded", Allowed()},
	    {"table_info", Allowed()},
	    {"user_agent", Allowed()},
	    {"version", Allowed()},
	};
	return rules;
}

//! The scalar functions that have a rule. Any other scalar function is allowed
const case_insensitive_map_t<FunctionRule> &ScalarRules() {
	static const case_insensitive_map_t<FunctionRule> rules {
	    // the plan it returns shows what is inside the boundary of protected tables, which the optimizer shaped with
	    // the statistics of every row (a filter that no row can match turns into an empty result)
	    {"json_serialize_plan", Refused("it returns the optimized plan inside the boundary of protected tables, which "
	                                    "depends on the statistics of the rows the policies hide")},
	    {"current_setting", Allowed()},
	    // it binds the type it is given by name with a binder of its own, which finds hidden types
	    {"make_type", Allowed(TypeArgument())},
	    // they resolve the name of the sequence from a string, where DuckDB finds a name ambiguous with a hidden
	    // catalog or schema, with the binder that binds them: one without the lookups that hide entries in the
	    // parameters of EXECUTE, the arguments of PRAGMA and the expressions of an index
	    {"nextval", Allowed(SequenceArgument())},
	    {"currval", Allowed(SequenceArgument())},
	    {"setval", Allowed(SequenceArgument())},
	    // it looks up the table it is given on its own, in any catalog, and its errors tell a table that exists from
	    // a missing one, with the names of its indexes and the types of their keys
	    {"index_key", Allowed(RefusedWhenVisible("it looks up the table it is given on its own, which finds the tables "
	                                             "that are not visible"))},
	};
	return rules;
}

const char *KindName(FunctionKind kind) {
	switch (kind) {
	case FunctionKind::TABLE:
		return "table";
	case FunctionKind::PRAGMA:
		return "pragma";
	case FunctionKind::SCALAR:
		return "scalar";
	}
	return "unknown";
}

const char *VisibleKindName(VisibleRuleKind kind) {
	switch (kind) {
	case VisibleRuleKind::UNAFFECTED:
		return "unaffected";
	case VisibleRuleKind::LISTING:
		return "listing";
	case VisibleRuleKind::NAME_ARGUMENT:
		return "name argument";
	case VisibleRuleKind::CATALOG_ARGUMENT:
		return "catalog argument";
	case VisibleRuleKind::TYPE_ARGUMENT:
		return "type argument";
	case VisibleRuleKind::SEQUENCE_ARGUMENT:
		return "sequence argument";
	case VisibleRuleKind::REFUSED:
		return "refused";
	}
	return "unknown";
}

//! The rule of a function. A table or pragma function without one is refused; a scalar function without one is allowed
const FunctionRule &RuleFor(FunctionKind kind, const string &name) {
	static const FunctionRule UNKNOWN_TABLE_FUNCTION = Refused(UNKNOWN_REASON);
	static const FunctionRule SCALAR_FUNCTION = Allowed();
	bool scalar = kind == FunctionKind::SCALAR;
	auto &rules = scalar ? ScalarRules() : TableRules();
	auto entry = rules.find(name);
	if (entry != rules.end()) {
		return entry->second;
	}
	return scalar ? SCALAR_FUNCTION : UNKNOWN_TABLE_FUNCTION;
}

//! A call to a function, and its rule
struct FunctionCall {
	FunctionCall(FunctionKind kind, const string &name)
	    : rule(RuleFor(kind, name)), what(StringUtil::Format("%s function %s", KindName(kind), name)) {
	}

	const FunctionRule &rule;
	string what;

	//! Throws when the call is refused, by its rule or (when it is set) by `visible`, or is given a closed path
	void CheckAccess(EnforcementContext &enforcement, const vector<Value> &inputs,
	                 const named_argument_map_t &named_parameters) const {
		switch (rule.access) {
		case FunctionAccess::REFUSED:
			PolicyError::Refuse(what, rule.reason);
		case FunctionAccess::ALLOWED:
			break;
		case FunctionAccess::CHECK_PATHS:
			for (auto &input : inputs) {
				enforcement.paths.CheckValue(input, what);
			}
			for (auto &entry : named_parameters) {
				enforcement.paths.CheckValue(entry.second, what);
			}
			break;
		}
		if (enforcement.visibility.Restricts() && rule.visible.kind == VisibleRuleKind::REFUSED) {
			PolicyError::Refuse(what, rule.visible.refusal);
		}
	}
};

} // namespace

void FunctionRules::CheckTableBind(EnforcementContext &enforcement, const string &name, vector<Value> &inputs,
                                   const named_argument_map_t &named_parameters) {
	FunctionCall call(FunctionKind::TABLE, name);
	if (call.rule.access != FunctionAccess::REFUSED) {
		VisibilityRules::ResolveArguments(enforcement.visibility, call.rule.visible, inputs);
	}
	call.CheckAccess(enforcement, inputs, named_parameters);
	VisibilityRules::CheckArguments(enforcement.visibility, call.rule.visible, call.what, inputs);
}

void FunctionRules::CheckScan(EnforcementContext &enforcement, Binder &binder, unique_ptr<LogicalOperator> &slot) {
	auto &get = slot->Cast<LogicalGet>();
	FunctionCall call(FunctionKind::TABLE, get.function.GetName().GetIdentifierName());
	call.CheckAccess(enforcement, get.parameters, get.named_parameters);
	VisibilityRules::CheckArguments(enforcement.visibility, call.rule.visible, call.what, get.parameters);
	VisibilityRules::ProtectListing(binder, enforcement.visibility, call.rule.visible, slot);
}

void FunctionRules::CheckPragma(EnforcementContext &enforcement, const string &name, const vector<Value> &parameters,
                                const named_argument_map_t &named_parameters) {
	FunctionCall(FunctionKind::PRAGMA, name).CheckAccess(enforcement, parameters, named_parameters);
}

void FunctionRules::CheckScalarTypes(EnforcementContext &enforcement, const string &name) {
	FunctionCall(FunctionKind::SCALAR, name).CheckAccess(enforcement, {}, {});
}

void FunctionRules::CheckScalarBind(EnforcementContext &enforcement, BindScalarFunctionInput &input) {
	FunctionCall call(FunctionKind::SCALAR, input.GetBoundFunction().GetName().GetIdentifierName());
	call.CheckAccess(enforcement, {}, {});
	VisibilityRules::CheckScalar(enforcement.visibility, call.rule.visible, input);
}

vector<string> FunctionRules::ScalarFunctionsWithRules() {
	vector<string> result;
	for (auto &entry : ScalarRules()) {
		result.push_back(entry.first);
	}
	return result;
}

void FunctionRules::Register(ExtensionLoader &loader) {
	RulesListing listing;
	listing.function_name = "access_policies_function_rules";
	listing.columns = {{"function_name", LogicalType::VARCHAR}, {"function_kind", LogicalType::VARCHAR},
	                   {"allowed", LogicalType::BOOLEAN},       {"checks_paths", LogicalType::BOOLEAN},
	                   {"reason", LogicalType::VARCHAR},        {"visible_rule", LogicalType::VARCHAR}};
	listing.rows = [](ClientContext &context) {
		vector<vector<Value>> rows;
		auto add = [&](const case_insensitive_map_t<FunctionRule> &rules, const char *kind) {
			for (auto &entry : rules) {
				auto &rule = entry.second;
				bool allowed = rule.access != FunctionAccess::REFUSED;
				rows.push_back({Value(entry.first), Value(kind), Value::BOOLEAN(allowed),
				                Value::BOOLEAN(rule.access == FunctionAccess::CHECK_PATHS),
				                rule.reason ? Value(rule.reason) : Value(LogicalType::VARCHAR),
				                allowed ? Value(VisibleKindName(rule.visible.kind)) : Value(LogicalType::VARCHAR)});
			}
		};
		add(TableRules(), "table or pragma");
		add(ScalarRules(), "scalar");
		return rows;
	};
	listing.Register(loader);
}

} // namespace duckdb
