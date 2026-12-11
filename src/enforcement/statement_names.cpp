#include "statement_names.hpp"

#include <algorithm>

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
#include "duckdb/parser/query_node/copy_query_node.hpp"
#include "duckdb/parser/query_node/delete_query_node.hpp"
#include "duckdb/parser/query_node/insert_query_node.hpp"
#include "duckdb/parser/query_node/merge_query_node.hpp"
#include "duckdb/parser/query_node/recursive_cte_node.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/query_node/set_operation_node.hpp"
#include "duckdb/parser/query_node/statement_node.hpp"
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
#include "duckdb/parser/tableref/expressionlistref.hpp"
#include "duckdb/parser/tableref/joinref.hpp"
#include "duckdb/parser/tableref/pivotref.hpp"
#include "duckdb/parser/tableref/showref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"

namespace duckdb {

namespace {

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
			Copy(*statement.Cast<CopyStatement>().info, scope);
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
			auto &function = *statement.Cast<CallStatement>().function;
			TableFunction(function, function.GetQueryLocation(), scope);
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

	//! Mirrors DuckDB (ParsedExpressionIterator::EnumerateTableRefChildren): the names of what a table reference
	//! holds, then its own
	void Ref(TableRef &ref, NameScope scope) {
		switch (ref.type) {
		case TableReferenceType::EXPRESSION_LIST:
			for (auto &row : ref.Cast<ExpressionListRef>().values) {
				Expressions(row, scope);
			}
			break;
		case TableReferenceType::JOIN: {
			auto &join = ref.Cast<JoinRef>();
			Ref(*join.left, scope);
			Ref(*join.right, scope);
			OptionalExpression(join.condition, scope);
			break;
		}
		case TableReferenceType::PIVOT: {
			auto &pivot = ref.Cast<PivotRef>();
			Ref(*pivot.source, scope);
			Expressions(pivot.aggregates, scope);
			break;
		}
		case TableReferenceType::SUBQUERY:
			Node(*ref.Cast<SubqueryRef>().subquery->node, scope);
			break;
		case TableReferenceType::TABLE_FUNCTION:
			TableFunction(*ref.Cast<TableFunctionRef>().function, ref.query_location, scope);
			break;
		case TableReferenceType::SHOW_REF: {
			auto &show = ref.Cast<ShowRef>();
			if (show.query) {
				Node(*show.query, scope);
			}
			break;
		}
		case TableReferenceType::BASE_TABLE:
		case TableReferenceType::EMPTY_FROM:
		case TableReferenceType::COLUMN_DATA:
		case TableReferenceType::DELIM_GET:
			// hold nothing
			break;
		case TableReferenceType::INVALID:
		case TableReferenceType::CTE:
		case TableReferenceType::BOUND_TABLE_REF:
			// not the type of a parsed reference
			break;
		}
		RefFound(ref, scope);
	}

	//! A table reference that DuckDB binds within the CTEs of another statement (the one whose table function replaced
	//! itself with it): any of its tables without a schema may be a CTE
	void ReplacementRef(TableRef &ref) {
		unknown_ctes++;
		Ref(ref, NameScope::SESSION);
		unknown_ctes--;
	}

	//! What a CREATE stores as it is written
	void Stored(CreateInfo &info) {
		if (info.type == CatalogType::VIEW_ENTRY) {
			ViewQuery(info.Cast<CreateViewInfo>());
		} else if (info.type == CatalogType::MACRO_ENTRY || info.type == CatalogType::TABLE_MACRO_ENTRY) {
			for (auto &macro : info.Cast<CreateMacroInfo>().macros) {
				MacroBody(*macro);
			}
		}
	}

	void ParsedType(LogicalType &type) {
		Type(type, NameScope::SESSION);
	}

private:
	StatementNameVisitor visit;
	//! May be empty
	ShowVisitor visit_show;
	//! The names (lowercased) of the CTEs of the nodes being walked, which are in scope
	vector<string> ctes;
	//! How many parts being walked DuckDB binds within CTEs that the statement doesn't show
	idx_t unknown_ctes = 0;
	//! How many names the visitor has only qualified further (see SelectList)
	idx_t qualified_names = 0;

	void Name(CatalogType type, QualifiedName &name, QueryLocation location, NameScope scope) {
		auto written = name.Path();
		StatementName statement_name(type, name);
		statement_name.location = location;
		statement_name.scope = scope;
		if (!visit(statement_name)) {
			return;
		}
		auto &path = name.Path();
		if (path.size() > written.size() && std::equal(written.rbegin(), written.rend(), path.rbegin())) {
			qualified_names++;
		}
	}

	static bool ContainsStar(const ParsedExpression &expression) {
		if (expression.GetExpressionClass() == ExpressionClass::STAR) {
			return true;
		}
		bool found = false;
		ParsedExpressionIterator::EnumerateChildren(
		    expression, [&](const ParsedExpression &child) { found = found || ContainsStar(child); });
		return found;
	}

	//! DuckDB names the column of an expression without an alias with its text. An expression whose names the visitor
	//! qualified further (a name that a hidden catalog or schema makes ambiguous) keeps the name that it had as it
	//! was written. Not one with a star, whose columns DuckDB names after what the star expands to
	void SelectList(vector<unique_ptr<ParsedExpression>> &select_list, NameScope scope) {
		for (auto &expression : select_list) {
			auto written = expression->HasAlias() ? Identifier() : expression->GetName();
			auto qualified = qualified_names;
			Expression(*expression, scope);
			if (qualified_names != qualified && !expression->HasAlias() && !ContainsStar(*expression)) {
				expression->SetAlias(std::move(written));
			}
		}
	}

	//! Mirrors DuckDB (Binder::Bind(BaseTableRef &), bind_basetableref.cpp): whether the name of a table may be that
	//! of a CTE, which a table without a schema is when one is in scope (or "recurring", for the recurring table of
	//! a recursive CTE)
	bool MayBeCTE(const QualifiedName &name) const {
		auto &path = name.Path();
		if (path.size() > 2 || (path.size() == 2 && !StringUtil::CIEquals(path[0].GetIdentifierName(), "recurring"))) {
			return false;
		}
		if (unknown_ctes > 0) {
			return true;
		}
		auto table = StringUtil::Lower(name.Name().GetIdentifierName());
		return std::find(ctes.begin(), ctes.end(), table) != ctes.end();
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
		case CatalogType::VIEW_ENTRY:
			ViewQuery(info.Cast<CreateViewInfo>());
			break;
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
	//! are bound when the macro is created (the defaults are stored as their values), and so is its body, which is
	//! stored as written. All as the session resolves names
	void Macro(MacroFunction &macro) {
		for (auto &type : macro.types) {
			Type(type, NameScope::SESSION);
		}
		for (auto &parameter : macro.default_parameters) {
			Expression(*parameter.second, NameScope::SESSION);
		}
		MacroBody(macro);
	}

	void MacroBody(MacroFunction &macro) {
		if (macro.type == MacroType::SCALAR_MACRO) {
			Expression(*macro.Cast<ScalarMacroFunction>().expression, NameScope::SESSION);
		} else if (macro.type == MacroType::TABLE_MACRO) {
			Node(*macro.Cast<TableMacroFunction>().query_node, NameScope::SESSION);
		}
	}

	void ViewQuery(CreateViewInfo &view) {
		if (view.query) {
			Statement(*view.query, NameScope::DEFINITION);
		}
	}

	//! The table that COPY reads or writes, or its query, and the expressions of its file and of its options
	void Copy(CopyInfo &info, NameScope scope) {
		if (info.select_statement) {
			Node(*info.select_statement, scope);
		} else {
			Target(info.GetQualifiedNameMutable(), CatalogType::TABLE_ENTRY);
		}
		OptionalExpression(info.file_path_expression, scope);
		for (auto &option : info.parsed_options) {
			OptionalExpression(option.second, scope);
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

	void Expressions(vector<unique_ptr<ParsedExpression>> &expressions, NameScope scope) {
		for (auto &expression : expressions) {
			Expression(*expression, scope);
		}
	}

	void OptionalExpression(unique_ptr<ParsedExpression> &expression, NameScope scope) {
		if (expression) {
			Expression(*expression, scope);
		}
	}

	void OptionalRef(unique_ptr<TableRef> &ref, NameScope scope) {
		if (ref) {
			Ref(*ref, scope);
		}
	}

	void SetInfo(unique_ptr<UpdateSetInfo> &set_info, NameScope scope) {
		if (set_info) {
			Expressions(set_info->expressions, scope);
			OptionalExpression(set_info->condition, scope);
		}
	}

	//! Mirrors DuckDB (Binder::BindNode, bind_cte_node.cpp): the CTEs of a node are in scope in the node and in the
	//! CTEs that follow each, and nowhere else (every node is bound with a binder of its own). Here in all the CTEs
	//! of the node: a table that may be a CTE is left to the lookups
	void Node(QueryNode &node, NameScope scope) {
		auto &node_ctes = node.cte_map.map;
		for (auto &cte : node_ctes) {
			ctes.push_back(StringUtil::Lower(cte.first.GetIdentifierName()));
		}
		NodeFound(node, scope);
		ParsedExpressionIterator::EnumerateQueryNodeModifiers(
		    node, [&](unique_ptr<ParsedExpression> &child) { Expression(*child, scope); });
		for (auto &cte : node_ctes) {
			if (cte.second->query_node) {
				Node(*cte.second->query_node, scope);
			}
		}
		ctes.resize(ctes.size() - node_ctes.size());
	}

	//! Mirrors DuckDB (ParsedExpressionIterator::EnumerateQueryNodeChildren): what a node holds, but for its modifiers
	//! and its CTEs
	void NodeFound(QueryNode &node, NameScope scope) {
		switch (node.type) {
		case QueryNodeType::SELECT_NODE: {
			auto &select = node.Cast<SelectNode>();
			OptionalRef(select.from_table, scope);
			SelectList(select.select_list, scope);
			Expressions(select.groups.group_expressions, scope);
			OptionalExpression(select.where_clause, scope);
			OptionalExpression(select.having, scope);
			OptionalExpression(select.qualify, scope);
			break;
		}
		case QueryNodeType::SET_OPERATION_NODE:
			for (auto &child : node.Cast<SetOperationNode>().children) {
				Node(*child, scope);
			}
			break;
		case QueryNodeType::RECURSIVE_CTE_NODE: {
			auto &recursive = node.Cast<RecursiveCTENode>();
			Node(*recursive.left, scope);
			Node(*recursive.right, scope);
			break;
		}
		case QueryNodeType::STATEMENT_NODE:
			Statement(node.Cast<StatementNode>().stmt, scope);
			break;
		case QueryNodeType::UPDATE_QUERY_NODE: {
			auto &update = node.Cast<UpdateQueryNode>();
			OptionalRef(update.table, scope);
			OptionalRef(update.from_table, scope);
			SetInfo(update.set_info, scope);
			SelectList(update.returning_list, scope);
			break;
		}
		case QueryNodeType::DELETE_QUERY_NODE: {
			auto &deletion = node.Cast<DeleteQueryNode>();
			OptionalRef(deletion.table, scope);
			for (auto &using_clause : deletion.using_clauses) {
				Ref(*using_clause, scope);
			}
			OptionalExpression(deletion.condition, scope);
			SelectList(deletion.returning_list, scope);
			break;
		}
		case QueryNodeType::INSERT_QUERY_NODE: {
			auto &insert = node.Cast<InsertQueryNode>();
			if (insert.select_statement) {
				Node(*insert.select_statement->node, scope);
			}
			OptionalRef(insert.table_ref, scope);
			SelectList(insert.returning_list, scope);
			if (insert.on_conflict_info) {
				SetInfo(insert.on_conflict_info->set_info, scope);
				OptionalExpression(insert.on_conflict_info->condition, scope);
			}
			break;
		}
		case QueryNodeType::MERGE_QUERY_NODE: {
			auto &merge = node.Cast<MergeQueryNode>();
			OptionalRef(merge.target, scope);
			OptionalRef(merge.source, scope);
			OptionalExpression(merge.join_condition, scope);
			for (auto &entry : merge.actions) {
				for (auto &action : entry.second) {
					OptionalExpression(action->condition, scope);
					SetInfo(action->update_info, scope);
					Expressions(action->expressions, scope);
				}
			}
			SelectList(merge.returning_list, scope);
			break;
		}
		case QueryNodeType::COPY_QUERY_NODE:
			Copy(*node.Cast<CopyQueryNode>().info, scope);
			break;
		case QueryNodeType::BOUND_SUBQUERY_NODE:
		case QueryNodeType::CTE_NODE:
			// not the type of a parsed node
			break;
		}
	}

	//! The function of a table function reference, whose errors DuckDB locates on the reference
	void TableFunction(ParsedExpression &function, QueryLocation location, NameScope scope) {
		if (function.GetExpressionClass() != ExpressionClass::FUNCTION) {
			Expression(function, scope);
			return;
		}
		Name(CatalogType::TABLE_FUNCTION_ENTRY, function.Cast<FunctionExpression>().GetQualifiedNameMutable(), location,
		     scope);
		Arguments(function, scope);
	}

	//! The arguments of a function, which may be a macro: DuckDB binds them in its body, within the CTEs of the body
	void Arguments(ParsedExpression &function, NameScope scope) {
		unknown_ctes++;
		ParsedExpressionIterator::EnumerateChildren(function,
		                                            [&](ParsedExpression &child) { Expression(child, scope); });
		unknown_ctes--;
	}

	void Expression(ParsedExpression &expression, NameScope scope) {
		switch (expression.GetExpressionClass()) {
		case ExpressionClass::FUNCTION: {
			auto &function = expression.Cast<FunctionExpression>();
			Name(CatalogType::SCALAR_FUNCTION_ENTRY, function.GetQualifiedNameMutable(), expression.GetQueryLocation(),
			     scope);
			if (!function.IsOperator()) {
				Arguments(expression, scope);
				return;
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
			Name(CatalogType::TYPE_ENTRY, name, expression.GetQueryLocation(), scope);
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
			// mirrors DuckDB (BaseSelectBinder::BindWindowExpression, bind_window_expression.cpp): an
			// aggregate function or a macro, looked up as an aggregate function
			auto &name = expression.Cast<WindowExpression>().GetQualifiedNameMutable();
			Name(CatalogType::AGGREGATE_FUNCTION_ENTRY, name, expression.GetQueryLocation(), scope);
			Arguments(expression, scope);
			return;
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
			statement_name.scope = scope;
			statement_name.may_be_cte = MayBeCTE(name);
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
				name.scope = scope;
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
		case TableReferenceType::SUBQUERY:
		case TableReferenceType::JOIN:
		case TableReferenceType::EXPRESSION_LIST:
		case TableReferenceType::EMPTY_FROM:
		case TableReferenceType::COLUMN_DATA:
		case TableReferenceType::DELIM_GET:
			// no name of their own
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

void Visit(TableRef &ref, const StatementNameVisitor &visit, const ShowVisitor &visit_show) {
	NameWalker walker(visit, visit_show);
	walker.ReplacementRef(ref);
}

void VisitStored(CreateInfo &info, const StatementNameVisitor &visit) {
	NameWalker walker(visit, nullptr);
	walker.Stored(info);
}

void Visit(LogicalType &type, const StatementNameVisitor &visit) {
	NameWalker walker(visit, nullptr);
	walker.ParsedType(type);
}

} // namespace StatementNames

} // namespace duckdb
