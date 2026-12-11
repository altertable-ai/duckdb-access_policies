//===----------------------------------------------------------------------===//
//                         access_policies
//
// function_rules.hpp
//
// How each table and pragma function is treated in a connection with policies. Every function of a build has a rule,
// and a function without one is refused, so that a function added by DuckDB or by an extension is refused until it is
// known to be safe. Functions that read or write files are allowed, but none of their arguments may be a closed path
// (see path_guard.hpp). Each allowed table function also says how `visible` applies to it.
// access_policies_function_rules() lists the rules.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/common/named_parameter_map.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

namespace duckdb {

class Binder;
struct EnforcementContext;
class LogicalOperator;

namespace UpstreamCompat {
enum class CatalogFunctionError : uint8_t;
} // namespace UpstreamCompat

enum class FunctionAccess : uint8_t {
	//! Refused, with a reason
	REFUSED,
	//! Allowed: it opens no file, so its arguments are not checked
	ALLOWED,
	//! Allowed, but none of its arguments may be a closed path
	CHECK_PATHS
};

//! The columns of a listing that name an object: its catalog, and its schema and name when the object has them
struct ListingNames {
	const char *catalog;
	const char *schema;
	const char *name;
};

//! The columns of duckdb_types() that tell its built-in types, which it lists in every catalog
struct BuiltInTypeColumns {
	//! True for a built-in type: its rows are kept in visible catalogs
	const char *internal;
	//! The oid of the type, which the function gives to a built-in type in the first catalog that lists it: the oids
	//! are given again over the visible rows, from the type of each row in `logical_type`
	const char *oid;
	const char *logical_type;
};

//! How a catalog listing keeps the rows of visible objects
struct ListingRule {
	//! The objects that a row names; it is kept when all of them are visible. A NULL schema or name is the absence of
	//! the object (a constraint without a referenced table)
	vector<ListingNames> names;
	//! The column with the oid of the schema of the row. A schema nested in another one is listed with its own name
	//! only, so its oid is what tells it apart from a top-level schema of the same name
	const char *schema_oid = nullptr;
	//! duckdb_dependencies(): the columns with the oids of the entries a row names, which it names by oid only
	vector<const char *> entry_oids;
	//! duckdb_types(): the columns of its built-in types
	optional<BuiltInTypeColumns> built_in_types;
};

enum class VisibleRuleKind : uint8_t {
	//! The function names no catalog object
	UNAFFECTED,
	//! A catalog listing: it keeps the rows of visible objects
	LISTING,
	//! It reads settings: the policies' own setting is hidden, as an unknown one
	OWN_SETTING,
	//! Its first argument is the name of a table, which the function looks up outside the binder
	NAME_ARGUMENT,
	//! Its first argument is the name of a catalog
	CATALOG_ARGUMENT,
	//! Mirrors DuckDB (make_type, type_functions.cpp): its first argument, a constant string, is the name of a type,
	//! which the function looks up outside the binder of the statement
	TYPE_ARGUMENT,
	//! Mirrors DuckDB (nextval, currval, setval, nextval.cpp): its first argument, a constant string, is the name of a
	//! sequence, which the function resolves with the binder that binds it: not always the one of the statement
	SEQUENCE_ARGUMENT,
	//! Refused when `visible` is set
	REFUSED
};

//! How `visible` applies to an allowed function
struct VisibleRule {
	VisibleRuleKind kind = VisibleRuleKind::UNAFFECTED;
	//! LISTING
	ListingRule listing;
	//! REFUSED: why
	const char *refusal = nullptr;
	//! CATALOG_ARGUMENT: the error the function raises for a catalog that doesn't exist (DuckDB's or DuckLake's)
	UpstreamCompat::CatalogFunctionError catalog_error {};
	//! CATALOG_ARGUMENT: when set, the function names the schemas and tables of the catalog, and is refused for this
	//! reason unless the whole catalog is visible
	const char *whole_catalog_reason = nullptr;
};

struct FunctionRule {
	FunctionAccess access;
	//! Why the function is refused
	const char *reason = nullptr;
	//! For an allowed function: how `visible` applies to it
	VisibleRule visible;
};

//! The checks of a function, by where DuckDB calls them. Each one throws when a call to the function is refused (a
//! table or pragma function without a rule is; a scalar function without one is allowed, as scalar functions compute
//! from their arguments, except the few that have a rule), or is given a closed path
class FunctionRules {
public:
	//! Before a table function binds, because file readers read the file while they bind, and their errors may quote
	//! what they read. With `visible`, a hidden table or catalog it is given fails as a missing one, and a table name
	//! that DuckDB finds ambiguous with a hidden catalog or schema is rewritten, in `inputs`, into the name the
	//! session resolves it to
	static void CheckTableBind(EnforcementContext &enforcement, const string &name, vector<Value> &inputs,
	                           const named_argument_map_t &named_parameters);
	//! After the scan of a table function in `slot` binds: checked as before it binds, then (with `visible`) a
	//! catalog listing keeps the rows of visible objects only
	static void CheckScan(EnforcementContext &enforcement, Binder &binder, unique_ptr<LogicalOperator> &slot);
	//! A pragma function. Pragmas that expand to SQL never get here: their SQL is checked like any statement
	static void CheckPragma(EnforcementContext &enforcement, const string &name, const vector<Value> &parameters,
	                        const named_argument_map_t &named_parameters);
	//! Before a scalar function with a rule resolves its types, which it does before it binds, and where it may
	//! already look up what it is given (index_key)
	static void CheckScalarTypes(EnforcementContext &enforcement, const string &name);
	//! Before a scalar function with a rule binds. With `visible`, the name of a hidden object it is given fails as
	//! the name of a missing one
	static void CheckScalarBind(EnforcementContext &enforcement, BindScalarFunctionInput &input);
	//! The names of the scalar functions that have a rule, whose binds are checked
	static vector<string> ScalarFunctionsWithRules();
	//! Registers access_policies_function_rules()
	static void Register(ExtensionLoader &loader);
};

} // namespace duckdb
