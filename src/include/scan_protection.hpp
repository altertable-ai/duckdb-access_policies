//===----------------------------------------------------------------------===//
//                         access_policies
//
// scan_protection.hpp
//
// Applies the policies of a table to a scan of it, inside a secure view: the rest of the query sees the masked
// values, and neither the statistics of the table nor the query's expressions that can throw reach inside.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "policy_resolver.hpp"

namespace duckdb {

class Binder;

//! Replaces the scan of a table by a secure view that applies its policies, if any applies to what the scan reads
void ProtectScan(ClientContext &context, Binder &binder, unique_ptr<LogicalOperator> &scan, const ResolvedTable &table);

} // namespace duckdb
