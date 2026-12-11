//===----------------------------------------------------------------------===//
//                         access_policies
//
// statement_names.hpp
//
// The names of catalog entries in a parsed statement: tables, functions, types, the targets of DDL, the schema of
// SHOW TABLES FROM. Each one is visited where the statement stores it, so that it can be read or replaced. So are its
// SHOW and DESCRIBE references.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/common/query_location.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/parser/tableref/showref.hpp"

namespace duckdb {

class AtClause;
struct CreateInfo;
class SQLStatement;
class TableRef;

//! Mirrors DuckDB (Binder::ResolveCatalog, bind_create.cpp): how DuckDB reads the name of a schema, whose first part
//! may name its catalog
enum class SchemaNameForm : uint8_t {
	//! The qualification of an entry (the "x" of CREATE TABLE x.t). Alone, x is a catalog when one has the name, and
	//! DuckDB fails when a schema has it too
	QUALIFICATION,
	//! The schema whose tables are listed (the "x" of SHOW TABLES FROM x): read as QUALIFICATION, and written as it is
	//! in the statement in DuckDB's error for a missing one (Binder::BindDescribeTable, bind_showref.cpp)
	LISTED,
	//! The parents of a new schema (the "x" of CREATE SCHEMA x.s): x is a catalog when one has the name
	PARENTS,
	//! A schema that is dropped, named as an entry is: its qualification is read as QUALIFICATION. Alone, it is a
	//! schema
	DROPPED,
	//! A schema that is created or altered: its parents are read as PARENTS. Alone, it is a schema, and DuckDB fails
	//! when a catalog has the name too
	DEFINED
};

//! Mirrors DuckDB: where the names of a part of a statement are resolved, as DuckDB binds each part
enum class NameScope : uint8_t {
	//! As the session resolves them: the statement itself, and the body of a new macro (bound when the macro is
	//! created, and stored as written)
	SESSION,
	//! In the schema of what the statement defines (Binder::BindView, Binder::BindCreateTableInfo,
	//! DuckTableEntry::AddColumn, ... with a search path of their own): the query of a new view, the columns of a new
	//! table, what ALTER TABLE adds
	DEFINITION
};

//! A name of a catalog entry in a parsed statement, as written
struct StatementName {
	StatementName(CatalogType type_p, QualifiedName &name_p) : type(type_p), name(name_p) {
	}
	//! `other`, written as `name_p`
	StatementName(const StatementName &other, QualifiedName &name_p)
	    : type(other.type), name(name_p), location(other.location), scope(other.scope), may_be_cte(other.may_be_cte),
	      schema(other.schema), missing_ok(other.missing_ok), at_clause(other.at_clause),
	      schema_form(other.schema_form) {
	}

	//! The kind of entry the name is looked up as: a table (or view), a scalar function, a table function, a type, a
	//! schema, ... A DDL target has the kind of what it alters or drops
	CatalogType type;
	//! The name in the statement. Changing it changes the statement
	QualifiedName &name;
	//! Where DuckDB locates the errors of the name, if it does
	QueryLocation location;
	NameScope scope = NameScope::SESSION;
	//! Whether the name may be that of a CTE, which is no entry and can't be replaced by another name: a table
	//! without its schema, where a CTE of its name is in scope or may be (in the arguments of a function, which a
	//! macro binds within its own CTEs; in a table reference that a table function replaced itself with)
	bool may_be_cte = false;
	//! For a name without a schema that DuckDB looks up in a schema of its own (the table of a foreign key): that
	//! schema
	optional_ptr<const QualifiedName> schema;
	//! The target of DROP or ALTER ... IF EXISTS: a missing one makes the statement do nothing (CREATE ... IF NOT
	//! EXISTS still fails on a missing schema)
	bool missing_ok = false;
	//! For a table reference that reads a table at another snapshot (FROM t AT (...)): its AT clause
	optional_ptr<AtClause> at_clause;
	//! For the name of a schema: how DuckDB reads it
	SchemaNameForm schema_form = SchemaNameForm::QUALIFICATION;
};

//! Called on each name; returns whether it changed the name
using StatementNameVisitor = std::function<bool(StatementName &name)>;
//! Called on each SHOW and DESCRIBE reference; returns whether it changed the reference
using ShowVisitor = std::function<bool(ShowRef &show)>;

namespace StatementNames {

//! Whether `type` is a kind of entry of a schema that DROP, ALTER and COMMENT ON name, and whose name Visit visits as
//! their target. Schemas are visited too (DROP SCHEMA, ALTER SCHEMA). A statement that names another kind of entry
//! names something Visit doesn't know of: it must be refused, or name nothing that `visible` hides
bool IsEntryTarget(CatalogType type);
//! Visits the names of catalog entries of the statement, and its SHOW and DESCRIBE references when `visit_show` is
//! given
void Visit(SQLStatement &statement, const StatementNameVisitor &visit, const ShowVisitor &visit_show = nullptr);
//! Visits the names of catalog entries of a table reference (one that a table function replaced itself with), and
//! its SHOW and DESCRIBE references when `visit_show` is given
void Visit(TableRef &ref, const StatementNameVisitor &visit, const ShowVisitor &visit_show = nullptr);
//! Visits the names of catalog entries of what a CREATE stores as it is written, to bind it when it is used: the
//! query of a view, the bodies of macros
void VisitStored(CreateInfo &info, const StatementNameVisitor &visit);
//! Visits the names of types in a parsed type (one that DuckDB parses from a string, which resolves as the session
//! resolves names)
void Visit(LogicalType &type, const StatementNameVisitor &visit);

} // namespace StatementNames

} // namespace duckdb
