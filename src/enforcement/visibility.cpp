#include "visibility.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "ducklake_metadata.hpp"
#include "policy_errors.hpp"

namespace duckdb {

Visibility::Visibility(ClientContext &context_p, shared_ptr<const VisibleObjects> listed)
    : context(context_p), visible(std::move(listed)) {
}

bool Visibility::CatalogVisible(const string &catalog) {
	if (!visible) {
		return true;
	}
	ReadTags(catalog);
	return visible->CatalogListed(catalog);
}

bool Visibility::SchemaVisible(const string &catalog, const string &schema) {
	if (!visible) {
		return true;
	}
	ReadTags(catalog);
	return visible->SchemaListed(catalog, schema);
}

bool Visibility::EntryVisible(const string &catalog, const string &schema, const string &name) {
	if (!visible) {
		return true;
	}
	ReadTags(catalog);
	return visible->EntryListed(catalog, schema, name);
}

bool Visibility::CatalogFullyVisible(const string &catalog) const {
	return !visible || visible->CatalogFullyListed(catalog);
}

bool Visibility::SchemaFullyVisible(const string &catalog, const string &schema) const {
	return !visible || visible->SchemaFullyListed(catalog, schema);
}

bool Visibility::IsVisible(CatalogEntry &entry) {
	if (!visible) {
		return true;
	}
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

bool Visibility::CatalogHidden(const Identifier &catalog) {
	return visible && Catalog::GetCatalogEntry(context, catalog) && !CatalogVisible(catalog.GetIdentifierName());
}

shared_ptr<const VisibleObjects> Visibility::Freeze() {
	D_ASSERT(visible);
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

} // namespace duckdb
