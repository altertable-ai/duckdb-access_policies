//===----------------------------------------------------------------------===//
//                         access_policies
//
// upstream_compat.hpp
//
// What the extension copies from DuckDB (and DuckLake) to make hidden objects behave as missing ones: messages that
// DuckDB raises without a function the extension can call, and binder steps that DuckDB runs with lookups of its own.
// Each copy names its source. docs/UPDATING.md lists them, to compare on every DuckDB update.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/common/query_location.hpp"

namespace duckdb {

class Binder;
class CreateTableInfo;
class SchemaCatalogEntry;

namespace UpstreamCompat {

//===--------------------------------------------------------------------===//
// Messages
//===--------------------------------------------------------------------===//
//! An entry whose schema doesn't exist (Catalog::LookupEntry, catalog.cpp): `schema` is the qualification as written,
//! without the catalog
CatalogException MissingSchemaOfEntry(CatalogType type, const vector<string> &schema, const string &name,
                                      QueryLocation location);
//! CREATE SCHEMA in a parent that is neither (DuckCatalog::CreateSchema, duck_catalog.cpp)
CatalogException NotACatalogOrSchema(const Identifier &root);
//! SET schema / SET search_path to a missing schema (CatalogSearchPath::Set, catalog_search_path.cpp)
CatalogException MissingSearchPath(CatalogSetPathType set_type, const string &path);
//! SHOW of a missing setting, with show_behavior = 'setting' (bind_showref.cpp)
CatalogException MissingShowSetting(const string &name);
//! A table function of a catalog, given a missing catalog: pragma_metadata_info (Catalog::GetCatalog, catalog.cpp)
//! and the DuckLake functions (base_metadata_function.cpp of DuckLake)
enum class CatalogFunctionError : uint8_t { CATALOG, DUCKLAKE };
BinderException MissingCatalog(CatalogFunctionError error, const string &name);
//! The message of a catalog error without its suggestions ("\nDid you mean ...", StringUtil::CandidatesErrorMessage)
string WithoutSuggestions(const string &message);

//===--------------------------------------------------------------------===//
// Binder steps
//===--------------------------------------------------------------------===//
//! The search path that DuckDB binds the body of a view in a schema with (Binder::BindView)
vector<CatalogSearchEntry> ViewSearchPath(SchemaCatalogEntry &schema);
//! Binds the definition of a table as Binder::BindCreateTableInfo does, in the same order: column types, generated
//! columns, CHECK constraints, defaults. Foreign keys are looked up outside of these
void BindTableDefinition(Binder &binder, SchemaCatalogEntry &schema, const CreateTableInfo &definition);
//! The oid that duckdb_types() gives a built-in type, from its logical_type column (DuckDBTypesFunction)
int64_t BuiltInTypeOid(const string &logical_type);

} // namespace UpstreamCompat

} // namespace duckdb
