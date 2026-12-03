#include "mask_binder.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/execution/expression_executor_state.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression_binder.hpp"
#include "duckdb/planner/expression_iterator.hpp"

namespace duckdb {

static constexpr const char *VALUE_NAME = "val";

//! Refuses what a mask may not contain, and resolves its functions in the system catalog only, so that a macro the
//! user creates cannot stand in for a function the mask calls
static void PrepareMaskExpression(ParsedExpression &expr, const string &policy) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::SUBQUERY:
		throw BinderException("access_policies: mask \"%s\" cannot contain a subquery", policy);
	case ExpressionClass::PARAMETER:
		throw BinderException("access_policies: mask \"%s\" cannot contain a parameter", policy);
	case ExpressionClass::FUNCTION: {
		auto &function = expr.Cast<FunctionExpression>();
		auto &name = function.GetQualifiedName();
		auto function_name = StringUtil::Lower(name.Name().GetIdentifierName());
		if (function_name == "getvariable" || function_name == "current_setting") {
			throw BinderException("access_policies: mask \"%s\" cannot call %s: its value can be changed by the "
			                      "user of the connection",
			                      policy, function_name);
		}
		auto catalog = name.Catalog().GetIdentifierName();
		auto schema = name.Schema().GetIdentifierName();
		auto built_in_schema = schema.empty() || StringUtil::CIEquals(schema, DEFAULT_SCHEMA) ||
		                       StringUtil::CIEquals(schema, "pg_catalog");
		if (catalog.empty() ? !built_in_schema : !StringUtil::CIEquals(catalog, SYSTEM_CATALOG)) {
			throw BinderException("access_policies: mask \"%s\" can only call built-in functions, not %s", policy,
			                      name.ToString());
		}
		function.SetQualifiedName(Identifier(SYSTEM_CATALOG), Identifier(schema.empty() ? DEFAULT_SCHEMA : schema),
		                          name.Name());
		break;
	}
	default:
		break;
	}
	ParsedExpressionIterator::EnumerateChildren(expr,
	                                            [&](ParsedExpression &child) { PrepareMaskExpression(child, policy); });
}

//===--------------------------------------------------------------------===//
// Casting the result to the column's type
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

//! Wraps the mask in access_policies_mask(), which casts it to the column's type
static unique_ptr<Expression> CastMaskResult(ClientContext &context, unique_ptr<Expression> mask,
                                             const LogicalType &target, const string &policy, const string &column) {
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

//===--------------------------------------------------------------------===//
// Binding
//===--------------------------------------------------------------------===//
unique_ptr<Expression> BindMask(ClientContext &context, Binder &binder, const MaskPolicy &mask,
                                const BoundColumnRefExpression &value, const string &column) {
	auto &type = value.GetReturnType();
	unique_ptr<Expression> result;
	// `val` is bound to a table index of its own, and then replaced by the column
	auto value_index = binder.GenerateTableIndex();
	try {
		Parser parser(context);
		auto expressions = parser.ParseExpressionList(mask.ExpressionFor(type));
		if (expressions.size() != 1) {
			throw ParserException("expected a single expression");
		}
		PrepareMaskExpression(*expressions[0], mask.name);
		auto mask_binder = Binder::CreateBinder(context);
		vector<Identifier> names {Identifier(VALUE_NAME)};
		vector<LogicalType> types {type};
		mask_binder->bind_context.AddGenericBinding(value_index, Identifier("access_policies_mask_input"), names,
		                                            types);
		ExpressionBinder expression_binder(*mask_binder, context);
		result = expression_binder.Bind(expressions[0]);
	} catch (std::exception &ex) {
		ErrorData error(ex);
		throw BinderException("access_policies: cannot apply mask \"%s\" to column %s (%s): %s", mask.name, column,
		                      type.ToString(), error.RawMessage());
	}
	bool foreign_reference = false;
	ExpressionIterator::EnumerateExpression(result, [&](unique_ptr<Expression> &child) {
		if (child->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
			return;
		}
		auto &column_ref = child->Cast<BoundColumnRefExpression>();
		if (column_ref.Binding().table_index != value_index || column_ref.Depth() != 0) {
			foreign_reference = true;
			return;
		}
		child = value.Copy();
	});
	if (foreign_reference) {
		throw BinderException("access_policies: mask \"%s\" can only refer to %s", mask.name, VALUE_NAME);
	}
	return CastMaskResult(context, std::move(result), type, mask.name, column);
}

} // namespace duckdb
