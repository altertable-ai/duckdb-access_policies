#include "visibility.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "ducklake_metadata.hpp"
#include "policy_errors.hpp"

namespace duckdb {

bool StatementVisible::CatalogListed(const string &catalog) const {
	return listed->CatalogListed(catalog) || tagged.CatalogListed(catalog);
}

bool StatementVisible::SchemaListed(const string &catalog, const string &schema) const {
	return listed->SchemaListed(catalog, schema) || tagged.SchemaListed(catalog, schema);
}

bool StatementVisible::EntryListed(const string &catalog, const string &schema, const string &name) const {
	if (listed->SchemaFullyListed(catalog, schema)) {
		return true;
	}
	if (unresolved_catalogs.count(QualifiedObjectName::Key({catalog}))) {
		return false;
	}
	bool selected = listed->EntryListed(catalog, schema, name) || tagged.EntryListed(catalog, schema, name);
	return selected && !hidden_entries.count(QualifiedObjectName::Key({catalog, schema, name}));
}

Visibility::Visibility(ClientContext &context_p, shared_ptr<const VisibleObjects> listed) : context(context_p) {
	seen.listed = std::move(listed);
}

bool Visibility::CatalogVisible(const string &catalog) {
	if (!Restricts()) {
		return true;
	}
	ReadTags(catalog);
	return seen.CatalogListed(catalog);
}

bool Visibility::SchemaVisible(const string &catalog, const string &schema) {
	if (!Restricts()) {
		return true;
	}
	ReadTags(catalog);
	return seen.SchemaListed(catalog, schema);
}

bool Visibility::EntryVisible(const string &catalog, const string &schema, const string &name) {
	if (!Restricts()) {
		return true;
	}
	ReadTags(catalog);
	return seen.EntryListed(catalog, schema, name);
}

bool Visibility::CatalogFullyVisible(const string &catalog) const {
	return !Restricts() || seen.listed->CatalogFullyListed(catalog);
}

bool Visibility::SchemaFullyVisible(const string &catalog, const string &schema) const {
	return !Restricts() || seen.listed->SchemaFullyListed(catalog, schema);
}

bool Visibility::IsVisible(CatalogEntry &entry) {
	if (!Restricts()) {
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
	return Restricts() && Catalog::GetCatalogEntry(context, catalog) && !CatalogVisible(catalog.GetIdentifierName());
}

shared_ptr<const StatementVisible> Visibility::Freeze() {
	D_ASSERT(Restricts());
	for (auto &database : DatabaseManager::Get(context).GetDatabases(context)) {
		if (!database->IsSystem()) {
			ReadTags(database->GetName().GetIdentifierName());
		}
	}
	if (!frozen) {
		frozen = make_shared_ptr<const StatementVisible>(seen);
	}
	return frozen;
}

void Visibility::ReadTags(const string &catalog) {
	// what tags select, and what is listed by name in a catalog that isn't listed whole, depends on the metadata
	auto &listed = *seen.listed;
	bool selects = !listed.tags.empty() || (listed.CatalogListed(catalog) && !listed.CatalogFullyListed(catalog));
	if (!selects || !read_catalogs.insert(QualifiedObjectName::Key({catalog})).second) {
		return;
	}
	auto database = DatabaseManager::Get(context).GetDatabase(context, Identifier(catalog));
	if (database) {
		ReadTags(*database);
	}
}

bool Visibility::Tagged(const vector<MetadataTag> &tags) const {
	for (auto &selector : seen.listed->tags) {
		if (selector.Matches(tags)) {
			return true;
		}
	}
	return false;
}

bool Visibility::VisibleAsLatest(const string &catalog, const string &latest_schema, const string &latest_name,
                                 const vector<MetadataTag> &tags) const {
	if (latest_name.empty()) {
		// dropped since: it is nothing that `visible` can select
		return false;
	}
	return seen.listed->EntryListed(catalog, latest_schema, latest_name) || Tagged(tags);
}

void Visibility::ReadTags(AttachedDatabase &database) {
	if (database.IsSystem() || !DuckLakeMetadata::IsDuckLake(database.GetCatalog())) {
		return;
	}
	auto &listed = *seen.listed;
	auto catalog = database.GetName().GetIdentifierName();
	// what was frozen before keeps what it had
	frozen.reset();
	vector<DuckLakeEntryTags> entries;
	auto error = PolicyError::Catch([&]() { entries = DuckLakeMetadata::ReadEntryTags(context, database); });
	if (error.HasError()) {
		// when the metadata can't be read, nothing is visible by its tags, nor by a name that may now be another
		// table's: failing instead would tell the entry apart from a missing one
		if (listed.CatalogListed(catalog) && !listed.CatalogFullyListed(catalog)) {
			seen.unresolved_catalogs.insert(QualifiedObjectName::Key({catalog}));
		}
		return;
	}
	for (auto &entry : entries) {
		if (Tagged(entry.tags) && !entry.latest_name.empty()) {
			seen.tagged.Add({catalog, entry.schema, entry.name});
			continue;
		}
		if (!listed.SchemaFullyListed(catalog, entry.schema) && listed.EntryListed(catalog, entry.schema, entry.name) &&
		    !VisibleAsLatest(catalog, entry.latest_schema, entry.latest_name, entry.tags)) {
			// the name is listed, but the table the transaction reads by it is another one now: hidden, as policies
			// would apply to it the policies of its latest name
			seen.hidden_entries.insert(QualifiedObjectName::Key({catalog, entry.schema, entry.name}));
		}
	}
}

optional<bool> Visibility::TableVisibleAt(AttachedDatabase &database, const string &schema, const string &name,
                                          const TableVersion &version) {
	if (!Restricts()) {
		return true;
	}
	auto catalog = database.GetName().GetIdentifierName();
	if (seen.listed->SchemaFullyListed(catalog, schema)) {
		return true;
	}
	vector<DuckLakeTableTags> result;
	auto error = PolicyError::Catch([&]() {
		result = DuckLakeMetadata::ReadTags(context, database, {DuckLakeTableRequest {schema, name, version}});
	});
	if (error.HasError() || result.empty()) {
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
