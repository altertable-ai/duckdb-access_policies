//===----------------------------------------------------------------------===//
//                         access_policies
//
// function_guard.hpp
//
// Checks calls to table functions in connections with policies, before the function binds: some functions are
// refused outright (they return the rows, history or files of tables without the policies), and no function may be
// given a closed path (see path_guard.hpp). The check runs before the bind of the function, because file readers
// already read the file while they bind (to detect its schema), and their errors may quote what they read.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/named_parameter_map.hpp"

namespace duckdb {

class FunctionGuard {
public:
	//! Wraps the bind callbacks of every table function in the system catalog. Functions that are already wrapped
	//! are left as they are, so this can run again after another extension registers functions
	static void WrapTableFunctions(DatabaseInstance &db);
	//! Why a table function is refused in a connection with policies, or an empty string if it is not
	static string RefusalReason(const string &function_name);
	//! Throws when a call to the table function is refused in this connection
	static void CheckCall(ClientContext &context, const string &function_name, const vector<Value> &inputs,
	                      const named_argument_map_t &named_parameters);
	//! The table functions that are refused, with the reason
	static const case_insensitive_map_t<string> &RefusedFunctions();
};

} // namespace duckdb
