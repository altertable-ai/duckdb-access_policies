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
    : context(context_p), configured(listed), visible(std::move(listed)) {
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
	// what tags select, and what is listed by name in a catalog that isn't listed whole, depends on the metadata
	bool selects =
	    !visible->tags.empty() || (configured->CatalogListed(catalog) && !configured->CatalogFullyListed(catalog));
	if (!selects || !read_catalogs.insert(QualifiedObjectName::Key({catalog})).second) {
		return;
	}
	auto database = DatabaseManager::Get(context).GetDatabase(context, Identifier(catalog));
	if (database) {
		ReadTags(*database);
	}
}

bool Visibility::VisibleAsLatest(const string &catalog, const string &latest_schema, const string &latest_name,
                                 const vector<MetadataTag> &tags) const {
	if (latest_name.empty()) {
		// dropped since: it is nothing that `visible` can select
		return false;
	}
	if (configured->EntryListed(catalog, latest_schema, latest_name)) {
		return true;
	}
	for (auto &selector : configured->tags) {
		if (selector.Matches(tags)) {
			return true;
		}
	}
	return false;
}

void Visibility::ReadTags(AttachedDatabase &database) {
	if (database.IsSystem() || !DuckLakeMetadata::IsDuckLake(database.GetCatalog())) {
		return;
	}
	auto catalog = database.GetName().GetIdentifierName();
	// what reading the catalog changes, in a copy: a listing frozen before keeps what it had
	shared_ptr<VisibleObjects> changed;
	auto modifiable = [&]() -> VisibleObjects & {
		if (!changed) {
			changed = make_shared_ptr<VisibleObjects>(*visible);
		}
		return *changed;
	};
	vector<DuckLakeEntryTags> entries;
	try {
		entries = DuckLakeMetadata::ReadEntryTags(context, database);
	} catch (std::exception &ex) {
		if (PolicyError::IsUnrecoverable(ErrorData(ex))) {
			throw;
		}
		// when the metadata can't be read, nothing is visible by its tags, nor by a name that may now be another
		// table's: failing instead would tell the entry apart from a missing one
		if (configured->CatalogListed(catalog) && !configured->CatalogFullyListed(catalog)) {
			modifiable().unresolved_catalogs.insert(QualifiedObjectName::Key({catalog}));
			visible = std::move(changed);
		}
		return;
	}
	for (auto &entry : entries) {
		bool tagged = false;
		for (auto &selector : configured->tags) {
			if (selector.Matches(entry.tags)) {
				tagged = true;
				break;
			}
		}
		if (tagged && !entry.latest_name.empty()) {
			// as if listed: its schema and catalog are visible, not the rest of their content
			modifiable().Add({catalog, entry.schema, entry.name});
			continue;
		}
		if (!configured->SchemaFullyListed(catalog, entry.schema) &&
		    configured->EntryListed(catalog, entry.schema, entry.name) &&
		    !VisibleAsLatest(catalog, entry.latest_schema, entry.latest_name, entry.tags)) {
			// the name is listed, but the table the transaction reads by it is another one now: hidden, as policies
			// would apply to it the policies of its latest name
			modifiable().hidden_entries.insert(QualifiedObjectName::Key({catalog, entry.schema, entry.name}));
		}
	}
	if (changed) {
		visible = std::move(changed);
	}
}

optional<bool> Visibility::TableVisibleAt(AttachedDatabase &database, const string &schema, const string &name,
                                          const TableVersion &version) {
	if (!visible) {
		return true;
	}
	auto catalog = database.GetName().GetIdentifierName();
	if (configured->SchemaFullyListed(catalog, schema)) {
		return true;
	}
	vector<DuckLakeTableTags> result;
	try {
		result = DuckLakeMetadata::ReadTags(context, database, {DuckLakeTableRequest {schema, name, version}});
	} catch (std::exception &ex) {
		if (PolicyError::IsUnrecoverable(ErrorData(ex))) {
			throw;
		}
		return false;
	}
	if (result.empty()) {
		return false;
	}
	auto &table = result[0];
	switch (table.status) {
	case DuckLakeTableStatus::FOUND:
		return VisibleAsLatest(catalog, table.latest_schema, table.latest_table, table.table_tags);
	case DuckLakeTableStatus::TABLE_MISSING:
		return optional<bool>();
	default:
		// which table it is can't be told
		return false;
	}
}

} // namespace duckdb
