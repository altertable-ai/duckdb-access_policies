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
#include "duckdb/common/named_parameter_map.hpp"

namespace duckdb {

struct EnforcementContext;

class FunctionGuard {
public:
	//! Wraps the bind callbacks of every table function in the system catalog. Functions that are already wrapped
	//! are left as they are, so this can run again after another extension registers functions
	static void WrapTableFunctions(DatabaseInstance &db);
	//! Whether every table function could be wrapped. When one could not (there is a fixed number of wrappers),
	//! connections with policies refuse every statement
	static bool IsComplete();
	//! Throws when a call to the table function is refused in this connection
	static void CheckCall(EnforcementContext &enforcement, const string &function_name, const vector<Value> &inputs,
	                      const named_argument_map_t &named_parameters);
};

} // namespace duckdb
