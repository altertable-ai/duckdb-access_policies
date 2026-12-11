//===----------------------------------------------------------------------===//
//                         access_policies
//
// rules_listing.hpp
//
// A table function that lists rules or policies of the extension (access_policies_function_rules(),
// access_policies_setting_rules(), duckdb_access_policies()), one row each, sorted by the first column.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"

namespace duckdb {

struct RulesListing {
	string function_name;
	//! Name and type of each column; the first column is a VARCHAR that the rows are sorted by
	vector<pair<string, LogicalType>> columns;
	//! The rows, one value per column
	std::function<vector<vector<Value>>(ClientContext &context)> rows;

	void Register(ExtensionLoader &loader) const;
};

} // namespace duckdb
