#include "policy_config.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/common/sql_identifier.hpp"

namespace duckdb {

//===--------------------------------------------------------------------===//
// Names
//===--------------------------------------------------------------------===//
string QualifiedObjectName::Key(const vector<string> &parts) {
	string key;
	for (auto &part : parts) {
		// a separator that no identifier contains
		key += StringUtil::Lower(part);
		key += '\0';
	}
	return key;
}

//===--------------------------------------------------------------------===//
// Tables and tags
//===--------------------------------------------------------------------===//
bool TableSet::Matches(const vector<string> &table) const {
	D_ASSERT(table.size() == 3 && parts.size() <= 3);
	for (idx_t i = 0; i < parts.size(); i++) {
		if (!StringUtil::CIEquals(parts[i], table[i])) {
			return false;
		}
	}
	return true;
}

static string QualifiedName(const vector<string> &parts) {
	vector<string> quoted;
	for (auto &part : parts) {
		quoted.push_back(SQLIdentifier::ToString(part));
	}
	return StringUtil::Join(quoted, ".");
}

string TableSet::ToString() const {
	switch (parts.size()) {
	case 1:
		return "ALL TABLES IN CATALOG " + QualifiedName(parts);
	case 2:
		return "ALL TABLES IN SCHEMA " + QualifiedName(parts);
	default:
		return QualifiedName(parts);
	}
}

bool TagSelector::Matches(const vector<MetadataTag> &tags) const {
	for (auto &tag : tags) {
		if (tag.key == name && (!value || tag.value == value)) {
			return true;
		}
	}
	return false;
}

string TagSelector::ToString() const {
	auto result = SQLIdentifier::ToString(name);
	if (value) {
		result += " = " + SQLString::ToString(*value);
	}
	return result;
}

static bool AnyCatalog(const vector<TableSet> &tables, const string &catalog) {
	for (auto &table : tables) {
		if (StringUtil::CIEquals(table.parts[0], catalog)) {
			return true;
		}
	}
	return false;
}

static bool AnyTable(const vector<TableSet> &tables, const vector<string> &table) {
	for (auto &set : tables) {
		if (set.Matches(table)) {
			return true;
		}
	}
	return false;
}

static string TablesString(const vector<TableSet> &tables) {
	vector<string> result;
	for (auto &table : tables) {
		result.push_back(table.ToString());
	}
	return StringUtil::Join(result, ", ");
}

//===--------------------------------------------------------------------===//
// Masks
//===--------------------------------------------------------------------===//
string MaskOverload::ToString() const {
	auto parameter_list = SQLIdentifier::ToString(parameter);
	if (!type_name.empty()) {
		parameter_list += " " + type_name;
	}
	return "(" + parameter_list + ") -> " + expression.sql;
}

bool MaskPolicy::Matches(const vector<string> &table, const string &column,
                         optional_ptr<const vector<MetadataTag>> column_tags) const {
	if (!tables.empty() && !AnyTable(tables, table)) {
		return false;
	}
	for (auto &tag : tags) {
		if (column_tags && tag.Matches(*column_tags)) {
			return true;
		}
	}
	for (auto &name : columns) {
		if (StringUtil::CIEquals(name, column)) {
			return true;
		}
	}
	return false;
}

bool MaskPolicy::CouldMatchCatalog(const string &catalog) const {
	return tables.empty() || AnyCatalog(tables, catalog);
}

const MaskOverload &MaskPolicy::OverloadFor(const LogicalType &type) const {
	optional_ptr<const MaskOverload> by_id;
	optional_ptr<const MaskOverload> untyped;
	for (auto &overload : overloads) {
		if (overload.type_name.empty()) {
			untyped = overload;
		} else if (overload.json) {
			if (type.IsJSONType()) {
				return overload;
			}
		} else if (overload.type_id == type.id()) {
			by_id = overload;
		}
	}
	if (by_id) {
		return *by_id;
	}
	if (untyped) {
		return *untyped;
	}
	static const MaskOverload NULL_OVERLOAD = [] {
		MaskOverload overload;
		overload.parameter = "val";
		overload.expression = PolicySQL::NullExpression();
		return overload;
	}();
	return NULL_OVERLOAD;
}

string MaskPolicy::TargetString() const {
	vector<string> selected;
	for (auto &tag : tags) {
		selected.push_back(tag.ToString());
	}
	for (auto &column : columns) {
		selected.push_back(SQLIdentifier::ToString(column));
	}
	auto result = (tags.empty() ? "COLUMN " : "TAG ") + StringUtil::Join(selected, ", ");
	if (!tables.empty()) {
		result += " IN " + TablesString(tables);
	}
	return result;
}

string MaskPolicy::BodyString() const {
	vector<string> result;
	for (auto &overload : overloads) {
		result.push_back(overload.ToString());
	}
	return StringUtil::Join(result, ", ");
}

//===--------------------------------------------------------------------===//
// Row filters
//===--------------------------------------------------------------------===//
bool RowFilterPolicy::Matches(const vector<string> &table) const {
	return AnyTable(tables, table);
}

bool RowFilterPolicy::CouldMatchCatalog(const string &catalog) const {
	return AnyCatalog(tables, catalog);
}

string RowFilterPolicy::TargetString() const {
	return TablesString(tables);
}

string RowFilterPolicy::BodyString() const {
	return filter.sql;
}

//===--------------------------------------------------------------------===//
// The policies of a connection
//===--------------------------------------------------------------------===//
bool AccessPolicies::CouldMatchCatalog(const string &catalog) const {
	for (auto &mask : masks) {
		if (mask.CouldMatchCatalog(catalog)) {
			return true;
		}
	}
	for (auto &filter : row_filters) {
		if (filter.CouldMatchCatalog(catalog)) {
			return true;
		}
	}
	return false;
}

bool AccessPolicies::HasPolicy(const string &name) const {
	for (auto &mask : masks) {
		if (StringUtil::CIEquals(mask.name, name)) {
			return true;
		}
	}
	for (auto &filter : row_filters) {
		if (StringUtil::CIEquals(filter.name, name)) {
			return true;
		}
	}
	for (auto &policy : visibility) {
		if (StringUtil::CIEquals(policy.name, name)) {
			return true;
		}
	}
	return false;
}

//===--------------------------------------------------------------------===//
// Visibility
//===--------------------------------------------------------------------===//
shared_ptr<const VisibleObjects> VisibleObjects::Build(const vector<VisibilityPolicy> &policies) {
	if (policies.empty()) {
		return nullptr;
	}
	auto result = make_shared_ptr<VisibleObjects>();
	for (auto &policy : policies) {
		for (auto &object : policy.objects) {
			result->Add(object);
		}
		for (auto &tag : policy.tags) {
			result->tags.push_back(tag);
		}
	}
	// built-in functions, and what the session creates for itself
	result->Add({SYSTEM_CATALOG});
	result->Add({TEMP_CATALOG});
	return std::move(result);
}

void VisibleObjects::Add(const vector<string> &parts) {
	D_ASSERT(parts.size() >= 1 && parts.size() <= 3);
	auto catalog = QualifiedObjectName::Key({parts[0]});
	if (parts.size() == 1) {
		catalogs.insert(catalog);
		return;
	}
	catalog_parents.insert(catalog);
	auto schema = QualifiedObjectName::Key({parts[0], parts[1]});
	if (parts.size() == 2) {
		schemas.insert(schema);
		return;
	}
	schema_parents.insert(schema);
	entries.insert(QualifiedObjectName::Key(parts));
}

bool VisibleObjects::CatalogListed(const string &catalog) const {
	auto key = QualifiedObjectName::Key({catalog});
	return catalogs.count(key) || catalog_parents.count(key);
}

bool VisibleObjects::SchemaListed(const string &catalog, const string &schema) const {
	return SchemaFullyListed(catalog, schema) || schema_parents.count(QualifiedObjectName::Key({catalog, schema}));
}

bool VisibleObjects::EntryListed(const string &catalog, const string &schema, const string &name) const {
	return SchemaFullyListed(catalog, schema) || entries.count(QualifiedObjectName::Key({catalog, schema, name}));
}

bool VisibleObjects::CatalogFullyListed(const string &catalog) const {
	return catalogs.count(QualifiedObjectName::Key({catalog}));
}

bool VisibleObjects::SchemaFullyListed(const string &catalog, const string &schema) const {
	return CatalogFullyListed(catalog) || schemas.count(QualifiedObjectName::Key({catalog, schema}));
}

} // namespace duckdb
