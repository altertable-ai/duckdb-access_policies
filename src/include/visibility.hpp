//===----------------------------------------------------------------------===//
//                         access_policies
//
// visibility.hpp
//
// The `visible` allow-list. Objects it doesn't list are not found by lookups, not listed by the
// duckdb_* functions, and not suggested by catalog errors.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "policy_config.hpp"

namespace duckdb {

class Binder;
class CatalogEntry;
class LogicalOperator;

namespace Visibility {

//! Whether the entry (a schema, or an entry of a schema) is visible
bool IsVisible(const VisibleObjects &visible, CatalogEntry &entry);
//! The error a lookup of an entry that does not exist raises, without suggestions
CatalogException MissingEntry(CatalogEntry &entry);
//! Makes the binder (and the binders it creates) treat invisible entries as missing
void CheckLookups(Binder &binder, shared_ptr<const VisibleObjects> visible);
//! Puts the scan of a catalog listing (duckdb_tables, ...) in a secure view that keeps the visible rows. Returns
//! false when the scan is not a catalog listing
bool ProtectListing(Binder &binder, shared_ptr<const VisibleObjects> visible, unique_ptr<LogicalOperator> &slot);
//! Table functions that look up a table by a name argument, outside the binder
void CheckNamedTable(ClientContext &context, const VisibleObjects &visible, const string &function,
                     const vector<Value> &inputs);

} // namespace Visibility

} // namespace duckdb
