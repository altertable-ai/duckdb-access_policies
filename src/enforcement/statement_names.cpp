#include "statement_names.hpp"

#include "duckdb/function/scalar_macro_function.hpp"
#include "duckdb/function/table_macro_function.hpp"
#include "duckdb/parser/constraints/check_constraint.hpp"
#include "duckdb/parser/constraints/foreign_key_constraint.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/expression/type_expression.hpp"
#include "duckdb/parser/expression/window_expression.hpp"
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
#include "duckdb/parser/statement/call_statement.hpp"
#include "duckdb/parser/statement/copy_statement.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/delete_statement.hpp"
#include "duckdb/parser/statement/drop_statement.hpp"
#include "duckdb/parser/statement/execute_statement.hpp"
#include "duckdb/parser/statement/explain_statement.hpp"
#include "duckdb/parser/statement/insert_statement.hpp"
#include "duckdb/parser/statement/merge_into_statement.hpp"
#include "duckdb/parser/statement/prepare_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/statement/set_statement.hpp"
#include "duckdb/parser/statement/update_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/pivotref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"

namespace duckdb {

namespace {

//! Mirrors DuckDB: how the names of a part of a statement resolve, as DuckDB binds each part (Binder::BindView,
//! Binder::BindCreateTableInfo, DuckTableEntry::AddColumn, ... with a search path of their own)
enum class NameScope : uint8_t {
	//! As the session resolves them: the statement itself
	SESSION,
	//! In a definition: one that DuckDB binds in the schema of what it defines (a view, the columns of a table, ALTER
	//! TABLE), or stores as written (a macro body). What is stored keeps its names
	DEFINITION
};

class NameWalker {
public:
	NameWalker(StatementNameVisitor visit_p, ShowVisitor visit_show_p)
	    : visit(std::move(visit_p)), visit_show(std::move(visit_show_p)) {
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
		case StatementType::SET_STATEMENT:
			if (statement.Cast<SetStatement>().set_type == SetType::SET) {
				auto &value = statement.Cast<SetVariableStatement>().value;
				if (value) {
					Expression(*value, scope);
				}
			}
			break;
		case StatementType::CALL_STATEMENT: {
			// DuckDB binds CALL f() as SELECT * FROM f()
			auto &function = statement.Cast<CallStatement>().function;
			table_functions[function.get()] = function->GetQueryLocation();
			Expression(*function, scope);
			break;
		}
		case StatementType::EXECUTE_STATEMENT:
			// the values of the parameters, which DuckDB binds with a binder of its own
			for (auto &value : statement.Cast<ExecuteStatement>().named_values) {
				Expression(*value.second, scope);
			}
			break;
		case StatementType::INVALID_STATEMENT:
		case StatementType::TRANSACTION_STATEMENT:
		case StatementType::ANALYZE_STATEMENT:
		case StatementType::VARIABLE_SET_STATEMENT:
		case StatementType::CREATE_FUNC_STATEMENT:
		case StatementType::EXPORT_STATEMENT:
		case StatementType::PRAGMA_STATEMENT:
		case StatementType::VACUUM_STATEMENT:
		case StatementType::LOAD_STATEMENT:
		case StatementType::RELATION_STATEMENT:
		case StatementType::EXTENSION_STATEMENT:
		case StatementType::LOGICAL_PLAN_STATEMENT:
		case StatementType::ATTACH_STATEMENT:
		case StatementType::DETACH_STATEMENT:
		case StatementType::MULTI_STATEMENT:
		case StatementType::COPY_DATABASE_STATEMENT:
		case StatementType::UPDATE_EXTENSIONS_STATEMENT:
		case StatementType::CONNECT_STATEMENT:
		case StatementType::DISCONNECT_STATEMENT:
		case StatementType::EXTERNAL_RESOURCE_STATEMENT:
		case StatementType::PASSTHROUGH_STATEMENT:
		case StatementType::ENUM_SIZE:
			// no parsed name of a catalog entry (a PRAGMA binds its arguments before the statement is planned, see
			// the limitations of `visible`; the others are refused, or name databases, files and settings)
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

	void ParsedType(LogicalType &type) {
		Type(type, NameScope::SESSION);
	}

private:
	StatementNameVisitor visit;
	//! May be empty
	ShowVisitor visit_show;
	//! The function expressions of the table function references of the node being walked, and where DuckDB locates
	//! their errors (on the reference)
	unordered_map<const ParsedExpression *, QueryLocation> table_functions;

	void Name(CatalogType type, QualifiedName &name, QueryLocation location, bool replaceable) {
		StatementName statement_name(type, name);
		statement_name.location = location;
		statement_name.replaceable = replaceable;
		visit(statement_name);
	}

	//! Whether a name in `scope` resolves as the session resolves names. A table named without its schema may be a CTE
	static bool Replaceable(const QualifiedName &name, NameScope scope, bool may_be_cte) {
		return scope == NameScope::SESSION && (!may_be_cte || name.Path().size() >= 2);
	}

	//! An entry that a statement names outside of its table references: DuckDB locates no error on it
	void Target(QualifiedName &name, CatalogType type,
	            OnEntryNotFound if_not_found = OnEntryNotFound::THROW_EXCEPTION) {
		if (!name.Path().empty()) {
			StatementName statement_name(type, name);
			statement_name.missing_ok = if_not_found != OnEntryNotFound::THROW_EXCEPTION;
			visit(statement_name);
		}
	}

	//! The entry of a schema that DROP, ALTER or COMMENT ON names
	void EntryTarget(QualifiedName &name, CatalogType type, OnEntryNotFound if_not_found) {
		if (StatementNames::IsEntryTarget(type)) {
			Target(name, type, if_not_found);
		}
	}

	//! Walks a copy of an expression that the statement stores in a way that can't be changed in place (a parsed type,
	//! a default), and stores the copy back when the visitors changed it. Nothing of the copy outlives the walk
	//! otherwise
	template <class STORE>
	void Copied(const ParsedExpression &expression, NameScope scope, STORE store) {
		auto copy = expression.Copy();
		bool changed = false;
		ShowVisitor copied_show;
		if (visit_show) {
			copied_show = [&](ShowRef &show) {
				auto show_changed = visit_show(show);
				changed = changed || show_changed;
				return show_changed;
			};
		}
		NameWalker walker(
		    [&](StatementName &name) {
			    auto name_changed = visit(name);
			    changed = changed || name_changed;
			    return name_changed;
		    },
		    std::move(copied_show));
		walker.Expression(*copy, scope);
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
		auto &name = info.GetQualifiedNameMutable();
		switch (info.type) {
		case AlterType::ALTER_SCHEMA:
			// the name of a schema is [parents..., schema, <no name>]
			if (name.Path().size() >= 2) {
				Schema(name, name.Path().size() - 1, SchemaNameForm::DEFINED, info.if_not_found);
			}
			return;
		case AlterType::SET_COLUMN_COMMENT:
			// mirrors DuckDB: COMMENT ON COLUMN knows whether it names a table or a view only once it is bound, and
			// raises an internal error when asked before. Its entry is looked up as a table
			// (SetColumnCommentInfo::TryResolveCatalogEntry)
			EntryTarget(name, CatalogType::TABLE_ENTRY, info.if_not_found);
			return;
		case AlterType::ALTER_TABLE:
			EntryTarget(name, info.GetCatalogType(), info.if_not_found);
			AlterTable(info.Cast<AlterTableInfo>());
			return;
		case AlterType::ALTER_VIEW:
		case AlterType::ALTER_SEQUENCE:
		case AlterType::ALTER_SCALAR_FUNCTION:
		case AlterType::ALTER_TABLE_FUNCTION:
		case AlterType::CHANGE_OWNERSHIP:
		case AlterType::SET_COMMENT:
			EntryTarget(name, info.GetCatalogType(), info.if_not_found);
			return;
		case AlterType::ALTER_DATABASE:
		case AlterType::INVALID:
			// no entry of a schema
			return;
		}
	}

	//! The names that DuckDB binds when ALTER TABLE adds them to the definition of the table, in the schema of the
	//! table. What DuckDB doesn't bind is not visited: a name replaced there would fail a statement that DuckDB runs
	void AlterTable(AlterTableInfo &table) {
		switch (table.alter_table_type) {
		case AlterTableType::ADD_COLUMN: {
			auto &column = table.Cast<AddColumnInfo>().new_column;
			Type(column.TypeMutable(), NameScope::DEFINITION);
			Default(column, NameScope::DEFINITION);
			return;
		}
		case AlterTableType::ADD_FIELD:
			// a field has no default
			Type(table.Cast<AddFieldInfo>().new_field.TypeMutable(), NameScope::DEFINITION);
			return;
		case AlterTableType::ALTER_COLUMN_TYPE: {
			auto &change = table.Cast<ChangeColumnTypeInfo>();
			Type(change.target_type, NameScope::DEFINITION);
			if (change.expression) {
				Expression(*change.expression, NameScope::DEFINITION);
			}
			return;
		}
		case AlterTableType::SET_DEFAULT: {
			auto &set_default = table.Cast<SetDefaultInfo>();
			if (set_default.expression) {
				Expression(*set_default.expression, NameScope::DEFINITION);
			}
			return;
		}
		case AlterTableType::RENAME_COLUMN:
		case AlterTableType::RENAME_TABLE:
		case AlterTableType::REMOVE_COLUMN:
		case AlterTableType::SET_NOT_NULL:
		case AlterTableType::DROP_NOT_NULL:
		case AlterTableType::SET_COLUMN_COMMENT:
		case AlterTableType::REMOVE_FIELD:
		case AlterTableType::RENAME_FIELD:
		case AlterTableType::RESET_TABLE_OPTIONS:
			// names columns, fields and options of the table only
			return;
		case AlterTableType::ADD_CONSTRAINT:
		case AlterTableType::SET_PARTITIONED_BY:
		case AlterTableType::SET_SORTED_BY:
		case AlterTableType::SET_TABLE_OPTIONS:
			// DuckDB binds no name of these: it adds only keys, which name columns (DuckTableEntry::AddConstraint),
			// and the catalog reads the partition keys, sort keys and options as they are written
			return;
		case AlterTableType::FOREIGN_KEY_CONSTRAINT:
		case AlterTableType::INVALID:
			// not a statement: DuckDB alters the table that a new foreign key references itself
			return;
		}
	}

	void Drop(DropInfo &info) {
		auto &name = info.GetQualifiedNameMutable();
		if (info.type == CatalogType::SCHEMA_ENTRY) {
			Schema(name, name.Path().size(), SchemaNameForm::DROPPED, info.if_not_found);
		} else {
			// what is no entry of a schema is not visited (a prepared statement, a secret, a database)
			EntryTarget(name, info.type, info.if_not_found);
		}
	}

	//! Visits the first `parts` parts of `name` as the name of a schema, and writes them back when they change
	void Schema(QualifiedName &name, idx_t parts, SchemaNameForm form,
	            OnEntryNotFound if_not_found = OnEntryNotFound::THROW_EXCEPTION) {
		if (parts == 0) {
			return;
		}
		auto &path = name.Path();
		auto written =
		    QualifiedName::FromPath(vector<Identifier>(path.begin(), path.begin() + NumericCast<int64_t>(parts)));
		StatementName schema(CatalogType::SCHEMA_ENTRY, written);
		schema.schema_form = form;
		schema.missing_ok = if_not_found != OnEntryNotFound::THROW_EXCEPTION;
		if (visit(schema)) {
			auto changed = written.Path();
			changed.insert(changed.end(), path.begin() + NumericCast<int64_t>(parts), path.end());
			name = QualifiedName::FromPath(std::move(changed));
		}
	}

	//! The schema (or catalog) that a CREATE creates its entry in, when it names one
	void CreateTarget(CreateInfo &info) {
		auto &name = info.GetQualifiedNameMutable();
		auto parts = name.Path().size();
		if (info.type != CatalogType::SCHEMA_ENTRY) {
			// without a qualification: in the current schema, which is visible
			Schema(name, parts - 1, SchemaNameForm::QUALIFICATION);
		} else if (parts > 2) {
			// the name of a schema is [parents..., schema, <no name>]
			Schema(name, parts - 2, SchemaNameForm::PARENTS);
		} else if (parts == 2) {
			Schema(name, 1, SchemaNameForm::DEFINED);
		}
	}

	void Create(CreateInfo &info) {
		if (info.type != CatalogType::INDEX_ENTRY) {
			// an index is created in the schema of its table, which DuckDB looks up as a table
			CreateTarget(info);
		}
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
				Macro(*macro);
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
			IndexTable(index);
			for (auto &expression : index.expressions) {
				Expression(*expression, NameScope::SESSION);
			}
			for (auto &expression : index.parsed_expressions) {
				Expression(*expression, NameScope::SESSION);
			}
			break;
		}
		case CatalogType::SCHEMA_ENTRY:
		case CatalogType::SEQUENCE_ENTRY:
			// name nothing but what they create
			break;
		case CatalogType::INVALID:
		case CatalogType::PREPARED_STATEMENT:
		case CatalogType::COLLATION_ENTRY:
		case CatalogType::DATABASE_ENTRY:
		case CatalogType::COORDINATE_SYSTEM_ENTRY:
		case CatalogType::TRIGGER_ENTRY:
		case CatalogType::TABLE_FUNCTION_ENTRY:
		case CatalogType::SCALAR_FUNCTION_ENTRY:
		case CatalogType::AGGREGATE_FUNCTION_ENTRY:
		case CatalogType::PRAGMA_FUNCTION_ENTRY:
		case CatalogType::COPY_FUNCTION_ENTRY:
		case CatalogType::WINDOW_FUNCTION_ENTRY:
		case CatalogType::DELETED_ENTRY:
		case CatalogType::RENAMED_ENTRY:
		case CatalogType::SECRET_ENTRY:
		case CatalogType::SECRET_TYPE_ENTRY:
		case CatalogType::SECRET_FUNCTION_ENTRY:
		case CatalogType::DEPENDENCY_ENTRY:
			// what no statement creates, or what is refused while policies are set (StatementGuard::CheckStatement)
			break;
		}
	}

	//! Mirrors DuckDB (Binder::BindCreateFunctionInfo, bind_create.cpp): the types and the defaults of the parameters
	//! are bound when the macro is created, as the session resolves names (the defaults are stored as their values);
	//! the body is stored as written
	void Macro(MacroFunction &macro) {
		for (auto &type : macro.types) {
			Type(type, NameScope::SESSION);
		}
		for (auto &parameter : macro.default_parameters) {
			Expression(*parameter.second, NameScope::SESSION);
		}
		if (macro.type == MacroType::SCALAR_MACRO) {
			Expression(*macro.Cast<ScalarMacroFunction>().expression, NameScope::DEFINITION);
		} else if (macro.type == MacroType::TABLE_MACRO) {
			Node(*macro.Cast<TableMacroFunction>().query_node, NameScope::DEFINITION);
		}
	}

	//! Mirrors DuckDB (Binder::Bind(CreateStatement), bind_create.cpp): the table of an index is looked up in the
	//! schema of the index. A hidden qualification is replaced in the name of the index
	void IndexTable(CreateIndexInfo &index) {
		auto &name = index.GetQualifiedNameMutable();
		auto written = name.WithName(index.table);
		StatementName table(CatalogType::TABLE_ENTRY, written);
		if (visit(table)) {
			name = written.WithName(name.Name());
			index.table = written.Name();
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
		StatementName name(CatalogType::TABLE_ENTRY, written);
		name.schema = &table;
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
		case ExpressionClass::WINDOW: {
			// an aggregate function or a macro, which share their names with the scalar functions
			auto &name = expression.Cast<WindowExpression>().GetQualifiedNameMutable();
			Name(CatalogType::SCALAR_FUNCTION_ENTRY, name, expression.GetQueryLocation(),
			     Replaceable(name, scope, false));
			break;
		}
		case ExpressionClass::CASE:
		case ExpressionClass::COLUMN_REF:
		case ExpressionClass::COMPARISON:
		case ExpressionClass::CONJUNCTION:
		case ExpressionClass::CONSTANT:
		case ExpressionClass::DEFAULT:
		case ExpressionClass::OPERATOR:
		case ExpressionClass::STAR:
		case ExpressionClass::PARAMETER:
		case ExpressionClass::COLLATE:
		case ExpressionClass::LAMBDA:
		case ExpressionClass::POSITIONAL_REFERENCE:
		case ExpressionClass::BETWEEN:
		case ExpressionClass::LAMBDA_REF:
			// no name of a catalog entry of their own (collations are built in)
			break;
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
			// not the class of a parsed expression
			break;
		}
		ParsedExpressionIterator::EnumerateChildren(expression,
		                                            [&](ParsedExpression &child) { Expression(child, scope); });
	}

	void RefFound(TableRef &ref, NameScope scope) {
		switch (ref.type) {
		case TableReferenceType::BASE_TABLE: {
			auto &table = ref.Cast<BaseTableRef>();
			auto &name = table.GetQualifiedNameMutable();
			StatementName statement_name(CatalogType::TABLE_ENTRY, name);
			statement_name.location = ref.query_location;
			statement_name.replaceable = Replaceable(name, scope, true);
			statement_name.at_clause = table.at_clause.get();
			visit(statement_name);
			break;
		}
		case TableReferenceType::SHOW_REF: {
			auto &show = ref.Cast<ShowRef>();
			if (visit_show) {
				visit_show(show);
			}
			if (show.show_type == ShowType::SHOW_FROM && show.qualified_name.Path().size() > 1) {
				// the schema of SHOW TABLES FROM: the name without its last (empty) part
				auto schema = show.qualified_name.Parent();
				StatementName name(CatalogType::SCHEMA_ENTRY, schema);
				name.schema_form = SchemaNameForm::LISTED;
				name.replaceable = Replaceable(schema, scope, false);
				// a qualifier rewritten into its catalog alone can't be written in SHOW TABLES FROM
				if (visit(name) && !schema.Name().empty()) {
					auto path = schema.Path();
					path.push_back(show.qualified_name.Name());
					show.qualified_name = QualifiedName::FromPath(std::move(path));
				}
			}
			break;
		}
		case TableReferenceType::PIVOT:
			for (auto &pivot : ref.Cast<PivotRef>().pivots) {
				PivotEnum(pivot.pivot_enum);
			}
			break;
		case TableReferenceType::TABLE_FUNCTION:
			// its function is an expression of the reference (MarkTableFunctions)
		case TableReferenceType::SUBQUERY:
		case TableReferenceType::JOIN:
		case TableReferenceType::EXPRESSION_LIST:
		case TableReferenceType::EMPTY_FROM:
		case TableReferenceType::COLUMN_DATA:
		case TableReferenceType::DELIM_GET:
			// no name of their own: what they hold is enumerated
			break;
		case TableReferenceType::INVALID:
		case TableReferenceType::CTE:
		case TableReferenceType::BOUND_TABLE_REF:
			// not the type of a parsed reference
			break;
		}
	}

	//! Mirrors DuckDB (Binder::BindPivot, bind_pivot.cpp): the type of PIVOT ... IN <type> is looked up by its name
	//! alone and outside of the binder's lookups, as the session resolves names wherever the PIVOT is. So it is
	//! replaced in every scope: what binds it then fails
	void PivotEnum(Identifier &pivot_enum) {
		if (pivot_enum.empty()) {
			return;
		}
		QualifiedName written(pivot_enum);
		StatementName name(CatalogType::TYPE_ENTRY, written);
		if (visit(name)) {
			pivot_enum = written.Name();
		}
	}
};

} // namespace

namespace StatementNames {

bool IsEntryTarget(CatalogType type) {
	switch (type) {
	case CatalogType::TABLE_ENTRY:
	case CatalogType::VIEW_ENTRY:
	case CatalogType::INDEX_ENTRY:
	case CatalogType::SEQUENCE_ENTRY:
	case CatalogType::MACRO_ENTRY:
	case CatalogType::TABLE_MACRO_ENTRY:
	case CatalogType::TYPE_ENTRY:
		return true;
	default:
		return false;
	}
}

void Visit(SQLStatement &statement, const StatementNameVisitor &visit, const ShowVisitor &visit_show) {
	NameWalker walker(visit, visit_show);
	walker.Statement(statement, NameScope::SESSION);
}

void Visit(TableRef &ref, const StatementNameVisitor &visit) {
	NameWalker walker(visit, nullptr);
	walker.Ref(ref, NameScope::SESSION);
}

void Visit(LogicalType &type, const StatementNameVisitor &visit) {
	NameWalker walker(visit, nullptr);
	walker.ParsedType(type);
}

} // namespace StatementNames

} // namespace duckdb
