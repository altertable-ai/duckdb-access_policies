#include "function_guard.hpp"

#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_function_catalog_entry.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/parser/tableref.hpp"
#include "duckdb/planner/logical_operator.hpp"
#include "duckdb/main/client_context.hpp"
#include "path_guard.hpp"
#include "session_state.hpp"

namespace duckdb {

//===--------------------------------------------------------------------===//
// Refused functions
//===--------------------------------------------------------------------===//
static constexpr const char *ROWS_REASON = "it returns rows of tables without applying the policies";
static constexpr const char *FILES_REASON = "it exposes the data files of tables, which bypass the policies";
static constexpr const char *MAINTENANCE_REASON = "it rewrites or removes the data of tables";

const case_insensitive_map_t<string> &FunctionGuard::RefusedFunctions() {
	static const case_insensitive_map_t<string> refused {
	    // DuckLake: rows, history and files of tables
	    {"ducklake_scan", ROWS_REASON},
	    {"ducklake_table_insertions", ROWS_REASON},
	    {"ducklake_table_deletions", ROWS_REASON},
	    {"ducklake_list_files", FILES_REASON},
	    {"ducklake_table_info", FILES_REASON},
	    {"ducklake_add_data_files", "it adds data files to a table"},
	    // DuckLake: maintenance
	    {"ducklake_merge_adjacent_files", MAINTENANCE_REASON},
	    {"ducklake_rewrite_data_files", MAINTENANCE_REASON},
	    {"ducklake_cleanup_old_files", MAINTENANCE_REASON},
	    {"ducklake_delete_orphaned_files", MAINTENANCE_REASON},
	    {"ducklake_expire_snapshots", MAINTENANCE_REASON},
	    {"ducklake_flush_inlined_data", MAINTENANCE_REASON},
	    {"ducklake_set_option", "it changes the options of a DuckLake catalog, such as its data path"},
	    {"ducklake_commit", "it commits to the metadata of a DuckLake catalog directly"},
	    // core: column statistics and samples
	    {"pragma_storage_info", "it returns the minimum and maximum values stored in each column segment"},
	    {"storage_info", "it returns the minimum and maximum values stored in each column segment"},
	    {"duckdb_table_sample", ROWS_REASON},
	    {"seq_scan", ROWS_REASON},
	};
	return refused;
}

//! DuckLake functions that return neither rows, files nor statistics of tables, and change no data
static bool IsAllowedDuckLakeFunction(const string &name) {
	static const case_insensitive_set_t allowed {
	    "ducklake_snapshots", "ducklake_current_snapshot", "ducklake_last_committed_snapshot",
	    "ducklake_settings",  "ducklake_options",          "ducklake_set_commit_message"};
	return allowed.count(name) > 0;
}

string FunctionGuard::RefusalReason(const string &function_name) {
	auto &refused = RefusedFunctions();
	auto entry = refused.find(function_name);
	if (entry != refused.end()) {
		return entry->second;
	}
	if (StringUtil::StartsWith(StringUtil::Lower(function_name), "ducklake_") &&
	    !IsAllowedDuckLakeFunction(function_name)) {
		return "it is a DuckLake function that is not known to be safe";
	}
	return string();
}

//! Functions that never open a file, so their arguments need no path check
static bool TakesNoPaths(const string &name_p) {
	auto name = StringUtil::Lower(name_p);
	static const unordered_set<string> no_paths {"range",
	                                             "generate_series",
	                                             "unnest",
	                                             "repeat",
	                                             "repeat_row",
	                                             "query",
	                                             "query_table",
	                                             "json_each",
	                                             "json_tree",
	                                             "ducklake_snapshots",
	                                             "ducklake_current_snapshot",
	                                             "ducklake_last_committed_snapshot",
	                                             "ducklake_settings",
	                                             "ducklake_options",
	                                             "ducklake_set_commit_message"};
	if (no_paths.count(name)) {
		return true;
	}
	return StringUtil::StartsWith(name, "duckdb_") || StringUtil::StartsWith(name, "pragma_");
}

static bool ContainsString(const Value &value) {
	if (value.IsNull()) {
		return false;
	}
	switch (value.type().InternalType()) {
	case PhysicalType::VARCHAR:
		return value.type().id() == LogicalTypeId::VARCHAR;
	case PhysicalType::LIST:
		for (auto &child : ListValue::GetChildren(value)) {
			if (ContainsString(child)) {
				return true;
			}
		}
		return false;
	case PhysicalType::ARRAY:
		for (auto &child : ArrayValue::GetChildren(value)) {
			if (ContainsString(child)) {
				return true;
			}
		}
		return false;
	case PhysicalType::STRUCT:
		for (auto &child : StructValue::GetChildren(value)) {
			if (ContainsString(child)) {
				return true;
			}
		}
		return false;
	default:
		return false;
	}
}

void FunctionGuard::CheckCall(ClientContext &context, const string &function_name, const vector<Value> &inputs,
                              const named_argument_map_t &named_parameters) {
	auto reason = RefusalReason(function_name);
	if (!reason.empty()) {
		throw PermissionException("access_policies: table function %s is refused while policies are set: %s",
		                          function_name, reason);
	}
	if (TakesNoPaths(function_name)) {
		return;
	}
	vector<reference<const Value>> strings;
	for (auto &input : inputs) {
		if (ContainsString(input)) {
			strings.push_back(input);
		}
	}
	for (auto &entry : named_parameters) {
		if (ContainsString(entry.second)) {
			strings.push_back(entry.second);
		}
	}
	if (strings.empty()) {
		return;
	}
	auto closed = PathGuard::GetClosedPaths(context);
	auto what = StringUtil::Format("table function %s", function_name);
	for (auto &value : strings) {
		PathGuard::CheckValue(context, closed, value.get(), what);
	}
}

//===--------------------------------------------------------------------===//
// Wrappers
//===--------------------------------------------------------------------===//
// Every distinct bind callback gets a slot, and every slot a wrapper function of its own that runs the check and then
// calls the callback of its slot. The wrapper only depends on its own address, so functions that other extensions
// copy from the catalog after it was wrapped still reach their original callback.
static constexpr idx_t SLOT_COUNT = 1024;

struct GuardSlots {
	table_function_bind_t original_binds[SLOT_COUNT] = {};
	table_function_bind_replace_t original_bind_replaces[SLOT_COUNT] = {};
	table_function_bind_operator_t original_bind_operators[SLOT_COUNT] = {};
	table_function_bind_t wrapper_binds[SLOT_COUNT] = {};
	table_function_bind_replace_t wrapper_bind_replaces[SLOT_COUNT] = {};
	table_function_bind_operator_t wrapper_bind_operators[SLOT_COUNT] = {};
};

static GuardSlots &Slots() {
	static GuardSlots slots;
	return slots;
}

static void CheckBind(ClientContext &context, TableFunctionBindInput &input) {
	if (!input.binder) {
		// binds that do not come from a query (a scan that an extension sets up itself) are not calls by the user
		return;
	}
	auto state = AccessPoliciesState::Get(context);
	if (!state || !state->GetActivePolicies()) {
		return;
	}
	FunctionGuard::CheckCall(context, input.table_function.GetName().GetIdentifierName(), input.inputs,
	                         input.named_parameters);
}

template <idx_t SLOT>
static unique_ptr<FunctionData> GuardedBind(ClientContext &context, TableFunctionBindInput &input,
                                            vector<LogicalType> &return_types, vector<Identifier> &names) {
	CheckBind(context, input);
	return Slots().original_binds[SLOT](context, input, return_types, names);
}

template <idx_t SLOT>
static unique_ptr<TableRef> GuardedBindReplace(ClientContext &context, TableFunctionBindInput &input) {
	CheckBind(context, input);
	return Slots().original_bind_replaces[SLOT](context, input);
}

template <idx_t SLOT>
static unique_ptr<LogicalOperator> GuardedBindOperator(ClientContext &context, TableFunctionBindInput &input,
                                                       TableIndex bind_index, vector<Identifier> &return_names) {
	CheckBind(context, input);
	return Slots().original_bind_operators[SLOT](context, input, bind_index, return_names);
}

template <idx_t START, idx_t COUNT>
struct WrapperFiller {
	static void Fill() {
		WrapperFiller<START, COUNT / 2>::Fill();
		WrapperFiller<START + COUNT / 2, COUNT - COUNT / 2>::Fill();
	}
};

template <idx_t START>
struct WrapperFiller<START, 1> {
	static void Fill() {
		Slots().wrapper_binds[START] = GuardedBind<START>;
		Slots().wrapper_bind_replaces[START] = GuardedBindReplace<START>;
		Slots().wrapper_bind_operators[START] = GuardedBindOperator<START>;
	}
};

template <class T>
struct SlotPool {
	explicit SlotPool(T *originals_p, T *wrappers_p) : originals(originals_p), wrappers(wrappers_p) {
	}

	T *originals;
	T *wrappers;
	idx_t used = 0;
	unordered_map<T, idx_t> slot_of_original;
	unordered_set<T> wrapper_set;

	//! The wrapper for the callback, or nullptr when there is no slot left
	T Wrap(T callback) {
		if (!callback || wrapper_set.count(callback)) {
			return callback;
		}
		auto entry = slot_of_original.find(callback);
		if (entry != slot_of_original.end()) {
			return wrappers[entry->second];
		}
		if (used >= SLOT_COUNT) {
			return nullptr;
		}
		auto slot = used++;
		originals[slot] = callback;
		slot_of_original[callback] = slot;
		wrapper_set.insert(wrappers[slot]);
		return wrappers[slot];
	}
};

struct WrapperRegistry {
	WrapperRegistry()
	    : binds(Slots().original_binds, Slots().wrapper_binds),
	      bind_replaces(Slots().original_bind_replaces, Slots().wrapper_bind_replaces),
	      bind_operators(Slots().original_bind_operators, Slots().wrapper_bind_operators) {
		WrapperFiller<0, SLOT_COUNT>::Fill();
		for (idx_t i = 0; i < SLOT_COUNT; i++) {
			binds.wrapper_set.insert(Slots().wrapper_binds[i]);
			bind_replaces.wrapper_set.insert(Slots().wrapper_bind_replaces[i]);
			bind_operators.wrapper_set.insert(Slots().wrapper_bind_operators[i]);
		}
	}

	mutex lock;
	SlotPool<table_function_bind_t> binds;
	SlotPool<table_function_bind_replace_t> bind_replaces;
	SlotPool<table_function_bind_operator_t> bind_operators;

	static WrapperRegistry &Get() {
		static WrapperRegistry registry;
		return registry;
	}
};

void FunctionGuard::WrapTableFunctions(DatabaseInstance &db) {
	auto &registry = WrapperRegistry::Get();
	lock_guard<mutex> guard(registry.lock);
	auto &catalog = Catalog::GetSystemCatalog(db).Cast<DuckCatalog>();
	vector<string> unwrapped;
	catalog.ScanSchemas([&](SchemaCatalogEntry &schema) {
		schema.Scan(CatalogType::TABLE_FUNCTION_ENTRY, [&](CatalogEntry &entry) {
			auto &function_entry = entry.Cast<TableFunctionCatalogEntry>();
			bool needs_wrapping = false;
			for (auto &function : function_entry.functions.functions) {
				auto bind = registry.binds.Wrap(function->bind);
				auto bind_replace = registry.bind_replaces.Wrap(function->bind_replace);
				auto bind_operator = registry.bind_operators.Wrap(function->bind_operator);
				if ((function->bind && !bind) || (function->bind_replace && !bind_replace) ||
				    (function->bind_operator && !bind_operator)) {
					unwrapped.push_back(function_entry.name.GetIdentifierName());
					continue;
				}
				if (bind != function->bind || bind_replace != function->bind_replace ||
				    bind_operator != function->bind_operator) {
					needs_wrapping = true;
				}
			}
			if (!needs_wrapping) {
				return;
			}
			function_entry.functions.ApplyToFunctions([&](TableFunction &function) {
				auto bind = registry.binds.Wrap(function.bind);
				auto bind_replace = registry.bind_replaces.Wrap(function.bind_replace);
				auto bind_operator = registry.bind_operators.Wrap(function.bind_operator);
				if (bind || !function.bind) {
					function.bind = bind;
				}
				if (bind_replace || !function.bind_replace) {
					function.bind_replace = bind_replace;
				}
				if (bind_operator || !function.bind_operator) {
					function.bind_operator = bind_operator;
				}
			});
		});
	});
	if (!unwrapped.empty()) {
		throw InternalException("access_policies: too many table functions to guard (%s)",
		                        StringUtil::Join(unwrapped, ", "));
	}
}

} // namespace duckdb
