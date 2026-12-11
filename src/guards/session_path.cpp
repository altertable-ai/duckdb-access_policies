#include "session_path.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/database_manager.hpp"
#include "policy_errors.hpp"
#include "upstream_compat.hpp"
#include "visibility.hpp"

namespace duckdb {

namespace {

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

//! Mirrors DuckDB (CatalogSearchPath::Set): a catalog that isn't attached is the outermost schema of the entry. So is
//! a hidden catalog for the session
CatalogSearchEntry WithoutHiddenCatalog(Visibility &visibility, const CatalogSearchEntry &entry) {
	if (entry.GetCatalog().empty() || !visibility.CatalogHidden(entry.GetCatalog())) {
		return entry;
	}
	auto schema_path = entry.GetSchemaPath();
	schema_path.insert(schema_path.begin(), entry.GetCatalog());
	return CatalogSearchEntry::FromSchemaPath(Identifier(), std::move(schema_path), entry.DefaultSchemaPrecedence());
}

//! Mirrors DuckDB (CatalogSearchPath::Set): an entry of one name that no schema has stands for the default schema of
//! the catalog of that name. So does one that only a hidden schema has, for the session. Nothing when no catalog
//! has the name, or when its default schema is not visible
optional<CatalogSearchEntry> DefaultSchemaOfCatalog(Visibility &visibility, const CatalogSearchEntry &entry) {
	auto &context = visibility.GetContext();
	if (!entry.GetCatalog().empty() || entry.IsNested()) {
		return optional<CatalogSearchEntry>();
	}
	auto catalog = Catalog::GetCatalogEntry(context, entry.GetSchema());
	auto default_schema = catalog ? catalog->GetDefaultSchema() : optional<Identifier>();
	if (!default_schema) {
		return optional<CatalogSearchEntry>();
	}
	auto schema = catalog->GetSchema(context, *default_schema, OnEntryNotFound::RETURN_NULL);
	if (!schema || !visibility.IsVisible(*schema)) {
		return optional<CatalogSearchEntry>();
	}
	return CatalogSearchEntry(entry.GetSchema(), schema->name, entry.DefaultSchemaPrecedence());
}

} // namespace

namespace SessionPath {

void ResolveSet(Visibility &visibility, const Identifier &name, SetScope scope, Value &value) {
	if (!visibility.Restricts() || value.IsNull()) {
		return;
	}
	auto set_type = SetPathTypeOf(name, scope);
	if (!set_type) {
		return;
	}
	auto &context = visibility.GetContext();
	vector<CatalogSearchEntry> written;
	// the entries as the session reads them, and whether DuckDB would read one of them otherwise
	vector<CatalogSearchEntry> read;
	bool read_otherwise = false;
	CatalogSearchPath resolved(context);
	auto error = PolicyError::Catch([&]() {
		written = *set_type == CatalogSetPathType::SET_SCHEMA
		              ? vector<CatalogSearchEntry> {CatalogSearchEntry::Parse(value.ToString())}
		              : CatalogSearchEntry::ParseList(value.ToString());
		for (auto &entry : written) {
			read.push_back(WithoutHiddenCatalog(visibility, entry));
			read_otherwise = read_otherwise || read.back().GetCatalog() != entry.GetCatalog();
		}
		resolved.Set(read, *set_type);
	});
	if (error.HasError()) {
		if (read_otherwise) {
			// DuckDB's error where the hidden catalog doesn't exist: DuckDB itself would find the catalog
			error.Throw();
		}
		// DuckDB raises its own error when the setting is set
		return;
	}
	// what the session sets, with every catalog: written in place of the value when DuckDB would read it otherwise
	vector<CatalogSearchEntry> set;
	auto &paths = resolved.GetSetPaths();
	for (idx_t i = 0; i < paths.size() && i < written.size(); i++) {
		auto entry = PathEntry(context, paths, i);
		if (PathHidden(visibility, entry)) {
			auto default_schema = DefaultSchemaOfCatalog(visibility, read[i]);
			if (!default_schema) {
				throw UpstreamCompat::MissingSearchPath(*set_type, written[i].ToString());
			}
			entry = *default_schema;
			read_otherwise = true;
		}
		set.push_back(std::move(entry));
	}
	if (read_otherwise) {
		value = Value(CatalogSearchEntry::ListToString(set));
	}
}

void CheckReset(Visibility &visibility, const Identifier &name, SetScope scope) {
	if (!visibility.Restricts()) {
		return;
	}
	auto set_type = SetPathTypeOf(name, scope);
	if (!set_type) {
		return;
	}
	// mirrors DuckDB (SchemaSetting::ResetLocal, SearchPathSetting::ResetLocal, custom_settings.cpp): RESET of either
	// one empties the search path, whose default is then the default schema of the default database
	CatalogSearchPath reset(visibility.GetContext());
	if (PathHidden(visibility, PathEntry(visibility.GetContext(), {reset.GetDefault()}, 0))) {
		auto setting = *set_type == CatalogSetPathType::SET_SCHEMA ? "schema" : "search_path";
		PolicyError::Refuse(string("RESET ") + setting, "the default schema is not visible");
	}
}

void CheckSession(Visibility &visibility, const string &what) {
	if (!visibility.Restricts()) {
		return;
	}
	auto &context = visibility.GetContext();
	auto &search_path = *ClientData::Get(context).catalog_search_path;
	auto check = [&](const CatalogSearchEntry &entry, const string &kind) {
		if (PathHidden(visibility, entry)) {
			PolicyError::InvalidPolicy(StringUtil::Format(
			    "%s: %s %s is not visible: list it, or USE a visible schema first", what, kind, entry.ToString()));
		}
	};
	check(PathEntry(context, {search_path.GetDefault()}, 0), "the current schema");
	auto &paths = search_path.GetSetPaths();
	for (idx_t i = 0; i < paths.size(); i++) {
		check(PathEntry(context, paths, i), "the search path entry");
	}
}

} // namespace SessionPath

} // namespace duckdb
