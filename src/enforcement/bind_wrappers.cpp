#include "bind_wrappers.hpp"

#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_function_catalog_entry.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/tableref.hpp"
#include "duckdb/planner/logical_operator.hpp"
#include "enforcement_context.hpp"
#include "function_rules.hpp"
#include "session_state.hpp"

#include <array>
#include <utility>

namespace duckdb {

// Every distinct bind callback gets a slot, and every slot a wrapper function of its own that runs the check and then
// calls the callback of its slot. The wrapper only depends on its own address, so functions that other extensions
// copy from the catalog after it was wrapped still reach their original callback.
static constexpr idx_t SLOT_COUNT = 1024;

namespace {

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

} // namespace

static Guards &GetGuards();
static void WrapScalarFunctions(DatabaseInstance &db, SchemaCatalogEntry &schema);

static void CheckBind(ClientContext &context, TableFunctionBindInput &input) {
	if (!input.binder) {
		// binds that do not come from a query (a scan that an extension sets up itself) are not calls by the user
		return;
	}
	auto enforcement = AccessPoliciesState::Enforcement(context);
	if (enforcement) {
		FunctionRules::Check(FunctionKind::TABLE, enforcement->paths,
		                     input.table_function.GetName().GetIdentifierName(), input.inputs, input.named_parameters);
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
static std::array<table_function_bind_t, SLOT_COUNT> MakeBindWrappers(std::index_sequence<SLOTS...>) {
	return {{GuardedBind<SLOTS>...}};
}
template <size_t... SLOTS>
static std::array<table_function_bind_replace_t, SLOT_COUNT> MakeBindReplaceWrappers(std::index_sequence<SLOTS...>) {
	return {{GuardedBindReplace<SLOTS>...}};
}
template <size_t... SLOTS>
static std::array<table_function_bind_operator_t, SLOT_COUNT> MakeBindOperatorWrappers(std::index_sequence<SLOTS...>) {
	return {{GuardedBindOperator<SLOTS>...}};
}

namespace {

struct Guards {
	Guards()
	    : binds(MakeBindWrappers(std::make_index_sequence<SLOT_COUNT>())),
	      bind_replaces(MakeBindReplaceWrappers(std::make_index_sequence<SLOT_COUNT>())),
	      bind_operators(MakeBindOperatorWrappers(std::make_index_sequence<SLOT_COUNT>())) {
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

} // namespace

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

void BindWrappers::WrapTableFunctions(DatabaseInstance &db) {
	auto &guards = GetGuards();
	lock_guard<mutex> guard(guards.lock);
	auto &catalog = Catalog::GetSystemCatalog(db).Cast<DuckCatalog>();
	catalog.ScanSchemas([&](SchemaCatalogEntry &schema) {
		WrapScalarFunctions(db, schema);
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

//===--------------------------------------------------------------------===//
// Scalar functions
//===--------------------------------------------------------------------===//
// The few scalar functions that are refused get the same treatment, with a slot for each distinct bind callback
// (nullptr included: a function without one gets a wrapper all the same)
static constexpr idx_t SCALAR_SLOT_COUNT = 16;

template <idx_t SLOT>
static unique_ptr<FunctionData> GuardedScalarBind(BindScalarFunctionInput &input);

template <size_t... SLOTS>
static std::array<bind_scalar_function_t, SCALAR_SLOT_COUNT> MakeScalarBindWrappers(std::index_sequence<SLOTS...>) {
	return {{GuardedScalarBind<SLOTS>...}};
}

namespace {

struct ScalarGuards {
	ScalarGuards()
	    : wrappers(MakeScalarBindWrappers(std::make_index_sequence<SCALAR_SLOT_COUNT>())),
	      wrapper_set(wrappers.begin(), wrappers.end()) {
	}

	std::array<bind_scalar_function_t, SCALAR_SLOT_COUNT> originals {};
	std::array<bind_scalar_function_t, SCALAR_SLOT_COUNT> wrappers;
	unordered_set<bind_scalar_function_t> wrapper_set;
	unordered_map<bind_scalar_function_t, idx_t> slot_of_original;

	//! The wrapper of the callback, or nullptr when no slot is left
	bind_scalar_function_t Wrap(bind_scalar_function_t callback) {
		if (callback && wrapper_set.count(callback) > 0) {
			return callback;
		}
		auto entry = slot_of_original.find(callback);
		if (entry != slot_of_original.end()) {
			return wrappers[entry->second];
		}
		auto slot = slot_of_original.size();
		if (slot >= SCALAR_SLOT_COUNT) {
			return nullptr;
		}
		originals[slot] = callback;
		slot_of_original[callback] = slot;
		return wrappers[slot];
	}
};

} // namespace

static ScalarGuards &GetScalarGuards() {
	static ScalarGuards guards;
	return guards;
}

template <idx_t SLOT>
static unique_ptr<FunctionData> GuardedScalarBind(BindScalarFunctionInput &input) {
	auto &context = input.GetClientContext();
	auto enforcement = AccessPoliciesState::Enforcement(context);
	if (enforcement) {
		FunctionRules::Check(FunctionKind::SCALAR, enforcement->paths,
		                     input.GetBoundFunction().GetName().GetIdentifierName(), {}, {});
	}
	auto original = GetScalarGuards().originals[SLOT];
	return original ? original(input) : nullptr;
}

static void WrapScalarFunctions(DatabaseInstance &db, SchemaCatalogEntry &schema) {
	auto &guards = GetScalarGuards();
	for (auto &name : FunctionRules::RefusedScalarFunctions()) {
		auto entry = schema.GetEntry(CatalogTransaction::GetSystemTransaction(db), CatalogType::SCALAR_FUNCTION_ENTRY,
		                             Identifier(name));
		if (!entry || entry->type != CatalogType::SCALAR_FUNCTION_ENTRY) {
			continue;
		}
		entry->Cast<ScalarFunctionCatalogEntry>().functions.ApplyToFunctions([&](ScalarFunction &function) {
			auto wrapper = guards.Wrap(function.GetBindCallback());
			if (wrapper) {
				function.SetBindCallback(wrapper);
			} else {
				GetGuards().complete = false;
			}
		});
	}
}

bool BindWrappers::IsComplete() {
	return GetGuards().complete;
}

} // namespace duckdb
