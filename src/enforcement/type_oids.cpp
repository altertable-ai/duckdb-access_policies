#include "type_oids.hpp"

#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/execution/expression_executor_state.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "upstream_compat.hpp"

namespace duckdb {

namespace {

//! The oids that have been given, over the rows of one scan. Mirrors DuckDB (DuckDBTypesFunction, duckdb_types.cpp):
//! duckdb_types() has no local state, so DuckDB scans it on one thread, and one local state here sees every row in
//! order
struct GivenOids : public FunctionLocalState {
	unordered_set<int64_t> given;
};

unique_ptr<FunctionLocalState> InitGivenOids(ExpressionState &, const BoundFunctionExpression &, FunctionData *) {
	return make_uniq<GivenOids>();
}

//! (type_oid, internal, logical_type) -> the oid of the row, or NULL when an earlier row has it
void GiveOids(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &given = ExecuteFunctionState::GetFunctionState(state)->Cast<GivenOids>().given;
	VectorIterator<int64_t> oids(args.data[0]);
	VectorIterator<bool> internal(args.data[1]);
	VectorIterator<string_t> logical_types(args.data[2]);
	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto result_data = FlatVector::GetDataMutable<int64_t>(result);
	auto &validity = FlatVector::ValidityMutable(result);
	for (idx_t row = 0; row < args.size(); row++) {
		auto is_internal = internal[row];
		auto logical_type = logical_types[row];
		auto row_oid = oids[row];
		optional<int64_t> oid;
		if (is_internal.IsValid() && is_internal.GetValue() && logical_type.IsValid()) {
			oid = UpstreamCompat::BuiltInTypeOid(logical_type.GetValue().GetString());
		} else if (row_oid.IsValid()) {
			oid = row_oid.GetValue();
		}
		if (!oid || !given.insert(*oid).second) {
			validity.SetInvalid(row);
			continue;
		}
		result_data[row] = *oid;
	}
}

} // namespace

namespace TypeOids {

unique_ptr<LogicalOperator> GiveAgain(LogicalGet &get, unique_ptr<LogicalOperator> filter, TableIndex scan_index,
                                      idx_t visible_columns, idx_t oid_position, idx_t internal_position,
                                      idx_t logical_type_position) {
	get.ResolveOperatorTypes();
	filter->ResolveOperatorTypes();
	auto bindings = get.GetColumnBindings();
	auto column = [&](idx_t position) {
		return make_uniq<BoundColumnRefExpression>(get.types[position], bindings[position]);
	};
	vector<unique_ptr<Expression>> expressions;
	for (idx_t i = 0; i < visible_columns; i++) {
		if (i != oid_position) {
			expressions.push_back(column(i));
			continue;
		}
		vector<unique_ptr<Expression>> arguments;
		arguments.push_back(column(i));
		arguments.push_back(column(internal_position));
		arguments.push_back(column(logical_type_position));
		ScalarFunction give_oids("access_policies_type_oid",
		                         {LogicalType::BIGINT, LogicalType::BOOLEAN, LogicalType::VARCHAR}, LogicalType::BIGINT,
		                         GiveOids);
		give_oids.SetInitStateCallback(InitGivenOids);
		give_oids.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
		give_oids.SetStability(FunctionStability::VOLATILE);
		expressions.push_back(
		    make_uniq<BoundFunctionExpression>(BoundScalarFunction(give_oids), std::move(arguments), nullptr));
	}
	auto projection = make_uniq<LogicalProjection>(scan_index, std::move(expressions));
	projection->children.push_back(std::move(filter));
	projection->ResolveOperatorTypes();
	return std::move(projection);
}

} // namespace TypeOids

} // namespace duckdb
