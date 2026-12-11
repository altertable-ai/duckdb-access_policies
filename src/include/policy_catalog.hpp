//===----------------------------------------------------------------------===//
//                         access_policies
//
// policy_catalog.hpp
//
// What the SQL of a policy may use from the catalog: tables, and built-in functions, macros, types and collations, and
// only functions whose value the user of the connection cannot change, through the session or by calling them again.
// Views are refused. The rules are checked on the names a policy writes when the policy is created, and on every entry
// that binding a policy resolves: built-in macros resolve the names in their bodies through the session, where a macro
// the user creates could stand in for a built-in function, and so would views, for tables too.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/common/optional.hpp"

namespace duckdb {

class Binder;
class CatalogEntry;

class PolicyCatalog {
public:
	//! Why a policy may not use the entry ("cannot call random: ..."), or nothing when it may
	static optional<string> Refusal(CatalogEntry &entry);
	//! Makes the binder, and the binders it creates, refuse the entries that `policy` (e.g. `mask "pii"`) may not use
	static void Restrict(Binder &binder, const string &policy);
};

} // namespace duckdb
