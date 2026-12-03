//===----------------------------------------------------------------------===//
//                         access_policies
//
// policy_functions.hpp
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/planner/expression.hpp"

namespace duckdb {

//! Registers access_policies_principal() and access_policies_attribute(name)
void RegisterPolicyFunctions(ExtensionLoader &loader);

//! Wraps a mask so that its result is cast to the type of the column it masks, and so that the statistics of the
//! column do not pass through it. A failing cast raises an error that names the policy and the column
unique_ptr<Expression> CastMaskResult(ClientContext &context, unique_ptr<Expression> mask, const LogicalType &target,
                                      const string &policy, const string &column);

} // namespace duckdb
