//===----------------------------------------------------------------------===//
//                         access_policies
//
// visibility_guard.hpp
//
// `visible` over the bind of a statement: before it binds, its hidden names become missing ones and its binder fails
// on the entries that are not visible; once it is bound, it is refused if DuckDB bound it some other way. What
// `visible` adds to the checks of the plan is in visible_ddl.hpp and session_path.hpp.
// Each step does nothing without `visible`.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/parser/parsed_data/create_info.hpp"
#include "hidden_names.hpp"

namespace duckdb {

class Binder;
struct EnforcementContext;
class LogicalOperator;
class SQLStatement;

//! Proof that the lookups installed on a binder are still its own: DuckDB replaces them on some of its binds
using HidingLookupToken = shared_ptr<const bool>;

namespace VisibilityGuard {

//! What `visible` keeps about the statement being bound, from PreBind to PostBind
struct BindState {
	//! What PreBind replaced in the statement
	RenamedStatement renamed;
	//! The error that DuckDB raises only when it runs the statement, as it then looks up what the statement names (the
	//! schema of DROP SCHEMA, the parent of a new schema, the owner of a sequence, a default that ALTER TABLE adds):
	//! the error of a missing object, for a hidden one. PostBind raises it
	unique_ptr<ErrorData> deferred_error;
	//! The lookups installed on the binder of the statement
	HidingLookupToken lookups;

	//! Keeps `error` for PostBind, unless an earlier one is kept
	void Defer(ErrorData error) {
		if (!deferred_error) {
			deferred_error = make_uniq<ErrorData>(std::move(error));
		}
	}
};

//! Before the statement binds: installs the lookups that hide entries, replaces the hidden names by missing ones
//! (HiddenNames), binds the definition of a new view or table with the lookups that hide entries, and hides the
//! policies' own setting from SHOW
void PreBind(EnforcementContext &enforcement, Binder &binder, SQLStatement &statement);
//! Once the statement is bound and its plan checked: refuses a statement that DuckDB bound with lookups of its own
//! where nothing hides entries, writes the hidden names back into what the statement stores as it is written, then
//! raises the error that DuckDB raises only when it runs the statement, if the statement runs (EXPLAIN alone doesn't
//! run it)
void PostBind(EnforcementContext &enforcement, Binder &binder, LogicalOperator &root);
//! Makes the binder, and the binders it creates, fail on the entries that are not visible for the statement being
//! planned (HiddenLookups::HiddenEntryError)
HidingLookupToken HideEntries(Binder &binder, ClientContext &context);

} // namespace VisibilityGuard

} // namespace duckdb
