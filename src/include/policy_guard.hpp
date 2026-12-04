//===----------------------------------------------------------------------===//
//                         access_policies
//
// policy_guard.hpp
//
// Keeps the values that policies read out of the errors they raise. A policy reads the real values, of rows that
// row filters hide too, and the message of an error raised by a cast or a function often quotes its input
// ("Could not convert string 'x' to INT32"). Each part of a policy that can raise an error is evaluated by a function
// of the extension that raises, in its place, an error that names the policy and nothing else. Errors raised by
// error() with a constant message keep their message: it carries no value.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"

namespace duckdb {

class PolicyGuard {
public:
	//! Guards the parts of a bound policy expression that can raise an error. `policy` names it in the errors
	static void GuardExpression(ClientContext &context, unique_ptr<Expression> &expression, const string &policy);
	//! Guards the expressions of a plan that a row filter binds, and of its subqueries, except those of `skip` (the
	//! scan the filter applies to) and below
	static void GuardPlan(ClientContext &context, LogicalOperator &plan, optional_ptr<LogicalOperator> skip,
	                      const string &policy);
};

} // namespace duckdb
