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

enum class FunctionKind : uint8_t { TABLE, PRAGMA, SCALAR };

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

//! How a catalog listing keeps the rows of visible objects
struct ListingRule {
	//! The objects that a row names; it is kept when all of them are visible. A NULL schema or name is the absence of
	//! the object (a constraint without a referenced table)
	vector<ListingNames> names;
	//! The column with the oid of the schema of the row. A schema nested in another one is listed with its own name
	//! only, so its oid is what tells it apart from a top-level schema of the same name
	const char *schema_oid = nullptr;
	//! Columns with the oids of the entries a row names, when it names them by oid only
	vector<const char *> entry_oids;
	//! A column that is true for built-in entries, listed in every catalog: they are kept in visible catalogs
	const char *internal = nullptr;
	//! A column with the oids of the types, which duckdb_types() gives to a built-in type in the first catalog that
	//! lists it: they are given again over the visible rows, from the type of each row in `logical_type`
	const char *type_oid = nullptr;
	const char *logical_type = nullptr;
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
	//! Its first argument is the name of a type, which the function looks up outside the binder of the statement
	TYPE_ARGUMENT,
	//! Its first argument is the name of a sequence, which the function resolves from a string, with the binder that
	//! binds it: not always the one of the statement
	SEQUENCE_ARGUMENT,
	//! Refused when `visible` is set: a table function, or a scalar one (before it resolves its types and binds)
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

class FunctionRules {
public:
	//! The rule of a function. A table or pragma function without one is refused; a scalar function without one is
	//! allowed, as scalar functions compute from their arguments, except the few that have a rule
	static const FunctionRule &RuleFor(FunctionKind kind, const string &name);
	//! Throws when a call to the function is refused, is given a closed path, or (with `visible`) is given a hidden
	//! table or catalog. Table functions are checked before they bind, because file readers read the file while they
	//! bind, and their errors may quote what they read. Pragmas that expand to SQL never get here: their SQL is
	//! checked like any statement
	static void Check(EnforcementContext &enforcement, FunctionKind kind, const string &name,
	                  const vector<Value> &inputs, const named_argument_map_t &named_parameters);
	//! Before a scalar function with a rule resolves its types, which it does before it binds, and where it may
	//! already look up what it is given (index_key): throws when a call to the function is refused
	static void CheckScalarTypes(EnforcementContext &enforcement, const string &name);
	//! Before a scalar function with a rule binds
	static void CheckScalar(EnforcementContext &enforcement, BindScalarFunctionInput &input);
	//! After the scan of a table function in `slot` binds: Check, then (with `visible`) a catalog listing keeps the
	//! rows of visible objects only
	static void CheckScan(EnforcementContext &enforcement, Binder &binder, unique_ptr<LogicalOperator> &slot);
	//! Before a table function binds, with `visible`: a table name it is given that DuckDB finds ambiguous with a
	//! hidden catalog or schema is rewritten into the name the session resolves it to
	static void ResolveArguments(EnforcementContext &enforcement, const string &name, vector<Value> &inputs);
	//! The names of the scalar functions that have a rule, whose binds are checked
	static vector<string> ScalarFunctionsWithRules();
	//! Registers access_policies_function_rules()
	static void Register(ExtensionLoader &loader);
};

} // namespace duckdb
