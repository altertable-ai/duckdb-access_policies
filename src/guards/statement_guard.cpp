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
#include "duckdb/parser/parsed_data/alter_schema_info.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/parser/parsed_data/copy_info.hpp"
#include "duckdb/parser/parsed_data/create_schema_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/drop_info.hpp"
#include "duckdb/parser/statement/copy_statement.hpp"
#include "duckdb/parser/statement/alter_statement.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/drop_statement.hpp"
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
#include "hidden_lookups.hpp"
#include "policy_errors.hpp"
#include "policy_statements.hpp"
#include "session_path.hpp"
#include "setting_rules.hpp"
#include "visible_ddl.hpp"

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
static void CheckNotMetadataCatalog(EnforcementContext &enforcement, const string &catalog, const string &what) {
	if (!enforcement.visibility.CatalogVisible(catalog)) {
		// with `visible`, refusing a hidden metadata catalog would tell that it exists: it fails as a missing one when
		// it is looked up
		return;
	}
	if (DuckLakeMetadata::IsMetadataCatalog(enforcement.context, catalog)) {
		PolicyError::Refuse(what, StringUtil::Format("\"%s\" is the metadata catalog of a DuckLake catalog", catalog));
	}
}

void StatementGuard::CheckNotMetadata(EnforcementContext &enforcement, TableCatalogEntry &table, const string &what) {
	CheckNotMetadataCatalog(enforcement, table.ParentCatalog().GetName().GetIdentifierName(), what);
}

//! The entry as a table, when it is one (tables and views share a catalog set: a lookup of a table finds views too)
static optional_ptr<TableCatalogEntry> AsTable(optional_ptr<CatalogEntry> entry) {
	if (entry && entry->type == CatalogType::TABLE_ENTRY) {
		return entry->Cast<TableCatalogEntry>();
	}
	return nullptr;
}

static optional_ptr<TableCatalogEntry> LookupTable(ClientContext &context, const QualifiedName &name) {
	return AsTable(
	    Catalog::GetEntry(context, EntryLookupInfo(CatalogType::TABLE_ENTRY, name), OnEntryNotFound::RETURN_NULL));
}

//! What a name of an entry of kind `type` refers to
static NamedTarget ResolveEntryTarget(ClientContext &context, const QualifiedName &name_p,
                                      CatalogType type = CatalogType::TABLE_ENTRY) {
	auto name = name_p;
	Binder::BindSchemaOrCatalog(context, name);
	NamedTarget target;
	target.catalog =
	    (name.Catalog().empty() ? DatabaseManager::GetDefaultDatabase(context) : name.Catalog()).GetIdentifierName();
	target.entry = Catalog::GetEntry(context, EntryLookupInfo(HiddenLookups::LookupType(type), name),
	                                 OnEntryNotFound::RETURN_NULL);
	if (target.entry && target.entry->type == CatalogType::INDEX_ENTRY) {
		auto &index = target.entry->Cast<IndexCatalogEntry>();
		target.table = LookupTable(
		    context, QualifiedName(index.ParentCatalog().GetName(), index.GetSchemaName(), index.GetTableName()));
	} else {
		target.table = AsTable(target.entry);
	}
	return target;
}

//! The name of the schema of a bound CREATE SCHEMA, ALTER SCHEMA or DROP SCHEMA, as DuckDB resolved it
//! (Binder::ResolveCatalog): it is not resolved again
struct BoundSchemaName {
	//! Empty when the name has none: the default catalog
	Identifier catalog;
	//! Its parents first
	vector<Identifier> path;
};

static BoundSchemaName BoundSchema(const CreateSchemaInfo &info) {
	BoundSchemaName name {info.SchemaCatalog(), info.ParentSchemas()};
	name.path.push_back(info.SchemaName());
	return name;
}

static BoundSchemaName BoundSchema(const AlterSchemaInfo &info) {
	return {info.SchemaCatalog(), info.SchemaPath()};
}

//! Mirrors DuckDB (Binder::Bind(DropStatement &), bind_drop.cpp): the bound name is [catalog, parents..., schema]
static BoundSchemaName BoundSchema(const DropInfo &info) {
	auto &path = info.GetQualifiedName().Path();
	if (path.size() < 2) {
		return {Identifier(), path};
	}
	return {path.front(), vector<Identifier>(path.begin() + 1, path.end())};
}

//! The schema that a bound name names, when it exists
static NamedTarget ResolveSchemaTarget(ClientContext &context, const BoundSchemaName &name) {
	auto catalog = name.catalog.empty() ? DatabaseManager::GetDefaultDatabase(context) : name.catalog;
	NamedTarget target;
	target.catalog = catalog.GetIdentifierName();
	vector<Identifier> path {catalog};
	path.insert(path.end(), name.path.begin(), name.path.end());
	target.entry = HiddenLookups::LookupSchema(context, catalog, QualifiedName::FromPath(std::move(path))).get();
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
	StatementGuard::CheckNotMetadata(enforcement, table, what);
	writes.push_back({enforcement.resolver.Add(table), what, {}});
}

//! The table at the other end of a foreign key of a table in `catalog` and `schema`
static QualifiedName ForeignKeyTarget(const Identifier &catalog, const Identifier &schema, const ForeignKeyInfo &info) {
	return QualifiedName(catalog, info.schema.GetIdentifierName().empty() ? schema : info.schema, info.table);
}

//! How a write changes the rows of a table
enum class RowWrite : uint8_t {
	//! It only adds rows (INSERT, COPY FROM)
	INSERT,
	//! It may change or remove rows
	CHANGE
};

//! A write of rows to a table. A foreign key checks every row written against the tables it links the table to, in
//! either direction (an insert needs the referenced key, a delete needs it unreferenced): whether the write succeeds
//! tells what those tables hold, so it is refused when one of them is protected
static void AddDataWrite(EnforcementContext &enforcement, TableCatalogEntry &table, const string &what,
                         RowWrite row_write, vector<WriteCheck> &writes) {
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
		if (linked && !enforcement.visibility.IsVisible(*linked)) {
			// a row inserted into the referenced table can't break the foreign key, and tells nothing
			if (row_write == RowWrite::INSERT && info.type == ForeignKeyType::FK_TYPE_PRIMARY_KEY_TABLE) {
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

//! A write or DDL on a named entry: checked if the entry is a table or part of one
static void AddTargetWrite(EnforcementContext &enforcement, NamedTarget target, const string &what,
                           vector<WriteCheck> &writes) {
	CheckNotMetadataCatalog(enforcement, target.catalog, what);
	if (target.table) {
		AddWrite(enforcement, *target.table, what, writes);
	}
}

//! A write or DDL on a table by name
static void AddWriteByName(EnforcementContext &enforcement, const QualifiedName &name, const string &what,
                           vector<WriteCheck> &writes) {
	AddTargetWrite(enforcement, ResolveEntryTarget(enforcement.context, name), what, writes);
}

void StatementGuard::CheckWrite(EnforcementContext &enforcement, const WriteCheck &write) {
	auto &table = enforcement.resolver.Get(write.table);
	if (!table.Matched()) {
		return;
	}
	// without their names, the policies are not named, nor is the table of a foreign key, which may not be visible
	bool named = enforcement.NamesPolicies();
	auto policies = PolicyError::Names(table.PolicyNames());
	if (!write.linked_from) {
		auto reason = named ? "the table is protected by " + policies : "policies protect the table";
		throw PermissionException(PolicyError::Format("%s on table %s is refused: %s", write.what, table.name, reason));
	}
	auto linked = named ? StringUtil::Format("table %s, which is protected by %s", table.name, policies)
	                    : "a table that policies protect";
	throw PermissionException(
	    PolicyError::Format("%s on table %s is refused: a foreign key links it to %s, so whether the write succeeds "
	                        "would tell what that table holds",
	                        write.what, *write.linked_from, linked));
}

//===--------------------------------------------------------------------===//
// Before binding
//===--------------------------------------------------------------------===//
static void CheckCopy(EnforcementContext &enforcement, CopyInfo &info) {
	auto what = info.is_from ? "COPY FROM" : "COPY TO";
	if (info.is_from) {
		// the file is read while COPY binds, so the table it writes to is checked first (a hidden one was renamed to a
		// missing one, which COPY then fails on)
		auto table = ResolveEntryTarget(enforcement.context, info.GetQualifiedName()).table;
		if (table) {
			vector<WriteCheck> writes;
			AddDataWrite(enforcement, *table, what, RowWrite::INSERT, writes);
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

//! Why DDL on a kind of entry that the checks don't know is refused
constexpr const char *UNKNOWN_TARGET_REASON = "it is not known to leave the policies unchanged";

//! DROP of a kind of entry that the checks don't know is refused: so is everything but a schema, the entries of a
//! schema that `visible` hides by name, and what CheckDrop refuses or allows by kind
static void CheckDropKind(CatalogType type) {
	switch (type) {
	case CatalogType::SCHEMA_ENTRY:
	case CatalogType::DATABASE_ENTRY:
	case CatalogType::SECRET_ENTRY:
	case CatalogType::PREPARED_STATEMENT:
		return;
	default:
		if (!StatementNames::IsEntryTarget(type)) {
			PolicyError::Refuse("DROP " + CatalogTypeToString(type), UNKNOWN_TARGET_REASON);
		}
	}
}

//! ALTER (or COMMENT ON) of a kind of entry that the checks don't know is refused
static void CheckAlterKind(const AlterInfo &info) {
	switch (info.type) {
	case AlterType::ALTER_DATABASE:
	case AlterType::ALTER_SCHEMA:
	case AlterType::SET_COLUMN_COMMENT:
		// a column of a table or of a view: DuckDB knows which only once the statement is bound
		return;
	default:
		if (!StatementNames::IsEntryTarget(info.GetCatalogType())) {
			PolicyError::Refuse("ALTER " + CatalogTypeToString(info.GetCatalogType()), UNKNOWN_TARGET_REASON);
		}
	}
}

void StatementGuard::CheckStatement(EnforcementContext &enforcement, SQLStatement &statement) {
	if (PolicyStatements::IsPolicyStatement(statement)) {
		// refused when it is planned once the policies are locked
		return;
	}
	if (RefusalReason(statement.type)) {
		RefuseStatement(statement.type);
	}
	switch (statement.type) {
	case StatementType::CREATE_STATEMENT:
		if (statement.Cast<CreateStatement>().info->type == CatalogType::TRIGGER_ENTRY) {
			// binding the trigger already binds its statements
			RefuseTrigger();
		}
		break;
	case StatementType::DROP_STATEMENT:
		// before the bind, where DuckDB looks up what these name (the table of a trigger) with nothing hidden
		CheckDropKind(statement.Cast<DropStatement>().info->type);
		break;
	case StatementType::ALTER_STATEMENT:
		CheckAlterKind(*statement.Cast<AlterStatement>().info);
		break;
	case StatementType::COPY_STATEMENT:
		CheckCopy(enforcement, *statement.Cast<CopyStatement>().info);
		break;
	case StatementType::EXPLAIN_STATEMENT:
		CheckStatement(enforcement, *statement.Cast<ExplainStatement>().stmt);
		break;
	default:
		break;
	}
}

//===--------------------------------------------------------------------===//
// After binding
//===--------------------------------------------------------------------===//
static void CheckCreateTable(EnforcementContext &enforcement, LogicalCreateTable &create, vector<WriteCheck> &writes) {
	auto &info = *create.info;
	auto name =
	    QualifiedName(info.schema.ParentCatalog().GetName(), info.schema.name, info.base->GetQualifiedName().Name());
	CheckNotMetadataCatalog(enforcement, name.Catalog().GetIdentifierName(), "CREATE TABLE");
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
	VisibleDDL::CheckCreate(enforcement, info.schema, CatalogType::TABLE_ENTRY);
}

//! CREATE of a sequence, view, schema, macro or type
static void CheckCreate(EnforcementContext &enforcement, LogicalCreate &create) {
	auto &info = *create.info;
	if (info.type == CatalogType::SCHEMA_ENTRY) {
		auto schema = BoundSchema(info.Cast<CreateSchemaInfo>());
		auto catalog = ResolveSchemaTarget(enforcement.context, schema).catalog;
		CheckNotMetadataCatalog(enforcement, catalog, "CREATE");
		VisibleDDL::CheckCreateSchema(enforcement, catalog, schema.path);
		return;
	}
	auto catalog = create.schema ? create.schema->ParentCatalog().GetName().GetIdentifierName()
	                             : ResolveEntryTarget(enforcement.context, info.GetQualifiedName()).catalog;
	CheckNotMetadataCatalog(enforcement, catalog, "CREATE");
	if (create.schema) {
		VisibleDDL::CheckCreate(enforcement, *create.schema, info.type);
	}
}

static void CheckAlter(EnforcementContext &enforcement, LogicalAlter &alter, vector<WriteCheck> &writes) {
	auto &info = *alter.info;
	auto &context = enforcement.context;
	NamedTarget target;
	if (info.type == AlterType::ALTER_DATABASE) {
		PolicyError::Refuse("ALTER DATABASE", "renaming databases could change what the policies apply to");
	} else if (info.type == AlterType::ALTER_SCHEMA) {
		target = ResolveSchemaTarget(context, BoundSchema(info.Cast<AlterSchemaInfo>()));
	} else {
		CheckAlterKind(info);
		target = ResolveEntryTarget(context, info.GetQualifiedName(), info.GetCatalogType());
	}
	AddTargetWrite(enforcement, target, "ALTER", writes);
	VisibleDDL::CheckAlter(enforcement, info, target.entry);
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
	default:
		break;
	}
	auto &context = enforcement.context;
	auto what = info.cascade ? "DROP ... CASCADE" : "DROP";
	NamedTarget target;
	if (info.type == CatalogType::SCHEMA_ENTRY) {
		target = ResolveSchemaTarget(context, BoundSchema(info));
	} else {
		CheckDropKind(info.type);
		target = ResolveEntryTarget(context, info.GetQualifiedName(), info.type);
	}
	CheckNotMetadataCatalog(enforcement, target.catalog, what);
	if (info.cascade) {
		// CASCADE also drops what depends on the entry (a table whose default uses a sequence, whose column has a
		// type), in any schema of its catalog
		for (auto &table : CatalogTables(context, target.catalog)) {
			AddWrite(enforcement, table, what, writes);
		}
	} else if (target.table) {
		AddWrite(enforcement, *target.table, what, writes);
	}
	VisibleDDL::CheckDrop(enforcement, info, target);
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
		SettingRules::Check(enforcement.paths, set.name.GetIdentifierName(), set.scope, set.value);
		SessionPath::ResolveSet(enforcement.visibility, set.name, set.scope, set.value);
		break;
	}
	case LogicalOperatorType::LOGICAL_RESET: {
		auto &reset = op.Cast<LogicalReset>();
		SettingRules::Check(enforcement.paths, reset.name.GetIdentifierName(), reset.scope, nullptr);
		SessionPath::CheckReset(enforcement.visibility, reset.name, reset.scope);
		break;
	}
	case LogicalOperatorType::LOGICAL_PRAGMA: {
		auto &info = *op.Cast<LogicalPragma>().info;
		FunctionRules::CheckPragma(enforcement, info.function.GetName().GetIdentifierName(), info.parameters,
		                           info.named_parameters);
		break;
	}
	// writes
	case LogicalOperatorType::LOGICAL_INSERT:
		AddDataWrite(enforcement, op.Cast<LogicalInsert>().table, "INSERT", RowWrite::INSERT, writes);
		break;
	case LogicalOperatorType::LOGICAL_UPDATE:
		AddDataWrite(enforcement, op.Cast<LogicalUpdate>().table, "UPDATE", RowWrite::CHANGE, writes);
		break;
	case LogicalOperatorType::LOGICAL_DELETE:
		AddDataWrite(enforcement, op.Cast<LogicalDelete>().table, "DELETE", RowWrite::CHANGE, writes);
		break;
	case LogicalOperatorType::LOGICAL_MERGE_INTO:
		AddDataWrite(enforcement, op.Cast<LogicalMergeInto>().table, "MERGE INTO", RowWrite::CHANGE, writes);
		break;
	case LogicalOperatorType::LOGICAL_COPY_TO_FILE:
		enforcement.paths.Check(op.Cast<LogicalCopyToFile>().file_path, "COPY TO");
		break;
	// DDL
	case LogicalOperatorType::LOGICAL_CREATE_INDEX: {
		auto &table = op.Cast<LogicalCreateIndex>().table;
		AddWrite(enforcement, table, "CREATE INDEX", writes);
		VisibleDDL::CheckCreate(enforcement, table.ParentSchema(), CatalogType::INDEX_ENTRY);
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
