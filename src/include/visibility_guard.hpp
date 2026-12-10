//===----------------------------------------------------------------------===//
//                         access_policies
//
// visibility_guard.hpp
//
// The checks of `visible` on a statement: before it binds (its hidden names become missing ones), once it is bound
// (DDL creates only where its creator can see the new object, and the definitions that DuckDB binds with lookups of
// its own name nothing hidden), and on the session (its current schema and search path).
// Each check does nothing without `visible`.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "hidden_lookups.hpp"
#include "hidden_names.hpp"

namespace duckdb {

class Binder;
struct CreateInfo;
struct EnforcementContext;
class LogicalOperator;
class SQLStatement;
class Visibility;

namespace VisibilityGuard {

//! What the checks keep about the statement being bound, from PreBind to PostBind
struct BindState {
	BindState();
	~BindState();
	BindState(BindState &&) noexcept;
	BindState &operator=(BindState &&) noexcept;

	//! What PreBind replaced in the statement
	RenamedStatement renamed;
	//! The error that DuckDB raises only when it runs the statement (DROP SCHEMA of a missing schema): raised once the
	//! statement is bound and checked, before it runs
	unique_ptr<ErrorData> deferred_error;
	//! The view or table that the statement creates, after its hidden names were replaced: DuckDB binds its definition
	//! with lookups of its own, so it is bound again once the statement is bound
	unique_ptr<CreateInfo> definition;
	//! The lookups installed on the binder of the statement
	HidingLookupToken lookups;
	//! The names (lowercased) of the tables that references the statement can't rename read AT a snapshot where they
	//! name a table that is not visible for what it is now: the lookups fail on that table
	unordered_set<string> hidden_at_snapshot;
};

//! Before the statement binds: installs the lookups that hide entries, replaces the hidden names that resolve as the
//! session resolves them by missing ones (HiddenNames::Rename), and hides the policies' own setting from SHOW
void PreBind(EnforcementContext &enforcement, Binder &binder, SQLStatement &statement);
//! Once the statement is bound and its plan checked: raises the error that DuckDB raises only when it runs the
//! statement (unless it is only explained), and refuses a statement that bound although a hidden name in it was
//! replaced by a missing one, or that DuckDB bound with lookups of its own where nothing checks it again
void PostBind(EnforcementContext &enforcement, Binder &binder, LogicalOperator &root);

//! Once the statement is bound, on each operator of its plan: DDL creates, renames and drops only where its creator
//! sees the result (CREATE in a fully visible schema or catalog, the definitions it adds bound again with the lookups
//! that hide entries, no CASCADE outside a fully visible catalog, nothing that a hidden object depends on), and SET or
//! RESET of the schema or search path lands on a visible schema
void CheckOperator(EnforcementContext &enforcement, LogicalOperator &op);
//! `visible` is set only where the connection's current schema and search path are visible: the session would
//! otherwise resolve names in a schema it can't see
void CheckSessionPath(Visibility &visibility);

} // namespace VisibilityGuard

} // namespace duckdb
