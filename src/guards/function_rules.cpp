#include "function_rules.hpp"

#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/function/table_function.hpp"
#include "path_guard.hpp"
#include "policy_errors.hpp"
#include "rules_listing.hpp"
#include "visibility_rules.hpp"

namespace duckdb {

namespace {

enum class FunctionAccess : uint8_t {
	//! Refused, with a reason
	REFUSED,
	//! Allowed: it opens no file, so its arguments are not checked
	ALLOWED,
	//! Allowed, but none of its arguments may be a closed path
	CHECK_PATHS
};

struct FunctionRule {
	FunctionAccess access;
	//! Why the function is refused
	const char *reason;
};

constexpr const char *ROWS_REASON = "it returns rows of tables without applying the policies";
constexpr const char *FILES_REASON = "it exposes the data files of tables, which bypass the policies";
constexpr const char *MAINTENANCE_REASON = "it rewrites or removes the data of tables";
constexpr const char *STATISTICS_REASON = "it returns the minimum and maximum values stored in each column segment";
constexpr const char *SQL_REASON = "it runs SQL in a connection of its own, which has no policies";
constexpr const char *LOGS_REASON = "the logs are shared by every connection of the database, and hold their queries";
constexpr const char *SHARED_STATE_REASON = "it changes how every connection of the database works";
constexpr const char *EXTERNAL_RESOURCE_REASON = "the policies cannot be checked against external resources";
constexpr const char *UNKNOWN_REASON = "it is not known to be safe";

constexpr FunctionRule Refused(const char *reason) {
	return {FunctionAccess::REFUSED, reason};
}
constexpr FunctionRule Allowed() {
	return {FunctionAccess::ALLOWED, nullptr};
}
constexpr FunctionRule CheckPaths() {
	return {FunctionAccess::CHECK_PATHS, nullptr};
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
	    {"which_secret", CheckPaths()},
	    {"enable_profiling", CheckPaths()},
	    // DuckLake functions that return neither rows, files nor statistics of tables, and change no data
	    {"ducklake_snapshots", Allowed()},
	    {"ducklake_current_snapshot", Allowed()},
	    {"ducklake_last_committed_snapshot", Allowed()},
	    {"ducklake_settings", Allowed()},
	    {"ducklake_options", Allowed()},
	    {"ducklake_set_commit_message", Allowed()},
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
	    // the catalog, the settings and the state of the connection
	    {"duckdb_approx_database_count", Allowed()},
	    {"duckdb_available_metrics", Allowed()},
	    {"duckdb_columns", Allowed()},
	    {"duckdb_connection_count", Allowed()},
	    {"duckdb_constraints", Allowed()},
	    {"duckdb_coordinate_systems", Allowed()},
	    {"duckdb_databases", Allowed()},
	    {"duckdb_dependencies", Allowed()},
	    {"duckdb_dialects", Allowed()},
	    {"duckdb_eviction_queues", Allowed()},
	    {"duckdb_extension_repositories", Allowed()},
	    {"duckdb_extensions", Allowed()},
	    {"duckdb_external_file_cache", Allowed()},
	    {"duckdb_external_resource_types", Allowed()},
	    {"duckdb_external_resources", Allowed()},
	    {"duckdb_functions", Allowed()},
	    {"duckdb_grammar_extensions", Allowed()},
	    {"duckdb_indexes", Allowed()},
	    {"duckdb_keywords", Allowed()},
	    {"duckdb_memory", Allowed()},
	    {"duckdb_optimizers", Allowed()},
	    {"duckdb_prepared_statements", Allowed()},
	    {"duckdb_schemas", Allowed()},
	    {"duckdb_secret_type_parameters", Allowed()},
	    {"duckdb_secret_types", Allowed()},
	    {"duckdb_secrets", Allowed()},
	    {"duckdb_sequences", Allowed()},
	    {"duckdb_settings", Allowed()},
	    {"duckdb_tables", Allowed()},
	    {"duckdb_temporary_files", Allowed()},
	    {"duckdb_triggers", Allowed()},
	    {"duckdb_types", Allowed()},
	    {"duckdb_variables", Allowed()},
	    {"duckdb_views", Allowed()},
	    {"pragma_collations", Allowed()},
	    {"pragma_database_size", Allowed()},
	    {"pragma_metadata_info", Allowed()},
	    {"pragma_platform", Allowed()},
	    {"pragma_show", Allowed()},
	    {"pragma_table_info", Allowed()},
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

//! The scalar functions that are refused. Any other scalar function is allowed
const case_insensitive_map_t<FunctionRule> &ScalarRules() {
	static const case_insensitive_map_t<FunctionRule> rules {
	    // the plan it returns shows what is inside the boundary of protected tables, which the optimizer shaped with
	    // the statistics of every row (a filter that no row can match turns into an empty result)
	    {"json_serialize_plan", Refused("it returns the optimized plan inside the boundary of protected tables, which "
	                                    "depends on the statistics of the rows the policies hide")},
	};
	return rules;
}

FunctionRule RuleFor(FunctionKind kind, const string &name) {
	bool scalar = kind == FunctionKind::SCALAR;
	auto &rules = scalar ? ScalarRules() : TableRules();
	auto entry = rules.find(name);
	if (entry != rules.end()) {
		return entry->second;
	}
	return scalar ? Allowed() : Refused(UNKNOWN_REASON);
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

} // namespace

void FunctionRules::Check(FunctionKind kind, PathGuard &paths, const string &name, const vector<Value> &inputs,
                          const named_argument_map_t &named_parameters) {
	auto rule = RuleFor(kind, name);
	auto what = StringUtil::Format("%s function %s", KindName(kind), name);
	switch (rule.access) {
	case FunctionAccess::REFUSED:
		PolicyError::Refuse(what, rule.reason);
	case FunctionAccess::ALLOWED:
		return;
	case FunctionAccess::CHECK_PATHS:
		for (auto &input : inputs) {
			paths.CheckValue(input, what);
		}
		for (auto &entry : named_parameters) {
			paths.CheckValue(entry.second, what);
		}
		return;
	}
}

vector<string> FunctionRules::RefusedScalarFunctions() {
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
	listing.rows = [] {
		vector<vector<Value>> rows;
		auto add = [&](const case_insensitive_map_t<FunctionRule> &rules, const char *kind, bool scalar) {
			for (auto &entry : rules) {
				auto &rule = entry.second;
				auto visible_rule = scalar ? nullptr : VisibilityRules::RuleFor(entry.first);
				rows.push_back({Value(entry.first), Value(kind), Value::BOOLEAN(rule.access != FunctionAccess::REFUSED),
				                Value::BOOLEAN(rule.access == FunctionAccess::CHECK_PATHS),
				                rule.reason ? Value(rule.reason) : Value(LogicalType::VARCHAR),
				                visible_rule ? Value(VisibilityRules::KindName(visible_rule->kind))
				                             : Value(LogicalType::VARCHAR)});
			}
		};
		add(TableRules(), "table or pragma", false);
		add(ScalarRules(), "scalar", true);
		return rows;
	};
	listing.Register(loader);
}

} // namespace duckdb
