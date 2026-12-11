#include "hidden_names.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry_retriever.hpp"
#include "duckdb/common/exception/catalog_exception.hpp"
#include "duckdb/parser/parsed_data/create_info.hpp"
#include "duckdb/planner/binder.hpp"
#include "own_setting.hpp"
#include "policy_errors.hpp"
#include "upstream_compat.hpp"
#include "visibility.hpp"

namespace duckdb {

template <class VISIT>
void HiddenNames::RenameIn(NameScope scope, CatalogEntryRetriever &retriever, bool in_replacement,
                           RenamedStatement &result, VISIT visit) {
	auto rename = [&](StatementName &name) {
		if (name.scope != scope) {
			return false;
		}
		auto name_result = HiddenRenames::Rename(visibility, retriever, name, renamed);
		if (name_result.replaced) {
			result.renamed.push_back(renamed.back());
			bool defines_schema =
			    name.schema_form == SchemaNameForm::DROPPED || name.schema_form == SchemaNameForm::DEFINED;
			if (name.type == CatalogType::SCHEMA_ENTRY && defines_schema) {
				result.replaced_schema = renamed.back().second;
			}
		} else if (name_result.hidden) {
			if (name.at_clause) {
				result.hidden_at_snapshot.insert(StringUtil::Lower(name.name.Name().GetIdentifierName()));
			}
			unrenamed.push_back({name.type, name.name, name.location, *name_result.hidden,
			                     name.at_clause ? name.at_clause->Copy() : nullptr, in_replacement});
		}
		return name_result.changed;
	};
	visit(rename, [&](ShowRef &show) { return OwnSetting::HideInShow(visibility.GetContext(), show); });
}

RenamedStatement HiddenNames::Rename(SQLStatement &statement) {
	RenamedStatement result;
	unrenamed.clear();
	CatalogEntryRetriever session(visibility.GetContext());
	RenameIn(NameScope::SESSION, session, false, result,
	         [&](const StatementNameVisitor &rename, const ShowVisitor &hide_setting) {
		         StatementNames::Visit(statement, rename, hide_setting);
	         });
	return result;
}

void HiddenNames::RenameDefinition(SQLStatement &statement, CatalogEntryRetriever &definition,
                                   RenamedStatement &result) {
	// Rename hid the setting from the SHOW references
	RenameIn(
	    NameScope::DEFINITION, definition, false, result,
	    [&](const StatementNameVisitor &rename, const ShowVisitor &) { StatementNames::Visit(statement, rename); });
}

void HiddenNames::RenameReplacement(TableRef &replacement) {
	if (!visibility.Restricts()) {
		return;
	}
	RenamedStatement result;
	CatalogEntryRetriever session(visibility.GetContext());
	RenameIn(NameScope::SESSION, session, true, result,
	         [&](const StatementNameVisitor &rename, const ShowVisitor &hide_setting) {
		         StatementNames::Visit(replacement, rename, hide_setting);
	         });
}

void HiddenNames::RestoreStored(CreateInfo &info) const {
	if (renamed.empty()) {
		return;
	}
	StatementNames::VisitStored(info, [&](StatementName &name) {
		auto path = name.name.Path();
		bool restored = false;
		for (auto &part : path) {
			for (auto &names : renamed) {
				if (part.GetIdentifierName() == names.first) {
					part = Identifier(names.second);
					restored = true;
				}
			}
		}
		if (restored) {
			name.name = QualifiedName::FromPath(std::move(path));
		}
		return restored;
	});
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

//! Finds the name of something hidden, of a kind and a name, in what the statement doesn't write: the query of a view
//! and the body of a macro that it names, and those that they name in turn. DuckDB binds them as they are stored, and
//! locates the error of a missing name where the name is in what it stored
class StoredReference {
public:
	StoredReference(Visibility &visibility, CatalogType kind, const string &name)
	    : visibility(visibility), kind(kind), name(name) {
	}

	QueryLocation Find(SQLStatement &statement) {
		CatalogEntryRetriever session(visibility.GetContext());
		StatementNames::Visit(statement, [&](StatementName &written) {
			SearchStored(session, written);
			return false;
		});
		return location;
	}

private:
	optional_ptr<CatalogEntry> Lookup(CatalogEntryRetriever &retriever, const StatementName &named) {
		auto &context = visibility.GetContext();
		optional_ptr<CatalogEntry> entry;
		PolicyError::Catch([&]() {
			auto bound = Binder::BindTableName(retriever, named.name);
			if (bound.Catalog().empty() || Catalog::GetCatalogEntry(context, bound.Catalog())) {
				entry = retriever.GetEntry(EntryLookupInfo(HiddenLookups::LookupType(named.type), bound),
				                           OnEntryNotFound::RETURN_NULL);
			}
		});
		return entry;
	}

	bool IsHidden(CatalogEntryRetriever &retriever, const StatementName &named) {
		bool hidden = false;
		PolicyError::Catch(
		    [&]() { hidden = HiddenRenames::Classify(visibility, retriever, named).hidden.has_value(); });
		return hidden;
	}

	//! Searches what the entry of a name stores
	void SearchStored(CatalogEntryRetriever &retriever, const StatementName &named) {
		if (found) {
			return;
		}
		auto entry = Lookup(retriever, named);
		if (!entry || !visited.insert(*entry).second) {
			return;
		}
		bool is_view = entry->type == CatalogType::VIEW_ENTRY;
		if (!is_view && entry->type != CatalogType::MACRO_ENTRY && entry->type != CatalogType::TABLE_MACRO_ENTRY) {
			return;
		}
		// the query of a view resolves its names with the search path of the view, the body of a macro with that
		// of the statement that calls it
		CatalogEntryRetriever stored_names(visibility.GetContext());
		if (is_view) {
			stored_names.SetSearchPath(UpstreamCompat::ViewSearchPath(entry->ParentSchema()));
		}
		auto info = entry->GetInfo();
		StatementNames::VisitStored(*info, [&](StatementName &stored) {
			if (found) {
				return false;
			}
			if (ReferenceKind(stored.type) == kind &&
			    StringUtil::CIEquals(stored.name.Name().GetIdentifierName(), name) && IsHidden(stored_names, stored)) {
				found = true;
				location = stored.location;
			} else {
				SearchStored(stored_names, stored);
			}
			return false;
		});
	}

	Visibility &visibility;
	CatalogType kind;
	const string &name;
	reference_set_t<CatalogEntry> visited;
	bool found = false;
	QueryLocation location;
};

} // namespace

optional<ErrorData> HiddenNames::RebuildHidden(SQLStatement &statement, const ErrorData &error) const {
	namespace ErrorInfo = UpstreamCompat::ErrorInfo;
	if (!HiddenLookups::IsHiddenEntryError(error)) {
		return optional<ErrorData>();
	}
	auto &extra_info = error.ExtraInfo();
	auto name = extra_info.find(ErrorInfo::NAME);
	auto type = extra_info.find(ErrorInfo::TYPE);
	auto entry_type = name == extra_info.end() || type == extra_info.end()
	                      ? optional<CatalogType>()
	                      : UpstreamCompat::CatalogTypeOfName(type->second);
	if (!entry_type) {
		// an entry of a kind that isn't looked up by name: the error of a missing entry
		return ErrorData(HiddenLookups::Unmarked(error));
	}
	// the lookups have no position: the name is the first, in the order of the statement, that names something hidden
	// of that kind and name
	auto kind = ReferenceKind(*entry_type);
	for (auto &reference : unrenamed) {
		if (ReferenceKind(reference.type) != kind ||
		    !StringUtil::CIEquals(reference.name.Name().GetIdentifierName(), name->second)) {
			continue;
		}
		auto position = UpstreamCompat::ErrorPosition(error);
		bool in_table_macro = reference.in_replacement && position.IsValid() &&
		                      CallsTableMacroAt(visibility.GetContext(), statement, position.GetIndex());
		auto location = reference.location;
		if (!location.IsValid() || in_table_macro) {
			// DuckDB gave the error a location, as it gives one to the error of a missing entry: that of the table
			// function that binds a name without a location (DESCRIBE in query()), or of the call of the table macro
			// whose body binds the replacement
			location = UpstreamCompat::ErrorLocation(error);
		}
		return ErrorData(HiddenLookups::MissingEntry(visibility, HiddenLookups::LookupType(reference.type),
		                                             reference.name, reference.hidden, location,
		                                             reference.at_clause.get()));
	}
	// not written in the statement (the query of a view, the body of a macro, nextval): the error has the location
	// that DuckDB gave it (that of the call of a table macro), or the name has one in what stores it
	auto location = UpstreamCompat::ErrorLocation(error);
	if (!location.IsValid()) {
		location = StoredReference(visibility, kind, name->second).Find(statement);
	}
	return ErrorData(HiddenLookups::MissingUnwritten(error, kind, name->second, location));
}

optional<ErrorData> HiddenNames::Rewrite(SQLStatement &statement, const ErrorData &error) const {
	if (PolicyError::IsUnrecoverable(error)) {
		return optional<ErrorData>();
	}
	auto restored = HiddenRenames::Restore(error, renamed);
	auto rebuilt = RebuildHidden(statement, restored);
	if (rebuilt) {
		return rebuilt;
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
