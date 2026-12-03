#include "policy_sql.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/query_node/set_operation_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/expressionlistref.hpp"
#include "duckdb/parser/tableref/joinref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"

namespace duckdb {

unique_ptr<ParsedExpression> PolicySQL::Parse(ClientContext &context, const string &sql) {
	Parser parser(context);
	auto expressions = parser.ParseExpressionList(sql);
	if (expressions.size() != 1) {
		throw ParserException("expected a single expression");
	}
	return std::move(expressions[0]);
}

namespace {

enum class PolicySQLKind { MASK, FILTER };

class PolicySQLChecker {
public:
	PolicySQLChecker(PolicySQLKind kind_p, const string &policy_p) : kind(kind_p), policy(policy_p) {
	}

	void CheckExpression(ParsedExpression &expr) {
		switch (expr.GetExpressionClass()) {
		case ExpressionClass::SUBQUERY: {
			if (kind == PolicySQLKind::MASK) {
				Fail("cannot contain a subquery");
			}
			auto &subquery = expr.Cast<SubqueryExpression>();
			if (subquery.Subquery()) {
				CheckStatement(*subquery.SubqueryMutable());
			}
			break;
		}
		case ExpressionClass::PARAMETER:
			Fail("cannot contain a parameter");
			break;
		case ExpressionClass::FUNCTION:
			QualifyFunction(expr.Cast<FunctionExpression>());
			break;
		default:
			break;
		}
		ParsedExpressionIterator::EnumerateChildren(expr, [&](ParsedExpression &child) { CheckExpression(child); });
	}

private:
	[[noreturn]] void Fail(const string &reason) const {
		throw BinderException("access_policies: %s \"%s\" %s", kind == PolicySQLKind::MASK ? "mask" : "row filter",
		                      policy, reason);
	}

	//! Functions always resolve to built-in functions, so that a macro the user creates cannot stand in for one
	void QualifyFunction(FunctionExpression &function) {
		auto &name = function.GetQualifiedName();
		auto function_name = StringUtil::Lower(name.Name().GetIdentifierName());
		if (function_name == "getvariable" || function_name == "current_setting") {
			Fail("cannot call " + function_name + ": its value can be changed by the user of the connection");
		}
		auto catalog = name.Catalog().GetIdentifierName();
		auto schema = name.Schema().GetIdentifierName();
		if (!catalog.empty() && !StringUtil::CIEquals(catalog, SYSTEM_CATALOG)) {
			Fail("can only call built-in functions, not " + name.ToString());
		}
		if (catalog.empty() && !schema.empty() && !StringUtil::CIEquals(schema, DEFAULT_SCHEMA) &&
		    !StringUtil::CIEquals(schema, "pg_catalog")) {
			Fail("can only call built-in functions, not " + name.ToString());
		}
		function.SetQualifiedName(Identifier(SYSTEM_CATALOG), Identifier(schema.empty() ? DEFAULT_SCHEMA : schema),
		                          name.Name());
	}

	void CheckStatement(SelectStatement &statement) {
		if (!statement.node) {
			Fail("contains an empty subquery");
		}
		CheckNode(*statement.node);
	}

	void CheckNode(QueryNode &node) {
		if (!node.cte_map.map.empty()) {
			Fail("cannot use WITH: name tables with their catalog and schema instead");
		}
		ParsedExpressionIterator::EnumerateQueryNodeModifiers(
		    node, [&](unique_ptr<ParsedExpression> &child) { CheckExpression(*child); });
		switch (node.type) {
		case QueryNodeType::SELECT_NODE: {
			auto &select = node.Cast<SelectNode>();
			for (auto &expr : select.select_list) {
				CheckExpression(*expr);
			}
			for (auto &expr : select.groups.group_expressions) {
				CheckExpression(*expr);
			}
			for (auto expr : {select.where_clause.get(), select.having.get(), select.qualify.get()}) {
				if (expr) {
					CheckExpression(*expr);
				}
			}
			if (select.from_table) {
				CheckTableRef(*select.from_table);
			}
			break;
		}
		case QueryNodeType::SET_OPERATION_NODE:
			for (auto &child : node.Cast<SetOperationNode>().children) {
				CheckNode(*child);
			}
			break;
		default:
			Fail("can only contain SELECT queries");
		}
	}

	void CheckTableRef(TableRef &ref) {
		switch (ref.type) {
		case TableReferenceType::BASE_TABLE: {
			auto &name = ref.Cast<BaseTableRef>().GetQualifiedName();
			auto catalog = name.Catalog().GetIdentifierName();
			if (catalog.empty() || name.Schema().GetIdentifierName().empty()) {
				Fail("must name table " + name.ToString() + " with its catalog and schema");
			}
			if (StringUtil::CIEquals(catalog, TEMP_CATALOG) || StringUtil::CIEquals(catalog, SYSTEM_CATALOG)) {
				Fail("cannot read table " + name.ToString() + " of catalog \"" + catalog + "\"");
			}
			break;
		}
		case TableReferenceType::JOIN: {
			auto &join = ref.Cast<JoinRef>();
			CheckTableRef(*join.left);
			CheckTableRef(*join.right);
			if (join.condition) {
				CheckExpression(*join.condition);
			}
			break;
		}
		case TableReferenceType::SUBQUERY:
			CheckStatement(*ref.Cast<SubqueryRef>().subquery);
			break;
		case TableReferenceType::EXPRESSION_LIST:
			for (auto &row : ref.Cast<ExpressionListRef>().values) {
				for (auto &expr : row) {
					CheckExpression(*expr);
				}
			}
			break;
		case TableReferenceType::EMPTY_FROM:
			break;
		default:
			Fail("can only read tables, joins, subqueries and VALUES");
		}
	}

	PolicySQLKind kind;
	const string &policy;
};

} // namespace

void PolicySQL::PrepareMask(ParsedExpression &expr, const string &policy) {
	PolicySQLChecker(PolicySQLKind::MASK, policy).CheckExpression(expr);
}

void PolicySQL::PrepareFilter(ParsedExpression &expr, const string &policy) {
	PolicySQLChecker(PolicySQLKind::FILTER, policy).CheckExpression(expr);
}

} // namespace duckdb
