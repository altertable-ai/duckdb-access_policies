#include "hidden_lookups.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry_retriever.hpp"
#include "duckdb/common/exception/catalog_exception.hpp"
#include "duckdb/parser/query_error_context.hpp"
#include "duckdb/planner/binder.hpp"
#include "enforcement_context.hpp"
#include "session_state.hpp"
#include "upstream_compat.hpp"
#include "visibility.hpp"

namespace duckdb {

namespace {

//! The `error_subtype` of the errors raised for entries that are not visible
constexpr const char *HIDDEN_ENTRY_SUBTYPE = "ACCESS_POLICIES_HIDDEN";

//! The visibility of the statement being planned. Looked up on every use, as the binder that holds the lookup
//! callback may outlive a statement (a prepared statement)
Visibility &CurrentVisibility(ClientContext &context) {
	auto enforcement = AccessPoliciesState::Enforcement(context);
	if (!enforcement) {
		// fails the statement, and only it: an internal error would invalidate its transaction
		throw PermissionException("access_policies: a name is looked up outside of the statement being planned");
	}
	return enforcement->visibility;
}

//! The type a lookup of an entry asks for: a lookup of a table finds views too, and names what was looked up
CatalogType LookupType(CatalogType type) {
	return type == CatalogType::VIEW_ENTRY ? CatalogType::TABLE_ENTRY : type;
}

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

} // namespace

namespace HiddenLookups {

optional<HiddenName> FindSchema(Visibility &visibility, const QualifiedName &written) {
	auto &context = visibility.GetContext();
	if (written.Path().empty()) {
		return optional<HiddenName>();
	}
	if (written.Path().size() == 1 && Catalog::GetCatalogEntry(context, written.Name())) {
		// mirrors DuckDB: a name of one part names a catalog, if there is one (Binder::BindSchemaOrCatalog)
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

optional<HiddenName> FindEntry(Visibility &visibility, const QualifiedName &written, CatalogType type,
                               optional_ptr<const QualifiedName> schema) {
	auto &context = visibility.GetContext();
	if (written.Path().empty()) {
		return optional<HiddenName>();
	}
	CatalogEntryRetriever retriever(context);
	auto lookup_name = schema && written.Path().size() == 1 ? schema->WithName(written.Name()) : written;
	auto name = Binder::BindTableName(retriever, lookup_name);
	if (!name.Catalog().empty() && !Catalog::GetCatalogEntry(context, name.Catalog())) {
		// a catalog that isn't attached: the name is missing, not hidden
		return optional<HiddenName>();
	}
	WrittenParts parts(written, name);
	auto entry = Catalog::GetEntry(context, EntryLookupInfo(LookupType(type), name), OnEntryNotFound::RETURN_NULL);
	if (!entry && IsFunction(type)) {
		for (auto function_type : FUNCTION_TYPES) {
			entry = Catalog::GetEntry(context, EntryLookupInfo(function_type, name), OnEntryNotFound::RETURN_NULL);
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
	auto entry_schema = LookupSchema(context, qualification);
	if (entry_schema) {
		if (visibility.IsVisible(*entry_schema)) {
			return optional<HiddenName>();
		}
		return HiddenSchemaOf(visibility, *entry_schema, parts);
	}
	if (!name.Catalog().empty() && visibility.CatalogHidden(name.Catalog())) {
		return parts.Hidden(HiddenPart::CATALOG);
	}
	if (written.Path().size() >= 2) {
		// a qualification that is no catalog was taken for one (s.t): it may name a hidden schema
		return FindSchema(visibility, written.Parent());
	}
	return optional<HiddenName>();
}

optional<HiddenName> Find(Visibility &visibility, const QualifiedName &written, CatalogType type,
                          optional_ptr<const QualifiedName> schema) {
	if (type == CatalogType::SCHEMA_ENTRY) {
		return FindSchema(visibility, written);
	}
	return FindEntry(visibility, written, type, schema);
}

HidingLookupToken Install(Binder &binder, ClientContext &context) {
	auto token = make_shared_ptr<const bool>(true);
	binder.SetCatalogLookupCallback([&context, token](CatalogEntry &entry) {
		if (!CurrentVisibility(context).IsVisible(entry)) {
			throw HiddenEntryError(LookupType(entry.type), entry.name.GetIdentifierName());
		}
	});
	return token;
}

bool Installed(Binder &binder, const HidingLookupToken &token) {
	// a copy of the binder's callback holds one more reference to the token only if it is the one Install set (no RTTI
	// needed, which DuckDB may be built without)
	auto references = token.use_count();
	auto callback = binder.EntryRetriever().GetCallback();
	return token.use_count() > references;
}

CatalogException HiddenEntryError(CatalogType type, const string &name) {
	// DuckDB's error for a missing entry, marked, so that the rebind can raise the error of the name as written
	ErrorData missing(CatalogException::MissingEntry(type, Identifier(name), string(), QueryErrorContext()));
	auto extra_info = missing.ExtraInfo();
	extra_info[UpstreamCompat::ErrorInfo::SUBTYPE] = HIDDEN_ENTRY_SUBTYPE;
	return CatalogException(extra_info, missing.RawMessage());
}

bool IsHiddenEntryError(const ErrorData &error) {
	auto &extra_info = error.ExtraInfo();
	auto subtype = extra_info.find(UpstreamCompat::ErrorInfo::SUBTYPE);
	return subtype != extra_info.end() && subtype->second == HIDDEN_ENTRY_SUBTYPE;
}

} // namespace HiddenLookups

} // namespace duckdb
