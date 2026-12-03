#include "function_guard.hpp"

#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_function_catalog_entry.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/tableref.hpp"
#include "duckdb/planner/logical_operator.hpp"
#include "enforcement_context.hpp"
#include "session_state.hpp"

#include <array>
#include <utility>

namespace duckdb {

//===--------------------------------------------------------------------===//
// Which functions are refused
//===--------------------------------------------------------------------===//
//! How a table function is treated in a connection with policies
struct FunctionRule {
	//! Why the function is refused, or nullptr when it is allowed
	const char *refusal;
	//! Whether the function never opens a file, so that its arguments need no path check
	bool takes_no_paths;
};

static constexpr const char *ROWS_REASON = "it returns rows of tables without applying the policies";
static constexpr const char *FILES_REASON = "it exposes the data files of tables, which bypass the policies";
static constexpr const char *MAINTENANCE_REASON = "it rewrites or removes the data of tables";
static constexpr const char *STATISTICS_REASON = "it returns the minimum and maximum values stored in each column "
                                                 "segment";
static constexpr const char *UNKNOWN_DUCKLAKE_REASON = "it is a DuckLake function that is not known to be safe";

static constexpr FunctionRule Refused(const char *reason) {
	return {reason, false};
}
static constexpr FunctionRule TakesNoPaths() {
	return {nullptr, true};
}

//! The functions with a rule of their own. A DuckLake function that is not listed is refused; any other function
//! that is not listed is allowed, and its arguments are checked for closed paths
static const case_insensitive_map_t<FunctionRule> &FunctionRules() {
	static const case_insensitive_map_t<FunctionRule> rules {
	    // DuckLake: rows, history and files of tables
	    {"ducklake_scan", Refused(ROWS_REASON)},
	    {"ducklake_table_insertions", Refused(ROWS_REASON)},
	    {"ducklake_table_deletions", Refused(ROWS_REASON)},
	    {"ducklake_list_files", Refused(FILES_REASON)},
	    {"ducklake_table_info", Refused(FILES_REASON)},
	    {"ducklake_add_data_files", Refused("it adds data files to a table")},
	    // DuckLake: maintenance
	    {"ducklake_merge_adjacent_files", Refused(MAINTENANCE_REASON)},
	    {"ducklake_rewrite_data_files", Refused(MAINTENANCE_REASON)},
	    {"ducklake_cleanup_old_files", Refused(MAINTENANCE_REASON)},
	    {"ducklake_delete_orphaned_files", Refused(MAINTENANCE_REASON)},
	    {"ducklake_expire_snapshots", Refused(MAINTENANCE_REASON)},
	    {"ducklake_flush_inlined_data", Refused(MAINTENANCE_REASON)},
	    {"ducklake_set_option", Refused("it changes the options of a DuckLake catalog, such as its data path")},
	    {"ducklake_commit", Refused("it commits to the metadata of a DuckLake catalog directly")},
	    // DuckLake: neither rows, files nor statistics of tables, and no change to data
	    {"ducklake_snapshots", TakesNoPaths()},
	    {"ducklake_current_snapshot", TakesNoPaths()},
	    {"ducklake_last_committed_snapshot", TakesNoPaths()},
	    {"ducklake_settings", TakesNoPaths()},
	    {"ducklake_options", TakesNoPaths()},
	    {"ducklake_set_commit_message", TakesNoPaths()},
	    // core: column statistics and samples
	    {"pragma_storage_info", Refused(STATISTICS_REASON)},
	    {"storage_info", Refused(STATISTICS_REASON)},
	    {"duckdb_table_sample", Refused(ROWS_REASON)},
	    {"seq_scan", Refused(ROWS_REASON)},
	    // core: arguments that are never paths
	    {"range", TakesNoPaths()},
	    {"generate_series", TakesNoPaths()},
	    {"unnest", TakesNoPaths()},
	    {"repeat", TakesNoPaths()},
	    {"repeat_row", TakesNoPaths()},
	    {"query", TakesNoPaths()},
	    {"query_table", TakesNoPaths()},
	    {"json_each", TakesNoPaths()},
	    {"json_tree", TakesNoPaths()},
	};
	return rules;
}

static FunctionRule RuleFor(const string &function_name) {
	auto &rules = FunctionRules();
	auto entry = rules.find(function_name);
	if (entry != rules.end()) {
		return entry->second;
	}
	if (StringUtil::StartsWith(StringUtil::Lower(function_name), "ducklake_")) {
		return Refused(UNKNOWN_DUCKLAKE_REASON);
	}
	return {nullptr, false};
}

void FunctionGuard::CheckCall(EnforcementContext &enforcement, const string &function_name, const vector<Value> &inputs,
                              const named_argument_map_t &named_parameters) {
	auto rule = RuleFor(function_name);
	if (rule.refusal) {
		throw PermissionException("access_policies: table function %s is refused while policies are set: %s",
		                          function_name, rule.refusal);
	}
	if (rule.takes_no_paths) {
		return;
	}
	auto what = StringUtil::Format("table function %s", function_name);
	for (auto &input : inputs) {
		enforcement.paths.CheckValue(input, what);
	}
	for (auto &entry : named_parameters) {
		enforcement.paths.CheckValue(entry.second, what);
	}
}

//===--------------------------------------------------------------------===//
// Wrappers
//===--------------------------------------------------------------------===//
// Every distinct bind callback gets a slot, and every slot a wrapper function of its own that runs the check and then
// calls the callback of its slot. The wrapper only depends on its own address, so functions that other extensions
// copy from the catalog after it was wrapped still reach their original callback.
static constexpr idx_t SLOT_COUNT = 1024;

//! The wrappers of one kind of bind callback, and the callbacks they call
template <class BIND_CALLBACK>
struct GuardTable {
	explicit GuardTable(const std::array<BIND_CALLBACK, SLOT_COUNT> &wrappers_p)
	    : wrappers(wrappers_p), wrapper_set(wrappers.begin(), wrappers.end()) {
	}

	std::array<BIND_CALLBACK, SLOT_COUNT> originals {};
	std::array<BIND_CALLBACK, SLOT_COUNT> wrappers;
	unordered_set<BIND_CALLBACK> wrapper_set;
	unordered_map<BIND_CALLBACK, idx_t> slot_of_original;

	//! Whether Wrap would return the callback as it is
	bool IsGuarded(BIND_CALLBACK callback) const {
		return !callback || wrapper_set.count(callback) > 0;
	}
	//! The wrapper of the callback, or nullptr when no slot is left
	BIND_CALLBACK Wrap(BIND_CALLBACK callback) {
		if (IsGuarded(callback)) {
			return callback;
		}
		auto entry = slot_of_original.find(callback);
		if (entry != slot_of_original.end()) {
			return wrappers[entry->second];
		}
		auto slot = slot_of_original.size();
		if (slot >= SLOT_COUNT) {
			return nullptr;
		}
		originals[slot] = callback;
		slot_of_original[callback] = slot;
		return wrappers[slot];
	}
};

struct Guards;
static Guards &GetGuards();

static void CheckBind(ClientContext &context, TableFunctionBindInput &input) {
	if (!input.binder) {
		// binds that do not come from a query (a scan that an extension sets up itself) are not calls by the user
		return;
	}
	auto enforcement = AccessPoliciesState::Enforcement(context);
	if (enforcement) {
		FunctionGuard::CheckCall(*enforcement, input.table_function.GetName().GetIdentifierName(), input.inputs,
		                         input.named_parameters);
	}
}

template <idx_t SLOT>
static unique_ptr<FunctionData> GuardedBind(ClientContext &context, TableFunctionBindInput &input,
                                            vector<LogicalType> &return_types, vector<Identifier> &names);
template <idx_t SLOT>
static unique_ptr<TableRef> GuardedBindReplace(ClientContext &context, TableFunctionBindInput &input);
template <idx_t SLOT>
static unique_ptr<LogicalOperator> GuardedBindOperator(ClientContext &context, TableFunctionBindInput &input,
                                                       TableIndex bind_index, vector<Identifier> &return_names);

template <size_t... SLOTS>
static std::array<table_function_bind_t, SLOT_COUNT> BindWrappers(std::index_sequence<SLOTS...>) {
	return {{GuardedBind<SLOTS>...}};
}
template <size_t... SLOTS>
static std::array<table_function_bind_replace_t, SLOT_COUNT> BindReplaceWrappers(std::index_sequence<SLOTS...>) {
	return {{GuardedBindReplace<SLOTS>...}};
}
template <size_t... SLOTS>
static std::array<table_function_bind_operator_t, SLOT_COUNT> BindOperatorWrappers(std::index_sequence<SLOTS...>) {
	return {{GuardedBindOperator<SLOTS>...}};
}

struct Guards {
	Guards()
	    : binds(BindWrappers(std::make_index_sequence<SLOT_COUNT>())),
	      bind_replaces(BindReplaceWrappers(std::make_index_sequence<SLOT_COUNT>())),
	      bind_operators(BindOperatorWrappers(std::make_index_sequence<SLOT_COUNT>())) {
	}

	GuardTable<table_function_bind_t> binds;
	GuardTable<table_function_bind_replace_t> bind_replaces;
	GuardTable<table_function_bind_operator_t> bind_operators;
	//! Guards the tables while functions are wrapped; the wrappers only read slots that were filled before
	mutex lock;
	atomic<bool> complete {true};

	bool IsGuarded(const TableFunction &function) const {
		return binds.IsGuarded(function.bind) && bind_replaces.IsGuarded(function.bind_replace) &&
		       bind_operators.IsGuarded(function.bind_operator);
	}
};

static Guards &GetGuards() {
	static Guards guards;
	return guards;
}

template <idx_t SLOT>
static unique_ptr<FunctionData> GuardedBind(ClientContext &context, TableFunctionBindInput &input,
                                            vector<LogicalType> &return_types, vector<Identifier> &names) {
	CheckBind(context, input);
	return GetGuards().binds.originals[SLOT](context, input, return_types, names);
}

template <idx_t SLOT>
static unique_ptr<TableRef> GuardedBindReplace(ClientContext &context, TableFunctionBindInput &input) {
	CheckBind(context, input);
	return GetGuards().bind_replaces.originals[SLOT](context, input);
}

template <idx_t SLOT>
static unique_ptr<LogicalOperator> GuardedBindOperator(ClientContext &context, TableFunctionBindInput &input,
                                                       TableIndex bind_index, vector<Identifier> &return_names) {
	CheckBind(context, input);
	return GetGuards().bind_operators.originals[SLOT](context, input, bind_index, return_names);
}

void FunctionGuard::WrapTableFunctions(DatabaseInstance &db) {
	auto &guards = GetGuards();
	lock_guard<mutex> guard(guards.lock);
	auto &catalog = Catalog::GetSystemCatalog(db).Cast<DuckCatalog>();
	catalog.ScanSchemas([&](SchemaCatalogEntry &schema) {
		schema.Scan(CatalogType::TABLE_FUNCTION_ENTRY, [&](CatalogEntry &entry) {
			// table macros share the catalog set of table functions; their bodies are bound like any query
			if (entry.type != CatalogType::TABLE_FUNCTION_ENTRY) {
				return;
			}
			auto &functions = entry.Cast<TableFunctionCatalogEntry>().functions;
			bool guarded = true;
			for (auto &function : functions.functions) {
				guarded = guarded && guards.IsGuarded(*function);
			}
			if (guarded) {
				return;
			}
			// Each overload is replaced by a wrapped copy: a bind that is running holds on to the overload it took,
			// and calls its original callback
			functions.ApplyToFunctions([&](TableFunction &function) {
				auto wrap = [&](auto &table, auto &callback) {
					if (!callback) {
						return;
					}
					auto wrapper = table.Wrap(callback);
					if (wrapper) {
						callback = wrapper;
					} else {
						guards.complete = false;
					}
				};
				wrap(guards.binds, function.bind);
				wrap(guards.bind_replaces, function.bind_replace);
				wrap(guards.bind_operators, function.bind_operator);
			});
		});
	});
}

bool FunctionGuard::IsComplete() {
	return GetGuards().complete;
}

} // namespace duckdb
