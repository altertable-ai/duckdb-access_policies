//===----------------------------------------------------------------------===//
//                         access_policies
//
// visibility_rules.hpp
//
// How `visible` applies to functions, as their rules say (function_rules.hpp): a catalog listing keeps the rows of
// visible objects, a function given the name of a hidden table or catalog fails as for a missing one, and functions
// that would tell about hidden objects are refused.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "visibility.hpp"

namespace duckdb {

class Binder;
class LogicalOperator;

class VisibilityRules {
public:
	//! Before an allowed table function binds: refuses the functions that `visible` refuses, and fails on a hidden
	//! table or catalog argument as the function does on a missing one
	static void Check(ClientContext &context, Visibility &visibility, const string &function,
	                  const vector<Value> &inputs);
	//! Before a scalar function with a rule binds: current_setting() of the policies' own setting fails as for an
	//! unknown setting
	static void CheckScalar(BindScalarFunctionInput &input);
	//! After the scan of a table function binds: puts the scan of a listing in a secure view that keeps the rows of
	//! visible objects (and, for the settings, all but the policies' own)
	static void ProtectListing(Binder &binder, Visibility &visibility, unique_ptr<LogicalOperator> &slot);
};

} // namespace duckdb
