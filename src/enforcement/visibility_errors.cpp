#include "visibility_errors.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/exception/catalog_exception.hpp"
#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/function/scalar_macro_function.hpp"
#include "duckdb/function/table_macro_function.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/expression/type_expression.hpp"
#include "duckdb/parser/parsed_data/alter_info.hpp"
#include "duckdb/parser/parsed_data/copy_info.hpp"
#include "duckdb/parser/parsed_data/create_macro_info.hpp"
#include "duckdb/parser/constraints/check_constraint.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/query_node/merge_query_node.hpp"
#include "duckdb/parser/query_node/update_query_node.hpp"
#include "duckdb/parser/statement/alter_statement.hpp"
#include "duckdb/parser/statement/copy_statement.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/delete_statement.hpp"
#include "duckdb/parser/statement/explain_statement.hpp"
#include "duckdb/parser/statement/insert_statement.hpp"
#include "duckdb/parser/statement/merge_into_statement.hpp"
#include "duckdb/parser/statement/prepare_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/statement/update_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/showref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"

namespace duckdb {

namespace VisibilityErrors {

namespace {

//! Collects the names of catalog entries in parsed statements
class ReferenceCollector {
public:
	vector<NameReference> references;
	vector<reference<ShowRef>> shows;

	void Statement(SQLStatement &statement) {
		switch (statement.type) {
		case StatementType::SELECT_STATEMENT:
			Node(*statement.Cast<SelectStatement>().node);
			break;
		case StatementType::INSERT_STATEMENT: {
			auto &node = *statement.Cast<InsertStatement>().node;
			Target(node.qualified_name);
			Node(node);
			break;
		}
		case StatementType::ALTER_STATEMENT: {
			// COMMENT ON is an ALTER too
			auto &info = *statement.Cast<AlterStatement>().info;
			if (info.GetCatalogType() == CatalogType::TABLE_ENTRY || info.GetCatalogType() == CatalogType::VIEW_ENTRY) {
				Target(info.GetQualifiedName());
			}
			break;
		}
		case StatementType::COPY_STATEMENT: {
			auto &info = *statement.Cast<CopyStatement>().info;
			if (info.select_statement) {
				Node(*info.select_statement);
			} else {
				Target(info.GetQualifiedName());
			}
			break;
		}
		case StatementType::UPDATE_STATEMENT:
			Node(*statement.Cast<UpdateStatement>().node);
			break;
		case StatementType::DELETE_STATEMENT:
			Node(*statement.Cast<DeleteStatement>().node);
			break;
		case StatementType::MERGE_INTO_STATEMENT:
			Node(*statement.Cast<MergeIntoStatement>().node);
			break;
		case StatementType::EXPLAIN_STATEMENT:
			Statement(*statement.Cast<ExplainStatement>().stmt);
			break;
		case StatementType::PREPARE_STATEMENT:
			Statement(*statement.Cast<PrepareStatement>().statement);
			break;
		case StatementType::CREATE_STATEMENT:
			Create(*statement.Cast<CreateStatement>().info);
			break;
		default:
			// the other statements name their entries without positions
			break;
		}
	}

	void Ref(TableRef &ref) {
		ParsedExpressionIterator::EnumerateTableRefChildren(
		    ref, [&](unique_ptr<ParsedExpression> &child) { Expression(*child); },
		    [&](TableRef &child) { RefFound(child); });
	}

private:
	//! A table that a statement names outside of its table references: DuckDB locates no error on it
	void Target(const QualifiedName &name) {
		if (!name.Path().empty()) {
			references.push_back({CatalogType::TABLE_ENTRY, name, QueryLocation()});
		}
	}

	void Create(CreateInfo &info) {
		switch (info.type) {
		case CatalogType::VIEW_ENTRY: {
			auto &view = info.Cast<CreateViewInfo>();
			if (view.query) {
				Statement(*view.query);
			}
			break;
		}
		case CatalogType::TABLE_ENTRY: {
			auto &table = info.Cast<CreateTableInfo>();
			if (table.query) {
				Statement(*table.query);
			}
			Columns(table);
			break;
		}
		case CatalogType::MACRO_ENTRY:
		case CatalogType::TABLE_MACRO_ENTRY:
			for (auto &macro : info.Cast<CreateMacroInfo>().macros) {
				if (macro->type == MacroType::SCALAR_MACRO) {
					Expression(*macro->Cast<ScalarMacroFunction>().expression);
				} else if (macro->type == MacroType::TABLE_MACRO) {
					Node(*macro->Cast<TableMacroFunction>().query_node);
				}
			}
			break;
		default:
			break;
		}
	}

	//! The names in the definition of a table: the types of its columns, its generated columns, defaults and checks
	void Columns(const CreateTableInfo &table) {
		for (auto &column : table.columns.Logical()) {
			if (column.Type().id() == LogicalTypeId::UNBOUND) {
				Expression(*UnboundType::GetTypeExpression(column.Type())->Copy());
			}
			if (column.Generated()) {
				Expression(*column.GeneratedExpression().Copy());
			} else if (column.HasDefaultValue()) {
				Expression(*column.DefaultValue().Copy());
			}
		}
		for (auto &constraint : table.constraints) {
			if (constraint->type == ConstraintType::CHECK) {
				Expression(*constraint->Cast<CheckConstraint>().expression->Copy());
			}
		}
	}

	void Node(QueryNode &node) {
		ParsedExpressionIterator::EnumerateQueryNodeChildren(
		    node, [&](unique_ptr<ParsedExpression> &child) { Expression(*child); },
		    [&](TableRef &ref) { RefFound(ref); });
	}

	void Expression(ParsedExpression &expression) {
		switch (expression.GetExpressionClass()) {
		case ExpressionClass::FUNCTION: {
			auto &function = expression.Cast<FunctionExpression>();
			references.push_back(
			    {CatalogType::SCALAR_FUNCTION_ENTRY, function.GetQualifiedName(), expression.GetQueryLocation()});
			break;
		}
		case ExpressionClass::CAST: {
			auto &cast = expression.Cast<CastExpression>();
			if (cast.GetTargetType()) {
				Expression(cast.TargetTypeMutable());
			}
			break;
		}
		case ExpressionClass::TYPE: {
			auto &type = expression.Cast<TypeExpression>();
			references.push_back({CatalogType::TYPE_ENTRY, type.GetQualifiedName(), expression.GetQueryLocation()});
			break;
		}
		case ExpressionClass::SUBQUERY: {
			auto &subquery = expression.Cast<SubqueryExpression>();
			if (subquery.Subquery()) {
				Statement(*subquery.SubqueryMutable());
			}
			break;
		}
		default:
			break;
		}
		ParsedExpressionIterator::EnumerateChildren(expression, [&](ParsedExpression &child) { Expression(child); });
	}

	void RefFound(TableRef &ref) {
		switch (ref.type) {
		case TableReferenceType::BASE_TABLE:
			references.push_back(
			    {CatalogType::TABLE_ENTRY, ref.Cast<BaseTableRef>().GetQualifiedName(), ref.query_location});
			break;
		case TableReferenceType::TABLE_FUNCTION: {
			// its function expression was collected (just before) as a scalar function: it is a table function
			auto &function = *ref.Cast<TableFunctionRef>().function;
			for (auto &reference : references) {
				if (reference.type == CatalogType::SCALAR_FUNCTION_ENTRY &&
				    reference.location.offset == function.GetQueryLocation().offset &&
				    reference.name.Name() == function.Cast<FunctionExpression>().GetQualifiedName().Name()) {
					reference.type = CatalogType::TABLE_FUNCTION_ENTRY;
					// DuckDB locates the errors of a table function on its table reference
					reference.location = ref.query_location;
				}
			}
			break;
		}
		case TableReferenceType::SHOW_REF:
			shows.push_back(ref.Cast<ShowRef>());
			break;
		default:
			break;
		}
	}
};

//! The type of the references that an error for an entry of the type named `type_name` comes from
optional<CatalogType> ReferenceType(const string &type_name) {
	static const pair<const char *, CatalogType> TYPES[] = {
	    {"Table", CatalogType::TABLE_ENTRY},
	    {"View", CatalogType::TABLE_ENTRY},
	    {"Scalar Function", CatalogType::SCALAR_FUNCTION_ENTRY},
	    {"Macro Function", CatalogType::SCALAR_FUNCTION_ENTRY},
	    {"Aggregate Function", CatalogType::SCALAR_FUNCTION_ENTRY},
	    {"Table Function", CatalogType::TABLE_FUNCTION_ENTRY},
	    {"Table Macro Function", CatalogType::TABLE_FUNCTION_ENTRY},
	    {"Type", CatalogType::TYPE_ENTRY},
	};
	for (auto &type : TYPES) {
		if (type_name == type.first) {
			return type.second;
		}
	}
	return optional<CatalogType>();
}

//! How DuckDB names a missing entry that a reference of this type looks up
string MissingTypeName(CatalogType reference_type) {
	switch (reference_type) {
	case CatalogType::TABLE_ENTRY:
		return "Table";
	case CatalogType::SCALAR_FUNCTION_ENTRY:
		return "Scalar Function";
	case CatalogType::TABLE_FUNCTION_ENTRY:
		return "Table Function";
	default:
		return CatalogTypeToString(reference_type);
	}
}

//! The message without the suggestions of DuckDB's catalog errors: "\nDid you mean ..." to the end
string WithoutSuggestions(const string &message) {
	auto suggestion = message.find("\nDid you mean");
	return suggestion == string::npos ? message : message.substr(0, suggestion);
}

optional_idx Position(const unordered_map<string, string> &extra_info) {
	auto position = extra_info.find("position");
	if (position == extra_info.end()) {
		return optional_idx();
	}
	uint64_t result;
	if (!TryCast::Operation(string_t(position->second), result, true)) {
		return optional_idx();
	}
	return result;
}

} // namespace

vector<reference<ShowRef>> Shows(SQLStatement &statement) {
	ReferenceCollector collector;
	collector.Statement(statement);
	return std::move(collector.shows);
}

vector<NameReference> References(SQLStatement &statement, const vector<unique_ptr<TableRef>> &replacements) {
	ReferenceCollector collector;
	collector.Statement(statement);
	for (auto &replacement : replacements) {
		collector.Ref(*replacement);
	}
	return std::move(collector.references);
}

CatalogException MissingEntry(ClientContext &context, Visibility &visibility, const string &type_name,
                              const QualifiedName &written, HiddenPart part, QueryLocation location) {
	auto &path = written.Path();
	if (part == HiddenPart::SCHEMA && type_name == "Schema" && !path.empty()) {
		// DROP SCHEMA hidden_catalog.s: DuckDB takes an unknown catalog for an outer schema
		auto extra_info = Exception::InitializeExtraInfo("MISSING_ENTRY", location);
		extra_info["name"] = path.front().GetIdentifierName();
		extra_info["type"] = type_name;
		return CatalogException(extra_info, StringUtil::Format("%s with name %s does not exist!", type_name,
		                                                       path.front().GetIdentifierName()));
	}
	if (part == HiddenPart::SCHEMA && type_name == "Table") {
		// as DuckDB reports a table of a missing schema: the qualification as written, without a catalog that
		// resolved (a hidden catalog doesn't, as it doesn't exist for the session)
		vector<string> schema_components;
		for (idx_t i = 0; i + 1 < path.size(); i++) {
			auto &component = path[i];
			if (i == 0 && path.size() > 1 && Catalog::GetCatalogEntry(context, component) &&
			    visibility.CatalogVisible(component.GetIdentifierName())) {
				continue;
			}
			if (!component.empty()) {
				schema_components.push_back(component.GetIdentifierName());
			}
		}
		if (!schema_components.empty()) {
			auto schema_name = StringUtil::Join(schema_components, ".");
			auto relation_name = schema_name + "." + written.Name().GetIdentifierName();
			return CatalogException(
			    Exception::InitializeExtraInfo(location),
			    StringUtil::Format("%s with name \"%s\" does not exist because schema \"%s\" does not "
			                       "exist.",
			                       type_name, relation_name, schema_name));
		}
	}
	auto name = written.Name().GetIdentifierName();
	auto extra_info = Exception::InitializeExtraInfo("MISSING_ENTRY", location);
	extra_info["name"] = name;
	extra_info["type"] = type_name;
	return CatalogException(extra_info, StringUtil::Format("%s with name %s does not exist!", type_name, name));
}

optional<ErrorData> Rewrite(ClientContext &context, Visibility &visibility, SQLStatement &statement,
                            const ErrorData &error) {
	if (error.Type() != ExceptionType::CATALOG) {
		return optional<ErrorData>();
	}
	auto &extra_info = error.ExtraInfo();
	auto subtype = extra_info.find("error_subtype");
	auto name = extra_info.find("name");
	auto type = extra_info.find("type");
	if (subtype != extra_info.end() && name != extra_info.end() && type != extra_info.end()) {
		auto hidden = subtype->second == VisibilityLookups::HIDDEN_ENTRY_SUBTYPE;
		auto missing = subtype->second == "MISSING_ENTRY";
		if (hidden || missing) {
			auto reference_type = ReferenceType(type->second);
			auto position = Position(extra_info);
			for (auto &reference : References(statement, visibility.Replacements())) {
				if (!reference_type || reference.type != *reference_type) {
					continue;
				}
				if (missing && position.IsValid()
				        ? reference.location.offset != position.GetIndex()
				        : !StringUtil::CIEquals(reference.name.Name().GetIdentifierName(), name->second)) {
					continue;
				}
				auto part = VisibilityLookups::FindHidden(context, visibility, reference.name, reference.type);
				if (part == HiddenPart::NONE || (missing && part != HiddenPart::SCHEMA)) {
					continue;
				}
				return ErrorData(MissingEntry(context, visibility, MissingTypeName(reference.type), reference.name,
				                              part, reference.location));
			}
			if (hidden) {
				// not named in the statement (a view's body, nextval): the error without a position
				auto type_name = reference_type ? MissingTypeName(*reference_type) : type->second;
				return ErrorData(MissingEntry(context, visibility, type_name, QualifiedName(Identifier(name->second)),
				                              HiddenPart::ENTRY));
			}
		}
	}
	auto message = WithoutSuggestions(error.RawMessage());
	if (message == error.RawMessage() && extra_info.find("candidates") == extra_info.end()) {
		return optional<ErrorData>();
	}
	auto without_candidates = extra_info;
	without_candidates.erase("candidates");
	return ErrorData(CatalogException(without_candidates, message));
}

} // namespace VisibilityErrors

} // namespace duckdb
