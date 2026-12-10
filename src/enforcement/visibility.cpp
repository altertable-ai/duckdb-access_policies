#include "visibility.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry_retriever.hpp"
#include "duckdb/common/exception/catalog_exception.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/planner/binder.hpp"
#include "ducklake_metadata.hpp"
#include "enforcement_context.hpp"
#include "policy_errors.hpp"
#include "session_state.hpp"

namespace duckdb {

//===--------------------------------------------------------------------===//
// Visibility
//===--------------------------------------------------------------------===//
Visibility::Visibility(ClientContext &context_p, shared_ptr<const VisibleObjects> listed)
    : context(context_p), visible(std::move(listed)) {
}

bool Visibility::CatalogVisible(const string &catalog) {
	ReadTags(catalog);
	return visible->CatalogListed(catalog);
}

bool Visibility::SchemaVisible(const string &catalog, const string &schema) {
	ReadTags(catalog);
	return visible->SchemaListed(catalog, schema);
}

bool Visibility::EntryVisible(const string &catalog, const string &schema, const string &name) {
	ReadTags(catalog);
	return visible->EntryListed(catalog, schema, name);
}

bool Visibility::CatalogFullyVisible(const string &catalog) const {
	return visible->CatalogFullyListed(catalog);
}

bool Visibility::SchemaFullyVisible(const string &catalog, const string &schema) const {
	return visible->SchemaFullyListed(catalog, schema);
}

bool Visibility::IsVisible(CatalogEntry &entry) {
	auto catalog = entry.ParentCatalog().GetName().GetIdentifierName();
	auto &schema = entry.type == CatalogType::SCHEMA_ENTRY ? entry.Cast<SchemaCatalogEntry>() : entry.ParentSchema();
	if (schema.GetParentSchema()) {
		// `visible` names schemas with one part
		return CatalogFullyVisible(catalog);
	}
	auto schema_name = schema.name.GetIdentifierName();
	if (entry.type == CatalogType::SCHEMA_ENTRY) {
		return SchemaVisible(catalog, schema_name);
	}
	return EntryVisible(catalog, schema_name, entry.name.GetIdentifierName());
}

bool Visibility::CatalogHidden(ClientContext &context_p, const Identifier &catalog) {
	return Catalog::GetCatalogEntry(context_p, catalog) && !CatalogVisible(catalog.GetIdentifierName());
}

shared_ptr<const VisibleObjects> Visibility::Freeze() {
	for (auto &database : DatabaseManager::Get(context).GetDatabases(context)) {
		if (!database->IsSystem()) {
			ReadTags(database->GetName().GetIdentifierName());
		}
	}
	return visible;
}

void Visibility::ReadTags(const string &catalog) {
	if (visible->tags.empty() || !read_catalogs.insert(QualifiedObjectName::Key({catalog})).second) {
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
		if (PolicyError::IsUnrecoverable(ErrorData(ex))) {
			throw;
		}
		// when the tags can't be read, nothing is visible by its tags: failing instead would tell the entry apart
		// from a missing one
		return;
	}
	auto catalog = database.GetName().GetIdentifierName();
	shared_ptr<VisibleObjects> tagged;
	for (auto &entry : entries) {
		for (auto &selector : visible->tags) {
			if (!selector.Matches(entry.tags)) {
				continue;
			}
			if (!tagged) {
				tagged = make_shared_ptr<VisibleObjects>(*visible);
			}
			// as if listed: its schema and catalog are visible, not the rest of their content
			tagged->Add({catalog, entry.schema, entry.name});
			break;
		}
	}
	if (tagged) {
		visible = std::move(tagged);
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

//! The schema at a path of its catalog and its (possibly nested) schema names, as DuckDB looks up an entry's schema
optional_ptr<SchemaCatalogEntry> LookupSchema(ClientContext &context, const QualifiedName &path) {
	auto catalog = Catalog::GetCatalogEntry(context, path.Path().front());
	if (!catalog) {
		return nullptr;
	}
	return catalog->GetSchema(context, EntryLookupInfo(CatalogType::SCHEMA_ENTRY, path), OnEntryNotFound::RETURN_NULL);
}

bool SameName(const Identifier &left, const Identifier &right) {
	return StringUtil::CIEquals(left.GetIdentifierName(), right.GetIdentifierName());
}

//! How a name as written maps onto the name it resolved to ([catalog, schemas..., entry])
struct WrittenParts {
	//! The written part that names the catalog, and the one that names the (innermost) schema
	optional_idx catalog;
	optional_idx schema;

	WrittenParts(const QualifiedName &written, const QualifiedName &resolved) {
		auto &path = written.Path();
		auto &full = resolved.Path();
		if (path.size() >= 3) {
			catalog = 0;
			schema = path.size() - 2;
		} else if (path.size() == 2 && full.size() >= 3) {
			// "x.t": x is the schema, or else the catalog (whose default schema holds t)
			if (SameName(path[0], full[full.size() - 2])) {
				schema = 0;
			} else if (SameName(path[0], full[0])) {
				catalog = 0;
			}
		}
	}

	HiddenName Hidden(HiddenPart part) const {
		auto component = part == HiddenPart::CATALOG ? catalog : schema;
		return {part, component, catalog.IsValid()};
	}
};

//! The hidden part of a name whose schema `schema` is not visible: its catalog, or the schema itself
HiddenName HiddenSchemaOf(ClientContext &context, Visibility &visibility, SchemaCatalogEntry &schema,
                          const WrittenParts &written) {
	auto catalog = schema.ParentCatalog().GetName();
	return written.Hidden(visibility.CatalogHidden(context, catalog) ? HiddenPart::CATALOG : HiddenPart::SCHEMA);
}

} // namespace

namespace VisibilityLookups {

optional<HiddenName> FindHiddenSchema(ClientContext &context, Visibility &visibility, const QualifiedName &written) {
	if (written.Path().empty()) {
		return optional<HiddenName>();
	}
	if (written.Path().size() == 1 && Catalog::GetCatalogEntry(context, written.Name())) {
		// a name of one part names a catalog, if there is one (Binder::BindSchemaOrCatalog)
		if (visibility.CatalogVisible(written.Name().GetIdentifierName())) {
			return optional<HiddenName>();
		}
		return HiddenName {HiddenPart::CATALOG, 0, true};
	}
	CatalogEntryRetriever retriever(context);
	auto name = Binder::ResolveCatalog(retriever, written);
	bool names_catalog = name.Path().size() == written.Path().size();
	auto &catalog = name.Path().front();
	if (!Catalog::GetCatalogEntry(context, catalog)) {
		return optional<HiddenName>();
	}
	if (!visibility.CatalogVisible(catalog.GetIdentifierName())) {
		return HiddenName {HiddenPart::CATALOG, names_catalog ? optional_idx(0) : optional_idx(), names_catalog};
	}
	auto schema = LookupSchema(context, name);
	if (schema && !visibility.IsVisible(*schema)) {
		return HiddenName {HiddenPart::SCHEMA, written.Path().size() - 1, names_catalog};
	}
	return optional<HiddenName>();
}

optional<HiddenName> FindHiddenEntry(ClientContext &context, Visibility &visibility, const QualifiedName &written,
                                     CatalogType type, optional_ptr<const QualifiedName> schema) {
	if (written.Path().empty()) {
		return optional<HiddenName>();
	}
	CatalogEntryRetriever retriever(context);
	auto lookup_name = schema && written.Path().size() == 1 ? schema->WithName(written.Name()) : written;
	auto name = Binder::BindTableName(retriever, lookup_name);
	WrittenParts parts(written, name);
	auto lookup = [&](CatalogType lookup_type) {
		return Catalog::GetEntry(context, EntryLookupInfo(lookup_type, name), OnEntryNotFound::RETURN_NULL);
	};
	auto entry = lookup(LookupType(type));
	// the functions of a schema share their names: a call finds a function of another kind (and fails on its kind),
	// and DROP MACRO drops table macros too
	for (idx_t i = 0; !entry && IsFunction(type) && i < sizeof(FUNCTION_TYPES) / sizeof(FUNCTION_TYPES[0]); i++) {
		entry = lookup(FUNCTION_TYPES[i]);
	}
	if (entry) {
		auto &entry_schema = entry->ParentSchema();
		if (!visibility.IsVisible(entry_schema)) {
			return HiddenSchemaOf(context, visibility, entry_schema, parts);
		}
		if (!visibility.IsVisible(*entry)) {
			return HiddenName {HiddenPart::ENTRY, written.Path().size() - 1, parts.catalog.IsValid()};
		}
		return optional<HiddenName>();
	}
	// a missing entry: its schema or catalog may be hidden
	auto qualification = name.Parent();
	if (qualification.Path().empty()) {
		return optional<HiddenName>();
	}
	auto entry_schema = LookupSchema(context, qualification);
	if (entry_schema) {
		if (visibility.IsVisible(*entry_schema)) {
			return optional<HiddenName>();
		}
		return HiddenSchemaOf(context, visibility, *entry_schema, parts);
	}
	if (!name.Catalog().empty() && visibility.CatalogHidden(context, name.Catalog())) {
		return parts.Hidden(HiddenPart::CATALOG);
	}
	if (written.Path().size() >= 2) {
		// a qualification that is no catalog was taken for one (s.t): it may name a hidden schema
		return FindHiddenSchema(context, visibility, written.Parent());
	}
	return optional<HiddenName>();
}

optional<HiddenName> FindHidden(ClientContext &context, Visibility &visibility, const QualifiedName &written,
                                CatalogType type, optional_ptr<const QualifiedName> schema) {
	if (type == CatalogType::SCHEMA_ENTRY) {
		return FindHiddenSchema(context, visibility, written);
	}
	return FindHiddenEntry(context, visibility, written, type, schema);
}

CatalogException HiddenEntryError(CatalogType type, const string &name) {
	// DuckDB's error for a missing entry, marked, so that the rebind can raise the error of the name as written
	ErrorData missing(CatalogException::MissingEntry(type, Identifier(name), string(), QueryErrorContext()));
	auto extra_info = missing.ExtraInfo();
	extra_info["error_subtype"] = HIDDEN_ENTRY_SUBTYPE;
	return CatalogException(extra_info, missing.RawMessage());
}

bool IsHiddenEntryError(const ErrorData &error) {
	auto &extra_info = error.ExtraInfo();
	auto subtype = extra_info.find("error_subtype");
	return subtype != extra_info.end() && subtype->second == HIDDEN_ENTRY_SUBTYPE;
}

void Install(Binder &binder, ClientContext &context) {
	binder.SetCatalogLookupCallback([&context](CatalogEntry &entry) {
		if (!CurrentVisibility(context).IsVisible(entry)) {
			throw HiddenEntryError(LookupType(entry.type), entry.name.GetIdentifierName());
		}
	});
}

} // namespace VisibilityLookups

} // namespace duckdb
