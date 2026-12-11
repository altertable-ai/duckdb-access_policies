#include "policy_sql.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/expression/type_expression.hpp"
#include "duckdb/parser/expression/window_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/query_node/set_operation_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/expressionlistref.hpp"
#include "duckdb/parser/tableref/joinref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "policy_catalog.hpp"
#include "policy_errors.hpp"

namespace duckdb {

namespace {

enum class PolicySQLKind { MASK, FILTER };

string Describe(PolicySQLKind kind, const string &policy) {
	return StringUtil::Format("%s \"%s\"", kind == PolicySQLKind::MASK ? "masking policy" : "row filter policy",
	                          policy);
}

[[noreturn]] void ThrowInvalid(PolicySQLKind kind, const string &policy, const string &reason) {
	PolicyError::InvalidPolicy(Describe(kind, policy) + " " + reason);
}

class PolicySQLChecker {
public:
	PolicySQLChecker(ClientContext &context_p, PolicySQLKind kind_p, const string &policy_p)
	    : context(context_p), kind(kind_p), policy(policy_p) {
	}

	//! Fails closed: an expression class that is not known to be safe is refused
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
		case ExpressionClass::FUNCTION:
			QualifyFunction(expr.Cast<FunctionExpression>());
			break;
		case ExpressionClass::WINDOW:
			QualifyFunction(expr.Cast<WindowExpression>());
			break;
		case ExpressionClass::CAST:
			// the target type is not a child of the cast
			CheckExpression(expr.Cast<CastExpression>().TargetTypeMutable());
			break;
		case ExpressionClass::TYPE:
			QualifyBuiltIn(expr.Cast<TypeExpression>(), "type");
			break;
		case ExpressionClass::BETWEEN:
		case ExpressionClass::CASE:
		case ExpressionClass::COLLATE:
		case ExpressionClass::COLUMN_REF:
		case ExpressionClass::COMPARISON:
		case ExpressionClass::CONJUNCTION:
		case ExpressionClass::CONSTANT:
		case ExpressionClass::LAMBDA:
		case ExpressionClass::LAMBDA_REF:
		case ExpressionClass::OPERATOR:
		case ExpressionClass::POSITIONAL_REFERENCE:
		case ExpressionClass::STAR:
			break;
		case ExpressionClass::PARAMETER:
			Fail("cannot contain a parameter");
		case ExpressionClass::DEFAULT:
			Fail("cannot contain DEFAULT");
		case ExpressionClass::INVALID:
		case ExpressionClass::AGGREGATE:
		case ExpressionClass::BOUND_AGGREGATE:
		case ExpressionClass::BOUND_CASE:
		case ExpressionClass::LEGACY_BOUND_CAST:
		case ExpressionClass::BOUND_COLUMN_REF:
		case ExpressionClass::LEGACY_BOUND_COMPARISON:
		case ExpressionClass::BOUND_CONJUNCTION:
		case ExpressionClass::BOUND_CONSTANT:
		case ExpressionClass::BOUND_DEFAULT:
		case ExpressionClass::BOUND_FUNCTION:
		case ExpressionClass::BOUND_OPERATOR:
		case ExpressionClass::BOUND_PARAMETER:
		case ExpressionClass::BOUND_REF:
		case ExpressionClass::BOUND_SUBQUERY:
		case ExpressionClass::BOUND_WINDOW:
		case ExpressionClass::LEGACY_BOUND_BETWEEN:
		case ExpressionClass::BOUND_UNNEST:
		case ExpressionClass::BOUND_LAMBDA:
		case ExpressionClass::BOUND_LAMBDA_REF:
		case ExpressionClass::BOUND_EXPANDED:
			Fail("contains an unsupported expression: " + expr.ToString());
		}
		ParsedExpressionIterator::EnumerateChildren(expr, [&](ParsedExpression &child) { CheckExpression(child); });
	}

private:
	[[noreturn]] void Fail(const string &reason) const {
		ThrowInvalid(kind, policy, reason);
	}

	//! Functions always resolve to built-in functions, so that a macro the user creates cannot stand in for one. A
	//! function the policy may not call (see policy_catalog.hpp) is refused here, when the policy is created; the
	//! functions that built-in macros call are checked as the policy is bound
	template <class T>
	void QualifyFunction(T &function) {
		QualifyBuiltIn(function, "function");
		auto &name = function.GetQualifiedName();
		auto entry = LookupBuiltIn(name);
		if (!entry) {
			Fail("calls function " + name.Name().GetIdentifierName() + ", which is not a built-in function");
		}
		CheckEntry(*entry);
	}

	//! The scalar, aggregate or window function, or macro, of the system catalog with this name
	optional_ptr<CatalogEntry> LookupBuiltIn(const QualifiedName &name) {
		auto &system = Catalog::GetSystemCatalog(context);
		// scalar functions and macros share a catalog set
		for (auto type : {CatalogType::SCALAR_FUNCTION_ENTRY, CatalogType::AGGREGATE_FUNCTION_ENTRY,
		                  CatalogType::WINDOW_FUNCTION_ENTRY}) {
			auto entry = system.GetEntry(context, type, name.Schema(), name.Name(), OnEntryNotFound::RETURN_NULL);
			if (entry) {
				return entry;
			}
		}
		return nullptr;
	}

	void CheckEntry(CatalogEntry &entry) {
		auto refusal = PolicyCatalog::Refusal(entry);
		if (refusal) {
			Fail(*refusal);
		}
	}

	//! Pins a function or type name to the system catalog, where only built-in functions and types live
	template <class T>
	void QualifyBuiltIn(T &expr, const string &what) {
		auto &name = expr.GetQualifiedName();
		auto catalog = name.Catalog().GetIdentifierName();
		auto schema = name.Schema().GetIdentifierName();
		if (!catalog.empty() && !StringUtil::CIEquals(catalog, SYSTEM_CATALOG)) {
			Fail("can only use built-in " + what + "s, not " + name.ToString());
		}
		if (catalog.empty() && !schema.empty() && !StringUtil::CIEquals(schema, DEFAULT_SCHEMA) &&
		    !StringUtil::CIEquals(schema, "pg_catalog")) {
			Fail("can only use built-in " + what + "s, not " + name.ToString());
		}
		expr.SetQualifiedName(Identifier(SYSTEM_CATALOG), Identifier(schema.empty() ? DEFAULT_SCHEMA : schema),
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
		if (node.type == QueryNodeType::SELECT_NODE && node.Cast<SelectNode>().sample) {
			Fail("cannot sample: a filter must give the same rows every time");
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
		if (ref.sample) {
			Fail("cannot sample: a filter must give the same rows every time");
		}
		switch (ref.type) {
		case TableReferenceType::BASE_TABLE: {
			auto &table = ref.Cast<BaseTableRef>();
			auto &name = table.GetQualifiedName();
			auto catalog = name.Catalog().GetIdentifierName();
			if (catalog.empty() || name.Schema().GetIdentifierName().empty()) {
				Fail("must name table " + name.ToString() + " with its catalog and schema");
			}
			if (StringUtil::CIEquals(catalog, TEMP_CATALOG) || StringUtil::CIEquals(catalog, SYSTEM_CATALOG)) {
				Fail("cannot read table " + name.ToString() + " of catalog \"" + catalog + "\"");
			}
			if (table.at_clause) {
				CheckExpression(*table.at_clause->ExpressionMutable());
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

	ClientContext &context;
	PolicySQLKind kind;
	const string &policy;
};

//! Parses with the default parser options, which the session cannot change, and checks the expression
PolicyExpression Prepare(ClientContext &context, PolicySQLKind kind, const string &sql, const string &policy) {
	vector<unique_ptr<ParsedExpression>> expressions;
	try {
		auto parser = Parser::GetBuiltinParser();
		expressions = parser.ParseExpressionList(sql);
	} catch (std::exception &ex) {
		ErrorData error(ex);
		ThrowInvalid(kind, policy, "is not a valid SQL expression: " + error.RawMessage());
	}
	if (expressions.size() != 1 || expressions[0]->HasAlias()) {
		ThrowInvalid(kind, policy, "must be a single SQL expression, without an alias");
	}
	auto written = expressions[0]->ToString();
	PolicySQLChecker(context, kind, policy).CheckExpression(*expressions[0]);
	return PolicyExpression {shared_ptr<const ParsedExpression>(std::move(expressions[0])), std::move(written)};
}

} // namespace

PolicyExpression PolicySQL::PrepareMask(ClientContext &context, const string &sql, const string &policy) {
	return Prepare(context, PolicySQLKind::MASK, sql, policy);
}

PolicyExpression PolicySQL::PrepareFilter(ClientContext &context, const string &sql, const string &policy) {
	return Prepare(context, PolicySQLKind::FILTER, sql, policy);
}

PolicyExpression PolicySQL::NullExpression() {
	return PolicyExpression {shared_ptr<const ParsedExpression>(ConstantExpression::Null()), "NULL"};
}

} // namespace duckdb
