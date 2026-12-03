#include "setting_rules.hpp"

#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/execution/operator/helper/physical_set.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "path_guard.hpp"
#include "policy_errors.hpp"

namespace duckdb {

namespace {

enum class SettingAccess : uint8_t {
	ALLOWED,
	//! The value is a path, which must not be closed
	CHECK_PATH
};

//! The settings that a connection with policies may change for its session, by their canonical name. None of them
//! changes what the SQL of policies computes: policies name their tables in full, so the search path does not matter
const case_insensitive_map_t<SettingAccess> &Rules() {
	static const case_insensitive_map_t<SettingAccess> rules {
	    {"schema", SettingAccess::ALLOWED},
	    {"search_path", SettingAccess::ALLOWED},
	    {"enable_optimizer", SettingAccess::ALLOWED},
	    {"disabled_optimizers", SettingAccess::ALLOWED},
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

//===--------------------------------------------------------------------===//
// access_policies_setting_rules()
//===--------------------------------------------------------------------===//
struct RulesState : public GlobalTableFunctionState {
	vector<pair<string, SettingAccess>> rules;
	idx_t offset = 0;
};

unique_ptr<FunctionData> RulesBind(ClientContext &context, TableFunctionBindInput &input,
                                   vector<LogicalType> &return_types, vector<Identifier> &names) {
	names.emplace_back("setting_name");
	names.emplace_back("checks_paths");
	return_types = {LogicalType::VARCHAR, LogicalType::BOOLEAN};
	return nullptr;
}

unique_ptr<GlobalTableFunctionState> RulesInit(ClientContext &context, TableFunctionInitInput &input) {
	auto state = make_uniq<RulesState>();
	for (auto &entry : Rules()) {
		state->rules.emplace_back(entry.first, entry.second);
	}
	std::sort(
	    state->rules.begin(), state->rules.end(),
	    [](const pair<string, SettingAccess> &a, const pair<string, SettingAccess> &b) { return a.first < b.first; });
	return std::move(state);
}

void RulesFunction(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = input.global_state->Cast<RulesState>();
	idx_t count = 0;
	while (state.offset < state.rules.size() && count < STANDARD_VECTOR_SIZE) {
		auto &entry = state.rules[state.offset++];
		output.data[0].Append(Value(entry.first));
		output.data[1].Append(Value::BOOLEAN(entry.second == SettingAccess::CHECK_PATH));
		count++;
	}
}

} // namespace

void SettingRules::Check(PathGuard &paths, const string &name, SetScope scope, optional_ptr<const Value> value) {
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
}

void SettingRules::Register(ExtensionLoader &loader) {
	TableFunction rules("access_policies_setting_rules", {}, RulesFunction, RulesBind, RulesInit);
	loader.RegisterFunction(rules);
}

} // namespace duckdb
