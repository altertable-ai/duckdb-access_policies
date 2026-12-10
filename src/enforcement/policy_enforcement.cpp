#include "policy_enforcement.hpp"

#include "duckdb/parser/statement/drop_statement.hpp"
#include "duckdb/planner/operator/logical_explain.hpp"
#include "enforcement_context.hpp"
#include "plan_protection.hpp"
#include "session_state.hpp"
#include "statement_guard.hpp"
#include "visibility.hpp"

namespace duckdb {

void PolicyEnforcement::PreBind(PlannerExtensionInput &input, SQLStatement &statement) {
	// with `visible`, the rebind after a catalog error raises the error again, without its suggestions
	AccessPoliciesState::ThrowPendingError(input.context);
	auto enforcement = AccessPoliciesState::Enforcement(input.context);
	if (enforcement) {
		StatementGuard::CheckStatement(*enforcement, statement);
		if (enforcement->visibility) {
			VisibilityLookups::Install(input.binder, input.context);
			if (statement.type == StatementType::DROP_STATEMENT) {
				VisibilityLookups::CheckDrop(input.context, *enforcement->visibility,
				                             statement.Cast<DropStatement>());
			}
		}
	}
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

	if (root->type == LogicalOperatorType::LOGICAL_EXPLAIN) {
		auto &explain = root->Cast<LogicalExplain>();
		if (!explain.logical_plan_unopt.empty()) {
			explain.logical_plan_unopt = explain.children[0]->ToString(context, explain.format);
		}
	}
}

} // namespace duckdb
