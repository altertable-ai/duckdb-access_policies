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
#include "duckdb/common/enums/set_scope.hpp"
#include "hidden_lookups.hpp"
#include "hidden_names.hpp"

namespace duckdb {

struct AlterInfo;
class Binder;
class CatalogEntry;
struct CreateInfo;
struct DropInfo;
struct EnforcementContext;
class LogicalOperator;
class SchemaCatalogEntry;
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
};

//! Before the statement binds: installs the lookups that hide entries, replaces the hidden names that resolve as the
//! session resolves them by missing ones (HiddenNames::Rename), and hides the policies' own setting from SHOW
void PreBind(EnforcementContext &enforcement, Binder &binder, SQLStatement &statement);
//! Once the statement is bound and its plan checked: raises the error that DuckDB raises only when it runs the
//! statement (unless it is only explained), and refuses a statement that bound although a hidden name in it was
//! replaced by a missing one, or that DuckDB bound with lookups of its own where nothing checks it again
void PostBind(EnforcementContext &enforcement, Binder &binder, LogicalOperator &root);

//! An entry is created in `schema` only when the schema is fully visible, where the new entry is visible to its
//! creator. The definition of a view or table is bound again with the lookups that hide entries
void CheckCreate(EnforcementContext &enforcement, SchemaCatalogEntry &schema, CatalogType type);
//! A schema is created only in a fully visible catalog. A nested schema in a hidden schema fails as in a missing one,
//! and so does a schema in a hidden catalog: DuckDB then reads the catalog's name as the name of a schema
void CheckCreateSchema(EnforcementContext &enforcement, const CreateInfo &info, const string &catalog);
//! ALTER of `entry` (when it exists): renamed only in a fully visible schema; the types, defaults and conversions it
//! adds name nothing hidden; refused when an object that is not visible depends on the entry
void CheckAlter(EnforcementContext &enforcement, AlterInfo &info, optional_ptr<CatalogEntry> entry);
//! DROP of `entry` (when it exists) in `catalog`: CASCADE only in a fully visible catalog; refused when an object that
//! is not visible depends on the entry
void CheckDrop(EnforcementContext &enforcement, DropInfo &info, const string &catalog,
               optional_ptr<CatalogEntry> entry);
//! SET schema (and USE), SET search_path: a hidden catalog or schema fails as a missing one
void CheckSetting(EnforcementContext &enforcement, const string &name, SetScope scope, optional_ptr<const Value> value);
//! `visible` is set only where the connection's current schema and search path are visible: the session would
//! otherwise resolve names in a schema it can't see
void CheckSessionPath(Visibility &visibility);

} // namespace VisibilityGuard

} // namespace duckdb
