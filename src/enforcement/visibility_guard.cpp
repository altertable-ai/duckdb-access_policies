#include "visibility_guard.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/catalog/dependency_manager.hpp"
#include "duckdb/common/exception/catalog_exception.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/parsed_data/drop_info.hpp"
#include "duckdb/parser/query_error_context.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/drop_statement.hpp"
#include "duckdb/parser/statement/explain_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/planner/operator/logical_alter.hpp"
#include "duckdb/planner/operator/logical_create.hpp"
#include "duckdb/planner/operator/logical_create_index.hpp"
#include "duckdb/planner/operator/logical_create_table.hpp"
#include "duckdb/planner/operator/logical_drop.hpp"
#include "duckdb/planner/operator/logical_reset.hpp"
#include "duckdb/planner/operator/logical_set.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression_binder.hpp"
#include "enforcement_context.hpp"
#include "hidden_names.hpp"
#include "hidden_lookups.hpp"
#include "own_setting.hpp"
#include "statement_guard.hpp"
#include "statement_names.hpp"
#include "policy_errors.hpp"
#include "upstream_compat.hpp"
#include "visibility.hpp"

namespace duckdb {

namespace VisibilityGuard {

BindState::BindState() = default;
BindState::~BindState() = default;
BindState::BindState(BindState &&) noexcept = default;
BindState &BindState::operator=(BindState &&) noexcept = default;

} // namespace VisibilityGuard

namespace {

constexpr const char *PARTLY_VISIBLE_REASON = "only some of its objects are visible, so the new object would not be";

//! The statement that is bound: an EXPLAIN binds the statement it explains
SQLStatement &EffectiveStatement(SQLStatement &statement) {
	return statement.type == StatementType::EXPLAIN_STATEMENT ? *statement.Cast<ExplainStatement>().stmt : statement;
}

//! Mirrors DuckDB (DuckCatalog::DropSchema, duck_catalog.cpp): DuckDB looks the schema of DROP SCHEMA up only when it
//! drops it, so the error of a missing schema is raised once the statement is bound and checked
void DeferMissingSchema(VisibilityGuard::BindState &state, const DropInfo &info) {
	if (info.type != CatalogType::SCHEMA_ENTRY || info.if_not_found != OnEntryNotFound::THROW_EXCEPTION ||
	    !state.renamed.must_fail) {
		return;
	}
	// DROP SCHEMA names one schema: the hidden part of its name is the name of the missing schema (DuckDB takes an
	// unknown catalog for a schema)
	D_ASSERT(state.renamed.renamed.size() == 1);
	auto &hidden = state.renamed.renamed.front().second;
	state.deferred_error = make_uniq<ErrorData>(
	    CatalogException::MissingEntry(CatalogType::SCHEMA_ENTRY, Identifier(hidden), string(), QueryErrorContext()));
}

//! Whether an error raised while a definition is bound again must fail the statement: an unrecoverable one, or the
//! error of a hidden name (the lookups that hide entries raised it, or it names a name that replaced a hidden one)
bool MustPropagate(const HiddenNames &hidden_names, const ErrorData &error) {
	return PolicyError::IsUnrecoverable(error) || HiddenLookups::IsHiddenEntryError(error) ||
	       hidden_names.NamesRenamed(error);
}

//! The binds where DuckDB replaces the lookups of the statement's binder with its own, and what checks them again:
//! the definition of a table (CheckDefinition); the types of CREATE TYPE and the expressions of an index, whose names
//! all resolve as the session resolves them, so PreBind replaced the hidden ones. The bodies of macros only with
//! enable_macro_dependencies, which CheckCreate refuses. docs/UPDATING.md lists DuckDB's SetCatalogLookupCallback calls
bool ReplacesLookups(LogicalOperator &op) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_CREATE_TABLE:
	case LogicalOperatorType::LOGICAL_CREATE_TYPE:
	case LogicalOperatorType::LOGICAL_CREATE_INDEX:
		return true;
	default:
		return false;
	}
}

//! An entry is created or renamed only in a fully visible schema
void CheckVisibleSchema(Visibility &visibility, SchemaCatalogEntry &schema, const string &what) {
	auto catalog = schema.ParentCatalog().GetName().GetIdentifierName();
	auto schema_name = schema.name.GetIdentifierName();
	if (!visibility.IsVisible(schema)) {
		// PreBind replaced a hidden schema named by the statement, and the current schema is visible: nothing can get
		// here, and it is refused if it does
		PolicyError::Refuse(what, "the schema is not visible");
	}
	if (!visibility.SchemaFullyVisible(catalog, schema_name)) {
		PolicyError::Refuse(StringUtil::Format("%s in schema %s.%s", what, catalog, schema_name),
		                    PARTLY_VISIBLE_REASON);
	}
}

//! Binds again, with the lookups that hide entries, the definition of the view or table that the statement creates in
//! `schema`: DuckDB bound it with lookups of its own. A name that is not visible fails as a missing one
void CheckDefinition(EnforcementContext &enforcement, SchemaCatalogEntry &schema) {
	auto &definition = enforcement.bind_state.definition;
	if (!definition) {
		return;
	}
	auto &context = enforcement.context;
	auto binder = Binder::CreateBinder(context);
	HiddenLookups::Install(*binder, context);
	try {
		if (definition->type == CatalogType::VIEW_ENTRY) {
			binder->SetCanContainNulls(true);
			binder->EntryRetriever().SetSearchPath(UpstreamCompat::ViewSearchPath(schema));
			auto query = definition->Cast<CreateViewInfo>().query->Copy();
			binder->Bind(*query);
		} else if (definition->type == CatalogType::TABLE_ENTRY) {
			auto &table = definition->Cast<CreateTableInfo>();
			if (table.query) {
				// DuckDB binds the query of CREATE TABLE ... AS with the statement's own lookups
				return;
			}
			binder->SetSearchPath(schema.ParentCatalog(), schema.GetSchemaPath());
			UpstreamCompat::BindTableDefinition(*binder, schema, table);
		}
	} catch (const std::exception &ex) {
		if (MustPropagate(enforcement.hidden_names, ErrorData(ex))) {
			throw;
		}
		// the statement bound, so any other error is one the bind of the statement doesn't raise: a name in the
		// definition that only binds there (a parameter of a macro, a column of the new table)
	}
}

//! ALTER TABLE binds the types, defaults and conversions it adds with lookups of its own, when it alters the table:
//! they are bound now with the lookups that hide entries, and a hidden name fails as a missing one
void CheckAlterDefinition(EnforcementContext &enforcement, AlterInfo &info, CatalogEntry &entry) {
	if (info.type != AlterType::ALTER_TABLE || entry.type != CatalogType::TABLE_ENTRY) {
		return;
	}
	auto &context = enforcement.context;
	auto &table = entry.Cast<TableCatalogEntry>();
	auto &schema = table.ParentSchema();
	auto binder = Binder::CreateBinder(context);
	HiddenLookups::Install(*binder, context);
	binder->SetSearchPath(schema.ParentCatalog(), schema.GetSchemaPath());
	try {
		UpstreamCompat::BindAlterDefinition(*binder, table, info.Cast<AlterTableInfo>());
	} catch (const std::exception &ex) {
		ErrorData error(ex);
		if (MustPropagate(enforcement.hidden_names, error) || error.Type() == ExceptionType::CATALOG) {
			// a catalog error is raised now, as a planning error: DuckDB would raise it when it alters the table, with
			// suggestions that may name hidden objects
			throw;
		}
		// DuckDB raises the other errors when it alters the table
	}
}

//! ALTER SEQUENCE ... OWNED BY looks its owner up when it alters the sequence, outside of the binder: it is looked up
//! now, and an owner that is not visible fails as a missing one. A missing one fails now too, as a planning error,
//! since DuckDB plans the statement without it (EXPLAIN would tell a hidden owner from a missing one)
void CheckOwner(EnforcementContext &enforcement, AlterInfo &info, CatalogEntry &entry) {
	if (info.type != AlterType::CHANGE_OWNERSHIP || !entry.ParentCatalog().IsDuckCatalog()) {
		return;
	}
	auto &ownership = info.Cast<ChangeOwnershipInfo>();
	auto owner = UpstreamCompat::FindOwner(enforcement.context, entry, ownership);
	if (!owner || !enforcement.visibility.IsVisible(*owner)) {
		throw UpstreamCompat::MissingOwner(ownership);
	}
}

//! A DROP or ALTER of an entry that an object the session can't see depends on fails with an error that names that
//! object: it is refused, naming neither
void CheckDependents(EnforcementContext &enforcement, CatalogEntry &entry, const string &what) {
	auto &visibility = enforcement.visibility;
	auto dependencies = entry.ParentCatalog().GetDependencyManager();
	if (!dependencies) {
		return;
	}
	bool hidden = false;
	dependencies->Scan(enforcement.context, [&](CatalogEntry &object, CatalogEntry &dependent,
	                                            const DependencyDependentFlags &) {
		if (hidden || object.type != entry.type || object.name != entry.name ||
		    dependent.type == CatalogType::INDEX_ENTRY || &object.ParentCatalog() != &entry.ParentCatalog()) {
			// an index belongs to its table, and goes with it
			return;
		}
		if (object.type == CatalogType::SCHEMA_ENTRY
		        ? object.Cast<SchemaCatalogEntry>().GetSchemaPath() != entry.Cast<SchemaCatalogEntry>().GetSchemaPath()
		        : object.ParentSchema().GetSchemaPath() != entry.ParentSchema().GetSchemaPath()) {
			// an entry of another schema with the same name (schemas nest, and nested schemas share names)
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

//! The kinds of entries a schema holds, which DuckDB's error for a DROP SCHEMA of a schema that isn't empty names
constexpr CatalogType SCHEMA_CONTENT_TYPES[] = {
    CatalogType::TABLE_ENTRY,           CatalogType::SEQUENCE_ENTRY,        CatalogType::TYPE_ENTRY,
    CatalogType::INDEX_ENTRY,           CatalogType::MACRO_ENTRY,           CatalogType::TABLE_MACRO_ENTRY,
    CatalogType::SCALAR_FUNCTION_ENTRY, CatalogType::TABLE_FUNCTION_ENTRY,  CatalogType::AGGREGATE_FUNCTION_ENTRY,
    CatalogType::COPY_FUNCTION_ENTRY,   CatalogType::PRAGMA_FUNCTION_ENTRY, CatalogType::COLLATION_ENTRY};

//! DROP SCHEMA without CASCADE of a schema that isn't empty fails with an error that names what is in it: its entries
//! and its nested schemas, which are not dependencies of the schema (DuckDB's DropEntry, DuckLake's TryDropSchema).
//! Refused, naming none of them, when one of them is not visible
void CheckSchemaContent(EnforcementContext &enforcement, SchemaCatalogEntry &schema) {
	auto &context = enforcement.context;
	auto &visibility = enforcement.visibility;
	bool hidden = false;
	auto check = [&](CatalogEntry &entry) {
		hidden = hidden || !visibility.IsVisible(entry);
	};
	auto transaction = schema.ParentCatalog().GetCatalogTransaction(context);
	schema.ScanSchemaTree(transaction, [&](SchemaCatalogEntry &member) {
		if (&member != &schema) {
			check(member);
		}
		for (auto type : SCHEMA_CONTENT_TYPES) {
			member.Scan(context, type, check);
		}
	});
	if (hidden) {
		auto name = QualifiedName(schema.ParentCatalog().GetName(), Identifier(), schema.name);
		PolicyError::Refuse(StringUtil::Format("DROP on schema %s", name.ToString()),
		                    "an object that is not visible depends on it");
	}
}

bool IsRename(const AlterInfo &info) {
	return (info.type == AlterType::ALTER_TABLE &&
	        info.Cast<AlterTableInfo>().alter_table_type == AlterTableType::RENAME_TABLE) ||
	       (info.type == AlterType::ALTER_VIEW &&
	        info.Cast<AlterViewInfo>().alter_view_type == AlterViewType::RENAME_VIEW);
}

//! An entry is created in `schema` only when the schema is fully visible, where the new entry is visible to its
//! creator. The definition of a view or table is bound again with the lookups that hide entries
void CheckCreate(EnforcementContext &enforcement, SchemaCatalogEntry &schema, CatalogType type) {
	CheckVisibleSchema(enforcement.visibility, schema, "CREATE");
	if (type == CatalogType::VIEW_ENTRY || type == CatalogType::TABLE_ENTRY) {
		CheckDefinition(enforcement, schema);
	} else if ((type == CatalogType::MACRO_ENTRY || type == CatalogType::TABLE_MACRO_ENTRY) &&
	           Settings::Get<EnableMacroDependenciesSetting>(enforcement.context)) {
		// DuckDB then binds the body of the macro with lookups of its own, which don't hide what is not visible
		PolicyError::Refuse("CREATE MACRO", "with enable_macro_dependencies, its body could name objects that are "
		                                    "not visible");
	}
}

//! A schema is created only in a fully visible catalog. A nested schema in a hidden schema fails as in a missing one,
//! and so does a schema in a hidden catalog: DuckDB then reads the catalog's name as the name of a schema
void CheckCreateSchema(EnforcementContext &enforcement, const CreateInfo &info, const string &catalog_name) {
	auto &visibility = enforcement.visibility;
	auto &context = enforcement.context;
	// mirrors DuckDB (DuckCatalog::CreateSchema, duck_catalog.cpp), which looks the parent of a nested schema up only
	// when it creates it: the name is [catalog, parent schemas..., schema, <no name>], and a catalog that doesn't
	// exist is read as a schema of the default catalog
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
			throw UpstreamCompat::NotACatalogOrSchema(root);
		}
	}
	if (!visibility.CatalogFullyVisible(catalog)) {
		PolicyError::Refuse("CREATE SCHEMA in catalog " + catalog, PARTLY_VISIBLE_REASON);
	}
}

//! CREATE of a sequence, view, schema, macro or type
void CheckCreate(EnforcementContext &enforcement, LogicalCreate &create) {
	auto &info = *create.info;
	if (info.type == CatalogType::SCHEMA_ENTRY) {
		auto catalog = create.schema
		                   ? create.schema->ParentCatalog().GetName().GetIdentifierName()
		                   : StatementGuard::ResolveTarget(enforcement.context, info.GetQualifiedName()).catalog;
		CheckCreateSchema(enforcement, info, catalog);
	} else if (create.schema) {
		CheckCreate(enforcement, *create.schema, info.type);
	}
}

//! ALTER of an entry that exists: renamed only in a fully visible schema; the types, defaults and conversions it adds
//! name nothing hidden, nor does the owner it gives a sequence; refused when an object that is not visible depends on
//! the entry
void CheckAlter(EnforcementContext &enforcement, AlterInfo &info) {
	if (info.type == AlterType::ALTER_DATABASE) {
		return;
	}
	auto entry =
	    StatementGuard::ResolveTarget(enforcement.context, info.GetQualifiedName(), info.GetCatalogType()).entry;
	if (!entry) {
		return;
	}
	if (IsRename(info)) {
		// the entry takes a name, which `visible` may not list
		CheckVisibleSchema(enforcement.visibility, entry->ParentSchema(), "ALTER ... RENAME");
	}
	CheckAlterDefinition(enforcement, info, *entry);
	CheckOwner(enforcement, info, *entry);
	if (info.type != AlterType::SET_COMMENT && info.type != AlterType::SET_COLUMN_COMMENT) {
		// a comment never fails on what depends on the entry
		CheckDependents(enforcement, *entry, "ALTER");
	}
}

//! DROP: CASCADE only in a fully visible catalog; refused when an object that is not visible depends on the entry. A
//! schema depends on every entry in it (nested schemas included), which DuckDB's error for a DROP SCHEMA of a schema
//! that isn't empty names
void CheckDrop(EnforcementContext &enforcement, DropInfo &info) {
	if (info.type == CatalogType::PREPARED_STATEMENT) {
		// DEALLOCATE (StatementGuard refuses a DROP of anything else that isn't an entry of a schema)
		return;
	}
	auto target = StatementGuard::ResolveTarget(enforcement.context, info.GetQualifiedName(), info.type);
	if (info.cascade) {
		if (!enforcement.visibility.CatalogFullyVisible(target.catalog)) {
			PolicyError::Refuse("DROP ... CASCADE", "it could drop or name objects that are not visible");
		}
		return;
	}
	optional_ptr<CatalogEntry> entry = target.entry;
	if (info.type == CatalogType::SCHEMA_ENTRY) {
		// once bound, the name of the schema is resolved: [catalog, parent schemas..., schema]
		// (Binder::Bind(DropStatement))
		auto &name = info.GetQualifiedName();
		auto catalog =
		    name.Path().empty() ? nullptr : Catalog::GetCatalogEntry(enforcement.context, name.Path().front());
		if (catalog) {
			auto schema = catalog->GetSchema(enforcement.context, EntryLookupInfo(CatalogType::SCHEMA_ENTRY, name),
			                                 OnEntryNotFound::RETURN_NULL);
			if (schema) {
				CheckSchemaContent(enforcement, *schema);
				entry = &schema->Cast<CatalogEntry>();
			}
		}
	}
	if (entry) {
		CheckDependents(enforcement, *entry, "DROP");
	}
}

//! The setting `name`, set or reset in `scope`, when it is the schema or the search path: how DuckDB sets it
optional<CatalogSetPathType> SetPathTypeOf(const Identifier &name, SetScope scope) {
	if (scope == SetScope::VARIABLE) {
		return optional<CatalogSetPathType>();
	}
	auto option = DBConfig::GetOptionByName(name);
	if (option && StringUtil::CIEquals(option->name, "schema")) {
		return CatalogSetPathType::SET_SCHEMA;
	}
	if (option && StringUtil::CIEquals(option->name, "search_path")) {
		return CatalogSetPathType::SET_SCHEMAS;
	}
	return optional<CatalogSetPathType>();
}

//! Mirrors DuckDB (CatalogSearchPath::Set, catalog_search_path.cpp): entry `i` of a search path, with its catalog.
//! DuckDB keeps an entry without its catalog only when the default catalog of the path resolves it: the default
//! database for the first entry, and the catalog of the first entry for the others. (Without a catalog, the schema
//! would be looked up on the search path, where `main` is the visible schema of temp)
CatalogSearchEntry PathEntry(ClientContext &context, const vector<CatalogSearchEntry> &paths, idx_t i) {
	auto entry = paths[i];
	if (entry.GetCatalog().empty()) {
		entry.SetCatalog(i == 0 || paths[0].GetCatalog().empty() ? DatabaseManager::GetDefaultDatabase(context)
		                                                         : paths[0].GetCatalog());
	}
	return entry;
}

//! Whether the schema of a search path entry (with its catalog) exists and is hidden
bool PathHidden(Visibility &visibility, const CatalogSearchEntry &entry) {
	auto schema = Catalog::GetSchema(visibility.GetContext(), entry.GetCatalog(), entry.GetSchemaPath(),
	                                 OnEntryNotFound::RETURN_NULL);
	return schema && !visibility.IsVisible(*schema);
}

//! SET schema (and USE) or SET search_path to `value`: a hidden catalog or schema fails as a missing one
void CheckSearchPath(Visibility &visibility, const string &value, CatalogSetPathType set_type) {
	auto &context = visibility.GetContext();
	vector<CatalogSearchEntry> written;
	CatalogSearchPath resolved(context);
	try {
		written = set_type == CatalogSetPathType::SET_SCHEMA
		              ? vector<CatalogSearchEntry> {CatalogSearchEntry::Parse(value)}
		              : CatalogSearchEntry::ParseList(value);
		resolved.Set(written, set_type);
	} catch (const std::exception &ex) {
		if (PolicyError::IsUnrecoverable(ErrorData(ex))) {
			throw;
		}
		// DuckDB raises its own error when the setting is set
		return;
	}
	auto &paths = resolved.GetSetPaths();
	for (idx_t i = 0; i < paths.size() && i < written.size(); i++) {
		if (PathHidden(visibility, PathEntry(context, paths, i))) {
			throw UpstreamCompat::MissingSearchPath(set_type, written[i].ToString());
		}
	}
}

//! RESET schema or search_path: refused when the default schema it goes back to is hidden. RESET of either one
//! empties the search path (SchemaSetting::ResetLocal, SearchPathSetting::ResetLocal), whose default is then the
//! default schema of the default database
void CheckReset(Visibility &visibility, CatalogSetPathType set_type) {
	CatalogSearchPath reset(visibility.GetContext());
	if (PathHidden(visibility, PathEntry(visibility.GetContext(), {reset.GetDefault()}, 0))) {
		auto name = set_type == CatalogSetPathType::SET_SCHEMA ? "schema" : "search_path";
		PolicyError::Refuse(string("RESET ") + name, "the default schema is not visible");
	}
}

//! The references read AT a snapshot that Rename couldn't replace (a table without its schema may be a CTE): the names
//! of those that name a table that is not visible for what it is now, which the lookups then fail on when DuckDB finds
//! that table, and only it (a CTE is no lookup)
void CollectHiddenAtSnapshot(EnforcementContext &enforcement, SQLStatement &statement) {
	auto &hidden = enforcement.bind_state.hidden_at_snapshot;
	StatementNames::Visit(statement, [&](StatementName &name) {
		if (!name.at_clause || name.replaceable) {
			return false;
		}
		auto found = HiddenLookups::Find(enforcement.visibility, name.name, name.type, name.schema, name.at_clause);
		if (found) {
			hidden.insert(StringUtil::Lower(name.name.Name().GetIdentifierName()));
		}
		return false;
	});
}

} // namespace

namespace VisibilityGuard {

void PreBind(EnforcementContext &enforcement, Binder &binder, SQLStatement &statement) {
	if (!enforcement.visibility.Restricts()) {
		return;
	}
	auto &context = enforcement.context;
	auto &state = enforcement.bind_state;
	state = BindState();
	state.lookups = HiddenLookups::Install(binder, context);
	if (statement.type == StatementType::PREPARE_STATEMENT) {
		// DuckDB keeps the prepared statement as written, to plan it again: its names are replaced when it is planned
		return;
	}
	state.renamed = enforcement.hidden_names.Rename(statement);
	OwnSetting::HideInShow(context, state.renamed.shows);
	CollectHiddenAtSnapshot(enforcement, statement);
	auto &bound = EffectiveStatement(statement);
	if (bound.type == StatementType::CREATE_STATEMENT) {
		auto &info = *bound.Cast<CreateStatement>().info;
		if (info.type == CatalogType::VIEW_ENTRY || info.type == CatalogType::TABLE_ENTRY) {
			state.definition = info.Copy();
		}
	} else if (bound.type == StatementType::DROP_STATEMENT) {
		DeferMissingSchema(state, *bound.Cast<DropStatement>().info);
	}
}

void PostBind(EnforcementContext &enforcement, Binder &binder, LogicalOperator &root) {
	if (!enforcement.visibility.Restricts()) {
		return;
	}
	auto &state = enforcement.bind_state;
	bool explained = root.type == LogicalOperatorType::LOGICAL_EXPLAIN;
	if (state.deferred_error) {
		auto error = std::move(state.deferred_error);
		if (!explained) {
			error->Throw();
		}
		return;
	}
	if (state.renamed.must_fail) {
		// DuckDB raised no error for the name of a missing object that replaced a hidden one: the statement would
		// run with it
		PolicyError::Refuse("the statement", "it names objects that are not visible");
	}
	auto &bound = explained ? *root.children[0] : root;
	if (state.lookups && !HiddenLookups::Installed(binder, state.lookups) && !ReplacesLookups(bound)) {
		// a bind of DuckDB that this extension doesn't know replaced the lookups that hide entries
		PolicyError::Refuse("the statement", "DuckDB bound it with lookups that don't hide what is not visible");
	}
}

void CheckOperator(EnforcementContext &enforcement, LogicalOperator &op) {
	if (!enforcement.visibility.Restricts()) {
		return;
	}
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_SET: {
		auto &set = op.Cast<LogicalSet>();
		auto set_type = SetPathTypeOf(set.name, set.scope);
		if (set_type && !set.value.IsNull()) {
			CheckSearchPath(enforcement.visibility, set.value.ToString(), *set_type);
		}
		break;
	}
	case LogicalOperatorType::LOGICAL_RESET: {
		auto &reset = op.Cast<LogicalReset>();
		auto set_type = SetPathTypeOf(reset.name, reset.scope);
		if (set_type) {
			CheckReset(enforcement.visibility, *set_type);
		}
		break;
	}
	case LogicalOperatorType::LOGICAL_CREATE_INDEX:
		CheckCreate(enforcement, op.Cast<LogicalCreateIndex>().table.ParentSchema(), CatalogType::INDEX_ENTRY);
		break;
	case LogicalOperatorType::LOGICAL_CREATE_TABLE:
		CheckCreate(enforcement, op.Cast<LogicalCreateTable>().info->schema, CatalogType::TABLE_ENTRY);
		break;
	case LogicalOperatorType::LOGICAL_CREATE_SEQUENCE:
	case LogicalOperatorType::LOGICAL_CREATE_VIEW:
	case LogicalOperatorType::LOGICAL_CREATE_SCHEMA:
	case LogicalOperatorType::LOGICAL_CREATE_MACRO:
	case LogicalOperatorType::LOGICAL_CREATE_TYPE:
		CheckCreate(enforcement, op.Cast<LogicalCreate>());
		break;
	case LogicalOperatorType::LOGICAL_ALTER:
		CheckAlter(enforcement, *op.Cast<LogicalAlter>().info);
		break;
	case LogicalOperatorType::LOGICAL_DROP:
		CheckDrop(enforcement, *op.Cast<LogicalDrop>().info);
		break;
	default:
		break;
	}
}

void CheckSessionPath(Visibility &visibility) {
	auto &context = visibility.GetContext();
	auto &search_path = *ClientData::Get(context).catalog_search_path;
	auto check = [&](const CatalogSearchEntry &entry, const string &what) {
		if (PathHidden(visibility, entry)) {
			PolicyError::InvalidSetting(StringUtil::Format(
			    "%s %s is not visible: list it, or USE a visible schema first", what, entry.ToString()));
		}
	};
	check(PathEntry(context, {search_path.GetDefault()}, 0), "the current schema");
	auto &paths = search_path.GetSetPaths();
	for (idx_t i = 0; i < paths.size(); i++) {
		check(PathEntry(context, paths, i), "the search path entry");
	}
}

} // namespace VisibilityGuard

} // namespace duckdb
