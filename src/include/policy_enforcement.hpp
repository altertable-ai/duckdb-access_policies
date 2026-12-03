//===----------------------------------------------------------------------===//
//                         access_policies
//
// policy_enforcement.hpp
//
// Applies the policies of a connection to every statement it plans. Before binding, statements that are refused
// outright (ATTACH, LOAD, ...) are stopped and the paths of COPY are checked. After binding, before the optimizer
// runs, every read of a table that a policy matches is replaced by a secure view that applies the policies, and
// writes and DDL on such tables are refused.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/planner/planner_extension.hpp"

namespace duckdb {

class PolicyEnforcement {
public:
	static void PreBind(PlannerExtensionInput &input, SQLStatement &statement);
	static void PostBind(PlannerExtensionInput &input, BoundStatement &statement);
};

} // namespace duckdb
