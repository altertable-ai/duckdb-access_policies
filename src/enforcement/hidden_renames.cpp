#include "hidden_renames.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry_retriever.hpp"
#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/common/exception/catalog_exception.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/planner/binder.hpp"
#include "statement_names.hpp"
#include "upstream_compat.hpp"
#include "visibility.hpp"

#include <random>

namespace duckdb {

namespace {

//! A name that no entry has, for the hidden name `name`. It carries 128 random bits, drawn for each name: a session
//! that could tell the name beforehand could create a temporary object with it, or write it in a statement and see it
//! replaced in the error, which would tell a hidden name from a missing one. Mirrors DuckDB
//! (KeywordHelper::WriteOptionallyQuoted), which quotes a name that has capitals in its messages: the name is in
//! capitals when the hidden one has some, so that both are quoted alike
string MissingName(const string &name) {
	static constexpr const char *HEX_DIGITS = "0123456789abcdef";
	std::random_device random;
	string missing = "access_policies_missing_";
	for (idx_t word = 0; word < 4; word++) {
		auto bits = random();
		for (idx_t digit = 0; digit < 8; digit++) {
			missing += HEX_DIGITS[(bits >> (digit * 4)) & 0xF];
		}
	}
	missing += "_";
	if (StringUtil::Lower(name) != name) {
		missing = StringUtil::Upper(missing);
	}
	return missing;
}

string RestoreText(string text, const RenamedNames &renamed) {
	for (auto &names : renamed) {
		text = StringUtil::Replace(text, names.first, names.second);
	}
	return text;
}

//! Mirrors DuckDB (Binder::BindSchemaOrCatalog, bind_create.cpp): the catalogs where `schema`, the qualifier of a
//! name of two parts, is looked up as a schema
vector<Identifier> CatalogsOfQualifier(ClientContext &context, const Identifier &schema) {
	auto catalogs = ClientData::Get(context).catalog_search_path->GetCatalogsForSchema(schema);
	if (catalogs.empty()) {
		auto default_database = DatabaseManager::TryGetDefaultDatabase(context);
		if (!IsInvalidCatalog(default_database)) {
			catalogs.push_back(std::move(default_database));
		}
	}
	return catalogs;
}

//! What became of a name whose first part is both an attached catalog and a schema
enum class Disambiguated : uint8_t {
	//! Not such a name, or one that the session reads as DuckDB does: left as it is
	NO,
	//! Rewritten into the one of the two that is visible
	TO_VISIBLE,
	//! Rewritten into the one of the two that is visible, which is all that it names (the qualification of an entry):
	//! nothing of it can be hidden
	TO_VISIBLE_ALONE,
	//! Its first part, which DuckDB takes for the catalog by its position, is the schema for the session, where the
	//! catalog is hidden: rewritten with the catalog of the schema before it
	TO_SCHEMA_PATH,
	//! Neither is visible: rewritten into the schema with its catalog, which is hidden as any hidden schema is
	TO_HIDDEN
};

//! DuckDB reads the first part of a name as a catalog when an attached catalog has the name, with a lookup of attached
//! databases that no extension intercepts. Where a schema has the name too and the two are not both visible, the name
//! is rewritten into one that DuckDB reads as where what is hidden doesn't exist. "x.t" (and the name of a schema whose
//! first part DuckDB checks the same way) fails as ambiguous, with an error that names the schema: it is rewritten
//! into what it resolves to. "x.s.t", where DuckDB takes x for the catalog by its position, is rewritten into the
//! path of the schema x when the catalog is hidden
Disambiguated DisambiguateQualifier(Visibility &visibility, StatementName &name) {
	auto &context = visibility.GetContext();
	auto &path = name.name.Path();
	bool names_schema = name.type == CatalogType::SCHEMA_ENTRY;
	if (!names_schema && (name.schema || path.size() < 2)) {
		// resolved in a schema, or without a qualification
		return Disambiguated::NO;
	}
	// the qualification of an entry is read as the name of a schema of that form
	auto reading = names_schema ? HiddenLookups::ReadSchemaName(name.schema_form, path.size())
	                            : HiddenLookups::ReadSchemaName(SchemaNameForm::QUALIFICATION, path.size() - 1);
	if ((!reading.lead_checked && !reading.lead_is_catalog) || path[0].empty()) {
		return Disambiguated::NO;
	}
	auto qualifier = path[0];
	if (!DatabaseManager::Get(context).GetDatabase(context, qualifier)) {
		return Disambiguated::NO;
	}
	optional<Identifier> schema_catalog;
	optional<Identifier> visible_schema_catalog;
	for (auto &catalog_name : CatalogsOfQualifier(context, qualifier)) {
		auto catalog = Catalog::GetCatalogEntry(context, catalog_name);
		if (!catalog || !catalog->CheckAmbiguousCatalogOrSchema(context, qualifier)) {
			continue;
		}
		if (!schema_catalog) {
			schema_catalog = catalog_name;
		}
		auto schema = catalog->GetSchema(context, EntryLookupInfo(CatalogType::SCHEMA_ENTRY, QualifiedName(qualifier)),
		                                 OnEntryNotFound::RETURN_NULL);
		if (schema && !visible_schema_catalog && visibility.IsVisible(*schema)) {
			visible_schema_catalog = catalog_name;
		}
	}
	if (!schema_catalog) {
		return Disambiguated::NO;
	}
	bool catalog_visible = visibility.CatalogVisible(qualifier.GetIdentifierName());
	vector<Identifier> resolved;
	if (!reading.lead_checked) {
		if (catalog_visible || !visible_schema_catalog) {
			// the catalog for the session too, or a hidden catalog that fails as a missing one, as its schema would
			return Disambiguated::NO;
		}
		resolved = {*visible_schema_catalog};
		resolved.insert(resolved.end(), path.begin(), path.end());
		auto schema_path = QualifiedName::FromPath(std::move(resolved));
		if (reading.written_in_errors) {
			// only a schema that the session finds is written with its catalog: the error of another one would show it
			auto schema = HiddenLookups::LookupSchema(context, *visible_schema_catalog, schema_path);
			if (!schema || !visibility.IsVisible(*schema)) {
				return Disambiguated::NO;
			}
		}
		name.name = std::move(schema_path);
		return Disambiguated::TO_SCHEMA_PATH;
	}
	if (catalog_visible && visible_schema_catalog) {
		// ambiguous for the session too
		return Disambiguated::NO;
	}
	// the name of a schema that is its first part alone, read as the one of the two that is visible, names nothing else
	bool alone = names_schema && path.size() == 1 && !reading.lead_stays_schema;
	auto result = alone ? Disambiguated::TO_VISIBLE_ALONE : Disambiguated::TO_VISIBLE;
	if (reading.lead_stays_schema) {
		// read as a schema of the default catalog, whichever is visible
		resolved = {DatabaseManager::GetDefaultDatabase(context), qualifier};
	} else if (catalog_visible) {
		// what DuckDB makes of a qualifier that is a catalog only: the entry is looked up in its default schemas
		resolved = {qualifier, Identifier()};
	} else if (visible_schema_catalog) {
		// the first catalog of the search path that has the schema: DuckDB would look the entry up in each of them
		resolved = {*visible_schema_catalog, qualifier};
	} else {
		resolved = {*schema_catalog, qualifier};
		result = Disambiguated::TO_HIDDEN;
	}
	resolved.insert(resolved.end(), path.begin() + 1, path.end());
	name.name = QualifiedName::FromPath(std::move(resolved));
	return result;
}

//! The part of the name that a missing name can replace, in a name that resolves as the session resolves names: the
//! one that names what is hidden. When that isn't written (the hidden schema of an entry found on the search path),
//! the name of the entry: it is missing where its schema doesn't exist
optional_idx ReplacedPart(const StatementName &name, const optional<HiddenName> &hidden) {
	if (!name.replaceable || !hidden) {
		return optional_idx();
	}
	auto &path = name.name.Path();
	if (!hidden->component.IsValid() && name.type == CatalogType::SCHEMA_ENTRY) {
		return optional_idx();
	}
	auto index = hidden->component.IsValid() ? hidden->component.GetIndex() : path.size() - 1;
	if (index >= path.size() || path[index].empty()) {
		return optional_idx();
	}
	return index;
}

} // namespace

namespace HiddenRenames {

ClassifiedName Classify(Visibility &visibility, const StatementName &name) {
	ClassifiedName result;
	auto rewritten = name.name;
	StatementName resolved(name, rewritten);
	auto disambiguation = DisambiguateQualifier(visibility, resolved);
	if (disambiguation != Disambiguated::NO) {
		result.rewritten = rewritten;
	}
	if (disambiguation != Disambiguated::TO_VISIBLE_ALONE) {
		result.hidden = HiddenLookups::Find(visibility, resolved);
		result.replaced_part = ReplacedPart(resolved, result.hidden);
	}
	return result;
}

RenamedName Rename(Visibility &visibility, StatementName &name, RenamedNames &renamed) {
	RenamedName result;
	if (!name.replaceable && !name.at_clause) {
		// a name of a definition (the body of a view or of a macro being created) isn't replaced, and still must not
		// fail as ambiguous with what is hidden. What it names is not looked up: the lookups that hide entries fail
		// on it
		result.changed = Disambiguate(visibility, name);
		return result;
	}
	auto classified = Classify(visibility, name);
	if (classified.rewritten) {
		name.name = std::move(*classified.rewritten);
		result.changed = true;
	}
	result.hidden = classified.hidden;
	if (!classified.replaced_part.IsValid()) {
		return result;
	}
	auto path = name.name.Path();
	auto &part = path[classified.replaced_part.GetIndex()];
	auto missing = MissingName(part.GetIdentifierName());
	renamed.emplace_back(missing, part.GetIdentifierName());
	part = Identifier(missing);
	name.name = QualifiedName::FromPath(std::move(path));
	result.changed = true;
	result.replaced = true;
	return result;
}

bool Disambiguate(Visibility &visibility, StatementName &name) {
	return DisambiguateQualifier(visibility, name) != Disambiguated::NO;
}

optional<string> ResolveAmbiguous(Visibility &visibility, const string &written, CatalogType type) {
	auto &context = visibility.GetContext();
	auto parsed = HiddenLookups::ParseName(written);
	if (!parsed) {
		return optional<string>();
	}
	auto lookup_type = HiddenLookups::LookupType(type);
	auto name = *parsed;
	StatementName statement_name(type, name);
	switch (DisambiguateQualifier(visibility, statement_name)) {
	case Disambiguated::NO:
		return optional<string>();
	case Disambiguated::TO_HIDDEN:
		// neither the catalog nor the schema is visible: as for a name whose schema is missing
		throw HiddenLookups::MissingEntry(visibility, lookup_type, *parsed,
		                                  HiddenName {HiddenPart::SCHEMA, optional_idx(0), false});
	case Disambiguated::TO_SCHEMA_PATH:
		// a name with its catalog and its schemas, which the function resolves as it is
		return name.ToString();
	case Disambiguated::TO_VISIBLE:
	case Disambiguated::TO_VISIBLE_ALONE:
		break;
	}
	CatalogEntryRetriever retriever(context);
	auto entry = Catalog::GetEntry(context, EntryLookupInfo(lookup_type, Binder::BindTableName(retriever, name)),
	                               OnEntryNotFound::RETURN_NULL);
	if (!entry) {
		throw UpstreamCompat::MissingEntry(lookup_type, parsed->Name());
	}
	return QualifiedName(entry->ParentCatalog().GetName(), entry->ParentSchema().name, entry->name).ToString();
}

ErrorData Restore(const ErrorData &error, const RenamedNames &renamed) {
	if (renamed.empty()) {
		return error;
	}
	auto extra_info = error.ExtraInfo();
	for (auto &entry : extra_info) {
		entry.second = RestoreText(entry.second, renamed);
	}
	return ErrorData(Exception(extra_info, error.Type(), RestoreText(error.RawMessage(), renamed)));
}

} // namespace HiddenRenames

} // namespace duckdb
