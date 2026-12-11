//===----------------------------------------------------------------------===//
//                         access_policies
//
// visible_ddl.hpp
//
// What `visible` adds to the checks of DDL (StatementGuard::CheckOperator), once the statement is bound: DDL creates,
// renames and drops only where its creator sees the result, and names nothing hidden in what DuckDB binds with
// lookups of its own. Each check does nothing without `visible`.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "statement_guard.hpp"

namespace duckdb {

struct AlterInfo;
class CatalogEntry;
struct CreateInfo;
struct DropInfo;
struct EnforcementContext;
class SchemaCatalogEntry;

namespace VisibleDDL {

//! An entry of `type` is created in `schema` only when the schema is fully visible, where the new entry is visible to
//! its creator
void CheckCreate(EnforcementContext &enforcement, SchemaCatalogEntry &schema, CatalogType type);
//! A schema is created only in a fully visible catalog: `path`, its parents first, in `catalog`, as DuckDB resolved
//! its name. A nested schema in a hidden schema fails as in a missing one, when the statement runs
void CheckCreateSchema(EnforcementContext &enforcement, const string &catalog, const vector<Identifier> &path);
//! ALTER of `entry`, if it exists: renamed only in a fully visible schema; the types, defaults and conversions it adds
//! name nothing hidden, nor does the owner it gives a sequence; refused when an object that is not visible depends on
//! the entry
void CheckAlter(EnforcementContext &enforcement, AlterInfo &info, optional_ptr<CatalogEntry> entry);
//! DROP of an entry of a schema, or of a schema: CASCADE only in a fully visible catalog; refused when an object that
//! is not visible depends on the entry. A schema depends on every entry in it (nested schemas included), which
//! DuckDB's error for a DROP SCHEMA of a schema that isn't empty names
void CheckDrop(EnforcementContext &enforcement, const DropInfo &info, NamedTarget target);

} // namespace VisibleDDL

} // namespace duckdb
