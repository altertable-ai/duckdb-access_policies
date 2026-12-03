#include "policy_enforcement.hpp"

#include "duckdb/planner/operator/logical_explain.hpp"
#include "enforcement_context.hpp"
#include "function_guard.hpp"
#include "plan_protection.hpp"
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
	PlanProtection(*enforcement, input.binder).Enforce(root);

	if (root->type == LogicalOperatorType::LOGICAL_EXPLAIN) {
		auto &explain = root->Cast<LogicalExplain>();
		if (!explain.logical_plan_unopt.empty()) {
			explain.logical_plan_unopt = explain.children[0]->ToString(context, explain.format);
		}
	}
}

} // namespace duckdb
