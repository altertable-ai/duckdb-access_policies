//===----------------------------------------------------------------------===//
//                         access_policies
//
// policy_sql.hpp
//
// Checks the SQL of masks and row filters before it is bound, and makes it independent of the session: functions
// resolve to built-in functions only, and tables must be named with their catalog and schema, so that nothing the
// user of the connection creates (macros, temporary tables, CTEs, the search path) can change what a policy does.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/parser/parsed_expression.hpp"

namespace duckdb {

class PolicySQL {
public:
	//! Parses a single expression of a policy
	static unique_ptr<ParsedExpression> Parse(ClientContext &context, const string &sql);
	//! A mask may use val, constants and built-in scalar functions
	static void PrepareMask(ParsedExpression &expr, const string &policy);
	//! A row filter may also use subqueries over tables named with their catalog and schema
	static void PrepareFilter(ParsedExpression &expr, const string &policy);
};

} // namespace duckdb
