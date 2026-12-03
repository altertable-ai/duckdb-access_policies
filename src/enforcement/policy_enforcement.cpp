#include "policy_enforcement.hpp"

#include "duckdb/planner/operator/logical_explain.hpp"
#include "enforcement_context.hpp"
#include "function_guard.hpp"
#include "plan_walker.hpp"
#include "scan_protection.hpp"
#include "session_state.hpp"
#include "statement_guard.hpp"

namespace duckdb {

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
	ScanProtection protection(*enforcement, input.binder);
	auto table_scans = protection.AddScans(walker.scans);

	// the tables of all the writes and reads are resolved together, on the first Get, and the writes are refused
	// before any read is rewritten
	for (auto &write : writes) {
		StatementGuard::CheckWrite(*enforcement, write);
	}
	protection.Protect(table_scans);

	if (root->type == LogicalOperatorType::LOGICAL_EXPLAIN) {
		auto &explain = root->Cast<LogicalExplain>();
		if (!explain.logical_plan_unopt.empty()) {
			explain.logical_plan_unopt = explain.children[0]->ToString(context, explain.format);
		}
	}
}

} // namespace duckdb
