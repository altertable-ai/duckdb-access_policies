#define DUCKDB_EXTENSION_MAIN

#include "access_policies_extension.hpp"

#include "duckdb.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/planner/extension_callback.hpp"
#include "duckdb/planner/planner_extension.hpp"
#include "bind_wrappers.hpp"
#include "function_rules.hpp"
#include "setting_rules.hpp"
#include "policy_enforcement.hpp"
#include "policy_statements.hpp"
#include "session_state.hpp"
#include "type_strings.hpp"

namespace duckdb {

//! Guards the functions of extensions that load after this one
class AccessPoliciesExtensionCallback : public ExtensionCallback {
public:
	void OnExtensionLoaded(DatabaseInstance &db, const string &name) override {
		BindWrappers::WrapFunctions(db);
	}
};

static void LoadInternal(ExtensionLoader &loader) {
	auto &db = loader.GetDatabaseInstance();
	auto &config = DBConfig::GetConfig(db);

	config.AddExtensionOption(
	    ACCESS_POLICIES_SETTING,
	    "The `visible` allow-list of this connection, as JSON. It can be set once per connection, "
	    "and cannot be changed or reset afterwards",
	    LogicalType::VARCHAR, Value(), SetAccessPolicies, SetScope::SESSION);
	config.AddExtensionOption(LOCK_SETTING,
	                          "Locks the access policies of this connection: once true, they cannot be created or "
	                          "dropped, and the setting cannot be changed or reset",
	                          LogicalType::BOOLEAN, Value::BOOLEAN(false), SetLockAccessPolicies, SetScope::SESSION);

	PolicyStatements::Register(loader);
	FunctionRules::Register(loader);
	SettingRules::Register(loader);

	PlannerExtension planner_extension;
	planner_extension.pre_bind_function = PolicyEnforcement::PreBind;
	planner_extension.post_bind_function = PolicyEnforcement::PostBind;
	PlannerExtension::Register(config, std::move(planner_extension));

	ExtensionCallback::Register(config, make_shared_ptr<AccessPoliciesExtensionCallback>());
	BindWrappers::WrapFunctions(db);
	TypeStrings::WrapParsing(db);
}

void AccessPoliciesExtension::Load(ExtensionLoader &loader) {
	LoadInternal(loader);
}

std::string AccessPoliciesExtension::Name() {
	return "access_policies";
}

std::string AccessPoliciesExtension::Version() const {
#ifdef EXT_VERSION_ACCESS_POLICIES
	return EXT_VERSION_ACCESS_POLICIES;
#else
	return "";
#endif
}

} // namespace duckdb

extern "C" {

DUCKDB_CPP_EXTENSION_ENTRY(access_policies, loader) {
	duckdb::LoadInternal(loader);
}
}
