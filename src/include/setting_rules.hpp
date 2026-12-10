//===----------------------------------------------------------------------===//
//                         access_policies
//
// setting_rules.hpp
//
// Which settings a connection with policies may change. Settings can change what the SQL of policies computes
// (default_collation, TimeZone, integer_division, ...), where paths lead (file_search_path, home_directory) or other
// connections (global settings), so only the settings known to be safe may be changed, for the session only. Unknown
// settings are refused. Variables (SET VARIABLE) may be set: policies cannot read them.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/common/enums/set_scope.hpp"

namespace duckdb {

class PathGuard;
class Visibility;

class SettingRules {
public:
	//! Refuses a SET (`value` given) or RESET (`value` NULL) of a setting that may not be changed. With `visible`
	//! (`visibility` given), SET schema and SET search_path fail for a hidden catalog or schema as for a missing one
	static void Check(ClientContext &context, PathGuard &paths, optional_ptr<Visibility> visibility, const string &name,
	                  SetScope scope, optional_ptr<const Value> value);
	//! The settings that may be changed, as a table function: access_policies_setting_rules()
	static void Register(ExtensionLoader &loader);
};

} // namespace duckdb
