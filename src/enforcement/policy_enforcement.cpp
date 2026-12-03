#include "policy_enforcement.hpp"

#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/planner/expression/bound_subquery_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/operator/logical_explain.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/tableref/bound_at_clause.hpp"
#include "enforcement_context.hpp"
#include "function_guard.hpp"
#include "scan_protection.hpp"
#include "session_state.hpp"
#include "statement_guard.hpp"

namespace duckdb {

//! Every operator of a plan, including those of subqueries in expressions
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

//! A scan of a table, and the handle of the table in the resolver
struct TableScan {
	reference<unique_ptr<LogicalOperator>> scan;
	idx_t table;
};

static optional_ptr<EnforcementContext> GetEnforcement(ClientContext &context) {
	auto enforcement = AccessPoliciesState::Enforcement(context);
	if (enforcement && !FunctionGuard::IsComplete()) {
		throw PermissionException("access_policies: every statement is refused: some table functions could not be "
		                          "guarded (too many distinct table functions are registered)");
	}
	return enforcement;
}

void PolicyEnforcement::PreBind(PlannerExtensionInput &input, SQLStatement &statement) {
	auto enforcement = GetEnforcement(input.context);
	if (enforcement) {
		StatementGuard::CheckStatement(*enforcement, statement);
	}
}

void PolicyEnforcement::PostBind(PlannerExtensionInput &input, BoundStatement &statement) {
	auto &context = input.context;
	auto enforcement = GetEnforcement(context);
	if (!enforcement || !statement.plan) {
		return;
	}
	auto &root = statement.plan;
	if (root->type == LogicalOperatorType::LOGICAL_PREPARE || root->type == LogicalOperatorType::LOGICAL_EXECUTE) {
		// the prepared statement is planned (and checked) on its own
		return;
	}
	PlanWalker walker;
	walker.Walk(root);

	vector<WriteCheck> writes;
	for (auto &op : walker.operators) {
		StatementGuard::CheckOperator(*enforcement, op, writes);
	}
	vector<TableScan> table_scans;
	for (auto &scan : walker.scans) {
		auto &get = scan.get()->Cast<LogicalGet>();
		auto table = get.GetTable();
		if (!table) {
			FunctionGuard::CheckCall(*enforcement, get.function.GetName().GetIdentifierName(), get.parameters,
			                         get.named_parameters);
			continue;
		}
		StatementGuard::CheckNotMetadata(context, *table, "reading table " + table->name.GetIdentifierName());
		optional<TableVersion> version;
		if (get.at_clause) {
			version = TableVersion {get.at_clause->Unit().GetIdentifierName(), get.at_clause->GetValue()};
		}
		table_scans.push_back({scan, enforcement->resolver.Add(*table, std::move(version))});
	}

	// the tables of all the writes and reads are resolved together, on the first Get
	for (auto &write : writes) {
		StatementGuard::CheckWrite(*enforcement, write);
	}
	for (auto &table_scan : table_scans) {
		ProtectScan(context, input.binder, table_scan.scan.get(), enforcement->resolver.Get(table_scan.table));
	}

	if (root->type == LogicalOperatorType::LOGICAL_EXPLAIN) {
		auto &explain = root->Cast<LogicalExplain>();
		if (!explain.logical_plan_unopt.empty()) {
			explain.logical_plan_unopt = explain.children[0]->ToString(context, explain.format);
		}
	}
}

} // namespace duckdb
