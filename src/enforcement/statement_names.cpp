#include "statement_names.hpp"

#include "duckdb/function/scalar_macro_function.hpp"
#include "duckdb/function/table_macro_function.hpp"
#include "duckdb/parser/constraints/check_constraint.hpp"
#include "duckdb/parser/constraints/foreign_key_constraint.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/expression/type_expression.hpp"
#include "duckdb/parser/parsed_data/alter_info.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/parser/parsed_data/copy_info.hpp"
#include "duckdb/parser/parsed_data/create_index_info.hpp"
#include "duckdb/parser/parsed_data/create_macro_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/create_type_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/parsed_data/drop_info.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/query_node/merge_query_node.hpp"
#include "duckdb/parser/query_node/update_query_node.hpp"
#include "duckdb/parser/statement/alter_statement.hpp"
#include "duckdb/parser/statement/copy_statement.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/delete_statement.hpp"
#include "duckdb/parser/statement/drop_statement.hpp"
#include "duckdb/parser/statement/explain_statement.hpp"
#include "duckdb/parser/statement/insert_statement.hpp"
#include "duckdb/parser/statement/merge_into_statement.hpp"
#include "duckdb/parser/statement/prepare_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/statement/update_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"

namespace duckdb {

namespace {

//! How the names of a part of a statement resolve
enum class NameScope : uint8_t {
	//! As the session resolves them: the statement itself
	SESSION,
	//! In the schema of a definition that DuckDB binds when it creates it (a view, the columns of a table, ALTER
	//! TABLE): a name resolves as in the session only when it names its catalog
	DEFINITION,
	//! In a definition that DuckDB stores as written (a macro body): changing a name would change what is stored
	STORED
};

class NameWalker {
public:
	explicit NameWalker(StatementNameVisitor visit_p) : visit(std::move(visit_p)) {
	}

	void Statement(SQLStatement &statement, NameScope scope) {
		switch (statement.type) {
		case StatementType::SELECT_STATEMENT:
			Node(*statement.Cast<SelectStatement>().node, scope);
			break;
		case StatementType::INSERT_STATEMENT: {
			auto &node = *statement.Cast<InsertStatement>().node;
			Target(node.qualified_name, CatalogType::TABLE_ENTRY);
			Node(node, scope);
			break;
		}
		case StatementType::ALTER_STATEMENT:
			// COMMENT ON is an ALTER too
			Alter(*statement.Cast<AlterStatement>().info);
			break;
		case StatementType::DROP_STATEMENT:
			Drop(*statement.Cast<DropStatement>().info);
			break;
		case StatementType::COPY_STATEMENT: {
			auto &info = *statement.Cast<CopyStatement>().info;
			if (info.select_statement) {
				Node(*info.select_statement, scope);
			} else {
				Target(info.GetQualifiedNameMutable(), CatalogType::TABLE_ENTRY);
			}
			break;
		}
		case StatementType::UPDATE_STATEMENT:
			Node(*statement.Cast<UpdateStatement>().node, scope);
			break;
		case StatementType::DELETE_STATEMENT:
			Node(*statement.Cast<DeleteStatement>().node, scope);
			break;
		case StatementType::MERGE_INTO_STATEMENT:
			Node(*statement.Cast<MergeIntoStatement>().node, scope);
			break;
		case StatementType::EXPLAIN_STATEMENT:
			Statement(*statement.Cast<ExplainStatement>().stmt, scope);
			break;
		case StatementType::PREPARE_STATEMENT:
			Statement(*statement.Cast<PrepareStatement>().statement, scope);
			break;
		case StatementType::CREATE_STATEMENT:
			Create(*statement.Cast<CreateStatement>().info);
			break;
		default:
			// the other statements name no catalog entry
			break;
		}
	}

	void Ref(TableRef &ref, NameScope scope) {
		MarkTableFunctions([&](const std::function<void(TableRef &)> &on_ref) {
			ParsedExpressionIterator::EnumerateTableRefChildren(
			    ref, [](unique_ptr<ParsedExpression> &) {}, on_ref);
		});
		ParsedExpressionIterator::EnumerateTableRefChildren(
		    ref, [&](unique_ptr<ParsedExpression> &child) { Expression(*child, scope); },
		    [&](TableRef &child) { RefFound(child, scope); });
	}

	vector<reference<ShowRef>> shows;

private:
	StatementNameVisitor visit;
	//! The function expressions of the table function references of the node being walked, and where DuckDB locates
	//! their errors (on the reference)
	unordered_map<const ParsedExpression *, QueryLocation> table_functions;

	void Name(CatalogType type, QualifiedName &name, QueryLocation location, bool replaceable,
	          optional_ptr<const QualifiedName> schema = nullptr) {
		StatementName statement_name {type, name, location, replaceable, schema};
		visit(statement_name);
	}

	//! Whether a name in `scope` resolves as the session resolves names. A table named without its schema may be a CTE
	static bool Replaceable(const QualifiedName &name, NameScope scope, bool may_be_cte) {
		auto parts = name.Path().size();
		switch (scope) {
		case NameScope::SESSION:
			return !may_be_cte || parts >= 2;
		case NameScope::DEFINITION:
			return parts >= 3;
		case NameScope::STORED:
			return false;
		}
		return false;
	}

	//! An entry that a statement names outside of its table references: DuckDB locates no error on it
	void Target(QualifiedName &name, CatalogType type,
	            OnEntryNotFound if_not_found = OnEntryNotFound::THROW_EXCEPTION) {
		if (!name.Path().empty()) {
			StatementName statement_name {type, name,    QueryLocation(),
			                              true, nullptr, if_not_found != OnEntryNotFound::THROW_EXCEPTION};
			visit(statement_name);
		}
	}

	//! Walks a copy of an expression that the statement stores in a way that can't be changed in place (a parsed type,
	//! a default), and stores the copy back when a name in it changed
	template <class STORE>
	void Copied(const ParsedExpression &expression, NameScope scope, STORE store) {
		auto copy = expression.Copy();
		bool changed = false;
		NameWalker walker([&](StatementName &name) {
			auto name_changed = visit(name);
			changed = changed || name_changed;
			return name_changed;
		});
		walker.Expression(*copy, scope);
		shows.insert(shows.end(), walker.shows.begin(), walker.shows.end());
		if (changed) {
			store(std::move(copy));
		}
	}

	void Type(LogicalType &type, NameScope scope) {
		if (type.id() != LogicalTypeId::UNBOUND) {
			return;
		}
		Copied(*UnboundType::GetTypeExpression(type), scope,
		       [&type](unique_ptr<ParsedExpression> stored) { type = LogicalType::UNBOUND(std::move(stored)); });
	}

	void Alter(AlterInfo &info) {
		switch (info.GetCatalogType()) {
		case CatalogType::TABLE_ENTRY:
		case CatalogType::VIEW_ENTRY:
			Target(info.GetQualifiedNameMutable(), CatalogType::TABLE_ENTRY, info.if_not_found);
			break;
		case CatalogType::MACRO_ENTRY:
		case CatalogType::TABLE_MACRO_ENTRY:
		case CatalogType::SEQUENCE_ENTRY:
		case CatalogType::TYPE_ENTRY:
			Target(info.GetQualifiedNameMutable(), info.GetCatalogType(), info.if_not_found);
			break;
		default:
			return;
		}
		if (info.type != AlterType::ALTER_TABLE) {
			return;
		}
		// the types, defaults and conversions of ALTER TABLE are bound in the schema of the table
		auto &table = info.Cast<AlterTableInfo>();
		switch (table.alter_table_type) {
		case AlterTableType::ADD_COLUMN: {
			auto &column = table.Cast<AddColumnInfo>().new_column;
			Type(column.TypeMutable(), NameScope::DEFINITION);
			Default(column, NameScope::DEFINITION);
			break;
		}
		case AlterTableType::ALTER_COLUMN_TYPE: {
			auto &change = table.Cast<ChangeColumnTypeInfo>();
			Type(change.target_type, NameScope::DEFINITION);
			if (change.expression) {
				Expression(*change.expression, NameScope::DEFINITION);
			}
			break;
		}
		case AlterTableType::SET_DEFAULT: {
			auto &set_default = table.Cast<SetDefaultInfo>();
			if (set_default.expression) {
				Expression(*set_default.expression, NameScope::DEFINITION);
			}
			break;
		}
		default:
			break;
		}
	}

	void Drop(DropInfo &info) {
		switch (info.type) {
		case CatalogType::SCHEMA_ENTRY:
		case CatalogType::TABLE_ENTRY:
		case CatalogType::VIEW_ENTRY:
		case CatalogType::INDEX_ENTRY:
		case CatalogType::SEQUENCE_ENTRY:
		case CatalogType::MACRO_ENTRY:
		case CatalogType::TABLE_MACRO_ENTRY:
		case CatalogType::TYPE_ENTRY:
			Target(info.GetQualifiedNameMutable(), info.type, info.if_not_found);
			break;
		default:
			// not an entry of a schema (a prepared statement, a secret, a database)
			break;
		}
	}

	void Create(CreateInfo &info) {
		switch (info.type) {
		case CatalogType::VIEW_ENTRY: {
			auto &view = info.Cast<CreateViewInfo>();
			if (view.query) {
				Statement(*view.query, NameScope::DEFINITION);
			}
			break;
		}
		case CatalogType::TABLE_ENTRY: {
			auto &table = info.Cast<CreateTableInfo>();
			if (table.query) {
				// DuckDB binds the query of CREATE TABLE ... AS as the statement
				Statement(*table.query, NameScope::SESSION);
			}
			Columns(table);
			break;
		}
		case CatalogType::MACRO_ENTRY:
		case CatalogType::TABLE_MACRO_ENTRY:
			for (auto &macro : info.Cast<CreateMacroInfo>().macros) {
				if (macro->type == MacroType::SCALAR_MACRO) {
					Expression(*macro->Cast<ScalarMacroFunction>().expression, NameScope::STORED);
				} else if (macro->type == MacroType::TABLE_MACRO) {
					Node(*macro->Cast<TableMacroFunction>().query_node, NameScope::STORED);
				}
			}
			break;
		case CatalogType::TYPE_ENTRY: {
			auto &type = info.Cast<CreateTypeInfo>();
			if (type.query) {
				Statement(*type.query, NameScope::SESSION);
			} else {
				Type(type.type, NameScope::SESSION);
			}
			break;
		}
		case CatalogType::INDEX_ENTRY: {
			auto &index = info.Cast<CreateIndexInfo>();
			for (auto &expression : index.expressions) {
				Expression(*expression, NameScope::SESSION);
			}
			for (auto &expression : index.parsed_expressions) {
				Expression(*expression, NameScope::SESSION);
			}
			break;
		}
		default:
			break;
		}
	}

	void Default(ColumnDefinition &column, NameScope scope) {
		if (column.HasDefaultValue()) {
			Copied(column.DefaultValue(), scope,
			       [&column](unique_ptr<ParsedExpression> stored) { column.SetDefaultValue(std::move(stored)); });
		}
	}

	//! The names in the definition of a table: the types of its columns, its generated columns, defaults, checks, and
	//! the tables its foreign keys reference
	void Columns(CreateTableInfo &table) {
		for (auto &column : table.columns.Logical()) {
			auto &definition = table.columns.GetColumnMutable(column.Logical());
			Type(definition.TypeMutable(), NameScope::DEFINITION);
			if (definition.Generated()) {
				Expression(definition.GeneratedExpressionMutable(), NameScope::DEFINITION);
			} else {
				Default(definition, NameScope::DEFINITION);
			}
		}
		for (auto &constraint : table.constraints) {
			if (constraint->type == ConstraintType::CHECK) {
				Expression(*constraint->Cast<CheckConstraint>().expression, NameScope::DEFINITION);
			} else if (constraint->type == ConstraintType::FOREIGN_KEY) {
				ForeignKey(constraint->Cast<ForeignKeyConstraint>(), table.GetQualifiedName());
			}
		}
	}

	//! DuckDB looks the table up with the catalog and schema of `referenced_table` (or of its info), and the name of
	//! its info; a name without a schema in the schema of the new table
	void ForeignKey(ForeignKeyConstraint &foreign_key, const QualifiedName &table) {
		auto &info = foreign_key.info;
		if (info.type != ForeignKeyType::FK_TYPE_FOREIGN_KEY_TABLE) {
			return;
		}
		auto written = foreign_key.referenced_table;
		if (written.Path().empty()) {
			written =
			    info.schema.empty() ? QualifiedName(info.table) : QualifiedName(Identifier(), info.schema, info.table);
		}
		StatementName name {CatalogType::TABLE_ENTRY, written, QueryLocation(), true, &table};
		if (visit(name)) {
			foreign_key.referenced_table = written;
			info.table = written.Name();
		}
	}

	//! Records the table function references that `enumerate` reaches, before their expressions are walked
	template <class ENUMERATE>
	void MarkTableFunctions(ENUMERATE enumerate) {
		enumerate([&](TableRef &ref) {
			if (ref.type == TableReferenceType::TABLE_FUNCTION) {
				table_functions[ref.Cast<TableFunctionRef>().function.get()] = ref.query_location;
			}
		});
	}

	void Node(QueryNode &node, NameScope scope) {
		MarkTableFunctions([&](const std::function<void(TableRef &)> &on_ref) {
			ParsedExpressionIterator::EnumerateQueryNodeChildren(
			    node, [](unique_ptr<ParsedExpression> &) {}, on_ref);
		});
		ParsedExpressionIterator::EnumerateQueryNodeChildren(
		    node, [&](unique_ptr<ParsedExpression> &child) { Expression(*child, scope); },
		    [&](TableRef &ref) { RefFound(ref, scope); });
	}

	void Expression(ParsedExpression &expression, NameScope scope) {
		switch (expression.GetExpressionClass()) {
		case ExpressionClass::FUNCTION: {
			auto &name = expression.Cast<FunctionExpression>().GetQualifiedNameMutable();
			auto table_function = table_functions.find(&expression);
			if (table_function != table_functions.end()) {
				Name(CatalogType::TABLE_FUNCTION_ENTRY, name, table_function->second, Replaceable(name, scope, false));
			} else {
				Name(CatalogType::SCALAR_FUNCTION_ENTRY, name, expression.GetQueryLocation(),
				     Replaceable(name, scope, false));
			}
			break;
		}
		case ExpressionClass::CAST: {
			auto &cast = expression.Cast<CastExpression>();
			if (cast.GetTargetType()) {
				Expression(cast.TargetTypeMutable(), scope);
			}
			break;
		}
		case ExpressionClass::TYPE: {
			auto &name = expression.Cast<TypeExpression>().GetQualifiedNameMutable();
			Name(CatalogType::TYPE_ENTRY, name, expression.GetQueryLocation(), Replaceable(name, scope, false));
			break;
		}
		case ExpressionClass::SUBQUERY: {
			auto &subquery = expression.Cast<SubqueryExpression>();
			if (subquery.Subquery()) {
				Statement(*subquery.SubqueryMutable(), scope);
			}
			break;
		}
		default:
			break;
		}
		ParsedExpressionIterator::EnumerateChildren(expression,
		                                            [&](ParsedExpression &child) { Expression(child, scope); });
	}

	void RefFound(TableRef &ref, NameScope scope) {
		switch (ref.type) {
		case TableReferenceType::BASE_TABLE: {
			auto &name = ref.Cast<BaseTableRef>().GetQualifiedNameMutable();
			Name(CatalogType::TABLE_ENTRY, name, ref.query_location, Replaceable(name, scope, true));
			break;
		}
		case TableReferenceType::SHOW_REF: {
			auto &show = ref.Cast<ShowRef>();
			shows.push_back(show);
			if (show.show_type == ShowType::SHOW_FROM && show.qualified_name.Path().size() > 1) {
				// the schema of SHOW TABLES FROM: the name without its last (empty) part
				auto schema = show.qualified_name.Parent();
				StatementName name {CatalogType::SCHEMA_ENTRY, schema, QueryLocation(),
				                    Replaceable(schema, scope, false)};
				if (visit(name)) {
					auto path = schema.Path();
					path.push_back(show.qualified_name.Name());
					show.qualified_name = QualifiedName::FromPath(std::move(path));
				}
			}
			break;
		}
		default:
			break;
		}
	}
};

} // namespace

namespace StatementNames {

void Visit(SQLStatement &statement, const StatementNameVisitor &visit) {
	NameWalker walker(visit);
	walker.Statement(statement, NameScope::SESSION);
}

void Visit(TableRef &ref, const StatementNameVisitor &visit) {
	NameWalker walker(visit);
	walker.Ref(ref, NameScope::SESSION);
}

vector<reference<ShowRef>> Shows(SQLStatement &statement) {
	NameWalker walker([](StatementName &) { return false; });
	walker.Statement(statement, NameScope::SESSION);
	return std::move(walker.shows);
}

} // namespace StatementNames

} // namespace duckdb
