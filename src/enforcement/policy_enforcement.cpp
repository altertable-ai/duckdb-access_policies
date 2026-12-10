#include "policy_enforcement.hpp"

#include "duckdb/planner/operator/logical_explain.hpp"
#include "enforcement_context.hpp"
#include "plan_protection.hpp"
#include "session_state.hpp"
#include "statement_guard.hpp"
#include "visibility_guard.hpp"

namespace duckdb {

void PolicyEnforcement::PreBind(PlannerExtensionInput &input, SQLStatement &statement) {
	// with `visible`, the rebind after an error raises the error kept for it
	AccessPoliciesState::ThrowPendingError(input.context);
	auto enforcement = AccessPoliciesState::Enforcement(input.context);
	if (!enforcement) {
		return;
	}
	// first, so that the checks see the names of missing objects where the statement names hidden ones
	VisibilityGuard::PreBind(*enforcement, input.binder, statement);
	StatementGuard::CheckStatement(*enforcement, statement);
}

void PolicyEnforcement::PostBind(PlannerExtensionInput &input, BoundStatement &statement) {
	auto &context = input.context;
	auto enforcement = AccessPoliciesState::Enforcement(context);
	if (!enforcement || !statement.plan) {
		return;
	}
	auto &root = statement.plan;
	if (root->type == LogicalOperatorType::LOGICAL_PREPARE || root->type == LogicalOperatorType::LOGICAL_EXECUTE) {
		// the prepared statement is planned (and checked) on its own
		return;
	}
	PlanProtection(*enforcement, input.binder).Enforce(root);
	bool explained = root->type == LogicalOperatorType::LOGICAL_EXPLAIN;
	VisibilityGuard::PostBind(*enforcement, explained);

	if (explained) {
		auto &explain = root->Cast<LogicalExplain>();
		if (!explain.logical_plan_unopt.empty()) {
			explain.logical_plan_unopt = explain.children[0]->ToString(context, explain.format);
		}
	}
}

} // namespace duckdb
