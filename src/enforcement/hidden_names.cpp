#include "hidden_names.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry_retriever.hpp"
#include "duckdb/common/exception/catalog_exception.hpp"
#include "duckdb/parser/tableref/at_clause.hpp"
#include "duckdb/planner/binder.hpp"
#include "own_setting.hpp"
#include "policy_errors.hpp"
#include "statement_names.hpp"
#include "upstream_compat.hpp"
#include "visibility.hpp"

namespace duckdb {

RenamedStatement HiddenNames::Rename(SQLStatement &statement) {
	RenamedStatement result;
	auto rename = [&](StatementName &name) {
		auto name_result = HiddenRenames::Rename(visibility, name, renamed);
		if (name_result.replaced) {
			result.renamed.push_back(renamed.back());
		} else if (name.at_clause && name_result.hidden) {
			result.hidden_at_snapshot.insert(StringUtil::Lower(name.name.Name().GetIdentifierName()));
		}
		return name_result.changed;
	};
	StatementNames::Visit(statement, rename,
	                      [&](ShowRef &show) { return OwnSetting::HideInShow(visibility.GetContext(), show); });
	return result;
}

void HiddenNames::AddReplacement(TableRef &replacement) {
	if (visibility.Restricts()) {
		StatementNames::Visit(replacement,
		                      [&](StatementName &name) { return HiddenRenames::Disambiguate(visibility, name); });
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

//===--------------------------------------------------------------------===//
// The errors of the names that are not renamed
//===--------------------------------------------------------------------===//
namespace {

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

//! A catalog error that a lookup raised
struct LookupError {
	//! The kind of name that looked the entry up
	CatalogType kind;
	//! The last part of the name
	string name;
	//! Whether the lookups that hide entries raised it (it has no position), or else DuckDB, for a missing entry
	bool hidden;
	optional_idx position;
};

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
	return LookupError {ReferenceKind(*entry_type), name->second, hidden, UpstreamCompat::ErrorPosition(error)};
}

//! Whether the lookup of the name may be the one that raised the error: one of its kind, at its position, or with its
//! last name when it has no position (an error of the lookups that hide entries)
bool MayHaveRaised(const StatementName &reference, const LookupError &lookup) {
	if (ReferenceKind(reference.type) != lookup.kind) {
		return false;
	}
	return !lookup.hidden && lookup.position.IsValid()
	           ? reference.location.offset == lookup.position.GetIndex()
	           : StringUtil::CIEquals(reference.name.Name().GetIdentifierName(), lookup.name);
}

//! A name, in the statement or in a table reference that a table function replaced itself with, that hides something
struct HiddenReference {
	QualifiedName name;
	QueryLocation location;
	HiddenName hidden;
	//! Whether it is in a replacement
	bool in_replacement;
	optional_ptr<AtClause> at_clause;
};

//! The first name, in the statement and then in its replacements, that the error of the lookup is about, and that
//! hides something the statement didn't rename
optional<HiddenReference> FindHiddenReference(Visibility &visibility, SQLStatement &statement,
                                              const vector<unique_ptr<TableRef>> &replacements,
                                              const unordered_set<idx_t> &renamed_at, const LookupError &lookup) {
	optional<HiddenReference> result;
	auto match = [&](StatementName &reference, bool in_replacement) {
		// once found, the rest of the statement is only walked through
		if (result || !MayHaveRaised(reference, lookup)) {
			return false;
		}
		ClassifiedName classified;
		auto unresolved = PolicyError::Catch([&]() { classified = HiddenRenames::Classify(visibility, reference); });
		auto &found = classified.hidden;
		// a name that can't be resolved is not the one whose lookup failed. The error of a renamed name is already
		// the error of a missing one (the replacements are bound as they are: none was renamed; the statement is
		// the one written, where RenameHidden left no trace), and a missing entry of a visible schema is missing
		bool was_renamed =
		    !in_replacement && (classified.replaced_part.IsValid() || renamed_at.count(reference.location.offset));
		if (unresolved.HasError() || !found || was_renamed || (!lookup.hidden && found->part == HiddenPart::ENTRY)) {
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

//! Whether `position` is where the statement calls a table macro. Mirrors DuckDB (Binder::Bind(TableFunctionRef &),
//! bind_table_function.cpp), which gives every error raised while it binds the body of a table macro the location of
//! the call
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

//! The error of a name that the statement doesn't rename, for an error that its lookup raised: the lookups that hide
//! entries raise a marked error, and a lookup in a hidden schema raises the error of a missing entry. Nothing for
//! another error. A marked error has no position, so its reference is the first, in the order of the statement, with
//! its kind and last name
optional<ErrorData> RebuildHidden(Visibility &visibility, SQLStatement &statement,
                                  const vector<unique_ptr<TableRef>> &replacements,
                                  const unordered_set<idx_t> &renamed_at, const ErrorData &error) {
	auto lookup = ReadLookupError(error);
	if (!lookup) {
		if (!HiddenLookups::IsHiddenEntryError(error)) {
			return optional<ErrorData>();
		}
		// the marked error of an entry of a kind that isn't looked up by name: the error of a missing entry
		return ErrorData(HiddenLookups::Unmarked(error));
	}
	auto reference = FindHiddenReference(visibility, statement, replacements, renamed_at, *lookup);
	if (reference) {
		auto location = reference->location;
		if (reference->in_replacement && lookup->position.IsValid() &&
		    CallsTableMacroAt(visibility.GetContext(), statement, lookup->position.GetIndex())) {
			// the replacement was bound in the body of a table macro: the error has the location of its call
			location = UpstreamCompat::ErrorLocation(error);
		}
		return ErrorData(HiddenLookups::MissingEntry(visibility, lookup->kind, reference->name, reference->hidden,
		                                             location, reference->at_clause));
	}
	if (lookup->hidden) {
		// not named in the statement (the body of a view, nextval): the error of a missing entry, without a position
		return ErrorData(HiddenLookups::MissingUnwritten(error, lookup->kind, lookup->name));
	}
	return optional<ErrorData>();
}

} // namespace

bool HiddenNames::RenameHidden(SQLStatement &statement, const ErrorData &error) {
	auto lookup = ReadLookupError(error);
	if (!lookup) {
		return false;
	}
	bool replaced = false;
	StatementNames::Visit(statement, [&](StatementName &reference) {
		if (replaced || !MayHaveRaised(reference, *lookup)) {
			return false;
		}
		// DuckDB binds the name, so it is replaced whatever its scope: the statement fails on it, and stores nothing
		reference.replaceable = true;
		// a name that can't be resolved is not the one whose lookup failed
		PolicyError::Catch([&]() { replaced = HiddenRenames::Rename(visibility, reference, renamed).replaced; });
		if (replaced && reference.location.IsValid()) {
			renamed_at.insert(reference.location.offset);
		}
		return replaced;
	});
	return replaced;
}

optional<ErrorData> HiddenNames::Rewrite(SQLStatement &statement, const ErrorData &error) const {
	if (PolicyError::IsUnrecoverable(error)) {
		return optional<ErrorData>();
	}
	auto restored = HiddenRenames::Restore(error, renamed);
	if (restored.Type() == ExceptionType::CATALOG) {
		auto rebuilt = RebuildHidden(visibility, statement, replacements, renamed_at, restored);
		if (rebuilt) {
			return rebuilt;
		}
	}
	auto without_suggestions = UpstreamCompat::WithoutSuggestions(restored);
	if (without_suggestions) {
		return without_suggestions;
	}
	if (restored.RawMessage() == error.RawMessage() && restored.ExtraInfo() == error.ExtraInfo()) {
		return optional<ErrorData>();
	}
	return restored;
}

} // namespace duckdb
