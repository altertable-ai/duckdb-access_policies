#include "policy_functions.hpp"

#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/execution/expression_executor_state.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "session_state.hpp"

namespace duckdb {

//! The latched policies of the connection running the expression - never anything SQL can set
static shared_ptr<const AccessPolicies> LatchedPolicies(ExpressionState &state) {
	auto policies_state = AccessPoliciesState::Get(state.GetContext());
	if (!policies_state) {
		return nullptr;
	}
	return policies_state->GetPolicies();
}

static void PrincipalFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto policies = LatchedPolicies(state);
	if (!policies || !policies->has_principal) {
		result.SetValue(0, Value(LogicalType::VARCHAR));
	} else {
		result.SetValue(0, Value(policies->principal));
	}
	result.SetVectorType(VectorType::CONSTANT_VECTOR);
}

static void AttributeFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto policies = LatchedPolicies(state);
	UnaryExecutor::Execute<string_t, string_t>(args.data[0], result, args.size(),
	                                           [&](string_t name) -> optional<string_t> {
		                                           if (policies) {
			                                           auto entry = policies->attributes.find(name.GetString());
			                                           if (entry != policies->attributes.end()) {
				                                           return StringVector::AddString(result, entry->second);
			                                           }
		                                           }
		                                           return optional<string_t>();
	                                           });
}

void RegisterPolicyFunctions(ExtensionLoader &loader) {
	// The value is fixed for the connection once the setting is latched, but it is read at execution: a statement
	// may be planned before the host sets it
	ScalarFunction principal("access_policies_principal", {}, LogicalType::VARCHAR, PrincipalFunction);
	principal.SetStability(FunctionStability::CONSISTENT_WITHIN_QUERY);
	loader.RegisterFunction(principal);

	ScalarFunction attribute("access_policies_attribute", {LogicalType::VARCHAR}, LogicalType::VARCHAR,
	                         AttributeFunction);
	attribute.SetStability(FunctionStability::CONSISTENT_WITHIN_QUERY);
	loader.RegisterFunction(attribute);
}

//===--------------------------------------------------------------------===//
// Mask cast
//===--------------------------------------------------------------------===//
struct MaskCastData : public FunctionData {
	MaskCastData(const LogicalType &target_p, string policy_p, string column_p)
	    : target(target_p), policy(std::move(policy_p)), column(std::move(column_p)) {
	}

	LogicalType target;
	string policy;
	string column;

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<MaskCastData>(target, policy, column);
	}
	bool Equals(const FunctionData &other_p) const override {
		auto &other = other_p.Cast<MaskCastData>();
		return target == other.target && policy == other.policy && column == other.column;
	}
};

static void MaskCastFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &expr = state.expr.Cast<BoundFunctionExpression>();
	auto &data = expr.BindInfo()->Cast<MaskCastData>();
	if (args.data[0].GetType() == result.GetType()) {
		result.Reference(args.data[0]);
		return;
	}
	string error;
	if (!VectorOperations::TryCast(state.GetContext(), args.data[0], result, args.size(), &error)) {
		throw InvalidInputException("access_policies: the value of mask \"%s\" cannot be cast to the type of column "
		                            "%s (%s): %s",
		                            data.policy, data.column, data.target.ToString(), error);
	}
}

unique_ptr<Expression> CastMaskResult(ClientContext &context, unique_ptr<Expression> mask, const LogicalType &target,
                                      const string &policy, const string &column) {
	auto source = mask->GetReturnType();
	if (source.id() == LogicalTypeId::SQLNULL) {
		mask = BoundCastExpression::AddCastToType(context, std::move(mask), target);
	} else if (source.id() == LogicalTypeId::STRING_LITERAL) {
		mask = BoundCastExpression::AddCastToType(context, std::move(mask), LogicalType::VARCHAR);
	} else if (source.id() == LogicalTypeId::INTEGER_LITERAL) {
		mask = BoundCastExpression::AddCastToType(context, std::move(mask), IntegerLiteral::GetType(source));
	}
	source = mask->GetReturnType();
	// the result is always wrapped, also when no cast is needed: the function has no statistics callback, so the
	// statistics of the masked column (its real minimum and maximum, say) never reach the rest of the query
	ScalarFunction function("access_policies_mask", {source}, target, MaskCastFunction);
	function.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	if (source != target) {
		function.SetFallible();
	}
	vector<unique_ptr<Expression>> children;
	children.push_back(std::move(mask));
	return make_uniq<BoundFunctionExpression>(BoundScalarFunction(function), std::move(children),
	                                          make_uniq<MaskCastData>(target, policy, column));
}

} // namespace duckdb
