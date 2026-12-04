//===----------------------------------------------------------------------===//
//                         access_policies
//
// function_rules.hpp
//
// How each table and pragma function is treated in a connection with policies. Every function of a build has a rule,
// and a function without one is refused, so that a function added by DuckDB or by an extension is refused until it is
// known to be safe. Functions that read or write files are allowed, but none of their arguments may be a closed path
// (see path_guard.hpp). access_policies_function_rules() lists the rules.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/common/named_parameter_map.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

namespace duckdb {

class PathGuard;

enum class FunctionKind : uint8_t { TABLE, PRAGMA, SCALAR };

class FunctionRules {
public:
	//! Throws when a call to the function is refused, or is given a closed path. Table functions are checked before
	//! they bind, because file readers read the file while they bind, and their errors may quote what they read.
	//! Pragmas that expand to SQL never get here: their SQL is checked like any statement. A table or pragma function
	//! without a rule is refused; a scalar function without one is allowed, as scalar functions compute from their
	//! arguments, except the few that have a rule
	static void Check(FunctionKind kind, PathGuard &paths, const string &name, const vector<Value> &inputs,
	                  const named_argument_map_t &named_parameters);
	//! The names of the scalar functions that are refused
	static vector<string> RefusedScalarFunctions();
	//! Registers access_policies_function_rules()
	static void Register(ExtensionLoader &loader);
};

} // namespace duckdb
