//===----------------------------------------------------------------------===//
//                         access_policies
//
// bind_wrappers.hpp
//
// Wraps the bind callbacks of table functions, so that a call is checked (see function_rules.hpp) before the function
// binds: file readers read the file while they bind, and their errors may quote what they read. The plan of the
// statement is checked again after binding, for the functions whose bind could not be wrapped in time.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"

namespace duckdb {

class BindWrappers {
public:
	//! Wraps the bind callbacks of every table function in the system catalog. Functions that are already wrapped
	//! are left as they are, so this can run again after another extension registers functions
	static void WrapTableFunctions(DatabaseInstance &db);
	//! Whether every table function could be wrapped. When one could not (there is a fixed number of wrappers),
	//! connections with policies refuse every statement
	static bool IsComplete();
};

} // namespace duckdb
