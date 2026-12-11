//===----------------------------------------------------------------------===//
//                         access_policies
//
// policy_config.hpp
//
// The policies of a connection, as the CREATE TEMP MASKING POLICY, CREATE TEMP ROW FILTER POLICY and CREATE TEMP
// VISIBILITY POLICY statements create them.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/common/optional.hpp"
#include "metadata_tag.hpp"
#include "policy_errors.hpp"
#include "policy_sql.hpp"

namespace duckdb {

//! The tables a policy names: one table (catalog.schema.table), every table of a schema (ALL TABLES IN SCHEMA
//! catalog.schema) or every table of a catalog (ALL TABLES IN CATALOG catalog). Compared case-insensitively, like
//! DuckDB identifiers
struct TableSet {
	//! One part for a catalog, two for a schema, three for a table
	vector<string> parts;

	//! Whether the set holds the table, given as catalog, schema and table
	bool Matches(const vector<string> &table) const;
	string ToString() const;
};

//! A dotted name (catalog, catalog.schema, catalog.schema.table). Compared case-insensitively, like DuckDB identifiers
struct QualifiedObjectName {
	//! A key that two names have in common when they are equal, compared case-insensitively
	static string Key(const vector<string> &parts);
};

//! Selects the DuckLake tables (visibility policies) or columns (masks) that have a tag, compared exactly. Without a
//! value, any value matches
struct TagSelector {
	string name;
	optional<string> value;

	bool Matches(const vector<MetadataTag> &tags) const;
	string ToString() const;
};

//! One overload of a mask: the expression for the columns of a type, in terms of its parameter
struct MaskOverload {
	//! The type as written (VARCHAR, JSON, DECIMAL), or empty for the overload of every other type
	string type_name;
	//! The type id the overload applies to (unused without a type)
	LogicalTypeId type_id = LogicalTypeId::INVALID;
	//! JSON is a VARCHAR with an alias, so it has an overload of its own
	bool json = false;
	//! The parameter that holds the column's real value
	string parameter;
	PolicyExpression expression;

	string ToString() const;
};

//! Replaces the values of the columns it selects
struct MaskPolicy {
	string name;
	//! ON TAG: the columns that have any of these tags
	vector<TagSelector> tags;
	//! ON COLUMN: the columns with any of these names
	vector<string> columns;
	//! IN: the tables the mask applies to, every table when empty
	vector<TableSet> tables;
	//! In the order written; the overload without a type, if any, applies to every other type
	vector<MaskOverload> overloads;

	//! Whether the mask applies to a column, given as the name of its table (catalog, schema, table), its name and its
	//! tags (nullptr for columns outside DuckLake, which have no tags)
	bool Matches(const vector<string> &table, const string &column,
	             optional_ptr<const vector<MetadataTag>> column_tags) const;
	//! Whether the mask could apply to a column of a table of the catalog
	bool CouldMatchCatalog(const string &catalog) const;
	//! The overload for a column of this type: `(val) -> NULL` when none applies
	const MaskOverload &OverloadFor(const LogicalType &type) const;
	//! What the mask applies to, as written after ON
	string TargetString() const;
	//! The overloads, as written after AS
	string BodyString() const;
};

//! Hides the rows of the tables it selects that do not satisfy its condition
struct RowFilterPolicy {
	string name;
	vector<TableSet> tables;
	PolicyExpression filter;

	bool Matches(const vector<string> &table) const;
	bool CouldMatchCatalog(const string &catalog) const;
	string TargetString() const;
	string BodyString() const;
};

//! Makes what it lists visible: a connection with visibility policies sees what one of them lists, and nothing else
struct VisibilityPolicy {
	string name;
	//! The catalogs (one part), schemas (catalog.schema) and entries of schemas (catalog.schema.name) it lists
	vector<vector<string>> objects;
	//! The DuckLake tables and views it lists by tag
	vector<TagSelector> tags;
};

//! The objects a connection may see (the union of its visibility policies, with the system and temp catalogs), as keys
//! of their names. Visibility adds the tables and views that the tag selectors select
struct VisibleObjects {
	//! Keys (QualifiedObjectName::Key) of the listed catalogs, schemas (catalog.schema) and entries
	//! (catalog.schema.name): visible with everything in them
	unordered_set<string> catalogs;
	unordered_set<string> schemas;
	unordered_set<string> entries;
	//! Keys of the parents of what is listed: visible, but not the rest of their content
	unordered_set<string> catalog_parents;
	unordered_set<string> schema_parents;
	//! The tag selectors: DuckLake tables and views with a matching tag are visible
	vector<TagSelector> tags;

	//! Lists a catalog (1 part), schema (2 parts) or entry (3 parts)
	void Add(const vector<string> &parts);

	//! Whether the names listed make it visible
	bool CatalogListed(const string &catalog) const;
	bool SchemaListed(const string &catalog, const string &schema) const;
	bool EntryListed(const string &catalog, const string &schema, const string &name) const;
	//! Whether it is listed with everything in it
	bool CatalogFullyListed(const string &catalog) const;
	bool SchemaFullyListed(const string &catalog, const string &schema) const;

	//! What the visibility policies make visible, or nullptr when there are none: every object is visible then
	static shared_ptr<const VisibleObjects> Build(const vector<VisibilityPolicy> &policies);
};

//! The policies of a connection. A value is never changed once it is shared: creating or dropping a policy makes a
//! new one, so that a statement keeps the policies it started with
struct AccessPolicies {
	//! In the order they were created: of the masks that match a column, the last one applies
	vector<MaskPolicy> masks;
	vector<RowFilterPolicy> row_filters;
	vector<VisibilityPolicy> visibility;
	//! What `visibility` makes visible (VisibleObjects::Build), or nullptr when every object is visible
	shared_ptr<const VisibleObjects> visible;

	bool HasPolicies() const {
		return !masks.empty() || !row_filters.empty() || visible;
	}
	//! Whether a policy could match a table of the catalog: if not, its metadata need not be read
	bool CouldMatchCatalog(const string &catalog) const;
	//! Whether a policy has this name, compared case-insensitively
	bool HasPolicy(const string &name) const;
};

} // namespace duckdb
