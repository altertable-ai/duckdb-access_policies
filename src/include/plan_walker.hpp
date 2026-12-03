//===----------------------------------------------------------------------===//
//                         access_policies
//
// plan_walker.hpp
//
// Lists the operators of a plan, including those of subqueries in expressions.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/planner/expression/bound_subquery_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"

namespace duckdb {

struct PlanWalker {
	vector<reference<LogicalOperator>> operators;
	//! The scans, as the slots that hold them, so that they can be replaced
	vector<reference<unique_ptr<LogicalOperator>>> scans;

	void Walk(unique_ptr<LogicalOperator> &op) {
		operators.push_back(*op);
		LogicalOperatorVisitor::EnumerateExpressions(*op,
		                                             [&](unique_ptr<Expression> *child) { WalkExpression(*child); });
		for (auto &child : op->children) {
			Walk(child);
		}
		if (op->type == LogicalOperatorType::LOGICAL_GET) {
			scans.push_back(op);
		}
	}

	void WalkExpression(unique_ptr<Expression> &expr) {
		ExpressionIterator::EnumerateExpression(expr, [&](Expression &child) {
			if (child.GetExpressionClass() != ExpressionClass::BOUND_SUBQUERY) {
				return;
			}
			auto &subquery = child.Cast<BoundSubqueryExpression>().SubqueryMutable();
			if (subquery.plan) {
				Walk(subquery.plan);
			}
		});
	}
};

} // namespace duckdb
