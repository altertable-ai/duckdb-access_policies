//===----------------------------------------------------------------------===//
//                         access_policies
//
// visibility_rules.hpp
//
// How `visible` applies to functions, as their rules say (function_rules.hpp): a catalog listing keeps the rows of
// visible objects, a function given the name of a hidden table or catalog fails as for a missing one, and functions
// that would tell about hidden objects are refused. Each step does nothing without `visible`.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"

namespace duckdb {

class Binder;
class LogicalOperator;
class Visibility;
struct VisibleRule;

namespace VisibilityRules {

//! Before an allowed table function `what` binds: fails on a hidden table or catalog argument as the function does on a
//! missing one
void CheckArguments(Visibility &visibility, const VisibleRule &rule, const string &what, const vector<Value> &inputs);
//! Before an allowed table function binds: a table name it is given that DuckDB finds ambiguous with a hidden catalog
//! or schema is rewritten into the name the session resolves it to
void ResolveArguments(Visibility &visibility, const VisibleRule &rule, vector<Value> &inputs);
//! Before a scalar function with a rule binds: current_setting() of the policies' own setting fails as for an unknown
//! setting, make_type() of a hidden type as for a missing type, and nextval(), currval() and setval() of a hidden
//! sequence as for a missing sequence
void CheckScalar(Visibility &visibility, const VisibleRule &rule, BindScalarFunctionInput &input);
//! After the scan of a table function binds: puts the scan of a listing in a secure view that keeps the rows of
//! visible objects (and, for the settings, all but the policies' own)
void ProtectListing(Binder &binder, Visibility &visibility, const VisibleRule &rule, unique_ptr<LogicalOperator> &slot);

} // namespace VisibilityRules

} // namespace duckdb
