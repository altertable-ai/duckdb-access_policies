#include "policy_guard.hpp"

#include "duckdb/common/error_data.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/execution/expression_executor_state.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression/bound_subquery_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "policy_errors.hpp"

namespace duckdb {

namespace {

constexpr const char *GUARD_FUNCTION = "access_policies_guard";

struct GuardData : public FunctionData {
	GuardData(unique_ptr<Expression> expression_p, string policy_p, vector<string> messages_p)
	    : expression(std::move(expression_p)), policy(std::move(policy_p)), messages(std::move(messages_p)) {
	}

	//! The guarded expression, which reads the arguments of the function by position
	unique_ptr<Expression> expression;
	string policy;
	//! The constant messages of the error() calls in the expression
	vector<string> messages;

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<GuardData>(expression->Copy(), policy, messages);
	}
	bool Equals(const FunctionData &other_p) const override {
		auto &other = other_p.Cast<GuardData>();
		return expression->Equals(*other.expression) && policy == other.policy && messages == other.messages;
	}
};

struct GuardState : public FunctionLocalState {
	GuardState(ClientContext &context, const Expression &expression) : executor(context, expression) {
	}

	ExpressionExecutor executor;
};

unique_ptr<FunctionLocalState> GuardInit(ExpressionState &state, const BoundFunctionExpression &expr,
                                         FunctionData *bind_data) {
	return make_uniq<GuardState>(state.GetContext(), *bind_data->Cast<GuardData>().expression);
}

void GuardFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &guard = ExecuteFunctionState::GetFunctionState(state)->Cast<GuardState>();
	try {
		guard.executor.ExecuteExpression(args, result);
	} catch (std::exception &ex) {
		ErrorData error(ex);
		switch (error.Type()) {
		case ExceptionType::INTERRUPT:
		case ExceptionType::OUT_OF_MEMORY:
		case ExceptionType::FATAL:
		case ExceptionType::INTERNAL:
			throw;
		default:
			break;
		}
		auto &data = state.expr.Cast<BoundFunctionExpression>().BindInfo()->Cast<GuardData>();
		if (std::find(data.messages.begin(), data.messages.end(), error.RawMessage()) != data.messages.end()) {
			// error() with a constant message, which the policy chose
			throw;
		}
		throw InvalidInputException(PolicyError::Format("%s raised an error, whose message is not shown: it could "
		                                                "carry the values that the policy reads",
		                                                data.policy));
	}
}

//! Whether the expression can be evaluated on its own, from the columns it reads
bool CanGuard(const Expression &expression) {
	switch (expression.GetExpressionClass()) {
	case ExpressionClass::BOUND_SUBQUERY:
	case ExpressionClass::BOUND_AGGREGATE:
	case ExpressionClass::BOUND_WINDOW:
	case ExpressionClass::BOUND_PARAMETER:
	case ExpressionClass::BOUND_DEFAULT:
	case ExpressionClass::BOUND_UNNEST:
	case ExpressionClass::BOUND_REF:
	case ExpressionClass::BOUND_LAMBDA_REF:
	case ExpressionClass::BOUND_EXPANDED:
		return false;
	default:
		break;
	}
	bool result = true;
	ExpressionIterator::EnumerateChildren(expression,
	                                      [&](const Expression &child) { result = result && CanGuard(child); });
	return result;
}

//! The constant messages of the error() calls in the expression
void CollectMessages(ClientContext &context, const Expression &expression, vector<string> &messages) {
	if (expression.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
		auto &function = expression.Cast<BoundFunctionExpression>();
		auto &children = function.GetChildren();
		if (function.Function().GetName() == "error" && children.size() == 1 && children[0]->IsFoldable()) {
			Value message;
			if (ExpressionExecutor::TryEvaluateScalar(context, *children[0], message) && !message.IsNull()) {
				messages.push_back(message.ToString());
			}
		}
	}
	ExpressionIterator::EnumerateChildren(expression,
	                                      [&](const Expression &child) { CollectMessages(context, child, messages); });
}

unique_ptr<Expression> Wrap(ClientContext &context, unique_ptr<Expression> expression, const string &policy) {
	vector<string> messages;
	CollectMessages(context, *expression, messages);
	// the columns that the expression reads become the arguments of the function, and the expression reads them by
	// position. Columns of an outer query (in a correlated subquery) stay correlated as arguments: decorrelation
	// rewrites them wherever they are
	vector<unique_ptr<Expression>> arguments;
	vector<LogicalType> argument_types;
	vector<pair<ColumnBinding, idx_t>> bindings;
	ExpressionIterator::EnumerateExpression(expression, [&](unique_ptr<Expression> &child) {
		if (child->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
			return;
		}
		auto &column = child->Cast<BoundColumnRefExpression>();
		auto type = column.GetReturnType();
		auto key = make_pair(column.Binding(), column.Depth());
		auto entry = std::find(bindings.begin(), bindings.end(), key);
		idx_t index = NumericCast<idx_t>(entry - bindings.begin());
		if (entry == bindings.end()) {
			bindings.push_back(key);
			argument_types.push_back(type);
			arguments.push_back(std::move(child));
		}
		child = make_uniq<BoundReferenceExpression>(type, index);
	});
	ScalarFunction function(GUARD_FUNCTION, argument_types, expression->GetReturnType(), GuardFunction);
	function.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	function.SetFallible();
	if (expression->IsVolatile()) {
		function.SetVolatile();
	}
	function.SetInitStateCallback(GuardInit);
	auto data = make_uniq<GuardData>(std::move(expression), policy, std::move(messages));
	return make_uniq<BoundFunctionExpression>(BoundScalarFunction(function), std::move(arguments), std::move(data));
}

} // namespace

void PolicyGuard::GuardExpression(ClientContext &context, unique_ptr<Expression> &expression, const string &policy) {
	if (expression->GetExpressionClass() == ExpressionClass::BOUND_SUBQUERY) {
		auto &subquery = expression->Cast<BoundSubqueryExpression>().SubqueryMutable();
		if (subquery.plan) {
			GuardPlan(context, *subquery.plan, nullptr, policy);
		}
	} else if (expression->CanThrow() && CanGuard(*expression)) {
		expression = Wrap(context, std::move(expression), policy);
		return;
	}
	ExpressionIterator::EnumerateChildren(
	    *expression, [&](unique_ptr<Expression> &child) { GuardExpression(context, child, policy); });
}

void PolicyGuard::GuardPlan(ClientContext &context, LogicalOperator &plan, optional_ptr<LogicalOperator> skip,
                            const string &policy) {
	if (&plan == skip.get()) {
		return;
	}
	LogicalOperatorVisitor::EnumerateExpressions(
	    plan, [&](unique_ptr<Expression> *expression) { GuardExpression(context, *expression, policy); });
	for (auto &child : plan.children) {
		GuardPlan(context, *child, skip, policy);
	}
}

} // namespace duckdb
