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
#include "duckdb/planner/planner.hpp"
#include "duckdb/parser/parsed_data/create_type_info.hpp"
#include "duckdb/parser/parsed_data/create_index_info.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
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

//! A name in a parsed statement, and where it is stored, to replace it with a missing one
struct CollectedName {
	NameReference reference;
	//! The name in the statement, or nothing when it can't be replaced
	optional_ptr<QualifiedName> slot;
};

//! An expression that a statement stores in a way that can't be changed in place (a parsed type, a default): it is
//! changed in a copy, then stored back
struct OwnedExpression {
	unique_ptr<ParsedExpression> expression;
	std::function<void(unique_ptr<ParsedExpression>)> store;
};

//! Collects the names of catalog entries in parsed statements. A name is replaceable (collected with its slot) only
//! where it resolves as the session resolves it: in the statement itself, and in the definitions that DuckDB binds in
//! another schema (views, macros, tables) only when it names its catalog. A table named without its schema is never
//! replaceable, as it may name a CTE
class ReferenceCollector {
public:
	vector<CollectedName> names;
	vector<reference<ShowRef>> shows;
	vector<OwnedExpression> owned;

	void Statement(SQLStatement &statement) {
		switch (statement.type) {
		case StatementType::SELECT_STATEMENT:
			Node(*statement.Cast<SelectStatement>().node);
			break;
		case StatementType::INSERT_STATEMENT: {
			auto &node = *statement.Cast<InsertStatement>().node;
			Target(node.qualified_name, CatalogType::TABLE_ENTRY);
			Node(node);
			break;
		}
		case StatementType::ALTER_STATEMENT:
			// COMMENT ON is an ALTER too
			Alter(*statement.Cast<AlterStatement>().info);
			break;
		case StatementType::COPY_STATEMENT: {
			auto &info = *statement.Cast<CopyStatement>().info;
			if (info.select_statement) {
				Node(*info.select_statement);
			} else {
				Target(info.GetQualifiedNameMutable(), CatalogType::TABLE_ENTRY);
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

	//! Stores back the expressions changed in copies
	void Store() {
		for (auto &expression : owned) {
			expression.store(std::move(expression.expression));
		}
		owned.clear();
	}

private:
	//! Whether names resolve as the session resolves them
	bool session = true;

	void Add(CatalogType type, QualifiedName &name, QueryLocation location, bool replaceable) {
		names.push_back({{type, name, location}, replaceable ? &name : nullptr});
	}

	//! A name that may name a CTE (a table without its schema) is not replaceable
	bool Replaceable(const QualifiedName &name, bool may_be_cte) const {
		auto parts = name.Path().size();
		if (!session) {
			return parts >= 3;
		}
		return !may_be_cte || parts >= 2;
	}

	//! An entry that a statement names outside of its table references: DuckDB locates no error on it
	void Target(QualifiedName &name, CatalogType type) {
		if (!name.Path().empty()) {
			Add(type, name, QueryLocation(), true);
		}
	}

	//! Runs `walk` with names resolved in the schema of a definition, not as the session resolves them
	template <class F>
	void InDefinition(F walk) {
		auto outer = session;
		session = false;
		walk();
		session = outer;
	}

	void Alter(AlterInfo &info) {
		switch (info.GetCatalogType()) {
		case CatalogType::TABLE_ENTRY:
		case CatalogType::VIEW_ENTRY:
			Target(info.GetQualifiedNameMutable(), CatalogType::TABLE_ENTRY);
			break;
		case CatalogType::MACRO_ENTRY:
		case CatalogType::TABLE_MACRO_ENTRY:
		case CatalogType::SEQUENCE_ENTRY:
		case CatalogType::TYPE_ENTRY:
			Target(info.GetQualifiedNameMutable(), info.GetCatalogType());
			break;
		default:
			return;
		}
		if (info.type != AlterType::ALTER_TABLE) {
			return;
		}
		// the types of ALTER TABLE are bound in the schema of the table
		auto &table = info.Cast<AlterTableInfo>();
		InDefinition([&]() {
			if (table.alter_table_type == AlterTableType::ADD_COLUMN) {
				Type(table.Cast<AddColumnInfo>().new_column.TypeMutable());
			} else if (table.alter_table_type == AlterTableType::ALTER_COLUMN_TYPE) {
				auto &change = table.Cast<ChangeColumnTypeInfo>();
				Type(change.target_type);
				if (change.expression) {
					Expression(*change.expression);
				}
			}
		});
	}

	void Create(CreateInfo &info) {
		switch (info.type) {
		case CatalogType::VIEW_ENTRY: {
			auto &view = info.Cast<CreateViewInfo>();
			if (view.query) {
				InDefinition([&]() { Statement(*view.query); });
			}
			break;
		}
		case CatalogType::TABLE_ENTRY: {
			auto &table = info.Cast<CreateTableInfo>();
			if (table.query) {
				// DuckDB binds the query of CREATE TABLE ... AS with the statement's own lookups
				Statement(*table.query);
			}
			InDefinition([&]() { Columns(table); });
			break;
		}
		case CatalogType::MACRO_ENTRY:
		case CatalogType::TABLE_MACRO_ENTRY:
			InDefinition([&]() {
				for (auto &macro : info.Cast<CreateMacroInfo>().macros) {
					if (macro->type == MacroType::SCALAR_MACRO) {
						Expression(*macro->Cast<ScalarMacroFunction>().expression);
					} else if (macro->type == MacroType::TABLE_MACRO) {
						Node(*macro->Cast<TableMacroFunction>().query_node);
					}
				}
			});
			break;
		case CatalogType::TYPE_ENTRY: {
			auto &type = info.Cast<CreateTypeInfo>();
			if (type.query) {
				Statement(*type.query);
			} else {
				Type(type.type);
			}
			break;
		}
		case CatalogType::INDEX_ENTRY: {
			auto &index = info.Cast<CreateIndexInfo>();
			for (auto &expression : index.expressions) {
				Expression(*expression);
			}
			for (auto &expression : index.parsed_expressions) {
				Expression(*expression);
			}
			break;
		}
		default:
			break;
		}
	}

	//! A parsed type: its names, in a copy that is stored back
	void Type(LogicalType &type) {
		if (type.id() != LogicalTypeId::UNBOUND) {
			return;
		}
		auto expression = UnboundType::GetTypeExpression(type)->Copy();
		Expression(*expression);
		owned.push_back({std::move(expression), [&type](unique_ptr<ParsedExpression> stored) {
			                 type = LogicalType::UNBOUND(std::move(stored));
		                 }});
	}

	//! The names in the definition of a table: the types of its columns, its generated columns, defaults and checks
	void Columns(CreateTableInfo &table) {
		for (auto &column : table.columns.Logical()) {
			auto &definition = table.columns.GetColumnMutable(column.Logical());
			Type(definition.TypeMutable());
			if (definition.Generated()) {
				Expression(definition.GeneratedExpressionMutable());
			} else if (definition.HasDefaultValue()) {
				auto expression = definition.DefaultValue().Copy();
				Expression(*expression);
				owned.push_back({std::move(expression), [&definition](unique_ptr<ParsedExpression> stored) {
					                 definition.SetDefaultValue(std::move(stored));
				                 }});
			}
		}
		for (auto &constraint : table.constraints) {
			if (constraint->type == ConstraintType::CHECK) {
				Expression(*constraint->Cast<CheckConstraint>().expression);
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
			auto &name = function.GetQualifiedNameMutable();
			Add(CatalogType::SCALAR_FUNCTION_ENTRY, name, expression.GetQueryLocation(), Replaceable(name, false));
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
			auto &name = type.GetQualifiedNameMutable();
			Add(CatalogType::TYPE_ENTRY, name, expression.GetQueryLocation(), Replaceable(name, false));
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
		case TableReferenceType::BASE_TABLE: {
			auto &name = ref.Cast<BaseTableRef>().GetQualifiedNameMutable();
			Add(CatalogType::TABLE_ENTRY, name, ref.query_location, Replaceable(name, true));
			break;
		}
		case TableReferenceType::TABLE_FUNCTION: {
			// its function expression was collected (just before) as a scalar function: it is a table function
			auto &function = *ref.Cast<TableFunctionRef>().function;
			for (auto &collected : names) {
				auto &reference = collected.reference;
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
		case TableReferenceType::SHOW_REF: {
			auto &show = ref.Cast<ShowRef>();
			shows.push_back(show);
			if (show.show_type == ShowType::SHOW_FROM && show.qualified_name.Path().size() > 1) {
				// the schema of SHOW TABLES FROM: the name without its last (empty) part, which the slot keeps
				names.push_back({{CatalogType::SCHEMA_ENTRY, show.qualified_name.Parent(), QueryLocation()},
				                 session ? &show.qualified_name : nullptr});
			}
			break;
		}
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
	vector<NameReference> result;
	for (auto &name : collector.names) {
		result.push_back(name.reference);
	}
	return result;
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

namespace {

//! The part of `reference`, as written, that names what is hidden: the entry itself, or the catalog or schema it is in
optional_idx HiddenComponent(ClientContext &context, Visibility &visibility, const NameReference &reference,
                             HiddenPart part) {
	auto &path = reference.name.Path();
	if (path.empty()) {
		return optional_idx();
	}
	idx_t component;
	if (part == HiddenPart::ENTRY) {
		component = path.size() - 1;
	} else if (reference.type == CatalogType::SCHEMA_ENTRY) {
		// a schema whose catalog is hidden
		component = 0;
	} else if (path.size() < 2) {
		return optional_idx();
	} else if (path.size() >= 3 && Catalog::GetCatalogEntry(context, path[0]) &&
	           !visibility.CatalogVisible(path[0].GetIdentifierName())) {
		component = 0;
	} else {
		component = path.size() - 2;
	}
	if (path[component].empty()) {
		return optional_idx();
	}
	return component;
}

//! A name that no entry has, for the hidden name `name`: in capitals when it has capitals, so that DuckDB writes both
//! alike
string MissingName(const string &name, idx_t index) {
	auto missing = "access_policies_missing_" + to_string(index) + "_";
	if (StringUtil::Lower(name) != name) {
		missing = StringUtil::Upper(missing);
	}
	return missing;
}

string Restore(string text, const vector<pair<string, string>> &replaced) {
	for (auto &names : replaced) {
		text = StringUtil::Replace(text, names.first, names.second);
	}
	return text;
}

} // namespace

ErrorData Restore(const ErrorData &error, const vector<pair<string, string>> &replaced) {
	if (replaced.empty()) {
		return error;
	}
	auto extra_info = error.ExtraInfo();
	for (auto &entry : extra_info) {
		entry.second = Restore(entry.second, replaced);
	}
	return ErrorData(Exception(extra_info, error.Type(), Restore(error.RawMessage(), replaced)));
}

vector<pair<string, string>> ReplaceHidden(ClientContext &context, Visibility &visibility, SQLStatement &statement) {
	ReferenceCollector collector;
	collector.Statement(statement);
	vector<pair<string, string>> replaced;
	for (auto &name : collector.names) {
		if (!name.slot) {
			continue;
		}
		auto &reference = name.reference;
		auto part = VisibilityLookups::FindHidden(context, visibility, reference.name, reference.type);
		if (part == HiddenPart::NONE) {
			continue;
		}
		auto component = HiddenComponent(context, visibility, reference, part);
		if (!component.IsValid()) {
			continue;
		}
		auto path = name.slot->Path();
		auto &hidden = path[component.GetIndex()];
		auto missing = MissingName(hidden.GetIdentifierName(), replaced.size());
		replaced.emplace_back(missing, hidden.GetIdentifierName());
		hidden = Identifier(missing);
		*name.slot = QualifiedName::FromPath(std::move(path));
	}
	collector.Store();
	return replaced;
}

optional<NameReference> FirstHidden(ClientContext &context, Visibility &visibility, SQLStatement &statement) {
	ReferenceCollector collector;
	collector.Statement(statement);
	for (auto &name : collector.names) {
		if (name.slot && VisibilityLookups::FindHidden(context, visibility, name.reference.name, name.reference.type) !=
		                     HiddenPart::NONE) {
			return name.reference;
		}
	}
	return optional<NameReference>();
}

BindWithoutHiddenResult BindWithoutHidden(ClientContext &context, Visibility &visibility, SQLStatement &statement) {
	BindWithoutHiddenResult result;
	auto renamed = statement.Copy();
	auto replaced = ReplaceHidden(context, visibility, *renamed);
	if (replaced.empty()) {
		return result;
	}
	// the table functions of the statement add their replacements again
	visibility.ClearReplacements();
	ErrorData error;
	try {
		Planner planner(context);
		planner.CreatePlan(renamed->Copy());
	} catch (std::exception &ex) {
		error = ErrorData(ex);
	}
	if (!error.HasError()) {
		// the hidden names are where a missing name fails nothing (ALTER ... IF EXISTS)
		result.binds = true;
		return result;
	}
	if (error.Type() == ExceptionType::INTERRUPT || error.Type() == ExceptionType::FATAL ||
	    error.Type() == ExceptionType::INTERNAL) {
		return result;
	}
	error = Restore(error, replaced);
	// a hidden name that could not be replaced (in a string, or in a view of the host), and suggestions
	auto rewritten = Rewrite(context, visibility, *renamed, error);
	result.error = rewritten ? Restore(*rewritten, replaced) : error;
	return result;
}

} // namespace VisibilityErrors

} // namespace duckdb
