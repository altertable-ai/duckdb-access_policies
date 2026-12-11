//===----------------------------------------------------------------------===//
//                         access_policies
//
// upstream_compat.hpp
//
// What the extension copies from DuckDB (and DuckLake) to make hidden objects behave as missing ones: messages that
// DuckDB raises without a function the extension can call, the metadata of its errors, and binder steps that DuckDB
// runs with lookups of its own. Each copy names its source. The copies that can only live next to the code they serve
// are marked "mirrors DuckDB" there. docs/UPDATING.md lists them all, to compare on every DuckDB update.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/common/optional.hpp"
#include "duckdb/common/query_location.hpp"

namespace duckdb {

struct AlterTableInfo;
class AtClause;
class Binder;
class BoundAtClause;
class CatalogEntry;
struct ChangeOwnershipInfo;
class ColumnList;
struct CreateTableInfo;
class SchemaCatalogEntry;
class TableCatalogEntry;

namespace UpstreamCompat {

//===--------------------------------------------------------------------===//
// Messages
//===--------------------------------------------------------------------===//
//! A missing entry, without the suggestions DuckDB adds from the entries that exist (CatalogException::MissingEntry,
//! catalog_exception.cpp)
CatalogException MissingEntry(CatalogType type, const Identifier &name, QueryLocation location = QueryLocation());
//! An entry whose schema doesn't exist (Catalog::LookupEntry, catalog.cpp): `schema` is the qualification as written,
//! without the catalog
CatalogException MissingSchemaOfEntry(CatalogType type, const vector<string> &schema, const string &name,
                                      QueryLocation location);
//! CREATE SCHEMA in a parent that is neither (DuckCatalog::CreateSchema, duck_catalog.cpp)
CatalogException NotACatalogOrSchema(const Identifier &root);
//! SET schema / SET search_path to a missing schema (CatalogSearchPath::Set, catalog_search_path.cpp)
CatalogException MissingSearchPath(CatalogSetPathType set_type, const string &path);
//! SHOW of a missing setting, with show_behavior = 'setting' (Binder::Bind(ShowRef), bind_showref.cpp)
CatalogException MissingShowSetting(const string &name);
//! A table function of a catalog, given a missing catalog: pragma_metadata_info (Catalog::GetCatalog, catalog.cpp)
//! and the DuckLake functions (base_metadata_function.cpp of DuckLake)
enum class CatalogFunctionError : uint8_t { CATALOG, DUCKLAKE };
BinderException MissingCatalog(CatalogFunctionError error, const string &name);
//! The catalog error without its suggestions ("\nDid you mean ...", StringUtil::CandidatesErrorMessage, and the
//! CANDIDATES of its extra info), which may name hidden objects. Nothing for an error that has none
optional<ErrorData> WithoutSuggestions(const ErrorData &error);

//===--------------------------------------------------------------------===//
// Error metadata
//===--------------------------------------------------------------------===//
//! The keys of ErrorData::ExtraInfo that catalog errors set (CatalogException::MissingEntry, catalog_exception.cpp;
//! Exception::InitializeExtraInfo, exception.cpp)
namespace ErrorInfo {
static constexpr const char *SUBTYPE = "error_subtype";
static constexpr const char *NAME = "name";
static constexpr const char *TYPE = "type";
static constexpr const char *POSITION = "position";
//! The [offset, length] of the error, which DuckDB sets with POSITION
static constexpr const char *LOCATION = "location";
static constexpr const char *CANDIDATES = "candidates";
//! The SUBTYPE of the error of a missing entry
static constexpr const char *MISSING_ENTRY = "MISSING_ENTRY";
} // namespace ErrorInfo
//! The type of entry, among those looked up by name, whose CatalogTypeToString is `type_name` ("Table", "Macro
//! Function", ...): what the TYPE of a catalog error names
optional<CatalogType> CatalogTypeOfName(const string &type_name);
//! The POSITION of the error, if it has one
optional_idx ErrorPosition(const ErrorData &error);
//! The LOCATION of the error, as DuckDB sets it (Exception::SetQueryLocation, exception.cpp), or an invalid one
QueryLocation ErrorLocation(const ErrorData &error);

//===--------------------------------------------------------------------===//
// Binder steps
//===--------------------------------------------------------------------===//
//! The search path that DuckDB binds the body of a view in a schema with (Binder::BindView, bind_create.cpp)
vector<CatalogSearchEntry> ViewSearchPath(SchemaCatalogEntry &schema);
//! The search path that DuckDB binds the default of a column of a table of a schema with
//! (Binder::CreateBinderWithSearchPath, binder.cpp). The other names of the definition of a table are bound with a
//! search path that finds nothing more (Binder::SetSearchPath)
vector<CatalogSearchEntry> DefaultValueSearchPath(SchemaCatalogEntry &schema);
//! Binds the definition of a table in `schema` as Binder::BindCreateTableInfo does (bind_create_table.cpp), in the same
//! order: column types, generated columns, CHECK constraints, defaults. Foreign keys are looked up outside of these
void BindTableDefinition(Binder &binder, SchemaCatalogEntry &schema, const CreateTableInfo &definition);
//! Binds the types, defaults and USING conversion that ALTER TABLE adds to `table`, in its schema, as
//! DuckTableEntry::AddColumn, SetDefault and ChangeColumnType do (duck_table_entry.cpp) when DuckDB alters the table
void BindAlterDefinition(Binder &binder, TableCatalogEntry &table, const AlterTableInfo &alter);
//! The owner that ALTER SEQUENCE ... OWNED BY gives `sequence`, looked up as DuckDB does when it alters the sequence
//! (CatalogSet::AlterOwnership, catalog_set.cpp): a table, then a sequence, of a schema of the catalog of the
//! sequence. Nothing when there is none
optional_ptr<CatalogEntry> FindOwner(ClientContext &context, CatalogEntry &sequence, const ChangeOwnershipInfo &info);
//! ALTER SEQUENCE ... OWNED BY a missing owner (CatalogSet::AlterOwnership, catalog_set.cpp)
CatalogException MissingOwner(const ChangeOwnershipInfo &info);
//! Looks a sequence up as nextval, currval and setval do when they are bound (BindSequence, nextval.cpp): with the
//! lookups of the binder that binds them. Throws what DuckDB throws for a missing sequence
CatalogEntry &LookupSequence(Binder &binder, const QualifiedName &name);
//! The oid that duckdb_types() gives a built-in type, from its logical_type column (DuckDBTypesFunction,
//! duckdb_types.cpp)
int64_t BuiltInTypeOid(const string &logical_type);
//! Mirrors DuckDB (Binder::BindAtClause, bind_basetableref.cpp, which is private): the AT clause of a table reference,
//! bound and evaluated as DuckDB does when it binds the reference. Throws what DuckDB would throw
unique_ptr<BoundAtClause> BindAtClause(ClientContext &context, const AtClause &at_clause);

} // namespace UpstreamCompat

} // namespace duckdb
