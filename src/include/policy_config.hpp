//===----------------------------------------------------------------------===//
//                         access_policies
//
// policy_config.hpp
//
// The policies a host passes to a connection with SET access_policies, parsed and validated.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/common/case_insensitive_map.hpp"

namespace duckdb {

//! A tag on a DuckLake table or column, matched exactly. Without a value, any value matches
struct TagSelector {
	string name;
	bool has_value = false;
	string value;

	bool Matches(const string &key, const string &tag_value) const {
		return key == name && (!has_value || tag_value == value);
	}
	string ToString() const;
};

//! A `catalog.schema.table` or `catalog.schema.table.column` name. Compared case-insensitively, like DuckDB
//! identifiers
struct QualifiedObjectName {
	vector<string> parts;

	//! Parses a dotted name, where each part may be double-quoted
	static QualifiedObjectName Parse(const string &text, idx_t expected_parts, const string &policy_name);
	bool MatchesTable(const string &catalog, const string &schema, const string &table) const;
	bool MatchesColumn(const string &catalog, const string &schema, const string &table, const string &column) const;
	string ToString() const;
};

enum class PolicyKind : uint8_t { MASK, ROW_FILTER };

//! A mask (on columns) or a row filter (on tables). Exactly one selector is set
struct Policy {
	PolicyKind kind;
	string name;
	//! Selector: a tag
	bool has_tag = false;
	TagSelector tag;
	//! Selector: a list of columns (masks) or tables (row filters)
	vector<QualifiedObjectName> objects;

	//! Masks: SQL expression per type key, in terms of `val`
	vector<std::pair<string, string>> by_type;
	//! Masks: SQL expression for the types without a key
	string default_expression = "NULL";
	//! Row filters: SQL condition
	string filter;

	//! The SQL expression of a mask for a column of this type
	const string &MaskFor(const LogicalType &type) const;
	string SelectorToString() const;
};

//! The value of the `access_policies` setting
struct AccessPolicies {
	bool has_principal = false;
	string principal;
	//! Attribute names are compared exactly
	unordered_map<string, string> attributes;
	vector<Policy> masks;
	vector<Policy> row_filters;

	bool HasPolicies() const {
		return !masks.empty() || !row_filters.empty();
	}
	bool UsesTags() const;

	//! Parses and validates the JSON value. Throws an InvalidInputException naming access_policies
	static shared_ptr<const AccessPolicies> Parse(const string &json);
};

} // namespace duckdb
