#include "statement_guard.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/index_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/parser/constraints/foreign_key_constraint.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/common/exception/catalog_exception.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/parser/parsed_data/copy_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/drop_info.hpp"
#include "duckdb/parser/statement/copy_statement.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/explain_statement.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/operator/logical_alter.hpp"
#include "duckdb/planner/operator/logical_copy_to_file.hpp"
#include "duckdb/planner/operator/logical_create.hpp"
#include "duckdb/planner/operator/logical_create_index.hpp"
#include "duckdb/planner/operator/logical_create_table.hpp"
#include "duckdb/planner/operator/logical_delete.hpp"
#include "duckdb/planner/operator/logical_drop.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"
#include "duckdb/planner/operator/logical_merge_into.hpp"
#include "duckdb/planner/operator/logical_pragma.hpp"
#include "duckdb/planner/operator/logical_reset.hpp"
#include "duckdb/planner/operator/logical_set.hpp"
#include "duckdb/planner/operator/logical_update.hpp"
#include "duckdb/planner/parsed_data/bound_create_table_info.hpp"
#include "ducklake_metadata.hpp"
#include "enforcement_context.hpp"
#include "function_rules.hpp"
#include "policy_errors.hpp"
#include "session_state.hpp"
#include "setting_rules.hpp"

namespace duckdb {

//===--------------------------------------------------------------------===//
// Statements refused outright
//===--------------------------------------------------------------------===//
//! Why a statement is refused outright, or nullptr when it is not. Every statement type is listed, so that the
//! compiler flags a new one
static const char *RefusalReason(StatementType type) {
	switch (type) {
	case StatementType::ATTACH_STATEMENT:
	case StatementType::DETACH_STATEMENT:
		return "attaching and detaching databases could change what the policies apply to";
	case StatementType::LOAD_STATEMENT:
	case StatementType::UPDATE_EXTENSIONS_STATEMENT:
		return "extensions could replace the code that enforces the policies";
	case StatementType::EXPORT_STATEMENT:
	case StatementType::COPY_DATABASE_STATEMENT:
		return "it copies whole databases, which bypasses the policies";
	case StatementType::VACUUM_STATEMENT:
	case StatementType::ANALYZE_STATEMENT:
		return "it computes statistics over the values of columns";
	case StatementType::EXTENSION_STATEMENT:
	case StatementType::CONNECT_STATEMENT:
	case StatementType::DISCONNECT_STATEMENT:
	case StatementType::EXTERNAL_RESOURCE_STATEMENT:
	case StatementType::PASSTHROUGH_STATEMENT:
	case StatementType::INVALID_STATEMENT:
	case StatementType::ENUM_SIZE:
		return "the policies cannot be checked against it";
	case StatementType::SELECT_STATEMENT:
	case StatementType::INSERT_STATEMENT:
	case StatementType::UPDATE_STATEMENT:
	case StatementType::CREATE_STATEMENT:
	case StatementType::DELETE_STATEMENT:
	case StatementType::PREPARE_STATEMENT:
	case StatementType::EXECUTE_STATEMENT:
	case StatementType::ALTER_STATEMENT:
	case StatementType::TRANSACTION_STATEMENT:
	case StatementType::COPY_STATEMENT:
	case StatementType::VARIABLE_SET_STATEMENT:
	case StatementType::CREATE_FUNC_STATEMENT:
	case StatementType::EXPLAIN_STATEMENT:
	case StatementType::DROP_STATEMENT:
	case StatementType::PRAGMA_STATEMENT:
	case StatementType::CALL_STATEMENT:
	case StatementType::SET_STATEMENT:
	case StatementType::RELATION_STATEMENT:
	case StatementType::LOGICAL_PLAN_STATEMENT:
	case StatementType::MULTI_STATEMENT:
	case StatementType::MERGE_INTO_STATEMENT:
		// checked on the bound plan
		return nullptr;
	}
	return "the policies cannot be checked against it";
}

[[noreturn]] static void RefuseStatement(StatementType type) {
	auto reason = RefusalReason(type);
	D_ASSERT(reason);
	PolicyError::Refuse(StatementTypeToString(type), reason);
}

[[noreturn]] static void RefuseTrigger() {
	PolicyError::Refuse("CREATE TRIGGER", "a trigger runs its statements in the connections of other users");
}

//===--------------------------------------------------------------------===//
// Helpers
//===--------------------------------------------------------------------===//
static void CheckNotMetadataCatalog(ClientContext &context, const string &catalog, const string &what) {
	auto enforcement = AccessPoliciesState::Enforcement(context);
	if (enforcement && enforcement->visibility && !enforcement->visibility->CatalogVisible(catalog)) {
		// a hidden catalog fails as a missing one when it is looked up
		return;
	}
	if (DuckLakeMetadata::IsMetadataCatalog(context, catalog)) {
		PolicyError::Refuse(what, StringUtil::Format("\"%s\" is the metadata catalog of a DuckLake catalog", catalog));
	}
}

void StatementGuard::CheckNotMetadata(ClientContext &context, TableCatalogEntry &table, const string &what) {
	CheckNotMetadataCatalog(context, table.ParentCatalog().GetName().GetIdentifierName(), what);
}

//! What an ALTER, DROP, CREATE OR REPLACE or COPY FROM names
struct NamedTarget {
	//! The catalog of the name ("a.b" may name a schema or a catalog, as the binder decides)
	string catalog;
	//! The table that the entry it names is, or belongs to (an index), if the entry exists
	optional_ptr<TableCatalogEntry> table;
};

static optional_ptr<TableCatalogEntry> LookupTable(ClientContext &context, const QualifiedName &name) {
	// tables and views share a catalog set: the entry found may be a view
	auto entry =
	    Catalog::GetEntry(context, EntryLookupInfo(CatalogType::TABLE_ENTRY, name), OnEntryNotFound::RETURN_NULL);
	if (entry && entry->type == CatalogType::TABLE_ENTRY) {
		return entry->Cast<TableCatalogEntry>();
	}
	return nullptr;
}

//! What a name of an entry of kind `type` refers to
static NamedTarget ResolveTarget(ClientContext &context, const QualifiedName &name_p,
                                 CatalogType type = CatalogType::TABLE_ENTRY) {
	auto name = name_p;
	Binder::BindSchemaOrCatalog(context, name);
	NamedTarget target;
	target.catalog =
	    (name.Catalog().empty() ? DatabaseManager::GetDefaultDatabase(context) : name.Catalog()).GetIdentifierName();
	switch (type) {
	case CatalogType::TABLE_ENTRY:
	case CatalogType::VIEW_ENTRY:
		target.table = LookupTable(context, name);
		break;
	case CatalogType::INDEX_ENTRY: {
		auto entry =
		    Catalog::GetEntry(context, EntryLookupInfo(CatalogType::INDEX_ENTRY, name), OnEntryNotFound::RETURN_NULL);
		if (entry) {
			auto &index = entry->Cast<IndexCatalogEntry>();
			target.table = LookupTable(
			    context, QualifiedName(index.ParentCatalog().GetName(), index.GetSchemaName(), index.GetTableName()));
		}
		break;
	}
	default:
		// other entries are not tables, nor part of one
		break;
	}
	return target;
}

//! The tables of every schema of a catalog
static vector<reference<TableCatalogEntry>> CatalogTables(ClientContext &context, const string &catalog_name) {
	vector<reference<TableCatalogEntry>> tables;
	auto catalog = Catalog::GetCatalogEntry(context, Identifier(catalog_name));
	if (!catalog) {
		return tables;
	}
	// the schemas are listed first: scanning one while they are scanned would wait on the scan
	vector<reference<SchemaCatalogEntry>> schemas;
	catalog->ScanSchemas(context, [&](SchemaCatalogEntry &schema) { schemas.push_back(schema); });
	for (auto &schema : schemas) {
		schema.get().Scan(context, CatalogType::TABLE_ENTRY, [&](CatalogEntry &entry) {
			if (entry.type == CatalogType::TABLE_ENTRY) {
				tables.push_back(entry.Cast<TableCatalogEntry>());
			}
		});
	}
	return tables;
}

static void AddWrite(EnforcementContext &enforcement, TableCatalogEntry &table, const string &what,
                     vector<WriteCheck> &writes) {
	StatementGuard::CheckNotMetadata(enforcement.context, table, what);
	writes.push_back({enforcement.resolver.Add(table), what, {}});
}

//! The table at the other end of a foreign key of a table in `catalog` and `schema`
static QualifiedName ForeignKeyTarget(const Identifier &catalog, const Identifier &schema, const ForeignKeyInfo &info) {
	return QualifiedName(catalog, info.schema.GetIdentifierName().empty() ? schema : info.schema, info.table);
}

//! A write of rows to a table. A foreign key checks every row written against the tables it links the table to, in
//! either direction (an insert needs the referenced key, a delete needs it unreferenced): whether the write succeeds
//! tells what those tables hold, so it is refused when one of them is protected
static void AddDataWrite(EnforcementContext &enforcement, TableCatalogEntry &table, const string &what,
                         vector<WriteCheck> &writes) {
	AddWrite(enforcement, table, what, writes);
	for (auto &constraint : table.GetConstraints()) {
		if (constraint->type != ConstraintType::FOREIGN_KEY) {
			continue;
		}
		auto &info = constraint->Cast<ForeignKeyConstraint>().info;
		if (info.type == ForeignKeyType::FK_TYPE_SELF_REFERENCE_TABLE) {
			// the table itself, which is checked already
			continue;
		}
		auto linked = LookupTable(enforcement.context,
		                          ForeignKeyTarget(table.ParentCatalog().GetName(), table.ParentSchema().name, info));
		if (linked && enforcement.visibility && !enforcement.visibility->IsVisible(*linked)) {
			// a row inserted into the referenced table can't break the foreign key, and tells nothing
			bool insert = what == "INSERT" || what == "COPY FROM";
			if (insert && info.type == ForeignKeyType::FK_TYPE_PRIMARY_KEY_TABLE) {
				continue;
			}
			PolicyError::Refuse(what + " on table " + PolicyError::TableName(table),
			                    "a foreign key links it to a table that is not visible");
		}
		if (!linked) {
			PolicyError::Refuse(
			    what + " on table " + PolicyError::TableName(table),
			    StringUtil::Format("the table %s that a foreign key links it to cannot be found, so the "
			                       "write cannot be checked",
			                       info.table.GetIdentifierName()));
		}
		writes.push_back({enforcement.resolver.Add(*linked), what, PolicyError::TableName(table)});
	}
}

//! A write or DDL on an entry by name: checked if the entry is a table or part of one
static void AddWriteByName(EnforcementContext &enforcement, const QualifiedName &name, const string &what,
                           vector<WriteCheck> &writes, CatalogType type = CatalogType::TABLE_ENTRY) {
	auto target = ResolveTarget(enforcement.context, name, type);
	CheckNotMetadataCatalog(enforcement.context, target.catalog, what);
	if (target.table) {
		AddWrite(enforcement, *target.table, what, writes);
	}
}

void StatementGuard::CheckWrite(EnforcementContext &enforcement, const WriteCheck &write) {
	auto &table = enforcement.resolver.Get(write.table);
	if (!table.Matched()) {
		return;
	}
	auto policies = PolicyError::Names(table.PolicyNames());
	if (write.linked_from) {
		throw PermissionException(PolicyError::Format(
		    "%s on table %s is refused: a foreign key links it to table %s, which is protected by %s, so whether the "
		    "write succeeds would tell what that table holds",
		    write.what, *write.linked_from, table.name, policies));
	}
	throw PermissionException(PolicyError::Format("%s on table %s is refused: the table is protected by %s", write.what,
	                                              table.name, policies));
}

//===--------------------------------------------------------------------===//
// Before binding
//===--------------------------------------------------------------------===//
static void CheckCopy(EnforcementContext &enforcement, CopyInfo &info) {
	auto what = info.is_from ? "COPY FROM" : "COPY TO";
	auto hidden = enforcement.visibility &&
	              VisibilityLookups::FindHidden(enforcement.context, *enforcement.visibility, info.GetQualifiedName(),
	                                            CatalogType::TABLE_ENTRY) != HiddenPart::NONE;
	if (info.is_from && !hidden) {
		// the file is read while COPY binds, so the table it writes to is checked first (a hidden one fails as a
		// missing one when COPY binds)
		auto table = ResolveTarget(enforcement.context, info.GetQualifiedName()).table;
		if (table) {
			vector<WriteCheck> writes;
			AddDataWrite(enforcement, *table, what, writes);
			for (auto &write : writes) {
				StatementGuard::CheckWrite(enforcement, write);
			}
		}
	}
	string path = info.file_path;
	if (info.file_path_expression) {
		if (info.file_path_expression->GetExpressionClass() != ExpressionClass::CONSTANT) {
			PolicyError::Refuse("COPY with a computed file name",
			                    "the file name must be a literal so that it can be checked");
		}
		path = info.file_path_expression->Cast<ConstantExpression>().GetLiteral().ToValue().ToString();
	}
	enforcement.paths.Check(path, what);
}

void StatementGuard::CheckStatement(EnforcementContext &enforcement, SQLStatement &statement) {
	if (RefusalReason(statement.type)) {
		RefuseStatement(statement.type);
	}
	if (statement.type == StatementType::CREATE_STATEMENT &&
	    statement.Cast<CreateStatement>().info->type == CatalogType::TRIGGER_ENTRY) {
		// binding the trigger already binds its statements
		RefuseTrigger();
	}
	if (statement.type == StatementType::COPY_STATEMENT) {
		CheckCopy(enforcement, *statement.Cast<CopyStatement>().info);
	} else if (statement.type == StatementType::EXPLAIN_STATEMENT) {
		CheckStatement(enforcement, *statement.Cast<ExplainStatement>().stmt);
	}
}

//===--------------------------------------------------------------------===//
// After binding
//===--------------------------------------------------------------------===//
constexpr const char *PARTLY_VISIBLE_REASON = "only some of its objects are visible, so the new object would not be";

//! With `visible`, an entry is created or renamed only in a fully visible schema, where it is visible to its creator.
//! In a hidden schema, it fails as in a missing one
static void CheckVisibleSchema(EnforcementContext &enforcement, SchemaCatalogEntry &schema, const string &what) {
	if (!enforcement.visibility) {
		return;
	}
	auto &visibility = *enforcement.visibility;
	auto catalog = schema.ParentCatalog().GetName().GetIdentifierName();
	auto schema_name = schema.name.GetIdentifierName();
	if (!visibility.IsVisible(schema)) {
		// the name of a hidden catalog is, as for one that doesn't exist, the name of a missing schema
		auto missing = visibility.CatalogVisible(catalog) ? schema_name : catalog;
		throw CatalogException::MissingEntry(CatalogType::SCHEMA_ENTRY, Identifier(missing), string(),
		                                     QueryErrorContext());
	}
	if (!visibility.SchemaFullyVisible(catalog, schema_name)) {
		PolicyError::Refuse(StringUtil::Format("%s in schema %s.%s", what, catalog, schema_name),
		                    PARTLY_VISIBLE_REASON);
	}
}

//! With `visible`, a schema is created only in a fully visible catalog. A nested schema in a hidden schema fails as in
//! a missing one, and so does a schema in a hidden catalog: DuckDB then reads the catalog's name as the name of a
//! schema of the default catalog
static void CheckCreateSchema(EnforcementContext &enforcement, const CreateInfo &info, const string &catalog_name) {
	if (!enforcement.visibility) {
		return;
	}
	auto &context = enforcement.context;
	auto &visibility = *enforcement.visibility;
	// the name is [catalog, parent schemas..., schema, <no name>]
	auto parent = info.GetQualifiedName().Parent().Parent();
	auto catalog = catalog_name;
	if (!visibility.CatalogVisible(catalog)) {
		catalog = DatabaseManager::GetDefaultDatabase(context).GetIdentifierName();
		parent = QualifiedName::FromPath({Identifier(catalog), Identifier(catalog_name)});
	}
	if (parent.Path().size() > 1) {
		auto &root = parent.Path()[1];
		auto attached = Catalog::GetCatalogEntry(context, Identifier(catalog));
		auto schema = attached ? attached->GetSchema(context, EntryLookupInfo(CatalogType::SCHEMA_ENTRY, parent),
		                                             OnEntryNotFound::RETURN_NULL)
		                       : nullptr;
		if (!schema || !visibility.IsVisible(*schema)) {
			throw CatalogException("%s is not a catalog or schema", root);
		}
	}
	if (!visibility.CatalogFullyVisible(catalog)) {
		PolicyError::Refuse("CREATE SCHEMA in catalog " + catalog, PARTLY_VISIBLE_REASON);
	}
}

static void CheckCreateTable(EnforcementContext &enforcement, LogicalCreateTable &create, vector<WriteCheck> &writes) {
	auto &info = *create.info;
	auto name =
	    QualifiedName(info.schema.ParentCatalog().GetName(), info.schema.name, info.base->GetQualifiedName().Name());
	CheckNotMetadataCatalog(enforcement.context, name.Catalog().GetIdentifierName(), "CREATE TABLE");
	CheckVisibleSchema(enforcement, info.schema, "CREATE");
	if (enforcement.visibility) {
		VisibilityLookups::CheckDefinition(enforcement.context, *enforcement.visibility, info.schema);
	}
	if (info.base->on_conflict == OnCreateConflict::REPLACE_ON_CONFLICT) {
		AddWriteByName(enforcement, name, "CREATE OR REPLACE TABLE", writes);
	}
	// a foreign key checks every value written to the new table against the referenced table
	for (auto &constraint : info.base->Cast<CreateTableInfo>().constraints) {
		if (constraint->type != ConstraintType::FOREIGN_KEY) {
			continue;
		}
		auto &foreign_key = constraint->Cast<ForeignKeyConstraint>().info;
		if (foreign_key.type != ForeignKeyType::FK_TYPE_FOREIGN_KEY_TABLE) {
			continue;
		}
		AddWriteByName(enforcement, ForeignKeyTarget(name.Catalog(), name.Schema(), foreign_key),
		               "FOREIGN KEY reference", writes);
	}
}

static void CheckCreate(EnforcementContext &enforcement, LogicalCreate &create) {
	auto catalog = create.schema ? create.schema->ParentCatalog().GetName().GetIdentifierName()
	                             : ResolveTarget(enforcement.context, create.info->GetQualifiedName()).catalog;
	CheckNotMetadataCatalog(enforcement.context, catalog, "CREATE");
	if (create.info->type == CatalogType::SCHEMA_ENTRY) {
		CheckCreateSchema(enforcement, *create.info, catalog);
		return;
	}
	if (create.schema) {
		CheckVisibleSchema(enforcement, *create.schema, "CREATE");
	}
	if (!create.schema || !enforcement.visibility) {
		return;
	}
	auto type = create.info->type;
	if (type == CatalogType::VIEW_ENTRY) {
		VisibilityLookups::CheckDefinition(enforcement.context, *enforcement.visibility, *create.schema);
	} else if ((type == CatalogType::MACRO_ENTRY || type == CatalogType::TABLE_MACRO_ENTRY) &&
	           Settings::Get<EnableMacroDependenciesSetting>(enforcement.context)) {
		// DuckDB then binds the body of the macro with lookups of its own, which don't hide what is not visible
		PolicyError::Refuse("CREATE MACRO", "with enable_macro_dependencies, its body could name objects that are "
		                                    "not visible");
	}
}

static void CheckAlter(EnforcementContext &enforcement, LogicalAlter &alter, vector<WriteCheck> &writes) {
	auto &info = *alter.info;
	if (info.type == AlterType::ALTER_DATABASE) {
		PolicyError::Refuse("ALTER DATABASE", "renaming databases could change what the policies apply to");
	}
	AddWriteByName(enforcement, info.GetQualifiedName(), "ALTER", writes, info.GetCatalogType());
	bool rename = (info.type == AlterType::ALTER_TABLE &&
	               info.Cast<AlterTableInfo>().alter_table_type == AlterTableType::RENAME_TABLE) ||
	              (info.type == AlterType::ALTER_VIEW &&
	               info.Cast<AlterViewInfo>().alter_view_type == AlterViewType::RENAME_VIEW);
	if (!enforcement.visibility) {
		return;
	}
	auto name = info.GetQualifiedName();
	Binder::BindSchemaOrCatalog(enforcement.context, name);
	auto entry = Catalog::GetEntry(enforcement.context, EntryLookupInfo(info.GetCatalogType(), name),
	                               OnEntryNotFound::RETURN_NULL);
	if (!entry) {
		return;
	}
	if (rename) {
		// the entry takes a name, which `visible` may not list
		CheckVisibleSchema(enforcement, entry->ParentSchema(), "ALTER ... RENAME");
	}
	VisibilityLookups::CheckAlterDefinition(enforcement.context, info, *entry);
	if (info.type != AlterType::SET_COMMENT && info.type != AlterType::SET_COLUMN_COMMENT) {
		// a comment never fails on what depends on the entry
		VisibilityLookups::CheckDependents(enforcement.context, *enforcement.visibility, *entry, "ALTER");
	}
}

//! Secrets are shared by every connection of the database, and decide where and with which credentials files are read
//! and written
constexpr const char *SECRETS_REASON = "secrets are shared by every connection of the database, and decide where and "
                                       "with which credentials files are read and written";

static void CheckDrop(EnforcementContext &enforcement, LogicalDrop &drop, vector<WriteCheck> &writes) {
	auto &info = *drop.info;
	switch (info.type) {
	case CatalogType::DATABASE_ENTRY:
		PolicyError::Refuse("DROP DATABASE", "detaching databases could change what the policies apply to");
	case CatalogType::SECRET_ENTRY:
		PolicyError::Refuse("DROP SECRET", SECRETS_REASON);
	case CatalogType::PREPARED_STATEMENT:
		// DEALLOCATE: prepared statements belong to the connection
		return;
	case CatalogType::SCHEMA_ENTRY:
	case CatalogType::TABLE_ENTRY:
	case CatalogType::VIEW_ENTRY:
	case CatalogType::INDEX_ENTRY:
	case CatalogType::SEQUENCE_ENTRY:
	case CatalogType::MACRO_ENTRY:
	case CatalogType::TABLE_MACRO_ENTRY:
	case CatalogType::TYPE_ENTRY:
		break;
	default:
		PolicyError::Refuse("DROP " + CatalogTypeToString(info.type),
		                    "it is not known to leave the policies unchanged");
	}
	auto &context = enforcement.context;
	auto what = info.cascade ? "DROP ... CASCADE" : "DROP";
	auto target = ResolveTarget(context, info.GetQualifiedName(), info.type);
	CheckNotMetadataCatalog(context, target.catalog, what);
	if (info.cascade && enforcement.visibility && !enforcement.visibility->CatalogFullyVisible(target.catalog)) {
		PolicyError::Refuse(what, "it could drop or name objects that are not visible");
	}
	if (!info.cascade && enforcement.visibility && info.type != CatalogType::SCHEMA_ENTRY) {
		auto name = info.GetQualifiedName();
		Binder::BindSchemaOrCatalog(context, name);
		auto entry = Catalog::GetEntry(context, EntryLookupInfo(info.type, name), OnEntryNotFound::RETURN_NULL);
		if (entry) {
			VisibilityLookups::CheckDependents(context, *enforcement.visibility, *entry, "DROP");
		}
	}
	if (info.cascade) {
		// CASCADE also drops what depends on the entry (a table whose default uses a sequence, whose column has a
		// type), in any schema of its catalog
		for (auto &table : CatalogTables(context, target.catalog)) {
			AddWrite(enforcement, table, what, writes);
		}
	} else if (target.table) {
		AddWrite(enforcement, *target.table, what, writes);
	}
}

void StatementGuard::CheckOperator(EnforcementContext &enforcement, LogicalOperator &op, vector<WriteCheck> &writes) {
	switch (op.type) {
	// reads (checked by the caller) and operators that change nothing
	case LogicalOperatorType::LOGICAL_INVALID:
	case LogicalOperatorType::LOGICAL_PROJECTION:
	case LogicalOperatorType::LOGICAL_FILTER:
	case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
	case LogicalOperatorType::LOGICAL_WINDOW:
	case LogicalOperatorType::LOGICAL_UNNEST:
	case LogicalOperatorType::LOGICAL_LIMIT:
	case LogicalOperatorType::LOGICAL_ORDER_BY:
	case LogicalOperatorType::LOGICAL_TOP_N:
	case LogicalOperatorType::LOGICAL_DISTINCT:
	case LogicalOperatorType::LOGICAL_SAMPLE:
	case LogicalOperatorType::LOGICAL_PIVOT:
	case LogicalOperatorType::LOGICAL_SECURE_VIEW:
	case LogicalOperatorType::LOGICAL_GET:
	case LogicalOperatorType::LOGICAL_CHUNK_GET:
	case LogicalOperatorType::LOGICAL_DELIM_GET:
	case LogicalOperatorType::LOGICAL_EXPRESSION_GET:
	case LogicalOperatorType::LOGICAL_DUMMY_SCAN:
	case LogicalOperatorType::LOGICAL_EMPTY_RESULT:
	case LogicalOperatorType::LOGICAL_CTE_REF:
	case LogicalOperatorType::LOGICAL_JOIN:
	case LogicalOperatorType::LOGICAL_DELIM_JOIN:
	case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
	case LogicalOperatorType::LOGICAL_ANY_JOIN:
	case LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
	case LogicalOperatorType::LOGICAL_POSITIONAL_JOIN:
	case LogicalOperatorType::LOGICAL_ASOF_JOIN:
	case LogicalOperatorType::LOGICAL_DEPENDENT_JOIN:
	case LogicalOperatorType::LOGICAL_UNION:
	case LogicalOperatorType::LOGICAL_EXCEPT:
	case LogicalOperatorType::LOGICAL_INTERSECT:
	case LogicalOperatorType::LOGICAL_RECURSIVE_CTE:
	case LogicalOperatorType::LOGICAL_MATERIALIZED_CTE:
	case LogicalOperatorType::LOGICAL_TRIGGER:
	case LogicalOperatorType::LOGICAL_TRANSACTION:
	case LogicalOperatorType::LOGICAL_EXPLAIN:
	case LogicalOperatorType::LOGICAL_PREPARE:
	case LogicalOperatorType::LOGICAL_EXECUTE:
		break;
	case LogicalOperatorType::LOGICAL_SET: {
		auto &set = op.Cast<LogicalSet>();
		SettingRules::Check(enforcement.context, enforcement.paths, enforcement.visibility.get(),
		                    set.name.GetIdentifierName(), set.scope, set.value);
		break;
	}
	case LogicalOperatorType::LOGICAL_RESET: {
		auto &reset = op.Cast<LogicalReset>();
		SettingRules::Check(enforcement.context, enforcement.paths, enforcement.visibility.get(),
		                    reset.name.GetIdentifierName(), reset.scope, nullptr);
		break;
	}
	case LogicalOperatorType::LOGICAL_PRAGMA: {
		auto &info = *op.Cast<LogicalPragma>().info;
		FunctionRules::Check(FunctionKind::PRAGMA, enforcement.paths, info.function.GetName().GetIdentifierName(),
		                     info.parameters, info.named_parameters);
		break;
	}
	// writes
	case LogicalOperatorType::LOGICAL_INSERT:
		AddDataWrite(enforcement, op.Cast<LogicalInsert>().table, "INSERT", writes);
		break;
	case LogicalOperatorType::LOGICAL_UPDATE:
		AddDataWrite(enforcement, op.Cast<LogicalUpdate>().table, "UPDATE", writes);
		break;
	case LogicalOperatorType::LOGICAL_DELETE:
		AddDataWrite(enforcement, op.Cast<LogicalDelete>().table, "DELETE", writes);
		break;
	case LogicalOperatorType::LOGICAL_MERGE_INTO:
		AddDataWrite(enforcement, op.Cast<LogicalMergeInto>().table, "MERGE INTO", writes);
		break;
	case LogicalOperatorType::LOGICAL_COPY_TO_FILE:
		enforcement.paths.Check(op.Cast<LogicalCopyToFile>().file_path, "COPY TO");
		break;
	// DDL
	case LogicalOperatorType::LOGICAL_CREATE_INDEX: {
		auto &table = op.Cast<LogicalCreateIndex>().table;
		CheckVisibleSchema(enforcement, table.ParentSchema(), "CREATE");
		AddWrite(enforcement, table, "CREATE INDEX", writes);
		break;
	}
	case LogicalOperatorType::LOGICAL_CREATE_TABLE:
		CheckCreateTable(enforcement, op.Cast<LogicalCreateTable>(), writes);
		break;
	case LogicalOperatorType::LOGICAL_CREATE_SEQUENCE:
	case LogicalOperatorType::LOGICAL_CREATE_VIEW:
	case LogicalOperatorType::LOGICAL_CREATE_SCHEMA:
	case LogicalOperatorType::LOGICAL_CREATE_MACRO:
	case LogicalOperatorType::LOGICAL_CREATE_TYPE:
		CheckCreate(enforcement, op.Cast<LogicalCreate>());
		break;
	case LogicalOperatorType::LOGICAL_CREATE_TRIGGER:
		RefuseTrigger();
	case LogicalOperatorType::LOGICAL_CREATE_SECRET:
		PolicyError::Refuse("CREATE SECRET", SECRETS_REASON);
	case LogicalOperatorType::LOGICAL_ALTER:
		CheckAlter(enforcement, op.Cast<LogicalAlter>(), writes);
		break;
	case LogicalOperatorType::LOGICAL_DROP:
		CheckDrop(enforcement, op.Cast<LogicalDrop>(), writes);
		break;
	// refused outright, for the statements that plan them
	case LogicalOperatorType::LOGICAL_ATTACH:
		RefuseStatement(StatementType::ATTACH_STATEMENT);
	case LogicalOperatorType::LOGICAL_DETACH:
		RefuseStatement(StatementType::DETACH_STATEMENT);
	case LogicalOperatorType::LOGICAL_LOAD:
		RefuseStatement(StatementType::LOAD_STATEMENT);
	case LogicalOperatorType::LOGICAL_UPDATE_EXTENSIONS:
		RefuseStatement(StatementType::UPDATE_EXTENSIONS_STATEMENT);
	case LogicalOperatorType::LOGICAL_EXPORT:
		RefuseStatement(StatementType::EXPORT_STATEMENT);
	case LogicalOperatorType::LOGICAL_COPY_DATABASE:
		RefuseStatement(StatementType::COPY_DATABASE_STATEMENT);
	case LogicalOperatorType::LOGICAL_VACUUM:
		RefuseStatement(StatementType::VACUUM_STATEMENT);
	case LogicalOperatorType::LOGICAL_CONNECT:
		RefuseStatement(StatementType::CONNECT_STATEMENT);
	case LogicalOperatorType::LOGICAL_DISCONNECT:
		RefuseStatement(StatementType::DISCONNECT_STATEMENT);
	case LogicalOperatorType::LOGICAL_EXTERNAL_RESOURCE:
		RefuseStatement(StatementType::EXTERNAL_RESOURCE_STATEMENT);
	case LogicalOperatorType::LOGICAL_EXTENSION_OPERATOR:
		RefuseStatement(StatementType::EXTENSION_STATEMENT);
	}
}

} // namespace duckdb
