#include "visibility.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/catalog/dependency_manager.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry_retriever.hpp"
#include "duckdb/common/exception/catalog_exception.hpp"
#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/common/enums/show_behavior.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/parser/constraint.hpp"
#include "duckdb/parser/constraints/foreign_key_constraint.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/parsed_data/drop_info.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/parser/statement/alter_statement.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/drop_statement.hpp"
#include "duckdb/parser/statement/explain_statement.hpp"
#include "duckdb/parser/tableref.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression_binder.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "ducklake_metadata.hpp"
#include "enforcement_context.hpp"
#include "policy_errors.hpp"
#include "session_state.hpp"
#include "visibility_errors.hpp"

namespace duckdb {

namespace {

//! The system and temp catalogs: built-in functions, and what the session creates for itself
bool AlwaysVisible(const string &catalog) {
	return StringUtil::CIEquals(catalog, SYSTEM_CATALOG) || StringUtil::CIEquals(catalog, TEMP_CATALOG);
}

string Key(const vector<string> &parts) {
	return QualifiedObjectName::Key(parts);
}

//! Whether an error is one to let through rather than handle (an interrupt, or a bug)
bool MustRethrow(const std::exception &ex) {
	ErrorData error(ex);
	return error.Type() == ExceptionType::INTERRUPT || error.Type() == ExceptionType::FATAL ||
	       error.Type() == ExceptionType::INTERNAL;
}

//! The type a lookup of an entry asks for: a lookup of a table finds views too, and names what was looked up
CatalogType LookupType(CatalogType type) {
	return type == CatalogType::VIEW_ENTRY ? CatalogType::TABLE_ENTRY : type;
}

//! The kinds of the entries that a schema keeps among its functions
constexpr CatalogType FUNCTION_TYPES[] = {CatalogType::SCALAR_FUNCTION_ENTRY, CatalogType::TABLE_FUNCTION_ENTRY,
                                          CatalogType::AGGREGATE_FUNCTION_ENTRY, CatalogType::MACRO_ENTRY,
                                          CatalogType::TABLE_MACRO_ENTRY};

bool IsFunction(CatalogType type) {
	for (auto function_type : FUNCTION_TYPES) {
		if (type == function_type) {
			return true;
		}
	}
	return false;
}

//! The error for an entry that is not visible. Its extra info marks it, so that the rebind can raise in its place the
//! error that DuckDB raises for a missing entry
CatalogException HiddenEntryError(CatalogType type, const string &name) {
	auto extra_info = Exception::InitializeExtraInfo(VisibilityLookups::HIDDEN_ENTRY_SUBTYPE, QueryLocation());
	extra_info["name"] = name;
	extra_info["type"] = CatalogTypeToString(type);
	return CatalogException(extra_info,
	                        StringUtil::Format("%s with name %s does not exist!", CatalogTypeToString(type), name));
}

//! Whether an error is the one raised for an entry that is not visible
bool IsHiddenEntryError(const ErrorData &error) {
	auto &extra_info = error.ExtraInfo();
	auto subtype = extra_info.find("error_subtype");
	return subtype != extra_info.end() && subtype->second == VisibilityLookups::HIDDEN_ENTRY_SUBTYPE;
}

//! The search path that DuckDB binds the body of a view in a schema with (Binder::BindView)
vector<CatalogSearchEntry> ViewSearchPath(SchemaCatalogEntry &schema) {
	auto &catalog = schema.ParentCatalog();
	vector<CatalogSearchEntry> search_path;
	search_path.push_back(CatalogSearchEntry::FromSchemaPath(catalog.GetName(), schema.GetSchemaPath()));
	search_path.emplace_back(catalog.GetName(), Identifier(INVALID_SCHEMA), true);
	return search_path;
}

//! Binds the definition of a table as Binder::BindCreateTableInfo does, in the same order: column types, generated
//! columns, CHECK constraints, defaults. Foreign keys name their table outside of these, and StatementGuard checks it
void BindTableDefinition(Binder &binder, SchemaCatalogEntry &schema, const CreateTableInfo &definition) {
	auto table = unique_ptr_cast<CreateInfo, CreateTableInfo>(definition.Copy());
	auto &columns = table->columns;
	for (auto &column : columns.Logical()) {
		if (column.Type().id() == LogicalTypeId::UNBOUND) {
			binder.BindLogicalType(columns.GetColumnMutable(column.Logical()).TypeMutable());
		}
	}
	vector<Identifier> names;
	vector<LogicalType> types;
	for (auto &column : columns.Logical()) {
		names.push_back(column.Name());
		types.push_back(column.Type());
	}
	auto table_index = binder.GenerateTableIndex();
	binder.bind_context.AddGenericBinding(table_index, table->GetTableName(), names, types);
	for (auto &column : columns.Logical()) {
		if (column.Generated()) {
			ExpressionBinder expression_binder(binder, binder.context);
			auto expression = column.GeneratedExpression().Copy();
			expression_binder.Bind(expression);
		}
	}
	vector<unique_ptr<Constraint>> checks;
	for (auto &constraint : table->constraints) {
		if (constraint->type == ConstraintType::CHECK) {
			checks.push_back(constraint->Copy());
		}
	}
	binder.BindConstraints(checks, table->GetTableName(), columns);
	vector<unique_ptr<Expression>> defaults;
	for (auto &column : columns.Physical()) {
		if (column.HasDefaultValue()) {
			binder.BindDefaultValue(column, defaults, schema.ParentCatalog().GetName().GetIdentifierName(),
			                        schema.GetSchemaPath());
		}
	}
}

} // namespace

//===--------------------------------------------------------------------===//
// VisibleSet
//===--------------------------------------------------------------------===//
bool VisibleSet::CatalogVisible(const string &catalog) const {
	return AlwaysVisible(catalog) || names->CatalogListed(catalog) || tagged_catalogs.count(Key({catalog}));
}

bool VisibleSet::SchemaVisible(const string &catalog, const string &schema) const {
	return AlwaysVisible(catalog) || names->SchemaListed(catalog, schema) ||
	       tagged_schemas.count(Key({catalog, schema}));
}

bool VisibleSet::EntryVisible(const string &catalog, const string &schema, const string &name) const {
	return AlwaysVisible(catalog) || names->EntryListed(catalog, schema, name) ||
	       tagged_entries.count(Key({catalog, schema, name}));
}

//===--------------------------------------------------------------------===//
// Visibility
//===--------------------------------------------------------------------===//
Visibility::Visibility(ClientContext &context_p, shared_ptr<const VisibleObjects> names) : context(context_p) {
	visible.names = std::move(names);
}

bool Visibility::CatalogVisible(const string &catalog) {
	ReadTags(catalog);
	return visible.CatalogVisible(catalog);
}

bool Visibility::SchemaVisible(const string &catalog, const string &schema) {
	ReadTags(catalog);
	return visible.SchemaVisible(catalog, schema);
}

bool Visibility::EntryVisible(const string &catalog, const string &schema, const string &name) {
	ReadTags(catalog);
	return visible.EntryVisible(catalog, schema, name);
}

bool Visibility::CatalogFullyVisible(const string &catalog) const {
	return AlwaysVisible(catalog) || visible.names->CatalogFullyListed(catalog);
}

bool Visibility::SchemaFullyVisible(const string &catalog, const string &schema) const {
	return AlwaysVisible(catalog) || visible.names->SchemaFullyListed(catalog, schema);
}

bool Visibility::IsVisible(CatalogEntry &entry) {
	auto &catalog = entry.ParentCatalog();
	if (catalog.IsSystemCatalog() || catalog.IsTemporaryCatalog()) {
		return true;
	}
	auto catalog_name = catalog.GetName().GetIdentifierName();
	auto &schema = entry.type == CatalogType::SCHEMA_ENTRY ? entry.Cast<SchemaCatalogEntry>() : entry.ParentSchema();
	if (schema.GetParentSchema()) {
		// `visible` names schemas with one part
		return CatalogFullyVisible(catalog_name);
	}
	auto schema_name = schema.name.GetIdentifierName();
	if (entry.type == CatalogType::SCHEMA_ENTRY) {
		return SchemaVisible(catalog_name, schema_name);
	}
	return EntryVisible(catalog_name, schema_name, entry.name.GetIdentifierName());
}

void Visibility::AddReplacement(unique_ptr<TableRef> ref) {
	replacements.push_back(std::move(ref));
}

void Visibility::SetDefinition(unique_ptr<CreateInfo> info) {
	definition = std::move(info);
}

void Visibility::SetDefinitionError(ErrorData error) {
	definition_error = make_uniq<ErrorData>(std::move(error));
}

void Visibility::ThrowDefinitionError() {
	if (definition_error) {
		auto error = std::move(definition_error);
		error->Throw();
	}
}

shared_ptr<const VisibleSet> Visibility::Freeze() {
	for (auto &database : DatabaseManager::Get(context).GetDatabases(context)) {
		if (!database->IsSystem()) {
			ReadTags(database->GetName().GetIdentifierName());
		}
	}
	return make_shared_ptr<VisibleSet>(visible);
}

void Visibility::ReadTags(const string &catalog) {
	if (visible.names->tags.empty() || !read_catalogs.insert(Key({catalog})).second) {
		return;
	}
	auto database = DatabaseManager::Get(context).GetDatabase(context, Identifier(catalog));
	if (database) {
		ReadTags(*database);
	}
}

void Visibility::ReadTags(AttachedDatabase &database) {
	if (database.IsSystem() || !DuckLakeMetadata::IsDuckLake(database.GetCatalog())) {
		return;
	}
	vector<DuckLakeEntryTags> entries;
	try {
		entries = DuckLakeMetadata::ReadEntryTags(context, database);
	} catch (std::exception &ex) {
		if (MustRethrow(ex)) {
			throw;
		}
		// when the tags can't be read, nothing is visible by its tags: failing instead would tell the entry apart
		// from a missing one
		return;
	}
	auto catalog = database.GetName().GetIdentifierName();
	for (auto &entry : entries) {
		for (auto &selector : visible.names->tags) {
			if (selector.Matches(entry.tags)) {
				visible.tagged_catalogs.insert(Key({catalog}));
				visible.tagged_schemas.insert(Key({catalog, entry.schema}));
				visible.tagged_entries.insert(Key({catalog, entry.schema, entry.name}));
				break;
			}
		}
	}
}

//===--------------------------------------------------------------------===//
// Lookups
//===--------------------------------------------------------------------===//
namespace {

//! The visibility of the statement being planned. Looked up on every use, as the binder that holds the lookup
//! callback may outlive a statement (a prepared statement)
Visibility &CurrentVisibility(ClientContext &context) {
	auto enforcement = AccessPoliciesState::Enforcement(context);
	if (!enforcement || !enforcement->visibility) {
		// fails the statement, and only it: an internal error would invalidate the database for every connection
		throw PermissionException("access_policies: a name is looked up outside of the statement being planned");
	}
	return *enforcement->visibility;
}

} // namespace

namespace VisibilityLookups {

//! The schema at a path of its catalog and its (possibly nested) schema names, as DuckDB looks up an entry's schema
static optional_ptr<SchemaCatalogEntry> LookupSchema(ClientContext &context, const QualifiedName &path) {
	auto catalog = Catalog::GetCatalogEntry(context, path.Path().front());
	if (!catalog) {
		return nullptr;
	}
	return catalog->GetSchema(context, EntryLookupInfo(CatalogType::SCHEMA_ENTRY, path), OnEntryNotFound::RETURN_NULL);
}

HiddenPart FindHidden(ClientContext &context, Visibility &visibility, const QualifiedName &written, CatalogType type) {
	try {
		CatalogEntryRetriever retriever(context);
		if (type == CatalogType::SCHEMA_ENTRY) {
			if (written.Path().size() == 1 && Catalog::GetCatalogEntry(context, written.Name())) {
				// a name of one part names a catalog, if there is one (Binder::BindSchemaOrCatalog)
				return visibility.CatalogVisible(written.Name().GetIdentifierName()) ? HiddenPart::NONE
				                                                                     : HiddenPart::SCHEMA;
			}
			auto name = Binder::ResolveCatalog(retriever, written);
			auto &catalog_name = name.Path().front();
			if (!Catalog::GetCatalogEntry(context, catalog_name)) {
				return HiddenPart::NONE;
			}
			if (!visibility.CatalogVisible(catalog_name.GetIdentifierName())) {
				return HiddenPart::SCHEMA;
			}
			auto schema = LookupSchema(context, name);
			return schema && !visibility.IsVisible(*schema) ? HiddenPart::ENTRY : HiddenPart::NONE;
		}
		auto name = Binder::BindTableName(retriever, written);
		auto lookup = [&](CatalogType lookup_type) {
			return Catalog::GetEntry(context, EntryLookupInfo(lookup_type, name), OnEntryNotFound::RETURN_NULL);
		};
		auto entry = lookup(LookupType(type));
		if (!entry && IsFunction(type)) {
			// the functions of a schema share their names: a call finds a function of another kind (and fails on its
			// kind), and DROP MACRO drops table macros too
			for (auto other : FUNCTION_TYPES) {
				entry = entry ? entry : lookup(other);
			}
		}
		if (entry) {
			if (!visibility.IsVisible(entry->ParentSchema())) {
				return HiddenPart::SCHEMA;
			}
			return visibility.IsVisible(*entry) ? HiddenPart::NONE : HiddenPart::ENTRY;
		}
		// a missing entry: its schema or catalog may be hidden
		auto qualification = name.Parent();
		if (qualification.Path().empty()) {
			return HiddenPart::NONE;
		}
		auto schema = LookupSchema(context, qualification);
		if (schema) {
			return visibility.IsVisible(*schema) ? HiddenPart::NONE : HiddenPart::SCHEMA;
		}
		auto &catalog_name = name.Catalog();
		if (!catalog_name.empty() && Catalog::GetCatalogEntry(context, catalog_name) &&
		    !visibility.CatalogVisible(catalog_name.GetIdentifierName())) {
			return HiddenPart::SCHEMA;
		}
		// a qualification that is no catalog was taken for one (s.t): it may be a schema
		if (written.Path().size() >= 2 &&
		    FindHidden(context, visibility, written.Parent(), CatalogType::SCHEMA_ENTRY) != HiddenPart::NONE) {
			return HiddenPart::SCHEMA;
		}
		return HiddenPart::NONE;
	} catch (std::exception &ex) {
		if (MustRethrow(ex)) {
			throw;
		}
		return HiddenPart::NONE;
	}
}

void Install(Binder &binder, ClientContext &context) {
	binder.SetCatalogLookupCallback([&context](CatalogEntry &entry) {
		if (!CurrentVisibility(context).IsVisible(entry)) {
			throw HiddenEntryError(LookupType(entry.type), entry.name.GetIdentifierName());
		}
	});
}

void CheckNameArgument(ClientContext &context, Visibility &visibility, const Value &argument) {
	if (argument.IsNull()) {
		return;
	}
	QualifiedName name;
	string error;
	if (!QualifiedName::TryParse(argument.ToString(), name, error)) {
		// the function raises its own error
		return;
	}
	auto part = FindHidden(context, visibility, name, CatalogType::TABLE_ENTRY);
	if (part != HiddenPart::NONE) {
		throw VisibilityErrors::MissingEntry(context, visibility, CatalogTypeToString(CatalogType::TABLE_ENTRY), name,
		                                     part);
	}
}

void CheckDefinition(ClientContext &context, Visibility &visibility, SchemaCatalogEntry &schema) {
	auto definition = visibility.Definition();
	if (!definition) {
		return;
	}
	auto binder = Binder::CreateBinder(context);
	Install(*binder, context);
	try {
		if (definition->type == CatalogType::VIEW_ENTRY) {
			binder->SetCanContainNulls(true);
			binder->EntryRetriever().SetSearchPath(ViewSearchPath(schema));
			auto query = definition->Cast<CreateViewInfo>().query->Copy();
			binder->Bind(*query);
		} else if (definition->type == CatalogType::TABLE_ENTRY) {
			auto &table = definition->Cast<CreateTableInfo>();
			if (table.query) {
				// DuckDB binds the query of CREATE TABLE ... AS with the statement's own lookups
				return;
			}
			binder->SetSearchPath(schema.ParentCatalog(), schema.GetSchemaPath());
			BindTableDefinition(*binder, schema, table);
		}
	} catch (const std::exception &ex) {
		ErrorData error(ex);
		if (IsHiddenEntryError(error) || MustRethrow(ex)) {
			throw;
		}
		// the statement bound, so any other error is one the bind of the statement doesn't raise: a name in the
		// definition that only binds there (a parameter of a macro, a column of the new table)
	}
}

void CheckForeignKeys(ClientContext &context, Visibility &visibility, CreateTableInfo &table) {
	if (table.query) {
		return;
	}
	for (auto &constraint : table.constraints) {
		if (constraint->type != ConstraintType::FOREIGN_KEY) {
			continue;
		}
		auto &foreign_key = constraint->Cast<ForeignKeyConstraint>();
		if (foreign_key.info.type != ForeignKeyType::FK_TYPE_FOREIGN_KEY_TABLE) {
			continue;
		}
		// an unqualified table is looked up in the schema of the new table
		auto written = foreign_key.referenced_table;
		if (written.Path().empty()) {
			written = QualifiedName(foreign_key.info.table);
		}
		auto name = written.Path().size() > 1 ? written : table.GetQualifiedName().WithName(written.Name());
		auto part = FindHidden(context, visibility, name, CatalogType::TABLE_ENTRY);
		if (part == HiddenPart::NONE) {
			continue;
		}
		visibility.SetDefinitionError(ErrorData(VisibilityErrors::MissingEntry(
		    context, visibility, CatalogTypeToString(CatalogType::TABLE_ENTRY), name, part)));
		table.constraints.clear();
		for (auto &column : table.columns.Physical()) {
			if (column.HasDefaultValue()) {
				table.columns.GetColumnMutable(column.Physical()).SetDefaultValue(nullptr);
			}
		}
		return;
	}
}

void CheckAlterDefinition(ClientContext &context, AlterInfo &info, CatalogEntry &entry) {
	if (info.type != AlterType::ALTER_TABLE || entry.type != CatalogType::TABLE_ENTRY) {
		return;
	}
	auto &alter = info.Cast<AlterTableInfo>();
	auto &table = entry.Cast<TableCatalogEntry>();
	auto &schema = table.ParentSchema();
	auto catalog_name = schema.ParentCatalog().GetName().GetIdentifierName();
	auto binder = Binder::CreateBinder(context);
	Install(*binder, context);
	binder->SetSearchPath(schema.ParentCatalog(), schema.GetSchemaPath());
	vector<unique_ptr<Expression>> defaults;
	try {
		switch (alter.alter_table_type) {
		case AlterTableType::ADD_COLUMN: {
			auto column = alter.Cast<AddColumnInfo>().new_column.Copy();
			binder->BindLogicalType(column.TypeMutable());
			if (column.HasDefaultValue()) {
				binder->BindDefaultValue(column, defaults, catalog_name, schema.GetSchemaPath());
			}
			break;
		}
		case AlterTableType::SET_DEFAULT: {
			auto &set_default = alter.Cast<SetDefaultInfo>();
			if (!set_default.expression || set_default.column_path.size() != 1) {
				break;
			}
			auto &existing = table.GetColumns().GetColumn(set_default.column_path[0]);
			ColumnDefinition column(existing.Name(), existing.Type());
			column.SetDefaultValue(set_default.expression->Copy());
			binder->BindDefaultValue(column, defaults, catalog_name, schema.GetSchemaPath());
			break;
		}
		case AlterTableType::ALTER_COLUMN_TYPE: {
			auto &change = alter.Cast<ChangeColumnTypeInfo>();
			auto type = change.target_type;
			binder->BindLogicalType(type);
			if (change.expression) {
				vector<Identifier> names;
				vector<LogicalType> types;
				for (auto &column : table.GetColumns().Logical()) {
					names.push_back(column.Name());
					types.push_back(column.Type());
				}
				binder->bind_context.AddGenericBinding(binder->GenerateTableIndex(), table.name, names, types);
				ExpressionBinder expression_binder(*binder, context);
				auto expression = change.expression->Copy();
				expression_binder.Bind(expression);
			}
			break;
		}
		default:
			break;
		}
	} catch (const std::exception &ex) {
		ErrorData error(ex);
		if (IsHiddenEntryError(error) || MustRethrow(ex)) {
			throw;
		}
		// DuckDB raises the other errors when it alters the table
	}
}

void CheckDependents(ClientContext &context, Visibility &visibility, CatalogEntry &entry, const string &what) {
	auto dependencies = entry.ParentCatalog().GetDependencyManager();
	if (!dependencies) {
		return;
	}
	bool hidden = false;
	dependencies->Scan(context, [&](CatalogEntry &object, CatalogEntry &dependent, const DependencyDependentFlags &) {
		if (hidden || object.type != entry.type || object.name != entry.name ||
		    dependent.type == CatalogType::INDEX_ENTRY || &object.ParentCatalog() != &entry.ParentCatalog()) {
			// an index belongs to its table, and goes with it
			return;
		}
		if (object.type != CatalogType::SCHEMA_ENTRY && object.ParentSchema().name != entry.ParentSchema().name) {
			return;
		}
		hidden = !visibility.IsVisible(dependent);
	});
	if (hidden) {
		auto name = entry.type == CatalogType::SCHEMA_ENTRY
		                ? QualifiedName(entry.ParentCatalog().GetName(), Identifier(), entry.name)
		                : QualifiedName(entry.ParentCatalog().GetName(), entry.ParentSchema().name, entry.name);
		PolicyError::Refuse(StringUtil::Format("%s on %s %s", what, StringUtil::Lower(CatalogTypeToString(entry.type)),
		                                       name.ToString()),
		                    "an object that is not visible depends on it");
	}
}

void CheckSearchPath(ClientContext &context, Visibility &visibility, const string &value, bool schema) {
	auto set_type = schema ? CatalogSetPathType::SET_SCHEMA : CatalogSetPathType::SET_SCHEMAS;
	vector<CatalogSearchEntry> written;
	CatalogSearchPath resolved(context);
	try {
		written = schema ? vector<CatalogSearchEntry> {CatalogSearchEntry::Parse(value)}
		                 : CatalogSearchEntry::ParseList(value);
		resolved.Set(written, set_type);
	} catch (const std::exception &ex) {
		if (MustRethrow(ex)) {
			throw;
		}
		// DuckDB raises its own error when the setting is set
		return;
	}
	auto &paths = resolved.GetSetPaths();
	for (idx_t i = 0; i < paths.size() && i < written.size(); i++) {
		auto &entry = paths[i];
		auto found =
		    Catalog::GetSchema(context, entry.GetCatalog(), entry.GetSchemaPath(), OnEntryNotFound::RETURN_NULL);
		if (found && !visibility.IsVisible(*found)) {
			throw CatalogException("%s: No catalog + schema named \"%s\" found.",
			                       schema ? "SET schema" : "SET search_path", written[i].ToString());
		}
	}
}

void CheckSessionPath(ClientContext &context, Visibility &visibility) {
	auto &search_path = *ClientData::Get(context).catalog_search_path;
	auto check = [&](CatalogSearchEntry entry, const string &what) {
		if (entry.GetCatalog().empty()) {
			entry.SetCatalog(DatabaseManager::GetDefaultDatabase(context));
		}
		auto found =
		    Catalog::GetSchema(context, entry.GetCatalog(), entry.GetSchemaPath(), OnEntryNotFound::RETURN_NULL);
		if (found && !visibility.IsVisible(*found)) {
			PolicyError::InvalidSetting(StringUtil::Format(
			    "%s %s is not visible: list it, or USE a visible schema first", what, entry.ToString()));
		}
	};
	check(search_path.GetDefault(), "the current schema");
	for (auto &entry : search_path.GetSetPaths()) {
		check(entry, "the search path entry");
	}
}

void CheckLookedUpNames(ClientContext &context, Visibility &visibility, SQLStatement &statement) {
	auto &checked =
	    statement.type == StatementType::EXPLAIN_STATEMENT ? *statement.Cast<ExplainStatement>().stmt : statement;
	bool looked_up = false;
	if (checked.type == StatementType::CREATE_STATEMENT) {
		auto type = checked.Cast<CreateStatement>().info->type;
		looked_up = type == CatalogType::TYPE_ENTRY || type == CatalogType::INDEX_ENTRY;
	}
	for (auto &show : VisibilityErrors::Shows(checked)) {
		looked_up = looked_up || show.get().show_type == ShowType::SHOW_FROM;
	}
	if (!looked_up) {
		return;
	}
	auto hidden = VisibilityErrors::FirstHidden(context, visibility, checked);
	if (hidden) {
		throw HiddenEntryError(hidden->type, hidden->name.Name().GetIdentifierName());
	}
}

void CheckAlterIfExists(ClientContext &context, Visibility &visibility, SQLStatement &statement) {
	if (statement.type != StatementType::ALTER_STATEMENT) {
		return;
	}
	auto &info = *statement.Cast<AlterStatement>().info;
	if (info.if_not_found == OnEntryNotFound::THROW_EXCEPTION ||
	    FindHidden(context, visibility, info.GetQualifiedName(), info.GetCatalogType()) == HiddenPart::NONE) {
		return;
	}
	// DuckDB binds an ALTER of a missing entry with IF EXISTS into one that does nothing
	visibility.AddReplaced(VisibilityErrors::ReplaceHidden(context, visibility, statement));
}

void HideOwnSetting(ClientContext &context, SQLStatement &statement) {
	for (auto &show_ref : VisibilityErrors::Shows(statement)) {
		auto &show = show_ref.get();
		if (show.show_type != ShowType::SHOW || show.query || show.qualified_name.Path().size() != 1 ||
		    !StringUtil::CIEquals(show.GetTableName().GetIdentifierName(), ACCESS_POLICIES_SETTING)) {
			continue;
		}
		if (Settings::Get<ShowBehaviorSetting>(context) == ShowBehaviorType::SETTING) {
			throw CatalogException("Setting with name \"%s\" does not exist", show.qualified_name.ToString());
		}
		// describes a table of that name, without falling back to the setting
		show.show_type = ShowType::DESCRIBE;
	}
}

void CheckDrop(ClientContext &context, Visibility &visibility, DropStatement &statement) {
	auto &info = *statement.info;
	switch (info.type) {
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
		// the statement guard refuses the others, or they drop nothing of a catalog
		return;
	}
	auto part = FindHidden(context, visibility, info.GetQualifiedName(), info.type);
	if (part == HiddenPart::NONE) {
		return;
	}
	// a catalog that hides something is not fully visible. For a missing entry, DuckDB looks the entry up before
	// StatementGuard refuses CASCADE there, but not a schema, nor with IF EXISTS
	if (info.cascade &&
	    (info.type == CatalogType::SCHEMA_ENTRY || info.if_not_found != OnEntryNotFound::THROW_EXCEPTION)) {
		PolicyError::Refuse("DROP ... CASCADE", "it could drop or name objects that are not visible");
	}
	if (info.if_not_found == OnEntryNotFound::THROW_EXCEPTION) {
		// DROP names the type it drops, a view included
		throw VisibilityErrors::MissingEntry(context, visibility, CatalogTypeToString(info.type),
		                                     info.GetQualifiedName(), part);
	}
	// IF EXISTS: the DROP does nothing, as for a missing entry. It becomes a DEALLOCATE of a name that no prepared
	// statement has, which DuckDB binds without looking anything up, and runs as a no-op
	auto &prepared = ClientData::Get(context).prepared_statements;
	string unused = "access_policies_hidden_drop";
	for (idx_t i = 0; prepared.find(Identifier(unused)) != prepared.end(); i++) {
		unused = "access_policies_hidden_drop_" + to_string(i);
	}
	auto deallocate = make_uniq<DropInfo>();
	deallocate->type = CatalogType::PREPARED_STATEMENT;
	deallocate->SetQualifiedName(QualifiedName(Identifier(unused)));
	deallocate->if_not_found = OnEntryNotFound::RETURN_NULL;
	statement.info = std::move(deallocate);
}

} // namespace VisibilityLookups

} // namespace duckdb
