#include "own_setting.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/common/enums/show_behavior.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/parser/tableref/showref.hpp"
#include "policy_errors.hpp"
#include "statement_names.hpp"
#include "upstream_compat.hpp"

namespace duckdb {

namespace OwnSetting {

bool IsOwnSetting(const string &name) {
	return StringUtil::CIEquals(name, ACCESS_POLICIES_SETTING);
}

void HideInShow(ClientContext &context, SQLStatement &statement) {
	for (auto &show_ref : StatementNames::Shows(statement)) {
		auto &show = show_ref.get();
		if (show.show_type != ShowType::SHOW || show.query || show.qualified_name.Path().size() != 1 ||
		    !IsOwnSetting(show.GetTableName().GetIdentifierName())) {
			continue;
		}
		if (Settings::Get<ShowBehaviorSetting>(context) == ShowBehaviorType::SETTING) {
			throw UpstreamCompat::MissingShowSetting(show.qualified_name.ToString());
		}
		// describes a table of that name, without falling back to the setting
		show.show_type = ShowType::DESCRIBE;
	}
}

void CheckCurrentSetting(BindScalarFunctionInput &input) {
	// as current_setting() binds: its argument is a constant name
	auto name = input.GetNonNullConstant(0).GetValue<Identifier>();
	if (IsOwnSetting(name.GetIdentifierName())) {
		throw Catalog::UnrecognizedConfigurationError(input.GetClientContext(), name);
	}
}

} // namespace OwnSetting

} // namespace duckdb
