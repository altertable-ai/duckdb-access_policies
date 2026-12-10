#include "setting_rules.hpp"

#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/execution/operator/helper/physical_set.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "path_guard.hpp"
#include "policy_errors.hpp"
#include "rules_listing.hpp"
#include "visibility.hpp"

namespace duckdb {

namespace {

enum class SettingAccess : uint8_t {
	ALLOWED,
	//! The value is a path, which must not be closed
	CHECK_PATH
};

//! The settings that a connection with policies may change for its session, by their canonical name. None of them
//! changes what the SQL of policies computes: policies name their tables in full and cannot read views, so the search
//! path does not matter
const case_insensitive_map_t<SettingAccess> &Rules() {
	static const case_insensitive_map_t<SettingAccess> rules {
	    {"schema", SettingAccess::ALLOWED},
	    {"search_path", SettingAccess::ALLOWED},
	    {"enable_optimizer", SettingAccess::ALLOWED},
	    {"enable_progress_bar", SettingAccess::ALLOWED},
	    {"enable_progress_bar_print", SettingAccess::ALLOWED},
	    {"progress_bar_time", SettingAccess::ALLOWED},
	    {"errors_as_json", SettingAccess::ALLOWED},
	    {"explain_output", SettingAccess::ALLOWED},
	    {"enable_profiling", SettingAccess::ALLOWED},
	    {"profiling_coverage", SettingAccess::ALLOWED},
	    {"profiling_output", SettingAccess::CHECK_PATH},
	};
	return rules;
}

} // namespace

void SettingRules::Check(ClientContext &context, PathGuard &paths, optional_ptr<Visibility> visibility,
                         const string &name, SetScope scope, optional_ptr<const Value> value) {
	if (scope == SetScope::VARIABLE) {
		// policies cannot read variables
		return;
	}
	if (StringUtil::CIEquals(name, ACCESS_POLICIES_SETTING)) {
		// the setting refuses to be changed once it is set
		return;
	}
	auto what = StringUtil::Format("%s %s", value ? "SET" : "RESET", name);
	auto option = DBConfig::GetOptionByName(Identifier(name));
	auto rule = option ? Rules().find(option->name) : Rules().end();
	if (rule == Rules().end()) {
		PolicyError::Refuse(what, "the setting is not known to leave the policies unchanged "
		                          "(access_policies_setting_rules() lists the settings that can be changed)");
	}
	if (PhysicalSet::GetSettingScope(*option, scope) != SetScope::SESSION) {
		PolicyError::Refuse(what, "a connection with policies can only change settings for its own session "
		                          "(SET SESSION)");
	}
	if (rule->second == SettingAccess::CHECK_PATH && value && !value->IsNull()) {
		paths.Check(value->ToString(), what);
	}
	bool schema = StringUtil::CIEquals(option->name, "schema");
	if (visibility && value && !value->IsNull() && (schema || StringUtil::CIEquals(option->name, "search_path"))) {
		VisibilityLookups::CheckSearchPath(context, *visibility, value->ToString(), schema);
	}
}

void SettingRules::Register(ExtensionLoader &loader) {
	RulesListing listing;
	listing.function_name = "access_policies_setting_rules";
	listing.columns = {{"setting_name", LogicalType::VARCHAR}, {"checks_paths", LogicalType::BOOLEAN}};
	listing.rows = [] {
		vector<vector<Value>> rows;
		for (auto &entry : Rules()) {
			rows.push_back({Value(entry.first), Value::BOOLEAN(entry.second == SettingAccess::CHECK_PATH)});
		}
		return rows;
	};
	listing.Register(loader);
}

} // namespace duckdb
