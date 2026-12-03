//===----------------------------------------------------------------------===//
//                         access_policies
//
// policy_functions.hpp
//
// The functions that masks, row filters and queries use to read the principal and the attributes of the connection.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

namespace duckdb {

//! Registers access_policies_principal() and access_policies_attribute(name)
void RegisterPolicyFunctions(ExtensionLoader &loader);

} // namespace duckdb
