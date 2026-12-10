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
static constexpr idx_t TABLE_SLOT_COUNT = 1024;
//! Only the few scalar functions that have a rule are wrapped (see FunctionRules::ScalarFunctionsWithRules)
static constexpr idx_t SCALAR_SLOT_COUNT = 16;

namespace {

//! The wrappers of one kind of bind callback, and the callbacks they call. A missing callback (nullptr) gets a slot
//! like any other, and its wrapper returns nothing after the check
template <class BIND_CALLBACK, idx_t COUNT>
struct GuardTable {
	explicit GuardTable(const std::array<BIND_CALLBACK, COUNT> &wrappers_p)
	    : wrappers(wrappers_p), wrapper_set(wrappers.begin(), wrappers.end()) {
	}

	std::array<BIND_CALLBACK, COUNT> originals {};
	std::array<BIND_CALLBACK, COUNT> wrappers;
	unordered_set<BIND_CALLBACK> wrapper_set;
	unordered_map<BIND_CALLBACK, idx_t> slot_of_original;

	bool IsWrapper(BIND_CALLBACK callback) const {
		return wrapper_set.count(callback) > 0;
	}
	//! The wrapper of the callback, or nullptr when no slot is left
	BIND_CALLBACK Wrap(BIND_CALLBACK callback) {
		if (IsWrapper(callback)) {
			return callback;
		}
		auto entry = slot_of_original.find(callback);
		if (entry != slot_of_original.end()) {
			return wrappers[entry->second];
		}
		auto slot = slot_of_original.size();
		if (slot >= COUNT) {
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

static void CheckBind(ClientContext &context, TableFunctionBindInput &input) {
	if (!input.binder) {
		// binds that do not come from a query (a scan that an extension sets up itself) are not calls by the user
		return;
	}
	auto enforcement = AccessPoliciesState::Enforcement(context);
	if (enforcement) {
		auto name = input.table_function.GetName().GetIdentifierName();
		FunctionRules::ResolveArguments(*enforcement, name, input.inputs);
		FunctionRules::Check(*enforcement, FunctionKind::TABLE, name, input.inputs, input.named_parameters);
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
template <idx_t SLOT>
static unique_ptr<FunctionData> GuardedScalarBind(BindScalarFunctionInput &input);
template <idx_t SLOT>
static void GuardedScalarResolveTypes(ResolveScalarFunctionTypesInput &input);

template <size_t... SLOTS>
static std::array<table_function_bind_t, TABLE_SLOT_COUNT> MakeBindWrappers(std::index_sequence<SLOTS...>) {
	return {{GuardedBind<SLOTS>...}};
}
template <size_t... SLOTS>
static std::array<table_function_bind_replace_t, TABLE_SLOT_COUNT>
MakeBindReplaceWrappers(std::index_sequence<SLOTS...>) {
	return {{GuardedBindReplace<SLOTS>...}};
}
template <size_t... SLOTS>
static std::array<table_function_bind_operator_t, TABLE_SLOT_COUNT>
MakeBindOperatorWrappers(std::index_sequence<SLOTS...>) {
	return {{GuardedBindOperator<SLOTS>...}};
}
template <size_t... SLOTS>
static std::array<bind_scalar_function_t, SCALAR_SLOT_COUNT> MakeScalarBindWrappers(std::index_sequence<SLOTS...>) {
	return {{GuardedScalarBind<SLOTS>...}};
}
template <size_t... SLOTS>
static std::array<resolve_scalar_types_t, SCALAR_SLOT_COUNT>
MakeScalarResolveTypesWrappers(std::index_sequence<SLOTS...>) {
	return {{GuardedScalarResolveTypes<SLOTS>...}};
}

namespace {

struct Guards {
	Guards()
	    : binds(MakeBindWrappers(std::make_index_sequence<TABLE_SLOT_COUNT>())),
	      bind_replaces(MakeBindReplaceWrappers(std::make_index_sequence<TABLE_SLOT_COUNT>())),
	      bind_operators(MakeBindOperatorWrappers(std::make_index_sequence<TABLE_SLOT_COUNT>())),
	      scalar_binds(MakeScalarBindWrappers(std::make_index_sequence<SCALAR_SLOT_COUNT>())),
	      scalar_resolve_types(MakeScalarResolveTypesWrappers(std::make_index_sequence<SCALAR_SLOT_COUNT>())) {
	}

	GuardTable<table_function_bind_t, TABLE_SLOT_COUNT> binds;
	GuardTable<table_function_bind_replace_t, TABLE_SLOT_COUNT> bind_replaces;
	GuardTable<table_function_bind_operator_t, TABLE_SLOT_COUNT> bind_operators;
	GuardTable<bind_scalar_function_t, SCALAR_SLOT_COUNT> scalar_binds;
	GuardTable<resolve_scalar_types_t, SCALAR_SLOT_COUNT> scalar_resolve_types;
	//! Guards the tables while functions are wrapped; the wrappers only read slots that were filled before
	mutex lock;
	atomic<bool> complete {true};

	//! Replaces `callback` by its wrapper, or records that no slot was left for it
	template <class TABLE, class BIND_CALLBACK>
	void Wrap(TABLE &table, BIND_CALLBACK &callback) {
		auto wrapper = table.Wrap(callback);
		if (wrapper) {
			callback = wrapper;
		} else {
			complete = false;
		}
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
	auto result = GetGuards().bind_replaces.originals[SLOT](context, input);
	auto enforcement = AccessPoliciesState::Enforcement(context);
	if (result && input.binder && enforcement) {
		// the errors of what the replacement names are located in its own SQL
		enforcement->hidden_names.AddReplacement(*result);
	}
	return result;
}

template <idx_t SLOT>
static unique_ptr<LogicalOperator> GuardedBindOperator(ClientContext &context, TableFunctionBindInput &input,
                                                       TableIndex bind_index, vector<Identifier> &return_names) {
	CheckBind(context, input);
	return GetGuards().bind_operators.originals[SLOT](context, input, bind_index, return_names);
}

template <idx_t SLOT>
static unique_ptr<FunctionData> GuardedScalarBind(BindScalarFunctionInput &input) {
	auto enforcement = AccessPoliciesState::Enforcement(input.GetClientContext());
	if (enforcement) {
		FunctionRules::CheckScalar(*enforcement, input);
	}
	auto original = GetGuards().scalar_binds.originals[SLOT];
	return original ? original(input) : nullptr;
}

template <idx_t SLOT>
static void GuardedScalarResolveTypes(ResolveScalarFunctionTypesInput &input) {
	auto enforcement = AccessPoliciesState::Enforcement(input.GetClientContext());
	if (enforcement) {
		FunctionRules::CheckScalarTypes(*enforcement, input.GetBoundFunction().GetName().GetIdentifierName());
	}
	GetGuards().scalar_resolve_types.originals[SLOT](input);
}

static void WrapTableFunctions(Guards &guards, SchemaCatalogEntry &schema) {
	// a missing callback is never called, so it needs no wrapper
	auto is_guarded = [](auto &table, auto callback) {
		return !callback || table.IsWrapper(callback);
	};
	schema.Scan(CatalogType::TABLE_FUNCTION_ENTRY, [&](CatalogEntry &entry) {
		// table macros share the catalog set of table functions; their bodies are bound like any query
		if (entry.type != CatalogType::TABLE_FUNCTION_ENTRY) {
			return;
		}
		auto &functions = entry.Cast<TableFunctionCatalogEntry>().functions;
		bool guarded = true;
		for (auto &function : functions.functions) {
			guarded = guarded && is_guarded(guards.binds, function->bind) &&
			          is_guarded(guards.bind_replaces, function->bind_replace) &&
			          is_guarded(guards.bind_operators, function->bind_operator);
		}
		if (guarded) {
			return;
		}
		// Each overload is replaced by a wrapped copy: a bind that is running holds on to the overload it took, and
		// calls its original callback
		functions.ApplyToFunctions([&](TableFunction &function) {
			if (function.bind) {
				guards.Wrap(guards.binds, function.bind);
			}
			if (function.bind_replace) {
				guards.Wrap(guards.bind_replaces, function.bind_replace);
			}
			if (function.bind_operator) {
				guards.Wrap(guards.bind_operators, function.bind_operator);
			}
		});
	});
}

static void WrapScalarFunctions(Guards &guards, DatabaseInstance &db, SchemaCatalogEntry &schema) {
	for (auto &name : FunctionRules::ScalarFunctionsWithRules()) {
		auto entry = schema.GetEntry(CatalogTransaction::GetSystemTransaction(db), CatalogType::SCALAR_FUNCTION_ENTRY,
		                             Identifier(name));
		if (!entry || entry->type != CatalogType::SCALAR_FUNCTION_ENTRY) {
			continue;
		}
		auto &functions = entry->Cast<ScalarFunctionCatalogEntry>().functions;
		bool guarded = true;
		for (auto &function : functions.functions) {
			// a function resolves its types before it binds; a missing callback is never called, so it needs no
			// wrapper
			auto resolve_types = function->GetResolveTypesCallback();
			guarded = guarded && guards.scalar_binds.IsWrapper(function->GetBindCallback()) &&
			          (!resolve_types || guards.scalar_resolve_types.IsWrapper(resolve_types));
		}
		if (guarded) {
			continue;
		}
		// every overload is wrapped, also one without a bind callback: the wrapper is where the check runs
		functions.ApplyToFunctions([&](ScalarFunction &function) {
			auto callback = function.GetBindCallback();
			guards.Wrap(guards.scalar_binds, callback);
			function.SetBindCallback(callback);
			auto resolve_types = function.GetResolveTypesCallback();
			if (resolve_types) {
				guards.Wrap(guards.scalar_resolve_types, resolve_types);
				function.SetResolveTypesCallback(resolve_types);
			}
		});
	}
}

void BindWrappers::WrapFunctions(DatabaseInstance &db) {
	auto &guards = GetGuards();
	lock_guard<mutex> guard(guards.lock);
	auto &catalog = Catalog::GetSystemCatalog(db).Cast<DuckCatalog>();
	catalog.ScanSchemas([&](SchemaCatalogEntry &schema) {
		WrapTableFunctions(guards, schema);
		WrapScalarFunctions(guards, db, schema);
	});
}

bool BindWrappers::IsComplete() {
	return GetGuards().complete;
}

} // namespace duckdb
