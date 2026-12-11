#include "visible_ddl.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/dependency_manager.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/parser/parsed_data/drop_info.hpp"
#include "duckdb/planner/binder.hpp"
#include "enforcement_context.hpp"
#include "hidden_lookups.hpp"
#include "policy_errors.hpp"
#include "upstream_compat.hpp"

namespace duckdb {

namespace {

constexpr const char *PARTLY_VISIBLE_REASON = "only some of its objects are visible, so the new object would not be";
constexpr const char *HIDDEN_DEPENDENT_REASON = "an object that is not visible depends on it";

//! An entry is created or renamed only in a fully visible schema
void CheckVisibleSchema(Visibility &visibility, SchemaCatalogEntry &schema, const string &what) {
	auto catalog = schema.ParentCatalog().GetName().GetIdentifierName();
	auto schema_name = schema.name.GetIdentifierName();
	if (!visibility.IsVisible(schema)) {
		// the bind replaced a hidden schema named by the statement, and the current schema is visible: nothing can
		// get here, and it is refused if it does
		PolicyError::Refuse(what, "the schema is not visible");
	}
	if (!visibility.SchemaFullyVisible(catalog, schema_name)) {
		PolicyError::Refuse(StringUtil::Format("%s in schema %s.%s", what, catalog, schema_name),
		                    PARTLY_VISIBLE_REASON);
	}
}

//! The target of ALTER or DROP that is not visible fails as a missing one before the statement is bound
//! (HiddenNames::Rename): nothing can get here with one, and the statement is refused if it does
void CheckVisibleTarget(Visibility &visibility, CatalogEntry &entry, const string &what) {
	bool schema_visible = entry.type == CatalogType::SCHEMA_ENTRY || visibility.IsVisible(entry.ParentSchema());
	if (!schema_visible || !visibility.IsVisible(entry)) {
		PolicyError::Refuse(what, "its target is not visible");
	}
}

//! ALTER TABLE binds the defaults and conversions it adds when it alters the table, with lookups of its own. They are
//! bound now with the lookups that hide entries, and their error is raised for DuckDB's when it is a catalog error
//! (DuckDB adds suggestions, which may name hidden objects) or names a name that replaced a hidden one. DuckDB raises
//! the other errors itself
void CheckAlterDefinition(EnforcementContext &enforcement, AlterInfo &info, CatalogEntry &entry) {
	if (info.type != AlterType::ALTER_TABLE || entry.type != CatalogType::TABLE_ENTRY) {
		return;
	}
	auto &context = enforcement.context;
	auto binder = Binder::CreateBinder(context);
	VisibilityGuard::HideEntries(*binder, context);
	auto error = PolicyError::Catch([&]() {
		UpstreamCompat::BindAlterDefinition(*binder, entry.Cast<TableCatalogEntry>(), info.Cast<AlterTableInfo>());
	});
	if (error.HasError() && (error.Type() == ExceptionType::CATALOG || enforcement.hidden_names.NamesRenamed(error))) {
		enforcement.bind_state.Defer(std::move(error));
	}
}

//! ALTER SEQUENCE ... OWNED BY looks its owner up when it alters the sequence, outside of the binder: it is looked up
//! now, and an owner that is not visible fails as a missing one
void CheckOwner(EnforcementContext &enforcement, AlterInfo &info, CatalogEntry &entry) {
	if (info.type != AlterType::CHANGE_OWNERSHIP || !entry.ParentCatalog().IsDuckCatalog()) {
		return;
	}
	auto &ownership = info.Cast<ChangeOwnershipInfo>();
	auto owner = UpstreamCompat::FindOwner(enforcement.context, entry, ownership);
	if (!owner || !enforcement.visibility.IsVisible(*owner)) {
		enforcement.bind_state.Defer(ErrorData(UpstreamCompat::MissingOwner(ownership)));
	}
}

//! The name of an entry, or of a schema, with its catalog
QualifiedName NameOf(CatalogEntry &entry) {
	return entry.type == CatalogType::SCHEMA_ENTRY
	           ? QualifiedName(entry.ParentCatalog().GetName(), Identifier(), entry.name)
	           : QualifiedName(entry.ParentCatalog().GetName(), entry.ParentSchema().name, entry.name);
}

//! The path of the schema that an entry is, or is in
vector<Identifier> SchemaPathOf(CatalogEntry &entry) {
	return entry.type == CatalogType::SCHEMA_ENTRY ? entry.Cast<SchemaCatalogEntry>().GetSchemaPath()
	                                               : entry.ParentSchema().GetSchemaPath();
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
	dependencies->Scan(
	    enforcement.context, [&](CatalogEntry &object, CatalogEntry &dependent, const DependencyDependentFlags &) {
		    if (hidden || object.type != entry.type || object.name != entry.name ||
		        dependent.type == CatalogType::INDEX_ENTRY || &object.ParentCatalog() != &entry.ParentCatalog()) {
			    // an index belongs to its table, and goes with it
			    return;
		    }
		    if (SchemaPathOf(object) != SchemaPathOf(entry)) {
			    // an entry of another schema with the same name (schemas nest, and nested schemas
			    // share names)
			    return;
		    }
		    hidden = !visibility.IsVisible(dependent);
	    });
	if (hidden) {
		PolicyError::Refuse(StringUtil::Format("%s on %s %s", what, StringUtil::Lower(CatalogTypeToString(entry.type)),
		                                       NameOf(entry).ToString()),
		                    HIDDEN_DEPENDENT_REASON);
	}
}

//! Mirrors DuckDB (DuckSchemaEntry::GetCatalogSet, duck_schema_entry.cpp): the kinds of entries a schema holds, one
//! or more for each of its sets, which the error of a DROP SCHEMA of a schema that isn't empty names
constexpr CatalogType SCHEMA_CONTENT_TYPES[] = {CatalogType::TABLE_ENTRY,
                                                CatalogType::SEQUENCE_ENTRY,
                                                CatalogType::TYPE_ENTRY,
                                                CatalogType::INDEX_ENTRY,
                                                CatalogType::MACRO_ENTRY,
                                                CatalogType::TABLE_MACRO_ENTRY,
                                                CatalogType::SCALAR_FUNCTION_ENTRY,
                                                CatalogType::TABLE_FUNCTION_ENTRY,
                                                CatalogType::AGGREGATE_FUNCTION_ENTRY,
                                                CatalogType::COPY_FUNCTION_ENTRY,
                                                CatalogType::PRAGMA_FUNCTION_ENTRY,
                                                CatalogType::COLLATION_ENTRY,
                                                CatalogType::COORDINATE_SYSTEM_ENTRY};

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
		PolicyError::Refuse(StringUtil::Format("DROP on schema %s", NameOf(schema).ToString()),
		                    HIDDEN_DEPENDENT_REASON);
	}
}

bool IsRename(const AlterInfo &info) {
	return (info.type == AlterType::ALTER_TABLE &&
	        info.Cast<AlterTableInfo>().alter_table_type == AlterTableType::RENAME_TABLE) ||
	       (info.type == AlterType::ALTER_VIEW &&
	        info.Cast<AlterViewInfo>().alter_view_type == AlterViewType::RENAME_VIEW);
}

} // namespace

namespace VisibleDDL {

void CheckCreate(EnforcementContext &enforcement, SchemaCatalogEntry &schema, CatalogType type) {
	if (!enforcement.visibility.Restricts()) {
		return;
	}
	CheckVisibleSchema(enforcement.visibility, schema, "CREATE");
	if ((type == CatalogType::MACRO_ENTRY || type == CatalogType::TABLE_MACRO_ENTRY) &&
	    Settings::Get<EnableMacroDependenciesSetting>(enforcement.context)) {
		// DuckDB then binds the body of the macro with lookups of its own, which don't hide what is not visible
		PolicyError::Refuse("CREATE MACRO", "with enable_macro_dependencies, its body could name objects that are "
		                                    "not visible");
	}
}

void CheckCreateSchema(EnforcementContext &enforcement, const string &catalog, const vector<Identifier> &path) {
	auto &visibility = enforcement.visibility;
	if (!visibility.Restricts()) {
		return;
	}
	// mirrors DuckDB (DuckCatalog::CreateSchemaInternal, duck_catalog.cpp), which looks the parents of a nested schema
	// up only when it creates it, from the outermost: the first one that is missing fails it, and so does one that
	// is not visible (a missing name replaced it)
	vector<Identifier> parent {Identifier(catalog)};
	for (idx_t i = 0; i + 1 < path.size(); i++) {
		parent.push_back(path[i]);
		auto schema = HiddenLookups::LookupSchema(enforcement.context, parent[0], QualifiedName::FromPath(parent));
		if (schema && visibility.IsVisible(*schema)) {
			continue;
		}
		enforcement.bind_state.Defer(i == 0
		                                 ? ErrorData(UpstreamCompat::NotACatalogOrSchema(path[i]))
		                                 : ErrorData(UpstreamCompat::MissingEntry(CatalogType::SCHEMA_ENTRY, path[i])));
		return;
	}
	if (!visibility.CatalogFullyVisible(catalog)) {
		PolicyError::Refuse("CREATE SCHEMA in catalog " + catalog, PARTLY_VISIBLE_REASON);
	}
}

void CheckAlter(EnforcementContext &enforcement, AlterInfo &info, optional_ptr<CatalogEntry> entry) {
	if (!enforcement.visibility.Restricts() || !entry) {
		return;
	}
	CheckVisibleTarget(enforcement.visibility, *entry, "ALTER");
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

void CheckDrop(EnforcementContext &enforcement, const DropInfo &info, NamedTarget target) {
	if (!enforcement.visibility.Restricts()) {
		return;
	}
	if (info.cascade) {
		if (!enforcement.visibility.CatalogFullyVisible(target.catalog)) {
			PolicyError::Refuse("DROP ... CASCADE", "it could drop or name objects that are not visible");
		}
		return;
	}
	if (!target.entry) {
		return;
	}
	CheckVisibleTarget(enforcement.visibility, *target.entry, "DROP");
	if (target.entry->type == CatalogType::SCHEMA_ENTRY) {
		CheckSchemaContent(enforcement, target.entry->Cast<SchemaCatalogEntry>());
	}
	CheckDependents(enforcement, *target.entry, "DROP");
}

} // namespace VisibleDDL

} // namespace duckdb
