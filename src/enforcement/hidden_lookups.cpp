#include "hidden_lookups.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry_retriever.hpp"
#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/common/exception/catalog_exception.hpp"
#include "duckdb/parser/query_error_context.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/parser/tableref/at_clause.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/tableref/bound_at_clause.hpp"
#include "ducklake_metadata.hpp"
#include "policy_errors.hpp"
#include "upstream_compat.hpp"
#include "visibility.hpp"

namespace duckdb {

namespace {

//! The `error_subtype` of the errors raised for entries that are not visible
constexpr const char *HIDDEN_ENTRY_SUBTYPE = "ACCESS_POLICIES_HIDDEN";
//! In those errors: the hidden schema of the entry, with its catalog when that is hidden
constexpr const char *HIDDEN_SCHEMA_INFO = "access_policies_schema";

//! Mirrors DuckDB: the kinds of the entries that a schema keeps among its functions, which share their names (a call
//! finds a function of another kind and fails on its kind, and DROP MACRO drops table macros too)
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

bool SameName(const Identifier &left, const Identifier &right) {
	return StringUtil::CIEquals(left.GetIdentifierName(), right.GetIdentifierName());
}

//! Mirrors DuckDB (Binder::BindSchemaOrCatalog, Binder::BindTableName): how a name as written maps onto the name it
//! resolved to ([catalog, schemas..., entry])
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
		} else if (path.size() == 2 && full.size() == 2) {
			// "x.t" where x names no catalog: x is the schema, and the catalog is left to the search path
			schema = 0;
		}
	}

	HiddenName Hidden(HiddenPart part) const {
		auto component = part == HiddenPart::CATALOG ? catalog : schema;
		return {part, component, catalog.IsValid()};
	}
};

//! The hidden part of a name whose schema `schema` is not visible: its catalog, or the schema itself
HiddenName HiddenSchemaOf(Visibility &visibility, SchemaCatalogEntry &schema, const WrittenParts &written) {
	auto hidden_catalog = visibility.CatalogHidden(schema.ParentCatalog().GetName());
	return written.Hidden(hidden_catalog ? HiddenPart::CATALOG : HiddenPart::SCHEMA);
}

//! What FindAtSnapshot found: whether the name names a DuckLake table at the snapshot, and what of it is hidden
struct SnapshotLookup {
	bool found = false;
	optional<HiddenName> hidden;
};

//! The DuckLake table that `name` (as bound) names AT the snapshot of `at_clause`, and what is hidden of it: its schema
//! or catalog, or the table itself when it isn't visible for what it is now. Not found when the name names no DuckLake
//! table there: the lookup goes on as for any table (an error of the AT clause is DuckDB's to raise)
SnapshotLookup FindAtSnapshot(Visibility &visibility, CatalogEntryRetriever &retriever, const QualifiedName &written,
                              const QualifiedName &name, AtClause &at_clause, const WrittenParts &parts) {
	auto &context = visibility.GetContext();
	SnapshotLookup result;
	optional_ptr<CatalogEntry> entry;
	unique_ptr<BoundAtClause> bound;
	auto error = PolicyError::Catch([&]() {
		bound = UpstreamCompat::BindAtClause(context, at_clause);
		entry = retriever.GetEntry(EntryLookupInfo(CatalogType::TABLE_ENTRY, name, bound.get(), QueryErrorContext()),
		                           OnEntryNotFound::RETURN_NULL);
	});
	if (error.HasError() || !entry || entry->type != CatalogType::TABLE_ENTRY ||
	    !DuckLakeMetadata::IsDuckLake(entry->ParentCatalog())) {
		return result;
	}
	result.found = true;
	auto &entry_schema = entry->ParentSchema();
	if (!visibility.IsVisible(entry_schema)) {
		result.hidden = HiddenSchemaOf(visibility, entry_schema, parts);
		return result;
	}
	auto version = TableVersion::Parse(context, bound->Unit().GetIdentifierName(), bound->GetValue(),
	                                   PolicyError::TableName(entry->Cast<TableCatalogEntry>()));
	auto visible =
	    visibility.TableVisibleAt(entry->ParentCatalog().GetAttached(), entry_schema.name.GetIdentifierName(),
	                              entry->name.GetIdentifierName(), version);
	if (!visible || !*visible) {
		result.hidden = HiddenName {HiddenPart::ENTRY, written.Path().size() - 1, parts.catalog.IsValid()};
	}
	return result;
}

//! Mirrors DuckDB (Binder::ResolveCatalog, bind_create.cpp): the catalog of the name of a schema that names none
Identifier ImpliedCatalog(CatalogEntryRetriever &retriever, const vector<Identifier> &path,
                          const HiddenLookups::SchemaNameReading &reading) {
	auto &context = retriever.GetContext();
	auto &search_path = retriever.GetSearchPath();
	if (reading.in_current_catalog) {
		return search_path.ResolveCatalog(Identifier());
	}
	if (reading.lead_stays_schema && Catalog::GetCatalogEntry(context, path[0])) {
		return DatabaseManager::GetDefaultDatabase(context);
	}
	// the catalog whose schema of that name is on the search path, or the default one
	return search_path.ResolveCatalog(path[0]);
}

} // namespace

namespace HiddenLookups {

optional<QualifiedName> ParseName(const string &written) {
	QualifiedName name;
	string error;
	if (!QualifiedName::TryParse(written, name, error)) {
		return optional<QualifiedName>();
	}
	return name;
}

CatalogType LookupType(CatalogType type) {
	return type == CatalogType::VIEW_ENTRY ? CatalogType::TABLE_ENTRY : type;
}

optional_ptr<SchemaCatalogEntry> LookupSchema(ClientContext &context, const Identifier &catalog_name,
                                              const QualifiedName &path) {
	auto catalog = Catalog::GetCatalogEntry(context, catalog_name);
	if (!catalog) {
		return nullptr;
	}
	return catalog->GetSchema(context, EntryLookupInfo(CatalogType::SCHEMA_ENTRY, path), OnEntryNotFound::RETURN_NULL);
}

SchemaNameReading ReadSchemaName(SchemaNameForm form, idx_t parts) {
	switch (form) {
	case SchemaNameForm::QUALIFICATION:
		// the qualification of Binder::ResolveCatalog: checked when it has one part, taken by its position otherwise
		return {true, parts == 1, false, false, false};
	case SchemaNameForm::LISTED:
		return {true, parts == 1, false, false, true};
	case SchemaNameForm::PARENTS:
		// the qualification of a name of the form DEFINED, which has two parts or more with the schema
		return {true, false, false, false, false};
	case SchemaNameForm::DROPPED:
		// the name of an entry: its last part is the schema, the others its qualification
		return {parts >= 2, parts == 2, false, parts == 1, false};
	case SchemaNameForm::DEFINED:
		// the qualification of an entry without a name ([parents..., schema, <no name>]): alone, the schema is taken
		// for a catalog, checked, and then read as a schema all the same
		return {parts >= 2, parts == 1, parts == 1, false, false};
	}
	throw InternalException("access_policies: unknown form of schema name");
}

optional<HiddenName> FindSchema(Visibility &visibility, CatalogEntryRetriever &retriever, const QualifiedName &written,
                                SchemaNameForm form) {
	auto &context = visibility.GetContext();
	auto &path = written.Path();
	if (path.empty()) {
		return optional<HiddenName>();
	}
	auto reading = ReadSchemaName(form, path.size());
	bool names_catalog = reading.lead_is_catalog && Catalog::GetCatalogEntry(context, path[0]);
	auto catalog = names_catalog ? path[0] : ImpliedCatalog(retriever, path, reading);
	if (!Catalog::GetCatalogEntry(context, catalog)) {
		return optional<HiddenName>();
	}
	if (!visibility.CatalogVisible(catalog.GetIdentifierName())) {
		return HiddenName {HiddenPart::CATALOG, names_catalog ? optional_idx(0) : optional_idx(), names_catalog};
	}
	// DuckDB looks the schemas up from the outermost, and fails on the first that is missing
	// (Catalog::LookupSchemaPath): so does the first that is hidden
	vector<Identifier> schema_path {catalog};
	for (idx_t i = names_catalog ? 1 : 0; i < path.size(); i++) {
		schema_path.push_back(path[i]);
		if (path[i].empty()) {
			// a catalog without a schema ([catalog, <no schema>, ...])
			continue;
		}
		auto schema = LookupSchema(context, catalog, QualifiedName::FromPath(schema_path));
		if (!schema) {
			break;
		}
		if (!visibility.IsVisible(*schema)) {
			return HiddenName {HiddenPart::SCHEMA, i, names_catalog};
		}
	}
	return optional<HiddenName>();
}

optional<HiddenName> FindEntry(Visibility &visibility, CatalogEntryRetriever &retriever, const QualifiedName &written,
                               CatalogType type, optional_ptr<const QualifiedName> schema,
                               optional_ptr<AtClause> at_clause) {
	auto &context = visibility.GetContext();
	if (written.Path().empty()) {
		return optional<HiddenName>();
	}
	auto lookup_name = schema && written.Path().size() == 1 ? schema->WithName(written.Name()) : written;
	auto name = Binder::BindTableName(retriever, lookup_name);
	if (!name.Catalog().empty() && !Catalog::GetCatalogEntry(context, name.Catalog())) {
		// a catalog that isn't attached: the name is missing, not hidden
		return optional<HiddenName>();
	}
	WrittenParts parts(written, name);
	if (at_clause && LookupType(type) == CatalogType::TABLE_ENTRY) {
		auto hidden_at = FindAtSnapshot(visibility, retriever, written, name, *at_clause, parts);
		if (hidden_at.found) {
			return hidden_at.hidden;
		}
	}
	auto entry = retriever.GetEntry(EntryLookupInfo(LookupType(type), name), OnEntryNotFound::RETURN_NULL);
	if (!entry && IsFunction(type)) {
		for (auto function_type : FUNCTION_TYPES) {
			entry = retriever.GetEntry(EntryLookupInfo(function_type, name), OnEntryNotFound::RETURN_NULL);
			if (entry) {
				break;
			}
		}
	}
	if (entry) {
		auto &entry_schema = entry->ParentSchema();
		if (!visibility.IsVisible(entry_schema)) {
			return HiddenSchemaOf(visibility, entry_schema, parts);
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
	auto entry_schema = LookupSchema(context, qualification.Path().front(), qualification);
	if (entry_schema) {
		if (visibility.IsVisible(*entry_schema)) {
			return optional<HiddenName>();
		}
		return HiddenSchemaOf(visibility, *entry_schema, parts);
	}
	if (!name.Catalog().empty() && visibility.CatalogHidden(name.Catalog())) {
		return parts.Hidden(HiddenPart::CATALOG);
	}
	if (written.Path().size() >= 2 && !written.Path()[written.Path().size() - 2].empty()) {
		// a qualification that is no catalog was taken for one (s.t): it may name a hidden schema. Not one that names
		// its catalog alone ([catalog, <no schema>, entry])
		return FindSchema(visibility, retriever, written.Parent(), SchemaNameForm::QUALIFICATION);
	}
	return optional<HiddenName>();
}

optional<HiddenName> FindEntry(Visibility &visibility, const QualifiedName &written, CatalogType type) {
	CatalogEntryRetriever retriever(visibility.GetContext());
	return FindEntry(visibility, retriever, written, type);
}

optional<HiddenName> Find(Visibility &visibility, CatalogEntryRetriever &retriever, const StatementName &name) {
	if (name.type == CatalogType::SCHEMA_ENTRY) {
		return FindSchema(visibility, retriever, name.name, name.schema_form);
	}
	return FindEntry(visibility, retriever, name.name, name.type, name.schema, name.at_clause);
}

CatalogException MissingEntry(Visibility &visibility, CatalogType type, const QualifiedName &written,
                              const HiddenName &hidden, QueryLocation location, optional_ptr<AtClause> at_clause) {
	auto &context = visibility.GetContext();
	auto &path = written.Path();
	if (hidden.part != HiddenPart::ENTRY && type == CatalogType::TABLE_ENTRY) {
		// as DuckDB reports a table of a missing schema: the qualification as written, without a catalog that
		// resolved (a hidden catalog doesn't, as it doesn't exist for the session)
		vector<string> schema;
		for (idx_t i = 0; i + 1 < path.size(); i++) {
			auto &component = path[i];
			if (i == 0 && Catalog::GetCatalogEntry(context, component) &&
			    visibility.CatalogVisible(component.GetIdentifierName())) {
				continue;
			}
			if (!component.empty()) {
				schema.push_back(component.GetIdentifierName());
			}
		}
		if (!schema.empty()) {
			return UpstreamCompat::MissingSchemaOfEntry(type, schema, written.Name().GetIdentifierName(), location);
		}
	}
	if (at_clause && hidden.part == HiddenPart::ENTRY) {
		// as DuckDB reports a table missing at a snapshot: with the snapshot (CatalogException::MissingEntry)
		unique_ptr<BoundAtClause> bound;
		PolicyError::Catch([&]() { bound = UpstreamCompat::BindAtClause(context, *at_clause); });
		if (bound) {
			return CatalogException::MissingEntry(
			    EntryLookupInfo(type, QualifiedName(written.Name()), bound.get(), QueryErrorContext(location)),
			    string());
		}
	}
	return UpstreamCompat::MissingEntry(type, written.Name(), location);
}

CatalogException HiddenEntryError(Visibility &visibility, CatalogEntry &entry) {
	ErrorData missing(UpstreamCompat::MissingEntry(LookupType(entry.type), entry.name));
	auto extra_info = missing.ExtraInfo();
	extra_info[UpstreamCompat::ErrorInfo::SUBTYPE] = HIDDEN_ENTRY_SUBTYPE;
	if (entry.type != CatalogType::SCHEMA_ENTRY) {
		auto &schema = entry.ParentSchema();
		vector<string> missing_schema;
		if (visibility.CatalogHidden(schema.ParentCatalog().GetName())) {
			missing_schema.push_back(schema.ParentCatalog().GetName().GetIdentifierName());
		}
		if (!missing_schema.empty() ||
		    (LookupType(entry.type) == CatalogType::TABLE_ENTRY && !visibility.IsVisible(schema))) {
			for (auto &part : schema.GetSchemaPath()) {
				missing_schema.push_back(part.GetIdentifierName());
			}
			extra_info[HIDDEN_SCHEMA_INFO] = StringUtil::Join(missing_schema, ".");
		}
	}
	return CatalogException(extra_info, missing.RawMessage());
}

CatalogException MissingUnwritten(const ErrorData &hidden_entry_error, CatalogType type, const string &name,
                                  QueryLocation location) {
	auto &extra_info = hidden_entry_error.ExtraInfo();
	auto schema = extra_info.find(HIDDEN_SCHEMA_INFO);
	if (schema == extra_info.end()) {
		return UpstreamCompat::MissingEntry(type, Identifier(name), location);
	}
	return UpstreamCompat::MissingSchemaOfEntry(type, {schema->second}, name, location);
}

CatalogException Unmarked(const ErrorData &hidden_entry_error) {
	auto extra_info = hidden_entry_error.ExtraInfo();
	extra_info[UpstreamCompat::ErrorInfo::SUBTYPE] = UpstreamCompat::ErrorInfo::MISSING_ENTRY;
	extra_info.erase(HIDDEN_SCHEMA_INFO);
	return CatalogException(extra_info, hidden_entry_error.RawMessage());
}

bool IsHiddenEntryError(const ErrorData &error) {
	auto &extra_info = error.ExtraInfo();
	auto subtype = extra_info.find(UpstreamCompat::ErrorInfo::SUBTYPE);
	return subtype != extra_info.end() && subtype->second == HIDDEN_ENTRY_SUBTYPE;
}

} // namespace HiddenLookups

} // namespace duckdb
