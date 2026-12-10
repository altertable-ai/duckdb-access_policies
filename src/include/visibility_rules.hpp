//===----------------------------------------------------------------------===//
//                         access_policies
//
// visibility_rules.hpp
//
// How `visible` applies to each table function. Catalog listings (duckdb_tables, ...) keep the rows of visible
// objects; functions that take the name of a table or of a catalog fail on a hidden one as on a missing one; functions
// that would tell about hidden objects are refused; the others name no catalog object. Every table function that
// function_rules.hpp allows has a rule here, and access_policies_function_rules() lists it.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "visibility.hpp"

namespace duckdb {

class Binder;
class LogicalOperator;

enum class VisibilityRuleKind : uint8_t {
	//! The function names no catalog object
	UNAFFECTED,
	//! A catalog listing: it keeps the rows of visible objects
	LISTING,
	//! An argument is the name of a table, which the function looks up outside the binder
	NAME_ARGUMENT,
	//! An argument is the name of a catalog
	CATALOG_ARGUMENT,
	//! Refused when `visible` is set
	REFUSED
};

//! The columns of a listing that name an object: its catalog, and its schema and name when the object has them
struct ListingNames {
	const char *catalog;
	const char *schema;
	const char *name;
};

struct VisibilityRule {
	VisibilityRuleKind kind;
	//! LISTING: the objects that a row names; it is kept when all of them are visible. A NULL schema or name is the
	//! absence of the object (a constraint without a referenced table)
	vector<ListingNames> names;
	//! LISTING: the column with the oid of the schema of the row. A schema nested in another one is listed with its
	//! own name only, so its oid is what tells it apart from a top-level schema of the same name
	const char *schema_oid = nullptr;
	//! LISTING: columns with the oids of the entries a row names, when it names them by oid only
	vector<const char *> entry_oids;
	//! LISTING: a column that is true for built-in entries, listed in every catalog: they are kept in visible catalogs
	const char *internal = nullptr;
	//! LISTING: a column with the oids of the types, which duckdb_types() gives to a built-in type in the first catalog
	//! that lists it: they are given again over the visible rows
	const char *type_oid = nullptr;
	//! NAME_ARGUMENT, CATALOG_ARGUMENT: the index of the argument
	idx_t argument = 0;
	//! CATALOG_ARGUMENT: the function is refused unless the whole catalog is visible, for the reason given
	bool whole_catalog = false;
	//! REFUSED, and CATALOG_ARGUMENT with whole_catalog: why
	const char *reason = nullptr;
	//! CATALOG_ARGUMENT: throws the error of the function for a catalog that is not attached
	void (*missing_catalog)(const string &name) = nullptr;
	//! LISTING: a column with the name of a setting: the row of the policies' own setting is dropped
	const char *setting = nullptr;
};

class VisibilityRules {
public:
	//! The rule of a table function, or nullptr when it has none (then it is refused when `visible` is set)
	static optional_ptr<const VisibilityRule> RuleFor(const string &function);
	//! The name of a kind of rule, as access_policies_function_rules() lists it
	static const char *KindName(VisibilityRuleKind kind);
	//! Before the function binds: refuses REFUSED functions and functions without a rule, and fails on a hidden
	//! table or catalog argument as the function does on a missing one
	static void Check(ClientContext &context, Visibility &visibility, const string &function,
	                  const vector<Value> &inputs);
	//! After the scan of a listing binds: puts it in a secure view that keeps the rows of visible objects. Returns
	//! whether the scan was a listing
	static bool ProtectListing(Binder &binder, Visibility &visibility, unique_ptr<LogicalOperator> &slot);
	//! The scalar functions whose bind is checked with `visible`: current_setting
	static const vector<string> &CheckedScalarFunctions();
	//! Before a checked scalar function binds: current_setting() of the policies' own setting fails as for an unknown
	//! setting
	static void CheckScalar(BindScalarFunctionInput &input);
};

} // namespace duckdb
