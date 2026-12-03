#include "policy_sql.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/aggregate_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/macro_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"
#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/function/scalar_macro_function.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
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
#include "policy_errors.hpp"

namespace duckdb {

namespace {

enum class PolicySQLKind { MASK, FILTER };

string Describe(PolicySQLKind kind, const string &policy) {
	return StringUtil::Format("%s \"%s\"", kind == PolicySQLKind::MASK ? "mask" : "row filter", policy);
}

[[noreturn]] void ThrowInvalid(PolicySQLKind kind, const string &policy, const string &reason) {
	PolicyError::InvalidSetting(Describe(kind, policy) + " " + reason);
}

//! The built-in functions whose value depends on the session but cannot be changed by the user of the connection:
//! the policy functions, and date and time functions, which depend on the time of the query and on TimeZone and
//! Calendar (settings that a connection with policies cannot change)
const case_insensitive_set_t &SessionFunctionsAllowed() {
	static const case_insensitive_set_t functions {"+",
	                                               "-",
	                                               "access_policies_attribute",
	                                               "access_policies_principal",
	                                               "age",
	                                               "century",
	                                               "current_date",
	                                               "current_localtime",
	                                               "current_localtimestamp",
	                                               "date_diff",
	                                               "date_part",
	                                               "date_sub",
	                                               "date_trunc",
	                                               "datediff",
	                                               "datepart",
	                                               "datesub",
	                                               "datetrunc",
	                                               "day",
	                                               "dayname",
	                                               "dayofmonth",
	                                               "dayofweek",
	                                               "dayofyear",
	                                               "decade",
	                                               "era",
	                                               "generate_series",
	                                               "get_current_time",
	                                               "get_current_timestamp",
	                                               "hour",
	                                               "isodow",
	                                               "isoyear",
	                                               "julian",
	                                               "last_day",
	                                               "make_timestamptz",
	                                               "microsecond",
	                                               "millennium",
	                                               "millisecond",
	                                               "minute",
	                                               "month",
	                                               "monthname",
	                                               "now",
	                                               "quarter",
	                                               "range",
	                                               "second",
	                                               "strftime",
	                                               "time_bucket",
	                                               "timezone",
	                                               "timezone_hour",
	                                               "timezone_minute",
	                                               "today",
	                                               "transaction_timestamp",
	                                               "week",
	                                               "weekday",
	                                               "weekofyear",
	                                               "year",
	                                               "yearweek"};
	return functions;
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

	//! Functions always resolve to built-in functions, so that a macro the user creates cannot stand in for one
	template <class T>
	void QualifyFunction(T &function) {
		QualifyBuiltIn(function, "function");
		auto &name = function.GetQualifiedName();
		CheckStable(name.Schema(), name.Name());
	}

	//! Refuses a built-in function whose value the user of the connection can change, through the session or by
	//! calling it again. Every overload is checked, and the functions that a built-in macro calls
	void CheckStable(const Identifier &schema, const Identifier &name) {
		auto function_name = StringUtil::Lower(name.GetIdentifierName());
		if (!checked.insert(function_name).second) {
			return;
		}
		if (function_name == "getenv") {
			Fail("cannot call getenv: it reads the environment of the process");
		}
		auto &system = Catalog::GetSystemCatalog(context);
		// functions and macros of a kind share a catalog set: the entry found is checked by its type
		for (auto type :
		     {CatalogType::SCALAR_FUNCTION_ENTRY, CatalogType::AGGREGATE_FUNCTION_ENTRY, CatalogType::MACRO_ENTRY}) {
			auto entry = system.GetEntry(context, type, schema, name, OnEntryNotFound::RETURN_NULL);
			if (!entry) {
				continue;
			}
			switch (entry->type) {
			case CatalogType::SCALAR_FUNCTION_ENTRY:
				for (auto &function : entry->Cast<ScalarFunctionCatalogEntry>().functions.functions) {
					CheckStability(function_name, function->GetStability());
				}
				break;
			case CatalogType::AGGREGATE_FUNCTION_ENTRY:
				for (auto &function : entry->Cast<AggregateFunctionCatalogEntry>().functions.functions) {
					CheckStability(function_name, function->GetStability());
				}
				break;
			case CatalogType::MACRO_ENTRY:
				for (auto &function : entry->Cast<MacroCatalogEntry>().macros) {
					CheckMacroBody(function_name, function->Cast<ScalarMacroFunction>().expression);
				}
				break;
			default:
				// window functions compute from the rows they are given only
				break;
			}
		}
	}

	void CheckStability(const string &function_name, FunctionStability stability) {
		switch (stability) {
		case FunctionStability::CONSISTENT:
			return;
		case FunctionStability::VOLATILE:
			// error() is volatile because it throws, not because its value changes
			if (function_name != "error") {
				Fail("cannot call " + function_name + ": its value can change from one call to the next");
			}
			return;
		case FunctionStability::CONSISTENT_WITHIN_QUERY:
			if (SessionFunctionsAllowed().count(function_name) == 0) {
				Fail("cannot call " + function_name + ": its value depends on the session");
			}
			return;
		}
		Fail("cannot call " + function_name + ": its stability is unknown");
	}

	void CheckMacroBody(const string &macro_name, const unique_ptr<ParsedExpression> &body) {
		if (body) {
			CheckMacroExpression(macro_name, *body);
		}
	}

	void CheckMacroExpression(const string &macro_name, const ParsedExpression &expr) {
		switch (expr.GetExpressionClass()) {
		case ExpressionClass::SUBQUERY:
			Fail("cannot call " + macro_name + ": it is a macro that runs a query");
		case ExpressionClass::FUNCTION: {
			auto &name = expr.Cast<FunctionExpression>().GetQualifiedName();
			CheckStable(name.Schema().GetIdentifierName().empty() ? Identifier(DEFAULT_SCHEMA) : name.Schema(),
			            name.Name());
			break;
		}
		default:
			break;
		}
		ParsedExpressionIterator::EnumerateChildren(
		    expr, [&](const ParsedExpression &child) { CheckMacroExpression(macro_name, child); });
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
	//! The functions already checked, by lower-case name
	unordered_set<string> checked;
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
	if (expressions.size() != 1) {
		ThrowInvalid(kind, policy, "must be a single SQL expression");
	}
	PolicySQLChecker(context, kind, policy).CheckExpression(*expressions[0]);
	return PolicyExpression {shared_ptr<const ParsedExpression>(std::move(expressions[0]))};
}

} // namespace

PolicyExpression PolicySQL::PrepareMask(ClientContext &context, const string &sql, const string &policy) {
	return Prepare(context, PolicySQLKind::MASK, sql, policy);
}

PolicyExpression PolicySQL::PrepareFilter(ClientContext &context, const string &sql, const string &policy) {
	return Prepare(context, PolicySQLKind::FILTER, sql, policy);
}

} // namespace duckdb
