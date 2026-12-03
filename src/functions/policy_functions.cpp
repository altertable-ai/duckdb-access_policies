#include "policy_functions.hpp"

#include "duckdb/execution/expression_executor_state.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "session_state.hpp"

namespace duckdb {

static void PrincipalFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	// the latched policies of the connection running the expression - never anything SQL can set
	auto policies = AccessPoliciesState::LatchedPolicies(state.GetContext());
	Value principal(LogicalType::VARCHAR);
	if (policies) {
		auto &name = policies->principal;
		if (name) {
			principal = Value(*name);
		}
	}
	result.SetValue(0, principal);
	result.SetVectorType(VectorType::CONSTANT_VECTOR);
}

static void AttributeFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto policies = AccessPoliciesState::LatchedPolicies(state.GetContext());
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

} // namespace duckdb
