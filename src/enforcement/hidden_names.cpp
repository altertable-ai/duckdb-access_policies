#include "hidden_names.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry_retriever.hpp"
#include "duckdb/common/exception/catalog_exception.hpp"
#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/parser/query_error_context.hpp"
#include "duckdb/parser/tableref.hpp"
#include "duckdb/parser/tableref/at_clause.hpp"
#include "duckdb/planner/tableref/bound_at_clause.hpp"
#include "duckdb/planner/binder.hpp"
#include "policy_errors.hpp"
#include "statement_names.hpp"
#include "visibility.hpp"
#include "upstream_compat.hpp"

namespace duckdb {

namespace {

//! Mirrors DuckDB: a name that no entry has, for the hidden name `name`. In capitals when the hidden name has capitals,
//! so that DuckDB quotes both alike in its messages (KeywordHelper::WriteOptionallyQuoted)
string MissingName(const string &name, idx_t index) {
	auto missing = "access_policies_missing_" + to_string(index) + "_";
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

//! The part of the name that Rename replaces, if it replaces one: what is hidden, where it is written, in a name that
//! resolves as the session resolves names
optional_idx RenamedComponent(const StatementName &name, const optional<HiddenName> &hidden) {
	if (!name.replaceable || !hidden || !hidden->component.IsValid()) {
		return optional_idx();
	}
	auto index = hidden->component.GetIndex();
	auto &path = name.name.Path();
	if (index >= path.size() || path[index].empty()) {
		return optional_idx();
	}
	return index;
}

//! The kind of name that looks up an entry of `type`: a table finds views too, and a function call finds any function
CatalogType ReferenceKind(CatalogType type) {
	switch (type) {
	case CatalogType::VIEW_ENTRY:
		return CatalogType::TABLE_ENTRY;
	case CatalogType::MACRO_ENTRY:
	case CatalogType::AGGREGATE_FUNCTION_ENTRY:
		return CatalogType::SCALAR_FUNCTION_ENTRY;
	case CatalogType::TABLE_MACRO_ENTRY:
		return CatalogType::TABLE_FUNCTION_ENTRY;
	default:
		return type;
	}
}

optional_idx Position(const unordered_map<string, string> &extra_info) {
	auto position = extra_info.find(UpstreamCompat::ErrorInfo::POSITION);
	if (position == extra_info.end()) {
		return optional_idx();
	}
	uint64_t result;
	if (!TryCast::Operation(string_t(position->second), result, true)) {
		return optional_idx();
	}
	return result;
}

//! The location of the error, as DuckDB sets it (Exception::SetQueryLocation), or an invalid one
QueryLocation Location(const unordered_map<string, string> &extra_info) {
	auto location = extra_info.find(UpstreamCompat::ErrorInfo::LOCATION);
	if (location == extra_info.end()) {
		return QueryLocation();
	}
	auto parts = StringUtil::Split(StringUtil::Replace(StringUtil::Replace(location->second, "[", ""), "]", ""), ",");
	uint64_t offset;
	uint64_t length;
	if (parts.size() != 2 || !TryCast::Operation(string_t(parts[0]), offset, true) ||
	    !TryCast::Operation(string_t(parts[1]), length, true)) {
		return QueryLocation();
	}
	return QueryLocation(offset, length);
}

//! Whether `position` is where the statement calls a table macro: DuckDB gives every error raised while it binds the
//! body of a table macro the location of the call (Binder::Bind(TableFunctionRef &), bind_table_function.cpp)
bool CallsTableMacroAt(ClientContext &context, SQLStatement &statement, idx_t position) {
	bool found = false;
	StatementNames::Visit(statement, [&](StatementName &name) {
		if (found || name.type != CatalogType::TABLE_FUNCTION_ENTRY || !name.location.IsValid() ||
		    name.location.offset != position) {
			return false;
		}
		CatalogEntryRetriever retriever(context);
		auto bound = Binder::BindTableName(retriever, name.name);
		if (!bound.Catalog().empty() && !Catalog::GetCatalogEntry(context, bound.Catalog())) {
			return false;
		}
		auto entry = Catalog::GetEntry(context, EntryLookupInfo(CatalogType::TABLE_FUNCTION_ENTRY, bound),
		                               OnEntryNotFound::RETURN_NULL);
		found = entry && entry->type == CatalogType::TABLE_MACRO_ENTRY;
		return false;
	});
	return found;
}

//! The catalog error without its suggestions, or nothing when it has none
optional<ErrorData> WithoutSuggestions(const ErrorData &error) {
	auto &extra_info = error.ExtraInfo();
	auto message = UpstreamCompat::WithoutSuggestions(error.RawMessage());
	if (message == error.RawMessage() && extra_info.find(UpstreamCompat::ErrorInfo::CANDIDATES) == extra_info.end()) {
		return optional<ErrorData>();
	}
	auto without_candidates = extra_info;
	without_candidates.erase(UpstreamCompat::ErrorInfo::CANDIDATES);
	return ErrorData(CatalogException(without_candidates, message));
}

} // namespace

HiddenNames::HiddenNames(Visibility &visibility_p) : visibility(visibility_p) {
}

HiddenNames::~HiddenNames() = default;

namespace HiddenRenames {

bool Rename(Visibility &visibility, StatementName &name, RenamedNames &renamed) {
	if (!name.replaceable) {
		return false;
	}
	auto hidden = HiddenLookups::Find(visibility, name.name, name.type, name.schema, name.at_clause);
	auto component = RenamedComponent(name, hidden);
	if (!component.IsValid()) {
		return false;
	}
	auto path = name.name.Path();
	auto &part = path[component.GetIndex()];
	auto missing = MissingName(part.GetIdentifierName(), renamed.size());
	renamed.emplace_back(missing, part.GetIdentifierName());
	part = Identifier(missing);
	name.name = QualifiedName::FromPath(std::move(path));
	return true;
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

RenamedStatement HiddenNames::Rename(SQLStatement &statement) {
	RenamedStatement result;
	// once the target of DROP or ALTER ... IF EXISTS is missing, the statement does nothing, whatever else it names
	bool does_nothing = false;
	result.shows = StatementNames::Visit(statement, [&](StatementName &name) {
		if (!HiddenRenames::Rename(visibility, name, renamed)) {
			return false;
		}
		result.renamed.push_back(renamed.back());
		if (name.missing_ok) {
			does_nothing = true;
		} else {
			result.must_fail = true;
		}
		return true;
	});
	result.must_fail = result.must_fail && !does_nothing;
	return result;
}

void HiddenNames::AddReplacement(TableRef &replacement) {
	if (visibility.Restricts()) {
		replacements.push_back(replacement.Copy());
	}
}

bool HiddenNames::NamesRenamed(const ErrorData &error) const {
	for (auto &names : renamed) {
		if (StringUtil::Contains(error.RawMessage(), names.first)) {
			return true;
		}
	}
	return false;
}

//! A catalog error that a lookup raised, as RebuildHidden reads it
struct LookupError {
	//! The kind of name that looked the entry up
	CatalogType kind;
	//! The last part of the name
	string name;
	//! Whether the lookups that hide entries raised it (it has no position), or else DuckDB, for a missing entry
	bool hidden;
	optional_idx position;
};

namespace {

//! The error as a lookup error, or nothing for another error
optional<LookupError> ReadLookupError(const ErrorData &error) {
	namespace ErrorInfo = UpstreamCompat::ErrorInfo;
	auto &extra_info = error.ExtraInfo();
	auto subtype = extra_info.find(ErrorInfo::SUBTYPE);
	auto name = extra_info.find(ErrorInfo::NAME);
	auto type = extra_info.find(ErrorInfo::TYPE);
	if (subtype == extra_info.end() || name == extra_info.end() || type == extra_info.end()) {
		return optional<LookupError>();
	}
	bool hidden = HiddenLookups::IsHiddenEntryError(error);
	if (!hidden && subtype->second != ErrorInfo::MISSING_ENTRY) {
		return optional<LookupError>();
	}
	auto entry_type = UpstreamCompat::CatalogTypeOfName(type->second);
	if (!entry_type) {
		return optional<LookupError>();
	}
	return LookupError {ReferenceKind(*entry_type), name->second, hidden, Position(extra_info)};
}

} // namespace

//! A name, in the statement or in a table reference that a table function replaced itself with, that hides something
struct HiddenNames::HiddenReference {
	QualifiedName name;
	QueryLocation location;
	HiddenName hidden;
	//! Whether it is in a replacement
	bool in_replacement;
	optional_ptr<AtClause> at_clause;
};

optional<HiddenNames::HiddenReference> HiddenNames::FindHiddenReference(SQLStatement &statement,
                                                                        const LookupError &lookup) const {
	optional<HiddenReference> result;
	auto match = [&](StatementName &reference, bool in_replacement) {
		// once found, the rest of the statement is only walked through
		if (result || ReferenceKind(reference.type) != lookup.kind) {
			return false;
		}
		bool same = !lookup.hidden && lookup.position.IsValid()
		                ? reference.location.offset == lookup.position.GetIndex()
		                : StringUtil::CIEquals(reference.name.Name().GetIdentifierName(), lookup.name);
		if (!same) {
			return false;
		}
		optional<HiddenName> found;
		try {
			found =
			    HiddenLookups::Find(visibility, reference.name, reference.type, reference.schema, reference.at_clause);
		} catch (std::exception &ex) {
			if (PolicyError::IsUnrecoverable(ErrorData(ex))) {
				throw;
			}
			// a name that can't be resolved is not the one whose lookup failed
			return false;
		}
		// the error of a renamed name is already the error of a missing one (the replacements are bound as they are:
		// none was renamed), and a missing entry of a visible schema is missing
		bool was_renamed = !in_replacement && RenamedComponent(reference, found).IsValid();
		if (!found || was_renamed || (!lookup.hidden && found->part == HiddenPart::ENTRY)) {
			return false;
		}
		result = HiddenReference {reference.name, reference.location, *found, in_replacement, reference.at_clause};
		return false;
	};
	StatementNames::Visit(statement, [&](StatementName &reference) { return match(reference, false); });
	for (auto &replacement : replacements) {
		StatementNames::Visit(*replacement, [&](StatementName &reference) { return match(reference, true); });
	}
	return result;
}

//! The error of a name that the statement doesn't rename, for an error that its lookup raised: the lookups that hide
//! entries raise a marked error, and a lookup in a hidden schema raises the error of a missing entry. Nothing for
//! another error. A marked error has no position, so its reference is the first, in the order of the statement, with
//! its kind and last name
optional<ErrorData> HiddenNames::RebuildHidden(SQLStatement &statement, const ErrorData &error) const {
	auto lookup = ReadLookupError(error);
	if (!lookup) {
		if (!HiddenLookups::IsHiddenEntryError(error)) {
			return optional<ErrorData>();
		}
		// the marked error of an entry of a kind that isn't looked up by name: the error of a missing entry
		auto unmarked = error.ExtraInfo();
		unmarked[UpstreamCompat::ErrorInfo::SUBTYPE] = UpstreamCompat::ErrorInfo::MISSING_ENTRY;
		return ErrorData(CatalogException(unmarked, error.RawMessage()));
	}
	auto reference = FindHiddenReference(statement, *lookup);
	if (reference) {
		auto location = reference->location;
		if (reference->in_replacement && lookup->position.IsValid() &&
		    CallsTableMacroAt(visibility.GetContext(), statement, lookup->position.GetIndex())) {
			// the replacement was bound in the body of a table macro: the error has the location of its call
			location = Location(error.ExtraInfo());
		}
		return ErrorData(
		    MissingEntry(visibility, lookup->kind, reference->name, reference->hidden, location, reference->at_clause));
	}
	if (lookup->hidden) {
		// not named in the statement (the body of a view, nextval): the error of a missing entry, without a position
		return ErrorData(
		    CatalogException::MissingEntry(lookup->kind, Identifier(lookup->name), string(), QueryErrorContext()));
	}
	return optional<ErrorData>();
}

optional<ErrorData> HiddenNames::Rewrite(SQLStatement &statement, const ErrorData &error) const {
	if (PolicyError::IsUnrecoverable(error)) {
		return optional<ErrorData>();
	}
	auto restored = HiddenRenames::Restore(error, renamed);
	if (restored.Type() == ExceptionType::CATALOG) {
		auto rebuilt = RebuildHidden(statement, restored);
		if (rebuilt) {
			return rebuilt;
		}
		auto without_suggestions = WithoutSuggestions(restored);
		if (without_suggestions) {
			return without_suggestions;
		}
	}
	if (restored.RawMessage() == error.RawMessage() && restored.ExtraInfo() == error.ExtraInfo()) {
		return optional<ErrorData>();
	}
	return restored;
}

CatalogException HiddenNames::MissingEntry(Visibility &visibility, CatalogType type, const QualifiedName &written,
                                           const HiddenName &hidden, QueryLocation location,
                                           optional_ptr<AtClause> at_clause) {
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
		try {
			bound = UpstreamCompat::BindAtClause(context, *at_clause);
		} catch (std::exception &ex) {
			if (PolicyError::IsUnrecoverable(ErrorData(ex))) {
				throw;
			}
		}
		if (bound) {
			return CatalogException::MissingEntry(
			    EntryLookupInfo(type, QualifiedName(written.Name()), bound.get(), QueryErrorContext(location)),
			    string());
		}
	}
	return CatalogException::MissingEntry(type, written.Name(), string(), QueryErrorContext(location));
}

} // namespace duckdb
