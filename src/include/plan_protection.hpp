//===----------------------------------------------------------------------===//
//                         access_policies
//
// plan_protection.hpp
//
// Enforces the policies on a bound plan: refuses what the guards refuse, then puts each scan of a table with
// policies inside a secure view that applies them, row filters first, on the real values, then masks. The rest of the
// query sees the visible rows and the masked values, and neither the statistics of the table nor the query's
// expressions that can throw reach inside. The plans that row filters bind are enforced the same way.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "policy_resolver.hpp"
#include "statement_guard.hpp"

namespace duckdb {

class Binder;
struct EnforcementContext;
class TableCatalogEntry;

class PlanProtection {
public:
	PlanProtection(EnforcementContext &enforcement, Binder &binder);

	//! Enforces the policies on the plan of a statement
	void Enforce(unique_ptr<LogicalOperator> &plan);

private:
	//! A scan of a table, waiting for the policies of its table
	struct PendingScan {
		//! The slot that holds the scan, so that it can be replaced
		reference<unique_ptr<LogicalOperator>> slot;
		reference<TableCatalogEntry> table;
		//! The handle of the table in the resolver
		idx_t handle;
		//! The tables whose row filters read this scan, outermost first
		vector<string> filtered_by;
	};
	struct ScanColumn;

	//! Checks the operators of a plan, and returns its scans of tables. `skip` is a scan that is already being
	//! protected
	vector<PendingScan> Collect(unique_ptr<LogicalOperator> &plan, optional_ptr<LogicalOperator> skip,
	                            const vector<string> &filtered_by);
	//! Replaces the scan by a secure view that applies the policies of its table, if any applies to what it reads.
	//! The scans that its row filters read are added to `next_level`
	void ProtectScan(const PendingScan &pending, vector<PendingScan> &next_level);
	//! What the plan says a protected scan of the table applies: its row filters and the masks of its columns, by the
	//! names of the policies when they are named (EnforcementContext::NamesPolicies)
	string Label(const ResolvedTable &table, const vector<ScanColumn> &columns) const;
	//! Puts the row filters of the table on top of the scan. The result has the columns of the scan, in its order
	unique_ptr<LogicalOperator> ApplyRowFilters(unique_ptr<LogicalOperator> scan, const PendingScan &pending,
	                                            const ResolvedTable &table, vector<ScanColumn> &columns,
	                                            vector<PendingScan> &next_level);

	EnforcementContext &enforcement;
	Binder &binder;
	//! The writes and DDL of the plan, refused before any scan is rewritten
	vector<WriteCheck> writes;
};

} // namespace duckdb
