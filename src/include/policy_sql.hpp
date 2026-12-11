//===----------------------------------------------------------------------===//
//                         access_policies
//
// policy_sql.hpp
//
// The SQL of masks and row filters, parsed and checked once, when the policy is created. Checking makes it independent
// of the session: functions and types resolve to built-in ones only, and tables must be named with their catalog and
// schema, so that nothing the user of the connection creates (macros, temporary tables, CTEs, the search path) can
// change what a policy does. The functions a policy may call are those of policy_catalog.hpp, which also restricts the
// binders that bind policies.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/parser/parsed_expression.hpp"

namespace duckdb {

//! An expression of a policy, ready to be bound: bind a copy of it
struct PolicyExpression {
	shared_ptr<const ParsedExpression> expression;
	//! The expression as written, for listing policies (`expression` pins its functions to built-in ones)
	string sql;
};

class PolicySQL {
public:
	//! A mask may use val, constants and built-in scalar functions
	static PolicyExpression PrepareMask(ClientContext &context, const string &sql, const string &policy);
	//! A row filter may also use subqueries over tables named with their catalog and schema
	static PolicyExpression PrepareFilter(ClientContext &context, const string &sql, const string &policy);
	//! NULL, the mask of the types that no overload of a mask names
	static PolicyExpression NullExpression();
};

} // namespace duckdb
