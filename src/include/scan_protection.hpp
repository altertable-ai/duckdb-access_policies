//===----------------------------------------------------------------------===//
//                         access_policies
//
// scan_protection.hpp
//
// Applies the policies of tables to the scans of them, inside secure views: row filters first, on the real values,
// then masks. The rest of the query sees the visible rows and the masked values, and neither the statistics of the
// table nor the query's expressions that can throw reach inside.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "policy_resolver.hpp"

namespace duckdb {

class Binder;
struct EnforcementContext;

//! A scan of a table, and the handle of the table in the resolver
struct TableScan {
	reference<unique_ptr<LogicalOperator>> scan;
	idx_t table;
};

class ScanProtection {
public:
	ScanProtection(EnforcementContext &enforcement, Binder &binder);

	//! Checks the scans of table functions, and adds the tables of the other scans to the resolver
	vector<TableScan> AddScans(const vector<reference<unique_ptr<LogicalOperator>>> &scans);
	//! Replaces each scan by a secure view that applies the policies of its table, if any applies to what it reads
	void Protect(const vector<TableScan> &scans);

private:
	void ProtectScan(unique_ptr<LogicalOperator> &scan, const ResolvedTable &table);
	unique_ptr<LogicalOperator> ApplyRowFilters(unique_ptr<LogicalOperator> scan, const ResolvedTable &table);

	EnforcementContext &enforcement;
	Binder &binder;
	//! The tables whose row filters are being applied, to refuse a row filter that reads its own table
	vector<string> filtering;
};

} // namespace duckdb
