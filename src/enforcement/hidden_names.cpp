#include "hidden_names.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/exception/catalog_exception.hpp"
#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/parser/parsed_data/create_info.hpp"
#include "duckdb/parser/query_error_context.hpp"
#include "duckdb/parser/tableref.hpp"
#include "policy_errors.hpp"
#include "statement_names.hpp"
#include "upstream_compat.hpp"

namespace duckdb {

HiddenNamesState::HiddenNamesState() = default;
HiddenNamesState::~HiddenNamesState() = default;

namespace HiddenNames {

namespace {

//! A name that no entry has, for the hidden name `name`: in capitals when it has capitals, so that DuckDB writes both
//! alike
string MissingName(const string &name, idx_t index) {
	auto missing = "access_policies_missing_" + to_string(index) + "_";
	if (StringUtil::Lower(name) != name) {
		missing = StringUtil::Upper(missing);
	}
	return missing;
}

string Restore(string text, const vector<pair<string, string>> &renamed) {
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

//! The kind of name that an error for a missing entry of the type named `type_name` ("Table", "Macro Function", ...)
//! comes from
optional<CatalogType> ErrorReferenceKind(const string &type_name) {
	static constexpr CatalogType TYPES[] = {CatalogType::TABLE_ENTRY,
	                                        CatalogType::VIEW_ENTRY,
	                                        CatalogType::SCALAR_FUNCTION_ENTRY,
	                                        CatalogType::MACRO_ENTRY,
	                                        CatalogType::AGGREGATE_FUNCTION_ENTRY,
	                                        CatalogType::TABLE_FUNCTION_ENTRY,
	                                        CatalogType::TABLE_MACRO_ENTRY,
	                                        CatalogType::TYPE_ENTRY};
	for (auto type : TYPES) {
		if (CatalogTypeToString(type) == type_name) {
			return ReferenceKind(type);
		}
	}
	return optional<CatalogType>();
}

optional_idx Position(const unordered_map<string, string> &extra_info) {
	auto position = extra_info.find("position");
	if (position == extra_info.end()) {
		return optional_idx();
	}
	uint64_t result;
	if (!TryCast::Operation(string_t(position->second), result, true)) {
		return optional_idx();
	}
	return result;
}

//! The error of a name that the statement doesn't rename, for an error that its lookup raised: the lookups that hide
//! entries raise a marked error, and a lookup in a hidden schema raises the error of a missing entry. Nothing for
//! another error
optional<ErrorData> RebuildHidden(ClientContext &context, Visibility &visibility, SQLStatement &statement,
                                  const HiddenNamesState &state, const ErrorData &error) {
	auto &extra_info = error.ExtraInfo();
	auto subtype = extra_info.find("error_subtype");
	auto name = extra_info.find("name");
	auto type = extra_info.find("type");
	if (subtype == extra_info.end() || name == extra_info.end() || type == extra_info.end()) {
		return optional<ErrorData>();
	}
	bool hidden = VisibilityLookups::IsHiddenEntryError(error);
	bool missing = subtype->second == "MISSING_ENTRY";
	if (!hidden && !missing) {
		return optional<ErrorData>();
	}
	auto kind = ErrorReferenceKind(type->second);
	auto position = Position(extra_info);
	optional<ErrorData> result;
	// the table references that table functions replace themselves with are bound as they are: none was renamed
	bool in_replacements = false;
	auto rebuild = [&](StatementName &reference) {
		if (result || !kind || ReferenceKind(reference.type) != *kind) {
			return false;
		}
		bool same = missing && position.IsValid()
		                ? reference.location.offset == position.GetIndex()
		                : StringUtil::CIEquals(reference.name.Name().GetIdentifierName(), name->second);
		if (!same) {
			return false;
		}
		optional<HiddenName> found;
		try {
			found =
			    VisibilityLookups::FindHidden(context, visibility, reference.name, reference.type, reference.schema);
		} catch (std::exception &ex) {
			if (PolicyError::IsUnrecoverable(ErrorData(ex))) {
				throw;
			}
			// a name that can't be resolved is not the one whose lookup failed
			return false;
		}
		// the error of a renamed name is already the error of a missing one, and a missing entry of a visible schema
		// is missing
		bool renamed = !in_replacements && RenamedComponent(reference, found).IsValid();
		if (!found || renamed || (missing && found->part == HiddenPart::ENTRY)) {
			return false;
		}
		result = ErrorData(MissingEntry(context, visibility, *kind, reference.name, *found, reference.location));
		return false;
	};
	StatementNames::Visit(statement, rebuild);
	in_replacements = true;
	for (auto &replacement : state.replacements) {
		StatementNames::Visit(*replacement, rebuild);
	}
	if (!result && hidden) {
		// not named in the statement (the body of a view, nextval): the error of a missing entry, without a position
		if (kind) {
			return ErrorData(
			    CatalogException::MissingEntry(*kind, Identifier(name->second), string(), QueryErrorContext()));
		}
		auto unmarked = extra_info;
		unmarked["error_subtype"] = "MISSING_ENTRY";
		return ErrorData(CatalogException(unmarked, error.RawMessage()));
	}
	return result;
}

//! The catalog error without its suggestions, or nothing when it has none
optional<ErrorData> WithoutSuggestions(const ErrorData &error) {
	auto &extra_info = error.ExtraInfo();
	auto message = UpstreamCompat::WithoutSuggestions(error.RawMessage());
	if (message == error.RawMessage() && extra_info.find("candidates") == extra_info.end()) {
		return optional<ErrorData>();
	}
	auto without_candidates = extra_info;
	without_candidates.erase("candidates");
	return ErrorData(CatalogException(without_candidates, message));
}

} // namespace

void Rename(ClientContext &context, Visibility &visibility, SQLStatement &statement, HiddenNamesState &state) {
	// once the target of DROP or ALTER ... IF EXISTS is missing, the statement does nothing, whatever else it names
	bool does_nothing = false;
	bool renamed = false;
	StatementNames::Visit(statement, [&](StatementName &name) {
		if (!name.replaceable) {
			return false;
		}
		auto hidden = VisibilityLookups::FindHidden(context, visibility, name.name, name.type, name.schema);
		auto component = RenamedComponent(name, hidden);
		if (!component.IsValid()) {
			return false;
		}
		auto path = name.name.Path();
		auto &part = path[component.GetIndex()];
		auto missing = MissingName(part.GetIdentifierName(), state.renamed.size());
		state.renamed.emplace_back(missing, part.GetIdentifierName());
		part = Identifier(missing);
		name.name = QualifiedName::FromPath(std::move(path));
		if (name.missing_ok) {
			does_nothing = true;
		} else {
			renamed = true;
		}
		return true;
	});
	state.must_fail = renamed && !does_nothing;
}

ErrorData Restore(const ErrorData &error, const vector<pair<string, string>> &renamed) {
	if (renamed.empty()) {
		return error;
	}
	auto extra_info = error.ExtraInfo();
	for (auto &entry : extra_info) {
		entry.second = Restore(entry.second, renamed);
	}
	return ErrorData(Exception(extra_info, error.Type(), Restore(error.RawMessage(), renamed)));
}

optional<ErrorData> Rewrite(ClientContext &context, Visibility &visibility, SQLStatement &statement,
                            const HiddenNamesState &state, const ErrorData &error) {
	if (PolicyError::IsUnrecoverable(error)) {
		return optional<ErrorData>();
	}
	auto restored = Restore(error, state.renamed);
	if (restored.Type() == ExceptionType::CATALOG) {
		auto rebuilt = RebuildHidden(context, visibility, statement, state, restored);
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

CatalogException MissingEntry(ClientContext &context, Visibility &visibility, CatalogType type,
                              const QualifiedName &written, const HiddenName &hidden, QueryLocation location) {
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
	return CatalogException::MissingEntry(type, written.Name(), string(), QueryErrorContext(location));
}

} // namespace HiddenNames

} // namespace duckdb
