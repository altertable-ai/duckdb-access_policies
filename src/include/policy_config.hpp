//===----------------------------------------------------------------------===//
//                         access_policies
//
// policy_config.hpp
//
// The policies a host passes to a connection with SET access_policies, parsed and validated.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/common/optional.hpp"
#include "metadata_tag.hpp"
#include "policy_errors.hpp"
#include "policy_sql.hpp"

namespace duckdb {

//! Selects DuckLake tables or columns by tag, compared exactly. Without a value, any value matches
struct TagSelector {
	string name;
	optional<string> value;

	bool Matches(const vector<MetadataTag> &tags) const;
};

//! A `catalog.schema.table` or `catalog.schema.table.column` name. Compared case-insensitively, like DuckDB
//! identifiers
struct QualifiedObjectName {
	vector<string> parts;

	//! Parses a dotted name, where each part may be double-quoted. `owner` names what the name belongs to, for error
	//! messages (`policy "name"`)
	static QualifiedObjectName Parse(const string &text, idx_t expected_parts, const string &owner);
	//! A key that two names have in common when they are equal, compared case-insensitively
	static string Key(const vector<string> &parts);
};

//! The objects a policy applies to: the tables (row filters) or columns (masks) that have a tag, or a list of names
struct Selector {
	optional<TagSelector> tag;
	vector<QualifiedObjectName> objects;
	//! The keys of `objects`
	unordered_set<string> object_keys;

	void AddObject(QualifiedObjectName name);
	//! Whether the selector matches the object, given as its name parts and its tags (nullptr for objects outside
	//! DuckLake, which have no tags)
	bool Matches(const vector<string> &object, optional_ptr<const vector<MetadataTag>> tags) const;
	//! Whether the selector could match an object of the catalog
	bool CouldMatchCatalog(const string &catalog) const;
};

//! Replaces the values of the columns it selects
struct MaskPolicy {
	string name;
	Selector selector;
	//! Expression per type id, in terms of `val`
	unordered_map<LogicalTypeId, PolicyExpression> by_type;
	//! Expression for JSON columns: JSON is a VARCHAR with an alias, so it has a key of its own
	optional<PolicyExpression> json;
	//! Expression for the types without a key
	PolicyExpression default_expression;

	//! The expression of the mask for a column of this type
	const PolicyExpression &ExpressionFor(const LogicalType &type) const;
};

//! Hides the rows of the tables it selects that do not satisfy its condition
struct RowFilterPolicy {
	string name;
	Selector selector;
	PolicyExpression filter;
};

//! The objects a connection may see (the `visible` allow-list, with the system and temp catalogs), as keys of their
//! names. Visibility adds the tables and views that the tag selectors select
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
	//! Keys of DuckLake tables and views listed by the name the transaction sees, which are not visible for what they
	//! are: their name and tags at the latest snapshot (another connection renamed them since). Per statement
	unordered_set<string> hidden_entries;
	//! Keys of the DuckLake catalogs whose tables and views can't be told apart (their metadata can't be read): what
	//! they list by name is hidden, except in fully listed schemas. Per statement
	unordered_set<string> unresolved_catalogs;

	//! Lists a catalog (1 part), schema (2 parts) or entry (3 parts)
	void Add(const vector<string> &parts);

	//! Whether the names listed make it visible (and, for an entry, nothing hides it for what it is)
	bool CatalogListed(const string &catalog) const;
	bool SchemaListed(const string &catalog, const string &schema) const;
	bool EntryListed(const string &catalog, const string &schema, const string &name) const;
	//! Whether it is listed with everything in it
	bool CatalogFullyListed(const string &catalog) const;
	bool SchemaFullyListed(const string &catalog, const string &schema) const;
};

//! The value of the `access_policies` setting
struct AccessPolicies {
	optional<string> principal;
	//! Attribute names are compared exactly
	unordered_map<string, string> attributes;
	vector<MaskPolicy> masks;
	vector<RowFilterPolicy> row_filters;
	//! The `visible` allow-list, or nullptr when every object is visible
	shared_ptr<const VisibleObjects> visible;

	bool HasPolicies() const {
		return !masks.empty() || !row_filters.empty() || visible;
	}
	//! Whether a policy could match a table of the catalog: if not, its metadata need not be read
	bool CouldMatchCatalog(const string &catalog) const;

	//! Parses and validates the JSON value. Throws an InvalidInputException naming access_policies
	static shared_ptr<const AccessPolicies> Parse(ClientContext &context, const string &json);
};

} // namespace duckdb
