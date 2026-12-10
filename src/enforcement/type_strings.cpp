#include "type_strings.hpp"

#include "duckdb/common/types/type_manager.hpp"
#include "duckdb/parser/column_list.hpp"
#include "duckdb/parser/expression/type_expression.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/query_error_context.hpp"
#include "duckdb/planner/binder.hpp"
#include "enforcement_context.hpp"
#include "hidden_names.hpp"
#include "policy_errors.hpp"
#include "session_state.hpp"
#include "statement_names.hpp"
#include "visibility.hpp"

namespace duckdb {

namespace {

using parse_type_t = LogicalType (*)(const string &, ClientContext &);

//! TypeManager::parse_function, which DuckDB keeps private and offers no other way to wrap: an explicit instantiation
//! may name a private member, and this one stops compiling if DuckDB renames it or changes its type
struct ParseFunctionMember {
	using type = parse_type_t TypeManager::*;
	friend type ParseFunction(ParseFunctionMember);
};
template <class TAG, typename TAG::type MEMBER>
struct PrivateMember {
	friend typename TAG::type ParseFunction(TAG) {
		return MEMBER;
	}
};
template struct PrivateMember<ParseFunctionMember, &TypeManager::parse_function>;

//! DuckDB's parse function: the same for every database of the process
atomic<parse_type_t> &OriginalParse() {
	static atomic<parse_type_t> original_parse {nullptr};
	return original_parse;
}

//! When the type that DuckDB parses from the string `type` names a hidden type, raises DuckDB's error for that type
//! missing
optional<LogicalType> FailOnHiddenTypeString(Visibility &visibility, const string &type) {
	auto &context = visibility.GetContext();
	// mirrors DuckDB: how a type string is parsed (TransformStringToUnboundType, type_manager.cpp). DuckDB raises its
	// own error for a string that isn't a type
	if (StringUtil::Lower(type) == "null") {
		return optional<LogicalType>();
	}
	LogicalType parsed;
	try {
		parsed = Parser(context).ParseColumnList("dummy " + type).GetColumn(LogicalIndex(0)).Type();
	} catch (std::exception &) {
		return optional<LogicalType>();
	}
	return TypeStrings::FailOnHiddenTypes(visibility, std::move(parsed));
}

} // namespace

namespace TypeStrings {

optional<LogicalType> FailOnHiddenTypes(Visibility &visibility, LogicalType parsed) {
	auto &context = visibility.GetContext();
	if (!parsed.IsUnbound()) {
		return optional<LogicalType>();
	}
	RenamedNames renamed;
	bool changed = false;
	StatementNames::Visit(parsed, [&](StatementName &name) {
		bool name_changed = HiddenRenames::Rename(visibility, name, renamed);
		changed = changed || name_changed;
		return name_changed;
	});
	if (renamed.empty()) {
		if (!changed) {
			return optional<LogicalType>();
		}
		// a name was rewritten into the visible one of a catalog and a schema of the same name: bound as DuckDB binds
		// the parsed type (ParseLogicalTypeInternal, type_manager.cpp)
		Binder::CreateBinder(context, nullptr)->BindLogicalType(parsed);
		return parsed;
	}
	// mirrors DuckDB: how the parsed type is bound (ParseLogicalTypeInternal, type_manager.cpp), which fails on the
	// first name that is missing, in its order, at its location in the parsed string
	try {
		Binder::CreateBinder(context, nullptr)->BindLogicalType(parsed);
	} catch (std::exception &ex) {
		ErrorData error(ex);
		if (PolicyError::IsUnrecoverable(error)) {
			throw;
		}
		HiddenRenames::Restore(error, renamed).Throw();
	}
	// a name that no entry has always fails to bind: fail closed if it didn't
	throw CatalogException::MissingEntry(CatalogType::TYPE_ENTRY, Identifier(renamed.front().second), string(),
	                                     QueryErrorContext());
}

void FailOnHiddenTypeName(Visibility &visibility, const string &name) {
	QualifiedName qualified_name;
	string error;
	if (!QualifiedName::TryParse(name, qualified_name, error)) {
		// DuckDB raises its own error for a string that isn't a name
		return;
	}
	auto type_name = qualified_name.Name();
	auto bound = FailOnHiddenTypes(visibility, LogicalType::UNBOUND(make_uniq<TypeExpression>(
	                                               std::move(qualified_name), vector<unique_ptr<ParsedExpression>>())));
	if (bound) {
		// the function binds the name as written, which DuckDB finds ambiguous with a hidden catalog or schema: it
		// fails closed, as for a missing type
		throw CatalogException::MissingEntry(CatalogType::TYPE_ENTRY, type_name, string(), QueryErrorContext());
	}
}

} // namespace TypeStrings

namespace {

LogicalType GuardedParse(const string &type, ClientContext &context) {
	auto enforcement = AccessPoliciesState::Enforcement(context);
	if (enforcement && enforcement->visibility.Restricts()) {
		auto bound = FailOnHiddenTypeString(enforcement->visibility, type);
		if (bound) {
			return *bound;
		}
	}
	return OriginalParse().load()(type, context);
}

} // namespace

namespace TypeStrings {

void WrapParsing(DatabaseInstance &db) {
	auto &parse_function = TypeManager::Get(db).*ParseFunction(ParseFunctionMember());
	if (parse_function == GuardedParse) {
		return;
	}
	D_ASSERT(!OriginalParse().load() || OriginalParse().load() == parse_function);
	OriginalParse() = parse_function;
	parse_function = GuardedParse;
}

} // namespace TypeStrings

} // namespace duckdb
